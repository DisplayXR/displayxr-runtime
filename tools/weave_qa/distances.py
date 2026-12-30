#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, distances: the same sweep near, at the design distance and far, side by side.

A crosstalk correction (and the weave's own lens law) depends on how far the viewer is, so a
side-to-side sweep at one distance says nothing about the others. weave_qa.py --distances-cm
records one sweep (or live run) per distance, guiding the camera to each in turn; this puts
them in one table:

  - per distance: median crosstalk per lens, the high reading (90th percentile of the worse
    lens), the share of time 3D ok / too high / 2D / eyes swapped, and pass/fail;
  - where the camera really was (median distance, height, x range), checked against the
    distance asked for: a run more than the tolerance off is reported, because its numbers
    belong to another distance;
  - with --repeat N, N runs per distance: the table shows their mean and each distance gets
    its own repeatability verdict (series.py).

Verdict: PASS when every distance passed and every run was at its distance; FAIL names the
distances that failed. A run off its distance makes the result INCOMPLETE, not a weave failure.

    python distances.py ROOT [--max-crosstalk 15] [--tolerance-cm 5]

ROOT holds d_<cm>cm/ folders, each a run (sweep/ or live/) or run_NN/ runs.
Writes ROOT/distances.json and ROOT/distances.html.
"""
import argparse
import glob
import html
import json
import os
import re
import sys
import time

import numpy as np

import series

DIR_RE = re.compile(r"^d_(\d+(?:\.\d+)?)cm$")


def folder(cm):
    """The run folder name for a distance in cm (d_55cm, d_37.5cm)."""
    return f"d_{cm:g}cm"


def parse_cm(text):
    """'35,55,80' -> [35.0, 55.0, 80.0], sorted near to far, no repeats."""
    try:
        vals = sorted({float(v) for v in str(text).replace(";", ",").split(",") if v.strip()})
    except ValueError:
        raise ValueError(f"--distances-cm: {text!r} is not a list of numbers (e.g. 35,55,80)") from None
    if len(vals) < 2:
        raise ValueError("--distances-cm needs at least two distances (e.g. 35,55,80)")
    if vals[0] <= 0:
        raise ValueError("--distances-cm: distances are in cm from the screen, above 0")
    return vals


def load(root, only=None):
    """[(cm, [(run name, sweep report)])] near to far, from ROOT/d_<cm>cm/. With only (a list of cm),
    just those distances: a requested distance with no folder comes back with no runs."""
    out = []
    seen = set()
    for d in glob.glob(os.path.join(root, "d_*cm")):
        m = DIR_RE.match(os.path.basename(d))
        if not (m and os.path.isdir(d)):
            continue
        if only is not None and not any(abs(float(m.group(1)) - c) < 1e-6 for c in only):
            continue
        seen.add(float(m.group(1)))
        # A reused folder can hold both an earlier --repeat's run_* folders and a later single run
        # (or the other way round): the newer of the two is this distance's result.
        run_dirs = [r for r in sorted(glob.glob(os.path.join(d, "run_*"))) if _report_time(r) is not None]
        own = _report_time(d)
        if own is not None and (not run_dirs or own > max(_report_time(r) for r in run_dirs)):
            runs = series.load_runs([d])
        else:
            runs = series.load_runs(run_dirs)
        out.append((float(m.group(1)), runs))
    for c in only or ():
        if not any(abs(c - s) < 1e-6 for s in seen):
            out.append((float(c), []))
    return sorted(out)


def _report_time(d):
    """When d's sweep report was written, or None without one."""
    ts = [os.path.getmtime(p) for p in (os.path.join(d, s, "sweep_report.json") for s in ("sweep", "live"))
          if os.path.isfile(p)]
    return max(ts) if ts else None


def _mean(rows, key):
    vals = [r[key] for r in rows if r.get(key) is not None]
    return float(np.mean(vals)) if vals else None


def summarise(by_distance, limit=15.0, tol_mm=50.0):
    """by_distance: [(cm, [(run name, sweep report)])] -> the distances summary."""
    rows, problems, notes = [], [], []
    for cm, runs in by_distance:
        target = cm * 10.0
        ms = [{"name": n, **series.metrics(r, limit)} for n, r in runs]
        read = [m for m in ms if m["windows_read"]]
        row = {"cm": cm, "target_mm": target, "runs": len(ms), "runs_read": len(read)}
        for key, _, _, _ in series.MEASURES:
            row[key] = _mean(read, key)
        row["windows_read"] = int(sum(m["windows_read"] for m in ms))
        off = [m for m in read if m["dist_mm"] is not None and abs(m["dist_mm"] - target) > tol_mm]
        off_names = {m["name"] for m in off}
        # A run that read windows but has no camera positions was taken at an unchecked distance:
        # it cannot PASS this distance, even next to runs that have positions. Unlike an
        # off-distance run, nothing says its numbers belong elsewhere, and missing positions often
        # come with a bad weave, so a measured failure in it still FAILs (review on #3084).
        unplaced = [m for m in read if m["dist_mm"] is None]
        unplaced_names = {m["name"] for m in unplaced}
        unplaced_failed = any(m["passed"] is False for m in unplaced)
        # Only a measured run at this distance can pass it: a run that read nothing, could not be
        # measured, was taken at another distance or has no positions keeps the distance from
        # passing; a FAIL needs a measured failure not known to be from another distance
        # (Copilot on #2987).
        judged = [m["passed"] for m in read if m["passed"] is not None
                  and m["name"] not in off_names and m["name"] not in unplaced_names]
        unmeasured = [m["name"] for m in ms if not m["windows_read"] or m["passed"] is None]
        row["passed"] = (False if unplaced_failed or any(p is False for p in judged) else
                         None if (not judged or len(judged) < len(ms)) else True)
        row["x_range_mm"] = ([min(m["x_range_mm"][0] for m in read if m["x_range_mm"]),
                              max(m["x_range_mm"][1] for m in read if m["x_range_mm"])]
                             if any(m["x_range_mm"] for m in read) else None)
        row["off_distance"] = [m["name"] for m in off]
        row["series"] = None
        if len(ms) > 1:
            s = series.summarise(runs, limit)
            row["series"] = {"verdict": s["verdict"], "problems": s["problems"]}
        if not read:
            problems.append(f"{cm:g} cm: no readings")
        elif unmeasured:
            what = f"run(s) {', '.join(unmeasured)}" if len(ms) > 1 else "the run"
            problems.append(f"{cm:g} cm: {what} could not be measured (too little of the sweep was readable)")
        for m in off:
            what = f"run {m['name']}" if len(ms) > 1 else "the run"
            problems.append(f"{cm:g} cm: {what} was at {m['dist_mm'] / 10:.0f} cm (more than "
                            f"{tol_mm / 10:g} cm off): its numbers belong to another distance")
        if read and len(unplaced) == len(read):  # a pass here would be unverified: incomplete
            problems.append(f"{cm:g} cm: no camera positions, so the distance could not be checked")
        elif unplaced:
            names = ", ".join(m["name"] for m in unplaced)
            problems.append(f"{cm:g} cm: run(s) {names} had no camera positions, so their distance "
                            f"could not be checked")
        if row["series"] and row["series"]["verdict"] != "REPEATABLE":
            notes.append(f"{cm:g} cm: {row['series']['verdict'].lower()} over {len(ms)} runs")
        rows.append(row)
    failed = [r for r in rows if r["passed"] is False]
    complete = bool(rows) and not problems
    if failed:
        verdict = "FAIL"
    elif not complete:
        verdict = "INCOMPLETE"
    else:
        verdict = "PASS"
    if failed:
        problems.insert(0, "failed at " + ", ".join(f"{r['cm']:g} cm" for r in failed))
    med = [(r["cm"], max(r["median_L"], r["median_R"])) for r in rows
           if r["median_L"] is not None and r["median_R"] is not None]
    if len(med) >= 2:
        worst = max(med, key=lambda t: t[1])
        best = min(med, key=lambda t: t[1])
        if worst[1] - best[1] > series.SPREAD_OK_PP:
            notes.append(f"crosstalk changes with distance: worse-lens median {best[1]:.1f} % at {best[0]:g} cm, "
                         f"{worst[1]:.1f} % at {worst[0]:g} cm")
    return {"created": time.strftime("%Y-%m-%d %H:%M:%S"), "distances": rows, "limit": limit,
            "tolerance_mm": tol_mm, "verdict": verdict, "problems": problems, "notes": notes,
            "passed": verdict == "PASS"}


def write(out, summ):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "distances.json"), "w") as f:
        json.dump(summ, f, indent=2)
    e = html.escape
    rows = summ["distances"]
    head = "".join(f'<th class="num">{r["cm"]:g} cm</th>' for r in rows)
    body = []
    for key, label, unit, _ in series.MEASURES:
        cells = "".join(f'<td class="num">{series._v(r[key], unit)}</td>' for r in rows)
        body.append(f"<tr><td>{e(label)}</td>{cells}</tr>")
    def xrange_(r):
        x = r["x_range_mm"]
        return "--" if not x else f"{x[0]:+.0f} .. {x[1]:+.0f}"

    xr = "".join(f'<td class="num">{xrange_(r)}</td>' for r in rows)
    body.append(f"<tr><td>camera x range (mm)</td>{xr}</tr>")
    body.append("<tr><td>runs (with readings)</td>"
                + "".join(f'<td class="num">{r["runs_read"]} / {r["runs"]}</td>' for r in rows) + "</tr>")
    if any(r["series"] for r in rows):
        body.append("<tr><td>repeatability</td>" + "".join(
            f'<td class="num">{e(r["series"]["verdict"]) if r["series"] else "--"}</td>' for r in rows) + "</tr>")
    body.append("<tr><td>at the distance asked</td>" + "".join(
        f'<td class="num">{"no" if r["off_distance"] else "--" if r["dist_mm"] is None else "yes"}</td>'
        for r in rows) + "</tr>")
    body.append("<tr><td>passed</td>" + "".join(
        f'<td class="num">{"pass" if r["passed"] else "FAIL" if r["passed"] is False else "--"}</td>'
        for r in rows) + "</tr>")
    v_cls = "ok" if summ["verdict"] == "PASS" else "bad"
    probs = "".join(f"<li>{e(p)}</li>" for p in summ["problems"])
    notes = "".join(f"<li>{e(p)}</li>" for p in summ["notes"])
    links = []
    for r in rows:
        d = folder(r["cm"])
        if r["runs"] > 1:
            links.append(f'<li>{r["cm"]:g} cm: <a href="{d}/series.html">repeatability</a></li>')
        else:
            links.append(f'<li><a href="{d}/report/report.html">{r["cm"]:g} cm</a></li>')
    mean_note = (" With several runs per distance each cell is their mean." if any(r["runs"] > 1 for r in rows)
                 else "")
    page = (f'<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" '
            f'content="width=device-width,initial-scale=1"><title>Weave QA by distance</title>'
            f'<style>{series.CSS}</style></head><body><main><h1>Weave QA: {len(rows)} distances</h1>'
            f'<div class="card"><div class="big {v_cls}">{e(summ["verdict"])}</div>'
            + (f"<ul>{probs}</ul>" if probs else "<p>Every distance passed, and every run was at its distance.</p>")
            + (f'<p class="note">Notes:</p><ul class="note">{notes}</ul>' if notes else "")
            + f'</div><table><tr><th>measure</th>{head}</tr>{"".join(body)}</table>'
            f'<p class="note">The high reading is the 90th percentile of the worse lens over the half-second '
            f'windows. 2D and eyes-swapped windows are counted as such, not as crosstalk. Limit '
            f'{summ["limit"]:g} %; a run is at its distance when the camera\'s median distance is within '
            f'{summ["tolerance_mm"] / 10:g} cm of it.{mean_note}</p>'
            f'<h2>Runs</h2><ul>{"".join(links)}</ul>'
            f'<p class="note">Built {e(summ["created"])} by tools/weave_qa/distances.py.</p></main></body></html>')
    p = os.path.join(out, "distances.html")
    with open(p, "w", encoding="utf-8") as f:
        f.write(page)
    return p


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("root", help="folder with d_<cm>cm/ runs (weave_qa.py --distances-cm writes it)")
    ap.add_argument("--max-crosstalk", type=float, default=15.0)
    ap.add_argument("--tolerance-cm", type=float, default=5.0)
    a = ap.parse_args()
    by = load(a.root)
    if not by:
        print("no d_<cm>cm runs found")
        return 2
    summ = summarise(by, a.max_crosstalk, a.tolerance_cm * 10)
    print(summ["verdict"])
    for p in summ["problems"] + summ["notes"]:
        print(" -", p)
    print("wrote", write(a.root, summ))
    return 0 if summ["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
