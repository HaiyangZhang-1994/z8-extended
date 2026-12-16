#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate Sony S&Q x Nikon Z8 native-style 110x44 OSD badge assets.

Visual DNA:
  - Left block (58x44): Nikon 2160-style 35mm filmstrip sprocket rails (top & bottom)
    framing bold Sony-style condensed "S&Q" lettering in pure white with crisp 2px
    black outer halo (matching Nikon Z8 HUD icons: 2160 P 30, FX, H.265 8-bit, A, MF).
  - Top-right header (52x16):
      * Slow (Overcrank):  "< SLOW" in Nikon Z8 gold (#FFD22E) with black outline
      * Fast (Undercrank): "FAST >" in cinema cyan (#5AE6FF) with black outline
  - Bottom-right pill (52x28):
      * Nikon-style inverted solid white rounded-sharp badge (2px black border) with
        bold knocked-out condensed black speed/rate label:
          24P, 25P, 30P, 50P, 60P (Overcrank playback fps)
          2X, 4X, 8X, 12X, 24X, 30X (Undercrank decimation factor)

Storage format (pure const .rodata, 0 writable globals, strict scalar decode):
  Each pixel is 1 byte (4-bit color-index/luma + 4-bit alpha) or 2-bit palette:
  Specifically:
    - Left badge (58x44 = 2552 B): packed byte = (gray4 << 4) | alpha4 (white/black/alpha)
    - Headers (2 x 52x16 = 1664 B): packed byte = (tint4 << 4) | alpha4
      (tint4=0 -> pure black outline, tint4=15 -> full header accent color)
    - Pills (11 x 52x28 = 16016 B -> RLE or 4-bit packed -> 2 pixels/byte or 1 byte/px = ~8 KiB)
  Total .rodata footprint: ~12 KiB (plenty of room in 116 KiB free .ext_menu bank!).
"""
from __future__ import annotations

import argparse
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont, ImageFilter

W_TOTAL = 110
H_TOTAL = 44
W_LEFT = 58
W_RIGHT = W_TOTAL - W_LEFT  # 52
H_HDR = 16
H_PILL = H_TOTAL - H_HDR    # 28

SS = 4  # 4x supersampling for ultra-crisp anti-aliased outlines

FONT_COND = "/System/Library/Fonts/Supplemental/DIN Condensed Bold.ttf"
FONT_ALT = "/System/Library/Fonts/Supplemental/DIN Alternate Bold.ttf"

# Mode IDs (must match sq_engine.h!)
PILL_LABELS = [
    ("24P", "SQ_MODE_SLOW_24P"),
    ("25P", "SQ_MODE_SLOW_25P"),
    ("30P", "SQ_MODE_SLOW_30P"),
    ("50P", "SQ_MODE_SLOW_50P"),
    ("60P", "SQ_MODE_SLOW_60P"),
    ("2x",  "SQ_MODE_FAST_2X"),
    ("4x",  "SQ_MODE_FAST_4X"),
    ("8x",  "SQ_MODE_FAST_8X"),
    ("12x", "SQ_MODE_FAST_12X"),
    ("24x", "SQ_MODE_FAST_24X"),
    ("30x", "SQ_MODE_FAST_30X"),
]

GOLD_RGB = (255, 210, 46)   # Nikon Z8 warm yellow-gold
CYAN_RGB = (96, 232, 255)   # Crisp cinema cyan
OFF_RGB  = (220, 224, 230)  # Clean Nikon silver-white for OFF dial-hold header


def make_outlined_layer(fg_mask: Image.Image, outline_px: int = 2) -> tuple[Image.Image, Image.Image]:
    """Given an SS-scaled grayscale mask (0..255), produce SS-scaled (fg_alpha, total_alpha)
    where total_alpha is dilated by outline_px*SS pixels for a crisp Nikon black border."""
    r = outline_px * SS
    # MaxFilter needs odd kernel size
    k = 2 * r + 1
    dilated = fg_mask.filter(ImageFilter.MaxFilter(k))
    # Smooth corner dilation slightly with a smaller box pass to round harsh square corners
    dilated = dilated.filter(ImageFilter.GaussianBlur(radius=0.9))
    # Harden alpha back for crisp pixel edges
    dilated = dilated.point(lambda p: 255 if p >= 96 else int(p * 255 / 96))
    return fg_mask, dilated


def render_left_sq() -> Image.Image:
    """Render 58x44 RGBA left block: Nikon filmstrip rails + Sony bold 'S&Q'."""
    W, H = W_LEFT * SS, H_TOTAL * SS
    fg = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(fg)

    # 1. Top and bottom Nikon 35mm filmstrip sprocket bars (matching 2160 icon DNA)
    # Bar height: 5px, sprockets punched out cleanly
    bar_x0, bar_x1 = 3 * SS, (W_LEFT - 3) * SS
    top_y0, top_y1 = 3 * SS, 8 * SS
    bot_y0, bot_y1 = (H_TOTAL - 8) * SS, (H_TOTAL - 3) * SS

    d.rectangle([bar_x0, top_y0, bar_x1, top_y1], fill=255)
    d.rectangle([bar_x0, bot_y0, bar_x1, bot_y1], fill=255)

    # Punch 6 crisp sprocket holes along each bar
    hole_w = 4 * SS
    hole_h = 3 * SS
    step = 8 * SS
    start_x = 6 * SS
    for i in range(6):
        hx0 = start_x + i * step
        hx1 = hx0 + hole_w
        if hx1 < bar_x1 - SS:
            d.rectangle([hx0, top_y0 + SS, hx1, top_y0 + SS + hole_h], fill=0)
            d.rectangle([hx0, bot_y0 + SS, hx1, bot_y0 + SS + hole_h], fill=0)

    # 2. Bold Sony-inspired condensed "S&Q" centered between sprocket rails
    # Draw S, &, Q with carefully tuned optical weights & kerning
    f_sq = ImageFont.truetype(FONT_COND, 29 * SS)
    f_amp = ImageFont.truetype(FONT_ALT, 21 * SS)

    # Measure each glyph tightly
    def glyph_crop(ch: str, font: ImageFont.FreeTypeFont) -> Image.Image:
        tmp = Image.new("L", (40 * SS, 40 * SS), 0)
        td = ImageDraw.Draw(tmp)
        td.text((4 * SS, 2 * SS), ch, font=font, fill=255)
        bb = tmp.getbbox()
        return tmp.crop(bb)

    g_s = glyph_crop("S", f_sq)
    g_a = glyph_crop("&", f_amp)
    g_q = glyph_crop("Q", f_sq)

    gap1 = int(1.8 * SS)
    gap2 = int(1.6 * SS)
    total_w = g_s.width + gap1 + g_a.width + gap2 + g_q.width
    cx = (W - total_w) // 2
    mid_y = (top_y1 + bot_y0) // 2

    # Align S and Q on exact center; tuck & slightly lower for Sony S&Q balance
    fg.paste(g_s, (cx, mid_y - g_s.height // 2), g_s)
    ax = cx + g_s.width + gap1
    fg.paste(g_a, (ax, mid_y - g_a.height // 2 + int(0.8 * SS)), g_a)
    qx = ax + g_a.width + gap2
    fg.paste(g_q, (qx, mid_y - g_q.height // 2 + int(0.5 * SS)), g_q)

    fg_m, tot_a = make_outlined_layer(fg, outline_px=2)

    # Also fill the dark filmstrip inner gutter between rails behind S&Q with subtle translucent black
    # so S&Q pops with maximum contrast over bright sky or color bars!
    bg_a = Image.new("L", (W, H), 0)
    bd = ImageDraw.Draw(bg_a)
    bd.rectangle([bar_x0 - SS, top_y0 - SS, bar_x1 + SS, bot_y1 + SS], fill=185)

    out_ss = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    px_fg = fg_m.load()
    px_ta = tot_a.load()
    px_bg = bg_a.load()
    px_o = out_ss.load()
    for y in range(H):
        for x in range(W):
            fa = px_fg[x, y]
            ta = max(px_ta[x, y], px_bg[x, y])
            if ta == 0:
                continue
            # White foreground over pure black outline/backing
            lum = int(fa * 255 / ta) if ta else 0
            if lum > 255:
                lum = 255
            px_o[x, y] = (lum, lum, lum, ta)

    return out_ss.resize((W_LEFT, H_TOTAL), Image.Resampling.LANCZOS)


def render_header(kind: str) -> Image.Image:
    """Render 52x16 header strip: 'slow' (<< SLOW in gold), 'fast' (FAST >> in cyan), or 'off' (< DIAL >)."""
    W, H = W_RIGHT * SS, H_HDR * SS
    fg = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(fg)

    f_txt = ImageFont.truetype(FONT_COND, 13 * SS)
    txt = "SLOW" if kind == "slow" else ("FAST" if kind == "fast" else "DIAL")

    tmp = Image.new("L", (W, H * 2), 0)
    ImageDraw.Draw(tmp).text((2 * SS, 2 * SS), txt, font=f_txt, fill=255)
    gt = tmp.crop(tmp.getbbox())

    cy = H // 2 + SS // 2

    def draw_chevrons(cx0: int, direction: int, count: int = 2):
        tw = 5 * SS
        hh = 4 * SS
        for k in range(count):
            bx = cx0 + k * (5 * SS)
            if direction < 0:
                pts = [(bx, cy), (bx + tw, cy - hh), (bx + tw, cy + hh)]
            else:
                pts = [(bx + tw, cy), (bx, cy - hh), (bx, cy + hh)]
            d.polygon(pts, fill=255)

    if kind == "off":
        aw = 5 * SS
        gap = 3 * SS
        total_w = aw + gap + gt.width + gap + aw
        x0 = (W - total_w) // 2
        draw_chevrons(x0, -1, count=1)
        fg.paste(gt, (x0 + aw + gap, cy - gt.height // 2), gt)
        draw_chevrons(x0 + aw + gap + gt.width + gap, +1, count=1)
    elif kind == "slow":
        ch_w = 10 * SS
        gap = 3 * SS
        total_w = ch_w + gap + gt.width
        x0 = (W - total_w) // 2
        draw_chevrons(x0, -1, count=2)
        fg.paste(gt, (x0 + ch_w + gap, cy - gt.height // 2), gt)
    else:
        ch_w = 10 * SS
        gap = 3 * SS
        total_w = ch_w + gap + gt.width
        x0 = (W - total_w) // 2
        fg.paste(gt, (x0, cy - gt.height // 2), gt)
        draw_chevrons(x0 + gt.width + gap, +1, count=2)

    fg_m, tot_a = make_outlined_layer(fg, outline_px=2)
    rgb = GOLD_RGB if kind == "slow" else (CYAN_RGB if kind == "fast" else OFF_RGB)
    out_ss = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    px_fg, px_ta, px_o = fg_m.load(), tot_a.load(), out_ss.load()
    for y in range(H):
        for x in range(W):
            ta = px_ta[x, y]
            if ta == 0:
                continue
            fa = px_fg[x, y]
            r = int(rgb[0] * fa / ta)
            g = int(rgb[1] * fa / ta)
            b = int(rgb[2] * fa / ta)
            px_o[x, y] = (min(255, r), min(255, g), min(255, b), ta)
    return out_ss.resize((W_RIGHT, H_HDR), Image.Resampling.LANCZOS)


def render_pill(label: str) -> Image.Image:
    """Render 52x28 Nikon-style inverted solid white badge box with bold knocked-out black text."""
    W, H = W_RIGHT * SS, H_PILL * SS

    # Outer black border box: x=1..50, y=1..25 (2px border around inner white pill)
    # Inner white pill: x=3..48, y=3..23
    pill_fg = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(pill_fg)
    px0, py0, px1, py1 = 3 * SS, 2 * SS, (W_RIGHT - 3) * SS, (H_PILL - 4) * SS
    d.rounded_rectangle([px0, py0, px1, py1], radius=2 * SS, fill=255)

    # Knock out crisp bold DIN Condensed digits/letters inside the white pill
    size = 21 * SS if len(label) <= 2 else 19 * SS
    f_num = ImageFont.truetype(FONT_COND, size)
    # Use lowercase 'x' rendered slightly smaller for '2x'..'30x', or 'P' slightly smaller for '24P'
    if label.endswith(("P", "x")):
        main_s, suf_s = label[:-1], label[-1]
        f_suf = ImageFont.truetype(FONT_COND, int(size * (0.86 if suf_s == "P" else 0.80)))
        t1 = Image.new("L", (W, H * 2), 0)
        ImageDraw.Draw(t1).text((2 * SS, 2 * SS), main_s, font=f_num, fill=255)
        g1 = t1.crop(t1.getbbox())
        t2 = Image.new("L", (W, H * 2), 0)
        ImageDraw.Draw(t2).text((2 * SS, 2 * SS), suf_s.upper() if suf_s == "P" else "×", font=f_suf, fill=255)
        g2 = t2.crop(t2.getbbox())
        sp = int(1.2 * SS)
        tw = g1.width + sp + g2.width
        cx = (px0 + px1 - tw) // 2
        cy = (py0 + py1) // 2
        # Punch out from white pill (fill=0 = pure black text inside white box!)
        pill_fg.paste(0, (cx, cy - g1.height // 2), g1)
        pill_fg.paste(0, (cx + g1.width + sp, cy - g2.height // 2 + (0 if suf_s == "P" else int(0.5 * SS))), g2)
    else:
        t1 = Image.new("L", (W, H * 2), 0)
        ImageDraw.Draw(t1).text((2 * SS, 2 * SS), label, font=f_num, fill=255)
        g1 = t1.crop(t1.getbbox())
        cx = (px0 + px1 - g1.width) // 2
        cy = (py0 + py1 - g1.height) // 2
        pill_fg.paste(0, (cx, cy), g1)

    # Outer 2px black border around the rounded pill
    outer = Image.new("L", (W, H), 0)
    od = ImageDraw.Draw(outer)
    od.rounded_rectangle([px0 - 2 * SS, py0 - 2 * SS, px1 + 2 * SS, py1 + 2 * SS], radius=3 * SS, fill=255)

    out_ss = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    px_fg, px_ot, px_o = pill_fg.load(), outer.load(), out_ss.load()
    for y in range(H):
        for x in range(W):
            ta = px_ot[x, y]
            if ta == 0:
                continue
            lum = px_fg[x, y]
            px_o[x, y] = (lum, lum, lum, ta)
    return out_ss.resize((W_RIGHT, H_PILL), Image.Resampling.LANCZOS)


def pack_gray_alpha(im: Image.Image) -> list[int]:
    """Pack RGBA grayscale-with-black-outline image into 1 byte/px: (luma4 << 4) | alpha4."""
    w, h = im.size
    px = im.load()
    out = []
    for y in range(h):
        for x in range(w):
            r, g, b, a = px[x, y]
            a4 = min(15, (a + 8) // 17)
            if a4 == 0:
                out.append(0)
            else:
                lum = (r * 77 + g * 150 + b * 29) >> 8
                l4 = min(15, (lum + 8) // 17)
                out.append((l4 << 4) | a4)
    return out


def pack_tint_alpha(im: Image.Image, rgb: tuple[int, int, int]) -> list[int]:
    """Pack tinted RGBA image into 1 byte/px: (tint4 << 4) | alpha4."""
    w, h = im.size
    px = im.load()
    max_c = max(rgb)
    out = []
    for y in range(h):
        for x in range(w):
            r, g, b, a = px[x, y]
            a4 = min(15, (a + 8) // 17)
            if a4 == 0:
                out.append(0)
            else:
                # Estimate tint ratio from brightest channel of accent RGB
                if rgb[0] == max_c:
                    t = r * 255 // rgb[0]
                elif rgb[1] == max_c:
                    t = g * 255 // rgb[1]
                else:
                    t = b * 255 // rgb[2]
                t4 = min(15, (min(255, t) + 8) // 17)
                out.append((t4 << 4) | a4)
    return out


def decode_preview(left_b: list[int], hdr_b: list[int], hdr_rgb: tuple[int, int, int], pill_b: list[int]) -> Image.Image:
    """Decode packed bytes using the exact C integer math so preview is bit-identical to camera OSD!"""
    im = Image.new("RGBA", (W_TOTAL, H_TOTAL), (0, 0, 0, 0))
    px = im.load()
    for y in range(H_TOTAL):
        for x in range(W_LEFT):
            v = left_b[y * W_LEFT + x]
            l4, a4 = v >> 4, v & 15
            c = l4 * 17
            px[x, y] = (c, c, c, a4 * 17)
        for x in range(W_RIGHT):
            if y < H_HDR:
                v = hdr_b[y * W_RIGHT + x]
                t4, a4 = v >> 4, v & 15
                r = (hdr_rgb[0] * t4 + 7) // 15
                g = (hdr_rgb[1] * t4 + 7) // 15
                b = (hdr_rgb[2] * t4 + 7) // 15
                px[W_LEFT + x, y] = (r, g, b, a4 * 17)
            else:
                v = pill_b[(y - H_HDR) * W_RIGHT + x]
                l4, a4 = v >> 4, v & 15
                c = l4 * 17
                px[W_LEFT + x, y] = (c, c, c, a4 * 17)
    return im


def fmt_c_array(name: str, data: list[int]) -> str:
    lines = [f"static const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 24):
        chunk = ",".join(str(b) for b in data[i:i + 24])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def render_menu_icon_72x36() -> Image.Image:
    """Render 72x36 8-bit grayscale Nikon native menu icon (matching 0x1159 / 0x1204 / 0x0fde):
    pure black (0) background, white (255) 35mm filmstrip sprocket rails framing bold 'S&Q'."""
    mw, mh = 72, 36
    W, H = mw * SS, mh * SS
    fg = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(fg)

    # Top and bottom 35mm filmstrip bars matching Nikon's 72x36 menu icon proportions (x=4..68, y=2..34)
    bx0, bx1 = 5 * SS, (mw - 5) * SS
    ty0, ty1 = 2 * SS, 6 * SS
    by0, by1 = (mh - 6) * SS, (mh - 2) * SS
    d.rectangle([bx0, ty0, bx1, ty1], fill=255)
    d.rectangle([bx0, by0, bx1, by1], fill=255)

    # Punch 6 crisp sprocket holes in each rail
    hw, hh, step = 4 * SS, 2 * SS, 9 * SS
    sx0 = 9 * SS
    for i in range(6):
        hx0 = sx0 + i * step
        if hx0 + hw <= bx1 - 2 * SS:
            d.rectangle([hx0, ty0 + SS, hx0 + hw, ty0 + SS + hh], fill=0)
            d.rectangle([hx0, by0 + SS, hx0 + hw, by0 + SS + hh], fill=0)

    # Bold condensed S&Q centered cleanly between rails
    f_sq = ImageFont.truetype(FONT_COND, 22 * SS)
    f_amp = ImageFont.truetype(FONT_ALT, 16 * SS)

    def gcrop(ch: str, font: ImageFont.FreeTypeFont) -> Image.Image:
        tmp = Image.new("L", (40 * SS, 40 * SS), 0)
        ImageDraw.Draw(tmp).text((4 * SS, 2 * SS), ch, font=font, fill=255)
        return tmp.crop(tmp.getbbox())

    gs = gcrop("S", f_sq)
    ga = gcrop("&", f_amp)
    gq = gcrop("Q", f_sq)
    g1, g2 = int(2.2 * SS), int(2.0 * SS)
    tw = gs.width + g1 + ga.width + g2 + gq.width
    cx = (W - tw) // 2
    mid_y = (ty1 + by0) // 2
    fg.paste(gs, (cx, mid_y - gs.height // 2), gs)
    ax = cx + gs.width + g1
    fg.paste(ga, (ax, mid_y - ga.height // 2 + int(0.6 * SS)), ga)
    qx = ax + ga.width + g2
    fg.paste(gq, (qx, mid_y - gq.height // 2 + int(0.4 * SS)), gq)

    return fg.resize((mw, mh), Image.Resampling.LANCZOS)


def render_fp_f2_icon_72x36() -> Image.Image:
    """Render 72x36 8-bit grayscale Nikon f2 native menu icon (0x810D, Registered face priority):
    pure black (0) background, white (255) AF corner brackets framing a crisp human head-and-shoulders
    silhouette with a sharp 5-point priority star at top-right (matching stock 0x1766 / 0x17F0 DNA)."""
    mw, mh = 72, 36
    W, H = mw * SS, mh * SS
    fg = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(fg)

    # 1. Clean human head-and-shoulders silhouette centered inside AF frame (cx=29)
    cx = 29 * SS
    # Head oval (y=7..18, clean 2px breathing gap below top AF rail)
    hrx, hry = int(5.0 * SS), int(5.4 * SS)
    hcy = int(12.6 * SS)
    d.ellipse([cx - hrx, hcy - hry, cx + hrx, hcy + hry], fill=255)

    # Smooth rounded shoulders dome (y=19.8..28.0, clipped cleanly above bottom AF rail!)
    srx, sry = int(10.0 * SS), int(8.6 * SS)
    scy = int(28.0 * SS)
    d.ellipse([cx - srx, scy - sry, cx + srx, scy + sry], fill=255)
    # Erase everything below y=28.0 so a crisp 2px black gap separates shoulders from bottom AF rail
    d.rectangle([0, 28 * SS, W, H], fill=0)

    # 2. Crisp pixel-aligned AF corner brackets (x=11..47, y=3..33, stroke=3px, arm=9x8px)
    bx0, bx1 = 11 * SS, 47 * SS
    by0, by1 = 3 * SS, 33 * SS
    t = 3 * SS
    arm_x = 9 * SS
    arm_y = 8 * SS

    # Top-left bracket
    d.rectangle([bx0, by0, bx0 + arm_x - 1, by0 + t - 1], fill=255)
    d.rectangle([bx0, by0, bx0 + t - 1, by0 + arm_y - 1], fill=255)
    # Top-right bracket
    d.rectangle([bx1 - arm_x, by0, bx1 - 1, by0 + t - 1], fill=255)
    d.rectangle([bx1 - t, by0, bx1 - 1, by0 + arm_y - 1], fill=255)
    # Bottom-left bracket
    d.rectangle([bx0, by1 - t, bx0 + arm_x - 1, by1 - 1], fill=255)
    d.rectangle([bx0, by1 - arm_y, bx0 + t - 1, by1 - 1], fill=255)
    # Bottom-right bracket
    d.rectangle([bx1 - arm_x, by1 - t, bx1 - 1, by1 - 1], fill=255)
    d.rectangle([bx1 - t, by1 - arm_y, bx1 - 1, by1 - 1], fill=255)

    # Replace the top right corner with a priority star.
    d.rectangle([37*SS, 0, W-1, 14*SS], fill=0)
    star = [(47,0),(49,6),(56,6),(51,10),(53,17),
            (47,13),(41,17),(43,10),(38,6),(45,6)]
    d.polygon([(x*SS,y*SS) for x,y in star], fill=255)
    return fg.resize((mw, mh), Image.Resampling.BOX)


def format_png_c_array(name: str, png_bytes: bytes, section_macro: str = "") -> str:
    sec = f" {section_macro}" if section_macro else ""
    lines = [f"static const uint8_t {name}[{len(png_bytes)}]{sec} = {{"]
    for i in range(0, len(png_bytes), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in png_bytes[i:i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def update_sq_imenu_pngs_header(hdr_path: Path, png13_bytes: bytes) -> None:
    """Update sq_imenu_pngs.h cleanly in-place to 14 PNGs (0x8100..0x810D) preserving 00..12 verbatim."""
    import re
    txt = hdr_path.read_text(encoding="utf-8")
    # Preserve arrays k_sq_imenu_png_00 .. k_sq_imenu_png_12 verbatim
    m_arrs = re.search(
        r"(static const uint8_t k_sq_imenu_png_00\[\d+\]\s*=\s*\{.*?static const uint8_t k_sq_imenu_png_12\[\d+\]\s*=\s*\{.*?\};)",
        txt,
        flags=re.DOTALL,
    )
    if not m_arrs:
        raise ValueError(f"Could not locate k_sq_imenu_png_00..12 in {hdr_path}")
    existing_arrays = m_arrs.group(1)

    sizes = [int(sz) for sz in re.findall(r"static const uint8_t k_sq_imenu_png_(?:0\d|1[012])\[(\d+)\]", existing_arrays)]
    if len(sizes) != 13:
        raise ValueError(f"Expected 13 existing PNG arrays, found {len(sizes)}")
    sizes.append(len(png13_bytes))

    out = [
        "/* Auto-generated 14 Nikon Z8 8-bit grayscale PNG icons:",
        " *   - 0x8100..0x810B: 88x36 S&Q Video i-menu tiles (12 modes)",
        " *   - 0x810C: 72x36 S&Q g2/g1 menu icon",
        " *   - 0x810D: 72x36 Registered Face Priority f2 menu icon (placed in Bank 29 .fp_f2_menu)",
        " */",
        "#ifndef Z8_SQ_IMENU_PNGS_H",
        "#define Z8_SQ_IMENU_PNGS_H",
        "#include <stdint.h>",
        "",
        "#define Z8_SQ_IMENU_BMP_BASE   0x8100u",
        "#define Z8_SQ_IMENU_BMP_COUNT  14u",
        "#define Z8_SQ_MENU_ICON_BMP    0x810Cu",
        "#ifndef Z8_FP_F2_MENU_ICON_BMP",
        "#define Z8_FP_F2_MENU_ICON_BMP 0x810Du",
        "#endif",
        "",
        "#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)",
        '#define Z8_FP_F2_PNG_RODATA __attribute__((section(".fp_f2_menu.rodata")))',
        "#else",
        "#define Z8_FP_F2_PNG_RODATA",
        "#endif",
        "",
        existing_arrays,
        "",
        format_png_c_array("k_sq_imenu_png_13", png13_bytes, "Z8_FP_F2_PNG_RODATA"),
        "",
        "static const uint8_t *const k_sq_imenu_png_ptrs[Z8_SQ_IMENU_BMP_COUNT] = {",
    ]
    for i in range(14):
        out.append(f"    k_sq_imenu_png_{i:02d},")
    out.append("};")
    out.append("")
    out.append("static const uint32_t k_sq_imenu_png_sizes[Z8_SQ_IMENU_BMP_COUNT] = {")
    for sz in sizes:
        out.append(f"    {sz}u,")
    out.append("};")
    out.append("")
    out.append("#endif /* Z8_SQ_IMENU_PNGS_H */")
    hdr_path.write_text("\n".join(out) + "\n", encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-header", type=Path, default=None)
    ap.add_argument("--preview-dir", type=Path, default=None)
    ap.add_argument("--bg-png", type=Path, default=None)
    ap.add_argument("--out-menu-png", type=Path, default=None)
    ap.add_argument("--out-fp-f2-png", type=Path, default=None)
    ap.add_argument("--update-imenu-pngs", type=Path, default=None)
    args = ap.parse_args()

    if args.out_fp_f2_png or args.update_imenu_pngs:
        import io
        im_f2 = render_fp_f2_icon_72x36()
        assert im_f2.size == (72, 36) and im_f2.mode == "L"
        buf = io.BytesIO()
        im_f2.save(buf, format="PNG", optimize=True)
        png13_bytes = buf.getvalue()
        if args.out_fp_f2_png:
            args.out_fp_f2_png.parent.mkdir(parents=True, exist_ok=True)
            args.out_fp_f2_png.write_bytes(png13_bytes)
            # Also save a crisp 6x zoomed preview right next to it on dark Nikon menu background
            zoom = Image.new("RGB", (72 * 6 + 32, 36 * 6 + 32), (24, 24, 24))
            fg_rgb = Image.merge("RGB", (im_f2, im_f2, im_f2)).resize((72 * 6, 36 * 6), Image.Resampling.NEAREST)
            zoom.paste(fg_rgb, (16, 16))
            zoom.save(args.out_fp_f2_png.with_name(args.out_fp_f2_png.stem + "_6x.png"))
            print(f"Saved 72x36 f2 icon 0x810D PNG: {args.out_fp_f2_png} ({len(png13_bytes)} B)")
        if args.update_imenu_pngs:
            update_sq_imenu_pngs_header(args.update_imenu_pngs, png13_bytes)
            print(f"Updated {args.update_imenu_pngs} with 14th icon k_sq_imenu_png_13 ({len(png13_bytes)} B)")
        if args.out_header is None and args.preview_dir is None:
            return

    if args.out_header is None or args.preview_dir is None:
        ap.error("--out-header and --preview-dir are required unless only --out-fp-f2-png/--update-imenu-pngs is passed")

    args.preview_dir.mkdir(parents=True, exist_ok=True)

    im_left = render_left_sq()
    im_slow = render_header("slow")
    im_fast = render_header("fast")
    im_off_hdr = render_header("off")
    left_b = pack_gray_alpha(im_left)
    slow_b = pack_tint_alpha(im_slow, GOLD_RGB)
    fast_b = pack_tint_alpha(im_fast, CYAN_RGB)
    off_hdr_b = pack_tint_alpha(im_off_hdr, OFF_RGB)
    off_pill_b = pack_gray_alpha(render_pill("OFF"))

    if args.out_menu_png:
        im_menu = render_menu_icon_72x36()
        im_menu.save(args.out_menu_png, format="PNG", optimize=True)
        print(f"Saved 72x36 native menu icon PNG: {args.out_menu_png} ({args.out_menu_png.stat().st_size} B)")

    pill_bytes: list[list[int]] = []
    previews: list[tuple[str, Image.Image]] = [("OFF", decode_preview(left_b, off_hdr_b, OFF_RGB, off_pill_b))]
    for idx, (lbl, sym) in enumerate(PILL_LABELS):
        im_p = render_pill(lbl)
        pb = pack_gray_alpha(im_p)
        pill_bytes.append(pb)
        is_slow = idx < 5
        dec = decode_preview(left_b, slow_b if is_slow else fast_b, GOLD_RGB if is_slow else CYAN_RGB, pb)
        previews.append((lbl, dec))

    # Build zoomed 3x contact sheet over dark, light, and color-bar backgrounds
    cols = 4
    rows = (len(previews) + cols - 1) // cols
    cell_w, cell_h = W_TOTAL * 3 + 24, H_TOTAL * 3 + 24
    sheet = Image.new("RGBA", (cols * cell_w, rows * cell_h), (28, 30, 34, 255))
    sd = ImageDraw.Draw(sheet)
    # Draw colorful stripes behind row 1 and bright gray behind row 2 to test outline contrast!
    colors = [(160, 160, 160), (160, 150, 0), (0, 150, 150), (0, 140, 0), (140, 0, 140), (150, 0, 0), (0, 0, 150)]
    for i in range(len(colors)):
        x0 = i * (sheet.width // len(colors))
        x1 = (i + 1) * (sheet.width // len(colors))
        sd.rectangle([x0, cell_h, x1, cell_h * 2], fill=colors[i] + (255,))
    sd.rectangle([0, cell_h * 2, sheet.width, sheet.height], fill=(225, 225, 225, 255))

    for idx, (lbl, dec) in enumerate(previews):
        r, c = divmod(idx, cols)
        big = dec.resize((W_TOTAL * 3, H_TOTAL * 3), Image.Resampling.NEAREST)
        sheet.alpha_composite(big, (c * cell_w + 12, r * cell_h + 12))
    sheet.save(args.preview_dir / "sq_icons_sheet_3x.png")

    # Composite onto actual Nikon Z8 Video LiveView screenshot if provided!
    if args.bg_png and args.bg_png.exists():
        bg = Image.open(args.bg_png).convert("RGBA")
        # Same placement formula as icon32_shoot_rect(1024, 682, x=24, y=98, w=110, h=44, center_x=54)
        # x = 24 * 1024 // 720 = 34 (or left=16 aligned with Nikon A icon!), y = 98 * 682 // 480 = 139
        bg_slow = bg.copy()
        bg_slow.alpha_composite(previews[0][1], (18, 136))  # 24P Slow
        bg_slow.save(args.preview_dir / "sq_on_z8_video_slow24p.png")

        bg_fast = bg.copy()
        bg_fast.alpha_composite(previews[6][1], (18, 136))  # 4x Fast
        bg_fast.save(args.preview_dir / "sq_on_z8_video_fast4x.png")

    # Emit pure-const C header
    total_bytes = len(left_b) + len(slow_b) + len(fast_b) + len(off_hdr_b) + len(off_pill_b) + sum(len(p) for p in pill_bytes)
    hdr = [
        "/* Auto-generated by gen_sq_icons.py — Sony S&Q x Nikon Z8 110x44 RGBA8 OSD assets.",
        " * Pure const .rodata, zero writable statics, strict scalar decode.",
        f" * Total .rodata footprint: {total_bytes} bytes.",
        " */",
        "#ifndef Z8_SQ_ICON_ASSETS_H",
        "#define Z8_SQ_ICON_ASSETS_H",
        "#include <stdint.h>",
        "",
        f"#define SQ_ICON_W       {W_TOTAL}u",
        f"#define SQ_ICON_H       {H_TOTAL}u",
        f"#define SQ_ICON_W_LEFT  {W_LEFT}u",
        f"#define SQ_ICON_W_RIGHT {W_RIGHT}u",
        f"#define SQ_ICON_H_HDR   {H_HDR}u",
        f"#define SQ_ICON_H_PILL  {H_PILL}u",
        f"#define SQ_ICON_PILLS   {len(pill_bytes)}u",
        f"#define SQ_ICON_GOLD_R  {GOLD_RGB[0]}u",
        f"#define SQ_ICON_GOLD_G  {GOLD_RGB[1]}u",
        f"#define SQ_ICON_GOLD_B  {GOLD_RGB[2]}u",
        f"#define SQ_ICON_CYAN_R  {CYAN_RGB[0]}u",
        f"#define SQ_ICON_CYAN_G  {CYAN_RGB[1]}u",
        f"#define SQ_ICON_CYAN_B  {CYAN_RGB[2]}u",
        f"#define SQ_ICON_OFF_R   {OFF_RGB[0]}u",
        f"#define SQ_ICON_OFF_G   {OFF_RGB[1]}u",
        f"#define SQ_ICON_OFF_B   {OFF_RGB[2]}u",
        "",
        fmt_c_array("k_sq_icon_left", left_b),
        "",
        fmt_c_array("k_sq_icon_hdr_slow", slow_b),
        "",
        fmt_c_array("k_sq_icon_hdr_fast", fast_b),
        "",
        fmt_c_array("k_sq_icon_hdr_off", off_hdr_b),
        "",
        fmt_c_array("k_sq_icon_pill_off", off_pill_b),
        "",
        f"static const uint8_t k_sq_icon_pills[{len(pill_bytes)}][{W_RIGHT * H_PILL}] = {{",
    ]
    for idx, pb in enumerate(pill_bytes):
        hdr.append(f"    /* [{idx}] {PILL_LABELS[idx][0]} ({PILL_LABELS[idx][1]}) */ {{")
        for i in range(0, len(pb), 24):
            hdr.append("        " + ",".join(str(b) for b in pb[i:i + 24]) + ",")
        hdr.append("    },")
    hdr.append("};")
    hdr.append("")
    hdr.append("#endif /* Z8_SQ_ICON_ASSETS_H */")
    args.out_header.write_text("\n".join(hdr) + "\n")
    print(f"Generated {args.out_header} ({total_bytes} B .rodata) and previews in {args.preview_dir}")


if __name__ == "__main__":
    main()
