// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043) R2: vendor-neutral stereo
 *         rectification. See u_stereo_rectify.h.
 *
 * The geometry is Bouguet's algorithm exactly as OpenCV's cvStereoRectify
 * implements it (horizontal pair, CALIB_ZERO_DISPARITY, alpha = 0), so the
 * numbers can be golden-tested against OpenCV without depending on it:
 *
 *  1. split the relative rotation in half (each camera turns by -om/2 / +om/2
 *     so both look the same way): r_r = rodrigues(-rodrigues_inv(R) / 2);
 *  2. rotate both about the axis t x e_x so the baseline becomes the x axis:
 *     R1 = wR * r_r^T, R2 = wR * r_r;
 *  3. common focal = the smaller fy (reduced for barrel lenses, as OpenCV);
 *     common principal point = the mean of both eyes' rectified corner
 *     centroids (one cy for row alignment, one cx for zero disparity at
 *     infinity);
 *  4. alpha = 0: zoom about the principal point until the inner rectangle of
 *     every eye's rectified raw-image border covers the whole output — then
 *     verified on every border pixel of the real maps and nudged up until no
 *     output pixel samples outside its raw image (no black corners).
 *
 * @ingroup aux_util
 */

#include "util/u_stereo_rectify.h"
#include "util/u_debug.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define U_STEREO_RECTIFY_HAVE_NEON 1
#endif

#if defined(__GNUC__) || defined(__clang__)
#define RECT_FORCE_INLINE inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#define RECT_FORCE_INLINE __forceinline
#else
#define RECT_FORCE_INLINE inline
#endif


/*
 *
 * Small 3x3 helpers.
 *
 */

/*
 * Flat row-major 3x3 (m[i * 3 + j]): a `double (*)[3]` -> `const double (*)[3]`
 * argument is a -Wpedantic warning before C23 (GCC/MinGW), a flat pointer is not.
 */
#define M3(m) (&(m)[0][0])

static void
mat3_mul(const double *a, const double *b, double *out)
{
	double r[9];
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			r[i * 3 + j] =
			    a[i * 3 + 0] * b[0 * 3 + j] + a[i * 3 + 1] * b[1 * 3 + j] + a[i * 3 + 2] * b[2 * 3 + j];
		}
	}
	memcpy(out, r, sizeof(r));
}

static void
mat3_transpose(const double *a, double *out)
{
	double r[9];
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			r[i * 3 + j] = a[j * 3 + i];
		}
	}
	memcpy(out, r, sizeof(r));
}

static void
mat3_vec(const double *a, const double v[3], double out[3])
{
	double r[3];
	for (int i = 0; i < 3; i++) {
		r[i] = a[i * 3 + 0] * v[0] + a[i * 3 + 1] * v[1] + a[i * 3 + 2] * v[2];
	}
	memcpy(out, r, sizeof(r));
}

//! a^T * v
static void
mat3t_vec(const double *a, const double v[3], double out[3])
{
	double r[3];
	for (int i = 0; i < 3; i++) {
		r[i] = a[0 * 3 + i] * v[0] + a[1 * 3 + i] * v[1] + a[2 * 3 + i] * v[2];
	}
	memcpy(out, r, sizeof(r));
}

void
u_stereo_rectify_rodrigues(const double rvec[3], double out[3][3])
{
	double th = sqrt(rvec[0] * rvec[0] + rvec[1] * rvec[1] + rvec[2] * rvec[2]);
	if (th < 1e-15) {
		memset(out, 0, sizeof(double) * 9);
		out[0][0] = out[1][1] = out[2][2] = 1.0;
		return;
	}
	double x = rvec[0] / th, y = rvec[1] / th, z = rvec[2] / th;
	double c = cos(th), s = sin(th), C = 1.0 - c;
	out[0][0] = c + x * x * C;
	out[0][1] = x * y * C - z * s;
	out[0][2] = x * z * C + y * s;
	out[1][0] = y * x * C + z * s;
	out[1][1] = c + y * y * C;
	out[1][2] = y * z * C - x * s;
	out[2][0] = z * x * C - y * s;
	out[2][1] = z * y * C + x * s;
	out[2][2] = c + z * z * C;
}

void
u_stereo_rectify_rodrigues_inv(const double m[3][3], double out_rvec[3])
{
	double rx = m[2][1] - m[1][2];
	double ry = m[0][2] - m[2][0];
	double rz = m[1][0] - m[0][1];
	double s = sqrt(rx * rx + ry * ry + rz * rz) * 0.5;
	double c = (m[0][0] + m[1][1] + m[2][2] - 1.0) * 0.5;
	c = c > 1.0 ? 1.0 : c < -1.0 ? -1.0 : c;
	double th = atan2(s, c);
	if (s < 1e-5) {
		if (c > 0.0) {
			// Near identity: theta ~ s, vec = r / 2 (first order, exact to O(th^3)).
			out_rvec[0] = rx * 0.5;
			out_rvec[1] = ry * 0.5;
			out_rvec[2] = rz * 0.5;
			return;
		}
		// Near pi: the axis from the diagonal.
		double t[3] = {(m[0][0] + 1.0) * 0.5, (m[1][1] + 1.0) * 0.5, (m[2][2] + 1.0) * 0.5};
		double ax = sqrt(t[0] > 0 ? t[0] : 0), ay = sqrt(t[1] > 0 ? t[1] : 0), az = sqrt(t[2] > 0 ? t[2] : 0);
		if (m[0][1] < 0) {
			ay = -ay;
		}
		if (m[0][2] < 0) {
			az = -az;
		}
		if (fabs(ax) < fabs(ay) && fabs(ax) < fabs(az) && (m[1][2] > 0) != (ay * az > 0)) {
			az = -az;
		}
		double n = sqrt(ax * ax + ay * ay + az * az);
		n = n > 0 ? th / n : 0;
		out_rvec[0] = ax * n;
		out_rvec[1] = ay * n;
		out_rvec[2] = az * n;
		return;
	}
	double k = th / (2.0 * s);
	out_rvec[0] = rx * k;
	out_rvec[1] = ry * k;
	out_rvec[2] = rz * k;
}


/*
 *
 * Lens models.
 *
 */

void
u_stereo_rectify_distort(const struct u_stereo_rectify_lens *l, double x, double y, double *out_x, double *out_y)
{
	switch (l->model) {
	case U_STEREO_RECTIFY_MODEL_RADTAN5:
	case U_STEREO_RECTIFY_MODEL_RADTAN8: {
		const double *d = l->d;
		double k4 = 0, k5 = 0, k6 = 0;
		if (l->model == U_STEREO_RECTIFY_MODEL_RADTAN8) {
			k4 = d[5];
			k5 = d[6];
			k6 = d[7];
		}
		double r2 = x * x + y * y, r4 = r2 * r2, r6 = r4 * r2;
		double cdist = 1.0 + d[0] * r2 + d[1] * r4 + d[4] * r6;
		double icdist = 1.0 / (1.0 + k4 * r2 + k5 * r4 + k6 * r6);
		double a1 = 2.0 * x * y, a2 = r2 + 2.0 * x * x, a3 = r2 + 2.0 * y * y;
		*out_x = x * cdist * icdist + d[2] * a1 + d[3] * a2;
		*out_y = y * cdist * icdist + d[2] * a3 + d[3] * a1;
		return;
	}
	case U_STEREO_RECTIFY_MODEL_KB4: {
		double r = sqrt(x * x + y * y);
		if (r < 1e-12) {
			*out_x = x;
			*out_y = y;
			return;
		}
		double th = atan(r), t2 = th * th, t4 = t2 * t2, t6 = t4 * t2, t8 = t4 * t4;
		double thd = th * (1.0 + l->d[0] * t2 + l->d[1] * t4 + l->d[2] * t6 + l->d[3] * t8);
		double s = thd / r;
		*out_x = x * s;
		*out_y = y * s;
		return;
	}
	default:
		*out_x = x;
		*out_y = y;
		return;
	}
}

