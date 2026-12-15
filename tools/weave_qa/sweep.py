#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, sweep mode: move the camera slowly by hand while it records.

Instead of fixed positions, the camera records continuously while someone moves it slowly
in front of the panel (left to right and back, closer and further). The A/B patterns swap
fast (4 times a second), so every half-second window holds both A and B frames and gets
its own crosstalk per lens. Where the camera was in each window comes from the pictures
themselves: the corner markers give the pose of each lens relative to the screen
(solvePnP), so nobody has to place the camera anywhere exact.

    python sweep.py DIR [--fps 30] [--window-s 0.5] [--panel-mm 344.2x193.6]
    python sweep.py --selftest          a simulated camera on a known path must read back

Output: DIR/sweep_report.json and DIR/sweep.png (crosstalk against camera position and
against time). A moving camera also shows tracker lag: if the weave cannot keep up, the
crosstalk rises while the camera moves and drops when it stops.

Notes:
  - Frames whose markers belong to both patterns (the camera caught the swap) are dropped.
  - A segment whose self-check is far from 1 (glare, a speck, a reflection) is not used.
  - The camera's focal length is estimated from the screen's perspective over the whole
    recording (the far ends of a sweep fix it well); --hfov-deg is the fallback.
  - Side-by-side cameras store each lens's 16:9 picture in a half-width (1920x2160) frame, so
    the geometry first stretches x by --squeeze (2 for the SpatialLabs Eyes) to get square
    pixels. The crosstalk reading does not care (it maps the screen by homography either way).
"""
import argparse
import glob
import json
import os
import sys

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyse as an  # noqa: E402
import native  # noqa: E402
import pattern as gp  # noqa: E402

CHECK_LO, CHECK_HI = 0.75, 1.33      # self-check range for a segment to count
PANEL_MM = (344.2, 193.6)            # the 15.6" Leia SR panel; --panel-mm for another
# A window gives a lens a number only with this many usable frames of EACH pattern: one frame
# alone (a fast move leaves few) decides too much, and makes the report jump between runs.
MIN_PER_PATTERN = int(os.environ.get("WEAVE_QA_MIN_PER_PATTERN", "1"))
MIN_POSE_MARKERS = 3                 # markers a lens must see for its position (2 = mirror-ambiguous)
SQUEEZE = 2.0                        # each lens's 16:9 picture is stored in a half-width frame


# ------------------------------------------------------------------ geometry
def object_points_mm(pattern_ids, panel_mm):
    """Marker corners in the display frame (mm, origin at the screen centre, x right, y up, z out)."""
    sx, sy = panel_mm[0] / gp.W, panel_mm[1] / gp.H
    out = {}
    for mid, c in an.marker_corners_display(pattern_ids).items():
        out[mid] = np.column_stack([(c[:, 0] - gp.W / 2) * sx, (gp.H / 2 - c[:, 1]) * sy,
                                    np.zeros(4)]).astype(np.float64)
    return out


def detect(gray):
    """-> (pattern, ids, corners) or None; None also when the frame holds markers of both patterns."""
    corners, ids, _ = an.DETECTOR.detectMarkers(gray)
    return pick_markers(None if ids is None else ids.flatten().tolist(), corners)


def homography(pattern, seen, corners):
    want = [0, 1, 2, 3] if pattern == "A" else [4, 5, 6, 7]
    disp = an.marker_corners_display(want)
    src = np.vstack([disp[i] for i in seen])
    dst = np.vstack([corners[i] for i in seen])
    Hm, _ = cv2.findHomography(src, dst, cv2.RANSAC, 5.0)
    return Hm


def focal_from_homography(Hm, size):
    """Focal length (px) from one plane homography, square pixels, principal point at the centre.
    -> list of 0..2 estimates (ill-conditioned when the camera faces the screen square on)."""
    w, h = size
    T = np.array([[1, 0, -w / 2], [0, 1, -h / 2], [0, 0, 1.0]])
    # display px -> isotropic units (same scale both axes, so it does not change the constraints)
    G = T @ Hm
    a1, b1, c1 = G[:, 0]
    a2, b2, c2 = G[:, 1]
    out = []
    if abs(c1 * c2) > 1e-12:
        f2 = -(a1 * a2 + b1 * b2) / (c1 * c2)
        if f2 > 0:
            out.append(np.sqrt(f2))
    if abs(c1 * c1 - c2 * c2) > 1e-12:
        f2 = -(a1 * a1 + b1 * b1 - a2 * a2 - b2 * b2) / (c1 * c1 - c2 * c2)
        if f2 > 0:
            out.append(np.sqrt(f2))
    return [f for f in out if 0.3 * w < f < 4 * w]


# The camera's measured lenses (calib.py), or None: then one focal length per recording,
# principal point in the middle, no distortion. set_calibration() / weave_qa.py --calib.
CALIB = None


def set_calibration(cal):
    global CALIB
    CALIB = cal


def calib_fits(size, squeeze=SQUEEZE):
    """The loaded calibration was made with frames of this size AND this squeeze (calib.matches):
    the size alone can match a camera stored at another squeeze."""
    return (CALIB is not None and tuple(CALIB["size"]) == tuple(size)
            and abs(float(CALIB.get("squeeze") or SQUEEZE) - squeeze) < 1e-6)


def lens_camera(lens, size, f, squeeze=SQUEEZE):
    """-> (K, dist, source) for this lens: the calibration when it fits these frames, else f."""
    if lens in ("L", "R") and calib_fits(size, squeeze):
        return CALIB[lens]["K"], CALIB[lens]["dist"], "calibration"
    return np.array([[f, 0, size[0] / 2], [0, f, size[1] / 2], [0, 0, 1.0]]), None, "estimate"


def lens_position(pattern, seen, corners, f, size, panel_mm, lens=None, squeeze=SQUEEZE):
    """Lens centre in the display frame (mm), or None. With a calibration loaded and lens
    given, that lens's measured focal, principal point and distortion are used and f is ignored."""
    want = [0, 1, 2, 3] if pattern == "A" else [4, 5, 6, 7]
    obj = object_points_mm(want, panel_mm)
    op = np.vstack([obj[i] for i in seen])
    ip = np.vstack([corners[i] for i in seen])
    K, dist, _ = lens_camera(lens, size, f, squeeze)
    ok, rvec, tvec = cv2.solvePnP(op, ip, K, dist, flags=cv2.SOLVEPNP_IPPE)
    if not ok:
        return None
    R, _ = cv2.Rodrigues(rvec)
    C = (-R.T @ tvec).ravel()
    return C if C[2] > 0 else None


