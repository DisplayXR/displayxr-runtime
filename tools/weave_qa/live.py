#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA live: crosstalk from the stereo camera as it records, at the camera's frame rate.

ffmpeg passes the camera's own JPEG frames through untouched (no decode, no re-encode); the
NVIDIA GPU decodes them (nvJPEG) and does all the picture work (gpu_flow.Stream: screen
tracking, marker edges and bits, pattern warp, row sums). The CPU only splits the byte stream
into frames and does small sums. Every quarter second it prints the newest half-second
window: crosstalk per lens, what the weave is doing, where the camera is, and whether the
analysis keeps up (frames behind, frames dropped).

    python live.py [--seconds 20] [--save DIR] [--camera "SpatialLabs Eyes"] [--ffmpeg PATH]
    python live.py --replay DIR [--fps 30]       a recorded sweep fed in at camera speed

--save keeps every camera frame (as sent, cam_NNNN.jpg) for re-analysis with sweep.py; the
full sweep report (sweep_report.json, sweep.png) is written there at the end.
"""
import argparse
import glob
import json
import os
import queue
import subprocess
import sys
import threading
import time

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture  # noqa: E402
import gpu_flow  # noqa: E402
import gpu_frames  # noqa: E402
import guide  # noqa: E402
import sweep  # noqa: E402

SOI, EOI = b"\xff\xd8", b"\xff\xd9"


# ------------------------------------------------------------------ frame sources (bytes only)
def _frame_end(buf, a):
    """End (exclusive) of the JPEG starting at buf[a] (an SOI), or -1 if not all here yet.
    Header segments are skipped by their lengths: the camera's APP1/APP2 blocks hold small
    preview JPEGs with their own SOI/EOI, so a plain search for EOI cuts frames short. In the
    image data a 0xFF byte is followed by 0x00 (stuffing) or a restart marker, so the first
    other marker there ends the scan."""
    i, n = a + 2, len(buf)
    while True:
        if i + 4 > n:
            return -1
        if buf[i] != 0xFF:
            return -2                                # not a marker where one must be: resync
        m = buf[i + 1]
        if m == 0xFF:                                # fill byte
            i += 1
            continue
        if m == 0xD9:
            return i + 2
        L = (buf[i + 2] << 8) | buf[i + 3]
        if m != 0xDA:
            i += 2 + L
            continue
        j = i + 2 + L                                # entropy-coded data
        while True:
            j = buf.find(EOI[:1], j)
            if j < 0 or j + 1 >= n:
                return -1
            x = buf[j + 1]
            if x == 0x00 or 0xD0 <= x <= 0xD7:
                j += 2
                continue
            if x == 0xD9:
                return j + 2
            i = j                                    # another marker (e.g. a further scan)
            break


def camera_frames(camera, ffmpeg, seconds, size="3840x2160"):
    """Yield the camera's JPEG frames as bytes, exactly as sent (no decode)."""
    cmd = [capture.find_ffmpeg(ffmpeg), "-hide_banner", "-loglevel", "error"] + capture.camera_input(camera, size) +           (["-t", str(seconds)] if seconds else []) + ["-c:v", "copy", "-bsf:v", "mjpeg2jpeg", "-f", "image2pipe", "pipe:1"]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    buf = bytearray()
    try:
        while True:
            chunk = p.stdout.read(1 << 20)
            if not chunk:
                break
            buf += chunk
            while True:
                a = buf.find(SOI)
                if a < 0:
                    buf.clear()
                    break
                e = _frame_end(buf, a)
                if e == -1:                          # wait for more bytes
                    if a:
                        del buf[:a]
                    break
                if e == -2:                          # garbage: skip this SOI
                    del buf[:a + 2]
                    continue
                yield bytes(buf[a:e])
                del buf[:e]
    finally:
        p.kill()
        err = p.stderr.read().decode(errors="replace").strip()
        if p.wait() not in (0, 1, -9, 9) and err:
            print("ffmpeg:", err[-300:], file=sys.stderr)


def replay_frames(d, fps):
    """A recorded sweep, released at the camera's rate."""
    frames = sorted(glob.glob(os.path.join(d, "cam_*.jpg")))
    t0 = time.perf_counter()
    for i, f in enumerate(frames):
        wait = t0 + i / fps - time.perf_counter()
        if wait > 0:
            time.sleep(wait)
        with open(f, "rb") as fh:
            yield fh.read()


# ------------------------------------------------------------------ live analysis
def window_now(per_frame, fps, window_s, panel_mm, focal):
    """Crosstalk per lens over the newest window_s of frames (same rule as the sweep report)."""
    n = int(round(window_s * fps))
    part = per_frame[-n:]
    out = {}
    for lens in "LR":
        ab = []
        for pat in "AB":
            v = [r["xt"] for frs in part for r in frs if r["lens"] == lens and r["pattern"] == pat and r["xt"] is not None]
            ab.append(float(np.median(v)) if v else None)
        out[lens] = None if None in ab else float(np.mean(ab))
    pos = []
    for frs in part:
        ps = [sweep.lens_position(r["pattern"], r["seen"], r["corners"], focal, r["size"], panel_mm) for r in frs
              if len(r["corners"]) >= sweep.MIN_POSE_MARKERS]
        ps = [p for p in ps if p is not None]
        if ps:
            pos.append(np.mean(ps, axis=0))
    out["camera"] = np.median(pos, axis=0) if pos else None
    return out


