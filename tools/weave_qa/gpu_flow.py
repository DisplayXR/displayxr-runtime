# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA: the whole sweep analysis in one streaming pass on the NVIDIA GPU.

Per frame, while it is in GPU memory (decoded once by nvJPEG):
  1. both lenses to grey + an image pyramid (CUDA kernels);
  2. TRACK the screen: the 16 outer corners of the 4 ArUco markers (a dark square on the lit
     quiet zone, the same in pattern A and B) are followed from the last frame by pyramidal
     Lucas-Kanade optical flow, both lenses in one kernel launch;
  3. MEASURE them: short profiles across each marker's 4 edges are sampled on the GPU, the
     dark->lit crossing of each profile is found there, lines are fitted to the edge points and
     intersected -> corners measured afresh every frame (the flow only predicts, so no drift);
  4. READ each marker's 4x4 bits through its corners (GPU gather) -> pattern A or B, and drop a
     marker that is blurred out or that the flow has lost;
  5. WARP the pattern rows into display space and sum every row segment (GPU), then the
     crosstalk per lens (small arrays, CPU).
The CPU only searches for the markers with ArUco to start, and again when the screen is lost
(no 2 markers readable for 8 frames in a row).
"""
import os

import cv2
import numpy as np

import gpu_frames as gf
import native
import pattern as gp
import sweep as sw

LEVELS = 4          # pyramid levels: follows ~100 px of motion a frame
WIN = 6             # LK window radius (px)
ITERS = 20
BIT_OK = 14         # of 16 inner bits that must match the marker's id
LOST_AFTER = 8      # unreadable frames in a row before the screen is searched for afresh
REFINE_LEVEL = 2    # a missed marker is measured again from this pyramid level (+-6 px there = +-24 px)
MIN_MARGIN = float(os.environ.get("WEAVE_QA_MIN_MARGIN", "0.3"))
# A rolling-shutter frame that straddles the panel's A/B swap shows part of the picture in each
# pattern: its markers still pass the 14-of-16 bit check, but their bits are blended (low or
# negative margin) and the rows between them are mixed. Such a frame is not used for crosstalk.
BATCH = 16

_SRC = r'''
__device__ float samp(const unsigned char* img, int W, int H, float x, float y) {
    x = fminf(fmaxf(x, 0.f), W - 1.001f); y = fminf(fmaxf(y, 0.f), H - 1.001f);
    int ix = (int)x, iy = (int)y; float fx = x - ix, fy = y - iy;
    const unsigned char* p = img + (size_t)iy * W + ix;
    return (1.f - fy) * ((1.f - fx) * p[0] + fx * p[1]) + fy * ((1.f - fx) * p[W] + fx * p[W + 1]);
}

// pyramidal Lucas-Kanade, one thread per point; lens[i] picks the image pair
extern "C" __global__ void lk(const unsigned long long* prevL, const unsigned long long* nextL,
                              const int* Ws, const int* Hs, int levels, const int* lens,
                              const float* pts, float* out, int n, int r, int iters) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    int k = lens[i];
    float gx = 0.f, gy = 0.f;
    for (int l = levels - 1; l >= 0; l--) {
        const unsigned char* P = (const unsigned char*)prevL[k * levels + l];
        const unsigned char* N = (const unsigned char*)nextL[k * levels + l];
        int W = Ws[l], H = Hs[l];
        float s = 1.f / (float)(1 << l);
        float px = (pts[2 * i] + 0.5f) * s - 0.5f, py = (pts[2 * i + 1] + 0.5f) * s - 0.5f;
        float Gxx = 0.f, Gxy = 0.f, Gyy = 0.f;
        for (int dy = -r; dy <= r; dy++) for (int dx = -r; dx <= r; dx++) {
            float Ix = 0.5f * (samp(P, W, H, px + dx + 1, py + dy) - samp(P, W, H, px + dx - 1, py + dy));
            float Iy = 0.5f * (samp(P, W, H, px + dx, py + dy + 1) - samp(P, W, H, px + dx, py + dy - 1));
            Gxx += Ix * Ix; Gxy += Ix * Iy; Gyy += Iy * Iy;
        }
        float det = Gxx * Gyy - Gxy * Gxy, vx = 0.f, vy = 0.f;
        if (det > 1e-3f) {
            for (int it = 0; it < iters; it++) {
                float bx = 0.f, by = 0.f;
                for (int dy = -r; dy <= r; dy++) for (int dx = -r; dx <= r; dx++) {
                    float Ix = 0.5f * (samp(P, W, H, px + dx + 1, py + dy) - samp(P, W, H, px + dx - 1, py + dy));
                    float Iy = 0.5f * (samp(P, W, H, px + dx, py + dy + 1) - samp(P, W, H, px + dx, py + dy - 1));
                    float d = samp(P, W, H, px + dx, py + dy) - samp(N, W, H, px + gx + vx + dx, py + gy + vy + dy);
                    bx += d * Ix; by += d * Iy;
                }
                float ex = (Gyy * bx - Gxy * by) / det, ey = (Gxx * by - Gxy * bx) / det;
                vx += ex; vy += ey;
                if (ex * ex + ey * ey < 1e-4f) break;
            }
        }
        if (l > 0) { gx = 2.f * (gx + vx); gy = 2.f * (gy + vy); } else { gx += vx; gy += vy; }
    }
    out[2 * i] = pts[2 * i] + gx; out[2 * i + 1] = pts[2 * i + 1] + gy;
}

// one thread per edge profile: sample across the edge, find the single dark->lit crossing
extern "C" __global__ void edge(const unsigned long long* img, int W, int H, const int* lens,
                                const float* p, const float* nrm, int ns, float s0, float ds,
                                float* off, float* sharp, int n) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const unsigned char* I = (const unsigned char*)img[lens[i]];
    float v[64];
    float px = p[2 * i], py = p[2 * i + 1], nx = nrm[2 * i], ny = nrm[2 * i + 1];
    for (int j = 0; j < ns; j++) { float s = s0 + j * ds; v[j] = samp(I, W, H, px + s * nx, py + s * ny); }
    int q = ns / 4;
    float dark = 0.f, lit = 0.f;
    for (int j = 0; j < q; j++) { dark += v[j]; lit += v[ns - 1 - j]; }
    dark /= q; lit /= q;
    off[i] = nanf(""); sharp[i] = nanf("");
    if (lit - dark < 12.f) return;
    float mid = 0.5f * (dark + lit);
    int hit = -1, count = 0;
    for (int j = 0; j + 1 < ns; j++) if (v[j] <= mid && v[j + 1] > mid) { hit = j; count++; }
    if (count != 1) return;
    float t = (mid - v[hit]) / (v[hit + 1] - v[hit]);
    off[i] = s0 + (hit + t) * ds;
    sharp[i] = (v[hit + 1] - v[hit]) / ds / (lit - dark);     // share of the edge's contrast per px
}

// nearest-pixel gather from per-lens grey images
extern "C" __global__ void gather(const unsigned long long* img, int W, int H, const int* lens,
                                  const float* xy, float* out, int n) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    int x = min(max((int)rintf(xy[2 * i]), 0), W - 1), y = min(max((int)rintf(xy[2 * i + 1]), 0), H - 1);
    out[i] = ((const unsigned char*)img[lens[i]])[(size_t)y * W + x];
}

// ---- pyramid: 2x2 mean, one launch per level for both lenses (blockIdx.z = lens)
extern "C" __global__ void pyr2(const unsigned long long* src, const unsigned long long* dst, int W, int H) {
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y;
    int W2 = W / 2, H2 = H / 2;
    if (x >= W2 || y >= H2) return;
    const unsigned char* S = (const unsigned char*)src[blockIdx.z];
    unsigned char* D = (unsigned char*)dst[blockIdx.z];
    const unsigned char* p = S + (size_t)(2 * y) * W + 2 * x;
    D[(size_t)y * W2 + x] = (unsigned char)((p[0] + p[1] + p[W] + p[W + 1] + 2) >> 2);
}

// ---- pyramidal Lucas-Kanade, one thread BLOCK per point: window pixels across threads
__device__ void reduce3(float* sh, float a, float b, float c) {
    int t = threadIdx.x;
    sh[t] = a; sh[blockDim.x + t] = b; sh[2 * blockDim.x + t] = c;
    __syncthreads();
    for (int s = blockDim.x / 2; s > 0; s >>= 1) {
        if (t < s) { sh[t] += sh[t + s]; sh[blockDim.x + t] += sh[blockDim.x + t + s]; sh[2 * blockDim.x + t] += sh[2 * blockDim.x + t + s]; }
        __syncthreads();
    }
}
extern "C" __global__ void lkb(const unsigned long long* prevL, const unsigned long long* nextL,
                               const int* Ws, const int* Hs, int levels, const int* lens,
                               const float* pts, float* out, int n, int r, int iters) {
    __shared__ float sh[3 * 256];
    __shared__ float step[3];
    int i = blockIdx.x;
    if (i >= n) return;
    int k = lens[i], t = threadIdx.x, ws = 2 * r + 1;
    bool act = t < ws * ws;
    int dx = act ? t % ws - r : 0, dy = act ? t / ws - r : 0;
    float gx = 0.f, gy = 0.f;
    for (int l = levels - 1; l >= 0; l--) {
        const unsigned char* P = (const unsigned char*)prevL[k * levels + l];
        const unsigned char* N = (const unsigned char*)nextL[k * levels + l];
        int W = Ws[l], H = Hs[l];
        float s = 1.f / (float)(1 << l);
        float px = (pts[2 * i] + 0.5f) * s - 0.5f, py = (pts[2 * i + 1] + 0.5f) * s - 0.5f;
        float Ix = 0.f, Iy = 0.f, Ip = 0.f;
        if (act) {
            Ix = 0.5f * (samp(P, W, H, px + dx + 1, py + dy) - samp(P, W, H, px + dx - 1, py + dy));
            Iy = 0.5f * (samp(P, W, H, px + dx, py + dy + 1) - samp(P, W, H, px + dx, py + dy - 1));
            Ip = samp(P, W, H, px + dx, py + dy);
        }
        reduce3(sh, Ix * Ix, Ix * Iy, Iy * Iy);
        float Gxx = sh[0], Gxy = sh[256], Gyy = sh[512];
        __syncthreads();
        float det = Gxx * Gyy - Gxy * Gxy, vx = 0.f, vy = 0.f;
        if (det > 1e-3f) {
            for (int it = 0; it < iters; it++) {
                float d = act ? Ip - samp(N, W, H, px + gx + vx + dx, py + gy + vy + dy) : 0.f;
                reduce3(sh, d * Ix, d * Iy, 0.f);
                if (t == 0) {
                    float ex = (Gyy * sh[0] - Gxy * sh[256]) / det, ey = (Gxx * sh[256] - Gxy * sh[0]) / det;
                    step[0] = ex; step[1] = ey;
                }
                __syncthreads();
                float ex = step[0], ey = step[1];
                vx += ex; vy += ey;
                __syncthreads();
                if (ex * ex + ey * ey < 1e-4f) break;
            }
        }
        if (l > 0) { gx = 2.f * (gx + vx); gy = 2.f * (gy + vy); } else { gx += vx; gy += vy; }
    }
    if (t == 0) { out[2 * i] = pts[2 * i] + gx; out[2 * i + 1] = pts[2 * i + 1] + gy; }
}

// ---- pattern warp fused with the row-segment sums: no warped picture is ever stored.
// Per pixel of a labelled segment: bilinear sample (rounded like OpenCV's uint8 warp), then
// add B, G, R, seen and clipped into the block's shared sums; one global add per block.
extern "C" __global__ void warpsum(const unsigned long long* imgs, const int* x0s, int rowpix, int W, int H,
                                   int bgr, const double* Ms, const int* lab, int ow, int oh, int nr,
                                   int clipv, double* acc) {
    extern __shared__ float shs[];
    int tid = threadIdx.y * blockDim.x + threadIdx.x, nt = blockDim.x * blockDim.y;
    for (int j = tid; j < nr * 5; j += nt) shs[j] = 0.f;
    __syncthreads();
    int L = blockIdx.z;
    int u = blockIdx.x * blockDim.x + threadIdx.x, v = blockIdx.y * blockDim.y + threadIdx.y;
    if (u < ow && v < oh) {
        int lb = lab[v * ow + u];
        if (lb >= 0) {
            const double* M = Ms + 9 * L;
            double X = M[0] * u + M[1] * v + M[2], Y = M[3] * u + M[4] * v + M[5], Z = M[6] * u + M[7] * v + M[8];
            double w = Z != 0.0 ? 1.0 / Z : 0.0;
            double sx = X * w, sy = Y * w;
            if (sx > -1.0 && sx < W && sy > -1.0 && sy < H) {
                const unsigned char* img = (const unsigned char*)imgs[L];
                int x0 = x0s[L];
                int ix = (int)floor(sx), iy = (int)floor(sy);
                float fx = (float)(sx - ix), fy = (float)(sy - iy);
                float a[3] = {0.f, 0.f, 0.f};
                for (int ddy = 0; ddy < 2; ddy++) for (int ddx = 0; ddx < 2; ddx++) {
                    int xx = ix + ddx, yy = iy + ddy;
                    if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                    float wt = (ddx ? fx : 1.f - fx) * (ddy ? fy : 1.f - fy);
                    const unsigned char* p = img + ((size_t)yy * rowpix + x0 + xx) * 3;
                    a[0] += wt * p[0]; a[1] += wt * p[1]; a[2] += wt * p[2];
                }
                float B = fminf(255.f, floorf(a[bgr ? 0 : 2] + 0.5f));
                float G = fminf(255.f, floorf(a[1] + 0.5f));
                float R = fminf(255.f, floorf(a[bgr ? 2 : 0] + 0.5f));
                atomicAdd(&shs[lb * 5 + 0], B);
                atomicAdd(&shs[lb * 5 + 1], G);
                atomicAdd(&shs[lb * 5 + 2], R);
                atomicAdd(&shs[lb * 5 + 3], 1.f);
                if (B >= clipv || G >= clipv || R >= clipv) atomicAdd(&shs[lb * 5 + 4], 1.f);
            }
        }
    }
    __syncthreads();
    for (int j = tid; j < nr * 5; j += nt) if (shs[j] != 0.f) atomicAdd(&acc[(size_t)L * nr * 5 + j], (double)shs[j]);
}
'''

_U = np.linspace(0.15, 0.85, 12)                   # positions along each side (away from the corners)
_S0, _DS, _NS = -4.0, 0.5, 17                      # profile across the edge, inside -> outside (px):
# +-4 px keeps the marker's inner bit edges (a cell, ~13 px, away) out of reach
_CELLS = np.array([(x + 0.5, y + 0.5) for y in range(6) for x in range(6)])
_RING = np.array([(t, -0.5) for t in np.linspace(0.5, 5.5, 6)] + [(t, 6.5) for t in np.linspace(0.5, 5.5, 6)] +
                 [(-0.5, t) for t in np.linspace(0.5, 5.5, 6)] + [(6.5, t) for t in np.linspace(0.5, 5.5, 6)])
_BORDER = np.array([x in (0, 5) or y in (0, 5) for y in range(6) for x in range(6)])
_UNIT = np.float64([[0, 0], [6, 0], [6, 6], [0, 6]])
_K = None
_BITS = None
_GP = None          # pointer table of the current frame's two grey lenses (set by Stream.frame)


def _init():
    global _K, _BITS
    if _K is None:
        gf._init()
        mod = gf._cp.RawModule(code=_SRC)
        _K = {n: mod.get_function(n) for n in ("lk", "lkb", "edge", "gather", "pyr2", "warpsum")}
        _BITS = np.array([(cv2.aruco.generateImageMarker(gp.DICT, i, 6)[1:5, 1:5] > 127).ravel() for i in range(8)])


def _launch(name, n, *args):
    _K[name](((n + 127) // 128,), (128,), args)


def _ptrs(arrs):
    return gf._cp.asarray([a.data.ptr for a in arrs], gf._cp.uint64)


# ---------------------------------------------------------------- vectorised geometry (host)
def _refine(greys, items, ptrs=None, s0=None, ns=None, metrics=False):
    """items: [(lens, 4x2 corners)] -> list of measured 4x2 corners or None (edge profiles on the GPU).
    ptrs/s0/ns: another image table (e.g. a pyramid level) and profile range."""
    s0 = _S0 if s0 is None else s0
    ns = _NS if ns is None else ns
    cp = gf._cp
    if not items:
        return ([], []) if metrics else []
    c = np.array([q for _, q in items], np.float64)                    # (M,4,2)
    lens = np.repeat([k for k, _ in items], 4 * len(_U)).astype(np.int32)
    a, b = c, np.roll(c, -1, axis=1)
    d = b - a
    nrm = np.stack([d[..., 1], -d[..., 0]], -1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True) + 1e-12         # outward (image y down, clockwise)
    p = a[:, :, None, :] + _U[None, None, :, None] * d[:, :, None, :]  # (M,4,12,2)
    nr = np.broadcast_to(nrm[:, :, None, :], p.shape)
    n = p.shape[0] * 4 * len(_U)
    off = cp.empty(n, cp.float32)
    shp = cp.empty(n, cp.float32)
    H, W = greys[0].shape
    tbl = ptrs if ptrs is not None else (_GP if _GP is not None else _ptrs(greys))
    _launch("edge", n, tbl, np.int32(W), np.int32(H), cp.asarray(lens),
            cp.asarray(np.ascontiguousarray(p.reshape(-1, 2), np.float32)),
            cp.asarray(np.ascontiguousarray(nr.reshape(-1, 2), np.float32)),
            np.int32(ns), np.float32(s0), np.float32(_DS), off, shp, np.int32(n))
    off = off.get().reshape(p.shape[:-1]).astype(np.float64)           # (M,4,12)
    e = p + np.nan_to_num(off)[..., None] * nr                          # edge points
    ok = ~np.isnan(off)
    sh = shp.get().reshape(off.shape) if metrics else np.full(off.shape, np.nan, np.float32)
    fit = native.refine_fit if native.lib() is not None else fit_numpy      # same answers (test_weave_qa)
    corners, good, sharp = fit(e, ok, sh)
    out = [corners[m] if good[m] else None for m in range(len(items))]
    if metrics:
        return out, [(float(sharp[m, 0]), float(sharp[m, 1])) for m in range(len(items))]
    return out


def fit_numpy(e, ok, sh):
    """Marker sides from their edge points: e (M,4,U,2), ok (M,4,U) bool, sh (M,4,U) edge sharpness
    -> corners (M,4,2), good (M,) bool, sharp (M,2) = (median sharpness, blurriest side's median).
    native.refine_fit (C++) gives the same answers; this is the reference and the fallback."""
    for _ in range(2):                                                  # weighted line fit, one outlier pass
        w = ok.astype(np.float64)
        cen = (e * w[..., None]).sum(-2) / np.maximum(w.sum(-1), 1)[..., None]
        x = e - cen[..., None, :]
        cxx = (w * x[..., 0] ** 2).sum(-1)
        cyy = (w * x[..., 1] ** 2).sum(-1)
        cxy = (w * x[..., 0] * x[..., 1]).sum(-1)
        ang = 0.5 * np.arctan2(2 * cxy, cxx - cyy)
        dirv = np.stack([np.cos(ang), np.sin(ang)], -1)
        n2 = np.stack([-dirv[..., 1], dirv[..., 0]], -1)
        res = np.abs((x * n2[..., None, :]).sum(-1))
        med = np.nanmedian(np.where(ok, res, np.nan), axis=-1)
        ok2 = ok & (res < np.maximum(0.75, 2.5 * np.nan_to_num(med))[..., None])
        if (ok2 == ok).all():
            break
        ok = ok2
    good = (ok.sum(-1) >= 5).all(-1)                                    # every side needs 5 edge points
    p1, d1 = np.roll(cen, 1, axis=1), np.roll(dirv, 1, axis=1)          # corner k = side k-1 x side k
    A = np.stack([d1, -dirv], -1)                                       # (M,4,2,2)
    det = np.linalg.det(A)
    good &= (np.abs(det) > 1e-6).all(-1)
    A = np.where(np.abs(det)[..., None, None] > 1e-6, A, np.eye(2))
    t = np.linalg.solve(A, (cen - p1)[..., None])[..., 0]
    corners = p1 + t[..., :1] * d1

    def side_min(m):                     # the blurriest side: motion blur smears the edges across the motion only
        v = [np.nanmedian(sh[m, k]) for k in range(4) if np.isfinite(sh[m, k]).any()]
        return float(min(v)) if len(v) == 4 else 0.0
    sharp = np.array([(float(np.nanmedian(sh[m])) if np.isfinite(sh[m]).any() else 0.0, side_min(m))
                      for m in range(len(e))], np.float64).reshape(-1, 2)
    return corners, good, sharp


def _read_ids(greys, items, scores=False):
    """items: [(lens, slot, 4x2 corners)] -> marker id (slot or slot+4) or None each (bits on the GPU)."""
    cp = gf._cp
    if not items:
        return []
    pts = []
    for _, _, c in items:
        Hm = cv2.getPerspectiveTransform(_UNIT.astype(np.float32), c.astype(np.float32))
        pts.append(cv2.perspectiveTransform(np.vstack([_CELLS, _RING]).reshape(-1, 1, 2), Hm.astype(np.float64)).reshape(-1, 2))
    pts = np.ascontiguousarray(np.vstack(pts), np.float32)
    lens = np.repeat([k for k, _, _ in items], 60).astype(np.int32)
    out = cp.empty(len(pts), cp.float32)
    H, W = greys[0].shape
    _launch("gather", len(pts), _GP if _GP is not None else _ptrs(greys), np.int32(W), np.int32(H), cp.asarray(lens), cp.asarray(pts), out,
            np.int32(len(pts)))
    v = out.get().reshape(len(items), 60)
    cells, ring = v[:, :36], v[:, 36:]
    dark, lit = cells[:, _BORDER].mean(1), ring.mean(1)
    bits = cells[:, ~_BORDER] > ((dark + lit) / 2)[:, None]
    res = []
    for j, (_, slot, _) in enumerate(items):
        mid, best = None, 0
        if lit[j] - dark[j] >= 12:
            for cand in ((slot, slot + 4) if slot is not None else range(8)):
                n = int((bits[j] == _BITS[cand]).sum())
                if n >= BIT_OK and n > best:
                    mid, best = cand, n
        margin = 0.0
        if mid is not None:
            inner = cells[j, ~_BORDER]
            on, off_ = inner[_BITS[mid]], inner[~_BITS[mid]]
            if len(on) and len(off_):
                margin = float((on.min() - off_.max()) / max(1.0, lit[j] - dark[j]))
        res.append((mid, best + (lit[j] - dark[j]) / 1000.0, margin) if scores else mid)
    return res


def _usable(found):
    """Markers that pin the screen down: one pattern, 3 of them or 2 in opposite corners."""
    return bool(found) and sw.pick_markers(list(found), [found[i] for i in found]) is not None


def _acquire(g):
    """ArUco (CPU): half-size search + full-size crops; the full picture when that is weak."""
    got = gf._acquire(g)
    if not _usable({i: c for i, c in got.items() if i < 8}) or len([i for i in got if i < 8]) < 3:
        got = gf._full(g)
    return got


# ---------------------------------------------------------------- finding the screen afresh, on the GPU
# A generic marker (any id): a dark square whose outer cell ring is dark, in a lit quiet zone one
# cell wide; the 4x4 bits inside are left out. Searched by masked normalised cross-correlation
# (FFT) at several sizes in the 1/4 picture, then each hit is measured coarse to fine from its
# edges and its id read from its bits, all on the GPU.
_ACQ_LEVEL = 2
_ACQ_SIZES = [round(10 * 1.15 ** i, 1) for i in range(14)]   # marker height at the 1/4 level (px), 10..62
_TPL = {}


def _templates(shape, squeeze):
    """FFTs of (zero-mean template x mask, mask) for every size, for an image of this shape."""
    cp = gf._cp
    key = (shape, squeeze)
    if key not in _TPL:
        out = []
        for hm in _ACQ_SIZES:
            c = hm / 6.0                                    # one cell
            H = int(round(hm + 2 * c))                      # + the quiet zone, 1 cell each side
            Wd = max(4, int(round(H / squeeze)))
            yy, xx = np.mgrid[0:H, 0:Wd].astype(np.float64)
            u = (xx + 0.5) / Wd * 8 - 1                    # cell units, -1..7
            v = (yy + 0.5) / H * 8 - 1
            quiet = (u < 0) | (u > 6) | (v < 0) | (v > 6)
            border = ~quiet & ((u < 1) | (u > 5) | (v < 1) | (v > 5))
            m = (quiet | border).astype(np.float64)
            t = np.where(quiet, 1.0, 0.0) * m
            t = (t - t[m > 0].mean()) * m
            T = np.zeros(shape)
            Mk = np.zeros(shape)
            T[:H, :Wd] = t
            Mk[:H, :Wd] = m
            out.append((hm, H, Wd, cp.conj(cp.fft.rfft2(cp.asarray(T))), cp.conj(cp.fft.rfft2(cp.asarray(Mk))),
                        float(m.sum()), float((t * t).sum())))
        _TPL[key] = out
    return _TPL[key]


def _candidates(img, squeeze, max_n=16, thr=0.45):
    """1/4-level grey (GPU) -> [(cx, cy, marker height, score)] at that level, best first.
    The 4 markers share a size, so the size is chosen first (the one whose 4 best peaks score
    highest) and candidates come from it and its neighbours: a small template also fits part
    of a marker, and would otherwise win."""
    cp = gf._cp
    import cupyx.scipy.ndimage as ndi
    I = img.astype(cp.float32)
    FI, FI2 = cp.fft.rfft2(I), cp.fft.rfft2(I * I)
    maps, quality = [], []
    for j, (hm, H, Wd, FT, FM, N, TT) in enumerate(_templates(img.shape, squeeze)):
        num = cp.fft.irfft2(FI * FT, s=img.shape)
        s1 = cp.fft.irfft2(FI * FM, s=img.shape)
        s2 = cp.fft.irfft2(FI2 * FM, s=img.shape)
        ncc = num / cp.sqrt(cp.maximum(s2 - s1 * s1 / N, 1e-3) * TT)
        ncc[img.shape[0] - H + 1:, :] = -1                  # template would wrap round the edge
        ncc[:, img.shape[1] - Wd + 1:] = -1
        pk = (ncc == ndi.maximum_filter(ncc, size=(max(3, H // 2), max(3, Wd // 2)))) & (ncc > thr)
        v = cp.sort(cp.where(pk, ncc, 0).ravel())[-4:]
        maps.append((ncc, pk))
        quality.append(v)
    out = []
    allc = []
    for j, (ncc, pk) in enumerate(maps):
        ys, xs = cp.nonzero(pk)
        sc = ncc[ys, xs]
        o = cp.argsort(-sc)[:max_n]
        hm, H, Wd = _ACQ_SIZES[j], *_templates(img.shape, squeeze)[j][1:3]
        allc += [(x + Wd / 2.0, y + H / 2.0, hm, float(v)) for y, x, v in zip(ys[o].get(), xs[o].get(), sc[o].get())]
    allc.sort(key=lambda c: -c[3])
    for cx, cy, hm, v in allc:                          # one candidate per place (sizes are tried later)
        if any(abs(cx - a) < 0.4 * max(hm, bh) / squeeze and abs(cy - b) < 0.4 * max(hm, bh) for a, b, bh, _ in out):
            continue
        out.append((cx, cy, hm, v))
    out.sort(key=lambda c: -c[3])
    return out[:max_n]


def gpu_acquire(ring, k, squeeze):
    """Find the markers of lens k in the current ring slot, on the GPU -> {id: 4x2 corners}."""
    lv = ring["pyr"][k]
    cand = _candidates(lv[_ACQ_LEVEL], squeeze)
    if not cand:
        return {}
    f = float(1 << _ACQ_LEVEL)
    sq = []
    for cx, cy, hm, _ in cand:                              # axis-aligned squares at full size, 5 sizes
        for m in (0.8, 1.0, 1.25, 1.5, 1.8):                # (the correlation is sure of where, less of how big)
            hh, hw = m * hm / 2.0 * f, m * hm / 2.0 / squeeze * f
            X, Y = (cx + 0.5) * f - 0.5, (cy + 0.5) * f - 0.5
            sq.append(np.array([[X - hw, Y - hh], [X + hw, Y - hh], [X + hw, Y + hh], [X - hw, Y + hh]]))
    # coarse to fine: each pyramid level from the acquisition level down, profiles +-4 px there
    for l in range(_ACQ_LEVEL, -1, -1):
        s_ = float(1 << l)
        tbl = _ptrs([lv[l]])
        items = [(0, (q + 0.5) / s_ - 0.5) for q in sq]
        wide = l == _ACQ_LEVEL
        ref = _refine([lv[l]], items, ptrs=tbl, s0=-6.0 if wide else -4.0, ns=25 if wide else 17)
        sq = [((r + 0.5) * s_ - 0.5) if r is not None else q for q, r in zip(sq, ref)]
    global _GP
    keep = _GP
    _GP = _ptrs([lv[0]])
    ids = _read_ids([lv[0]], [(0, None, q) for q in sq], scores=True)
    _GP = keep
    found, score = {}, {}
    for q, (mid, sc, _) in zip(sq, ids):                    # best-reading square per id
        if mid is not None and sc > score.get(mid, -1):
            found[mid], score[mid] = q, sc
    return found


# ---------------------------------------------------------------- the streaming analysis
class Stream:
    """Feed decoded frames in order; get per-lens records back. Also the core of live mode."""

    def __init__(self, squeeze=sw.SQUEEZE, retry_wait=2):
        # retry_wait: frames skipped after a failed full search (CPU ArUco, the costly part when the
        # screen is lost); live uses 5 so a lost screen cannot make it fall behind the camera
        self.retry_wait = retry_wait
        _init()
        self.squeeze = squeeze
        self.cur = [None, None]          # per lens {slot: 4x2 corners} being followed
        self.unread = [0, 0]
        self.prev = None                 # per lens: pyramid of the last frame
        self.acquisitions = 0
        self.wait = [0, 0]               # frames to wait before searching again after a failed search
        self.ring = None                 # 2 slots of (grey (2,H,W), pyramid levels), reused frame to frame
        self.slot = 0
        self.pending = []                # warps waiting for one batched segment sum

    def _alloc(self, h, half):
        cp = gf._cp
        self.ring = []
        for _ in range(2):
            grey = cp.empty((2, h, half), cp.uint8)
            lv = [[grey[k]] for k in range(2)]
            for k in range(2):
                hh, ww = h, half
                for _ in range(1, LEVELS):
                    hh, ww = hh // 2, ww // 2
                    lv[k].append(cp.empty((hh, ww), cp.uint8))
            self.ring.append({"grey": grey, "pyr": lv, "greyptr": _ptrs([grey[0], grey[1]]),
                              "pyrptr": _ptrs([p for k in range(2) for p in lv[k]]),
                              "levels": [(_ptrs([lv[0][l - 1], lv[1][l - 1]]), _ptrs([lv[0][l], lv[1][l]]),
                                          lv[0][l - 1].shape[1], lv[0][l - 1].shape[0]) for l in range(1, LEVELS)]})
        self.Ws = cp.asarray([p.shape[1] for p in self.ring[0]["pyr"][0]], cp.int32)
        self.Hs = cp.asarray([p.shape[0] for p in self.ring[0]["pyr"][0]], cp.int32)

    @staticmethod
    def _refine_pyramid(r, greys, items):
        """items [(lens, 4x2 corners)] the +-4 px measurement missed -> (corners or None, sharpness)
        per item: a wide profile at quarter size, then +-4 px at half size, then full size (as
        gpu_acquire does from its search)."""
        qs = [np.asarray(q, np.float64) for _, q in items]
        for l in (REFINE_LEVEL, 1):
            if l < 1:
                continue
            s_ = float(1 << l)
            imgs = [r["pyr"][0][l], r["pyr"][1][l]]
            wide = l == REFINE_LEVEL
            got = _refine(imgs, [(k, (q + 0.5) / s_ - 0.5) for (k, _), q in zip(items, qs)],
                          ptrs=r["levels"][l - 1][1], s0=-6.0 if wide else -4.0, ns=25 if wide else 17)
            qs = [((g + 0.5) * s_ - 0.5) if g is not None else q for q, g in zip(qs, got)]
        return _refine(greys, [(k, q) for (k, _), q in zip(items, qs)], metrics=True)

    def frame(self, im):
        """One decoded side-by-side frame on the GPU: track, measure, read and queue the warps.
        -> index into the next flush()."""
        global _GP
        cp = gf._cp
        h, w2 = im.shape[:2]
        half = w2 // 2
        if self.ring is None:
            self._alloc(h, half)
        cur_r, prev_r = self.ring[self.slot], self.ring[1 - self.slot]
        grey = cur_r["grey"]
        gf._kern["grey"](((w2 + 31) // 32, (h + 7) // 8), (32, 8), (im, np.int32(w2), np.int32(h), gf._bgr(), grey))
        greys = [grey[0], grey[1]]
        for src, dst, W_, H_ in cur_r["levels"]:          # pyramid: one launch per level, both lenses
            _K["pyr2"]((((W_ // 2) + 31) // 32, ((H_ // 2) + 7) // 8, 2), (32, 8, 1),
                       (src, dst, np.int32(W_), np.int32(H_)))
        _GP = cur_r["greyptr"]

        # 2. predict by optical flow (both lenses, one launch)
        follow = [(k, s) for k in range(2) if self.cur[k] for s in sorted(self.cur[k])]
        if follow and self.prev is not None:
            pts = np.ascontiguousarray(np.vstack([self.cur[k][s] for k, s in follow]), np.float32)
            lens = np.repeat([k for k, _ in follow], 4).astype(np.int32)
            out = cp.empty(pts.shape, cp.float32)
            _K["lkb"]((len(pts),), (256,), (prev_r["pyrptr"], cur_r["pyrptr"], self.Ws, self.Hs, np.int32(LEVELS),
                                             cp.asarray(lens), cp.asarray(pts), out, np.int32(len(pts)),
                                             np.int32(WIN), np.int32(ITERS)))
            new = out.get().reshape(-1, 4, 2).astype(np.float64)
            for k in range(2):
                if self.cur[k] is not None:
                    self.cur[k] = {}
            for (k, s), q in zip(follow, new):
                if (q > 2).all() and (q[:, 0] < half - 3).all() and (q[:, 1] < h - 3).all():
                    self.cur[k][s] = q
            for k in range(2):                   # slots the flow lost: from where the others put the screen
                if self.cur[k] is None:
                    continue
                if len(self.cur[k]) >= 2:
                    sq = gf._squares(list(self.cur[k].items()))
                    if sq is not None:
                        for s in range(4):
                            self.cur[k].setdefault(s, sq[s])
                else:
                    self.cur[k] = None
        self.prev = True
        self.slot = 1 - self.slot

        # 3. measure the corners from the marker edges; 4. read the bits. Both the measured and
        #    the predicted corners are read, and whichever reads is kept.
        items = [(k, s, self.cur[k][s]) for k in range(2) if self.cur[k] for s in sorted(self.cur[k])]
        ref, shp = _refine(greys, [(k, c) for k, _, c in items], metrics=True)
        # A marker whose edges are not within +-4 px of the prediction (one the search did not find
        # and _squares placed, or one the flow lost) is measured again coarse to fine. Without this
        # its predicted corners were kept as long as its bits read, and the error stayed for the
        # whole run: 8 px on one marker = lens positions off by centimetres (found by sim.py).
        fail = [i for i, r in enumerate(ref) if r is None]
        if fail:
            again, sh2 = self._refine_pyramid(cur_r, greys, [(items[i][0], items[i][2]) for i in fail])
            for i, r, sh in zip(fail, again, sh2):
                ref[i], shp[i] = r, sh
        cand = [(k, s, r, sh) for (k, s, c), r, sh in zip(items, ref, shp) if r is not None]
        allit = cand + [(k, s, c, sh) for (k, s, c), sh in zip(items, shp)]
        ids = _read_ids(greys, [(k, s, c) for k, s, c, _ in allit], scores=True)
        found = [{}, {}]
        qual = [{}, {}]                          # per marker id: (bit margin, edge sharpness)
        for (k, s, c, sh), (mid, _, mg) in zip(allit, ids):
            if mid is not None and mid not in found[k]:
                found[k][mid] = c
                qual[k][mid] = (mg, sh)
                self.cur[k][s] = c
        for k in range(2):
            ok = _usable(found[k])
            if self.cur[k] is not None:
                self.unread[k] = 0 if ok else self.unread[k] + 1
                if self.unread[k] >= LOST_AFTER:
                    self.cur[k], self.unread[k], found[k] = None, 0, {}
                elif ok and len(found[k]) < 4:
                    # markers the bits did not confirm: put back where the confirmed ones say
                    sq = gf._squares([(i, c) for i, c in found[k].items()])
                    if sq is not None:
                        have = {i % 4 for i in found[k]}
                        for s in range(4):
                            if s not in have:
                                self.cur[k][s] = sq[s]
            if self.cur[k] is None and self.wait[k] > 0:
                self.wait[k] -= 1
            elif self.cur[k] is None:            # nothing to follow: ArUco on the CPU
                self.acquisitions += 1
                got = {i: c.astype(np.float64) for i, c in gpu_acquire(cur_r, k, self.squeeze).items() if i < 8}
                if len(got) < 4:
                    # The GPU search looks for upright squares: seen at an angle (camera far to one
                    # side) the far markers are narrow and skewed, and it found 2 of 4 where ArUco
                    # finds all 4 (sim.py, camera 150 mm left). ArUco on the CPU then, only here.
                    cpu = {i: np.asarray(c, np.float64).reshape(4, 2)
                           for i, c in _acquire(cur_r["grey"][k].get()).items() if i < 8}
                    if len(cpu) > len(got):
                        got = cpu
                found[k] = got
                self.cur[k] = {i % 4: c for i, c in got.items()} if _usable(got) else None
                self.wait[k] = 0 if self.cur[k] is not None else self.retry_wait

        # 5. warp the rows + sums on the GPU, crosstalk on the CPU
        todo = []
        for k, lens in enumerate("LR"):
            d = sw.pick_markers(list(found[k]), [found[k][i] for i in found[k]]) if found[k] else None
            Hm = sw.homography(*d) if d else None
            if Hm is not None and min(qual[k].get(i, (0.0, (0.0, 0.0)))[0] for i in d[1]) < MIN_MARGIN:
                Hm = None                                # a frame caught mid-swap (blended bits)
            if Hm is not None:
                pattern, seen_ids, cs = d
                disp = gf.an.marker_corners_display([0, 1, 2, 3] if pattern == "A" else [4, 5, 6, 7])
                src = np.vstack([disp[i] for i in seen_ids]).astype(np.float64)
                dst = np.vstack([cs[i] for i in seen_ids])
                resid = float(np.linalg.norm(cv2.perspectiveTransform(src.reshape(-1, 1, 2), Hm).reshape(-1, 2) - dst, axis=1).mean())
                qm = [qual[k].get(i, (0.0, (0.0, 0.0))) for i in seen_ids]
                q = {"margin": min(m for m, _ in qm), "sharp": float(np.median([x[0] for _, x in qm])),
                     "sharp_min": float(np.median([x[1] for _, x in qm])), "resid": resid,
                     "markers": len(seen_ids)}
                todo.append((lens, d, Hm, k * half, q))
        self.pending.append((todo, im, (half, h)))      # im is kept alive until flush()
        return len(self.pending) - 1

    def flush(self):
        """Warp + row-segment sums of every queued lens in ONE fused GPU launch -> per queued frame: records."""
        cp = gf._cp
        flat = [(i, t) for i, (todo, _, _) in enumerate(self.pending) for t in todo]
        res = [[] for _ in self.pending]
        if flat:
            lab, count, ns = _labmap()
            nr = len(count)
            ow, oh = int(gp.W * gf.SCALE), int(gp.H * gf.SCALE)
            imgs = _ptrs([self.pending[i][1] for i, _ in flat])
            x0s = cp.asarray([t[3] for _, t in flat], cp.int32)
            S = np.diag([1 / gf.SCALE, 1 / gf.SCALE, 1.0])
            Ms = cp.asarray(np.stack([t[2] @ S for _, t in flat]).astype(np.float64))
            acc = cp.zeros((len(flat), nr, 5), cp.float64)
            half, h = self.pending[0][2]
            rowpix = self.pending[0][1].shape[1]
            _K["warpsum"](((ow + 15) // 16, (oh + 15) // 16, len(flat)), (16, 16, 1),
                          (imgs, x0s, np.int32(rowpix), np.int32(half), np.int32(h), gf._bgr(), Ms, lab,
                           np.int32(ow), np.int32(oh), np.int32(nr), np.int32(an_CLIP()), acc),
                          shared_mem=nr * 5 * 4)
            acc = acc.get()
            for j, (i, (lens, d, Hm, _, q)) in enumerate(flat):
                a = acc[j]
                ok = (a[:, 3] == count) & (count > 0)
                lev = np.full((nr, 3), np.nan)
                clip = np.ones(nr)
                lev[ok] = a[ok, :3] / count[ok, None]
                clip[ok] = a[ok, 4] / count[ok]
                pattern, seen_ids, cs = d
                rec = sw.lens_record(lens, pattern, seen_ids, cs, Hm, lev.reshape(gp.ROWS, ns, 3),
                                     clip.reshape(gp.ROWS, ns), self.pending[i][2], self.squeeze)
                rec["q"] = q
                res[i].append(rec)
        self.pending = []
        return res


_LABMAP = {}


def an_CLIP():
    import analyse
    return analyse.CLIP


def _labmap():
    """Label map (GPU int32, -1 = not sampled) of the row segments + pixels per label (host)."""
    key = (gp.ROWS, tuple(n for n, _ in gp.SEGMENTS))
    if key not in _LABMAP:
        ow, oh = int(gp.W * gf.SCALE), int(gp.H * gf.SCALE)
        lab = np.full((oh, ow), -1, np.int32)
        rr, _ = gp.rows()
        ns = len(gp.SEGMENTS)
        for r, (y0, y1) in enumerate(rr):
            hh = y1 - y0
            ys0, ys1 = int((y0 + 0.25 * hh) * gf.SCALE), int((y1 - 0.25 * hh) * gf.SCALE)
            for s_, (x0, x1, _, _) in enumerate(gp.segments()):
                ww = x1 - x0
                xs0, xs1 = int((x0 + 0.15 * ww) * gf.SCALE), int((x1 - 0.15 * ww) * gf.SCALE)
                lab[ys0:ys1, xs0:xs1] = r * ns + s_
        count = np.bincount(lab[lab >= 0], minlength=gp.ROWS * ns).astype(np.float64)
        _LABMAP[key] = (gf._cp.asarray(lab), count, ns)
    return _LABMAP[key]


def records(frames, squeeze=sw.SQUEEZE):
    """Per frame: list of per-lens records (same keys as sweep.frame_records)."""
    from concurrent.futures import ThreadPoolExecutor
    _init()
    st = Stream(squeeze)
    res = []
    with ThreadPoolExecutor(max_workers=8) as ex:
        data = list(ex.map(lambda fp: open(fp, "rb").read(), frames))
        for b0 in range(0, len(data), BATCH):
            ims = gf._decode(data[b0:b0 + BATCH], ex)
            slots = [None if im is None else st.frame(im) for im in ims]
            got = st.flush()
            res += [[] if j is None else got[j] for j in slots]
    if os.environ.get("WEAVE_QA_DEBUG"):
        print(f"gpu_flow: {st.acquisitions} ArUco searches for {len(frames)} frames")
    return res
