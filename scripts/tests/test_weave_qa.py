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

import json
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

    def __init__(self, config_dir, delay_s=0.2, pid=None, independent=False):
        """independent: LeiaSR feat/independent-tracking-targets: face_tracking /
        stereo_camera_tracking override their half of tracking_target, and the status has
        face= / stereo_camera= fields."""
        super().__init__(daemon=True)
        self.dir, self.delay_s, self.stop, self.pid = config_dir, delay_s, False, pid
        self.independent = independent
        self.write(self.resolve(self.ini()))

    def ini(self):
        try:
            return leiasr_target.service_values(read(os.path.join(self.dir, "sr_config.ini")),
                                                leiasr_target.KEYS + leiasr_target.TARGET_KEYS)
        except OSError:
            return {}

    def resolve(self, v):
        """(face, stereo_camera) as LeiaSR's resolveTrackingTargets: the legacy key first, then
        the explicit keys override their half (the independent build only)."""
        cam = v.get("tracking_target") == "stereo_camera"
        face, stereo = not cam, cam
        if self.independent:
            face = {"on": True, "off": False}.get(v.get("face_tracking"), face)
            stereo = {"on": True, "off": False}.get(v.get("stereo_camera_tracking"), stereo)
        return face, stereo

    def write(self, targets):
        face, stereo = targets
        target = "face+stereo_camera" if face and stereo else "stereo_camera" if stereo else "face" if face else "none"
        extra = f"face={'on' if face else 'off'}\nstereo_camera={'on' if stereo else 'off'}\n" if self.independent else ""
        with open(os.path.join(self.dir, "tracking_target.status"), "w") as f:
            f.write(f"target={target}\n{extra}algorithm={'STEREOCAM' if target == 'stereo_camera' else 'MPO'}\n"
                    f"since={time.time():.3f}\n" + (f"pid={self.pid}\n" if self.pid is not None else ""))

    def run(self):
        last = self.resolve(self.ini())
        while not self.stop:
            want = self.resolve(self.ini())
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

    def test_independent_targets_turn_faces_off_even_when_the_dashboard_ticked_them(self):
        """LeiaSR feat/independent-tracking-targets: face_tracking = on overrides tracking_target's
        face half, so the legacy key alone would leave faces on (the operator's face wins)."""
        ticked = "[Weaver]\npattern = 1\n[Service]\nface_tracking = on\ntracking_prefer = face\n"
        with open(os.path.join(self.dir, "sr_config.ini"), "w") as f:
            f.write(ticked)
        tracker = FakeTracker(self.dir, independent=True)
        tracker.start()
        try:
            with leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None) as t:
                self.assertTrue(t.independent)
                st = leiasr_target.read_status(self.dir)
                self.assertEqual((st["target"], st["face"], st["stereo_camera"]), ("stereo_camera", "off", "on"))
                v = leiasr_target.service_values(read(os.path.join(self.dir, "sr_config.ini")),
                                                 leiasr_target.TARGET_KEYS)
                self.assertEqual(v, {"face_tracking": "off", "stereo_camera_tracking": "on"})
            self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), ticked)   # face_tracking = on is back
            self.assertEqual(leiasr_target.read_status(self.dir)["target"], "face")
        finally:
            tracker.stop = True

    def test_legacy_key_alone_would_have_followed_faces_too(self):
        """Documents why: on the independent build, tracking_target = stereo_camera with face_tracking = on
        resolves to both."""
        t = FakeTracker(self.dir, independent=True)
        self.assertEqual(t.resolve({"tracking_target": "stereo_camera", "face_tracking": "on"}), (True, True))

    def test_a_948_only_tracker_gets_no_new_keys(self):
        tracker = FakeTracker(self.dir)                        # status without face= / stereo_camera=
        tracker.start()
        try:
            with leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None) as t:
                self.assertFalse(t.independent)
                text = read(os.path.join(self.dir, "sr_config.ini"))
                self.assertNotIn("face_tracking", text)
                self.assertNotIn("stereo_camera_tracking", text)
            self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), self.original)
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

    def test_a_switch_that_never_comes_times_out_and_restores_by_itself(self):
        # Python does not call __exit__ when __enter__ raises (review on #2906): the file must be
        # back the moment __enter__ fails, with no help from the caller.
        FakeTracker(self.dir)   # writes face once, never answers
        with self.assertRaises(leiasr_target.TargetError):
            with leiasr_target.StereoCameraTarget(config_dir=self.dir, timeout_s=0.5, log=lambda *_: None):
                self.fail("the body must not run")
        self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), self.original)

    def test_exit_after_a_failed_start_never_touches_the_file(self):
        # weave_qa.run() keeps the object and calls __exit__ in its finally even when __enter__
        # failed before reading the file: that must not replace sr_config.ini (review on #2906).
        settings = "[Weaver]\npattern = 1\n[Service]\nallow_network_clients = off\n[AntiCrosstalk]\nx = 2\n"
        with open(os.path.join(self.dir, "sr_config.ini"), "w") as f:
            f.write(settings)
        t = leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None)
        with self.assertRaises(leiasr_target.TargetError):        # no tracking_target.status: no #948
            t.__enter__()
        t.__exit__(None, None, None)
        self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), settings)

    def test_exit_restores_only_once(self):
        tracker = FakeTracker(self.dir)
        tracker.start()
        try:
            t = leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None)
            t.__enter__()
            t.__exit__(None, None, None)
            with open(os.path.join(self.dir, "sr_config.ini"), "w") as f:
                f.write("changed by someone else\n")
            t.__exit__(None, None, None)                          # a second call writes nothing
            self.assertEqual(read(os.path.join(self.dir, "sr_config.ini")), "changed by someone else\n")
        finally:
            tracker.stop = True


class TrackerSwitchReview(unittest.TestCase):
    """win/spatialeyes's additions on #2906: restore only our keys, refuse a stale status,
    never guess between SR devices."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = os.path.join(self.tmp.name, "SER1", "config")
        os.makedirs(self.dir)
        self.ini = os.path.join(self.dir, "sr_config.ini")

    def tearDown(self):
        self.tmp.cleanup()

    def put(self, text):
        with open(self.ini, "w") as f:
            f.write(text)

    def target(self, **kw):
        return leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None,
                                                alive=lambda pid: True, **kw)

    def test_a_change_made_during_the_run_is_kept(self):
        self.put("[Weaver]\npattern = 1\n[Service]\nallow_network_clients = off\n")
        tracker = FakeTracker(self.dir, pid=1234)
        tracker.start()
        try:
            with self.target():
                text = read(self.ini).replace("pattern = 1", "pattern = 7")   # the Dashboard, mid-run
                self.put(text + "[AntiCrosstalk]\nxfactor_dc = 0.05\n")
            out = read(self.ini)
            self.assertIn("pattern = 7", out)
            self.assertIn("xfactor_dc = 0.05", out)
            self.assertNotIn("tracking_target", out)
            self.assertIn("allow_network_clients = off", out)
        finally:
            tracker.stop = True

    def test_keys_that_were_set_before_go_back_to_their_values(self):
        self.put("[Service]\ntracking_target = face\ntracking_target_until = 42\n[Weaver]\npattern = 1\n")
        tracker = FakeTracker(self.dir, pid=1234)
        tracker.start()
        try:
            with self.target():
                self.assertIn("tracking_target = stereo_camera", read(self.ini))
            out = read(self.ini)
            self.assertEqual(leiasr_target.service_values(out),
                             {"tracking_target": "face", "tracking_target_until": "42"})
            self.assertIn("[Weaver]\npattern = 1", out)
        finally:
            tracker.stop = True

    def test_exit_goes_back_to_what_the_tracker_followed_before(self):
        # The ini already said stereo_camera (an earlier run, a deadline still ahead): exit must
        # not wait 15 s for faces and warn (review on #2906).
        self.put(f"[Service]\ntracking_target = stereo_camera\ntracking_target_until = {int(time.time()) + 600}\n")
        tracker = FakeTracker(self.dir, pid=1234, delay_s=0.0)
        tracker.start()
        logs = []
        try:
            time.sleep(0.2)                       # the tracker reads the ini: stereo_camera
            t = leiasr_target.StereoCameraTarget(config_dir=self.dir, log=logs.append, alive=lambda pid: True,
                                                 timeout_s=2.0)
            with t:
                pass
        finally:
            tracker.stop = True
        self.assertFalse([l for l in logs if "WARNING" in l], logs)
        self.assertIn("stereo_camera", logs[-1])

    def test_a_status_left_by_a_dead_tracker_is_refused_without_writing(self):
        original = "[Weaver]\npattern = 1\n"
        self.put(original)
        FakeTracker(self.dir, pid=999999)       # writes once; that pid is not a tracker
        t = leiasr_target.StereoCameraTarget(config_dir=self.dir, log=lambda *_: None, alive=lambda pid: False)
        with self.assertRaises(leiasr_target.TargetError) as e:
            with t:
                self.fail("the body must not run")
        self.assertIn("left over", str(e.exception))
        self.assertIn("948", str(e.exception))
        self.assertEqual(read(self.ini), original)

    def test_a_status_without_a_pid_is_accepted(self):
        FakeTracker(self.dir)
        st, why = leiasr_target.live_status(self.dir, alive=lambda pid: False)
        self.assertEqual(st["target"], "face")
        self.assertIsNone(why)

    def make_device(self, serial, pid):
        d = os.path.join(self.tmp.name, serial, "config")
        os.makedirs(d, exist_ok=True)
        if pid is not None:
            FakeTracker(d, pid=pid)
        return d

    def test_several_devices_pick_the_one_with_a_live_tracker(self):
        dead = self.make_device("SER1", 1)
        live = self.make_device("SER2", 2)
        self.assertEqual(leiasr_target.pick_config_dir([dead, live], alive=lambda pid: pid == "2"), live)

    def test_several_devices_and_no_way_to_tell_is_an_error(self):
        a, b = self.make_device("SER1", 1), self.make_device("SER2", 2)
        for alive in (lambda pid: True, lambda pid: False):
            with self.assertRaises(leiasr_target.TargetError) as e:
                leiasr_target.pick_config_dir([a, b], alive=alive)
            self.assertIn("--sr-device", str(e.exception))

    def test_sr_device_names_an_unknown_serial(self):
        with self.assertRaises(leiasr_target.TargetError):
            leiasr_target.StereoCameraTarget(device="NO-SUCH-SERIAL-0", log=lambda *_: None)

    @unittest.skipUnless(os.name == "nt", "tasklist")
    def test_tracker_alive_knows_this_process_is_not_the_tracker(self):
        self.assertIs(leiasr_target.tracker_alive(os.getpid()), False)
        self.assertIsNone(leiasr_target.tracker_alive("not a pid"))

    @unittest.skipUnless(os.name == "nt", "Windows share modes")
    def test_the_status_can_be_deleted_while_we_read_it(self):
        # LeiaSR#948 deletes the status file and renames the new one in; a read that holds the
        # file without FILE_SHARE_DELETE made that delete fail (review on #2906).
        FakeTracker(self.dir, pid=1)
        path = os.path.join(self.dir, "tracking_target.status")
        seen = {}
        import ctypes
        # Delete from inside the read: the first ReadFile call removes the file first.
        orig = ctypes.WinDLL

        class K:
            def __init__(self, inner):
                self.inner, self.first = inner, True

            def __getattr__(self, name):
                f = getattr(self.inner, name)
                if name != "ReadFile":
                    return f

                def rf(*args):
                    if self.first:
                        self.first = False
                        try:
                            os.remove(path)
                            seen["deleted"] = True
                        except OSError as e:
                            seen["deleted"] = e
                    return f(*args)
                return rf

        ctypes.WinDLL = lambda *a, **kw: K(orig(*a, **kw))
        try:
            st = leiasr_target.read_status(self.dir)
        finally:
            ctypes.WinDLL = orig
        self.assertIs(seen.get("deleted"), True)
        self.assertEqual(st["target"], "face")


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
        self.assertEqual(self.port.sent[-2:], ["G53 G1 X150.000 Y-200.000 F1200", "G4 P0"])

    def test_a_move_waits_for_the_motion_to_finish_not_just_to_be_queued(self):
        # GRBL acks G1 when queued; the G4 P0 dwell is acked only once the planner is empty
        g = self.make()
        g.move_to(x=10)
        i = self.port.sent.index("G53 G1 X10.000 F3000")
        self.assertEqual(self.port.sent[i + 1], "G4 P0")

    def test_moves_are_in_machine_coordinates_whatever_the_work_offset(self):
        # A controller keeps its G54 offset across power cycles; machine_target() is relative to
        # machine zero, so the move must say G53 or it lands offset (review on #2906).
        g = self.make(axes={"x": "X"}, origin={"x": -300})
        g.move_to(x=-100)
        move = [c for c in self.port.sent if " X" in c][-1]
        self.assertEqual(move.split()[:2], ["G53", "G1"], move)       # machine frame, not G54
        self.assertEqual(float(move.split("X")[1].split()[0]), 200.0)  # -100 from origin -300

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


@unittest.skipUnless(HAVE_CV, "the reflection fit needs numpy and opencv-python")
class ReflectionFit(unittest.TestCase):
    """sweep.reflection_segments on the black row's levels (camera units) against the lit rows'."""
    NAMES = [f"grey{v}" for v in (8, 12, 16, 20, 26, 32, 40, 48)]
    LIT = [161, 162, 164, 167, 172, 178, 187, 197]

    def seg(self, black):
        return {n: {"black": b, "lit": li, "xt": 5.0, "check": 1.0} for n, b, li in zip(self.NAMES, black, self.LIT)}

    def test_streak_on_the_middle_steps_is_flagged(self):
        import sweep
        self.assertEqual(sorted(sweep.reflection_segments(self.seg([160, 160, 160, 160, 200, 203, 160, 160]))),
                         ["grey26", "grey32"])

    def test_black_row_brighter_on_one_side_is_not_a_reflection(self):
        import sweep   # the panel's black is not even across the screen: no flags for a smooth change
        self.assertEqual(sweep.reflection_segments(self.seg([190, 186, 182, 178, 174, 170, 166, 162])), set())

    def test_known_limit_streak_on_the_dimmest_steps_is_missed(self):
        """Documents the limit in sweep._black_fit: if this starts flagging, check the clean runs too."""
        import sweep
        self.assertEqual(sweep.reflection_segments(self.seg([160, 200, 203, 179, 160, 160, 160, 160])), set())

    def test_a_run_mostly_under_a_reflection_warns_but_keeps_its_verdict(self):
        """A reflection reads crosstalk LOW (sim light-on: 0.2 % for a true 2.5 %): the run says so."""
        import sweep
        streak = self.seg([160, 160, 160, 160, 200, 203, 160, 160])
        clean = self.seg([160] * 8)
        recs = [{"xt": 2.0, "seg": streak}] * 7 + [{"xt": 2.0, "seg": clean}] * 3 + [{"xt": None, "seg": streak}]
        seen = sweep.reflection_seen(recs)
        self.assertEqual((seen["lens_frames"], seen["flagged"]), (10, 7))
        rep = {"same_view_windows": 0, "swapped_windows": 0, "windows_used": 12, "reflection_seen": seen,
               "covered_x_mm": [-120.0, 120.0],
               "worst": {"L": 2.5, "R": 2.4, "camera_mm": [10.0, 0.0, 550.0]}, "median": {"L": 2.0, "R": 2.0}}
        ok, text = sweep.judge(rep, 15.0)
        self.assertTrue(ok)
        self.assertIn("--mask-reflections", text)
        rep["reflection_seen"] = sweep.reflection_seen(recs[7:])           # clean: no warning
        self.assertNotIn("WARNING", sweep.judge(rep, 15.0)[1])


    def _rep(self, used, span, z=340.0):
        return {"same_view_windows": 0, "swapped_windows": 0, "windows_used": used, "covered_x_mm": span,
                "windows": [{"camera_mm": [span[0] if span else 0.0, 0.0, z]}],
                "reflection_seen": {"lens_frames": 0, "flagged": 0, "share": 0.0},
                "worst": {"L": 10.6, "R": 3.8, "camera_mm": [-37.0, 10.0, z]}, "median": {"L": 10.6, "R": 3.8}}

    def test_one_readable_window_is_not_a_pass(self):
        """12-07 real sweep 20261207_152548: 1 of 119 windows read in both lenses, at one x, and it
        PASSED. A verdict needs a sweep behind it."""
        import sweep
        ok, text = sweep.judge(self._rep(1, [-37.2, -37.2]), 15.0)
        self.assertFalse(ok)
        self.assertIn("not enough of the sweep was readable: 1 windows", text)
        self.assertIn("camera 340-340 mm from the screen", text)

    def test_many_windows_at_one_place_is_not_a_pass(self):
        import sweep
        ok, text = sweep.judge(self._rep(30, [-20.0, 40.0]), 15.0)
        self.assertFalse(ok)
        self.assertIn("over 60 mm", text)

    def test_enough_windows_over_enough_travel_passes(self):
        import sweep
        ok, text = sweep.judge(self._rep(10, [-60.0, 40.0], z=550.0), 15.0)
        self.assertTrue(ok, text)


@unittest.skipUnless(HAVE_CV, "the native math checks needs numpy and opencv-python")
class NativeMath(unittest.TestCase):
    """native/wqa_native.dll (C++) against the numpy code it replaces, value for value."""

    def setUp(self):
        import native
        if native.lib() is None:
            self.skipTest("wqa_native.dll not built (tools/weave_qa/native/build.bat)")

    def test_marker_fit_matches_numpy(self):
        import gpu_flow
        import native
        import numpy as np
        rng = np.random.default_rng(7)
        m, u = 60, 12
        e = np.empty((m, 4, u, 2))
        for j in range(m):                      # tilted squares, noisy edges, some outliers
            c0, s, a = rng.uniform(100, 900, 2), rng.uniform(20, 80), rng.uniform(-0.5, 0.5)
            r = np.array([[np.cos(a), -np.sin(a)], [np.sin(a), np.cos(a)]])
            sq = c0 + (np.array([[0, 0], [1, 0], [1, 1], [0, 1]]) * s) @ r.T
            for k in range(4):
                t = np.linspace(0.08, 0.92, u)[:, None]
                e[j, k] = sq[k] + t * (sq[(k + 1) % 4] - sq[k]) + rng.normal(0, 0.3, (u, 2))
                e[j, k, rng.random(u) < 0.1] += rng.normal(0, 6, 2)
        ok = rng.random((m, 4, u)) > 0.12
        ok[3, 2, :8] = False                    # a side with too few edge points
        sh = rng.uniform(2, 30, (m, 4, u)).astype(np.float32)
        sh[~ok] = np.nan
        sh[5, 1] = np.nan                       # a side with no sharpness at all
        c1, g1, s1 = gpu_flow.fit_numpy(e, ok, sh)
        c2, g2, s2 = native.refine_fit(e, ok, sh)
        np.testing.assert_array_equal(g1, g2)
        self.assertFalse(g2[3])
        np.testing.assert_allclose(c1[g1], c2[g2], atol=1e-9)
        np.testing.assert_allclose(s1, s2, rtol=1e-6)
        self.assertEqual(s2[5, 1], 0.0)

    def test_lens_statistics_match_numpy(self):
        import native
        import numpy as np
        import sweep
        rng = np.random.default_rng(3)
        greys = np.array([8, 12, 16, 20, 26, 32, 40, 48, 32, 32, 32], float)
        real_lib = native.lib
        try:
            for trial in range(200):
                black = rng.uniform(25, 45)
                gain = rng.uniform(1.5, 4.0)
                lev = np.empty((4, 11, 3))
                lev[1] = black + rng.normal(0, 1, (11, 3))
                lev[3] = black + gain * greys[:, None] + rng.normal(0, 1, (11, 3))
                xt = rng.uniform(0, 0.4)
                lev[0] = black + gain * greys[:, None] * (1 - xt / 2) + rng.normal(0, 1, (11, 3))
                lev[2] = black + gain * greys[:, None] * xt / 2 + rng.normal(0, 1, (11, 3))
                clip = np.zeros((4, 11))
                if trial % 5 == 1:
                    lev[:, rng.integers(0, 11, 3)] = np.nan        # segments the lens did not see
                if trial % 7 == 2:
                    clip[3, rng.integers(0, 8)] = 0.5              # a clipped reference step
                if trial % 11 == 3:
                    lev[3, :8] = black                             # no rising curve: no reading
                for pattern in "AB":
                    for lens in "LR":
                        args = (lens, pattern, [0, 1], {0: np.zeros((4, 2))}, np.eye(3), lev, clip, (1920, 2160))
                        native.lib = real_lib
                        fast = sweep.lens_record(*args)
                        native.lib = lambda: None
                        ref = sweep.lens_record(*args)
                        self.assertEqual(fast["xt"] is None, ref["xt"] is None)
                        if ref["xt"] is not None:
                            self.assertAlmostEqual(fast["xt"], ref["xt"], places=9)
                        for name in ref["seg"]:
                            for f in ("xt", "check", "black", "lit"):
                                a, b = ref["seg"][name][f], fast["seg"][name][f]
                                self.assertEqual(a is None, b is None, (trial, name, f))
                                if a is not None:
                                    self.assertAlmostEqual(a, b, places=9)
        finally:
            native.lib = real_lib


@unittest.skipUnless(HAVE_CV, "the live guide needs numpy and opencv-python")
class LiveGuide(unittest.TestCase):
    """guide.Guide: the coverage grid, the worst reading and the spoken cues (no windows, no voice)."""

    def setUp(self):
        import guide
        self.guide = guide
        self.g = guide.Guide(target_mm=500, tol_mm=50, limit=15.0)

    def run_ticks(self, seq, dt=0.25):
        """seq: [(L, R, (x, y, z) or None, reflection, screen_seen)] -> [(t, cue)] of cues said."""
        said = []
        for i, (L, R, cam, refl, seen) in enumerate(seq):
            c = self.g.tick(i * dt, L, R, cam, refl, seen)
            if c:
                said.append((i * dt, c))
        return said

    def test_grid_has_target_rows_in_the_middle(self):
        self.assertEqual(self.g.target_rows, [2, 3])           # 45-50 and 50-55 cm of 35..65
        self.assertEqual(self.g.cell(-200, 350), (0, 0))
        self.assertEqual(self.g.cell(199, 649), (19, 5))
        self.assertIsNone(self.g.cell(201, 500))

    def test_cells_keep_their_worst_state(self):
        self.run_ticks([(5, 6, (10, 0, 500), 0, True), (5, 20, (12, 0, 505), 0, True), (5, 6, (14, 0, 505), 0, True)])
        self.assertEqual(self.g.grid[self.g.cell(10, 500)], "high")
        self.assertEqual(self.g.worst[0], 20)
        self.assertEqual(self.g.worst[1], "R")

    def test_closer_only_after_a_second_off_target(self):
        said = self.run_ticks([(5, 6, (0, 0, 610), 0, True)] * 3)    # 0.5 s out
        self.assertEqual(said, [])
        said = self.run_ticks([(5, 6, (0, 0, 610), 0, True)] * 6)
        self.assertIn("closer", [c for _, c in said])
        g = self.guide.Guide()
        self.g = g
        said = self.run_ticks([(5, 6, (0, 0, 400), 0, True)] * 6)
        self.assertIn("back a bit", [c for _, c in said])

    def test_tracking_lost_and_reflection(self):
        said = self.run_ticks([(3, 480, (100, 0, 500), 0, True)] * 4)
        self.assertEqual([c for _, c in said], ["tracking lost"])
        self.assertEqual(self.g.state, "flat")
        g = self.guide.Guide()
        self.g = g
        said = self.run_ticks([(5, 6, (0, 0, 500), 0.8, True)] * 2)
        self.assertEqual([c for _, c in said], ["reflection"])

    def test_no_screen_is_said_and_never_marks_the_grid(self):
        said = self.run_ticks([(None, None, None, 0, False)] * 6)
        self.assertEqual([c for _, c in said], ["can't see the screen"])
        self.assertEqual(self.g.grid, {})

    def test_cues_are_spaced_and_not_repeated_too_soon(self):
        said = self.run_ticks([(5, 6, (0, 0, 610), 0, True)] * 40)    # 10 s off target
        times = [t for t, c in said if c == "closer"]
        self.assertGreaterEqual(len(times), 2)
        self.assertTrue(all(b - a >= self.g.REPEAT_S["closer"] for a, b in zip(times, times[1:])))

    def test_coverage_points_to_the_unread_side_then_says_done(self):
        xs = list(range(-199, 0, 10))                          # the whole left half, in the target rows
        seq = [(5, 6, (x, 0, z), 0, True) for x in xs for z in (470, 520)]
        said = self.run_ticks(seq)
        self.assertIn("go right", [c for _, c in said])
        seq = [(5, 6, (x, 0, z), 0, True) for x in range(1, 200, 10) for z in (470, 520)]
        said = self.run_ticks(seq + [(5, 6, (190, 0, 500), 0, True)] * 16)
        self.assertEqual(self.g.target_done(), (20, 20))
        self.assertIn("target done", [c for _, c in said])

    def test_one_pass_at_the_target_distance_finishes_the_target(self):
        seq = [(5, 6, (x, 0, 500), 0, True) for x in range(-199, 200, 8)]     # exactly 50 cm: one row
        said = self.run_ticks(seq + [(5, 6, (195, 0, 500), 0, True)] * 16)
        self.assertEqual(self.g.target_done(), (20, 20))
        self.assertIn("target done", [c for _, c in said])

    def test_strip_and_lens_views_draw_at_any_width(self):
        import numpy as np
        self.run_ticks([(5, 20, (10, 30, 520), 0, True)] * 3)
        for w in (760, 2339):
            img = self.guide.render_strip(self.g, w, behind=(w == 760))
            self.assertEqual(img.shape[1], w)
            self.assertLess(img.shape[0], img.shape[1] / 8)   # a short strip
        views = {"L": (np.full((100, 300, 3), 40, np.uint8), 5.0, "A", False), "R": (None, None, None, False)}
        lv = self.guide.render_lens_views(views, 2118)
        self.assertEqual(lv.shape[1], 2118)

    def test_gaps_on_both_sides_still_get_a_cue(self):
        # read x -10..+50 mm only (columns 9..12); camera at x 0 -> gaps both sides, nearest is left
        seq = [(5, 5, (x, 0, 500), 0, True) for x in (-10, 10, 30, 50, 30, 10)] + [(5, 5, (0, 0, 500), 0, True)] * 16
        said = [c for _, c in self.run_ticks(seq)]
        self.assertIn("go left", said)

    def test_missing_number_says_why_and_negative_shows_as_zero(self):
        import live
        rec = lambda lens, pat, xt: {"lens": lens, "pattern": pat, "xt": xt, "seen": [], "corners": {}}  # noqa: E731
        frames = [[rec("L", "A", 4.0), rec("R", "A", None)], [rec("L", "B", -0.6)]] * 4
        w = live.window_now(frames, 30, 0.5, (344.2, 193.6), 2600.0)
        self.assertAlmostEqual(w["L"], 1.7)                   # both patterns: the mean
        self.assertIsNone(w["L_why"])
        self.assertEqual(w["R_why"], ("no clean read", None))  # screen found, nothing usable
        w = live.window_now([[rec("L", "A", 3.0)]] * 8, 30, 0.5, (344.2, 193.6), 2600.0)
        self.assertIsNone(w["L"])
        self.assertEqual(w["L_why"], ("A only", 3.0))
        self.assertEqual(w["R_why"], ("screen not seen", None))
        self.assertEqual(self.guide._xt(-0.6), " 0.0%")
        self.g.tick(1.0, None, -0.4, None, why={"L": ("B only", 2.5), "R": None})
        self.assertEqual(self.guide.render_strip(self.g, 760).shape[1], 760)

    def test_row_names_follow_lens_and_pattern(self):
        self.assertEqual(self.guide.row_names("L", "A"), ["own", "black", "wrong", "ref"])
        self.assertEqual(self.guide.row_names("R", "A"), ["wrong", "black", "own", "ref"])
        self.assertEqual(self.guide.row_names("L", "B"), ["wrong", "black", "own", "ref"])
        self.assertEqual(self.guide.row_names("R", "B"), ["own", "black", "wrong", "ref"])

    def test_layout_stays_inside_the_free_bands(self):
        top, bottom = self.guide.bands()
        for rect in ((0, 0, 3840, 2160), (0, 0, 1920, 1080)):
            p = self.guide.layout(rect)
            sx = rect[2] / 3840.0
            x, y, w = p["strip"]
            self.assertGreaterEqual(x, top[0] * sx - 1)
            self.assertLessEqual(x + w, top[2] * sx + 1)
            self.assertGreaterEqual(y, top[1] * sx - 1)
            h = w * self.guide.STRIP_H / self.guide.STRIP_W
            self.assertLessEqual(y + h, top[3] * sx + 1)
            x, y, w = p["lens"]
            self.assertGreaterEqual(x, bottom[0] * sx - 1)
            self.assertLessEqual(x + w, bottom[2] * sx + 1)
            lv = self.guide.render_lens_views({}, w)
            self.assertLessEqual(y + lv.shape[0], bottom[3] * sx + 2)


@unittest.skipUnless(HAVE_CV, "the measurements need numpy and opencv-python")
class Measurements(unittest.TestCase):
    """measure.py on synthetic runs whose answer is known (no camera, no GPU)."""

    def setUp(self):
        import numpy as np
        import measure
        import pattern
        self.np, self.m, self.gp = np, measure, pattern

    def _noisy(self, lag_ms, moves="steps", seed=4):
        r = self.m.synthetic_run(lag_ms=lag_ms, noise=6, seed=seed, moves=moves)
        rng = self.np.random.default_rng(seed)
        for f in r["fr"]:
            f["pos"][0] += rng.normal(0, 5)               # pose noise like the real camera's
        return r

    def test_lag_found_from_quick_moves_and_holds(self):
        for lag_ms in (60, 120):
            lg = self.m.lag(self._noisy(lag_ms))
            self.assertIsNotNone(lg["lag_ms"], lg["text"])
            self.assertLessEqual(abs(lg["lag_ms"] - lag_ms), 20, lg["text"])
            self.assertEqual(lg["confidence"], "good")
            self.assertLessEqual(lg["lag_range_ms"][0], lag_ms + 10)

    def test_lag_not_claimed_from_a_smooth_sweep_or_without_lag(self):
        self.assertIsNone(self.m.lag(self._noisy(80, moves="smooth"))["lag_ms"])
        self.assertIsNone(self.m.lag(self._noisy(0))["lag_ms"])

    def test_tolerance_needs_a_good_lag_and_says_unsigned(self):
        r = self._noisy(120)
        out = self.m.measure_all(r)
        self.assertFalse(out["tolerance"]["signed"])
        self.assertTrue(out["tolerance"].get("profile"))
        r2 = self._noisy(80, moves="smooth")
        self.assertNotIn("profile", self.m.measure_all(r2)["tolerance"])

    def test_switches_time_each_2d_stretch(self):
        r = self.m.synthetic_run(lag_ms=0, flat_s=[(10.0, 12.5), (25.0, 26.0)])
        sw = self.m.switches(r)
        self.assertEqual(sw["count"], 2)
        self.assertAlmostEqual(sw["episodes_2d"][0]["lasted_s"], 2.5, delta=0.1)
        self.assertTrue(all(e["back_to_3d"] for e in sw["episodes_2d"]))

    def test_volume_flags_a_flat_slice(self):
        v = self.m.volume(self.m.synthetic_run(lag_ms=0))
        self.assertIn("only a slice", v["text"])
        v = self.m.volume(self.m.synthetic_run(lag_ms=0, y_of_t=lambda t: -150 + 7.5 * t,
                                               z_of_t=lambda t: 400 + 5 * t))
        self.assertNotIn("only a slice", v["text"])
        self.assertGreaterEqual(len(v["by_height"]), 5)

    def _uniform_run(self, slope):
        steps = self.m._grey_steps()
        r = self.m.synthetic_run(lag_ms=0, seconds=6)
        for f, recs in zip(r["fr"], r["per_frame"]):
            for rec in recs:
                rec["seg"] = {n: {"xt": 5.0 + slope * x, "check": 1.0} for n, x, _ in steps}
        return self.m.uniformity(r)

    def test_uniformity_left_right_needs_the_mixed_pattern(self):
        try:
            self.gp.set_levels("dim")
            self.assertIn("not measured", self._uniform_run(10.0)["text"])
            self.gp.set_levels("dim-mix")
            u = self._uniform_run(10.0)          # +10 points from the screen's left edge to its right
            fit = [f for f in u["fits"] if f["lens"] == "L" and f["row"] == "upper"][0]
            self.assertAlmostEqual(fit["left_to_right_pct"], 10.0 * 0.9, delta=1.5)   # steps span ~0.9 of the width
            self.assertAlmostEqual(fit["per_log_level"], 0.0, delta=0.5)
        finally:
            self.gp.set_levels("dim")

    def test_leak_rows_are_the_wrong_rows(self):
        self.assertEqual(self.m.LEAK_ROW[("L", "A")], "lower")
        self.assertEqual(self.m.LEAK_ROW[("R", "A")], "upper")


@unittest.skipUnless(HAVE_CV, "the live guide needs numpy and opencv-python")
class GuideDrawing(unittest.TestCase):
    """The live guide's drawing: always the newest update, and cheap enough for 30 a second."""

    def setUp(self):
        import numpy as np
        import guide
        self.np, self.guide = np, guide

    def test_full_draw_queue_keeps_the_newest_update(self):
        lg = self.guide.LiveGuide(speak=False, windows=False, lens_views=False)
        lg.dq.put(None)                          # stop the drawing thread, so the queue fills
        lg.dt.join(5)
        for k in range(4):
            lg.tick(k * 0.1, 5.0, 5.0, None, 0.0, True, f"frame{k}", False)
        kept = [lg.dq.get_nowait()[1] for _ in range(lg.dq.qsize())]
        self.assertEqual(kept, ["frame2", "frame3"])   # dropping the new one kept frame0/frame1 on screen

    def test_stretch_matches_the_percentile_stretch(self):
        np = self.np
        rng = np.random.default_rng(1)
        im = np.clip(rng.normal(40, 12, (60, 200, 3)), 0, 255).astype(np.uint8)
        lo, hi = np.percentile(im.astype(np.float32), 1), np.percentile(im.astype(np.float32), 99.5)
        want = np.clip((im.astype(np.float32) - lo) / max(hi - lo, 1.0) * 255 * 0.8, 0, 255).astype(np.uint8)
        got = self.guide._stretch_lut(im, 0.8)[im]
        self.assertLessEqual(int(np.abs(got.astype(int) - want.astype(int)).max()), 8)

    def test_lost_lens_picture_is_too_soft_for_markers(self):
        np, cv2 = self.np, self.guide.cv2
        im = np.zeros((270, 480, 3), np.uint8)
        im[::8] = 255                            # fine stripes, like a marker's cells
        out = self.guide.blurred(im)
        self.assertEqual(out.shape, im.shape)
        sharp = cv2.Laplacian(cv2.cvtColor(im, cv2.COLOR_BGR2GRAY), cv2.CV_64F).var()
        soft = cv2.Laplacian(cv2.cvtColor(out, cv2.COLOR_BGR2GRAY), cv2.CV_64F).var()
        self.assertLess(soft, sharp * 0.01)


