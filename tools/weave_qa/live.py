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
import proc  # noqa: E402
import sweep  # noqa: E402

SOI, EOI = b"\xff\xd8", b"\xff\xd9"
# A camera that goes quiet without ending (a USB or driver hang, ffmpeg stuck on a corrupt
# stream) must end the run, or a rig left running waits forever with no message.
CAMERA_STALL_S = 10.0                           # no frame for this long after the first one
FIRST_FRAME_S = 30.0                            # opening the camera can take a while
FOCAL_PX = 2600.0                               # SpatialLabs Eyes focal length, px (median of the Nov 30 / Dec 1 runs)


# ------------------------------------------------------------------ frame sources (bytes only)
def _frame_end(buf, a, scan_from=0):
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
        # Entropy-coded data: there a 0xFF is always followed by 0x00 (stuffing) or a restart marker,
        # so the first FF D9 is the end of the image. One search in C: stepping through every 0xFF
        # in Python cost ~30 ms of CPU per 4K frame and starved the analysis of Python's lock.
        j = buf.find(EOI, max(i + 2 + L, scan_from))
        return -1 if j < 0 else j + 2


class CameraStalled(RuntimeError):
    """The camera source sent nothing for too long without ending."""


class SourceStopped(RuntimeError):
    """The camera source failed part-way; .report is what was measured until then."""

    def __init__(self, message, report):
        super().__init__(message)
        self.report = report


class CameraFrames:
    """camera_frames as an iterable that can also be killed from another thread: a camera that has
    stopped sending would otherwise keep ffmpeg (and the camera) until its -t ran out, because the
    reader only closes the source when the next frame arrives (review on #2988)."""

    def __init__(self, camera, ffmpeg, seconds, size="3840x2160"):
        self.args = (camera, ffmpeg, seconds, size)
        self.proc = None
        self.killed = False

    def __iter__(self):
        return camera_frames(*self.args, owner=self)

    def kill(self):
        self.killed = True
        p = self.proc
        if p is not None and p.poll() is None:
            p.kill()


