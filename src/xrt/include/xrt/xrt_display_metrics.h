// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vendor-neutral types for display metrics, eye positions, and window geometry.
 *
 * These types are used by the Kooima asymmetric FOV calculation and
 * window-adaptive rendering. They abstract away vendor-specific SDK types
 * so that sim_display (and future vendors) can share the same code paths.
 *
 * @author David Fattal
 * @ingroup xrt_iface
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "xrt_defines.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Eye position in meters relative to the display center.
 *
 * Used by the Kooima asymmetric FOV algorithm. The coordinate system is:
 * - X: horizontal (positive = right)
 * - Y: vertical (positive = up)
 * - Z: depth (positive = toward viewer, away from screen)
 *
 * @ingroup xrt_iface
 */
struct xrt_eye_position
{
	float x; //!< Horizontal position (positive = right)
	float y; //!< Vertical position (positive = up)
	float z; //!< Depth position (positive = toward viewer)
};

/*!
 * N-view eye positions for multiview rendering.
 *
 * Holds up to XRT_MAX_VIEWS eye positions. The count field indicates
 * how many entries in the eyes[] array are valid (e.g. 2 for stereo,
 * 4 for quad, 1 for mono).
 *
 * @ingroup xrt_iface
 */
struct xrt_eye_positions
{
	struct xrt_eye_position eyes[8]; //!< Per-view eye positions in meters (max XRT_MAX_VIEWS)
	uint32_t count;                  //!< Number of valid eye positions
	int64_t timestamp_ns;            //!< Monotonic timestamp when the eye positions were sampled
	bool valid;                      //!< True if the eye positions are valid
	bool is_tracking;                //!< True if physical eye tracker has lock on user.
	                                 //!< When false, positions are still valid — vendor SDK
	                                 //!< provides reasonable fallback (last known, filtered, etc.)
};

/*!
 * N-view atlas layout for an XR_DXR_weave submission (spec v6, #774).
 *
 * Describes a worst-case-sized multiview atlas the same way a native handle
 * app's swapchain is laid out (ADR-010 sizing, ADR-030 crop-before-DP): tiles
 * packed CONTIGUOUSLY from the top-left at (content_view_w, content_view_h),
 * so tile v sits at ((v % tile_columns) * content_view_w,
 * (v / tile_columns) * content_view_h). The stride is the CONTENT size, not
 * atlas_width / tile_columns — everything right of / below the packed region is
 * dead space the runtime never reads.
 *
 * @c view_count 0 means "no layout declared": the caller is using the legacy
 * per-rect squeezed-SBS contract (weave spec v3/v4/v5) and the runtime keeps
 * its previous behaviour byte-for-byte.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_atlas_layout
{
	uint32_t view_count;     //!< 0 = legacy SBS layout; else active mode view count (== tile_columns * tile_rows)
	uint32_t tile_columns;   //!< Active mode atlas grid columns
	uint32_t tile_rows;      //!< Active mode atlas grid rows
	uint32_t content_view_w; //!< Per-tile content width  = window width  * mode view_scale_x
	uint32_t content_view_h; //!< Per-tile content height = window height * mode view_scale_y
};

/*!
 * XR_DXR_cursor_depth v8 (ADR-046 Amendment 4): most rects one weave cursor
 * request carries (XR_WEAVE_SUBMIT_MAX_RECTS_DXR).
 */
#define XRT_WEAVE_CURSOR_MAX_RECTS 32

