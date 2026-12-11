"""ctypes bridge to native/wqa_native.dll: the live analysis's per-frame host math in C++.

Falls back to the numpy code when the DLL is missing (build it with native/build.bat) or when
WEAVE_QA_NATIVE=0. Each function returns exactly what the numpy routine it replaces returns;
test_weave_qa.py compares both paths.
"""
import ctypes
import os

import numpy as np

_DLL = None
_TRIED = False
_P = np.ctypeslib.ndpointer
_SEG_BGR = [(8, 8, 8), (12, 12, 12), (16, 16, 16), (20, 20, 20), (26, 26, 26), (32, 32, 32), (40, 40, 40),
            (48, 48, 48), (0, 0, 32), (0, 32, 0), (32, 0, 0)]                  # = SEG_BGR in wqa_native.cpp


def lib():
    """The loaded DLL, or None."""
    global _DLL, _TRIED
    if _TRIED:
        return _DLL
    _TRIED = True
    if os.environ.get("WEAVE_QA_NATIVE", "1") == "0":
        return None
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "native", "wqa_native.dll")
    if not os.path.exists(path):
        return None
    import pattern
    if [tuple(c) for _, c in pattern.SEGMENTS] != _SEG_BGR:       # the C++ table must match the pattern
        return None
    try:
        d = ctypes.CDLL(path)
    except OSError:
        return None
    d.wqa_refine.restype = None
    d.wqa_refine.argtypes = [ctypes.c_int, ctypes.c_int,
                             _P(np.float64, flags="C"), _P(np.uint8, flags="C"), _P(np.float32, flags="C"),
                             _P(np.float64, flags="C"), _P(np.uint8, flags="C"), _P(np.float64, flags="C")]
    d.wqa_lens.restype = ctypes.c_int
    d.wqa_lens.argtypes = [ctypes.c_int, ctypes.c_int, _P(np.float64, flags="C"), _P(np.float64, flags="C")] + \
        [_P(np.float64, flags="C")] * 4 + [ctypes.POINTER(ctypes.c_double)]
    _DLL = d
    return d


def refine_fit(e, ok, sh):
    """e (M,4,U,2) edge points, ok (M,4,U) bool, sh (M,4,U) sharpness ->
    (corners (M,4,2), good (M,) bool, sharp (M,2): overall median, blurriest side)."""
    d = lib()
    m, _, u, _ = e.shape
    corners = np.empty((m, 4, 2), np.float64)
    good = np.empty(m, np.uint8)
    sharp = np.empty((m, 2), np.float64)
    d.wqa_refine(m, u, np.ascontiguousarray(e, np.float64), np.ascontiguousarray(ok, np.uint8),
                 np.ascontiguousarray(sh, np.float32), corners, good, sharp)
    return corners, good.astype(bool), sharp


def lens_stats(pattern, lens, lev, clip):
    """-> (xt per segment, check, black, lit, lens xt), NaN = None; or None to use numpy."""
    import pattern as gp
    if gp.SEGMENTS is not gp.LEVELS["dim"]:     # the C++ table is the "dim" order; others use numpy
        return None
    d = lib()
    xt, check, black, lit = (np.empty(lev.shape[1], np.float64) for _ in range(4))
    out = ctypes.c_double()
    r = d.wqa_lens(int(pattern == "A"), int(lens == "L"), np.ascontiguousarray(lev, np.float64),
                   np.ascontiguousarray(clip, np.float64), xt, check, black, lit, ctypes.byref(out))
    return None if r else (xt, check, black, lit, out.value)
