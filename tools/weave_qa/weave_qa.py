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
import glob
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import analyse  # noqa: E402
import capture  # noqa: E402
import proc  # noqa: E402
import run_dirs  # noqa: E402
import pattern  # noqa: E402
import preflight  # noqa: E402
from preflight import CannotRun  # noqa: E402
import sweep  # noqa: E402
from leiasr_target import StereoCameraTarget, TargetError  # noqa: E402
from positioner import open_positioner  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
DEFAULT_APP_DIR = os.path.join(REPO, "test_apps", "build", "bin")
# Test targets: the same patterns through each app path. A problem on one path only is in that
# path's code, not in the weave or the tracker. -> (label, exe, extra environment)
TARGETS = {
    "d3d11": ("D3D11 in-process", "cube_handle_d3d11_win.exe", {}),
    "d3d12": ("D3D12 in-process", "cube_handle_d3d12_win.exe", {}),
    "vk": ("Vulkan in-process", "cube_handle_vk_win.exe", {}),
    # the D3D11 app as a service client: needs displayxr-service running, same version as the runtime
    "d3d11-ipc": ("D3D11 via service (IPC)", "cube_handle_d3d11_win.exe", {"XRT_FORCE_MODE": "ipc"}),
}


def resolve_app(a):
    """-> (exe path, target label, extra env) for --target / --app / --app-dir."""
    label, exe, env = TARGETS[a.target]
    if a.app:
        return a.app, label, env
    d = a.app_dir or os.environ.get("WEAVE_QA_APP_DIR") or DEFAULT_APP_DIR
    path = os.path.join(d, exe)
    if not os.path.isfile(path):                  # one build folder per app (e.g. _bld\cube_vk)
        found = sorted(glob.glob(os.path.join(d, "*", exe)))
        path = found[0] if found else path
    return path, label, env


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
    out = []
    for p in text.split(";"):
        axes = parse_axes(p)
        bad = [k for k, v in axes.items() if not isinstance(v, float) or k not in ("x", "y", "z")]
        if bad or not axes:
            raise ValueError(f"--positions: {p!r} is not like 'x=-150' or 'x=0,z=600' (axes x, y, z in mm)")
        out.append(axes)
    return out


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


CAMERA_FPS = 30.0      # what live.camera_frames asks the camera for (capture.camera_input's default)


def launch_app(app, patterns, runtime_json, period_ms, log, extra_env=None):
    env = dict(os.environ)
    env.update(extra_env or {})
    env["DISPLAYXR_WEAVE_PATTERN"] = ";".join(patterns)
    env["DISPLAYXR_WEAVE_PATTERN_PERIOD_MS"] = str(period_ms)
    if runtime_json:
        env["XR_RUNTIME_JSON"] = os.path.abspath(runtime_json)   # the app's cwd is its own folder
    log(f"starting {os.path.basename(app)}")
    si = None
    if os.name == "nt":
        import winplace
        si = winplace.primary_startupinfo()
    proc = subprocess.Popen([app], env=env, cwd=os.path.dirname(app), startupinfo=si)
    return proc


SILENT = False          # --sim: no beeps, no speech


class SimApp:
    """--sim: stands in for the pattern app's process (the simulated camera already shows it)."""
    returncode = None

    def poll(self):
        return None

    def terminate(self):
        pass

    def kill(self):
        pass

    def wait(self, *_):
        return 0


def apply_sim(a, out, seconds, log):
    """--sim: the camera becomes a rendered video (sim.py); no app, no tracker switch, no sound.
    -> the video, or None without --sim."""
    global SILENT
    if not getattr(a, "sim", None):
        return None
    import sim
    SILENT = True
    # --sim-switch: still switch the installed tracker around the simulated capture (tests the
    # run's tracker path, e.g. a new LeiaSR build, without a camera); its pixels do not matter here
    a.no_switch, a.no_speak = not getattr(a, "sim_switch", False), True
    a.app_start_s = 0.0
    a.settle_s = min(a.settle_s or 0.5, 0.5)
    if a.positioner not in ("none", "sim"):
        # hardware-free means it: a GRBL rig must not be opened, unlocked, homed or moved
        log(f"--sim: positioner {a.positioner} replaced by the simulated one")
        a.positioner = "sim"
    a.camera = sim.render_for_run(a.sim, out, seconds, ffmpeg=a.ffmpeg, log=log,
                                  seed=getattr(a, "sim_seed", None), z_mm=getattr(a, "sim_z_mm", None))
    pos = "simulated positioner" if a.positioner == "sim" else "no positioner"
    log(f"SIMULATED camera: {a.camera} (no app, {pos}, "
        + ("the installed tracker IS switched: --sim-switch)" if not a.no_switch else "no tracker switch)"))
    return a.camera


def beep(times=1):
    if SILENT:
        return
    try:
        import winsound
        for _ in range(times):
            winsound.Beep(1200, 250)
            time.sleep(0.1)
    except Exception:  # noqa: BLE001  no sound is fine
        print("", end="", flush=True)


def pace(seconds, pass_s, stop, spk=None):
    """Direction cues during a sweep, every pass_s seconds, alternating: spoken ("right" /
    "left", then "stop") with spk (a guide.Speaker, started and warmed up by the caller: a cold
    voice takes seconds to load, and the first cue it misses is the "right" that starts the run),
    or without one a high beep = right, a low beep = left."""
    if SILENT:
        return
    if spk is None:
        try:
            import winsound
        except ImportError:
            return
    t0, i = time.time(), 0
    try:
        while not stop.is_set() and time.time() - t0 < seconds - 0.3:
            if spk:
                spk.say("Right" if i % 2 == 0 else "Left")
            else:
                winsound.Beep(1500 if i % 2 == 0 else 600, 180)
            i += 1
            end = t0 + seconds - 0.3
            stop.wait(max(0.0, min(t0 + i * pass_s, end) - time.time()))
        if spk:
            spk.say("Stop")
            time.sleep(0.8)
    finally:
        pass


