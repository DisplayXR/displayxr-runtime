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
    "flat": [], "swap": False, "ambient": 0.02, "reflection": 0.0, "pump": None, "correction": None,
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
    "follows-face": {"about": "the tracker follows the operator's face (x 0) instead of the camera: what a run "
                              "shows if faces stay on",
                     "aim_x": 0.0, "per_mm2_pct": 0.05,
                     "expect": {"passed": False, "worst_min": 30.0, "worst_abs_x_min": 60.0}},
    "pump": {"about": "the panel's light ripples 4 % with the camera's x (period 50 mm): brightness that pumps "
                      "as the head moves, a clean weave otherwise",
             "pump": [4.0, 50.0], "expect": {"passed": True, "worst_max": 8.0, "pumps": True}},
    "flat": {"about": "SR falls back to 2D from 8 to 14 s", "flat": [[8.0, 14.0]],
             "expect": {"passed": False, "same_view": True}},
    "swapped": {"about": "the eyes are swapped all the time", "swap": True,
                "expect": {"passed": False, "swapped": True}},
    "light-on": {"about": "room light on: brighter room and a reflection over the black row",
                 "ambient": 0.05, "reflection": 0.02, "expect": {"reflection_warning": True}},
    "light-off": {"about": "the same weave, room light off", "ambient": 0.01, "expect": {"passed": True, "reflection_warning": False}},
    "still": {"about": "the camera held at one place (for fixed-position runs)",
              "path": {"kind": "still", "at": [0.0, 40.0, 550.0]}, "seconds": 12.0,
              "expect": {"passed": True, "worst_max": 8.0}},
    # Item 7 (12-09): an old / new correction toggled every 5 s (the hot key David's build will have).
    # "correction" = [period_s, scale]: the leak is multiplied by scale while the NEW correction is on.
    "correction-half": {"about": "a new correction that halves the leak, toggled old / new every 5 s",
                        "base_pct": 8.0, "correction": [5.0, 0.5],
                        "expect": {"paired": "better"}},
    "correction-none": {"about": "a 'new' correction that changes nothing, toggled every 5 s (the null check)",
                        "base_pct": 8.0, "correction": [5.0, 1.0],
                        "expect": {"paired": "no change"}},
    "calib": {"about": "the calibration board at the cued poses (for --calibrate)",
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
    if s.get("aim_x") is not None:               # the weave aims at one fixed place (a face), not the camera
        tracked = np.full(n, float(s["aim_x"]))
    else:
        tracked = np.interp(t - s["lag_ms"] / 1000.0, t, x, left=x[0])
    err = x - tracked
    # quadratic for small aim errors, saturating: the other view can at most take over half the light
    cap = 60.0
    leak = s["base_pct"] + cap * np.tanh(s["per_mm2_pct"] * err ** 2 / cap)
    if s["zone"]:
        a, b, extra = s["zone"]
        leak = leak + np.where((x >= a) & (x <= b), extra, 0.0)
    state = np.array(["old"] * n, dtype=object)
    if s.get("correction"):
        period, scale = s["correction"]
        new = (np.floor(t / period).astype(int) % 2) == 1
        state[new] = "new"
        leak = np.where(new, leak * scale, leak)
    flat = np.zeros(n, bool)
    for a, b in s["flat"]:
        flat |= (t >= a) & (t < b)
    pat = np.array(["AB"[int(tt * 1000 / s["period_ms"]) % 2] for tt in t])
    # the panel's light (x 1 = as sent); pump = [amplitude %, period mm] along the camera's x
    bright = np.ones(n)
    if s.get("pump"):
        amp, period = s["pump"]
        bright = 1.0 + amp / 100.0 * np.sin(2 * np.pi * x / period)
    # the reference row (the white, lit in both views) as a lens sees it: the leaked other view
    # adds its copy of the row, except in 2D where both lenses see one view
    white = bright * np.where(flat, 1.0, 1.0 + leak / 100.0)
    return {"t": t, "x": x, "y": y, "z": z, "aim_error_mm": err, "leak_pct": leak, "flat": flat, "pattern": pat,
            "bright": bright, "white": white, "state": state}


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
    s, i, C, pattern, leak, flat, bright = args
    r = _renderer(s)
    img = r.frame(C, pattern, leak / 100.0, flat=flat, swap=s["swap"], reflection=s["reflection"], bright=bright,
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
    poses = calib.SIM_POSES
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
    return out, {"f_px": f, "cx": float(K[0, 2]), "cy": float(K[1, 2]), "dist": D.tolist(),
                 "baseline_mm": s["baseline_mm"], "poses": len(poses)}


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
                     bool(tr["flat"][i]), float(tr["bright"][i])) for i in range(len(tr["t"]))]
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


