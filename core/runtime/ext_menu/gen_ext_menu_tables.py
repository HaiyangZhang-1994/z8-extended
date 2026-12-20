#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Static RO Pure-EL1 Setup Menu Table Generator (Row 0 -> Page 0x5D5).

Clones Nikon Z8 C3.11 Setup Menu (Page 0x297, count=44 -> count=45):
  - Row 0: "Z8 Extensions / Z8 扩展设置" (item_id 0x2DE8, text 0x1F50/0x1F51 -> Child Page 0x5D5)
  - Rows 1..44: All 44 stock Setup Menu rows preserved verbatim (exact item_ids & event programs!)
  - Child Page 0x5D5 @ 0xA02917CA0 (14 rows, item_ids 0x4820..0x482D, back -> Page 0x297)

Also audits 100% of zh-CN, zh-TW, and JA LABEL4(...) strings in `ext_menu_ui.c` against
our Stage 3 CJK font set (`Font[2]/Font[0]/Font[13] + Font[18] + cjk_ext_1 + cjk_ext_2`),
requiring 0 missing glyphs!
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
DEFAULT_UI_C = HERE / "ext_menu_ui.c"
DEFAULT_CJK1 = V71 / "work/font-zh/fonts/cjk_ext_1.hif"
DEFAULT_CJK2 = V71 / "work/font-zh/fonts/cjk_ext_2.hif"
DEFAULT_OUT_C = HERE / "ext_menu_ro_tables.c"
DEFAULT_OUT_JSON = HERE / "ext_menu_tables.json"

BASE = 0x40160000
INIT_FILE = 0x4B13000
INIT_RAM = 0xA02808000
INIT_BYTES = 0x2AD000

EXT_BANK_LO = 0x401B0000
EXT_BANK_HI = 0x401E2000

PAGE_ROOT = 0xA028F4CC0
SETUP_PAGE = 0x297
SETUP_PAGE_VA = PAGE_ROOT + SETUP_PAGE * 96          # 0xA02904560
SETUP_DESC_PTR = SETUP_PAGE_VA + 0x50                # 0xA029045B0
SETUP_DESC_PTR_FILE = INIT_FILE + (SETUP_DESC_PTR - INIT_RAM)  # 0x4C0F5B0
SETUP_ORIG_DESC = 0xA028CA040
SETUP_ORIG_DESC_SHA256 = "c09827e9a52036c44153594d615567994beed3951321e982a0d5c9c6cdcd1ef6"
SETUP_ORIG_LAYOUT = 0x43D595C8
SETUP_ORIG_ROWS = 0x43D596D8
SETUP_ORIG_EVENTS = 0x43D59E68
SETUP_ORIG_COUNT = 44
SETUP_TEMPLATE_EVENT = 0x43D745C0                    # Row 0 (59 entries -> 0x298)
SETUP_TEMPLATE_ENTRIES = 59
SETUP_ACTIVATIONS = {5: 0x286, 6: 0x28B, 9: 0x29F, 11: 0x2AE}

EXT_PARENT_ITEM = 0x2DE8
EXT_TITLE_TEXT = 0x1F50
EXT_HELP_TEXT = 0x1F51
EXT_EMPTY_TEXT = 0x1F52
EXT_ROW_HELP = 0x1F53
EXT_PAGE = 0x5D5
EXT_STATE = 0xA02917CA0                              # Page 0x5D5 (96 B zero in stock/Stage 0)
EXT_STATE_FILE = INIT_FILE + (EXT_STATE - INIT_RAM)  # 0x4C22CA0

ROW_BYTES = 0x2C
EVENT_BYTES = 0x20

CHILD_TEMPLATE = 0xA028F5800
CHILD_EVENTS_TEMPLATE = 0x43BFF8E8
CHILD_EVENTS = (
    0x27E, 0x27F, 0x283, 0x284, 0x285, 0x286, 0x28B, 0x29D,
    0x29E, 0x29F, 0x2A0, 0x2AE, 0x281, 0x306, 0x3BB,
)
CHILD_DESC_TEMPLATE_FILE = 0x4BD51D0          # Setup subpage Page 0x29c (sidebar-preserving!)
CHILD_LAYOUT_BASE = 0x43D5A738                # Page 0x29c layout: header x=76..720 + back icon
CHILD_ROW_TEMPLATE_VA = 0x43F1F704
EXT_CHILD_COUNT = 14
EXT_VIEWPORT = (76, 58, 708, 480)             # Leaves x=0..75 Nikon left category sidebar intact!
EXT_ROW_BASE_ITEM = 0x4820

