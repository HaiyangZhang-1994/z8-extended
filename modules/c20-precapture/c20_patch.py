# SPDX-License-Identifier: GPL-3.0-only
"""Hook sites of modules/c20-precapture and the label and icons of the C20 release mode.

Every site is compared with the bytes of the stock firmware before it is
written.  Two calls are shared with modules/live-photo, whose entries run
behind ours (c20_hooks.S), and the UI's settings read may already belong to
NFP: its target is read from the image that is being built.
"""
from __future__ import annotations

import struct

BASE = 0x40160000

# (address, stock target, entry, is a call)
CALLS = (
    (0x40EA97D0, 0x40EA6A2C, 'c20_gate_entry',       True),    # still pipeline: abort check in front of the development
    (0x40E9CCF4, 0x40D16950, 'c20_submit_entry',     True),    # still pipeline: submit
    (0x40D16CD4, 0x40C00348, 'c20_repost_entry',     True),    # still pipeline: a stage was not ready
    (0x40F6D074, 0x40F9B780, 'c20_dark_entry',       True),    # release indicator of a photo
    (0x403EC2DC, 0x40FBA274, 'c20_icon_entry',       True),    # PRE icon
    (0x40FD3A0C, 0x40FDE5EC, 'c20_area_entry',       True),    # AF-area hand-off
    (0x40D4311C, 0x40D4DF58, 'c20_button_entry',     True),
    (0x40D3C948, 0x40D4DF58, 'c20_key_entry',        True),
    (0x40D4358C, 0x40D4DF58, 'c20_key_entry',        True),
    (0x40FCCDF8, 0x40FBDD38, 'c20_photo_end_entry',  True),
    (0x410D62E8, 0x410EA70C, 'c20_rule_entry',       True),    # C20 as a release mode
    (0x41013058, 0x41015D6C, 'c20_store_entry',      True),
    (0x403F6AE0, 0x406B594C, 'c20_batch_entry',      False),
    (0x40D4923C, 0x40D4E2CC, 'c20_dial_entry',       True),
    (0x40D4A944, 0x40D52784, 'c20_dial_kind_entry',  True),
)
# Calls that modules/live-photo hooks too: ours takes the place in the image, its entry follows.
SHARED = {
    'live_shutter_prepare_entry': 'c20_shot_entry',            # 0x40F6CFF0, sound of a photo
    'live_shutter_fire_entry':    'c20_end_entry',             # 0x40F6E174, sound of the end of a burst
}
UI_READ = 0x403EC398                                           # b <settings read>: stock 0x410D5EC8, or NFP's
PICTURE = (0x4103A75C, 0x4103B2D8)                             # ldr x8, [x19, #0x90]
LDR_PICTURE = 0xF9404A68
# (address of the movz, distance to the movk, register, stock address, entry): callbacks registered by address
ADDRESSES = (
    (0x40FD901C, 4, 9,  0x40FD9350, 'c20_line_entry'),
    (0x40FA8328, 8, 20, 0x40FA884C, 'c20_event_entry'),
    (0x40FAC114, 4, 0,  0x40FA884C, 'c20_event_entry'),
)
SPEED_POINTER = (0x44E95B18, 0x40F11320, 'c20_speed_entry')    # derived setting 0x040021BE

LABEL, LANGUAGES = 2371, 36
LABEL_TABLES, LABEL_TEXTS = 0x311C5A0, 0x387AF58               # file offsets of the 36 pointers each
# (address, format, stock values, C20 values): the C15 icons become C20
ICONS = (
    (0x44D20646, '<H', (2650,), (2670,)),
    (0x44CEB690, '<3I', (3, 1, 2650), (3, 1, 2670)),
    (0x44CDDC88, '<3I', (13, 1, 2650), (13, 1, 2670)),
    (0x42AE7986, '<2H', (2713, 2650), (2714, 2670)),
)

