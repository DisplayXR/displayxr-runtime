// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Header-only tiling utilities for multiview atlas layout.
 * @author David Fattal
 * @ingroup aux_util
 *
 * Drivers specify tile_columns and tile_rows in each rendering mode.
 * This file computes derived pixel dimensions and provides helpers
 * for atlas layout and zero-copy eligibility checking.
 */

#pragma once

#include "xrt/xrt_device.h"
#include <assert.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Compute tiling fields for a single rendering mode.
 *
 * Fills the runtime-computed fields: view_width_pixels, view_height_pixels,
 * atlas_width_pixels, atlas_height_pixels. The driver must have already set
 * tile_columns and tile_rows.
 *
 * @param mode       The rendering mode to fill (in/out).
 * @param display_w  Native display width in pixels.
 * @param display_h  Native display height in pixels.
 */
static inline void
u_tiling_compute_mode(struct xrt_rendering_mode *mode,
                      uint32_t display_w,
                      uint32_t display_h)
{
	assert(mode->tile_columns > 0 && "Driver must set tile_columns");
	assert(mode->tile_rows > 0 && "Driver must set tile_rows");

	uint32_t vw = (uint32_t)(display_w * mode->view_scale_x);
	uint32_t vh = (uint32_t)(display_h * mode->view_scale_y);
	if (vw == 0)
		vw = display_w;
	if (vh == 0)
		vh = display_h;

	mode->view_width_pixels = vw;
	mode->view_height_pixels = vh;
	// tile_columns and tile_rows are already set by the driver
	mode->atlas_width_pixels = mode->tile_columns * vw;
	mode->atlas_height_pixels = mode->tile_rows * vh;
}

/*!
 * Compute system-wide worst-case atlas dimensions across all modes.
 *
 * @param modes          Array of rendering modes (already computed).
 * @param count          Number of modes.
 * @param[out] out_w     Max atlas width.
 * @param[out] out_h     Max atlas height.
 */
static inline void
u_tiling_compute_system_atlas(const struct xrt_rendering_mode *modes,
                              uint32_t count,
                              uint32_t *out_w,
                              uint32_t *out_h)
{
	uint32_t max_w = 0, max_h = 0;
	for (uint32_t i = 0; i < count; i++) {
		if (modes[i].atlas_width_pixels > max_w)
			max_w = modes[i].atlas_width_pixels;
		if (modes[i].atlas_height_pixels > max_h)
			max_h = modes[i].atlas_height_pixels;
	}
	*out_w = max_w;
	*out_h = max_h;
}

/*!
 * Worst-case atlas dimensions across all modes, spanning device orientation for
 * modes flagged @ref XRT_RENDERING_MODE_FLAG_CAN_ROTATE.
 *
 * For each mode the atlas is sized at the given (display_w, display_h); if the mode
 * sets CAN_ROTATE it is ALSO sized at the 90°-swapped (display_h, display_w), and the
 * global per-dimension max is taken. On Android the app's render swapchain is never
 * recreated on rotation, so it must be allocated to this worst case to survive a flip;
 * orientation-locked modes (flag clear) only contribute their native orientation.
 *
 * Computes from view_scale_x/y + tile_columns/rows directly (does NOT require or mutate
 * the modes' runtime-computed fields), so it is independent of @ref u_tiling_compute_mode.
 *
 * @param modes        Array of rendering modes (tile_columns/rows + view_scale_x/y set).
 * @param count        Number of modes.
 * @param display_w    Native (current) display width in pixels.
 * @param display_h    Native (current) display height in pixels.
 * @param[out] out_w   Worst-case atlas width.
 * @param[out] out_h   Worst-case atlas height.
 */