void
u_stereo_rectify_undistort_pixel(
    const struct u_stereo_rectify_lens *l, double u, double v, double *out_x, double *out_y)
{
	double x0 = (u - l->cx) / l->fx;
	double y0 = (v - l->cy) / l->fy;
	switch (l->model) {
	case U_STEREO_RECTIFY_MODEL_RADTAN5:
	case U_STEREO_RECTIFY_MODEL_RADTAN8: {
		const double *d = l->d;
		double k4 = 0, k5 = 0, k6 = 0;
		if (l->model == U_STEREO_RECTIFY_MODEL_RADTAN8) {
			k4 = d[5];
			k5 = d[6];
			k6 = d[7];
		}
		// OpenCV's fixed-point iteration, run to convergence.
		double x = x0, y = y0;
		for (int it = 0; it < 100; it++) {
			double r2 = x * x + y * y;
			double icdist =
			    (1.0 + ((k6 * r2 + k5) * r2 + k4) * r2) / (1.0 + ((d[4] * r2 + d[1]) * r2 + d[0]) * r2);
			if (!(icdist > 0.0)) {
				break; // outside the model's invertible range: keep the last estimate
			}
			double dx = 2.0 * d[2] * x * y + d[3] * (r2 + 2.0 * x * x);
			double dy = d[2] * (r2 + 2.0 * y * y) + 2.0 * d[3] * x * y;
			double nx = (x0 - dx) * icdist, ny = (y0 - dy) * icdist;
			double delta = fabs(nx - x) + fabs(ny - y);
			x = nx;
			y = ny;
			if (delta < 1e-14) {
				break;
			}
		}
		*out_x = x;
		*out_y = y;
		return;
	}
	case U_STEREO_RECTIFY_MODEL_KB4: {
		double thd = sqrt(x0 * x0 + y0 * y0);
		if (thd < 1e-12) {
			*out_x = x0;
			*out_y = y0;
			return;
		}
		// Newton on theta(1 + k1 th^2 + ...) = thd.
		double th = thd;
		for (int it = 0; it < 50; it++) {
			double t2 = th * th, t4 = t2 * t2, t6 = t4 * t2, t8 = t4 * t4;
			double f = th * (1.0 + l->d[0] * t2 + l->d[1] * t4 + l->d[2] * t6 + l->d[3] * t8) - thd;
			double df =
			    1.0 + 3.0 * l->d[0] * t2 + 5.0 * l->d[1] * t4 + 7.0 * l->d[2] * t6 + 9.0 * l->d[3] * t8;
			double step = f / df;
			th -= step;
			if (fabs(step) < 1e-15) {
				break;
			}
		}
		double s = tan(th) / thd;
		*out_x = x0 * s;
		*out_y = y0 * s;
		return;
	}
	default:
		*out_x = x0;
		*out_y = y0;
		return;
	}
}


/*
 *
 * Geometry.
 *
 */

/*
 * The vertical correction (u_stereo_rectify_input::v_offset / v_slope): output
 * normalized row y -> uncorrected rectified row, and back. s = -1 left, +1 right.
 */
static inline double
vcorr_src(const struct u_stereo_rectify_result *r, uint32_t e, double y)
{
	const double s = e == 0 ? -0.5 : 0.5;
	return y * (1.0 + s * r->v_slope) + s * r->v_offset;
}

static inline double
vcorr_out(const struct u_stereo_rectify_result *r, uint32_t e, double y_src)
{
	const double s = e == 0 ? -0.5 : 0.5;
	return (y_src - s * r->v_offset) / (1.0 + s * r->v_slope);
}

//! RAW pixel of eye @p e -> normalized OUTPUT coordinates (correction applied).
static bool
raw_to_rect_norm(const struct u_stereo_rectify_result *r, uint32_t e, double u, double v, double *ox, double *oy)
{
	double x, y;
	u_stereo_rectify_undistort_pixel(&r->raw[e], u, v, &x, &y);
	double p[3] = {x, y, 1.0}, q[3];
	mat3_vec(M3(r->rot[e]), p, q);
	if (q[2] <= 1e-12) {
		return false;
	}
	*ox = q[0] / q[2];
	*oy = vcorr_out(r, e, q[1] / q[2]);
	return true;
}

//! RAW pixel of eye @p e -> rectified pixel under (f, cx, cy). false = behind.
static bool
raw_to_rect(const struct u_stereo_rectify_result *r, uint32_t e, double u, double v, double *ou, double *ov)
{
	double x, y;
	if (!raw_to_rect_norm(r, e, u, v, &x, &y)) {
		return false;
	}
	*ou = r->f * x + r->cx;
	*ov = r->f * y + r->cy;
	return true;
}

bool
u_stereo_rectify_rect_from_raw(
    const struct u_stereo_rectify_result *r, uint32_t eye, double u, double v, double *out_u, double *out_v)
{
	return eye < 2 && raw_to_rect(r, eye, u, v, out_u, out_v);
}

bool
u_stereo_rectify_map_point(
    const struct u_stereo_rectify_result *r, uint32_t eye, double u, double v, double *out_x, double *out_y)
{
	return u_stereo_rectify_map_point_motion(r, eye, u, v, NULL, out_x, out_y);
}

bool
u_stereo_rectify_map_point_motion(const struct u_stereo_rectify_result *r,
                                  uint32_t eye,
                                  double u,
                                  double v,
                                  const double early_from_late[9],
                                  double *out_x,
                                  double *out_y)
{
	double p[3] = {(u - r->cx) / r->f, vcorr_src(r, eye, (v - r->cy) / r->f), 1.0}, q[3];
	mat3t_vec(M3(r->rot[eye]), p, q); // raw ray = R_e^T * rectified ray
	if (early_from_late != NULL) {
		// q is the ray at the EARLY eye's instant; the late frame saw that
		// direction at d_late = M^T d_early (M = early_from_late, a rotation).
		mat3t_vec(early_from_late, q, q);
	}
	if (q[2] <= 1e-12) {
		return false;
	}
	double xd, yd;
	u_stereo_rectify_distort(&r->raw[eye], q[0] / q[2], q[1] / q[2], &xd, &yd);
	*out_x = r->raw[eye].fx * xd + r->raw[eye].cx;
	*out_y = r->raw[eye].fy * yd + r->raw[eye].cy;
	return true;
}

//! Does every border pixel of both eyes' output sample inside its raw image?
static bool
border_valid(const struct u_stereo_rectify_result *r)
{
	const double wmax = (double)r->width - 1.0, hmax = (double)r->height - 1.0;
	for (uint32_t e = 0; e < 2; e++) {
		for (uint32_t i = 0; i < 2 * (r->width + r->height); i++) {
			double u, v;
			if (i < r->width) {
				u = i, v = 0;
			} else if (i < 2 * r->width) {
				u = i - r->width, v = hmax;
			} else if (i < 2 * r->width + r->height) {
				u = 0, v = i - 2 * r->width;
			} else {
				u = wmax, v = i - 2 * r->width - r->height;
			}
			double x, y;
			if (!u_stereo_rectify_map_point(r, e, u, v, &x, &y) || x < 0.0 || y < 0.0 || x > wmax ||
			    y > hmax) {
				return false;
			}
		}
	}
	return true;
}

