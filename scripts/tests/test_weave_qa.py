#!/usr/bin/env python3
"""Unit tests for tools/weave_qa's hardware-free parts.

Hermetic, standard library only:
  - leiasr_target: the [Service] ini edit, and the switch against a fake SR Eye Tracker
    (a thread that answers ini changes with tracking_target.status, as LeiaSR#948 does);
  - positioner: display-mm -> GRBL G-code against a fake serial port, and the kinds.
The image analysis (OpenCV) has its own fake-camera self-test:
    python tools/weave_qa/analyse.py --selftest

    python3 scripts/tests/test_weave_qa.py
"""
from __future__ import annotations

import os
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools" / "weave_qa"))

import leiasr_target  # noqa: E402
import positioner  # noqa: E402


def read(path):
    with open(path) as f:
        return f.read()


class ServiceKeys(unittest.TestCase):
    def test_adds_a_service_section_to_an_empty_file(self):
        out = leiasr_target._set_service_keys("", {"tracking_target": "stereo_camera"})
        self.assertIn("[Service]\ntracking_target = stereo_camera\n", out)

    def test_replaces_keys_in_place_and_keeps_everything_else(self):
        text = ("; comment\n[Weaver]\npattern = 1\n[Service]\nallow_network_clients = off\n"
                "tracking_target = face\n[AntiCrosstalk]\nxfactor_dc = 0.02\n")
        out = leiasr_target._set_service_keys(text, {"tracking_target": "stereo_camera",
                                                     "tracking_target_until": "123"})
        self.assertIn("; comment\n[Weaver]\npattern = 1\n[Service]\nallow_network_clients = off\n", out)
        self.assertIn("tracking_target = stereo_camera\ntracking_target_until = 123\n[AntiCrosstalk]", out)
        self.assertEqual(out.count("tracking_target ="), 1)
        self.assertIn("xfactor_dc = 0.02", out)

    def test_appends_to_a_service_section_at_the_end(self):
        out = leiasr_target._set_service_keys("[Service]\nallow_network_clients = off\n",
                                              {"tracking_target": "stereo_camera"})
        self.assertTrue(out.endswith("allow_network_clients = off\ntracking_target = stereo_camera\n"))


class FakeTracker(threading.Thread):
    """Answers ini edits the way SR Eye Tracker with LeiaSR#948 does."""

    def __init__(self, config_dir, delay_s=0.2):
        super().__init__(daemon=True)
        self.dir, self.delay_s, self.stop = config_dir, delay_s, False
        self.write("face")

    def write(self, target):
        with open(os.path.join(self.dir, "tracking_target.status"), "w") as f:
            f.write(f"target={target}\nalgorithm={'STEREOCAM' if target == 'stereo_camera' else 'MPO'}\n"
                    f"since={time.time():.3f}\n")

    def run(self):
        last = None
        while not self.stop:
            try:
                text = read(os.path.join(self.dir, "sr_config.ini"))
            except OSError:
                text = ""
            want = "stereo_camera" if "tracking_target = stereo_camera" in text else "face"
            if want != last:
                time.sleep(self.delay_s)
                self.write(want)
                last = want
            time.sleep(0.02)


class StereoCameraTarget(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = os.path.join(self.tmp.name, "config")
        os.makedirs(self.dir)
        self.original = "[Weaver]\npattern = 1\n"
        with open(os.path.join(self.dir, "sr_config.ini"), "w") as f:
            f.write(self.original)

    def tearDown(self):
        self.tmp.cleanup()

    def test_switches_and_restores_the_file_exactly(self):
        tracker = FakeTracker(self.dir)
        tracker.start()
        try:
            with leiasr_target.StereoCameraTarget(minutes=5, config_dir=self.dir, log=lambda *_: None):
                text = read(os.path.join(self.dir, "sr_config.ini"))
                self.assertIn("tracking_target = stereo_camera", text)
                until = int(text.split("tracking_target_until = ")[1].split()[0])
                self.assertAlmostEqual(until, time.time() + 300, delta=5)
                self.assertEqual(leiasr_target.read_status(self.dir)["target"], "stereo_camera")
            self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), self.original)
            self.assertEqual(leiasr_target.read_status(self.dir)["target"], "face")
        finally:
            tracker.stop = True

    def test_restores_after_an_exception(self):
        tracker = FakeTracker(self.dir)
        tracker.start()
        try:
            with self.assertRaises(KeyError):
                with leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None):
                    raise KeyError("capture failed")
            self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), self.original)
        finally:
            tracker.stop = True

    def test_a_tracker_that_does_not_follow_is_reported_not_waited_for(self):
        with self.assertRaises(leiasr_target.TargetError) as e:
            with leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None):
                pass
        self.assertIn("LEIASR_LIVE_TRACKING_TARGET", str(e.exception))
        self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), self.original)

    def test_a_switch_that_never_comes_times_out(self):
        FakeTracker(self.dir)   # writes face once, never answers
        t = leiasr_target.StereoCameraTarget(config_dir=self.dir, timeout_s=0.5, log=lambda *_: None)
        with self.assertRaises(leiasr_target.TargetError):
            t.__enter__()
        t.__exit__(None, None, None)
        self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), self.original)


