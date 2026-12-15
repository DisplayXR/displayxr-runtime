#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, room light on / off: is the reflection correction right?

Room light reflected off the panel's glass lands on the pattern's black row and hides
crosstalk (black is the zero every segment is measured from). --mask-reflections corrects
it, but how well depends on how the black level is fitted, and that question is still open.
A sweep with the room light OFF has no reflection to correct, so it is the reference:

    light ON,  raw          what a normal run reads
    light ON,  corrected    should land on the reference
    light OFF, raw          the reference
    light OFF, corrected    should equal the reference (a correction that changes a
                            reflection-free run is correcting something that is not there)

weave_qa.py --light-pair records the two runs (it asks for the light to be switched between
them) and writes light.html / light.json. The black row's level in each run confirms the
light really changed. Crosstalk is also compared in matching camera-x bins, so a pair swept
over different ranges is still compared like with like.

    python lightpair.py ON_FRAMES_DIR OFF_FRAMES_DIR [--out DIR]
    python lightpair.py --selftest
"""
import argparse
import copy
import glob
import html
import json
import os
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sweep  # noqa: E402

SAME_PP = 1.5            # within this (percentage points) = the same reading
LIGHT_RATIO = 1.25       # black row ON / OFF at least this = the light really changed
BIN_MM = 40.0


def black_level(per_frame):
    """Median black-row level over the readable lens frames (the frame's own linear units)."""
    v = []
    for recs in per_frame:
        for r in recs:
            if r.get("xt") is None or not r.get("seg"):
                continue
            b = [s["black"] for s in r["seg"].values() if s.get("black") is not None and np.isfinite(s["black"])]
            if b:
                v.append(float(np.median(b)))
    return float(np.median(v)) if v else None


def _bins(rep):
    out = {}
    for w in rep.get("windows") or []:
        if w.get("L") is None or w.get("R") is None or not w.get("camera_mm"):
            continue
        if min(w["L"], w["R"]) > 200 or (min(w["L"], w["R"]) < 30 and max(w["L"], w["R"]) > 200):
            continue                                   # 2D / swapped: not crosstalk
        k = int(np.floor(w["camera_mm"][0] / BIN_MM))
        out.setdefault(k, []).append(w)
    return out


def _med(ws, lens):
    v = [w[lens] for w in ws if w.get(lens) is not None and w[lens] < 200]
    return float(np.median(v)) if v else None


def analyse_run(frames_dir, fps=30.0, window_s=0.5, panel_mm=sweep.PANEL_MM, log=print):
    frames = sorted(glob.glob(os.path.join(frames_dir, "cam_*.jpg")) + glob.glob(os.path.join(frames_dir, "cam_*.png")))
    if not frames:
        return {"error": f"no cam_* frames in {frames_dir}"}
    per_frame = sweep.all_frame_records(frames, panel_mm, sweep.SQUEEZE, log)
    corr_frames, st = sweep.apply_filters(copy.deepcopy(per_frame), mask_reflections=True, fps=fps)
    raw = sweep.analyse_records(per_frame, fps, window_s, panel_mm)
    corr = sweep.analyse_records(corr_frames, fps, window_s, panel_mm)
    return {"dir": os.path.abspath(frames_dir), "frames": len(frames), "black": black_level(per_frame),
            "raw": raw, "corrected": corr, "filters": st,
            "median": {k: {l: _med(_flat(r), l) for l in "LR"} for k, r in (("raw", raw), ("corrected", corr))}}


def _flat(rep):
    return [w for ws in _bins(rep).values() for w in ws]


def compare(on, off):
    """Two analyse_run results -> the verdict per lens."""
    res = {"created": time.strftime("%Y-%m-%d %H:%M:%S"), "same_pp": SAME_PP,
           "black": {"on": on.get("black"), "off": off.get("black")}, "lenses": {}, "problems": []}
    bo, bf = on.get("black"), off.get("black")
    ratio = (bo / bf) if (bo is not None and bf not in (None, 0)) else None
    res["black"]["ratio"] = ratio
    res["light_changed"] = bool(ratio is not None and ratio >= LIGHT_RATIO)
    if not res["light_changed"]:
        res["problems"].append(
            "the black row is about as bright in both runs" + (f" (ON / OFF = {ratio:.2f})" if ratio else "")
            + ": the room light may not have changed, or there is no reflection to see")
    # matched x bins: only where both runs have readings
    bo_, bf_ = {k: _bins(on[s]) for k, s in (("raw", "raw"), ("corr", "corrected"))}, \
               {k: _bins(off[s]) for k, s in (("raw", "raw"), ("corr", "corrected"))}
    common = sorted(set(bo_["raw"]) & set(bf_["raw"]))
    res["bins"] = [[k * BIN_MM, (k + 1) * BIN_MM] for k in common]
    for lens in "LR":
        m = {"on_raw": on["median"]["raw"][lens], "on_corrected": on["median"]["corrected"][lens],
             "off_raw": off["median"]["raw"][lens], "off_corrected": off["median"]["corrected"][lens]}
        # matched-bin differences from the reference (light off, raw)
        d_raw, d_cor = [], []
        for k in common:
            ref = _med(bf_["raw"][k], lens)
            a, c = _med(bo_["raw"][k], lens), _med(bo_["corr"].get(k, []), lens)
            if ref is None:
                continue
            if a is not None:
                d_raw.append(a - ref)
            if c is not None:
                d_cor.append(c - ref)
        m["matched_bins"] = len(d_raw)
        m["on_raw_minus_ref"] = float(np.median(d_raw)) if d_raw else None
        m["on_corrected_minus_ref"] = float(np.median(d_cor)) if d_cor else None
        m["verdict"] = _verdict(m)
        res["lenses"][lens] = m
    return res


def _verdict(m):
    ref = m["off_raw"]
    if ref is None or m["on_raw"] is None:
        return "not enough readings"
    # Only matched positions: crosstalk depends on where the camera is, so medians taken over
    # different stretches of the screen say nothing about the correction (Copilot on #2987).
    er, ec = m["on_raw_minus_ref"], m["on_corrected_minus_ref"]
    if er is None:
        return "not enough readings at matching positions (the two sweeps covered different parts of the screen)"
    parts = []
    if abs(er) <= SAME_PP:
        parts.append(f"the light makes no real difference here ({er:+.1f} pp)")
    elif ec is None:
        parts.append(f"the light changes the reading by {er:+.1f} pp and the correction gave no reading")
    elif abs(ec) <= SAME_PP:
        parts.append(f"the correction is RIGHT: {er:+.1f} pp from the reference raw, {ec:+.1f} pp corrected")
    elif abs(ec) < abs(er):
        parts.append(f"the correction HELPS but not fully: {er:+.1f} -> {ec:+.1f} pp from the reference")
    else:
        parts.append(f"the correction is WRONG: {er:+.1f} -> {ec:+.1f} pp from the reference")
    if m["off_corrected"] is not None and abs(m["off_corrected"] - ref) > SAME_PP:
        parts.append(f"it also changes the light-off run ({ref:.1f} -> {m['off_corrected']:.1f} %): it corrects "
                     "reflections that are not there")
    return "; ".join(parts)


def _p(v):
    return "--" if v is None else f"{v:.1f} %"


def write(out, res, on_name="light ON", off_name="light OFF"):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "light.json"), "w") as f:
        json.dump(res, f, indent=2)
    e = html.escape
    rows = ""
    for lens, name in (("L", "left lens"), ("R", "right lens")):
        m = res["lenses"][lens]
        rows += (f"<tr><td>{name}</td><td class=num>{_p(m['on_raw'])}</td><td class=num>{_p(m['on_corrected'])}</td>"
                 f"<td class=num><b>{_p(m['off_raw'])}</b></td><td class=num>{_p(m['off_corrected'])}</td>"
                 f"<td class=num>{m['matched_bins']}</td></tr><tr><td></td><td colspan=5>{e(m['verdict'])}</td></tr>")
    b = res["black"]
    light = ("the light changed: black row ON / OFF = " + (f"{b['ratio']:.2f}" if b.get("ratio") else "--")
             if res["light_changed"] else "WARNING: " + "; ".join(res["problems"]))
    import series
    page = (f'<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" '
            f'content="width=device-width,initial-scale=1"><title>Weave QA: room light on / off</title>'
            f'<style>{series.CSS}</style></head><body><main><h1>Room light on / off: is the reflection correction right?</h1>'
            f'<div class="card"><p>{e(light)}</p></div>'
            f'<table><tr><th></th><th class=num>{e(on_name)}, raw</th><th class=num>{e(on_name)}, corrected</th>'
            f'<th class=num>{e(off_name)}, raw (reference)</th><th class=num>{e(off_name)}, corrected</th>'
            f'<th class=num>matched x bins</th></tr>{rows}</table>'
            f'<p class="note">Median crosstalk over the half-second windows that read as crosstalk (2D and eyes-swapped '
            f'windows left out). The verdicts compare each reading with the light-off raw reading in {BIN_MM:.0f} mm '
            f'camera-x bins both runs covered, so a pair swept over different ranges is compared like with like. '
            f'Within {SAME_PP:g} pp counts as the same.</p>'
            f'<p class="note">Built {e(res["created"])} by tools/weave_qa/lightpair.py.</p></main></body></html>')
    p = os.path.join(out, "light.html")
    with open(p, "w", encoding="utf-8") as f:
        f.write(page)
    return p


