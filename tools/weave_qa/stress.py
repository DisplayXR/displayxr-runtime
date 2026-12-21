#!/usr/bin/env python3
"""Stress tests for weave_qa, hardware-free: the simulated camera (sim.py) in place of the SpatialLabs
Eyes, the app run as a separate process and watched from outside.

    python tools/weave_qa/stress.py soak --minutes 60          # one long live run: leaks, slowdowns, hangs
    python tools/weave_qa/stress.py repeat --runs 30           # many short runs: every one ends, same answers
    python tools/weave_qa/stress.py faults                     # a camera that dies, stalls or sends junk

Each writes <out>/stress.json and prints one line per check; exit 0 when every check passes, 1 when one
fails. What is watched for the process and its children (ffmpeg): memory, handles, threads; the GPU's
memory in use (the whole GPU: per-process figures are not available under WDDM); from the run's own
per-tick lines, GPU ms per frame and dropped frames; and every process it started is gone afterwards.
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import random
import re
import shutil
import subprocess
import tempfile
import sys
import threading
import time

import numpy as np
import psutil

HERE = os.path.dirname(os.path.abspath(__file__))
WEAVE_QA = os.path.join(HERE, "weave_qa.py")
SIM = os.path.join(HERE, "sim.py")
CACHE = os.path.join(os.environ.get("LOCALAPPDATA", os.path.expanduser("~")), "DisplayXR", "weave_qa", "stress_videos")

# Limits for the soak, per hour. The QA rig is meant to run around the clock, so the limits are tight:
# what a day adds. Growth is judged on each hour's LOWEST value, from the end of the first hour on:
# a series run swings by ~200 MB as each run loads and frees its frames, and memory is still settling
# in the first hour, so a straight-line fit through every sample reads the swing and the settling as a
# leak (the 12-17 soak: fit after 10 min +6.8 MB/h, hourly lows +1.6 MB/h).
WARMUP_S = 600.0                 # caches, CUDA pools and the first windows settle in the first minutes
SETTLE_S = 3600.0                # growth checks start here
MIN_HOURS = 3                    # hourly lows needed for the growth checks; fewer = straight-line fit
MAX_PY_MB_PER_H = 2.0            # weave_qa's private memory (48 MB a day: a daily restart of the rig covers it)
MAX_RSS_MB_PER_H = 2.0           # the whole tree, ffmpeg included
MAX_HANDLES_PER_H = 5.0
MAX_THREADS_PER_H = 0.5
MAX_GPU_MB_PER_H = 5.0
KEEP_FRAMES_S = 60.0             # the soak deletes saved camera frames older than this (a live run
                                 # keeps every frame, ~15 MB/s: a day would fill the disk)
MAX_DISK_GB_PER_H = 1.0          # what a soak may leave on disk: a series keeps frames only of failed
                                 # runs (--keep-frames auto, #3049), so passed runs leave reports only
MAX_GPU_MS_DRIFT = 0.20          # last tenth's median GPU ms/frame against the first tenth's
MAX_DROP_RATE = 0.10             # dropped frames / camera frames, in the last tenth
EXIT_GRACE_S = 90.0              # a run must end this long after its length, or it is hung

TICK = re.compile(r"^\s*(\d+\.\d+)\s.*\s(\d+)\s+(\d+)\s+([\d.]+)\s*$")   # ... behind dropped gpu_ms
RUN_DIR = re.compile(r"^(?:PASSED|FAILED|INCOMPLETE)[^:]*:\s*(.+?)[\\/]report\.json\s*$")


def log(s):
    print(time.strftime("%H:%M:%S ") + s, flush=True)


def gpu_used_mb():
    try:
        out = subprocess.run(["nvidia-smi", "--query-gpu=memory.used", "--format=csv,noheader,nounits"],
                             capture_output=True, text=True, timeout=10).stdout
        return float(out.split()[0])
    except Exception:  # noqa: BLE001  no NVIDIA tools: the figure is left out
        return None


def live_problem():
    """None when weave_qa --live can run here, else why not. --live needs the NVIDIA GPU path (cupy +
    nvImageCodec): without it every live run stops at start-up, and a fault test would then pass on
    an app that never got as far as the fault (found on a Mac, hub #919)."""
    probe = ("import os, cupy\n"                     # what gpu_frames._init loads when a live run starts
             "assert cupy.cuda.runtime.getDeviceCount() > 0, 'no CUDA device'\n"
             "if os.environ.get('WEAVE_QA_DECODE', 'gpu') != 'cpu':\n"
             "    from nvidia import nvimgcodec\n")
    r = subprocess.run([sys.executable, "-c", probe], cwd=HERE, capture_output=True, text=True)
    if r.returncode == 0:
        return None
    last = (r.stderr.strip().splitlines() or ["import gpu_frames failed"])[-1]
    return f"--live needs an NVIDIA GPU with cupy and nvImageCodec ({last})"


def video_for(scenario, seconds=30, ffmpeg=None):
    """A rendered simulated camera video (+ its truth), cached: rendering takes ~0.15 s a frame. The
    run plays it in a loop, like a camera that never stops."""
    os.makedirs(CACHE, exist_ok=True)
    path = os.path.join(CACHE, f"{scenario}_{int(seconds)}s.mp4")
    if not (os.path.isfile(path) and os.path.isfile(path + ".truth.json")):
        log(f"rendering the simulated camera: {scenario}, {seconds} s (about {seconds * 4.5:.0f} s)")
        subprocess.run([sys.executable, SIM, "render", scenario, path, "--seconds", str(seconds)]
                       + (["--ffmpeg", ffmpeg] if ffmpeg else []), check=True, stdout=subprocess.DEVNULL)
    return path


class Run:
    """weave_qa.py as a child process: its output lines, its process tree sampled every sample_s, a
    deadline after which it counts as hung and is killed, and what it left running."""

    def __init__(self, args, deadline_s, sample_s=10.0, name="run"):
        self.args, self.deadline_s, self.sample_s, self.name = args, deadline_s, sample_s, name
        self.lines, self.samples, self.ticks, self.seen = [], [], [], set()
        self.exit = None
        self.hung = False
        self.wall = None
        self.orphans = []

    def start(self):
        self.t0 = time.time()
        self.p = subprocess.Popen([sys.executable, "-u", WEAVE_QA] + self.args, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True, errors="replace", cwd=HERE)
        self.ps = psutil.Process(self.p.pid)
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()
        return self

    def _read(self):
        for line in self.p.stdout:
            line = line.rstrip("\n")
            self.lines.append(line)
            m = TICK.match(line)
            if m:
                self.ticks.append((time.time() - self.t0, int(m.group(3)), float(m.group(4))))

    def tree(self):
        try:
            return [self.ps] + self.ps.children(recursive=True)
        except psutil.Error:
            return []

    def child(self, name="ffmpeg"):
        return next((p for p in self.tree()[1:] if p.name().lower().startswith(name)), None)

    def sample(self):
        rss = handles = threads = 0
        py = {}
        procs = self.tree()
        for p in procs:
            try:
                with p.oneshot():
                    mi = p.memory_info()
                    rss += mi.rss
                    if p.pid == self.p.pid:              # weave_qa itself: private bytes = what it allocated
                        py = {"py_private_mb": round(getattr(mi, "private", getattr(mi, "uss", mi.rss)) / 2**20, 1),
                              "py_rss_mb": round(mi.rss / 2**20, 1), "py_threads": p.num_threads()}
                    handles += p.num_handles() if hasattr(p, "num_handles") else p.num_fds()
                    threads += p.num_threads()
                self.seen.add((p.pid, p.create_time()))
            except psutil.Error:
                pass
        self.samples.append({"t": round(time.time() - self.t0, 1), "rss_mb": round(rss / 2**20, 1),
                             "handles": handles, "threads": threads, "procs": len(procs), "gpu_mb": gpu_used_mb(), **py})

    def wait(self, on_tick=None):
        """Samples until the process ends or the deadline passes (then the tree is killed: hung)."""
        next_sample = 0.0
        while self.p.poll() is None:
            now = time.time() - self.t0
            if now >= next_sample:
                self.sample()
                next_sample = now + self.sample_s
                if on_tick:
                    on_tick(self)
            if now > self.deadline_s:
                self.hung = True
                self.kill_tree()
                break
            time.sleep(0.5)
        self.exit = self.p.wait()
        self.wall = time.time() - self.t0
        self.reader.join(timeout=10)
        time.sleep(3)                                   # children that exit on a closed pipe get time to
        for pid, ct in self.seen:                       # notice it; anything still running is left over
            try:
                p = psutil.Process(pid)
                if p.create_time() == ct and p.is_running():
                    self.orphans.append(f"{p.name()} pid {pid}")
            except psutil.Error:
                pass
        return self

    def kill_tree(self):
        for p in reversed(self.tree()):
            try:
                p.kill()
            except psutil.Error:
                pass

    def run_dir(self):
        for line in reversed(self.lines):
            m = RUN_DIR.match(line.strip())
            if m:
                return m.group(1)
        return None

    def tracebacks(self):
        return sum(1 for l in self.lines if l.startswith("Traceback"))

    def summary(self):
        return {"name": self.name, "args": self.args, "exit": self.exit, "hung": self.hung,
                "wall_s": round(self.wall or 0, 1), "orphans": self.orphans, "tracebacks": self.tracebacks(),
                "run_dir": self.run_dir(), "last_lines": self.lines[-8:]}


def dir_mb(path):
    total = 0
    for root, _, files in os.walk(path or ""):
        for f in files:
            try:
                total += os.path.getsize(os.path.join(root, f))
            except OSError:
                pass
    return total / 2**20


def series_root(run_dir):
    """The folder a run's output lives in: for a --repeat run the series_* folder that holds every
    run_NN (the app's last line names only the last run's report), else the run folder itself."""
    if not run_dir:
        return run_dir
    parent = os.path.dirname(os.path.normpath(run_dir))
    return parent if os.path.basename(parent).startswith("series_") else run_dir


def disk_check(left_mb, hours, pruned_files):
    """(ok, text) for what a soak left on disk, against MAX_DISK_GB_PER_H."""
    gb, rate = left_mb / 1024.0, left_mb / 1024.0 / max(hours, 1e-6)
    return rate <= MAX_DISK_GB_PER_H, (f"{gb:.2f} GB left in {hours:.1f} h ({rate:.2f} GB/h, limit "
                                       f"{MAX_DISK_GB_PER_H:g}); {pruned_files} frames deleted by the soak as it went")


def remove_run(run_dir, keep):
    if run_dir and not keep and os.path.isdir(run_dir):
        shutil.rmtree(run_dir, ignore_errors=True)


def slope_per_h(samples, key):
    pts = [(s["t"], s[key]) for s in samples if s["t"] >= WARMUP_S and s.get(key) is not None]
    if len(pts) < 5:
        return None
    t, v = np.array(pts, dtype=float).T
    return float(np.polyfit(t / 3600.0, v, 1)[0])


def hourly_lows(samples, key, start=SETTLE_S):
    """[(t, lowest value)] for each full hour from `start` on: the floor memory comes back to."""
    pts = [(s["t"], s[key]) for s in samples if s["t"] >= start and s.get(key) is not None]
    if not pts:
        return []
    end = pts[-1][0]
    lows = []
    for h in range(int((end - start) // 3600)):
        hour = [p for p in pts if start + h * 3600 <= p[0] < start + (h + 1) * 3600]
        if hour:
            lows.append(min(hour, key=lambda p: p[1]))
    return lows


def growth_per_h(samples, key):
    """(slope per hour, how it was measured). The slope of the hourly lows after the first hour when the
    run has MIN_HOURS of them; a shorter run falls back to a straight-line fit after the warm-up, and
    says so, because that fit over-reads a series run's swing."""
    lows = hourly_lows(samples, key)
    if len(lows) >= MIN_HOURS:
        t, v = np.array(lows, dtype=float).T
        return float(np.polyfit(t / 3600.0, v, 1)[0]), f"{len(lows)} hourly lows after hour 1"
    sl = slope_per_h(samples, key)
    return sl, f"straight-line fit after {WARMUP_S / 60:.0f} min: run too short for {MIN_HOURS} hourly lows"


def tenths(ticks):
    """(first tenth, last tenth) of the ticks after the warm-up: (median GPU ms, drop rate)."""
    tk = [x for x in ticks if x[0] >= WARMUP_S]
    if len(tk) < 20:
        return None
    n = max(2, len(tk) // 10)

    def part(xs):
        dt = xs[-1][0] - xs[0][0]
        drops = xs[-1][1] - xs[0][1]
        return float(np.median([x[2] for x in xs])), (drops / (dt * 30.0) if dt > 0 else 0.0)
    return part(tk[:n]), part(tk[-n:])


class Checks:
    def __init__(self):
        self.items = []

    def add(self, name, ok, text):
        self.items.append({"check": name, "ok": bool(ok), "text": text})
        print(f"  {'PASS' if ok else 'FAIL'}  {name}: {text}", flush=True)

    def skip(self, name, text):
        self.items.append({"check": name, "ok": True, "skipped": True, "text": text})
        print(f"  SKIP  {name}: {text}", flush=True)

    @property
    def ok(self):
        return all(c["ok"] for c in self.items)


def common_checks(ch, r, expect_exit=(0, 1)):
    ch.add(f"{r.name}: ends", not r.hung, f"{r.wall:.0f} s" + (" - HUNG, killed at the deadline" if r.hung else ""))
    ch.add(f"{r.name}: exit code", r.exit in expect_exit, f"{r.exit} (expected {' or '.join(map(str, expect_exit))})")
    ch.add(f"{r.name}: no crash", r.tracebacks() == 0, f"{r.tracebacks()} Python tracebacks in the output")
    ch.add(f"{r.name}: nothing left running", not r.orphans, ", ".join(r.orphans) or "none")


# ---- soak

def prune_frames(since, stop, stats):
    """Deletes the live run's saved frames older than KEEP_FRAMES_S, every 30 s, so an hours-long run
    does not fill the disk. The run folder is the newest weave_qa folder made after `since`; a series
    (--repeat) keeps each run's frames in run_NN/live under it."""
    root = os.path.join(tempfile.gettempdir(), "weave_qa")
    while not stop.wait(30):
        try:
            dirs = [os.path.join(root, d) for d in os.listdir(root)]
            dirs = [d for d in dirs if os.path.isdir(d) and os.path.getctime(d) >= since - 5]
            if not dirs:
                continue
            newest = max(dirs, key=os.path.getctime)
            cut = time.time() - KEEP_FRAMES_S
            for live_dir in glob.glob(os.path.join(newest, "live")) + glob.glob(os.path.join(newest, "run_*", "live")):
                for e in os.scandir(live_dir):
                    if e.name.startswith("cam_") and e.stat().st_mtime < cut:
                        stats["bytes"] += e.stat().st_size
                        os.remove(e.path)
                        stats["files"] += 1
        except OSError:
            pass


def soak(a):
    why = live_problem()
    if why:
        ch = Checks()
        ch.add("soak: can run here", False, why)
        return ch, {}
    video = a.video or video_for(a.scenario, ffmpeg=a.ffmpeg)
    seconds = a.hours * 3600.0
    if a.series_run_s:
        # the rig's 24/7 shape: one weave_qa process doing run after run (--repeat), each a fresh camera
        # source, analysis and report; memory must come back after every run
        n = max(2, int(seconds / (a.series_run_s + 15)))
        log(f"soak: {a.hours:g} h as a series in ONE process: {n} live runs of {a.series_run_s:g} s on {video}")
        args = ["--live", str(a.series_run_s), "--repeat", str(n), "--sim", video, "--no-report"]
    else:
        log(f"soak: {a.hours:g} h live run on {video}; frames older than {KEEP_FRAMES_S:.0f} s are deleted as it goes")
        args = ["--live", str(seconds), "--sim", video, "--no-report"]
    args += ["--ffmpeg", a.ffmpeg] if a.ffmpeg else []
    r = Run(args, seconds * (1.5 if a.series_run_s else 1) + EXIT_GRACE_S + 600, a.sample_s, "soak").start()
    stop, pruned = threading.Event(), {"bytes": 0, "files": 0}
    threading.Thread(target=prune_frames, args=(r.t0, stop, pruned), daemon=True).start()
    csv_path = os.path.join(a.out, "samples.csv")
    keys = ["t", "py_private_mb", "py_rss_mb", "py_threads", "rss_mb", "handles", "threads", "procs", "gpu_mb"]
    with open(csv_path, "w") as f:
        f.write(",".join(keys + ["dropped", "gpu_ms"]) + "\n")

    def progress(run):
        s = run.samples[-1]
        tk = run.ticks[-1] if run.ticks else (0, "", "")
        with open(csv_path, "a") as f:                   # hours of data survive a crash of this script
            f.write(",".join(str(s.get(k, "")) for k in keys) + f",{tk[1]},{tk[2]}\n")
        if len(run.samples) % max(1, int(600 / a.sample_s)) == 1:
            sl = slope_per_h(run.samples, "py_private_mb")
            log(f"  {s['t'] / 3600:.2f} h  weave_qa {s.get('py_private_mb')} MB private  tree {s['rss_mb']:.0f} MB  "
                f"handles {s['handles']}  threads {s['threads']}  gpu {s['gpu_mb']} MB  dropped {tk[1]}  "
                f"gpu ms {tk[2]}" + (f"  trend {sl:+.2f} MB/h" if sl is not None else ""))
    r.wait(progress)
    stop.set()
    ch = Checks()
    common_checks(ch, r)
    for key, lim, what in (("py_private_mb", MAX_PY_MB_PER_H, "MB/h weave_qa private memory"),
                           ("rss_mb", MAX_RSS_MB_PER_H, "MB/h whole tree"),
                           ("handles", MAX_HANDLES_PER_H, "handles/h"), ("threads", MAX_THREADS_PER_H, "threads/h"),
                           ("gpu_mb", MAX_GPU_MB_PER_H, "MB/h GPU memory")):
        sl, how = growth_per_h(r.samples, key)
        ch.add(f"soak: {key} growth", sl is not None and sl <= lim,
               "not enough samples after the warm-up" if sl is None else
               f"{sl:+.2f} {what} (limit {lim:g}) = {sl * 24:+.0f} a day, {sl * 168:+.0f} a week; {how}")
    t = tenths(r.ticks)
    if t:
        (ms0, d0), (ms1, d1) = t
        ch.add("soak: GPU time per frame steady", ms1 <= ms0 * (1 + MAX_GPU_MS_DRIFT),
               f"{ms0:.1f} -> {ms1:.1f} ms (limit +{MAX_GPU_MS_DRIFT:.0%})")
        ch.add("soak: dropped frames", d1 <= MAX_DROP_RATE, f"first tenth {d0:.1%}, last tenth {d1:.1%} (limit {MAX_DROP_RATE:.0%})")
    else:
        ch.add("soak: per-tick lines", False, f"only {len(r.ticks)} ticks after the warm-up")
    rd = series_root(r.run_dir())                      # a series: the whole series_* folder, not its last run
    hours = (r.wall or a.hours * 3600.0) / 3600.0      # the real length: a run can end early or late
    ch.add("soak: disk left behind", *disk_check(dir_mb(rd), hours, pruned["files"]))
    remove_run(rd, a.keep)
    return ch, {"run": r.summary(), "samples": r.samples, "ticks": r.ticks[::10], "samples_csv": csv_path}


# ---- repeat

def report_worst(run_dir):
    try:
        with open(os.path.join(run_dir, "report.json")) as f:
            rep = json.load(f)
    except (OSError, ValueError, TypeError):
        return None, None
    m = re.search(r"worst crosstalk ([\d.]+) %", str((rep.get("sweep") or {}).get("summary", "")))
    return rep.get("passed"), (float(m.group(1)) if m else None)


def repeat(a):
    scen = a.scenarios.split(",")
    modes = a.modes.split(",")
    why = live_problem() if "live" in modes else None
    if why:
        modes = [m for m in modes if m != "live"]
        log(f"repeat: live runs skipped: {why}")
        if not modes:
            ch = Checks()
            ch.add("repeat: can run here", False, why)
            return ch, {}
    videos = {s: video_for(s, ffmpeg=a.ffmpeg) for s in scen}
    ch, results = Checks(), []
    if why:                                              # recorded, so a PASS says what it left out
        ch.skip("repeat: live runs", why)
    temp_root = os.path.join(tempfile.gettempdir(), "weave_qa")
    before = set(os.listdir(temp_root)) if os.path.isdir(temp_root) else set()
    for i in range(a.runs):
        s, m = scen[i % len(scen)], modes[(i // len(scen)) % len(modes)]
        args = [f"--{m}", str(a.seconds), "--sim", videos[s], "--no-report"] + (["--ffmpeg", a.ffmpeg] if a.ffmpeg else [])
        r = Run(args, a.seconds * 4 + EXIT_GRACE_S + 60, 5.0, f"{i + 1:03d} {m} {s}").start().wait()
        rd = r.run_dir()
        chk = subprocess.run([sys.executable, SIM, "check", rd], capture_output=True, text=True, cwd=HERE) if rd else None
        passed, worst = report_worst(rd) if rd else (None, None)
        res = {**r.summary(), "scenario": s, "mode": m, "sim_check": None if chk is None else chk.returncode,
               "passed": passed, "worst": worst, "mb": round(dir_mb(rd), 1),
               "peak_rss_mb": max((x["rss_mb"] for x in r.samples), default=None)}
        results.append(res)
        log(f"{res['name']}: exit {r.exit}{' HUNG' if r.hung else ''}, {r.wall:.0f} s, sim check "
            f"{'ok' if res['sim_check'] == 0 else res['sim_check']}, worst {worst}, {res['mb']:.0f} MB"
            + (f", LEFT RUNNING {r.orphans}" if r.orphans else "") + (f", {r.tracebacks()} tracebacks" if r.tracebacks() else ""))
        remove_run(rd, a.keep)
    ch.add("repeat: every run ended", all(not x["hung"] for x in results),
           f"{sum(x['hung'] for x in results)} of {len(results)} hung")
    ch.add("repeat: no crash", all(x["tracebacks"] == 0 for x in results),
           f"{sum(x['tracebacks'] > 0 for x in results)} runs with a traceback")
    ch.add("repeat: nothing left running", all(not x["orphans"] for x in results),
           f"{sum(bool(x['orphans']) for x in results)} runs left processes")
    ch.add("repeat: verdicts match the simulated truth", all(x["sim_check"] == 0 for x in results),
           f"{sum(x['sim_check'] == 0 for x in results)} of {len(results)} (sim.py check)")
    for s in scen:
        for m in modes:
            grp = [x for x in results if x["scenario"] == s and x["mode"] == m]
            if not grp:
                continue
            exits = sorted({x["exit"] for x in grp})
            ws = [x["worst"] for x in grp if isinstance(x["worst"], (int, float))]
            spread = (max(ws) - min(ws)) if ws else None
            ch.add(f"repeat: {m} {s} same answer every run", len(exits) == 1 and (spread is None or spread <= 2.0),
                   f"exit codes {exits}, worst crosstalk {min(ws):.1f}..{max(ws):.1f} %" if ws else f"exit codes {exits}")
            walls = [x["wall_s"] for x in grp]
            ch.add(f"repeat: {m} {s} no slowdown", walls[-1] <= walls[0] * 1.5 + 10,
                   f"first {walls[0]:.0f} s, last {walls[-1]:.0f} s")
    after = set(os.listdir(temp_root)) if os.path.isdir(temp_root) else set()
    stray = sorted(after - before - {os.path.basename(x["run_dir"] or "") for x in results})
    ch.add("repeat: no stray folders", not stray, ", ".join(stray[:5]) or "none")
    return ch, {"runs": results}


# ---- faults

def fault_runs(a):
    why = live_problem()                                 # before any video is rendered (minutes on a CPU)
    if why:
        ch = Checks()
        ch.add("faults: can run here", False, why)
        return ch, {"cases": []}
    good = video_for(a.scenario, ffmpeg=a.ffmpeg)
    ff = ["--ffmpeg", a.ffmpeg] if a.ffmpeg else []
    work = os.path.join(a.out, "fault_videos")
    os.makedirs(work, exist_ok=True)

    def live(video, secs=40, name="live"):
        return Run(["--live", str(secs), "--sim", video, "--no-report"] + ff, secs + EXIT_GRACE_S, 2.0, name)

    def after(run, seconds, fn):
        def go():
            time.sleep(seconds)
            if run.p.poll() is not None:                 # ended before its fault: proves nothing
                run.lines.append(f"[stress] the run had ended before the fault at {seconds:g} s")
                return
            try:
                fn(run)
                run.injected = True
            except psutil.NoSuchProcess:
                run.lines.append(f"[stress] the process went away before the fault at {seconds:g} s")
        threading.Thread(target=go, daemon=True).start()

    def kill_camera(run):
        c = run.child("ffmpeg")
        if not c:
            raise psutil.NoSuchProcess(0, "ffmpeg")
        run.lines.append(f"[stress] killed the camera (ffmpeg pid {c.pid})")
        c.kill()

    def stall_camera(run, s=20):
        c = run.child("ffmpeg")
        if not c:
            raise psutil.NoSuchProcess(0, "ffmpeg")
        run.lines.append(f"[stress] camera stalled for {s} s")
        c.suspend()
        time.sleep(s)
        try:
            c.resume()
        except psutil.Error:
            pass

    def kill_app(run):
        run.lines.append("[stress] killed weave_qa (not its children)")
        run.ps.kill()

    def corrupt(src, dst, frac=(0.4, 0.5)):
        shutil.copyfile(src, dst)
        size = os.path.getsize(dst)
        rnd = random.Random(1)
        with open(dst, "r+b") as f:
            f.seek(int(size * frac[0]))
            f.write(bytes(rnd.getrandbits(8) for _ in range(int(size * (frac[1] - frac[0])))))
        return dst

    cases = []

    def case(name, expect_exit, about, make):
        cases.append((name, expect_exit, about, make))

    case("camera dies mid-run", (2,), "ffmpeg killed 10 s into a 40 s live run: stops with the partial report",
         lambda: after_start(live(good, name="camera dies"), 10, kill_camera))
    case("camera stalls 20 s", (0, 1, 2), "ffmpeg suspended for 20 s, then resumed: no hang either way",
         lambda: after_start(live(good, name="camera stalls"), 10, stall_camera))
    case("corrupt video", (0, 1, 2), "10 % of the stream overwritten with random bytes",
         lambda: live(corrupt(good, os.path.join(work, "corrupt.mp4")), 30, "corrupt").start())
    case("unreadable video", (2,), "only the first 3 MB of the video: no index, ffmpeg cannot open it",
         lambda: live(truncate(good, os.path.join(work, "trunc.mp4"), 3 << 20), 20, "unreadable").start())
    case("empty video", (2,), "a 0-byte file as the camera: fails at once with a message",
         lambda: live(empty(os.path.join(work, "empty.mp4")), 20, "empty").start())
    case("app killed", (1, 15, -9, 4294967295, 2), "weave_qa killed 10 s in: its ffmpeg must not keep running",
         lambda: after_start(live(good, name="app killed"), 10, kill_app))
    case("two runs at once", (0, 1), "two live runs share the GPU (gpu_lock): both end",
         lambda: [live(good, 30, "twin A").start(), live(good, 30, "twin B").start()])

    def after_start(run, s, fn):
        run.planned_fault = s
        run.start()
        after(run, s, fn)
        return run

    def truncate(src, dst, n):
        with open(src, "rb") as f, open(dst, "wb") as g:
            g.write(f.read(n))
        return dst

    def empty(dst):
        open(dst, "wb").close()
        return dst

    ch, out = Checks(), []
    only = set(a.only.split(",")) if a.only else None
    for name, expect, about, make in cases:
        if only and not any(o in name for o in only):
            continue
        log(f"fault: {name} - {about}")
        runs = make()
        runs = runs if isinstance(runs, list) else [runs]
        for r in runs:
            r.wait()
        for r in runs:                                  # all ended before any folder is removed
            common_checks(ch, r, expect)
            if hasattr(r, "planned_fault"):            # a fault must hit a running app, or it tested nothing
                ch.add(f"{r.name}: the fault reached the running app", getattr(r, "injected", False),
                       "yes" if getattr(r, "injected", False) else
                       next((l for l in r.lines if l.startswith("[stress]")), "no fault was injected"))
            if name == "corrupt video":                 # the app must have been analysing when the bytes arrived
                ch.add(f"{r.name}: was analysing", len(r.ticks) > 0, f"{len(r.ticks)} live lines")
            if name == "camera dies mid-run":
                said = any("partial report" in l.lower() for l in r.lines) and any("camera source stopped" in l.lower() for l in r.lines)
                ch.add(f"{r.name}: says why", said, "points to the partial report" if said else "no partial-report message")
            out.append({"case": name, "about": about, **r.summary()})
        if len(runs) > 1:
            dirs = [r.run_dir() for r in runs]
            ch.add(f"{name}: each run has its own folder", None not in dirs and len(set(dirs)) == len(dirs),
                   ", ".join(str(d) for d in dirs))
        for d in {r.run_dir() for r in runs}:
            remove_run(d, a.keep)
    return ch, {"cases": out}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("soak", "repeat", "faults"):
        p = sub.add_parser(name)
        p.add_argument("--out", help="where stress.json goes (default %%TEMP%%/weave_qa_stress/<time>)")
        p.add_argument("--ffmpeg")
        p.add_argument("--keep", action="store_true", help="keep each run's folder (a live run keeps every frame: ~15 MB/s)")
        p.add_argument("--scenario", default="good", help="the simulated camera for soak and faults")
        if name == "soak":
            p.add_argument("--hours", type=float, default=6.0)
            p.add_argument("--video", help="a rendered sim video instead of --scenario")
            p.add_argument("--sample-s", type=float, default=30.0)
            p.add_argument("--series-run-s", type=float, default=0, metavar="SECONDS",
                           help="soak as a series: one weave_qa process, live runs of this length back to back "
                                "(--repeat), as a rig runs 24/7; 0 = one run as long as --hours")
        if name == "repeat":
            p.add_argument("--runs", type=int, default=30)
            p.add_argument("--seconds", type=float, default=20.0)
            p.add_argument("--scenarios", default="good,bad-right,lag")
            p.add_argument("--modes", default="live,sweep")
        if name == "faults":
            p.add_argument("--only", help="comma-separated parts of case names")
    a = ap.parse_args()
    a.out = a.out or os.path.join(tempfile.gettempdir(), "weave_qa_stress", time.strftime("%Y%m%d_%H%M%S_") + a.cmd)
    os.makedirs(a.out, exist_ok=True)
    t0 = time.time()
    ch, data = {"soak": soak, "repeat": repeat, "faults": fault_runs}[a.cmd](a)
    res = {"cmd": a.cmd, "passed": ch.ok, "minutes": round((time.time() - t0) / 60, 1), "checks": ch.items, **data}
    with open(os.path.join(a.out, "stress.json"), "w") as f:
        json.dump(res, f, indent=1)
    print(f"\n{'PASSED' if ch.ok else 'FAILED'}: {sum(c['ok'] and not c.get('skipped') for c in ch.items)}/"
          f"{sum(not c.get('skipped') for c in ch.items)} checks"
          + (f" ({sum(bool(c.get('skipped')) for c in ch.items)} skipped)" if any(c.get('skipped') for c in ch.items) else "") + ", "
          f"{res['minutes']} min -> {os.path.join(a.out, 'stress.json')}")
    return 0 if ch.ok else 1


if __name__ == "__main__":
    sys.exit(main())
