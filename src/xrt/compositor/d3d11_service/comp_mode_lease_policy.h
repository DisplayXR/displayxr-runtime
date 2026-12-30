// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Whether a queued display-mode transition may still be applied, and
 *         when two queued ones are the same: pure, and therefore testable
 *         (browser-pvt#473).
 * @ingroup comp_d3d11_service
 *
 * A client's 2D / 3D request is checked against the panel lease on the client's
 * own thread, then queued, and applied by the render thread at the start of its
 * next pass. The lease can move in between: the client that held the panel
 * closes, its last "2D" is applied anyway, and the next holder's 3D follows one
 * pass later, about 20 ms of 2D under 3D content. When the next holder's 3D was
 * queued first, the late 2D even stays. So the lease is checked again here.
 *
 * Only transitions that needed the lease to be queued are checked. The runtime's
 * own (keys, the teardown failsafe, the re-armed wish of a new holder, a window
 * close) never needed it and are always applied.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum comp_mode_lease_verdict
{
	COMP_MODE_LEASE_APPLY = 0,
	//! A workspace controller took over: it owns the mode.
	COMP_MODE_LEASE_DROP_WORKSPACE,
	//! Another client holds the panel now.
	COMP_MODE_LEASE_DROP_MOVED,
	//! The requester left, and what is left on the panel wants 3D (or the
	//! request was itself a 3D one, which nobody would ever take back).
	COMP_MODE_LEASE_DROP_REQUESTER_GONE,
};

struct comp_mode_lease_state
{
	bool lease_required; //!< The transition was queued on the strength of the lease.
	bool workspace_mode; //!< A workspace controller owns the mode now.
	bool have_holder;    //!< Some client holds the panel now.
	bool requester_is_holder;
	bool requester_alive;   //!< The requester is not being torn down.
	bool survivor_wants_3d; //!< Only read when the requester is gone.
	bool want_3d;           //!< What the transition asks for.
};

/*!
 * Render thread, right before a queued transition is applied.
 *
 * With NO holder a live requester's transition is still applied. A present-owner
 * that leaves its 3D page stops presenting and asks for 2D at about the same
 * time; nobody else is on the panel, so refusing would leave it in 3D.
 *
 * A requester that is leaving may still be the holder, or has just left with no
 * holder behind it (unregistering clears the focus before the last pass). Its 2D
 * is right unless a presenting survivor wants 3D, the same rule as the teardown
 * failsafe (comp_failsafe_2d_policy.h).
 */
static inline enum comp_mode_lease_verdict
comp_mode_lease_check(const struct comp_mode_lease_state *s)
{
	if (!s->lease_required) {
		return COMP_MODE_LEASE_APPLY;
	}
	if (s->workspace_mode) {
		return COMP_MODE_LEASE_DROP_WORKSPACE;
	}
	if (s->have_holder && !s->requester_is_holder) {
		return COMP_MODE_LEASE_DROP_MOVED;
	}
	if (!s->requester_alive && (s->want_3d || s->survivor_wants_3d)) {
		return COMP_MODE_LEASE_DROP_REQUESTER_GONE;
	}
	return COMP_MODE_LEASE_APPLY;
}

//! What a queued transition does, and on whose behalf.
struct comp_mode_transition_key
{
	const void *requester; //!< Identity only.
	uint32_t target_idx;
	bool want_3d;
	bool skip_dp;
	bool lease_required;
};

enum comp_mode_merge
{
	COMP_MODE_MERGE_NONE = 0, //!< Queue the new one.
	COMP_MODE_MERGE_KEEP,     //!< The queued one covers it.
	//! The queued one covers it, but must no longer depend on the lease: the
	//! new one is the runtime's own and may not be lost with a dropped request.
	COMP_MODE_MERGE_KEEP_UNCONDITIONAL,
};

/*!
 * May @p next be merged into @p newest, the NEWEST queued transition?
 *
 * Only the newest one counts. Merging into an older one would move the new
 * request in front of whatever was queued in between: 3D, 2D, 3D would end 2D.
 */
static inline enum comp_mode_merge
comp_mode_transition_merge(const struct comp_mode_transition_key *newest, const struct comp_mode_transition_key *next)
{
	if (newest->target_idx != next->target_idx || newest->want_3d != next->want_3d ||
	    newest->skip_dp != next->skip_dp) {
		return COMP_MODE_MERGE_NONE;
	}
	if (!newest->lease_required) {
		return COMP_MODE_MERGE_KEEP;
	}
	if (!next->lease_required) {
		return COMP_MODE_MERGE_KEEP_UNCONDITIONAL;
	}
	return newest->requester == next->requester ? COMP_MODE_MERGE_KEEP : COMP_MODE_MERGE_NONE;
}

#ifdef __cplusplus
}
#endif
