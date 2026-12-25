// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #206 on a client-presents texture session: the weave->scanout horizon
 *         from the app's present reports (XR_DXR_win32_window_binding v10,
 *         xrReportTextureTargetPresentDXR).
 * @ingroup comp_util
 *
 * An in-process shared-texture session (`_texture` class, the ADR-060 texture
 * target) has no swapchain: the display processor weaves INTO the app's shared
 * texture and the APP presents it. The runtime therefore never learns when a
 * woven frame reached the screen, and used to hand the DP 0 ("unknown") for
 * both timing slots, which leaves the vendor eye predictor on its own rough
 * horizon (measured 33 ms too long on a present-owner route).
 *
 * The app cannot name which weave it showed: there is one shared texture, no
 * frame id, and the app copies out of it at its own rate (often 20-30/s while
 * the weaves run at the panel rate). So a report carries two times on the
 * QueryPerformanceCounter-ns clock (the runtime's monotonic clock on Windows,
 * os_monotonic_get_ns):
 *
 *  - sample time: when the app took the woven pixels from the shared texture;
 *  - present time: the app's best measured time that frame was on screen, with
 *    a @ref comp_tpr_kind saying what that time is.
 *
 * The RUNTIME joins the sample time to a weave (@ref comp_tpr_join): exactly
 * the weave whose done time equals it (an app that passes back the
 * lastWovenTimeNs the runtime returned at xrWaitFrame), else the newest weave
 * that was done at or before it. The weave's internal id plays the role of the
 * XR_DXR_weave fenceValue, and the residual (present time - weave start) goes
 * to the SAME predictor the present-owner route uses
 * (comp_weave_present_feedback.h). This file adds no predictor of its own.
 *
 * Which predictor is PUBLISHED depends on the kind of the newest accepted
 * report (@ref comp_tpr_predictor_for_kind): a VSYNC_LATCHED time is on the
 * panel's vsync grid, so the grid (or, by env, the queue / the median) is used
 * as on the service route; SWAP_RETURNED and DRAW_ISSUED times are not on the
 * grid, so only the median is ever published for them.
 *
 * Pure logic, no clock, no lock, no platform calls: the caller passes "now".
 * The locked, per-session layer every compositor tier calls is
 * comp_texture_present_report_session.h. Unit tests:
 * tests/tests_comp_texture_present_report.cpp.
 */

#pragma once

#include "util/comp_weave_present_feedback.h"
#include "util/comp_late_weave_lookahead.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Weaves remembered for the join; the same depth as the predictor's ring, so
//! a weave id maps to the same slot in both.
#define COMP_TPR_RING COMP_WEAVE_PF_RING
//! Entries in one report call (XR_WIN32_TEXTURE_TARGET_PRESENT_REPORT_MAX_ENTRIES_DXR).
#define COMP_TPR_MAX_ENTRIES 8
//! A present this long after its weave started is a mis-join, not a latency.
#define COMP_TPR_MAX_LATENCY_NS (200ULL * 1000ULL * 1000ULL)
//! A horizon above this is never handed to the DP (the service route's bound).
#define COMP_TPR_HORIZON_MAX_NS (200ULL * 1000ULL * 1000ULL)

//! What a present time is (XrWin32TextureTargetPresentKindDXR, same values).
enum comp_tpr_kind
{
	COMP_TPR_KIND_NONE = 0,
	COMP_TPR_KIND_VSYNC_LATCHED = 1, //!< the platform's vblank at which the flip was latched
	COMP_TPR_KIND_SWAP_RETURNED = 2, //!< the swap / present call returned, or the GPU finished it
	COMP_TPR_KIND_DRAW_ISSUED = 3,   //!< only the draw that shows it was issued
};

//! Published predictor modes (the service route's DXR_WEAVE_PF_GRID / _QUEUE).
enum comp_tpr_mode
{
	COMP_TPR_MODE_MEDIAN = 0,
	COMP_TPR_MODE_GRID = 1,
	COMP_TPR_MODE_QUEUE = 2,
};

//! What @ref comp_tpr_report_one did with one entry.
enum comp_tpr_verdict
{
	COMP_TPR_ACCEPTED = 0,
	COMP_TPR_REJECTED_BAD,                   //!< a time <= 0, or an unknown kind
	COMP_TPR_REJECTED_PRESENT_BEFORE_SAMPLE, //!< present time before the sample time
	COMP_TPR_REJECTED_NO_WEAVE,              //!< no weave done at or before the sample (or out of the ring)
	COMP_TPR_REJECTED_DUPLICATE,             //!< that weave was already reported
	COMP_TPR_REJECTED_LATENCY,               //!< present not after weave start, or > 200 ms after it
	COMP_TPR_VERDICTS,
};

