// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043) building blocks — see u_stereo_camera.h.
 * @ingroup aux_util
 */

#include "util/u_stereo_camera.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/*
 *
 * Ring.
 *
 */

void
u_stereo_camera_ring_init(struct u_stereo_camera_ring *r)
{
	memset(r, 0, sizeof(*r));
	r->latest = -1;
	r->pinned = -1;
	r->writing = -1;
	r->latest_acquired = true;
}

int32_t
u_stereo_camera_ring_begin_write(struct u_stereo_camera_ring *r)
{
	for (int32_t s = 0; s < U_STEREO_CAMERA_RING_SLOTS; s++) {
		if (s != r->latest && s != r->pinned) {
			r->writing = s;
			return s;
		}
	}
	// Unreachable with 3 slots: at most two are latest / pinned.
	r->writing = -1;
	return -1;
}

void
u_stereo_camera_ring_publish(struct u_stereo_camera_ring *r, int32_t slot, uint64_t seq)
{
	if (slot < 0 || slot >= U_STEREO_CAMERA_RING_SLOTS || slot == r->pinned) {
		r->writing = -1;
		return;
	}
	if (r->latest >= 0 && !r->latest_acquired) {
		r->skipped++;
	}
	r->latest = slot;
	r->latest_seq = seq;
	r->latest_acquired = false;
	r->writing = -1;
	r->published++;
}

void
u_stereo_camera_ring_abort_write(struct u_stereo_camera_ring *r)
{
	r->writing = -1;
}

bool
u_stereo_camera_ring_acquire(struct u_stereo_camera_ring *r, int32_t *out_slot, uint64_t *out_seq)
{
	if (r->latest < 0 || r->latest_acquired || r->latest_seq <= r->last_acquired_seq) {
		return false;
	}
	r->pinned = r->latest;
	r->last_acquired_seq = r->latest_seq;
	r->latest_acquired = true;
	r->acquired++;
	*out_slot = r->pinned;
	*out_seq = r->latest_seq;
	return true;
}

void
u_stereo_camera_ring_clear(struct u_stereo_camera_ring *r)
{
	r->pinned = -1;
	r->latest = -1;
	r->latest_acquired = true;
}


/*
 *
 * Source-rate meter.
 *
 */

void
u_stereo_camera_rate_meter_restart(struct u_stereo_camera_rate_meter *m)
{
	m->first_ns = 0;
	m->last_ns = 0;
	m->intervals = 0;
}

bool
u_stereo_camera_rate_meter_push(struct u_stereo_camera_rate_meter *m, int64_t t_ns)
{
	if (m->first_ns == 0 || t_ns <= m->last_ns || t_ns - m->last_ns > U_STEREO_CAMERA_RATE_GAP_NS) {
		m->first_ns = t_ns;
		m->last_ns = t_ns;
		m->intervals = 0;
		return false;
	}
	m->last_ns = t_ns;
	if (++m->intervals < U_STEREO_CAMERA_RATE_WINDOW) {
		return false;
	}
	m->rate = (float)((double)m->intervals * 1e9 / (double)(m->last_ns - m->first_ns));
	m->first_ns = t_ns; // the next window starts here
	m->intervals = 0;
	return true;
}


/*
 *
 * Decimator.
 *
 */

void
u_stereo_camera_decimator_init(struct u_stereo_camera_decimator *d, float max_rate, float source_rate)
{
	memset(d, 0, sizeof(*d));
	if (max_rate <= 0.0f || (source_rate > 0.0f && max_rate >= source_rate * 0.999f)) {
		d->period_ns = 0;
		return;
	}
	d->period_ns = (int64_t)(1e9 / (double)max_rate);
	if (source_rate > 0.0f) {
		d->src_period_ns = (int64_t)(1e9 / (double)source_rate);
	}
}

