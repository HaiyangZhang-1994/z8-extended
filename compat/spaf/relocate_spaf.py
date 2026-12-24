#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Relocate the optional South-Bridge single-point AF layer onto a z8-extended build.

This is the compat/nfp-style external adapter: the upstream project
(South-Bridge/z8-single-point-subject-detection, v36-lite, GPL-3.0) is never
copied into this repository.  Pass its unmodified checkout with
``--with-spaf <path>`` and this module reads only its ``data/`` directory,
relocates the 1,552-byte menu/UI core and the 7,600-byte arena into the
registered alias-free ``spaf_core`` bank (0x40948000..0x4094B000, covered by
``scan_physical_aliases_dual``), rewrites every branch/ADR/ADRP that points at
the old units, moves the AF title message id off 3137 to 0xFAD, dynamically
chains the currently-installed menu text handler, and relocates the NFP v0.5.2
opengate Q3 hook when it is present.

The adapter is applied after the normal z8-extended build has produced its
final MAIN and before the final identity/build-id stamp, so the caller must
re-stamp the identity afterwards.
"""
from __future__ import annotations

import hashlib
import json
import struct
from pathlib import Path

BASE = 0x40160000
MAIN_BYTES = 0x4E0495D

# Registered, alias-free bank (modules/registry.json -> compat_adapters.spaf).
BANK_LO = 0x40948000
BANK_HI = 0x4094B000
CORE_VA = BANK_LO
CORE_OLD_VA = 0x401A0000
ARENA_VA = 0x40949000
ARENA_OLD_VA = 0x401E4000
ARENA_END = ARENA_VA + 7600

# Tail stubs inside the same bank.
CHAIN_SHIM = 0x4094ADD0
GATE_TEXT = 0x4094AE00
GATE_S1 = 0x4094AE70
GATE_S2 = 0x4094AF00

TEXT_HOOK_VA = 0x4032E130
SPAF_TEXT_OFF = 0x40              # text handler entry inside the core
SPAF_TEXT_MISS_OFF = SPAF_TEXT_OFF + 0x28  # miss block -> chain shim
S1_SITE_VA = 0x40DFF688           # bl 0x40E236B0 (producer)
S1_ORIGINAL_VA = 0x40E236B0
S2_SITE_VA = 0x403852C4           # cmp w8,#0x13 -> dual-box dispatch
S2_ORIGINAL_CMP = 0x71004D1F      # cmp w8,#0x13
S2_CONTINUE_VA = 0x403852C8

TITLE_ID_OLD = 0x0C41
TITLE_ID_NEW = 0x0FAD

SAFE_CTRL_VA = 0xA1171B090
SAFE_MAGIC = 0x31464E5A

LANG35_PTR_VA = 0x4327C6B8        # language-35 table pointer (apply on pure, skip on NFP)

SKIP_SPAN_VAS = {
    0x4032E130,  # menu text head: installed with a dynamic chain gate
    0x410129FC,  # public version code
    0x4164AA90,  # runtime identity text
    0x44F64954,  # EG trailer identity text
}
SKIP_PATCH_NAMES = {
    'public_version',
    'identity_runtime',
    'identity_trailer',
}
CARRIER_PATCH_TAGS = {
    'carrier_photo_storage',
    'carrier_photo_aux',
    'carrier_video_storage',
    'carrier_video_aux',
}

# NFP v0.5.2 opengate Q3 hook (same detection contract as the K5 port).
Q3_ORIGIN_SITE = 0xDDE78C
Q3_RELOC_SITE = 0xDDD814
Q3_STORE_WORD = 0xB9037A60


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _u32(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from('<I', buf, off)[0]


def _branch_target(word: int, pc: int) -> int | None:
    if (word >> 26) not in (0x05, 0x25):
        return None
    imm = word & 0x03FFFFFF
    if imm & 0x02000000:
        imm -= 0x04000000
    return pc + imm * 4


def _encode_b(pc: int, target: int, link: bool = False) -> int:
    delta = target - pc
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError(f'branch out of range: {pc:#x} -> {target:#x}')
    return (0x94000000 if link else 0x14000000) | ((delta >> 2) & 0x03FFFFFF)


def _movz_movk(reg: int, value: int) -> list[int]:
    chunks = [(value >> (16 * i)) & 0xFFFF for i in range(4)]
    out = [0xD2800000 | (chunks[0] << 5) | reg]
    for i in range(1, 4):
        if chunks[i]:
            out.append(0xF2800000 | (i << 21) | (chunks[i] << 5) | reg)
    return out


def _ldp_x(rt1: int, rt2: int, sp_off: int, writeback: bool = False) -> int:
    imm7 = sp_off // 8
    base = 0xA8C00000 if writeback else 0xA9400000
    return base | ((imm7 & 0x7F) << 15) | (rt2 << 10) | (31 << 5) | rt1


def _remap_address(addr: int, mappings: list[tuple[int, int, int]]) -> int:
    for old_lo, old_hi, new_lo in mappings:
        if old_lo <= addr < old_hi:
            return new_lo + (addr - old_lo)
    return addr


def _remap_branches(buf: bytes, va: int, mappings: list[tuple[int, int, int]]) -> bytes:
    """Rewrite B/BL/B.cond targets that point into the relocated units."""
    out = bytearray(buf)
    for off in range(0, len(out) - 3, 4):
        pc = va + off
        pc_new = _remap_address(pc, mappings)
        word = _u32(out, off)
        op = (word >> 26) & 0x3F
        if op in (0x05, 0x25):
            target = _branch_target(word, pc)
            new_target = _remap_address(target, mappings)
            if (new_target - pc_new) != (target - pc):
                struct.pack_into('<I', out, off, _encode_b(pc_new, new_target, op == 0x25))
        elif (word & 0xFF000010) == 0x54000000:  # B.cond
            imm = (word >> 5) & 0x7FFFF
            if imm & 0x40000:
                imm -= 0x80000
            target = pc + imm * 4
            new_target = _remap_address(target, mappings)
            if (new_target - pc_new) != (target - pc):
                delta = (new_target - pc_new) >> 2
                if not -(1 << 18) <= delta < (1 << 18):
                    raise ValueError(f'B.cond out of range at {pc:#x}')
                struct.pack_into('<I', out, off,
                                 (word & ~(0x7FFFF << 5)) | ((delta & 0x7FFFF) << 5))
    return bytes(out)


def _relocate_unit(buf: bytes, old_va: int, new_va: int,
                   mappings: list[tuple[int, int, int]]) -> bytes:
    """Relocate a unit: B/BL/B.cond plus ADR/ADRP immediates."""
    out = bytearray(_remap_branches(buf, old_va, mappings))
    for off in range(0, len(out) - 3, 4):
        pc_old = old_va + off
        pc_new = new_va + off
        word = _u32(out, off)
        if (word & 0x9F000000) == 0x10000000:  # ADR
            imm = (((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3)
            if imm & 0x200000:
                imm -= 0x400000
            target = pc_old + imm
            new_target = _remap_address(target, mappings)
            if (new_target - pc_new) != (target - pc_old):
                delta = new_target - pc_new
                if not -(1 << 20) <= delta < (1 << 20):
                    raise ValueError(f'ADR out of range at {pc_old:#x}')
                val = delta & 0x1FFFFF
                struct.pack_into('<I', out, off,
                                 (word & ~((0x7FFFF << 5) | (3 << 29))) |
                                 ((val >> 2) << 5) | ((val & 3) << 29))
        elif (word & 0x9F000000) == 0x90000000:  # ADRP
            imm = (((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3)
            if imm & 0x200000:
                imm -= 0x400000
            target = (pc_old & ~0xFFF) + (imm << 12)
            new_target = _remap_address(target, mappings)
            if (new_target - (pc_new & ~0xFFF)) != (target - (pc_old & ~0xFFF)):
                delta = new_target - (pc_new & ~0xFFF)
                if delta % 0x1000:
                    raise ValueError(f'ADRP target not page aligned at {pc_old:#x}')
                val = delta >> 12
                if not -(1 << 20) <= val < (1 << 20):
                    raise ValueError(f'ADRP out of range at {pc_old:#x}')
                struct.pack_into('<I', out, off,
                                 (word & ~((0x7FFFF << 5) | (3 << 29))) |
                                 ((val >> 2) << 5) | ((val & 3) << 29))
    return bytes(out)


def _migrate_title_id(buf: bytes) -> tuple[bytes, int]:
    """Move the AF title message-id 3137 (0x0C41) to 0xFAD in a blob.

    Rewrites only the two encoding shapes used by the upstream data:
    ``cmp wN, #0x0C41`` (SUBS WZR) and literal word32 0x00000C41 tables.
    """
    out = bytearray(buf)
    hits = 0
    for off in range(0, len(out) - 3, 4):
        word = _u32(out, off)
        if (word & 0xFFC0001F) == 0x7100001F and ((word >> 10) & 0xFFF) == TITLE_ID_OLD:
            struct.pack_into('<I', out, off, (word & ~(0xFFF << 10)) | (TITLE_ID_NEW << 10))
            hits += 1
        elif word == TITLE_ID_OLD:
            struct.pack_into('<I', out, off, TITLE_ID_NEW)
            hits += 1
    return bytes(out), hits


def _detect_nfp_q3(image: bytes | bytearray) -> dict | None:
    site = Q3_ORIGIN_SITE
    word = _u32(image, site)
    if (word >> 26) != 0x05:
        return None
    stub = _branch_target(word, site + BASE)
    if stub is None:
        return None
    expected = site + 4 + BASE
    body = bytes(image[stub - BASE: stub - BASE + 0x40])
    for i in range(0, len(body) - 3, 4):
        w = _u32(body, i)
        if (w >> 26) == 0x05 and _branch_target(w, stub + i) == expected:
            return {'site': site, 'stub': stub, 'ret_va': stub + i, 'ret_target': expected}
    return None


def _relocate_q3(image: bytearray, q3: dict) -> None:
    site = Q3_RELOC_SITE
    if _u32(image, site) != Q3_STORE_WORD:
        raise SystemExit(f'Q3 relocation site {site:#x} changed')
    struct.pack_into('<I', image, site, _encode_b(site + BASE, q3['stub']))
    struct.pack_into('<I', image, q3['ret_va'] - BASE,
                     _encode_b(q3['ret_va'], site + 4 + BASE))


def _load_data(repo: Path) -> tuple[list, list, bytes, bytes]:
    data = repo / 'data'
    spans = json.loads((data / 'af0447-spans-lite.json').read_text(encoding='utf-8'))['spans']
    patches = json.loads((data / 'patches-lite.json').read_text(encoding='utf-8'))['patches']
    core = (data / 'core_lite.bin').read_bytes()
    arena = (data / 'arena_v35.bin').read_bytes()
    if len(core) != 1552 or len(arena) != 7600:
        raise SystemExit('unexpected single-point unit sizes')
    return spans, patches, core, arena


def _safe_test(va: int) -> tuple[list[int], int, int]:
    """Return (code, idx_cbnz, idx_bne) for the z8x safe-bypass test.

    Uses only IP0/IP1 (x16/x17) so mid-function gates such as GATE_S2 never
    clobber caller-saved x15.
    """
    code = _movz_movk(16, SAFE_CTRL_VA)
    code.append(0xB9400800 | (16 << 5) | 17)                  # ldr w17,[x16,#8] (safe_bypass)
    idx_cbnz = len(code)
    code.append(0x35000000)                                    # cbnz w17,bypass
    code.append(0xB9400000 | (16 << 5) | 17)                  # ldr w17,[x16]    (magic)
    magic = _movz_movk(16, SAFE_MAGIC)
    # _movz_movk emits X-register MOVZ/MOVK; truncating to W is fine for a 32-bit value.
    magic = [(w & ~(1 << 31)) for w in magic]
    code.extend(magic)
    code.append(0x6B00001F | (16 << 16) | (17 << 5))          # cmp w17,w16
    idx_bne = len(code)
    code.append(0x54000000)                                    # b.ne bypass
    return code, idx_cbnz, idx_bne


def _patch_safe_branches(code: list[int], idx_cbnz: int, idx_bne: int, bypass_idx: int) -> None:
    bypass_off = bypass_idx * 4
    code[idx_cbnz] = 0x35000011 | (((bypass_off - idx_cbnz * 4) >> 2) << 5)
    code[idx_bne] = 0x54000001 | (((bypass_off - idx_bne * 4) >> 2) << 5)


def _text_gate(spaf_entry: int, live_handler: int) -> bytes:
    code, idx_cbnz, idx_bne = _safe_test(GATE_TEXT)
    branch_idx = len(code)
    code.append(0x14000000)                 # b spaf_entry
    bypass_idx = len(code)
    code.append(0x14000000)                 # b live_handler
    _patch_safe_branches(code, idx_cbnz, idx_bne, bypass_idx)
    code[branch_idx] = _encode_b(GATE_TEXT + branch_idx * 4, spaf_entry)
    code[bypass_idx] = _encode_b(GATE_TEXT + bypass_idx * 4, live_handler)
    return b''.join(struct.pack('<I', w) for w in code)


def _s1_gate() -> bytes:
    code, idx_cbnz, idx_bne = _safe_test(GATE_S1)
    branch_idx = len(code)
    code.append(0x14000000)                 # b ARENA_VA
    bypass_idx = len(code)
    code.append(0x14000000)                 # b S1_ORIGINAL_VA (tail-call preserves x30)
    _patch_safe_branches(code, idx_cbnz, idx_bne, bypass_idx)
    code[branch_idx] = _encode_b(GATE_S1 + branch_idx * 4, ARENA_VA)
    code[bypass_idx] = _encode_b(GATE_S1 + bypass_idx * 4, S1_ORIGINAL_VA)
    return b''.join(struct.pack('<I', w) for w in code)


def _s2_gate() -> bytes:
    code, idx_cbnz, idx_bne = _safe_test(GATE_S2)
    branch_idx = len(code)
    code.append(0x14000000)                 # b ARENA_VA + 0x1D50
    bypass_idx = len(code)
    code.append(S2_ORIGINAL_CMP)
    code.append(0x14000000)                 # b S2_CONTINUE_VA
    _patch_safe_branches(code, idx_cbnz, idx_bne, bypass_idx)
    code[branch_idx] = _encode_b(GATE_S2 + branch_idx * 4, ARENA_VA + 0x1D50)
    code[bypass_idx + 1] = _encode_b(GATE_S2 + (bypass_idx + 1) * 4, S2_CONTINUE_VA)
    return b''.join(struct.pack('<I', w) for w in code)


def _chain_shim(live_handler: int) -> bytes:
    code: list[int] = [
        0x2A1503E0 | (21 << 16),            # mov w0, w21
        0x2A1603E1 | (22 << 16),            # mov w1, w22
        0xAA1403E2 | (20 << 16),            # mov x2, x20
        0xAA1303E3 | (19 << 16),            # mov x3, x19
        _ldp_x(20, 19, 0x20),               # ldp x20,x19,[sp,#0x20]
        _ldp_x(22, 21, 0x10),               # ldp x22,x21,[sp,#0x10]
        _ldp_x(29, 30, 0x30, writeback=True),  # ldp x29,x30,[sp],#0x30
    ]
    code.append(_encode_b(CHAIN_SHIM + len(code) * 4, live_handler))
    return b''.join(struct.pack('<I', w) for w in code)


def apply_spaf(img: bytearray, stock_main: bytes, repo: Path) -> dict:
    """Apply the single-point AF layer to ``img`` (final z8-extended MAIN)."""
    if len(img) != MAIN_BYTES or len(stock_main) != MAIN_BYTES:
        raise SystemExit('unexpected MAIN length')
    spans, patches, core, arena = _load_data(repo)

    if any(img[BANK_LO - BASE:BANK_HI - BASE]):
        raise SystemExit('spaf bank is not zero before applying the overlay')

    mappings = [
        (CORE_OLD_VA, CORE_OLD_VA + len(core), CORE_VA),
        (ARENA_OLD_VA, ARENA_OLD_VA + len(arena), ARENA_VA),
    ]

    # Dynamic menu-text chain target (z8-extended already hooked 0x4032E130).
    live_handler = _branch_target(_u32(img, TEXT_HOOK_VA - BASE), TEXT_HOOK_VA)
    if live_handler is None:
        raise SystemExit('0x4032E130 is not a branch in this build')

    # NFP Q3 hook is detected before the large AF span overwrites its site.
    q3 = _detect_nfp_q3(img)

    image = bytearray(img)
    title_hits = 0
    applied_spans = applied_patches = 0

    for s in spans:
        va = int(s['va'], 16)
        if va in SKIP_SPAN_VAS:
            continue
        off = int(s['file_offset'], 16)
        new = bytes.fromhex(s['bytes'])
        new = _remap_branches(new, va, mappings)
        new, hits = _migrate_title_id(new)
        title_hits += hits
        old = stock_main[off:off + len(new)]
        cur = bytes(image[off:off + len(new)])
        if va == LANG35_PTR_VA and cur != old:
            # --with-nfp + share_tables.py already relocated language 35; keep it intact.
            # On pure builds (cur == old), apply the span so language 35 redirects to language 0.
            continue
        if cur == new:
            continue
        ok = cur == old
        if not ok and q3 is not None and va <= q3['site'] + BASE < va + len(new):
            diffs = [i for i in range(len(cur)) if cur[i] != old[i]]
            q3_va = q3['site'] + BASE
            ok = bool(diffs) and all(q3_va <= va + i < q3_va + 4 for i in diffs)
        if not ok:
            raise SystemExit(f'span preimage mismatch at {va:#x}')
        image[off:off + len(new)] = new
        applied_spans += 1

    for p in patches:
        if p['name'] in SKIP_PATCH_NAMES or p['name'] in CARRIER_PATCH_TAGS:
            continue
        off = int(p['file_offset'], 16)
        old = bytes.fromhex(p['old_hex'])
        new = bytes.fromhex(p['new_hex'])
        va = int(p['va'], 16)
        new = _remap_branches(new, va, mappings)
        new, hits = _migrate_title_id(new)
        title_hits += hits
        cur = bytes(image[off:off + len(new)])
        if va == LANG35_PTR_VA and cur != old:
            # --with-nfp + share_tables.py already relocated language 35; keep it intact.
            # On pure builds (cur == old), apply the span so language 35 redirects to language 0.
            continue
        if cur == new:
            continue
        if cur != old:
            raise SystemExit(f'patch preimage mismatch: {p["name"]} at {va:#x}')
        image[off:off + len(new)] = new
        applied_patches += 1

    if q3 is not None:
        _relocate_q3(image, q3)

    # Core/arena relocation with dynamic title-id migration.
    core_new = _relocate_unit(core, CORE_OLD_VA, CORE_VA, mappings)
    arena_new = _relocate_unit(arena, ARENA_OLD_VA, ARENA_VA, mappings)
    core_new, hits = _migrate_title_id(core_new)
    title_hits += hits
    arena_new, hits = _migrate_title_id(arena_new)
    title_hits += hits
    if any(image[CORE_VA - BASE:CORE_VA - BASE + len(core_new)]):
        raise SystemExit('core target region is not zero')
    if any(image[ARENA_VA - BASE:ARENA_VA - BASE + len(arena_new)]):
        raise SystemExit('arena target region is not zero')
    image[CORE_VA - BASE:CORE_VA - BASE + len(core_new)] = core_new
    image[ARENA_VA - BASE:ARENA_VA - BASE + len(arena_new)] = arena_new

    tail = [
        (CHAIN_SHIM, _chain_shim(live_handler)),
        (GATE_TEXT, _text_gate(CORE_VA + SPAF_TEXT_OFF, live_handler)),
        (GATE_S1, _s1_gate()),
        (GATE_S2, _s2_gate()),
    ]
    for va, blob in tail:
        if va < ARENA_END or va + len(blob) > BANK_HI:
            raise SystemExit(f'tail region {va:#x} overlaps arena or bank end')
        if any(image[va - BASE:va - BASE + len(blob)]):
            raise SystemExit(f'tail region {va:#x} is not zero')
        image[va - BASE:va - BASE + len(blob)] = blob

    # Patch miss block -> shim, text head -> gate, S1/S2 -> gates.
    struct.pack_into('<I', image, CORE_VA - BASE + SPAF_TEXT_MISS_OFF,
                     _encode_b(CORE_VA + SPAF_TEXT_MISS_OFF, CHAIN_SHIM))
    struct.pack_into('<I', image, TEXT_HOOK_VA - BASE,
                     _encode_b(TEXT_HOOK_VA, GATE_TEXT))
    struct.pack_into('<I', image, S1_SITE_VA - BASE,
                     _encode_b(S1_SITE_VA, GATE_S1, link=True))
    struct.pack_into('<I', image, S2_SITE_VA - BASE,
                     _encode_b(S2_SITE_VA, GATE_S2))

    img[:] = image
    return {
        'spans_applied': applied_spans,
        'patches_applied': applied_patches,
        'title_id_touchpoints': title_hits,
        'core_va': hex(CORE_VA),
        'arena_va': hex(ARENA_VA),
        'live_ui_menu_text': hex(live_handler),
        'nfp_q3': q3,
        'safe_bypass_gated': ['menu-text', 'producer-S1', 'dualbox-S2'],
    }