//! One report entry, as the state tracker hands it down.
struct comp_tpr_entry
{
	int64_t sample_ns;
	int64_t present_ns;
	uint32_t kind; //!< enum comp_tpr_kind
};

//! One weave, for the join.
struct comp_tpr_weave
{
	uint64_t id;       //!< 0 = empty slot
	uint64_t start_ns; //!< where the DP's eye prediction was anchored
	uint64_t done_ns;  //!< the weave was submitted (D3D11) / GPU-complete (D3D12, Vulkan)
	bool reported;
};

//! What the tier hands the DP for one weave.
struct comp_tpr_publish
{
	//! Forward horizon for set_predicted_scanout, 0 = unknown.
	uint64_t horizon_ns;
	//! Retrospective median residual for set_frame_timing, 0 = unknown.
	uint64_t residual_ns;
	enum comp_weave_pf_source source;
};

struct comp_tpr
{
	struct comp_weave_pf pf;
	struct comp_tpr_weave ring[COMP_TPR_RING]; //!< slot = id % COMP_TPR_RING
	uint64_t last_id;                          //!< newest recorded weave, 0 = none
	uint64_t last_done_ns;                     //!< its done time: lastWovenTimeNs

	//! The weave @ref comp_tpr_begin_weave started, until @ref comp_tpr_end_weave.
	struct
	{
		bool open;
		uint64_t start_ns;
		uint64_t stated_ns;
		struct comp_weave_pf_statement all;
	} pending;

	uint32_t kind;                            //!< kind of the newest accepted report, 0 = none yet
	bool seen;                                //!< at least one entry was accepted
	uint64_t accepted;                        //!< lifetime
	uint64_t rejected[COMP_TPR_VERDICTS];     //!< lifetime, by verdict ([0] unused)
	uint64_t win_rejected[COMP_TPR_VERDICTS]; //!< summary window, by verdict
	uint64_t kind_resets;                     //!< the kind changed and the predictor started over

	//! xrWaitFrame -> weave start, for the app-visible lookahead.
	uint64_t wait_ns;
	double wait_to_weave_ema_ns;
};

static inline void
comp_tpr_reset(struct comp_tpr *t)
{
	if (t != NULL) {
		memset(t, 0, sizeof(*t));
	}
}

/*!
 * The published predictor for the kind of the newest accepted report.
 * VSYNC_LATCHED follows @p env_mode (grid by default); every other kind is
 * the median: those times are not on the panel's vsync grid, and the grid and
 * the queue would place them on it.
 */
static inline enum comp_tpr_mode
comp_tpr_predictor_for_kind(uint32_t kind, enum comp_tpr_mode env_mode)
{
	return kind == COMP_TPR_KIND_VSYNC_LATCHED ? env_mode : COMP_TPR_MODE_MEDIAN;
}

/*!
 * The weave a sample time belongs to: the one whose done time EQUALS
 * @p sample_ns (an app passing back lastWovenTimeNs), else the newest whose
 * done time is at or before it. NULL = none in the ring.
 */
static inline struct comp_tpr_weave *
comp_tpr_join(struct comp_tpr *t, int64_t sample_ns)
{
	if (t == NULL || sample_ns <= 0) {
		return NULL;
	}
	const uint64_t s = (uint64_t)sample_ns;
	struct comp_tpr_weave *best = NULL;
	for (uint32_t i = 0; i < COMP_TPR_RING; i++) {
		struct comp_tpr_weave *w = &t->ring[i];
		if (w->id != 0 && w->done_ns == s) {
			return w;
		}
	}
	for (uint32_t i = 0; i < COMP_TPR_RING; i++) {
		struct comp_tpr_weave *w = &t->ring[i];
		if (w->id != 0 && w->done_ns <= s && (best == NULL || w->id > best->id)) {
			best = w;
		}
	}
	return best;
}

/*!
 * A weave is about to start at @p start_ns: what to hand the DP for it. Every
 * predictor is stated (for the scores); the published one is
 * @ref comp_tpr_predictor_for_kind's. 0 = unknown, as on a cold route: nothing
 * reported yet, fewer than COMP_WEAVE_PF_MIN_REPORTS, or the last report older
 * than COMP_WEAVE_PF_STALE_NS.
 */
