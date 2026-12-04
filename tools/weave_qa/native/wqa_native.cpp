// Weave QA native helpers: the per-frame host math of the live analysis, moved out of numpy.
//
// Python calls these through ctypes (native.py); each mirrors a numpy routine exactly
// (gpu_flow._refine's line fit, analyse.response + segment_crosstalk + sweep.lens_record's
// statistics), and test_weave_qa.py checks both paths agree on recorded and synthetic frames.
// NaN marks "no value" everywhere, as in the numpy code.
//
// Build: tools/weave_qa/native/build.bat (MSVC, /O2) -> wqa_native.dll next to this file.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#define API extern "C" __declspec(dllexport)

static const double NaN = std::nan("");

// median of the finite values (numpy nanmedian; NaN when there are none)
template <class T> static double nanmedian(const T* v, int n) {
    double buf[64];
    int k = 0;
    for (int i = 0; i < n && k < 64; i++)
        if (std::isfinite((double)v[i])) buf[k++] = (double)v[i];
    if (!k) return NaN;
    std::sort(buf, buf + k);
    return (k & 1) ? buf[k / 2] : 0.5 * (buf[k / 2 - 1] + buf[k / 2]);
}

API int wqa_version() { return 1; }

// ------------------------------------------------------------------ marker edge fit
struct Fit { double cx, cy, dx, dy; };

static Fit fit_side(const double* e, const uint8_t* ok, int nu) {
    double sw = 0, sx = 0, sy = 0;
    for (int i = 0; i < nu; i++) if (ok[i]) { sw += 1; sx += e[2 * i]; sy += e[2 * i + 1]; }
    double d = std::max(sw, 1.0);
    double cx = sx / d, cy = sy / d, cxx = 0, cyy = 0, cxy = 0;
    for (int i = 0; i < nu; i++) if (ok[i]) {
        double x = e[2 * i] - cx, y = e[2 * i + 1] - cy;
        cxx += x * x; cyy += y * y; cxy += x * y;
    }
    double a = 0.5 * std::atan2(2 * cxy, cxx - cyy);
    return {cx, cy, std::cos(a), std::sin(a)};
}

// one outlier pass: ok -> ok2 (points nearer the line than max(0.75, 2.5 x median residual))
static bool reject(const double* e, const uint8_t* ok, const Fit& f, int nu, uint8_t* ok2) {
    double res[64];
    double tmp[64];
    for (int i = 0; i < nu; i++) {
        double x = e[2 * i] - f.cx, y = e[2 * i + 1] - f.cy;
        res[i] = std::fabs(x * -f.dy + y * f.dx);
        tmp[i] = ok[i] ? res[i] : NaN;
    }
    double med = nanmedian(tmp, nu);
    double lim = std::max(0.75, 2.5 * (std::isnan(med) ? 0.0 : med));
    bool changed = false;
    for (int i = 0; i < nu; i++) {
        ok2[i] = ok[i] && res[i] < lim;
        changed |= ok2[i] != ok[i];
    }
    return changed;
}

