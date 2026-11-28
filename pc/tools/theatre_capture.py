#!/usr/bin/env python3
"""Screenshots for the Event Theatre previews of the in-game scenes.

  capture_previews.py OUTDIR WORKERS

For every in-game scene in units.json: a fresh game (the laptop save copy,
software renderer, subtitles hidden) starts the scene's event and takes
screenshots at 30, 50 and 70 % of its length (OUTDIR/evNNNN_k.ppm).
"""
import json, os, shutil, subprocess, sys, threading, time, queue

GAME = os.environ.get("XENO_CAPTURE_GAME", "./xenosaga-capture")
SAVE = os.environ.get("XENO_CAPTURE_SAVE", "memcard0")
BOOT = [(990, "START/10"), (1250, "CIRCLE"), (1400, "CIRCLE"), (1470, "CIRCLE"), (1540, "CIRCLE"), (2300, "")]
out, nw = os.path.abspath(sys.argv[1]), int(sys.argv[2])
os.makedirs(out, exist_ok=True)
todo = queue.Queue()
for u in json.load(open("units.json")):
    if u["kind"] == "game" and not os.path.exists(f"{out}/ev{u['event']:04d}_2.ppm"):
        todo.put((u["event"], u["secs"]))
lock = threading.Lock()


def worker(w):
    d = f"{out}/w{w}"
    while True:
        try:
            ev, secs = todo.get_nowait()
        except queue.Empty:
            return
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        shutil.copytree(SAVE, f"{d}/memcard0")
        ctl = f"{d}/ctl"
        open(ctl, "w").close()
        env = dict(os.environ, XENO_PC_HEADLESS="1", XENO_PC_NO_AUDIO="1", XENO_PC_RENDERER="soft",
                   XENO_SAVE_DIR=f"{d}/memcard0", XENO_PC_CONTROL=ctl, XENO_PC_SKIP_MOVIES="1",
                   XENO_PC_NO_SUBTITLES="1")
        p = subprocess.Popen([GAME], cwd=os.environ.get("XENO_CAPTURE_CWD", "."), env=env,
                             stdout=open(f"{d}/game.log", "wb"), stderr=subprocess.STDOUT)

        def frame():
            try:
                return int(open(ctl + ".frame").read())
            except (OSError, ValueError):
                return 0

        def wait(fr, limit=240):
            t0 = time.time()
            while frame() < fr:
                if p.poll() is not None or time.time() - t0 > limit:
                    return False
                time.sleep(0.2)
            return True

        ok = True
        for fr, c in BOOT:
            if not wait(fr):
                ok = False
                break
            if c:
                open(ctl, "a").write(c + "\n")
        if ok:
            open(ctl, "a").write(f"event {ev}\n")
            start = frame()
            for k, frac in enumerate((0.3, 0.5, 0.7)):
                if not wait(start + 60 + int(frac * secs * 60), limit=secs + 120):
                    break
                open(ctl, "a").write(f"shot ev{ev:04d}_{k}\n")
                time.sleep(0.5)
        time.sleep(1)
        p.kill()
        p.wait()
        for f in os.listdir(d):
            if f.endswith(".ppm"):
                shutil.move(f"{d}/{f}", f"{out}/{f}")
        with lock:
            print(time.strftime("%H:%M:%S"), f"ev{ev}", "ok" if ok else "boot failed", flush=True)


ts = [threading.Thread(target=worker, args=(w,)) for w in range(nw)]
[t.start() for t in ts]
[t.join() for t in ts]
print("all done")
