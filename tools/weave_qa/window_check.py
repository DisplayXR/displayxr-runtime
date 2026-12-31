# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Is every browser window on the 3D panel woven right? A stereo camera answers, nobody looks.

Each window shows red to the left eye and blue to the right one. Seen through the camera, the
left lens must see red and the right lens blue, over the whole 3D area of every window.

    python tools/weave_qa/window_check.py --browser "C:\\...\\chrome.exe" --ffmpeg C:\\...\\ffmpeg.exe
    python tools/weave_qa/window_check.py --selftest          # no hardware
    python tools/weave_qa/window_check.py --restore           # after a run that was killed

Two passes, because each is blind to something:
  content  the page's own left picture is red and its right one blue: page, browser, runtime and
           weave together.
  pattern  the page shows plain grey to both eyes and LeiaSR draws red / blue itself
           ([Weaver] pattern = 1): weave, tracking and lens without the page. A window that stays
           grey did not take the pattern up (it says "other picture"), so that cannot pass.
content fails and pattern passes: page or browser. Both fail: weave, tracking or lens.

Controls come first: one window with the eyes swapped, one with the same picture for both eyes
and one with no 3D at all. If the camera does not report exactly those, the run is INVALID
(exit 2), whatever the other steps say.

What it cannot tell: comfort, picture quality, delay when the head moves, the colour of real
content, and whether the lens is on over a page with no 3D.

Exit code 0 = pass, 1 = a window failed, 2 = could not run or not valid.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

import cv2
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
DICT = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_4X4_50)
MAX_WINDOWS = 12                      # 4 markers each, 50 in the dictionary
GRID = (8, 5)                         # tiles per window, across x down
SDK = "https://cdn.jsdelivr.net/npm/@displayxr/inline3d@1.74.0/js/inline3d.js"
VIEWS = {"rb": ((255, 0, 0), (0, 0, 255)), "br": ((0, 0, 255), (255, 0, 0)),
         "rr": ((255, 0, 0), (255, 0, 0)), "grey": ((128, 128, 128), (128, 128, 128))}   # RGB
OK, SWAPPED, SAME, LEAK, OTHER, DARK, UNSEEN = (
    "ok", "eyes swapped", "same view in both eyes", "views mixed", "other picture", "dark", "not seen")


# ---- reading the camera ----------------------------------------------------------------------

def _patch(img, H, box, inset=0.2):
    """Mean light (linear BGR, 0-1) of a page rectangle seen by one lens; None when outside."""
    x, y, w, h = box
    x, y, w, h = x + w * inset, y + h * inset, w * (1 - 2 * inset), h * (1 - 2 * inset)
    pts = np.float32([[[x, y], [x + w, y], [x + w, y + h], [x, y + h]]])
    quad = cv2.perspectiveTransform(pts, H)[0]
    if (quad < 0).any() or (quad[:, 0] >= img.shape[1]).any() or (quad[:, 1] >= img.shape[0]).any():
        return None
    x0, y0 = np.floor(quad.min(0)).astype(int)
    x1, y1 = np.ceil(quad.max(0)).astype(int) + 1
    mask = np.zeros((y1 - y0, x1 - x0), np.uint8)
    cv2.fillConvexPoly(mask, np.round(quad - [x0, y0]).astype(np.int32), 1)
    crop = img[y0:y1, x0:x1]
    mask = mask[:crop.shape[0], :crop.shape[1]].astype(bool)
    if mask.sum() < 12:
        return None
    return ((crop[mask].astype(np.float64) / 255.0) ** 2.2).mean(0)


def find_markers(lens_img, detector):
    grey = cv2.cvtColor(lens_img, cv2.COLOR_BGR2GRAY)
    corners, ids, _ = detector.detectMarkers(grey)
    return {} if ids is None else {int(i): c[0] for i, c in zip(ids.ravel(), corners)}