static inline void
u_tiling_compute_system_atlas_oriented(const struct xrt_rendering_mode *modes,
                                       uint32_t count,
                                       uint32_t display_w,
                                       uint32_t display_h,
                                       uint32_t *out_w,
                                       uint32_t *out_h)
{
	uint32_t max_w = 0, max_h = 0;
	for (uint32_t i = 0; i < count; i++) {
		const struct xrt_rendering_mode *m = &modes[i];
		// Native orientation, plus the 90°-swapped one when the mode can rotate.
		uint32_t dims[2][2] = {{display_w, display_h}, {display_h, display_w}};
		uint32_t n = (m->mode_flags & XRT_RENDERING_MODE_FLAG_CAN_ROTATE) ? 2u : 1u;
		for (uint32_t o = 0; o < n; o++) {
			uint32_t dw = dims[o][0], dh = dims[o][1];
			uint32_t vw = (uint32_t)(dw * m->view_scale_x);
			uint32_t vh = (uint32_t)(dh * m->view_scale_y);
			if (vw == 0)
				vw = dw;
			if (vh == 0)
				vh = dh;
			uint32_t aw = m->tile_columns * vw;
			uint32_t ah = m->tile_rows * vh;
			if (aw > max_w)
				max_w = aw;
			if (ah > max_h)
				max_h = ah;
		}
	}
	*out_w = max_w;
	*out_h = max_h;
}

/*!
 * Compute the origin of a view within the atlas, for a TOP-LEFT-origin API.
 *
 * **Tile order (#1625).** View @p view_index occupies the tile at column
 * `view_index % cols`, row `view_index / cols`, counting rows **downward from
 * the TOP edge of the atlas as displayed** — the picture a human sees, not a
 * texel address. **View 0 is the top-left tile on every backend and every
 * platform.** X needs no such statement: no graphics API flips X.
 *
 * This variant returns the Y of the tile's **top** edge, which is what D3D11,
 * D3D12, Metal and Vulkan want (`TopLeftY` / `MTLViewport.originY` /
 * `VkViewport.y` all address texel row 0 at the top).
 *
 * **OpenGL must use @ref u_tiling_view_origin_gl instead** — a GL framebuffer's
 * origin is the BOTTOM-left, so handing `glViewport` the Y this function
 * returns places view 0 in the bottom row and mirrors the whole tile grid
 * against every other backend. That was #1625.
 *
 * @param view_index  Index of the view (0..N-1).
 * @param cols        Tile columns.
 * @param view_w      Per-view width.
 * @param view_h      Per-view height.
 * @param[out] out_x  X origin in pixels.
 * @param[out] out_y  Y origin in pixels, from the TOP edge.
 */
static inline void
u_tiling_view_origin(uint32_t view_index,
                     uint32_t cols,
                     uint32_t view_w,
                     uint32_t view_h,
                     uint32_t *out_x,
                     uint32_t *out_y)
{
	*out_x = (view_index % cols) * view_w;
	*out_y = (view_index / cols) * view_h;
}

/*!
 * @ref u_tiling_view_origin for a BOTTOM-LEFT-origin API (OpenGL).
 *
 * Same physical tile, expressed as the `glViewport` Y of its **lower** edge:
 * row `r = view_index / cols` counted from the top becomes row
 * `rows - 1 - r` counted from the bottom. Hence view 0 lands at
 * `(rows - 1) * view_h` — the top tile row as displayed, matching every other
 * backend.
 *
 * A GL display processor must index the atlas the mirrored way to match: tile
 * row `r` occupies `v ∈ [1 - (r+1)/rows, 1 - r/rows]`, i.e. sample view
 * `view_index` at `v = (local_v + (rows - 1 - r)) / rows`. The compositor half
 * and the DP half are one statement and **must change together** — see
 * `sim_display_processor_gl.c`.
 *
 * Identity when `rows == 1`, which is every mode any shipped vendor plug-in
 * publishes.
 *
 * @param view_index  Index of the view (0..N-1).
 * @param cols        Tile columns.
 * @param rows        Tile rows.
 * @param view_w      Per-view width.
 * @param view_h      Per-view height.
 * @param[out] out_x  X origin in pixels.
 * @param[out] out_y  Y origin in pixels, from the BOTTOM edge.
 */
