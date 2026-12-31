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

Any key, mouse or touch input during the run makes it INVALID. The report is written after every
step, so a run that was stopped still has one.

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
OK, SWAPPED, SAME, LEAK, OTHER, DARK, UNSEEN, BRIGHT, SKIPPED = (
    "ok", "eyes swapped", "same view in both eyes", "views mixed", "other picture", "dark", "not seen",
    "too bright for the camera", "step not possible")
FLAT = (SAME, OTHER)                  # what a window without 3D reads as: one colour, or the grey page
NOT_JUDGED = (UNSEEN, BRIGHT, SKIPPED)     # says nothing about the window: the run is INVALID, not FAIL
START_LEAK = 0.10                     # a start counts as clean below this in every part; finer than --max-leak
CLIP = 250                            # a camera level from here on is cut off
LEVELS = range(150, 49, -10)          # page brightness, tried from the top
RULE = f"the first value at which the brightest 0.1 % of red and blue stays below {CLIP} in every channel, both lenses"


class NotValid(RuntimeError):
    """The run says nothing: exit 2, with the reason."""


class InputWatch:
    """Did somebody use the PC since this was made? Windows' own time stamp of the last input is
    compared, not a clock. The run itself sends no input."""

    def __init__(self, stamp=None):
        self.stamp = stamp or self._windows
        self.base = self.stamp()

    @staticmethod
    def _windows():
        import ctypes

        class Info(ctypes.Structure):
            _fields_ = [("size", ctypes.c_uint), ("tick", ctypes.c_uint)]
        i = Info(8)
        if not ctypes.windll.user32.GetLastInputInfo(ctypes.byref(i)):
            raise NotValid("Windows does not say when the last input was")
        return i.tick

    def check(self, where):
        if self.stamp() != self.base:
            raise NotValid(f"somebody touched mouse or keyboard (noticed {where}, {time.strftime('%H:%M:%S')})")


# ---- reading the camera ----------------------------------------------------------------------

def _pixels(img, H, box, inset):
    """The camera pixels of a page rectangle seen by one lens; None when outside."""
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
    return crop[mask]


def _patch(img, H, box, inset=0.2):
    """Mean light (linear BGR, 0-1) of a page rectangle seen by one lens, and whether the camera cut
    it off (over 5 % of its pixels at the top of a channel); None when outside."""
    px = _pixels(img, H, box, inset)
    if px is None:
        return None
    return ((px.astype(np.float64) / 255.0) ** 2.2).mean(0), bool((px >= CLIP).mean(0).max() > 0.05)


def find_markers(lens_img, detector):
    # The camera squeezes each lens to half its width: with four windows a marker module is only 3-4
    # pixels wide, and half of the markers were missed. Stretched back, they are found.
    grey = cv2.resize(cv2.cvtColor(lens_img, cv2.COLOR_BGR2GRAY), None, fx=2, fy=1, interpolation=cv2.INTER_CUBIC)
    corners, ids, _ = detector.detectMarkers(grey)
    return {} if ids is None else {int(i): c[0] / np.float32([2, 1]) for i, c in zip(ids.ravel(), corners)}


def make_detector():
    p = cv2.aruco.DetectorParameters()
    p.minMarkerPerimeterRate, p.adaptiveThreshWinSizeMax, p.perspectiveRemovePixelPerCell = 0.02, 43, 8
    return cv2.aruco.ArucoDetector(DICT, p)


def page_to_lens(found, page):
    src, dst = [], []
    for c, (x, y, w, h) in enumerate(page["markers"]):
        seen = found.get(page["k"] * 4 + c)
        if seen is not None:
            src += [[x, y], [x + w, y], [x + w, y + h], [x, y + h]]
            dst += seen.tolist()
    if len(src) < 8:                  # two markers at least: one alone extrapolates badly
        return None
    return cv2.findHomography(np.float32(src), np.float32(dst), cv2.RANSAC, 4.0)[0]


