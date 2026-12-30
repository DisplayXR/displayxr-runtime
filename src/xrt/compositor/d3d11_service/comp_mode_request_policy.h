// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  When the render thread replays a display mode request that was denied
 *         NOT_FOCUSED. A pure function, so ctest can pin the rule without a
 *         service, a client or a panel.
 * @ingroup comp_d3d11_service
 *
 * Outside a workspace only the focused client may change the panel's mode (the
 * panel lease, #961). The render thread decides the focus in the slot table,
 * which is the one authority (D-5). The lease check on a client's own thread
 * reads `state_focused`, which the IPC layer copies from the slot table on its
 * own loop, some tens of milliseconds later.
 *
 * A request made in that gap was denied and lost: the focus re-arm
 * (pipeline_rearm_focus_wish) had already run, before the client had a wish to
 * replay. Measured on a fresh browser start: focus decided, the page's hardware
 * 3D request denied 2 ms later, `state_focused` true 49 ms after that. The
 * panel display processor was never asked, and its eye tracking stayed off
 * until something unrelated asked for 3D, 71 s later.
 *
 * The denial sets a flag on the client. On its next tick the render thread
 * replays the client's standing wish when its own slot table says that this
 * client holds the panel. A client that really was not focused keeps the flag;
 * the focus re-arm replays its wish when it gets the panel, and clears it.
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Replay this client's standing wish now, on the render thread?
 *
 * @param denied_not_focused  A request of this client was denied NOT_FOCUSED,
 *                            and no request of it was applied since.
 * @param workspace_mode      A workspace controller owns the panel's mode.
 * @param slot_focused        The slot table says this client holds the panel.
 * @param wish_content_mode   Its standing content mode wish, < 0 for none.
 * @param wish_hw_3d          Its standing hardware wish: 1 3D, 0 2D, < 0 none.
 */
static inline bool
comp_mode_denied_request_replay(
    bool denied_not_focused, bool workspace_mode, bool slot_focused, int wish_content_mode, int wish_hw_3d)
{
	if (!denied_not_focused || workspace_mode || !slot_focused) {
		return false;
	}
	return wish_content_mode >= 0 || wish_hw_3d >= 0;
}

/*!
 * Drop the flag without a replay? True when the client holds the panel and has
 * no wish left: nothing can be replayed for it, now or later. While the client
 * does not hold the panel, or a controller runs, the flag stays for the focus
 * re-arm.
 */
static inline bool
comp_mode_denied_request_forget(
    bool denied_not_focused, bool workspace_mode, bool slot_focused, int wish_content_mode, int wish_hw_3d)
{
	return denied_not_focused && !workspace_mode && slot_focused && wish_content_mode < 0 && wish_hw_3d < 0;
}

#ifdef __cplusplus
}
#endif