static inline void
u_tiling_view_origin_gl(uint32_t view_index,
                        uint32_t cols,
                        uint32_t rows,
                        uint32_t view_w,
                        uint32_t view_h,
                        uint32_t *out_x,
                        uint32_t *out_y)
{
	uint32_t c = cols > 0 ? cols : 1;
	uint32_t r = rows > 0 ? rows : 1;
	uint32_t row = view_index / c;
	uint32_t flipped = row < r ? (r - 1u - row) : 0u;

	*out_x = (view_index % c) * view_w;
	*out_y = flipped * view_h;
}

/*!
 * Which end of the submitted image the app's `subImage.imageRect.offset.y` is
 * measured from (#1628).
 *
 * The offset is a bare number that the app computes with the SAME expression it
 * feeds its own viewport call, so its meaning follows the app's framebuffer
 * origin — and a D3D/Metal/Vulkan app and an OpenGL app disagree about which
 * row `y = 0` names. #1625 settled the atlas side ("view 0 is the top-left tile
 * as displayed"); this enum is the submission side of the same statement, and
 * it must be passed explicitly because a predicate that silently means
 * different things to different callers is exactly what hid this.
 */
enum u_tiling_origin
{
	//! `offset.y` counts DOWN from the top edge — D3D11, D3D12, Metal, Vulkan.
	U_TILING_ORIGIN_TOP_LEFT = 0,
	//! `offset.y` counts UP from the bottom edge — OpenGL (`glViewport`).
	U_TILING_ORIGIN_BOTTOM_LEFT = 1,
};

/*!
 * Check whether a view's subImage rect matches the expected tile position
 * for zero-copy passthrough.
 *
 * **Origin (#1628).** @p origin says which end of the submitted image
 * `rect_y` is measured from. Under `U_TILING_ORIGIN_BOTTOM_LEFT` the
 * expectation is @ref u_tiling_view_origin_gl's, i.e. row `view_index / cols`
 * counted from the BOTTOM — because a GL app writes its tiles with
 * `glViewport`, whose Y origin is the bottom, so `rect_y == 0` names the
 * geometrically BOTTOM row while the top-origin expectation reads the same 0 as
 * the TOP row. They agree numerically and mean opposite rows. The two collapse
 * to the same test at `tile_rows == 1`, which is every mode any shipped vendor
 * plug-in publishes.
 *
 * The bottom-origin expectation is well defined only because the caller has
 * already required swapchain == atlas (see @ref u_tiling_can_zero_copy): the
 * row count to flip against is the mode's, and it only describes the submitted
 * image when that image IS the atlas.
 *
 * @param view_index       Index of the view (0..N-1).
 * @param rect_x           subImage.imageRect.offset.x
 * @param rect_y           subImage.imageRect.offset.y
 * @param rect_w           subImage.imageRect.extent.width
 * @param rect_h           subImage.imageRect.extent.height
 * @param mode             Active rendering mode.
 * @param origin           Which end of the image @p rect_y is measured from.
 * @return true if the rect matches the expected tile position and size.
 */
static inline bool
u_tiling_view_matches_tile(uint32_t view_index,
                           int32_t rect_x,
                           int32_t rect_y,
                           uint32_t rect_w,
                           uint32_t rect_h,
                           const struct xrt_rendering_mode *mode,
                           enum u_tiling_origin origin)
{
	uint32_t expected_x, expected_y;
	if (origin == U_TILING_ORIGIN_BOTTOM_LEFT) {
		u_tiling_view_origin_gl(view_index, mode->tile_columns, mode->tile_rows,
		                        mode->view_width_pixels, mode->view_height_pixels,
		                        &expected_x, &expected_y);
	} else {
		u_tiling_view_origin(view_index, mode->tile_columns,
		                     mode->view_width_pixels, mode->view_height_pixels,
		                     &expected_x, &expected_y);
	}

