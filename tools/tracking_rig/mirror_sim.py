#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Simulated mirror pattern calibration: ray-traced observation files.

Developer tool for the mirror pattern calibration of
docs/specs/runtime/tracking-provider-discovery.md §6 ("Mirror pattern
calibration"). Not shipped, not built by CMake. It writes observation files in
the format that section defines, so a solver can be tested against data whose
truth is known, made by a model that is NOT the solver's own:

  - the mirror is ray-traced: a glass plate of a given thickness and index,
    silvered on the back, with refraction at the front surface on the way in
    and on the way out (the solver models a thin plane);
  - the lens is Brown-Conrady with k1, k2, k3, p1, p2 and fx != fy (the solver
    starts from f, cx, cy, k1, k2);
  - corner noise, markers lost to the mirror's edge, the picture's edge and
    random detector misses (partial views);
  - a rolling shutter with hand tremor: each row is exposed at its own time,
    while the mirror wobbles;
  - a reported panel size that differs from the true one (the solver only
    knows the reported size).

Every number this tool uses by default is MADE UP for the simulation. None is
a measurement of any real camera, display or machine.

Needs numpy only.

Usage:

    python3 mirror_sim.py --out obs.json                  # default rig, 17 guided views
    python3 mirror_sim.py --out obs.json --seed 7 --noise-px 0.3 --panel-error 0.015
    python3 mirror_sim.py --out small.json --tilt-deg 2   # a set with too little tilt
    python3 mirror_sim.py --glass-report                  # thick glass vs the best thin plane
    python3 mirror_sim.py --self-test

The "truth" block of a written file is for scoring only. A solver must never
read it (the spec says so too).
"""

import argparse
import copy
import json
import math
import os
import sys
import tempfile

import numpy as np

FORMAT = "displayxr-mirror-observations"
VERSION = 1

# --------------------------------------------------------------------------
# Small rotation helpers. Quaternions are [x, y, z, w], like the store.


def rot_x(deg):
    a = math.radians(deg)
    c, s = math.cos(a), math.sin(a)
    return np.array([[1, 0, 0], [0, c, -s], [0, s, c]], dtype=float)


def rot_y(deg):
    a = math.radians(deg)
    c, s = math.cos(a), math.sin(a)
    return np.array([[c, 0, s], [0, 1, 0], [-s, 0, c]], dtype=float)


def rot_z(deg):
    a = math.radians(deg)
    c, s = math.cos(a), math.sin(a)
    return np.array([[c, -s, 0], [s, c, 0], [0, 0, 1]], dtype=float)


def quat_from_matrix(m):
    t = np.trace(m)
    if t > 0:
        s = math.sqrt(t + 1.0) * 2
        w = 0.25 * s
        x = (m[2, 1] - m[1, 2]) / s
        y = (m[0, 2] - m[2, 0]) / s
        z = (m[1, 0] - m[0, 1]) / s
    elif m[0, 0] > m[1, 1] and m[0, 0] > m[2, 2]:
        s = math.sqrt(1.0 + m[0, 0] - m[1, 1] - m[2, 2]) * 2
        w = (m[2, 1] - m[1, 2]) / s
        x = 0.25 * s
        y = (m[0, 1] + m[1, 0]) / s
        z = (m[0, 2] + m[2, 0]) / s
    elif m[1, 1] > m[2, 2]:
        s = math.sqrt(1.0 + m[1, 1] - m[0, 0] - m[2, 2]) * 2
        w = (m[0, 2] - m[2, 0]) / s
        x = (m[0, 1] + m[1, 0]) / s
        y = 0.25 * s
        z = (m[1, 2] + m[2, 1]) / s
    else:
        s = math.sqrt(1.0 + m[2, 2] - m[0, 0] - m[1, 1]) * 2
        w = (m[1, 0] - m[0, 1]) / s
        x = (m[0, 2] + m[2, 0]) / s
        y = (m[1, 2] + m[2, 1]) / s
        z = 0.25 * s
    q = np.array([x, y, z, w])
    q /= np.linalg.norm(q)
    if q[3] < 0:
        q = -q
    return q


def matrix_from_quat(q):
    x, y, z, w = q
    return np.array([
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
        [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
        [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)],
    ])


def tilt_normal(n, ax_deg, ay_deg):
    """Tilt a unit normal by small angles about the camera X then Y axes."""
    m = rot_y(ay_deg) @ rot_x(ax_deg) @ n
    return m / np.linalg.norm(m)


# --------------------------------------------------------------------------
# The simulated rig. All values below are made up.


def default_rig():
    return {
        # Panel: true size, and the size the system reports (rounded / wrong).
        "display": {"pixel_width": 2560, "pixel_height": 1600, "width_m": 0.3016, "height_m": 0.1885},
        "panel_error": 0.0,  # reported size = true size * (1 + panel_error)
        # Camera pose: display point = T + R * camera point. Above the top edge,
        # slightly pitched down, a little yaw and roll.
        "camera": {"t_m": [0.0012, 0.1031, -0.0016], "pitch_deg": 1.3, "yaw_deg": -0.4, "roll_deg": 0.3},
        # Lens: Brown-Conrady, richer than the solver's model.
        "lens": {"width": 1280, "height": 720, "fx": 985.0, "fy": 987.5, "cx": 643.2, "cy": 357.9,
                 "k": [0.071, -0.183, 0.094], "p": [0.0007, -0.0004]},
        # Glass mirror, silvered on the back.
        "mirror": {"thickness_m": 0.003, "index": 1.52, "aperture": "rect", "half_w_m": 0.075, "half_h_m": 0.10},
        # Pattern: markers of 6 x 6 cells with one quiet cell all round.
        "pattern": {"cells": 6, "cell_px": 60, "quiet_cells": 1},
        "noise_px": 0.15,
        "miss_prob": 0.03,  # a detector miss per marker
        # Rolling shutter: row readout time; tremor of a hand-held mirror.
        "rolling_shutter": {"line_ns": 30000.0, "enabled": True},
        "tremor": {"enabled": True, "deg": 0.08, "hz": [4.3, 7.9, 11.1], "mm": 0.15},
    }


def camera_R(rig):
    c = rig["camera"]
    # R = Rz(roll) Ry(yaw) Rx(pitch), as in the spec: Rx(+pitch) takes the
    # optical axis (0, 0, 1) to (0, -sin, cos), i.e. tilted down.
    return rot_z(c["roll_deg"]) @ rot_y(c["yaw_deg"]) @ rot_x(c["pitch_deg"])


def pattern_markers(rig):
    """Markers centred on the panel: id -> 4 corners in display pixels.

    Corner order is the pattern's own: top-left, top-right, bottom-right,
    bottom-left of the marker as drawn, display pixel x right, y down.
    """
    d = rig["display"]
    p = rig["pattern"]
    size = p["cells"] * p["cell_px"]
    pitch = (p["cells"] + 2 * p["quiet_cells"]) * p["cell_px"]
    cols = int(d["pixel_width"] // pitch)
    rows = int(d["pixel_height"] // pitch)
    x0 = (d["pixel_width"] - cols * pitch) / 2 + p["quiet_cells"] * p["cell_px"]
    y0 = (d["pixel_height"] - rows * pitch) / 2 + p["quiet_cells"] * p["cell_px"]
    out = []
    mid = 0
    for r in range(rows):
        for c in range(cols):
            x = x0 + c * pitch
            y = y0 + r * pitch
            out.append({"id": mid, "corners_px": [[x, y], [x + size, y], [x + size, y + size], [x, y + size]]})
            mid += 1
    return out


def display_px_to_m(px, width_m, height_m, pw, ph):
    px = np.asarray(px, dtype=float)
    x = (px[..., 0] - pw / 2.0) * (width_m / pw)
    y = (ph / 2.0 - px[..., 1]) * (height_m / ph)
    return np.stack([x, y, np.zeros_like(x)], axis=-1)


# --------------------------------------------------------------------------
# Projection. Camera frame: +X right as the user sees it, +Y up, +Z out of the
# lens. Pixels: the frame as the sensor delivers it (not a selfie preview),
# u right, v down, (0, 0) the top-left corner of the top-left pixel.


def project_brown(dirs, lens):
    """Camera-frame directions (N, 3) -> pixels (N, 2), Brown-Conrady."""
    x = -dirs[:, 0] / dirs[:, 2]
    y = -dirs[:, 1] / dirs[:, 2]
    k1, k2, k3 = lens["k"]
    p1, p2 = lens["p"]
    r2 = x * x + y * y
    radial = 1 + k1 * r2 + k2 * r2 * r2 + k3 * r2 * r2 * r2
    xd = x * radial + 2 * p1 * x * y + p2 * (r2 + 2 * x * x)
    yd = y * radial + p1 * (r2 + 2 * y * y) + 2 * p2 * x * y
    return np.stack([lens["cx"] + lens["fx"] * xd, lens["cy"] + lens["fy"] * yd], axis=-1)


def project_radial2(points, f, cx, cy, k1=0.0, k2=0.0):
    """The SOLVER's model of the spec (A4), for the self-test only."""
    x = -points[:, 0] / points[:, 2]
    y = -points[:, 1] / points[:, 2]
    r2 = x * x + y * y
    d = 1 + k1 * r2 + k2 * r2 * r2
    return np.stack([cx + f * x * d, cy + f * y * d], axis=-1)


def pixel_to_direction(uv, f, cx, cy):
    """The spec's pixel -> camera direction (no distortion): what a provider computes."""
    uv = np.asarray(uv, dtype=float)
    d = np.stack([-(uv[..., 0] - cx) / f, -(uv[..., 1] - cy) / f, np.ones(uv.shape[:-1])], axis=-1)
    return d / np.linalg.norm(d, axis=-1, keepdims=True)


def reflect_thin(p, n, d):
    """Spec A4: p' = (I - 2 n n^T) p + 2 d n (n unit, from the camera toward the mirror)."""
    return p - 2.0 * (p @ n)[:, None] * n[None, :] + 2.0 * d * n[None, :]


# --------------------------------------------------------------------------
# Ray tracing through a back-silvered glass plate.


def _refract(i, m, eta):
    """Snell: i unit incident, m unit normal facing the incident side, eta = n1/n2."""
    cosi = -(i * m).sum(-1)
    k = 1 - eta * eta * (1 - cosi * cosi)
    return eta * i + (eta * cosi - np.sqrt(np.maximum(k, 0)))[:, None] * m


def trace_to_display(ab, n, d_front, glass_t, glass_n, plane_n, plane_d):
    """Trace rays leaving the camera centre with direction (a, b, 1).

    The mirror's front surface is n.p = d_front, the silver n.p = d_front + glass_t.
    Returns (points where the ray meets the display plane plane_n.p = plane_d,
    points where the ray enters the front surface).
    """
    r = np.concatenate([ab, np.ones((ab.shape[0], 1))], axis=1)
    r /= np.linalg.norm(r, axis=1, keepdims=True)
    s = d_front / (r @ n)
    hit_front = r * s[:, None]
    if glass_t > 0:
        nn = np.broadcast_to(n, r.shape)
        t_in = _refract(r, -nn, 1.0 / glass_n)
        s2 = glass_t / (t_in @ n)
        hit_back = hit_front + t_in * s2[:, None]
        refl = t_in - 2 * (t_in @ n)[:, None] * n[None, :]
        s3 = -glass_t / (refl @ n)
        hit_out = hit_back + refl * s3[:, None]
        out = _refract(refl, nn, glass_n)
        o = hit_out
    else:
        out = r - 2 * (r @ n)[:, None] * n[None, :]
        o = hit_front
    s4 = (plane_d - o @ plane_n) / (out @ plane_n)
    return o + out * s4[:, None], hit_front


def raytrace_points(p_cam, n, d_front, glass_t, glass_n, plane_n, plane_d, iters=12):
    """Directions (a, b, 1) under which the camera sees the camera-frame display points p_cam.

    Newton on the 2D direction, started from the thin mirror at the paraxial
    depth of the silver (d_front + t / n_glass). Returns (ab, front-surface hits).
    """
    d0 = d_front + (glass_t / glass_n if glass_t > 0 else 0.0)
    v = reflect_thin(p_cam, n, d0)
    ab = v[:, :2] / v[:, 2:3]
    # Work in a 2D frame on the display plane.
    e1 = np.cross(plane_n, [0.0, 0.0, 1.0])
    if np.linalg.norm(e1) < 1e-9:
        e1 = np.array([1.0, 0.0, 0.0])
    e1 /= np.linalg.norm(e1)
    e2 = np.cross(plane_n, e1)
    tgt = np.stack([p_cam @ e1, p_cam @ e2], axis=1)
    h = 1e-7
    for _ in range(iters):
        q, _ = trace_to_display(ab, n, d_front, glass_t, glass_n, plane_n, plane_d)
        g = np.stack([q @ e1, q @ e2], axis=1) - tgt
        if np.max(np.abs(g)) < 1e-13:
            break
        qa, _ = trace_to_display(ab + [h, 0], n, d_front, glass_t, glass_n, plane_n, plane_d)
        qb, _ = trace_to_display(ab + [0, h], n, d_front, glass_t, glass_n, plane_n, plane_d)
        ja = (np.stack([qa @ e1, qa @ e2], axis=1) - tgt - g) / h
        jb = (np.stack([qb @ e1, qb @ e2], axis=1) - tgt - g) / h
        det = ja[:, 0] * jb[:, 1] - jb[:, 0] * ja[:, 1]
        da = (jb[:, 1] * g[:, 0] - jb[:, 0] * g[:, 1]) / det
        db = (-ja[:, 1] * g[:, 0] + ja[:, 0] * g[:, 1]) / det
        ab = ab - np.stack([da, db], axis=1)
    _, front = trace_to_display(ab, n, d_front, glass_t, glass_n, plane_n, plane_d)
    return ab, front


# --------------------------------------------------------------------------
# Views.


def mirror_at(view, t_s, rig):
    """The mirror plane (normal, front distance) of a view at time t_s (seconds after row 0)."""
    n, d = np.array(view["n"]), view["d_front_m"]
    tr = rig["tremor"]
    if not tr["enabled"]:
        return n, d
    ph = view["tremor_phase"]
    hz = tr["hz"]
    ax = tr["deg"] * sum(math.sin(2 * math.pi * f * t_s + ph[i]) for i, f in enumerate(hz)) / len(hz)
    ay = tr["deg"] * sum(math.cos(2 * math.pi * f * t_s + ph[i + 3]) for i, f in enumerate(hz)) / len(hz)
    dd = tr["mm"] * 1e-3 * math.sin(2 * math.pi * hz[0] * t_s + ph[6])
    return tilt_normal(n, ax, ay), d + dd


def observe_view(view, rig, markers, rng, rolling=True):
    """Ray-trace one view. Returns (list of observed markers, info)."""
    lens = rig["lens"]
    disp = rig["display"]
    R = camera_R(rig)
    T = np.array(rig["camera"]["t_m"])
    plane_n = R.T @ np.array([0.0, 0.0, 1.0])  # display plane z = 0 in the camera frame
    plane_d = float(-T[2])  # e_z . (T + R p) = 0  <=>  (R^T e_z) . p = -T_z
    mir = rig["mirror"]
    ids = [m["id"] for m in markers]
    corners_px = np.array([m["corners_px"] for m in markers], dtype=float).reshape(-1, 2)
    X = display_px_to_m(corners_px, disp["width_m"], disp["height_m"], disp["pixel_width"], disp["pixel_height"])
    p_cam = (X - T) @ R  # R^T (X - T), row-wise

    rs = rig["rolling_shutter"]
    line_s = rs["line_ns"] * 1e-9 if (rs["enabled"] and rolling) else 0.0
    # Row 0 time; the iteration below moves each point to its own row's time.
    t_row = np.zeros(len(p_cam))
    uv = None
    for _ in range(4 if line_s > 0 else 1):
        uv_new = np.zeros((len(p_cam), 2))
        front_all = np.zeros((len(p_cam), 3))
        # Group by time: evaluate per point (tremor is per row).
        if line_s > 0 or rig["tremor"]["enabled"]:
            for i in range(len(p_cam)):
                n, d = mirror_at(view, t_row[i], rig)
                ab, fr = raytrace_points(p_cam[i:i + 1], n, d, mir["thickness_m"], mir["index"], plane_n, plane_d)
                uv_new[i] = project_brown(np.concatenate([ab, [[1.0]]], axis=1), lens)[0]
                front_all[i] = fr[0]
        else:
            n, d = mirror_at(view, 0.0, rig)
            ab, fr = raytrace_points(p_cam, n, d, mir["thickness_m"], mir["index"], plane_n, plane_d)
            uv_new = project_brown(np.concatenate([ab, np.ones((len(ab), 1))], axis=1), lens)
            front_all = fr
        uv = uv_new
        if line_s > 0:
            t_row = np.clip(uv[:, 1], 0, lens["height"]) * line_s
    # Visibility: in front, inside the mirror's aperture, inside the picture.
    n0, d0 = np.array(view["n"]), view["d_front_m"]
    centre = np.array(view["centre_m"])
    ex = np.cross([0.0, 1.0, 0.0], n0)
    ex /= np.linalg.norm(ex)
    ey = np.cross(n0, ex)
    rel = front_all - centre
    inside = (np.abs(rel @ ex) <= mir["half_w_m"]) & (np.abs(rel @ ey) <= mir["half_h_m"])
    if mir["aperture"] == "round":
        inside = np.hypot(rel @ ex, rel @ ey) <= mir["half_w_m"]
    in_img = (uv[:, 0] >= 0) & (uv[:, 0] < lens["width"]) & (uv[:, 1] >= 0) & (uv[:, 1] < lens["height"])
    ok = (inside & in_img & np.isfinite(uv).all(axis=1)).reshape(-1, 4).all(axis=1)
    noisy = uv + rng.normal(0.0, rig["noise_px"], uv.shape)
    out = []
    min_cell = math.inf
    for k, mid in enumerate(ids):
        if not ok[k] or rng.random() < rig["miss_prob"]:
            continue
        c = noisy[4 * k:4 * k + 4]
        side = np.mean(np.linalg.norm(uv[4 * k:4 * k + 4] - np.roll(uv[4 * k:4 * k + 4], 1, axis=0), axis=1))
        min_cell = min(min_cell, side / rig["pattern"]["cells"])
        out.append({"id": mid, "corners_px": [[round(float(a), 4), round(float(b), 4)] for a, b in c]})
    info = {"min_cell_px": None if not out else round(min_cell, 2), "uv_clean": uv, "ok": ok}
    return out, info


def guided_views(rig, rng, tilt_deg=12.0, near_m=0.22, far_m=0.32, jitter_deg=2.0):
    """The guided sequence: square, then top toward / away, left, right and the
    four diagonals, at a near and a far distance. Tilt = real mirror tilt (the
    virtual screen tilts twice as much)."""
    dirs = [(0, 0), (1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)]
    views = []
    for dist in (near_m, far_m):
        for sx, sy in dirs:
            if (sx, sy) == (0, 0) and dist == far_m:
                continue
            k = 0.7071 if sx and sy else 1.0
            ax = sx * tilt_deg * k + rng.normal(0, jitter_deg * 0.3)
            ay = sy * tilt_deg * k + rng.normal(0, jitter_deg * 0.3)
            # Square = the normal along the optical axis, mirror centred a bit
            # below it (people aim at the screen, which is below the camera).
            n = tilt_normal(np.array([0.0, 0.0, 1.0]), ax, ay)
            centre = np.array([rng.normal(0, 0.01), -0.03 + rng.normal(0, 0.01), dist * (1 + rng.normal(0, 0.03))])
            d = float(n @ centre)
            views.append({"n": n.tolist(), "d_front_m": d, "centre_m": centre.tolist(),
                          "mirror_tilt_deg": [ax, ay],
                          "tremor_phase": rng.uniform(0, 2 * math.pi, 7).tolist()})
    return views


def virtual_tilt_deg(view, rig):
    """Angle of the virtual (reflected) screen's normal from the camera axis."""
    R = camera_R(rig)
    nd = R.T @ np.array([0.0, 0.0, 1.0])
    n = np.array(view["n"])
    nv = nd - 2 * (nd @ n) * n
    return math.degrees(math.acos(max(-1.0, min(1.0, float(-nv[2])))))


def simulate(rig, seed=1, tilt_deg=12.0, near_m=0.22, far_m=0.32, min_markers=6, setup="hand-mirror"):
    rng = np.random.default_rng(seed)
    markers = pattern_markers(rig)
    disp = rig["display"]
    reported = {"width_m": round(disp["width_m"] * (1 + rig["panel_error"]), 4),
                "height_m": round(disp["height_m"] * (1 + rig["panel_error"]), 4)}
    lens = rig["lens"]
    views_out, truth_views = [], []
    t0 = 1_000_000_000_000
    for j, v in enumerate(guided_views(rig, rng, tilt_deg, near_m, far_m)):
        obs, info = observe_view(v, rig, markers, rng)
        if len(obs) < min_markers:
            continue
        idx = len(views_out)
        views_out.append({"index": idx, "capture_ns": t0 + j * 400_000_000, "mode": stream_mode(rig),
                          "markers": obs})
        mir = rig["mirror"]
        # Rolling-shutter + tremor motion: corners against a still mirror at row 0.
        still = copy.deepcopy(rig)
        still["tremor"]["enabled"] = False
        _, info0 = observe_view(v, still, markers, np.random.default_rng(0), rolling=False)
        both = info["ok"] & info0["ok"]
        both4 = np.repeat(both, 4)
        motion = float(np.max(np.linalg.norm(info["uv_clean"][both4] - info0["uv_clean"][both4], axis=1))) \
            if both.any() else 0.0
        truth_views.append({"index": idx, "n": [round(x, 9) for x in v["n"]],
                            "front_d_m": round(v["d_front_m"], 9),
                            "silver_d_m": round(v["d_front_m"] + mir["thickness_m"], 9),
                            "paraxial_d_m": round(v["d_front_m"] + mir["thickness_m"] / mir["index"], 9),
                            "mirror_tilt_deg": [round(a, 3) for a in v["mirror_tilt_deg"]],
                            "virtual_tilt_deg": round(virtual_tilt_deg(v, rig), 3),
                            "min_cell_px": info["min_cell_px"],
                            "motion_px": round(motion, 3)})
    R = camera_R(rig)
    doc = {
        "format": FORMAT,
        "version": VERSION,
        "synthetic": True,
        "generator": "tools/tracking_rig/mirror_sim.py seed=%d" % seed,
        "camera_key": "sim:mirror-webcam",
        "screen": "SIM-0000-MIRROR",
        "setup": setup,
        "display": {"pixel_width": disp["pixel_width"], "pixel_height": disp["pixel_height"],
                    "width_m": reported["width_m"], "height_m": reported["height_m"], "size_source": "reported"},
        "stream": {"width": lens["width"], "height": lens["height"], "crop": None, "mode": stream_mode(rig),
                   "line_ns": rig["rolling_shutter"]["line_ns"] if rig["rolling_shutter"]["enabled"] else None,
                   "focus": "locked", "auto_framing": "off"},
        "conditions": {"mirror": "glass", "ruler_check": None},
        "pattern": {"cells": rig["pattern"]["cells"], "markers": markers},
        "views": views_out,
        "truth": {
            "note": "simulation truth; a solver must not read this block",
            "camera_pose": {"t_m": rig["camera"]["t_m"], "q": [round(x, 12) for x in quat_from_matrix(R)]},
            "intrinsics": {"model": "brown5", "fx": lens["fx"], "fy": lens["fy"], "cx": lens["cx"], "cy": lens["cy"],
                           "k": lens["k"], "p": lens["p"]},
            "display": {"width_m": disp["width_m"], "height_m": disp["height_m"]},
            "glass": {"thickness_m": rig["mirror"]["thickness_m"], "index": rig["mirror"]["index"]},
            "noise_px": rig["noise_px"],
            "rolling_shutter": copy.deepcopy(rig["rolling_shutter"]),
            "tremor": copy.deepcopy(rig["tremor"]),
            "views": truth_views,
        },
    }
    return doc


def stream_mode(rig):
    return "%dx%d" % (rig["lens"]["width"], rig["lens"]["height"])


# --------------------------------------------------------------------------
# File format: validate, write, read.


class FormatError(ValueError):
    pass


def _req(obj, key, types, where):
    if key not in obj:
        raise FormatError("%s: missing '%s'" % (where, key))
    if not isinstance(obj[key], types):
        raise FormatError("%s: '%s' has the wrong type" % (where, key))
    return obj[key]


def _num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool) and math.isfinite(x)


