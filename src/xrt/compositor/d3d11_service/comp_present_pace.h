// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which swap chain a frame-latency slot was won on, in the D3D11
 *         service. Pure bookkeeping, so ctest can pin the rule without a
 *         device, a window or a second thread.
 *
 * The render thread waits on the frame-latency waitable of the chain it is
 * about to present to. A satisfied wait CONSUMES one slot of that chain, and
 * the present that follows must know it: the wait leaves a token. A present on
 * a chain whose slot was never consumed leaves that waitable one credit up for
 * good, which is one more frame of queue and one more refresh of latency.
 *
 * The wait runs without the render mutex, so the chain can be released and
 * re-created while it is parked. Neither the chain's address nor its waitable's
 * handle value says which chain it was: both are reused. So:
 *
 *  - every chain gets a generation when it is made, never reused, never 0;
 *  - a token carries the generation it was won on, and only a present on that
 *    generation may spend it;
 *  - releasing a generation also withdraws it from a wait that is still parked,
 *    so what that wait wins is refused instead of stored.
 *
 * The caller serialises the calls (one lock per struct, never held across the
 * wait itself), and takes that lock to release a generation BEFORE it closes
 * the waitable.
 *
 * @ingroup comp_d3d11_service
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! All-zero = nothing to pace on. Every field is a chain generation, 0 = none.
struct comp_present_pace
{
	uint64_t target;  //!< the chain the next wait is for
	uint64_t waiting; //!< the chain the wait under way is for, while it is still alive
	uint64_t token;   //!< the chain an unspent slot was won on
};

enum comp_present_pace_result
{
	COMP_PRESENT_PACE_TIMEOUT = 0, //!< the wait won nothing
	COMP_PRESENT_PACE_STORED,      //!< a slot was won and the token says so
	COMP_PRESENT_PACE_REFUSED,     //!< a slot was won on a chain released during the wait
};

//! The next wait is for @p gen (0: for no chain). An unspent token stays.
static inline void
comp_present_pace_publish(struct comp_present_pace *p, uint64_t gen)
{
	p->target = gen;
}

//! Start a wait. Returns the generation to wait for, 0 = nothing to wait on.
static inline uint64_t
comp_present_pace_wait_begin(struct comp_present_pace *p)
{
	p->waiting = p->target;
	return p->waiting;
}

//! The wait for @p gen is over; @p won: it consumed a slot.
static inline enum comp_present_pace_result
comp_present_pace_wait_end(struct comp_present_pace *p, uint64_t gen, bool won)
{
	const bool alive = gen != 0 && p->waiting == gen;
	p->waiting = 0;
	if (!won) {
		return COMP_PRESENT_PACE_TIMEOUT; // an earlier unspent token stays
	}
	if (!alive) {
		return COMP_PRESENT_PACE_REFUSED;
	}
	p->token = gen;
	return COMP_PRESENT_PACE_STORED;
}

//! May a present on @p gen go ahead on the token? Spends it if so.
static inline bool
comp_present_pace_spend(struct comp_present_pace *p, uint64_t gen)
{
	if (gen == 0 || p->token != gen) {
		return false;
	}
	p->token = 0;
	return true;
}

/*!
 * Take out a token that is not for the chain paced on now, so that the next win
 * cannot overwrite it. Returns its generation (0: none); the slot belongs to
 * that chain and the caller keeps it there.
 */
static inline uint64_t
comp_present_pace_take_foreign(struct comp_present_pace *p)
{
	const uint64_t gen = p->token;
	if (gen == 0 || gen == p->target) {
		return 0;
	}
	p->token = 0;
	return gen;
}

//! The chain @p gen goes away: nothing may be waited for, stored or spent on it.
static inline void
comp_present_pace_release(struct comp_present_pace *p, uint64_t gen)
{
	if (gen == 0) {
		return;
	}
	if (p->target == gen) {
		p->target = 0;
	}
	if (p->waiting == gen) {
		p->waiting = 0;
	}
	if (p->token == gen) {
		p->token = 0;
	}
}

#ifdef __cplusplus
}
#endif
