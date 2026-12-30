// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067), desktop-Linux engine: before a window
 *         object's submit, is it woven, or which flat state does it report.
 * @ingroup aux_util
 *
 * Pure, host-tested in `tests/tests_aux_weave_screen_mask.cpp` next to the
 * screen mask it goes with (@ref u_weave_screen_mask.h). The Windows D3D11
 * service decides the same question with its own facts
 * (comp_weave_window_decide in comp_weave_windows.h); the state values are the
 * shared ones of xrt_display_metrics.h.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "xrt/xrt_display_metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 *
 * A window object's submit: woven, or which flat state (desktop-Linux engine).
 *
 */

/*!
 * Is the display held in 2D by the runtime's own policy (ADR-067 R3,
 * XR_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D_DXR)? Each input is one way the choice
 * arrives; never the display processor's read-back of the panel.
 *
 * @param user_key_2d     the user's 2D/3D key last switched the display to 2D.
 * @param controller_wish a workspace controller's hardware request: 1 = 3D,
 *                        0 = 2D, -1 = none (no controller, or it asked nothing).
 *
 * A display that is merely in 2D (nobody declared a 3D area yet, or a display
 * processor keeps its lens off for a reason of its own) is NOT held.
 */
static inline bool
u_weave_display_held_2d(bool user_key_2d, int controller_wish)
{
	return user_key_2d || controller_wish == 0;
}

/*!
 * Before a window object's submit: XRT_WEAVE_WINDOW_STATE_NONE = go on and
 * weave; else the flat state to report (the window's areas then leave the
 * screen's mask, except for NOT_READY, which was never in it). The more lasting
 * reason wins: on no screen, hidden, display held in 2D, not ready.
 */
static inline enum xrt_weave_window_state_kind
u_weave_window_gate(bool no_screen, bool hidden, bool display_2d, bool not_ready)
{
	if (no_screen) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN;
	}
	if (hidden) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN;
	}
	if (display_2d) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D;
	}
	if (not_ready) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY;
	}
	return XRT_WEAVE_WINDOW_STATE_NONE;
}

/*
 *
 * What the panel does, told to a window-object session (desktop-Linux engine).
 *
 */

//! How far apart two reads of the panel's state must be to confirm a change.
#define U_WEAVE_HW_CONFIRM_NS (250 * 1000 * 1000LL)

/*!
 * One read of the display processor's "is the panel 3D now": is it a change
 * to tell the session? Only when two reads in a row, at least @p confirm_ns
 * apart, agree on a state other than the one the session was last told.
 *
 * A session starts assumed 3D. At bring-up a lens can read off for a moment
 * before the display processor brings it up (its weaver turns it on a few
 * frames later), which used to send a 3D -> 2D -> 3D pair. A panel that really
 * is 2D (a person chose 2D) reads 2D twice and is told a quarter of a second
 * later. Never a silent baseline: the first read is a candidate like any other.
 *
 * @param told       what the session was last told: 0 = nothing (assumed 3D),
 *                   1 = 2D, 2 = 3D.
 * @param pending    in/out: the candidate (0 = none, 1 = 2D, 2 = 3D).
 * @param pending_ns in/out: when the candidate was first read.
 * @return true = tell the session @p read_3d now.
 */
static inline bool
u_weave_hw_confirm(
    uint8_t told, uint8_t *pending, int64_t *pending_ns, bool read_3d, int64_t now_ns, int64_t confirm_ns)
{
	const uint8_t before = told == 0 ? 2 : told;
	const uint8_t now = read_3d ? 2 : 1;
	if (now == before) {
		*pending = 0; // back to what the session knows: nothing to tell
		return false;
	}
	if (*pending != now) {
		*pending = now; // a new candidate: wait for the next read
		*pending_ns = now_ns;
		return false;
	}
	if (now_ns - *pending_ns < confirm_ns) {
		return false; // the same candidate, read again too soon to count
	}
	*pending = 0;
	return true;
}

//! How long after a change of the screen's mask the panel is still read when
//! the client submits nothing more (a lens can take a few hundred ms to follow).
#define U_WEAVE_HW_FOLLOW_NS (2000 * 1000 * 1000LL)

/*!
 * When to read the panel's state next on the engine's own, without a submit
 * (#3194: a window that goes 2D submits empty once and then rests, so no
 * submit would ever take the read that confirms the change).
 *
 * Reads stay @p confirm_ns apart, the spacing u_weave_hw_confirm counts on. A
 * pending candidate is always followed until a read confirms or drops it; with
 * none pending, reads go on while they fall before @p follow_until_ns (set
 * when the mask's "any" changed: the read taken at once can still see the old
 * state of a lens that has not switched yet).
 *
 * @param pending         the candidate (0 = none, 1 = 2D, 2 = 3D).
 * @param pending_ns      when the candidate was first read.
 * @param last_read_ns    when the panel was last read (0 = never).
 * @param follow_until_ns the end of the follow window (0 = none).
 * @param confirm_ns      the spacing between two reads.
 * @return the monotonic time of the next read, or 0 = no read is needed.
 */
static inline int64_t
u_weave_hw_followup_due(
    uint8_t pending, int64_t pending_ns, int64_t last_read_ns, int64_t follow_until_ns, int64_t confirm_ns)
{
	if (last_read_ns == 0) {
		return 0; // no read yet: the first one comes with a submit
	}
	const int64_t next = last_read_ns + confirm_ns;
	if (pending != 0) {
		const int64_t confirm_at = pending_ns + confirm_ns;
		return next > confirm_at ? next : confirm_at;
	}
	return next <= follow_until_ns ? next : 0;
}

#ifdef __cplusplus
}
#endif
