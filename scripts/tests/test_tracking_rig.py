# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""tools/tracking_rig: the rig feeder's wire format and the accuracy scorer.

The scorer is checked against synthetic trackers whose faults are known
(a bias, a lag, noise, dropouts, false tracking): each must come back out of
the score. Pure Python, like the tools, so this runs on the lint runner.
"""

import ctypes
import json
import math
import os
import random
import re
import subprocess
import socket
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", "tools", "tracking_rig"))
import measure  # noqa: E402
import provider_host  # noqa: E402
import rig_feed  # noqa: E402
import tracking_accuracy as ta  # noqa: E402

REPO = os.path.join(os.path.dirname(__file__), "..", "..")

MS = 1000000


def truth_sweep(seconds=8.0, rate=60.0, amp=0.10, period=4.0, z=0.6, ipd=0.063, lost=()):
    out = []
    for i in range(int(seconds * rate)):
        t = i / rate
        x = amp * math.sin(2 * math.pi * t / period)
        l, r = rig_feed.eyes_at([x, 0.0, z], ipd)
        tracking = not any(a <= t < b for a, b in lost)
        out.append(ta.Sample(int(t * 1e9) + 10**12, tracking, l, r))
    return out


def fake_tracker(truth, lag_ms=0.0, bias=(0, 0, 0), noise_mm=0.0, rate=90.0, drop=(), false_on=(), seed=1):
    """What a tracker would report: truth delayed by lag, offset by bias, plus noise, at its own rate."""
    rnd = random.Random(seed)
    T = ta.Truth(truth)
    t0, t1 = truth[0].t, truth[-1].t
    out = []
    k = 0
    while True:
        t = t0 + int(k * 1e9 / rate)
        k += 1
        if t > t1:
            break
        g = T.at(t - int(lag_ms * MS))
        if g is None:
            continue
        rel = (t - t0) / 1e9
        trk = g[0] and not any(a <= rel < b for a, b in drop)
        if any(a <= rel < b for a, b in false_on):
            trk = True
        n = lambda: [rnd.gauss(0, noise_mm / 1000.0 / math.sqrt(3)) for _ in range(3)]
        l = [g[1][i] + bias[i] + e for i, e in enumerate(n())]
        r = [g[2][i] + bias[i] + e for i, e in enumerate(n())]
        out.append(ta.Sample(t, trk, l, r))
    return out


class TestWire(unittest.TestCase):
    def test_datagram_matches_the_c_parser_shape(self):
        s = rig_feed.format_datagram(3, True, [-0.0315, 0.0, 0.6], [0.0315, 0.0, 0.6], 123)
        self.assertEqual(s, "DXRRIG1 3 1 -0.031500 0.000000 0.600000 0.031500 0.000000 0.600000 123")
        self.assertTrue(rig_feed.format_datagram(1, False, [0] * 3, [0] * 3).startswith("DXRRIG1 1 0 "))

    def test_feed_sends_and_logs(self):
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        rx.bind(("127.0.0.1", 0))
        rx.settimeout(2.0)
        port = rx.getsockname()[1]
        log = os.path.join(os.path.dirname(__file__), "_tmp_rig_truth.ndjson")
        try:
            f = rig_feed.RigFeed(port, log)
            f.send([0.0, 0.0, 0.6], [0.063, 0.0, 0.6], True, t_ns=42)
            f.send([0.0, 0.0, 0.6], [0.063, 0.0, 0.6], False, t_ns=43)
            f.close()
            self.assertEqual(rx.recv(512).decode().split()[:3], ["DXRRIG1", "1", "1"])
            self.assertEqual(rx.recv(512).decode().split()[:3], ["DXRRIG1", "2", "0"])
            got = ta.load(log)
            self.assertEqual([s.t for s in got], [42, 43])
            self.assertEqual([s.tracking for s in got], [True, False])
        finally:
            rx.close()
            if os.path.exists(log):
                os.remove(log)

    def test_trajectories(self):
        c = rig_feed.parse_steps("x=-0.1;x=0;x=0.1,z=0.5", [0.0, 0.0, 0.6])
        self.assertEqual(c, [[-0.1, 0.0, 0.6], [0.0, 0.0, 0.6], [0.1, 0.0, 0.5]])
        f = rig_feed.steps(c, 2.0)
        self.assertEqual(f(4.5)[0], [0.1, 0.0, 0.5])
        self.assertEqual(f(99)[0], [0.1, 0.0, 0.5])
        p = rig_feed.with_pauses(rig_feed.hold([0, 0, 0.6]), [(1.0, 2.0)])
        self.assertTrue(p(0.5)[1])
        self.assertFalse(p(1.5)[1])
        self.assertEqual(rig_feed.parse_windows("2:3,5:5.5"), [(2.0, 3.0), (5.0, 5.5)])

    def test_run_skips_silent_windows(self):
        sent = []

        class F:
            def send(self, l, r, tr):
                sent.append(tr)
        clock = {"t": 0.0}
        n = rig_feed.run(F(), rig_feed.hold([0, 0, 0.6]), 1.0, 10.0, 0.063, silent=[(0.3, 0.6)],
                         clock=lambda: clock["t"], sleep=lambda s: clock.__setitem__("t", clock["t"] + max(s, 1e-3)))
        self.assertEqual(n, len(sent))
        self.assertTrue(6 <= n <= 8, n)  # 10 slots, 3 silent


class TestScore(unittest.TestCase):
    def test_perfect_tracker(self):
        tr = truth_sweep()
        res = ta.score(tr, fake_tracker(tr), max_p95_mm=1.0)
        self.assertEqual(res["verdict"], "PASS")
        self.assertLess(res["error"]["both"]["p95_mm"], 0.1)
        self.assertAlmostEqual(res["lag_ms"], 0.0, delta=0.5)
        self.assertEqual(res["coverage"], 1.0)

    def test_recovers_bias(self):
        tr = truth_sweep()
        res = ta.score(tr, fake_tracker(tr, bias=(0.005, -0.002, 0.010)))
        b = res["error"]["both"]["bias_mm"]
        self.assertAlmostEqual(b[0], 5.0, delta=0.1)
        self.assertAlmostEqual(b[1], -2.0, delta=0.1)
        self.assertAlmostEqual(b[2], 10.0, delta=0.1)
        self.assertAlmostEqual(res["error"]["both"]["median_mm"], math.sqrt(25 + 4 + 100), delta=0.2)

    def test_recovers_lag_and_separates_served_error(self):
        tr = truth_sweep()
        res = ta.score(tr, fake_tracker(tr, lag_ms=40.0))
        self.assertAlmostEqual(res["lag_ms"], 40.0, delta=1.0)
        # With the lag removed the position is right; as served (lag in) it is not.
        self.assertLess(res["error"]["both"]["p95_mm"], 1.0)
        self.assertGreater(res["served_error"]["both"]["p95_mm"], 5.0)

    def test_noise_shows_in_spread_not_bias(self):
        tr = truth_sweep(seconds=10)
        res = ta.score(tr, fake_tracker(tr, noise_mm=3.0))
        e = res["error"]["both"]
        self.assertLess(max(abs(v) for v in e["bias_mm"]), 0.6)
        self.assertAlmostEqual(e["rms_mm"], 3.0, delta=0.4)

    def test_coverage_and_false_tracking(self):
        tr = truth_sweep(seconds=10, lost=[(6.0, 8.0)])
        rep = fake_tracker(tr, drop=[(1.0, 3.0)], false_on=[(6.0, 7.0)])
        res = ta.score(tr, rep, lag_ns=0)
        # Rig tracks 8 of 10 s; the tracker drops 2 of those 8 -> 75 %.
        self.assertAlmostEqual(res["coverage"], 0.75, delta=0.02)
        # Rig lost for 2 s; the tracker claims tracking for 1 of them -> 50 %.
        self.assertAlmostEqual(res["false_tracking"], 0.5, delta=0.03)

    def test_error_by_screen_zone(self):
        tr = truth_sweep()
        rep = fake_tracker(tr)
        for s in rep:  # the tracker goes wrong only right of +5 cm
            if 0.5 * (s.left[0] + s.right[0]) > 0.05:
                s.left[0] += 0.008
                s.right[0] += 0.008
        res = ta.score(tr, rep, lag_ns=0)
        zones = {z["x_from_m"]: z["p95_mm"] for z in res["by_x"]}
        self.assertGreater(zones[0.05], 7.0)
        self.assertLess(zones[-0.1], 0.5)

    def test_thresholds_fail_with_reasons(self):
        tr = truth_sweep()
        res = ta.score(tr, fake_tracker(tr, lag_ms=80, bias=(0.02, 0, 0)), max_p95_mm=10, max_lag_limit_ms=50)
        self.assertEqual(res["verdict"], "FAIL")
        self.assertEqual(len(res["fail_reasons"]), 2)

    def test_no_overlap_is_a_fail_not_a_crash(self):
        tr = truth_sweep(seconds=2)
        rep = [ta.Sample(s.t + 10**12, True, s.left, s.right) for s in tr]
        res = ta.score(tr, rep)
        self.assertEqual(res["verdict"], "FAIL")
        self.assertIsNone(res["lag_ms"])

    def test_reads_the_cli_sample_shape(self):
        lines = [
            json.dumps({"type": "hello", "provider": "x"}),
            json.dumps({"type": "sample", "seq": 1, "capture_ns": 5, "tracking": True,
                        "display": {"left_eye": [0, 0, 0.6], "right_eye": [0.063, 0, 0.6]}, "camera": None}),
            json.dumps({"t_ns": 4, "tracking": False, "left": [0, 0, 0.6], "right": [0.063, 0, 0.6]}),
            "not json",
        ]
        got = ta.load(lines)
        self.assertEqual([s.t for s in got], [4, 5])
        self.assertEqual([s.tracking for s in got], [False, True])

    def test_truth_does_not_bridge_gaps(self):
        a = ta.Sample(0, True, [0, 0, 0], [0, 0, 0])
        b = ta.Sample(500 * MS, True, [1, 0, 0], [1, 0, 0])
        T = ta.Truth([a, b])
        self.assertIsNone(T.at(250 * MS))
        T = ta.Truth([a, b], max_gap_ns=10**9)
        self.assertAlmostEqual(T.at(250 * MS)[1][0], 0.5)


class TestVerdictAndTiming(unittest.TestCase):
    """The review's cases: no limits, a silent tracker, arrival lag, a still rig."""

    def test_no_limits_is_ungated_not_pass(self):
        tr = truth_sweep()
        bad = fake_tracker(tr, bias=(0.3, 0, 0), drop=[(0.2, 7.9)])
        res = ta.score(tr, bad)
        self.assertEqual(res["verdict"], "UNGATED")
        self.assertIn("measured, not judged", ta.summary_text(res))

    def test_silence_counts_as_not_tracking(self):
        tr = truth_sweep(seconds=10)
        rep = [s for s in fake_tracker(tr) if s.t - tr[0].t < 10**9]  # reports only in the first second
        res = ta.score(tr, rep, lag_ns=0, min_coverage=0.95)
        self.assertAlmostEqual(res["coverage"], 0.1, delta=0.02)
        self.assertEqual(res["verdict"], "FAIL")

    def test_lag_comes_from_arrival_not_the_tracker_stamp(self):
        tr = truth_sweep()
        rep = fake_tracker(tr)  # perfect stamps...
        for s in rep:
            s.recv = s.t + 200 * MS  # ...delivered 200 ms late
        res = ta.score(tr, rep, max_lag_limit_ms=50)
        self.assertEqual(res["lag_basis"], "arrival")
        self.assertAlmostEqual(res["lag_ms"], 200.0, delta=1.0)
        self.assertAlmostEqual(res["timestamp_error_ms"], 0.0, delta=0.5)
        self.assertLess(res["error"]["both"]["p95_mm"], 0.1)        # right about where, at its stamp
        self.assertGreater(res["served_error"]["both"]["p95_mm"], 20)  # late as served
        self.assertEqual(res["verdict"], "FAIL")

    def test_without_arrival_the_lag_says_it_is_from_stamps(self):
        tr = truth_sweep()
        res = ta.score(tr, fake_tracker(tr, lag_ms=40.0))
        self.assertEqual(res["lag_basis"], "capture")
        self.assertIn("own time stamps", ta.summary_text(res))

    def test_still_rig_has_no_lag(self):
        hold = [ta.Sample(10**12 + i * 16 * MS, True, *rig_feed.eyes_at([0.02, 0, 0.6], 0.063)) for i in range(300)]
        rep = [ta.Sample(s.t, True, s.left, s.right, s.t + 5 * MS) for s in hold]
        res = ta.score(hold, rep, max_lag_limit_ms=10, max_p95_mm=1)
        self.assertIsNone(res["lag_ms"])
        self.assertIsNone(res["timestamp_error_ms"])
        self.assertIn("no timing signal", res["lag_note"])
        self.assertEqual(res["verdict"], "PASS")        # judged on the p95 limit alone
        self.assertEqual((res["judged"], res["not_judged"]), (["p95 error"], ["lag"]))
        self.assertIn("not judged (no number to judge): lag", ta.summary_text(res))

    def test_only_an_unjudgeable_limit_is_ungated_not_pass(self):
        # #3000 follow-up: a lag limit on a still rig has nothing to judge, so the run is not a PASS
        hold = [ta.Sample(10**12 + i * 16 * MS, True, *rig_feed.eyes_at([0.02, 0, 0.6], 0.063)) for i in range(300)]
        rep = [ta.Sample(s.t, True, s.left, s.right, s.t + 5 * MS) for s in hold]
        res = ta.score(hold, rep, max_lag_limit_ms=10)
        self.assertIsNone(res["lag_ms"])
        self.assertEqual(res["verdict"], "UNGATED")
        self.assertEqual(res["not_judged"], ["lag"])
        text = ta.summary_text(res)
        self.assertIn("not judged (no number to judge): lag", text)
        self.assertNotIn("no limits given", text)

    def test_an_unjudged_limit_exits_2_not_0(self):
        # review on #3003: UNGATED (or PASS with a limit left unjudged) must not exit 0
        hold = [ta.Sample(10**12 + i * 16 * MS, True, *rig_feed.eyes_at([0.02, 0, 0.6], 0.063)) for i in range(300)]
        rep = [ta.Sample(s.t, True, s.left, s.right, s.t + 5 * MS) for s in hold]
        self.assertEqual(ta.exit_code(ta.score(hold, rep, max_lag_limit_ms=10)), 2)                # UNGATED
        self.assertEqual(ta.exit_code(ta.score(hold, rep, max_lag_limit_ms=10, max_p95_mm=1)), 2)  # PASS, lag unjudged
        self.assertEqual(ta.exit_code(ta.score(hold, rep, max_p95_mm=1)), 0)                       # PASS, all judged
        self.assertEqual(ta.exit_code(ta.score(hold, rep)), 0)                                     # no limits given
        off = [ta.Sample(s.t, True, *rig_feed.eyes_at([0.03, 0, 0.6], 0.063), s.t + 5 * MS) for s in hold]  # 10 mm off
        self.assertEqual(ta.exit_code(ta.score(hold, off, max_p95_mm=1, max_lag_limit_ms=10)), 1)  # FAIL wins

    def test_a_nan_number_is_not_judged_not_a_pass(self):
        # review on #3003: NaN > limit is False, so a NaN p95 (a NaN eye in the tracker's
        # samples; Python's json reads NaN) used to judge the run a PASS, exit 0
        hold = [ta.Sample(10**12 + i * 16 * MS, True, *rig_feed.eyes_at([0.02, 0, 0.6], 0.063)) for i in range(300)]
        nan = (float("nan"),) * 3
        rep = [ta.Sample(s.t, True, nan, nan, s.t + 5 * MS) for s in hold]
        res = ta.score(hold, rep, max_p95_mm=1)
        self.assertTrue(math.isnan(res["error"]["both"]["p95_mm"]))
        self.assertEqual(res["verdict"], "UNGATED")
        self.assertEqual(res["not_judged"], ["p95 error"])
        self.assertEqual(ta.exit_code(res), 2)

    def test_a_non_finite_limit_is_refused(self):
        # review on #3003: --max-p95-mm nan passed a run that was 10 mm off
        tr = truth_sweep()
        for bad in (float("nan"), float("inf")):
            with self.assertRaises(ValueError):
                ta.score(tr, fake_tracker(tr), max_p95_mm=bad)
        for argv in (["--max-p95-mm", "nan"], ["--max-lag-ms", "inf"], ["--min-coverage", "-inf"]):
            with self.assertRaises(SystemExit) as cm, open(os.devnull, "w") as null:
                old, sys.stderr = sys.stderr, null
                try:
                    ta.main(["truth.ndjson", "reported.ndjson"] + argv)
                finally:
                    sys.stderr = old
            self.assertEqual(cm.exception.code, 2)          # argparse refuses it before any file is read
        self.assertEqual(ta.finite_float("1.5"), 1.5)

    def test_the_headline_says_which_limit_was_not_judged(self):
        # review on #3003: with exit 2, the first line alone should say why
        hold = [ta.Sample(10**12 + i * 16 * MS, True, *rig_feed.eyes_at([0.02, 0, 0.6], 0.063)) for i in range(300)]
        rep = [ta.Sample(s.t, True, s.left, s.right, s.t + 5 * MS) for s in hold]
        first = ta.summary_text(ta.score(hold, rep, max_lag_limit_ms=10, max_p95_mm=1)).splitlines()[0]
        self.assertEqual(first, "tracking accuracy: PASS (lag not judged)")
        first = ta.summary_text(ta.score(hold, rep, max_p95_mm=1)).splitlines()[0]
        self.assertEqual(first, "tracking accuracy: PASS")
        first = ta.summary_text(ta.score(hold, rep, max_lag_limit_ms=10)).splitlines()[0]
        self.assertEqual(first, "tracking accuracy: UNGATED")      # the not-judged line follows

    def test_a_coverage_limit_with_no_coverage_is_not_judged(self):
        tr = truth_sweep()
        res = ta.score(tr, fake_tracker(tr), min_coverage=0.9)
        self.assertIsNotNone(res["coverage"])
        self.assertEqual(res["verdict"], "PASS")
        # the same gate on a run whose coverage could not be counted
        from unittest import mock
        with mock.patch.object(ta, "coverage_on_grid", lambda *a, **k: (None, None)):
            res_none = ta.score(tr, fake_tracker(tr), min_coverage=0.9)
        self.assertEqual(res_none["verdict"], "UNGATED")
        self.assertEqual(res_none["not_judged"], ["coverage"])

    def test_flat_error_resolves_to_zero_shift(self):
        hold = [ta.Sample(10**12 + i * 16 * MS, True, *rig_feed.eyes_at([0, 0, 0.6], 0.063)) for i in range(300)]
        self.assertEqual(ta.estimate_lag(ta.Truth(hold), hold), 0)

    def test_identical_logs_score_clean_at_loss_edges(self):
        tr = truth_sweep(seconds=6, lost=[(2.0, 3.0)])
        res = ta.score(tr, [ta.Sample(s.t, s.tracking, s.left, s.right, s.t) for s in tr])
        self.assertEqual(res["coverage"], 1.0)
        self.assertEqual(res["false_tracking"], 0.0)

    def test_exact_lookup_ignores_the_next_sample(self):
        a = ta.Sample(0, True, [0, 0, 0], [0, 0, 0])
        b = ta.Sample(500 * MS, False, [1, 0, 0], [1, 0, 0])
        self.assertTrue(ta.Truth([a, b]).at(0)[0])
        self.assertTrue(ta.Truth([a, b], max_gap_ns=10).at(0)[0])  # also right before a gap


