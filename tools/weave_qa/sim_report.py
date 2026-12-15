#!/usr/bin/env python3
# Copyright 2026, Leia Inc.
# SPDX-License-Identifier: BSL-1.0
"""Weave QA: one HTML page for a `sim.py selftest` run: every scenario and feature, what it
simulates, what the pipeline reported against the truth the video was rendered from.

  python sim_report.py <selftest out dir>            (reads <dir>/selftest.json)
  python sim_report.py <dir> --log <selftest log>    (an older run that wrote no selftest.json)

The pictures are rendered frames from the simulated camera (no real camera frames)."""
import argparse
import base64
import glob
import html
import json
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture  # noqa: E402

E = html.escape
CSS = """
.viz-root{color-scheme:light;--surface-1:#fff;--surface-2:#f6f6f6;--text-primary:#191919;--text-secondary:#666;
 --grid:#e4e4e4;--series-1:#257de0;--series-2:#f47230;--series-3:#00b894;--good:#0aac23;--critical:#dc3c3d}
@media (prefers-color-scheme:dark){:root:where(:not([data-theme="light"])) .viz-root{color-scheme:dark;
 --surface-1:#191919;--surface-2:#222;--text-primary:#efefef;--text-secondary:#9c9c9c;--grid:#333;
 --series-1:#338ced;--series-2:#e76624;--series-3:#00a888}}
:root[data-theme="dark"] .viz-root{color-scheme:dark;--surface-1:#191919;--surface-2:#222;--text-primary:#efefef;
 --text-secondary:#9c9c9c;--grid:#333;--series-1:#338ced;--series-2:#e76624;--series-3:#00a888}
body{margin:0;background:#fff}@media (prefers-color-scheme:dark){body{background:#191919}}
.viz-root{background:var(--surface-1);color:var(--text-primary);font:14px/1.45 system-ui,Segoe UI,sans-serif;
 padding:24px 32px;max-width:1180px;margin:auto}
h1{font-size:22px;margin:0 0 4px}h2{font-size:17px;margin:28px 0 6px}h3{font-size:14px;margin:14px 0 4px}
.sub,.about{color:var(--text-secondary)}
table{border-collapse:collapse;margin:6px 0}td,th{padding:4px 10px;border-bottom:1px solid var(--grid);
 text-align:left;vertical-align:top}th{color:var(--text-secondary);font-weight:600}
.num{text-align:right;font-variant-numeric:tabular-nums}
.ok{color:var(--good);font-weight:600}.bad{color:var(--critical);font-weight:600}
.card{background:var(--surface-2);border-radius:8px;padding:14px 18px;margin:14px 0}
.row{display:flex;gap:18px;flex-wrap:wrap;align-items:flex-start}
.thumb img{width:420px;border-radius:4px;display:block}.thumb div{color:var(--text-secondary);font-size:12px}
svg text{fill:var(--text-secondary);font-size:11px}
.legend span{display:inline-flex;align-items:center;gap:5px;margin-right:14px;color:var(--text-secondary);font-size:12px}
.legend i{display:inline-block;width:9px;height:9px;border-radius:50%}
code{font-size:12px}
"""

WHAT = {   # the feature each case exercises
    "good": "recorded sweep, PASS path", "bad-right": "recorded sweep, a bad zone found and placed",
    "lag": "recorded sweep, motion-dependent crosstalk", "flat": "2D-fallback detection",
    "swapped": "eye-swap detection", "still": "fixed positions (--positions)",
    "calib": "--calibrate (camera calibration on the panel)", "repeat": "--repeat N (repeatability)",
    "light-pair": "--light-pair (reflection correction)", "baseline": "--save-baseline / --baseline",
    "follows-face": "what a run shows when the tracker follows a face",
    "tracker-switch": "the real SR tracker's switch (LeiaSR's independent face / stereo-camera targets), --sim-switch",
    "light-on": "room light on", "light-off": "room light off",
}


