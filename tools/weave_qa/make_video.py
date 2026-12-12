"""MP4 of a live guided run: the top strip (crosstalk, grid, cues) over the lens views, in run time.

    python make_video.py DUMP_DIR OUT.mp4 [--ffmpeg PATH] [--width 1920] [--fps 10]

DUMP_DIR is a --guide-dump folder (strip_NNNN.jpg, lens_NNNN.jpg, times.txt). The lens views are
camera pictures: a video with them is shared only when the run's owner says so.
"""
import argparse
import os
import subprocess
import sys

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture  # noqa: E402


def frames(dump):
    """[(t, strip path, lens path or None)] in run order."""
    out = []
    with open(os.path.join(dump, "times.txt")) as f:
        for line in f:
            n, t = line.split()
            s = os.path.join(dump, f"strip_{int(n):04d}.jpg")
            lv = os.path.join(dump, f"lens_{int(n):04d}.jpg")
            if os.path.exists(s):
                out.append((float(t), s, lv if os.path.exists(lv) else None))
    return sorted(out)


def compose(strip, lens, width):
    def fit(im):
        return cv2.resize(im, (width, max(2, int(round(im.shape[0] * width / im.shape[1])) // 2 * 2)),
                          interpolation=cv2.INTER_AREA)
    parts = [fit(strip)]
    if lens is not None:
        parts += [np.full((8, width, 3), 12, np.uint8), fit(lens)]
    return np.vstack(parts)


def make(dump, out, ffmpeg=None, width=1920, fps=10.0):
    fr = frames(dump)
    if not fr:
        raise SystemExit(f"no dumped updates in {dump}")
    first = compose(cv2.imread(fr[0][1]), cv2.imread(fr[0][2]) if fr[0][2] else None, width)
    h = first.shape[0] // 2 * 2
    cmd = [capture.find_ffmpeg(ffmpeg), "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo",
           "-pix_fmt", "bgr24", "-s", f"{width}x{h}", "-r", str(fps), "-i", "-", "-c:v", "libx264",
           "-pix_fmt", "yuv420p", "-crf", "20", "-movflags", "+faststart", out]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    t0, t1 = fr[0][0], fr[-1][0]
    j, cur, n = 0, None, 0
    for k in range(int((t1 - t0) * fps) + 1):          # run time: each output frame shows the newest update
        T = t0 + k / fps
        while j < len(fr) and fr[j][0] <= T + 1e-6:
            j += 1
            cur = None
        if cur is None:
            t, s, lv = fr[j - 1]
            img = compose(cv2.imread(s), cv2.imread(lv) if lv else None, width)
            cur = np.zeros((h, width, 3), np.uint8)
            cur[:min(h, img.shape[0])] = img[:h]
        p.stdin.write(cur.tobytes())
        n += 1
    p.stdin.close()
    if p.wait():
        raise SystemExit("ffmpeg failed")
    return n / fps


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dump")
    ap.add_argument("out")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--fps", type=float, default=10.0)
    a = ap.parse_args()
    secs = make(a.dump, a.out, a.ffmpeg, a.width, a.fps)
    print(f"{a.out}: {secs:.1f} s")


if __name__ == "__main__":
    main()