class FakeProc:
    def __init__(self, lines):
        self.stdout = iter(lines)


class TestMeasureRecorder(unittest.TestCase):
    def record(self, lines):
        d = tempfile.mkdtemp()
        clock = iter(range(1000, 10**6, 10))
        rec = measure.Recorder(FakeProc(lines), os.path.join(d, "r.ndjson"), clock=lambda: next(clock))
        rec.t.join(5)
        return rec

    def test_both_sample_shapes_are_kept_and_stamped(self):
        rec = self.record([
            json.dumps({"type": "hello", "provider": "x"}) + "\n",
            json.dumps({"t_ns": 4, "tracking": True, "left": [0, 0, 0.6], "right": [0.06, 0, 0.6]}) + "\n",
            json.dumps({"type": "sample", "capture_ns": 5, "display": {"left_eye": [0, 0, 0.6],
                                                                     "right_eye": [0.06, 0, 0.6]}}) + "\n",
        ])
        self.assertTrue(rec.first_sample.is_set())
        got = ta.load(rec.lines)
        self.assertEqual(len(got), 2)
        self.assertTrue(all(s.recv is not None for s in got))

    def test_an_error_after_start_fails_the_run(self):
        rec = self.record([
            json.dumps({"t_ns": 4, "tracking": True, "left": [0, 0, 0.6], "right": [0.06, 0, 0.6]}) + "\n",
            json.dumps({"type": "error", "reason": "camera lost"}) + "\n",
        ])
        self.assertIsNone(rec.error)
        why = measure.tracker_failures(rec, False, False, 0)
        self.assertEqual(len(why), 1)
        self.assertIn("camera lost", why[0])

    def test_bad_exits_fail_the_run(self):
        rec = self.record([])
        self.assertEqual(measure.tracker_failures(rec, False, False, 0), [])
        self.assertIn("exited during", measure.tracker_failures(rec, True, False, 2)[0])
        self.assertIn("did not stop", measure.tracker_failures(rec, False, True, -9)[0])
        self.assertIn("code 3", measure.tracker_failures(rec, False, False, 3)[0])