@unittest.skipUnless(HAVE_CV, "the live guide needs numpy and opencv-python")
class GuidePasses(unittest.TestCase):
    def setUp(self):
        import guide
        self.guide = guide

    def test_lag_pass_counts_stops_and_finishes(self):
        g = self.guide.Guide(pass_="lag")
        x, t, cues = 0.0, 0.0, []
        for k in range(400):
            t += 0.1
            if k % 20 < 3:
                x += 15.0                              # 150 mm/s for 0.3 s, then hold
            c = g.tick(t, 5.0, 6.0, [x, 0.0, 450.0])
            if c:
                cues.append(c)
        self.assertGreaterEqual(g.stops, g.LAG_STOPS)
        self.assertIn("quick move", cues)
        self.assertEqual(cues[-1], "lag test done")

    def test_position_pass_steers_then_says_good(self):
        """12-08 panel: the camera sat 14 cm low with a window darkening the panel; the run said nothing."""
        g, t = self.guide.Guide(pass_="position", target_mm=550.0), 0.0

        def say(L, R, cam, why=None):
            nonlocal t
            t += 5.0                                   # past every repeat gap
            return g.tick(t, L, R, cam, why=why)
        self.assertEqual(say(None, None, [0, 0, 700]), "closer")
        self.assertEqual(say(None, None, [0, -140, 550]), "higher")
        self.assertEqual(say(None, None, [0, 80, 550]), "lower")
        self.assertEqual(say(None, None, [-110, -30, 550]), "go right")
        self.assertEqual(say(None, None, [90, 0, 550]), "go left")
        dark = {"L": ("no clean read", None), "R": ("no clean read", None)}
        self.assertEqual(say(None, None, [-40, -30, 550], dark), "too dark")
        self.assertEqual(say(4.0, 6.0, [-40, -30, 550]), "good position")
        self.assertEqual(say(5.0, 900.0, [-40, -30, 550]), "tracking lost")

    def test_height_pass_walks_the_rows(self):
        g = self.guide.Guide(pass_="height", target_mm=450.0)
        t, cues = 0.0, []
        for y in [140 - 4.7 * k for k in range(60)]:
            for xx in (-100.0, 0.0, 100.0, 0.0):
                t += 0.25
                c = g.tick(t, 5.0, 6.0, [xx, y, 450.0])
                if c:
                    cues.append(c)
        self.assertEqual(len(g.rows_done()), g.n_rows)
        self.assertIn("now lower", cues)
        self.assertEqual(cues[-1], "height done")


@unittest.skipUnless(HAVE_CV, "analyse.py needs numpy and opencv-python")
class FixedPositionVerdict(unittest.TestCase):
    """analyse.judge_lenses: the fixed-position verdict uses the sweep's rule (review on #2906)."""

    def test_one_clean_lens_and_one_seeing_the_other_view_is_2d_not_swapped(self):
        import analyse
        order, verdict = analyse.judge_lenses(2.0, 900.0)
        self.assertNotEqual(order, "SWAPPED")
        self.assertIn("2D", verdict)

    def test_both_lenses_seeing_the_other_view_is_swapped(self):
        import analyse
        self.assertEqual(analyse.judge_lenses(850.0, 920.0), ("SWAPPED", "eyes swapped"))

    def test_normal_readings(self):
        import analyse
        self.assertEqual(analyse.judge_lenses(2.0, 4.0), ("ok", "good"))
        self.assertEqual(analyse.judge_lenses(3.0, 9.0), ("ok", "ok"))
        self.assertEqual(analyse.judge_lenses(3.0, 22.0), ("ok", "poor"))


try:
    import cupy  # noqa: F401
    HAVE_GPU = True
except Exception:  # noqa: BLE001  no CUDA, no driver, no package
    HAVE_GPU = False


@unittest.skipUnless(HAVE_CV and HAVE_GPU, "live.py needs numpy, opencv-python and the NVIDIA GPU path")
class LiveSourceFailure(unittest.TestCase):
    """live.run: a camera source that fails must end the run with a message, not hang (review on #2906)."""

    def _run_in_thread(self, source, timeout=60, **kw):
        import live
        out = {}

        def go():
            try:
                out["rep"] = live.run(source, 30.0, 0.5, None, (344.2, 193.6), 15.0, 2.0, 2600.0, **kw)
            except BaseException as e:  # noqa: BLE001
                out["exc"] = e

        t = threading.Thread(target=go, daemon=True)
        t.start()
        t.join(timeout)
        self.assertFalse(t.is_alive(), "live.run hung after the source failed")
        return out

    def test_a_source_that_fails_at_once_raises(self):
        def source():
            raise FileNotFoundError("ffmpeg not found: pass --ffmpeg or set WEAVE_QA_FFMPEG")
            yield b""                                              # noqa: unreachable, makes a generator

        out = self._run_in_thread(source())
        self.assertIsInstance(out.get("exc"), RuntimeError)
        self.assertIn("ffmpeg not found", str(out["exc"]))

    def test_a_source_that_fails_part_way_is_not_a_verdict(self):
        # Partial report kept, but the run ends as "could not run", never a PASS (review on #2906).
        def source():
            yield b"not a jpeg"
            raise OSError("camera unplugged")

        out = self._run_in_thread(source())
        import live
        self.assertIsInstance(out.get("exc"), live.SourceStopped)
        rep = out["exc"].report
        self.assertIn("camera unplugged", rep["source_error"])
        self.assertEqual(rep["acquisition"], "failed")
        self.assertIs(rep["passed"], False)

    def _run_saving(self, keep_frames, passed):
        # 30 junk frames through live.run with save; the verdict is forced, the frame handling is real
        import glob
        import live
        from unittest import mock

        def source():
            for _ in range(30):
                yield b"not a jpeg"
                time.sleep(1 / 120)

        tmp = tempfile.mkdtemp()
        self.addCleanup(lambda: __import__("shutil").rmtree(tmp, ignore_errors=True))
        out = {}
        with mock.patch.object(live.sweep, "analyse_records", lambda *a, **k: {"windows": []}), \
                mock.patch.object(live.sweep, "judge", lambda rep, limit: (passed, "forced")), \
                mock.patch.object(live.sweep, "plot", lambda *a, **k: None), \
                mock.patch.object(live, "write_csv", lambda *a, **k: None):
            t = threading.Thread(target=lambda: out.update(
                rep=live.run(source(), 30.0, 0.5, tmp, (344.2, 193.6), 15.0, 2.0, 2600.0,
                             keep_frames=keep_frames)), daemon=True)
            t.start()
            t.join(60)
        self.assertIn("rep", out, "live.run did not finish")
        return out["rep"], glob.glob(os.path.join(tmp, "cam_*.jpg")), tmp

    def test_keep_frames_failed_drops_them_after_a_pass(self):
        rep, frames, tmp = self._run_saving("failed", True)
        self.assertEqual(frames, [])
        self.assertIs(rep["live"]["frames_kept"], False)
        self.assertTrue(os.path.exists(os.path.join(tmp, "sweep_report.json")), "the report stays")

    def test_keep_frames_failed_keeps_them_after_a_fail(self):
        rep, frames, _ = self._run_saving("failed", False)
        self.assertEqual(len(frames), 30)
        self.assertIs(rep["live"]["frames_kept"], True)

    def test_keep_frames_none_never_writes_them(self):
        _, frames, tmp = self._run_saving("none", False)
        self.assertEqual(frames, [])
        self.assertTrue(os.path.exists(os.path.join(tmp, "sweep_report.json")))

    def test_keep_frames_all_keeps_them_after_a_pass(self):
        _, frames, _ = self._run_saving("all", True)
        self.assertEqual(len(frames), 30)

    class _QuietCamera:
        """Sends `frames` frames, then nothing, without ending (a USB hang, or ffmpeg stuck on a
        corrupt stream); kill() is what live.run calls to stop it."""

        def __init__(self, frames):
            self.frames, self.gone, self.killed = frames, threading.Event(), False

        def __iter__(self):
            for _ in range(self.frames):
                yield b"not a jpeg"
            self.gone.wait(120)                                    # quiet, not ended

        def kill(self):
            self.killed = True
            self.gone.set()

    def test_a_camera_that_goes_quiet_ends_the_run(self):
        # The stress test's corrupt stream left ffmpeg running and silent: the run waited forever.
        import live
        cam = self._QuietCamera(3)
        t0 = time.monotonic()
        out = self._run_in_thread(cam, timeout=30, stall_s=1.0)
        self.assertLess(time.monotonic() - t0, 15)
        self.assertIsInstance(out.get("exc"), live.SourceStopped)
        self.assertIn("no frame from the camera for 1 s", out["exc"].report["source_error"])
        self.assertIs(out["exc"].report["passed"], False)
        self.assertTrue(cam.killed, "the quiet source must be stopped (ffmpeg killed)")

    def test_a_camera_that_never_sends_ends_the_run(self):
        cam = self._QuietCamera(0)
        out = self._run_in_thread(cam, timeout=30, first_frame_s=1.0)
        self.assertIsInstance(out.get("exc"), RuntimeError)
        self.assertIn("before the first frame: no frame from the camera for 1 s", str(out["exc"]))
        self.assertTrue(cam.killed)

    def test_live_updates_read_only_the_newest_window(self):
        # An hours-long run rebuilt its whole history on every update (4x a second): the 6 h soak
        # dropped more frames every 10 min (164, 161, 183, 204, 231). The window must stay window-sized.
        import live
        sizes, real = [], live.window_now

        def spy(per_frame, *a, **k):
            sizes.append(len(per_frame))
            return real(per_frame, *a, **k)

        def source():
            for _ in range(240):
                yield b"not a jpeg"
                time.sleep(1 / 120)

        live.window_now = spy
        try:
            out = self._run_in_thread(source(), timeout=60)
        finally:
            live.window_now = real
        self.assertIn("rep", out, out.get("exc"))
        self.assertTrue(sizes, "no live update ran")
        self.assertLessEqual(max(sizes), int(round(0.5 * 30.0)))   # window_s 0.5 at 30 fps


