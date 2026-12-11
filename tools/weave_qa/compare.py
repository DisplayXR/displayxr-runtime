#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA: compare any two runs (or two --repeat series), no saved baseline needed.

For bisecting builds: point it at the run before and the run after. Each measure is judged
worse / same / better with the same tolerances as baseline.py (never tighter than run-to-run
noise: the repeatability rule, or the spread actually seen when a side is a series), and the
notes say when the two runs are not comparable (camera somewhere else, another target, one
side calibrated). What made each run comes from its run record (report.json, written by every
run since the pre-flight change), so the page shows which builds are being compared.

    python compare.py RUN_A RUN_B [--out DIR] [--limit 15]

RUN_A is the reference ("before"), RUN_B the one judged. Writes compare_<A>_vs_<B>.html / .json
into --out (default: RUN_B). Exit code 1 when any measure got worse.
"""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import baseline  # noqa: E402


def recorded_versions(path):
    """The versions a run recorded about itself (report.json context.versions, plus its panel and note),
    from a run or a series' first run."""
    for d in [path] + baseline.run_dirs(path):
        rj = os.path.join(d, "report.json")
        if os.path.isfile(rj):
            with open(rj) as f:
                r = json.load(f)
            ctx = r.get("context") or {}
            v = ctx.get("versions") or r.get("versions")
            if v or ctx.get("panel_id") or ctx.get("note"):
                return {**(v or {}), **{k: ctx.get(k) for k in ("panel_id", "note") if ctx.get(k)}}
    return None


def side(path, limit):
    c = baseline.collect(path, limit)
    c["name"] = os.path.basename(os.path.normpath(path))
    c["versions"] = recorded_versions(path) or {}
    c["saved"] = (c.get("info") or {}).get("started")
    return c


def compare_runs(a_path, b_path, limit=15.0, out=None):
    a, b = side(a_path, limit), side(b_path, limit)
    res = baseline.compare(a, b)
    res["baseline"] = f"{a['name']}_vs_{b['name']}"
    page = baseline.write(out or b_path, res, a, b)
    # baseline.write names its files baseline_<name>.*; a run-to-run comparison is compare_*
    final = page.replace(f"baseline_{res['baseline']}", f"compare_{res['baseline']}")
    for ext in (".html", ".json"):
        src = os.path.splitext(page)[0] + ext
        dst = os.path.splitext(final)[0] + ext
        if os.path.exists(dst):
            os.remove(dst)
        os.replace(src, dst)
    with open(final, encoding="utf-8") as f:
        html_text = f.read()
    import html as _h
    html_text = (html_text.replace(f'Weave QA against baseline "{_h.escape(res["baseline"])}"',
                                   f"Weave QA: {a['name']} (before) against {b['name']} (after)")
                 .replace(f"Weave QA vs baseline {res['baseline']}", f"Weave QA {a['name']} vs {b['name']}")
                 .replace(">baseline (", ">before: " + a["name"] + " (")
                 .replace(">now (", ">after: " + b["name"] + " (", 1)
                 .replace("<th>now</th>", "<th>after: " + _h.escape(b["name"]) + "</th>", 1))
    with open(final, "w", encoding="utf-8") as f:
        f.write(html_text)
    return res, final


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("a", help="the reference run or series (before)")
    ap.add_argument("b", help="the run or series judged (after)")
    ap.add_argument("--out", help="where to write (default: B)")
    ap.add_argument("--limit", type=float, default=15.0, help="crosstalk limit, %% (the share-of-time measures)")
    x = ap.parse_args(argv)
    res, page = compare_runs(x.a, x.b, x.limit, x.out)
    for m in res["measures"]:
        d = m.get("delta")
        ds = "--" if d is None else (f"{d * 100:+.0f} %" if m["unit"] == "frac" else f"{d:+.1f} pp")
        print(f"  {m['label']:<45} {ds:>9}  {m['verdict']}")
    for n in res["notes"]:
        print("  note:", n)
    print(f"{res['verdict']}  ({page})")
    return 1 if res["verdict"] == "WORSE" else 0


if __name__ == "__main__":
    sys.exit(main())
