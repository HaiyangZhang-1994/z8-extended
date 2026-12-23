# SPDX-License-Identifier: GPL-3.0-only
"""Modular Stage 0-4 from-stock EL1 firmware builder for z8-extended.

Standalone Pure-EL1 runtime (zero dependency on external loaders or z8-qemu), and zero vendored
NikonFirmwarePatch fork. Starts solely from the user's official Nikon Z8 C3.11
stock firmware (Z_8_0311.bin) and this repository's modular sources:
  - core/     : shared Pure-EL1 runtime, display lib, ext_menu, Layer 0, CJK font, packager
  - modules/  : live-photo, filmsim-hdf, lut-3d (optional!), c64-slots, portrait-video, sq-video, usb-diag (optional, default OFF!), ai-af, face-priority
  - compat/nfp: optional non-fork external NikonFirmwarePatch v0.5.2 relocator & composer
"""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from core.package import (
    BUILD_ID_VA,
    MAIN_BASE_VA,
    MAIN_BYTES,
    STOCK_MAIN_SHA256,
    STOCK_PACKAGE_SHA256,
    Z8Package,
    stamp_build_id,
    stamp_identity,
)
from core.package.z8_package import eg_module_name, package_filename, sha256_bytes, sha256_file
from core.pipeline.registry import REPO_ROOT, build_plan, load_registry

CS_PATHS = 0x40A2F000
CS_LIMIT = 0x40A2F900
CORE2 = REPO_ROOT / 'modules/face-priority/xm6_neupro/patch_elf2.py'
BASE = MAIN_BASE_VA
ID_OFF = BUILD_ID_VA - BASE

# Histogram vertical layout patch bytes (Stage 0 Portrait)
HIST_CODE_V50 = bytes.fromhex(
    '8b04003403c9fd9740040035098a9fd28965a0f24901c0f222f9443980038e52'
    'c055a87281008052e3031f2a8d40ff97f503002a28cd80d2a865a0f24801c0f2'
    '080140391f09007161010054c0b983520040a0723f44ff9708bc8152e855a872'
    '09ba8152e955a8721f0400712801889a0300001408b88152e855a872'
)