# ------------------------------------------------------------------ per frame
def lens_record(lens, pattern, seen, corners, Hm, lev, clip, part_wh, squeeze=SQUEEZE):
    """One lens's geometry + crosstalk from its markers and the pattern rows read through Hm."""
    geo = {i: c * [squeeze, 1.0] for i, c in corners.items()}      # square pixels
    fast = native.lens_stats(pattern, lens, lev, clip) if native.lib() is not None else None
    if fast is not None:                                            # same statistics in C++ (native/)
        xt, chk, blk, lit, xt_lens = fast
        nv = lambda v: None if np.isnan(v) else float(v)            # noqa: E731
        return {"lens": lens, "pattern": pattern, "seen": seen, "corners": geo,
                "H": np.diag([squeeze, 1.0, 1.0]) @ Hm,
                "size": (int(part_wh[0] * squeeze), part_wh[1]), "squeeze": squeeze,
                "xt": nv(xt_lens),
                "lev": np.asarray(lev, np.float32), "clip": np.asarray(clip, np.float32),
                "seg": {k: {"xt": nv(xt[s_]), "check": nv(chk[s_]), "black": nv(blk[s_]), "lit": nv(lit[s_])}
                        for s_, (k, _) in enumerate(an.gp.SEGMENTS)}}
    curves = an.response(lev, clip)
    seg = an.segment_crosstalk(pattern, lens, lev, clip, curves)
    good = [v["xt"] for k, v in seg.items() if k.startswith("grey") and not np.isnan(v["xt"])
            and CHECK_LO <= v["check"] <= CHECK_HI]
    return {"lens": lens, "pattern": pattern, "seen": seen, "corners": geo,
            "H": np.diag([squeeze, 1.0, 1.0]) @ Hm,
            "size": (int(part_wh[0] * squeeze), part_wh[1]), "squeeze": squeeze,
            # Very large values are real when the self-check holds: the lens sees the
            # OTHER eye's view and almost none of its own (eyes swapped for this lens).
            "xt": float(np.median(good)) if good else None,
            "lev": np.asarray(lev, np.float32), "clip": np.asarray(clip, np.float32),   # raw row levels
            # per segment, for the optional filters (--mask-reflections): crosstalk, self-check
            # and the black row's camera level (room light reflected off the glass)
            "seg": {k: {"xt": None if np.isnan(v["xt"]) else float(v["xt"]),
                        "check": None if np.isnan(v["check"]) else float(v["check"]),
                        "black": float(np.nanmean(lev[1, s_])) if not np.isnan(lev[1, s_]).all() else None,
                        "lit": (float(np.nanmean(lev[[0, 2, 3], s_])) if not np.isnan(lev[[0, 2, 3], s_]).all() else None)}
                    for s_, (k, v) in enumerate(seg.items())}}


def pick_markers(ids, corners):
    """Detected ArUco ids/corners -> (pattern, seen, {id: 4x2 corners}) or None (see detect)."""
    if ids is None:
        return None
    ids = list(ids)
    a = [i for i in ids if i in (0, 1, 2, 3)]
    b = [i for i in ids if i in (4, 5, 6, 7)]
    if a and b:
        return None                      # caught mid-swap
    seen, pattern = (sorted(a), "A") if len(a) >= 2 else (sorted(b), "B") if len(b) >= 2 else (None, None)
    if not seen:                         # (sorted: the homography fit must not depend on search order)
        return None
    # Two markers on the same edge (motion blur or glare hid the others) fit the screen badly
    # away from that edge, and the rows are then read in the wrong place: need 3, or 2 in
    # opposite corners (TL+BR or TR+BL).
    if len(seen) == 2 and {i % 4 for i in seen} not in ({0, 2}, {1, 3}):
        return None
    return pattern, seen, {i: np.asarray(corners[ids.index(i)]).reshape(4, 2).astype(np.float64) for i in seen}


def frame_records(path, panel_mm, squeeze=SQUEEZE):
    """Both lenses of one camera frame -> list of per-lens dicts (geometry + crosstalk)."""
    img = cv2.imread(path)
    if img is None:
        return []
    half = img.shape[1] // 2
    out = []
    for lens, part in (("L", img[:, :half]), ("R", img[:, half:])):
        gray = cv2.cvtColor(part, cv2.COLOR_BGR2GRAY)
        d = detect(gray)
        if d is None:
            continue
        pattern, seen, corners = d
        Hm = homography(pattern, seen, corners)
        if Hm is None:
            continue
        lev, clip, _ = an.read_rows(part, Hm)
        out.append(lens_record(lens, pattern, seen, corners, Hm, lev, clip, (part.shape[1], part.shape[0]), squeeze))
    return out


def all_frame_records(frames, panel_mm, squeeze=SQUEEZE, log=print):
    """Per-frame records for every frame: on the NVIDIA GPU when it is there (gpu_flow.py),
    else on the CPU with one thread per core (OpenCV lets go of Python's lock while it works).
    WEAVE_QA_GPU=0 forces the CPU path."""
    if os.environ.get("WEAVE_QA_GPU", "1") != "0":
        try:
            import gpu_frames
            if gpu_frames.available():
                with gpu_frames.gpu_lock(log=print):  # two analyses on the GPU at once hang
                    if os.environ.get("WEAVE_QA_TRACK", "flow") == "flow":
                        import gpu_flow            # optical-flow tracking, all on the GPU
                        return gpu_flow.records(frames, squeeze)
                    return gpu_frames.records(frames, squeeze)
        except Exception as e:  # noqa: BLE001 - any GPU trouble falls back to the CPU
            log(f"GPU analysis not used ({e}); using the CPU")
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        return list(ex.map(lambda fp: frame_records(fp, panel_mm, squeeze), frames))


# ------------------------------------------------------------------ optional filters
# Both are OFF by default, so a run's numbers stay comparable with every earlier run. A report
# says which were on. They change only which measurements count, never the geometry.
BLUR_MIN_SHARP = 0.25     # --reject-blur: edge sharpness of the blurriest marker side (share of
                          # the edge contrast per px; a crisp edge reads ~0.3-0.45)
BLUR_MAX_MOTION = 30.0    # --reject-blur: px the screen moved in the camera image per 1/30 s
REFLECT_MARGIN = 15.0     # --mask-reflections: black-row camera level above the lens's darkest
                          # segments that marks a segment as under a reflection