bool
u_stereo_camera_decimator_accept(struct u_stereo_camera_decimator *d, int64_t t_ns)
{
	if (d->period_ns <= 0) {
		return true;
	}
	// The source's period, from its own stamps: the median of the last nine
	// steps. One odd step (a skipped frame, a restart of the capture, a still
	// taken in another sensor mode) cannot move it; a source that really runs
	// at another rate than announced does, within five frames.
	if (d->last_t_ns != 0 && t_ns > d->last_t_ns) {
		d->steps_ns[d->n_steps % 9] = t_ns - d->last_t_ns;
		d->n_steps++;
		const uint32_t n = d->n_steps < 9 ? d->n_steps : 9;
		if (n >= 3) {
			int64_t v[9];
			for (uint32_t i = 0; i < n; i++) {
				v[i] = d->steps_ns[i];
			}
			for (uint32_t i = 1; i < n; i++) { // insertion sort
				const int64_t x = v[i];
				uint32_t k = i;
				for (; k > 0 && v[k - 1] > x; k--) {
					v[k] = v[k - 1];
				}
				v[k] = x;
			}
			d->src_period_ns = v[n / 2];
		} else if (d->src_period_ns <= 0) {
			d->src_period_ns = t_ns - d->last_t_ns;
		}
	}
	d->last_t_ns = t_ns;
	if (!d->started) {
		d->started = true;
		d->next_due_ns = t_ns + d->period_ns;
		d->last_accept_ns = t_ns;
		return true;
	}
	// A whole multiple of the asked rate (within 5 %): every n-th source frame.
	const int64_t src = d->src_period_ns;
	if (src > 0) {
		const int64_t n = (d->period_ns + src / 2) / src;
		const int64_t off = d->period_ns - n * src;
		if (n >= 2 && (off < 0 ? -off : off) <= n * src / 20) {
			if (t_ns - d->last_accept_ns < n * src - src / 2) {
				return false;
			}
			d->last_accept_ns = t_ns;
			d->next_due_ns = t_ns + d->period_ns; // the grid starts here if the ratio stops being whole
			return true;
		}
	}
	// A tenth of a period of slack absorbs source jitter without letting two
	// frames through for one due time.
	if (t_ns < d->next_due_ns - d->period_ns / 10) {
		return false;
	}
	d->next_due_ns += d->period_ns;
	if (d->next_due_ns <= t_ns) {
		// Fell behind (source paused / suspended): re-anchor, never burst.
		d->next_due_ns = t_ns + d->period_ns;
	}
	d->last_accept_ns = t_ns;
	return true;
}

bool
u_stereo_camera_decimator_would_accept(const struct u_stereo_camera_decimator *d, int64_t t_ns)
{
	// Accept on a copy: the same answer by construction, whatever state the
	// decimator keeps, and the real one is left untouched.
	struct u_stereo_camera_decimator tmp = *d;
	return u_stereo_camera_decimator_accept(&tmp, t_ns);
}


/*
 *
 * Rectify plan.
 *
 */

void
u_stereo_camera_rectify_plan_make(const struct u_stereo_camera_rectify_want *wants,
                                  uint32_t count,
                                  uint32_t src_format,
                                  uint32_t src_width,
                                  uint32_t src_height,
                                  bool gate,
                                  bool direct,
                                  struct u_stereo_camera_rectify_plan *out)
{
	out->rectify = false;
	out->due_count = 0;
	out->direct = -1;
	int32_t first_due = -1;
	for (uint32_t i = 0; i < count; i++) {
		if (wants[i].due) {
			if (first_due < 0) {
				first_due = (int32_t)i;
			}
			out->due_count++;
		}
	}
	out->rectify = gate ? out->due_count > 0 : count > 0;
	if (!direct || !out->rectify || out->due_count != 1) {
		return;
	}
	const struct u_stereo_camera_rectify_want *w = &wants[first_due];
	if (w->format == src_format && w->width == src_width && w->height == src_height) {
		out->direct = first_due;
	}
}


/*
 *
 * Layout + conversion.
 *
 */

static uint32_t
align64(uint32_t v)
{
	return (v + 63u) & ~63u;
}

bool
u_stereo_camera_layout(uint32_t format, uint32_t width, uint32_t height, struct u_stereo_camera_planes *out)
{
	memset(out, 0, sizeof(*out));
	if (width == 0 || height == 0) {
		return false;
	}
	switch (format) {
	case 1: // GRAY8
		out->plane_count = 1;
		out->pitch[0] = align64(width);
		out->size = (uint64_t)out->pitch[0] * height;
		return true;
	case 2: // NV12
		if ((width & 1u) != 0 || (height & 1u) != 0) {
			return false;
		}
		out->plane_count = 2;
		out->pitch[0] = align64(width);
		out->pitch[1] = align64(width);
		out->offset[1] = (uint64_t)out->pitch[0] * height;
		out->size = out->offset[1] + (uint64_t)out->pitch[1] * (height / 2);
		return true;
	case 3: // BGRA8
		out->plane_count = 1;
		out->pitch[0] = align64(width * 4u);
		out->size = (uint64_t)out->pitch[0] * height;
		return true;
	default: return false;
	}
}

static inline uint8_t
clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline uint8_t
luma_601(int r, int g, int b)
{
	return clamp_u8((77 * r + 150 * g + 29 * b + 128) >> 8);
}