def speak_until_heard(spk, words, timeout_s=15.0):
    """Say words and return once the voice has finished them (so the next cue is not queued behind
    a voice still loading, which cancels it). Falls back to a fixed wait without a done signal."""
    if hasattr(spk, "say_and_wait"):
        spk.say_and_wait(words, timeout_s)
    else:
        spk.say(words)
        time.sleep(3.0)


def filters_of(a):
    """The optional analysis filters asked for (None = off, the default)."""
    if a.reject_blur is None and not a.mask_reflections:
        return None
    return {"reject_blur": a.reject_blur, "mask_reflections": a.mask_reflections}


def run_sweep(a, out, report, log, release):
    """Record while the camera is moved by hand, then analyse by time window.
    release() gives the panel and the tracker back as soon as the recording ends."""
    d = os.path.join(out, "sweep")
    cue = ("a voice says right / left, then stop" if not a.beep_cues else
           "high beep = move right, low beep = move left, two beeps = stop")
    where = f"{a.target_cm:g} cm" if getattr(a, "target_cm", None) else "50-60 cm"   # --distances-cm sets it
    log(f"SWEEP: start at the left, about {where} from the screen; {cue} ({a.pass_s:.0f} s a pass, "
        f"{a.sweep:.0f} s).")
    spk = None
    if not a.beep_cues and not SILENT:
        import guide
        spk = guide.Speaker()                 # loads while the panel settles
        if not spk.p:
            spk = None
    t_settle = time.time()
    if spk:
        speak_until_heard(spk, "Hold still at the left.")
    time.sleep(max(0.0, a.settle_s - (time.time() - t_settle)))
    log("RECORDING")
    import threading
    stop = threading.Event()
    cues = threading.Thread(target=pace, args=(a.sweep, a.pass_s, stop, spk), daemon=True)
    cues.start()
    try:
        n = capture.capture(d, a.sweep, camera=a.camera, ffmpeg=a.ffmpeg, fps=a.sweep_fps, ext="jpg")
    finally:
        stop.set()
        cues.join(2)
        if spk:
            spk.close()
    time.sleep(0.2)
    beep(2)
    release()
    log(f"recorded {n} frames; analysing (about {max(10, n // 3)} s)")
    rep = sweep.analyse_sweep(d, fps=a.sweep_fps, window_s=a.window_s, panel_mm=a.panel_mm, log=log,
                              filters=filters_of(a))
    log(sweep.filters_text(rep.get("filters")))
    ok, why = sweep.judge(rep, a.max_crosstalk)
    rep["passed"], rep["summary"] = ok, why
    with open(os.path.join(d, "sweep_report.json"), "w") as f:
        json.dump(rep, f, indent=2)
    chart = sweep.plot(rep, os.path.join(d, "sweep.png"), a.max_crosstalk)
    try:                                               # the raw numbers as CSV (export.py)
        import export
        export.write_all(rep, d, limit=a.max_crosstalk)
    except Exception as e:  # noqa: BLE001
        log(f"CSV export skipped: {e}")
    log(f"{'PASS' if ok else 'FAIL'} sweep: {why}")
    report["sweep"] = {"passed": ok, "summary": why, "report": os.path.join(d, "sweep_report.json"),
                       "chart": chart, "frames": n, "incomplete": rep.get("incomplete")}
    return ok


def use_calibration(a, log):
    """Loads the camera calibration for this run's positions (sweep.CALIB). -> its summary or None."""
    import calib
    if getattr(a, "no_calib", False):
        sweep.set_calibration(None)
        log("camera calibration: off (--no-calib): positions use a focal length estimated per run")
        return None
    path = a.calib or calib.DEFAULT_PATH
    cal = calib.load(path)
    sweep.set_calibration(cal)
    if cal is None:
        log(f"camera calibration: none at {path} (run --calibrate once): positions use a focal length "
            "estimated per run, and distances can be off by tens of percent")
        return None
    log(f"camera calibration: {path} ({cal.get('created')}, lens spacing {cal['baseline_mm']} mm)")
    age = calib_age_days(cal)
    if age is None or age > CALIB_OLD_DAYS:
        # not refused: the sweep's lens-spacing check stops a calibration that no longer fits
        log(f"WARNING: camera calibration is {'of unknown age' if age is None else f'{age:.0f} days old'}: "
            "recalibrate (--calibrate) if the camera or its mount changed")
    return {"path": cal["path"], "created": cal.get("created"), "baseline_mm": cal["baseline_mm"], "age_days": age}


CALIB_OLD_DAYS = 30


def calib_age_days(cal, now=None):
    """Days since the calibration was made, or None when it carries no readable date."""
    try:
        made = time.mktime(time.strptime(cal.get("created") or "", "%Y-%m-%d %H:%M:%S"))
    except (TypeError, ValueError):
        return None
    return ((now or time.time()) - made) / 86400.0


