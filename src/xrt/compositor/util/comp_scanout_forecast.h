// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The present-feedback predictor (@ref comp_weave_present_feedback.h)
 *         for a route that presents its own weaves (#3197).
 * @ingroup comp_util
 *
 * The in-process Vulkan compositor on Android tells the display processor when a
 * weave reaches the panel. Its first rule ("last") repeats the newest MEASURED
 * weave->scan-out time. When the app's frame rate does not divide the refresh
 * rate that time alternates between two refresh counts, so the last one is often
 * wrong for the next weave. This is the glue that states a forward scan-out from
 * the shared predictor instead ("forecast"): it adds no prediction of its own,
 * only the join between a weave, its present and the driver's timing record, the
 * choice between the two rules, and a score of both on the same weaves.
 *
 * ## The join
 *
 *  - @ref comp_scanout_forecast_state fills a @ref comp_scanout_weave that the
 *    FRAME keeps (on its own stack) until its present. A repaint fill releases
 *    the compositor lock while it waits for its GPU work, and an app frame may
 *    weave and present in that time; a single slot in the target would hand the
 *    fill the app frame's weave.
 *  - Every present that the presentation engine took gets the next sequence
 *    number (@ref comp_scanout_forecast_present), app frame and fill alike, in
 *    present order. That is the predictor's frame key, so its queue replay
 *    counts every frame that takes a refresh. A present without a timing record
 *    (a recycled image of a dropped frame) takes a number too, but no present
 *    id: it is counted and never reported. A frame that is not presented, or
 *    whose present failed, takes none.
 *  - A timing record names a present id, and a ring maps that id to its
 *    sequence number. Nothing is matched by position or by arrival order, so a
 *    missing record leaves the others where they belong.
 *
 * ## The rules
 *
 * The forecast is the queue-aware target, else the vsync grid's. The predictor's
 * own last resort, a median residual, is not used: this route falls back to its
 * first rule. After @ref comp_scanout_forecast_reset (a new swapchain, another
 * refresh rate) or a silence there is no forecast until enough new records came.
 *
 * Pure logic, no clock and no platform calls. The caller serialises every call
 * (the compositor lock). Unit tests: tests/tests_comp_scanout_forecast.cpp.
 */

#pragma once

#include "util/comp_weave_present_feedback.h"
#include "util/comp_weave_pf_publish.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The rule behind a published scan-out.
enum comp_scanout_rule
{
	COMP_SCANOUT_RULE_NONE = 0, //!< nothing published (0 = the DP's own default)
	COMP_SCANOUT_RULE_LAST,     //!< weave start + the last measured residual
	COMP_SCANOUT_RULE_FORECAST, //!< the vsync this weave is predicted to hit
	COMP_SCANOUT_RULES,
};

//! One weave, from its statement to its present. Kept by the frame; all zero =
//! a frame that stated nothing.
struct comp_scanout_weave
{
	uint64_t start_ns;    //!< when it was stated, 0 = never
	uint64_t last_ns;     //!< scan-out by the first rule (absolute), 0 = none
	uint64_t forecast_ns; //!< scan-out by the predictor (absolute), 0 = none
	enum comp_scanout_rule published;
	struct comp_weave_pf_statement all; //!< for the predictor's own bookkeeping
};

//! One rule's share of a summary window.
struct comp_scanout_score
{
	uint64_t exact; //!< within half a period of the actual scan-out
	uint64_t late;  //!< the frame landed later than stated
	uint64_t early; //!< the frame landed earlier than stated
};

//! One summary window (see @ref comp_scanout_forecast_take_stats).
struct comp_scanout_stats
{
	uint64_t scored;                        //!< presented weaves that the first rule had stated
	uint64_t forecast_scored;               //!< of those, weaves that had a forecast
	struct comp_scanout_score last;         //!< the first rule on them
	struct comp_scanout_score fresh;        //!< the new rule on them: the forecast, else the first rule
	uint64_t published[COMP_SCANOUT_RULES]; //!< weaves by the rule that was published
	uint64_t period_ns;                     //!< the predictor's refresh period, 0 = unknown
};

struct comp_scanout_forecast
{
	struct comp_weave_pf pf;
	uint64_t seq; //!< the newest present's sequence number; never reset
	//! Slot = present_id % COMP_WEAVE_PF_RING. seq 0 = empty or consumed.
	struct
	{
		uint32_t present_id;
		uint64_t seq;
		uint64_t last_ns;
		uint64_t forecast_ns;
	} ring[COMP_WEAVE_PF_RING];
	struct comp_scanout_stats win;
};

/*!
 * Forget everything learned: a new swapchain (the driver's records of the old
 * one are gone) or another refresh rate. The summary window is kept.
 */
static inline void
comp_scanout_forecast_reset(struct comp_scanout_forecast *f)
{
	comp_weave_pf_reset(&f->pf);
	memset(f->ring, 0, sizeof(f->ring));
}

/*!
 * State both rules for the weave that starts at @p now_ns, and pick one.
 *
 * @param last_residual_ns the last measured weave->scan-out time, 0 = none
 * @param max_horizon_ns   a horizon above this is never stated
 * @param use_forecast     publish the forecast when there is one
 * @param[out] out_weave   keep it with the frame, for @ref comp_scanout_forecast_present
 *
 * @return the horizon to publish. With the first rule this is @p last_residual_ns
 *         as it came in, also above the bound: the caller owns that check.
 */
static inline uint64_t
comp_scanout_forecast_state(struct comp_scanout_forecast *f,
                            uint64_t now_ns,
                            uint64_t last_residual_ns,
                            uint64_t max_horizon_ns,
                            bool use_forecast,
                            struct comp_scanout_weave *out_weave)
{
	struct comp_scanout_weave w;
	memset(&w, 0, sizeof(w));
	w.start_ns = now_ns;
	if (last_residual_ns != 0 && last_residual_ns <= max_horizon_ns) {
		w.last_ns = now_ns + last_residual_ns;
	}
	w.all = comp_weave_pf_state_all(&f->pf, now_ns, now_ns, false, max_horizon_ns);
	enum comp_weave_pf_source source = COMP_WEAVE_PF_SOURCE_NONE;
	const uint64_t horizon_ns = comp_weave_pf_pick(&w.all, now_ns, COMP_WEAVE_PF_MODE_QUEUE, &source);
	if (source == COMP_WEAVE_PF_SOURCE_QUEUE || source == COMP_WEAVE_PF_SOURCE_GRID) {
		w.forecast_ns = now_ns + horizon_ns;
	}

	uint64_t publish_ns = last_residual_ns;
	if (use_forecast && w.forecast_ns != 0) {
		w.published = COMP_SCANOUT_RULE_FORECAST;
		publish_ns = horizon_ns;
	} else if (w.last_ns != 0) {
		w.published = COMP_SCANOUT_RULE_LAST;
	}
	f->win.published[w.published]++;
	*out_weave = w;
	return publish_ns;
}

/*!
 * The presentation engine took a present. Call for every such present, in
 * present order, before the timing records are read.
 *
 * @param present_id        the id its timing record will carry, 0 = none will come
 * @param weave             the presented frame's own weave; NULL or all zero = it stated nothing
 * @param fallback_start_ns the start to use for a frame that stated nothing
 */
static inline void
comp_scanout_forecast_present(struct comp_scanout_forecast *f,
                              uint32_t present_id,
                              const struct comp_scanout_weave *weave,
                              uint64_t fallback_start_ns)
{
	const bool stated = weave != NULL && weave->start_ns != 0;
	const uint64_t start_ns = stated ? weave->start_ns : fallback_start_ns;
	uint64_t published_ns = 0;
	if (stated && weave->published == COMP_SCANOUT_RULE_FORECAST) {
		published_ns = weave->forecast_ns;
	} else if (stated && weave->published == COMP_SCANOUT_RULE_LAST) {
		published_ns = weave->last_ns;
	}

	f->seq++;
	comp_weave_pf_record_weave(&f->pf, f->seq, start_ns, published_ns, stated ? &weave->all : NULL, false);
	if (present_id == 0) {
		return;
	}
	const uint32_t slot = present_id % COMP_WEAVE_PF_RING;
	f->ring[slot].present_id = present_id;
	f->ring[slot].seq = f->seq;
	f->ring[slot].last_ns = stated ? weave->last_ns : 0;
	f->ring[slot].forecast_ns = stated ? weave->forecast_ns : 0;
}

static inline void
comp_scanout_score_add(struct comp_scanout_score *s, uint64_t stated_ns, uint64_t actual_ns, uint64_t period_ns)
{
	const int64_t err = (int64_t)stated_ns - (int64_t)actual_ns;
	const int64_t half = (int64_t)(period_ns / 2);
	if (err < -half) {
		s->late++;
	} else if (err > half) {
		s->early++;
	} else {
		s->exact++;
	}
}

//! The refresh period the forecast works with, 0 = unknown.
static inline uint64_t
comp_scanout_forecast_period(const struct comp_scanout_forecast *f)
{
	const uint64_t p = comp_weave_pf_published_period(&f->pf, COMP_WEAVE_PF_SOURCE_QUEUE);
	return p != 0 ? p : f->pf.panel_period_ns;
}

/*!
 * One timing record: the present with @p present_id was shown at @p actual_ns.
 * @p now_ns is the time it was read, for staleness.
 *
 * @return whether it was matched to its weave and accepted.
 */
static inline bool
comp_scanout_forecast_shown(struct comp_scanout_forecast *f, uint32_t present_id, uint64_t actual_ns, uint64_t now_ns)
{
	const uint32_t slot = present_id % COMP_WEAVE_PF_RING;
	if (present_id == 0 || f->ring[slot].present_id != present_id || f->ring[slot].seq == 0) {
		return false; // of an older swapchain or rate, already read, or too old
	}
	const uint64_t seq = f->ring[slot].seq;
	f->ring[slot].seq = 0;
	// A frame the platform dropped may carry an "invalid" time (all ones):
	// negative here, and rejected by the predictor.
	if (comp_weave_pf_report(&f->pf, seq, (int64_t)actual_ns, now_ns) != COMP_WEAVE_PF_ACCEPTED) {
		return false;
	}

	const uint64_t last_ns = f->ring[slot].last_ns;
	const uint64_t forecast_ns = f->ring[slot].forecast_ns;
	const uint64_t period_ns = comp_scanout_forecast_period(f);
	if (last_ns != 0 && period_ns != 0) {
		f->win.scored++;
		f->win.forecast_scored += forecast_ns != 0 ? 1 : 0;
		comp_scanout_score_add(&f->win.last, last_ns, actual_ns, period_ns);
		comp_scanout_score_add(&f->win.fresh, forecast_ns != 0 ? forecast_ns : last_ns, actual_ns, period_ns);
	}
	return true;
}

//! Take and clear the summary window.
static inline struct comp_scanout_stats
comp_scanout_forecast_take_stats(struct comp_scanout_forecast *f)
{
	struct comp_scanout_stats st = f->win;
	st.period_ns = comp_scanout_forecast_period(f);
	memset(&f->win, 0, sizeof(f->win));
	return st;
}

#ifdef __cplusplus
}
#endif
