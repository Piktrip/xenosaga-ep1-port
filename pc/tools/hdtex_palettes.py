#!/usr/bin/env python3
"""Makes a paletted texture's images for palettes it was not dumped with
(pc/README.md "Screen replacements"; the fonts: each texture is drawn through
two palettes, one per 2-bit half of its texels).

    hdtex_palettes.py <dump dir> -o <out dir> [--pal FILE.pal ...]

XENO_PC_TEXTURE_DUMP (with XENO_PC_TEXTURE_DUMP_PAL=1) saves, next to each
paletted texture, its indices (<texhash>[-r<w>x<h>]-<bits>.idx.png) and its
palette (<palhash>.pal: one AARRGGBB-in-memory hex word per line). For every
.idx.png and every .pal of the dump folder (plus --pal files) with the
right number of entries, this writes <texhash>-<palhash>[-r<w>x<h>]-<bits>.png,
the name a replacement of it needs, as hdtex_upscale.py takes it.

Standard library + Pillow + numpy.
"""
import argparse
import glob
import os

import numpy as np
from PIL import Image


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("dump")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--pal", nargs="*", default=[])
    args = ap.parse_args()
    pals = {}
    for p in glob.glob(os.path.join(args.dump, "*.pal")) + args.pal:
        words = [int(x, 16) for x in open(p).read().split()]
        pals[os.path.splitext(os.path.basename(p))[0]] = np.array(words, dtype=np.uint32)
    os.makedirs(args.out, exist_ok=True)
    for idx in sorted(glob.glob(os.path.join(args.dump, "*.idx.png"))):
        base = os.path.basename(idx)[:-len(".idx.png")]
        th, rest = base.split("-", 1)              # rest: [r<w>x<h>-]<bits>
        bits = int(rest.split("-")[-1], 16)
        n = 256 if (bits & 63) == 0x13 else 16 if (bits & 63) == 0x14 else 0
        if not n:
            continue
        ind = np.asarray(Image.open(idx).convert("L")).astype(np.int64)
        for ch, pal in pals.items():
            if len(pal) != n or ind.max() >= n:
                continue
            c = pal[ind]
            rgba = np.dstack([(c >> s) & 255 for s in (0, 8, 16, 24)]).astype(np.uint8)
            name = "%s-%s-%s.png" % (th, ch, rest)
            Image.fromarray(rgba, "RGBA").save(os.path.join(args.out, name))
            print(name)


if __name__ == "__main__":
    main()