def read_lens(img, found, page):
    """One lens, one window -> per tile (red share, blue share, green share), or None."""
    src, dst = [], []
    for c, (x, y, w, h) in enumerate(page["markers"]):
        seen = found.get(page["k"] * 4 + c)
        if seen is not None:
            src += [[x, y], [x + w, y], [x + w, y + h], [x, y + h]]
            dst += seen.tolist()
    if len(src) < 8:                  # two markers at least: one alone extrapolates badly
        return None
    H, _ = cv2.findHomography(np.float32(src), np.float32(dst), cv2.RANSAC, 4.0)
    if H is None:
        return None
    # Red, blue, white and black as this lens sees them now: the camera's exposure and colour
    # gains cannot be locked, so nothing is compared with a fixed colour.
    ref = {}
    for s in page["swatches"]:
        v = _patch(img, H, s["box"])
        if v is not None:
            ref.setdefault(s["name"], []).append(v)
    if len(ref) < 4:
        return None
    ref = {n: np.mean(v, 0) for n, v in ref.items()}
    black = ref["black"]
    red, blue, white = ref["red"] - black, ref["blue"] - black, ref["white"] - black
    green = np.maximum(white - red - blue, 1e-6)
    basis = np.stack([red, blue, green], 1)
    if red[2] < 0.01 or blue[0] < 0.01 or abs(np.linalg.det(basis)) < 1e-9:
        return None
    inv = np.linalg.inv(basis)
    cx, cy, cw, ch = page["canvas"]
    mx, my = cw * 0.02, ch * 0.04     # the picture's own edge is not judged
    nx, ny = GRID
    tw, th = (cw - 2 * mx) / nx, (ch - 2 * my) / ny
    out = []
    for j in range(ny):
        for i in range(nx):
            v = _patch(img, H, (cx + mx + i * tw, cy + my + j * th, tw, th), inset=0.08)
            out.append(None if v is None else np.maximum(inv @ (v - black), 0))
    return out


def tile_state(left, right, max_leak):
    """-> (state, leak): what one tile shows, and how much of the other view the worse lens sees."""
    if left is None or right is None:
        return UNSEEN, None
    if min(left.max(), right.max()) < 0.12:
        return DARK, None
    if max(left[2] / max(left.sum(), 1e-9), right[2] / max(right.sum(), 1e-9)) > 0.2:
        return OTHER, None            # green: neither view, e.g. grey, or an animation
    share_l, share_r = (v[1] / max(v[0] + v[1], 1e-9) for v in (left, right))   # blue share
    leak = max(share_l, 1 - share_r)
    if leak <= max_leak:
        return OK, leak
    if min(share_l, 1 - share_r) >= 1 - max_leak:
        return SWAPPED, leak
    if abs(share_l - share_r) < 0.2:
        return SAME, leak
    return LEAK, leak


def judge_window(frames_tiles, need=0.95):
    """Tiles over frames -> one verdict. A tile counts as ok only when it is ok in 9 of 10 frames,
    so a window that flickers between right and wrong fails."""
    n = GRID[0] * GRID[1]
    tiles, leaks = [], []
    for t in range(n):
        states = [f[t][0] for f in frames_tiles]
        good = states.count(OK)
        if states and good >= 0.9 * len(states):
            tiles.append(OK)
        else:
            bad = [s for s in states if s != OK]
            tiles.append(max(set(bad), key=bad.count) if bad else UNSEEN)
        leaks += [f[t][1] for f in frames_tiles if f[t][1] is not None]
    bad = [s for s in tiles if s != OK]
    state = OK if len(bad) <= (1 - need) * n else max(set(bad), key=bad.count)
    return {"state": state, "ok_tiles": n - len(bad), "tiles": n,
            "leak_median": round(float(np.median(leaks)), 3) if leaks else None,
            "map": [tiles[r * GRID[0]:(r + 1) * GRID[0]] for r in range(GRID[1])]}


