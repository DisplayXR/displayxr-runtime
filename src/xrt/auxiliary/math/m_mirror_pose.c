// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Mirror pattern camera calibration solver (see m_mirror_pose.h).
 * @ingroup aux_math
 */

#include "m_mirror_pose.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846
#define DEG (PI / 180.0)

#define MAX_VIEWS M_MIRROR_POSE_MAX_VIEWS
#define MAX_PTS (M_MIRROR_POSE_MAX_MARKERS * 4)

// Shared parameters, in this order: rotation (3, a local rotation vector in
// the camera frame), T (3), f, cx, cy, k1, k2. Then 3 per view: the foot of
// the perpendicular from the camera onto the mirror, m = d * n.
enum
{
	PAR_ROT = 0,
	PAR_T = 3,
	PAR_F = 6,
	PAR_CX = 7,
	PAR_CY = 8,
	PAR_K1 = 9,
	PAR_K2 = 10,
	PAR_FAR = 11, //!< relative focal length of the far views against the near ones (the refocus check only)
	PAR_SHARED = 12,
};
#define MAX_PARAMS (PAR_SHARED + 3 * MAX_VIEWS)
#define MAX_LOCAL (PAR_SHARED + 3)

//! Views a leave-one-out or a subset solve needs to stay well posed.
#define MIN_SUBSET_VIEWS 3

struct cam
{
	double r[9]; //!< camera -> display, row-major
	double t[3];
	double f, cx, cy, k1, k2;
	double far_scale; //!< views marked far are projected with f * (1 + far_scale); 0 outside the refocus check
};

struct state
{
	struct cam c;
	double m[MAX_VIEWS][3]; //!< per input view
};

struct view_pts
{
	int n;
	double X[MAX_PTS][2];  //!< display metres
	double uv[MAX_PTS][2]; //!< pixels
};

struct problem
{
	int nact;
	int act[MAX_VIEWS];
	bool free_shared[PAR_SHARED];
	bool free_planes;
};

struct fit_stats
{
	double cost;
	double sse; //!< plain sum of squared corner distances
	int npts;
	int iterations;
};

struct work
{
	const struct m_mirror_pose_options *opt;
	struct view_pts *vp; //!< [MAX_VIEWS]
	bool far[MAX_VIEWS]; //!< set by the refocus check only
	double huber;
	int max_iter;
	// Normal equations.
	double *A, *M, *g, *delta;
	// Per-view Jacobian scratch.
	double *jloc; //!< [MAX_LOCAL][2 * MAX_PTS]
	double *res;  //!< [2 * MAX_PTS]
	double *pp, *pm;
	double *wgt; //!< [MAX_PTS]
};


/*
 *
 * Small linear algebra.
 *
 */

static double
dot3(const double a[3], const double b[3])
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void
cross3(const double a[3], const double b[3], double o[3])
{
	o[0] = a[1] * b[2] - a[2] * b[1];
	o[1] = a[2] * b[0] - a[0] * b[2];
	o[2] = a[0] * b[1] - a[1] * b[0];
}

static bool
normalize3(double v[3])
{
	const double n = sqrt(dot3(v, v));
	if (!(n > 1e-12) || !isfinite(n)) {
		return false;
	}
	v[0] /= n;
	v[1] /= n;
	v[2] /= n;
	return true;
}

static void
mul3(const double a[9], const double b[9], double o[9])
{
	double t[9];
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			t[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
		}
	}
	memcpy(o, t, sizeof(t));
}

static void
transpose3(const double a[9], double o[9])
{
	double t[9];
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			t[i * 3 + j] = a[j * 3 + i];
		}
	}
	memcpy(o, t, sizeof(t));
}

static double
det3(const double m[9])
{
	return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
	       m[2] * (m[3] * m[7] - m[4] * m[6]);
}

//! Rotation matrix (row-major) of rotation vector @p w (Rodrigues).
static void
rotvec_to_mat(const double w[3], double r[9])
{
	const double th = sqrt(dot3(w, w));
	double a, b;
	if (th < 1e-9) {
		a = 1.0 - th * th / 6.0;
		b = 0.5 - th * th / 24.0;
	} else {
		a = sin(th) / th;
		b = (1.0 - cos(th)) / (th * th);
	}
	const double x = w[0], y = w[1], z = w[2];
	r[0] = 1.0 - b * (y * y + z * z);
	r[1] = -a * z + b * x * y;
	r[2] = a * y + b * x * z;
	r[3] = a * z + b * x * y;
	r[4] = 1.0 - b * (x * x + z * z);
	r[5] = -a * x + b * y * z;
	r[6] = -a * y + b * x * z;
	r[7] = a * x + b * y * z;
	r[8] = 1.0 - b * (x * x + y * y);
}

/*!
 * Eigen-decomposition of a symmetric n x n matrix (cyclic Jacobi), n <= 9.
 * @p a is destroyed; @p v gets the eigenvectors as columns; @p w the
 * eigenvalues, ascending.
 */
static void
jacobi_eig(int n, double *a, double *v, double *w)
{
	for (int i = 0; i < n; i++) {
		for (int j = 0; j < n; j++) {
			v[i * n + j] = i == j ? 1.0 : 0.0;
		}
	}
	for (int sweep = 0; sweep < 100; sweep++) {
		double off = 0.0, diag = 0.0;
		for (int i = 0; i < n; i++) {
			diag += a[i * n + i] * a[i * n + i];
			for (int j = i + 1; j < n; j++) {
				off += a[i * n + j] * a[i * n + j];
			}
		}
		if (off <= 1e-30 * (diag + off) || off == 0.0) {
			break;
		}
		for (int p = 0; p < n; p++) {
			for (int q = p + 1; q < n; q++) {
				const double apq = a[p * n + q];
				if (apq == 0.0) {
					continue;
				}
				const double theta = (a[q * n + q] - a[p * n + p]) / (2.0 * apq);
				const double t = (theta >= 0 ? 1.0 : -1.0) / (fabs(theta) + sqrt(theta * theta + 1.0));
				const double c = 1.0 / sqrt(t * t + 1.0), s = t * c;
				for (int k = 0; k < n; k++) {
					const double akp = a[k * n + p], akq = a[k * n + q];
					a[k * n + p] = c * akp - s * akq;
					a[k * n + q] = s * akp + c * akq;
				}
				for (int k = 0; k < n; k++) {
					const double apk = a[p * n + k], aqk = a[q * n + k];
					a[p * n + k] = c * apk - s * aqk;
					a[q * n + k] = s * apk + c * aqk;
				}
				for (int k = 0; k < n; k++) {
					const double vkp = v[k * n + p], vkq = v[k * n + q];
					v[k * n + p] = c * vkp - s * vkq;
					v[k * n + q] = s * vkp + c * vkq;
				}
			}
		}
	}
	for (int i = 0; i < n; i++) {
		w[i] = a[i * n + i];
	}
	// Sort ascending (selection sort, columns follow).
	for (int i = 0; i < n - 1; i++) {
		int best = i;
		for (int j = i + 1; j < n; j++) {
			if (w[j] < w[best]) {
				best = j;
			}
		}
		if (best != i) {
			const double tw = w[i];
			w[i] = w[best];
			w[best] = tw;
			for (int k = 0; k < n; k++) {
				const double tv = v[k * n + i];
				v[k * n + i] = v[k * n + best];
				v[k * n + best] = tv;
			}
		}
	}
}

/*!
 * The rotation nearest to @p m (polar factor). False when @p m has no
 * well-defined one (rank below 2).
 */
static bool
nearest_rotation(const double m[9], double r[9])
{
	double mt[9], b[9], v[9], w[3];
	transpose3(m, mt);
	mul3(mt, m, b);
	jacobi_eig(3, b, v, w); // ascending: w[0] the smallest
	if (!(w[1] > 1e-12 * w[2]) || !(w[2] > 0.0)) {
		return false;
	}
	// U = M V S^-1; with a tiny or negative-determinant third direction, rebuild it.
	double u[9];
	for (int k = 1; k < 3; k++) {
		const double s = 1.0 / sqrt(w[k]);
		for (int i = 0; i < 3; i++) {
			u[i * 3 + k] = (m[i * 3] * v[k] + m[i * 3 + 1] * v[3 + k] + m[i * 3 + 2] * v[6 + k]) * s;
		}
	}
	// Columns of V as a right-handed set? Make u0 = +-(u1 x u2) so that det(U V^T) = +1.
	const double u1[3] = {u[1], u[4], u[7]}, u2[3] = {u[2], u[5], u[8]};
	double u0[3];
	cross3(u1, u2, u0);
	const double vdet = det3(v);
	for (int i = 0; i < 3; i++) {
		u[i * 3] = u0[i] * (vdet >= 0 ? 1.0 : -1.0);
	}
	double vt[9];
	transpose3(v, vt);
	mul3(u, vt, r);
	return fabs(det3(r) - 1.0) < 1e-6;
}

/*!
 * Cholesky factor of the symmetric positive definite n x n matrix @p a, in
 * place (lower triangle). False when it is not positive definite.
 */
static bool
chol_factor(int n, double *a)
{
	for (int j = 0; j < n; j++) {
		double d = a[j * n + j];
		for (int k = 0; k < j; k++) {
			d -= a[j * n + k] * a[j * n + k];
		}
		if (!(d > 0.0) || !isfinite(d)) {
			return false;
		}
		d = sqrt(d);
		a[j * n + j] = d;
		for (int i = j + 1; i < n; i++) {
			double s = a[i * n + j];
			for (int k = 0; k < j; k++) {
				s -= a[i * n + k] * a[j * n + k];
			}
			a[i * n + j] = s / d;
		}
	}
	return true;
}

static void
chol_solve(int n, const double *l, double *b)
{
	for (int i = 0; i < n; i++) {
		double s = b[i];
		for (int k = 0; k < i; k++) {
			s -= l[i * n + k] * b[k];
		}
		b[i] = s / l[i * n + i];
	}
	for (int i = n - 1; i >= 0; i--) {
		double s = b[i];
		for (int k = i + 1; k < n; k++) {
			s -= l[k * n + i] * b[k];
		}
		b[i] = s / l[i * n + i];
	}
}


/*
 *
 * The observation model.
 *
 */

void
m_mirror_pose_reflect(
    const double r[9], const double t_m[3], const double n[3], double d, double x_m, double y_m, double out_cam[3])
{
	const double dx = x_m - t_m[0], dy = y_m - t_m[1], dz = -t_m[2];
	// p = R^T (X - T): row i of R^T is column i of R.
	double p[3];
	for (int i = 0; i < 3; i++) {
		p[i] = r[i] * dx + r[3 + i] * dy + r[6 + i] * dz;
	}
	const double k = dot3(n, p) - d;
	for (int i = 0; i < 3; i++) {
		out_cam[i] = p[i] - 2.0 * k * n[i];
	}
}

