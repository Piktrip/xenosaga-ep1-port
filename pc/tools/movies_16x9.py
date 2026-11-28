#!/usr/bin/env python3
"""Makes 16:9 1920x1080 replacement movies for the PC port (pc/README.md
"Movies"): each 4:3 movie is upscaled with an AI upscaler (Upscayl's
upscayl-bin, or realesrgan-ncnn-vulkan), scaled to 1440x1080 and centred
unstretched, with a soft blend of a few pixels at its left and right edges
over a heavily blurred, scaled-up copy of the same frame that fills the
sides. Every frame is kept one for one at the original frame rate and the
original sound is copied, so captions and in-scene timing still line up.

    movies_16x9.py                                  # all of mods/Original/movies -> mods/Replacements/movies
    movies_16x9.py --only PROLOGUE,1005             # some
    movies_16x9.py --only 1005 --seconds 10 --out /tmp/test   # a quick test clip
    movies_16x9.py --src DIR --out DIR --work DIR   # other folders
    movies_16x9.py --disc game/disc.iso             # movies missing from --src come from the disc (pss2mp4.py)

It is resumable: a movie whose <NAME>.mp4 is already in --out is skipped
(--force redoes it), and a file only appears there once it is complete and
checked. Intermediate frames live in --work (a few GB at a time; deleted as
the movie is encoded). Progress, speed and an estimate of the time left are
printed and appended to <work>/progress.log.

Upscaler: by default /usr/share/upscayl/bin/upscayl-bin (the Upscayl
package) with its "upscayl-lite-4x" model: about 13 frames/s for these
512x448 movies on an RTX 3080 (~10-11 hours for all 110), where
"upscayl-standard-4x" (Real-ESRGAN x4plus) manages 1.3 frames/s. --model
picks another, --upscaler/--models another binary and model folder
(realesrgan-ncnn-vulkan works: e.g. --model realesr-animevideov3).

Needs ffmpeg/ffprobe (with libx264) and a Vulkan GPU. Standard library only.
"""
import argparse
import os
import shutil
import subprocess
import sys
import threading
import time

OUT_W, OUT_H = 1920, 1080
FG_W = OUT_H * 4 // 3  # 1440: the 4:3 picture at full height
EXTS = (".mp4", ".mkv", ".webm", ".mov", ".m4v", ".avi")
UPSCALERS = [
    "/usr/share/upscayl/bin/upscayl-bin",
    "/opt/Upscayl/resources/bin/upscayl-bin",
    "/usr/lib/upscayl/resources/bin/upscayl-bin",
]


def log(args, msg):
    line = time.strftime("%Y-%m-%d %H:%M:%S ") + msg
    print(line, flush=True)
    with open(os.path.join(args.work, "progress.log"), "a") as f:
        f.write(line + "\n")


def hms(s):
    s = int(max(s, 0))
    return "%d:%02d:%02d" % (s // 3600, s // 60 % 60, s % 60)


def probe(path):
    """Video frame rate, frame count, duration and whether there is sound."""
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries",
         "stream=codec_type,r_frame_rate,nb_frames:format=duration", "-of", "default=nw=0", path],
        capture_output=True, text=True, check=True).stdout
    info = {"fps": None, "frames": 0, "audio": False, "duration": 0.0}
    cur = {}
    for line in out.splitlines() + ["[/STREAM]"]:
        if line == "[/STREAM]":
            if cur.get("codec_type") == "video" and info["fps"] is None:
                info["fps"] = cur.get("r_frame_rate")
                info["frames"] = int(cur["nb_frames"]) if cur.get("nb_frames", "N/A").isdigit() else 0
            elif cur.get("codec_type") == "audio":
                info["audio"] = True
            cur = {}
        elif line.startswith("duration="):
            try:
                info["duration"] = float(line[9:])
            except ValueError:
                pass
        elif "=" in line:
            k, v = line.split("=", 1)
            cur[k] = v
    if not info["fps"]:
        raise RuntimeError("no video stream in " + path)
    if not info["frames"]:
        num, den = info["fps"].split("/")
        info["frames"] = int(round(info["duration"] * int(num) / int(den)))
    return info


def find_movies(args):
    """{NAME: source path} for the movies in --src (and on the disc with --disc)."""
    movies = {}
    if os.path.isdir(args.src):
        for fn in sorted(os.listdir(args.src)):
            base, ext = os.path.splitext(fn)
            if ext.lower() in EXTS and base not in movies:
                movies[base] = os.path.join(args.src, fn)
    if args.disc:
        tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pss2mp4.py")
        listing = subprocess.run([sys.executable, tool, args.disc, "--list"],
                                 capture_output=True, text=True, check=True).stdout
        for line in listing.splitlines():
            parts = line.split()
            name = parts[0] if len(parts) == 3 and parts[2] == "MB" else ""
            if name and name.upper() == name and not any(m.upper() == name for m in movies):
                movies[name] = None  # converted from the disc when its turn comes
    return movies


