#!/usr/bin/env python3
"""Draws the Xbox and Nintendo Switch button glyphs of the controller layout
option (pc/src/pc_buttons.c) and puts them into the game font.

    button_glyphs.py inc [-o pc/src/pc_buttons_glyphs.inc] [--preview x.png]
    button_glyphs.py sheets NEW_DUMP PACK_DIR -o OUT_DIR

The glyphs are plain vector shapes (circles, rounded rectangles, letters from
Noto Sans Bold), not copies of any controller artwork. Each is one font cell
(20x24 pixels, four grey levels) placed on the free cells 3717+ of sheet 3
(the placeholder squares after the last level-1 kanji, EUC CFD4+), so the game
draws them like any other character, tinted by the text colour:

  level 1 (dark grey)  the button body
  level 2              a thin rim
  level 3 (white)      the letter or symbol, which takes the button colour

"inc" writes the 2-bit cells as a C table for pc_buttons.c, which writes them
into the font image when a font is loaded (both fonts, every layout: the
font's texture hash then never depends on the setting).

"sheets" makes the HD font sheets for the patched font. The patched block-1
texture has a new hash, so its two HD sheets (one per CLUT, pc-port/soft-shadow)
need new files: NEW_DUMP is an XENO_PC_TEXTURE_DUMP folder (with
XENO_PC_TEXTURE_DUMP_PAL=1 XENO_PC_TEXTURE_DUMP_TBP=15360
XENO_PC_TEXTURE_DUMP_ALSO=14368) of the patched font, PACK_DIR holds the
existing HD sheets. Each new sheet is the old one that matches it outside the
new cells, with the HD glyphs painted into the cells of sheet 3; colour stays
white except in those cells (grey bodies), encoded as BC3 with mips like
pc/tools/font_hd.py.
"""
import argparse
import glob
import os
import re
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

FONT = "/usr/share/fonts/noto/NotoSans-Bold.ttf"
CELL_W, CELL_H = 20, 24
FIRST_CELL = 3717          # sheet 3, row 20, column 5 (EUC CFD4)

# (name, shape, label) in cell order; pc_buttons.c uses the same order.
GLYPHS = [
    ("xbox_a", "circle", "A"), ("xbox_b", "circle", "B"), ("xbox_x", "circle", "X"), ("xbox_y", "circle", "Y"),
    ("xbox_lb", "bumper", "LB"), ("xbox_rb", "bumper", "RB"), ("xbox_lt", "trigger", "LT"), ("xbox_rt", "trigger", "RT"),
    ("xbox_menu", "circle", "menu"), ("xbox_view", "circle", "view"),
    ("ns_a", "circle", "A"), ("ns_b", "circle", "B"), ("ns_x", "circle", "X"), ("ns_y", "circle", "Y"),
    ("ns_l", "bumper", "L"), ("ns_r", "bumper", "R"), ("ns_zl", "trigger", "ZL"), ("ns_zr", "trigger", "ZR"),
    ("ns_plus", "circle", "plus"), ("ns_minus", "circle", "minus"),
]