def _pt(p):
    return isinstance(p, list) and len(p) == 2 and all(_num(c) for c in p)


def validate(doc):
    """The rules of the spec's observation file. Raises FormatError."""
    if doc.get("format") != FORMAT:
        raise FormatError("format must be '%s'" % FORMAT)
    if doc.get("version") != VERSION:
        raise FormatError("unknown version %r" % doc.get("version"))
    for k in ("camera_key", "screen"):
        _req(doc, k, str, "root")
    if doc.get("setup") not in ("hand-mirror", "wall-mirror"):
        raise FormatError("setup must be hand-mirror or wall-mirror")
    d = _req(doc, "display", dict, "root")
    for k in ("pixel_width", "pixel_height"):
        if not isinstance(d.get(k), int) or d[k] <= 0:
            raise FormatError("display.%s must be a positive integer" % k)
    for k in ("width_m", "height_m"):
        if not _num(d.get(k)) or d[k] <= 0:
            raise FormatError("display.%s must be a positive number" % k)
    if d.get("size_source") not in ("reported", "ruler"):
        raise FormatError("display.size_source must be reported or ruler")
    s = _req(doc, "stream", dict, "root")
    for k in ("width", "height"):
        if not isinstance(s.get(k), int) or s[k] <= 0:
            raise FormatError("stream.%s must be a positive integer" % k)
    _req(s, "mode", str, "stream")
    if s.get("crop") is not None and not (isinstance(s["crop"], list) and len(s["crop"]) == 4
                                          and all(isinstance(c, int) for c in s["crop"])):
        raise FormatError("stream.crop must be null or [x, y, w, h] integers")
    if s.get("line_ns") is not None and not _num(s["line_ns"]):
        raise FormatError("stream.line_ns must be null or a number")
    if s.get("focus") not in ("locked", "fixed", "auto", "unknown"):
        raise FormatError("stream.focus must be locked, fixed, auto or unknown")
    if s.get("auto_framing") not in ("off", "on", "unknown"):
        raise FormatError("stream.auto_framing must be off, on or unknown")
    c = _req(doc, "conditions", dict, "root")
    if c.get("mirror") not in ("glass", "acrylic", "unknown"):
        raise FormatError("conditions.mirror must be glass, acrylic or unknown")
    rc = c.get("ruler_check")
    if rc is not None:
        if not isinstance(rc, dict) or not isinstance(rc.get("marker_id"), int) or not _num(rc.get("expected_mm")):
            raise FormatError("conditions.ruler_check must be null or {marker_id, expected_mm, measured_mm}")
        if rc.get("measured_mm") is not None and not _num(rc["measured_mm"]):
            raise FormatError("conditions.ruler_check.measured_mm must be null or a number")
    p = _req(doc, "pattern", dict, "root")
    if not isinstance(p.get("cells"), int) or p["cells"] < 3:
        raise FormatError("pattern.cells must be an integer >= 3")
    known = {}
    for m in _req(p, "markers", list, "pattern"):
        if not isinstance(m.get("id"), int) or m["id"] in known:
            raise FormatError("pattern marker ids must be unique integers")
        cs = m.get("corners_px")
        if not (isinstance(cs, list) and len(cs) == 4 and all(_pt(q) for q in cs)):
            raise FormatError("pattern marker %r: corners_px must be four [x, y]" % m.get("id"))
        a = np.array(cs)
        area = 0.5 * np.sum(a[:, 0] * np.roll(a[:, 1], -1) - np.roll(a[:, 0], -1) * a[:, 1])
        if area <= 0:
            raise FormatError("pattern marker %d: corners must run TL, TR, BR, BL (clockwise on the screen)" % m["id"])
        known[m["id"]] = cs
    views = _req(doc, "views", list, "root")
    seen = set()
    for v in views:
        if not isinstance(v.get("index"), int) or v["index"] in seen:
            raise FormatError("view indices must be unique integers")
        seen.add(v["index"])
        if v.get("capture_ns") is not None and not isinstance(v["capture_ns"], int):
            raise FormatError("view %d: capture_ns must be an integer or null" % v["index"])
        if v.get("mode") != s["mode"]:
            raise FormatError("view %d: mode %r differs from the stream's %r" % (v["index"], v.get("mode"), s["mode"]))
        mids = set()
        for m in _req(v, "markers", list, "view %d" % v["index"]):
            if m.get("id") not in known or m["id"] in mids:
                raise FormatError("view %d: unknown or repeated marker id %r" % (v["index"], m.get("id")))
            mids.add(m["id"])
            cs = m.get("corners_px")
            if not (isinstance(cs, list) and len(cs) == 4 and all(_pt(q) for q in cs)):
                raise FormatError("view %d marker %d: corners_px must be four [u, v]" % (v["index"], m["id"]))
    return True