def disc_source(args, name):
    d = os.path.join(args.work, "_disc")
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, name + ".mp4")
    if not os.path.exists(path):
        tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pss2mp4.py")
        subprocess.run([sys.executable, tool, args.disc, d, "--copy", "--only", name], check=True)
    return path


def make_mask(args):
    """Alpha for the 1440x1080 picture: opaque, fading to clear over the
    outermost --feather pixels on the left and right."""
    path = os.path.join(args.work, "mask_%d.png" % args.feather)
    if not os.path.exists(path):
        f = max(args.feather, 1)
        expr = "255*clip((min(X,W-1-X)+0.5)/%d,0,1)" % f
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i",
                        "color=white:s=%dx%d,format=gray" % (FG_W, OUT_H),
                        "-vf", "geq=lum='%s'" % expr, "-frames:v", "1", path], check=True)
    return path


def filter_graph(args):
    # background: the frame scaled to cover 16:9 (cropped top and bottom),
    # blurred at quarter size (cheap, and very soft once scaled back up), dimmed
    bw, bh = OUT_W // 4, OUT_H // 4
    dim = args.bg_dim
    bg = ("scale=%d:%d:flags=area,crop=%d:%d,gblur=sigma=%g:steps=3,"
          "colorchannelmixer=rr=%g:gg=%g:bb=%g,scale=%d:%d:flags=bicubic,format=rgba"
          % (bw, bw * 3 // 4, bw, bh, args.blur, dim, dim, dim, OUT_W, OUT_H))
    return (
        "[0:v]split[a][b];"
        "[a]scale=%d:%d:flags=lanczos,format=rgba[fg0];"
        "[1:v]format=gray[m];[fg0][m]alphamerge[fg];"
        "[b]%s[bg];"
        "[bg][fg]overlay=%d:0:format=rgb,setsar=1,"
        "scale=out_color_matrix=bt601:out_range=tv,format=yuv420p[v]"
        % (FG_W, OUT_H, bg, (OUT_W - FG_W) // 2))


class Upscaler:
    """Runs the upscaler over chunk directories, --jobs at a time, at most
    `ahead` chunks in front of the encoder so the work folder stays small."""

    def __init__(self, args, chunks, src_dir, up_dir):
        self.args, self.chunks, self.src_dir, self.up_dir = args, chunks, src_dir, up_dir
        self.done = [False] * len(chunks)
        self.error = None
        self.fed = 0  # chunks the encoder has finished with
        self.next = 0
        self.cv = threading.Condition()
        self.procs = set()
        self.threads = [threading.Thread(target=self.worker, daemon=True) for _ in range(args.jobs)]
        for t in self.threads:
            t.start()

    def worker(self):
        a = self.args
        while True:
            with self.cv:
                while (self.next < len(self.chunks) and self.next >= self.fed + a.jobs * 2
                       and self.error is None):
                    self.cv.wait()
                if self.next >= len(self.chunks) or self.error is not None:
                    return
                i = self.next
                self.next += 1
            src = os.path.join(self.src_dir, "c%04d" % i)
            dst = os.path.join(self.up_dir, "c%04d" % i)
            os.makedirs(dst, exist_ok=True)
            cmd = [a.upscaler, "-i", src, "-o", dst, "-n", a.model, "-s", "4", "-f", "png",
                   "-j", "2:2:4", "-g", str(a.gpu)]
            if a.models:
                cmd += ["-m", a.models]
            with open(os.path.join(self.up_dir, "upscaler.log"), "ab") as lf:
                p = subprocess.Popen(cmd, stdout=lf, stderr=lf)
                with self.cv:
                    self.procs.add(p)
                rc = p.wait()
                with self.cv:
                    self.procs.discard(p)
            got = len(os.listdir(dst))
            with self.cv:
                if got != len(self.chunks[i]):
                    self.error = "upscaler failed on chunk %d (exit %d, %d of %d frames; see %s)" % (
                        i, rc, got, len(self.chunks[i]), os.path.join(self.up_dir, "upscaler.log"))
                else:
                    self.done[i] = True
                    shutil.rmtree(src, ignore_errors=True)
                self.cv.notify_all()

    def wait_chunk(self, i):
        with self.cv:
            while not self.done[i] and self.error is None:
                self.cv.wait()
            if self.error:
                raise RuntimeError(self.error)

    def release(self, i):
        shutil.rmtree(os.path.join(self.up_dir, "c%04d" % i), ignore_errors=True)
        with self.cv:
            self.fed = i + 1
            self.cv.notify_all()

    def stop(self):
        with self.cv:
            if self.error is None:
                self.error = "stopped"
            for p in self.procs:
                p.kill()
            self.cv.notify_all()


def convert(args, name, src, stats):
    info = probe(src)
    work = os.path.join(args.work, name)
    shutil.rmtree(work, ignore_errors=True)
    src_dir, up_dir = os.path.join(work, "src"), os.path.join(work, "up")
    os.makedirs(src_dir)
    os.makedirs(up_dir)
    t0 = time.time()

    # 1. every frame as PNG, one for one (no frame rate conversion)
    cmd = ["ffmpeg", "-v", "error", "-i", src, "-map", "0:v:0", "-fps_mode", "passthrough"]
    if args.seconds:
        cmd += ["-t", str(args.seconds)]
    subprocess.run(cmd + [os.path.join(src_dir, "%06d.png")], check=True)
    frames = sorted(os.listdir(src_dir))
    n = len(frames)
    if not args.seconds and abs(n - info["frames"]) > 1:
        log(args, "%s: warning: %d frames decoded, %d expected" % (name, n, info["frames"]))
    chunks = [frames[i:i + args.chunk] for i in range(0, n, args.chunk)]
    for i, c in enumerate(chunks):
        d = os.path.join(src_dir, "c%04d" % i)
        os.makedirs(d)
        for fn in c:
            os.rename(os.path.join(src_dir, fn), os.path.join(d, fn))

    # 2. upscale chunks on the GPU while 3. the encoder composes and encodes
    # them (video only: the frame limit would also cut the sound, which in
    # some movies runs on for most of a second after the last frame)
    tmp_vid = os.path.join(work, name + ".video.mp4")
    tmp_out = os.path.join(work, name + ".mp4")
    enc = ["ffmpeg", "-v", "error", "-y",
           "-f", "image2pipe", "-framerate", info["fps"], "-c:v", "png", "-i", "-",
           "-loop", "1", "-i", make_mask(args)]
    enc += ["-filter_complex", filter_graph(args), "-map", "[v]", "-frames:v", str(n)]
    enc += ["-c:v", "libx264", "-preset", args.preset, "-crf", str(args.crf),
            "-profile:v", "high", "-level", "4.1", "-pix_fmt", "yuv420p",
            "-colorspace", "smpte170m", "-color_primaries", "smpte170m",
            "-color_trc", "smpte170m", "-color_range", "tv",
            tmp_vid]
    up = Upscaler(args, chunks, src_dir, up_dir)
    p = subprocess.Popen(enc, stdin=subprocess.PIPE)
    last = time.time()
    try:
        done = 0
        for i, c in enumerate(chunks):
            up.wait_chunk(i)
            d = os.path.join(up_dir, "c%04d" % i)
            for fn in c:
                with open(os.path.join(d, fn), "rb") as f:
                    p.stdin.write(f.read())
            done += len(c)
            up.release(i)
            now = time.time()
            if now - last > 30 or i == len(chunks) - 1:
                last = now
                fps = done / (now - t0)
                left_movie = (n - done) / fps
                total_fps = (stats["done"] + done) / (now - stats["t0"]) if now > stats["t0"] else fps
                left_all = (stats["total"] - stats["done"] - done) / max(total_fps, 1e-6)
                log(args, "%s: %d/%d frames, %.1f fps, movie done in %s, all done in ~%s" % (
                    name, done, n, fps, hms(left_movie), hms(left_all)))
        p.stdin.close()
        if p.wait() != 0:
            raise RuntimeError("ffmpeg encode failed for " + name)
    except BaseException:
        up.stop()
        p.kill()
        raise

    # 4. the original sound added whole, then check and publish
    mux = ["ffmpeg", "-v", "error", "-y", "-i", tmp_vid]
    if info["audio"]:
        mux += (["-t", str(args.seconds)] if args.seconds else []) + ["-i", src, "-map", "0:v:0", "-map", "1:a:0"]
    mux += ["-c", "copy", "-movflags", "+faststart", tmp_out]
    subprocess.run(mux, check=True)
    out_info = probe(tmp_out)
    if abs(out_info["frames"] - n) > 0 or out_info["fps"] != info["fps"]:
        raise RuntimeError("%s: output has %d frames at %s, expected %d at %s" % (
            name, out_info["frames"], out_info["fps"], n, info["fps"]))
    os.makedirs(args.out, exist_ok=True)
    shutil.move(tmp_out, os.path.join(args.out, name + ".mp4"))
    shutil.rmtree(work, ignore_errors=True)
    dt = time.time() - t0
    log(args, "%s: done, %d frames in %s (%.1f fps)" % (name, n, hms(dt), n / dt))
    return n


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mods", default="mods", help="mods folder (default: ./mods)")
    ap.add_argument("--src", help="source movies (default: <mods>/Original/movies)")
    ap.add_argument("--out", help="output folder (default: <mods>/Replacements/movies)")
    ap.add_argument("--work", help="scratch folder (default: <mods>/../movies_16x9_work)")
    ap.add_argument("--disc", help="disc image: movies missing from --src are converted from it")
    ap.add_argument("--only", help="comma-separated movie names")
    ap.add_argument("--skip", help="comma-separated movie names to leave out")
    ap.add_argument("--force", action="store_true", help="redo movies already in --out")
    ap.add_argument("--seconds", type=float, help="only the first N seconds (for tests)")
    ap.add_argument("--list", action="store_true", help="list movies and what is left, then exit")
    ap.add_argument("--upscaler", help="upscayl-bin or realesrgan-ncnn-vulkan binary")
    ap.add_argument("--models", help="model folder (default: <binary>/../models)")
    ap.add_argument("--model", default="upscayl-lite-4x", help="model name (default upscayl-lite-4x)")
    ap.add_argument("--gpu", default="auto", help="GPU id for the upscaler (default auto)")
    ap.add_argument("--jobs", type=int, default=3, help="upscaler processes at once (default 3)")
    ap.add_argument("--chunk", type=int, default=450, help="frames per upscaler run (default 450)")
    ap.add_argument("--feather", type=int, default=5, help="edge blend width in pixels (default 5)")
    ap.add_argument("--blur", type=float, default=12, help="background blur sigma at quarter size (default 12)")
    ap.add_argument("--bg-dim", type=float, default=0.85, help="background brightness factor (default 0.85)")
    ap.add_argument("--crf", type=int, default=18, help="libx264 quality (default 18)")
    ap.add_argument("--preset", default="slow", help="libx264 preset (default slow)")
    args = ap.parse_args()

    args.src = args.src or os.path.join(args.mods, "Original", "movies")
    args.out = args.out or os.path.join(args.mods, "Replacements", "movies")
    args.work = os.path.abspath(args.work or os.path.join(os.path.dirname(os.path.abspath(args.mods)),
                                                          "movies_16x9_work"))
    os.makedirs(args.work, exist_ok=True)
    if not args.upscaler:
        args.upscaler = next((u for u in UPSCALERS if os.access(u, os.X_OK)), None) \
            or shutil.which("upscayl-bin") or shutil.which("realesrgan-ncnn-vulkan")
    if not args.upscaler:
        sys.exit("no upscaler found: install Upscayl or realesrgan-ncnn-vulkan, or pass --upscaler")
    if not args.models:
        m = os.path.join(os.path.dirname(os.path.realpath(args.upscaler)), "..", "models")
        args.models = os.path.normpath(m) if os.path.isdir(m) else None

    movies = find_movies(args)
    if args.only:
        want = {x.strip().upper() for x in args.only.split(",")}
        movies = {k: v for k, v in movies.items() if k.upper() in want}
    if args.skip:
        skip = {x.strip().upper() for x in args.skip.split(",")}
        movies = {k: v for k, v in movies.items() if k.upper() not in skip}
    if not movies:
        sys.exit("no movies found in %s" % args.src)

    def finished(name):
        return not args.force and any(os.path.exists(os.path.join(args.out, name + e)) for e in EXTS)

    todo = [k for k in movies if not finished(k)]
    infos = {}
    for k in todo:
        if movies[k]:
            infos[k] = probe(movies[k])
    total = 0
    for k in todo:
        fr = infos[k]["frames"] if k in infos else 0
        if args.seconds and k in infos:
            num, den = infos[k]["fps"].split("/")
            fr = min(fr, int(args.seconds * int(num) / int(den)) + 1)
        total += fr
    if args.list:
        for k in movies:
            print("%-12s %s" % (k, "done" if k not in todo else "%d frames" % infos.get(k, {}).get("frames", 0)))
        print("%d of %d left, %d frames" % (len(todo), len(movies), total))
        return
    log(args, "%d of %d movies to do (%d frames), upscaler %s model %s, -> %s" % (
        len(todo), len(movies), total, args.upscaler, args.model, args.out))
    stats = {"t0": time.time(), "done": 0, "total": total}
    failed = []
    for k in todo:
        try:
            src = movies[k] or disc_source(args, k)
            stats["done"] += convert(args, k, src, stats)
        except KeyboardInterrupt:
            log(args, "interrupted during %s; run again to resume" % k)
            sys.exit(130)
        except Exception as e:  # keep going with the next movie
            log(args, "%s: FAILED: %s" % (k, e))
            failed.append(k)
    log(args, "finished in %s; %d failed%s" % (hms(time.time() - stats["t0"]), len(failed),
                                               (": " + ",".join(failed)) if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