class FakeGrbl:
    """A serial port that answers like GRBL 1.1 and records what it was sent."""

    def __init__(self):
        self.sent, self.replies = [], []

    def write(self, data):
        text = data.decode()
        if text == "?":
            self.replies.append("<Idle|MPos:0.000,0.000,0.000|FS:0,0>")
            return
        for line in filter(None, (l.strip() for l in text.splitlines())):
            self.sent.append(line)
            self.replies.append("ok")

    def readline(self):
        return (self.replies.pop(0) + "\r\n").encode() if self.replies else b""

    def reset_input_buffer(self):
        self.replies.clear()

    def close(self):
        pass


class Grbl(unittest.TestCase):
    def make(self, **kw):
        self.port = FakeGrbl()
        return positioner.GrblPositioner("FAKE", serial_factory=lambda: self.port, log=lambda *_: None, **kw)

    def test_setup_clears_the_alarm_and_sets_mm_absolute(self):
        self.make()
        self.assertEqual(self.port.sent[:2], ["$X", "G21 G90"])

    def test_display_mm_map_to_machine_axes_with_origin_and_sign(self):
        g = self.make(axes={"x": "X", "z": "Y"}, origin={"x": -300, "z": 400}, sign={"z": -1}, feed_mm_min=1200)
        g.move_to(x=-150, z=600)
        self.assertEqual(self.port.sent[-1], "G1 X150.000 Y-200.000 F1200")

    def test_an_axis_the_machine_lacks_is_not_sent(self):
        g = self.make(axes={"x": "X"})
        before = list(self.port.sent)
        g.move_to(y=50)
        self.assertEqual(self.port.sent, before)

    def test_home(self):
        g = self.make()
        g.home()
        self.assertEqual(self.port.sent[-1], "$H")


class Kinds(unittest.TestCase):
    def test_open(self):
        self.assertIsInstance(positioner.open_positioner("none"), positioner.NoPositioner)
        self.assertIsInstance(positioner.open_positioner("sim", log=lambda *_: None), positioner.SimPositioner)
        self.assertIsInstance(positioner.open_positioner("manual"), positioner.ManualPositioner)
        with self.assertRaises(ValueError):
            positioner.open_positioner("grbl")
        with self.assertRaises(ValueError):
            positioner.open_positioner("teleport")

    def test_manual_asks_with_the_display_position(self):
        asked = []
        positioner.ManualPositioner(ask=asked.append).move_to(x=-150, z=600)
        self.assertIn("x = -150 mm, z = +600 mm", asked[0])


try:
    import cv2  # noqa: F401
    import numpy  # noqa: F401
    HAVE_CV = True
except ImportError:
    HAVE_CV = False


@unittest.skipUnless(HAVE_CV, "sweep geometry needs numpy and opencv-python")
class SweepGeometry(unittest.TestCase):
    """sweep.py: camera position from the screen's corner markers, no camera needed."""

    def _project(self, C, f=3000.0, size=(3840, 2160)):
        import numpy as np
        import sweep
        R = sweep._look_at(np.asarray(C, float))
        t = -R @ np.asarray(C, float)
        K = np.array([[f, 0, size[0] / 2], [0, f, size[1] / 2], [0, 0, 1.0]])
        obj = sweep.object_points_mm([0, 1, 2, 3], sweep.PANEL_MM)
        corners = {}
        for i, P in obj.items():
            p = (K @ (R @ P.T + t[:, None])).T
            corners[i] = p[:, :2] / p[:, 2:]
        return corners, size

    def test_position_and_focal_read_back(self):
        import numpy as np
        import sweep
        fs = []
        for C in ((-200.0, 50.0, 550.0), (150.0, -40.0, 700.0)):
            corners, size = self._project(C)
            src = np.vstack([sweep.an.marker_corners_display([0, 1, 2, 3])[i] for i in range(4)])
            dst = np.vstack([corners[i] for i in range(4)])
            Hm, _ = __import__("cv2").findHomography(src, dst)
            fs += sweep.focal_from_homography(Hm, size)
            pos = sweep.lens_position("A", [0, 1, 2, 3], corners, 3000.0, size, sweep.PANEL_MM)
            np.testing.assert_allclose(pos, C, atol=2.0)
        self.assertAlmostEqual(float(np.median(fs)), 3000.0, delta=60)

    def test_a_frame_caught_mid_swap_is_dropped(self):
        import cv2
        import numpy as np
        import sweep
        img = np.full((800, 1600), 255, np.uint8)
        for k, mid in enumerate((0, 1, 4, 5)):          # two A markers, two B markers
            img[100:300, 100 + 350 * k:300 + 350 * k] = cv2.aruco.generateImageMarker(sweep.gp.DICT, mid, 200)
        self.assertIsNone(sweep.detect(img))


