// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Rendered camera pictures of the calibration pattern in a mirror.
 */

#include "mirror_render.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RAD (3.14159265358979323846 / 180.0)
#define OFF_SCREEN 1e6f

//! Samples per pixel and direction.
#define SUB 3

void
mirror_render_rotation(double pitch_deg, double yaw_deg, double roll_deg, double r[9])
{
	const double cp = cos(pitch_deg * RAD), sp = sin(pitch_deg * RAD);
	const double cy = cos(yaw_deg * RAD), sy = sin(yaw_deg * RAD);
	const double cr = cos(roll_deg * RAD), sr = sin(roll_deg * RAD);
	const double m[9] = {cr * cy,
	                     cr * sy * sp - sr * cp,
	                     cr * sy * cp + sr * sp,
	                     sr * cy,
	                     sr * sy * sp + cr * cp,
	                     sr * sy * cp - cr * sp,
	                     -sy,
	                     cy * sp,
	                     cy * cp};
	memcpy(r, m, sizeof(m));
}

void
mirror_render_scene_init(struct mirror_render_scene *s)
{
	memset(s, 0, sizeof(*s));
	s->width = 1280;
	s->height = 720;
	s->fx = 985.0;
	s->fy = 985.0;
	s->cx = 640.0;
	s->cy = 360.0;
	s->t_m[1] = 0.103;
	mirror_render_rotation(0, 0, 0, s->r);
	s->n[2] = 1.0;
	s->d_m = 0.25;
	s->glass_m = 0.003;
	s->glass_index = 1.52;
	s->screen_px[0] = 2560;
	s->screen_px[1] = 1600;
	s->screen_m[0] = 0.3016;
	s->screen_m[1] = 0.1885;
	s->marker_level = 0.22;
	s->black_level = 0.002;
	s->room_level = 0.05;
	s->blur_px = 0.7;
	s->noise = 1.5;
	s->seed = 1;
	s->cover_level = 0.12;
}

static void
turned_normal(double ax_deg, double ay_deg, double n[3])
{
	const double sx = sin(ax_deg * RAD), cx = cos(ax_deg * RAD);
	const double sy = sin(ay_deg * RAD), cy = cos(ay_deg * RAD);
	n[0] = sy * cx;
	n[1] = -sx;
	n[2] = cy * cx;
}

void
mirror_render_set_mirror(struct mirror_render_scene *s, double ax_deg, double ay_deg, double distance_m)
{
	turned_normal(ax_deg, ay_deg, s->n);
	s->d_m = s->n[2] * distance_m;
}

static double
dot(const double a[3], const double b[3])
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

//! Snell at a surface with unit normal m on the ray's own side (dot(i, m) < 0),
//! eta = index before / after.
static void
refract(double i[3], const double m[3], double eta)
{
	const double c = -dot(i, m);
	const double q = sqrt(1.0 - eta * eta * (1.0 - c * c));
	for (int k = 0; k < 3; k++) {
		i[k] = eta * i[k] + (eta * c - q) * m[k];
	}
}

//! Undo the lens: distorted plane coordinates -> straight ones.
static void
undistort(const struct mirror_render_scene *s, double xd, double yd, double *x, double *y)
{
	double a = xd, b = yd;
	for (int i = 0; i < 40; i++) {
		const double r2 = a * a + b * b;
		const double rad = 1 + r2 * (s->k[0] + r2 * (s->k[1] + r2 * s->k[2]));
		const double dx = 2 * s->p[0] * a * b + s->p[1] * (r2 + 2 * a * a);
		const double dy = s->p[0] * (r2 + 2 * b * b) + 2 * s->p[1] * a * b;
		const double na = (xd - dx) / rad, nb = (yd - dy) / rad;
		const bool settled = fabs(na - a) + fabs(nb - b) < 1e-11;
		a = na;
		b = nb;
		if (settled) {
			break;
		}
	}
	*x = a;
	*y = b;
}