/*!
 * One rect's depth under the pointer (XrCursorDepthWeaveRectDXR). POD: it
 * rides the IPC wire as is.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_cursor_rect
{
	uint32_t rect_index;  //!< into the submit's rects
	uint32_t has_content; //!< 0 = nothing 3D under the pointer
	float disparity_px;   //!< device px between the outermost views, < 0 = in front
	float sample_u;       //!< diagnostic: where the page sampled it (rect-normalised)
	float sample_v;
	//! XrCursorDepthWeaveRectDXR::flags. Spec v9 (ADR-046 Amendment 5): bit 0 =
	//! follow content behind the glass too; other bits reserved, ignored.
	uint32_t flags;
};

/*!
 * The weave-rect cursor request of the NEXT weave submit
 * (XrCursorDepthWeaveRequestDXR, the sprite without its texture handle -
 * that rides weave_cursor_sprite_texture). POD for the IPC wire.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_cursor_request
{
	uint32_t sprite_kind; //!< XrCursorDepthWeaveSpriteKindDXR value
	uint32_t rect_count;  //!< 0..XRT_WEAVE_CURSOR_MAX_RECTS
	uint64_t sprite_generation;
	uint64_t os_cursor; //!< OS_CURSOR: the HCURSOR
	float size_m;       //!< <= 0: image px x panel pitch
	uint32_t reserved;
	struct xrt_weave_cursor_rect rects[XRT_WEAVE_CURSOR_MAX_RECTS];
};

//! Mirrors XR_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES_DXR.
#define XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES 4

/*!
 * Present feedback for earlier woven frames of a present-owner session
 * (XrWeaveSubmitPresentFeedbackDXR, XR_DXR_weave spec v21): which submit (the
 * fence value it returned) and when its pixels were presented (monotonic ns).
 * POD for the IPC wire.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_present_feedback
{
	uint32_t entry_count; //!< 0..XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES
	uint32_t reserved;
	struct
	{
		uint64_t fence_value;
		int64_t actual_present_time_ns;
	} entries[XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES];
};

/*!
 * The scan-out the runtime predicts for a weave submit and for the session's
 * next one (XrWeaveOutputDisplayTimeDXR, XR_DXR_weave spec v23), on the
 * monotonic clock (os_monotonic_get_ns: QPC ns on Windows, CLOCK_MONOTONIC
 * elsewhere); the state tracker converts it to XrTime. valid 0 = no prediction
 * (every time 0). POD for the IPC wire.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_display_time
{
	uint32_t valid; //!< 1 = the times below are a prediction
	uint32_t reserved;
	int64_t display_time_ns;      //!< predicted scan-out of this submit's woven frame
	int64_t next_display_time_ns; //!< predicted scan-out of the session's next submit
	int64_t refresh_period_ns;    //!< the panel period the prediction uses, 0 = unknown
};

/*!
 * The most weave windows one session may have (XR_WEAVE_MAX_WINDOWS_DXR,
 * XR_DXR_weave spec v27, ADR-067).
 *
 * @ingroup xrt_iface
 */
#define XRT_WEAVE_MAX_WINDOWS 8

/*!
 * What a submit for one weave window did. The values are the public
 * XrWeaveWindowStateDXR's, pinned where the state tracker converts them.
 *
 * @ingroup xrt_iface
 */
enum xrt_weave_window_state_kind
{
	XRT_WEAVE_WINDOW_STATE_NONE = 0, //!< never submitted; not a public value
	XRT_WEAVE_WINDOW_STATE_WOVEN = 1,
	XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN = 2,
	XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN = 3,
	XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY = 4,
	XRT_WEAVE_WINDOW_STATE_FLAT_BUDGET = 5,
	XRT_WEAVE_WINDOW_STATE_FLAT_GONE = 6,
	XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY = 7,
	//! The display is held in 2D by the user or a workspace controller.
	XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D = 8,
};

/*!
 * The outcome of a weave window's last submit. POD for the IPC wire.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_window_state
{
	uint32_t state; //!< enum xrt_weave_window_state_kind
	uint32_t reserved;
	uint64_t geometry_generation; //!< changes when the window moved, resized or changed screen
};

/*!
 * The client-area geometry a weave window is created with: the arguments of
 * weave_set_window_geometry in one POD for the IPC wire. valid 0 = the caller
 * gave none (the service reads it off the window handle where it can).
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_window_geometry
{
	uint32_t valid;
	int32_t origin_x;
	int32_t origin_y;
	uint32_t client_w;
	uint32_t client_h;
	int32_t display_id;
	uint32_t logical_valid;
	int32_t logical_x;
	int32_t logical_y;
	float logical_scale;
};

/*!
 * The texture carrier's description (XrCursorDepthWeaveSpriteDXR with kind
 * TEXTURE); the shared handle travels beside it. Sent only on a sprite change.
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_cursor_sprite_texture
{
	uint64_t generation;
	uint32_t width, height; //!< px, <= 256 x 256
	float hot_x, hot_y;     //!< hotspot, px from the top-left
	float size_m;           //!< <= 0: image px x panel pitch
	uint32_t is_dxgi;       //!< Windows: legacy global DXGI handle (else NT)
};

/*!
 * What the runtime drew for the last weave submit's cursor request
 * (XrCursorDepthWeaveStateDXR).
 *
 * @ingroup xrt_iface
 */
