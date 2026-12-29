// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Adaptive wake delay: how much later `xrWaitFrame` may wake an app.
 * @ingroup comp_util
 *
 * ## Why this exists
 *
 * An in-process app is paced by the weave: `xrEndFrame` blocks until the weave's
 * moment, weaves, presents and returns, and `xrWaitFrame` then wakes the app at
 * once. A light app is ready long before the next weave and idles inside
 * `xrEndFrame`, holding eyes it sampled at the start of that idle time. Waking
 * it later moves the idle time to before `xrLocateViews`, so the same frame is
 * drawn for a younger viewer pose. The weave, the present and the promised
 * vblank stay where they are.
 *
 * ## The rule
 *
 *     cost   = ready - wake - waited for the hub  over the last 64 frames
 *     margin = max(3 ms, p95(cost) - p50(cost))
 *     delay  = (next weave tick - now) - p95(cost) - margin
 *
 * never negative, at most half a refresh period, and growing by at most
 * 0.25 ms per frame (it shrinks at once). The next weave tick is the last one
 * plus the refresh period; a tick is the end of a weave wait that really
 * blocked, which is also when the late slot pick looks for the frame. A weave
 * that did not block is counted on that grid, for a few frames in a row.
 *
 * The wake is stamped after the delay, so the cost does not grow with it. It must
 * not shrink with it either. On one GPU a frame may have to wait for the hub's
 * previous weave (it rewrites textures that weave reads). Woken at once, it spends
 * most of its time in that wait; woken later, none. That time is not its own
 * and is taken out (@ref comp_wake_pace_weave::busy_ns).
 *
 * Any miss (@ref comp_wake_pace_why, first group) sets the delay to 0 and holds
 * it there: 120 frames, doubling up to 960 each time a delay in force missed.
 * 960 delayed frames without a miss forgive the earlier ones. A miss with no
 * delay in force, or with one below 1 ms, is the app's own business; it only
 * renews the 120 frames.
 *
 * A miss needs a lost refresh as evidence: a weave more than 1.5 periods after
 * the last tick, a flip after the vblank it was on course for, a frame not
 * presented, or an older frame woven in its place. That a weave wait did not
 * block, or that a frame became ready after its tick, is not one by itself: the
 * weave has most of a period to go. Such frames raise the p95, which shrinks the
 * delay. And a refresh the frame would have lost without the delay too is not
 * held against the delay.
 *
 * Where the weave runs on a thread of its own (the service), its tick is known
 * for every frame and does not depend on the app
 * (@ref comp_wake_pace_weave::tick_known). There a frame that was ready in time
 * and still had to wait for more than one refresh met a hiccup of that thread,
 * which is no miss.
 *
 * In every state where the rule has nothing to work with, or nothing to win, the
 * delay is 0, which is the behaviour without this file (second group).
 *
 * Pure integer logic, no clock, lock or graphics type: unit-tested on the host
 * (tests/tests_comp_wake_pace.cpp). comp_wake_pace_session.h adds those.
 */

#pragma once

#include "comp_late_pick.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COMP_WAKE_PACE_SAMPLES 64
//! Smallest margin kept between the frame being ready and the weave.
#define COMP_WAKE_PACE_MARGIN_NS (3ULL * 1000 * 1000)
//! Most the delay grows per frame.
#define COMP_WAKE_PACE_STEP_NS (250ULL * 1000)
//! A miss under a smaller delay than this was not the delay's doing.
#define COMP_WAKE_PACE_BLAME_NS (1ULL * 1000 * 1000)
//! A weave wait shorter than this did not block: its end is not a tick.
#define COMP_WAKE_PACE_BLOCKED_NS (2ULL * 1000 * 1000)
//! Weaves in a row that may miss a tick of their own before the grid is given up.
#define COMP_WAKE_PACE_UNBLOCKED_MAX 8
//! A known tick may come this fraction of a period later than the one predicted and move the grid.
#define COMP_WAKE_PACE_TICK_DRIFT 64
#define COMP_WAKE_PACE_HOLD_FIRST 120
#define COMP_WAKE_PACE_HOLD_MAX 960
//! Delayed frames without a miss after which the hold starts at its first length again.
#define COMP_WAKE_PACE_FORGIVE 960
//! Repaints are flowing when the last one is at most this many periods old.
#define COMP_WAKE_PACE_REPAINT_PERIODS 30
//! Frames in a row without a delay, in a session that never had one, before it is called refused.
#define COMP_WAKE_PACE_REFUSED_RUN 600