	return (uint32_t)rect_x == expected_x &&
	       (uint32_t)rect_y == expected_y &&
	       rect_w == mode->view_width_pixels &&
	       rect_h == mode->view_height_pixels;
}

/*!
 * Check whether a swapchain can be passed directly to the display processor
 * without atlas copy (zero-copy passthrough).
 *
 * Checks that all views' subImage rects match expected tile positions and
 * that the swapchain dimensions match the atlas dimensions.
 *
 * @param view_count       Number of views.
 * @param rect_xs          Array of subImage.imageRect.offset.x per view.
 * @param rect_ys          Array of subImage.imageRect.offset.y per view.
 * @param rect_ws          Array of subImage.imageRect.extent.width per view.
 * @param rect_hs          Array of subImage.imageRect.extent.height per view.
 * @param swapchain_w      Swapchain width.
 * @param swapchain_h      Swapchain height.
 * @param mode             Active rendering mode.
 * @param origin           Which end of the submitted image the rect Y offsets
 *                         are measured from — the caller's backend decides
 *                         (#1628). Not a second eligibility gate: it changes
 *                         what the SAME question means, not which submissions
 *                         are allowed to answer it.
 * @return true if zero-copy is possible.
 */
static inline bool
u_tiling_can_zero_copy(uint32_t view_count,
                       const int32_t *rect_xs,
                       const int32_t *rect_ys,
                       const uint32_t *rect_ws,
                       const uint32_t *rect_hs,
                       uint32_t swapchain_w,
                       uint32_t swapchain_h,
                       const struct xrt_rendering_mode *mode,
                       enum u_tiling_origin origin)
{
	// ADR-041: the submission must COVER the mode, not equal it. The app's view
	// count is fixed by its view configuration (R) while the mode's tile count
	// (A) changes underneath it, so a conformant app submits R views and aliases
	// the inactive tail [A, R) onto view 0's subimage. Those tail views carry no
	// content the runtime reads, so they cannot disqualify the passthrough —
	// only the first mode->view_count rects are checked below. A submission that
	// does NOT cover the mode (R < A, e.g. PRIMARY_STEREO in a quad mode) still
	// fails: there is no atlas to hand over.
	//
	// This is still the SOLE zero-copy gate (ADR-030). Relaxing it is not an
	// optimisation: under ADR-041 Windows Leia's worst-case-filling 2D mode is a
	// 1-view mode that a PRIMARY_STEREO app now submits 2 views into, so an
	// equality test here would silently retire the one shipping zero-copy case.
	if (view_count < mode->view_count)
		return false;

	// Swapchain must match atlas dimensions exactly
	if (swapchain_w != mode->atlas_width_pixels ||
	    swapchain_h != mode->atlas_height_pixels)
		return false;

	// Each ACTIVE view's rect must match its expected tile position, read in
	// the caller's own Y origin (#1628). The swapchain == atlas test above is
	// what makes a bottom-origin expectation meaningful, so it must stay
	// ahead of this loop. The inactive tail is deliberately not inspected —
	// see above.
	for (uint32_t i = 0; i < mode->view_count; i++) {
		if (!u_tiling_view_matches_tile(i, rect_xs[i], rect_ys[i],
		                                rect_ws[i], rect_hs[i], mode, origin))
			return false;
	}

	return true;
}

/*!
 * Compute canvas-adjusted view dimensions for shared-texture apps.
 *
 * When the canvas (output rect) differs from the display, view dimensions
 * should be based on canvas pixels, not display pixels. The mode's
 * view_scale_x/y fractions are applied to canvas dims instead of display dims.
 *
 * @param mode       Rendering mode (for view_scale_x/y).
 * @param canvas_w   Canvas width in pixels.
 * @param canvas_h   Canvas height in pixels.
 * @param[out] out_view_w  Canvas-adjusted view width.
 * @param[out] out_view_h  Canvas-adjusted view height.
 */
