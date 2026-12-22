// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Marker set and detector of the mirror pattern camera calibration.
 *
 * Steps: a local threshold from the darkest and brightest pixel around;
 * connected bright regions, as runs per row; the convex outline of each region
 * and the four-sided figure that fills it; a cheap look at the border and the
 * quiet zone; then, for what is left, the exact step: a line through many
 * sub-pixel edge points per side, the correction of the bright border's
 * apparent growth, and the code.
 *
 * @ingroup aux_math
 */

#include "math/m_mirror_marker.h"
#include "math/m_mirror_marker_table.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CELLS M_MIRROR_MARKER_CELLS
#define DATA M_MIRROR_MARKER_DATA_CELLS

//! Shortest side of a region worth a look, pixels (a marker of 3-pixel cells).
#define MIN_SIDE_PX 18.0
//! Smallest black-to-bright step around a pixel for the threshold to mean anything.
#define MIN_CONTRAST 16
//! The same, as the light the exact step works with (0 .. 255 too, but even in light).
#define MIN_LIGHT_STEP 2.0
//! Edge samples per side.
#define MAX_EDGE_SAMPLES 48

_Static_assert(sizeof(m_mirror_marker_codes) / sizeof(m_mirror_marker_codes[0]) == M_MIRROR_MARKER_COUNT,
               "the generated table and M_MIRROR_MARKER_COUNT disagree");

//! One horizontal stretch of bright pixels.
struct run
{
	uint16_t x0, x1; //!< First pixel, last pixel + 1
	uint16_t y;
	uint32_t parent;
	uint32_t next; //!< Next run of the same region, downward; UINT32_MAX = last
	uint32_t tail; //!< At a root: the region's last run so far
};

struct vec2
{
	double x, y;
};

struct m_mirror_marker_detector
{
	int max_w, max_h;
	uint8_t *smooth;    //!< max_w * max_h
	uint8_t *tile_lo;   //!< Per tile
	uint8_t *tile_hi;   //!< Per tile
	uint8_t *tile_th;   //!< Per tile: threshold, 255 = nothing here
	struct run *runs;   //!< The most a picture can have
	size_t max_runs;    //!< "
	struct vec2 *left;  //!< Outline points, max_h + 2
	struct vec2 *right; //!< "
	struct vec2 *hull;  //!< 2 * (max_h + 2)
	size_t max_tiles;   //!< "
	double light[256];  //!< Level -> light, both 0 .. 255
};

//! The picture being read.
struct image
{
	const uint8_t *px;
	int w, h, stride;
	const double *light;
};

/*
 * Marker set and layout.
 */

bool
m_mirror_marker_cell(int id, int row, int col)
{
	if (id < 0 || id >= M_MIRROR_MARKER_COUNT || row < 0 || row >= CELLS || col < 0 || col >= CELLS) {
		return false;
	}
	if (row == 0 || row == CELLS - 1 || col == 0 || col == CELLS - 1) {
		return true;
	}
	return (m_mirror_marker_codes[id] >> (15 - ((row - 1) * DATA + (col - 1)))) & 1;
}

bool
m_mirror_marker_layout_make(int x, int y, int w, int h, int min_count, struct m_mirror_marker_layout *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	const int pitch = CELLS + 2;
	for (int rows = 1; rows <= M_MIRROR_MARKER_COUNT && w > 0 && h > 0; rows++) {
		int cell = h / (rows * pitch);
		int cols = cell > 0 ? w / (cell * pitch) : 0;
		if (cols * rows < min_count && cols < rows) {
			// A tall, narrow area: let the width set the size.
			cols = rows;
			cell = w / (cols * pitch);
		}
		if (cell < 1) {
			return false;
		}
		if (rows * cols > M_MIRROR_MARKER_COUNT) {
			cols = M_MIRROR_MARKER_COUNT / rows;
		}
		if (cols * rows < min_count) {
			continue;
		}
		out->cell_px = cell;
		out->rows = rows;
		out->cols = cols;
		out->count = rows * cols;
		// Spread over the area: the spare width and height go between the markers.
		const int size = CELLS * cell;
		for (int r = 0; r < rows; r++) {
			for (int c = 0; c < cols; c++) {
				out->origin[r * cols + c][0] = x + (w * (2 * c + 1)) / (2 * cols) - size / 2;
				out->origin[r * cols + c][1] = y + (h * (2 * r + 1)) / (2 * rows) - size / 2;
			}
		}
		return true;
	}
	return false;
}

/*
 * Life cycle.
 */

#define TILE_MIN 4