def render_for_run(spec, out_dir, seconds, ffmpeg=None, log=print, seed=None, z_mm=None):
    """--sim: a scenario name (rendered into the run folder, long enough for the run) or a video.
    seed: the camera noise's (--repeat gives each run its own); z_mm: the camera's distance from
    the screen (--distances-cm moves it), else the scenario's."""
    if os.path.isfile(spec):
        return spec
    if spec not in SCENARIOS:
        raise ValueError(f"--sim: {spec!r} is neither a video nor a scenario ({', '.join(SCENARIOS)})")
    s = scenario(spec, seed=seed)
    if z_mm is not None and s["path"]["kind"] != "calib":
        s["path"] = dict(s["path"], z=float(z_mm))
        if "at" in s["path"]:
            s["path"]["at"] = [s["path"]["at"][0], s["path"]["at"][1], float(z_mm)]
    if s["path"]["kind"] == "calib":
        # every cued pose inside the recording: a longer video loses its last poses (the top and
        # bottom edges, which pin the vertical) off the end of a shorter --calibrate
        s["seconds"] = float(seconds)
    else:
        s["seconds"] = max(s["seconds"], float(seconds) + 2.0)
    return render(s, os.path.join(out_dir, "sim", spec + ".mp4"), ffmpeg=ffmpeg, log=log)


BRIGHT_TOL_PP, BRIGHT_TOL_REL = 0.3, 0.3     # measured brightness rms against the truth