@unittest.skipUnless(HAVE_CV, "needs numpy + opencv-python")
class LiveWindow(unittest.TestCase):
    """live.newest_frames: the live numbers from the newest window only are the same as from the whole run."""

    def test_same_numbers_as_the_whole_history(self):
        import random
        import live
        rng = random.Random(7)
        per_frame = {}
        for i in range(400):
            if rng.random() < 0.2:
                continue                                   # a dropped frame: no entry
            per_frame[i] = [{"lens": lens, "pattern": "AB"[i % 2], "xt": rng.choice([None, rng.uniform(0, 30)]),
                             "seen": [], "corners": {}, "size": (100, 100)} for lens in "LR"]
        for top in (0, 3, 14, 15, 16, 250, 399):
            sub = {i: v for i, v in per_frame.items() if i <= top}
            whole = live.window_now([sub.get(i, []) for i in range(top + 1)], 30.0, 0.5, (344.2, 193.6), 2600.0)
            part = live.window_now(live.newest_frames(sub, top, 30.0, 0.5), 30.0, 0.5, (344.2, 193.6), 2600.0)
            self.assertEqual(whole, part, top)
            self.assertLessEqual(len(live.newest_frames(sub, top, 30.0, 0.5)), 15)


class FakeFfmpeg:
    """subprocess.Popen stand-in: stdout gives the chunks, then ends with the exit code."""

    def __init__(self, chunks, code=0, err=b""):
        import io
        self._chunks, self.code, self.killed = list(chunks), code, False
        self.stdout = self
        self.stderr = io.BytesIO(err)
        self.returncode = None

    def read(self, _n):
        if self._chunks:
            return self._chunks.pop(0)
        self.returncode = self.code
        return b""

    def poll(self):
        return self.returncode

    def kill(self):
        self.killed, self.returncode = True, 1

    def wait(self, *_):
        return self.returncode if self.returncode is not None else self.code


@unittest.skipUnless(HAVE_CV, "live.py needs numpy and opencv-python")
class CameraStream(unittest.TestCase):
    """live.camera_frames: frames split across pipe reads, and how ffmpeg ends (review on #2906)."""

    def frames(self, chunks, code=0, err=b"", take=None):
        import live
        fake = FakeFfmpeg(chunks, code, err)
        orig_popen, orig_find = live.subprocess.Popen, live.capture.find_ffmpeg
        live.subprocess.Popen = lambda *a, **k: fake
        live.capture.find_ffmpeg = lambda *_: "ffmpeg"
        try:
            gen = live.camera_frames("cam", None, 0)
            got = []
            for f in gen:
                got.append(f)
                if take is not None and len(got) >= take:
                    gen.close()
                    break
            return got
        finally:
            live.subprocess.Popen, live.capture.find_ffmpeg = orig_popen, orig_find

    @staticmethod
    def jpeg(v):
        import cv2
        import numpy as np
        return cv2.imencode(".jpg", np.full((16, 16, 3), v, np.uint8))[1].tobytes()

    def test_a_start_marker_split_across_reads_keeps_the_frame(self):
        a, b = self.jpeg(10), self.jpeg(200)
        got = self.frames([a + b[:1], b[1:]])
        self.assertEqual(got, [a, b])

    def test_a_camera_that_fails_is_an_error_not_a_quiet_end(self):
        with self.assertRaises(RuntimeError) as e:
            self.frames([], code=1, err=b"Could not find video device")
        self.assertIn("Could not find video device", str(e.exception))

    def test_a_clean_end_and_an_early_stop_raise_nothing(self):
        a = self.jpeg(10)
        self.assertEqual(self.frames([a + a], code=0), [a, a])
        self.assertEqual(self.frames([a + a + a], code=1, take=1), [a])


@unittest.skipUnless(HAVE_CV, "weave_qa.py imports the OpenCV analysis")
class LiveRunChecks(unittest.TestCase):
    def test_live_from_the_camera_refuses_another_frame_rate(self):
        import types
        import weave_qa
        a = types.SimpleNamespace(live=60, replay=None, sweep_fps=15.0)
        with self.assertRaises(ValueError) as e:
            weave_qa.run(a, log=lambda *_: None)
        self.assertIn("30", str(e.exception))
        self.assertEqual(weave_qa.main_exit_code(a), 2)

    def test_a_relative_runtime_json_reaches_the_app_absolute(self):
        import weave_qa
        seen = {}
        orig = weave_qa.subprocess.Popen

        def fake(cmd, env=None, cwd=None, **_):
            seen["env"], seen["cwd"] = env, cwd
            raise OSError("stop here")
        weave_qa.subprocess.Popen = fake
        try:
            with self.assertRaises(OSError):
                weave_qa.launch_app(os.path.abspath(__file__), [], "rel/runtime.json", 250, lambda *_: None)
        finally:
            weave_qa.subprocess.Popen = orig
        self.assertTrue(os.path.isabs(seen["env"]["XR_RUNTIME_JSON"]))


@unittest.skipUnless(HAVE_CV and HAVE_GPU, "gpu_flow.py needs numpy, opencv-python and the NVIDIA GPU path")
class FlowTrackerGeometry(unittest.TestCase):
    """gpu_flow (the default GPU path, and live mode) must place the lenses where the CPU does.
    Found with sim.py: from a camera far to one side the GPU search found 2 of 4 markers in one
    lens, and a marker it had to guess stayed 8 px off for the whole run (lens spacing 73-79 mm
    for a true 64)."""

    def test_far_left_camera_all_markers_and_true_spacing(self):
        import numpy as np
        import sweep
        import gpu_flow
        sweep.gp.set_levels("dim")
        with tempfile.TemporaryDirectory() as d:
            xs = np.linspace(-150, -110, 16)
            sweep.simulated_sweep(d, [(x, 40.0, 550.0) for x in xs], lambda x: 0.03, fps=15.0, period_s=0.25)
            frames = sorted(str(f) for f in Path(d).glob("cam_*.jpg"))
            recs = gpu_flow.records(frames, sweep.SQUEEZE)
        seps, full = [], 0
        for fr in recs[1:]:                       # the first frame is the search
            by = {r["lens"]: r for r in fr}
            full += all(len(by.get(l, {}).get("corners", {})) == 4 for l in "LR")
            if "L" in by and "R" in by:
                pos = [sweep.lens_position(by[l]["pattern"], by[l]["seen"], by[l]["corners"], 3000.0,
                                           by[l]["size"], sweep.PANEL_MM) for l in "LR"]
                seps.append(float(np.linalg.norm(pos[0] - pos[1])))
        self.assertEqual(full, len(recs) - 1, "a lens lost markers")
        self.assertAlmostEqual(float(np.median(seps)), 64.0, delta=2.0)


@unittest.skipUnless(HAVE_CV, "weave_qa.py imports the OpenCV analysis")
class RunFolders(unittest.TestCase):
    """Two runs started in the same second shared one %TEMP%/weave_qa/<time> folder and wrote over
    each other (stress.py faults, "two runs at once"). Each run must get its own."""

    def test_runs_started_in_the_same_second_get_their_own_folders(self):
        import multiprocessing.pool
        import weave_qa
        with tempfile.TemporaryDirectory() as tmp:
            old = tempfile.tempdir
            tempfile.tempdir = tmp
            real = time.strftime
            try:
                time.strftime = lambda fmt, *a: "20261215_130530"     # every run in the same second
                with multiprocessing.pool.ThreadPool(8) as pool:
                    paths = pool.map(lambda _: weave_qa.new_run_dir(), range(8))
                series = weave_qa.new_run_dir("series_")
                import run_dirs
                held = [run_dirs.in_use(p) for p in paths + [series]]
            finally:
                time.strftime = real
                tempfile.tempdir = old
                import run_dirs
                run_dirs.release_all()
            self.assertEqual(held, [True] * 9, "a new run folder is marked in use for the clean-up")
            self.assertEqual(len(set(paths)), 8, paths)
            for p in paths + [series]:
                self.assertTrue(os.path.isdir(p), p)
                self.assertEqual(os.path.dirname(p), os.path.join(tmp, "weave_qa"))
            self.assertIn(os.path.join(tmp, "weave_qa", "20261215_130530"), paths)
            self.assertIn(os.path.join(tmp, "weave_qa", "20261215_130530_8"), paths)
            self.assertEqual(os.path.basename(series), "series_20261215_130530")


class RunFolderCleanup(unittest.TestCase):
    """run_dirs.prune: %TEMP%/weave_qa was never cleaned (48 GB on one PC, 12-15). Keep the newest N,
    never a folder in use or one changed in the last hour."""

    def _folders(self, tmp, ages_h, now):
        paths = []
        for k, age in enumerate(ages_h):
            p = os.path.join(tmp, f"run_{k}")
            os.mkdir(p)
            with open(os.path.join(p, "report.json"), "w") as f:
                f.write("{}")
            os.utime(p, (now - age * 3600, now - age * 3600))
            paths.append(p)
        return paths

    def test_keeps_the_newest_n(self):
        import run_dirs
        now = time.time()
        with tempfile.TemporaryDirectory() as tmp:
            p = self._folders(tmp, [5, 4, 3, 2, 1.5], now)
            gone = run_dirs.prune(2, log=lambda *_: None, base=tmp, now=now)
            self.assertEqual(sorted(gone), sorted(p[:3]))
            self.assertEqual(sorted(os.listdir(tmp)), ["run_3", "run_4"])

    def test_never_a_folder_in_use_or_a_young_one(self):
        import run_dirs
        now = time.time()
        with tempfile.TemporaryDirectory() as tmp:
            p = self._folders(tmp, [9, 8, 0.2, 7], now)          # run_2 changed 12 min ago
            run_dirs.hold(p[0])                                   # run_0: another run still writing it
            try:
                self.assertTrue(run_dirs.in_use(p[0]))
                self.assertFalse(run_dirs.in_use(p[1]))
                gone = run_dirs.prune(1, log=lambda *_: None, base=tmp, now=now)
            finally:
                run_dirs.release_all()
            self.assertEqual(sorted(gone), sorted([p[1], p[3]]))
            self.assertFalse(run_dirs.in_use(p[0]), "released when the holder lets go")

    def test_zero_keeps_everything(self):
        import run_dirs
        now = time.time()
        with tempfile.TemporaryDirectory() as tmp:
            self._folders(tmp, [9, 8], now)
            self.assertEqual(run_dirs.prune(0, log=lambda *_: None, base=tmp, now=now), [])
            self.assertEqual(len(os.listdir(tmp)), 2)


@unittest.skipUnless(HAVE_CV, "weave_qa.py imports the OpenCV analysis")
class KeepFramesDefault(unittest.TestCase):
    """--keep-frames auto: long or repeated live runs keep frames only when they fail (~44 GB/h)."""

    def _k(self, **kw):
        import types
        import weave_qa
        a = dict(keep_frames="auto", live=None, sweep=None, replay=None, repeat=0, distances_cm=None)
        a.update(kw)
        return weave_qa.keep_frames_for(types.SimpleNamespace(**a))

    def test_auto(self):
        self.assertEqual(self._k(live=60.0), "all")                      # one short run: as before
        self.assertEqual(self._k(live=300.0), "failed")                  # a long one
        self.assertEqual(self._k(live=60.0, repeat=5), "failed")         # the 24/7 shape
        self.assertEqual(self._k(live=60.0, distances_cm="35,55,80"), "failed")
        self.assertEqual(self._k(live=600.0, replay="C:/rec"), "all")    # frames already on disk
        self.assertEqual(self._k(sweep=20.0, repeat=5), "all")           # --sweep analyses its frames after
        self.assertEqual(self._k(live=60.0, repeat=5, keep_frames="all"), "all")
        self.assertEqual(self._k(live=10.0, keep_frames="none"), "none")


@unittest.skipUnless(HAVE_CV, "weave_qa.py imports the OpenCV analysis")
class ExitCodes(unittest.TestCase):
    """weave_qa.main_exit_code: 2 = could not run, for every way a run can stop (review on #2906)."""

    def code(self, exc=None, report=None):
        import types
        import weave_qa

        def runner(_a):
            if exc is not None:
                raise exc
            return report
        return weave_qa.main_exit_code(types.SimpleNamespace(), runner)

    def test_pass_and_fail(self):
        self.assertEqual(self.code(report={"passed": True}), 0)
        self.assertEqual(self.code(report={"passed": False}), 1)

    def test_anything_that_stops_the_run_is_2(self):
        import subprocess
        for exc in (subprocess.TimeoutExpired("ffmpeg", 5), SystemExit("ffmpeg not found"), OSError("COM5"),
                    RuntimeError("GRBL: no 'ok'"), leiasr_target.TargetError("no status"), KeyError("x")):
            with self.subTest(exc=type(exc).__name__):
                self.assertEqual(self.code(exc), 2)

    def test_live_without_the_gpu_path_is_2_with_a_reason(self):
        # A Mac (no cupy) stopped every --live run with a bare ModuleNotFoundError (hub #919)
        import contextlib
        import io
        import types
        import gpu_frames
        import weave_qa
        ran, real = [], gpu_frames.unavailable
        gpu_frames.unavailable = lambda: "ModuleNotFoundError: No module named 'cupy'"
        err = io.StringIO()
        try:
            with contextlib.redirect_stderr(err):
                code = weave_qa.main_exit_code(types.SimpleNamespace(live=20.0), lambda a: ran.append(1))
        finally:
            gpu_frames.unavailable = real
        self.assertEqual(code, 2)
        self.assertEqual(ran, [], "the run must not start")
        self.assertIn("--live needs an NVIDIA GPU", err.getvalue())
        self.assertIn("No module named 'cupy'", err.getvalue())

    def test_live_with_the_gpu_turned_off_is_2_with_a_reason(self):
        # WEAVE_QA_GPU=0 on an NVIDIA PC let --live start, then fall behind the camera on the CPU
        import contextlib
        import io
        import types
        from unittest import mock
        import weave_qa
        ran, err = [], io.StringIO()
        with mock.patch.dict(os.environ, {"WEAVE_QA_GPU": "0"}), contextlib.redirect_stderr(err):
            code = weave_qa.main_exit_code(types.SimpleNamespace(live=20.0), lambda a: ran.append(1))
        self.assertEqual(code, 2)
        self.assertEqual(ran, [], "the run must not start")
        self.assertIn("WEAVE_QA_GPU=0 turns it off", err.getvalue())

    def test_an_integer_exit_is_kept(self):
        self.assertEqual(self.code(SystemExit(1)), 1)

    def test_modes_that_need_a_sweep_or_live_run_say_so_with_2(self):
        import types
        import weave_qa
        for flag in ("repeat", "light_pair", "baseline", "save_baseline"):
            with self.subTest(flag=flag):
                a = types.SimpleNamespace(calibrate=None, sweep=False, live=False, repeat=None, light_pair=False,
                                          baseline=None, save_baseline=None)
                setattr(a, flag, 3 if flag == "repeat" else (True if flag == "light_pair" else "b1"))
                self.assertEqual(weave_qa.main_exit_code(a, weave_qa.pick_runner(a)), 2)

    def test_plain_run_is_the_default_mode(self):
        import types
        import weave_qa
        a = types.SimpleNamespace(calibrate=None, repeat=None, light_pair=False, baseline=None, save_baseline=None)
        self.assertIs(weave_qa.pick_runner(a), weave_qa.run)


@unittest.skipUnless(HAVE_CV, "the camera calibration needs numpy and opencv-python")
class CameraCalibration(unittest.TestCase):
    """calib.py + sweep.lens_position: measured lenses instead of one guessed focal length."""

    def setUp(self):
        import sweep
        self.addCleanup(sweep.set_calibration, None)

    @staticmethod
    def _camera(f=2400.0, size=(3840, 2160), cx=30.0, cy=-20.0):
        import numpy as np
        K = np.array([[f, 0, size[0] / 2 + cx], [0, f, size[1] / 2 + cy], [0, 0, 1.0]])
        return K, np.array([-0.08, 0.05, 0.0005, -0.0004, 0.0])

    def _fake_dets(self, baseline=63.0, size=(3840, 2160), still=3):
        """What detect_frame would return for a stereo camera held at 12 poses (no rendering)."""
        import cv2
        import numpy as np
        import calib
        K, D = self._camera(size=size)
        b = calib.board()
        obj = b.getChessboardCorners().astype(np.float64)
        centre = obj.mean(axis=0)
        ids = np.arange(len(obj), dtype=np.int32)
        poses = [((0, 0, -450), 0), ((-150, 0, -430), 0), ((150, 0, -430), 0), ((0, -130, -430), 0),
                 ((0, 130, -430), 0), ((0, 0, -350), 0), ((0, 0, -600), 0), ((0, 0, -450), 12),
                 ((0, 0, -450), -12), ((-90, 60, -500), 5), ((90, -60, -500), -5), ((60, 80, -520), 8)]
        dets = []
        for C, roll in poses:
            C = np.asarray(C, float)
            R0, _ = calib._pose_towards(C, roll)
            det = {"size": size}
            for lens, dx in (("L", -baseline / 2), ("R", baseline / 2)):
                Cl = C + R0.T @ np.array([dx, 0.0, 0.0])
                rv, _ = cv2.Rodrigues(R0)
                p, _ = cv2.projectPoints(obj - centre, rv, -R0 @ Cl, K, D)
                det[lens] = (ids, p.reshape(-1, 2))
            first = {"size": size, "L": (ids, det["L"][1] + 40.0), "R": (ids, det["R"][1] + 40.0)}   # arriving: moving
            dets += [first] + [det] * still
        return dets, K

    def test_calibration_reads_back_the_lenses_and_their_spacing(self):
        import calib
        dets, K = self._fake_dets()
        res = calib.calibrate_dets(dets, log=lambda *_: None)
        self.assertNotIn("error", res)
        for lens in "LR":
            self.assertAlmostEqual(res[lens]["focal_px"], 2400.0, delta=5)
            self.assertAlmostEqual(res[lens]["K"][0][2], K[0, 2], delta=3)
        self.assertAlmostEqual(res["baseline_mm"], 63.0, delta=0.3)
        self.assertEqual(res["problems"], [])
        self.assertLess(res["pair"]["baseline_sd_mm"], 0.3)
        self.assertLess(abs(res["pair"]["depth_disagree_pct"]), 0.5)
        self.assertGreater(res["coverage"]["x_pct"], 0)

    @staticmethod
    def _judged(stereo_rms=0.5, sd=0.5, dz=2.0, cover=(60.0, 40.0)):
        import calib
        lens = {"rms_px": 0.35, "views": 40, "K": [[2400, 0, 1920], [0, 2400, 1080], [0, 0, 1]], "focal_px": 2400}
        res = {"L": dict(lens), "R": dict(lens), "baseline_mm": 64.3, "stereo": {"rms_px": stereo_rms},
               "pair": {"baseline_sd_mm": sd, "depth_disagree_pct": dz},
               "coverage": {"x_pct": cover[0], "y_pct": cover[1], "distance_mm": [320, 480]}}
        return calib.judge(res), res

    def test_a_poor_stereo_fit_alone_warns_but_saves(self):
        """The real SpatialLabs Eyes recording of 12-07: per-lens fits 0.35 px and a lens spacing of
        64.3 +/- 0.5 mm view to view, but a 4 px stereo fit. A run never uses the stereo fit (each lens
        is placed against the panel by itself), so that must not throw the calibration away."""
        (verdict, probs), res = self._judged(stereo_rms=4.0, cover=(30.0, 15.0))
        self.assertEqual(probs, [])
        self.assertTrue(verdict.startswith("good"))
        self.assertIn("stereo fit error 4.0 px", verdict)
        self.assertIn("near the middle of the picture", verdict)
        self.assertEqual(len(res["warnings"]), 2)

    def test_lenses_placed_inconsistently_is_a_problem(self):
        (verdict, probs), _ = self._judged(sd=3.0)
        self.assertTrue(verdict.startswith("NOT GOOD"))
        self.assertIn("varies 3.0 mm", probs[0])

    def test_lenses_disagreeing_on_distance_is_a_problem(self):
        (verdict, probs), _ = self._judged(dz=-6.0)
        self.assertIn("disagree on distance by -6.0 %", probs[0])

    def test_good_coverage_has_no_warning(self):
        (verdict, probs), res = self._judged()
        self.assertEqual((probs, res["warnings"]), ([], []))
        self.assertNotIn("WARNING", verdict)

    def test_only_held_still_frames_are_used(self):
        import calib
        dets, _ = self._fake_dets(still=3)
        views = calib.pick_views(dets)
        # each pose: 1 arriving (moving) frame, then 3 still ones; a frame counts when it matches the
        # frame 2 before it, so only the third still frame of each pose qualifies
        self.assertEqual(len(views), 12)
        self.assertTrue(all(i % 4 == 3 for i in views))

    def test_too_few_poses_is_an_error_not_a_bad_calibration(self):
        import calib
        dets, _ = self._fake_dets()
        res = calib.calibrate_dets(dets[:12], log=lambda *_: None)
        self.assertIn("error", res)

    def test_a_calibration_with_problems_is_never_loaded(self):
        import json
        import calib
        dets, _ = self._fake_dets()
        res = calib.calibrate_dets(dets, log=lambda *_: None)
        with tempfile.TemporaryDirectory() as d:
            good = calib.save(res, os.path.join(d, "good.json"))
            self.assertIsNotNone(calib.load(good))
            res["problems"] = ["lens spacing 40 mm is outside 50-80 mm"]
            bad = calib.save(res, os.path.join(d, "bad.json"))
            self.assertIsNone(calib.load(bad))
            self.assertIsNone(calib.load(os.path.join(d, "missing.json")))
            json.loads(open(good).read())                  # plain JSON on disk

    def test_position_uses_the_calibrated_lens(self):
        import cv2
        import numpy as np
        import sweep
        size = (3840, 2160)
        K, D = self._camera(size=size)
        C = np.array([-120.0, 40.0, 480.0])
        R = sweep._look_at(C)
        rv, _ = cv2.Rodrigues(R)
        obj = sweep.object_points_mm([0, 1, 2, 3], sweep.PANEL_MM)
        corners = {i: cv2.projectPoints(P, rv, -R @ C, K, D)[0].reshape(-1, 2) for i, P in obj.items()}
        # the guess: live.py's fixed focal length, centred principal point, no distortion
        guessed = sweep.lens_position("A", [0, 1, 2, 3], corners, 2600.0, size, sweep.PANEL_MM, "L")
        sweep.set_calibration({"size": list(size), "L": {"K": K, "dist": D}, "R": {"K": K, "dist": D}})
        measured = sweep.lens_position("A", [0, 1, 2, 3], corners, 2400.0, size, sweep.PANEL_MM, "L")
        np.testing.assert_allclose(measured, C, atol=1.0)
        self.assertGreater(float(np.linalg.norm(guessed - C)), 20.0)  # the guess is tens of mm off
        # a calibration for another frame size is not used
        sweep.set_calibration({"size": [1920, 1080], "L": {"K": K, "dist": D}, "R": {"K": K, "dist": D}})
        np.testing.assert_allclose(sweep.lens_position("A", [0, 1, 2, 3], corners, 2600.0, size,
                                                       sweep.PANEL_MM, "L"), guessed)

    def test_sweep_report_uses_the_calibration_and_checks_the_spacing(self):
        import numpy as np
        import sweep
        sweep.gp.set_levels("dim")
        d = os.path.join(tempfile.gettempdir(), "weave_qa_test_calib_sweep")
        xs = np.linspace(-120, 120, 16)
        sweep.simulated_sweep(d, [(x, 40.0, 550.0) for x in xs], lambda x: 0.03, fps=8.0, period_s=0.25)
        f, size = 3000.0, (int(1920 * sweep.SQUEEZE), 2160)
        K = np.array([[f, 0, size[0] / 2], [0, f, size[1] / 2], [0, 0, 1.0]])
        sweep.set_calibration({"size": list(size), "created": "test", "baseline_mm": 64.0,
                               "L": {"K": K, "dist": np.zeros(5)}, "R": {"K": K, "dist": np.zeros(5)}})
        from unittest import mock
        with mock.patch.dict(os.environ, {"WEAVE_QA_GPU": "0"}):   # the geometry, not the GPU tracker:
            # at this coarse 8 fps (16 mm a frame) the GPU's frame-to-frame tracking loses markers
            rep = sweep.analyse_sweep(d, fps=8.0, window_s=0.5, log=lambda *_: None)
        self.assertTrue(rep["focal_from"].startswith("calibration"))
        self.assertAlmostEqual(rep["lens_separation_mm"], 64.0, delta=3.0)
        self.assertTrue(rep["geometry_check"]["ok"])