//! Why the delay is 0.
enum comp_wake_pace_why
{
	COMP_WAKE_PACE_OK = 0,

	//! @name Misses: the frame was late, or never shown.
	//! @{
	COMP_WAKE_PACE_MISS_UNPRESENTED, //!< no weave or no present (also: hidden)
	COMP_WAKE_PACE_MISS_NOT_LANDED,  //!< the frame's copy was not there at the slot pick
	COMP_WAKE_PACE_MISS_HELD,        //!< it was, but the late pick had fallen back
	COMP_WAKE_PACE_MISS_LATE,        //!< not ready at its weave, on a route where that weaves an older one
	COMP_WAKE_PACE_MISS_SLIPPED,     //!< more than 1.5 periods since the last tick
	COMP_WAKE_PACE_MISS_WRONG_SLOT,  //!< a flip came later than the vblank it was on course for
	//! @}

	//! @name Refusals: no delay, and no penalty.
	//! @{
	COMP_WAKE_PACE_NO_PACER,      //!< this route has no weave wait, or cannot time its frames
	COMP_WAKE_PACE_IN_FLIGHT,     //!< the frame waited for before has not ended
	COMP_WAKE_PACE_NOT_LOCATED,   //!< no `xrLocateViews` between that wake and that frame's end
	COMP_WAKE_PACE_APP_PACED,     //!< `DXR_APP_FRAME_DIVISOR` paces the app
	COMP_WAKE_PACE_UNSETTLED,     //!< a resize, a drag or a layout change
	COMP_WAKE_PACE_QUEUE_DEPTH,   //!< more than one frame may queue
	COMP_WAKE_PACE_REPAINTS,      //!< the runtime re-weaves between the app's frames
	COMP_WAKE_PACE_NO_TICK,       //!< the weave tick is unknown
	COMP_WAKE_PACE_BELOW_REFRESH, //!< the app does not make the refresh rate
	COMP_WAKE_PACE_WARMUP,        //!< fewer than 64 costs known
	COMP_WAKE_PACE_HOLD,          //!< waiting after a miss
	COMP_WAKE_PACE_NO_IDLE,       //!< the frame cost leaves no idle time
	                              //! @}
};

static inline const char *
comp_wake_pace_why_str(enum comp_wake_pace_why why)
{
	switch (why) {
	case COMP_WAKE_PACE_OK: return "none";
	case COMP_WAKE_PACE_MISS_UNPRESENTED: return "a frame was not presented";
	case COMP_WAKE_PACE_MISS_NOT_LANDED: return "a frame's copy had not landed at the slot pick";
	case COMP_WAKE_PACE_MISS_HELD: return "the late slot pick fell back to the previous frame";
	case COMP_WAKE_PACE_MISS_LATE: return "a frame was ready only after its weave started";
	case COMP_WAKE_PACE_MISS_SLIPPED: return "a weave came more than 1.5 refresh periods after the last";
	case COMP_WAKE_PACE_MISS_WRONG_SLOT: return "a frame flipped after the vblank it was on course for";
	case COMP_WAKE_PACE_NO_PACER: return "this route has no weave wait, or cannot time its frames";
	case COMP_WAKE_PACE_IN_FLIGHT: return "two frames in flight";
	case COMP_WAKE_PACE_NOT_LOCATED: return "no xrLocateViews between the wake and the frame's end";
	case COMP_WAKE_PACE_APP_PACED: return "DXR_APP_FRAME_DIVISOR paces the app";
	case COMP_WAKE_PACE_UNSETTLED: return "resize, drag or layout change";
	case COMP_WAKE_PACE_QUEUE_DEPTH: return "present queue deeper than 1";
	case COMP_WAKE_PACE_REPAINTS: return "repaints are flowing";
	case COMP_WAKE_PACE_NO_TICK: return "the weave tick is unknown";
	case COMP_WAKE_PACE_BELOW_REFRESH: return "the app runs below the refresh rate";
	case COMP_WAKE_PACE_WARMUP: return "still measuring the frame cost";
	case COMP_WAKE_PACE_HOLD: return "holding after a miss";
	case COMP_WAKE_PACE_NO_IDLE: return "the frame cost leaves no idle time";
	}
	return "?";
}


