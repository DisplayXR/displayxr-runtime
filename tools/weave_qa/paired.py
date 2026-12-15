#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, old against new: is a new crosstalk correction really better, at the same place?

One run, with the correction toggled old / new during it (a hot key in the build under test).
Comparing two whole runs mixes the correction's effect with where the camera happened to be;
here every NEW window is paired with the OLD window recorded nearest to it in position, and
the per-pair differences (new - old, percentage points, per lens) are summarised:

  - the mean difference with a 95 % interval over SWITCH PERIODS, not single pairs: each new
    period's pairs are averaged first, then a t-interval is taken over those period means.
    Neighbouring windows overlap by half and drift together, so pairs are not independent;
    resampling single pairs gave intervals that held 0 in only ~65 % of no-effect runs, a
    block bootstrap ~75-85 % (few periods), this ~95 %. At least 10 pairs from 2 periods,
    else "too few pairs";
  - the windows within --settle-s after each switch are left out (the weave and the camera's
    auto exposure need a moment);
  - a noise floor: differences smaller than this are "no change", however tight the interval.
    It is the larger of --floor-pp and what OLD-against-OLD pairs from different old periods
    show (the same correction compared with itself: pure run-to-run noise);
  - the verdict per lens: better (the whole interval below -floor), worse (above +floor),
    no change (inside +-floor) or not sure (the interval crosses the floor);
  - the same per grey step and colour, each against its own old-against-old floor, so a
    correction that helps one level and hurts another shows.

Where the old / new timeline comes from, first found wins:
  --states "0:old,5:new,10:old"   seconds from the start of the analysed recording
  RUN/state_log.json              {"clock": C, "switches": [[t_s, "old"|"new"], ...]}, where C says
                                  what t_s counts from (the file is refused without it):
                                    "analysed"   seconds from the start of the analysed recording
                                    "recording"  seconds from the recording's first frame (the
                                                 start gate's wait is taken off)
                                    "epoch"      Unix seconds (needs a live run, which records when
                                                 its first frame arrived)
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
import sys

FLAT_LO, FLAT_HI = 30.0, 200.0
MIN_PAIRS = 10     # fewer pairs than this: no interval ("too few pairs")
MIN_BLOCKS = 2     # nor from fewer switch periods than this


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


# two-sided 97.5 % points of Student's t by degrees of freedom (beyond the table: 1.96)
T975 = {1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571, 6: 2.447, 7: 2.365, 8: 2.306, 9: 2.262,
        10: 2.228, 12: 2.179, 15: 2.131, 20: 2.086, 30: 2.042, 60: 2.000}


def _t975(df):
    """t(0.975, df) from the table, taking the largest entry at or below df: between entries that is
    the larger t, so the interval is never narrower than a 95 % one (review on #3001)."""
    return T975[max(k for k in T975 if k <= max(int(df), 1))]


def period_ci(diffs, blocks=None, min_n=MIN_PAIRS, min_blocks=MIN_BLOCKS):
    """Mean and 95 % interval over blocks: blocks[i] names the block of diffs[i] (its switch
    period). Each block's values are averaged, then a t-interval is taken over the block means,
    so values that move together count once. Without blocks every value is its own.
    -> (mean, lo, hi), or None with fewer than min_n values or min_blocks blocks."""
    if len(diffs) < min_n:
        return None
    if blocks is None:
        blocks = list(range(len(diffs)))
    groups = {}
    for d, b in zip(diffs, blocks):
        groups.setdefault(b, []).append(d)
    if len(groups) < min_blocks:
        return None
    m = [sum(v) / len(v) for v in groups.values()]
    k = len(m)
    mu = sum(m) / k
    sd = math.sqrt(sum((x - mu) ** 2 for x in m) / (k - 1))
    h = _t975(k - 1) * sd / math.sqrt(k)
    return (mu, mu - h, mu + h)


def period_of(switches, t):
    """Index of the switch period a time falls in (None before the first switch)."""
    k = None
    for i, (ts, _) in enumerate(switches):
        if ts <= t:
            k = i
    return k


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


def _seg_diffs(prs, lens):
    """{segment: ([diff], [block])} over pairs that both read that segment."""
    out = {}
    for n, o, _, blk in prs:
        sn, so = n.get("seg_" + lens) or {}, o.get("seg_" + lens) or {}
        for k in sn:
            if k in so:
                d, b = out.setdefault(k, ([], []))
                d.append(sn[k] - so[k])
                b.append(blk)
    return out


