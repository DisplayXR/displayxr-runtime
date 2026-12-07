#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Live position check for weave QA: shows what the SR tracker and the stereo camera see,
and says whether the camera is in a good position.

It points the tracker at the stereo camera, shows patterns A and B on the panel (alternating
every 250 ms, as a sweep does), and opens a window on another monitor with:
  - a status bar: GOOD POSITION, or what to change;
  - the tracker's own view (what it has to find the camera in);
  - the stereo camera's two lenses.
"Tracking" comes from the pattern app's DisplayXR log (Eye tracking state changed), i.e. the
same signal the weave uses. Press q or Esc to stop; the tracker goes back to faces.

    python tools/weave_qa/preview.py --app <cube_handle_d3d11_win.exe> --ffmpeg C:\\tools\\ffmpeg.exe
"""
import argparse
import ctypes
import ctypes.wintypes as w
import glob
import os
import queue
import struct
import subprocess
import sys
import threading
import time

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyse as an  # noqa: E402
import capture  # noqa: E402
import gpu_flow  # noqa: E402
import gpu_frames  # noqa: E402
import sweep  # noqa: E402
import live  # noqa: E402
import pattern  # noqa: E402
import winplace  # noqa: E402
from leiasr_target import StereoCameraTarget  # noqa: E402

# Compact one-row layout used when the debug window has to sit on the 3D panel itself.
COMPACT_H = 360                                   # row height, px
XT_W = 660                                        # big crosstalk numbers
COMPACT_W = COMPACT_H * 1280 // 480 + 2 * (COMPACT_H * 16 // 9) + XT_W
GREEN, RED, AMBER, WHITE = (60, 200, 60), (50, 50, 230), (0, 170, 255), (255, 255, 255)


class TrackerView:
    """The tracker's raw camera images from Global\\SREyetrackerRawCamera[_<serial>] (read only)."""

    def __init__(self, serial):
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.OpenFileMappingW.restype = w.HANDLE
        k.OpenMutexW.restype = w.HANDLE
        k.MapViewOfFile.restype = ctypes.c_void_p
        k.MapViewOfFile.argtypes = [w.HANDLE, w.DWORD, w.DWORD, w.DWORD, ctypes.c_size_t]
        self.k, self.view, self.mtx = k, None, None
        for name in ([f"Global\\SREyetrackerRawCamera_{serial}"] if serial else []) + ["Global\\SREyetrackerRawCamera"]:
            h = k.OpenFileMappingW(4, False, name)
            if h:
                self.view = k.MapViewOfFile(h, 4, 0, 0, 0)
                self.mtx = k.OpenMutexW(0x00100000, False, name.replace("RawCamera", "RawCameraMutex"))
                break

    def jpeg(self):
        if not self.view:
            return None
        if self.mtx:
            self.k.WaitForSingleObject(self.mtx, 100)
        try:
            _, size, _, _ = struct.unpack("<4Q", ctypes.string_at(self.view, 32))
            data = ctypes.string_at(self.view + 32, size) if 0 < size < (32 << 20) else b""
        finally:
            if self.mtx:
                self.k.ReleaseMutex(self.mtx)
        return data if data[:2] == b"\xff\xd8" else None


class AppTracking:
    """isTracking from the newest log of the pattern app (written on every change)."""

    def __init__(self, exe, since):
        self.glob = os.path.join(os.environ.get("LOCALAPPDATA", ""), "DisplayXR",
                                 f"DisplayXR_{os.path.basename(exe)}.*.log")
        self.since, self.path, self.pos, self.state = since, None, 0, None

    def poll(self):
        if self.path is None:
            logs = [p for p in glob.glob(self.glob) if os.path.getmtime(p) >= self.since - 2]
            if not logs:
                return self.state
            self.path = max(logs, key=os.path.getmtime)
        try:
            with open(self.path, "r", errors="replace") as f:
                f.seek(self.pos)
                for line in f:
                    if "Eye tracking state changed: isTracking=" in line:
                        self.state = line.split("isTracking=")[1][:1] == "1"
                    elif self.state is None and "xrLocateViews eyes" in line:
                        self.state = "tracking=1" in line
                self.pos = f.tell()
        except OSError:
            pass
        return self.state


class Latest:
    """Keeps the newest item a background loop produces."""

    def __init__(self):
        self.item, self.t, self.lock = None, 0.0, threading.Lock()

    def put(self, item):
        with self.lock:
            self.item, self.t = item, time.time()

    def get(self):
        with self.lock:
            return self.item, self.t