static bool
project_cam(const struct cam *c, const double m[3], const double X[2], double uv[2])
{
	const double d = sqrt(dot3(m, m));
	if (!(d > 1e-6)) {
		return false;
	}
	const double n[3] = {m[0] / d, m[1] / d, m[2] / d};
	double p[3];
	m_mirror_pose_reflect(c->r, c->t, n, d, X[0], X[1], p);
	if (!(p[2] > 1e-6)) {
		return false;
	}
	const double x = -p[0] / p[2], y = -p[1] / p[2];
	const double r2 = x * x + y * y;
	const double s = 1.0 + c->k1 * r2 + c->k2 * r2 * r2;
	uv[0] = c->cx + c->f * x * s;
	uv[1] = c->cy + c->f * y * s;
	return isfinite(uv[0]) && isfinite(uv[1]);
}

bool
m_mirror_pose_project(const double r[9],
                      const double t_m[3],
                      double f,
                      double cx,
                      double cy,
                      double k1,
                      double k2,
                      const double n[3],
                      double d,
                      double x_m,
                      double y_m,
                      double uv[2])
{
	struct cam c;
	memset(&c, 0, sizeof(c));
	memcpy(c.r, r, sizeof(c.r));
	memcpy(c.t, t_m, sizeof(c.t));
	c.f = f;
	c.cx = cx;
	c.cy = cy;
	c.k1 = k1;
	c.k2 = k2;
	double nn[3] = {n[0], n[1], n[2]};
	if (!normalize3(nn) || !(d > 0.0)) {
		return false;
	}
	const double m[3] = {nn[0] * d, nn[1] * d, nn[2] * d};
	const double X[2] = {x_m, y_m};
	return project_cam(&c, m, X, uv);
}

void
m_mirror_pose_pixel_to_direction(double f, double cx, double cy, double u, double v, double out_dir[3])
{
	out_dir[0] = -(u - cx) / f;
	out_dir[1] = -(v - cy) / f;
	out_dir[2] = 1.0;
	(void)normalize3(out_dir);
}

double
m_mirror_pose_signed_area(const double c[4][2])
{
	double a = 0.0;
	for (int i = 0; i < 4; i++) {
		const int j = (i + 1) & 3;
		a += c[i][0] * c[j][1] - c[j][0] * c[i][1];
	}
	return 0.5 * a;
}


/*
 *
 * Levenberg-Marquardt over a chosen set of views and parameters.
 *
 */

static int
problem_cols(const struct problem *pb, int col_shared[PAR_SHARED])
{
	int n = 0;
	for (int k = 0; k < PAR_SHARED; k++) {
		col_shared[k] = pb->free_shared[k] ? n++ : -1;
	}
	return n;
}

static int
problem_size(const struct problem *pb)
{
	int cs[PAR_SHARED];
	return problem_cols(pb, cs) + (pb->free_planes ? 3 * pb->nact : 0);
}

static void
cam_perturb(const struct cam *c, int par, double h, struct cam *out)
{
	*out = *c;
	if (par < PAR_T) {
		double w[3] = {0, 0, 0}, e[9];
		w[par] = h;
		rotvec_to_mat(w, e);
		mul3(c->r, e, out->r);
	} else if (par < PAR_F) {
		out->t[par - PAR_T] += h;
	} else if (par == PAR_F) {
		out->f += h;
	} else if (par == PAR_CX) {
		out->cx += h;
	} else if (par == PAR_CY) {
		out->cy += h;
	} else if (par == PAR_K1) {
		out->k1 += h;
	} else if (par == PAR_K2) {
		out->k2 += h;
	} else {
		out->far_scale += h;
	}
}

//! The camera as view @p j sees it: the far views carry their own focal length in the refocus check.
static struct cam
view_cam(const struct work *w, const struct cam *c, int j)
{
	struct cam o = *c;
	if (w->far[j]) {
		o.f *= 1.0 + c->far_scale;
	}
	return o;
}

static void
apply_delta(const struct state *s, const struct problem *pb, const double *delta, struct state *out)
{
	int cs[PAR_SHARED];
	const int ns = problem_cols(pb, cs);
	*out = *s;
	double w[3] = {0, 0, 0};
	bool rot = false;
	for (int k = 0; k < 3; k++) {
		if (cs[k] >= 0) {
			w[k] = delta[cs[k]];
			rot = true;
		}
	}
	if (rot) {
		double e[9];
		rotvec_to_mat(w, e);
		mul3(s->c.r, e, out->c.r);
	}
	for (int k = 0; k < 3; k++) {
		if (cs[PAR_T + k] >= 0) {
			out->c.t[k] += delta[cs[PAR_T + k]];
		}
	}
	if (cs[PAR_F] >= 0) {
		out->c.f += delta[cs[PAR_F]];
	}
	if (cs[PAR_CX] >= 0) {
		out->c.cx += delta[cs[PAR_CX]];
	}
	if (cs[PAR_CY] >= 0) {
		out->c.cy += delta[cs[PAR_CY]];
	}
	if (cs[PAR_K1] >= 0) {
		out->c.k1 += delta[cs[PAR_K1]];
	}
	if (cs[PAR_K2] >= 0) {
		out->c.k2 += delta[cs[PAR_K2]];
	}
	if (cs[PAR_FAR] >= 0) {
		out->c.far_scale += delta[cs[PAR_FAR]];
	}
	if (pb->free_planes) {
		for (int i = 0; i < pb->nact; i++) {
			for (int k = 0; k < 3; k++) {
				out->m[pb->act[i]][k] += delta[ns + 3 * i + k];
			}
		}
	}
}

//! Predicted pixels of one view (2n values). False when a point cannot be projected.
static bool
view_predict(const struct cam *c, const double m[3], const struct view_pts *v, double *pred)
{
	for (int i = 0; i < v->n; i++) {
		if (!project_cam(c, m, v->X[i], &pred[2 * i])) {
			return false;
		}
	}
	return true;
}

//! Huber cost of a view, plus its plain squared error and largest corner error.
static bool
view_cost(const struct work *w,
          const struct cam *c,
          const double m[3],
          const struct view_pts *v,
          double *cost,
          double *sse,
          double *max_e)
{
	double co = 0.0, ss = 0.0, mx = 0.0;
	for (int i = 0; i < v->n; i++) {
		double uv[2];
		if (!project_cam(c, m, v->X[i], uv)) {
			return false;
		}
		const double du = v->uv[i][0] - uv[0], dv = v->uv[i][1] - uv[1];
		const double e2 = du * du + dv * dv;
		const double e = sqrt(e2);
		co += e <= w->huber ? e2 : 2.0 * w->huber * e - w->huber * w->huber;
		ss += e2;
		if (e > mx) {
			mx = e;
		}
	}
	*cost = co;
	if (sse != NULL) {
		*sse = ss;
	}
	if (max_e != NULL) {
		*max_e = mx;
	}
	return true;
}

static double
problem_cost(const struct work *w, const struct problem *pb, const struct state *s, double *sse, int *npts)
{
	double cost = 0.0, ss = 0.0;
	int n = 0;
	for (int i = 0; i < pb->nact; i++) {
		const int j = pb->act[i];
		double c, e;
		const struct cam vc = view_cam(w, &s->c, j);
		if (!view_cost(w, &vc, s->m[j], &w->vp[j], &c, &e, NULL)) {
			return INFINITY;
		}
		cost += c;
		ss += e;
		n += w->vp[j].n;
	}
	if (sse != NULL) {
		*sse = ss;
	}
	if (npts != NULL) {
		*npts = n;
	}
	return cost;
}

static const double k_step[PAR_SHARED] = {1e-6, 1e-6, 1e-6, 1e-6, 1e-6, 1e-6, 1e-3, 1e-3, 1e-3, 1e-5, 1e-5, 1e-6};
#define STEP_PLANE 1e-6

/*!
 * J^T W J and J^T W r at @p s (numeric central differences, one view at a
 * time: a residual depends on the shared parameters and its own plane only).
 * Also the weighted squared error. False when a point cannot be projected.
 */
static bool
build_normal(struct work *w, const struct problem *pb, const struct state *s, double *A, double *g, double *wsse)
{
	int cs[PAR_SHARED];
	const int ns = problem_cols(pb, cs);
	const int P = ns + (pb->free_planes ? 3 * pb->nact : 0);
	memset(A, 0, sizeof(double) * (size_t)P * (size_t)P);
	memset(g, 0, sizeof(double) * (size_t)P);
	double ws = 0.0;

	for (int ai = 0; ai < pb->nact; ai++) {
		const int j = pb->act[ai];
		const struct view_pts *v = &w->vp[j];
		const int nr = 2 * v->n;
		const struct cam vc = view_cam(w, &s->c, j);
		if (!view_predict(&vc, s->m[j], v, w->res)) {
			return false;
		}
		for (int i = 0; i < v->n; i++) {
			const double du = v->uv[i][0] - w->res[2 * i], dv = v->uv[i][1] - w->res[2 * i + 1];
			w->res[2 * i] = du;
			w->res[2 * i + 1] = dv;
			const double e = sqrt(du * du + dv * dv);
			w->wgt[i] = e <= w->huber ? 1.0 : w->huber / e;
			ws += w->wgt[i] * (du * du + dv * dv);
		}

		int cols[MAX_LOCAL];
		int nl = 0;
		for (int k = 0; k < PAR_SHARED; k++) {
			if (cs[k] < 0) {
				continue;
			}
			struct cam cp, cm;
			cam_perturb(&s->c, k, k_step[k], &cp);
			cam_perturb(&s->c, k, -k_step[k], &cm);
			cp = view_cam(w, &cp, j);
			cm = view_cam(w, &cm, j);
			if (!view_predict(&cp, s->m[j], v, w->pp) || !view_predict(&cm, s->m[j], v, w->pm)) {
				return false;
			}
			double *jc = &w->jloc[(size_t)nl * 2 * MAX_PTS];
			for (int i = 0; i < nr; i++) {
				jc[i] = (w->pp[i] - w->pm[i]) / (2.0 * k_step[k]);
			}
			cols[nl++] = cs[k];
		}
		if (pb->free_planes) {
			for (int k = 0; k < 3; k++) {
				double mp[3] = {s->m[j][0], s->m[j][1], s->m[j][2]};
				double mm[3] = {s->m[j][0], s->m[j][1], s->m[j][2]};
				mp[k] += STEP_PLANE;
				mm[k] -= STEP_PLANE;
				if (!view_predict(&vc, mp, v, w->pp) || !view_predict(&vc, mm, v, w->pm)) {
					return false;
				}
				double *jc = &w->jloc[(size_t)nl * 2 * MAX_PTS];
				for (int i = 0; i < nr; i++) {
					jc[i] = (w->pp[i] - w->pm[i]) / (2.0 * STEP_PLANE);
				}
				cols[nl++] = ns + 3 * ai + k;
			}
		}
		for (int a = 0; a < nl; a++) {
			const double *ja = &w->jloc[(size_t)a * 2 * MAX_PTS];
			double ga = 0.0;
			for (int i = 0; i < nr; i++) {
				ga += w->wgt[i / 2] * ja[i] * w->res[i];
			}
			g[cols[a]] += ga;
			for (int b = a; b < nl; b++) {
				const double *jb = &w->jloc[(size_t)b * 2 * MAX_PTS];
				double sum = 0.0;
				for (int i = 0; i < nr; i++) {
					sum += w->wgt[i / 2] * ja[i] * jb[i];
				}
				A[cols[a] * P + cols[b]] += sum;
				if (a != b) {
					A[cols[b] * P + cols[a]] += sum;
				}
			}
		}
	}
	if (wsse != NULL) {
		*wsse = ws;
	}
	return true;
}

