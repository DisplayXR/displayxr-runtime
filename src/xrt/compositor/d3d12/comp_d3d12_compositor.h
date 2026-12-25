// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native D3D12 compositor that bypasses Vulkan entirely.
 * @author David Fattal
 * @ingroup comp_d3d12
 */

#pragma once

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_display_metrics.h"
#include "util/u_rear_budget.h" // XR_DXR_depth_budget: struct u_rear_budget_out
#include "util/comp_texture_target.h" // ADR-060: comp_texture_target_info / _state

// Forward declarations
struct comp_d3d12_compositor;
struct xrt_system_devices;
struct u_cursor_measure_request;
struct u_cursor_measure_result;
struct u_cursor_draw_request;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * #2362: wait out a hub-route frame whose CPU idle-wait was deferred (an app
 * release fence was consumed). Call before releasing anything the last frame's
 * GPU work may still read (swapchain images). Free when nothing is pending.
 */
void
comp_d3d12_compositor_drain_deferred(struct comp_d3d12_compositor *c);

/*!
 * #2362: the app's currently published release-fence value, for the swapchain
 * to record at xrReleaseSwapchainImage; 0 when no fence is consumed.
 */
uint64_t
comp_d3d12_compositor_sample_release_value(struct comp_d3d12_compositor *c);

/*!
 * Create a native D3D12 compositor.
 *
 * This compositor renders directly using D3D12 without any Vulkan involvement.
 *
 * @param xdev The device we are displaying to.
 * @param hwnd The window handle from XR_DXR_win32_window_binding (or NULL for fullscreen).
 * @param shared_texture_handle Shared texture handle from XR_DXR_win32_window_binding (or NULL).
 * @param d3d12_device The D3D12 device from the application's graphics binding (ID3D12Device*).
 * @param d3d12_command_queue The D3D12 command queue from the graphics binding (ID3D12CommandQueue*).
 * @param dp_factory_d3d12 Display processor factory (xrt_dp_factory_d3d12_fn_t), or NULL.
 * @param dp_factory_d3d11 D3D11 display processor factory (xrt_dp_factory_d3d11_fn_t),
 *                         or NULL — consumed only by the #1264 heavy-d3d12 reroute,
 *                         whose d3d11 fill arm asks the plug-in for a D3D11 weaver.
 *                         NULL simply keeps the reroute off.
 * @param transparent_background When true (and hwnd != NULL), bind the swapchain via
 *                               DirectComposition with ALPHA_MODE_PREMULTIPLIED for
 *                               desktop transparency. Otherwise opaque (#163 default).
 * @param display_screen_left Display top-left X in OS screen coords (from xsysc->info,
 *                            populated by the vendor plug-in iface). 0 = primary.
 * @param display_screen_top  Display top-left Y in OS screen coords. 0 = primary.
 * @param out_xc Pointer to receive the created compositor.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @param windowless_dp_entry #2370: the session screen's DP registry entry
 *        (`const struct xrt_dp_registry_entry *`, owned by the system
 *        compositor info) — the source of the hub's windowless DP when a
 *        texture session takes the client-presents strategy (`DXR_HUB=1`).
 *        NULL keeps every texture session on this tier's own legs. Also the
 *        source of a bound texture session's own windowless primary DP
 *        (ADR-060, `create_dp_d3d12_for_screen`).
 * @param texture_target ADR-060 texture target binding (XR_DXR_win32_window_binding
 *        v9, #2382), or NULL. Only meaningful with @p shared_texture_handle.
 *
 * @ingroup comp_d3d12
 */
xrt_result_t
comp_d3d12_compositor_create(struct xrt_device *xdev,
                             void *hwnd,
                             void *shared_texture_handle,
                             void *d3d12_device,
                             void *d3d12_command_queue,
                             void *dp_factory_d3d12,
                             void *dp_factory_d3d11,
                             bool transparent_background,
                             int32_t display_screen_left,
                             int32_t display_screen_top,
                             const void *windowless_dp_entry,
                             const struct comp_texture_target_info *texture_target,
                             struct xrt_compositor_native **out_xc);