/*
 *
 * What a present target notes about an app frame's weave.
 *
 */

//! What the late pick (comp_late_pick.h) says about one frame.
enum comp_wake_pace_pick
{
	COMP_WAKE_PACE_PICK_NONE = 0, //!< no late pick on this route, or it says nothing
	COMP_WAKE_PACE_PICK_WOVEN,    //!< this very frame was woven (always, where there is only one to weave)
	COMP_WAKE_PACE_PICK_NOT_LANDED,
	COMP_WAKE_PACE_PICK_HELD,
	COMP_WAKE_PACE_PICK_UNSETTLED,
};

static inline enum comp_wake_pace_pick
comp_wake_pace_pick_from(const struct comp_late_pick_frame *f, const struct comp_late_pick_result *r)
{
	if (r->evidence == COMP_LATE_PICK_PAUSED || comp_late_pick_unsettled(f)) {
		return COMP_WAKE_PACE_PICK_UNSETTLED;
	}
	// A frame the bridge did not take (submitted_seq behind) never lands.
	if (r->evidence == COMP_LATE_PICK_MISS || f->submitted_seq != f->frame_seq) {
		return COMP_WAKE_PACE_PICK_NOT_LANDED;
	}
	if (f->late_seq > f->pre_seq) {
		return r->use_late ? COMP_WAKE_PACE_PICK_WOVEN : COMP_WAKE_PACE_PICK_HELD;
	}
	return f->pre_seq == f->frame_seq ? COMP_WAKE_PACE_PICK_WOVEN : COMP_WAKE_PACE_PICK_NONE;
}

//! One app frame's weave, and the presenter's state when it ended.
struct comp_wake_pace_weave
{
	bool woven;     //!< the frame reached its weave wait
	bool presented; //!< and its present succeeded
	//! The frame's pixels can be woven since then; 0 = they still cannot, or
	//! (@ref COMP_WAKE_PACE_PICK_WOVEN) that time is not known.
	uint64_t ready_ns;
	uint64_t arrive_ns; //!< arrival at the weave wait
	uint64_t weave_ns;  //!< end of the weave wait
	//! The GPU was done with the weave this frame's GPU work queued behind; 0 = none, or unknown.
	uint64_t busy_ns;
	uint64_t blocked_ns; //!< how long that wait took
	//! @ref weave_ns is a tick, however long the frame waited for it; for a frame
	//! that came too late, the tick it missed.
	bool tick_known;
	enum comp_wake_pace_pick pick;
	bool slot_late; //!< a recent flip came after the vblank it was on course for

	uint64_t period_ns; //!< refresh period, 0 = unknown
	uint32_t queue_depth;
	uint64_t last_repaint_ns; //!< 0 = none yet
	bool unsettled;
};

//! Kept by a present target, under the compositor lock.
struct comp_wake_pace_stamp
{
	uint64_t begin_ns, end_ns;
	uint64_t last_repaint_ns;
	bool open, presented;
};

