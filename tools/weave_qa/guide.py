#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA live guide: a short strip over the QA app, the two lens views under the bars, spoken cues.

Live mode (live.py --guide, or weave_qa.py --live N --guide) shows, while the camera is moved by hand:
  - TOP STRIP, in the free band between the two top markers (no markers, no rows there):
      a coverage GRID (across: left/right in 2 cm cells; down: distance in 5 cm rows, the screen
      side on top, the target distance boxed) with the camera's dot; the weave state; the left and
      right crosstalk in big numbers, each with a bar against the limit; distance and height; the
      worst so far; how much of the target band is read; the last spoken cue.
  - LENS VIEWS, in the free band between the two bottom markers: per lens, the camera picture with
      every marker position painted over (projected through the screen position the analysis found;
      blurred beyond reading when the screen is not found, so the camera never sees a second set of
      markers), and beside it the four rows straightened: exactly the pixels the analysis reads.
      Nothing is drawn over either picture, and nothing covers the pattern's rows.
  - SPOKEN CUES (Windows speech): closer / back a bit, tracking lost, reflection, go left / go
      right (the target band still has unread cells there), target done, can't see the screen.
  - PASSES (--guide-pass): "width" (the default above: across x distance); "height": the grid is
      across x height (5 cm rows, top = higher), cues "now higher" / "now lower" until every height
      row has readings ("height done"), and the distance is held at the target; "lag": no coverage
      cues, the operator makes quick sideways moves and holds still, cued "quick move" / "hold",
      until LAG_STOPS stops are recorded ("lag test done") -- what measure.lag needs.
Both windows are click-through, never take focus and stay on top. They cover only the two free
bands, so the analysis reads the same pixels with or without them.

