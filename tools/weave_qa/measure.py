#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA measurements beyond "how much crosstalk": what a sweep's frames say about the
tracker and the weave. All of it is worked out from the per-frame records the report already
has (report.analyse_run: per frame the state, each lens's crosstalk and pattern, the camera
position); no picture work here.

  lag(res)          how far the weave trails a moving camera. The camera position over the
                    last tau seconds is compared with the extra crosstalk now; the tau that
                    explains the crosstalk best is the lag (ms), and lag x speed is the eye
                    error it causes (mm). Needs stops and starts: a smooth sweep cannot tell
                    lags apart (every tau ranks the frames the same), so the guide's lag test
                    asks for quick moves and holds. Says "not measurable" rather than guess.
  tolerance(res)    the sweet spot: how many mm of eye error the weave takes before crosstalk
                    reaches the limit, and how far off-centre the weave sits when the camera
                    is still. UNSIGNED: a two-view weave leaks the same whichever way the eye
                    drifts (both neighbours of a view are the other view), so the side cannot
                    be told from crosstalk. Finding it needs the tracked position nudged on
                    purpose.
  volume(res)       where 3D works in space: per distance band and per height band, the
                    camera x range that stayed 3D, and where 2D or swapped eyes began.
  switches(res)     2D <-> 3D: each stretch of 2D, how long it lasted, how many frames the
                    change itself took, and how long the camera had been still (and back in a
                    place that had been 3D) before 3D came back.
  uniformity(res)   crosstalk across the screen: per grey step (left to right on the screen)
                    and per height (pattern A measures the leak in row 2, B in row 0), each
                    lens, overall and by where the camera was.

