// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native OpenGL compositor — direct GL rendering, no interop.
 *
 * Pipeline: App (OpenGL) -> native GL compositor -> window
 * Platforms: Windows (WGL), Android (EGL), macOS (CGL)
 *
 * @author David Fattal
 * @ingroup comp_gl
 */

#pragma once

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_defines.h"
#include "util/comp_texture_target.h" // ADR-060: comp_texture_target_info / _state

#ifdef __cplusplus
extern "C" {
#endif

struct xrt_device;
struct xrt_system_devices;
struct xrt_system_compositor_info;
struct xrt_rect;

/*!
 * Create a native OpenGL compositor.
 *
 * @param xdev                   Head device.
 * @param window_handle          Platform window handle (HWND on Windows, NULL to create own).
 * @param gl_context             Platform GL context (HGLRC on Windows, EGLContext on Android, CGLContextObj on macOS).
 * @param gl_display             Platform display (HDC on Windows, EGLDisplay on Android, NULL on macOS).
 * @param dp_factory_gl          Display processor factory (may be NULL).
 * @param dp_factory_d3d11       #2317 P3: the D3D11 display-processor factory the D3D11 hub
 *                               weaves with under `DXR_HUB=1` (Windows; may be NULL, which
 *                               the hub refuses as `dp_refused_scanout`). Ignored elsewhere.
 * @param shared_texture_handle  D3D11 shared texture HANDLE for offscreen mode (Windows only, may be NULL).
 * @param transparent_background Request transparent desktop composition. On Windows the
 *                               compositor switches to a DComp + WGL_NV_DX_interop2 present
 *                               path; falls back to opaque WGL SwapBuffers if the GPU/driver
 *                               doesn't expose interop.
 * @param display_screen_left    Display top-left X in OS screen coords (from xsysc->info,
 *                               populated by the vendor plug-in iface). 0 = primary.
 *                               Used only on Windows for self-owned window positioning.
 * @param display_screen_top     Display top-left Y in OS screen coords. 0 = primary.
 * @param texture_target         ADR-060 texture target binding (XR_DXR_win32_window_binding v9,
 *                               #2721), or NULL. Windows only, and only meaningful with
 *                               @p shared_texture_handle AND @p window_handle: the GL tier
 *                               needs a window for its WGL device context, so a bound
 *                               session that drops windowHandle is not honoured here.
 * @param out_xcn                Output native compositor.
 * @return XRT_SUCCESS or error.
 *
 * @ingroup comp_gl
 */
xrt_result_t
comp_gl_compositor_create(struct xrt_device *xdev,
                          void *window_handle,
                          void *gl_context,
                          void *gl_display,
                          void *dp_factory_gl,
                          void *dp_factory_d3d11,
                          void *shared_texture_handle,
                          bool transparent_background,
                          int32_t display_screen_left,
                          int32_t display_screen_top,
                          const struct comp_texture_target_info *texture_target,
                          struct xrt_compositor_native **out_xcn);

/*
 * ADR-060 — texture target binding (XR_DXR_win32_window_binding v9), the GL
 * twin of the D3D11 / D3D12 tiers' entry points (#2721). Same contract as
 * comp_vk_native_compositor_set_texture_target and friends. Windows only.
 */

//! A frame's target (xrEndFrame when @p for_locate is false, else xrLocateViews).
void
comp_gl_compositor_set_texture_target(struct xrt_compositor *xc,
                                      bool for_locate,
                                      void *reference_window,
                                      int32_t x,
                                      int32_t y,
                                      uint32_t w,
                                      uint32_t h,
                                      uint64_t flags);

//! The locate that chained a target returned: metrics fall back to the xrEndFrame slot.
void
comp_gl_compositor_end_texture_target_locate(struct xrt_compositor *xc);

//! What the most recently woven frame used. @return false when the session is not bound.
bool
comp_gl_compositor_get_texture_target_state(struct xrt_compositor *xc, struct comp_texture_target_state *out);

/*!
 * Set system devices on a GL compositor (for qwerty debug driver etc.).
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_system_devices(struct xrt_compositor *xc, struct xrt_system_devices *xsysd);

/*!
 * Set system compositor info (display dimensions etc.).
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_sys_info(struct xrt_compositor *xc, const struct xrt_system_compositor_info *info);

/*!
 * Request display mode switch (2D/3D) via the GL display processor.
 *
 * @param xc        GL compositor base.
 * @param enable_3d true for 3D mode, false for 2D.
 * @return true if the display processor handled the request.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d);

/*!
 * ADR-062 D1: the session's window is hidden on its 3D screen (debounced; the
 * lens wish is 2D while it is). For the state tracker's events: it reports the
 * visibility-driven lens edges and answers a 3D request made while hidden
 * with a WINDOW_HIDDEN denial. False when the window is visible, untracked, or
 * @p xc is NULL. Any thread; one atomic load.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_window_hidden(struct xrt_compositor *xc);

/*!
 * ADR-062 D4 (tier 3, XR_DXR_window_visibility): the session's window
 * tracker, borrowed for the state tracker's per-poll verdict
 * (@ref u_wv_report_get). NULL when the window is untracked, on a platform
 * without a tracker, or @p xc is NULL. Valid while the compositor lives.
 *
 * @ingroup comp_gl
 */
struct u_window_visibility;
const struct u_window_visibility *
comp_gl_compositor_window_visibility(struct xrt_compositor *xc);

/*!
 * #3005: the session was demoted for its hidden window (ADR-062 D4) or
 * released; forwarded to the hub, which owns keep-tracking. App thread.
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_session_demoted(struct xrt_compositor *xc, bool demoted);

/*!
 * Select the eye-tracking control mode (MANAGED=0 / MANUAL=1) on the GL display
 * processor — the policy counterpart to @ref
 * comp_gl_compositor_request_display_mode. No-op if the DP doesn't react.
 *
 * @param xc   GL compositor base.
 * @param mode 0 = MANAGED, 1 = MANUAL.
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode);

/*!
 * Get predicted eye positions from the GL display processor.
 *
 * @param xc            GL compositor base.
 * @param out_eye_pos   Output eye positions (N-view).
 * @return true if display processor provided eye positions.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                               struct xrt_eye_positions *out_eye_pos);

/*!
 * The eye positions for a TARGET time (ADR-054 §4.1 / N6 Part 1, #2144):
 * the DP's own target-time slot when it has one (if that slot fails, this
 * compositor's ring of per-frame answers read at @p target_ns, clamped — never
 * extrapolated); a DP WITHOUT the slot gets its "latest" answer unchanged.
 *
 * @param xc          GL compositor base.
 * @param target_ns   When the pixels will be seen (monotonic ns).
 * @param out_eye_pos Output eye positions (N-view).
 * @return true if valid positions were produced.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                        int64_t target_ns,
                                        struct xrt_eye_positions *out_eye_pos);

/*!
 * ADR-047 Amendment 8 (#2305): whether the session's primary slot holds another
 * screen's DP (the window was handed to a ready screen at the home-gone bound,
 * or a stand-in serves the home), so that the eye set from
 * @ref comp_gl_compositor_get_eye_positions_at must cover the views. Stays true until the
 * update that gives the home its own DP back, a few ms after the screen list
 * names the home again. Any thread.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_slot_holds_other_screen(struct xrt_compositor *xc);

/*!
 * Get window metrics for adaptive FOV calculation.
 *
 * @param xc          GL compositor base.
 * @param out_metrics Output window metrics.
 * @return true if valid metrics were computed.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_get_window_metrics(struct xrt_compositor *xc,
                                      struct xrt_window_metrics *out_metrics);

/*!
 * @name #439 Phase 3 — XR_DXR_local_3d_zone authored-mask API (GL leg).
 * GL R8 mask textures; Tier 1/2 only (acquire_rt returns NOT_IMPLEMENTED).
 * @{
 * @ingroup comp_gl
 */
xrt_result_t
comp_gl_compositor_zone_mask_create(struct xrt_compositor *xc, uint32_t w, uint32_t h, void **out_mask);
xrt_result_t
comp_gl_compositor_zone_mask_set_whole(struct xrt_compositor *xc, void *mask, bool enable_3d);
xrt_result_t
comp_gl_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                       void *mask,
                                       uint32_t count,
                                       const struct xrt_rect *rects);