//! LM from @p s. False when no finite solution was reached.
static bool
fit(struct work *w, const struct problem *pb, struct state *s, int max_iter, struct fit_stats *fs)
{
	const int P = problem_size(pb);
	double cost = problem_cost(w, pb, s, NULL, NULL);
	int it = 0;
	if (!isfinite(cost) || P <= 0) {
		return false;
	}
	double lambda = 1e-3;
	for (it = 0; it < max_iter; it++) {
		if (!build_normal(w, pb, s, w->A, w->g, NULL)) {
			return false;
		}
		double trace = 0.0;
		for (int i = 0; i < P; i++) {
			trace += w->A[i * P + i];
		}
		bool accepted = false;
		const double prev = cost;
		struct state trial;
		for (int tries = 0; tries < 14; tries++) {
			memcpy(w->M, w->A, sizeof(double) * (size_t)P * (size_t)P);
			for (int i = 0; i < P; i++) {
				w->M[i * P + i] += lambda * w->A[i * P + i] + 1e-12 * lambda * trace / P;
			}
			memcpy(w->delta, w->g, sizeof(double) * (size_t)P);
			if (!chol_factor(P, w->M)) {
				lambda *= 10.0;
				continue;
			}
			chol_solve(P, w->M, w->delta);
			apply_delta(s, pb, w->delta, &trial);
			const double c2 = problem_cost(w, pb, &trial, NULL, NULL);
			if (isfinite(c2) && c2 < cost) {
				*s = trial;
				cost = c2;
				accepted = true;
				lambda = lambda * 0.1 > 1e-12 ? lambda * 0.1 : 1e-12;
				break;
			}
			lambda *= 10.0;
		}
		if (!accepted) {
			break;
		}
		if (prev - cost <= 1e-10 * prev + 1e-22) {
			it++;
			break;
		}
	}
	if (fs != NULL) {
		fs->cost = problem_cost(w, pb, s, &fs->sse, &fs->npts);
		fs->iterations = it;
	}
	return isfinite(cost);
}


/*
 *
 * Start values: homographies, planar focal length, virtual poses, the mirror constraint.
 *
 */

//! Homography (row-major 3x3) taking (a, b) to (u, v), normalised DLT. n >= 4.
static bool
homography(int n, const double (*ab)[2], const double (*uv)[2], double h[9])
{
	double ca[2] = {0, 0}, cu[2] = {0, 0};
	for (int i = 0; i < n; i++) {
		ca[0] += ab[i][0];
		ca[1] += ab[i][1];
		cu[0] += uv[i][0];
		cu[1] += uv[i][1];
	}
	ca[0] /= n;
	ca[1] /= n;
	cu[0] /= n;
	cu[1] /= n;
	double sa = 0.0, su = 0.0;
	for (int i = 0; i < n; i++) {
		sa += hypot(ab[i][0] - ca[0], ab[i][1] - ca[1]);
		su += hypot(uv[i][0] - cu[0], uv[i][1] - cu[1]);
	}
	if (!(sa > 0.0) || !(su > 0.0)) {
		return false;
	}
	sa = sqrt(2.0) * n / sa;
	su = sqrt(2.0) * n / su;

	double ata[81] = {0};
	for (int i = 0; i < n; i++) {
		const double a = (ab[i][0] - ca[0]) * sa, b = (ab[i][1] - ca[1]) * sa;
		const double u = (uv[i][0] - cu[0]) * su, v = (uv[i][1] - cu[1]) * su;
		const double r1[9] = {-a, -b, -1, 0, 0, 0, u * a, u * b, u};
		const double r2[9] = {0, 0, 0, -a, -b, -1, v * a, v * b, v};
		for (int p = 0; p < 9; p++) {
			for (int q = 0; q < 9; q++) {
				ata[p * 9 + q] += r1[p] * r1[q] + r2[p] * r2[q];
			}
		}
	}
	double vec[81], val[9];
	jacobi_eig(9, ata, vec, val);
	if (!(val[1] > 1e-12 * val[8])) {
		return false; // points on a line
	}
	double hn[9];
	for (int i = 0; i < 9; i++) {
		hn[i] = vec[i * 9];
	}
	// H = Tu^-1 Hn Ta.
	const double ta[9] = {sa, 0, -sa * ca[0], 0, sa, -sa * ca[1], 0, 0, 1};
	const double tui[9] = {1.0 / su, 0, cu[0], 0, 1.0 / su, cu[1], 0, 0, 1};
	double tmp[9];
	mul3(hn, ta, tmp);
	mul3(tui, tmp, h);
	return true;
}

/*!
 * Focal length from the planar constraints (the image of the absolute conic)
 * of all homographies, with the principal point at (cx, cy) and no
 * distortion. False when the views do not constrain it.
 */
static bool
planar_focal(int n, const double (*h)[9], double cx, double cy, double width, double *f)
{
	double saa = 0.0, sab = 0.0;
	for (int i = 0; i < n; i++) {
		double c[9];
		memcpy(c, h[i], sizeof(c));
		for (int k = 0; k < 3; k++) {
			c[k] -= cx * c[6 + k];
			c[3 + k] -= cy * c[6 + k];
		}
		const double s = sqrt(c[0] * c[0] + c[1] * c[1] + c[3] * c[3] + c[4] * c[4]);
		if (!(s > 0.0)) {
			continue;
		}
		// Work with the third row scaled to pixel-like units so both terms are O(1).
		const double h1[3] = {c[0] / s, c[3] / s, c[6] * width / s};
		const double h2[3] = {c[1] / s, c[4] / s, c[7] * width / s};
		const double a1 = h1[0] * h2[0] + h1[1] * h2[1], b1 = h1[2] * h2[2];
		const double a2 = h1[0] * h1[0] + h1[1] * h1[1] - h2[0] * h2[0] - h2[1] * h2[1];
		const double b2 = h1[2] * h1[2] - h2[2] * h2[2];
		saa += a1 * a1 + a2 * a2;
		sab += a1 * b1 + a2 * b2;
	}
	// a * (width / f)^2 + b = 0, least squares.
	if (!(saa > 1e-9)) {
		return false;
	}
	const double q = -sab / saa;
	if (!(q > 0.0) || !isfinite(q)) {
		return false;
	}
	const double ff = width / sqrt(q);
	// Between about 11 and 136 degrees of horizontal field.
	if (!(ff > 0.2 * width) || !(ff < 5.0 * width)) {
		return false;
	}
	*f = ff;
	return true;
}

/*!
 * The closed form of the mirror constraint. From each view's homography and
 * the start intrinsics: Q_j = A_j R^T (an improper rotation) and
 * tau_j = A_j t + 2 d_j n_j, with A_j = I - 2 n_j n_j^T and t = -R^T T.
 * Then the normals from the pairwise rotation axes, R, and (t, d_j) linearly.
 */
