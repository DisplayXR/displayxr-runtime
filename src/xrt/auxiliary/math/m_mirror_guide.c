// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Guided capture for the mirror pattern camera calibration.
 * @ingroup aux_math
 */

#include "math/m_mirror_guide.h"

#include <math.h>
#include <string.h>

#define DEG (3.14159265358979323846 / 180.0)
#define FRAME_NS 33333333.0
//! Pictures farther apart than this say nothing about motion.
#define MAX_GAP_NS 250000000

/*
 * Order of asking. Near first, then far: the far distance is judged against the near one.
 */

static const struct
{
	enum m_mirror_guide_want want;
	bool far;
} ORDER[] = {
    {M_MIRROR_GUIDE_WANT_SQUARE, false},
    {M_MIRROR_GUIDE_WANT_TOP, false},
    {M_MIRROR_GUIDE_WANT_LEFT, false},
    {M_MIRROR_GUIDE_WANT_RIGHT, false},
    {M_MIRROR_GUIDE_WANT_TOP_LEFT, false},
    {M_MIRROR_GUIDE_WANT_TOP_RIGHT, false},
    {M_MIRROR_GUIDE_WANT_TOP, true},
    {M_MIRROR_GUIDE_WANT_LEFT, true},
    {M_MIRROR_GUIDE_WANT_RIGHT, true},
    {M_MIRROR_GUIDE_WANT_TOP_LEFT, true},
    {M_MIRROR_GUIDE_WANT_TOP_RIGHT, true},
    {M_MIRROR_GUIDE_WANT_SQUARE, true},
    // Only when the set needs more: a camera above the screen sees little of it at these.
    {M_MIRROR_GUIDE_WANT_BOTTOM, false},
    {M_MIRROR_GUIDE_WANT_BOTTOM_LEFT, false},
    {M_MIRROR_GUIDE_WANT_BOTTOM_RIGHT, false},
    {M_MIRROR_GUIDE_WANT_BOTTOM, true},
};
#define ORDER_COUNT ((int)(sizeof(ORDER) / sizeof(ORDER[0])))

void
m_mirror_guide_config_init(struct m_mirror_guide_config *config,
                           const struct m_mirror_marker_layout *layout,
                           const int display_px[2],
                           const double display_m[2],
                           int image_width,
                           int image_height)
{
	memset(config, 0, sizeof(*config));
	config->image_width = image_width;
	config->image_height = image_height;
	config->marker_count = layout->count;
	const int size = M_MIRROR_MARKER_CELLS * layout->cell_px;
	for (int i = 0; i < layout->count; i++) {
		struct m_mirror_pose_marker *m = &config->pattern[i];
		m->id = i;
		for (int k = 0; k < 4; k++) {
			const int x = layout->origin[i][0] + (k == 1 || k == 2 ? size : 0);
			const int y = layout->origin[i][1] + (k >= 2 ? size : 0);
			m->corners_m[k][0] = (x - display_px[0] / 2.0) * display_m[0] / display_px[0];
			m->corners_m[k][1] = (display_px[1] / 2.0 - y) * display_m[1] / display_px[1];
		}
	}
	config->focal_px = image_width / (2.0 * tan(32.5 * DEG)); // 65 degrees across
	config->camera_m[1] = display_m[1] / 2.0 + 0.004;
	config->min_markers = 6;
	config->min_coverage = 0.17;
	config->min_cell_px = 6.0;
	config->max_motion_px = 1.2;
	// A lens is as soft at any stream size, but over more pixels in a larger picture.
	config->min_sharpness = image_width > 1280 ? 0.12 * 1280.0 / image_width : 0.12;
	config->max_bright = 250.0;
	config->window_ns = 400000000;
	config->repeat_deg = 6.0;
	config->repeat_distance = 0.18;
	config->target_views = 12;
	config->max_views = 24;
	config->per_distance = 8;
	config->near_m = 0.28;
	config->tilt_deg = 11.0;
	config->distance_ratio = 1.5;
	config->skip_ns = 15000000000;
}

void
m_mirror_guide_init(struct m_mirror_guide *g, const struct m_mirror_guide_config *config)
{
	memset(g, 0, sizeof(*g));
	g->config = *config;
	if (g->config.max_views > M_MIRROR_POSE_MAX_VIEWS) {
		g->config.max_views = M_MIRROR_POSE_MAX_VIEWS;
	}
}

