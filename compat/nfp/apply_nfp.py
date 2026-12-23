#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Stage 0 standalone patch module for z8-extended C 4.71:
Apply full 4-group upstream NikonFirmwarePatch (NFP) v0.5.2 (b01d1a6:
video-recording + log-colour + still-photo-tools + raw-precapture, omitting
shadowed About NFP so Stage 1 Setup Menu Row 0 stays owned by z8-extended)
onto stock Nikon Z8 C 3.11 (or upgrade from embedded NFP v0.4.0), cleanly
relocated strictly below 0x40B50000 with zero byte or physical-alias
collisions against all 29 z8-extended C 4.71 banks.

Key relocated regions (all 100% zero caves verified in stock C 3.11):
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
  - STR tables_photo      0x40A88000 -> 0x40A80000 (3264 entries/lang, ends 0x40AF2C00 < 0x40AFA000)

Commutative / superset special sites (never overwrite/downgrade Stage 0/3 patches):
  - 0x407138D0 (PLAYBACK_FIT):        preserves Stage 0 aspect_fix (b 0x4019ffc0 -> 0x409708f0)
                                      if present; otherwise writes v0.5.2 b 0x40968400 (evf_fit_hook).
  - 0x40CF4620..0x40CF4634 (Pool #6): preserves Stage 0 superset 0x001C2000 (1280x960x1.5)
                                      if already >= 0x0018D800 (NEVER downgrades).
  - 0x41184D8C (loader_copy_end):     floor 0x40B50000 (preserves C64 0x40B8A000 / CJK 0x40C00000).

Public API for Stage 0 integration:
    apply(image: bytearray, *, bundle_dir: Path | None = None) -> dict
    verify_contract(image: bytes | bytearray) -> dict
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

BASE = 0x40160000
IMAGE_SIZE = 81807709
BUILD_ID_ADDR = 0x401FE060

STRING_TEXT_LO = 0x40A50000
STRING_TABLES = 0x40A80000
STRING_ENTRIES = 3264  # native 0..3135 + spacer 3136 + NFP v0.5.2 (no About) 3137..3262 + end sentinel

# Relocated addresses for v0.5.2 contract verification
RELOC_HEIF_LO = 0x40955000        # was 0x40B70000 (-0x21B000)
RELOC_HEIF_HI = 0x40957000
RELOC_HEIF_RETOUCH_LO = 0x409FC000  # was 0x40B72000 (-0x176000)
RELOC_HEIF_RETOUCH_HI = 0x409FE000
RELOC_HEIF_DISPATCH = 0x40956A00  # was 0x40B71A00 (-0x21B000)
RELOC_AREA_FORMULA = 0x4096A800   # was 0x40B7D800 (-0x213000)
RELOC_AREA_MENU = 0x4096D000      # was 0x40B80000 (-0x213000)
RELOC_AREA_ICONS = 0x40B45000     # was 0x40B84000 (-0x03F000)
RELOC_CLOW_DESC = 0x40AF5040      # was 0x40B91040 (-0x09C000)
RELOC_MARKS_I_CELL = 0x409D92EC   # was 0x40B9C2EC (-0x1C3000)
RELOC_MARKS_I_REFRESH = 0x409D9448  # was 0x40B9C448 (-0x1C3000)
PRECAPTURE_WRITER_V052 = 0x409F32AC
RELOC_Q3_STASH_VA = 0x40952000    # was 0x40950000 (+0x2000)
RELOC_Q3_STASH_RAM = 0xA0FF52000  # was 0xA0FF50000
Q3_STASH_LITERAL_VA = 0x409628F0

# v0.5.1/v0.5.2 framing-fixes unit constants (open-gate tail cave 0x40968000..0x40969000)
FRAMING_FIXES_VA = 0x40968000
FRAMING_FIXES_BYTES = 2096
FRAMING_FIXES_CAVE_END = 0x40969000  # R3 area_geom_pb begins at 0x40969000
FRAMING_FIXES_SHA256 = '4f7ad4576b5eaa6eb74c60943fabd218cb7cbe32db64f349e6a63ccc0381bbd2'
AF_GEOMETRY_ENTRY = 0x40968000
AF_FORWARD_ENTRY = 0x40968148
AF_INVERSE_ENTRY = 0x409681D0
EVF_FIT_HOOK_ENTRY = 0x40968400
POINTS_SOURCE_ENTRY = 0x40968600
ASPECT_FIX_ENTRY = 0x4019FFC0

AF_GEOMETRY_CALLS = (0x41055AC0, 0x410567DC)
AF_FORWARD_SITE = 0x41055B38
AF_INVERSE_SITE = 0x4105693C
AP_POINTS_SCALE_SITE = 0x409704B0
PLAYBACK_FIT_SITE = 0x407138D0

POOL6_SLOT_LO_VA = 0x40CF4620
POOL6_SLOT_HI_VA = 0x40CF4630
POOL6_MIDDLE_STOCK_HEX = 'eb031faa0f228252cc010c8b'
POOL6_STOCK_SLOT = 0x00151800         # 1280 * 720 * 1.5
POOL6_NFP_V051_SLOT = 0x0018D800      # 1280 * 848 * 1.5
POOL6_V71_SUPERSET_SLOT = 0x001C2000  # 1280 * 960 * 1.5

# Regions strictly off-limits for NFP v0.5.2 edits (exact sync with relocate_nfp.py & manifest.json)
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


def _sha(data: bytes | memoryview) -> str:
    return hashlib.sha256(data).hexdigest()


def _decode_loader_end(buf: bytes | bytearray) -> int:
    w0, w1 = struct.unpack_from('<II', buf, 0x41184D8C - BASE)
    if (w0 & 0xFFE0001F) != 0xD2800008 or (w1 & 0xFFE0001F) != 0xF2A00008:
        raise ValueError(f'Unexpected loader_copy_end instructions at 0x41184d8c: {w0:#010x} {w1:#010x}')
    return ((w0 >> 5) & 0xFFFF) | (((w1 >> 5) & 0xFFFF) << 16)


def _encode_loader_end(end: int) -> bytes:
    assert 0x408BF8F0 <= end <= 0x40C00000 and end % 4096 == 0, hex(end)
    w0 = 0xD2800008 | ((end & 0xFFFF) << 5)
    w1 = 0xF2A00008 | (((end >> 16) & 0xFFFF) << 5)
    return struct.pack('<II', w0, w1)


def _decode_pool6_slot(buf: bytes | bytearray) -> int:
    lo = struct.unpack_from('<I', buf, POOL6_SLOT_LO_VA - BASE)[0]
    hi = struct.unpack_from('<I', buf, POOL6_SLOT_HI_VA - BASE)[0]
    mid = bytes(buf[POOL6_SLOT_LO_VA - BASE + 4:POOL6_SLOT_HI_VA - BASE]).hex()
    if (lo & 0xFFE0001F) != 0x5280000D or (hi & 0xFFE0001F) != 0x72A0000D:
        raise ValueError(f'Unexpected MOVS Pool #6 slot instructions at 0x40cf4620/30: {lo:#010x} / {hi:#010x}')
    if mid != POOL6_MIDDLE_STOCK_HEX:
        raise ValueError(f'Unexpected intervening instructions at 0x40cf4624..0x40cf4630: {mid}')
    return ((lo >> 5) & 0xFFFF) | (((hi >> 5) & 0xFFFF) << 16)


def _decode_branch(at: int, word: int, *, expect_link: bool | None = None) -> int:
    op = word >> 26
    if op not in (0x05, 0x25):
        raise ValueError(f'Not B/BL at {at:#x}: {word:#010x}')
    if expect_link is True and op != 0x25:
        raise ValueError(f'Expected BL at {at:#x}, got B: {word:#010x}')
    if expect_link is False and op != 0x05:
        raise ValueError(f'Expected B at {at:#x}, got BL: {word:#010x}')
    imm = word & 0x3FFFFFF
    if imm & 0x2000000:
        imm -= 0x4000000
    return at + imm * 4


def verify_contract(image: bytes | bytearray) -> dict:
    """Independent structural verification for relocated full 4-group NFP v0.5.2."""
    def need(ok: bool, msg: str) -> None:
        if not ok:
            raise ValueError('NFP v0.5.2 contract failure: ' + msg)

    need(len(image) == IMAGE_SIZE, f'image size {len(image)} != {IMAGE_SIZE}')
    rd = lambda fmt, off: struct.unpack_from(fmt, image, off)

    # 1. Shared video menu (45 rows: 44 stock + 0x315A)
    rows, events, count = rd('<QQH', 0x4BCC2C0)
    need((rows, events, count) == (0x40A30000, 0x40A31000, 45), 'video menu allocation/count')
    ids = [rd('<I', rows - BASE + 44 * i + 24)[0] for i in range(count)]
    need(len(ids) == len(set(ids)) == 45, 'video menu uniqueness')
    need(ids.index(0x2E38) == ids.index(0x2FC1) + 1, 'Log row after file type')
    need(ids.index(0x311B) == ids.index(0x3118) + 1 and ids.index(0x315A) == ids.index(0x311B) + 1, 'quality rows order')
    for site in (0x40572940, 0x4057295C, 0x40572978):
        need(bytes(image[site - BASE:site - BASE + 4]) == bytes.fromhex('02008052'), f'menu visibility at {site:#x}')
    need(rd('<I', 0x40980F00 - BASE)[0] == 7, 'shared feature mask == 7')
    ptrs = rd('<4Q', 0x40980F08 - BASE)
    need(all(ptrs), 'all 4 shared video callbacks present')
    need(0x40980000 <= rd('<Q', 0x4BF3A80)[0] < 0x40980F00, 'shared refresh entry')

    # 2. All 36 language offset tables & all added strings 3137..3262 (tightened to 0x40A80000..0x40AF2C00)
    for lang in range(36):
        table = rd('<Q', 0x311C5A0 + 8 * lang)[0]
        need(table == STRING_TABLES + lang * STRING_ENTRIES * 4, f'lang {lang} table VA {table:#x}')
        offsets = rd(f'<{STRING_ENTRIES}i', table - BASE)
        blob = rd('<Q', 0x387AF58 + 8 * lang)[0]
        for ident in range(3137, STRING_ENTRIES - 1):
            a, b = blob + offsets[ident], blob + offsets[ident + 1]
            need(STRING_TEXT_LO <= a < b <= STRING_TABLES, f'lang {lang} id {ident} bounds {a:#x}..{b:#x}')
            bytes(image[a - BASE:b - BASE]).decode('utf-16le')

    # 3. Loader boundary covers all relocated caves (< 0x40B50000)
    loader_end = _decode_loader_end(image)
    need(0x40B50000 <= loader_end <= 0x40C00000 and loader_end % 4096 == 0, f'loader_end {loader_end:#x}')

    # 4. Pre-capture, SDR HEIF, photo-areas, area-marks i-menu hooks & relocated tables
    pc_tgt = _decode_branch(0x40EA3638, rd('<I', 0x40EA3638 - BASE)[0], expect_link=True)
    need(pc_tgt == PRECAPTURE_WRITER_V052, f'pre-capture writer hook 0x40ea3638 -> {pc_tgt:#x} != {PRECAPTURE_WRITER_V052:#x}')
    marks_cell_tgt = _decode_branch(0x404CC4C8, rd('<I', 0x404CC4C8 - BASE)[0], expect_link=False)
    need(marks_cell_tgt == RELOC_MARKS_I_CELL, f'marks_i_cell 0x404cc4c8 -> {marks_cell_tgt:#x} != {RELOC_MARKS_I_CELL:#x}')
    marks_ref_tgt = _decode_branch(0x404D3128, rd('<I', 0x404D3128 - BASE)[0], expect_link=False)
    need(marks_ref_tgt == RELOC_MARKS_I_REFRESH, f'marks_i_refresh 0x404d3128 -> {marks_ref_tgt:#x} != {RELOC_MARKS_I_REFRESH:#x}')

    need(_decode_branch(0x403A036C, rd('<I', 0x403A036C - BASE)[0]) == RELOC_HEIF_DISPATCH, 'joint condition dispatch')
    for va, lo, hi in (
        (0x40EC8D24, RELOC_HEIF_LO, RELOC_HEIF_HI),
        (0x40EC8D28, RELOC_HEIF_LO, RELOC_HEIF_HI),
        (0x406C2304, RELOC_HEIF_RETOUCH_LO, RELOC_HEIF_RETOUCH_HI),
    ):
        tgt = _decode_branch(va, rd('<I', va - BASE)[0])
        need(lo <= tgt < hi, f'HEIF hook {va:#x} -> {tgt:#x}')
    need(_decode_branch(0x410B7C64, rd('<I', 0x410B7C64 - BASE)[0]) == RELOC_AREA_FORMULA, 'C-low formula dispatch')
    for state, lo, hi in ((0xAB, RELOC_HEIF_LO, RELOC_HEIF_HI), (0x17D, 0x40A00000, 0x40A14000)):
        pos = 0x4BFFCC0 + 96 * state
        cb, pg = rd('<Q', pos + 40)[0], rd('<Q', pos + 80)[0]
        need(lo <= cb < hi and lo <= pg < hi, f'submenu {state:#x} pointers {cb:#x}, {pg:#x}')

    # Relocated photo-areas checks
    need(rd('<Q', 0x4DA1288)[0] == RELOC_CLOW_DESC, 'relocated C-low geometry pointer')
    need(rd('<H', RELOC_CLOW_DESC - BASE + 10)[0] == 576, 'fixed crop height == 576')
    need(rd('<I', RELOC_AREA_MENU - BASE + 44 * 2)[0] == 3238, '4:3 crop label 3238')
    need(rd('<I', RELOC_AREA_MENU - BASE + 44 * 5)[0] == 3239, '2.39:1 crop label 3239')
    need(rd('<I', RELOC_AREA_MENU - BASE + 44 * 5 + 20)[0] == 0x7110, '2.39:1 menu icon 0x7110')
    need(rd('<I', RELOC_AREA_MENU - BASE + 44 * 6 + 20)[0] == 0x7111, '65:24 menu icon 0x7111')
    need(rd('<H', RELOC_AREA_ICONS - BASE + 0x140)[0] == 0x100, 'still icon descriptors')
    need(rd('<H', 0x4BD79D0 + 32)[0] == 7, 'crop menu row count == 7')
    need(rd('<H', 0x4B13000 + 0xA028C1690 - 0xA02808000)[0] == 11, 'video file type page: 11 rows')

    # 5. Relocated Q3_STASH RAM pointer & all zero-initialized private state pages (incl. v0.5.2 relocated RW-aliases)
    need(rd('<Q', Q3_STASH_LITERAL_VA - BASE)[0] == RELOC_Q3_STASH_RAM, 'opengate Q3_STASH literal == 0xA0FF52000')
    for label, lo, hi in (
        ('q3_stash',        RELOC_Q3_STASH_VA, RELOC_Q3_STASH_VA + 0x1000),
        ('og_state',        0x4096F000, 0x40970000),
        ('ap_state',        0x4097F000, 0x40980000),
        ('pixelshift',      0x409ED000, 0x409F0000),
        ('heif_retouch_rw', 0x409FDF00, 0x409FE000),
        ('precapture_fail', 0x409FE000, 0x409FF000),
        ('area_overlay_rw', 0x40A11F80, 0x40A12000),
        ('stars_flag',      0x40A40000, 0x40A40001),
        ('area_hlg_rw',     0x40AF9F80, 0x40AFA000),
        ('area_trim_rw',    0x40B0D000, 0x40B0D020),
        ('log_priv',        0x40B0E000, 0x40B0F100),
    ):
        need(not any(image[lo - BASE:hi - BASE]), f'private zero state {label} ({lo:#x}..{hi:#x}) not zero')

    # 6. framing-fixes unit, 4.1K 3:2 AF geometry/conversion entries, AF points, PLAYBACK_FIT & Pool #6 slot
    ff_off = FRAMING_FIXES_VA - BASE
    ff_sha = _sha(image[ff_off:ff_off + FRAMING_FIXES_BYTES])
    need(ff_sha == FRAMING_FIXES_SHA256, f'framing-fixes code SHA mismatch at 0x40968000: {ff_sha}')
    need(not any(image[ff_off + FRAMING_FIXES_BYTES:FRAMING_FIXES_CAVE_END - BASE]),
         'framing-fixes trailing cave 0x40968830..0x40969000 not zero')

    af_geom_targets = {}
    for site in AF_GEOMETRY_CALLS:
        tgt = _decode_branch(site, rd('<I', site - BASE)[0], expect_link=True)
        need(tgt == AF_GEOMETRY_ENTRY, f'4.1K 3:2 AF geometry call at {site:#x} -> {tgt:#x} != {AF_GEOMETRY_ENTRY:#x}')
        af_geom_targets[hex(site)] = hex(tgt)

    fwd_tgt = _decode_branch(AF_FORWARD_SITE, rd('<I', AF_FORWARD_SITE - BASE)[0], expect_link=False)
    need(fwd_tgt == AF_FORWARD_ENTRY, f'4.1K 3:2 AF forward at 0x41055b38 -> {fwd_tgt:#x} != {AF_FORWARD_ENTRY:#x}')
    inv_tgt = _decode_branch(AF_INVERSE_SITE, rd('<I', AF_INVERSE_SITE - BASE)[0], expect_link=False)
    need(inv_tgt == AF_INVERSE_ENTRY, f'4.1K 3:2 AF inverse at 0x4105693c -> {inv_tgt:#x} != {AF_INVERSE_ENTRY:#x}')
    pts_tgt = _decode_branch(AP_POINTS_SCALE_SITE, rd('<I', AP_POINTS_SCALE_SITE - BASE)[0], expect_link=False)
    need(pts_tgt == POINTS_SOURCE_ENTRY, f'3:2 AF points at 0x409704b0 -> {pts_tgt:#x} != {POINTS_SOURCE_ENTRY:#x}')

    fit_tgt = _decode_branch(PLAYBACK_FIT_SITE, rd('<I', PLAYBACK_FIT_SITE - BASE)[0], expect_link=False)
    need(fit_tgt in (ASPECT_FIX_ENTRY, EVF_FIT_HOOK_ENTRY),
         f'PLAYBACK_FIT at 0x407138d0 -> {fit_tgt:#x} not in (aspect_fix 0x4019ffc0, evf_fit_hook 0x40968400)')

    pool6_slot = _decode_pool6_slot(image)
    need(pool6_slot in (POOL6_NFP_V051_SLOT, POOL6_V71_SUPERSET_SLOT),
         f'MOVS Pool #6 slot size {pool6_slot:#x} not in (0x18d800, 0x1c2000)')

    return dict(
        status='PASS',
        target_tag='v0.5.2',
        video_menu_rows=45,
        video_file_type_rows=11,
        crop_menu_rows=7,
        language_tables=36,
        offsets_per_language=STRING_ENTRIES,
        string_id_range=[3137, STRING_ENTRIES - 2],
        relocated_clow_desc=hex(RELOC_CLOW_DESC),
        relocated_heif_dispatch=hex(RELOC_HEIF_DISPATCH),
        relocated_area_formula=hex(RELOC_AREA_FORMULA),
        relocated_area_menu=hex(RELOC_AREA_MENU),
        relocated_area_icons=hex(RELOC_AREA_ICONS),
        relocated_marks_i_cell=hex(marks_cell_tgt),
        relocated_marks_i_refresh=hex(marks_ref_tgt),
        precapture_writer_target=hex(pc_tgt),
        relocated_q3_stash_ram=hex(RELOC_Q3_STASH_RAM),
        loader_end=hex(loader_end),
        framing_fixes_code_va=hex(FRAMING_FIXES_VA),
        framing_fixes_code_bytes=FRAMING_FIXES_BYTES,
        framing_fixes_code_sha256=ff_sha,
        af_geometry_calls=af_geom_targets,
        af_forward_target=hex(fwd_tgt),
        af_inverse_target=hex(inv_tgt),
        ap_points_scale_target=hex(pts_tgt),
        playback_fit_target=hex(fit_tgt),
        pool6_slot_size=f'0x{pool6_slot:08x}',
        pool6_slot_superset_0x1c2000=(pool6_slot == POOL6_V71_SUPERSET_SLOT),
    )


def compact_language_blocks(image: bytearray) -> int:
    """Intern identical full extension blocks before installing the menu bank.

    Stock IDs and language blob bases stay unchanged. Each table still has its
    own offsets, including its end sentinel. Never move a non-text byte.
    """
    first, last = 3137, STRING_ENTRIES - 1
    limit = 0x40A78000
    def read_table(buf, lang):
        table = struct.unpack_from('<Q', buf, 0x311C5A0 + 8 * lang)[0]
        if table != STRING_TABLES + lang * STRING_ENTRIES * 4:
            raise ValueError('Unexpected NFP language table')
        blob = struct.unpack_from('<Q', buf, 0x387AF58 + 8 * lang)[0]
        pos = table - BASE + first * 4
        offsets = struct.unpack_from(f'<{last - first + 1}i', buf, pos)
        return pos, blob, tuple(blob + x for x in offsets)

    cursor = STRING_TEXT_LO
    source = STRING_TEXT_LO
    blocks = {}
    updates = []
    for lang in range(36):
        pos, blob, va = read_table(image, lang)
        if va[0] != source or va[-1] > STRING_TABLES or any(
                a >= b or (b - a) % 2 for a, b in zip(va, va[1:])):
            raise ValueError(f'Unexpected NFP string boundaries in language {lang}')
        source = va[-1]
        data = bytes(image[va[0] - BASE:source - BASE])
        if data not in blocks:
            blocks[data] = cursor
            cursor += len(data)
        offsets = [x - va[0] + blocks[data] - blob for x in va]
        updates.append((pos, offsets))
    if cursor > limit or any(image[source - BASE:STRING_TABLES - BASE]):
        raise ValueError('NFP extension text does not fit before the menu bank')
    for data, addr in blocks.items():
        image[addr - BASE:addr - BASE + len(data)] = data
    image[cursor - BASE:source - BASE] = bytes(source - cursor)
    for pos, offsets in updates:
        struct.pack_into(f'<{len(offsets)}i', image, pos, *offsets)
    return cursor


def _detect_mode(image: bytearray, man: dict) -> str:
    """Classify pre-image cleanly among already_v052 / upgrade_from_v040 / apply_on_stock."""
    heif_rec = next(r for r in man['apply_v050'] if r['offset'] == RELOC_HEIF_LO - BASE)
    ff_rec = next(r for r in man['apply_v050'] if r['offset'] == FRAMING_FIXES_VA - BASE)

    heif_cur = bytes(image[heif_rec['offset']:heif_rec['offset'] + heif_rec['size']])
    ff_cur = bytes(image[ff_rec['offset']:ff_rec['offset'] + ff_rec['size']])

    if _sha(heif_cur) == heif_rec['new_sha256'] and _sha(ff_cur) == ff_rec['new_sha256']:
        return 'already_v052'

    if any(heif_cur):
        raise ValueError(f'Unexpected non-zero data in R1 heif_base ({RELOC_HEIF_LO:#x}): sha256={_sha(heif_cur)}')

    revert_rows = man.get('revert_v040') or []
    if revert_rows:
        first = revert_rows[0]
        first_slice = bytes(image[first['offset']:first['offset'] + first['size']])
        first_sha = _sha(first_slice)
        if first_sha == first['v040_sha256']:
            return 'upgrade_from_v040'
        if (first['stock_zero'] and not any(first_slice)) or (
            not first['stock_zero'] and first_sha == first['stock_sha256']
        ):
            return 'apply_on_stock'
        raise ValueError(
            f"Unrecognized pre-image at {first['va']}: sha256={first_sha} "
            f"(expected v0.4.0 {first['v040_sha256']} or stock)"
        )

    # Non-git snapshot bundle (no v0.4.0 revert table): verify clean stock C 3.11 anchor
    anchor = man['apply_v050'][0]
    anchor_slice = bytes(image[anchor['offset']:anchor['offset'] + anchor['size']])
    if (anchor['expect_zero'] and not any(anchor_slice)) or (
        not anchor['expect_zero'] and _sha(anchor_slice) == anchor['expect_sha256']
    ):
        return 'apply_on_stock'
    raise ValueError(
        f"Unrecognized pre-image at {anchor['va']}: sha256={_sha(anchor_slice)} "
        f"(non-git bundle requires clean stock C 3.11)"
    )


def apply(image: bytearray, *, bundle_dir: Path | None = None) -> dict:
    """Atomically apply relocated full 4-group NFP v0.5.2 onto stock C 3.11
    (or upgrade from embedded NFP v0.4.0, or verify idempotently if already v0.5.2).

    Does NOT restamp the Bootguard Build ID at 0x401fe060; Stage 0 restamps
    after all Stage 0 patches complete.
    """
    if not isinstance(image, bytearray):
        raise TypeError('image must be a mutable bytearray')
    if len(image) != IMAGE_SIZE:
        raise ValueError(f'Unexpected image size: {len(image)} != {IMAGE_SIZE}')

    bdir = Path(bundle_dir) if bundle_dir is not None else (Path(__file__).resolve().parent / 'nfp_v052')
    man = json.loads((bdir / 'manifest.json').read_text(encoding='utf-8'))
    z_bytes = (bdir / man['bundle']['file']).read_bytes()
    if len(z_bytes) != man['bundle']['zlib_bytes'] or _sha(z_bytes) != man['bundle']['zlib_sha256']:
        raise ValueError('nfp_v052 bundle compressed integrity check failed')
    raw_blob = zlib.decompress(z_bytes)
    if len(raw_blob) != man['bundle']['raw_bytes'] or _sha(raw_blob) != man['bundle']['raw_sha256']:
        raise ValueError('nfp_v052 bundle decompressed integrity check failed')

    mode = _detect_mode(image, man)

    # Validate all 3 special sites BEFORE creating atomic scratch copy
    sp_aspect = man['special_sites']['aspect_fix_chain']
    aspect_off = sp_aspect['offset']
    aspect_cur = bytes(image[aspect_off:aspect_off + 4]).hex()
    allowed_aspect = {
        sp_aspect['stock_hex'],
        sp_aspect['v040_v050_nfp_hex'],
        sp_aspect['nfp_hex'],
        sp_aspect['aspect_fix_hex'],
    }
    if aspect_cur not in allowed_aspect:
        raise ValueError(f"Unexpected instruction at 0x407138d0: {aspect_cur} not in {sorted(allowed_aspect)}")

    sp_pool6 = man['special_sites']['pool6_slot_size']
    pool6_off = sp_pool6['offset']
    cur_pool6_slot = _decode_pool6_slot(image)
    if cur_pool6_slot not in (POOL6_STOCK_SLOT, POOL6_NFP_V051_SLOT, POOL6_V71_SUPERSET_SLOT):
        raise ValueError(f'Unexpected MOVS Pool #6 slot size at 0x40cf4620/30: {cur_pool6_slot:#x}')

    cur_loader_end = _decode_loader_end(image)
    if cur_loader_end != 0x408BF8F0 and not (0x408BF8F0 < cur_loader_end <= 0x40C00000 and cur_loader_end % 4096 == 0):
        raise ValueError(f'Unexpected loader_copy_end at 0x41184d8c: {cur_loader_end:#x}')

    # Snapshot forbidden banks to prove 0-byte unintended mutation
    forbidden_before = {name: _sha(image[lo - BASE:hi - BASE]) for name, lo, hi in FORBIDDEN_BANKS}

    # Perform atomic revert + apply on scratch copy
    work = bytearray(image)
    revert_rows = man.get('revert_v040') or []
    reverted_bytes = 0
    reverted_windows = 0

    if mode in ('upgrade_from_v040', 'apply_on_stock') and revert_rows:
        for rec in revert_rows:
            off, sz = rec['offset'], rec['size']
            cur = work[off:off + sz]
            if mode == 'upgrade_from_v040':
                if _sha(cur) != rec['v040_sha256']:
                    raise ValueError(f"v0.4.0 pre-image mismatch at {rec['va']} ({sz} B, {rec['purpose']})")
                if rec['stock_zero']:
                    work[off:off + sz] = bytes(sz)
                elif 'stock_hex' in rec:
                    work[off:off + sz] = bytes.fromhex(rec['stock_hex'])
                else:
                    bo = rec['stock_blob_off']
                    work[off:off + sz] = raw_blob[bo:bo + sz]
                reverted_bytes += sz
                reverted_windows += 1
            else:
                if rec['stock_zero']:
                    if any(cur):
                        raise ValueError(f"Expected zero stock cave at {rec['va']} ({sz} B)")
                else:
                    if _sha(cur) != rec['stock_sha256']:
                        raise ValueError(f"Stock pre-image mismatch at {rec['va']} ({sz} B, {rec['purpose']})")

    # Apply / verify all non-special relocated NFP v0.5.2 windows
    applied_bytes = 0
    applied_windows = 0
    for rec in man['apply_v050']:
        off, sz = rec['offset'], rec['size']
        va_lo, va_hi = BASE + off, BASE + off + sz
        for fname, flo, fhi in FORBIDDEN_BANKS:
            if va_lo < fhi and flo < va_hi:
                raise ValueError(f"Apply window {va_lo:#x}..{va_hi:#x} intersects forbidden bank {fname}")

        cur = work[off:off + sz]
        bo = rec['blob_off']
        payload = raw_blob[bo:bo + sz]
        if _sha(payload) != rec['new_sha256']:
            raise ValueError(f"Payload SHA mismatch at {rec['va']}")

        if mode == 'already_v052':
            if _sha(cur) != rec['new_sha256']:
                raise ValueError(f"already_v052 mismatch at {rec['va']} ({sz} B, {rec['purpose']})")
            continue

        # mode in ('upgrade_from_v040', 'apply_on_stock')
        if rec['expect_zero']:
            if any(cur):
                raise ValueError(f"Target cave not zero before v0.5.2 apply at {rec['va']} ({sz} B, {rec['purpose']})")
        else:
            if _sha(cur) != rec['expect_sha256']:
                raise ValueError(f"Stock pre-image mismatch before v0.5.2 apply at {rec['va']} ({sz} B, {rec['purpose']})")
        work[off:off + sz] = payload
        applied_bytes += sz
        applied_windows += 1

    # Special site 1: 0x407138d0 (commutative with Stage 0 aspect_fix)
    aspect_preserved = (aspect_cur == sp_aspect['aspect_fix_hex'])
    if not aspect_preserved and aspect_cur != sp_aspect['nfp_hex']:
        work[aspect_off:aspect_off + 4] = bytes.fromhex(sp_aspect['nfp_hex'])
        applied_bytes += 4
        applied_windows += 1

    # Special site 2: 0x40cf4620..0x40cf4634 (preserve Stage 0 superset 0x001C2000 >= 0x0018D800)
    pool6_preserved = (cur_pool6_slot >= POOL6_NFP_V051_SLOT)
    if not pool6_preserved:
        work[pool6_off:pool6_off + 20] = bytes.fromhex(sp_pool6['nfp_v051_hex'])
        applied_bytes += 20
        applied_windows += 1
    new_pool6_slot = _decode_pool6_slot(work)
    if new_pool6_slot < cur_pool6_slot or new_pool6_slot < POOL6_NFP_V051_SLOT:
        raise ValueError(f'Pool #6 slot regression guard tripped: {cur_pool6_slot:#x} -> {new_pool6_slot:#x}')

    # Special site 3: 0x41184d8c loader_copy_end (preserve >= 0x40B50000, else raise to 0x40B50000)
    new_loader_end = max(cur_loader_end, 0x40B50000)
    if new_loader_end != cur_loader_end:
        work[0x41184D8C - BASE:0x41184D94 - BASE] = _encode_loader_end(new_loader_end)
        applied_bytes += 8
        applied_windows += 1

    # Post-mutation forbidden-bank preservation proof
    for name, lo, hi in FORBIDDEN_BANKS:
        if _sha(work[lo - BASE:hi - BASE]) != forbidden_before[name]:
            raise ValueError(f'Forbidden bank {name} ({lo:#x}..{hi:#x}) was unexpectedly modified!')

    # Full structural contract verification
    contract = verify_contract(work)

    # Atomic commit
    image[:] = work

    return dict(
        schema='z8-extended.patch_nfp_v052/v1',
        mode=mode,
        upstream=man['upstream'],
        chained_hooks=man.get('chained_hooks', {}),
        framing_fixes=man['framing_fixes'],
        relocations=man['relocations'],
        reverted_v040_windows=reverted_windows,
        reverted_v040_bytes=reverted_bytes,
        applied_v052_windows=applied_windows,
        applied_v052_bytes=applied_bytes,
        total_non_special_windows=len(man['apply_v050']),
        aspect_fix_0x407138d0=dict(
            before=aspect_cur,
            after=bytes(image[aspect_off:aspect_off + 4]).hex(),
            preserved_aspect_fix=aspect_preserved,
        ),
        pool6_slot_0x40cf4620=dict(
            before=f'0x{cur_pool6_slot:08x}',
            after=f'0x{new_pool6_slot:08x}',
            preserved_existing=pool6_preserved,
            preserved_superset_0x1c2000=(new_pool6_slot == POOL6_V71_SUPERSET_SLOT),
        ),
        loader_copy_end_0x41184d8c=dict(
            before=hex(cur_loader_end),
            after=hex(new_loader_end),
            preserved_existing=(new_loader_end == cur_loader_end),
        ),
        forbidden_banks_unchanged=[name for name, _, _ in FORBIDDEN_BANKS],
        contract=contract,
    )


def restamp_build_id(image: bytearray) -> int:
    off = BUILD_ID_ADDR - BASE
    struct.pack_into('<I', image, off, 0)
    build_id = struct.unpack('<I', hashlib.sha256(image).digest()[:4])[0] | 0x01000000
    struct.pack_into('<I', image, off, build_id)
    return build_id


def main() -> None:
    ap = argparse.ArgumentParser(description='Apply relocated NFP v0.5.2 onto a Nikon Z8 C 3.11 MAIN image')
    ap.add_argument('--in', dest='inp', required=True, type=Path)
    ap.add_argument('--out', dest='out', required=True, type=Path)
    ap.add_argument('--bundle-dir', type=Path, default=None)
    ap.add_argument('--restamp-build-id', action='store_true')
    ap.add_argument('--meta-out', type=Path, default=None)
    args = ap.parse_args()

    img = bytearray(args.inp.read_bytes())
    info = apply(img, bundle_dir=args.bundle_dir)
    if args.restamp_build_id:
        info['build_id'] = hex(restamp_build_id(img))
    info['out_sha256'] = _sha(img)
    args.out.write_bytes(img)
    if args.meta_out:
        args.meta_out.write_text(json.dumps(info, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(info, indent=2))


if __name__ == '__main__':
    main()
