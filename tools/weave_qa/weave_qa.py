#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA: is the 3D weave correct, as a viewer's two eyes would see it?

A stereo camera (Acer SpatialLabs Eyes) stands in for the viewer. The run:
  1. makes the A/B test patterns (pattern.py);
  2. points Leia SR's eye tracker at the camera's lenses instead of a face
     (leiasr_target.py: an ini edit with a deadline, no admin; restored at the end);
  3. shows the patterns full screen through DisplayXR (cube_handle_d3d11_win with
     DISPLAYXR_WEAVE_PATTERN);
  4. at each camera position (positioner.py: none, manual, sim or a GRBL rail/gantry):
     moves the camera, waits for the tracker to settle, captures, and measures crosstalk
     and eye order per lens (analyse.py);
  5. writes report.json and exits 0 (pass), 1 (fail) or 2 (could not run).

Sweep mode (--sweep [SECONDS], 4 by default: one pass right, one back) replaces step 4: it records while someone
moves the camera by hand, following beeps (high = move right, low = move left, every 2 s);
two beeps = stop. The patterns swap 4 times a second; sweep.py reads crosstalk per 0.5 s
window and where the camera was from the markers; report.json + sweep.png show crosstalk
by position.

    python weave_qa.py --sweep          (4 s)

    python weave_qa.py --app <cube_handle_d3d11_win.exe> --ffmpeg <ffmpeg.exe>
    python weave_qa.py --positioner grbl:COM5 --grbl-axes x=X --grbl-origin x=0 \
                       --positions "x=-150;x=0;x=150"
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import analyse  # noqa: E402
import capture  # noqa: E402
import pattern  # noqa: E402
import sweep  # noqa: E402
from leiasr_target import StereoCameraTarget, TargetError  # noqa: E402
from positioner import open_positioner  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
DEFAULT_APP = os.path.join(REPO, "test_apps", "build", "bin", "cube_handle_d3d11_win.exe")


def parse_axes(text):
    """'x=X,z=Y' -> {'x': 'X', 'z': 'Y'};  'x=0,z=600' -> {'x': 0.0, 'z': 600.0} (numbers)."""
    out = {}
    for part in filter(None, (text or "").split(",")):
        k, _, v = part.partition("=")
        try:
            out[k.strip()] = float(v)
        except ValueError:
            out[k.strip()] = v.strip()
    return out


def parse_positions(text):
    """'x=-150;x=0,z=600' -> [{'x': -150.0}, {'x': 0.0, 'z': 600.0}]; a .json file of the same;
    empty -> one position: wherever the camera is."""
    if not text:
        return [{}]
    if text.endswith(".json") and os.path.isfile(text):
        with open(text) as f:
            return json.load(f)
    return [{k: float(v) for k, v in parse_axes(p).items()} for p in text.split(";")]


def judge(rep, max_crosstalk):
    """-> (passed, reason) for one position's analysis report."""
    if "error" in rep:
        return False, rep["error"]
    worst = max(rep["lenses"][l]["crosstalk_pct"] for l in "LR")
    if rep["eye_order"] != "ok":
        return False, f"{rep['verdict']} (crosstalk {worst:.0f} %)"
    if worst > max_crosstalk:
        return False, f"crosstalk {worst:.1f} % > {max_crosstalk:.1f} %"
    return True, f"crosstalk L {rep['lenses']['L']['crosstalk_pct']} % R {rep['lenses']['R']['crosstalk_pct']} %"


def launch_app(app, patterns, runtime_json, period_ms, log):
    env = dict(os.environ)
    env["DISPLAYXR_WEAVE_PATTERN"] = ";".join(patterns)
    env["DISPLAYXR_WEAVE_PATTERN_PERIOD_MS"] = str(period_ms)
    if runtime_json:
        env["XR_RUNTIME_JSON"] = runtime_json
    log(f"starting {os.path.basename(app)}")
    si = None
    if os.name == "nt":
        import winplace
        si = winplace.primary_startupinfo()
    proc = subprocess.Popen([app], env=env, cwd=os.path.dirname(app), startupinfo=si)
    return proc


def beep(times=1):
    try:
        import winsound
        for _ in range(times):
            winsound.Beep(1200, 250)
            time.sleep(0.1)
    except Exception:  # noqa: BLE001  no sound is fine
        print("", end="", flush=True)


def pace(seconds, pass_s, stop):
    """Direction cues during a sweep: a high beep = move right, a low beep = move left,
    alternating every pass_s seconds."""
    try:
        import winsound
    except ImportError:
        return
    t0, i = time.time(), 0
    while not stop.is_set() and time.time() - t0 < seconds - 0.3:
        winsound.Beep(1500 if i % 2 == 0 else 600, 180)
        i += 1
        end = t0 + seconds - 0.3
        stop.wait(max(0.0, min(t0 + i * pass_s, end) - time.time()))


