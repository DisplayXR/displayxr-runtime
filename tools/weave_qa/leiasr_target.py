# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Point Leia SR's eye tracker at the stereo camera, without admin rights, and back.

Needs an SR Eye Tracker that follows tracking_target while running: LeiaSR with
LeiaInc/LeiaSR#948 and the system environment variable LEIASR_LIVE_TRACKING_TARGET=1
(set once on the QA machine). Such a tracker writes
    %ProgramData%/Simulated Reality/Devices/<serial>/config/tracking_target.status
on start and on every switch, which is how this module knows the switch has happened.

LeiaSR's independent targets (feat/independent-tracking-targets, on top of #948) add per-device
face_tracking / stereo_camera_tracking keys that override their half of tracking_target, and
a status with face= / stereo_camera= fields. On such a tracker the switch also sets
face_tracking = off and stereo_camera_tracking = on: otherwise a box with "Track faces" ticked
in the Dashboard (face_tracking = on) follows faces AND the camera, and the operator's face in
front of the panel wins the search. tracking_target_until still bounds the camera.

    with StereoCameraTarget(minutes=10) as target:   # tracker follows the camera's lenses
        ...capture...
    # back to faces here, even after an exception; and the tracker returns to faces by
    # itself once the deadline passes, even if this process is killed.
"""
import glob
import os
import re
import subprocess
import time

STORE = os.path.join(os.environ.get("ProgramData", r"C:\ProgramData"), "Simulated Reality", "Devices")


class TargetError(RuntimeError):
    pass


KEYS = ("tracking_target", "tracking_target_until")
TARGET_KEYS = ("face_tracking", "stereo_camera_tracking")   # trackers with independent targets
TRACKER_EXE = "SREyeTracker.exe"


def config_dirs():
    """config folders of every SR device on this machine."""
    return sorted(d for d in glob.glob(os.path.join(STORE, "*", "config")) if os.path.isdir(d))


def _read_shared(path):
    """The file's text, opened so that the writer can still delete or replace it meanwhile.
    LeiaSR#948's writeStatus deletes the status file, then renames the new one into place;
    Python's open() does not share delete access, so a poll landing at that moment made the
    delete fail and left a stale status until the next config change (review on #2906)."""
    if os.name != "nt":
        with open(path, encoding="utf-8") as f:
            return f.read()
    import ctypes
    from ctypes import wintypes as w
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.CreateFileW.restype = w.HANDLE
    k.CreateFileW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE]
    k.ReadFile.argtypes = [w.HANDLE, w.LPVOID, w.DWORD, ctypes.POINTER(w.DWORD), w.LPVOID]
    k.CloseHandle.argtypes = [w.HANDLE]
    GENERIC_READ, SHARE_ALL, OPEN_EXISTING = 0x80000000, 0x7, 3
    h = k.CreateFileW(path, GENERIC_READ, SHARE_ALL, None, OPEN_EXISTING, 0, None)
    if h in (None, w.HANDLE(-1).value):
        raise OSError(ctypes.get_last_error(), f"cannot open {path}")
    try:
        chunks = []
        buf = ctypes.create_string_buffer(4096)
        n = w.DWORD(0)
        while k.ReadFile(h, buf, 4096, ctypes.byref(n), None) and n.value:
            chunks.append(buf.raw[:n.value])
        return b"".join(chunks).decode("utf-8", errors="replace")
    finally:
        k.CloseHandle(h)


def read_status(config_dir):
    """tracking_target.status as a dict, or None when the tracker has not written one."""
    path = os.path.join(config_dir, "tracking_target.status")
    try:
        text = _read_shared(path)
    except OSError:
        return None
    return dict(line.strip().split("=", 1) for line in text.splitlines() if "=" in line)


def tracker_alive(pid):
    """True / False: is pid a running SR Eye Tracker; None when this machine cannot tell."""
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return None
    if os.name != "nt":
        return None
    try:
        out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"], capture_output=True,
                             text=True, timeout=10, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    for line in out.splitlines():
        cells = [c.strip('"') for c in line.split('","')]
        if len(cells) >= 2 and cells[1].strip('"') == str(pid):
            return cells[0].strip('"').lower() == TRACKER_EXE.lower()
    return False


def live_status(config_dir, alive=tracker_alive):
    """The status file if a running tracker wrote it. -> (status or None, why not)."""
    st = read_status(config_dir)
    if st is None:
        return None, "no tracking_target.status"
    if "pid" not in st:
        return st, None                                  # an older #948 build: cannot check, accept
    ok = alive(st["pid"])
    if ok is False:
        return None, (f"tracking_target.status is left over (pid {st['pid']} is not a running {TRACKER_EXE}): "
                      "the running tracker does not have LeiaInc/LeiaSR#948, e.g. an RC was installed over "
                      "the QA build")
    return st, None