static bool
closed_form(const struct work *w, int nact, const int *act, struct state *s, bool *planar, char *why, size_t why_size)
{
	double(*h)[9] = calloc((size_t)nact, sizeof(*h));
	double(*q)[9] = calloc((size_t)nact, sizeof(*q));
	double(*tau)[3] = calloc((size_t)nact, sizeof(*tau));
	double(*nrm)[3] = calloc((size_t)nact, sizeof(*nrm));
	double(*ab)[2] = calloc(MAX_PTS, sizeof(*ab));
	const int nu = 3 + nact;
	double *L = calloc((size_t)nu * (size_t)nu, sizeof(double));
	double *rhs = calloc((size_t)nu, sizeof(double));
	bool ok = false;
	if (h == NULL || q == NULL || tau == NULL || nrm == NULL || ab == NULL || L == NULL || rhs == NULL) {
		snprintf(why, why_size, "out of memory");
		goto out;
	}

	for (int i = 0; i < nact; i++) {
		const struct view_pts *v = &w->vp[act[i]];
		for (int k = 0; k < v->n; k++) {
			ab[k][0] = -v->X[k][0]; // flip the pattern's x: the mirrored screen as a proper pose
			ab[k][1] = v->X[k][1];
		}
		if (!homography(v->n, (const double(*)[2])ab, (const double(*)[2])v->uv, h[i])) {
			snprintf(why, why_size, "view %d: the marker corners do not span a plane in the picture",
			         act[i]);
			goto out;
		}
	}

	// Focal length: planar constraints, else the caller's field of view (s->c.f on entry).
	double f = s->c.f;
	*planar = planar_focal(nact, (const double(*)[9])h, s->c.cx, s->c.cy, 2.0 * s->c.cx, &f);
	s->c.f = f;

	for (int i = 0; i < nact; i++) {
		// K^-1 H in the vision frame (x right, y down, z forward).
		double m[9];
		for (int k = 0; k < 3; k++) {
			m[k] = (h[i][k] - s->c.cx * h[i][6 + k]) / f;
			m[3 + k] = (h[i][3 + k] - s->c.cy * h[i][6 + k]) / f;
			m[6 + k] = h[i][6 + k];
		}
		const double n1 = sqrt(m[0] * m[0] + m[3] * m[3] + m[6] * m[6]);
		const double n2 = sqrt(m[1] * m[1] + m[4] * m[4] + m[7] * m[7]);
		if (!(n1 > 0.0) || !(n2 > 0.0)) {
			snprintf(why, why_size, "view %d: degenerate homography", act[i]);
			goto out;
		}
		double lam = 2.0 / (n1 + n2);
		if (m[8] < 0.0) {
			lam = -lam; // the virtual screen is in front of the camera
		}
		const double r1[3] = {m[0] * lam, m[3] * lam, m[6] * lam};
		const double r2[3] = {m[1] * lam, m[4] * lam, m[7] * lam};
		double r3[3];
		cross3(r1, r2, r3);
		const double rv_raw[9] = {r1[0], r2[0], r3[0], r1[1], r2[1], r3[1], r1[2], r2[2], r3[2]};
		double rv[9];
		if (!nearest_rotation(rv_raw, rv)) {
			snprintf(why, why_size, "view %d: no pose from its homography", act[i]);
			goto out;
		}
		// Camera frame = vision frame turned 180 deg about z: S = diag(-1, -1, 1).
		// Q = S R'_v diag(-1, 1, 1); tau = S t'_v.
		q[i][0] = rv[0];
		q[i][1] = -rv[1];
		q[i][2] = -rv[2];
		q[i][3] = rv[3];
		q[i][4] = -rv[4];
		q[i][5] = -rv[5];
		q[i][6] = -rv[6];
		q[i][7] = rv[7];
		q[i][8] = rv[8];
		tau[i][0] = -m[2] * lam;
		tau[i][1] = -m[5] * lam;
		tau[i][2] = m[8] * lam;
	}

	// Normals: Q_j Q_k^T = A_j A_k is a rotation about n_j x n_k, so n_j is
	// perpendicular to every such axis. The skew part carries 2 sin(angle) * axis.
	for (int i = 0; i < nact; i++) {
		double acc[9] = {0};
		for (int k = 0; k < nact; k++) {
			if (k == i) {
				continue;
			}
			double qkt[9], rot[9];
			transpose3(q[k], qkt);
			mul3(q[i], qkt, rot);
			const double ax[3] = {rot[7] - rot[5], rot[2] - rot[6], rot[3] - rot[1]};
			for (int a = 0; a < 3; a++) {
				for (int b = 0; b < 3; b++) {
					acc[a * 3 + b] += ax[a] * ax[b];
				}
			}
		}
		double vec[9], val[3];
		jacobi_eig(3, acc, vec, val);
		// Two independent axes are needed: with all normals parallel there is none,
		// with all normals tilted about one axis there is one. (2 sin(2 * 2 deg))^2.
		if (!(val[1] > 0.0195)) {
			snprintf(
			    why, why_size,
			    "the mirror was not tilted in two different directions: the views do not fix the camera "
			    "pose (tilt it up or down AND left or right)");
			goto out;
		}
		nrm[i][0] = vec[0];
		nrm[i][1] = vec[3];
		nrm[i][2] = vec[6];
		if (nrm[i][2] < 0.0) {
			nrm[i][0] = -nrm[i][0];
			nrm[i][1] = -nrm[i][1];
			nrm[i][2] = -nrm[i][2];
		}
	}

	// R^T = A_j Q_j for every view: average, then the nearest rotation.
	double rt_sum[9] = {0};
	for (int i = 0; i < nact; i++) {
		for (int a = 0; a < 3; a++) {
			for (int b = 0; b < 3; b++) {
				double nq = 0.0;
				for (int c = 0; c < 3; c++) {
					nq += nrm[i][c] * q[i][c * 3 + b];
				}
				rt_sum[a * 3 + b] += q[i][a * 3 + b] - 2.0 * nrm[i][a] * nq;
			}
		}
	}
	if (det3(rt_sum) <= 0.0) {
		snprintf(why, why_size, "the views do not agree on a camera orientation");
		goto out;
	}
	double rt[9];
	if (!nearest_rotation(rt_sum, rt)) {
		snprintf(why, why_size, "the views do not agree on a camera orientation");
		goto out;
	}

	// tau_j = A_j t + 2 d_j n_j: linear in t (3) and the d_j.
	for (int i = 0; i < nact; i++) {
		for (int a = 0; a < 3; a++) {
			double row[3];
			for (int b = 0; b < 3; b++) {
				row[b] = (a == b ? 1.0 : 0.0) - 2.0 * nrm[i][a] * nrm[i][b];
			}
			const double cd = 2.0 * nrm[i][a];
			for (int b = 0; b < 3; b++) {
				for (int c = 0; c < 3; c++) {
					L[b * nu + c] += row[b] * row[c];
				}
				L[b * nu + 3 + i] += row[b] * cd;
				L[(3 + i) * nu + b] += row[b] * cd;
				rhs[b] += row[b] * tau[i][a];
			}
			L[(3 + i) * nu + 3 + i] += cd * cd;
			rhs[3 + i] += cd * tau[i][a];
		}
	}
	if (!chol_factor(nu, L)) {
		snprintf(why, why_size, "the views do not fix the camera position");
		goto out;
	}
	chol_solve(nu, L, rhs);

	transpose3(rt, s->c.r);
	for (int a = 0; a < 3; a++) {
		s->c.t[a] = -(s->c.r[a * 3] * rhs[0] + s->c.r[a * 3 + 1] * rhs[1] + s->c.r[a * 3 + 2] * rhs[2]);
	}
	for (int i = 0; i < nact; i++) {
		double d = rhs[3 + i];
		double sgn = 1.0;
		if (d < 0.0) {
			d = -d;
			sgn = -1.0;
		}
		if (!(d > 1e-4)) {
			snprintf(why, why_size, "view %d: no mirror distance", act[i]);
			goto out;
		}
		for (int a = 0; a < 3; a++) {
			s->m[act[i]][a] = sgn * d * nrm[i][a];
		}
	}
	ok = true;

out:
	free(h);
	free(q);
	free(tau);
	free(nrm);
	free(ab);
	free(L);
	free(rhs);
	return ok;
}


/*
 *
 * Leave-one-view-out, subsets, covariance.
 *
 */

static int
cmp_double(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y ? 1 : 0;
}

struct loo
{
	bool valid;
	double rms;
	double view_rms[MAX_VIEWS]; //!< per input view
	int n;
	struct cam drop[MAX_VIEWS]; //!< the solve without active view i
};

static struct problem
problem_without(const struct problem *pb, int skip)
{
	struct problem o = *pb;
	o.nact = 0;
	for (int i = 0; i < pb->nact; i++) {
		if (i != skip) {
			o.act[o.nact++] = pb->act[i];
		}
	}
	return o;
}

/*!
 * Each view predicted by a solve without it. The held-out view's own mirror
 * plane is the one thing fitted to it (3 values): nothing else can place it.
 */
static void
leave_one_out(struct work *w, const struct problem *pb, const struct state *s, struct loo *out)
{
	memset(out, 0, sizeof(*out));
	if (pb->nact < MIN_SUBSET_VIEWS + 1) {
		out->rms = NAN;
		return;
	}
	double sse = 0.0;
	int npts = 0;
	for (int i = 0; i < pb->nact; i++) {
		const int j = pb->act[i];
		struct problem sub = problem_without(pb, i);
		struct state st = *s;
		if (!fit(w, &sub, &st, w->max_iter, NULL)) {
			out->rms = INFINITY;
			return;
		}
		out->drop[i] = st.c;
		struct problem one;
		memset(&one, 0, sizeof(one));
		one.nact = 1;
		one.act[0] = j;
		one.free_planes = true;
		struct fit_stats fs;
		if (!fit(w, &one, &st, w->max_iter, &fs) || !isfinite(fs.sse)) {
			out->rms = INFINITY;
			return;
		}
		out->view_rms[j] = sqrt(fs.sse / fs.npts);
		sse += fs.sse;
		npts += fs.npts;
	}
	out->n = pb->nact;
	out->rms = sqrt(sse / npts);
	out->valid = true;
}

static void
cam_angles(const struct cam *c, double *pitch, double *yaw, double *roll)
{
	const double sy = -c->r[6];
	*yaw = asin(sy > 1.0 ? 1.0 : sy < -1.0 ? -1.0 : sy) / DEG;
	*pitch = atan2(c->r[7], c->r[8]) / DEG;
	*roll = atan2(c->r[3], c->r[0]) / DEG;
}

#define NQ 9 // t (3), f, pitch, yaw, roll, cx, cy

static void
cam_quantities(const struct cam *c, double q[NQ])
{
	q[0] = c->t[0];
	q[1] = c->t[1];
	q[2] = c->t[2];
	q[3] = c->f;
	cam_angles(c, &q[4], &q[5], &q[6]);
	q[7] = c->cx;
	q[8] = c->cy;
}

//! Jackknife standard error over the drop-one solves.
static void
jackknife(const struct loo *l, double se[NQ])
{
	double mean[NQ] = {0};
	for (int i = 0; i < l->n; i++) {
		double q[NQ];
		cam_quantities(&l->drop[i], q);
		for (int k = 0; k < NQ; k++) {
			mean[k] += q[k] / l->n;
		}
	}
	double ss[NQ] = {0};
	for (int i = 0; i < l->n; i++) {
		double q[NQ];
		cam_quantities(&l->drop[i], q);
		for (int k = 0; k < NQ; k++) {
			ss[k] += (q[k] - mean[k]) * (q[k] - mean[k]);
		}
	}
	for (int k = 0; k < NQ; k++) {
		se[k] = sqrt(ss[k] * (l->n - 1) / l->n);
	}
}

static uint32_t
xorshift(uint32_t *st)
{
	uint32_t x = *st;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*st = x;
	return x;
}

/*!
 * Standard deviation of the solution over random half-sets of the views.
 * @p count gets the number of half solves that were well posed.
 */
static void
half_spread(struct work *w, const struct problem *pb, const struct state *s, int halves, double sd[NQ], int *count)
{
	double sum[NQ] = {0}, sum2[NQ] = {0};
	int n = 0;
	const int size = (pb->nact + 1) / 2;
	*count = 0;
	for (int k = 0; k < NQ; k++) {
		sd[k] = 0.0;
	}
	if (size < MIN_SUBSET_VIEWS + 1) {
		return;
	}
	uint32_t rng = 0x9E3779B9u;
	for (int hset = 0; hset < halves; hset++) {
		int order[MAX_VIEWS];
		for (int i = 0; i < pb->nact; i++) {
			order[i] = i;
		}
		for (int i = 0; i < size; i++) {
			const int pick = i + (int)(xorshift(&rng) % (uint32_t)(pb->nact - i));
			const int tmp = order[i];
			order[i] = order[pick];
			order[pick] = tmp;
		}
		struct problem sub = *pb;
		sub.nact = 0;
		// Keep the views in their own order (the choice, not the order, is random).
		for (int i = 0; i < pb->nact; i++) {
			for (int k = 0; k < size; k++) {
				if (order[k] == i) {
					sub.act[sub.nact++] = pb->act[i];
					break;
				}
			}
		}
		struct state st = *s;
		if (!fit(w, &sub, &st, w->max_iter, NULL)) {
			continue;
		}
		// A half whose views do not fix the pose says nothing: skip it.
		const int P = problem_size(&sub);
		if (!build_normal(w, &sub, &st, w->A, w->g, NULL)) {
			continue;
		}
		for (int i = 0; i < P; i++) {
			w->delta[i] = w->A[i * P + i] > 0.0 ? 1.0 / sqrt(w->A[i * P + i]) : 0.0;
		}
		for (int i = 0; i < P; i++) {
			for (int k = 0; k < P; k++) {
				w->M[i * P + k] = w->A[i * P + k] * w->delta[i] * w->delta[k];
			}
			w->M[i * P + i] -= 1e-9;
		}
		if (!chol_factor(P, w->M)) {
			continue;
		}
		double q[NQ];
		cam_quantities(&st.c, q);
		for (int k = 0; k < NQ; k++) {
			sum[k] += q[k];
			sum2[k] += q[k] * q[k];
		}
		n++;
	}
	*count = n;
	if (n < 3) {
		// Too few half solves to measure a spread: not measured, so the gates must reject.
		for (int k = 0; k < NQ; k++) {
			sd[k] = halves > 0 ? INFINITY : 0.0;
		}
		return;
	}
	for (int k = 0; k < NQ; k++) {
		const double var = (sum2[k] - sum[k] * sum[k] / n) / (n - 1);
		sd[k] = var > 0.0 ? sqrt(var) : 0.0;
	}
}

