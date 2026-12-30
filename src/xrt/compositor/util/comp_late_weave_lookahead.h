// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  App-visible wait_frame→scanout lookahead (#867).
 *
 * Split out of comp_weave_latency_win.h so the Vulkan target — which is
 * cross-platform and carries its own present_wait harness — can share the
 * formula without pulling DXGI in.
 *
 * @ingroup comp_util
 */

#pragma once

#include <stdint.h>
#include <stdlib.h>

/*!
 * The interval from an `xrWaitFrame` return to the moment the frame the app is
 * about to render reaches photons.
 *
 * Every in-process compositor used to answer this with a hardcoded
 * `period × 2`. That constant is right in exactly one situation — an app
 * keeping up at queue depth 1, where it spends one refresh rendering and the
 * frame scans out one refresh after the weave. It goes wrong in both terms the
 * moment the pipeline leaves that point: the late-weave governor backing off
 * pushes scanout further out, and a backed-off app is by definition not
 * keeping up, so its own frame cost exceeds a refresh too. The app then
 * renders geometry and view poses for T while the frame lands at T + Δ.
 *
 * This is invisible to throughput metrics by construction: the display
 * processor re-predicts the *eyes* at weave time, so the weave itself stays
 * correct and fps/latency gates all pass. What goes stale is the projection
 * the app already baked into the frame.
 *
 * Both terms are measured rather than assumed — @p interval_ema_ns is the
 * observed frame-to-frame cost, @p measured_r_ns the weave→scanout residual
 * from present statistics or `vkWaitForPresentKHR`. In the healthy case the
 * sum evaluates to ≈2 periods on its own, reproducing the old constant without
 * special-casing it, which is what makes this safe to switch on by default.
 *
 * @return 0 when either term is unmeasured — the caller keeps its fallback.
 */
static inline uint64_t
late_weave_lookahead_ns(double interval_ema_ns, uint64_t measured_r_ns, double period_ns)
{
	// Diagnostic escape hatch: DXR_PREDICT_LEGACY=1 restores the pre-#867
	// `period × 2` constant, so the two behaviours can be A/B'd from one
	// binary in one session. Kept because the failure this fixes is only
	// judgeable by eye (geometry lag under head motion), and a build-to-build
	// comparison would confound it with every other difference between them.
	{
		static int legacy = -1;
		if (legacy < 0) {
			const char *e = getenv("DXR_PREDICT_LEGACY");
			legacy = (e != NULL && e[0] == '1') ? 1 : 0;
		}
		if (legacy == 1) {
			return 0;
		}
	}
	if (measured_r_ns == 0 || interval_ema_ns <= 0.0 || period_ns <= 0.0) {
		return 0;
	}
	double lookahead = interval_ema_ns + (double)measured_r_ns;
	// A hitch must not throw the prediction far into the future, and a
	// bogusly small sample must not predict the past.
	const double lo = period_ns;
	const double hi = period_ns * 8.0;
	if (lookahead < lo) {
		lookahead = lo;
	} else if (lookahead > hi) {
		lookahead = hi;
	}
	return (uint64_t)lookahead;
}

/*!
 * @name Desktop Linux: the weave->scanout half from present statistics
 *
 * On desktop Linux the vk_native target measures weave start -> first pixel
 * from the window system's present times (VK_EXT_present_timing when live,
 * else wp_presentation / X11 Present, else vkWaitForPresentKHR), the same
 * statistics its #206 horizon comes from. One sample per presented frame is
 * noisy on a composited desktop (a single late commit reads a whole period
 * high), so the lookahead takes the median of the last few samples rather than
 * the last one. The window is short (9 frames, ~150 ms at 60 Hz) so a GPU clock
 * change or a queue depth change is followed within a few frames.
 * @{
 */

#define LATE_WEAVE_R_WINDOW 9
//! Fewer samples than this: unmeasured (0), the caller keeps its fallback.
#define LATE_WEAVE_R_WINDOW_MIN 3