def parse_log(path):
    """[(name, about, [(check, ok, text)])] from a selftest's printed output."""
    cases, cur = [], None
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        m = re.match(r"=== ([\w-]+): (.*)", line)
        if m:
            cur = {"name": m.group(1), "about": m.group(2), "checks": []}
            cases.append(cur)
            continue
        m = re.match(r"(PASS|FAIL) (.{20}) (.*)", line)
        if m and cur is not None and not line.startswith(("PASS " + cur["name"] + " (", "FAIL " + cur["name"] + " (")):
            cur["checks"].append([m.group(2).strip(), m.group(1) == "PASS", m.group(3)])
        elif re.match(r"(PASS|FAIL) [\w-]+: ", line) and cur is not None:     # "FAIL name: could not complete"
            cur["checks"].append([cur["name"], False, line.split(": ", 1)[1]])
    return cases


def thumb(video, at=None, ffmpeg=None, width=640):
    """A rendered frame of the simulated camera as a data: URI (None if it cannot)."""
    try:
        ff = capture.find_ffmpeg(ffmpeg)
        if at is None:
            tr = json.load(open(video + ".truth.json"))
            fr = tr.get("frames") or {}
            at = (fr["t"][len(fr["t"]) // 3] if fr.get("t") else 6.0)
        jpg = subprocess.run([ff, "-hide_banner", "-loglevel", "error", "-ss", f"{at:.2f}", "-i", video,
                              "-frames:v", "1", "-vf", f"scale={width}:-2", "-f", "image2", "-c:v", "mjpeg",
                              "-q:v", "4", "pipe:1"], capture_output=True, timeout=60).stdout
        return "data:image/jpeg;base64," + base64.b64encode(jpg).decode() if jpg else None
    except Exception:  # noqa: BLE001  a report without a picture is still a report
        return None


def _json(p):
    try:
        with open(p) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def sweep_report(run_dir):
    rep = _json(os.path.join(run_dir, "report.json")) or {}
    p = (rep.get("sweep") or {}).get("report")
    return rep, (_json(p) if p else None)


def chart(truth, sw, w=560, h=230):
    """Crosstalk against camera x: the truth per frame and what the pipeline measured per window."""
    fr = (truth or {}).get("frames") or {}
    wins = [x for x in (sw or {}).get("windows", []) if x.get("camera_mm")]
    if not fr.get("x") and not wins:
        return ""
    ys = list(fr.get("leak_pct", [])) + [v for x in wins for v in (x.get("L"), x.get("R")) if v is not None]
    ymax = max(10.0, min(60.0, (max(ys) if ys else 10) * 1.15))
    L, R, T, B = 44, 12, 10, 34
    X = lambda v: L + (v + 170) / 340 * (w - L - R)  # noqa: E731
    Y = lambda v: T + (1 - min(v, ymax) / ymax) * (h - T - B)  # noqa: E731
    g = [f'<svg width="{w}" height="{h}" role="img" aria-label="crosstalk against camera position">']
    step = 5 if ymax <= 25 else 10
    for k in range(0, int(ymax) + 1, step):
        g.append(f'<line x1="{L}" x2="{w - R}" y1="{Y(k):.1f}" y2="{Y(k):.1f}" stroke="var(--grid)"/>'
                 f'<text x="{L - 6}" y="{Y(k) + 4:.1f}" text-anchor="end">{k}</text>')
    for k in range(-150, 151, 50):
        g.append(f'<text x="{X(k):.1f}" y="{h - 16}" text-anchor="middle">{k:+d}</text>')
    g.append(f'<text x="{(L + w - R) / 2:.0f}" y="{h - 2}" text-anchor="middle">camera x (mm)</text>'
             f'<text x="{L - 6}" y="{h - 16}" text-anchor="end">%</text>')
    xs, ls = fr.get("x", []), fr.get("leak_pct", [])
    stride = max(1, len(xs) // 400)
    for i in range(0, len(xs), stride):
        g.append(f'<circle cx="{X(xs[i]):.1f}" cy="{Y(ls[i]):.1f}" r="1.6" fill="var(--series-1)" opacity=".35"/>')
    for x in wins:
        for lens, col, dx in (("L", "--series-2", -2.5), ("R", "--series-3", 2.5)):
            v = x.get(lens)
            if v is None:
                continue
            g.append(f'<circle cx="{X(x["camera_mm"][0]) + dx:.1f}" cy="{Y(v):.1f}" r="4" fill="var({col})" '
                     f'stroke="var(--surface-2)" stroke-width="2"><title>{lens} {v:.1f} % at x '
                     f'{x["camera_mm"][0]:+.0f} mm, t {x.get("t0", 0):.1f} s</title></circle>')
    g.append("</svg>")
    legend = ('<div class="legend"><span><i style="background:var(--series-1)"></i>truth (rendered leak, per '
              'frame)</span><span><i style="background:var(--series-2)"></i>measured, left lens</span>'
              '<span><i style="background:var(--series-3)"></i>measured, right lens</span>'
              + (f'<span>values above {ymax:.0f} % drawn at the top</span>' if ys and max(ys) > ymax else '')
              + '</div>')
    return legend + "".join(g)


def checks_table(checks):
    rows = "".join(f'<tr><td class="{"ok" if ok else "bad"}">{"✓ PASS" if ok else "✗ FAIL"}</td>'
                   f'<td>{E(n)}</td><td>{E(t)}</td></tr>' for n, ok, t in checks)
    return f'<table><tr><th></th><th>check</th><th>got (against the truth)</th></tr>{rows}</table>'


def facts(name, d):
    """Key numbers of a scenario run, as table rows."""
    rep, sw = sweep_report(d)
    out = []
    if sw and "error" not in sw:
        odd = sw.get("same_view_windows") or sw.get("swapped_windows")
        out += [("verdict", "PASSED" if rep.get("passed") else "FAILED"),
                ("worst", "not meaningful here: 2D or swapped windows" if odd else
                 f"L {sw['worst']['L']} %  R {sw['worst']['R']} % at x {sw['worst']['camera_mm'][0]:+.0f} mm"
                 if sw.get("worst", {}).get("camera_mm") else "-"),
                ("median", f"L {sw['median']['L']} %  R {sw['median']['R']} %"),
                ("windows used", f"{sw.get('windows_used')} of {len(sw.get('windows', []))}"),
                ("2D / swapped windows", f"{sw.get('same_view_windows')} / {sw.get('swapped_windows')}"),
                ("lens spacing", f"{sw.get('lens_separation_mm')} mm (true 64)"),
                ("camera x covered", f"{sw.get('covered_x_mm')} mm")]
    elif rep.get("positions"):
        for p in rep["positions"]:
            ct = p.get("crosstalk_pct") or {}
            out.append((p["name"], f"L {ct.get('L')} %  R {ct.get('R')} %"))
    cal = _json(os.path.join(d, "camera_calib.json"))
    if cal:
        out += [("lens spacing", f"{cal.get('baseline_mm')} mm (true 64)"),
                ("verdict", cal.get("verdict", cal.get("error", "")))]
        for k in ("rms_px", "frames_used", "views_used"):
            if k in cal:
                out.append((k.replace("_", " "), cal[k]))
    return out


def facts_table(rows):
    if not rows:
        return ""
    return "<table>" + "".join(f"<tr><th>{E(str(k))}</th><td>{E(str(v))}</td></tr>" for k, v in rows) + "</table>"


def feature_extra(name, d, ffmpeg):
    """HTML for a feature's own numbers and pictures."""
    out = []
    if name == "repeat":
        s = _json(os.path.join(d, "series.json")) or {}
        runs = sorted(glob.glob(os.path.join(d, "run_*")))
        rows = []
        for r in runs:
            rep, sw = sweep_report(r)
            tr = _json((glob.glob(os.path.join(r, "sim", "*.truth.json")) or [""])[0]) or {}
            if sw and "error" not in sw:
                rows.append(f'<tr><td>{os.path.basename(r)}</td><td class=num>{tr.get("scenario", {}).get("seed")}</td>'
                            f'<td class=num>{sw["median"]["L"]}</td><td class=num>{sw["median"]["R"]}</td>'
                            f'<td class=num>{max(sw["worst"]["L"], sw["worst"]["R"])}</td>'
                            f'<td class=num>{sw.get("lens_separation_mm")}</td>'
                            f'<td>{"PASSED" if rep.get("passed") else "FAILED"}</td></tr>')
        out.append(f'<h3>the {len(runs)} runs</h3><table><tr><th>run</th><th>noise seed</th><th>median L %</th>'
                   f'<th>median R %</th><th>worst %</th><th>lens spacing mm</th><th>verdict</th></tr>'
                   f'{"".join(rows)}</table>')
        if s:
            out.append(f'<p>series verdict: <b>{E(s.get("verdict", ""))}</b>'
                       + "".join(f"<br>· {E(x)}" for x in s.get("problems", []) + s.get("notes", [])) + "</p>")
    elif name == "light-pair":
        lp = _json(os.path.join(d, "light.json")) or {}
        if lp.get("lenses"):
            rows = "".join(
                f'<tr><td>{lens}</td><td class=num>{_n(m.get("off_raw"))}</td><td class=num>{_n(m.get("on_raw"))}</td>'
                f'<td class=num>{_n(m.get("on_raw_minus_ref"))}</td><td class=num>{_n(m.get("on_corrected_minus_ref"))}</td>'
                f'<td>{E(m.get("verdict", ""))}</td></tr>' for lens, m in lp["lenses"].items())
            out.append(f'<h3>light ON against the light-OFF reference</h3><p>black level ON/OFF ratio '
                       f'{_n((lp.get("black") or {}).get("ratio"))}</p><table><tr><th>lens</th><th>OFF raw %</th>'
                       f'<th>ON raw %</th><th>ON raw − OFF (pp)</th><th>ON corrected − OFF (pp)</th>'
                       f'<th>verdict</th></tr>{rows}</table>')
        pics = []
        for sub in ("light_on", "light_off"):
            v = glob.glob(os.path.join(d, sub, "sim", "*.mp4"))
            if v:
                pics.append((sub.replace("_", " "), thumb(v[0], ffmpeg=ffmpeg)))
        out.append(_thumbs(pics))
    elif name == "baseline":
        for sd in sorted(glob.glob(os.path.join(d, "*_*"))):
            for p in glob.glob(os.path.join(sd, "baseline_*.json")):
                c = (_json(p) or {}).get("comparison") or {}
                rows = "".join(f'<tr><td>{E(m.get("label", ""))}</td><td class=num>{E(_n(m.get("baseline")))}</td>'
                               f'<td class=num>{E(_n(m.get("new")))}</td><td class=num>{E(_n(m.get("tolerance")))}</td>'
                               f'<td class="{"bad" if m.get("verdict") == "WORSE" else ""}">{E(m.get("verdict", ""))}</td></tr>'
                               for m in c.get("measures", []))
                out.append(f'<h3>{E(os.path.basename(sd))} against the saved baseline: '
                           f'<span class="{"bad" if c.get("verdict") == "WORSE" else "ok"}">{E(c.get("verdict", ""))}</span>'
                           f'</h3><table><tr><th>measure</th><th>baseline</th><th>this run</th><th>tolerance</th>'
                           f'<th>verdict</th></tr>{rows}</table>')
    return "".join(out)


def _n(v, nd=2):
    """A number for a table: rounded, no float noise; anything else as text."""
    if isinstance(v, float):
        return f"{v:.{nd}f}".rstrip("0").rstrip(".") if abs(v) < 1e6 else f"{v:.3g}"
    return "-" if v is None else str(v)


def _thumbs(pics):
    pics = [(c, u) for c, u in pics if u]
    if not pics:
        return ""
    return '<div class="row">' + "".join(f'<div class="thumb"><img src="{u}" alt="{E(c)}"><div>{E(c)} '
                                         '(rendered frame, left | right lens)</div></div>' for c, u in pics) + "</div>"


def findings_html(findings):
    """[{title, found, fix}] -> a card (what the simulated runs turned up and what changed)."""
    if not findings:
        return ""
    rows = "".join(f'<tr><td><b>{E(f["title"])}</b></td><td>{E(f["found"])}</td><td>{E(f["fix"])}</td></tr>'
                   for f in findings)
    return (f'<h2>Found by the simulated runs, and fixed</h2><table><tr><th>issue</th><th>what the run showed</th>'
            f'<th>change</th></tr>{rows}</table>')


def write(root, cases, out=None, ffmpeg=None, commit=None, findings=None):
    n_ok = sum(1 for c in cases if c["checks"] and all(ok for _, ok, _ in c["checks"]))
    n_chk = sum(len(c["checks"]) for c in cases)
    n_chk_ok = sum(ok for c in cases for _, ok, _ in c["checks"])
    summary = "".join(
        f'<tr><td><a href="#{E(c["name"])}">{E(c["name"])}</a></td><td>{E(WHAT.get(c["name"], ""))}</td>'
        f'<td>{E(c["about"])}</td><td class=num>{sum(ok for _, ok, _ in c["checks"])}/{len(c["checks"])}</td>'
        f'<td class="{"ok" if c["checks"] and all(ok for _, ok, _ in c["checks"]) else "bad"}">'
        f'{"✓ PASS" if c["checks"] and all(ok for _, ok, _ in c["checks"]) else "✗ FAIL"}</td></tr>' for c in cases)
    body = []
    for c in cases:
        d = os.path.join(root, c["name"])
        vids = sorted(glob.glob(os.path.join(d, "sim", "*.mp4")))
        truth = _json(vids[0] + ".truth.json") if vids else None
        _, sw = sweep_report(d)
        pics = _thumbs([(c["name"], thumb(vids[0], ffmpeg=ffmpeg))]) if vids else ""
        good = c["checks"] and all(ok for _, ok, _ in c["checks"])
        body.append(
            f'<div class="card" id="{E(c["name"])}"><h2>{E(c["name"])} '
            f'<span class="{"ok" if good else "bad"}">{"✓ PASS" if good else "✗ FAIL"}</span></h2>'
            f'<div class="about">{E(c["about"])} · exercises: {E(WHAT.get(c["name"], ""))}</div>'
            f'{checks_table(c["checks"])}'
            f'<div class="row"><div>{facts_table(facts(c["name"], d))}</div><div>{chart(truth, sw)}</div></div>'
            f'{pics}{feature_extra(c["name"], d, ffmpeg)}</div>')
    page = (f'<!DOCTYPE html><html><head><meta charset="utf-8">'
            '<meta name="viewport" content="width=device-width, initial-scale=1">'
            '<title>Weave QA: simulated-camera test</title>'
            '<meta name="claude:search" content="A test report for a 3D-display weave QA tool run on a simulated '
            'stereo camera. A summary table of test cases with pass/fail, then one card per case with its checks '
            'against the known truth, key numbers, a crosstalk chart and a rendered frame. Also called a '
            'self-test report or simulation test results.">'
            f'<style>{CSS}</style></head><body><div class="viz-root">'
            f'<h1>Weave QA — every feature on a simulated camera</h1>'
            f'<div class="sub">{time.strftime("%Y-%m-%d %H:%M")}{" · " + E(commit) if commit else ""} · '
            f'{n_ok} of {len(cases)} cases pass · {n_chk_ok} of {n_chk} checks</div>'
            '<p>No hardware: <code>sim.py</code> renders what the SpatialLabs Eyes would see (both lenses, '
            'side by side, 3840×2160 MJPEG at 30 fps) for a known camera path and a known weave — crosstalk, '
            'lag, 2D fallback, swapped eyes, room light, the calibration board — and writes the truth it was '
            'rendered from. <code>weave_qa.py --sim</code> plays that video as the camera through the real '
            'pipeline (capture, tracking, analysis, the run\'s verdict); <code>sim.py check</code> compares what '
            'it reported with the truth. Pictures here are rendered frames, not camera frames.</p>'
            f'<table><tr><th>case</th><th>exercises</th><th>what is simulated</th><th>checks</th><th></th></tr>'
            f'{summary}</table>{findings_html(findings)}{"".join(body)}</div></body></html>')
    out = out or os.path.join(root, "selftest.html")
    with open(out, "w", encoding="utf-8") as f:
        f.write(page)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("root")
    ap.add_argument("--log")
    ap.add_argument("--out")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--commit")
    ap.add_argument("--findings", help="a JSON list of {title, found, fix}")
    a = ap.parse_args()
    cases = parse_log(a.log) if a.log else (_json(os.path.join(a.root, "selftest.json")) or {}).get("cases", [])
    if not cases:
        sys.exit("no cases: give --log, or a selftest folder with selftest.json")
    print(write(a.root, cases, a.out, a.ffmpeg, a.commit, _json(a.findings) if a.findings else None))


if __name__ == "__main__":
    main()