The logic (Guide) and the drawing (render_strip, render_lens_views) are plain functions, tested in
scripts/tests/test_weave_qa.py; the windows (Overlay) and speech (Speaker) are Windows-only.
"""
import copy
import ctypes
import os
import queue
import subprocess
import threading

import cv2
import numpy as np

import pattern as gp

# ------------------------------------------------------------------ the logic
STATE_WORD = {"ok": "3D OK", "high": "HIGH XTALK", "flat": "2D - LOST", "swapped": "SWAPPED",
              "unread": "NOT READ", "noscreen": "NO SCREEN"}
SEV = ["ok", "high", "flat", "swapped"]           # a grid cell keeps the worst state read in it


def state_key(L, R, limit):
    """Same rule as live.state_of, as a key."""
    if L is None or R is None:
        vals = [v for v in (L, R) if v is not None]
        return "flat" if vals and vals[0] > 200 else "unread"
    if min(L, R) > 200:
        return "swapped"
    if min(L, R) < 30 and max(L, R) > 200:
        return "flat"
    return "ok" if max(L, R) <= limit else "high"


class Guide:
    """Coverage, worst reading and spoken cues from the live windows (call tick() ~4 times a second).

    target_mm/tol_mm: the distance to sweep at (camera to screen plane) and how far off it may be.
    half_width_mm/col_mm: the grid's left-right span and cell width; row_mm/n_rows: the distance rows,
    centred on the target. rows: 'target' (cues only push to fill the target rows) or 'all'."""
    CUE_GAP_S = 1.6               # at least this between any two cues
    REPEAT_S = {"closer": 3.0, "back a bit": 3.0, "tracking lost": 4.0, "reflection": 6.0,
                "go left": 6.0, "go right": 6.0, "now closer": 6.0, "now further": 6.0,
                "now higher": 6.0, "now lower": 6.0, "sweep across": 6.0,
                "quick move": 1.5, "hold": 2.5,
                "can't see the screen": 5.0, "target done": 1e9, "all done": 1e9, "height done": 1e9,
                "lag test done": 1e9,
                "good position": 4.0, "higher": 3.0, "lower": 3.0, "too dark": 5.0, "not readable": 5.0}
    LAG_STOPS = 12                # stops the lag pass asks for
    HEIGHT_ROW_CELLS = 3          # cells a height row needs read to count as done
    MOVE_MM_S, STILL_MM_S = 120.0, 30.0
    # position pass: how far off centre still counts as good. 60 mm high or low still reads 3D in both
    # lenses (the simulated camera at +48 mm does); 12-01's unreadable camera was 140 mm too low.
    POS_HEIGHT_MM, POS_SIDE_MM = 60.0, 50.0

    def __init__(self, target_mm=500.0, tol_mm=50.0, half_width_mm=200.0, col_mm=20.0, row_mm=50.0, n_rows=6,
                 limit=15.0, rows="target", pass_="width", height_mm=150.0):
        self.target, self.tol, self.limit, self.rows_mode = target_mm, tol_mm, limit, rows
        self.pass_ = pass_
        self.x0, self.col_mm, self.n_cols = -half_width_mm, col_mm, int(round(2 * half_width_mm / col_mm))
        self.row_mm, self.n_rows = row_mm, n_rows
        if pass_ == "height":                           # rows are heights, top row = highest
            self.n_rows = int(round(2 * height_mm / row_mm))
            self.y_top = height_mm
            self.z0 = target_mm - row_mm * n_rows / 2   # (only for the dot's distance clamp)
            self.target_rows = list(range(self.n_rows))
        else:
            self.z0 = target_mm - row_mm * n_rows / 2
            self.target_rows = [r for r in range(n_rows)
                                if self.z0 + r * row_mm >= target_mm - tol_mm - 1e-6
                                and self.z0 + (r + 1) * row_mm <= target_mm + tol_mm + 1e-6]
        self.stops = 0                                  # lag pass
        self._moving, self._still_since, self._move_since, self._prev = False, None, None, None
        self.grid = {}                                  # (col, row) -> state key
        self.worst = None                               # (value, lens, x_mm)
        self.cam = None
        self.state, self.L, self.R = "noscreen", None, None
        self.why = {}
        self.cue, self.cue_t, self.t = None, -1e9, 0.0
        self.last = {}                                  # cue -> time last said
        self.log = []                                   # [(t, cue)]
        self._off_since = self._flat_since = self._lost_since = None
        self._t_last_cov = -1e9
        self.t_start = None                             # first tick: no coverage cues for 3 s

    # grid helpers
    def cell(self, x, z, y=None):
        """Grid cell of a camera position: (column, row) or None. Rows are distance (width and lag
        passes) or height (height pass: y, top row highest)."""
        c = int(np.floor((x - self.x0) / self.col_mm))
        if self.pass_ == "height":
            if y is None:
                return None
            r = int(np.floor((self.y_top - y) / self.row_mm))
        else:
            r = int(np.floor((z - self.z0) / self.row_mm))
        return (c, r) if 0 <= c < self.n_cols and 0 <= r < self.n_rows else None

    def rows_done(self):
        """Height pass: rows with at least HEIGHT_ROW_CELLS cells read."""
        return [r for r in range(self.n_rows)
                if sum(1 for (c, rr) in self.grid if rr == r) >= self.HEIGHT_ROW_CELLS]

    def target_done(self):
        """(columns read at the target distance, columns): a column counts once ANY of its target rows
        is read, so one pass at the target distance can finish it (the box spans +-tol)."""
        return len(self._target_cols()), self.n_cols

    def _target_cols(self):
        return {c for (c, r) in self.grid if r in self.target_rows}

    def _say(self, t, cue):
        if t - self.cue_t < self.CUE_GAP_S or t - self.last.get(cue, -1e9) < self.REPEAT_S.get(cue, 4.0):
            return None
        self.cue, self.cue_t, self.last[cue] = cue, t, t
        self.log.append((round(t, 2), cue))
        return cue

    def tick(self, t, L, R, cam_mm, reflection=0.0, screen_seen=True, why=None):
        """One live window. cam_mm: camera centre (x, y, z) in mm or None; reflection: share of the
        last second's lens frames with a reflection on the black row; why: per lens, None or
        (reason, value) when L/R is None (live.window_now). -> the cue to say, or None."""
        self.t, self.L, self.R = t, L, R
        self.why = why or {}
        self.t_start = t if self.t_start is None else self.t_start
        self.cam = None if cam_mm is None else [float(v) for v in cam_mm]
        st = state_key(L, R, self.limit)
        if not screen_seen:
            st = "noscreen"
        self.state = st
        if st in ("ok", "high"):
            for lens, v in (("L", L), ("R", R)):
                if self.worst is None or v > self.worst[0]:
                    self.worst = (v, lens, None if self.cam is None else self.cam[0])
        if self.cam is not None and st in SEV:
            k = self.cell(self.cam[0], self.cam[2], self.cam[1])
            if k is not None:
                prev = self.grid.get(k)
                self.grid[k] = st if prev is None or SEV.index(st) > SEV.index(prev) else prev

        # cues, most urgent first
        self._lost_since = (self._lost_since if self._lost_since is not None else t) if st == "noscreen" else None
        if self._lost_since is not None and t - self._lost_since >= 0.6:
            return self._say(t, "can't see the screen")
        self._flat_since = (self._flat_since if self._flat_since is not None else t) if st == "flat" else None
        if self.pass_ == "position":           # its distance / height / side checks come before "tracking lost"
            return self._position_cue(t, st)
        if self._flat_since is not None and t - self._flat_since >= 0.3:
            return self._say(t, "tracking lost")
        if reflection >= 0.5 and st != "noscreen":
            return self._say(t, "reflection")
        if self.pass_ == "lag":
            return self._lag_cue(t)
        if self.cam is not None and (self.rows_mode == "target" or self.pass_ == "height"):
            off = self.cam[2] - self.target
            far = abs(off) > self.tol
            self._off_since = (self._off_since if self._off_since is not None else t) if far else None
            if self._off_since is not None and t - self._off_since >= 0.6:
                return self._say(t, "closer" if off > 0 else "back a bit")
        if self.cam is not None and t - self.cue_t >= 3.0 and t - self.t_start >= 3.0:
            return self._coverage_cue(t)
        return None

    def _position_cue(self, t, st):
        """Position pass: no sweep, just steer the camera to a spot where the run can read the screen.
        In order: distance, height, side, tracking, then readability; "good position" once both
        lenses read in 3D. Before 12-08 nothing said why a run read nothing (camera 14 cm too low,
        window glare darkening the panel): every check cost a 12 s run and a frame to look at."""
        if self.cam is None:
            return None
        x, y, z = self.cam
        if abs(z - self.target) > self.tol:
            return self._say(t, "closer" if z > self.target else "back a bit")
        if abs(y) > self.POS_HEIGHT_MM:
            return self._say(t, "higher" if y < 0 else "lower")
        if abs(x) > self.POS_SIDE_MM:
            return self._say(t, "go right" if x < 0 else "go left")
        if self._flat_since is not None:
            return self._say(t, "tracking lost")
        if st in ("ok", "high"):
            return self._say(t, "good position")
        whys = [w[0] for w in self.why.values() if w]
        if whys and all(w == "no clean read" for w in whys):
            return self._say(t, "too dark")
        return self._say(t, "not readable")

    def _lag_cue(self, t):
        """Quick moves and holds: a stop is a move faster than MOVE_MM_S followed by STILL_MM_S."""
        if self.cam is None:
            self._prev = None
            return None
        speed = None
        if self._prev is not None and t > self._prev[0]:
            speed = abs(self.cam[0] - self._prev[1]) / (t - self._prev[0])
        self._prev = (t, self.cam[0])
        if speed is None:
            return None
        if speed > self.MOVE_MM_S:
            self._moving, self._still_since = True, None
            self._move_since = self._move_since if self._move_since is not None else t
        elif speed < self.STILL_MM_S:
            if self._moving:                            # just stopped
                self.stops += 1
                self._moving = False
            self._move_since = None
            self._still_since = self._still_since if self._still_since is not None else t
        if self.stops >= self.LAG_STOPS:
            return self._say(t, "lag test done")
        if self._still_since is not None and t - self._still_since >= 1.0:
            return self._say(t, "quick move")
        if self._move_since is not None and t - self._move_since >= 1.2:
            return self._say(t, "hold")
        return None

    def _height_cue(self, t):
        done = self.rows_done()
        if len(done) >= self.n_rows:
            return self._say(t, "height done")
        here = self.cell(self.cam[0], self.cam[2], self.cam[1])
        r_here = here[1] if here else int(np.clip((self.y_top - self.cam[1]) // self.row_mm, 0, self.n_rows - 1))
        if r_here in done:
            todo = [r for r in range(self.n_rows) if r not in done]
            r = min(todo, key=lambda r: abs(r - r_here))
            return self._say(t, "now higher" if r < r_here else "now lower")
        return self._say(t, "sweep across")

    def _coverage_cue(self, t):
        if self.pass_ == "height":
            return self._height_cue(t)
        rows = self.target_rows
        done, total = self.target_done()
        if done >= total:
            if self.rows_mode == "target":
                return self._say(t, "target done")
            rows = [r for r in range(self.n_rows) if any((c, r) not in self.grid for c in range(self.n_cols))]
            if not rows:
                return self._say(t, "all done")
            here = self.cell(self.cam[0], self.cam[2], self.cam[1])
            r_here = here[1] if here else int(np.clip((self.cam[2] - self.z0) // self.row_mm, 0, self.n_rows - 1))
            if r_here not in rows:
                r = min(rows, key=lambda r: abs(r - r_here))
                return self._say(t, "now closer" if r < r_here else "now further")
        here = self.cell(self.cam[0], self.cam[2], self.cam[1])
        c_here = here[0] if here else int(np.clip((self.cam[0] - self.x0) // self.col_mm, 0, self.n_cols - 1))
        if self.rows_mode == "target":
            got = self._target_cols()
            todo = [c for c in range(self.n_cols) if c not in got]
        else:
            r_rows = [here[1]] if here else rows
            todo = [c for c in range(self.n_cols) if any((c, r) not in self.grid for r in r_rows)]
        if not todo:
            return None
        left = [c for c in todo if c < c_here]
        right = [c for c in todo if c > c_here]
        if left and not right:
            return self._say(t, "go left")
        if right and not left:
            return self._say(t, "go right")
        # gaps on both sides (e.g. after a pass that missed some columns): head for the nearest one.
        # Before 12-03 this said nothing, and a 60 s run read only 10 of the 20 target columns.
        read = self._target_cols() if self.rows_mode == "target" else self.grid
        if not read:                         # nothing read yet: let the operator start where they like
            return None
        near_l, near_r = c_here - max(left), min(right) - c_here
        return self._say(t, "go left" if near_l < near_r else "go right")

    def summary(self):
        done, total = self.target_done()
        counts = {k: sum(1 for v in self.grid.values() if v == k) for k in SEV}
        return {"pass": self.pass_, "stops": self.stops, "height_rows_done": len(self.rows_done()) if self.pass_ == "height" else None,
                "target_mm": self.target, "tol_mm": self.tol, "grid_cols": self.n_cols, "grid_rows": self.n_rows,
                "col_mm": self.col_mm, "row_mm": self.row_mm, "target_cells_read": done, "target_cells": total,
                "cells_by_state": counts, "worst": None if self.worst is None else
                {"pct": round(self.worst[0], 1), "lens": self.worst[1],
                 "x_mm": None if self.worst[2] is None else round(self.worst[2], 1)},
                "cues": self.log}


# ------------------------------------------------------------------ drawing
def _bgr(h):
    h = h.lstrip("#")
    return (int(h[4:6], 16), int(h[2:4], 16), int(h[0:2], 16))


COL = {"ok": _bgr("#0aac23"), "high": _bgr("#fbb315"), "flat": _bgr("#f18a59"), "swapped": _bgr("#dc3c3d"),
       "unread": _bgr("#9c9c9c"), "noscreen": _bgr("#666666"), "none": (60, 60, 64)}
FG, DIM, CUE = (225, 225, 225), (140, 140, 145), (120, 200, 240)
STRIP_W, STRIP_H = 760, 64          # layout units; drawn at any scale


def _put(img, s, org, sc, col, th, u):
    cv2.putText(img, s, (int(org[0] * u), int(org[1] * u)), cv2.FONT_HERSHEY_SIMPLEX, sc * u, col,
                max(1, int(round(th * u))), cv2.LINE_AA)


def _rect(img, p0, p1, col, u, fill=True):
    cv2.rectangle(img, (int(p0[0] * u), int(p0[1] * u)), (int(p1[0] * u), int(p1[1] * u)), col,
                  -1 if fill else max(1, int(round(u))))


def _xt(v):
    """Crosstalk as shown: below 0 is 0 (noise around a clean weave), never a minus sign."""
    return "--" if v is None else (f"{max(0.0, v):4.1f}%" if v < 100 else ">99%")


def render_strip(g, width_px, behind=False):
    """The top strip as a BGR image width_px wide (height from the layout)."""
    u = width_px / STRIP_W
    img = np.full((int(round(STRIP_H * u)), int(width_px), 3), (22, 22, 24), np.uint8)
    _rect(img, (0, 0), (STRIP_W - 1, STRIP_H - 1), (70, 70, 74), u, fill=False)
    # grid
    gx, gy = 30, 8
    cw, rh = 280 / g.n_cols, 48 / g.n_rows
    if getattr(g, "pass_", "width") != "height":        # the screen edge, above the nearest row
        cv2.line(img, (int(gx * u), int(4 * u)), (int((gx + 280) * u), int(4 * u)), (200, 200, 200), max(1, int(u)))
    for c in range(g.n_cols):
        for r in range(g.n_rows):
            _rect(img, (gx + c * cw + 1, gy + r * rh + 1), (gx + (c + 1) * cw - 1, gy + (r + 1) * rh - 1),
                  COL[g.grid.get((c, r), "none")], u)
    if g.target_rows:
        r0, r1 = min(g.target_rows), max(g.target_rows) + 1
        _rect(img, (gx - 2, gy + r0 * rh - 1), (gx + 281, gy + r1 * rh), (200, 150, 90), u, fill=False)
    hp = getattr(g, "pass_", "width") == "height"
    _put(img, "up" if hp else "near", (3, gy + 9), 0.3, DIM, 1, u)
    _put(img, "down" if hp else "far", (3 if hp else 6, gy + 48), 0.3, DIM, 1, u)
    if g.cam is not None:
        px = gx + (np.clip(g.cam[0], g.x0, -g.x0) - g.x0) / (-2 * g.x0) * 280
        if hp:
            span = g.n_rows * g.row_mm
            py = gy + (g.y_top - np.clip(g.cam[1], g.y_top - span, g.y_top)) / span * 48
        else:
            py = gy + (np.clip(g.cam[2], g.z0, g.z0 + g.n_rows * g.row_mm) - g.z0) / (g.n_rows * g.row_mm) * 48
        cv2.circle(img, (int(px * u), int(py * u)), int(4 * u), (255, 255, 255), -1, cv2.LINE_AA)
        cv2.circle(img, (int(px * u), int(py * u)), int(4 * u), (0, 0, 0), max(1, int(u / 2)), cv2.LINE_AA)
    # state + crosstalk
    rx = gx + 292
    _rect(img, (rx, 6), (rx + 112, 30), COL[g.state], u)
    _put(img, STATE_WORD[g.state], (rx + 5, 24), 0.45, (20, 20, 20), 1, u)
    bx = rx + 120
    for lens, v in (("L", g.L), ("R", g.R)):
        why = getattr(g, "why", {}).get(lens)
        one = why[1] if v is None and why else None           # one pattern only: shown, in grey, marked
        shown = v if v is not None else one
        c = DIM if v is None else COL["ok"] if v <= g.limit else COL["high"] if v < 200 else COL["flat"]
        _put(img, f"{lens} {_xt(shown)}", (bx, 27), 0.62, c, 2, u)
        if v is None and why:
            _put(img, why[0], (bx + 16, 40), 0.32, DIM, 1, u)
        b0, b1 = bx + 100, bx + 150
        _rect(img, (b0, 13), (b1, 23), (50, 50, 54), u)
        if shown is not None:
            _rect(img, (b0, 13), (b0 + min(max(0.0, shown), 2 * g.limit) / (2 * g.limit) * (b1 - b0), 23), c, u)
        cv2.line(img, (int((b0 + b1) / 2 * u), int(9 * u)), (int((b0 + b1) / 2 * u), int(27 * u)), (230, 230, 230),
                 max(1, int(u / 2)))
        bx += 160
    # distance + height, worst, target, cue
    if g.cam is not None:
        dc = FG if abs(g.cam[2] - g.target) <= g.tol else COL["high"]
        _put(img, f"{g.cam[2] / 10:3.0f} cm {g.cam[1] / 10:+.0f} up", (rx, 54), 0.45, dc, 1, u)
    w = g.worst
    _put(img, f"worst {w[0]:4.1f}% {w[1]}" if w else "worst --", (rx + 120, 54), 0.42, DIM, 1, u)
    ps = getattr(g, "pass_", "width")
    if ps == "lag":
        _put(img, f"stops {g.stops}/{g.LAG_STOPS}", (rx + 228, 54), 0.42, DIM, 1, u)
    elif ps == "height":
        _put(img, f"heights {len(g.rows_done())}/{g.n_rows}", (rx + 228, 54), 0.42, DIM, 1, u)
    else:
        done, total = g.target_done()
        _put(img, f"target {done}/{total}", (rx + 228, 54), 0.42, DIM, 1, u)
    if behind:
        _rect(img, (rx + 318, 40), (rx + 392, 58), COL["swapped"], u)
        _put(img, "BEHIND", (rx + 322, 54), 0.42, (255, 255, 255), 1, u)
    elif g.cue and g.t - g.cue_t < 3.0:
        _put(img, g.cue.upper(), (rx + 320, 54), 0.45, CUE, 1, u)
    return img


ROWS_Y0, ROWS_Y1 = gp.rows()[0][0][0], gp.rows()[0][-1][1]
ROWS_X0, ROWS_X1 = gp.rows()[1]
def row_names(lens, pattern):
    """What each of the four rows is for this lens: pattern A lights row 0 for the left eye and row 2
    for the right, pattern B the other way round (see pattern.py)."""
    first_is_own = (pattern == "A") == (lens == "L")
    return ["own" if first_is_own else "wrong", "black", "wrong" if first_is_own else "own", "ref"]


def lens_rows_view(half_img, H_raw, sub, out_w):
    """One lens's view of the four rows, straightened: half_img is that lens's half of the camera
    frame subsampled by `sub` (BGR), H_raw maps display px -> that lens's camera px (full res)."""
    s = out_w / float(ROWS_X1 - ROWS_X0)
    out_h = int(round((ROWS_Y1 - ROWS_Y0) * s))
    D = np.array([[1 / s, 0, ROWS_X0], [0, 1 / s, ROWS_Y0], [0, 0, 1.0]])
    M = np.diag([1.0 / sub, 1.0 / sub, 1.0]) @ H_raw @ D
    return cv2.warpPerspective(half_img, M, (int(out_w), out_h), flags=cv2.WARP_INVERSE_MAP | cv2.INTER_LINEAR,
                               borderValue=(30, 30, 34))