xrt_result_t
comp_gl_compositor_zone_mask_acquire_rt(
    struct xrt_compositor *xc, void *mask, void **out_texture, uint32_t *out_w, uint32_t *out_h);
xrt_result_t
comp_gl_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask);
void
comp_gl_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask);
/*! @} */

/*!
 * XR_DXR_display_zones (ADR-027): set the frame's explicit wish for the next
 * layer_commit — @p mask is the compositor-side mask state of the
 * XrLocal3DZoneMaskDXR referenced via XrDisplayZonesFrameEndInfoDXR.wishMask
 * (oxr_local_3d_zone_ext::comp_mask), or NULL to auto-derive the wish from
 * the frame's zone rects. Called by oxr on every zones frame before
 * xrt_comp_layer_commit; consumed by that commit. No-op outside zones frames.
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask);

/*!
 * Current recommended per-view render size (#439 Phase 3 Q4). Returns false if
 * unavailable.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h);

struct u_cursor_measure_request;
struct u_cursor_measure_result;
struct u_cursor_draw_request;

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): draw the cursor sprite into
 * every view tile at the NEXT layer_commit only, after the app's layers
 * (projection, quad, window-space) and before the display processor. Called by
 * the state tracker only on a frame whose locate chained
 * XrCursorDepthDrawInfoDXR and reported willDraw; a compositor never handed a
 * request does no cursor work at all.
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req);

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
comp_gl_compositor_set_cursor_measure_request(struct xrt_compositor *xc, const struct u_cursor_measure_request *req);

/*!
 * XR_DXR_cursor_depth v7: the newest finished measurement (thread-safe).
 * @return out->valid.
 */
