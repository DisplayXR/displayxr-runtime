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
 *    (@ref COMP_LATE_PICK_RUN_FIRST at session start), and
 *  - disengages on the FIRST miss. That frame is shown twice whatever we do, so
 *    falling back exactly there adds no second repeat: the next frame's
 *    pre-wait pick is the one that just missed.
 *
 * One engage / disengage cycle therefore costs one repeated and one skipped
 * frame, and the cycles are kept rare: after a miss the run needed to engage
 * again is @ref COMP_LATE_PICK_RUN_RETRY, doubling up to
 * @ref COMP_LATE_PICK_RUN_MAX while the late pick keeps failing within
 * @ref COMP_LATE_PICK_STAY_GOOD frames of engaging. A copy whose cost sits
 * right at the end of the wait ends up on the steady pre-wait pick.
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
//! Consecutive hits to engage again after a miss (2 s at 60 Hz).
#define COMP_LATE_PICK_RUN_RETRY 120
//! Cap of the doubled run (about 1 min at 60 Hz).
#define COMP_LATE_PICK_RUN_MAX 3840
//! Engaged frames after which a miss counts as isolated, not as a failing pick (10 s at 60 Hz).
#define COMP_LATE_PICK_STAY_GOOD 600

//! What one app frame says about the late pick.
enum comp_late_pick_evidence
{
	//! Nothing: the frame was not bridged, was judged already, or its slot was taken in flight.
	COMP_LATE_PICK_NO_EVIDENCE = 0,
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
};

//! One app frame, as seen at the end of its weave wait. Sequence 0 = none.
struct comp_late_pick_frame
{
	uint64_t frame_seq;     //!< the frame the caller last handed to the bridge
	uint64_t submitted_seq; //!< the newest frame the bridge really copied
	uint64_t pre_seq;       //!< the frame picked before the wait
	bool pre_in_flight;     //!< that pick had not landed (the layout-transition pick)
	uint64_t late_seq;      //!< newest landed, weavable frame NEWER than @ref pre_seq, or 0
};

struct comp_late_pick
{
	bool engaged;
	uint32_t run;        //!< consecutive hits while disengaged
	uint32_t need;       //!< run that engages
	uint32_t stay;       //!< hits since engaging (saturates at STAY_GOOD)
	uint64_t judged_seq; //!< the last frame that gave evidence
	uint64_t engages;    //!< totals, diagnostics only
	uint64_t disengages;
};

static inline void
comp_late_pick_init(struct comp_late_pick *l)
{
	l->engaged = false;
	l->run = 0;
	l->need = COMP_LATE_PICK_RUN_FIRST;
	l->stay = 0;
	l->judged_seq = 0;
	l->engages = 0;
	l->disengages = 0;
}

static inline enum comp_late_pick_evidence
comp_late_pick_judge(const struct comp_late_pick *l, const struct comp_late_pick_frame *f)
{
	if (f->frame_seq == 0 || f->submitted_seq != f->frame_seq || f->frame_seq == l->judged_seq) {
		return COMP_LATE_PICK_NO_EVIDENCE;
	}
	if (f->pre_seq == f->frame_seq) {
		return f->pre_in_flight ? COMP_LATE_PICK_NO_EVIDENCE : COMP_LATE_PICK_HIT;
	}
	return f->late_seq == f->frame_seq ? COMP_LATE_PICK_HIT : COMP_LATE_PICK_MISS;
}

/*!
 * Judge one app frame and decide which slot it weaves.
 *
 * @param[out] out_event Optional: whether this frame engaged / disengaged the late pick.
 * @return true = weave @ref comp_late_pick_frame::late_seq; false = keep the
 *         pre-wait pick. Never true without a newer slot, so the shown sequence
 *         never steps back relative to the pre-wait pick.
 */
static inline bool
comp_late_pick_step(struct comp_late_pick *l,
                    const struct comp_late_pick_frame *f,
                    enum comp_late_pick_event *out_event)
{
	enum comp_late_pick_event ev = COMP_LATE_PICK_EVENT_NONE;
	const enum comp_late_pick_evidence e = comp_late_pick_judge(l, f);
	if (e != COMP_LATE_PICK_NO_EVIDENCE) {
		l->judged_seq = f->frame_seq;
	}

	if (e == COMP_LATE_PICK_HIT) {
		if (l->engaged) {
			if (l->stay < COMP_LATE_PICK_STAY_GOOD) {
				l->stay++;
			}
		} else if (++l->run >= l->need) {
			l->engaged = true;
			l->stay = 0;
			l->run = 0;
			l->engages++;
			ev = COMP_LATE_PICK_EVENT_ENGAGED;
		}
	} else if (e == COMP_LATE_PICK_MISS) {
		l->run = 0;
		if (l->engaged) {
			l->engaged = false;
			l->disengages++;
			ev = COMP_LATE_PICK_EVENT_DISENGAGED;
			if (l->stay >= COMP_LATE_PICK_STAY_GOOD || l->need < COMP_LATE_PICK_RUN_RETRY) {
				l->need = COMP_LATE_PICK_RUN_RETRY;
			} else if (l->need < COMP_LATE_PICK_RUN_MAX) {
				l->need *= 2;
			}
		}
	}

	if (out_event != NULL) {
		*out_event = ev;
	}
	return l->engaged && f->late_seq > f->pre_seq;
}

#ifdef __cplusplus
}
#endif