static inline void
u_tiling_compute_canvas_view(const struct xrt_rendering_mode *mode,
                             uint32_t canvas_w,
                             uint32_t canvas_h,
                             uint32_t *out_view_w,
                             uint32_t *out_view_h)
{
	*out_view_w = (uint32_t)(canvas_w * mode->view_scale_x);
	*out_view_h = (uint32_t)(canvas_h * mode->view_scale_y);
	if (*out_view_w == 0)
		*out_view_w = canvas_w;
	if (*out_view_h == 0)
		*out_view_h = canvas_h;
}

/*!
 * Atlas ALLOCATION request that holds a canvas-derived content region.
 *
 * A compositor allocates its atlas at the mode atlas (the stable worst case,
 * #602) and packs the frame's content — `cols × view_w` by `rows × view_h` —
 * top-left into it. The mode atlas is sized for the display's orientation at
 * mode-compute time, so once the canvas rotates (an Android device turned to
 * portrait: a 2560×1600 panel's 1920×1200 views become 1200×1920) the content
 * is TALLER than the mode atlas. A renderer that then clamps the view to the
 * allocation squashes every view into the short tile — the atlas the DP weaves
 * and the atlas capture both lose rows (DisplayXR/displayxr-unity#418: a
 * 2400×1920 two-view frame captured as 2400×1600).
 *
 * Returns the per-dimension max of the mode atlas and the content extent, so
 * the request never shrinks below the mode atlas and always fits the content.
 *
 * @param mode_atlas_w  Mode atlas width (the worst-case request so far).
 * @param mode_atlas_h  Mode atlas height.
 * @param cols          Tile columns.
 * @param rows          Tile rows.
 * @param view_w        Per-view content width (canvas-derived).
 * @param view_h        Per-view content height (canvas-derived).
 * @param[out] out_w    Allocation width to request.
 * @param[out] out_h    Allocation height to request.
 */
static inline void
u_tiling_atlas_alloc_for_content(uint32_t mode_atlas_w,
                                 uint32_t mode_atlas_h,
                                 uint32_t cols,
                                 uint32_t rows,
                                 uint32_t view_w,
                                 uint32_t view_h,
                                 uint32_t *out_w,
                                 uint32_t *out_h)
{
	uint32_t content_w = cols * view_w;
	uint32_t content_h = rows * view_h;
	*out_w = content_w > mode_atlas_w ? content_w : mode_atlas_w;
	*out_h = content_h > mode_atlas_h ? content_h : mode_atlas_h;
}

/*!
 * Where a compositor's create-time size came from — see
 * u_tiling_pick_window_size().
 */
enum u_tiling_window_size_source
{
	//! The bound window's client rect: the normal case.
	U_TILING_WINDOW_SIZE_CLIENT = 0,
	//! The window is minimized. A minimized window reports an EMPTY client
	//! rect, so its client size says nothing about the size it will have.
	U_TILING_WINDOW_SIZE_ICONIC,
	//! The client rect is empty (0 wide or 0 tall) but the window is not
	//! minimized — typically a window that has not been sized yet.
	U_TILING_WINDOW_SIZE_EMPTY,
};

//! Short log-friendly name of a u_tiling_window_size_source.
static inline const char *
u_tiling_window_size_source_str(enum u_tiling_window_size_source source)
{
	switch (source) {
	case U_TILING_WINDOW_SIZE_CLIENT: return "client rect";
	case U_TILING_WINDOW_SIZE_ICONIC: return "window is minimized";
	case U_TILING_WINDOW_SIZE_EMPTY: return "client rect is empty";
	}
	return "unknown";
}