def state_of(L, R, limit):
    if L is None or R is None:
        vals = [v for v in (L, R) if v is not None]
        return "2D (tracker lost the camera)" if vals and vals[0] > 200 else "not readable"
    if min(L, R) > 200:
        return "EYES SWAPPED"
    if min(L, R) < 30 and max(L, R) > 200:
        return "2D (tracker lost the camera)"
    return "3D ok" if max(L, R) <= limit else "3D, HIGH crosstalk"


def _reflected(r):
    """True when a lens record has a reflection on its black row (sweep.reflection_segments)."""
    if r.get("xt") is None or not r.get("seg"):
        return False
    hit = sweep.reflection_segments(r["seg"])
    return bool(hit)


def _lens_views(im, recs, squeeze, sub=4, out_w=900):
    """{lens: (straightened rows image, pattern, reflection)} from one decoded frame on the GPU."""
    small = im[::sub, ::sub].get()
    if gpu_frames._bgr() == 0:                  # nvJPEG gives RGB
        small = small[:, :, ::-1]
    small = np.ascontiguousarray(small)
    half = small.shape[1] // 2
    out = {}
    by = {r["lens"]: r for r in recs}
    for lens in "LR":
        part = np.ascontiguousarray(small[:, :half] if lens == "L" else small[:, half:])
        raw = cv2.resize(part, (int(part.shape[1] * squeeze), part.shape[0]), interpolation=cv2.INTER_AREA)
        r = by.get(lens)
        if r is None:                            # screen not found in this lens: soft enough that no marker reads
            out[lens] = (None, None, False, guide.blurred(raw))
            continue
        H_raw = np.diag([1.0 / squeeze, 1.0, 1.0]) @ r["H"]
        out[lens] = (guide.lens_rows_view(part, H_raw, sub, out_w), r["pattern"], _reflected(r),
                     guide.blank_markers(raw, H_raw, sub, squeeze))
    return out


