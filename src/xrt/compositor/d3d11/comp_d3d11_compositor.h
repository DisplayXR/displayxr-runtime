// Copyright 2024-2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native D3D11 compositor that bypasses Vulkan entirely.
 * @author David Fattal
 * @ingroup comp_d3d11
 */

#pragma once

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_display_metrics.h"
#include "util/u_rear_budget.h"
#include "util/comp_texture_target.h" // ADR-060: comp_texture_target_info / _state

// Forward declarations
struct comp_d3d11_compositor;
struct xrt_system_devices;
struct u_cursor_measure_request;
struct u_cursor_measure_result;
struct u_cursor_draw_request;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Create a native D3D11 compositor.
 *
 * This compositor renders directly using D3D11 without any Vulkan involvement,
 * solving interop issues on Intel integrated GPUs where importing D3D11 textures
 * into Vulkan fails with VK_ERROR_FORMAT_NOT_SUPPORTED.
 *
 * @param xdev The device we are displaying to.
 * @param hwnd The window handle from XR_DXR_win32_window_binding (or NULL for fullscreen).
 * @param d3d11_device The D3D11 device from the application's graphics binding.
 * @param dp_factory_d3d11 Display processor factory (xrt_dp_factory_d3d11_fn_t), or NULL.
 * @param transparent_background When true (and hwnd != NULL), bind the swapchain via
 *                               DirectComposition with ALPHA_MODE_PREMULTIPLIED for
 *                               desktop transparency. Otherwise opaque (#163 default).
 * @param display_screen_left Display top-left X in OS screen coords (from xsysc->info,
 *                            populated by the vendor plug-in iface). 0 = primary.
 * @param display_screen_top  Display top-left Y in OS screen coords. 0 = primary.
 * @param texture_target ADR-060 texture target binding (XR_DXR_win32_window_binding
 *                       v9), or NULL. Only meaningful with @p shared_texture_handle.
 * @param out_xc Pointer to receive the created compositor.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_compositor_create(struct xrt_device *xdev,
                             void *hwnd,
                             void *d3d11_device,
                             void *dp_factory_d3d11,
                             void *shared_texture_handle,
                             bool transparent_background,
                             int32_t display_screen_left,
                             int32_t display_screen_top,
                             const struct comp_texture_target_info *texture_target,
                             struct xrt_compositor_native **out_xc);

/*
 * ADR-060 — texture target binding (XR_DXR_win32_window_binding v9).
 *
 * A shared-texture session names where its texture is drawn: a reference
 * window (or NULL = desktop px) plus a rect in its client area, device px. The
 * compositor resolves the pair at every weave, phases a WINDOWLESS primary DP
 * from it (set_present_origin), frames the window metrics to it, and segments
 * it across screens. The reference window is only read, never handed to a DP.
 */

/*!
 * A frame's target. @p for_locate false: from xrEndFrame — authoritative, what
 * the weave uses (an omitted struct keeps the last xrEndFrame value). @p
 * for_locate true: from xrLocateViews — frames only that locate's views (the
 * window metrics), until @ref comp_d3d11_compositor_end_texture_target_locate.
 * Ignored unless the session was created bound. @p flags are
 * XrWin32TextureTargetFrameFlagsDXR (advisory).
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_texture_target(struct xrt_compositor *xc,
                                         bool for_locate,
                                         void *reference_window,
                                         int32_t x,
                                         int32_t y,
                                         uint32_t w,
                                         uint32_t h,
                                         uint64_t flags);

//! The locate that chained a target returned: metrics fall back to the xrEndFrame slot.
void
comp_d3d11_compositor_end_texture_target_locate(struct xrt_compositor *xc);

//! @return false when the session is not bound.
bool
comp_d3d11_compositor_get_texture_target_state(struct xrt_compositor *xc,
                                               struct comp_texture_target_state *out);

struct comp_tpr_session;
//! XR_DXR_win32_window_binding v10: the session's present-report state, NULL
//! when it is not a shared-texture session (or DXR_TEXTURE_PRESENT_REPORT=0).
struct comp_tpr_session *
comp_d3d11_compositor_get_texture_present_report(struct xrt_compositor *xc);

/*
 * XR_DXR_local_3d_zone — authored 2D/3D mask consumer (Phase 1 of unified
 * 2D/3D compositing, docs/roadmap/unified-2d-3d-phase1-impl.md §3–§5).
 *
 * The oxr handlers forward here; the mask expresses an arbitrary scalar 2D/3D
 * region (the Phase-0 shader's use_rect_mask = 0 path). Each function
 * takes/returns an opaque per-mask pointer owned by the compositor (an
 * R8_UNORM texture + views).
 *
 * Submission is sticky, last-submit-wins: zone_mask_submit snapshots the
 * mask and makes it THE active mask until a later submit or its destroy. The
 * mask and the 2D layer are window-sized (client-window pixels, #464); the
 * consumer composites the window region at the top-left anchor of the
 * worst-case surface and never writes beyond it.
 */

/*!
 * Create the compositor-side mask state (R8_UNORM texture, w×h client px).
 *
 * @param xc       The compositor.
 * @param w        Mask width in client-window pixels.
 * @param h        Mask height in client-window pixels.
 * @param out_mask Receives the opaque per-mask state.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_compositor_zone_mask_create(struct xrt_compositor *xc,
                                       uint32_t w, uint32_t h,
                                       void **out_mask);

/*!
 * Tier 1 — fill the whole mask: all-3D (enable_3d) or all-2D.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_compositor_zone_mask_set_whole(struct xrt_compositor *xc,
                                          void *mask,
                                          bool enable_3d);

/*!
 * Tier 2 — rasterize client-window-pixel rects as the 3D region (M=1 inside,
 * M=0 elsewhere).
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                          void *mask,
                                          uint32_t count,
                                          const struct xrt_rect *rects);

/*!
 * Tier 3 — hand back the RTV on the mask texture for freeform app drawing.
 *
 * @param out_rtv Receives an ID3D11RenderTargetView* (as void*).
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_compositor_zone_mask_acquire_rt(struct xrt_compositor *xc,
                                           void *mask,
                                           void **out_rtv,
                                           uint32_t *out_w,
                                           uint32_t *out_h);

/*!
 * Stage the mask's current contents for the next frame submission (atomic
 * with that frame's weave — spec §9 Q3).
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask);

/*!
 * Destroy the compositor-side mask state.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask);

/*!
 * Query the display processor's hardware zone grid (#224 hardware-DP leg).
 * Returns false on a legacy DP (no zone support) with grids zeroed; on true
 * the grid dims feed XrLocal3DZoneCapabilitiesDXR.hardwareZoneGridWidth/Height
 * (1×1 = global on/off panel).
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_zone_get_hw_caps(struct xrt_compositor *xc,
                                       uint32_t *out_grid_w,
                                       uint32_t *out_grid_h);

/*!
 * XR_DXR_display_zones (ADR-027): set the frame's explicit wish for the next
 * layer_commit — @p mask is the compositor-side mask state of the
 * XrLocal3DZoneMaskDXR referenced via XrDisplayZonesFrameEndInfoDXR.wishMask
 * (oxr_local_3d_zone_ext::comp_mask), or NULL to auto-derive the wish from
 * the frame's zone rects. Called by oxr on every zones frame before
 * xrt_comp_layer_commit; consumed by that commit. No-op outside zones frames.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask);

/*!
 * Current recommended per-view render size (client-window-derived when a
 * mask/Local2D is active, canvas-derived otherwise). Polled by oxr at frame
 * end to fire XrEventDataLocal3DZoneViewSizeChangedDXR on change (#439
 * Phase 3 Q4).
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h);

/*!
 * Get the predicted eye positions from the display processor.
 *
 * @param xc The compositor.
 * @param out_eye_pos Output eye positions (N-view).
 *
 * @return true if eye tracking is available and positions were retrieved.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                                  struct xrt_eye_positions *out_eye_pos);

/*!
 * The eye positions for a TARGET time (ADR-054 §4.1 / N6 Part 1, #2144):
 * the DP's own target-time slot when it has one (if that slot fails, this
 * compositor's ring of per-frame answers read at @p target_ns, clamped — never
 * extrapolated); a DP WITHOUT the slot gets its "latest" answer unchanged.
 *
 * @param xc          The compositor.
 * @param target_ns   When the pixels will be seen (monotonic ns).
 * @param out_eye_pos Output eye positions (N-view).
 * @return true if valid positions were produced.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                           int64_t target_ns,
                                           struct xrt_eye_positions *out_eye_pos);

/*!
 * ADR-047 Amendment 8 (#2305): whether the session's primary slot holds another
 * screen's DP (the window was handed to a ready screen at the home-gone bound,
 * or a stand-in serves the home), so that the eye set from
 * @ref comp_d3d11_compositor_get_eye_positions_at must cover the views. Stays true until the
 * update that gives the home its own DP back, a few ms after the screen list
 * names the home again. Any thread.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_slot_holds_other_screen(struct xrt_compositor *xc);

/*!
 * #2639: true when the hub this session weaves through runs a legacy session's
 * automatic 2D (comp_hub_d3d11_auto_2d_on). xrLocateViews then keeps the
 * per-eye view set whenever the DP reports a collapsed one. Any thread.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_legacy_auto_2d_on(struct xrt_compositor *xc);

/*!
 * Get the display dimensions from the display processor.
 *
 * @param xc The compositor.
 * @param out_width_m Pointer to receive display width in meters.
 * @param out_height_m Pointer to receive display height in meters.
 *
 * @return true if dimensions are available.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_display_dimensions(struct xrt_compositor *xc,
                                              float *out_width_m,
                                              float *out_height_m);

/*!
 * Get window metrics for adaptive FOV and eye position adjustment.
 *
 * Computes display pixel info, window client area geometry, and derived
 * physical sizes / center offsets needed for Kooima FOV correction.
 *
 * @param xc The compositor.
 * @param[out] out_metrics Pointer to receive the computed window metrics.
 *
 * @return true if valid window metrics are available.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_window_metrics(struct xrt_compositor *xc,
                                          struct xrt_window_metrics *out_metrics);

/*!
 * Multi-screen M6 (ADR-047 D2 on Windows): hand the compositor the system's
 * screen list, so a window that spans several monitors is woven per segment,
 * each by its own screen's display processor, into the one back buffer. Call
 * once at session creation. @p pinned_display_id is the session's
 * `XrSessionDisplayBindingDXR` (0 = none); a pinned session is never
 * segmented. A window on the primary screen only keeps the single-DP path
 * byte for byte.
 *
 * @ingroup comp_d3d11
 */
struct xrt_screen_list;
void
comp_d3d11_compositor_set_screens(struct xrt_compositor *xc,
                                  const struct xrt_screen_list *list,
                                  const struct xrt_system_compositor_info *info,
                                  uint64_t pinned_display_id);

/*!
 * Multi-screen M3 (Windows): the segment table the last weave took, with each
 * segment's eyes predicted NOW (the primary from the session's DP, the others
 * from their segment DP), for xrLocateViews to frame per-segment views.
 * Thread-safe against the weave. `out->count == 0` = one view set.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out);

/*!
 * Multi-screen M3 (Windows): which views of the next frame belong to which
 * window segment — what the app's last xrLocateViews handed out. The renderer
 * paints each segment's views into that segment's rect of every tile (a
 * mosaic) and the segment path crops them out per screen. Thread-safe.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing);

/*!
 * #1499 / ADR-065: the most views this session can fill (its view
 * configuration, after the session-begin floor), so the runtime's own V and
 * '1' keys never move it into a mode it cannot fill - the key-path twin of the
 * xrRequestDisplayRenderingModeDXR denial. 0 = no limit (orchestrators, a
 * pinned device, service mode, DXR_MODE_FLOOR=0). Set by the state tracker at
 * xrBeginSession; read on the frame path (same thread for in-process apps).
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views);

/*!
 * XR_DXR_depth_budget: whether this session asked for the rear depth budget.
 *
 * Latched exactly like the transparency flag, and for the same reason: the
 * background preview fetch + analysis is real per-frame work on the render
 * thread, and it must not run for a session that never opted in. Called once,
 * right after create.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_rear_budget_requested(struct xrt_compositor *xc, bool requested);

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): draw the cursor sprite into
 * every view tile at the NEXT layer_commit only, after the app's layers and
 * before the display processor. Called by the state tracker only on a frame
 * whose locate chained XrCursorDepthDrawInfoDXR and reported willDraw; a
 * compositor never handed a request does no cursor work at all.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req);

/*!
 * XR_DXR_cursor_depth v7 (ADR-046 Amendment 3): at the NEXT layer_commit only,
 * copy a cursor-sized patch out of the two outermost views of the frame's
 * first projection layer into a staging buffer; a later commit that finds the
 * copy finished (polled, never waited on) block-matches it on the CPU
 * (u_cursor_measure_run) and publishes the result. Called by the state
 * tracker only on a frame whose locate chained the measured-disparity source;
 * a compositor never handed a request allocates and copies nothing.
 */
void
comp_d3d11_compositor_set_cursor_measure_request(struct xrt_compositor *xc, const struct u_cursor_measure_request *req);

/*!
 * XR_DXR_cursor_depth v7: the newest finished measurement (thread-safe).
 * @return out->valid.
 */
bool
comp_d3d11_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out);