def peak(images, page):
    """The brightest 0.1 % of the page's red and blue (picture and swatches), any channel, either
    lens; None when a lens did not find the page."""
    detector, top = make_detector(), []
    for img in images:
        half = img.shape[1] // 2
        for lens in (img[:, :half], img[:, half:half * 2]):
            H = page_to_lens(find_markers(lens, detector), page)
            if H is None:
                return None
            boxes = [(page["canvas"], 0.05)] + [(s["box"], 0.2) for s in page["swatches"] if s["name"] in ("red", "blue")]
            for box, inset in boxes:
                px = _pixels(lens, H, box, inset)
                if px is None:
                    return None
                top.append(float(np.percentile(px, 99.9, axis=0).max()))
    return max(top) if top else None


def choose(values, measure, log, what):
    """RULE: the values from bright to dark, the first one that fits -> (value or None, all tried)."""
    tried = []
    for v in values:
        m = measure(v)
        tried.append([v, None if m is None else round(m, 1)])
        if m is not None and m < CLIP:
            log(f"{what} {v}: brightest red / blue {m:.0f} of 255, chosen")
            return v, tried
    return None, tried


def read_lens(img, found, page):
    """One lens, one window -> per tile (red, blue, green light, cut off or not); None when the window
    is not found, BRIGHT when its own swatches are cut off."""
    H = page_to_lens(found, page)
    if H is None:
        return None
    # Red, blue, white and black as this lens sees them now: the camera's exposure and colour
    # gains cannot be locked, so nothing is compared with a fixed colour.
    ref = {}
    for s in page["swatches"]:
        v = _patch(img, H, s["box"])
        if v is not None:
            if v[1] and s["name"] != "white":       # white only says how much light is green
                return BRIGHT
            ref.setdefault(s["name"], []).append(v[0])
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
            out.append(None if v is None else (*np.maximum(inv @ (v[0] - black), 0), v[1]))
    return out


def tile_state(left, right, max_leak, flattened=(False, False)):
    """-> (state, leak): what one tile shows, and how much of the other view the worse lens sees.
    flattened: that lens has a cut-off part in the same window."""
    if left is None or right is None:
        return UNSEEN, None
    if left == BRIGHT or right == BRIGHT:
        return BRIGHT, None
    if min(max(left[:3]), max(right[:3])) < 0.12:
        return DARK, None
    # Green: neither view, e.g. grey, or an animation. Not asked of a part the camera cut off: LeiaSR
    # paints its pattern at full red and blue, and cut-off red and blue read as yellow and cyan.
    green = [v[2] / max(sum(v[:3]), 1e-9) > 0.2 and not v[3] for v in (left, right)]
    if any(green):
        # Just below the cut-off the camera already mixes green into a full red or blue. Then nothing
        # can be said. A grey part has as much red as blue and stays "other picture".
        pure = [max(v[0], v[1]) > 0.75 * (v[0] + v[1]) for v in (left, right)]
        return (BRIGHT if all(f and p for g, f, p in zip(green, flattened, pure) if g) else OTHER), None
    share_l, share_r = (v[1] / max(v[0] + v[1], 1e-9) for v in (left, right))   # blue share
    leak = max(share_l, 1 - share_r)
    if leak <= max_leak:              # also when cut off: the stronger colour is then counted too
        return OK, leak               # low, so the other view's share too high, never too low
    if min(share_l, 1 - share_r) >= 1 - max_leak:
        return SWAPPED, leak
    if abs(share_l - share_r) < 0.2:
        return SAME, leak
    worse = left if share_l >= 1 - share_r else right
    return (BRIGHT if worse[3] else LEAK), leak


def judge_window(frames_tiles, need=0.95):
    """Tiles over frames -> one verdict. A tile counts as ok only when it is ok in 9 of 10 frames,
    so a window that flickers between right and wrong fails."""
    n = GRID[0] * GRID[1]
    tiles, leaks, worst = [], [], None
    for t in range(n):
        states = [f[t][0] for f in frames_tiles]
        good = states.count(OK)
        if states and good >= 0.9 * len(states):
            tiles.append(OK)
        else:
            bad = [s for s in states if s != OK]
            tiles.append(max(set(bad), key=bad.count) if bad else UNSEEN)
        mine = [f[t][1] for f in frames_tiles if f[t][1] is not None]
        leaks += mine
        worst = max(worst or 0.0, float(np.median(mine))) if mine else worst
    bad = [s for s in tiles if s != OK]
    state = OK if len(bad) <= (1 - need) * n else max(set(bad), key=bad.count)
    return {"state": state, "ok_tiles": n - len(bad), "tiles": n,
            "leak_median": round(float(np.median(leaks)), 3) if leaks else None,
            "leak_worst_part": None if worst is None else round(worst, 3),
            "map": [tiles[r * GRID[0]:(r + 1) * GRID[0]] for r in range(GRID[1])]}


