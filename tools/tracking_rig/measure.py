#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""One tracking-accuracy run: move the rig, record what the tracker says, score it.

It starts a command that prints the tracker's samples as NDJSON (by default
`displayxr-cli tracking calibrate --watch --json` for one viewer-tracking
provider), drives the rig with rig_feed.py's trajectory while recording both
streams, stops the command by closing its stdin, then scores the run with
tracking_accuracy.py. Everything lands in --out:

  truth.ndjson     what the rig sent
  reported.ndjson  what the tracker printed, each sample stamped with
                   "recv_ns" (when this script read it, on the rig's clock)
  score.json       tracking_accuracy's result
  chart.png        rig vs tracker over time, and the error
  summary.txt      the verdict in words

The rig only has to drive a real camera's mount for the numbers to mean
something about a real tracker. With `--provider sim-tracking` and the
provider's SOURCE=rig the tracker IS the rig, which measures the pipeline
itself (error ~0, timestamp error ~0, lag = transport from the rig through the
provider and the CLI to this script): the zero point every real score sits on.

Lag is end to end, from the arrival stamps; the tracker's own time stamps
give only its timestamp error (see tracking_accuracy.py).

With no --max-* / --min-coverage limit, or none that had a number to judge
(lag on a still rig), the verdict is UNGATED: measured, not judged. A tracker command that reports an error or exits badly after it
started fails the run whatever the numbers say. Exit 1 = FAIL, 2 = a limit given could not be
judged (or a bad command line: argparse prints a usage line), 3 = the tracker never started (no
sample within 15 s, or it reported an error first), 0 = otherwise (tracking_accuracy.exit_code).

Examples:

    # the pipeline's own zero point (SOURCE=rig, set in the CLI's environment)
    python measure.py --provider sim-tracking --env DXR_TRACKING_SIM_TRACKING_SOURCE=rig --out run1

    # a camera provider under test, while the rig moves its camera mount
    python measure.py --provider my-camera-tracker --sweep 0.12 --period 5 --out run2
"""

import argparse
import json
import os
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig_feed  # noqa: E402
import tracking_accuracy as ta  # noqa: E402


def default_cli():
    here = os.path.dirname(os.path.abspath(__file__))
    for cand in (os.path.join(here, "..", "..", "_package", "bin", "displayxr-cli.exe"),
                 os.path.join(here, "..", "..", "build", "src", "xrt", "targets", "cli", "Release", "displayxr-cli.exe"),
                 r"C:\Program Files\DisplayXR\Runtime\displayxr-cli.exe"):
        if os.path.exists(cand):
            return os.path.normpath(cand)
    return "displayxr-cli"


class Recorder:
    """Reads a child's stdout line by line into a list (and a file), on its own thread.

    Every line tracking_accuracy can read as a sample (either shape) is kept and
    stamped with recv_ns, the moment it was read, on the rig's clock. Error
    records are kept apart: before the first sample they mean "did not start",
    after it they fail the run."""

    def __init__(self, proc, path, clock=None):
        self.proc = proc
        self.clock = clock or rig_feed.now_ns
        self.lines = []
        self.hello = None
        self.error = None          # an error before the first sample
        self.late_errors = []      # errors after it
        self.f = open(path, "w", encoding="utf-8")
        self.t = threading.Thread(target=self._run, daemon=True)
        self.first_sample = threading.Event()
        self.t.start()

    def _run(self):
        for raw in self.proc.stdout:
            recv = self.clock()
            ln = raw.strip()
            if not ln:
                continue
            try:
                o = json.loads(ln)
            except ValueError:
                self.f.write(ln + "\n")
                continue
            if isinstance(o, dict) and o.get("type") == "hello":
                self.hello = o
            elif isinstance(o, dict) and o.get("type") == "error":
                if self.first_sample.is_set():
                    self.late_errors.append(o)
                else:
                    self.error = o
                    self.first_sample.set()
            elif ta.parse_line(o) is not None:
                o["recv_ns"] = recv
                ln = json.dumps(o)
                self.lines.append(ln)
                self.first_sample.set()
            self.f.write(ln + "\n")
        self.f.close()
        self.first_sample.set()


def tracker_failures(rec, exited_early, stop_timed_out, returncode):
    """Why the tracker command failed after it started (empty when it did not)."""
    why = []
    for e in rec.late_errors:
        why.append("tracker error after start: %s" % (e.get("reason") or e.get("message") or json.dumps(e)))
    if exited_early:
        why.append("tracker exited during the run (code %s)" % returncode)
    elif stop_timed_out:
        why.append("tracker did not stop within 5 s of its stdin closing")
    elif returncode not in (0, None):
        why.append("tracker exited with code %s" % returncode)
    return why


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", required=True)
    ap.add_argument("--provider", default="sim-tracking")
    ap.add_argument("--screen", default="primary", help="echoed by the CLI (providers serve the primary screen)")
    ap.add_argument("--cli", default=None, help="displayxr-cli path (default: the dev build, then Program Files)")
    ap.add_argument("--reported-cmd", default=None, help="any command printing tracker NDJSON instead of the CLI")
    ap.add_argument("--env", action="append", default=[], help="K=V for the tracker command's environment")
    ap.add_argument("--port", type=int, default=rig_feed.DEFAULT_PORT)
    ap.add_argument("--sweep", type=float, default=0.10, help="sweep half-width, metres")
    ap.add_argument("--period", type=float, default=4.0)
    ap.add_argument("--steps", default=None, help="instead of a sweep: 'x=-0.1;x=0;x=0.1'")
    ap.add_argument("--dwell", type=float, default=2.0)
    ap.add_argument("--z", type=float, default=0.6)
    ap.add_argument("--y", type=float, default=0.0)
    ap.add_argument("--ipd-mm", type=float, default=63.0)
    ap.add_argument("--duration", type=float, default=None)
    ap.add_argument("--rate", type=float, default=60.0)
    ap.add_argument("--not-tracking", default="", help="windows 'a:b' (s) where the rig reports loss")
    ap.add_argument("--silent", default="", help="windows 'a:b' (s) where the rig sends nothing")
    ap.add_argument("--max-p95-mm", type=ta.finite_float, default=None)
    ap.add_argument("--max-lag-ms", type=ta.finite_float, default=None)
    ap.add_argument("--min-coverage", type=ta.finite_float, default=None)
    ap.add_argument("--fresh-ms", type=float, default=150.0)
    ap.add_argument("--min-motion-mm", type=float, default=20.0)
    ap.add_argument("--title", default=None)
    a = ap.parse_args(argv)

    os.makedirs(a.out, exist_ok=True)
    env = dict(os.environ)
    for kv in a.env:
        k, v = kv.split("=", 1)
        env[k] = v
    if a.reported_cmd:
        cmd = a.reported_cmd
        shell = True
    else:
        cmd = [a.cli or default_cli(), "tracking", "calibrate", "--screen", a.screen, "--provider", a.provider,
               "--watch", "--json"]
        shell = False

    errlog = open(os.path.join(a.out, "tracker_stderr.log"), "w", encoding="utf-8")
    proc = subprocess.Popen(cmd, shell=shell, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=errlog, text=True, bufsize=1)
    rec = Recorder(proc, os.path.join(a.out, "reported.ndjson"))
    if not rec.first_sample.wait(15.0) or rec.error is not None:
        proc.kill()
        why = rec.error["reason"] if rec.error else "no sample within 15 s"
        errlog.close()
        with open(os.path.join(a.out, "tracker_stderr.log"), encoding="utf-8", errors="replace") as f:
            tail = f.read().strip().splitlines()[-5:]
        print("measure: the tracker did not start: %s%s" % (why, "".join("\n  " + t for t in tail)))
        return 3
    if rec.hello:
        print("measure: tracker '%s' (%s)" % (rec.hello.get("provider"), rec.hello.get("source")))

    centre = [0.0, a.y, a.z]
    if a.steps:
        cs = rig_feed.parse_steps(a.steps, centre)
        traj, dur = rig_feed.steps(cs, a.dwell), len(cs) * a.dwell
    else:
        traj, dur = rig_feed.sweep(a.sweep, a.period, centre), 3 * a.period
    traj = rig_feed.with_pauses(traj, rig_feed.parse_windows(a.not_tracking))
    duration = a.duration if a.duration is not None else dur

    feed = rig_feed.RigFeed(a.port, os.path.join(a.out, "truth.ndjson"))
    try:
        n = rig_feed.run(feed, traj, duration, a.rate, a.ipd_mm / 1000.0, rig_feed.parse_windows(a.silent))
    finally:
        feed.close()
    time.sleep(0.4)  # the tracker's tail
    exited_early = proc.poll() is not None
    stop_timed_out = False
    try:
        proc.stdin.close()  # the CLI's stop
    except Exception:
        pass
    try:
        proc.wait(5.0)
    except subprocess.TimeoutExpired:
        stop_timed_out = True
        proc.kill()
        proc.wait()
    rec.t.join(2.0)

    truth = ta.load(os.path.join(a.out, "truth.ndjson"))
    rep = ta.load(rec.lines)
    res = ta.score(truth, rep, max_p95_mm=a.max_p95_mm, max_lag_limit_ms=a.max_lag_ms, min_coverage=a.min_coverage,
                   fresh_ms=a.fresh_ms, min_motion_mm=a.min_motion_mm)
    bad = tracker_failures(rec, exited_early, stop_timed_out, proc.returncode)
    if bad:
        res["fail_reasons"] = bad + res["fail_reasons"]
        res["verdict"] = "FAIL"
    res["run"] = {"provider": a.provider, "source": (rec.hello or {}).get("source"), "poses_sent": n,
                  "duration_s": duration, "trajectory": "steps " + a.steps if a.steps else "sweep %.3f m / %.1f s" % (a.sweep, a.period)}
    with open(os.path.join(a.out, "score.json"), "w", encoding="utf-8") as f:
        json.dump(res, f, indent=2)
    title = a.title or "Tracking accuracy: %s" % ((rec.hello or {}).get("source") or a.provider)
    text = ta.summary_text(res, title)
    with open(os.path.join(a.out, "summary.txt"), "w", encoding="utf-8") as f:
        f.write(text + "\n")
    try:
        ta.chart(truth, rep, res, os.path.join(a.out, "chart.png"), title)
    except ImportError:
        pass
    print(text)
    return ta.exit_code(res)


if __name__ == "__main__":
    sys.exit(main())