//! An app frame arrives at its weave wait.
static inline void
comp_wake_pace_stamp_begin(struct comp_wake_pace_stamp *s, uint64_t now_ns)
{
	s->begin_ns = now_ns;
	s->end_ns = 0;
	s->open = true;
	s->presented = false;
}

//! Its weave starts.
static inline void
comp_wake_pace_stamp_end(struct comp_wake_pace_stamp *s, uint64_t now_ns)
{
	s->end_ns = now_ns;
}

static inline void
comp_wake_pace_stamp_repaint(struct comp_wake_pace_stamp *s, uint64_t now_ns)
{
	s->last_repaint_ns = now_ns;
}

//! A present succeeded. Counts for the app frame only while one is open.
static inline void
comp_wake_pace_stamp_present(struct comp_wake_pace_stamp *s)
{
	s->presented = s->presented || s->open;
}

/*!
 * Close the frame and write it to @p w, whose presenter fields are the caller's
 * to fill. `ready_ns` is the arrival at the wait: all a route without a fence
 * for the frame's pixels knows.
 */
static inline void
comp_wake_pace_stamp_take(struct comp_wake_pace_stamp *s, struct comp_wake_pace_weave *w)
{
	w->woven = s->open && s->end_ns != 0;
	w->presented = w->woven && s->presented;
	w->ready_ns = w->woven ? s->begin_ns : 0;
	w->arrive_ns = w->ready_ns;
	w->weave_ns = s->end_ns;
	w->blocked_ns = w->woven && s->end_ns > s->begin_ns ? s->end_ns - s->begin_ns : 0;
	w->last_repaint_ns = s->last_repaint_ns;
	s->open = false;
	s->presented = false;
}


/*
 *
 * The rule.
 *
 */

enum comp_wake_pace_event
{
	COMP_WAKE_PACE_EVENT_NONE = 0,
	COMP_WAKE_PACE_EVENT_ENGAGED, //!< the session's first delay
	COMP_WAKE_PACE_EVENT_BACKOFF, //!< a delay in force met a miss
	COMP_WAKE_PACE_EVENT_REFUSED, //!< @ref COMP_WAKE_PACE_REFUSED_RUN frames and never a delay (once)
};

struct comp_wake_pace_result
{
	uint64_t delay_ns;
	uint64_t target_ns; //!< what the rule allows; @ref delay_ns grows towards it
	enum comp_wake_pace_event event;
	enum comp_wake_pace_why why; //!< of a zero delay, or of the event
};

//! The last @ref COMP_WAKE_PACE_SAMPLES values of something, in ns.
struct comp_wake_pace_ring
{
	int64_t v[COMP_WAKE_PACE_SAMPLES];
	uint32_t n, head;
};

static inline void
comp_wake_pace_ring_add(struct comp_wake_pace_ring *r, int64_t v)
{
	r->v[r->head] = v;
	r->head = (r->head + 1) % COMP_WAKE_PACE_SAMPLES;
	r->n += r->n < COMP_WAKE_PACE_SAMPLES ? 1 : 0;
}

//! The smallest value that at least @p pct percent of them do not exceed; 0 when empty.
static inline int64_t
comp_wake_pace_ring_pct(const struct comp_wake_pace_ring *r, uint32_t pct)
{
	int64_t s[COMP_WAKE_PACE_SAMPLES];
	for (uint32_t i = 0; i < r->n; i++) {
		uint32_t j = i;
		for (; j > 0 && s[j - 1] > r->v[i]; j--) {
			s[j] = s[j - 1];
		}
		s[j] = r->v[i];
	}
	return r->n == 0 ? 0 : s[(r->n * pct + 99) / 100 - 1];
}

struct comp_wake_pace
{
	uint64_t max_ns; //!< extra cap, 0 = none

