#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, repeatability: the same sweep N times, and how much the answer moves.

A crosstalk number means little until we know how much it changes when nothing changes. This
puts N runs side by side (weave_qa.py --repeat N records them; any run folders work) and
reports, per measure, every run's value and the spread between them:

  - median crosstalk per lens, and a high reading (the 90th percentile of the worse lens over
    the half-second windows: the single worst window is one moment and jumps from run to run);
  - how much of the time the weave was 3D ok / high crosstalk / 2D / eyes swapped;
  - whether each run passed;
  - where the camera was (median distance and height, x range), so a spread caused by sweeping
    at another distance is told apart from a spread in the weave.

Verdict: repeatable when the medians stay within SPREAD_OK_PP of each other, the high readings
within HIGH_SPREAD_OK_PP, the share of 2D within FLAT_SPREAD_OK, and every run gets the same
pass/fail. The spreads are also what baseline.py uses to tell a real change from noise.

    python series.py RUN_DIR [RUN_DIR ...] [--out DIR] [--max-crosstalk 15]

Writes DIR/series.json and DIR/series.html.
"""
import argparse
import glob
import html
import json
import os
import sys
import time

import numpy as np

SPREAD_OK_PP = 3.0          # median crosstalk, max - min across runs (percentage points)
HIGH_SPREAD_OK_PP = 6.0     # 90th percentile reading
FLAT_SPREAD_OK = 0.15       # share of read windows in 2D
DIST_SPREAD_WARN_MM = 60.0  # the runs were not at the same distance
FLAT_LO, FLAT_HI = 30.0, 200.0   # same rule as sweep.py: one lens clean, the other sees the other view


def sweep_report_of(run_dir, since=None):
    """The run's sweep_report.json (sweep or live), or None. since (epoch seconds): ignore a report
    written before then, so a reused folder cannot hand back an earlier invocation's run."""
    for sub in ("sweep", "live"):
        p = os.path.join(run_dir, sub, "sweep_report.json")
        if os.path.isfile(p) and (since is None or os.path.getmtime(p) >= since):
            with open(p) as f:
                return json.load(f)
    return None


def window_state(w):
    L, R = w.get("L"), w.get("R")
    if L is None or R is None:
        return None
    if min(L, R) > FLAT_HI:
        return "swapped"
    if min(L, R) < FLAT_LO and max(L, R) > FLAT_HI:
        return "flat"
    return "xt"


def metrics(rep, limit=15.0):
    """One run's sweep report -> the measures compared across runs."""
    ws = rep.get("windows") or []
    st = [(w, window_state(w)) for w in ws]
    read = [(w, s) for w, s in st if s is not None]
    xt = [w for w, s in read if s == "xt"]
    worse = [max(w["L"], w["R"]) for w in xt]
    cams = [w["camera_mm"] for w, _ in read if w.get("camera_mm")]
    m = {
        "windows_read": len(read),
        "median_L": float(np.median([w["L"] for w in xt])) if xt else None,
        "median_R": float(np.median([w["R"] for w in xt])) if xt else None,
        "high": float(np.percentile(worse, 90)) if worse else None,
        "share_ok": (sum(1 for v in worse if v <= limit) / len(read)) if read else None,
        "share_high": (sum(1 for v in worse if v > limit) / len(read)) if read else None,
        "share_flat": (sum(1 for _, s in read if s == "flat") / len(read)) if read else None,
        "share_swapped": (sum(1 for _, s in read if s == "swapped") / len(read)) if read else None,
        # a run that could not be measured is neither a pass nor a fail
        "passed": None if rep.get("incomplete") else rep.get("passed"),
        "dist_mm": float(np.median([c[2] for c in cams])) if cams else None,
        "height_mm": float(np.median([c[1] for c in cams])) if cams else None,
        "x_range_mm": [float(min(c[0] for c in cams)), float(max(c[0] for c in cams))] if cams else None,
        "calibrated": bool(rep.get("calibration")),
        # brightness stability: the white's frame-to-frame rms, worse lens (shown, not judged: no limit agreed yet)
        "bright_rms": _worse_bright(rep),
    }
    return m


MEASURES = [  # key, label, unit, allowed spread (None = shown only)
    ("median_L", "median crosstalk, left lens", "%", SPREAD_OK_PP),
    ("median_R", "median crosstalk, right lens", "%", SPREAD_OK_PP),
    ("high", "high reading (90th percentile, worse lens)", "%", HIGH_SPREAD_OK_PP),
    ("bright_rms", "white frame to frame rms (worse lens)", "%2", None),
    ("share_ok", "share of time 3D ok", "frac", None),
    ("share_high", "share of time crosstalk too high", "frac", None),
    ("share_flat", "share of time 2D (tracker lost the camera)", "frac", FLAT_SPREAD_OK),
    ("share_swapped", "share of time eyes swapped", "frac", None),
    ("dist_mm", "camera distance (median)", "mm", None),
    ("height_mm", "camera height (median)", "mm", None),
]


