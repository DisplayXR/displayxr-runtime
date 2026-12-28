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
 * ## The three brakes
 *
 * - **Expired waits.** A wait that ends without the copy cost time for nothing.
 *   The next @ref COMP_COPY_WAIT_EXPIRY_FIRST frames do not wait, doubled for
 *   each further one up to @ref COMP_COPY_WAIT_EXPIRY_MAX; one that pays off
 *   resets this. A copy that is always late by more than the cap so costs one
 *   short wait in about a thousand frames.
 * - **Frame rate.** An app that holds the refresh rate has idle time that its
 *   next weave wait absorbs, so a wait here costs it nothing. An app that does
 *   not has none: every microsecond waited may lengthen its frame. It may wait
 *   only out of a credit of 1/@ref COMP_COPY_WAIT_CREDIT_DIV of the elapsed
 *   time, which bounds the loss of frame rate at that fraction. An app that the
 *   waits themselves pushed below the refresh rate ends up under the same limit.
 * - **Missed vblanks.** The margin is an estimate, so the outcome is checked: a
 *   frame shown later than the vblank it was on course for at the end of its
 *   weave wait is a slip. Many frames slip without any wait (an app below the
 *   refresh rate, a queued present, a busy GPU), so frames that waited are held
 *   against the recent slip rate of those that did not. Over the last
 *   @ref COMP_COPY_WAIT_WINDOW waits, slips beyond the expected number by both
 *   @ref COMP_COPY_WAIT_EXCESS and four standard deviations stop the waiting for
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
//! Waits that are held against the baseline, and how many it takes to judge.
#define COMP_COPY_WAIT_WINDOW 64
#define COMP_COPY_WAIT_JUDGE_MIN 16
//! Smallest number of slips beyond the expected that stops the waiting.
#define COMP_COPY_WAIT_EXCESS 6
//! Frames without a wait before their slip rate is a baseline; its smoothing (about 1 s).
#define COMP_COPY_WAIT_BASE_MIN 32
#define COMP_COPY_WAIT_BASE_SMOOTH 64
//! An app holds the refresh rate up to this mean weave interval, percent of a refresh.
#define COMP_COPY_WAIT_HOLDS_PCT 106
#define COMP_COPY_WAIT_INTERVAL_SMOOTH 32
//! Else it may wait for 1 % of the time, saved up to 8 ms.
#define COMP_COPY_WAIT_CREDIT_DIV 100
#define COMP_COPY_WAIT_CREDIT_MAX_NS (8ULL * 1000ULL * 1000ULL)
//! For this many frames (10 s at 60 Hz), doubling up to MAX.
#define COMP_COPY_WAIT_SLIP_FIRST 600
#define COMP_COPY_WAIT_SLIP_MAX 9600
//! Judged waits without a stop that forgive the earlier ones.
#define COMP_COPY_WAIT_FORGIVE 256

enum comp_copy_wait_verdict
{
	COMP_COPY_WAIT_GO = 0,
	COMP_COPY_WAIT_OFF,       //!< cap 0
	COMP_COPY_WAIT_HELD,      //!< a brake is on
	COMP_COPY_WAIT_NO_ROOM,   //!< slack unknown or not above the margin
	COMP_COPY_WAIT_NO_CREDIT, //!< the app does not hold the refresh rate and has used up its credit
};

struct comp_copy_wait
{
	uint64_t cap_ns;
	uint32_t hold;        //!< frames left without a wait
	uint32_t expiry_hold; //!< the next expiry's hold
	uint32_t slip_hold;   //!< the next stop's hold
	bool stopped;         //!< the hold in force is a stop for slips
	uint32_t clean;       //!< judged waits since the last stop

	//! @name Pace of the app frames.
	//! @{
	uint64_t last_ns;     //!< end of the previous frame's weave wait
	uint64_t interval_ns; //!< smoothed weave interval
	uint32_t intervals;   //!< samples in it (saturates)
	uint64_t credit_ns;
	//! @}

	//! @name Slips. Rates are in 1/65536.
	//! @{
	uint32_t base;   //!< smoothed slip rate of the frames that did not wait
	uint32_t base_n; //!< samples in it (saturates)
	uint32_t judged; //!< waits in the window
	uint32_t next;
	bool slip[COMP_COPY_WAIT_WINDOW];
	uint32_t expected[COMP_COPY_WAIT_WINDOW]; //!< the baseline when that wait was judged
	                                          //! @}
};

static inline void
comp_copy_wait_init(struct comp_copy_wait *w, uint32_t cap_us)
{
	w->cap_ns = (uint64_t)cap_us * 1000ULL;
	w->hold = 0;
	w->expiry_hold = COMP_COPY_WAIT_EXPIRY_FIRST;
	w->slip_hold = COMP_COPY_WAIT_SLIP_FIRST;
	w->stopped = false;
	w->clean = 0;
	w->last_ns = 0;
	w->interval_ns = 0;
	w->intervals = 0;
	w->credit_ns = 0;
	w->base = 0;
	w->base_n = 0;
	w->judged = 0;
	w->next = 0;
}

