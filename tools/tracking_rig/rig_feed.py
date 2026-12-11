#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Send a test rig's known viewer position to sim_tracking's SOURCE=rig.

The rig is anything that knows where the "eyes" are: a stereo camera on a
robot arm or a stage, a tripod at a measured spot, or a script. Each pose goes
to 127.0.0.1:<port> as one datagram

    DXRRIG1 <seq> <tracking 0|1> lx ly lz rx ry rz <t_ns>

(display space, metres; t_ns on the host's monotonic clock), which the
provider turns into viewer samples (src/xrt/drivers/sim_tracking/sim_tracking_rig.h).
Every pose sent is also the ground truth for tracking_accuracy.py, so a run
can log it (--log, NDJSON: {"t_ns", "tracking", "left", "right"}).

Point the provider at the rig in the environment of the process that runs it,
so nothing persists and a running service keeps its own setting:

    set DXR_TRACKING_SIM_TRACKING_SOURCE=rig      (measure.py: --env DXR_TRACKING_SIM_TRACKING_SOURCE=rig)

The persisted `displayxr-cli tracking set sim-tracking SOURCE rig` also works,
but then a running service binds port 6790 too, and the CLI that measure.py
starts cannot.

Examples:

    python rig_feed.py sweep --amplitude 0.10 --period 4 --duration 12 --log truth.ndjson
    python rig_feed.py hold --x 0.05 --z 0.55 --duration 5
    python rig_feed.py steps "x=-0.1;x=0;x=0.1,z=0.5" --dwell 2
"""

import argparse
import json
import math
import socket
import sys
import time

DEFAULT_PORT = 6790
MAGIC = "DXRRIG1"


def _qpc_clock():
    """os_monotonic_get_ns on Windows: the RAW QueryPerformanceCounter times ns per tick.
    (time.perf_counter_ns counts from process start on some Pythons, and time.monotonic_ns
    is GetTickCount64 at ~16 ms steps, so neither shares the runtime's clock.)"""
    import ctypes
    k32 = ctypes.windll.kernel32
    freq = ctypes.c_int64()
    k32.QueryPerformanceFrequency(ctypes.byref(freq))
    per_tick = 1000000000 // freq.value  # os_ns_per_qpc_tick_get (integer, as the runtime computes it)
    c = ctypes.c_int64()

    def f():
        k32.QueryPerformanceCounter(ctypes.byref(c))
        return c.value * per_tick
    return f


if sys.platform == "win32":
    now_ns = _qpc_clock()
else:
    def now_ns():
        """The host monotonic clock the runtime stamps samples with (CLOCK_MONOTONIC)."""
        return time.monotonic_ns()


def eyes_at(centre, ipd_m):
    """Left / right eye for a head centre (display space, metres), eyes level along X."""
    h = ipd_m / 2.0
    return ([centre[0] - h, centre[1], centre[2]], [centre[0] + h, centre[1], centre[2]])


def format_datagram(seq, tracking, left, right, t_ns=None):
    vals = " ".join("%.6f" % v for v in list(left) + list(right))
    s = "%s %d %d %s" % (MAGIC, seq, 1 if tracking else 0, vals)
    if t_ns is not None:
        s += " %d" % t_ns
    return s


class RigFeed:
    """A loopback UDP sender with a running sequence number and an optional truth log."""

    def __init__(self, port=DEFAULT_PORT, log_path=None):
        self.addr = ("127.0.0.1", port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.seq = 0
        self.log = open(log_path, "w", encoding="utf-8") if log_path else None

    def send(self, left, right, tracking=True, t_ns=None):
        self.seq += 1
        t = now_ns() if t_ns is None else t_ns
        self.sock.sendto(format_datagram(self.seq, tracking, left, right, t).encode("ascii"), self.addr)
        if self.log:
            self.log.write(json.dumps({"t_ns": t, "tracking": bool(tracking), "left": list(left), "right": list(right)}) + "\n")
        return t

    def close(self):
        self.sock.close()
        if self.log:
            self.log.close()
            self.log = None


# --- trajectories: functions of time (s) -> (centre [x, y, z], tracking) ---

def sweep(amplitude, period, centre):
    def f(t):
        return [centre[0] + amplitude * math.sin(2.0 * math.pi * t / period), centre[1], centre[2]], True
    return f


def hold(centre):
    def f(t):
        return list(centre), True
    return f


def parse_steps(spec, base):
    """'x=-0.1;x=0;x=0.1,z=0.5' -> list of centres (unset axes keep the base / previous step)."""
    out, cur = [], list(base)
    for part in [p for p in spec.split(";") if p.strip()]:
        for kv in part.split(","):
            k, v = kv.split("=")
            cur["xyz".index(k.strip().lower())] = float(v)
        out.append(list(cur))
    if not out:
        raise ValueError("no steps in %r" % spec)
    return out


def steps(centres, dwell):
    def f(t):
        i = min(int(t // dwell), len(centres) - 1)
        return list(centres[i]), True
    return f


def with_pauses(traj, pauses):
    """Rig reports 'not tracking' inside each (start, end) second window."""
    def f(t):
        c, tr = traj(t)
        return c, tr and not any(a <= t < b for a, b in pauses)
    return f


def run(feed, traj, duration, rate_hz, ipd_m, silent=(), clock=time.perf_counter, sleep=time.sleep):
    """Send traj at rate_hz for duration seconds. Inside a 'silent' window nothing is sent
    (a rig that stops talking, as opposed to one that says 'not tracking')."""
    t0 = clock()
    n = 0
    while True:
        t = clock() - t0
        if t >= duration:
            break
        if not any(a <= t < b for a, b in silent):
            centre, tracking = traj(t)
            left, right = eyes_at(centre, ipd_m)
            feed.send(left, right, tracking)
            n += 1
        n_next = (int(t * rate_hz) + 1) / rate_hz
        sleep(max(0.0, n_next - (clock() - t0)))
    return n


def parse_windows(s):
    """'2:3,5:5.5' -> [(2.0, 3.0), (5.0, 5.5)]"""
    out = []
    for w in [w for w in (s or "").split(",") if w.strip()]:
        a, b = w.split(":")
        out.append((float(a), float(b)))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["sweep", "hold", "steps"])
    ap.add_argument("spec", nargs="?", help="steps: 'x=-0.1;x=0;x=0.1' (metres)")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--x", type=float, default=0.0, help="centre X, metres (+right)")
    ap.add_argument("--y", type=float, default=0.0, help="centre Y, metres (+up)")
    ap.add_argument("--z", type=float, default=0.6, help="centre Z, metres (toward the viewer)")
    ap.add_argument("--ipd-mm", type=float, default=63.0, help="eye (lens) separation")
    ap.add_argument("--amplitude", type=float, default=0.10, help="sweep half-width, metres")
    ap.add_argument("--period", type=float, default=4.0, help="sweep period, seconds")
    ap.add_argument("--dwell", type=float, default=2.0, help="steps: seconds per step")
    ap.add_argument("--duration", type=float, default=None, help="seconds (default: 3 sweeps / all steps / 5 s)")
    ap.add_argument("--rate", type=float, default=60.0, help="poses per second")
    ap.add_argument("--not-tracking", default="", help="windows 'a:b,c:d' (s) where the rig reports loss")
    ap.add_argument("--silent", default="", help="windows 'a:b' (s) where the rig sends nothing")
    ap.add_argument("--log", help="write the truth as NDJSON")
    a = ap.parse_args(argv)

    centre = [a.x, a.y, a.z]
    if a.mode == "sweep":
        traj, dur = sweep(a.amplitude, a.period, centre), 3 * a.period
    elif a.mode == "hold":
        traj, dur = hold(centre), 5.0
    else:
        if not a.spec:
            ap.error("steps needs a spec, e.g. 'x=-0.1;x=0;x=0.1'")
        cs = parse_steps(a.spec, centre)
        traj, dur = steps(cs, a.dwell), len(cs) * a.dwell
    traj = with_pauses(traj, parse_windows(a.not_tracking))
    duration = a.duration if a.duration is not None else dur

    feed = RigFeed(a.port, a.log)
    try:
        n = run(feed, traj, duration, a.rate, a.ipd_mm / 1000.0, parse_windows(a.silent))
    except KeyboardInterrupt:
        n = feed.seq
    finally:
        feed.close()
    print("rig_feed: sent %d poses to 127.0.0.1:%d over %.1f s%s" % (n, a.port, duration, (" (truth in %s)" % a.log) if a.log else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