def true_brightness_rms(white):
    """Frame-to-frame rms (%) of the white's true light, from the truth's per-frame factors."""
    w = np.asarray(white, np.float64)
    return float(np.sqrt(np.mean((w[1:] / w[:-1] - 1.0) ** 2)) * 100) if len(w) > 1 else 0.0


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
        # the cued poses, held as cued, must cover the picture and place the lenses consistently
        add("calibration warnings", "warnings" in cal and not cal["warnings"],
            "; ".join(cal.get("warnings") or []) or
            f"none (coverage {cal.get('coverage')}, spacing +/- {(cal.get('pair') or {}).get('baseline_sd_mm')} mm)")
        t = tr.get("calibration") or {}
        for lens in "LR":
            m = cal.get(lens) or {}
            if not (m.get("K") and "f_px" in t):
                continue
            f, cx, cy = m["K"][0][0], m["K"][0][2], m["K"][1][2]
            add(f"{lens} focal", abs(f - t["f_px"]) < 0.01 * t["f_px"], f"{f:.0f} px (true {t['f_px']:.0f})")
            if "cx" in t:
                add(f"{lens} image centre", abs(cx - t["cx"]) < 8 and abs(cy - t["cy"]) < 8,
                    f"({cx:.0f}, {cy:.0f}) px (true ({t['cx']:.0f}, {t['cy']:.0f}))")
            if "dist" in t:
                k1, k2 = m["dist"][0], m["dist"][1]
                add(f"{lens} lens distortion", abs(k1 - t["dist"][0]) < 0.01 and abs(k2 - t["dist"][1]) < 0.02,
                    f"k1 {k1:+.3f} k2 {k2:+.3f} (true {t['dist'][0]:+.3f} {t['dist'][1]:+.3f})")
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
        if "worst_abs_x_min" in exp and w.get("camera_mm"):
            add("worst away from the face", abs(w["camera_mm"][0]) >= exp["worst_abs_x_min"],
                f"x {w['camera_mm'][0]:+.0f} mm (the face at x 0)")
        if "worst_x_min" in exp and w.get("camera_mm"):
            add("where it is worst", w["camera_mm"][0] >= exp["worst_x_min"], f"x {w['camera_mm'][0]:+.0f} mm")
        if "same_view" in exp:
            add("2D found", bool(sw.get("same_view_windows")) == exp["same_view"],
                f"{sw.get('same_view_windows')} windows with both lenses on one view")
        if "swapped" in exp:
            add("swap found", bool(sw.get("swapped_windows")) == exp["swapped"],
                f"{sw.get('swapped_windows')} swapped windows")
        if "paired" in exp:                        # item 7: old against new, from the truth's timeline
            import paired
            switches, src = paired.find_switches(run_dir, sw)
            if switches is None:
                add("old against new", False, src)
            else:
                pr = paired.analyse(sw, switches)
                lv = pr["lens"]
                add("old against new", pr["verdict"] == exp["paired"],
                    f"{pr['verdict']} (expected {exp['paired']}): new - old L {lv['L']['mean_diff_pp']} pp "
                    f"{lv['L']['ci95_pp']}, R {lv['R']['mean_diff_pp']} pp {lv['R']['ci95_pp']}, {pr['pairs']} pairs")
        if tr.get("frames"):
            med = np.median(tr["frames"]["leak_pct"])
            got = sw.get("median") or {}
            tol = max(1.0, 0.25 * med)
            if got.get("L") is not None and not tr["scenario"]["swap"] and not tr["scenario"]["flat"]:
                if tr["scenario"].get("correction"):
                    # old / new toggled: no single true median; each state against its own true level
                    import paired
                    switches, _ = paired.find_switches(run_dir, sw)
                    pr = paired.analyse(sw, switches) if switches else None
                    st = np.asarray(tr["frames"]["state"])
                    lk = np.asarray(tr["frames"]["leak_pct"])
                    want = {s: float(np.median(lk[st == s])) for s in ("old", "new")}
                    for s in ("old", "new"):
                        gl = [pr["lens"][l][f"{s}_median"] for l in "LR"] if pr else [None, None]
                        tol_s = max(1.0, 0.25 * want[s])
                        add(f"median crosstalk ({s})", None not in gl and all(abs(g - want[s]) < tol_s for g in gl),
                            f"L {gl[0]} % R {gl[1]} % (true {want[s]:.1f} %, within {tol_s:.1f})")
                elif tr["scenario"].get("reflection"):
                    # known: a reflection lifts the black row (every segment's zero), so the raw
                    # reading is LOW; the warning above and --light-pair cover it
                    add("median reads low (reflection)", got["L"] < med - tol and got["R"] < med - tol,
                        f"L {got['L']} % R {got['R']} % (true median {med:.1f} %)")
                else:
                    add("median crosstalk", abs(got["L"] - med) < tol and abs(got["R"] - med) < tol,
                        f"L {got['L']} % R {got['R']} % (true median {med:.1f} %, within {tol:.1f})")
        if "reflection_warning" in exp:
            import sweep
            warned = sweep.reflection_warning(sw) is not None
            add("reflection warning", warned == exp["reflection_warning"],
                f"{'warned' if warned else 'no warning'} ({100 * ((sw.get('reflection_seen') or {}).get('share') or 0):.0f} % "
                f"of lens frames under a reflection)")
        tw = (tr.get("frames") or {}).get("white")
        got_b = {l: ((sw.get("brightness") or {}).get(l) or {}).get("rms_pct") for l in "LR"}
        if tw is not None and None not in got_b.values():
            want = true_brightness_rms(tw)
            tol = max(BRIGHT_TOL_PP, BRIGHT_TOL_REL * want)
            worst_b = max(got_b.values())
            add("brightness steps", abs(worst_b - want) <= tol,
                f"frame to frame rms L {got_b['L']:.2f} % R {got_b['R']:.2f} % (true {want:.2f} %, within {tol:.2f})")
            if "pumps" in exp:
                add("pumping seen", (worst_b >= 3 * BRIGHT_TOL_PP) == exp["pumps"],
                    f"{worst_b:.2f} % ({'at least' if exp['pumps'] else 'under'} {3 * BRIGHT_TOL_PP:.2f} %)")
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
FEATURES = {
    "repeat": "--repeat 3 on good: each run its own camera noise, the series REPEATABLE",
    "distances": "--distances-cm 35,55,80 on good: each run at its distance, every distance passed",
    "light-pair": "--light-pair: light-on then light-off; the light change seen, the correction closer to OFF",
    "baseline": "--save-baseline from good; good again = NO REGRESSION, bad-right = WORSE",
    "tracker-switch": "--sim good --sim-switch: the installed SR tracker really switched to the camera alone "
                      "(LeiaSR independent targets: faces off) for the run, then back, settings file untouched",
}


def _wqa(argv, ffmpeg):
    import weave_qa
    a = weave_qa.parse_args(argv + (["--ffmpeg", ffmpeg] if ffmpeg else []))
    return a, weave_qa


