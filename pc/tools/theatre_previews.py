#!/usr/bin/env python3
"""Event Theatre preview pack: one 16:9 JPEG per scene.

  make_previews.py OUT.pak

Pre-rendered scenes: the best of four frames of the movie (mods/Original).
In-game scenes: the best of the three screenshots in previews-raw/. "Best" is
the brightest frame with the most detail. Pack: "XTPV", count, then per scene
a 16-byte key ("ev1010", "mv:1006") with offset and size, then the JPEGs.
"""
import io, json, os, struct, subprocess, sys
import numpy as np
from PIL import Image

MOVIES = os.environ.get("XENO_MOVIES_HD", "mods/Replacements/movies")  # the HD 16:9 set
MOVIES_SD = os.environ.get("XENO_MOVIES_SD", "mods/Original/movies")
W, H = 384, 216


def score(im):
    g = np.asarray(im.convert("L"), np.float32)
    return min(g.mean(), 110) + g.std()


def fit_hd(im):
    """16:9 frame of an HD movie: a slightly zoomed window that leaves out the
    burned-in subtitle line at the bottom."""
    w, h = im.size
    ch = int(h * 0.84)
    cw = int(ch * 16 / 9)
    x0, y0 = (w - cw) // 2, int(h * 0.02)
    return im.crop((x0, y0, x0 + cw, y0 + ch)).resize((W, H), Image.LANCZOS)


def fit(im, top_frac=None):
    """16:9 window of a 4:3 frame: centred, or from top_frac of the height
    (the movies: above their burned-in subtitle line)."""
    w, h = im.size
    ch = int(w * 9 / 16)
    if ch < h:
        top = (h - ch) // 2 if top_frac is None else int(h * top_frac)
        im = im.crop((0, top, w, top + ch))
    return im.resize((W, H), Image.LANCZOS)


def movie_frames(name):
    path = None
    for d in (MOVIES, MOVIES_SD):
        cand = [f for f in os.listdir(d) if f.lower() == name.lower() + ".mp4"]
        if cand:
            path = f"{d}/{cand[0]}"
            break
    if not path:
        return []
    dur = float(subprocess.check_output(["ffprobe", "-v", "error", "-show_entries", "format=duration",
                                         "-of", "csv=p=0", path]))
    out = []
    for frac in (0.2, 0.3, 0.4, 0.5, 0.6, 0.7):
        png = subprocess.run(["ffmpeg", "-v", "error", "-ss", str(dur * frac), "-i", path, "-frames:v", "1",
                              "-f", "image2pipe", "-vcodec", "png", "-"], stdout=subprocess.PIPE).stdout
        if png:
            out.append(Image.open(io.BytesIO(png)).convert("RGB"))
    return out


units = json.load(open("units.json"))
entries, missing = [], []
for u in units:
    if u["kind"] == "movie":
        key, frames = "mv:" + u["movie"], movie_frames(u["movie"])
    else:
        key = f"ev{u['event']}"
        frames = [Image.open(f"previews-raw/ev{u['event']:04d}_{k}.ppm").convert("RGB")
                  for k in range(3) if os.path.exists(f"previews-raw/ev{u['event']:04d}_{k}.ppm")]
    if not frames:
        missing.append(key)
        continue
    if u["kind"] == "movie":
        best = max((fit_hd(f) if f.size[0] * 9 == f.size[1] * 16 else fit(f, 0.05) for f in frames), key=score)
    else:
        best = fit(max(frames, key=score))
    buf = io.BytesIO()
    best.save(buf, "JPEG", quality=86)
    entries.append((key, buf.getvalue()))
    if os.environ.get("PREVIEW_DIR"):
        best.save(f"{os.environ['PREVIEW_DIR']}/{key.replace(':', '_')}.jpg", quality=86)

with open(sys.argv[1], "wb") as f:
    f.write(b"XTPV" + struct.pack("<I", len(entries)))
    off = 8 + len(entries) * 24
    for key, data in entries:
        f.write(key.encode().ljust(16, b"\0") + struct.pack("<II", off, len(data)))
        off += len(data)
    for _, data in entries:
        f.write(data)
print(len(entries), "previews,", "missing:", missing, file=sys.stderr)