REFLECT_WARN = 0.40       # without --mask-reflections: warn when this share of lens frames shows a
                          # reflection. Dec 7, 14 recorded sweeps: clean runs 0 % (the CPU analysis;
                          # at most 18 % noted Dec 3), three with room light on the glass 64-70 %,
                          # the simulated light-on run 100 %.
MIN_WINDOWS = 10          # readable windows (both lenses) a sweep verdict needs
MIN_SPAN_MM = 100.0       # and the side-to-side travel they must cover


def _seg_xt(r, skip=None):
    """A lens record's crosstalk from its segments, leaving out the names in skip."""
    good = [v["xt"] for k, v in r["seg"].items() if k.startswith("grey") and v["xt"] is not None
            and v["check"] is not None and CHECK_LO <= v["check"] <= CHECK_HI and k not in (skip or ())]
    return float(np.median(good)) if good else None


def _black_fit(seg):
    """(segment names, residuals, (floor, k)) of the robust line  black = floor + k * lit  over the
    grey segments, or None when there are too few. See reflection_segments."""
    pts = [(k, v["lit"], v["black"]) for k, v in seg.items()            # grey steps only: the colour
           if k.startswith("grey") and v.get("lit") is not None and v["black"] is not None]  # ones scatter differently
    if len(pts) < 5:
        return None
    x = np.array([p[1] for p in pts])
    y = np.array([p[2] for p in pts])
    keep = np.ones(len(x), bool)
    for _ in range(3):                                   # fit, drop the worst high points, refit
        A = np.stack([np.ones(keep.sum()), x[keep]], 1)
        (a, b), *_ = np.linalg.lstsq(A, y[keep], rcond=None)
        # Known limit (Dec 3): a downward slope is clamped at 0 but the sloped fit's intercept is
        # kept, so the line then sits ABOVE the points and nothing is flagged. That misses a streak
        # that sits only on the dimmest grey steps (it tilts the fit downward). Refitting the level
        # (or leaving the slope free) catches it, but on the 14 recorded runs both also flag clean
        # runs in every second (the black row is not evenly lit across the screen), against at most
        # 18 % of lens frames as it is, which also flags both runs with a known reflection.
        # Settle with a sweep with the room light off and on.
        b = max(b, 0.0)
        res = y - (a + b * x)
        mad = float(np.median(np.abs(res[keep] - np.median(res[keep])))) + 1e-6
        nk = res < max(REFLECT_MARGIN, 3 * 1.4826 * mad)
        if nk.sum() < 4 or (nk == keep).all():
            break
        keep = nk
    return [p[0] for p in pts], res, (float(a), float(b))


def reflection_segments(seg):
    """Names of the segments under a reflection, or None when it cannot be told.

    The black row also picks up light scattered from the lit rows above and below it (lens flare
    and the panel's own diffusion), and that grows with how bright the segment's rows are. So the
    black level is modelled as  floor + k * lit  over the lens's segments (a robust straight-line
    fit), and a segment whose black row sits more than REFLECT_MARGIN above that line has extra
    light the pattern cannot explain: a reflection."""
    f = _black_fit(seg)
    if f is None:
        return None
    names, res, _ = f
    return {names[i] for i in range(len(names)) if res[i] > REFLECT_MARGIN}


def correct_reflections(r):
    """A lens record with the reflection taken off its black row -> (new seg, new xt, corrected names),
    or None when it cannot be done (too few segments, or no raw row levels: then mask instead).

    Leaving the reflected segments out is not enough: the black row is also the camera's zero
    point (the response curve is anchored on it, for EVERY segment), so a reflection on part of it
    biases the segments that are kept too. Measured on the Dec 1 runs: the grey steps of one frame
    then spread +-19 % in a typical frame (they should agree), against +-4 % once the black row is
    corrected. So each reflected segment's black row is put back on the fitted  floor + k * lit
    line (all three channels shifted by the excess) and the frame is read again, all segments kept."""
    if r.get("lev") is None or r.get("clip") is None:
        return None
    f = _black_fit(r["seg"])
    if f is None:
        return None
    names, res, (a, b) = f
    hit = [names[i] for i in range(len(names)) if res[i] > REFLECT_MARGIN]
    if not hit:
        return r["seg"], r["xt"], []
    lev = np.array(r["lev"], np.float64)
    clip = np.array(r["clip"], np.float64)
    order = [n for n, _ in gp.SEGMENTS]
    for k in hit:
        v = r["seg"][k]
        lev[1, order.index(k)] -= v["black"] - (a + b * v["lit"])
    seg = an.segment_crosstalk(r["pattern"], r["lens"], lev, clip, an.response(lev, clip))
    new = {}
    for s_, (k, v) in enumerate(seg.items()):
        o = dict(r["seg"].get(k, {}))
        o["xt"] = None if np.isnan(v["xt"]) else float(v["xt"])
        o["check"] = None if np.isnan(v["check"]) else float(v["check"])
        o["black"] = float(np.nanmean(lev[1, s_])) if not np.isnan(lev[1, s_]).all() else None
        new[k] = o
    good = [v["xt"] for k, v in new.items() if k.startswith("grey") and v["xt"] is not None
            and v["check"] is not None and CHECK_LO <= v["check"] <= CHECK_HI]
    return new, (float(np.median(good)) if good else None), hit


