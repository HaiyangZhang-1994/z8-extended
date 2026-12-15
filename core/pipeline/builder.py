# SPDX-License-Identifier: MIT
"""Modular Stage 0-4 from-stock EL1 firmware builder for z8-extended.

Zero dependency on Fenestra Core, zero dependency on z8-qemu, and zero vendored
NikonFirmwarePatch fork. Starts solely from the user's official Nikon Z8 C3.11
stock firmware (Z_8_0311.bin) and this repository's modular sources:
  - core/     : shared Pure-EL1 runtime, display lib, ext_menu, Layer 0, CJK font, packager
  - modules/  : live-photo, filmsim-hdf, lut-3d (optional!), c64-slots, portrait-video, sq-video, usb-diag (optional, default OFF!), ai-af, face-priority
  - compat/nfp: optional non-fork external NikonFirmwarePatch v0.5.1 relocator & composer
"""
from __future__ import annotations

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
    for p in (
        Path('/mnt/c/Windows/Fonts/msyh.ttc'),
        Path('/mnt/c/Windows/Fonts/msyh.ttf'),
        Path('/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc'),
        Path('/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc'),
        Path('/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc'),
        Path('/System/Library/Fonts/PingFang.ttc'),
    ):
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


def required_paths_for_plan(plan: dict) -> list[Path]:
    """Return every repository-local source path required by the given build plan."""
    r = REPO_ROOT
    req: list[Path] = [
        # Core
        r / 'core/package/z8_package.py',
        r / 'core/include/z8_nf_shared.h',
        r / 'core/include/z8_p0_dcf_cap.h',
        r / 'core/include/z8_ai_ui_abi.h',
        r / 'core/include/z8_pbface.h',
        r / 'core/display/native_display.c',
        r / 'core/display/include/fenestra_native_display.h',
        r / 'core/runtime/pb-fix37/hooks.S',
        r / 'core/runtime/cardslot/cardslot.c',
        r / 'core/runtime/ext_menu/ext_cfg.c',
        r / 'core/runtime/ext_menu/ext_menu_ui.c',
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
        r / 'modules/portrait-video/overlay52/lcd_layout.py',
        r / 'modules/portrait-video/overlay53/portrait53.py',
        r / 'modules/portrait-video/crop-fix/crop_fix.S',
        r / 'modules/portrait-video/crop-fix/aspect_fix.S',
        r / 'modules/portrait-video/crop-fix/aspect_fix_stock.S',
        r / 'modules/portrait-video/portrait_pb/patch_portrait_pb.py',
        r / 'modules/sq-video/src/sq_engine.c',
        r / 'modules/sq-video/src/sq_native_ui.c',
        r / 'modules/sq-video/src/sq_native_ro_tables.c',
        r / 'modules/sq-video/src/sq_hooks.S',
        r / 'modules/sq-video/src/gen_sq_native_tables.py',
        # AI AF & VIP Face Priority modules (C 4.64)
        r / 'modules/ai-af/include/z8_subject_select_abi.h',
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
        r / 'modules/ai-af/z8_birdnp_runtime.c',
        r / 'modules/ai-af/z8_facenp_runtime.c',
        r / 'modules/ai-af/z8_facenp_neon.c',
        r / 'modules/ai-af/z8_face_geom_v2.c',
        r / 'modules/ai-af/m1/z8_m1_u384_arm64.c',
        r / 'modules/face-priority/include/z8_faceprio_abi.h',
        r / 'modules/face-priority/el1_hook/z8_faceprio_hook.c',
        r / 'modules/face-priority/el1_hook/z8_faceprio_trampoline.S',
        r / 'modules/face-priority/integration/z8_faceprio_worker.c',
        r / 'modules/face-priority/integration/z8_xm6_c2_probe.c',
        r / 'modules/face-priority/reid_engine/z8_nv12_crop.c',
        r / 'modules/face-priority/reid_engine/z8_reid_engine.c',
        r / 'modules/face-priority/reid_engine/z8_reid_neon_kernels.c',
        r / 'modules/face-priority/a1a/z8_land5_int8.c',
        r / 'modules/face-priority/a1a/z8_land5_neon.c',
        r / 'modules/face-priority/a1a/z8_sim_align.c',
        r / 'modules/face-priority/a1a/z8_a1a_reid.c',
        r / 'modules/face-priority/a1a/z8_a1a_neon.c',
        r / 'modules/face-priority/ui/z8_ai_bluebox.c',
        r / 'modules/face-priority/ui/z8_ai_bluebox_trampoline.S',
        r / 'modules/face-priority/ui/z8_enroll_hud_card.c',
        r / 'modules/face-priority/ui/z8_voice_prompt.c',
        r / 'modules/face-priority/ui/z8_face_vault.c',
        r / 'modules/face-priority/ui/z8_face_inspector.c',
    ]

    if plan['xm6_dsp_enabled']:
        req += [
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
            r / 'modules/usb-diag/el1/z8_nf_ptp.c',
            r / 'modules/usb-diag/el1/z8_nf_ptp_trampoline.S',
            r / 'modules/usb-diag/host/z8_nf_probe.py',
        ]
    else:
        req += [
            r / 'modules/usb-diag/stub/usb_diag_stub.c',
        ]
    if plan['compat_nfp_enabled']:
        req += [
            r / 'compat/nfp/manifest.json',
            r / 'compat/nfp/relocate_nfp.py',
            r / 'compat/nfp/apply_nfp.py',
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
        '  .text : { *(.text.tramp) *(.text*) *(.rodata*) }\n'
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
    cave = (out_dir / 'cave.bin').read_bytes()
    assert len(cave) <= cave_end - cave_base, f'cardslot cave overflow: {len(cave)}'
    nm = subprocess.check_output(['llvm-nm', '--defined-only', str(out_dir / 'cave.elf')], text=True)
    syms = {l.split()[2]: int(l.split()[0], 16) for l in nm.splitlines() if len(l.split()) == 3}
    hooks = {}
    for name, (entry, insn, orig_hex) in wrappers.items():
        target = syms['hook_' + name]
        hooks[name] = {
            'entry': hex(entry), 'orig_insn': insn, 'orig_hex': orig_hex,
            'branch': enc_branch(entry, target, link=False).hex(), 'target': hex(target),
        }
    (out_dir / 'manifest.json').write_text(json.dumps({
        'schema': 'z8-extended.cardslot/v1',
        'cave_base': hex(cave_base), 'cave_bytes': len(cave),
        'cave_sha256': sha256_bytes(cave), 'hooks': hooks,
    }, indent=2) + '\n', encoding='utf-8')
    return out_dir


def run_build(
    *,
    stock_pkg: Path,
    output_dir: Path,
    plan: dict,
    version: str = '04.64',
    tag: str = 'p0',
    live_clang_name: str = 'clang-21',
    movie_clang_name: str = 'clang-18',
    llvm_bin: Path | None = None,
    font_path: Path | None = None,
    with_nfp_repo: Path | None = None,
    with_nfp_bundle: Path | None = None,
    main_only: bool = False,
) -> dict:
    """Execute full Stage 0-4 modular build from official Z_8_0311.bin."""
    if os.name != 'posix':
        raise RuntimeError('From-source AArch64 compilation requires Linux, WSL2, or POSIX LLVM 21 toolchain')

    missing = check_paths_for_plan(plan)
    if missing:
        raise FileNotFoundError(f'Missing repository paths for build plan: {missing[:5]}')

    live_clang, _ = find_compiler(live_clang_name, 21)
    opt_movie = find_optional_compiler(movie_clang_name, 18)
    movie_clang = opt_movie[0] if opt_movie else live_clang

    lbin = (llvm_bin or Path(live_clang).parent).resolve()
    os.environ['PATH'] = str(lbin) + os.pathsep + os.environ['PATH']
    for tool in ('ld.lld', 'llvm-nm', 'llvm-objcopy', 'llvm-objdump', 'llvm-readelf'):
        if not shutil.which(tool):
            raise RuntimeError(f'Missing LLVM tool on PATH: {tool}')

    out = output_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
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

    # Optional external NFP v0.5.1 compatibility composition (NON-FORK)
    nfp_receipt = None
    if plan['compat_nfp_enabled']:
        bundle_dir = with_nfp_bundle
        if bundle_dir is None:
            if with_nfp_repo is None:
                raise ValueError('compat/nfp enabled: pass --with-nfp <upstream-repo> or --with-nfp-bundle <dir>')
            print('=== [Stage 0 / compat/nfp] Relocating external upstream NikonFirmwarePatch v0.5.1 ===', flush=True)
            reloc_mod = load_mod('z8ext_relocate_nfp', REPO_ROOT / 'compat/nfp/relocate_nfp.py')
            bundle_dir = reloc_mod.build_relocated_bundle(with_nfp_repo, stock_main_path, s0 / 'nfp_relocated')
        apply_nfp = load_mod('z8ext_apply_nfp', REPO_ROOT / 'compat/nfp/apply_nfp.py')
        nfp_receipt = apply_nfp.apply(img, bundle_dir=bundle_dir)
        print(f"  [compat/nfp] Applied relocated NFP v0.5.1 ({nfp_receipt['applied_v050_windows']} windows, 0 collisions)", flush=True)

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
    first_style_off = 0x40B37214 - Layout.boot_init
    for k in range(275):
        p_off = first_style_off + k * 32
        assert struct.unpack_from('<H', blob_copy, p_off)[0] == 0x21F
        struct.pack_into('<H', blob_copy, p_off, 0x229)
    p_tbl = 0x200
    tbl_entries = []
    while True:
        dest, sz = struct.unpack_from('<II', blob_copy, p_tbl)
        p_tbl += 8
        if not sz:
            break
        tbl_entries.append((dest, sz))
    p_data = 0x608
    limit_ram_off = 0xA116D3400 - 0xA1162B000
    for dest, sz in tbl_entries:
        if dest <= limit_ram_off < dest + sz:
            lo = p_data + (limit_ram_off - dest)
            assert struct.unpack_from('<I', blob_copy, lo)[0] == 0x40
            struct.pack_into('<I', blob_copy, lo, 9)
            break
        p_data += sz
    img[nbo:nbo + len(blob_copy)] = blob_copy
    copy_at = COPY_END_SITE - BASE
    end_addr = max(new_c64['copy_end'], decode_copy_end(img[copy_at:copy_at + 8]))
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
        crop_payload = assemble_flat(live_clang, crop_dir / 'crop_fix.S', 0x4019FF40, [], tdp)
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
        (0x40CF4620, (0x5283000D, 0x528B000D), 0x5284000D),
        (0x40CF4630, (0x72A002AD, 0x72A0031D), 0x72A0038D),
    ]:
        off = addr - BASE
        assert struct.unpack_from('<I', img, off)[0] in old_ws
        struct.pack_into('<I', img, off, new_w)

    patch_c64_ui = load_mod('z8ext_patch_c64_ui', c64_tools / 'patch_c64_imenu_ui.py')
    patch_c64_ui.apply(img)

    if plan['xm6_dsp_enabled']:
        patch_xm6 = load_mod('z8ext_patch_xm6', REPO_ROOT / 'modules/filmsim-hdf/patch_xm6_elf0_stage0.py')
        xm6_meta = patch_xm6.apply(img, payload_dir=REPO_ROOT / 'modules/filmsim-hdf/xm6_coexist')
        patch_xm6.verify(img, xm6_meta)

    # Pure-EL1 pb-fix37 (0x40196000) + z8_display_lib (0x401A0000) + cardslot (0x401FE300)
    common_cflags = [
        '--target=aarch64-none-elf', '-Oz', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-mgeneral-regs-only', '-mstrict-align', '-mno-outline', '-mno-outline-atomics',
        '-ffunction-sections', '-fdata-sections', '-Wall', '-Wextra', '-Werror',
    ]
    pb_dir = REPO_ROOT / 'core/runtime/pb-fix37'
    disp_dir = REPO_ROOT / 'core/display'
    inc_dir = REPO_ROOT / 'core/include'
    disp_inc = disp_dir / 'include'

    pb_objs = []
    for name in ('hooks.S', 'runtime.c', 'preview.c', 'preview_writer.c', 'sync.c',
                 'native_sync.c', 'ui.c', 'native_ui.c', 'native_profile.c', 'settings.c'):
        o = s0 / 'objects' / f'pb_{name}.o'
        pb_objs.append(o)
        subprocess.run([
            live_clang, *common_cflags, '-DPB_SETTINGS_DISABLED',
            '-I', str(disp_inc), '-I', str(pb_dir), '-I', str(inc_dir),
            '-c', str(pb_dir / name), '-o', str(o),
        ], check=True)

    disp_objs = []
    for name in ('memory.c', 'scene.c', 'native_vg_call.S', 'native_display.c',
                 'display_profile.c', 'fx_glyph_export.c', 'slots_shutdown.c'):
        o = s0 / 'objects' / f'disp_{name}.o'
        disp_objs.append(o)
        if name.endswith('.S'):
            cmd = [live_clang, '--target=aarch64-none-elf', '-c', str(disp_dir / name), '-o', str(o)]
        else:
            extra = ['-DFX_FREESTANDING'] if name == 'memory.c' else []
            cmd = [live_clang, *common_cflags, *extra, '-I', str(disp_inc), '-I', str(inc_dir),
                   '-c', str(disp_dir / name), '-o', str(o)]
        subprocess.run(cmd, check=True)

    _, stock_ui_wait = decode_branch(stock, 0x40618B84)
    _, stock_ui_poll = decode_branch(stock, 0x40618BE0)
    pb_disp_defs = dict(
        pb_key_resume=0x41020848, pb_system_resume=0x40D60ED0,
        pb_delete_resume=0x4085C428, pb_protect_resume=0x4085BCB4,
        pb_leave_resume=0x4061A728, pb_state_resume=0x40619DE8,
        pb_ui_old_wait=stock_ui_wait, pb_ui_old_poll=stock_ui_poll,
    )
    ld0 = s0 / 'stage0_pb_disp.ld'
    ld0.write_text(
        '\n'.join(f'{k} = {v:#x};' for k, v in pb_disp_defs.items()) + """
ENTRY(pb_key_entry)
SECTIONS {
  . = 0x40196000;
  .pb : { *pb_*.o(.text* .rodata*) }
  ASSERT(. <= 0x4019f020, "pb-fix37 overflow")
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
    elf0 = s0 / 'stage0_pb_disp.elf'
    keep_syms = [
        'pb_key_entry', 'pb_system_entry', 'pb_delete_wrap', 'pb_protect_wrap',
        'pb_leave_entry', 'pb_state_entry', 'pb_ui_poll_wrap', 'pb_ui_wait_wrap',
        'pb_native_return', 'pb_open_wrap', 'pb_stat_wrap', 'pb_info_record',
        'pb_output_target_enabled', 'pb_output_target_enable', 'pb_output_backing_rectangle',
        'fx_memset', 'fx_memcpy', 'fx_memmove', 'fx_memcmp', 'fx_glyph',
        'fx_native_display_attach_global', 'fx_native_display_detach',
        'fx_native_display_is_current', 'fx_native_display_is_current_locked',
        'fx_native_display_present', 'fx_native_display_profile',
        'fx_slots_shutdown', 'memcpy', 'memmove', 'memset', 'memcmp',
    ]
    subprocess.run(['ld.lld', '--gc-sections', *(f'--undefined={s}' for s in keep_syms),
                    '-T', str(ld0), *map(str, pb_objs), *map(str, disp_objs), '-o', str(elf0)], check=True)
    nm0 = subprocess.check_output(['llvm-nm', '--defined-only', str(elf0)], text=True)
    s0_syms = {p[2]: int(p[0], 16) for l in nm0.splitlines() if len(p := l.split()) == 3}
    for sec, base_va in (('.pb', 0x40196000), ('.disp', 0x401A0000)):
        out_b = s0 / f'{sec.lstrip(".")}.bin'
        subprocess.run(['llvm-objcopy', '-O', 'binary', f'--only-section={sec}', str(elf0), str(out_b)], check=True)
        blob = out_b.read_bytes()
        img[base_va - BASE:base_va - BASE + len(blob)] = blob

    for at, sname, is_call in [
        (0x41020844, 'pb_key_entry', False), (0x40D60ECC, 'pb_system_entry', False),
        (0x4085C424, 'pb_delete_wrap', False), (0x4085BCB0, 'pb_protect_wrap', False),
        (0x4061A724, 'pb_leave_entry', False), (0x40619DE4, 'pb_state_entry', False),
        (0x40618B84, 'pb_ui_wait_wrap', True), (0x40618BE0, 'pb_ui_poll_wrap', True),
        (0x406CCBD8, 'pb_native_return', True), (0x40F4911C, 'pb_open_wrap', True),
        (0x40F49144, 'pb_stat_wrap', True),
    ]:
        img[at - BASE:at - BASE + 4] = enc_branch(at, s0_syms[sname], link=is_call)

    cs_dir = _build_cardslot_cave(live_clang, s0 / 'cardslot')
    cs_man = json.loads((cs_dir / 'manifest.json').read_text(encoding='utf-8'))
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
    subprocess.run([
        live_clang, '--target=aarch64-none-elf', '-O2', '-std=c11',
        '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(neon_scale), '-I', str(live_src / 'capture'),
        '-c', str(neon_scale / 'live_scale_neon.c'),
        '-o', str(obj / 'filmsim_19-live_scale_neon.c.o'),
    ], check=True)

    # 1c. Live Photo 21 units
    live_units = [
        'runtime.c', 'hooks.S',
        'capture/live_capture.c', 'capture/native_capture.c', 'capture/live_stream.c',
        'ui/live_ui.c',
        'codec/live_w5enc.c', 'codec/live_h264_idr.c', 'codec/live_mov.c', 'codec/live_jpeg.c',
        'codec/live_transaction.c', 'codec/native_files.c', 'codec/au_ring.c',
        'codec/preview_writer.c', 'codec/preview_reader.c', 'codec/live_hevc.c',
        'audio/live_audio.c', 'audio/live_audio_mov.c', 'audio/live_audio_native.c',
        'audio/live_audio_z8.c', 'audio/live_shutter_z8.c',
    ]
    live_objs = []
    for rel in live_units:
        o = obj / ('live_' + rel.replace('/', '_') + '.o')
        live_objs.append(o)
        subprocess.run([
            live_clang, '--target=aarch64-none-elf', '-Os', '-ffreestanding', '-fno-builtin',
            '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only', '-mstrict-align',
            '-mno-outline-atomics', '-DLA_WIDTH=1024', '-DLA_HEIGHT=680', '-DLA_RING_CAPACITY=96',
            '-DLA_SAMPLE_INTERVAL_US=25000', '-DLIVE_BITRATE=12000000', '-DLIVE_IDR_US=500000',
            '-DLIVE_ENCODE_SPEED=9', '-DLIVE_FILMSIM_POOL_HOOKS=1', '-Wall', '-Wextra', '-Werror',
            '-I', str(inc_dir), '-I', str(disp_inc), '-I', str(neon_scale), '-I', str(live_src),
            '-I', str(live_src / 'codec/freestanding'), '-I', str(layer0_dir),
            '-I', str(filmsim_src / 'runtime'), '-I', str(filmsim_src / 'include'),
            '-c', str(live_src / rel), '-o', str(o),
        ], check=True)
    filmsim_objs = sorted(obj.glob('filmsim_*.o'))

    # 1d. Core Layer 0 + optional LUT-3D (or zero-overhead stub)
    b1_common = [
        '--target=aarch64-none-elf', '-std=c11', '-ffreestanding', '-fno-builtin',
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
        subprocess.run([live_clang, '-Oz', '-mno-outline', '-mgeneral-regs-only', *b1_common,
                        '-c', str(layer0_dir / rel), '-o', str(o)], check=True)
    o_hooks = obj / 'v71r7_b1_lut_hooks.S.o'
    b1_objs.append(o_hooks)
    subprocess.run([live_clang, '--target=aarch64-none-elf', '-c', str(layer0_dir / 'lut_hooks.S'),
                    '-o', str(o_hooks)], check=True)

    if plan['lut_3d_enabled']:
        for rel in ('cube.c', 'cube_frame.c', 'layer0_color.c', 'lut_runtime.c'):
            o = obj / f'v71r7_b1_{rel}.o'
            b1_objs.append(o)
            subprocess.run([live_clang, '-Oz', '-mno-outline', '-mgeneral-regs-only', *b1_common,
                            '-c', str(lut_core_dir / rel), '-o', str(o)], check=True)
        for rel in ('cube_frame_neon.c', 'layer0_color_neon.c'):
            o = obj / f'v71r7_b1_{rel}.o'
            b1_objs.append(o)
            subprocess.run([live_clang, '-O2', *b1_common, '-c', str(lut_core_dir / rel), '-o', str(o)], check=True)
        b2_flags = [
            '--target=aarch64-none-elf', '-Oz', '-std=c11', '-ffreestanding', '-fno-builtin',
            '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only', '-mstrict-align',
            '-mno-outline-atomics', '-Wall', '-Wextra', '-Werror',
            '-I', str(inc_dir), '-I', str(layer0_dir), '-I', str(lut_core_dir), '-I', str(lut_menu_dir),
        ]
        for rel in ('photo_catalog.c', 'photo_journal.c', 'photo_ui.c', 'photo_worker.c', 'photo_menu_ro_tables.c'):
            o = obj / f'v71r7_b2_{rel}.o'
            b2_objs.append(o)
            subprocess.run([live_clang, *b2_flags, '-c', str(lut_menu_dir / rel), '-o', str(o)], check=True)
    else:
        o_stub = obj / 'v71r7_b1_lut_stub.c.o'
        b1_objs.append(o_stub)
        subprocess.run([live_clang, '-Oz', '-mno-outline', '-mgeneral-regs-only', *b1_common,
                        '-c', str(REPO_ROOT / 'modules/lut-3d/stub/lut_stub.c'), '-o', str(o_stub)], check=True)

    # 1e. Ext menu + slotcard + pair_journal + usb-diag + sq-video + xm6_c2_probe + face_geom_v2
    ext_flags = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-Oz', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mgeneral-regs-only', '-mstrict-align',
        '-mno-outline', '-mno-outline-atomics', '-Wall', '-Wextra', '-Werror',
        '-I', str(ext_menu_dir), '-I', str(c64_src_dir), '-I', str(sq_src_dir),
        '-I', str(ptp_src_dir), '-I', str(inc_dir), '-I', str(disp_inc),
        '-I', str(filmsim_src / 'include'), '-I', str(layer0_dir), '-I', str(lut_core_dir),
        '-I', str(live_src / 'ui'), '-I', str(live_src / 'codec'), '-I', str(live_src / 'codec/freestanding'),
        '-I', str(fp_src), '-I', str(fp_src / 'include'), '-I', str(fp_src / 'integration'),
        '-I', str(fp_src / 'reid_engine'), '-I', str(fp_src / 'a1a'), '-I', str(fp_ui),
        '-I', str(aio_src), '-I', str(aio_inc), '-I', str(aio_m1),
    ]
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
        sq_src_dir / 'sq_native_ro_tables.c',
        fp_src / 'integration/z8_xm6_c2_probe.c',
        aio_src / 'z8_face_geom_v2.c',
    ]
    for src_p in ext_c_srcs:
        o = obj / f'v71nf_ext_{src_p.name}.o'
        ext_objs.append(o)
        subprocess.run([live_clang, *ext_flags, '-c', str(src_p), '-o', str(o)], check=True)
    ext_asm_srcs = [sq_src_dir / 'sq_hooks.S']
    if plan.get('usb_diag_enabled'):
        ext_asm_srcs.insert(0, ptp_src_dir / 'z8_nf_ptp_trampoline.S')
    for asm_p in ext_asm_srcs:
        o = obj / f'v71nf_ext_{asm_p.name}.o'
        ext_objs.append(o)
        subprocess.run([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(asm_p), '-o', str(o)], check=True)

    # 1e2. AI AF + VIP Face Priority units (.ai_core, .ai_ext, .af_r113, .birdnp_v2, .enroll_ux, .face_vault, .af_aux, .r463_ext)
    fp_common = [
        '-DZ8_ENROLL_DETAIL=1',
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-mno-outline', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(fp_src), '-I', str(fp_src / 'include'), '-I', str(fp_src / 'reid_engine'),
        '-I', str(fp_src / 'integration'), '-I', str(fp_src / 'xm6_neupro'), '-I', str(fp_src / 'a1a'),
        '-I', str(fp_ui), '-I', str(aio_src), '-I', str(aio_inc),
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
        (fp_src / 'reid_engine/z8_reid_neon_kernels.c', ['-O2', '-fno-vectorize', '-fno-slp-vectorize', *fp_common]),
        (fp_src / 'a1a/z8_land5_neon.c', ['-O2', '-fno-vectorize', '-fno-slp-vectorize', *fp_common]),
        (fp_src / 'a1a/z8_a1a_neon.c', ['-O2', '-fno-vectorize', '-fno-slp-vectorize', *fp_common]),
    ]:
        o = obj / f'v71nf_aicore_{src_p.name}.o'
        aicore_objs.append(o)
        subprocess.run([live_clang, *flags_u, '-c', str(src_p), '-o', str(o)], check=True)
    for asm_p in (fp_ui / 'z8_ai_bluebox_trampoline.S', fp_src / 'el1_hook/z8_faceprio_trampoline.S'):
        o = obj / f'v71nf_aicore_{asm_p.name}.o'
        aicore_objs.append(o)
        subprocess.run([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(asm_p), '-o', str(o)], check=True)

    aio_common = [
        '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-std=c11', '-ffreestanding', '-fno-builtin',
        '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-ffunction-sections', '-fdata-sections', '-mstrict-align', '-mno-outline', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror',
        '-I', str(aio_src), '-I', str(aio_inc), '-I', str(ptp_src_dir),
        '-I', str(fp_src / 'include'), '-I', str(fp_src / 'integration'),
        '-I', str(fp_src / 'reid_engine'), '-I', str(fp_src / 'a1a'), '-I', str(fp_ui),
        '-I', str(ext_menu_dir), '-I', str(inc_dir),
    ]
    aiext_objs: list[Path] = []
    for s_name in ('z8_ipu_snap_trampoline.S', 'z8_cv_thresh_trampoline.S', 'z8_ipu_dir_lock.S'):
        o = obj / f'v71nf_aiext_{s_name}.o'
        aiext_objs.append(o)
        subprocess.run([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(aio_src / s_name), '-o', str(o)], check=True)
    for aio_rel in ('z8_ai_async_loader.c', 'z8_ipu_oneshot_snap.c', 'z8_subject_policy_v2.c',
                    'z8_allinone_probe.c', 'z8_route_b_loader.c', 'z8_cv_thresh.c'):
        o = obj / f'v71nf_aiext_{aio_rel}.o'
        aiext_objs.append(o)
        subprocess.run([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(aio_src / aio_rel), '-o', str(o)], check=True)

    r10_objs: list[Path] = []
    o_b1_s = obj / 'v71nf_r10_z8_hook_b1_trampoline.S.o'
    r10_objs.append(o_b1_s)
    subprocess.run([live_clang, '--target=aarch64-none-elf', '-mcpu=cortex-a53', '-c', str(aio_src / 'z8_hook_b1_trampoline.S'), '-o', str(o_b1_s)], check=True)
    for r10_rel in ('z8_hook_b1_af_roi.c', 'z8_birdnp_runtime.c'):
        o = obj / f'v71nf_r10_{r10_rel}.o'
        r10_objs.append(o)
        subprocess.run([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(aio_src / r10_rel), '-o', str(o)], check=True)
    o_fnp_neon = obj / 'v71nf_r10_z8_facenp_neon.c.o'
    r10_objs.append(o_fnp_neon)
    subprocess.run([live_clang, '-O2', '-fno-vectorize', '-fno-slp-vectorize', *aio_common, '-c', str(aio_src / 'z8_facenp_neon.c'), '-o', str(o_fnp_neon)], check=True)
    r10m_objs = [obj / 'v71nf_r10m_z8_facenp_runtime.c.o']
    subprocess.run([live_clang, '-Oz', '-mgeneral-regs-only', *aio_common, '-c', str(aio_src / 'z8_facenp_runtime.c'), '-o', str(r10m_objs[0])], check=True)

    enrux_objs = [obj / 'v71nf_enrux_z8_enroll_hud_card.c.o']
    subprocess.run([live_clang, *ext_flags, '-c', str(fp_ui / 'z8_enroll_hud_card.c'), '-o', str(enrux_objs[0])], check=True)
    fv_objs: list[Path] = []
    for src_p in (fp_ui / 'z8_voice_prompt.c', fp_ui / 'z8_face_vault.c', fp_ui / 'z8_face_inspector.c', aio_m1 / 'z8_m1_u384_arm64.c'):
        o = obj / f'v71nf_fv_{src_p.name}.o'
        fv_objs.append(o)
        subprocess.run([live_clang, *ext_flags, '-c', str(src_p), '-o', str(o)], check=True)

    # 1f. Link ELF
    req_s0 = [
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
        live_old_writer=0x409F262C, live_closed_resume=0x408B7C20,
        live_start_resume=0x40C26808, live_stop_resume=0x40C2681C,
        live_hold_resume=0x40C2682C, live_old_pool=0x4104356C,
        live_w5_bringup_resume=0x402F2D5C, live_stock_shutter_prepare=0x40F9CCCC,
        live_stock_shutter_fire=0x40F9CD54, sq_muxer_fps_resume=0x40D09098,
        sq_vui_fps_resume=0x402F72FC, sq_audio_mute_resume=0x407269C0,
        sq_isp_keep_resume=0x40D08518, sq_isp_drop_resume=0x40D085A0,
        sq_w5_err_resume=0x402F66F8, sq_w5_pad_resume=0x402F675C,
        sq_key_hook_resume=0x41020F84, sq_imenu_enable_resume=0x404D8CD8,
        sq_imenu_tile0_resume=0x404CC4CC, sq_imenu_banner_resume=0x404D312C,
        sq_c64_bmp_desc_chain=0x40B69150, sq_c64_bmp_ptr_chain=0x40B691B0,
        sq_rec_orient_lock_resume=0x4038D514, sq_muxer_b_fps_resume=0x40D212A8,
        sq_audio_mute_b_resume=0x40727C10, sq_isp_b_keep_resume=0x40D201E0,
        sq_isp_b_drop_resume=0x40D202F0, sq_nctg_fps_resume=0x406D2904,
        sq_nctg_cap_fps_resume=0x406D29D8, sq_pb_set_cfg_stock=0x40CF3FFC,
        sq_g2_focus_text_resume=0x4053C72C, sq_g1_banner_text_resume=0x40523EDC,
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
        '*v71nf_aicore_*.o *v71nf_aiext_*.o *v71nf_r10_*.o *v71nf_r10m_*.o '
        '*v71nf_enrux_*.o *v71nf_fv_*.o'
    )
    filmsim_inc_body = (filmsim_dir / 'filmsim_section.ld.inc').read_text(encoding='utf-8')
    filmsim_inc_body = filmsim_inc_body.replace(
        '*filmsim_0*.o(.text*)',
        '*v71nf_aicore_z8_sim_align.c.o(.text.sim_warp_nv12_common .text.z8_land5_align_face_64x64_rgb0) *filmsim_0*.o(.text*)',
    ).replace(
        '*filmsim_1*.o(.text*)',
        '*filmsim_1*.o(.text*) *v71nf_r10_z8_hook_b1_af_roi.c.o(.text.b1_motion_lead_step)',
    )
    ld1_body = f"""
ENTRY(live_ui_system_dispatch)
SECTIONS {{
  .live_shutter 0x4019f020 : {{ *(EXCLUDE_FILE({excl}) .live_shutter) }}
  ASSERT(. <= 0x4019ff40, "Live shutter bank exhausted")

  .ai_core 0x401a3000 : {{
    *v71nf_aicore_z8_ai_bluebox*.o(.text*)
    *v71nf_aicore_z8_faceprio*.o(.text*)
    *v71nf_aicore_z8_reid*.o(.text*)
    *v71nf_aicore_z8_land5*.o(.text*)
    *v71nf_aicore_z8_a1a*.o(.text*)
    *(.ai_core.r111*)
    . = ALIGN(16);
    *v71nf_aicore_*.o(.rodata*)
  }}
  ASSERT(. <= 0x401b0000, "AI core bank 0x401A3000..0x401B0000 exhausted")

  .ext_menu 0x401b0000 : {{
    *v71nf_aicore_z8_sim_align.c.o(.text.z8_nv12_crop_land5_roi_48x48_rgb0 .text.sim_sample_uv_q8)
    *v71nf_ext_*.o(.text*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text.pol_extract_cand)
    *filmsim_20-z8_xm6_bridge.c.o(.text*)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.text.b1_probe_box_cells)
    *(.ext_menu .ext_menu.*)
    *(.filmsim.pw)
    . = ALIGN(16);
    *v71nf_ext_*.o(.rodata*)
    *filmsim_20-z8_xm6_bridge.c.o(.rodata*)
  }}
  ASSERT(. <= 0x401e2000, "ext_menu bank exhausted")

  . = 0x401e2000;
  .text : {{
    *(EXCLUDE_FILE({excl}) .text*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text.pol_l2t_pack_subj)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.slot_set_state_err)
    *(.af_r113.r116.r126 .album_entry)
    *v71nf_aicore_z8_sim_align.c.o(.text.z8_land5_roi_q12_to_frame_q8 .text.z8_sim_div_round96_exact .text.sim_yuv_to_rgb_i8 .text.z8_nv12_sim_align_64x64_rgb0 .text.z8_nv12_sim_align_96x64_rgb)
  }}
  .rodata : {{ *(EXCLUDE_FILE({excl}) .rodata*) }}
  ASSERT(. <= 0x401fcd00, "live_primary collides with PortraitPB")

  .live_extra 0x401fd218 : {{ *(EXCLUDE_FILE({excl}) .live_extra) }}
  ASSERT(. <= 0x401fe000, "live_extra exhausted")

  .ai_ext 0x40976000 : {{
    *v71nf_aiext_z8_ipu_snap_trampoline.S.o(.text*)
    *v71nf_aiext_z8_ipu_oneshot_snap.c.o(.text*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.text*)
    *v71nf_aiext_z8_cv_thresh_trampoline.S.o(.text*)
    *v71nf_aiext_z8_cv_thresh.c.o(.text.cvt_resolve_*)
    *(.ai_ext .ai_ext.*)
    . = ALIGN(16);
    *v71nf_aiext_z8_ipu_snap_trampoline.S.o(.rodata*)
    *v71nf_aiext_z8_ipu_oneshot_snap.c.o(.rodata*)
    *v71nf_aiext_z8_subject_policy_v2.c.o(.rodata*)
    *v71nf_aiext_z8_cv_thresh_trampoline.S.o(.rodata*)
    *v71nf_aiext_z8_cv_thresh.c.o(.rodata*)
  }}
  ASSERT(. <= 0x4097f000, "AI ext bank 0x40976000..0x4097F000 exhausted (0x4097F000 is NFP ap_state!)")

  .v71r7_lut_menu 0x40981000 : {{
    *v71r7_b2_*.o(.text*)
    *v71nf_r10_z8_birdnp_runtime.c.o(.text.z8_birdnp_validate_header_fast)
    *v71nf_r10m_*.o(.text*)
    *(.v71r7_lut_menu .v71r7_lut_menu.*)
    . = ALIGN(16);
    *v71r7_b2_*.o(.rodata*)
    *v71nf_r10m_*.o(.rodata*)
  }}
  ASSERT(. <= 0x40990000, "Bank 2 lut_menu exhausted")
{filmsim_inc_body}
  .v71r7_lut_core 0x409db000 : {{
    *v71r7_b1_*.o(.text*)
    *v71nf_r10_z8_facenp_neon.c.o(.text*)
    *(.v71r7_lut_core .v71r7_lut_core.text*)
    . = ALIGN(16);
    *v71r7_b1_*.o(.rodata*)
    *v71nf_r10_z8_facenp_neon.c.o(.rodata*)
    *(.v71r7_lut_core.rodata*)
    . = ALIGN(4);
    *(.v71r7_lut_core.*)
  }}
  ASSERT(. <= 0x409ec000, "Bank 1 lut_core exhausted")

  .enroll_ux 0x40a06000 : {{
    *v71nf_enrux_*.o(.text*)
    *v71nf_aicore_z8_nv12_crop.c.o(.text*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.z8_ai_select_face_backend)
    *v71nf_aiext_z8_allinone_probe.c.o(.text.aio_try_start_next_queued)
    *v71nf_aiext_z8_cv_thresh.c.o(.text.z8_cv_thresh_eval_s1)
    *(.enroll_ux.r111*)
    . = ALIGN(16);
    *v71nf_enrux_*.o(.rodata*)
  }}
  ASSERT(. <= 0x40a10000, "Enroll UX bank exhausted")

  .face_vault 0x40a14000 : {{
    *v71nf_aicore_z8_sim_align.c.o(.text.z8_sim_solve_umeyama_q12 .text.sim_sample_y_q8)
    *v71nf_fv_*.o(.text*)
    *v71nf_aiext_z8_ipu_dir_lock.S.o(.face_vault*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.face_vault*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text.z8_ai_loader_step)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.text.b1_build_semantic_entry_from_group)
    *v71nf_aiext_z8_cv_thresh.c.o(.text.z8_cv_thresh_eval_s2)
    *(EXCLUDE_FILE(*v71nf_aicore_z8_ai_bluebox.c.o) .enroll_ux .enroll_ux.*)
    *(EXCLUDE_FILE(*v71nf_aicore_z8_faceprio_worker.c.o) .face_vault .face_vault.*)
    . = ALIGN(16);
    *v71nf_fv_*.o(.rodata*)
  }}
  ASSERT(. <= 0x40a20000, "Face Vault bank exhausted")

  .af_aux 0x40a24000 : {{
    *v71nf_aiext_z8_allinone_probe.c.o(.text*)
    *v71nf_aiext_z8_route_b_loader.c.o(.text*)
    *(.hil_ctrl .hil_ctrl.*)
    . = ALIGN(16);
    *v71nf_aiext_z8_allinone_probe.c.o(.rodata*)
    *v71nf_aiext_z8_route_b_loader.c.o(.rodata*)
  }}
  ASSERT(. <= 0x40a30000, "AF auxiliary bank 0x40A24000..0x40A30000 exhausted")

  .af_r113 0x40a32000 : {{
    *v71nf_r10_z8_hook_b1_trampoline.S.o(.text*)
    *v71nf_r10_z8_hook_b1_af_roi.c.o(.text*)
    *(.enroll_ux.wire*)
    *v71nf_aiext_z8_ai_async_loader.c.o(.text*)
    *v71nf_aiext_z8_cv_thresh.c.o(.text*)
    *(.af_r113.r116)
    *(.af_r113.r116.text*)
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
    *v71nf_r10_z8_birdnp_runtime.c.o(.text*)
    *v71nf_aicore_z8_faceprio_worker.c.o(.text.fp_copy_bird_roi_nv12_locked_wh)
    *v71nf_aicore_z8_faceprio_worker.c.o(.text.z8_birdnp_worker_tick)
    *(.enroll_ux.r110*)
    *v71nf_aicore_z8_faceprio_worker.c.o(.face_vault .face_vault.*)
    *(.pbf462 .pbf462.*)
    . = ALIGN(16);
    *v71nf_r10_z8_birdnp_runtime.c.o(.rodata*)
    *(.rodata.pbf462*)
  }}
  ASSERT(. <= 0x40a50000, "BIRDNP v2 bank exhausted")

  .r463_ext 0x40b5f000 : {{
    *(.r463_ext .r463_ext.*)
    . = ALIGN(16);
    *(.rodata.r463_ext*)
  }}
  ASSERT(. <= 0x40b62000, "r463 ext bank exhausted")

  .data : {{ *(.data*) }}
  .bss  : {{ *(.bss*) *(COMMON) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
"""
    ld1_path = s1 / 'payload.ld'
    ld1_path.write_text('\n'.join(f'{k} = {v:#x};' for k, v in defs.items()) + ld1_body, encoding='utf-8')
    elf1 = s1 / 'payload.elf'
    all_s1_objs = (
        live_objs + filmsim_objs + b1_objs + b2_objs + ext_objs
        + aicore_objs + aiext_objs + r10_objs + r10m_objs + enrux_objs + fv_objs
    )
    defined_g = {
        r.split()[-1]
        for r in subprocess.check_output(['llvm-nm', '--defined-only', '-g', *map(str, all_s1_objs)], text=True).splitlines()
        if len(r.split()) >= 3
    }
    keep_s1 = [f'--undefined={s}' for s in sorted(defined_g) if s.startswith((
        'live_', 'filmsim_', 'v71r7_', 'v71nf_', 'sq_', 'z8_', 'pb_', 'ext_',
    ))]
    subprocess.run([
        'ld.lld', '--gc-sections', '--icf=safe', *keep_s1,
        '-T', str(ld1_path), *map(str, all_s1_objs), '-o', str(elf1),
    ], check=True)
    undef = [l for l in subprocess.check_output(['llvm-nm', '-u', str(elf1)], text=True).splitlines() if l.strip()]
    assert not undef, f'Undefined symbols: {undef}'

    # Extract ELF banks and patch Stage 0 -> Stage 1
    elf_bytes = elf1.read_bytes()
    shoff = struct.unpack_from('<Q', elf_bytes, 40)[0]
    _, num, shstrndx = struct.unpack_from('<HHH', elf_bytes, 58)
    hdrs = [struct.unpack_from('<IIQQQQIIQQ', elf_bytes, shoff + i * 64) for i in range(num)]
    shstrs = elf_bytes[hdrs[shstrndx][4]:hdrs[shstrndx][4] + hdrs[shstrndx][5]]
    sec_names = [shstrs[h[0]:].split(b'\0', 1)[0].decode() for h in hdrs]
    bounds = {
        'shutter':    (0x4019F020, 0x4019FF40),
        'ai_core':    (0x401A3000, 0x401B0000),
        'ext_menu':   (0x401B0000, 0x401E2000),
        'primary':    (0x401E2000, 0x401FCD00),
        'extra':      (0x401FD218, 0x401FE000),
        'ai_ext':     (0x40976000, 0x4097F000),
        'lut_menu':   (0x40981000, 0x40990000),
        'filmsim':    (0x409B0000, 0x409D8000),
        'lut_core':   (0x409DB000, 0x409EC000),
        'enroll_ux':  (0x40A06000, 0x40A10000),
        'face_vault': (0x40A14000, 0x40A20000),
        'af_aux':     (0x40A24000, 0x40A30000),
        'af_r113':    (0x40A32000, 0x40A40000),
        'birdnp_v2':  (0x40A42000, 0x40A50000),
        'r463_ext':   (0x40B5F000, 0x40B62000),
    }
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

    stage0_bytes = s0_main.read_bytes()
    s1_img = bytearray(stage0_bytes)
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
        s1_img[lo - BASE:lo - BASE + len(data)] = data

    # Mandatory ROM Physical-Alias Collision Gate (prevents writable alias clobber like NFP 0x0A0FF7F000)
    alias_delta = 0x9CF600000
    bank_alias_pages = {}
    for rname, (lo, hi) in bounds.items():
        if lo >= 0x40200000:
            for pg in range(lo & ~0xFFF, (hi + 0xFFF) & ~0xFFF, 0x1000):
                bank_alias_pages[pg + alias_delta] = (rname, pg)
    for a_off in range(0, len(stage0_bytes) - 8, 4):
        v64 = struct.unpack_from('<Q', stage0_bytes, a_off)[0]
        if 0x0A0F760000 <= v64 < 0x0A10C00000:
            pg_pa = v64 & ~0xFFF
            if pg_pa in bank_alias_pages:
                rname, pg_va = bank_alias_pages[pg_pa]
                raise AssertionError(
                    f'ROM physical-alias collision at {BASE + a_off:#x} ({v64:#x}) vs bank {rname} ({pg_va:#x})'
                )

    # Install hooks
    for at, exp_hex, sname, is_call in [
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
        (0x40EA3638, 'fd3bed97' if plan['compat_nfp_enabled'] else 'f90300aa', 'live_writer_wrap', True),
        (0x406CD468, 'ae370694', 'live_open_wrap',          True),
        (0x402F2D58, 'ff0302d1', 'live_w5_bringup_entry',   False),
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
                (0x407DEA74, '099c9cd2', 'z8_nf_ptp_lookup',     False),
                (0x407DD4A0, '888e9cd2', 'z8_nf_ptp_session',    False),
                (0x40356A74, 'f60f1df8', 'z8_nf_ptp_operations', False),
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
        (0x404CC4C8, '55d94029', 'sq_imenu_tile0_entry',       False),
        (0x404D3128, '150940b9', 'sq_imenu_banner_entry',      False),
        (0x4032DC80, '34ed2014', 'sq_bmp_desc_entry',          False),
        (0x4032DD60, '14ed2014', 'sq_bmp_ptr_entry',           False),
        (0x4038D510, 'f75bbda9', 'sq_rec_orient_lock_entry',   False),
        (0x40D212A4, 'a20640f9', 'sq_muxer_b_fps_entry',       False),
        (0x40727C0C, '083140b9', 'sq_audio_mute_b_entry',      False),
        (0x40D201DC, 'bd080034', 'sq_isp_gate_b_entry',        False),
        (0x406D2900, '28a41029', 'sq_nctg_fps_entry',          False),
        (0x406D29D4, '28a41129', 'sq_nctg_cap_fps_entry',      False),
        (0x4071AFF0, '03641794', 'sq_pb_cfg_fix_entry',        True),
        (0x4053C728, 'e103162a', 'sq_g2_focus_text_entry',     False),
        (0x40523ED8, '61620091', 'sq_g1_banner_text_entry',    False),
        (0x40FEAE50, '00013fd6', 'z8_faceprio_a0_trampoline',  True),
        (0x410EDA58, '1b06f397', 'z8_faceprio_a0_post_sync_trampoline', True),
        (0x40FEAEC0, 'ad340094', 'z8_faceprio_a1_trampoline',  True),
        (0x40C997BC, '80033fd6', 'z8_ipu_snap_trampoline',     True),
        (0x40FE86D0, '7a0cf597', 'z8_route_b_pre_slot29_hook', True),
        (0x410EDCDC, '6a6a0094', 'z8_hook_b1_trampoline',      True),
        (0x40C9B2DC, 'c0035fd6', 'z8_hook_ipu_init_dir_tail',  False),
        (0x40C9AB8C, 'c53b0094', 'z8_hook_ipu_load_models_gdma', True),
        (0x40C9AC08, '091080d2', 'z8_hook_ipu_load_one_entry', False),
        (0x40C9A05C, '881d9bd2', 'z8_hook_ipu_is_ready',       False),
        (0x403EE36C, '8a9e0a94', 'z8_fp_plane3_clut_hook',     True),
        (0x40380A9C, '20030014', 'z8_fp_plane3_box_entry',     False),
        (0x40D51974, '7a9b0994', 'z8_enroll_s2_hook_entry',    True),
        (0x40FF033C, '327d8052', 'z8_cv_thresh_s1_trampoline', True),
        (0x40FF1194, '1f2d0094', 'z8_cv_thresh_s2_trampoline', True),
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

    # RAM init patches: Setup Ext (2) + Native S&Q (8) + optional Photo LUT Row 47 (2)
    gen_ext = load_mod('z8ext_gen_ext', ext_menu_dir / 'gen_ext_menu_tables.py')
    gen_sq = load_mod('z8ext_gen_sq', sq_src_dir / 'gen_sq_native_tables.py')
    ram_patches = (
        gen_ext.build_ram_init_patches(
            stage0_bytes,
            parent_desc_va=symbols['v71nf_setup_parent_desc'],
            ext_vector_va=symbols['v71nf_ext_child_vector'],
            ext_desc_va=symbols['v71nf_ext_child_desc'],
        )
        + gen_sq.build_ram_init_patches(stage0_bytes, symbols)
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
        fp = font_path.resolve() if font_path else find_default_font()
        if not fp or not fp.is_file():
            raise RuntimeError('No CJK font found; pass --font /path/to/font.ttc or --skip-fontzh')
        s3 = out / 'stage3'
        s3_fonts = s3 / 'fonts'
        s3_fonts.mkdir(parents=True, exist_ok=True)
        font_zh = REPO_ROOT / 'core/font-cjk'
        subprocess.run([
            sys.executable, '-B', str(font_zh / 'build_cjk_hif.py'),
            '--stock-main', str(stock_main_path), '--ttf', str(fp), '--out-dir', str(s3_fonts),
        ], check=True)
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

    # Zero-Fenestra signature check on 81.8 MB MAIN
    main_bytes = final_main.read_bytes()
    for sig in (b'FXBOOT1', b'FXCONF1', b'WonderLantern', b'STARTUP-Z8.0', b'BOOT-Z8.FLAG',
                b'LIVEPHOTO.WLM', b'FILMSIM.WLM', b'SLOTCARD.WLM', b'PORTRAIT.WLM', b'FXLUT.WLM'):
        assert main_bytes.find(sig) == -1, f'Forbidden Fenestra signature found: {sig!r}'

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
    }
    (out / 'manifest.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    return receipt