def load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec and spec.loader, f'Cannot load module {path}'
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def enc_branch(at: int, target: int, link: bool = False) -> bytes:
    delta = target - at
    assert delta % 4 == 0 and -(1 << 27) <= delta < (1 << 27), (hex(at), hex(target))
    return struct.pack('<I', (0x94000000 if link else 0x14000000) | ((delta // 4) & 0x3FFFFFF))


def decode_branch(buf: bytes, va: int) -> tuple[str, int]:
    w = struct.unpack_from('<I', buf, va - BASE)[0]
    op = w >> 26
    assert op in (5, 37), f'Not B/BL at {va:#x}: {w:#x}'
    imm = ((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000
    return ('BL' if op == 37 else 'B'), va + imm * 4


def combine(stock: bytes, image: bytearray, layer: bytes, label: str) -> None:
    for at, (b, a) in enumerate(zip(stock, layer)):
        if b == a:
            continue
        if image[at] not in (b, a):
            raise ValueError(f'{label} overlaps another layer at {BASE + at:#x}')
        image[at] = a


def find_compiler(name: str, major: int) -> tuple[str, str]:
    resolved = shutil.which(name)
    if not resolved:
        raise RuntimeError(f'Missing compiler: {name}')
    resolved = str(Path(resolved).resolve())
    ver = subprocess.check_output([resolved, '--version'], text=True).splitlines()[0]
    if f'clang version {major}.' not in ver:
        raise RuntimeError(f'Expected clang {major}.x for {name}, got: {ver}')
    return resolved, ver


def find_optional_compiler(name: str, major: int) -> tuple[str, str] | None:
    resolved = shutil.which(name)
    if not resolved:
        return None
    resolved = str(Path(resolved).resolve())
    ver = subprocess.check_output([resolved, '--version'], text=True).splitlines()[0]
    if f'clang version {major}.' not in ver:
        return None
    return resolved, ver


def find_default_font() -> Path | None:
    # Prefer SIL OFL 1.1 open-source CJK TrueType fonts first; fall back to
    # local OS system fonts for personal builds when OFL fonts are not installed.
    home = Path.home()
    candidates = (
        # SIL OFL 1.1 Noto Sans SC / CJK (TrueType / Variable TTF)
        home / 'Library/Fonts/NotoSansSC[wght].ttf',
        home / 'Library/Fonts/NotoSansSC-VF.ttf',
        home / 'Library/Fonts/NotoSansSC-Regular.ttf',
        Path('/Library/Fonts/NotoSansSC[wght].ttf'),
        Path('/Library/Fonts/NotoSansSC-VF.ttf'),
        Path('/Library/Fonts/NotoSansSC-Regular.ttf'),
        home / '.local/share/fonts/NotoSansSC[wght].ttf',
        home / '.local/share/fonts/NotoSansSC-VF.ttf',
        home / '.local/share/fonts/NotoSansSC-Regular.ttf',
        Path('/usr/share/fonts/truetype/noto/NotoSansSC[wght].ttf'),
        Path('/usr/share/fonts/truetype/noto/NotoSansSC-Regular.ttf'),
        Path('/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc'),
        Path('/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc'),
        Path('/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc'),
        # OS system CJK fallbacks (for local personal builds only)
        Path('/mnt/c/Windows/Fonts/msyh.ttc'),
        Path('/mnt/c/Windows/Fonts/msyh.ttf'),
        Path('/System/Library/Fonts/PingFang.ttc'),
        Path('/System/Library/Fonts/STHeiti Medium.ttc'),
    )
    for p in candidates:
        if p.is_file():
            return p
    return None


def assemble_flat(clang: str, src_path: Path, base_addr: int, defs: list[str], tmp: Path) -> bytes:
    obj = tmp / (src_path.stem + '.o')
    elf = tmp / (src_path.stem + '.elf')
    out_bin = tmp / (src_path.stem + '.bin')
    subprocess.run([clang, '--target=aarch64-none-elf', '-c', str(src_path), '-o', str(obj)], check=True)
    subprocess.run(['ld.lld', f'-Ttext={base_addr:#x}', *defs, str(obj), '-o', str(elf)], check=True)
    subprocess.run(['llvm-objcopy', '-O', 'binary', str(elf), str(out_bin)], check=True)
    return out_bin.read_bytes()


def audit_split_llsc_raw(buf: bytes, base_va: int) -> list[str]:
    hits = []
    n_w = len(buf) // 4
    words = struct.unpack(f'<{n_w}I', buf[:n_w * 4])
    for idx in range(max(0, n_w - 2)):
        w0 = words[idx]
        if (w0 & 0x3FFF7C00) == 0x085F7C00:
            if (words[idx + 1] >> 26) == 0x25 or (words[idx + 2] >> 26) == 0x25:
                hits.append(hex(base_va + idx * 4))
    return hits


ALIAS_DELTA_UNCACHED = 0x9CF600000
ALIAS_DELTA_CACHED = 0xDCF600000
TEXT_SCAN_LO = 0x40168000
TEXT_SCAN_HI = 0x41647000
RETIRED_ENROLL_UX = ('retired_enroll_ux_prores_scratch', 0x40A06000, 0x40A10000)


def scan_physical_aliases_dual(img: bytes, banks: list[tuple[str, int, int]]) -> dict:
    """Dual-mode physical-alias audit across 81.8 MB MAIN image:
      1. 4B-step 64-bit literal scan (both 0x0A uncached & 0x0E cached aliases)
      2. ARM64 MOVZ+MOVK register-tracking scan across .text (0x40168000..0x41647000)
    """
    alias_pages: dict[int, str] = {}
    for bname, blo, bhi in banks:
        for pg in range(blo & ~0xFFF, bhi, 0x1000):
            alias_pages[pg + ALIAS_DELTA_UNCACHED] = bname
            alias_pages[pg + ALIAS_DELTA_CACHED] = bname

    lit_hits: list[dict] = []
    mv = memoryview(img)
    n_bytes = len(img)
    for shift in (0, 4):
        n_q = (n_bytes - shift) // 8
        qview = mv[shift:shift + n_q * 8].cast('Q')
        for idx, val in enumerate(qview):
            hi32 = val >> 32
            if hi32 == 0x0A or hi32 == 0x0E:
                bname = alias_pages.get(val & ~0xFFF)
                if bname is not None:
                    lit_hits.append({
                        'src_va': hex(BASE + idx * 8 + shift),
                        'alias_va': hex(val),
                        'bank': bname,
                        'kind': 'lit_0x0A' if hi32 == 0x0A else 'lit_0x0E',
                    })

    mov_hits: list[dict] = []
    text_off = TEXT_SCAN_LO - BASE
    text_words = mv[text_off:TEXT_SCAN_HI - BASE].cast('I')
    regs: dict[int, tuple[int, int]] = {}
    for i, w in enumerate(text_words):
        if (w & 0xDF800000) != 0xD2800000:
            continue
        op = w & 0xFF800000
        reg = w & 31
        sh = ((w >> 21) & 3) * 16
        imm16 = ((w >> 5) & 0xFFFF) << sh
        if op == 0xD2800000:  # MOVZ Xd
            regs[reg] = (imm16, i)
        elif op == 0xF2800000:  # MOVK Xd
            prev = regs.get(reg)
            if prev is not None and (i - prev[1]) <= 24:
                val = (prev[0] & ~(0xFFFF << sh)) | imm16
                regs[reg] = (val, i)
                hi32 = val >> 32
                if hi32 == 0x0A or hi32 == 0x0E:
                    bname = alias_pages.get(val & ~0xFFF)
                    if bname is not None:
                        mov_hits.append({
                            'pc': hex(TEXT_SCAN_LO + i * 4),
                            'alias_va': hex(val),
                            'bank': bname,
                            'kind': 'mov_0x0A' if hi32 == 0x0A else 'mov_0x0E',
                        })
    return {
        'banks_scanned': len(banks),
        'alias_pages': len(alias_pages) // 2,
        'literal_hits': lit_hits,
        'movz_movk_hits': mov_hits,
        'total_hits': len(lit_hits) + len(mov_hits),
    }


BIRD_AF_UNITS = ('rules/bird_all.c', 'bird_task.c', 'bird_hooks.c', 'bird_packet.c')


def required_paths_for_plan(plan: dict) -> list[Path]:
    """Return every repository-local source path required by the given build plan."""
    r = REPO_ROOT
    req: list[Path] = [
        # Core
        r / 'core/package/z8_package.py',
        r / 'core/pipeline/share_tables.py',
        r / 'core/include/z8_nf_shared.h',
        r / 'core/include/z8_af_photo_layout.h',
        r / 'core/include/z8_p0_dcf_cap.h',
        r / 'core/include/z8_ai_ui_abi.h',
        r / 'core/include/z8_pbface.h',
        r / 'core/display/native_display.c',
        r / 'core/display/include/z8_display_vg.h',
        r / 'core/runtime/pb-fix37/hooks.S',
        r / 'core/runtime/pb-fix37/z8_c2_slot36_dispatch.c',
        r / 'core/runtime/pb-fix37/z8_c2_slot36_dispatch_tramp.S',
        r / 'core/runtime/cardslot/cardslot.c',
        r / 'core/runtime/cardslot/paths.h',
        CORE2,
        r / 'core/runtime/ext_menu/ext_cfg.c',
        r / 'core/runtime/ext_menu/ext_menu_ui.c',
        r / 'core/runtime/ext_menu/ext_help.h',
        r / 'core/runtime/ext_menu/ext_help.inc',
        r / 'core/runtime/ext_menu/af_follow.h',
        r / 'core/runtime/ext_menu/ext_menu_ro_tables.c',
        r / 'core/runtime/ext_menu/gen_ext_menu_tables.py',
        r / 'core/layer0/layer0_provider.c',
        r / 'core/layer0/photo_workspace.c',
        r / 'core/layer0/lut_hooks.S',
        r / 'core/layer0/neon_sentinel.c',
        r / 'core/layer0/photo_flight.c',
        r / 'core/layer0/smp.c',
        r / 'core/layer0/v71r7_lut_abi.h',
        # Required modules
        r / 'modules/live-photo/src/runtime.c',
        r / 'modules/live-photo/src/hangfix_hooks.json',
        r / 'modules/live-photo/src/codec/pair_journal.c',
        r / 'modules/live-photo/src/codec/mp_pack.c',
        r / 'modules/live-photo/src/codec/mp_pack.h',
        r / 'modules/live-photo/neon_scale/live_scale_neon.c',
        r / 'modules/live-photo/legacy/movie_hook.c',
        r / 'modules/live-photo/legacy/movie_hook.ld',
        r / 'modules/live-photo/legacy/liveplan.S',
        r / 'modules/live-photo/legacy/livefbh.S',
        r / 'modules/live-photo/hooks/patch_review_call.py',
        r / 'modules/live-photo/hooks/patch_shutter_calls.py',
        r / 'modules/live-photo/hooks/callsite-guards-r5.json',
        r / 'modules/filmsim-hdf/build_filmsim_objs.sh',
        r / 'modules/filmsim-hdf/src/photo/z8_hdf_async.c',
        r / 'modules/filmsim-hdf/src/photo/z8_hdf_async.h',
        r / 'modules/filmsim-hdf/filmsim_section.ld.inc',
        r / 'modules/filmsim-hdf/patch_photo_v69.py',
        r / 'modules/filmsim-hdf/patch_xm6_elf0_stage0.py',
        r / 'modules/c64-slots/tools/z8_slots_image.py',
        r / 'modules/c64-slots/tools/z8_slots_layout.py',
        r / 'modules/c64-slots/tools/patch_c64_imenu_ui.py',
        r / 'modules/c64-slots/src/slotcard.c',
        r / 'modules/portrait-video/tools/z8_orientation_unlock.py',
        r / 'modules/portrait-video/tools/video_layout_v2.py',
        r / 'modules/portrait-video/tools/portrait_gate_patch.py',
        r / 'modules/portrait-video/overlay52/apply_portrait52.py',
        r / 'modules/portrait-video/overlay52/evf_layout.py',
        r / 'modules/portrait-video/overlay52/layout_data.py',
        r / 'modules/portrait-video/overlay52/lcd_layout.py',
        r / 'modules/portrait-video/overlay53/portrait53.py',
        r / 'modules/portrait-video/crop-fix/crop_fix.S',
        r / 'modules/portrait-video/crop-fix/aspect_fix.S',
        r / 'modules/portrait-video/crop-fix/aspect_fix_stock.S',
        r / 'modules/portrait-video/portrait_pb/patch_portrait_pb.py',
        r / 'modules/sq-video/src/sq_engine.c',
        r / 'modules/sq-video/src/pack_tiles.py',
        r / 'modules/sq-video/src/sq_tiles.h',
        r / 'modules/sq-video/src/sq_native_ui.c',
        r / 'modules/sq-video/src/sq_hooks.S',
        r / 'modules/sq-video/src/gen_sq_native_tables.py',
        # AI AF & VIP Face Priority modules (C 4.64)
        r / 'modules/ai-af/include/z8_subject_select_abi.h',
        r / 'modules/ai-af/include/z8_async_af_telem.h',
        r / 'modules/ai-af/z8_ai_res_guard.h',
        r / 'modules/ai-af/z8_ai_async_loader.c',
        r / 'modules/ai-af/z8_ipu_oneshot_snap.c',
        r / 'modules/ai-af/z8_ipu_snap_trampoline.S',
        r / 'modules/ai-af/z8_ipu_dir_lock.S',
        r / 'modules/ai-af/z8_subject_policy_v2.c',
        r / 'modules/ai-af/z8_allinone_probe.c',
        r / 'modules/ai-af/z8_route_b_loader.c',
        r / 'modules/ai-af/z8_cv_thresh.c',
        r / 'modules/ai-af/z8_cv_thresh_trampoline.S',
        r / 'modules/ai-af/z8_hook_b1_af_roi.c',
        r / 'modules/ai-af/z8_hook_b1_trampoline.S',
        r / 'modules/ai-af/z8_facenp_runtime.c',
        r / 'modules/ai-af/z8_facenp_neon.c',
        r / 'modules/ai-af/z8_face_geom_v2.c',
        r / 'modules/ai-af/z8_hd_crop.h',
        r / 'modules/ai-af/z8_hd_crop.c',
        r / 'modules/ai-af/z8_hd_crop_neon.c',
        r / 'modules/ai-af/z8_c2_hd.h',
        r / 'modules/ai-af/z8_c2_hd.c',
        r / 'modules/ai-af/m1/z8_auto_hd_decode.h',
        r / 'modules/ai-af/m1/z8_auto_hd_decode.c',
        r / 'modules/ai-af/m1/z8_m1_u384_arm64.c',
        r / 'modules/face-priority/include/z8_faceprio_abi.h',
        r / 'modules/face-priority/include/z8_p0_mbox_abi.h',
        r / 'modules/face-priority/p0_reid_fsm.h',
        r / 'modules/face-priority/p0_reid_body_fsm.h',
        r / 'modules/face-priority/p0_reid_body_fsm.c',
        r / 'modules/face-priority/el1_hook/z8_faceprio_hook.c',
        r / 'modules/face-priority/el1_hook/z8_faceprio_trampoline.S',
        r / 'modules/face-priority/integration/z8_faceprio_worker.c',
        r / 'modules/face-priority/integration/z8_xm6_c2_probe.c',
        r / 'modules/face-priority/integration/z8_face_c2_zoom.h',
        r / 'modules/face-priority/integration/z8_face_c2_zoom.c',
        r / 'modules/face-priority/integration/z8_people_async_coord.h',
        r / 'modules/face-priority/integration/z8_people_async_coord.c',
        r / 'modules/face-priority/reid_engine/z8_nv12_crop.c',
        r / 'modules/face-priority/reid_engine/z8_reid_engine.c',
        r / 'modules/face-priority/reid_engine/z8_reid_neon_kernels.c',
        r / 'modules/face-priority/reid_engine/z8_facenp_v3_stem_neon.h',
        r / 'modules/face-priority/reid_engine/z8_facenp_v3_stem_neon.c',
        r / 'modules/face-priority/bodynp/z8_bodynp_abi.h',
        r / 'modules/face-priority/bodynp/z8_bodynp_runtime.h',
        r / 'modules/face-priority/bodynp/z8_bodynp_runtime.c',
        r / 'modules/face-priority/bodynp/z8_bodynp_neon.c',
        r / 'modules/face-priority/a1a/z8_land5_int8.c',
        r / 'modules/face-priority/a1a/z8_land5_neon.c',
        r / 'modules/face-priority/a1a/z8_sim_align.c',
        r / 'modules/face-priority/a1a/z8_a1a_reid.c',
        r / 'modules/face-priority/a1a/z8_a1a_neon.c',
        r / 'modules/face-priority/ui/fp_f2_ui.h',
        r / 'modules/face-priority/ui/fp_f2_ui.c',
        r / 'modules/face-priority/ui/fp_f2_ro_tables.c',
        r / 'modules/face-priority/ui/fp_f2_tables.json',
        r / 'modules/face-priority/ui/gen_fp_f2_tables.py',
        r / 'modules/face-priority/ui/p0_ui_labels.h',
        r / 'modules/face-priority/ui/p0_face_grid.h',
        r / 'modules/face-priority/ui/p0_face_grid.c',
        r / 'modules/face-priority/ui/p0_strict_enroll.h',
        r / 'modules/face-priority/ui/p0_strict_enroll.c',
        r / 'modules/face-priority/ui/p0_enroll_plan.h',
        r / 'modules/face-priority/ui/p0_enroll_plan.c',
        r / 'modules/face-priority/ui/z8_p0_ux_bridge.h',
        r / 'modules/face-priority/ui/z8_p0_ux_bridge.c',
        r / 'modules/face-priority/ui/z8_ai_bluebox.c',
        r / 'modules/face-priority/ui/z8_ai_bluebox_trampoline.S',
        r / 'modules/face-priority/ui/z8_enroll_hud_card.c',
        r / 'modules/face-priority/ui/face_outline.h',
        r / 'core/font-cjk/face_outlines.py',
        r / 'modules/face-priority/ui/z8_voice_prompt.c',
        r / 'modules/face-priority/ui/z8_face_vault.c',
        r / 'modules/face-priority/ui/z8_face_inspector.c',
        r / 'core/include/z8_diag_d1.h',
        r / 'core/diag/z8_diag_d1.c',
        r / 'core/diag/z8_diag_d2_photo.inc',
        r / 'tools/z8_diag_decode.py',
        r / 'tools/z8_photo_af_replay.py',
    ]

    if plan['xm6_dsp_enabled']:
        req += [
            CORE2.with_name('text_z8c2reid_0x42124500.bin'),
            r / 'modules/filmsim-hdf/xm6_coexist/text_z8fx_0x418c4580.bin',
            r / 'modules/filmsim-hdf/xm6_coexist/rodata_idm_0x0003bc40.bin',
            r / 'modules/filmsim-hdf/xm6_coexist/coexist_manifest.json',
        ]
    if plan['font_cjk_enabled']:
        req += [
            r / 'core/font-cjk/build_cjk_hif.py',
            r / 'core/font-cjk/patch_v68.py',
            r / 'core/font-cjk/v68_patch_code.c',
        ]
    if plan['lut_3d_enabled']:
        req += [
            r / 'modules/lut-3d/lut_core/cube.c',
            r / 'modules/lut-3d/lut_core/cube_frame.c',
            r / 'modules/lut-3d/lut_core/cube_frame_neon.c',
            r / 'modules/lut-3d/lut_core/layer0_color.c',
            r / 'modules/lut-3d/lut_core/layer0_color_neon.c',
            r / 'modules/lut-3d/lut_core/lut_runtime.c',
            r / 'modules/lut-3d/lut_menu/photo_catalog.c',
            r / 'modules/lut-3d/lut_menu/photo_journal.c',
            r / 'modules/lut-3d/lut_menu/photo_ui.c',
            r / 'modules/lut-3d/lut_menu/photo_worker.c',
            r / 'modules/lut-3d/lut_menu/photo_menu_ro_tables.c',
            r / 'modules/lut-3d/lut_menu/gen_photo_menu_tables.py',
        ]
    else:
        req += [
            r / 'modules/lut-3d/stub/lut_stub.c',
        ]
    if plan.get('usb_diag_enabled'):
        req += [
            r / 'modules/usb-diag/el1/z8_nf_ptp.h',
            r / 'modules/usb-diag/el1/z8_nf_ptp.c',
            r / 'modules/usb-diag/el1/z8_nf_ptp_trampoline.S',
            r / 'modules/usb-diag/el1/z8_hil_ctrl.h',
            r / 'modules/usb-diag/el1/z8_hil_ctrl.c',
            r / 'modules/usb-diag/host/z8_ptp_link.py',
            r / 'modules/usb-diag/host/z8_nf_probe.py',
            r / 'modules/usb-diag/host/z8_hil_ctl.py',
        ]
    else:
        req += [
            r / 'modules/usb-diag/stub/usb_diag_stub.c',
        ]
    if plan.get('bird_af_enabled'):
        req += [r / 'modules/bird-af' / name for name in (*BIRD_AF_UNITS, 'bird_link.h')]
        req += [r / 'modules/bird-af/rules' / name for name in (
            'bird.h', 'bird_math.h', 'bird_tune.h', 'bird_inside.h', 'bird_rules.c', 'bird_motion.c', 'bird_focus.c')]
    else:
        req += [
            r / 'modules/bird-af/stub/bird_af_stub.c',
        ]
    if plan['compat_nfp_enabled']:
        req += [
            r / 'compat/nfp/manifest.json',
            r / 'compat/nfp/relocate_nfp.py',
            r / 'compat/nfp/apply_nfp.py',
        ]
    if plan.get('compat_spaf_enabled'):
        req += [
            r / 'compat/spaf/relocate_spaf.py',
            r / 'compat/spaf/NOTICE.md',
        ]
    return req


def check_paths_for_plan(plan: dict) -> list[str]:
    return [str(p.relative_to(REPO_ROOT)) for p in required_paths_for_plan(plan) if not p.is_file()]


def _build_cardslot_cave(clang: str, out_dir: Path) -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    src_path = REPO_ROOT / 'core/runtime/cardslot/cardslot.c'
    cave_base, cave_end = 0x401FE300, 0x401FEF00
    wrappers = {
        'open':    (0x402DD4F8, 'str x22, [sp, #-0x30]!',     'f60f1df8'),
        'remove':  (0x402DDA4C, 'str x20, [sp, #-0x20]!',     'f40f1ef8'),
        'rename':  (0x402DD9FC, 'stp x21, x20, [sp, #-0x20]!', 'f553bea9'),
        'opendir': (0x402DDC6C, 'stp x21, x20, [sp, #-0x20]!', 'f553bea9'),
        'mkdir':   (0x402DDBDC, 'str x20, [sp, #-0x20]!',     'f40f1ef8'),
        'read':    (0x402DD6C8, 'stp x25, x24, [sp, #-0x40]!', 'f963bca9'),
        'write':   (0x402DD78C, 'sub sp, sp, #0x60',          'ff8301d1'),
    }
    tramp = ['.section .text.tramp,"ax"']
    defs = {}
    for name, (entry, insn, _) in wrappers.items():
        tramp += [f'.globl o_{name}', '.balign 4', f'o_{name}:', '  ' + insn, f'  b BODY_{name}']
        defs['BODY_' + name] = entry + 4
    (out_dir / 'tramp.s').write_text('\n'.join(tramp) + '\n', encoding='utf-8')
    (out_dir / 'cave.ld').write_text(
        f'SECTIONS {{\n  . = {cave_base:#x};\n'
        '  .text : { *(.text.tramp) *(.text*) }\n'
        f'  .paths {CS_PATHS:#x} : {{ *(.paths) *(.rodata*) }}\n'
        '  /DISCARD/ : { *(.comment) *(.note*) *(.ARM.attributes) *(.data*) *(.bss*) }\n}\n',
        encoding='utf-8',
    )
    cflags = [
        '--target=aarch64-none-elf', '-Oz', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-mgeneral-regs-only', '-mstrict-align', '-fno-pic',
        '-fno-asynchronous-unwind-tables', '-fno-unwind-tables', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
    ]
    subprocess.run([clang, *cflags, '-c', str(src_path), '-o', str(out_dir / 'c.o')], check=True)
    subprocess.run([clang, '--target=aarch64-none-elf', '-c', str(out_dir / 'tramp.s'), '-o', str(out_dir / 't.o')], check=True)
    ld_cmd = ['ld.lld', '-T', str(out_dir / 'cave.ld'), '-e', 'hook_open',
              '-o', str(out_dir / 'cave.elf'), str(out_dir / 't.o'), str(out_dir / 'c.o')]
    for k, v in defs.items():
        ld_cmd += ['--defsym', f'{k}={v:#x}']
    subprocess.run(ld_cmd, check=True)
    subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.text',
                    str(out_dir / 'cave.elf'), str(out_dir / 'cave.bin')], check=True)
    subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.paths',
                    str(out_dir / 'cave.elf'), str(out_dir / 'paths.bin')], check=True)
    paths = (out_dir / 'paths.bin').read_bytes()
    if not 0 < len(paths) <= CS_LIMIT - CS_PATHS or audit_split_llsc_raw(paths, CS_PATHS):
        raise ValueError(f'Invalid cardslot paths bank ({len(paths)} bytes)')
    cave = (out_dir / 'cave.bin').read_bytes()
    assert len(cave) <= cave_end - cave_base, f'cardslot cave overflow: {len(cave)}'
    nm = subprocess.check_output(['llvm-nm', '--defined-only', str(out_dir / 'cave.elf')], text=True)
    syms = {l.split()[2]: int(l.split()[0], 16) for l in nm.splitlines() if len(l.split()) == 3}
    assert syms.get('o_open') == 0x401FE300 and syms.get('o_opendir') == 0x401FE318, f'cardslot raw tramp drifted: {syms}'
    hooks = {}
    for name, (entry, insn, orig_hex) in wrappers.items():
        target = syms['hook_' + name]
        hooks[name] = {
            'entry': hex(entry), 'orig_insn': insn, 'orig_hex': orig_hex,
            'branch': enc_branch(entry, target, link=False).hex(), 'target': hex(target),
        }
    (out_dir / 'manifest.json').write_text(json.dumps({
        'schema': 'z8-extended.cardslot/v1',
        'paths_base': hex(CS_PATHS), 'paths_bytes': len(paths), 'paths_sha256': sha256_bytes(paths),
        'cave_base': hex(cave_base), 'cave_bytes': len(cave),
        'cave_sha256': sha256_bytes(cave), 'hooks': hooks,
    }, indent=2) + '\n', encoding='utf-8')
    return out_dir


def _parse_depfile(dep_text: str) -> list[str]:
    text = dep_text.replace('\\\r\n', ' ').replace('\\\n', ' ')
    m = re.search(r'(?<!\\):', text)
    if m:
        text = text[m.end():]
    deps: list[str] = []
    cur: list[str] = []
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch == '\\' and i + 1 < n and text[i + 1] in (' ', '\t', '#', '$', '\\'):
            cur.append(text[i + 1])
            i += 2
            continue
        if ch in (' ', '\t', '\r', '\n'):
            if cur:
                deps.append(''.join(cur))
                cur.clear()
            i += 1
            continue
        cur.append(ch)
        i += 1
    if cur:
        deps.append(''.join(cur))
    seen: set[str] = set()
    return [d for d in deps if d and not (d in seen or seen.add(d))]


class _ParallelCompiler:
    """Thread-pool compiler with header-aware (-MD -MF) SHA-256 object cache."""

    def __init__(self, cache_dir: Path, compiler_version: str, *, use_cache: bool = True, max_workers: int = 0) -> None:
        self.cache_dir = cache_dir
        self.compiler_version = compiler_version
        self.use_cache = use_cache and os.environ.get('Z8_NO_CACHE', '0') != '1'
        self.max_workers = max_workers if max_workers > 0 else max(1, os.cpu_count() or 4)
        self.jobs: list[tuple[list[str], Path]] = []
        self._lock = threading.Lock()
        self._sha_memo: dict[str, tuple[int, str] | None] = {}

    def _sig(self, path_str: str) -> tuple[int, str] | None:
        with self._lock:
            if path_str in self._sha_memo:
                return self._sha_memo[path_str]
        try:
            data = Path(path_str).read_bytes()
            sig: tuple[int, str] | None = (len(data), hashlib.sha256(data).hexdigest())
        except OSError:
            sig = None
        with self._lock:
            self._sha_memo[path_str] = sig
        return sig

    def add(self, cmd: list[str], out_obj: Path) -> Path:
        self.jobs.append((list(cmd), Path(out_obj)))
        return Path(out_obj)

    def _key(self, cmd: list[str]) -> str:
        canon: list[str] = []
        skip = False
        for tok in cmd:
            if skip:
                skip = False
                continue
            if tok == '-o':
                skip = True
                continue
            canon.append(tok)
        return hashlib.sha256(json.dumps([self.compiler_version, canon], separators=(',', ':')).encode()).hexdigest()[:32]

    def _run_one(self, job: tuple[list[str], Path]) -> bool:
        cmd, out_obj = job
        out_obj.parent.mkdir(parents=True, exist_ok=True)
        if not self.use_cache:
            subprocess.run(cmd, check=True)
            return False
        key = self._key(cmd)
        meta_path = self.cache_dir / f'{key}.json'
        cached_o = self.cache_dir / f'{key}.o'
        if meta_path.is_file() and cached_o.is_file():
            try:
                deps = json.loads(meta_path.read_text(encoding='utf-8')).get('deps', {})
                if deps and all(
                    (sig := self._sig(dp)) is not None and sig[0] == exp[0] and sig[1] == exp[1]
                    for dp, exp in deps.items()
                ):
                    shutil.copy2(cached_o, out_obj)
                    return True
            except Exception:
                pass
        fd, dep_name = tempfile.mkstemp(prefix='z8ext_dep_', suffix='.d', dir=str(self.cache_dir))
        os.close(fd)
        dep_path = Path(dep_name)
        try:
            subprocess.run([*cmd, '-MD', '-MF', str(dep_path)], check=True)
            deps_map: dict[str, list] = {}
            if dep_path.is_file():
                for dp in _parse_depfile(dep_path.read_text(encoding='utf-8', errors='replace')):
                    rp = str(Path(dp).resolve())
                    sig = self._sig(rp)
                    if sig is not None:
                        deps_map[rp] = [sig[0], sig[1]]
            if deps_map and out_obj.is_file():
                tid = f'{os.getpid()}.{threading.get_ident()}'
                tmp_o = self.cache_dir / f'.{key}.{tid}.o.tmp'
                tmp_m = self.cache_dir / f'.{key}.{tid}.json.tmp'
                shutil.copy2(out_obj, tmp_o)
                os.replace(tmp_o, cached_o)
                tmp_m.write_text(json.dumps({'deps': deps_map}) + '\n', encoding='utf-8')
                os.replace(tmp_m, meta_path)
        finally:
            dep_path.unlink(missing_ok=True)
        return False

    def flush(self) -> dict[str, object]:
        if not self.jobs:
            return {'total': 0, 'hits': 0, 'compiled': 0, 'elapsed_s': 0.0}
        t0 = time.monotonic()
        if self.use_cache:
            self.cache_dir.mkdir(parents=True, exist_ok=True)
        batch = list(self.jobs)
        self.jobs.clear()
        hits = compiled = 0
        with ThreadPoolExecutor(max_workers=self.max_workers) as ex:
            for hit in ex.map(self._run_one, batch):
                if hit:
                    hits += 1
                else:
                    compiled += 1
        return {
            'total': len(batch),
            'hits': hits,
            'compiled': compiled,
            'workers': self.max_workers,
            'elapsed_s': round(time.monotonic() - t0, 3),
        }


def run_build(
    *,
    stock_pkg: Path,
    output_dir: Path,
    plan: dict,
    version: str = '04.71',
    tag: str = 'd9',
    live_clang_name: str = 'clang-21',
    movie_clang_name: str = 'clang-18',
    llvm_bin: Path | None = None,
    font_path: Path | None = None,
    with_nfp_repo: Path | None = None,
    with_nfp_bundle: Path | None = None,
    with_spaf_repo: Path | None = None,
    main_only: bool = False,
    jobs: int = 0,
    no_cache: bool = False,
) -> dict:
    """Execute full Stage 0-4 modular build from official Z_8_0311.bin."""
    if os.name != 'posix':
        raise RuntimeError('From-source AArch64 compilation requires Linux, WSL2, or POSIX LLVM 21 toolchain')

    missing = check_paths_for_plan(plan)
    if missing:
        raise FileNotFoundError(f'Missing repository paths for build plan: {missing[:5]}')

    live_clang, live_clang_ver = find_compiler(live_clang_name, 21)
    opt_movie = find_optional_compiler(movie_clang_name, 18)
    movie_clang = opt_movie[0] if opt_movie else live_clang

    lbin = (llvm_bin or Path(live_clang).parent).resolve()
    os.environ['PATH'] = str(lbin) + os.pathsep + os.environ['PATH']
    for tool in ('ld.lld', 'llvm-nm', 'llvm-objcopy', 'llvm-objdump', 'llvm-readelf'):
        if not shutil.which(tool):
            raise RuntimeError(f'Missing LLVM tool on PATH: {tool}')

    out = output_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    cc_pool = _ParallelCompiler(
        cache_dir=out / '.obj_cache',
        compiler_version=live_clang_ver,
        use_cache=not no_cache,
        max_workers=jobs,
    )
    if not shutil.which('clang-21'):
        shim_dir = out / '_tool_shims'
        shim_dir.mkdir(exist_ok=True)
        shim = shim_dir / 'clang-21'
        if not shim.exists():
            shim.symlink_to(live_clang)
        os.environ['PATH'] = str(shim_dir) + os.pathsep + os.environ['PATH']

    # ── Stage 0: Pure-EL1 Base + Self-Contained Modules (+ Optional External NFP) ──
    print('=== [Stage 0] Decoding stock Z_8_0311.bin via standalone core/package ===', flush=True)
    s0 = out / 'stage0'
    s0.mkdir(parents=True, exist_ok=True)
    (s0 / 'objects').mkdir(exist_ok=True)

    pkg = Z8Package.from_stock_file(stock_pkg)
    stock = pkg.main
    stock_main_path = s0 / 'stock.main'
    stock_main_path.write_bytes(stock)
    assert len(stock) == MAIN_BYTES and sha256_bytes(stock) == STOCK_MAIN_SHA256
    img = bytearray(stock)

    # Optional external NFP v0.5.2 compatibility composition (NON-FORK)
    nfp_receipt = None
    if plan['compat_nfp_enabled']:
        bundle_dir = with_nfp_bundle
        if bundle_dir is None:
            if with_nfp_repo is None:
                raise ValueError('compat/nfp enabled: pass --with-nfp <upstream-repo> or --with-nfp-bundle <dir>')
            print('=== [Stage 0 / compat/nfp] Relocating external upstream NikonFirmwarePatch v0.5.2 ===', flush=True)
            reloc_mod = load_mod('z8ext_relocate_nfp', REPO_ROOT / 'compat/nfp/relocate_nfp.py')
            bundle_dir = reloc_mod.build_relocated_bundle(with_nfp_repo, stock_main_path, s0 / 'nfp_relocated')
        apply_nfp = load_mod('z8ext_apply_nfp', REPO_ROOT / 'compat/nfp/apply_nfp.py')
        nfp_receipt = apply_nfp.apply(img, bundle_dir=bundle_dir)
        end = apply_nfp.compact_language_blocks(img)
        apply_nfp.verify_contract(img)
        from core.pipeline.share_tables import share as share_lang_tables
        share_lang_tables(img)
        print(f"  [compat/nfp] Interned language blocks end at {end:#x}", flush=True)
        print(f"  [compat/nfp] Applied relocated NFP v0.5.2 ({nfp_receipt['applied_v052_windows']} windows, 0 collisions)", flush=True)

    # Self-contained C64 + Portrait tools (zero dependency on z8-qemu)
    c64_tools = REPO_ROOT / 'modules/c64-slots/tools'
    portrait_tools = REPO_ROOT / 'modules/portrait-video/tools'
    sys.path[:0] = [str(c64_tools), str(portrait_tools)]
    from z8_slots_image import compose as slots_compose, copy_end_bytes, decode_copy_end, COPY_END_SITE
    from z8_slots_layout import Layout
    from z8_orientation_unlock import build_plan as build_portrait_plan

    orientation = build_portrait_plan(stock, video=True, video_portrait=True, video_file_rotation=True)['image']
    combine(stock, img, orientation, 'portrait')

    # Legacy movie hook (0x40A02000)
    movie_dir = s0 / 'movie'
    movie_dir.mkdir(exist_ok=True)
    msrc = (REPO_ROOT / 'modules/live-photo/legacy/movie_hook.c').read_text(encoding='utf-8')
    for before, after in [('0x408c0024', '0x40a02024'), ('0xa0fec3c00', '0xa10005c00'),
                          ('0xa0fec3c80', '0xa10005c80'), ('0xa0fec4000', '0xa10006000')]:
        msrc = msrc.replace(before, after)
    (movie_dir / 'hook.c').write_text(msrc, encoding='utf-8')
    subprocess.run([movie_clang, '--target=aarch64-none-elf', '-ffreestanding', '-fno-builtin',
                    '-fno-stack-protector', '-mgeneral-regs-only', '-fno-pic', '-O1',
                    '-c', str(movie_dir / 'hook.c'), '-o', str(movie_dir / 'hook.o')], check=True)
    subprocess.run(['ld.lld', '-T', str(REPO_ROOT / 'modules/live-photo/legacy/movie_hook.ld'), '-e', 'live_entry',
                    str(movie_dir / 'hook.o'), '-o', str(movie_dir / 'hook.elf')], check=True)
    subprocess.run(['llvm-objcopy', '-O', 'binary', str(movie_dir / 'hook.elf'), str(movie_dir / 'hook.bin')], check=True)
    nm_m = subprocess.check_output(['llvm-nm', '--defined-only', str(movie_dir / 'hook.elf')], text=True)
    msyms = {p[2]: int(p[0], 16) for l in nm_m.splitlines() if len(p := l.split()) == 3}
    mcode = (movie_dir / 'hook.bin').read_bytes()
    assert msyms['live_press_entry'] == 0x40A020C4
    img[0x40A02000 - BASE:0x40A02000 - BASE + len(mcode)] = mcode
    for addr, name, call in [(0x4034974C, 'live_entry', True), (0x40FDC9C8, 'live_press_entry', False),
                             (0x40C59D18, 'live_picture_entry', True), (0x40D09710, 'live_take_entry', True),
                             (0x40D09764, 'live_batch_entry', True)]:
        img[addr - BASE:addr - BASE + 4] = enc_branch(addr, msyms[name], link=call)

    # GUI object pool 1: 140 -> 240
    gui_pool_t = 0x4B13000 + (0xA0282C1A0 - 0xA02808000)
    cnt, cur, size, pad = struct.unpack_from('<HHHH', img, gui_pool_t)
    d0, u0 = struct.unpack_from('<QQ', img, gui_pool_t + 8)
    assert (cnt, size, d0, u0) == (140, 0x1C0, 0xA03296950, 0xA032A5E50)
    struct.pack_into('<HHHHQQ', img, gui_pool_t, 240, cur, 0x1C0, pad, 0xA116F0000, 0xA116F0000 + 240 * 0x1C0)
    assert img[0x40399DCC - BASE:0x40399DCC - BASE + 4].hex() == '88a78052'
    assert img[0x40399DD4 - BASE:0x40399DD4 - BASE + 4].hex() == '8811a072'
    assert img[0x40399DDC - BASE:0x40399DDC - BASE + 4].hex() == '003c8552'
    img[0x40399DCC - BASE:0x40399DCC - BASE + 4] = bytes.fromhex('08b48052')
    img[0x40399DDC - BASE:0x40399DDC - BASE + 4] = bytes.fromhex('00a08552')

    # Moved C64 (0x40B50000)
    SHIFT = 0x50000

    class Moved(Layout):
        core_code = Layout.core_code + SHIFT
        main_code = Layout.main_code + SHIFT
        media_code = Layout.media_code + SHIFT
        label_code = Layout.label_code + SHIFT
        imenu_code = Layout.imenu_code + SHIFT
        code_base = Layout.code_base + SHIFT
        boot_init = Layout.boot_init + SHIFT

    new_c64 = slots_compose(stock, Moved(64))
    for p in new_c64['patches']:
        o, e, n = p['source_offset'], p['expected'], p['replacement']
        assert bytes(img[o:o + len(e)]) == e, f'moved C64 target not free at {hex(p["address"])}'
        img[o:o + len(n)] = n
    new_blob = next(p for p in new_c64['patches'] if p['address'] == Moved.boot_init)
    nbo = new_blob['source_offset']
    blob_copy = bytearray(img[nbo:nbo + len(new_blob['replacement'])])
    p_tbl = 0x200
    tbl_entries = []
    while True:
        dest, sz = struct.unpack_from('<II', blob_copy, p_tbl)
        p_tbl += 8
        if not sz:
            break
        tbl_entries.append((dest, sz))

    def _blob_off_for_ram(ram_off):
        pos = p_tbl
        for dest, sz in tbl_entries:
            if sz & 0x80000000:
                continue  # back-copy op consumes 0 bytes from payload
            if dest <= ram_off < dest + sz:
                return pos + (ram_off - dest)
            pos += sz
        raise AssertionError(f'RAM offset {ram_off:#x} not found in C64 boot_init table')

    moved_layout = Moved(64)
    first_style_ram_off = (moved_layout.address('labels') + 0x1200 + 12) - Moved.data_base
    first_style_off = _blob_off_for_ram(first_style_ram_off)
    for k in range(275):
        p_off = first_style_off + k * 32
        assert struct.unpack_from('<H', blob_copy, p_off)[0] == 0x21F
        struct.pack_into('<H', blob_copy, p_off, 0x229)
    limit_ram_off = (moved_layout.address('status') + 0x400) - Moved.data_base
    lo = _blob_off_for_ram(limit_ram_off)
    assert struct.unpack_from('<I', blob_copy, lo)[0] == 0x40
    struct.pack_into('<I', blob_copy, lo, 9)
    img[nbo:nbo + len(blob_copy)] = blob_copy
    assert new_c64['copy_end'] <= 0x40B8A000, f"C64 boot_init overlaps CJK_EXT_2: {new_c64['copy_end']:#x}"
    copy_at = COPY_END_SITE - BASE
    end_addr = max(0x40B8A000, new_c64['copy_end'], decode_copy_end(img[copy_at:copy_at + 8]))
    img[copy_at:copy_at + 8] = copy_end_bytes(end_addr)

    # Portrait gate (tkhd/policy @ 0x401FE264) + OSD table B fix
    pg_mod = load_mod('z8ext_portrait_gate', portrait_tools / 'portrait_gate_patch.py')
    for pname in ('TKHD_POSE', 'TKHD_NEXT', 'POLICY_AND', 'POLICY_NEXT'):
        pa, phx = pg_mod.SITES[pname]
        assert img[pa - BASE:pa - BASE + 4].hex() == phx
    assert not any(img[pg_mod.CAVE - BASE:pg_mod.CAVE - BASE + 0xC0])
    pg_defs = {k: v[0] for k, v in pg_mod.SITES.items()}
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        (tdp / 'pg.s').write_text(pg_mod.CAVE_ASM, encoding='utf-8')
        subprocess.run([live_clang, '--target=aarch64-none-elf', '-c', str(tdp / 'pg.s'), '-o', str(tdp / 'pg.o')], check=True)
        ldc = ['ld.lld', f'-Ttext={pg_mod.CAVE:#x}', '-e', '_start', '-o', str(tdp / 'pg.elf'), str(tdp / 'pg.o')]
        for k, v in pg_defs.items():
            ldc += ['--defsym', f'{k}={v:#x}']
        subprocess.run(ldc, check=True)
        nm_pg = subprocess.check_output(['llvm-nm', str(tdp / 'pg.elf')], text=True)
        pg_syms = {l.split()[2]: int(l.split()[0], 16) for l in nm_pg.splitlines() if len(l.split()) == 3}
        subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.text', str(tdp / 'pg.elf'), str(tdp / 'pg.bin')], check=True)
        pg_cave = (tdp / 'pg.bin').read_bytes()
    tkhd_off = pg_syms['tkhd'] - pg_mod.CAVE
    img[0x401FE264 - BASE:0x401FE264 - BASE + len(pg_cave) - tkhd_off] = pg_cave[tkhd_off:]
    img[pg_mod.SITES['TKHD_POSE'][0] - BASE:pg_mod.SITES['TKHD_POSE'][0] - BASE + 4] = pg_mod.branch(pg_mod.SITES['TKHD_POSE'][0], pg_syms['tkhd'])
    img[pg_mod.SITES['POLICY_AND'][0] - BASE:pg_mod.SITES['POLICY_AND'][0] - BASE + 4] = pg_mod.branch(pg_mod.SITES['POLICY_AND'][0], pg_syms['policy'])

    osd_a, osd_b, osd_n, osd_r = 0x43A21A70, 0x43A3CE90, 644, 68
    ta = bytearray(img[osd_a - BASE:osd_a - BASE + osd_n * osd_r])
    for idx in range(osd_n):
        if struct.unpack_from('<I', ta, idx * osd_r + 56)[0] == 0x1F41:
            struct.pack_into('<4h', ta, idx * osd_r + 32, 252, 368, 414, 450)
    img[osd_a - BASE:osd_a - BASE + osd_n * osd_r] = ta
    img[osd_b - BASE:osd_b - BASE + osd_n * osd_r] = ta

    # Portrait V50 layout + liveplan/livefbh + meta handler + V52/V53 overlays + crop/aspect
    v50_layout = load_mod('z8ext_v50_layout', portrait_tools / 'video_layout_v2.py')
    for address, fields, landscape, _ in v50_layout.rows(stock):
        if any(fields[8:10]) or not any(fields[6:8]):
            continue
        packed = struct.pack('<4h', *v50_layout.portrait_rect(fields[14], landscape))
        for delta in (0, 0x1B420):
            at = address + delta + 32 - BASE
            img[at:at + 8] = packed
    hist_s, hist_e = 0x4041B248 - BASE, 0x4041B2C4 - BASE
    assert bytes(img[hist_s:hist_e]) == stock[hist_s:hist_e]
    img[hist_s:hist_e] = HIST_CODE_V50

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        for src_name, cave, hook, orig_hex, is_bl, defs in [
            ('liveplan.S', 0x401FD000, 0x402F3264, '092c4029', False, ['--defsym=fw_resume=0x402f3268']),
            ('livefbh.S',  0x401FD100, 0x402F3C54, '086d1c12', True,  []),
        ]:
            code = assemble_flat(live_clang, REPO_ROOT / 'modules/live-photo/legacy' / src_name, cave, defs, tdp)
            assert img[hook - BASE:hook - BASE + 4].hex() == orig_hex
            assert len(code) <= 0x100 and not any(img[cave - BASE:cave - BASE + len(code)])
            img[cave - BASE:cave - BASE + len(code)] = code
            img[hook - BASE:hook - BASE + 4] = enc_branch(hook, cave, link=is_bl)

        mp = tdp / 'meta.s'
        mp.write_text('.text\nmov w10, #0x7461\nmovk w10, #0x6d65, lsl #16\ncmp w0, w10\nmov w0, #6\ncsel w0, wzr, w0, eq\nret\n')
        mcode2 = assemble_flat(live_clang, mp, 0x401FD200, [], tdp)
        assert img[0x40CEA514 - BASE:0x40CEA514 - BASE + 4].hex() == 'e0071f32'
        img[0x401FD200 - BASE:0x401FD200 - BASE + len(mcode2)] = mcode2
        img[0x40CEA514 - BASE:0x40CEA514 - BASE + 4] = enc_branch(0x40CEA514, 0x401FD200, link=True)

    p52_dir = REPO_ROOT / 'modules/portrait-video/overlay52'
    sys.path.insert(0, str(p52_dir))
    import apply_portrait52 as ap52_mod
    import lcd_layout as lcd52_mod
    pre_p52 = bytes(img)
    ap52_mod.PIN = sha256_bytes(pre_p52)
    p52_edits = ap52_mod.make_edits(pre_p52)
    for x in lcd52_mod.plan(pre_p52):
        a = x['address']
        old_rec = pre_p52[a - BASE:a - BASE + 68]
        new_rec = bytearray(old_rec)
        struct.pack_into('<4h', new_rec, 32, *x['new'])
        p52_edits.append(dict(x, address=hex(a), expected=old_rec.hex(), replacement=bytes(new_rec).hex()))
    for e in p52_edits:
        o = int(e['address'], 16) - BASE
        assert bytes(img[o:o + 68]) == bytes.fromhex(e['expected'])
        img[o:o + 68] = bytes.fromhex(e['replacement'])

    p53_dir = REPO_ROOT / 'modules/portrait-video/overlay53'
    sys.path.insert(0, str(p53_dir))
    import portrait53 as p53_mod
    pre_p53 = bytes(img)
    p53_mod.PIN = sha256_bytes(pre_p53)
    img_p53, _ = p53_mod.apply(pre_p53, pre_p53)
    img = bytearray(img_p53)

    # crop_fix + NFP-aware aspect_fix
    crop_dir = REPO_ROOT / 'modules/portrait-video/crop-fix'
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        crop_payload = assemble_flat(live_clang, crop_dir / 'crop_fix.S', 0x4019FF40, ['--defsym=fw_crop_resume=0x40cf7d0c'], tdp)
        assert len(crop_payload) <= 128 and not any(img[0x4019FF40 - BASE:0x4019FFC0 - BASE])
        assert img[0x40CF7D08 - BASE:0x40CF7D0C - BASE] == bytes.fromhex('692a0079')
        img[0x4019FF40 - BASE:0x4019FF40 - BASE + len(crop_payload)] = crop_payload
        img[0x40CF7D08 - BASE:0x40CF7D0C - BASE] = enc_branch(0x40CF7D08, 0x4019FF40, link=False)

        aspect_src = crop_dir / ('aspect_fix.S' if plan['compat_nfp_enabled'] else 'aspect_fix_stock.S')
        aspect_payload = assemble_flat(live_clang, aspect_src, 0x4019FFC0, [], tdp)
        assert len(aspect_payload) <= 64 and not any(img[0x4019FFC0 - BASE:0x401A0000 - BASE])
        img[0x4019FFC0 - BASE:0x4019FFC0 - BASE + len(aspect_payload)] = aspect_payload
        img[0x407138D0 - BASE:0x407138D4 - BASE] = enc_branch(0x407138D0, 0x4019FFC0, link=False)

    # EVF Pool #6 superset (0x1C2000) + C64 i-menu UI + optional XM6 DSP
    for addr, old_ws, new_w in [
        (0x40CF4620, (0x5283000D, 0x529B000D, 0x5284000D), 0x5284000D),
        (0x40CF4630, (0x72A002AD, 0x72A0030D, 0x72A0038D), 0x72A0038D),
    ]:
        off = addr - BASE
        assert struct.unpack_from('<I', img, off)[0] in old_ws
        struct.pack_into('<I', img, off, new_w)

    patch_c64_ui = load_mod('z8ext_patch_c64_ui', c64_tools / 'patch_c64_imenu_ui.py')
    patch_c64_ui.apply(img)

    core2 = load_mod('z8ext_core2', CORE2)
    if plan['xm6_dsp_enabled']:
        patch_xm6 = load_mod('z8ext_patch_xm6', REPO_ROOT / 'modules/filmsim-hdf/patch_xm6_elf0_stage0.py')
        xm6_meta = patch_xm6.apply(img, payload_dir=REPO_ROOT / 'modules/filmsim-hdf/xm6_coexist')
        patch_xm6.verify(img, xm6_meta)
        core2.apply(img)

    # Pure-EL1 z8_display_lib (0x401A0000..0x401A3000) + cardslot (0x401FE300).
    # pb-fix37 (0x40196000..0x4019F020) is linked in Stage 1 right after payload.elf
    # so it can import z8_pbface_* / z8_p0_direct_* directly; Stage 0 links z8_display_lib
    # against 5 deterministic placeholder addresses inside 0x40196000..0x40196014, which
    # Stage 1 relocates to the exact linked pb_output_* targets.
    common_cflags = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-mgeneral-regs-only', '-mstrict-align', '-moutline', '-mno-outline-atomics',
        '-ffunction-sections', '-fdata-sections', '-Wall', '-Wextra', '-Werror',
    ]
    pb_dir = REPO_ROOT / 'core/runtime/pb-fix37'
    disp_dir = REPO_ROOT / 'core/display'
    inc_dir = REPO_ROOT / 'core/include'
    disp_inc = disp_dir / 'include'

    disp_objs = []
    for name in ('memory.c', 'scene.c', 'native_vg_call.S', 'native_display.c',
                 'display_profile.c', 'fx_glyph_export.c', 'slots_shutdown.c'):
        o = s0 / 'objects' / f'disp_{name}.o'
        disp_objs.append(o)
        if name.endswith('.S'):
            cmd = [live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(disp_dir / name), '-o', str(o)]
        else:
            extra = ['-DFX_FREESTANDING'] if name == 'memory.c' else []
            cmd = [live_clang, *common_cflags, *extra, '-I', str(disp_inc), '-I', str(inc_dir),
                   '-c', str(disp_dir / name), '-o', str(o)]
        cc_pool.add(cmd, o)
    cc_pool.flush()

    pb_stub_addrs = {
        'pb_output_target_enabled':    0x40196000,
        'pb_output_target_enable':     0x40196004,
        'pb_output_backing_rectangle': 0x40196008,
        'pb_output_initialize_global': 0x4019600C,
        'pb_output_valid':             0x40196010,
    }
    ld0 = s0 / 'stage0_disp.ld'
    ld0.write_text(
        '\n'.join(f'{k} = {v:#x};' for k, v in pb_stub_addrs.items()) + """
ENTRY(fx_native_display_attach_global)
SECTIONS {
  . = 0x401a0000;
  .disp : { KEEP(*disp_display_profile.c.o(.rodata*)) *disp_*.o(.text* .rodata*) }
  ASSERT(. <= 0x401a3000, "z8_display_lib overflow (0x401A3000..0x401B0000 reserved for .ai_core)")
  .data : { *(.data*) }
  .bss  : { *(.bss*) *(COMMON) }
  ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "no writable RX state")
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
""",
        encoding='utf-8',
    )
    elf0 = s0 / 'stage0_disp.elf'
    keep_syms = [
        'fx_memset', 'fx_memcpy', 'fx_memmove', 'fx_memcmp', 'fx_glyph',
        'fx_ram_copy', 'fx_ram_zero', 'fx_ram_equal',
        'fx_scene_validate', 'fx_native_vg_create_path',
        'fx_native_display_attach_global', 'fx_native_display_detach',
        'fx_native_display_global_ready', 'fx_native_display_capabilities',
        'fx_native_current_view',
        'fx_native_display_is_current', 'fx_native_display_is_current_locked',
        'fx_native_display_present', 'fx_native_display_profile',
        'fx_slots_shutdown', 'memcpy', 'memmove', 'memset', 'memcmp',
    ]
    subprocess.run(['ld.lld', '--gc-sections', *(f'--undefined={s}' for s in keep_syms),
                    '-T', str(ld0), *map(str, disp_objs), '-o', str(elf0)], check=True)
    nm0 = subprocess.check_output(['llvm-nm', '--defined-only', str(elf0)], text=True)
    s0_syms = {p[2]: int(p[0], 16) for l in nm0.splitlines() if len(p := l.split()) == 3}
    s0_syms.update(pb_stub_addrs)
    disp_bin_path = s0 / 'disp.bin'
    subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.disp', str(elf0), str(disp_bin_path)], check=True)
    disp_blob = disp_bin_path.read_bytes()
    img[0x401A0000 - BASE:0x401A0000 - BASE + len(disp_blob)] = disp_blob

    cs_dir = _build_cardslot_cave(live_clang, s0 / 'cardslot')
    cs_man = json.loads((cs_dir / 'manifest.json').read_text(encoding='utf-8'))
    cs_paths = (cs_dir / 'paths.bin').read_bytes()
    if any(img[CS_PATHS - BASE:CS_LIMIT - BASE]):
        raise ValueError('Cardslot paths bank already occupied')
    img[CS_PATHS - BASE:CS_PATHS - BASE + len(cs_paths)] = cs_paths
    cs_cave = (cs_dir / 'cave.bin').read_bytes()
    img[0x401FE300 - BASE:0x401FE300 - BASE + len(cs_cave)] = cs_cave
    for h in cs_man['hooks'].values():
        at = int(h['entry'], 16)
        assert img[at - BASE:at - BASE + 4].hex() == h['orig_hex']
        img[at - BASE:at - BASE + 4] = bytes.fromhex(h['branch'])

    stamp_build_id(img)
    s0_main = s0 / 'stage0.main'
    s0_main.write_bytes(img)
    print(f'  [Stage 0 DONE] stage0.main SHA-256 = {sha256_bytes(img)}', flush=True)

    # ── Stage 1: Modular Pure-EL1 Payload (LUT enabled OR zero-overhead stub) ──
    print(f"=== [Stage 1] Compiling modular EL1 payload (lut-3d={'ON' if plan['lut_3d_enabled'] else 'STUB'}, usb-diag={'ON' if plan.get('usb_diag_enabled') else 'OFF/STUB'}) ===", flush=True)
    s1 = out / 'stage1'
    obj = s1 / 'objects'
    obj.mkdir(parents=True, exist_ok=True)

    live_src = REPO_ROOT / 'modules/live-photo/src'
    neon_scale = REPO_ROOT / 'modules/live-photo/neon_scale'
    filmsim_dir = REPO_ROOT / 'modules/filmsim-hdf'
    filmsim_src = filmsim_dir / 'src'
    layer0_dir = REPO_ROOT / 'core/layer0'
    lut_core_dir = REPO_ROOT / 'modules/lut-3d/lut_core'
    lut_menu_dir = REPO_ROOT / 'modules/lut-3d/lut_menu'
    ext_menu_dir = REPO_ROOT / 'core/runtime/ext_menu'
    c64_src_dir = REPO_ROOT / 'modules/c64-slots/src'
    sq_src_dir = REPO_ROOT / 'modules/sq-video/src'
    ptp_src_dir = REPO_ROOT / 'modules/usb-diag/el1'
    ptp_stub_dir = REPO_ROOT / 'modules/usb-diag/stub'
    aio_src = REPO_ROOT / 'modules/ai-af'
    aio_inc = aio_src / 'include'
    aio_m1 = aio_src / 'm1'
    fp_src = REPO_ROOT / 'modules/face-priority'
    fp_ui = fp_src / 'ui'

    # 1a. FilmSim/HDF 15 units
    env_fs = dict(
        os.environ,
        FILMSIM_SRC=str(filmsim_src), SRC_FIX37_DIR=str(live_src),
        LAYER0_DIR=str(layer0_dir), LUT_CORE_DIR=str(lut_core_dir), LUT_MENU_DIR=str(lut_menu_dir),
        CORE_INC_DIR=str(inc_dir), DISPLAY_INC_DIR=str(disp_inc),
        OUT_DIR=str(obj), CC=live_clang,
    )
    subprocess.run(['bash', str(filmsim_dir / 'build_filmsim_objs.sh')], env=env_fs, check=True)

    # 1b. NEON scaler
    cc_pool.add([
        live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-moutline', '-std=c11',
        '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(neon_scale), '-I', str(live_src / 'capture'),
        '-c', str(neon_scale / 'live_scale_neon.c'),
        '-o', str(obj / 'filmsim_19-live_scale_neon.c.o'),
    ], obj / 'filmsim_19-live_scale_neon.c.o')

    # 1c. Live Photo 21 units
    live_units = [
        'runtime.c', 'hooks.S',
        'capture/live_capture.c', 'capture/native_capture.c', 'capture/live_stream.c',
        'ui/live_ui.c',
        'codec/live_w5enc.c', 'codec/live_h264_idr.c', 'codec/live_mov.c', 'codec/live_jpeg.c',
        'codec/live_transaction.c', 'codec/mp_pack.c', 'codec/native_files.c', 'codec/au_ring.c',
        'codec/preview_writer.c', 'codec/preview_reader.c', 'codec/live_hevc.c',
        'audio/live_audio.c', 'audio/live_audio_mov.c', 'audio/live_audio_native.c',
        'audio/live_audio_z8.c', 'audio/live_shutter_z8.c',
    ]
    live_objs = []
    for rel in live_units:
        o = obj / ('live_' + rel.replace('/', '_') + '.o')
        live_objs.append(o)
        cc_pool.add([
            live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-moutline',
            '-ffreestanding', '-fno-builtin',
            '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only', '-mstrict-align',
            '-mno-outline-atomics', '-DLA_WIDTH=1024', '-DLA_HEIGHT=680', '-DLA_RING_CAPACITY=96',
            '-DLA_SAMPLE_INTERVAL_US=25000', '-DLIVE_BITRATE=12000000', '-DLIVE_IDR_US=500000',
            '-DLIVE_ENCODE_SPEED=9', '-DLIVE_FILMSIM_POOL_HOOKS=1', '-Wall', '-Wextra', '-Werror',
            '-I', str(inc_dir), '-I', str(disp_inc), '-I', str(neon_scale), '-I', str(live_src),
            '-I', str(live_src / 'capture'), '-I', str(live_src / 'codec'),
            '-I', str(live_src / 'ui'), '-I', str(live_src / 'audio'),
            '-I', str(live_src / 'codec/freestanding'), '-I', str(layer0_dir),
            '-I', str(filmsim_src / 'runtime'), '-I', str(filmsim_src / 'include'),
            '-c', str(live_src / rel), '-o', str(o),
        ], o)
    filmsim_objs = sorted({*obj.glob('filmsim_*.o'), obj / 'filmsim_19-live_scale_neon.c.o'})

    # 1d. Core Layer 0 + optional LUT-3D (or zero-overhead stub)
    b1_common = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(inc_dir), '-I', str(layer0_dir), '-I', str(lut_core_dir),
        '-I', str(live_src / 'codec/freestanding'),
        '-I', str(filmsim_src / 'include'), '-I', str(filmsim_src / 'xm6'),
        '-I', str(filmsim_src / 'photo'), '-I', str(filmsim_src / 'pipeline'),
    ]
    b1_objs: list[Path] = []
    b2_objs: list[Path] = []
    for rel in ('neon_sentinel.c', 'photo_flight.c', 'smp.c', 'photo_workspace.c', 'layer0_provider.c'):
        o = obj / f'v71r7_b1_{rel}.o'
        b1_objs.append(o)
        cc_pool.add([live_clang, '-Oz', '-moutline', '-mgeneral-regs-only', *b1_common,
                     '-c', str(layer0_dir / rel), '-o', str(o)], o)
    o_hooks = obj / 'v71r7_b1_lut_hooks.S.o'
    b1_objs.append(o_hooks)
    cc_pool.add([live_clang, '--target=aarch64-none-elf', '-c', str(layer0_dir / 'lut_hooks.S'),
                 '-o', str(o_hooks)], o_hooks)

    if plan['lut_3d_enabled']:
        for rel in ('cube.c', 'cube_frame.c', 'layer0_color.c', 'lut_runtime.c'):
            o = obj / f'v71r7_b1_{rel}.o'
            b1_objs.append(o)
            cc_pool.add([live_clang, '-Oz', '-moutline', '-mgeneral-regs-only', *b1_common,
                         '-c', str(lut_core_dir / rel), '-o', str(o)], o)
        for rel, opt in (('cube_frame_neon.c', '-Os'), ('layer0_color_neon.c', '-Oz')):
            o = obj / f'v71r7_b1_{rel}.o'
            b1_objs.append(o)
            cc_pool.add([live_clang, opt, '-moutline', *b1_common, '-c', str(lut_core_dir / rel), '-o', str(o)], o)
        b2_flags = [
            '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-moutline', '-std=c11', '-ffreestanding', '-fno-builtin',
            '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only', '-mstrict-align',
            '-mno-outline-atomics', '-Wall', '-Wextra', '-Werror',
            '-I', str(inc_dir), '-I', str(layer0_dir), '-I', str(lut_core_dir), '-I', str(lut_menu_dir),
        ]
        for rel in ('photo_catalog.c', 'photo_journal.c', 'photo_ui.c', 'photo_worker.c', 'photo_menu_ro_tables.c'):
            o = obj / f'v71r7_b2_{rel}.o'
            b2_objs.append(o)
            cc_pool.add([live_clang, *b2_flags, '-c', str(lut_menu_dir / rel), '-o', str(o)], o)
    else:
        o_stub = obj / 'v71r7_b1_lut_stub.c.o'
        b1_objs.append(o_stub)
        cc_pool.add([live_clang, '-Oz', '-mno-outline', '-mgeneral-regs-only', *b1_common,
                     '-c', str(REPO_ROOT / 'modules/lut-3d/stub/lut_stub.c'), '-o', str(o_stub)], o_stub)

    # 1e. Ext menu + slotcard + pair_journal + optional usb-diag + sq-video + xm6_c2_probe
    ext_flags = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only', '-mstrict-align',
        '-moutline', '-mno-outline-atomics', '-Wall', '-Wextra', '-Werror',
        '-I', str(ext_menu_dir), '-I', str(c64_src_dir), '-I', str(sq_src_dir),
        '-I', str(ptp_src_dir), '-I', str(inc_dir), '-I', str(disp_inc),
        '-I', str(filmsim_src / 'include'), '-I', str(layer0_dir), '-I', str(lut_core_dir),
        '-I', str(live_src / 'ui'), '-I', str(live_src / 'codec'), '-I', str(live_src / 'codec/freestanding'),
        '-I', str(fp_src), '-I', str(fp_src / 'include'), '-I', str(fp_src / 'integration'),
        '-I', str(fp_src / 'xm6_neupro'), '-I', str(fp_src / 'reid_engine'),
        '-I', str(fp_src / 'a1a'), '-I', str(fp_ui),
        '-I', str(aio_src), '-I', str(aio_inc), '-I', str(aio_m1),
    ]
    # The optional NFP patch changes the video row order and event addresses.
    # Compile the tables from this build's Stage 0, never from another profile.
    stage0_bytes = s0_main.read_bytes()
    gen_sq = load_mod('z8ext_gen_sq', sq_src_dir / 'gen_sq_native_tables.py')
    tile_pack = load_mod('z8ext_tiles', sq_src_dir / 'pack_tiles.py')
    if tile_pack.generate() != (sq_src_dir / 'sq_tiles.h').read_text():
        raise ValueError('S&Q icon atlas is stale. Run pack_tiles.py')
    gen_sq.verify_preimages(stage0_bytes)
    gen_sq.video_source(stage0_bytes, plan['compat_nfp_enabled'])
    sq_tables = s1 / 'sq_native_ro_tables.c'
    sq_tables.write_text(gen_sq.generate_c(stage0_bytes), encoding='utf-8')
    hil_objs: list[Path] = []
    if plan.get('usb_diag_enabled'):
        hil_o = obj / 'v71nf_hil_z8_hil_ctrl.c.o'
        hil_objs.append(hil_o)
        cc_pool.add([live_clang, *ext_flags, '-c', str(ptp_src_dir / 'z8_hil_ctrl.c'), '-o', str(hil_o)], hil_o)
    diag_flags = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-std=c11', '-Oz',
        '-ffreestanding', '-fno-builtin', '-fno-pic', '-fno-stack-protector',
        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only',
        '-mstrict-align', '-mno-outline-atomics', '-Wall', '-Wextra', '-Werror',
        '-I', str(inc_dir),
        '-I', str(aio_src), '-I', str(aio_inc),
        '-I', str(fp_src / 'include'),
        '-I', str(filmsim_src / 'include'),
    ]
    diag_objs: list[Path] = []
    diag_o = obj / 'v71nf_diag_z8_diag_d1.c.o'
    diag_objs.append(diag_o)
    cc_pool.add([live_clang, *diag_flags, '-c', str(REPO_ROOT / 'core/diag/z8_diag_d1.c'), '-o', str(diag_o)], diag_o)
    ext_objs: list[Path] = []
    ext_c_srcs: list[Path] = [
        ext_menu_dir / 'ext_cfg.c',
        ext_menu_dir / 'ext_menu_ui.c',
        ext_menu_dir / 'ext_menu_ro_tables.c',
        c64_src_dir / 'slotcard.c',
        live_src / 'codec/pair_journal.c',
        (ptp_src_dir / 'z8_nf_ptp.c') if plan.get('usb_diag_enabled') else (ptp_stub_dir / 'usb_diag_stub.c'),
        sq_src_dir / 'sq_engine.c',
        sq_src_dir / 'sq_native_ui.c',
        sq_tables,
        fp_src / 'integration/z8_xm6_c2_probe.c',
        *([] if plan.get('bird_af_enabled') else [REPO_ROOT / 'modules/bird-af/stub/bird_af_stub.c']),
    ]
    for src_p in ext_c_srcs:
        o = obj / f'v71nf_ext_{src_p.name}.o'
        ext_objs.append(o)
        bird = ['-DZ8_BIRD_AF'] if src_p.name == 'ext_menu_ui.c' and plan.get('bird_af_enabled') else []          # the row of modules/bird-af
        cc_pool.add([live_clang, *ext_flags, *bird, '-c', str(src_p), '-o', str(o)], o)
    ext_asm_srcs = [sq_src_dir / 'sq_hooks.S']
    if plan.get('usb_diag_enabled'):
        ext_asm_srcs.insert(0, ptp_src_dir / 'z8_nf_ptp_trampoline.S')
    for asm_p in ext_asm_srcs:
        o = obj / f'v71nf_ext_{asm_p.name}.o'
        ext_objs.append(o)
        cc_pool.add([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(asm_p), '-o', str(o)], o)

    # Native Photo f2 Custom Controls (.fp_f2_menu) + P0 Re-ID (.face_reid_p0)
    fpf2_objs: list[Path] = []
    for rel in ('fp_f2_ui.c', 'fp_f2_ro_tables.c'):
        o = obj / f'v71nf_fpf2_{rel}.o'
        fpf2_objs.append(o)
        cc_pool.add([live_clang, *ext_flags, '-c', str(fp_ui / rel), '-o', str(o)], o)
    reid_p0_objs: list[Path] = []
    o_fgeom = obj / 'v71nf_reid_z8_face_geom_v2.c.o'
    reid_p0_objs.append(o_fgeom)
    cc_pool.add([live_clang, *ext_flags, '-c', str(aio_src / 'z8_face_geom_v2.c'), '-o', str(o_fgeom)], o_fgeom)

    # 1e2. AI AF + VIP Face Priority units (.ai_core, .face_ux, .ai_ext, .af_r113, .birdnp_v2, .face_vault, .af_aux, .face_ux_grid, .face_reid_p0, .face_ux_font, .face_ux_p0, .r463_ext)
    fp_common = [
        '-DZ8_ENROLL_DETAIL=1',
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-moutline', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(fp_src), '-I', str(fp_src / 'include'), '-I', str(fp_src / 'reid_engine'),
        '-I', str(fp_src / 'integration'), '-I', str(fp_src / 'xm6_neupro'), '-I', str(fp_src / 'a1a'),
        '-I', str(fp_src / 'bodynp'), '-I', str(fp_ui), '-I', str(aio_src), '-I', str(aio_inc), '-I', str(aio_m1),
        '-I', str(inc_dir), '-I', str(ext_menu_dir),
    ]
    aicore_objs: list[Path] = []
    for src_p, flags_u in [
        (fp_ui / 'z8_ai_bluebox.c', ext_flags),
        (fp_src / 'el1_hook/z8_faceprio_hook.c', ['-Oz', '-mgeneral-regs-only', *fp_common]),
        (fp_src / 'integration/z8_faceprio_worker.c', ['-Oz', '-mgeneral-regs-only', *fp_common]),
        (fp_src / 'reid_engine/z8_nv12_crop.c', ['-Oz', '-mgeneral-regs-only', *fp_common]),
        (fp_src / 'reid_engine/z8_reid_engine.c', ['-Oz', '-mgeneral-regs-only', *fp_common]),
        (fp_src / 'a1a/z8_land5_int8.c', ['-Oz', '-mgeneral-regs-only', '-DZ8_BAREMETAL_NEON_ONLY', *fp_common]),
        (fp_src / 'a1a/z8_sim_align.c', ['-Oz', '-mgeneral-regs-only', '-DZ8_BAREMETAL_NEON_ONLY', *fp_common]),
        (fp_src / 'a1a/z8_a1a_reid.c', ['-Oz', '-mgeneral-regs-only', '-DZ8_BAREMETAL_NEON_ONLY', *fp_common]),
        (fp_src / 'reid_engine/z8_reid_neon_kernels.c', ['-Os', '-fno-vectorize', '-fno-slp-vectorize', *fp_common]),
        (fp_src / 'a1a/z8_land5_neon.c', ['-Oz', '-fno-vectorize', '-fno-slp-vectorize', *fp_common]),
        (fp_src / 'a1a/z8_a1a_neon.c', ['-Os', '-fno-vectorize', '-fno-slp-vectorize', *fp_common]),
    ]:
        o = obj / f'v71nf_aicore_{src_p.name}.o'
        aicore_objs.append(o)
        cc_pool.add([live_clang, *flags_u, '-c', str(src_p), '-o', str(o)], o)
    for asm_p in (fp_ui / 'z8_ai_bluebox_trampoline.S', fp_src / 'el1_hook/z8_faceprio_trampoline.S'):
        o = obj / f'v71nf_aicore_{asm_p.name}.o'
        aicore_objs.append(o)
        cc_pool.add([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(asm_p), '-o', str(o)], o)
    o_p0_reid = obj / 'v71nf_reid_p0_reid_body_fsm.c.o'
    reid_p0_objs.append(o_p0_reid)
    cc_pool.add([live_clang, '-Oz', '-mgeneral-regs-only', *fp_common, '-c', str(fp_src / 'p0_reid_body_fsm.c'), '-o', str(o_p0_reid)], o_p0_reid)

    aio_common = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-moutline', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(aio_src), '-I', str(aio_inc), '-I', str(ptp_src_dir),
        '-I', str(fp_src), '-I', str(fp_src / 'include'), '-I', str(fp_src / 'integration'), '-I', str(fp_src / 'xm6_neupro'),
        '-I', str(fp_src / 'reid_engine'), '-I', str(fp_src / 'a1a'), '-I', str(fp_src / 'bodynp'), '-I', str(fp_ui),
        '-I', str(aio_m1), '-I', str(ext_menu_dir), '-I', str(inc_dir),
    ]
    aiext_objs: list[Path] = []
    for s_name in ('z8_ipu_snap_trampoline.S', 'z8_cv_thresh_trampoline.S', 'z8_ipu_dir_lock.S'):
        o = obj / f'v71nf_aiext_{s_name}.o'
        aiext_objs.append(o)
        cc_pool.add([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(aio_src / s_name), '-o', str(o)], o)
    for aio_rel in ('z8_ai_async_loader.c', 'z8_ipu_oneshot_snap.c', 'z8_subject_policy_v2.c',
                    'z8_allinone_probe.c', 'z8_route_b_loader.c', 'z8_cv_thresh.c'):
        o = obj / f'v71nf_aiext_{aio_rel}.o'
        aiext_objs.append(o)
        cc_pool.add([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(aio_src / aio_rel), '-o', str(o)], o)

    r10_objs: list[Path] = []
    o_b1_s = obj / 'v71nf_r10_z8_hook_b1_trampoline.S.o'
    r10_objs.append(o_b1_s)
    cc_pool.add([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(aio_src / 'z8_hook_b1_trampoline.S'), '-o', str(o_b1_s)], o_b1_s)
    o_b1 = obj / 'v71nf_r10_z8_hook_b1_af_roi.c.o'
    r10_objs.append(o_b1)
    cc_pool.add([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(aio_src / 'z8_hook_b1_af_roi.c'), '-o', str(o_b1)], o_b1)
    o_fnp_neon = obj / 'v71nf_r10_z8_facenp_neon.c.o'
    r10_objs.append(o_fnp_neon)
    cc_pool.add([live_clang, '-Oz', '-fno-vectorize', '-fno-slp-vectorize', *aio_common, '-c', str(aio_src / 'z8_facenp_neon.c'), '-o', str(o_fnp_neon)], o_fnp_neon)
    r10m_objs = [obj / 'v71nf_r10m_z8_facenp_runtime.c.o']
    cc_pool.add([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(aio_src / 'z8_facenp_runtime.c'), '-o', str(r10m_objs[0])], r10m_objs[0])

    # Index the same immutable HIF records that the final image will contain (cached by font + script SHA-256).
    face_index_args = []
    if plan['font_cjk_enabled']:
        fp = font_path.resolve() if font_path else find_default_font()
        if not fp or not fp.is_file():
            raise RuntimeError('No CJK font found; pass --font /path/to/font.ttc or --skip-fontzh')
        s3 = out / 'stage3'
        s3_fonts = s3 / 'fonts'
        s3_fonts.mkdir(parents=True, exist_ok=True)
        font_zh = REPO_ROOT / 'core/font-cjk'
        font_key = hashlib.sha256(
            (sha256_file(fp) + sha256_file(font_zh / 'build_cjk_hif.py') + STOCK_MAIN_SHA256).encode()
        ).hexdigest()[:24]
        font_stamp = s3_fonts / '.cjk_cache_key'
        if (
            no_cache
            or not (s3_fonts / 'cjk_ext_1.hif').is_file()
            or not (s3_fonts / 'cjk_ext_2.hif').is_file()
            or not font_stamp.is_file()
            or font_stamp.read_text(encoding='utf-8').strip() != font_key
        ):
            subprocess.run([
                sys.executable, '-B', str(font_zh / 'build_cjk_hif.py'),
                '--stock-main', str(stock_main_path), '--ttf', str(fp), '--out-dir', str(s3_fonts),
            ], check=True)
            font_stamp.write_text(font_key + '\n', encoding='utf-8')
        face_index_args = ['--extra', str(s3_fonts)]
    subprocess.run([sys.executable, '-B', str(REPO_ROOT / 'core/font-cjk/face_outlines.py'),
                    str(stock_main_path), str(obj / 'face_hif.h'), *face_index_args], check=True)
    enrux_objs = [obj / 'v71nf_enrux_z8_enroll_hud_card.c.o']
    cc_pool.add([live_clang, *ext_flags, '-DZ8_FACE_HIF', '-I', str(obj), '-c', str(fp_ui / 'z8_enroll_hud_card.c'), '-o', str(enrux_objs[0])], enrux_objs[0])
    fv_objs: list[Path] = []
    for src_p in (fp_ui / 'z8_voice_prompt.c', fp_ui / 'z8_face_vault.c', fp_ui / 'p0_vault_auto_migrate.c'):
        o = obj / f'v71nf_fv_{src_p.name}.o'
        fv_objs.append(o)
        cc_pool.add([live_clang, *ext_flags, '-c', str(src_p), '-o', str(o)], o)

    # Core 2 HD (.core2_hd), BODYNP V1 + FACENP V3 NEON (.bodynp_v1), People Async/Zoom (.face_c2_zoom)
    core2_hd_objs: list[Path] = []
    for src_p in (aio_m1 / 'z8_m1_u384_arm64.c', aio_m1 / 'z8_auto_hd_decode.c', aio_src / 'z8_c2_hd.c',
                  aio_src / 'z8_hd_crop.c'):
        o = obj / f'v71nf_c2hd_{src_p.name}.o'
        core2_hd_objs.append(o)
        cc_pool.add([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(src_p), '-o', str(o)], o)

    # Birds: ALWAYS retain -mstrict-align across all 4 units (EL1 uncached DRAM safety).
    # - bird_packet.c & bird_hooks.c (EL1 hooks): pure scalar integer (-mgeneral-regs-only).
    # - rules/bird_all.c, bird_task.c (CPU1 worker): FP/NEON permitted.
    bird_objs: list[Path] = []
    bird_common = [f for f in aio_common if f != '-std=c11'] + ['-std=gnu17']
    for name in BIRD_AF_UNITS if plan.get('bird_af_enabled') else ():
        o = obj / f'v71nf_bird_{Path(name).name}.o'
        bird_objs.append(o)
        if name in ('bird_packet.c', 'bird_hooks.c'):
            bird_uflags = ['-Oz', '-mgeneral-regs-only']
        else:
            bird_uflags = ['-Oz', '-ffp-contract=off', '-fno-math-errno']
        cc_pool.add([
            live_clang, *bird_uflags, *bird_common,
            '-c', str(REPO_ROOT / 'modules/bird-af' / name), '-o', str(o),
        ], o)

    fp_neon_common = [f for f in fp_common if f != '-moutline'] + ['-mno-outline']
    bodynp_objs: list[Path] = []
    for src_p, flags_u in [
        (fp_src / 'bodynp/z8_bodynp_runtime.c', ['-Oz', '-mgeneral-regs-only', '-DZ8_BODYNP_BAREMETAL_NEON_ONLY', *fp_common]),
        (fp_src / 'bodynp/z8_bodynp_neon.c', ['-Oz', '-fno-vectorize', '-fno-slp-vectorize', *fp_neon_common]),
        (fp_src / 'reid_engine/z8_facenp_v3_stem_neon.c', ['-Oz', '-fno-vectorize', '-fno-slp-vectorize', *fp_neon_common]),
        (aio_src / 'z8_hd_crop_neon.c', ['-Oz', '-fno-vectorize', '-fno-slp-vectorize', *fp_neon_common]),
    ]:
        o = obj / f'v71nf_bnp_{src_p.name}.o'
        bodynp_objs.append(o)
        cc_pool.add([live_clang, *flags_u, '-c', str(src_p), '-o', str(o)], o)

    face_c2_zoom_objs: list[Path] = []
    for src_p in (fp_src / 'integration/z8_face_c2_zoom.c', fp_src / 'integration/z8_people_async_coord.c'):
        o = obj / f'v71nf_fc2z_{src_p.name}.o'
        face_c2_zoom_objs.append(o)
        cc_pool.add([live_clang, '-Oz', '-mgeneral-regs-only', *fp_common, '-c', str(src_p), '-o', str(o)], o)
    uxgrid_objs = [obj / 'v71nf_uxgrid_z8_face_inspector.c.o']
    cc_pool.add([live_clang, *ext_flags, '-c', str(fp_ui / 'z8_face_inspector.c'), '-o', str(uxgrid_objs[0])], uxgrid_objs[0])
    p0ux_objs: list[Path] = []
    for rel in ('p0_face_grid.c', 'p0_strict_enroll.c', 'p0_enroll_plan.c', 'z8_p0_ux_bridge.c'):
        o = obj / f'v71nf_p0ux_{rel}.o'
        p0ux_objs.append(o)
        cc_pool.add([live_clang, *ext_flags, '-c', str(fp_ui / rel), '-o', str(o)], o)
    s1_cc = cc_pool.flush()
    print(f"  [Stage 1 CC] {s1_cc['total']} units ({s1_cc['hits']} cached, {s1_cc['compiled']} compiled, {s1_cc['workers']}w) in {s1_cc['elapsed_s']}s", flush=True)

    # 1f. Link ELF (read Stage 0 bytes early to chain NFP v0.5.2 hooks dynamically)

    def _decode_s0_branch(va: int, expect_link: bool) -> int:
        w = struct.unpack_from('<I', stage0_bytes, va - BASE)[0]
        op = w >> 26
        assert op == (0x25 if expect_link else 0x05), f'Expected {"BL" if expect_link else "B"} at {va:#x}, got {w:#010x}'
        imm = ((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000
        return va + imm * 4

    writer_hex = stage0_bytes[0x40EA3638 - BASE:0x40EA363C - BASE].hex()
    live_old_writer_va = _decode_s0_branch(0x40EA3638, expect_link=True)
    assert live_old_writer_va in (0x406CC134, 0x409F262C, 0x409F32AC), (
        f'Unexpected 0x40EA3638 writer target {live_old_writer_va:#x} ({writer_hex})'
    )

    tile0_hex = stage0_bytes[0x404CC4C8 - BASE:0x404CC4CC - BASE].hex()
    sq_tile0_chain_va = None if tile0_hex == '55d94029' else _decode_s0_branch(0x404CC4C8, expect_link=False)
    banner_hex = stage0_bytes[0x404D3128 - BASE:0x404D312C - BASE].hex()
    sq_banner_chain_va = 0x404D312C if banner_hex == '150940b9' else _decode_s0_branch(0x404D3128, expect_link=False)

    req_s0 = [
        'fx_glyph',
        'fx_memset', 'fx_memcpy', 'fx_memmove', 'fx_memcmp',
        'fx_native_display_attach_global', 'fx_native_display_detach',
        'fx_native_display_is_current', 'fx_native_display_is_current_locked',
        'fx_native_display_present', 'fx_native_display_profile',
        'fx_slots_shutdown', 'memcpy', 'memmove', 'memset', 'memcmp',
    ]
    defs = {k: s0_syms[k] for k in req_s0}
    defs.update(
        live_menu_text_resume=0x4032E134, live_system_dispatch_resume=0x40D60ECC,
        live_old_movie_press=0x40A020C4, live_irq_resume=0x40E9083C,
        live_old_writer=live_old_writer_va, live_closed_resume=0x408B7C20,
        live_start_resume=0x40C26808, live_stop_resume=0x40C2681C,
        live_hold_resume=0x40C2682C, live_old_pool=0x4104356C,
        live_w5_bringup_resume=0x402F2D5C, live_pb_dec_res_stock=0x40D02CB8,
        live_stock_shutter_prepare=0x40F9CCCC,
        live_stock_shutter_fire=0x40F9CD54, sq_muxer_fps_resume=0x40D09098,
        sq_vui_fps_resume=0x402F72FC, sq_audio_mute_resume=0x407269C0,
        sq_isp_keep_resume=0x40D08518, sq_isp_drop_resume=0x40D085A0,
        sq_w5_err_resume=0x402F66F8, sq_w5_pad_resume=0x402F675C,
        sq_key_hook_resume=0x41020F84, sq_imenu_enable_resume=0x404D8CD8,
        sq_imenu_tile0_resume=0x404CC4CC, sq_imenu_banner_resume=0x404D312C,
        sq_imenu_banner_chain=sq_banner_chain_va,
        sq_c64_bmp_desc_chain=0x40B69150, sq_c64_bmp_ptr_chain=0x40B691B0,
        sq_rec_orient_lock_resume=0x4038D514, sq_muxer_b_fps_resume=0x40D212A8,
        sq_audio_mute_b_resume=0x40727C10, sq_isp_b_keep_resume=0x40D201E0,
        sq_isp_b_drop_resume=0x40D202F0, sq_nctg_fps_resume=0x406D2904,
        sq_nctg_cap_fps_resume=0x406D29D8, sq_pb_set_cfg_stock=0x40CF3FFC,
        sq_pb_group_fix_resume=0x40CF9A08, sq_pb_ring_resume=0x402F3EBC,
        sq_imenu_activate_resume=0x4048B2C0,
        sq_g2_focus_text_resume=0x4053C72C, sq_g1_banner_text_resume=0x40523EDC,
        fp_f2_focus_text_resume=0x40535300,
        ipu_load_models_gdma_orig=0x40CA9AA0, ipu_load_models_skip_resume=0x40C9AB9C,
        ipu_load_one_resume=0x40C9AC0C,
        pb_m1_orig_ani_parser=0x40FE76A8, pb_m1_orig_veh_parser=0x40FE7E68,
        m1_rom_open=0x402DD4F8, m1_rom_close=0x402DD558, m1_rom_read=0x402DD6C8,
        m1_rom_fw_clean=0x40D2B8B8, m1_rom_civac=0x40D2B9C8,
        m1_rom_alloc=0x40D2C408, m1_rom_free=0x40D2C448, m1_rom_arm2dsp=0x40CB6B50,
        z8_faceprio_commit_resume=0x40FF8174, z8_enroll_s2_full_req_stock=0x40FB875C,
    )
    excl = (
        '*filmsim_*.o *v71r7_b1_*.o *v71r7_b2_*.o *v71nf_ext_*.o '
        '*v71nf_fpf2_*.o *v71nf_reid_*.o *v71nf_uxgrid_*.o *v71nf_p0ux_*.o '
        '*v71nf_aicore_*.o *v71nf_aiext_*.o *v71nf_r10_*.o *v71nf_r10m_*.o '
        '*v71nf_enrux_*.o *v71nf_fv_*.o *v71nf_c2hd_*.o *v71nf_bnp_*.o *v71nf_bird_*.o *v71nf_fc2z_*.o *v71nf_hil_*.o *v71nf_diag_*.o'
    )
    filmsim_inc_body = (filmsim_dir / 'filmsim_section.ld.inc').read_text(encoding='utf-8')
    filmsim_inc_body = filmsim_inc_body.replace(
        '*filmsim_0*.o(.text*)',
        '*v71nf_aicore_z8_sim_align.c.o(.text.sim_warp_nv12_common .text.z8_land5_align_face_64x64_rgb0) *filmsim_0*.o(.text*)',
    ).replace(
        '*filmsim_1*.o(.text*)',
        '*filmsim_1*.o(.text*) *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_get_state)',
    )
    reserve = {
        b['name']: (int(b['lo'], 16), int(b['hi'], 16))
        for b in plan['banks']
        if b['name'].startswith('reserve_')
    }
    if len(reserve) != 9:
        raise ValueError(f'Expected 9 reserve_* banks in plan, got {len(reserve)}')
    guard_lo, guard_hi = 0x40B0E000, 0x40B10000
    nfp_reserved_guards = (
        ('NFP ap_state',            0x4097F000, 0x40980000),
        ('NFP pixelshift',          0x40990000, 0x409B0000),
        ('NFP Log workspace',       guard_lo,   guard_hi),
        ('NFP Log icon table',      0x40B20000, 0x40B45000),
    )
    for bank in plan['banks']:
        blo, bhi = int(bank['lo'], 16), int(bank['hi'], 16)
        for glabel, glo, ghi in nfp_reserved_guards:
            if blo < ghi and bhi > glo:
                raise ValueError(f"Bank {bank['name']} overlaps {glabel} ({glo:#x}..{ghi:#x})")
    if (any(stage0_bytes[0x401FF200 - BASE:0x401FFF80 - BASE])
            or any(stage0_bytes[0x40A2F900 - BASE:0x40A30000 - BASE])
            or any(stage0_bytes[0x40B7F000 - BASE:0x40B8A000 - BASE])):
        raise ValueError('diag_d1/diag_p2_fzh/csp occupied before linking')
    if plan.get('usb_diag_enabled') and any(stage0_bytes[0x40ADD000 - BASE:0x40AE6000 - BASE]):
        raise ValueError('hil_lab is occupied before linking')
    for name, (lo, hi) in reserve.items():
        if any(stage0_bytes[lo - BASE:hi - BASE]):
            raise ValueError(f'{name} is occupied before linking')
    bird_af_in_lut = bool(plan.get('bird_af_in_lut_banks'))
    if plan.get('bird_af_enabled') and not bird_af_in_lut and (
        any(stage0_bytes[0x408C0000 - BASE:0x408C6000 - BASE])
        or any(stage0_bytes[0x40974000 - BASE:0x40976000 - BASE])
        or any(stage0_bytes[0x40A20000 - BASE:0x40A24000 - BASE])
        or any(stage0_bytes[0x40A30000 - BASE:0x40A32000 - BASE])
    ):
        raise ValueError('bird_af banks occupied before linking')
    hil_lab_sec = """
  .hil_lab 0x40add000 : {
    *v71nf_hil_*.o(.text* .hil_* .r463_* .af_* .ai_* .face_* .enroll_* .ext_* .pbf462*)
    *v71nf_ext_z8_nf_ptp.c.o(.text* .r463_* .ai_* .face_* .ext_*)
    *v71nf_ext_z8_nf_ptp_trampoline.S.o(.text*)
    *(.hil_lab .hil_lab.*)
    . = ALIGN(16);
    *v71nf_hil_*.o(.rodata*)
    *v71nf_ext_z8_nf_ptp.c.o(.rodata*)
  }
  ASSERT(. <= 0x40ae6000, "hil_lab bank 0x40ADD000..0x40AE6000 exhausted")
""" if plan.get('usb_diag_enabled') else ""

    bird_af_section_main = '' if bird_af_in_lut else """
  .bird_af 0x408c0000 : {
    *v71nf_bird_bird_all.c.o(.text.bird_step .text.aim .text.lives .text.read_look .text.sum .text.is_head .text.bird_trial .text.gain .text.follows .text.lock .text.found .text.bird_window .text.bird_patch_* .text.bird_sight_* .text.bird_picture .text.bird_grey)
    . = ALIGN(16);
    *v71nf_bird_bird_all.c.o(.rodata*)
  }
  ASSERT(. <= 0x408c6000, "bird_af bank 0x408C0000..0x408C6000 exhausted")
"""
    bird_af_section_mid = '' if bird_af_in_lut else """
  .bird_af_mid 0x40974000 : {
    *v71nf_bird_bird_all.c.o(.text.bird_follow .text.vote .text.bird_parts)
  }
  ASSERT(. <= 0x40976000, "bird_af_mid bank 0x40974000..0x40976000 exhausted")
"""
    bird_af_section_hi = '' if bird_af_in_lut else """
  .bird_af_hi 0x40a20000 : {
    *v71nf_bird_bird_hooks.c.o(.text*)
    *v71nf_bird_bird_all.c.o(.text.bird_answer .text.match .text.bird_start .text.bird_again .text.bird_stays .text.bird_proven .text.bird_aim .text.bird_between .text.bird_ask* .text.bird_glide .text.bird_in_area .text.bird_sighted .text.bird_focus_start .text.bird_follow_start .text.a* .text.b* .text.c* .text.d* .text.e* .text.f* .text.g* .text.h* .text.i* .text.k* .text.l*)
    . = ALIGN(16);
    *v71nf_bird_bird_hooks.c.o(.rodata*)
  }
  ASSERT(. <= 0x40a24000, "bird_af_hi bank 0x40A20000..0x40A24000 exhausted")
"""
    bird_af_section_aux = '' if bird_af_in_lut else """
  .bird_af_aux 0x40a30000 : {
    *v71nf_bird_bird_all.c.o(.text*)
    . = ALIGN(16);
    *v71nf_bird_bird_all.c.o(.rodata*)
  }
  ASSERT(. <= 0x40a32000, "bird_af_aux bank 0x40A30000..0x40A32000 exhausted")
"""
    bird_in_lut_menu_text = """
    *v71nf_bird_bird_all.c.o(.text.bird_step .text.aim .text.lives .text.read_look .text.sum .text.is_head .text.bird_trial .text.gain .text.follows .text.lock .text.found .text.bird_window .text.bird_patch_* .text.bird_sight_* .text.bird_picture .text.bird_grey)
    *v71nf_bird_bird_all.c.o(.text.bird_answer .text.match .text.bird_start .text.bird_again .text.bird_stays .text.bird_proven .text.bird_aim .text.bird_between .text.bird_ask* .text.bird_glide .text.bird_in_area .text.bird_sighted .text.bird_focus_start .text.bird_follow_start)
    *v71nf_bird_bird_all.c.o(.text.a* .text.c* .text.d* .text.e* .text.f* .text.g* .text.h* .text.i* .text.j* .text.k* .text.l* .text.m* .text.n* .text.o* .text.p* .text.q* .text.r* .text.s* .text.t* .text.u* .text.w* .text.x* .text.y* .text.z* .text.OUTLINED_*)""" if bird_af_in_lut else ''
    bird_in_lut_menu_ro = '\n    *v71nf_bird_bird_all.c.o(.rodata*)' if bird_af_in_lut else ''
    bird_in_lut_core_text = """
    *v71nf_bird_bird_hooks.c.o(.text*)
    *v71nf_bird_bird_all.c.o(.text*)""" if bird_af_in_lut else ''
    bird_in_lut_core_ro = """
    *v71nf_bird_bird_hooks.c.o(.rodata*)
    *v71nf_bird_bird_all.c.o(.rodata*)""" if bird_af_in_lut else ''
    ld1_body = f"""
ENTRY(live_ui_system_dispatch)
SECTIONS {{
  .core2_hd 0x4018e000 : {{
    *v71nf_c2hd_z8_c2_hd.c.o(.core2_hd.text.bhaf_b1 .core2_hd.text.bhaf_ext .core2_hd.text.bhaf_p3 .core2_hd.text.bhaf_grid .core2_hd.text.bhaf_req .text*)
    *v71nf_ext_z8_xm6_c2_probe.c.o(.core2_hd .core2_hd.*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_restore_* .text.m1_arm_to_dsp32 .text.m1_crc32_update)
    *v71nf_ext_ext_cfg.c.o(.text.ext_cfg_clear_lut)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.z8_ai_loader_start_slot)
    *live_codec_mp_pack.c.o(.af_r113.r116.mp)
    *v71nf_bird_*.o(EXCLUDE_FILE(*v71nf_bird_bird_all.c.o *v71nf_bird_bird_hooks.c.o) .text*)
    . = ALIGN(16);
    *v71nf_c2hd_z8_c2_hd.c.o(.core2_hd.rodata*)
    *v71nf_bird_*.o(EXCLUDE_FILE(*v71nf_bird_bird_all.c.o *v71nf_bird_bird_hooks.c.o) .rodata*)
  }}
  ASSERT(. <= 0x40195000, "core2_hd bank 0x4018E000..0x40195000 exhausted")
{bird_af_section_main}

  /* Series 41 + j10/k1..k5 dedicated placement in zero-collision reserve banks
   * (MUST follow .core2_hd 0x4018e000 so lowest VMA 0x4018e000 anchors ELF file offsets!) */
  .reserve_font_a 0x4094b000 : {{
    *v71nf_fv_p0_vault_auto_migrate.c.o(.text* .face_vault.migrate* .rodata*)
    *v71nf_aicore_z8_faceprio_worker.c.o(.face_vault.migrate*)
    *v71nf_reid_z8_face_geom_v2.c.o(.text.z8_face_gallery_v2_find_same_template_dual .text.z8_face_gallery_v2_upsert_dual_gated .text.z8_face_gallery_v2_upsert_adaptive_gated .text.z8_face_crop_sharpness_y .text.z8_face_gallery_v2_reset_adaptive)
    *v71nf_p0ux_p0_enroll_plan.c.o(.text* .face_ux* .rodata*)
    *v71nf_bird_bird_all.c.o(.text.bird_read .text.weigh_cell .text.learn)
    *v71r7_b1_layer0_provider.c.o(.reserve_slot_a.l0_pvtr .reserve_slot_c.l0_pvtr .reserve_slot_c.l0_cold .reserve_slot_d.l0_pvtr)
    *filmsim_02-z8_hdf_kernels.c.o(.rodata.hdf_srgb_lin_lo .rodata.hdf_srgb_lin_hi)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .reserve_font_a .reserve_font_a.*)
  }}
  ASSERT(SIZEOF(.reserve_font_a) <= 0x6000, "reserve_font_a overflow")

  .reserve_lang_a 0x40acfb00 : {{
    *v71nf_reid_p0_reid_fsm.c.o(.text* .face_reid_p0* .rodata*)
    *v71nf_reid_p0_reid_body_fsm.c.o(.face_c2_zoom .face_c2_zoom.* .text.p0_reid_classify_face_tier* .face_reid_p0.text.p0_reid_classify_face_tier*)
    *v71nf_reid_z8_face_geom_v2.c.o(.text.z8_face_gallery_v2_stamp_bundle .text.z8_face_gallery_v2_audit_bundle .text.z8_face_gallery_v2_find_dup .text.z8_face_gallery_v2_add_template)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.z8_ai_select_face_backend)
    *v71nf_aicore_z8_nv12_crop.c.o(.text*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_people_worker_step .face_c2_zoom.text.fhb_ensure_body_model .face_c2_zoom.text.z8_fhb1_fill_p0_body_obs)
    *filmsim_10-z8_hdf_async.c.o(.text.z8_hdf_async_hard_suspend .text.z8_hdf_async_on_cleanup .text.z8_hdf_async_on_card_change .text.hda_claim_slot_for_capture .text.z8_hdf_async_release_if_dormant)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .reserve_lang_a .reserve_lang_a.*)
  }}
  ASSERT(SIZEOF(.reserve_lang_a) <= 0x3300, "reserve_lang_a overflow")

  .reserve_lang_b 0x40ad9400 : {{
    *v71nf_aiext_z8_cv_thresh.c.o(.text.z8_cv_thresh_eval_s1)
    *v71nf_aiext_z8_allinone_probe.c.o(.text.aio_try_start_next_queued)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text.pol_apply_part_stabilization)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_parse_diag_req .text.z8_m1_* .text.m1_active_* .text.m1_ho_* .text.m1_micro_settle .text.m1_handoff_wait_step .text.m1_get_asy .text.m1_get_ahd1 .text.m1_check_req_reload_and_safe .text.m1_arm_disarm_or_restore .text.m1_sync_summary_word .text.m1_delta_u32 .text.m1_read_menu_c2_word .text.m1_is_photo_mode_now .text.m1_str_eq .text.m1_alloc .text.OUTLINED_*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .reserve_lang_b .reserve_lang_b.*)
  }}
  ASSERT(SIZEOF(.reserve_lang_b) <= 0x3c00, "reserve_lang_b overflow")
{hil_lab_sec}

  .reserve_lang_c 0x40aef900 : {{
    *filmsim_20-z8_xm6_bridge.c.o(.rodata*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.rodata*)
    *v71nf_reid_p0_reid_body_fsm.c.o(.text.p0_reid_body_fsm_step* .face_reid_p0.text.p0_reid_body_fsm_step*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .reserve_lang_c .reserve_lang_c.*)
  }}
  ASSERT(SIZEOF(.reserve_lang_c) <= 0x3300, "reserve_lang_c overflow")

  .reserve_slot_a 0x40b55000 : {{
    *v71nf_c2hd_z8_hd_crop.c.o(.core2_hd.text.hd_crop* .text* .rodata*)
    *v71nf_bnp_z8_hd_crop_neon.c.o(.nv12_bgr_neon* .text* .rodata*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o *v71r7_b1_layer0_provider.c.o) .reserve_slot_a .reserve_slot_a.*)
  }}
  ASSERT(SIZEOF(.reserve_slot_a) <= 0x3000, "reserve_slot_a overflow")

  .reserve_slot_b 0x40b5b000 : {{
    *(.menu_aux.c2vid .menu_aux.c2vid.*)
    *live_codec_mp_pack.c.o(.rodata*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .reserve_slot_b .reserve_slot_b.*)
  }}
  ASSERT(SIZEOF(.reserve_slot_b) <= 0x1000, "reserve_slot_b overflow")

  .reserve_slot_c 0x40b5e000 : {{
    *v71nf_aicore_z8_faceprio_worker.c.o(.core2_hd .core2_hd.*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o *v71r7_b1_layer0_provider.c.o) .reserve_slot_c .reserve_slot_c.*)
  }}
  ASSERT(SIZEOF(.reserve_slot_c) <= 0x1000, "reserve_slot_c overflow")

  .reserve_slot_d 0x40b63000 : {{
    *v71nf_c2hd_z8_c2_hd.c.o(.core2_hd_aux.j4)
    *filmsim_15-z8_native_filmsim_photo.c.o(.text.z8_nfsp_prepare_generation)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o *v71r7_b1_layer0_provider.c.o) .reserve_slot_d .reserve_slot_d.*)
  }}
  ASSERT(SIZEOF(.reserve_slot_d) <= 0x1000, "reserve_slot_d overflow")

  /* Keep scalar helpers together for relocation-aware safe ICF.
     No folding of externally addressed entries or writable objects. */
  .shared_helpers 0x401b0000 : {{
    *(.text.c2p_make_fen_path .text.fp_make_fen_path .text.ai_make_slot_path_ex .text.aio_make_fen_path)
    *(.text.c2p_copy_bytes .text.ai_copy_bytes_fast .text.snap_copy_fast .text.rb_copy_u64 .text.m1_scalar_copy)
    *(.text.z8_part_get_rect .text.z8_asy1_get .text.bind_wide .text.sq_bind_wide)
    *(.text.fnp_to_cached_va .text.bnp_to_cached_va .text.fp_to_cached_va .text.fnp_dcache_civac .text.bnp_dcache_civac)
    *(.text.nf_now_us .text.w_now_us .text.native_now_us .text.hil_now_us .text.c2p_now_us .text.ldr_now_us .text.rb_now_us)
    *(.text.fnp_rd_u32_le .text.fp_v3_rd_u32_le .text.m1_rd_u32_le .text.rb_rd_u32_le)
    *(.text.c2p_zero_bytes .text.gm_zero_bytes .text.ai_zero_bytes .text.snap_zero_bytes .text.bh_zero .text.fhb_zero)
    *(.text.z8_zf_grain_fold_seed .text.z8_xm6_fold_grain_seed .text.istr_u32 .text.gstr_u32)
  }}
  .live_shutter 0x4019f020 : {{ *(EXCLUDE_FILE({excl}) .live_shutter) }}
  ASSERT(. <= 0x4019ff40, "Live shutter bank exhausted")

  /* Shared extension language blocks end below this page-aligned bank. */
  .menu_aux 0x40a78000 : {{
    *v71nf_ext_ext_menu_ui.c.o(.menu_help.zh .menu_help.tc .menu_help.ja)
    *v71nf_aicore_z8_faceprio_hook.c.o(.text.fp_sync_shadow_from_dv)
    *v71nf_ext_ext_menu_ui.c.o(.text.ext_menu_activate)
    *live_runtime.c.o(.text.live_event_wrap)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.ldr_parse_first_chunk_hdr)
    *v71nf_ext_z8_xm6_c2_probe.c.o(.r463_ext)
    *v71nf_uxgrid_z8_face_inspector.c.o(.text.z8_face_insp_is_active)
    *v71nf_reid_p0_reid_body_fsm.c.o(.face_c2_zoom.text.p0b_shadow_anchor_xy)
    *filmsim_14-filmsim_runtime.c.o(.r463_ext.stillbusy)
    *v71nf_ext_z8_nf_ptp.c.o(.text.z8_nf_ptp_init .text.z8_nf_ptp_disconnect .text.z8_nf_ptp_enable .text.z8_nf_ptp_hello .text.z8_nf_ptp_submit .text.z8_nf_ptp_fetch .text.z8_nf_ptp_control .text.z8_nf_ptp_extend_operations .rodata*)
    *(.menu_aux.c2vid .menu_aux.c2vid.*)
    *(.menu_aux.mp .menu_aux.mp.*)
  }}
  ASSERT(. <= 0x40a7f000, "menu_aux collides with playback icons")

  .ai_core 0x401a3000 : {{
    *v71nf_aicore_z8_ai_bluebox*.o(.text*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.fhb_run_one_body_crop_and_infer)
    *v71nf_aicore_z8_faceprio*.o(.text*)
    *v71nf_aicore_z8_reid*.o(.text*)
    *v71nf_aicore_z8_land5*.o(.text*)
    *v71nf_aicore_z8_a1a*.o(.text*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text.pol_apply_part_stabilization)
    *filmsim_15-z8_native_filmsim_photo.c.o(.text.z8_nfsp_prepare_generation)
    *filmsim_10-z8_hdf_async.c.o(.ai_core.r111.hda_defer .ai_core.r111.hda_identity)
    *(EXCLUDE_FILE(*filmsim_10-z8_hdf_async.c.o) .ai_core.r111*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_on_* .face_c2_zoom.text.z8_fhb1_ensure_bodynp_probes .face_c2_zoom.text.fhb_state_get)
    *v71nf_ext_ext_cfg.c.o(.text.ext_cfg_reset_lut_preview)
    . = ALIGN(16);
    *v71nf_aicore_*.o(.rodata*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.rodata*)
  }}
  ASSERT(. <= 0x401b0000, "AI core bank 0x401A3000..0x401B0000 exhausted")

  .ext_menu ALIGN(0x401b0000 + SIZEOF(.shared_helpers), 16) : {{
    *filmsim_17-photo_hooks.c.o(.r463_ext)
    *filmsim_14-filmsim_runtime.c.o(.text.filmsim_live_worker_entry)
    *filmsim_14-filmsim_runtime.c.o(.text.filmsim_runtime_playback_enter .text.filmsim_photo_worker_step)
    *v71nf_aicore_z8_sim_align.c.o(.text.z8_nv12_crop_land5_roi_48x48_rgb0 .text.sim_sample_uv_q8)
    *v71nf_ext_*.o(EXCLUDE_FILE(*v71nf_ext_z8_nf_ptp.c.o) .text*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text.pol_extract_cand)
    *filmsim_20-z8_xm6_bridge.c.o(.text*)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.text.b1_probe_box_cells)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_dispatch_* .text.m1_prepare_* .text.m1_decode_* .text.m1_validate_* .text.m1_verify_*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.fhb_ensure_body_model)
    *v71nf_reid_z8_face_geom_v2.c.o(.text.z8_face_gallery_v2_from_v1 .text.z8_face_gallery_v2_to_v1)
    *v71nf_bnp_z8_bodynp_runtime.c.o(.bodynp_v1.text.z8_bodynp_infer_neon .bodynp_v1.text.bnp_mbconv_res_neon .bodynp_v1.text.z8_bodynp_tpl_update_ema)
    *(.ext_menu .ext_menu.*)
    *(.filmsim.pw)
    . = ALIGN(16);
    *v71nf_ext_*.o(EXCLUDE_FILE(*v71nf_ext_z8_nf_ptp.c.o) .rodata*)
    *filmsim_20-z8_xm6_bridge.c.o(.rodata*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.rodata*)
  }}
  ASSERT(. <= 0x401e1000, "ext_menu bank exhausted")

  . = 0x401e2000;
  .text : {{
    *filmsim_17-photo_hooks.c.o(.text.z8_np_hook_review_scaler)
    *filmsim_10-z8_hdf_async.c.o(.text.z8_hdf_async_worker_step .text.z8_hdf_async_on_thumbnail .text.hda_builtin_grade_job .text.hda_validate_source_plane .text.hda_ensure_work_slab)
    *(EXCLUDE_FILE({excl}) .text*)
    *v71nf_reid_z8_face_geom_v2.c.o(.text.z8_face_gallery_v2_audit_bundle .text.z8_face_crop_sharpness_y .text.z8_face_gallery_v2_find_dup .text.z8_face_gallery_v2_reset_adaptive .text.z8_face_gallery_v2_add_template)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_write_out_param)
    *(.af_r113.r116.r126 .album_entry)
  }}
  .rodata : {{
    *(EXCLUDE_FILE({excl}) .rodata*)
  }}
  live_primary_end = .;
  ASSERT(live_primary_end <= 0x401fcd00, "live_primary collides with PortraitPB")

  .live_extra 0x401fd218 : {{
    *(EXCLUDE_FILE({excl}) .live_extra)
    *v71nf_c2hd_z8_c2_hd.c.o(.live_extra.bhaf)
  }}
  ASSERT(. <= 0x401fe000, "live_extra exhausted")

  .diag_p2_fzh 0x401ff200 : {{
    *(.diag_p2_fzh .diag_p2_fzh.*)
  }}
  ASSERT(. <= 0x401fff80, "diag_p2_fzh bank 0x401FF200..0x401FFF80 exhausted")

  /* Bank .face_ux (0x40958000..0x40960000, 32 KiB) -- retires & zeroes 0x40A06000..0x40A10000 */
  .face_ux 0x40958000 : {{
    *v71nf_enrux_*.o(.text*)
    *filmsim_10-z8_hdf_async.c.o(.text.z8_hdf_async_on_resize .text.z8_hdf_async_on_wait .text.z8_hdf_async_on_thumbnail_resize .text.z8_hdf_async_notify_dcf_closed)
    *v71nf_aicore_z8_nv12_crop.c.o(.text*)
    *(.enroll_ux.r111*)
    *(.enroll_ux.wire*)
    *(.face_ux .face_ux.text*)
    . = ALIGN(16);
    *(.face_ux.rodata*)
  }}
  ASSERT(. <= 0x40960000, "face_ux bank 0x40958000..0x40960000 exhausted")

  .core2_hd_aux 0x40965000 : {{
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_stream_bundle .text.m1_parse_diag_req .text.m1_run_diag_bootstrap .text.m1_cache_op)
    *v71nf_fc2z_z8_face_c2_zoom.c.o(.core2_hd_aux.j4)
  }}
  ASSERT(. <= 0x40966000, "core2_hd_aux bank 0x40965000..0x40966000 exhausted")
{bird_af_section_mid}
  .ai_ext 0x40976000 : {{
    *v71nf_aiext_z8_ai_async_loader.c.o(.r463_ext)
    *v71nf_aiext_z8_ipu_snap_trampoline.S.o(.text*)
    *v71nf_aiext_z8_ipu_oneshot_snap.c.o(.text*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text*)
    *v71nf_aiext_z8_cv_thresh_trampoline.S.o(.text*)
    *v71nf_aiext_z8_cv_thresh.c.o(.text.cvt_resolve_*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_select_model_for_mode)
    *v71nf_aicore_z8_sim_align.c.o(.text.OUTLINED_FUNCTION_*)
    *v71nf_bnp_z8_bodynp_neon.c.o(.bodynp_v1.text.z8_bodynp_k_stem_neon .bodynp_v1.text.bnp_stem_interior_px .bodynp_v1.text.z8_bodynp_k_dwconv3x3_neon .bodynp_v1.text.z8_bodynp_k_pwconv1x1_neon .bodynp_v1.text.z8_bodynp_k_hpool2_fc256_to_64_l2norm_neon)
    *(EXCLUDE_FILE(*v71nf_aicore_z8_ai_bluebox.c.o *v71nf_aicore_z8_faceprio_worker.c.o) .ai_ext .ai_ext.*)
    . = ALIGN(16);
    *v71nf_aiext_z8_ipu_snap_trampoline.S.o(.rodata*)
    *v71nf_aiext_z8_ipu_oneshot_snap.c.o(.rodata*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.rodata*)
    *v71nf_aiext_z8_cv_thresh_trampoline.S.o(.rodata*)
    *v71nf_aiext_z8_cv_thresh.c.o(.rodata*)
  }}
  ASSERT(. <= 0x4097ef50, "AI ext bank grew beyond 0x4097EF4F ceiling (0x4097F000 is NFP ap_state!)")

  .v71r7_lut_menu 0x40981000 : {{
    *filmsim_15-z8_native_filmsim_photo.c.o(.text.z8_nfsp_reclaim_cancelled)
    *v71r7_b2_*.o(.text*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.fhb_collect_body_cands)
    *v71nf_reid_z8_face_geom_v2.c.o(.text.z8_face_gallery_v2_stamp_bundle)
    *v71nf_r10m_*.o(.text*){bird_in_lut_menu_text}
    *(.v71r7_lut_menu .v71r7_lut_menu.*)
    . = ALIGN(16);
    *v71r7_b2_*.o(.rodata*)
    *v71nf_r10m_*.o(.rodata*)
    *v71nf_bnp_*.o(.rodata* .bodynp_v1.rodata*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.rodata*){bird_in_lut_menu_ro}
  }}
  ASSERT(. <= 0x40990000, "Bank 2 lut_menu exhausted")
{filmsim_inc_body}
  .v71r7_lut_core 0x409db000 : {{
    *filmsim_14-filmsim_runtime.c.o(.r463_ext)
    *v71r7_b1_*.o(.text*)
    *v71nf_r10_z8_facenp_neon.c.o(.text*)
<<<<<<< ours
    *v71nf_bnp_z8_facenp_v3_stem_neon.c.o(.bodynp_v1* .text*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .v71r7_lut_core .v71r7_lut_core.text*)
=======
    *v71nf_bnp_z8_facenp_v3_stem_neon.c.o(.bodynp_v1* .text*){bird_in_lut_core_text}
    *(.v71r7_lut_core .v71r7_lut_core.text*)
>>>>>>> theirs
    . = ALIGN(16);
    *v71r7_b1_*.o(.rodata*)
    *v71nf_r10_z8_facenp_neon.c.o(.rodata*){bird_in_lut_core_ro}
    *(.v71r7_lut_core.rodata*)
    . = ALIGN(4);
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .v71r7_lut_core.*)
  }}
  ASSERT(. <= 0x409ec000, "Bank 1 lut_core exhausted")

  /* RETIRED & ZEROED: .enroll_ux (0x40A06000..0x40A10000) -- eliminates NFP ProRes scratch alias */

  .face_vault 0x40a14000 : {{
    *v71nf_aicore_z8_sim_align.c.o(.text.z8_sim_solve_umeyama_q12 .text.sim_sample_y_q8)
    *v71nf_fv_*.o(.text*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.pb_m1_on_* .text.pb_c2_* .text.m1_scalar_copy .text.m1_check_safe_flag_file .text.m1_set_auto_hd_l0_tap .text.m1_pool0_va_ok .text.z8_asy1_get .text.z8_ahd1_get .text.OUTLINED_*)
    *v71nf_aiext_z8_ipu_dir_lock.S.o(.face_vault*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.face_vault*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.z8_ai_loader_step)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.text.b1_build_semantic_entry_from_group)
    *v71nf_aiext_z8_cv_thresh.c.o(.text.z8_cv_thresh_eval_s2)
    *v71nf_bnp_z8_bodynp_runtime.c.o(.bodynp_v1.text.bnp_cloth_hist_core .bodynp_v1.text.z8_bodynp_cloth_hist_from_rgb0_i8 .bodynp_v1.text.z8_bodynp_cloth_sig20_sim_q15)
    *v71nf_aicore_z8_faceprio_worker.c.o(.ai_ext.r124*)
    *(EXCLUDE_FILE(*v71nf_aicore_z8_ai_bluebox.c.o) .enroll_ux .enroll_ux.*)
    *filmsim_10-z8_hdf_async.c.o(.face_vault.hda_ds)
    *(EXCLUDE_FILE(*v71nf_aicore_z8_faceprio_worker.c.o *filmsim_10-z8_hdf_async.c.o) .face_vault .face_vault.*)
    . = ALIGN(16);
    *v71nf_fv_*.o(.rodata*)
    *(.menu_help.zh)
  }}
  ASSERT(. <= 0x40a20000, "Face Vault bank exhausted")
{bird_af_section_hi}
  .af_aux 0x40a24000 : {{
    *v71nf_aiext_z8_allinone_probe.c.o(.text*)
    *v71nf_aiext_z8_route_b_loader.c.o(.text*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_people_slot36_tick)
    *v71nf_c2hd_z8_c2_hd.c.o(.core2_hd_aux.j4)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_now_us)
    *(.hil_ctrl .hil_ctrl.*)
    . = ALIGN(16);
    *v71nf_aiext_z8_allinone_probe.c.o(.rodata*)
    *v71nf_aiext_z8_route_b_loader.c.o(.rodata*)
  }}
  ASSERT(. <= {CS_PATHS:#x}, "AF auxiliary bank exhausted")
  .diag_p2_csp 0x40a2f900 : {{
    *(.diag_p2_csp .diag_p2_csp.*)
  }}
  ASSERT(. <= 0x40a30000, "diag_p2_csp bank 0x40A2F900..0x40A30000 exhausted")
{bird_af_section_aux}
  .af_r113 0x40a32000 : {{
    *v71nf_r10_z8_hook_b1_trampoline.S.o(.text*)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.text*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text*)
    *v71nf_aiext_z8_cv_thresh.c.o(.text*)
    *v71nf_ext_z8_nf_ptp.c.o(.text.handle_* .text.execute_* .text.publish_* .text.z8_nf_ptp_poll* .text.z8_nf_ptp_quiesce .text.z8_nf_ptp_status_ui .text.z8_nf_ptp_active)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_rd_u32_le)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_run_bodynp_and_commit .face_c2_zoom.text.z8_fhb1_apply_fc2z_to_geom)
    *(.af_r113.r116)
    *filmsim_10-z8_hdf_async.c.o(.face_vault.hda_splice)
    *(EXCLUDE_FILE(*filmsim_10-z8_hdf_async.c.o *filmsim_14-filmsim_runtime.c.o) .af_r113.r116.text*)
    . = ALIGN(16);
    *v71nf_r10_z8_hook_b1_trampoline.S.o(.rodata*)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.rodata*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.rodata*)
    *(.af_r113.r116.rodata*)
    . = ALIGN(4);
    *(.af_r113.r116*)
  }}
  ASSERT(. <= 0x40a40000, "AF r113 bank exhausted")

  .birdnp_v2 0x40a42000 : {{
    *v71nf_ext_z8_xm6_c2_probe.c.o(.r463_ext)
    *v71nf_c2hd_z8_c2_hd.c.o(.r463_ext.bhaf)
    *(.enroll_ux.r110*)
    *v71nf_aicore_z8_faceprio_worker.c.o(.face_vault .face_vault.*)
    *(EXCLUDE_FILE(*v71nf_uxgrid_z8_face_inspector.c.o *v71nf_aicore_z8_ai_bluebox.c.o) .pbf462 .pbf462.*)
    *v71nf_bnp_z8_bodynp_neon.c.o(.bodynp_v1* .text*)
    *v71nf_bnp_z8_facenp_v3_stem_neon.c.o(.nv12_bgr_neon)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.pb_m1_mirror_sibling)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.fhb_probe_bodies_impl)
    *v71nf_bnp_z8_bodynp_runtime.c.o(.bodynp_v1.text.z8_bodynp_tpl_clear .bodynp_v1.text.z8_body_mbox_* .bodynp_v1.text.bnp_zero_mem .bodynp_v1.text.bnp_read_u32_le .bodynp_v1.text.bnp_copy_* .bodynp_v1.text.z8_bodynp_cosine_q7_to_q15_scalar .bodynp_v1.text.z8_bodynp_cloth_hist_from_rgb888 .bodynp_v1.text.z8_bodynp_cloth_hist_cosine_q15)
    *v71nf_bird_bird_all.c.o(.bird_pixels)
    *v71nf_aicore_z8_ai_bluebox.c.o(.face_ux_p0)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_people_worker_step .face_c2_zoom.text.fhb_ensure_body_model)
    *v71nf_ext_z8_nf_ptp.c.o(.text* .r463_* .ai_* .face_* .ext_* .rodata*)
    . = ALIGN(16);
    *(.rodata.pbf462*)
  }}
  ASSERT(. <= 0x40a50000, "birdnp_v2 bank exhausted")

  .core2_hd_ext 0x40af3000 : {{
    *v71nf_c2hd_z8_c2_hd.c.o(.core2_hd.text.bhaf_ppl .core2_hd*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.core2_hd_ext*)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_publish_p0_body_telem)
    . = ALIGN(16);
    *v71nf_c2hd_z8_c2_hd.c.o(.rodata*)
  }}
  ASSERT(. <= 0x40af4000, "core2_hd_ext bank 0x40AF3000..0x40AF4000 exhausted")

  .face_ux_grid 0x40afa000 : {{
    *v71nf_uxgrid_*.o(.text*)
    *v71nf_aicore_z8_ai_bluebox.c.o(.pbf462* .ai_ext.zoom* .r463_ext)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text.pol_l2t_pack_subj)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.slot_set_state_err)
    *v71nf_aicore_z8_sim_align.c.o(.text.z8_land5_roi_q12_to_frame_q8 .text.z8_sim_div_round96_exact .text.sim_yuv_to_rgb_i8 .text.z8_nv12_sim_align_64x64_rgb0 .text.z8_nv12_sim_align_96x64_rgb)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom.text.z8_fhb1_reset_on_arm .face_c2_zoom.text.z8_fhb1_fc2z_is_active .face_c2_zoom.text.fhb_zero .face_c2_zoom.text.fhb_copy .face_c2_zoom.text.fhb_now_us .face_c2_zoom.text.fhb_fc2z_get .face_c2_zoom.text.fhb_get_subject_db .face_c2_zoom.text.fhb_p0bd_get)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_open_ab)
    *(.face_ux_grid .face_ux_grid.text*)
    . = ALIGN(16);
    *v71nf_uxgrid_*.o(.rodata*)
    *(.face_ux_grid.rodata*)
  }}
  ASSERT(. <= 0x40b00000, "face_ux_grid bank 0x40AFA000..0x40B00000 exhausted")

  .face_reid_p0 0x40b01000 : {{
    *v71nf_reid_*.o(.text*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_get_ext)
    *filmsim_10-z8_hdf_async.c.o(.af_r113.r116.text.hda_compact)
    *(EXCLUDE_FILE(*v71nf_p0ux_p0_face_grid.c.o) .face_reid_p0 .face_reid_p0.text*)
    . = ALIGN(16);
    *v71nf_reid_*.o(.rodata*)
    *(.face_reid_p0.rodata*)
  }}
  ASSERT(. <= 0x40b08000, "face_reid_p0 bank 0x40B01000..0x40B08000 exhausted")

  .auto_hd_aux 0x401e1000 : {{
    *v71nf_c2hd_z8_auto_hd_decode.c.o(.text*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_match_prefix .text.m1_dram_ok)
    *(.auto_hd_aux .auto_hd_aux.*)
    *v71nf_reid_z8_face_geom_v2.c.o(.text.z8_face_gallery_v2_upsert_dual .text.z8_face_gallery_v2_apply_op)
    *v71nf_fc2z_z8_people_async_coord.c.o(.face_c2_zoom* .text*)
  }}
  ASSERT(. <= 0x401e2000, "auto_hd_aux bank 0x401E1000..0x401E2000 exhausted")

  .auto_hd_dec 0x40b19000 : {{
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_elapsed_us)
    *v71nf_c2hd_z8_auto_hd_decode.c.o(.rodata*)
  }}
  ASSERT(. <= 0x40b1b000, "auto_hd_dec bank 0x40B19000..0x40B1B000 exhausted")

  .face_ux_font 0x40b1b000 : {{
    *(.face_ux_font.draw)
    *v71nf_p0ux_p0_face_grid.c.o(.face_reid_p0.text.del)
    *filmsim_10-z8_hdf_async.c.o(.ai_core.r111.hda_commit .face_vault.hda_review)
    *filmsim_14-filmsim_runtime.c.o(.af_r113.r116.text.hda_guard)
    *v71nf_reid_p0_reid_body_fsm.c.o(.face_c2_zoom .face_c2_zoom.*)
    *v71nf_enrux_*.o(.rodata*)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .face_ux_font .face_ux_font.*)
    *(.menu_help.ja)
  }}
  ASSERT(. <= 0x40b20000, "face_ux_font bank 0x40B1B000..0x40B20000 exhausted")

  .face_ux_p0 0x40b49000 : {{
    *v71nf_p0ux_*.o(.text*)
    *v71nf_uxgrid_*.o(.pbf462*)
    *v71nf_aicore_z8_faceprio_worker.c.o(.core2_hd .core2_hd.*)
    *v71nf_c2hd_z8_m1_u384_arm64.c.o(.text.m1_get_subj_mode)
    *(.face_ux_p0 .face_ux_p0.text*)
    . = ALIGN(16);
    *v71nf_p0ux_*.o(.rodata*)
    *(.face_ux_p0.rodata*)
  }}
  ASSERT(. <= 0x40b50000, "face_ux_p0 bank 0x40B49000..0x40B50000 exhausted")

  .r463_ext 0x40b5f000 : {{
    *(.r463_ext .r463_ext.*)
    . = ALIGN(16);
    *(.rodata.r463_ext*)
  }}
  ASSERT(. <= 0x40b62000, "r463 ext bank exhausted")

  .fp_f2_menu 0x40b6b000 : {{
    *v71nf_fpf2_*.o(.text*)
    *v71nf_fc2z_z8_face_c2_zoom.c.o(.text* .face_c2_zoom .face_c2_zoom.text*)
    *v71nf_bnp_z8_bodynp_runtime.c.o(.bodynp_v1* .text*)
    *(.fp_f2_menu .fp_f2_menu.text*)
    . = ALIGN(16);
    *v71nf_fpf2_*.o(.rodata*)
    *v71nf_fc2z_z8_face_c2_zoom.c.o(.rodata* .face_c2_zoom.rodata*)
    *(.rodata.fp_f2*)
    *(.fp_f2_menu.rodata*)
  }}
  ASSERT(. <= 0x40b70000, "fp_f2_menu bank 0x40B6B000..0x40B70000 exhausted")

  /* Dedicated 44 KiB zero-collision diagnostic bank (0x40B7F000..0x40B8A000; 4 KiB guard above NFP precapture) */
  .diag_d1 0x40b7f000 : {{
    *v71nf_diag_z8_diag_d1.c.o(.core2_hd.diag* .reserve_*.diag* .face_ux_font.diag2* .v71r7_lut_core.text.diag2* .filmsim.diag2_ro* .text* .rodata* .core2_hd.rodata.diag*)
    *(.core2_hd.diag .core2_hd.diag.*)
    *(.reserve_font_a.diag .reserve_font_a.diag.* .reserve_font_b.diag .reserve_font_b.diag.*)
    *(.reserve_lang_b.diag .reserve_lang_b.diag.*)
    *(.reserve_slot_b.diag .reserve_slot_b.diag.* .reserve_slot_c.diag .reserve_slot_c.diag.* .reserve_slot_d.diag .reserve_slot_d.diag.*)
    *v71nf_ext_ext_menu_ui.c.o(.menu_render .menu_help.index .menu_help.sc)
    . = ALIGN(16);
    *(.core2_hd.rodata.diag .core2_hd.rodata.diag.*)
    *(.filmsim.diag2_ro .filmsim.diag2_ro.*)
  }}
  ASSERT(. <= 0x40b8a000, "diag_d1 bank 0x40B7F000..0x40B8A000 exhausted")

  .reserve_font_b 0x40bfb000 : {{
    *v71nf_c2hd_z8_c2_hd.c.o(.reserve_font_b*)
    *v71nf_ext_ext_menu_ui.c.o(.menu_help.en)
    *(EXCLUDE_FILE(*v71nf_diag_z8_diag_d1.c.o) .reserve_font_b .reserve_font_b.*)
  }}
  ASSERT(SIZEOF(.reserve_font_b) <= 0x5000, "reserve_font_b overflow")

  .data : {{ *(.data*) }}
  .bss  : {{ *(.bss*) *(COMMON) }}
  ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "ZERO writable .data/.bss allowed in ROM!")
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
"""
    ld1_path = s1 / 'payload.ld'
    tile0_chain_def = (
        f'sq_imenu_tile0_chain = {sq_tile0_chain_va:#x};\n'
        if sq_tile0_chain_va is not None
        else 'PROVIDE(sq_imenu_tile0_chain = sq_imenu_tile0_default);\n'
    )
    ld1_path.write_text(
        '\n'.join(f'{k} = {v:#x};' for k, v in defs.items()) + '\n' + tile0_chain_def + ld1_body,
        encoding='utf-8',
    )
    elf1 = s1 / 'payload.elf'
    all_s1_objs = (
        live_objs + filmsim_objs + b1_objs + b2_objs + ext_objs
        + fpf2_objs + reid_p0_objs + aicore_objs + aiext_objs
        + r10_objs + r10m_objs + enrux_objs + fv_objs + core2_hd_objs
        + bodynp_objs + face_c2_zoom_objs + uxgrid_objs + p0ux_objs + bird_objs + hil_objs + diag_objs
    )
    exports_s1 = {
        # Live v37 + compose + review + duplex shutter + hangfix ROM hooks
        'live_ui_menu_text', 'live_ui_system_dispatch', 'live_press_entry', 'live_irq_entry',
        'live_start_entry', 'live_stop_entry', 'live_hold_entry', 'live_pool_wrap',
        'live_closed_entry', 'live_finalize_wrap', 'live_event_wrap', 'live_writer_wrap',
        'live_open_wrap', 'live_w5_bringup_entry', 'live_pb_dec_res_wrap', 'live_shutter_entry', 'live_dcf_dir_filter',
        'live_shutter_prepare_entry', 'live_shutter_fire_entry', 'live_shutter_dispatch',
        'live_ui_evf_submit', 'live_review_pop',
        'live_shutter_open', 'live_shutter_buffer', 'live_shutter_go', 'live_shutter_stop',
        'live_shutter_failure', 'live_shutter_cleanup', 'live_shutter_request_stop',
        'live_shutter_event_wait', 'live_shutter_status', 'live_shutter_volume',
        'live_layout_switch_wrap', 'live_movs_alloc_wrap', 'live_prores_bringup_entry',
        'live_subpool_carve_wrap', 'live_pb_arbiter_exit_wrap',
        # FilmSim Photo 26 hooks (14 base + 2 Auto Review + 9 HEVC Still + 1 MakerNote Tag 0x006B)
        'z8_np_hook_resize', 'z8_np_hook_thumbnail', 'z8_np_hook_cleanup',
        'z8_np_wait64_stub', 'z8_np_wait54_stub', 'z8_np_thumbnail_resize_stub',
        'z8_np_engine19_stub', 'z8_np_engine19_job2_stub', 'z8_np_engine21_stub',
        'z8_np_review_scaler1_stub', 'z8_np_review_scaler2_stub', 'z8_np_hook_review_func',
        'z8_np_hevc19_start_stub', 'z8_np_hevc19_finish_stub', 'z8_np_hevc20_sync_stub',
        'z8_np_mn_inject_stub',
        # Layer 0 + Power + S&Q + FacePrio / AI / CVT1
        'v71r7_layer0_enqueue_hook', 'v71r7_layer0_display_hook', 'v71r7_layer0_vsync_hook',
        'v71r7_power_sync_hook',
        'sq_muxer_fps_entry', 'sq_vui_fps_entry', 'sq_audio_mute_entry', 'sq_isp_gate_entry',
        'sq_w5_tail_pad_entry', 'sq_key_hook_entry', 'sq_imenu_enable_entry', 'sq_imenu_tile0_entry', 'sq_imenu_tile0_default',
        'sq_imenu_banner_entry', 'sq_bmp_desc_entry', 'sq_bmp_ptr_entry', 'sq_rec_orient_lock_entry',
        'sq_muxer_b_fps_entry', 'sq_audio_mute_b_entry', 'sq_isp_gate_b_entry',
        'sq_nctg_fps_entry', 'sq_nctg_cap_fps_entry', 'sq_pb_cfg_fix_entry',
        'sq_pb_group_fix_entry', 'sq_pb_ring_entry', 'sq_imenu_activate_entry',
        'sq_g2_focus_text_entry', 'sq_g1_banner_text_entry', 'fp_f2_focus_text_entry',
        'z8_faceprio_a0_trampoline', 'z8_faceprio_a0_post_sync_trampoline', 'z8_faceprio_a1_trampoline',
        'z8_c2_video_power_trampoline', 'z8_c2_video_pol_flg_trampoline',
        'z8_ipu_snap_trampoline', 'z8_route_b_pre_slot29_hook', 'z8_hook_b1_trampoline', 'z8_hook_l4_copy_trampoline',
        'z8_hook_ipu_init_dir_tail', 'z8_hook_ipu_load_models_gdma', 'z8_hook_ipu_load_one_entry',
        'z8_hook_ipu_is_ready', 'z8_fp_plane3_clut_hook', 'z8_fp_plane3_box_entry',
        'z8_enroll_s2_hook_entry', 'z8_cv_thresh_s1_trampoline', 'z8_cv_thresh_s2_trampoline',
        # RAM-init Menu tables (Setup Ext + Native S&Q + Native Photo f2 + optional Photo LUT)
        'ext_menu_page_lookup', 'v71nf_setup_parent_desc', 'v71nf_ext_child_vector', 'v71nf_ext_child_desc',
        'v71nf_video_parent_desc', 'v71nf_sq_video_child_vector', 'v71nf_sq_video_child_desc',
        'v71nf_sq_g2_grid_vector', 'v71nf_sq_g2_pick_vector', 'v71nf_sq_g2_pick_desc',
        'v71nf_sq_g1_grid_vector', 'v71nf_sq_g1_pick_vector', 'v71nf_sq_g1_pick_desc',
        'v71nf_fp_f2_grid_vector', 'v71nf_fp_f2_pick_vector', 'v71nf_fp_f2_pick_desc',
        'fp_f2_grid_entry', 'fp_f2_grid_refresh', 'fp_f2_pick_entry',
        'fp_f2_pick_select_fp', 'fp_f2_pick_select_none', 'fp_f2_override_focus_text',
        'fp_f2_lookup_text', 'z8_fp_f2_active_mask', 'z8_fp_f2_btn_info',
        'z8_fp_f2_find_by_row', 'z8_fp_f2_set_binding', 'z8_fp_f2_sync_native_state',
        'z8_fp_f2_ensure_init', 'z8_fp_f2_reset_dormant',
        # Exports imported by pb_payload.elf (.pb)
        'z8_pbface_roi', 'z8_pbface_refine', 'z8_pbf_finish', 'z8_pbf_advance',
        'z8_pbf_bind', 'z8_pbf_try_auto_open', 'z8_pbface_read', 'z8_pbface_draw', 'z8_pbface_detect',
        'z8_pbface_read_center_path', 'z8_p0_direct_is_active', 'z8_p0_direct_poll', 'z8_p0_direct_on_decoded',
        'z8_mp_pb_probe_clip', 'z8_mp_pb_open_tail', 'z8_mp_pb_read', 'z8_mp_pb_seek',
        'pb_m1_on_submit', 'pb_m1_on_complete', 'pb_m1_mirror_sibling',
        'z8_diag_ui_refresh_token', 'z8_diag_ev_enr_detect', 'z8_diag_no_heal_req',
        'z8_diag_ev', 'z8_diag_breadcrumb', 'z8_diag_record_shoot_det', 'z8_diag_pb_check_cpu2_stall',
        # P0 ReID + BODYNP + HD Core 2 roots
        'p0_reid_body_fsm_init', 'p0_reid_body_fsm_reset', 'p0_reid_body_fsm_step', 'p0_reid_classify_face_tier',
        'z8_facenp_v3_stem_neon', 'z8_fc2z_init', 'z8_fhb1_people_worker_step', 'z8_auto_hd_decode_56ch_i16',
        'filmsim_runtime_metadata', 'live_ui_metadata', 'v71r7_layer0_hook_specs',
    }
    if plan['lut_3d_enabled']:
        exports_s1.update({'v71r7_photo_parent_desc', 'v71r7_lut_child_vector', 'v71r7_lut_child_desc'})
    if plan.get('usb_diag_enabled'):
        exports_s1.update({
            'z8_nf_ptp_lookup', 'z8_nf_ptp_session', 'z8_nf_ptp_operations',
            'z8_usb_unblock_fwup_usb_check', 'z8_usb_unblock_pb_ok', 'z8_usb_unblock_pb_subview_usb',
            'z8_usb_unblock_movie_rec_ok', 'z8_usb_unblock_movie_rec_usb_mode',
        })
    if plan.get('bird_af_enabled'):
        exports_s1.update({'z8_bird_hits', 'z8_bird_window', 'z8_bird_lens'})
    defined_g = {
        r.split()[-1]
        for r in subprocess.check_output(['llvm-nm', '--defined-only', '-g', *map(str, all_s1_objs)], text=True).splitlines()
        if len(r.split()) >= 3
    }
    keep_s1 = [f'--undefined={s}' for s in sorted(exports_s1 & defined_g)]
    subprocess.run([
        'ld.lld', '--gc-sections', '--icf=safe', *keep_s1,
        '-T', str(ld1_path), *map(str, all_s1_objs), '-o', str(elf1),
    ], check=True)
    undef = [l for l in subprocess.check_output(['llvm-nm', '-u', str(elf1)], text=True).splitlines() if l.strip()]
    assert not undef, f'Undefined symbols: {undef}'

    # 1g. Compile & link pb-fix37 (0x40196000..0x4019F020) against Stage 0 display lib + Stage 1 P0 direct/pbface exports
    pb_obj_dir = s1 / 'pb_objects'
    pb_obj_dir.mkdir(parents=True, exist_ok=True)
    pb_cflags = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-mgeneral-regs-only', '-mstrict-align', '-moutline', '-mno-outline-atomics',
        '-ffunction-sections', '-fdata-sections', '-Wall', '-Wextra', '-Werror',
        '-DPB_SETTINGS_DISABLED',
        '-I', str(inc_dir), '-I', str(pb_dir), '-I', str(disp_inc), '-I', str(aio_m1),
    ]
    pb_srcs = (
        'hooks.S', 'z8_c2_slot36_dispatch_tramp.S', 'z8_c2_slot36_dispatch.c',
        'runtime.c', 'preview.c', 'preview_writer.c', 'sync.c',
        'native_sync.c', 'ui.c', 'native_ui.c', 'native_profile.c', 'settings.c',
    )
    pb_objs = []
    for name in pb_srcs:
        o = pb_obj_dir / f'pb_{name}.o'
        pb_objs.append(o)
        if name.endswith('.S'):
            cc_pool.add([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(pb_dir / name), '-o', str(o)], o)
        else:
            cc_pool.add([live_clang, *pb_cflags, '-c', str(pb_dir / name), '-o', str(o)], o)
    cc_pool.flush()

    # Extract ELF banks & symbols from payload.elf
    elf_bytes = elf1.read_bytes()
    shoff = struct.unpack_from('<Q', elf_bytes, 40)[0]
    _, num, shstrndx = struct.unpack_from('<HHH', elf_bytes, 58)
    hdrs = [struct.unpack_from('<IIQQQQIIQQ', elf_bytes, shoff + i * 64) for i in range(num)]
    shstrs = elf_bytes[hdrs[shstrndx][4]:hdrs[shstrndx][4] + hdrs[shstrndx][5]]
    sec_names = [shstrs[h[0]:].split(b'\0', 1)[0].decode() for h in hdrs]
    bounds = {
        **reserve,
        'core2_hd':     (0x4018E000, 0x40195000),
        'shutter':      (0x4019F020, 0x4019FF40),
        'ai_core':      (0x401A3000, 0x401B0000),
        'ext_menu':     (0x401B0000, 0x401E1000),
        'primary':      (0x401E2000, 0x401FCD00),
        'extra':        (0x401FD218, 0x401FE000),
        'face_ux':      (0x40958000, 0x40960000),
        'core2_hd_aux': (0x40965000, 0x40966000),
        'ai_ext':       (0x40976000, 0x4097F000),
        'lut_menu':     (0x40981000, 0x40990000),
        'filmsim':      (0x409B0000, 0x409D8000),
        'lut_core':     (0x409DB000, 0x409EC000),
        'fp_f2_menu':   (0x40B6B000, 0x40B70000),
        'face_vault':   (0x40A14000, 0x40A20000),
        'af_aux':       (0x40A24000, CS_PATHS),
        'af_r113':      (0x40A32000, 0x40A40000),
        'birdnp_v2':    (0x40A42000, 0x40A50000),
        'diag_p2_fzh':  (0x401FF200, 0x401FFF80),
        'diag_p2_csp':  (0x40A2F900, 0x40A30000),
        'diag_d1':      (0x40B7F000, 0x40B8A000),
        **({'hil_lab': (0x40ADD000, 0x40AE6000)} if plan.get('usb_diag_enabled') else {}),
        'menu_aux':     (0x40A78000, 0x40A80000),
        'core2_hd_ext': (0x40AF3000, 0x40AF4000),
        'face_ux_grid': (0x40AFA000, 0x40B00000),
        'face_reid_p0': (0x40B01000, 0x40B08000),
        'auto_hd_aux':  (0x401E1000, 0x401E2000),
        'auto_hd_dec':  (0x40B19000, 0x40B1B000),
        'face_ux_font': (0x40B1B000, 0x40B20000),
        'face_ux_p0':   (0x40B49000, 0x40B50000),
        'r463_ext':     (0x40B5F000, 0x40B62000),
    }
    if plan.get('bird_af_enabled'):
        bounds.update({b['name']: (int(b['lo'], 16), int(b['hi'], 16)) for b in plan['banks'] if b['owner'] == 'module:bird-af'})
    symbols: dict[str, int] = {}
    regions: dict[str, list] = {k: [] for k in bounds}
    for name, h in zip(sec_names, hdrs):
        typ, flags, addr, off, size = h[1:6]
        if typ == 2:
            st = hdrs[h[6]]
            strings = elf_bytes[st[4]:st[4] + st[5]]
            for at in range(off, off + size, 24):
                nm_off, _, _, idx, value, _ = struct.unpack_from('<IBBHQQ', elf_bytes, at)
                if idx != 0:
                    sname = strings[nm_off:].split(b'\0', 1)[0].decode()
                    if sname:
                        symbols[sname] = value
        if not (flags & 2) or not size:
            continue
        assert not (flags & 1) and typ != 8, f'Writable alloc section forbidden: {name}'
        for rname, (lo, hi) in bounds.items():
            if lo <= addr and addr + size <= hi:
                regions[rname].append((addr, name, elf_bytes[off:off + size]))
                break
        else:
            raise AssertionError(f'Section {name} @ {addr:#x}+{size} outside allowed banks')

    pb_lo, pb_hi = 0x40196000, 0x4019F020
    pb_s0_imports = [
        'fx_memset', 'fx_memcpy', 'fx_memmove', 'fx_memcmp',
        'memcpy', 'memset', 'memmove', 'memcmp',
        'fx_ram_copy', 'fx_ram_zero', 'fx_ram_equal',
        'fx_scene_validate', 'fx_glyph', 'fx_native_vg_create_path',
        'fx_native_display_profile', 'fx_native_display_is_current_locked',
        'fx_native_display_is_current', 'fx_native_display_global_ready',
        'fx_native_display_attach_global', 'fx_native_display_detach',
        'fx_native_display_present', 'fx_native_display_capabilities',
        'fx_native_current_view', 'fx_slots_shutdown',
    ]
    pb_defs = {k: s0_syms[k] for k in pb_s0_imports}
    pb_defs.update(
        pb_key_resume=0x41020848, pb_system_resume=0x40D60ED0,
        pb_delete_resume=0x4085C428, pb_protect_resume=0x4085BCB4,
        pb_leave_resume=0x4061A728, pb_state_resume=0x40619DE8,
        pb_ui_old_wait=0x403D7350, pb_ui_old_poll=0x403D71D4,
        pb_c2t_orig_submit=0x40C909A8,
        pb_c2t_complete_resume=0x40FE86FC,
        pb_c2t_busyskip_resume=0x410FA2A0,
        pb_m1_orig_ani_parser=0x40FE76A8,
        pb_m1_orig_veh_parser=0x40FE7E68,
    )
    pb_s1_imports = (
        'z8_pbface_roi', 'z8_pbface_refine', 'z8_pbf_finish', 'z8_pbf_advance',
        'z8_pbf_bind', 'z8_pbf_try_auto_open', 'z8_pbface_read', 'z8_pbface_draw', 'z8_pbface_detect',
        'z8_pbface_read_center_path', 'z8_p0_direct_is_active', 'z8_p0_direct_poll', 'z8_p0_direct_on_decoded',
        'z8_mp_pb_probe_clip', 'z8_mp_pb_open_tail', 'z8_mp_pb_read', 'z8_mp_pb_seek',
        'pb_m1_on_submit', 'pb_m1_on_complete', 'pb_m1_mirror_sibling',
        'z8_diag_ui_refresh_token', 'z8_diag_ev_enr_detect', 'z8_diag_no_heal_req',
        'z8_diag_ev', 'z8_diag_breadcrumb', 'z8_diag_record_shoot_det', 'z8_diag_pb_check_cpu2_stall',
    )
    for sname in pb_s1_imports:
        assert sname in symbols, f'Missing Stage 1 export for pb-fix37: {sname}'
        pb_defs[sname] = symbols[sname]
    pb_sites = [
        (0x41020844, 'ffc302d1', 'pb_key_entry',     False),
        (0x40D60ECC, 'f75b01a9', 'pb_system_entry',  False),
        (0x4085C424, 'f553bea9', 'pb_delete_wrap',   False),
        (0x4085BCB0, 'f60f1df8', 'pb_protect_wrap',  False),
        (0x4061A724, 'ff0301d1', 'pb_leave_entry',   False),
        (0x40619DE4, 'ffc301d1', 'pb_state_entry',   False),
        (0x40618BE0, '7df9f697', 'pb_ui_poll_wrap',  True),
        (0x4063B958, '53c7f597', 'pb_native_return', True),
        (0x402D9BA0, '560e0094', 'pb_open_wrap',     True),
        (0x4085FCC0, '4dece997', 'pb_stat_wrap',     True),
        (0x402D9C04, '550e0094', 'pb_close_wrap',    True),
        (0x402D9CB4, '850e0094', 'pb_read_wrap',     True),
        (0x402D9D88, 'bd0e0094', 'pb_seek32_wrap',   True),
        (0x402D9DF4, 'bd0e0094', 'pb_seek64_wrap',   True),
        (0x40711334, '12acfe97', 'pb_info_record',   True),
        (0x40618B84, 'f3f9f697', 'pb_ui_wait_wrap',  True),
        (0x40FE7508, '28a5f297', 'pb_c2t_submit_hook',    True),
        (0x40FE7CBC, '3ba3f297', 'pb_c2t_submit_hook',    True),
        (0x40FE86F8, '68008052', 'pb_c2t_complete_tramp', False),
        (0x410FA29C, 'f7070032', 'pb_c2t_busyskip_tramp', False),
        (0x40FEA210, '16f7ff97', 'pb_m1_veh_parser_hook', True),
        (0x40FEA228, '20f5ff97', 'pb_m1_ani_parser_hook', True),
        (0x40FEA278, 'fcf6ff97', 'pb_m1_veh_parser_hook', True),
        (0x40FEA288, '08f5ff97', 'pb_m1_ani_parser_hook', True),
    ]
    pb_disp_exports = (
        'pb_output_target_enabled', 'pb_output_target_enable',
        'pb_output_backing_rectangle', 'pb_output_initialize_global', 'pb_output_valid',
    )
    pb_ld = s1 / 'pb_payload.ld'
    pb_ld.write_text(
        '\n'.join(f'{k} = {v:#x};' for k, v in pb_defs.items()) + """
ENTRY(pb_key_entry)
SECTIONS {
  .pb 0x40196000 : {
    *(EXCLUDE_FILE(*pb_native_profile.c.o *pb_z8_c2_slot36_dispatch.c.o) .text*)
    *(EXCLUDE_FILE(*pb_native_profile.c.o *pb_z8_c2_slot36_dispatch.c.o *pb_ui.c.o) .rodata*)
    *pb_ui.c.o(.rodata .rodata.str* .rodata.cst*)
  }
  ASSERT(. <= 0x4019f020, "pb-fix37 bank 0x40196000..0x4019F020 overflow")
  .pb_icons 0x40a7f000 : {
    *pb_ui.c.o(.rodata.icon32_pb_*)
    . = ALIGN(4);
    *pb_native_profile.c.o(.text* .rodata*)
    *pb_z8_c2_slot36_dispatch.c.o(.text* .rodata*)
  }
  ASSERT(. <= 0x40a80000, "playback icons/aux exceed menu_aux")
  .data : { *(.data*) }
  .bss  : { *(.bss*) *(COMMON) }
  ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "pb-fix37 writable RX state forbidden")
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
""",
        encoding='utf-8',
    )
    pb_elf = s1 / 'pb_payload.elf'
    pb_keep = [f'--undefined={s}' for _, _, s, _ in pb_sites] + [f'--undefined={s}' for s in pb_disp_exports]
    subprocess.run(['ld.lld', '--gc-sections', '--icf=safe', *pb_keep, '-T', str(pb_ld), *map(str, pb_objs), '-o', str(pb_elf)], check=True)
    pb_undef = [l for l in subprocess.check_output(['llvm-nm', '-u', str(pb_elf)], text=True).splitlines() if l.strip()]
    assert not pb_undef, f'Undefined symbols in pb_payload.elf: {pb_undef}'
    pb_bin_path = s1 / 'pb.bin'
    subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.pb', str(pb_elf), str(pb_bin_path)], check=True)
    # Pack the immutable playback tiles & small playback helpers at the tail of menu_aux.
    icons = subprocess.check_output(['llvm-objcopy', '-O', 'binary', '--only-section=.pb_icons', str(pb_elf), '-'])
    assert 0 < len(icons) <= 0x1000 and not audit_split_llsc_raw(icons, 0x40A7F000)
    regions['menu_aux'].append((0x40A7F000, '.pb_icons', icons))
    pb_bin = pb_bin_path.read_bytes()
    assert 0 < len(pb_bin) <= (pb_hi - pb_lo) and not audit_split_llsc_raw(pb_bin, pb_lo)
    pb_nm = subprocess.check_output(['llvm-nm', '--defined-only', str(pb_elf)], text=True)
    pb_syms = {
        p[2]: int(p[0], 16)
        for l in pb_nm.splitlines()
        if len(p := l.split()) == 3 and (pb_lo <= int(p[0], 16) < pb_hi or 0x40A7F000 <= int(p[0], 16) < 0x40A80000)
    }
    symbols.update({k: v for k, v in pb_syms.items() if k.startswith('pb_')})

    s1_img = bytearray(stage0_bytes)
    assert not any(s1_img[pb_lo - BASE:pb_hi - BASE]), 'pb-fix37 bank 0x40196000..0x4019F020 not zero in stage0'
    s1_img[pb_lo - BASE:pb_lo - BASE + len(pb_bin)] = pb_bin
    for at, exp_hex, sname, is_call in pb_sites:
        assert s1_img[at - BASE:at - BASE + 4].hex() == exp_hex, (hex(at), sname)
        s1_img[at - BASE:at - BASE + 4] = enc_branch(at, pb_syms[sname], link=is_call)
    for disp_off, disp_sym in (
        (0xC0, 'pb_output_target_enabled'),
        (0xC8, 'pb_output_target_enable'),
        (0xD8, 'pb_output_backing_rectangle'),
    ):
        ptr_at = s0_syms['fx_native_display_profile'] + disp_off
        assert bytes(stage0_bytes[ptr_at - BASE:ptr_at - BASE + 8]) == struct.pack('<Q', pb_stub_addrs[disp_sym])
        s1_img[ptr_at - BASE:ptr_at - BASE + 8] = struct.pack('<Q', pb_syms[disp_sym])
    s0_pb_by_addr = {v: k for k, v in pb_stub_addrs.items()}
    disp_hi = 0x401A0000 + len(disp_blob)
    relocated_disp_calls = set()
    for va in range(s0_syms['fx_native_display_profile'] + 0x228, disp_hi, 4):
        w_d = struct.unpack_from('<I', stage0_bytes, va - BASE)[0]
        op_d = w_d >> 26
        if op_d in (5, 37):
            imm_d = ((w_d & 0x3FFFFFF) ^ 0x2000000) - 0x2000000
            tgt_d = va + imm_d * 4
            if tgt_d in s0_pb_by_addr:
                sname_d = s0_pb_by_addr[tgt_d]
                s1_img[va - BASE:va - BASE + 4] = enc_branch(va, pb_syms[sname_d], link=(op_d == 37))
                relocated_disp_calls.add(sname_d)
    assert relocated_disp_calls == {'pb_output_initialize_global', 'pb_output_valid'}, relocated_disp_calls

    for rname, (lo, hi) in bounds.items():
        rs = sorted(regions[rname])
        if not rs:
            continue
        data = bytearray()
        cur = lo
        for addr, _, payload in rs:
            data.extend(bytes(addr - cur))
            data.extend(payload)
            cur = addr + len(payload)
        assert cur <= hi and not audit_split_llsc_raw(bytes(data), lo)
        assert not any(s1_img[lo - BASE:hi - BASE]), f'Bank {rname} ({lo:#x}..{hi:#x}) not zero!'
        s1_img[lo - BASE:lo - BASE + len(data)] = data

    # Verify retired .enroll_ux (0x40A06000..0x40A10000) remains strictly zero
    assert not any(s1_img[RETIRED_ENROLL_UX[1] - BASE:RETIRED_ENROLL_UX[2] - BASE]), (
        f'Retired bank {RETIRED_ENROLL_UX[0]} ({RETIRED_ENROLL_UX[1]:#x}..{RETIRED_ENROLL_UX[2]:#x}) not zero!'
    )

    # Mandatory Dual-Mode ROM Physical-Alias Collision Gate (64-bit literals + ARM64 MOVZ+MOVK)
    active_banks_for_alias = [
        ('pb_fix37',    0x40196000, 0x4019F020),
        ('z8_disp_lib', 0x401A0000, 0x401A3000),
        ('portrait_pb', 0x401FCD00, 0x401FCF40),
        ('cardslot_paths', CS_PATHS, CS_LIMIT),
        ('cardslot',    0x401FE300, 0x401FEF00),
        ('font_zh',     0x401FEF00, 0x401FFF80),
        *[(rname, lo, hi) for rname, (lo, hi) in bounds.items()],
    ]
    alias_audit = scan_physical_aliases_dual(bytes(s1_img), active_banks_for_alias)
    assert alias_audit['total_hits'] == 0, (
        f"ROM physical-alias collision: lit={alias_audit['literal_hits'][:5]} "
        f"movz_movk={alias_audit['movz_movk_hits'][:5]}"
    )

    # Install hooks (zero lab HIL / zero AFY1 / zero C2 timing / zero usb_unblock; usb-diag optional default OFF)
    for at, exp_hex, sname, is_call in [
        (0x403DB694, '1f180071', 'ext_menu_page_lookup',    False),
        (0x4032E130, '098995d2', 'live_ui_menu_text',       False),
        (0x40D60EC8, 'f963bca9', 'live_ui_system_dispatch', False),
        (0x40FDC9C8, 'bf95e817', 'live_press_entry',        False),
        (0x40E90838, 'f37bbfa9', 'live_irq_entry',          False),
        (0x40C26804, '080440b9', 'live_start_entry',        False),
        (0x40C26818, '080440b9', 'live_stop_entry',         False),
        (0x40C26828, '080440b9', 'live_hold_entry',         False),
        (0x40E8B328, '91e00694', 'live_pool_wrap',          True),
        (0x408B7C1C, 'bf6b3c78', 'live_closed_entry',       False),
        (0x406CD6A0, '0d380694', 'live_finalize_wrap',      True),
        (0x406CD75C, '7ec0ff97', 'live_event_wrap',         True),
        (0x40EA3638, writer_hex, 'live_writer_wrap', True),
        (0x406CD468, 'ae370694', 'live_open_wrap',          True),
        (0x402F2D58, 'ff0302d1', 'live_w5_bringup_entry',   False),
        (0x40CF92C8, '7c260094', 'live_pb_dec_res_wrap',    True),
        (0x40CFA384, '4d220094', 'live_pb_dec_res_wrap',    True),
        (0x40CF6150, 'da320014', 'live_pb_dec_res_wrap',    False),
        (0x40F9CB64, '08014039', 'live_shutter_entry',      True),
        (0x4086BD9C, '611e0094', 'live_dcf_dir_filter',     True),
        (0x40F6CFF0, '37bf0094', 'live_shutter_prepare_entry', True),
        (0x40F6E174, 'f8ba0094', 'live_shutter_fire_entry',    True),
        (0x40E30E3C, '3c0f0014', 'live_shutter_dispatch',      False),
        (0x40E9A540, '66f5f897', 'v71r7_layer0_enqueue_hook',  True),
        (0x40CD862C, 'd779d797', 'v71r7_layer0_display_hook',  True),
        (0x40CD72A4, 'e7080094', 'v71r7_layer0_vsync_hook',    True),
        (0x40CD72D4, 'db080094', 'v71r7_layer0_vsync_hook',    True),
        (0x40D67328, 'dbe6ff97', 'v71r7_power_sync_hook',      True),
        (0x40D67340, 'd5e6ff97', 'v71r7_power_sync_hook',      True),
        *(
            [
                (0x407DEA74, '099c9cd2', 'z8_nf_ptp_lookup',                 False),
                (0x407DD4A0, '888e9cd2', 'z8_nf_ptp_session',                False),
                (0x40356A74, 'f60f1df8', 'z8_nf_ptp_operations',             False),
                (0x403AC448, 'f72f0194', 'z8_usb_unblock_fwup_usb_check',    True),
                (0x403F8A64, 'b8d00c94', 'z8_usb_unblock_pb_ok',             True),
                (0x406182CC, '5680f797', 'z8_usb_unblock_pb_subview_usb',    True),
                (0x40618380, '2980f797', 'z8_usb_unblock_pb_subview_usb',    True),
                (0x4061846C, 'ee7ff797', 'z8_usb_unblock_pb_subview_usb',    True),
                (0x40618520, 'c17ff797', 'z8_usb_unblock_pb_subview_usb',    True),
                (0x406185D8, '937ff797', 'z8_usb_unblock_pb_subview_usb',    True),
                (0x40D3181C, '8a840094', 'z8_usb_unblock_movie_rec_ok',      True),
                (0x40D42654, 'fb400094', 'z8_usb_unblock_movie_rec_usb_mode', True),
            ]
            if plan.get('usb_diag_enabled') else []
        ),
        (0x40D09094, '29bf40b9', 'sq_muxer_fps_entry',         False),
        (0x402F72F8, 'f37b48a9', 'sq_vui_fps_entry',           False),
        (0x407269BC, '5f050071', 'sq_audio_mute_entry',        False),
        (0x40D08514, '79040034', 'sq_isp_gate_entry',          False),
        (0x402F66F4, '3d0740f9', 'sq_w5_tail_pad_entry',       False),
        (0x41020F80, 'ab220029', 'sq_key_hook_entry',          False),
        (0x404D8CD4, '09250839', 'sq_imenu_enable_entry',      False),
        (0x404CC4C8, tile0_hex,  'sq_imenu_tile0_entry',       False),
        (0x404D3128, banner_hex, 'sq_imenu_banner_entry',      False),
        (0x4032DC80, '34ed2014', 'sq_bmp_desc_entry',          False),
        (0x4032DD60, '14ed2014', 'sq_bmp_ptr_entry',           False),
        (0x4038D510, 'f75bbda9', 'sq_rec_orient_lock_entry',   False),
        (0x40D212A4, 'a20640f9', 'sq_muxer_b_fps_entry',       False),
        (0x40727C0C, '083140b9', 'sq_audio_mute_b_entry',      False),
        (0x40D201DC, 'bd080034', 'sq_isp_gate_b_entry',        False),
        (0x406D2900, '28a41029', 'sq_nctg_fps_entry',          False),
        (0x406D29D4, '28a41129', 'sq_nctg_cap_fps_entry',      False),
        (0x4071AFF0, '03641794', 'sq_pb_cfg_fix_entry',        True),
        (0x402F3EB8, '0a791f53', 'sq_pb_ring_entry',           False),
        (0x40CF9A04, '88020039', 'sq_pb_group_fix_entry',      False),
        (0x4048B2BC, 'ffc300d1', 'sq_imenu_activate_entry',    False),
        (0x4053C728, 'e103162a', 'sq_g2_focus_text_entry',     False),
        (0x40523ED8, '61620091', 'sq_g1_banner_text_entry',    False),
        (0x405352FC, 'e103162a', 'fp_f2_focus_text_entry',     False),
        (0x40FEAE50, '00013fd6', 'z8_faceprio_a0_trampoline',  True),
        (0x410EDA58, '1b06f397', 'z8_faceprio_a0_post_sync_trampoline', True),
        (0x40FEAEC0, 'ad340094', 'z8_faceprio_a1_trampoline',  True),
        (0x40FEBC68, '3a93f297', 'z8_c2_video_power_trampoline', True),
        (0x40FEBC88, '3700f597', 'z8_c2_video_pol_flg_trampoline', True),
        (0x40C997BC, '80033fd6', 'z8_ipu_snap_trampoline',     True),
        (0x40FE86D0, '7a0cf597', 'z8_route_b_pre_slot29_hook', True),
        (0x410EDCDC, '6a6a0094', 'z8_hook_b1_trampoline',      True),
        (0x40DFF990, 'dceb1194', 'z8_hook_l4_copy_trampoline', True),
        (0x40C9B2DC, 'c0035fd6', 'z8_hook_ipu_init_dir_tail',  False),
        (0x40C9AB8C, 'c53b0094', 'z8_hook_ipu_load_models_gdma', True),
        (0x40C9AC08, '091080d2', 'z8_hook_ipu_load_one_entry', False),
        (0x40C9A05C, '881d9bd2', 'z8_hook_ipu_is_ready',       False),
        (0x403EE36C, '8a9e0a94', 'z8_fp_plane3_clut_hook',     True),
        (0x40380A9C, '20030014', 'z8_fp_plane3_box_entry',     False),
        (0x40D51974, '7a9b0994', 'z8_enroll_s2_hook_entry',    True),
        (0x40FF033C, '327d8052', 'z8_cv_thresh_s1_trampoline', True),
        (0x40FF1194, '1f2d0094', 'z8_cv_thresh_s2_trampoline', True),
        *(
            [
                (0x40FE9E8C, 'da130094', 'z8_bird_hits',   True),
                (0x4103C954, '5ee10194', 'z8_bird_window', True),
                (0x40E11440, '88f8ff97', 'z8_bird_lens',   True),
            ]
            if plan.get('bird_af_enabled') else []
        ),
    ]:
        if sname != 'live_writer_wrap':
            assert s1_img[at - BASE:at - BASE + 4].hex() == exp_hex, (hex(at), sname)
        s1_img[at - BASE:at - BASE + 4] = enc_branch(at, symbols[sname], link=is_call)

    evf_ptr_at = s0_syms['fx_native_display_profile'] + 0x100
    s1_img[evf_ptr_at - BASE:evf_ptr_at - BASE + 8] = struct.pack('<Q', symbols['live_ui_evf_submit'])

    hooks_dir = REPO_ROOT / 'modules/live-photo/hooks'
    patch_review = load_mod('z8ext_patch_review', hooks_dir / 'patch_review_call.py')
    patch_shutter = load_mod('z8ext_patch_shutter', hooks_dir / 'patch_shutter_calls.py')
    pre_rev = bytes(s1_img)
    rev_bytes, _ = patch_review.patch(pre_rev, sha256_bytes(pre_rev), symbols['live_review_pop'])
    guards = json.loads((hooks_dir / 'callsite-guards-r5.json').read_text(encoding='utf-8'))
    dup_bytes, _ = patch_shutter.patch(rev_bytes, sha256_bytes(rev_bytes), symbols, guards)

    hf_img = bytearray(dup_bytes)
    for h in json.loads((live_src / 'hangfix_hooks.json').read_text(encoding='utf-8'))['hooks']:
        at = int(h['address'], 16)
        tgt = symbols[h['target_symbol']]
        if h['kind'] == 'PTR64':
            hf_img[at - BASE:at - BASE + 8] = struct.pack('<Q', tgt)
        else:
            hf_img[at - BASE:at - BASE + 4] = enc_branch(at, tgt, link=(h['kind'] == 'BL'))

    patch_photo = load_mod('z8ext_patch_photo', filmsim_dir / 'patch_photo_v69.py')
    photo_bytes, _ = patch_photo.apply(bytes(hf_img), symbols, expected_base_sha256=sha256_bytes(bytes(hf_img)), require_bank=True)
    v_img = bytearray(photo_bytes)

    # RAM init patches: Setup Ext (2) + Native S&Q (8) + Native Photo f2 (3) + optional Photo LUT Row 47 (2)
    gen_ext = load_mod('z8ext_gen_ext', ext_menu_dir / 'gen_ext_menu_tables.py')
    gen_fpf2 = load_mod('z8ext_gen_fpf2', fp_ui / 'gen_fp_f2_tables.py')
    ram_patches = (
        gen_ext.build_ram_init_patches(
            stage0_bytes,
            parent_desc_va=symbols['v71nf_setup_parent_desc'],
            ext_vector_va=symbols['v71nf_ext_child_vector'],
            ext_desc_va=symbols['v71nf_ext_child_desc'],
        )
        + gen_sq.build_ram_init_patches(stage0_bytes, symbols)
        + gen_fpf2.build_ram_init_patches(stage0_bytes, symbols)
    )
    if plan['lut_3d_enabled']:
        gen_lut = load_mod('z8ext_gen_lut', lut_menu_dir / 'gen_photo_menu_tables.py')
        ram_patches = gen_lut.build_ram_init_patches(
            stage0_bytes,
            parent_desc_va=symbols['v71r7_photo_parent_desc'],
            lut_vector_va=symbols['v71r7_lut_child_vector'],
            lut_desc_va=symbols['v71r7_lut_child_desc'],
        ) + ram_patches

    for rp in ram_patches:
        foff = int(rp['file_offset'], 16)
        sz = int(rp['bytes'])
        assert bytes(v_img[foff:foff + sz]) == bytes.fromhex(rp['old_hex']), rp['name']
        v_img[foff:foff + sz] = bytes.fromhex(rp['new_hex'])

    bid1 = stamp_build_id(v_img)
    s1_main = s1 / 'stage1.main'
    s1_main.write_bytes(v_img)
    s1_build_json = s1 / 'stage1-build.json'
    s1_build_json.write_text(json.dumps({
        'schema': 'z8-extended.stage1-build/v1',
        'stage1_sha256': sha256_bytes(v_img),
        'build_id': hex(bid1),
        'live_payload_bytes': symbols['live_primary_end'] - 0x401E2000,
        'live_ui_menu_text': hex(symbols['live_ui_menu_text']),
    }, indent=2) + '\n', encoding='utf-8')
    print(f'  [Stage 1 DONE] stage1.main SHA-256 = {sha256_bytes(v_img)} (build_id={bid1:#010x})', flush=True)

    # ── Stage 2: PortraitPB ──
    s2 = out / 'stage2'
    s2.mkdir(exist_ok=True)
    s2_main = s2 / 'stage2.main'
    s2_meta = s2 / 'stage2-portrait.json'
    s1_sha = sha256_file(s1_main)
    subprocess.run([
        sys.executable, '-B', str(REPO_ROOT / 'modules/portrait-video/portrait_pb/patch_portrait_pb.py'),
        '--input', str(s1_main), '--expected-sha256', s1_sha,
        '--build-manifest', str(s1_build_json),
        '--output', str(s2_main), '--meta', str(s2_meta),
        '--version', f'z8-extended-{version}{tag}-stage2',
    ], check=True)
    s2_sha = sha256_file(s2_main)

    # ── Stage 3: CJK Font Overlay + Identity Stamp ──
    final_main = out / 'main.main'
    ident = f'{version}.{tag}'
    if not plan['font_cjk_enabled']:
        img_f = bytearray(s2_main.read_bytes())
        bid_f = stamp_identity(img_f, version, tag)
        final_main.write_bytes(img_f)
    else:
        subprocess.run([
            sys.executable, '-B', str(font_zh / 'patch_v68.py'),
            '--base-main', str(s2_main), '--expected-base-sha256', s2_sha,
            '--cjk1', str(s3_fonts / 'cjk_ext_1.hif'),
            '--cjk2', str(s3_fonts / 'cjk_ext_2.hif'),
            '--c-src', str(font_zh / 'v68_patch_code.c'),
            '--version', f'z8-extended-{version}{tag}',
            '--identity', ident,
            '--out-main', str(final_main), '--out-json', str(s3 / 'main.json'),
        ], check=True)
        img_f = bytearray(final_main.read_bytes())
        bid_f = stamp_identity(img_f, version, tag)
        final_main.write_bytes(img_f)

    # Legacy runtime & retired card-path signature guard on 81.8 MB MAIN
    # Optional external South-Bridge single-point AF adapter (compat/spaf).
    spaf_receipt = None
    if plan.get('compat_spaf_enabled'):
        if with_spaf_repo is None:
            raise ValueError('compat/spaf enabled: pass --with-spaf <z8-single-point-subject-detection checkout>')
        spaf_mod = load_mod('z8ext_relocate_spaf', REPO_ROOT / 'compat/spaf/relocate_spaf.py')
        img_s = bytearray(final_main.read_bytes())
        spaf_receipt = spaf_mod.apply_spaf(img_s, stock, with_spaf_repo)
        bid_f = stamp_identity(img_s, version, tag)
        final_main.write_bytes(img_s)
        alias_audit_spaf = scan_physical_aliases_dual(
            bytes(img_s), [('spaf_core', 0x40ADD000, 0x40AE0000)])
        assert alias_audit_spaf['total_hits'] == 0, (
            f"SPAF physical-alias collision: {alias_audit_spaf['literal_hits'][:5]} "
            f"{alias_audit_spaf['movz_movk_hits'][:5]}")
        print(f'  [compat/spaf] Applied single-point AF v36-lite overlay: {spaf_receipt}', flush=True)

    main_bytes = final_main.read_bytes()
    for name, (lo, hi) in reserve.items():
        if main_bytes[lo - BASE:hi - BASE] != s1_img[lo - BASE:hi - BASE]:
            raise ValueError(f'{name} modified after linking')
    if any(main_bytes[guard_lo - BASE:guard_hi - BASE]):
        raise ValueError('NFP Log recording workspace must be zero in final MAIN')
    if 'bird_af' in bounds and main_bytes[bounds['bird_af'][0] - BASE:bounds['bird_af'][1] - BASE] != s1_img[bounds['bird_af'][0] - BASE:bounds['bird_af'][1] - BASE]:
        raise ValueError('bird_af bank modified after linking')
    gen_sq.verify_video_parent(main_bytes, stage0_bytes, plan['compat_nfp_enabled'])
    core2_meta = core2.verify(main_bytes, plan['xm6_dsp_enabled'])
    start = CS_PATHS - BASE
    if main_bytes[start:start + len(cs_paths)] != cs_paths:
        raise ValueError('Cardslot paths changed during composition')
    # Only the card router may reference the old directory.
    if b'\\FENESTRA' in main_bytes[:start] or b'\\FENESTRA' in main_bytes[start + len(cs_paths):]:
        raise ValueError('Unexpected direct use of the legacy card path')
    for sig in (b'FXBOOT1', b'FXCONF1', b'WonderLantern', b'STARTUP-Z8.0', b'BOOT-Z8.FLAG',
                b'LIVEPHOTO.WLM', b'FILMSIM.WLM', b'SLOTCARD.WLM', b'PORTRAIT.WLM', b'FXLUT.WLM'):
        assert main_bytes.find(sig) == -1, f'Forbidden legacy signature found: {sig!r}'

    # ── Stage 4: Pack .bin via standalone core/package ──
    pkg_name = None
    pkg_sha = None
    if not main_only:
        pkg_name = package_filename(version)
        eg_name = eg_module_name(version, tag)
        packet, _ = pkg.replace_main(main_bytes, eg_name)
        pkg_out = out / pkg_name
        pkg_out.write_bytes(packet)
        pkg_sha = sha256_bytes(packet)
        (out / 'SHA256SUMS.txt').write_text(f'{pkg_sha}  {pkg_name}\n', encoding='utf-8')
        print(f'  [Stage 4 DONE] {pkg_name} SHA-256 = {pkg_sha}', flush=True)

    receipt = {
        'schema': 'z8-extended.build-receipt/v1',
        'identity': ident,
        'build_id': hex(bid_f),
        'plan': plan,
        'package_filename': pkg_name,
        'package_sha256': pkg_sha,
        'main_sha256': sha256_bytes(main_bytes),
        'stock_package_sha256': STOCK_PACKAGE_SHA256,
        'compat_nfp_applied': bool(nfp_receipt),
        'compat_spaf_applied': bool(spaf_receipt),
        'compat_spaf': spaf_receipt,
        'xm6_core2': core2_meta,
    }
    (out / 'manifest.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    return receipt