bool
u_stereo_camera_convert(uint32_t src_format,
                        const uint8_t *const src_planes[2],
                        const uint32_t src_pitches[2],
                        uint32_t dst_format,
                        uint8_t *dst,
                        const struct u_stereo_camera_planes *dl,
                        uint32_t width,
                        uint32_t height)
{
	if (src_planes == NULL || src_planes[0] == NULL || dst == NULL || dl == NULL || width == 0 || height == 0) {
		return false;
	}
	uint8_t *d0 = dst + dl->offset[0];
	uint8_t *d1 = dst + dl->offset[1];
	const uint8_t *s0 = src_planes[0];
	const uint8_t *s1 = src_planes[1];

	// Same format: row copy (pitches may differ).
	if (src_format == dst_format) {
		uint32_t row = src_format == 3 ? width * 4u : width;
		for (uint32_t y = 0; y < height; y++) {
			memcpy(d0 + (size_t)y * dl->pitch[0], s0 + (size_t)y * src_pitches[0], row);
		}
		if (src_format == 2) {
			if (s1 == NULL) {
				return false;
			}
			for (uint32_t y = 0; y < height / 2; y++) {
				memcpy(d1 + (size_t)y * dl->pitch[1], s1 + (size_t)y * src_pitches[1], width);
			}
		}
		return src_format >= 1 && src_format <= 3;
	}

	// GRAY8 / NV12 luma are copied verbatim between each other (a grey sensor's
	// value IS its luma); only the RGB legs apply BT.601.
	if ((src_format == 1 || src_format == 2) && dst_format == 1) {
		for (uint32_t y = 0; y < height; y++) {
			memcpy(d0 + (size_t)y * dl->pitch[0], s0 + (size_t)y * src_pitches[0], width);
		}
		return true;
	}
	if (src_format == 1 && dst_format == 2) {
		for (uint32_t y = 0; y < height; y++) {
			memcpy(d0 + (size_t)y * dl->pitch[0], s0 + (size_t)y * src_pitches[0], width);
		}
		for (uint32_t y = 0; y < height / 2; y++) {
			memset(d1 + (size_t)y * dl->pitch[1], 128, width);
		}
		return true;
	}
	if (src_format == 1 && dst_format == 3) {
		for (uint32_t y = 0; y < height; y++) {
			const uint8_t *s = s0 + (size_t)y * src_pitches[0];
			uint8_t *o = d0 + (size_t)y * dl->pitch[0];
			for (uint32_t x = 0; x < width; x++) {
				o[4 * x + 0] = o[4 * x + 1] = o[4 * x + 2] = s[x];
				o[4 * x + 3] = 255;
			}
		}
		return true;
	}
	if (src_format == 2 && dst_format == 3) {
		if (s1 == NULL) {
			return false;
		}
		for (uint32_t y = 0; y < height; y++) {
			const uint8_t *ys = s0 + (size_t)y * src_pitches[0];
			const uint8_t *uv = s1 + (size_t)(y / 2) * src_pitches[1];
			uint8_t *o = d0 + (size_t)y * dl->pitch[0];
			for (uint32_t x = 0; x < width; x++) {
				int c = (int)ys[x];
				int dd = (int)uv[x & ~1u] - 128;
				int e = (int)uv[(x & ~1u) + 1] - 128;
				o[4 * x + 2] = clamp_u8((256 * c + 359 * e + 128) >> 8);
				o[4 * x + 1] = clamp_u8((256 * c - 88 * dd - 183 * e + 128) >> 8);
				o[4 * x + 0] = clamp_u8((256 * c + 454 * dd + 128) >> 8);
				o[4 * x + 3] = 255;
			}
		}
		return true;
	}
	if (src_format == 3 && dst_format == 1) {
		for (uint32_t y = 0; y < height; y++) {
			const uint8_t *s = s0 + (size_t)y * src_pitches[0];
			uint8_t *o = d0 + (size_t)y * dl->pitch[0];
			for (uint32_t x = 0; x < width; x++) {
				// Full-range luma: a GRAY8 consumer wants intensity, not video levels.
				o[x] =
				    (uint8_t)((29 * s[4 * x + 0] + 150 * s[4 * x + 1] + 77 * s[4 * x + 2] + 128) >> 8);
			}
		}
		return true;
	}
	if (src_format == 3 && dst_format == 2) {
		if ((width & 1u) || (height & 1u)) {
			return false;
		}
		for (uint32_t y = 0; y < height; y++) {
			const uint8_t *s = s0 + (size_t)y * src_pitches[0];
			uint8_t *o = d0 + (size_t)y * dl->pitch[0];
			for (uint32_t x = 0; x < width; x++) {
				o[x] = luma_601(s[4 * x + 2], s[4 * x + 1], s[4 * x + 0]);
			}
		}
		for (uint32_t y = 0; y < height / 2; y++) {
			const uint8_t *a = s0 + (size_t)(2 * y) * src_pitches[0];
			const uint8_t *b = a + src_pitches[0];
			uint8_t *o = d1 + (size_t)y * dl->pitch[1];
			for (uint32_t x = 0; x < width; x += 2) {
				int bb = a[4 * x] + a[4 * x + 4] + b[4 * x] + b[4 * x + 4];
				int gg = a[4 * x + 1] + a[4 * x + 5] + b[4 * x + 1] + b[4 * x + 5];
				int rr = a[4 * x + 2] + a[4 * x + 6] + b[4 * x + 2] + b[4 * x + 6];
				bb = (bb + 2) / 4;
				gg = (gg + 2) / 4;
				rr = (rr + 2) / 4;
				o[x] = clamp_u8(128 + ((-43 * rr - 85 * gg + 128 * bb + 128) >> 8));
				o[x + 1] = clamp_u8(128 + ((128 * rr - 107 * gg - 21 * bb + 128) >> 8));
			}
		}
		return true;
	}
	return false;
}