def analyse_frames(images, pages, max_leak=0.25):
    """images: side-by-side camera pictures (left lens = left half); pages: {k: page report}."""
    detector = cv2.aruco.ArucoDetector(DICT, cv2.aruco.DetectorParameters())
    per = {k: [] for k in pages}
    for img in images:
        half = img.shape[1] // 2
        lenses = [img[:, :half], img[:, half:half * 2]]
        found = [find_markers(im, detector) for im in lenses]
        for k, page in pages.items():
            L, R = (read_lens(im, f, page) for im, f in zip(lenses, found))
            n = GRID[0] * GRID[1]
            L, R = L or [None] * n, R or [None] * n
            per[k].append([tile_state(a, b, max_leak) for a, b in zip(L, R)])
    return {k: judge_window(v) for k, v in per.items()}


# ---- LeiaSR's own red / blue pattern -----------------------------------------------------------

def set_ini_key(text, section, key, value):
    """Set (or with None remove) one key; every other byte stays. -> (text, old value or None)."""
    eol = "\r\n" if "\r\n" in text else "\n"
    lines, old, out, inside, done = text.splitlines(keepends=True), None, [], False, value is None
    for line in lines:
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            if inside and not done:
                out.append(f"{key}={value}{eol}")
                done = True
            inside = t.lower() == f"[{section.lower()}]"
        m = re.match(r"\s*([A-Za-z0-9_]+)\s*=\s*(.*?)\s*$", line)
        if inside and m and m.group(1) == key:
            old = m.group(2) if old is None else old
            if value is None or done:
                continue
            line, done = f"{key}={value}{eol}", True
        if out and not out[-1].endswith("\n"):
            out[-1] += eol
        out.append(line)
    if not done:
        if out and not out[-1].endswith("\n"):
            out[-1] += eol
        out += ([] if inside else [f"[{section}]{eol}"]) + [f"{key}={value}{eol}"]
    return "".join(out), old


def _note_path():
    base = os.environ.get("LOCALAPPDATA") or tempfile.gettempdir()
    return os.path.join(base, "DisplayXR", "weave_qa", "pattern_restore.json")