struct m_mirror_marker_detector *
m_mirror_marker_detector_create(int max_width, int max_height)
{
	if (max_width < 16 || max_height < 16 || max_width > M_MIRROR_MARKER_MAX_SIDE ||
	    max_height > M_MIRROR_MARKER_MAX_SIDE) {
		return NULL;
	}
	struct m_mirror_marker_detector *d = calloc(1, sizeof(*d));
	if (d == NULL) {
		return NULL;
	}
	const size_t w = (size_t)max_width, h = (size_t)max_height;
	d->max_w = max_width;
	d->max_h = max_height;
	// Blur adds up light, and the camera then bends the levels. Undoing the standard video curve puts
	// the half level back on the edge; what a camera does differently is measured (bright_growth).
	for (int i = 0; i < 256; i++) {
		const double v = i / 255.0;
		d->light[i] = 255.0 * (v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4));
	}
	d->max_runs = ((w + 1) / 2) * h;
	d->max_tiles = (w / TILE_MIN + 1) * (h / TILE_MIN + 1);
	d->smooth = malloc(w * h);
	d->tile_lo = malloc(d->max_tiles);
	d->tile_hi = malloc(d->max_tiles);
	d->tile_th = malloc(d->max_tiles);
	d->runs = malloc(d->max_runs * sizeof(*d->runs));
	d->left = malloc((h + 2) * sizeof(*d->left));
	d->right = malloc((h + 2) * sizeof(*d->right));
	d->hull = malloc(2 * (h + 2) * sizeof(*d->hull));
	if (d->smooth == NULL || d->tile_lo == NULL || d->tile_hi == NULL || d->tile_th == NULL || d->runs == NULL ||
	    d->left == NULL || d->right == NULL || d->hull == NULL) {
		m_mirror_marker_detector_destroy(&d);
		return NULL;
	}
	return d;
}

void
m_mirror_marker_detector_destroy(struct m_mirror_marker_detector **det)
{
	if (det == NULL || *det == NULL) {
		return;
	}
	struct m_mirror_marker_detector *d = *det;
	free(d->smooth);
	free(d->tile_lo);
	free(d->tile_hi);
	free(d->tile_th);
	free(d->runs);
	free(d->left);
	free(d->right);
	free(d->hull);
	free(d);
	*det = NULL;
}

/*
 * Bright regions.
 */

//! 3 x 3 binomial, for the threshold only (the exact step reads the picture itself).
static void
smooth3(const struct image *im, uint8_t *out)
{
	for (int y = 0; y < im->h; y++) {
		const uint8_t *a = im->px + (size_t)(y > 0 ? y - 1 : y) * im->stride;
		const uint8_t *b = im->px + (size_t)y * im->stride;
		const uint8_t *c = im->px + (size_t)(y + 1 < im->h ? y + 1 : y) * im->stride;
		uint8_t *o = out + (size_t)y * im->w;
		for (int x = 0; x < im->w; x++) {
			const int l = x > 0 ? x - 1 : x, r = x + 1 < im->w ? x + 1 : x;
			const int s =
			    (a[l] + 2 * a[x] + a[r]) + 2 * (b[l] + 2 * b[x] + b[r]) + (c[l] + 2 * c[x] + c[r]);
			o[x] = (uint8_t)((s + 8) >> 4);
		}
	}
}

static uint32_t
find_root(struct run *runs, uint32_t i)
{
	while (runs[i].parent != i) {
		runs[i].parent = runs[runs[i].parent].parent;
		i = runs[i].parent;
	}
	return i;
}