/*!
 * Formal covariance at the solution, over the freed values plus f. Fills the
 * sigmas and the two correlations. False when the normal matrix is rank
 * deficient: the views do not fix every value.
 */
static bool
covariance(struct work *w, const struct problem *pb_final, const struct state *s, struct m_mirror_pose_result *out)
{
	struct problem pb = *pb_final;
	pb.free_shared[PAR_F] = true;
	int cs[PAR_SHARED];
	const int ns = problem_cols(&pb, cs);
	const int P = ns + 3 * pb.nact;
	double wsse = 0.0;
	if (!build_normal(w, &pb, s, w->A, w->g, &wsse)) {
		return false;
	}
	int npts = 0;
	for (int i = 0; i < pb.nact; i++) {
		npts += w->vp[pb.act[i]].n;
	}
	const int dof = 2 * npts - P;
	if (dof <= 0) {
		return false;
	}
	const double sigma2 = wsse / dof;
	// Scale to unit diagonal, factor, invert column by column.
	double *sc = w->delta;
	for (int i = 0; i < P; i++) {
		if (!(w->A[i * P + i] > 0.0)) {
			return false;
		}
		sc[i] = 1.0 / sqrt(w->A[i * P + i]);
	}
	for (int i = 0; i < P; i++) {
		for (int k = 0; k < P; k++) {
			w->M[i * P + k] = w->A[i * P + k] * sc[i] * sc[k];
		}
	}
	// A pivot this small is a direction the data does not see.
	for (int i = 0; i < P; i++) {
		w->M[i * P + i] -= 1e-10;
	}
	if (!chol_factor(P, w->M)) {
		return false;
	}
	// Inverse into A (reused): solve for each unit vector.
	for (int col = 0; col < P; col++) {
		for (int i = 0; i < P; i++) {
			w->g[i] = i == col ? 1.0 : 0.0;
		}
		chol_solve(P, w->M, w->g);
		for (int i = 0; i < P; i++) {
			w->A[i * P + col] = w->g[i] * sc[i] * sc[col] * sigma2;
		}
	}
#define COV(a, b) (w->A[(a)*P + (b)])
	for (int k = 0; k < 3; k++) {
		out->sigma_angle_deg[k] =
		    cs[PAR_ROT + k] >= 0 ? sqrt(COV(cs[PAR_ROT + k], cs[PAR_ROT + k])) / DEG : 0.0;
		out->sigma_t_m[k] = cs[PAR_T + k] >= 0 ? sqrt(COV(cs[PAR_T + k], cs[PAR_T + k])) : 0.0;
	}
	const int cf = cs[PAR_F], ctz = cs[PAR_T + 2];
	out->sigma_f = sqrt(COV(cf, cf));
	out->sigma_cx = cs[PAR_CX] >= 0 ? sqrt(COV(cs[PAR_CX], cs[PAR_CX])) : 0.0;
	out->sigma_cy = cs[PAR_CY] >= 0 ? sqrt(COV(cs[PAR_CY], cs[PAR_CY])) : 0.0;
	out->sigma_k[0] = cs[PAR_K1] >= 0 ? sqrt(COV(cs[PAR_K1], cs[PAR_K1])) : 0.0;
	out->sigma_k[1] = cs[PAR_K2] >= 0 ? sqrt(COV(cs[PAR_K2], cs[PAR_K2])) : 0.0;
	out->corr_f_tz = COV(cf, ctz) / sqrt(COV(cf, cf) * COV(ctz, ctz));
	// Mean mirror distance: d_j = |m_j|, so its gradient is n_j / N in view j's columns.
	double cov_fd = 0.0, var_d = 0.0;
	for (int i = 0; i < pb.nact; i++) {
		const double *mi = s->m[pb.act[i]];
		const double di = sqrt(dot3(mi, mi));
		for (int a = 0; a < 3; a++) {
			const double ga = mi[a] / di / pb.nact;
			cov_fd += COV(cf, ns + 3 * i + a) * ga;
			for (int k = 0; k < pb.nact; k++) {
				const double *mk = s->m[pb.act[k]];
				const double dk = sqrt(dot3(mk, mk));
				for (int b = 0; b < 3; b++) {
					var_d += ga * COV(ns + 3 * i + a, ns + 3 * k + b) * mk[b] / dk / pb.nact;
				}
			}
		}
	}
	out->corr_f_distance = var_d > 0.0 ? cov_fd / sqrt(COV(cf, cf) * var_d) : 0.0;
#undef COV
	return isfinite(out->corr_f_tz) && isfinite(out->corr_f_distance) && isfinite(out->sigma_f);
}


/*!
 * Did the camera refocus between the near and the far views? One more fit,
 * with the far views on their own focal length f * (1 + rho), everything else
 * shared. False when the views do not split into two distances.
 */
static bool
focus_shift(struct work *w, const struct problem *pb_final, const struct state *s, double *rho)
{
	double d[MAX_VIEWS], sorted[MAX_VIEWS];
	const int n = pb_final->nact;
	for (int i = 0; i < n; i++) {
		const double *m = s->m[pb_final->act[i]];
		d[i] = sorted[i] = sqrt(dot3(m, m));
	}
	qsort(sorted, (size_t)n, sizeof(double), cmp_double);
	const double lo = sorted[n >= 4 ? 1 : 0], hi = sorted[n >= 4 ? n - 2 : n - 1];
	if (!(hi >= 1.15 * lo)) {
		return false; // one distance: nothing to compare
	}
	const double mid = sqrt(lo * hi);
	int nfar = 0;
	for (int i = 0; i < n; i++) {
		nfar += d[i] > mid;
	}
	if (nfar < 2 || n - nfar < 2) {
		return false;
	}
	struct problem pb = *pb_final;
	pb.free_shared[PAR_F] = true;
	pb.free_shared[PAR_FAR] = true;
	struct state st = *s;
	for (int i = 0; i < n; i++) {
		w->far[pb.act[i]] = d[i] > mid;
	}
	const bool ok = fit(w, &pb, &st, w->max_iter, NULL);
	memset(w->far, 0, sizeof(w->far));
	*rho = st.c.far_scale;
	return ok && isfinite(*rho);
}

/*
 *
 * The staged fit.
 *
 */

struct ladder
{
	struct problem pb;
	struct state s;
	struct loo loo;
	bool freed_f, freed_k1, freed_c, freed_k2;
	int iterations;
};

//! True when @p now is an improvement on @p before by the factor @p factor (noise floor @p floor).
static bool
improves(double now, double before, double factor, double floor)
{
	return isfinite(now) && isfinite(before) && before > floor && now < before * factor;
}

static bool
reaches_corners(const struct work *w, const struct problem *pb, double width, double height)
{
	const double half_diag = 0.5 * hypot(width, height);
	double far = 0.0;
	for (int i = 0; i < pb->nact; i++) {
		const struct view_pts *v = &w->vp[pb->act[i]];
		for (int k = 0; k < v->n; k++) {
			const double r = hypot(v->uv[k][0] - 0.5 * width, v->uv[k][1] - 0.5 * height);
			if (r > far) {
				far = r;
			}
		}
	}
	return far >= 0.8 * half_diag;
}

/*!
 * Pose + planes, then f, k1, (cx, cy), k2, each kept only if the
 * leave-one-view-out error improves. @p ld->s holds the start; @p ld->pb the
 * active views.
 */
static bool
run_ladder(struct work *w, struct ladder *ld, double width, double height, double floor_px)
{
	const struct m_mirror_pose_options *opt = w->opt;
	struct fit_stats fs;
	memset(ld->pb.free_shared, 0, sizeof(ld->pb.free_shared));
	for (int k = 0; k < PAR_F; k++) {
		ld->pb.free_shared[k] = true;
	}
	ld->pb.free_planes = true;
	ld->freed_f = ld->freed_k1 = ld->freed_c = ld->freed_k2 = false;
	if (!fit(w, &ld->pb, &ld->s, w->max_iter, &fs)) {
		return false;
	}
	ld->iterations = fs.iterations;
	leave_one_out(w, &ld->pb, &ld->s, &ld->loo);
	if (!ld->loo.valid) {
		return true; // too few views to validate a further step
	}

	struct ladder *trial = malloc(sizeof(*trial));
	if (trial == NULL) {
		return false;
	}
	// f, k1, (cx, cy), k2 in this order. A step that was refused is tried again
	// once a later one is kept: f cannot show its worth while the distortion is
	// still unmodelled, and the other way round.
	bool kept[4] = {false, false, false, false};
	for (int stage = 0; stage < 4; stage++) {
		if (kept[stage]) {
			continue;
		}
		*trial = *ld;
		double factor = 0.995;
		if (stage == 0) {
			trial->pb.free_shared[PAR_F] = true;
		} else if (stage == 1) {
			if (opt->no_distortion) {
				continue;
			}
			trial->pb.free_shared[PAR_K1] = true;
		} else if (stage == 2) {
			trial->pb.free_shared[PAR_CX] = true;
			trial->pb.free_shared[PAR_CY] = true;
			factor = 0.9; // "improves clearly"
		} else {
			const double hfov = 2.0 * atan(width / (2.0 * ld->s.c.f)) / DEG;
			if (opt->no_distortion || !kept[1] || !(hfov > 80.0) ||
			    !reaches_corners(w, &ld->pb, width, height)) {
				continue;
			}
			trial->pb.free_shared[PAR_K2] = true;
		}
		if (!fit(w, &trial->pb, &trial->s, w->max_iter, &fs)) {
			continue;
		}
		trial->iterations = fs.iterations;
		leave_one_out(w, &trial->pb, &trial->s, &trial->loo);
		if (!trial->loo.valid || !improves(trial->loo.rms, ld->loo.rms, factor, floor_px)) {
			continue;
		}
		if (stage == 2) {
			// The principal point also has to hold still when views are taken away.
			double se[NQ];
			jackknife(&trial->loo, se);
			if (!(se[7] < 0.01 * width) || !(se[8] < 0.01 * width)) {
				continue;
			}
		}
		*ld = *trial;
		kept[stage] = true;
		stage = -1; // start over: the steps refused so far get another try
	}
	ld->freed_f = kept[0];
	ld->freed_k1 = kept[1];
	ld->freed_c = kept[2];
	ld->freed_k2 = kept[3];
	free(trial);
	return true;
}


