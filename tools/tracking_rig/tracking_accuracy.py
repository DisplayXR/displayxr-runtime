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

Either shape may carry "recv_ns": when the host received the sample, on the
rig's clock. measure.py stamps it on every line it records. A tracker's own
time stamp (t_ns / capture_ns) says when it MEASURED; only the arrival time
shows how late the result reached the host.

What it reports, in millimetres unless said:

  lag_ms             end-to-end latency: the shift that best aligns the
                     ARRIVAL times with the rig (lag_basis "arrival"). With
                     no arrival times it falls back to the tracker's own time
                     stamps (lag_basis "capture") and says so.
  timestamp_error_ms the same shift computed from the tracker's own time
                     stamps: how far its stamps are off, not how late it is.
  error              per-eye error at the tracker's own time stamps, after
                     removing timestamp_error: bias (mean x,y,z), RMS,
                     median, p95, max of the 3D distance, RMS per axis.
                     This is how wrong the tracker is about WHERE you are.
  served_error       the error at ARRIVAL, nothing removed: what the weave is
                     actually aimed with while the viewer moves.
  coverage           share of rig-tracking time the tracker also tracked,
                     on a fixed time grid: no sample within --fresh-ms of a
                     grid point counts as not tracking, so silence is a miss.
  false_tracking     share of rig-not-tracking time the tracker claimed to track;
  by_x               error per 5 cm band of the rig's head X (screen zones).

Both lags are left out (None) when the rig moved less than --min-motion-mm:
a still rig carries no timing signal.

Verdict: PASS or FAIL against the limits given; UNGATED when no limit could
judge the run: none given, or only limits whose number is missing or not a
finite number (lag on a still rig, a NaN from the tracker's samples). Those
are listed as not judged, and the headline names them: "PASS (lag not
judged)". No overlap is always FAIL. A limit that is not a finite number
(--max-p95-mm nan) is refused.

Exit code: 1 = FAIL; 2 = a limit that was given could not be judged (UNGATED,
or PASS with a limit left unjudged), so a script gating on the exit code does
not read it as a pass; 0 = PASS, or UNGATED with no limits given. argparse
also exits 2 on a bad command line; it prints a usage line, so the log tells
the two apart.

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
    __slots__ = ("t", "tracking", "left", "right", "recv")

    def __init__(self, t, tracking, left, right, recv=None):
        self.t = int(t)
        self.tracking = bool(tracking)
        self.left = [float(v) for v in left]
        self.right = [float(v) for v in right]
        self.recv = None if recv is None else int(recv)

    def arrived(self):
        """This sample placed at its arrival time."""
        return Sample(self.recv, self.tracking, self.left, self.right, self.recv)


def parse_line(obj):
    """One NDJSON object -> Sample, or None when it is not a sample."""
    if not isinstance(obj, dict):
        return None
    if obj.get("type") == "sample" and "display" in obj:
        d = obj["display"] or {}
        if "capture_ns" in obj and "left_eye" in d and "right_eye" in d:
            return Sample(obj["capture_ns"], obj.get("tracking", True), d["left_eye"], d["right_eye"],
                          obj.get("recv_ns"))
        return None
    if "t_ns" in obj and "left" in obj and "right" in obj:
        return Sample(obj["t_ns"], obj.get("tracking", True), obj["left"], obj["right"], obj.get("recv_ns"))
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
    """The rig stream, interpolated linearly between samples no further apart than max_gap
    (the tracking flag is held from the earlier sample)."""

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
        if t == a.t:  # an exact sample is itself, whatever follows it
            return (a.tracking, a.left, a.right)
        if i == len(self.s):
            return None
        b = self.s[i]
        if b.t - a.t > self.max_gap:
            return None
        w = (t - a.t) / float(b.t - a.t) if b.t != a.t else 0.0
        lerp = lambda p, q: [p[k] + (q[k] - p[k]) * w for k in range(3)]
        # Positions interpolate; the tracking state holds from the earlier sample, the same
        # rule the tracker's side gets in coverage_on_grid.
        return (a.tracking, lerp(a.left, b.left), lerp(a.right, b.right))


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
    Coarse grid, then a 0.25 ms refine around the best. Equal errors (to 1e-12 m^2)
    resolve to the smallest shift, so a flat error curve does not report a lag at the
    search's edge. None without enough overlap."""
    best = None  # (rounded mse, |lag|, lag)

    def consider(lag):
        nonlocal best
        m, n = _mse(truth, reported, lag)
        if n >= 10:
            key = (round(m, 12), abs(lag), lag)
            if best is None or key < best:
                best = key

    steps = int(max_ms / step_ms)
    for k in range(-steps, steps + 1):
        consider(int(k * step_ms * NS_PER_MS))
    if best is None:
        return None
    centre = best[2]
    for k in range(-int(step_ms * 4), int(step_ms * 4) + 1):
        consider(centre + int(k * 0.25 * NS_PER_MS))
    return best[2]