/*
 * One view's mirror.
 */

//! Solve the 8 x 8 system in place (partial pivoting). False when singular.
static bool
solve8(double a[8][9])
{
	for (int c = 0; c < 8; c++) {
		int p = c;
		for (int r = c + 1; r < 8; r++) {
			p = fabs(a[r][c]) > fabs(a[p][c]) ? r : p;
		}
		if (!(fabs(a[p][c]) > 1e-12)) {
			return false;
		}
		for (int k = 0; k < 9 && p != c; k++) {
			const double t = a[p][k];
			a[p][k] = a[c][k];
			a[c][k] = t;
		}
		for (int r = 0; r < 8; r++) {
			if (r == c) {
				continue;
			}
			const double f = a[r][c] / a[c][c];
			for (int k = c; k < 9; k++) {
				a[r][k] -= f * a[c][k];
			}
		}
	}
	for (int r = 0; r < 8; r++) {
		a[r][8] /= a[r][r];
	}
	return true;
}

static double
dot3(const double a[3], const double b[3])
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static bool
normalize3(double a[3])
{
	const double l = sqrt(dot3(a, a));
	if (!(l > 1e-12)) {
		return false;
	}
	for (int k = 0; k < 3; k++) {
		a[k] /= l;
	}
	return true;
}

bool
m_mirror_guide_measure(const struct m_mirror_guide_config *config,
                       const struct m_mirror_marker_frame *frame,
                       double normal[3],
                       double *distance_m)
{
	if (frame->count < 1 || !(config->focal_px > 0.0)) {
		return false;
	}
	// The screen point (X, Y) is seen in the direction (h0 X + h1 Y + h2, h3 X + h4 Y + h5, h6 X + h7 Y + 1),
	// in the camera frame up to one scale (picture x and y run against the camera's +X and +Y).
	const double unit = 0.1; // metres; keeps the system well scaled
	double n[8][9] = {{0}};
	for (int i = 0; i < frame->count; i++) {
		const struct m_mirror_marker_detection *m = &frame->markers[i];
		if (m->id < 0 || m->id >= config->marker_count) {
			continue;
		}
		for (int k = 0; k < 4; k++) {
			const double X = config->pattern[m->id].corners_m[k][0] / unit;
			const double Y = config->pattern[m->id].corners_m[k][1] / unit;
			const double x = -(m->corners_px[k][0] - config->image_width / 2.0) / config->focal_px;
			const double y = -(m->corners_px[k][1] - config->image_height / 2.0) / config->focal_px;
			const double rows[2][9] = {{X, Y, 1, 0, 0, 0, -x * X, -x * Y, x},
			                           {0, 0, 0, X, Y, 1, -y * X, -y * Y, y}};
			for (int q = 0; q < 2; q++) {
				for (int r = 0; r < 8; r++) {
					for (int c = 0; c < 9; c++) {
						n[r][c] += rows[q][r] * rows[q][c];
					}
				}
			}
		}
	}
	if (!solve8(n)) {
		return false;
	}
	double a[3] = {n[0][8] / unit, n[3][8] / unit, n[6][8] / unit};
	double b[3] = {n[1][8] / unit, n[4][8] / unit, n[7][8] / unit};
	double t[3] = {n[2][8], n[5][8], 1.0};
	const double scale = 2.0 / (sqrt(dot3(a, a)) + sqrt(dot3(b, b)));
	if (!normalize3(a)) {
		return false;
	}
	const double ab = dot3(a, b);
	for (int k = 0; k < 3; k++) {
		b[k] -= ab * a[k];
		t[k] *= scale;
	}
	if (!normalize3(b)) {
		return false;
	}
	// The camera looks along the screen's normal (R = I, a built-in camera). The mirror turns that
	// normal e into e - 2 (n . e) n, and e's image is minus a x b because a mirror flips handedness.
	normal[0] = a[1] * b[2] - a[2] * b[1];
	normal[1] = a[2] * b[0] - a[0] * b[2];
	normal[2] = a[0] * b[1] - a[1] * b[0] + 1.0;
	if (!normalize3(normal) || normal[2] < 0.2) {
		return false;
	}
	// The screen's centre is at -T from the camera; its image is t.
	double c[3] = {-config->camera_m[0], -config->camera_m[1], 0.0};
	const double cn = dot3(c, normal);
	double d = 0.0;
	for (int k = 0; k < 3; k++) {
		d += 0.5 * normal[k] * (t[k] - (c[k] - 2.0 * cn * normal[k]));
	}
	*distance_m = d;
	return d > 0.01;
}