# ------------------------------------------------------------------ self-test
def simulate_pair(root, leak=0.05):
    """A light-on sweep (brighter room + a reflection streak over the black row) and a light-off one."""
    xs = np.concatenate([np.linspace(-120, 120, 24), np.linspace(120, -120, 24)])
    path = [(x, 30.0, 500.0) for x in xs]
    on, off = os.path.join(root, "on"), os.path.join(root, "off")
    sweep.gp.set_levels("dim")
    sweep.simulated_sweep(on, path, lambda x: leak, fps=12.0, period_s=0.25, ambient=0.05,
                          reflection_of_i=lambda i: 0.02)
    sweep.simulated_sweep(off, path, lambda x: leak, fps=12.0, period_s=0.25, ambient=0.01)
    return on, off


def selftest():
    import tempfile
    root = os.path.join(tempfile.gettempdir(), "weave_qa_lightpair_selftest")
    os.environ.setdefault("WEAVE_QA_GPU", "0")
    on_d, off_d = simulate_pair(root)
    on = analyse_run(on_d, fps=12.0, log=lambda *_: None)
    off = analyse_run(off_d, fps=12.0, log=lambda *_: None)
    res = compare(on, off)
    ok = True

    def check(name, cond, got):
        nonlocal ok
        ok &= bool(cond)
        print(f"{'PASS' if cond else 'FAIL'} {name}: {got}")

    check("light change seen", res["light_changed"], f"black ON / OFF = {res['black']['ratio']}")
    for lens in "LR":
        m = res["lenses"][lens]
        check(f"{lens} reference reads the leak", m["off_raw"] is not None and abs(m["off_raw"] - 5.0) < 1.5,
              f"{_p(m['off_raw'])} (true 5 %)")
        check(f"{lens} correction moves ON towards the reference",
              m["on_corrected_minus_ref"] is not None and m["on_raw_minus_ref"] is not None
              and abs(m["on_corrected_minus_ref"]) < abs(m["on_raw_minus_ref"]), m["verdict"])
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("on", nargs="?", help="frames of the light-ON run")
    ap.add_argument("off", nargs="?", help="frames of the light-OFF run")
    ap.add_argument("--out")
    ap.add_argument("--fps", type=float, default=30.0)
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not (a.on and a.off):
        ap.error("give the ON and OFF frame folders, or --selftest")
    on, off = analyse_run(a.on, a.fps), analyse_run(a.off, a.fps)
    for r in (on, off):
        if "error" in r:
            print(r["error"])
            return 2
    res = compare(on, off)
    for lens in "LR":
        print(lens, res["lenses"][lens]["verdict"])
    print("wrote", write(a.out or os.path.dirname(os.path.abspath(a.on)), res))
    return 0


if __name__ == "__main__":
    sys.exit(main())