def camera_frames(camera, ffmpeg, seconds, size="3840x2160", owner=None):
    """Yield the camera's JPEG frames as bytes, exactly as sent (no decode). owner: a CameraFrames
    that is given the ffmpeg process, so it can kill it."""
    cmd = [capture.find_ffmpeg(ffmpeg), "-hide_banner", "-loglevel", "error"] + capture.camera_input(camera, size) +           (["-t", str(seconds)] if seconds else []) + ["-c:v", "copy", "-bsf:v", "mjpeg2jpeg", "-f", "image2pipe", "pipe:1"]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    if owner is not None:
        owner.proc = p
        if owner.killed:                             # killed before ffmpeg started
            p.kill()
    buf = bytearray()
    scan = 0                                         # bytes of the frame at buf[0] already searched for its end
    ended = False                                    # ffmpeg closed its output (vs. the caller stopping us)
    try:
        while True:
            chunk = p.stdout.read(1 << 20)           # the pipe gives ~32 KB at a time: ~37 reads per 4K frame
            if not chunk:
                ended = True
                break
            buf += chunk
            while True:
                a = buf.find(SOI)
                if a < 0:
                    # Keep a trailing FF: it can be the first byte of the next frame's FF D8, split
                    # across two reads (review on #2906); dropping it would lose that whole frame.
                    keep = buf[-1:] == SOI[:1]
                    buf.clear()
                    if keep:
                        buf += SOI[:1]
                    scan = 0
                    break
                if a:
                    del buf[:a]
                    scan = 0
                e = _frame_end(buf, 0, max(scan - 1, 0))  # search only what arrived since (one byte back:
                if e == -1:                          # an FF D9 split across two reads)
                    scan = len(buf)
                    break
                if e == -2:                          # garbage: skip this SOI
                    del buf[:2]
                    scan = 0
                    continue
                yield bytes(buf[:e])
                del buf[:e]
                scan = 0
    finally:
        if p.poll() is None:
            p.kill()
        err = p.stderr.read().decode(errors="replace").strip()
        rc = p.wait()
        for pipe in (p.stdout, p.stderr):
            if hasattr(pipe, "close"):
                pipe.close()
        if not ended and rc not in (0, 1, -9, 9) and err:
            print("ffmpeg:", err[-300:], file=sys.stderr)
    # ffmpeg ended by itself: a non-zero code is a camera that is missing, busy or failed, which
    # must stop the run as "could not run", not end it quietly as if the camera had been clean
    # (review on #2906). A caller that stops early never gets here.
    if rc != 0 and not (owner is not None and owner.killed):
        raise RuntimeError(f"ffmpeg exited with code {rc}" + (f": {err[-300:]}" if err else ""))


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
        ab, seen = [], 0
        for pat in "AB":
            rs = [r for frs in part for r in frs if r["lens"] == lens and r["pattern"] == pat]
            seen += len(rs)
            v = [r["xt"] for r in rs if r["xt"] is not None]
            ab.append(float(np.median(v)) if v else None)
        out[lens] = None if None in ab else float(np.mean(ab))
        # why there is no number: a missing value is "no reading", never "bad"
        if out[lens] is not None:
            out[lens + "_why"] = None
        elif ab[0] is not None or ab[1] is not None:            # one pattern read: show it, marked
            pat = "A" if ab[0] is not None else "B"
            out[lens + "_why"] = (f"{pat} only", ab[0] if ab[0] is not None else ab[1])
        elif seen:
            out[lens + "_why"] = ("no clean read", None)        # screen found; segments clipped/dim/failed check
        else:
            out[lens + "_why"] = ("screen not seen", None)
    pos = []
    for frs in part:
        ps = [sweep.lens_position(r["pattern"], r["seen"], r["corners"], focal, r["size"], panel_mm, r["lens"]) for r in frs
              if len(r["corners"]) >= sweep.MIN_POSE_MARKERS]
        ps = [p for p in ps if p is not None]
        if ps:
            pos.append(np.mean(ps, axis=0))
    out["camera"] = np.median(pos, axis=0) if pos else None
    return out


def newest_frames(per_frame, top, fps, window_s):
    """The newest window_s of frames, oldest first, as window_now needs them: the live loop's work per
    update stays the same however long the run is (the whole run was rebuilt every update, so an
    hours-long run slowed down and dropped more frames by the hour)."""
    n = int(round(window_s * fps))
    return [per_frame.get(i, []) for i in range(max(0, top - n + 1), top + 1)]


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