def _feature(name, root, mode, ffmpeg):
    """[(name, ok, text)] for a feature run on the simulated camera."""
    import glob
    out = os.path.join(root, name)
    res = []
    if name == "repeat":
        a, w = _wqa(["--sim", "good", "--out", out, "--no-report", "--repeat", "3"] + mode, ffmpeg)
        code = w.main_exit_code(a, w.pick_runner(a))
        with open(os.path.join(out, "series.json")) as f:
            summ = json.load(f)
        res.append(("series", code == 0 and summ["verdict"] == "REPEATABLE",
                    f"{summ['verdict']} (exit {code}); " + "; ".join(summ["problems"] + summ["notes"])))
        for d in sorted(glob.glob(os.path.join(out, "run_*"))):
            res += [(f"{os.path.basename(d)} {n}", ok, t) for n, ok, t in check(d)]
        seeds = {load_truth(v)["scenario"]["seed"] for v in glob.glob(os.path.join(out, "run_*", "sim", "*.mp4"))}
        res.append(("own noise per run", len(seeds) == 3, f"seeds {sorted(seeds)}"))
    elif name == "distances":
        a, w = _wqa(["--sim", "good", "--out", out, "--no-report", "--distances-cm", "35,55,80"] + mode, ffmpeg)
        code = w.main_exit_code(a, w.pick_runner(a))
        with open(os.path.join(out, "distances.json")) as f:
            summ = json.load(f)
        res.append(("distances", code == 0 and summ["verdict"] == "PASS",
                    f"{summ['verdict']} (exit {code}); " + "; ".join(summ["problems"] + summ["notes"])))
        for r in summ["distances"]:
            d = r["dist_mm"]
            res.append((f"{r['cm']:g} cm measured", d is not None and abs(d - r["target_mm"]) <= 50.0,
                        "--" if d is None else f"{d / 10:.1f} cm (asked {r['cm']:g})"))
        for d in sorted(glob.glob(os.path.join(out, "d_*cm"))):
            res += [(f"{os.path.basename(d)} {n}", ok, t) for n, ok, t in check(d)]
    elif name == "light-pair":
        a, w = _wqa(["--sim", "good", "--out", out, "--no-report", "--light-pair"] + mode, ffmpeg)
        r = w.run_light_pair(a, ask=lambda *_: (_ for _ in ()).throw(AssertionError("asked for Enter")))
        res.append(("light change seen", r["light_changed"], f"black ON/OFF {r['black']['ratio']:.2f}"))
        for sub in ("light_on", "light_off"):
            res += [(f"{sub} {n}", ok, t) for n, ok, t in check(os.path.join(out, sub))]
        for lens in "LR":
            m = r["lenses"][lens]
            er, ec = m["on_raw_minus_ref"], m["on_corrected_minus_ref"]
            res.append((f"{lens} correction", er is not None and ec is not None and abs(ec) < abs(er),
                        f"raw ON - OFF {er:+.2f} pp, corrected ON - OFF {ec:+.2f} pp; {m['verdict']}"))
    elif name == "tracker-switch":
        import leiasr_target as lt
        try:
            d = lt.pick_config_dir()
        except lt.TargetError as e:
            return [("live SR tracker", False, f"none on this machine: {e}")]
        ini = os.path.join(d, "sr_config.ini")

        def read():
            return open(ini, encoding="utf-8").read() if os.path.isfile(ini) else ""
        before, st0 = read(), lt.read_status(d) or {}
        a, w = _wqa(["--sim", "good", "--sim-switch", "--out", out, "--no-report"] + mode, ffmpeg)
        code = w.main_exit_code(a, w.pick_runner(a))
        rp = os.path.join(out, "report.json")
        rep = json.load(open(rp)) if os.path.isfile(rp) else {}
        sw = rep.get("tracker_switch") or {}
        st = sw.get("status") or {}
        after = lt.read_status(d) or {}
        res.append(("run", code == 0, f"exit {code} ({'PASSED' if code == 0 else 'not passed'})"))
        res.append(("tracker build", True, f"{tracker_version()} (before the run: target={st0.get('target')})"))
        res.append(("independent targets", bool(sw.get("independent")),
                    "status has face= / stereo_camera=" if sw.get("independent") else "a #948-only tracker"))
        res.append(("camera alone during the run",
                    (st.get("target"), st.get("face"), st.get("stereo_camera")) == ("stereo_camera", "off", "on"),
                    f"target={st.get('target')} face={st.get('face')} stereo_camera={st.get('stereo_camera')} "
                    f"algorithm={st.get('algorithm')}"))
        res.append(("back after the run", after.get("target") == st0.get("target"),
                    f"target={after.get('target')} (was {st0.get('target')})"))
        res.append(("settings file untouched", read() == before, "byte-identical" if read() == before else "CHANGED"))
        res += [(f"sim {n}", ok, t) for n, ok, t in check(out)]
    elif name == "baseline":
        tag = "selftest-" + time.strftime("%H%M%S")
        steps = [("save from good", "good", ["--save-baseline", tag], 0, None),
                 ("good again", "good", ["--baseline", tag], 0, "NO REGRESSION"),
                 ("bad-right", "bad-right", ["--baseline", tag], 1, "WORSE")]
        for i, (label, sc, extra, want, verdict) in enumerate(steps):
            d = os.path.join(out, f"{i}_{sc}")
            a, w = _wqa(["--sim", sc, "--out", d, "--no-report"] + extra + mode, ffmpeg)
            a.sim_seed = 50 + i
            code = w.main_exit_code(a, w.pick_runner(a))
            got = None
            if verdict:
                pages = glob.glob(os.path.join(d, "baseline*.json")) + glob.glob(os.path.join(d, "*baseline*.html"))
                got = next((v for v in ("NO REGRESSION", "WORSE") for p in pages
                            if v in open(p, encoding="utf-8", errors="replace").read()), None)
            res.append((label, code == want and (verdict is None or got == verdict),
                        f"exit {code} (want {want})" + (f", page says {got} (want {verdict})" if verdict else "")))
    return res


