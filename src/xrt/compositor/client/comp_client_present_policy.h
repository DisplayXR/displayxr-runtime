// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Client-presents sessions and a window that changes size: when to ask
 *         the service for a new output, and which output a fence value is in.
 *         Pure, and therefore testable (#3134).
 * @ingroup comp_client
 *
 * The service weaves into a ring of texture slices it created at the window's
 * size; the client copies a finished slice to its swap chain. A woven picture
 * must never be scaled, so a window of another size needs another ring. The
 * fence is NOT replaced: its values keep counting, and the service names the
 * first value woven into the new ring. That one number is the whole handshake.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! At most one new ring per this long, so a resize drag does not allocate per frame.
#define COMP_CLIENT_PRESENT_FOLLOW_INTERVAL_NS (33LL * 1000 * 1000)

//! How long to wait after the service had no new ring to give (or failed).
#define COMP_CLIENT_PRESENT_FOLLOW_BACKOFF_NS (1000LL * 1000 * 1000)

/*!
 * Ask the service to follow the window now? Not for an empty client area (a
 * minimised window keeps its ring), and not while a new ring is still waiting
 * for its first woven frame: with one ring in flight at a time, every fence
 * value belongs to exactly one of two known rings.
 */
static inline bool
comp_client_present_should_follow(uint32_t window_w,
                                  uint32_t window_h,
                                  uint32_t ring_w,
                                  uint32_t ring_h,
                                  bool ring_pending,
                                  int64_t now_ns,
                                  int64_t not_before_ns)
{
	if (window_w == 0 || window_h == 0 || ring_pending || now_ns < not_before_ns) {
		return false;
	}
	return window_w != ring_w || window_h != ring_h;
}

//! Where the newest finished frame is.
enum comp_client_present_source
{
	COMP_CLIENT_PRESENT_NOTHING_NEW, //!< Keep what is on screen.
	COMP_CLIENT_PRESENT_CURRENT,     //!< In the ring being presented.
	COMP_CLIENT_PRESENT_PENDING,     //!< In the new ring: switch to it, then present.
};

/*!
 * @param completed           The fence's completed value.
 * @param presented           The last value put on screen.
 * @param current_end_value   The first value that is NOT in the current ring
 *                            any more, 0 = none. Set as soon as the service
 *                            replaced the ring, also when the new one could not
 *                            be imported: its slices are old frames then.
 * @param pending_first_value The first value woven into the imported new ring,
 *                            0 = no new ring.
 */
static inline enum comp_client_present_source
comp_client_present_pick(uint64_t completed,
                         uint64_t presented,
                         uint64_t current_end_value,
                         uint64_t pending_first_value)
{
	if (completed <= presented) {
		return COMP_CLIENT_PRESENT_NOTHING_NEW;
	}
	if (pending_first_value != 0 && completed >= pending_first_value) {
		return COMP_CLIENT_PRESENT_PENDING;
	}
	if (current_end_value != 0 && completed >= current_end_value) {
		return COMP_CLIENT_PRESENT_NOTHING_NEW;
	}
	return COMP_CLIENT_PRESENT_CURRENT;
}

#ifdef __cplusplus
}
#endif