def run_calibrate(a, log=print):
    """Shows the calibration board, records while the camera is held at the cued poses, fits the
    lenses and saves the calibration (calib.py)."""
    import threading
    import calib
    import guide
    # Absolute, as in run(): the app reads the board from its own folder as cwd.
    out = os.path.abspath(a.out or new_run_dir("calib_"))
    os.makedirs(out, exist_ok=True)
    board = calib.write_board(os.path.join(out, "board.png"))
    app_path, target_label, target_env = resolve_app(a)
    seconds = a.calibrate or len(calib.POSES) * calib.POSE_S
    sim_video = apply_sim(a, out, seconds, log)
    if sim_video:
        # never over the real calibration: the simulated lenses are not this box's camera
        a.calib = os.path.join(out, "saved_camera_calib.json")
    elif not os.path.isfile(app_path):
        raise FileNotFoundError(f"test app not found: {app_path}")
    capture.find_ffmpeg(a.ffmpeg)
    d = os.path.join(out, "frames")
    app = SimApp() if sim_video else launch_app(app_path, [board], a.runtime_json, 60000, log, target_env)
    spk = guide.Speaker() if not a.no_speak else None
    stop = threading.Event()

    def cues():
        per = seconds / len(calib.POSES)
        for i, words in enumerate(calib.POSES):
            if stop.is_set():
                return
            log(f"  pose {i + 1}/{len(calib.POSES)}: {words}")
            if spk:
                spk.say(words)
            beep(1)
            stop.wait(per)

    try:
        time.sleep(a.app_start_s if a.app_start_s is not None else 5.0)
        if app.poll() is not None:
            raise RuntimeError(f"the test app exited at start (code {app.returncode})")
        log(f"CALIBRATION: the board is up. Follow the cues, holding the camera still about 2 s at each "
            f"({seconds:.0f} s). The whole board should stay in both lenses' pictures.")
        th = threading.Thread(target=cues, daemon=True)
        th.start()
        n = capture.capture(d, seconds, camera=a.camera, ffmpeg=a.ffmpeg, fps=a.sweep_fps, ext="jpg")
        stop.set()
        beep(2)
        if spk:
            spk.say("Done. Calculating.")
    finally:
        stop.set()
        if app.poll() is None:
            app.terminate()
        if spk:
            spk.close()
    log(f"recorded {n} frames")
    res = calib.calibrate_dir(d, a.panel_mm, sweep.SQUEEZE, log=log)
    with open(os.path.join(out, "camera_calib.json"), "w") as f:
        json.dump(res, f, indent=2)
    if "error" in res:
        log(f"CALIBRATION FAILED: {res['error']}")
        return False
    log(res["verdict"])
    if res["problems"]:
        log(f"not saved; this attempt is in {out}")
        return False
    log(f"saved {calib.save(res, a.calib or calib.DEFAULT_PATH)} (used by every run from now on)")
    return True


def new_run_dir(prefix=""):
    """A new folder under %TEMP%/weave_qa named <prefix><date>_<time>, made here so two runs started in
    the same second cannot share it: the second gets _2, the next _3. -> the path."""
    base = os.path.join(run_dirs.root(), prefix + time.strftime("%Y%m%d_%H%M%S"))
    os.makedirs(os.path.dirname(base), exist_ok=True)
    for k in range(1, 1000):
        path = base if k == 1 else f"{base}_{k}"
        try:
            os.mkdir(path)                   # atomic: exactly one process creates each name
            run_dirs.hold(path)              # in use until this process exits: the clean-up skips it
            return path
        except FileExistsError:
            continue
    raise RuntimeError(f"no free run folder next to {base}")


def run_repeat(a, log=print):
    """--repeat N: the same sweep (or live run) N times into one series folder, then series.py's
    repeatability page. -> the series summary."""
    import copy
    import series
    root = a.out or new_run_dir("series_")
    os.makedirs(root, exist_ok=True)
    spk = None
    if not (a.no_speak or getattr(a, "sim", None)):
        import guide
        spk = guide.Speaker()
    runs = []
    stopped = None
    dirs = [os.path.join(root, f"run_{k:02d}") for k in range(1, a.repeat + 1)]
    t0 = time.time()
    try:
        for k in range(1, a.repeat + 1):
            gap = 0 if getattr(a, "sim", None) else a.repeat_gap
            words = (f"Run {k} of {a.repeat}. Same distance as before. Starting in {gap:.0f} seconds."
                     if k > 1 and gap else f"Run {k} of {a.repeat}. Starting.")
            log(f"=== {words}")
            if spk:
                spk.say(words)
            if k > 1 and gap:
                time.sleep(gap)
            b = copy.copy(a)
            b.out = dirs[k - 1]
            if k > 1:
                b.preflight = "quick"                  # the camera and SR again: they die mid-series
            if getattr(a, "sim", None):
                b.sim_seed = 100 + k                   # the same scenario, its own camera noise
            try:
                runs.append(run(b, log))
            except CannotRun as e:                     # the camera, SR or the room: every later run would
                stopped = e                            # fail the same way, so the series stops here
                log(f"series stopped at run {k} of {a.repeat}: {e.reason}")
                break
            except (TargetError, RuntimeError) as e:
                log(f"run {k} could not run: {e}")
        if spk:
            spk.say("Series stopped." if stopped else "All runs done.")
    finally:
        if spk:
            spk.close()
    # Only this invocation's runs, and every one of them: a run that failed is kept as could-not-
    # measure, and a reused --out cannot lend an earlier run's report (Copilot on #2987).
    summ = series.summarise(series.load_runs(dirs, since=t0, keep_missing=True), a.max_crosstalk)
    if stopped:
        done = sum(1 for d in dirs if series.sweep_report_of(d, t0) is not None)
        summ["problems"].insert(0, f"series stopped after {done} of {a.repeat} runs: {stopped.reason}")
    page = series.write(root, summ)
    summ["out"] = root
    summ["runs_since"] = (dirs, t0)      # for the baseline step: this call's runs only (review on #2987)
    log(f"{summ['verdict']}: {page}")
    for p_ in summ["problems"] + summ["notes"]:
        log(f"  - {p_}")
    if stopped:
        raise stopped
    return summ


