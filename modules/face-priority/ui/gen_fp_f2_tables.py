#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Static RO Pure-EL1 Native Photo f2 Custom Controls Table Generator.

Generates pure-const `.rodata.fp_f2` tables (`fp_f2_ro_tables.c`) for Bank 29
`.fp_f2_menu` (`0x40B6B000..0x40B70000`, 20 KiB) + JSON receipt
(`fp_f2_tables.json`) + `build_ram_init_patches()` for 3 RAM init patches:

  1. Photo f2 Custom Controls Grid (`Page 0x1D1` @ 0xA028FFB20):
       - Patch `vec` ptr (`0xA028FFB48`, 8 B) -> `&v71nf_fp_f2_grid_vector`
         (wraps `vec[0]=fp_f2_grid_entry`, `vec[4]=fp_f2_grid_refresh`).
       - Leaves stock `Page 0x1D1` descriptor (`0xA028B9F10`, 25 rows) untouched!
  2. Photo f2 Custom Controls Function Picker (`Page 0x221` @ 0xA02901920):
       - Patch `vec` ptr (`0xA02901948`, 8 B) -> `&v71nf_fp_f2_pick_vector`
         (wraps `vec[0]=fp_f2_pick_entry`).
       - Patch `desc` ptr (`0xA02901970`, 8 B) -> `&v71nf_fp_f2_pick_desc`
         (120 rows: stock `0..118` preserved 1-to-1 by index with Row 118 `None`
         wrapped to clear Face Priority binding + appended Row 119 `0x3012`
         "Registered face priority" with icon `0x810D` and text `0x1F6E`/`0x1F6F`).

Also audits 100% of zh-CN, zh-TW, and JA `LABEL4(...)` strings in `fp_f2_ui.c`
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
DEFAULT_UI_C = HERE / "fp_f2_ui.c"
DEFAULT_CJK1 = V71 / "work/font-zh/fonts/cjk_ext_1.hif"
DEFAULT_CJK2 = V71 / "work/font-zh/fonts/cjk_ext_2.hif"
DEFAULT_OUT_C = HERE / "fp_f2_ro_tables.c"
DEFAULT_OUT_JSON = HERE / "fp_f2_tables.json"

BASE = 0x40160000
INIT_FILE = 0x4B13000
INIT_RAM = 0xA02808000
INIT_BYTES = 0x2AD000

# Bank 29 .fp_f2_menu bounds (20 KiB, verified 0 physical aliases & 0 non-zero bytes)
FP_F2_BANK_LO = 0x40B6B000
FP_F2_BANK_HI = 0x40B70000

PAGE_ROOT = 0xA028F4CC0
ROW_BYTES = 0x2C
EVENT_BYTES = 0x20

# --- Photo f2 Custom Controls (Page 0x1D1 Grid + Page 0x221 Picker) ---
F2_GRID_PAGE = 0x1D1
F2_GRID_VA = PAGE_ROOT + F2_GRID_PAGE * 96               # 0xA028FFB20
F2_GRID_VEC_PTR = F2_GRID_VA + 0x28                      # 0xA028FFB48
F2_GRID_ORIG_VEC = 0xA028EAB58

F2_PICK_PAGE = 0x221
F2_PICK_VA = PAGE_ROOT + F2_PICK_PAGE * 96               # 0xA02901920
F2_PICK_VEC_PTR = F2_PICK_VA + 0x28                      # 0xA02901948
F2_PICK_DESC_PTR = F2_PICK_VA + 0x50                     # 0xA02901970
F2_PICK_ORIG_VEC = 0xA028EABD0
F2_PICK_ORIG_DESC = 0xA028BB810
F2_PICK_ORIG_FLAGS = 0x80001038
F2_PICK_ORIG_LAYOUT = 0x43ABB168
F2_PICK_ORIG_ROWS = 0x43ABB300
F2_PICK_ORIG_EVENTS = 0x43ABC778
F2_PICK_ORIG_COUNT = 119
F2_PICK_NONE_ROW = 118
F2_PICK_NONE_ROW_VA = F2_PICK_ORIG_ROWS + F2_PICK_NONE_ROW * ROW_BYTES  # 0x43ABC748
F2_PICK_NONE_ITEM = 0x32A6
F2_PICK_NONE_EV = 0x43B45330
F2_PICK_NONE_ENTRIES = 15
F2_PICK_SELECT_CB = 0x40537CD4

