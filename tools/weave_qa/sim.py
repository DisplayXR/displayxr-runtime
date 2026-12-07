#!/usr/bin/env python3
"""Weave QA without hardware: a simulated stereo camera as a video file.

Renders what the SpatialLabs Eyes would send while it moves in front of the panel: one side-by-side
MJPEG video (3840x2160, each lens squeezed into its half, 30 fps), the same stream ffmpeg gets from
the real camera. weave_qa.py reads it in place of the camera (--sim), so the whole pipeline runs:
ffmpeg capture or live streaming, the analysis, the reports. Next to the video goes the truth
(<video>.truth.json): where the camera was, what each lens leaked, when the weave fell back to 2D.

The panel's weave is a model: each lens sees its own view + leak x the other view, where

    leak % = base + zone (where the camera is) + per_mm2 x (aim error in mm)^2

and the aim error is how far the camera moved during the tracker's lag. Plus 2D fallback periods,
swapped eyes, room light and a reflection streak.

    python tools/weave_qa/sim.py list
    python tools/weave_qa/sim.py render bad-right out.mp4 [--seconds 30] [--split]
    python tools/weave_qa/sim.py check <run dir>          # the run's verdict against the truth
    python tools/weave_qa/sim.py selftest                 # every scenario through weave_qa, checked

    python tools/weave_qa/weave_qa.py --sweep 20 --sim bad-right
    python tools/weave_qa/weave_qa.py --live 30 --sim lag
    python tools/weave_qa/weave_qa.py --calibrate --sim calib
"""
from __future__ import annotations

import argparse
import copy
import json
import os
import subprocess
import sys
import time

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture  # noqa: E402
import pattern as gp  # noqa: E402

FPS = 30.0
SIZE = (3840, 2160)                    # the camera's side-by-side frame

# A scenario: the camera's path, the weave model and the room. "expect" is what a correct
# pipeline must report for it (checked by `check`).
BASE = {
    "seconds": 30.0, "fps": FPS, "period_ms": 250, "levels": "dim",
    "path": {"kind": "sweep", "x": [-150.0, 150.0], "y": 40.0, "z": 550.0, "pass_s": 4.0},
    "base_pct": 2.5, "zone": None, "per_mm2_pct": 0.0, "lag_ms": 0.0,
    "flat": [], "swap": False, "ambient": 0.02, "reflection": 0.0,
    "f_px": 2600.0, "baseline_mm": 64.0, "noise": 1.5, "seed": 7,   # f_px = live.FOCAL_PX, the real camera
}
SCENARIOS = {
    "good": {"about": "a clean weave everywhere", "expect": {"passed": True, "worst_max": 8.0}},
    "bad-right": {"about": "crosstalk 15 points higher right of x +60 mm",
                  "zone": [60.0, 1000.0, 15.0],
                  "expect": {"passed": False, "worst_min": 12.0, "worst_x_min": 30.0}},
    "lag": {"about": "the weave trails the camera by 100 ms; quick moves and holds",
            "path": {"kind": "steps", "x": [-150.0, 150.0], "y": 40.0, "z": 500.0},
            "lag_ms": 100.0, "per_mm2_pct": 0.05,
            "expect": {"worst_min": 6.0}},
    "flat": {"about": "SR falls back to 2D from 8 to 14 s", "flat": [[8.0, 14.0]],
             "expect": {"passed": False, "same_view": True}},
    "swapped": {"about": "the eyes are swapped all the time", "swap": True,
                "expect": {"passed": False, "swapped": True}},
    "light-on": {"about": "room light on: brighter room and a reflection over the black row",
                 "ambient": 0.05, "reflection": 0.02, "expect": {}},
    "light-off": {"about": "the same weave, room light off", "ambient": 0.01, "expect": {"passed": True}},
    "still": {"about": "the camera held at one place (for fixed-position runs)",
              "path": {"kind": "still", "at": [0.0, 40.0, 550.0]}, "seconds": 12.0,
              "expect": {"passed": True, "worst_max": 8.0}},
    "calib": {"about": "the calibration board at the 12 cued poses (for --calibrate)",
              "path": {"kind": "calib"}, "expect": {"calibration": True}},
}


