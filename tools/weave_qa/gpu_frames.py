# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA sweep frames on the NVIDIA GPU: the same per-lens records as sweep.frame_records.

On the CPU a 4K side-by-side JPEG frame costs ~30 ms to decode and ~2 x 45 ms to search for
markers. Here:
  1. GPU: nvJPEG (nvImageCodec) decodes the frames into GPU memory (~2 ms a frame) and one
     kernel makes both lenses grey (OpenCV's integer weights); only the grey images come back.
  2. CPU, one thread per lens and chunk of frames: the markers are TRACKED from frame to frame.
     The last frame's screen says where the 4 markers are, so only small crops round them are
     searched, at full size. OpenCV's search is local, so a crop finds the same corners as a
     search of the whole picture; the first frame of a chunk, and any frame where the crops
     find fewer than 2 markers, gets a full search.
  3. GPU: decode again and warp each lens's pattern rows into display space (the bilinear warp
     analyse.read_rows does with OpenCV, rounded the same way). Decoding twice is cheaper than
     keeping 25 MB a frame on the GPU. CPU threads turn the rows into crosstalk.
WEAVE_QA_DECODE=cpu decodes with OpenCV instead of nvJPEG (bit-for-bit the CPU path's pixels;
the two JPEG decoders differ by ~0.5 levels, enough to tip a blurred marker in or out).
Needs:  pip install nvidia-nvimgcodec-cu12 cupy-cuda12x   (and an NVIDIA GPU + driver).
"""
import os
from collections import deque
from concurrent.futures import ThreadPoolExecutor

import cv2
import numpy as np

import analyse as an
import pattern as gp
import sweep as sw

BATCH = 16          # frames decoded together
CHUNK = 12          # frames tracked in a row by one thread (each chunk starts with a full search)
SCALE = 0.25        # display -> warped pattern scale, as analyse.read_rows

_cp = _codec = _kern = None
_KEEP = deque(maxlen=16)              # decoded batches whose GPU memory views still point into

_WARP = r'''
extern "C" __global__ void warp(const unsigned char* img, int rowpix, int x0, int W, int H, int bgr,
                                const double* M, unsigned char* out, unsigned char* seen, int ow, int oh) {
    int u = blockIdx.x * blockDim.x + threadIdx.x, v = blockIdx.y * blockDim.y + threadIdx.y;
    if (u >= ow || v >= oh) return;
    double X = M[0] * u + M[1] * v + M[2], Y = M[3] * u + M[4] * v + M[5], Z = M[6] * u + M[7] * v + M[8];
    double w = Z != 0.0 ? 1.0 / Z : 0.0;
    double sx = X * w, sy = Y * w;
    int o = v * ow + u;
    if (!(sx > -1.0 && sx < W && sy > -1.0 && sy < H)) {
        seen[o] = 0; out[3 * o] = out[3 * o + 1] = out[3 * o + 2] = 0; return;
    }
    seen[o] = 1;
    int ix = (int)floor(sx), iy = (int)floor(sy);
    float fx = (float)(sx - ix), fy = (float)(sy - iy);
    float acc[3] = {0.f, 0.f, 0.f};
    for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
        int xx = ix + dx, yy = iy + dy;
        if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
        float wt = (dx ? fx : 1.f - fx) * (dy ? fy : 1.f - fy);
        const unsigned char* p = img + ((size_t)yy * rowpix + x0 + xx) * 3;
        acc[0] += wt * p[0]; acc[1] += wt * p[1]; acc[2] += wt * p[2];
    }
    int b = bgr ? 0 : 2, r = bgr ? 2 : 0;                       // output is BGR, like OpenCV
    out[3 * o] = (unsigned char)fminf(255.f, acc[b] + 0.5f);
    out[3 * o + 1] = (unsigned char)fminf(255.f, acc[1] + 0.5f);
    out[3 * o + 2] = (unsigned char)fminf(255.f, acc[r] + 0.5f);
}'''

_GREY = r'''
extern "C" __global__ void grey(const unsigned char* img, int W2, int H, int bgr, unsigned char* out) {
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= W2 || y >= H) return;
    const unsigned char* p = img + ((size_t)y * W2 + x) * 3;
    int R = bgr ? p[2] : p[0], B = bgr ? p[0] : p[2];
    int half = W2 / 2, lens = x >= half;
    out[((size_t)lens * H + y) * half + (x - lens * half)] =
        (unsigned char)((B * 1868 + p[1] * 9617 + R * 4899 + 8192) >> 14);   // cv2 BGR2GRAY
}'''


def _init():
    global _cp, _codec, _kern
    if _cp is not None:
        return
    import cupy as cp
    try:        # waits sleep instead of spinning a CPU core (the SR tracker needs the cores); must
        cp.cuda.runtime.setDeviceFlags(0x04)        # precede the CUDA context: cudaDeviceScheduleBlockingSync
    except Exception:  # noqa: BLE001  (context already made, e.g. by another module: keep the default)
        pass
    if os.environ.get("WEAVE_QA_DECODE", "gpu") != "cpu":
        from nvidia import nvimgcodec
        _codec = nvimgcodec.Decoder()
    _kern = {"warp": cp.RawKernel(_WARP, "warp"), "grey": cp.RawKernel(_GREY, "grey")}
    _cp = cp


class gpu_lock:
    """One weave_qa analysis on the GPU at a time, across processes. Two at once (a run's report
    while the simulated selftest analysed, 12-07) both hung for good in nvJPEG's decode; each
    alone takes under a minute. A lock file the OS releases when its holder exits or dies."""

    def __init__(self, log=print, path=None):
        import tempfile
        self.path = path or os.path.join(tempfile.gettempdir(), "weave_qa_gpu.lock")
        self.log, self.f = log, None

    def __enter__(self):
        import time
        self.f = open(self.path, "a+")
        told = False
        while True:
            try:
                if os.name == "nt":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError:
                if not told:
                    self.log("another weave_qa analysis is using the GPU; waiting for it to finish")
                    told = True
                time.sleep(0.5)

    def __exit__(self, *exc):
        try:
            if os.name == "nt":
                import msvcrt
                self.f.seek(0)
                msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl
                fcntl.flock(self.f.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        self.f.close()
        return False


def available():
    """True when CuPy (+ nvImageCodec unless WEAVE_QA_DECODE=cpu) and an NVIDIA GPU are there."""
    try:
        _init()
        return _cp.cuda.runtime.getDeviceCount() > 0
    except Exception:  # noqa: BLE001
        return False


def warm():
    """Start CUDA and compile the kernels now (under a second), e.g. while the camera records."""
    _init()
    o, sn = _warp(_cp.zeros((16, 32, 3), _cp.uint8), 0, 16, 16, np.eye(3))
    _rows_batch([o], [sn])
    import gpu_flow
    gpu_flow._init()
    gpu_flow._candidates(_cp.zeros((540, 480), _cp.uint8), 2.0)     # FFT plans + templates
    _cp.cuda.Device().synchronize()


def _get(a):
    """GPU -> host through pinned memory."""
    mem = _cp.cuda.alloc_pinned_memory(a.nbytes)
    h = np.frombuffer(mem, a.dtype, a.size).reshape(a.shape)
    a.get(out=h)
    return h


def _decode(data, ex):
    """JPEG bytes -> list of decoded frames on the GPU (RGB from nvJPEG, BGR from OpenCV)."""
    if _codec is not None:
        imgs = _codec.decode(data)
        _cp.cuda.runtime.deviceSynchronize()        # nvJPEG works on its own stream
        # views, not copies: the decoder frees an image's memory with its image object, so the
        # last few batches' objects are kept here (a frame is analysed long before it drops out)
        _KEEP.append(imgs)
        return [None if im is None else _cp.asarray(im) for im in imgs]
    bgr = ex.map(lambda b: cv2.imdecode(np.frombuffer(b, np.uint8), cv2.IMREAD_COLOR), data)
    return [None if im is None else _cp.asarray(im) for im in bgr]


def _bgr():
    return np.int32(1 if _codec is None else 0)


def _grey_frames(ims):
    """Decoded frames (GPU) -> host uint8 (n, 2, H, W/2): both lenses in grey."""
    cp = _cp
    h, w2 = ims[0].shape[:2]
    out = cp.empty((len(ims), 2, h, w2 // 2), cp.uint8)
    for j, im in enumerate(ims):
        _kern["grey"](((w2 + 31) // 32, (h + 7) // 8), (32, 8), (im, np.int32(w2), np.int32(h), _bgr(), out[j]))
    return _get(out)


def _warp(im, x0, w, h, Hm):
    """GPU: the pattern rows of one lens warped into display space -> (out BGR, seen) on the GPU."""
    cp = _cp
    ow, oh = int(gp.W * SCALE), int(gp.H * SCALE)
    M = cp.asarray(Hm @ np.diag([1 / SCALE, 1 / SCALE, 1.0]), dtype=cp.float64)
    out = cp.empty((oh, ow, 3), cp.uint8)
    seen = cp.empty((oh, ow), cp.uint8)
    _kern["warp"](((ow + 15) // 16, (oh + 15) // 16), (16, 16),
                  (im, np.int32(im.shape[1]), np.int32(x0), np.int32(w), np.int32(h), _bgr(),
                   M, out, seen, np.int32(ow), np.int32(oh)))
    return out, seen


_SLOTS = an.marker_corners_display([0, 1, 2, 3])     # A and B markers share these 4 places


_GAP = 32            # white gap between crops in a mosaic (wider than the detector's look-around)


def _mosaic_find(g, squares, frac, pad):
    """Search crops round several predicted marker squares in ONE detector call: the crops go
    side by side on white with gaps, so each is searched as if alone (the search is local).
    -> {id: 4x2 corners in g}."""
    h, w = g.shape
    boxes = []
    for q in squares:
        lo, hi = q.min(0), q.max(0)
        m = frac * (hi - lo).max() + pad
        xa, ya = int(max(0, lo[0] - m)), int(max(0, lo[1] - m))
        xb, yb = int(min(w, hi[0] + m)), int(min(h, hi[1] + m))
        if xb - xa >= 16 and yb - ya >= 16:
            boxes.append((xa, ya, xb, yb))
    if not boxes:
        return {}
    H = max(yb - ya for _, ya, _, yb in boxes) + 2 * _GAP
    W = sum(xb - xa for xa, _, xb, _ in boxes) + _GAP * (len(boxes) + 1)
    mos = np.full((H, W), 255, np.uint8)
    offs, x = [], _GAP
    for xa, ya, xb, yb in boxes:
        mos[_GAP:_GAP + yb - ya, x:x + xb - xa] = g[ya:yb, xa:xb]
        offs.append((x, xb - xa, xa, ya))
        x += xb - xa + _GAP
    c2, i2, _ = an.DETECTOR.detectMarkers(mos)
    out = {}
    if i2 is not None:
        for i, c in zip(i2.flatten().tolist(), c2):
            c = c.reshape(4, 2)
            cx = c[:, 0].mean()
            for ox, bw, xa, ya in offs:
                if ox <= cx < ox + bw:
                    out.setdefault(i, c - [ox, _GAP] + [xa, ya])
    return out


def _squares(pts):
    """Markers found (id, corners) -> the 4 marker squares where the screen puts them, or None."""
    pts = [(i % 4, c) for i, c in pts if i < 8]
    if len(pts) < 2:
        return None
    Hp, _ = cv2.findHomography(np.vstack([_SLOTS[k] for k, _ in pts]).astype(np.float64),
                               np.vstack([c for _, c in pts]).astype(np.float64), 0)
    if Hp is None:
        return None
    return [cv2.perspectiveTransform(_SLOTS[k].reshape(-1, 1, 2).astype(np.float64), Hp).reshape(4, 2)
            for k in range(4)]


def _full(g):
    c2, i2, _ = an.DETECTOR.detectMarkers(g)
    return {} if i2 is None else {i: c.reshape(4, 2) for i, c in zip(i2.flatten().tolist(), c2)}


def _acquire(g):
    """No screen to follow: find it in a half-size picture, then read all 4 markers at full size
    in crops. A full-size search of the whole picture only when that finds fewer than 2."""
    small = cv2.resize(g, (g.shape[1] // 2, g.shape[0] // 2), interpolation=cv2.INTER_AREA)
    c2, i2, _ = an.DETECTOR.detectMarkers(small)
    if i2 is not None:
        sq = _squares([(i, (c.reshape(4, 2) + 0.5) * 2 - 0.5) for i, c in zip(i2.flatten().tolist(), c2)])
        if sq is not None:
            found = _mosaic_find(g, sq, 0.3, 24)
            if len([i for i in found if i < 8]) >= 2:
                return found
    return _full(g)


def _track(greys):
    """One lens, consecutive grey frames (worker thread) -> per frame (pattern, ids, corners, Hm) or None.
    Each marker is looked for in a crop round where it should be now (its place in the last frame
    plus the motion since the frame before), then in a wide crop if that missed. A frame where
    neither finds 2 markers is blurred (a full search would find nothing more, it is just as
    local) unless the camera jumped: the screen is searched for afresh when there is nothing to
    follow, or after 3 such frames in a row."""
    out, q1, q0, misses = [], None, None, 0
    for g in greys:
        if q1 is None:
            found = _acquire(g)
        else:
            pred = [2 * a - b for a, b in zip(q1, q0)] if q0 is not None else q1
            found = _mosaic_find(g, pred, 0.3, 24)
            have = {i % 4 for i in found if i < 8}
            miss = [pred[k] for k in range(4) if k not in have]
            if miss:
                for i, c in _mosaic_find(g, miss, 1.0, 48).items():
                    found.setdefault(i, c)
            if len([i for i in found if i < 8]) < 2 and misses >= 2:
                found = _acquire(g)
        ids = list(found)
        cs = [found[i] for i in ids]
        d = sw.pick_markers(ids, cs) if ids else None
        Hm = sw.homography(*d) if d else None
        out.append(None if Hm is None else d + (Hm,))
        sq = _squares(list(found.items()))
        if sq is not None:
            q0, q1, misses = (q1 if misses == 0 else None), sq, 0
        else:
            misses += 1
            q0 = None                                    # no fresh motion estimate
            if misses > 2:
                q1, misses = None, 0
    return out


_LAB = {}


def _labels():
    """Display-space label map of the sampled part of every row/segment (as rows_from_warp), on the GPU."""
    key = (gp.ROWS, tuple(n for n, _ in gp.SEGMENTS))
    if key not in _LAB:
        ow, oh = int(gp.W * SCALE), int(gp.H * SCALE)
        lab = np.full((oh, ow), -1, np.int32)
        rr, _ = gp.rows()
        ns = len(gp.SEGMENTS)
        for r, (y0, y1) in enumerate(rr):
            h = y1 - y0
            ys0, ys1 = int((y0 + 0.25 * h) * SCALE), int((y1 - 0.25 * h) * SCALE)
            for s_, (x0, x1, _, _) in enumerate(gp.segments()):
                w = x1 - x0
                xs0, xs1 = int((x0 + 0.15 * w) * SCALE), int((x1 - 0.15 * w) * SCALE)
                assert (lab[ys0:ys1, xs0:xs1] == -1).all(), "segments overlap"
                lab[ys0:ys1, xs0:xs1] = r * ns + s_
        m = lab >= 0
        _LAB[key] = (_cp.asarray(m), _cp.asarray(lab[m]), ns)
    return _LAB[key]


def _rows_batch(outs, seens):
    """Warped lenses (GPU) -> per lens (lev, clip) exactly as analyse.rows_from_warp, summed on the GPU."""
    cp = _cp
    mask, idx, ns = _labels()
    nr = gp.ROWS * ns
    n = len(outs)
    vals = cp.stack(outs)[:, mask]                                    # (n, K, 3) uint8
    sn = cp.stack(seens)[:, mask]                                     # (n, K)
    lab = (cp.arange(n, dtype=cp.int64)[:, None] * nr + idx[None, :]).ravel()
    sums = [cp.bincount(lab, weights=vals[..., c].ravel().astype(cp.float64), minlength=n * nr) for c in range(3)]
    seen_n = cp.bincount(lab, weights=(sn > 0).ravel().astype(cp.float64), minlength=n * nr)
    clip_n = cp.bincount(lab, weights=(vals >= an.CLIP).any(-1).ravel().astype(cp.float64), minlength=n * nr)
    count = cp.bincount(idx, minlength=nr).astype(cp.float64)
    sums, seen_n, clip_n, count = (cp.stack(sums, -1).get().reshape(n, nr, 3), seen_n.get().reshape(n, nr),
                                   clip_n.get().reshape(n, nr), count.get())
    res = []
    for j in range(n):
        ok = (seen_n[j] == count) & (count > 0)
        lev = np.full((nr, 3), np.nan)
        clip = np.ones(nr)
        lev[ok] = sums[j][ok] / count[ok, None]
        clip[ok] = clip_n[j][ok] / count[ok]
        res.append((lev.reshape(gp.ROWS, ns, 3), clip.reshape(gp.ROWS, ns)))
    return res


def records(frames, squeeze=sw.SQUEEZE):
    """Per frame: list of per-lens records (same keys as sweep.frame_records)."""
    _init()
    n = len(frames)
    res = [[] for _ in frames]
    nthreads = cv2.getNumThreads()
    cv2.setNumThreads(1)          # parallel across frames instead (nested pools oversubscribe)
    try:
        return _records(frames, squeeze, n, res)
    finally:
        cv2.setNumThreads(nthreads)


def _records(frames, squeeze, n, res):
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        data = list(ex.map(lambda fp: open(fp, "rb").read(), frames))
        # 1 + 2: decode + grey on the GPU; start tracking each chunk once its frames are in
        greys, tracks = [None] * n, []
        for b0 in range(0, n, BATCH):
            ims = _decode(data[b0:b0 + BATCH], ex)
            ok = [j for j, im in enumerate(ims) if im is not None]
            if ok:
                g = _grey_frames([ims[j] for j in ok])
                for t, j in enumerate(ok):
                    greys[b0 + j] = g[t]
            del ims
            done = min(n, b0 + BATCH)
            while len(tracks) * CHUNK < n and (len(tracks) + 1) * CHUNK <= done or (done == n and len(tracks) * CHUNK < n):
                c0 = len(tracks) * CHUNK
                idx = [i for i in range(c0, min(n, c0 + CHUNK)) if greys[i] is not None]
                tracks.append((idx, [ex.submit(_track, [greys[i][k] for i in idx]) for k in range(2)]))
        found = [[None, None] for _ in frames]
        for idx, fs in tracks:
            for k, f in enumerate(fs):
                for i, d in zip(idx, f.result()):
                    found[i][k] = d
        del greys
        # 3: decode again, warp + segment sums on the GPU, crosstalk on the CPU (small arrays)
        need = [i for i in range(n) if found[i][0] or found[i][1]]
        for b0 in range(0, len(need), BATCH):
            part = need[b0:b0 + BATCH]
            todo, outs, seens = [], [], []
            for i, im in zip(part, _decode([data[i] for i in part], ex)):
                h, w2 = im.shape[:2]
                for k, lens in enumerate("LR"):
                    d = found[i][k]
                    if d is not None:
                        o, sn = _warp(im, k * (w2 // 2), w2 // 2, h, d[3])
                        todo.append((i, lens, d, (w2 // 2, h)))
                        outs.append(o)
                        seens.append(sn)
            if todo:
                for (i, lens, d, wh), (lev, clip) in zip(todo, _rows_batch(outs, seens)):
                    pattern, seen_ids, cs, Hm = d
                    res[i].append(sw.lens_record(lens, pattern, seen_ids, cs, Hm, lev, clip, wh, squeeze))
    for r in res:
        r.sort(key=lambda x: x["lens"])
    return res
