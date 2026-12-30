// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Judder guard for picking the cross-adapter slot after the weave wait (#2337).
 * @ingroup comp_util
 *
 * ## Why this exists
 *
 * On a cross-adapter PC the hub submits a frame's copy to the scanout adapter
 * and then waits for its weave moment. A slot picked before that wait is
 * normally the PREVIOUS frame (the copy of this one has only just been
 * submitted); a slot picked after it can be this frame, one refresh fresher.
 *
 * Fresher is only better when it is steady. If the copy lands before the end of
 * the wait on some frames and after it on others, the shown frame alternates
 * between "this one" and "the one before": each miss shows a frame twice and
 * the next hit skips one. A constant one-frame age is less visible than that.
 *
 * ## The rule
 *
 * Every app frame is judged, used or not: did its own copy land by the end of
 * the wait? The late pick
 *  - engages after @ref comp_late_pick::need consecutive hits
 *    (@ref COMP_LATE_PICK_RUN_FIRST at session start);
 *  - tolerates an ISOLATED miss, one after @ref COMP_LATE_PICK_STAY_GOOD hits:
 *    that frame is shown twice, the next one is skipped, and every other frame
 *    is on time. Falling back would cost the same repeat and the same skip
 *    (at the next engage), plus a hold of old frames between them;
 *  - disengages on any other miss. That frame is shown twice whatever we do, so
 *    falling back exactly there adds no second repeat: the next frame's
 *    pre-wait pick is the one that just missed.
 *
 * One engage / disengage cycle therefore costs one repeated and one skipped
 * frame, and the cycles are kept rare: after a fallback the run needed to
 * engage again is @ref COMP_LATE_PICK_RUN_RETRY, doubling up to
 * @ref COMP_LATE_PICK_RUN_MAX while the late pick keeps failing. Either way
 * uneven motion is bounded by about one repeat and one skip per
 * @ref COMP_LATE_PICK_STAY_GOOD frames in the long run.
 *
 * A copy that lands during the short bounded wait after the weave wait
 * (comp_copy_wait.h) is a hit like any other: that wait is what makes misses rare.
 *
 * ## Transitions are not evidence
 *
 * A resize, a layout change or a rebuilt egress ring makes copies late for
 * reasons that say nothing about the steady state. The guard pauses over such a
 * frame and the @ref COMP_LATE_PICK_SETTLE frames after it: run, hold and
 * engagement stay as they are and resume afterwards. A pause never lasts more
 * than @ref COMP_LATE_PICK_PAUSE_MAX frames, so an app that changes its content
 * size all the time is judged, not left unguarded.
 *
 * Pure integer logic, no clocks or graphics types: unit-tested on the host
 * (tests/tests_comp_late_pick.cpp).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Consecutive hits before the first engage (0.5 s at 60 Hz: past the first frames' warmup).
#define COMP_LATE_PICK_RUN_FIRST 30
//! Consecutive hits to engage again after a fallback (2 s at 60 Hz).
#define COMP_LATE_PICK_RUN_RETRY 120
//! Cap of the doubled run (16 s at 60 Hz).
#define COMP_LATE_PICK_RUN_MAX 960
//! Engaged hits after which a miss counts as isolated, not as a failing pick (10 s at 60 Hz).
#define COMP_LATE_PICK_STAY_GOOD 600
//! Frames after a transition that are not judged (0.5 s at 60 Hz).
#define COMP_LATE_PICK_SETTLE 30
//! Longest stretch of frames that may go unjudged (5 s at 60 Hz).
#define COMP_LATE_PICK_PAUSE_MAX 300
//! How late a copy may be for a bounded wait to be worth it (statistics only, see @ref comp_late_pick_stats).
#define COMP_LATE_PICK_RESCUE_NS (2ULL * 1000ULL * 1000ULL)

//! What one app frame says about the late pick.
enum comp_late_pick_evidence
{
	//! Nothing: the frame was not bridged, was judged already, or its slot was taken in flight.
	COMP_LATE_PICK_NO_EVIDENCE = 0,
	//! Nothing: a resize or a layout change is settling.
	COMP_LATE_PICK_PAUSED,
	//! This frame's own copy had landed by the end of the wait.
	COMP_LATE_PICK_HIT,
	//! It had not.
	COMP_LATE_PICK_MISS,
};

enum comp_late_pick_event
{
	COMP_LATE_PICK_EVENT_NONE = 0,
	COMP_LATE_PICK_EVENT_ENGAGED,
	COMP_LATE_PICK_EVENT_DISENGAGED,
	//! An isolated miss: this frame repeats, the late pick stays engaged.
	COMP_LATE_PICK_EVENT_TOLERATED,
};

//! One app frame, as seen at the end of its weave wait. Sequence 0 = none.
struct comp_late_pick_frame
{
	uint64_t frame_seq;      //!< the frame the caller last handed to the bridge
	uint64_t submitted_seq;  //!< the newest frame the bridge really copied
	uint64_t transition_seq; //!< the newest frame that changed the layout, the content box or the ring
	bool resizing;           //!< the present target was resized a moment ago
	uint64_t pre_seq;        //!< the frame picked before the wait
	bool pre_in_flight;      //!< that pick had not landed (the layout-transition pick)
	uint64_t late_seq;       //!< newest landed, weavable frame NEWER than @ref pre_seq, or 0
};

//! What to do with it.
struct comp_late_pick_result
{
	bool use_late; //!< weave @ref comp_late_pick_frame::late_seq, not the pre-wait pick
	enum comp_late_pick_evidence evidence;
	enum comp_late_pick_event event;
};

struct comp_late_pick
{
	bool engaged;
	uint32_t run;        //!< consecutive hits while disengaged
	uint32_t need;       //!< run that engages
	uint32_t stay;       //!< hits since engaging or the last tolerated miss (saturates at STAY_GOOD)
	uint32_t paused;     //!< length of the pause in progress
	uint64_t judged_seq; //!< the last frame looked at
};

static inline void
comp_late_pick_init(struct comp_late_pick *l)
{
	l->engaged = false;
	l->run = 0;
	l->need = COMP_LATE_PICK_RUN_FIRST;
	l->stay = 0;
	l->paused = 0;
	l->judged_seq = 0;
}

//! Is @p f too close to a resize or a layout change to say anything?
static inline bool
comp_late_pick_unsettled(const struct comp_late_pick_frame *f)
{
	return f->resizing || f->pre_in_flight ||
	       (f->transition_seq != 0 && f->frame_seq < f->transition_seq + COMP_LATE_PICK_SETTLE);
}

/*!
 * Would @p f be judged a miss as it stands? Then its copy is worth a short wait.
 * Asked while disengaged too: a run of hits is what engages the late pick.
 */
static inline bool
comp_late_pick_copy_missing(const struct comp_late_pick *l, const struct comp_late_pick_frame *f)
{
	return f->frame_seq != 0 && f->submitted_seq == f->frame_seq && f->frame_seq != l->judged_seq &&
	       !comp_late_pick_unsettled(f) && f->pre_seq != f->frame_seq && f->late_seq != f->frame_seq;
}

/*!
 * Judge one app frame and decide which slot it weaves. `use_late` is never true
 * without a newer slot, so the shown sequence never steps back relative to the
 * pre-wait pick.
 */
static inline struct comp_late_pick_result
comp_late_pick_step(struct comp_late_pick *l, const struct comp_late_pick_frame *f)
{
	struct comp_late_pick_result r = {false, COMP_LATE_PICK_NO_EVIDENCE, COMP_LATE_PICK_EVENT_NONE};

	if (f->frame_seq != 0 && f->submitted_seq == f->frame_seq && f->frame_seq != l->judged_seq) {
		l->judged_seq = f->frame_seq;
		const bool unsettled = comp_late_pick_unsettled(f);
		if (!unsettled) {
			l->paused = 0;
		}
		if (unsettled && l->paused < COMP_LATE_PICK_PAUSE_MAX) {
			l->paused++;
			r.evidence = COMP_LATE_PICK_PAUSED;
		} else if (f->pre_seq == f->frame_seq) {
			r.evidence = f->pre_in_flight ? COMP_LATE_PICK_NO_EVIDENCE : COMP_LATE_PICK_HIT;
		} else {
			r.evidence = f->late_seq == f->frame_seq ? COMP_LATE_PICK_HIT : COMP_LATE_PICK_MISS;
		}
	}

	if (r.evidence == COMP_LATE_PICK_HIT) {
		if (l->engaged) {
			if (l->stay < COMP_LATE_PICK_STAY_GOOD) {
				l->stay++;
			}
		} else if (++l->run >= l->need) {
			l->engaged = true;
			l->stay = 0;
			l->run = 0;
			r.event = COMP_LATE_PICK_EVENT_ENGAGED;
		}
	} else if (r.evidence == COMP_LATE_PICK_MISS) {
		l->run = 0;
		if (l->engaged && l->stay >= COMP_LATE_PICK_STAY_GOOD) {
			// The long good stay also forgives the holds before it.
			l->stay = 0;
			l->need = COMP_LATE_PICK_RUN_FIRST;
			r.event = COMP_LATE_PICK_EVENT_TOLERATED;
		} else if (l->engaged) {
			l->engaged = false;
			r.event = COMP_LATE_PICK_EVENT_DISENGAGED;
			if (l->need < COMP_LATE_PICK_RUN_RETRY) {
				l->need = COMP_LATE_PICK_RUN_RETRY;
			} else if (l->need < COMP_LATE_PICK_RUN_MAX) {
				l->need *= 2;
			}
		}
	}

	r.use_late = l->engaged && f->late_seq > f->pre_seq;
	return r;
}


/*
 *
 * Which slots of the bridge's ring the look after the wait can end on.
 *
 */

/*!
 * The newest LANDED slot of layout @p gen newer than @p than_seq, or -1.
 *
 * @param seqs     The frame each slot holds, 0 = none.
 * @param gens     The layout generation each slot was painted under.
 * @param done_seq The newest frame whose copy has landed.
 */
static inline int32_t
comp_late_pick_newest_landed(
    const uint64_t *seqs, const uint64_t *gens, int32_t count, uint64_t gen, uint64_t than_seq, uint64_t done_seq)
{
	int32_t pick = -1;
	uint64_t best = than_seq;
	for (int32_t i = 0; i < count; i++) {
		if (seqs[i] > best && seqs[i] <= done_seq && gens[i] == gen) {
			best = seqs[i];
			pick = i;
		}
	}
	return pick;
}

/*!
 * Walk every slot that @ref comp_late_pick_newest_landed could return later on,
 * oldest first: the next one after @p than_seq, landed or NOT, or -1. For a
 * decision that has to be taken before the wait (the present chain) and must
 * hold for whichever slot is woven after it.
 */
static inline int32_t
comp_late_pick_next_candidate(
    const uint64_t *seqs, const uint64_t *gens, int32_t count, uint64_t gen, uint64_t than_seq)
{
	int32_t next = -1;
	for (int32_t i = 0; i < count; i++) {
		if (seqs[i] > than_seq && gens[i] == gen && (next < 0 || seqs[i] < seqs[next])) {
			next = i;
		}
	}
	return next;
}


/*
 *
 * Statistics, for the bridge's pick lines.
 *
 */

//! <1, 1-2, 2-4, 4-8, >=8 ms.
#define COMP_LATE_PICK_BUCKETS 5

struct comp_late_pick_stats
{
	//! @name Every look after the wait lands in exactly one of these.
	//! @{
	uint64_t repicked;   //!< the newer slot was woven
	uint64_t held;       //!< a newer slot had landed, the guard kept the pre-wait pick
	uint64_t early;      //!< the frame's own copy had landed before the wait already
	uint64_t not_landed; //!< nothing newer had landed (judged or not)
	//! @}
	uint64_t misses, tolerated, fallbacks, engages, paused;

	//! How long after the end of the wait a missing copy landed.
	uint64_t late_hist[COMP_LATE_PICK_BUCKETS];
	//! Misses without that time (the one before was still being timed).
	uint64_t late_untimed;
	//! With a copy missing: how much later the weave could have started and still made its vblank.
	uint64_t slack_hist[COMP_LATE_PICK_BUCKETS];
	uint64_t slack_unknown;
	//! Timed misses a wait of at most @ref COMP_LATE_PICK_RESCUE_NS, and at most the slack, would have caught.
	uint64_t rescuable;
};

static inline uint32_t
comp_late_pick_bucket(uint64_t ns)
{
	const uint64_t ms = ns / (1000ULL * 1000ULL);
	return ms < 1 ? 0 : ms < 2 ? 1 : ms < 4 ? 2 : ms < 8 ? 3 : 4;
}

static inline void
comp_late_pick_stats_look(struct comp_late_pick_stats *st,
                          const struct comp_late_pick_frame *f,
                          const struct comp_late_pick_result *r)
{
	if (r->use_late) {
		st->repicked++;
	} else if (f->late_seq > f->pre_seq) {
		st->held++;
	} else if (f->pre_seq == f->frame_seq && !f->pre_in_flight) {
		st->early++;
	} else {
		st->not_landed++;
	}
	st->paused += r->evidence == COMP_LATE_PICK_PAUSED ? 1 : 0;
	st->misses += r->evidence == COMP_LATE_PICK_MISS ? 1 : 0;
	st->engages += r->event == COMP_LATE_PICK_EVENT_ENGAGED ? 1 : 0;
	st->fallbacks += r->event == COMP_LATE_PICK_EVENT_DISENGAGED ? 1 : 0;
	st->tolerated += r->event == COMP_LATE_PICK_EVENT_TOLERATED ? 1 : 0;
}

//! @p slack_ns < 0 = the target does not know.
static inline void
comp_late_pick_stats_slack(struct comp_late_pick_stats *st, int64_t slack_ns)
{
	if (slack_ns < 0) {
		st->slack_unknown++;
	} else {
		st->slack_hist[comp_late_pick_bucket((uint64_t)slack_ns)]++;
	}
}

//! A missing copy landed @p late_ns after the end of its wait; @p slack_ns is that miss's.
static inline void
comp_late_pick_stats_landed(struct comp_late_pick_stats *st, uint64_t late_ns, int64_t slack_ns)
{
	st->late_hist[comp_late_pick_bucket(late_ns)]++;
	if (slack_ns >= 0 && late_ns <= (uint64_t)slack_ns && late_ns <= COMP_LATE_PICK_RESCUE_NS) {
		st->rescuable++;
	}
}

#ifdef __cplusplus
}
#endif