def summarise(runs, limit=15.0):
    """runs: [(name, sweep_report dict)] -> the series summary."""
    rows = [{"name": n, **metrics(r, limit)} for n, r in runs]
    stats = {}
    for key, _, _, allowed in MEASURES:
        vals = [r[key] for r in rows if r[key] is not None]
        if not vals:
            stats[key] = None
            continue
        spread = float(max(vals) - min(vals))
        stats[key] = {"mean": float(np.mean(vals)), "sd": float(np.std(vals, ddof=1)) if len(vals) > 1 else 0.0,
                      "min": float(min(vals)), "max": float(max(vals)), "spread": spread, "n": len(vals),
                      "allowed": allowed, "ok": None if allowed is None else spread <= allowed}
    problems, notes = [], []
    usable = [r for r in rows if r["windows_read"]]
    if len(usable) < 2:
        problems.append(f"only {len(usable)} run(s) with readings: need at least 2 to say anything")
    for key, label, unit, allowed in MEASURES:
        s = stats.get(key)
        if s and s["ok"] is False:
            u = "pp" if unit == "%" else ""
            v = f"{s['spread']:.1f} {u}" if unit == "%" else f"{s['spread'] * 100:.0f} % of the time"
            lim = f"{allowed:.0f} {u}" if unit == "%" else f"{allowed * 100:.0f} %"
            problems.append(f"{label} moves {v} between runs (allowed {lim})")
    verdicts = {r["passed"] for r in usable if r["passed"] is not None}
    if len(verdicts) > 1:
        problems.append(f"the runs disagree on pass/fail ({sum(1 for r in usable if r['passed'])} of "
                        f"{len(usable)} passed)")
    d = stats.get("dist_mm")
    if d and d["spread"] > DIST_SPREAD_WARN_MM:
        notes.append(f"the camera distance differs by {d['spread']:.0f} mm between runs: part of any spread may be "
                     "the distance, not the weave")
    if any(not r["calibrated"] for r in rows):
        notes.append("not every run used a camera calibration: distances and heights are approximate")
    verdict = ("REPEATABLE" if not problems else "NOT REPEATABLE") if len(usable) >= 2 else "NOT ENOUGH RUNS"
    # Repeatability says the runs agree, not that the weave is good: runs that all fail the same
    # way are repeatable and still a fail. None when a run could not be measured and none failed.
    # Every run counts: one with nothing readable (or that never finished) is unknown, so it
    # cannot quietly drop out and leave the others to pass (Copilot on #2987).
    unread = [r["name"] for r in rows if not r["windows_read"]]
    if unread:
        notes.append(f"{len(unread)} of {len(rows)} run(s) could not be measured (nothing readable): "
                     + ", ".join(unread))
    pv = [r["passed"] if r["windows_read"] else None for r in rows]
    weave_passed = (False if any(p is False for p in pv) else None if (not pv or any(p is None for p in pv))
                    else True)
    if weave_passed is False:
        problems_or_notes = notes if verdict == "REPEATABLE" else problems
        problems_or_notes.append(f"the weave failed in {sum(1 for p in pv if p is False)} of {len(pv)} runs")
    return {"created": time.strftime("%Y-%m-%d %H:%M:%S"), "runs": rows, "stats": stats, "limit": limit,
            "verdict": verdict, "weave_passed": weave_passed, "problems": problems, "notes": notes,
            "rules": {"median_spread_pp": SPREAD_OK_PP, "high_spread_pp": HIGH_SPREAD_OK_PP,
                      "flat_share_spread": FLAT_SPREAD_OK}}


def _worse_bright(rep):
    b = rep.get("brightness") or {}
    v = [(b.get(l) or {}).get("rms_pct") for l in "LR"]
    v = [x for x in v if x is not None]
    return float(max(v)) if v else None


def _v(v, unit):
    if v is None:
        return "--"
    if unit == "%2":
        return f"{v:.2f} %"
    if unit == "frac":
        return f"{v * 100:.0f} %"
    if unit == "%":
        return f"{v:.1f} %"
    return f"{v:.0f}"


CSS = ("body{font:15px/1.5 system-ui,sans-serif;margin:0;background:#fafafa;color:#222}main{max-width:1100px;"
       "margin:0 auto;padding:24px}table{border-collapse:collapse;width:100%;background:#fff}th,td{padding:6px 10px;"
       "border-bottom:1px solid #e4e4e4;text-align:left}td.num,th.num{text-align:right;font-variant-numeric:tabular-nums}"
       ".ok{color:#1a7f37}.bad{color:#c62828;font-weight:600}.note{color:#666;font-size:13px}"
       ".big{font-size:22px;font-weight:600}.card{background:#fff;border:1px solid #e4e4e4;border-radius:8px;"
       "padding:14px 18px;margin:14px 0}@media(prefers-color-scheme:dark){body{background:#161616;color:#ddd}"
       "table,.card{background:#1f1f1f}th,td{border-color:#333}.card{border-color:#333}}")


