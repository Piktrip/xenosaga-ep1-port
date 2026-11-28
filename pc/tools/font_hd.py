#!/usr/bin/env python3
"""Makes the HD font sheets (pc/README.md "HD fonts") in the style of the
upscaled movies' subtitles: a smooth white fill, no dark rim, and a soft
drop shadow.

    font_hd.py <sheet.png>... [-o mods/Replacements/textures/pc-port/soft-shadow]

<sheet.png>: a font sheet as hdtex_palettes.py writes it
(<texhash>-<palhash>-r640x768-00002a94.png): four grey levels, the
anti-aliasing of 2-bit glyphs, which the game draws all opaque (level 1, dark
grey, makes the black rim). Here a level is coverage (0, 1/3, 2/3, 1); the
coverage is upscaled 4x with Upscayl (ultrasharp-4x), its edge firmed a
little, and the sheet is written white with that coverage as alpha (0x80 =
opaque, the game's scale), with mip levels, as BC3 (DXT5) DDS: all white, so
the colour is exact and the alpha is a BC4 block, as clean as BC7 for one
channel, at a quarter of the size of RGBA8 (--rgba). The
glyphs stay in the same places.

The shadow is the game's own: it draws each glyph a second time, black, two
texels down and right. Replacements in a soft-shadow folder are sampled
two mip levels down for such black draws (pc_gs_gl.inc, hd_sample), which
blurs that copy into a soft shadow.

Needs Upscayl (or --upscaler/--models), Pillow and numpy.
"""
import argparse
import os
import struct
import subprocess
import tempfile

import numpy as np
from PIL import Image


def write_dds(path, levels):
    h, w = levels[0].shape[:2]
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    # CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|MIPMAPCOUNT
    struct.pack_into("<7I", hdr, 4, 124, 0x2100F, h, w, w * 4, 0, len(levels))
    struct.pack_into("<8I", hdr, 76, 32, 0x41, 0, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000)
    struct.pack_into("<I", hdr, 108, 0x401008)  # TEXTURE | COMPLEX | MIPMAP
    with open(path, "wb") as f:
        f.write(hdr)
        for lv in levels:
            f.write(np.ascontiguousarray(lv, dtype=np.uint8).tobytes())


def bc3_level(rgba):
    """BC3 (DXT5) of an image whose colour is all white: the colour half of
    each block is exact (white, indices 0), the alpha half is a BC4 block
    with the block's own min/max as endpoints (8-step mode)."""
    h, w = rgba.shape[:2]
    bh, bw = (h + 3) // 4, (w + 3) // 4
    a = np.zeros((bh * 4, bw * 4), np.float32)
    a[:h, :w] = rgba[..., 3]
    if h % 4 or w % 4:          # pad by repeating the edge
        a[h:, :w] = a[h - 1:h, :w]
        a[:, w:] = a[:, w - 1:w]
    blk = a.reshape(bh, 4, bw, 4).transpose(0, 2, 1, 3).reshape(bh, bw, 16)
    a0 = blk.max(axis=2)
    a1 = blk.min(axis=2)
    span = np.maximum(a0 - a1, 1e-6)
    # 8-step mode (a0 > a1): code 0 = a0, 1 = a1, 2..7 = a0 + (a1 - a0) * k / 7
    t = np.clip(np.round((a0[..., None] - blk) / span[..., None] * 7), 0, 7).astype(np.uint8)
    code = np.where(t == 0, 0, np.where(t == 7, 1, t + 1)).astype(np.uint64)
    flat = (a0 - a1) < 0.5
    code[flat] = 0
    bits = np.zeros((bh, bw), np.uint64)
    for i in range(16):
        bits |= code[..., i] << np.uint64(3 * i)
    out = np.zeros((bh, bw, 16), np.uint8)
    out[..., 0] = np.round(a0).astype(np.uint8)
    out[..., 1] = np.where(flat, np.round(a0), np.round(a1)).astype(np.uint8)
    for i in range(6):
        out[..., 2 + i] = ((bits >> np.uint64(8 * i)) & np.uint64(255)).astype(np.uint8)
    out[..., 8:10] = 0xFF       # colour 0 = white (565)
    out[..., 10:12] = 0xFF      # colour 1 = white
    out[..., 12:16] = 0         # all colour 0
    return out.tobytes()


