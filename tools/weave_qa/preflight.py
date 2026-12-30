# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Before a run: is everything it needs there? And at its start: is the camera where it can read?

Every past panel run that was wasted failed on something checkable in seconds, but found it only
after the tracker switch, the app start and a full recording:
  - the stereo camera off or not enumerated (11-30, 12-01, 12-08 12:29: two runs lost),
  - SR hung after a rollback and reboot (12-08: every SR connection hung),
  - the SR tracker's own camera dead: a reboot zeroed products/D1/ft_user.ini, the tracker fell
    back to REALSENSE and logged "No data arrived" (12-08 12:25),
  - the pattern app on the laptop screen instead of the 3D panel (12-01),
  - window glare or a too-dark pattern, a camera held too low or too close (12-07, 12-08),
    found only on the report afterwards.

checks(...) runs the first four (weave_qa.py --check runs them alone; every real-camera run runs
them before switching the tracker). StartGate is the fifth: a live run (--live) does not start
recording until the camera has been at the target distance, centred and reading 3D for 2 s, and
stops with the reason when the room is too bright or too dark, the screen is never seen, or the
weave never follows the camera.

A check returns {"name", "ok": True | False | None (skipped), "detail", "fix"}.
"""
import glob
import json
import os
import re
import shutil
import subprocess

CAMERA_MIN_FPS = 25.0          # the Eyes give 30; below this the stream is failing (USB, battery)
CAMERA_TEST_S = 3.0
SR_TIMEOUT_S = 20.0            # displayxr-cli selftest answers in ~2 s; a hung SR never does
TRACKER_LOG_DIR = os.path.join(os.environ.get("ProgramData", r"C:\ProgramData"), "Simulated Reality",
                               "Eye Tracker", "Log")
TRACKER_INI = r"C:\Program Files\LeiaSR\Tracker\products\D1\ft_user.ini"
CLI_DEFAULT = r"C:\Program Files\DisplayXR\Runtime\displayxr-cli.exe"


class CannotRun(RuntimeError):
    """The run cannot give a verdict: something it needs is missing (not a weave failure).
    kind: camera | sr | tracker | screen | place | glare | dark | noscreen | no3d."""

    def __init__(self, kind, reason, fix=None):
        super().__init__(reason + (f" -> {fix}" if fix else ""))
        self.kind, self.reason, self.fix = kind, reason, fix


def _check(name, ok, detail, fix=None):
    return {"name": name, "ok": ok, "detail": detail, "fix": fix}


def _run(cmd, timeout):
    """-> (returncode | None on timeout, stdout+stderr text)."""
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=timeout,
                           creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        return p.returncode, (p.stdout or "") + (p.stderr or "")
    except subprocess.TimeoutExpired as e:
        out = e.stdout.decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        return None, out
    except OSError as e:
        return -1, str(e)


# ------------------------------------------------------------------ the stereo camera
def list_cameras(ffmpeg):
    """DirectShow video devices ffmpeg sees."""
    _, out = _run([ffmpeg, "-hide_banner", "-list_devices", "true", "-f", "dshow", "-i", "dummy"], 20)
    return re.findall(r'"([^"]+)" \(video\)', out)


def parse_frames(text):
    """The last frame count ffmpeg printed (its progress lines: 'frame=   87 ...')."""
    got = re.findall(r"frame=\s*(\d+)", text)
    return int(got[-1]) if got else 0


def check_camera(camera, ffmpeg, seconds=CAMERA_TEST_S, runner=_run, lister=list_cameras):
    """The stereo camera is there and streams at full rate for a few seconds."""
    name = "stereo camera streams"
    if not camera:
        return _check(name, None, "no camera in this run (--replay) - not checked")
    if os.path.isfile(camera):
        return _check(name, None, f"a video stands in for the camera ({os.path.basename(camera)})")
    seen = lister(ffmpeg)
    if camera not in seen:
        return _check(name, False, f'"{camera}" is not connected (Windows sees: {", ".join(seen) or "no camera"})',
                      "switch the Eyes on (charged) and plug them in; they turn themselves off when idle")
    import capture
    cmd = ([ffmpeg, "-hide_banner"] + capture.camera_input(camera) +
           ["-t", f"{seconds:g}", "-c:v", "copy", "-f", "null", "-"])
    rc, out = runner(cmd, seconds + 20)
    if rc is None:
        return _check(name, False, "the camera opened but sent nothing (timed out)",
                      "unplug and replug the Eyes; if it repeats, charge them")
    n = parse_frames(out)
    fps = n / seconds
    if rc != 0 or fps < CAMERA_MIN_FPS:
        tail = out.strip().splitlines()[-1:] if rc != 0 else []
        return _check(name, False, f"{fps:.0f} frames a second (needs {CAMERA_MIN_FPS:g}+)"
                      + (f"; ffmpeg: {tail[0][:160]}" if tail else ""),
                      "close anything else using the Eyes (Camera app, a stuck ffmpeg), replug them, charge them")
    return _check(name, True, f"{camera}: {fps:.0f} frames a second")


# ------------------------------------------------------------------ SR and the runtime
def find_cli(runtime_json=None):
    """displayxr-cli: the one beside --runtime-json when a dev runtime is named (the installed one
    can be older and read NOT READY on a dev box), else the installed one."""
    if runtime_json:
        for n in ("displayxr-cli.exe", "displayxr-cli"):
            c = os.path.join(os.path.dirname(os.path.abspath(runtime_json)), n)
            if os.path.isfile(c):
                return c
    for c in (shutil.which("displayxr-cli"), shutil.which("displayxr-cli.exe"), CLI_DEFAULT):
        if c and os.path.isfile(c):
            return c
    return None


def check_sr(cli, runner=_run, timeout=SR_TIMEOUT_S):
    """displayxr-cli selftest answers: the runtime finds SR's display plug-in and SR answers."""
    name = "SR and the runtime answer"
    if not cli:
        return _check(name, None, "displayxr-cli not found (install the runtime) - not checked")
    rc, out = runner([cli, "selftest"], timeout)
    if rc is None:
        return _check(name, False, f"displayxr-cli selftest did not answer in {timeout:g} s: SR is hung",
                      "reboot; after an SR install or rollback restart the SR service first")
    if rc != 0:
        fails = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("FAIL")]
        return _check(name, False, "selftest failed: " + ("; ".join(fails[:2]) or out.strip()[-160:]),
                      "see displayxr-cli selftest; docs/getting-started/troubleshooting.md")
    return _check(name, True, "selftest passed")


