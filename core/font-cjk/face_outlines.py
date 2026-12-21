# SPDX-License-Identifier: GPL-3.0-only
"""Index the supplied firmware's HIF outlines & stock UI icon masks. No assets in source."""
import argparse
import re
import struct
import zlib
from pathlib import Path

import build_cjk_hif as h

STOCK_BMP_TABLE = 0x431D96E0
STOCK_BMP_COUNT = 6241
# Stock Z8 C 3.11 L8 PNG icon recipes: (name, tuple_of_bmp_ids_to_hstack, target_height)
STOCK_ICON_SPECS = (
    ('WARN',  (0x1478,),         40),  # Playback Page 0x5CA hollow ring (!)
    ('OK',    (0x0092,),         20),  # Solid rounded-pill [OK] keycap
    ('DISP',  (0x173B, 0x173C),  20),  # Solid rounded-pill [DISP] keycap
    ('TRASH', (0x0090,),         20),  # Solid rounded-pill tilted-lid [trash] keycap
    ('MENU',  (0x0172, 0x0173),  20),  # Solid rounded-pill [MENU] keycap
    ('STAR',  (0x1680,),         18),  # Priority #1 five-point star
)


def _decode_l8_png(blob):
    """Pure-stdlib 8-bit grayscale PNG decoder -> (width, height, bytearray)."""
    assert blob[:8] == b'\x89PNG\r\n\x1a\n', 'invalid PNG signature'
    pos = 8
    w = h_px = 0
    idat = bytearray()
    while pos + 8 <= len(blob):
        length, ctype = struct.unpack_from('>I4s', blob, pos)
        data = blob[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b'IHDR':
            w, h_px, depth, ctype_p, comp, flt, interlace = struct.unpack('>IIBBBBB', data)
            assert depth == 8 and ctype_p == 0 and comp == 0 and flt == 0 and interlace == 0, (
                f'expected 8-bit L8 PNG, got depth={depth} ctype={ctype_p} interlace={interlace}')
        elif ctype == b'IDAT':
            idat.extend(data)
        elif ctype == b'IEND':
            break
    raw = zlib.decompress(bytes(idat))
    assert len(raw) == h_px * (1 + w)
    out = bytearray(w * h_px)
    prev = bytearray(w)
    for y in range(h_px):
        row_off = y * (1 + w)
        f = raw[row_off]
        cur = bytearray(w)
        for x in range(w):
            v = raw[row_off + 1 + x]
            a = cur[x - 1] if x else 0
            b = prev[x]
            c = prev[x - 1] if x else 0
            if f == 0:
                p = 0
            elif f == 1:
                p = a
            elif f == 2:
                p = b
            elif f == 3:
                p = (a + b) >> 1
            elif f == 4:
                pa = abs(b - c)
                pb = abs(a - c)
                pc = abs(a + b - 2 * c)
                p = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
            else:
                raise ValueError(f'unsupported PNG filter {f}')
            cur[x] = (v + p) & 0xFF
        out[y * w:(y + 1) * w] = cur
        prev = cur
    return w, h_px, out


def _extract_stock_bmp(main, bmp_id):
    assert 0 <= bmp_id < STOCK_BMP_COUNT
    va, flg, _, _ = struct.unpack_from('<QIIQ', main, STOCK_BMP_TABLE - h.BASE + bmp_id * 24)
    assert flg == 0x100, f'bmp[0x{bmp_id:04X}] unexpected flags=0x{flg:x}'
    po = va - h.BASE
    iend = main.find(b'IEND', po, po + 65536)
    assert iend != -1, f'bmp[0x{bmp_id:04X}] missing IEND'
    return _decode_l8_png(main[po:iend + 8])


def _hstack_l8(parts):
    tw = sum(p[0] for p in parts)
    th = max(p[1] for p in parts)
    out = bytearray(tw * th)
    x0 = 0
    for w, h_px, buf in parts:
        for y in range(h_px):
            out[y * tw + x0:y * tw + x0 + w] = buf[y * w:(y + 1) * w]
        x0 += w
    return tw, th, out


def _crop_tight_l8(w, h_px, buf):
    x0, y0, x1, y1 = w, h_px, 0, 0
    for y in range(h_px):
        row = y * w
        for x in range(w):
            if buf[row + x]:
                if x < x0: x0 = x
                if x + 1 > x1: x1 = x + 1
                if y < y0: y0 = y
                if y + 1 > y1: y1 = y + 1
    assert x1 > x0 and y1 > y0
    nw, nh = x1 - x0, y1 - y0
    out = bytearray(nw * nh)
    for y in range(nh):
        out[y * nw:(y + 1) * nw] = buf[(y0 + y) * w + x0:(y0 + y) * w + x1]
    return nw, nh, out


def _resize_area_l8(sw, sh, buf, dw, dh):
    """Exact area-box downsampler in pure Python (crisp, deterministic, zero Pillow dep)."""
    out = bytearray(dw * dh)
    for dy in range(dh):
        sy0 = dy * sh / dh
        sy1 = (dy + 1) * sh / dh
        iy0 = int(sy0)
        iy1 = min(sh - 1, int(sy1))
        for dx in range(dw):
            sx0 = dx * sw / dw
            sx1 = (dx + 1) * sw / dw
            ix0 = int(sx0)
            ix1 = min(sw - 1, int(sx1))
            acc = 0.0
            wt = 0.0
            for sy in range(iy0, iy1 + 1):
                wy = min(sy + 1.0, sy1) - max(float(sy), sy0)
                if wy <= 0.0:
                    continue
                row = sy * sw
                for sx in range(ix0, ix1 + 1):
                    wx = min(sx + 1.0, sx1) - max(float(sx), sx0)
                    if wx <= 0.0:
                        continue
                    w_px = wx * wy
                    acc += buf[row + sx] * w_px
                    wt += w_px
            v = int(round(acc / wt)) if wt > 0.0 else 0
            out[dy * dw + dx] = 0 if v < 0 else (255 if v > 255 else v)
    return dw, dh, out


def _encode_rle4(buf):
    """4-bit alpha + 4-bit run (1..16 px per byte); round-trip verified."""
    px = [(v + 8) // 17 for v in buf]
    out = bytearray()
    i, n = 0, len(px)
    while i < n:
        a = px[i]
        run = 1
        while i + run < n and px[i + run] == a and run < 16:
            run += 1
        out.append((a << 4) | (run - 1))
        i += run
    # Round-trip pixel count check
    assert sum((b & 15) + 1 for b in out) == n
    return bytes(out)


def _extract_stock_icons(main):
    meta = []
    blob = bytearray()
    for name, ids, target_h in STOCK_ICON_SPECS:
        parts = [_extract_stock_bmp(main, bid) for bid in ids]
        sw, sh, raw = _hstack_l8(parts) if len(parts) > 1 else parts[0]
        sw, sh, raw = _crop_tight_l8(sw, sh, raw)
        dw = max(1, round(sw * target_h / sh))
        dw, dh, scaled = _resize_area_l8(sw, sh, raw, dw, target_h)
        rle = _encode_rle4(scaled)
        meta.append((name, len(blob), dw, dh, len(rle)))
        blob.extend(rle)
    return meta, bytes(blob)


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
    icon_meta, icon_blob = _extract_stock_icons(main)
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
        print('#define Z8_FACE_STOCK_ICONS 1', file=f)
        print('#if defined(__ELF__) && defined(__aarch64__)', file=f)
        print('#define FACE_ICON_SEC __attribute__((section(".face_reid_p0.rodata.face_icons")))', file=f)
        print('#else', file=f)
        print('#define FACE_ICON_SEC', file=f)
        print('#endif', file=f)
        print('static const struct { uint16_t off; uint8_t w, h; } face_icon_meta[] FACE_ICON_SEC = {', file=f)
        for name, off, dw, dh, _ in icon_meta:
            print(f'  {{{off}u,{dw}u,{dh}u}}, /* {name} */', file=f)
        print('};', file=f)
        print('static const uint8_t face_icon_rle[] FACE_ICON_SEC = {', file=f)
        for j in range(0, len(icon_blob), 32):
            print(','.join(map(str, icon_blob[j:j+32]))+',', file=f)
        print('};', file=f)
    print(f'Face UI: {len(records)} HIF outlines, {len(icon_meta)} stock icons ({len(icon_blob)} B RLE4), 0 fallback bitmap bytes')


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('main', type=Path)
    p.add_argument('header', type=Path)
    p.add_argument('--extra', type=Path)
    p.add_argument('--host', action='store_true')
    args = p.parse_args()
    index(args.main.read_bytes(), args.extra, args.header, args.host)