/*!
 * XR_DXR_depth_budget: the latest budget the render thread computed.
 *
 * Read from the app's locate thread; the value is published under the
 * compositor's own small lock, so a caller never sees a half-written triple.
 *
 * @return false when this session has no policy running (not transparent, not
 *         opted in, or the compositor is still starting) - the caller then
 *         applies the conservative default.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_get_rear_budget(struct xrt_compositor *xc, struct u_rear_budget_out *out);

/*!
 * XR_DXR_depth_budget v2: where this frame's content projects, canvas-
 * normalised (origin top-left), as the app reported it via XrContentBoundsDXR
 * on xrEndFrame.
 *
 * Called from the app thread; the rect reaches the render thread under the
 * runner's own lock. A non-positive extent means "unknown" and the analysis
 * falls back to the whole preview, which is exactly v1's behaviour.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_content_bounds(struct xrt_compositor *xc,
                                         float u0,
                                         float v0,
                                         float u1,
                                         float v1,
                                         uint64_t now_ns);

/*!
 * XR_DXR_depth_budget v3: this frame's content occupancy MASK, as the app
 * reported it via XrContentMaskDXR on xrEndFrame.
 *
 * Takes precedence over the bounds rect; a mask that is absent, all-zero or
 * stale falls back to it. The cells are copied inside the runner, under its own
 * lock - the render thread never reads app memory.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_content_mask(struct xrt_compositor *xc,
                                       const uint8_t *cells,
                                       uint32_t w,
                                       uint32_t h,
                                       uint32_t stride,
                                       float margin_normalized,
                                       uint64_t now_ns);

/*!
 * Request display mode switch (2D/3D) via display processor.
 *
 * @param xc The compositor.
 * @param enable_3d true to switch to 3D mode, false for 2D mode.
 * @return true on success.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d);

/*!
 * ADR-062 D1: the session's window is hidden on its 3D screen (debounced; the
 * lens wish is 2D while it is). For the state tracker's events: it reports the
 * visibility-driven lens edges and answers a 3D request made while hidden
 * with a WINDOW_HIDDEN denial. False when the window is visible, untracked, or
 * @p xc is NULL. Any thread; one atomic load.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_compositor_window_hidden(struct xrt_compositor *xc);

/*!
 * ADR-062 D4 (tier 3, XR_DXR_window_visibility): the session's window
 * tracker, borrowed for the state tracker's per-poll verdict
 * (@ref u_wv_report_get). NULL when the window is untracked, on a platform
 * without a tracker, or @p xc is NULL. Valid while the compositor lives.
 *
 * @ingroup comp_d3d11
 */