bool
u_stereo_rectify_compute(const struct u_stereo_rectify_input *in, struct u_stereo_rectify_result *out)
{
	memset(out, 0, sizeof(*out));
	if (in->width < 8 || in->height < 8) {
		return false;
	}
	const double nx = in->width, ny = in->height;
	out->width = in->width;
	out->height = in->height;
	out->v_offset = in->v_offset;
	out->v_slope = in->v_slope;
	if (!(fabs(in->v_offset) < 0.5) || !(fabs(in->v_slope) < 0.5)) {
		return false; // not a small correction (or NaN)
	}

	// 0. Intrinsics at the frame size (pixel centres: u' = (u + 0.5) * s - 0.5).
	double sx = in->calib_width ? nx / (double)in->calib_width : 1.0;
	double sy = in->calib_height ? ny / (double)in->calib_height : 1.0;
	for (int e = 0; e < 2; e++) {
		struct u_stereo_rectify_lens *l = &out->raw[e];
		*l = in->eye[e];
		l->fx = in->eye[e].fx * sx;
		l->fy = in->eye[e].fy * sy;
		l->cx = (in->eye[e].cx + 0.5) * sx - 0.5;
		l->cy = (in->eye[e].cy + 0.5) * sy - 0.5;
		if (!(l->fx > 0.0) || !(l->fy > 0.0) || l->model > U_STEREO_RECTIFY_MODEL_KB4) {
			return false;
		}
	}
	double nt = sqrt(in->T[0] * in->T[0] + in->T[1] * in->T[1] + in->T[2] * in->T[2]);
	if (!(nt > 0.0)) {
		return false;
	}
	out->baseline = nt;

	// 1. Half rotation each.
	double om[3], r_r[3][3];
	u_stereo_rectify_rodrigues_inv(in->R, om);
	for (int i = 0; i < 3; i++) {
		om[i] *= -0.5;
	}
	u_stereo_rectify_rodrigues(om, r_r);
	double t[3];
	mat3_vec(M3(r_r), in->T, t);
	if (fabs(t[0]) < fabs(t[1])) {
		return false; // a vertical pair: not a side-by-side camera
	}

	// 2. Baseline onto the x axis.
	double c = t[0];
	double uu[3] = {c > 0.0 ? 1.0 : -1.0, 0.0, 0.0};
	double ww[3] = {t[1] * uu[2] - t[2] * uu[1], t[2] * uu[0] - t[0] * uu[2], t[0] * uu[1] - t[1] * uu[0]};
	double nw = sqrt(ww[0] * ww[0] + ww[1] * ww[1] + ww[2] * ww[2]);
	if (nw > 0.0) {
		double k = acos(fabs(c) / nt) / nw;
		for (int i = 0; i < 3; i++) {
			ww[i] *= k;
		}
	}
	double wR[3][3], r_rt[3][3];
	u_stereo_rectify_rodrigues(ww, wR);
	mat3_transpose(M3(r_r), M3(r_rt));
	mat3_mul(M3(wR), M3(r_rt), M3(out->rot[0]));
	mat3_mul(M3(wR), M3(r_r), M3(out->rot[1]));
	mat3_vec(M3(out->rot[1]), in->T, out->t_rect);

	// 3. Common focal: the smaller fy, shrunk for barrel lenses (OpenCV).
	double fc = DBL_MAX;
	for (int e = 0; e < 2; e++) {
		double f = out->raw[e].fy;
		double dk1 = (out->raw[e].model == U_STEREO_RECTIFY_MODEL_RADTAN5 ||
		              out->raw[e].model == U_STEREO_RECTIFY_MODEL_RADTAN8)
		                 ? out->raw[e].d[0]
		                 : 0.0;
		if (dk1 < 0.0) {
			f *= 1.0 + dk1 * (nx * nx + ny * ny) / (4.0 * f * f);
		}
		fc = f < fc ? f : fc;
	}
	if (!(fc > 0.0)) {
		return false;
	}

	//    Common principal point: each eye's rectified corner centroid, averaged.
	double ccx[2], ccy[2];
	for (uint32_t e = 0; e < 2; e++) {
		const double corners[4][2] = {{0, 0}, {nx - 1, 0}, {0, ny - 1}, {nx - 1, ny - 1}};
		double ax = 0, ay = 0;
		for (int k = 0; k < 4; k++) {
			double x, y;
			if (!raw_to_rect_norm(out, e, corners[k][0], corners[k][1], &x, &y)) {
				return false;
			}
			ax += x;
			ay += y;
		}
		ccx[e] = (nx - 1) * 0.5 - fc * ax * 0.25;
		ccy[e] = (ny - 1) * 0.5 - fc * ay * 0.25;
	}
	out->cx = (ccx[0] + ccx[1]) * 0.5;
	out->cy = (ccy[0] + ccy[1]) * 0.5;
	out->f = fc;

	// 4. alpha = 0: the inner rectangle of each eye's rectified border (the 9x9
	//    grid OpenCV's icvGetRectangles uses) must cover the whole output.
	enum
	{
		N = 9
	};
	double s0 = 0.0;
	for (uint32_t e = 0; e < 2; e++) {
		double ix0 = -DBL_MAX, ix1 = DBL_MAX, iy0 = -DBL_MAX, iy1 = DBL_MAX;
		for (int i = 0; i < N; i++) {
			for (int j = 0; j < N; j++) {
				double u, v;
				if (!raw_to_rect(out, e, j * (nx - 1) / (N - 1), i * (ny - 1) / (N - 1), &u, &v)) {
					return false;
				}
				if (j == 0 && u > ix0) {
					ix0 = u;
				}
				if (j == N - 1 && u < ix1) {
					ix1 = u;
				}
				if (i == 0 && v > iy0) {
					iy0 = v;
				}
				if (i == N - 1 && v < iy1) {
					iy1 = v;
				}
			}
		}
		if (!(ix0 < out->cx && out->cx < ix1 && iy0 < out->cy && out->cy < iy1)) {
			return false; // the principal point is outside the valid region
		}
		double s = out->cx / (out->cx - ix0);
		double s2 = out->cy / (out->cy - iy0);
		double s3 = (nx - 1 - out->cx) / (ix1 - out->cx);
		double s4 = (ny - 1 - out->cy) / (iy1 - out->cy);
		s = s2 > s ? s2 : s;
		s = s3 > s ? s3 : s;
		s = s4 > s ? s4 : s;
		s0 = s > s0 ? s : s0;
	}
	out->crop_scale = s0;
	out->f = fc * s0;

	//    The 9-point inner rectangle is an approximation of the valid region's
	//    inscribed rectangle: verify on every border pixel of the real maps
	//    and zoom a little further until no output pixel samples outside.
	for (int it = 0; it < 200 && !border_valid(out); it++) {
		out->crop_scale *= 1.001;
		out->f = fc * out->crop_scale;
	}
	if (!border_valid(out)) {
		return false;
	}

	memset(out->P, 0, sizeof(out->P));
	for (int e = 0; e < 2; e++) {
		out->P[e][0][0] = out->f;
		out->P[e][0][2] = out->cx;
		out->P[e][1][1] = out->f;
		out->P[e][1][2] = out->cy;
		out->P[e][2][2] = 1.0;
	}
	out->P[1][0][3] = out->f * out->t_rect[0];
	return true;
}

uint32_t
u_stereo_rectify_build_map(const struct u_stereo_rectify_result *r, uint32_t eye, uint32_t sub, float *map_xy)
{
	if (sub == 0) {
		sub = 1;
	}
	const uint32_t w = r->width / sub, h = r->height / sub;
	const double half = (sub - 1) * 0.5; // sample centre offset in full-res pixels
	uint32_t valid = 0;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			double sxf, syf;
			float *o = map_xy + 2 * ((size_t)y * w + x);
			if (u_stereo_rectify_map_point(r, eye, x * (double)sub + half, y * (double)sub + half, &sxf,
			                               &syf)) {
				sxf = (sxf - half) / sub;
				syf = (syf - half) / sub;
				if (sxf >= 0.0 && syf >= 0.0 && sxf <= w - 1.0 && syf <= h - 1.0) {
					o[0] = (float)sxf;
					o[1] = (float)syf;
					valid++;
					continue;
				}
			}
			o[0] = -1.0f;
			o[1] = -1.0f;
		}
	}
	return valid;
}



/*
 *
 * CPU LUT.
 *
 * Two representations of the same map, both applied as an 8-bit-fraction
 * bilinear sample of the source:
 *
 *  - per-pixel taps (6 bytes per output sample): the original path, kept as
 *    the kill switch (DXR_STEREO_RECTIFY_GRID=0). For a 2x1280x720 NV12 pair
 *    it streams ~13.8 MB of taps per frame, which is what makes the remap
 *    memory-bound on a phone-class SoC;
 *  - a coarse grid (the default): the exact source position every `grid`
 *    output samples in x and y, 16.16 fixed point. Per row the grid is
 *    interpolated in y once; along each grid span the position then steps by
 *    a constant (B - A) / grid. A few KB instead of megabytes, and a
 *    fixed-step inner loop that NEON vectorises (8 samples at a time).
 *
 * The grid reproduces the taps' border behaviour exactly: a bit per output
 * sample records whether its EXACT map is inside the raw image (black if not,
 * read only in border spans); for a valid sample, the interpolated position is clamped the
 * same way the taps clamp theirs (both bilinear taps stay inside the eye's
 * half). Only the interior position differs, by the grid's interpolation
 * error, which is measured over every sample when the grid is built.
 *
 */

// -1 = the build's default (the grid where the NEON kernels exist, else the
// taps: on a desktop core the scalar grid kernel costs more than streaming the
// taps, measured in tests_stereo_rectify's [.perf] case).
DEBUG_GET_ONCE_NUM_OPTION(stereo_rectify_grid, "DXR_STEREO_RECTIFY_GRID", -1)
DEBUG_GET_ONCE_BOOL_OPTION(stereo_rectify_neon, "DXR_STEREO_RECTIFY_NEON", true)

#define GRID_MIN 8
#define GRID_MAX 32
//! Nodes per row per eye at the finest step: an eye is at most 16383 wide.
#define GRID_NODES_MAX ((16383 >> 3) + 2)

bool
u_stereo_rectify_have_neon(void)
{
#ifdef U_STEREO_RECTIFY_HAVE_NEON
	return true;
#else
	return false;
#endif
}