FONT_PTR_TABLE = 0x42DEC310
FONT_SIZE_TABLE = 0x42DEC3D0


def require(cond: bool, msg: str = "check failed") -> None:
    if not cond:
        raise ValueError(msg)


def sha256_hex(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def unpack(fmt: str, data: bytes, off: int = 0):
    return struct.unpack_from("<" + fmt, data, off)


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
    require(len(quads) == total and len(quads) >= 40,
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


def verify_preimages(main_bytes: bytes) -> Dict:
    ptr = read_main(main_bytes, SETUP_DESC_PTR, 8)
    require(ptr == struct.pack("<Q", SETUP_ORIG_DESC),
            f"SETUP_DESC_PTR mismatch: {ptr.hex()}")
    ext_st = read_main(main_bytes, EXT_STATE, 96)
    require(ext_st == bytes(96), f"EXT_STATE {EXT_STATE:#x} not zero")
    require(PAGE_ROOT + EXT_PAGE * 96 == EXT_STATE)

    desc = read_main(main_bytes, SETUP_ORIG_DESC, 80)
    require(sha256_hex(desc) == SETUP_ORIG_DESC_SHA256, "Setup desc SHA-256 differs")
    require(unpack("I", desc, 0)[0] == 0x80001002 and
            unpack("3QH", desc, 8) == (SETUP_ORIG_LAYOUT, SETUP_ORIG_ROWS, SETUP_ORIG_EVENTS, SETUP_ORIG_COUNT))

    bank = read_main(main_bytes, EXT_BANK_LO, EXT_BANK_HI - EXT_BANK_LO)
    require(not any(bank), f"Ext bank {EXT_BANK_LO:#x}..{EXT_BANK_HI:#x} not zero!")
    return {
        "setup_desc_ptr_va": hex(SETUP_DESC_PTR),
        "setup_desc_ptr_file": hex(SETUP_DESC_PTR_FILE),
        "ext_state_va": hex(EXT_STATE),
        "ext_state_file": hex(EXT_STATE_FILE),
        "ext_bank_zero_verified": True,
    }


def build_parent_event_program(main_bytes: bytes) -> List[Tuple[int, int, int, int]]:
    raw = read_main(main_bytes, SETUP_TEMPLATE_EVENT, SETUP_TEMPLATE_ENTRIES * EVENT_BYTES)
    entries = list(struct.iter_unpack("<4Q", raw))
    require(len(entries) == SETUP_TEMPLATE_ENTRIES and entries[-1] == (0x3BB, 0, 0, 0x68C))
    out = []
    for idx, (ev, cb, guard, tgt) in enumerate(entries):
        if idx in SETUP_ACTIVATIONS:
            exp_ev = SETUP_ACTIVATIONS[idx]
            exp_gd = 0x403B1C64 if idx == 9 else 0
            require((ev, cb, guard, tgt) == (exp_ev, 0x403B1BA8, exp_gd, 0x298),
                    f"Setup Row 0 activation[{idx}] differs: {(ev, cb, guard, tgt)}")
            tgt = EXT_PAGE
        out.append((ev, cb, guard, tgt))
    return out


def build_child_layout(main_bytes: bytes) -> List[List[int]]:
    def res(i: int) -> List[int]:
        return list(unpack("17I", read_main(main_bytes, CHILD_LAYOUT_BASE + i * 68, 68)))
    # Native Setup subpage (Page 0x29c) chrome:
    #   r0: header bar (76, 0, 720, 56) -> preserves Nikon left category sidebar x=0..75!
    #   title: (82, 8, 324, 48)
    #   back_icon: stock Nikon touch back arrow (653, 4, 717, 52), id=0x6
    #   status: (330, 8, 580, 48), id=0x1405, followed by the native help icon
    #   No full-width bottom bar covering x=0..75 and no empty placeholder glyphs.
    r0 = res(0)
    title = res(1)
    back_icon = res(2)
    status = res(1)
    title[0] = EXT_TITLE_TEXT
    title[6:10] = [82 | (8 << 16), 324 | (48 << 16)] * 2
    title[14] = 0x1400
    status[0] = EXT_EMPTY_TEXT
    status[6:10] = [330 | (8 << 16), 580 | (48 << 16)] * 2
    status[14] = 0x1405
    help_icon = list(unpack("17I", read_main(main_bytes, SETUP_ORIG_LAYOUT + 2 * 68, 68)))
    require(help_icon[0] == 0x3D2 and help_icon[14] == 0x8E, "Setup help icon changed")
    help_icon[6:10] = [597 | (8 << 16), 637 | (48 << 16)] * 2
    return [r0, title, back_icon, status, help_icon, [0] * 17, [0] * 17]


def build_child_rows(main_bytes: bytes) -> List[List[int]]:
    tpl = list(unpack("11I", read_main(main_bytes, CHILD_ROW_TEMPLATE_VA, ROW_BYTES)))
    require(tpl[4] == 0x101E00 and tpl[6] == 0x4675)
    rows = []
    for idx in range(EXT_CHILD_COUNT):
        r = tpl.copy()
        r[0] = EXT_EMPTY_TEXT
        r[1] = EXT_ROW_HELP
        r[2] = EXT_TITLE_TEXT
        r[4] |= 65
        r[6] = EXT_ROW_BASE_ITEM + idx
        # Use stock Setup subpage (Page 0x29c) Style 0x02 (632x56, text pos=(6,8) size=602x40)
        # instead of Style 0x5c (text pos=(124,8) which reserved a 124px left icon column!).
        r[7] = 0x00020002
        rows.append(r)
    return rows


def build_child_events(main_bytes: bytes) -> List[Tuple[int, str, int, int]]:
    raw = read_main(main_bytes, CHILD_EVENTS_TEMPLATE, 15 * EVENT_BYTES)
    trans = list(struct.iter_unpack("<4Q", raw))
    require(tuple(r[0] for r in trans) == CHILD_EVENTS)
    out = []
    for ev, cb, guard, tgt in trans:
        cb_expr = f"(ExtMenuCallback)(uintptr_t)UINT64_C({cb:#x})" if cb else "NULL"
        if ev in SETUP_ACTIVATIONS.values():
            cb_expr = "ext_menu_activate"
            tgt = 0x68C
        elif ev in (0x285, 0x2A0, 0x306):
            cb_expr = "ext_menu_back_action"
            tgt = SETUP_PAGE
        elif ev == 0x3BB:
            out.append((0x2B0, "ext_menu_help_action", 0x403B1D0C, 0x7))
        out.append((ev, cb_expr, guard, tgt))
    return out


def build_child_state_template(main_bytes: bytes) -> bytes:
    st = bytearray(read_main(main_bytes, CHILD_TEMPLATE, 96))
    struct.pack_into("<I", st, 0x00, (EXT_PAGE << 16) | 2)
    struct.pack_into("<Q", st, 0x28, 0)
    struct.pack_into("<Q", st, 0x50, 0)
    return bytes(st)


def build_ram_init_patches(main_bytes: bytes, parent_desc_va: int,
                           ext_vector_va: int, ext_desc_va: int) -> List[Dict]:
    for nm, va in [("parent_desc", parent_desc_va), ("ext_vector", ext_vector_va), ("ext_desc", ext_desc_va)]:
        require(EXT_BANK_LO <= va < EXT_BANK_HI and (va & 7) == 0, f"{nm} VA {va:#x} out of ext bank")

    p1_old = read_main(main_bytes, SETUP_DESC_PTR, 8)
    require(p1_old == struct.pack("<Q", SETUP_ORIG_DESC), "SETUP_DESC_PTR preimage mismatch")
    p1_new = struct.pack("<Q", parent_desc_va)

    p2_old = read_main(main_bytes, EXT_STATE, 96)
    require(p2_old == bytes(96), "EXT_STATE preimage mismatch")
    st = bytearray(build_child_state_template(main_bytes))
    struct.pack_into("<Q", st, 0x28, ext_vector_va)
    struct.pack_into("<Q", st, 0x50, ext_desc_va)
    p2_new = bytes(st)

    return [
        {
            "name": "setup_menu_0x297_parent_desc_ptr",
            "va": hex(SETUP_DESC_PTR),
            "file_offset": hex(SETUP_DESC_PTR_FILE),
            "bytes": 8,
            "symbol": "v71nf_setup_parent_desc",
            "old_hex": p1_old.hex(),
            "new_hex": p1_new.hex(),
        },
        {
            "name": "setup_ext_child_page_0x5d5_state",
            "va": hex(EXT_STATE),
            "file_offset": hex(EXT_STATE_FILE),
            "bytes": 96,
            "symbols": {
                "offset_0x28": "v71nf_ext_child_vector",
                "offset_0x50": "v71nf_ext_child_desc",
            },
            "old_hex": p2_old.hex(),
            "new_hex": p2_new.hex(),
        },
    ]


def fmt_bytes(b: bytes, indent: str = "        ") -> str:
    return ",\n".join(indent + ", ".join(f"0x{x:02x}u" for x in b[i:i + 12]) for i in range(0, len(b), 12))


def generate_c(main_bytes: bytes) -> str:
    setup_orig = read_main(main_bytes, SETUP_ORIG_DESC, 80)
    vp = unpack("4h", setup_orig, 0x22)
    tail = setup_orig[0x2A:0x50]

    rows44_raw = read_main(main_bytes, SETUP_ORIG_ROWS, SETUP_ORIG_COUNT * ROW_BYTES)
    evts44_raw = read_main(main_bytes, SETUP_ORIG_EVENTS, SETUP_ORIG_COUNT * 8)

    stock_rows = [list(unpack("11I", rows44_raw, i * ROW_BYTES)) for i in range(SETUP_ORIG_COUNT)]
    # Row 0: Z8 Extensions (0x2DE8 -> Page 0x5D5), cloned from clean submenu row template
    row0 = list(stock_rows[0])
    row0[0] = EXT_TITLE_TEXT
    row0[1] = EXT_HELP_TEXT
    row0[2] = EXT_TITLE_TEXT
    row0[6] = EXT_PARENT_ITEM
    parent_rows = [row0] + stock_rows
    require(len(parent_rows) == 45)

    stock_evts = list(unpack(f"{SETUP_ORIG_COUNT}Q", evts44_raw, 0))
    parent_prog = build_parent_event_program(main_bytes)

    child_desc_raw = main_bytes[CHILD_DESC_TEMPLATE_FILE:CHILD_DESC_TEMPLATE_FILE + 80]
    child_pad0 = unpack("I", child_desc_raw, 4)[0]
    child_tail = child_desc_raw[0x2A:0x50]

    child_layout = build_child_layout(main_bytes)
    child_rows = build_child_rows(main_bytes)
    child_evts = build_child_events(main_bytes)

    L = [
        "/* SPDX-License-Identifier: GPL-3.0-only */",
        "/* AUTO-GENERATED by work/ext_menu/gen_ext_menu_tables.py from final/stage0-base.main.",
        " * Pure const .rodata for Pure-EL1 Setup Menu Row 0 (0x2DE8 -> Page 0x5D5).",
        " * ZERO .data, ZERO .bss, STRICT SCALAR.",
        " */",
        '#include "ext_menu.h"',
        "",
        "const ExtMenuRow v71nf_setup_parent_rows[EXT_PARENT_ROW_COUNT] = {",
    ]
    for i, w in enumerate(parent_rows):
        tag = " /* Row 0: Z8 Extensions (0x2DE8) */" if i == 0 else f" /* Stock Setup Row {i - 1} */"
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + " } }," + tag)
    L.append("};\n")

    L.append("const ExtMenuEventEntry v71nf_setup_parent_ext_event_prog[59] = {")
    for ev, cb, gd, tgt in parent_prog:
        cb_s = f"(ExtMenuCallback)(uintptr_t)UINT64_C({cb:#x})" if cb else "NULL"
        L.append(f"    {{ UINT64_C({ev:#x}), {cb_s}, UINT64_C({gd:#x}), UINT64_C({tgt:#x}) }},")
    L.append("};\n")

    L.append("const void *const v71nf_setup_parent_events[EXT_PARENT_ROW_COUNT] = {")
    L.append("    &v71nf_setup_parent_ext_event_prog[0], /* Row 0: Z8 Extensions */")
    for i, ptr in enumerate(stock_evts):
        L.append(f"    (const void *)(uintptr_t)UINT64_C({ptr:#x}), /* Stock Setup Row {i} */")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_setup_parent_desc = {")
    L.append("    .flags    = 0x80001002u,")
    L.append(f"    .pad0     = {unpack('I', setup_orig, 4)[0]:#x}u,")
    L.append(f"    .layout   = (const void *)(uintptr_t)UINT64_C({SETUP_ORIG_LAYOUT:#x}),")
    L.append("    .rows     = &v71nf_setup_parent_rows[0],")
    L.append("    .events   = &v71nf_setup_parent_events[0],")
    L.append("    .count    = EXT_PARENT_ROW_COUNT,")
    L.append(f"    .viewport = {{ {vp[0]}, {vp[1]}, {vp[2]}, {vp[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(tail) + "\n    }")
    L.append("};\n")

    L.append("const uint32_t v71nf_ext_child_layout[7][17] = {")
    for r in child_layout:
        L.append("    { " + ", ".join(f"0x{x:08x}u" for x in r) + " },")
    L.append("};\n")

    L.append("const ExtMenuRow v71nf_ext_child_rows[EXT_CHILD_ROWS] = {")
    for i, w in enumerate(child_rows):
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + f" }} }}, /* 0x{EXT_ROW_BASE_ITEM + i:04x} */")
    L.append("};\n")

    L.append("const ExtMenuEventEntry v71nf_ext_child_event_table[16] = {")
    for ev, cb_expr, gd, tgt in child_evts:
        L.append(f"    {{ UINT64_C({ev:#x}), {cb_expr}, UINT64_C({gd:#x}), UINT64_C({tgt:#x}) }},")
    L.append("};\n")

    L.append("const void *const v71nf_ext_child_events[EXT_CHILD_ROWS] = {")
    for _ in range(EXT_CHILD_COUNT):
        L.append("    &v71nf_ext_child_event_table[0],")
    L.append("};\n")

    L.append("const ExtMenuCallback v71nf_ext_child_vector[5] = {")
    L.append("    ext_menu_entry,")
    L.append("    ext_menu_exit,")
    L.append("    (ExtMenuCallback)(uintptr_t)UINT64_C(0x403b2210),")
    L.append("    NULL,")
    L.append("    ext_menu_refresh")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_ext_child_desc = {")
    L.append("    .flags    = 0x80001008u,")
    L.append(f"    .pad0     = {child_pad0:#x}u,")
    L.append("    .layout   = &v71nf_ext_child_layout[0][0],")
    L.append("    .rows     = &v71nf_ext_child_rows[0],")
    L.append("    .events   = &v71nf_ext_child_events[0],")
    L.append("    .count    = EXT_CHILD_ROWS,")
    L.append(f"    .viewport = {{ {EXT_VIEWPORT[0]}, {EXT_VIEWPORT[1]}, {EXT_VIEWPORT[2]}, {EXT_VIEWPORT[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(child_tail) + "\n    }")
    L.append("};\n")
    return "\n".join(L)


def generate(stage0: Path, ui_c: Path, cjk1: Path, cjk2: Path, out_c: Path, out_json: Path) -> Dict:
    mb = stage0.read_bytes()
    pre = verify_preimages(mb)
    source = ui_c.read_text(encoding="utf-8")
    help_rows = ui_c.with_name("ext_help.inc").read_text(encoding="utf-8")
    source += "\n" + re.sub(r"HELP\(\w+, ", "LABEL4(", help_rows)
    glyphs = audit_stage3_cjk_glyphs(mb, source, cjk1, cjk2)
    c_src = generate_c(mb)
    out_c.write_text(c_src, encoding="utf-8")
    receipt = {
        "schema": "v71nf.ext_menu_tables/v1",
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