/*!
 * Pick the size a compositor is CREATED at from its bound window.
 *
 * The create path used to take the window's client rect unconditionally. A
 * minimized window (and one that has not been sized yet) reports an empty
 * client rect, so the swapchain target and the atlas were created 0x0 and the
 * atlas creation failed (E_INVALIDARG) — which fails xrCreateSession, so the
 * app never gets a session at all. There is no size to follow yet in that
 * case, so the caller's pre-window default (the display's pixel size) is used
 * instead, and the per-frame resize path adopts the window's real size on the
 * first frame it has one (it already ignores empty client rects).
 *
 * @param client_w    Client rect width (right - left); may be <= 0.
 * @param client_h    Client rect height (bottom - top); may be <= 0.
 * @param iconic      Whether the window is minimized (IsIconic).
 * @param fallback_w  The pre-window default width.
 * @param fallback_h  The pre-window default height.
 * @param[out] out_w  The width to create at.
 * @param[out] out_h  The height to create at.
 * @return Which of the two was used, and why.
 */
static inline enum u_tiling_window_size_source
u_tiling_pick_window_size(int32_t client_w,
                          int32_t client_h,
                          bool iconic,
                          uint32_t fallback_w,
                          uint32_t fallback_h,
                          uint32_t *out_w,
                          uint32_t *out_h)
{
	enum u_tiling_window_size_source source = U_TILING_WINDOW_SIZE_CLIENT;
	if (iconic) {
		source = U_TILING_WINDOW_SIZE_ICONIC;
	} else if (client_w <= 0 || client_h <= 0) {
		source = U_TILING_WINDOW_SIZE_EMPTY;
	}

	if (source == U_TILING_WINDOW_SIZE_CLIENT) {
		*out_w = (uint32_t)client_w;
		*out_h = (uint32_t)client_h;
	} else {
		*out_w = fallback_w;
		*out_h = fallback_h;
	}
	return source;
}

/*!
 * The per-view size an atlas is CREATED at for a window.
 *
 * With display pixel info (@p disp_px_w and @p disp_px_h both > 0): the
 * display's per-tile size (display / tiles), scaled by the window/display
 * ratio min(win_w / disp_px_w, win_h / disp_px_h) clamped to 1 — the rule the
 * D3D11, D3D12 and Vulkan create paths and the D3D11 service's resize path
 * share. Without it: the window split into tiles.
 *
 * No dimension is ever 0. A window under ~2 px on either axis used to scale to
 * a 0-sized view, and a 0-sized atlas fails to create (E_INVALIDARG on D3D) —
 * at create time that fails the whole session. Such a view is clamped to 1;
 * the per-frame resize path then grows it (with its own 64 px floor) once the
 * window is real. Every non-degenerate input computes exactly what the inline
 * copies this replaces computed.
 *
 * @param disp_px_w   Display width in pixels, or 0 when unknown.
 * @param disp_px_h   Display height in pixels, or 0 when unknown.
 * @param tile_cols   Tile columns of the atlas (0 is treated as 1).
 * @param tile_rows   Tile rows of the atlas (0 is treated as 1).
 * @param win_w       Window (canvas) width in pixels.
 * @param win_h       Window (canvas) height in pixels.
 * @param[out] out_view_w  Per-view width, >= 1.
 * @param[out] out_view_h  Per-view height, >= 1.
 * @return The window/display ratio applied; 1 when it was not (no display
 *         info, or an empty window — nothing to scale by).
 */
static inline float
u_tiling_compute_window_scaled_view(uint32_t disp_px_w,
                                    uint32_t disp_px_h,
                                    uint32_t tile_cols,
                                    uint32_t tile_rows,
                                    uint32_t win_w,
                                    uint32_t win_h,
                                    uint32_t *out_view_w,
                                    uint32_t *out_view_h)
{
	if (tile_cols == 0)
		tile_cols = 1;
	if (tile_rows == 0)
		tile_rows = 1;

	float ratio = 1.0f;
	uint32_t vw = 0;
	uint32_t vh = 0;
	if (disp_px_w > 0 && disp_px_h > 0) {
		const uint32_t base_vw = disp_px_w / tile_cols;
		const uint32_t base_vh = disp_px_h / tile_rows;
		if (win_w > 0 && win_h > 0) {
			const float rw = (float)win_w / (float)disp_px_w;
			const float rh = (float)win_h / (float)disp_px_h;
			ratio = rw < rh ? rw : rh;
			if (ratio > 1.0f)
				ratio = 1.0f;
		}
		vw = (uint32_t)((float)base_vw * ratio);
		vh = (uint32_t)((float)base_vh * ratio);
	} else {
		vw = win_w / tile_cols;
		vh = win_h / tile_rows;
	}

	*out_view_w = vw > 0 ? vw : 1;
	*out_view_h = vh > 0 ? vh : 1;
	return ratio;
}

