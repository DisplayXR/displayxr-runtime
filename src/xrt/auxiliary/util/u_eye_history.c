// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Short timestamped ring of viewer eye-position sets, sampled at a
 *         target time (ADR-054 §4.1 / N6 Part 1, #2144). See the header.
 * @ingroup aux_util
 */

#include "u_eye_history.h"

#include <math.h>
#include <string.h>


/*
 *
 * Ring helpers (caller holds the mutex).
 *
 */

//! Index of the i-th sample from the oldest (0) to the newest (count - 1).
static inline uint32_t
slot(const struct u_eye_history *h, uint32_t i)
{
	return (h->head + U_EYE_HISTORY_SIZE - h->count + i) % U_EYE_HISTORY_SIZE;
}

static inline const struct u_eye_history_entry *
at(const struct u_eye_history *h, uint32_t i)
{
	return &h->ring[slot(h, i)];
}

static inline struct u_eye_history_entry *
latest(struct u_eye_history *h)
{
	return &h->ring[slot(h, h->count - 1)];
}

static inline float
lerpf(float a, float b, float t)
{
	return a + (b - a) * t;
}

//! Positions lerped per eye; the other fields set by the caller.
static void
lerp_eyes(const struct xrt_eye_positions *a, const struct xrt_eye_positions *b, float t, struct xrt_eye_positions *out)
{
	const uint32_t max = (uint32_t)(sizeof(a->eyes) / sizeof(a->eyes[0]));
	const uint32_t n = a->count < max ? a->count : max;
	for (uint32_t i = 0; i < n; i++) {
		out->eyes[i].x = lerpf(a->eyes[i].x, b->eyes[i].x, t);
		out->eyes[i].y = lerpf(a->eyes[i].y, b->eyes[i].y, t);
		out->eyes[i].z = lerpf(a->eyes[i].z, b->eyes[i].z, t);
	}
	out->count = a->count;
}


/*
 *
 * The fitted prediction (u_eye_history_get_fit). Pure: a function of the ring
 * and the target, nothing remembered between queries.
 *
 */

struct vec3d
{
	double x, y, z;
};

static double
fade01(double t)
{
	t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
	return t * t * (3.0 - 2.0 * t);
}

/*!
 * How far the motion is carried for a target @p lead_ns past the newest
 * sample: the lead itself up to FULL, then levelling off towards MAX with no
 * corner, and back to zero between FADE and MAX_AGE (where the stale answer,
 * the newest sample itself, takes over). Continuous everywhere.
 */
static int64_t
carried_ns(int64_t lead_ns)
{
	if (lead_ns <= U_EYE_HISTORY_FIT_FULL_NS) {
		return lead_ns;
	}
	const double room = (double)(U_EYE_HISTORY_FIT_MAX_NS - U_EYE_HISTORY_FIT_FULL_NS);
	const double past = (double)(lead_ns - U_EYE_HISTORY_FIT_FULL_NS);
	const double carried = (double)U_EYE_HISTORY_FIT_FULL_NS + room * (1.0 - exp(-past / room));
	const double fade = fade01((double)(lead_ns - U_EYE_HISTORY_FIT_FADE_NS) /
	                           (double)(U_EYE_HISTORY_MAX_AGE_NS - U_EYE_HISTORY_FIT_FADE_NS));
	return (int64_t)(carried * (1.0 - fade));
}

//! The mean of a sample's eyes: the point whose motion is predicted.
static struct vec3d
midpoint(const struct xrt_eye_positions *e)
{
	struct vec3d m = {0.0, 0.0, 0.0};
	for (uint32_t i = 0; i < e->count; i++) {
		m.x += (double)e->eyes[i].x;
		m.y += (double)e->eyes[i].y;
		m.z += (double)e->eyes[i].z;
	}
	m.x /= (double)e->count;
	m.y /= (double)e->count;
	m.z /= (double)e->count;
	return m;
}

/*!
 * Slope (m/s) of the weighted least-squares line through the newest samples
 * of @p v. @p age_s is each sample's age (0 = the newest, first). The window is
 * @p window_s of capture time but at least @p min_n samples; inside it the
 * weight falls linearly with age, so a sample leaves the window quietly.
 * Two samples cannot tell motion from noise: their slope counts half.
 *
 * The line still slopes for a while after the head stopped or turned. So the
 * slope is held against the newest motion alone, over at least @p recent_s: it
 * may not exceed RECENT_GAIN times that, and is zero when that points the
 * other way.
 */
static double
fit_slope(const double *age_s, const double *v, uint32_t n, double window_s, uint32_t min_n, double recent_s)
{
	uint32_t used = 0;
	while (used < n && (used < min_n || age_s[used] <= window_s)) {
		used++;
	}
	if (used < 2) {
		return 0.0;
	}
	const double span = age_s[used - 1] > window_s ? age_s[used - 1] : window_s;
	double sw = 0.0, st = 0.0, sv = 0.0;
	for (uint32_t i = 0; i < used; i++) {
		const double w = 1.0 - U_EYE_HISTORY_FIT_TAPER * age_s[i] / span;
		sw += w;
		st -= w * age_s[i];
		sv += w * v[i];
	}
	const double mt = st / sw, mv = sv / sw;
	double num = 0.0, den = 0.0;
	for (uint32_t i = 0; i < used; i++) {
		const double w = 1.0 - U_EYE_HISTORY_FIT_TAPER * age_s[i] / span;
		const double t = -age_s[i] - mt;
		num += w * t * (v[i] - mv);
		den += w * t * t;
	}
	const double slope = (used == 2 ? 0.5 : 1.0) * num / den; // den > 0: the ages strictly increase

	uint32_t back = 1;
	while (back + 1 < used && age_s[back] < recent_s) {
		back++;
	}
	const double most = U_EYE_HISTORY_FIT_RECENT_GAIN * (v[0] - v[back]) / age_s[back];
	if (most * slope <= 0.0) {
		return 0.0;
	}
	return fabs(most) < fabs(slope) ? most : slope;
}

/*!
 * The midpoint's velocity from the newest run of samples that describe one
 * tracked viewer in one layout. The run ends (going back in time) at a
 * tracking loss, a layout change, a gap, or a stamp that does not decrease.
 * @return false when the newest sample stands alone.
 */
static bool
fit_velocity(const struct u_eye_history *h, struct vec3d *out)
{
	const struct u_eye_history_entry *newest = at(h, h->count - 1);
	const uint32_t max_eyes = (uint32_t)(sizeof(newest->eyes.eyes) / sizeof(newest->eyes.eyes[0]));
	if (!newest->eyes.is_tracking || newest->eyes.count == 0 || newest->eyes.count > max_eyes) {
		return false;
	}
	double age_s[U_EYE_HISTORY_FIT_MAX_SAMPLES];
	double x[U_EYE_HISTORY_FIT_MAX_SAMPLES], y[U_EYE_HISTORY_FIT_MAX_SAMPLES], z[U_EYE_HISTORY_FIT_MAX_SAMPLES];
	uint32_t n = 0;
	int64_t later_ns = newest->ts_ns;
	for (uint32_t back = 0; back < h->count && n < U_EYE_HISTORY_FIT_MAX_SAMPLES; back++) {
		const struct u_eye_history_entry *e = at(h, h->count - 1 - back);
		if (back > 0 && (!e->eyes.is_tracking || e->eyes.count != newest->eyes.count || e->ts_ns >= later_ns ||
		                 later_ns - e->ts_ns > U_EYE_HISTORY_FIT_GAP_NS)) {
			break;
		}
		later_ns = e->ts_ns;
		const struct vec3d m = midpoint(&e->eyes);
		age_s[n] = (double)(newest->ts_ns - e->ts_ns) * 1e-9;
		x[n] = m.x;
		y[n] = m.y;
		z[n] = m.z;
		n++;
	}
	if (n < 2) {
		return false;
	}
	const double w_xy = (double)U_EYE_HISTORY_FIT_WINDOW_XY_NS * 1e-9;
	const double w_z = (double)U_EYE_HISTORY_FIT_WINDOW_Z_NS * 1e-9;
	const double r_xy = (double)U_EYE_HISTORY_FIT_RECENT_XY_NS * 1e-9;
	const double r_z = (double)U_EYE_HISTORY_FIT_RECENT_Z_NS * 1e-9;
	out->x = fit_slope(age_s, x, n, w_xy, U_EYE_HISTORY_FIT_MIN_SAMPLES_XY, r_xy);
	out->y = fit_slope(age_s, y, n, w_xy, U_EYE_HISTORY_FIT_MIN_SAMPLES_XY, r_xy);
	out->z = fit_slope(age_s, z, n, w_z, U_EYE_HISTORY_FIT_MIN_SAMPLES_Z, r_z);
	return true;
}

/*!
 * @p newest moved as a whole by the fitted motion, speed and distance limited.
 * One common offset: the eye separation stays exactly the newest sample's.
 */
static void
predict_fit(const struct xrt_eye_positions *newest,
            const struct vec3d *vel,
            int64_t ahead_ns,
            struct xrt_eye_positions *out)
{
	const double speed = sqrt(vel->x * vel->x + vel->y * vel->y + vel->z * vel->z);
	const double limited = speed < U_EYE_HISTORY_FIT_MAX_SPEED_M_S ? speed : U_EYE_HISTORY_FIT_MAX_SPEED_M_S;
	double dist = limited * (double)ahead_ns * 1e-9;
	dist = dist < U_EYE_HISTORY_FIT_MAX_DISTANCE_M ? dist : U_EYE_HISTORY_FIT_MAX_DISTANCE_M;
	const double k = speed > 0.0 ? dist / speed : 0.0;
	*out = *newest;
	for (uint32_t i = 0; i < newest->count; i++) {
		out->eyes[i].x = (float)((double)newest->eyes[i].x + vel->x * k);
		out->eyes[i].y = (float)((double)newest->eyes[i].y + vel->y * k);
		out->eyes[i].z = (float)((double)newest->eyes[i].z + vel->z * k);
	}
}


/*
 *
 * 'Exported' functions.
 *
 */

void
u_eye_history_init(struct u_eye_history *h)
{
	memset(h, 0, sizeof(*h));
	os_mutex_init(&h->mutex);
}

void
u_eye_history_destroy(struct u_eye_history *h)
{
	os_mutex_destroy(&h->mutex);
	h->count = 0;
	h->head = 0;
}

void
u_eye_history_clear(struct u_eye_history *h)
{
	os_mutex_lock(&h->mutex);
	h->count = 0;
	h->head = 0;
	os_mutex_unlock(&h->mutex);
}

bool
u_eye_history_push(struct u_eye_history *h, const struct xrt_eye_positions *eyes, int64_t ts_ns)
{
	if (eyes == NULL || !eyes->valid) {
		return false; // Nothing to interpolate in an invalid answer.
	}

	os_mutex_lock(&h->mutex);
	if (h->count > 0) {
		struct u_eye_history_entry *l = latest(h);
		if (ts_ns < l->ts_ns) {
			os_mutex_unlock(&h->mutex);
			return false; // Out of order: the ring is time-sorted by construction.
		}
		if (ts_ns == l->ts_ns) {
			l->eyes = *eyes; // Same instant: the newer answer replaces it.
			os_mutex_unlock(&h->mutex);
			return true;
		}
	}
	struct u_eye_history_entry *e = &h->ring[h->head];
	e->eyes = *eyes;
	e->ts_ns = ts_ns;
	h->head = (h->head + 1) % U_EYE_HISTORY_SIZE;
	if (h->count < U_EYE_HISTORY_SIZE) {
		h->count++;
	}
	os_mutex_unlock(&h->mutex);
	return true;
}

//! What a target past the newest sample gets. Everything else is common to all three.
enum past_newest
{
	PAST_NEWEST_HOLD,       //!< the newest sample
	PAST_NEWEST_TWO_SAMPLE, //!< the newest two samples' velocity, capped
	PAST_NEWEST_FIT,        //!< the fitted velocity, eased and limited
};

static enum u_eye_history_result
get_impl(struct u_eye_history *h, int64_t target_ns, enum past_newest past, struct xrt_eye_positions *out)
{
	os_mutex_lock(&h->mutex);
	if (h->count == 0) {
		os_mutex_unlock(&h->mutex);
		return U_EYE_HISTORY_RESULT_EMPTY;
	}

	const struct u_eye_history_entry *newest = at(h, h->count - 1);
	const struct u_eye_history_entry *oldest = at(h, 0);
	enum u_eye_history_result r;

	if (target_ns >= newest->ts_ns) {
		const int64_t age_ns = target_ns - newest->ts_ns;
		if (age_ns == 0) {
			*out = newest->eyes;
			out->timestamp_ns = target_ns;
			r = U_EYE_HISTORY_RESULT_EXACT;
		} else if (age_ns > U_EYE_HISTORY_MAX_AGE_NS) {
			// Last known, not tracking: the contract never hands out zeros.
			*out = newest->eyes;
			out->is_tracking = false;
			out->timestamp_ns = newest->ts_ns;
			r = U_EYE_HISTORY_RESULT_STALE;
		} else {
			// Velocity from the newest two samples when they describe the
			// same tracked layout; otherwise hold the latest.
			const struct u_eye_history_entry *prev = h->count >= 2 ? at(h, h->count - 2) : NULL;
			const bool have_velocity = past == PAST_NEWEST_TWO_SAMPLE && prev != NULL &&
			                           prev->ts_ns < newest->ts_ns &&
			                           prev->eyes.count == newest->eyes.count && prev->eyes.is_tracking &&
			                           newest->eyes.is_tracking;
			struct vec3d vel;
			if (past == PAST_NEWEST_FIT && fit_velocity(h, &vel)) {
				const int64_t ahead_ns = carried_ns(age_ns);
				predict_fit(&newest->eyes, &vel, ahead_ns, out);
				out->timestamp_ns = newest->ts_ns + ahead_ns;
				r = U_EYE_HISTORY_RESULT_EXTRAPOLATED;
			} else if (have_velocity) {
				const int64_t dt_ns = newest->ts_ns - prev->ts_ns;
				const int64_t ahead_ns = age_ns < U_EYE_HISTORY_MAX_EXTRAPOLATE_NS
				                             ? age_ns
				                             : U_EYE_HISTORY_MAX_EXTRAPOLATE_NS;
				// t > 1 on the prev->newest segment extrapolates it.
				const float t = 1.0f + (float)ahead_ns / (float)dt_ns;
				*out = newest->eyes;
				lerp_eyes(&prev->eyes, &newest->eyes, t, out);
				out->timestamp_ns = newest->ts_ns + ahead_ns;
				r = U_EYE_HISTORY_RESULT_EXTRAPOLATED;
			} else {
				*out = newest->eyes;
				out->timestamp_ns = newest->ts_ns;
				r = U_EYE_HISTORY_RESULT_LATEST;
			}
		}
	} else if (target_ns <= oldest->ts_ns) {
		*out = oldest->eyes;
		out->timestamp_ns = oldest->ts_ns;
		r = target_ns == oldest->ts_ns ? U_EYE_HISTORY_RESULT_EXACT : U_EYE_HISTORY_RESULT_BEFORE_OLDEST;
	} else {
		// Strictly inside (oldest, newest): find the first sample at or
		// after the target; its predecessor is strictly before it.
		uint32_t hi = 1;
		while (hi < h->count && at(h, hi)->ts_ns < target_ns) {
			hi++;
		}
		const struct u_eye_history_entry *b = at(h, hi);
		const struct u_eye_history_entry *a = at(h, hi - 1);
		if (b->ts_ns == target_ns) {
			*out = b->eyes;
			out->timestamp_ns = target_ns;
			r = U_EYE_HISTORY_RESULT_EXACT;
		} else {
			if (a->eyes.count == b->eyes.count) {
				const float t = (float)(target_ns - a->ts_ns) / (float)(b->ts_ns - a->ts_ns);
				*out = b->eyes;
				lerp_eyes(&a->eyes, &b->eyes, t, out);
			} else {
				*out = b->eyes; // Layout changed between them: the newer one.
			}
			// A tracking-lost edge is never interpolated away.
			out->is_tracking = a->eyes.is_tracking && b->eyes.is_tracking;
			out->timestamp_ns = target_ns;
			r = U_EYE_HISTORY_RESULT_INTERPOLATED;
		}
	}
	out->valid = true;
	os_mutex_unlock(&h->mutex);
	return r;
}

enum u_eye_history_result
u_eye_history_get(struct u_eye_history *h, int64_t target_ns, struct xrt_eye_positions *out)
{
	return get_impl(h, target_ns, PAST_NEWEST_TWO_SAMPLE, out);
}

enum u_eye_history_result
u_eye_history_get_fit(struct u_eye_history *h, int64_t target_ns, struct xrt_eye_positions *out)
{
	return get_impl(h, target_ns, PAST_NEWEST_FIT, out);
}

enum u_eye_history_result
u_eye_history_get_clamped(struct u_eye_history *h, int64_t target_ns, struct xrt_eye_positions *out)
{
	return get_impl(h, target_ns, PAST_NEWEST_HOLD, out);
}

bool
u_eye_history_get_latest(struct u_eye_history *h, int64_t *out_ts_ns, struct xrt_eye_positions *out)
{
	os_mutex_lock(&h->mutex);
	if (h->count == 0) {
		os_mutex_unlock(&h->mutex);
		return false;
	}
	const struct u_eye_history_entry *l = latest(h);
	if (out_ts_ns != NULL) {
		*out_ts_ns = l->ts_ns;
	}
	if (out != NULL) {
		*out = l->eyes;
	}
	os_mutex_unlock(&h->mutex);
	return true;
}

uint32_t
u_eye_history_get_size(struct u_eye_history *h)
{
	os_mutex_lock(&h->mutex);
	const uint32_t n = h->count;
	os_mutex_unlock(&h->mutex);
	return n;
}

const char *
u_eye_history_result_str(enum u_eye_history_result r)
{
	switch (r) {
	case U_EYE_HISTORY_RESULT_EMPTY: return "empty";
	case U_EYE_HISTORY_RESULT_EXACT: return "exact";
	case U_EYE_HISTORY_RESULT_INTERPOLATED: return "interpolated";
	case U_EYE_HISTORY_RESULT_EXTRAPOLATED: return "extrapolated";
	case U_EYE_HISTORY_RESULT_LATEST: return "latest";
	case U_EYE_HISTORY_RESULT_STALE: return "stale";
	case U_EYE_HISTORY_RESULT_BEFORE_OLDEST: return "before-oldest";
	default: return "?";
	}
}