@unittest.skipUnless(HAVE_CV, "the repeatability summary needs numpy")
class Repeatability(unittest.TestCase):
    """series.py: N runs of the same sweep, and whether the answer holds still."""

    @staticmethod
    def _rep(L=4.0, R=6.0, n=20, flat=0, swapped=0, dist=450.0, passed=True, jitter=0.0, seed=0):
        import numpy as np
        rng = np.random.default_rng(seed)
        ws = []
        for i in range(n):
            if i < flat:
                l, r = 3.0, 900.0
            elif i < flat + swapped:
                l, r = 800.0, 900.0
            else:
                l, r = L + rng.normal(0, 0.5) + jitter, R + rng.normal(0, 0.5) + jitter
            ws.append({"t0": i * 0.25, "L": l, "R": r, "camera_mm": [-100 + 10 * i, 20.0, dist]})
        ws.append({"t0": 99, "L": None, "R": None, "camera_mm": None})       # unread: ignored
        return {"windows": ws, "passed": passed}

    def test_the_same_sweep_five_times_is_repeatable(self):
        import series
        runs = [(f"run_{k}", self._rep(seed=k)) for k in range(5)]
        s = series.summarise(runs)
        self.assertEqual(s["verdict"], "REPEATABLE", s["problems"])
        self.assertAlmostEqual(s["stats"]["median_L"]["mean"], 4.0, delta=0.5)
        self.assertEqual(s["runs"][0]["windows_read"], 20)

    def test_a_drifting_median_is_not_repeatable(self):
        import series
        runs = [(f"run_{k}", self._rep(jitter=2.0 * k, seed=k)) for k in range(4)]   # +0..+6 pp
        s = series.summarise(runs)
        self.assertEqual(s["verdict"], "NOT REPEATABLE")
        self.assertTrue(any("median crosstalk, left lens" in p for p in s["problems"]))

    def test_2d_and_swapped_windows_are_not_counted_as_crosstalk(self):
        import series
        m = series.metrics(self._rep(flat=5, swapped=2))
        self.assertAlmostEqual(m["share_flat"], 5 / 20)
        self.assertAlmostEqual(m["share_swapped"], 2 / 20)
        self.assertLess(m["high"], 10.0)                    # the 900 % windows did not leak into it

    def test_runs_that_disagree_on_pass_fail_are_flagged(self):
        import series
        runs = [("a", self._rep(passed=True)), ("b", self._rep(passed=False, seed=1))]
        s = series.summarise(runs)
        self.assertTrue(any("disagree on pass/fail" in p for p in s["problems"]))

    def test_another_distance_is_a_note_not_a_weave_problem(self):
        import series
        runs = [("a", self._rep(dist=400.0)), ("b", self._rep(dist=550.0, seed=1))]
        s = series.summarise(runs)
        self.assertEqual(s["verdict"], "REPEATABLE")
        self.assertTrue(any("camera distance differs" in n for n in s["notes"]))

    def test_one_run_is_not_enough(self):
        import series
        self.assertEqual(series.summarise([("a", self._rep())])["verdict"], "NOT ENOUGH RUNS")

    def test_the_page_and_json_are_written(self):
        import series
        s = series.summarise([(f"run_{k}", self._rep(seed=k)) for k in range(3)])
        with tempfile.TemporaryDirectory() as d:
            page = series.write(d, s)
            self.assertIn("REPEATABLE", open(page, encoding="utf-8").read())
            self.assertTrue(os.path.isfile(os.path.join(d, "series.json")))

    def test_repeat_runs_n_times_into_one_series(self):
        import json
        import types
        from unittest import mock
        import weave_qa
        calls = []

        def fake_run(b, log):
            calls.append(b.out)
            os.makedirs(os.path.join(b.out, "sweep"))
            with open(os.path.join(b.out, "sweep", "sweep_report.json"), "w") as f:
                json.dump(self._rep(seed=len(calls)), f)
            return {"passed": True}

        with tempfile.TemporaryDirectory() as d:
            a = types.SimpleNamespace(out=d, repeat=3, repeat_gap=0.0, no_speak=True, max_crosstalk=15.0)
            with mock.patch.object(weave_qa, "run", fake_run):
                summ = weave_qa.run_repeat(a, log=lambda *_: None)
            self.assertEqual([os.path.basename(c) for c in calls], ["run_01", "run_02", "run_03"])
            self.assertEqual(len(summ["runs"]), 3)
            self.assertTrue(os.path.isfile(os.path.join(d, "series.html")))


@unittest.skipUnless(HAVE_CV, "the distances runner and summary need numpy and opencv-python")
class Distances(unittest.TestCase):
    """distances.py + --distances-cm: the same sweep near, at the design distance and far."""

    _rep = staticmethod(Repeatability._rep)

    def test_cm_list_is_sorted_near_to_far_and_checked(self):
        import distances
        self.assertEqual(distances.parse_cm("80, 35,55"), [35.0, 55.0, 80.0])
        self.assertEqual(distances.folder(37.5), "d_37.5cm")
        for bad in ("55", "a,b", "0,40"):
            with self.assertRaises(ValueError):
                distances.parse_cm(bad)

    def test_every_distance_at_its_distance_and_passed_is_pass(self):
        import distances
        by = [(cm, [("run", self._rep(dist=cm * 10, seed=i))]) for i, cm in enumerate((35, 55, 80))]
        s = distances.summarise(by)
        self.assertEqual(s["verdict"], "PASS", s["problems"])
        self.assertEqual([r["cm"] for r in s["distances"]], [35, 55, 80])

    def test_a_failed_distance_is_named(self):
        import distances
        by = [(35, [("run", self._rep(dist=350))]), (80, [("run", self._rep(dist=800, passed=False, seed=1))])]
        s = distances.summarise(by)
        self.assertEqual(s["verdict"], "FAIL")
        self.assertIn("failed at 80 cm", s["problems"][0])

    def test_a_run_off_its_distance_is_incomplete_not_a_weave_failure(self):
        import distances
        by = [(35, [("run", self._rep(dist=350))]), (80, [("run", self._rep(dist=600, seed=1))])]
        s = distances.summarise(by, tol_mm=50.0)
        self.assertEqual(s["verdict"], "INCOMPLETE")
        self.assertTrue(any("80 cm" in p and "60 cm" in p for p in s["problems"]), s["problems"])

    def test_crosstalk_changing_with_distance_is_noted(self):
        import distances
        by = [(35, [("run", self._rep(L=3.0, R=3.0, dist=350))]),
              (80, [("run", self._rep(L=11.0, R=11.0, dist=800, seed=1))])]
        s = distances.summarise(by)
        self.assertTrue(any("changes with distance" in n for n in s["notes"]), s["notes"])

    def test_runner_steers_each_distance_and_repeats_inside_it(self):
        import json
        import types
        from unittest import mock
        import distances
        import weave_qa
        calls = []

        def fake_run(b, log):
            calls.append((os.path.relpath(b.out, root), b.target_cm, b.sim_z_mm))
            os.makedirs(os.path.join(b.out, "sweep"))
            with open(os.path.join(b.out, "sweep", "sweep_report.json"), "w") as f:
                json.dump(self._rep(dist=b.target_cm * 10, seed=len(calls)), f)
            return {"passed": True}

        with tempfile.TemporaryDirectory() as root:
            a = types.SimpleNamespace(out=root, distances_cm="80,35", repeat=2, repeat_gap=0.0, no_speak=True,
                                      max_crosstalk=15.0, tolerance_cm=5.0)
            with mock.patch.object(weave_qa, "run", fake_run):
                summ = weave_qa.run_distances(a, log=lambda *_: None)
            self.assertEqual([(c[0].replace(os.sep, "/"), c[1]) for c in calls],
                             [("d_35cm/run_01", 35.0), ("d_35cm/run_02", 35.0),
                              ("d_80cm/run_01", 80.0), ("d_80cm/run_02", 80.0)])
            self.assertEqual(calls[0][2], 350.0)
            self.assertEqual(summ["verdict"], "PASS", summ["problems"])
            self.assertEqual([r["runs"] for r in summ["distances"]], [2, 2])
            with open(os.path.join(root, "distances.html"), encoding="utf-8") as f:
                page = f.read()
            self.assertIn("35 cm", page)
            self.assertIn("d_35cm/series.html", page)
            self.assertEqual(len(distances.load(root)), 2)

    def test_needs_a_sweep_or_live_and_no_baseline(self):
        import weave_qa
        a = weave_qa.parse_args(["--distances-cm", "35,55,80"])
        self.assertEqual(weave_qa.main_exit_code(a, weave_qa.pick_runner(a)), 2)
        a = weave_qa.parse_args(["--live", "10", "--distances-cm", "35,55", "--baseline", "x"])
        self.assertEqual(weave_qa.main_exit_code(a, weave_qa.pick_runner(a)), 2)


@unittest.skipUnless(HAVE_CV, "the light on/off check needs numpy and opencv-python")
class LightPair(unittest.TestCase):
    """lightpair.py: the light-off run is the reference for the reflection correction."""

    @staticmethod
    def _run(on_raw, on_cor, off_raw, off_cor, black):
        def rep(v):
            return {"windows": [{"L": v, "R": v, "camera_mm": [x, 0.0, 500.0]} for x in range(-100, 101, 20)]}
        return {"black": black, "raw": rep(on_raw), "corrected": rep(on_cor),
                "median": {"raw": {"L": on_raw, "R": on_raw}, "corrected": {"L": on_cor, "R": on_cor}}}, \
               {"black": black / 2.0 if black else None, "raw": rep(off_raw), "corrected": rep(off_cor),
                "median": {"raw": {"L": off_raw, "R": off_raw}, "corrected": {"L": off_cor, "R": off_cor}}}

    def test_a_correction_that_lands_on_the_reference_is_right(self):
        import lightpair
        res = lightpair.compare(*self._run(2.0, 5.2, 5.0, 5.0, 0.02))
        self.assertTrue(res["light_changed"])
        self.assertIn("RIGHT", res["lenses"]["L"]["verdict"])
        self.assertAlmostEqual(res["lenses"]["L"]["on_raw_minus_ref"], -3.0)

    def test_overshooting_further_than_raw_is_wrong(self):
        import lightpair
        res = lightpair.compare(*self._run(3.0, 10.0, 5.0, 5.0, 0.02))
        self.assertIn("WRONG", res["lenses"]["R"]["verdict"])

    def test_changing_the_light_off_run_is_called_out(self):
        import lightpair
        res = lightpair.compare(*self._run(2.0, 5.0, 5.0, 8.0, 0.02))
        self.assertIn("not there", res["lenses"]["L"]["verdict"])

    def test_no_light_change_is_a_problem(self):
        import lightpair
        on, off = self._run(5.0, 5.0, 5.0, 5.0, 0.02)
        off["black"] = 0.019
        res = lightpair.compare(on, off)
        self.assertFalse(res["light_changed"])
        self.assertTrue(res["problems"])
        self.assertIn("no real difference", res["lenses"]["L"]["verdict"])

    def test_2d_windows_are_left_out(self):
        import lightpair
        on, off = self._run(2.0, 5.0, 5.0, 5.0, 0.02)
        on["raw"]["windows"].append({"L": 3.0, "R": 900.0, "camera_mm": [0.0, 0.0, 500.0]})
        res = lightpair.compare(on, off)
        self.assertAlmostEqual(res["lenses"]["L"]["on_raw_minus_ref"], -3.0)

    def test_the_pair_asks_for_the_light_and_compares(self):
        import types
        from unittest import mock
        import lightpair
        import weave_qa
        asked, outs = [], []

        def fake_run(b, log):
            outs.append(b.out)
            os.makedirs(os.path.join(b.out, "sweep"))
            open(os.path.join(b.out, "sweep", "cam_0001.jpg"), "wb").close()
            return {"passed": True}

        on, off = self._run(2.0, 5.0, 5.0, 5.0, 0.02)
        with tempfile.TemporaryDirectory() as d:
            a = types.SimpleNamespace(out=d, no_speak=True, sweep_fps=30.0, window_s=0.5, panel_mm=(344.2, 193.6))
            with mock.patch.object(weave_qa, "run", fake_run), \
                    mock.patch.object(lightpair, "analyse_run", side_effect=[on, off]):
                res = weave_qa.run_light_pair(a, log=lambda *_: None, ask=asked.append)
            self.assertEqual([os.path.basename(o) for o in outs], ["light_on", "light_off"])
            self.assertIn("ON", asked[0])
            self.assertIn("OFF", asked[1])
            self.assertIn("RIGHT", res["lenses"]["L"]["verdict"])
            self.assertTrue(os.path.isfile(os.path.join(d, "light.html")))


@unittest.skipUnless(HAVE_CV, "the baseline comparison needs numpy")
class Baseline(unittest.TestCase):
    """baseline.py: a new build against a saved run, judged against run-to-run noise."""

    def _series(self, root, L=(4.0,), flat=0, dist=450.0):
        import json
        for k, l in enumerate(L):
            d = os.path.join(root, f"run_{k + 1:02d}", "sweep")
            os.makedirs(d)
            rep = Repeatability._rep(L=l, flat=flat, dist=dist, seed=k)
            with open(os.path.join(d, "sweep_report.json"), "w") as f:
                json.dump(rep, f)
        return root

    def _save_and_compare(self, base_kw, new_kw):
        from unittest import mock
        import baseline
        with tempfile.TemporaryDirectory() as d,                 mock.patch.object(baseline, "versions", lambda *_: {"runtime": "test"}):
            b = self._series(os.path.join(d, "base"), **base_kw)
            n = self._series(os.path.join(d, "new"), **new_kw)
            baseline.save("t", b, directory=os.path.join(d, "bl"))
            res, page = baseline.compare_dir("t", n, directory=os.path.join(d, "bl"))
            self.assertTrue(os.path.isfile(page))
            return res

    def test_a_repeat_baseline_reads_only_this_calls_runs(self):
        """Review on #2987: a failing run_03 left in --out by an earlier --repeat 3 must not end up
        in the baseline saved (or compared) after this --repeat 2."""
        import json
        import time as t
        import types
        from unittest import mock
        import baseline
        import weave_qa as wq
        real_save = baseline.save
        with tempfile.TemporaryDirectory() as d, \
                mock.patch.object(baseline, "versions", lambda *_: {"runtime": "test"}):
            root = os.path.join(d, "series")
            stale = os.path.join(root, "run_03", "sweep")
            os.makedirs(stale)
            with open(os.path.join(stale, "sweep_report.json"), "w") as f:
                json.dump(Repeatability._rep(L=30.0, R=30.0, passed=False), f)
            old = t.time() - 3600
            os.utime(os.path.join(stale, "sweep_report.json"), (old, old))
            t0 = t.time() - 1
            self._series(root, L=(4.0, 4.2))                       # this call: run_01, run_02
            dirs = [os.path.join(root, f"run_{k:02d}") for k in (1, 2)]
            a = types.SimpleNamespace(sim=None, baseline=None, save_baseline="b1", runtime_json=None,
                                      max_crosstalk=15.0)
            # baseline.save's directory default is bound at definition (review note 4), so name it
            with mock.patch.object(baseline, "save", lambda *x, **k: real_save(*x, directory=os.path.join(d, "bl"), **k)):
                wq.baseline_steps(a, root, log=lambda *_: None, runs=(dirs, t0))
            with open(os.path.join(d, "bl", "b1.json")) as f:
                saved = json.load(f)
            self.assertEqual([r["name"] for r in saved["runs"]], ["run_01", "run_02"])
            self.assertEqual(saved["passed"], [True, True])
            # without the selection (a plain run folder or series) every run_* is still read
            self.assertEqual(len(baseline.collect(root)["runs"]), 3)

    def test_repeat_hands_its_runs_to_the_baseline_step(self):
        import series
        import types
        from unittest import mock
        import weave_qa as wq
        good = series.summarise([(f"run_{k}", Repeatability._rep(seed=k)) for k in range(2)])
        sel = (["r1", "r2"], 123.0)
        seen = []
        a = types.SimpleNamespace(calibrate=None, sweep=True, live=False, repeat=2, light_pair=False,
                                  distances_cm=None, baseline=None, save_baseline="b1", out=None)
        with mock.patch.object(wq, "run_repeat", lambda a_: dict(good, out="x", runs_since=sel)), \
                mock.patch.object(wq, "baseline_steps", lambda a_, p, **k: seen.append(k.get("runs")) or True):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 0)
        self.assertEqual(seen, [sel])

    def test_the_same_weave_is_no_regression(self):
        res = self._save_and_compare({"L": (4.0, 4.5, 3.8)}, {"L": (4.2, 3.9, 4.4)})
        self.assertEqual(res["verdict"], "NO REGRESSION", res)

    def test_more_crosstalk_than_the_noise_is_worse(self):
        res = self._save_and_compare({"L": (4.0, 4.5, 3.8)}, {"L": (9.0, 9.5, 8.8)})
        self.assertEqual(res["verdict"], "WORSE")
        self.assertIn("median crosstalk, left lens", res["worse"])

    def test_less_crosstalk_is_better_not_worse(self):
        res = self._save_and_compare({"L": (9.0,)}, {"L": (3.0,)})
        self.assertEqual(res["verdict"], "NO REGRESSION")
        self.assertEqual([m["verdict"] for m in res["measures"] if m["key"] == "median_L"], ["better"])

    def test_more_2d_is_worse(self):
        res = self._save_and_compare({"L": (4.0,)}, {"L": (4.0,), "flat": 8})
        self.assertIn("share of time 2D (tracker lost the camera)", res["worse"])

    def test_a_noisy_baseline_widens_the_tolerance(self):
        res = self._save_and_compare({"L": (3.0, 9.0)}, {"L": (8.0,)})            # spread 6 pp
        m = [m for m in res["measures"] if m["key"] == "median_L"][0]
        self.assertGreaterEqual(m["tolerance"], 5.5)
        self.assertEqual(m["verdict"], "same")

    def test_another_distance_and_single_runs_get_notes(self):
        res = self._save_and_compare({"L": (4.0,), "dist": 400.0}, {"L": (4.0,), "dist": 550.0})
        self.assertTrue(any("camera distance" in n for n in res["notes"]))
        self.assertTrue(any("one run on each side" in n for n in res["notes"]))

    def test_a_missing_baseline_says_how_to_make_one(self):
        import baseline
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(FileNotFoundError) as cm:
                baseline.load("nope", d)
            self.assertIn("--save-baseline", str(cm.exception))