def run_sweep(a, out, report, log, release):
    """Record while the camera is moved by hand, then analyse by time window.
    release() gives the panel and the tracker back as soon as the recording ends."""
    d = os.path.join(out, "sweep")
    log(f"SWEEP: start at the left, about 50-60 cm from the screen. High beep = move right, low beep = "
        f"move left ({a.pass_s:.0f} s a pass, {a.sweep:.0f} s). Two beeps = stop.")
    time.sleep(a.settle_s)
    log("RECORDING")
    import threading
    stop = threading.Event()
    cues = threading.Thread(target=pace, args=(a.sweep, a.pass_s, stop), daemon=True)
    cues.start()
    try:
        n = capture.capture(d, a.sweep, camera=a.camera, ffmpeg=a.ffmpeg, fps=a.sweep_fps, ext="jpg")
    finally:
        stop.set()
        cues.join(2)
    time.sleep(0.2)
    beep(2)
    release()
    log(f"recorded {n} frames; analysing (about {max(10, n // 3)} s)")
    rep = sweep.analyse_sweep(d, fps=a.sweep_fps, window_s=a.window_s, panel_mm=a.panel_mm, log=log)
    ok, why = sweep.judge(rep, a.max_crosstalk)
    rep["passed"], rep["summary"] = ok, why
    with open(os.path.join(d, "sweep_report.json"), "w") as f:
        json.dump(rep, f, indent=2)
    chart = sweep.plot(rep, os.path.join(d, "sweep.png"), a.max_crosstalk)
    log(f"{'PASS' if ok else 'FAIL'} sweep: {why}")
    report["sweep"] = {"passed": ok, "summary": why, "report": os.path.join(d, "sweep_report.json"),
                       "chart": chart, "frames": n}
    return ok


def run(a, log=print):
    out = a.out or os.path.join(tempfile.gettempdir(), "weave_qa", time.strftime("%Y%m%d_%H%M%S"))
    os.makedirs(out, exist_ok=True)
    pattern.set_levels(a.levels)
    patterns = pattern.write_patterns(os.path.join(out, "patterns"), a.levels)
    positions = parse_positions(a.positions)
    report = {"started": time.strftime("%Y-%m-%d %H:%M:%S"), "out": out, "levels": a.levels,
              "max_crosstalk_pct": a.max_crosstalk, "positions": []}
    if not os.path.isfile(a.app):
        raise FileNotFoundError(f"test app not found: {a.app} (build it: scripts\\build_windows.bat test-apps)")
    capture.find_ffmpeg(a.ffmpeg)

    pos = open_positioner(a.positioner, log=log, **({"axes": parse_axes(a.grbl_axes) or None,
                                                       "origin": parse_axes(a.grbl_origin) or None}
                                                      if a.positioner.startswith("grbl") else {}))
    app = None
    target = None
    try:
        if a.home:
            pos.home()
        if not a.no_switch:
            target = StereoCameraTarget(minutes=a.minutes, log=log)
            target.__enter__()
        period = a.period_ms or (250 if (a.sweep or a.live) else 3000)
        app = launch_app(a.app, patterns, a.runtime_json, period, log)
        time.sleep(a.app_start_s if a.app_start_s is not None else (5.0 if (a.sweep or a.live) else 8.0))
        if app.poll() is not None:
            raise RuntimeError(f"the test app exited at start (code {app.returncode}); see its log in "
                               "%LOCALAPPDATA%\\DisplayXR")
        if a.live:
            import live
            log(f"LIVE for {a.live:.0f} s: move the camera slowly in front of the screen; "
                "every line is the last half second (analysis on the NVIDIA GPU)")
            rep = live.run(live.camera_frames(a.camera, a.ffmpeg, a.live), a.sweep_fps, a.window_s,
                           os.path.join(out, "live"), a.panel_mm, a.max_crosstalk, sweep.SQUEEZE, 2500.0)
            report["sweep"] = {"passed": bool(rep.get("passed")), "summary": rep.get("summary", rep.get("error")),
                               "report": os.path.join(out, "live", "sweep_report.json"),
                               "frames": rep.get("live", {}).get("frames_in"), "live": rep.get("live")}
            positions = []
        if a.sweep and not a.live:
            def release():
                nonlocal app, target
                if app.poll() is not None:
                    raise RuntimeError(f"the test app exited during the recording (code {app.returncode})")
                app.terminate()
                app = None
                if target is not None:
                    target.__exit__(None, None, None)
                    target = None
            run_sweep(a, out, report, log, release)
            positions = []
        for i, where in enumerate(positions):
            name = f"pos{i + 1}_" + ("_".join(f"{k}{v:+.0f}" for k, v in where.items()) or "here")
            log(f"--- {name}")
            pos.move_to(**where)
            time.sleep(a.settle_s)               # the tracker re-finds the lenses and the weave follows
            d = os.path.join(out, name)
            n = capture.capture(d, a.seconds, camera=a.camera, ffmpeg=a.ffmpeg)
            rep = analyse.analyse(d)
            analyse.write_report(d, rep)
            ok, why = judge(rep, a.max_crosstalk)
            log(f"{'PASS' if ok else 'FAIL'} {name}: {why} ({n} frames)")
            report["positions"].append({"name": name, "where_mm": where, "passed": ok, "summary": why,
                                        "eye_order": rep.get("eye_order"), "verdict": rep.get("verdict"),
                                        "self_check_ok": rep.get("self_check_ok"),
                                        "crosstalk_pct": {l: rep.get("lenses", {}).get(l, {}).get("crosstalk_pct")
                                                          for l in "LR"},
                                        "by_colour": {l: rep.get("lenses", {}).get(l, {}).get("by_colour")
                                                      for l in "LR"}})
            if app.poll() is not None:
                raise RuntimeError(f"the test app exited during the run (code {app.returncode})")
    finally:
        if app is not None and app.poll() is None:
            app.terminate()
            try:
                app.wait(10)
            except subprocess.TimeoutExpired:
                app.kill()
        if target is not None:
            target.__exit__(None, None, None)
        pos.close()
    report["passed"] = (report["sweep"]["passed"] if "sweep" in report else
                        bool(report["positions"]) and all(p["passed"] for p in report["positions"]))
    with open(os.path.join(out, "report.json"), "w") as f:
        json.dump(report, f, indent=2)
    log(f"{'PASSED' if report['passed'] else 'FAILED'}: {os.path.join(out, 'report.json')}")
    return report


