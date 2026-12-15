# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Grab frames from the stereo camera (DirectShow, through ffmpeg) as cam_NNNN.png.

The Acer SpatialLabs Eyes gives 3840x2160 side by side (left lens = left half) as MJPEG.
Its exposure cannot be locked, which is why the analysis calibrates every frame from the
pattern itself. ffmpeg comes from --ffmpeg, WEAVE_QA_FFMPEG or PATH.
"""
import glob
import os
import shutil
import subprocess


def find_ffmpeg(explicit=None):
    for candidate in (explicit, os.environ.get("WEAVE_QA_FFMPEG"), shutil.which("ffmpeg")):
        if candidate and os.path.isfile(candidate):
            return candidate
    raise FileNotFoundError("ffmpeg not found: pass --ffmpeg or set WEAVE_QA_FFMPEG")


def camera_input(camera="SpatialLabs Eyes", size="3840x2160", fps=30):
    """ffmpeg input options for the stereo camera's own MJPEG stream. A video file in place of the
    camera (sim.py) is played at its own rate (-re) and looped, so it behaves like the camera."""
    if os.path.isfile(camera):
        return ["-re", "-stream_loop", "-1", "-i", camera]
    return ["-f", "dshow", "-rtbufsize", "512M", "-vcodec", "mjpeg", "-video_size", size,
            "-framerate", str(fps), "-i", f"video={camera}"]


def capture(out_dir, seconds, camera="SpatialLabs Eyes", fps=4, ffmpeg=None, size="3840x2160", ext="png"):
    """Writes cam_0001.<ext> ... into out_dir (old ones removed); returns how many.
    ext="jpg" (high quality) keeps a long sweep to a few hundred MB instead of gigabytes."""
    os.makedirs(out_dir, exist_ok=True)
    for f in glob.glob(os.path.join(out_dir, "cam_*.*")):
        os.remove(f)
    if ext == "jpg" and fps >= 30:
        # every frame, exactly as the camera sent it: no decode, no re-encode, no CPU pixel work
        # (mjpeg2jpeg adds the standard Huffman tables MJPEG may leave out)
        cmd = [find_ffmpeg(ffmpeg), "-hide_banner", "-loglevel", "error", "-y"] + camera_input(camera, size) +               ["-t", str(seconds), "-c:v", "copy", "-bsf:v", "mjpeg2jpeg", os.path.join(out_dir, "cam_%04d.jpg")]
    else:
        cmd = [find_ffmpeg(ffmpeg), "-hide_banner", "-loglevel", "error", "-y"] + camera_input(camera, size) + [
               "-t", str(seconds), "-vf", f"fps={fps}"] + (["-q:v", "2"] if ext == "jpg" else []) + [os.path.join(out_dir, f"cam_%04d.{ext}")]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=seconds + 60)
    frames = len(glob.glob(os.path.join(out_dir, f"cam_*.{ext}")))
    if r.returncode != 0 or frames == 0:
        raise RuntimeError(f"camera capture failed ({camera!r}): {r.stderr.strip()[-400:]}")
    return frames