def write_file(doc, path):
    validate(doc)
    with open(path, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")


def read_file(path):
    with open(path) as f:
        doc = json.load(f)
    validate(doc)
    return doc


def signed_area(c):
    a = np.asarray(c, dtype=float)
    return 0.5 * float(np.sum(a[:, 0] * np.roll(a[:, 1], -1) - np.roll(a[:, 0], -1) * a[:, 1]))


# --------------------------------------------------------------------------
# Glass report: how far is thick glass from the best thin plane?


def fit_thin_plane(rig, view, markers):
    """Best thin plane (n, d) for a view's ray-traced corners, pose and lens known.

    Gauss-Newton over (two normal angles, d) on the pixel residual, from the
    paraxial plane. Returns (rms px, max px, d_fit - d_front).
    """
    still = copy.deepcopy(rig)
    still["tremor"]["enabled"] = False
    still["rolling_shutter"]["enabled"] = False
    still["noise_px"] = 0.0
    still["miss_prob"] = 0.0
    obs, info = observe_view(view, still, markers, np.random.default_rng(0), rolling=False)
    ok4 = np.repeat(info["ok"], 4)
    target = info["uv_clean"][ok4]
    if len(target) < 12:
        return None
    lens = rig["lens"]
    R = camera_R(rig)
    T = np.array(rig["camera"]["t_m"])
    disp = rig["display"]
    cp = np.array([m["corners_px"] for m in markers], dtype=float).reshape(-1, 2)[ok4]
    X = display_px_to_m(cp, disp["width_m"], disp["height_m"], disp["pixel_width"], disp["pixel_height"])
    p_cam = (X - T) @ R
    n0 = np.array(view["n"])
    e1 = np.cross([0.0, 1.0, 0.0], n0)
    e1 /= np.linalg.norm(e1)
    e2 = np.cross(n0, e1)

    def model(x):
        n = n0 + x[0] * e1 + x[1] * e2
        n /= np.linalg.norm(n)
        v = reflect_thin(p_cam, n, x[2])
        return project_brown(v, lens).ravel()

    m = rig["mirror"]
    x = np.array([0.0, 0.0, view["d_front_m"] + m["thickness_m"] / m["index"]])
    for _ in range(20):
        r = model(x) - target.ravel()
        J = np.zeros((len(r), 3))
        for k, h in enumerate((1e-7, 1e-7, 1e-8)):
            dx = np.zeros(3)
            dx[k] = h
            J[:, k] = (model(x + dx) - target.ravel() - r) / h
        step = np.linalg.lstsq(J, -r, rcond=None)[0]
        x = x + step
        if np.max(np.abs(step)) < 1e-12:
            break
    res = (model(x) - target.ravel()).reshape(-1, 2)
    e = np.linalg.norm(res, axis=1)
    return float(np.sqrt(np.mean(e * e))), float(np.max(e)), x[2] - view["d_front_m"], int(len(target) // 4), ok4


def glass_report(rig, seed=1, tilt_deg=12.0, near_m=0.22, far_m=0.32):
    """Per guided view: the largest angle of incidence on the mirror among the
    visible corners, and how well the best thin plane explains thick glass."""
    markers = pattern_markers(rig)
    m = rig["mirror"]
    R = camera_R(rig)
    T = np.array(rig["camera"]["t_m"])
    d = rig["display"]
    cp = np.array([mk["corners_px"] for mk in markers], dtype=float).reshape(-1, 2)
    p_cam = (display_px_to_m(cp, d["width_m"], d["height_m"], d["pixel_width"], d["pixel_height"]) - T) @ R
    print("glass %.1f mm, n = %.2f: best thin plane per guided view (pose and lens known, no noise)"
          % (m["thickness_m"] * 1e3, m["index"]))
    print("paraxial depth of the silver: %.3f mm behind the front" % (m["thickness_m"] / m["index"] * 1e3))
    print("  view  max_incidence_deg  markers  rms_px  max_px  plane_behind_front_mm")
    for j, v in enumerate(guided_views(rig, np.random.default_rng(seed), tilt_deg, near_m, far_m)):
        r = fit_thin_plane(rig, v, markers)
        if r is None:
            continue
        n = np.array(v["n"])
        ab, _ = raytrace_points(p_cam, n, v["d_front_m"], m["thickness_m"], m["index"], R.T @ np.array([0, 0, 1.0]),
                                float(-T[2]))
        rays = np.concatenate([ab, np.ones((len(ab), 1))], axis=1)
        rays /= np.linalg.norm(rays, axis=1, keepdims=True)
        inc = np.degrees(np.arccos(np.clip(rays @ n, -1, 1)))
        print("  %4d  %17.1f  %7d  %6.3f  %6.3f  %8.3f" % (j, float(np.max(inc[r[4]])), r[3], r[0], r[1], r[2] * 1e3))


# --------------------------------------------------------------------------
# Self-test.


def self_test():
    failures = []

    def check(name, cond, detail=""):
        print("  %-62s %s%s" % (name, "ok" if cond else "FAIL", ("  " + detail) if detail else ""))
        if not cond:
            failures.append(name)

    print("mirror_sim self-test")
    rng = np.random.default_rng(3)

    # 1. The reflection map has determinant -1 (the picture is mirrored once).
    n = tilt_normal(np.array([0.0, 0.0, 1.0]), 11.0, -7.0)
    Mref = np.eye(3) - 2 * np.outer(n, n)
    check("A4: reflection determinant is -1", abs(np.linalg.det(Mref) + 1) < 1e-12)
    p = rng.normal(0, 0.2, (5, 3))
    pp = reflect_thin(reflect_thin(p, n, 0.3), n, 0.3)
    check("A4: reflecting twice is the identity", np.max(np.abs(pp - p)) < 1e-12)
    onplane = np.array([[0.0, 0.0, 0.0]]) + 0.3 * n
    check("A4: a point on the mirror is its own image", np.max(np.abs(reflect_thin(onplane, n, 0.3) - onplane)) < 1e-12)

    # 2. Canonical case: R = I, camera above the panel, mirror square on.
    rig = default_rig()
    rig["camera"] = {"t_m": [0.0, 0.10, 0.0], "pitch_deg": 0.0, "yaw_deg": 0.0, "roll_deg": 0.0}
    rig["lens"].update({"k": [0, 0, 0], "p": [0, 0], "fy": rig["lens"]["fx"]})
    f, cx, cy = rig["lens"]["fx"], rig["lens"]["cx"], rig["lens"]["cy"]
    nsq = np.array([0.0, 0.0, 1.0])
    Xd = np.array([[0.05, 0.13, 0.0], [-0.05, 0.13, 0.0], [0.05, 0.07, 0.0]])  # right/up, left/up, right/below camera
    pc = Xd - np.array([0.0, 0.10, 0.0])
    uv = project_radial2(reflect_thin(pc, nsq, 0.25), f, cx, cy)
    check("A4 sign: display +X lands LEFT of cx in the raw picture", uv[0, 0] < cx and uv[1, 0] > cx,
          "u(+X)=%.1f u(-X)=%.1f cx=%.1f" % (uv[0, 0], uv[1, 0], cx))
    check("A4 sign: display above the camera lands ABOVE cy", uv[0, 1] < cy and uv[2, 1] > cy,
          "v(above)=%.1f v(below)=%.1f cy=%.1f" % (uv[0, 1], uv[2, 1], cy))

    # 3. The provider's pixel -> direction gives the direction to the virtual point.
    vp = reflect_thin(pc, nsq, 0.25)
    dirs = pixel_to_direction(uv, f, cx, cy)
    want = vp / np.linalg.norm(vp, axis=1, keepdims=True)
    check("A4 sign: provider direction of the pixel = direction to the image",
          np.max(np.abs(dirs - want)) < 1e-12)

    # 4. Winding: every marker of a mirror view runs the other way from the pattern.
    rig = default_rig()
    doc = simulate(rig, seed=11)
    areas = [signed_area(m["corners_px"]) for v in doc["views"] for m in v["markers"]]
    check("A4 winding: every mirror-view marker has negative area (%d markers)" % len(areas),
          len(areas) > 0 and all(a < 0 for a in areas))
    # A direct view (camera looking at the screen, no mirror) keeps the winding.
    R = rot_y(180.0)  # camera turned to face the screen
    T = np.array([0.0, 0.0, 0.45])
    mk = pattern_markers(rig)
    cp = np.array([m["corners_px"] for m in mk], dtype=float).reshape(-1, 2)
    d = rig["display"]
    X = display_px_to_m(cp, d["width_m"], d["height_m"], d["pixel_width"], d["pixel_height"])
    uvd = project_radial2((X - T) @ R, 985.0, 640.0, 360.0).reshape(-1, 4, 2)
    check("A4 winding: a direct (unmirrored) view has positive area", all(signed_area(c) > 0 for c in uvd))

    # 5. The ray tracer with no glass equals the thin mirror of A4.
    rig = default_rig()
    rig["mirror"]["thickness_m"] = 0.0
    rig["tremor"]["enabled"] = False
    rig["rolling_shutter"]["enabled"] = False
    rig["noise_px"] = 0.0
    rig["miss_prob"] = 0.0
    rig["lens"].update({"k": [0, 0, 0], "p": [0, 0], "fy": rig["lens"]["fx"]})
    v = guided_views(rig, np.random.default_rng(5))[3]
    _, info = observe_view(v, rig, mk, np.random.default_rng(0))
    Rc = camera_R(rig)
    Tc = np.array(rig["camera"]["t_m"])
    p_cam = (X - Tc) @ Rc
    thin = project_radial2(reflect_thin(p_cam, np.array(v["n"]), v["d_front_m"]), rig["lens"]["fx"],
                           rig["lens"]["cx"], rig["lens"]["cy"])
    ok4 = np.repeat(info["ok"], 4)
    err = np.max(np.abs(info["uv_clean"][ok4] - thin[ok4])) if ok4.any() else math.inf
    check("ray trace, zero glass = A4 thin mirror", err < 1e-6, "max %.2e px" % err)

    # 6. Thick glass at normal incidence = thin plane at the paraxial depth.
    rig2 = copy.deepcopy(rig)
    rig2["mirror"]["thickness_m"] = 0.004
    v0 = {"n": [0.0, 0.0, 1.0], "d_front_m": 0.25, "centre_m": [0.0, -0.03, 0.25], "tremor_phase": [0.0] * 7}
    ab, _ = raytrace_points(np.array([[0.0, 0.0, 0.0]]), np.array([0.0, 0.0, 1.0]), 0.25, 0.004, 1.52,
                            np.array([0.0, 0.0, 1.0]), 0.0)
    check("ray trace: on-axis ray returns on itself", np.max(np.abs(ab)) < 1e-12)
    r = fit_thin_plane(rig2, v0, mk)
    check("ray trace: thick glass ~ thin plane near normal incidence",
          r is not None and r[1] < 0.5 and abs(r[2] - 0.004 / 1.52) < 0.0006,
          "rms %.3f px, plane %.2f mm behind the front" % (r[0], r[2] * 1e3) if r else "no fit")

    # 7. Rolling shutter with no tremor moves nothing (the mirror is still).
    rig3 = copy.deepcopy(rig)
    rig3["rolling_shutter"]["enabled"] = True
    _, info3 = observe_view(v, rig3, mk, np.random.default_rng(0))
    check("rolling shutter on a still mirror changes nothing",
          np.nanmax(np.abs(info3["uv_clean"] - info["uv_clean"])) < 1e-9)

    # 8. Partial views, panel error, determinism.
    rig = default_rig()
    rig["panel_error"] = 0.012
    a = simulate(rig, seed=21)
    b = simulate(rig, seed=21)
    check("same seed, same file", json.dumps(a, sort_keys=True) == json.dumps(b, sort_keys=True))
    total = len(a["pattern"]["markers"])
    counts = [len(v["markers"]) for v in a["views"]]
    check("partial views: some views see only part of the pattern",
          len(counts) >= 8 and min(counts) < total, "markers/view %s of %d" % (counts, total))
    check("wrong panel size: reported != true",
          abs(a["display"]["width_m"] / a["truth"]["display"]["width_m"] - 1.012) < 1e-3)
    check("tremor + rolling shutter: corners move", max(t["motion_px"] for t in a["truth"]["views"]) > 0.05,
          "max motion %.2f px" % max(t["motion_px"] for t in a["truth"]["views"]))

    # 9. File round trip and validation.
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "obs.json")
        write_file(a, path)
        back = read_file(path)
        check("file round trip", json.dumps(back, sort_keys=True) == json.dumps(a, sort_keys=True))
    bad = copy.deepcopy(a)
    bad["views"][0]["mode"] = "640x480"
    try:
        validate(bad)
        check("validation refuses a view in another stream mode", False)
    except FormatError:
        check("validation refuses a view in another stream mode", True)
    bad = copy.deepcopy(a)
    bad["pattern"]["markers"][0]["corners_px"].reverse()
    try:
        validate(bad)
        check("validation refuses a pattern marker wound the wrong way", False)
    except FormatError:
        check("validation refuses a pattern marker wound the wrong way", True)

    print("%s: %d check(s) failed" % ("FAIL" if failures else "PASS", len(failures)) if failures
          else "PASS: all checks")
    return 0 if not failures else 1


# --------------------------------------------------------------------------


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", help="write the observation file here")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--noise-px", type=float, help="corner noise, pixels (default 0.15)")
    ap.add_argument("--panel-error", type=float, default=0.0, help="reported panel size / true - 1")
    ap.add_argument("--tilt-deg", type=float, default=12.0, help="real mirror tilt asked for (virtual = 2x)")
    ap.add_argument("--near-m", type=float, default=0.22)
    ap.add_argument("--far-m", type=float, default=0.32)
    ap.add_argument("--glass-mm", type=float, help="glass thickness (default 3)")
    ap.add_argument("--no-tremor", action="store_true")
    ap.add_argument("--global-shutter", action="store_true")
    ap.add_argument("--wall-mirror", action="store_true", help="label the set wall-mirror (no tremor)")
    ap.add_argument("--glass-report", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)

    if args.self_test:
        return self_test()
    rig = default_rig()
    if args.noise_px is not None:
        rig["noise_px"] = args.noise_px
    if args.glass_mm is not None:
        rig["mirror"]["thickness_m"] = args.glass_mm * 1e-3
    rig["panel_error"] = args.panel_error
    if args.no_tremor or args.wall_mirror:
        rig["tremor"]["enabled"] = False
    if args.global_shutter:
        rig["rolling_shutter"]["enabled"] = False
    if args.glass_report:
        glass_report(rig)
        return 0
    if not args.out:
        ap.error("--out is required (or --self-test / --glass-report)")
    doc = simulate(rig, seed=args.seed, tilt_deg=args.tilt_deg, near_m=args.near_m, far_m=args.far_m,
                   setup="wall-mirror" if args.wall_mirror else "hand-mirror")
    write_file(doc, args.out)
    tv = doc["truth"]["views"]
    print("%s: %d views, markers/view %s" % (args.out, len(doc["views"]), [len(v["markers"]) for v in doc["views"]]))
    print("  virtual tilt deg: %s" % [t["virtual_tilt_deg"] for t in tv])
    print("  smallest cell px: %s" % min((t["min_cell_px"] for t in tv if t["min_cell_px"]), default=None))
    print("  max rolling-shutter/tremor motion px: %.2f" % max((t["motion_px"] for t in tv), default=0.0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