def analyse_frames(images, pages, max_leak=0.25):
    """images: side-by-side camera pictures (left lens = left half); pages: {k: page report}."""
    detector = make_detector()
    per = {k: [] for k in pages}
    for img in images:
        half = img.shape[1] // 2
        lenses = [img[:, :half], img[:, half:half * 2]]
        found = [find_markers(im, detector) for im in lenses]
        for k, page in pages.items():
            L, R = (read_lens(im, f, page) for im, f in zip(lenses, found))
            n = GRID[0] * GRID[1]
            L, R = ([v] * n if v is None or v == BRIGHT else v for v in (L, R))
            flat = [any(v is not None and v != BRIGHT and v[3] for v in side) for side in (L, R)]
            per[k].append([tile_state(a, b, max_leak, flat) for a, b in zip(L, R)])
    return {k: judge_window(v) for k, v in per.items()}


def clean_after(looks):
    """looks: [(seconds, good)] -> the first time from which every later look is good, else None."""
    since = None
    for t, good in looks:
        since = (t if since is None else since) if good else None
    return since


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
            json.dump({"ini": self.ini, "old": old, "had_section": had, "before": text, "ours": new}, f)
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
    now = _read_ini(n["ini"])
    text, _ = set_ini_key(now, "Weaver", "pattern", n["old"])
    if now == n.get("ours"):          # nobody else wrote it meanwhile: back to the very same bytes
        text = n["before"]
    elif n["old"] is None and not n["had_section"]:
        text = re.sub(r"\[Weaver\]\r?\n(?=\[|\Z)", "", text)      # the section this run added
    _write_ini(n["ini"], text)
    os.remove(note)
    log(f"LeiaSR pattern back to {n['old'] if n['old'] is not None else 'not set'}")
    return True


# ---- the pages ----------------------------------------------------------------------------------

