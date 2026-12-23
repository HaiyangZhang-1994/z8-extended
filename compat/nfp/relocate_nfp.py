#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Non-fork external relocator for upstream XinmiaoZhao/NikonFirmwarePatch v0.5.2 (b01d1a6).

Reads strictly read-only upstream XinmiaoZhao/NikonFirmwarePatch (v0.4.0 and v0.5.2)
via `git archive` / `git show` into a temporary directory and stock Nikon Z8 C 3.11
MAIN (`2b43a31c...`), compiles all 29 ARM64 upstream units bit-exact against
`resources/compiled.json`, compiles & word-diff-audits all 18 relocated/modified units
(`opengate` + 17 relocated ASM units), composes both un-relocated and relocated full
4-group NFP v0.5.2 (omitting shadowed `About NFP` so Stage 1 Setup Menu Row 0 stays
intact), runs exhaustive binary / pointer / ARM64 disassembly / upstream contract audits,
and emits:
  - <out>/manifest.json
  - <out>/v050_bundle.bin  (zlib-compressed payload blob)

All relocated NFP v0.5.2 code, tables, and RW-alias RAM slots sit strictly below
0x40B50000 with 0 byte collisions and 0 physical-alias collisions against all 29
z8-extended C 4.71 banks (including Stage 0 C64 0x40B50000..0x40B6B000, relocated
.fp_f2_menu 0x40B6B000..0x40B70000, Stage 3 cjk_ext_1/2, Legacy Movie Hook,
retired .enroll_ux 0x40A06000..0x40A10000, and all 6 Face P0 banks):

  - R1  heif_base         0x40B70000..0x40B72000 -> 0x40955000..0x40957000 (-0x21B000)
  - R2  heif_retouch      0x40B72000..0x40B74000 -> 0x409FC000..0x409FE000 (-0x176000; RAM 0xA0FFFDF00)
  - R3  area_geom_pb      0x40B7C000..0x40B80000 -> 0x40969000..0x4096D000 (-0x213000)
  - R4a area_menu         0x40B80000..0x40B80684 -> 0x4096D000..0x4096D684 (-0x213000)
  - R4b area_sizes        0x40B82000..0x40B82190 -> 0x4096E000..0x4096E190 (-0x214000)
  - R5  area_icons_wide   0x40B84000..0x40B866A0 -> 0x40B45000..0x40B48000 (-0x03F000)
  - R6  area_af_tables    0x40B88000..0x40B8F200 -> 0x40B11000..0x40B18200 (-0x077000)
  - R7a area_p2_quick     0x40B90000..0x40B92F20 -> 0x40AF4000..0x40AF6F20 (-0x09C000)
  - R7b area_p2_variants  0x40B95000..0x40B97000 -> 0x40AF7000..0x40AF9000 (-0x09E000)
  - R8  area_rawfx        0x40B98000..0x40B9A2A8 -> 0x40971000..0x409732A8 (-0x227000)
  - R9  area_hlg_develop  0x40B9A400..0x40B9AF98 -> 0x40AF9400..0x40AF9F98 (-0x0A1000; RAM 0xA100F9F80)
  - R10 area_overlay      0x40B9B000..0x40B9BF98 -> 0x40A11000..0x40A11F98 (-0x18A000; RAM 0xA10011F80)
  - R11 area_marks        0x40B9C000..0x40B9CE20 -> 0x409D9000..0x409D9E20 (-0x1C3000)
  - R12 area_retouch      0x40B9D000..0x40B9EE3C -> 0x40B0B000..0x40B0CE3C (-0x092000)
  - R13 area_c120_trim    0x40B9F000..0x40B9FD38 -> 0x40B0D000..0x40B0DD38 (-0x092000; RAM 0xA1010D000)
  - R14 q3_stash_ram      0x40950000 (0xA0FF50000) -> 0x40952000 (0xA0FF52000) (+0x2000)
  - STR tables_photo      0x40A88000 -> 0x40A80000 (0x40A80000..0x40AF2C00, 3264 entries/lang)