bool
comp_gl_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out);

struct xrt_screen_list;
struct xrt_segment_metrics;
struct xrt_segment_view_routing;

/*!
 * Multi-screen M6 (ADR-047 D2 on Windows, OpenGL): hand the compositor the
 * system's screen list, so a window that spans several monitors is woven per
 * segment, each by its own screen's display processor, into the one window
 * framebuffer. Call once at session creation. @p pinned_display_id is the
 * session's `XrSessionDisplayBindingDXR` (0 = none); a pinned session is never
 * segmented. A window on the primary screen only keeps the single-DP path
 * byte for byte. The GL twin of comp_d3d11_compositor_set_screens. No-op off
 * Windows.
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_screens(struct xrt_compositor *xc,
                               const struct xrt_screen_list *list,
                               const struct xrt_system_compositor_info *info,
                               uint64_t pinned_display_id);

/*!
 * Multi-screen M3 (Windows OpenGL): the segment table the last weave took,
 * with each segment's eyes predicted NOW (the primary from the session's DP,
 * the others from their segment DP), for xrLocateViews to frame per-segment
 * views. Thread-safe against the weave. `out->count == 0` = one view set.
 *
 * @ingroup comp_gl
 */
bool
comp_gl_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out);

/*!
 * Multi-screen M3 (Windows OpenGL): which views of the next frame belong to
 * which window segment — what the app's last xrLocateViews handed out. The
 * projection pass paints each segment's views into that segment's rect of
 * every tile (a mosaic) and the segment path crops them out per screen.
 * Thread-safe.
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing);

/*!
 * #1499 / ADR-065: the most views this session can fill (its view
 * configuration, after the session-begin floor), so the runtime's own V and
 * '1' keys never move it into a mode it cannot fill - the key-path twin of the
 * xrRequestDisplayRenderingModeDXR denial. 0 = no limit (orchestrators, a
 * pinned device, service mode, DXR_MODE_FLOOR=0). Set by the state tracker at
 * xrBeginSession; read on the frame path (same thread for in-process apps).
 *
 * @ingroup comp_gl
 */
void
comp_gl_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views);

#ifdef __cplusplus
}
#endif