@unittest.skipUnless(HAVE_CV, "brightness stability needs numpy and opencv-python")
class BrightnessStability(unittest.TestCase):
    """Brightness stability: the white's frame-to-frame rms, read without trusting the camera's curve."""

    def _recs(self, bright, leak=0.025, C=(20.0, 40.0, 550.0), seed=1):
        import cv2
        import numpy as np
        import sweep
        r = sweep.FrameRenderer(f=2600.0, size=(1920, 2160))
        img = r.frame(np.array(C), "A", leak, bright=bright, rng=np.random.default_rng(seed))
        with tempfile.TemporaryDirectory() as d:
            fp = os.path.join(d, "f.jpg")
            cv2.imwrite(fp, img, [cv2.IMWRITE_JPEG_QUALITY, 92])
            return {r_["lens"]: r_ for r_ in sweep.frame_records(fp, sweep.PANEL_MM)}

    def test_a_brighter_panel_reads_as_its_step(self):
        import sweep
        a, b = self._recs(1.0), self._recs(1.04, seed=2)
        for lens in "LR":
            self.assertAlmostEqual(sweep.brightness_step(a[lens], b[lens]), 0.04, delta=0.006)

    def test_a_steady_panel_reads_near_zero(self):
        import sweep
        a, b = self._recs(1.0), self._recs(1.0, seed=2)
        self.assertLess(abs(sweep.brightness_step(a["L"], b["L"])), 0.004)

    def test_steps_pair_only_neighbouring_frames_and_summarise(self):
        import sweep
        base = self._recs(1.0)["L"]
        recs = [dict(base, t=t) for t in (0.0, 1 / 30, 2 / 30, 0.5, 0.5 + 1 / 30)]  # a gap between 2/30 and 0.5
        steps = sweep.brightness_steps(recs, fps=30.0)
        self.assertEqual(len(steps["L"]), 3)
        self.assertEqual(steps["R"], [])
        s = sweep.brightness_summary([(k, v) for k, v in enumerate([0.01, -0.01, 0.01, -0.01, 0.01])])
        self.assertAlmostEqual(s["rms_pct"], 1.0, places=6)
        self.assertEqual((s["pairs"], s["max_pct"]), (5, 1.0))
        self.assertIsNone(sweep.brightness_summary([(0, 0.01)])["rms_pct"])

    def test_verdict_text_series_and_sim_truth(self):
        import series
        import sim
        import sweep
        rep = {"brightness": {"L": {"rms_pct": 0.21}, "R": {"rms_pct": 0.9}}, "windows": []}
        self.assertEqual(sweep.brightness_text(rep), "white frame to frame rms L 0.21 % R 0.90 %")
        self.assertIsNone(sweep.brightness_text({"windows": []}))
        self.assertEqual(series.metrics(rep)["bright_rms"], 0.9)
        self.assertEqual(series._v(0.9, "%2"), "0.90 %")
        self.assertEqual(sim.true_brightness_rms(sim.truth(sim.scenario("good"))["white"]), 0.0)
        self.assertGreater(sim.true_brightness_rms(sim.truth(sim.scenario("pump"))["white"]), 0.5)


@unittest.skipUnless(HAVE_CV, "weave_qa.py and sim.py import the OpenCV analysis")
class SimulatedCamera(unittest.TestCase):
    def test_positions_parse_and_a_typo_says_what_is_wrong(self):
        import weave_qa
        self.assertEqual(weave_qa.parse_positions("x=-150;x=0,z=600"), [{"x": -150.0}, {"x": 0.0, "z": 600.0}])
        for bad in ("x0", "x=left", "w=10"):
            with self.assertRaises(ValueError) as cm:
                weave_qa.parse_positions(bad)
            self.assertIn("--positions", str(cm.exception))

    def test_lag_truth_stays_physical(self):
        """The lag model was quadratic without a bound: 321 % crosstalk on a quick move."""
        import numpy as np
        import sim
        tr = sim.truth(sim.scenario("lag", seconds=20.0))
        self.assertLessEqual(float(np.max(tr["leak_pct"])), 2.5 + 60.0 + 1e-9)
        self.assertGreater(float(np.max(tr["leak_pct"])), 10.0)              # still shows on the moves

    def test_follows_face_truth_grows_away_from_the_face(self):
        import numpy as np
        import sim
        tr = sim.truth(sim.scenario("follows-face", seconds=12.0))
        x, leak = np.asarray(tr["x"]), np.asarray(tr["leak_pct"])
        self.assertLess(float(np.max(leak[np.abs(x) < 5])), 4.0)             # at the face: clean
        self.assertGreater(float(np.min(leak[np.abs(x) > 100])), 30.0)       # far from it: bad

    def test_sim_switch_keeps_the_tracker_switch(self):
        import weave_qa
        a = weave_qa.parse_args(["--sim", "good", "--sweep", "16", "--sim-switch", "--out", tempfile.mkdtemp()])
        import sim
        orig = sim.render_for_run
        sim.render_for_run = lambda *args, **kw: "video.mp4"
        try:
            weave_qa.apply_sim(a, a.out, 16, lambda *_: None)
        finally:
            sim.render_for_run = orig
            weave_qa.SILENT = False
        self.assertFalse(a.no_switch)
        b = weave_qa.parse_args(["--sim", "good", "--sweep", "16", "--out", tempfile.mkdtemp()])
        sim.render_for_run = lambda *args, **kw: "video.mp4"
        try:
            weave_qa.apply_sim(b, b.out, 16, lambda *_: None)
        finally:
            sim.render_for_run = orig
            weave_qa.SILENT = False
        self.assertTrue(b.no_switch)

    def test_light_pair_takes_the_light_scenarios_and_asks_nothing(self):
        import weave_qa
        a = weave_qa.parse_args(["--sim", "good", "--sweep", "16", "--light-pair", "--out", tempfile.mkdtemp()])
        seen = []
        orig_run = weave_qa.run
        weave_qa.run = lambda b, log=print: seen.append(b.sim) or {"passed": True, "out": b.out}
        try:
            with self.assertRaises(RuntimeError):                            # no frames from the fake runs
                weave_qa.run_light_pair(a, log=lambda *_: None, ask=lambda *_: self.fail("asked for Enter"))
        finally:
            weave_qa.run = orig_run
        self.assertEqual(seen, ["light-on", "light-off"])

    def test_repeat_gives_each_run_its_own_noise_and_no_wait(self):
        import weave_qa
        a = weave_qa.parse_args(["--sim", "good", "--sweep", "16", "--repeat", "3", "--out", tempfile.mkdtemp()])
        seeds, t0 = [], time.time()
        orig_run = weave_qa.run
        weave_qa.run = lambda b, log=print: seeds.append(b.sim_seed) or {"passed": True, "out": b.out}
        try:
            weave_qa.run_repeat(a, log=lambda *_: None)
        finally:
            weave_qa.run = orig_run
        self.assertEqual(seeds, [101, 102, 103])
        self.assertLess(time.time() - t0, a.repeat_gap)


@unittest.skipUnless(HAVE_CV, "weave_qa.py, series.py and sweep.py import numpy and the OpenCV analysis")
class CouldNotMeasure(unittest.TestCase):
    """Review on #2987: a run that could not measure exits 2, and --repeat needs every run to pass."""

    _rep = staticmethod(Repeatability._rep)

    def _mode(self, **kw):
        import types
        import weave_qa
        a = types.SimpleNamespace(calibrate=None, sweep=True, live=False, repeat=None, light_pair=False,
                                  distances_cm=None, baseline=None, save_baseline=None, out=None)
        for k, v in kw.items():
            setattr(a, k, v)
        return a, weave_qa

    def test_repeatable_but_failing_is_a_fail(self):
        import series
        from unittest import mock
        runs = [(f"run_{k}", self._rep(L=30.0, R=30.0, passed=False, seed=k)) for k in range(5)]
        s = series.summarise(runs)
        self.assertEqual(s["verdict"], "REPEATABLE", s["problems"])      # they agree ...
        self.assertIs(s["weave_passed"], False)                          # ... on a fail
        a, wq = self._mode(repeat=5)
        with mock.patch.object(wq, "run_repeat", lambda a_: dict(s, out="x")), \
                mock.patch.object(wq, "baseline_steps", lambda a_, p, **k: True):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 1)
        good = series.summarise([(f"run_{k}", self._rep(seed=k)) for k in range(5)])
        with mock.patch.object(wq, "run_repeat", lambda a_: dict(good, out="x")), \
                mock.patch.object(wq, "baseline_steps", lambda a_, p, **k: True):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 0)

    def test_series_cli_exit_codes(self):
        import json
        import series
        with tempfile.TemporaryDirectory() as root:
            for k in range(3):
                d = os.path.join(root, f"run_{k:02d}", "sweep")
                os.makedirs(d)
                with open(os.path.join(d, "sweep_report.json"), "w") as f:
                    json.dump(self._rep(L=30.0, R=30.0, passed=False, seed=k), f)
            old = sys.argv
            sys.argv = ["series.py", os.path.join(root, "run_*"), "--out", root]
            try:
                self.assertEqual(series.main(), 1)
            finally:
                sys.argv = old

    def test_not_enough_runs_and_unmeasured_runs_are_2(self):
        import series
        from unittest import mock
        a, wq = self._mode(repeat=3)
        one = series.summarise([("run_1", self._rep())])
        self.assertEqual(one["verdict"], "NOT ENOUGH RUNS")
        with mock.patch.object(wq, "run_repeat", lambda a_: dict(one, out="x")):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 2)
        short = dict(self._rep(n=3), incomplete="not enough of the sweep was readable")
        two = series.summarise([("run_1", self._rep()), ("run_2", short)])
        self.assertIsNone(two["weave_passed"])
        with mock.patch.object(wq, "run_repeat", lambda a_: dict(two, out="x")), \
                mock.patch.object(wq, "baseline_steps", lambda a_, p, **k: True):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 2)

    def test_a_short_sweep_is_2_not_a_weave_fail(self):
        import sweep
        rep = {"same_view_windows": 0, "swapped_windows": 0, "windows_used": 2, "covered_x_mm": [0.0, 30.0],
               "windows": [], "worst": {"L": 1, "R": 1, "camera_mm": None}, "median": {"L": 1, "R": 1}}
        ok, why = sweep.judge(rep, 15.0)
        self.assertFalse(ok)
        self.assertEqual(rep["incomplete"], why)
        a, wq = self._mode()
        self.assertEqual(wq.main_exit_code(a, lambda a_: {"passed": False, "incomplete": why}), 2)
        # a 2D or swapped weave stays a weave failure even on a short sweep
        rep2 = dict(rep, swapped_windows=2)
        rep2.pop("incomplete")
        self.assertFalse(sweep.judge(rep2, 15.0)[0])
        self.assertNotIn("incomplete", rep2)

    def test_calibrate_light_pair_and_distances_that_could_not_measure_are_2(self):
        from unittest import mock
        a, wq = self._mode(calibrate=30)
        with mock.patch.object(wq, "run_calibrate", lambda a_: False):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 2)
        a, wq = self._mode(light_pair=True)
        with mock.patch.object(wq, "run_light_pair", lambda a_: {"light_changed": False}):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 2)
        lenses = {"L": {"matched_bins": 6}, "R": {"matched_bins": 6}}
        with mock.patch.object(wq, "run_light_pair", lambda a_: {"light_changed": True, "lenses": lenses}):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 0)
        none = {"L": {"matched_bins": 0}, "R": {"matched_bins": 0}}       # no common positions
        with mock.patch.object(wq, "run_light_pair", lambda a_: {"light_changed": True, "lenses": none}):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 2)
        a, wq = self._mode(distances_cm="35,80")
        for verdict, code in (("INCOMPLETE", 2), ("FAIL", 1), ("PASS", 0)):
            with self.subTest(verdict=verdict), mock.patch.object(
                    wq, "run_distances", lambda a_, v=verdict: {"verdict": v, "passed": v == "PASS",
                                                                "problems": ["80 cm: no readings"]}):
                self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), code)

    def test_a_distance_without_positions_or_folder_is_incomplete(self):
        import json
        import distances
        no_pos = self._rep(dist=350)
        for w in no_pos["windows"]:
            w["camera_mm"] = None
        s = distances.summarise([(35, [("run", no_pos)]), (80, [("run", self._rep(dist=800, seed=1))])])
        self.assertEqual(s["verdict"], "INCOMPLETE", s["problems"])
        with tempfile.TemporaryDirectory() as root:
            for cm in (35, 55):                      # 55 is left over from an earlier run in the same --out
                d = os.path.join(root, f"d_{cm}cm", "sweep")
                os.makedirs(d)
                with open(os.path.join(d, "sweep_report.json"), "w") as f:
                    json.dump(self._rep(dist=cm * 10), f)
            got = distances.load(root, only=[35.0, 80.0])
            self.assertEqual([(cm, len(runs)) for cm, runs in got], [(35.0, 1), (80.0, 0)])
            self.assertEqual(distances.summarise(got)["verdict"], "INCOMPLETE")


@unittest.skipUnless(HAVE_CV, "the calibration checks need numpy and opencv-python")
class MissingReadings(unittest.TestCase):
    """Copilot on #2987 (second round): a run, distance or comparison with no reading is unknown,
    never quietly left out so that what remains can pass."""

    _rep = staticmethod(Repeatability._rep)

    @staticmethod
    def _unread():
        return {"windows": [{"t0": i, "L": None, "R": None, "camera_mm": None} for i in range(10)], "passed": True}

    @staticmethod
    def _write(run_dir, rep, age_s=0.0):
        import json
        d = os.path.join(run_dir, "sweep")
        os.makedirs(d, exist_ok=True)
        p = os.path.join(d, "sweep_report.json")
        with open(p, "w") as f:
            json.dump(rep, f)
        if age_s:
            t = time.time() - age_s
            os.utime(p, (t, t))

    def test_an_unreadable_run_keeps_a_series_from_passing(self):
        import series
        runs = [("run_01", self._rep(seed=1)), ("run_02", self._rep(seed=2)), ("run_03", self._unread())]
        s = series.summarise(runs)
        self.assertIsNone(s["weave_passed"])
        self.assertTrue(any("run_03" in n for n in s["notes"]), s["notes"])
        # a measured failure still wins over an unknown
        runs[1] = ("run_02", self._rep(seed=2, passed=False))
        self.assertIs(series.summarise(runs)["weave_passed"], False)

    def test_repeat_counts_this_invocations_runs_only(self):
        """run_02 fails this time; a passing run_02 left by an earlier run in the same --out must not stand in."""
        import types
        from unittest import mock
        import weave_qa as wq
        with tempfile.TemporaryDirectory() as root:
            self._write(os.path.join(root, "run_02"), self._rep(seed=9), age_s=3600)    # stale
            self._write(os.path.join(root, "run_03"), self._rep(seed=8), age_s=3600)    # not asked for this time

            def fake_run(b, log):
                if b.out.endswith("run_02"):
                    raise RuntimeError("camera unplugged")
                self._write(b.out, self._rep(seed=1))
                return {"passed": True, "out": b.out}
            a = types.SimpleNamespace(out=root, repeat=2, no_speak=True, sim=None, repeat_gap=0, max_crosstalk=15.0)
            with mock.patch.object(wq, "run", fake_run):
                s = wq.run_repeat(a, log=lambda *_: None)
            self.assertEqual([r["name"] for r in s["runs"]], ["run_01", "run_02"])
            self.assertIsNone(s["weave_passed"])
            self.assertEqual(s["verdict"], "NOT ENOUGH RUNS")

    def test_distances_count_this_invocations_run_only(self):
        """A single run at 80 cm that failed to start must not borrow an older --repeat's run_* there."""
        import types
        from unittest import mock
        import weave_qa as wq
        with tempfile.TemporaryDirectory() as root:
            self._write(os.path.join(root, "d_80cm", "run_01"), self._rep(dist=800, seed=5), age_s=3600)

            def fake_run(b, log):
                if b.target_cm == 80:
                    raise RuntimeError("tracker did not switch")
                self._write(b.out, self._rep(dist=b.target_cm * 10, seed=1))
                return {"passed": True, "out": b.out}
            a = types.SimpleNamespace(out=root, distances_cm="35,80", repeat=None, no_speak=True, sim=None,
                                      repeat_gap=0, max_crosstalk=15.0, tolerance_cm=5.0)
            with mock.patch.object(wq, "run", fake_run):
                s = wq.run_distances(a, log=lambda *_: None)
            self.assertEqual(s["verdict"], "INCOMPLETE", s["problems"])

    def test_distances_load_takes_the_newer_result_in_a_reused_folder(self):
        import distances
        with tempfile.TemporaryDirectory() as root:
            d = os.path.join(root, "d_80cm")
            self._write(os.path.join(d, "run_01"), self._rep(dist=800, seed=5), age_s=3600)
            self._write(d, self._rep(dist=800, seed=6, passed=False))                  # the newer single run
            (cm, runs), = distances.load(root)
            self.assertEqual([n for n, _ in runs], ["d_80cm"])
            self.assertIs(runs[0][1]["passed"], False)

    def test_an_unknown_repeat_keeps_a_distance_from_passing(self):
        import distances
        by = [(35, [("run_01", self._rep(dist=350)), ("run_02", self._unread())]),
              (80, [("run", self._rep(dist=800, seed=1))])]
        s = distances.summarise(by)
        self.assertEqual(s["verdict"], "INCOMPLETE", s["problems"])
        self.assertIsNone(s["distances"][0]["passed"])
        self.assertTrue(any("35 cm" in p and "run_02" in p for p in s["problems"]), s["problems"])

    def test_a_repeat_without_positions_keeps_a_distance_from_passing(self):
        # review on #2987: a run that read windows but has no camera positions, next to one that
        # has them, used to PASS the distance without its own distance ever being checked
        import distances
        no_pos = self._rep(dist=350, seed=2)
        for w in no_pos["windows"]:
            w["camera_mm"] = None
        by = [(35, [("run_01", self._rep(dist=350)), ("run_02", no_pos)]),
              (80, [("run", self._rep(dist=800, seed=1))])]
        s = distances.summarise(by)
        self.assertEqual(s["verdict"], "INCOMPLETE", s["problems"])
        self.assertIsNone(s["distances"][0]["passed"])
        self.assertTrue(any("35 cm" in p and "run_02" in p and "no camera positions" in p
                            for p in s["problems"]), s["problems"])
        failing = self._rep(dist=350, passed=False, seed=3)     # a measured failure still fails
        s = distances.summarise([(35, [("run_01", failing), ("run_02", no_pos)])])
        self.assertEqual(s["verdict"], "FAIL", s["problems"])

    def test_a_failure_without_positions_still_fails_the_distance(self):
        # review on #3084: missing positions keep a distance from PASSING, but a failure measured
        # in such a run is still a failure (main reported FAIL for both cases)
        import distances

        def no_pos(**kw):
            r = self._rep(dist=350, **kw)
            for w in r["windows"]:
                w["camera_mm"] = None
            return r
        alone = distances.summarise([(35, [("run", no_pos(passed=False, seed=4))])])
        self.assertEqual(alone["verdict"], "FAIL", alone["problems"])
        self.assertIs(alone["distances"][0]["passed"], False)
        mixed = distances.summarise([(35, [("run_01", self._rep(dist=350)),
                                           ("run_02", no_pos(passed=False, seed=5))])])
        self.assertEqual(mixed["verdict"], "FAIL", mixed["problems"])
        self.assertIs(mixed["distances"][0]["passed"], False)
        passing = distances.summarise([(35, [("run", no_pos(seed=6))])])     # unchanged: incomplete
        self.assertEqual(passing["verdict"], "INCOMPLETE", passing["problems"])
        self.assertIsNone(passing["distances"][0]["passed"])

    def test_a_failure_taken_at_another_distance_is_not_a_fail_there(self):
        import distances
        by = [(35, [("run", self._rep(dist=350))]), (80, [("run", self._rep(dist=600, passed=False, seed=1))])]
        s = distances.summarise(by, tol_mm=50.0)
        self.assertEqual(s["verdict"], "INCOMPLETE", s["problems"])
        self.assertIsNone(s["distances"][1]["passed"])

    def test_baseline_refuses_nothing_readable_and_a_missing_measure_is_incomplete(self):
        from unittest import mock
        import baseline
        with tempfile.TemporaryDirectory() as d, \
                mock.patch.object(baseline, "versions", lambda *_: {"runtime": "test"}):
            good, bad = os.path.join(d, "good"), os.path.join(d, "bad")
            self._write(os.path.join(good, "run_01"), self._rep(seed=1))
            self._write(os.path.join(bad, "run_01"), self._unread())
            with self.assertRaises(ValueError):
                baseline.save("t", bad, directory=os.path.join(d, "bl"))
            baseline.save("t", good, directory=os.path.join(d, "bl"))
            with self.assertRaises(ValueError):
                baseline.compare_dir("t", bad, directory=os.path.join(d, "bl"))
            base = baseline.collect(good)
            new = baseline.collect(good)
            self.assertEqual(baseline.compare(base, new)["verdict"], "NO REGRESSION")
            new["value"]["median_L"] = None                                  # a lens with no reading
            res = baseline.compare(base, new)
            self.assertEqual(res["verdict"], "INCOMPLETE")
            new["value"]["high"] = base["value"]["high"] + 50                 # a real regression still wins
            self.assertEqual(baseline.compare(base, new)["verdict"], "WORSE")

    def test_baseline_steps_that_cannot_compare_are_2(self):
        from unittest import mock
        a, wq = CouldNotMeasure._mode(self, baseline="t")
        with mock.patch.object(wq, "run", lambda a_: {"passed": True, "out": "x"}), \
                mock.patch.object(wq, "baseline_steps", lambda a_, p, **k: None):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 2)
        with mock.patch.object(wq, "run", lambda a_: {"passed": False, "out": "x"}), \
                mock.patch.object(wq, "baseline_steps", lambda a_, p, **k: None):
            self.assertEqual(wq.main_exit_code(a, wq.pick_runner(a)), 1)       # the weave failed anyway

    def test_light_pair_with_no_matching_positions_has_no_verdict(self):
        import lightpair
        on, off = LightPair._run(2.0, 5.2, 5.0, 5.0, 0.02)
        for s in ("raw", "corrected"):
            for w in off[s]["windows"]:
                w["camera_mm"] = [w["camera_mm"][0] + 400.0, 0.0, 500.0]      # another stretch of the screen
        res = lightpair.compare(on, off)
        for lens in "LR":
            self.assertEqual(res["lenses"][lens]["matched_bins"], 0)
            self.assertIn("not enough readings at matching positions", res["lenses"][lens]["verdict"])

    def test_sim_never_opens_a_real_positioner(self):
        import types
        from unittest import mock
        import weave_qa as wq
        fake_sim = types.SimpleNamespace(render_for_run=lambda *a_, **k: "sim.mkv")
        a = types.SimpleNamespace(sim="good", positioner="grbl:COM5", settle_s=1.0, ffmpeg=None)
        silent = wq.SILENT
        try:
            with mock.patch.dict(sys.modules, {"sim": fake_sim}):
                said = []
                wq.apply_sim(a, "out", 10, said.append)
        finally:
            wq.SILENT = silent
        self.assertEqual(a.positioner, "sim")
        # review on #2987: the log line said "no positioner" after the simulated one replaced it
        line = next(x for x in said if x.startswith("SIMULATED camera"))
        self.assertIn("simulated positioner", line)
        self.assertNotIn("no positioner", line)

    def test_default_folders_are_read_at_call_time(self):
        # review on #2987: directory=DIR was bound when the function was defined, so a patched
        # baseline.DIR / settings.DIR did not redirect --save-baseline or saved settings
        from unittest import mock
        import baseline
        import settings
        with tempfile.TemporaryDirectory() as d:
            with mock.patch.object(settings, "DIR", d):
                p = settings.save("desk", {"live": 60})
                self.assertEqual(os.path.dirname(p), d)
                self.assertEqual(settings.names(), ["desk"])
                self.assertEqual(settings.load("desk"), {"live": 60})
            with mock.patch.object(baseline, "DIR", d), \
                    mock.patch.object(baseline, "collect", lambda *a_, **k: {"runs": []}), \
                    mock.patch.object(baseline, "versions", lambda *a_: {}):
                p = baseline.save("b1", d)
                self.assertEqual(os.path.dirname(p), d)
                self.assertEqual(baseline.load("b1")["name"], "b1")

    def test_a_dev_runtime_records_its_build_tag(self):
        # review on #2988: context.versions.runtime was only "dev: <path>" for a dev runtime
        import types
        import baseline
        with tempfile.TemporaryDirectory() as d:
            rj = os.path.join(d, "DisplayXR_win64.json")
            open(rj, "w").close()
            self.assertIsNone(baseline._dev_tag(rj))                    # no CLI beside it
            open(os.path.join(d, "displayxr-cli.exe"), "w").close()
            out = " :: Runtime\n\tversion:     2.75.4\n\tgit-tag:     'v2.75.4-9-g08459d4c7'\n"
            ran = []
            run = lambda cmd, **k: ran.append(cmd) or types.SimpleNamespace(stdout=out)  # noqa: E731
            self.assertEqual(baseline._dev_tag(rj, runner=run), "v2.75.4-9-g08459d4c7")
            self.assertEqual(ran[0][1:], ["info"])
            self.assertIsNone(baseline._dev_tag(rj, runner=lambda cmd, **k: types.SimpleNamespace(stdout="")))

    def test_position_pass_steers_before_tracking_lost(self):
        """A camera far too far away goes 2D; it needs "closer", not "tracking lost" again."""
        import guide
        g = guide.Guide(pass_="position", target_mm=550.0)
        cues = [g.tick(t, 3.0, 900.0, [0, 0, 900]) for t in (0.0, 0.5, 6.0, 12.0)]
        self.assertNotIn("tracking lost", cues)
        self.assertIn("closer", cues)

    def test_a_recorded_sweep_is_told_its_distance(self):
        import types
        import weave_qa as wq

        class Stop(Exception):
            pass
        said = []

        def log(m):
            said.append(m)
            raise Stop
        a = types.SimpleNamespace(beep_cues=True, pass_s=6.0, sweep=30.0, target_cm=80.0)
        with self.assertRaises(Stop):
            wq.run_sweep(a, "out", {}, log, lambda: None)
        self.assertIn("about 80 cm from the screen", said[0])


