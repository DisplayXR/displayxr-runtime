#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, regression baseline: did a new build make the weave worse?

Save a run (or a --repeat series) as a named baseline, with the versions that made it: the
DisplayXR runtime, the display plug-in, Leia SR's eye tracker, the test target and the camera
calibration. Later, compare a new run against it. Each measure is judged worse / same /
better against a tolerance that is never smaller than run-to-run noise: the repeatability
rule's allowed spread, or the spread actually seen when the baseline (or the new run) was a
series. One run each side can only be compared that coarsely; a --repeat 5 baseline makes
the comparison sharper.

    weave_qa.py --live 60 --guide --repeat 5 --save-baseline sr-1.39
    weave_qa.py --live 60 --guide --repeat 5 --baseline sr-1.39        (after the update)

    python baseline.py save NAME RUN_OR_SERIES_DIR
    python baseline.py compare NAME RUN_OR_SERIES_DIR [--out DIR]
    python baseline.py list

Baselines live in %LOCALAPPDATA%\\DisplayXR\\weave_qa\\baselines\\NAME.json. The comparison is
written next to the new run as baseline_<NAME>.html / .json; the exit code is 1 when any
measure got worse, 2 when a measure has no reading on one side (INCOMPLETE) or nothing was readable.
"""
import argparse
import glob
import html
import json
import os
import re
import subprocess
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import series  # noqa: E402

DIR = os.path.join(os.environ.get("LOCALAPPDATA") or os.path.expanduser("~"), "DisplayXR", "weave_qa", "baselines")

# key, label, unit, which way is better, smallest tolerance (one run each side)
MEASURES = [
    ("median_L", "median crosstalk, left lens", "%", "lower", series.SPREAD_OK_PP),
    ("median_R", "median crosstalk, right lens", "%", "lower", series.SPREAD_OK_PP),
    ("high", "high reading (90th percentile, worse lens)", "%", "lower", series.HIGH_SPREAD_OK_PP),
    ("share_ok", "share of time 3D ok", "frac", "higher", series.FLAT_SPREAD_OK),
    ("share_flat", "share of time 2D (tracker lost the camera)", "frac", "lower", series.FLAT_SPREAD_OK),
    ("share_swapped", "share of time eyes swapped", "frac", "lower", 0.05),
]
CONTEXT = [("dist_mm", "camera distance", 60.0), ("height_mm", "camera height", 60.0)]


# ------------------------------------------------------------------ versions
def _file_version(path):
    if not path or not os.path.isfile(path) or os.name != "nt":
        return None
    try:
        out = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command",
                              f"(Get-Item -LiteralPath '{path}').VersionInfo.ProductVersion"],
                             capture_output=True, text=True, timeout=15,
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        return out.stdout.strip() or None
    except (OSError, subprocess.SubprocessError):
        return None


def _reg(path, name):
    if os.name != "nt":
        return None
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path) as k:
            return winreg.QueryValueEx(k, name)[0]
    except OSError:
        return None


def _tracker_exe():
    img = _reg(r"SYSTEM\CurrentControlSet\Services\SR Eye Tracker", "ImagePath")
    if img:
        img = img.strip()
        exe = img[1:img.index('"', 1)] if img.startswith('"') else img.split(" -")[0].strip()
        if os.path.isfile(exe):
            return exe
    p = r"C:\Program Files\LeiaSR\Tracker\bin\SREyeTracker.exe"
    return p if os.path.isfile(p) else None


GIT_TAG = re.compile(r"git-tag:\s*'([^']+)'")


def _dev_tag(runtime_json, runner=subprocess.run):
    """The build tag of a dev runtime: `displayxr-cli info` beside its manifest prints the runtime's
    git-tag (the DLL carries no version resource). None when there is no CLI there or it does not say."""
    folder = os.path.dirname(os.path.abspath(runtime_json))
    cli = next((c for c in (os.path.join(folder, n) for n in ("displayxr-cli.exe", "displayxr-cli"))
                if os.path.isfile(c)), None)
    if not cli:
        return None
    try:
        out = runner([cli, "info"], capture_output=True, text=True, timeout=30,
                     creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except (OSError, subprocess.SubprocessError):
        return None
    m = GIT_TAG.search(out.stdout or "")
    return m.group(1) if m else None


def versions(runtime_json=None):
    """What made the run: best effort, never fails."""
    plugin = r"C:\Program Files\DisplayXR\Plugins\LeiaSR\DisplayXR-LeiaSR.dll"
    return {
        "runtime": (f"dev {_dev_tag(runtime_json) or '(no build tag)'}: {runtime_json}" if runtime_json
                    else _reg(r"SOFTWARE\DisplayXR\Runtime", "Version")),
        "leia_plugin": _file_version(plugin),
        "sr_tracker": _file_version(_tracker_exe()),
        "machine": os.environ.get("COMPUTERNAME"),
    }


# ------------------------------------------------------------------ runs
def run_dirs(path):
    """A run folder, or a series folder holding run_* / light_* runs."""
    if series.sweep_report_of(path) is not None:
        return [path]
    return [d for d in sorted(glob.glob(os.path.join(path, "run_*"))) if series.sweep_report_of(d) is not None]


def collect(path, limit=15.0, runs=None):
    """-> {"runs": [metrics...], "value": {key: median}, "spread": {key: max - min}, "context": {...}}
    runs: (run folders, since) to read only those runs, and only reports written since then (one
    --repeat call's runs), instead of every run_* under path (review on #2987)."""
    since = None
    if runs is not None:
        dirs, since = runs
        dirs = [d for d in dirs if series.sweep_report_of(d, since) is not None]
    else:
        dirs = run_dirs(path)
    if not dirs:
        raise FileNotFoundError(f"no sweep reports under {path}")
    rows = []
    info = {}
    for d in dirs:
        rep = series.sweep_report_of(d, since)
        m = series.metrics(rep, limit)
        m["name"] = os.path.basename(os.path.normpath(d))
        rows.append(m)
        rj = os.path.join(d, "report.json")
        if os.path.isfile(rj) and not info:
            with open(rj) as f:
                r = json.load(f)
            info = {"target": r.get("target"), "levels": r.get("levels"), "calibration": r.get("calibration"),
                    "started": r.get("started")}
    # A run with nothing readable is no evidence either way: it is left out, and a path with no
    # readable run at all cannot be a baseline or be compared (Copilot on #2987).
    read = [r for r in rows if r["windows_read"]]
    if not read:
        raise ValueError(f"nothing readable under {path}: no window of any run could be read")
    value, spread = {}, {}
    for key, *_ in MEASURES + [(k, None, None) for k, _, _ in CONTEXT]:
        vals = [r[key] for r in read if r.get(key) is not None]
        value[key] = float(np.median(vals)) if vals else None
        spread[key] = float(max(vals) - min(vals)) if len(vals) > 1 else None
    return {"runs": rows, "n": len(read), "value": value, "spread": spread, "info": info,
            "passed": [r["passed"] for r in rows], "unread": [r["name"] for r in rows if not r["windows_read"]]}


def save(name, path, runtime_json=None, limit=15.0, directory=None, runs=None):
    directory = directory or DIR    # read at call time, so a patched DIR (tests) applies
    c = collect(path, limit, runs)
    c.update({"name": name, "saved": time.strftime("%Y-%m-%d %H:%M:%S"), "source": os.path.abspath(path),
              "versions": versions(runtime_json)})
    os.makedirs(directory, exist_ok=True)
    p = os.path.join(directory, f"{name}.json")
    with open(p, "w") as f:
        json.dump(c, f, indent=2)
    return p


def load(name, directory=None):
    directory = directory or DIR    # read at call time, so a patched DIR (tests) applies
    p = name if os.path.isfile(name) else os.path.join(directory, f"{name}.json")
    if not os.path.isfile(p):
        raise FileNotFoundError(f"no baseline {name} (in {directory}); save one with --save-baseline")
    with open(p) as f:
        return json.load(f)


def compare(base, new):
    """Two collect()-shaped dicts -> per measure: values, delta, tolerance, worse/same/better."""
    out = {"created": time.strftime("%Y-%m-%d %H:%M:%S"), "baseline": base.get("name"), "measures": [],
           "notes": []}
    for key, label, unit, better, floor in MEASURES:
        b, n = base["value"].get(key), new["value"].get(key)
        tol = max([floor] + [s for s in (base["spread"].get(key), new["spread"].get(key)) if s is not None])
        row = {"key": key, "label": label, "unit": unit, "baseline": b, "new": n, "tolerance": tol}
        if b is None or n is None:
            row["verdict"] = "no reading"
        else:
            d = n - b
            row["delta"] = d
            if abs(d) <= tol:
                row["verdict"] = "same"
            else:
                row["verdict"] = "better" if (d < 0) == (better == "lower") else "WORSE"
        out["measures"].append(row)
    for key, label, warn in CONTEXT:
        b, n = base["value"].get(key), new["value"].get(key)
        if b is not None and n is not None and abs(n - b) > warn:
            out["notes"].append(f"{label} differs by {n - b:+.0f} mm from the baseline: a difference may come from "
                                "where the camera was, not from the build")
    bi, ni = base.get("info") or {}, new.get("info") or {}
    if bi.get("target") and ni.get("target") and bi["target"] != ni["target"]:
        out["notes"].append(f"another test target: baseline {bi['target']}, now {ni['target']}")
    if bool(bi.get("calibration")) != bool(ni.get("calibration")):
        out["notes"].append("one side used a camera calibration and the other did not: distances are not comparable")
    if base.get("n", 1) < 2 and new.get("n", 1) < 2:
        out["notes"].append("one run on each side: the tolerances are the repeatability rule's, not measured noise; "
                            "a --repeat series on each side compares more sharply")
    for side, c in (("baseline", base), ("new run", new)):
        if c.get("unread"):
            out["notes"].append(f"the {side} has run(s) with nothing readable, left out: {', '.join(c['unread'])}")
    out["worse"] = [m["label"] for m in out["measures"] if m["verdict"] == "WORSE"]
    out["missing"] = [m["label"] for m in out["measures"] if m["verdict"] == "no reading"]
    # a measure with no reading on one side is not evidence of no regression
    out["verdict"] = "WORSE" if out["worse"] else "INCOMPLETE" if out["missing"] else "NO REGRESSION"
    return out


def _fmt(v, unit, signed=False):
    if v is None:
        return "--"
    if unit == "frac":
        return f"{v * 100:+.0f} %" if signed else f"{v * 100:.0f} %"
    return (f"{v:+.1f} pp" if signed else f"{v:.1f} %") if unit == "%" else f"{v:.0f}"


def write(out_dir, res, base, new, labels=None):
    """The comparison as <stem>.html / .json. labels (compare.py) renames the page for two runs:
    stem, title, h1, before, after; by default it reads as "against baseline <name>"."""
    lab = {"stem": f"baseline_{res['baseline']}", "title": f"Weave QA vs baseline {res['baseline']}",
           "h1": f'Weave QA against baseline "{res["baseline"]}"', "before": "baseline", "after": "now"}
    lab.update(labels or {})
    os.makedirs(out_dir, exist_ok=True)
    stem = lab["stem"]
    with open(os.path.join(out_dir, stem + ".json"), "w") as f:
        json.dump({"comparison": res, "baseline_versions": base.get("versions"), "new_versions": new.get("versions")},
                  f, indent=2)
    e = html.escape
    rows = ""
    for m in res["measures"]:
        cls = {"WORSE": "bad", "better": "ok"}.get(m["verdict"], "")
        tol = _fmt(m["tolerance"], m["unit"]).replace("%", "pp" if m["unit"] == "%" else "%")
        rows += (f'<tr><td>{e(m["label"])}</td><td class=num>{_fmt(m["baseline"], m["unit"])}</td>'
                 f'<td class=num>{_fmt(m["new"], m["unit"])}</td><td class=num>{_fmt(m.get("delta"), m["unit"], True)}</td>'
                 f'<td class=num>&plusmn;{tol}</td><td class="{cls}">{e(m["verdict"])}</td></tr>')
    vb, vn = base.get("versions") or {}, new.get("versions") or {}
    vrows = "".join(f"<tr><td>{e(k)}</td><td>{e(str(vb.get(k)))}</td><td>{e(str(vn.get(k)))}</td></tr>"
                    for k in ("runtime", "leia_plugin", "sr_tracker", "machine", "panel_id", "note")
                    if vb.get(k) is not None or vn.get(k) is not None or k in ("runtime", "leia_plugin", "sr_tracker"))
    notes = "".join(f"<li>{e(n)}</li>" for n in res["notes"])
    v_cls = {"WORSE": "bad", "NO REGRESSION": "ok"}.get(res["verdict"], "")
    page = (f'<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" '
            f'content="width=device-width,initial-scale=1"><title>{e(lab["title"])}</title>'
            f'<style>{series.CSS}</style></head><body><main><h1>{e(lab["h1"])}</h1>'
            f'<div class="card"><div class="big {v_cls}">{e(res["verdict"])}</div>'
            + (f'<p>Worse: {e(", ".join(res["worse"]))}.</p>' if res["worse"] else "")
            + (f'<ul class="note">{notes}</ul>' if notes else "")
            + f'</div><table><tr><th>measure</th><th class=num>{e(lab["before"])} ({base.get("n", 1)} run(s))</th>'
            f'<th class=num>{e(lab["after"])} ({new.get("n", 1)} run(s))</th><th class=num>change</th><th class=num>tolerance</th>'
            f'<th>verdict</th></tr>{rows}</table>'
            f'<h2>What made each</h2><table><tr><th></th><th>{e(lab["before"])} ({e(str(base.get("saved")))})</th>'
            f'<th>{e(lab["after"])}</th></tr>'
            f'{vrows}</table><p class="note">Values are the median over the runs on each side. The tolerance is the '
            f'larger of the repeatability rule (series.py) and the spread actually seen between runs on either side. '
            f'Built {e(res["created"])} by tools/weave_qa/baseline.py.</p></main></body></html>')
    p = os.path.join(out_dir, stem + ".html")
    with open(p, "w", encoding="utf-8") as f:
        f.write(page)
    return p


def compare_dir(name, path, runtime_json=None, limit=15.0, out=None, directory=None, runs=None):
    base = load(name, directory)
    new = collect(path, limit, runs)
    new["versions"] = versions(runtime_json)
    res = compare(base, new)
    page = write(out or path, res, base, new)
    return res, page


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("save")
    s.add_argument("name")
    s.add_argument("path")
    s.add_argument("--runtime-json")
    c = sub.add_parser("compare")
    c.add_argument("name")
    c.add_argument("path")
    c.add_argument("--out")
    c.add_argument("--runtime-json")
    sub.add_parser("list")
    a = ap.parse_args()
    if a.cmd == "save":
        try:
            print("saved", save(a.name, a.path, a.runtime_json))
        except (FileNotFoundError, ValueError) as e:
            print("not saved:", e)
            return 2
        return 0
    if a.cmd == "list":
        for p in sorted(glob.glob(os.path.join(DIR, "*.json"))):
            b = json.load(open(p))
            print(f"{b['name']}: {b['n']} run(s), saved {b['saved']}, {b.get('versions')}")
        return 0
    try:
        res, page = compare_dir(a.name, a.path, a.runtime_json, out=a.out)
    except (FileNotFoundError, ValueError) as e:
        print("could not compare:", e)
        return 2
    print(res["verdict"], "-", ", ".join(res["worse"] or res["missing"]))
    for n in res["notes"]:
        print(" -", n)
    print("wrote", page)
    return 1 if res["verdict"] == "WORSE" else 2 if res["verdict"] == "INCOMPLETE" else 0


if __name__ == "__main__":
    sys.exit(main())