def old_old_noise(old_ws, switches, match_mm):
    """Pairs of OLD windows from DIFFERENT old periods at the same place: the half-width of their
    mean difference's interval is what noise alone moves the number by.
    -> {lens: pp, "seg": {lens: {segment: pp}}} or None."""
    groups = {}
    for w in old_ws:
        groups.setdefault(period_of(switches, w["t0"]), []).append(w)
    keys = sorted(k for k in groups if k is not None)
    if len(keys) < 2:
        return None
    a = [w for k in keys[0::2] for w in groups[k]]
    b = [w for k in keys[1::2] for w in groups[k]]
    prs = [(x, y, d, period_of(switches, x["t0"])) for x, y, d in pair(a, b, match_mm)]
    half = lambda ci: None if ci is None else round(max(abs(ci[1]), abs(ci[2])), 2)  # noqa: E731
    out = {"seg": {}}
    for lens in "LR":
        out[lens] = half(period_ci([x[lens] - y[lens] for x, y, _, _ in prs], [p[3] for p in prs]))
        out["seg"][lens] = {k: half(period_ci(d, b)) for k, (d, b) in _seg_diffs(prs, lens).items()}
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
    # each pair's block is the switch period of its NEW window: a period's windows move together
    prs = [(n, o, d, period_of(switches, n["t0"])) for n, o, d in pair(tagged["new"], tagged["old"], match_mm)]
    noise = old_old_noise(tagged["old"], switches, match_mm)
    res = {"switches": [[t, s] for t, s in switches], "settle_s": settle_s, "match_mm": match_mm,
           "windows": {"old": len(tagged["old"]), "new": len(tagged["new"]), "near_a_switch": skipped},
           "pairs": len(prs), "periods": len({p[3] for p in prs}), "noise_pp": noise, "lens": {},
           "by_segment": {}}
    blocks = [p[3] for p in prs]
    for lens in "LR":
        d = [n[lens] - o[lens] for n, o, _, _ in prs]
        floor = max(floor_pp, (noise or {}).get(lens) or 0.0)
        ci = period_ci(d, blocks)
        res["lens"][lens] = {
            "old_median": _median([o[lens] for _, o, _, _ in prs]),
            "new_median": _median([n[lens] for n, _, _, _ in prs]),
            "mean_diff_pp": None if ci is None else round(ci[0], 2),
            "ci95_pp": None if ci is None else [round(ci[1], 2), round(ci[2], 2)],
            "floor_pp": round(floor, 2), "verdict": verdict(ci, floor)}
        seg_noise = ((noise or {}).get("seg") or {}).get(lens) or {}
        res["by_segment"][lens] = []
        for k, (dd, bb) in _seg_diffs(prs, lens).items():
            ci = period_ci(dd, bb)
            sfloor = max(floor_pp, seg_noise.get(k) or 0.0)
            res["by_segment"][lens].append({"segment": k, "pairs": len(dd),
                                            "mean_diff_pp": None if ci is None else round(ci[0], 2),
                                            "ci95_pp": None if ci is None else [round(ci[1], 2), round(ci[2], 2)],
                                            "floor_pp": round(sfloor, 2), "verdict": verdict(ci, sfloor)})
    res["pair_points"] = [{"x_mm": n["camera_mm"][0], "L": round(n["L"] - o["L"], 2), "R": round(n["R"] - o["R"], 2),
                           "dist_mm": round(dd, 1)} for n, o, dd, _ in prs]
    vs = [res["lens"][l]["verdict"] for l in "LR"]
    res["verdict"] = ("worse" if "worse" in vs else "better" if all(v == "better" for v in vs)
                      else "no change" if all(v == "no change" for v in vs)
                      else "too few pairs" if "too few pairs" in vs else "not sure")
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
            return state_log_switches(json.load(f), rep)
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