/*
 * ADR-060 — texture target binding (XR_DXR_win32_window_binding v9), the D3D12
 * twin of the D3D11 tier's entry points (#2382). A shared-texture session
 * names where its texture is drawn: a reference window (or NULL = desktop px)
 * plus a rect in its client area, device px. The compositor resolves the pair
 * at every weave, phases a WINDOWLESS primary DP from it (set_present_origin)
 * when the DP declares it can, frames the window metrics to it, and reports
 * what it used. The reference window is only read, never handed to a DP.
 */

/*!
 * A frame's target. @p for_locate false: from xrEndFrame — authoritative, what
 * the weave uses (an omitted struct keeps the last xrEndFrame value). @p
 * for_locate true: from xrLocateViews — frames only that locate's views (the
 * window metrics), until @ref comp_d3d12_compositor_end_texture_target_locate.
 * Ignored unless the session was created bound. @p flags are
 * XrWin32TextureTargetFrameFlagsDXR (advisory).
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_texture_target(struct xrt_compositor *xc,
                                         bool for_locate,
                                         void *reference_window,
                                         int32_t x,
                                         int32_t y,
                                         uint32_t w,
                                         uint32_t h,
                                         uint64_t flags);

//! The locate that chained a target returned: metrics fall back to the xrEndFrame slot.
void
comp_d3d12_compositor_end_texture_target_locate(struct xrt_compositor *xc);

//! What the most recently woven frame used. @return false when the session is not bound.
bool
comp_d3d12_compositor_get_texture_target_state(struct xrt_compositor *xc, struct comp_texture_target_state *out);

struct comp_tpr_session;
//! XR_DXR_win32_window_binding v10: the session's present-report state, NULL
//! when it is not a shared-texture session (or DXR_TEXTURE_PRESENT_REPORT=0).
struct comp_tpr_session *
comp_d3d12_compositor_get_texture_present_report(struct xrt_compositor *xc);

/*!
 * Get the predicted eye positions from the display processor.
 *
 * @param xc The compositor.
 * @param out_eye_pos Output eye positions (N-view).
 *
 * @return true if eye tracking is available and positions were retrieved.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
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
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                           int64_t target_ns,
                                           struct xrt_eye_positions *out_eye_pos);

/*!
 * Get the display dimensions from the display processor.
 *
 * @param xc The compositor.
 * @param out_width_m Pointer to receive display width in meters.
 * @param out_height_m Pointer to receive display height in meters.
 *
 * @return true if dimensions are available.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_display_dimensions(struct xrt_compositor *xc,
                                              float *out_width_m,
                                              float *out_height_m);

/*!
 * Get window metrics for adaptive FOV and eye position adjustment.
 *
 * @param xc The compositor.
 * @param[out] out_metrics Pointer to receive the computed window metrics.
 *
 * @return true if valid window metrics are available.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_window_metrics(struct xrt_compositor *xc,
                                          struct xrt_window_metrics *out_metrics);

/*!
 * XR_DXR_depth_budget: whether this session asked for the rear depth budget.
 *
 * Latched exactly like the transparency flag, and for the same reason: the
 * background preview fetch + analysis is real per-frame work on the render
 * thread, and it must not run for a session that never opted in.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_rear_budget_requested(struct xrt_compositor *xc, bool requested);

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): draw the cursor sprite into
 * every view tile at the NEXT layer_commit only, after the app's layers and
 * before the display processor. Called by the state tracker only on a frame
 * whose locate chained XrCursorDepthDrawInfoDXR and reported willDraw; a
 * compositor never handed a request does no cursor work at all.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req);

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
comp_d3d12_compositor_set_cursor_measure_request(struct xrt_compositor *xc, const struct u_cursor_measure_request *req);

/*!
 * XR_DXR_cursor_depth v7: the newest finished measurement (thread-safe).
 * @return out->valid.
 */
bool
comp_d3d12_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out);