def parse_status_screens(status):
    """-> [(key, is_main, plugin_id or None)] from displayxr-cli status --json."""
    out = []
    for s in status.get("screens") or []:
        claim = s.get("claim") or {}
        out.append((s.get("key") or s.get("device_name") or "?", bool((s.get("roles") or {}).get("os_main")),
                    claim.get("plugin_id")))
    return out


def check_screen(cli, runner=_run):
    """The pattern app opens on the main display; that must be the 3D panel (a vendor claim)."""
    name = "the 3D panel is the main display"
    if not cli:
        return _check(name, None, "displayxr-cli not found - not checked"), None
    rc, out = runner([cli, "status", "--json"], 20)
    try:
        status = json.loads(out[out.index("{"):])
    except ValueError:
        return _check(name, None, f"displayxr-cli status gave no JSON (code {rc}) - not checked"), None
    screens = parse_status_screens(status)
    main = [s for s in screens if s[1]]
    panel = [s for s in screens if s[2] and s[2] != "sim-display"]
    info = {"screens": [{"key": k, "main": m, "plugin": p} for k, m, p in screens]}
    if not panel:
        return _check(name, False, "no screen is claimed by a 3D display plug-in "
                      f"({', '.join(k for k, _, _ in screens) or 'no screens'})",
                      "connect the panel; check displayxr-cli status"), info
    if not main or main[0][2] in (None, "sim-display"):
        return _check(name, False, f"the main display is {main[0][0] if main else '?'}, not the 3D panel "
                      f"({panel[0][0]})",
                      "make the 3D panel the main display, or turn the laptop screen off"), info
    info["panel"] = main[0][0]
    return _check(name, True, f"{main[0][0]} ({main[0][2]})"), info


# ------------------------------------------------------------------ the SR tracker's own camera
def newest_tracker_log(log_dir=TRACKER_LOG_DIR):
    logs = glob.glob(os.path.join(log_dir, "EyeTracker*.txt"))
    return max(logs, key=os.path.getmtime) if logs else None