/*
 *
 * Set statistics and the entry point.
 *
 */

//! Per-view plane values and the set's tilt / distance statistics, over the active views.
static void
set_statistics(const struct m_mirror_pose_options *opt,
               const struct problem *pb,
               const struct state *s,
               struct m_mirror_pose_result *out)
{
	double dist[MAX_VIEWS];
	double dirs[MAX_VIEWS];
	int ntilt = 0;
	const double nd[3] = {s->c.r[6], s->c.r[7], s->c.r[8]}; // the display normal in the camera frame
	for (int i = 0; i < pb->nact; i++) {
		const int j = pb->act[i];
		const double d = sqrt(dot3(s->m[j], s->m[j]));
		const double n[3] = {s->m[j][0] / d, s->m[j][1] / d, s->m[j][2] / d};
		const double k = 2.0 * dot3(nd, n);
		const double nv[3] = {nd[0] - k * n[0], nd[1] - k * n[1], nd[2] - k * n[2]};
		const double cz = -nv[2];
		const double tilt = acos(cz > 1.0 ? 1.0 : cz < -1.0 ? -1.0 : cz) / DEG;
		memcpy(out->view_normal[j], n, sizeof(n));
		out->view_distance_m[j] = d;
		out->view_tilt_deg[j] = tilt;
		out->view_tilt_dir_deg[j] = atan2(nv[1], nv[0]) / DEG;
		dist[i] = d;
		if (tilt >= opt->min_tilt_deg) {
			dirs[ntilt++] = out->view_tilt_dir_deg[j] * DEG;
		}
	}
	out->tilted_views = ntilt;
	out->tilt_two_directions = false;
	for (int a = 0; a < ntilt && !out->tilt_two_directions; a++) {
		for (int b = a + 1; b < ntilt; b++) {
			if (fabs(sin(dirs[a] - dirs[b])) >= 0.5) {
				out->tilt_two_directions = true;
				break;
			}
		}
	}
	out->distance_ratio = 1.0;
	if (pb->nact >= 2) {
		qsort(dist, (size_t)pb->nact, sizeof(double), cmp_double);
		// One stray view must not stand for "a second distance".
		const int lo = pb->nact >= 4 ? 1 : 0, hi = pb->nact >= 4 ? pb->nact - 2 : pb->nact - 1;
		out->distance_ratio = dist[hi] / dist[lo];
	}
}

static uint32_t
set_gates(const struct m_mirror_pose_options *opt, const struct problem *pb, const struct m_mirror_pose_result *out)
{
	uint32_t f = 0;
	if (pb->nact < opt->min_views) {
		f |= M_MIRROR_POSE_GATE_VIEWS;
	}
	if (out->tilted_views < opt->min_tilted_views || !out->tilt_two_directions) {
		f |= M_MIRROR_POSE_GATE_TILT;
	}
	if (!(out->distance_ratio >= opt->min_distance_ratio)) {
		f |= M_MIRROR_POSE_GATE_DISTANCES;
	}
	return f;
}

static void
set_reason(const struct problem *pb, const struct m_mirror_pose_options *opt, struct m_mirror_pose_result *out)
{
	const uint32_t f = out->reject_flags;
	if (f & M_MIRROR_POSE_GATE_VIEWS) {
		int redundant = 0;
		for (int j = 0; j < out->view_count; j++) {
			redundant += out->view_state[j] == M_MIRROR_POSE_VIEW_REFUSED_REDUNDANT;
		}
		if (redundant > 0) {
			snprintf(
			    out->reason, sizeof(out->reason),
			    "%d accepted view(s): %d are needed. %d view(s) repeat another one: tilt the mirror more "
			    "between views.",
			    pb->nact, opt->min_views, redundant);
		} else {
			snprintf(out->reason, sizeof(out->reason),
			         "%d accepted view(s): %d are needed. Take more views.", pb->nact, opt->min_views);
		}
	} else if (f & M_MIRROR_POSE_GATE_TILT) {
		snprintf(
		    out->reason, sizeof(out->reason),
		    "too little tilt: %d view(s) show the screen tilted by %.0f deg or more%s; %d are needed, in two "
		    "different directions. Tilt the mirror more.",
		    out->tilted_views, opt->min_tilt_deg,
		    out->tilted_views >= 2 && !out->tilt_two_directions ? ", all about one axis" : "",
		    opt->min_tilted_views);
	} else if (f & M_MIRROR_POSE_GATE_DISTANCES) {
		snprintf(out->reason, sizeof(out->reason),
		         "one mirror distance only (far / near = %.2f; %.1f is needed). Take views from farther back.",
		         out->distance_ratio, opt->min_distance_ratio);
	}
}

static void
quat_from_matrix(const double m[9], double q[4])
{
	const double tr = m[0] + m[4] + m[8];
	double x, y, z, w;
	if (tr > 0) {
		const double s = sqrt(tr + 1.0) * 2;
		w = 0.25 * s;
		x = (m[7] - m[5]) / s;
		y = (m[2] - m[6]) / s;
		z = (m[3] - m[1]) / s;
	} else if (m[0] > m[4] && m[0] > m[8]) {
		const double s = sqrt(1.0 + m[0] - m[4] - m[8]) * 2;
		w = (m[7] - m[5]) / s;
		x = 0.25 * s;
		y = (m[1] + m[3]) / s;
		z = (m[2] + m[6]) / s;
	} else if (m[4] > m[8]) {
		const double s = sqrt(1.0 + m[4] - m[0] - m[8]) * 2;
		w = (m[2] - m[6]) / s;
		x = (m[1] + m[3]) / s;
		y = 0.25 * s;
		z = (m[5] + m[7]) / s;
	} else {
		const double s = sqrt(1.0 + m[8] - m[0] - m[4]) * 2;
		w = (m[3] - m[1]) / s;
		x = (m[2] + m[6]) / s;
		y = (m[5] + m[7]) / s;
		z = 0.25 * s;
	}
	const double n = sqrt(x * x + y * y + z * z + w * w);
	const double sg = w < 0 ? -1.0 : 1.0;
	q[0] = sg * x / n;
	q[1] = sg * y / n;
	q[2] = sg * z / n;
	q[3] = sg * w / n;
}

static void
limit(struct m_mirror_pose_limit *l, double reject, double warn)
{
	l->reject = reject;
	l->warn = warn;
}

void
m_mirror_pose_options_init(struct m_mirror_pose_options *opt)
{
	memset(opt, 0, sizeof(*opt));
	opt->prior_hfov_deg = 60.0;
	opt->max_iterations = 60;
	opt->huber_px = 1.0;
	opt->half_subsets = 12;
	opt->min_markers = 6;
	opt->min_coverage = 0.15;
	opt->redundant_angle_deg = 5.0;
	opt->redundant_distance_frac = 0.15;
	opt->min_views = 8;
	opt->min_tilt_deg = 20.0;
	opt->min_tilted_views = 3;
	opt->min_distance_ratio = 1.4;
	limit(&opt->rms_px, 0.6, 0.3);
	limit(&opt->loo_ratio, 2.0, 1.5);
	limit(&opt->spread_txy_m, 0.003, 0.0015);
	limit(&opt->spread_tz_m, 0.012, 0.006);
	limit(&opt->spread_focal_rel, 0.015, 0.007);
	limit(&opt->spread_angle_deg, 0.5, 0.25);
	limit(&opt->outlier_fraction, 0.25, 0.0);
	limit(&opt->correlation, 0.98, 0.95);
	limit(&opt->focus_shift_rel, 0.015, 0.010);
}

//! Sets the reject or the warn bit of @p gate for a value that is bad when large.
static void
gate(struct m_mirror_pose_result *out, uint32_t g, double value, const struct m_mirror_pose_limit *l)
{
	if (!(value <= l->reject)) { // NaN and infinity reject
		out->reject_flags |= g;
	} else if (value > l->warn) {
		out->warn_flags |= g;
	}
}

static bool
fail(struct m_mirror_pose_result *out, enum m_mirror_pose_status st, const char *why)
{
	out->status = st;
	snprintf(out->reason, sizeof(out->reason), "%s", why);
	return false;
}

static bool
finite2(const double v[2])
{
	return isfinite(v[0]) && isfinite(v[1]);
}

