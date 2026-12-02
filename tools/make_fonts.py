#!/usr/bin/env python3
"""Smooth (anti-aliased) fonts for gif-buddy, like the car gauge's.

Renders each glyph with FreeType (via Pillow) at 16 coverage levels (4 bits)
so text has soft edges instead of the stair-steps of 1-bit U8g2 fonts. Sizes
are cap heights in pixels, matched to the U8g2 fonts they replace so the
layout stays the same.

Usage (needs Pillow and fontTools):  python3 tools/make_fonts.py
Writes include/fonts_aa.h. Fonts are Barlow (SIL Open Font License, fonts/barlow/OFL.txt).
"""
import sys
from pathlib import Path

from fontTools.ttLib import TTFont
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
FONTS = ROOT / "fonts"
OUT = ROOT / "include" / "fonts_aa.h"

DIGITS = "0123456789"
ASCII = "".join(chr(c) for c in range(32, 127))
DEGREE = "\x7f"


def face(path, fallback=None, **axes):
    return dict(path=FONTS / path, axes=axes, fallback=fallback)


BARLOW = face("barlow/Barlow-SemiBold.ttf")
COND = face("barlow/BarlowCondensed-SemiBold.ttf")

# name, face, cap height (px), characters  -- each replaces a U8g2 font
SPECS = [
    ("F_T10", BARLOW, 8,  ASCII),                 # helvB10
    ("F_T12", BARLOW, 9,  ASCII),                 # helvB12
    ("F_T14", BARLOW, 11, ASCII),                 # helvB14
    ("F_T18", BARLOW, 13, ASCII),                 # helvB18
    ("F_N42", COND, 42, DIGITS + "%"),            # logisoso42: loading %
    ("F_N50", COND, 50, DIGITS),                  # logisoso50: pairing code
    ("F_N58", COND, 58, "DNF"),                   # logisoso58: cube DNF
    ("F_N62", COND, 62, DIGITS + ":.+-"),         # logisoso62: timers
]


# ---- font loading ----------------------------------------------------------------

def load(desc, size):
    f = ImageFont.truetype(str(desc["path"]), size)
    if desc["axes"]:
        values = []
        for a in f.get_variation_axes():
            name = a["name"].decode() if isinstance(a["name"], bytes) else a["name"]
            tag = {"Weight": "wght", "Optical size": "opsz", "Optical Size": "opsz"}.get(name, name)
            values.append(desc["axes"].get(tag, a["default"]))
        f.set_variation_by_axes(values)
    return f


def cap_height(font):
    l, t, r, b = font.getbbox("H0", anchor="ls")
    return -t


def font_for_cap(desc, cap):
    size = cap * 1.4
    for _ in range(30):
        f = load(desc, round(size * 4) / 4)
        got = cap_height(f)
        if got == cap:
            return f
        size *= cap / max(got, 1)
    return load(desc, round(size))


def has_char(desc, ch, _cache={}):
    p = desc["path"]
    if p not in _cache:
        _cache[p] = TTFont(str(p)).getBestCmap()
    return ord(ch) in _cache[p]