ENTRIES = tuple(sorted(
    {name for *_, name, _ in CALLS} | set(SHARED.values()) | {name for *_, name in ADDRESSES}
    | {SPEED_POINTER[2], 'c20_ui_entry', 'c20_picture_entry'}))


def _word(img, va: int) -> int:
    return struct.unpack_from('<I', img, va - BASE)[0]


def _branch(at: int, to: int, link: bool) -> int:
    d = to - at
    if d % 4 or not -(1 << 27) <= d < 1 << 27:
        raise ValueError(f'C20: branch {at:#x} -> {to:#x} out of range')
    return (0x94000000 if link else 0x14000000) | (d >> 2 & 0x3FFFFFF)


def _mov(top: bool, reg: int, value: int) -> int:
    return (0xF2A00000 if top else 0xD2800000) | value << 5 | reg


def ui_read_target(img) -> int:
    """Where the UI's settings read goes in this image (stock or NFP)."""
    w = _word(img, UI_READ)
    if w >> 26 != 5:
        raise ValueError(f'C20: {UI_READ:#x} is not a branch ({w:#010x})')
    return UI_READ + (((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4


def _swap_word(img: bytearray, va: int, old: int, new: int, what: str) -> None:
    if _word(img, va) != old:
        raise ValueError(f'C20: {what} at {va:#x}: expected {old:#010x}, found {_word(img, va):#010x}')
    struct.pack_into('<I', img, va - BASE, new)


def _labels(img: bytearray) -> int:
    """C15 -> C20 in every language, direction marks kept.  Languages may share one text."""
    done = set()
    for lang in range(LANGUAGES):
        table, texts = (struct.unpack_from('<Q', img, p + 8 * lang)[0] - BASE for p in (LABEL_TABLES, LABEL_TEXTS))
        lo, hi = struct.unpack_from('<2i', img, table + 4 * LABEL)
        at, size = texts + lo, hi - lo
        if at in done:
            continue
        text = bytes(img[at:at + size]).decode('utf-16le')
        if text.strip('\u202b\u202c\0') != 'C15':
            raise ValueError(f'C20: label {LABEL} of language {lang} is {text!r}')
        img[at:at + size] = text.replace('C15', 'C20').encode('utf-16le')
        done.add(at)
    return len(done)


def apply(img: bytearray, symbols: dict[str, int]) -> dict:
    """Install the module's own hooks (the SHARED ones are placed by the builder's table)."""
    for at, stock, entry, link in CALLS:
        _swap_word(img, at, _branch(at, stock, link), _branch(at, symbols[entry], link), entry)
    _swap_word(img, UI_READ, _branch(UI_READ, symbols['c20_ui_next'], False),
               _branch(UI_READ, symbols['c20_ui_entry'], False), 'c20_ui_entry')
    for at in PICTURE:
        _swap_word(img, at, LDR_PICTURE, _branch(at, symbols['c20_picture_entry'], True), 'c20_picture_entry')
    for at, gap, reg, stock, entry in ADDRESSES:
        new = symbols[entry]
        _swap_word(img, at, _mov(False, reg, stock & 0xFFFF), _mov(False, reg, new & 0xFFFF), entry)
        _swap_word(img, at + gap, _mov(True, reg, stock >> 16), _mov(True, reg, new >> 16), entry)
    at, stock, entry = SPEED_POINTER
    if struct.unpack_from('<Q', img, at - BASE)[0] != stock:
        raise ValueError(f'C20: pointer at {at:#x} is not stock')
    struct.pack_into('<Q', img, at - BASE, symbols[entry])
    for at, fmt, old, new in ICONS:
        if struct.unpack_from(fmt, img, at - BASE) != old:
            raise ValueError(f'C20: icon record at {at:#x} is not stock')
        struct.pack_into(fmt, img, at - BASE, *new)
    return {'hooks': len(CALLS) + len(SHARED) + len(PICTURE) + len(ADDRESSES) + 2, 'labels': _labels(img), 'icons': len(ICONS)}