def pick_config_dir(dirs=None, alive=tracker_alive):
    """The SR device whose tracker is live (a fresh status file). One device: that one. Several:
    the one with a live status; none or more than one live is an error, never a guess."""
    dirs = config_dirs() if dirs is None else dirs
    if not dirs:
        raise TargetError(f"no SR device under {STORE}")
    if len(dirs) == 1:
        return dirs[0]
    live = [d for d in dirs if live_status(d, alive)[0] is not None]
    if len(live) == 1:
        return live[0]
    names = ", ".join(os.path.basename(os.path.dirname(d)) for d in dirs)
    raise TargetError(f"{len(dirs)} SR devices ({names}) and {len(live)} with a live tracker status: say which "
                      "with --sr-device SERIAL")


def service_values(text, keys=KEYS):
    """{key: value or None} for keys in [Service] of an ini text."""
    out, in_service = {k: None for k in keys}, False
    for line in text.splitlines():
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            in_service = t.lower() == "[service]"
            continue
        m = re.match(r"\s*([A-Za-z0-9_]+)\s*=\s*(.*?)\s*$", line)
        if in_service and m and m.group(1) in out:
            out[m.group(1)] = m.group(2)
    return out


def _restore_service_keys(text, originals, had_service=True):
    """Put the [Service] keys back as they were: their original value, or no line at all (in
    srConfig, reverting a setting means deleting its line). Everything else in the file, whoever
    changed it during the run, is kept."""
    keep = {k: v for k, v in originals.items() if v is not None}
    drop = {k for k, v in originals.items() if v is None}
    lines, out, in_service = text.splitlines(), [], False
    for line in lines:
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            in_service = t.lower() == "[service]"
        else:
            m = re.match(r"\s*([A-Za-z0-9_]+)\s*=", line)
            if in_service and m and m.group(1) in drop:
                continue
        out.append(line)
    if not had_service:
        out = _drop_empty_service(out)
    text = "\n".join(out) + ("\n" if out else "")
    return _set_service_keys(text, keep) if keep else text


def _has_service(text):
    return any(line.strip().lower() == "[service]" for line in text.splitlines())


def _drop_empty_service(lines):
    """Remove a [Service] section holding nothing (the one the switch added to a file that had
    none), with the blank line the switch put before it."""
    for i, line in enumerate(lines):
        if line.strip().lower() != "[service]":
            continue
        j = i + 1
        while j < len(lines) and not lines[j].strip():
            j += 1
        if j < len(lines) and not (lines[j].strip().startswith("[") and lines[j].strip().endswith("]")):
            return lines                                 # someone put settings in it: keep it
        start = i - 1 if i > 0 and not lines[i - 1].strip() else i
        return lines[:start] + lines[j:]
    return lines


def _set_service_keys(text, values):
    """Set keys in [Service] of an ini text (adding the section or keys as needed)."""
    lines = text.splitlines()
    out, in_service, done, seen_service = [], False, set(), False
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            if in_service:
                out += [f"{k} = {v}" for k, v in values.items() if k not in done]
                done |= set(values)
            in_service = stripped.lower() == "[service]"
            seen_service = seen_service or in_service
            out.append(line)
            continue
        key = re.match(r"\s*([A-Za-z0-9_]+)\s*=", line)
        if in_service and key and key.group(1) in values:
            if key.group(1) not in done:
                out.append(f"{key.group(1)} = {values[key.group(1)]}")
                done.add(key.group(1))
            continue
        out.append(line)
    if in_service:
        out += [f"{k} = {v}" for k, v in values.items() if k not in done]
    elif not seen_service:
        out += ["", "[Service]"] + [f"{k} = {v}" for k, v in values.items()]
    return "\n".join(out) + "\n"


