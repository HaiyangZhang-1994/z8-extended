#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Static RO Pure-EL1 Native S&Q Menu Table Generator (Video Menu + g2 + g1).

Generates pure-const `.rodata` tables (`sq_native_ro_tables.c`) + JSON receipt
(`sq_native_tables.json`) + `build_ram_init_patches()` for 8 RAM init patches:

  1. Video Shooting Menu (`Page 0x0FE` @ 0xA028FAC00):
       - Clone the selected Stage 0 rows and events, then append S&Q.
       - Plain C3.11 has 44 rows. The optional relocated NFP layout has 45.
       - Leaves stock descriptor `0xA028C12B0` (NFP contract `0x4BCC2C0`) 100% untouched!
  2. Video S&Q Child Page (`Page 0x551` @ 0xA02914B20, 96 B all-zero in stock):
       - Sidebar-preserving chrome cloned from Video subpage `Page 0x14E` (`0x43C1DA00`).
       - 13 rows (`0x3000..0x300C`), Style `0x00020002`, back -> `Page 0x0FE`.
  3. g2 Custom Controls Grid (`Page 0x1F6` @ 0xA02900900):
       - Patch `vec` ptr (`0xA02900928`, 8 B) -> `&v71nf_sq_g2_grid_vector`
         (wraps `vec[0]=sq_g2_entry`, `vec[4]=sq_g2_refresh`).
  4. g2 Custom Controls Function Picker (`Page 0x235` @ 0xA029020A0):
       - Patch `vec` ptr (`0xA029020C8`, 8 B) -> `&v71nf_sq_g2_pick_vector`
         (wraps `vec[0]=sq_g2_pick_entry`).
       - Patch `desc` ptr (`0xA029020F0`, 8 B) -> `&v71nf_sq_g2_pick_desc` (95 rows:
         stock `0..93` preserved 1-to-1 by index with Row 93 `None` wrapped to clear S&Q
         binding + appended Row 94 `0x3010` S&Q with icon `0x810C`).
  5. g1 Custom i-Menu Grid (`Page 0x1F4` @ 0xA02900840):
       - Patch `vec` ptr (`0xA02900868`, 8 B) -> `&v71nf_sq_g1_grid_vector`
         (wraps `vec[0]=sq_g1_grid_entry`, `vec[4]=sq_g1_grid_refresh`).
  6. g1 Custom i-Menu Function Picker (`Page 0x1F5` @ 0xA029008A0):
       - Patch `vec` ptr (`0xA029008C8`, 8 B) -> `&v71nf_sq_g1_pick_vector`
         (wraps `vec[0]=sq_g1_pick_entry`).
       - Patch `desc` ptr (`0xA029008F0`, 8 B) -> `&v71nf_sq_g1_pick_desc` (40 rows:
         stock `0..38` preserved 1-to-1 by index with Row 31 `Disable` wrapped to clear
         S&Q binding + appended Row 39 `0x3011` S&Q with icon `0x810C`).

Also audits 100% of zh-CN, zh-TW, and JA `LABEL4(...)` strings in `sq_native_ui.c`
against the Stage 3 CJK font set (requiring 0 missing glyphs).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
from pathlib import Path
from typing import Dict, List, Set, Tuple

HERE = Path(__file__).resolve().parent
V71 = HERE.parents[1]
DEFAULT_STAGE0 = V71 / "final/stage0-base.main"
DEFAULT_UI_C = HERE / "sq_native_ui.c"
DEFAULT_CJK1 = V71 / "work/font-zh/fonts/cjk_ext_1.hif"
DEFAULT_CJK2 = V71 / "work/font-zh/fonts/cjk_ext_2.hif"
DEFAULT_OUT_C = HERE / "sq_native_ro_tables.c"
DEFAULT_OUT_JSON = HERE / "sq_native_tables.json"

BASE = 0x40160000
INIT_FILE = 0x4B13000
INIT_RAM = 0xA02808000
INIT_BYTES = 0x2AD000

EXT_BANK_LO = 0x401B0000
EXT_BANK_HI = 0x401E2000

PAGE_ROOT = 0xA028F4CC0
ROW_BYTES = 0x2C
EVENT_BYTES = 0x20

# --- Video Shooting Menu (Page 0x0FE -> Child Page 0x551) ---
VIDEO_PAGE = 0x0FE
VIDEO_PAGE_VA = PAGE_ROOT + VIDEO_PAGE * 96              # 0xA028FAC00
VIDEO_DESC_PTR = VIDEO_PAGE_VA + 0x50                    # 0xA028FAC50
VIDEO_ORIG_DESC = 0xA028C12B0
VIDEO_ORIG_LAYOUT = 0x43C04648
VIDEO_STOCK = (0x43C04758, 0x43C04EE8, 44)
VIDEO_NFP = (0x40A30000, 0x40A31000, 45)
VIDEO_TEMPLATE_EVENT = 0x43C36B50                        # Last row (47 entries -> 0x163)
VIDEO_TEMPLATE_ENTRIES = 47
VIDEO_TEMPLATE_TARGET = 0x163

SQ_VIDEO_ITEM = 0x2DE9
SQ_TITLE_TEXT = 0x1F6C
SQ_HELP_TEXT = 0x1F6D
SQ_EMPTY_TEXT = 0x1F52
SQ_MENU_ICON_BMP = 0x810C

SQ_CHILD_PAGE = 0x551
SQ_CHILD_STATE = PAGE_ROOT + SQ_CHILD_PAGE * 96          # 0xA02914B20
SQ_CHILD_COUNT = 13
SQ_CHILD_ROW_BASE = 0x3000
SQ_CHILD_VIEWPORT = (76, 58, 708, 480)
CHILD_TEMPLATE = 0xA028F5800
CHILD_DESC_TEMPLATE_VA = 0xA028C2BB0                     # Video subpage Page 0x14E
CHILD_LAYOUT_BASE = 0x43C1DA00                           # Page 0x14E sidebar-preserving header
CHILD_ROW_TEMPLATE_VA = 0x43F1F704
CHILD_EVENTS_TEMPLATE = 0x43BFF8E8
CHILD_EVENTS = (
    0x27E, 0x27F, 0x283, 0x284, 0x285, 0x286, 0x28B, 0x29D,
    0x29E, 0x29F, 0x2A0, 0x2AE, 0x281, 0x306, 0x3BB,
)

