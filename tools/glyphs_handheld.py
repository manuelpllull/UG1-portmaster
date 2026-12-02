#!/usr/bin/env python3
"""Draws the Linux handhelds' button prompts: assets/glyphs_handheld.bin, from the Vita's assets/glyphs.bin.

The sheet keeps the Vita sheet's layout byte for byte (every glyph's set, size, place in the game's font textures,
offsets and advance: src/nfsu/prompts.cpp reads them), and redraws the glyphs that show PlayStation buttons:

    0x81..0x84  bottom, right, left, top face button: B, A, Y, X in a ring (the labels of Anbernic-style handhelds,
                whose buttons the port reads by position)
    0x86, 0x87  L1, R1 in a pill (the Vita's L and R)
    0x91, 0x93  L2, R2 in a pill (the Vita's rear touch halves; the triggers on Linux)

Start, Select, the D-pad and the sticks are generic and stay as drawn. Glyphs are alpha only (the game tints them),
white outlines like the Vita set. The letters are Arial Bold (Windows' arialbd.ttf).

    python tools/glyphs_handheld.py [--preview out.png]
"""
import argparse
import os
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "assets" / "glyphs.bin"
OUT = ROOT / "assets" / "glyphs_handheld.bin"
FONT = Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts" / "arialbd.ttf"
SS = 8                                  # supersampling

FACE = {0x81: "B", 0x82: "A", 0x83: "Y", 0x84: "X"}
PILL = {0x86: "L1", 0x87: "R1", 0x91: "L2", 0x93: "R2"}


def text_in(draw, box, text, size_px, fill):
    """Centres text (cap height size_px) in box, cut out (fill 0) or drawn."""
    font = ImageFont.truetype(str(FONT), int(size_px * 1.38))
    x0, y0, x1, y1 = draw.textbbox((0, 0), text, font=font)
    cx, cy = (box[0] + box[2]) / 2, (box[1] + box[3]) / 2
    draw.text((cx - (x0 + x1) / 2, cy - (y0 + y1) / 2), text, font=font, fill=fill)


def face(w, h, letter):
    """A ring with the letter inside, as the Vita's face buttons."""
    W, H = w * SS, h * SS
    im = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(im)
    line = max(1.0, w * 0.085) * SS
    pad = 0.6 * SS
    d.ellipse((pad, pad, W - pad, H - pad), outline=255, width=int(line))
    text_in(d, (0, 0, W, H), letter, H * 0.42, 255)
    return im.resize((w, h), Image.LANCZOS)


def pill(w, h, label):
    """A rounded pill with the label inside, as the Vita's L / R."""
    W, H = w * SS, h * SS
    im = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(im)
    line = max(1.0, h * 0.085) * SS
    top, bottom = H * 0.2, H * 0.8
    pad = 0.6 * SS
    d.rounded_rectangle((pad, top, W - pad, bottom), radius=(bottom - top) / 2, outline=255, width=int(line))
    text_in(d, (0, top, W, bottom), label, (bottom - top) * 0.5, 255)
    return im.resize((w, h), Image.LANCZOS)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--preview", help="also write the sheet as a PNG")
    args = parser.parse_args()
    data = bytearray(SOURCE.read_bytes())
    if data[:4] != b"NUGL":
        raise SystemExit("%s is not a glyph sheet" % SOURCE)
    version, count = struct.unpack_from("<HH", data, 4)
    if version != 1:
        raise SystemExit("glyph sheet version %d, expected 1" % version)
    redrawn = 0
    entries = []
    for i in range(count):
        e = 8 + i * 16
        code, glyph_set, w, h = data[e], data[e + 1], data[e + 2], data[e + 3]
        offset = struct.unpack_from("<I", data, e + 12)[0]
        entries.append((code, glyph_set, w, h, offset))
        if code in FACE:
            art = face(w, h, FACE[code])
        elif code in PILL:
            art = pill(w, h, PILL[code])
        else:
            continue
        data[offset:offset + w * h] = art.tobytes()
        redrawn += 1
    OUT.write_bytes(bytes(data))
    print("wrote %s: %d glyphs, %d redrawn" % (OUT, count, redrawn))
    if args.preview:
        sheet = Image.new("L", (64 * 19, 60 * 5), 40)
        column = {}
        for code, glyph_set, w, h, offset in entries:
            art = Image.frombytes("L", (w, h), bytes(data[offset:offset + w * h])).resize((w * 2, h * 2), Image.NEAREST)
            c = column.get(glyph_set, 0)
            column[glyph_set] = c + 1
            sheet.paste(art, (c * 64 + 2, glyph_set * 60 + 2))
        sheet.save(args.preview)


if __name__ == "__main__":
    main()
