# SPDX-License-Identifier: GPL-3.0-only
"""Hook sites of modules/burst-precapture.

Every site is compared with the bytes of the stock firmware before it is
written.  Two calls are shared with modules/live-photo, whose entries run
behind ours (bp_hooks.S).
"""
from __future__ import annotations

import struct

BASE = 0x40160000

# (address, stock target, entry, is a call)
CALLS = (
    (0x40EA97D0, 0x40EA6A2C, 'bp_gate_entry',       True),    # still pipeline: abort check in front of the development
    (0x40E9CCF4, 0x40D16950, 'bp_submit_entry',     True),    # still pipeline: submit
    (0x40D16CD4, 0x40C00348, 'bp_repost_entry',     True),    # still pipeline: a stage was not ready
    (0x40F6D074, 0x40F9B780, 'bp_dark_entry',       True),    # release indicator of a photo
    (0x403EC2DC, 0x40FBA274, 'bp_icon_entry',       True),    # PRE icon
    (0x40FD3A0C, 0x40FDE5EC, 'bp_area_entry',       True),    # AF-area hand-off
    (0x40D4311C, 0x40D4DF58, 'bp_button_entry',     True),
    (0x40D3C948, 0x40D4DF58, 'bp_key_entry',        True),
    (0x40D4358C, 0x40D4DF58, 'bp_key_entry',        True),
    (0x40FCCDF8, 0x40FBDD38, 'bp_photo_end_entry',  True),
    (0x40FDB660, 0x41012C84, 'bp_max_shots_entry',  True),    # d2, maximum shots per burst
)
# Calls that modules/live-photo hooks too: ours takes the place in the image, its entry follows.
SHARED = {
    'live_shutter_prepare_entry': 'bp_shot_entry',            # 0x40F6CFF0, sound of a photo
    'live_shutter_fire_entry':    'bp_end_entry',             # 0x40F6E174, sound of the end of a burst
}
PICTURE = (0x4103A75C, 0x4103B2D8)                             # ldr x8, [x19, #0x90]
LDR_PICTURE = 0xF9404A68
# (address of the movz, distance to the movk, register, stock address, entry): callbacks registered by address
ADDRESSES = (
    (0x40FD901C, 4, 9,  0x40FD9350, 'bp_line_entry'),
    (0x40FA8328, 8, 20, 0x40FA884C, 'bp_event_entry'),
    (0x40FAC114, 4, 0,  0x40FA884C, 'bp_event_entry'),
)
ENTRIES = tuple(sorted(
    {name for *_, name, _ in CALLS} | set(SHARED.values()) | {name for *_, name in ADDRESSES}
    | {'bp_picture_entry'}))


def _word(img, va: int) -> int:
    return struct.unpack_from('<I', img, va - BASE)[0]


def _branch(at: int, to: int, link: bool) -> int:
    d = to - at
    if d % 4 or not -(1 << 27) <= d < 1 << 27:
        raise ValueError(f'burst-precapture: branch {at:#x} -> {to:#x} out of range')
    return (0x94000000 if link else 0x14000000) | (d >> 2 & 0x3FFFFFF)


def _mov(top: bool, reg: int, value: int) -> int:
    return (0xF2A00000 if top else 0xD2800000) | value << 5 | reg


def _swap_word(img: bytearray, va: int, old: int, new: int, what: str) -> None:
    if _word(img, va) != old:
        raise ValueError(f'burst-precapture: {what} at {va:#x}: expected {old:#010x}, found {_word(img, va):#010x}')
    struct.pack_into('<I', img, va - BASE, new)


def apply(img: bytearray, symbols: dict[str, int]) -> dict:
    """Install the module's own hooks (the SHARED ones are placed by the builder's table)."""
    for at, stock, entry, link in CALLS:
        _swap_word(img, at, _branch(at, stock, link), _branch(at, symbols[entry], link), entry)
    for at in PICTURE:
        _swap_word(img, at, LDR_PICTURE, _branch(at, symbols['bp_picture_entry'], True), 'bp_picture_entry')
    for at, gap, reg, stock, entry in ADDRESSES:
        new = symbols[entry]
        _swap_word(img, at, _mov(False, reg, stock & 0xFFFF), _mov(False, reg, new & 0xFFFF), entry)
        _swap_word(img, at + gap, _mov(True, reg, stock >> 16), _mov(True, reg, new >> 16), entry)
    return {'hooks': len(CALLS) + len(SHARED) + len(PICTURE) + len(ADDRESSES)}