def other_monitor_origin(panel_w, panel_h):
    """Top-left of a monitor that is not the 3D panel, so the window does not cover the pattern."""
    rects = []
    proc = ctypes.WINFUNCTYPE(ctypes.c_int, w.HMONITOR, w.HDC, ctypes.POINTER(w.RECT), w.LPARAM)

    def cb(_m, _d, r, _l):
        rects.append((r.contents.left, r.contents.top, r.contents.right - r.contents.left,
                      r.contents.bottom - r.contents.top))
        return 1
    ctypes.windll.user32.EnumDisplayMonitors(None, None, proc(cb), 0)
    for x, y, wd, ht in rects:          # the 3D panel is the primary monitor, at (0, 0)
        if (x, y) != (0, 0):
            return x + 40, y + 40
    return None                         # only the panel: the caller centres a small window on it


def markers(img):
    if img is None:
        return set()
    det = cv2.aruco.ArucoDetector(pattern.DICT, cv2.aruco.DetectorParameters())
    _, ids, _ = det.detectMarkers(cv2.cvtColor(img, cv2.COLOR_BGR2GRAY))
    return set() if ids is None else set(int(i) for i in ids.ravel())


def _marker_corners(img):
    """{id: 4x2 corners} of the pattern's markers in one lens image."""
    det = cv2.aruco.ArucoDetector(pattern.DICT, cv2.aruco.DetectorParameters())
    corners, ids, _ = det.detectMarkers(cv2.cvtColor(img, cv2.COLOR_BGR2GRAY))
    return {} if ids is None else {int(i): c.reshape(4, 2) for i, c in zip(ids.ravel(), corners)}


def rough_crosstalk(img, eye):
    """Rough live crosstalk (%) of one lens while pattern A is held, or None.

    Pattern A lights row 0 for the left eye and row 2 for the right (row 1 is black in both),
    so crosstalk ~ (other eye's row - black) / (own row - black). Raw camera values, no
    response-curve calibration and a reduced image: an aiming aid, not the QA number."""
    found = _marker_corners(img)
    src, dst = [], []
    for mid, (x, y) in zip(range(4), pattern.marker_origins()):
        if mid in found:
            q, m = pattern.QUIET, pattern.MARK
            src += [(x + q, y + q), (x + q + m, y + q), (x + q + m, y + q + m), (x + q, y + q + m)]
            dst += list(found[mid])
    if len(src) < 8:
        return None
    hom, _ = cv2.findHomography(np.float32(src), np.float32(dst))
    if hom is None:
        return None
    grey = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY).astype(np.float32)
    (rr, (x0, x1)) = pattern.rows()

    def level(r):
        y0, y1 = rr[r]
        xs = np.linspace(x0 + 0.1 * (x1 - x0), x1 - 0.1 * (x1 - x0), 40)
        ys = np.linspace(y0 + 0.3 * (y1 - y0), y1 - 0.3 * (y1 - y0), 4)
        pts = np.float32([[(x, y) for x in xs for y in ys]])
        uv = cv2.perspectiveTransform(pts, hom)[0]
        h, w = grey.shape
        ok = (uv[:, 0] >= 0) & (uv[:, 0] < w - 1) & (uv[:, 1] >= 0) & (uv[:, 1] < h - 1)
        if ok.sum() < 20:
            return None
        return float(np.mean(grey[uv[ok, 1].astype(int), uv[ok, 0].astype(int)]))

    own, other, black = level(0 if eye == "L" else 2), level(2 if eye == "L" else 0), level(1)
    if None in (own, other, black) or own - black < 8:
        return None
    return max(0.0, 100.0 * (other - black) / (own - black))


WINDOW_FRAMES = 15                                # half a second at 30 fps, the sweep's window


def window_value(hist):
    """(crosstalk %, marker slots seen) of one lens over its last half second of records, by
    the sweep's rule: median per pattern, then the mean of A and B (one pattern alone carries
    an offset the pair cancels). Markers: slots 0-3 seen by either pattern, whichever saw more."""
    per = {"A": [], "B": []}
    seen = {"A": set(), "B": set()}
    for h in hist:
        if h is None:
            continue
        pat, v, ids = h
        if pat in per:
            seen[pat] |= {i % 4 for i in ids}
            if v is not None:
                per[pat].append(v)
    ab = [float(np.median(per[p])) if len(per[p]) >= sweep.MIN_PER_PATTERN else None for p in "AB"]
    return (None if None in ab else float(np.mean(ab))), max(seen.values(), key=len)