# --- g2 Custom Controls (Page 0x1F6 + Page 0x235) ---
G2_GRID_PAGE = 0x1F6
G2_GRID_VA = PAGE_ROOT + G2_GRID_PAGE * 96               # 0xA02900900
G2_GRID_VEC_PTR = G2_GRID_VA + 0x28                      # 0xA02900928
G2_GRID_ORIG_VEC = 0xA028EB788

G2_PICK_PAGE = 0x235
G2_PICK_VA = PAGE_ROOT + G2_PICK_PAGE * 96               # 0xA029020A0
G2_PICK_VEC_PTR = G2_PICK_VA + 0x28                      # 0xA029020C8
G2_PICK_DESC_PTR = G2_PICK_VA + 0x50                     # 0xA029020F0
G2_PICK_ORIG_VEC = 0xA028EB7B0
G2_PICK_ORIG_DESC = 0xA028BBE50
G2_PICK_ORIG_LAYOUT = 0x43AC0C38
G2_PICK_ORIG_ROWS = 0x43AC0DD0
G2_PICK_ORIG_EVENTS = 0x43AC1DF8
G2_PICK_ORIG_COUNT = 94
G2_PICK_NONE_ROW = 93
G2_PICK_NONE_EV = 0x43B5CC30
G2_PICK_NONE_ENTRIES = 15
G2_PICK_SQ_ITEM = 0x3010

# --- g1 Custom i-Menu (Page 0x1F4 + Page 0x1F5) ---
G1_GRID_PAGE = 0x1F4
G1_GRID_VA = PAGE_ROOT + G1_GRID_PAGE * 96               # 0xA02900840
G1_GRID_VEC_PTR = G1_GRID_VA + 0x28                      # 0xA02900868
G1_GRID_ORIG_VEC = 0xA028EB738

G1_PICK_PAGE = 0x1F5
G1_PICK_VA = PAGE_ROOT + G1_PICK_PAGE * 96               # 0xA029008A0
G1_PICK_VEC_PTR = G1_PICK_VA + 0x28                      # 0xA029008C8
G1_PICK_DESC_PTR = G1_PICK_VA + 0x50                     # 0xA029008F0
G1_PICK_ORIG_VEC = 0xA028EB760
G1_PICK_ORIG_DESC = 0xA028BAA50
G1_PICK_ORIG_LAYOUT = 0x43AB1DF8
G1_PICK_ORIG_ROWS = 0x43AB1F4C
G1_PICK_ORIG_EVENTS = 0x43AB2600
G1_PICK_ORIG_COUNT = 39
G1_PICK_DIS_ROW = 31
G1_PICK_DIS_EV = 0x43B24190
G1_PICK_DIS_ENTRIES = 15
G1_PICK_SQ_ITEM = 0x3011

FONT_PTR_TABLE = 0x42DEC310
FONT_SIZE_TABLE = 0x42DEC3D0


def require(cond: bool, msg: str = "check failed") -> None:
    if not cond:
        raise ValueError(msg)


