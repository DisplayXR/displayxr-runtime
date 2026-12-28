// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  How long the hub may wait for a cross-adapter copy that is just late (#2337).
 * @ingroup comp_util
 *
 * When a frame's own copy has not landed at the end of the weave wait, it is
 * usually late by less than a millisecond while the weave has several to spare.
 * A short wait then buys a frame that is one refresh fresher. This decides how
 * long: at most a cap, at most the time the weave can give up, and not at all
 * after waits that did not pay.
 *
 * ## The budget
 *
 * The caller's slack is "how much later could the weave start and still make its
 * vblank", from the vblank grid and the measured CPU cost from weave start to
 * the return of the present. It leaves out the weave's GPU time after that
 * return, which is not measured. @ref comp_copy_wait_margin_ns stands in for it:
 * a quarter of a refresh, at least 2 ms. No grid, or less slack than the margin:
 * no wait.
 *
 * ## The two brakes
 *
 * - **Expired waits.** A wait that ends without the copy cost time for nothing.
 *   The next @ref COMP_COPY_WAIT_EXPIRY_FIRST frames do not wait, doubled for
 *   each further one up to @ref COMP_COPY_WAIT_EXPIRY_MAX; one that pays off
 *   resets this. A copy that is always late by more than the cap so costs one
 *   short wait in about a thousand frames.
 * - **Missed vblanks.** The margin is an estimate, so the outcome is checked: a
 *   frame that waited and was shown later than the vblank it was on course for
 *   when the wait began is a slip. @ref COMP_COPY_WAIT_SLIPS of them in the last
 *   @ref COMP_COPY_WAIT_WINDOW waits stop the waiting for
 *   @ref COMP_COPY_WAIT_SLIP_FIRST frames, doubled while it keeps happening.
 *
 * Pure integer logic: unit-tested on the host (tests/tests_comp_copy_wait.cpp).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Default and largest accepted cap, microseconds (`DXR_HUB_PICK_WAIT_US`).
#define COMP_COPY_WAIT_CAP_US 2000
#define COMP_COPY_WAIT_CAP_US_MAX 5000
//! Shorter budgets are not worth a thread switch.
#define COMP_COPY_WAIT_MIN_NS (100ULL * 1000ULL)
//! Floor of the margin.
#define COMP_COPY_WAIT_MARGIN_MIN_NS (2ULL * 1000ULL * 1000ULL)
//! Frames without a wait after an expired one: first, and cap of the doubling (16 s at 60 Hz).
#define COMP_COPY_WAIT_EXPIRY_FIRST 16
#define COMP_COPY_WAIT_EXPIRY_MAX 960
//! This many slips in the last WINDOW waits stop the waiting.
#define COMP_COPY_WAIT_SLIPS 4
#define COMP_COPY_WAIT_WINDOW 32
//! For this many frames (10 s at 60 Hz), doubling up to MAX.
#define COMP_COPY_WAIT_SLIP_FIRST 600
#define COMP_COPY_WAIT_SLIP_MAX 9600
//! Waits in a row without a slip that forgive the earlier stops.
#define COMP_COPY_WAIT_FORGIVE 120

enum comp_copy_wait_verdict
{
	COMP_COPY_WAIT_GO = 0,
	COMP_COPY_WAIT_OFF,     //!< cap 0
	COMP_COPY_WAIT_HELD,    //!< a brake is on
	COMP_COPY_WAIT_NO_ROOM, //!< slack unknown or not above the margin
};

struct comp_copy_wait
{
	uint64_t cap_ns;
	uint32_t hold;        //!< frames left without a wait
	uint32_t expiry_hold; //!< the next expiry's hold
	uint32_t slip_hold;   //!< the next stop's hold
	bool stopped;         //!< the hold in force is a stop for slips
	uint32_t history;     //!< the last WINDOW judged waits, newest in bit 0, 1 = slip
	uint32_t clean;       //!< judged waits in a row without a slip
};

static inline void
comp_copy_wait_init(struct comp_copy_wait *w, uint32_t cap_us)
{
	w->cap_ns = (uint64_t)cap_us * 1000ULL;
	w->hold = 0;
	w->expiry_hold = COMP_COPY_WAIT_EXPIRY_FIRST;
	w->slip_hold = COMP_COPY_WAIT_SLIP_FIRST;
	w->stopped = false;
	w->history = 0;
	w->clean = 0;
}

//! The cap from the environment: a whole number of microseconds, clamped; anything else is the default.
static inline uint32_t
comp_copy_wait_parse_cap_us(const char *v)
{
	if (v == NULL || v[0] == '\0') {
		return COMP_COPY_WAIT_CAP_US;
	}
	uint32_t us = 0;
	for (const char *p = v; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			return COMP_COPY_WAIT_CAP_US;
		}
		us = us * 10 + (uint32_t)(*p - '0');
		if (us > COMP_COPY_WAIT_CAP_US_MAX) {
			us = COMP_COPY_WAIT_CAP_US_MAX;
		}
	}
	return us;
}

//! What the slack must keep for the weave's GPU work and the jitter of the estimate.
static inline uint64_t
comp_copy_wait_margin_ns(uint64_t period_ns)
{
	const uint64_t quarter = period_ns / 4;
	return quarter > COMP_COPY_WAIT_MARGIN_MIN_NS ? quarter : COMP_COPY_WAIT_MARGIN_MIN_NS;
}

