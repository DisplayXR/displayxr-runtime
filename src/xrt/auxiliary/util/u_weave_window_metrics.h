// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A weave window's metrics against the session screen (XR_DXR_weave
 *         v27, ADR-067 section 6.4): pure arithmetic, header-only.
 *
 * One window object's client area, as its app reported it, expressed for the
 * view framing: size in pixels and metres, and the offset of its centre from
 * the centre of the SESSION screen, whichever screen the window is on. The
 * same arithmetic the desktop-Linux branch of
 * multi_compositor_get_window_metrics does for a session's one window.
 *
 * @ingroup aux_util
 */

#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_display_metrics.h"

#include "util/u_canvas.h"

#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Is the panel held rotated by a quarter turn from its native orientation, for
 * a window rect the app reported in the CURRENT orientation (Android)?
 *
 * The platform's own answer decides when there is one (@p live_w x @p live_h:
 * the panel's extent as the platform reports it now; 0 = unknown). Only its
 * orientation is used, never its size. A window rect alone cannot tell: half
 * of a split screen fits inside both orientations. Without the platform's
 * answer the rect is the only evidence, so the orientation it hangs off the
 * least wins, and a tie keeps the native one.
 */
static inline bool
u_weave_panel_is_turned(uint32_t native_w,
                        uint32_t native_h,
                        uint32_t live_w,
                        uint32_t live_h,
                        int32_t win_x,
                        int32_t win_y,
                        uint32_t win_w,
                        uint32_t win_h)
{
	if (native_w == 0 || native_h == 0 || native_w == native_h) {
		return false;
	}
	if (live_w > 0 && live_h > 0 && live_w != live_h) {
		return (live_w > live_h) != (native_w > native_h);
	}
	const int64_t right = (int64_t)win_x + (int64_t)win_w;
	const int64_t bottom = (int64_t)win_y + (int64_t)win_h;
	const int64_t over_native = u_canvas_overhang(right, native_w) + u_canvas_overhang(bottom, native_h);
	const int64_t over_turned = u_canvas_overhang(right, native_h) + u_canvas_overhang(bottom, native_w);
	return over_turned < over_native;
}

struct u_weave_window_metrics_in
{
	//! The window's client area, in the space the app reports geometry in
	//! (desktop-absolute px on desktop Linux).
	int32_t win_x, win_y;
	uint32_t win_w, win_h;
	//! The session screen in that same space, and its physical size.
	int32_t screen_left, screen_top;
	uint32_t screen_w, screen_h;
	float screen_w_m, screen_h_m;
};

/*!
 * Fill @p out. valid = the window has a size. A screen of unknown pixel or
 * physical size leaves the metres zero and reports pixels only (the caller
 * then frames for the whole display), as the session-wide path does. A
 * desktop screen is not held rotated, so nothing is transposed: a window
 * larger than the screen spills off it.
 */
static inline void
u_weave_window_metrics(const struct u_weave_window_metrics_in *in, struct xrt_window_metrics *out)
{
	memset(out, 0, sizeof(*out));
	out->window_orientation.w = 1.0f;
	if (in->win_w == 0 || in->win_h == 0) {
		return;
	}
	out->window_pixel_width = in->win_w;
	out->window_pixel_height = in->win_h;
	out->window_screen_left = in->win_x;
	out->window_screen_top = in->win_y;
	out->display_pixel_width = in->screen_w;
	out->display_pixel_height = in->screen_h;
	out->display_width_m = in->screen_w_m;
	out->display_height_m = in->screen_h_m;
	out->display_screen_left = in->screen_left;
	out->display_screen_top = in->screen_top;

	// Square pixels: one pitch from the width.
	const float pitch = (in->screen_w > 0 && in->screen_w_m > 0.0f) ? in->screen_w_m / (float)in->screen_w : 0.0f;
	if (pitch > 0.0f && in->screen_h > 0) {
		out->window_width_m = (float)in->win_w * pitch;
		out->window_height_m = (float)in->win_h * pitch;
		const float cx = (float)(in->win_x - in->screen_left) + (float)in->win_w * 0.5f;
		const float cy = (float)(in->win_y - in->screen_top) + (float)in->win_h * 0.5f;
		// +x right in both frames; y negated: screen px are y-down, eye space y-up.
		out->window_center_offset_x_m = (cx - (float)in->screen_w * 0.5f) * pitch;
		out->window_center_offset_y_m = -((cy - (float)in->screen_h * 0.5f) * pitch);
	}
	out->valid = true;
}

#ifdef __cplusplus
}
#endif