// m markers x 4 sides x nu edge points.
//   e: (m,4,nu,2) edge points; ok: (m,4,nu) 1 where an edge was found; sh: (m,4,nu) edge
//   sharpness (NaN where none).  -> corners (m,4,2); good (m); sharp (m,2): overall median and
//   the blurriest side's median (0 when a side has none), as gpu_flow._refine(metrics=True).
API void wqa_refine(int m, int nu, const double* e, const uint8_t* ok_in, const float* sh,
                    double* corners, uint8_t* good, double* sharp) {
    std::vector<uint8_t> ok(ok_in, ok_in + (size_t)m * 4 * nu), ok2(ok.size()), ok3(ok.size());
    for (int j = 0; j < m; j++) {
        Fit f[4];
        bool g = true;
        for (int k = 0; k < 4; k++) {
            size_t o = ((size_t)j * 4 + k) * nu;
            const double* ek = e + 2 * o;
            f[k] = fit_side(ek, &ok[o], nu);
            const uint8_t* fin = &ok[o];
            if (reject(ek, &ok[o], f[k], nu, &ok2[o])) {     // refit once without the outliers
                f[k] = fit_side(ek, &ok2[o], nu);
                reject(ek, &ok2[o], f[k], nu, &ok3[o]);
                fin = &ok3[o];
            }
            int n = 0;
            for (int i = 0; i < nu; i++) n += fin[i];
            g &= n >= 5;                                       // every side needs 5 edge points
        }
        // numpy refits every marker when ANY marker changed, but an unchanged marker's refit is
        // identical, so the per-marker decision above gives the same lines and the same mask.
        for (int k = 0; k < 4; k++) {                          // corner k = side k-1 x side k
            const Fit& p = f[(k + 3) % 4];
            const Fit& c = f[k];
            double a00 = p.dx, a01 = -c.dx, a10 = p.dy, a11 = -c.dy;
            double det = a00 * a11 - a01 * a10;
            double bx = c.cx - p.cx, by = c.cy - p.cy, t;
            if (std::fabs(det) > 1e-6) t = (bx * a11 - a01 * by) / det;
            else { t = bx; g = false; }
            corners[((size_t)j * 4 + k) * 2] = p.cx + t * p.dx;
            corners[((size_t)j * 4 + k) * 2 + 1] = p.cy + t * p.dy;
        }
        good[j] = g;
        const float* s = sh + (size_t)j * 4 * nu;
        double all = nanmedian(s, 4 * nu);
        sharp[2 * j] = std::isnan(all) ? 0.0 : all;
        double mn = INFINITY;
        int sides = 0;
        for (int k = 0; k < 4; k++) {
            double v = nanmedian(s + k * nu, nu);
            if (!std::isnan(v)) { sides++; mn = std::min(mn, v); }
        }
        sharp[2 * j + 1] = sides == 4 ? mn : 0.0;
    }
}

// ------------------------------------------------------------------ crosstalk per lens
// Segment table (pattern.SEGMENTS): 8 greys then red, green, blue (BGR codes).
static const int NSEG = 11, ROWS = 4;
static const int SEG_BGR[NSEG][3] = {{8, 8, 8}, {12, 12, 12}, {16, 16, 16}, {20, 20, 20}, {26, 26, 26},
                                     {32, 32, 32}, {40, 40, 40}, {48, 48, 48},
                                     {0, 0, 32}, {0, 32, 0}, {32, 0, 0}};
static const int NGREY = 8;
static const double CLIP_FRAC = 0.01, MIN_SIGNAL = 6.0, CHECK_LO = 0.75, CHECK_HI = 1.33;
static const double LUMA[3] = {0.0722, 0.7152, 0.2126};

struct Curve { int n = 0; double x[NSEG + 1], y[NSEG + 1]; };

static double to_light(double v, const Curve& c) {
    if (std::isnan(v)) return NaN;
    if (v > c.x[c.n - 1] + 1.0) return NaN;                 // brighter than the brightest step
    if (v <= c.x[0]) return c.y[0];                          // np.interp clamps at both ends
    if (v >= c.x[c.n - 1]) return c.y[c.n - 1];
    int i = 1;
    while (c.x[i] < v) i++;
    double t = (v - c.x[i - 1]) / (c.x[i] - c.x[i - 1]);
    return c.y[i - 1] + t * (c.y[i] - c.y[i - 1]);
}