def render(shape, label, scale):
    """Grey (0..1) and alpha (0..1) of one glyph, CELL_W*scale x CELL_H*scale."""
    ss = 8                                   # supersampling
    k = scale * ss
    w, h = CELL_W * k, CELL_H * k
    body = Image.new("L", (w, h), 0)         # alpha of the button
    rim = Image.new("L", (w, h), 0)
    fg = Image.new("L", (w, h), 0)           # letter / symbol
    db, dr, df = ImageDraw.Draw(body), ImageDraw.Draw(rim), ImageDraw.Draw(fg)
    cx, cy = 10 * k, 12.5 * k
    if shape == "circle":
        r = 8.6 * k
        box = [cx - r, cy - r, cx + r, cy + r]
        db.ellipse(box, fill=255)
        dr.ellipse(box, fill=255)
        ri = r - 1.1 * k
        dr.ellipse([cx - ri, cy - ri, cx + ri, cy + ri], fill=0)
    else:
        # bumpers: a rounded bar; triggers: the same with a rounder top
        top, bot = 5.5 * k, 19.5 * k
        x0, x1 = 0.4 * k, 19.6 * k
        rad = 3 * k if shape == "bumper" else 6 * k
        db.rounded_rectangle([x0, top, x1, bot], rad, fill=255)
        dr.rounded_rectangle([x0, top, x1, bot], rad, fill=255)
        t = 1.1 * k
        dr.rounded_rectangle([x0 + t, top + t, x1 - t, bot - t], max(rad - t, 1), fill=0)
        cy = (top + bot) / 2
    if label == "plus" or label == "minus":
        s, t = 4.6 * k, 1.1 * k
        df.rectangle([cx - s, cy - t, cx + s, cy + t], fill=255)
        if label == "plus":
            df.rectangle([cx - t, cy - s, cx + t, cy + s], fill=255)
    elif label == "menu":                    # three lines
        s, t = 4.4 * k, 0.75 * k
        for dy in (-3.2, 0, 3.2):
            df.rectangle([cx - s, cy + dy * k - t, cx + s, cy + dy * k + t], fill=255)
    elif label == "view":                    # two overlapping windows
        t = 1.0 * k
        a = [cx - 4.6 * k, cy - 4.0 * k, cx + 1.8 * k, cy + 1.2 * k]
        b = [cx - 1.8 * k, cy - 1.2 * k, cx + 4.6 * k, cy + 4.0 * k]
        df.rectangle(a, fill=255)
        df.rectangle([a[0] + t, a[1] + t, a[2] - t, a[3] - t], fill=0)
        df.rectangle(b, fill=0)
        df.rectangle(b, fill=255)
        df.rectangle([b[0] + t, b[1] + t, b[2] - t, b[3] - t], fill=0)
    else:
        size = {1: 13.0, 2: 9.6}[len(label)] * k
        font = ImageFont.truetype(FONT, int(size))
        if len(label) == 2:                  # tighten the pair to fit the bar
            widths = [font.getlength(c) for c in label]
            gap = -0.5 * k
            total = sum(widths) + gap
            x = cx - total / 2
            for c, cw in zip(label, widths):
                df.text((x + cw / 2, cy + 0.2 * k), c, font=font, fill=255, anchor="mm")
                x += cw + gap
        else:
            df.text((cx, cy + 0.3 * k), label, font=font, fill=255, anchor="mm")
    small = (CELL_W * scale, CELL_H * scale)
    a = np.asarray(body.resize(small, Image.BOX), np.float32) / 255
    r = np.asarray(rim.resize(small, Image.BOX), np.float32) / 255
    f = np.asarray(fg.resize(small, Image.BOX), np.float32) / 255
    grey = np.clip(1 / 3 + r * (1 / 3) + f * (2 / 3), 0, 1)
    grey = grey * (1 - f) + f                # letter over rim over body
    return grey, a


def sd_levels(shape, label):
    grey, a = render(shape, label, 1)
    lv = np.clip(np.round(grey * 3), 1, 3).astype(np.uint8)
    lv[a < 0.5] = 0
    return lv


def cmd_inc(args):
    rows = []
    prev = []
    for name, shape, label in GLYPHS:
        lv = sd_levels(shape, label)
        prev.append(lv)
        rows.append("    /* %s */\n" % name + "".join(
            '    "%s"\n' % "".join(".:+#"[v] for v in row) for row in lv) + "    ,\n")
    with open(args.out, "w") as f:
        f.write("/* Generated by pc/tools/button_glyphs.py inc: the Xbox and Switch\n"
                " * button glyphs, one 20x24 font cell each, grey levels . : + # = 0..3. */\n")
        f.write("#define PC_BUTTON_GLYPH_COUNT %d\n" % len(GLYPHS))
        f.write("#define PC_BUTTON_GLYPH_FIRST_CELL %d\n" % FIRST_CELL)
        f.write("static const char pc_button_glyph_art[PC_BUTTON_GLYPH_COUNT][%d] = {\n" % (CELL_W * CELL_H + 1))
        f.write("".join(rows))
        f.write("};\n")
    if args.preview:
        pal = np.array([[40, 60, 90], [70, 70, 70], [170, 170, 170], [255, 255, 255]], np.uint8)
        strip = np.concatenate([np.pad(pal[lv], ((2, 2), (2, 2), (0, 0))) for lv in prev], axis=1)
        Image.fromarray(strip).resize((strip.shape[1] * 4, strip.shape[0] * 4), Image.NEAREST).save(args.preview)
        hd = []
        for name, shape, label in GLYPHS:
            g, a = render(shape, label, 4)
            hd.append(np.dstack([g * a * 255] * 3 + [np.full_like(a, 255)]).astype(np.uint8))
        Image.fromarray(np.concatenate(hd, axis=1)).save(os.path.splitext(args.preview)[0] + "_hd.png")
    print("wrote", args.out)


# ---- HD sheets ----

