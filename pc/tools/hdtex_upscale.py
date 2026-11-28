#!/usr/bin/env python3
"""Upscales textures saved by XENO_PC_TEXTURE_DUMP into HD replacements
(pc/src/pc_gs_hdtex.inc; pc/README.md "Screen replacements").

    hdtex_upscale.py <dump.png>... [-o out_dir] [--model ultrasharp-4x] [--passes 1] [--scale 4]

Each <name>.png (raw GS texels: alpha 0x80 = opaque) becomes <out_dir>/<name>.dds,
uncompressed RGBA8. The colours are upscaled with Upscayl (--passes 4x
passes, then scaled to --scale times the original with Lanczos); the alpha
channel is scaled with Lanczos and kept in the game's units. out_dir
defaults to mods/Replacements/textures/pc-port.

Needs Upscayl (or --upscaler/--models), Pillow and numpy.
"""
import argparse
import os
import struct
import subprocess
import tempfile

import numpy as np
from PIL import Image


def write_dds(path, rgba):
    h, w = rgba.shape[:2]
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    # size, flags (CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT), height, width, pitch
    struct.pack_into("<7I", hdr, 4, 124, 0x100F, h, w, w * 4, 0, 1)
    # pixel format: size, flags (ALPHAPIXELS|RGB), fourcc, bits, R G B A masks
    struct.pack_into("<8I", hdr, 76, 32, 0x41, 0, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000)
    struct.pack_into("<I", hdr, 108, 0x1000)    # caps: TEXTURE
    with open(path, "wb") as f:
        f.write(hdr)
        f.write(np.ascontiguousarray(rgba, dtype=np.uint8).tobytes())


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("dumps", nargs="+")
    ap.add_argument("-o", "--out", default="mods/Replacements/textures/pc-port")
    ap.add_argument("--upscaler", default="/usr/share/upscayl/bin/upscayl-bin")
    ap.add_argument("--models", default=None)
    ap.add_argument("--model", default="ultrasharp-4x")
    ap.add_argument("--passes", type=int, default=1, help="4x upscaler passes (default 1)")
    ap.add_argument("--scale", type=int, default=4, help="final size over the original (default 4)")
    ap.add_argument("--preview", help="also save the colours as PNGs in this folder")
    ap.add_argument("--alpha", choices=("lanczos", "ai"), default="lanczos",
                    help="alpha channel: Lanczos (default) or the upscaler too (text with hard edges, the fonts)")
    args = ap.parse_args()
    if not args.models:
        m = os.path.normpath(os.path.join(os.path.dirname(os.path.realpath(args.upscaler)), "..", "models"))
        args.models = m if os.path.isdir(m) else None
    os.makedirs(args.out, exist_ok=True)
    if args.preview:
        os.makedirs(args.preview, exist_ok=True)
    def ai(rgb):
        """H x W x 3 uint8 -> upscaled PIL image at --scale (Upscayl passes + Lanczos)"""
        h, w = rgb.shape[:2]
        with tempfile.TemporaryDirectory() as tmp:
            cur = os.path.join(tmp, "in.png")
            # pad by 4 px of edge colour: the models darken image borders
            Image.fromarray(np.pad(rgb, ((4, 4), (4, 4), (0, 0)), mode="edge")).save(cur)
            for k in range(args.passes):
                out = os.path.join(tmp, "p%d.png" % k)
                cmd = [args.upscaler, "-i", cur, "-o", out, "-n", args.model, "-s", "4", "-f", "png"]
                if args.models:
                    cmd += ["-m", args.models]
                subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                cur = out
            up = Image.open(cur).convert("RGB")
            f = 4 ** args.passes
            up = up.crop((4 * f, 4 * f, (w + 4) * f, (h + 4) * f))
        return up.resize((w * args.scale, h * args.scale), Image.LANCZOS)

    for path in args.dumps:
        src = np.asarray(Image.open(path).convert("RGBA"))
        h, w = src.shape[:2]
        size = (w * args.scale, h * args.scale)
        rgb = np.asarray(ai(src[..., :3]))
        if args.alpha == "ai":
            # the game's alpha is 0..0x80: stretched to 0..255 for the model and back
            a2 = np.clip(src[..., 3].astype(np.int32) * 2, 0, 255).astype(np.uint8)
            up = np.asarray(ai(np.dstack([a2, a2, a2]))).astype(np.int32).mean(axis=2)
            alpha = np.clip((up + 1) / 2, 0, int(src[..., 3].max())).astype(np.uint8)
        else:
            alpha = np.asarray(Image.fromarray(src[..., 3]).resize(size, Image.LANCZOS))
        name = os.path.splitext(os.path.basename(path))[0] + ".dds"
        write_dds(os.path.join(args.out, name), np.dstack([rgb, alpha]))
        if args.preview:
            Image.fromarray(rgb).save(os.path.join(args.preview, os.path.splitext(name)[0] + ".png"))
        print("%s: %dx%d -> %dx%d" % (name, w, h, size[0], size[1]))


if __name__ == "__main__":
    main()