	uint64_t delay_ns; //!< in force
	uint32_t hold;     //!< frames left at 0
	uint32_t hold_len; //!< length of the next hold after a back-off
	uint32_t good;     //!< delayed frames since the last miss (saturates)
	uint32_t backoffs;
	bool ever_engaged, refused_told;
	uint32_t refused_run;

	struct comp_wake_pace_ring cost;
	uint64_t p50_ns, p95_ns; //!< of @ref cost
	//! @name For the log only.
	//! @{
	struct comp_wake_pace_ring slack;    //!< weave - ready, negative = ready after the tick
	struct comp_wake_pace_ring behind;   //!< time behind the hub's previous weave, not in @ref cost
	struct comp_wake_pace_ring tick_err; //!< distance of a weave from the tick predicted for it
	//! @}

	int64_t waited_id; //!< the last frame woken, 0 = none
	uint64_t wake_ns;  //!< when
	bool located;      //!< since then
	int64_t ended_id;  //!< the last frame committed
	bool ended_located;

	bool has_pacer;
	enum comp_wake_pace_why miss, last_miss;
	bool miss_excused; //!< the frame would have lost that refresh without the delay too
	//! @name The last miss, for the log.
	//! @{
	uint64_t miss_delay_ns, miss_blocked_ns, miss_interval_ns; //!< interval: since the last tick
	int64_t miss_slack_ns;                                     //!< as @ref slack; 0 = not known
	//! @}
	bool unsettled;
	uint64_t tick_ns;         //!< the tick of the last weave, 0 = unknown
	uint32_t unblocked;       //!< weaves in a row that did not block
	uint64_t weave_ns;        //!< the last weave
	uint64_t interval_ema_ns; //!< weave to weave, 0 = unknown
	uint64_t period_ns;
	uint64_t last_repaint_ns;
	uint32_t queue_depth;
};

static inline void
comp_wake_pace_init(struct comp_wake_pace *p, uint64_t max_ns)
{
	memset(p, 0, sizeof(*p));
	p->max_ns = max_ns;
	p->hold_len = COMP_WAKE_PACE_HOLD_FIRST;
}

static inline void
comp_wake_pace_add_cost(struct comp_wake_pace *p, uint64_t cost_ns)
{
	comp_wake_pace_ring_add(&p->cost, (int64_t)cost_ns);
	p->p50_ns = (uint64_t)comp_wake_pace_ring_pct(&p->cost, 50);
	p->p95_ns = (uint64_t)comp_wake_pace_ring_pct(&p->cost, 95);
}

//! The app asked for the viewer's eyes.
static inline void
comp_wake_pace_locate(struct comp_wake_pace *p)
{
	p->located = true;
}

static inline enum comp_wake_pace_why
comp_wake_pace_judge(const struct comp_wake_pace_weave *w, uint64_t interval_ns, uint64_t last_tick_ns)
{
	if (w->pick == COMP_WAKE_PACE_PICK_NOT_LANDED) {
		return COMP_WAKE_PACE_MISS_NOT_LANDED;
	}
	if (w->pick == COMP_WAKE_PACE_PICK_HELD) {
		return COMP_WAKE_PACE_MISS_HELD;
	}
	if (w->pick != COMP_WAKE_PACE_PICK_WOVEN && (w->ready_ns == 0 || w->ready_ns > w->weave_ns)) {
		return COMP_WAKE_PACE_MISS_LATE;
	}
	const bool in_time = w->tick_known && last_tick_ns != 0 && w->ready_ns <= last_tick_ns + w->period_ns;
	if (w->period_ns != 0 && interval_ns > w->period_ns + w->period_ns / 2 && !in_time) {
		return COMP_WAKE_PACE_MISS_SLIPPED;
	}
	return w->slot_late ? COMP_WAKE_PACE_MISS_WRONG_SLOT : COMP_WAKE_PACE_OK;
}

