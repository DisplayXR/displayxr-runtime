#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, camera calibration: the stereo camera's lenses, measured on the panel itself.

Without it the sweep estimates one focal length from each recording's perspective, assumes
the principal point sits in the middle and ignores lens distortion. Positions then come out
scaled wrong (the SpatialLabs Eyes' lenses read about 43 mm apart instead of about 63 mm),
and so do distances, heights and the coverage grid built on them.

The QA app shows a ChArUco board (a chessboard with ArUco markers in its white squares) in
BOTH views, so whatever the weave does, each lens sees the same board. The camera is held at
about a dozen poses (spoken cues); frames where it was held still are picked, and OpenCV
fits each lens's focal length, principal point and distortion, then the two lenses' relative
pose (stereoCalibrate with the lenses fixed), which gives the real lens spacing.

    python calib.py DIR [--panel-mm 344.2x193.6] [--out FILE]   calibrate from recorded frames
    python calib.py --board OUT.png                               write the board image (2*W x H)
    python calib.py --selftest                                    a simulated camera must read back

The result (camera_calib.json) is in the sweep's square-pixel coordinates: each lens's half of
the side-by-side frame, x stretched by the squeeze. sweep.py / live.py use it for every
position when it is loaded (weave_qa.py loads DEFAULT_PATH by itself if it exists).

Detection is OpenCV on the CPU: a calibration is a one-off of a few hundred frames, not part
of a timed run.
"""
import argparse
import glob
import json
import os
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pattern as gp  # noqa: E402

SQUEEZE = 2.0
PANEL_MM = (344.2, 193.6)
SQUARE_PX = 240                       # board square, display px (21.5 mm on the 15.6" panel)
COLS, ROWS = 15, 8                    # 3600 x 1920 display px, centred, 120 px margin
MARKER_FRAC = 0.7
WHITE = 180                           # same level as the QA markers: the Eyes clip above ~60 grey anyway,
                                      # and the board's black/white edges are what matter
DICT = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_5X5_250)   # not the QA patterns' 4x4 ids
DEFAULT_PATH = os.path.join(os.environ.get("LOCALAPPDATA") or os.path.expanduser("~"),
                            "DisplayXR", "weave_qa", "camera_calib.json")
MIN_CORNERS = 20                      # per lens per frame
STILL_PX = 2.5                        # corners moved less than this since the frame 2 before = held still
MAX_VIEWS = 40
EXPECTED_BASELINE_MM = (50.0, 80.0)   # a stereo camera for eyes; outside this the fit is suspect
BASELINE_SD_MM = 1.5                  # view-to-view spread of the lens spacing a run would measure
DEPTH_DISAGREE_PCT = 4.0              # lens-to-lens scale disagreement (x positions scale with it)
COVER_X_PCT, COVER_Y_PCT = 35.0, 25.0 # board-centre travel across the picture, for the coverage warning

# Spoken cues while recording: where to hold the camera (all aimed at the screen's centre).
# The edge poses put the board near the picture's edges, which is what pins the distortion.
POSES = [
    "Straight in front, about 45 centimetres. Hold still.",
    "Move left, keep facing the middle of the screen. Hold.",
    "Move right, keep facing the middle. Hold.",
    "Move up, look down at the middle. Hold.",
    "Move down, look up at the middle. Hold.",
    "Closer, about 35 centimetres. Hold.",
    "Further, about 60 centimetres. Hold.",
    "Roll the camera a little clockwise. Hold.",
    "Roll it a little anticlockwise. Hold.",
    "Turn the camera so the screen sits at the left edge of the picture, still all in view. Hold.",
    "Now at the right edge of the picture. Hold.",
    "Tilt the camera so the screen sits at the top edge of the picture. Hold.",
    "Now at the bottom edge. Hold.",
    "Back to straight in front. Hold.",
]
POSE_S = 4.0
# The POSES as a simulated camera holds them: (camera centre mm, roll deg, aim point on the panel mm).
SIM_POSES = [((0, 0, -450), 0, (0, 0)), ((-150, 0, -430), 0, (0, 0)), ((150, 0, -430), 0, (0, 0)),
             ((0, -130, -430), 0, (0, 0)), ((0, 130, -430), 0, (0, 0)), ((0, 0, -350), 0, (0, 0)),
             ((0, 0, -600), 0, (0, 0)), ((0, 0, -450), 12, (0, 0)), ((0, 0, -450), -12, (0, 0)),
             ((-40, 0, -470), 0, (165, 0)), ((40, 0, -470), 0, (-165, 0)), ((60, -60, -500), 6, (-60, 40)),
             ((0, 20, -470), 0, (0, -75)), ((0, -20, -470), 0, (0, 75))]


# ------------------------------------------------------------------ board
def board(panel_mm=PANEL_MM):
    """The ChArUco board in mm (square size from the panel's pixel pitch)."""
    mm_per_px = panel_mm[0] / gp.W
    sq = SQUARE_PX * mm_per_px
    return cv2.aruco.CharucoBoard((COLS, ROWS), sq, sq * MARKER_FRAC, DICT)


def eye_image():
    """One view, W x H display px: the board centred on black, white = WHITE."""
    b = board()
    bw, bh = COLS * SQUARE_PX, ROWS * SQUARE_PX
    img = b.generateImage((bw, bh), marginSize=0, borderBits=1)
    out = np.zeros((gp.H, gp.W), np.uint8)
    x0, y0 = (gp.W - bw) // 2, (gp.H - bh) // 2
    # a white frame one square wide around the board, so the edge squares have contrast
    out[max(0, y0 - SQUARE_PX // 2):y0 + bh + SQUARE_PX // 2, max(0, x0 - SQUARE_PX // 2):x0 + bw + SQUARE_PX // 2] = 255
    out[y0:y0 + bh, x0:x0 + bw] = img
    out = (out.astype(np.float32) * (WHITE / 255.0)).astype(np.uint8)
    return cv2.cvtColor(out, cv2.COLOR_GRAY2BGR)


def write_board(path):
    """Side by side, the same board in both views (2*W x H), for DISPLAYXR_WEAVE_PATTERN."""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    e = eye_image()
    cv2.imwrite(path, np.hstack([e, e]))
    return path


# ------------------------------------------------------------------ detection
_DET = None


def detector():
    global _DET
    if _DET is None:
        p = cv2.aruco.CharucoParameters()
        p.minMarkers = 2
        _DET = cv2.aruco.CharucoDetector(board(), p)
    return _DET


def detect_lens(gray, squeeze=SQUEEZE):
    """-> (ids [n], corners [n, 2] in square pixels) or None."""
    cc, ci, _, _ = detector().detectBoard(gray)
    if ci is None or len(ci) < MIN_CORNERS:
        return None
    pts = cc.reshape(-1, 2).astype(np.float64) * [squeeze, 1.0]
    return ci.ravel().astype(np.int32), pts


def detect_frame(path, squeeze=SQUEEZE):
    img = cv2.imread(path, cv2.IMREAD_GRAYSCALE)
    if img is None:
        return None
    half = img.shape[1] // 2
    out = {"size": (int(half * squeeze), img.shape[0])}
    for lens, part in (("L", img[:, :half]), ("R", img[:, half:])):
        d = detect_lens(np.ascontiguousarray(part), squeeze)
        if d is not None:
            out[lens] = d
    return out


def _moved(a, b):
    """Median movement (px) of the corners two detections share, or None."""
    if a is None or b is None:
        return None
    common, ia, ib = np.intersect1d(a[0], b[0], return_indices=True)
    if len(common) < 8:
        return None
    return float(np.median(np.linalg.norm(a[1][ia] - b[1][ib], axis=1)))


def pick_views(dets, max_views=MAX_VIEWS, still_px=STILL_PX, step=2):
    """Frames where the camera was held still (both lenses barely moved since `step` frames
    before), spread over the recording. -> indices into dets."""
    still = []
    for i in range(step, len(dets)):
        a, b = dets[i], dets[i - step]
        if a is None or b is None or "L" not in a or "R" not in a:
            continue
        m = [_moved(a.get(l), b.get(l)) for l in "LR"]
        if None not in m and max(m) < still_px:
            still.append(i)
    if len(still) <= max_views:
        return still
    # spread: one per stretch of the recording, so every cued pose contributes
    return [still[int(round(k))] for k in np.linspace(0, len(still) - 1, max_views)]


# ------------------------------------------------------------------ fit
def _obj(b, ids):
    return b.getChessboardCorners()[ids].astype(np.float32)


def calibrate_dets(dets, panel_mm=PANEL_MM, log=print):
    """Detections per frame (detect_frame results; None = unreadable) -> calibration dict."""
    b = board(panel_mm)
    sized = [d for d in dets if d]
    if not sized:
        return {"error": "the board was not found in any frame"}
    size = sized[0]["size"]
    views = pick_views(dets)
    log(f"calibration: {sum(1 for d in dets if d and 'L' in d and 'R' in d)} frames with the board in both "
        f"lenses, {len(views)} held-still views picked")
    if len(views) < 8:
        return {"error": f"only {len(views)} held-still views with the board in both lenses (need 8): hold the "
                         "camera still for a second at each cue", "views": len(views)}
    flags = cv2.CALIB_FIX_K3
    crit = (cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 100, 1e-7)
    res = {"created": time.strftime("%Y-%m-%d %H:%M:%S"), "squeeze": None, "size": list(size),
           "panel_mm": list(panel_mm), "board": {"cols": COLS, "rows": ROWS,
                                                  "square_mm": round(float(b.getSquareLength()), 3)}}
    lenses = {}
    for lens in "LR":
        use = list(views)
        for _ in range(2):                             # fit, drop views far worse than the rest, refit
            op = [_obj(b, dets[i][lens][0]) for i in use]
            ip = [dets[i][lens][1].astype(np.float32) for i in use]
            rms, K, dist, rv, tv = cv2.calibrateCamera(op, ip, size, None, None, flags=flags, criteria=crit)
            per = []
            for o, p, r, t in zip(op, ip, rv, tv):
                q, _ = cv2.projectPoints(o, r, t, K, dist)
                per.append(float(np.sqrt(np.mean(np.sum((q.reshape(-1, 2) - p) ** 2, axis=1)))))
            lim = max(3 * float(np.median(per)), 1.0)
            keep = [i for i, e in zip(use, per) if e <= lim]
            if len(keep) == len(use) or len(keep) < 8:
                break
            use = keep
        lenses[lens] = {"K": K, "dist": dist, "rms_px": float(rms), "views": use}
    # relative pose of the lenses, intrinsics fixed: views both fits kept, corners both lenses saw
    both = [i for i in lenses["L"]["views"] if i in set(lenses["R"]["views"])]
    op, ipl, ipr = [], [], []
    for i in both:
        common, ia, ib = np.intersect1d(dets[i]["L"][0], dets[i]["R"][0], return_indices=True)
        if len(common) < MIN_CORNERS:
            continue
        op.append(_obj(b, common))
        ipl.append(dets[i]["L"][1][ia].astype(np.float32))
        ipr.append(dets[i]["R"][1][ib].astype(np.float32))
    if len(op) < 5:
        return {"error": f"only {len(op)} views where both lenses saw the same corners (need 5)"}
    L, R = lenses["L"], lenses["R"]
    srms, _, _, _, _, Rlr, Tlr, _, _ = cv2.stereoCalibrate(op, ipl, ipr, L["K"], L["dist"], R["K"], R["dist"], size,
                                                           flags=cv2.CALIB_FIX_INTRINSIC, criteria=crit)
    baseline = float(np.linalg.norm(Tlr))
    pair = _pair_check(op, ipl, ipr, L, R)
    cen = np.array([p.reshape(-1, 2).mean(0) for p in ipl])
    res["coverage"] = {"x_pct": round(100 * float(np.ptp(cen[:, 0])) / size[0], 1),
                       "y_pct": round(100 * float(np.ptp(cen[:, 1])) / size[1], 1),
                       "distance_mm": [round(min(pair["z_mm"])), round(max(pair["z_mm"]))]}
    for lens in "LR":
        c = lenses[lens]
        res[lens] = {"K": np.round(c["K"], 4).tolist(), "dist": np.round(c["dist"].ravel(), 6).tolist(),
                     "rms_px": round(c["rms_px"], 3), "views": len(c["views"]),
                     "focal_px": round(float((c["K"][0, 0] + c["K"][1, 1]) / 2), 1)}
    res["stereo"] = {"R": np.round(Rlr, 6).tolist(), "T_mm": np.round(Tlr.ravel(), 3).tolist(),
                     "rms_px": round(float(srms), 3), "views": len(op)}
    res["pair"] = {k: v for k, v in pair.items() if k != "z_mm"}
    # What a run uses: each lens placed against the panel by itself, so the spacing to check is the
    # one those per-view placements give (the stereo fit's T is kept above for reference).
    res["baseline_mm"] = pair["baseline_mm"]
    res["stereo_baseline_mm"] = round(baseline, 2)
    res["verdict"], res["problems"] = judge(res)
    return res


def _pair_check(op, ipl, ipr, L, R):
    """Each lens placed against the board on its own, per view, as a run places them (sweep.py):
    the spacing and the distance disagreement those placements give, and how steady they are."""
    base, dz, z = [], [], []
    for o, pl, pr in zip(op, ipl, ipr):
        poses = []
        for p, c in ((pl, L), (pr, R)):
            _, rv, tv = cv2.solvePnP(o, p, c["K"], c["dist"], flags=cv2.SOLVEPNP_IPPE)
            _, rv, tv = cv2.solvePnP(o, p, c["K"], c["dist"], rv, tv, True)
            poses.append((cv2.Rodrigues(rv)[0], tv.reshape(3)))
        (RL, tL), (RR, tR) = poses
        r_in_l = RL @ (-RR.T @ tR) + tL                    # right lens centre, in the left lens's frame
        base.append(float(np.linalg.norm(r_in_l)))
        z.append(float(np.linalg.norm(tL)))
        # The lenses sit side by side, so a front-back offset between them is the two fits
        # disagreeing on scale (focal length), which shows as the same % of every distance.
        dz.append(100.0 * float(r_in_l[2]) / z[-1])
    return {"baseline_mm": round(float(np.median(base)), 2), "baseline_sd_mm": round(float(np.std(base)), 2),
            "depth_disagree_pct": round(float(np.median(dz)), 2), "views": len(base), "z_mm": z}


def judge(res):
    """-> (verdict text, [problems]); problems empty = good to use."""
    probs = []
    for lens in "LR":
        if res[lens]["rms_px"] > 1.0:
            probs.append(f"{lens} lens fit error {res[lens]['rms_px']} px (> 1 px): blurred or moving views")
        if res[lens]["views"] < 10:
            probs.append(f"{lens} lens: only {res[lens]['views']} views kept (want 10+)")
        fx, fy = res[lens]["K"][0][0], res[lens]["K"][1][1]
        if abs(fx - fy) / max(fx, fy) > 0.05:
            probs.append(f"{lens} lens: focal x {fx:.0f} vs y {fy:.0f} px differ > 5 % (wrong --squeeze?)")
    lo, hi = EXPECTED_BASELINE_MM
    if not lo <= res["baseline_mm"] <= hi:
        probs.append(f"lens spacing {res['baseline_mm']} mm is outside {lo:.0f}-{hi:.0f} mm")
    pair = res.get("pair") or {}
    if pair.get("baseline_sd_mm", 0) > BASELINE_SD_MM:
        probs.append(f"lens spacing varies {pair['baseline_sd_mm']} mm view to view (> {BASELINE_SD_MM} mm): "
                     "the lenses are placed inconsistently")
    if abs(pair.get("depth_disagree_pct", 0)) > DEPTH_DISAGREE_PCT:
        probs.append(f"the lenses disagree on distance by {pair['depth_disagree_pct']} % "
                     f"(> {DEPTH_DISAGREE_PCT:.0f} %): their focal lengths are not pinned")
    # Not blockers: a run never uses the stereo fit (each lens is placed against the panel by
    # itself), and coverage only explains a failure above. Both are reported so a bad fit has a cause.
    warns = []
    if res["stereo"]["rms_px"] > 1.5:
        warns.append(f"stereo fit error {res['stereo']['rms_px']} px (a run does not use it)")
    cov = res.get("coverage")
    if cov and (cov["x_pct"] < COVER_X_PCT or cov["y_pct"] < COVER_Y_PCT):
        warns.append(f"the screen stayed near the middle of the picture (moved over {cov['x_pct']:.0f} % of its "
                     f"width, {cov['y_pct']:.0f} % of its height): next time put it near each edge")
    res["warnings"] = warns
    tail = ("; WARNING: " + "; ".join(warns)) if warns else ""
    if probs:
        return "NOT GOOD: " + "; ".join(probs) + tail, probs
    return (f"good: focal L {res['L']['focal_px']:.0f} / R {res['R']['focal_px']:.0f} px, lens spacing "
            f"{res['baseline_mm']:.1f} +/- {pair.get('baseline_sd_mm', 0):.1f} mm, fit error L {res['L']['rms_px']} / "
            f"R {res['R']['rms_px']} px" + tail), []


def calibrate_dir(d, panel_mm=PANEL_MM, squeeze=SQUEEZE, log=print, workers=8):
    frames = sorted(glob.glob(os.path.join(d, "cam_*.jpg")) + glob.glob(os.path.join(d, "cam_*.png")))
    if not frames:
        return {"error": f"no cam_*.jpg frames in {d}"}
    log(f"calibration: finding the board in {len(frames)} frames")
    with ThreadPoolExecutor(workers) as ex:
        dets = list(ex.map(lambda p: detect_frame(p, squeeze), frames))
    res = calibrate_dets(dets, panel_mm, log)
    res["squeeze"] = squeeze
    res["frames"] = len(frames)
    res["source"] = os.path.abspath(d)
    return res


# ------------------------------------------------------------------ use
def save(res, path=DEFAULT_PATH):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w") as f:
        json.dump(res, f, indent=2)
    return path


def load(path=None):
    """-> calibration dict with numpy K/dist per lens, or None if there is none / it is not good."""
    path = path or DEFAULT_PATH
    if not os.path.isfile(path):
        return None
    with open(path) as f:
        res = json.load(f)
    if "error" in res or res.get("problems"):
        return None
    for lens in "LR":
        res[lens]["K"] = np.array(res[lens]["K"], np.float64)
        res[lens]["dist"] = np.array(res[lens]["dist"], np.float64)
    res["path"] = os.path.abspath(path)
    return res


def matches(cal, size, squeeze=SQUEEZE):
    """The calibration fits frames of this (square-pixel) size and squeeze."""
    return (cal is not None and tuple(cal["size"]) == tuple(size)
            and abs(float(cal.get("squeeze") or SQUEEZE) - squeeze) < 1e-6)


# ------------------------------------------------------------------ self-test
def _render(view, K, dist, R, t, size, mm_per_px, rng, noise=1.5):
    """A camera picture of the board view (display px) seen from pose R, t, with distortion:
    every camera pixel looks up the display pixel its (distorted) ray hits."""
    w, h = size
    u, v = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    pts = np.stack([u.ravel(), v.ravel()], 1).reshape(-1, 1, 2)
    und = cv2.undistortPoints(pts, K, dist).reshape(-1, 2)            # normalised rays
    rays = np.column_stack([und, np.ones(len(und))]) @ R               # camera -> board frame (R is board->cam)
    C = -R.T @ t
    s = -C[2] / rays[:, 2]                                             # hit the z = 0 plane
    X = C[0] + s * rays[:, 0]
    Y = C[1] + s * rays[:, 1]
    # board frame: origin at the display centre, x right, y DOWN (display px directions), mm
    mx = (X / mm_per_px + gp.W / 2).reshape(h, w).astype(np.float32)
    my = (Y / mm_per_px + gp.H / 2).reshape(h, w).astype(np.float32)
    img = cv2.remap(view, mx, my, cv2.INTER_LINEAR, borderValue=0)
    img = img.astype(np.float32) * 1.3 + rng.normal(0, noise, img.shape)
    return np.clip(img, 0, 255).astype(np.uint8)


def _pose_towards(C, roll_deg=0.0, aim=(0.0, 0.0)):
    """R (board->camera), t for a camera at C (board frame, mm, y down, z towards the viewer = -z?)."""
    # board frame: x right, y down, z INTO the screen; the camera sits at negative z.
    f = np.array([aim[0], aim[1], 0.0]) - C
    z = f / np.linalg.norm(f)
    x = np.cross([0.0, 1.0, 0.0], z)
    x /= np.linalg.norm(x)
    y = np.cross(z, x)
    Rc = np.vstack([x, y, z])
    a = np.radians(roll_deg)
    Rr = np.array([[np.cos(a), -np.sin(a), 0], [np.sin(a), np.cos(a), 0], [0, 0, 1.0]])
    R = Rr @ Rc
    return R, -R @ C


def simulate(out_dir, f=2400.0, baseline_mm=63.0, size=(1920, 2160), squeeze=SQUEEZE,
             dist=(-0.08, 0.05, 0.0005, -0.0004, 0.0), cx_off=(30.0, -20.0), seed=5, frames_per_pose=3):
    """Side-by-side frames of a stereo camera held still at the POSES positions (each held for
    frames_per_pose frames). -> the true parameters."""
    rng = np.random.default_rng(seed)
    os.makedirs(out_dir, exist_ok=True)
    for p in glob.glob(os.path.join(out_dir, "cam_*")):
        os.remove(p)
    w_sq, h = int(size[0] * squeeze), size[1]                          # square-pixel camera
    K = np.array([[f, 0, w_sq / 2 + cx_off[0]], [0, f, h / 2 + cx_off[1]], [0, 0, 1.0]])
    D = np.array(dist, np.float64)
    view = eye_image()
    mm_per_px = PANEL_MM[0] / gp.W
    poses = SIM_POSES
    n = 0
    for C, roll, aim in poses:
        C = np.array(C, np.float64)
        R0, _ = _pose_towards(C, roll, aim)
        halves = []
        for dx in (-baseline_mm / 2, baseline_mm / 2):
            Cl = C + R0.T @ np.array([dx, 0.0, 0.0])                   # lenses side by side in the camera's x
            t = -R0 @ Cl
            img = _render(view, K, D, R0, t, (w_sq, h), mm_per_px, rng)
            halves.append(cv2.resize(img, (size[0], h), interpolation=cv2.INTER_AREA))
        sbs = np.hstack(halves)
        for _ in range(frames_per_pose):
            n += 1
            cv2.imwrite(os.path.join(out_dir, f"cam_{n:04d}.jpg"), sbs, [cv2.IMWRITE_JPEG_QUALITY, 95])
    return {"f": f, "baseline_mm": baseline_mm, "K": K, "dist": D}


def selftest():
    import tempfile
    d = os.path.join(tempfile.gettempdir(), "weave_qa_calib_selftest")
    truth = simulate(d)
    res = calibrate_dir(d, log=lambda *_: None)
    ok = True

    def check(name, cond, got):
        nonlocal ok
        ok &= bool(cond)
        print(f"{'PASS' if cond else 'FAIL'} {name}: {got}")

    if "error" in res:
        check("calibration ran", False, res["error"])
        return 1
    for lens in "LR":
        fx = res[lens]["focal_px"]
        check(f"{lens} focal", abs(fx - truth["f"]) / truth["f"] < 0.02, f"{fx} px (true {truth['f']:.0f})")
        K = res[lens]["K"]
        check(f"{lens} principal point", abs(K[0][2] - truth["K"][0, 2]) < 25 and abs(K[1][2] - truth["K"][1, 2]) < 25,
              f"({K[0][2]:.0f}, {K[1][2]:.0f}) (true {truth['K'][0, 2]:.0f}, {truth['K'][1, 2]:.0f})")
        check(f"{lens} distortion k1", abs(res[lens]["dist"][0] - truth["dist"][0]) < 0.03,
              f"{res[lens]['dist'][0]:.3f} (true {truth['dist'][0]:.3f})")
    check("lens spacing", abs(res["baseline_mm"] - truth["baseline_mm"]) < 1.5,
          f"{res['baseline_mm']} mm (true {truth['baseline_mm']:.0f})")
    check("verdict good", not res["problems"], res["verdict"])
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dir", nargs="?", help="folder of cam_*.jpg frames recorded with the board up")
    ap.add_argument("--panel-mm", default="344.2x193.6")
    ap.add_argument("--squeeze", type=float, default=SQUEEZE)
    ap.add_argument("--out", default=DEFAULT_PATH, help=f"where to save (default {DEFAULT_PATH})")
    ap.add_argument("--board", metavar="PNG", help="write the side-by-side board image and exit")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if a.board:
        print("wrote", write_board(a.board))
        return 0
    if not a.dir:
        ap.error("give a frame folder, --board or --selftest")
    pw, ph = (float(v) for v in a.panel_mm.lower().split("x"))
    res = calibrate_dir(a.dir, (pw, ph), a.squeeze)
    if "error" in res:
        print("calibration failed:", res["error"])
        return 2
    print(res["verdict"])
    if res["problems"]:
        print("not saved (fix the problems and record again)")
        return 1
    print("saved", save(res, a.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