def sha256_hex(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def unpack(fmt: str, data: bytes, off: int = 0):
    return struct.unpack_from("<" + fmt, data, off)


def ram_to_file(va: int) -> int:
    require(INIT_RAM <= va < INIT_RAM + INIT_BYTES, f"RAM init VA out of range: {va:#x}")
    return INIT_FILE + (va - INIT_RAM)


def read_main(data: bytes, address: int, size: int) -> bytes:
    if BASE <= address and address + size <= BASE + len(data):
        off = address - BASE
    elif INIT_RAM <= address and address + size <= INIT_RAM + INIT_BYTES:
        off = INIT_FILE + (address - INIT_RAM)
    else:
        raise ValueError(f"Address out of range: {address:#x} (+{size})")
    chunk = data[off:off + size]
    require(len(chunk) == size, f"Short read at {address:#x}")
    return chunk


def parse_hif_cmap(blob: bytes) -> Set[int]:
    require(len(blob) >= 0x46 and blob[:4] == b"hif\x01", "Invalid hif\\x01")
    flags = struct.unpack_from("<H", blob, 6)[0]
    if flags == 6:
        sections = struct.unpack_from("<H", blob, 0x40)[0]
        primary = 0x40 + 6 + 5 * (sections - 1)
    elif flags == 0:
        primary = struct.unpack_from("<I", blob, 0x28)[0]
    else:
        raise ValueError(f"Unsupported hif flags={flags}")
    cmap_cnt = struct.unpack_from("<H", blob, primary)[0]
    cps: Set[int] = set()
    for first, _gid, run in struct.iter_unpack("<3H", blob[primary + 2:primary + 2 + 6 * cmap_cnt]):
        for i in range(run):
            cps.add(first + i)
    return cps


def extract_stock_font(main_bytes: bytes, idx: int) -> bytes:
    ptr = struct.unpack_from("<Q", main_bytes, FONT_PTR_TABLE - BASE + idx * 8)[0]
    sz = struct.unpack_from("<I", main_bytes, FONT_SIZE_TABLE - BASE + idx * 4)[0]
    return read_main(main_bytes, ptr, sz)


def audit_stage3_cjk_glyphs(main_bytes: bytes, ui_source: str,
                            cjk1_path: Path, cjk2_path: Path) -> Dict:
    f0 = parse_hif_cmap(extract_stock_font(main_bytes, 0))
    f2 = parse_hif_cmap(extract_stock_font(main_bytes, 2))
    f13 = parse_hif_cmap(extract_stock_font(main_bytes, 13))
    f18 = parse_hif_cmap(extract_stock_font(main_bytes, 18))
    cjk1 = parse_hif_cmap(cjk1_path.read_bytes())
    cjk2 = parse_hif_cmap(cjk2_path.read_bytes())

    sc_set = f2 | f18 | cjk1 | cjk2
    tc_set = f0 | f18 | cjk1 | cjk2
    ja_set = f13 | f18

    code = re.sub(r"/\*.*?\*/", "", ui_source, flags=re.DOTALL)
    code = re.sub(r"//[^\n]*", "", code)
    code = re.sub(r"^\s*#.*$", "", code, flags=re.MULTILINE)

    lit = r'("(?:[^"\\\n]|\\.)*")'
    pat = re.compile(
        r"\bLABEL4\s*\(\s*" + lit + r"\s*,\s*" + lit + r"\s*,\s*" + lit + r"\s*,\s*" + lit + r"\s*\)"
    )
    quads = pat.findall(code)
    total = len(re.findall(r"\bLABEL4\s*\(", code))
    require(len(quads) == total and len(quads) >= 25,
            f"LABEL4 parse mismatch: {len(quads)} vs {total}")

    code_no_l4 = pat.sub("", code)
    stray = sorted({ch for q in re.findall(lit, code_no_l4) for ch in json.loads(q) if ord(ch) > 127})
    require(not stray, "Non-ASCII outside LABEL4: " + ", ".join(f"{c} U+{ord(c):04X}" for c in stray))

    sc_used = {ch for _, sc, _, _ in quads for ch in json.loads(sc)}
    tc_used = {ch for _, _, tc, _ in quads for ch in json.loads(tc)}
    ja_used = {ch for _, _, _, ja in quads for ch in json.loads(ja)}

    sc_miss = sorted(ch for ch in sc_used if ord(ch) not in sc_set)
    tc_miss = sorted(ch for ch in tc_used if ord(ch) not in tc_set)
    ja_miss = sorted(ch for ch in ja_used if ord(ch) not in ja_set)

    require(not sc_miss, "zh-CN missing: " + ", ".join(f"{c} U+{ord(c):04X}" for c in sc_miss))
    require(not tc_miss, "zh-TW missing: " + ", ".join(f"{c} U+{ord(c):04X}" for c in tc_miss))
    require(not ja_miss, "JA stock missing: " + ", ".join(f"{c} U+{ord(c):04X}" for c in ja_miss))

    return {
        "label4_entries": len(quads),
        "zh_cn_used": len(sc_used), "zh_cn_missing": 0,
        "zh_tw_used": len(tc_used), "zh_tw_missing": 0,
        "ja_used": len(ja_used),    "ja_stock_missing": 0,
    }


def video_source(image: bytes, with_nfp: bool | None = None) -> Tuple[int, int, int]:
    desc = read_main(image, VIDEO_ORIG_DESC, 80)
    require(unpack("I", desc)[0] == 0x80001003 and unpack("Q", desc, 8)[0] == VIDEO_ORIG_LAYOUT,
            "Unexpected video menu descriptor")
    table = unpack("QQH", desc, 16)
    require(table in (VIDEO_STOCK, VIDEO_NFP), f"Unknown video menu layout: {table}")
    if with_nfp is not None:
        require(table == (VIDEO_NFP if with_nfp else VIDEO_STOCK),
                "Video menu layout disagrees with NFP configuration")
    return table


def check_video_program(image: bytes, ptr: int, index: int) -> None:
    require(BASE <= ptr and ptr % 8 == 0, f"Video row {index}: bad event address {ptr:#x}")
    first = unpack("4Q", read_main(image, ptr, EVENT_BYTES))
    require(first == (0x27E, 0x403B1BAC, 0, 1),
            f"Video row {index}: invalid first event at {ptr:#x}")
    for j in range(1, 64):
        entry = unpack("4Q", read_main(image, ptr + j * EVENT_BYTES, EVENT_BYTES))
        require(entry[0] != 0, f"Video row {index}: empty event {j}")
        if entry[0] == 0x3BB:
            require(entry == (0x3BB, 0, 0, 0x68C), f"Video row {index}: bad event terminator")
            return
    raise ValueError(f"Video row {index}: missing event terminator")


def verify_video_parent(image: bytes, stage0: bytes, with_nfp: bool) -> None:
    """Verify the linked descriptor, including the event targets in the packed image."""
    src_rows, src_events, count = video_source(stage0, with_nfp)
    ptr, = unpack("Q", read_main(image, VIDEO_DESC_PTR, 8))
    desc = read_main(image, ptr, 80)
    rows, events, total = unpack("QQH", desc, 16)
    require(total == count + 1, f"Video menu has {total} rows, expected {count + 1}")
    require(read_main(image, rows, count * ROW_BYTES) == read_main(stage0, src_rows, count * ROW_BYTES),
            "Video row order or labels differ from Stage 0")
    require(read_main(image, events, count * 8) == read_main(stage0, src_events, count * 8),
            "Video event pointers differ from Stage 0")
    require(unpack("I", read_main(image, rows + count * ROW_BYTES + 24, 4))[0] == SQ_VIDEO_ITEM,
            "Missing final S&Q row")
    for i, target in enumerate(unpack(f"{total}Q", read_main(image, events, total * 8))):
        check_video_program(image, target, i)
    expected = b"".join(struct.pack("<4Q", *e) for e in build_video_parent_event_prog(stage0))
    require(read_main(image, target, len(expected)) == expected, "Incorrect S&Q activation program")


def verify_preimages(main_bytes: bytes) -> Dict:
    checks = [
        ("video_0x0fe_desc_ptr", VIDEO_DESC_PTR, VIDEO_ORIG_DESC),
        ("g2_0x1f6_vec_ptr",     G2_GRID_VEC_PTR, G2_GRID_ORIG_VEC),
        ("g2_0x235_vec_ptr",     G2_PICK_VEC_PTR, G2_PICK_ORIG_VEC),
        ("g2_0x235_desc_ptr",    G2_PICK_DESC_PTR, G2_PICK_ORIG_DESC),
        ("g1_0x1f4_vec_ptr",     G1_GRID_VEC_PTR, G1_GRID_ORIG_VEC),
        ("g1_0x1f5_vec_ptr",     G1_PICK_VEC_PTR, G1_PICK_ORIG_VEC),
        ("g1_0x1f5_desc_ptr",    G1_PICK_DESC_PTR, G1_PICK_ORIG_DESC),
    ]
    for name, ptr_va, exp_val in checks:
        got = read_main(main_bytes, ptr_va, 8)
        require(got == struct.pack("<Q", exp_val),
                f"{name} @ {ptr_va:#x}: expected {exp_val:#x}, got {got.hex()}")

    st551 = read_main(main_bytes, SQ_CHILD_STATE, 96)
    require(st551 == bytes(96), f"Page 0x551 state @ {SQ_CHILD_STATE:#x} not zero!")

    video_source(main_bytes)

    g2desc = read_main(main_bytes, G2_PICK_ORIG_DESC, 80)
    require(unpack("3QH", g2desc, 8) == (G2_PICK_ORIG_LAYOUT, G2_PICK_ORIG_ROWS, G2_PICK_ORIG_EVENTS, G2_PICK_ORIG_COUNT),
            "g2 picker 0x235 orig desc mismatch")

    g1desc = read_main(main_bytes, G1_PICK_ORIG_DESC, 80)
    require(unpack("3QH", g1desc, 8) == (G1_PICK_ORIG_LAYOUT, G1_PICK_ORIG_ROWS, G1_PICK_ORIG_EVENTS, G1_PICK_ORIG_COUNT),
            "g1 picker 0x1F5 orig desc mismatch")

    return {
        "video_0x0fe_desc_ptr": hex(VIDEO_DESC_PTR),
        "video_0x551_state_zero": True,
        "g2_0x1f6_vec_ptr": hex(G2_GRID_VEC_PTR),
        "g2_0x235_vec_ptr": hex(G2_PICK_VEC_PTR),
        "g2_0x235_desc_ptr": hex(G2_PICK_DESC_PTR),
        "g1_0x1f4_vec_ptr": hex(G1_GRID_VEC_PTR),
        "g1_0x1f5_vec_ptr": hex(G1_PICK_VEC_PTR),
        "g1_0x1f5_desc_ptr": hex(G1_PICK_DESC_PTR),
    }


def build_video_parent_event_prog(main_bytes: bytes) -> List[Tuple[int, int, int, int]]:
    raw = read_main(main_bytes, VIDEO_TEMPLATE_EVENT, VIDEO_TEMPLATE_ENTRIES * EVENT_BYTES)
    entries = list(struct.iter_unpack("<4Q", raw))
    require(len(entries) == VIDEO_TEMPLATE_ENTRIES and entries[-1] == (0x3BB, 0, 0, 0x68C),
            "Video last row event program terminal differs")
    out = []
    hits = 0
    for ev, cb, gd, tgt in entries:
        if ev in (0x286, 0x28B, 0x29F, 0x2AE) and tgt == VIDEO_TEMPLATE_TARGET:
            require(cb == 0x403B1BA8, f"Unexpected video activation cb {cb:#x}")
            tgt = SQ_CHILD_PAGE
            hits += 1
        out.append((ev, cb, gd, tgt))
    require(hits == 4, f"Expected 4 activation entries in Video last row, got {hits}")
    return out


def build_sq_child_layout(main_bytes: bytes) -> List[List[int]]:
    def res(i: int) -> List[int]:
        return list(unpack("17I", read_main(main_bytes, CHILD_LAYOUT_BASE + i * 68, 68)))
    # Cloned from Video Shooting Menu subpage Page 0x14E (sidebar-preserving x=76..720)
    r0 = res(0)
    title = res(1)
    back_icon = res(2)
    status = res(1)
    title[0] = SQ_TITLE_TEXT
    title[6:10] = [82 | (8 << 16), 390 | (48 << 16)] * 2
    title[14] = 0x1400
    status[0] = SQ_EMPTY_TEXT
    status[6:10] = [394 | (8 << 16), 580 | (48 << 16)] * 2
    status[14] = 0x1405
    help_icon = list(unpack("17I", read_main(main_bytes, 0x43D595C8 + 2 * 68, 68)))
    require(help_icon[0] == 0x3D2 and help_icon[14] == 0x8E, "Setup help icon changed")
    help_icon[6:10] = [597 | (8 << 16), 637 | (48 << 16)] * 2
    return [r0, title, back_icon, status, help_icon, [0] * 17, [0] * 17]


def build_sq_child_rows(main_bytes: bytes) -> List[List[int]]:
    tpl = list(unpack("11I", read_main(main_bytes, CHILD_ROW_TEMPLATE_VA, ROW_BYTES)))
    require(tpl[4] == 0x101E00 and tpl[6] == 0x4675)
    rows = []
    for idx in range(SQ_CHILD_COUNT):
        r = tpl.copy()
        r[0] = SQ_EMPTY_TEXT
        r[1] = 0x1F54 if idx == 0 else 0x1F55 if idx <= 5 else 0x1F56 if idx < 12 else 0x1F57
        r[2] = SQ_TITLE_TEXT
        r[4] |= 65
        r[6] = SQ_CHILD_ROW_BASE + idx
        r[7] = 0x00020002
        rows.append(r)
    return rows


def build_sq_child_events(main_bytes: bytes) -> List[Tuple[int, str, int, int]]:
    raw = read_main(main_bytes, CHILD_EVENTS_TEMPLATE, 15 * EVENT_BYTES)
    trans = list(struct.iter_unpack("<4Q", raw))
    require(tuple(r[0] for r in trans) == CHILD_EVENTS)
    out = []
    for ev, cb, gd, tgt in trans:
        cb_expr = f"(ExtMenuCallback)(uintptr_t)UINT64_C({cb:#x})" if cb else "NULL"
        if ev in (0x286, 0x28B, 0x29F, 0x2AE):
            cb_expr = "sq_video_menu_activate"
            tgt = 0x68C
        elif ev in (0x285, 0x2A0, 0x306):
            cb_expr = "sq_video_menu_back_action"
            tgt = VIDEO_PAGE
        out.append((ev, cb_expr, gd, tgt))
    return out


def build_event_prog_replace(main_bytes: bytes, ev_va: int, count: int,
                             orig_cb: int, new_cb_expr: str) -> List[Tuple[int, str, int, int]]:
    raw = read_main(main_bytes, ev_va, count * EVENT_BYTES)
    entries = list(struct.iter_unpack("<4Q", raw))
    require(len(entries) == count and entries[-1][0] == 0x3BB, f"Event prog @ {ev_va:#x} terminal mismatch")
    out = []
    replaced = 0
    for ev, cb, gd, tgt in entries:
        if cb == orig_cb:
            cb_expr = new_cb_expr
            replaced += 1
        elif cb:
            cb_expr = f"(ExtMenuCallback)(uintptr_t)UINT64_C({cb:#x})"
        else:
            cb_expr = "NULL"
        out.append((ev, cb_expr, gd, tgt))
    require(replaced >= 2, f"Expected >=2 callback matches for {orig_cb:#x} at {ev_va:#x}, got {replaced}")
    return out


def build_sq_child_state_template(main_bytes: bytes) -> bytes:
    st = bytearray(read_main(main_bytes, CHILD_TEMPLATE, 96))
    struct.pack_into("<I", st, 0x00, (SQ_CHILD_PAGE << 16) | 2)
    struct.pack_into("<Q", st, 0x28, 0)
    struct.pack_into("<Q", st, 0x50, 0)
    return bytes(st)


def build_ram_init_patches(main_bytes: bytes, syms: Dict[str, int]) -> List[Dict]:
    required_syms = [
        "v71nf_video_parent_desc",
        "v71nf_sq_video_child_vector",
        "v71nf_sq_video_child_desc",
        "v71nf_sq_g2_grid_vector",
        "v71nf_sq_g2_pick_vector",
        "v71nf_sq_g2_pick_desc",
        "v71nf_sq_g1_grid_vector",
        "v71nf_sq_g1_pick_vector",
        "v71nf_sq_g1_pick_desc",
    ]
    for nm in required_syms:
        va = syms[nm]
        require(EXT_BANK_LO <= va < EXT_BANK_HI and (va & 7) == 0,
                f"{nm} VA {va:#x} out of .ext_menu bank")

    def ptr_patch(name: str, va: int, orig_val: int, sym_name: str) -> Dict:
        old = read_main(main_bytes, va, 8)
        require(old == struct.pack("<Q", orig_val), f"{name} preimage mismatch at {va:#x}")
        return {
            "name": name,
            "va": hex(va),
            "file_offset": hex(ram_to_file(va)),
            "bytes": 8,
            "symbol": sym_name,
            "old_hex": old.hex(),
            "new_hex": struct.pack("<Q", syms[sym_name]).hex(),
        }

    st_old = read_main(main_bytes, SQ_CHILD_STATE, 96)
    require(st_old == bytes(96), "Page 0x551 state preimage mismatch")
    st = bytearray(build_sq_child_state_template(main_bytes))
    struct.pack_into("<Q", st, 0x28, syms["v71nf_sq_video_child_vector"])
    struct.pack_into("<Q", st, 0x50, syms["v71nf_sq_video_child_desc"])

    return [
        ptr_patch("video_menu_0x0fe_parent_desc_ptr", VIDEO_DESC_PTR, VIDEO_ORIG_DESC, "v71nf_video_parent_desc"),
        {
            "name": "video_sq_child_page_0x551_state",
            "va": hex(SQ_CHILD_STATE),
            "file_offset": hex(ram_to_file(SQ_CHILD_STATE)),
            "bytes": 96,
            "symbols": {
                "offset_0x28": "v71nf_sq_video_child_vector",
                "offset_0x50": "v71nf_sq_video_child_desc",
            },
            "old_hex": st_old.hex(),
            "new_hex": bytes(st).hex(),
        },
        ptr_patch("g2_grid_0x1f6_vec_ptr",  G2_GRID_VEC_PTR,  G2_GRID_ORIG_VEC,  "v71nf_sq_g2_grid_vector"),
        ptr_patch("g2_pick_0x235_vec_ptr",  G2_PICK_VEC_PTR,  G2_PICK_ORIG_VEC,  "v71nf_sq_g2_pick_vector"),
        ptr_patch("g2_pick_0x235_desc_ptr", G2_PICK_DESC_PTR, G2_PICK_ORIG_DESC, "v71nf_sq_g2_pick_desc"),
        ptr_patch("g1_grid_0x1f4_vec_ptr",  G1_GRID_VEC_PTR,  G1_GRID_ORIG_VEC,  "v71nf_sq_g1_grid_vector"),
        ptr_patch("g1_pick_0x1f5_vec_ptr",  G1_PICK_VEC_PTR,  G1_PICK_ORIG_VEC,  "v71nf_sq_g1_pick_vector"),
        ptr_patch("g1_pick_0x1f5_desc_ptr", G1_PICK_DESC_PTR, G1_PICK_ORIG_DESC, "v71nf_sq_g1_pick_desc"),
    ]


def fmt_bytes(b: bytes, indent: str = "        ") -> str:
    return ",\n".join(indent + ", ".join(f"0x{x:02x}u" for x in b[i:i + 12]) for i in range(0, len(b), 12))


def emit_event_array(L: List[str], sym: str, entries: List[Tuple[int, str, int, int]]) -> None:
    L.append(f"static const ExtMenuEventEntry {sym}[{len(entries)}] = {{")
    for ev, cb_expr, gd, tgt in entries:
        L.append(f"    {{ UINT64_C({ev:#x}), {cb_expr}, UINT64_C({gd:#x}), UINT64_C({tgt:#x}) }},")
    L.append("};\n")


def generate_c(main_bytes: bytes) -> str:
    rows, events, count = video_source(main_bytes)
    vorig = read_main(main_bytes, VIDEO_ORIG_DESC, 80)
    vvp = unpack("4h", vorig, 0x22)
    vtail = vorig[0x2A:0x50]
    vrows_raw = read_main(main_bytes, rows, count * ROW_BYTES)
    vevs_raw = read_main(main_bytes, events, count * 8)
    vrows = [list(unpack("11I", vrows_raw, i * ROW_BYTES)) for i in range(count)]
    sq_row = list(vrows[-1])  # Clean submenu row template (0x3140)
    sq_row[0] = SQ_TITLE_TEXT
    sq_row[1] = SQ_HELP_TEXT
    sq_row[2] = SQ_TITLE_TEXT
    sq_row[6] = SQ_VIDEO_ITEM
    vrows.append(sq_row)
    vevs = list(unpack(f"{count}Q", vevs_raw, 0))
    vprog = build_video_parent_event_prog(main_bytes)

    # 2. Video S&Q Child Page 0x551
    cdesc_raw = read_main(main_bytes, CHILD_DESC_TEMPLATE_VA, 80)
    cpad0 = unpack("I", cdesc_raw, 4)[0]
    ctail = cdesc_raw[0x2A:0x50]
    clayout = build_sq_child_layout(main_bytes)
    crows = build_sq_child_rows(main_bytes)
    cevts = build_sq_child_events(main_bytes)

    # 3. g2 Grid (0x1F6) & Picker (0x235, 94 -> 95 rows)
    g2_grid_vec = list(unpack("5Q", read_main(main_bytes, G2_GRID_ORIG_VEC, 40)))
    g2_pick_vec = list(unpack("5Q", read_main(main_bytes, G2_PICK_ORIG_VEC, 40)))
    g2_desc = read_main(main_bytes, G2_PICK_ORIG_DESC, 80)
    g2_flags, g2_pad0 = unpack("II", g2_desc, 0)
    g2_vp = unpack("4h", g2_desc, 0x22)
    g2_tail = g2_desc[0x2A:0x50]
    g2_rows_raw = read_main(main_bytes, G2_PICK_ORIG_ROWS, G2_PICK_ORIG_COUNT * ROW_BYTES)
    g2_evs_raw = read_main(main_bytes, G2_PICK_ORIG_EVENTS, G2_PICK_ORIG_COUNT * 8)
    g2_rows = [list(unpack("11I", g2_rows_raw, i * ROW_BYTES)) for i in range(G2_PICK_ORIG_COUNT)]
    g2_row94 = list(g2_rows[G2_PICK_NONE_ROW])  # Clone clean leaf picker row style (0xd)
    g2_row94[0] = SQ_TITLE_TEXT
    g2_row94[1] = SQ_HELP_TEXT
    g2_row94[2] = SQ_TITLE_TEXT
    g2_row94[5] = SQ_MENU_ICON_BMP
    g2_row94[6] = G2_PICK_SQ_ITEM
    g2_rows.append(g2_row94)
    g2_evs = list(unpack(f"{G2_PICK_ORIG_COUNT}Q", g2_evs_raw, 0))
    g2_none_prog = build_event_prog_replace(main_bytes, G2_PICK_NONE_EV, G2_PICK_NONE_ENTRIES,
                                            0x4053DD74, "sq_g2_pick_select_none")
    g2_sq_prog = build_event_prog_replace(main_bytes, G2_PICK_NONE_EV, G2_PICK_NONE_ENTRIES,
                                          0x4053DD74, "sq_g2_pick_select_sq")

    # 4. g1 Grid (0x1F4) & Picker (0x1F5, 39 -> 40 rows)
    g1_grid_vec = list(unpack("5Q", read_main(main_bytes, G1_GRID_ORIG_VEC, 40)))
    g1_pick_vec = list(unpack("5Q", read_main(main_bytes, G1_PICK_ORIG_VEC, 40)))
    g1_desc = read_main(main_bytes, G1_PICK_ORIG_DESC, 80)
    g1_flags, g1_pad0 = unpack("II", g1_desc, 0)
    g1_vp = unpack("4h", g1_desc, 0x22)
    g1_tail = g1_desc[0x2A:0x50]
    g1_rows_raw = read_main(main_bytes, G1_PICK_ORIG_ROWS, G1_PICK_ORIG_COUNT * ROW_BYTES)
    g1_evs_raw = read_main(main_bytes, G1_PICK_ORIG_EVENTS, G1_PICK_ORIG_COUNT * 8)
    g1_rows = [list(unpack("11I", g1_rows_raw, i * ROW_BYTES)) for i in range(G1_PICK_ORIG_COUNT)]
    g1_row39 = list(g1_rows[G1_PICK_DIS_ROW])  # Clone clean leaf picker row style (0xd000d)
    g1_row39[0] = SQ_TITLE_TEXT
    g1_row39[1] = SQ_HELP_TEXT
    g1_row39[2] = SQ_TITLE_TEXT
    g1_row39[5] = SQ_MENU_ICON_BMP
    g1_row39[6] = G1_PICK_SQ_ITEM
    g1_rows.append(g1_row39)
    g1_evs = list(unpack(f"{G1_PICK_ORIG_COUNT}Q", g1_evs_raw, 0))
    g1_dis_prog = build_event_prog_replace(main_bytes, G1_PICK_DIS_EV, G1_PICK_DIS_ENTRIES,
                                           0x4052D6AC, "sq_g1_pick_select_disable")
    g1_sq_prog = build_event_prog_replace(main_bytes, G1_PICK_DIS_EV, G1_PICK_DIS_ENTRIES,
                                          0x4052D6AC, "sq_g1_pick_select_sq")

    L = [
        "/* SPDX-License-Identifier: GPL-3.0-only */",
        "/* AUTO-GENERATED by gen_sq_native_tables.py from Stage 0.",
        " * Pure const .rodata for Native S&Q Integration (Video Menu 0x0FE/0x551 + g2 + g1).",
        " * ZERO .data, ZERO .bss, STRICT SCALAR.",
        " */",
        '#include "ext_menu.h"',
        "",
        "/* ============================================================================",
        f" * 1. Video Shooting Menu (Page 0x0FE: {count} base rows + S&Q -> Page 0x551)",
        " * ============================================================================ */",
        "static const ExtMenuRow k_video_parent_rows[] = {",
    ]
    for i, w in enumerate(vrows):
        tag = " /* Last row: Slow & Quick (0x2DE9) */" if i == count else f" /* Stock Video Row {i} */"
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + " } }," + tag)
    L.append("};\n")

    L.append(f"static const ExtMenuEventEntry k_video_parent_sq_prog[{len(vprog)}] = {{")
    for ev, cb, gd, tgt in vprog:
        cb_s = f"(ExtMenuCallback)(uintptr_t)UINT64_C({cb:#x})" if cb else "NULL"
        L.append(f"    {{ UINT64_C({ev:#x}), {cb_s}, UINT64_C({gd:#x}), UINT64_C({tgt:#x}) }},")
    L.append("};\n")

    L.append("static const void *const k_video_parent_events[] = {")
    for i, ptr in enumerate(vevs):
        L.append(f"    (const void *)(uintptr_t)UINT64_C({ptr:#x}), /* Stock Video Row {i} */")
    L.append("    &k_video_parent_sq_prog[0] /* Last row: Slow & Quick */")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_video_parent_desc = {")
    L.append("    .flags    = 0x80001003u,")
    L.append(f"    .pad0     = {unpack('I', vorig, 4)[0]:#x}u,")
    L.append(f"    .layout   = (const void *)(uintptr_t)UINT64_C({VIDEO_ORIG_LAYOUT:#x}),")
    L.append("    .rows     = &k_video_parent_rows[0],")
    L.append("    .events   = &k_video_parent_events[0],")
    L.append("    .count    = sizeof(k_video_parent_rows) / sizeof(k_video_parent_rows[0]),")
    L.append(f"    .viewport = {{ {vvp[0]}, {vvp[1]}, {vvp[2]}, {vvp[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(vtail) + "\n    }")
    L.append("};\n")

    L.append("/* ============================================================================")
    L.append(" * 2. Video S&Q Child Page (Page 0x551: 13 rows 0x3000..0x300C)")
    L.append(" * ============================================================================ */")
    L.append("static const uint32_t k_sq_video_child_layout[7][17] = {")
    for r in clayout:
        L.append("    { " + ", ".join(f"0x{x:08x}u" for x in r) + " },")
    L.append("};\n")

    L.append("static const ExtMenuRow k_sq_video_child_rows[Z8_SQ_VIDEO_CHILD_ROWS] = {")
    for i, w in enumerate(crows):
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + f" }} }}, /* 0x{SQ_CHILD_ROW_BASE + i:04x} */")
    L.append("};\n")

    emit_event_array(L, "k_sq_video_child_event_table", cevts)

    L.append("static const void *const k_sq_video_child_events[Z8_SQ_VIDEO_CHILD_ROWS] = {")
    for _ in range(SQ_CHILD_COUNT):
        L.append("    &k_sq_video_child_event_table[0],")
    L.append("};\n")

    L.append("const ExtMenuCallback v71nf_sq_video_child_vector[5] = {")
    L.append("    sq_video_menu_entry,")
    L.append("    sq_video_menu_exit,")
    L.append("    (ExtMenuCallback)(uintptr_t)UINT64_C(0x403b2210),")
    L.append("    NULL,")
    L.append("    sq_video_menu_refresh")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_sq_video_child_desc = {")
    L.append("    .flags    = 0x80001008u,")
    L.append(f"    .pad0     = {cpad0:#x}u,")
    L.append("    .layout   = &k_sq_video_child_layout[0][0],")
    L.append("    .rows     = &k_sq_video_child_rows[0],")
    L.append("    .events   = &k_sq_video_child_events[0],")
    L.append("    .count    = Z8_SQ_VIDEO_CHILD_ROWS,")
    L.append(f"    .viewport = {{ {SQ_CHILD_VIEWPORT[0]}, {SQ_CHILD_VIEWPORT[1]}, {SQ_CHILD_VIEWPORT[2]}, {SQ_CHILD_VIEWPORT[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(ctail) + "\n    }")
    L.append("};\n")

    L.append("/* ============================================================================")
    L.append(" * 3. Native g2 Custom Controls (Page 0x1F6 + Page 0x235 Row 94 S&Q)")
    L.append(" * ============================================================================ */")
    L.append("const ExtMenuCallback v71nf_sq_g2_grid_vector[5] = {")
    L.append("    sq_g2_entry,")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_grid_vec[1]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_grid_vec[2]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_grid_vec[3]:#x}),")
    L.append("    sq_g2_refresh")
    L.append("};\n")

    L.append("const ExtMenuCallback v71nf_sq_g2_pick_vector[5] = {")
    L.append("    sq_g2_pick_entry,")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_pick_vec[1]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_pick_vec[2]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_pick_vec[3]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g2_pick_vec[4]:#x})")
    L.append("};\n")

    L.append("static const ExtMenuRow k_sq_g2_pick_rows[Z8_SQ_G2_PICK_ROWS] = {")
    for i, w in enumerate(g2_rows):
        tag = " /* Row 94: S&Q (0x3010) */" if i == 94 else f" /* Stock g2 Row {i} */"
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + " } }," + tag)
    L.append("};\n")

    emit_event_array(L, "k_sq_g2_pick_none_prog", g2_none_prog)
    emit_event_array(L, "k_sq_g2_pick_sq_prog", g2_sq_prog)

    L.append("static const void *const k_sq_g2_pick_events[Z8_SQ_G2_PICK_ROWS] = {")
    for i, ptr in enumerate(g2_evs):
        if i == G2_PICK_NONE_ROW:
            L.append("    &k_sq_g2_pick_none_prog[0], /* Row 93: None (clears S&Q bit) */")
        else:
            L.append(f"    (const void *)(uintptr_t)UINT64_C({ptr:#x}), /* Stock g2 Row {i} */")
    L.append("    &k_sq_g2_pick_sq_prog[0] /* Row 94: Slow & Quick (S&Q) */")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_sq_g2_pick_desc = {")
    L.append(f"    .flags    = {g2_flags:#x}u,")
    L.append(f"    .pad0     = {g2_pad0:#x}u,")
    L.append(f"    .layout   = (const void *)(uintptr_t)UINT64_C({G2_PICK_ORIG_LAYOUT:#x}),")
    L.append("    .rows     = &k_sq_g2_pick_rows[0],")
    L.append("    .events   = &k_sq_g2_pick_events[0],")
    L.append("    .count    = Z8_SQ_G2_PICK_ROWS,")
    L.append(f"    .viewport = {{ {g2_vp[0]}, {g2_vp[1]}, {g2_vp[2]}, {g2_vp[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(g2_tail) + "\n    }")
    L.append("};\n")

    L.append("/* ============================================================================")
    L.append(" * 4. Native g1 Custom i-Menu (Page 0x1F4 + Page 0x1F5 Row 39 S&Q)")
    L.append(" * ============================================================================ */")
    L.append("const ExtMenuCallback v71nf_sq_g1_grid_vector[5] = {")
    L.append("    sq_g1_grid_entry,")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_grid_vec[1]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_grid_vec[2]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_grid_vec[3]:#x}),")
    L.append("    sq_g1_grid_refresh")
    L.append("};\n")

    L.append("const ExtMenuCallback v71nf_sq_g1_pick_vector[5] = {")
    L.append("    sq_g1_pick_entry,")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_pick_vec[1]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_pick_vec[2]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_pick_vec[3]:#x}),")
    L.append(f"    (ExtMenuCallback)(uintptr_t)UINT64_C({g1_pick_vec[4]:#x})")
    L.append("};\n")

    L.append("static const ExtMenuRow k_sq_g1_pick_rows[Z8_SQ_G1_PICK_ROWS] = {")
    for i, w in enumerate(g1_rows):
        tag = " /* Row 39: S&Q (0x3011) */" if i == 39 else f" /* Stock g1 Row {i} */"
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + " } }," + tag)
    L.append("};\n")

    emit_event_array(L, "k_sq_g1_pick_dis_prog", g1_dis_prog)
    emit_event_array(L, "k_sq_g1_pick_sq_prog", g1_sq_prog)

    L.append("static const void *const k_sq_g1_pick_events[Z8_SQ_G1_PICK_ROWS] = {")
    for i, ptr in enumerate(g1_evs):
        if i == G1_PICK_DIS_ROW:
            L.append("    &k_sq_g1_pick_dis_prog[0], /* Row 31: Disable (clears S&Q bit) */")
        else:
            L.append(f"    (const void *)(uintptr_t)UINT64_C({ptr:#x}), /* Stock g1 Row {i} */")
    L.append("    &k_sq_g1_pick_sq_prog[0] /* Row 39: Slow & Quick (S&Q) */")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_sq_g1_pick_desc = {")
    L.append(f"    .flags    = {g1_flags:#x}u,")
    L.append(f"    .pad0     = {g1_pad0:#x}u,")
    L.append(f"    .layout   = (const void *)(uintptr_t)UINT64_C({G1_PICK_ORIG_LAYOUT:#x}),")
    L.append("    .rows     = &k_sq_g1_pick_rows[0],")
    L.append("    .events   = &k_sq_g1_pick_events[0],")
    L.append("    .count    = Z8_SQ_G1_PICK_ROWS,")
    L.append(f"    .viewport = {{ {g1_vp[0]}, {g1_vp[1]}, {g1_vp[2]}, {g1_vp[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(g1_tail) + "\n    }")
    L.append("};\n")

    return "\n".join(L)


def generate(stage0: Path, ui_c: Path, cjk1: Path, cjk2: Path, out_c: Path, out_json: Path) -> Dict:
    mb = stage0.read_bytes()
    pre = verify_preimages(mb)
    glyphs = audit_stage3_cjk_glyphs(mb, ui_c.read_text(encoding="utf-8"), cjk1, cjk2)
    c_src = generate_c(mb)
    out_c.write_text(c_src, encoding="utf-8")
    receipt = {
        "schema": "v71nf.sq_native_tables/v1",
        "preimages": pre,
        "cjk_glyph_audit": glyphs,
        "generated_c_sha256": sha256_hex(c_src.encode("utf-8")),
    }
    out_json.write_text(json.dumps(receipt, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return receipt


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stage0", type=Path, default=DEFAULT_STAGE0)
    ap.add_argument("--ui-c", type=Path, default=DEFAULT_UI_C)
    ap.add_argument("--cjk1", type=Path, default=DEFAULT_CJK1)
    ap.add_argument("--cjk2", type=Path, default=DEFAULT_CJK2)
    ap.add_argument("--out-c", type=Path, default=DEFAULT_OUT_C)
    ap.add_argument("--out-json", type=Path, default=DEFAULT_OUT_JSON)
    a = ap.parse_args()
    r = generate(a.stage0, a.ui_c, a.cjk1, a.cjk2, a.out_c, a.out_json)
    print(json.dumps(r, indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