def main():
    ap = argparse.ArgumentParser(description="Weave QA: crosstalk and eye order through a stereo camera.")
    ap.add_argument("--app", default=DEFAULT_APP, help="cube_handle_d3d11_win.exe (pattern mode)")
    ap.add_argument("--runtime-json", help="XR_RUNTIME_JSON for the app (default: the active runtime)")
    ap.add_argument("--ffmpeg", help="ffmpeg.exe (default: WEAVE_QA_FFMPEG or PATH)")
    ap.add_argument("--camera", default="SpatialLabs Eyes", help="DirectShow name of the stereo camera")
    ap.add_argument("--out", help="output folder (default: %%TEMP%%\\weave_qa\\<time>)")
    ap.add_argument("--levels", choices=sorted(pattern.LEVELS), default="dim")
    ap.add_argument("--positions", help="'x=-150;x=0;x=150' (display mm) or a .json list; default: one, as is")
    ap.add_argument("--positioner", default="none", help="none | manual | sim | grbl:<port>")
    ap.add_argument("--grbl-axes", default="x=X", help="display axis -> GRBL axis, e.g. x=X,z=Y")
    ap.add_argument("--grbl-origin", default="", help="display position (mm) of machine zero, e.g. x=0,z=600")
    ap.add_argument("--home", action="store_true", help="home the positioner first ($H on GRBL)")
    ap.add_argument("--seconds", type=float, default=8.0, help="capture per position")
    ap.add_argument("--period-ms", type=int, help="how long A and B are each shown (3000; 250 with --sweep)")
    ap.add_argument("--sweep", type=float, nargs="?", const=4.0, default=0, metavar="SECONDS",
                    help="record while the camera is moved by hand (default 4 s: one pass right, one back)")
    ap.add_argument("--live", type=float, default=0, metavar="SECONDS",
                    help="analyse live from the camera for this long (needs an NVIDIA GPU; see live.py)")
    ap.add_argument("--sweep-fps", type=float, default=30.0, help="frames per second kept in a sweep (the camera gives 30)")
    ap.add_argument("--pass-s", type=float, default=2.0, help="sweep: seconds per left-right pass (beep cues)")
    ap.add_argument("--window-s", type=float, default=0.5, help="sweep: crosstalk per window of this length")
    ap.add_argument("--panel-mm", default="344.2x193.6", help="panel width x height (mm), for camera positions")
    ap.add_argument("--settle-s", type=float, help="wait after each move before capturing (4; 2 with --sweep)")
    ap.add_argument("--app-start-s", type=float)
    ap.add_argument("--minutes", type=float, default=10.0, help="tracking_target_until: fall back to faces after")
    ap.add_argument("--max-crosstalk", type=float, default=15.0, help="fail above this, per lens (%%)")
    ap.add_argument("--no-switch", action="store_true", help="leave the tracker's target alone")
    a = ap.parse_args()
    a.panel_mm = tuple(float(v) for v in a.panel_mm.lower().split("x"))
    if a.settle_s is None:
        a.settle_s = 2.0 if a.sweep else 4.0
    try:
        report = run(a)
    except (TargetError, RuntimeError, FileNotFoundError, ValueError) as e:
        print(f"ERROR: {e}", file=sys.stderr)
        sys.exit(2)
    sys.exit(0 if report["passed"] else 1)


if __name__ == "__main__":
    main()