//! Thresholds the picture and links its bright runs into regions. Returns the number of runs.
static uint32_t
find_regions(struct m_mirror_marker_detector *d, const struct image *im)
{
	const int w = im->w, h = im->h;
	smooth3(im, d->smooth);

	// The window (three tiles) spans more than two cells of any marker that matters, so it always
	// holds both levels where there is a marker.
	int tile = (w > h ? w : h) / 80;
	if (tile < TILE_MIN) {
		tile = TILE_MIN;
	}
	const int tw = (w + tile - 1) / tile, th = (h + tile - 1) / tile;
	memset(d->tile_lo, 255, (size_t)tw * th);
	memset(d->tile_hi, 0, (size_t)tw * th);
	for (int y = 0; y < h; y++) {
		const uint8_t *s = d->smooth + (size_t)y * w;
		uint8_t *lo = d->tile_lo + (size_t)(y / tile) * tw;
		uint8_t *hi = d->tile_hi + (size_t)(y / tile) * tw;
		for (int x = 0, t = 0, k = 0; x < w; x++) {
			if (s[x] < lo[t]) {
				lo[t] = s[x];
			}
			if (s[x] > hi[t]) {
				hi[t] = s[x];
			}
			if (++k == tile) {
				k = 0;
				t++;
			}
		}
	}
	for (int ty = 0; ty < th; ty++) {
		for (int tx = 0; tx < tw; tx++) {
			int lo = 255, hi = 0;
			for (int j = ty > 0 ? ty - 1 : 0; j <= ty + 1 && j < th; j++) {
				for (int i = tx > 0 ? tx - 1 : 0; i <= tx + 1 && i < tw; i++) {
					const int at = j * tw + i;
					lo = d->tile_lo[at] < lo ? d->tile_lo[at] : lo;
					hi = d->tile_hi[at] > hi ? d->tile_hi[at] : hi;
				}
			}
			d->tile_th[ty * tw + tx] = (hi - lo < MIN_CONTRAST) ? 255 : (uint8_t)((lo + hi + 1) / 2);
		}
	}

	uint32_t n = 0, prev_first = 0, prev_end = 0;
	for (int y = 0; y < h; y++) {
		const uint8_t *s = d->smooth + (size_t)y * w;
		const uint8_t *t = d->tile_th + (size_t)(y / tile) * tw;
		const uint32_t first = n;
		int start = -1;
		for (int x = 0, ti = 0, k = 0; x < w; x++) {
			const bool on = s[x] > t[ti];
			if (on && start < 0) {
				start = x;
			}
			if (start >= 0 && (!on || x + 1 == w)) {
				d->runs[n] = (struct run){
				    (uint16_t)start, (uint16_t)(on ? x + 1 : x), (uint16_t)y, n, UINT32_MAX, n};
				n++;
				start = -1;
			}
			if (++k == tile) {
				k = 0;
				ti++;
			}
		}
		// Join with the row above (side by side counts, corner to corner does not).
		uint32_t p = prev_first;
		for (uint32_t i = first; i < n; i++) {
			while (p < prev_end && d->runs[p].x1 <= d->runs[i].x0) {
				p++;
			}
			for (uint32_t q = p; q < prev_end && d->runs[q].x0 < d->runs[i].x1; q++) {
				const uint32_t a = find_root(d->runs, q), b = find_root(d->runs, i);
				if (a != b) {
					// The smaller index is the root: it is the region's first run in reading order.
					d->runs[a > b ? a : b].parent = a > b ? b : a;
				}
			}
		}
		prev_first = first;
		prev_end = n;
	}
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t r = find_root(d->runs, i);
		if (r != i) {
			d->runs[d->runs[r].tail].next = i;
			d->runs[r].tail = i;
		}
	}
	return n;
}

/*
 * Region -> four-sided figure.
 */

