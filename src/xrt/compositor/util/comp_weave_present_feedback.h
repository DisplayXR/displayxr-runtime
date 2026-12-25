// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #206 on a present-owner route: the weave->scanout residual from the
 *         caller's present feedback (XR_DXR_weave spec v21).
 * @ingroup comp_util
 *
 * A present-owner route (xrWeaveSubmitDXR) weaves into a buffer the CALLER
 * presents, so the runtime never sees the frame reach the screen and cannot
 * measure the weave->scanout residual the way a presenting compositor does
 * (comp_vk_native_target.cpp correlates its own presentID with the driver's
 * actualPresentTime). From spec v21 the caller reports it back: "the frame you
 * returned fenceValue F for was presented at time T". This is the bookkeeping
 * that turns those reports into the prediction horizon the display processor's
 * set_predicted_scanout slot wants:
 *
 *  - a ring of the last @ref COMP_WEAVE_PF_RING submits, fenceValue -> weave
 *    start (monotonic ns, stamped where the DP's eye prediction is anchored);
 *  - on a report: residual = present time - weave start, rejected when the
 *    fenceValue is unknown (never returned, already reported, or wrapped out of
 *    the ring) or the residual is implausible (<= 0, or above
 *    @ref COMP_WEAVE_PF_MAX_RESIDUAL_NS);
 *  - the prediction is the MEDIAN of the last @ref COMP_WEAVE_PF_MEDIAN
 *    accepted residuals. The median drops the odd late frame and follows a
 *    step (90 <-> 60 Hz) once a majority of the window is on the new value.
 *    It is one number for every weave, which is only right while the weave
 *    start keeps one phase against the panel's vsync. On the NP02J it does
 *    not: residuals spread over more than a refresh period inside every 5 s
 *    window (V1, 60 Hz: 22.5-45 ms, median 37.8-42.5 ms). That spread is what
 *    the grid half below is for;
 *  - with no accepted report for @ref COMP_WEAVE_PF_STALE_NS the prediction is
 *    0, the slot's "unknown" (the DP then keeps its own default horizon), and
 *    the window restarts with the next report rather than mixing eras.
 *
 * Reports may arrive late, several at once, and out of order: each is resolved
 * against its own submit, and the window is in ARRIVAL order (the newest
 * information the runtime has, whichever frame it describes).
 *
 * ## The vsync grid (per-weave target)
 *
 * The median is one number for every weave, but a present lands ON a vsync, so
 * the true weave->scanout time of a given weave depends on where in the refresh
 * period it started: measured on an NP02J at 60 Hz the residual was bimodal one
 * period apart (min ~23 ms, median ~40 ms), and the published median flipped
 * between the two modes. The grid half predicts the vsync THIS weave will hit
 * instead, the way the per-session route does since #2891:
 *
 *  - the reported present times ARE vsyncs, so they anchor a
 *    @ref comp_vblank_grid, and their spacings (whole multiples of the refresh
 *    period) give the period (@ref comp_weave_pf_estimate_period). A caller
 *    that presents below the panel rate makes most spacings a multiple, and
 *    the estimate that multiple: the panel's own period, when its owner knows
 *    it (@ref comp_weave_pf_set_panel_period), or spacings at odd multiples of
 *    a finer grid divide it down again (@ref comp_weave_pf_estimate_period_ex);
 *  - the deadline offset D: a weave starting at s makes the first vsync at or
 *    after s + D. A frame that landed r after its weave start made the vsync at
 *    r and missed the one a period earlier, so D is in (r - period, r]. Over
 *    the last @ref COMP_WEAVE_PF_DEADLINE_WINDOW frames D is the MIDDLE of
 *    the range shared by the most of those intervals
 *    (@ref comp_weave_pf_learn_deadline), so a drifting weave phase has
 *    margin on both sides;
 *  - the target is @ref comp_vblank_grid_first_at_or_after (s + D), the same
 *    helper the per-session route uses, and the horizon handed to the DP is
 *    target - s. Consecutive targets are whole periods apart.
 *
 * Every published target is checked against the present time that comes back
 * (exact = within half a period), in either mode, so the median and the grid
 * can be compared on the same numbers (@ref comp_weave_pf_take_grid_stats).
 *
 * ## The present queue (queue-aware target)
 *
 * The grid half judges each weave alone, but the caller's frames go through a
 * FIFO: one per vsync, in order. When a frame is late every frame behind it
 * lands one vsync later, until the caller leaves a swap out, and D, learned
 * over 32 frames, follows each of those steps only when about half its window
 * is on the new side. The queue half keeps no long memory of the landings:
 *
 *  - it starts at the newest REPORTED frame, whose landing is a fact, and
 *    replays the frames woven after it: each lands one vsync after the frame
 *    before it, or on the first vsync at or after its own start + D, whichever
 *    is later. A step is therefore followed as soon as a frame from after the
 *    step is reported, which is the report lag (2 to 4 frames) and no more;
 *  - D here is the time a frame needs when nothing is queued before it. A frame
 *    that landed one vsync after its predecessor may have waited for it, so it
 *    only says D <= r; a frame that left a vsync empty before it waited for
 *    nobody, so it says r - P < D <= r (@ref comp_weave_pf_learn_free_deadline).
 *    It is learned over @ref COMP_WEAVE_PF_FREE_DEADLINE_WINDOW frames, because
 *    the time is not a sharp edge and few frames waited for nobody;
 *  - a frame that is never reported (a swap left out, a lost report) matters
 *    only until a later one is: the replay never looks behind the newest report;
 *  - several submits can make up one presented frame (a caller that splits its
 *    rects): the later ones join the first and take no vsync of their own;
 *  - the period is the grid's, corrected at once when a present spacing shows
 *    the panel is faster than that (a page back from half rate, a mode change),
 *    or when the grid's estimate was divided down to the panel's period.
 *
 * What it cannot know: a slow frame or a swap left out that no report shows yet.
 * Each costs the frames woven until the report arrives.
 *
 * All three predictors can be evaluated for every weave and scored against the
 * same reports, whichever is published (@ref comp_weave_pf_state_all,
 * @ref comp_weave_pf_take_scores).
 *
 * ## What the reported times are
 *
 * The grid and the queue assume a reported time IS a vsync. A caller whose
 * platform reports no latched vblank (a present-owner presenting a Vulkan
 * MAILBOX swapchain: immediate flips) can only report when its present
 * returned or its GPU finished it, and says so with a kind
 * (@ref comp_weave_pf_kind, XR_DXR_weave v25). Such times are spread over
 * the period rather than on the grid: fed to the grid they locked a false
 * period (22.5 ms on a 60 Hz panel) and the grid's target was wrong on 23-43 %
 * of weaves while the median was exact. So only a VSYNC_LATCHED kind may
 * publish the grid or the queue (@ref comp_weave_pf_predictor_for_kind); every other
 * kind publishes the median and reports no period. Both are still computed and
 * scored. A change of kind restarts the estimate (@ref comp_weave_pf_restart).
 *
 * Pure logic, no clock and no platform calls — the caller passes "now". Unit
 * tests: tests/tests_comp_weave_present_feedback.cpp.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "util/comp_vblank_grid.h"

#ifdef __cplusplus
extern "C" {
#endif

//! Submits remembered for a later report. A report describes a frame a few
//! refresh periods old; 64 is > 0.5 s of submits at 120 Hz.
#define COMP_WEAVE_PF_RING 64
//! Accepted residuals the median is taken over.
#define COMP_WEAVE_PF_MEDIAN 9
//! Accepted residuals needed before anything is published. The first frame
//! after a tile appears (or after a stale gap) is often several times slower
//! than steady state (buffer/SurfaceView setup); with one sample the "median"
//! IS that frame, and one weave was seen publishing a 155 ms horizon on device.
//! Three samples let the median outvote one such outlier.
#define COMP_WEAVE_PF_MIN_REPORTS 3
//! A residual above this is a stalled or mis-correlated frame, not a latency.
#define COMP_WEAVE_PF_MAX_RESIDUAL_NS (500ULL * 1000ULL * 1000ULL)
//! No accepted report for this long => the prediction is unknown (0).
#define COMP_WEAVE_PF_STALE_NS (1000ULL * 1000ULL * 1000ULL)
//! Present-time spacings the refresh period is estimated from.
#define COMP_WEAVE_PF_DELTAS 16
//! Spacings needed before a period is estimated.
#define COMP_WEAVE_PF_PERIOD_MIN_DELTAS 6
//! Frames the deadline offset is learned from.
#define COMP_WEAVE_PF_DEADLINE_WINDOW 32
//! Frames the deadline of an UNQUEUED frame is learned from. Longer than the one
//! above: that one must forget the queue it was learned in, this one leaves the
//! queue out and describes only the work after a weave, which changes slowly.
#define COMP_WEAVE_PF_FREE_DEADLINE_WINDOW 128
//! Slack when placing the deadline on the grid. 0: the per-session route
//! (#2891) needs half a millisecond because its floor is a smoothed estimate of
//! an edge; here the deadline offset is already the middle of its feasible
//! range, so any slack only moves it toward one edge.
#define COMP_WEAVE_PF_GRID_TOL_NS 0ULL
//! The queue replay is held back while the grid was exact on more than this many
//! frames more than it, out of the last 32.
#define COMP_WEAVE_PF_HOLD_MARGIN 1
//! Stated-minus-actual errors kept per summary window (5 s at 60 Hz = 300).
#define COMP_WEAVE_PF_ERR_MAX 512

//! Where a published horizon came from (@ref comp_weave_pf_note_publish).
enum comp_weave_pf_source
{
	COMP_WEAVE_PF_SOURCE_NONE = 0, //!< nothing published (0 = the DP's own default)
	COMP_WEAVE_PF_SOURCE_MEDIAN,   //!< the median residual
	COMP_WEAVE_PF_SOURCE_GRID,     //!< the vsync this weave is predicted to hit
	COMP_WEAVE_PF_SOURCE_QUEUE,    //!< the same, counting the frames queued before it
};
#define COMP_WEAVE_PF_SOURCES 4

//! The predictors, each with the fallback it is published with.
enum comp_weave_pf_predictor
{
	COMP_WEAVE_PF_MEDIAN_ONLY = 0, //!< median
	COMP_WEAVE_PF_GRID,            //!< grid, else median
	COMP_WEAVE_PF_QUEUE,           //!< queue, else grid, else median
	COMP_WEAVE_PF_PREDICTORS,
};

//! What each predictor states for one weave: absolute scan-out, 0 = unknown.
struct comp_weave_pf_statement
{
	uint64_t scanout_ns[COMP_WEAVE_PF_PREDICTORS];
	uint64_t queue_raw_ns; //!< the queue replay itself, also when it is held back; 0 = none
	bool queue_used;       //!< scanout_ns[COMP_WEAVE_PF_QUEUE] is the replay, not its fallback
	bool grid_used;        //!< scanout_ns[COMP_WEAVE_PF_GRID] is the grid's own, not its fallback
};

//! One predictor's share of a summary window (see @ref comp_weave_pf_take_scores).
struct comp_weave_pf_score
{
	uint64_t exact; //!< within half a period of the actual scan-out
	uint64_t late;  //!< the frame landed later than stated
	uint64_t early; //!< the frame landed earlier than stated
};

//! Every predictor on the same weaves and the same reports, for one summary window.
struct comp_weave_pf_scores
{
	struct comp_weave_pf_score by[COMP_WEAVE_PF_PREDICTORS];
	uint64_t frames;    //!< reported frames that every predictor had stated
	uint64_t held_back; //!< weaves where the queue replay was held back (@ref comp_weave_pf_queue_held_back)
};

//! What @ref comp_weave_pf_report did with one report.
enum comp_weave_pf_verdict
{
	COMP_WEAVE_PF_ACCEPTED = 0,
	//! fenceValue 0, never recorded, already reported, or wrapped out of the ring.
	COMP_WEAVE_PF_REJECTED_UNKNOWN,
	//! Present time not after the weave start, or residual above the ceiling.
	COMP_WEAVE_PF_REJECTED_RANGE,
};

struct comp_weave_pf
{
	//! Slot = fence_value % COMP_WEAVE_PF_RING. weave_start_ns 0 = empty/consumed.
	struct
	{
		uint64_t fence_value;
		uint64_t weave_start_ns;
		uint64_t stated_ns; //!< the scan-out published for this weave (absolute), 0 = none
		struct comp_weave_pf_statement all; //!< what every predictor said, for the scores
		bool joins_previous;                //!< same presented frame as the submit before it
	} ring[COMP_WEAVE_PF_RING];
	uint64_t last_fence_value; //!< the newest submit recorded

	//! Last accepted residuals, arrival order, circular.
	uint64_t recent_ns[COMP_WEAVE_PF_MEDIAN];
	uint32_t recent_count;
	uint32_t recent_next;
	//! "now" of the last accepted report. Meaningful when recent_count > 0.
	uint64_t last_accept_ns;

	//! Lifetime totals.
	uint64_t accepted_total;
	uint64_t rejected_total;

	//! Summary window, cleared by @ref comp_weave_pf_take_stats.
	uint64_t win_accepted;
	uint64_t win_rejected;
	uint64_t win_min_ns;
	uint64_t win_max_ns;

	/*!
	 * @name The vsync grid (see the file comment)
	 * @{
	 */
	struct comp_vblank_grid grid; //!< anchored on reported present times
	uint64_t deltas_ns[COMP_WEAVE_PF_DELTAS];
	uint32_t delta_count;
	uint32_t delta_next;
	uint64_t recent_r_ns[COMP_WEAVE_PF_DEADLINE_WINDOW]; //!< residuals for the deadline offset
	uint32_t recent_r_count;
	uint32_t recent_r_next;
	uint64_t deadline_ns; //!< learned deadline offset D, 0 = none yet
	//! The panel's refresh period as the owner knows it, 0 = unknown
	//! (@ref comp_weave_pf_set_panel_period).
	uint64_t panel_period_ns;
	//! The newest estimate's division (@ref comp_weave_pf_period_est): 0 = the
	//! estimate was used as measured.
	uint32_t div_k;
	uint32_t div_logged_k; //!< the division last handed out by @ref comp_weave_pf_take_period_note
	uint64_t div_measured_ns;
	uint64_t div_unit_ns;
	bool div_by_panel;
	//! @}

	/*!
	 * @name The present queue (see the file comment)
	 * @{
	 */
	struct
	{
		uint64_t fence_value; //!< the newest reported frame, 0 = none
		uint64_t landed_ns;   //!< where it landed: the replay's anchor
		uint64_t period_ns;
		uint64_t odd_ns;                              //!< last spacing that fits no multiple of the period
		uint64_t r_ns[COMP_WEAVE_PF_FREE_DEADLINE_WINDOW]; //!< residuals...
		bool r_free[COMP_WEAVE_PF_FREE_DEADLINE_WINDOW];   //!< ...and whether that frame waited for nobody
		uint32_t r_count;
		uint32_t r_next;
		uint64_t deadline_ns; //!< D of an unqueued frame, 0 = none yet
		uint32_t hits;        //!< last 32 scored frames, newest in bit 0: the replay was exact
		uint32_t grid_hits;   //!< the same frames: the grid was exact
	} queue;
	struct comp_weave_pf_scores scores; //!< summary window
	bool splits_frames;                 //!< the caller marks the first submit of a frame
	bool frame_open;                    //!< a submit of the current frame was recorded
	//! @}

	/*!
	 * @name Grid summary window, cleared by @ref comp_weave_pf_take_grid_stats
	 * @{
	 */
	uint64_t gwin_landed[4]; //!< landed on the 1st / 2nd / 3rd / 4th-or-later vsync after weave start
	uint64_t gwin_exact, gwin_late, gwin_early, gwin_unstated;
	uint64_t gwin_published[COMP_WEAVE_PF_SOURCES]; //!< by enum comp_weave_pf_source
	int32_t gwin_err_us[COMP_WEAVE_PF_ERR_MAX];
	uint32_t gwin_err_n;
	//! @}
};

//! One grid summary window (see @ref comp_weave_pf_take_grid_stats).
struct comp_weave_pf_grid_stats
{
	uint64_t landed[4];    //!< reports per vsync-after-weave-start bucket (1, 2, 3, 4+)
	uint64_t exact;        //!< stated scan-out within half a period of the actual one
	uint64_t late;         //!< actual more than half a period after the stated one
	uint64_t early;        //!< actual more than half a period before the stated one
	uint64_t unstated;     //!< reports for weaves that had nothing published
	uint64_t published[COMP_WEAVE_PF_SOURCES]; //!< weaves by the source of their horizon
	double err_median_ms;  //!< stated minus actual, signed median (negative = stated too early)
	double abs_err_p50_ms; //!< |stated - actual|, median
	double abs_err_p95_ms; //!< |stated - actual|, 95th percentile
	double abs_err_max_ms;
	uint64_t period_ns;   //!< the grid's period, 0 = unknown
	uint64_t deadline_ns; //!< the learned deadline offset, 0 = none
	uint32_t period_changes;
};

//! One summary window (see @ref comp_weave_pf_take_stats).
struct comp_weave_pf_stats
{
	uint64_t accepted;
	uint64_t rejected;
	uint64_t min_ns; //!< 0 when accepted == 0
	uint64_t max_ns;
	uint64_t median_ns; //!< the current prediction; 0 = unknown
};

static inline void
comp_weave_pf_reset(struct comp_weave_pf *pf)
{
	if (pf != NULL) {
		memset(pf, 0, sizeof(*pf));
	}
}

/*!
 * The panel's refresh period as the route's owner knows it (the display mode,
 * the platform's refresh rate), 0 = unknown. Cheap: call it where the route is
 * made or on every weave. Only a hint: the period stays the one measured from
 * the reported presents, divided by a whole number when it reads as 2 to 4
 * panel periods (a caller presenting below the panel rate). A value outside
 * the plausible refresh range is taken as unknown.
 */
static inline void
comp_weave_pf_set_panel_period(struct comp_weave_pf *pf, uint64_t period_ns)
{
	if (pf == NULL) {
		return;
	}
	const bool plausible =
	    period_ns >= COMP_VBLANK_GRID_MIN_PERIOD_NS && period_ns <= COMP_VBLANK_GRID_MAX_PERIOD_NS;
	pf->panel_period_ns = plausible ? period_ns : 0;
}

/*!
 * Remember when the weave of the submit that returned @p fence_value started.
 * @p fence_value 0 and @p weave_start_ns 0 are not recordable (both mean
 * "none" here) and are ignored.
 */
static inline void
comp_weave_pf_record(struct comp_weave_pf *pf, uint64_t fence_value, uint64_t weave_start_ns)
{
	if (pf == NULL || fence_value == 0 || weave_start_ns == 0) {
		return;
	}
	const uint32_t slot = (uint32_t)(fence_value % COMP_WEAVE_PF_RING);
	pf->ring[slot].fence_value = fence_value;
	pf->ring[slot].weave_start_ns = weave_start_ns;
	pf->ring[slot].stated_ns = 0;
	memset(&pf->ring[slot].all, 0, sizeof(pf->ring[slot].all));
	pf->ring[slot].joins_previous = false;
	pf->last_fence_value = fence_value;
}

/*!
 * @ref comp_weave_pf_record, plus the scan-out time that was published for this
 * weave (absolute, same clock; 0 = nothing was published), so the report can
 * check it.
 */
static inline void
comp_weave_pf_record_stated(struct comp_weave_pf *pf, uint64_t fence_value, uint64_t weave_start_ns, uint64_t stated_ns)
{
	comp_weave_pf_record(pf, fence_value, weave_start_ns);
	if (pf == NULL || fence_value == 0 || weave_start_ns == 0) {
		return;
	}
	pf->ring[(uint32_t)(fence_value % COMP_WEAVE_PF_RING)].stated_ns = stated_ns;
}

/*!
 * Call once at the start of every submit. @p first_of_frame: the caller marked it
 * as the first submit of a frame (XrWeaveSubmitInfoDXR::firstChunk).
 *
 * @return whether this submit belongs to the same presented frame as the last
 *         recorded one; pass it to @ref comp_weave_pf_state_all and
 *         @ref comp_weave_pf_record_weave. Always false for a caller that never
 *         marks a first submit, and after a first submit that failed.
 */
static inline bool
comp_weave_pf_begin_submit(struct comp_weave_pf *pf, bool first_of_frame)
{
	if (first_of_frame) {
		pf->splits_frames = true;
		pf->frame_open = false;
	}
	return pf->frame_open;
}

/*!
 * @ref comp_weave_pf_record_stated, plus what every predictor said for this
 * weave (NULL = not scored) and whether the submit belongs to the same presented
 * frame as the one before it (a caller that splits a frame over several submits).
 */
static inline void
comp_weave_pf_record_weave(struct comp_weave_pf *pf,
                           uint64_t fence_value,
                           uint64_t weave_start_ns,
                           uint64_t stated_ns,
                           const struct comp_weave_pf_statement *all,
                           bool joins_previous)
{
	comp_weave_pf_record_stated(pf, fence_value, weave_start_ns, stated_ns);
	if (pf == NULL || fence_value == 0 || weave_start_ns == 0) {
		return;
	}
	const uint32_t slot = (uint32_t)(fence_value % COMP_WEAVE_PF_RING);
	if (all != NULL) {
		pf->ring[slot].all = *all;
		pf->scores.held_back += all->queue_raw_ns != 0 && !all->queue_used ? 1 : 0;
	}
	pf->ring[slot].joins_previous = joins_previous;
	pf->frame_open = pf->splits_frames;
}

//! Count one weave by where its horizon came from (summary only).
static inline void
comp_weave_pf_note_publish(struct comp_weave_pf *pf, enum comp_weave_pf_source source)
{
	if (pf != NULL && (unsigned)source < COMP_WEAVE_PF_SOURCES) {
		pf->gwin_published[source]++;
	}
}

/*!
 * The refresh period behind a horizon published from @p source: the queue's
 * own period for the queue, else the grid's. 0 = unknown (the median uses no
 * period; the grid's is returned when it has one). XR_DXR_weave v23 reports it.
 */
static inline uint64_t
comp_weave_pf_published_period(const struct comp_weave_pf *pf, enum comp_weave_pf_source source)
{
	if (pf == NULL) {
		return 0;
	}
	if (source == COMP_WEAVE_PF_SOURCE_QUEUE && pf->queue.period_ns != 0) {
		return pf->queue.period_ns;
	}
	return pf->grid.period_ns;
}

static inline void
comp_weave_pf_sort_u64(uint64_t *v, uint32_t n)
{
	for (uint32_t i = 1; i < n; i++) { // insertion sort, n <= 32
		const uint64_t x = v[i];
		uint32_t j = i;
		while (j > 0 && v[j - 1] > x) {
			v[j] = v[j - 1];
			j--;
		}
		v[j] = x;
	}
}

/*!
 * The refresh period from @p n spacings between reported present times. Each
 * spacing is a whole number of periods (frames are skipped, never half-shown):
 * the lower quartile is taken as one period, every spacing within 1/8 of a
 * multiple (1..4) of it is divided down, and the median of those is the period.
 * 0 while fewer than @ref COMP_WEAVE_PF_PERIOD_MIN_DELTAS spacings exist or
 * fewer than half of them agree.
 *
 * Limit: a caller that presents below the panel rate makes most spacings a
 * multiple of the refresh, and this reads as that multiple. A caller at about
 * 25 frames/s on a 60 Hz panel (spacings of 1, 2 and 3 refreshes, mostly 2)
 * read as 33.3 ms, and the grid stated exactly one refresh late on every frame
 * that took 3. @ref comp_weave_pf_estimate_period_ex divides it down again.
 */
static inline uint64_t
comp_weave_pf_estimate_period(const uint64_t *deltas_ns, uint32_t n)
{
	if (deltas_ns == NULL || n < COMP_WEAVE_PF_PERIOD_MIN_DELTAS || n > COMP_WEAVE_PF_DELTAS) {
		return 0;
	}
	uint64_t s[COMP_WEAVE_PF_DELTAS];
	memcpy(s, deltas_ns, n * sizeof(uint64_t));
	comp_weave_pf_sort_u64(s, n);
	const uint64_t p0 = s[n / 4];
	if (p0 == 0) {
		return 0;
	}
	uint64_t per[COMP_WEAVE_PF_DELTAS];
	uint32_t m = 0;
	for (uint32_t i = 0; i < n; i++) {
		const uint64_t k = (s[i] + p0 / 2) / p0;
		if (k < 1 || k > 4) {
			continue;
		}
		const uint64_t want = k * p0;
		const uint64_t err = s[i] > want ? s[i] - want : want - s[i];
		if (err * 8 <= p0) {
			per[m++] = s[i] / k;
		}
	}
	if (m * 2 < n) {
		return 0;
	}
	comp_weave_pf_sort_u64(per, m);
	return per[m / 2];
}

//! How @ref comp_weave_pf_estimate_period_ex arrived at its period.
struct comp_weave_pf_period_est
{
	uint64_t measured_ns; //!< what was read before the division
	uint64_t unit_ns;     //!< the period it was divided to a multiple of (the panel's, or the finer grid's)
	uint32_t k;           //!< measured / k is the period; 0 = not divided
	bool by_panel;        //!< divided by the panel's period, not by the finer grid
};

//! How many of the @p n spacings @p s are a whole multiple (1..16) of @p unit_ns,
//! within 1/8 of it.
static inline uint32_t
comp_weave_pf_count_on(const uint64_t *s, uint32_t n, uint64_t unit_ns)
{
	uint32_t on = 0;
	for (uint32_t i = 0; i < n; i++) {
		const uint64_t k = (s[i] + unit_ns / 2) / unit_ns;
		const uint64_t want = k * unit_ns;
		const uint64_t err = s[i] > want ? s[i] - want : want - s[i];
		on += (k >= 1 && k <= 16 && err * 8 <= unit_ns) ? 1u : 0u;
	}
	return on;
}

/*!
 * Hint-free: is @p unit_ns (a period read from the @p n spacings @p d, a ring
 * whose oldest entry is at @p oldest) j times the real one, j = 2 or 3?
 *
 * A spacing is "odd" when it is a whole multiple (1..4j) of unit / j, within
 * 1/8 of unit / j, but no multiple (1..4) of the unit itself, within 1/8 of it.
 * Yes, the first time, when at least 7/8 of the spacings fit unit / j, at
 * least a quarter of them are odd, and odd ones are among both the oldest and
 * the newest quarter of the window. Yes, while @p keep_ns (the finer period
 * this rule gave last, 0 = none) is still unit / j, when 7/8 fit and at least
 * two are odd. Returns the median of the fitting spacings divided down,
 * 0 = no.
 *
 * Why it cannot fire on a panel that really runs at the unit: every spacing
 * there is a whole number of units, so a spacing is odd only when it is more
 * than unit / 8 off every multiple of it yet within unit / 8j of a multiple of
 * unit / j, which for j = 2 puts it at least 3/8 of a unit from the nearest
 * multiple of the unit: about 12.5 ms at 30 Hz. Vsync-latched times scatter by
 * microseconds; a quarter of the window that far off is a finer grid, not
 * jitter. One or two odd spacings (a pause of 3.5 refreshes) are below the
 * quarter and change nothing.
 *
 * Why both ends of the window: a mode change can make the same multiset. A
 * window across 90 -> 60 Hz holds 11.1 ms spacings, then 16.7 ms ones, 2 and
 * 3 times 5.6 ms, as a caller at 2 and 3 refreshes of a 180 Hz panel would.
 * But one side of the change is explained by the unit, so its odd spacings
 * are all on the other side, never at both ends; a caller whose frames take 2
 * or 3 refreshes mixes them all through the window. The quarter-ends check
 * fails now and then on such a caller by chance (a run of 4 frames at 2
 * refreshes), which is why, once it held, the weaker test keeps it.
 */
static inline uint64_t
comp_weave_pf_finer_period(
    const uint64_t *d, uint32_t n, uint32_t oldest, uint64_t unit_ns, uint64_t keep_ns, uint32_t *out_j)
{
	*out_j = 0;
	const uint32_t quarter = n / 4 != 0 ? n / 4 : 1;
	for (uint32_t j = 2; j <= 3; j++) {
		const uint64_t q = unit_ns / j;
		if (q < COMP_VBLANK_GRID_MIN_PERIOD_NS) {
			break;
		}
		uint64_t per[COMP_WEAVE_PF_DELTAS];
		uint32_t fit = 0, odd = 0, odd_oldest = 0, odd_newest = 0;
		for (uint32_t i = 0; i < n; i++) {
			const uint64_t kq = (d[i] + q / 2) / q;
			const uint64_t wq = kq * q;
			const uint64_t eq = d[i] > wq ? d[i] - wq : wq - d[i];
			if (kq < 1 || kq > 4 * j || eq * 8 > q) {
				continue;
			}
			per[fit++] = d[i] / kq;
			const uint64_t ku = (d[i] + unit_ns / 2) / unit_ns;
			const uint64_t wu = ku * unit_ns;
			const uint64_t eu = d[i] > wu ? d[i] - wu : wu - d[i];
			if (ku < 1 || ku > 4 || eu * 8 > unit_ns) {
				const uint32_t age = (i + n - oldest % n) % n; // 0 = oldest
				odd++;
				odd_oldest += age < quarter ? 1u : 0u;
				odd_newest += age >= n - quarter ? 1u : 0u;
			}
		}
		const uint64_t kerr = keep_ns > q ? keep_ns - q : q - keep_ns;
		const bool keep = keep_ns != 0 && kerr * 8 <= q && odd >= 2;
		const bool onset = odd * 4 >= n && odd_oldest != 0 && odd_newest != 0;
		if (fit * 8 >= n * 7 && (onset || keep)) {
			comp_weave_pf_sort_u64(per, fit);
			*out_j = j;
			return per[fit / 2];
		}
	}
	return 0;
}

/*!
 * @ref comp_weave_pf_estimate_period, corrected for a caller that presents
 * below the panel rate (see its limit). @p deltas_ns is a ring with its oldest
 * entry at @p oldest. @p panel_ns is the panel's period as the owner knows it,
 * 0 = unknown; @p keep_ns the period step 1 gave last time, 0 = none. @p out
 * (may be NULL) says what was done.
 *
 *  1. The spacings themselves can show the finer grid, with or without a
 *     panel period (@ref comp_weave_pf_finer_period): 33.3 / 50 / 16.7 ms all
 *     fit 16.7, and the 50s fit no multiple of 33.3.
 *  2. With a panel period: an estimate within panel / 8 of k x panel,
 *     k = 2..4, is divided by k. The MEASURED value is divided, not replaced
 *     by the panel's, so the grid keeps following the real clock (59.94 vs
 *     60 Hz). The tolerance is the estimator's own: a spacing within 1/8 of a
 *     period of a multiple IS that multiple. It is wide enough for a nominal
 *     rate (60 vs 59.94 Hz is 0.4 % at k = 4) and narrow enough that no other
 *     refresh rate's period falls in it unless it is an exact multiple (a
 *     30 Hz panel under a stale 60 Hz hint cannot be told from a caller at
 *     30 frames/s). And at least 7/8 of the spacings must be whole multiples
 *     of the panel's period too, so a hint left stale by a mode change cannot
 *     put a grid of the wrong pitch under spacings that do not fit it. Within
 *     panel / 8 of the panel itself (k = 1), or near no multiple of it
 *     (another rate): the measurement is used as it is.
 */
static inline uint64_t
comp_weave_pf_estimate_period_ex(const uint64_t *deltas_ns,
                                 uint32_t n,
                                 uint32_t oldest,
                                 uint64_t panel_ns,
                                 uint64_t keep_ns,
                                 struct comp_weave_pf_period_est *out)
{
	struct comp_weave_pf_period_est est = {0, 0, 0, false};
	uint64_t p = comp_weave_pf_estimate_period(deltas_ns, n);
	const bool have = deltas_ns != NULL && n >= COMP_WEAVE_PF_PERIOD_MIN_DELTAS && n <= COMP_WEAVE_PF_DELTAS;
	uint64_t s[COMP_WEAVE_PF_DELTAS];
	if (have) {
		memcpy(s, deltas_ns, n * sizeof(uint64_t));
		comp_weave_pf_sort_u64(s, n);
		// Sorted only for the quartile. No agreement at all (more than half the spacings off the lower
		// quartile's multiples) may be the finer grid too: try that quartile.
		const uint64_t unit = p != 0 ? p : s[n / 4];
		uint32_t j = 0;
		const uint64_t f = unit != 0 ? comp_weave_pf_finer_period(deltas_ns, n, oldest, unit, keep_ns, &j) : 0;
		if (f != 0) {
			est.measured_ns = unit;
			est.unit_ns = f;
			est.k = j;
			p = f;
		}
	}
	if (have && p != 0 && panel_ns != 0) {
		for (uint32_t k = 1; k <= 4; k++) {
			const uint64_t want = k * panel_ns;
			const uint64_t err = p > want ? p - want : want - p;
			if (err * 8 > panel_ns) {
				continue;
			}
			if (k >= 2 && comp_weave_pf_count_on(s, n, panel_ns) * 8 >= n * 7) {
				est.measured_ns = p;
				est.unit_ns = panel_ns;
				est.k = k;
				est.by_panel = true;
				p /= k;
			}
			break;
		}
	}
	if (out != NULL) {
		*out = est;
	}
	return p;
}

/*!
 * Once per new division of the grid's period (@ref comp_weave_pf_estimate_period_ex),
 * a line for the owner's WARN log in @p buf; false = nothing new. A division
 * already handed out is not repeated when the estimate leaves it and returns.
 */
static inline bool
comp_weave_pf_take_period_note(struct comp_weave_pf *pf, char *buf, size_t size)
{
	if (pf == NULL || buf == NULL || size == 0 || pf->div_k == 0 || pf->div_k == pf->div_logged_k) {
		return false;
	}
	pf->div_logged_k = pf->div_k;
	const double x = (double)pf->div_measured_ns / 1e6;
	const double y = (double)pf->div_unit_ns / 1e6;
	if (pf->div_by_panel) {
		snprintf(buf, size,
		         "period %.3f ms is %u x the panel's %.3f ms; using %.3f ms (a presenter below the panel rate)",
		         x, pf->div_k, y, x / pf->div_k);
	} else {
		snprintf(buf, size,
		         "period %.3f ms is %u x %.3f ms: present spacings at odd multiples of it show the finer vsync "
		         "grid (a presenter below the panel rate); using %.3f ms",
		         x, pf->div_k, y, y);
	}
	return true;
}

/*!
 * The deadline offset (see the file comment) from @p n residuals and the
 * refresh period @p period_ns. 0 when @p n or @p period_ns is 0.
 *
 * Each residual r says the deadline lies in (r - P, r]. Take the largest set of
 * residuals whose intervals overlap: a frame that landed a period late, or one
 * from another refresh rate, is outvoted. Their common range is
 * (max r - P, min r], clamped below at 0, since a present never precedes its
 * weave. Return the MIDDLE of that range, not an end. Either end is wrong by up
 * to the whole range as soon as the weave phase drifts. For example, the
 * smallest residual is the top end: a weave whose deadline falls just under it
 * is stated one period late. The middle has half the range of margin on both
 * sides.
 *
 * Ties in overlap count go to the wider range (more margin), then to the
 * smaller residual.
 */
static inline uint64_t
comp_weave_pf_learn_deadline(const uint64_t *residuals_ns, uint32_t n, uint64_t period_ns)
{
	if (residuals_ns == NULL || n == 0 || period_ns == 0) {
		return 0;
	}
	uint32_t best_cover = 0;
	uint64_t best_lo = 0, best_hi = 0;
	// The largest overlap always contains some residual's own top end: for a
	// candidate top end d = r_i, the intervals containing d are exactly the
	// residuals in [d, d + P), and their common range is (max of them - P, d].
	for (uint32_t i = 0; i < n; i++) {
		const uint64_t d = residuals_ns[i];
		uint32_t cover = 0;
		uint64_t max_r = d;
		for (uint32_t j = 0; j < n; j++) {
			const uint64_t r = residuals_ns[j];
			if (r >= d && r < d + period_ns) {
				cover++;
				if (r > max_r) {
					max_r = r;
				}
			}
		}
		const uint64_t lo = max_r > period_ns ? max_r - period_ns : 0;
		const uint64_t hi = d;
		const bool better = cover > best_cover ||
		                    (cover == best_cover &&
		                     (hi - lo > best_hi - best_lo || (hi - lo == best_hi - best_lo && hi < best_hi)));
		if (better) {
			best_cover = cover;
			best_lo = lo;
			best_hi = hi;
		}
	}
	const uint64_t mid = best_lo + (best_hi - best_lo) / 2;
	return mid != 0 ? mid : 1;
}

//! The grid half of one accepted report (called by @ref comp_weave_pf_report).
static inline void
comp_weave_pf_grid_report(struct comp_weave_pf *pf, uint64_t started_ns, uint64_t present_ns, uint64_t stated_ns)
{
	// The refresh period from the spacing to the newest present before this one.
	if (pf->grid.have_anchor && present_ns > pf->grid.anchor_ns) {
		const uint64_t d = present_ns - pf->grid.anchor_ns;
		if (d >= COMP_VBLANK_GRID_MIN_PERIOD_NS && d <= 4 * COMP_VBLANK_GRID_MAX_PERIOD_NS) {
			pf->deltas_ns[pf->delta_next] = d;
			pf->delta_next = (pf->delta_next + 1) % COMP_WEAVE_PF_DELTAS;
			if (pf->delta_count < COMP_WEAVE_PF_DELTAS) {
				pf->delta_count++;
			}
			struct comp_weave_pf_period_est est;
			const uint32_t oldest = pf->delta_count < COMP_WEAVE_PF_DELTAS ? 0 : pf->delta_next;
			const uint64_t keep = pf->div_k != 0 && !pf->div_by_panel ? pf->grid.period_ns : 0;
			const uint64_t p = comp_weave_pf_estimate_period_ex(pf->deltas_ns, pf->delta_count, oldest,
			                                                    pf->panel_period_ns, keep, &est);
			if (p != 0 && comp_vblank_grid_set_period(&pf->grid, p)) {
				pf->div_k = est.k;
				pf->div_measured_ns = est.measured_ns;
				pf->div_unit_ns = est.unit_ns;
				pf->div_by_panel = est.by_panel;
			}
		}
	}
	comp_vblank_grid_observe(&pf->grid, present_ns);

	const uint64_t r = present_ns - started_ns;
	pf->recent_r_ns[pf->recent_r_next] = r;
	pf->recent_r_next = (pf->recent_r_next + 1) % COMP_WEAVE_PF_DEADLINE_WINDOW;
	if (pf->recent_r_count < COMP_WEAVE_PF_DEADLINE_WINDOW) {
		pf->recent_r_count++;
	}
	const uint64_t period = pf->grid.period_ns;
	pf->deadline_ns = comp_weave_pf_learn_deadline(pf->recent_r_ns, pf->recent_r_count, period);

	// Summary: which vsync after the weave start it landed on...
	const uint64_t p = period != 0 ? period : 16666667ULL;
	uint64_t nth = r > COMP_WEAVE_PF_GRID_TOL_NS ? (r - COMP_WEAVE_PF_GRID_TOL_NS + p - 1) / p : 1;
	if (nth < 1) {
		nth = 1;
	}
	pf->gwin_landed[nth >= 4 ? 3 : nth - 1]++;

	// ...and how far the stated scan-out was from it.
	if (stated_ns == 0) {
		pf->gwin_unstated++;
		return;
	}
	const int64_t err = (int64_t)stated_ns - (int64_t)present_ns;
	const int64_t half = (int64_t)(p / 2);
	if (err < -half) {
		pf->gwin_late++; // landed after the stated vsync
	} else if (err > half) {
		pf->gwin_early++;
	} else {
		pf->gwin_exact++;
	}
	if (pf->gwin_err_n < COMP_WEAVE_PF_ERR_MAX) {
		int64_t us = err / 1000;
		if (us > INT32_MAX) {
			us = INT32_MAX;
		} else if (us < INT32_MIN) {
			us = INT32_MIN;
		}
		pf->gwin_err_us[pf->gwin_err_n++] = (int32_t)us;
	}
}

/*!
 * The deadline of a frame nothing is queued before (see the file comment).
 * @ref comp_weave_pf_learn_deadline with one difference: only a residual with
 * @p waited_for_nobody set gives the lower limit r - P. The others may hold any
 * amount of queue wait, so their interval is (0, r].
 */
static inline uint64_t
comp_weave_pf_learn_free_deadline(const uint64_t *residuals_ns,
                                  const bool *waited_for_nobody,
                                  uint32_t n,
                                  uint64_t period_ns)
{
	if (residuals_ns == NULL || waited_for_nobody == NULL || n == 0 || period_ns == 0) {
		return 0;
	}
	uint64_t best_cover = 0;
	uint64_t best_lo = 0, best_hi = 0;
	for (uint32_t i = 0; i < n; i++) {
		const uint64_t d = residuals_ns[i];
		// Counted without branches: this runs for every report, under the weave lock.
		uint64_t cover = 0;
		for (uint32_t j = 0; j < n; j++) {
			const uint64_t r = residuals_ns[j];
			// d > r - P, without going below 0.
			cover += (uint64_t)(d <= r) & ((uint64_t)!waited_for_nobody[j] | (uint64_t)(d + period_ns > r));
		}
		if (cover < best_cover) {
			continue;
		}
		uint64_t lo = 0;
		for (uint32_t j = 0; j < n; j++) {
			const uint64_t r = residuals_ns[j];
			if (waited_for_nobody[j] && d <= r && d + period_ns > r && r > period_ns + lo) {
				lo = r - period_ns;
			}
		}
		if (cover > best_cover || (cover == best_cover && d - lo > best_hi - best_lo)) {
			best_cover = cover;
			best_lo = lo;
			best_hi = d;
		}
	}
	return best_lo + (best_hi - best_lo + 1) / 2;
}

/*!
 * The period the queue is replayed with, from the spacing @p d of two reported
 * presents. The estimate of @ref comp_weave_pf_estimate_period is right in
 * steady state and needs half a window to follow a change, and a page at half
 * rate reads as a panel at half rate. One spacing of a fraction of the period
 * disproves it (presents are never closer than one refresh), and two equal
 * spacings that are no multiple of it are another refresh rate.
 */
static inline void
comp_weave_pf_queue_period(struct comp_weave_pf *pf, uint64_t d)
{
	const uint64_t p = pf->queue.period_ns;
	const uint64_t est = pf->grid.period_ns;
	if (p == 0) {
		pf->queue.period_ns = est;
		return;
	}
	if (d < COMP_VBLANK_GRID_MIN_PERIOD_NS) {
		return; // not a refresh
	}
	// Nearest p * k or p / k.
	const uint64_t whole = d >= p ? ((d + p / 2) / p) * p : p / ((p + d / 2) / d);
	const uint64_t off = d > whole ? d - whole : whole - d;
	const uint64_t unit = d < p ? d : p;
	if (off * 8 <= unit) {
		pf->queue.odd_ns = 0;
		if (whole < p) {
			pf->queue.period_ns = d;
			return;
		}
	} else {
		const uint64_t o = pf->queue.odd_ns;
		const uint64_t diff = d > o ? d - o : o - d;
		pf->queue.odd_ns = d;
		if (diff * 16 <= d && d <= COMP_VBLANK_GRID_MAX_PERIOD_NS) {
			pf->queue.period_ns = d;
			// Waits measured in the old period say nothing about the new one.
			pf->queue.r_count = 0;
			pf->queue.r_next = 0;
		}
		return;
	}
	// Steady: the median of the window is the better number. It may also be a
	// slower rate, but only once no spacing in the window contradicts it.
	uint64_t shortest = est;
	for (uint32_t i = 0; i < pf->delta_count; i++) {
		shortest = pf->deltas_ns[i] < shortest ? pf->deltas_ns[i] : shortest;
	}
	if (shortest * 8 >= est * 7 && est * 8 >= p * 7) {
		pf->queue.period_ns = est;
	}
}

/*!
 * The queue's period when the grid's was divided down (a caller below the panel
 * rate): a queue period that is a whole multiple (2..4, within 1/8) of it is the
 * same sub-rate reading, and @ref comp_weave_pf_queue_period would keep it until
 * a spacing of one refresh came by, which at a steady sub-rate it may never do.
 */
static inline void
comp_weave_pf_queue_period_divided(struct comp_weave_pf *pf)
{
	const uint64_t p = pf->queue.period_ns;
	const uint64_t est = pf->grid.period_ns;
	if (pf->div_k == 0 || est == 0 || p < est + est / 2) {
		return;
	}
	const uint64_t m = (p + est / 2) / est;
	const uint64_t want = m * est;
	const uint64_t err = p > want ? p - want : want - p;
	if (m >= 2 && m <= 4 && err * 8 <= est) {
		pf->queue.period_ns = est;
		// Waits measured in the old period say nothing about the new one.
		pf->queue.r_count = 0;
		pf->queue.r_next = 0;
	}
}

//! The queue half of one accepted report. Call after @ref comp_weave_pf_grid_report.
static inline void
comp_weave_pf_queue_report(struct comp_weave_pf *pf, uint64_t fence_value, uint64_t started_ns, uint64_t present_ns)
{
	const uint64_t before = pf->queue.fence_value;
	const bool newest = fence_value > before && present_ns > pf->queue.landed_ns;
	bool waited_for_nobody = false;
	if (before != 0 && newest) {
		const uint64_t spacing = present_ns - pf->queue.landed_ns;
		// Frames since the last report, this one included: each may have
		// taken a vsync, so only a longer spacing has an empty one in it.
		uint64_t frames = 0;
		for (uint64_t f = before + 1; f <= fence_value; f++) {
			frames += pf->ring[(uint32_t)(f % COMP_WEAVE_PF_RING)].joins_previous ? 0 : 1;
		}
		comp_weave_pf_queue_period(pf, spacing);
		comp_weave_pf_queue_period_divided(pf);
		const uint64_t p = pf->queue.period_ns;
		waited_for_nobody = p != 0 && spacing > frames * p + p / 2;
	}
	if (newest) {
		pf->queue.fence_value = fence_value;
		pf->queue.landed_ns = present_ns;
	}
	pf->queue.r_ns[pf->queue.r_next] = present_ns - started_ns;
	pf->queue.r_free[pf->queue.r_next] = waited_for_nobody;
	pf->queue.r_next = (pf->queue.r_next + 1) % COMP_WEAVE_PF_FREE_DEADLINE_WINDOW;
	if (pf->queue.r_count < COMP_WEAVE_PF_FREE_DEADLINE_WINDOW) {
		pf->queue.r_count++;
	}
	pf->queue.deadline_ns =
	    comp_weave_pf_learn_free_deadline(pf->queue.r_ns, pf->queue.r_free, pf->queue.r_count, pf->queue.period_ns);
}

//! Grade what every predictor said for one frame. Only frames they all stated
//! are counted, so the shares compare.
static inline void
comp_weave_pf_score_report(struct comp_weave_pf *pf, const struct comp_weave_pf_statement *all, uint64_t present_ns)
{
	for (uint32_t i = 0; i < COMP_WEAVE_PF_PREDICTORS; i++) {
		if (all->scanout_ns[i] == 0) {
			return;
		}
	}
	const int64_t half = (int64_t)((pf->queue.period_ns != 0 ? pf->queue.period_ns : 16666667ULL) / 2);
	if (all->queue_raw_ns != 0) {
		const int64_t q = (int64_t)all->queue_raw_ns - (int64_t)present_ns;
		const int64_t g = (int64_t)all->scanout_ns[COMP_WEAVE_PF_GRID] - (int64_t)present_ns;
		pf->queue.hits = (pf->queue.hits << 1) | (q >= -half && q <= half ? 1u : 0u);
		pf->queue.grid_hits = (pf->queue.grid_hits << 1) | (g >= -half && g <= half ? 1u : 0u);
	}
	pf->scores.frames++;
	for (uint32_t i = 0; i < COMP_WEAVE_PF_PREDICTORS; i++) {
		const int64_t err = (int64_t)all->scanout_ns[i] - (int64_t)present_ns;
		if (err < -half) {
			pf->scores.by[i].late++;
		} else if (err > half) {
			pf->scores.by[i].early++;
		} else {
			pf->scores.by[i].exact++;
		}
	}
}

static inline void
comp_weave_pf_reject(struct comp_weave_pf *pf)
{
	pf->rejected_total++;
	pf->win_rejected++;
}

/*!
 * One report: the frame that returned @p fence_value was presented at
 * @p actual_present_ns (same monotonic clock as the recorded weave start).
 * @p now_ns is the time the report arrived, for staleness.
 */
static inline enum comp_weave_pf_verdict
comp_weave_pf_report(struct comp_weave_pf *pf, uint64_t fence_value, int64_t actual_present_ns, uint64_t now_ns)
{
	if (pf == NULL) {
		return COMP_WEAVE_PF_REJECTED_UNKNOWN;
	}
	const uint32_t slot = (uint32_t)(fence_value % COMP_WEAVE_PF_RING);
	if (fence_value == 0 || pf->ring[slot].fence_value != fence_value || pf->ring[slot].weave_start_ns == 0) {
		comp_weave_pf_reject(pf);
		return COMP_WEAVE_PF_REJECTED_UNKNOWN;
	}
	const uint64_t started = pf->ring[slot].weave_start_ns;
	const uint64_t stated = pf->ring[slot].stated_ns;
	const struct comp_weave_pf_statement all = pf->ring[slot].all;
	// One report per frame, whatever it says: a repeat is then "unknown".
	pf->ring[slot].weave_start_ns = 0;
	pf->ring[slot].stated_ns = 0;

	if (actual_present_ns <= 0 || (uint64_t)actual_present_ns <= started ||
	    (uint64_t)actual_present_ns - started > COMP_WEAVE_PF_MAX_RESIDUAL_NS) {
		comp_weave_pf_reject(pf);
		return COMP_WEAVE_PF_REJECTED_RANGE;
	}
	const uint64_t residual = (uint64_t)actual_present_ns - started;

	// Resuming after a silence: what the window holds may describe another
	// refresh rate. Start over rather than let it outvote the new samples.
	if (pf->recent_count > 0 && now_ns > pf->last_accept_ns &&
	    now_ns - pf->last_accept_ns > COMP_WEAVE_PF_STALE_NS) {
		pf->recent_count = 0;
		pf->recent_next = 0;
		// The grid's own inputs too: the deadline offset and the spacings
		// belong to the era before the silence.
		pf->recent_r_count = 0;
		pf->recent_r_next = 0;
		pf->delta_count = 0;
		pf->delta_next = 0;
		pf->deadline_ns = 0;
		memset(&pf->queue, 0, sizeof(pf->queue));
	}
	pf->recent_ns[pf->recent_next] = residual;
	pf->recent_next = (pf->recent_next + 1) % COMP_WEAVE_PF_MEDIAN;
	if (pf->recent_count < COMP_WEAVE_PF_MEDIAN) {
		pf->recent_count++;
	}
	pf->last_accept_ns = now_ns;

	pf->accepted_total++;
	if (pf->win_accepted == 0 || residual < pf->win_min_ns) {
		pf->win_min_ns = residual;
	}
	if (residual > pf->win_max_ns) {
		pf->win_max_ns = residual;
	}
	pf->win_accepted++;
	comp_weave_pf_grid_report(pf, started, (uint64_t)actual_present_ns, stated);
	comp_weave_pf_queue_report(pf, fence_value, started, (uint64_t)actual_present_ns);
	comp_weave_pf_score_report(pf, &all, (uint64_t)actual_present_ns);
	return COMP_WEAVE_PF_ACCEPTED;
}

/*!
 * The predicted weave->scanout interval for a weave starting at @p now_ns:
 * the median of the accepted window (the upper middle while it holds an even
 * count), or 0 = unknown while fewer than @ref COMP_WEAVE_PF_MIN_REPORTS were
 * accepted (since start or since the last stale reset) or the last accepted
 * report is older than @ref COMP_WEAVE_PF_STALE_NS.
 */
static inline uint64_t
comp_weave_pf_predict(const struct comp_weave_pf *pf, uint64_t now_ns)
{
	if (pf == NULL || pf->recent_count < COMP_WEAVE_PF_MIN_REPORTS) {
		return 0;
	}
	if (now_ns > pf->last_accept_ns && now_ns - pf->last_accept_ns > COMP_WEAVE_PF_STALE_NS) {
		return 0;
	}
	uint64_t sorted[COMP_WEAVE_PF_MEDIAN];
	const uint32_t n = pf->recent_count;
	for (uint32_t i = 0; i < n; i++) { // insertion sort, n <= 9
		uint64_t v = pf->recent_ns[i];
		uint32_t j = i;
		while (j > 0 && sorted[j - 1] > v) {
			sorted[j] = sorted[j - 1];
			j--;
		}
		sorted[j] = v;
	}
	return sorted[n / 2];
}

//! Take and clear the summary window. @p now_ns as @ref comp_weave_pf_predict.
static inline struct comp_weave_pf_stats
comp_weave_pf_take_stats(struct comp_weave_pf *pf, uint64_t now_ns)
{
	struct comp_weave_pf_stats st = {0, 0, 0, 0, 0};
	if (pf == NULL) {
		return st;
	}
	st.accepted = pf->win_accepted;
	st.rejected = pf->win_rejected;
	st.min_ns = pf->win_accepted != 0 ? pf->win_min_ns : 0;
	st.max_ns = pf->win_max_ns;
	st.median_ns = comp_weave_pf_predict(pf, now_ns);
	pf->win_accepted = 0;
	pf->win_rejected = 0;
	pf->win_min_ns = 0;
	pf->win_max_ns = 0;
	return st;
}

/*!
 * The predicted weave->scanout interval for a weave starting at @p weave_start_ns
 * ON THE VSYNC GRID: the first vsync at or after weave start + the learned
 * deadline offset, minus the weave start. 0 = unknown (the same conditions as
 * @ref comp_weave_pf_predict, or no trusted grid at @p now_ns, or no deadline
 * offset yet): the caller then falls back to the median.
 */
static inline uint64_t
comp_weave_pf_predict_grid(const struct comp_weave_pf *pf, uint64_t weave_start_ns, uint64_t now_ns)
{
	if (comp_weave_pf_predict(pf, now_ns) == 0 || pf->deadline_ns == 0) {
		return 0;
	}
	const uint64_t target = comp_vblank_grid_first_at_or_after(&pf->grid, now_ns, weave_start_ns + pf->deadline_ns,
	                                                           COMP_WEAVE_PF_GRID_TOL_NS);
	if (target <= weave_start_ns) {
		return 0;
	}
	return target - weave_start_ns;
}

/*!
 * The predicted weave->scanout interval for a weave starting at @p weave_start_ns,
 * counting the frames queued before it (see the file comment). Call before the
 * weave is recorded. @p joins_previous: this submit belongs to the same presented
 * frame as the last recorded one. 0 = unknown (the same conditions as
 * @ref comp_weave_pf_predict, no period yet, the newest reported landing too old,
 * or more submits than the ring holds since it): the caller then falls back to
 * @ref comp_weave_pf_predict_grid.
 */
static inline uint64_t
comp_weave_pf_predict_queue(const struct comp_weave_pf *pf,
                            uint64_t weave_start_ns,
                            uint64_t now_ns,
                            bool joins_previous)
{
	if (comp_weave_pf_predict(pf, now_ns) == 0 || pf->queue.fence_value == 0 || pf->queue.deadline_ns == 0) {
		return 0;
	}
	const uint64_t anchor = pf->queue.landed_ns;
	if (now_ns > anchor && now_ns - anchor >= COMP_VBLANK_GRID_STALE_NS) {
		return 0;
	}
	if (pf->last_fence_value - pf->queue.fence_value >= COMP_WEAVE_PF_RING) {
		return 0;
	}
	uint64_t vsync = 0; // whole periods after the anchor
	for (uint64_t f = pf->queue.fence_value + 1; f <= pf->last_fence_value + 1; f++) {
		const uint32_t slot = (uint32_t)(f % COMP_WEAVE_PF_RING);
		const bool is_this = f == pf->last_fence_value + 1;
		const uint64_t start = is_this ? weave_start_ns : pf->ring[slot].weave_start_ns;
		const bool joins = is_this ? joins_previous : pf->ring[slot].joins_previous;
		const uint64_t own =
		    comp_vblank_grid_steps_to(anchor, pf->queue.period_ns, start + pf->queue.deadline_ns, 0);
		const uint64_t turn = joins ? vsync : vsync + 1;
		vsync = own > turn ? own : turn;
	}
	// Never before weave_start_ns + D: vsync is at least this weave's own.
	return anchor + vsync * pf->queue.period_ns - weave_start_ns;
}

/*!
 * Is the queue replay doing worse than the grid right now? A queue that changes
 * depth faster than the reports return is always replayed one step behind, which
 * is worse than not following it at all. Judged on the last 32 scored frames.
 */
static inline bool
comp_weave_pf_queue_held_back(const struct comp_weave_pf *pf)
{
	uint32_t queue = 0, grid = 0;
	for (uint32_t i = 0; i < 32; i++) {
		queue += (pf->queue.hits >> i) & 1u;
		grid += (pf->queue.grid_hits >> i) & 1u;
	}
	return grid > queue + COMP_WEAVE_PF_HOLD_MARGIN;
}

/*!
 * What each predictor, with its fallback, states for a weave starting at
 * @p weave_start_ns. A horizon above @p max_horizon_ns is not stated. Call
 * before the weave is recorded and pass the result to
 * @ref comp_weave_pf_record_weave.
 */
static inline struct comp_weave_pf_statement
comp_weave_pf_state_all(const struct comp_weave_pf *pf,
                        uint64_t weave_start_ns,
                        uint64_t now_ns,
                        bool joins_previous,
                        uint64_t max_horizon_ns)
{
	const uint64_t queue = comp_weave_pf_predict_queue(pf, weave_start_ns, now_ns, joins_previous);
	const bool use_queue = queue != 0 && queue <= max_horizon_ns && !comp_weave_pf_queue_held_back(pf);
	const uint64_t h[COMP_WEAVE_PF_PREDICTORS] = {
	    comp_weave_pf_predict(pf, now_ns),
	    comp_weave_pf_predict_grid(pf, weave_start_ns, now_ns),
	    use_queue ? queue : 0,
	};
	struct comp_weave_pf_statement st;
	st.queue_raw_ns = queue != 0 ? weave_start_ns + queue : 0;
	st.queue_used = use_queue;
	st.grid_used = h[COMP_WEAVE_PF_GRID] != 0 && h[COMP_WEAVE_PF_GRID] <= max_horizon_ns;
	uint64_t fallback = 0;
	for (uint32_t i = 0; i < COMP_WEAVE_PF_PREDICTORS; i++) {
		if (h[i] != 0 && h[i] <= max_horizon_ns) {
			fallback = weave_start_ns + h[i];
		}
		st.scanout_ns[i] = fallback;
	}
	return st;
}

//! What a reported present time is: XrWeavePresentTimeKindDXR (XR_DXR_weave
//! v25), same values.
enum comp_weave_pf_kind
{
	COMP_WEAVE_PF_KIND_NONE = 0,          //!< not said / none yet
	COMP_WEAVE_PF_KIND_VSYNC_LATCHED = 1, //!< the platform's vblank at which the flip was latched
	COMP_WEAVE_PF_KIND_SWAP_RETURNED = 2, //!< the present call returned, or the GPU finished it
	COMP_WEAVE_PF_KIND_DRAW_ISSUED = 3,   //!< only the draw that shows it was issued
};

//! @p kind is one of the three reportable kinds.
static inline bool
comp_weave_pf_kind_valid(uint32_t kind)
{
	return kind >= COMP_WEAVE_PF_KIND_VSYNC_LATCHED && kind <= COMP_WEAVE_PF_KIND_DRAW_ISSUED;
}

//! The kind of a report as received: 0 (not said, a pre-v25 sender or no kind
//! struct chained) is VSYNC_LATCHED, the pre-v25 contract.
static inline uint32_t
comp_weave_pf_kind_or_default(uint32_t kind)
{
	return kind != COMP_WEAVE_PF_KIND_NONE ? kind : (uint32_t)COMP_WEAVE_PF_KIND_VSYNC_LATCHED;
}

//! Times of @p kind are on the panel's vsync grid (only VSYNC_LATCHED).
static inline bool
comp_weave_pf_kind_on_grid(uint32_t kind)
{
	return kind == COMP_WEAVE_PF_KIND_VSYNC_LATCHED;
}

//! Short name for logs.
static inline const char *
comp_weave_pf_kind_str(uint32_t kind)
{
	switch (kind) {
	case COMP_WEAVE_PF_KIND_VSYNC_LATCHED: return "vsync-latched";
	case COMP_WEAVE_PF_KIND_SWAP_RETURNED: return "swap-returned";
	case COMP_WEAVE_PF_KIND_DRAW_ISSUED: return "draw-issued";
	default: return "none";
	}
}

/*!
 * The predictor to PUBLISH for reports of @p kind: @p env_predictor (the
 * route's configured one) for VSYNC_LATCHED, the median for every other kind.
 * A time that is not a vsync must never be placed on the vsync grid.
 */
static inline enum comp_weave_pf_predictor
comp_weave_pf_predictor_for_kind(uint32_t kind, enum comp_weave_pf_predictor env_predictor)
{
	return comp_weave_pf_kind_on_grid(kind) ? env_predictor : COMP_WEAVE_PF_MEDIAN_ONLY;
}

/*!
 * What to publish from @p all for a weave starting at @p start_ns with
 * @p predictor: the horizon (stated scan-out minus start, 0 = nothing in
 * bounds) in @p out_horizon_ns, and where it came from. The grid is named the
 * source whenever it stated its own time, even when that equals the median's.
 */
static inline enum comp_weave_pf_source
comp_weave_pf_pick(const struct comp_weave_pf_statement *all,
                   enum comp_weave_pf_predictor predictor,
                   uint64_t start_ns,
                   uint64_t *out_horizon_ns)
{
	*out_horizon_ns = 0;
	if (all == NULL || (unsigned)predictor >= COMP_WEAVE_PF_PREDICTORS) {
		return COMP_WEAVE_PF_SOURCE_NONE;
	}
	const uint64_t stated = all->scanout_ns[predictor];
	if (stated <= start_ns) {
		return COMP_WEAVE_PF_SOURCE_NONE;
	}
	*out_horizon_ns = stated - start_ns;
	if (predictor == COMP_WEAVE_PF_QUEUE && all->queue_used) {
		return COMP_WEAVE_PF_SOURCE_QUEUE;
	}
	if (predictor != COMP_WEAVE_PF_MEDIAN_ONLY && all->grid_used) {
		return COMP_WEAVE_PF_SOURCE_GRID;
	}
	return COMP_WEAVE_PF_SOURCE_MEDIAN;
}

/*!
 * @ref comp_weave_pf_published_period for reports of @p kind: 0 for a kind
 * that is not on the vsync grid, whose reports give no period (the grid learned
 * from them is not the panel's). The caller then uses the panel's own period.
 */
static inline uint64_t
comp_weave_pf_published_period_for_kind(const struct comp_weave_pf *pf, enum comp_weave_pf_source source, uint32_t kind)
{
	return comp_weave_pf_kind_on_grid(kind) ? comp_weave_pf_published_period(pf, source) : 0;
}

/*!
 * Start the estimate over (the kind of the reports changed: the residuals
 * learned so far describe another quantity). Everything learned is dropped;
 * the submits not yet reported are kept, so their reports still resolve, but
 * without what was stated for them (a statement from the old estimate is not
 * scored against the new). The lifetime totals and the caller's frame-split
 * state are kept.
 */
static inline void
comp_weave_pf_restart(struct comp_weave_pf *pf)
{
	if (pf == NULL) {
		return;
	}
	struct
	{
		uint64_t fence_value;
		uint64_t weave_start_ns;
		bool joins_previous;
	} keep[COMP_WEAVE_PF_RING];
	for (uint32_t i = 0; i < COMP_WEAVE_PF_RING; i++) {
		keep[i].fence_value = pf->ring[i].fence_value;
		keep[i].weave_start_ns = pf->ring[i].weave_start_ns;
		keep[i].joins_previous = pf->ring[i].joins_previous;
	}
	const uint64_t last_fence_value = pf->last_fence_value;
	const uint64_t accepted_total = pf->accepted_total;
	const uint64_t rejected_total = pf->rejected_total;
	const bool splits_frames = pf->splits_frames;
	const bool frame_open = pf->frame_open;
	comp_weave_pf_reset(pf);
	for (uint32_t i = 0; i < COMP_WEAVE_PF_RING; i++) {
		if (keep[i].fence_value != 0 && keep[i].weave_start_ns != 0) {
			pf->ring[i].fence_value = keep[i].fence_value;
			pf->ring[i].weave_start_ns = keep[i].weave_start_ns;
			pf->ring[i].joins_previous = keep[i].joins_previous;
		}
	}
	pf->last_fence_value = last_fence_value;
	pf->accepted_total = accepted_total;
	pf->rejected_total = rejected_total;
	pf->splits_frames = splits_frames;
	pf->frame_open = frame_open;
}

//! Take and clear every predictor's score.
static inline struct comp_weave_pf_scores
comp_weave_pf_take_scores(struct comp_weave_pf *pf)
{
	struct comp_weave_pf_scores out;
	memset(&out, 0, sizeof(out));
	if (pf != NULL) {
		out = pf->scores;
		memset(&pf->scores, 0, sizeof(pf->scores));
	}
	return out;
}

static inline void
comp_weave_pf_sort_i32(int32_t *v, uint32_t n)
{
	// Shell sort: n <= COMP_WEAVE_PF_ERR_MAX, once per summary window.
	for (uint32_t gap = n / 2; gap > 0; gap /= 2) {
		for (uint32_t i = gap; i < n; i++) {
			const int32_t x = v[i];
			uint32_t j = i;
			while (j >= gap && v[j - gap] > x) {
				v[j] = v[j - gap];
				j -= gap;
			}
			v[j] = x;
		}
	}
}

//! Take and clear the grid summary window.
static inline struct comp_weave_pf_grid_stats
comp_weave_pf_take_grid_stats(struct comp_weave_pf *pf)
{
	struct comp_weave_pf_grid_stats st;
	memset(&st, 0, sizeof(st));
	if (pf == NULL) {
		return st;
	}
	memcpy(st.landed, pf->gwin_landed, sizeof(st.landed));
	memcpy(st.published, pf->gwin_published, sizeof(st.published));
	st.exact = pf->gwin_exact;
	st.late = pf->gwin_late;
	st.early = pf->gwin_early;
	st.unstated = pf->gwin_unstated;
	st.period_ns = pf->grid.period_ns;
	st.deadline_ns = pf->deadline_ns;
	st.period_changes = pf->grid.period_changes;
	const uint32_t n = pf->gwin_err_n;
	if (n > 0) {
		comp_weave_pf_sort_i32(pf->gwin_err_us, n);
		st.err_median_ms = pf->gwin_err_us[n / 2] / 1e3;
		for (uint32_t i = 0; i < n; i++) {
			if (pf->gwin_err_us[i] < 0) {
				pf->gwin_err_us[i] = pf->gwin_err_us[i] == INT32_MIN ? INT32_MAX : -pf->gwin_err_us[i];
			}
		}
		comp_weave_pf_sort_i32(pf->gwin_err_us, n);
		st.abs_err_p50_ms = pf->gwin_err_us[n / 2] / 1e3;
		st.abs_err_p95_ms = pf->gwin_err_us[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1] / 1e3;
		st.abs_err_max_ms = pf->gwin_err_us[n - 1] / 1e3;
	}
	memset(pf->gwin_landed, 0, sizeof(pf->gwin_landed));
	memset(pf->gwin_published, 0, sizeof(pf->gwin_published));
	pf->gwin_exact = pf->gwin_late = pf->gwin_early = pf->gwin_unstated = 0;
	pf->gwin_err_n = 0;
	return st;
}

#ifdef __cplusplus
}
#endif
