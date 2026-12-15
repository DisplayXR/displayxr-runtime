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
into --out (default: RUN_B).

Exit codes, so `git bisect run` can drive it: 0 no regression, 1 a measure got worse,
125 could not compare (a run missing or unreadable, or no measure read on both sides): bisect
skips that commit instead of calling it bad.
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


EXIT_OK, EXIT_WORSE, EXIT_CANNOT = 0, 1, 125   # 125: `git bisect run` skips the commit


class CannotCompare(Exception):
    pass


def compare_runs(a_path, b_path, limit=15.0, out=None):
    for p in (a_path, b_path):
        if not os.path.exists(p):
            raise CannotCompare(f"{p}: no such run")
    try:
        a, b = side(a_path, limit), side(b_path, limit)
    except (OSError, ValueError, KeyError) as e:
        raise CannotCompare(f"could not read the runs: {e}") from e
    res = baseline.compare(a, b)
    res["baseline"] = f"{a['name']}_vs_{b['name']}"
    if res["measures"] and all(m["verdict"] == "no reading" for m in res["measures"]):
        res["verdict"] = "COULD NOT COMPARE"
        res["notes"] = ["no measure was read on both sides"] + list(res.get("notes") or [])
    page = baseline.write(out or b_path, res, a, b, labels={
        "stem": f"compare_{res['baseline']}", "title": f"Weave QA {a['name']} vs {b['name']}",
        "h1": f"Weave QA: {a['name']} (before) against {b['name']} (after)",
        "before": f"before: {a['name']}", "after": f"after: {b['name']}"})
    return res, page


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("a", help="the reference run or series (before)")
    ap.add_argument("b", help="the run or series judged (after)")
    ap.add_argument("--out", help="where to write (default: B)")
    ap.add_argument("--limit", type=float, default=15.0, help="crosstalk limit, %% (the share-of-time measures)")
    x = ap.parse_args(argv)
    try:
        res, page = compare_runs(x.a, x.b, x.limit, x.out)
    except CannotCompare as e:
        print(f"COULD NOT COMPARE: {e}", file=sys.stderr)
        return EXIT_CANNOT
    except Exception as e:  # noqa: BLE001  anything else (a report that is not an object, an --out
        # that cannot be written) is still could-not-compare: exit 1 would tell git bisect "bad"
        print(f"COULD NOT COMPARE: {type(e).__name__}: {e}", file=sys.stderr)
        return EXIT_CANNOT
    for m in res["measures"]:
        d = m.get("delta")
        ds = "--" if d is None else (f"{d * 100:+.0f} %" if m["unit"] == "frac" else f"{d:+.1f} pp")
        print(f"  {m['label']:<45} {ds:>9}  {m['verdict']}")
    for n in res["notes"]:
        print("  note:", n)
    print(f"{res['verdict']}  ({page})")
    if res["verdict"] in ("COULD NOT COMPARE", "INCOMPLETE"):   # a measure with no reading: not evidence
        return EXIT_CANNOT
    return EXIT_WORSE if res["verdict"] == "WORSE" else EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
