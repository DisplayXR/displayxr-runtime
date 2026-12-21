// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Refresh coverage of app presents + fill presents, for the late-weave
 *         governor's "repaints are flowing" hold (#1339) under hub fill.
 *
 * The governor (comp_weave_latency_win.h, late_weave_governor::on_mark) keys
 * starvation and slip-rate escalation on the APP's weave-mark interval. A
 * GPU-bound app at 20-40 fps on a 60 Hz panel reads as a saturated queue there
 * and escalates the frame-latency depth 1 -> 2 -> 3, although the refreshes it
 * misses are what the hub fill (DXR_HUB_FILL) re-weaves with fresh eyes. Extra
 * queue depth then buys no throughput (the panel already gets a weave per
 * refresh) and costs a period of motion-to-photon per level.
 *
 * This answers one question, as pure logic: over the last closed window, did
 * app presents plus fill presents cover at least 90 % of the panel's refreshes,
 * with at least one fill among them? While that holds the governor treats the
 * pipeline as filled, not saturated. A window of no presents at all is not a
 * verdict, and a verdict older than two windows is stale (false), so a paused
 * or hidden app falls back to the ordinary rules.
 *
 * Single writer (the presenting threads, serialised by the hub's mutex); read
 * by the same threads under the same lock.
 *
 * @ingroup comp_util
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Window length. Short enough that a hold reacts within a second.
#define COMP_FILL_COVERAGE_WINDOW_NS (500ull * 1000 * 1000)
//! Coverage threshold, percent of the window's refreshes.
#define COMP_FILL_COVERAGE_PCT 90u

struct comp_fill_coverage
{
	uint64_t win_start_ns;                        //!< 0 = no window open yet.
	uint32_t app;                                 //!< App presents in the open window.
	uint32_t fill;                                //!< Fill presents in the open window.
	bool healthy;                                 //!< Verdict of the last closed window.
	uint64_t verdict_ns;                          //!< When that verdict was made; 0 = never.
	uint32_t last_app, last_fill, last_refreshes; //!< The last closed window, for the log.
};

/*!
 * The verdict for one closed window: (app + fill) presents >= 90 % of the
 * refreshes the window spanned, and at least one fill. Pure.
 */
static inline bool
comp_fill_coverage_window_healthy(uint32_t app, uint32_t fill, uint64_t window_ns, uint64_t period_ns)
{
	if (period_ns == 0 || window_ns == 0 || fill == 0) {
		return false;
	}
	const uint64_t refreshes = window_ns / period_ns;
	if (refreshes == 0) {
		return false;
	}
	return (uint64_t)(app + fill) * 100u >= refreshes * COMP_FILL_COVERAGE_PCT;
}

/*!
 * Count one present at @p now_ns (an app present when @p is_fill is false).
 * Closes the open window first when it has run its length.
 */
static inline void
comp_fill_coverage_note(struct comp_fill_coverage *c, uint64_t now_ns, bool is_fill, uint64_t period_ns)
{
	if (c->win_start_ns == 0 || now_ns < c->win_start_ns) {
		c->win_start_ns = now_ns;
		c->app = 0;
		c->fill = 0;
	} else if (now_ns - c->win_start_ns >= COMP_FILL_COVERAGE_WINDOW_NS) {
		const uint64_t span = now_ns - c->win_start_ns;
		// A window far longer than its length had a gap in it (a pause, a
		// hidden window): no verdict, start over.
		if (span < 2 * COMP_FILL_COVERAGE_WINDOW_NS) {
			c->healthy = comp_fill_coverage_window_healthy(c->app, c->fill, span, period_ns);
			c->verdict_ns = now_ns;
			c->last_app = c->app;
			c->last_fill = c->fill;
			c->last_refreshes = period_ns != 0 ? (uint32_t)(span / period_ns) : 0;
		} else {
			c->healthy = false;
			c->verdict_ns = 0;
		}
		c->win_start_ns = now_ns;
		c->app = 0;
		c->fill = 0;
	}
	if (is_fill) {
		c->fill++;
	} else {
		c->app++;
	}
}

//! Is the pipeline filled (not saturated) right now? A stale verdict is false.
static inline bool
comp_fill_coverage_healthy(const struct comp_fill_coverage *c, uint64_t now_ns)
{
	if (!c->healthy || c->verdict_ns == 0 || now_ns < c->verdict_ns) {
		return false;
	}
	return now_ns - c->verdict_ns < 2 * COMP_FILL_COVERAGE_WINDOW_NS;
}

#ifdef __cplusplus
}
#endif