def read_tail(path, n=256 * 1024):
    with open(path, "rb") as f:
        f.seek(0, 2)
        size = f.tell()
        f.seek(max(0, size - n))
        return f.read().decode(errors="replace")


def ini_zeroed(path):
    """True when the file is all NUL bytes (what an unclean reboot left of ft_user.ini on 12-08)."""
    with open(path, "rb") as f:
        data = f.read()
    return bool(data) and data.count(0) == len(data)


def check_tracker(log_dir=TRACKER_LOG_DIR, ini=TRACKER_INI):
    """The SR tracker's camera delivers: its config file is intact and its newest log is not
    reporting a camera with no data."""
    name = "SR tracker camera"
    if os.path.isfile(ini) and ini_zeroed(ini):
        return _check(name, False, f"{ini} is all zero bytes: the tracker falls back to the wrong camera",
                      "copy products\\D1\\ft_user.ini back from the LeiaSR installer (7z x <installer> "
                      "'products\\D1\\*'), as admin; a repair install does not rewrite it")
    log = newest_tracker_log(log_dir)
    if not log:
        return _check(name, None, "no SR Eye Tracker log found - not checked")
    try:
        text = read_tail(log)
        if not text.strip():
            return _check(name, None, f"the SR Eye Tracker log is empty ({os.path.basename(log)}) - not checked")
        cam = re.findall(r"Camera name: (\S+)", read_tail(log, 1 << 30) if "Camera name:" not in text else text)
    except OSError as e:
        # the start gate already treats this as no evidence; pre-flight must agree, not crash (#2988)
        return _check(name, None, f"could not read the SR Eye Tracker log ({e.__class__.__name__}: "
                                  f"{os.path.basename(log)}) - not checked")
    cam = cam[-1] if cam else "?"
    recent = text.splitlines()[-300:]
    if any("No data arrived" in ln for ln in recent):
        return _check(name, False, f"the tracker's camera sends no data (camera {cam}; {os.path.basename(log)})",
                      "restart the SR Eye Tracker; if the camera is REALSENSE, check ft_user.ini")
    return _check(name, True, f"camera {cam} ({os.path.basename(log)})")


# ------------------------------------------------------------------ all of them
def checks(camera, ffmpeg, cli=None, quick=False, log=print):
    """-> (all_ok, [check...], extra). quick: camera + SR only (between the runs of a series)."""
    from concurrent.futures import ThreadPoolExecutor
    cli = cli or find_cli()
    extra = {}
    with ThreadPoolExecutor(4) as ex:
        jobs = [ex.submit(check_camera, camera, ffmpeg), ex.submit(check_sr, cli)]
        if not quick:
            jobs += [ex.submit(check_tracker), ex.submit(check_screen, cli)]
        res = []
        for j in jobs:
            r = j.result()
            if isinstance(r, tuple):
                r, info = r
                if info:
                    extra.update(info)
            res.append(r)
    for r in res:
        mark = "ok  " if r["ok"] else ("--  " if r["ok"] is None else "FAIL")
        log(f"  [{mark}] {r['name']}: {r['detail']}" + (f"\n         fix: {r['fix']}" if r["ok"] is False and r["fix"] else ""))
    return all(r["ok"] is not False for r in res), res, extra


KIND_OF = {"stereo camera streams": "camera", "SR and the runtime answer": "sr", "SR tracker camera": "tracker",
           "the 3D panel is the main display": "screen"}


def require(camera, ffmpeg, quick=False, log=print, cli=None):
    """checks(); raises CannotRun on the first failure. -> {"checks": [...], **extra}"""
    log("pre-flight" + (" (camera, SR)" if quick else "") + ":")
    ok, res, extra = checks(camera, ffmpeg, cli=cli, quick=quick, log=log)
    if not ok:
        bad = next(r for r in res if r["ok"] is False)
        raise CannotRun(KIND_OF.get(bad["name"], "check"), f"pre-flight: {bad['name']}: {bad['detail']}", bad["fix"])
    return {"checks": res, **extra}


# ------------------------------------------------------------------ the start of a live run
# why a live run's recording started (StartGate.start), as the console and the run page say it
START_LABEL = {"in_place": "in place", "flat": "2D, recorded for the sweep to judge",
               "swapped": "eyes swapped, recorded for the sweep to judge"}


