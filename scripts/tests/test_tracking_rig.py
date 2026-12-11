# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""tools/tracking_rig: the rig feeder's wire format and the accuracy scorer.

The scorer is checked against synthetic trackers whose faults are known
(a bias, a lag, noise, dropouts, false tracking): each must come back out of
the score. Pure Python, like the tools, so this runs on the lint runner.
"""

import json
import math
import os
import random
import socket
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", "tools", "tracking_rig"))
import rig_feed  # noqa: E402
import tracking_accuracy as ta  # noqa: E402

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


if __name__ == "__main__":
    unittest.main()
