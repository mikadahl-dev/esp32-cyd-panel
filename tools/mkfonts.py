#!/usr/bin/env python3
"""Erzeugt src/fonts_gen.h: kantengeglättete VLW-Schriften (LovyanGFX) aus Inter / JetBrains Mono (OFL) und eine Icon-Schrift aus SVG-Pfaden des eigenen Design-Entwurfs.

Aufruf:  .venv/bin/python tools/mkfonts.py
"""
import io
import math
import os
import struct

from fontTools.ttLib import TTFont
from fontTools.varLib import instancer
from PIL import Image, ImageDraw, ImageFont
from svg.path import parse_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEXT = "".join(chr(c) for c in range(0x20, 0x7F)) + "äöüÄÖÜß°·–…↑↓"
DIGITS = "0123456789,.-–:/ %°C"

# Name, Familie, Gewicht, Größe (px), Zeichen
FONTS = [
    ("F_I16B", "Inter", 700, 16, TEXT),
    ("F_I13B", "Inter", 700, 13, TEXT),
    ("F_I18B", "Inter", 700, 18, TEXT),
    ("F_I12B", "Inter", 700, 12, TEXT),
    ("F_I12S", "Inter", 600, 12, TEXT),
    ("F_M24B", "JetBrainsMono", 700, 24, DIGITS),
    ("F_M15S", "JetBrainsMono", 600, 15, DIGITS),
    ("F_M14B", "JetBrainsMono", 700, 14, DIGITS),
    ("F_M12S", "JetBrainsMono", 600, 12, TEXT),
    ("F_M11S", "JetBrainsMono", 600, 11, TEXT),
    ("F_M10", "JetBrainsMono", 400, 10, TEXT),
]

# Icons (viewBox 0 0 24 24, Linien mit runden Enden): Code, Pfade, Größe px, Strichstärke
ICONS = [
    (0xE000, ["M3 12h4l3-8 4 16 3-8h4"], 16, 2.4),                                   # Puls (Monitor)
    (0xE001, ["M12 3v9", "M6.3 7.3a8 8 0 1 0 11.4 0"], 14, 2.4),                    # Power (Alle aus)
    (0xE002, ["M9 18h6", "M10 21h4",
              "M12 3a6 6 0 0 0-3.5 10.9c.6.5 1 1.2 1 2.1h5c0-.9.4-1.6 1-2.1A6 6 0 0 0 12 3z"], 11, 2.4),  # Birne klein
    (0xE003, ["M12 3l7 3v5c0 4.5-3 8.5-7 10-4-1.5-7-5.5-7-10V6l7-3z", "M9 12l2 2 4-4"], 11, 2.4),  # Schild (Tür)
    (0xE004, ["M15 5l-7 7 7 7"], 16, 2.6),                                            # Zurück
    (0xE005, ["M3 11l9-7 9 7", "M5 10v10h14V10"], 14, 2.4),                           # Haus
    (0xE006, ["M9 18h6", "M10 21h4",
              "M12 3a6 6 0 0 0-3.5 10.9c.6.5 1 1.2 1 2.1h5c0-.9.4-1.6 1-2.1A6 6 0 0 0 12 3z"], 14, 2.4),  # Birne
    (0xE007, ["M12 3l7 3v5c0 4.5-3 8.5-7 10-4-1.5-7-5.5-7-10V6l7-3z", "M12 8v5", "M12 16.5v.01"], 11, 2.4),  # Schild ! (Tür offen)
    (0xE008, ["M9 18h6", "M10 21h4",
              "M12 3a6 6 0 0 0-3.5 10.9c.6.5 1 1.2 1 2.1h5c0-.9.4-1.6 1-2.1A6 6 0 0 0 12 3z"], 34, 2.2),  # Birne groß
    (0xE009, ["M12 3v9", "M6.3 7.3a8 8 0 1 0 11.4 0"], 26, 2.4),                    # Power groß
    (0xE00A, ["M3 12h4l3-8 4 16 3-8h4"], 24, 2.4),                                   # Puls groß
    (0xE00B, ["M14 14.76V3.5a2.5 2.5 0 0 0-5 0v11.26a4.5 4.5 0 1 0 5 0z"], 24, 2.2),  # Thermometer
]

_cache = {}


def ttf(family, weight):
    key = (family, weight)
    if key not in _cache:
        f = TTFont(os.path.join(ROOT, "fonts", f"{family}.woff2"))
        f = instancer.instantiateVariableFont(f, {"wght": weight})
        f.flavor = None
        buf = io.BytesIO()
        f.save(buf)
        _cache[key] = buf.getvalue()
    return io.BytesIO(_cache[key])


