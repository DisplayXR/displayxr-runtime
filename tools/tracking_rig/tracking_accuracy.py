#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Score a display's eye tracking against a rig that knows where the eyes are.

Two time-stamped streams of eye positions (display space, metres):

  truth     what the rig KNOWS (rig_feed.py --log, or a positioner log);
  reported  what the tracker under test SAYS (any source that can write it:
            `displayxr-cli tracking calibrate --watch --json` for a viewer-
            tracking provider, or an app's logged view positions for a display
            that tracks itself).

Accepted line shapes (NDJSON, one sample per line; anything else is skipped):

  {"t_ns": ..., "tracking": true, "left": [x,y,z], "right": [x,y,z]}
  {"type": "sample", "capture_ns": ..., "tracking": true,
   "display": {"left_eye": [...], "right_eye": [...]}}        (the CLI's shape)

What it reports, in millimetres unless said:

  lag_ms          how far the tracker trails the rig (best time shift)
  error           per-eye error after removing that lag: bias (mean x,y,z),
                  RMS, median, p95, max of the 3D distance, and RMS per axis.
                  This is how wrong the tracker is about WHERE you are.
  served_error    the same without removing the lag: what the weave is
                  actually aimed with while the viewer moves.
  coverage        share of rig-tracking time the tracker also tracked;
  false_tracking  share of rig-not-tracking time the tracker claimed to track;
  by_x            error per 5 cm band of the rig's head X (screen zones).

Pure Python (no numpy), so it runs anywhere the tests run. --chart needs
matplotlib.
"""

import argparse
import bisect
import json
import math
import sys

NS_PER_MS = 1000000


class Sample:
    __slots__ = ("t", "tracking", "left", "right")

    def __init__(self, t, tracking, left, right):
        self.t = int(t)
        self.tracking = bool(tracking)
        self.left = [float(v) for v in left]
        self.right = [float(v) for v in right]


def parse_line(obj):
    """One NDJSON object -> Sample, or None when it is not a sample."""
    if not isinstance(obj, dict):
        return None
    if obj.get("type") == "sample" and "display" in obj:
        d = obj["display"] or {}
        if "capture_ns" in obj and "left_eye" in d and "right_eye" in d:
            return Sample(obj["capture_ns"], obj.get("tracking", True), d["left_eye"], d["right_eye"])
        return None
    if "t_ns" in obj and "left" in obj and "right" in obj:
        return Sample(obj["t_ns"], obj.get("tracking", True), obj["left"], obj["right"])
    return None


def load(path_or_lines):
    lines = path_or_lines
    if isinstance(path_or_lines, str):
        with open(path_or_lines, encoding="utf-8") as f:
            lines = f.read().splitlines()
    out = []
    for ln in lines:
        ln = ln.strip()
        if not ln:
            continue
        try:
            s = parse_line(json.loads(ln))
        except ValueError:
            continue
        if s is not None:
            out.append(s)
    out.sort(key=lambda s: s.t)
    return out


class Truth:
    """The rig stream, interpolated linearly between samples no further apart than max_gap."""

    def __init__(self, samples, max_gap_ns=100 * NS_PER_MS):
        self.s = samples
        self.t = [x.t for x in samples]
        self.max_gap = max_gap_ns

    def at(self, t):
        """(tracking, left, right) at t, or None outside the stream / across a gap."""
        i = bisect.bisect_right(self.t, t)
        if i == 0 or i > len(self.s):
            return None
        a = self.s[i - 1]
        if i == len(self.s):
            return (a.tracking, a.left, a.right) if t == a.t else None
        b = self.s[i]
        if b.t - a.t > self.max_gap:
            return None
        w = (t - a.t) / float(b.t - a.t) if b.t != a.t else 0.0
        lerp = lambda p, q: [p[k] + (q[k] - p[k]) * w for k in range(3)]
        return (a.tracking and b.tracking, lerp(a.left, b.left), lerp(a.right, b.right))


def _sub(a, b):
    return [a[k] - b[k] for k in range(3)]


def _norm(v):
    return math.sqrt(sum(c * c for c in v))


def _pairs(truth, reported, lag_ns):
    """(reported sample, truth at t - lag) for every reported sample with truth both sides tracking."""
    out = []
    for r in reported:
        g = truth.at(r.t - lag_ns)
        if g is None:
            continue
        out.append((r, g))
    return out


def _mse(truth, reported, lag_ns):
    n, acc = 0, 0.0
    for r, g in _pairs(truth, reported, lag_ns):
        if not (r.tracking and g[0]):
            continue
        for eye_r, eye_g in ((r.left, g[1]), (r.right, g[2])):
            d = _sub(eye_r, eye_g)
            acc += d[0] * d[0] + d[1] * d[1] + d[2] * d[2]
            n += 1
    return (acc / n, n) if n else (float("inf"), 0)


def estimate_lag(truth, reported, max_ms=300.0, step_ms=2.0):
    """The shift (ns) that best aligns the streams; positive = the tracker trails the rig.
    Coarse grid, then a 0.25 ms refine around the best. None without enough overlap."""
    best, best_lag = float("inf"), None
    steps = int(max_ms / step_ms)
    for k in range(-steps, steps + 1):
        lag = int(k * step_ms * NS_PER_MS)
        m, n = _mse(truth, reported, lag)
        if n >= 10 and m < best:
            best, best_lag = m, lag
    if best_lag is None:
        return None
    centre = best_lag
    for k in range(-int(step_ms * 4), int(step_ms * 4) + 1):
        lag = centre + int(k * 0.25 * NS_PER_MS)
        m, n = _mse(truth, reported, lag)
        if n >= 10 and m < best:
            best, best_lag = m, lag
    return best_lag


def _pct(sorted_vals, p):
    if not sorted_vals:
        return None
    k = (len(sorted_vals) - 1) * p
    lo, hi = int(math.floor(k)), int(math.ceil(k))
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (k - lo)


def _stats(vecs):
    """mm stats over a list of error vectors (metres)."""
    if not vecs:
        return None
    mm = [[c * 1000.0 for c in v] for v in vecs]
    d = sorted(_norm(v) for v in mm)
    n = len(mm)
    bias = [sum(v[k] for v in mm) / n for k in range(3)]
    rms_axis = [math.sqrt(sum(v[k] * v[k] for v in mm) / n) for k in range(3)]
    return {
        "n": n,
        "bias_mm": [round(b, 3) for b in bias],
        "rms_mm": round(math.sqrt(sum(x * x for x in d) / n), 3),
        "rms_axis_mm": [round(r, 3) for r in rms_axis],
        "median_mm": round(_pct(d, 0.5), 3),
        "p95_mm": round(_pct(d, 0.95), 3),
        "max_mm": round(d[-1], 3),
    }


def _errors(truth, reported, lag_ns):
    out = []  # (eye, head_x_m, err_vec)
    for r, g in _pairs(truth, reported, lag_ns):
        if not (r.tracking and g[0]):
            continue
        hx = 0.5 * (g[1][0] + g[2][0])
        out.append(("left", hx, _sub(r.left, g[1])))
        out.append(("right", hx, _sub(r.right, g[2])))
    return out


def score(truth_samples, reported_samples, lag_ns=None, max_lag_ms=300.0, band_m=0.05,
          max_p95_mm=None, max_lag_limit_ms=None, min_coverage=None):
    truth = Truth(truth_samples)
    lag_est = estimate_lag(truth, reported_samples, max_lag_ms) if lag_ns is None else lag_ns
    lag = lag_est if lag_est is not None else 0

    errs = _errors(truth, reported_samples, lag)
    served = _errors(truth, reported_samples, 0)

    # Coverage: judged at the reported samples' times, against the rig's state at the same instant.
    both = rig_on = rep_off_rig_on = rig_off = rep_on_rig_off = 0
    for r, g in _pairs(truth, reported_samples, lag):
        if g[0]:
            rig_on += 1
            if r.tracking:
                both += 1
        else:
            rig_off += 1
            if r.tracking:
                rep_on_rig_off += 1

    by_x = {}
    for _, hx, e in errs:
        key = round(math.floor(hx / band_m) * band_m, 4)
        by_x.setdefault(key, []).append(e)

    res = {
        "truth_samples": len(truth_samples),
        "reported_samples": len(reported_samples),
        "matched_samples": len(errs) // 2,
        "lag_ms": None if lag_est is None else round(lag / NS_PER_MS, 2),
        "lag_estimated": lag_ns is None,
        "error": {"left": _stats([e for eye, _, e in errs if eye == "left"]),
                  "right": _stats([e for eye, _, e in errs if eye == "right"]),
                  "both": _stats([e for _, _, e in errs])},
        "served_error": {"both": _stats([e for _, _, e in served])},
        "coverage": round(both / rig_on, 4) if rig_on else None,
        "false_tracking": round(rep_on_rig_off / rig_off, 4) if rig_off else None,
        "by_x": [{"x_from_m": k, "x_to_m": round(k + band_m, 4), **_stats(v)} for k, v in sorted(by_x.items())],
    }

    fails = []
    b = res["error"]["both"]
    if b is None:
        fails.append("no overlapping tracked samples")
    if max_p95_mm is not None and b is not None and b["p95_mm"] > max_p95_mm:
        fails.append("p95 error %.1f mm > %.1f mm" % (b["p95_mm"], max_p95_mm))
    if max_lag_limit_ms is not None and res["lag_ms"] is not None and abs(res["lag_ms"]) > max_lag_limit_ms:
        fails.append("lag %.1f ms > %.1f ms" % (res["lag_ms"], max_lag_limit_ms))
    if min_coverage is not None and res["coverage"] is not None and res["coverage"] < min_coverage:
        fails.append("coverage %.1f %% < %.1f %%" % (100 * res["coverage"], 100 * min_coverage))
    res["verdict"] = "FAIL" if fails else "PASS"
    res["fail_reasons"] = fails
    return res


def summary_text(res, title="tracking accuracy"):
    L = ["%s: %s%s" % (title, res["verdict"], (" (" + "; ".join(res["fail_reasons"]) + ")") if res["fail_reasons"] else "")]
    L.append("  samples: %d rig, %d tracker, %d matched" % (res["truth_samples"], res["reported_samples"], res["matched_samples"]))
    if res["lag_ms"] is not None:
        L.append("  lag: %.1f ms (%s)" % (res["lag_ms"], "estimated" if res["lag_estimated"] else "given"))
    b = res["error"]["both"]
    if b:
        L.append("  error (lag removed): median %.2f  p95 %.2f  max %.2f mm; bias x %+.2f y %+.2f z %+.2f mm"
                 % (b["median_mm"], b["p95_mm"], b["max_mm"], *b["bias_mm"]))
        L.append("    rms per axis: x %.2f  y %.2f  z %.2f mm" % tuple(b["rms_axis_mm"]))
    s = res["served_error"]["both"]
    if s:
        L.append("  served error (as aimed, lag included): median %.2f  p95 %.2f mm" % (s["median_mm"], s["p95_mm"]))
    if res["coverage"] is not None:
        L.append("  coverage: %.1f %% of rig-tracking time" % (100 * res["coverage"]))
    if res["false_tracking"] is not None:
        L.append("  false tracking: %.1f %% of rig-lost time" % (100 * res["false_tracking"]))
    if res["by_x"]:
        L.append("  by head X:  " + "  ".join("[%+.2f,%+.2f) p95 %.1f" % (z["x_from_m"], z["x_to_m"], z["p95_mm"]) for z in res["by_x"]))
    return "\n".join(L)


def chart(truth_samples, reported_samples, res, path, title="Tracking accuracy"):
    """Two panels: head X over time (rig vs tracker), and the per-sample error."""
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    if not truth_samples:
        return
    t0 = truth_samples[0].t
    lag = int((res["lag_ms"] or 0) * NS_PER_MS)
    truth = Truth(truth_samples)

    fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(10, 6), sharex=True, gridspec_kw={"height_ratios": [3, 2]})
    fig.patch.set_facecolor("#111418")
    for ax in (ax1, ax2):
        ax.set_facecolor("#111418")
        ax.tick_params(colors="#c9d1d9")
        for sp in ax.spines.values():
            sp.set_color("#30363d")
        ax.grid(True, color="#21262d", linewidth=0.8)
    hx = lambda s: 500.0 * (s.left[0] + s.right[0])  # head X in mm

    def gapped(ts, vs, gap_s=0.1):
        """Break the line where there is no data, so a gap does not read as a straight move."""
        ox, oy = [], []
        for i, (t, v) in enumerate(zip(ts, vs)):
            if i and t - ts[i - 1] > gap_s:
                ox.append(float("nan"))
                oy.append(float("nan"))
            ox.append(t)
            oy.append(v)
        return ox, oy
    ax1.plot(*gapped([(s.t - t0) / 1e9 for s in truth_samples], [hx(s) for s in truth_samples]), color="#58a6ff", lw=2,
             label="rig (truth)")
    rt = [s for s in reported_samples if s.tracking]
    ax1.plot([(s.t - t0) / 1e9 for s in rt], [hx(s) for s in rt], ".", color="#f0883e", ms=3, label="tracker (reported)")
    lost = [s for s in reported_samples if not s.tracking]
    if lost:
        ax1.plot([(s.t - t0) / 1e9 for s in lost], [hx(s) for s in lost], "x", color="#8b949e", ms=3, label="tracker lost")
    ax1.set_ylabel("head X (mm)", color="#c9d1d9")
    ax1.legend(facecolor="#161b22", edgecolor="#30363d", labelcolor="#c9d1d9", loc="upper right")
    ax1.set_title(title, color="#e6edf3")

    xs, ys = [], []
    for r in rt:
        g = truth.at(r.t - lag)
        if g is None or not g[0]:
            continue
        e = 0.5 * (_norm(_sub(r.left, g[1])) + _norm(_sub(r.right, g[2]))) * 1000.0
        xs.append((r.t - t0) / 1e9)
        ys.append(e)
    ax2.plot(*gapped(xs, ys), color="#f0883e", lw=1)
    b = res["error"]["both"]
    if b:
        ax2.axhline(b["p95_mm"], color="#d29922", ls="--", lw=1, label="p95 %.1f mm" % b["p95_mm"])
        ax2.legend(facecolor="#161b22", edgecolor="#30363d", labelcolor="#c9d1d9", loc="upper right")
    ax2.set_ylabel("error, lag removed (mm)", color="#c9d1d9")
    ax2.set_xlabel("time (s)", color="#c9d1d9")
    fig.tight_layout()
    fig.savefig(path, dpi=110, facecolor=fig.get_facecolor())
    plt.close(fig)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("truth", help="rig NDJSON (rig_feed.py --log)")
    ap.add_argument("reported", help="tracker NDJSON (e.g. displayxr-cli tracking calibrate --watch --json)")
    ap.add_argument("--lag-ms", type=float, help="use this lag instead of estimating it")
    ap.add_argument("--max-lag-search-ms", type=float, default=300.0)
    ap.add_argument("--max-p95-mm", type=float, help="FAIL above this p95 error (lag removed)")
    ap.add_argument("--max-lag-ms", type=float, help="FAIL when the tracker trails by more")
    ap.add_argument("--min-coverage", type=float, help="FAIL below this share of rig-tracking time (0..1)")
    ap.add_argument("--json", help="write the full result here")
    ap.add_argument("--chart", help="write a PNG chart here (needs matplotlib)")
    a = ap.parse_args(argv)

    truth, rep = load(a.truth), load(a.reported)
    res = score(truth, rep, None if a.lag_ms is None else int(a.lag_ms * NS_PER_MS), a.max_lag_search_ms,
                max_p95_mm=a.max_p95_mm, max_lag_limit_ms=a.max_lag_ms, min_coverage=a.min_coverage)
    print(summary_text(res))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=2)
    if a.chart:
        chart(truth, rep, res, a.chart)
    return 0 if res["verdict"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