/*
 * The set.
 */

static double
angle_deg(const double a[3], const double b[3])
{
	const double c = dot3(a, b);
	return acos(c > 1.0 ? 1.0 : c < -1.0 ? -1.0 : c) / DEG;
}

static double
tilt_of(const double n[3])
{
	return atan2(hypot(n[0], n[1]), n[2]) / DEG;
}

//! Second nearest distance (one stray view must not set the scale); 0 without views.
static double
near_reference(const struct m_mirror_guide *g)
{
	double a = 1e9, b = 1e9;
	for (int i = 0; i < g->view_count; i++) {
		const double d = g->views[i].distance_m;
		if (d < a) {
			b = a;
			a = d;
		} else if (d < b) {
			b = d;
		}
	}
	return g->view_count == 0 ? 0.0 : g->view_count < 4 ? a : b;
}

static double
far_reference(const struct m_mirror_guide *g)
{
	double a = 0, b = 0;
	for (int i = 0; i < g->view_count; i++) {
		const double d = g->views[i].distance_m;
		if (d > a) {
			b = a;
			a = d;
		} else if (d > b) {
			b = d;
		}
	}
	return g->view_count < 4 ? a : b;
}

static bool
is_far(const struct m_mirror_guide *g, double distance_m)
{
	const double ref = near_reference(g);
	return ref > 0.0 && distance_m >= 0.97 * g->config.distance_ratio * ref;
}

static bool
tilt_matches(const struct m_mirror_guide_config *c, enum m_mirror_guide_want want, const double n[3])
{
	static const double dir[M_MIRROR_GUIDE_WANT_COUNT][2] = {
	    {0, 0}, {0, 1}, {-1, 0}, {1, 0}, {-1, 1}, {1, 1}, {0, -1}, {-1, -1}, {1, -1},
	};
	const double tilt = tilt_of(n);
	if (want == M_MIRROR_GUIDE_WANT_SQUARE) {
		return tilt < 5.0;
	}
	// With the bottom edge toward the screen the picture of the screen leaves a camera above it:
	// little is possible there, so little is asked.
	const double need = dir[want][1] < 0 ? 0.5 * c->tilt_deg : c->tilt_deg;
	if (tilt < need) {
		return false;
	}
	const double cosine =
	    (n[0] * dir[want][0] + n[1] * dir[want][1]) / (hypot(n[0], n[1]) * hypot(dir[want][0], dir[want][1]));
	return cosine > 0.88; // within 28 degrees: the eight directions do not overlap by much
}

static bool
matches(const struct m_mirror_guide *g, int order, const double n[3], double distance_m)
{
	const bool at = ORDER[order].far ? is_far(g, distance_m) : distance_m <= g->config.near_m;
	return at && tilt_matches(&g->config, ORDER[order].want, n);
}

static bool
view_was_asked_for(const struct m_mirror_guide *g, const struct m_mirror_guide_view *v)
{
	for (int i = 0; i < ORDER_COUNT; i++) {
		if (matches(g, i, v->normal, v->distance_m)) {
			return true;
		}
	}
	return false;
}

static bool
order_met(const struct m_mirror_guide *g, int order)
{
	for (int i = 0; i < g->view_count; i++) {
		if (matches(g, order, g->views[i].normal, g->views[i].distance_m)) {
			return true;
		}
	}
	return false;
}

static void
choose_want(struct m_mirror_guide *g, int64_t now_ns)
{
	const bool timeout = g->has_want && now_ns - g->want_since_ns > g->config.skip_ns;
	if (g->has_want && !timeout && !order_met(g, g->want_at)) {
		return;
	}
	// Go on from here; what was passed over comes round again at the end.
	const int from = timeout ? g->want_at + 1 : g->want_at;
	int at = -1;
	for (int i = 0; i < ORDER_COUNT && at < 0; i++) {
		const int k = (from + i) % ORDER_COUNT;
		if (!order_met(g, k)) {
			at = k;
		}
	}
	g->want_at = at < 0 ? (g->want_at + 1) % ORDER_COUNT : at;
	g->want_since_ns = now_ns;
	g->has_want = true;
}