def run_distances(a, log=print):
    """--distances-cm 35,55,80: the same sweep (or live run) at each distance, near to far, each
    in its own d_<cm>cm folder (with --repeat N, N runs there), then distances.py's page.
    -> the distances summary."""
    import copy
    import distances
    import series
    cms = distances.parse_cm(a.distances_cm)
    root = a.out or new_run_dir("dist_")
    os.makedirs(root, exist_ok=True)
    sim_ = bool(getattr(a, "sim", None))
    stopped = None
    spk = None
    if not (a.no_speak or sim_):
        import guide
        spk = guide.Speaker()
    by_distance = []
    t0 = time.time()
    try:
        for k, cm in enumerate(cms, 1):
            gap = 0 if (sim_ or k == 1) else a.repeat_gap
            words = (f"Distance {k} of {len(cms)}: {cm:g} centimetres. Move the camera to {cm:g} centimetres"
                     + (f". Starting in {gap:.0f} seconds." if gap else ". Starting."))
            log(f"=== {words}")
            if spk:
                spk.say(words)
            if gap:
                time.sleep(gap)
            b = copy.copy(a)
            if k > 1:
                b.preflight = "quick"
            b.target_cm = cm                           # the live guide steers to it
            b.sim_z_mm = cm * 10.0                     # --sim: the simulated camera sweeps there
            b.out = os.path.join(root, distances.folder(cm))
            try:
                if getattr(a, "repeat", None):
                    run_repeat(b, log)
                else:
                    run(b, log)
            except CannotRun as e:
                stopped = e
                log(f"distances stopped at {cm:g} cm: {e.reason}")
                break
            except (TargetError, RuntimeError) as e:
                log(f"{cm:g} cm could not run: {e}")
            # this invocation's result only (as in run_repeat): not an older run_* or report in a reused folder
            dirs = ([os.path.join(b.out, f"run_{r:02d}") for r in range(1, a.repeat + 1)]
                    if getattr(a, "repeat", None) else [b.out])
            by_distance.append((cm, series.load_runs(dirs, since=t0, keep_missing=True)))
        if spk:
            spk.say("Distances stopped." if stopped else "All distances done.")
    finally:
        if spk:
            spk.close()
    done = [c for c, _ in by_distance]
    by_distance += [(c, []) for c in cms if c not in done]      # not reached after a stop: no readings
    summ = distances.summarise(by_distance, a.max_crosstalk, getattr(a, "tolerance_cm", 5.0) * 10)
    if stopped:
        summ["problems"].insert(0, f"stopped: {stopped.reason}")
    page = distances.write(root, summ)
    summ["out"] = root
    log(f"{summ['verdict']}: {page}")
    for p_ in summ["problems"] + summ["notes"]:
        log(f"  - {p_}")
    if stopped:
        raise stopped
    return summ


def frames_of(run_dir):
    """Where a run's camera frames are (sweep/ or live/)."""
    for sub in ("sweep", "live"):
        d = os.path.join(run_dir, sub)
        if glob.glob(os.path.join(d, "cam_*.jpg")) or glob.glob(os.path.join(d, "cam_*.png")):
            return d
    return None


def run_light_pair(a, log=print, ask=input):
    """--light-pair: the same sweep / live run with the room light ON, then OFF, and lightpair.py's
    verdict on the reflection correction. -> the comparison."""
    import copy
    import lightpair
    root = a.out or new_run_dir("light_")
    os.makedirs(root, exist_ok=True)
    spk = None
    if not (a.no_speak or getattr(a, "sim", None)):
        import guide
        spk = guide.Speaker()
    dirs = {}
    try:
        for name, words in (("on", "Turn the room light ON"), ("off", "Now turn the room light OFF")):
            b = copy.copy(a)
            if getattr(a, "sim", None):
                # a scenario name: its room with the light on, then off (sim.py light-on / light-off)
                if not os.path.isfile(a.sim):
                    b.sim = "light-" + name
                log(f"=== {words}: simulated ({b.sim})")
            else:
                if spk:
                    spk.say(words + ", then press Enter.")
                ask(f"=== {words} (the same lights as a normal run for ON; as dark as the room gets for OFF), "
                    "then press Enter ")
            b.out = dirs[name] = os.path.join(root, f"light_{name}")
            run(b, log)
        if spk:
            spk.say("Both runs done. You can turn the light back on.")
    finally:
        if spk:
            spk.close()
    fon, foff = frames_of(dirs["on"]), frames_of(dirs["off"])
    if not (fon and foff):
        raise RuntimeError("a light run left no camera frames to compare")
    log("comparing light ON with light OFF, raw and reflection-corrected")
    on = lightpair.analyse_run(fon, a.sweep_fps, a.window_s, a.panel_mm, log)
    off = lightpair.analyse_run(foff, a.sweep_fps, a.window_s, a.panel_mm, log)
    res = lightpair.compare(on, off)
    page = lightpair.write(root, res)
    for lens in "LR":
        log(f"{lens}: {res['lenses'][lens]['verdict']}")
    for p_ in res["problems"]:
        log(f"  - {p_}")
    log(f"light on / off: {page}")
    return res


def baseline_steps(a, path, log=print, runs=None):
    """--save-baseline / --baseline after a run or series. -> False when a measure got worse, None
    when the comparison could not be made (no such baseline, nothing readable, a measure missing).
    runs: (run folders, since) from --repeat, so only this call's runs are compared or saved."""
    import baseline
    ok = True
    # simulated runs keep their baselines apart from the real ones
    where = {"directory": os.path.join(baseline.DIR, "sim")} if getattr(a, "sim", None) else {}
    if runs is not None:
        where["runs"] = runs
    if getattr(a, "baseline", None):
        try:
            res, page = baseline.compare_dir(a.baseline, path, a.runtime_json, a.max_crosstalk, **where)
        except (FileNotFoundError, ValueError) as e:
            log(f"baseline: {e}")
            return None
        log(f"against baseline {a.baseline}: {res['verdict']}" + (f" ({', '.join(res['worse'])})" if res["worse"] else ""))
        for n in res["notes"]:
            log(f"  - {n}")
        log(f"baseline comparison: {page}")
        ok = False if res["verdict"] == "WORSE" else None if res["verdict"] == "INCOMPLETE" else True
    if getattr(a, "save_baseline", None):
        try:
            log(f"saved baseline {a.save_baseline}: {baseline.save(a.save_baseline, path, a.runtime_json, a.max_crosstalk, **where)}")
        except (FileNotFoundError, ValueError) as e:
            log(f"baseline not saved: {e}")
    return ok


LONG_LIVE_S = 300.0     # --keep-frames auto: a live run this long or longer keeps frames only if it fails


def keep_frames_for(a):
    """--keep-frames: all | failed | none, with auto resolved. A live run writes ~15 MB of camera
    frames a second (~44 GB an hour), so long or repeated live runs (--repeat N, --distances-cm, the
    24/7 rig) keep them only when the run fails; a short single run keeps them all, as before.
    --sweep always keeps them: it analyses them after the recording."""
    k = getattr(a, "keep_frames", None) or "auto"
    if k != "auto":
        return k
    live_s = getattr(a, "live", None)
    if not live_s or getattr(a, "replay", None):
        return "all"
    if (getattr(a, "repeat", 0) or 0) > 1 or getattr(a, "distances_cm", None) or live_s >= LONG_LIVE_S:
        return "failed"
    return "all"