@unittest.skipUnless(HAVE_CV, "the calibration checks need numpy and opencv-python")
class StaleCalibration(unittest.TestCase):
    """Review on #2987: a calibration has to fit the frames' size AND squeeze, and a lens spacing that
    does not match it makes the run could-not-measure."""

    def tearDown(self):
        import sweep
        sweep.set_calibration(None)

    def test_size_alone_does_not_match(self):
        import numpy as np
        import sweep
        K = np.array([[2600.0, 0, 960], [0, 2600.0, 1080], [0, 0, 1]])
        sweep.set_calibration({"size": [1920, 2160], "squeeze": 2.0, "L": {"K": K, "dist": None},
                               "R": {"K": K, "dist": None}})
        self.assertTrue(sweep.calib_fits((1920, 2160), 2.0))
        self.assertFalse(sweep.calib_fits((1920, 2160), 1.0))
        self.assertEqual(sweep.lens_camera("L", (1920, 2160), 1000.0, 1.0)[2], "estimate")
        self.assertEqual(sweep.lens_camera("L", (1920, 2160), 1000.0, 2.0)[2], "calibration")

    def test_a_failed_geometry_check_is_could_not_measure(self):
        import sweep
        rep = {"same_view_windows": 0, "swapped_windows": 0, "windows_used": 20, "covered_x_mm": [-150.0, 150.0],
               "windows": [], "worst": {"L": 1, "R": 1, "camera_mm": None}, "median": {"L": 1, "R": 1},
               "geometry_check": {"lens_separation_mm": 80.0, "calibrated_mm": 64.0, "off_mm": 16.0, "ok": False}}
        ok, why = sweep.judge(rep, 15.0)
        self.assertFalse(ok)
        self.assertIn("recalibrate", why)
        self.assertEqual(rep["incomplete"], why)
        rep["geometry_check"]["ok"] = True
        rep.pop("incomplete")
        self.assertTrue(sweep.judge(rep, 15.0)[0])

    def test_age(self):
        import time as t
        import weave_qa
        now = t.mktime(t.strptime("2026-12-11 12:00:00", "%Y-%m-%d %H:%M:%S"))
        self.assertAlmostEqual(weave_qa.calib_age_days({"created": "2026-11-01 12:00:00"}, now), 40.0, delta=0.05)
        self.assertIsNone(weave_qa.calib_age_days({}, now))
        self.assertIsNone(weave_qa.calib_age_days({"created": "yesterday"}, now))


@unittest.skipUnless(HAVE_CV, "brightness stability needs numpy and opencv-python")
class BrightnessFloor(unittest.TestCase):
    """Review on #2987: what the white's frame-to-frame rms reads on a steady panel."""

    _recs = BrightnessStability._recs

    def test_a_moving_camera_on_a_steady_panel_stays_low(self):
        import numpy as np
        import sweep
        steps, prev = [], None
        for i, x in enumerate(np.linspace(-150, 150, 10)):
            cur = self._recs(1.0, C=(float(x), 40.0, 550.0), seed=i)
            if prev and "L" in prev and "L" in cur:
                v = sweep.brightness_step(prev["L"], cur["L"])
                if v is not None:
                    steps.append((i / 30.0, v))
            prev = cur
        self.assertGreaterEqual(len(steps), 6)
        s = sweep.brightness_summary(steps)
        self.assertLess(s["rms_pct"], 0.5, s)

    def test_crosstalk_rising_reads_as_a_brighter_white(self):
        # the documented caveat: the other view's leak adds to the white, so a step in crosstalk is a step here
        import sweep
        a, b = self._recs(1.0, leak=0.03), self._recs(1.0, leak=0.20, seed=2)
        self.assertGreater(sweep.brightness_step(a["L"], b["L"]), 0.10)

    def test_an_increase_past_the_top_grey_is_still_read(self):
        from unittest import mock
        import sweep
        real = sweep._brightness_step
        a, b = self._recs(1.0), self._recs(1.04, seed=2)
        # as if prev's curve could not reach cur's greys: only the reverse reading is left
        with mock.patch.object(sweep, "_brightness_step", lambda p, c: None if p is a["L"] else real(p, c)):
            self.assertAlmostEqual(sweep.brightness_step(a["L"], b["L"]), 0.04, delta=0.008)

    def test_window_median_beside_the_rms(self):
        import sweep
        steps = [(k / 30.0, 0.001) for k in range(60)] + [(2.0 + k / 30.0, 0.06) for k in range(10)]
        s = sweep.brightness_summary(steps, window_s=0.5)
        self.assertGreater(s["rms_pct"], 2.0)
        self.assertLess(s["window_median_pct"], 0.2)
        rep = {"brightness": {"L": s, "R": s}}
        self.assertIn("window median L 0.10 %", sweep.brightness_text(rep))


class GpuLock(unittest.TestCase):
    """gpu_frames.gpu_lock: one GPU analysis at a time across processes (two at once hung for
    good in nvJPEG's decode, 12-07)."""

    def test_a_second_process_waits_for_the_first(self):
        import subprocess
        import sys
        with tempfile.TemporaryDirectory() as d:
            lock = os.path.join(d, "gpu.lock")
            code = ("import sys, time; sys.path.insert(0, sys.argv[1]); import gpu_lock as gpu_frames; "
                    "t = time.time(); l = gpu_frames.gpu_lock(log=lambda m: print('WAIT', flush=True), path=sys.argv[2]); "
                    "l.__enter__(); print('GOT %.2f' % time.time(), flush=True); time.sleep(1.5); l.__exit__(None, None, None)")
            here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "weave_qa")
            a = subprocess.Popen([sys.executable, "-c", code, here, lock], stdout=subprocess.PIPE, text=True)
            first = a.stdout.readline()                      # A holds the lock
            b = subprocess.Popen([sys.executable, "-c", code, here, lock], stdout=subprocess.PIPE, text=True)
            out_b = b.communicate(timeout=60)[0]
            a.communicate(timeout=60)
            self.assertTrue(first.startswith("GOT"), first)
            self.assertIn("WAIT", out_b)
            got_a = float(first.split()[1])
            got_b = float([l for l in out_b.splitlines() if l.startswith("GOT")][0].split()[1])
            self.assertGreaterEqual(got_b - got_a, 1.4)       # B only after A let go

    def test_the_lock_is_released_when_its_holder_dies(self):
        import subprocess
        import sys
        with tempfile.TemporaryDirectory() as d:
            lock = os.path.join(d, "gpu.lock")
            here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "weave_qa")
            code = ("import sys, time; sys.path.insert(0, sys.argv[1]); import gpu_lock as gpu_frames; "
                    "gpu_frames.gpu_lock(path=sys.argv[2]).__enter__(); print('GOT', flush=True); time.sleep(60)")
            a = subprocess.Popen([sys.executable, "-c", code, here, lock], stdout=subprocess.PIPE, text=True)
            a.stdout.readline()
            a.kill()
            a.wait(10)
            sys.path.insert(0, here)
            import gpu_lock as gpu_frames
            import threading
            got = threading.Event()

            def take():
                with gpu_frames.gpu_lock(log=lambda *_: None, path=lock):
                    got.set()
            threading.Thread(target=take, daemon=True).start()
            self.assertTrue(got.wait(10))


class Preflight(unittest.TestCase):
    """preflight.py: the checks before a run, against fake tools (stdlib only)."""

    def test_camera_missing_slow_and_ok(self):
        import preflight
        lister = lambda ff: ["Integrated Camera"]  # noqa: E731
        r = preflight.check_camera("SpatialLabs Eyes", "ffmpeg", lister=lister)
        self.assertIs(r["ok"], False)
        self.assertIn("not connected", r["detail"])
        self.assertIn("Integrated Camera", r["detail"])
        eyes = lambda ff: ["SpatialLabs Eyes"]  # noqa: E731
        slow = lambda cmd, t: (0, "frame=   12 fps=4\nframe=   40 fps=13")  # noqa: E731
        r = preflight.check_camera("SpatialLabs Eyes", "ffmpeg", seconds=3, runner=slow, lister=eyes)
        self.assertIs(r["ok"], False)
        self.assertIn("13 frames a second", r["detail"])
        hung = lambda cmd, t: (None, "")  # noqa: E731
        self.assertIs(preflight.check_camera("SpatialLabs Eyes", "ffmpeg", runner=hung, lister=eyes)["ok"], False)
        good = lambda cmd, t: (0, "frame=   89 fps=30")  # noqa: E731
        r = preflight.check_camera("SpatialLabs Eyes", "ffmpeg", seconds=3, runner=good, lister=eyes)
        self.assertIs(r["ok"], True, r)
        self.assertIsNone(preflight.check_camera(None, "ffmpeg")["ok"])          # --replay: nothing to check
        with tempfile.NamedTemporaryFile(suffix=".mp4", delete=False) as f:
            vid = f.name
        try:
            self.assertIsNone(preflight.check_camera(vid, "ffmpeg")["ok"])         # a video in its place
        finally:
            os.remove(vid)

    def test_sr_hung_failed_and_answering(self):
        import preflight
        r = preflight.check_sr("cli", runner=lambda c, t: (None, ""))
        self.assertIs(r["ok"], False)
        self.assertIn("hung", r["detail"])
        r = preflight.check_sr("cli", runner=lambda c, t: (1, "PASS: a\nFAIL: active_runtime - HIJACKED\n"))
        self.assertIs(r["ok"], False)
        self.assertIn("HIJACKED", r["detail"])
        self.assertIs(preflight.check_sr("cli", runner=lambda c, t: (0, "SELF-TEST PASSED"))["ok"], True)
        self.assertIsNone(preflight.check_sr(None)["ok"])

    def _status(self, screens):
        import json
        return lambda c, t: (0, "noise before\n" + json.dumps({"screens": screens}))

    def test_screen_must_be_the_main_display(self):
        import preflight
        panel = {"key": "ACR-0000@DISPLAY1", "roles": {"os_main": False}, "claim": {"plugin_id": "leia-sr"}}
        laptop = {"key": "LEN-1@DISPLAY2", "roles": {"os_main": True}, "claim": None}
        r, info = preflight.check_screen("cli", runner=self._status([panel, laptop]))
        self.assertIs(r["ok"], False)
        self.assertIn("LEN-1@DISPLAY2", r["detail"])
        self.assertIn("main display", r["fix"])
        panel["roles"]["os_main"] = True
        r, info = preflight.check_screen("cli", runner=self._status([panel]))
        self.assertIs(r["ok"], True, r)
        self.assertEqual(info["panel"], "ACR-0000@DISPLAY1")
        sim = {"key": "SIM@DISPLAY1", "roles": {"os_main": True}, "claim": {"plugin_id": "sim-display"}}
        self.assertIs(preflight.check_screen("cli", runner=self._status([sim]))[0]["ok"], False)
        self.assertIsNone(preflight.check_screen("cli", runner=lambda c, t: (1, "service down"))[0]["ok"])

    def test_tracker_zeroed_ini_and_dead_camera(self):
        import preflight
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "ft_user.ini")
            with open(ini, "wb") as f:
                f.write(b"\0" * 6158)                                  # what the 12-08 reboot left
            r = preflight.check_tracker(log_dir=d, ini=ini)
            self.assertIs(r["ok"], False)
            self.assertIn("zero", r["detail"])
            with open(ini, "w") as f:
                f.write("[Camera]\ncameraName=MEDIAFOUNDATION\n")
            self.assertIsNone(preflight.check_tracker(log_dir=d, ini=ini)["ok"])   # no log yet
            old = os.path.join(d, "EyeTracker20261208-120000.1.txt")
            with open(old, "w") as f:
                f.write("main.cpp:1421] Camera name: MEDIAFOUNDATION\n")
            os.utime(old, (1, 1))
            new = os.path.join(d, "EyeTracker20261208-123433.2.txt")
            with open(new, "w") as f:
                f.write("main.cpp:1421] Camera name: REALSENSE\n" +
                        "RealSense.cpp:521] mi_00_1L: No data arrived in 1s, trying to reset the camera\n")
            r = preflight.check_tracker(log_dir=d, ini=ini)
            self.assertIs(r["ok"], False)
            self.assertIn("REALSENSE", r["detail"])
            with open(new, "w") as f:
                f.write("main.cpp:1421] Camera name: MEDIAFOUNDATION\nall good\n")
            r = preflight.check_tracker(log_dir=d, ini=ini)
            self.assertIs(r["ok"], True, r)
            self.assertIn("MEDIAFOUNDATION", r["detail"])

    def test_an_empty_or_unreadable_tracker_log_is_not_checked(self):
        # review on #2988: an unreadable log crashed pre-flight (the start gate already called it
        # no evidence), and an empty one read as ok ("camera ?")
        from unittest import mock
        import preflight
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "ft_user.ini")
            with open(ini, "w") as f:
                f.write("[Camera]\ncameraName=MEDIAFOUNDATION\n")
            open(os.path.join(d, "EyeTracker20261208-123433.2.txt"), "w").close()
            r = preflight.check_tracker(log_dir=d, ini=ini)
            self.assertIsNone(r["ok"], r)
            self.assertIn("empty", r["detail"])
            with open(os.path.join(d, "EyeTracker20261208-123433.2.txt"), "w") as f:
                f.write("main.cpp:1421] Camera name: MEDIAFOUNDATION\n")
            with mock.patch.object(preflight, "read_tail", side_effect=PermissionError("locked")):
                r = preflight.check_tracker(log_dir=d, ini=ini)
            self.assertIsNone(r["ok"], r)
            self.assertIn("could not read", r["detail"])

    def test_require_raises_with_the_first_failure(self):
        from unittest import mock
        import preflight
        ok = {"name": "SR and the runtime answer", "ok": True, "detail": "", "fix": None}
        bad = {"name": "stereo camera streams", "ok": False, "detail": "not connected", "fix": "plug it in"}
        with mock.patch.object(preflight, "checks", lambda *a_, **k: (False, [ok, bad], {})):
            with self.assertRaises(preflight.CannotRun) as cm:
                preflight.require("SpatialLabs Eyes", "ffmpeg", log=lambda *_: None)
        self.assertEqual(cm.exception.kind, "camera")
        self.assertIn("plug it in", str(cm.exception))


