// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native Vulkan compositor that renders directly without multi-compositor.
 * @author David Fattal
 * @ingroup comp_vk_native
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
struct comp_vk_native_compositor;
struct xrt_system_devices;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Create a native Vulkan compositor.
 *
 * This compositor renders directly using Vulkan without the multi-compositor,
 * following the same pattern as the D3D11 native compositor.
 *
 * @param xdev The device we are displaying to.
 * @param hwnd The window handle from XR_DXR_win32_window_binding / an NSView from
 *        XR_DXR_cocoa_window_binding / a struct comp_vk_native_xlib_handle* from
 *        XR_DXR_xlib_window_binding on desktop Linux (or NULL for own window).
 * @param vk_instance The app's VkInstance.
 * @param vk_physical_device The app's VkPhysicalDevice.
 * @param vk_device The app's VkDevice.
 * @param queue_family_index Queue family index for graphics.
 * @param queue_index Queue index within the family.
 * @param dp_factory_vk Display processor factory (xrt_dp_factory_vk_fn_t), or NULL.
 * @param dp_factory_d3d11 Display processor factory (xrt_dp_factory_d3d11_fn_t), or
 *        NULL. Windows only, and read ONLY by the #918 output-device split (VK-1,
 *        #1178): when the weave moves to the scanout adapter it stops being a
 *        Vulkan weave — the target there is a DXGI swapchain on a runtime-owned
 *        `ID3D11Device`, so the plug-in is asked for a D3D11 weaver instead. With
 *        the split off (or on any other platform) this is ignored and the session
 *        weaves through @p dp_factory_vk exactly as before.
 * @param shared_texture_handle Shared texture HANDLE for offscreen mode, or NULL.
 * @param transparent_background Request transparent (PRE_MULTIPLIED) compositeAlpha
 *        on the presented swapchain. Forwarded to the display processor as the
 *        transparency enable (set_transparent_background).
 * @param app_timeline_semaphores The app's VkDevice has VK_KHR_timeline_semaphore
 *        enabled. Read only by the VK-0 deposit (#1178) — the runtime cannot
 *        turn the feature on after device creation, and the deposit's D3D-fence
 *        sync has no correct fallback without it.
 * @param app_created_device True when the APP created the VkDevice
 *        (XR_KHR_vulkan_enable v1). Known before the compositor exists, so the
 *        weave-thread ownership decision can key on it (#2393); the later
 *        comp_vk_native_compositor_set_vk_device_origin call only logs.
 * @param app_present_timing desktop Linux: what the runtime enabled on the app's
 *        device for true present times (COMP_VK_NATIVE_PRESENT_TIMING_* bits; 0 =
 *        nothing, the wp_presentation / X11 Present feed only). Only the
 *        vulkan_enable2 path can say: there the runtime built the device.
 * @param texture_target ADR-060 texture target binding (XR_DXR_win32_window_binding
 *        v9, #2721), or NULL. Windows only, and only meaningful with
 *        @p shared_texture_handle. Its `windowless_dp_entry` is the source of
 *        the bound session's windowless primary DP (`create_dp_vk_for_screen`).
 * @param out_xc Pointer to receive the created compositor.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_compositor_create(struct xrt_device *xdev,
                                 void *hwnd,
                                 bool window_is_wayland,
                                 void *vk_instance,
                                 void *vk_physical_device,
                                 void *vk_device,
                                 uint32_t queue_family_index,
                                 uint32_t queue_index,
                                 int32_t runtime_queue_family,
                                 int32_t runtime_queue_index,
                                 void *dp_factory_vk,
                                 void *dp_factory_d3d11,
                                 void *shared_texture_handle,
                                 bool transparent_background,
                                 int32_t display_screen_left,
                                 int32_t display_screen_top,
                                 bool app_timeline_semaphores,
                                 bool app_keyed_mutex,
                                 bool app_created_device,
                                 uint32_t app_present_timing,
                                 const struct comp_texture_target_info *texture_target,
                                 struct xrt_compositor_native **out_xc);

/*
 * ADR-060 — texture target binding (XR_DXR_win32_window_binding v9), the
 * vk_native twin of the D3D11 / D3D12 tiers' entry points (#2721). A
 * shared-texture session names where its texture is drawn: a reference window
 * (or NULL = desktop px) plus a rect in its client area, device px. The
 * compositor resolves the pair at every weave, phases a WINDOWLESS primary DP
 * from it (set_present_origin) when the DP declares it can, frames the window
 * metrics to it, and reports what it used. The reference window is only read,
 * never handed to a DP. Windows only; no-ops elsewhere.
 */

/*!
 * A frame's target. @p for_locate false: from xrEndFrame — authoritative, what
 * the weave uses (an omitted struct keeps the last xrEndFrame value). @p
 * for_locate true: from xrLocateViews — frames only that locate's views (the
 * window metrics), until @ref comp_vk_native_compositor_end_texture_target_locate.
 * Ignored unless the session was created bound. @p flags are
 * XrWin32TextureTargetFrameFlagsDXR (advisory).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_texture_target(struct xrt_compositor *xc,
                                             bool for_locate,
                                             void *reference_window,
                                             int32_t x,
                                             int32_t y,
                                             uint32_t w,
                                             uint32_t h,
                                             uint64_t flags);

//! The locate that chained a target returned: metrics fall back to the xrEndFrame slot.
void
comp_vk_native_compositor_end_texture_target_locate(struct xrt_compositor *xc);

//! What the most recently woven frame used. @return false when the session is not bound.
bool
comp_vk_native_compositor_get_texture_target_state(struct xrt_compositor *xc, struct comp_texture_target_state *out);

/*!
 * Get the predicted eye positions from the display processor.
 *
 * @param xc The compositor.
 * @param out_eye_pos Output eye positions (N-view).
 *
 * @return true if eye tracking is available and positions were retrieved.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                                      struct xrt_eye_positions *out_eye_pos);

/*!
 * The eye positions for a TARGET time (ADR-054 §4.1 / N6 Part 1, #2144):
 * the DP's own target-time slot when it has one (if that slot fails, this
 * compositor's ring of per-frame answers read at @p target_ns, clamped — never
 * extrapolated); a DP WITHOUT the slot gets its "latest" answer unchanged.
 *
 * @param xc          The compositor.
 * @param target_ns   When the pixels will be seen (monotonic, e.g. the
 *                    frame's displayTime converted to os_monotonic_get_ns()).
 * @param out_eye_pos Output eye positions (N-view).
 * @return true if valid positions were produced.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                               int64_t target_ns,
                                               struct xrt_eye_positions *out_eye_pos);

/*!
 * ADR-047 Amendment 8 (#2305): whether the session's primary slot holds another
 * screen's DP (the window was handed to a ready screen at the home-gone bound,
 * or a stand-in serves the home), so that the eye set from
 * @ref comp_vk_native_compositor_get_eye_positions_at must cover the views. Stays true until the
 * update that gives the home its own DP back, a few ms after the screen list
 * names the home again. Any thread.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_slot_holds_other_screen(struct xrt_compositor *xc);

/*!
 * Get the display dimensions from the display processor.
 *
 * @param xc The compositor.
 * @param out_width_m Pointer to receive display width in meters.
 * @param out_height_m Pointer to receive display height in meters.
 *
 * @return true if dimensions are available.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_display_dimensions(struct xrt_compositor *xc,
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
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_window_metrics(struct xrt_compositor *xc,
                                              struct xrt_window_metrics *out_metrics);

/*!
 * Multi-screen M3 (ADR-047 D3): the window's segment table for per-segment
 * views — each segment's geometry, its screen's physical size and nominal
 * viewer, whether it is woven, and that screen's DP eyes (predicted now).
 *
 * Non-zero `count` only while the compositor weaves the window per screen
 * (desktop Linux, X11/XWayland, see docs/architecture/comp-segments.md);
 * everything else — a window on the primary screen only, one screen,
 * segmentation off — returns false, and the caller keeps one view set.
 * Thread-safe against the weave.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out);

/*!
 * Multi-screen M3: which views of the frame about to be committed belong to
 * which segment (what the app's last xrLocateViews handed out). The renderer
 * places each segment's views at that segment's rect in every tile, so the
 * per-segment crop hands each segment DP its OWN views. `count` 0 = one view
 * set for the whole window. Call before xrt_comp_layer_begin.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing);

/*!
 * #1499 / ADR-065: the most views this session can fill (its view
 * configuration, after the session-begin floor), so the runtime's own V and
 * '1' keys never move it into a mode it cannot fill - the key-path twin of the
 * xrRequestDisplayRenderingModeDXR denial. 0 = no limit (orchestrators, a
 * pinned device, service mode, DXR_MODE_FLOOR=0). Set by the state tracker at
 * xrBeginSession; read on the frame path (same thread for in-process apps).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views);

/*!
 * XR_DXR_depth_budget: whether this session asked for the rear depth budget.
 *
 * Latched exactly like the transparency flag, and for the same reason: the
 * background preview fetch + analysis is real per-frame work on the weave
 * thread, and it must not run for a session that never opted in. Called once,
 * right after create.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_rear_budget_requested(struct xrt_compositor *xc, bool requested);

/*!
 * #886: tell the compositor who created the VkDevice it shares with the app,
 * and whether the runtime itself injected VK_LAYER_DXR_queue_lock. Logs the
 * layer's activation route once (`#886: VK_LAYER_DXR_queue_lock route=…`:
 * injected / app-enabled / implicit / loader-env / absent). Call right after
 * comp_vk_native_compositor_create.
 *
 * @param app_created_device  vulkan_enable1 — the app created the device.
 * @param runtime_injected    the runtime named the layer at
 *                            xrCreateVulkanInstanceKHR (enable2).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_vk_device_origin(struct xrt_compositor *xc,
                                               bool app_created_device,
                                               bool runtime_injected);

/*!
 * #886: the queue-lock state resolved at create.
 *
 * @param[out] out_layer_live  VK_LAYER_DXR_queue_lock is live on the device.
 * @param[out] out_repaint     the #868 repaint is enabled.
 * @return true when the repaint shares the app's queue (layer tier).
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_queue_lock_state(struct xrt_compositor *xc, bool *out_layer_live, bool *out_repaint);

/*!
 * XR_DXR_depth_budget: the latest budget the weave thread computed.
 *
 * Read from the app's locate thread; the value is published under the runner's
 * own small lock, so a caller never sees a half-written triple.
 *
 * @return false when this session never opted in - the caller then applies the
 *         conservative default.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_rear_budget(struct xrt_compositor *xc, struct u_rear_budget_out *out);

/*!
 * XR_DXR_depth_budget v2: where this frame's content projects, canvas-
 * normalised (origin top-left), as the app reported it via XrContentBoundsDXR
 * on xrEndFrame.
 *
 * Called from the app thread; the rect reaches the render thread under the
 * runner's own lock. A non-positive extent means "unknown" and the analysis
 * falls back to the whole preview, which is exactly v1's behaviour.
 *
 * @ingroup comp_comp_vk_native
 */
void
comp_vk_native_compositor_set_content_bounds(struct xrt_compositor *xc,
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
 * @ingroup comp_comp_vk_native
 */
void
comp_vk_native_compositor_set_content_mask(struct xrt_compositor *xc,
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
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d);

/*!
 * Whether this compositor weaves: it holds a display processor, or has a factory that
 * will create one with its first target. False means the session's frames reach the
 * panel unwoven from here (e.g. the vendor plug-in's VK DP factory was refused); the
 * weave, if any, is the system compositor's (Android in-process, #1031).
 *
 * A lock-free read for status reporting; never use it to gate a DP call.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_has_weaver(struct xrt_compositor *xc);

/*!
 * ADR-062 D1: the session's window is hidden on its 3D screen (debounced; the
 * lens wish is 2D while it is). For the state tracker's events: it reports the
 * visibility-driven lens edges and answers a 3D request made while hidden
 * with a WINDOW_HIDDEN denial. False when the window is visible, untracked, or
 * @p xc is NULL. Any thread; one atomic load.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_window_hidden(struct xrt_compositor *xc);

/*!
 * ADR-062 D4 (tier 3, XR_DXR_window_visibility): the session's window
 * tracker, borrowed for the state tracker's per-poll verdict
 * (@ref u_wv_report_get). NULL when the window is untracked, on a platform
 * without a tracker, or @p xc is NULL. Valid while the compositor lives.
 *
 * @ingroup comp_vk_native
 */
struct u_window_visibility;
const struct u_window_visibility *
comp_vk_native_compositor_window_visibility(struct xrt_compositor *xc);

/*!
 * #3005: the session was demoted for its hidden window (ADR-062 D4) or
 * released; forwarded to the hub, which owns keep-tracking. App thread.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_session_demoted(struct xrt_compositor *xc, bool demoted);

/*!
 * Select the eye-tracking control mode (MANAGED=0 / MANUAL=1) on the display
 * processor — the policy counterpart to @ref
 * comp_vk_native_compositor_request_display_mode. No-op if the DP doesn't react.
 *
 * @param xc   The compositor.
 * @param mode 0 = MANAGED, 1 = MANUAL.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode);

/*!
 * Auto hardware 2D on a flat stereo submission (util/u_mono_auto_2d.h): hold
 * the panel in hardware 2D and present the flat view over the whole output with
 * no weave (@p hold), or release the hold and restore the session's own
 * hardware state. Same degrade and the same runtime hold as the desktop-Linux
 * refuse-rather-than-resample path (#1595): the frame collapses to tile 0, the
 * display processor takes its mono passthrough, and a session request made
 * while held is recorded and applied on release.
 *
 * Applied at the start of the next composed frame (the same place the #1595
 * degrade is decided). Called on transitions only.
 *
 * @return true when this compositor enacts it (desktop Linux today); false
 *         elsewhere, and the caller then leaves the session alone.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_set_mono_2d_hold(struct xrt_compositor *xc, bool hold);

/*!
 * Set the system devices for the debug GUI (needed for qwerty driver support).
 *
 * @param xc The compositor.
 * @param xsysd The system devices (may be NULL to disable qwerty support).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_system_devices(struct xrt_compositor *xc,
                                              struct xrt_system_devices *xsysd);

/*!
 * Set system compositor info (display dimensions, nominal viewer position, etc.).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_sys_info(struct xrt_compositor *xc,
                                        const struct xrt_system_compositor_info *info);

struct xrt_screen_list;

/*!
 * Multi-screen M2: hand the compositor the system's screens so a window that
 * spans several of them is woven per segment, each by its own screen's display
 * processor (ADR-047 D2). @p info is the system info @p list was built from:
 * the segment DPs come from its per-monitor DP registry, not from the
 * session-start info of @ref comp_vk_native_compositor_set_sys_info, so a
 * screen plugged in after the session started (or claimed by a plug-in a
 * display hotplug loaded later) has its entry (#2305). Both are copied.
 * @p pinned_display_id is the session's `XrSessionDisplayBindingDXR`
 * (0 = none); a pinned session is never segmented.
 * Desktop Linux X11/XWayland only; a no-op elsewhere.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_screens(struct xrt_compositor *xc,
                                      const struct xrt_screen_list *list,
                                      const struct xrt_system_compositor_info *info,
                                      uint64_t pinned_display_id);

/*!
 * Set legacy app tile scaling flag (gates 0/1 key mode selection).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_legacy_app_tile_scaling(struct xrt_compositor *xc, bool legacy);

/*!
 * Publish the app's Wayland surface geometry (XR_DXR_wayland_surface_binding
 * spec v2, `xrSetWaylandSurfaceGeometryDXR`).
 *
 * The Wayland analogue of the XCB `query_geometry` poll, pushed instead of
 * pulled because there is nothing to poll: a wl_surface has no intrinsic size,
 * the WSI reports `currentExtent == UINT32_MAX`, and the buffer the compositor
 * attaches is what DEFINES the surface. Only the app has seen the
 * `xdg_toplevel.configure`. Position is NOT part of this call — that still
 * comes from the compositor-side geometry service (ADR-033).
 *
 * De-duplicated: the next `begin_frame` compares against the live swapchain
 * size and only then re-creates it. Safe to call every frame, and safe to call
 * from a different thread than the render thread (guarded by the compositor
 * mutex).
 *
 * @param xc          A vk_native compositor.
 * @param width       Surface width in pixels, must be non-zero.
 * @param height      Surface height in pixels, must be non-zero.
 * @param refresh_mhz `wl_output.mode` refresh in milli-hertz, 0 = leave alone.
 *
 * @return false when this session has no app-provided Wayland surface (or the
 *         build has no Wayland support), in which case nothing was recorded.
 */
bool
comp_vk_native_compositor_set_wayland_surface_geometry(struct xrt_compositor *xc,
                                                       uint32_t width,
                                                       uint32_t height,
                                                       uint32_t refresh_mhz);

/*!
 * Phase-snap a proposed window top-left through the display processor
 * (XR_DXR_weave `xrWeaveSnapWindowRectDXR`, runtime#1588).
 *
 * The window owner intercepts its own drag and asks here where the window may
 * LAND; the DP answers with the nearest interlace-phase-aligned position. The
 * lens pitch and slant never cross the boundary (ADR-019) — the runtime passes
 * two points and reads back one.
 *
 * Coordinates are DEVICE pixels, and this entry point passes the app's own
 * desktop-absolute ones straight through. That is not a frame choice the
 * runtime makes on the app's behalf: the slot uses only `target - origin`, so
 * any frame works as long as BOTH points are in it, and converting here could
 * only introduce the one error that matters - a mismatch between the two
 * arguments. Device pixels DO matter: translation cancels, a scale factor does
 * not. See @ref xrt_display_processor_vk::snap_window_rect.
 *
 * Only the top-left is snapped; the caller keeps the size.
 *
 * @param      xc        A vk_native compositor.
 * @param      origin_x  Drag-start window left, absolute screen px.
 * @param      origin_y  Drag-start window top, absolute screen px.
 * @param      target_x  Proposed window left, absolute screen px.
 * @param      target_y  Proposed window top, absolute screen px.
 * @param[out] out_x     Snapped left; always written (identity on no support).
 * @param[out] out_y     Snapped top; always written (identity on no support).
 *
 * @return true when the DP actually snapped. false means no DP, no
 *         `snap_window_rect` slot (sim_display, any pre-#1588 plug-in) or a DP
 *         that declined — and then out_x/out_y are the target unchanged, so the
 *         caller can use them either way.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_snap_window_rect(struct xrt_compositor *xc,
                                           int32_t origin_x,
                                           int32_t origin_y,
                                           int32_t target_x,
                                           int32_t target_y,
                                           int32_t *out_x,
                                           int32_t *out_y);

/*!
 * Get the vk_bundle from a VK native compositor (for sub-modules).
 *
 * @ingroup comp_vk_native
 */
struct vk_bundle *
comp_vk_native_compositor_get_vk(struct comp_vk_native_compositor *c);

/*!
 * A swapchain is about to destroy these images (#1782).
 *
 * Caches keyed by VkImage must drop them before a new image can reuse the
 * handle value; the compositor forgets them at the start of its next
 * window-space pass. Callable from any thread.
 */
void
comp_vk_native_compositor_swapchain_images_destroyed(struct comp_vk_native_compositor *c,
                                                     const VkImage *images,
                                                     uint32_t count);

/*!
 * #886: an app swapchain of @p image_count images was created — the guard
 * that logs (once, never acts) when the queue-lock layer's per-call
 * serialisation applies to a vulkan_enable1 app on a single-queue GPU.
 */
void
comp_vk_native_compositor_note_app_swapchain(struct comp_vk_native_compositor *c, uint32_t image_count);

/*!
 * #2095 / ADR-055: wait (bounded) for the last chained in-process weave that
 * reads image @p index of @p xsc — every image when @p index is UINT32_MAX —
 * to retire on the GPU. No-op when nothing chained ever read it or it has
 * already retired, which is the common case; a timeout WARNs (throttled) and
 * returns. Any thread: xrWaitSwapchainImage and swapchain destroy call it
 * from the app thread while the weave thread commits.
 */
void
comp_vk_native_compositor_wait_swapchain_read(struct comp_vk_native_compositor *c,
                                              struct xrt_swapchain *xsc,
                                              uint32_t index);

/*!
 * Get the queue family index from a VK native compositor (for sub-modules).
 *
 * @ingroup comp_vk_native
 */
uint32_t
comp_vk_native_compositor_get_queue_family(struct comp_vk_native_compositor *c);

//! VK_EXT_present_timing + VK_KHR_present_id2 (features on) and the instance's
//! VK_KHR_get_surface_capabilities2 are enabled on the app's device.
#define COMP_VK_NATIVE_PRESENT_TIMING_ENABLED (1u << 0)
//! VK_KHR_calibrated_timestamps is enabled on the app's device.
#define COMP_VK_NATIVE_PRESENT_TIMING_CALIBRATED (1u << 1)

/*!
 * The present-timing bits passed to @ref comp_vk_native_compositor_create
 * (for the target, which reads them when it creates a swapchain).
 *
 * @ingroup comp_vk_native
 */
uint32_t
comp_vk_native_compositor_get_present_timing(struct comp_vk_native_compositor *c);

/*
 * XR_DXR_local_3d_zone — authored 2D/3D mask consumer, VK leg.
 * Contracts + scoping (the composite consumer rides with Phase 3 — handle
 * apps have no 2D source before the xrEndFrame 2D layer):
 * docs/roadmap/unified-2d-3d-crossapi-impl.md §4.
 *
 * STUBS until that leg lands — all return XRT_ERROR_NOT_IMPLEMENTED and the
 * oxr caps query reports supported = false for VK sessions until then.
 * NOTE: unlike the D3D11/D3D12 guards, XRT_HAVE_VK_NATIVE_COMPOSITOR is
 * defined on every platform, so these must stay real (linkable) symbols.
 */

/*!
 * Create the compositor-side mask state (R8_UNORM image, w×h client px).
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_compositor_zone_mask_create(struct xrt_compositor *xc,
                                           uint32_t w, uint32_t h,
                                           void **out_mask);

/*!
 * Tier 1 — fill the whole mask: all-3D (enable_3d) or all-2D.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_compositor_zone_mask_set_whole(struct xrt_compositor *xc,
                                              void *mask,
                                              bool enable_3d);

/*!
 * Tier 2 — rasterize client-window-pixel rects as the 3D region.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                              void *mask,
                                              uint32_t count,
                                              const struct xrt_rect *rects);

/*!
 * Tier 3 — hand back the VkImage + VkImageView for freeform app drawing
 * (the compositor shares the app's VkDevice; same-queue submission order is
 * the sync contract).
 *
 * @param out_image      Receives a VkImage (as void*).
 * @param out_image_view Receives a VkImageView (as void*).
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_compositor_zone_mask_acquire_rt(struct xrt_compositor *xc,
                                               void *mask,
                                               void **out_image,
                                               void **out_image_view,
                                               uint32_t *out_w,
                                               uint32_t *out_h);

/*!
 * Stage the mask's current contents for the next frame submission.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask);

/*!
 * Destroy the compositor-side mask state.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask);

/*!
 * XR_DXR_display_zones (ADR-027): set the frame's explicit wish for the next
 * layer_commit — @p mask is the compositor-side mask state of the
 * XrLocal3DZoneMaskDXR referenced via XrDisplayZonesFrameEndInfoDXR.wishMask
 * (oxr_local_3d_zone_ext::comp_mask), or NULL to auto-derive the wish from
 * the frame's zone rects. Called by oxr on every zones frame before
 * xrt_comp_layer_commit; consumed by that commit. No-op outside zones frames.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask);

/*!
 * #439 Phase 3 Q4 — current recommended per-view render size (renderer view
 * dims, recomputed each frame from the effective canvas). The oxr frame-end
 * poll fires XrEventDataLocal3DZoneViewSizeChangedDXR when this changes.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h);

struct u_cursor_measure_request;
struct u_cursor_measure_result;
struct u_cursor_draw_request;

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): draw the cursor sprite into
 * every view tile at the NEXT layer_commit only, after the layers the atlas
 * pass composes and before the display processor. Called by the state
 * tracker only on a frame whose locate chained XrCursorDepthDrawInfoDXR and
 * reported willDraw; a compositor never handed a request does no cursor work.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req);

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
comp_vk_native_compositor_set_cursor_measure_request(struct xrt_compositor *xc, const struct u_cursor_measure_request *req);

/*!
 * XR_DXR_cursor_depth v7: the newest finished measurement (thread-safe).
 * @return out->valid.
 */
bool
comp_vk_native_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out);

#ifdef __cplusplus
}
#endif