def run(a, log=print):
    if getattr(a, "live", None) and not getattr(a, "replay", None) and a.sweep_fps != CAMERA_FPS:
        # The live camera source always runs at the camera's rate and keeps every frame; timing
        # it at another rate would stretch every window, speed and lag (review on #2906).
        raise ValueError(f"--live from the camera runs at {CAMERA_FPS:g} fps; --sweep-fps applies only to "
                         "recorded sweeps and --replay")
    # Absolute: the app runs with its own folder as cwd, so a relative --out would point its
    # pattern paths somewhere else (review on #2906).
    out = os.path.abspath(a.out or new_run_dir())
    if getattr(a, "guide_video", False) and not a.guide_dump:
        a.guide_dump = os.path.join(out, "guide_dump")         # the strips, for <run>/guide.mp4
    os.makedirs(out, exist_ok=True)
    pattern.set_levels(a.levels)
    patterns = pattern.write_patterns(os.path.join(out, "patterns"), a.levels)
    positions = parse_positions(a.positions)
    app_path, target_label, target_env = resolve_app(a)
    sim_video = apply_sim(a, out, a.live or a.sweep or len(positions) * (a.seconds + 1) + 2, log)
    if sim_video:
        a.no_calib = True                # the simulated lenses are not this box's camera
    cal = use_calibration(a, log)
    report = {"started": time.strftime("%Y-%m-%d %H:%M:%S"), "out": out, "levels": a.levels, "calibration": cal,
              "max_crosstalk_pct": a.max_crosstalk, "positions": [], "target": target_label, "app": app_path,
              "target_env": target_env}
    if sim_video:
        report["sim"] = {"video": sim_video, "scenario": a.sim}
    ctx = start_context(a, report)
    try:
        return _run_body(a, log, out, report, ctx, patterns, positions, app_path, target_label, target_env, sim_video)
    except CannotRun as e:
        # not a weave verdict, but the run is still on record: what stopped it, and on what build
        report["passed"] = False
        report["cannot_run"] = {"kind": e.kind, "reason": e.reason, "fix": e.fix}
        if getattr(e, "gate", None):
            report["start_gate"] = e.gate
        finish_context(report, ctx)
        with open(os.path.join(out, "report.json"), "w") as f:
            json.dump(report, f, indent=2)
        log(f"COULD NOT RUN: {e.reason}" + (f"\n  fix: {e.fix}" if e.fix else ""))
        raise


def start_context(a, report):
    """What the run is on (item 5 of 12-09): build versions (read in the background: PowerShell
    takes a second or two each), the panel, a free note. -> handle for finish_context."""
    import threading
    import baseline
    box = {}
    th = threading.Thread(target=lambda: box.update(baseline.versions(getattr(a, "runtime_json", None))),
                          daemon=True)
    th.start()
    report["context"] = {"panel_id": getattr(a, "panel_id", None), "note": getattr(a, "note", None)}
    return th, box


def finish_context(report, ctx):
    th, box = ctx
    th.join(30)
    report.setdefault("context", {})["versions"] = dict(box) or None


def preflight_mode(a, sim_video):
    """full | quick | off: full before a single run or a series' first; quick (camera + SR) before
    the others; off with --no-preflight, --sim or --replay (no camera to check)."""
    if sim_video or getattr(a, "replay", None) or getattr(a, "no_preflight", False):
        return "off"
    return getattr(a, "preflight", None) or "full"


def gate_on(a, sim_video):
    """The start gate waits for a camera being placed: a recording (--replay) or a simulated camera
    already starts where it starts, so auto is off for both."""
    g = getattr(a, "start_gate", "auto") or "auto"
    return g == "on" or (g == "auto" and not sim_video and not getattr(a, "replay", None))