def apply_filters(per_frame, reject_blur=None, mask_reflections=False, max_motion=BLUR_MAX_MOTION, fps=30.0):
    """Optional filters on per-frame lens records -> (filtered copy, stats).

    reject_blur (minimum side sharpness, e.g. BLUR_MIN_SHARP): a lens whose markers are smeared,
      or whose screen moved more than max_motion px per 1/30 s (fps: the recording's), gives no crosstalk
      that frame (its position is still used). Needs the GPU analysis (it measures the edges).
    mask_reflections: the black row is black on the panel in both views, so any light the camera
      sees there beyond the lit rows' flare is room light reflected off the glass. A segment whose
      black row sits well above the flare line is under a reflection: its black row is put back on
      the line and the frame is read again (correct_reflections; records without raw row levels
      leave the segment out instead). A reflection that covers the whole screen evenly is already cancelled (black is
      subtracted per segment); this catches a streak or a patch."""
    st = {"reject_blur": reject_blur, "mask_reflections": mask_reflections, "lens_frames": 0,
          "blur_rejected": 0, "blur_unmeasured": 0, "segments": 0, "segments_masked": 0,
          "lens_frames_masked": 0, "lens_frames_emptied": 0}
    out, prev = [], {}
    for i, recs in enumerate(per_frame):
        new = []
        for r in recs:
            r = dict(r)
            st["lens_frames"] += 1
            c = np.mean([v for v in r["corners"].values()], axis=(0, 1)) if r.get("corners") else None
            motion = None
            if c is not None and r["lens"] in prev and i - prev[r["lens"]][0] <= 2:
                motion = float(np.linalg.norm(c - prev[r["lens"]][1])) / (i - prev[r["lens"]][0]) * fps / 30.0
            if c is not None:
                prev[r["lens"]] = (i, c)
            r["motion_px"] = motion
            if reject_blur is not None and r.get("xt") is not None:
                q = r.get("q")
                if q is None or "sharp_min" not in q:
                    st["blur_unmeasured"] += 1
                elif q["sharp_min"] < reject_blur or (motion is not None and motion > max_motion):
                    r["xt"], r["filtered"] = None, "blur"
                    st["blur_rejected"] += 1
            if mask_reflections and r.get("xt") is not None and r.get("seg"):
                fix = correct_reflections(r)
                if fix is not None:
                    st["segments"] += len(r["seg"])
                    st["segments_masked"] += len(fix[2])
                    if fix[2]:
                        st["lens_frames_masked"] += 1
                        r["masked_segments"] = sorted(fix[2])
                        r["xt_unmasked"] = r["xt"]
                        r["seg"], r["xt"] = fix[0], fix[1]
                        if r["xt"] is None:
                            r["filtered"] = "reflection"
                            st["lens_frames_emptied"] += 1
                else:                                       # no raw row levels: leave the segments out
                    skip = reflection_segments(r["seg"])
                    if skip is not None:
                        st["segments"] += len(r["seg"])
                        st["segments_masked"] += len(skip)
                        if skip:
                            st["lens_frames_masked"] += 1
                            r["masked_segments"] = sorted(skip)
                            r["xt_unmasked"] = r["xt"]
                            r["xt"] = _seg_xt(r, skip)
                            if r["xt"] is None:
                                r["filtered"] = "reflection"
                                st["lens_frames_emptied"] += 1
            new.append(r)
        out.append(new)
    return out, st


# ------------------------------------------------------------------ the sweep
def analyse_sweep(dirpath, fps=30.0, window_s=0.5, panel_mm=PANEL_MM, hfov_deg=70.0, squeeze=SQUEEZE, log=print,
                  filters=None):
    """filters: None, or apply_filters keyword arguments (reject_blur, mask_reflections)."""
    frames = sorted(glob.glob(os.path.join(dirpath, "cam_*.png")) + glob.glob(os.path.join(dirpath, "cam_*.jpg")))
    if not frames:
        return {"error": f"no cam_* frames in {dirpath}"}
    per_frame = all_frame_records(frames, panel_mm, squeeze, log)
    st = None
    if filters:
        per_frame, st = apply_filters(per_frame, fps=fps, **filters)
    rep = analyse_records(per_frame, fps, window_s, panel_mm, hfov_deg)
    rep["filters"] = st
    return rep


def filters_text(st):
    """One line saying which optional filters were on and what they did."""
    if not st or (st.get("reject_blur") is None and not st.get("mask_reflections")):
        return "optional filters: off"
    out = []
    if st.get("reject_blur") is not None:
        t = (f"blur rejection (sharpness < {st['reject_blur']:g} or screen moved > {BLUR_MAX_MOTION:g} px per 1/30 s): "
             f"{st['blur_rejected']} of {st['lens_frames']} lens frames dropped")
        if st.get("blur_unmeasured"):
            t += f", {st['blur_unmeasured']} not measurable (CPU analysis)"
        out.append(t)
    if st.get("mask_reflections"):
        out.append(f"reflection correction: {st['segments_masked']} of {st['segments']} segments corrected, in "
                   f"{st['lens_frames_masked']} lens frames")
    return "; ".join(out)


BRIGHT_MIN_SEGMENTS = 3       # grey steps a frame pair needs for a brightness step


def brightness_step(prev, cur):
    """Relative change (fraction) of the reference row's light from lens record prev to cur, or None.
    A step up past prev's brightest grey cannot be read through prev's curve (to_light gives NaN),
    so then cur's curve reads prev and the step is inverted: increases count as well as decreases."""
    v = _brightness_step(prev, cur)
    if v is not None:
        return v
    back = _brightness_step(cur, prev)
    return None if back is None or back <= -1.0 else 1.0 / (1.0 + back) - 1.0


def _brightness_step(prev, cur):
    """brightness_step read through prev's curve only.

    What it cannot tell apart from the panel's own light (so the number is shown, not judged):
    - the camera's exposure or gain changing between the two frames (it cannot be locked);
    - crosstalk changing: the reference row is lit in both views, so the other view's leak adds
      to the white, and a camera moving into a zone with more leak reads as a brighter white.
    The per-window median (brightness_summary) shows the steady level beside the overall rms.

    The reference row (lit in both views) is the white. The camera's response is unknown and its
    exposure cannot be locked, so prev's own reference greys + black calibrate the camera
    (an.response) and cur's reference row is read through that calibration: under a camera
    that did not change between two frames, cur's greys come back as (1 + step) x the known
    panel light of each grey."""
    curves = an.response(prev["lev"], prev["clip"])
    blk = np.nanmean(cur["lev"][1], axis=0)
    ratios = []
    for s, (name, col) in enumerate(gp.SEGMENTS):
        if not name.startswith("grey") or max(prev["clip"][3, s], cur["clip"][3, s]) > an.CLIP_FRAC:
            continue
        chans = [c for c in range(3) if curves[c] is not None]
        if not chans:
            return None
        got = np.array([an.to_light(cur["lev"][3, s, c], curves[c]) - an.to_light(blk[c], curves[c])
                        for c in chans])
        want = np.array([float(an.display_linear(col[c])) for c in chans])
        w = an.LUMA[chans] / an.LUMA[chans].sum()
        if np.isnan(got).any() or float(w @ want) <= 1e-6:
            continue
        ratios.append(float(w @ got) / float(w @ want))
    return float(np.median(ratios)) - 1.0 if len(ratios) >= BRIGHT_MIN_SEGMENTS else None