bool
m_mirror_pose_solve(const struct m_mirror_pose_input *in,
                    const struct m_mirror_pose_options *opt_in,
                    struct m_mirror_pose_result *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	struct m_mirror_pose_options opt;
	if (opt_in != NULL) {
		opt = *opt_in;
	} else {
		m_mirror_pose_options_init(&opt);
	}
	if (in == NULL) {
		return fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT, "no input");
	}
	if (in->image_width <= 0 || in->image_height <= 0 || in->marker_count <= 0 ||
	    in->marker_count > M_MIRROR_POSE_MAX_MARKERS || in->view_count < 0 ||
	    in->view_count > M_MIRROR_POSE_MAX_VIEWS) {
		return fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT,
		            "image size, marker count or view count out of range");
	}
	if (!(opt.prior_hfov_deg > 1.0) || !(opt.prior_hfov_deg < 179.0)) {
		return fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT,
		            "the prior field of view must be between 1 and 179 deg");
	}
	for (int i = 0; i < in->marker_count; i++) {
		double flipped[4][2];
		for (int k = 0; k < 4; k++) {
			if (!finite2(in->pattern[i].corners_m[k])) {
				return fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT, "a pattern corner is not a number");
			}
			flipped[k][0] = in->pattern[i].corners_m[k][0];
			flipped[k][1] = -in->pattern[i].corners_m[k][1]; // +Y up -> the screen's y down
		}
		if (!(m_mirror_pose_signed_area((const double(*)[2])flipped) > 0.0)) {
			return fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT,
			            "a pattern marker is not wound top-left, top-right, bottom-right, bottom-left");
		}
	}
	const double W = in->image_width, H = in->image_height;
	const double scale = W / 640.0;
	out->pixel_scale = scale;
	out->view_count = in->view_count;

	// Capture conditions.
	if (in->mirror == M_MIRROR_POSE_MIRROR_ACRYLIC) {
		out->reject_flags |= M_MIRROR_POSE_GATE_MIRROR;
	} else if (in->mirror != M_MIRROR_POSE_MIRROR_GLASS) {
		out->warn_flags |= M_MIRROR_POSE_GATE_MIRROR;
	}
	if (in->focus == M_MIRROR_POSE_FOCUS_AUTO) {
		out->reject_flags |= M_MIRROR_POSE_GATE_FOCUS;
	} else if (in->focus != M_MIRROR_POSE_FOCUS_LOCKED && in->focus != M_MIRROR_POSE_FOCUS_FIXED) {
		out->warn_flags |= M_MIRROR_POSE_GATE_FOCUS;
	}
	if (in->framing == M_MIRROR_POSE_FRAMING_ON) {
		out->reject_flags |= M_MIRROR_POSE_GATE_FRAMING;
	} else if (in->framing != M_MIRROR_POSE_FRAMING_OFF) {
		out->warn_flags |= M_MIRROR_POSE_GATE_FRAMING;
	}
	if (out->reject_flags & M_MIRROR_POSE_GATE_MIRROR) {
		return fail(
		    out, M_MIRROR_POSE_ERROR_CONDITIONS,
		    "an acrylic mirror is not flat: it can give a clean fit with a wrong pose. Use a glass mirror.");
	}
	if (out->reject_flags & M_MIRROR_POSE_GATE_FOCUS) {
		return fail(out, M_MIRROR_POSE_ERROR_CONDITIONS,
		            "autofocus was not locked: refocusing between the near and the far views changes the focal "
		            "length. Lock the focus.");
	}
	if (out->reject_flags & M_MIRROR_POSE_GATE_FRAMING) {
		return fail(
		    out, M_MIRROR_POSE_ERROR_CONDITIONS,
		    "automatic framing, digital zoom or stabilisation was on: the picture does not belong to one "
		    "stream mode. Turn it off.");
	}

	struct work w;
	memset(&w, 0, sizeof(w));
	w.opt = &opt;
	w.huber = (opt.huber_px > 0.0 ? opt.huber_px : 1.0) * scale;
	w.max_iter = opt.max_iterations > 0 ? opt.max_iterations : 60;
	w.vp = calloc(MAX_VIEWS, sizeof(*w.vp));
	w.A = calloc((size_t)MAX_PARAMS * MAX_PARAMS, sizeof(double));
	w.M = calloc((size_t)MAX_PARAMS * MAX_PARAMS, sizeof(double));
	w.g = calloc(MAX_PARAMS, sizeof(double));
	w.delta = calloc(MAX_PARAMS, sizeof(double));
	w.jloc = calloc((size_t)MAX_LOCAL * 2 * MAX_PTS, sizeof(double));
	w.res = calloc(2 * MAX_PTS, sizeof(double));
	w.pp = calloc(2 * MAX_PTS, sizeof(double));
	w.pm = calloc(2 * MAX_PTS, sizeof(double));
	w.wgt = calloc(MAX_PTS, sizeof(double));
	struct ladder *ld = calloc(1, sizeof(*ld));
	bool ok = false;
	if (w.vp == NULL || w.A == NULL || w.M == NULL || w.g == NULL || w.delta == NULL || w.jloc == NULL ||
	    w.res == NULL || w.pp == NULL || w.pm == NULL || w.wgt == NULL || ld == NULL) {
		fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT, "out of memory");
		goto done;
	}

	// Per-view checks that need no solve: markers, coverage, mirrored.
	struct problem pb;
	memset(&pb, 0, sizeof(pb));
	for (int j = 0; j < in->view_count; j++) {
		const struct m_mirror_pose_view *v = &in->views[j];
		out->view_index[j] = v->index;
		if (v->marker_count < 0 || v->marker_count > M_MIRROR_POSE_MAX_MARKERS) {
			fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT, "a view's marker count is out of range");
			goto done;
		}
		double lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY};
		bool direct = false;
		struct view_pts *vp = &w.vp[j];
		for (int i = 0; i < v->marker_count; i++) {
			const struct m_mirror_pose_marker_obs *mo = &v->markers[i];
			if (mo->marker < 0 || mo->marker >= in->marker_count) {
				fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT,
				     "a view names a marker the pattern does not have");
				goto done;
			}
			for (int k = 0; k < 4; k++) {
				if (!finite2(mo->corners_px[k])) {
					fail(out, M_MIRROR_POSE_ERROR_INVALID_INPUT,
					     "a detected corner is not a number");
					goto done;
				}
				vp->X[vp->n][0] = in->pattern[mo->marker].corners_m[k][0];
				vp->X[vp->n][1] = in->pattern[mo->marker].corners_m[k][1];
				vp->uv[vp->n][0] = mo->corners_px[k][0];
				vp->uv[vp->n][1] = mo->corners_px[k][1];
				vp->n++;
				for (int a = 0; a < 2; a++) {
					lo[a] = fmin(lo[a], mo->corners_px[k][a]);
					hi[a] = fmax(hi[a], mo->corners_px[k][a]);
				}
			}
			if (!(m_mirror_pose_signed_area(mo->corners_px) < 0.0)) {
				direct = true;
			}
		}
		if (direct) {
			out->view_state[j] = M_MIRROR_POSE_VIEW_REFUSED_DIRECT;
		} else if (v->marker_count < opt.min_markers || v->marker_count < 1) {
			out->view_state[j] = M_MIRROR_POSE_VIEW_REFUSED_MARKERS;
		} else if (!(hi[0] - lo[0] >= opt.min_coverage * W) || !(hi[1] - lo[1] >= opt.min_coverage * H)) {
			out->view_state[j] = M_MIRROR_POSE_VIEW_REFUSED_COVERAGE;
		} else {
			out->view_state[j] = M_MIRROR_POSE_VIEW_USED;
			pb.act[pb.nact++] = j;
		}
	}
	out->refused_count = in->view_count - pb.nact;
	if (pb.nact < M_MIRROR_POSE_MIN_SOLVE_VIEWS) {
		char why[160];
		snprintf(why, sizeof(why), "%d usable view(s) of %d: at least %d are needed for any solve", pb.nact,
		         in->view_count, M_MIRROR_POSE_MIN_SOLVE_VIEWS);
		fail(out, M_MIRROR_POSE_ERROR_TOO_FEW_VIEWS, why);
		goto done;
	}

	// Start values.
	struct state *s = &ld->s;
	memset(s, 0, sizeof(*s));
	s->c.cx = 0.5 * W;
	s->c.cy = 0.5 * H;
	s->c.f = W / (2.0 * tan(0.5 * opt.prior_hfov_deg * DEG));
	{
		char why[200] = {0};
		bool planar = false;
		if (!closed_form(&w, pb.nact, pb.act, s, &planar, why, sizeof(why))) {
			fail(out, M_MIRROR_POSE_ERROR_DEGENERATE, why);
			goto done;
		}
		out->focal_source = planar ? M_MIRROR_POSE_FOCAL_PLANAR : M_MIRROR_POSE_FOCAL_PRIOR;
	}

	// Pose + planes, intrinsics fixed.
	for (int k = 0; k < PAR_F; k++) {
		pb.free_shared[k] = true;
	}
	pb.free_planes = true;
	if (!fit(&w, &pb, s, w.max_iter, NULL)) {
		fail(out, M_MIRROR_POSE_ERROR_NO_CONVERGENCE, "the fit of the pose and the mirror planes failed");
		goto done;
	}

	// A view too close to an earlier one brings no new information.
	{
		struct problem kept = pb;
		kept.nact = 0;
		for (int i = 0; i < pb.nact; i++) {
			const int j = pb.act[i];
			const double dj = sqrt(dot3(s->m[j], s->m[j]));
			bool redundant = false;
			for (int k = 0; k < kept.nact && !redundant; k++) {
				const int e = kept.act[k];
				const double de = sqrt(dot3(s->m[e], s->m[e]));
				double c = dot3(s->m[j], s->m[e]) / (dj * de);
				c = c > 1.0 ? 1.0 : c < -1.0 ? -1.0 : c;
				redundant = acos(c) / DEG < opt.redundant_angle_deg &&
				            fabs(dj - de) < opt.redundant_distance_frac * de;
			}
			if (redundant) {
				out->view_state[j] = M_MIRROR_POSE_VIEW_REFUSED_REDUNDANT;
				out->refused_count++;
			} else {
				kept.act[kept.nact++] = j;
			}
		}
		if (kept.nact != pb.nact) {
			pb = kept;
			if (pb.nact < M_MIRROR_POSE_MIN_SOLVE_VIEWS) {
				fail(out, M_MIRROR_POSE_ERROR_TOO_FEW_VIEWS,
				     "the views repeat each other: fewer than 3 different ones. Tilt the mirror "
				     "between views.");
				goto done;
			}
			if (!fit(&w, &pb, s, w.max_iter, NULL)) {
				fail(out, M_MIRROR_POSE_ERROR_NO_CONVERGENCE,
				     "the fit of the pose and the mirror planes failed");
				goto done;
			}
		}
	}

	// The set: enough views, real tilt in two directions, two distances.
	set_statistics(&opt, &pb, s, out);
	out->used_count = pb.nact;
	out->reject_flags |= set_gates(&opt, &pb, out);
	if (out->reject_flags != 0) {
		out->status = M_MIRROR_POSE_REJECTED_SET;
		set_reason(&pb, &opt, out);
		goto done;
	}

	// The staged fit; a view the fit cannot explain is dropped and the fit redone.
	const int accepted = pb.nact;
	const double floor_px = 0.02 * scale;
	for (;;) {
		ld->pb = pb;
		if (!run_ladder(&w, ld, W, H, floor_px)) {
			fail(out, M_MIRROR_POSE_ERROR_NO_CONVERGENCE, "the fit failed");
			goto done;
		}
		// A view is judged by how well a solve WITHOUT it predicts it (it cannot bend that fit).
		double rms[MAX_VIEWS], sorted[MAX_VIEWS];
		for (int i = 0; i < pb.nact; i++) {
			double c, sse;
			const int j = pb.act[i];
			(void)view_cost(&w, &ld->s.c, ld->s.m[j], &w.vp[j], &c, &sse, NULL);
			rms[i] = sqrt(sse / w.vp[j].n);
			if (ld->loo.valid) {
				rms[i] = fmax(rms[i], ld->loo.view_rms[j]);
			}
			sorted[i] = rms[i];
		}
		qsort(sorted, (size_t)pb.nact, sizeof(double), cmp_double);
		const double median = sorted[pb.nact / 2];
		int worst = -1;
		for (int i = 0; i < pb.nact; i++) {
			if (rms[i] > 2.5 * median && rms[i] > opt.rms_px.warn * scale &&
			    (worst < 0 || rms[i] > rms[worst])) {
				worst = i;
			}
		}
		if (worst < 0) {
			break;
		}
		out->view_state[pb.act[worst]] = M_MIRROR_POSE_VIEW_OUTLIER;
		out->outlier_count++;
		pb = problem_without(&pb, worst);
		// Past the reject fraction nothing more is dropped: the gate below refuses the set.
		if ((double)out->outlier_count / accepted > opt.outlier_fraction.reject ||
		    pb.nact < M_MIRROR_POSE_MIN_SOLVE_VIEWS + 1) {
			ld->pb = pb;
			if (!run_ladder(&w, ld, W, H, floor_px)) {
				fail(out, M_MIRROR_POSE_ERROR_NO_CONVERGENCE, "the fit failed");
				goto done;
			}
			break;
		}
		// Restart the intrinsics: the dropped view may have bent them.
		ld->s.c.cx = 0.5 * W;
		ld->s.c.cy = 0.5 * H;
		ld->s.c.k1 = ld->s.c.k2 = 0.0;
	}
	pb = ld->pb;
	s = &ld->s;

	// Report.
	out->solved = true;
	out->used_count = pb.nact;
	memcpy(out->r, s->c.r, sizeof(out->r));
	memcpy(out->t_m, s->c.t, sizeof(out->t_m));
	quat_from_matrix(s->c.r, out->q);
	cam_angles(&s->c, &out->pitch_deg, &out->yaw_deg, &out->roll_deg);
	out->fx = out->fy = s->c.f;
	out->cx = s->c.cx;
	out->cy = s->c.cy;
	out->k[0] = s->c.k1;
	out->k[1] = s->c.k2;
	out->freed_focal = ld->freed_f;
	out->freed_k1 = ld->freed_k1;
	out->freed_principal = ld->freed_c;
	out->freed_k2 = ld->freed_k2;
	out->hfov_deg = 2.0 * atan(W / (2.0 * s->c.f)) / DEG;
	out->iterations = ld->iterations;
	set_statistics(&opt, &pb, s, out);

	double sse = 0.0;
	int npts = 0;
	for (int i = 0; i < pb.nact; i++) {
		double c, e, mx;
		const int j = pb.act[i];
		(void)view_cost(&w, &s->c, s->m[j], &w.vp[j], &c, &e, &mx);
		out->view_rms_px[j] = sqrt(e / w.vp[j].n);
		out->view_loo_rms_px[j] = ld->loo.valid ? ld->loo.view_rms[j] : NAN;
		out->max_px = fmax(out->max_px, mx);
		sse += e;
		npts += w.vp[j].n;
	}
	out->rms_px = sqrt(sse / npts);
	out->loo_rms_px = ld->loo.valid ? ld->loo.rms : NAN;
	out->loo_ratio = ld->loo.valid ? out->loo_rms_px / fmax(out->rms_px, 1e-12) : NAN;

	if (!covariance(&w, &pb, s, out)) {
		out->solved = false;
		fail(out, M_MIRROR_POSE_ERROR_DEGENERATE,
		     "the views do not fix every value (rank-deficient normal matrix): tilt the mirror in more "
		     "directions");
		goto done;
	}

	// Subset spread: the larger of the jackknife error and the spread over random halves.
	double se[NQ] = {0}, sd[NQ] = {0};
	int halves = 0;
	if (ld->loo.valid) {
		jackknife(&ld->loo, se);
		half_spread(&w, &pb, s, opt.half_subsets < 0 ? 12 : opt.half_subsets, sd, &halves);
		out->subset_count = ld->loo.n + halves;
		for (int k = 0; k < NQ; k++) {
			se[k] = fmax(se[k], sd[k]);
		}
	} else {
		for (int k = 0; k < NQ; k++) {
			se[k] = NAN;
		}
	}
	out->spread_t_m[0] = se[0];
	out->spread_t_m[1] = se[1];
	out->spread_t_m[2] = se[2];
	out->spread_focal_rel = se[3] / s->c.f;
	out->spread_angle_deg[0] = se[4];
	out->spread_angle_deg[1] = se[5];
	out->spread_angle_deg[2] = se[6];
	out->spread_principal_px[0] = se[7];
	out->spread_principal_px[1] = se[8];

	// Gates.
	struct m_mirror_pose_limit rms_l = opt.rms_px;
	rms_l.reject *= scale;
	rms_l.warn *= scale;
	gate(out, M_MIRROR_POSE_GATE_RMS, out->rms_px, &rms_l);
	// Against a noise floor, so that a residual of nothing does not make any ratio large.
	gate(out, M_MIRROR_POSE_GATE_LEAVE_ONE_OUT, out->loo_rms_px / fmax(out->rms_px, 0.05 * scale), &opt.loo_ratio);
	gate(out, M_MIRROR_POSE_GATE_SPREAD_TXY, fmax(out->spread_t_m[0], out->spread_t_m[1]), &opt.spread_txy_m);
	gate(out, M_MIRROR_POSE_GATE_SPREAD_TZ, out->spread_t_m[2], &opt.spread_tz_m);
	gate(out, M_MIRROR_POSE_GATE_SPREAD_FOCAL, out->spread_focal_rel, &opt.spread_focal_rel);
	gate(out, M_MIRROR_POSE_GATE_SPREAD_ANGLE,
	     fmax(out->spread_angle_deg[0], fmax(out->spread_angle_deg[1], out->spread_angle_deg[2])),
	     &opt.spread_angle_deg);
	gate(out, M_MIRROR_POSE_GATE_OUTLIERS, (double)out->outlier_count / accepted, &opt.outlier_fraction);
	gate(out, M_MIRROR_POSE_GATE_CORR_F_TZ, fabs(out->corr_f_tz), &opt.correlation);
	gate(out, M_MIRROR_POSE_GATE_CORR_F_DISTANCE, fabs(out->corr_f_distance), &opt.correlation);
	if (!out->freed_focal) {
		if (out->focal_source == M_MIRROR_POSE_FOCAL_PRIOR) {
			out->reject_flags |= M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED;
		} else {
			out->warn_flags |= M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED;
		}
	}
	out->reject_flags |= set_gates(&opt, &pb, out);
	// Refocus between the two distances: the far views' focal length against the near views'.
	out->focal_far_near_rel = NAN;
	{
		double rho = 0.0;
		if (focus_shift(&w, &pb, s, &rho)) {
			out->focal_far_near_rel = rho;
			gate(out, M_MIRROR_POSE_GATE_FOCUS, fabs(rho), &opt.focus_shift_rel);
		}
	}

	// Reported only.
	{
		const double tr = (s->c.r[0] + s->c.r[4] + s->c.r[8] - 1.0) * 0.5;
		out->rotation_from_identity_deg = acos(tr > 1.0 ? 1.0 : tr < -1.0 ? -1.0 : tr) / DEG;
		const double hx = 0.5 * in->display_width_m, hy = 0.5 * in->display_height_m;
		const double ax = fabs(s->c.t[0]) - hx, ay = fabs(s->c.t[1]) - hy;
		if (ax <= 0.0 && ay <= 0.0) {
			out->bezel_distance_m = fmin(-ax, -ay); // inside the active area
		} else {
			out->bezel_distance_m = hypot(fmax(ax, 0.0), fmax(ay, 0.0));
		}
		out->looks_built_in = out->rotation_from_identity_deg <= 3.0 && fabs(s->c.t[2]) < 0.010 &&
		                      out->bezel_distance_m <= 0.020 && in->display_width_m > 0.0;
	}

	if (out->reject_flags != 0) {
		out->status = M_MIRROR_POSE_REJECTED_QUALITY;
		char names[160] = {0};
		for (int b = 0; b < M_MIRROR_POSE_GATE_COUNT; b++) {
			if (out->reject_flags & (1u << b)) {
				const size_t len = strlen(names);
				snprintf(names + len, sizeof(names) - len, "%s%s", len ? ", " : "",
				         m_mirror_pose_gate_str(1u << b));
			}
		}
		snprintf(out->reason, sizeof(out->reason),
		         "solved, but the result does not pass: %s. Nothing to store.", names);
		if (out->reject_flags &
		    (M_MIRROR_POSE_GATE_VIEWS | M_MIRROR_POSE_GATE_TILT | M_MIRROR_POSE_GATE_DISTANCES)) {
			// The views left after the fit dropped some: say what to redo.
			set_reason(&pb, &opt, out);
		}
	} else {
		out->status = M_MIRROR_POSE_OK;
		ok = true;
	}