def _small_frame(im, sub=4):
    """Newest camera frame shrunk on the GPU (each output pixel the mean of a sub x sub block, so
    the preview is as sharp as the camera; keeping every sub-th pixel aliased and looked blurry),
    as host BGR (for the guide's lens views)."""
    h, w = (im.shape[0] // sub) * sub, (im.shape[1] // sub) * sub
    blk = im[:h, :w].reshape(h // sub, sub, w // sub, sub, -1).astype(gpu_frames._cp.float32)
    small = (blk.mean(axis=(1, 3)) + 0.5).astype(gpu_frames._cp.uint8).get()
    if gpu_frames._bgr() == 0:                  # nvJPEG gives RGB
        small = small[:, :, ::-1]
    return np.ascontiguousarray(small)


def write_csv(rep, folder, limit):
    """The run's raw numbers as CSV beside the report (export.py); never fails the run."""
    try:
        import export
        export.write_all(rep, folder, limit=limit)
    except Exception as e:  # noqa: BLE001
        print(f"CSV export skipped: {e}")


KEEP_FRAMES = ("all", "failed", "none")


def drop_frames(save):
    """Delete a run's saved camera frames (cam_*.jpg); the report, chart and CSV stay."""
    for f in glob.glob(os.path.join(save, "cam_*.jpg")):
        try:
            os.remove(f)
        except OSError:
            pass


def keep_from(save, first):
    """Drop the saved frames before the recording started and number the rest from 1, as if the
    recording had started there (the report reads cam_0001.jpg as the first window's frame)."""
    names = sorted(glob.glob(os.path.join(save, "cam_*.jpg")), key=lambda p: int(os.path.basename(p)[4:-4]))
    for p in names:                             # ascending: each new name is already free
        k = int(os.path.basename(p)[4:-4])
        if k <= first:
            os.remove(p)
        else:
            os.replace(p, os.path.join(save, f"cam_{k - first:04d}.jpg"))


def run(source, fps, window_s, save, panel_mm, limit, squeeze, focal_guess, live_guide=None, every=1,
        gate=None, record_s=None, stall_s=CAMERA_STALL_S, first_frame_s=FIRST_FRAME_S, keep_frames="all"):
    """live_guide: a guide.LiveGuide (the strip, lens views and spoken cues), or None.
    every: analyse every Nth camera frame live (2 = half the GPU work, for headroom next to the QA
    app and the tracker); with save, every frame is still kept for the report.
    gate: a preflight.StartGate: nothing counts until it says the camera is in place (the guide
    steers there meanwhile); then record_s seconds are recorded and the source is stopped. The
    frames before are dropped from the analysis and from save. A gate that gives up raises
    preflight.CannotRun with its reason.
    stall_s / first_frame_s: no frame for this long (before the first frame: first_frame_s) stops
    the source and ends the run as a source failure, with the partial report.
    keep_frames (with save): "all" keeps every camera frame; "failed" keeps them only when the run
    did not pass (a 24/7 rig writes ~44 GB of frames an hour); "none" never writes them. The
    report, chart and CSV are written in every case."""
    if keep_frames not in KEEP_FRAMES:
        raise ValueError(f"keep_frames must be one of {', '.join(KEEP_FRAMES)}")
    frames_on = bool(save) and keep_frames != "none"
    gpu_frames.warm()
    st = gpu_flow.Stream(squeeze, retry_wait=5)          # lost screen: search 5x a second per lens
    q = queue.Queue(maxsize=2)                 # frames waiting for the GPU; full = we are behind
    stats = {"in": 0, "dropped": 0, "done": False, "error": None, "stop": False, "stop_idx": None,
             "last_frame_t": time.monotonic()}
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
        # done must be set however the source ends (ffmpeg missing, the camera gone, Popen
        # failing), or the loop below waits forever with no message (review on #2906)
        try:
            _read()
        except BaseException as e:  # noqa: BLE001  handed back to the caller below
            stats["error"] = e
        finally:
            stats["done"] = True

    def _read():
        for data in source:
            i = stats["in"]
            if stats["stop"] or (stats["stop_idx"] is not None and i >= stats["stop_idx"]):
                if hasattr(source, "close"):
                    source.close()              # a camera: ffmpeg is killed now, not at garbage collection
                break
            if i == 0:
                stats["first_epoch_s"] = time.time()   # the epoch clock a state_log.json may use
            stats["last_frame_t"] = time.monotonic()
            stats["in"] += 1
            if frames_on:
                wq.put((i, data))
            if i % every:
                continue
            while True:                         # never stall the camera, and always work on the NEWEST
                try:                            # frames: when behind, the oldest waiting one is dropped
                    q.put_nowait((i, data))     # (dropping the new one instead kept the analysis a
                    break                       # quarter of a second behind the camera)
                except queue.Full:
                    try:
                        q.get_nowait()
                        stats["dropped"] += 1
                    except queue.Empty:
                        pass

    def stop_source():
        stats["stop"] = True
        if hasattr(source, "kill"):
            source.kill()                       # a camera that sends nothing more must not keep ffmpeg
        rt.join(5)                              # otherwise the reader closes the source on its next frame

    wt = threading.Thread(target=writer, daemon=True) if frames_on else None
    if wt:
        wt.start()
    rt = threading.Thread(target=reader, daemon=True)
    rt.start()

    per_frame = {}                              # camera frame index -> records
    top = -1                                    # newest frame index in per_frame
    refl = {}                                   # camera frame index -> (lens records with a reflection, lens records)
    last_im, last_recs = None, []
    focal = focal_guess                         # fixed: estimates from a few frames scatter 1.7k..4.5k px
    go_idx = 0 if gate is None else None        # first frame of the recording
    last_gate = -1.0
    dropped_at_tick = 0
    last_guide = 0.0
    t_start, last_print, n_done, busy = time.perf_counter(), 0.0, 0, 0.0
    from concurrent.futures import ThreadPoolExecutor
    ex = ThreadPoolExecutor(2)
    print(f"{'time':>6} {'L %':>7} {'R %':>7}  {'camera x/y/dist mm':<22} {'weave':<30} {'behind':>6} {'dropped':>7} {'GPU ms/frame':>12}")
    while not (stats["done"] and q.empty()):
        try:
            batch = [q.get(timeout=0.2)]
        except queue.Empty:
            quiet = time.monotonic() - stats["last_frame_t"]
            limit_s = stall_s if stats["in"] else first_frame_s
            if not stats["done"] and quiet > limit_s:
                stats["error"] = CameraStalled(f"no frame from the camera for {limit_s:.0f} s")
                stop_source()
                stats["done"] = True             # a reader stuck in a read that never returns
            continue
        while len(batch) < 4:                      # catch up in small batches
            try:
                batch.append(q.get_nowait())
            except queue.Empty:                    # the reader may drop the last one meanwhile
                break
        t0 = time.perf_counter()
        ims = gpu_frames._decode([d for _, d in batch], ex)
        slots = [None if im is None else st.frame(im) for im in ims]
        got = st.flush()
        busy += time.perf_counter() - t0
        for (i, _), j, im in zip(batch, slots, ims):
            per_frame[i] = [] if j is None else got[j]
            top = max(top, i)
            if (live_guide is not None and live_guide.reflections) or go_idx is None:
                rs = [r for r in per_frame[i] if r.get("xt") is not None]   # off unless asked for, or the
                refl[i] = (sum(_reflected(r) for r in rs), len(rs))        # start gate's room check
            if live_guide is not None and im is not None:   # the lens pictures always show the newest frame
                last_im, last_recs = im, per_frame[i]
        n_done += len(batch)
        now = time.perf_counter() - t_start
        if go_idx is None and now - last_gate >= 0.1:
            last_gate = now
            gw = window_now(newest_frames(per_frame, top, fps, window_s), fps, window_s, panel_mm, focal)
            recent = [refl.get(k, (0, 0)) for k in range(max(0, top - int(fps) + 1), top + 1)]
            n_ref, n_all = sum(a for a, _ in recent), sum(b for _, b in recent)
            seen = any(per_frame.get(k) for k in range(max(0, top - int(fps / 2) + 1), top + 1))
            st_ = guide.state_key(gw["L"], gw["R"], limit) if seen else "noscreen"
            try:
                verdict = gate.tick(top / fps, st_, gw["camera"], n_ref / n_all if n_all else 0.0,
                                    {k: gw.get(k + "_why") for k in "LR"})
            except Exception as e:
                e.gate = gate.summary()             # what the camera did until it gave up
                stop_source()
                if wt:
                    wq.put(None)
                    wt.join()
                    for f in glob.glob(os.path.join(save, "cam_*.jpg")):   # only positioning: ~1 GB a
                        os.remove(f)                                       # minute of 4K frames
                if live_guide is not None:
                    live_guide.close()
                ex.shutdown(wait=False)
                raise
            if verdict == "go":
                go_idx = top + 1
                if record_s:
                    stats["stop_idx"] = go_idx + int(round(record_s * fps))
                from preflight import start_label
                g = gate.summary()
                print(f"       {start_label(g).upper()} after {g['waited_s']} s: RECORDING {record_s or 0:g} s "
                      f"from frame {go_idx}", flush=True)
                if live_guide is not None:
                    live_guide.start_recording()
        since = now - last_guide
        # the guide takes the analysis' spare time: up to 30 updates a second while the analysis keeps
        # up with the camera, never fewer than 10 (the old fixed rate) while frames are waiting
        if live_guide is not None and per_frame and since >= live_guide.period and (q.empty() or since >= 0.1):
            last_guide = now
            gw = window_now(newest_frames(per_frame, top, fps, window_s), fps, window_s, panel_mm, focal)
            recent = [refl.get(k, (0, 0)) for k in range(max(0, top - int(fps) + 1), top + 1)]
            n_ref, n_all = sum(a for a, _ in recent), sum(b for _, b in recent)
            seen = any(per_frame.get(k) for k in range(max(0, top - int(fps / 2) + 1), top + 1))
            frame = None
            if last_im is not None:
                try:
                    frame = (_small_frame(last_im), [{k: r[k] for k in ("lens", "pattern", "H")} | {"refl": live_guide.reflections and _reflected(r)}
                                                     for r in last_recs], squeeze)
                except Exception as e:  # noqa: BLE001  a view that cannot be drawn must not stop the run
                    print("lens view:", e, file=sys.stderr)
            behind = stats["dropped"] > dropped_at_tick
            dropped_at_tick = stats["dropped"]
            cue = live_guide.tick(top / fps, gw["L"], gw["R"], gw["camera"], n_ref / n_all if n_all else 0.0, seen,
                                  frame, behind, why={k: gw.get(k + "_why") for k in "LR"})
            if cue:
                print(f"       cue: {cue}", flush=True)
        if now - last_print >= 0.25:
            last_print = now
            w = window_now(newest_frames(per_frame, top, fps, window_s), fps, window_s, panel_mm, focal)
            fmt = lambda v: "   --" if v is None else (">999" if v > 999 else f"{v:6.1f}")  # noqa: E731
            cam = w["camera"]
            cams = "" if cam is None else f"{cam[0]:+5.0f} {cam[1]:+5.0f} {cam[2]:5.0f}"
            print(f"{top / fps:6.2f} {fmt(w['L']):>7} {fmt(w['R']):>7}  {cams:<22} "
                  f"{state_of(w['L'], w['R'], limit):<30} {q.qsize():>6} {stats['dropped']:>7} "
                  f"{1000 * busy / max(1, n_done):12.1f}", flush=True)
    wall = time.perf_counter() - t_start
    if wt:
        wq.put(None)
        wt.join()
    if stats["error"] is not None and stats["in"] == 0:
        if live_guide is not None:
            live_guide.close()
        raise RuntimeError(f"the camera source failed before the first frame: {stats['error']}") from stats["error"]
    if go_idx is None:                              # the source ended while waiting for the camera
        if live_guide is not None:
            live_guide.close()
        import preflight
        raise preflight.CannotRun("place", "the camera source ended before the camera was in place "
                                  f"({gate.where(None, 'unknown')})" if stats["error"] is None else
                                  f"the camera source stopped while waiting: {stats['error']}",
                                  "hold the camera at the target distance, at the screen's centre")
    if frames_on and go_idx:
        keep_from(save, go_idx)
    n = max(per_frame) + 1 if per_frame else 0
    seq = [per_frame.get(i, []) for i in range(go_idx, n)]
    rep = sweep.analyse_records(seq, fps, window_s, panel_mm)
    if gate is not None:
        rep["start_gate"] = gate.summary() | {"first_frame": go_idx}
    if live_guide is not None:
        rep["guide"] = live_guide.close()
    # what an outside log's times convert with (paired.py): when frame 0 arrived, and where the
    # analysed part starts (the start gate's wait is cut off before it)
    rep["clock"] = {"first_frame_epoch_s": stats.get("first_epoch_s"), "analysed_from_frame": go_idx or 0,
                    "fps": fps}
    rep["live"] = {"frames_in": stats["in"], "frames_analysed": n_done, "dropped": stats["dropped"], "keep_frames": keep_frames,
                   "gpu_ms_per_frame": round(1000 * busy / max(1, n_done), 2), "wall_s": round(wall, 2),
                   "screen_searches": st.acquisitions}
    if stats["error"] is not None:                  # failed part-way: keep what was read, say why it stopped
        rep["source_error"] = f"the camera source stopped after {stats['in']} frames: {stats['error']}"
        rep["acquisition"] = "failed"
        rep["passed"], rep["summary"] = False, rep["source_error"]
    elif "error" not in rep:
        ok, why = sweep.judge(rep, limit)
        rep["passed"], rep["summary"] = ok, why
    rep["live"]["frames_kept"] = frames_on and not (keep_frames == "failed" and rep.get("passed"))
    print(f"\n{stats['in']} frames in {wall:.1f} s, {n_done} analysed, {stats['dropped']} dropped, "
          f"{1000 * busy / max(1, n_done):.1f} ms GPU work per frame (camera gives one every {1000 / fps:.1f} ms)")
    print(("PASS " if rep.get("passed") else "FAIL ") + rep.get("summary", rep.get("error", "")))
    if save:
        with open(os.path.join(save, "sweep_report.json"), "w") as f:
            json.dump(rep, f, indent=2, default=float)
        sweep.plot(rep, os.path.join(save, "sweep.png"), limit)
        write_csv(rep, save, limit)
        if frames_on and not rep["live"]["frames_kept"]:
            drop_frames(save)
    if stats["error"] is not None:
        # An incomplete run is never a verdict (review on #2906): the partial report is saved and
        # carried on the error, and the caller exits "could not run".
        raise SourceStopped(rep["source_error"], rep) from stats["error"]
    return rep



def main():
    ap = argparse.ArgumentParser(description="Weave QA live crosstalk (NVIDIA GPU)")
    ap.add_argument("--camera", default="SpatialLabs Eyes")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (0 = until Ctrl+C)")
    ap.add_argument("--replay", help="feed a recorded sweep folder (cam_*.jpg) at --fps instead of the camera")
    ap.add_argument("--fps", type=float, default=30.0)
    ap.add_argument("--every", type=int, default=1, help="analyse every Nth frame live (all are saved)")
    ap.add_argument("--window-s", type=float, default=0.5)
    ap.add_argument("--save", help="keep the frames + write the sweep report here")
    ap.add_argument("--panel-mm", default="344.2x193.6")
    ap.add_argument("--max-crosstalk", type=float, default=15.0)
    ap.add_argument("--squeeze", type=float, default=sweep.SQUEEZE)
    ap.add_argument("--focal-px", type=float, default=FOCAL_PX, help="camera focal length for the live position "
                    "(SpatialLabs Eyes: median of 14 recordings; the report re-estimates it from the whole run)")
    guide.add_guide_args(ap)
    ap.add_argument("--pin", action="store_true",
                    help="high priority on the performance cores (measured no gain with the SR tracker running: 571/600 frames pinned vs 591/600 not)")
    a = ap.parse_args()
    proc.keep_awake()                                  # no sleep / screen-off during a run
    if a.pin:
        print("process:", proc.pin_performance())
    pw, ph = (float(v) for v in a.panel_mm.lower().split("x"))
    src = replay_frames(a.replay, a.fps) if a.replay else CameraFrames(a.camera, a.ffmpeg, a.seconds)
    try:
        run(src, a.fps, a.window_s, a.save, (pw, ph), a.max_crosstalk, a.squeeze, a.focal_px,
            guide.make_guide(a, a.max_crosstalk), a.every)
    except KeyboardInterrupt:
        print("stopped")


if __name__ == "__main__":
    main()
