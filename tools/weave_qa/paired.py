#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, old against new: is a new crosstalk correction really better, at the same place?

One run, with the correction toggled old / new during it (David's hot key, ask 2 of 12-08).
Comparing two whole runs mixes the correction's effect with where the camera happened to be;
here every NEW window is paired with the OLD window recorded nearest to it in position, and
the per-pair differences (new - old, percentage points, per lens) are summarised:

  - the mean difference with a 95 % bootstrap interval (pairs resampled, fixed seed);
  - the windows within --settle-s after each switch are left out (the weave and the camera's
    auto exposure need a moment);
  - a noise floor: differences smaller than this are "no change", however tight the interval.
    It is the larger of --floor-pp and what OLD-against-OLD pairs from different old periods
    show (the same correction compared with itself: pure run-to-run noise);
  - the verdict per lens: better (the whole interval below -floor), worse (above +floor),
    no change (inside +-floor) or not sure (the interval crosses the floor);
  - the same per grey step and colour, so a correction that helps one level and hurts
    another shows.

Where the old / new timeline comes from, first found wins:
  --states "0:old,5:new,10:old"   seconds from the start of the analysed recording
  RUN/state_log.json              {"switches": [[t_s, "old"|"new"], ...]} (what the hot key writes)
  a --sim run's truth             the simulated correction's per-frame state

    python paired.py RUN_DIR [--states ...] [--settle-s 0.5] [--match-mm 25] [--floor-pp 1.0]

Writes RUN/paired.json and RUN/paired.html. Pure Python (no numpy, no OpenCV).
"""
import argparse
import glob
import html
import json
import math
import os
import random
import sys

FLAT_LO, FLAT_HI = 30.0, 200.0


def parse_states(text):
    """'0:old,5:new' -> [(0.0, 'old'), (5.0, 'new')] sorted."""
    out = []
    for part in [p for p in (text or "").split(",") if p.strip()]:
        t, s = part.split(":")
        s = s.strip().lower()
        if s not in ("old", "new"):
            raise ValueError(f"state {s!r}: old or new")
        out.append((float(t), s))
    return sorted(out)


def switches_from_frames(states, fps, first_frame=0):
    """Per-frame states (from a sim truth) -> switches in the analysed recording's seconds."""
    out, prev = [], None
    for i, s in enumerate(states):
        if s != prev:
            out.append(((i - first_frame) / fps, s))
            prev = s
    return out


def state_at(switches, t0, t1, settle_s):
    """The state over a whole window [t0, t1), or None when it spans a switch or sits in a settle."""
    cur, since = None, None
    for t, s in switches:
        if t <= t0:
            cur, since = s, t
        elif t < t1:
            return None                       # the window spans a switch
    if cur is None or t0 < since + settle_s:
        return None
    return cur


def readable(w):
    L, R = w.get("L"), w.get("R")
    if L is None or R is None or not w.get("camera_mm"):
        return False
    if min(L, R) > FLAT_HI or (min(L, R) < FLAT_LO and max(L, R) > FLAT_HI):
        return False                          # swapped / 2D: not a crosstalk reading
    return True


def _dist(a, b, z_weight=0.5):
    """Camera distance between two windows: x and y in full, z (toward the screen) at half weight
    (the weave's leak changes far more with sideways position than with distance)."""
    return math.sqrt((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (z_weight * (a[2] - b[2])) ** 2)


def pair(new_ws, old_ws, match_mm):
    """Greedy nearest-position pairing, each old window used at most once. -> [(new, old, dist)]"""
    cand = sorted(((_dist(n["camera_mm"], o["camera_mm"]), i, j) for i, n in enumerate(new_ws)
                   for j, o in enumerate(old_ws)), key=lambda c: c[0])
    used_n, used_o, out = set(), set(), []
    for d, i, j in cand:
        if d > match_mm:
            break
        if i in used_n or j in used_o:
            continue
        used_n.add(i)
        used_o.add(j)
        out.append((new_ws[i], old_ws[j], d))
    return out


def bootstrap_ci(diffs, n=2000, seed=11, level=0.95):
    """Mean and its bootstrap interval. -> (mean, lo, hi) or None when fewer than 3 values."""
    if len(diffs) < 3:
        return None
    rnd = random.Random(seed)
    k = len(diffs)
    means = sorted(sum(diffs[rnd.randrange(k)] for _ in range(k)) / k for _ in range(n))
    a = (1.0 - level) / 2.0
    return (sum(diffs) / k, means[int(a * (n - 1))], means[int((1.0 - a) * (n - 1))])


def verdict(ci, floor):
    if ci is None:
        return "too few pairs"
    _, lo, hi = ci
    if hi < -floor:
        return "better"
    if lo > floor:
        return "worse"
    if -floor <= lo and hi <= floor:
        return "no change"
    return "not sure"


def old_old_noise(old_ws, switches, match_mm):
    """Pairs of OLD windows from DIFFERENT old periods at the same place: the half-width of their
    mean difference's interval is what noise alone moves the number by. -> {lens: pp} or None."""
    def period_of(w):
        k = None
        for i, (t, s) in enumerate(switches):
            if t <= w["t0"]:
                k = i
        return k
    groups = {}
    for w in old_ws:
        groups.setdefault(period_of(w), []).append(w)
    keys = sorted(k for k in groups if k is not None)
    if len(keys) < 2:
        return None
    a = [w for k in keys[0::2] for w in groups[k]]
    b = [w for k in keys[1::2] for w in groups[k]]
    prs = pair(a, b, match_mm)
    out = {}
    for lens in "LR":
        ci = bootstrap_ci([x[lens] - y[lens] for x, y, _ in prs])
        out[lens] = None if ci is None else round(max(abs(ci[1]), abs(ci[2])), 2)
    return out


def analyse(rep, switches, settle_s=0.5, match_mm=25.0, floor_pp=1.0):
    ws = [w for w in rep.get("windows") or [] if readable(w)]
    tagged = {"old": [], "new": []}
    skipped = 0
    for w in ws:
        s = state_at(switches, w["t0"], w["t1"], settle_s)
        if s is None:
            skipped += 1
            continue
        tagged[s].append(w)
    prs = pair(tagged["new"], tagged["old"], match_mm)
    noise = old_old_noise(tagged["old"], switches, match_mm)
    res = {"switches": [[t, s] for t, s in switches], "settle_s": settle_s, "match_mm": match_mm,
           "windows": {"old": len(tagged["old"]), "new": len(tagged["new"]), "near_a_switch": skipped},
           "pairs": len(prs), "noise_pp": noise, "lens": {}, "by_segment": {}}
    for lens in "LR":
        d = [n[lens] - o[lens] for n, o, _ in prs]
        floor = max(floor_pp, (noise or {}).get(lens) or 0.0)
        ci = bootstrap_ci(d)
        res["lens"][lens] = {
            "old_median": _median([o[lens] for _, o, _ in prs]), "new_median": _median([n[lens] for n, _, _ in prs]),
            "mean_diff_pp": None if ci is None else round(ci[0], 2),
            "ci95_pp": None if ci is None else [round(ci[1], 2), round(ci[2], 2)],
            "floor_pp": round(floor, 2), "verdict": verdict(ci, floor)}
        segs = {}
        for n, o, _ in prs:
            sn, so = n.get("seg_" + lens) or {}, o.get("seg_" + lens) or {}
            for k in sn:
                if k in so:
                    segs.setdefault(k, []).append(sn[k] - so[k])
        res["by_segment"][lens] = []
        for k, dd in segs.items():
            ci = bootstrap_ci(dd)
            res["by_segment"][lens].append({"segment": k, "pairs": len(dd),
                                            "mean_diff_pp": None if ci is None else round(ci[0], 2),
                                            "ci95_pp": None if ci is None else [round(ci[1], 2), round(ci[2], 2)],
                                            "verdict": verdict(ci, floor)})
    res["pair_points"] = [{"x_mm": n["camera_mm"][0], "L": round(n["L"] - o["L"], 2), "R": round(n["R"] - o["R"], 2),
                           "dist_mm": round(dd, 1)} for n, o, dd in prs]
    vs = [res["lens"][l]["verdict"] for l in "LR"]
    res["verdict"] = ("worse" if "worse" in vs else "better" if all(v == "better" for v in vs)
                      else "no change" if all(v == "no change" for v in vs) else "not sure")
    return res


def _median(v):
    v = sorted(v)
    if not v:
        return None
    m = len(v) // 2
    return round(v[m] if len(v) % 2 else (v[m - 1] + v[m]) / 2.0, 2)


def find_switches(run, rep, states_arg=None):
    """(switches, source) by the order in the docstring, or (None, why)."""
    if states_arg:
        return parse_states(states_arg), "--states"
    p = os.path.join(run, "state_log.json")
    if os.path.isfile(p):
        with open(p) as f:
            return sorted((float(t), s) for t, s in json.load(f)["switches"]), "state_log.json"
    rj = os.path.join(run, "report.json")
    video = None
    if os.path.isfile(rj):
        with open(rj) as f:
            video = (json.load(f).get("sim") or {}).get("video")
    if not video:
        vids = sorted(glob.glob(os.path.join(run, "sim", "*.mp4")))
        video = vids[0] if vids else None
    if video and os.path.isfile(video + ".truth.json"):
        with open(video + ".truth.json") as f:
            tr = json.load(f)
        st = (tr.get("frames") or {}).get("state")
        if st:
            fps = float(tr["scenario"].get("fps", 30.0))
            first = int((rep.get("start_gate") or {}).get("first_frame") or 0)
            return switches_from_frames(st, fps, first), "the simulation's truth"
    return None, "no old / new timeline: pass --states, or a state_log.json in the run"


def write_html(res, path, title):
    e = html.escape
    cls = {"better": "ok", "worse": "bad"}
    def lens_row(l, v):
        md = "--" if v["mean_diff_pp"] is None else f"{v['mean_diff_pp']:+.2f}"
        ci = "--" if v["ci95_pp"] is None else "%+.2f .. %+.2f" % tuple(v["ci95_pp"])
        return (f"<tr><td>{l}</td><td class=num>{v['old_median']}</td><td class=num>{v['new_median']}</td>"
                f"<td class=num>{md}</td><td class=num>{ci}</td><td class=num>&plusmn;{v['floor_pp']:.2f}</td>"
                f"<td class='{cls.get(v['verdict'], '')}'>{e(v['verdict'])}</td></tr>")
    rows = "".join(lens_row(l, v) for l, v in res["lens"].items())
    seg_rows = ""
    for lens in "LR":
        for s in res["by_segment"].get(lens) or []:
            ci = "--" if s["ci95_pp"] is None else "%+.2f .. %+.2f" % tuple(s["ci95_pp"])
            md = "--" if s["mean_diff_pp"] is None else f"{s['mean_diff_pp']:+.2f}"
            seg_rows += (f"<tr><td>{lens}</td><td>{e(s['segment'])}</td><td class=num>{s['pairs']}</td>"
                         f"<td class=num>{md}</td><td class=num>{ci}</td>"
                         f"<td class='{cls.get(s['verdict'], '')}'>{e(s['verdict'])}</td></tr>")
    # a small SVG: each pair's difference against where the camera was
    pts = res["pair_points"]
    svg = ""
    if pts:
        xs = [p["x_mm"] for p in pts]
        ds = [p[l] for p in pts for l in "LR"]
        x0, x1 = min(xs) - 10, max(xs) + 10
        y0, y1 = min(ds + [-1.0]) - 1, max(ds + [1.0]) + 1
        W, H, P = 760, 260, 40
        X = lambda v: P + (v - x0) / (x1 - x0) * (W - 2 * P)  # noqa: E731
        Y = lambda v: H - P - (v - y0) / (y1 - y0) * (H - 2 * P)  # noqa: E731
        dots = "".join(f'<circle cx="{X(p["x_mm"]):.1f}" cy="{Y(p[l]):.1f}" r="3" fill="{c}" opacity=".8"/>'
                       for p in pts for l, c in (("L", "#257de0"), ("R", "#f47230")))
        fl = max(res["lens"][l]["floor_pp"] for l in "LR")
        band = (f'<rect x="{P}" y="{Y(fl):.1f}" width="{W - 2 * P}" height="{Y(-fl) - Y(fl):.1f}" fill="#888" '
                f'opacity=".15"/>')
        svg = (f'<svg viewBox="0 0 {W} {H}" width="{W}" height="{H}" role="img" aria-label="per-pair difference">'
               f'{band}<line x1="{P}" x2="{W - P}" y1="{Y(0):.1f}" y2="{Y(0):.1f}" stroke="#888"/>{dots}'
               f'<text x="{P}" y="16" font-size="12" fill="currentColor">new - old (pp) per pair, by camera x '
               f'(blue left lens, orange right; grey band = noise floor)</text>'
               f'<text x="4" y="{Y(0) + 4:.1f}" font-size="11" fill="currentColor">0 pp</text>'
               f'<text x="4" y="{Y(y0 + 0.5) + 4:.1f}" font-size="11" fill="currentColor">{y0 + 0.5:+.0f}</text>'
               f'<text x="4" y="{Y(y1 - 0.5) + 4:.1f}" font-size="11" fill="currentColor">{y1 - 0.5:+.0f}</text>'
               f'<text x="{P}" y="{H - 8}" font-size="11" fill="currentColor">x {x0:.0f} mm</text>'
               f'<text x="{W - P - 70}" y="{H - 8}" font-size="11" fill="currentColor">x {x1:.0f} mm</text></svg>')
    w = res["windows"]
    page = (
        "<!doctype html><html lang=en><head><meta charset=utf-8><title>" + e(title) + "</title><style>"
        "body{font:14px/1.5 system-ui,Segoe UI,sans-serif;margin:24px auto;max-width:900px;color:#1b1b1b}"
        "table{border-collapse:collapse;margin:8px 0}td,th{padding:4px 10px;border-bottom:1px solid #e3e3e3;text-align:left}"
        ".num{text-align:right;font-variant-numeric:tabular-nums}.ok{color:#0a8f1f;font-weight:600}.bad{color:#c62828;"
        "font-weight:600}.big{font-size:22px;font-weight:700}.note{color:#666}</style></head><body>"
        f"<h1>{e(title)}</h1><p class=big>{e(res['verdict'].upper())}</p>"
        f"<p>{res['pairs']} pairs of windows at the same place (within {res['match_mm']:.0f} mm); "
        f"{w['old']} old and {w['new']} new windows read, {w['near_a_switch']} left out within "
        f"{res['settle_s']} s of a switch or spanning one. Timeline from {e(res.get('switches_from', ''))}.</p>"
        "<table><tr><th>lens</th><th class=num>old (median %)</th><th class=num>new (median %)</th>"
        "<th class=num>new - old (pp)</th><th class=num>95 % interval</th><th class=num>noise floor</th>"
        f"<th>verdict</th></tr>{rows}</table>{svg}"
        "<h2>Per grey step and colour</h2><table><tr><th>lens</th><th>segment</th><th class=num>pairs</th>"
        f"<th class=num>new - old (pp)</th><th class=num>95 % interval</th><th>verdict</th></tr>{seg_rows}</table>"
        "<p class=note>Negative = the new correction leaks less. The noise floor is the larger of --floor-pp and "
        "what old-against-old pairs from different old periods move by. Built by tools/weave_qa/paired.py.</p>"
        "</body></html>")
    with open(path, "w", encoding="utf-8") as f:
        f.write(page)
    return path


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run", help="the run folder (with sweep_report.json, or live/ under it)")
    ap.add_argument("--states", help="'0:old,5:new,...' seconds from the analysed recording's start")
    ap.add_argument("--settle-s", type=float, default=0.5)
    ap.add_argument("--match-mm", type=float, default=25.0)
    ap.add_argument("--floor-pp", type=float, default=1.0)
    a = ap.parse_args(argv)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import export
    p = export.find_report(a.run)
    if p is None:
        print(f"no sweep_report.json under {a.run}", file=sys.stderr)
        return 2
    with open(p) as f:
        rep = json.load(f)
    sw, src = find_switches(a.run, rep, a.states)
    if sw is None:
        print(src, file=sys.stderr)
        return 2
    res = analyse(rep, sw, a.settle_s, a.match_mm, a.floor_pp)
    res["switches_from"] = src
    with open(os.path.join(a.run, "paired.json"), "w") as f:
        json.dump(res, f, indent=2)
    page = write_html(res, os.path.join(a.run, "paired.html"), f"Old against new correction: {os.path.basename(os.path.normpath(a.run))}")
    for l, v in res["lens"].items():
        ci = "--" if v["ci95_pp"] is None else "%+.2f..%+.2f" % tuple(v["ci95_pp"])
        md = "--" if v["mean_diff_pp"] is None else f"{v['mean_diff_pp']:+.2f}"
        print(f"  lens {l}: old {v['old_median']} % new {v['new_median']} %  new-old {md} pp [{ci}]  "
              f"floor +-{v['floor_pp']}  {v['verdict']}")
    print(f"{res['verdict'].upper()}  ({res['pairs']} pairs; {page})")
    return 1 if res["verdict"] == "worse" else 0


if __name__ == "__main__":
    sys.exit(main())