Each returns a JSON-able dict with a "text" line for the report. measure_all(res) runs all.
"""
import math

import numpy as np

LIMIT = 15.0
STILL_MM_S = 30.0          # slower than this = the camera is still
MOVING_MM_S = 120.0        # a stop is a fall from above this to STILL within STOP_FRAMES
STOP_FRAMES = 5
TAU_MS = list(range(0, 401, 10))
MIN_LAG_FRAMES = 120       # 3D frames with a reading needed to try a lag fit
THREED = ("ok", "high")


# ------------------------------------------------------------------ helpers
def _spearman(a, b):
    a, b = np.asarray(a, float), np.asarray(b, float)
    if len(a) < 5 or np.ptp(a) == 0 or np.ptp(b) == 0:
        return 0.0
    ra = np.argsort(np.argsort(a)).astype(float)
    rb = np.argsort(np.argsort(b)).astype(float)
    return float(np.corrcoef(ra, rb)[0, 1])


def _pearson(a, b):
    a, b = np.asarray(a, float), np.asarray(b, float)
    if len(a) < 5 or np.ptp(a) == 0 or np.ptp(b) == 0:
        return 0.0
    return float(np.corrcoef(a, b)[0, 1])


def _smooth_x(fr, k=2):
    """Camera x per frame (mm), a (2k+1)-frame median, NaN where unknown."""
    n = len(fr)
    raw = np.array([f["pos"][0] if f.get("pos") else np.nan for f in fr], float)
    out = np.full(n, np.nan)
    for i in range(n):
        if np.isnan(raw[i]):
            continue
        near = raw[max(0, i - k): i + k + 1]
        near = near[~np.isnan(near)]
        if len(near) >= 3:
            out[i] = float(np.median(near))
    return out


def _x_at(xs, t, fps):
    """x at time t (s) by linear interpolation between known frames, or NaN."""
    p = t * fps
    i0 = int(math.floor(p))
    if i0 < 0 or i0 + 1 >= len(xs):
        return float("nan")
    a, b = xs[i0], xs[i0 + 1]
    if np.isnan(a) or np.isnan(b):
        return float(a if p == i0 else "nan")
    return float(a + (b - a) * (p - i0))


def excess(fr, still=STILL_MM_S):
    """Per frame: crosstalk above what the same lens reads on the same pattern when the camera
    is still (the A and B rows sit at different heights and catch light differently, so a single
    frame carries a per-pattern offset; the half-second windows cancel it by averaging A and B,
    a per-frame measure has to take it out). Mean over the lenses that read; None if none."""
    base = {}
    for lens in "LR":
        for p in "AB":
            v = [f[lens] for f in fr if f["state"] in THREED and f.get(lens) is not None
                 and f["pat"].get(lens) == p and f.get("speed") is not None and f["speed"] < still]
            if len(v) < 10:
                v = [f[lens] for f in fr if f["state"] in THREED and f.get(lens) is not None and f["pat"].get(lens) == p]
            base[(lens, p)] = float(np.median(v)) if v else None
    out = []
    for f in fr:
        if f["state"] not in THREED:
            out.append(None)
            continue
        e = [f[l] - base[(l, f["pat"].get(l))] for l in "LR"
             if f.get(l) is not None and base.get((l, f["pat"].get(l))) is not None]
        out.append(float(np.mean(e)) if e else None)
    return out, base


# ------------------------------------------------------------------ 1. lag
def stops(fr, fps):
    """Frame indices where the camera stopped: speed above MOVING then STILL within STOP_FRAMES."""
    sp = [f.get("speed") for f in fr]
    out, last = [], -10 ** 9
    for i in range(len(sp)):
        if sp[i] is None or sp[i] >= STILL_MM_S:
            continue
        back = [sp[j] for j in range(max(0, i - STOP_FRAMES), i) if sp[j] is not None]
        if back and max(back) > MOVING_MM_S and i - last > fps * 0.5:
            out.append(i)
            last = i
    return out


def lag(res, boot=200, seed=0):
    fr, fps = res["fr"], res["fps"]
    ex, _ = excess(fr)
    xs = _smooth_x(fr)
    idx = [i for i in range(len(fr)) if ex[i] is not None and not np.isnan(xs[i])]
    out = {"frames": len(idx), "stops": len(stops(fr, fps)), "lag_ms": None, "curve": []}
    if len(idx) < MIN_LAG_FRAMES:
        out["text"] = (f"Not measurable: {len(idx)} frames in 3D with a reading and a camera position "
                       f"(needs {MIN_LAG_FRAMES}).")
        return out
    taus = TAU_MS[1:]
    # eye error^2 per (tau, frame); NaN where the camera position that long ago is unknown
    D = np.full((len(taus), len(idx)), np.nan)
    for a_, tau in enumerate(taus):
        for b_, i in enumerate(idx):
            xp = _x_at(xs, i / fps - tau / 1000.0, fps)
            if not np.isnan(xp):
                D[a_, b_] = (xs[i] - xp) ** 2
    E = np.array([ex[i] for i in idx])

    def corr_curve(sel):
        r = []
        for a_ in range(len(taus)):
            d = D[a_, sel]
            ok = ~np.isnan(d)
            # near the sweet spot's centre the leak grows with the square of the eye error
            r.append(_pearson(d[ok], E[sel][ok]) if ok.sum() >= MIN_LAG_FRAMES // 2 else 0.0)
        return np.array(r)

    all_sel = np.arange(len(idx))
    curve = corr_curve(all_sel)
    out["curve"] = [[t, round(float(r), 3)] for t, r in zip(taus, curve)]
    k = int(np.argmax(curve))
    rho, tau = float(curve[k]), taus[k]
    # Identifiable only if the curve has a peak: a smooth sweep gives a flat curve (all tau rank
    # the frames alike) and the "best" tau is noise.
    spread = rho - float(np.median(curve))
    out.update({"rho": round(rho, 3), "peak_over_median": round(spread, 3), "speed_p90_mm_s": None})
    sp = [f["speed"] for f in fr if f.get("speed") is not None]
    if sp:
        out["speed_p90_mm_s"] = round(float(np.percentile(sp, 90)), 0)
    if rho < 0.15 or spread < 0.05 or tau in (taus[0], taus[-1]):
        why = ("the extra crosstalk does not follow the camera's recent movement" if rho < 0.15 else
               "every lag explains it about as well (the camera moved smoothly; it needs quick moves and holds)"
               if spread < 0.05 else f"the best fit is at the edge of the range searched ({tau} ms)")
        out["text"] = f"Not measurable in this run: {why}. Best guess {tau} ms (correlation {rho:.2f})."
        out["lag_ms_guess"] = tau
        return out
    # uncertainty: resample the run in 2 s blocks and see where the best lag lands
    rng = np.random.default_rng(seed)
    blk = np.array([int(idx[j] / fps // 2.0) for j in range(len(idx))])
    ids = np.unique(blk)
    members = {b_: np.where(blk == b_)[0] for b_ in ids}
    best = []
    for _ in range(boot):
        pick = rng.choice(ids, len(ids), replace=True)
        sel = np.concatenate([members[b_] for b_ in pick])
        best.append(taus[int(np.argmax(corr_curve(sel)))])
    lo, hi = (int(v) for v in np.percentile(best, [10, 90]))
    out["lag_range_ms"] = [lo, hi]
    out["confidence"] = "good" if rho >= 0.4 and hi - lo <= 60 else "rough"
    out["lag_ms"] = tau
    v90 = out["speed_p90_mm_s"] or 0
    out["error_mm_at_p90_speed"] = round(v90 * tau / 1000.0, 1)
    rough = out["confidence"] == "rough"
    out["text"] = ((f"Roughly {tau} ms, a weak fit (correlation {rho:.2f}; resampling the run puts it anywhere from "
                    f"{lo} to {hi} ms). A hand sweep has few clean stops; the lag test pass (--guide-pass lag) "
                    "measures it properly. " if rough else
                    f"The weave trails the camera by about {tau} ms ({lo}-{hi} ms when the run is resampled; "
                    f"correlation {rho:.2f}, {len(idx)} frames, {out['stops']} stops). ") +
                   f"At this run's typical fast speed ({v90:.0f} mm/s) that puts the eye about "
                   f"{out['error_mm_at_p90_speed']:.0f} mm off its view.")
    return out


def stop_response(res, before_s=0.3, after_s=0.8):
    """Extra crosstalk around the moment the camera stops, averaged over every stop: with lag it
    stays up for about the lag after the stop, then drops. -> {"t_ms": [...], "excess": [...],
    "settle_ms": ms after the stop when it first falls to half its value at the stop}."""
    fr, fps = res["fr"], res["fps"]
    ex, _ = excess(fr)
    st = stops(fr, fps)
    k0, k1 = int(before_s * fps), int(after_s * fps)
    rows = {}
    for s in st:
        for k in range(-k0, k1 + 1):
            j = s + k
            if 0 <= j < len(ex) and ex[j] is not None:
                rows.setdefault(k, []).append(ex[j])
    ts = sorted(rows)
    med = [float(np.median(rows[k])) for k in ts]
    out = {"stops": len(st), "t_ms": [round(1000 * k / fps) for k in ts], "excess": [round(v, 2) for v in med],
           "n": [len(rows[k]) for k in ts], "settle_ms": None}
    if len(st) >= 3 and 0 in rows:
        at = float(np.median(rows[0]))
        if at > 1.0:
            for k, v in zip(ts, med):
                if k > 0 and v <= at / 2:
                    out["settle_ms"] = round(1000 * k / fps)
                    break
    return out


# ------------------------------------------------------------------ 2. sweet spot (unsigned)
def tolerance(res, lag_ms=None, limit=LIMIT):
    """With a measured lag, each moving frame's eye error is |x(t) - x(t - lag)|: crosstalk against
    that error is the weave's leak profile around the sweet spot. Without a lag, only the
    still-camera part is reported."""
    fr, fps = res["fr"], res["fps"]
    out = {"signed": False}
    still = [max(f["L"], f["R"]) for f in fr if f["state"] in THREED and f.get("L") is not None
             and f.get("R") is not None and f.get("speed") is not None and f["speed"] < STILL_MM_S]
    # the windows average A and B; per frame the same lens differs by pattern, so use windows here
    wins = [w for w in res.get("windows", []) if w.get("state") in THREED and w.get("speed") is not None]
    still_w = [max(w["L"], w["R"]) for w in wins if w["speed"] < STILL_MM_S]
    out["still_windows"] = len(still_w)
    out["still_median_pct"] = round(float(np.median(still_w)), 1) if still_w else None
    out["still_frames"] = len(still)
    if lag_ms is None:
        out["text"] = ("Leak profile around the sweet spot not measured: it needs a well-measured lag (lag test pass). " +
                       (f"With the camera still the worse lens reads a median {out['still_median_pct']} %." if still_w else ""))
        return out
    xs = _smooth_x(fr)
    ex, _ = excess(fr)
    pts = []
    for i, f in enumerate(fr):
        if ex[i] is None or np.isnan(xs[i]):
            continue
        xp = _x_at(xs, i / fps - lag_ms / 1000.0, fps)
        if not np.isnan(xp):
            pts.append((abs(xs[i] - xp), ex[i]))
    if len(pts) < 30:
        out["text"] = "Leak profile not measurable: too few frames with an eye error."
        return out
    pts.sort()
    d = np.array([p[0] for p in pts])
    e = np.array([p[1] for p in pts])
    edges = [0, 2, 4, 6, 8, 10, 13, 16, 20, 25, 30, 40]
    prof = []
    for a, b in zip(edges, edges[1:]):
        m = (d >= a) & (d < b)
        if m.sum() >= 5:
            prof.append([a, b, int(m.sum()), round(float(np.median(e[m])), 1)])
    out["profile"] = prof                      # [from mm, to mm, frames, median extra crosstalk %]
    base = out["still_median_pct"] or 0.0
    room = limit - base
    out["max_error_seen_mm"] = round(float(d.max()), 1)
    hit = next((p for p in prof if base + p[3] >= limit), None)
    if hit:
        out["tolerance_mm"] = hit[0]
        out["text"] = (f"About {hit[0]}-{hit[1]} mm of eye error takes the worse lens past {limit:g} % "
                       f"(still: {base:.1f} %, so {room:.1f} points of room). Unsigned: which side the weave "
                       "sits on needs the tracked position nudged on purpose.")
    else:
        out["tolerance_mm"] = None
        out["text"] = (f"Within the eye errors this run caused (up to {out['max_error_seen_mm']:.0f} mm) crosstalk "
                       f"stayed under {limit:g} %; still camera {base:.1f} %. A faster lag test would find the edge.")
    return out


# ------------------------------------------------------------------ 3. working volume
def volume(res, z_step=50.0, y_step=25.0):
    fr = res["fr"]
    pts = [(f["pos"], f["state"]) for f in fr if f.get("pos") and f["state"] in ("ok", "high", "flat", "swapped")]
    out = {"frames": len(pts), "by_distance": [], "by_height": []}
    if not pts:
        out["text"] = "No camera positions with a reading."
        return out

    def bands(axis, step, key):
        vals = [p[0][axis] for p in pts]
        lo = math.floor(min(vals) / step) * step
        hi = math.ceil(max(vals) / step) * step
        rows = []
        b = lo
        while b < hi:
            sel = [(p, s) for p, s in pts if b <= p[axis] < b + step]
            if len(sel) >= 5:
                x3 = [p[0] for p, s in sel if s in THREED]
                xok = [p[0] for p, s in sel if s == "ok"]
                x2 = [p[0] for p, s in sel if s == "flat"]
                rows.append({key: [b, b + step], "frames": len(sel),
                             "x_3d": [round(min(x3)), round(max(x3))] if x3 else None,
                             "x_ok": [round(min(xok)), round(max(xok))] if xok else None,
                             "share_3d": round(len(x3) / len(sel), 2),
                             "frames_2d": len(x2), "frames_swapped": sum(1 for _, s in sel if s == "swapped")})
            b += step
        return rows

    out["by_distance"] = bands(2, z_step, "dist_mm")
    out["by_height"] = bands(1, y_step, "y_mm")
    ys = [p[1] for p, s in pts if s in THREED]
    y2 = [p[1] for p, s in pts if s == "flat"]
    zs = [p[2] for p, s in pts if s in THREED]
    out["y_3d"] = [round(min(ys)), round(max(ys))] if ys else None
    out["z_3d"] = [round(min(zs)), round(max(zs))] if zs else None
    out["y_2d"] = [round(min(y2)), round(max(y2))] if y2 else None
    parts = []
    if zs:
        parts.append(f"3D seen from {out['z_3d'][0]} to {out['z_3d'][1]} mm away")
    if ys:
        parts.append(f"heights {out['y_3d'][0]:+d} to {out['y_3d'][1]:+d} mm from screen centre")
    if y2:
        parts.append(f"2D at heights {out['y_2d'][0]:+d} to {out['y_2d'][1]:+d} mm")
    covered = {"x": np.ptp([p[0] for p, _ in pts]), "y": np.ptp([p[1] for p, _ in pts]),
               "z": np.ptp([p[2] for p, _ in pts])}
    out["covered_mm"] = {k: round(float(v)) for k, v in covered.items()}
    thin = [k for k, v in covered.items() if k != "x" and v < 80]
    txt = "; ".join(parts) + "."
    if thin:
        txt += (" This run barely changed " + " or ".join({"y": "height", "z": "distance"}[k] for k in thin) +
                f" ({', '.join(str(out['covered_mm'][k]) + ' mm' for k in thin)}), so the volume is only a slice; "
                "a height or distance pass fills it in.")
    out["text"] = txt
    return out


# ------------------------------------------------------------------ 4. 2D <-> 3D switches
def switches(res):
    fr, fps = res["fr"], res["fps"]
    kind = []
    for f in fr:
        s = f["state"]
        kind.append("3d" if s in THREED else "2d" if s == "flat" else "swapped" if s == "swapped" else None)
    # bridge unreadable frames shorter than 0.2 s inside a stretch of the same kind
    known = [(i, k) for i, k in enumerate(kind) if k is not None]
    eps = []
    cur = None
    for i, k in known:
        if cur and cur["kind"] == k and i - cur["last"] <= max(2, int(0.2 * fps)):
            cur["last"] = i
            cur["n"] += 1
        else:
            if cur:
                eps.append(cur)
            cur = {"kind": k, "first": i, "last": i, "n": 1}
    if cur:
        eps.append(cur)
    eps = [e for e in eps if e["n"] >= 2 or e["kind"] == "3d"]
    out = {"episodes_2d": [], "text": ""}
    xs = _smooth_x(fr)
    for j, e in enumerate(eps):
        if e["kind"] != "2d":
            continue
        prev = next((eps[m] for m in range(j - 1, -1, -1) if eps[m]["kind"] == "3d"), None)
        nxt = next((eps[m] for m in range(j + 1, len(eps)) if eps[m]["kind"] == "3d"), None)
        d = {"from_s": round(e["first"] / fps, 2), "to_s": round(e["last"] / fps, 2),
             "lasted_s": round((e["last"] - e["first"] + 1) / fps, 2),
             "change_in_frames": (e["first"] - prev["last"] - 1) if prev else None,
             "change_out_frames": (nxt["first"] - e["last"] - 1) if nxt else None,
             "back_to_3d": nxt is not None,
             "pos_at_start": fr[e["first"]].get("pos"), "pos_at_end": fr[e["last"]].get("pos")}
        if nxt:
            # how long the camera had been still before 3D came back
            k = nxt["first"] - 1
            while k > e["first"] and fr[k].get("speed") is not None and fr[k]["speed"] < STILL_MM_S:
                k -= 1
            d["still_before_3d_s"] = round((nxt["first"] - 1 - k) / fps, 2)
            # and since it was last somewhere that had been 3D (within 15 mm in x)
            seen3d = [xs[i] for i in range(0, e["first"]) if kind[i] == "3d" and not np.isnan(xs[i])]
            k = nxt["first"] - 1
            if seen3d:
                while k > e["first"] and not np.isnan(xs[k]) and min(abs(xs[k] - v) for v in seen3d) < 15:
                    k -= 1
                d["in_3d_place_before_3d_s"] = round((nxt["first"] - 1 - k) / fps, 2)
        out["episodes_2d"].append(d)
    ep = out["episodes_2d"]
    out["count"] = len(ep)
    if not ep:
        out["text"] = "No switch to 2D in this run."
        return out
    back = [e for e in ep if e["back_to_3d"]]
    lasts = [e["lasted_s"] for e in ep]
    txt = f"{len(ep)} stretch{'es' if len(ep) != 1 else ''} of 2D, lasting {min(lasts):.1f}-{max(lasts):.1f} s"
    gap = int(0.3 * fps)          # longer than this without a reading: the change was not seen
    ch = [c for c in [e["change_in_frames"] for e in ep] + [e["change_out_frames"] for e in back]
          if c is not None and c <= gap]
    unseen = sum(1 for c in [e["change_in_frames"] for e in ep] + [e["change_out_frames"] for e in back]
                 if c is not None and c > gap)
    if ch:
        txt += (f"; where both sides were read, the change happened between two frames {1000 * (min(ch) + 1) / fps:.0f}"
                f"-{1000 * (max(ch) + 1) / fps:.0f} ms apart (no in-between state seen)")
    if unseen:
        txt += f"; {unseen} change{'s' if unseen != 1 else ''} fell in a gap with no reading"
    st = [e["still_before_3d_s"] for e in back if e.get("still_before_3d_s") is not None]
    if st:
        moving = sum(1 for v in st if v < 0.1)
        held = [v for v in st if v >= 0.1]
        if held:
            txt += f"; 3D came back after the camera had been still {min(held):.1f}-{max(held):.1f} s"
        if moving:
            txt += f"; {moving} came back while the camera was still moving"
    if len(back) < len(ep):
        txt += f"; {len(ep) - len(back)} did not come back before the end"
    out["text"] = txt + "."
    return out


# ------------------------------------------------------------------ 5. uniformity
# Which row a lens reads the leak in: its WRONG row (pattern.py: A lights row 0 for the left eye
# and row 2 for the right; B the other way round).
LEAK_ROW = {("L", "A"): "lower", ("L", "B"): "upper", ("R", "A"): "upper", ("R", "B"): "lower"}


def _grey_steps():
    """[(name, screen x -0.5..0.5, grey level)] in the current pattern's order, left to right."""
    import pattern as gp
    out = []
    for a, b, n, col in gp.segments():
        if n.startswith("grey"):
            out.append((n, ((a + b) / 2 - gp.W / 2) / gp.W, col[0]))
    return out


