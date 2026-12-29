// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  When the render thread sends a weave client's standing 3D wish mask
 *         again: pure, and therefore testable (#3105).
 * @ingroup comp_d3d11_service
 *
 * `publish_local_zone_mask` is a request, not a completion: a display processor
 * may read the mask back without blocking and act on it at a LATER publish of
 * the same generation. A weave client publishes with its submits, so while it
 * weaves there always is a later publish. When its last 3D tile goes away it
 * stops submitting: the flat mask it leaves behind is published once, and the
 * panel stays 3D over a flat page until the client weaves again.
 *
 * So the render thread repeats the last publish, unchanged, a few times after
 * the client went quiet. Unchanged means the same mask and the same generation:
 * a display processor that already acted on it has nothing left to do.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! A client that published this recently is not quiet; also the replay spacing.
#define COMP_WISH_REPLAY_INTERVAL_NS (50LL * 1000000LL)

/*!
 * Replays after each publish of the client. Two finish the mask that was
 * published last. A display processor still busy with an older generation needs
 * two more. The rest is margin for a slow readback.
 */
#define COMP_WISH_REPLAY_COUNT 10

/*!
 * Replay state of one client. Zero-initialised: nothing to replay.
 */
struct comp_wish_replay
{
	int64_t last_ns; //!< Last publish or replay.
	uint32_t left;   //!< Replays still owed.
};

/*!
 * The client published its wish and the display processor accepted it.
 */
static inline void
comp_wish_replay_arm(struct comp_wish_replay *r, int64_t now_ns)
{
	r->last_ns = now_ns;
	r->left = COMP_WISH_REPLAY_COUNT;
}

/*!
 * The wish was withdrawn, or the display processor refused a replay.
 */
static inline void
comp_wish_replay_disarm(struct comp_wish_replay *r)
{
	r->left = 0;
}

/*!
 * One render tick: send the standing mask again now? Takes one replay when true.
 *
 * @param r         Replay state.
 * @param standing  The mask still stands: published, not withdrawn, and the
 *                  display processor that got it was not told 2D since.
 * @param now_ns    Monotonic time.
 */
static inline bool
comp_wish_replay_take(struct comp_wish_replay *r, bool standing, int64_t now_ns)
{
	if (!standing) {
		r->left = 0;
		return false;
	}
	if (r->left == 0 || now_ns - r->last_ns < COMP_WISH_REPLAY_INTERVAL_NS) {
		return false;
	}
	r->left--;
	r->last_ns = now_ns;
	return true;
}

#ifdef __cplusplus
}
#endif
