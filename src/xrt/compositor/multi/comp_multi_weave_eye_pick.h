// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067), desktop-Linux engine: whose display
 *         processor answers a locate for one window object.
 * @ingroup comp_multi
 *
 * The session that locates views need not be the one that weaves: an app may
 * submit its windows from one session and locate for the same OS windows from
 * another. The second session's window objects are never submitted, so they
 * have no display processor that follows a viewer, and their views would be
 * framed for the nominal viewer for good.
 *
 * The decision is the Windows D3D11 service's, unchanged:
 * comp_weave_eye_cross_pick (d3d11_service/comp_weave_windows.h, a header
 * without graphics or window-system code). This file only says what the
 * desktop-Linux engine knows of a window object and turns it into that
 * function's candidates. Host-tested in
 * `tests/tests_comp_multi_weave_eye_pick.cpp`.
 */

#pragma once

#include "xrt/xrt_display_metrics.h"

#include "d3d11_service/comp_weave_windows.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! As many window objects as one screen's mask holds entries for.
#define COMP_MULTI_WEAVE_EYE_MAX_FACTS 64

//! What the engine knows of one window object that has submitted, of any session.
struct comp_multi_weave_eye_fact
{
	uint64_t order;  //!< Creation order across the service; never 0, never reused.
	uint64_t handle; //!< The window handle of its create (XID, or the app's token); 0 = none.
	bool own;        //!< It is a window of the session that asks.
	//! Its last submit was woven (so its display processor exists and is
	//! asked to follow the viewer). Hidden, off the screen, held in 2D, not
	//! ready or empty = false.
	bool woven;
};

//! Who answers (@ref comp_multi_weave_eye_pick).
struct comp_multi_weave_eye_answer
{
	enum comp_weave_eye_from from;
	//! For SAME_WINDOW and SCREEN: index into the facts, and that window's
	//! order (what to pass as @p current_order next time). Else -1 and 0.
	int32_t index;
	uint64_t order;
};

/*!
 * Whose display processor answers a locate for a window object with handle
 * @p asked_handle.
 *
 * Every window object this engine weaves is on the session screen (one that is
 * wholly on another screen is FLAT_NO_SCREEN and so not woven), so every woven
 * candidate is "on the session screen". A handle is matched by value: on
 * native Wayland it is a token the app chose, so two apps may by chance use
 * the same one; the answer is then another display processor of the same
 * screen, which has one viewer.
 *
 * @param current_order The order of the window that answered last time for
 *                      this asker; 0 = none. The answer stays with it while it
 *                      still qualifies (comp_weave_eye_cross_pick).
 */
static inline struct comp_multi_weave_eye_answer
comp_multi_weave_eye_pick(const struct comp_multi_weave_eye_fact *facts,
                          uint32_t count,
                          uint64_t asked_handle,
                          uint64_t current_order)
{
	struct comp_weave_eye_cand cands[COMP_MULTI_WEAVE_EYE_MAX_FACTS];
	if (count > COMP_MULTI_WEAVE_EYE_MAX_FACTS) {
		count = COMP_MULTI_WEAVE_EYE_MAX_FACTS;
	}
	int32_t current = -1;
	for (uint32_t i = 0; i < count; i++) {
		const struct comp_multi_weave_eye_fact *f = &facts[i];
		struct comp_weave_eye_cand *c = &cands[i];
		c->live = f->order != 0;
		c->dp_ready = f->woven; // a window that wove has its display processor
		c->woven = f->woven;
		c->own = f->own;
		c->same_window = !f->own && asked_handle != 0 && f->handle == asked_handle;
		c->session_screen = true;
		c->born = f->order;
		if (current_order != 0 && f->order == current_order) {
			current = (int32_t)i;
		}
	}
	const struct comp_weave_eye_cross pick = comp_weave_eye_cross_pick(cands, count, current);
	struct comp_multi_weave_eye_answer a = {pick.from, -1, 0};
	if (pick.index >= 0 && (uint32_t)pick.index < count &&
	    (pick.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW || pick.from == COMP_WEAVE_EYE_FROM_SCREEN)) {
		a.index = pick.index;
		a.order = facts[pick.index].order;
	}
	return a;
}

#ifdef __cplusplus
}
#endif