//! Does the app weave at the refresh rate? Unknown = no.
static inline bool
comp_copy_wait_holds_rate(const struct comp_copy_wait *w, uint64_t period_ns)
{
	return period_ns != 0 && w->intervals >= COMP_COPY_WAIT_INTERVAL_SMOOTH &&
	       w->interval_ns * 100 <= period_ns * COMP_COPY_WAIT_HOLDS_PCT;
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

//! Once per app frame, before @ref comp_copy_wait_budget. @p now_ns: the end of its weave wait.
static inline void
comp_copy_wait_frame(struct comp_copy_wait *w, uint64_t now_ns, uint64_t period_ns)
{
	const uint64_t dt = w->last_ns != 0 && now_ns > w->last_ns ? now_ns - w->last_ns : 0;
	w->last_ns = now_ns;
	// A gap of more than 8 refreshes is a pause, not a pace.
	if (dt != 0 && period_ns != 0 && dt <= period_ns * 8) {
		// A plain mean at first, then an exponential one.
		if (w->intervals < COMP_COPY_WAIT_INTERVAL_SMOOTH) {
			w->intervals++;
		}
		const int64_t d = (int64_t)dt - (int64_t)w->interval_ns;
		w->interval_ns = (uint64_t)((int64_t)w->interval_ns + d / (int64_t)w->intervals);
		w->credit_ns += dt / COMP_COPY_WAIT_CREDIT_DIV;
		if (w->credit_ns > COMP_COPY_WAIT_CREDIT_MAX_NS) {
			w->credit_ns = COMP_COPY_WAIT_CREDIT_MAX_NS;
		}
	}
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
	const uint64_t budget = room < w->cap_ns ? room : w->cap_ns;
	// All or nothing: a wait cut short by the credit would mostly expire.
	if (!comp_copy_wait_holds_rate(w, period_ns) && w->credit_ns < budget) {
		*out_verdict = COMP_COPY_WAIT_NO_CREDIT;
		return 0;
	}
	return budget;
}

//! The wait is over: did it bring the copy?
static inline void
comp_copy_wait_done(struct comp_copy_wait *w, bool landed, uint64_t waited_ns)
{
	w->credit_ns = w->credit_ns > waited_ns ? w->credit_ns - waited_ns : 0;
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

//! A frame that did not wait has been shown, on the vblank it was on course for or later.
static inline void
comp_copy_wait_shown_other(struct comp_copy_wait *w, bool slipped)
{
	// A plain mean at first, then an exponential one.
	if (w->base_n < COMP_COPY_WAIT_BASE_SMOOTH) {
		w->base_n++;
	}
	const int32_t d = (slipped ? 65536 : 0) - (int32_t)w->base;
	w->base = (uint32_t)((int32_t)w->base + d / (int32_t)w->base_n);
}

/*!
 * A frame that waited has been shown. Arrives a few frames after the wait.
 *
 * @return true when this one stops the waiting.
 */
static inline bool
comp_copy_wait_shown(struct comp_copy_wait *w, bool slipped)
{
	if (w->stopped || w->base_n < COMP_COPY_WAIT_BASE_MIN) {
		return false; // from before the stop, or nothing to compare with yet
	}
	w->slip[w->next] = slipped;
	w->expected[w->next] = w->base;
	w->next = (w->next + 1) % COMP_COPY_WAIT_WINDOW;
	if (w->judged < COMP_COPY_WAIT_WINDOW) {
		w->judged++;
	}
	if (++w->clean >= COMP_COPY_WAIT_FORGIVE) {
		w->clean = COMP_COPY_WAIT_FORGIVE;
		w->slip_hold = COMP_COPY_WAIT_SLIP_FIRST;
	}
	if (w->judged < COMP_COPY_WAIT_JUDGE_MIN) {
		return false;
	}

	// Slips beyond the expected number, and the variance of that number.
	int64_t excess = 0;
	int64_t var = 0;
	for (uint32_t i = 0; i < w->judged; i++) {
		const int64_t p = w->expected[i];
		excess += (w->slip[i] ? 65536 : 0) - p;
		var += p * (65536 - p) / 65536;
	}
	if (excess < COMP_COPY_WAIT_EXCESS * 65536 || excess * excess < 16 * var * 65536) {
		return false;
	}
	w->stopped = true;
	w->judged = 0;
	w->next = 0;
	w->clean = 0;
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
	uint64_t rescued, expired, held, no_room, no_credit, off;
	uint64_t rescue_hist[COMP_COPY_WAIT_BUCKETS];
	uint64_t stops;
	//! Shown frames that could be checked against the vblank they were on course for.
	uint64_t waited_shown, waited_slipped, other_shown, other_slipped;
	//! Right now: the smoothed weave interval, and the slip rate the waits are held against (1/65536).
	uint64_t interval_ns;
	uint32_t base;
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
	case COMP_COPY_WAIT_NO_CREDIT: st->no_credit++; break;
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