def brightness_steps(recs, fps=30.0):
    """{lens: [(t, step fraction)]} between consecutive frames of each lens (gaps of more than
    1.5 frames are not paired: a step across a gap is not frame to frame)."""
    out = {}
    for lens in "LR":
        rs = sorted((r for r in recs if r["lens"] == lens and r.get("lev") is not None), key=lambda r: r["t"])
        steps = []
        for a, b in zip(rs, rs[1:]):
            if b["t"] - a["t"] > 1.5 / fps:
                continue
            v = brightness_step(a, b)
            if v is not None:
                steps.append((b["t"], v))
        out[lens] = steps
    return out


def brightness_summary(steps, window_s=0.5):
    """[(t, step)] -> {rms_pct, p95_pct, max_pct, pairs, window_median_pct} (rms = frame-to-frame
    rms of the white's light). window_median_pct: the median of the rms in each window_s window,
    the sweep's steady level: a few windows where crosstalk or exposure jumped raise the rms, not this."""
    v = np.array([s for _, s in steps], np.float64)
    if len(v) < 5:
        return {"rms_pct": None, "p95_pct": None, "max_pct": None, "pairs": int(len(v)), "window_median_pct": None}
    a = np.abs(v) * 100
    wins = {}
    for t, s in steps:
        wins.setdefault(int(t // window_s), []).append(s)
    per = [float(np.sqrt(np.mean(np.square(w))) * 100) for w in wins.values() if len(w) >= 3]
    return {"rms_pct": round(float(np.sqrt(np.mean(v ** 2)) * 100), 2), "p95_pct": round(float(np.percentile(a, 95)), 2),
            "max_pct": round(float(a.max()), 2), "pairs": int(len(v)),
            "window_median_pct": round(float(np.median(per)), 2) if per else None}


def analyse_records(per_frame, fps=30.0, window_s=0.5, panel_mm=PANEL_MM, hfov_deg=70.0):
    """Per-frame lens records (frame i at i / fps) -> the sweep report. Shared by the offline
    analysis and live mode."""
    frames = per_frame
    recs = []
    for i, frs in enumerate(per_frame):
        for r in frs:
            r["t"] = i / fps
            recs.append(r)
    if not recs:
        return {"frames": len(frames), "error": "the screen's markers were not found in any frame"}

    # one focal length for the whole recording (same camera, fixed zoom)
    size = recs[0]["size"]
    squeeze = recs[0].get("squeeze", SQUEEZE)
    calibrated = calib_fits(size, squeeze)
    fs = [] if calibrated else [f for r in recs for f in focal_from_homography(r["H"], r["size"])]
    f_est = float(np.median(fs)) if len(fs) >= 5 else None
    f = f_est or (size[0] / 2) / np.tan(np.radians(hfov_deg / 2))
    if calibrated:
        f = float(np.mean([CALIB[l]["K"][0, 0] for l in "LR"]))
    for r in recs:
        # Two markers (a diagonal pair is what usually survives blur) leave the pose solve a
        # mirror ambiguity: the lens position flips across the screen centre from frame to
        # frame. Positions come from lenses that see at least MIN_POSE_MARKERS markers.
        r["pos"] = (lens_position(r["pattern"], r["seen"], r["corners"], f, r["size"], panel_mm, r["lens"], squeeze)
                    if len(r["corners"]) >= MIN_POSE_MARKERS else None)

    # lens separation: a free check on the geometry (the camera's real baseline is fixed)
    by_t = {}
    for r in recs:
        by_t.setdefault(r["t"], {})[r["lens"]] = r
    seps = [float(np.linalg.norm(v["L"]["pos"] - v["R"]["pos"])) for v in by_t.values()
            if "L" in v and "R" in v and v["L"]["pos"] is not None and v["R"]["pos"] is not None]

    bsteps = brightness_steps(recs, fps)

    # time windows, half overlapping; each needs A and B for each lens
    t_end = (len(frames) - 1) / fps
    windows = []
    starts = list(np.arange(0.0, max(t_end - window_s, 0.0) + 1e-6, window_s / 2))
    last = max(t_end + 1.0 / fps - window_s, 0.0)                 # one window ends with the recording
    if not starts or starts[-1] < last - 1e-6:
        starts.append(last)
    for t0 in starts:
        sel = [r for r in recs if t0 <= r["t"] < t0 + window_s]
        w = {"t0": round(t0, 2), "t1": round(t0 + window_s, 2)}
        cams = []
        for t in sorted({r["t"] for r in sel}):
            ps = [by_t[t][l]["pos"] for l in "LR" if l in by_t[t] and by_t[t][l]["pos"] is not None]
            if ps:
                cams.append(np.mean(ps, axis=0))
        w["camera_mm"] = [round(float(v), 1) for v in np.median(cams, axis=0)] if cams else None
        w["camera_moved_mm"] = round(float(np.linalg.norm(cams[-1] - cams[0])), 1) if len(cams) > 1 else None
        for lens in "LR":
            ab = []
            for p in "AB":
                v = [r["xt"] for r in sel if r["lens"] == lens and r["pattern"] == p and r["xt"] is not None]
                ab.append(float(np.median(v)) if len(v) >= MIN_PER_PATTERN else None)
            w[lens] = round(float(np.mean(ab)), 1) if None not in ab else None
            w["seg_" + lens] = window_segments(sel, lens)
            bs = [v for t, v in bsteps[lens] if t0 <= t < t0 + window_s]
            w["bright_" + lens] = round(float(np.sqrt(np.mean(np.square(bs))) * 100), 2) if len(bs) >= 3 else None
        windows.append(w)

    used = [w for w in windows if w["L"] is not None and w["R"] is not None]
    rep = {"frames": len(frames), "fps": fps, "window_s": window_s, "panel_mm": list(panel_mm),
           "focal_px": round(f, 1),
           "focal_from": (f"calibration {CALIB.get('created', '')}".strip() if calibrated else
                          "the recording" if f_est else f"assumed hfov {hfov_deg} deg"),
           "lens_separation_mm": round(float(np.median(seps)), 1) if seps else None,
           "calibration": ({"path": CALIB.get("path"), "created": CALIB.get("created"),
                            "baseline_mm": CALIB.get("baseline_mm")} if calibrated else None),
           "windows": windows, "windows_used": len(used),
           # frame-to-frame rms of the white's light while the camera moves (brightness_step says what
           # else it includes)
           "brightness": {lens: brightness_summary(bsteps[lens], window_s) for lens in "LR"}}
    # With a calibration the measured lens spacing must match the calibrated one: a gap means
    # the camera or the panel size is not what the calibration was made with.
    if calibrated and rep["lens_separation_mm"] is not None and CALIB.get("baseline_mm"):
        off = rep["lens_separation_mm"] - CALIB["baseline_mm"]
        rep["geometry_check"] = {"lens_separation_mm": rep["lens_separation_mm"],
                                 "calibrated_mm": CALIB["baseline_mm"], "off_mm": round(off, 1),
                                 "ok": abs(off) <= 0.1 * CALIB["baseline_mm"]}
    if not used:
        rep["error"] = "no time window had both patterns readable in both lenses"
        return rep
    xs = [w["camera_mm"][0] for w in used if w["camera_mm"]]
    rep["covered_x_mm"] = [round(min(xs), 1), round(max(xs), 1)] if xs else None
    worst = max(used, key=lambda w: max(w["L"], w["R"]))
    rep["worst"] = {"t0": worst["t0"], "camera_mm": worst["camera_mm"], "L": worst["L"], "R": worst["R"]}
    rep["median"] = {l: round(float(np.median([w[l] for w in used])), 1) for l in "LR"}
    # One lens clean and the other seeing mostly the other eye's view = both lenses see the SAME
    # view: SR's 2D fallback, usually because the tracker lost the camera. Both lenses seeing the
    # other eye's view = eyes swapped.
    flat = [w for w in used if min(w["L"], w["R"]) < 30 and max(w["L"], w["R"]) > 200]
    swapped = [w for w in used if min(w["L"], w["R"]) > 200]
    rep["same_view_windows"] = len(flat)
    rep["swapped_windows"] = len(swapped)
    # item 10 (12-09 list): crosstalk per grey step and colour, over the windows read as crosstalk
    # (not 2D, not swapped), so a correction tuned at one level that misses another shows.
    odd = {id(w) for w in flat + swapped}
    rep["by_segment"] = segment_summary([w for w in used if id(w) not in odd])
    rep["reflection_seen"] = reflection_seen(recs)
    return rep


def window_segments(sel, lens):
    """One window, one lens -> {segment: crosstalk %}, each the mean of the A and B frames' medians
    (as the lens's own number is), from segments whose self-check holds. Frames a filter rejected
    (blur, or emptied by the reflection mask) and segments the mask left out are not used, as for
    the lens's own number. Missing = not readable."""
    out = {}
    names = []
    for r in sel:
        for k in (r.get("seg") or {}):
            if k not in names:
                names.append(k)
    for k in names:
        ab = []
        for p in "AB":
            v = [r["seg"][k]["xt"] for r in sel if r["lens"] == lens and r["pattern"] == p and r.get("seg")
                 and not r.get("filtered") and k not in (r.get("masked_segments") or ())
                 and k in r["seg"] and r["seg"][k]["xt"] is not None and r["seg"][k]["check"] is not None
                 and CHECK_LO <= r["seg"][k]["check"] <= CHECK_HI]
            ab.append(float(np.median(v)) if len(v) >= MIN_PER_PATTERN else None)
        if None not in ab:
            out[k] = round(float(np.mean(ab)), 2)
    return out


def segment_summary(windows):
    """Windows -> {lens: [{"segment", "median", "p90", "n"}...]} in the pattern's left-to-right order."""
    out = {}
    for lens in "LR":
        order, vals = [], {}
        for w in windows:
            for k, v in (w.get("seg_" + lens) or {}).items():
                if k not in vals:
                    order.append(k)
                    vals[k] = []
                vals[k].append(v)
        out[lens] = [{"segment": k, "median": round(float(np.median(vals[k])), 2),
                      "p90": round(float(np.percentile(vals[k], 90)), 2), "n": len(vals[k])} for k in order]
    return out


def reflection_seen(recs):
    """How many lens frames show room light on the glass (reflection_segments), counting what the
    crosstalk was read from (after --mask-reflections that is the corrected record, so a corrected
    run shows ~none). A reflection lifts the black row, which is every segment's zero, so crosstalk
    reads LOW, and a lit room can pass a bad weave. -> {lens_frames, flagged, share}"""
    n = k = 0
    for r in recs:
        if r.get("xt") is None or not r.get("seg"):
            continue
        hit = reflection_segments(r["seg"])
        if hit is None:
            continue
        n += 1
        k += bool(hit)
    return {"lens_frames": n, "flagged": k, "share": round(k / n, 3) if n else None}


def reflection_warning(rep):
    """A sentence when much of the run was under a reflection and nothing corrected it, else None."""
    rs = rep.get("reflection_seen") or {}
    if rs.get("share") is None or rs["share"] < REFLECT_WARN:
        return None
    return (f"WARNING: room light reflected on the screen in {100 * rs['share']:.0f} % of lens frames; "
            "crosstalk reads LOW under a reflection: turn the light off or rerun with --mask-reflections")


def judge(rep, max_crosstalk):
    if "error" in rep:
        return False, rep["error"]
    if rep["same_view_windows"]:
        cams = [w["camera_mm"] for w in rep["windows"] if w["camera_mm"]]
        ys = f" (camera height {min(c[1] for c in cams):+.0f}..{max(c[1] for c in cams):+.0f} mm from screen centre)" if cams else ""
        return False, (f"2D: both lenses saw the same view in {rep['same_view_windows']} of {rep['windows_used']} "
                       f"windows; the tracker probably lost the camera{ys}")
    if rep["swapped_windows"]:
        return False, f"eyes swapped in {rep['swapped_windows']} of {rep['windows_used']} windows"
    gc = rep.get("geometry_check")
    if gc and gc.get("ok") is False:
        # the calibration does not fit this camera or panel, so every position (and the distance
        # that decides --distances-cm) is wrong: could not measure, not a weave result
        why = (f"the measured lens spacing ({gc['lens_separation_mm']} mm) is {gc['off_mm']:+.1f} mm off the "
               f"calibration's ({gc['calibrated_mm']} mm): recalibrate (--calibrate) or check --panel-mm")
        rep["incomplete"] = why
        return False, why
    # A verdict needs a sweep behind it: one readable window passed a 30 s run on 12-07.
    span = rep.get("covered_x_mm")
    width = (span[1] - span[0]) if span else 0.0
    if rep["windows_used"] < MIN_WINDOWS or width < MIN_SPAN_MM:
        cams = [w["camera_mm"] for w in rep.get("windows", []) if w.get("camera_mm")]
        dist = (f"; camera {min(c[2] for c in cams):.0f}-{max(c[2] for c in cams):.0f} mm from the screen "
                f"(hold it 500-600 mm away, move slowly)") if cams else ""
        why = (f"not enough of the sweep was readable: {rep['windows_used']} windows with both lenses "
               f"over {width:.0f} mm (need {MIN_WINDOWS} over {MIN_SPAN_MM:.0f} mm){dist}")
        rep["incomplete"] = why          # could not measure: exit 2, not a weave failure
        return False, why
    w = rep["worst"]
    worst = max(w["L"], w["R"])
    where = f" at x {w['camera_mm'][0]:+.0f} mm" if w["camera_mm"] else ""
    cov = (f", camera covered x {rep['covered_x_mm'][0]:+.0f}..{rep['covered_x_mm'][1]:+.0f} mm"
           if rep.get("covered_x_mm") else "")
    text = (f"worst crosstalk {worst:.1f} %{where} (median L {rep['median']['L']} % R {rep['median']['R']} %, "
            f"{rep['windows_used']} windows{cov})")
    bt = brightness_text(rep)
    if bt:
        text += "; " + bt
    warn = reflection_warning(rep)
    if warn:
        text += "; " + warn
    return worst <= max_crosstalk, text


def brightness_text(rep):
    """'white frame to frame rms L x % R y %' (shown, not judged: no limit agreed yet; it includes
    camera exposure and crosstalk changes, see brightness_step), plus the per-window median, or None."""
    b = rep.get("brightness") or {}
    v = {l: (b.get(l) or {}).get("rms_pct") for l in "LR"}
    if v["L"] is None and v["R"] is None:
        return None
    f = lambda x: "--" if x is None else f"{x:.2f} %"  # noqa: E731
    text = f"white frame to frame rms L {f(v['L'])} R {f(v['R'])}"
    m = {l: (b.get(l) or {}).get("window_median_pct") for l in "LR"}
    if m["L"] is not None or m["R"] is not None:
        text += f" (window median L {f(m['L'])} R {f(m['R'])})"
    return text


def plot(rep, path, max_crosstalk=15.0):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    used = [w for w in rep.get("windows", []) if w["L"] is not None and w["R"] is not None]
    if not used:
        return None
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.2))
    t = [(w["t0"] + w["t1"]) / 2 for w in used]
    for lens, c in (("L", "#2a6fdb"), ("R", "#d9480f")):
        ax[0].plot(t, [w[lens] for w in used], "-o", ms=3, color=c, label=f"{lens} lens")
        pts = [(w["camera_mm"][0], w[lens]) for w in used if w["camera_mm"]]
        if pts:
            ax[1].plot(*zip(*pts), "o", ms=4, color=c, alpha=0.7, label=f"{lens} lens")
    for a in ax:
        a.axhline(max_crosstalk, color="#888", ls="--", lw=1)
        a.set_ylabel("crosstalk %")
        a.grid(alpha=0.3)
        a.legend()
    ax[0].set_xlabel("time (s)")
    ax[1].set_xlabel("camera x (mm, + = right of screen centre)")
    ax[0].set_title("crosstalk over the recording")
    ax[1].set_title("crosstalk by camera position")
    fig.tight_layout()
    fig.savefig(path, dpi=110)
    plt.close(fig)
    return path


