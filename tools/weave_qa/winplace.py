# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Put the pattern app's window on the 3D panel (the primary monitor) as soon as it appears.

The cube app creates its window where Windows chooses (with a second screen on, often the
screen the launching terminal is on) and then goes fullscreen on whichever monitor the window
is nearest. Moving the window onto the primary monitor before that keeps the test on the panel.
"""
import ctypes
import ctypes.wintypes as w
import threading
import time

_u = ctypes.windll.user32
try:
    _u.SetProcessDPIAware()
except Exception:  # noqa: BLE001
    pass


def _windows_of(pid):
    found = []
    proc = ctypes.WINFUNCTYPE(ctypes.c_bool, w.HWND, w.LPARAM)

    def cb(h, _l):
        p = w.DWORD()
        _u.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid and _u.IsWindowVisible(h):
            found.append(h)
        return True
    _u.EnumWindows(proc(cb), 0)
    return found


def _on_primary(h):
    r = w.RECT()
    _u.GetWindowRect(h, ctypes.byref(r))
    cx, cy = (r.left + r.right) // 2, (r.top + r.bottom) // 2
    return 0 <= cx < _u.GetSystemMetrics(0) and 0 <= cy < _u.GetSystemMetrics(1)


def keep_on_primary(pid, seconds=15.0, log=print):
    """Background: for `seconds`, move any window of `pid` that is off the primary monitor onto it."""
    def run():
        t_end, moved = time.time() + seconds, 0
        while time.time() < t_end:
            for h in _windows_of(pid):
                if not _on_primary(h):
                    r = w.RECT()
                    _u.GetWindowRect(h, ctypes.byref(r))
                    wd, ht = r.right - r.left, r.bottom - r.top
                    sw, sh = _u.GetSystemMetrics(0), _u.GetSystemMetrics(1)
                    wd, ht = min(wd, sw), min(ht, sh)
                    _u.SetWindowPos(h, None, (sw - wd) // 2, (sh - ht) // 2, wd, ht, 0x0014)  # NOZORDER|NOACTIVATE
                    moved += 1
                    if moved == 1:
                        log("moved the pattern app onto the 3D panel (primary monitor)")
            time.sleep(0.01)
    t = threading.Thread(target=run, daemon=True)
    t.start()
    return t


def primary_startupinfo():
    """A STARTUPINFO that makes the child's first default-placed window open on the primary
    monitor (STARTF_MONITOR: hStdOutput carries an HMONITOR), so it never has to be moved."""
    import subprocess
    _u.MonitorFromPoint.restype = w.HMONITOR
    mon = _u.MonitorFromPoint(w.POINT(0, 0), 1)  # MONITOR_DEFAULTTOPRIMARY
    si = subprocess.STARTUPINFO()
    si.dwFlags |= 0x00000400                      # STARTF_MONITOR
    si.hStdOutput = mon
    return si