def dds_levels(path):
    data = open(path, "rb").read()
    h, w = struct.unpack_from("<2I", data, 12)
    nmip = max(1, struct.unpack_from("<I", data, 28)[0])
    fourcc = data[84:88]
    if fourcc != b"DXT5":
        raise SystemExit("%s: not BC3" % path)
    return h, w, nmip, data[128:]


def bc4_decode(blocks):
    """alpha of BC3 blocks (n, 16 bytes) -> (n, 16)"""
    a0 = blocks[:, 0].astype(np.int32)
    a1 = blocks[:, 1].astype(np.int32)
    bits = np.zeros(len(blocks), np.uint64)
    for i in range(6):
        bits |= blocks[:, 2 + i].astype(np.uint64) << np.uint64(8 * i)
    codes = np.stack([((bits >> np.uint64(3 * i)) & np.uint64(7)).astype(np.int32) for i in range(16)], axis=1)
    pal = np.zeros((len(blocks), 8), np.float32)
    pal[:, 0], pal[:, 1] = a0, a1
    big = a0 > a1
    for k in range(1, 7):
        pal[:, k + 1] = np.where(big, (a0 * (7 - k) + a1 * k) / 7.0, 0)
    for k in range(1, 5):
        pal[:, k + 1] = np.where(big, pal[:, k + 1], (a0 * (5 - k) + a1 * k) / 5.0)
    pal[:, 6] = np.where(big, pal[:, 6], 0)
    pal[:, 7] = np.where(big, pal[:, 7], 255)
    return np.round(np.take_along_axis(pal, codes, axis=1)).astype(np.uint8)


def decode_alpha_level(raw, w, h):
    bw, bh = (w + 3) // 4, (h + 3) // 4
    blocks = np.frombuffer(raw[:bw * bh * 16], np.uint8).reshape(-1, 16)
    a = bc4_decode(blocks).reshape(bh, bw, 4, 4).transpose(0, 2, 1, 3).reshape(bh * 4, bw * 4)
    return a[:h, :w], bw * bh * 16


def bc3_grey_level(rgba):
    """BC3 of an image whose colour is grey: font_hd.py's alpha block plus a
    BC1 block between the block's darkest and lightest grey."""
    from font_hd import bc3_level
    out = np.frombuffer(bc3_level(rgba), np.uint8).reshape(-1, 16).copy()
    h, w = rgba.shape[:2]
    bh, bw = (h + 3) // 4, (w + 3) // 4
    g = np.full((bh * 4, bw * 4), 255, np.float32)
    g[:h, :w] = rgba[..., 0]
    blk = g.reshape(bh, 4, bw, 4).transpose(0, 2, 1, 3).reshape(bh * bw, 16)
    lo, hi = blk.min(axis=1), blk.max(axis=1)
    todo = np.nonzero(lo < 255)[0]
    for i in todo:
        c0 = int(round(hi[i])) >> 3
        c1 = int(round(lo[i])) >> 3
        if c0 == c1:
            c1 = max(c0 - 1, 0) if c0 else 1
        v0, v1 = (c0 << 3) | (c0 >> 2), (c1 << 3) | (c1 >> 2)
        if c0 < c1:
            c0, c1, v0, v1 = c1, c0, v1, v0
        e0 = (c0 << 11) | ((c0 << 1) << 5) | c0
        e1 = (c1 << 11) | ((c1 << 1) << 5) | c1
        if e0 <= e1:                         # stay in 4-colour mode
            e0, e1 = max(e0, e1) + 1, min(e0, e1)
        pal = np.array([v0, v1, (2 * v0 + v1) / 3, (v0 + 2 * v1) / 3])
        idx = np.abs(blk[i][:, None] - pal[None, :]).argmin(axis=1)
        bits = 0
        for j, ix in enumerate(idx):
            bits |= int(ix) << (2 * j)
        out[i, 8:12] = np.frombuffer(struct.pack("<HH", e0, e1), np.uint8)
        out[i, 12:16] = np.frombuffer(struct.pack("<I", bits), np.uint8)
    return out.tobytes()


