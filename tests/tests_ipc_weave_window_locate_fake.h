// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A scripted weave engine under the service's real IPC handler, for
 *         tests_ipc_weave_window_locate.
 */
#pragma once

#include "xrt/xrt_results.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Metres per pixel of the session's panel, 2560 x 1440 px.
#define WL_PITCH 0.0002f
#define WL_PANEL_W 2560
#define WL_PANEL_H 1440
//! The second screen, 1920 x 1080 px, 0.4 m wide.
#define WL_SECOND_ID 2
#define WL_SECOND_W 1920
#define WL_SECOND_PITCH (0.4f / 1920.0f)
//! Where the fake display processors see the viewer: left and right eye x, and z.
#define WL_EYE_L 0.07f
#define WL_EYE_R 0.13f
#define WL_EYE_Z 0.5f
#define WL_SECOND_EYE 0.03f
#define WL_SECOND_EYE_Z 0.7f
#define WL_NOMINAL_Z 0.6f

struct wl_window
{
	bool used;
	uint64_t token; //!< As created: an HWND, XID or Wayland token.
	int32_t x, y;   //!< Panel pixels.
	uint32_t w, h;  //!< 0 = not placed yet.
	bool weaves;
	uint32_t eye_count; //!< What the display processor reports; 0 = no viewer.
	uint64_t screen_id; //!< Of the table it published.
	bool on_second;     //!< Its last weave was wholly on the second screen.
};

struct wl_views
{
	xrt_result_t xret;
	float left[2], right[2]; //!< tan of the horizontal frustum edges, per view.
	uint32_t raw_eye_count;
	bool is_tracking;
	int32_t rect_w_px;
	uint8_t bytes[4096]; //!< The whole reply.
};

//! Two clients without windows, a tracked viewer, a display whose size is known.
void
wl_reset(void);

//! Window @p id (1..4) of @p client (0 or 1).
struct wl_window *
wl_window(int client, uint32_t id);

void
wl_set_present_owner(int client, bool yes);

void
wl_set_display_size_known(bool known);

//! The device's active rendering mode: 0 = 2D, 1 = 3D (two views).
void
wl_set_mode(uint32_t index);

//! The handler of weave_window_locate_views. @p zone_w 0 = no zone.
void
wl_locate(int client, uint32_t id, uint32_t render_view_count, int32_t zone_x, int32_t zone_w, struct wl_views *out);

//! The session's mode table: the screen it is for, 0 = none.
uint64_t
wl_table_screen(int client);

//! How often an engine was asked to change its current window.
int
wl_select_count(void);

#ifdef __cplusplus
}
#endif
