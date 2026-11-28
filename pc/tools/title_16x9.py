#!/usr/bin/env python3
"""Makes the HD 16:9 title-screen picture for the PC port's screen
replacements (pc/src/pc_fbimg.c; pc/README.md "Screen replacements").

    title_16x9.py <dump.png> [out_dir]        # out_dir default: mods/Replacements/screens

<dump.png> is the game's 512x448 title picture as XENO_PC_SCREEN_DUMP saves it
(<hash>.png, 907032dcefb90a50 on the US disc). It is upscaled 4x with
Upscayl's upscayl-bin (digital-art-4x for the logo: clean edges;
high-fidelity-4x for the small copyright lines, the only model here that
keeps their letters), scaled to 1440x1080 (the picture's 4:3), and widened
to 1920x1080 without stretching the logo: only the two smooth gradient bands
at the sides are stretched out to the 16:9 edges, so the logo, the band's
inner edges and the twinkling particles the game draws over the bands stay
where they are on the 4:3 screen. Written as <out_dir>/<hash>-16x9.png
(widescreen) and <hash>-4x3.png (the HD picture for 4:3 mode).

Needs Upscayl (or --upscaler/--models), Pillow and numpy.
"""
import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

OUT_W, OUT_H, FG_W = 1920, 1080, 1440


def upscale(args, src, model, tmp):
    out = os.path.join(tmp, model + ".png")
    cmd = [args.upscaler, "-i", src, "-o", out, "-n", model, "-s", "4", "-f", "png"]
    if args.models:
        cmd += ["-m", args.models]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return np.asarray(Image.open(out).convert("RGB")).astype(np.float32)


def band_edges(src):
    """Columns (of the 512-wide picture) where the left gradient band ends and
    the right one starts: the last/first columns before anything that is not
    a plain vertical gradient (the logo)."""
    a = src.astype(np.float32)
    flat = a.std(axis=0).max(axis=1) < 6.0         # one colour from top to bottom (noise: ~3)
    w = a.shape[1]
    left = 0
    while left < w // 2 and flat[left]:
        left += 1
    right = w - 1
    while right > w // 2 and flat[right]:
        right -= 1
    return left - 2, right + 3                      # a little margin from the logo


def widen(img, l, r):
    """img: H x 1440 x 3. Columns [0, l) stretched to [0, l + pad), [r, 1440)
    to [r + pad, 1920), the middle moved by pad = 240: linear interpolation."""
    pad = (OUT_W - FG_W) // 2
    x = np.arange(OUT_W, dtype=np.float64) + 0.5
    src = np.where(x < l + pad, x * l / (l + pad),
                   np.where(x >= r + pad, r + (x - r - pad) * (FG_W - r) / (OUT_W - r - pad), x - pad)) - 0.5
    src = np.clip(src, 0, FG_W - 1)
    x0 = np.floor(src).astype(int)
    x1 = np.minimum(x0 + 1, FG_W - 1)
    f = (src - x0)[None, :, None]
    return img[:, x0] * (1 - f) + img[:, x1] * f


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("dump")
    ap.add_argument("out_dir", nargs="?", default="mods/Replacements/screens")
    ap.add_argument("--upscaler", default="/usr/share/upscayl/bin/upscayl-bin")
    ap.add_argument("--models", default=None, help="model folder (default: <upscaler>/../models)")
    ap.add_argument("--logo-model", default="digital-art-4x")
    ap.add_argument("--text-model", default="high-fidelity-4x")
    args = ap.parse_args()
    if not args.models:
        m = os.path.normpath(os.path.join(os.path.dirname(os.path.realpath(args.upscaler)), "..", "models"))
        args.models = m if os.path.isdir(m) else None

    src = np.asarray(Image.open(args.dump).convert("RGB"))
    h, w = src.shape[:2]
    if (w, h) != (512, 448):
        sys.exit("expected the 512x448 title picture, got %dx%d" % (w, h))
    with tempfile.TemporaryDirectory() as tmp:
        logo = upscale(args, args.dump, args.logo_model, tmp)
        text = upscale(args, args.dump, args.text_model, tmp)

    # the copyright lines (rows ~372-420, columns ~135-385 of the 512x448
    # picture, on plain white) from the text model, feathered over 12 px
    yy, xx = np.mgrid[0:h * 4, 0:w * 4].astype(np.float32) / 4
    def ramp(v, a, b, feather=3.0):
        return np.clip((v - a) / feather, 0, 1) * np.clip((b - v) / feather, 0, 1)
    m = (ramp(yy, 366, 426) * ramp(xx, 128, 392))[..., None]
    up = logo * (1 - m) + text * m

    img = np.asarray(Image.fromarray(np.clip(up + 0.5, 0, 255).astype(np.uint8)).resize(
        (FG_W, OUT_H), Image.LANCZOS)).astype(np.float32)
    l, r = band_edges(src)
    out = widen(img, l * FG_W / w, r * FG_W / w)
    os.makedirs(args.out_dir, exist_ok=True)
    base = os.path.join(args.out_dir, os.path.splitext(os.path.basename(args.dump))[0][:16])
    Image.fromarray(np.clip(out + 0.5, 0, 255).astype(np.uint8)).save(base + "-16x9.png", optimize=True)
    Image.fromarray(np.clip(img + 0.5, 0, 255).astype(np.uint8)).save(base + "-4x3.png", optimize=True)
    print("bands end at columns %d and %d of %d; wrote %s-16x9.png and -4x3.png" % (l, r, w, base))


if __name__ == "__main__":
    main()