class StartGate(unittest.TestCase):
    """preflight.StartGate: a live run records only once the camera is in place, and says why not."""

    def _feed(self, gate, states, dt=0.1, t0=0.0):
        """states: [(seconds, state, cam, reflection, why)] fed at dt; -> (time of 'go' or None)."""
        t = t0
        for secs, st, cam, refl, why in states:
            for _ in range(int(round(secs / dt))):
                if gate.tick(t, st, cam, refl, why) == "go":
                    return t
                t += dt
        return None

    def test_records_after_two_steady_seconds_in_place(self):
        import preflight
        g = preflight.StartGate(450.0, 50.0)
        here, far = (0.0, 0.0, 450.0), (0.0, 0.0, 700.0)
        t = self._feed(g, [(3, "ok", far, 0, None), (1, "ok", here, 0, None), (0.5, "unread", here, 0, None),
                           (5, "ok", here, 0, None)])
        self.assertIsNotNone(t)
        self.assertAlmostEqual(t, 4.5 + preflight.StartGate.HOLD_S, delta=0.15)  # the break restarts the hold
        self.assertIsNone(g.tick(t + 1, "flat", here, 0, None))                  # done: no more stops
        self.assertAlmostEqual(g.summary()["waited_s"], t, delta=0.01)

    def test_off_centre_or_too_low_is_not_in_place(self):
        import preflight
        g = preflight.StartGate(450.0, 50.0)
        self.assertFalse(g.in_place((0.0, -140.0, 450.0)))      # 12-01: held 14 cm too low
        self.assertTrue(g.in_place((0.0, 48.0, 550.0 - 100.0)))  # the simulated camera's height reads fine
        self.assertFalse(g.in_place((80.0, 0.0, 450.0)))
        self.assertFalse(g.in_place((0.0, 0.0, 340.0)))         # 12-07: at 34 cm for a 45 cm target
        self.assertTrue(g.in_place((30.0, 20.0, 480.0)))

    def _stops(self, gate, states):
        import preflight
        with self.assertRaises(preflight.CannotRun) as cm:
            self._feed(gate, states)
        return cm.exception

    def test_never_seeing_the_screen_stops_after_8_s(self):
        import preflight
        e = self._stops(preflight.StartGate(450.0), [(20, "noscreen", None, 0, None)])
        self.assertEqual(e.kind, "noscreen")
        self.assertIn("--check", e.fix)

    def test_a_weave_that_stays_2d_is_recorded_unless_the_tracker_camera_is_down(self):
        # review on #2988: a 2D weave is a weave failure (exit 1), not could-not-run, unless SR's
        # tracker camera is down
        import preflight
        here = (0.0, 0.0, 450.0)
        g = preflight.StartGate(450.0, tracker_check=lambda: None)
        t = self._feed(g, [(20, "flat", here, 0, None)])
        self.assertAlmostEqual(t, preflight.StartGate.NO_3D_S, delta=0.15)
        self.assertIn("2D", g.reason)
        e = self._stops(preflight.StartGate(450.0, tracker_check=lambda: "the SR tracker's camera is down (x)"),
                        [(20, "flat", here, 0, None)])
        self.assertEqual(e.kind, "no3d")
        self.assertIn("tracker", e.reason)

    def test_a_tracker_check_that_could_not_look_is_not_a_camera_down(self):
        # review on #2988: check_tracker's ok None ("not checked": no tracker log found) is no
        # evidence, so a 2D weave is still recorded and failed, not stopped as could-not-run
        import preflight
        from unittest import mock
        here = (0.0, 0.0, 450.0)
        for ok, down in ((None, False), (True, False), (False, True)):
            res = {"name": "SR tracker camera", "ok": ok, "detail": "no SR Eye Tracker log found - not checked"}
            with mock.patch.object(preflight, "check_tracker", return_value=res):
                self.assertEqual(preflight._tracker_problem() is not None, down, ok)
                g = preflight.StartGate(450.0)
                if down:
                    self.assertEqual(self._stops(g, [(20, "flat", here, 0, None)]).kind, "no3d")
                else:
                    t = self._feed(g, [(20, "flat", here, 0, None)])
                    self.assertAlmostEqual(t, preflight.StartGate.NO_3D_S, delta=0.15)
                    self.assertIn("2D", g.reason)

    def test_swapped_eyes_in_place_are_recorded_not_timed_out(self):
        # review on #2988: a swapped weave must reach the sweep, which fails it (exit 1)
        import preflight
        here = (0.0, 0.0, 450.0)
        g = preflight.StartGate(450.0, timeout_s=60, tracker_check=lambda: None)
        t = self._feed(g, [(1.5, "swapped", here, 0, None), (0.5, "ok", here, 0, None), (20, "swapped", here, 0, None)])
        self.assertAlmostEqual(t, 2.0 + preflight.StartGate.SWAPPED_S, delta=0.15)   # settling swaps don't count
        self.assertIn("swapped", g.reason)
        # a short swap while the tracker settles, then 3D: the normal start, after HOLD_S of 3D
        g = preflight.StartGate(450.0, tracker_check=lambda: None)
        t = self._feed(g, [(1.0, "swapped", here, 0, None), (5, "ok", here, 0, None)])
        self.assertAlmostEqual(t, 1.0 + preflight.StartGate.HOLD_S, delta=0.15)
        self.assertEqual(g.reason, "in place")
        # swapped but not in place is still not a start
        e = self._stops(preflight.StartGate(450.0, timeout_s=10, tracker_check=lambda: None),
                        [(20, "swapped", (0.0, 0.0, 700.0), 0, None)])
        self.assertEqual(e.kind, "place")

    START_CASES = (("in_place", [(5, "ok", (0.0, 0.0, 450.0), 0, None)], None),
                   ("flat", [(20, "flat", (0.0, 0.0, 450.0), 0, None)], {"problem": None}),
                   ("swapped", [(20, "swapped", (0.0, 0.0, 450.0), 0, None)], None))

    def _started(self, states):
        import preflight
        g = preflight.StartGate(450.0, tracker_check=lambda: None)
        self.assertIsNotNone(self._feed(g, states))
        return g

    def test_the_run_record_says_why_the_recording_started(self):
        # review on #2988: a 2D or swapped start read "in place" in report.json and on the console
        import preflight
        for start, states, tracker in self.START_CASES:
            with self.subTest(start=start):
                g = self._started(states)
                summ = g.summary()
                self.assertEqual((summ["start"], summ["tracker"]), (start, tracker))
                self.assertEqual(summ["reason"], g.reason)
                self.assertEqual(preflight.start_label(summ) == "in place", start == "in_place")
        self.assertEqual(preflight.start_label({"waited_s": 2.1}), "in place")   # runs from before

    @unittest.skipUnless(HAVE_CV, "report.py needs opencv-python")
    def test_the_run_page_says_why_the_recording_started(self):
        # review on #2988: the run page read "in place after ..." for a 2D or swapped start
        import preflight
        import report
        for start, states, _ in self.START_CASES:
            with self.subTest(start=start):
                summ = self._started(states).summary()
                line = report.context_text({"start_gate": summ})
                self.assertIn(preflight.start_label(summ), line)
                if start != "in_place":
                    self.assertNotIn("in place after", line)
                if start == "flat":
                    self.assertIn("SR tracker's camera at the 2D start: no sign of a problem", line)
        # a run from before the reason was recorded started only when in place
        self.assertIn("in place after 2.1 s", report.context_text({"start_gate": {"waited_s": 2.1}}))

    def test_glare_stops_unless_reflections_are_corrected(self):
        import preflight
        here = (0.0, 0.0, 450.0)
        e = self._stops(preflight.StartGate(450.0), [(5, "high", here, 0.7, None)])
        self.assertEqual(e.kind, "glare")
        self.assertIn("blind", e.fix)
        g = preflight.StartGate(450.0, glare_ok=True)
        self.assertIsNotNone(self._feed(g, [(5, "ok", here, 0.7, None)]))
        self.assertEqual(g.summary()["reflection_max"], 0.7)

    def test_too_dark_says_what_to_change(self):
        import preflight
        dark = {"L": ("no clean read", None), "R": ("no clean read", None)}
        e = self._stops(preflight.StartGate(450.0, levels="dim"), [(10, "unread", (0.0, 0.0, 450.0), 0, dark)])
        self.assertEqual(e.kind, "dark")
        self.assertIn("--levels normal", e.fix)
        e = self._stops(preflight.StartGate(450.0, levels="normal"), [(10, "unread", (0.0, 0.0, 450.0), 0, dark)])
        self.assertIn("blind", e.fix)

    def test_never_in_place_times_out_with_where_it_was(self):
        import preflight
        e = self._stops(preflight.StartGate(450.0, timeout_s=10), [(20, "ok", (0.0, 0.0, 340.0), 0, None)])
        self.assertEqual(e.kind, "place")
        self.assertIn("34 cm", e.reason)


class DevCli(unittest.TestCase):
    """Review on #2988: pre-flight asks the dev runtime's own displayxr-cli when --runtime-json names one."""

    def test_the_cli_beside_the_runtime_json_wins(self):
        import preflight
        with tempfile.TemporaryDirectory() as d:
            rj = os.path.join(d, "DisplayXR_win64.json")
            open(rj, "w").close()
            self.assertNotEqual(preflight.find_cli(rj), os.path.join(d, "displayxr-cli.exe"))   # none there yet
            open(os.path.join(d, "displayxr-cli.exe"), "w").close()
            self.assertEqual(preflight.find_cli(rj), os.path.join(d, "displayxr-cli.exe"))


class CameraKill(unittest.TestCase):
    """Review on #2988: a gate stop kills ffmpeg at once, even when the camera has stopped sending."""

    def test_kill_ends_a_silent_ffmpeg_without_an_error(self):
        import importlib.util
        if importlib.util.find_spec("numpy") is None:
            self.skipTest("live.py needs numpy")
        try:
            import live
        except Exception as e:  # noqa: BLE001  no GPU stack
            self.skipTest(f"live.py does not import here: {e}")
        import subprocess
        from unittest import mock
        silent = [sys.executable, "-c", "import time; time.sleep(120)"]       # a camera that sends nothing
        real = subprocess.Popen
        with mock.patch.object(live.capture, "find_ffmpeg", lambda _f: "ffmpeg"), \
                mock.patch.object(live.capture, "camera_input", lambda c, s: []), \
                mock.patch.object(live.subprocess, "Popen", lambda cmd, **kw: real(silent, **kw)):
            src = live.CameraFrames("cam", None, 120)
            got = {}

            def read():
                try:
                    got["frames"] = list(src)
                except BaseException as e:  # noqa: BLE001
                    got["error"] = e
            th = threading.Thread(target=read, daemon=True)
            th.start()
            t0 = time.time()
            while src.proc is None and time.time() - t0 < 10:
                time.sleep(0.05)
            self.assertIsNotNone(src.proc)
            t1 = time.time()
            src.kill()
            th.join(10)
            self.assertFalse(th.is_alive(), "the reader still waits on ffmpeg")
            self.assertLess(time.time() - t1, 5)
            self.assertIsNotNone(src.proc.poll())
            self.assertEqual(got, {"frames": []})       # a kill is not a camera failure


class LiveKeepFrom(unittest.TestCase):
    def test_frames_before_the_recording_are_dropped_and_renumbered(self):
        import importlib.util
        spec = importlib.util.find_spec("numpy")
        if spec is None:
            self.skipTest("live.py needs numpy")
        try:
            import live
        except Exception as e:  # noqa: BLE001  no GPU stack
            self.skipTest(f"live.py does not import here: {e}")
        with tempfile.TemporaryDirectory() as d:
            for k in range(1, 10006, 1000):                          # past 9999: numeric, not text, order
                Path(d, f"cam_{k:04d}.jpg").write_text(str(k))
            live.keep_from(d, 1001)
            got = sorted(os.listdir(d), key=lambda n: int(n[4:-4]))
            self.assertEqual(got[0], "cam_1000.jpg")
            self.assertEqual(Path(d, "cam_1000.jpg").read_text(), "2001")
            self.assertEqual(Path(d, "cam_9000.jpg").read_text(), "10001")
            self.assertEqual(len(got), 9)


@unittest.skipUnless(HAVE_CV, "weave_qa.py imports the OpenCV analysis")
class CannotRunStopsTheSeries(unittest.TestCase):
    def test_repeat_stops_at_a_dead_camera_and_exits_could_not_run(self):
        import json
        import types
        from unittest import mock
        import preflight
        import weave_qa
        seen = []

        def fake_run(b, log):
            seen.append((os.path.basename(b.out), getattr(b, "preflight", None)))
            if len(seen) == 2:
                raise preflight.CannotRun("camera", "pre-flight: stereo camera streams: not connected", "plug in")
            os.makedirs(os.path.join(b.out, "sweep"))
            with open(os.path.join(b.out, "sweep", "sweep_report.json"), "w") as f:
                json.dump(Repeatability._rep(seed=len(seen)), f)
            return {"passed": True}

        with tempfile.TemporaryDirectory() as root:
            a = types.SimpleNamespace(out=root, repeat=5, repeat_gap=0.0, no_speak=True, max_crosstalk=15.0)
            with mock.patch.object(weave_qa, "run", fake_run):
                with self.assertRaises(preflight.CannotRun):
                    weave_qa.run_repeat(a, log=lambda *_: None)
                self.assertEqual(seen, [("run_01", None), ("run_02", "quick")])   # stopped: no run 3-5
                with open(os.path.join(root, "series.html"), encoding="utf-8") as f:
                    self.assertIn("series stopped after 1 of 5 runs", f.read())
                a.out = os.path.join(root, "again")
                seen.clear()
                self.assertEqual(weave_qa.main_exit_code(a, weave_qa.run_repeat), 2)

    def test_distances_stop_too(self):
        import json
        import types
        from unittest import mock
        import preflight
        import weave_qa
        seen = []

        def fake_run(b, log):
            seen.append(b.target_cm)
            if b.target_cm == 55:
                raise preflight.CannotRun("glare", "room light reflects on the screen", "close the blind")
            os.makedirs(os.path.join(b.out, "sweep"))
            with open(os.path.join(b.out, "sweep", "sweep_report.json"), "w") as f:
                json.dump(Repeatability._rep(dist=b.target_cm * 10), f)
            return {"passed": True}

        with tempfile.TemporaryDirectory() as root:
            a = types.SimpleNamespace(out=root, distances_cm="35,55,80", repeat=0, repeat_gap=0.0, no_speak=True,
                                      max_crosstalk=15.0, tolerance_cm=5.0)
            with mock.patch.object(weave_qa, "run", fake_run):
                with self.assertRaises(preflight.CannotRun):
                    weave_qa.run_distances(a, log=lambda *_: None)
            self.assertEqual(seen, [35.0, 55.0])
            with open(os.path.join(root, "distances.html"), encoding="utf-8") as f:
                self.assertIn("room light reflects", f.read())

    def test_modes(self):
        import types
        import weave_qa
        a = types.SimpleNamespace()
        self.assertEqual(weave_qa.preflight_mode(a, None), "full")
        self.assertEqual(weave_qa.preflight_mode(a, "sim.mp4"), "off")
        self.assertEqual(weave_qa.preflight_mode(types.SimpleNamespace(preflight="quick"), None), "quick")
        self.assertEqual(weave_qa.preflight_mode(types.SimpleNamespace(no_preflight=True), None), "off")
        self.assertTrue(weave_qa.gate_on(types.SimpleNamespace(start_gate="auto"), None))
        self.assertFalse(weave_qa.gate_on(types.SimpleNamespace(start_gate="auto"), "sim.mp4"))
        self.assertTrue(weave_qa.gate_on(types.SimpleNamespace(start_gate="on"), "sim.mp4"))
        # review on #2988: a replay has no camera being placed and no panel to check
        rp = types.SimpleNamespace(start_gate="auto", replay="C:/runs/r1/live")
        self.assertFalse(weave_qa.gate_on(rp, None))
        self.assertEqual(weave_qa.preflight_mode(rp, None), "off")
        self.assertTrue(weave_qa.gate_on(types.SimpleNamespace(start_gate="on", replay="x"), None))
        a = weave_qa.parse_args(["--live", "30", "--panel-id", "DS1", "--note", "blind closed"])
        self.assertEqual((a.panel_id, a.note, a.start_gate, a.place_timeout), ("DS1", "blind closed", "auto", 60.0))

    def test_run_page_line_names_build_panel_and_room(self):
        import report
        meta = {"context": {"versions": {"runtime": "2.59.1", "leia_plugin": "2.19.7", "sr_tracker": "1.39.0"},
                            "panel_id": "DS1", "sr_device": "QI012150D10060", "note": "blind closed"},
                "start_gate": {"waited_s": 4.2, "reflection_max": 0.12},
                "preflight": [{"name": "stereo camera streams", "ok": True}]}
        t = report.context_text(meta)
        for part in ("runtime 2.59.1", "LeiaSR plug-in 2.19.7", "SR tracker 1.39.0", "panel DS1 / QI012150D10060",
                     "in place after 4.2 s, reflection up to 12 %", "pre-flight ok", "note: blind closed"):
            self.assertIn(part, t)
        self.assertEqual(report.context_text({}), "")


# ------------------------------------------------------------------ 12-09 items 7, 10, 12, 17, 22
def _win(t0, x, L, R, seg_l=None, seg_r=None, z=550.0, y=40.0):
    return {"t0": t0, "t1": t0 + 0.5, "camera_mm": [x, y, z], "camera_moved_mm": 5.0, "L": L, "R": R,
            "bright_L": 0.2, "bright_R": 0.3, "seg_L": seg_l or {}, "seg_R": seg_r or {}}


class Export(unittest.TestCase):
    """export.py (items 10 + 12): pure Python, no numpy."""

    def rep(self):
        import export  # noqa: F401
        ws = [_win(0.0, -120, 4.0, 5.0, {"grey8": 6.0, "grey48": 3.0, "red": 4.5}, {"grey8": 7.0, "grey48": 4.0}),
              _win(0.25, -80, 5.0, 6.0, {"grey8": 6.4, "grey48": 3.2}, {"grey8": 7.2}),
              _win(0.5, 30, 20.0, 6.0),                     # high
              _win(0.75, 60, 5.0, 300.0),                   # 2D
              _win(1.0, 90, 250.0, 300.0),                  # swapped
              {"t0": 1.25, "t1": 1.75, "camera_mm": None, "L": None, "R": None}]
        return {"windows": ws, "by_segment": {
            "L": [{"segment": "grey8", "median": 6.2, "p90": 6.4, "n": 2},
                  {"segment": "grey48", "median": 3.1, "p90": 3.2, "n": 2},
                  {"segment": "red", "median": 4.5, "p90": 4.5, "n": 1}],
            "R": [{"segment": "grey8", "median": 7.1, "p90": 7.2, "n": 2},
                  {"segment": "grey48", "median": 4.0, "p90": 4.0, "n": 1}]}}

    def test_window_rows_carry_state_and_segments(self):
        import export
        head, rows = export.window_rows(self.rep())
        self.assertEqual([r[6] for r in rows], ["ok", "ok", "high", "2d", "swapped", "unread"])
        self.assertIn("L_grey8_pct", head)
        self.assertIn("R_red_pct", head)
        self.assertEqual(rows[0][head.index("L_grey8_pct")], 6.0)
        self.assertIsNone(rows[1][head.index("L_red_pct")])

    def test_positions_only_count_crosstalk_windows(self):
        import export
        head, rows = export.position_rows(self.rep(), x_band_mm=100, z_band_mm=100)
        self.assertEqual(sum(r[head.index("windows")] for r in rows), 3)     # ok, ok, high
        bands = {(r[2], r[3]): r for r in rows}
        self.assertEqual(bands[(-200, -100)][head.index("windows")], 1)
        self.assertEqual(bands[(0, 100)][head.index("worse_lens_max_pct")], 20.0)

    def test_segments_and_spread(self):
        import export
        head, rows = export.segment_rows(self.rep())
        self.assertEqual([r[0] for r in rows], ["grey8", "grey48", "red"])
        self.assertEqual(rows[2][1], "colour")
        self.assertEqual(rows[2][head.index("windows_R")], 0)
        self.assertEqual(export.segment_spread(self.rep()), {"L": 3.1, "R": 3.1})

    def test_write_all_and_cli(self):
        import json
        import export
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "sweep_report.json"), "w") as f:
                json.dump(self.rep(), f)
            self.assertEqual(export.main([d]), 0)
            for n in ("sweep_windows.csv", "sweep_positions.csv", "sweep_segments.csv"):
                self.assertTrue(os.path.getsize(os.path.join(d, n)) > 20, n)
            self.assertEqual(export.main([os.path.join(d, "nothing")]), 2)


class ExportSeries(unittest.TestCase):
    def test_a_series_is_not_read_as_its_first_run(self):
        import json
        import export
        with tempfile.TemporaryDirectory() as d:
            for k in ("run_001", "run_002"):
                os.makedirs(os.path.join(d, k))
                with open(os.path.join(d, k, "sweep_report.json"), "w") as f:
                    json.dump({"windows": [_win(0.0, 0, 4.0, 5.0)]}, f)
            with self.assertRaises(export.Ambiguous):
                export.find_report(d)
            self.assertEqual(export.main([d]), 0)                      # export writes every run's CSVs
            for k in ("run_001", "run_002"):
                self.assertTrue(os.path.isfile(os.path.join(d, k, "sweep_windows.csv")))


class Settings(unittest.TestCase):
    """settings.py (item 22): saved flags are defaults, typed flags win, per-run flags never saved."""

    def parser(self):
        import argparse
        import settings
        ap = argparse.ArgumentParser()
        ap.add_argument("--levels", default="dim")
        ap.add_argument("--sweep", type=float, default=0)
        ap.add_argument("--guide", action="store_true")
        ap.add_argument("--out")
        ap.add_argument("--note")
        ap.add_argument("--panel-mm", default="344.2x193.6")
        settings.add_args(ap)
        return ap

    def test_save_then_load(self):
        import settings
        with tempfile.TemporaryDirectory() as d:
            log = []
            settings.apply(self.parser(), ["--sweep", "4", "--guide", "--out", "x", "--note", "n",
                                           "--save-settings", "desk"], d, log.append)
            self.assertEqual(settings.load("desk", d), {"sweep": 4.0, "guide": True})
            a = settings.apply(self.parser(), ["--settings", "desk"], d, log.append)
            self.assertEqual((a.sweep, a.guide, a.levels, a.out), (4.0, True, "dim", None))
            a = settings.apply(self.parser(), ["--settings", "desk", "--sweep", "8"], d, log.append)
            self.assertEqual(a.sweep, 8.0)                             # typed wins
            self.assertIn("--guide --sweep 4.0", log[1])

    def test_a_typed_mode_replaces_the_saved_one(self):
        import settings
        with tempfile.TemporaryDirectory() as d:
            ap = self.parser()
            ap.add_argument("--live", type=float, default=0)
            settings.save("desk", {"live": 60.0, "guide": True}, d)
            log = []
            a = settings.apply(ap, ["--settings", "desk", "--sweep", "4"], d, log.append)
            self.assertEqual((a.live, a.sweep, a.guide), (0, 4.0, True))
            self.assertTrue(any("left out: live" in m for m in log))

    def test_unset_drops_a_saved_on_off_flag(self):
        import settings
        with tempfile.TemporaryDirectory() as d:
            settings.save("desk", {"guide": True, "sweep": 4.0}, d)
            a = settings.apply(self.parser(), ["--settings", "desk", "--unset", "guide"], d, lambda m: None)
            self.assertEqual((a.guide, a.sweep), (False, 4.0))
            a = settings.apply(self.parser(), ["--settings", "desk", "--unset=--guide", "--save-settings", "d2"],
                               d, lambda m: None)
            self.assertEqual(settings.load("d2", d), {"sweep": 4.0})

    def test_an_abbreviated_mode_flag_replaces_the_saved_one(self):
        # review on #3001: --swe 4 is --sweep 4 to argparse, so it must drop the saved --live too
        import settings
        with tempfile.TemporaryDirectory() as d:
            ap = self.parser()
            ap.add_argument("--live", type=float, default=0)
            settings.save("desk", {"live": 60.0}, d)
            a = settings.apply(ap, ["--settings", "desk", "--swe", "4"], d, lambda m: None)
            self.assertEqual((a.live, a.sweep), (0, 4.0))

    def test_unset_of_a_flag_that_is_not_saved_says_so(self):
        import settings
        with tempfile.TemporaryDirectory() as d:
            settings.save("desk", {"sweep": 4.0}, d)
            log = []
            settings.apply(self.parser(), ["--settings", "desk", "--unset", "guide"], d, log.append)
            self.assertTrue(any("--unset guide ignored" in m for m in log), log)

    def test_unknown_saved_flag_is_ignored_with_a_note(self):
        import settings
        with tempfile.TemporaryDirectory() as d:
            settings.save("old", {"sweep": 2.0, "gone_flag": 1}, d)
            log = []
            a = settings.apply(self.parser(), ["--settings", "old"], d, log.append)
            self.assertEqual(a.sweep, 2.0)
            self.assertTrue(any("gone_flag" in m for m in log))

    def test_missing_and_bad_names(self):
        import settings
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(FileNotFoundError):
                settings.apply(self.parser(), ["--settings", "nope"], d, lambda m: None)
            with self.assertRaises(ValueError):
                settings.path_of("../evil", d)