struct late_weave_r_window
{
	uint64_t v[LATE_WEAVE_R_WINDOW];
	uint32_t count; //!< valid entries, up to LATE_WEAVE_R_WINDOW
	uint32_t next;  //!< ring write index
};

static inline void
late_weave_r_window_reset(struct late_weave_r_window *w)
{
	if (w == NULL) {
		return;
	}
	w->count = 0;
	w->next = 0;
}

//! Add one measured weave start -> scanout interval. 0 is ignored.
static inline void
late_weave_r_window_add(struct late_weave_r_window *w, uint64_t r_ns)
{
	if (w == NULL || r_ns == 0) {
		return;
	}
	w->v[w->next] = r_ns;
	w->next = (w->next + 1) % LATE_WEAVE_R_WINDOW;
	if (w->count < LATE_WEAVE_R_WINDOW) {
		w->count++;
	}
}

//! Median of the window (upper middle for an even count); 0 below LATE_WEAVE_R_WINDOW_MIN.
static inline uint64_t
late_weave_r_window_median(const struct late_weave_r_window *w)
{
	if (w == NULL || w->count < LATE_WEAVE_R_WINDOW_MIN) {
		return 0;
	}
	uint64_t sorted[LATE_WEAVE_R_WINDOW];
	const uint32_t n = w->count;
	for (uint32_t i = 0; i < n; i++) { // insertion sort, n <= 9
		const uint64_t x = w->v[i];
		uint32_t j = i;
		while (j > 0 && sorted[j - 1] > x) {
			sorted[j] = sorted[j - 1];
			j--;
		}
		sorted[j] = x;
	}
	return sorted[n / 2];
}

/*!
 * #867 on desktop Linux: @ref late_weave_lookahead_ns with the weave->scanout
 * half taken from the measured window. Both halves must be timed from the SAME
 * weave-start stamp, so that their sum is xrWaitFrame return -> first pixel
 * whatever the pacing tier did in between.
 *
 * @return 0 when either half is unmeasured (or DXR_PREDICT_LEGACY=1): the
 *         caller keeps its fallback.
 */
static inline uint64_t
late_weave_lookahead_from_window_ns(double wait_to_weave_ema_ns, const struct late_weave_r_window *w, double period_ns)
{
	return late_weave_lookahead_ns(wait_to_weave_ema_ns, late_weave_r_window_median(w), period_ns);
}

/*!
 * Score of the display time handed to the app: for each frame whose present
 * time came back, the frame's real first-pixel time minus the predicted display
 * time xrWaitFrame returned for it. Positive = the frame lit later than the app
 * was told. Diagnostics only.
 */
struct late_weave_display_err
{
	uint32_t n;
	uint32_t within_half_period; //!< |error| < period / 2: the right vsync
	int64_t sum_ns;
	uint64_t sum_abs_ns;
	int64_t min_ns;
	int64_t max_ns;
};

static inline void
late_weave_display_err_add(struct late_weave_display_err *e, int64_t err_ns, uint64_t period_ns)
{
	if (e == NULL) {
		return;
	}
	if (e->n == 0 || err_ns < e->min_ns) {
		e->min_ns = err_ns;
	}
	if (e->n == 0 || err_ns > e->max_ns) {
		e->max_ns = err_ns;
	}
	e->n++;
	e->sum_ns += err_ns;
	const uint64_t a = err_ns < 0 ? (uint64_t)(-err_ns) : (uint64_t)err_ns;
	e->sum_abs_ns += a;
	if (period_ns != 0 && a < period_ns / 2) {
		e->within_half_period++;
	}
}

//! Take and clear.
static inline struct late_weave_display_err
late_weave_display_err_take(struct late_weave_display_err *e)
{
	struct late_weave_display_err out = {0, 0, 0, 0, 0, 0};
	if (e == NULL) {
		return out;
	}
	out = *e;
	e->n = 0;
	e->within_half_period = 0;
	e->sum_ns = 0;
	e->sum_abs_ns = 0;
	e->min_ns = 0;
	e->max_ns = 0;
	return out;
}

/*! @} */