/*!
 * XR_DXR_depth_budget: the latest budget the render thread computed.
 *
 * @return false when this session never opted in - the caller then applies the
 *         conservative default.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_rear_budget(struct xrt_compositor *xc, struct u_rear_budget_out *out);

/*!
 * XR_DXR_depth_budget v2: where this frame's content projects, canvas-
 * normalised (origin top-left), as the app reported it via XrContentBoundsDXR
 * on xrEndFrame.
 *
 * Called from the app thread; the rect reaches the render thread under the
 * runner's own lock. A non-positive extent means "unknown" and the analysis
 * falls back to the whole preview, which is exactly v1's behaviour.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_content_bounds(struct xrt_compositor *xc,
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
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_content_mask(struct xrt_compositor *xc,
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
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d);

/*!
 * ADR-062 D1: the session's window is hidden on its 3D screen (debounced; the
 * lens wish is 2D while it is). For the state tracker's events: it reports the
 * visibility-driven lens edges and answers a 3D request made while hidden
 * with a WINDOW_HIDDEN denial. False when the window is visible, untracked, or
 * @p xc is NULL. Any thread; one atomic load.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_window_hidden(struct xrt_compositor *xc);

/*!
 * ADR-062 D4 (tier 3, XR_DXR_window_visibility): the session's window
 * tracker, borrowed for the state tracker's per-poll verdict
 * (@ref u_wv_report_get). NULL when the window is untracked, on a platform
 * without a tracker, or @p xc is NULL. Valid while the compositor lives.
 *
 * @ingroup comp_d3d12
 */
struct u_window_visibility;
const struct u_window_visibility *
comp_d3d12_compositor_window_visibility(struct xrt_compositor *xc);

/*!
 * #3005: the session was demoted for its hidden window (ADR-062 D4) or
 * released; forwarded to the hub, which owns keep-tracking. App thread.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_session_demoted(struct xrt_compositor *xc, bool demoted);

/*!
 * #2639: true when the D3D11 hub this session is rerouted through runs a legacy
 * session's automatic 2D. xrLocateViews then keeps the per-eye view set
 * whenever the DP reports a collapsed one. Any thread.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_legacy_auto_2d_on(struct xrt_compositor *xc);

/*!
 * Multi-screen M6 (ADR-047 D2 on Windows, D3D12): hand the compositor the
 * system's screen list, so a window that spans several monitors is woven per
 * segment, each by its own screen's display processor, into the one back
 * buffer. Call once at session creation. @p pinned_display_id is the session's
 * `XrSessionDisplayBindingDXR` (0 = none); a pinned session is never
 * segmented. A window on the primary screen only keeps the single-DP path
 * byte for byte. The D3D12 twin of comp_d3d11_compositor_set_screens.
 *
 * @ingroup comp_d3d12
 */
struct xrt_screen_list;
void
comp_d3d12_compositor_set_screens(struct xrt_compositor *xc,
                                  const struct xrt_screen_list *list,
                                  const struct xrt_system_compositor_info *info,
                                  uint64_t pinned_display_id);