def tracker_version():
    """The installed LeiaSR Tracker's version (best effort)."""
    try:
        import winreg
        root = "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"
        # the registry view must be named: a plain open did not list the tracker's key here
        for view in (winreg.KEY_WOW64_64KEY, winreg.KEY_WOW64_32KEY):
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, root, 0, winreg.KEY_READ | view) as k:
                for i in range(winreg.QueryInfoKey(k)[0]):
                    try:
                        with winreg.OpenKey(k, winreg.EnumKey(k, i)) as sk:
                            if winreg.QueryValueEx(sk, "DisplayName")[0] == "LeiaSR Tracker":
                                return "LeiaSR Tracker " + winreg.QueryValueEx(sk, "DisplayVersion")[0]
                    except OSError:
                        continue
    except Exception:  # noqa: BLE001
        pass
    return "LeiaSR Tracker (version unknown)"


def selftest(names=None, live=False, out_root=None, ffmpeg=None):
    import tempfile
    import weave_qa
    out_root = out_root or os.path.join(tempfile.gettempdir(), "weave_qa_sim")
    names = names or ["good", "bad-right", "flat", "swapped"]
    mode = ["--live", "20"] if live else ["--sweep", "16"]
    ok, table, cases = True, [], []
    for name in names:
        print(f"=== {name}: {SCENARIOS[name]['about'] if name in SCENARIOS else FEATURES[name]}")
        if name in FEATURES:
            try:
                res = _feature(name, out_root, mode, ffmpeg)
            except Exception as e:  # noqa: BLE001
                res = [(name, False, f"{type(e).__name__}: {e}")]
        else:
            argv = ["--sim", name, "--out", os.path.join(out_root, name), "--no-report"]
            if name == "calib":
                argv += ["--calibrate", "24"]
            elif name == "still":
                argv += ["--positions", "x=0", "--seconds", "3"]
            else:
                argv += mode
            if ffmpeg:
                argv += ["--ffmpeg", ffmpeg]
            a = weave_qa.parse_args(argv)
            code = weave_qa.main_exit_code(a, weave_qa.pick_runner(a))
            res = ([(name, False, "the run could not complete")] if code == 2 else check(a.out))
        good = print_check(res)
        table.append((name, good, len(res)))
        cases.append({"name": name, "about": SCENARIOS[name]["about"] if name in SCENARIOS else FEATURES[name],
                      "checks": [list(r) for r in res]})
        ok = good and ok
    print("\n=== summary")
    for name, good, n in table:
        print(f"{'PASS' if good else 'FAIL'} {name} ({n} checks)")
    import sim_report
    with open(os.path.join(out_root, "selftest.json"), "w") as f:
        json.dump({"created": time.strftime("%Y-%m-%d %H:%M:%S"), "live": live, "cases": cases}, f, indent=2)
    print(f"report: {sim_report.write(out_root, cases, ffmpeg=ffmpeg)}")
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
    t.add_argument("names", nargs="*", choices=sorted(SCENARIOS) + sorted(FEATURES))
    t.add_argument("--live", action="store_true", help="the live (GPU) path instead of recorded sweeps")
    t.add_argument("--out")
    t.add_argument("--ffmpeg")
    a = ap.parse_args()
    if a.cmd == "list":
        for k, v in SCENARIOS.items():
            print(f"{k:10s} {v['about']}")
        for k, v in FEATURES.items():
            print(f"{k:10s} (feature) {v}")
    elif a.cmd == "render":
        render(scenario(a.scenario, seconds=a.seconds, lag_ms=a.lag_ms), a.out, a.ffmpeg, split=a.split)
    elif a.cmd == "check":
        sys.exit(0 if print_check(check(a.run_dir)) else 1)
    else:
        sys.exit(0 if selftest(a.names or None, a.live, a.out, a.ffmpeg) else 1)


if __name__ == "__main__":
    main()