//! Once per app frame, before @ref comp_copy_wait_budget.
static inline void
comp_copy_wait_frame(struct comp_copy_wait *w)
{
	if (w->hold > 0 && --w->hold == 0) {
		w->stopped = false;
	}
}

/*!
 * How long to wait now for a copy that is missing; 0 = do not.
 *
 * @param slack_ns < 0 = unknown.
 * @param period_ns 0 = unknown.
 */
static inline uint64_t
comp_copy_wait_budget(const struct comp_copy_wait *w,
                      int64_t slack_ns,
                      uint64_t period_ns,
                      enum comp_copy_wait_verdict *out_verdict)
{
	*out_verdict = COMP_COPY_WAIT_GO;
	if (w->cap_ns == 0) {
		*out_verdict = COMP_COPY_WAIT_OFF;
		return 0;
	}
	if (w->hold > 0) {
		*out_verdict = COMP_COPY_WAIT_HELD;
		return 0;
	}
	const uint64_t margin = comp_copy_wait_margin_ns(period_ns);
	if (slack_ns < 0 || period_ns == 0 || (uint64_t)slack_ns < margin + COMP_COPY_WAIT_MIN_NS) {
		*out_verdict = COMP_COPY_WAIT_NO_ROOM;
		return 0;
	}
	const uint64_t room = (uint64_t)slack_ns - margin;
	return room < w->cap_ns ? room : w->cap_ns;
}

//! The wait is over: did it bring the copy?
static inline void
comp_copy_wait_done(struct comp_copy_wait *w, bool landed)
{
	if (landed) {
		w->expiry_hold = COMP_COPY_WAIT_EXPIRY_FIRST;
		return;
	}
	if (w->hold < w->expiry_hold) {
		w->hold = w->expiry_hold;
	}
	w->expiry_hold *= 2;
	if (w->expiry_hold > COMP_COPY_WAIT_EXPIRY_MAX) {
		w->expiry_hold = COMP_COPY_WAIT_EXPIRY_MAX;
	}
}

/*!
 * A frame that waited has been shown, on its vblank or later. Arrives a few
 * frames after the wait.
 *
 * @return true when this one stops the waiting.
 */
static inline bool
comp_copy_wait_shown(struct comp_copy_wait *w, bool slipped)
{
	if (w->stopped) {
		return false; // from before the stop
	}
	w->history = (w->history << 1) | (slipped ? 1u : 0u);
	if (!slipped) {
		if (++w->clean >= COMP_COPY_WAIT_FORGIVE) {
			w->clean = COMP_COPY_WAIT_FORGIVE;
			w->slip_hold = COMP_COPY_WAIT_SLIP_FIRST;
		}
		return false;
	}
	w->clean = 0;
	uint32_t slips = 0;
	for (uint32_t h = w->history; h != 0; h &= h - 1) {
		slips++;
	}
	if (slips < COMP_COPY_WAIT_SLIPS) {
		return false;
	}
	w->stopped = true;
	w->history = 0;
	w->hold = w->slip_hold;
	w->slip_hold *= 2;
	if (w->slip_hold > COMP_COPY_WAIT_SLIP_MAX) {
		w->slip_hold = COMP_COPY_WAIT_SLIP_MAX;
	}
	return true;
}


/*
 *
 * Statistics, for the bridge's log lines.
 *
 */

//! <0.25, 0.25-0.5, 0.5-1, 1-2, >=2 ms.
#define COMP_COPY_WAIT_BUCKETS 5

//! What one app frame did about a missing copy.
struct comp_copy_wait_note
{
	bool missing; //!< the frame's own copy had not landed and the frame is judged
	enum comp_copy_wait_verdict verdict;
	int64_t slack_ns;   //!< at the end of the weave wait, -1 = unknown
	uint64_t waited_ns; //!< 0 = did not wait
	bool rescued;       //!< the wait brought the copy, and it can be woven
};

struct comp_copy_wait_stats
{
	//! Every missing copy lands in exactly one of these.
	uint64_t rescued, expired, held, no_room, off;
	uint64_t rescue_hist[COMP_COPY_WAIT_BUCKETS];
	uint64_t stops;
	//! Shown frames that could be checked against the vblank they were on course for.
	uint64_t waited_shown, waited_slipped, other_shown, other_slipped;
};

static inline uint32_t
comp_copy_wait_bucket(uint64_t ns)
{
	const uint64_t q = ns / (250ULL * 1000ULL);
	return q < 1 ? 0 : q < 2 ? 1 : q < 4 ? 2 : q < 8 ? 3 : 4;
}

static inline void
comp_copy_wait_stats_note(struct comp_copy_wait_stats *st, const struct comp_copy_wait_note *n)
{
	if (!n->missing) {
		return;
	}
	switch (n->verdict) {
	case COMP_COPY_WAIT_OFF: st->off++; break;
	case COMP_COPY_WAIT_HELD: st->held++; break;
	case COMP_COPY_WAIT_NO_ROOM: st->no_room++; break;
	case COMP_COPY_WAIT_GO:
		if (n->rescued) {
			st->rescued++;
			st->rescue_hist[comp_copy_wait_bucket(n->waited_ns)]++;
		} else {
			st->expired++;
		}
		break;
	}
}

#ifdef __cplusplus
}
#endif