//! Fill eye @p e's taps from its float map (the original per-pixel LUT).
static void
taps_fill_eye(struct u_stereo_rectify_lut *lut, uint32_t e, uint32_t ew, uint32_t eh, const float *map)
{
	for (uint32_t y = 0; y < eh; y++) {
		for (uint32_t x = 0; x < ew; x++) {
			const float *m = map + 2 * ((size_t)y * ew + x);
			struct u_stereo_rectify_tap *t = &lut->taps[(size_t)y * lut->width + e * ew + x];
			if (m[0] < 0.0f) {
				t->sx = -1;
				t->sy = -1;
				t->wx = t->wy = 0;
				continue;
			}
			int ix = (int)floorf(m[0]), iy = (int)floorf(m[1]);
			int wx = (int)lrintf((m[0] - (float)ix) * 256.0f);
			int wy = (int)lrintf((m[1] - (float)iy) * 256.0f);
			if (wx >= 256) {
				ix++, wx = 0;
			}
			if (wy >= 256) {
				iy++, wy = 0;
			}
			// Keep both bilinear taps inside this eye's half.
			if (ix >= (int)ew - 1) {
				ix = (int)ew - 2, wx = 255;
			}
			if (iy >= (int)eh - 1) {
				iy = (int)eh - 2, wy = 255;
			}
			t->sx = (int16_t)(ix + (int)(e * ew));
			t->sy = (int16_t)iy;
			t->wx = (uint8_t)wx;
			t->wy = (uint8_t)wy;
		}
	}
}

//! The fast-run values [k0, k1) of (row @p y, eye @p e).
static inline uint16_t *
span_of(const struct u_stereo_rectify_lut *lut, uint32_t y, uint32_t e)
{
	return lut->span + ((size_t)y * 2 + e) * 2;
}

//! Bytes per row of the validity mask (one bit per SBS sample).
static inline size_t
valid_stride(const struct u_stereo_rectify_lut *lut)
{
	return ((size_t)lut->width + 7) / 8;
}

//! Whether SBS sample (@p x, @p y)'s exact map is inside the raw image.
static inline bool
sample_valid(const struct u_stereo_rectify_lut *lut, uint32_t x, uint32_t y)
{
	return (lut->valid_bits[(size_t)y * valid_stride(lut) + (x >> 3)] >> (x & 7)) & 1u;
}

//! Eye @p e's validity bits from its float map.
static void
grid_valid_eye(struct u_stereo_rectify_lut *lut, uint32_t e, const float *map)
{
	const uint32_t ew = lut->width / 2;
	for (uint32_t y = 0; y < lut->height; y++) {
		uint8_t *row = lut->valid_bits + (size_t)y * valid_stride(lut);
		for (uint32_t x = 0; x < ew; x++) {
			if (map[2 * ((size_t)y * ew + x)] >= 0.0f) {
				const uint32_t sx = e * ew + x;
				row[sx >> 3] |= (uint8_t)(1u << (sx & 7));
			}
		}
	}
}

//! Eye @p e's grid nodes: the exact map at every grid-th sample, 16.16 (@p m:
//! an optional early_from_late motion rotation, see u_stereo_rectify_map_point_motion).
static bool
grid_nodes_eye(struct u_stereo_rectify_lut *lut, const struct u_stereo_rectify_result *r, uint32_t e, const double *m)
{
	const uint32_t sub = lut->sub;
	const double half = (sub - 1) * 0.5;
	for (uint32_t j = 0; j < lut->gh; j++) {
		for (uint32_t i = 0; i < lut->gw; i++) {
			// Nodes past the last sample extrapolate the same model, so the
			// last span interpolates as smoothly as the others.
			double sx, sy;
			if (!u_stereo_rectify_map_point_motion(r, e, (double)(i * lut->grid) * sub + half,
			                                       (double)(j * lut->grid) * sub + half, m, &sx, &sy)) {
				return false;
			}
			sx = (sx - half) / sub * 65536.0;
			sy = (sy - half) / sub * 65536.0;
			// Keep every product of the interpolation inside 32 bits (positions
			// within +-16384 samples, see grid_row_nodes).
			if (!(fabs(sx) < 1073741824.0 && fabs(sy) < 1073741824.0)) {
				return false;
			}
			int32_t *n = lut->gxy + 2 * (((size_t)e * lut->gh + j) * lut->gw + i);
			n[0] = (int32_t)llrint(sx);
			n[1] = (int32_t)llrint(sy);
		}
	}
	// A cell's vertical difference times (grid - 1) must fit 32 bits.
	for (uint32_t j = 0; j + 1 < lut->gh; j++) {
		const int32_t *n0 = lut->gxy + 2 * (((size_t)e * lut->gh + j) * lut->gw);
		for (uint32_t i = 0; i < 2 * lut->gw; i++) {
			const int64_t d = (int64_t)n0[i + 2 * lut->gw] - n0[i];
			if (d * (int64_t)lut->grid > INT32_MAX || -d * (int64_t)lut->grid > INT32_MAX) {
				return false;
			}
		}
	}
	return true;
}

/*!
 * Row @p y of eye @p e's grid, interpolated in y: @p rn gets gw (x, y) pairs,
 * 16.16. Along span k the position of sample i is then
 *   rn[k] + i * ((rn[k + 1] - rn[k]) >> grid_shift).
 */
static inline void
grid_row_nodes(const struct u_stereo_rectify_lut *lut, uint32_t e, uint32_t y, int32_t *rn)
{
	const uint32_t sh = lut->grid_shift, n = 2 * lut->gw;
	const int32_t ty = (int32_t)(y & (lut->grid - 1));
	const int32_t *n0 = lut->gxy + 2 * (((size_t)e * lut->gh + (y >> sh)) * lut->gw);
	const int32_t *n1 = n0 + n;
	for (uint32_t i = 0; i < n; i++) {
		rn[i] = n0[i] + (((n1[i] - n0[i]) * ty) >> sh);
	}
}

//! Clamp limits of a 16.16 position: the far tap stays inside the eye
//! (column w - 2 with fraction 255, the taps' fold).
static inline int32_t
grid_pos_max(uint32_t w)
{
	return (int32_t)(((w - 1) << 16) - 129);
}

/*!
 * True when samples [xs, xe) of span k (start s0, position (ax, ay), step
 * (sx, sy)) all sample strictly inside the eye, so no clamp applies, and the
 * step fits the NEON kernel's 16-bit lanes. Positions are monotonic along a
 * span, so the two ends decide.
 */
static inline bool
grid_span_interior(
    int32_t ax, int32_t ay, int32_t sx, int32_t sy, uint32_t s0, uint32_t xs, uint32_t xe, int32_t xmax, int32_t ymax)
{
	const int32_t Xs = ax + (int32_t)(xs - s0) * sx, Xe = ax + (int32_t)(xe - 1 - s0) * sx;
	const int32_t Ys = ay + (int32_t)(xs - s0) * sy, Ye = ay + (int32_t)(xe - 1 - s0) * sy;
	const int32_t qsx = sx >> 8, qsy = sy >> 8;
	return Xs >= 0 && Xe >= 0 && Xs <= xmax && Xe <= xmax && Ys >= 0 && Ye >= 0 && Ys <= ymax && Ye <= ymax &&
	       qsx >= -1024 && qsx <= 1024 && qsy >= -1024 && qsy <= 1024;
}

/*!
 * Measure the grid of eye @p e against its exact float map (max over the
 * valid samples, of max(|dx|, |dy|)), and record per row the fast run
 * [k0, k1): the first run of grid spans whose samples are all valid and all
 * sample strictly inside the eye. Other spans take the per-sample path.
 */
static double
grid_finish_eye(struct u_stereo_rectify_lut *lut, uint32_t e, const float *map, int32_t *rn)
{
	const uint32_t ew = lut->width / 2, eh = lut->height, sh = lut->grid_shift;
	const int32_t xmax = grid_pos_max(ew), ymax = grid_pos_max(eh);
	double worst = 0.0;
	for (uint32_t y = 0; y < eh; y++) {
		uint32_t k0 = 0, k1 = 0;
		bool run_open = false, run_done = false;
		grid_row_nodes(lut, e, y, rn);
		for (uint32_t k = 0; (k << sh) < ew; k++) {
			const int32_t ax = rn[2 * k], ay = rn[2 * k + 1];
			const int32_t sx = (rn[2 * k + 2] - ax) >> sh, sy = (rn[2 * k + 3] - ay) >> sh;
			const uint32_t s0 = k << sh;
			const uint32_t xe = ((k + 1) << sh) < ew ? ((k + 1) << sh) : ew;
			bool all_valid = true;
			for (uint32_t x = s0; x < xe; x++) {
				const float *m = map + 2 * ((size_t)y * ew + x);
				if (m[0] < 0.0f) {
					all_valid = false;
					continue;
				}
				const int32_t i = (int32_t)(x - s0);
				const double dx = fabs((ax + i * sx) / 65536.0 - m[0]);
				const double dy = fabs((ay + i * sy) / 65536.0 - m[1]);
				worst = dx > worst ? dx : worst;
				worst = dy > worst ? dy : worst;
			}
			const bool fast = all_valid && grid_span_interior(ax, ay, sx, sy, s0, s0, xe, xmax, ymax);
			if (fast && !run_open && !run_done) {
				k0 = k;
				run_open = true;
			}
			if (run_open && !fast) {
				run_open = false;
				run_done = true;
			}
			if (run_open) {
				k1 = k + 1;
			}
		}
		uint16_t *sp = span_of(lut, y, e);
		sp[0] = (uint16_t)k0;
		sp[1] = (uint16_t)k1;
	}
	return worst;
}