static inline struct comp_tpr_publish
comp_tpr_begin_weave(struct comp_tpr *t, uint64_t start_ns, enum comp_tpr_mode env_mode)
{
	struct comp_tpr_publish out = {0, 0, COMP_WEAVE_PF_SOURCE_NONE};
	if (t == NULL) {
		return out;
	}
	if (t->wait_ns != 0 && start_ns > t->wait_ns) {
		const double phi = (double)(start_ns - t->wait_ns);
		if (phi < 250e6) {
			t->wait_to_weave_ema_ns =
			    t->wait_to_weave_ema_ns == 0.0 ? phi : t->wait_to_weave_ema_ns * 0.9 + phi * 0.1;
		}
		t->wait_ns = 0;
	}
	(void)comp_weave_pf_begin_submit(&t->pf, false); // never splits a frame
	memset(&t->pending, 0, sizeof(t->pending));
	t->pending.open = true;
	t->pending.start_ns = start_ns;
	if (!t->seen) {
		return out;
	}
	const enum comp_tpr_mode mode = comp_tpr_predictor_for_kind(t->kind, env_mode);
	t->pending.all = comp_weave_pf_state_all(&t->pf, start_ns, start_ns, false, COMP_TPR_HORIZON_MAX_NS);
	const uint32_t slot = mode == COMP_TPR_MODE_QUEUE
	                          ? COMP_WEAVE_PF_QUEUE
	                          : (mode == COMP_TPR_MODE_GRID ? COMP_WEAVE_PF_GRID : COMP_WEAVE_PF_MEDIAN_ONLY);
	const uint64_t stated = t->pending.all.scanout_ns[slot];
	if (stated > start_ns) {
		out.horizon_ns = stated - start_ns;
		if (mode == COMP_TPR_MODE_QUEUE && t->pending.all.queue_used) {
			out.source = COMP_WEAVE_PF_SOURCE_QUEUE;
		} else if (mode != COMP_TPR_MODE_MEDIAN && t->pending.all.grid_used) {
			out.source = COMP_WEAVE_PF_SOURCE_GRID;
		} else {
			out.source = COMP_WEAVE_PF_SOURCE_MEDIAN;
		}
		t->pending.stated_ns = stated;
	}
	const uint64_t median = comp_weave_pf_predict(&t->pf, start_ns);
	out.residual_ns = median <= COMP_TPR_HORIZON_MAX_NS ? median : 0;
	comp_weave_pf_note_publish(&t->pf, out.source);
	return out;
}

/*!
 * The weave @ref comp_tpr_begin_weave started is done at @p done_ns (its
 * submit returned, or the GPU finished it: the tier says which). Gives it the
 * next id. A begin without an end (the weave did not run) is simply replaced
 * by the next begin.
 *
 * @return the weave's id, 0 when no weave was open.
 */
static inline uint64_t
comp_tpr_end_weave(struct comp_tpr *t, uint64_t done_ns)
{
	if (t == NULL || !t->pending.open || t->pending.start_ns == 0 || done_ns == 0) {
		return 0;
	}
	const uint64_t id = t->last_id + 1;
	comp_weave_pf_record_weave(&t->pf, id, t->pending.start_ns, t->pending.stated_ns,
	                           t->seen ? &t->pending.all : NULL, false);
	struct comp_tpr_weave *w = &t->ring[id % COMP_TPR_RING];
	w->id = id;
	w->start_ns = t->pending.start_ns;
	// Strictly increasing done times, so a join on equality is unambiguous.
	w->done_ns = done_ns > t->last_done_ns ? done_ns : t->last_done_ns + 1;
	w->reported = false;
	t->last_id = id;
	t->last_done_ns = w->done_ns;
	t->pending.open = false;
	return id;
}

/*!
 * The kind changed: the residuals of the old kind describe another quantity.
 * The predictor starts over; the weaves not yet reported are put back so their
 * reports still resolve.
 */