static void
set_status(const struct m_mirror_guide *g, struct m_mirror_guide_status *s)
{
	s->accepted = g->view_count;
	s->target = g->config.target_views;
	s->tilted_views = 0;
	s->two_directions = false;
	for (int i = 0; i < g->view_count; i++) {
		const double *a = g->views[i].normal;
		if (tilt_of(a) < g->config.tilt_deg) {
			continue;
		}
		s->tilted_views++;
		for (int j = 0; j < i; j++) {
			const double *b = g->views[j].normal;
			if (tilt_of(b) >= g->config.tilt_deg &&
			    fabs(a[0] * b[1] - a[1] * b[0]) >= 0.5 * hypot(a[0], a[1]) * hypot(b[0], b[1])) {
				s->two_directions = true;
			}
		}
	}
	const double near_d = near_reference(g);
	s->set_distance_ratio = near_d > 0 ? far_reference(g) / near_d : 1.0;
	s->done = s->accepted >= s->target && s->tilted_views >= 3 && s->two_directions &&
	          s->set_distance_ratio >= 0.97 * g->config.distance_ratio;
	s->want = ORDER[g->want_at].want;
	s->want_far = ORDER[g->want_at].far;
	s->want_distance_m = s->want_far ? g->config.distance_ratio * (near_d > 0 ? near_d : 0.8 * g->config.near_m)
	                                 : 0.8 * g->config.near_m;
}

/*
 * One picture.
 */

static double
motion_between(const struct m_mirror_marker_frame *a, const struct m_mirror_marker_frame *b)
{
	double sum = 0;
	int n = 0;
	for (int i = 0; i < a->count; i++) {
		for (int j = 0; j < b->count; j++) {
			if (a->markers[i].id != b->markers[j].id) {
				continue;
			}
			for (int k = 0; k < 4; k++) {
				sum += hypot(a->markers[i].corners_px[k][0] - b->markers[j].corners_px[k][0],
				             a->markers[i].corners_px[k][1] - b->markers[j].corners_px[k][1]);
				n++;
			}
		}
	}
	return n < 12 ? -1.0 : sum / n;
}

static bool
covers(const struct m_mirror_guide_config *c, const struct m_mirror_marker_frame *f)
{
	double lo[2] = {1e9, 1e9}, hi[2] = {-1e9, -1e9};
	for (int i = 0; i < f->count; i++) {
		for (int k = 0; k < 4; k++) {
			for (int a = 0; a < 2; a++) {
				const double v = f->markers[i].corners_px[k][a];
				lo[a] = v < lo[a] ? v : lo[a];
				hi[a] = v > hi[a] ? v : hi[a];
			}
		}
	}
	return f->count >= c->min_markers && hi[0] - lo[0] >= c->min_coverage * c->image_width &&
	       hi[1] - lo[1] >= c->min_coverage * c->image_height;
}

static bool
repeats(const struct m_mirror_guide_config *c, const struct m_mirror_guide_view *a, const struct m_mirror_guide_view *b)
{
	const double lo = a->distance_m < b->distance_m ? a->distance_m : b->distance_m;
	return angle_deg(a->normal, b->normal) < c->repeat_deg &&
	       fabs(a->distance_m - b->distance_m) < c->repeat_distance * lo;
}

/*!
 * May this view join the set? A view somebody asked for takes the place of
 * chance views next to it: on the way to a big tilt people pass a small one.
 */
static bool
is_news(const struct m_mirror_guide *g, const struct m_mirror_guide_view *v, bool wanted)
{
	for (int i = 0; i < g->view_count; i++) {
		if (repeats(&g->config, v, &g->views[i]) && (!wanted || view_was_asked_for(g, &g->views[i]))) {
			return false;
		}
	}
	return true;
}

static void
take(struct m_mirror_guide *g)
{
	int n = 0;
	for (int i = 0; i < g->view_count; i++) {
		if (!repeats(&g->config, &g->best, &g->views[i])) {
			if (n != i) {
				g->views[n] = g->views[i];
			}
			n++;
		}
	}
	g->views[n++] = g->best;
	g->view_count = n;
	g->choosing = false;
}

