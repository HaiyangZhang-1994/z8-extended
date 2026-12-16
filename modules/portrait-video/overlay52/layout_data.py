# SPDX-License-Identifier: GPL-3.0-only
"""Portrait UI layout table reader for Nikon Z8 C 3.11 MAIN images."""
from pathlib import Path
import struct

BASE = 0x40160000
SOURCE = Path(__file__).with_name('stock.main')
TABLES = [
    (0x43A21A70, 643),
    (0x43A3CE90, 643),
    (0x43A479CC, 533),
    (0x43A507D0, 588),
    (0x43A73AB8, 171),
    (0x43A76894, 171),
    (0x43A79670, 139),
    (0x43A7BBCC, 151),
]


def offset(a):
    if 0xA02808000 <= a < 0xA02AB5000:
        return a - 0xA02808000 + 0x4B13000
    if 0xA02AB5000 <= a < 0xA02AF9950:
        return a - 0xA02AB5000 + 0x4DC0000
    return a - BASE


def rows(b, table):
    a, n = TABLES[table]
    return {
        struct.unpack_from('<I', b, a + j * 68 - BASE + 56)[0]: {
            'address': a + j * 68,
            'words': struct.unpack_from('<17I', b, a + j * 68 - BASE),
            'L': struct.unpack_from('<4h', b, a + j * 68 - BASE + 24),
            'P': struct.unpack_from('<4h', b, a + j * 68 - BASE + 32),
        }
        for j in range(n)
    }


def mapping(b):
    result = []
    for i in range(82):
        p = struct.unpack_from('<Q', b, offset(0x42AE79A0) + i * 8)[0]
        d = b[offset(p):offset(p) + 16]
        n = d[1]
        r = struct.unpack_from('<Q', d, 8)[0]
        for j in range(n):
            v = struct.unpack_from('<20I', b, offset(r) + j * 80)
            result.append({'group': i, 'index': j, 'address': r + j * 80, 'photo': v[8:12], 'video': v[12:16]})
    return result