# ------------------------------------------------------------------ self-test: a camera on a known path
def _look_at(C):
    z = -C / np.linalg.norm(C)
    x = np.cross(z, [0.0, 1.0, 0.0])
    x /= np.linalg.norm(x)
    y = np.cross(z, x)
    return np.vstack([x, y, z])


def simulated_sweep(out_dir, path_mm, leak_of_x, fps=5.0, period_s=1.0, f=3000.0, baseline_mm=64.0,
                    size=(1920, 2160), squeeze=SQUEEZE, panel_mm=PANEL_MM, gain=12.0, ambient=0.02,
                    noise=1.5, seed=3, flat_of_i=None, reflection_of_i=None):
    """Render frames of a stereo camera moving along path_mm [(x, y, z) per frame], both lenses
    aimed at the screen centre; the weave leaks leak_of_x(x) of the other view.
    flat_of_i(i) -> True: frame i is SR's 2D fallback (both lenses see the left view).
    reflection_of_i(i) -> light (display linear, e.g. 0.02) of a room-light streak over the black
    row in frame i (over two middle grey steps), or 0."""
    rng = np.random.default_rng(seed)
    os.makedirs(out_dir, exist_ok=True)
    for fp in glob.glob(os.path.join(out_dir, "cam_*")):
        os.remove(fp)
    r = FrameRenderer(f=f, baseline_mm=baseline_mm, size=size, squeeze=squeeze, panel_mm=panel_mm, gain=gain,
                      ambient=ambient, noise=noise)
    for i, C in enumerate(path_mm):
        p = "AB"[int((i / fps) // period_s) % 2]
        sbs = r.frame(C, p, leak_of_x(np.asarray(C, float)[0]), flat=bool(flat_of_i and flat_of_i(i)),
                      reflection=float(reflection_of_i(i)) if reflection_of_i else 0.0, rng=rng)
        cv2.imwrite(os.path.join(out_dir, f"cam_{i + 1:04d}.jpg"), sbs, [cv2.IMWRITE_JPEG_QUALITY, 95])


class FrameRenderer:
    """What the stereo camera sees of the panel showing pattern A or B: both lenses aimed at the
    screen centre from camera centre C (display mm, x right, y up, z towards the viewer); each
    lens gets its own view + leak x the other view + room light, through an exposure that clips
    and a camera curve that is not 2.2. One side-by-side frame, each lens squeezed into its half,
    as the SpatialLabs Eyes sends it. Used by the self-tests and by sim.py."""

    def __init__(self, f=3000.0, baseline_mm=64.0, size=(1920, 2160), squeeze=SQUEEZE, panel_mm=PANEL_MM,
                 gain=12.0, ambient=0.02, noise=1.5):
        # square-pixel camera of width size[0]*squeeze, stored squeezed to size[0]
        self.K = np.array([[f / squeeze, 0, size[0] / 2], [0, f, size[1] / 2], [0, 0, 1.0]])
        sx, sy = panel_mm[0] / gp.W, panel_mm[1] / gp.H
        self.M = np.array([[sx, 0, -gp.W / 2 * sx], [0, -sy, gp.H / 2 * sy], [0, 0, 1.0]])  # display px -> mm (y up)
        self.views = {(p, e): an.display_linear(gp.eye_image(p, e)).astype(np.float32) for p in "AB" for e in "LR"}
        self.baseline_mm, self.size, self.gain, self.ambient, self.noise = baseline_mm, size, gain, ambient, noise

    def frame(self, C, pattern, leak, flat=False, swap=False, reflection=0.0, ambient=None, rng=None, bright=1.0):
        """leak: a fraction of the other view, or (L, R). flat: SR's 2D fallback (both lenses see
        the left view). swap: each lens sees the other eye's view. reflection: light (display
        linear) of a room-light streak over the black row, over two middle grey steps. bright: the
        panel's light as a factor (brightness that pumps)."""
        C = np.asarray(C, np.float64)
        rng = rng if rng is not None else np.random.default_rng(0)
        amb = self.ambient if ambient is None else ambient
        leaks = leak if isinstance(leak, (tuple, list)) else (leak, leak)
        halves = []
        for k, (lens, dx) in enumerate((("L", -self.baseline_mm / 2), ("R", self.baseline_mm / 2))):
            Cl = C + [dx, 0, 0]
            R = _look_at(Cl)
            t = -R @ Cl
            Hm = self.K @ np.column_stack([R[:, 0], R[:, 1], t]) @ self.M
            seen = ("R" if lens == "L" else "L") if swap else lens
            own, other = self.views[(pattern, seen)], self.views[(pattern, "R" if seen == "L" else "L")]
            if flat:
                own, other = self.views[(pattern, "L")], self.views[(pattern, "R")]
            light = bright * (own + (0.0 if flat else leaks[k]) * other) + amb   # bright: the panel's light
            if reflection:
                (y0, y1) = gp.rows()[0][1]
                light = light.copy()
                light[y0:y1, int(gp.W * 0.37): int(gp.W * 0.54)] += reflection
            cam = cv2.warpPerspective(light, Hm, self.size, flags=cv2.INTER_AREA, borderValue=(amb,) * 3)
            v = np.clip(cam * self.gain, 0, None)
            code = 255 * (v / (1 + 0.35 * v)) ** (1 / 2.6) / (1 / 1.35) ** (1 / 2.6)
            code = code + rng.normal(0, self.noise, code.shape)
            halves.append(np.clip(code, 0, 255).astype(np.uint8))
        return np.hstack(halves)


def selftest():
    import tempfile
    gp.set_levels("dim")
    d = os.path.join(tempfile.gettempdir(), "weave_qa_sweep_selftest")
    fps = 15.0                                         # 2 s left to right, 2 s back, 2 s right again
    xs = np.concatenate([np.linspace(-160, 160, 30), np.linspace(160, -160, 30), np.linspace(-160, 160, 30)])
    path = [(x, 60.0, 600.0) for x in xs]
    leak = lambda x: 0.20 if x > 60 else 0.03          # noqa: E731  a bad zone on the right
    simulated_sweep(d, path, leak, fps=fps, period_s=0.25)
    rep = analyse_sweep(d, fps=fps, window_s=0.5)
    ok = True

    def check(name, cond, got):
        nonlocal ok
        print(f"{'PASS' if cond else 'FAIL'} {name:22s} {got}")
        ok = ok and cond

    check("no error", "error" not in rep, rep.get("error", ""))
    if "error" in rep:
        return False
    check("focal estimated", abs(rep["focal_px"] - 3000) < 300, f"{rep['focal_px']} px (true 3000)")
    check("lens separation", rep["lens_separation_mm"] is not None and abs(rep["lens_separation_mm"] - 64) < 8,
          f"{rep['lens_separation_mm']} mm (true 64)")
    cov = rep["covered_x_mm"]
    check("coverage", cov and cov[0] < -100 and cov[1] > 100, f"{cov} (true about -140..140)")
    zs = [w["camera_mm"][2] for w in rep["windows"] if w["camera_mm"]]
    check("distance", abs(np.median(zs) - 600) < 60, f"{np.median(zs):.0f} mm (true 600)")
    w = rep["worst"]
    check("worst is on the right", w["camera_mm"][0] > 60 and max(w["L"], w["R"]) > 12,
          f"x {w['camera_mm'][0]:+.0f} mm, L {w['L']} R {w['R']}")
    left = [max(x["L"], x["R"]) for x in rep["windows"] if x["L"] is not None and x["camera_mm"]
            and x["camera_mm"][0] < 0]
    check("left side clean", left and max(left) < 6, f"max {max(left) if left else None} %")
    passed, why = judge(rep, 15.0)
    check("judged a fail", not passed, why)
    return ok


def main():
    ap = argparse.ArgumentParser(description="Weave QA sweep analysis")
    ap.add_argument("dir", nargs="?")
    ap.add_argument("--fps", type=float, default=30.0)
    ap.add_argument("--window-s", type=float, default=0.5)
    ap.add_argument("--panel-mm", default="344.2x193.6")
    ap.add_argument("--squeeze", type=float, default=SQUEEZE, help="x stretch to square pixels (2: SBS halves)")
    ap.add_argument("--levels", choices=sorted(gp.LEVELS), default="dim")
    ap.add_argument("--max-crosstalk", type=float, default=15.0)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--reject-blur", type=float, nargs="?", const=BLUR_MIN_SHARP, default=None, metavar="MIN_SHARP",
                    help=f"optional: drop blurred lens frames (default sharpness {BLUR_MIN_SHARP})")
    ap.add_argument("--mask-reflections", action="store_true", help="optional: correct segments under a reflection")
    a = ap.parse_args()
    if a.selftest:
        sys.exit(0 if selftest() else 1)
    if not a.dir:
        ap.error("DIR is required (or --selftest)")
    gp.set_levels(a.levels)
    pw, ph = (float(v) for v in a.panel_mm.lower().split("x"))
    flt = ({"reject_blur": a.reject_blur, "mask_reflections": a.mask_reflections}
           if a.reject_blur is not None or a.mask_reflections else None)
    rep = analyse_sweep(a.dir, a.fps, a.window_s, (pw, ph), squeeze=a.squeeze, filters=flt)
    passed, why = judge(rep, a.max_crosstalk)
    print(filters_text(rep.get("filters")))
    rep["passed"], rep["summary"] = passed, why
    with open(os.path.join(a.dir, "sweep_report.json"), "w") as f:
        json.dump(rep, f, indent=2)
    plot(rep, os.path.join(a.dir, "sweep.png"), a.max_crosstalk)
    print(("PASS " if passed else "FAIL ") + why)


if __name__ == "__main__":
    main()
