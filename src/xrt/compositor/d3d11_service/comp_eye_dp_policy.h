// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which display processor answers an eye query, for one calling client
 *         — pure, and therefore testable.
 * @ingroup comp_d3d11_service
 *
 * The rule this header states is the whole of #625, and #1414 asks for it to be
 * pinned: an IPC client that CREATED a session but never began one — the
 * inline-3D weave client, which stays frame-loop-free on purpose so the service
 * never presents over its window — must still have its eyes resolved from ITS
 * OWN display processor.
 *
 * That DP exists: init_client_render_resources gives every client compositor one
 * at session-CREATE time, bound to the client's HWND, whether or not the client
 * ever renders. What does NOT exist for such a client is `sys->active_compositor`
 * — that pointer is only assigned inside the per-frame render path. Resolving
 * through it alone (the pre-#625 shape) made the eye query fail for a submit-less
 * client, which made ipc_try_get_sr_view_poses bail, which made the whole rig
 * locate fall back to device_get_view_poses: `rig_applied == IPC_VIEW_RIG_NONE`,
 * a static symmetric frustum, the rig and any zone rect silently ignored.
 *
 * The decision is stated here — free of D3D, of the 25k-line service unit, and of
 * any need for a device, a window or a panel — so `tests/tests_comp_eye_dp_policy.cpp`
 * can assert it on a host with no GPU. comp_d3d11_service.cpp CALLS it; it does
 * not restate it.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Where the eyes for one query come from.
 *
 * Deliberately a SOURCE, not a pointer: the pointers live in the service unit
 * (and two of them are only safe to read under a lock), so the policy names the
 * slot and the caller dereferences it.
 */
enum comp_eye_dp_source
{
	//! No DP at all — the caller falls back to its default eye pair.
	COMP_EYE_DP_NONE = 0,
	//! The one panel DP owned by the multi-compositor.
	COMP_EYE_DP_PANEL,
	//! The calling client's own DP. Correct whether or not the client renders.
	COMP_EYE_DP_CLIENT,
	//! Last resort: whichever compositor rendered most recently.
	COMP_EYE_DP_ACTIVE,
};

/*!
 * Everything the choice depends on, read from the service system + the caller's
 * compositor. Nothing here is a graphics type, so a test can state a situation
 * instead of building one.
 */
struct comp_eye_dp_state
{
	//! #1002: the D3D device is gone; every DP on it is dead.
	bool device_removed;
	//! workspace_mode || pipeline_always_on(): clients own no DP, the panel does.
	bool panel_dp_owns_clients;
	//! A multi-compositor exists (its DP pointer may still be NULL).
	bool have_multi_comp;
	//! The multi-compositor exists AND holds a DP.
	bool have_panel_dp;
	//! The caller passed a client compositor and that client holds its own DP.
	bool have_client_dp;
};

/*!
 * Resolve @p s to the slot that answers the eye query.
 *
 * @ref COMP_EYE_DP_ACTIVE means "consult the last-rendered compositor" — the
 * caller reads that pointer under `active_compositor_mutex` and gets NULL when
 * nothing has rendered yet. It is precisely the slot a submit-less client must
 * NOT be routed to.
 */
static inline enum comp_eye_dp_source
comp_eye_dp_select(const struct comp_eye_dp_state *s)
{
	if (s == 0 || s->device_removed) {
		return COMP_EYE_DP_NONE;
	}

	// Workspace mode / #964 pipeline: per-client compositors have no DP of
	// their own — the multi-compositor owns the one panel DP (D-4). Taken on
	// have_multi_comp, not have_panel_dp: under this mode the panel DP is the
	// only correct answer, so a momentarily NULL one is still that answer and
	// must not silently degrade into another client's DP.
	if (s->panel_dp_owns_clients && s->have_multi_comp) {
		return COMP_EYE_DP_PANEL;
	}

	// #625 / #1414: the caller's own DP, ahead of every fallback. This is the
	// branch a created-but-never-begun client takes, and the reason its rig
	// locate reports rig_applied != IPC_VIEW_RIG_NONE.
	if (s->have_client_dp) {
		return COMP_EYE_DP_CLIENT;
	}

	// Shared DP for a client that has none of its own (weave_submit's fallback).
	if (s->have_panel_dp) {
		return COMP_EYE_DP_PANEL;
	}

	return COMP_EYE_DP_ACTIVE;
}

/*!
 * Two display processors can answer while a workspace controller runs and a
 * weave present-owner's window holds the panel (the foreground override): the
 * shared panel DP, and the present-owner's own weave DP.
 *
 * The panel DP draws nothing then. A vendor may rest the eye tracking of a
 * weaver that shows no 3D; it then answers one point for both eyes. The page is
 * still woven in 3D, but both of its views are rendered from that one point:
 * flat, and no longer following the viewer (#3100). So the DP that weaves what
 * is on the panel is asked first.
 */
struct comp_eye_dp_answer
{
	bool valid;    //!< The DP answered with a usable pair.
	bool tracking; //!< ...and says that it follows a viewer.
};

/*!
 * Use the weaving present-owner's own DP, and not the panel DP?
 *
 * The own DP wins whenever it follows a viewer, and also when neither does: its
 * pair is the one the weave uses. It loses while it cannot answer (its weaver is
 * still being created, it is in 2D), and while only the panel DP follows a
 * viewer (its own weaver rested because the page was flat for long).
 *
 * @param own    The weaving present-owner's DP; all false when there is none.
 * @param panel  The shared panel DP; all false when there is none.
 */
static inline bool
comp_eye_dp_use_own(struct comp_eye_dp_answer own, struct comp_eye_dp_answer panel)
{
	if (!own.valid) {
		return false;
	}
	if (own.tracking) {
		return true;
	}
	return !(panel.valid && panel.tracking);
}

/*!
 * How long the own DP's last answer may stand in for a new one. Far above the
 * time a weave submit holds the DP's lock, far below what a viewer notices.
 */
#define COMP_EYE_DP_REUSE_NS (100LL * 1000000LL)

/*!
 * The own DP cannot be asked right now, because its client's thread holds its
 * lock (it does so for a moment in every weave submit). Repeat its last answer?
 * If not, the panel DP answers, which may be the one that rests: one flat frame.
 *
 * @param same_holder  The last answer came from the client that holds the
 *                     override now, and was used.
 * @param answered_ns  When.
 */
static inline bool
comp_eye_dp_reuse_own(bool same_holder, int64_t answered_ns, int64_t now_ns)
{
	return same_holder && now_ns >= answered_ns && now_ns - answered_ns <= COMP_EYE_DP_REUSE_NS;
}

#ifdef __cplusplus
}
#endif