static double
cross3(struct vec2 a, struct vec2 b, struct vec2 c)
{
	return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

static double
dist(struct vec2 a, struct vec2 b)
{
	return hypot(b.x - a.x, b.y - a.y);
}

//! Hull chain of points sorted by y, in place. sign +1 keeps the right side, -1 the left. Returns the count.
static int
chain(struct vec2 *p, int n, double sign)
{
	int m = 0;
	for (int i = 0; i < n; i++) {
		while (m >= 2 && sign * cross3(p[m - 2], p[m - 1], p[i]) <= 0.0) {
			m--;
		}
		p[m++] = p[i];
	}
	return m;
}

/*!
 * The four-sided figure that fills a region, corners clockwise as seen in the
 * picture. False when the region is not one (too small, cut by the picture's
 * edge, hollowed, not four-sided).
 */
static bool
region_quad(struct m_mirror_marker_detector *d, const struct image *im, uint32_t root, struct vec2 q[4])
{
	int nl = 0, x_lo = im->w, x_hi = 0, y_last = -1;
	double area = 0.0;
	const int y0 = d->runs[root].y;
	const int y_end = d->runs[d->runs[root].tail].y + 1;
	if (y0 < 1 || y_end > im->h - 1 || y_end - y0 < MIN_SIDE_PX / 2) {
		return false;
	}
	for (uint32_t i = root; i != UINT32_MAX; i = d->runs[i].next) {
		const struct run *r = &d->runs[i];
		if (r->y != y_last) {
			y_last = r->y;
			d->left[nl] = (struct vec2){r->x0, r->y + 0.5};
			d->right[nl] = (struct vec2){r->x1, r->y + 0.5};
			nl++;
		} else {
			d->right[nl - 1].x = r->x1; // runs of one row come in order
		}
		x_lo = r->x0 < x_lo ? r->x0 : x_lo;
		x_hi = r->x1 > x_hi ? r->x1 : x_hi;
		area += r->x1 - r->x0;
	}
	if (x_lo < 1 || x_hi > im->w - 1 || x_hi - x_lo < MIN_SIDE_PX / 2) {
		return false;
	}
	// A marker's bright cells cover at least 25 of its 36, and a turned square half its box.
	if (area < 0.1 * (x_hi - x_lo) * (y_end - y0)) {
		return false;
	}
	const int l = chain(d->left, nl, -1.0);
	const int r = chain(d->right, nl, 1.0);
	int n = 0;
	for (int i = 0; i < r; i++) {
		d->hull[n++] = d->right[i];
	}
	for (int i = l - 1; i >= 0; i--) {
		d->hull[n++] = d->left[i];
	}
	double hull_area = 0.0;
	struct vec2 c = {0, 0};
	for (int i = 0; i < n; i++) {
		const struct vec2 a = d->hull[i], b = d->hull[(i + 1) % n];
		hull_area += 0.5 * (a.x * b.y - b.x * a.y);
		c.x += a.x / n;
		c.y += a.y / n;
	}
	if (hull_area < 0.5 * MIN_SIDE_PX * MIN_SIDE_PX) {
		return false;
	}

	// The corner farthest from the middle, the one farthest from it, then one on each side.
	int at[4] = {0, 0, 0, 0};
	double best = -1.0;
	for (int i = 0; i < n; i++) {
		const double e = dist(d->hull[i], c);
		if (e > best) {
			best = e;
			at[0] = i;
		}
	}
	best = -1.0;
	for (int i = 0; i < n; i++) {
		const double e = dist(d->hull[i], d->hull[at[0]]);
		if (e > best) {
			best = e;
			at[2] = i;
		}
	}
	double hi = 0.0, lo = 0.0;
	for (int i = 0; i < n; i++) {
		const double e = cross3(d->hull[at[0]], d->hull[at[2]], d->hull[i]);
		if (e < lo) {
			lo = e;
			at[1] = i;
		}
		if (e > hi) {
			hi = e;
			at[3] = i;
		}
	}
	if (!(hi > 0.0) || !(lo < 0.0)) {
		return false;
	}
	// Then each corner in turn to where the figure is largest.
	for (int pass = 0; pass < 3; pass++) {
		for (int k = 0; k < 4; k++) {
			const struct vec2 a = d->hull[at[(k + 3) % 4]], b = d->hull[at[(k + 1) % 4]];
			double far = 0.0;
			for (int i = 0; i < n; i++) {
				const double e = -cross3(a, b, d->hull[i]);
				if (e > far) {
					far = e;
					at[k] = i;
				}
			}
		}
	}
	double quad_area = 0.0;
	for (int k = 0; k < 4; k++) {
		q[k] = d->hull[at[k]];
	}
	for (int k = 0; k < 4; k++) {
		const struct vec2 a = q[k], b = q[(k + 1) % 4];
		quad_area += 0.5 * (a.x * b.y - b.x * a.y);
		if (dist(a, b) < 0.7 * MIN_SIDE_PX || cross3(a, b, q[(k + 2) % 4]) <= 0.0) {
			return false;
		}
	}
	return quad_area > 0.85 * hull_area;
}

/*
 * Reading the picture through a homography.
 */

//! The light at a point, between pixels. False outside the picture.
static bool
sample(const struct image *im, double u, double v, double *out)
{
	const double x = u - 0.5, y = v - 0.5;
	if (!(x >= 0.0) || !(y >= 0.0) || !(x < im->w - 1) || !(y < im->h - 1)) {
		return false;
	}
	const int xi = (int)x, yi = (int)y;
	const double fx = x - xi, fy = y - yi;
	const uint8_t *p = im->px + (size_t)yi * im->stride + xi;
	const uint8_t *q = p + im->stride;
	const double *l = im->light;
	*out = (1 - fy) * ((1 - fx) * l[p[0]] + fx * l[p[1]]) + fy * ((1 - fx) * l[q[0]] + fx * l[q[1]]);
	return true;
}

//! Cell coordinates (0 .. 6 each way) -> picture, from the four corners.
struct homography
{
	double a, b, c, d, e, f, g, h;
};

static bool
homography_make(const struct vec2 q[4], struct homography *H)
{
	const double dx1 = q[1].x - q[2].x, dx2 = q[3].x - q[2].x, sx = q[0].x - q[1].x + q[2].x - q[3].x;
	const double dy1 = q[1].y - q[2].y, dy2 = q[3].y - q[2].y, sy = q[0].y - q[1].y + q[2].y - q[3].y;
	const double det = dx1 * dy2 - dx2 * dy1;
	if (!(fabs(det) > 1e-9)) {
		return false;
	}
	const double g = (sx * dy2 - dx2 * sy) / det, h = (dx1 * sy - sx * dy1) / det;
	const double s = 1.0 / CELLS;
	H->a = (q[1].x - q[0].x + g * q[1].x) * s;
	H->b = (q[3].x - q[0].x + h * q[3].x) * s;
	H->c = q[0].x;
	H->d = (q[1].y - q[0].y + g * q[1].y) * s;
	H->e = (q[3].y - q[0].y + h * q[3].y) * s;
	H->f = q[0].y;
	H->g = g * s;
	H->h = h * s;
	return true;
}

static struct vec2
homography_map(const struct homography *H, double x, double y)
{
	const double w = H->g * x + H->h * y + 1.0;
	return (struct vec2){(H->a * x + H->b * y + H->c) / w, (H->d * x + H->e * y + H->f) / w};
}

//! Mean of five points in the middle of a cell. False outside the picture.
static bool
cell_level(const struct image *im, const struct homography *H, int row, int col, double *out)
{
	static const double at[5][2] = {{0, 0}, {-0.18, -0.18}, {0.18, -0.18}, {0.18, 0.18}, {-0.18, 0.18}};
	double sum = 0.0;
	for (int i = 0; i < 5; i++) {
		const struct vec2 p = homography_map(H, col + 0.5 + at[i][0], row + 0.5 + at[i][1]);
		double v;
		if (!sample(im, p.x, p.y, &v)) {
			return false;
		}
		sum += v;
	}
	*out = sum / 5.0;
	return true;
}

//! A level that changes evenly over the marker: v = a + b col + c row.
struct plane
{
	double a, b, c;
};

/*!
 * Least squares over a ring of cells, which is symmetric about the centre: the
 * three unknowns separate.
 */
static void
plane_fit(const double lv[CELLS + 2][CELLS + 2], int lo, int hi, struct plane *p)
{
	const double mid = (CELLS - 1) / 2.0;
	double s = 0, sx = 0, sy = 0, xx = 0;
	int n = 0;
	for (int r = lo; r <= hi; r++) {
		for (int c = lo; c <= hi; c++) {
			if (r != lo && r != hi && c != lo && c != hi) {
				continue;
			}
			const double v = lv[r + 1][c + 1];
			s += v;
			sx += v * (c - mid);
			sy += v * (r - mid);
			xx += (c - mid) * (c - mid);
			n++;
		}
	}
	p->b = sx / xx;
	p->c = sy / xx;
	p->a = s / n - (p->b + p->c) * mid;
}

struct reading
{
	double norm[CELLS][CELLS]; //!< 0 = black, 1 = bright, in the figure's own order
	double bright, dark;       //!< Means of the border and of the quiet zone
};

/*!
 * Read the 6 x 6 cells and the quiet zone. False when the border is not bright
 * all round or the quiet zone not dark all round. @p quiet_max and @p ring_min
 * say how far a level may stray (0 = black, 1 = bright).
 */
static bool
read_cells(const struct image *im, const struct homography *H, double quiet_max, double ring_min, struct reading *out)
{
	double lv[CELLS + 2][CELLS + 2];
	for (int r = -1; r <= CELLS; r++) {
		for (int c = -1; c <= CELLS; c++) {
			if (!cell_level(im, H, r, c, &lv[r + 1][c + 1])) {
				return false; // the quiet zone must be in the picture too
			}
		}
	}
	struct plane hi, lo;
	plane_fit((const double(*)[CELLS + 2]) lv, 0, CELLS - 1, &hi);
	plane_fit((const double(*)[CELLS + 2]) lv, -1, CELLS, &lo);
	const double mid = (CELLS - 1) / 2.0;
	out->bright = hi.a + (hi.b + hi.c) * mid;
	out->dark = lo.a + (lo.b + lo.c) * mid;
	for (int r = -1; r <= CELLS; r++) {
		for (int c = -1; c <= CELLS; c++) {
			const double b = hi.a + hi.b * c + hi.c * r, k = lo.a + lo.b * c + lo.c * r;
			if (b - k < MIN_LIGHT_STEP) {
				return false;
			}
			const double v = (lv[r + 1][c + 1] - k) / (b - k);
			const bool quiet = r < 0 || c < 0 || r == CELLS || c == CELLS;
			const bool ring = !quiet && (r == 0 || c == 0 || r == CELLS - 1 || c == CELLS - 1);
			if ((quiet && v > quiet_max) || (ring && v < ring_min)) {
				return false;
			}
			if (!quiet) {
				out->norm[r][c] = v;
			}
		}
	}
	return true;
}

/*
 * The exact step.
 */

//! Edge crossings of one side of the figure.
struct side_fit
{
	struct vec2 p, t; //!< A point on the line, and its direction
	double slope;     //!< Mean steepness
};

/*!
 * Where does the level cross half way between its two sides, going from
 * @p at along the unit vector @p n (dark first), within +- @p reach? Returns
 * the offset along n, and the steepness there.
 */
static bool
edge_crossing(const struct image *im, struct vec2 at, struct vec2 n, double reach, double *offset, double *slope)
{
	enum
	{
		HALF = 16
	};
	double v[2 * HALF + 1];
	const double step = reach / HALF;
	for (int i = 0; i <= 2 * HALF; i++) {
		const double o = (i - HALF) * step;
		if (!sample(im, at.x + n.x * o, at.y + n.y * o, &v[i])) {
			return false;
		}
	}
	double dark = 0, bright = 0;
	const int m = HALF / 4 + 1;
	for (int i = 0; i < m; i++) {
		dark += v[i] / m;
		bright += v[2 * HALF - i] / m;
	}
	if (bright - dark < 0.5 * MIN_LIGHT_STEP) {
		return false;
	}
	const double half = 0.5 * (bright + dark);
	double best = 1e9;
	for (int i = 0; i < 2 * HALF; i++) {
		if (v[i] <= half && v[i + 1] > half) {
			const double o = (i - HALF + (half - v[i]) / (v[i + 1] - v[i])) * step;
			if (fabs(o) < fabs(best)) {
				best = o;
			}
		}
	}
	if (best > reach) {
		return false;
	}
	double a, b;
	if (!sample(im, at.x + n.x * (best - 0.5), at.y + n.y * (best - 0.5), &a) ||
	    !sample(im, at.x + n.x * (best + 0.5), at.y + n.y * (best + 0.5), &b)) {
		return false;
	}
	*offset = best;
	*slope = (b - a) / (bright - dark);
	return true;
}

static int
cmp_double(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y ? 1 : 0;
}

static double
median(double *v, int n)
{
	qsort(v, (size_t)n, sizeof(*v), cmp_double);
	return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

//! How far to look on both sides of an edge: half a cell, and no more than a soft edge needs.
static double
edge_reach(double cell)
{
	const double r = 0.5 * cell;
	return r < 1.5 ? 1.5 : r > 8.0 ? 8.0 : r;
}

//! The line through the outer edge between corners a and b. The figure runs clockwise: inward is to the right.
static bool
fit_side(const struct image *im, struct vec2 a, struct vec2 b, double cell, struct side_fit *out)
{
	const double len = dist(a, b);
	const struct vec2 t = {(b.x - a.x) / len, (b.y - a.y) / len};
	const struct vec2 in = {-t.y, t.x};
	int n = (int)(len / 1.5);
	n = n < 12 ? 12 : n > MAX_EDGE_SAMPLES ? MAX_EDGE_SAMPLES : n;
	double s[MAX_EDGE_SAMPLES], o[MAX_EDGE_SAMPLES], sl[MAX_EDGE_SAMPLES], tmp[MAX_EDGE_SAMPLES];
	int m = 0;
	for (int i = 0; i < n; i++) {
		// Stay clear of the corners, where the blur of the other side reaches in.
		const double at = len * (0.08 + 0.84 * (i + 0.5) / n);
		const struct vec2 p = {a.x + t.x * at, a.y + t.y * at};
		if (edge_crossing(im, p, in, edge_reach(cell), &o[m], &sl[m])) {
			s[m++] = at;
		}
	}
	if (m < (3 * n) / 4) {
		return false; // something covers this side
	}
	// o = c + k s; points far off the line are left out, twice.
	double c = 0, k = 0;
	bool use[MAX_EDGE_SAMPLES];
	for (int i = 0; i < m; i++) {
		use[i] = true;
	}
	int kept = m;
	for (int pass = 0; pass < 3; pass++) {
		double ms = 0, mo = 0, ss = 0, so = 0;
		for (int i = 0; i < m; i++) {
			if (use[i]) {
				ms += s[i] / kept;
				mo += o[i] / kept;
			}
		}
		for (int i = 0; i < m; i++) {
			if (use[i]) {
				ss += (s[i] - ms) * (s[i] - ms);
				so += (s[i] - ms) * (o[i] - mo);
			}
		}
		k = so / ss;
		c = mo - k * ms;
		if (pass == 2) {
			break;
		}
		for (int i = 0; i < m; i++) {
			tmp[i] = fabs(o[i] - c - k * s[i]);
		}
		double limit = 3.0 * 1.4826 * median(tmp, m);
		limit = limit < 0.1 ? 0.1 : limit;
		kept = 0;
		for (int i = 0; i < m; i++) {
			use[i] = fabs(o[i] - c - k * s[i]) <= limit;
			kept += use[i];
		}
		if (kept < (3 * n) / 5) {
			return false;
		}
	}
	double slope = 0;
	for (int i = 0; i < m; i++) {
		slope += use[i] ? sl[i] / kept : 0.0;
	}
	const struct vec2 p0 = {a.x + in.x * c, a.y + in.y * c};
	const double e = 1.0 / sqrt(1.0 + k * k);
	out->p = p0;
	out->t = (struct vec2){(t.x + in.x * k) * e, (t.y + in.y * k) * e};
	out->slope = slope;
	return true;
}

static bool
intersect(const struct side_fit *a, const struct side_fit *b, struct vec2 *out)
{
	const double det = a->t.x * b->t.y - a->t.y * b->t.x;
	if (fabs(det) < 0.05) {
		return false;
	}
	const double s = ((b->p.x - a->p.x) * b->t.y - (b->p.y - a->p.y) * b->t.x) / det;
	*out = (struct vec2){a->p.x + a->t.x * s, a->p.y + a->t.y * s};
	return true;
}

//! Corner k is where side k - 1 meets side k.
static bool
corners_from_sides(const struct side_fit s[4], struct vec2 q[4])
{
	for (int k = 0; k < 4; k++) {
		if (!intersect(&s[(k + 3) % 4], &s[k], &q[k])) {
			return false;
		}
	}
	return true;
}

/*!
 * How much wider than drawn the bright parts look, per edge, in pixels.
 *
 * A camera's tone curve is not exactly the one undone here, and bright areas
 * glow, so the half level can lie outside the true edge and a bright marker
 * look a little too large. The border shows by how much: with growth g on every edge it measures
 * one cell + 2 g while the whole marker measures six cells + 2 g, so
 * g = 0.6 (border - marker / 6). Measured where the data cell inside is black.
 */
static double
bright_growth(const struct image *im, const struct homography *H, const struct reading *rd)
{
	double g[4 * DATA * 3];
	int n = 0;
	for (int side = 0; side < 4; side++) {
		for (int j = 1; j <= DATA; j++) {
			for (int i = 0; i < 3; i++) {
				const double at = j + 0.5 + (i - 1) * 0.22;
				double ox = at, oy = at, ix = at, iy = at;
				int r = j, c = j;
				switch (side) {
				case 0: oy = 0, iy = 1, r = 1; break;
				case 1: ox = CELLS, ix = CELLS - 1, c = CELLS - 2; break;
				case 2: oy = CELLS, iy = CELLS - 1, r = CELLS - 2; break;
				default: ox = 0, ix = 1, c = 1; break;
				}
				if (rd->norm[r][c] > 0.5) {
					continue;
				}
				const struct vec2 o = homography_map(H, ox, oy), p = homography_map(H, ix, iy);
				const double width = dist(o, p);
				// From the black data cell outward into the border: dark first.
				const struct vec2 nrm = {(o.x - p.x) / width, (o.y - p.y) / width};
				double off, slope;
				if (edge_crossing(im, p, nrm, edge_reach(width), &off, &slope)) {
					g[n++] = -0.6 * off;
				}
			}
		}
	}
	return n < 6 ? 0.0 : median(g, n);
}

/*!
 * Do the edges between the cells lie where the outer corners put them? If one
 * side is not the marker's edge but the edge of something lying over it, such
 * as the rim of the mirror, the corners are wrong and the inside shows it.
 * Returns the largest distance found, in pixels.
 */
static double
inside_misfit(const struct image *im, const struct homography *H, const struct reading *rd, double growth)
{
	double worst = 0.0;
	for (int axis = 0; axis < 2; axis++) {
		for (int line = 1; line < CELLS; line++) {
			for (int j = 0; j < CELLS; j++) {
				const bool before = axis ? rd->norm[line - 1][j] > 0.5 : rd->norm[j][line - 1] > 0.5;
				const bool after = axis ? rd->norm[line][j] > 0.5 : rd->norm[j][line] > 0.5;
				if (before == after) {
					continue;
				}
				double e[3];
				int n = 0;
				for (int i = 0; i < 3; i++) {
					const double at = j + 0.5 + (i - 1) * 0.22, to = after ? line + 1 : line - 1;
					const struct vec2 p =
					    axis ? homography_map(H, at, line) : homography_map(H, line, at);
					const struct vec2 b =
					    axis ? homography_map(H, at, to) : homography_map(H, to, at);
					const double width = dist(p, b);
					const struct vec2 nrm = {(b.x - p.x) / width, (b.y - p.y) / width};
					double off, slope;
					if (edge_crossing(im, p, nrm, edge_reach(width), &off, &slope)) {
						e[n++] = off + growth;
					}
				}
				const double m = n > 0 ? fabs(median(e, n)) : edge_reach(3.0);
				worst = m > worst ? m : worst;
			}
		}
	}
	return worst;
}

static void
move_sides(struct side_fit s[4], double inward)
{
	for (int k = 0; k < 4; k++) {
		s[k].p.x += -s[k].t.y * inward;
		s[k].p.y += s[k].t.x * inward;
	}
}

static double
shortest_side(const struct vec2 q[4])
{
	double m = dist(q[3], q[0]);
	for (int k = 0; k < 3; k++) {
		const double l = dist(q[k], q[k + 1]);
		m = l < m ? l : m;
	}
	return m;
}

//! Pattern corner k lies at the figure's corner perm[k]; read the code that way round.
static bool
code_as(const struct reading *rd, const int perm[4], uint16_t *code)
{
	static const int cx[4] = {0, 1, 1, 0}, cy[4] = {0, 0, 1, 1};
	const int ox = cx[perm[0]], oy = cy[perm[0]];
	const int xx = cx[perm[1]] - ox, xy = cy[perm[1]] - oy; // the pattern's x axis in the figure
	const int yx = cx[perm[3]] - ox, yy = cy[perm[3]] - oy; // the pattern's y axis
	uint16_t v = 0;
	for (int r = 1; r <= DATA; r++) {
		for (int c = 1; c <= DATA; c++) {
			const double px = c + 0.5, py = r + 0.5;
			const int fc = (int)(ox * CELLS + xx * px + yx * py);
			const int fr = (int)(oy * CELLS + xy * px + yy * py);
			const double lv = rd->norm[fr][fc];
			if (fabs(lv - 0.5) < 0.1) {
				return false; // cannot tell
			}
			v = (uint16_t)((v << 1) | (lv > 0.5));
		}
	}
	*code = v;
	return true;
}

enum decoded
{
	DECODED_NOTHING,
	DECODED_MIRRORED,
	DECODED_DIRECT,
};

static enum decoded
decode(const struct reading *rd, int *id, int perm[4])
{
	for (int turn = 0; turn < 8; turn++) {
		const bool mirrored = turn < 4;
		for (int k = 0; k < 4; k++) {
			// The figure runs clockwise in the picture. The pattern's corners do too when seen
			// directly, and run the other way in a mirror.
			perm[k] = mirrored ? (turn - k + 4) % 4 : (turn + k) % 4;
		}
		uint16_t code;
		if (!code_as(rd, perm, &code)) {
			return DECODED_NOTHING;
		}
		for (int i = 0; i < M_MIRROR_MARKER_COUNT; i++) {
			// Exact: a doubtful reading costs one marker, a wrong one costs the result.
			if (m_mirror_marker_codes[i] == code) {
				*id = i;
				return mirrored ? DECODED_MIRRORED : DECODED_DIRECT;
			}
		}
	}
	return DECODED_NOTHING;
}

//! Light back to a level.
static double
level_of(double light)
{
	const double v = light < 0 ? 0 : light / 255.0;
	return 255.0 * (v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static enum decoded
examine(const struct image *im, struct vec2 q[4], struct m_mirror_marker_detection *out)
{
	struct side_fit s[4];
	// The first figure is good to about a pixel; the second and third time the lines start on the edge.
	for (int pass = 0; pass < 3; pass++) {
		const double cell = shortest_side(q) / CELLS;
		for (int k = 0; k < 4; k++) {
			if (!fit_side(im, q[k], q[(k + 1) % 4], cell, &s[k])) {
				return DECODED_NOTHING;
			}
		}
		if (!corners_from_sides(s, q) || shortest_side(q) < 0.7 * MIN_SIDE_PX) {
			return DECODED_NOTHING;
		}
	}
	struct homography H;
	struct reading rd;
	if (!homography_make(q, &H) || !read_cells(im, &H, 0.18, 0.62, &rd)) {
		return DECODED_NOTHING;
	}
	int perm[4], id = -1;
	const enum decoded what = decode(&rd, &id, perm);
	if (what != DECODED_MIRRORED) {
		return what;
	}
	double g = bright_growth(im, &H, &rd);
	const double limit = 0.2 * shortest_side(q) / CELLS;
	g = g > limit ? limit : g < -limit ? -limit : g;
	move_sides(s, g);
	if (!corners_from_sides(s, q) || !homography_make(q, &H)) {
		return DECODED_NOTHING;
	}
	// A clear picture stays within 0.45 px; a lens bends the sides of a large marker a little.
	if (inside_misfit(im, &H, &rd, g) > 0.4 + 0.015 * shortest_side(q) / CELLS) {
		return DECODED_NOTHING;
	}
	out->id = id;
	out->sharpness = s[0].slope;
	for (int k = 0; k < 4; k++) {
		out->corners_px[k][0] = q[perm[k]].x;
		out->corners_px[k][1] = q[perm[k]].y;
		out->sharpness = s[k].slope < out->sharpness ? s[k].slope : out->sharpness;
	}
	out->cell_px = shortest_side(q) / CELLS;
	out->bright = level_of(rd.bright);
	out->dark = level_of(rd.dark);
	return DECODED_MIRRORED;
}

bool
m_mirror_marker_detect(struct m_mirror_marker_detector *det,
                       const uint8_t *grey,
                       int width,
                       int height,
                       int stride,
                       struct m_mirror_marker_frame *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (det == NULL || grey == NULL || width < 16 || height < 16 || stride < width || width > det->max_w ||
	    height > det->max_h) {
		return false;
	}
	const struct image im = {grey, width, height, stride, det->light};
	const uint32_t n = find_regions(det, &im);

	int seen[M_MIRROR_MARKER_COUNT] = {0};
	struct m_mirror_marker_detection found[M_MIRROR_MARKER_COUNT];
	for (uint32_t i = 0; i < n; i++) {
		struct vec2 q[4];
		if (det->runs[i].parent != i || !region_quad(det, &im, i, q)) {
			continue;
		}
		struct homography H;
		struct reading rd;
		if (!homography_make(q, &H) || !read_cells(&im, &H, 0.48, 0.52, &rd)) {
			continue;
		}
		if (out->candidate_count == M_MIRROR_MARKER_MAX_CANDIDATES) {
			out->truncated = true;
			break;
		}
		out->candidate_count++;
		struct m_mirror_marker_detection m = {0};
		const enum decoded what = examine(&im, q, &m);
		if (what == DECODED_DIRECT) {
			out->direct_count++;
		} else if (what == DECODED_MIRRORED && seen[m.id]++ == 0) {
			found[m.id] = m;
		}
	}
	for (int i = 0; i < M_MIRROR_MARKER_COUNT; i++) {
		if (seen[i] == 1) {
			out->markers[out->count++] = found[i];
		} else if (seen[i] > 1) {
			out->duplicate_count++;
		}
	}
	return true;
}
