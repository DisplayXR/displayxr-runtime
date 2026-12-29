#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA run report: an HTML page per recorded run, and an index across runs.

Per run (written to <run>/report/report.html, with its pictures and video next to it):
  - the verdict, in words, and what the camera covered;
  - frames with problems (high crosstalk, eyes swapped, 2D fallback, unreadable), each with
    the tracking overlay drawn on: the screen outline and corner markers the analysis found,
    and the pattern rows it measured (own view, the other eye's view, the black reference);
    plus the cleanest frame for comparison;
  - the whole recording as an overlay video, with a timeline you can click to jump to;
  - crosstalk over time and by camera position;
  - camera speed against crosstalk: up to what speed does the weave stay clean (tracker lag);
  - where the camera was in every frame and what the weave did there (the 2D-fallback map).
The index (report.py --index ROOT) puts every run in one table, compares runs by test
target (app path: D3D11, D3D12, Vulkan, service), and merges all runs into one position
map and one speed chart.

    python report.py RUN_DIR [RUN_DIR ...] [--ffmpeg PATH]
    python report.py --index ROOT [--out DIR] [--ffmpeg PATH]     reports for every run + index

A run folder holds cam_*.jpg (in sweep/, live/ or the folder itself) and, when the run came
from weave_qa.py, report.json (its "target" names the app path). The analysis is the
sweep's own (on the NVIDIA GPU when there is one), so the numbers match sweep_report.json.
"""
import argparse
import glob
import html
import json
import shutil
import os
import subprocess
import sys
import time

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture  # noqa: E402
import pattern  # noqa: E402
import measure  # noqa: E402
import sweep  # noqa: E402

LIMIT = 15.0
LENS_W, LENS_H = 960, 540                 # one lens in the pictures (square pixels)

# Frame / window states. Colours are the report palette's status steps (BGR for OpenCV,
# hex for the page); each also has a shape and a word, so colour is never the only cue.
STATES = {
    "ok":       ("3D OK",                       "#0aac23", "circle",   "the weave is right: each lens sees its own view, crosstalk under the limit"),
    "high":     ("High crosstalk",              "#fbb315", "triangle", "3D, but a lens sees too much of the other eye's view"),
    "flat":     ("2D fallback",                 "#f18a59", "square",   "both lenses see the same view: the tracker lost the camera and SR fell back to 2D"),
    "swapped":  ("Eyes swapped",                "#dc3c3d", "diamond",  "each lens sees the other eye's view: the weave is phased for the wrong eye positions"),
    "unread":   ("Not readable",                "#9c9c9c", "cross",    "the screen was found but the rows could not be read (blur, reflection, mid-swap)"),
    "noscreen": ("Screen not found",            "#666666", "cross",    "the corner markers were not in view or not found"),
}
SEVERITY = ["swapped", "flat", "high", "unread", "noscreen"]


def _bgr(hexcol):
    h = hexcol.lstrip("#")
    return (int(h[4:6], 16), int(h[2:4], 16), int(h[0:2], 16))


def _ink(state):                          # label ink on a status fill
    return (11, 11, 11) if state == "high" else (255, 255, 255)


# ------------------------------------------------------------------ run discovery
def frames_dir(run):
    for sub in ("sweep", "live", ""):
        d = os.path.join(run, sub)
        if glob.glob(os.path.join(d, "cam_*.jpg")):
            return d
    return None


def run_meta(run):
    meta = {"name": os.path.basename(os.path.normpath(run)), "target": "D3D11 in-process", "started": None}
    p = os.path.join(run, "report.json")
    if os.path.isfile(p):
        try:
            with open(p) as f:
                r = json.load(f)
            meta["target"] = r.get("target") or meta["target"]
            meta["started"] = r.get("started")
            meta["app"] = r.get("app")
            meta["levels"] = r.get("levels")
            meta["context"] = r.get("context")
            meta["start_gate"] = r.get("start_gate")
            meta["preflight"] = [c for c in (r.get("preflight") or {}).get("checks", [])]
        except (OSError, ValueError):
            pass
    if not meta["started"]:
        n = meta["name"]
        if len(n) == 15 and n[8] == "_":
            meta["started"] = f"{n[0:4]}-{n[4:6]}-{n[6:8]} {n[9:11]}:{n[11:13]}:{n[13:15]}"
    return meta


# ------------------------------------------------------------------ analysis
def frame_state(recs, win_state):
    xs = {r["lens"]: r["xt"] for r in recs}
    L, R = xs.get("L"), xs.get("R")
    if not recs:
        return "noscreen"
    vals = [v for v in (L, R) if v is not None]
    if not vals:
        return "unread"
    if len(vals) == 2:
        if min(vals) > 200:
            return "swapped"
        if min(vals) < 30 and max(vals) > 200:
            return "flat"
    elif vals[0] > 200:
        return "flat"
    # 3D: one pattern alone carries an offset; the half-second window (A and B) decides high vs ok
    if win_state in ("ok", "high"):
        return win_state
    return "high" if max(vals) > LIMIT else "ok"


def window_state(w, limit):
    L, R = w["L"], w["R"]
    if w.get("camera_mm") is None and L is None and R is None:
        return "noscreen"
    vals = [v for v in (L, R) if v is not None]
    if L is None or R is None:
        return "flat" if vals and vals[0] > 200 else "unread"
    if min(L, R) > 200:
        return "swapped"
    if min(L, R) < 30 and max(L, R) > 200:
        return "flat"
    return "high" if max(L, R) > limit else "ok"


def speeds(pos, fps, k=3):
    """Per-frame camera speed (mm/s) from positions (None where unknown): central difference
    over +-k frames of a 5-frame median, so one bad pose does not make a spike."""
    n = len(pos)
    sm = [None] * n
    for i in range(n):
        near = [pos[j] for j in range(max(0, i - 2), min(n, i + 3)) if pos[j] is not None]
        if pos[i] is not None and len(near) >= 3:
            sm[i] = np.median(np.array(near), axis=0)
    out = [None] * n
    for i in range(n):
        a = next((j for j in range(max(0, i - k), i) if sm[j] is not None), None)
        b = next((j for j in range(min(n - 1, i + k), i, -1) if sm[j] is not None), None)
        if a is not None and b is not None and sm[i] is not None:
            out[i] = float(np.linalg.norm(sm[b] - sm[a]) / ((b - a) / fps))
    return out


def analyse_run(run, limit, log=print, filters=None):
    d = frames_dir(run)
    if d is None:
        return None
    frames = sorted(glob.glob(os.path.join(d, "cam_*.jpg")))
    old = os.path.join(d, "sweep_report.json")
    fps = 30.0
    if os.path.isfile(old):
        try:
            with open(old) as f:
                fps = float(json.load(f).get("fps", fps))
        except (OSError, ValueError):
            pass
    levels = run_meta(run).get("levels") or "dim"
    sweep.gp.set_levels(levels)                  # the analysis must read the run's own pattern
    t0 = time.perf_counter()
    per_frame = sweep.all_frame_records(frames, sweep.PANEL_MM, log=lambda *_: None)
    fst = None
    if filters:
        per_frame, fst = sweep.apply_filters(per_frame, fps=fps, **filters)
    rep = sweep.analyse_records(per_frame, fps, 0.5, sweep.PANEL_MM)
    took = time.perf_counter() - t0
    if "error" not in rep:
        ok, why = sweep.judge(rep, limit)
    else:
        ok, why = False, rep["error"]
    wins = rep.get("windows", [])
    for w in wins:
        w["state"] = window_state(w, limit)

    def win_at(t):
        return min(wins, key=lambda w: abs((w["t0"] + w["t1"]) / 2 - t)) if wins else None

    pos = []
    for recs in per_frame:
        ps = [r["pos"] for r in recs if r.get("pos") is not None]
        pos.append(np.mean(ps, axis=0) if ps else None)
    spd = speeds(pos, fps)
    fr = []
    for i, recs in enumerate(per_frame):
        t = i / fps
        w = win_at(t)
        st = frame_state(recs, w["state"] if w else None)
        x = {r["lens"]: r for r in recs}
        fr.append({"i": i, "t": round(t, 3), "state": st,
                   "L": None if "L" not in x or x["L"]["xt"] is None else round(x["L"]["xt"], 1),
                   "R": None if "R" not in x or x["R"]["xt"] is None else round(x["R"]["xt"], 1),
                   "pat": {k: v["pattern"] for k, v in x.items()},
                   "pos": None if pos[i] is None else [round(float(v), 1) for v in pos[i]],
                   "speed": None if spd[i] is None else round(spd[i], 1),
                   # the measured number: the half-second window (patterns A and B together)
                   "wL": w["L"] if w else None, "wR": w["R"] if w else None})
    for w in wins:
        sv = [f["speed"] for f in fr if w["t0"] <= f["t"] < w["t1"] and f["speed"] is not None]
        w["speed"] = round(float(np.median(sv)), 1) if sv else None
    out = {"run": run, "frames_dir": d, "frames": frames, "fps": fps, "per_frame": per_frame,
           "rep": rep, "passed": ok, "summary": why, "windows": wins, "fr": fr,
           "analysis_s": round(took, 1), "filters": fst, "levels": levels}
    try:
        out["measure"] = measure.measure_all(out, limit)
    except Exception as e:  # noqa: BLE001 - a measurement must never cost the report
        out["measure"] = {"error": f"{type(e).__name__}: {e}"}
    return out


def lag_finding(wins, limit):
    """Up to what camera speed is every window clean, and where the first problem starts."""
    pts = sorted(((w["speed"], w) for w in wins if w.get("speed") is not None and w["state"] != "noscreen"),
                 key=lambda p: p[0])
    if not pts:
        return None
    clean_to, first_bad = None, None
    for s, w in pts:
        if w["state"] == "ok":
            clean_to = s
        else:
            first_bad = (s, w)
            break
    fast_ok = max((s for s, w in pts if w["state"] == "ok"), default=None)
    return {"clean_to": clean_to, "first_bad": first_bad, "fastest_ok": fast_ok,
            "max_speed": pts[-1][0], "n": len(pts)}


# ------------------------------------------------------------------ pictures
class Decoder:
    """Camera JPEG -> both lenses at LENS_W x LENS_H in BGR. The NVIDIA GPU decodes and scales
    (nvJPEG + block mean) when it is there; else OpenCV."""

    def __init__(self):
        self.gpu = False
        try:
            import gpu_frames as gf
            gf._init()
            if gf._codec is not None:
                self.gf, self.cp, self.gpu = gf, gf._cp, True
                from concurrent.futures import ThreadPoolExecutor
                self.ex = ThreadPoolExecutor(2)
        except Exception:  # noqa: BLE001  no GPU: OpenCV below
            self.gpu = False

    def lenses(self, path):
        with open(path, "rb") as f:
            data = f.read()
        if self.gpu:
            im = self.gf._decode([data], self.ex)[0]
            if im is not None:
                h, w2 = im.shape[:2]
                half = w2 // 2
                fy, fx = h // LENS_H, max(1, (half * sweep.SQUEEZE) // LENS_W)
                out = []
                for k in range(2):
                    part = im[:LENS_H * fy, k * half:(k + 1) * half].astype(self.cp.float32)
                    # undo the 2x horizontal squeeze while shrinking: rows /fy, columns /(fx/squeeze)
                    cx = int(fx / sweep.SQUEEZE)
                    part = part[:, :(part.shape[1] // cx) * cx]
                    small = part.reshape(LENS_H, fy, part.shape[1] // cx, cx, 3).mean(axis=(1, 3))
                    small = small[:, :LENS_W] if small.shape[1] >= LENS_W else small
                    out.append(small)
                both = [self.cp.asnumpy(o).astype(np.uint8) for o in out]
                if not int(self.gf._bgr()):
                    both = [b[..., ::-1].copy() for b in both]
                return [cv2.resize(b, (LENS_W, LENS_H), interpolation=cv2.INTER_AREA) if b.shape[:2] != (LENS_H, LENS_W)
                        else b for b in both]
        img = cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)
        half = img.shape[1] // 2
        return [cv2.resize(img[:, k * half:(k + 1) * half], (LENS_W, LENS_H), interpolation=cv2.INTER_AREA)
                for k in range(2)]


def _put(img, txt, org, scale=0.6, col=(240, 240, 240), th=1, plate=True):
    if plate:
        (tw, tht), bl = cv2.getTextSize(txt, cv2.FONT_HERSHEY_SIMPLEX, scale, th)
        x, y = org
        sub = img[max(0, y - tht - 6):y + bl + 4, max(0, x - 6):x + tw + 6]
        sub[:] = (sub * 0.3).astype(np.uint8)
    cv2.putText(img, txt, org, cv2.FONT_HERSHEY_SIMPLEX, scale, col, th, cv2.LINE_AA)


def _fmt(v):
    return "--" if v is None else (">999 %" if v > 999 else f"{v:.1f} %")


def _proj(H, pts, s):
    p = cv2.perspectiveTransform(np.float32([pts]), H)[0] * s
    return p.astype(np.int32)


def overlay_lens(img, rec, lens, wval=None):
    """Draw what the analysis tracked and measured onto one lens picture (square pixels)."""
    side = "LEFT" if lens == "L" else "RIGHT"
    if rec is None:
        _put(img, f"{side} lens: screen markers not found", (10, 28), col=(130, 130, 255))
        return img
    s = LENS_W / rec["size"][0]                      # record coordinates are square pixels
    H = rec["H"]
    outline = _proj(H, [(0, 0), (pattern.W, 0), (pattern.W, pattern.H), (0, pattern.H)], s)
    cv2.polylines(img, [outline], True, (255, 200, 60), 2, cv2.LINE_AA)
    for mid, c in rec["corners"].items():
        pts = (np.array(c) * s).astype(np.int32)
        cv2.polylines(img, [pts], True, (60, 220, 60), 2, cv2.LINE_AA)
    rr, (x0, x1) = pattern.rows()
    own = pattern.lit_rows(rec["pattern"], lens)
    other = pattern.lit_rows(rec["pattern"], "R" if lens == "L" else "L")[0]
    for ri, (y0, y1) in enumerate(rr):
        q = _proj(H, [(x0, y0), (x1, y0), (x1, y1), (x0, y1)], s)
        if ri in own:
            col, name = (60, 220, 60), "own view"
        elif ri == other:
            col, name = (60, 60, 240), "other eye (leak measured)"
        else:
            col, name = (200, 200, 200), "black reference"
        cv2.polylines(img, [q], True, col, 2 if ri != other else 3, cv2.LINE_AA)
        _put(img, name, (int(q[0][0]) + 6, int(q[0][1]) + 18), 0.42, col)
    _put(img, f"{side} lens  pattern {rec['pattern']}  crosstalk {_fmt(wval)} (this half second)", (10, 28), 0.65)
    return img


def compose(lenses, recs, f, run_name, n_frames):
    """Both lenses with their overlays + a state banner."""
    by = {r["lens"]: r for r in recs}
    pics = [overlay_lens(lenses[k].copy(), by.get(l), l, f["w" + l]) for k, l in enumerate("LR")]
    top = np.hstack(pics)
    cv2.line(top, (LENS_W, 0), (LENS_W, LENS_H), (20, 20, 20), 3)
    label, hexcol, _, _ = STATES[f["state"]]
    bar = np.zeros((56, top.shape[1], 3), np.uint8)
    bar[:] = _bgr(hexcol)
    ink = _ink(f["state"])
    cv2.putText(bar, label, (14, 38), cv2.FONT_HERSHEY_SIMPLEX, 0.95, ink, 2, cv2.LINE_AA)
    info = f"t {f['t']:.2f} s  frame {f['i'] + 1}/{n_frames}"
    if f["pos"]:
        x, y, z = f["pos"]
        info += f"   camera x {x:+.0f}  y {y:+.0f}  dist {z:.0f} mm"
    if f["speed"] is not None:
        info += f"   speed {f['speed']:.0f} mm/s"
    cv2.putText(bar, info, (330, 36), cv2.FONT_HERSHEY_SIMPLEX, 0.6, ink, 1, cv2.LINE_AA)
    return np.vstack([top, bar])


def pick_issue_frames(fr, per_frame, max_n=8):
    """One representative frame per stretch of trouble, worst kinds first; plus the cleanest frame."""
    eps, cur = [], None
    for f in fr:
        bad = f["state"] != "ok"
        if bad and cur and cur["state"] == f["state"] and f["i"] - cur["frames"][-1] <= 3:
            cur["frames"].append(f["i"])
        elif bad:
            cur = {"state": f["state"], "frames": [f["i"]]}
            eps.append(cur)
        else:
            cur = None if not bad else cur
    picks = []
    for e in eps:
        idx = e["frames"]
        if e["state"] == "high":
            rep = max(idx, key=lambda i: max(v for v in (fr[i]["wL"], fr[i]["wR"], fr[i]["L"], fr[i]["R"], -1e9)
                                             if v is not None))
        else:
            rep = idx[len(idx) // 2]
        picks.append({"i": rep, "state": e["state"], "t0": fr[idx[0]]["t"], "t1": fr[idx[-1]]["t"],
                      "n": len(idx)})
    picks.sort(key=lambda p: (SEVERITY.index(p["state"]), -p["n"]))
    # keep the kinds varied: at most 3 of a kind, then fill
    out, per = [], {}
    for p in picks:
        if per.get(p["state"], 0) < (1 if p["state"] in ("unread", "noscreen") else 3):
            out.append(p)
            per[p["state"]] = per.get(p["state"], 0) + 1
    out = out[:max_n]
    ok = [f for f in fr if f["state"] == "ok" and f["wL"] is not None and f["wR"] is not None
          and f["L"] is not None and f["R"] is not None]
    best = min(ok, key=lambda f: (max(f["wL"], f["wR"]), abs(f["L"] - f["wL"]) + abs(f["R"] - f["wR"]))) if ok else None
    return out, best


def render(res, out_dir, ffmpeg, log=print):
    """Stills for the picked frames + the whole run as an overlay video."""
    dec = Decoder()
    fr, frames, per_frame = res["fr"], res["frames"], res["per_frame"]
    picks, best = pick_issue_frames(fr, per_frame)
    want = {p["i"] for p in picks} | ({best["i"]} if best else set())
    w, h = 2 * LENS_W, LENS_H + 56
    vid = os.path.join(out_dir, "run.mp4")
    cmd = [ffmpeg, "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "bgr24", "-s", f"{w}x{h}",
           "-framerate", str(res["fps"]), "-i", "pipe:0", "-vf", "scale=1440:-2", "-c:v", "libx264",
           "-pix_fmt", "yuv420p", "-crf", "24", "-preset", "medium", "-movflags", "+faststart", vid]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    stills = {}
    try:
        for f in fr:
            img = compose(dec.lenses(frames[f["i"]]), per_frame[f["i"]], f, res["name"], len(frames))
            p.stdin.write(img.tobytes())
            if f["i"] in want:
                name = f"frame_{f['i'] + 1:04d}.jpg"
                cv2.imwrite(os.path.join(out_dir, name), img, [cv2.IMWRITE_JPEG_QUALITY, 88])
                stills[f["i"]] = name
    finally:
        p.stdin.close()
        p.wait()
    return picks, best, stills, ("run.mp4" if p.returncode == 0 else None)


# ------------------------------------------------------------------ SVG charts
def _esc(s):
    return html.escape(str(s), quote=True)


def _shape(kind, x, y, r, fill, extra=""):
    if kind == "circle":
        return f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{r}" fill="{fill}" {extra}/>'
    if kind == "square":
        return f'<rect x="{x - r:.1f}" y="{y - r:.1f}" width="{2 * r}" height="{2 * r}" rx="1" fill="{fill}" {extra}/>'
    if kind == "triangle":
        return f'<path d="M{x:.1f},{y - r * 1.2:.1f} L{x + r * 1.1:.1f},{y + r * 0.8:.1f} L{x - r * 1.1:.1f},{y + r * 0.8:.1f} Z" fill="{fill}" {extra}/>'
    if kind == "diamond":
        return f'<path d="M{x:.1f},{y - r * 1.3:.1f} L{x + r * 1.3:.1f},{y:.1f} L{x:.1f},{y + r * 1.3:.1f} L{x - r * 1.3:.1f},{y:.1f} Z" fill="{fill}" {extra}/>'
    return (f'<path d="M{x - r:.1f},{y - r:.1f} L{x + r:.1f},{y + r:.1f} M{x + r:.1f},{y - r:.1f} L{x - r:.1f},{y + r:.1f}" '
            f'stroke="{fill}" stroke-width="2.5" {extra}/>')


class Axes:
    def __init__(self, w, h, xr, yr, pad=(52, 16, 18, 40)):
        self.w, self.h, self.xr, self.yr = w, h, xr, yr
        self.l, self.r, self.t, self.b = pad
        self.parts = []

    def X(self, v):
        return self.l + (v - self.xr[0]) / (self.xr[1] - self.xr[0]) * (self.w - self.l - self.r)

    def Y(self, v):
        return self.h - self.b - (v - self.yr[0]) / (self.yr[1] - self.yr[0]) * (self.h - self.t - self.b)

    def grid(self, xticks, yticks, xlabel, ylabel, yfmt="{:g}", xfmt="{:g}"):
        g = []
        for v in yticks:
            y = self.Y(v)
            g.append(f'<line class="grid" x1="{self.l}" x2="{self.w - self.r}" y1="{y:.1f}" y2="{y:.1f}"/>')
            g.append(f'<text class="tick" x="{self.l - 6}" y="{y + 4:.1f}" text-anchor="end">{yfmt.format(v)}</text>')
        for v in xticks:
            x = self.X(v)
            g.append(f'<text class="tick" x="{x:.1f}" y="{self.h - self.b + 16}" text-anchor="middle">{xfmt.format(v)}</text>')
        g.append(f'<line class="axis" x1="{self.l}" x2="{self.w - self.r}" y1="{self.h - self.b}" y2="{self.h - self.b}"/>')
        g.append(f'<text class="atitle" x="{(self.l + self.w - self.r) / 2:.1f}" y="{self.h - 6}" text-anchor="middle">{_esc(xlabel)}</text>')
        g.append(f'<text class="atitle" transform="translate(13,{(self.t + self.h - self.b) / 2:.1f}) rotate(-90)" text-anchor="middle">{_esc(ylabel)}</text>')
        self.parts = g + self.parts

    def svg(self, cls="", attrs=""):
        return (f'<svg class="chart {cls}" viewBox="0 0 {self.w} {self.h}" role="img" {attrs}>'
                + "".join(self.parts) + "</svg>")


def _ticks(lo, hi, n=5):
    span = hi - lo
    step = 10 ** np.floor(np.log10(span / n)) if span > 0 else 1
    for m in (1, 2, 5, 10):
        if span / (step * m) <= n:
            step *= m
            break
    a = np.ceil(lo / step) * step
    return [round(v, 6) for v in np.arange(a, hi + 1e-9, step)]


def _ylo(vals):
    vs = [v for v in vals if v is not None]
    return float(np.floor(min([0.0] + vs) / 5) * 5) if vs and min(vs) > -50 else 0.0


def _ycap(vals, limit):
    vs = [v for v in vals if v is not None]
    top = max([limit * 1.6] + [v for v in vs if v <= 60])
    return float(np.ceil(top / 5) * 5)


def chart_time(res, limit):
    wins = [w for w in res["windows"]]
    T = max(len(res["frames"]) / res["fps"], 0.5)
    vals = [w[l] for w in wins for l in "LR"]
    cap, lo = _ycap(vals, limit), _ylo(vals)
    ax = Axes(720, 280, (0, T), (lo, cap), pad=(52, 16, 14, 58))
    p = ax.parts
    # state strip under the plot
    for w in wins:
        x0, x1 = ax.X((w["t0"] + w["t1"]) / 2 - 0.125), ax.X((w["t0"] + w["t1"]) / 2 + 0.125)
        p.append(f'<rect x="{x0:.1f}" y="{ax.h - 34}" width="{max(1, x1 - x0 - 2):.1f}" height="8" rx="2" '
                 f'fill="{STATES[w["state"]][1]}"><title>{w["t0"]:.2f}-{w["t1"]:.2f} s: {STATES[w["state"]][0]}</title></rect>')
    y = ax.Y(limit)
    p.append(f'<line class="limit" x1="{ax.l}" x2="{ax.w - ax.r}" y1="{y:.1f}" y2="{y:.1f}"/>'
             f'<text class="tick" x="{ax.w - ax.r}" y="{y - 5:.1f}" text-anchor="end">limit {limit:g} %</text>')
    for lens, var in (("L", "--s1"), ("R", "--s2")):
        pts = [((w["t0"] + w["t1"]) / 2, w[lens]) for w in wins if w[lens] is not None]
        segs, cur = [], []
        for t, v in pts:
            cur.append(f"{ax.X(t):.1f},{ax.Y(min(v, cap)):.1f}")
        if len(cur) > 1:
            p.append(f'<polyline points="{" ".join(cur)}" fill="none" stroke="var({var})" stroke-width="2"/>')
        for t, v in pts:
            off = v > cap
            yy = ax.Y(min(v, cap))
            shape = _shape("triangle" if off else "circle", ax.X(t), yy, 4.5, f"var({var})",
                           'stroke="var(--surface)" stroke-width="2"')
            p.append(f'<g class="pt" data-t="{t:.2f}">{shape}<title>{"Left" if lens == "L" else "Right"} lens, '
                     f'{t:.2f} s: {_fmt(v)}</title></g>')
            if off:
                p.append(f'<text class="tick" x="{ax.X(t) + 6:.1f}" y="{yy + 4:.1f}">{_fmt(v)}</text>')
    p.append(f'<line id="cursor" class="cursor" x1="{ax.l}" x2="{ax.l}" y1="{ax.t}" y2="{ax.h - ax.b}"/>')
    ax.grid(_ticks(0, T, 8), _ticks(lo, cap), "time (s) - click to jump the video there", "crosstalk %")
    return ax.svg("timechart", f'data-l="{ax.l}" data-r="{ax.w - ax.r}" data-t="{T}"')


def chart_by_x(res, limit):
    wins = [w for w in res["windows"] if w.get("camera_mm")]
    if not wins:
        return None
    xs = [w["camera_mm"][0] for w in wins]
    lo, hi = min(xs + [-50]) - 20, max(xs + [50]) + 20
    vals = [w[l] for w in wins for l in "LR"]
    cap, ylo = _ycap(vals, limit), _ylo(vals)
    ax = Axes(720, 260, (lo, hi), (ylo, cap))
    p = ax.parts
    y = ax.Y(limit)
    p.append(f'<line class="limit" x1="{ax.l}" x2="{ax.w - ax.r}" y1="{y:.1f}" y2="{y:.1f}"/>')
    for lens, var in (("L", "--s1"), ("R", "--s2")):
        for w in wins:
            v = w[lens]
            if v is None:
                continue
            x = w["camera_mm"][0]
            off = v > cap
            p.append(f'<g class="pt" data-t="{(w["t0"] + w["t1"]) / 2:.2f}">' +
                     _shape("triangle" if off else "circle", ax.X(x), ax.Y(min(v, cap)), 4.5, f"var({var})",
                            'stroke="var(--surface)" stroke-width="2"') +
                     f'<title>{"Left" if lens == "L" else "Right"} lens at x {x:+.0f} mm: {_fmt(v)}</title></g>')
    ax.grid(_ticks(lo, hi, 7), _ticks(ylo, cap), "camera x (mm, + = right of screen centre)", "crosstalk %",
            xfmt="{:+g}")
    return ax.svg()


def chart_speed(points, limit, title_note=""):
    """points: (speed mm/s, worse-lens crosstalk %, state, tooltip)."""
    allp = [p for p in points if p[0] is not None]
    pts = [p for p in allp if p[1] is not None and p[2] in ("ok", "high")]
    if not pts:
        return None
    left_out = len(allp) - len(pts)
    hi = max(p[0] for p in pts) * 1.08 + 10
    cap, lo = _ycap([p[1] for p in pts], limit), _ylo([p[1] for p in pts])
    ax = Axes(720, 280, (0, hi), (lo, cap))
    p = ax.parts
    y = ax.Y(limit)
    p.append(f'<line class="limit" x1="{ax.l}" x2="{ax.w - ax.r}" y1="{y:.1f}" y2="{y:.1f}"/>'
             f'<text class="tick" x="{ax.w - ax.r}" y="{y - 5:.1f}" text-anchor="end">limit {limit:g} %</text>')
    for s, v, st, tip, t in pts:
        off = v > cap
        p.append(f'<g class="pt" data-t="{t}">' +
                 _shape(STATES[st][2], ax.X(s), ax.Y(min(v, cap)), 5, STATES[st][1],
                        'stroke="var(--surface)" stroke-width="1.5"') + f'<title>{_esc(tip)}</title></g>')
    ax.grid(_ticks(0, hi, 7), _ticks(lo, cap), "camera speed (mm/s)", "worse lens crosstalk %")
    note = (f'<p class="note">Only 3D readings are plotted; {left_out} readings in 2D, eyes swapped or unreadable are left out '
            "(their crosstalk number does not mean anything) and are on the position map.</p>") if left_out else ""
    return ax.svg() + note


def chart_map(fr_all, view):
    """Camera positions coloured by what the weave did there. view: 'top' (x, distance) or 'front' (x, y)."""
    pts = [f for f in fr_all if f.get("pos")]
    if not pts:
        return None
    if view == "top":
        xr = (-300, 300)
        zs = [f["pos"][2] for f in pts]
        yr = (0, max(800, max(zs) + 30))
        ax = Axes(440, 340, xr, yr, pad=(52, 16, 10, 40))
        p = ax.parts
        # distance grows downward from the screen (at the top): flip the y mapping
        ax.Y = lambda v, _a=ax: _a.t + (v - _a.yr[0]) / (_a.yr[1] - _a.yr[0]) * (_a.h - _a.t - _a.b)
        a, b = ax.X(-sweep.PANEL_MM[0] / 2), ax.X(sweep.PANEL_MM[0] / 2)
        p.append(f'<line class="panel" x1="{a:.1f}" x2="{b:.1f}" y1="{ax.t:.1f}" y2="{ax.t:.1f}"/>'
                 f'<text class="tick" x="{(a + b) / 2:.1f}" y="{ax.t + 16:.1f}" text-anchor="middle">screen</text>')
        get = lambda f: (f["pos"][0], f["pos"][2])  # noqa: E731
        ylabel = "distance from screen (mm)"
    elif view == "side":
        zs = [f["pos"][2] for f in pts]
        xr, yr = (0, max(800, max(zs) + 30)), (-250, 250)
        ax = Axes(440, 340, xr, yr)
        p = ax.parts
        h2 = sweep.PANEL_MM[1] / 2
        p.append(f'<line class="panel" x1="{ax.X(0) + 2:.1f}" x2="{ax.X(0) + 2:.1f}" y1="{ax.Y(h2):.1f}" y2="{ax.Y(-h2):.1f}"/>'
                 f'<text class="tick" x="{ax.X(0) + 8:.1f}" y="{ax.Y(h2) - 6:.1f}">screen</text>')
        get = lambda f: (f["pos"][2], f["pos"][1])  # noqa: E731
        ylabel = "height (mm, + = above screen centre)"
    else:
        xr, yr = (-300, 300), (-250, 250)
        ax = Axes(440, 340, xr, yr)
        p = ax.parts
        w2, h2 = sweep.PANEL_MM[0] / 2, sweep.PANEL_MM[1] / 2
        p.append(f'<rect class="panelr" x="{ax.X(-w2):.1f}" y="{ax.Y(h2):.1f}" width="{ax.X(w2) - ax.X(-w2):.1f}" '
                 f'height="{ax.Y(-h2) - ax.Y(h2):.1f}"/>')
        get = lambda f: (f["pos"][0], f["pos"][1])  # noqa: E731
        ylabel = "height (mm, + = above screen centre)"
    order = {s: i for i, s in enumerate(["ok", "unread", "high", "flat", "swapped"])}
    for f in sorted(pts, key=lambda f: order.get(f["state"], 0)):    # problems drawn on top
        x, y = get(f)
        st = f["state"]
        tip = f'{f.get("run", "")} {f["t"]:.2f} s: {STATES[st][0]} at x {f["pos"][0]:+.0f}, y {f["pos"][1]:+.0f}, dist {f["pos"][2]:.0f} mm'
        p.append(f'<g class="pt" data-t="{f["t"]}">' + _shape(STATES[st][2], ax.X(x), ax.Y(y), 4, STATES[st][1],
                                                           'stroke="var(--surface)" stroke-width="1"') +
                 f'<title>{_esc(tip)}</title></g>')
    if view == "top":
        g = []
        for v in _ticks(*yr):
            yy = ax.Y(v)
            g.append(f'<line class="grid" x1="{ax.l}" x2="{ax.w - ax.r}" y1="{yy:.1f}" y2="{yy:.1f}"/>'
                     f'<text class="tick" x="{ax.l - 6}" y="{yy + 4:.1f}" text-anchor="end">{v:g}</text>')
        for v in _ticks(*xr, 6):
            g.append(f'<text class="tick" x="{ax.X(v):.1f}" y="{ax.h - ax.b + 16}" text-anchor="middle">{v:+g}</text>')
        g.append(f'<text class="atitle" x="{(ax.l + ax.w - ax.r) / 2:.1f}" y="{ax.h - 6}" text-anchor="middle">camera x (mm)</text>'
                 f'<text class="atitle" transform="translate(13,{(ax.t + ax.h - ax.b) / 2:.1f}) rotate(-90)" text-anchor="middle">{ylabel}</text>')
        ax.parts = g + ax.parts
    elif view == "side":
        ax.grid(_ticks(*xr, 6), _ticks(*yr), "distance from screen (mm)", ylabel, yfmt="{:+g}")
    else:
        ax.grid(_ticks(*xr, 6), _ticks(*yr), "camera x (mm)", ylabel, xfmt="{:+g}", yfmt="{:+g}")
    return ax.svg()


# ------------------------------------------------------------------ more measurements (measure.py)
def brightness_section(rep, bin_mm=20.0):
    """Brightness stability: how much the white (the reference row, lit in both views) changes from frame to frame,
    per sweep and by camera position. None when the sweep has no brightness readings."""
    br = rep.get("brightness") or {}
    if not any((br.get(l) or {}).get("rms_pct") is not None for l in "LR"):
        return None
    bins = {}
    for w in rep.get("windows") or []:
        v = [w.get("bright_" + l) for l in "LR"]
        v = [x for x in v if x is not None]
        if v and w.get("camera_mm"):
            bins.setdefault(round(w["camera_mm"][0] / bin_mm) * bin_mm, []).append(max(v))
    xs = sorted(bins)
    chart = chart_line(xs, [float(np.mean(bins[x])) for x in xs], "camera x (mm)", "rms %") if len(xs) >= 2 else None
    rows = "".join(f'<tr><td>{l}</td><td class="num">{_fmt2((br.get(l) or {}).get("rms_pct"))}</td>'
                   f'<td class="num">{_fmt2((br.get(l) or {}).get("p95_pct"))}</td>'
                   f'<td class="num">{_fmt2((br.get(l) or {}).get("max_pct"))}</td>'
                   f'<td class="num">{(br.get(l) or {}).get("pairs", 0)}</td></tr>' for l in "LR")
    return ('<h2>Brightness stability: the white from frame to frame</h2><p class="sub">The reference row is lit '
            'in both views, so it is the white. Each frame\'s reference greys calibrate the camera and the next '
            'frame is read through that calibration: the change between two frames, in panel light, without '
            'trusting the camera\'s curve. The camera\'s exposure cannot be locked, but it changes slowly, so a '
            'frame-to-frame number shows fast pumping (with head movement), not slow drift. Shown, not judged: no '
            'limit is agreed yet.</p><div class="card"><table><tr><th>lens</th><th class="num">rms</th>'
            '<th class="num">95th percentile</th><th class="num">largest step</th><th class="num">frame pairs</th>'
            f'</tr>{rows}</table>' + (f'<p class="note">rms per half second, worse lens, by camera x:</p>{chart}'
                                       if chart else "") + "</div>")


def _fmt2(v):
    return "--" if v is None else f"{v:.2f} %"


def chart_line(xs, ys, xlabel, ylabel, mark_x=None, band=None, w=440, h=240):
    """A small line chart; mark_x: a vertical line (e.g. the lag found); band: (x0, x1) shaded."""
    if not xs:
        return None
    lo, hi = min(ys + [0.0]), max(ys + [0.0])
    if hi - lo < 1e-6:
        hi = lo + 1
    pad = 0.08 * (hi - lo)
    ax = Axes(w, h, (min(xs), max(xs)), (lo - pad, hi + pad))
    p = ax.parts
    if band:
        p.append(f'<rect x="{ax.X(band[0]):.1f}" y="{ax.t}" width="{max(2, ax.X(band[1]) - ax.X(band[0])):.1f}" '
                 f'height="{ax.h - ax.t - ax.b}" fill="var(--s1)" fill-opacity="0.12"/>')
    if lo < 0 < hi:
        p.append(f'<line class="grid" x1="{ax.l}" x2="{ax.w - ax.r}" y1="{ax.Y(0):.1f}" y2="{ax.Y(0):.1f}"/>')
    p.append('<polyline points="' + " ".join(f"{ax.X(x):.1f},{ax.Y(y):.1f}" for x, y in zip(xs, ys)) +
             '" fill="none" stroke="var(--s1)" stroke-width="2"/>')
    if mark_x is not None:
        p.append(f'<line class="limit" x1="{ax.X(mark_x):.1f}" x2="{ax.X(mark_x):.1f}" y1="{ax.t}" y2="{ax.h - ax.b}"/>')
    ax.grid(_ticks(min(xs), max(xs), 6), _ticks(lo - pad, hi + pad, 4), xlabel, ylabel)
    return '<div style="max-width:560px">' + ax.svg() + "</div>"


def _tbl(head, rows):
    return ('<div class="tbl"><table><tr>' + "".join(f"<th>{_esc(h)}</th>" for h in head) + "</tr>" +
            "".join("<tr>" + "".join(f'<td class="num">{_esc(str(c))}</td>' for c in r) + "</tr>" for r in rows) +
            "</table></div>")


def measure_section(res):
    """HTML for the five extra measurements (measure.measure_all), or ''."""
    m = res.get("measure")
    if not m:
        return ""
    if "error" in m:
        return f'<h2>More measurements</h2><p class="card note">Not available: {_esc(m["error"])}</p>'
    b = ['<h2>More measurements</h2><p class="sub">Worked out from the same frames. Each says when this run cannot '
         "answer it, and which guide pass would (<code>--guide-pass width|height|lag</code>, "
         "<code>--levels dim-mix</code>).</p>"]

    lg, sr = m["lag"], m["stop_response"]
    c = '<div class="card"><b>1. Tracking lag</b><p>' + _esc(lg["text"]) + "</p>"
    if lg.get("curve"):
        c += chart_line([t for t, _ in lg["curve"]], [r for _, r in lg["curve"]], "assumed lag (ms)",
                        "fit (correlation)", lg.get("lag_ms") or lg.get("lag_ms_guess"),
                        tuple(lg["lag_range_ms"]) if lg.get("lag_range_ms") else None)
        c += ('<p class="note">For each assumed lag, how well "where the camera was that long ago" explains the extra '
              "crosstalk now. A clear peak is the lag; a flat line means this run's movement cannot tell lags apart.</p>")
    if lg.get("confidence") == "good" and sr.get("stops", 0) >= 3 and sr.get("t_ms"):
        c += chart_line(sr["t_ms"], sr["excess"], "time from the camera stopping (ms)", "extra crosstalk (points)", 0)
        c += (f'<p class="note">Averaged over {sr["stops"]} stops. With lag the extra crosstalk lasts about the lag after '
              "the stop." + (f' Here it halved after {sr["settle_ms"]} ms.' if sr.get("settle_ms") else "") + "</p>")
    b.append(c + "</div>")

    tl = m["tolerance"]
    c = '<div class="card"><b>2. Sweet spot</b><p>' + _esc(tl["text"]) + "</p>"
    if tl.get("profile"):
        c += _tbl(["eye error (mm)", "frames", "extra crosstalk (points)"],
                  [[f"{a}-{bb}", n, v] for a, bb, n, v in tl["profile"]])
    c += ('<p class="note">Unsigned: a two-view weave leaks the same whichever way the eye drifts, so these frames '
          "cannot say which side the weave sits on.</p>")
    b.append(c + "</div>")

    vo = m["volume"]
    c = '<div class="card"><b>3. Where 3D works in space</b><p>' + _esc(vo["text"]) + "</p>"
    side = chart_map(res["fr"], "side")
    if side:
        c += '<div style="max-width:560px">' + side + "</div>" + '<p class="note">From the side: distance across, height up. Same colours as the maps above.</p>'
    if vo.get("by_distance"):
        c += _tbl(["distance (mm)", "frames", "3D share", "x in 3D (mm)", "x 3D ok (mm)", "2D frames", "swapped"],
                  [[f'{r["dist_mm"][0]:.0f}-{r["dist_mm"][1]:.0f}', r["frames"], f'{100 * r["share_3d"]:.0f} %',
                    "--" if not r["x_3d"] else f'{r["x_3d"][0]:+d}..{r["x_3d"][1]:+d}',
                    "--" if not r["x_ok"] else f'{r["x_ok"][0]:+d}..{r["x_ok"][1]:+d}',
                    r["frames_2d"], r["frames_swapped"]] for r in vo["by_distance"]])
    if vo.get("by_height"):
        c += _tbl(["height (mm)", "frames", "3D share", "x in 3D (mm)", "2D frames"],
                  [[f'{r["y_mm"][0]:+.0f}..{r["y_mm"][1]:+.0f}', r["frames"], f'{100 * r["share_3d"]:.0f} %',
                    "--" if not r["x_3d"] else f'{r["x_3d"][0]:+d}..{r["x_3d"][1]:+d}', r["frames_2d"]]
                   for r in vo["by_height"]])
    b.append(c + "</div>")

    sw = m["switches"]
    c = '<div class="card"><b>4. Switching between 3D and 2D</b><p>' + _esc(sw["text"]) + "</p>"
    if sw.get("episodes_2d"):
        def _p(v):
            return "--" if not v else f"{v[0]:+.0f}, {v[1]:+.0f}, {v[2]:.0f}"
        c += _tbl(["2D from (s)", "to (s)", "lasted (s)", "back to 3D", "still before 3D (s)", "camera at start", "camera at end"],
                  [[e["from_s"], e["to_s"], e["lasted_s"], "yes" if e["back_to_3d"] else "no",
                    "--" if e.get("still_before_3d_s") is None else e["still_before_3d_s"],
                    _p(e["pos_at_start"]), _p(e["pos_at_end"])] for e in sw["episodes_2d"]])
        c += ('<p class="note">The camera gives a frame every 33 ms, so a change is timed to the gap between the last '
              "frame on one side and the first on the other.</p>")
    b.append(c + "</div>")

    un = m["uniformity"]
    c = '<div class="card"><b>5. Across the screen</b><p>' + _esc(un["text"]) + "</p>"
    if un.get("cells"):
        steps = [st["name"] for st in un["steps"]]
        rows = []
        for lens in "LR":
            for row in ("upper", "lower"):
                d = {x["step"]: x["median"] for x in un["cells"] if x["lens"] == lens and x["row"] == row}
                if d:
                    rows.append([f"{lens} lens, {row} row"] + [d.get(n, "--") for n in steps])
        c += _tbl(["crosstalk % by grey step, screen left to right"] + [n.replace("grey", "g") for n in steps], rows)
        c += ('<p class="note">Each lens reads the leak in its wrong row: the upper row (row 0) or the lower middle row '
              "(row 2). The dimmest steps (g8-g20) carry little light and read noisily; a negative number means the "
              "black reference came out above the leak, not a negative leak. A reflection of the room light on the glass also raises a row's reading, so check the "
              "reflection filter before reading a difference as the panel's.</p>")
    b.append(c + "</div>")
    return "".join(b)


# ------------------------------------------------------------------ the zone schematic
ZONE_ORDER = ["ok", "high", "flat", "swapped"]          # states a camera position can be judged by
ZONE_WORDS = {"ok": "3D worked", "high": "3D, crosstalk too high", "flat": "2D fallback (tracker lost the camera)",
              "swapped": "eyes swapped"}


def _cells(pts, get, step):
    """Bin positions into cells -> {(i, j): Counter of states} (unread / no-screen frames are not a verdict)."""
    import collections
    cells = {}
    for f in pts:
        if f["state"] not in ZONE_ORDER:
            continue
        a, b = get(f)
        k = (int(np.floor(a / step[0])), int(np.floor(b / step[1])))
        cells.setdefault(k, collections.Counter())[f["state"]] += 1
    return cells


def _cell_rects(cells, step, X, Y, flip=False):
    out = []
    for (i, j), c in sorted(cells.items()):
        n = sum(c.values())
        st = max(ZONE_ORDER, key=lambda s: (c[s], -ZONE_ORDER.index(s)))
        share = c[st] / n
        op = 0.35 + 0.55 * min(1.0, n / 6.0)
        x0, x1 = X(i * step[0]), X((i + 1) * step[0])
        y0, y1 = Y(j * step[1]), Y((j + 1) * step[1])
        tip = f"{n} frames here: " + ", ".join(f"{c[s]} {ZONE_WORDS[s]}" for s in ZONE_ORDER if c[s])
        mixed = share < 0.75
        dash = ' stroke="var(--ink)" stroke-width="1" stroke-dasharray="2 2"' if mixed else ''
        out.append(f'<rect x="{min(x0, x1) + 0.6:.1f}" y="{min(y0, y1) + 0.6:.1f}" width="{abs(x1 - x0) - 1.2:.1f}" '
                   f'height="{abs(y1 - y0) - 1.2:.1f}" rx="3" fill="{STATES[st][1]}" fill-opacity="{op:.2f}"'
                   f'{dash}>'
                   f"<title>{_esc(tip)}</title></rect>")
    return out


def _pct(n, d):
    v = 100.0 * n / d
    return "<1 %" if 0 < v < 0.5 else f"{v:.0f} %"


def schematic(fr_all, panel_mm=None, note="", dots=False):
    """A drawn schematic of where the weave worked: the panel from above and from the front, the space in front of
    it in cells, each cell coloured by what the weave did there most of the time. -> HTML or None."""
    pts = [f for f in fr_all if f.get("pos")]
    if not pts:
        return None
    pw, ph = panel_mm or sweep.PANEL_MM
    counts = {s: sum(1 for f in pts if f["state"] == s) for s in ZONE_ORDER}
    order = {s: i for i, s in enumerate(["unread", "ok", "high", "flat", "swapped"])}

    def marks(get, step, X, Y):
        if not dots:
            return _cell_rects(_cells(pts, get, step), step, X, Y)
        out = []
        for f in sorted(pts, key=lambda f: order.get(f["state"], -1)):    # problems drawn on top
            if f["state"] not in order:
                continue
            a, b = get(f)
            st = f["state"]
            tip = (f'{f.get("run", "")} {f["t"]:.2f} s: {STATES[st][0]} at x {f["pos"][0]:+.0f}, '
                   f'y {f["pos"][1]:+.0f}, dist {f["pos"][2]:.0f} mm')
            out.append(f'<g class="pt" data-t="{f["t"]}">' + _shape(STATES[st][2], X(a), Y(b), 4.5, STATES[st][1],
                       'stroke="var(--surface)" stroke-width="1"') + f'<title>{_esc(tip)}</title></g>')
        return out
    judged = sum(counts.values())
    if not judged:
        return None

    # ---- from above: the screen across the top, distance growing downward
    W, H = 520, 430
    xr = (-320.0, 320.0)
    zmax = max(700.0, float(np.ceil((max(f["pos"][2] for f in pts) + 60) / 100.0) * 100))
    L, R, T, B = 54, 16, 78, 44
    X = lambda v: L + (v - xr[0]) / (xr[1] - xr[0]) * (W - L - R)  # noqa: E731
    Y = lambda z: T + z / zmax * (H - T - B)  # noqa: E731
    g = []
    for z in range(100, int(zmax) + 1, 100):                    # distance rings
        g.append(f'<line x1="{L}" x2="{W - R}" y1="{Y(z):.1f}" y2="{Y(z):.1f}" stroke="var(--grid)"/>'
                 f'<text class="tick" x="{L - 6}" y="{Y(z) + 4:.1f}" text-anchor="end">{z}</text>')
    for x in (-300, -200, -100, 0, 100, 200, 300):
        g.append(f'<line x1="{X(x):.1f}" x2="{X(x):.1f}" y1="{T}" y2="{H - B}" stroke="var(--grid)" stroke-dasharray="2 4"/>'
                 f'<text class="tick" x="{X(x):.1f}" y="{H - B + 16}" text-anchor="middle">{x:+d}</text>')
    g.append(f'<line x1="{X(0):.1f}" x2="{X(0):.1f}" y1="{T}" y2="{H - B}" stroke="var(--axis)"/>')
    # where the screen's light goes: lines from the panel edges, a guide only
    g.append(f'<path d="M{X(-pw / 2):.1f},{T} L{X(-320):.1f},{Y(zmax * 0.9):.1f} M{X(pw / 2):.1f},{T} '
             f'L{X(320):.1f},{Y(zmax * 0.9):.1f}" stroke="var(--axis)" stroke-dasharray="6 5" fill="none"/>')
    g += marks(lambda f: (f["pos"][0], f["pos"][2]), (40.0, 50.0), X, Y)
    # the camera's path, run by run, faint
    byrun = {}
    for f in pts:
        byrun.setdefault(f.get("run", ""), []).append(f)
    for fs in (() if dots else byrun.values()):
        fs = sorted(fs, key=lambda f: f["t"])
        d = " ".join(f'{"M" if k == 0 else "L"}{X(f["pos"][0]):.1f},{Y(f["pos"][2]):.1f}' for k, f in enumerate(fs))
        g.append(f'<path d="{d}" fill="none" stroke="var(--ink)" stroke-opacity=".28" stroke-width="1"/>')
    # the monitor, from above: panel, back and stand
    a, b = X(-pw / 2), X(pw / 2)
    g.append(f'<rect x="{a - 6:.1f}" y="{T - 30}" width="{b - a + 12:.1f}" height="16" rx="5" fill="var(--ink2)" opacity=".35"/>'
             f'<rect x="{(a + b) / 2 - 40:.1f}" y="{T - 56}" width="80" height="26" rx="6" fill="var(--ink2)" opacity=".25"/>'
             f'<rect x="{a - 6:.1f}" y="{T - 14}" width="{b - a + 12:.1f}" height="14" rx="3" fill="var(--ink)"/>'
             f'<rect x="{a:.1f}" y="{T - 4}" width="{b - a:.1f}" height="4" fill="#5aa9ff"/>'
             f'<circle cx="{(a + b) / 2:.1f}" cy="{T - 9}" r="3.5" fill="#fbb315"/>'
             f'<text class="tick" x="{b + 12:.1f}" y="{T - 4}">3D panel</text>'
             f'<text class="tick" x="{(a + b) / 2 + 8:.1f}" y="{T - 18}">tracker camera</text>')
    g.append(f'<text class="atitle" x="{(L + W - R) / 2:.1f}" y="{H - 6}" text-anchor="middle">left / right of screen centre (mm)</text>'
             f'<text class="atitle" transform="translate(14,{(T + H - B) / 2:.1f}) rotate(-90)" text-anchor="middle">distance from screen (mm)</text>')
    top = (f'<svg class="chart schem" viewBox="0 0 {W} {H}" role="img" aria-label="Weave result by camera position, seen from above">'
           + "".join(g) + "</svg>")

    # ---- from the front: the monitor, and the cells over the plane the camera moved in
    W2, H2 = 520, 430
    xr2, yr2 = (-320.0, 320.0), (-260.0, 260.0)
    L2, R2, T2, B2 = 54, 16, 16, 44
    X2 = lambda v: L2 + (v - xr2[0]) / (xr2[1] - xr2[0]) * (W2 - L2 - R2)  # noqa: E731
    Y2 = lambda v: H2 - B2 - (v - yr2[0]) / (yr2[1] - yr2[0]) * (H2 - T2 - B2)  # noqa: E731
    g = []
    for v in (-200, -100, 0, 100, 200):
        g.append(f'<line x1="{L2}" x2="{W2 - R2}" y1="{Y2(v):.1f}" y2="{Y2(v):.1f}" stroke="var(--grid)" stroke-dasharray="2 4"/>'
                 f'<text class="tick" x="{L2 - 6}" y="{Y2(v) + 4:.1f}" text-anchor="end">{v:+d}</text>')
    for x in (-300, -200, -100, 0, 100, 200, 300):
        g.append(f'<text class="tick" x="{X2(x):.1f}" y="{H2 - B2 + 16}" text-anchor="middle">{x:+d}</text>')
    bz = 14.0
    bx0, bx1 = X2(-pw / 2 - bz), X2(pw / 2 + bz)
    by0, by1 = Y2(ph / 2 + bz + 8), Y2(-ph / 2 - bz)
    g.append(  # stand and the dark screen, under the cells
        f'<rect x="{X2(-18):.1f}" y="{by1:.1f}" width="{X2(18) - X2(-18):.1f}" height="{Y2(-ph / 2 - 90) - by1:.1f}" fill="var(--ink2)" opacity=".35"/>'
        f'<rect x="{X2(-110):.1f}" y="{Y2(-ph / 2 - 90):.1f}" width="{X2(110) - X2(-110):.1f}" height="10" rx="4" fill="var(--ink2)" opacity=".45"/>'
        f'<rect x="{X2(-pw / 2):.1f}" y="{Y2(ph / 2):.1f}" width="{X2(pw / 2) - X2(-pw / 2):.1f}" height="{Y2(-ph / 2) - Y2(ph / 2):.1f}" '
        f'rx="2" fill="#16324f" opacity=".6"/>')
    g += marks(lambda f: (f["pos"][0], f["pos"][1]), (40.0, 40.0), X2, Y2)
    g.append(  # bezel and screen edge as outlines on top, so the cells stay readable
        f'<rect x="{bx0:.1f}" y="{by0:.1f}" width="{bx1 - bx0:.1f}" height="{by1 - by0:.1f}" rx="8" fill="none" stroke="var(--ink)" stroke-width="3"/>'
        f'<rect x="{X2(-pw / 2):.1f}" y="{Y2(ph / 2):.1f}" width="{X2(pw / 2) - X2(-pw / 2):.1f}" height="{Y2(-ph / 2) - Y2(ph / 2):.1f}" '
        f'rx="2" fill="none" stroke="#5aa9ff" stroke-width="1.5"/>'
        f'<circle cx="{X2(0):.1f}" cy="{Y2(ph / 2 + bz / 2 + 4):.1f}" r="5" fill="#fbb315" stroke="var(--surface)" stroke-width="1.5"/>'
        f'<text class="tick" x="{X2(0):.1f}" y="{by0 - 8:.1f}" text-anchor="middle">tracker camera &#9662;</text>')
    g.append(f'<text class="atitle" x="{(L2 + W2 - R2) / 2:.1f}" y="{H2 - 6}" text-anchor="middle">left / right of screen centre (mm)</text>'
             f'<text class="atitle" transform="translate(14,{(T2 + H2 - B2) / 2:.1f}) rotate(-90)" text-anchor="middle">height (mm, + = above screen centre)</text>')
    front = (f'<svg class="chart schem" viewBox="0 0 {W2} {H2}" role="img" aria-label="Weave result by camera position, seen from the front">'
             + "".join(g) + "</svg>")

    ok_pct = 100.0 * counts["ok"] / judged
    key = "".join(f'<span class="zk"><i style="background:{STATES[s][1]}"></i>{_esc(ZONE_WORDS[s])} '
                  f'<b>{_pct(counts[s], judged)}</b></span>' for s in ZONE_ORDER if counts[s] or s == "ok")
    if dots:
        nun = sum(1 for f in pts if f["state"] == "unread")
        key = "".join(f'<span class="zk">' + f'<svg width="14" height="14">{_shape(STATES[s][2], 7, 7, 5, STATES[s][1], "")}</svg>'
                      f'{_esc(ZONE_WORDS.get(s, "rows not readable"))} <b>{counts[s] if s in counts else nun}</b></span>'
                      for s in ZONE_ORDER + ["unread"] if (counts.get(s) or (s == "unread" and nun) or s == "ok"))
        return ('<div class="card schemcard">'
                '<p class="schemhead">Every frame where the camera position is known, drawn where the camera was. '
                'Problems are drawn on top. Hover a mark for its time; on a run page, click it to jump the video there.</p>'
                f'<div class="zkey">{key}</div>'
                f'<div class="two"><div><b>From above</b>{top}</div><div><b>From the front</b>{front}</div></div>'
                + (f'<p class="note">{_esc(note)}</p>' if note else "") + "</div>")
    return ('<div class="card schemcard">'
            f'<p class="schemhead"><b>{_pct(counts["ok"], judged)}</b> of the {judged} judged frames were in working 3D. Each square is a '
            '4 x 5 cm patch (from above) or 4 x 4 cm (from the front), coloured by what the weave did there most of the '
            'time; paler = fewer frames, dashed edge = mixed. The grey line is the camera\'s path.</p>'
            f'<div class="zkey">{key}</div>'
            f'<div class="two"><div><b>From above</b>{top}</div><div><b>From the front</b>{front}</div></div>'
            + (f'<p class="note">{_esc(note)}</p>' if note else "") + "</div>")


def legend(states=("ok", "high", "flat", "swapped", "unread", "noscreen")):
    items = []
    for s in states:
        label, col, shape, what = STATES[s]
        items.append(f'<span class="lg" title="{_esc(what)}"><svg width="16" height="16" viewBox="0 0 16 16">'
                     f'{_shape(shape, 8, 8, 5, col)}</svg>{_esc(label)}</span>')
    return '<div class="legend">' + "".join(items) + "</div>"


# ------------------------------------------------------------------ HTML
CSS = """
:root{--surface:#ffffff;--plane:#f9f9f9;--ink:#191919;--ink2:#666666;--grid:#e7e7e7;--axis:#c2c2c2;
--s1:#257de0;--s2:#f47230;--good:#0aac23;--warn:#fbb315;--serious:#f18a59;--crit:#dc3c3d;--card:#ffffff;--line:#e3e3e3}
@media (prefers-color-scheme:dark){:root:not([data-theme="light"]){--surface:#191919;--plane:#0b0b0b;--ink:#efefef;
--ink2:#9c9c9c;--grid:#303030;--axis:#474747;--s1:#338ced;--s2:#e76624;--card:#191919;--line:#303030;color-scheme:dark}}
:root[data-theme="dark"]{--surface:#191919;--plane:#0b0b0b;--ink:#efefef;--ink2:#9c9c9c;--grid:#303030;--axis:#474747;
--s1:#338ced;--s2:#e76624;--card:#191919;--line:#303030;color-scheme:dark}
.back{display:inline-block;margin-bottom:10px;font-size:14px}
*{box-sizing:border-box}body{margin:0;background:var(--plane);color:var(--ink);font:15px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif}
main{max-width:1180px;margin:0 auto;padding-block:24px 64px;padding-left:max(16px,env(safe-area-inset-left,0px));padding-right:max(16px,env(safe-area-inset-right,0px))}h1{font-size:24px;margin:0 0 4px}h2{font-size:18px;margin:36px 0 8px}
.sub{color:var(--ink2);margin:0 0 16px}.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:16px;margin:12px 0}
.verdict{display:flex;gap:16px;align-items:center;flex-wrap:wrap}.chip{display:inline-flex;gap:6px;align-items:center;font-weight:600;
padding:4px 12px;border-radius:999px;color:#fff}.chip.pass{background:var(--good)}.chip.fail{background:var(--crit)}
.stats{display:flex;gap:28px;flex-wrap:wrap}.stat b{display:block;font-size:22px}.stat span{color:var(--ink2);font-size:13px}
.chart{width:100%;height:auto;display:block}.grid{stroke:var(--grid);stroke-width:1}.axis{stroke:var(--axis);stroke-width:1}
.tick{fill:var(--ink2);font-size:11px}.atitle{fill:var(--ink2);font-size:12px}.limit{stroke:var(--ink2);stroke-dasharray:5 4;stroke-width:1.2}
.cursor{stroke:var(--ink);stroke-width:1.5;opacity:.6}.panel{stroke:var(--ink);stroke-width:5;stroke-linecap:round}
.panelr{fill:none;stroke:var(--ink2);stroke-width:1.5;stroke-dasharray:4 3}
.zkey{display:flex;flex-wrap:wrap;gap:6px 18px;margin:6px 0 10px}.zk{display:inline-flex;align-items:center;gap:6px;font-size:14px}.zk i{width:14px;height:14px;border-radius:3px;display:inline-block}.schemhead{margin:0 0 4px}.schemhead b{font-size:22px}
.pt{cursor:pointer}.pt:hover>*{filter:brightness(1.15);stroke:var(--ink)}
.legend{display:flex;gap:16px;flex-wrap:wrap;margin:6px 0 2px;color:var(--ink2);font-size:13px}.lg{display:inline-flex;gap:6px;align-items:center}
.two{display:grid;grid-template-columns:1fr 1fr;gap:16px}@media (max-width:760px){.two{grid-template-columns:1fr}}
.frames{display:grid;grid-template-columns:1fr;gap:16px}.frame img{width:100%;border-radius:6px;display:block;cursor:pointer}
.frame p{margin:8px 0 0}.tag{display:inline-block;font-weight:600;font-size:12px;padding:2px 8px;border-radius:4px;margin-right:6px}
video{width:100%;border-radius:8px;background:#000}table{border-collapse:collapse;width:100%;font-size:14px}
th,td{text-align:left;padding:7px 10px;border-bottom:1px solid var(--line);vertical-align:top}th{color:var(--ink2);font-weight:600}
td.num{font-variant-numeric:tabular-nums}a{color:var(--s1)}.note{color:var(--ink2);font-size:13px}
.howto{columns:2;column-gap:28px}@media (max-width:760px){.howto{columns:1}}
.tbl{overflow-x:auto}
"""

JS = """
const v=document.querySelector('video');
if(v){v.playbackRate=0.5;const tc=document.querySelector('.timechart');
 const cur=document.getElementById('cursor');
 if(tc&&cur){const L=+tc.dataset.l,R=+tc.dataset.r,T=+tc.dataset.t;
  v.addEventListener('timeupdate',()=>{const x=L+(R-L)*Math.min(1,v.currentTime/T);cur.setAttribute('x1',x);cur.setAttribute('x2',x)});
  tc.addEventListener('click',e=>{const p=tc.createSVGPoint();p.x=e.clientX;p.y=e.clientY;
   const q=p.matrixTransform(tc.getScreenCTM().inverse());v.currentTime=Math.max(0,(q.x-L)/(R-L)*T);v.pause();});}
 document.querySelectorAll('[data-seek]').forEach(el=>el.addEventListener('click',()=>{v.currentTime=+el.dataset.seek;v.pause();
  v.scrollIntoView({behavior:'smooth',block:'center'})}));
 document.querySelectorAll('.pt').forEach(el=>el.addEventListener('click',()=>{if(el.closest('.timechart'))return;
  v.currentTime=+el.dataset.t;v.pause();v.scrollIntoView({behavior:'smooth',block:'center'})}));}
"""


def page(title, body, desc=""):
    return (f'<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">'
            f'<meta name="claude:viewport-fit-sides" content="cover">'
            f'<title>{_esc(title)}</title><meta name="description" content="{_esc(desc)}"><style>{CSS}</style></head>'
            f'<body><main>{body}</main><script>{JS}</script></body></html>')


def explain_state(st):
    return STATES[st][3]


def context_text(meta):
    """One line: the build, the panel and the room the run was on (report.json "context",
    "preflight", "start_gate"); empty for runs from before they were recorded."""
    c = meta.get("context") or {}
    v = c.get("versions") or {}
    parts = []
    for key, label in (("runtime", "runtime"), ("leia_plugin", "LeiaSR plug-in"), ("sr_tracker", "SR tracker")):
        if v.get(key):
            parts.append(f"{label} {v[key]}")
    panel = [x for x in (c.get("panel_id"), c.get("sr_device"), c.get("screen")) if x]
    if panel:
        parts.append("panel " + " / ".join(panel))
    g = meta.get("start_gate") or {}
    if g.get("waited_s") is not None:
        from preflight import start_label
        parts.append(f"{start_label(g)} after {g['waited_s']:g} s, reflection up to {100 * (g.get('reflection_max') or 0):.0f} %")
        t = g.get("tracker")
        if t is not None:
            parts.append("SR tracker's camera at the 2D start: " + (t["problem"] if t.get("problem") else "no sign of a problem"))
    pf = meta.get("preflight") or []
    if pf:
        bad = [p["name"] for p in pf if p.get("ok") is False]
        parts.append("pre-flight " + ("ok" if not bad else "FAILED: " + ", ".join(bad)))
    if c.get("note"):
        parts.append(f"note: {c['note']}")
    return " · ".join(parts)


def run_page(res, meta, picks, best, stills, video, limit, guide_video=None):
    rep, fr = res["rep"], res["fr"]
    lag = lag_finding(res["windows"], limit)
    counts = {s: sum(1 for f in fr if f["state"] == s) for s in STATES}
    n = len(fr)
    title = f"Weave QA {meta['name']}"
    b = ['<a class="back" href="../../index.html">&larr; All runs</a>'
         f'<h1>Weave QA run {_esc(meta["name"])}{" (with filters)" if res.get("filters") else ""}</h1>'
         f'<p class="sub">{_esc(meta.get("started") or "")} · target: <b>{_esc(meta["target"])}</b> · {n} camera frames at '
         f'{res["fps"]:g} fps · limit {limit:g} % per lens · analysed in {res["analysis_s"]} s</p>'
         f'<p class="sub">{_esc(sweep.filters_text(res.get("filters")))}</p>']
    ctx = context_text(meta)
    if ctx:
        b.append(f'<p class="sub">{_esc(ctx)}</p>')
    chip = "pass" if res["passed"] else "fail"
    b.append(f'<div class="card verdict"><span class="chip {chip}">{"✓ PASS" if res["passed"] else "✕ FAIL"}</span>'
             f'<span>{_esc(res["summary"])}</span></div>')
    med = rep.get("median", {})
    stats = [("median crosstalk L", _fmt(med.get("L"))), ("median crosstalk R", _fmt(med.get("R"))),
             ("half-second readings", f'{rep.get("windows_used", 0)}'),
             ("camera covered x", f'{rep["covered_x_mm"][0]:+.0f}..{rep["covered_x_mm"][1]:+.0f} mm' if rep.get("covered_x_mm") else "--")]
    br = rep.get("brightness") or {}
    brv = [(br.get(l) or {}).get("rms_pct") for l in "LR"]
    if any(v is not None for v in brv):
        stats.append(("white frame to frame rms", " / ".join("--" if v is None else f"{v:.2f} %" for v in brv)))
    if lag and lag["clean_to"] is not None:
        stats.append(("clean up to", f'{lag["clean_to"]:.0f} mm/s'))
    b.append('<div class="card stats">' + "".join(f'<div class="stat"><b>{_esc(v)}</b><span>{_esc(k)}</span></div>'
                                                  for k, v in stats) + "</div>")
    b.append('<div class="card"><b>What the frames show</b>' + legend() +
             '<p class="note">' + " · ".join(f'{STATES[s][0]}: {counts[s]} of {n} frames' for s in STATES if counts[s]) +
             "</p></div>")

    if guide_video:                      # --guide-video: the live strips as the operator saw them
        b.append('<h2>What the live guide showed</h2><p class="sub">Recorded during the run, in real time: the top '
                 'strip (left/right crosstalk of the last half second, the near/far grid of camera positions '
                 'covered, distance and the spoken cue) over the two lens pictures with the pattern rows the '
                 'analysis reads. "A only" / "B only" / "no clean read" mean no full reading, not a bad weave.</p>'
                 f'<div class="card"><video src="{guide_video}" controls preload="metadata" playsinline></video></div>')

    # problem frames
    b.append("<h2>Frames with problems</h2>"
             '<p class="sub">One frame per stretch of trouble, worst kinds first (eyes swapped, 2D, high crosstalk; at most one unreadable and one screen-not-found). Drawn on each lens: '
             '<b>blue outline</b> = the screen as tracked, <b>green squares</b> = corner markers found, '
             '<b>green rows</b> = this lens\'s own view, <b>red row</b> = the other eye\'s view, where the leak is '
             'measured, <b>grey row</b> = black reference. Click a picture to see that moment in the video.</p>')
    if not picks:
        b.append('<p class="card">No problem frames in this run.</p>')
    b.append('<div class="frames">')
    for pk in picks:
        f = fr[pk["i"]]
        st = pk["state"]
        label, col, _, what = STATES[st]
        ink = "#0b0b0b" if st == "high" else "#ffffff"
        span = f'{pk["t0"]:.2f}-{pk["t1"]:.2f} s ({pk["n"]} frames)' if pk["n"] > 1 else f'{pk["t0"]:.2f} s'
        where = (f' · camera x {f["pos"][0]:+.0f}, y {f["pos"][1]:+.0f}, dist {f["pos"][2]:.0f} mm' if f["pos"] else "")
        spd = f' · moving {f["speed"]:.0f} mm/s' if f["speed"] is not None else ""
        b.append(f'<div class="card frame"><img src="{stills.get(pk["i"], "")}" alt="frame {pk["i"] + 1}: {_esc(label)}" '
                 f'data-seek="{f["t"]}" loading="lazy"><p><span class="tag" style="background:{col};color:{ink}">{_esc(label)}</span>'
                 f'<b>{span}</b> · crosstalk L {_fmt(f["wL"])}, R {_fmt(f["wR"])} (that half second){where}{spd}</p>'
                 f'<p class="note">{_esc(what)}.</p></div>')
    if best is not None:
        b.append(f'<div class="card frame"><img src="{stills.get(best["i"], "")}" alt="cleanest frame" data-seek="{best["t"]}" '
                 f'loading="lazy"><p><span class="tag" style="background:{STATES["ok"][1]};color:#fff">For comparison</span>'
                 f'<b>cleanest moment, {best["t"]:.2f} s</b> · crosstalk L {_fmt(best["wL"])}, R {_fmt(best["wR"])}</p></div>')
    b.append("</div>")

    if video:
        b.append('<h2>The whole run</h2><p class="sub">Half speed. The bar under the picture is the state of that frame; '
                 'click the chart below to jump.</p>'
                 f'<div class="card"><video src="{video}" controls preload="metadata" playsinline></video></div>')
    b.append('<h2>Crosstalk over the run</h2><div class="card">'
             '<div class="legend"><span class="lg"><svg width="22" height="10"><line x1="0" x2="22" y1="5" y2="5" stroke="var(--s1)" stroke-width="2"/></svg>Left lens</span>'
             '<span class="lg"><svg width="22" height="10"><line x1="0" x2="22" y1="5" y2="5" stroke="var(--s2)" stroke-width="2"/></svg>Right lens</span>'
             '<span class="lg">▲ = off the scale (value printed)</span><span class="lg">strip = state of each half second</span></div>'
             + chart_time(res, limit) + "</div>")
    bx = chart_by_x(res, limit)
    if bx:
        b.append('<h2>Crosstalk by camera position</h2><div class="card">' + bx + "</div>")
    bb = brightness_section(rep)
    if bb:
        b.append(bb)

    # speed
    sp = [(w["speed"], max(v for v in (w["L"], w["R"]) if v is not None) if (w["L"] is not None or w["R"] is not None) else None,
           w["state"], f'{w["t0"]:.2f}-{w["t1"]:.2f} s: {w["speed"]} mm/s, {STATES[w["state"]][0]}, L {_fmt(w["L"])} R {_fmt(w["R"])}',
           (w["t0"] + w["t1"]) / 2)
          for w in res["windows"] if w.get("speed") is not None]
    sc = chart_speed(sp, limit)
    b.append("<h2>Does the weave keep up? Crosstalk by camera speed</h2>")
    if lag:
        if lag["first_bad"] is None:
            txt = (f'Every half second was clean, up to the fastest movement in this run ({lag["max_speed"]:.0f} mm/s). '
                   "Move faster in a later run to find the limit.")
        else:
            s, w = lag["first_bad"]
            txt = (f'Clean up to <b>{lag["clean_to"]:.0f} mm/s</b> when there was a clean reading at all; the slowest problem '
                   f'reading was <b>{STATES[w["state"]][0].lower()}</b> at {s:.0f} mm/s ({w["t0"]:.2f} s). '
                   if lag["clean_to"] is not None else
                   f'The slowest reading already had a problem: {STATES[w["state"]][0].lower()} at {s:.0f} mm/s. ')
            if lag["fastest_ok"] is not None and lag["fastest_ok"] > s:
                txt += (f'But there were clean readings up to {lag["fastest_ok"]:.0f} mm/s, so speed alone does not explain '
                        "the problem; check the position map (the camera may have left the viewing zone).")
        b.append(f'<p class="sub">{txt}</p>')
    if sc:
        b.append('<div class="card">' + legend(("ok", "high")) + sc +
                 '<p class="note">Each point is one half second: its median camera speed and the worse lens. '
                 "If the weave lags the tracker, crosstalk climbs with speed. Speed and position change together in "
                 "a hand sweep, so read this with the map below.</p></div>")

    sch = schematic(fr)
    if sch:
        b.append("<h2>Where the weave worked</h2>" + sch)
    dm = schematic(fr, dots=True)
    if dm:
        b.append("<h2>Where the camera was, and what the weave did there</h2>" + dm)

    b.append(measure_section(res))

    # table view of the half-second readings
    rows = "".join(f'<tr><td class="num">{w["t0"]:.2f}-{w["t1"]:.2f}</td><td>{STATES[w["state"]][0]}</td>'
                   f'<td class="num">{_fmt(w["L"])}</td><td class="num">{_fmt(w["R"])}</td>'
                   f'<td class="num">{"--" if not w.get("camera_mm") else "%+.0f, %+.0f, %.0f" % tuple(w["camera_mm"])}</td>'
                   f'<td class="num">{"--" if w.get("speed") is None else w["speed"]}</td></tr>' for w in res["windows"])
    b.append('<h2>All half-second readings</h2><div class="card tbl"><table><tr><th>time (s)</th><th>state</th><th>L</th>'
             f'<th>R</th><th>camera x, y, dist (mm)</th><th>speed (mm/s)</th></tr>{rows}</table></div>')
    b.append(f'<p class="note">Frames: {_esc(res["frames_dir"])}. Built {time.strftime("%Y-%m-%d %H:%M")} by tools/weave_qa/report.py. '
             + _geometry_note(rep) + "</p>")
    return page(title, "".join(b), f"Weave QA run {meta['name']}: {res['summary']}")


def _geometry_note(rep):
    """Where the camera positions come from, and whether the lens spacing confirms them."""
    sep = rep.get("lens_separation_mm", "--")
    cal = rep.get("calibration")
    if not cal:
        return (f"Camera positions: focal length estimated from this run, no calibration; the lens spacing reads "
                f"{sep} mm (the real one is about 63 mm), so positions are approximate. "
                "Run weave_qa.py --calibrate once to fix that.")
    chk = rep.get("geometry_check") or {}
    ok = chk.get("ok")
    return (f"Camera positions: calibrated lenses ({_esc(str(cal.get('created')))}, {_esc(str(cal.get('path')))}). "
            f"Lens spacing reads {sep} mm against {cal.get('baseline_mm')} mm calibrated"
            + ("" if ok is None else (" (agrees)." if ok else
                                      " (DOES NOT AGREE: another camera, or the panel size is not the one calibrated)."))
            + " ")


def build_run(run, out=None, ffmpeg=None, limit=LIMIT, log=print, filters=None):
    """Analyse one run and write its report. -> summary dict (also report_summary.json).
    With filters (sweep.apply_filters arguments) the report goes to <run>/report_filtered."""
    meta = run_meta(run)
    res = analyse_run(run, limit, log, filters)
    if res is None:
        log(f"{meta['name']}: no camera frames, skipped")
        return None
    res["name"] = meta["name"]
    out = out or os.path.join(run, "report_filtered" if filters else "report")
    os.makedirs(out, exist_ok=True)
    for old in glob.glob(os.path.join(out, "frame_*.jpg")):
        os.remove(old)
    picks, best, stills, video = render(res, out, capture.find_ffmpeg(ffmpeg), log)
    guide_video = None
    if os.path.exists(os.path.join(run, "guide.mp4")):
        shutil.copyfile(os.path.join(run, "guide.mp4"), os.path.join(out, "guide.mp4"))
        guide_video = "guide.mp4"
    with open(os.path.join(out, "report.html"), "w", encoding="utf-8") as f:
        f.write(run_page(res, meta, picks, best, stills, video, limit, guide_video))
    lag = lag_finding(res["windows"], limit)
    rp = res["rep"]
    kind = ("error" if "error" in rp else "2d" if rp.get("same_view_windows") else
            "swapped" if rp.get("swapped_windows") else "crosstalk")
    summ = {"name": meta["name"], "target": meta["target"], "verdict_kind": kind, "started": meta.get("started"), "passed": res["passed"],
            "summary": res["summary"], "median": res["rep"].get("median"), "worst": res["rep"].get("worst"),
            "windows_used": res["rep"].get("windows_used", 0), "frames": len(res["fr"]),
            "states": {s: sum(1 for f in res["fr"] if f["state"] == s) for s in STATES},
            "clean_to_mm_s": lag["clean_to"] if lag else None,
            "max_speed_mm_s": lag["max_speed"] if lag else None,
            "report": os.path.join(out, "report.html"),
            "filters": res.get("filters"), "filters_text": sweep.filters_text(res.get("filters")),
            "lens_separation_mm": res["rep"].get("lens_separation_mm"),
            "levels": res.get("levels"),
            "context": meta.get("context"), "start_gate": meta.get("start_gate"),
            "measure": {k: v.get("text") for k, v in (res.get("measure") or {}).items() if isinstance(v, dict)},
            "lag_ms": (res.get("measure") or {}).get("lag", {}).get("lag_ms"),
            "lag_confidence": (res.get("measure") or {}).get("lag", {}).get("confidence"),
            "points": [{"t": f["t"], "state": f["state"], "pos": f["pos"]} for f in res["fr"] if f["pos"]],
            "speed_points": [[w["speed"], max([v for v in (w["L"], w["R"]) if v is not None], default=None), w["state"],
                              round((w["t0"] + w["t1"]) / 2, 2)] for w in res["windows"] if w.get("speed") is not None]}
    with open(os.path.join(out, "report_summary.json"), "w") as f:
        json.dump(summ, f, indent=1, default=float)
    log(f"{meta['name']}: {'PASS' if res['passed'] else 'FAIL'} {res['summary']} -> {summ['report']}")
    return summ


def load_summaries(root):
    """report_summary.json of every run under root that already has a report."""
    out = []
    for p in sorted(glob.glob(os.path.join(root, "*", "report", "report_summary.json"))):
        try:
            with open(p) as f:
                out.append(json.load(f))
        except (OSError, ValueError):
            pass
    return out


def load_pairs(root):
    """(without, with filters) report summaries of every run under root that has both."""
    out = []
    for d in sorted(glob.glob(os.path.join(root, "*"))):
        got = []
        for sub in ("report", "report_filtered"):
            try:
                with open(os.path.join(d, sub, "report_summary.json")) as f:
                    got.append(json.load(f))
            except (OSError, ValueError):
                got.append(None)
        if got[0] and got[1]:
            out.append(tuple(got))
    return out


def build_index(summaries, out, limit=LIMIT):
    os.makedirs(out, exist_ok=True)
    S = [s for s in summaries if s]
    S.sort(key=lambda s: s.get("started") or s["name"])
    rel = lambda p: os.path.relpath(p, out).replace("\\", "/")  # noqa: E731
    b = ["<h1>Weave QA runs</h1>",
         f'<p class="sub">{len(S)} runs · limit {limit:g} % per lens · built {time.strftime("%Y-%m-%d %H:%M")}</p>']
    if os.path.isfile(os.path.join(out, "compare.html")):
        b.append('<p><a href="compare.html">The same runs with and without the optional filters &rarr;</a></p>')
    npass = sum(1 for s in S if s["passed"])
    b.append(f'<div class="card stats"><div class="stat"><b>{npass} of {len(S)}</b><span>runs passed</span></div>'
             f'<div class="stat"><b>{sum(s["frames"] for s in S)}</b><span>camera frames</span></div>'
             f'<div class="stat"><b>{len({s["target"] for s in S})}</b><span>test targets</span></div></div>')
    # by target
    tg = {}
    for s in S:
        tg.setdefault(s["target"], []).append(s)
    rows = []
    for t, ss in sorted(tg.items()):
        in3d = [s for s in ss if s.get("median") and s.get("verdict_kind") == "crosstalk"]
        meds = [max(s["median"]["L"], s["median"]["R"]) for s in in3d]
        worst = [max(s["worst"]["L"], s["worst"]["R"]) for s in in3d]
        fl = sum(s["states"].get("flat", 0) for s in ss)
        sw_ = sum(s["states"].get("swapped", 0) for s in ss)
        tot = sum(s["frames"] for s in ss)
        rows.append(f'<tr><td>{_esc(t)}</td><td class="num">{sum(1 for s in ss if s["passed"])} / {len(ss)}</td>'
                    f'<td class="num">{_fmt(float(np.median(meds))) if meds else "--"}</td>'
                    f'<td class="num">{_fmt(float(np.median(worst))) if worst else "--"}</td>'
                    f'<td class="num">{100 * fl / max(1, tot):.0f} %</td><td class="num">{100 * sw_ / max(1, tot):.0f} %</td></tr>')
    b.append("<h2>By test target</h2>"
             '<p class="sub">The same patterns through each app path. A problem that shows on one path only is in that '
             "path's code, not in the weave or the tracker.</p>"
             '<div class="card tbl"><table><tr><th>target</th><th>passed</th><th>typical median (worse lens, 3D runs)</th>'
             f'<th>typical worst (3D runs)</th><th>frames in 2D</th><th>frames swapped</th></tr>{"".join(rows)}</table></div>')
    # runs
    rows = []
    for s in S:
        chip = (f'<span class="tag" style="background:{"var(--good)" if s["passed"] else "var(--crit)"};color:#fff">'
                f'{"PASS" if s["passed"] else "FAIL"}</span>')
        med = s.get("median") or {}
        rows.append(f'<tr><td><a href="{rel(s["report"])}">{_esc(s["name"])}</a></td><td>{_esc(s.get("started") or "")}</td>'
                    f'<td>{_esc(s["target"])}</td><td>{chip}{_esc(s["summary"])}</td>'
                    f'<td class="num">{_fmt(med.get("L"))} / {_fmt(med.get("R"))}</td>'
                    f'<td class="num">{"--" if s.get("clean_to_mm_s") is None else "%.0f" % s["clean_to_mm_s"]}</td></tr>')
    b.append('<h2>Runs</h2><div class="card tbl"><table><tr><th>run</th><th>when</th><th>target</th><th>result</th>'
             f'<th>median L / R</th><th>clean up to (mm/s)</th></tr>{"".join(rows)}</table></div>')
    # merged map + speed
    allp = [dict(p, run=s["name"]) for s in S for p in s["points"]]
    sch = schematic(allp)
    if sch:
        b.append("<h2>All runs: where the weave worked</h2>" + sch)
    dm = schematic(allp, dots=True)
    if dm:
        b.append("<h2>All runs: where the camera was, and what the weave did there</h2>"
                 '<p class="sub">Where 2D fallback clusters is where the tracker loses the camera; '
                 "that is the map to improve the tracker against.</p>" + dm)
    sp = [(p[0], p[1], p[2], f'{s["name"]} {p[3]} s: {p[0]} mm/s, {STATES[p[2]][0]}, worse lens {_fmt(p[1])}', p[3])
          for s in S for p in s["speed_points"]]
    sc = chart_speed(sp, limit)
    if sc:
        b.append("<h2>All runs: crosstalk by camera speed</h2>"
                 '<div class="card">' + legend(("ok", "high")) + sc + "</div>")
    html_ = page("Weave QA runs", "".join(b), f"{npass} of {len(S)} weave QA runs passed")
    p = os.path.join(out, "index.html")
    with open(p, "w", encoding="utf-8") as f:
        f.write(html_)
    return p


def _side(sm):
    """Compact result of one summary for the comparison table."""
    if not sm:
        return "--", "--", "--", "--"
    kind = sm.get("verdict_kind")
    chip = (f'<span class="tag" style="background:{"var(--good)" if sm["passed"] else "var(--crit)"};color:#fff">'
            f'{"PASS" if sm["passed"] else "FAIL"}</span>')
    if kind in ("2d", "swapped", "error"):
        what = {"2d": "2D fallback", "swapped": "eyes swapped", "error": "not readable"}[kind]
        return chip + _esc(what), "--", "--", str(sm.get("windows_used", 0))
    med, w = sm.get("median") or {}, sm.get("worst") or {}
    return (chip, f'{_fmt(med.get("L"))} / {_fmt(med.get("R"))}',
            _fmt(max(w["L"], w["R"])) if w else "--", str(sm.get("windows_used", 0)))


def compare_notes(pairs):
    """Plain-language lines on what the filters changed, run by run."""
    notes = []
    for a, b in pairs:
        if not a or not b:
            continue
        n = a["name"]
        if a["passed"] != b["passed"]:
            notes.append(f'{n}: verdict changes from {"PASS" if a["passed"] else "FAIL"} to '
                         f'{"PASS" if b["passed"] else "FAIL"}.')
        if a.get("verdict_kind") == "crosstalk" and b.get("verdict_kind") == "crosstalk":
            for l in "LR":
                x, y = (a.get("median") or {}).get(l), (b.get("median") or {}).get(l)
                if x is not None and y is not None and abs(y - x) >= 3:
                    notes.append(f"{n}: median crosstalk of the {'left' if l == 'L' else 'right'} lens "
                                 f"{x:g} % -> {y:g} %.")
        wa, wb = a.get("windows_used", 0), b.get("windows_used", 0)
        if wa and wb < 0.6 * wa:
            notes.append(f"{n}: only {wb} of {wa} half-second readings are left, so the filtered result rests on "
                         "much less data. Treat it as a hint, not a measurement.")
    return notes


def build_compare(pairs, out, limit=LIMIT, title="Weave QA: with and without the optional filters", intro=""):
    """One page: every run without and with the optional filters, side by side.
    pairs = [(summary without, summary with)]. -> path of compare.html in out."""
    os.makedirs(out, exist_ok=True)
    pairs = [(a, b) for a, b in pairs if a or b]
    pairs.sort(key=lambda p: (p[0] or p[1]).get("started") or (p[0] or p[1])["name"])
    rel = lambda p: os.path.relpath(p, out).replace("\\", "/")  # noqa: E731
    on = next((b.get("filters") for _, b in pairs if b and b.get("filters")), None) or {}
    blur_thr = on.get("reject_blur") if on.get("reject_blur") is not None else sweep.BLUR_MIN_SHARP
    b_ = ['<a class="back" href="index.html">&larr; All runs</a>' if os.path.isfile(os.path.join(out, "index.html")) else "",
          f"<h1>{_esc(title)}</h1>",
          f'<p class="sub">{len(pairs)} runs · limit {limit:g} % per lens · built {time.strftime("%Y-%m-%d %H:%M")}</p>']
    if intro:
        b_.append(f'<div class="card">{intro}</div>')
    b_.append('<div class="card"><b>The two optional filters</b><ul>'
              f'<li><b>Blur rejection</b> (<code>--reject-blur</code>): a lens frame whose marker edges are smeared '
              f'(sharpness below {blur_thr:g}) or whose screen moved more than {sweep.BLUR_MAX_MOTION:g} px per 1/30 s '
              '(one camera frame) gives no crosstalk reading. Its position still counts.</li>'
              "<li><b>Reflection correction</b> (<code>--mask-reflections</code>): the pattern's black row is black "
              "in both views, so light there is room light reflected off the glass. Part of it is flare from the lit "
              "rows next to it, which grows with their brightness; light above that is a reflection. The black row is "
              "also the camera's zero point for <i>every</i> segment, so a reflection on part of it skews them all: "
              "leaving the hit segment out is not enough (the first version of this filter did that). Instead the hit "
              "segment's black row is put back on the flare line and the frame is read again, all segments kept. "
              "The check: the grey steps of one frame should all give the same crosstalk, and with the correction "
              "they do (on the worst run a typical frame spread &plusmn;19 % across them with the old mask, &plusmn;4 % now).</li></ul>"
              '<p class="sub">Both are off by default, so ordinary runs stay comparable with every earlier run.</p></div>')
    npa = sum(1 for a, _ in pairs if a and a["passed"])
    npb = sum(1 for _, b in pairs if b and b["passed"])
    nch = sum(1 for a, b in pairs if a and b and a["passed"] != b["passed"])
    b_.append(f'<div class="card stats"><div class="stat"><b>{npa} of {len(pairs)}</b><span>passed without</span></div>'
              f'<div class="stat"><b>{npb} of {len(pairs)}</b><span>passed with filters</span></div>'
              f'<div class="stat"><b>{nch}</b><span>verdicts changed</span></div></div>')
    notes = compare_notes(pairs)
    b_.append("<h2>What changed</h2>" + ('<div class="card"><ul>' + "".join(f"<li>{_esc(x)}</li>" for x in notes) +
                                         "</ul></div>" if notes else '<div class="card">Nothing material.</div>'))
    pa = [dict(p, run=a["name"]) for a, _ in pairs if a for p in a.get("points", [])]
    pb = [dict(p, run=b["name"]) for _, b in pairs if b for p in b.get("points", [])]
    sa_, sb_ = schematic(pa), schematic(pb)
    if sa_:
        b_.append("<h2>Where the weave worked: all runs, without the filters</h2>" + sa_)
    if sb_:
        b_.append("<h2>The same, with the filters</h2>" + sb_)
    da, db = schematic(pa, dots=True), schematic(pb, dots=True)
    if da:
        b_.append("<h2>Where the camera was: every frame, without the filters</h2>"
                  '<p class="sub">Each mark is one camera frame: 3D worked, crosstalk too high, or tracking lost (2D fallback).</p>' + da)
    if db:
        b_.append("<h2>The same, with the filters</h2>" + db)
    rows = []
    for a, b in pairs:
        r0 = a or b
        sa, sb = _side(a), _side(b)
        links = " · ".join(f'<a href="{rel(x["report"])}">{t}</a>' for x, t in ((a, "without"), (b, "with")) if x)
        removed = (b or {}).get("filters_text", "").replace("optional filters: ", "")
        rows.append(f'<tr><td>{_esc(r0["name"])}<br><span class="sub">{_esc(r0.get("target") or "")}</span></td>'
                    f'<td>{sa[0]}</td><td class="num">{sa[1]}</td><td class="num">{sa[2]}</td><td class="num">{sa[3]}</td>'
                    f'<td>{sb[0]}</td><td class="num">{sb[1]}</td><td class="num">{sb[2]}</td><td class="num">{sb[3]}</td>'
                    f'<td class="sub">{_esc(removed)}</td><td>{links}</td></tr>')
    b_.append("<h2>Run by run</h2>"
              '<div class="card tbl"><table><tr><th rowspan="2">run</th><th colspan="4">without filters (default)</th>'
              '<th colspan="4">with filters</th><th rowspan="2">what the filters removed</th>'
              '<th rowspan="2">reports</th></tr>'
              "<tr><th>result</th><th>median L / R %</th><th>worst %</th><th>readings</th>"
              "<th>result</th><th>median L / R %</th><th>worst %</th><th>readings</th></tr>"
              f'{"".join(rows)}</table></div>'
              '<p class="sub">Readings = half-second windows in which both lenses read both patterns. A run marked 2D '
              "fallback is one where the tracker lost the camera; the filters cannot change that.</p>")
    html_ = page(title, "".join(b_), f"{npa} vs {npb} of {len(pairs)} runs passed without / with the filters")
    p = os.path.join(out, "compare.html")
    with open(p, "w", encoding="utf-8") as f:
        f.write(html_)
    return p


def main():
    ap = argparse.ArgumentParser(description="Weave QA HTML reports")
    ap.add_argument("runs", nargs="*", help="run folders")
    ap.add_argument("--index", metavar="ROOT", help="report every run under ROOT and write ROOT/index.html")
    ap.add_argument("--out", help="index folder (default: ROOT)")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--max-crosstalk", type=float, default=LIMIT)
    ap.add_argument("--index-only", action="store_true", help="with --index: rebuild the index from existing run reports")
    ap.add_argument("--reject-blur", type=float, nargs="?", const=sweep.BLUR_MIN_SHARP, default=None, metavar="MIN_SHARP",
                    help="optional filter (see weave_qa.py); with it, each run is reported with and without")
    ap.add_argument("--mask-reflections", action="store_true", help="optional filter (see weave_qa.py)")
    ap.add_argument("--intro", metavar="HTML_FILE", help="a findings snippet to put at the top of compare.html")
    ap.add_argument("--calib", metavar="FILE", help="camera calibration for positions (default: calib.DEFAULT_PATH "
                    "if it exists)")
    ap.add_argument("--no-calib", action="store_true", help="positions from a focal length estimated per run")
    a = ap.parse_args()
    import calib
    sweep.set_calibration(None if a.no_calib else calib.load(a.calib))
    print("camera calibration:", sweep.CALIB["path"] if sweep.CALIB else "none")
    intro = open(a.intro, encoding="utf-8").read() if a.intro else ""
    flt = ({"reject_blur": a.reject_blur, "mask_reflections": a.mask_reflections}
           if a.reject_blur is not None or a.mask_reflections else None)
    if a.index and a.index_only:
        out = a.out or a.index
        pairs = load_pairs(a.index)
        if any(b for _, b in pairs):
            print("with vs without:", build_compare(pairs, out, a.max_crosstalk, intro=intro))
        print("index:", build_index(load_summaries(a.index), out, a.max_crosstalk))
        return
    runs = list(a.runs)
    if a.index:
        runs += sorted(d for d in glob.glob(os.path.join(a.index, "*")) if os.path.isdir(d) and frames_dir(d))
    if not runs:
        ap.error("no runs given")
    summ = [build_run(r, ffmpeg=a.ffmpeg, limit=a.max_crosstalk) for r in runs]
    if flt:
        filt = [build_run(r, ffmpeg=a.ffmpeg, limit=a.max_crosstalk, filters=flt) for r in runs]
        out = a.out or a.index or runs[0]
        print("with vs without:", build_compare(list(zip(summ, filt)), out, a.max_crosstalk, intro=intro))
    if a.index:
        print("index:", build_index(summ, a.out or a.index, a.max_crosstalk))


if __name__ == "__main__":
    main()