def _fit(xs, levels, vals):
    """Least squares  v = a + b*x + c*(x^2 - mean) + d*log(level)  -> (b, c, d) or None."""
    if len(vals) < 6:
        return None
    x = np.asarray(xs, float)
    A = np.column_stack([np.ones_like(x), x, x ** 2 - np.mean(x ** 2), np.log(np.asarray(levels, float))])
    if np.linalg.matrix_rank(A) < 4:
        return None
    coef, *_ = np.linalg.lstsq(A, np.asarray(vals, float), rcond=None)
    return [float(c) for c in coef[1:]]


def uniformity(res, check=(0.75, 1.33)):
    """Median crosstalk per (lens, leak row, grey step) over the 3D frames, and per lens and row a fit
    of crosstalk against screen position and brightness. The leak row is the lens's wrong row: upper
    (row 0) or lower middle (row 2) of the pattern, so the two heights are compared with the same
    steps. Left/right needs the "dim-mix" pattern: with "dim" the steps brighten left to right and
    position cannot be told from brightness."""
    import pattern as gp
    fr, per_frame = res["fr"], res["per_frame"]
    steps = _grey_steps()
    names = [n for n, _, _ in steps]
    xs = {n: x for n, x, _ in steps}
    lvl = {n: v for n, _, v in steps}
    mixed = abs(_pearson([x for _, x, _ in steps], [math.log(v) for _, _, v in steps])) < 0.5
    cells, by_cam = {}, {}
    for f, recs in zip(fr, per_frame):
        if f["state"] not in THREED:
            continue
        cx = f["pos"][0] if f.get("pos") else None
        side = None if cx is None else ("left" if cx < -40 else "right" if cx > 40 else "centre")
        for r in recs:
            row = LEAK_ROW.get((r["lens"], r["pattern"]))
            for n in names:
                v = r.get("seg", {}).get(n)
                if not v or v.get("xt") is None or v.get("check") is None or not check[0] <= v["check"] <= check[1]:
                    continue
                cells.setdefault((r["lens"], row, n), []).append(v["xt"])
                if side:
                    by_cam.setdefault((side, r["lens"], row, n), []).append(v["xt"])
    out = {"pattern_order": "mixed" if mixed else "brightening left to right",
           "steps": [{"name": n, "screen_x": round(x, 3), "level": v} for n, x, v in steps], "cells": [], "fits": [],
           "by_camera": []}
    for (lens, row, n), v in sorted(cells.items()):
        if len(v) >= 5:
            out["cells"].append({"lens": lens, "row": row, "step": n, "screen_x": round(xs[n], 3), "n": len(v),
                                 "median": round(float(np.median(v)), 1)})
    for (side, lens, row, n), v in sorted(by_cam.items()):
        if len(v) >= 5:
            out["by_camera"].append({"camera": side, "lens": lens, "row": row, "step": n, "n": len(v),
                                     "median": round(float(np.median(v)), 1)})
    if not out["cells"]:
        out["text"] = "No grey step read cleanly in 3D."
        return out
    lines = []
    for lens in "LR":
        up = {c["step"]: c["median"] for c in out["cells"] if c["lens"] == lens and c["row"] == "upper"}
        lo = {c["step"]: c["median"] for c in out["cells"] if c["lens"] == lens and c["row"] == "lower"}
        both = [n for n in names if n in up and n in lo]
        part = []
        if len(both) >= 3:
            du = float(np.median([up[n] for n in both])); dl = float(np.median([lo[n] for n in both]))
            part.append(f"upper row {du:.1f} %, lower row {dl:.1f} %")
            out.setdefault("rows", {})[lens] = {"upper": round(du, 1), "lower": round(dl, 1), "steps": len(both)}
        for row, d in (("upper", up), ("lower", lo)):
            ns = [n for n in names if n in d]
            fit = _fit([xs[n] for n in ns], [lvl[n] for n in ns], [d[n] for n in ns]) if mixed else None
            if fit:
                b, c, dd = fit
                out["fits"].append({"lens": lens, "row": row, "left_to_right_pct": round(b, 1),
                                    "edges_vs_centre_pct": round(c * 0.25, 1), "per_log_level": round(dd, 1)})
                if abs(b) >= 2 or abs(c * 0.25) >= 2:
                    part.append(f"{row} row {b:+.1f} points from screen left to right, "
                                f"{c * 0.25:+.1f} at the edges vs the centre")
        if part:
            lines.append(f"{lens} lens: " + "; ".join(part))
    txt = "; ".join(lines) + "." if lines else "Too few grey steps read."
    if not mixed:
        txt += (" Left/right is not measured: on this pattern the grey steps brighten left to right, so position "
                "and brightness cannot be told apart (run with --levels dim-mix).")
    elif not out["fits"] or all(abs(f["left_to_right_pct"]) < 2 and abs(f["edges_vs_centre_pct"]) < 2 for f in out["fits"]):
        txt += " No change across the screen of 2 points or more."
    out["text"] = txt
    return out