def run(source, fps, window_s, save, panel_mm, limit, squeeze, focal_guess, live_guide=None):
    """live_guide: a guide.LiveGuide (the strip, lens views and spoken cues), or None."""
    gpu_frames.warm()
    st = gpu_flow.Stream(squeeze)
    q = queue.Queue(maxsize=8)                 # frames waiting for the GPU; full = we are behind
    stats = {"in": 0, "dropped": 0, "done": False}
    if save:
        os.makedirs(save, exist_ok=True)
        for f in glob.glob(os.path.join(save, "cam_*.jpg")):
            os.remove(f)
    wq = queue.Queue()

    def writer():                               # raw bytes to disk, no pixel work
        while True:
            item = wq.get()
            if item is None:
                return
            i, data = item
            with open(os.path.join(save, f"cam_{i + 1:04d}.jpg"), "wb") as fh:
                fh.write(data)

    def reader():
        for data in source:
            i = stats["in"]
            stats["in"] += 1
            if save:
                wq.put((i, data))
            try:
                q.put_nowait((i, data))
            except queue.Full:                  # never stall the camera: drop, and count it
                stats["dropped"] += 1
        stats["done"] = True

    wt = threading.Thread(target=writer, daemon=True) if save else None
    if wt:
        wt.start()
    rt = threading.Thread(target=reader, daemon=True)
    rt.start()

    per_frame = {}                              # camera frame index -> records
    refl = {}                                   # camera frame index -> (lens records with a reflection, lens records)
    last_im, last_recs = None, []
    focals = []                                 # focal length from the screen's shape (as the report does)
    focal = focal_guess
    dropped_at_tick = 0
    t_start, last_print, n_done, busy = time.perf_counter(), 0.0, 0, 0.0
    from concurrent.futures import ThreadPoolExecutor
    ex = ThreadPoolExecutor(2)
    print(f"{'time':>6} {'L %':>7} {'R %':>7}  {'camera x/y/dist mm':<22} {'weave':<30} {'behind':>6} {'dropped':>7} {'GPU ms/frame':>12}")
    while not (stats["done"] and q.empty()):
        try:
            batch = [q.get(timeout=0.2)]
        except queue.Empty:
            continue
        while len(batch) < 4 and not q.empty():    # catch up in small batches
            batch.append(q.get_nowait())
        t0 = time.perf_counter()
        ims = gpu_frames._decode([d for _, d in batch], ex)
        slots = [None if im is None else st.frame(im) for im in ims]
        got = st.flush()
        busy += time.perf_counter() - t0
        for (i, _), j, im in zip(batch, slots, ims):
            per_frame[i] = [] if j is None else got[j]
            if len(focals) < 300:
                for r in per_frame[i]:
                    focals += sweep.focal_from_homography(r["H"], r["size"])
                if len(focals) >= 10:
                    focal = float(np.median(focals))
            if live_guide is not None:
                rs = [r for r in per_frame[i] if r.get("xt") is not None]
                refl[i] = (sum(_reflected(r) for r in rs), len(rs))
                if per_frame[i]:
                    last_im, last_recs = im, per_frame[i]
        n_done += len(batch)
        now = time.perf_counter() - t_start
        if now - last_print >= 0.25:
            last_print = now
            seq = [per_frame.get(i, []) for i in range(max(per_frame) + 1)]
            w = window_now(seq, fps, window_s, panel_mm, focal)
            fmt = lambda v: "   --" if v is None else (">999" if v > 999 else f"{v:6.1f}")  # noqa: E731
            cam = w["camera"]
            cams = "" if cam is None else f"{cam[0]:+5.0f} {cam[1]:+5.0f} {cam[2]:5.0f}"
            print(f"{max(per_frame) / fps:6.2f} {fmt(w['L']):>7} {fmt(w['R']):>7}  {cams:<22} "
                  f"{state_of(w['L'], w['R'], limit):<30} {q.qsize():>6} {stats['dropped']:>7} "
                  f"{1000 * busy / max(1, n_done):12.1f}", flush=True)
            if live_guide is not None:
                top = max(per_frame)
                recent = [refl.get(k, (0, 0)) for k in range(max(0, top - int(fps) + 1), top + 1)]
                n_ref, n_all = sum(a for a, _ in recent), sum(b for _, b in recent)
                seen = any(per_frame.get(k) for k in range(max(0, top - int(fps / 2) + 1), top + 1))
                views = {}
                if last_im is not None and seen:
                    try:
                        for lens, (img, pat, rf, cam_img) in _lens_views(last_im, last_recs, squeeze).items():
                            views[lens] = (img, w[lens], pat, rf, cam_img)
                    except Exception as e:  # noqa: BLE001  a view that cannot be drawn must not stop the run
                        print("lens view:", e, file=sys.stderr)
                behind = q.qsize() >= 4 or stats["dropped"] > dropped_at_tick
                dropped_at_tick = stats["dropped"]
                cue = live_guide.tick(top / fps, w["L"], w["R"], cam, n_ref / n_all if n_all else 0.0, seen, views,
                                      behind)
                if cue:
                    print(f"       cue: {cue}", flush=True)
    wall = time.perf_counter() - t_start
    if wt:
        wq.put(None)
        wt.join()
    n = max(per_frame) + 1 if per_frame else 0
    seq = [per_frame.get(i, []) for i in range(n)]
    rep = sweep.analyse_records(seq, fps, window_s, panel_mm)
    if live_guide is not None:
        rep["guide"] = live_guide.close()
    rep["live"] = {"frames_in": stats["in"], "frames_analysed": n_done, "dropped": stats["dropped"],
                   "gpu_ms_per_frame": round(1000 * busy / max(1, n_done), 2), "wall_s": round(wall, 2),
                   "screen_searches": st.acquisitions}
    if "error" not in rep:
        ok, why = sweep.judge(rep, limit)
        rep["passed"], rep["summary"] = ok, why
    print(f"\n{stats['in']} frames in {wall:.1f} s, {n_done} analysed, {stats['dropped']} dropped, "
          f"{1000 * busy / max(1, n_done):.1f} ms GPU work per frame (camera gives one every {1000 / fps:.1f} ms)")
    print(("PASS " if rep.get("passed") else "FAIL ") + rep.get("summary", rep.get("error", "")))
    if save:
        with open(os.path.join(save, "sweep_report.json"), "w") as f:
            json.dump(rep, f, indent=2, default=float)
        sweep.plot(rep, os.path.join(save, "sweep.png"), limit)
    return rep



def main():
    ap = argparse.ArgumentParser(description="Weave QA live crosstalk (NVIDIA GPU)")
    ap.add_argument("--camera", default="SpatialLabs Eyes")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (0 = until Ctrl+C)")
    ap.add_argument("--replay", help="feed a recorded sweep folder (cam_*.jpg) at --fps instead of the camera")
    ap.add_argument("--fps", type=float, default=30.0)
    ap.add_argument("--window-s", type=float, default=0.5)
    ap.add_argument("--save", help="keep the frames + write the sweep report here")
    ap.add_argument("--panel-mm", default="344.2x193.6")
    ap.add_argument("--max-crosstalk", type=float, default=15.0)
    ap.add_argument("--squeeze", type=float, default=sweep.SQUEEZE)
    ap.add_argument("--focal-px", type=float, default=2500.0, help="camera focal length until it is measured from the screen (first ~10 lens frames)")
    guide.add_guide_args(ap)
    a = ap.parse_args()
    pw, ph = (float(v) for v in a.panel_mm.lower().split("x"))
    src = replay_frames(a.replay, a.fps) if a.replay else camera_frames(a.camera, a.ffmpeg, a.seconds)
    try:
        run(src, a.fps, a.window_s, a.save, (pw, ph), a.max_crosstalk, a.squeeze, a.focal_px,
            guide.make_guide(a, a.max_crosstalk))
    except KeyboardInterrupt:
        print("stopped")


if __name__ == "__main__":
    main()