struct u_window_visibility;
const struct u_window_visibility *
comp_d3d11_compositor_window_visibility(struct xrt_compositor *xc);

/*!
 * #3005: the session was demoted for its hidden window (ADR-062 D4) or
 * released; forwarded to the hub, which owns keep-tracking. App thread.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_session_demoted(struct xrt_compositor *xc, bool demoted);

/*!
 * Select the eye-tracking control mode (MANAGED=0 / MANUAL=1) on the display
 * processor — the policy counterpart to @ref
 * comp_d3d11_compositor_request_display_mode. No-op if the DP doesn't react.
 *
 * @param xc The compositor.
 * @param mode 0 = MANAGED, 1 = MANUAL.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode);

/*!
 * Set the system devices for the debug GUI (needed for qwerty driver support).
 *
 * This should be called after creating the compositor when xsysd is available.
 * The debug GUI needs xsysd to route keyboard events to qwerty devices.
 *
 * @param xc The compositor.
 * @param xsysd The system devices (may be NULL to disable qwerty support).
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_system_devices(struct xrt_compositor *xc,
                                          struct xrt_system_devices *xsysd);

/*!
 * Set the legacy app tile scaling flag for the compositor.
 *
 * When true, the compositor disables direct rendering mode selection via
 * qwerty 0/1 keys and keeps view dimensions fixed at the compromise scale.
 *
 * @param xc The compositor.
 * @param legacy true if legacy app tile scaling is active.
 * @param scale_x Compromise view scale X (e.g. 0.5 for SBS).
 * @param scale_y Compromise view scale Y (e.g. 1.0 for SBS).
 * @param view_w Recommended per-view width in pixels (from oxr_system_fill_in).
 * @param view_h Recommended per-view height in pixels (from oxr_system_fill_in).
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_compositor_set_legacy_app_tile_scaling(struct xrt_compositor *xc,
                                                   bool legacy,
                                                   float scale_x,
                                                   float scale_y,
                                                   uint32_t view_w,
                                                   uint32_t view_h);

#ifdef __cplusplus
}
#endif