def _write_ini(path, text):
    tmp = path + ".window_check.tmp"
    with open(tmp, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    for attempt in range(20):         # the tracker and weavers re-read it and can hold it a moment
        try:
            os.replace(tmp, path)
            return
        except PermissionError:
            if attempt == 19:
                raise
            time.sleep(0.25)


def _read_ini(path):
    with open(path, encoding="utf-8", newline="") as f:
        return f.read()


class WeavePattern:
    """[Weaver] pattern = 1 for the whole device, put back on exit. A note on disk lets
    --restore (and the next run) put it back after a run that was killed."""

    def __init__(self, ini, note=None, log=print):
        self.ini, self.note, self.log = ini, note or _note_path(), log

    def __enter__(self):
        text = _read_ini(self.ini)
        new, old = set_ini_key(text, "Weaver", "pattern", "1")
        had = any(x.strip().lower() == "[weaver]" for x in text.splitlines())
        os.makedirs(os.path.dirname(self.note), exist_ok=True)
        with open(self.note, "w", encoding="utf-8") as f:
            json.dump({"ini": self.ini, "old": old, "had_section": had}, f)
        _write_ini(self.ini, new)
        self.log(f"LeiaSR pattern 1 on (was {old if old is not None else 'not set'})")
        return self

    def __exit__(self, *exc):
        restore_pattern(self.note, self.log)
        return False


def restore_pattern(note=None, log=print):
    """-> True when there was something to put back."""
    note = note or _note_path()
    if not os.path.isfile(note):
        return False
    with open(note, encoding="utf-8") as f:
        n = json.load(f)
    text, _ = set_ini_key(_read_ini(n["ini"]), "Weaver", "pattern", n["old"])
    if n["old"] is None and not n["had_section"]:
        text = re.sub(r"\[Weaver\]\r?\n(?=\[|\Z)", "", text)      # the section this run added
    _write_ini(n["ini"], text)
    os.remove(note)
    log(f"LeiaSR pattern back to {n['old'] if n['old'] is not None else 'not set'}")
    return True


# ---- the pages ----------------------------------------------------------------------------------

class Pages:
    """Serves the test page on localhost (inline 3D needs a secure origin) and collects reports."""

    def __init__(self, port=0):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        self.reports, self.want, self.lock = {}, {}, threading.Lock()
        outer = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _send(self, body, kind):
                self.send_response(200)
                self.send_header("Content-Type", kind)
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                path = self.path.split("?")[0]
                m = re.fullmatch(r"/marker/(\d{1,2})\.png", path)
                s = re.fullmatch(r"/sbs/([a-z]+)\.png", path)
                if path == "/":
                    with open(os.path.join(HERE, "window_page.html"), "rb") as f:
                        self._send(f.read(), "text/html; charset=utf-8")
                elif m and int(m.group(1)) < 50:
                    img = cv2.aruco.generateImageMarker(DICT, int(m.group(1)), 6 * 16)
                    self._send(cv2.imencode(".png", img)[1].tobytes(), "image/png")
                elif s and s.group(1) in VIEWS:
                    img = np.zeros((360, 1280, 3), np.uint8)
                    img[:, :640], img[:, 640:] = (v[::-1] for v in VIEWS[s.group(1)])
                    self._send(cv2.imencode(".png", img)[1].tobytes(), "image/png")
                else:
                    self.send_error(404)

            def do_POST(self):
                n = min(int(self.headers.get("Content-Length") or 0), 100_000)
                r = json.loads(self.rfile.read(n))
                r["t"] = time.time()
                with outer.lock:
                    outer.reports[int(r["k"])] = r
                    want = outer.want.get(int(r["k"]), r["view"])
                self._send(json.dumps({"view": want}).encode(), "application/json")

        self.server = ThreadingHTTPServer(("127.0.0.1", port), H)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def url(self, k, title, view, sdk):
        from urllib.parse import urlencode
        return f"http://localhost:{self.port}/?" + urlencode({"k": k, "title": title, "view": view, "sdk": sdk})

    def set_views(self, views):
        with self.lock:
            self.want.update(views)

    def fresh(self, ks, since):
        with self.lock:
            return {k: dict(self.reports[k]) for k in ks if k in self.reports and self.reports[k]["t"] > since}

    def wait_views(self, views, timeout=40.0):
        """Until every window reports the view asked for and its 3D state is known."""
        end, start = time.time() + timeout, time.time()
        while time.time() < end:
            got = self.fresh(views, start)
            if len(got) == len(views) and all(
                    got[k]["view"] == v and (v == "off" or got[k]["supported"] is not None) for k, v in views.items()):
                return got
            time.sleep(0.2)
        missing = [k for k in views if k not in self.fresh(views, start)]
        raise RuntimeError(f"windows did not load the test page in {timeout:.0f} s (silent: {missing or 'none'})")


# ---- windows (Windows only) ---------------------------------------------------------------------

class Desktop:
    def __init__(self, token):
        import ctypes
        import ctypes.wintypes as w
        self.c, self.w, self.token = ctypes, w, token
        self.u = ctypes.WinDLL("user32", use_last_error=True)
        self.u.SetProcessDPIAware()
        self.size = self.u.GetSystemMetrics(0), self.u.GetSystemMetrics(1)

    def find(self):
        """{k: hwnd} of this run's own windows, by the token in their title."""
        found, c, w = {}, self.c, self.w
        proc = c.WINFUNCTYPE(c.c_bool, w.HWND, w.LPARAM)

        def cb(h, _l):
            buf = c.create_unicode_buffer(256)
            self.u.GetWindowTextW(w.HWND(h), buf, 256)
            m = re.match(re.escape(self.token) + r"-(\d+)\b", buf.value)
            if m and self.u.IsWindowVisible(w.HWND(h)):
                found[int(m.group(1))] = h
            return True
        self.u.EnumWindows(proc(cb), 0)
        return found

    def place(self, h, rect):
        sw, sh = self.size
        x, y, wd, ht = (int(v * s) for v, s in zip(rect, (sw, sh, sw, sh)))
        self.u.ShowWindow(self.w.HWND(h), 9)
        self.u.SetWindowPos(self.w.HWND(h), None, x, y, wd, ht, 0x0014)

    def zoom(self, h, plus):
        """Ctrl and plus (or Ctrl and 0) to one window, like a user."""
        u = self.u
        u.keybd_event(0x12, 0, 0, 0)                      # an Alt tap lets SetForegroundWindow work
        u.SetForegroundWindow(self.w.HWND(h))
        u.keybd_event(0x12, 0, 2, 0)
        time.sleep(0.3)
        if u.GetForegroundWindow() != h:
            raise RuntimeError("could not bring the test window to the front, so no zoom keys were sent")
        key = 0xBB if plus else 0x30
        for _ in range(3 if plus else 1):
            u.keybd_event(0x11, 0, 0, 0)
            u.keybd_event(key, 0, 0, 0)
            u.keybd_event(key, 0, 2, 0)
            u.keybd_event(0x11, 0, 2, 0)
            time.sleep(0.2)

    def screen_off_on(self, seconds=8):
        r = self.c.c_ulong()
        self.u.SendMessageTimeoutW(0xFFFF, 0x0112, 0xF170, self.w.LPARAM(2), 2, 1000, self.c.byref(r))
        time.sleep(seconds)
        self.u.mouse_event(1, 3, 0, 0, 0)
        self.u.mouse_event(1, -3, 0, 0, 0)
        time.sleep(4)

    def close(self):
        for h in self.find().values():
            self.u.PostMessageW(self.w.HWND(h), 0x0010, 0, 0)


def layout(n):
    """Window rectangles as shares of the screen, with a gap and room for the taskbar."""
    cols = 1 if n == 1 else 2 if n <= 4 else 3
    rows = -(-n // cols)
    g = 0.01
    if n == 1:
        return [(0.1, 0.06, 0.8, 0.84)]
    return [(g + (i % cols) * (1 / cols), g + (i // cols) * (0.94 / rows), 1 / cols - 2 * g, 0.94 / rows - 2 * g)
            for i in range(n)]


# ---- the run ------------------------------------------------------------------------------------

def expected_controls(n):
    """view and expected verdict per window for the control step."""
    views = {0: "br", 1: "rr", 2: "off"}
    expect = {0: SWAPPED, 1: SAME, 2: SAME}
    return ({k: views.get(k, "rb") for k in range(n)}, {k: expect.get(k, OK) for k in range(n)})


def line(step, k, r, page):
    leak = "" if r["leak_median"] is None else f", other view {100 * r['leak_median']:.0f} %"
    return (f"{step}: window {k + 1}: {r['state']} ({r['ok_tiles']}/{r['tiles']} parts ok{leak}; page: "
            f"3D {page.get('woven') or page.get('supported')}, viewer {page.get('tracking')}, dpr {page.get('dpr')})")


def run(a, log=print):
    import capture
    import leiasr_target as lt
    import preflight
    import proc
    if os.name != "nt":
        raise RuntimeError("a run needs Windows; --selftest works everywhere")
    restore_pattern(log=log)
    preflight.require(a.camera, a.ffmpeg, log=log)
    proc.keep_awake()
    counts = [int(x) for x in a.windows.split(",")]
    if min(counts) < 1 or max(counts) > MAX_WINDOWS:
        raise RuntimeError(f"--windows: 1 to {MAX_WINDOWS}")
    token = f"WQA{os.getpid()}"
    out = a.out or os.path.join(tempfile.gettempdir(), "weave_qa", "windows_" + time.strftime("%Y%m%d_%H%M%S"))
    os.makedirs(out, exist_ok=True)
    pages, desk = Pages(), Desktop(token)
    profile = tempfile.mkdtemp(prefix="wqa_profile_")
    report = {"steps": [], "controls_valid": None, "pass": None, "out": out, "args": vars(a)}
    procs = []

    def open_windows(ks):
        for k in ks:
            procs.append(subprocess.Popen(
                [a.browser, f"--user-data-dir={profile}", "--no-first-run", "--no-default-browser-check",
                 "--new-window", pages.url(k, f"{token}-{k}", "rb", a.sdk)]))
            end = time.time() + 40
            while k not in desk.find():
                if time.time() > end:
                    raise RuntimeError(f"browser window {k + 1} did not open")
                time.sleep(0.2)

    def look(step, ks, expect=None):
        time.sleep(a.settle)
        got = pages.fresh(ks, time.time() - 5)
        if len(got) != len(ks):
            raise RuntimeError(f"{step}: a window stopped reporting")
        folder = os.path.join(out, re.sub(r"[^a-z0-9]+", "_", step.lower()))
        capture.capture(folder, a.seconds, a.camera, fps=4, ffmpeg=a.ffmpeg, ext="jpg")
        files = sorted(f for f in os.listdir(folder) if f.startswith("cam_"))[2:]   # exposure settles
        res = analyse_frames([cv2.imread(os.path.join(folder, f)) for f in files], got, a.max_leak)
        good = True
        for k, r in res.items():
            want = (expect or {}).get(k, OK)
            r["expected"], r["as_expected"] = want, r["state"] == want
            good &= r["as_expected"]
            log(line(step, k, r, got[k]) + ("" if r["as_expected"] else f"  <-- expected {want}"))
        report["steps"].append({"step": step, "as_expected": good, "windows": res, "pages": got})
        return good

    def scenario(name, n):
        """The same handling steps for either pass."""
        ks, good = list(range(n)), True
        rects = layout(n)

        def put(rs):
            hw = desk.find()
            for k in ks:
                desk.place(hw[k], rs[k])
        put(rects)
        good &= look(f"{name} {n} windows placed", ks)
        put([(x + 0.012, y + 0.02, w, h) for x, y, w, h in rects])
        good &= look(f"{name} {n} windows moved", ks)
        put([(x, y, w * 0.82, h * 0.86) for x, y, w, h in rects])
        good &= look(f"{name} {n} windows resized", ks)
        put(rects)
        before = pages.fresh(ks, time.time() - 5)[0]["dpr"]
        desk.zoom(desk.find()[0], True)
        time.sleep(2)
        if pages.fresh(ks, time.time() - 2)[0]["dpr"] <= before:
            raise RuntimeError("the page did not zoom")
        good &= look(f"{name} {n} windows first one zoomed", ks)
        desk.zoom(desk.find()[0], False)
        time.sleep(a.idle)            # a weaver that lost its tracking request rests after about 20 s
        good &= look(f"{name} {n} windows after {a.idle:.0f} s idle", ks)
        if a.screen_off:
            desk.screen_off_on()
            good &= look(f"{name} {n} windows after screen off and on", ks)
        return good

    top = max(max(counts), 3)
    minutes = 5 + 2 * len(counts) * (4 + a.idle / 60)
    try:
        with lt.StereoCameraTarget(minutes=minutes, device=a.sr_device, log=log) as target:
            open_windows(range(top))
            views, expect = expected_controls(top)
            for k, r in enumerate(layout(top)):
                desk.place(desk.find()[k], r)
            pages.set_views(views)
            pages.wait_views(views)
            report["controls_valid"] = look("controls", list(range(top)), expect)
            if not report["controls_valid"]:
                log("INVALID: the camera did not report the windows that were wrong on purpose")
                return finish(report, out, 2, log)
            good = True
            for n in counts:
                hw = desk.find()
                for k in range(top):          # the others wait minimized
                    if k >= n:
                        desk.u.ShowWindow(desk.w.HWND(hw[k]), 6)
                rb = {k: "rb" for k in range(n)}
                pages.set_views(rb)
                for k, r in zip(range(n), layout(n)):
                    desk.place(hw[k], r)
                pages.wait_views(rb)
                good &= scenario("content", n)
                grey = {k: "grey" for k in range(n)}
                pages.set_views(grey)
                pages.wait_views(grey)
                with WeavePattern(target.ini, log=log):
                    good &= scenario("pattern", n)
            report["pass"] = bool(good)
            return finish(report, out, 0 if good else 1, log)
    finally:
        desk.close()
        for p in procs:
            try:
                p.wait(15)
            except subprocess.TimeoutExpired:
                p.terminate()                # our own profile's browser, never the user's
        pages.server.shutdown()
        shutil.rmtree(profile, ignore_errors=True)      # the throwaway browser profile made above


def finish(report, out, code, log):
    report["exit"] = code
    path = os.path.join(out, "window_report.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(report, f, indent=1, default=str)
    log({0: "PASS", 1: "FAIL", 2: "INVALID"}[code] + f": {path}")
    return code


# ---- without hardware ---------------------------------------------------------------------------

def fake_page(k):
    """What window_page.html would report for a 900 x 600 window."""
    m, y2 = 70, 600 - 90
    sw = [(200, "red"), (300, "blue"), (560, "white"), (660, "black")]
    return {"k": k, "canvas": [27, 110, 846, 380],
            "markers": [[20, 20, m, m], [810, 20, m, m], [20, y2, m, m], [810, y2, m, m]],
            "swatches": [{"name": n, "box": [x, y, 60, m]} for y in (20, y2) for x, n in sw]}


def fake_camera(windows, frames=6, leak=0.03, gain=(1.0, 0.8, 0.9), noise=2.0, seed=1):
    """windows: [(page, paint)], paint(eye, u, v) -> linear RGB of the 3D area, eye 0 = left.
    Both lenses in one 3840x2160 picture, squeezed like the SpatialLabs Eyes, windows two across."""
    rng, sheets = np.random.default_rng(seed), []
    for eye in (0, 1):
        screen = np.full((1200, 1800, 3), 0.03)
        for i, (page, paint) in enumerate(windows):
            win = np.full((600, 900, 3), 0.033)
            for c, (x, y, w, h) in enumerate(page["markers"]):
                win[y - 12:y + h + 12, x - 12:x + w + 12] = 1.0
                mk = cv2.aruco.generateImageMarker(DICT, page["k"] * 4 + c, 72)
                win[y:y + h, x:x + w] = cv2.resize(mk, (w, h), interpolation=cv2.INTER_NEAREST)[..., None] / 255.0
            for s in page["swatches"]:
                x, y, w, h = s["box"]
                win[y:y + h, x:x + w] = {"red": (1, 0, 0), "blue": (0, 0, 1), "white": (1, 1, 1), "black": (0, 0, 0)}[s["name"]]
            x, y, w, h = page["canvas"]
            v, u = np.mgrid[0:h, 0:w] / np.array([h, w]).reshape(2, 1, 1)
            own, other = paint(eye, u, v), paint(1 - eye, u, v)
            win[y:y + h, x:x + w] = (1 - leak) * own + leak * other
            r, c = divmod(i, 2)
            screen[r * 600:(r + 1) * 600, c * 900:(c + 1) * 900] = win
        dx = -40 if eye else 40
        quad = np.float32([[260 + dx, 420], [1640 + dx, 450], [1620 + dx, 1700], [280 + dx, 1680]])
        H = cv2.getPerspectiveTransform(np.float32([[0, 0], [1800, 0], [1800, 1200], [0, 1200]]), quad)
        sheets.append(cv2.warpPerspective(screen, H, (1920, 2160), borderValue=(0.01, 0.01, 0.01)))
    img = np.concatenate(sheets, 1)
    img = 0.012 + 0.9 * img * np.array(gain)
    code = 255 * np.clip(img, 0, 1) ** (1 / 2.2)
    return [np.clip(code + rng.normal(0, noise, code.shape), 0, 255).astype(np.uint8)[..., ::-1] for _ in range(frames)]


def solid(left, right):
    return lambda eye, u, v: np.ones(u.shape + (3,)) * (np.array(left, float) if eye == 0 else np.array(right, float))


def band(eye, u, v):
    """Right on the left part, eyes swapped on the right third: a weave for the wrong place."""
    r, b = np.array([1.0, 0, 0]), np.array([0, 0, 1.0])
    own, other = (r, b) if eye == 0 else (b, r)
    return np.where((u < 0.66)[..., None], own, other)


R, B, G = (1, 0, 0), (0, 0, 1), (0.21, 0.21, 0.21)
FAKES = {"good": (solid(R, B), OK), "swapped": (solid(B, R), SWAPPED), "flat red": (solid(R, R), SAME),
         "flat mix": (solid((.5, 0, .5), (.5, 0, .5)), SAME), "half leak": (solid((.6, 0, .4), (.4, 0, .6)), None),
         "grey": (solid(G, G), OTHER), "black": (solid((0, 0, 0), (0, 0, 0)), DARK), "wrong place": (band, SWAPPED)}


def selftest(log=print):
    ok = True
    names = list(FAKES)
    for start in range(0, len(names), 4):
        group = names[start:start + 4]
        res = analyse_frames(fake_camera([(fake_page(i), FAKES[n][0]) for i, n in enumerate(group)]),
                             {i: fake_page(i) for i in range(len(group))})
        for i, n in enumerate(group):
            want, got = FAKES[n][1], res[i]["state"]
            good = got == want if want else got not in (OK, UNSEEN)
            ok &= good
            log(f"{'ok  ' if good else 'FAIL'} {n}: {got}, {res[i]['ok_tiles']}/{res[i]['tiles']} ok, other view {res[i]['leak_median']}")
    # one window whose markers are covered must never pass
    res = analyse_frames(fake_camera([(fake_page(0), FAKES["good"][0])]), {5: fake_page(5)})
    ok &= res[5]["state"] == UNSEEN
    log(f"{'ok  ' if res[5]['state'] == UNSEEN else 'FAIL'} not on the screen: {res[5]['state']}")
    return ok


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--browser", help="the DisplayXR Browser's chrome.exe")
    p.add_argument("--windows", default="1,2,4", help="how many windows, one round each (default 1,2,4)")
    p.add_argument("--camera", default="SpatialLabs Eyes")
    p.add_argument("--ffmpeg")
    p.add_argument("--sr-device")
    p.add_argument("--sdk", default=SDK, help="URL of the web SDK's inline3d.js")
    p.add_argument("--max-leak", type=float, default=0.25, help="share of the other view a part may show (0.25)")
    p.add_argument("--settle", type=float, default=4.0, help="seconds between a change and the capture")
    p.add_argument("--seconds", type=float, default=3.0, help="length of each capture")
    p.add_argument("--idle", type=float, default=35.0, help="seconds of doing nothing before the idle step")
    p.add_argument("--screen-off", action="store_true",
                   help="also turn the screen off and on. NOT on a PC with Modern Standby (powercfg /a lists "
                        "S0 Low Power Idle): there it can put the PC to sleep or lock it")
    p.add_argument("--out")
    p.add_argument("--restore", action="store_true", help="put LeiaSR's pattern back after a killed run")
    p.add_argument("--selftest", action="store_true")
    a = p.parse_args(argv)
    if a.selftest:
        return 0 if selftest() else 1
    if a.restore:
        print("restored" if restore_pattern() else "nothing to restore")
        return 0
    if not a.browser or not os.path.isfile(a.browser):
        p.error("--browser: path of the DisplayXR Browser's chrome.exe")
    try:
        return run(a)
    except Exception as e:  # noqa: BLE001 - every reason a run could not finish is exit 2
        print(f"CANNOT RUN: {type(e).__name__}: {e}")
        return 2


if __name__ == "__main__":
    sys.exit(main())
