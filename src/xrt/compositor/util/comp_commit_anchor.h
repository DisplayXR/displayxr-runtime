// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Release a client's commit on the tick of the weave that shows it.
 * @ingroup comp_util
 *
 * In the service the weave runs on a thread of its own: once per refresh, on the
 * present chain's frame-latency waitable, it takes the newest frame a client has
 * committed. The client's commit does not wait for that. It is held to one period
 * per frame on a schedule that starts whenever the client's first commit happened
 * to come and advances by the NOMINAL period. So where in the refresh a client is
 * released, and with it where `xrWaitFrame` wakes it, is an accident of its start
 * and drifts against the panel. A frame then waits anything from nothing to a full
 * period for its weave, and each time the drift carries it across a tick one
 * refresh shows an old frame and one frame is never shown.
 *
 * Anchored, a commit is released by the first tick after the one that released
 * the commit before it. A frame ready in time waits for the tick that takes it. A
 * frame that came after its tick has already used up its period and is not held
 * at all, so a client slower than the panel is not pushed down to half its rate.
 *
 * Pure bookkeeping without a clock, a lock or a wait: unit-tested on the host
 * (tests/tests_comp_commit_anchor.cpp). The caller serialises the calls.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Ticks older than this many periods have stopped: the client is not being woven.
#define COMP_COMMIT_ANCHOR_STALE_PERIODS 3
//! A weave must show frames this much older for so many ticks in a row before it is believed.
#define COMP_COMMIT_ANCHOR_LAG_RUN 8

//! All-zero is a valid start.
struct comp_commit_anchor
{
	uint64_t ticks;   //!< weaves that took this client's newest frame, new or not
	uint64_t tick_ns; //!< when the last one looked
	uint64_t released; //!< @ref ticks when the last commit was released
	bool joined;       //!< that commit was released on a tick (or came after one)

	//! @name A weave may show the frame of an earlier tick (it crossed adapters).
	//! @{
	uint32_t lag; //!< ticks from taking a frame to showing it
	uint32_t lag_next, lag_run;
	//! @}
	uint64_t weave_after_ns; //!< from the tick to the start of the weave, smoothed
};

enum comp_commit_anchor_verdict
{
	COMP_COMMIT_ANCHOR_IDLE = 0, //!< no ticks: pace this commit some other way
	COMP_COMMIT_ANCHOR_JOIN,     //!< wait for the next tick; says nothing about the frame
	COMP_COMMIT_ANCHOR_WAIT,     //!< in time: wait for the tick that takes it
	COMP_COMMIT_ANCHOR_LATE,     //!< its tick showed the frame before again: do not wait
};

//! The weave takes this client's newest committed frame now.
static inline void
comp_commit_anchor_tick(struct comp_commit_anchor *a, uint64_t now_ns)
{
	a->ticks++;
	a->tick_ns = now_ns;
}

//! The weave of the last tick starts now, and shows the frame taken @p lag ticks ago.
static inline void
comp_commit_anchor_weave(struct comp_commit_anchor *a, uint64_t now_ns, uint32_t lag)
{
	const uint64_t after = now_ns > a->tick_ns ? now_ns - a->tick_ns : 0;
	a->weave_after_ns = a->weave_after_ns == 0 ? after : (a->weave_after_ns * 7 + after) / 8;

	if (lag == a->lag) {
		a->lag_run = 0;
		return;
	}
	a->lag_run = a->lag_run != 0 && lag == a->lag_next ? a->lag_run + 1 : 1;
	a->lag_next = lag;
	if (a->lag_run >= COMP_COMMIT_ANCHOR_LAG_RUN) {
		a->lag = lag;
		a->lag_run = 0;
	}
}

/*!
 * When does the weave start that shows a frame ready at @p ready_ns? 0 = not
 * known: the client is not in step with the ticks.
 */
static inline uint64_t
comp_commit_anchor_weave_for(const struct comp_commit_anchor *a, uint64_t ready_ns, uint64_t period_ns)
{
	if (!a->joined || period_ns == 0 || ready_ns > a->tick_ns + 2 * COMP_COMMIT_ANCHOR_STALE_PERIODS * period_ns) {
		return 0;
	}
	const uint64_t since = ready_ns > a->tick_ns ? ready_ns - a->tick_ns : 0;
	const uint64_t n = since == 0 ? 1 : (since + period_ns - 1) / period_ns;
	return a->tick_ns + (n + a->lag) * period_ns + a->weave_after_ns;
}

//! A commit is paced some other way: the next anchored one joins afresh.
static inline void
comp_commit_anchor_leave(struct comp_commit_anchor *a)
{
	a->joined = false;
}

/*!
 * A frame can be woven from now on. With @ref COMP_COMMIT_ANCHOR_JOIN or
 * @ref COMP_COMMIT_ANCHOR_WAIT the caller waits until
 * @ref comp_commit_anchor_ticked, bounded, and calls
 * @ref comp_commit_anchor_release. The other two are released already.
 */
static inline enum comp_commit_anchor_verdict
comp_commit_anchor_arrive(struct comp_commit_anchor *a, uint64_t now_ns, uint64_t period_ns)
{
	if (a->ticks == 0 || period_ns == 0 ||
	    now_ns > a->tick_ns + COMP_COMMIT_ANCHOR_STALE_PERIODS * period_ns) {
		a->joined = false;
		return COMP_COMMIT_ANCHOR_IDLE;
	}
	if (!a->joined) {
		a->released = a->ticks;
		return COMP_COMMIT_ANCHOR_JOIN;
	}
	if (a->ticks != a->released) {
		a->released = a->ticks;
		return COMP_COMMIT_ANCHOR_LATE;
	}
	return COMP_COMMIT_ANCHOR_WAIT;
}

//! Has the tick come that a waiting commit waits for?
static inline bool
comp_commit_anchor_ticked(const struct comp_commit_anchor *a)
{
	return a->ticks != a->released;
}

//! The wait is over. @return false when no tick came: the client is no longer woven.
static inline bool
comp_commit_anchor_release(struct comp_commit_anchor *a)
{
	a->joined = comp_commit_anchor_ticked(a);
	a->released = a->ticks;
	return a->joined;
}

#ifdef __cplusplus
}
#endif