//! Which tick was the weave @p w of?
static inline void
comp_wake_pace_tick(struct comp_wake_pace *p, const struct comp_wake_pace_weave *w)
{
	if (w->tick_known && p->tick_ns != 0 && w->period_ns != 0) {
		// A thread is sometimes woken late, never early: follow an earlier tick at
		// once and a later one slowly, or one late tick would move the next aim.
		const uint64_t since = w->weave_ns > p->tick_ns ? w->weave_ns - p->tick_ns : 0;
		const uint64_t n = (since + w->period_ns / 2) / w->period_ns;
		const uint64_t due = p->tick_ns + n * w->period_ns + w->period_ns / COMP_WAKE_PACE_TICK_DRIFT;
		p->tick_ns = w->weave_ns < due ? w->weave_ns : due;
		p->unblocked = 0;
		return;
	}
	if (w->tick_known || w->blocked_ns >= COMP_WAKE_PACE_BLOCKED_NS) {
		p->tick_ns = w->weave_ns;
		p->unblocked = 0;
		return;
	}
	p->unblocked++;
	if (p->tick_ns == 0 || w->period_ns == 0 || p->unblocked > COMP_WAKE_PACE_UNBLOCKED_MAX) {
		p->tick_ns = 0;
		return;
	}
	// The nearest one. A weave takes at least one tick, also when its wait let it
	// through a little early.
	const uint64_t since = w->weave_ns > p->tick_ns ? w->weave_ns - p->tick_ns : 0;
	const uint64_t n = (since + w->period_ns / 2) / w->period_ns;
	p->tick_ns += (n > 1 ? n : 1) * w->period_ns;
}

/*!
 * Frame @p frame_id has ended (`xrEndFrame`). @p w is its weave, or NULL on a
 * route that has no weave wait or cannot time its frames.
 */
static inline void
comp_wake_pace_commit(struct comp_wake_pace *p, int64_t frame_id, const struct comp_wake_pace_weave *w)
{
	const bool own = p->waited_id != 0 && frame_id == p->waited_id;
	p->ended_id = frame_id;
	p->ended_located = own && p->located;
	p->has_pacer = w != NULL;
	p->miss = COMP_WAKE_PACE_OK;
	if (w == NULL) {
		p->tick_ns = 0;
		return;
	}

	p->period_ns = w->period_ns;
	p->queue_depth = w->queue_depth;
	p->last_repaint_ns = w->last_repaint_ns;
	p->unsettled = w->unsettled || w->pick == COMP_WAKE_PACE_PICK_UNSETTLED;

	if (!w->woven || !w->presented) {
		p->tick_ns = 0;
		p->weave_ns = 0;
		p->miss_excused = false;
		p->miss_delay_ns = own ? p->delay_ns : 0;
		p->miss_blocked_ns = w->blocked_ns;
		p->miss_interval_ns = 0;
		p->miss_slack_ns = 0;
		p->interval_ema_ns = 0;
		p->miss = p->unsettled ? COMP_WAKE_PACE_OK : COMP_WAKE_PACE_MISS_UNPRESENTED;
		return;
	}

	const uint64_t interval = p->weave_ns != 0 && w->weave_ns > p->weave_ns ? w->weave_ns - p->weave_ns : 0;
	p->weave_ns = w->weave_ns;
	p->interval_ema_ns =
	    p->interval_ema_ns == 0 || interval == 0 ? interval : (p->interval_ema_ns * 7 + interval) / 8;
	const uint64_t last_tick = p->tick_ns;
	const uint64_t since_tick = last_tick == 0 ? interval : w->weave_ns > last_tick ? w->weave_ns - last_tick : 0;
	comp_wake_pace_tick(p, w);
	if (p->unsettled) {
		return; // says nothing about the steady state
	}

	p->miss = comp_wake_pace_judge(w, since_tick, last_tick);
	if (p->miss != COMP_WAKE_PACE_OK) {
		p->miss_delay_ns = own ? p->delay_ns : 0;
		p->miss_blocked_ns = w->blocked_ns;
		p->miss_interval_ns = since_tick;
		p->miss_slack_ns = w->ready_ns != 0 ? (int64_t)(w->weave_ns - w->ready_ns) : 0;
		const bool slipped_anyway = p->miss == COMP_WAKE_PACE_MISS_SLIPPED && last_tick != 0 &&
		                            w->arrive_ns > last_tick + w->period_ns + p->miss_delay_ns;
		const bool late_anyway = p->miss == COMP_WAKE_PACE_MISS_LATE && w->ready_ns != 0 &&
		                         w->ready_ns > w->weave_ns + p->miss_delay_ns;
		p->miss_excused = slipped_anyway || late_anyway;
	}
	if (last_tick != 0 && w->period_ns != 0 &&
	    (w->tick_known || w->blocked_ns >= COMP_WAKE_PACE_BLOCKED_NS)) {
		const int64_t err = (int64_t)since_tick - (int64_t)w->period_ns;
		comp_wake_pace_ring_add(&p->tick_err, err < 0 ? -err : err);
	}
	if (own && w->ready_ns > p->wake_ns) {
		// Up to its arrival the app was busy anyway. A frame ready before the
		// weave was over did not wait for it.
		const uint64_t behind =
		    w->busy_ns > w->arrive_ns && w->busy_ns <= w->ready_ns && w->arrive_ns >= p->wake_ns
		        ? w->busy_ns - w->arrive_ns
		        : 0;
		comp_wake_pace_ring_add(&p->behind, (int64_t)behind);
		comp_wake_pace_add_cost(p, w->ready_ns - p->wake_ns - behind);
		comp_wake_pace_ring_add(&p->slack, (int64_t)(w->weave_ns - w->ready_ns));
	}
}