//! The screen point (display pixels) the camera sees at (u, v). False when the
//! ray misses.
static bool
screen_at(const struct mirror_render_scene *s, double u, double v, double *px, double *py)
{
	double x, y;
	undistort(s, (u - s->cx) / s->fx, (v - s->cy) / s->fy, &x, &y);
	double i[3] = {-x, -y, 1.0}, o[3] = {0, 0, 0};
	const double len = sqrt(dot(i, i));
	for (int k = 0; k < 3; k++) {
		i[k] /= len;
	}
	if (!s->no_mirror) {
		double n[3] = {s->n[0], s->n[1], s->n[2]};
		if (s->turn_dps[0] != 0 || s->turn_dps[1] != 0) {
			// Small turns about the camera's x and y axes since the middle row.
			const double dt = (v - s->height / 2.0) * s->line_s;
			const double ax = s->turn_dps[0] * RAD * dt, ay = s->turn_dps[1] * RAD * dt;
			const double m[3] = {n[0] + ay * n[2], n[1] - ax * n[2], n[2] + ax * n[1] - ay * n[0]};
			const double l = sqrt(dot(m, m));
			for (int k = 0; k < 3; k++) {
				n[k] = m[k] / l;
			}
		}
		const double c = dot(i, n);
		if (c <= 0.05) {
			return false;
		}
		double a = s->d_m / c;
		for (int k = 0; k < 3; k++) {
			o[k] = i[k] * a;
		}
		if (s->half_m[0] > 0 &&
		    (fabs(o[0] - s->centre_m[0]) > s->half_m[0] || fabs(o[1] - s->centre_m[1]) > s->half_m[1])) {
			return false;
		}
		const double back[3] = {-n[0], -n[1], -n[2]};
		if (s->glass_m > 0) {
			refract(i, back, 1.0 / s->glass_index);
			a = s->glass_m / dot(i, n);
			for (int k = 0; k < 3; k++) {
				o[k] += i[k] * a;
			}
		}
		a = 2.0 * dot(i, n);
		for (int k = 0; k < 3; k++) {
			i[k] -= a * n[k];
		}
		if (s->glass_m > 0) {
			a = s->glass_m / -dot(i, n);
			for (int k = 0; k < 3; k++) {
				o[k] += i[k] * a;
			}
			refract(i, n, s->glass_index);
		}
	}
	// Into the display frame, then to z = 0.
	double p[3], q[3];
	for (int k = 0; k < 3; k++) {
		p[k] = s->t_m[k] + dot(&s->r[3 * k], o);
		q[k] = dot(&s->r[3 * k], i);
	}
	// The front of the screen only: the ray has to go toward -z.
	if (q[2] > -1e-6) {
		return false;
	}
	const double a = -p[2] / q[2];
	*px = (p[0] + a * q[0]) * s->screen_px[0] / s->screen_m[0] + s->screen_px[0] / 2.0;
	*py = s->screen_px[1] / 2.0 - (p[1] + a * q[1]) * s->screen_px[1] / s->screen_m[1];
	return true;
}

static double
screen_light(const struct mirror_render_scene *s, double px, double py)
{
	if (px < 0 || py < 0 || px >= s->screen_px[0] || py >= s->screen_px[1]) {
		return s->room_level;
	}
	const struct m_mirror_marker_layout *l = s->layout;
	const int c = (int)(px * l->cols / s->screen_px[0]);
	// The markers' rows may leave room for text: look at every row of the column
	// nearest in x.
	for (int cc = c > 0 ? c - 1 : 0; cc <= c + 1 && cc < l->cols; cc++) {
		for (int r = 0; r < l->rows; r++) {
			const int id = r * l->cols + cc;
			const double x = px - l->origin[id][0], y = py - l->origin[id][1];
			if (x >= 0 && y >= 0 && x < 6.0 * l->cell_px && y < 6.0 * l->cell_px) {
				return m_mirror_marker_cell(id, (int)(y / l->cell_px), (int)(x / l->cell_px))
				           ? s->marker_level
				           : s->black_level;
			}
		}
	}
	return s->black_level;
}

/*!
 * Does one light fill the whole pixel? @p a and @p b are the screen points of
 * its upper and lower two corners. The box around them is smaller than a cell
 * and lies along the cells, so it touches at most four of them, one per box
 * corner.
 */
static bool
even_light(const struct mirror_render_scene *s, const float *a, const float *b, double *light)
{
	const double x0 = fmin(fmin(a[0], a[2]), fmin(b[0], b[2])), x1 = fmax(fmax(a[0], a[2]), fmax(b[0], b[2]));
	const double y0 = fmin(fmin(a[1], a[3]), fmin(b[1], b[3])), y1 = fmax(fmax(a[1], a[3]), fmax(b[1], b[3]));
	if (x1 - x0 >= s->layout->cell_px || y1 - y0 >= s->layout->cell_px) {
		return false;
	}
	const double v = screen_light(s, x0, y0);
	if (screen_light(s, x1, y0) != v || screen_light(s, x0, y1) != v || screen_light(s, x1, y1) != v) {
		return false;
	}
	*light = v;
	return true;
}

