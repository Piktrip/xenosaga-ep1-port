#!/usr/bin/env python3
"""Converts the game's full-screen movies (\\DATA\\MOVIE\\MPEG2\\*.PSS on the
disc, inside the XENOSAGA.nn archives) to MP4 files the PC port plays instead of them (mods/movies/<NAME>.mp4,
see pc/README.md "Movies"). Edited or upscaled versions can then replace the
MP4s one by one.

    pss2mp4.py <disc.iso> [out_dir] [--copy] [--crf N] [--only NAME[,NAME...]] [--list] [--force]

out_dir defaults to mods/movies (where the game looks, relative to the
directory it runs from; the AppImage uses ~/.local/share/xenosaga-pc/mods/movies).

Video: H.264 (libx264, CRF 14 by default, the original resolution and frame
rate); --copy keeps the original MPEG-2 stream bit for bit instead.
Sound: the PSS's PS2 ADPCM (private stream 1: an "SShd"/"SSbd" stream, which
ffmpeg reads as its "ads" format once taken out of the program stream),
encoded as AAC 256k.

Needs ffmpeg and ffprobe. Standard library only otherwise.
"""
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "appimage"))
from extract_disc import SECTOR, records  # noqa: E402  (the plain ISO 9660 reader)



def walk_table(t):
    """The game's archive directory (xglCdGetFilePosSub in src/main/xgl_cd.c):
    from byte 1, records [flags][...] until a zero flags byte. flags & 0x80:
    a directory, [flags][levels up][name]; else a file, [flags][name][lbn
    offset:3][stored bytes:4] (+ [size:3] when flags & 0x40, packed); the
    record length (name included) is flags & 0x3f. Yields (path, lbn, bytes)."""
    dirs, depth, i = [""], 0, 1
    while i < len(t) and t[i]:
        fl = t[i]
        ln = fl & 0x3F
        if fl & 0x80:
            depth -= t[i + 1]
            dirs[depth + 1:] = [dirs[depth] + t[i + 2:i + ln].decode("latin1") + "\\"]
            depth += 1
            i += ln
        else:
            r = t[i + ln:i + ln + 7]
            yield (dirs[depth] + t[i + 1:i + ln].decode("latin1"),
                   r[0] | r[1] << 8 | r[2] << 16, int.from_bytes(r[3:7], "little"), bool(fl & 0x40))
            i += ln + 7 + (3 if fl & 0x40 else 0)


def find_movies(f):
    """Yields (NAME, lba, size) for every *.pss on the disc. The disc is dual
    layer: layer 1 has its own volume descriptor at sector = layer 0's volume
    size and counts its sectors from that sector - 16 (pc_cdvd.c). On each
    layer, every XENOSAGA.n0 is an archive directory whose offsets count from
    its own start (the data follows it: XENOSAGA.n1, .n2, ...); loose ISO 9660
    files are looked at too."""
    f.seek(16 * SECTOR)
    pvd = f.read(SECTOR)
    if pvd[1:6] != b"CD001":
        sys.exit("not an ISO 9660 disc image")
    layers = [(0, int.from_bytes(pvd[158:162], "little"), int.from_bytes(pvd[166:170], "little"))]
    vs = int.from_bytes(pvd[80:84], "little")
    f.seek(vs * SECTOR)
    pvd1 = f.read(SECTOR)
    if pvd1[1:6] == b"CD001":
        layers.append((vs - 16, vs - 16 + int.from_bytes(pvd1[158:162], "little"),
                       int.from_bytes(pvd1[166:170], "little")))
    seen = set()
    for base, root, rsize in layers:
        for name, l, s, is_dir in sorted(records(f, root, rsize)):
            up = name.upper()
            if is_dir or not (up.startswith("XENOSAGA.") and up.endswith("0")):
                continue
            f.seek((base + l) * SECTOR)
            for path, off, stored, packed in walk_table(f.read(s)):
                name = path.rsplit("\\", 1)[-1].upper()
                if name.endswith(".PSS") and not packed and name not in seen:
                    seen.add(name)
                    yield name[:-4], base + l + off, stored
    for base, root, rsize in layers:
        stack = [(root, rsize, 0)]
        while stack:
            dl, ds, depth = stack.pop()
            for name, l, s, is_dir in records(f, dl, ds):
                up = name.upper()
                if is_dir and depth < 8:
                    stack.append((base + l, s, depth + 1))
                elif not is_dir and up.endswith(".PSS") and up not in seen:
                    seen.add(up)
                    yield up[:-4], base + l, s
    if not seen:
        sys.exit("no movies found: is this Xenosaga Episode I?")