/*
 *
 * Identity + probe.
 *
 */

static uint64_t
fnv1a64(uint64_t h, const char *s)
{
	for (; s != NULL && *s != '\0'; s++) {
		h ^= (uint8_t)*s;
		h *= 0x100000001b3ull;
	}
	return h;
}

void
u_stereo_camera_persistent_id(const char *device_identity, const char *consumer, char out[64])
{
	uint64_t a = fnv1a64(0xcbf29ce484222325ull, "dxr-stereo-camera|");
	a = fnv1a64(a, device_identity);
	a = fnv1a64(a, "|");
	a = fnv1a64(a, consumer);
	// Second lane with a different basis so the id is 128 bits wide.
	uint64_t b = fnv1a64(0x84222325cbf29ce4ull, consumer);
	b = fnv1a64(b, "|");
	b = fnv1a64(b, device_identity);
	snprintf(out, 64, "dxrcam-%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
}

bool
u_stereo_camera_estimate_disparity(const uint8_t *gray,
                                   uint32_t pitch,
                                   uint32_t eye_width,
                                   uint32_t height,
                                   uint32_t x0,
                                   uint32_t y0,
                                   uint32_t w,
                                   uint32_t h,
                                   uint32_t max_disparity,
                                   float *out_disparity)
{
	if (gray == NULL || out_disparity == NULL || w == 0 || h == 0 || x0 + w > eye_width || y0 + h > height) {
		return false;
	}
	uint32_t dmax = max_disparity < x0 ? max_disparity : x0; // right x = left x - d >= 0
	uint64_t best = UINT64_MAX;
	uint32_t best_d = 0;
	uint64_t sad[1024];
	if (dmax >= 1024) {
		dmax = 1023;
	}
	for (uint32_t d = 0; d <= dmax; d++) {
		uint64_t s = 0;
		for (uint32_t y = y0; y < y0 + h; y++) {
			const uint8_t *l = gray + (size_t)y * pitch + x0;
			const uint8_t *r = gray + (size_t)y * pitch + eye_width + x0 - d;
			for (uint32_t x = 0; x < w; x++) {
				int diff = (int)l[x] - (int)r[x];
				s += (uint64_t)(diff < 0 ? -diff : diff);
			}
		}
		sad[d] = s;
		if (s < best) {
			best = s;
			best_d = d;
		}
	}
	float sub = 0.0f;
	if (best_d > 0 && best_d < dmax) {
		double a = (double)sad[best_d - 1], b = (double)sad[best_d], c = (double)sad[best_d + 1];
		double den = a - 2.0 * b + c;
		if (den > 0.0) {
			sub = (float)(0.5 * (a - c) / den);
		}
	}
	*out_disparity = (float)best_d + sub;
	return true;
}

bool
u_stereo_camera_estimate_offset(const uint8_t *gray,
                                uint32_t pitch,
                                uint32_t eye_width,
                                uint32_t height,
                                uint32_t x0,
                                uint32_t y0,
                                uint32_t w,
                                uint32_t h,
                                uint32_t max_disparity,
                                uint32_t max_dy,
                                float *out_dx,
                                float *out_dy)
{
	if (gray == NULL || out_dx == NULL || out_dy == NULL || w == 0 || h == 0 || x0 + w > eye_width ||
	    y0 + h > height || y0 < max_dy || y0 + h + max_dy > height || max_dy > 32) {
		return false;
	}
	uint32_t dmax = max_disparity < x0 ? max_disparity : x0;
	if (dmax > 255) {
		dmax = 255;
	}
	const uint32_t ny = 2 * max_dy + 1;
	// SSD surface over (d, dy); a quadratic cost makes the parabola fit unbiased.
	static const uint64_t k_inf = UINT64_MAX;
	uint64_t *ssd = (uint64_t *)malloc(sizeof(uint64_t) * (dmax + 1) * ny);
	if (ssd == NULL) {
		return false;
	}
	uint64_t best = k_inf;
	uint32_t bd = 0, by = 0;
	for (uint32_t j = 0; j < ny; j++) {
		int dy = (int)j - (int)max_dy;
		for (uint32_t d = 0; d <= dmax; d++) {
			uint64_t s = 0;
			for (uint32_t y = y0; y < y0 + h; y++) {
				const uint8_t *l = gray + (size_t)y * pitch + x0;
				const uint8_t *r = gray + (size_t)((int)y + dy) * pitch + eye_width + x0 - d;
				for (uint32_t x = 0; x < w; x++) {
					int diff = (int)l[x] - (int)r[x];
					s += (uint64_t)(diff * diff);
				}
			}
			ssd[j * (dmax + 1) + d] = s;
			if (s < best) {
				best = s;
				bd = d;
				by = j;
			}
		}
	}
	float sx = 0.0f, sy = 0.0f;
	if (bd > 0 && bd < dmax) {
		double a = (double)ssd[by * (dmax + 1) + bd - 1], b = (double)ssd[by * (dmax + 1) + bd],
		       c = (double)ssd[by * (dmax + 1) + bd + 1];
		double den = a - 2.0 * b + c;
		if (den > 0.0) {
			sx = (float)(0.5 * (a - c) / den);
		}
	}
	if (by > 0 && by + 1 < ny) {
		double a = (double)ssd[(by - 1) * (dmax + 1) + bd], b = (double)ssd[by * (dmax + 1) + bd],
		       c = (double)ssd[(by + 1) * (dmax + 1) + bd];
		double den = a - 2.0 * b + c;
		if (den > 0.0) {
			sy = (float)(0.5 * (a - c) / den);
		}
	}
	free(ssd);
	*out_dx = (float)bd + sx;
	// A left feature at row y is found at row y + dy in the right eye.
	*out_dy = (float)((int)by - (int)max_dy) + sy;
	return true;
}


/*
 *
 * NCC block matcher (R2 follow-up: baseline-aware probe).
 *
 */

struct ncc_left
{
	double sum, norm; //!< sum and sqrt(n * var) of the left block's samples
	uint32_t n;
};

static bool
ncc_left_init(const uint8_t *gray,
              uint32_t pitch,
              uint32_t x0,
              uint32_t y0,
              uint32_t w,
              uint32_t h,
              uint32_t step,
              struct ncc_left *l)
{
	double s = 0.0, ss = 0.0;
	uint32_t n = 0;
	for (uint32_t j = 0; j < h; j += step) {
		const uint8_t *row = gray + (size_t)(y0 + j) * pitch + x0;
		for (uint32_t i = 0; i < w; i += step) {
			s += row[i];
			ss += (double)row[i] * row[i];
			n++;
		}
	}
	double var_n = ss - s * s / n; // n * variance
	l->sum = s;
	l->n = n;
	l->norm = var_n > 0.0 ? sqrt(var_n) : 0.0;
	// Flat: < 1 grey level of standard deviation matches anywhere.
	return var_n >= (double)n;
}

static double
ncc_at(const uint8_t *gray,
       uint32_t pitch,
       uint32_t eye_width,
       uint32_t x0,
       uint32_t y0,
       uint32_t w,
       uint32_t h,
       uint32_t step,
       const struct ncc_left *l,
       int32_t d,
       int32_t dy)
{
	uint64_t cross = 0, sr = 0, srr = 0;
	for (uint32_t j = 0; j < h; j += step) {
		const uint8_t *lr = gray + (size_t)(y0 + j) * pitch + x0;
		const uint8_t *rr = gray + (size_t)((int64_t)y0 + j + dy) * pitch + eye_width + (int64_t)x0 - d;
		for (uint32_t i = 0; i < w; i += step) {
			uint32_t r = rr[i];
			cross += (uint64_t)lr[i] * r;
			sr += r;
			srr += (uint64_t)r * r;
		}
	}
	double var_r = (double)srr - (double)sr * (double)sr / l->n;
	if (var_r <= 0.0 || l->norm <= 0.0) {
		return -1.0;
	}
	double num = (double)cross - l->sum * (double)sr / l->n;
	return num / (l->norm * sqrt(var_r));
}

//! Parabola vertex offset of three samples around a MAXIMUM; 0 if not one.
static float
peak_offset(double a, double b, double c)
{
	double den = a - 2.0 * b + c;
	if (den >= 0.0) {
		return 0.0f;
	}
	double o = 0.5 * (a - c) / den;
	return (float)(o < -0.5 ? -0.5 : (o > 0.5 ? 0.5 : o));
}

bool
u_stereo_camera_match_block(const uint8_t *gray,
                            uint32_t pitch,
                            uint32_t eye_width,
                            uint32_t height,
                            uint32_t x0,
                            uint32_t y0,
                            uint32_t w,
                            uint32_t h,
                            uint32_t max_disparity,
                            uint32_t max_dy,
                            struct u_stereo_camera_block_match *out)
{
	if (gray == NULL || out == NULL || w < 4 || h < 4 || x0 + w > eye_width || y0 + h > height) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	// Right block x = x0 - d must stay inside the right eye.
	const int32_t d_hi = (int32_t)(max_disparity < x0 ? max_disparity : x0);
	const uint32_t room_r = eye_width - (x0 + w);
	const int32_t d_lo = -(int32_t)(room_r < 8 ? room_r : 8);
	const int32_t dy_lo = -(int32_t)(max_dy < y0 ? max_dy : y0);
	const uint32_t room_b = height - (y0 + h);
	const int32_t dy_hi = (int32_t)(max_dy < room_b ? max_dy : room_b);
	out->d_lo = d_lo;
	out->d_hi = d_hi;
	out->dy_lo = dy_lo;
	out->dy_hi = dy_hi;

	struct ncc_left lc, lf;
	if (!ncc_left_init(gray, pitch, x0, y0, w, h, 2, &lc) || !ncc_left_init(gray, pitch, x0, y0, w, h, 1, &lf)) {
		return false;
	}

	// Coarse: every integer (d, dy), every second pixel of the block.
	double best = -2.0;
	int32_t bd = 0, by = 0;
	for (int32_t dy = dy_lo; dy <= dy_hi; dy++) {
		for (int32_t d = d_lo; d <= d_hi; d++) {
			double c = ncc_at(gray, pitch, eye_width, x0, y0, w, h, 2, &lc, d, dy);
			if (c > best) {
				best = c;
				bd = d;
				by = dy;
			}
		}
	}

	// Fine: full resolution, hill-climb on the 3x3 neighbourhood (a few steps at
	// most — the coarse peak is within a pixel or two of the true one).
	double f[3][3];
	for (int iter = 0;; iter++) {
		int32_t md = 0, my = 0;
		double fb = -2.0;
		for (int32_t j = -1; j <= 1; j++) {
			for (int32_t i = -1; i <= 1; i++) {
				int32_t d = bd + i, dy = by + j;
				double c = (d < d_lo || d > d_hi || dy < dy_lo || dy > dy_hi)
				               ? -2.0
				               : ncc_at(gray, pitch, eye_width, x0, y0, w, h, 1, &lf, d, dy);
				f[j + 1][i + 1] = c;
				if (c > fb) {
					fb = c;
					md = i;
					my = j;
				}
			}
		}
		if ((md == 0 && my == 0) || iter >= 8) {
			break; // f[][] is centred on (bd, by)
		}
		bd += md;
		by += my;
	}

	out->ncc = (float)f[1][1];
	out->dx_at_edge = bd == d_hi || bd == d_lo;
	out->dy_at_edge = by == dy_hi || by == dy_lo;
	float sx = (bd > d_lo && bd < d_hi) ? peak_offset(f[1][0], f[1][1], f[1][2]) : 0.0f;
	float sy = (by > dy_lo && by < dy_hi) ? peak_offset(f[0][1], f[1][1], f[2][1]) : 0.0f;
	out->dx = (float)bd + sx;
	out->dy = (float)by + sy;
	return true;
}


/*
 *
 * Channel resampling (shared by the UVC source's split and the spec v8 per-stream downscale).
 *
 */

/*!
 * One row of the box-reduced intermediate grid: row @p m averages source rows
 * [m * iy, m * iy + iy) and columns in groups of @p ix. Rows are walked in
 * memory order and summed into @p acc (16-bit: ix * iy <= 256), then scaled by
 * a fixed-point reciprocal — no per-sample division. A 1 x 1 reduction of a
 * packed (step 1) channel needs no work at all: the source row itself is
 * returned.
 */
static const uint8_t *
box_row(const struct u_stereo_camera_chan *s,
        uint32_t ix,
        uint32_t iy,
        uint32_t mw,
        uint32_t m,
        uint16_t *acc,
        uint8_t *row)
{
	const size_t step = s->step;
	if (ix == 1 && iy == 1) {
		const uint8_t *p = s->base + (size_t)m * s->pitch;
		if (step == 1) {
			return p;
		}
		for (uint32_t x = 0; x < mw; x++) {
			row[x] = p[x * step];
		}
		return row;
	}
	memset(acc, 0, sizeof(uint16_t) * mw);
	for (uint32_t yy = 0; yy < iy; yy++) {
		const uint8_t *p = s->base + (size_t)(m * iy + yy) * s->pitch;
		if (ix == 1 && step == 1) {
			for (uint32_t x = 0; x < mw; x++) {
				acc[x] = (uint16_t)(acc[x] + p[x]);
			}
		} else if (ix == 1) {
			for (uint32_t x = 0; x < mw; x++) {
				acc[x] = (uint16_t)(acc[x] + p[x * step]);
			}
		} else {
			for (uint32_t x = 0; x < mw; x++) {
				const uint8_t *q = p + (size_t)x * ix * step;
				uint32_t a = 0;
				for (uint32_t xx = 0; xx < ix; xx++) {
					a += q[xx * step];
				}
				acc[x] = (uint16_t)(acc[x] + a);
			}
		}
	}
	const uint32_t div = ix * iy;
	const uint32_t recip = (65536u + div / 2) / div; // sum * recip >> 16 ~= sum / div
	for (uint32_t x = 0; x < mw; x++) {
		uint32_t v = ((uint32_t)acc[x] * recip + 32768u) >> 16;
		row[x] = (uint8_t)(v > 255 ? 255 : v);
	}
	return row;
}

//! Pixel-centre bilinear tap from a @p dst-sized grid into a @p src-sized one.
static void
tap(uint32_t i, uint32_t src, uint32_t dst, uint32_t *i0, uint32_t *i1, uint32_t *w)
{
	double f = ((double)i + 0.5) * (double)src / (double)dst - 0.5;
	if (f < 0.0) {
		f = 0.0;
	}
	if (f > (double)(src - 1)) {
		f = (double)(src - 1);
	}
	uint32_t a = (uint32_t)f;
	uint32_t wt = (uint32_t)((f - (double)a) * 256.0 + 0.5);
	if (wt >= 256) {
		a++;
		wt = 0;
	}
	if (a > src - 1) {
		a = src - 1;
	}
	*i0 = a;
	*i1 = a + 1 < src ? a + 1 : src - 1;
	*w = wt;
}

bool
u_stereo_camera_resample(const struct u_stereo_camera_chan *s, const struct u_stereo_camera_dchan *d)
{
	if (s->w == 0 || s->h == 0 || d->w == 0 || d->h == 0) {
		return false;
	}
	if (s->w == d->w && s->h == d->h) {
		for (uint32_t y = 0; y < d->h; y++) {
			const uint8_t *sp = s->base + (size_t)y * s->pitch;
			uint8_t *dp = d->base + (size_t)y * d->pitch;
			if (s->step == 1 && d->step == 1) {
				memcpy(dp, sp, d->w);
			} else {
				for (uint32_t x = 0; x < d->w; x++) {
					dp[(size_t)x * d->step] = sp[(size_t)x * s->step];
				}
			}
		}
		return true;
	}
	// Integer box pre-reduction (anti-aliasing), then bilinear for the rest.
	uint32_t ix = s->w / d->w, iy = s->h / d->h;
	ix = ix < 1 ? 1 : ix > 16 ? 16 : ix;
	iy = iy < 1 ? 1 : iy > 16 ? 16 : iy;
	const uint32_t mw = s->w / ix, mh = s->h / iy;
	uint32_t *x0 = (uint32_t *)malloc(sizeof(uint32_t) * d->w * 3);
	uint8_t *rows = (uint8_t *)malloc((size_t)mw * 2);
	uint16_t *acc = (uint16_t *)malloc(sizeof(uint16_t) * mw);
	if (x0 == NULL || rows == NULL || acc == NULL) {
		free(x0);
		free(rows);
		free(acc);
		return false;
	}
	uint32_t *x1 = x0 + d->w, *wx = x0 + 2 * d->w;
	bool h_identity = mw == d->w;
	for (uint32_t x = 0; x < d->w; x++) {
		tap(x, mw, d->w, &x0[x], &x1[x], &wx[x]);
	}
	// Two cached intermediate rows, slot = row parity: y1 is y0 or y0 + 1, so
	// the two rows one output row needs never share a slot.
	uint8_t *rowbuf[2] = {rows, rows + mw};
	const uint8_t *row[2] = {NULL, NULL};
	int64_t have[2] = {-1, -1};
	const size_t dstep = d->step;
	for (uint32_t y = 0; y < d->h; y++) {
		uint32_t y0, y1, wy;
		tap(y, mh, d->h, &y0, &y1, &wy);
		const uint32_t need[2] = {y0, y1};
		const uint8_t *r[2];
		const int rows_needed = wy == 0 ? 1 : 2; // an exact row needs no second one
		for (int k = 0; k < rows_needed; k++) {
			const uint32_t slot = need[k] & 1u;
			if (have[slot] != (int64_t)need[k]) {
				row[slot] = box_row(s, ix, iy, mw, need[k], acc, rowbuf[slot]);
				have[slot] = need[k];
			}
			r[k] = row[slot];
		}
		uint8_t *dp = d->base + (size_t)y * d->pitch;
		if (rows_needed == 1) {
			const uint8_t *r0 = r[0];
			if (h_identity) {
				for (uint32_t x = 0; x < d->w; x++) {
					dp[x * dstep] = r0[x];
				}
			} else {
				for (uint32_t x = 0; x < d->w; x++) {
					uint32_t w = wx[x];
					dp[x * dstep] = (uint8_t)((r0[x0[x]] * (256 - w) + r0[x1[x]] * w + 128) >> 8);
				}
			}
			continue;
		}
		const uint8_t *r0 = r[0], *r1 = r[1];
		for (uint32_t x = 0; x < d->w; x++) {
			uint32_t a = h_identity ? x : x0[x], b = h_identity ? x : x1[x], w = h_identity ? 0 : wx[x];
			uint32_t top = r0[a] * (256 - w) + r0[b] * w;
			uint32_t bot = r1[a] * (256 - w) + r1[b] * w;
			dp[x * dstep] = (uint8_t)((top * (256 - wy) + bot * wy + 32768) >> 16);
		}
	}
	free(x0);
	free(rows);
	free(acc);
	return true;
}

bool
u_stereo_camera_scale(uint32_t format,
                      const uint8_t *const src_planes[2],
                      const uint32_t src_pitches[2],
                      uint32_t src_width,
                      uint32_t src_height,
                      uint8_t *dst,
                      const struct u_stereo_camera_planes *dst_layout,
                      uint32_t dst_width,
                      uint32_t dst_height)
{
	if (src_planes == NULL || src_pitches == NULL || src_planes[0] == NULL || dst == NULL || dst_layout == NULL ||
	    (src_width & 1u) != 0 || (dst_width & 1u) != 0 || src_width == 0 || src_height == 0 || dst_width == 0 ||
	    dst_height == 0) {
		return false;
	}
	const uint32_t sw = src_width / 2, dw = dst_width / 2; // per eye
	for (uint32_t e = 0; e < 2; e++) {
		switch (format) {
		case 1: { // GRAY8
			struct u_stereo_camera_chan s = {src_planes[0] + (size_t)e * sw, src_pitches[0], 1, sw,
			                                 src_height};
			struct u_stereo_camera_dchan d = {dst + dst_layout->offset[0] + (size_t)e * dw,
			                                  dst_layout->pitch[0], 1, dw, dst_height};
			if (!u_stereo_camera_resample(&s, &d)) {
				return false;
			}
			break;
		}
		case 2: { // NV12: Y full res, interleaved UV at half res
			if (src_planes[1] == NULL || (sw & 1u) != 0 || (dw & 1u) != 0 || (src_height & 1u) != 0 ||
			    (dst_height & 1u) != 0 || dst_layout->plane_count < 2) {
				return false;
			}
			struct u_stereo_camera_chan sy = {src_planes[0] + (size_t)e * sw, src_pitches[0], 1, sw,
			                                  src_height};
			struct u_stereo_camera_dchan dy = {dst + dst_layout->offset[0] + (size_t)e * dw,
			                                   dst_layout->pitch[0], 1, dw, dst_height};
			if (!u_stereo_camera_resample(&sy, &dy)) {
				return false;
			}
			for (uint32_t c = 0; c < 2; c++) { // U, V: eye e's chroma starts at byte e * (width / 2)
				struct u_stereo_camera_chan su = {src_planes[1] + (size_t)e * sw + c, src_pitches[1], 2,
				                                  sw / 2, src_height / 2};
				struct u_stereo_camera_dchan du = {dst + dst_layout->offset[1] + (size_t)e * dw + c,
				                                   dst_layout->pitch[1], 2, dw / 2, dst_height / 2};
				if (!u_stereo_camera_resample(&su, &du)) {
					return false;
				}
			}
			break;
		}
		case 3: // BGRA8: four interleaved channels
			for (uint32_t c = 0; c < 4; c++) {
				struct u_stereo_camera_chan s = {src_planes[0] + (size_t)e * sw * 4 + c, src_pitches[0],
				                                 4, sw, src_height};
				struct u_stereo_camera_dchan d = {dst + dst_layout->offset[0] + (size_t)e * dw * 4 + c,
				                                  dst_layout->pitch[0], 4, dw, dst_height};
				if (!u_stereo_camera_resample(&s, &d)) {
					return false;
				}
			}
			break;
		default: return false;
		}
	}
	return true;
}

void
u_stereo_camera_mode_intrinsics(double fx,
                                double fy,
                                double cx,
                                double cy,
                                uint32_t from_w,
                                uint32_t from_h,
                                uint32_t to_w,
                                uint32_t to_h,
                                double out[4])
{
	const double s = from_w > 0 ? (double)to_w / (double)from_w : 1.0;
	out[0] = fx * s;
	out[1] = fy * s;
	out[2] = (cx + 0.5) * s - 0.5;
	out[3] = (cy + 0.5 - (double)from_h * 0.5) * s + (double)to_h * 0.5 - 0.5;
}

bool
u_stereo_camera_fit_rows(
    uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, uint32_t *out_y0, uint32_t *out_rows)
{
	if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0 || dst_w > src_w) {
		return false;
	}
	const double exact = (double)dst_h * (double)src_w / (double)dst_w;
	uint32_t rows = (uint32_t)(exact / 2.0 + 0.5) * 2u; // even (NV12)
	rows = rows < 2 ? 2 : rows;
	if (rows > src_h) {
		if (exact <= (double)src_h + 1.0) {
			rows = src_h & ~1u; // rounding only: take them all
		} else {
			return false;
		}
	}
	*out_rows = rows;
	*out_y0 = ((src_h - rows) / 2u) & ~1u;
	return true;
}

void
u_stereo_camera_scale_intrinsics(double fx,
                                 double fy,
                                 double cx,
                                 double cy,
                                 uint32_t from_w,
                                 uint32_t from_h,
                                 uint32_t to_w,
                                 uint32_t to_h,
                                 double out[4])
{
	const double sx = from_w > 0 ? (double)to_w / (double)from_w : 1.0;
	const double sy = from_h > 0 ? (double)to_h / (double)from_h : 1.0;
	out[0] = fx * sx;
	out[1] = fy * sy;
	out[2] = (cx + 0.5) * sx - 0.5;
	out[3] = (cy + 0.5) * sy - 0.5;
}