def rig_motion_mm(truth_samples):
    """Largest span (mm) of the rig's head position on any axis while it tracked."""
    pts = [[0.5 * (s.left[k] + s.right[k]) for k in range(3)] for s in truth_samples if s.tracking]
    if not pts:
        return 0.0
    return 1000.0 * max(max(p[k] for p in pts) - min(p[k] for p in pts) for k in range(3))


def coverage_on_grid(truth, truth_samples, reported, fresh_ns, grid_ns):
    """(coverage, false_tracking) walked on a fixed grid over the rig's timeline.
    At each point the tracker's state is its latest sample at or before it, if that is
    no older than fresh_ns; otherwise it is not tracking. Both sides at the same instant."""
    if not truth_samples:
        return None, None
    rt = [r.t for r in reported]
    rig_on = both = rig_off = false_on = 0
    t = truth_samples[0].t
    end = truth_samples[-1].t
    while t <= end:
        g = truth.at(t)
        if g is not None:
            i = bisect.bisect_right(rt, t)
            r = reported[i - 1] if i else None
            rep_on = r is not None and t - r.t <= fresh_ns and r.tracking
            if g[0]:
                rig_on += 1
                both += rep_on
            else:
                rig_off += 1
                false_on += rep_on
        t += grid_ns
    return (round(both / rig_on, 4) if rig_on else None,
            round(false_on / rig_off, 4) if rig_off else None)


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
          max_p95_mm=None, max_lag_limit_ms=None, min_coverage=None,
          fresh_ms=150.0, grid_ms=10.0, min_motion_mm=20.0):
    truth = Truth(truth_samples)
    motion = rig_motion_mm(truth_samples)
    still = motion < min_motion_mm
    arrived = None
    if reported_samples and all(s.recv is not None for s in reported_samples):
        arrived = sorted((s.arrived() for s in reported_samples), key=lambda s: s.t)

    # Timestamp error: the shift between the tracker's own stamps and the rig.
    ts_est = None if (still or lag_ns is not None) else estimate_lag(truth, reported_samples, max_lag_ms)
    align = lag_ns if lag_ns is not None else (ts_est or 0)
    # End-to-end lag: the same, from when the samples reached the host.
    if lag_ns is not None:
        lag_est, basis = lag_ns, "given"
    elif arrived is not None:
        lag_est, basis = (None if still else estimate_lag(truth, arrived, max_lag_ms)), "arrival"
    else:
        lag_est, basis = ts_est, "capture"

    errs = _errors(truth, reported_samples, align)
    served = _errors(truth, arrived if arrived is not None else reported_samples, 0)
    coverage, false_tracking = coverage_on_grid(truth, truth_samples,
                                                arrived if arrived is not None else reported_samples,
                                                int(fresh_ms * NS_PER_MS), int(grid_ms * NS_PER_MS))

    by_x = {}
    for _, hx, e in errs:
        key = round(math.floor(hx / band_m) * band_m, 4)
        by_x.setdefault(key, []).append(e)

    res = {
        "truth_samples": len(truth_samples),
        "reported_samples": len(reported_samples),
        "matched_samples": len(errs) // 2,
        "lag_ms": None if lag_est is None else round(lag_est / NS_PER_MS, 2),
        "lag_basis": basis,
        "lag_estimated": lag_ns is None,
        "timestamp_error_ms": None if ts_est is None else round(ts_est / NS_PER_MS, 2),
        "align_ms": round(align / NS_PER_MS, 2),
        "rig_motion_mm": round(motion, 1),
        "lag_note": ("the rig moved %.1f mm (< %.0f mm): no timing signal, lag not measured" % (motion, min_motion_mm))
                    if still and lag_ns is None else None,
        "error": {"left": _stats([e for eye, _, e in errs if eye == "left"]),
                  "right": _stats([e for eye, _, e in errs if eye == "right"]),
                  "both": _stats([e for _, _, e in errs])},
        "served_error": {"both": _stats([e for _, _, e in served])},
        "coverage": coverage,
        "false_tracking": false_tracking,
        "by_x": [{"x_from_m": k, "x_to_m": round(k + band_m, 4), **_stats(v)} for k, v in sorted(by_x.items())],
    }

    for name, limit in (("max_p95_mm", max_p95_mm), ("max_lag_limit_ms", max_lag_limit_ms),
                        ("min_coverage", min_coverage)):
        if limit is not None and not math.isfinite(limit):
            raise ValueError("%s must be a finite number, not %r" % (name, limit))
    fails, judged, unjudged = [], [], []
    b = res["error"]["both"]
    if b is None:
        fails.append("no overlapping tracked samples")
    # A limit only judges the run when its number exists: a limit whose number is None (no
    # matched samples, no timing signal, no grid) or not finite (a NaN eye in the tracker's
    # samples: NaN > limit is False, so it used to pass) is listed as not judged, and a run
    # where no limit could be judged is UNGATED, not PASS.
    for name, limit, value, bad, why in (
            ("p95 error", max_p95_mm, None if b is None else b["p95_mm"],
             lambda v: v > max_p95_mm, lambda v: "p95 error %.1f mm > %.1f mm" % (v, max_p95_mm)),
            ("lag", max_lag_limit_ms, res["lag_ms"],
             lambda v: abs(v) > max_lag_limit_ms, lambda v: "lag %.1f ms > %.1f ms" % (v, max_lag_limit_ms)),
            ("coverage", min_coverage, res["coverage"],
             lambda v: v < min_coverage, lambda v: "coverage %.1f %% < %.1f %%" % (100 * v, 100 * min_coverage))):
        if limit is None:
            continue
        if value is None or not math.isfinite(value):
            unjudged.append(name)
            continue
        judged.append(name)
        if bad(value):
            fails.append(why(value))
    res["verdict"] = "FAIL" if fails else ("PASS" if judged else "UNGATED")
    res["fail_reasons"] = fails
    res["judged"], res["not_judged"] = judged, unjudged
    return res


