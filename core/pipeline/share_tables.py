# SPDX-License-Identifier: GPL-3.0-only
"""Deduplicate identical NFP language offset/text tables to free zero-alias ROM reserve spans.

When upstream NikonFirmwarePatch (v0.5.2) expands the 36 language string tables into
0x40A80000..0x40AF2C00, six English-identical language entries (indices 25, 28, 29, 30,
31, 35) duplicate table 0 byte-for-byte. This module verifies that both native and NFP
string spans match table 0 verbatim, redirects those six table/data pointers to table 0,
and zeroes the vacated reserve_lang_a / reserve_lang_b / reserve_lang_c windows.
"""
from __future__ import annotations

import struct

BASE = 0x40160000
TABLE, DATA = 0x311C5A0, 0x387AF58
DUP = (25, 28, 29, 30, 31, 35)
SPANS = (
    (0x40ACFB00, 0x40AD2E00),
    (0x40AD9400, 0x40AE6000),
    (0x40AEF900, 0x40AF2C00),
)


def check(ok: bool, msg: str) -> None:
    if not ok:
        raise ValueError(msg)


def pair(image: bytearray | bytes, i: int) -> tuple[int, int]:
    return tuple(struct.unpack_from('<Q', image, p + 8 * i)[0] for p in (TABLE, DATA))  # type: ignore[return-value]


def content(image: bytearray | bytes, i: int) -> tuple[tuple[tuple[int, ...], bytes], ...]:
    t, b = pair(image, i)
    check(BASE <= t and t + 13056 <= BASE + len(image), 'table range')
    offsets = struct.unpack_from('<3264i', image, t - BASE)
    result = []
    for seq in (offsets[:3137], offsets[3137:]):
        a, z = b + seq[0], b + seq[-1]
        check(
            BASE <= a <= z <= BASE + len(image)
            and all(x <= y and (y - x) % 2 == 0 for x, y in zip(seq, seq[1:])),
            f'boundaries {i}',
        )
        check(all(z <= lo or a >= hi for lo, hi in SPANS), 'text overlaps shared space')
        result.append((tuple(v - seq[0] for v in seq), bytes(image[a - BASE:z - BASE])))
    return tuple(result)


def share(image: bytearray) -> None:
    """Redirect duplicate language table entries to language 0 and zero vacated spans."""
    native = content(image, 0)
    for i in range(36):
        t, _ = pair(image, i)
        check(t == 0x40A80000 + 13056 * i, 'unexpected table order')
        overlap = any(t < hi and t + 13056 > lo for lo, hi in SPANS)
        check((i in DUP) == overlap, 'unexpected overlap')
        text = content(image, i)
        if i in DUP:
            check(text == native, f'different language {i}')
            check(image.count(struct.pack('<I', t)) == 1, 'additional table reference')
    for i in DUP:
        for p in (TABLE, DATA):
            image[p + i * 8:p + i * 8 + 8] = image[p:p + 8]
        check(content(image, i) == native, 'redirection')
    for lo, hi in SPANS:
        image[lo - BASE:hi - BASE] = bytes(hi - lo)
