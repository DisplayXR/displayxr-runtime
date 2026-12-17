// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which present-feedback prediction a weave engine publishes, and the
 *         display times it hands back (XR_DXR_weave v21 to v23).
 * @ingroup comp_util
 *
 * A weave engine states every predictor for the weave about to run
 * (comp_weave_pf_state_all), then publishes ONE of them to its display
 * processor's set_predicted_scanout slot and returns the same scan-out to the
 * caller (XrWeaveOutputDisplayTimeDXR). This is that choice, as the Windows
 * D3D11 service makes it (svc_pf_begin_weave), kept pure so an engine that has
 * no other test can be checked here:
 *
 * - mode QUEUE publishes the queue-aware target, else the grid's, else the
 *   median residual; GRID (the default) the grid's, else the median; MEDIAN
 *   the median only. state_all already filled each slot with its fallbacks;
 * - a stated scan-out at or before the weave start is not published;
 * - the display time is weave start + horizon, the next submit's is that plus
 *   the caller's frame interval in whole refresh periods
 *   (comp_weave_next_display.h).
 *
 * Used by the desktop-Linux weave engine (comp_multi_weave_linux.c). Pure
 * logic on monotonic nanoseconds. Unit tests: tests/tests_comp_weave_pf_publish.cpp.
 */

#pragma once

#include "util/comp_weave_present_feedback.h"
#include "util/comp_weave_next_display.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The predictor a route publishes (all of them are scored either way).
enum comp_weave_pf_mode
{
	COMP_WEAVE_PF_MODE_MEDIAN = 0, //!< DXR_WEAVE_PF_GRID=0
	COMP_WEAVE_PF_MODE_GRID = 1,   //!< the default
	COMP_WEAVE_PF_MODE_QUEUE = 2,  //!< DXR_WEAVE_PF_QUEUE=1
};

/*!
 * The mode the knobs select: @p queue_env "1" = QUEUE, else @p grid_env "0" =
 * MEDIAN, else GRID. Either may be NULL (unset).
 */
static inline enum comp_weave_pf_mode
comp_weave_pf_mode_from_env(const char *queue_env, const char *grid_env)
{
	if (queue_env != NULL && queue_env[0] == '1') {
		return COMP_WEAVE_PF_MODE_QUEUE;
	}
	if (grid_env != NULL && grid_env[0] == '0') {
		return COMP_WEAVE_PF_MODE_MEDIAN;
	}
	return COMP_WEAVE_PF_MODE_GRID;
}

/*!
 * The horizon to publish for a weave starting at @p start_ns, from what every
 * predictor stated (@p all). 0 = nothing (the DP keeps its own default);
 * @p out_source says which predictor it came from.
 *
 * @p grid_stated: the grid predictor itself stated this weave (its horizon was
 * non-zero and in bounds), as opposed to its slot holding the median's
 * fallback. Asked of the caller because the slot alone cannot tell: on a
 * steady panel the grid's vsync and the median residual name the same instant
 * on many weaves, and comparing the two slots (the Windows service's test)
 * then reports a grid weave as a median one.
 */
static inline uint64_t
comp_weave_pf_pick(const struct comp_weave_pf_statement *all,
                   bool grid_stated,
                   uint64_t start_ns,
                   enum comp_weave_pf_mode mode,
                   enum comp_weave_pf_source *out_source)
{
	*out_source = COMP_WEAVE_PF_SOURCE_NONE;
	if (all == NULL) {
		return 0;
	}
	const uint32_t slot = mode == COMP_WEAVE_PF_MODE_QUEUE
	                          ? COMP_WEAVE_PF_QUEUE
	                          : (mode == COMP_WEAVE_PF_MODE_GRID ? COMP_WEAVE_PF_GRID : COMP_WEAVE_PF_MEDIAN_ONLY);
	const uint64_t stated = all->scanout_ns[slot];
	if (stated <= start_ns) {
		return 0;
	}
	if (mode == COMP_WEAVE_PF_MODE_QUEUE && all->queue_used) {
		*out_source = COMP_WEAVE_PF_SOURCE_QUEUE;
	} else if (mode != COMP_WEAVE_PF_MODE_MEDIAN && grid_stated) {
		*out_source = COMP_WEAVE_PF_SOURCE_GRID;
	} else {
		*out_source = COMP_WEAVE_PF_SOURCE_MEDIAN;
	}
	return stated - start_ns;
}

//! What a weave hands back to its caller (XrWeaveOutputDisplayTimeDXR), monotonic ns.
struct comp_weave_pf_display
{
	bool valid;                 //!< false = no prediction, every time 0
	uint64_t display_ns;        //!< this weave's predicted scan-out
	uint64_t next_display_ns;   //!< the session's next submit's
	uint64_t refresh_period_ns; //!< the period both use, 0 = unknown
};

/*!
 * The display times for a weave that started at @p start_ns and published
 * @p horizon_ns from @p source. @p fallback_period_ns (0 = none) is used when
 * the predictor has no period of its own (the median, before the grid locks).
 */
static inline struct comp_weave_pf_display
comp_weave_pf_display_for(const struct comp_weave_pf *pf,
                          enum comp_weave_pf_source source,
                          uint64_t start_ns,
                          uint64_t horizon_ns,
                          const struct comp_weave_ndt *ndt,
                          uint64_t fallback_period_ns)
{
	struct comp_weave_pf_display d = {false, 0, 0, 0};
	if (pf == NULL || source == COMP_WEAVE_PF_SOURCE_NONE || horizon_ns == 0 || start_ns == 0) {
		return d;
	}
	uint64_t period_ns = comp_weave_pf_published_period(pf, source);
	if (period_ns == 0) {
		period_ns = fallback_period_ns;
	}
	d.valid = true;
	d.display_ns = start_ns + horizon_ns;
	d.next_display_ns = comp_weave_ndt_next_display(d.display_ns, period_ns, comp_weave_ndt_median_interval(ndt));
	d.refresh_period_ns = period_ns;
	return d;
}

#ifdef __cplusplus
}
#endif
