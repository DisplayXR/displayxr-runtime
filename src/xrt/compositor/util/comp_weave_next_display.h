// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The predicted display time of a present-owner session's NEXT weave
 *         submit (XR_DXR_weave spec v23, XrWeaveOutputDisplayTimeDXR).
 * @ingroup comp_util
 *
 * The present-feedback predictor (comp_weave_present_feedback.h) states the
 * scan-out of the weave about to run. A present-owner also wants the scan-out
 * of the frame it renders NEXT, so it can hand its content that time instead of
 * a fixed look-ahead. That is this weave's scan-out plus the caller's frame
 * interval, snapped to whole refresh periods:
 *
 *   next = display + period * k,   k = round(median_interval / period), k >= 1
 *
 * - median_interval is the median of the last @ref COMP_WEAVE_NDT_WINDOW
 *   intervals between the STARTS of the session's frames (a frame split over
 *   several submits counts once: only a submit that does not join the previous
 *   one is noted). The median ignores the odd hitch; an interval longer than
 *   @ref COMP_WEAVE_NDT_MAX_INTERVAL_NS is a pause, not a rate, and is dropped.
 * - With no period (unknown) next = display + median_interval; with no interval
 *   yet either, next = display.
 *
 * Pure logic on monotonic nanoseconds, no clock and no platform calls. Unit
 * tests: tests/tests_comp_weave_present_feedback.cpp.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Frame intervals the median is taken over.
#define COMP_WEAVE_NDT_WINDOW 15
//! An interval above this is a pause (hidden tab, idle page), not a frame rate.
#define COMP_WEAVE_NDT_MAX_INTERVAL_NS (250ULL * 1000ULL * 1000ULL)

//! A session's recent frame intervals.
struct comp_weave_ndt
{
	uint64_t last_start_ns; //!< start of the newest frame noted, 0 = none
	uint64_t interval_ns[COMP_WEAVE_NDT_WINDOW];
	uint32_t count; //!< valid entries in interval_ns
	uint32_t next;  //!< ring write position
};

static inline void
comp_weave_ndt_reset(struct comp_weave_ndt *n)
{
	memset(n, 0, sizeof(*n));
}

/*!
 * Note the start of a frame. Call once per presented frame: skip the submits
 * that join the previous one (the later chunks of a split frame).
 */
static inline void
comp_weave_ndt_note_frame(struct comp_weave_ndt *n, uint64_t start_ns)
{
	if (n == NULL || start_ns == 0) {
		return;
	}
	if (n->last_start_ns != 0 && start_ns > n->last_start_ns) {
		const uint64_t d = start_ns - n->last_start_ns;
		if (d <= COMP_WEAVE_NDT_MAX_INTERVAL_NS) {
			n->interval_ns[n->next] = d;
			n->next = (n->next + 1) % COMP_WEAVE_NDT_WINDOW;
			if (n->count < COMP_WEAVE_NDT_WINDOW) {
				n->count++;
			}
		}
	}
	n->last_start_ns = start_ns;
}

//! Median of the recent frame intervals, 0 = none yet.
static inline uint64_t
comp_weave_ndt_median_interval(const struct comp_weave_ndt *n)
{
	if (n == NULL || n->count == 0) {
		return 0;
	}
	uint64_t v[COMP_WEAVE_NDT_WINDOW];
	const uint32_t c = n->count;
	for (uint32_t i = 0; i < c; i++) {
		v[i] = n->interval_ns[i];
	}
	for (uint32_t i = 1; i < c; i++) { // insertion sort, c <= 15
		const uint64_t x = v[i];
		uint32_t j = i;
		while (j > 0 && v[j - 1] > x) {
			v[j] = v[j - 1];
			j--;
		}
		v[j] = x;
	}
	return (c & 1u) != 0 ? v[c / 2] : (v[c / 2 - 1] + v[c / 2]) / 2;
}

/*!
 * Refresh periods between one frame and the next: @p interval_ns rounded to
 * the nearest whole @p period_ns, at least 1. 1 when either is unknown (0).
 */
static inline uint32_t
comp_weave_ndt_refreshes_per_frame(uint64_t interval_ns, uint64_t period_ns)
{
	if (interval_ns == 0 || period_ns == 0) {
		return 1;
	}
	const uint64_t k = (interval_ns + period_ns / 2) / period_ns;
	return k < 1 ? 1u : (k > 0xFFFFu ? 0xFFFFu : (uint32_t)k);
}

/*!
 * Predicted scan-out of the next frame, from this frame's @p display_ns (0 =
 * none: returns 0), the panel @p period_ns (0 = unknown) and the median frame
 * @p interval_ns (0 = none yet). See the file comment.
 */
static inline uint64_t
comp_weave_ndt_next_display(uint64_t display_ns, uint64_t period_ns, uint64_t interval_ns)
{
	if (display_ns == 0) {
		return 0;
	}
	if (period_ns == 0) {
		return display_ns + interval_ns;
	}
	return display_ns + period_ns * comp_weave_ndt_refreshes_per_frame(interval_ns, period_ns);
}

#ifdef __cplusplus
}
#endif
