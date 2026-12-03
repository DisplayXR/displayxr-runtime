// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The per-session HARDWARE 2D/3D wish across a session end -> begin
 *         bounce: when it is recorded and what the per-session display
 *         processor is told when the session's render path comes back.
 *
 * multi_compositor_request_display_mode() records a client's hardware wish in
 * mc->hardware_display_3d and tells the session's display processor. The
 * render path (session_render) is torn down at xrEndSession and rebuilt
 * lazily by the render worker after xrBeginSession, but on Android the vendor
 * DP itself is CACHED across that bounce (#528) and keeps whatever it was told
 * last.
 *
 * The bounce that broke: an app is paused (a dialog over it, a permission
 * prompt), so it ends its session. xrEndSession asks for 2D, which lands while
 * the render path still exists: the wish becomes 2D and the cached DP goes 2D.
 * xrBeginSession then asks for 3D, but that request arrives BEFORE the render
 * worker rebuilt the render path, and the old gate returned without recording
 * it. The rebuild then re-applied the stale 2D wish ("deferred 2D request") to
 * the cached DP, and nothing ever asked for 3D again: the app ran flat with a
 * 3D mode active.
 *
 * The rule, behind the DXR_MULTI_MODE_WISH_KEEP kill switch (default on):
 *  - a request that arrives while the render path is down is still recorded
 *    as the standing wish (it is applied when the render path comes back);
 *  - when the render path comes back with a REUSED (cached) DP, the DP is told
 *    the standing wish either way, because it may still hold the other one.
 *    A FRESH DP starts in 3D, so it is told only a 2D wish (unchanged).
 *
 * Pure; host-tested by tests/tests_comp_multi_mode_wish.cpp.
 *
 * @ingroup comp_multi
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * A hardware request arrived while the session's render path is not
 * initialised. Returns whether it is recorded as the standing wish.
 * @p keep_wish is the kill switch (false = the old behaviour: dropped).
 */
static inline bool
comp_multi_mode_wish_record_while_down(bool keep_wish)
{
	return keep_wish;
}

/*!
 * The render path was just (re)initialised with a display processor.
 * Returns whether the DP must be told a mode now; *out_enable_3d says which.
 *
 * @param dp_reused  The DP was reused from an earlier session (#528 cache),
 *                   so it may still hold a mode from before.
 * @param wish_3d    The standing wish (mc->hardware_display_3d).
 * @param keep_wish  The kill switch (false = the old rule: only a 2D wish).
 */
static inline bool
comp_multi_mode_wish_apply_at_init(bool dp_reused, bool wish_3d, bool keep_wish, bool *out_enable_3d)
{
	*out_enable_3d = wish_3d;
	if (!wish_3d) {
		return true; // a fresh DP starts in 3D; a reused one may too
	}
	return keep_wish && dp_reused;
}

#ifdef __cplusplus
}
#endif