//! Build the grid at step @p grid; false (and nothing kept) if it cannot be.
static bool
grid_build(struct u_stereo_rectify_lut *lut,
           const struct u_stereo_rectify_result *r,
           uint32_t grid,
           const float *map,
           size_t eye_samples,
           double *out_err)
{
	const uint32_t ew = lut->width / 2, eh = lut->height;
	uint32_t shift = 0;
	while ((1u << shift) < grid) {
		shift++;
	}
	lut->grid = grid;
	lut->grid_shift = shift;
	// One node past the last sample in each direction, so every sample
	// (including the last row / column) has a node pair around it.
	lut->gw = ((ew - 1) >> shift) + 2;
	lut->gh = ((eh - 1) >> shift) + 2;
	lut->gxy = malloc(sizeof(int32_t) * 2 * 2 * (size_t)lut->gw * lut->gh);
	int32_t *rn = malloc(sizeof(int32_t) * 2 * (size_t)lut->gw);
	bool ok = lut->gxy != NULL && rn != NULL && lut->gw <= GRID_NODES_MAX;
	double err = 0.0;
	for (uint32_t e = 0; ok && e < 2; e++) {
		ok = grid_nodes_eye(lut, r, e, NULL);
		if (ok) {
			double w = grid_finish_eye(lut, e, map + 2 * e * eye_samples, rn);
			err = w > err ? w : err;
		}
	}
	free(rn);
	if (!ok) {
		free(lut->gxy);
		lut->gxy = NULL;
		lut->grid = lut->grid_shift = lut->gw = lut->gh = 0;
		return false;
	}
	*out_err = err;
	return true;
}

bool
u_stereo_rectify_lut_init_ex(
    struct u_stereo_rectify_lut *lut, const struct u_stereo_rectify_result *r, uint32_t sub, uint32_t grid, bool neon)
{
	memset(lut, 0, sizeof(*lut));
	if (sub == 0) {
		sub = 1;
	}
	const uint32_t ew = r->width / sub, eh = r->height / sub;
	if (ew < 2 || eh < 2 || 2 * ew > 32767 || eh > 32767) {
		return false;
	}
	const size_t eye_samples = (size_t)ew * eh;
	float *map = malloc(sizeof(float) * 2 * 2 * eye_samples);
	if (map == NULL) {
		return false;
	}
	lut->width = 2 * ew;
	lut->height = eh;
	lut->sub = sub;
	for (uint32_t e = 0; e < 2; e++) {
		lut->valid += u_stereo_rectify_build_map(r, e, sub, map + 2 * e * eye_samples);
	}

	// The grid steps to try, coarsest first.
	uint32_t steps[2] = {0, 0};
	bool budget = false;
	if (grid == U_STEREO_RECTIFY_GRID_AUTO) {
		steps[0] = 16;
		steps[1] = 8;
		budget = true;
	} else if (grid == 8 || grid == 16 || grid == 32) {
		steps[0] = grid;
	}
	if (steps[0] != 0) {
		lut->span = malloc(sizeof(uint16_t) * 2 * 2 * (size_t)eh);
		lut->valid_bits = calloc(valid_stride(lut) * eh, 1);
		const bool spans = lut->span != NULL && lut->valid_bits != NULL;
		for (uint32_t e = 0; spans && e < 2; e++) {
			grid_valid_eye(lut, e, map + 2 * e * eye_samples);
		}
		for (uint32_t i = 0; spans && i < 2 && steps[i] != 0; i++) {
			double err = 0.0;
			if (!grid_build(lut, r, steps[i], map, eye_samples, &err)) {
				continue;
			}
			if (!budget || err <= U_STEREO_RECTIFY_GRID_MAX_ERR_PX) {
				lut->grid_max_err = err;
				lut->neon = neon && u_stereo_rectify_have_neon();
				free(map);
				return true;
			}
			free(lut->gxy);
			lut->gxy = NULL;
			lut->grid = lut->grid_shift = lut->gw = lut->gh = 0;
		}
		// Not within budget (or out of memory): the taps.
		free(lut->span);
		free(lut->valid_bits);
		lut->span = NULL;
		lut->valid_bits = NULL;
	}

	lut->taps = malloc(sizeof(*lut->taps) * 2 * eye_samples);
	if (lut->taps == NULL) {
		free(map);
		memset(lut, 0, sizeof(*lut));
		return false;
	}
	for (uint32_t e = 0; e < 2; e++) {
		taps_fill_eye(lut, e, ew, eh, map + 2 * e * eye_samples);
	}
	free(map);
	return true;
}

bool
u_stereo_rectify_lut_init(struct u_stereo_rectify_lut *lut, const struct u_stereo_rectify_result *r, uint32_t sub)
{
	const int64_t g = debug_get_num_option_stereo_rectify_grid();
	uint32_t grid;
	if (g < 0) {
		grid = u_stereo_rectify_have_neon() ? U_STEREO_RECTIFY_GRID_AUTO : 0;
	} else if (g == 0) {
		grid = 0;
	} else {
		grid = (g == 8 || g == 16 || g == 32) ? (uint32_t)g : U_STEREO_RECTIFY_GRID_AUTO;
	}
	return u_stereo_rectify_lut_init_ex(lut, r, sub, grid, debug_get_bool_option_stereo_rectify_neon());
}

bool
u_stereo_rectify_lut_clone(struct u_stereo_rectify_lut *dst, const struct u_stereo_rectify_lut *src)
{
	memset(dst, 0, sizeof(*dst));
	if (src->grid == 0 || src->gxy == NULL || src->span == NULL || src->valid_bits == NULL) {
		return false;
	}
	*dst = *src;
	dst->taps = NULL;
	const size_t nodes = sizeof(int32_t) * 2 * 2 * (size_t)src->gw * src->gh;
	const size_t spans = sizeof(uint16_t) * 2 * 2 * (size_t)src->height;
	const size_t bits = valid_stride(src) * src->height;
	dst->gxy = malloc(nodes);
	dst->span = malloc(spans);
	dst->valid_bits = malloc(bits);
	if (dst->gxy == NULL || dst->span == NULL || dst->valid_bits == NULL) {
		u_stereo_rectify_lut_fini(dst);
		return false;
	}
	memcpy(dst->gxy, src->gxy, nodes);
	memcpy(dst->span, src->span, spans);
	memcpy(dst->valid_bits, src->valid_bits, bits);
	return true;
}

//! Same grid shape (so one eye's nodes, spans and bits can move between them).
static bool
grid_same_shape(const struct u_stereo_rectify_lut *a, const struct u_stereo_rectify_lut *b)
{
	return a->grid != 0 && a->grid == b->grid && a->gw == b->gw && a->gh == b->gh && a->width == b->width &&
	       a->height == b->height && a->sub == b->sub && a->gxy != NULL && b->gxy != NULL && a->span != NULL &&
	       b->span != NULL && a->valid_bits != NULL && b->valid_bits != NULL;
}

bool
u_stereo_rectify_lut_copy_eye(struct u_stereo_rectify_lut *dst, const struct u_stereo_rectify_lut *src, uint32_t eye)
{
	if (eye > 1 || !grid_same_shape(dst, src)) {
		return false;
	}
	const size_t eye_nodes = 2 * (size_t)src->gw * src->gh;
	memcpy(dst->gxy + eye * eye_nodes, src->gxy + eye * eye_nodes, sizeof(int32_t) * eye_nodes);
	const uint32_t ew = src->width / 2;
	for (uint32_t y = 0; y < src->height; y++) {
		memcpy(span_of(dst, y, eye), span_of(src, y, eye), sizeof(uint16_t) * 2);
		const uint8_t *srow = src->valid_bits + (size_t)y * valid_stride(src);
		uint8_t *drow = dst->valid_bits + (size_t)y * valid_stride(dst);
		for (uint32_t x = eye * ew; x < (eye + 1) * ew; x++) {
			const uint8_t bit = (uint8_t)(1u << (x & 7));
			drow[x >> 3] = (uint8_t)((drow[x >> 3] & ~bit) | (srow[x >> 3] & bit));
		}
	}
	return true;
}