def measure_all(res, limit=LIMIT):
    lg = lag(res)
    good = lg.get("lag_ms") if lg.get("confidence") == "good" else None
    out = {"lag": lg, "stop_response": stop_response(res),
           "tolerance": tolerance(res, good, limit),
           "volume": volume(res), "switches": switches(res), "uniformity": uniformity(res)}
    return out


# ------------------------------------------------------------------ synthetic runs (tests)
def synthetic_run(lag_ms=80.0, fps=30.0, seconds=40.0, leak_per_mm2=0.06, base=3.0, noise=0.8,
                  ab_offset=(0.0, 6.0), moves="steps", seed=1, flat_s=(), y_of_t=None, z_of_t=None):
    """A report.analyse_run-shaped result for a camera whose weave trails it by lag_ms: crosstalk =
    base + leak_per_mm2 * error^2 (+ a per-pattern offset, + noise). moves: "steps" (quick moves
    and holds, as the lag test asks) or "smooth" (a slow sine sweep). flat_s: [(t0, t1)] of 2D."""
    rng = np.random.default_rng(seed)
    n = int(seconds * fps)
    t = np.arange(n) / fps
    if moves == "steps":
        x = np.zeros(n)
        cur, k = 0.0, 0
        while k < n:
            hold = int(rng.uniform(0.6, 1.2) * fps)
            x[k:k + hold] = cur
            k += hold
            tgt = float(np.clip(cur + rng.choice([-1, 1]) * rng.uniform(60, 110), -150, 150))
            mv = int(rng.uniform(0.15, 0.3) * fps)
            seg = cur + (tgt - cur) * (0.5 - 0.5 * np.cos(np.linspace(0, np.pi, mv)))
            x[k:k + mv] = seg[: max(0, min(mv, n - k))]
            k += mv
            cur = tgt
    else:
        x = 120 * np.sin(2 * np.pi * t / 6.0)
    lagged = np.interp(t - lag_ms / 1000.0, t, x, left=x[0])
    err = x - lagged
    y = np.array([y_of_t(tt) for tt in t]) if y_of_t else np.full(n, 20.0)
    z = np.array([z_of_t(tt) for tt in t]) if z_of_t else np.full(n, 450.0)
    fr, per_frame = [], []
    for i in range(n):
        pat = "AB"[int(t[i] / 0.25) % 2]
        flat = any(a <= t[i] < b for a, b in flat_s)
        xt = base + leak_per_mm2 * err[i] ** 2
        vals = {}
        for lens in "LR":
            off = ab_offset[0] if pat == "A" else ab_offset[1]
            vals[lens] = xt + off + rng.normal(0, noise)
        if flat:
            vals = {"L": 2.0 + rng.normal(0, 0.5), "R": 600 + rng.normal(0, 20)}
        state = "flat" if flat else ("high" if max(vals.values()) > LIMIT else "ok")
        fr.append({"i": i, "t": float(t[i]), "state": state, "L": float(vals["L"]), "R": float(vals["R"]),
                   "pat": {"L": pat, "R": pat}, "pos": [float(x[i]), float(y[i]), float(z[i])], "speed": None})
        per_frame.append([{"lens": l, "pattern": pat, "xt": vals[l], "seg": {}} for l in "LR"])
    # speed as report.speeds would give it (exact here)
    v = np.gradient(x) * fps
    vy, vz = np.gradient(y) * fps, np.gradient(z) * fps
    for i in range(n):
        fr[i]["speed"] = float(math.sqrt(v[i] ** 2 + vy[i] ** 2 + vz[i] ** 2))
    wins = []
    for t0 in np.arange(0, seconds - 0.5 + 1e-9, 0.25):
        sel = [f for f in fr if t0 <= f["t"] < t0 + 0.5]
        if not sel:
            continue
        L = float(np.mean([np.median([f["L"] for f in sel if f["pat"]["L"] == p]) for p in "AB"]))
        R = float(np.mean([np.median([f["R"] for f in sel if f["pat"]["R"] == p]) for p in "AB"]))
        st = "flat" if all(f["state"] == "flat" for f in sel) else ("high" if max(L, R) > LIMIT else "ok")
        wins.append({"t0": float(t0), "t1": float(t0 + 0.5), "L": L, "R": R, "state": st,
                     "speed": float(np.median([f["speed"] for f in sel]))})
    return {"fr": fr, "per_frame": per_frame, "fps": fps, "windows": wins}