def gpu_analysis(frames, eyes, xt, stop):
    """Camera JPEGs from `frames` -> GPU crosstalk per lens into `xt` (median of the last half
    second) and a 1/4-size BGR picture into `eyes`, until `stop` is set."""
    gpu_frames.warm()
    stream = gpu_flow.Stream(sweep.SQUEEZE)
    from concurrent.futures import ThreadPoolExecutor
    ex = ThreadPoolExecutor(2)
    rgb = not bool(int(gpu_frames._bgr()))
    while not stop.is_set():
        try:
            batch = [frames.get(timeout=0.2)]
        except queue.Empty:
            continue
        while len(batch) < 4 and not frames.empty():
            batch.append(frames.get_nowait())
        try:
            ims = gpu_frames._decode(batch, ex)
            slots = [None if im is None else stream.frame(im) for im in ims]
            got = stream.flush()
        except Exception as e:  # noqa: BLE001  a bad frame must not stop the preview
            print("analysis:", e)
            continue
        last = next((im for im in reversed(ims) if im is not None), None)
        if last is not None:
            small = last[::4, ::4, ::-1] if rgb else last[::4, ::4]
            eyes.put(np.ascontiguousarray(small.get()))
        for j in slots:
            recs = [] if j is None else got[j]
            for lens in "LR":
                r = next((r for r in recs if r["lens"] == lens), None)
                hist = xt[lens + "_h"]
                hist.append(None if r is None else (r["pattern"], r["xt"], [int(i) for i in r["seen"]]))
                del hist[:-WINDOW_FRAMES]
                xt[lens], xt["seen_" + lens] = window_value(hist)


def xt_colour(v):
    return (130, 130, 130) if v is None else GREEN if v < 10 else AMBER if v < 15 else RED


def xt_panel(h, w, xl, xr):
    """Big crosstalk numbers for both lenses, one per line, as large as the panel allows."""
    panel = np.full((h, w, 3), 25, np.uint8)
    cv2.putText(panel, "crosstalk", (12, 26), cv2.FONT_HERSHEY_SIMPLEX, 0.7, WHITE, 1, cv2.LINE_AA)
    line_h = (h - 34) // 2
    for i, (name, v) in enumerate((("L", xl), ("R", xr))):
        txt = f"{name}  --" if v is None else f"{name} >999%" if v > 999 else f"{name} {v:.1f}%"
        scale = 1.0
        while True:                                  # grow until the line is full
            (tw, th), _ = cv2.getTextSize(txt if v is not None else "R 88.8%", cv2.FONT_HERSHEY_DUPLEX,
                                          scale + 0.2, int(scale * 2.5))
            if tw > w - 30 or th > line_h - 16:
                break
            scale += 0.2
        cv2.putText(panel, txt, (14, 34 + (i + 1) * line_h - 10), cv2.FONT_HERSHEY_DUPLEX, scale,
                    xt_colour(v), max(2, int(scale * 2.5)), cv2.LINE_AA)
    return panel


def advice(tracking, seen_l, seen_r, tracker_ok, eyes_ok):
    """(text, colour) for the status bar. tracking: True/False/None (not known yet)."""
    if not tracker_ok:
        return "No tracker image (is SR Eye Tracker running?)", RED
    if not eyes_ok:
        return "No image from the stereo camera (is the Eyes on and plugged in?)", RED
    want = {0, 1, 2, 3}
    if tracking:
        if want <= seen_l and want <= seen_r:
            return "GOOD POSITION - tracker has the camera, both lenses see the whole screen", GREEN
        return "Tracker has the camera - now turn/back off so BOTH lenses see all 4 corner markers", AMBER
    if tracking is None:
        return "Starting... hold the camera still at mouth-to-nose height", AMBER
    return ("Tracker does NOT see the camera - raise it (mouth-to-nose height), lenses to the screen, "
            "hold still 2 s"), RED