static double
tone(double v)
{
	v = v < 0 ? 0 : v > 1 ? 1 : v;
	return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

static uint32_t
next_random(uint32_t *state)
{
	uint32_t x = *state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	return *state = x;
}

//! Close enough to a normal distribution: twelve even ones added up.
static double
gauss(uint32_t *state)
{
	double s = -6.0;
	for (int i = 0; i < 6; i++) {
		const uint32_t r = next_random(state);
		s += (r & 0xffff) / 65535.0 + (r >> 16) / 65535.0;
	}
	return s;
}

static void
blur_line(const float *in, float *out, int n, int step, const double *w, int reach)
{
	for (int i = 0; i < n; i++) {
		double s = 0;
		for (int k = -reach; k <= reach; k++) {
			const int j = i + k < 0 ? 0 : i + k >= n ? n - 1 : i + k;
			s += w[k + reach] * in[(size_t)j * step];
		}
		out[i] = (float)s;
	}
}

static bool
blur(float *im, int w, int h, double sigma)
{
	enum
	{
		REACH = 24
	};
	double k[2 * REACH + 1], sum = 0;
	int reach = (int)ceil(3.5 * sigma);
	reach = reach > REACH ? REACH : reach;
	for (int i = -reach; i <= reach; i++) {
		k[i + reach] = exp(-0.5 * i * i / (sigma * sigma));
		sum += k[i + reach];
	}
	for (int i = 0; i <= 2 * reach; i++) {
		k[i] /= sum;
	}
	float *line = malloc(sizeof(float) * (size_t)(w > h ? w : h));
	if (line == NULL) {
		return false;
	}
	for (int y = 0; y < h; y++) {
		blur_line(im + (size_t)y * w, line, w, 1, k, reach);
		memcpy(im + (size_t)y * w, line, sizeof(float) * (size_t)w);
	}
	for (int x = 0; x < w; x++) {
		blur_line(im + x, line, h, w, k, reach);
		for (int y = 0; y < h; y++) {
			im[(size_t)y * w + x] = line[y];
		}
	}
	free(line);
	return true;
}

bool
mirror_render(const struct mirror_render_scene *s, uint8_t *out)
{
	const int w = s->width, h = s->height;
	// One ray per pixel corner; in between the screen point moves evenly.
	float *at = malloc(sizeof(float) * 2 * (size_t)(w + 1) * (h + 1));
	float *im = malloc(sizeof(float) * (size_t)w * h);
	if (at == NULL || im == NULL) {
		free(at);
		free(im);
		return false;
	}
	for (int y = 0; y <= h; y++) {
		for (int x = 0; x <= w; x++) {
			double px, py;
			float *a = at + 2 * ((size_t)y * (w + 1) + x);
			if (screen_at(s, x, y, &px, &py) && fabs(px) < 1e5 && fabs(py) < 1e5) {
				a[0] = (float)px;
				a[1] = (float)py;
			} else {
				a[0] = a[1] = OFF_SCREEN;
			}
		}
	}
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			const float *a = at + 2 * ((size_t)y * (w + 1) + x), *b = a + 2 * (w + 1);
			double sum = 0;
			if (a[0] == OFF_SCREEN || a[2] == OFF_SCREEN || b[0] == OFF_SCREEN || b[2] == OFF_SCREEN) {
				sum = s->room_level;
			} else if (!even_light(s, a, b, &sum)) {
				for (int j = 0; j < SUB; j++) {
					const double fy = (j + 0.5) / SUB;
					for (int i = 0; i < SUB; i++) {
						const double fx = (i + 0.5) / SUB;
						const double px = (1 - fy) * ((1 - fx) * a[0] + fx * a[2]) +
						                  fy * ((1 - fx) * b[0] + fx * b[2]);
						const double py = (1 - fy) * ((1 - fx) * a[1] + fx * a[3]) +
						                  fy * ((1 - fx) * b[1] + fx * b[3]);
						sum += screen_light(s, px, py) / (SUB * SUB);
					}
				}
			}
			for (int k = 0; k < s->cover_count; k++) {
				const double *c = s->cover[k];
				if (x >= c[0] && y >= c[1] && x < c[2] && y < c[3]) {
					sum = s->cover_level;
				}
			}
			im[(size_t)y * w + x] = (float)sum;
		}
	}
	free(at);
	if (s->blur_px > 0.05 && !blur(im, w, h, s->blur_px)) {
		free(im);
		return false;
	}
	double curve[4097];
	for (int i = 0; i <= 4096; i++) {
		curve[i] = tone(i / 4096.0);
	}
	uint32_t rnd = s->seed * 2654435761u + 1u;
	rnd = rnd == 0 ? 1 : rnd;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			double v = im[(size_t)y * w + x];
			v *= 1.0 - s->shade[0] * x / w - s->shade[1] * y / h;
			v = v < 0 ? 0 : v > 1 ? 1 : v;
			if (!s->linear_output) {
				const int i = v < 1 ? (int)(v * 4096) : 4095;
				v = curve[i] + (v * 4096 - i) * (curve[i + 1] - curve[i]);
			}
			v *= 255.0;
			if (s->noise > 0) {
				v += s->noise * gauss(&rnd);
			}
			out[(size_t)y * w + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5);
		}
	}
	free(im);
	return true;
}

