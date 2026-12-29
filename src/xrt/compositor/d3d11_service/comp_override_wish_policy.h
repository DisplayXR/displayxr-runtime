// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Who may publish a per-region 3D wish from the weave path, and when a
 *         published one has to be taken back: pure, and therefore testable.
 * @ingroup comp_d3d11_service
 *
 * A weave present-owner (XR_DXR_weave) weaves on a display processor of its own
 * and asks for the lens through the wish it publishes with each submit
 * (service_weave_publish_wish in comp_d3d11_service.cpp). Two rules decide that
 * channel, and both are stated here so tests/tests_comp_override_wish_policy.cpp
 * can assert them without a device, a window or a panel. The service unit CALLS
 * them; it does not restate them.
 *
 * 1. Publish. With no workspace controller the focused client may publish
 *    (#961). With a controller attached the controller owns the panel
 *    (ADR-027), with ONE exception: the client that holds the foreground
 *    override (#964 Phase A: its own window is the foreground window, so the
 *    render thread shows it instead of the workspace). Its weave is what is on
 *    the panel, so its display processor has to be asked for 3D. Before #3100
 *    this was refused for every client under a controller, the override client
 *    included, so its display processor never got a first 3D request.
 *
 *    Under a controller the wish may only go to the client's OWN display
 *    processor. The shared panel display processor is the controller's; a
 *    client with no display processor of its own stays blocked.
 *
 * 2. Ask whole. A display processor that takes no per-region wish, or rejected
 *    one, is asked for 3D whole instead. Without a controller another path does
 *    that; under one it is off, so the override client asks here, once per
 *    override.
 *
 * 3. Withdraw. A 3D request (a wish, or a whole-panel one) that stands while a controller is attached and its client
 *    does not hold the override must be taken back, on the display processor
 *    that received it. That covers the override ending, the override moving to
 *    another client, and a controller starting while a wish from before it is
 *    still standing. Otherwise the client keeps voting for 3D against the
 *    workspace.
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Everything the publish decision depends on, for one client and one submit.
 */
struct comp_override_wish_state
{
	//! A workspace controller is attached (`sys->workspace_mode`).
	bool workspace_mode;
	//! This client holds the controller's foreground override right now.
	//! Only meaningful with @ref workspace_mode.
	bool holds_override;
	//! Default policy: this client is the focused presenting client.
	//! Only meaningful without @ref workspace_mode.
	bool focused;
	//! A display processor was resolved for this publish.
	bool have_dp;
	//! That display processor is the client's own, not the shared panel one.
	bool dp_is_own;
};

/*!
 * May this client publish its wish with this submit?
 */
static inline bool
comp_override_wish_may_publish(const struct comp_override_wish_state *s)
{
	if (s == 0 || !s->have_dp) {
		return false;
	}
	if (s->workspace_mode) {
		// The controller owns the panel. Only the override client may ask,
		// and only on its own display processor.
		return s->holds_override && s->dp_is_own;
	}
	// #961: without a controller the focused client holds the panel.
	return s->focused;
}

/*!
 * This client may publish, but its display processor takes no per-region wish.
 * Must it be asked for 3D whole, now?
 *
 * @param s      Same state as for @ref comp_override_wish_may_publish.
 * @param asked  That display processor was already asked for 3D for this client,
 *               and not told 2D since.
 */
static inline bool
comp_override_wish_must_ask_whole_panel(const struct comp_override_wish_state *s, bool asked)
{
	return comp_override_wish_may_publish(s) && s->workspace_mode && !asked;
}

/*!
 * Must the 3D request this client made from the weave path be withdrawn now?
 *
 * Only ever true under a controller: without one the default policy keeps its
 * existing behaviour, which this rule does not touch.
 *
 * @param asked_3d        A display processor was asked for 3D for this client and
 *                        not told 2D since. NOT "a mask is published": the
 *                        whole-panel fallbacks ask without one.
 * @param workspace_mode  A workspace controller is attached.
 * @param holds_override  This client holds the foreground override right now.
 */
static inline bool
comp_override_wish_must_withdraw(bool asked_3d, bool workspace_mode, bool holds_override)
{
	return asked_3d && workspace_mode && !holds_override;
}

#ifdef __cplusplus
}
#endif
