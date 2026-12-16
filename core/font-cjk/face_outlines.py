# SPDX-License-Identifier: GPL-3.0-only
"""Index the supplied firmware's HIF outlines. No font files in the source tree."""
import argparse
import re
import struct
from pathlib import Path

import build_cjk_hif as h


def index(main, extra, header, host):
    source = Path(__file__).resolve().parents[2] / 'modules/face-priority/ui/z8_enroll_font20.h'
    text = source.read_text()
    metrics = [[int(s[:-1], 0) for s in row.split(', ')]
               for row in re.findall(r'{ (0x[0-9A-Fa-f]+u, [0-9u, ]+) }', text)]
    fonts = []
    for i in (2, 18, 0, 13, 16):
        addr, = struct.unpack_from('<Q', main, h.FONT_PTR_TABLE - h.BASE + i*8)
        fonts.append((addr, h.extract_stock_font(main, i)))
    if extra:
        for n, addr in enumerate((0x408C6000, 0x40B8A000), 1):
            fonts.append((addr, (extra / f'cjk_ext_{n}.hif').read_bytes()))
    records = {}
    local = bytearray()
    for va, blob in fonts:
        cmap, offsets = h.parse_stock_hif_cmap_and_glyphs(blob)
        for cp, *_ in metrics:
            if cp in records or cmap.get(cp) not in offsets:
                continue
            pos = offsets[cmap[cp]]
            glyph, end = h.decode_hif_glyph(blob, pos)
            curves = glyph['contours']
            if not curves or len(curves) > 32 or sum(map(len, curves)) > 255:
                continue
            if not all(c[0][2] and all(-4096 <= v <= 4096 for p in c for v in p[:2]) for c in curves):
                continue
            # Skip record metrics, point at npts. The decoder handles byte contour ends.
            flags = glyph['flags']
            pos += 12 + 2*((flags & 0x180) == 0x180) + 2*((flags & 0x60) == 0x60)
            pos += 4*(not flags & 0x400) + 2*bool(flags & 0x200)
            assert struct.unpack_from('<H', blob, pos)[0] == sum(map(len, curves))
            addr = va + pos
            if host:
                addr = len(local)
                local.extend(blob[pos:end])
            records[cp] = (addr, len(curves))
    rows = []
    for cp, *_ in metrics:
        addr, contours = records.get(cp, (0, 0))
        rows.append(f'{{{addr}u,{contours}}}')
    assert len(records) >= 265
    with header.open('w') as f:
        print('static const struct { uint32_t at, count; } face_index[] = {', file=f)
        print(',\n'.join(rows), '};', file=f)
        print('_Static_assert(sizeof(face_index)/sizeof(*face_index)==Z8_ENROLL_FONT20_COUNT,"glyph index");', file=f)
        if local:
            print('static const uint8_t face_fixture[] = {', file=f)
            for j in range(0, len(local), 32):
                print(','.join(map(str, local[j:j+32]))+',', file=f)
            print('};', file=f)
        print('#define FACE_RECORD(at) '+('(face_fixture+(at))' if host else '((const uint8_t *)(uintptr_t)(at))'), file=f)
    print(f'Face UI: {len(records)} HIF outlines, 0 fallback bitmap bytes')


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('main', type=Path)
    p.add_argument('header', type=Path)
    p.add_argument('--extra', type=Path)
    p.add_argument('--host', action='store_true')
    args = p.parse_args()
    index(args.main.read_bytes(), args.extra, args.header, args.host)