/*!
 * The extent to allocate along one axis when a high-water-mark atlas (#602)
 * must grow: what @p req asks for, plus headroom (#2564).
 *
 * Growing to exactly @p req made a window resize drag re-allocate the atlas on
 * every step that set a new high-water mark: 24 reallocs in about a second,
 * each a fresh (often NT-shared) texture plus views that the split's bridge
 * then re-opens, and the 3D stuttered for the length of the drag. Growing
 * geometrically, by 1.5x and rounded up to 256 px, makes a whole drag cost one
 * or two reallocs.
 *
 * @p cap is the worst-case atlas extent across the device's modes (from
 * u_tiling_compute_system_atlas()): the headroom never goes past it, so the
 * allocation never exceeds what a full-display session would allocate anyway.
 * The result is never below @p req, though, because a window larger than the
 * display can ask for more than the cap. Pass 0 for no cap.
 *
 * @param cur  Current allocated extent (0 if nothing is allocated yet).
 * @param req  Extent the content needs now.
 * @param cap  Worst-case extent, or 0 for none.
 * @return     @p cur when @p req fits, otherwise the grown extent.
 */
static inline uint32_t
u_tiling_grow_atlas_extent(uint32_t cur, uint32_t req, uint32_t cap)
{
	if (req <= cur) {
		return cur;
	}
	// The first allocation is exact: there is no drag yet to absorb, and a
	// session that never resizes keeps its allocation shape unchanged.
	if (cur == 0) {
		return req;
	}
	uint64_t grown = (uint64_t)cur + cur / 2;
	if (grown < req) {
		grown = req;
	}
	grown = (grown + 255u) & ~(uint64_t)255u;
	if (cap > 0 && grown > cap) {
		grown = cap;
	}
	if (grown < req) {
		grown = req;
	}
	// D3D11/D3D12 maximum 2D texture extent.
	if (grown > 16384u) {
		grown = req > 16384u ? req : 16384u;
	}
	return (uint32_t)grown;
}

/*!
 * Does a high-water-mark atlas allocation (#602) of @p alloc_w x @p alloc_h
 * still hold the content of a @p tile_columns x @p tile_rows grid of
 * @p view_w x @p view_h views?
 *
 * The content packs top-left, so it fits when both of its extents do. A
 * renderer whose view size is FIXED (a legacy session at its compromise scale)
 * must ask this whenever its tile layout changes: the grid alone can outgrow
 * the allocation. A legacy session that began in a 1x1 mode was allocated for
 * one view; the 2D -> 3D switch to a 2x1 mode doubled the content width
 * without touching the allocation, and the cross-adapter bridge refused every
 * frame from then on (the 1920x2160 source / 3840x2160 copy box of the field
 * log).
 *
 * An empty allocation (0 on either axis) holds nothing.
 */
static inline bool
u_tiling_atlas_alloc_holds(uint32_t tile_columns,
                           uint32_t tile_rows,
                           uint32_t view_w,
                           uint32_t view_h,
                           uint32_t alloc_w,
                           uint32_t alloc_h)
{
	if (alloc_w == 0 || alloc_h == 0) {
		return false;
	}
	const uint64_t content_w = (uint64_t)tile_columns * view_w;
	const uint64_t content_h = (uint64_t)tile_rows * view_h;
	return content_w <= alloc_w && content_h <= alloc_h;
}