def scenario(name_or_dict, **over):
    """The full scenario: BASE + the named preset + overrides."""
    s = copy.deepcopy(BASE)
    preset = SCENARIOS[name_or_dict] if isinstance(name_or_dict, str) else name_or_dict
    s.update(copy.deepcopy(preset))
    s["name"] = name_or_dict if isinstance(name_or_dict, str) else preset.get("name", "custom")
    s.update({k: v for k, v in over.items() if v is not None})
    return s


# ------------------------------------------------------------------ the camera's path
def _ease(a, b, n):
    return a + (b - a) * (0.5 - 0.5 * np.cos(np.linspace(0, np.pi, n, endpoint=False)))


def path_x(s, n):
    """The camera centre's x (mm) for each of n frames."""
    p, fps = s["path"], s["fps"]
    if p["kind"] == "still":
        return np.full(n, float(p["at"][0]))
    x0, x1 = p["x"]
    if p["kind"] == "sweep":                       # left to right and back, slowing at the ends
        per = max(2, int(p["pass_s"] * fps))
        out, k = [], 0
        while len(out) < n:
            out.extend(_ease(x0, x1, per) if k % 2 == 0 else _ease(x1, x0, per))
            k += 1
        return np.array(out[:n])
    if p["kind"] == "steps":                       # quick moves and holds, as the lag pass asks
        rng = np.random.default_rng(s["seed"])
        x = np.empty(n)
        cur, k = 0.0, 0
        while k < n:
            hold = int(rng.uniform(0.6, 1.2) * fps)
            x[k:k + hold] = cur
            k += hold
            tgt = float(np.clip(cur + rng.choice([-1, 1]) * rng.uniform(60, 110), x0, x1))
            mv = max(2, int(rng.uniform(0.15, 0.3) * fps))
            seg = _ease(cur, tgt, mv)
            x[k:k + mv] = seg[: max(0, min(mv, n - k))]
            k += mv
            cur = tgt
        return x
    raise ValueError(f"unknown path kind {p['kind']!r}")


def truth(s):
    """Per frame: time, camera centre, the pattern shown, leak % per lens, 2D or not."""
    n = int(round(s["seconds"] * s["fps"]))
    t = np.arange(n) / s["fps"]
    x = path_x(s, n)
    p = s["path"]
    y = np.full(n, float(p.get("y", p.get("at", [0, 40, 550])[1])))
    z = np.full(n, float(p.get("z", p.get("at", [0, 40, 550])[2])))
    tracked = np.interp(t - s["lag_ms"] / 1000.0, t, x, left=x[0])
    err = x - tracked
    leak = s["base_pct"] + s["per_mm2_pct"] * err ** 2
    if s["zone"]:
        a, b, extra = s["zone"]
        leak = leak + np.where((x >= a) & (x <= b), extra, 0.0)
    flat = np.zeros(n, bool)
    for a, b in s["flat"]:
        flat |= (t >= a) & (t < b)
    pat = np.array(["AB"[int(tt * 1000 / s["period_ms"]) % 2] for tt in t])
    return {"t": t, "x": x, "y": y, "z": z, "aim_error_mm": err, "leak_pct": leak, "flat": flat, "pattern": pat}


# ------------------------------------------------------------------ rendering
_R = {}