static inline void
comp_tpr_restart_for_kind(struct comp_tpr *t)
{
	comp_weave_pf_reset(&t->pf);
	const uint64_t first = t->last_id >= COMP_TPR_RING ? t->last_id - COMP_TPR_RING + 1 : 1;
	for (uint64_t id = first; id <= t->last_id; id++) {
		const struct comp_tpr_weave *w = &t->ring[id % COMP_TPR_RING];
		if (w->id == id && !w->reported) {
			comp_weave_pf_record(&t->pf, id, w->start_ns);
		}
	}
	t->kind_resets++;
}

static inline enum comp_tpr_verdict
comp_tpr_reject(struct comp_tpr *t, enum comp_tpr_verdict v)
{
	t->rejected[v]++;
	t->win_rejected[v]++;
	return v;
}

/*!
 * One report entry. @p now_ns is when the report arrived (staleness).
 * @p out_weave, when not NULL, receives the joined weave's id (0 = none).
 */
static inline enum comp_tpr_verdict
comp_tpr_report_one(struct comp_tpr *t, const struct comp_tpr_entry *e, uint64_t now_ns, uint64_t *out_weave)
{
	if (out_weave != NULL) {
		*out_weave = 0;
	}
	if (t == NULL || e == NULL) {
		return COMP_TPR_REJECTED_BAD;
	}
	if (e->sample_ns <= 0 || e->present_ns <= 0 || e->kind < COMP_TPR_KIND_VSYNC_LATCHED ||
	    e->kind > COMP_TPR_KIND_DRAW_ISSUED) {
		return comp_tpr_reject(t, COMP_TPR_REJECTED_BAD);
	}
	if (e->present_ns < e->sample_ns) {
		return comp_tpr_reject(t, COMP_TPR_REJECTED_PRESENT_BEFORE_SAMPLE);
	}
	struct comp_tpr_weave *w = comp_tpr_join(t, e->sample_ns);
	if (w == NULL) {
		return comp_tpr_reject(t, COMP_TPR_REJECTED_NO_WEAVE);
	}
	if (out_weave != NULL) {
		*out_weave = w->id;
	}
	if (w->reported) {
		return comp_tpr_reject(t, COMP_TPR_REJECTED_DUPLICATE);
	}
	const uint64_t present = (uint64_t)e->present_ns;
	if (present <= w->start_ns || present - w->start_ns > COMP_TPR_MAX_LATENCY_NS) {
		return comp_tpr_reject(t, COMP_TPR_REJECTED_LATENCY);
	}
	if (t->kind != 0 && t->kind != e->kind) {
		comp_tpr_restart_for_kind(t); // before w is marked: it is put back too
	}
	t->kind = e->kind;
	w->reported = true;
	const enum comp_weave_pf_verdict v = comp_weave_pf_report(&t->pf, w->id, e->present_ns, now_ns);
	if (v != COMP_WEAVE_PF_ACCEPTED) {
		// The two rings are kept in step, so this is a range verdict in practice.
		return comp_tpr_reject(t, v == COMP_WEAVE_PF_REJECTED_RANGE ? COMP_TPR_REJECTED_LATENCY
		                                                            : COMP_TPR_REJECTED_NO_WEAVE);
	}
	t->seen = true;
	t->accepted++;
	return COMP_TPR_ACCEPTED;
}

//! QPC-ns at which the newest weave was done, 0 = none yet (lastWovenTimeNs).
static inline uint64_t
comp_tpr_last_woven_ns(const struct comp_tpr *t)
{
	return t != NULL ? t->last_done_ns : 0;
}

//! xrWaitFrame returned at @p now_ns: the span to the next weave is measured.
static inline void
comp_tpr_mark_wait_frame(struct comp_tpr *t, uint64_t now_ns)
{
	if (t != NULL) {
		t->wait_ns = now_ns;
	}
}

/*!
 * The xrWaitFrame -> photons lookahead (#867's formula, the window path's
 * equivalent): the wait -> weave span plus the measured weave -> present
 * median. 0 = unknown (no reports, stale, or not measured yet): the caller
 * keeps its fallback.
 */
static inline uint64_t
comp_tpr_lookahead_ns(const struct comp_tpr *t, uint64_t now_ns, uint64_t period_ns)
{
	if (t == NULL || !t->seen) {
		return 0;
	}
	const uint64_t r = comp_weave_pf_predict(&t->pf, now_ns);
	if (r == 0 || r > COMP_TPR_HORIZON_MAX_NS) {
		return 0;
	}
	return late_weave_lookahead_ns(t->wait_to_weave_ema_ns, r, (double)period_ns);
}

#ifdef __cplusplus
}
#endif