// lev (4,11,3) camera levels (NaN = row/segment not seen), clip (4,11) clipped fractions.
// -> per segment xt %, self-check ratio, black-row level, lit-rows level (NaN = None), and the
// lens's crosstalk (median of the grey segments passing the self-check; NaN = none).
// Returns 0, or -1 when the frame needs the Python path (black row not seen at all).
API int wqa_lens(int pattern_a, int lens_l, const double* lev, const double* clip,
                 double* xt, double* check, double* black, double* lit, double* xt_lens) {
#define LEV(r, s, c) lev[((r) * NSEG + (s)) * 3 + (c)]
#define CLIP(r, s) clip[(r) * NSEG + (s)]
    Curve cur[3];
    bool have[3];
    for (int c = 0; c < 3; c++) {
        double sum = 0;
        int n = 0;
        for (int s = 0; s < NSEG; s++) if (!std::isnan(LEV(1, s, c))) { sum += LEV(1, s, c); n++; }
        if (!n) return -1;
        double px[NSEG + 1], py[NSEG + 1];
        int k = 0;
        px[k] = sum / n; py[k++] = 0.0;
        for (int s = 0; s < NGREY; s++)
            if (CLIP(3, s) <= CLIP_FRAC && !std::isnan(LEV(3, s, c))) {
                px[k] = LEV(3, s, c);
                py[k++] = std::pow(SEG_BGR[s][c] / 255.0, 2.2);
            }
        int idx[NSEG + 1];
        for (int i = 0; i < k; i++) idx[i] = i;
        std::sort(idx, idx + k, [&](int a, int b) { return px[a] < px[b] || (px[a] == px[b] && py[a] < py[b]); });
        Curve& cv = cur[c];
        cv.n = k;
        for (int i = 0; i < k; i++) { cv.x[i] = px[idx[i]]; cv.y[i] = py[idx[i]]; }
        bool ok = k >= 3;
        for (int i = 1; i < k && ok; i++) ok = cv.x[i] - cv.x[i - 1] > 0.5;   // a rising curve
        have[c] = ok;
    }
    int own_r = (pattern_a == lens_l) ? 0 : 2, wrong_r = 2 - own_r;
    double good[NSEG];
    int ng = 0;
    for (int s = 0; s < NSEG; s++) {
        int chans[3], nc;
        if (s < NGREY) { chans[0] = 0; chans[1] = 1; chans[2] = 2; nc = 3; }
        else {
            int b = 0;
            for (int c = 1; c < 3; c++) if (SEG_BGR[s][c] > SEG_BGR[s][b]) b = c;
            chans[0] = b; nc = 1;
        }
        xt[s] = check[s] = NaN;
        // black / lit levels for the reflection filter (nanmean of the row's channels)
        double sb = 0, sl = 0;
        int nb = 0, nl = 0;
        for (int c = 0; c < 3; c++) {
            if (!std::isnan(LEV(1, s, c))) { sb += LEV(1, s, c); nb++; }
            for (int r : {0, 2, 3}) if (!std::isnan(LEV(r, s, c))) { sl += LEV(r, s, c); nl++; }
        }
        black[s] = nb ? sb / nb : NaN;
        lit[s] = nl ? sl / nl : NaN;
        bool skip = std::max(std::max(CLIP(own_r, s), CLIP(wrong_r, s)), CLIP(3, s)) > CLIP_FRAC;
        for (int i = 0; i < nc; i++) skip |= !have[chans[i]];
        if (skip) continue;
        double Lv[4][3];
        const int rows[4] = {own_r, wrong_r, 3, 1};
        for (int q = 0; q < 4; q++)
            for (int i = 0; i < nc; i++) Lv[q][i] = to_light(LEV(rows[q], s, chans[i]), cur[chans[i]]);
        // gate on the reference row (lit in both views); nanmax over the channels
        double sig = -INFINITY;
        bool any = false;
        for (int i = 0; i < nc; i++) {
            double d = LEV(3, s, chans[i]) - LEV(1, s, chans[i]);
            if (!std::isnan(d)) { sig = std::max(sig, d); any = true; }
        }
        bool own_nan = false;
        for (int i = 0; i < nc; i++) own_nan |= std::isnan(Lv[0][i]);
        if ((any && sig < MIN_SIGNAL) || own_nan) continue;
        double wsum = 0;
        for (int i = 0; i < nc; i++) wsum += LUMA[chans[i]];
        double own = 0, wrong = 0, ref = 0;
        for (int i = 0; i < nc; i++) {
            double w = LUMA[chans[i]] / wsum;
            own += w * (Lv[0][i] - Lv[3][i]);
            wrong += w * (Lv[1][i] - Lv[3][i]);
            ref += w * (Lv[2][i] - Lv[3][i]);
        }
        xt[s] = own > 1e-6 ? 100.0 * wrong / own : NaN;
        check[s] = ref > 1e-6 ? (own + wrong) / ref : NaN;
        if (s < NGREY && !std::isnan(xt[s]) && check[s] >= CHECK_LO && check[s] <= CHECK_HI)
            good[ng++] = xt[s];
    }
    *xt_lens = nanmedian(good, ng);
    return 0;
#undef LEV
#undef CLIP
}
