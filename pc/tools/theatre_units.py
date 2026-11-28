#!/usr/bin/env python3
"""Event Theatre scenes, one per in-game event and one per pre-rendered movie,
in story order, named after the reference video they appear in ("Name",
"Name 2", ...), grouped into chapters at the forced saves (the 9xxx scripts).

  make_units.py > units.json      (then make_inc.py writes the C table)
"""
import json, re, glob, sys

SKIP_VIDEOS = {"004", "006", "025"}
MANUAL_EV = {"029": [1310], "015": [1080], "016": [1110], "013": [1074], "043": [2020], "056": [2120], "075": [2410, 2420], "076": [2430]}
MANUAL_MV = {"031": ["1038B"], "117": ["3039C"], "118": ["3042"], "058": ["2010"]}

pl = [l.strip().split("|") for l in open("playlist.txt")]
vidx = {p[0]: n for n, p in enumerate(pl)}
title = {p[0]: re.sub(r"^Xenosaga Episode I HD Cutscene \d+ - ", "", p[3]).replace(" - ENGLISH", "").strip() for p in pl}
mdur = {l.split("|")[0].upper(): int(l.strip().split("|")[1]) for l in open("movies.txt")}

# ---- every event's content in order: in-game span, movies, how it ends
events = {}
for f in glob.glob("port/ev*.log"):
    ev = int(re.search(r"ev(\d+)", f).group(1))
    started, t0, t1, end, items, msgs, first_msg = False, None, None, None, [], 0, None
    for l in open(f, encoding="latin1"):
        m = re.search(r"@(\d+)/\d+ (.*)", l)
        if not m:
            continue
        ms, body = int(m.group(1)), m.group(2)
        j = re.match(r"jump: (-?\d+)", body)
        if j:
            d = int(j.group(1))
            if not started and d == 0x10000000 + ev:
                started, t0 = True, ms
                continue
            if started:
                end, t1 = d, ms
                break
        if not started:
            continue
        mv = re.match(r"movie: \S+\\(\S+)\.pss skipped", body)
        if mv:
            items.append(("mv", mv.group(1).upper(), msgs))
        elif re.match(r"msg: \S", body):
            msgs += 1
    if started and t1:
        events[ev] = dict(span=(t1 - t0) / 1000.0, end=end, movies=items, msgs=msgs)

# ---- video of every event and movie
ev_video = {int(e): v[:3] for e, v in json.load(open("event_video.json")).items()}
for v, evs in MANUAL_EV.items():
    for e in evs:
        ev_video[e] = v
mv_video = {}
for v, ms in json.load(open("video_movie.json")).items():
    for m in (ms if isinstance(ms, list) else [ms]):
        mv_video[m.upper()] = v
for v, ms in MANUAL_MV.items():
    for m in [m for m, mv in mv_video.items() if mv == v]:
        del mv_video[m]
    for m in ms:
        mv_video[m] = v
for e in list(ev_video):
    if ev_video[e] in SKIP_VIDEOS:
        del ev_video[e]

def video_near(ev):
    """Video of the nearest event at or before ev that has one."""
    cands = [e for e in ev_video if e <= ev]
    return ev_video[max(cands)] if cands else "001"

vdur = {p[0]: int(p[2]) for p in pl}
raw = []                                    # (event, kind, name, secs, before-in-game)
seen_movies = set()
for ev in sorted(events):
    e = events[ev]
    ingame = e["msgs"] >= 3 or ev in ev_video or e["span"] >= 15
    for kind, name, pos in e["movies"]:
        if name in seen_movies or name not in mdur:
            continue
        seen_movies.add(name)
        raw.append(dict(kind="movie", movie=name, event=ev, secs=mdur[name],
                        order=(ev, 0 if (pos == 0 and e["msgs"] > 0) else 2, len(raw)),
                        video=mv_video.get(name) or ev_video.get(ev)))
    if ingame:
        raw.append(dict(kind="game", event=ev, secs=round(e["span"]), order=(ev, 1, len(raw)),
                        video=ev_video.get(ev)))
raw.sort(key=lambda u: u["order"])

# units without a subtitle or length match go into a video between their
# matched neighbours that still lacks that much running time
filled = {}
for u in raw:
    if u["video"]:
        filled[u["video"]] = filled.get(u["video"], 0) + u["secs"]
order_v = [p[0] for p in pl if p[0] not in SKIP_VIDEOS]
for i, u in enumerate(raw):
    if u["video"]:
        continue
    lo = next((raw[k]["video"] for k in range(i - 1, -1, -1) if raw[k]["video"]), order_v[0])
    hi = next((raw[k]["video"] for k in range(i + 1, len(raw)) if raw[k]["video"]), order_v[-1])
    a, b = sorted((vidx[lo], vidx[hi]))
    cands = [v for v in order_v if a <= vidx[v] <= b]
    fit = [v for v in cands if vdur[v] - filled.get(v, 0) >= u["secs"] - 6]
    v = fit[0] if fit else lo
    u["video"] = v
    filled[v] = filled.get(v, 0) + u["secs"]
units = sorted(raw, key=lambda u: (vidx[u["video"]], u["order"]))
for u in units:
    u["key"] = 0
print("videos off by more than 15 s:", [(v, vdur[v], filled.get(v, 0)) for v in order_v if abs(vdur[v] - filled.get(v, 0)) > 15], file=sys.stderr)

# ---- chapters: a forced save (jump to 9001..9099) closes one
chapter, out, count = 1, [], {}
for u in units:
    count[u["video"]] = count.get(u["video"], 0) + 1
    n = count[u["video"]]
    u["name"] = title[u["video"]] + ("" if n == 1 else f" {n}")
    u["chapter"] = chapter
    del u["key"], u["order"]
    end = events.get(u["event"], {}).get("end") or 0
    u["exit"] = end if 0 < end < 0x10000000 and u["kind"] == "game" else 0
    out.append(u)
    e = events.get(u["event"], {})
    last_of_event = not any(x["event"] == u["event"] for x in units[units.index(u) + 1:])
    if last_of_event and e.get("end") and 9000 < e["end"] < 9100:
        chapter += 1
json.dump(out, sys.stdout, indent=0)
print(f"{len(out)} scenes, {chapter} chapters, {sum(u['kind']=='game' for u in out)} in-game", file=sys.stderr)