@unittest.skipUnless(HAVE_CV, "the sweep filters need numpy and opencv-python")
class OptionalFilters(unittest.TestCase):
    """sweep.apply_filters: off by default, and each filter does only its own job."""

    @staticmethod
    def _rec(lens="L", sharp_min=0.35, corner_x=100.0, reflect=None):
        import numpy as np
        seg = {}
        for k, lit in zip(("grey8", "grey12", "grey16", "grey20", "grey26", "grey32"), (50, 60, 70, 90, 110, 130)):
            black = 40.0 + 0.1 * lit                       # flare from the lit rows: grows with them
            xt = 5.0
            if k == reflect:                                # room light on this segment's black row
                black, xt = black + 40.0, -20.0             # (hides crosstalk: wrong - black goes negative)
            seg[k] = {"xt": xt, "check": 1.0, "black": black, "lit": float(lit)}
        corners = {0: np.array([[corner_x, 50.0]] * 4)}
        r = {"lens": lens, "pattern": "A", "corners": corners, "seg": seg,
             "q": {"sharp_min": sharp_min, "sharp": sharp_min, "margin": 1.0}}
        r["xt"] = __import__("sweep")._seg_xt(r)
        return r

    def test_off_changes_nothing(self):
        import sweep
        pf = [[self._rec(reflect="grey20")], [self._rec(sharp_min=0.1)]]
        out, st = sweep.apply_filters(pf)
        self.assertEqual([r["xt"] for f in out for r in f], [r["xt"] for f in pf for r in f])
        self.assertEqual(sweep.filters_text(st), "optional filters: off")

    def test_blur_drops_smeared_and_fast_frames_only(self):
        import sweep
        pf = [[self._rec(corner_x=100)], [self._rec(sharp_min=0.1, corner_x=105)], [self._rec(corner_x=300)]]
        out, st = sweep.apply_filters(pf, reject_blur=sweep.BLUR_MIN_SHARP)
        self.assertIsNotNone(out[0][0]["xt"])
        self.assertIsNone(out[1][0]["xt"])                 # smeared edges
        self.assertIsNone(out[2][0]["xt"])                 # moved 195 px in a frame
        self.assertEqual(st["blur_rejected"], 2)
        self.assertIsNotNone(pf[1][0]["xt"])               # the input is not changed

    def test_reflection_found_and_left_out(self):
        import sweep
        r = self._rec(reflect="grey20")
        self.assertEqual(sweep.reflection_segments(r["seg"]), {"grey20"})
        self.assertEqual(sweep.reflection_segments(self._rec()["seg"]), set())   # flare alone is not a reflection
        out, st = sweep.apply_filters([[r]], mask_reflections=True)
        self.assertAlmostEqual(out[0][0]["xt"], 5.0)
        self.assertEqual(st["segments_masked"], 1)

    def test_reflection_corrected_from_raw_rows(self):
        """A reflection on one segment's black row also moves the camera's zero point for every
        segment; correcting that black row gives back the true crosstalk, all segments kept."""
        import numpy as np
        import analyse as an
        import pattern as gp
        import sweep
        x = 0.05                                            # the lens sees 5 % of the other view
        lev = np.zeros((gp.ROWS, len(gp.SEGMENTS), 3))
        for s_, (_, col) in enumerate(gp.SEGMENTS):
            S = np.array([an.display_linear(c) for c in col]) * 3000.0
            lev[0, s_], lev[2, s_], lev[3, s_], lev[1, s_] = (1 - x) * S + 20, x * S + 20, S + 20, 20
        clip = np.zeros((gp.ROWS, len(gp.SEGMENTS)))
        true = 100 * x / (1 - x)
        clean = sweep.lens_record("L", "A", [0, 1, 2], {}, np.eye(3), lev, clip, (100, 100))
        self.assertAlmostEqual(clean["xt"], true, delta=0.3)
        lev[1, [n for n, _ in gp.SEGMENTS].index("grey20")] += 60      # room light on one black segment
        hit = sweep.lens_record("L", "A", [0, 1, 2], {}, np.eye(3), lev, clip, (100, 100))
        self.assertGreater(abs(hit["xt"] - true), 1.0)                  # the raw reading is off
        out, st = sweep.apply_filters([[hit]], mask_reflections=True)
        self.assertEqual(out[0][0]["masked_segments"], ["grey20"])
        self.assertAlmostEqual(out[0][0]["xt"], true, delta=0.3)        # corrected
        self.assertIn("corrected", sweep.filters_text(st))


if __name__ == "__main__":
    unittest.main()