def state_log_switches(log, rep):
    """A state_log.json -> (switches in the analysed recording's seconds, source), or (None, why).
    The file must say which clock its times are on; the start gate's wait is taken off."""
    fps = float(rep.get("fps") or 30.0)
    clk = rep.get("clock") or {}
    first = int((rep.get("start_gate") or {}).get("first_frame") or clk.get("analysed_from_frame") or 0)
    kind = log.get("clock")
    if kind == "analysed":
        off = 0.0
    elif kind == "recording":
        off = first / fps
    elif kind == "epoch":
        if clk.get("first_frame_epoch_s") is None:
            return None, ("state_log.json is on the epoch clock, but the run did not record when its first "
                          "frame arrived (only live runs do): give --states instead")
        off = float(clk["first_frame_epoch_s"]) + first / fps
    else:
        return None, ('state_log.json does not say which clock its times are on: add "clock": '
                      '"analysed", "recording" or "epoch" (see paired.py)')
    sw = sorted((float(t) - off, str(s).lower()) for t, s in log.get("switches") or [])
    bad = sorted({s for _, s in sw} - {"old", "new"})
    if bad:
        return None, f"state_log.json: unknown state(s) {', '.join(bad)} (old or new)"
    return sw, f"state_log.json ({kind} clock)"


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
                         f"<td class=num>&plusmn;{s.get('floor_pp', 0):.2f}</td>"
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
        f"<p>{res['pairs']} pairs of windows at the same place (within {res['match_mm']:.0f} mm), from "
        f"{res.get('periods', 0)} new periods; "
        f"{w['old']} old and {w['new']} new windows read, {w['near_a_switch']} left out within "
        f"{res['settle_s']} s of a switch or spanning one. Timeline from {e(res.get('switches_from', ''))}.</p>"
        "<table><tr><th>lens</th><th class=num>old (median %)</th><th class=num>new (median %)</th>"
        "<th class=num>new - old (pp)</th><th class=num>95 % interval</th><th class=num>noise floor</th>"
        f"<th>verdict</th></tr>{rows}</table>{svg}"
        "<h2>Per grey step and colour</h2><table><tr><th>lens</th><th>segment</th><th class=num>pairs</th>"
        f"<th class=num>new - old (pp)</th><th class=num>95 % interval</th><th class=num>noise floor</th>"
        f"<th>verdict</th></tr>{seg_rows}</table>"
        "<p class=note>Negative = the new correction leaks less. Intervals are taken over switch periods (each "
        "period's pairs averaged first). The noise "
        "floor is the larger of --floor-pp and what old-against-old pairs from different old periods move by (per "
        "grey step and colour for its own row). Built by tools/weave_qa/paired.py.</p>"
        "</body></html>")
    with open(path, "w", encoding="utf-8") as f:
        f.write(page)
    return path


def run_of_report(report_path):
    """The run folder a sweep_report.json belongs to: its folder, or the one above a sweep/ or live/."""
    d = os.path.dirname(os.path.abspath(report_path))
    return os.path.dirname(d) if os.path.basename(d) in ("sweep", "live") else d


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run", help="the run folder (with sweep_report.json, or live/ under it), or the report")
    ap.add_argument("--states", help="'0:old,5:new,...' seconds from the analysed recording's start")
    ap.add_argument("--settle-s", type=float, default=0.5)
    ap.add_argument("--match-mm", type=float, default=25.0)
    ap.add_argument("--floor-pp", type=float, default=1.0)
    a = ap.parse_args(argv)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import export
    try:
        p = export.find_report(a.run)
    except export.Ambiguous as e:
        print(e, file=sys.stderr)
        return 2
    if p is None:
        print(f"no sweep_report.json under {a.run}", file=sys.stderr)
        return 2
    with open(p) as f:
        rep = json.load(f)
    run = a.run if os.path.isdir(a.run) else run_of_report(p)
    sw, src = find_switches(run, rep, a.states)
    if sw is None:
        print(src, file=sys.stderr)
        return 2
    res = analyse(rep, sw, a.settle_s, a.match_mm, a.floor_pp)
    res["switches_from"] = src
    with open(os.path.join(run, "paired.json"), "w") as f:
        json.dump(res, f, indent=2)
    page = write_html(res, os.path.join(run, "paired.html"), f"Old against new correction: {os.path.basename(os.path.normpath(run))}")
    for l, v in res["lens"].items():
        ci = "--" if v["ci95_pp"] is None else "%+.2f..%+.2f" % tuple(v["ci95_pp"])
        md = "--" if v["mean_diff_pp"] is None else f"{v['mean_diff_pp']:+.2f}"
        print(f"  lens {l}: old {v['old_median']} % new {v['new_median']} %  new-old {md} pp [{ci}]  "
              f"floor +-{v['floor_pp']}  {v['verdict']}")
    print(f"{res['verdict'].upper()}  ({res['pairs']} pairs; {page})")
    return 1 if res["verdict"] == "worse" else 0


if __name__ == "__main__":
    sys.exit(main())
