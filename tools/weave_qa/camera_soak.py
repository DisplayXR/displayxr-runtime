"""Keep the stereo camera streaming for hours and log whether frames keep arriving.

Battery test: the camera does not report its charge over USB, so the signal is when the
stream stops. One line per minute: frames, fps, longest gap between frames. A stopped
stream is retried every 10 s, and every stop and restart is logged with its time.

  python camera_soak.py --hours 3 [--camera "SpatialLabs Eyes"] [--log soak.log]
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import live  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--hours", type=float, default=3.0)
    ap.add_argument("--camera", default="SpatialLabs Eyes")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--log", default="camera_soak.log")
    a = ap.parse_args()
    end = time.time() + a.hours * 3600
    f = open(a.log, "a", buffering=1)

    def log(s):
        line = time.strftime("%Y-%m-%d %H:%M:%S ") + s
        print(line, flush=True)
        f.write(line + "\n")

    log(f"soak start: {a.camera}, {a.hours} h")
    streaming_since = None
    total = 0
    while time.time() < end:
        n, gap, last, t_min = 0, 0.0, None, time.time()
        try:
            for _ in live.camera_frames(a.camera, a.ffmpeg, None):
                now = time.time()
                if streaming_since is None:
                    streaming_since = now
                    log("stream up")
                if last is not None:
                    gap = max(gap, now - last)
                last = now
                n += 1
                total += 1
                if now - t_min >= 60:
                    log(f"frames {n}  fps {n / (now - t_min):.1f}  longest gap {gap * 1000:.0f} ms  total {total}")
                    n, gap, t_min = 0, 0.0, now
                if now >= end:
                    break
        except Exception as e:  # noqa: BLE001
            log(f"error: {e}")
        if time.time() >= end:
            break
        if streaming_since is not None:
            log(f"STREAM STOPPED after {(time.time() - streaming_since) / 60:.1f} min")
            streaming_since = None
        else:
            log("camera not available")
        time.sleep(10)
    log(f"soak end: total frames {total}")


if __name__ == "__main__":
    main()