bool
u_stereo_rectify_lut_set_eye_motion(struct u_stereo_rectify_lut *lut,
                                    const struct u_stereo_rectify_result *r,
                                    uint32_t eye,
                                    const double early_from_late[9])
{
	if (eye > 1 || !grid_same_shape(lut, lut) || r->width / lut->sub != lut->width / 2 ||
	    r->height / lut->sub != lut->height || lut->gw > GRID_NODES_MAX) {
		return false;
	}
	if (!grid_nodes_eye(lut, r, eye, early_from_late)) {
		return false;
	}
	// Spans + validity from the interpolated positions (positions are linear
	// along a span, so a span whose two ends sample strictly inside is fast).
	// The exact per-sample map is NOT evaluated: a sample counts as valid when
	// its grid position is inside the raw image, which differs from the exact
	// test only within the grid's interpolation error at the image border.
	const uint32_t ew = lut->width / 2, eh = lut->height, sh = lut->grid_shift;
	const int32_t xmax = grid_pos_max(ew), ymax = grid_pos_max(eh);
	const int32_t xin = (int32_t)((ew - 1) << 16), yin = (int32_t)((eh - 1) << 16);
	int32_t rn[2 * GRID_NODES_MAX];
	for (uint32_t y = 0; y < eh; y++) {
		uint32_t k0 = 0, k1 = 0;
		bool run_open = false, run_done = false;
		uint8_t *row = lut->valid_bits + (size_t)y * valid_stride(lut);
		grid_row_nodes(lut, eye, y, rn);
		// The kernels read a validity bit only in border spans (outside the
		// fast run), so the bits are set per sample there and once for the run.
		for (uint32_t k = 0; (k << sh) < ew; k++) {
			const int32_t ax = rn[2 * k], ay = rn[2 * k + 1];
			const int32_t sx = (rn[2 * k + 2] - ax) >> sh, sy = (rn[2 * k + 3] - ay) >> sh;
			const uint32_t s0 = k << sh;
			const uint32_t xe = ((k + 1) << sh) < ew ? ((k + 1) << sh) : ew;
			const bool fast = grid_span_interior(ax, ay, sx, sy, s0, s0, xe, xmax, ymax);
			const bool in_run = fast && !run_done;
			for (uint32_t x = s0; !in_run && x < xe; x++) {
				const int32_t i = (int32_t)(x - s0);
				const int32_t X = ax + i * sx, Y = ay + i * sy;
				const bool v = fast || (X >= 0 && Y >= 0 && X <= xin && Y <= yin);
				const uint32_t b = eye * ew + x;
				const uint8_t bit = (uint8_t)(1u << (b & 7));
				row[b >> 3] = v ? (uint8_t)(row[b >> 3] | bit) : (uint8_t)(row[b >> 3] & ~bit);
			}
			if (fast && !run_open && !run_done) {
				k0 = k;
				run_open = true;
			}
			if (run_open && !fast) {
				run_open = false;
				run_done = true;
			}
			if (run_open) {
				k1 = k + 1;
			}
		}
		// The fast run [k0, k1): every sample valid.
		const uint32_t r0 = eye * ew + (k0 << sh);
		const uint32_t r1 = eye * ew + ((k1 << sh) < ew ? (k1 << sh) : ew);
		for (uint32_t b = r0; k1 > k0 && b < r1;) {
			if ((b & 7) == 0 && b + 8 <= r1) {
				const uint32_t nbytes = (r1 - b) >> 3;
				memset(row + (b >> 3), 0xFF, nbytes);
				b += nbytes << 3;
				continue;
			}
			row[b >> 3] |= (uint8_t)(1u << (b & 7));
			b++;
		}
		uint16_t *sp = span_of(lut, y, eye);
		sp[0] = (uint16_t)k0;
		sp[1] = (uint16_t)k1;
	}
	return true;
}

void
u_stereo_rectify_lut_fini(struct u_stereo_rectify_lut *lut)
{
	free(lut->taps);
	free(lut->gxy);
	free(lut->span);
	free(lut->valid_bits);
	memset(lut, 0, sizeof(*lut));
}

const char *
u_stereo_rectify_lut_path(const struct u_stereo_rectify_lut *lut)
{
	if (lut->grid == 0) {
		return lut->taps != NULL ? "lut/scalar" : "none";
	}
	switch (lut->grid) {
	case 8: return lut->neon ? "grid8/neon" : "grid8/scalar";
	case 16: return lut->neon ? "grid16/neon" : "grid16/scalar";
	case 32: return lut->neon ? "grid32/neon" : "grid32/scalar";
	default: return "grid";
	}
}

bool
u_stereo_rectify_lut_grid_position(
    const struct u_stereo_rectify_lut *lut, uint32_t x, uint32_t y, double *out_x, double *out_y)
{
	if (lut->grid == 0 || x >= lut->width || y >= lut->height) {
		return false;
	}
	const uint32_t ew = lut->width / 2, e = x >= ew ? 1 : 0, xl = x - e * ew, sh = lut->grid_shift;
	const uint32_t k = xl >> sh;
	const int32_t i = (int32_t)(xl - (k << sh));
	const uint32_t ty = y & (lut->grid - 1);
	const int32_t *n0 = lut->gxy + 2 * (((size_t)e * lut->gh + (y >> sh)) * lut->gw + k);
	const int32_t *n1 = n0 + 2 * (size_t)lut->gw;
	int32_t a[2], b[2];
	for (int c = 0; c < 2; c++) {
		a[c] = n0[c] + (((n1[c] - n0[c]) * (int32_t)ty) >> sh);
		b[c] = n0[c + 2] + (((n1[c + 2] - n0[c + 2]) * (int32_t)ty) >> sh);
	}
	*out_x = (a[0] + i * ((b[0] - a[0]) >> sh)) / 65536.0;
	*out_y = (a[1] + i * ((b[1] - a[1]) >> sh)) / 65536.0;
	return true;
}

//! The black value of channel @p ch (neutral chroma for NV12 UV, opaque BGRA).
static inline uint8_t
black_of(uint32_t channels, uint32_t ch)
{
	return channels == 2 ? 128 : (channels == 4 && ch == 3) ? 255 : 0;
}

/*!
 * One output sample from a 16.16 source position. The position is clamped so
 * both bilinear taps stay inside the eye (the taps' fold: at the far edge the
 * tap is (w - 2, fraction 255)), then rounded to an 8-bit fraction exactly as
 * the taps round theirs.
 */
static RECT_FORCE_INLINE void
grid_sample(const uint8_t *src,
            uint32_t src_pitch,
            const uint32_t CH,
            uint32_t eye_x0,
            int32_t X,
            int32_t Y,
            int32_t xmax,
            int32_t ymax,
            uint8_t *o)
{
	X = X < 0 ? 0 : X > xmax ? xmax : X;
	Y = Y < 0 ? 0 : Y > ymax ? ymax : Y;
	const uint32_t qx = (uint32_t)(X + 128) >> 8, qy = (uint32_t)(Y + 128) >> 8;
	const uint32_t wx = qx & 255u, wy = qy & 255u;
	const uint8_t *p = src + (size_t)(qy >> 8) * src_pitch + (size_t)(eye_x0 + (qx >> 8)) * CH;
	const uint8_t *q = p + src_pitch;
	for (uint32_t ch = 0; ch < CH; ch++) {
		uint32_t top = p[ch] * (256 - wx) + p[ch + CH] * wx;
		uint32_t bot = q[ch] * (256 - wx) + q[ch + CH] * wx;
		o[ch] = (uint8_t)((top * (256 - wy) + bot * wy + 32768u) >> 16);
	}
}

/*!
 * @p n samples of an interior span (no clamp), scalar: the first at position
 * (@p Xb, @p Yb) biased by +128 (so >> 8 rounds to the 8-bit fraction), then
 * stepping (@p sx, @p sy). Identical to grid_sample() on those positions.
 */
static RECT_FORCE_INLINE void
grid_span_scalar(const uint8_t *src,
                 uint32_t src_pitch,
                 const uint32_t CH,
                 uint32_t eye_x0,
                 int32_t Xb,
                 int32_t Yb,
                 int32_t sx,
                 int32_t sy,
                 uint32_t n,
                 uint8_t *o)
{
	// Scalar on purpose: auto-vectorising this gather (lane loads) is slower
	// than plain scalar code.
#if defined(__clang__)
#pragma clang loop vectorize(disable)
#endif
	for (uint32_t x = 0; x < n; x++, Xb += sx, Yb += sy, o += CH) {
		const uint32_t wx = ((uint32_t)Xb >> 8) & 255u, wy = ((uint32_t)Yb >> 8) & 255u;
		const uint8_t *p =
		    src + (size_t)((uint32_t)Yb >> 16) * src_pitch + (size_t)(eye_x0 + ((uint32_t)Xb >> 16)) * CH;
		const uint8_t *q = p + src_pitch;
		for (uint32_t ch = 0; ch < CH; ch++) {
			uint32_t top = p[ch] * (256 - wx) + p[ch + CH] * wx;
			uint32_t bot = q[ch] * (256 - wx) + q[ch + CH] * wx;
			o[ch] = (uint8_t)((top * (256 - wy) + bot * wy + 32768u) >> 16);
		}
	}
}