def _run_body(a, log, out, report, ctx, patterns, positions, app_path, target_label, target_env, sim_video):
    mode = preflight_mode(a, sim_video)
    if mode != "off":
        pf = preflight.require(None if getattr(a, "replay", None) else a.camera, capture.find_ffmpeg(a.ffmpeg),
                               quick=(mode == "quick"), log=log,
                               cli=preflight.find_cli(getattr(a, "runtime_json", None)))
        report["preflight"] = pf
        if pf.get("panel"):
            report["context"]["screen"] = pf["panel"]
    if not sim_video and not os.path.isfile(app_path):
        raise FileNotFoundError(f"test app not found: {app_path} (build it: scripts\\build_windows.bat test-apps, "
                                "or point --app-dir at the folder holding the cube apps)")
    capture.find_ffmpeg(a.ffmpeg)

    pos = open_positioner(a.positioner, log=log, **({"axes": parse_axes(a.grbl_axes) or None,
                                                       "origin": parse_axes(a.grbl_origin) or None}
                                                      if a.positioner.startswith("grbl") else {}))
    app = None
    tracker = None                       # StereoCameraTarget, only once its switch succeeded
    try:
        if a.home:
            pos.home()
        if not a.no_switch:
            t = StereoCameraTarget(minutes=a.minutes, log=log, device=getattr(a, "sr_device", None))
            t.__enter__()                # restores the file itself if the switch fails
            tracker = t
            report["tracker_switch"] = {"independent": t.independent, "status": t.status, "dir": t.dir}
            report["context"]["sr_device"] = os.path.basename(os.path.dirname(t.dir)) if t.dir else None
        period = a.period_ms or (250 if (a.sweep or a.live) else 3000)
        log(f"target: {target_label} ({os.path.basename(app_path)})")
        app = (SimApp() if sim_video else launch_app(app_path, patterns, a.runtime_json, period, log, target_env))
        time.sleep(a.app_start_s if a.app_start_s is not None else (5.0 if (a.sweep or a.live) else 8.0))
        if app.poll() is not None:
            raise RuntimeError(f"the test app exited at start (code {app.returncode}); see its log in "
                               "%LOCALAPPDATA%\\DisplayXR")
        if a.live:
            import live
            log(f"LIVE for {a.live:.0f} s: move the camera slowly in front of the screen; "
                "every line is the last half second (analysis on the NVIDIA GPU)")
            gate = None
            if gate_on(a, sim_video):
                gate = preflight.StartGate(a.target_cm * 10, a.tolerance_cm * 10, a.place_timeout, a.levels,
                                           glare_ok=a.mask_reflections)
                log(f"waiting for the camera: {a.target_cm:g} cm from the screen, at its centre, reading 3D for "
                    f"{gate.HOLD_S:g} s (up to {a.place_timeout:g} s); then {a.live:g} s are recorded")
            src = (live.replay_frames(a.replay, a.sweep_fps) if a.replay else
                   live.CameraFrames(a.camera, a.ffmpeg, a.live + (a.place_timeout + 10 if gate else 0)))
            lg = live.guide.make_guide(a, a.max_crosstalk)
            if lg is not None and gate is not None:
                lg.begin_positioning()
            try:
                with live.gpu_frames.gpu_lock(log=log):   # another analysis on the GPU at once hangs both
                    rep = live.run(src, a.sweep_fps, a.window_s,
                                   os.path.join(out, "live"), a.panel_mm, a.max_crosstalk, sweep.SQUEEZE,
                                   live.FOCAL_PX, lg, a.live_every, gate=gate, record_s=a.live if gate else None,
                                   keep_frames=keep_frames_for(a))
            except live.SourceStopped:
                log(f"the partial report is in {os.path.join(out, 'live')}")
                raise
            # Like the other modes: a pattern app that died part-way makes the run incomplete, even
            # if the windows before it were clean (review on #2906).
            if app.poll() is not None:
                raise RuntimeError(f"the test app exited during the live run (code {app.returncode})")
            report["sweep"] = {"passed": bool(rep.get("passed")), "summary": rep.get("summary", rep.get("error")),
                               "report": os.path.join(out, "live", "sweep_report.json"),
                               "frames": rep.get("live", {}).get("frames_in"), "live": rep.get("live"),
                               "guide": rep.get("guide"), "incomplete": rep.get("incomplete")}
            if rep.get("start_gate"):
                report["start_gate"] = rep["start_gate"]
            positions = []
        if a.sweep and not a.live:
            def release():
                nonlocal app, tracker
                if app.poll() is not None:
                    raise RuntimeError(f"the test app exited during the recording (code {app.returncode})")
                app.terminate()
                app = None
                if tracker is not None:
                    tracker.__exit__(None, None, None)
                    tracker = None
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
        if tracker is not None:
            tracker.__exit__(None, None, None)
        pos.close()
    report["passed"] = (report["sweep"]["passed"] if "sweep" in report else
                        bool(report["positions"]) and all(p["passed"] for p in report["positions"]))
    report["incomplete"] = (report.get("sweep") or {}).get("incomplete")
    finish_context(report, ctx)
    with open(os.path.join(out, "report.json"), "w") as f:
        json.dump(report, f, indent=2)
    log(f"{'PASSED' if report['passed'] else 'COULD NOT MEASURE' if report['incomplete'] else 'FAILED'}: "
        f"{os.path.join(out, 'report.json')}")
    if a.live and a.guide and a.guide_video and a.guide_dump:
        try:                             # the live strips as a video, before the report embeds it
            import make_video
            make_video.make(a.guide_dump, os.path.join(out, "guide.mp4"), a.ffmpeg)
            log(f"guide video: {os.path.join(out, 'guide.mp4')}")
        except (Exception, SystemExit) as e:  # noqa: BLE001  a video that cannot be made is not a test failure
            log(f"guide video not made: {e}")
    if (a.sweep or a.live) and not a.no_report:
        # The HTML report of this run, and the index of every run next to it. A report that
        # cannot be built is logged and does not change the verdict.
        try:
            import report as rpt
            s = rpt.build_run(out, ffmpeg=a.ffmpeg, limit=a.max_crosstalk, log=log)
            report["html"] = s["report"] if s else None
            log(f"report: {report['html']}")
            if filters_of(a):            # the same run with the optional filters, and the two side by side
                sf = rpt.build_run(out, ffmpeg=a.ffmpeg, limit=a.max_crosstalk, log=log, filters=filters_of(a))
                cmp_ = rpt.build_compare([(s, sf)], out, a.max_crosstalk)
                report["html_filtered"], report["html_compare"] = (sf["report"] if sf else None), cmp_
                log(f"with filters: {report['html_filtered']}")
                log(f"with vs without: {cmp_}")
            root = os.path.dirname(os.path.normpath(out))
            idx = rpt.build_index(rpt.load_summaries(root), root, a.max_crosstalk)
            log(f"all runs: {idx}")
        except Exception as e:  # noqa: BLE001
            log(f"report not built: {e}")
    return report


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="Weave QA: crosstalk and eye order through a stereo camera.")
    ap.add_argument("--target", choices=sorted(TARGETS), default="d3d11",
                    help="app path under test: " + ", ".join(f"{k} = {v[0]}" for k, v in TARGETS.items()))
    ap.add_argument("--app-dir", help="folder with the cube apps (default: WEAVE_QA_APP_DIR or test_apps/build/bin)")
    ap.add_argument("--app", help="a specific pattern-mode app instead of --target's cube")
    ap.add_argument("--no-report", action="store_true", help="skip the HTML report")
    ap.add_argument("--runtime-json", help="XR_RUNTIME_JSON for the app (default: the active runtime)")
    ap.add_argument("--ffmpeg", help="ffmpeg.exe (default: WEAVE_QA_FFMPEG or PATH)")
    ap.add_argument("--camera", default="SpatialLabs Eyes",
                    help="DirectShow name of the stereo camera, or a side-by-side MJPEG video to play in its place")
    ap.add_argument("--sim-switch", action="store_true",
                    help="with --sim: still switch the installed SR tracker to the camera for the run and back "
                         "(tests the tracker path, e.g. a new LeiaSR build, with no camera)")
    ap.add_argument("--sim", metavar="SCENARIO|VIDEO",
                    help="no hardware: a simulated camera (sim.py list) or a video it rendered; no app, no tracker "
                         "switch, and the run's report.json records the truth to check against (sim.py check)")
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
    ap.add_argument("--replay", metavar="DIR", help="--live: feed recorded or simulated frames (cam_*.jpg) at "
                    "camera speed instead of the camera; the real app and the guide run as usual (a dry run)")
    ap.add_argument("--live-every", type=int, default=1, metavar="N",
                    help="--live: analyse every Nth camera frame live (default 1, every frame; 2 measured worse: tracking across "
                         "the gap fails more often); every frame is still saved")
    ap.add_argument("--sweep-fps", type=float, default=30.0, help="frames per second kept in a sweep (the camera gives 30)")
    ap.add_argument("--beep-cues", action="store_true",
                    help="sweep: beeps (high = right, low = left) instead of the spoken right / left")
    ap.add_argument("--pass-s", type=float, default=4.0, help="sweep: seconds per left-right pass (the spoken or beep cues)")
    ap.add_argument("--window-s", type=float, default=0.5, help="sweep: crosstalk per window of this length")
    ap.add_argument("--panel-mm", default="344.2x193.6", help="panel width x height (mm), for camera positions")
    ap.add_argument("--settle-s", type=float, help="wait after each move before capturing (4; 2 with --sweep)")
    ap.add_argument("--app-start-s", type=float)
    ap.add_argument("--minutes", type=float, default=10.0, help="tracking_target_until: fall back to faces after")
    ap.add_argument("--sr-device", metavar="SERIAL", help="which SR device to switch when there are several "
                    "(its folder name under %%ProgramData%%/Simulated Reality/Devices)")
    ap.add_argument("--max-crosstalk", type=float, default=15.0, help="fail above this, per lens (%%)")
    ap.add_argument("--no-switch", action="store_true", help="leave the tracker's target alone")
    ap.add_argument("--reject-blur", type=float, nargs="?", const=sweep.BLUR_MIN_SHARP, default=None,
                    metavar="MIN_SHARP", help="optional, off by default: leave out blurred lens frames "
                    f"(marker edge sharpness below MIN_SHARP, default {sweep.BLUR_MIN_SHARP}, or the screen moved more "
                    f"than {sweep.BLUR_MAX_MOTION:g} px since the last frame). The report is built with and without.")
    ap.add_argument("--mask-reflections", action="store_true",
                    help="optional, off by default: correct pattern segments under a reflection (light on the "
                         "black row the pattern cannot explain). The report is built with and without.")
    ap.add_argument("--calibrate", type=float, nargs="?", const=0.0, default=None, metavar="SECONDS",
                    help="calibrate the camera instead of a test: the board goes up, spoken cues say where to hold "
                         "the camera, and the result is saved for every later run (default length: 4 s a pose)")
    ap.add_argument("--calib", metavar="FILE", help="camera calibration to use / to write (default: "
                    "%%LOCALAPPDATA%%\\DisplayXR\\weave_qa\\camera_calib.json)")
    ap.add_argument("--no-calib", action="store_true", help="ignore the camera calibration (old behaviour: a focal "
                    "length estimated per run)")
    ap.add_argument("--repeat", type=int, default=0, metavar="N",
                    help="repeatability: run the same --sweep / --live N times (5 is the usual), then a page with "
                         "every run's numbers and the spread between them (series.py)")
    ap.add_argument("--keep-frames", choices=["auto", "all", "failed", "none"], default="auto",
                    help="--live: keep the camera frames (~44 GB an hour) for every run (all), only for a run "
                         "that fails (failed), or never (none); the reports are kept in every case. auto (default): "
                         f"failed for --repeat, --distances-cm and runs of {LONG_LIVE_S:g} s or more, else all")
    ap.add_argument("--keep-runs", type=int, default=30, metavar="N",
                    help="at start, delete all but the newest N run folders in %%TEMP%%\\weave_qa (never one "
                         "in use, or changed in the last hour); 0 keeps everything (default 30)")
    ap.add_argument("--repeat-gap", type=float, default=10.0, metavar="SECONDS",
                    help="--repeat: pause between runs, to get the camera back to the start (default 10)")
    ap.add_argument("--distances-cm", metavar="NEAR,DESIGN,FAR",
                    help="the same --sweep / --live at each distance (cm from the screen, e.g. 35,55,80), near to "
                         "far; the guide steers to each; with --repeat N, N runs per distance; then one page with "
                         "every distance side by side (distances.py)")
    ap.add_argument("--light-pair", action="store_true",
                    help="the same --sweep / --live with the room light ON, then OFF (it asks you to switch it), and "
                         "a verdict on the reflection correction (lightpair.py)")
    ap.add_argument("--save-baseline", metavar="NAME",
                    help="save this run (or --repeat series) as a regression baseline, with the runtime, plug-in "
                         "and SR tracker versions (baseline.py)")
    ap.add_argument("--baseline", metavar="NAME",
                    help="compare this run (or --repeat series) with a saved baseline; exit 1 if a measure got worse")
    ap.add_argument("--check", action="store_true",
                    help="pre-flight only: is the stereo camera streaming, does SR answer, is the SR tracker's camera "
                         "alive, is the 3D panel the main display; exit 0 ready, 2 not (every real run does this first)")
    ap.add_argument("--no-preflight", action="store_true", help="skip the pre-flight checks before a run")
    ap.add_argument("--start-gate", choices=["auto", "on", "off"], default="auto",
                    help="--live: hold the recording until the camera is at --target-cm, centred and reading 3D for "
                         "2 s; stop with the reason on glare, too dark, no screen or no 3D (auto = on with the real "
                         "camera, off with --sim)")
    ap.add_argument("--place-timeout", type=float, default=60.0, metavar="SECONDS",
                    help="--live with the start gate: give up when the camera is not in place by then")
    ap.add_argument("--panel-id", help="which panel this is (a label or serial), recorded in the run")
    ap.add_argument("--note", help="a free note recorded in the run (e.g. 'blind closed, lamp off')")
    import guide
    guide.add_guide_args(ap)
    ap.add_argument("--pin", action="store_true",
                    help="high priority on the performance cores (measured no gain with the SR tracker running: 571/600 frames pinned vs 591/600 not)")
    import settings
    settings.add_args(ap)
    a = settings.apply(ap, argv)
    a.panel_mm = tuple(float(v) for v in a.panel_mm.lower().split("x"))
    if a.settle_s is None:
        a.settle_s = 2.0 if a.sweep else 4.0
    return a