def vlw(glyphs, size, ascent, descent):
    """glyphs: Liste (unicode, w, h, xAdvance, dY, dX, bitmap-bytes), sortiert nach unicode."""
    out = struct.pack(">6i", len(glyphs), 11, size, 0, ascent, descent)
    for u, w, h, adv, dy, dx, _ in glyphs:
        out += struct.pack(">7i", u, h, w, adv, dy, dx, 0)
    for g in glyphs:
        out += g[6]
    return out


def make_font(family, weight, size, chars):
    font = ImageFont.truetype(ttf(family, weight), size)
    glyphs = []
    for ch in sorted(set(chars), key=ord):
        adv = round(font.getlength(ch))
        l, t, r, b = font.getbbox(ch, anchor="ls")
        w, h = max(0, r - l), max(0, b - t)
        if ch == " " or w == 0 or h == 0:
            glyphs.append((ord(ch), 0, 0, adv, 0, 0, b""))
            continue
        im = Image.new("L", (w, h), 0)
        ImageDraw.Draw(im).text((-l, -t), ch, font=font, fill=255, anchor="ls")
        glyphs.append((ord(ch), w, h, adv, -t, l, im.tobytes()))
    asc, desc = font.getmetrics()
    return vlw(glyphs, size, asc, desc)


def make_icons():
    glyphs = []
    for code, paths, size, stroke in ICONS:
        ss = 8  # Überabtastung
        S = size * ss
        im = Image.new("L", (S, S), 0)
        d = ImageDraw.Draw(im)
        k = S / 24.0
        lw = stroke * k
        for p in paths:
            path = parse_path(p)
            pts = []
            for seg in path:
                n = max(2, int(seg.length() * 4)) if seg.length() > 0 else 2
                seg_pts = [seg.point(i / n) for i in range(n + 1)]
                if pts and abs(pts[-1] - seg_pts[0]) < 1e-6:
                    seg_pts = seg_pts[1:]
                elif pts:  # neuer Teilpfad (Move): bisherige Linie zeichnen
                    draw_poly(d, pts, k, lw)
                    pts = []
                pts += seg_pts
            draw_poly(d, pts, k, lw)
        im = im.resize((size, size), Image.LANCZOS)
        glyphs.append((code, size, size, size, size, 0, im.tobytes()))
    return vlw(glyphs, 34, 34, 0)


def draw_poly(d, pts, k, lw):
    if not pts:
        return
    xy = [(p.real * k, p.imag * k) for p in pts]
    r = lw / 2
    if len(xy) == 1 or (len(xy) == 2 and xy[0] == xy[1]):  # Punkt
        x, y = xy[0]
        d.ellipse((x - r, y - r, x + r, y + r), fill=255)
        return
    d.line(xy, fill=255, width=max(1, int(round(lw))))
    for x, y in xy:  # runde Enden und Ecken
        d.ellipse((x - r, y - r, x + r, y + r), fill=255)


def c_array(name, data):
    lines = [f"static const uint8_t {name}[] = {{"]
    for i in range(0, len(data), 24):
        lines.append("  " + ",".join(str(b) for b in data[i:i + 24]) + ",")
    lines.append("};")
    return "\n".join(lines)


def main():
    parts = ["// Automatisch erzeugt von tools/mkfonts.py – nicht von Hand ändern.",
             "// Schriften: Inter, JetBrains Mono (SIL Open Font License 1.1). Icons nach eigenem Design-Entwurf.",
             "#pragma once", "#include <stdint.h>", ""]
    total = 0
    for name, fam, wt, size, chars in FONTS:
        data = make_font(fam, wt, size, chars)
        total += len(data)
        parts.append(f"// {fam} {wt} {size}px, {len(set(chars))} Zeichen, {len(data)} Bytes")
        parts.append(c_array(name + "_vlw", data))
    data = make_icons()
    total += len(data)
    parts.append(f"// Icons, {len(ICONS)} Glyphen, {len(data)} Bytes")
    parts.append(c_array("F_ICON_vlw", data))
    with open(os.path.join(ROOT, "src", "fonts_gen.h"), "w") as f:
        f.write("\n".join(parts) + "\n")
    print(f"fonts_gen.h: {total} Bytes Schriftdaten")
    # Vorschau der Icons
    prev = Image.new("L", (len(ICONS) * 20, 20), 0)
    for i, (code, _, size, _) in enumerate(ICONS):
        g = Image.frombytes("L", (size, size), bytes(make_icons_glyph(code)))
        prev.paste(g, (i * 20 + 2, 2))
    prev.resize((prev.width * 4, prev.height * 4), Image.NEAREST).save("icons_preview.png")


def make_icons_glyph(code):
    data = make_icons()
    n = struct.unpack(">i", data[:4])[0]
    off = 24 + n * 28
    for i in range(n):
        u, h, w = struct.unpack(">3i", data[24 + i * 28:24 + i * 28 + 12])
        if u == code:
            return data[off:off + w * h]
        off += w * h


if __name__ == "__main__":
    main()