//! Is there anything to delay, apart from the cost? The first reason that says no.
static inline enum comp_wake_pace_why
comp_wake_pace_refusal(const struct comp_wake_pace *p, uint64_t now_ns, bool app_paced)
{
	if (p->waited_id == 0) {
		return COMP_WAKE_PACE_WARMUP;
	}
	if (p->ended_id != p->waited_id) {
		return COMP_WAKE_PACE_IN_FLIGHT;
	}
	if (!p->has_pacer) {
		return COMP_WAKE_PACE_NO_PACER;
	}
	if (app_paced) {
		return COMP_WAKE_PACE_APP_PACED;
	}
	if (p->unsettled) {
		return COMP_WAKE_PACE_UNSETTLED;
	}
	if (p->queue_depth > 1) {
		return COMP_WAKE_PACE_QUEUE_DEPTH;
	}
	if (p->last_repaint_ns != 0 && now_ns < p->last_repaint_ns + COMP_WAKE_PACE_REPAINT_PERIODS * p->period_ns) {
		return COMP_WAKE_PACE_REPAINTS;
	}
	if (!p->ended_located) {
		return COMP_WAKE_PACE_NOT_LOCATED;
	}
	if (p->period_ns != 0 && p->interval_ema_ns > p->period_ns + p->period_ns / 4) {
		return COMP_WAKE_PACE_BELOW_REFRESH;
	}
	// Weaves closer than the panel's own rate are not on its ticks.
	if (p->period_ns == 0 || p->tick_ns == 0 || p->interval_ema_ns < p->period_ns - p->period_ns / 4 ||
	    now_ns < p->weave_ns || now_ns - p->weave_ns > 2 * p->period_ns || p->tick_ns > now_ns + p->period_ns) {
		return COMP_WAKE_PACE_NO_TICK;
	}
	return p->cost.n < COMP_WAKE_PACE_SAMPLES ? COMP_WAKE_PACE_WARMUP : COMP_WAKE_PACE_OK;
}

/*!
 * In `xrWaitFrame`, at @p now_ns: how much longer the app sleeps.
 *
 * @param app_paced The `DXR_APP_FRAME_DIVISOR` grid paces this app.
 */