struct xrt_weave_cursor_state
{
	uint32_t drawn_rect_mask; //!< bit i = drawn into the submit's rects[i]
	uint32_t reserved;
	uint64_t sprite_generation; //!< the sprite the runtime holds, 0 = none
	int32_t bounds_x, bounds_y, bounds_w, bounds_h; //!< window px the sprite covers; 0 if none
};

/*!
 * Window metrics for adaptive FOV calculation and eye position adjustment.
 *
 * Contains display and window geometry needed to compute window-adaptive
 * Kooima FOV. All physical dimensions are in meters; pixel dimensions are
 * in display pixels; screen coordinates are in the OS virtual screen space.
 *
 * @ingroup xrt_iface
 */
struct xrt_window_metrics
{
	float display_width_m;          //!< Display physical width (meters)
	float display_height_m;         //!< Display physical height (meters)
	uint32_t display_pixel_width;   //!< Display pixel width
	uint32_t display_pixel_height;  //!< Display pixel height
	int32_t display_screen_left;    //!< Display left edge (screen coords)
	int32_t display_screen_top;     //!< Display top edge (screen coords)

	uint32_t window_pixel_width;    //!< Window client area width (pixels)
	uint32_t window_pixel_height;   //!< Window client area height (pixels)
	int32_t window_screen_left;     //!< Window client area left (screen coords)
	int32_t window_screen_top;      //!< Window client area top (screen coords)

	float window_width_m;           //!< Window physical width (meters)
	float window_height_m;          //!< Window physical height (meters)
	float window_center_offset_x_m; //!< Window center offset from display center (meters, +right)
	float window_center_offset_y_m; //!< Window center offset from display center (meters, +up)
	float window_center_offset_z_m; //!< Window Z offset from display plane (meters, +toward viewer)

	//! Window orientation in display space (identity = flat on display surface).
	//! When non-identity, eye positions should be transformed to window-local frame
	//! for correct Kooima projection: local_eye = Q_inv * (eye - window_pos).
	struct xrt_quat window_orientation;

	bool valid; //!< True if all metrics are valid
};

/*!
 * Max window segments that get their own views (multi-screen M3, ADR-047 D3).
 *
 * A `PRIMARY_MULTIVIEW_DXR` session advertises `device max views x
 * min(XRT_MAX_SEGMENTS, DP-backed screens)` views (capped at XRT_MAX_VIEWS) on a
 * system that can segment windows, so a window spanning up to this many screens
 * can carry one view set per screen; elsewhere the pre-M3 device max. The plan's eventual cap
 * is 4; 2 covers every two-monitor layout and keeps the 8-view sim quad mode
 * inside XRT_MAX_VIEWS. A window covering more screens keeps one view set for
 * the whole window (the M2 crop path).
 *
 * @ingroup xrt_iface
 */
#define XRT_MAX_SEGMENTS 2

/*!
 * One window segment — the part of a window's canvas on one screen — as the
 * view math needs it (multi-screen M3). Produced by an in-process compositor
 * that segments its window (Vulkan native on desktop Linux, D3D11 on Windows).
 *
 * @ingroup xrt_iface
 */
struct xrt_segment_metric
{
	uint64_t screen_id; //!< The screen (registry monitor id; `XrDisplayDXR::displayId`)

	struct xrt_rect window_rect; //!< The segment in WINDOW pixels (client area, top-left origin)
	struct xrt_rect screen_rect; //!< The segment in its SCREEN's pixels (relative to the screen's desktop origin)

	int32_t screen_desktop_left; //!< The screen's desktop rect (the space window positions are read in)
	int32_t screen_desktop_top;
	uint32_t screen_desktop_width;
	uint32_t screen_desktop_height;
	float screen_width_m; //!< The screen's physical size, metres (0 = unknown)
	float screen_height_m;
	float nominal_viewer_x_m; //!< The screen's nominal viewer, screen-centre relative, metres
	float nominal_viewer_y_m;
	float nominal_viewer_z_m;

	bool is_primary;         //!< On the screen the session's own DP weaves
	bool has_dp;             //!< A display processor exists for the screen right now
	bool tolerates_resample; //!< That DP's output survives a resample (`XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE`)
	bool woven;              //!< The compositor weaves it in 3D (else a flat 2D copy)