def _renderer(s):
    import sweep
    key = (s["f_px"], s["baseline_mm"], s["noise"], s["levels"])
    if key not in _R:
        gp.set_levels(s["levels"])
        _R[key] = sweep.FrameRenderer(f=s["f_px"], baseline_mm=s["baseline_mm"], size=(SIZE[0] // 2, SIZE[1]),
                                      ambient=s["ambient"], noise=s["noise"])
    return _R[key]


def _frame_jpeg(args):
    s, i, C, pattern, leak, flat = args
    r = _renderer(s)
    img = r.frame(C, pattern, leak / 100.0, flat=flat, swap=s["swap"], reflection=s["reflection"],
                  ambient=s["ambient"], rng=np.random.default_rng(s["seed"] * 100003 + i))
    return cv2.imencode(".jpg", img, [cv2.IMWRITE_JPEG_QUALITY, 92])[1].tobytes()


def _calib_jpegs(s):
    """[(jpeg, frames)] for the calibration poses: the board, held at each pose (calib.py's
    timing), with a moving frame as the camera arrives."""
    import calib
    rng = np.random.default_rng(s["seed"])
    w_sq, h = int(SIZE[0] // 2 * calib.SQUEEZE), SIZE[1]
    f = 2400.0
    K = np.array([[f, 0, w_sq / 2 + 30.0], [0, f, h / 2 - 20.0], [0, 0, 1.0]])
    D = np.array([-0.08, 0.05, 0.0005, -0.0004, 0.0])
    view = calib.eye_image()
    mm_per_px = calib.PANEL_MM[0] / gp.W
    poses = [((0, 0, -450), 0, (0, 0)), ((-150, 0, -430), 0, (0, 0)), ((150, 0, -430), 0, (0, 0)),
             ((0, -130, -430), 0, (0, 0)), ((0, 130, -430), 0, (0, 0)), ((0, 0, -350), 0, (0, 0)),
             ((0, 0, -600), 0, (0, 0)), ((0, 0, -450), 12, (0, 0)), ((0, 0, -450), -12, (0, 0)),
             ((-40, 0, -470), 0, (110, 0)), ((40, 0, -470), 0, (-110, 0)), ((60, -60, -500), 6, (-60, 40))]
    per = max(2, int(s["seconds"] / len(poses) * s["fps"]))
    out = []
    for C, roll, aim in poses:
        C = np.array(C, np.float64)
        R0, _ = calib._pose_towards(C, roll, aim)
        halves = []
        for dx in (-s["baseline_mm"] / 2, s["baseline_mm"] / 2):
            Cl = C + R0.T @ np.array([dx, 0.0, 0.0])
            img = calib._render(view, K, D, R0, -R0 @ Cl, (w_sq, h), mm_per_px, rng)
            halves.append(cv2.resize(img, (SIZE[0] // 2, h), interpolation=cv2.INTER_AREA))
        still = np.hstack(halves)
        moving = cv2.GaussianBlur(np.roll(still, 40, axis=1), (0, 0), 6)
        enc = lambda im: cv2.imencode(".jpg", im, [cv2.IMWRITE_JPEG_QUALITY, 92])[1].tobytes()  # noqa: E731
        out += [(enc(moving), max(1, per // 4)), (enc(still), per - max(1, per // 4))]
    return out, {"f_px": f, "baseline_mm": s["baseline_mm"], "poses": len(poses)}


def render(s, out_path, ffmpeg=None, split=False, workers=None, log=print):
    """Write the side-by-side MJPEG video and <video>.truth.json. -> out_path."""
    s = scenario(s) if isinstance(s, str) else s
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    ff = capture.find_ffmpeg(ffmpeg)
    t0 = time.time()
    # JPEG frames straight into the file (no re-encode): what the camera sends is MJPEG too
    p = subprocess.Popen([ff, "-hide_banner", "-loglevel", "error", "-y", "-f", "mjpeg", "-framerate",
                          f"{s['fps']:g}", "-i", "pipe:0", "-c:v", "copy", out_path], stdin=subprocess.PIPE)
    meta = {"scenario": s}
    try:
        if s["path"]["kind"] == "calib":
            frames, meta["calibration"] = _calib_jpegs(s)
            n = 0
            for jpg, k in frames:
                for _ in range(k):
                    p.stdin.write(jpg)
                    n += 1
        else:
            tr = truth(s)
            jobs = [(s, i, (tr["x"][i], tr["y"][i], tr["z"][i]), tr["pattern"][i], float(tr["leak_pct"][i]),
                     bool(tr["flat"][i])) for i in range(len(tr["t"]))]
            from concurrent.futures import ProcessPoolExecutor
            workers = workers or max(1, (os.cpu_count() or 2) - 2)
            with ProcessPoolExecutor(workers) as ex:
                for k, jpg in enumerate(ex.map(_frame_jpeg, jobs, chunksize=4)):
                    p.stdin.write(jpg)
                    if (k + 1) % 150 == 0:
                        log(f"sim: {k + 1}/{len(jobs)} frames ({time.time() - t0:.0f} s)")
            n = len(jobs)
            meta["frames"] = {k: (v.tolist() if hasattr(v, "tolist") else v) for k, v in tr.items()}
    finally:
        p.stdin.close()
        rc = p.wait()
    if rc != 0:
        raise RuntimeError(f"ffmpeg could not write {out_path} (code {rc})")
    with open(out_path + ".truth.json", "w") as f:
        json.dump(meta, f, default=float)
    if split:                                    # the two lenses as their own videos, to look at
        base = os.path.splitext(out_path)[0]
        for lens, crop in (("L", "crop=iw/2:ih:0:0"), ("R", "crop=iw/2:ih:iw/2:0")):
            subprocess.run([ff, "-hide_banner", "-loglevel", "error", "-y", "-i", out_path, "-vf",
                            crop + ",scale=iw*2:ih", "-c:v", "libx264", "-crf", "18", "-pix_fmt", "yuv420p",
                            f"{base}_{lens}.mp4"], check=True)
    log(f"sim: wrote {out_path} ({n} frames, {s['name']}) in {time.time() - t0:.0f} s")
    return out_path


def render_for_run(spec, out_dir, seconds, ffmpeg=None, log=print):
    """--sim: a scenario name (rendered into the run folder, long enough for the run) or a video."""
    if os.path.isfile(spec):
        return spec
    if spec not in SCENARIOS:
        raise ValueError(f"--sim: {spec!r} is neither a video nor a scenario ({', '.join(SCENARIOS)})")
    s = scenario(spec)
    if s["path"]["kind"] != "calib":
        s["seconds"] = max(s["seconds"], float(seconds) + 2.0)
    return render(s, os.path.join(out_dir, "sim", spec + ".mp4"), ffmpeg=ffmpeg, log=log)


def load_truth(video):
    with open(video + ".truth.json") as f:
        return json.load(f)


# ------------------------------------------------------------------ checking a run against the truth
def check(run_dir):
    """[(name, ok, text)]: what the run reported against what the scenario must give."""
    import glob
    rep = {}
    if os.path.isfile(os.path.join(run_dir, "report.json")):
        with open(os.path.join(run_dir, "report.json")) as f:
            rep = json.load(f)
    video = (rep.get("sim") or {}).get("video")
    if not video:                                  # --calibrate writes no report.json
        vids = sorted(glob.glob(os.path.join(run_dir, "sim", "*.mp4")))
        video = vids[0] if vids else None
    if not video:
        return [("simulated run", False, f"no simulated video for {run_dir}: not a --sim run")]
    if os.path.isfile(os.path.join(run_dir, "camera_calib.json")):
        with open(os.path.join(run_dir, "camera_calib.json")) as f:
            rep["calibration_result"] = json.load(f)
    tr = load_truth(video)
    exp = tr["scenario"].get("expect", {})
    res = []

    def add(name, ok, text):
        res.append((name, bool(ok), text))

    if "calibration" in exp:
        cal = rep.get("calibration_result") or {}
        sep = cal.get("baseline_mm")
        add("calibration", sep is not None and abs(sep - tr["scenario"]["baseline_mm"]) < 3,
            f"lens spacing {sep} mm (true {tr['scenario']['baseline_mm']})")
        return res
    if "passed" in exp:
        add("verdict", rep.get("passed") == exp["passed"],
            f"{'PASSED' if rep.get('passed') else 'FAILED'} (expected {'PASS' if exp['passed'] else 'FAIL'})")
    sw = None
    if rep.get("sweep", {}).get("report") and os.path.isfile(rep["sweep"]["report"]):
        with open(rep["sweep"]["report"]) as f:
            sw = json.load(f)
    if sw and "error" not in sw:
        w = sw.get("worst") or {}
        worst = max(w.get("L") or 0, w.get("R") or 0)
        true_max = max(tr["frames"]["leak_pct"]) if tr.get("frames") else None
        if "worst_max" in exp:
            add("worst crosstalk", worst <= exp["worst_max"], f"{worst:.1f} % (at most {exp['worst_max']}; "
                f"true peak {true_max:.1f} %)")
        if "worst_min" in exp:
            add("worst crosstalk", worst >= exp["worst_min"], f"{worst:.1f} % (at least {exp['worst_min']}; "
                f"true peak {true_max:.1f} %)")
        if "worst_x_min" in exp and w.get("camera_mm"):
            add("where it is worst", w["camera_mm"][0] >= exp["worst_x_min"], f"x {w['camera_mm'][0]:+.0f} mm")
        if "same_view" in exp:
            add("2D found", bool(sw.get("same_view_windows")) == exp["same_view"],
                f"{sw.get('same_view_windows')} windows with both lenses on one view")
        if "swapped" in exp:
            add("swap found", bool(sw.get("swapped_windows")) == exp["swapped"],
                f"{sw.get('swapped_windows')} swapped windows")
        if tr.get("frames"):
            med = np.median(tr["frames"]["leak_pct"])
            got = sw.get("median") or {}
            if got.get("L") is not None and not tr["scenario"]["swap"] and not tr["scenario"]["flat"]:
                add("median crosstalk", abs(got["L"] - med) < 2.5 and abs(got["R"] - med) < 2.5,
                    f"L {got['L']} % R {got['R']} % (true median {med:.1f} %)")
        sep = sw.get("lens_separation_mm")
        if sep is not None:
            add("lens spacing", abs(sep - tr["scenario"]["baseline_mm"]) < 8,
                f"{sep} mm (true {tr['scenario']['baseline_mm']})")
    elif rep.get("positions"):
        for p in rep["positions"]:
            ct = p.get("crosstalk_pct") or {}
            if "worst_max" in exp and ct.get("L") is not None:
                add(p["name"], max(ct["L"], ct["R"]) <= exp["worst_max"], f"L {ct['L']} % R {ct['R']} %")
    else:
        add("analysis", False, (sw or {}).get("error") or "no sweep report")
    return res


def print_check(res):
    for name, ok, text in res:
        print(f"{'PASS' if ok else 'FAIL'} {name:20s} {text}")
    return all(ok for _, ok, _ in res) and bool(res)


# ------------------------------------------------------------------ self-test: every scenario through weave_qa
def selftest(names=None, live=False, out_root=None, ffmpeg=None):
    import tempfile
    import types
    import weave_qa
    out_root = out_root or os.path.join(tempfile.gettempdir(), "weave_qa_sim")
    names = names or ["good", "bad-right", "flat", "swapped"]
    ok = True
    for name in names:
        print(f"=== {name}: {SCENARIOS[name]['about']}")
        argv = ["--sim", name, "--out", os.path.join(out_root, name), "--no-report"]
        if name == "calib":
            argv += ["--calibrate", "24"]
        elif name == "still":
            argv += ["--positions", "x0", "--seconds", "3"]
        elif live:
            argv += ["--live", "20"]
        else:
            argv += ["--sweep", "16"]
        if ffmpeg:
            argv += ["--ffmpeg", ffmpeg]
        a = weave_qa.parse_args(argv)
        code = weave_qa.main_exit_code(a, weave_qa.pick_runner(a) if hasattr(weave_qa, "pick_runner") else None)
        if code == 2:
            print(f"FAIL {name}: the run could not complete")
            ok = False
            continue
        ok = print_check(check(a.out)) and ok
    return ok


def main():
    ap = argparse.ArgumentParser(description="Weave QA simulated camera")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    r = sub.add_parser("render")
    r.add_argument("scenario", choices=sorted(SCENARIOS))
    r.add_argument("out", help="the video (.mp4 or .mkv)")
    r.add_argument("--seconds", type=float)
    r.add_argument("--lag-ms", type=float)
    r.add_argument("--split", action="store_true", help="also <out>_L.mp4 and <out>_R.mp4 (H.264, to look at)")
    r.add_argument("--ffmpeg")
    c = sub.add_parser("check")
    c.add_argument("run_dir")
    t = sub.add_parser("selftest")
    t.add_argument("names", nargs="*", choices=sorted(SCENARIOS))
    t.add_argument("--live", action="store_true", help="the live (GPU) path instead of recorded sweeps")
    t.add_argument("--out")
    t.add_argument("--ffmpeg")
    a = ap.parse_args()
    if a.cmd == "list":
        for k, v in SCENARIOS.items():
            print(f"{k:10s} {v['about']}")
    elif a.cmd == "render":
        render(scenario(a.scenario, seconds=a.seconds, lag_ms=a.lag_ms), a.out, a.ffmpeg, split=a.split)
    elif a.cmd == "check":
        sys.exit(0 if print_check(check(a.run_dir)) else 1)
    else:
        sys.exit(0 if selftest(a.names or None, a.live, a.out, a.ffmpeg) else 1)


if __name__ == "__main__":
    main()