EXIT_OK, EXIT_FAIL, EXIT_NOT_JUDGED = 0, 1, 2


def exit_code(res):
    """1 on FAIL; 2 when a limit that was given could not be judged (review on #3003: UNGATED in
    words used to exit 0, a pass to any script); else 0. Same 2 as weave_qa's could-not-measure."""
    if res["verdict"] == "FAIL":
        return EXIT_FAIL
    return EXIT_NOT_JUDGED if res.get("not_judged") else EXIT_OK


def headline(res):
    """The verdict with what it rests on: FAIL with its reasons; PASS with any limit left
    unjudged, so a reader of the first line alone sees why the exit code is 2."""
    if res["fail_reasons"]:
        return "%s (%s)" % (res["verdict"], "; ".join(res["fail_reasons"]))
    if res["verdict"] == "PASS" and res.get("not_judged"):
        return "PASS (%s not judged)" % ", ".join(res["not_judged"])
    return res["verdict"]


def finite_float(text):
    """argparse type for a limit: a number, never nan or inf (a NaN limit judged every run a pass)."""
    v = float(text)
    if not math.isfinite(v):
        raise argparse.ArgumentTypeError("must be a finite number, not %s" % text)
    return v


def summary_text(res, title="tracking accuracy"):
    L = ["%s: %s" % (title, headline(res))]
    L.append("  samples: %d rig, %d tracker, %d matched" % (res["truth_samples"], res["reported_samples"], res["matched_samples"]))
    if res["not_judged"]:
        L.append("  limit%s not judged (no number to judge): %s" % ("s" if len(res["not_judged"]) > 1 else "",
                                                                   ", ".join(res["not_judged"])))
    if res["verdict"] == "UNGATED" and not res["not_judged"]:
        L.append("  no limits given (--max-p95-mm / --max-lag-ms / --min-coverage): measured, not judged")
    if res["lag_ms"] is not None:
        L.append("  lag: %.1f ms (%s)" % (res["lag_ms"], {"arrival": "end to end, from arrival times",
                                                         "capture": "from the tracker's own time stamps only",
                                                         "given": "given"}[res["lag_basis"]]))
    if res.get("timestamp_error_ms") is not None and res["lag_basis"] == "arrival":
        L.append("  timestamp error: %.1f ms (tracker's stamps against the rig)" % res["timestamp_error_ms"])
    if res.get("lag_note"):
        L.append("  lag: " + res["lag_note"])
    b = res["error"]["both"]
    if b:
        L.append("  error (at the tracker's own time stamps): median %.2f  p95 %.2f  max %.2f mm; bias x %+.2f y %+.2f z %+.2f mm"
                 % (b["median_mm"], b["p95_mm"], b["max_mm"], *b["bias_mm"]))
        L.append("    rms per axis: x %.2f  y %.2f  z %.2f mm" % tuple(b["rms_axis_mm"]))
    s = res["served_error"]["both"]
    if s:
        L.append("  served error (at arrival, lag included): median %.2f  p95 %.2f mm" % (s["median_mm"], s["p95_mm"]))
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
    lag = int((res.get("align_ms") or 0) * NS_PER_MS)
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
    ax2.set_ylabel("error at tracker time (mm)", color="#c9d1d9")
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
    ap.add_argument("--max-p95-mm", type=finite_float, help="FAIL above this p95 error (at the tracker's own time stamps)")
    ap.add_argument("--max-lag-ms", type=finite_float, help="FAIL when the tracker trails by more")
    ap.add_argument("--min-coverage", type=finite_float, help="FAIL below this share of rig-tracking time (0..1)")
    ap.add_argument("--fresh-ms", type=float, default=150.0,
                    help="a tracker sample older than this counts as not tracking (coverage)")
    ap.add_argument("--min-motion-mm", type=float, default=20.0, help="below this rig motion, lag is not measured")
    ap.add_argument("--json", help="write the full result here")
    ap.add_argument("--chart", help="write a PNG chart here (needs matplotlib)")
    a = ap.parse_args(argv)

    truth, rep = load(a.truth), load(a.reported)
    res = score(truth, rep, None if a.lag_ms is None else int(a.lag_ms * NS_PER_MS), a.max_lag_search_ms,
                max_p95_mm=a.max_p95_mm, max_lag_limit_ms=a.max_lag_ms, min_coverage=a.min_coverage,
                fresh_ms=a.fresh_ms, min_motion_mm=a.min_motion_mm)
    print(summary_text(res))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(res, f, indent=2)
    if a.chart:
        chart(truth, rep, res, a.chart)
    return exit_code(res)


if __name__ == "__main__":
    sys.exit(main())