def start_label(gate_summary):
    """The start reason in words; runs from before it was recorded started only when in place."""
    return START_LABEL.get((gate_summary or {}).get("start") or "in_place", "in place")


class StartGate:
    """Holds a live run's recording until the camera is in place, and stops it when it never can be.

    tick() once per analysed window with what live.py measured. -> None (keep waiting), "go" (start
    recording now), or raises CannotRun with the reason. In place = at the target distance (within
    tol), within POS_HEIGHT_MM of the screen centre's height and POS_SIDE_MM of its middle, and
    reading 3D in both lenses, for HOLD_S without a break (the tracker settles on the lenses in the
    first second: run 152318 had swapped windows in its first 2 s).

    A weave that is wrong, not unreadable, starts the recording too, so the sweep fails it (exit 1):
    swapped eyes in place for SWAPPED_S, or 2D for NO_3D_S while the SR tracker's camera is fine.

    Stops: no screen for NO_SCREEN_S from the start; 2D for NO_3D_S with the SR tracker's camera down;
    a reflection on the black row in REFLECT_SHARE of the last second's lens frames for GLARE_S
    (unless reflections are corrected: --mask-reflections); unreadable as too dark for DARK_S;
    nothing of these but never in place within timeout_s."""
    HOLD_S, NO_SCREEN_S, NO_3D_S, GLARE_S, DARK_S = 2.0, 8.0, 15.0, 3.0, 6.0
    SWAPPED_S = 6.0                # swapped in place this long is not the tracker settling
    REFLECT_SHARE = 0.40           # sweep.REFLECT_WARN
    POS_HEIGHT_MM, POS_SIDE_MM = 60.0, 50.0    # = guide.Guide's position pass

    def __init__(self, target_mm, tol_mm=50.0, timeout_s=60.0, levels="dim", glare_ok=False, tracker_check=None):
        self.target, self.tol, self.timeout, self.levels, self.glare_ok = target_mm, tol_mm, timeout_s, levels, glare_ok
        # -> None when the SR tracker's camera is fine, else what is wrong (default: check_tracker)
        self.tracker_check = tracker_check or _tracker_problem
        self.t0 = None
        self.since = {}                # condition -> time it began (continuously)
        self.seen_screen = False
        self.go_t = None
        self.reflect_max = 0.0
        self.reason = "waiting"
        self.start = None              # why the recording started: in_place / flat / swapped
        self.tracker = None            # the tracker check the gate ran (2D start): {"problem": ...}
        self.trace = []                # [t, state, x, y, z, reflection] per tick, for the run page

    def _hold(self, key, cond, t):
        """Seconds the condition has held without a break (0 when it does not hold now)."""
        if not cond:
            self.since.pop(key, None)
            return 0.0
        self.since.setdefault(key, t)
        return t - self.since[key]

    def in_place(self, cam):
        if cam is None:
            return False
        x, y, z = cam
        return abs(z - self.target) <= self.tol and abs(y) <= self.POS_HEIGHT_MM and abs(x) <= self.POS_SIDE_MM

    def tick(self, t, state, cam, reflection, why=None):
        """state: guide.state_key (ok / high / flat / swapped / unread / noscreen)."""
        if self.go_t is not None:
            return None
        self.t0 = t if self.t0 is None else self.t0
        el = t - self.t0
        self.trace.append([round(el, 2), state] + ([round(float(v)) for v in cam] if cam is not None else
                                                   [None, None, None]) + [round(float(reflection), 2)])
        screen = state != "noscreen"
        self.seen_screen |= screen
        if screen:
            self.reflect_max = max(self.reflect_max, reflection)
        whys = [w[0] for w in (why or {}).values() if w]
        dark = screen and state == "unread" and bool(whys) and all(w == "no clean read" for w in whys)
        if self._hold("noscreen", not screen, t) >= self.NO_SCREEN_S and not self.seen_screen:
            raise CannotRun("noscreen", f"the camera has not seen the screen in {self.NO_SCREEN_S:g} s",
                            "point the camera at the 3D panel; is the pattern app showing on it? A bright room "
                            "can wash the panel out so the camera cannot find it: close the blind. (If the app "
                            "is stuck connecting, SR may be hung: weave_qa.py --check)")
        if self._hold("flat", state == "flat", t) >= self.NO_3D_S:
            # 2D for this long is a weave failure (a runtime or plug-in regression that keeps the panel
            # 2D must count as one), unless the SR tracker's own camera is down: then it cannot run.
            bad = self.tracker_check()
            self.tracker = {"problem": bad}
            if bad:
                raise CannotRun("no3d", f"the weave stayed 2D for {self.NO_3D_S:g} s and {bad}",
                                "check the tracker switch and the SR tracker (weave_qa.py --check)")
            self.go_t, self.start = t, "flat"
            self.reason = f"the weave stayed 2D for {self.NO_3D_S:g} s: recorded, so the sweep judges it"
            return "go"
        if not self.glare_ok and self._hold("glare", screen and reflection >= self.REFLECT_SHARE, t) >= self.GLARE_S:
            raise CannotRun("glare", f"room light reflects on the screen ({100 * reflection:.0f} % of lens frames): "
                            "crosstalk would read wrong", "close the blind or switch the light off "
                            "(or accept it: --mask-reflections)")
        if self._hold("dark", dark, t) >= self.DARK_S:
            raise CannotRun("dark", f"the pattern is too dark to read at --levels {self.levels}",
                            "rerun with --levels normal" if self.levels == "dim" else
                            "close the blind (window light swamps the panel) and check the panel brightness")
        glare = not self.glare_ok and reflection >= self.REFLECT_SHARE
        good = state in ("ok", "high") and self.in_place(cam) and not glare   # a reflection reads crosstalk LOW
        if self._hold("good", good, t) >= self.HOLD_S:
            self.go_t, self.start = t, "in_place"
            self.reason = "in place"
            return "go"
        # Swapped eyes that last past the tracker's settling (seconds, not one) are the weave's answer:
        # recorded so the sweep fails it ("eyes swapped", exit 1), not timed out as could-not-run.
        swapped = state == "swapped" and self.in_place(cam) and not glare
        if self._hold("swapped", swapped, t) >= self.SWAPPED_S:
            self.go_t, self.start = t, "swapped"
            self.reason = f"eyes swapped for {self.SWAPPED_S:g} s in place: recorded, so the sweep judges it"
            return "go"
        if el >= self.timeout:
            raise CannotRun("place", f"the camera did not reach a readable spot in {self.timeout:g} s "
                            f"({self.where(cam, state)})",
                            f"hold it {self.target / 10:g} cm from the screen, at its centre, lenses level")
        return None

    def where(self, cam, state):
        if cam is None:
            return "no camera position"
        x, y, z = cam
        return f"last at x {x:+.0f} y {y:+.0f} mm, {z / 10:.0f} cm, weave {state}"

    def summary(self):
        # start / reason: why the recording started (review on #2988: a 2D or swapped start used to
        # read "in place" on the run page and the console); tracker: the check the gate ran, if any
        return {"waited_s": None if self.go_t is None else round(self.go_t - (self.t0 or 0), 2),
                "start": self.start, "reason": self.reason, "tracker": self.tracker,
                "reflection_max": round(self.reflect_max, 2), "target_mm": self.target, "tol_mm": self.tol,
                "trace": self.trace[-1200:]}


def _tracker_problem():
    """None when the SR tracker's own camera delivers (check_tracker), else what is wrong."""
    try:
        c = check_tracker()
    except Exception:  # noqa: BLE001  a check that cannot run is no evidence either way
        return None
    # only a check that found the camera down counts: ok None ("not checked", e.g. no tracker log
    # where the check looks) is no evidence either way (review on #2988)
    return f"the SR tracker's camera is down ({c.get('detail') or 'see --check'})" if c.get("ok") is False else None


def main(argv=None):
    import argparse
    import capture
    ap = argparse.ArgumentParser(description="Weave QA pre-flight: camera, SR, the tracker's camera, the 3D screen.")
    ap.add_argument("--camera", default="SpatialLabs Eyes")
    ap.add_argument("--ffmpeg")
    a = ap.parse_args(argv)
    ok, _, _ = checks(a.camera, capture.find_ffmpeg(a.ffmpeg))
    print("READY" if ok else "NOT READY")
    return 0 if ok else 2


if __name__ == "__main__":
    raise SystemExit(main())
