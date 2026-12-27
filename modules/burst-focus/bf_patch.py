# SPDX-License-Identifier: GPL-3.0-only
"""Hook sites of modules/burst-focus.  Each is compared with the stock branch before it is written."""
from __future__ import annotations

import struct

BASE = 0x40160000

# (address, stock target, entry, is a call)
SITES = (
    (0x410FA1BC, 0x410F9EC4, 'bf_detection_entry', True),     # subject detection: the state for this frame
    (0x40DABAA0, 0x40DB3CE0, 'bf_arrival_entry',   True),     # a frame has come: is the autofocus task busy?
    (0x40E2B594, 0x40C7C778, 'bf_done_entry',      True),     # autofocus task: end of a round
    (0x40DAEF80, 0x40E2BB00, 'bf_lines_entry',     False),    # sensor driver: the lines of a new frame begin
)
ENTRIES = tuple(entry for _, _, entry, _ in SITES)


def _branch(at: int, to: int, link: bool) -> int:
    d = to - at
    if d % 4 or not -(1 << 27) <= d < 1 << 27:
        raise ValueError(f'burst-focus: branch {at:#x} -> {to:#x} out of range')
    return (0x94000000 if link else 0x14000000) | (d >> 2 & 0x3FFFFFF)


def apply(img: bytearray, symbols: dict[str, int]) -> dict:
    for at, stock, entry, link in SITES:
        found, old = struct.unpack_from('<I', img, at - BASE)[0], _branch(at, stock, link)
        if found != old:
            raise ValueError(f'burst-focus: {entry} at {at:#x}: expected {old:#010x}, found {found:#010x}')
        struct.pack_into('<I', img, at - BASE, _branch(at, symbols[entry], link))
    return {'hooks': len(SITES)}