def blank_markers(raw, H_raw, sub, squeeze, pad=0.25):
    """raw: one lens's camera picture, subsampled by `sub` and stretched back to square pixels.
    Paints over every marker position, in the picture's median tone, (all four corners, quiet zone + pad), projected through the
    screen position, so the camera can never find a second set of markers in the lens views."""
    out = raw.copy()
    fill = tuple(int(v) for v in np.median(raw[::4, ::4].reshape(-1, 3), 0))   # the picture's own background tone:
    S = np.diag([squeeze / sub, 1.0 / sub, 1.0]) @ H_raw                # a dark fill reads as a marker to the eye
    s = gp.MARK + 2 * gp.QUIET
    for x, y in gp.marker_origins():
        e = s * pad
        sq = np.float32([[[x - e, y - e], [x + s + e, y - e], [x + s + e, y + s + e], [x - e, y + s + e]]])
        q = cv2.perspectiveTransform(sq, S)[0]
        cv2.fillPoly(out, [np.round(q).astype(np.int32)], fill)
    return out


def blurred(raw):
    """A lens picture whose screen was not found: too soft for any marker to be read."""
    # shrunk to ~12 px on the short side and stretched back: as soft as the old Gaussian with a kernel a
    # sixth of the picture, but ~0.3 ms instead of ~18 ms (it ran on every update with a lens lost)
    h, w = raw.shape[:2]
    f = 12.0 / max(1, min(h, w))
    tiny = cv2.resize(raw, (max(2, int(round(w * f))), max(2, int(round(h * f)))), interpolation=cv2.INTER_AREA)
    return cv2.resize(tiny, (w, h), interpolation=cv2.INTER_CUBIC)