#ifdef U_STEREO_RECTIFY_HAVE_NEON
//! The 4-tap blend of 8 samples: (top * (256 - wy) + bot * wy + 32768) >> 16.
static RECT_FORCE_INLINE uint8x8_t
neon_blend(uint8x8_t tl, uint8x8_t tr, uint8x8_t bl, uint8x8_t br, uint16x8_t wx, uint16x8_t wy)
{
	const uint16x8_t c256 = vdupq_n_u16(256);
	const uint16x8_t iwx = vsubq_u16(c256, wx), iwy = vsubq_u16(c256, wy);
	// <= 255 * 256: fits 16 bits.
	const uint16x8_t top = vmlaq_u16(vmulq_u16(vmovl_u8(tl), iwx), vmovl_u8(tr), wx);
	const uint16x8_t bot = vmlaq_u16(vmulq_u16(vmovl_u8(bl), iwx), vmovl_u8(br), wx);
	const uint32x4_t lo =
	    vmlal_u16(vmull_u16(vget_low_u16(top), vget_low_u16(iwy)), vget_low_u16(bot), vget_low_u16(wy));
	const uint32x4_t hi =
	    vmlal_u16(vmull_u16(vget_high_u16(top), vget_high_u16(iwy)), vget_high_u16(bot), vget_high_u16(wy));
	return vmovn_u16(vcombine_u16(vrshrn_n_u32(lo, 16), vrshrn_n_u32(hi, 16)));
}

//! 32 bytes from @p p as a 2-register lookup table.
static RECT_FORCE_INLINE uint8x16x2_t
neon_row32(const uint8_t *p)
{
	uint8x16x2_t t;
	t.val[0] = vld1q_u8(p);
	t.val[1] = vld1q_u8(p + 16);
	return t;
}

/*!
 * NEON: 8 consecutive samples of an interior span, @p CH = 1 (Y) or 2
 * (interleaved CbCr), the first at biased position (@p Xb, @p Yb), stepping
 * (@p sx, @p sy). Bit-identical to grid_span_scalar().
 *
 * Positions are split into an integer base (scalar) plus a small per-lane
 * offset in 16-bit lanes: with X = 65536 I + 256 f + r and the step
 * 256 Q + R, (X + i step) >> 8 = 256 I + f + i Q + ((r + i R) >> 8). So the 8
 * positions, their integer parts and fractions are a handful of 16-bit ops
 * (|Q| <= 1024 is guaranteed by grid_span_interior()).
 *
 * The gather is the part NEON has no instruction for. In the common case the
 * 8 samples' taps lie in at most two consecutive source rows and a 32-byte
 * window of each: three row loads + table lookups (TBL) that return the left
 * and right taps of all 8 samples at once. Otherwise 8 scalar loads per row.
 */
static RECT_FORCE_INLINE void
grid_neon8(const uint8_t *src,
           uint32_t src_pitch,
           const uint32_t CH,
           uint32_t eye_x0,
           uint32_t plane_w,
           int32_t Xb,
           int32_t Yb,
           int32_t sx,
           int32_t sy,
           uint8_t *o)
{
	const int32_t qsx = sx >> 8, rsx = sx & 255, qsy = sy >> 8, rsy = sy & 255;
	static const int16_t k_iota[8] = {0, 1, 2, 3, 4, 5, 6, 7};
	const int16x8_t iota = vld1q_s16(k_iota);
	const int32_t Ix = Xb >> 16, fx = (Xb >> 8) & 255, rx = Xb & 255;
	const int32_t Iy = Yb >> 16, fy = (Yb >> 8) & 255, ry = Yb & 255;
	// t = f + i Q + ((r + i R) >> 8): the offset from I in the high byte, the
	// 8-bit fraction in the low byte.
	const int16x8_t tx = vaddq_s16(vmlaq_n_s16(vdupq_n_s16((int16_t)fx), iota, (int16_t)qsx),
	                               vshrq_n_s16(vmlaq_n_s16(vdupq_n_s16((int16_t)rx), iota, (int16_t)rsx), 8));
	const int16x8_t ty = vaddq_s16(vmlaq_n_s16(vdupq_n_s16((int16_t)fy), iota, (int16_t)qsy),
	                               vshrq_n_s16(vmlaq_n_s16(vdupq_n_s16((int16_t)ry), iota, (int16_t)rsy), 8));
	const uint16x8_t m255 = vdupq_n_u16(255);
	const uint16x8_t wx = vandq_u16(vreinterpretq_u16_s16(tx), m255);
	const uint16x8_t wy = vandq_u16(vreinterpretq_u16_s16(ty), m255);
	const int16x8_t ox = vshrq_n_s16(tx, 8), oy = vshrq_n_s16(ty, 8);

	// The offsets are monotonic along the 8 lanes and lane 0's is 0, so the
	// extremes are 0 and lane 7's (no horizontal reduction).
	const int32_t ox7 = (fx + 7 * qsx + ((rx + 7 * rsx) >> 8)) >> 8;
	const int32_t oy7 = (fy + 7 * qsy + ((ry + 7 * rsy) >> 8)) >> 8;
	const int32_t ox_lo = ox7 < 0 ? ox7 : 0, ox_span = ox7 < 0 ? -ox7 : ox7;
	const int32_t oy_lo = oy7 < 0 ? oy7 : 0, oy_span = oy7 < 0 ? -oy7 : oy7;
	const uint32_t base = (eye_x0 + (uint32_t)(Ix + ox_lo)) * CH;
	if (oy_span <= 1 && (uint32_t)(CH * (ox_span + 2)) <= 32 && base + 32 <= plane_w * CH) {
		const uint8_t *r0 = src + (size_t)(Iy + oy_lo) * src_pitch + base;
		const uint8x16x2_t t0 = neon_row32(r0), t1 = neon_row32(r0 + src_pitch);
		const uint8x8_t rel = vmovn_u16(vreinterpretq_u16_s16(vsubq_s16(ox, vdupq_n_s16((int16_t)ox_lo))));
		// Lanes whose top row is the next one take rows 1 / 2 instead of 0 / 1.
		// Branch-free: whether a group crosses a source row is data-dependent
		// (it follows the map's tilt), so a branch here mispredicts. Row 2 is
		// only read when it exists (a group that crosses a row ends at most at
		// row h - 1); otherwise row 1 stands in and no lane selects it.
		const uint8x8_t d8 = vmovn_u16(vcgtq_s16(oy, vdupq_n_s16((int16_t)oy_lo)));
		const uint8x16_t down = vcombine_u8(d8, d8);
		const uint8x16x2_t t2 = neon_row32(r0 + (size_t)(1 + (oy_span != 0)) * src_pitch);
		if (CH == 1) {
			// One lookup returns [left tap x8 | right tap x8].
			const uint8x16_t idx = vcombine_u8(rel, vadd_u8(rel, vdup_n_u8(1)));
			const uint8x16_t m0 = vqtbl2q_u8(t0, idx), m1 = vqtbl2q_u8(t1, idx), m2 = vqtbl2q_u8(t2, idx);
			const uint8x16_t top = vbslq_u8(down, m1, m0), bot = vbslq_u8(down, m2, m1);
			vst1_u8(o, neon_blend(vget_low_u8(top), vget_high_u8(top), vget_low_u8(bot), vget_high_u8(bot),
			                      wx, wy));
			return;
		}
		// [Cb x8 | Cr x8] of the left tap, and of the right tap (2 bytes on).
		const uint8x8_t b2 = vshl_n_u8(rel, 1);
		const uint8x16_t il = vcombine_u8(b2, vadd_u8(b2, vdup_n_u8(1))), ir = vaddq_u8(il, vdupq_n_u8(2));
		const uint8x16_t tl = vbslq_u8(down, vqtbl2q_u8(t1, il), vqtbl2q_u8(t0, il));
		const uint8x16_t tr = vbslq_u8(down, vqtbl2q_u8(t1, ir), vqtbl2q_u8(t0, ir));
		const uint8x16_t bl = vbslq_u8(down, vqtbl2q_u8(t2, il), vqtbl2q_u8(t1, il));
		const uint8x16_t br = vbslq_u8(down, vqtbl2q_u8(t2, ir), vqtbl2q_u8(t1, ir));
		uint8x8x2_t res;
		res.val[0] = neon_blend(vget_low_u8(tl), vget_low_u8(tr), vget_low_u8(bl), vget_low_u8(br), wx, wy);
		res.val[1] = neon_blend(vget_high_u8(tl), vget_high_u8(tr), vget_high_u8(bl), vget_high_u8(br), wx, wy);
		vst2_u8(o, res);
		return;
	}

	// General gather: 8 scalar loads per row.
	int16_t oxs[8], oys[8];
	vst1q_s16(oxs, ox);
	vst1q_s16(oys, oy);
	if (CH == 1) {
		uint8_t tl[8], tr[8], bl[8], br[8];
		for (int k = 0; k < 8; k++) {
			const uint8_t *p = src + (size_t)(Iy + oys[k]) * src_pitch + eye_x0 + (uint32_t)(Ix + oxs[k]);
			tl[k] = p[0];
			tr[k] = p[1];
			bl[k] = p[src_pitch];
			br[k] = p[src_pitch + 1];
		}
		vst1_u8(o, neon_blend(vld1_u8(tl), vld1_u8(tr), vld1_u8(bl), vld1_u8(br), wx, wy));
		return;
	}
	uint32_t t[8], b[8];
	for (int k = 0; k < 8; k++) {
		const uint8_t *p =
		    src + (size_t)(Iy + oys[k]) * src_pitch + (size_t)(eye_x0 + (uint32_t)(Ix + oxs[k])) * 2;
		memcpy(&t[k], p, 4);
		memcpy(&b[k], p + src_pitch, 4);
	}
	const uint8x8x4_t vt = vld4_u8((const uint8_t *)t);
	const uint8x8x4_t vb = vld4_u8((const uint8_t *)b);
	uint8x8x2_t res;
	for (int c = 0; c < 2; c++) {
		res.val[c] = neon_blend(vt.val[c], vt.val[c + 2], vb.val[c], vb.val[c + 2], wx, wy);
	}
	vst2_u8(o, res);
}
#endif