static enum m_mirror_guide_state
judge(struct m_mirror_guide *g, const struct m_mirror_marker_frame *f, int64_t now_ns, struct m_mirror_guide_status *s)
{
	const struct m_mirror_guide_config *c = &g->config;
	const double px = c->image_width / 640.0;

	double motion = -1.0;
	if (g->has_last && now_ns > g->last_ns && now_ns - g->last_ns < MAX_GAP_NS) {
		motion = motion_between(f, &g->last);
		motion = motion < 0 ? motion : motion / px * (FRAME_NS / (double)(now_ns - g->last_ns));
	}
	g->last = *f;
	g->last_ns = now_ns;
	g->has_last = true;

	if (f->direct_count > 0) {
		return M_MIRROR_GUIDE_DIRECT;
	}
	if (f->duplicate_count > 0) {
		return M_MIRROR_GUIDE_DUPLICATE;
	}
	if (f->count == 0) {
		return M_MIRROR_GUIDE_NO_MARKERS;
	}
	double sharp = 1e9, cell = 1e9, bright = 0;
	for (int i = 0; i < f->count; i++) {
		const struct m_mirror_marker_detection *m = &f->markers[i];
		if (m->id >= c->marker_count) {
			return M_MIRROR_GUIDE_NO_MARKERS; // not our pattern
		}
		sharp = m->sharpness < sharp ? m->sharpness : sharp;
		cell = m->cell_px < cell ? m->cell_px : cell;
		bright = m->bright > bright ? m->bright : bright;
	}
	s->sharpness = sharp;
	s->cell_px = cell;
	s->motion_px = motion < 0 ? 0 : motion;
	struct m_mirror_guide_view v = {0};
	if (!covers(c, f) || !m_mirror_guide_measure(c, f, v.normal, &v.distance_m)) {
		return M_MIRROR_GUIDE_FEW_MARKERS;
	}
	s->measured = true;
	s->tilt_deg = tilt_of(v.normal);
	const double side = hypot(v.normal[0], v.normal[1]);
	s->toward[0] = side > 0 ? v.normal[0] / side : 0;
	s->toward[1] = side > 0 ? v.normal[1] / side : 0;
	s->distance_m = v.distance_m;

	if (bright > c->max_bright) {
		return M_MIRROR_GUIDE_TOO_BRIGHT;
	}
	const bool far_view = is_far(g, v.distance_m);
	if (cell < c->min_cell_px || (g->view_count == 0 && v.distance_m > c->near_m)) {
		return M_MIRROR_GUIDE_TOO_FAR;
	}
	if (motion < 0 || motion > c->max_motion_px) {
		return M_MIRROR_GUIDE_MOVING;
	}
	if (sharp < c->min_sharpness) {
		return M_MIRROR_GUIDE_BLURRED;
	}
	const bool wanted = matches(g, g->want_at, v.normal, v.distance_m);
	if (!is_news(g, &v, wanted)) {
		return M_MIRROR_GUIDE_REPEAT;
	}
	if (!wanted) {
		int near_count = 0;
		for (int i = 0; i < g->view_count; i++) {
			near_count += !is_far(g, g->views[i].distance_m);
		}
		if (g->view_count >= c->target_views || (!far_view && near_count >= c->per_distance)) {
			return M_MIRROR_GUIDE_UNWANTED;
		}
	}

	v.capture_ns = now_ns;
	v.score = sharp / (1.0 + motion / c->max_motion_px);
	v.view.marker_count = f->count;
	for (int i = 0; i < f->count; i++) {
		v.view.markers[i].marker = f->markers[i].id;
		memcpy(v.view.markers[i].corners_px, f->markers[i].corners_px, sizeof(f->markers[i].corners_px));
	}
	if (!g->choosing || !repeats(c, &v, &g->best)) {
		g->choosing = true;
		g->choosing_since_ns = now_ns;
		g->best = v;
	} else if (v.score > g->best.score) {
		g->best = v;
	}
	return M_MIRROR_GUIDE_HOLD;
}

void
m_mirror_guide_push(struct m_mirror_guide *g,
                    const struct m_mirror_marker_frame *frame,
                    int64_t capture_ns,
                    struct m_mirror_guide_status *out)
{
	memset(out, 0, sizeof(*out));
	choose_want(g, capture_ns);
	out->state = judge(g, frame, capture_ns, out);
	if (g->choosing) {
		const bool wanted = matches(g, g->want_at, g->best.normal, g->best.distance_m);
		const int64_t wait = wanted ? g->config.window_ns : 2 * g->config.window_ns;
		if (capture_ns - g->choosing_since_ns >= wait) {
			// The best one may have lost its place since: the request can have changed.
			if (is_news(g, &g->best, wanted) && g->view_count < g->config.max_views) {
				take(g);
				out->state = M_MIRROR_GUIDE_ACCEPTED;
				choose_want(g, capture_ns);
			}
			g->choosing = false;
		}
	}
	set_status(g, out);
}