class Paired(unittest.TestCase):
    """paired.py (item 7): synthetic windows with a known effect, old/new every 5 s."""

    def rep(self, scale=0.5, noise=0.4, seconds=40, base=8.0, seed=3):
        import math
        import random
        rnd = random.Random(seed)
        ws = []
        t = 0.0
        while t + 0.5 <= seconds:
            x = 150 * math.sin(2 * math.pi * t / 8.0)
            new = int(t // 5) % 2 == 1
            k = scale if new else 1.0
            L = base * k * (1 + 0.01 * abs(x)) + rnd.gauss(0, noise)
            R = (base + 1) * k + rnd.gauss(0, noise)
            ws.append(_win(t, x, round(L, 2), round(R, 2), {"grey8": round(L * 1.2, 2), "grey48": round(L, 2)},
                           {"grey8": round(R, 2)}))
            t += 0.25
        return {"windows": ws}

    def sw(self, seconds=40):
        return [(float(t), "new" if (t // 5) % 2 else "old") for t in range(0, seconds, 5)]

    def test_states_and_windows(self):
        import paired
        self.assertEqual(paired.parse_states("5:new, 0:old"), [(0.0, "old"), (5.0, "new")])
        sw = [(0.0, "old"), (5.0, "new")]
        self.assertEqual(paired.state_at(sw, 1.0, 1.5, 0.5), "old")
        self.assertIsNone(paired.state_at(sw, 4.75, 5.25, 0.5))      # spans the switch
        self.assertIsNone(paired.state_at(sw, 5.25, 5.75, 0.5))      # settling
        self.assertEqual(paired.state_at(sw, 5.5, 6.0, 0.5), "new")
        self.assertEqual(paired.switches_from_frames(["old"] * 3 + ["new"] * 2, 1.0, first_frame=1),
                         [(-1.0, "old"), (2.0, "new")])

    def test_halved_leak_is_better(self):
        import paired
        res = paired.analyse(self.rep(0.5), self.sw())
        self.assertEqual(res["verdict"], "better")
        for l in "LR":
            self.assertLess(res["lens"][l]["ci95_pp"][1], -1.0)
        self.assertGreater(res["pairs"], 20)
        self.assertEqual({s["verdict"] for s in res["by_segment"]["L"]}, {"better"})

    def test_no_effect_is_no_change(self):
        import paired
        res = paired.analyse(self.rep(1.0), self.sw())
        self.assertEqual(res["verdict"], "no change")
        self.assertIsNotNone(res["noise_pp"])

    def test_worse_is_flagged(self):
        import paired
        self.assertEqual(paired.analyse(self.rep(1.6), self.sw())["verdict"], "worse")

    def test_unreadable_windows_and_far_pairs_are_left_out(self):
        import paired
        rep = self.rep(0.5)
        for w in rep["windows"][:8]:
            w["L"], w["R"] = 5.0, 300.0                               # 2D
        res = paired.analyse(rep, self.sw())
        self.assertEqual(res["windows"]["old"] + res["windows"]["new"] + res["windows"]["near_a_switch"],
                         len(rep["windows"]) - 8)                     # the 2D windows are not read
        res = paired.analyse(rep, self.sw(), match_mm=-1.0)            # nothing close enough
        self.assertEqual(res["pairs"], 0)
        self.assertEqual(res["lens"]["L"]["verdict"], "too few pairs")

    def test_cli_with_a_state_log(self):
        import json
        import paired
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "sweep_report.json"), "w") as f:
                json.dump(self.rep(0.5), f)
            with open(os.path.join(d, "state_log.json"), "w") as f:
                json.dump({"clock": "analysed", "switches": self.sw()}, f)
            self.assertEqual(paired.main([d]), 0)
            self.assertTrue(os.path.isfile(os.path.join(d, "paired.html")))
            with open(os.path.join(d, "paired.json")) as f:
                self.assertEqual(json.load(f)["switches_from"], "state_log.json (analysed clock)")
            self.assertEqual(paired.main([os.path.join(d, "sweep_report.json")]), 0)   # the report itself
            with open(os.path.join(d, "state_log.json"), "w") as f:
                json.dump({"switches": self.sw()}, f)                 # no clock: refused
            self.assertEqual(paired.main([d]), 2)
            os.remove(os.path.join(d, "state_log.json"))
            self.assertEqual(paired.main([d]), 2)                     # no timeline

    def test_state_log_clocks(self):
        import paired
        log = {"switches": [[1.0, "old"], [6.0, "NEW"]]}
        rep = {"fps": 30.0, "start_gate": {"first_frame": 60}}        # the gate waited 2 s
        self.assertEqual(paired.state_log_switches(dict(log, clock="analysed"), rep)[0], [(1.0, "old"), (6.0, "new")])
        self.assertEqual(paired.state_log_switches(dict(log, clock="recording"), rep)[0], [(-1.0, "old"), (4.0, "new")])
        ep = {"clock": "epoch", "switches": [[1000.5, "old"], [1005.5, "new"]]}
        self.assertIsNone(paired.state_log_switches(ep, rep)[0])      # the run has no epoch record
        rep["clock"] = {"first_frame_epoch_s": 998.0}
        self.assertEqual(paired.state_log_switches(ep, rep)[0], [(0.5, "old"), (5.5, "new")])
        self.assertIsNone(paired.state_log_switches({"clock": "analysed", "switches": [[0, "on"]]}, rep)[0])

    def test_interval_needs_ten_pairs_from_two_periods(self):
        import paired
        self.assertIsNone(paired.period_ci([1.0] * 9))
        self.assertIsNone(paired.period_ci([1.0] * 20, [0] * 20))      # one period
        self.assertIsNotNone(paired.period_ci([1.0, 1.2] * 10, [0, 1] * 10))

    def test_too_few_pairs_is_said_overall(self):
        import paired
        res = paired.analyse(self.rep(0.5), self.sw(), match_mm=-1.0)
        self.assertEqual(res["verdict"], "too few pairs")

    def test_interval_holds_zero_under_drift(self):
        """A no-effect run with slow drift shared by neighbouring, half-overlapping windows: the
        interval must hold 0 about 95 % of the time (single-pair resampling: ~65 %)."""
        import math
        import random
        import paired
        sw = [(float(t), "new" if (t // 5) % 2 else "old") for t in range(0, 60, 5)]
        held, runs = 0, 60
        for seed in range(runs):
            rnd = random.Random(seed)
            ws, t, d, a = [], 0.0, 0.0, math.exp(-0.25 / 3.0)
            while t + 0.5 <= 60:
                d = a * d + math.sqrt(1 - a * a) * rnd.gauss(0, 0.8)
                ws.append(_win(t, 150 * math.sin(2 * math.pi * t / 8.0), 8 + d + rnd.gauss(0, 0.4), 9.0))
                t += 0.25
            lo, hi = paired.analyse({"windows": ws}, sw, floor_pp=0.0)["lens"]["L"]["ci95_pp"]
            held += lo <= 0 <= hi
        self.assertGreaterEqual(held / runs, 0.88)


try:
    import numpy  # noqa: F401,F811
    HAVE_NP = True
except ImportError:
    HAVE_NP = False


@unittest.skipUnless(HAVE_CV, "sweep.py imports numpy and OpenCV")
class SegmentFilters(unittest.TestCase):
    def test_rejected_frames_and_masked_segments_stay_out(self):
        import sweep
        def rec(p, g8, g48, **kw):
            return {"lens": "L", "pattern": p, "seg": {"grey8": {"xt": g8, "check": 1.0},
                                                       "grey48": {"xt": g48, "check": 1.0}}, **kw}
        sel = [rec("A", 4.0, 4.0), rec("B", 4.0, 4.0),
               rec("A", 90.0, 90.0, xt=None, filtered="blur"),        # rejected for blur: not used
               rec("B", 4.0, 90.0, masked_segments=["grey48"])]       # grey48 masked: only grey8 used
        got = sweep.window_segments(sel, "L")
        self.assertEqual(got, {"grey8": 4.0, "grey48": 4.0})


@unittest.skipUnless(HAVE_NP, "baseline.py needs numpy")
class CompareRuns(unittest.TestCase):
    """compare.py (item 17): two runs, no saved baseline; versions from each run's record."""

    def test_t_table_never_narrows_the_interval(self):
        # review on #3001: between table entries take the larger t (the entry at or below df)
        import paired
        for df, t in ((5, 2.571), (11, 2.228), (31, 2.042), (61, 2.000), (500, 2.000), (1, 12.706)):
            self.assertEqual(paired._t975(df), t, df)

    def test_any_failure_to_compare_exits_125_not_1(self):
        # review on #3001: a report that parses but is not an object, an --out that cannot be written
        import compare
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as root:
            a = self.run_dir(root, "a", 4.0, 5.0, {})
            b = self.run_dir(root, "b", 4.0, 5.0, {})
            with open(os.path.join(b, "sweep", "sweep_report.json"), "w") as f:
                f.write("[1, 2]")
            with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(compare.main([a, b]), compare.EXIT_CANNOT)
                c = self.run_dir(root, "c", 4.0, 5.0, {})
                blocker = os.path.join(root, "afile")
                open(blocker, "w").close()
                self.assertEqual(compare.main([a, c, "--out", os.path.join(blocker, "sub")]), compare.EXIT_CANNOT)

    def run_dir(self, root, name, L, R, versions):
        import json
        d = os.path.join(root, name)
        os.makedirs(os.path.join(d, "sweep"))                         # where a real run keeps it
        ws = [_win(i * 0.25, -150 + i * 10, L + (i % 3) * 0.2, R) for i in range(30)]
        with open(os.path.join(d, "sweep", "sweep_report.json"), "w") as f:
            json.dump({"windows": ws, "passed": True}, f)
        with open(os.path.join(d, "report.json"), "w") as f:
            json.dump({"started": "2026-12-11 10:00:00", "context": {"versions": versions, "panel_id": "p15-a"}}, f)
        return d

    def test_worse_build_is_flagged_and_named(self):
        import compare
        with tempfile.TemporaryDirectory() as root:
            a = self.run_dir(root, "sr3697", 4.0, 5.0, {"sr_tracker": "1.39.0+3697"})
            b = self.run_dir(root, "sr3708", 11.0, 5.0, {"sr_tracker": "1.39.0+3708"})
            res, page = compare.compare_runs(a, b)
            self.assertEqual(res["verdict"], "WORSE")
            self.assertIn("median crosstalk, left lens", res["worse"])
            self.assertTrue(os.path.basename(page).startswith("compare_sr3697_vs_sr3708"))
            html_text = read(page)
            self.assertIn("1.39.0+3708", html_text)
            self.assertIn("p15-a", html_text)
            self.assertIn("before: sr3697", html_text)
            self.assertIn("Weave QA: sr3697 (before) against sr3708 (after)", html_text)
            self.assertNotIn("against baseline", html_text)
            self.assertNotIn(">baseline (", html_text)
            self.assertIn("<th>after: sr3708</th>", html_text)
            self.assertEqual(compare.main([a, a, "--out", root]), 0)

    def test_cannot_compare_is_not_worse(self):
        import json
        import compare
        with tempfile.TemporaryDirectory() as root:
            a = self.run_dir(root, "a", 4.0, 5.0, {})
            self.assertEqual(compare.main([a, os.path.join(root, "missing")]), compare.EXIT_CANNOT)
            empty = os.path.join(root, "empty")
            os.makedirs(os.path.join(empty, "sweep"))
            with open(os.path.join(empty, "sweep", "sweep_report.json"), "w") as f:
                json.dump({"windows": [], "passed": False}, f)
            self.assertEqual(compare.main([empty, empty, "--out", root]), compare.EXIT_CANNOT)

    def test_a_measure_missing_on_one_side_is_not_ok(self):
        """Copilot on #2987: a measure with no reading is INCOMPLETE, so a bisect skips the commit."""
        from unittest import mock
        import baseline
        import compare
        with tempfile.TemporaryDirectory() as root:
            a = self.run_dir(root, "a", 4.0, 5.0, {})
            real = baseline.compare

            def missing_one(base, new):
                new = dict(new, value=dict(new["value"], median_L=None))
                return real(base, new)
            with mock.patch.object(baseline, "compare", missing_one):
                self.assertEqual(compare.main([a, a, "--out", root]), compare.EXIT_CANNOT)

    def test_names_are_escaped_and_out_dir_kept(self):
        import compare
        with tempfile.TemporaryDirectory() as root:
            a = self.run_dir(root, "r&d 'x'", 4.0, 5.0, {})
            b = self.run_dir(root, "d", 4.0, 5.0, {})
            out = os.path.join(root, "baseline_x")
            res, page = compare.compare_runs(a, b, out=out)
            self.assertEqual(os.path.dirname(page), out)
            text = read(page)
            self.assertIn("r&amp;d &#x27;x&#x27;", text)
            self.assertNotIn("r&d 'x'", text)


class WindowCheckIni(unittest.TestCase):
    """window_check.py's [Weaver] pattern edit: every other byte of sr_config.ini stays."""

    @unittest.skipUnless(HAVE_CV, "window_check imports numpy and opencv-python")
    def test_pattern_on_and_back(self):
        import window_check as wc
        for text in ("[Service]\r\nlog=1\r\n[Weaver]\r\npattern=0\r\nx = 2\r\n[Z]\r\na=1\r\n",
                     "[Weaver]\nx = 2\n\n[Z]\na=1\n", "[Z]\na=1\n", ""):
            with self.subTest(text=text), tempfile.TemporaryDirectory() as root:
                ini, note = os.path.join(root, "sr_config.ini"), os.path.join(root, "note.json")
                Path(ini).write_bytes(text.encode())
                with wc.WeavePattern(ini, note, log=lambda *_: None):
                    self.assertIn(b"pattern=1", Path(ini).read_bytes())
                    self.assertTrue(os.path.isfile(note))
                self.assertEqual(Path(ini).read_bytes(), text.encode())
                self.assertFalse(wc.restore_pattern(note))

    @unittest.skipUnless(HAVE_CV, "window_check imports numpy and opencv-python")
    def test_restore_after_a_kill_keeps_other_changes(self):
        import window_check as wc
        with tempfile.TemporaryDirectory() as root:
            ini, note = os.path.join(root, "sr_config.ini"), os.path.join(root, "note.json")
            Path(ini).write_bytes(b"[Weaver]\npattern=2\n")
            wc.WeavePattern(ini, note, log=lambda *_: None).__enter__()
            Path(ini).write_bytes(Path(ini).read_bytes() + b"[New]\nb=1\n")
            self.assertTrue(wc.restore_pattern(note, log=lambda *_: None))
            self.assertEqual(Path(ini).read_bytes(), b"[Weaver]\npattern=2\n[New]\nb=1\n")


class TrackerIniBytes(unittest.TestCase):
    def test_line_ends_and_spacing_come_back(self):
        for raw in (b"; c\r\n[Weaver]\r\nx=1\r\n\r\n[Service]\r\ntracker_per_device=on\r\n",
                    b"[Service]\r\n tracking_target = face\r\nlast=1", b"[A]\nb=1\n"):
            with self.subTest(raw=raw), tempfile.TemporaryDirectory() as root:
                ini = Path(root, "sr_config.ini")
                ini.write_bytes(raw)
                t = leiasr_target.StereoCameraTarget(config_dir=root, log=lambda *_: None, alive=lambda pid: True)
                Path(root, "tracking_target.status").write_text("target=face\npid=1\n")
                t._wait_for = lambda *_: {"target": "stereo_camera"}
                with t:
                    self.assertIn(b"stereo_camera", ini.read_bytes())
                self.assertEqual(ini.read_bytes(), raw)


@unittest.skipUnless(HAVE_CV, "window_check imports numpy and opencv-python")
class WindowCheckCamera(unittest.TestCase):
    def test_too_bright_and_half_seen_windows_are_not_a_verdict(self):
        import window_check as wc
        page = wc.fake_page(0)
        im = wc.fake_camera([(page, wc.FAKES["good"][0])], frames=1, gain=(6.0, 6.0, 6.0))
        self.assertEqual(wc.analyse_frames(im, {0: page})[0]["state"], wc.BRIGHT)
        red, blue = (3.0, 0.1, 0.9, True), (0.1, 3.0, 0.9, True)      # cut off: green is no evidence
        self.assertEqual(wc.tile_state(red, blue, 0.25)[0], wc.OK)
        self.assertEqual(wc.tile_state(red, red, 0.25)[0], wc.SAME)
        self.assertEqual(wc.tile_state((3.0, 1.2, 0.9, True), blue, 0.25)[0], wc.BRIGHT)
        self.assertEqual(wc.tile_state((3.0, 1.2, 0.1, False), blue, 0.25)[0], wc.LEAK)

    def test_colours_flattened_below_the_cut_off_are_too_bright_not_a_fault(self):
        import window_check as wc
        red, blue = (0.9, 0.05, 0.4, False), (0.05, 0.9, 0.1, False)     # green mixed in by the camera
        self.assertEqual(wc.tile_state(red, blue, 0.25)[0], wc.OTHER)
        self.assertEqual(wc.tile_state(red, blue, 0.25, (True, False))[0], wc.BRIGHT)
        self.assertEqual(wc.tile_state(red, blue, 0.25, (False, True))[0], wc.OTHER)      # the other lens
        grey = (0.3, 0.3, 0.3, False)
        self.assertEqual(wc.tile_state(grey, grey, 0.25, (True, True))[0], wc.OTHER)      # no pattern there
        self.assertEqual(wc.tile_state(blue, red, 0.25, (True, True))[0], wc.BRIGHT)      # never a pass

    def test_the_page_level_is_chosen_by_the_rule(self):
        import window_check as wc
        got = wc.choose([150, 130, 110, 90], {150: 255, 130: 250, 110: 249.9, 90: 100}.get, lambda *_: None, "level")
        self.assertEqual(got, (110, [[150, 255], [130, 250], [110, 249.9]]))
        self.assertEqual(wc.choose([1, 2], {1: None, 2: 250}.get, lambda *_: None, "x")[0], None)
        page = wc.fake_page(0)
        dim, full = (wc.fake_camera([(page, wc.FAKES["good"][0])], frames=1, gain=(g,) * 3) for g in (0.5, 6.0))
        self.assertLess(wc.peak(dim, page), wc.CLIP)
        self.assertGreaterEqual(wc.peak(full, page), wc.CLIP)
        self.assertIsNone(wc.peak(dim, wc.fake_page(5)))

    def test_start_is_clean_only_when_it_stays_clean(self):
        import window_check as wc
        self.assertEqual(wc.clean_after([(1, False), (2, True), (3, False), (4, True), (5, True)]), 4)
        self.assertEqual(wc.clean_after([(1, True), (2, True)]), 1)
        self.assertIsNone(wc.clean_after([(1, True), (2, False)]))
        rep = {"warmup": 25.0, "starts": [{"clean_after_s": 4.0}, {"clean_after_s": 12.5}]}
        self.assertIn("25 s was used", wc.warmup_note(rep))
        self.assertIn("12.5 s", wc.warmup_note(rep))
        rep["starts"].append({"clean_after_s": None})
        self.assertIn("never clean", wc.warmup_note(rep))

    def test_input_is_seen_by_its_own_stamp(self):
        import window_check as wc
        stamp = [7]
        w = wc.InputWatch(lambda: stamp[0])
        w.check("before a step")
        stamp[0] = 8
        with self.assertRaisesRegex(wc.NotValid, "somebody touched"):
            w.check("after a step")

    def test_report_is_there_after_every_step(self):
        import window_check as wc
        with tempfile.TemporaryDirectory() as root:
            rep = {"out": root, "complete": False, "steps": [1], "warmup": 0, "starts": [], "pattern_pass": False}
            path = wc.save(rep)
            self.assertFalse(json.loads(read(path))["complete"])
            said = []
            self.assertEqual(wc.finish(rep, root, 0, said.append), 0)
            self.assertIn("PAGE PASS ONLY", " ".join(said))
            rep["starts"] = [{"clean_after_s": None}]
            self.assertEqual([wc.finish(rep, root, c, said.append) for c in (0, 1)], [2, 1])   # a fault stays a fault
            self.assertTrue(json.loads(read(path))["complete"])
            self.assertEqual(os.listdir(root), ["window_report.json"])

    def test_verdict(self):
        import window_check as wc
        step = lambda *w: {"as_expected": False, "windows": {i: {"state": s} for i, s in enumerate(w)}}
        self.assertEqual(wc.verdict([]), 0)
        self.assertEqual(wc.verdict([step(wc.UNSEEN, wc.BRIGHT)]), 2)
        self.assertEqual(wc.verdict([step(wc.UNSEEN), step(wc.SAME)]), 1)

    def test_simulated_windows(self):
        import window_check as wc
        said = []
        self.assertTrue(wc.selftest(log=said.append), "\n".join(said))

    def test_a_flickering_part_is_not_ok(self):
        import window_check as wc
        n = wc.GRID[0] * wc.GRID[1]
        good, bad = [(wc.OK, 0.03)] * n, [(wc.SAME, 1.0)] * n
        self.assertEqual(wc.judge_window([good] * 10)["state"], wc.OK)
        self.assertEqual(wc.judge_window([good] * 7 + [bad] * 3)["state"], wc.SAME)
        self.assertNotEqual(wc.judge_window([])["state"], wc.OK)


if __name__ == "__main__":
    unittest.main()