def label(img, text, colour=WHITE):
    cv2.putText(img, text, (10, 28), cv2.FONT_HERSHEY_SIMPLEX, 0.8, (0, 0, 0), 4, cv2.LINE_AA)
    cv2.putText(img, text, (10, 28), cv2.FONT_HERSHEY_SIMPLEX, 0.8, colour, 2, cv2.LINE_AA)
    return img


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--app", required=True, help="cube_handle_d3d11_win.exe (pattern mode)")
    ap.add_argument("--ffmpeg", default=None)
    ap.add_argument("--camera", default="SpatialLabs Eyes")
    ap.add_argument("--serial", default=None, help="tracker device serial (default: the only one)")
    ap.add_argument("--minutes", type=float, default=5.0, help="stop after this long")
    ap.add_argument("--sr-device", metavar="SERIAL", help="which SR device to switch when there are several "
                    "(its folder name under %%ProgramData%%/Simulated Reality/Devices)")
    a = ap.parse_args()

    serial = a.serial
    if serial is None:
        devs = glob.glob(os.path.join(os.environ.get("ProgramData", r"C:\ProgramData"),
                                      "Simulated Reality", "Devices", "*", "config"))
        serial = os.path.basename(os.path.dirname(devs[0])) if len(devs) == 1 else None

    out = os.path.join(os.environ.get("TEMP", "."), "weave_qa", "preview")
    os.makedirs(out, exist_ok=True)
    patterns = pattern.write_patterns(out, "dim")
    stop = threading.Event()
    eyes, trk = Latest(), Latest()
    tv = TrackerView(serial)

    # Stereo camera -> NVIDIA GPU, the same path as live.py: ffmpeg passes the camera's own
    # JPEGs through (no decode), nvJPEG decodes them on the GPU, gpu_flow.Stream measures the
    # crosstalk at FULL resolution (the same measurement as a sweep), and a 1/4-size copy is
    # brought back only for the lens pictures. No CPU pixel work.
    frames = queue.Queue(maxsize=4)
    xt = {"L": None, "R": None, "L_h": [], "R_h": [], "seen_L": set(), "seen_R": set(), "dropped": 0}

    def eyes_loop():
        for data in live.camera_frames(a.camera, a.ffmpeg, 0):
            if stop.is_set():
                return
            try:
                frames.put_nowait(data)
            except queue.Full:                       # the GPU is behind: drop, never stall the camera
                xt["dropped"] += 1
        print("stereo camera: stream ended")

    def analysis_loop():
        gpu_analysis(frames, eyes, xt, stop)

    def tracker_loop():
        last = None
        while not stop.is_set():
            j = tv.jpeg()
            if j and j != last:
                img = cv2.imdecode(np.frombuffer(j, np.uint8), cv2.IMREAD_COLOR)
                if img is not None:
                    trk.put(img)
                last = j
            time.sleep(0.05)

    import tkinter as tk
    from PIL import Image, ImageTk

    app = None
    t0 = time.time()
    with StereoCameraTarget(minutes=a.minutes + 1, log=print, device=getattr(a, "sr_device", None)):
        try:
            env = dict(os.environ, DISPLAYXR_WEAVE_PATTERN=";".join(patterns),
                       DISPLAYXR_WEAVE_PATTERN_PERIOD_MS="250")   # as --sweep / --live
            app = subprocess.Popen([a.app], env=env, cwd=os.path.dirname(a.app),
                                   startupinfo=winplace.primary_startupinfo())
            tracking = AppTracking(a.app, t0)
            for f in (eyes_loop, analysis_loop, tracker_loop):
                threading.Thread(target=f, daemon=True).start()

            root = tk.Tk()
            root.title("Weave QA - camera position (q / Esc to stop)")
            where = other_monitor_origin(3840, 2160)
            out_w = 1024
            compact = where is None
            if compact:
                # Only the 3D panel is on: one compact row in the strip below the pattern's rows
                # and between the bottom corner markers (pattern.rows(): rows end 1660 of 2160,
                # markers 60..460 from each side), so neither the grey bars nor a marker is covered.
                sw, sh = ctypes.windll.user32.GetSystemMetrics(0), ctypes.windll.user32.GetSystemMetrics(1)
                (_, rows_end), (_, _) = pattern.rows()[0][-1], pattern.rows()[1]
                y_top = int((rows_end + 25) * sh / pattern.H)
                where = ((sw - COMPACT_W) // 2, y_top)
            if compact:
                root.overrideredirect(True)              # no title bar on the panel
                root.bind("<Button-3>", lambda _e: root.destroy())   # right-click = stop
            root.geometry(f"+{where[0]}+{where[1]}")
            root.after(300, root.focus_force)            # so q / Esc reach it
            root.attributes("-topmost", True)
            view = tk.Label(root)
            view.pack()
            st = {"seen_l": set(), "seen_r": set(), "next": 0.0, "photo": None}
            root.bind("<q>", lambda _e: root.destroy())
            root.bind("<Escape>", lambda _e: root.destroy())

            def tick():
                now = time.time()
                if now - t0 > a.minutes * 60 or app.poll() is not None:
                    if app.poll() is not None:
                        print(f"the pattern app exited (code {app.returncode})")
                    root.destroy()
                    return
                e_img, e_t = eyes.get()
                t_img, t_t = trk.get()
                eyes_ok, tracker_ok = e_img is not None and now - e_t < 2, t_img is not None and now - t_t < 2
                lens_l = lens_r = None
                if e_img is not None:
                    hw = e_img.shape[1] // 2
                    lens_l = cv2.resize(e_img[:, :hw], (640, 360), interpolation=cv2.INTER_AREA)
                    lens_r = cv2.resize(e_img[:, hw:], (640, 360), interpolation=cv2.INTER_AREA)
                seen_l, seen_r = xt["seen_L"], xt["seen_R"]
                st["xl"], st["xr"] = xt["L"], xt["R"]
                state = tracking.poll()
                text, colour = advice(state, seen_l, seen_r, tracker_ok, eyes_ok)

                bar = np.zeros((70, 1280, 3), np.uint8)
                bar[:] = colour
                cv2.putText(bar, text, (14, 45), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 0), 2, cv2.LINE_AA)
                top = cv2.resize(t_img, (1280, 480)) if t_img is not None else np.zeros((480, 1280, 3), np.uint8)
                label(top, "TRACKER VIEW - the camera's two lenses must be clearly inside this picture")
                bl = lens_l if lens_l is not None else np.zeros((360, 640, 3), np.uint8)
                br = lens_r if lens_r is not None else np.zeros((360, 640, 3), np.uint8)
                label(bl, f"LEFT LENS  markers {max(len(seen_l & {0, 1, 2, 3}), len(seen_l & {4, 5, 6, 7}))}/4",
                      GREEN if {0, 1, 2, 3} <= seen_l else AMBER)
                label(br, f"RIGHT LENS  markers {max(len(seen_r & {0, 1, 2, 3}), len(seen_r & {4, 5, 6, 7}))}/4",
                      GREEN if {0, 1, 2, 3} <= seen_r else AMBER)
                foot = f"tracking: {'YES' if state else 'no' if state is False else '?'}   "                        f"{int(a.minutes * 60 - (now - t0))} s left   q / Esc / right-click = stop"
                if compact:
                    h = COMPACT_H
                    row = np.hstack([cv2.resize(top, (h * 1280 // 480, h)), cv2.resize(bl, (h * 16 // 9, h)),
                                     cv2.resize(br, (h * 16 // 9, h)), xt_panel(h, XT_W, st.get("xl"), st.get("xr"))])
                    cbar = np.zeros((44, row.shape[1], 3), np.uint8)
                    cbar[:] = colour
                    cv2.putText(cbar, text + "   |   " + foot, (10, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 0), 2,
                                cv2.LINE_AA)
                    small = np.vstack([cbar, row])
                else:
                    big = xt_panel(320, 1280, st.get("xl"), st.get("xr"))
                    frame = np.vstack([bar, top, np.hstack([bl, br]), big, np.full((40, 1280, 3), 30, np.uint8)])
                    cv2.putText(frame, foot, (14, frame.shape[0] - 12), cv2.FONT_HERSHEY_SIMPLEX, 0.6, WHITE, 1,
                                cv2.LINE_AA)
                    small = cv2.resize(frame, (out_w, int(frame.shape[0] * out_w / 1280)))
                st["photo"] = ImageTk.PhotoImage(Image.fromarray(cv2.cvtColor(small, cv2.COLOR_BGR2RGB)))
                view.configure(image=st["photo"])
                root.after(30, tick)   # ~30 Hz, the camera rate

            root.after(100, tick)
            root.mainloop()
        finally:
            stop.set()
            if app and app.poll() is None:
                app.terminate()
    print("tracker follows faces again; preview closed")


if __name__ == "__main__":
    main()