FP_F2_PICK_ITEM = 0x3012
FP_F2_TITLE_TEXT = 0x1F6E
FP_F2_HELP_TEXT = 0x1F6F
FP_F2_MENU_ICON_BMP = 0x810D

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
    require(len(quads) == total and len(quads) >= 2,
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
    checks = [
        ("fp_f2_0x1d1_vec_ptr",  F2_GRID_VEC_PTR,  F2_GRID_ORIG_VEC),
        ("fp_f2_0x221_vec_ptr",  F2_PICK_VEC_PTR,  F2_PICK_ORIG_VEC),
        ("fp_f2_0x221_desc_ptr", F2_PICK_DESC_PTR, F2_PICK_ORIG_DESC),
    ]
    for name, ptr_va, exp_val in checks:
        got = read_main(main_bytes, ptr_va, 8)
        require(got == struct.pack("<Q", exp_val),
                f"{name} @ {ptr_va:#x}: expected {exp_val:#x}, got {got.hex()}")

    grid_hdr = unpack("I", read_main(main_bytes, F2_GRID_VA, 4))[0]
    require(grid_hdr == 0x01D10002, f"Page 0x1D1 header mismatch: {grid_hdr:#x}")

    pick_hdr = unpack("I", read_main(main_bytes, F2_PICK_VA, 4))[0]
    require(pick_hdr == 0x02210002, f"Page 0x221 header mismatch: {pick_hdr:#x}")

    f2desc = read_main(main_bytes, F2_PICK_ORIG_DESC, 80)
    require(unpack("I", f2desc, 0)[0] == F2_PICK_ORIG_FLAGS and
            unpack("3QH", f2desc, 8) == (F2_PICK_ORIG_LAYOUT, F2_PICK_ORIG_ROWS,
                                         F2_PICK_ORIG_EVENTS, F2_PICK_ORIG_COUNT),
            "f2 picker 0x221 orig desc mismatch")

    row118 = unpack("11I", read_main(main_bytes, F2_PICK_NONE_ROW_VA, ROW_BYTES))
    require(row118[0] == 0x0273 and row118[5] == 0x1327 and row118[6] == F2_PICK_NONE_ITEM,
            f"f2 Row 118 @ {F2_PICK_NONE_ROW_VA:#x} mismatch: {[hex(x) for x in row118]}")

    ev118_ptr = unpack("Q", read_main(main_bytes, F2_PICK_ORIG_EVENTS + F2_PICK_NONE_ROW * 8, 8))[0]
    require(ev118_ptr == F2_PICK_NONE_EV,
            f"f2 Row 118 event ptr mismatch: expected {F2_PICK_NONE_EV:#x}, got {ev118_ptr:#x}")

    ev_raw = read_main(main_bytes, F2_PICK_NONE_EV, F2_PICK_NONE_ENTRIES * EVENT_BYTES)
    entries = list(struct.iter_unpack("<4Q", ev_raw))
    require(len(entries) == F2_PICK_NONE_ENTRIES and
            entries[5] == (0x286, F2_PICK_SELECT_CB, 0, 0x68D) and
            entries[10] == (0x2AE, F2_PICK_SELECT_CB, 0, 0x68D) and
            entries[-1] == (0x3BB, 0, 0, 0x68C),
            f"f2 Row 118 event program @ {F2_PICK_NONE_EV:#x} mismatch")

    return {
        "fp_f2_0x1d1_vec_ptr": hex(F2_GRID_VEC_PTR),
        "fp_f2_0x221_vec_ptr": hex(F2_PICK_VEC_PTR),
        "fp_f2_0x221_desc_ptr": hex(F2_PICK_DESC_PTR),
        "fp_f2_0x221_orig_count": F2_PICK_ORIG_COUNT,
        "fp_f2_row118_va": hex(F2_PICK_NONE_ROW_VA),
        "fp_f2_row118_item_id": hex(F2_PICK_NONE_ITEM),
        "fp_f2_row118_events_va": hex(F2_PICK_NONE_EV),
        "fp_f2_row118_events_count": F2_PICK_NONE_ENTRIES,
    }


def build_event_prog_replace(main_bytes: bytes, ev_va: int, count: int,
                             orig_cb: int, new_cb_expr: str) -> List[Tuple[int, str, int, int]]:
    raw = read_main(main_bytes, ev_va, count * EVENT_BYTES)
    entries = list(struct.iter_unpack("<4Q", raw))
    require(len(entries) == count and entries[-1][0] == 0x3BB,
            f"Event prog @ {ev_va:#x} terminal mismatch")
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
    require(replaced == 2, f"Expected 2 callback matches for {orig_cb:#x} at {ev_va:#x}, got {replaced}")
    return out


def build_ram_init_patches(main_bytes: bytes, syms: Dict[str, int]) -> List[Dict]:
    required_syms = [
        "v71nf_fp_f2_grid_vector",
        "v71nf_fp_f2_pick_vector",
        "v71nf_fp_f2_pick_desc",
    ]
    for nm in required_syms:
        va = syms[nm]
        require(FP_F2_BANK_LO <= va < FP_F2_BANK_HI and (va & 7) == 0,
                f"{nm} VA {va:#x} out of .fp_f2_menu bank ({FP_F2_BANK_LO:#x}..{FP_F2_BANK_HI:#x})")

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

    return [
        ptr_patch("fp_f2_0x1d1_vec_ptr",  F2_GRID_VEC_PTR,  F2_GRID_ORIG_VEC,  "v71nf_fp_f2_grid_vector"),
        ptr_patch("fp_f2_0x221_vec_ptr",  F2_PICK_VEC_PTR,  F2_PICK_ORIG_VEC,  "v71nf_fp_f2_pick_vector"),
        ptr_patch("fp_f2_0x221_desc_ptr", F2_PICK_DESC_PTR, F2_PICK_ORIG_DESC, "v71nf_fp_f2_pick_desc"),
    ]


def fmt_bytes(b: bytes, indent: str = "        ") -> str:
    return ",\n".join(indent + ", ".join(f"0x{x:02x}u" for x in b[i:i + 12]) for i in range(0, len(b), 12))


def emit_event_array(L: List[str], sym: str, entries: List[Tuple[int, str, int, int]]) -> None:
    L.append(f"static const ExtMenuEventEntry {sym}[{len(entries)}] FP_F2_RODATA = {{")
    for ev, cb_expr, gd, tgt in entries:
        L.append(f"    {{ UINT64_C({ev:#x}), {cb_expr}, UINT64_C({gd:#x}), UINT64_C({tgt:#x}) }},")
    L.append("};\n")


def generate_c(main_bytes: bytes) -> str:
    f2_grid_vec = list(unpack("5Q", read_main(main_bytes, F2_GRID_ORIG_VEC, 40)))
    f2_pick_vec = list(unpack("5Q", read_main(main_bytes, F2_PICK_ORIG_VEC, 40)))
    f2_desc = read_main(main_bytes, F2_PICK_ORIG_DESC, 80)
    f2_flags, f2_pad0 = unpack("II", f2_desc, 0)
    f2_vp = unpack("4h", f2_desc, 0x22)
    f2_tail = f2_desc[0x2A:0x50]
    f2_rows_raw = read_main(main_bytes, F2_PICK_ORIG_ROWS, F2_PICK_ORIG_COUNT * ROW_BYTES)
    f2_evs_raw = read_main(main_bytes, F2_PICK_ORIG_EVENTS, F2_PICK_ORIG_COUNT * 8)
    f2_rows = [list(unpack("11I", f2_rows_raw, i * ROW_BYTES)) for i in range(F2_PICK_ORIG_COUNT)]

    # Append Row 119 cloned from stock Row 118 (None, clean leaf style 0x0000000d)
    f2_row119 = list(f2_rows[F2_PICK_NONE_ROW])
    f2_row119[0] = FP_F2_TITLE_TEXT
    f2_row119[1] = FP_F2_HELP_TEXT
    f2_row119[2] = FP_F2_TITLE_TEXT
    f2_row119[5] = FP_F2_MENU_ICON_BMP
    f2_row119[6] = FP_F2_PICK_ITEM
    f2_rows.append(f2_row119)

    f2_evs = list(unpack(f"{F2_PICK_ORIG_COUNT}Q", f2_evs_raw, 0))
    f2_none_prog = build_event_prog_replace(
        main_bytes, F2_PICK_NONE_EV, F2_PICK_NONE_ENTRIES,
        F2_PICK_SELECT_CB, "fp_f2_pick_select_none",
    )
    f2_fp_prog = build_event_prog_replace(
        main_bytes, F2_PICK_NONE_EV, F2_PICK_NONE_ENTRIES,
        F2_PICK_SELECT_CB, "fp_f2_pick_select_fp",
    )

    L = [
        "/* SPDX-License-Identifier: GPL-3.0-only */",
        "/* AUTO-GENERATED by work/ext_menu/gen_fp_f2_tables.py from stage0-base.main.",
        " * Pure const .rodata.fp_f2 tables for Bank 29 .fp_f2_menu (0x40B6B000..0x40B70000).",
        " * Native Photo f2 Custom Controls (Page 0x1D1 Grid + Page 0x221 Picker Row 119).",
        " * ZERO .data, ZERO .bss, STRICT SCALAR.",
        " */",
        '#include "ext_menu.h"',
        '#include "fp_f2_ui.h"',
        "",
        "#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)",
        '#define FP_F2_RODATA __attribute__((section(".rodata.fp_f2")))',
        "#else",
        "#define FP_F2_RODATA",
        "#endif",
        "",
        "/* ============================================================================",
        " * Native Photo f2 Custom Controls (Page 0x1D1 + Page 0x221 Row 119 Face Prio)",
        " * ============================================================================ */",
        "const ExtMenuCallback v71nf_fp_f2_grid_vector[5] FP_F2_RODATA = {",
        "    fp_f2_grid_entry,",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_grid_vec[1]:#x}),",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_grid_vec[2]:#x}),",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_grid_vec[3]:#x}),",
        "    fp_f2_grid_refresh",
        "};\n",
        "const ExtMenuCallback v71nf_fp_f2_pick_vector[5] FP_F2_RODATA = {",
        "    fp_f2_pick_entry,",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_pick_vec[1]:#x}),",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_pick_vec[2]:#x}),",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_pick_vec[3]:#x}),",
        f"    (ExtMenuCallback)(uintptr_t)UINT64_C({f2_pick_vec[4]:#x})",
        "};\n",
        "static const ExtMenuRow k_fp_f2_pick_rows[Z8_FP_F2_PICK_ROWS] FP_F2_RODATA = {",
    ]
    for i, w in enumerate(f2_rows):
        if i == F2_PICK_ORIG_COUNT:
            tag = " /* Row 119: Registered face priority (0x3012) */"
        elif i == F2_PICK_NONE_ROW:
            tag = " /* Stock f2 Row 118: None (0x32A6) */"
        else:
            tag = f" /* Stock f2 Row {i} */"
        L.append("    { { " + ", ".join(f"0x{x:08x}u" for x in w) + " } }," + tag)
    L.append("};\n")

    emit_event_array(L, "k_fp_f2_pick_none_prog", f2_none_prog)
    emit_event_array(L, "k_fp_f2_pick_fp_prog", f2_fp_prog)

    L.append("static const void *const k_fp_f2_pick_events[Z8_FP_F2_PICK_ROWS] FP_F2_RODATA = {")
    for i, ptr in enumerate(f2_evs):
        if i == F2_PICK_NONE_ROW:
            L.append("    &k_fp_f2_pick_none_prog[0], /* Row 118: None (clears Face Priority bit) */")
        else:
            L.append(f"    (const void *)(uintptr_t)UINT64_C({ptr:#x}), /* Stock f2 Row {i} */")
    L.append("    &k_fp_f2_pick_fp_prog[0] /* Row 119: Registered face priority (0x3012) */")
    L.append("};\n")

    L.append("const ExtMenuDescriptor v71nf_fp_f2_pick_desc FP_F2_RODATA = {")
    L.append(f"    .flags    = {f2_flags:#x}u,")
    L.append(f"    .pad0     = {f2_pad0:#x}u,")
    L.append(f"    .layout   = (const void *)(uintptr_t)UINT64_C({F2_PICK_ORIG_LAYOUT:#x}),")
    L.append("    .rows     = &k_fp_f2_pick_rows[0],")
    L.append("    .events   = &k_fp_f2_pick_events[0],")
    L.append("    .count    = Z8_FP_F2_PICK_ROWS,")
    L.append(f"    .viewport = {{ {f2_vp[0]}, {f2_vp[1]}, {f2_vp[2]}, {f2_vp[3]} }},")
    L.append("    .tail     = {\n" + fmt_bytes(f2_tail) + "\n    }")
    L.append("};\n")

    return "\n".join(L)


def generate(stage0: Path, ui_c: Path, cjk1: Path, cjk2: Path, out_c: Path, out_json: Path) -> Dict:
    mb = stage0.read_bytes()
    pre = verify_preimages(mb)
    glyphs = audit_stage3_cjk_glyphs(mb, ui_c.read_text(encoding="utf-8"), cjk1, cjk2)
    c_src = generate_c(mb)
    out_c.write_text(c_src, encoding="utf-8")
    receipt = {
        "schema": "v71nf.fp_f2_tables/v1",
        "bank": ".fp_f2_menu (0x40B6B000..0x40B70000)",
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
