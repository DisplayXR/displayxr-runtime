#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, raw export: a sweep's numbers as CSV, for fitting a correction against.

From a run's sweep_report.json it writes, next to it:

  sweep_windows.csv    one row per half-second window: time, camera position (display mm),
                       how far it moved, crosstalk per lens, the window's state
                       (ok / high / 2d / swapped / unread), the white's frame-to-frame rms, and
                       the crosstalk per grey step and colour for each lens
  sweep_positions.csv  crosstalk by camera position: X in 50 mm bands by distance (Z) in
                       100 mm bands, median / 90th percentile per lens and how many windows
  sweep_segments.csv   crosstalk per grey step and colour per lens over the whole run
                       (median, 90th percentile, windows): does a correction tuned at one level
                       miss another?

    python export.py RUN_DIR [--x-band-mm 50] [--z-band-mm 100] [--limit 15]

Pure Python (no numpy, no OpenCV), so it runs on any recorded report.
"""
import argparse
import csv
import glob
import json
import math
import os
import sys

FLAT_LO, FLAT_HI = 30.0, 200.0   # the same 2D / swapped rule as sweep.py and series.py


class Ambiguous(ValueError):
    """A folder holding several runs' reports (a --repeat series) where one run was needed."""


def find_reports(path):
    """A run folder, a --repeat series or a report -> every sweep_report.json in it (sorted)."""
    if os.path.isfile(path):
        return [path]
    own = os.path.join(path, "sweep_report.json")
    if os.path.isfile(own):
        return [own]
    return sorted(p for p in glob.glob(os.path.join(path, "*", "sweep_report.json")) if os.path.isfile(p))


def find_report(path):
    """A run folder (or the report itself) -> its sweep_report.json path, or None. A folder with
    several runs' reports (a --repeat series) raises Ambiguous rather than quietly taking the first."""
    ps = find_reports(path)
    if len(ps) > 1:
        raise Ambiguous(f"{path} holds {len(ps)} runs' reports ({', '.join(os.path.relpath(p, path) for p in ps)}): "
                        "point at one run")
    return ps[0] if ps else None


def window_state(w, limit=15.0):
    L, R = w.get("L"), w.get("R")
    if L is None or R is None:
        return "unread"
    if min(L, R) > FLAT_HI:
        return "swapped"
    if min(L, R) < FLAT_LO and max(L, R) > FLAT_HI:
        return "2d"
    return "high" if max(L, R) > limit else "ok"


def _pct(vals, p):
    v = sorted(vals)
    if not v:
        return None
    k = (len(v) - 1) * p
    lo, hi = int(math.floor(k)), int(math.ceil(k))
    return v[lo] + (v[hi] - v[lo]) * (k - lo)


def segment_names(rep):
    names = []
    for w in rep.get("windows") or []:
        for lens in "LR":
            for k in (w.get("seg_" + lens) or {}):
                if k not in names:
                    names.append(k)
    return names


def window_rows(rep, limit=15.0):
    names = segment_names(rep)
    head = (["t0_s", "t1_s", "camera_x_mm", "camera_y_mm", "camera_z_mm", "camera_moved_mm", "state",
             "crosstalk_L_pct", "crosstalk_R_pct", "white_rms_L_pct", "white_rms_R_pct"]
            + [f"{lens}_{k}_pct" for lens in "LR" for k in names])
    rows = []
    for w in rep.get("windows") or []:
        c = w.get("camera_mm") or [None, None, None]
        r = [w.get("t0"), w.get("t1"), c[0], c[1], c[2], w.get("camera_moved_mm"), window_state(w, limit),
             w.get("L"), w.get("R"), w.get("bright_L"), w.get("bright_R")]
        for lens in "LR":
            seg = w.get("seg_" + lens) or {}
            r += [seg.get(k) for k in names]
        rows.append(r)
    return head, rows


def _band(v, size):
    lo = math.floor(v / size) * size
    return lo, lo + size


