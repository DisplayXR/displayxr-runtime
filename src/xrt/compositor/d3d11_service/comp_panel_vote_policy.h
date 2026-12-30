// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  When the shared panel display processor has to stop asking for 3D
 *         because the client on the panel is flat: pure, and therefore testable
 *         (#3105).
 * @ingroup comp_d3d11_service
 *
 * A weave present-owner (XR_DXR_weave) weaves on a display processor of its own
 * and switches the lens through the 3D wish it publishes there. The shared panel
 * display processor stays alive next to it and still carries the last whole-panel
 * request, normally 3D. A vendor may keep the lens on while ANY live display
 * processor asks for 3D, so an empty wish alone does not turn the panel 2D: the
 * page is flat, its own display processor says 2D, and the text is still seen
 * through the lens.
 *
 * So while the client on the panel is known to be flat, the panel display
 * processor asks for 2D. "Known" is strict: a client that weaves 3D, or that
 * might, keeps the panel request exactly as it was.
 */

#pragma once

#include "xrt/xrt_defines.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * A present-owner without a standing wish is quiet once it has not submitted for
 * this long. Far above a frame, so a slow page does not count as quiet.
 */
#define COMP_PANEL_VOTE_QUIET_NS (500LL * 1000000LL)

/*!
 * The client whose content is on the panel, for one render tick.
 */
struct comp_panel_vote_state
{
	//! It is a weave present-owner with a live display processor of its own.
	bool has_own_dp;
	//! That display processor takes a per-region wish and did not reject one.
	//! If not, the panel request is what turns the lens on for this client.
	bool own_dp_takes_wish;
	//! Its wish stands at its own display processor.
	bool wish_standing;
	//! The standing wish certainly asks for no 3D (@ref comp_panel_vote_wish_is_flat).
	bool wish_flat;
	//! Its last weave submit, 0 = never. With window objects: the latest of its
	//! windows, closed ones included.
	int64_t last_submit_ns;
	//! It weaves window objects (XR_DXR_weave v27), each on a display processor of
	//! its own. It never weaves on the panel's, so having none of its own now means
	//! that they were given back (weave-idle), that its last window was closed, or
	//! that the next is being made.
	bool window_objects;
};

/*!
 * Does this wish certainly ask for no 3D: is every 3D rect inside one flat rect?
 *
 * Sufficient, not necessary. A 3D rect covered only by several flat rects together
 * returns false, and the panel request then stays as it was.
 */
static inline bool
comp_panel_vote_wish_is_flat(const struct xrt_rect *rects,
                             uint32_t rect_count,
                             const struct xrt_rect *flat_rects,
                             uint32_t flat_rect_count)
{
	for (uint32_t i = 0; i < rect_count; i++) {
		const struct xrt_rect *r = &rects[i];
		if (r->extent.w <= 0 || r->extent.h <= 0) {
			continue;
		}
		bool covered = false;
		for (uint32_t j = 0; j < flat_rect_count && !covered; j++) {
			const struct xrt_rect *f = &flat_rects[j];
			covered = f->offset.w <= r->offset.w && f->offset.h <= r->offset.h &&
			          (int64_t)f->offset.w + f->extent.w >= (int64_t)r->offset.w + r->extent.w &&
			          (int64_t)f->offset.h + f->extent.h >= (int64_t)r->offset.h + r->extent.h;
		}
		if (!covered) {
			return false;
		}
	}
	return true;
}

/*!
 * Must the panel display processor ask for 2D now, whatever the session's mode?
 *
 * @param s       The client on the panel, or NULL: none, or a workspace is composed.
 * @param now_ns  Monotonic time.
 */
static inline bool
comp_panel_vote_must_yield(const struct comp_panel_vote_state *s, int64_t now_ns)
{
	if (s == 0) {
		return false;
	}
	if (!s->has_own_dp) {
		// A window's own display processor is given back a moment before the
		// panel's. Asking for 3D in between switches the lens on over a flat page.
		if (!s->window_objects || s->wish_standing) {
			return false;
		}
	} else if (!s->own_dp_takes_wish) {
		return false;
	} else if (s->wish_standing) {
		return s->wish_flat;
	}
	// No wish: it lost the panel and got it back while its page is flat, so it
	// has nothing to submit. One that still submits is about to publish.
	return s->last_submit_ns != 0 && now_ns - s->last_submit_ns >= COMP_PANEL_VOTE_QUIET_NS;
}

#ifdef __cplusplus
}
#endif