def demux_audio(f, start, size, out):
    """Copies the PS2 sound sub-stream (private stream 1, xx Ax 00 00 headers)
    of the PSS at [start, start+size) to out. Returns the bytes written."""
    end, pos, buf, at, n = start + size, start, b"", 0, 0
    while True:
        if len(buf) - at < 65542 and pos < end:
            f.seek(pos)
            chunk = f.read(min(1 << 20, end - pos))
            pos += len(chunk)
            buf = buf[at:] + chunk
            at = 0
        if len(buf) - at < 6:
            break
        if buf[at] or buf[at + 1] or buf[at + 2] != 1:
            at += 1
            continue
        sid = buf[at + 3]
        if sid == 0xB9:                         # program end
            break
        if sid == 0xBA:                         # pack header + stuffing
            if len(buf) - at < 14:
                break
            at += 14 + (buf[at + 13] & 7)
            continue
        if sid < 0xBB:
            at += 4
            continue
        ln = buf[at + 4] << 8 | buf[at + 5]
        if len(buf) - at < 6 + ln:
            break
        if sid == 0xBD and ln > 3:
            hl = buf[at + 8]
            pay = buf[at + 9 + hl:at + 6 + ln]
            if len(pay) > 4 and (pay[1] & 0xF0) == 0xA0:
                out.write(pay[4:])
                n += len(pay) - 4
        at += 6 + ln
    return n


def main():
    import argparse
    ap = argparse.ArgumentParser(description="PSS movies of the disc image -> mods/movies/<NAME>.mp4")
    ap.add_argument("iso")
    ap.add_argument("out_dir", nargs="?", default="mods/movies")
    ap.add_argument("--copy", action="store_true", help="keep the original MPEG-2 video stream")
    ap.add_argument("--crf", default="14", help="libx264 quality (lower = better, default 14)")
    ap.add_argument("--only", help="comma-separated movie names")
    ap.add_argument("--list", action="store_true", help="only list the movies")
    ap.add_argument("--force", action="store_true", help="redo existing MP4s")
    o = ap.parse_args()
    iso, out_dir, copy, crf, force = os.path.abspath(o.iso), o.out_dir, o.copy, o.crf, o.force
    only = {x.strip().upper() for x in o.only.split(",")} if o.only else None
    if not o.list:
        os.makedirs(out_dir, exist_ok=True)

    with open(iso, "rb") as f:
        movies = sorted(find_movies(f))
        print("%d movies on the disc" % len(movies))
        if o.list:
            for name, lba, size in movies:
                print("%-12s %7.1f MB" % (name, size / 1e6))
            return
        done = 0
        for name, lba, size in movies:
            if only and name not in only:
                continue
            dest = os.path.join(out_dir, name + ".mp4")
            if os.path.exists(dest) and not force:
                print("%-12s exists, skipped (--force to redo)" % name)
                continue
            start = lba * SECTOR
            video = "subfile,,start,%d,end,%d,,:%s" % (start, start + size, iso)
            with tempfile.NamedTemporaryFile(suffix=".ads", delete=False) as a:
                alen = demux_audio(f, start, size, a)
                apath = a.name
            cmd = ["ffmpeg", "-nostdin", "-hide_banner", "-v", "error", "-stats", "-y",
                   "-f", "mpeg", "-i", video]
            if alen > 40:
                cmd += ["-f", "ads", "-i", apath, "-map", "0:v:0", "-map", "1:a:0"]
            else:
                cmd += ["-map", "0:v:0"]
            if copy:
                cmd += ["-c:v", "copy", "-aspect", "4:3"]
            else:
                cmd += ["-c:v", "libx264", "-crf", crf, "-preset", "slow", "-pix_fmt", "yuv420p", "-aspect", "4:3"]
            if alen > 40:
                cmd += ["-c:a", "aac", "-b:a", "256k"]
            cmd += ["-movflags", "+faststart", dest + ".part.mp4"]
            print("%-12s %6.1f MB%s" % (name, size / 1e6, "" if alen > 40 else " (no sound)"), flush=True)
            r = subprocess.run(cmd)
            os.unlink(apath)
            if r.returncode != 0:
                print("%-12s ffmpeg failed" % name)
                try:
                    os.unlink(dest + ".part.mp4")
                except OSError:
                    pass
                continue
            os.replace(dest + ".part.mp4", dest)
            done += 1
        print("%d converted into %s" % (done, out_dir))


if __name__ == "__main__":
    main()