def position_rows(rep, x_band_mm=50.0, z_band_mm=100.0, limit=15.0):
    """Crosstalk by where the camera was. Only windows read as crosstalk (ok / high) count."""
    cells = {}
    for w in rep.get("windows") or []:
        if window_state(w, limit) not in ("ok", "high") or not w.get("camera_mm"):
            continue
        x, _, z = w["camera_mm"]
        key = (_band(z, z_band_mm), _band(x, x_band_mm))
        cells.setdefault(key, []).append(w)
    head = ["z_from_mm", "z_to_mm", "x_from_mm", "x_to_mm", "windows", "median_L_pct", "median_R_pct",
            "p90_L_pct", "p90_R_pct", "worse_lens_max_pct"]
    rows = []
    for (zb, xb), ws in sorted(cells.items()):
        L, R = [w["L"] for w in ws], [w["R"] for w in ws]
        rows.append([zb[0], zb[1], xb[0], xb[1], len(ws), round(_pct(L, 0.5), 2), round(_pct(R, 0.5), 2),
                     round(_pct(L, 0.9), 2), round(_pct(R, 0.9), 2), round(max(max(L), max(R)), 2)])
    return head, rows


def segment_rows(rep):
    head = ["segment", "kind", "median_L_pct", "p90_L_pct", "windows_L", "median_R_pct", "p90_R_pct", "windows_R"]
    by = rep.get("by_segment") or {}
    order = []
    for lens in "LR":
        for s in by.get(lens) or []:
            if s["segment"] not in order:
                order.append(s["segment"])
    get = {lens: {s["segment"]: s for s in by.get(lens) or []} for lens in "LR"}
    rows = []
    for k in order:
        r = [k, "grey" if k.startswith("grey") else "colour"]
        for lens in "LR":
            s = get[lens].get(k)
            r += [s["median"], s["p90"], s["n"]] if s else [None, None, 0]
        rows.append(r)
    return head, rows


def segment_spread(rep):
    """How much the crosstalk depends on the grey level: max - min of the grey steps' medians per lens
    (percentage points), or None. A flat line means one correction fits every level."""
    out = {}
    for lens in "LR":
        g = [s["median"] for s in (rep.get("by_segment") or {}).get(lens) or [] if s["segment"].startswith("grey")]
        out[lens] = round(max(g) - min(g), 2) if len(g) >= 2 else None
    return out


def _write(path, head, rows):
    with open(path, "w", newline="", encoding="utf-8") as f:
        wr = csv.writer(f)
        wr.writerow(head)
        for r in rows:
            wr.writerow(["" if v is None else v for v in r])
    return path


def write_all(rep, out_dir, x_band_mm=50.0, z_band_mm=100.0, limit=15.0):
    os.makedirs(out_dir, exist_ok=True)
    return {
        "windows": _write(os.path.join(out_dir, "sweep_windows.csv"), *window_rows(rep, limit)),
        "positions": _write(os.path.join(out_dir, "sweep_positions.csv"), *position_rows(rep, x_band_mm, z_band_mm, limit)),
        "segments": _write(os.path.join(out_dir, "sweep_segments.csv"), *segment_rows(rep)),
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run", help="a run folder or its sweep_report.json")
    ap.add_argument("--out", help="where to write (default: beside the report)")
    ap.add_argument("--x-band-mm", type=float, default=50.0)
    ap.add_argument("--z-band-mm", type=float, default=100.0)
    ap.add_argument("--limit", type=float, default=15.0, help="crosstalk limit for the ok / high state (%%)")
    a = ap.parse_args(argv)
    ps = find_reports(a.run)
    if not ps:
        print(f"no sweep_report.json under {a.run}", file=sys.stderr)
        return 2
    if len(ps) > 1 and a.out:
        print("--out with a series would overwrite one run's CSVs with the next: leave it out", file=sys.stderr)
        return 2
    for p in ps:                                    # a --repeat series: every run, each beside its report
        with open(p) as f:
            rep = json.load(f)
        if len(ps) > 1:
            print(f"{os.path.relpath(p, a.run)}:")
        paths = write_all(rep, a.out or os.path.dirname(p), a.x_band_mm, a.z_band_mm, a.limit)
        for k, v in paths.items():
            print(f"{k}: {v}")
        sp = segment_spread(rep)
        if sp["L"] is not None or sp["R"] is not None:
            f = lambda v: "--" if v is None else f"{v:.1f} pp"  # noqa: E731
            print(f"crosstalk spread across grey steps: L {f(sp['L'])} R {f(sp['R'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