done:
	free(w.vp);
	free(w.A);
	free(w.M);
	free(w.g);
	free(w.delta);
	free(w.jloc);
	free(w.res);
	free(w.pp);
	free(w.pm);
	free(w.wgt);
	free(ld);
	return ok;
}

const char *
m_mirror_pose_status_str(enum m_mirror_pose_status status)
{
	switch (status) {
	case M_MIRROR_POSE_OK: return "ok";
	case M_MIRROR_POSE_ERROR_INVALID_INPUT: return "invalid_input";
	case M_MIRROR_POSE_ERROR_CONDITIONS: return "conditions";
	case M_MIRROR_POSE_ERROR_TOO_FEW_VIEWS: return "too_few_views";
	case M_MIRROR_POSE_ERROR_DEGENERATE: return "degenerate";
	case M_MIRROR_POSE_ERROR_NO_CONVERGENCE: return "no_convergence";
	case M_MIRROR_POSE_REJECTED_SET: return "rejected_set";
	case M_MIRROR_POSE_REJECTED_QUALITY: return "rejected_quality";
	}
	return "?";
}

const char *
m_mirror_pose_view_state_str(enum m_mirror_pose_view_state state)
{
	switch (state) {
	case M_MIRROR_POSE_VIEW_USED: return "used";
	case M_MIRROR_POSE_VIEW_REFUSED_MARKERS: return "refused_markers";
	case M_MIRROR_POSE_VIEW_REFUSED_COVERAGE: return "refused_coverage";
	case M_MIRROR_POSE_VIEW_REFUSED_DIRECT: return "refused_direct";
	case M_MIRROR_POSE_VIEW_REFUSED_REDUNDANT: return "refused_redundant";
	case M_MIRROR_POSE_VIEW_OUTLIER: return "outlier";
	}
	return "?";
}

const char *
m_mirror_pose_gate_str(uint32_t g)
{
	switch (g) {
	case M_MIRROR_POSE_GATE_VIEWS: return "views";
	case M_MIRROR_POSE_GATE_TILT: return "tilt";
	case M_MIRROR_POSE_GATE_DISTANCES: return "distances";
	case M_MIRROR_POSE_GATE_RMS: return "rms";
	case M_MIRROR_POSE_GATE_LEAVE_ONE_OUT: return "leave_one_out";
	case M_MIRROR_POSE_GATE_SPREAD_TXY: return "spread_txy";
	case M_MIRROR_POSE_GATE_SPREAD_TZ: return "spread_tz";
	case M_MIRROR_POSE_GATE_SPREAD_FOCAL: return "spread_focal";
	case M_MIRROR_POSE_GATE_SPREAD_ANGLE: return "spread_angle";
	case M_MIRROR_POSE_GATE_OUTLIERS: return "outliers";
	case M_MIRROR_POSE_GATE_CORR_F_TZ: return "corr_f_tz";
	case M_MIRROR_POSE_GATE_CORR_F_DISTANCE: return "corr_f_distance";
	case M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED: return "focal_unverified";
	case M_MIRROR_POSE_GATE_MIRROR: return "mirror";
	case M_MIRROR_POSE_GATE_FOCUS: return "focus";
	case M_MIRROR_POSE_GATE_FRAMING: return "framing";
	default: return "?";
	}
}