void
m_mirror_guide_set_focal(struct m_mirror_guide *g, double focal_px)
{
	if (!(focal_px > 0.0) || !isfinite(focal_px)) {
		return;
	}
	g->config.focal_px = focal_px;
	g->choosing = false;
	for (int i = 0; i < g->view_count; i++) {
		struct m_mirror_guide_view *v = &g->views[i];
		struct m_mirror_marker_frame f = {0};
		f.count = v->view.marker_count;
		for (int m = 0; m < f.count; m++) {
			f.markers[m].id = v->view.markers[m].marker;
			memcpy(f.markers[m].corners_px, v->view.markers[m].corners_px, sizeof(f.markers[m].corners_px));
		}
		double n[3], d;
		if (m_mirror_guide_measure(&g->config, &f, n, &d)) {
			memcpy(v->normal, n, sizeof(n));
			v->distance_m = d;
		}
	}
}

bool
m_mirror_guide_extend(struct m_mirror_guide *g, int count)
{
	if (g->view_count >= g->config.max_views) {
		return false;
	}
	const int to = g->view_count + count;
	g->config.target_views = to > g->config.max_views ? g->config.max_views : to;
	return true;
}

void
m_mirror_guide_fill_views(const struct m_mirror_guide *g, struct m_mirror_pose_input *input)
{
	input->view_count = g->view_count;
	for (int i = 0; i < g->view_count; i++) {
		input->views[i] = g->views[i].view;
		input->views[i].index = i;
	}
}

const char *
m_mirror_guide_want_text(enum m_mirror_guide_want want)
{
	switch (want) {
	case M_MIRROR_GUIDE_WANT_SQUARE: return "Hold the mirror flat, facing the screen";
	case M_MIRROR_GUIDE_WANT_TOP: return "Tilt: top edge toward the screen";
	case M_MIRROR_GUIDE_WANT_LEFT: return "Tilt: left edge toward the screen";
	case M_MIRROR_GUIDE_WANT_RIGHT: return "Tilt: right edge toward the screen";
	case M_MIRROR_GUIDE_WANT_TOP_LEFT: return "Tilt: top left corner toward the screen";
	case M_MIRROR_GUIDE_WANT_TOP_RIGHT: return "Tilt: top right corner toward the screen";
	case M_MIRROR_GUIDE_WANT_BOTTOM: return "Tilt a little: bottom edge toward the screen";
	case M_MIRROR_GUIDE_WANT_BOTTOM_LEFT: return "Tilt a little: bottom left corner toward the screen";
	case M_MIRROR_GUIDE_WANT_BOTTOM_RIGHT: return "Tilt a little: bottom right corner toward the screen";
	default: return "";
	}
}

const char *
m_mirror_guide_state_text(enum m_mirror_guide_state state)
{
	switch (state) {
	case M_MIRROR_GUIDE_NO_MARKERS: return "The camera does not see this screen in the mirror yet";
	case M_MIRROR_GUIDE_DIRECT: return "Squares seen without a mirror: remove other screens or prints";
	case M_MIRROR_GUIDE_DUPLICATE: return "The screen shows up twice: use one mirror only";
	case M_MIRROR_GUIDE_FEW_MARKERS: return "Too few squares in view: turn the mirror toward the camera";
	case M_MIRROR_GUIDE_TOO_BRIGHT: return "The squares are too bright for the camera";
	case M_MIRROR_GUIDE_TOO_FAR: return "Too far away: bring the mirror closer";
	case M_MIRROR_GUIDE_MOVING: return "Hold still";
	case M_MIRROR_GUIDE_BLURRED: return "Not sharp: hold still, or clean the mirror";
	case M_MIRROR_GUIDE_REPEAT: return "Already have this one: tilt more";
	case M_MIRROR_GUIDE_UNWANTED: return "Enough like this: follow the line above";
	case M_MIRROR_GUIDE_HOLD: return "Good, hold still";
	case M_MIRROR_GUIDE_ACCEPTED: return "Got it";
	default: return "";
	}
}