def write_dds_bc3(path, levels):
    h, w = levels[0].shape[:2]
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    # CAPS|HEIGHT|WIDTH|PIXELFORMAT|MIPMAPCOUNT|LINEARSIZE
    struct.pack_into("<7I", hdr, 4, 124, 0xA1007, h, w, ((w + 3) // 4) * ((h + 3) // 4) * 16, 0, len(levels))
    struct.pack_into("<4I", hdr, 76, 32, 0x4, 0x35545844, 0)    # FOURCC "DXT5"
    struct.pack_into("<I", hdr, 108, 0x401008)
    with open(path, "wb") as f:
        f.write(hdr)
        for lv in levels:
            f.write(bc3_level(lv))


def mips(rgba):
    out = [rgba]
    cur = rgba.astype(np.float32)
    while min(cur.shape[:2]) > 1:
        h, w = cur.shape[0] // 2 * 2, cur.shape[1] // 2 * 2
        cur = cur[:h, :w].reshape(h // 2, 2, w // 2, 2, 4).mean(axis=(1, 3))
        out.append(np.clip(cur + 0.5, 0, 255).astype(np.uint8))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("sheets", nargs="+")
    ap.add_argument("-o", "--out", default="mods/Replacements/textures/pc-port/soft-shadow")
    ap.add_argument("--upscaler", default="/usr/share/upscayl/bin/upscayl-bin")
    ap.add_argument("--models", default=None)
    ap.add_argument("--model", default="ultrasharp-4x")
    ap.add_argument("--firm", type=float, default=1.6, help="edge contrast around 50%% coverage (1 = as upscaled)")
    ap.add_argument("--edge", type=float, default=0.35,
                    help="coverage that becomes the 50%% edge: lower is bolder (default 0.35, the weight the "
                         "game's opaque grey edge levels gave)")
    ap.add_argument("--preview", help="also save the coverage as PNGs in this folder")
    ap.add_argument("--rgba", action="store_true", help="uncompressed RGBA8 instead of BC3 (4x the size)")
    args = ap.parse_args()
    if not args.models:
        m = os.path.normpath(os.path.join(os.path.dirname(os.path.realpath(args.upscaler)), "..", "models"))
        args.models = m if os.path.isdir(m) else None
    os.makedirs(args.out, exist_ok=True)
    if args.preview:
        os.makedirs(args.preview, exist_ok=True)
    for path in args.sheets:
        src = np.asarray(Image.open(path).convert("RGBA"))
        h, w = src.shape[:2]
        level = np.where(src[..., 3] > 0, np.round(src[..., 0] / 85.0), 0)
        cov = (level / 3.0 * 255).astype(np.uint8)
        with tempfile.TemporaryDirectory() as tmp:
            i, o = os.path.join(tmp, "in.png"), os.path.join(tmp, "out.png")
            Image.fromarray(np.dstack([np.pad(cov, 4)] * 3)).save(i)
            cmd = [args.upscaler, "-i", i, "-o", o, "-n", args.model, "-s", "4", "-f", "png"]
            if args.models:
                cmd += ["-m", args.models]
            subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            up = np.asarray(Image.open(o).convert("L")).astype(np.float32)[16:16 + h * 4, 16:16 + w * 4] / 255
        up = np.clip((up - args.edge) * args.firm + 0.5, 0, 1)
        up[up < 0.02] = 0
        rgba = np.zeros((h * 4, w * 4, 4), np.uint8)
        rgba[..., :3] = 255
        rgba[..., 3] = np.round(up * 128).astype(np.uint8)
        name = os.path.splitext(os.path.basename(path))[0]
        (write_dds if args.rgba else write_dds_bc3)(os.path.join(args.out, name + ".dds"), mips(rgba))
        if args.preview:
            Image.fromarray((up * 255).astype(np.uint8)).save(os.path.join(args.preview, name + ".png"))
        print("%s.dds: %dx%d -> %dx%d" % (name, w, h, w * 4, h * 4))


if __name__ == "__main__":
    main()