def main():
    a = parse_args()
    proc.keep_awake()                                  # no sleep / screen-off during a run
    run_dirs.prune(a.keep_runs)                        # a 24/7 rig makes a folder a minute
    if a.pin:
        print("process:", proc.pin_performance())
    sys.exit(main_exit_code(a, pick_runner(a)))


def pick_runner(a):
    """The mode asked for, as a function a -> {"passed": bool, ...}; main_exit_code maps how it ends."""
    if getattr(a, "check", False):
        def check(a):
            ok, _, _ = preflight.checks(None if a.replay else a.camera, capture.find_ffmpeg(a.ffmpeg),
                                        cli=preflight.find_cli(getattr(a, "runtime_json", None)))
            print("READY" if ok else "NOT READY")
            if not ok:
                raise SystemExit(2)
            return {"passed": True}
        return check
    if getattr(a, "calibrate", None) is not None:
        def calibrate(a):
            ok = run_calibrate(a)
            return {"passed": ok, "incomplete": None if ok else "the camera calibration failed (see above)"}
        return calibrate
    if getattr(a, "light_pair", None):
        def light_pair(a):
            if not (a.sweep or a.live):
                raise ValueError("--light-pair needs --sweep or --live")
            res = run_light_pair(a)
            if not res["light_changed"]:
                return {"passed": False, "incomplete": "the room light did not change between the two runs, so "
                                                       "the reflection correction could not be checked"}
            if not any(m.get("matched_bins") for m in res["lenses"].values()):
                return {"passed": False, "incomplete": "the two runs have no readings at matching positions, so "
                                                       "the reflection correction could not be checked"}
            return {"passed": True}
        return light_pair
    if getattr(a, "distances_cm", None):
        def by_distance(a):
            if not (a.sweep or a.live):
                raise ValueError("--distances-cm needs --sweep or --live")
            if getattr(a, "baseline", None) or getattr(a, "save_baseline", None):
                raise ValueError("--distances-cm does not take --baseline / --save-baseline yet")
            summ = run_distances(a)
            if summ["verdict"] == "INCOMPLETE":
                return {"passed": False, "incomplete": "; ".join(summ["problems"]) or "a distance has no reading"}
            return {"passed": summ["passed"]}
        return by_distance
    wants_baseline = bool(getattr(a, "baseline", None) or getattr(a, "save_baseline", None))
    if getattr(a, "repeat", None):
        def repeat(a):
            if not (a.sweep or a.live):
                raise ValueError("--repeat needs --sweep or --live")
            summ = run_repeat(a)
            if summ["verdict"] == "NOT ENOUGH RUNS" or summ.get("weave_passed") is None:
                return {"passed": False, "incomplete": "; ".join(summ["problems"]) or
                        "not every run could be measured"}
            # repeatable is not enough: five runs that all fail the same way agree, and still fail
            if not (summ["verdict"] == "REPEATABLE" and summ["weave_passed"]):
                baseline_steps(a, summ["out"], runs=summ.get("runs_since"))
                return {"passed": False}
            no_regression = baseline_steps(a, summ["out"], runs=summ.get("runs_since"))
            if no_regression is None:
                return {"passed": False, "incomplete": "the baseline comparison could not be made (see above)"}
            return {"passed": no_regression}
        return repeat
    if wants_baseline:
        def with_baseline(a):
            if not (a.sweep or a.live):
                raise ValueError("--baseline / --save-baseline need --sweep or --live")
            report = run(a)
            no_regression = baseline_steps(a, report["out"])
            if report["passed"] and no_regression is None:
                return {**report, "passed": False,
                        "incomplete": "the baseline comparison could not be made (see above)"}
            return {**report, "passed": bool(no_regression and report["passed"])}
        return with_baseline
    return run