/*!
 * THE decision a renderer takes when its tile layout changes: must the atlas
 * allocation grow to hold the new grid?
 *
 * Only a renderer whose view size is FIXED (@p fixed_view_size: a legacy
 * session at its compromise scale) needs it — an extension session's per-frame
 * view-size sync resizes anyway — and only one that owns its allocation
 * (@p have_owned_atlas: there is an atlas, and it is not borrowed from a
 * deposit ring the compositor sizes itself). Then it must grow exactly when
 * the allocation no longer holds the grid (u_tiling_atlas_alloc_holds). The
 * caller grows with its ordinary resize at the unchanged view size, which
 * lands at u_tiling_grow_atlas_extent of the new content: the extent a session
 * that began in the new mode has.
 *
 * Every renderer that keeps a legacy view size fixed calls this from its
 * set-tile-layout path (D3D11, D3D12) or its per-frame mode sync (vk_native);
 * GL and Metal allocate the worst case across modes up front and never grow.
 */
static inline bool
u_tiling_tile_layout_needs_atlas_grow(bool fixed_view_size,
                                      bool have_owned_atlas,
                                      uint32_t tile_columns,
                                      uint32_t tile_rows,
                                      uint32_t view_w,
                                      uint32_t view_h,
                                      uint32_t alloc_w,
                                      uint32_t alloc_h)
{
	if (!fixed_view_size || !have_owned_atlas || tile_columns == 0 || tile_rows == 0) {
		return false;
	}
	return !u_tiling_atlas_alloc_holds(tile_columns, tile_rows, view_w, view_h, alloc_w, alloc_h);
}

/*!
 * Bring a held worst-case atlas cap up to date with the rendering-mode table
 * AS IT IS NOW.
 *
 * The per-mode view sizes are recomputed whenever the display info is
 * refreshed (a hotplug, a larger panel), so a cap computed once at compositor
 * create can go stale; clamped against it, a legitimately larger mode would be
 * silently reduced. Call this at the frame's single read of the active mode,
 * before anything is sized or clamped against the cap.
 *
 * A table that yields no extent (0 on either axis) leaves the held cap alone.
 *
 * @return true when *@p inout_cap_w / *@p inout_cap_h changed.
 */
static inline bool
u_tiling_follow_atlas_cap(const struct xrt_rendering_mode *modes,
                          uint32_t count,
                          uint32_t *inout_cap_w,
                          uint32_t *inout_cap_h)
{
	if (modes == NULL || count == 0 || inout_cap_w == NULL || inout_cap_h == NULL) {
		return false;
	}
	uint32_t w = 0, h = 0;
	u_tiling_compute_system_atlas(modes, count, &w, &h);
	if (w == 0 || h == 0 || (w == *inout_cap_w && h == *inout_cap_h)) {
		return false;
	}
	*inout_cap_w = w;
	*inout_cap_h = h;
	return true;
}

/*!
 * Clamp one axis of a per-view extent so @p tiles of it fit the worst-case
 * atlas extent @p cap (from u_tiling_compute_system_atlas()).
 *
 * For a view size taken from a rendering mode, content within the worst case
 * across the modes holds by construction; a request outside it means the
 * caller combined one mode's view size with another mode's grid (a 2D view on
 * a 2x1 grid asked for 7680x2160 against a 3840x2160 cap in the field). The
 * renderer atlas never shrinks (#602), so growing for it would keep the
 * oversized allocation for the rest of the session: clamp instead.
 *
 * @p tiles == 0 or @p cap == 0 (unknown) leaves @p inout_view alone. The
 * result is never 0.
 *
 * @return true when @p inout_view was clamped.
 */
static inline bool
u_tiling_clamp_view_to_atlas_cap(uint32_t tiles, uint32_t cap, uint32_t *inout_view)
{
	if (inout_view == NULL || tiles == 0 || cap == 0) {
		return false;
	}
	if ((uint64_t)tiles * *inout_view <= cap) {
		return false;
	}
	uint32_t v = cap / tiles;
	*inout_view = v > 0 ? v : 1;
	return true;
}

#ifdef __cplusplus
}
#endif