static inline struct comp_wake_pace_result
comp_wake_pace_decide(struct comp_wake_pace *p, uint64_t now_ns, bool app_paced)
{
	struct comp_wake_pace_result r = {0, 0, COMP_WAKE_PACE_EVENT_NONE, COMP_WAKE_PACE_OK};

	const enum comp_wake_pace_why miss = p->miss;
	p->miss = COMP_WAKE_PACE_OK; // judged once
	if (miss != COMP_WAKE_PACE_OK) {
		p->last_miss = miss;
		p->good = 0;
		const bool blamed = p->delay_ns >= COMP_WAKE_PACE_BLAME_NS && !p->miss_excused;
		p->delay_ns = 0;
		if (blamed) {
			p->hold = p->hold_len;
			p->hold_len =
			    p->hold_len * 2 > COMP_WAKE_PACE_HOLD_MAX ? COMP_WAKE_PACE_HOLD_MAX : p->hold_len * 2;
			p->backoffs++;
			r.event = COMP_WAKE_PACE_EVENT_BACKOFF;
			r.why = miss;
			return r;
		}
		if (p->hold < COMP_WAKE_PACE_HOLD_FIRST) {
			p->hold = COMP_WAKE_PACE_HOLD_FIRST;
		}
	} else if (p->hold > 0) {
		p->hold--;
	}

	r.why = comp_wake_pace_refusal(p, now_ns, app_paced);
	if (r.why == COMP_WAKE_PACE_OK && p->hold > 0) {
		r.why = COMP_WAKE_PACE_HOLD;
	}
	if (r.why == COMP_WAKE_PACE_OK) {
		const uint64_t since = now_ns > p->tick_ns ? now_ns - p->tick_ns : 0;
		const uint64_t tick = p->tick_ns + (since / p->period_ns + 1) * p->period_ns;
		const uint64_t spread = p->p95_ns - p->p50_ns;
		const uint64_t need =
		    p->p95_ns + (spread > COMP_WAKE_PACE_MARGIN_NS ? spread : COMP_WAKE_PACE_MARGIN_NS);
		uint64_t cap = p->period_ns / 2;
		if (p->max_ns != 0 && p->max_ns < cap) {
			cap = p->max_ns;
		}
		r.target_ns = tick - now_ns > need ? tick - now_ns - need : 0;
		r.target_ns = r.target_ns > cap ? cap : r.target_ns;
		r.why = r.target_ns == 0 ? COMP_WAKE_PACE_NO_IDLE : COMP_WAKE_PACE_OK;
	}

	const uint64_t grown = p->delay_ns + COMP_WAKE_PACE_STEP_NS;
	p->delay_ns = r.target_ns < grown ? r.target_ns : grown;
	r.delay_ns = p->delay_ns;

	if (r.delay_ns > 0) {
		p->refused_run = 0;
		if (p->good < COMP_WAKE_PACE_FORGIVE && ++p->good == COMP_WAKE_PACE_FORGIVE) {
			p->hold_len = COMP_WAKE_PACE_HOLD_FIRST;
		}
		if (!p->ever_engaged) {
			p->ever_engaged = true;
			r.event = COMP_WAKE_PACE_EVENT_ENGAGED;
		}
	} else if (!p->ever_engaged && !p->refused_told && ++p->refused_run >= COMP_WAKE_PACE_REFUSED_RUN) {
		p->refused_told = true;
		r.event = COMP_WAKE_PACE_EVENT_REFUSED;
	}
	return r;
}

//! The app is woken for @p frame_id.
static inline void
comp_wake_pace_woke(struct comp_wake_pace *p, int64_t frame_id, uint64_t now_ns)
{
	p->waited_id = frame_id;
	p->wake_ns = now_ns;
	p->located = false;
}

#ifdef __cplusplus
}
#endif