class Pages:
    """Serves the test page on localhost (inline 3D needs a secure origin) and collects reports."""

    def __init__(self, port=0, level=150):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        self.reports, self.want, self.lock = {}, {}, threading.Lock()
        outer, self.level = self, level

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
                    img = cv2.aruco.generateImageMarker(DICT, int(m.group(1)), 6 * 16) // 255 * outer.level
                    self._send(cv2.imencode(".png", img)[1].tobytes(), "image/png")
                elif s and s.group(1) in VIEWS:
                    img = np.zeros((360, 1280, 3), np.uint8)
                    img[:, :640], img[:, 640:] = ([c * outer.level // 255 for c in v[::-1]] for v in VIEWS[s.group(1)])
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
                self._send(json.dumps({"view": want, "level": outer.level}).encode(), "application/json")

        self.server = ThreadingHTTPServer(("127.0.0.1", port), H)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def url(self, k, title, view, sdk):
        from urllib.parse import urlencode
        return f"http://localhost:{self.port}/?" + urlencode({"k": k, "title": title, "view": view, "sdk": sdk,
                                                                 "level": self.level})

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
                    got[k]["view"] == v and got[k]["level"] == self.level and (v == "off" or got[k]["supported"] is not None) for k, v in views.items()):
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

    def front(self, h):
        """The window to the front, as after a click on it. No keys, no topmost flag."""
        u, h = self.u, self.w.HWND(h)
        u.GetForegroundWindow.restype = self.w.HWND
        u.SetForegroundWindow(h)
        time.sleep(0.3)
        if u.GetForegroundWindow() != h.value:   # refused by Windows: a restored window gets the focus
            u.ShowWindow(h, 6)
            time.sleep(0.4)
            u.ShowWindow(h, 9)
            time.sleep(0.6)
        return u.GetForegroundWindow() == h.value

    def zoom(self, h, plus):
        """The browser's own zoom command to one window (chrome_command_ids.h: IDC_ZOOM_PLUS 38001,
        IDC_ZOOM_NORMAL 38002). No key press: that would go to whatever has the focus."""
        for _ in range(3 if plus else 1):
            self.u.PostMessageW(self.w.HWND(h), 0x0111, 38001 if plus else 38002, 0)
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


def gate(cmd):
    """--gate: a command that must say yes (exit 0) right before and right after every capture."""
    if not cmd:
        return None
    p = subprocess.run(cmd, shell=True, capture_output=True, text=True, errors="replace", timeout=180)
    return None if p.returncode == 0 else ((p.stdout + p.stderr).strip()[-300:] or f"exit {p.returncode}")


def line(step, k, r, page):
    leak = "" if r.get("leak_median") is None else f", other view {100 * r['leak_median']:.0f} %"
    return (f"{step}: window {k + 1}: {r['state']} ({r['ok_tiles']}/{r['tiles']} parts ok{leak}; page: "
            f"3D {page.get('woven') or page.get('supported')}, viewer {page.get('tracking')}, dpr {page.get('dpr')})")


def run(a, log=print):
    import capture
    import leiasr_target as lt
    import preflight
    import proc
    if os.name != "nt":
        raise RuntimeError("a run needs Windows; --selftest works everywhere")
    watch = InputWatch()
    deadline = time.time() + 60 * a.time_limit if a.time_limit else None
    restore_pattern(log=log)
    preflight.require(a.camera, a.ffmpeg, log=log, cli=preflight.find_cli(a.runtime_json))
    proc.keep_awake()
    counts = [int(x) for x in a.windows.split(",")]
    if min(counts) < 1 or max(counts) > MAX_WINDOWS:
        raise RuntimeError(f"--windows: 1 to {MAX_WINDOWS}")
    token = f"WQA{os.getpid()}"
    out = a.out or os.path.join(tempfile.gettempdir(), "weave_qa", "windows_" + time.strftime("%Y%m%d_%H%M%S"))
    os.makedirs(out, exist_ok=True)
    pages, desk = Pages(level=a.level or max(LEVELS)), Desktop(token)
    profile = tempfile.mkdtemp(prefix="wqa_profile_")
    report = {"complete": False, "steps": [], "controls_valid": None, "pass": None, "out": out, "args": vars(a),
              "level": {"value": a.level, "rule": "given with --level"}, "pattern_pass": not a.skip_pattern,
              "warmup": a.warmup, "starts": []}
    procs = []
    env = dict(os.environ, XR_RUNTIME_JSON=a.runtime_json) if a.runtime_json else None

    def open_windows(ks):
        for k in ks:
            procs.append(subprocess.Popen(
                [a.browser, f"--user-data-dir={profile}", "--no-first-run", "--no-default-browser-check",
                 *a.browser_arg, "--new-window", pages.url(k, f"{token}-{k}", "rb", a.sdk)], env=env))
            end = time.time() + 40
            while k not in desk.find():
                if time.time() > end:
                    raise RuntimeError(f"browser window {k + 1} did not open")
                time.sleep(0.2)

    def alive(where):
        watch.check(where)
        if deadline and time.time() > deadline:
            raise NotValid(f"time limit of {a.time_limit:g} minutes reached {where}")

    def folder_of(step):
        return os.path.join(out, re.sub(r"[^a-z0-9]+", "_", step.lower()))

    def snap(step, seconds, fps=4):
        """Photos -> their files, with a look at the last input before and after."""
        alive(f"before {step}")
        folder = folder_of(step)
        capture.capture(folder, seconds, a.camera, fps=fps, ffmpeg=a.ffmpeg, ext="jpg")
        alive(f"after {step}")
        return [os.path.join(folder, f) for f in sorted(os.listdir(folder)) if f.startswith("cam_")]

    def brightest(step):
        time.sleep(a.settle)
        files = snap(step, 2.5)[4:]
        return peak([cv2.imread(f) for f in files], pages.fresh([0], time.time() - 30)[0])

    def set_level():
        """The page as bright as the camera can take, before the first control."""
        def at(v):
            pages.level = v
            reload({0: "rb"})
            return brightest(f"level {v}")
        v, tried = choose(LEVELS, at, log, "page level")
        report["level"] = {"value": v, "rule": RULE, "tried": tried}
        save(report)
        if v is None:
            raise NotValid(f"no page level fits the camera (level, brightest): {tried}")

    def start(step, views, seconds, expect):
        """Photos from the moment the page says 3D: how long until every window is right for good?"""
        reload(views)
        end = time.time() + 10
        while time.time() < end and any(v != "off" and (pages.fresh([k], 0).get(k) or {}).get("woven") != "woven"
                                        for k, v in views.items()):
            time.sleep(0.05)
        t0, got = time.time(), pages.fresh(views, 0)
        looks = []
        for f in snap(f"{step} start", seconds, fps=2):
            res = analyse_frames([cv2.imread(f)], got, a.max_leak)
            bad = max([r["leak_worst_part"] or 0.0 for k, r in res.items() if expect[k] == OK], default=0.0)
            good = bad <= START_LEAK and all(r["state"] in ((expect[k],) if isinstance(expect[k], str) else expect[k]) for k, r in res.items())
            looks.append((round(os.path.getmtime(f) - t0, 1), good, bad))
        clean = clean_after([x[:2] for x in looks])
        report["starts"].append({"step": step, "clean_after_s": clean, "warmup_s": a.warmup, "looks": looks})
        save(report)
        log(f"{step}: 3D picture " + (f"clean after {clean:.1f} s" if clean is not None else f"NOT clean within {seconds:.0f} s")
            + f" (first photo at {looks[0][0]:.1f} s; other view in the worst part {100 * looks[0][2]:.0f} %, "
            f"at most {100 * max(x[2] for x in looks):.0f} %, clean = up to {100 * START_LEAK:.0f} %); "
            + (f"a warmup of {a.warmup:g} s is used" if a.warmup else "no warmup is used"))

    def look(step, ks, expect=None):
        time.sleep(a.settle)
        got = pages.fresh(ks, time.time() - 5)
        if len(got) != len(ks):
            raise RuntimeError(f"{step}: a window stopped reporting")
        alive(f"before {step}")
        why = gate(a.gate)
        files = snap(step, a.seconds)[4:]            # exposure settles
        why = why or gate(a.gate)
        if why:
            raise NotValid(f"{step}: --gate said no: {why}")
        res = analyse_frames([cv2.imread(f) for f in files], got, a.max_leak)
        good = True
        for k, r in res.items():
            want = (expect or {}).get(k, OK)
            want = (want,) if isinstance(want, str) else want
            r["expected"], r["as_expected"] = want, r["state"] in want
            good &= r["as_expected"]
            log(line(step, k, r, got[k]) + ("" if r["as_expected"] else f"  <-- expected {' or '.join(want)}"))
        report["steps"].append({"step": step, "as_expected": good, "windows": res, "pages": got})
        save(report)
        bad = [r["state"] for r in res.values() if not r["as_expected"]]
        if step.startswith("pattern") and bad and all(b == BRIGHT for b in bad):
            raise NotValid(f"{step}: pattern pass not possible with this camera, LeiaSR's full red and blue are "
                           "too bright for it. --skip-pattern judges the page pass alone")
        return good

    def put(rs):
        """Windows to their places, then each to the front, the first one last."""
        hw = desk.find()
        for k, r in enumerate(rs):
            desk.place(hw[k], r)
        for k in reversed(range(len(rs))):
            desk.front(hw[k])

    def only(n):
        hw = desk.find()
        for k in range(n, top):               # the others wait minimized
            desk.u.ShowWindow(desk.w.HWND(hw[k]), 6)

    def reload(views):
        pages.set_views(views)
        pages.wait_views(views)

    def show(views, step=None, expect=None):
        """step and expect: also watch the picture during the warmup, so that it hides nothing."""
        if step and a.warmup:
            start(step, views, a.warmup, expect)
        else:
            reload(views)
            time.sleep(a.warmup)              # the reload may have switched the lens to 2D and back

    def controls():
        """Windows that are wrong on purpose: every one of them has to be reported as wrong."""
        views, expect = expected_controls(top)
        if a.expect == "front":               # one after the other in window 1: no other window has 3D
            only(1)
            put(layout(1))
            good = True
            for name, k in (("eyes swapped", 0), ("one view", 1), ("no 3D", 2)):
                show({0: views[k]})
                good &= look(f"control {name}", [0], {0: expect[k]})
        else:
            put(layout(top))
            show(views)
            good = look("controls", list(range(top)), expect)
        only(1)
        put(layout(1))
        show({0: "grey"})                     # the pattern pass must not pass on a page without pattern
        return look("control grey page, pattern off", [0], {0: OTHER}) and good

    def each_in_front(name, n):
        """--expect front: only the window in front is in 3D, the others are flat."""
        put(layout(n))
        good = True
        for j in range(n):
            if not desk.front(desk.find()[j]):
                raise RuntimeError(f"window {j + 1} did not come to the front")
            good &= look(f"{name} {n} windows, {j + 1} in front", list(range(n)),
                         {k: OK if k == j else FLAT for k in range(n)})
        return good

    def scenario(name, n):
        """The same handling steps for either pass."""
        if a.expect == "front":
            return each_in_front(name, n)
        ks, good = list(range(n)), True
        rects = layout(n)
        put(rects)
        good &= look(f"{name} {n} windows placed", ks)
        put([(x + 0.012, y + 0.02, w, h) for x, y, w, h in rects])
        good &= look(f"{name} {n} windows moved", ks)
        put([(x, y, w * 0.82, h * 0.86) for x, y, w, h in rects])
        good &= look(f"{name} {n} windows resized", ks)
        put(rects)
        step, before = f"{name} {n} windows first one zoomed", pages.fresh(ks, time.time() - 5)[0]["dpr"]
        desk.zoom(desk.find()[0], True)
        time.sleep(2)
        if pages.fresh(ks, time.time() - 2)[0]["dpr"] > before:
            good &= look(step, ks)
        else:                         # a browser without that command: the other steps still count
            log(f"{step}: the page did not zoom, step skipped")
            report["steps"].append({"step": step, "as_expected": False, "windows": {0: {"state": SKIPPED}}})
            good = False
        desk.zoom(desk.find()[0], False)
        time.sleep(a.idle)            # a weaver that lost its tracking request rests after about 20 s
        good &= look(f"{name} {n} windows after {a.idle:.0f} s idle", ks)
        if a.screen_off:
            desk.screen_off_on()
            watch.base = watch.stamp()        # the run itself moved the mouse there
            good &= look(f"{name} {n} windows after screen off and on", ks)
        return good

    def from_2d():
        """The lens in 2D for a while, then one right window: the start a user sees."""
        only(1)
        put(layout(1))
        reload({0: "off"})
        log(f"no 3D for {a.rest:.0f} s, then one window with 3D")
        end = time.time() + a.rest
        while time.time() < end:
            alive("while the lens rests in 2D")
            time.sleep(0.5)
        start("from 2D", {0: "rb"}, max(a.warmup, 30.0), {0: OK})

    top = max(max(counts), 3)
    # the tracker goes back to faces by itself at this time, even if this process is killed
    looks = sum(counts) if a.expect == "front" else 6 * len(counts)
    waits = 2 * len(counts) + 5
    minutes = 4 + 1.25 * waits * a.warmup / 60 + 1.25 * 2 * (looks * (a.settle + a.seconds + 7) + (a.expect == "all") * len(counts) * a.idle) / 60
    minutes += 7 + a.rest / 60 + 1.5 * a.warmup * len(counts) / 60       # level, start from 2D, judging
    if a.time_limit:
        minutes = a.time_limit + 3
    try:
        with lt.StereoCameraTarget(minutes=minutes, device=a.sr_device, log=log) as target:
            open_windows(range(top))
            only(1)
            put(layout(1))
            if a.level is None:
                set_level()
            from_2d()
            report["controls_valid"] = controls()
            if not report["controls_valid"]:
                log("INVALID: the camera did not report the windows that were wrong on purpose")
                watch.check("at the end")
                return finish(report, out, 2, log)
            good = True
            for n in counts:
                only(n)
                put(layout(n))
                show({k: "rb" for k in range(n)}, f"content {n} windows",
                     {k: OK if k == 0 or a.expect == "all" else FLAT for k in range(n)})
                good &= scenario("content", n)
                if a.skip_pattern:
                    continue
                show({k: "grey" for k in range(n)})
                with WeavePattern(target.ini, log=log):
                    good &= scenario("pattern", n)
            watch.check("at the end")
            report["pass"] = bool(good)
            return finish(report, out, verdict(report["steps"]), log)
    except Exception as e:
        report["stopped"] = f"{type(e).__name__}: {e}"
        report["exit"] = 2
        save(report)
        raise
    finally:
        desk.close()
        for p in procs:
            try:
                p.wait(15)
            except subprocess.TimeoutExpired:
                p.terminate()                # our own profile's browser, never the user's
        pages.server.shutdown()
        shutil.rmtree(profile, ignore_errors=True)      # the throwaway browser profile made above


def verdict(steps):
    """0 all as expected, 1 a window that was judged is wrong, 2 only windows that could not be judged."""
    bad = [w["state"] for s in steps if not s["as_expected"] for w in s["windows"].values() if not w.get("as_expected")]
    return 0 if not bad else 2 if all(b in NOT_JUDGED for b in bad) else 1


def save(report):
    """After every step, in one move: a run that is stopped or killed still has its report."""
    path = os.path.join(report["out"], "window_report.json")
    with open(path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(report, f, indent=1, default=str)
    os.replace(path + ".tmp", path)
    return path


def warmup_note(report):
    times = [s["clean_after_s"] for s in report["starts"]]
    slow = "never clean in one of them" if None in times else f"clean after {max(times):.1f} s at the latest" if times else "not measured"
    if not report["warmup"]:
        return f"no warmup was used; the 3D picture at a start: {slow}"
    return (f"a warmup of {report['warmup']:g} s was used, so the verdict does not cover the first seconds of 3D; "
            f"the picture at a start: {slow}")


def finish(report, out, code, log):
    if code == 0 and any(s["clean_after_s"] is None for s in report["starts"]):
        log("the 3D picture was not clean within the warmup")
        code = 2
    report["exit"], report["complete"] = code, True
    path = save(report)
    log(warmup_note(report))
    if not report["pattern_pass"]:
        log("PAGE PASS ONLY (--skip-pattern): weave, tracking and lens were not checked without the page")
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
    p.add_argument("--expect", choices=("all", "front"), default="all",
                   help="all: every window in 3D (default). front: only the window in front, the others flat "
                        "(a browser without several 3D windows): each window is brought to the front once")
    p.add_argument("--browser-arg", action="append", default=[], metavar="ARG",
                   help="one more switch for the browser, e.g. --browser-arg=--inline-3d-multi-window")
    p.add_argument("--runtime-json", help="XR_RUNTIME_JSON for the browser (a runtime that is not installed)")
    p.add_argument("--level", type=int, default=None,
                   help="brightness of the page, 1-255. Default: found before the first control, " + RULE.replace("%", "%%"))
    p.add_argument("--skip-pattern", action="store_true",
                   help="page pass only, for a camera that LeiaSR's full red and blue are too bright for")
    p.add_argument("--time-limit", type=float, metavar="MINUTES", help="stop as INVALID after this time")
    p.add_argument("--rest", type=float, default=60.0, metavar="SECONDS",
                   help="lens in 2D before the measured start (60)")
    p.add_argument("--gate", metavar="COMMAND", help="run before and after every capture; not exit 0 ends the "
                   "run as INVALID (e.g. a check that the tracker really follows the camera)")
    p.add_argument("--settle", type=float, default=4.0, help="seconds between a change and the capture")
    p.add_argument("--warmup", type=float, default=0.0, metavar="SECONDS",
                   help="extra wait after every page change: the lens can show mixed views for a while "
                        "after it switched to 3D (0)")
    p.add_argument("--seconds", type=float, default=3.5, help="length of each capture")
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
    except NotValid as e:
        print(f"INVALID: {e}")
        return 2
    except Exception as e:  # noqa: BLE001 - every reason a run could not finish is exit 2
        print(f"CANNOT RUN: {type(e).__name__}: {e}")
        return 2


if __name__ == "__main__":
    sys.exit(main())