def main_exit_code(a, runner=None):
    """0 = passed, 1 = the weave failed, 2 = the test could not run. Anything that stops the run
    itself (a timeout, a serial port, a tool exiting with a message) is 2, never a weave failure."""
    if getattr(a, "live", None):
        # --live analyses as the frames arrive, which only the NVIDIA GPU path keeps up with; there
        # is no CPU fallback for it (a Mac stopped with a bare ModuleNotFoundError, hub #919)
        import gpu_frames
        why = gpu_frames.unavailable()
        if why:
            print(f"ERROR: --live needs an NVIDIA GPU with cupy and nvImageCodec ({why}); "
                  "--sweep runs without one", file=sys.stderr)
            return 2
    try:
        report = (runner or run)(a)
    except KeyboardInterrupt:
        print("ERROR: stopped by the user", file=sys.stderr)
        return 2
    except SystemExit as e:                            # e.g. sys.exit("message") from a helper
        if isinstance(e.code, int) and e.code in (0, 1, 2):
            return e.code
        print(f"ERROR: {e.code}", file=sys.stderr)
        return 2
    except Exception as e:  # noqa: BLE001  TargetError, TimeoutExpired, SerialException, ...
        print(f"ERROR: {type(e).__name__}: {e}", file=sys.stderr)
        return 2
    if report.get("incomplete") and not report.get("passed"):
        print(f"COULD NOT MEASURE: {report['incomplete']}", file=sys.stderr)
        return 2
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    main()