def render(font, ch):
    real = "°" if ch == DEGREE else ch
    adv = font.getlength(real)
    size = int(font.size) + 1
    pad, base = size, 2 * size                 # room on every side of the pen
    canvas = Image.new("L", (int(adv) + 2 * pad, 3 * size), 0)
    ImageDraw.Draw(canvas).text((pad, base), real, font=font, fill=255, anchor="ls")
    box = canvas.getbbox()                     # the ink only
    if not box:
        return dict(w=0, h=0, x=0, y=0, adv=round(adv), px=[])
    x0, y0, x1, y1 = box
    img = canvas.crop(box)
    px = [(v * 15 + 127) // 255 for v in img.getdata()]   # 8-bit -> 4-bit coverage
    return dict(w=x1 - x0, h=y1 - y0, x=x0 - pad, y=y0 - base, adv=round(adv), px=px)


def ink_width(text, glyphs, first, digit_adv):
    """Same as inkExtent() in main.cpp: digits get equal slots, glyph centred."""
    x, left, right = 0, None, None
    for ch in text:
        i = ord(ch) - first
        if i < 0 or i >= len(glyphs) or not glyphs[i]["adv"]:
            continue
        g = glyphs[i]
        slot = digit_adv if ch.isdigit() else g["adv"]
        if g["w"]:
            gx = x + (slot - g["adv"]) // 2 + g["x"]
            left = gx if left is None else min(left, gx)
            right = gx + g["w"] if right is None else max(right, gx + g["w"])
        x += slot
    return 0 if left is None else right - left


# ---- generate ----------------------------------------------------------------------

def build_font(name, desc, cap, chars, checks, out):
    font = font_for_cap(desc, cap)
    fb = desc["fallback"]
    fb_font = font_for_cap(fb, cap) if fb else None
    first, last = min(map(ord, chars)), max(map(ord, chars))
    glyphs, bits, borrowed = [], [], []
    for code in range(first, last + 1):
        ch = chr(code)
        if ch not in chars:
            glyphs.append(dict(w=0, h=0, x=0, y=0, adv=0, off=0))
            continue
        real = "°" if ch == DEGREE else ch
        use = font
        if ch != " " and fb_font and not has_char(desc, real):
            use = fb_font
            borrowed.append(ch)
        g = render(use, ch)
        if g["w"] and g["adv"] <= 0:
            # Some LCD-style fonts (DSEG) give "." no width: it overlays the
            # previous digit's cell. Give it a narrow slot of its own instead.
            side = max(1, round(cap * 0.06))
            g["x"], g["adv"] = side, g["w"] + 2 * side
        g["off"] = len(bits)
        bits.extend(g["px"])
        glyphs.append(g)
    if len(bits) % 2:
        bits.append(0)
    packed = bytes((bits[i] << 4) | bits[i + 1] for i in range(0, len(bits), 2))
    digit_adv = max((glyphs[ord(d) - first]["adv"] for d in DIGITS if d in chars), default=0)

    problems = []
    for sample, limit in checks:
        w = ink_width(sample, glyphs, first, digit_adv)
        if w > limit:
            problems.append(f'"{sample}" is {w}px wide, layout allows {limit}px')

    axes = f" {desc['axes']}" if desc["axes"] else ""
    note = f", borrowed from {fb['path'].stem}: {''.join(borrowed)!r}" if borrowed else ""
    out.append(f"// {name}: {desc['path'].stem}{axes}, cap height {cap_height(font)} px, {len(packed)} bytes{note}")
    out.append(f"static const uint8_t {name}_bits[] = {{")
    for i in range(0, len(packed), 24):
        out.append("  " + ",".join(f"0x{b:02x}" for b in packed[i:i + 24]) + ",")
    out.append("};")
    out.append(f"static const AAGlyph {name}_glyphs[] = {{")
    for code, g in zip(range(first, last + 1), glyphs):
        label = "deg" if chr(code) == DEGREE else repr(chr(code))
        out.append(f"  {{{g['off']}, {g['w']}, {g['h']}, {g['x']}, {g['y']}, {g['adv']}}},  // {label}")
    out.append("};")
    out.append(f"static const AAFont {name} = {{{name}_bits, {name}_glyphs, {first}, {last - first + 1}, "
               f"{cap_height(font)}, {digit_adv}}};")
    out.append("")
    return len(packed), problems


def main():
    out = [
        "// Generated by tools/make_fonts.py - do not edit by hand.",
        "// Smooth 4-bit fonts made from Barlow (SIL Open Font License, fonts/barlow/OFL.txt).",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "struct AAGlyph { uint32_t off; uint16_t w, h; int16_t x, y; uint16_t adv; };",
        "struct AAFont { const uint8_t *bits; const AAGlyph *glyphs; uint8_t first, count; uint16_t cap, digitAdv; };",
        "",
    ]
    total = 0
    for name, desc, cap, chars in SPECS:
        size, _ = build_font(name, desc, cap, chars, [], out)
        total += size
    OUT.write_text("\n".join(out))
    print(f"wrote {OUT.relative_to(ROOT)} ({total / 1024:.0f} KB)")


if __name__ == "__main__":
    main()