	//! The screen DP's predicted eyes, in THAT screen's display space (filled per query).
	struct xrt_eye_positions eyes;
	bool have_eyes; //!< @ref eyes is valid (the DP reported them)
};

//! Size of @ref xrt_effective_mode_slot::mode_name, incl. the NUL.
#define XRT_EFFECTIVE_MODE_NAME_MAX 64

/*!
 * One slot of a window's effective rendering-mode table (ADR-047 Amendment
 * 10): what xrEnumerateDisplayRenderingModesDXR reports for it.
 *
 * @ingroup xrt_iface
 */
struct xrt_effective_mode_slot
{
	uint32_t view_count;
	uint32_t tile_columns;
	uint32_t tile_rows;
	float view_scale_x; //!< Window axes.
	float view_scale_y;
	bool hardware_display_3d;
	uint32_t mode_flags;
	uint32_t view_width_pixels; //!< The layout screen's pixels x the effective scale.
	uint32_t view_height_pixels;
	char mode_name[XRT_EFFECTIVE_MODE_NAME_MAX];
};

/*!
 * The effective rendering-mode table of one window (ADR-047 Amendment 10):
 * the two slots its app enumerates, following the screen(s) the window is on
 * (`util/u_screen_modes.h` has the rule). Plain data, no pointers: it rides
 * @ref xrt_segment_metrics by value, in-process and over IPC.
 *
 * @ingroup xrt_iface
 */
struct xrt_effective_mode_table
{
	bool valid;                   //!< false: report the head device's table (nothing per screen known).
	uint32_t screen_count;        //!< Covered screens it was computed over.
	uint64_t majority_screen_id;  //!< The screen holding most of the window.
	uint64_t layout_screen_id[2]; //!< Per slot: the screen whose entry gave the layout.
	bool clamped[2];              //!< Per slot: the scale was clamped to the instance's worst case.
	struct xrt_effective_mode_slot slot[2];
};

/*!
 * The segment table of a window, for per-segment views (multi-screen M3).
 *
 * @ref count is 0 when the window is not segmented (on the primary screen only,
 * no window yet, segmentation off, an IPC/service session): the caller then
 * keeps the single view set. When non-zero, the compositor weaves the window
 * per screen and every segment is listed, left to right.
 *
 * @ingroup xrt_iface
 */
struct xrt_segment_metrics
{
	uint32_t count;
	struct xrt_segment_metric seg[XRT_MAX_SEGMENTS];

	struct xrt_rect canvas;     //!< The canvas the table was cut from, window px
	int32_t window_screen_left; //!< The window's client-area origin, desktop coordinates
	int32_t window_screen_top;
	uint32_t window_pixel_width;
	uint32_t window_pixel_height;

	//! Bumped whenever the table's geometry changes (a move, a resize, a screen change).
	uint64_t generation;

	//! The window plane's distance in front of the screens, metres (+z toward
	//! the viewer). 0 for an OS window (it IS on the screen plane); a workspace
	//! tile's pose z (ADR-052 D2) — every segment's canvas sits at this depth.
	float window_depth_m;

	/*!
	 * ADR-047 Amendment 10: the rendering-mode table the window's app is told
	 * (the view size follows the window's screen), after the hysteresis.
	 * Filled whether or not the window is segmented (@ref count may be 0 with
	 * a valid table: a window wholly on the session screen); invalid when the
	 * compositor does not compute one (the head device's table stands).
	 */
	struct xrt_effective_mode_table table;
};

/*!
 * Where each segment's views go, handed from the state tracker to the
 * compositor with the frame they were located for (multi-screen M3).
 *
 * Views `[first_view[i], first_view[i] + view_count[i])` of the projection
 * layer belong to segment @ref rect[i] (window px). @ref count 0 = the frame
 * carries one view set for the whole window (nothing to route).
 *
 * @ingroup xrt_iface
 */
struct xrt_segment_view_routing
{
	uint32_t count;
	uint64_t screen_id[XRT_MAX_SEGMENTS];
	struct xrt_rect rect[XRT_MAX_SEGMENTS];
	uint32_t first_view[XRT_MAX_SEGMENTS];
	uint32_t view_count[XRT_MAX_SEGMENTS];
	struct xrt_rect canvas; //!< The canvas the rects are relative to, window px
};

#ifdef __cplusplus
}
#endif