//! One output row of the grid path; @p CH is a constant at each call site.
static RECT_FORCE_INLINE void
grid_apply_row(const struct u_stereo_rectify_lut *lut,
               const uint32_t CH,
               const uint8_t *src,
               uint32_t src_pitch,
               uint8_t *d,
               uint32_t y,
               int32_t *rn)
{
	const uint32_t ew = lut->width / 2, eh = lut->height;
	const uint32_t sh = lut->grid_shift;
	const int32_t xmax = grid_pos_max(ew), ymax = grid_pos_max(eh);
#ifdef U_STEREO_RECTIFY_HAVE_NEON
	const bool neon = lut->neon && (CH == 1 || CH == 2);
#endif
	for (uint32_t e = 0; e < 2; e++) {
		const uint16_t *sp = span_of(lut, y, e);
		const uint32_t k0 = sp[0], k1 = sp[1];
		const uint32_t eye_x0 = e * ew;
		uint8_t *de = d + (size_t)e * ew * CH;
		grid_row_nodes(lut, e, y, rn);
		for (uint32_t k = 0; (k << sh) < ew; k++) {
			const int32_t ax = rn[2 * k], ay = rn[2 * k + 1];
			const int32_t sx = (rn[2 * k + 2] - ax) >> sh, sy = (rn[2 * k + 3] - ay) >> sh;
			const uint32_t s0 = k << sh;
			const uint32_t xe = ((k + 1) << sh) < ew ? ((k + 1) << sh) : ew;
			uint8_t *o = de + (size_t)s0 * CH;
			if (k < k0 || k >= k1) {
				// A border span: black where the exact map is outside the raw
				// image, else a clamped sample (what the taps would give).
				for (uint32_t x = s0; x < xe; x++, o += CH) {
					if (!sample_valid(lut, eye_x0 + x, y)) {
						for (uint32_t ch = 0; ch < CH; ch++) {
							o[ch] = black_of(CH, ch);
						}
						continue;
					}
					const int32_t i = (int32_t)(x - s0);
					grid_sample(src, src_pitch, CH, eye_x0, ax + i * sx, ay + i * sy, xmax, ymax,
					            o);
				}
				continue;
			}
			int32_t Xb = ax + 128, Yb = ay + 128;
			uint32_t n = xe - s0;
#ifdef U_STEREO_RECTIFY_HAVE_NEON
			if (neon) {
				for (; n >= 8; n -= 8, Xb += 8 * sx, Yb += 8 * sy, o += 8 * CH) {
					grid_neon8(src, src_pitch, CH, eye_x0, lut->width, Xb, Yb, sx, sy, o);
				}
			}
#endif
			grid_span_scalar(src, src_pitch, CH, eye_x0, Xb, Yb, sx, sy, n, o);
		}
	}
}

static void
grid_apply_rows(const struct u_stereo_rectify_lut *lut,
                uint32_t channels,
                const uint8_t *src,
                uint32_t src_pitch,
                uint8_t *dst,
                uint32_t dst_pitch,
                uint32_t y0,
                uint32_t y1)
{
	int32_t rn[2 * GRID_NODES_MAX]; // one row of the grid, interpolated in y
	// One specialised copy per channel count (the hot cases are 1 and 2).
	for (uint32_t y = y0; y < y1; y++) {
		uint8_t *d = dst + (size_t)y * dst_pitch;
		switch (channels) {
		case 1: grid_apply_row(lut, 1, src, src_pitch, d, y, rn); break;
		case 2: grid_apply_row(lut, 2, src, src_pitch, d, y, rn); break;
		case 4: grid_apply_row(lut, 4, src, src_pitch, d, y, rn); break;
		default: grid_apply_row(lut, channels, src, src_pitch, d, y, rn); break;
		}
	}
}

void
u_stereo_rectify_lut_apply_rows(const struct u_stereo_rectify_lut *lut,
                                uint32_t channels,
                                const uint8_t *src,
                                uint32_t src_pitch,
                                uint8_t *dst,
                                uint32_t dst_pitch,
                                uint32_t y0,
                                uint32_t y1)
{
	if (y1 > lut->height) {
		y1 = lut->height;
	}
	if (lut->grid != 0) {
		grid_apply_rows(lut, channels, src, src_pitch, dst, dst_pitch, y0, y1);
		return;
	}
	if (lut->taps == NULL) {
		return;
	}
	const uint32_t W = lut->width;
	for (uint32_t y = y0; y < y1; y++) {
		const struct u_stereo_rectify_tap *t = lut->taps + (size_t)y * W;
		uint8_t *d = dst + (size_t)y * dst_pitch;
		if (channels == 1) {
			for (uint32_t x = 0; x < W; x++, t++) {
				if (t->sx < 0) {
					d[x] = 0;
					continue;
				}
				const uint8_t *p = src + (size_t)t->sy * src_pitch + t->sx;
				uint32_t wx = t->wx, wy = t->wy;
				uint32_t top = p[0] * (256 - wx) + p[1] * wx;
				uint32_t bot = p[src_pitch] * (256 - wx) + p[src_pitch + 1] * wx;
				d[x] = (uint8_t)((top * (256 - wy) + bot * wy + 32768u) >> 16);
			}
			continue;
		}
		for (uint32_t x = 0; x < W; x++, t++) {
			uint8_t *o = d + (size_t)x * channels;
			if (t->sx < 0) {
				for (uint32_t ch = 0; ch < channels; ch++) {
					// black: neutral chroma for NV12 UV, opaque for BGRA
					o[ch] = black_of(channels, ch);
				}
				continue;
			}
			const uint8_t *p = src + (size_t)t->sy * src_pitch + (size_t)t->sx * channels;
			const uint8_t *q = p + src_pitch;
			uint32_t wx = t->wx, wy = t->wy;
			for (uint32_t ch = 0; ch < channels; ch++) {
				uint32_t top = p[ch] * (256 - wx) + p[ch + channels] * wx;
				uint32_t bot = q[ch] * (256 - wx) + q[ch + channels] * wx;
				o[ch] = (uint8_t)((top * (256 - wy) + bot * wy + 32768u) >> 16);
			}
		}
	}
}

void
u_stereo_rectify_lut_apply(const struct u_stereo_rectify_lut *lut,
                           uint32_t channels,
                           const uint8_t *src,
                           uint32_t src_pitch,
                           uint8_t *dst,
                           uint32_t dst_pitch)
{
	u_stereo_rectify_lut_apply_rows(lut, channels, src, src_pitch, dst, dst_pitch, 0, lut->height);
}