/*!
 * Multi-screen M3 (Windows D3D12): the segment table the last weave took, with
 * each segment's eyes predicted NOW (the primary from the session's DP, the
 * others from their segment DP), for xrLocateViews to frame per-segment
 * views. Thread-safe against the weave. `out->count == 0` = one view set.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out);

/*!
 * Multi-screen M3 (Windows D3D12): which views of the next frame belong to
 * which window segment — what the app's last xrLocateViews handed out. The
 * renderer paints each segment's views into that segment's rect of every tile
 * (a mosaic) and the segment path crops them out per screen. Thread-safe.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing);

/*!
 * #1499 / ADR-065: the most views this session can fill (its view
 * configuration, after the session-begin floor), so the runtime's own V and
 * '1' keys never move it into a mode it cannot fill - the key-path twin of the
 * xrRequestDisplayRenderingModeDXR denial. 0 = no limit (orchestrators, a
 * pinned device, service mode, DXR_MODE_FLOOR=0). Set by the state tracker at
 * xrBeginSession; read on the frame path (same thread for in-process apps).
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views);

/*!
 * Select the eye-tracking control mode (MANAGED=0 / MANUAL=1) on the display
 * processor — the policy counterpart to @ref
 * comp_d3d12_compositor_request_display_mode. No-op if the DP doesn't react.
 *
 * @param xc The compositor.
 * @param mode 0 = MANAGED, 1 = MANUAL.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode);

/*!
 * Set the system devices for the debug GUI (needed for qwerty driver support).
 *
 * @param xc The compositor.
 * @param xsysd The system devices (may be NULL to disable qwerty support).
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_system_devices(struct xrt_compositor *xc,
                                          struct xrt_system_devices *xsysd);

/*!
 * Set the legacy app tile scaling flag for the compositor.
 *
 * When true, the compositor keeps view dimensions fixed at the compromise scale.
 *
 * @param xc The compositor.
 * @param legacy true if legacy app tile scaling is active.
 * @param scale_x Compromise view scale X (e.g. 0.5 for SBS).
 * @param scale_y Compromise view scale Y (e.g. 1.0 for SBS).
 * @param view_w Recommended per-view width in pixels (from oxr_system_fill_in).
 * @param view_h Recommended per-view height in pixels (from oxr_system_fill_in).
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_set_legacy_app_tile_scaling(struct xrt_compositor *xc,
                                                   bool legacy,
                                                   float scale_x,
                                                   float scale_y,
                                                   uint32_t view_w,
                                                   uint32_t view_h);

/*
 * XR_DXR_local_3d_zone — authored 2D/3D mask consumer, D3D12 leg (#439).
 * Contracts + the D3D11 porting reference:
 * docs/roadmap/unified-2d-3d-crossapi-impl.md §3.
 */

/*!
 * Create the compositor-side mask state (R8_UNORM resource, w×h client px).
 *
 * @ingroup comp_d3d12
 */
xrt_result_t
comp_d3d12_compositor_zone_mask_create(struct xrt_compositor *xc,
                                       uint32_t w, uint32_t h,
                                       void **out_mask);

/*!
 * Tier 1 — fill the whole mask: all-3D (enable_3d) or all-2D.
 *
 * @ingroup comp_d3d12
 */
xrt_result_t
comp_d3d12_compositor_zone_mask_set_whole(struct xrt_compositor *xc,
                                          void *mask,
                                          bool enable_3d);

/*!
 * Tier 2 — rasterize client-window-pixel rects as the 3D region.
 *
 * @ingroup comp_d3d12
 */
xrt_result_t
comp_d3d12_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                          void *mask,
                                          uint32_t count,
                                          const struct xrt_rect *rects);

/*!
 * Tier 3 — hand back the ID3D12Resource* for freeform app drawing (the app
 * creates its own RTV; same-queue submission order is the sync contract).
 *
 * @param out_resource Receives an ID3D12Resource* (as void*).
 *
 * @ingroup comp_d3d12
 */
xrt_result_t
comp_d3d12_compositor_zone_mask_acquire_rt(struct xrt_compositor *xc,
                                           void *mask,
                                           void **out_resource,
                                           uint32_t *out_w,
                                           uint32_t *out_h);

/*!
 * Stage the mask's current contents for the next frame submission.
 *
 * @ingroup comp_d3d12
 */
xrt_result_t
comp_d3d12_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask);

/*!
 * Destroy the compositor-side mask state.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask);

/*!
 * XR_DXR_display_zones (ADR-027): set the frame's explicit wish for the next
 * layer_commit — @p mask is the compositor-side mask state of the
 * XrLocal3DZoneMaskDXR referenced via XrDisplayZonesFrameEndInfoDXR.wishMask
 * (oxr_local_3d_zone_ext::comp_mask), or NULL to auto-derive the wish from
 * the frame's zone rects. Called by oxr on every zones frame before
 * xrt_comp_layer_commit; consumed by that commit. No-op outside zones frames.
 *
 * @ingroup comp_d3d12
 */
void
comp_d3d12_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask);

/*!
 * Current recommended per-view render size (#439 Phase 3 Q4). Polled at frame
 * end so oxr can fire XrEventDataLocal3DZoneViewSizeChangedDXR when a mask /
 * Local2D activation or window resize changes it. Returns false if unavailable.
 *
 * @ingroup comp_d3d12
 */
bool
comp_d3d12_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h);

#ifdef __cplusplus
}
#endif