"""
from __future__ import annotations

import argparse
import binascii
import hashlib
import io
import json
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zlib

HERE = pathlib.Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))
from core.package import MAIN_BYTES, PACKAGE_BYTES, Z8Package

UPSTREAM_URL = 'https://github.com/XinmiaoZhao/NikonFirmwarePatch.git'
UPSTREAM: pathlib.Path | None = None
STOCK_MAIN_PATH: pathlib.Path | None = None
OUT_DIR: pathlib.Path | None = None
EXPECTED_STOCK_SHA = '2b43a31c9de838f84b12416de4348a7004e65be07f853ec56ec2b10f3a8e3853'

BASE = 0x40160000
TARGET_TAG = 'v0.5.2'

# Exact relocation deltas (all 4 KiB-aligned except R9 which preserves its 0x400/0xF80 page offsets)
D_HEIF_BASE = -0x21B000    # 0x40B70000..0x40B72000 -> 0x40955000..0x40957000
D_HEIF_RT   = -0x176000    # 0x40B72000..0x40B74000 -> 0x409FC000..0x409FE000
D_AREA_GEOM = -0x213000    # 0x40B7C000..0x40B80684 -> 0x40969000..0x4096D684 (geom, pb, resize, menu)
D_AREA_SZ   = -0x214000    # 0x40B82000..0x40B82190 -> 0x4096E000..0x4096E190
D_AREA_ICON = -0x03F000    # 0x40B84000..0x40B866A0 -> 0x40B45000..0x40B48000
D_AREA_AF   = -0x077000    # 0x40B88000..0x40B8F200 -> 0x40B11000..0x40B18200
D_AREA_P2   = -0x09C000    # 0x40B90000..0x40B92F20 -> 0x40AF4000..0x40AF6F20
D_AREA_VAR  = -0x09E000    # 0x40B95000..0x40B97000 -> 0x40AF7000..0x40AF9000
D_AREA_RFX  = -0x227000    # 0x40B98000..0x40B9A2A8 -> 0x40971000..0x409732A8
D_AREA_HLG  = -0x0A1000    # 0x40B9A400..0x40B9AF98 -> 0x40AF9400..0x40AF9F98
D_AREA_OVL  = -0x18A000    # 0x40B9B000..0x40B9BF98 -> 0x40A11000..0x40A11F98
D_AREA_MRK  = -0x1C3000    # 0x40B9C000..0x40B9CE20 -> 0x409D9000..0x409D9E20
D_AREA_RET  = -0x092000    # 0x40B9D000..0x40B9FD38 -> 0x40B0B000..0x40B0DD38 (retouch + c120 + trim)
D_STR_TBL   = -0x008000    # TABLES_PHOTO 0x40A88000 -> 0x40A80000

ALL_VALID_DELTAS = {
    D_HEIF_BASE, D_HEIF_RT, D_AREA_GEOM, D_AREA_SZ, D_AREA_ICON, D_AREA_AF,
    D_AREA_P2, D_AREA_VAR, D_AREA_RFX, D_AREA_HLG, D_AREA_OVL, D_AREA_MRK,
    D_AREA_RET, D_STR_TBL,
}

# 17 relocated ASM units (all upstream paths under patches/z8*)
RELOC_ASM_UNITS = [
    ('heif-format',      'patches/z8heif/format/hooks.S',      0x40B70000, 0x40B718D0, D_HEIF_BASE),
    ('heif-capture',     'patches/z8heif/capture/hooks.S',     0x40B718D0, 0x40B71950, D_HEIF_BASE),
    ('heif-srgb',        'patches/z8heif/srgb/hooks.S',        0x40B71950, 0x40B71A00, D_HEIF_BASE),
    ('heif-movie',       'patches/z8heif/movie/hooks.S',       0x40B71A20, 0x40B71B00, D_HEIF_BASE),
    ('heif-drive',       'patches/z8heif/drive/hooks.S',       0x40B71B00, 0x40B71D00, D_HEIF_BASE),
    ('heif-icc',         'patches/z8heif/icc/hooks.S',         0x40B71D00, 0x40B72000, D_HEIF_BASE),
    ('heif-retouch',     'patches/z8heif/retouch/hooks.S',     0x40B72000, 0x40B74000, D_HEIF_RT),
    ('area-formula',     'patches/z8area/formula/hooks.S',     0x40B7D800, 0x40B7E000, D_AREA_GEOM),
    ('area-sizes',       'patches/z8area/sizes/hooks.S',       0x40B82000, 0x40B84000, D_AREA_SZ),
    ('area-thumbnail',   'patches/z8area/thumbnail/hooks.S',   0x40B91200, 0x40B91400, D_AREA_P2),
    ('area-quick',       'patches/z8area/quick/hooks.S',       0x40B91800, 0x40B92000, D_AREA_P2),
    ('area-rawfx',       'patches/z8area/rawfx/hooks.S',       0x40B98000, 0x40B9A000, D_AREA_RFX),
    ('area-hlg-develop', 'patches/z8area/hlg_develop/hooks.S', 0x40B9A400, 0x40B9AF80, D_AREA_HLG),
    ('area-overlay',     'patches/z8area/overlay/hooks.S',     0x40B9B000, 0x40B9BF80, D_AREA_OVL),
    ('area-marks',       'patches/z8area/marks/hooks.S',       0x40B9C000, 0x40B9D000, D_AREA_MRK),
    ('area-retouch',     'patches/z8area/retouch/hooks.S',     0x40B9D000, 0x40BA0000, D_AREA_RET),
    ('area-c120',        'patches/z8area/c120/hooks.S',        0x40B9F020, 0x40B9F7C0, D_AREA_RET),
]

# Complete 29-bank forbidden list (exact sync with compat/nfp/manifest.json & apply_nfp.py)
FORBIDDEN_BANKS = (
    ('z8_low_caves',      0x40196000, 0x40200000),
    ('cjk_ext_1',         0x408C6000, 0x40951000),
    ('q3_stash_zero',     0x40952000, 0x40953000),
    ('face_ux',           0x40958000, 0x40960000),
    ('ai_ext',            0x40976000, 0x4097F000),
    ('lut_menu',          0x40981000, 0x40990000),
    ('bird_af',           0x40990000, 0x409B0000),
    ('filmsim_rx',        0x409B0000, 0x409D8000),
    ('lut_core',          0x409DB000, 0x409EC000),
    ('legacy_movie_hook', 0x40A02000, 0x40A06000),
    ('enroll_ux_retired', 0x40A06000, 0x40A10000),
    ('face_vault',        0x40A14000, 0x40A20000),
    ('af_aux',            0x40A24000, 0x40A30000),
    ('af_r113',           0x40A32000, 0x40A40000),
    ('birdnp_v2',         0x40A42000, 0x40A50000),
    ('face_ux_grid',      0x40AFA000, 0x40B00000),
    ('face_reid_p0',      0x40B01000, 0x40B08000),
    ('face_ux_font',      0x40B1B000, 0x40B20000),
    ('bird_pictures',     0x40B20000, 0x40B43000),
    ('face_ux_p0',        0x40B49000, 0x40B50000),
    ('c64_fpf2_and_cjk2', 0x40B50000, 0x40C00000),
)

SPECIAL_OFFS_V040 = {0x407138D0 - BASE, 0x41184D8C - BASE}
SPECIAL_OFFS_V052 = {0x407138D0 - BASE, 0x40CF4620 - BASE, 0x41184D8C - BASE}

OLD_RW_ALIASES = (
    0xA0FF50000,  # Q3_STASH -> 0xA0FF52000
    0xA10173F00,  # heif-retouch snapshot -> 0xA0FFFDF00
    0xA1019AF80,  # area-hlg-develop state -> 0xA100F9F80
    0xA1019BF80,  # area-overlay state -> 0xA10011F80
    0xA1019F000,  # area-retouch trim state -> 0xA1010D000
    0xA101A4000,  # about state (omitted)
)
OLD_RW_LOW32 = {x & 0xFFFFFFFF for x in OLD_RW_ALIASES}


def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def _sign_extend(val: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (val ^ sign) - sign


def _decode_arm64_branch_target(pc: int, w: int) -> tuple[str, int] | None:
    """Pure-Python exact ARM64 PC-relative branch decoder (B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ)."""
    op6 = w >> 26
    if op6 == 0x05:
        return ('b', pc + _sign_extend(w & 0x3FFFFFF, 26) * 4)
    if op6 == 0x25:
        return ('bl', pc + _sign_extend(w & 0x3FFFFFF, 26) * 4)
    if (w & 0xFF000010) == 0x54000000:
        return ('b.cond', pc + _sign_extend((w >> 5) & 0x7FFFF, 19) * 4)
    if (w & 0x7E000000) == 0x34000000:
        mnem = 'cbnz' if (w & 0x01000000) else 'cbz'
        return (mnem, pc + _sign_extend((w >> 5) & 0x7FFFF, 19) * 4)
    if (w & 0x7E000000) == 0x36000000:
        mnem = 'tbnz' if (w & 0x01000000) else 'tbz'
        return (mnem, pc + _sign_extend((w >> 5) & 0x3FFF, 14) * 4)
    return None


def _decode_arm64_movk_movz(w: int) -> tuple[str, int, int, int] | None:
    """Decode MOVZ/MOVK -> (mnem, rd, imm16, hw_shift)."""
    if (w & 0x7F800000) == 0x52800000:
        return ('movz', w & 31, (w >> 5) & 0xFFFF, ((w >> 21) & 3) * 16)
    if (w & 0x7F800000) == 0x72800000:
        return ('movk', w & 31, (w >> 5) & 0xFFFF, ((w >> 21) & 3) * 16)
    return None


def export_git_tag(repo: pathlib.Path, tag: str, dst: pathlib.Path) -> None:
    """Strictly read-only export of a git tag into dst."""
    tar_bytes = subprocess.check_output(['git', '-C', str(repo), 'archive', tag])
    with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode='r:') as tf:
        tf.extractall(dst)


def patch_file(root: pathlib.Path, rel: str, subs: list[tuple[str, str]]) -> None:
    p = root / rel
    txt = p.read_text(encoding='utf-8')
    for old, new in subs:
        cnt = txt.count(old)
        assert cnt == 1, f'{rel}: expected 1 match for {old!r}, got {cnt}'
        txt = txt.replace(old, new, 1)
    p.write_text(txt, encoding='utf-8')


def import_fresh(root: pathlib.Path):
    """Clear upstream module caches and import fresh from root."""
    prefixes = (
        'features', 'patches', 'z8patch', 'z8opengate', 'z8anamorphic', 'z8prores',
        'z8h265', 'z8log', 'z8quality', 'z8heif', 'z8area', 'z8pixelshift', 'z8precapture',
    )
    for k in list(sys.modules):
        if k == 'features' or any(k == p or k.startswith(p + '.') for p in prefixes):
            del sys.modules[k]
    if str(root) in sys.path:
        sys.path.remove(str(root))
    sys.path.insert(0, str(root))


def _rewrite_asm_source(name: str, src_text: str) -> str:
    """Rewrite all cross-unit hardcoded addresses & RW-alias RAM macros for a relocated v0.5.2 ASM unit."""
    def sub_exact(txt: str, old: str, new: str, expect: int = 1) -> str:
        c = txt.count(old)
        assert c == expect, f'{name}: expected {expect}x {old!r}, got {c}'
        return txt.replace(old, new)

    if name == 'heif-format':
        src_text = sub_exact(src_text, 'original_40B72000', f'original_{0x40B72000 + D_HEIF_RT:08X}')
    elif name == 'heif-capture':
        src_text = sub_exact(src_text, 'original_40B71A20', f'original_{0x40B71A20 + D_HEIF_BASE:08X}')
    elif name == 'heif-srgb':
        src_text = sub_exact(src_text, 'original_40B71A38', f'original_{0x40B71A38 + D_HEIF_BASE:08X}')
    elif name == 'heif-movie':
        src_text = sub_exact(src_text, 'original_40B7044C', f'original_{0x40B7044C + D_HEIF_BASE:08X}')
    elif name == 'heif-drive':
        def repl_drv(m):
            old_va = int(m.group(1), 16)
            assert 0x40B70000 <= old_va < 0x40B718D0, hex(old_va)
            return f'original_{old_va + D_HEIF_BASE:08X}'
        src_text, nsub = re.subn(r'original_(40B7[0-9A-Fa-f]{4})', repl_drv, src_text)
        assert nsub == 4, (name, nsub)
    elif name == 'heif-retouch':
        def repl_rt(m):
            old_va = int(m.group(1), 16)
            assert 0x40B70000 <= old_va < 0x40B72000, hex(old_va)
            return f'original_{old_va + D_HEIF_BASE:08X}'
        src_text, nsub = re.subn(r'original_(40B7[0-9A-Fa-f]{4})', repl_rt, src_text)
        assert nsub == 11, (name, nsub)
        src_text = sub_exact(src_text, 'mov64   x1, 0x40B70BA8', f'mov64   x1, {0x40B70BA8 + D_HEIF_BASE:#010X}')
        src_text = sub_exact(src_text, 'mov64   x1, 0x40B70B30', f'mov64   x1, {0x40B70B30 + D_HEIF_BASE:#010X}')
        # Private RAM snapshot: VA 0x40B73F00 -> 0x409FDF00 => RW alias 0xA10173F00 -> 0xA0FFFDF00
        src_text = sub_exact(src_text, 'mov64   \\r, 0xA10173F00', 'mov64   \\r, 0xA0FFFDF00')
    elif name == 'area-formula':
        # playback_af_tables: 0x40B88000 -> 0x40B11000
        src_text = sub_exact(
            src_text,
            '    movz x11, #0x8000\n    movk x11, #0x40b8, lsl #16',
            '    movz x11, #0x1000\n    movk x11, #0x40b1, lsl #16',
        )
    elif name == 'area-quick':
        # variants: 0x40B95000 -> 0x40AF7000
        src_text = sub_exact(
            src_text,
            '    movz x1,#0x5000\n    movk x1,#0x40b9,lsl #16',
            '    movz x1,#0x7000\n    movk x1,#0x40af,lsl #16',
        )
        assert '0x40b9' not in src_text.lower()
    elif name == 'area-rawfx':
        src_text = sub_exact(src_text, 'original_40B9ED00', f'original_{0x40B9ED00 + D_AREA_RET:08X}')
        src_text = sub_exact(src_text, 'original_40B9ED20', f'original_{0x40B9ED20 + D_AREA_RET:08X}')
    elif name == 'area-hlg-develop':
        # Private RAM: 0x40B9AF80 -> 0x40AF9F80 => RW alias 0xA1019AF80 -> 0xA100F9F80
        src_text = sub_exact(
            src_text,
            '    mov \\reg, #0xaf80\n    movk \\reg, #0x1019, lsl #16',
            '    mov \\reg, #0x9f80\n    movk \\reg, #0x100f, lsl #16',
        )
        src_text = sub_exact(src_text, 'original_40B9D088', f'original_{0x40B9D088 + D_AREA_RET:08X}', expect=2)
        src_text = sub_exact(src_text, 'original_40B9EA00', f'original_{0x40B9EA00 + D_AREA_RET:08X}')
    elif name == 'area-overlay':
        # Private RAM: 0x40B9BF80 -> 0x40A11F80 => RW alias 0xA1019BF80 -> 0xA10011F80
        src_text = sub_exact(
            src_text,
            '    mov \\reg, #0xbf80\n    movk \\reg, #0x1019, lsl #16',
            '    mov \\reg, #0x1f80\n    movk \\reg, #0x1001, lsl #16',
        )
        src_text = sub_exact(src_text, 'original_40B9D088', f'original_{0x40B9D088 + D_AREA_RET:08X}', expect=2)
        src_text = sub_exact(src_text, 'original_40B9D000', f'original_{0x40B9D000 + D_AREA_RET:08X}', expect=2)
    elif name == 'area-marks':
        # I_RECORDS: 0x40B92838 -> 0x40AF6838; ROWS: 0x40B80000 -> 0x4096D000; VARIANTS+56: 0x40B95038 -> 0x40AF7038
        src_text = sub_exact(src_text, 'addr32  x16, 0x2838, 0x40b9', 'addr32  x16, 0x6838, 0x40af')
        src_text = sub_exact(src_text, 'addr32  x16, 0x0000, 0x40b8', 'addr32  x16, 0xd000, 0x4096')
        src_text = sub_exact(src_text, 'addr32  x16, 0x5038, 0x40b9', 'addr32  x16, 0x7038, 0x40af')
    elif name == 'area-retouch':
        # Trim RAM: 0x40B9F000 -> 0x40B0D000 => RW alias 0xA1019F000 -> 0xA1010D000
        src_text = sub_exact(src_text, 'addr    \\reg, 0xf000, 0x1019, 0xa', 'addr    \\reg, 0xd000, 0x1010, 0xa')
        src_text = sub_exact(
            src_text,
            '    mov     x8, #0xf000\n    movk    x8, #0x1019, lsl #16',
            '    mov     x8, #0xd000\n    movk    x8, #0x1010, lsl #16',
        )
        src_text = sub_exact(src_text, 'original_40B9D088', f'original_{0x40B9D088 + D_AREA_RET:08X}')
    return src_text


def compile_and_relocate_tree(src_dir: pathlib.Path, reloc_dir: pathlib.Path, tag_label: str) -> dict:
    """Compile all 29 upstream v0.5.2 units bit-exact, then compile & bit-audit the 18
    relocated/modified units and patch reloc_dir Python/JSON/.S sources."""
    import_fresh(src_dir)
    from patches.z8patch import compiled as up_compiled
    from patches.z8patch.asm import link_elf as asm_link_elf
    from patches.z8opengate.linker import link_elf as og_link_elf

    cjson_up = json.loads((src_dir / 'resources/compiled.json').read_text(encoding='utf-8'))['units']
    compiler_ver = subprocess.check_output(['clang', '--version'], text=True).splitlines()[0]

    # 1. Compile ALL 29 upstream units verbatim and assert 100% bit-exact match with compiled.json
    orig_bins: dict[str, bytes] = {}
    for uname in sorted(cjson_up):
        code, meta = up_compiled.compile_unit(uname, 'clang')
        exp = cjson_up[uname]
        assert len(code) == exp['bytes'], f'{tag_label} {uname}: len {len(code)} != {exp["bytes"]}'
        assert sha(code) == exp['sha256'], f'{tag_label} {uname}: sha mismatch'
        assert meta['symbols'] == exp['symbols'], f'{tag_label} {uname}: symbols mismatch'
        orig_bins[uname] = code
        (src_dir / 'resources' / f'{uname}.bin').write_bytes(code)
    print(f'[{tag_label}] Compiled & bit-verified all {len(orig_bins)} upstream units against compiled.json ({compiler_ver}).')

    # 2. Clone src_dir -> reloc_dir and build relocated unit binaries
    if reloc_dir.exists():
        shutil.rmtree(reloc_dir)
    shutil.copytree(src_dir, reloc_dir)

    units_manifest: dict[str, dict] = {}
    reloc_names = {x[0] for x in RELOC_ASM_UNITS} | {'opengate'}
    for uname in sorted(cjson_up):
        if uname not in reloc_names:
            raw = orig_bins[uname]
            (reloc_dir / 'resources' / f'{uname}.bin').write_bytes(raw)
            units_manifest[uname] = dict(
                relocated=False,
                bytes=len(raw),
                sha256=sha(raw),
                symbols=cjson_up[uname]['symbols'],
            )

    # 2a. Compile opengate with -DQ3_STASH_RAM=0xa0ff52000 (R14)
    with tempfile.TemporaryDirectory() as td:
        obj = pathlib.Path(td) / 'og.o'
        flags = [
            '-target', 'aarch64-none-elf', '-x', 'assembler-with-cpp',
            '-DFULL_OUTPUT=1', '-DWITH_Q3=1', '-DQ3_STASH_RAM=0xa0ff52000',
            '-DQ3_FINE_TABLE=0x40953000', '-DQ3_BASIC_TABLE=0x409533f0', '-DOG_TIER_DELTA=0x4000',
        ]
        subprocess.run(['clang', *flags, '-c', str(src_dir / 'patches/z8opengate/src/d10_hooks.S'), '-o', str(obj)], check=True)
        raw, entries, _relocs = og_link_elf(obj.read_bytes())
        code = bytearray(raw)
        off = 0x40960CBC - 0x40960000
        assert code[off:off + 4] == bytes.fromhex('1f1100b9')
        target = entries['og_leave_display_hook']
        struct.pack_into('<I', code, off, 0x94000000 | (((target - 0x40960CBC) // 4) & 0x3FFFFFF))
        code = bytes(code)

        orig_og = orig_bins['opengate']
        assert len(code) == len(orig_og), (len(code), len(orig_og))
        syms = {k: dict(va=hex(v), bytes=0) for k, v in entries.items()}
        assert syms == cjson_up['opengate']['symbols'], 'opengate symbols shifted!'

        wdiffs = []
        for i in range(0, len(code), 4):
            w0 = struct.unpack_from('<I', orig_og, i)[0]
            w1 = struct.unpack_from('<I', code, i)[0]
            if w0 != w1:
                wdiffs.append((hex(0x40960000 + i), hex(w0), hex(w1)))
        assert len(wdiffs) == 1, f'Expected exactly 1 opengate word diff, got {wdiffs}'
        va_s, w0_s, w1_s = wdiffs[0]
        assert int(va_s, 16) == 0x409628F0 and int(w0_s, 16) == 0x0FF50000 and int(w1_s, 16) == 0x0FF52000, wdiffs
        (reloc_dir / 'resources/opengate.bin').write_bytes(code)
        units_manifest['opengate'] = dict(
            relocated=True,
            change='Q3_STASH_RAM: 0xa0ff50000 -> 0xa0ff52000',
            bytes=len(code),
            sha256=sha(code),
            symbols=syms,
            word_diffs=wdiffs,
        )

    # 2b. Compile all 17 relocated ASM units & bit-audit every word diff
    for name, rel_src, orig_base, orig_limit, delta in RELOC_ASM_UNITS:
        new_base = orig_base + delta
        new_limit = orig_limit + delta
        src_text = _rewrite_asm_source(name, (src_dir / rel_src).read_text(encoding='utf-8'))
        (reloc_dir / rel_src).write_text(src_text, encoding='utf-8')

        with tempfile.TemporaryDirectory() as td:
            sfile = pathlib.Path(td) / 'hooks.S'
            sfile.write_text(src_text, encoding='utf-8')
            obj = pathlib.Path(td) / 'patch.o'
            subprocess.run(['clang', '-target', 'aarch64-none-elf', '-x', 'assembler-with-cpp',
                            '-c', str(sfile), '-o', str(obj)], check=True)
            code, entries, _relocs = asm_link_elf(obj.read_bytes(), new_base)

        assert new_base + len(code) <= new_limit, f'{name} overflow: {new_base + len(code):#x} > {new_limit:#x}'
        orig_bin = orig_bins[name]
        assert len(code) == len(orig_bin), f'{name} size changed: {len(code)} != {len(orig_bin)}'
        orig_syms = cjson_up[name]['symbols']
        new_syms = {k: dict(va=hex(v), bytes=0) for k, v in entries.items()}
        assert set(new_syms) == set(orig_syms), f'{name} symbol keys changed'
        for k in orig_syms:
            assert int(new_syms[k]['va'], 16) - int(orig_syms[k]['va'], 16) == delta, (name, k)

        bad = []
        for i in range(0, len(code), 4):
            w0 = struct.unpack_from('<I', orig_bin, i)[0]
            w1 = struct.unpack_from('<I', code, i)[0]
            if w0 == w1:
                continue
            b0 = _decode_arm64_branch_target(orig_base + i, w0)
            b1 = _decode_arm64_branch_target(new_base + i, w1)
            if b0 and b1 and b0[0] == b1[0]:
                t0, t1 = b0[1], b1[1]
                if t0 == t1 or (t1 - t0) in ALL_VALID_DELTAS:
                    continue
                bad.append((hex(new_base + i), hex(t0), hex(t1)))
                continue
            m0 = _decode_arm64_movk_movz(w0)
            m1 = _decode_arm64_movk_movz(w1)
            if m0 and m1 and m0[0] == m1[0] and m0[1] == m1[1] and m0[3] == m1[3]:
                if name in ('heif-retouch', 'area-formula', 'area-quick', 'area-hlg-develop',
                            'area-overlay', 'area-marks', 'area-retouch'):
                    continue
            bad.append((hex(new_base + i), hex(w0), hex(w1)))
        assert not bad, f'{name} unexpected word diffs: {bad[:10]}'

        (reloc_dir / 'resources' / f'{name}.bin').write_bytes(code)
        units_manifest[name] = dict(
            relocated=True,
            orig_base=hex(orig_base),
            new_base=hex(new_base),
            new_limit=hex(new_limit),
            delta=hex(delta),
            bytes=len(code),
            sha256=sha(code),
            symbols=new_syms,
        )

    # 3. Apply surgical, asserted relocations to Python / JSON files in reloc_dir
    # 3a. OpenGate Q3_STASH (R14: +0x2000)
    patch_file(reloc_dir, 'patches/z8opengate/quality.py', [
        ('CODE_AT, DATA_AT, GUI_AT, TEXT_AT, TABLES_AT, STASH_AT = [x - BASE for x in (1083510784, 1083518976, 1083523072, 1083531264, 1083531264, 1083506688)]',
         'CODE_AT, DATA_AT, GUI_AT, TEXT_AT, TABLES_AT, STASH_AT = [x - BASE for x in (1083510784, 1083518976, 1083523072, 1083531264, 1083531264, 1083514880)]'),
    ])
    patch_file(reloc_dir, 'patches/z8opengate/patcher.py', [
        ('Q3_STASH, Q3_CODE, Q3_DATA, Q3_GUI, Q3_GUI_END, OG_TIERS = (1083506688, 1083510784, 1083518976, 1083523072, 1083531264, 1083535360)',
         'Q3_STASH, Q3_CODE, Q3_DATA, Q3_GUI, Q3_GUI_END, OG_TIERS = (1083514880, 1083510784, 1083518976, 1083523072, 1083531264, 1083535360)'),
    ])

    # 3b. SDR HEIF + photo_shared (R1: -0x21B000 -> 0x40955000..0x40957000; R2 retouch: -0x176000 -> 0x409FC000..0x409FE000)
    patch_file(reloc_dir, 'patches/z8patch/photo_shared.py', [
        ('DISPATCH = 0x40B71A00', 'DISPATCH = 0x40956A00'),
    ])
    patch_file(reloc_dir, 'patches/z8heif/drive_policy.py', [
        ('BASE = 0x40B70000\nAT = 0x40B71B00', 'BASE = 0x40955000\nAT = 0x40956B00'),
    ])
    patch_file(reloc_dir, 'patches/z8heif/patcher.py', [
        ('CODE_AT, CODE_LIMIT = 0x40B70000, 0x40B718D0', 'CODE_AT, CODE_LIMIT = 0x40955000, 0x409568D0'),
        ('RETOUCH_AT, RETOUCH_LIMIT = 0x40B72000, 0x40B74000', 'RETOUCH_AT, RETOUCH_LIMIT = 0x409FC000, 0x409FE000'),
        ('RETOUCH_TARGETS = dict(f2_nclx=0x40B70154, f2_tmpl=0x40B70120, f7_rec=0x40B70220, f5_colr=0x40B70758, f7_ipma=0x40B707D4,\n'
         '                       f7_ipma_sort=0x40B707F0, f8_thmb=0x40B709AC, f5_adobe_template=0x40B70B30, f2_template=0x40B70BA8,\n'
         '                       f2_sdr_plain=0x40B70000, f6_dev=0x40B70694)',
         'RETOUCH_TARGETS = dict(f2_nclx=0x40955154, f2_tmpl=0x40955120, f7_rec=0x40955220, f5_colr=0x40955758, f7_ipma=0x409557D4,\n'
         '                       f7_ipma_sort=0x409557F0, f8_thmb=0x409559AC, f5_adobe_template=0x40955B30, f2_template=0x40955BA8,\n'
         '                       f2_sdr_plain=0x40955000, f6_dev=0x40955694)'),
        ('RETOUCH_SNAPSHOT = 0x40B73F00', 'RETOUCH_SNAPSHOT = 0x409FDF00'),
        ("img.put(0x40B71D00,icc,'JPEG ICC header writer',expect_zero=True)",
         "img.put(0x40956D00,icc,'JPEG ICC header writer',expect_zero=True)"),
        ("require(end <= 0x40B718D0, 'HEIF menu outside its allocation')",
         "require(end <= 0x409568D0, 'HEIF menu outside its allocation')"),
        ("for name, start in [('heif-capture',0x40B718D0),('heif-srgb',0x40B71950)]:",
         "for name, start in [('heif-capture',0x409568D0),('heif-srgb',0x40956950)]:"),
        ("require(entries['f5_selected'] == 0x40B7044C and movie_entries['movie_info_format'] == 0x40B71A20\n"
         "            and movie_entries['movie_mark'] == 0x40B71A38, 'HEIF movie cross-unit branch targets differ')",
         "require(entries['f5_selected'] == 0x4095544C and movie_entries['movie_info_format'] == 0x40956A20\n"
         "            and movie_entries['movie_mark'] == 0x40956A38, 'HEIF movie cross-unit branch targets differ')"),
        ("img.put(0x40B71A20, movie_code, 'RAW-only interval and time-lapse movie format', expect_zero=True)",
         "img.put(0x40956A20, movie_code, 'RAW-only interval and time-lapse movie format', expect_zero=True)"),
        ("and entries['srgb_register'] == 0x40B71980,",
         "and entries['srgb_register'] == 0x40956980,"),
    ])

    # 3c. Photo-areas R3/R4/R5/R6/R7/R8/R9/R10/R11/R12/R13
    patch_file(reloc_dir, 'patches/z8area/alloc.json', [
        ('"0x40B7D000",\n      "0x40B7E000"', '"0x4096A000",\n      "0x4096B000"'),
        ('"0x40B90000",\n      "0x40BA0000"', '"0x40AF4000",\n      "0x40AF9000"'),
        ('"loader_end": "0x40BA0000"', '"loader_end": "0x40B50000"'),
    ])
    patch_file(reloc_dir, 'patches/z8area/geometry.py', [
        ('DATA_AT, DATA_END = 0x40B7C000, 0x40B7D000', 'DATA_AT, DATA_END = 0x40969000, 0x4096A000'),
    ])
    patch_file(reloc_dir, 'patches/z8area/live_view.py', [
        ('CAVE_A, CAVE_B = 0x40B7C400, 0x40B7C440', 'CAVE_A, CAVE_B = 0x40969400, 0x40969440'),
    ])
    patch_file(reloc_dir, 'patches/z8area/playback.py', [
        ('CAVE_BOX_A, CAVE_BOX_B = 0x40B7C480, 0x40B7C4C0', 'CAVE_BOX_A, CAVE_BOX_B = 0x40969480, 0x409694C0'),
        ('assert not any(eg[0x40B7C464 - hb1.BASE:0x40B7C480 - hb1.BASE]) and a + 4 * len(ca) <= c and c + 4 * len(cb) <= 0x40B7D000',
         'assert not any(eg[0x40969464 - hb1.BASE:0x40969480 - hb1.BASE]) and a + 4 * len(ca) <= c and c + 4 * len(cb) <= 0x4096A000'),
    ])
    patch_file(reloc_dir, 'patches/z8area/focus_icons.py', [
        ('CAVE_CORNER, CAVE_POINTS, CAVE_PNG, CAVE_END = 0x40B7C500, 0x40B7C580, 0x40B7C700, 0x40B7D000',
         'CAVE_CORNER, CAVE_POINTS, CAVE_PNG, CAVE_END = 0x40969500, 0x40969580, 0x40969700, 0x4096A000'),
    ])
    patch_file(reloc_dir, 'patches/z8area/focus_bounds.py', [
        ('CAVE_MAX = 0x40B7C800', 'CAVE_MAX = 0x40969800'),
        ('CAVE_CORNER2 = 0x40B7C840', 'CAVE_CORNER2 = 0x40969840'),
        ('CAVE_GEOM = 0x40B7C920', 'CAVE_GEOM = 0x40969920'),
    ])
    patch_file(reloc_dir, 'patches/z8area/playback_wide.py', [
        ('BOX_A_SITE, BOX_B_SITE, CAVE_BOX_A, CAVE_BOX_B = 0x40790DF4, 0x40790E3C, 0x40B7C480, 0x40B7C4C0',
         'BOX_A_SITE, BOX_B_SITE, CAVE_BOX_A, CAVE_BOX_B = 0x40790DF4, 0x40790E3C, 0x40969480, 0x409694C0'),
        ('def apply(img, eg, at=0x40B7E000, limit=0x40B80000):',
         'def apply(img, eg, at=0x4096B000, limit=0x4096D000):'),
    ])
    patch_file(reloc_dir, 'patches/z8area/menu.py', [
        ('def apply(img, eg, at=0x40B80000, limit=0x40B84000, icons=None):',
         'def apply(img, eg, at=0x4096D000, limit=0x4096E000, icons=None):'),
    ])
    patch_file(reloc_dir, 'patches/z8area/icons_wide.py', [
        ('def apply(img, eg, at=0x40B84000, limit=0x40B90000, playback_index=None, icons_json=None):',
         'def apply(img, eg, at=0x40B45000, limit=0x40B48000, playback_index=None, icons_json=None):'),
        ('    hook_idx(0x40B84000, 0x40B84140, 0x40B86000); hook_val(0x40B84080, 0x40B84140, 0x40B86000)',
         '    hook_idx(0x40B45000, 0x40B45140, 0x40B47000); hook_val(0x40B45080, 0x40B45140, 0x40B47000)'),
        ('    [switch(s, r, 0x40B84120) for s, r in SWITCHES.items()]',
         '    [switch(s, r, 0x40B45120) for s, r in SWITCHES.items()]'),
    ])
    patch_file(reloc_dir, 'patches/z8area/thumbnail.py', [
        ('THUMB = 0x40B91200\nCAPACITY = 0x40B9017C', 'THUMB = 0x40AF5200\nCAPACITY = 0x40AF417C'),
    ])
    patch_file(reloc_dir, 'patches/z8area/quick_picker.py', [
        ('AT = 0x40B91800\nROWS, EVENTS, TOGGLE = 0x40B91400, 0x40B91540, 0x40B91580',
         'AT = 0x40AF5800\nROWS, EVENTS, TOGGLE = 0x40AF5400, 0x40AF5540, 0x40AF5580'),
        ('variants, trampolines = 0x40B95000,0x40B92000',
         'variants, trampolines = 0x40AF7000,0x40AF6000'),
        ('assert trampolines+len(glue)<=0x40B92800',
         'assert trampolines+len(glue)<=0x40AF6800'),
    ])
    patch_file(reloc_dir, 'patches/z8area/grid.py', [
        ('START = 0x40B92800\nLIMIT = 0x40B95000', 'START = 0x40AF6800\nLIMIT = 0x40AF7000'),
    ])
    patch_file(reloc_dir, 'patches/z8area/raw_fx.py', [
        ('UNIT_AT, UNIT_LIMIT = 0x40B98000, 0x40B9A000', 'UNIT_AT, UNIT_LIMIT = 0x40971000, 0x40973000'),
        ('MENU_AT, MENU_LIMIT = 0x40B9A000, 0x40B9A400', 'MENU_AT, MENU_LIMIT = 0x40973000, 0x40973400'),
    ])
    patch_file(reloc_dir, 'patches/z8area/shoot_marks.py', [
        ('UNIT_AT, UNIT_LIMIT = 0x40B9C000, 0x40B9D000', 'UNIT_AT, UNIT_LIMIT = 0x409D9000, 0x409DA000'),
        ('ROWS, ROW_BYTES = 0x40B80000, 44', 'ROWS, ROW_BYTES = 0x4096D000, 44'),
        ('I_RECORDS, I_DIRS = 0x40B92838, (0x43A18350, 0x43A18890)', 'I_RECORDS, I_DIRS = 0x40AF6838, (0x43A18350, 0x43A18890)'),
        ('VARIANTS, QUICK_TRAMPOLINES = 0x40B95000, (0x40B92000, 0x40B92800)', 'VARIANTS, QUICK_TRAMPOLINES = 0x40AF7000, (0x40AF6000, 0x40AF6800)'),
    ])
    patch_file(reloc_dir, 'patches/z8area/retouch_fixes.py', [
        ('UNIT_AT, UNIT_LIMIT = 0x40B9D000, 0x40BA0000', 'UNIT_AT, UNIT_LIMIT = 0x40B0B000, 0x40B0E000'),
        ("img.put(0x40B9F000, bytes(24), 'Trim active request, command and member', expect_zero=True)",
         "img.put(0x40B0D000, bytes(24), 'Trim active request, command and member', expect_zero=True)"),
        ("require(entries['af_parse_start'] == 0x40B9ED00 and entries['af_promote'] == 0x40B9ED20,",
         "require(entries['af_parse_start'] == 0x40B0CD00 and entries['af_promote'] == 0x40B0CD20,"),
        ("require(hashlib.sha256(code[:0x400]).hexdigest() == 'beea5020f1b63f2c47b6ba05a6627d082c271f745839dd4b6824a2179e515856',\n"
         "            'Review the overlay dependency on uncropped_nef_slot')",
         "require(entries['uncropped_nef_slot'] == 0x40B0B088,\n"
         "            'Review the overlay dependency on uncropped_nef_slot')"),
        ("img.put(0x40B9B000, extra, 'NEF pair verification, development and common preview field', expect_zero=True)",
         "img.put(0x40A11000, extra, 'NEF pair verification, development and common preview field', expect_zero=True)"),
        ("img.put(0x40B9BF80, bytes(24), 'Overlay first preview dimensions and key', expect_zero=True)",
         "img.put(0x40A11F80, bytes(24), 'Overlay first preview dimensions and key', expect_zero=True)"),
        ("img.put(0x40B9A400, hlg, 'HLG uncropped NEF full development and completion check', expect_zero=True)",
         "img.put(0x40AF9400, hlg, 'HLG uncropped NEF full development and completion check', expect_zero=True)"),
        ("img.put(0x40B9AF80, bytes(24), 'HLG in-flight job and completion latch', expect_zero=True)",
         "img.put(0x40AF9F80, bytes(24), 'HLG in-flight job and completion latch', expect_zero=True)"),
        ("require(entries['trim_map'] == 0x40B9EA00 and entries['uncropped_nef_slot'] == 0x40B9D088,",
         "require(entries['trim_map'] == 0x40B0CA00 and entries['uncropped_nef_slot'] == 0x40B0B088,"),
        ("img.put(0x40B9F020, small, 'C120 NEF processing dimensions, visible window and S output', expect_zero=True)",
         "img.put(0x40B0D020, small, 'C120 NEF processing dimensions, visible window and S output', expect_zero=True)"),
    ])
    patch_file(reloc_dir, 'patches/z8area/trim_sizes.py', [
        ('NEW_SIZES = 0x40B9F800\nNEW_LIMITS = 0x40B9F900', 'NEW_SIZES = 0x40B0D800\nNEW_LIMITS = 0x40B0D900'),
        ('NEW_LIMITS + len(limit_rows) <= 0x40BA0000', 'NEW_LIMITS + len(limit_rows) <= 0x40B0E000'),
    ])
    patch_file(reloc_dir, 'patches/z8area/patcher.py', [
        ("img.put(0x40B88000, bytes(rows), 'Playback and focus zoom AF grids for 4:3, 2.39 and XPan', expect_zero=True)",
         "img.put(0x40B11000, bytes(rows), 'Playback and focus zoom AF grids for 4:3, 2.39 and XPan', expect_zero=True)"),
        ("wide.apply(img,stock,blocks,layout,dict(cave_a=0x40B7C400,cave_b=0x40B7C440,",
         "wide.apply(img,stock,blocks,layout,dict(cave_a=0x40969400,cave_b=0x40969440,"),
        ("icons = icons_wide.apply(img,stock,limit=0x40B88000)",
         "icons = icons_wide.apply(img,stock,limit=0x40B48000)"),
        ("for site, name, old in ((0x40B84038,'tier_star_res_idx',0xD299AB09),\n                                (0x40B840AC,'tier_star_res_val',0xD299AB08)):",
         "for site, name, old in ((0x40B45038,'tier_star_res_idx',0xD299AB09),\n                                (0x40B450AC,'tier_star_res_val',0xD299AB08)):"),
        ("resize = resize_text.apply(img, stock, decode_rows, playback['next_free'], 0x40B80000)",
         "resize = resize_text.apply(img, stock, decode_rows, playback['next_free'], 0x4096D000)"),
        ("img.put(0x40B82000,code,'localized image sizes and native playback size rules',expect_zero=True)",
         "img.put(0x4096E000,code,'localized image sizes and native playback size rules',expect_zero=True)"),
        ("(0xA029CB68C, 'I', 2, 0), (0x40B90854, 'I', 0x01560480, 0x01520488),\n"
         "        (0x40B90864, 'I', 0x002C0000, 0x002C0002), (0x40B9096A, 'H', 257, 256),\n"
         "        (0x40B90972, 'H', 286, 288), (0x40B90A14, 'I', 0x01560002, 0x01520002),\n"
         "        (0x40B90A44, 'I', 0x04800AC0, 0x04880AC0), (0x40B90A32, 'H', 286, 288),\n"
         "        (0xA02A96288, 'Q', 0x40B90A10, 0x40B91040)):",
         "(0xA029CB68C, 'I', 2, 0), (0x40AF4854, 'I', 0x01560480, 0x01520488),\n"
         "        (0x40AF4864, 'I', 0x002C0000, 0x002C0002), (0x40AF496A, 'H', 257, 256),\n"
         "        (0x40AF4972, 'H', 286, 288), (0x40AF4A14, 'I', 0x01560002, 0x01520002),\n"
         "        (0x40AF4A44, 'I', 0x04800AC0, 0x04880AC0), (0x40AF4A32, 'H', 286, 288),\n"
         "        (0xA02A96288, 'Q', 0x40AF4A10, 0x40AF5040)):"),
        ("block = bytearray(img.new[0x40B90D90-BASE:0x40B90DC8-BASE])",
         "block = bytearray(img.new[0x40AF4D90-BASE:0x40AF4DC8-BASE])"),
        ("img.put(0x40B91040,block,'C-low descriptor for every quality',expect_zero=True)",
         "img.put(0x40AF5040,block,'C-low descriptor for every quality',expect_zero=True)"),
        ("img.put(0x40B7D800,code,'C-low formula and photo AF coordinate transforms for 2.39, 4:3 and XPan',expect_zero=True)",
         "img.put(0x4096A800,code,'C-low formula and photo AF coordinate transforms for 2.39, 4:3 and XPan',expect_zero=True)"),
        ("img.put(0x410B7C64,branch(0x410B7C64,0x40B7D800),'C-low formula dispatch',expect=struct.pack('<I',0x540000AB))",
         "img.put(0x410B7C64,branch(0x410B7C64,0x4096A800),'C-low formula dispatch',expect=struct.pack('<I',0x540000AB))"),
        ("geometry=[1368,576], loader_floor=hex(0x40BA0000), uncropped_raw=raw,",
         "geometry=[1368,576], loader_floor=hex(0x40B50000), uncropped_raw=raw,"),
    ])

    # 3d. Shared strings (tighten TABLES_PHOTO 0x40A88000 -> 0x40A80000), loader floor, omit About NFP
    patch_file(reloc_dir, 'patches/z8patch/shared.py', [
        ('TABLES_PHOTO, TABLES_PHOTO_END = 0x40A88000, 0x40B00000',
         'TABLES_PHOTO, TABLES_PHOTO_END = 0x40A80000, 0x40AF4000'),
        ("if 'still-photo-tools' in features:floor=max(floor,0x40BA0000)",
         "if 'still-photo-tools' in features:floor=max(floor,0x40B50000)"),
    ])
    patch_file(reloc_dir, 'features.py', [
        ("    from patches.z8patch import about_page\n"
         "    detail['about']=about_page.emit(img,strings,chosen,unit)\n"
         "    detail['strings']=strings.emit(img)\n"
         "    if callbacks:\n"
         "        code,entries=unit('shared')\n"
         "        detail['menu']=menu.emit(img,modules,code,entries,callbacks)\n"
         "    else:detail['menu']=None\n"
         "    detail['loader']=loader(img,modules + (['still-photo-tools'] if photo else []))\n"
         "    require(detail['loader']['end']=='0x40ba3000', 'Copy boundary would reach About NFP state')",
         "    detail['about']=dict(omitted=True, reason='Stage 1 Setup Menu Row 0 owns 0x4C0F5B0')\n"
         "    detail['strings']=strings.emit(img)\n"
         "    if callbacks:\n"
         "        code,entries=unit('shared')\n"
         "        detail['menu']=menu.emit(img,modules,code,entries,callbacks)\n"
         "    else:detail['menu']=None\n"
         "    detail['loader']=loader(img,modules + (['still-photo-tools'] if photo else []))\n"
         "    require(detail['loader']['end']=='0x40b50000', 'Relocated copy boundary must stay <= 0x40B50000')"),
    ])
    patch_file(reloc_dir, 'patches/z8patch/contract.py', [
        ('STRING_TABLES_PHOTO = 0x40A88000', 'STRING_TABLES_PHOTO = 0x40A80000'),
        ("    verify_about(old, new, selected)\n    entries=3279",
         "    # About NFP omitted for Stage 1 Setup Menu Row 0 compatibility\n    entries=3264"),
        ("        title = {8:'关于NFP', 9:'關於NFP'}.get(language, 'About NFP')\n"
         "        words = {8: ('视频','Log','照片','RAW ','预拍'), 9: ('短片','Log','相片','RAW ','預拍')}\n"
         "        if language in words:\n"
         "            texts = [title, ''] + [word if on else '' for word,on in zip(words[language],selected)]\n"
         "        else:\n"
         "            groups = '  '.join(word for word,on in zip(('Video','Log','Photo','RAW Pre'),selected[:4]) if on)\n"
         "            texts = [title, groups, '', '', '', '', '']\n"
         "        for ident, expected in enumerate(texts, 3263):\n"
         "            a,b=blob+offsets[ident],blob+offsets[ident+1]\n"
         "            need(0x40a50000 <= a <= b <= tables and new[a-base:b-base].decode('utf-16le') == expected,\n"
         "                 'localized About title and selection')\n"
         "        need(blob+offsets[3271]==0x40ba2000 and blob+offsets[3276]==0x40ba20be\n"
         "             and blob+offsets[3277]==0x40ba20da and blob+offsets[3278]==0x40ba212c, 'About shared text bounds')\n"
         "        need(new[blob+offsets[3277]-base:blob+offsets[3278]-base].decode('utf-16le') ==\n"
         "             'github.com/XinmiaoZhao/NikonFirmwarePatch', 'About repository address')\n"
         "        for ident, expected in enumerate(('NikonFirmwarePatch','Z8 C 3.11   NFP 0.5.2',\n"
         "                                          '(C) 2026 Xinmiao Zhao','and contributors','Patch: GPL-3.0-only'), 3271):\n"
         "            a,b=blob+offsets[ident],blob+offsets[ident+1]\n"
         "            need(new[a-base:b-base].decode('utf-16le')==expected, 'About project text')",
         "        pass  # About NFP omitted"),
        ("    need(end==0x40BA3000 and not any(new[0xa44000:0xa44060]), 'About resources and private RAM')",
         "    need(end==0x40B50000, 'Relocated loader copy boundary == 0x40B50000')"),
        ("need(end>=0x40BA0000,'crop data and zero-state loader floor')",
         "need(end>=0x40B50000,'crop data and zero-state loader floor')"),
        ("need(read(new,'<Q',0x4DA1288)[0]==0x40B91040,'fixed C-low geometry pointer')",
         "need(read(new,'<Q',0x4DA1288)[0]==0x40AF5040,'fixed C-low geometry pointer')"),
        ("need(read(new,'<H',0x40B91040-base+10)[0]==576,'fixed crop height')",
         "need(read(new,'<H',0x40AF5040-base+10)[0]==576,'fixed crop height')"),
        ("groups = read(new,'<II',0x40B80000-base+44*2)",
         "groups = read(new,'<II',0x4096D000-base+44*2)"),
        ("need(groups[0]==3238 and read(new,'<I',0x40B80000-base+44*5)[0]==3239,'crop label references')",
         "need(groups[0]==3238 and read(new,'<I',0x4096D000-base+44*5)[0]==3239,'crop label references')"),
        ("need(read(new,'<I',0x40B80000-base+44*row+20)[0]==icon,'still menu icon')",
         "need(read(new,'<I',0x4096D000-base+44*row+20)[0]==icon,'still menu icon')"),
        ("need(read(new,'<H',0x40B84000-base+0x140)[0]==0x100,'still icon descriptors')",
         "need(read(new,'<H',0x40B45000-base+0x140)[0]==0x100,'still icon descriptors')"),
    ])

    # 3e. Update compiled.py table for all 18 relocated/modified units
    comp_subs = [('-DQ3_STASH_RAM=0xa0ff50000', '-DQ3_STASH_RAM=0xa0ff52000')]
    for name, rel_src, orig_base, orig_limit, delta in RELOC_ASM_UNITS:
        unit_dir = str(pathlib.PurePosixPath(rel_src).parent)
        comp_subs.append((
            f"('{name}','{unit_dir}',0x{orig_base:08X},0x{orig_limit:08X}),",
            f"('{name}','{unit_dir}',0x{orig_base + delta:08X},0x{orig_limit + delta:08X}),",
        ))
    patch_file(reloc_dir, 'patches/z8patch/compiled.py', comp_subs)

    import_fresh(reloc_dir)
    from patches.z8patch import compiled as reloc_compiled
    cjson_path = reloc_dir / 'resources/compiled.json'
    cjson = json.loads(cjson_path.read_text(encoding='utf-8'))
    for uname, uinfo in units_manifest.items():
        cjson['units'][uname]['bytes'] = uinfo['bytes']
        cjson['units'][uname]['sha256'] = uinfo['sha256']
        cjson['units'][uname]['symbols'] = uinfo['symbols']
        cjson['units'][uname]['source_sha256'] = reloc_compiled.source_files(uname)
    cjson_path.write_text(json.dumps(cjson, indent=2) + '\n', encoding='utf-8')

    return dict(compiler=compiler_ver, units=units_manifest)


def audit_relocated_image(stock: bytes, orig_nfp: bytes, reloc_nfp: bytes, edits: list[dict]) -> dict:
    """Exhaustive 4-way audit: 29-bank forbidden check, 32/64-bit pointer & RW-alias scan,
    exact pure-Python ARM64 instruction/branch scan, and non-cave diff comparison vs upstream v0.5.2."""
    # 1. Forbidden regions check
    for fname, flo, fhi in FORBIDDEN_BANKS:
        hits = [e for e in edits if e['offset'] < fhi - BASE and flo - BASE < e['end']]
        nz = sum(1 for b in reloc_nfp[flo - BASE:fhi - BASE] if b)
        assert len(hits) == 0 and nz == 0, (fname, hits[:3], nz)

    # 2. Residual 32/64-bit pointer & RW-alias scan for old 0x40B70000..0x40BA5000 + 6 old RW aliases
    old_ptr_hits = []
    for e in edits:
        data = e['new']
        va = BASE + e['offset']
        for off in range(0, len(data) - 7, 4):
            q = struct.unpack_from('<Q', data, off)[0]
            if (0x40B70000 <= q < 0x40BA5000) or q in OLD_RW_ALIASES:
                old_ptr_hits.append((hex(va + off), hex(q), e['purpose'][:60]))
        for off in range(0, len(data) - 3, 4):
            w = struct.unpack_from('<I', data, off)[0]
            if (0x40B70000 <= w < 0x40BA5000) or w in OLD_RW_LOW32:
                old_ptr_hits.append((hex(va + off), hex(w), e['purpose'][:60]))
    assert not old_ptr_hits, f'Residual old pointer/RW-alias hits: {old_ptr_hits[:10]}'

    # 3. Pure-Python exact ARM64 instruction/branch/MOVK scan across all code edits (zero Capstone required)
    # Exclude pure non-code binary payloads (strings, L1 colour tables, icon PNGs, AF-area bitmap tables)
    # where random 32-bit data words can match CBZ/CBNZ opcode patterns; step 2 already scanned all of them
    # for any 32/64-bit pointer or RW-alias literal.
    data_only_ranges = (
        (0x40A50000, 0x40AF4000),  # UTF-16LE strings + 36 language offset tables
        (0x40B08000, 0x40B0B000),  # log: L1 colour tables
        (0x40B11000, 0x40B18200),  # photo-areas: AF-area tables
        (0x40B45000, 0x40B49000),  # photo-areas A12 + log L2 icon PNGs
    )
    bad_insns = []
    forbidden_movk_hi16 = {0x40B7, 0x40B8, 0x40B9, 0x40BA, 0xFF50, 0x1017, 0x1019, 0x101A}
    for e in edits:
        va = BASE + e['offset']
        if va >= 0x42000000 or any(lo <= va < hi for lo, hi in data_only_ranges):
            continue
        purpose_l = e['purpose'].lower()
        if any(k in purpose_l for k in ('icon png', 'colour table', 'color table')):
            continue
        data = e['new']
        if len(data) % 4 != 0:
            continue
        for off in range(0, len(data), 4):
            pc = va + off
            w = struct.unpack_from('<I', data, off)[0]
            br = _decode_arm64_branch_target(pc, w)
            if br is not None and 0x40B70000 <= br[1] < 0x40BA5000:
                bad_insns.append((hex(pc), br[0], hex(br[1]), e['purpose'][:60]))
            mk = _decode_arm64_movk_movz(w)
            if mk is not None and mk[0] == 'movk' and mk[3] == 16 and mk[2] in forbidden_movk_hi16:
                # Exclude unrelated stock/literal constants outside MOVK-address idioms? None exist in NFP code!
                bad_insns.append((hex(pc), f'movk x{mk[1]},#{mk[2]:#x},lsl #16', '', e['purpose'][:60]))
    assert not bad_insns, f'Residual ARM64 instruction hits: {bad_insns[:10]}'

    # 4. Non-cave word-by-word comparison against un-relocated upstream v0.5.2 (excluding omitted About NFP sites)
    about_non_cave_vas = {
        0x403AF654, 0x403DB694,  # about_dispatch, about_lookup
    }
    about_non_cave_ranges = (
        (0x42AD6490, 0x42AD65B0),              # About NFP Latin metrics for Chinese (omitted)
        (0x42AD6C70, 0x42AD6D90),              # About NFP address size in all languages (omitted)
        (0x4320B08C, 0x4320B09C),              # About NFP Latin feature/body/address font (omitted)
        (0x4BD5040 + BASE, 0x4BD5090 + BASE),  # Setup Menu descriptor: About NFP row (omitted)
    )
    unexplained = []
    diff_outside = 0
    for off in range(0, len(stock) - 3, 4):
        va = BASE + off
        if 0x408BF8F0 <= va < 0x40C00000:
            continue
        b_orig = orig_nfp[off:off + 4]
        b_rel = reloc_nfp[off:off + 4]
        if b_orig == b_rel:
            continue
        diff_outside += 1
        # Known About NFP omission diffs (reloc stays stock!)
        if b_rel == stock[off:off + 4] and (
            va in about_non_cave_vas or any(lo <= va < hi for lo, hi in about_non_cave_ranges)
        ):
            continue
        # 36 language directory pointers (0x311C5A0..+288: TABLES_PHOTO moved -0x8000 & 3279->3264 entries)
        if 0x311C5A0 <= off < 0x311C5A0 + 36 * 8:
            continue
        wo = struct.unpack('<I', b_orig)[0]
        wr = struct.unpack('<I', b_rel)[0]
        if va in (0x41184D8C, 0x41184D90):
            continue
        b0 = _decode_arm64_branch_target(va, wo)
        b1 = _decode_arm64_branch_target(va, wr)
        if b0 and b1 and b0[0] == b1[0] and (b1[1] - b0[1]) in ALL_VALID_DELTAS:
            continue
        if (wr - wo) in ALL_VALID_DELTAS and (0x40B70000 <= wo < 0x40BA0000):
            continue
        m0 = _decode_arm64_movk_movz(wo)
        m1 = _decode_arm64_movk_movz(wr)
        if m0 and m1 and m0[0] == m1[0] and m0[1] == m1[1] and m0[3] == m1[3]:
            if m0[3] == 16 and m0[2] in (0x40B7, 0x40B8, 0x40B9) and m1[2] in (0x4095, 0x4096, 0x4097, 0x409D, 0x409F, 0x40A1, 0x40AF, 0x40B0, 0x40B1, 0x40B4):
                continue
            if m0[3] == 0:
                delta16 = (m1[2] - m0[2]) & 0xFFFF
                if delta16 in {d & 0xFFFF for d in ALL_VALID_DELTAS}:
                    continue
        unexplained.append((hex(va), b_orig.hex(), b_rel.hex()))
    assert not unexplained, f'Unexplained non-cave diffs vs upstream v0.5.2: {unexplained[:20]}'

    cave_ends = [BASE + e['end'] for e in edits if 0x408BF8F0 <= BASE + e['offset'] < 0x40C00000]
    max_cave_va = max(cave_ends)
    assert max_cave_va <= 0x40B49000 and max_cave_va < 0x40B50000, f'Relocated cave exceeds 0x40B49000: {max_cave_va:#x}'
    return dict(
        forbidden_banks_clean=True,
        residual_old_pointers=0,
        residual_bad_insns=0,
        non_cave_reloc_word_diffs=diff_outside,
        unexplained_non_cave_diffs=0,
        max_cave_va=hex(max_cave_va),
    )


def _load_stock_main(stock_path: pathlib.Path) -> bytes:
    raw = stock_path.read_bytes()
    if len(raw) == PACKAGE_BYTES:
        pkg = Z8Package(raw)
        main_data = pkg.main
    elif len(raw) == MAIN_BYTES:
        main_data = raw
    else:
        raise ValueError(f'Expected Z_8_0311.bin ({PACKAGE_BYTES} B) or stock.main ({MAIN_BYTES} B), got {len(raw)} B')
    if sha(main_data) != EXPECTED_STOCK_SHA:
        raise ValueError(f'Stock MAIN SHA-256 mismatch: {sha(main_data)} != {EXPECTED_STOCK_SHA}')
    return main_data


def build_relocated_bundle(upstream_repo: pathlib.Path, stock_path: pathlib.Path, out_dir: pathlib.Path) -> pathlib.Path:
    global UPSTREAM, STOCK_MAIN_PATH, OUT_DIR
    UPSTREAM = upstream_repo.resolve()
    STOCK_MAIN_PATH = stock_path.resolve()
    OUT_DIR = out_dir.resolve()
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    _run_relocate()
    return OUT_DIR


def main() -> None:
    ap = argparse.ArgumentParser(
        description='Non-fork external NFP v0.5.2 relocator for z8-extended (reads unmodified upstream XinmiaoZhao/NikonFirmwarePatch)'
    )
    ap.add_argument('--upstream-nfp', type=pathlib.Path,
                    help='Path to a local clone of https://github.com/XinmiaoZhao/NikonFirmwarePatch')
    ap.add_argument('--fetch-upstream', action='store_true',
                    help='Clone upstream XinmiaoZhao/NikonFirmwarePatch (read-only) into a temporary directory')
    ap.add_argument('--stock', required=True, type=pathlib.Path,
                    help='Path to official Nikon Z8 C3.11 Z_8_0311.bin or extracted 81,807,709 B stock.main')
    ap.add_argument('--output', required=True, type=pathlib.Path,
                    help='Output directory for relocated manifest.json and v050_bundle.bin')
    args = ap.parse_args()
    if not args.upstream_nfp and not args.fetch_upstream:
        ap.error('Pass --upstream-nfp /path/to/NikonFirmwarePatch (or --fetch-upstream to clone read-only)')
    if args.fetch_upstream:
        with tempfile.TemporaryDirectory(prefix='nfp-upstream-') as clone_td:
            clone_dir = pathlib.Path(clone_td) / 'NikonFirmwarePatch'
            subprocess.run(['git', 'clone', '--quiet', UPSTREAM_URL, str(clone_dir)], check=True)
            build_relocated_bundle(clone_dir, args.stock, args.output)
    else:
        build_relocated_bundle(args.upstream_nfp, args.stock, args.output)


def _run_relocate() -> None:
    assert UPSTREAM is not None and STOCK_MAIN_PATH is not None and OUT_DIR is not None
    # 1. Verify upstream provenance & stock C 3.11 MAIN (strictly read-only).
    # Supports both an unmodified git clone of NikonFirmwarePatch (full v0.4.0 revert + v0.5.2)
    # and a non-git release snapshot/tarball of v0.5.2 (clean stock -> v0.5.2).
    is_git_repo = (UPSTREAM / '.git').exists()
    if is_git_repo:
        v052_commit = subprocess.check_output(['git', '-C', str(UPSTREAM), 'rev-parse', f'{TARGET_TAG}^{{commit}}'], text=True).strip()
        v040_commit = subprocess.check_output(['git', '-C', str(UPSTREAM), 'rev-parse', 'v0.4.0^{commit}'], text=True).strip()
        v040_comb = json.loads(subprocess.check_output(['git', '-C', str(UPSTREAM), 'show', 'v0.4.0:resources/combinations.json'], text=True))
    else:
        v052_commit = 'non-git-snapshot'
        v040_commit = ''
        v040_comb = None

    stock = _load_stock_main(STOCK_MAIN_PATH)
    eg = stock + struct.pack('>H', binascii.crc_hqx(stock, 0))

    with tempfile.TemporaryDirectory(prefix='nfp052_build_') as td_str:
        td = pathlib.Path(td_str)

        # 2. Export, compile, relocate, and compose v0.5.2 (un-relocated + relocated)
        v052_src = td / 'v052_up'
        v052_rel = td / 'v052_reloc'
        if is_git_repo:
            export_git_tag(UPSTREAM, TARGET_TAG, v052_src)
        else:
            shutil.copytree(UPSTREAM, v052_src, ignore=shutil.ignore_patterns('__pycache__', '*.pyc', '.git'))
        units_man = compile_and_relocate_tree(v052_src, v052_rel, TARGET_TAG)

        # 2a. Compose un-relocated v0.5.2 & cross-check against upstream combinations.json
        import_fresh(v052_src)
        from features import FEATURES as UP_FEATURES, compose as up_compose
        from patches.z8patch.contract import verify_contract as up_verify_contract
        img_up, _det_up, _rows_up = up_compose(eg, UP_FEATURES, code_source='prebuilt', check_recipe=False)
        orig_v052 = bytes(img_up.new[:len(stock)])
        up_contract = up_verify_contract(eg, bytes(img_up.new), UP_FEATURES)
        assert up_contract['status'] == 'PASS', up_contract

        v052_comb = json.loads((v052_src / 'resources/combinations.json').read_text(encoding='utf-8'))
        fk52 = '+'.join(UP_FEATURES)
        exp52 = [v052_comb['patches'][i] for i in v052_comb['profiles'][fk52]['patches']]
        assert len(img_up.edits) == len(exp52) == 1592, (len(img_up.edits), len(exp52))
        for e, p in zip(sorted(img_up.edits, key=lambda x: x['offset']), sorted(exp52, key=lambda x: int(x['offset'], 16))):
            assert e['offset'] == int(p['offset'], 16) and (e['end'] - e['offset']) == p['bytes']
            assert sha(e['old']) == p['old_sha256'] and sha(e['new']) == p['new_sha256']
        print(f'[{TARGET_TAG}] Un-relocated compose verified 100% bit-exact ({len(exp52)}/1592 patches, contract PASS).')

        # 2b. Compose relocated v0.5.2 & verify upstream contract (relocated)
        import_fresh(v052_rel)
        from features import FEATURES, compose as rel_compose
        from patches.z8patch.contract import verify_contract as rel_verify_contract
        img_rel52, detail_rel52, _rows_rel52 = rel_compose(eg, FEATURES, code_source='prebuilt', check_recipe=False)
        reloc_v052 = bytes(img_rel52.new[:len(stock)])
        rel52_contract = rel_verify_contract(eg, bytes(img_rel52.new), FEATURES)
        assert rel52_contract['status'] == 'PASS', rel52_contract
        audit52 = audit_relocated_image(stock, orig_v052, reloc_v052, img_rel52.edits)
        print(f'[{TARGET_TAG}] Relocated compose + 4-way audit PASS: {json.dumps(audit52)}')
        print(f'[{TARGET_TAG}] Relocated upstream contract.py PASS: {json.dumps(rel52_contract)}')

        # 3. Extract all 451 non-special v0.4.0 revert windows (when upstream is a git clone with v0.4.0 history)
        blob = bytearray()
        def add_blob(data: bytes) -> int:
            off = len(blob)
            blob.extend(data)
            return off

        revert_v040 = []
        v040_playback_fit_hex = '08740914'  # b 0x409708f0 from 0x407138d0
        full_key_v040 = ''
        if v040_comb is not None:
            full_key_v040 = [k for k in v040_comb['profiles'] if len(k.split('+')) == 4][0]
            v040_patches = [v040_comb['patches'][i] for i in v040_comb['profiles'][full_key_v040]['patches']]
            assert len(v040_patches) == 453, len(v040_patches)
            for p in sorted(v040_patches, key=lambda x: int(x['offset'], 16)):
                off = int(p['offset'], 16)
                sz = p['bytes']
                va = BASE + off
                st_bytes = stock[off:off + sz]
                assert sha(st_bytes) == p['old_sha256'], f'v040 stock mismatch at {va:#x}'
                if off in SPECIAL_OFFS_V040:
                    if va == 0x407138D0:
                        assert sha(bytes.fromhex(v040_playback_fit_hex)) == p['new_sha256']
                    continue
                is_zero = not any(st_bytes)
                rec = dict(
                    offset=off,
                    va=hex(va),
                    size=sz,
                    v040_sha256=p['new_sha256'],
                    stock_zero=is_zero,
                    purpose=p['purpose'],
                )
                if not is_zero:
                    rec['stock_sha256'] = p['old_sha256']
                    if sz <= 32:
                        rec['stock_hex'] = st_bytes.hex()
                    else:
                        rec['stock_blob_off'] = add_blob(st_bytes)
                revert_v040.append(rec)
            assert len(revert_v040) == 451, len(revert_v040)

        # 4. Extract all non-special relocated v0.5.2 apply windows (key kept as `apply_v050` for Stage 0 compat)
        sorted_edits = sorted(img_rel52.edits, key=lambda e: e['offset'])
        for a, b in zip(sorted_edits, sorted_edits[1:]):
            assert a['end'] <= b['offset'], f'Overlapping edits: {a} vs {b}'

        apply_windows = []
        special_apply: dict[int, dict] = {}
        for e in sorted_edits:
            off = e['offset']
            sz = e['end'] - e['offset']
            va = BASE + off
            st_bytes = stock[off:off + sz]
            nw_bytes = reloc_v052[off:off + sz]
            assert st_bytes == e['old'] and nw_bytes == e['new']
            if off in SPECIAL_OFFS_V052:
                special_apply[va] = dict(
                    offset=off,
                    va=hex(va),
                    size=sz,
                    stock_hex=st_bytes.hex(),
                    new_hex=nw_bytes.hex(),
                    purpose=e['purpose'],
                )
                continue
            is_zero = not any(st_bytes)
            rec = dict(
                offset=off,
                va=hex(va),
                size=sz,
                expect_zero=is_zero,
                new_sha256=sha(nw_bytes),
                blob_off=add_blob(nw_bytes),
                purpose=e['purpose'],
            )
            if not is_zero:
                rec['expect_sha256'] = sha(st_bytes)
                if sz <= 32:
                    rec['expect_hex'] = st_bytes.hex()
            apply_windows.append(rec)

        assert set(special_apply.keys()) == {0x407138D0, 0x40CF4620, 0x41184D8C}

        aspect_fix_hex = 'bc31ea17'  # b 0x4019ffc0 (Stage 0 aspect_fix -> tail-branch 0x409708f0)
        sp_fit = special_apply[0x407138D0]
        fit_word = struct.unpack('<I', bytes.fromhex(sp_fit['new_hex']))[0]
        fit_br = _decode_arm64_branch_target(0x407138D0, fit_word)
        assert fit_br == ('b', 0x40968400), fit_br

        sp_pool6 = special_apply[0x40CF4620]
        assert sp_pool6['size'] == 20
        pool6_middle = sp_pool6['stock_hex'][8:32]
        assert sp_pool6['new_hex'][8:32] == pool6_middle
        pool6_stage0_hex = struct.pack('<I', 0x5284000D).hex() + pool6_middle + struct.pack('<I', 0x72A0038D).hex()

        # Verify chained hook targets exported by relocated area-marks & precapture
        marks_syms = units_man['units']['area-marks']['symbols']
        marks_i_cell_va = int(marks_syms['marks_i_cell']['va'], 16)
        marks_i_refresh_va = int(marks_syms['marks_i_refresh']['va'], 16)
        pc_writer_w = struct.unpack_from('<I', reloc_v052, 0x40EA3638 - BASE)[0]
        pc_writer_br = _decode_arm64_branch_target(0x40EA3638, pc_writer_w)
        assert pc_writer_br == ('bl', 0x409F32AC), pc_writer_br

        raw_blob = bytes(blob)
        z_blob = zlib.compress(raw_blob, level=9)
        assert zlib.decompress(z_blob) == raw_blob

        (OUT_DIR / 'v050_bundle.bin').write_bytes(z_blob)

        manifest = dict(
            schema='z8-extended.nfp_v052_bundle/v1',
            upstream=dict(
                repo='XinmiaoZhao/NikonFirmwarePatch',
                target_tag=TARGET_TAG,
                target_commit=v052_commit,
                reverted_tag='v0.4.0',
                reverted_commit=v040_commit,
                reverted_profile=full_key_v040,
                features=list(FEATURES),
                about_nfp_omitted=True,
                compiler=units_man['compiler'],
            ),
            chained_hooks=dict(
                precapture_writer_0x40ea3638=hex(0x409F32AC),
                marks_i_cell_0x404cc4c8=hex(marks_i_cell_va),
                marks_i_refresh_0x404d3128=hex(marks_i_refresh_va),
            ),
            framing_fixes=dict(
                unit='framing-fixes',
                code_va='0x40968000',
                code_end='0x40968830',
                cave_limit='0x40969000',
                code_bytes=units_man['units']['framing-fixes']['bytes'],
                code_sha256=units_man['units']['framing-fixes']['sha256'],
                entries=detail_rel52['framing-fixes']['entries'],
                af_geometry_sites=detail_rel52['framing-fixes']['af_geometry_sites'],
                af_points_site=detail_rel52['framing-fixes']['af_points'],
                playback_fit_site=detail_rel52['framing-fixes']['playback_fit'],
                pool6_slot_site='0x40cf4620..0x40cf4634',
                upstream_movie_output_slot_bytes=0x18D800,
                v71_stage0_superset_slot_bytes=0x1C2000,
            ),
            relocations=dict(
                r1_heif_base=dict(orig_range=['0x40b70000', '0x40b72000'], new_range=['0x40955000', '0x40957000'], delta='-0x21b000'),
                r2_heif_retouch=dict(orig_range=['0x40b72000', '0x40b74000'], new_range=['0x409fc000', '0x409fe000'], delta='-0x176000', new_rw_alias='0xa0fffdf00'),
                r3_area_geom_pb=dict(orig_range=['0x40b7c000', '0x40b80000'], new_range=['0x40969000', '0x4096d000'], delta='-0x213000'),
                r4a_area_menu=dict(orig_range=['0x40b80000', '0x40b80684'], new_range=['0x4096d000', '0x4096d684'], delta='-0x213000'),
                r4b_area_sizes=dict(orig_range=['0x40b82000', '0x40b82190'], new_range=['0x4096e000', '0x4096e190'], delta='-0x214000'),
                r5_area_icons=dict(orig_range=['0x40b84000', '0x40b866a0'], new_range=['0x40b45000', '0x40b48000'], delta='-0x3f000'),
                r6_area_af_tables=dict(orig_range=['0x40b88000', '0x40b8f200'], new_range=['0x40b11000', '0x40b18200'], delta='-0x77000'),
                r7a_area_p2_quick=dict(orig_range=['0x40b90000', '0x40b92f20'], new_range=['0x40af4000', '0x40af6f20'], delta='-0x9c000'),
                r7b_area_p2_variants=dict(orig_range=['0x40b95000', '0x40b97000'], new_range=['0x40af7000', '0x40af9000'], delta='-0x9e000'),
                r8_area_rawfx=dict(orig_range=['0x40b98000', '0x40b9a2a8'], new_range=['0x40971000', '0x409732a8'], delta='-0x227000'),
                r9_area_hlg_develop=dict(orig_range=['0x40b9a400', '0x40b9af98'], new_range=['0x40af9400', '0x40af9f98'], delta='-0xa1000', new_rw_alias='0xa100f9f80'),
                r10_area_overlay=dict(orig_range=['0x40b9b000', '0x40b9bf98'], new_range=['0x40a11000', '0x40a11f98'], delta='-0x18a000', new_rw_alias='0xa10011f80'),
                r11_area_marks=dict(orig_range=['0x40b9c000', '0x40b9ce20'], new_range=['0x409d9000', '0x409d9e20'], delta='-0x1c3000'),
                r12_area_retouch=dict(orig_range=['0x40b9d000', '0x40b9ee3c'], new_range=['0x40b0b000', '0x40b0ce3c'], delta='-0x92000'),
                r13_area_c120_trim=dict(orig_range=['0x40b9f000', '0x40b9fd38'], new_range=['0x40b0d000', '0x40b0dd38'], delta='-0x92000', new_rw_alias='0xa1010d000'),
                r14_q3_stash_ram=dict(orig_va='0x40950000', orig_rw_alias='0xa0ff50000', new_va='0x40952000', new_rw_alias='0xa0ff52000', delta='+0x2000'),
                tables_photo_tight=dict(orig_va='0x40a88000', new_va='0x40a80000', entries_per_lang=3264, end_va='0x40af2c00'),
            ),
            audit=dict(
                relocated_audit=audit52,
                upstream_relocated_contract=rel52_contract,
                unrelocated_v052_main_sha256=sha(orig_v052),
            ),
            units=units_man['units'],
            stock_c311_main_sha256=sha(stock),
            reloc_on_stock_main_sha256=sha(reloc_v052),
            bundle=dict(
                file='v050_bundle.bin',
                compression='zlib',
                zlib_bytes=len(z_blob),
                zlib_sha256=sha(z_blob),
                raw_bytes=len(raw_blob),
                raw_sha256=sha(raw_blob),
            ),
            special_sites=dict(
                aspect_fix_chain=dict(
                    va='0x407138d0',
                    offset=0x407138D0 - BASE,
                    size=4,
                    stock_hex=sp_fit['stock_hex'],
                    v040_v050_nfp_hex=v040_playback_fit_hex,
                    nfp_hex=sp_fit['new_hex'],
                    aspect_fix_hex=aspect_fix_hex,
                ),
                pool6_slot_size=dict(
                    va='0x40cf4620',
                    hi_va='0x40cf4630',
                    offset=0x40CF4620 - BASE,
                    size=20,
                    stock_slot='0x00151800',
                    nfp_v051_slot='0x0018d800',
                    v71_stage0_slot='0x001c2000',
                    stock_hex=sp_pool6['stock_hex'],
                    nfp_v051_hex=sp_pool6['new_hex'],
                    v71_stage0_hex=pool6_stage0_hex,
                    middle_12b_hex=pool6_middle,
                ),
                loader_copy_end=dict(
                    va='0x41184d8c',
                    offset=0x41184D8C - BASE,
                    size=8,
                    stock_end='0x408bf8f0',
                    min_end='0x40b50000',
                    stage0_c64_end='0x40b8a000',
                    stage3_font_end='0x40c00000',
                ),
            ),
            revert_v040=revert_v040,
            apply_v050=apply_windows,
        )
        (OUT_DIR / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
        print(json.dumps({
            'target_tag': TARGET_TAG,
            'target_commit': v052_commit,
            'revert_v040_entries': len(revert_v040),
            'apply_v052_entries': len(apply_windows),
            'chained_hooks': manifest['chained_hooks'],
            'reloc_on_stock_main_sha256': sha(reloc_v052),
            'bundle_zlib_bytes': len(z_blob),
            'bundle_zlib_sha256': sha(z_blob),
            'manifest_sha256': sha((OUT_DIR / 'manifest.json').read_bytes()),
        }, indent=2))


if __name__ == '__main__':
    main()