class StereoCameraTarget:
    """Context manager: tracking_target = stereo_camera with a deadline, restored on exit."""

    def __init__(self, minutes=10.0, config_dir=None, timeout_s=15.0, log=print, device=None,
                 alive=tracker_alive):
        if device and not config_dir:
            config_dir = os.path.join(STORE, device, "config")
            if not os.path.isdir(config_dir):
                raise TargetError(f"no SR device {device!r} under {STORE}")
        self.alive = alive
        self.dir = config_dir or pick_config_dir(alive=alive)
        self.ini = os.path.join(self.dir, "sr_config.ini")
        self.minutes = minutes
        self.timeout_s = timeout_s
        self.log = log
        self._eol = "\n"
        self._before_after = None             # (text before, text written): unchanged = put back exactly
        self._originals = None                # the keys' values before the switch; None = not switched
        self.independent = False              # the tracker has independent face / camera targets
        self.status = None                    # the tracker's status once switched

    def _read_ini(self):
        try:
            with open(self.ini, encoding="utf-8", newline="") as f:
                raw = f.read()
            self._eol = "\r\n" if "\r\n" in raw else "\n"      # SR Service writes CRLF: keep it
            return raw.replace("\r\n", "\n")
        except FileNotFoundError:
            return ""

    def _write(self, text):
        tmp = self.ini + ".weave_qa.tmp"
        with open(tmp, "w", encoding="utf-8", newline="") as f:
            f.write(text.replace("\n", self._eol))
        # The tracker re-reads sr_config.ini on every change and can hold it open for a moment;
        # Windows then refuses the replace. Retry briefly instead of failing the run.
        for attempt in range(20):
            try:
                os.replace(tmp, self.ini)
                return
            except PermissionError:
                if attempt == 19:
                    raise
                time.sleep(0.25)

    def _wait_for(self, target, since):
        deadline = time.time() + self.timeout_s
        while time.time() < deadline:
            st = read_status(self.dir)
            if st and st.get("target") == target and (since is None or float(st.get("since", 0)) >= since - 1.0):
                return st
            time.sleep(0.1)
        st = read_status(self.dir)
        raise TargetError(f"the tracker did not report target={target} within {self.timeout_s:.0f} s "
                          f"(status: {st})")

    def __enter__(self):
        st, why = live_status(self.dir, self.alive)
        if st is None:
            raise TargetError(
                f"{why} in {self.dir}: SR Eye Tracker is not following tracking_target. It needs LeiaSR with "
                "LeiaInc/LeiaSR#948 and LEIASR_LIVE_TRACKING_TARGET=1 on the SR Eye Tracker service, then one "
                "tracker restart.")
        self._before = st.get("target") or "face"   # what the tracker follows now = what exit goes back to
        # A status with face= / stereo_camera= comes from a tracker with independent targets:
        # switch those keys too, so nothing in the ini can leave faces on during the run.
        self.independent = "face" in st and "stereo_camera" in st
        keys = KEYS + (TARGET_KEYS if self.independent else ())
        current = self._read_ini()
        originals = service_values(current, keys)
        self._had_service = _has_service(current)
        until = int(time.time() + self.minutes * 60)
        start = time.time()
        # Python does not call __exit__ when __enter__ raises, so a switch that fails after the
        # file was written (the tracker never confirms, a write is refused) must put the file
        # back here, or the tracker stays on the camera until the deadline.
        self._originals = originals           # from here on there is something to put back
        try:
            values = {"tracking_target": "stereo_camera", "tracking_target_until": str(until)}
            if self.independent:
                values.update({"face_tracking": "off", "stereo_camera_tracking": "on"})
            self._before_after = current, _set_service_keys(current, values)
            self._write(self._before_after[1])
            st = self._wait_for("stereo_camera", start)
            if self.independent and (st.get("face"), st.get("stereo_camera")) != ("off", "on"):
                raise TargetError(f"the tracker reports face={st.get('face')} stereo_camera="
                                  f"{st.get('stereo_camera')}, not the camera alone (status: {st})")
        except BaseException:
            self.__exit__(None, None, None)
            raise
        self.status = st
        self.log(f"tracker follows the stereo camera only ({st.get('algorithm')}"
                 + (", faces off" if self.independent else "") + ") until "
                 f"{time.strftime('%H:%M:%S', time.localtime(until))}")
        return self

    def __exit__(self, *exc):
        # Not switched (the start failed before touching the file): nothing to put back.
        if self._originals is None:
            return False
        originals, self._originals = self._originals, None   # restore once, even if called twice
        # Edit the file as it is NOW: only our keys go back to how they were, so a change the
        # Dashboard or another tool made during the run is kept (review on #2906).
        now = self._read_ini()
        before, ours = self._before_after or (None, None)
        self._write(before if now == ours else _restore_service_keys(now, originals, self._had_service))
        # Wait for what the tracker followed before the run, not always faces: a box whose ini
        # already said stereo_camera goes back to that (review on #2906). Any status with that
        # target will do, since it was a different target a moment ago.
        try:
            self._wait_for(self._before, None)
            self.log("tracker follows faces again" if self._before == "face"
                     else f"tracker follows {self._before} again, as before the run")
        except TargetError as e:
            self.log(f"WARNING: {e}")
        return False