@unittest.skipUnless(ctypes.sizeof(ctypes.c_void_p) == 8, "the pinned layout is the 64-bit one")
class TestProviderHostLayout(unittest.TestCase):
    """provider_host.py's ctypes structs against the numbers the C test asserts on the header."""

    def test_ctypes_matches_the_header_asserts(self):
        with open(os.path.join(REPO, "tests", "tests_sim_tracking_rig.cpp"), encoding="utf-8") as f:
            src = f.read()
        block = src.split("PROVIDER_HOST_LAYOUT_BEGIN", 1)[1].split("PROVIDER_HOST_LAYOUT_END", 1)[0]
        cls = {"xrt_tracking_camera_sample": provider_host.CameraSample,
               "xrt_tracking_viewer_sample": provider_host.ViewerSample,
               "xrt_tracking_sink": provider_host.Sink,
               "xrt_tracking_host_display_geometry": provider_host.Geometry,
               "xrt_tracking_plugin_host_iface": provider_host.HostIface,
               "xrt_tracking_provider_info": provider_host.ProviderInfo,
               "xrt_tracking_plugin_iface": provider_host.PluginIface}
        n = 0
        for name, val in re.findall(r"sizeof\((\w+)\) == (\d+)", block):
            self.assertEqual(ctypes.sizeof(cls[name]), int(val), name)
            n += 1
        for name, field, val in re.findall(r"offsetof\((\w+), (\w+)\) == (\d+)", block):
            self.assertEqual(getattr(cls[name], field).offset, int(val), "%s.%s" % (name, field))
            n += 1
        # every mirrored field is pinned
        self.assertEqual(n, sum(len(c._fields_) for c in cls.values()) + len(cls) - 1)


class TestMirrorMarkers(unittest.TestCase):
    """The generated marker table is what the generator writes."""

    def test_table_is_up_to_date(self):
        run = subprocess.run([sys.executable, os.path.join(REPO, "tools", "tracking_rig", "gen_mirror_markers.py"),
                              "--check"], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