bool
mirror_render_locate(const struct mirror_render_scene *s, double px, double py, double uv[2])
{
	// Newton from the nearest of a coarse grid of rays.
	double best = 1e30, u = 0, v = 0;
	for (int j = 0; j <= 18; j++) {
		for (int i = 0; i <= 32; i++) {
			double x, y;
			const double a = s->width * i / 32.0, b = s->height * j / 18.0;
			struct mirror_render_scene wide = *s;
			wide.half_m[0] = 0;
			if (screen_at(&wide, a, b, &x, &y) && hypot(x - px, y - py) < best) {
				best = hypot(x - px, y - py);
				u = a;
				v = b;
			}
		}
	}
	struct mirror_render_scene wide = *s;
	wide.half_m[0] = 0;
	for (int it = 0; it < 20; it++) {
		double x, y, xu, yu, xv, yv;
		const double e = 1e-3;
		if (!screen_at(&wide, u, v, &x, &y) || !screen_at(&wide, u + e, v, &xu, &yu) ||
		    !screen_at(&wide, u, v + e, &xv, &yv)) {
			return false;
		}
		const double a = (xu - x) / e, b = (xv - x) / e, c = (yu - y) / e, d = (yv - y) / e;
		const double det = a * d - b * c;
		if (fabs(det) < 1e-12) {
			return false;
		}
		const double du = (d * (px - x) - b * (py - y)) / det, dv = (a * (py - y) - c * (px - x)) / det;
		u += du;
		v += dv;
		if (fabs(du) + fabs(dv) < 1e-7) {
			break;
		}
	}
	uv[0] = u;
	uv[1] = v;
	double x, y;
	return u >= 0 && v >= 0 && u < s->width && v < s->height && screen_at(s, u, v, &x, &y) &&
	       hypot(x - px, y - py) < 0.01;
}

/*
 * The person.
 */

void
mirror_render_person_init(struct mirror_render_person *p)
{
	memset(p, 0, sizeof(*p));
	p->turn_deg[0] = 6.0;
	p->turn_deg[1] = -4.0;
	p->distance_m = 0.26;
	p->asked = -1;
	p->tremor_deg = 0.08;
}

static double
approach(double from, double to, double most)
{
	const double d = to - from;
	return fabs(d) <= most ? to : from + (d > 0 ? most : -most);
}

void
mirror_render_person_step(struct mirror_render_person *p,
                          const struct m_mirror_guide_status *status,
                          double dt_s,
                          struct mirror_render_scene *scene)
{
	// Which way each request leans: x = right edge nearer the screen, y = top
	// edge nearer.
	static const double lean[M_MIRROR_GUIDE_WANT_COUNT][2] = {
	    {0, 0}, {0, 1}, {-1, 0}, {1, 0}, {-0.71, 0.71}, {0.71, 0.71}, {0, -0.55}, {-0.4, -0.4}, {0.4, -0.4},
	};
	p->time_s += dt_s;
	if (status != NULL) {
		const int asked = (int)status->want + (status->want_far ? 100 : 0);
		if (asked != p->asked) {
			p->asked = asked;
			p->asked_since_s = p->time_s;
		}
		// Two thirds of the tilt at first, more when the screen keeps asking.
		const double waited = p->time_s - p->asked_since_s;
		const double tilt = waited < 1.5 ? 9.0 : 13.5;
		const double far_m = status->want_distance_m * 1.04;
		p->turn_deg[0] = approach(p->turn_deg[0], -tilt * lean[status->want][1], 30.0 * dt_s);
		p->turn_deg[1] = approach(p->turn_deg[1], tilt * lean[status->want][0], 30.0 * dt_s);
		p->distance_m = approach(p->distance_m, far_m, 0.15 * dt_s);
	}
	const double w = 6.283185307179586 * p->time_s;
	const double shown[2] = {
	    p->turn_deg[0] + p->tremor_deg * (sin(4.3 * w) + sin(7.9 * w + 1) + sin(11.1 * w + 2)) / 3,
	    p->turn_deg[1] + p->tremor_deg * (cos(4.7 * w) + cos(8.3 * w + 1) + cos(10.3 * w + 2)) / 3,
	};
	mirror_render_set_mirror(scene, shown[0], shown[1], p->distance_m);
	for (int k = 0; k < 2; k++) {
		scene->turn_dps[k] = p->placed ? (shown[k] - p->shown_deg[k]) / dt_s : 0.0;
		p->shown_deg[k] = shown[k];
	}
	p->placed = true;
}
