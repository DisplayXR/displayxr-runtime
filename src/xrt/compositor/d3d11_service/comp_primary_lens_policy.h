// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A window on another 3D screen than the primary, in the D3D11 service:
 *         when the primary screen's display processors must ask for 2D, and
 *         which screen weaves the window. Pure, and therefore testable (#3134).
 * @ingroup comp_d3d11_service
 *
 * The service's panel display processor, and the own weave display processor of a
 * client-presents session or a weave present-owner (#2579), belong to the PRIMARY
 * screen. When the presenter's
 * window moves to another 3D screen, the segment manager's display processor of
 * that screen weaves it and drives that screen's lens. The primary's must then
 * stop asking for 3D, or the primary screen shows the desktop through its lens.
 */

#pragma once

#include "xrt/xrt_display_metrics.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * How much more of the window another screen must hold, in percent of the
 * window's on-screen area, before the window counts as woven there: the segment
 * manager's hand-off margin (COMP_SEGMENTS_DEFAULT_HANDOFF_MARGIN_PCT).
 */
#define COMP_PRIMARY_LENS_MARGIN_PCT 20u

//! The presenter, for one render tick.
struct comp_primary_lens_state
{
	//! It shows an app-owned window (APP_HWND, CLIENT_TEXTURE or a present-owner,
	//! SELF). False: there is no presenter, or its window never leaves the
	//! primary screen.
	bool shows_app_window;
	//! Its window is woven per screen (segments enabled, the manager built).
	bool has_segments;
	//! The window is on the primary screen, or left it less than the dwell ago
	//! (comp_d3d11_segments_primary_covered).
	bool primary_covered;
};

/*!
 * Must the display processors that weave the primary screen ask for 2D, and get
 * no zone wish, whatever the session's mode? Only when the window is known to be
 * elsewhere: without a segment table nothing else can weave it.
 */
static inline bool
comp_primary_lens_must_stay_2d(const struct comp_primary_lens_state *s)
{
	return s != 0 && s->shows_app_window && s->has_segments && !s->primary_covered;
}

/*!
 * The screen that weaves most of the window, for the one log line per change: a
 * screen id, or 0 for the primary (also for an empty table, a window woven by
 * the session's own display processor alone). @p current is the last answer; it
 * stands until another screen holds more by the margin, so a window dragged
 * along a seam does not alternate.
 */
static inline uint64_t
comp_primary_lens_weave_screen(const struct xrt_segment_metrics *m, uint64_t current)
{
	if (m == 0 || m->count == 0) {
		return 0;
	}
	uint64_t total = 0, best_area = 0, current_area = 0, best = 0;
	for (uint32_t i = 0; i < m->count && i < XRT_MAX_SEGMENTS; i++) {
		const struct xrt_segment_metric *s = &m->seg[i];
		if (s->window_rect.extent.w <= 0 || s->window_rect.extent.h <= 0) {
			continue;
		}
		const uint64_t area = (uint64_t)s->window_rect.extent.w * (uint64_t)s->window_rect.extent.h;
		const uint64_t id = s->is_primary ? 0 : s->screen_id;
		total += area;
		if (id == current) {
			current_area = area;
		}
		if (area > best_area) {
			best_area = area;
			best = id;
		}
	}
	if (total == 0 || best == current) {
		return current;
	}
	const bool clear = (best_area - current_area) * 100u >= total * COMP_PRIMARY_LENS_MARGIN_PCT;
	return clear ? best : current;
}

#ifdef __cplusplus
}
#endif