def _stretch_lut(im, dim):
    """uint8 image -> a 256-entry table stretching its 1st..99.5th percentile to 0..255*dim (a histogram
    instead of np.percentile on a float copy: the same levels, a fraction of the time at 30 updates a second)."""
    c = np.cumsum(np.bincount(im.ravel(), minlength=256))
    n = c[-1]
    lo = int(np.searchsorted(c, 0.01 * n))
    hi = int(np.searchsorted(c, 0.995 * n))
    v = np.arange(256, dtype=np.float32)
    return np.clip((v - lo) / max(hi - lo, 1.0) * 255 * dim, 0, 255).astype(np.uint8)


def render_lens_views(views, width_px, limit=15.0, dim=0.8):
    """views: {lens: (rows image or None, crosstalk or None, pattern or None, reflection bool,
    camera picture or None)} -> one BGR image width_px wide. Per lens: the camera picture (markers
    painted over) and the straightened rows beside it, row names in a margin. Nothing is drawn over
    either picture."""
    gap = int(width_px * 0.02)
    w1 = (width_px - gap) // 2
    u = w1 / 600.0
    head = max(14, int(22 * u))
    cam_w = int(w1 * 0.48)
    cam_h = int(cam_w * 9 / 16)
    gut = int(40 * u)                                       # row-name margin
    rows_w = w1 - cam_w - gut - int(6 * u)
    rows_h = min(cam_h, int(round(rows_w * (ROWS_Y1 - ROWS_Y0) / float(ROWS_X1 - ROWS_X0))))
    out = np.full((cam_h + head, width_px, 3), (22, 22, 24), np.uint8)
    for i, lens in enumerate("LR"):
        x0 = i * (w1 + gap)
        img, v, pat, refl, cam = (tuple(views.get(lens, ())) + (None, None, None, False, None))[:5]
        if cam is not None:
            out[head:head + cam_h, x0:x0 + cam_w] = (cv2.resize(cam, (cam_w, cam_h), interpolation=cv2.INTER_AREA)
                                                     * dim).astype(np.uint8)
        else:
            cv2.putText(out, "no picture", (x0 + int(cam_w * 0.3), head + cam_h // 2), cv2.FONT_HERSHEY_SIMPLEX,
                        0.5 * u, DIM, 1, cv2.LINE_AA)
        rx, ry = x0 + cam_w + int(6 * u) + gut, head + (cam_h - rows_h) // 2
        if img is not None:
            im = cv2.resize(img, (rows_w, rows_h), interpolation=cv2.INTER_AREA)
            out[ry:ry + rows_h, rx:rx + rows_w] = cv2.LUT(im, _stretch_lut(im, dim))   # the dim levels read on screen
            rh = rows_h / 4.0
            for r, nm in enumerate(row_names(lens, pat or "A")):
                cv2.putText(out, nm, (rx - gut, int(ry + (r + 0.5) * rh + 5 * u)), cv2.FONT_HERSHEY_SIMPLEX, 0.4 * u,
                            (200, 170, 90), 1, cv2.LINE_AA)
        else:
            cv2.putText(out, "screen not found", (rx, head + cam_h // 2), cv2.FONT_HERSHEY_SIMPLEX, 0.5 * u, DIM, 1,
                        cv2.LINE_AA)
        c = DIM if v is None else COL["ok"] if v <= limit else COL["high"] if v < 200 else COL["flat"]
        txt = f"{lens} lens" + (f"  pattern {pat}" if pat else "") + f"  crosstalk {_xt(v)}"
        cv2.putText(out, txt, (x0 + 4, head - int(6 * u)), cv2.FONT_HERSHEY_SIMPLEX, 0.5 * u, c, max(1, int(u)),
                    cv2.LINE_AA)
        if refl:
            cv2.putText(out, "reflection on black row", (x0 + int(w1 * 0.6), head - int(6 * u)),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.45 * u, CUE, 1, cv2.LINE_AA)
    return out


# ------------------------------------------------------------------ placement on the panel
# The pattern's free bands, in display px of one eye (gp.W x gp.H): between the top markers, and
# between the bottom markers. Kept 100 px clear of the markers' quiet zones.
def bands():
    s = gp.MARK + 2 * gp.QUIET
    x0, x1 = gp.MARGIN + s + 100, gp.W - gp.MARGIN - s - 100
    top = (x0, gp.MARGIN, x1, gp.MARGIN + s)
    bottom = (x0, gp.H - gp.MARGIN - s, x1, gp.H - gp.MARGIN)
    return top, bottom


def layout(screen_rect):
    """screen_rect (x, y, w, h) of the pattern on the desktop, physical px -> {name: (x, y, w)}: where
    the strip and the lens views go and how wide they are."""
    X, Y, Wp, Hp = screen_rect
    sx, sy = Wp / gp.W, Hp / gp.H
    (tx0, ty0, tx1, ty1), (bx0, by0, bx1, by1) = bands()
    sw = min((tx1 - tx0) * 0.86, (ty1 - ty0) * 0.62 * STRIP_W / STRIP_H)            # at most ~62 % of the band's height
    sh = sw * STRIP_H / STRIP_W
    per_w = 0.49 * (0.48 * 9 / 16 + 22 / 600.0)                               # lens-views height per px of width
    lw = min((bx1 - bx0) * 0.9, (by1 - by0) * 0.9 / per_w)
    lh = lw * per_w
    return {"strip": (int(X + ((tx0 + tx1) / 2 - sw / 2) * sx), int(Y + ((ty0 + ty1) / 2 - sh / 2) * sy), int(sw * sx)),
            "lens": (int(X + ((bx0 + bx1) / 2 - lw / 2) * sx), int(Y + ((by0 + by1) / 2 - lh / 2) * sy), int(lw * sx))}


# ------------------------------------------------------------------ Windows: overlay + speech
class Overlay:
    """Click-through, no-focus, topmost layered windows, one per name; show(name, bgr, x, y)."""

    def __init__(self):
        self.q = queue.Queue()
        self.ok = threading.Event()
        self.err = None
        self.last_result = {}                            # name -> (UpdateLayeredWindow ok, GetLastError, bitmap ok)
        self.count = {}                                  # name -> updates done
        self.t = threading.Thread(target=self._run, daemon=True)
        self.t.start()
        self.ok.wait(5)
        if self.err:
            raise RuntimeError(self.err)

    def show(self, name, bgr, x, y, alpha=235):
        self.q.put((name, bgr, int(x), int(y), alpha))

    def close(self):
        self.q.put(None)
        self.t.join(3)

    def _run(self):
        try:
            self._loop()
        except Exception as e:  # noqa: BLE001
            self.err = f"overlay: {e}"
            self.ok.set()

    def _loop(self):
        import ctypes.wintypes as w
        u32, g32, k32 = ctypes.windll.user32, ctypes.windll.gdi32, ctypes.windll.kernel32
        try:
            u32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))     # per-monitor v2: physical px
        except Exception:  # noqa: BLE001
            pass
        LRESULT = ctypes.c_ssize_t
        WNDPROC = ctypes.WINFUNCTYPE(LRESULT, w.HWND, w.UINT, w.WPARAM, w.LPARAM)
        u32.DefWindowProcW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
        u32.DefWindowProcW.restype = LRESULT

        class WNDCLASSW(ctypes.Structure):
            _fields_ = [("style", w.UINT), ("lpfnWndProc", WNDPROC), ("cbClsExtra", ctypes.c_int),
                        ("cbWndExtra", ctypes.c_int), ("hInstance", w.HINSTANCE), ("hIcon", w.HICON),
                        ("hCursor", w.HANDLE), ("hbrBackground", w.HBRUSH), ("lpszMenuName", w.LPCWSTR),
                        ("lpszClassName", w.LPCWSTR)]

        class BITMAPINFOHEADER(ctypes.Structure):
            _fields_ = [("biSize", w.DWORD), ("biWidth", w.LONG), ("biHeight", w.LONG), ("biPlanes", w.WORD),
                        ("biBitCount", w.WORD), ("biCompression", w.DWORD), ("biSizeImage", w.DWORD),
                        ("biXPelsPerMeter", w.LONG), ("biYPelsPerMeter", w.LONG), ("biClrUsed", w.DWORD),
                        ("biClrImportant", w.DWORD)]

        class BLENDFUNCTION(ctypes.Structure):
            _fields_ = [("BlendOp", ctypes.c_ubyte), ("BlendFlags", ctypes.c_ubyte),
                        ("SourceConstantAlpha", ctypes.c_ubyte), ("AlphaFormat", ctypes.c_ubyte)]

        proc = WNDPROC(lambda h, m, wp, lp: u32.DefWindowProcW(h, m, wp, lp))
        hinst = k32.GetModuleHandleW(None)
        wc = WNDCLASSW(0, proc, 0, 0, hinst, None, None, None, None, "WeaveQAGuide")
        u32.RegisterClassW(ctypes.byref(wc))
        u32.CreateWindowExW.restype = w.HWND
        u32.CreateWindowExW.argtypes = [w.DWORD, w.LPCWSTR, w.LPCWSTR, w.DWORD, ctypes.c_int, ctypes.c_int,
                                        ctypes.c_int, ctypes.c_int, w.HWND, w.HMENU, w.HINSTANCE, w.LPVOID]
        g32.CreateCompatibleDC.restype = w.HDC
        g32.CreateCompatibleDC.argtypes = [w.HDC]
        g32.CreateDIBSection.restype = w.HBITMAP
        g32.CreateDIBSection.argtypes = [w.HDC, ctypes.c_void_p, w.UINT, ctypes.POINTER(ctypes.c_void_p),
                                         w.HANDLE, w.DWORD]
        g32.SelectObject.restype = w.HGDIOBJ
        g32.SelectObject.argtypes = [w.HDC, w.HGDIOBJ]
        g32.DeleteObject.argtypes = [w.HGDIOBJ]
        g32.DeleteDC.argtypes = [w.HDC]
        u32.GetDC.restype = w.HDC
        u32.GetDC.argtypes = [w.HWND]
        u32.ReleaseDC.argtypes = [w.HWND, w.HDC]
        u32.UpdateLayeredWindow.argtypes = [w.HWND, w.HDC, ctypes.POINTER(w.POINT), ctypes.POINTER(w.SIZE), w.HDC,
                                            ctypes.POINTER(w.POINT), w.COLORREF, ctypes.POINTER(BLENDFUNCTION),
                                            w.DWORD]
        u32.ShowWindow.argtypes = [w.HWND, ctypes.c_int]
        u32.DestroyWindow.argtypes = [w.HWND]
        u32.PeekMessageW.argtypes = [ctypes.c_void_p, w.HWND, w.UINT, w.UINT, w.UINT]
        u32.TranslateMessage.argtypes = [ctypes.c_void_p]
        u32.DispatchMessageW.argtypes = [ctypes.c_void_p]
        EX = 0x80000 | 0x20 | 0x8 | 0x80 | 0x8000000       # LAYERED | TRANSPARENT | TOPMOST | TOOLWINDOW | NOACTIVATE
        wins = {}
        self.ok.set()
        msg = w.MSG()
        while True:
            while u32.PeekMessageW(ctypes.byref(msg), None, 0, 0, 1):
                u32.TranslateMessage(ctypes.byref(msg))
                u32.DispatchMessageW(ctypes.byref(msg))
            try:
                item = self.q.get(timeout=0.03)
            except queue.Empty:
                continue
            if item is None:
                break
            name, bgr, x, y, alpha = item
            h_, w_ = bgr.shape[:2]
            if name not in wins:
                hwnd = u32.CreateWindowExW(EX, "WeaveQAGuide", "weave qa " + name, 0x80000000, x, y, w_, h_,
                                           None, None, hinst, None)
                u32.ShowWindow(hwnd, 4)                       # SW_SHOWNOACTIVATE
                wins[name] = hwnd
            a = np.full((h_, w_, 1), alpha, np.uint16)
            bgra = np.concatenate([(bgr.astype(np.uint16) * a // 255), a], 2).astype(np.uint8)   # premultiplied
            bgra = np.ascontiguousarray(bgra)
            bmi = BITMAPINFOHEADER(ctypes.sizeof(BITMAPINFOHEADER), w_, -h_, 1, 32, 0, 0, 0, 0, 0, 0)
            screen = u32.GetDC(None)
            mem = g32.CreateCompatibleDC(screen)
            bits = ctypes.c_void_p()
            hbm = g32.CreateDIBSection(mem, ctypes.byref(bmi), 0, ctypes.byref(bits), None, 0)
            ctypes.memmove(bits, bgra.ctypes.data, bgra.nbytes)
            old = g32.SelectObject(mem, hbm)
            k32.SetLastError(0)
            ok = u32.UpdateLayeredWindow(wins[name], screen, ctypes.byref(w.POINT(x, y)), ctypes.byref(w.SIZE(w_, h_)),
                                         mem, ctypes.byref(w.POINT(0, 0)), 0, ctypes.byref(BLENDFUNCTION(0, 0, 255, 1)), 2)
            self.last_result[name] = (bool(ok), k32.GetLastError(), bool(hbm))
            self.count[name] = self.count.get(name, 0) + 1
            g32.SelectObject(mem, old)
            g32.DeleteObject(hbm)
            g32.DeleteDC(mem)
            u32.ReleaseDC(None, screen)
        for hwnd in wins.values():
            u32.DestroyWindow(hwnd)


def screen_rect_primary():
    """The primary monitor in physical px (the QA app goes fullscreen there; see winplace.py)."""
    u32 = ctypes.windll.user32
    try:
        u32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    except Exception:  # noqa: BLE001
        pass
    return 0, 0, u32.GetSystemMetrics(0), u32.GetSystemMetrics(1)


class Speaker:
    """Windows' built-in voice, in a background PowerShell; say() never blocks, a new cue cuts the last."""
    # A line starting "!" is spoken to the end and answered with "done" on stdout (say_and_wait).
    PS = ("Add-Type -AssemblyName System.Speech; $s = New-Object System.Speech.Synthesis.SpeechSynthesizer; "
          "$s.Rate = 2; while ($null -ne ($l = [Console]::In.ReadLine())) { $s.SpeakAsyncCancelAll(); "
          "if ($l.StartsWith('!')) { $s.Speak($l.Substring(1)); [Console]::Out.WriteLine('done'); "
          "[Console]::Out.Flush() } else { [void]$s.SpeakAsync($l) } }")

    def __init__(self):
        self.p = None
        try:
            self.p = subprocess.Popen(["powershell", "-NoProfile", "-NonInteractive", "-Command", self.PS],
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                      text=True, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except OSError:
            self.p = None

    def say(self, words):
        if self.p and self.p.poll() is None:
            try:
                self.p.stdin.write(words + "\n")
                self.p.stdin.flush()
            except OSError:
                pass

    def say_and_wait(self, words, timeout_s=15.0):
        """Speak words to the end (the voice loads first if it is cold). False on timeout."""
        if not (self.p and self.p.poll() is None):
            return False
        import threading
        got = threading.Event()

        def read():
            try:
                if self.p.stdout.readline().strip() == "done":
                    got.set()
            except (OSError, ValueError):
                pass
        threading.Thread(target=read, daemon=True).start()
        self.say("!" + words)
        return got.wait(timeout_s)

    def close(self):
        if self.p:
            try:
                self.p.stdin.close()
                self.p.wait(3)
            except Exception:  # noqa: BLE001
                self.p.kill()


def build_lens_views(frame, wvals, sub=4, out_w=900):
    """frame: (small host BGR camera frame, [{lens, pattern, H, refl}], squeeze) or None ->
    render_lens_views' {lens: (rows, crosstalk, pattern, reflection, camera picture)}."""
    if frame is None:
        return {}
    small, recs, squeeze = frame
    half = small.shape[1] // 2
    by = {r["lens"]: r for r in recs}
    out = {}
    for lens in "LR":
        part = np.ascontiguousarray(small[:, :half] if lens == "L" else small[:, half:])
        raw = cv2.resize(part, (int(part.shape[1] * squeeze), part.shape[0]), interpolation=cv2.INTER_AREA)
        r = by.get(lens)
        if r is None:                            # screen not found in this lens: soft enough that no marker reads
            out[lens] = (None, wvals.get(lens), None, False, blurred(raw))
            continue
        H_raw = np.diag([1.0 / squeeze, 1.0, 1.0]) @ r["H"]
        out[lens] = (lens_rows_view(part, H_raw, sub, out_w), wvals.get(lens), r["pattern"], r["refl"],
                     blank_markers(raw, H_raw, sub, squeeze))
    return out


class LiveGuide:
    """What live.py drives: the Guide, its two windows, the voice, and optional PNG dumps per tick.

    dump: a folder to write each tick's strip and lens views (for checking a dry run; the lens views
    hold camera pixels, so a dump of a real run stays on this machine)."""

    def __init__(self, limit=15.0, target_mm=500.0, tol_mm=50.0, rows="target", speak=True, windows=True,
                 lens_views=True, dump=None, screen_rect=None, reflections=False, pass_="width"):
        self._g_args = dict(target_mm=target_mm, tol_mm=tol_mm, limit=limit, rows=rows)
        self.pass_ = pass_
        self.g = Guide(pass_=pass_, **self._g_args)
        self.limit, self.lens_views, self.dump = limit, lens_views, dump
        self.reflections = reflections                   # the live reflection check + cue: off unless asked
        self.speaker = Speaker() if speak else None
        self.overlay = Overlay() if windows else None
        self.place = layout(screen_rect or (screen_rect_primary() if windows else (0, 0, 3840, 2160)))
        self.n = 0
        if dump:
            os.makedirs(dump, exist_ok=True)
        self.dq = queue.Queue(maxsize=2)                # drawing runs on its own thread: the analysis never waits
        self.dt = threading.Thread(target=self._draw_loop, daemon=True)
        self.dt.start()

    period = 1 / 30.0                                    # s between updates: every camera frame the analysis keeps up with
                                                         # (10 a second looked slow; the cues are timed in seconds, not ticks)

    def tick(self, t, L, R, cam_mm, reflection, screen_seen, frame, behind, why=None):
        """frame: see build_lens_views (the lens views are built on the drawing thread)."""
        cue = self.g.tick(t, L, R, cam_mm, reflection, screen_seen, why)
        if cue and self.speaker:
            self.speaker.say(cue)
        snap = copy.deepcopy(self.g)
        while True:                                      # drawing behind: drop the OLDEST waiting update, so
            try:                                         # the windows always show the newest frame (dropping
                self.dq.put_nowait((snap, frame, behind))    # the new one kept the picture up to two updates stale)
                break
            except queue.Full:
                try:
                    self.dq.get_nowait()
                except queue.Empty:
                    pass
        return cue

    def begin_positioning(self):
        """Before the recording (weave_qa's start gate): position cues only, to a readable spot."""
        self.g = Guide(pass_="position", **self._g_args)
        if self.speaker:
            self.speaker.say("Hold the camera at the centre.")

    def start_recording(self):
        """The camera is in place: a fresh grid for the run's own pass, and say so."""
        self.g = Guide(pass_=self.pass_, **self._g_args)
        if self.speaker:
            self.speaker.say("Recording.")

    def _draw_loop(self):
        while True:
            item = self.dq.get()
            if item is None:
                return
            g, frame, behind = item
            strip = render_strip(g, self.place["strip"][2], behind)
            lv = None
            if self.lens_views:
                try:
                    lv = render_lens_views(build_lens_views(frame, {"L": g.L, "R": g.R}), self.place["lens"][2],
                                           self.limit)
                except Exception as e:  # noqa: BLE001
                    print("lens view:", e)
            if self.overlay:
                self.overlay.show("strip", strip, *self.place["strip"][:2])
                if lv is not None:
                    self.overlay.show("lens", lv, *self.place["lens"][:2])
            if self.dump:                        # JPEG (fast) + the update's run time, for make_video.py
                q = [cv2.IMWRITE_JPEG_QUALITY, 92]
                cv2.imwrite(os.path.join(self.dump, f"strip_{self.n:04d}.jpg"), strip, q)
                if lv is not None:
                    cv2.imwrite(os.path.join(self.dump, f"lens_{self.n:04d}.jpg"), lv, q)
                with open(os.path.join(self.dump, "times.txt"), "a") as f:
                    f.write(f"{self.n} {g.t:.3f}\n")
            self.n += 1

    def close(self):
        self.dq.put(None)
        self.dt.join(5)
        if self.overlay:
            self.overlay.close()
        if self.speaker:
            self.speaker.close()
        return self.g.summary()


# ------------------------------------------------------------------ options (live.py, weave_qa.py)
def add_guide_args(ap):
    """The live guide's options (shared with weave_qa.py). All off unless --guide."""
    ap.add_argument("--guide", action="store_true",
                    help="show the guide over the QA app (coverage grid, crosstalk, lens views) and speak cues")
    ap.add_argument("--target-cm", type=float, default=45.0,
                    help="guide: distance to sweep at (camera to screen; the SpatialLabs Eyes focus best at ~40-50 cm)")
    ap.add_argument("--tolerance-cm", type=float, default=5.0, help="guide: how far off the target distance may be")
    ap.add_argument("--guide-rows", choices=["target", "all"], default="target",
                    help="guide: fill only the target distance rows, or every row (closer and further too)")
    ap.add_argument("--guide-pass", choices=["width", "height", "lag", "position"], default="width",
                    help="guide: width = across x distance (default); height = across x height, cues "
                         "higher/lower; lag = quick sideways moves and holds, for the lag measurement; "
                         "position = no sweep, cues to a readable spot and says 'good position'")
    ap.add_argument("--no-speak", action="store_true", help="guide: no spoken cues")
    ap.add_argument("--guide-reflections", action="store_true",
                    help="guide: check each frame for a reflection on the black row and say 'reflection' (off: "
                         "no filtering of any kind is done live)")
    ap.add_argument("--no-lens-views", action="store_true", help="guide: no lens views under the bars")
    ap.add_argument("--guide-dump", help="guide: write each update's strip and lens views as PNGs here "
                    "(debug; the lens views hold camera pixels: keep the folder on this machine)")
    ap.add_argument("--guide-video", action="store_true",
                    help="guide: record the live strips (incl. lens pictures) as <run>/guide.mp4; the report shows it")
    ap.add_argument("--guide-no-windows", action="store_true", help="guide: no windows (with --guide-dump: a dry run)")


def make_guide(a, limit):
    if not getattr(a, "guide", False):
        return None
    return LiveGuide(limit=limit, target_mm=a.target_cm * 10, tol_mm=a.tolerance_cm * 10, rows=a.guide_rows,
                           speak=not a.no_speak, windows=not a.guide_no_windows, lens_views=not a.no_lens_views,
                           dump=a.guide_dump, reflections=a.guide_reflections,
                           pass_=getattr(a, "guide_pass", "width"))