def write(out, summ):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "series.json"), "w") as f:
        json.dump(summ, f, indent=2)
    e = html.escape
    runs = summ["runs"]
    head = "".join(f'<th class="num">{e(r["name"])}</th>' for r in runs)
    body = []
    for key, label, unit, allowed in MEASURES:
        s = summ["stats"].get(key)
        cells = "".join(f'<td class="num">{_v(r[key], unit)}</td>' for r in runs)
        if s is None:
            spread = "--"
        else:
            sp = (f"{s['spread']:.1f} pp" if unit == "%" else f"{s['spread']:.2f} pp" if unit == "%2" else
                  f"{s['spread'] * 100:.0f} %" if unit == "frac" else f"{s['spread']:.0f}")
            cls = "" if s["ok"] is None else (' class="ok"' if s["ok"] else ' class="bad"')
            spread = f"<span{cls}>{sp}</span>"
        body.append(f"<tr><td>{e(label)}</td>{cells}<td class=\"num\">{spread}</td></tr>")
    passed = "".join(f'<td class="num">{"pass" if r["passed"] else "FAIL" if r["passed"] is False else "--"}</td>'
                     for r in runs)
    body.append(f"<tr><td>passed</td>{passed}<td></td></tr>")
    v_cls = "ok" if summ["verdict"] == "REPEATABLE" and summ.get("weave_passed") else "bad"
    probs = "".join(f"<li>{e(p)}</li>" for p in summ["problems"])
    notes = "".join(f"<li>{e(p)}</li>" for p in summ["notes"])
    links = "".join(f'<li><a href="{e(r["name"])}/report/report.html">{e(r["name"])}</a></li>' for r in runs)
    page = (f'<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" '
            f'content="width=device-width,initial-scale=1"><title>Weave QA repeatability</title><style>{CSS}</style>'
            f'</head><body><main><h1>Weave QA: repeatability, {len(runs)} runs</h1>'
            f'<div class="card"><div class="big {v_cls}">{e(summ["verdict"])}</div>'
            + (f"<ul>{probs}</ul>" if probs else "<p>Every measure stays within its allowed spread, and every run "
                                                 "gets the same pass/fail.</p>")
            + (f'<p class="note">Notes:</p><ul class="note">{notes}</ul>' if notes else "")
            + f'</div><table><tr><th>measure</th>{head}<th class="num">spread</th></tr>{"".join(body)}</table>'
            f'<p class="note">Allowed spread between runs: median {SPREAD_OK_PP:g} pp, high reading '
            f'{HIGH_SPREAD_OK_PP:g} pp, share of 2D {FLAT_SPREAD_OK * 100:.0f} % of the time. The high reading is the '
            f'90th percentile of the worse lens over the half-second windows (the single worst window is one moment). '
            f'2D and eyes-swapped windows are counted as such, not as crosstalk. Limit {summ["limit"]:g} %.</p>'
            f'<h2>Runs</h2><ul>{links}</ul><p class="note">Built {e(summ["created"])} by tools/weave_qa/series.py.</p>'
            f'</main></body></html>')
    p = os.path.join(out, "series.html")
    with open(p, "w", encoding="utf-8") as f:
        f.write(page)
    return p


def load_runs(dirs, since=None, keep_missing=False):
    """[(run name, sweep report)]. since: see sweep_report_of. keep_missing: a folder with no report
    (a run that failed or never started) stays in as a run that could not be measured, instead of
    dropping out of the series."""
    out = []
    for d in dirs:
        rep = sweep_report_of(d, since)
        if rep is None and keep_missing:
            rep = {"incomplete": "no sweep report: the run did not finish", "windows": []}
        if rep is not None:
            out.append((os.path.basename(os.path.normpath(d)), rep))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("runs", nargs="+", help="run folders (each with sweep/ or live/sweep_report.json); globs work")
    ap.add_argument("--out", help="where series.json/html go (default: the runs' common parent)")
    ap.add_argument("--max-crosstalk", type=float, default=15.0)
    a = ap.parse_args()
    dirs = [d for g in a.runs for d in (sorted(glob.glob(g)) or [g]) if os.path.isdir(d)]
    runs = load_runs(dirs)
    if not runs:
        print("no sweep reports found")
        return 2
    summ = summarise(runs, a.max_crosstalk)
    out = a.out or os.path.commonpath([os.path.abspath(d) for d in dirs])
    if len(dirs) == 1:
        out = a.out or os.path.dirname(os.path.abspath(dirs[0]))
    print(summ["verdict"] + (", but the weave failed" if summ["weave_passed"] is False else
                             ", but not every run could be measured" if summ["weave_passed"] is None else ""))
    for p in summ["problems"] + summ["notes"]:
        print(" -", p)
    print("wrote", write(out, summ))
    if summ["verdict"] == "NOT ENOUGH RUNS" or summ["weave_passed"] is None:
        return 2                                    # could not measure
    return 0 if summ["verdict"] == "REPEATABLE" and summ["weave_passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