def write_dds_grey(path, levels):
    h, w = levels[0].shape[:2]
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    struct.pack_into("<7I", hdr, 4, 124, 0xA1007, h, w, ((w + 3) // 4) * ((h + 3) // 4) * 16, 0, len(levels))
    struct.pack_into("<4I", hdr, 76, 32, 0x4, 0x35545844, 0)
    struct.pack_into("<I", hdr, 108, 0x401008)
    with open(path, "wb") as f:
        f.write(hdr)
        for lv in levels:
            f.write(bc3_grey_level(lv))


NAME_RE = re.compile(r"^([0-9a-f]{16})-([0-9a-f]{16})-r640x768-00002a94\.png$")


def dump_sheets(folder):
    """{palhash: {texhash: sheet levels (768, 640)}} of a paletted dump folder."""
    out = {}
    for p in glob.glob(os.path.join(folder, "*-r640x768-00002a94.png")):
        m = NAME_RE.match(os.path.basename(p))
        if not m:
            continue
        a = np.asarray(Image.open(p).convert("RGBA"))
        lv = np.where(a[..., 3] > 0, np.round(a[..., 0] / 85.0), 0).astype(np.uint8)
        out.setdefault(m.group(2), {})[m.group(1)] = lv
    return out


def hd_coverage(path):
    """level-0 alpha of an HD sheet, 4x box-downsampled to the SD grid (0..1)"""
    h, w, nmip, raw = dds_levels(path)
    a, _ = decode_alpha_level(raw, w, h)
    return a.reshape(h // 4, 4, w // 4, 4).mean(axis=(1, 3)) / 128.0, (h, w, raw)


def cmd_sheets(args):
    """For every patched sheet in NEW_DUMP whose texture hash is not in the
    pack: find the pack's sheet of the same palette that matches it outside
    the glyph cells (by the HD sheet's own coverage), and write it under the
    new name, with the HD glyphs painted in where the dump shows them. The
    texture's other palette (the plane without glyphs) is written too, as a
    copy of the old sheet of that palette under the new texture hash."""
    from font_hd import mips
    new = dump_sheets(args.new_dump)
    os.makedirs(args.out, exist_ok=True)
    cells = []
    for i in range(len(GLYPHS)):
        c = FIRST_CELL + i
        cells.append(((c & 31) * CELL_W, ((c >> 5) & 31) * CELL_H))
    hd = [render(s, l, 4) for _, s, l in GLYPHS]
    pack = {}
    for p in glob.glob(os.path.join(args.pack, "*-r640x768-00002a94.dds")):
        t, pal = os.path.basename(p).split("-")[:2]
        pack.setdefault(pal, {})[t] = p
    pals = set(pack)
    for pal, texs in new.items():
        for nt, nlv in texs.items():
            if nt in pack.get(pal, {}):
                continue                     # unchanged texture
            mask = np.ones_like(nlv, bool)
            for x, y in cells:
                mask[y:y + CELL_H, x:x + CELL_W] = False
            best, score = None, -1.0
            for ot, path in pack.get(pal, {}).items():
                if any(ot in new.get(q, {}) for q in new):
                    continue                 # still in use: not the old one
                cov, _ = hd_coverage(path)
                agree = np.mean((cov[mask] > 0.25) == (nlv[mask] > 0))
                print("   %s %.4f" % (ot, agree))
                if agree > score:
                    best, score = ot, agree
            print("   candidates scored, best %s %.4f" % (best, score))
            if best is None or score < 0.90:
                print("%s-%s: no matching old sheet (best %.3f)" % (nt, pal, score))
                continue
            print("%s-%s: old %s (agreement %.4f)" % (nt, pal, best, score))
            for q in pals:
                src = pack[q].get(best)
                if not src:
                    continue
                h, w, nmip, raw = dds_levels(src)
                alpha, _ = decode_alpha_level(raw, w, h)
                rgba = np.zeros((h, w, 4), np.uint8)
                rgba[..., :3] = 255
                rgba[..., 3] = alpha
                if q == pal:
                    for (x, y), (g, a) in zip(cells, hd):
                        X, Y = x * 4, y * 4
                        rgba[Y:Y + CELL_H * 4, X:X + CELL_W * 4, :3] = np.round(g * 255)[..., None]
                        rgba[Y:Y + CELL_H * 4, X:X + CELL_W * 4, 3] = np.round(a * 128)
                name = "%s-%s-r640x768-00002a94.dds" % (nt, q)
                write_dds_grey(os.path.join(args.out, name), mips(rgba))
                print("  wrote %s%s" % (name, " (glyphs)" if q == pal else " (copy)"))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("inc")
    a.add_argument("-o", "--out", default="pc/src/pc_buttons_glyphs.inc")
    a.add_argument("--preview")
    b = sub.add_parser("sheets")
    b.add_argument("new_dump")
    b.add_argument("pack")
    b.add_argument("-o", "--out", required=True)
    args = ap.parse_args()
    (cmd_inc if args.cmd == "inc" else cmd_sheets)(args)


if __name__ == "__main__":
    main()
