// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave API entry points (issue #625).
 * @author David Fattal
 * @ingroup oxr_api
 *
 * A window-bound, synchronous weave service for present-owners (see
 * XR_DXR_weave.h and docs/roadmap/webxr-support.md §2.4 "Step 0"). The caller
 * owns its OS window and presents itself; the runtime's display processor
 * weaves a window sub-rect from a caller-supplied pre-weave SBS texture and
 * hands back a weaved shared texture + fence. The caller NEVER weaves
 * (ADR-007 / ADR-019).
 *
 * Availability: implemented only on the out-of-process (service / IPC) path —
 * the weave runs in the D3D11 service compositor on Windows and in the
 * comp_multi Vulkan weave engine on macOS (#759: IOSurface in/out, synchronous
 * completion, no fence handle). An in-process session reports
 * XR_ERROR_FEATURE_UNSUPPORTED — with ONE exception, xrWeaveSnapWindowRectDXR
 * (#1588) and its bulk form xrWeaveSnapWindowGridDXR (#1723), which are pure
 * queries on the display processor and therefore work in-process too (an X11
 * handle app owns and drags its own window, so it is the party that needs to
 * ask where the window may land).
 *
 * Desktop Linux (spec v10, #1699) carries the full service when the service is
 * built with its comp_multi weave engine (XRT_FEATURE_COMP_MULTI_WEAVE_LINUX):
 * a dma-buf input described by XrWeaveDmabufDescDXR, an optional acquire
 * sync_file, a per-frame release sync_file and a typed dma-buf output. A
 * service built without the engine answers every submit
 * XRT_ERROR_FEATURE_NOT_SUPPORTED, reported to the caller as
 * XR_ERROR_FEATURE_UNSUPPORTED (permanent, not a retry). fds passed IN become the runtime's only on
 * XR_SUCCESS; this file closes the caller's originals at the very end of a
 * successful xrWeaveSubmitDXR, after the service already holds its copies.
 * The entry points forward to thin IPC-client
 * bridges (defined in ipc_client_compositor.c); st_oxr does not pull the
 * ipc_client include path, so the symbols resolve at link time — same pattern
 * as oxr_capture.c / oxr_workspace.c.
 *
 * Connection loss (browser#103): every bridge result goes through
 * OXR_CHECK_XRET_MSG, so a dead pipe (XRT_ERROR_IPC_FAILURE) marks the session
 * lost and reports XR_ERROR_INSTANCE_LOST — after which
 * OXR_VERIFY_SESSION_NOT_LOST short-circuits every later call to
 * XR_ERROR_SESSION_LOST, exactly like xrEndFrame / xrLocateViews. A weave-only
 * present-owner is otherwise the one client in the runtime that never learns its
 * connection died.
 *
 * A service-side weave REFUSAL is deliberately NOT that: the service answers
 * XRT_ERROR_WEAVE_REFUSED over a healthy pipe (canonically the 4 ms input
 * AcquireSync timeout in comp_d3d11_service_weave_submit, retried next frame),
 * which stays a non-fatal XR_ERROR_RUNTIME_FAILURE and leaves the session usable.
 */

#include "oxr_objects.h"
#include "oxr_weave_chain.h"
#include "oxr_logger.h"
#include "oxr_xret.h"
#include "oxr_weave_latch.h"

#include "util/u_trace_marker.h"
#include "util/u_logging.h"
#include "util/u_snap_grid.h"
#include "util/u_weave_rect_parts.h"
#include "util/u_time.h" // XR_DXR_weave v23: monotonic -> XrTime

#include "oxr_api_funcs.h"
#include "oxr_api_verify.h"
#include "oxr_chain.h"
#include "oxr_weave_window.h"

#include "xrt/xrt_results.h"
#include "xrt/xrt_handles.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_weave_dmabuf.h"

#include <openxr/XR_DXR_weave.h>

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
// Desktop Linux (#1588): xrWeaveSnapWindowRectDXR is the ONE weave entry point
// an in-process session can serve, because the snap is a pure query on the
// display processor and needs no weave service at all. st_oxr already links
// comp_vk_native on this platform (see its CMakeLists).
#include "vk_native/comp_vk_native_compositor.h"
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
// macOS (ADR-050): the same pure DP query for an in-process Metal session —
// the route an app that opted OUT of the runtime-owned placement
// (XR_COCOA_WINDOW_PLACEMENT_APP_OWNED_BIT_DXR) snaps its own moves through.
#include "metal/comp_metal_compositor.h"
#endif

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// sync_file fences (XrWeaveSubmitSyncDXR / XrWeaveOutputSyncDXR): desktop Linux
// from spec v10 (#1699), Android from spec v20.
#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_ANDROID)
#define OXR_WEAVE_HAVE_SYNC_FD 1
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#endif

#ifdef OXR_HAVE_DXR_weave

// Spec v11 (#1723): the grid points are filled in place by u_snap_grid.
static_assert(sizeof(XrWeaveSnapGridPointDXR) == 2 && offsetof(XrWeaveSnapGridPointDXR, dy) == 1,
              "XrWeaveSnapGridPointDXR must be the {int8 dx, int8 dy} pair u_snap_grid writes");
static_assert(XR_WEAVE_SNAP_GRID_MAX_POINTS_DXR == U_SNAP_GRID_MAX_POINTS, "grid point bound mismatch");
// Spec v21: the present-feedback entries are copied one for one onto the wire struct.
static_assert(XR_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES_DXR == XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES,
              "present feedback entry bound mismatch");
// Spec v27: the window states cross the wire as they are.
static_assert((int)XR_WEAVE_WINDOW_STATE_WOVEN_DXR == (int)XRT_WEAVE_WINDOW_STATE_WOVEN &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_HIDDEN_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_NOT_READY_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_BUDGET_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_BUDGET &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_GONE_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_GONE &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY &&
                  (int)XR_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D_DXR == (int)XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D,
              "weave window state mismatch");
static_assert(XR_WEAVE_SNAP_GRID_MAX_AXIS_DXR == U_SNAP_GRID_MAX_AXIS, "grid axis bound mismatch");
static_assert(XR_WEAVE_SNAP_GRID_NO_DELTA_DXR == U_SNAP_GRID_NO_DELTA, "grid sentinel mismatch");
// Spec v19 (#1884): the per-screen table is the per-segment views' table.
static_assert(XR_WEAVE_MAX_SEGMENTS_DXR == XRT_MAX_SEGMENTS, "weave segment bound mismatch");
static_assert(XR_WEAVE_MAX_EYES_DXR <= ARRAY_SIZE(((struct xrt_eye_positions *)0)->eyes), "weave eye bound mismatch");

#ifdef OXR_HAVE_DXR_lift
#include "xrt/xrt_lift.h"
#include "oxr_handle.h"
#include "oxr_lift_rules.h"
//! XR_DXR_lift (ADR-042) bridge: latch the lift-flagged rects of the next submit.
xrt_result_t
comp_ipc_client_compositor_lift_weave_rects(struct xrt_compositor *xc,
                                            uint32_t count,
                                            const struct xrt_lift_weave_rect *rects);
//! XrLiftViewControlDXR -> xrt (oxr_conv.c).
XrResult
oxr_lift_view_control_from_xr(struct oxr_logger *log, const XrLiftViewControlDXR *v, struct xrt_lift_view_control *out);
bool
oxr_lift_rig_from_chain(const void *direct, const void *options, struct xrt_lift_rig *out);
#endif

// Forward decls of the IPC-bridge wrappers (defined in ipc_client_compositor.c).
struct xrt_compositor;

//! XR_DXR_weave v27: what the current window's submit did, and its empty submit.
void
comp_ipc_client_compositor_weave_window_last_state(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state);
xrt_result_t
comp_ipc_client_compositor_weave_window_submit_empty(struct xrt_compositor *xc);

//! browser#103 RC-4: the broker half of the adopt mechanism, defined in
//! ipc_client_connection.c. Same link-time-resolution pattern as the bridges
//! below — st_oxr does not pull the ipc_client include path.
xrt_result_t
ipc_client_connection_export(enum u_logging_level log_level, xrt_ipc_handle_t *out_handle);

xrt_result_t
comp_ipc_client_compositor_weave_bind_window(struct xrt_compositor *xc, uint64_t hwnd);

//! XR_DXR_weave v19 (#1884): the last weave's per-screen segment table.
xrt_result_t
comp_ipc_client_compositor_weave_get_segments(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics);

xrt_result_t
comp_ipc_client_compositor_weave_set_window_geometry(struct xrt_compositor *xc,
                                                     int32_t origin_x,
                                                     int32_t origin_y,
                                                     uint32_t client_w,
                                                     uint32_t client_h,
                                                     int32_t display_id,
                                                     const struct xrt_weave_logical_origin *logical);

xrt_result_t
comp_ipc_client_compositor_weave_submit(struct xrt_compositor *xc,
                                        xrt_graphics_buffer_handle_t in_handle,
                                        bool in_is_dxgi,
                                        int32_t rect_x,
                                        int32_t rect_y,
                                        uint32_t rect_w,
                                        uint32_t rect_h,
                                        uint32_t rect_count,
                                        const struct xrt_rect *rects,
                                        xrt_graphics_buffer_handle_t overlay_handle,
                                        bool overlay_is_dxgi,
                                        uint32_t overlay_rect_count,
                                        const struct xrt_rect *overlay_rects,
                                        bool weave_frame_first,
                                        const struct xrt_weave_atlas_layout *layout,
                                        uint32_t flat_rect_count,
                                        const struct xrt_rect *flat_rects,
                                        bool mono_in_2d,
                                        bool overlay_unchanged,
                                        float overlay_filter_strength,
                                        uint64_t input_fence_value,
                                        bool *out_have_output,
                                        uint32_t *out_width,
                                        uint32_t *out_height,
                                        uint64_t *out_fence_value,
                                        struct xrt_eye_positions *out_eyes,
                                        uint32_t *out_segment_count,
                                        uint32_t *out_lift_cursor_mask,
                                        struct xrt_weave_woven_origin *out_origin,
                                        struct xrt_weave_display_time *out_display_time);

xrt_result_t
comp_ipc_client_compositor_weave_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req);

#if defined(XRT_OS_ANDROID) || defined(XRT_OS_WINDOWS) || defined(XRT_OS_LINUX_DESKTOP)
// Spec v21 present feedback, same file + pattern as above. Android, from spec
// v22 Windows, and from spec v25 desktop Linux: the engines that act on it.
xrt_result_t
comp_ipc_client_compositor_weave_present_feedback(struct xrt_compositor *xc,
                                                  const struct xrt_weave_present_feedback *feedback);
#endif

xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_texture(struct xrt_compositor *xc,
                                                       xrt_graphics_buffer_handle_t handle,
                                                       const struct xrt_weave_cursor_sprite_texture *info);

xrt_result_t
comp_ipc_client_compositor_weave_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state);

#ifdef XRT_OS_LINUX_DESKTOP
struct xrt_weave_dmabuf_desc;
// XR_DXR_cursor_depth v10: the texture carrier as a dma-buf (desktop Linux).
xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_dmabuf(struct xrt_compositor *xc,
                                                      const struct xrt_weave_dmabuf_desc *desc,
                                                      const struct xrt_weave_cursor_sprite_texture *info);
#endif

xrt_result_t
comp_ipc_client_compositor_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                                         uint32_t rect_count,
                                                         const struct xrt_rect *screen_rects);

xrt_result_t
comp_ipc_client_compositor_weave_get_output(struct xrt_compositor *xc,
                                            bool *out_have_output,
                                            uint32_t *out_width,
                                            uint32_t *out_height,
                                            xrt_graphics_buffer_handle_t *out_handle);

xrt_result_t
comp_ipc_client_compositor_weave_get_fence(struct xrt_compositor *xc,
                                           bool *out_have_fence,
                                           xrt_graphics_sync_handle_t *out_handle);

//! XR_DXR_weave v24: the session's caller-signalled input fence (a NEW handle).
xrt_result_t
comp_ipc_client_compositor_weave_get_input_fence(struct xrt_compositor *xc,
                                                 bool *out_have_fence,
                                                 xrt_graphics_sync_handle_t *out_handle);

#ifdef XRT_OS_LINUX_DESKTOP
// Spec v10 (#1699) desktop-Linux dma-buf bridges, same file + pattern as above.
xrt_result_t
comp_ipc_client_compositor_weave_submit_dmabuf(struct xrt_compositor *xc,
                                               const struct xrt_weave_dmabuf_desc *in,
                                               const struct xrt_weave_dmabuf_desc *overlay,
                                               int acquire_fence_fd,
                                               int32_t rect_x,
                                               int32_t rect_y,
                                               uint32_t rect_w,
                                               uint32_t rect_h,
                                               uint32_t rect_count,
                                               const struct xrt_rect *rects,
                                               uint32_t overlay_rect_count,
                                               bool weave_frame_first,
                                               const struct xrt_weave_atlas_layout *layout,
                                               uint32_t flat_rect_count,
                                               const struct xrt_rect *flat_rects,
                                               bool mono_in_2d,
                                               bool overlay_unchanged,
                                               float overlay_filter_strength,
                                               int *out_release_fence_fd,
                                               bool *out_have_output,
                                               uint32_t *out_width,
                                               uint32_t *out_height,
                                               uint64_t *out_fence_value,
                                               struct xrt_eye_positions *out_eyes,
                                               struct xrt_weave_woven_origin *out_origin,
                                               struct xrt_weave_display_time *out_display_time);

xrt_result_t
comp_ipc_client_compositor_weave_get_output_dmabuf(struct xrt_compositor *xc,
                                                   bool *out_have_output,
                                                   struct xrt_weave_dmabuf_output_desc *out_desc);
#endif

#ifdef XRT_OS_ANDROID
// Spec v20 Android sync_file submit, same file + pattern as above.
xrt_result_t
comp_ipc_client_compositor_weave_submit_sync(struct xrt_compositor *xc,
                                             xrt_graphics_buffer_handle_t in_handle,
                                             int32_t rect_x,
                                             int32_t rect_y,
                                             uint32_t rect_w,
                                             uint32_t rect_h,
                                             uint32_t rect_count,
                                             const struct xrt_rect *rects,
                                             xrt_graphics_buffer_handle_t overlay_handle,
                                             uint32_t overlay_rect_count,
                                             const struct xrt_rect *overlay_rects,
                                             bool weave_frame_first,
                                             const struct xrt_weave_atlas_layout *layout,
                                             uint32_t flat_rect_count,
                                             const struct xrt_rect *flat_rects,
                                             bool mono_in_2d,
                                             bool overlay_unchanged,
                                             float overlay_filter_strength,
                                             int acquire_fence_fd,
                                             bool want_release_fence,
                                             int *out_release_fence_fd,
                                             bool *out_have_output,
                                             uint32_t *out_width,
                                             uint32_t *out_height,
                                             uint64_t *out_fence_value,
                                             struct xrt_eye_positions *out_eyes,
                                             uint32_t *out_segment_count,
                                             uint32_t *out_lift_cursor_mask,
                                             struct xrt_weave_display_time *out_display_time);
#endif

xrt_result_t
comp_ipc_client_compositor_weave_snap_window_rect(struct xrt_compositor *xc,
                                                  int32_t origin_x,
                                                  int32_t origin_y,
                                                  int32_t target_x,
                                                  int32_t target_y,
                                                  bool *out_snapped,
                                                  int32_t *out_snapped_x,
                                                  int32_t *out_snapped_y);

xrt_result_t
comp_ipc_client_compositor_weave_snap_window_grid(struct xrt_compositor *xc,
                                                  const struct u_snap_grid *grid,
                                                  int8_t *out_dxdy,
                                                  bool *out_declined);

/*!
 * Is @p kind a handle kind THIS platform can accept (spec v7, #1036)?
 * PLATFORM_DEFAULT always is — it means "resolve from the platform", which is
 * what every pre-v7 caller does implicitly.
 */
static bool
weave_handle_kind_ok(XrWeaveHandleKindDXR kind)
{
	switch (kind) {
	case XR_WEAVE_HANDLE_KIND_PLATFORM_DEFAULT_DXR: return true;
#if defined(XR_USE_PLATFORM_WIN32)
	case XR_WEAVE_HANDLE_KIND_D3D11_NT_DXR:
	case XR_WEAVE_HANDLE_KIND_D3D11_DXGI_DXR: return true;
#elif defined(XR_USE_PLATFORM_ANDROID)
	case XR_WEAVE_HANDLE_KIND_AHARDWAREBUFFER_DXR: return true;
#elif defined(XR_USE_PLATFORM_MACOS)
	case XR_WEAVE_HANDLE_KIND_IOSURFACE_DXR: return true;
#elif defined(XRT_OS_LINUX_DESKTOP)
	// Spec v10 (#1699). DMABUF additionally requires its descriptor chain and
	// OPAQUE_FD forbids one — cross-checked in xrWeaveSubmitDXR.
	case XR_WEAVE_HANDLE_KIND_DMABUF_DXR:
	case XR_WEAVE_HANDLE_KIND_OPAQUE_FD_DXR: return true;
#endif
	default: return false;
	}
}

#ifdef XRT_OS_LINUX_DESKTOP
//! DRM_FORMAT_MOD_INVALID ("implicit modifier"), spelled out: no libdrm header.
#define OXR_WEAVE_DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL

// XrWeaveOverlayDmabufDescDXR is XrWeaveDmabufDescDXR under a second structure
// type (a chain may carry a type once). Pin the layouts equal so one reader
// serves both.
static_assert(sizeof(XrWeaveOverlayDmabufDescDXR) == sizeof(XrWeaveDmabufDescDXR), "dmabuf desc layouts diverged");
static_assert(offsetof(XrWeaveOverlayDmabufDescDXR, bufferId) == offsetof(XrWeaveDmabufDescDXR, bufferId),
              "dmabuf desc layouts diverged");
static_assert(XR_WEAVE_DMABUF_MAX_PLANES_DXR == XRT_WEAVE_DMABUF_MAX_PLANES, "plane bound mismatch");

#ifdef OXR_HAVE_DXR_cursor_depth
// XrCursorDepthWeaveSpriteDmabufDescDXR (XR_DXR_cursor_depth v10) is the same
// layout under a third structure type, for the same reason.
static_assert(sizeof(XrCursorDepthWeaveSpriteDmabufDescDXR) == sizeof(XrWeaveDmabufDescDXR),
              "sprite dmabuf desc layout diverged");
static_assert(offsetof(XrCursorDepthWeaveSpriteDmabufDescDXR, fd) == offsetof(XrWeaveDmabufDescDXR, fd) &&
                  offsetof(XrCursorDepthWeaveSpriteDmabufDescDXR, drmModifier) ==
                      offsetof(XrWeaveDmabufDescDXR, drmModifier) &&
                  offsetof(XrCursorDepthWeaveSpriteDmabufDescDXR, strides) == offsetof(XrWeaveDmabufDescDXR, strides) &&
                  offsetof(XrCursorDepthWeaveSpriteDmabufDescDXR, bufferId) == offsetof(XrWeaveDmabufDescDXR, bufferId),
              "sprite dmabuf desc layout diverged");
#endif

/*!
 * Validate one v10 input descriptor and convert it (fd included) to the xrt
 * form. The fd is NOT taken here — ownership only moves on XR_SUCCESS, which
 * xrWeaveSubmitDXR settles at its very end.
 */
static bool
weave_dmabuf_from_xr(const XrWeaveDmabufDescDXR *src, struct xrt_weave_dmabuf_desc *dst, const char **why)
{
	if (src->fd < 0) {
		*why = "fd must be >= 0";
		return false;
	}
	if (src->width == 0 || src->height == 0) {
		*why = "width and height must be non-zero";
		return false;
	}
	if (src->drmFourcc == 0) {
		*why = "drmFourcc must be a DRM_FORMAT_* code";
		return false;
	}
	if (src->drmModifier == OXR_WEAVE_DRM_FORMAT_MOD_INVALID) {
		*why = "drmModifier must not be DRM_FORMAT_MOD_INVALID (resolve an implicit modifier first)";
		return false;
	}
	if (src->planeCount < 1 || src->planeCount > XR_WEAVE_DMABUF_MAX_PLANES_DXR) {
		*why = "planeCount must be 1..XR_WEAVE_DMABUF_MAX_PLANES_DXR";
		return false;
	}
	memset(dst, 0, sizeof(*dst));
	dst->fd = src->fd;
	dst->width = src->width;
	dst->height = src->height;
	dst->drm_fourcc = src->drmFourcc;
	dst->drm_modifier = src->drmModifier;
	dst->plane_count = src->planeCount;
	for (uint32_t i = 0; i < src->planeCount; i++) {
		dst->offsets[i] = src->offsets[i];
		dst->strides[i] = src->strides[i];
	}
	dst->buffer_id = src->bufferId;
	return true;
}
#endif // XRT_OS_LINUX_DESKTOP

#ifdef OXR_WEAVE_HAVE_SYNC_FD
/*!
 * The v9 contract for a caller that did not chain XrWeaveOutputSyncDXR: the
 * output must be complete when xrWeaveSubmitDXR returns, so wait the release
 * sync_file on the CPU (a sync_file polls readable once signalled), then close
 * it. Bounded at 1 s like the Android engine's own wait; a timeout is logged
 * once and the frame is still returned — the next submit's acquire covers the
 * reuse hazard on the service side.
 */
static void
weave_wait_and_close_release_fd(int fd)
{
	if (fd < 0) {
		return;
	}
	struct pollfd pfd = {.fd = fd, .events = POLLIN};
	int r;
	do {
		r = poll(&pfd, 1, 1000);
	} while (r < 0 && errno == EINTR);
	if (r == 0) {
		static bool warned = false;
		if (!warned) {
			warned = true;
			U_LOG_W("xrWeaveSubmitDXR: release fence not signalled after 1 s — returning the frame "
			        "anyway (#1699)");
		}
	}
	close(fd);
}
#endif // OXR_WEAVE_HAVE_SYNC_FD

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveBindWindowDXR(XrSession session, void *windowHandle)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveBindWindowDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);

	if (!oxr_weave_session_is_ipc(sess)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveBindWindowDXR: the weave service is only available on the "
		                 "out-of-process (service) path");
	}
	XrResult kind_res = oxr_weave_check_implicit(&log, sess);
	if (kind_res != XR_SUCCESS) {
		return kind_res;
	}

	xrt_result_t xret = comp_ipc_client_compositor_weave_bind_window(
	    &sess->xcn->base, (uint64_t)(uintptr_t)windowHandle);
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveBindWindowDXR: bind failed (xrt_result=%d)", (int)xret);
	oxr_weave_latch_implicit(sess);
	return XR_SUCCESS;
}

//! Send a bind's chained geometry, if there is one, for the window the bridges are pointed at.
static XrResult
weave_bind_geometry(struct oxr_logger *log, struct oxr_session *sess, const XrWeaveBindWindowInfoDXR *bindInfo)
{
	struct xrt_weave_window_geometry g;
	XrResult res = oxr_weave_geometry_from_chain(log, bindInfo, &g);
	if (res != XR_SUCCESS || g.valid == 0) {
		return res;
	}
	struct xrt_weave_logical_origin logical = {0};
	if (g.logical_valid != 0) {
		logical.valid = true;
		logical.x = g.logical_x;
		logical.y = g.logical_y;
		logical.scale = g.logical_scale;
	}
	xrt_result_t xret = comp_ipc_client_compositor_weave_set_window_geometry(
	    &sess->xcn->base, g.origin_x, g.origin_y, g.client_w, g.client_h, g.display_id, &logical);
	OXR_CHECK_XRET_MSG(log, sess, xret, "xrWeaveBindWindow2DXR: geometry update failed (xrt_result=%d)", (int)xret);
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveBindWindow2DXR(XrSession session, const XrWeaveBindWindowInfoDXR *bindInfo)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveBindWindow2DXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, bindInfo, XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR);

	if (!oxr_weave_session_is_ipc(sess)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveBindWindow2DXR: the weave service is only available on the "
		                 "out-of-process (service) path");
	}

	struct oxr_weave_scope scope;
	XrResult res = oxr_weave_scope_enter(&log, sess, bindInfo->next, &scope);
	if (res != XR_SUCCESS) {
		return res;
	}
	if (scope.win != NULL) {
		// Spec v27: new geometry for a window object, which is never re-bound.
		if (bindInfo->windowHandle != NULL && bindInfo->windowHandle != scope.win->window_handle) {
			res = oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                "xrWeaveBindWindow2DXR: windowHandle is not the selected window's; a new OS "
			                "window needs a new XrWeaveWindowDXR");
		} else {
			res = weave_bind_geometry(&log, sess, bindInfo);
		}
		oxr_weave_scope_leave(&scope);
		return res;
	}

	// The handle half is exactly xrWeaveBindWindowDXR (NULL is legal — Android
	// has no window handle at all and binds by geometry alone).
	xrt_result_t xret = comp_ipc_client_compositor_weave_bind_window(
	    &sess->xcn->base, (uint64_t)(uintptr_t)bindInfo->windowHandle);
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveBindWindow2DXR: bind failed (xrt_result=%d)", (int)xret);
	oxr_weave_latch_implicit(sess);

	return weave_bind_geometry(&log, sess, bindInfo);
}

/*!
 * Spec v19 (#1884, ADR-047 Amendment 4): fill a chained
 * XrWeaveOutputRectPartsDXR from the service's per-screen table of the submit
 * that just landed — every screen's eyes, and the submitted @p rects cut at
 * the seams (u_weave_rect_parts). segmentCount 0 (the window was woven by one
 * display processor, or this platform's service does not segment) leaves the
 * caller on the base eyes.
 *
 * @return XR_SUCCESS, or the lost-connection error when the fetch hit a dead
 *         pipe. Any other failure is reported as "not segmented".
 */
static XrResult
oxr_weave_fill_rect_parts(struct oxr_logger *log,
                          struct oxr_session *sess,
                          uint32_t rect_count,
                          const struct xrt_rect *rects,
                          uint32_t submit_segment_count,
                          XrWeaveOutputRectPartsDXR *out)
{
	out->segmentCount = 0;
	out->partCount = 0;
	out->generation = 0;
	memset(out->segments, 0, sizeof(out->segments));
	memset(out->parts, 0, sizeof(out->parts));
	// The submit's own reply says whether this weave was per screen (legacy
	// single-rect submits never are): a window on one screen — every window
	// on a single-screen box — costs no second round trip.
	if (!u_weave_segments_fetch_needed(rect_count, submit_segment_count)) {
		return XR_SUCCESS;
	}

	struct xrt_segment_metrics m;
	memset(&m, 0, sizeof(m));
#ifdef XRT_OS_WINDOWS
	// Only the D3D11 service segments a present-owner's window; elsewhere the
	// answer is always "one display processor", so do not pay a round trip.
	xrt_result_t xret = comp_ipc_client_compositor_weave_get_segments(&sess->xcn->base, &m);
	if (xret == XRT_ERROR_IPC_FAILURE) {
		OXR_CHECK_XRET_MSG(log, sess, xret,
		                   "xrWeaveSubmitDXR: weave segment table fetch failed (xrt_result=%d)", (int)xret);
	}
	if (xret != XRT_SUCCESS) {
		memset(&m, 0, sizeof(m));
	}
#else
	(void)log;
	(void)sess;
#endif
	if (m.count == 0 || m.count > XR_WEAVE_MAX_SEGMENTS_DXR) {
		return XR_SUCCESS;
	}

	for (uint32_t k = 0; k < m.count; k++) {
		const struct xrt_segment_metric *g = &m.seg[k];
		XrWeaveScreenSegmentDXR *o = &out->segments[k];
		o->displayId = g->screen_id;
		o->windowRect.offset.x = g->window_rect.offset.w; // xrt_offset names its fields w/h
		o->windowRect.offset.y = g->window_rect.offset.h;
		o->windowRect.extent.width = g->window_rect.extent.w;
		o->windowRect.extent.height = g->window_rect.extent.h;
		o->screenRect.offset.x = g->screen_rect.offset.w;
		o->screenRect.offset.y = g->screen_rect.offset.h;
		o->screenRect.extent.width = g->screen_rect.extent.w;
		o->screenRect.extent.height = g->screen_rect.extent.h;
		o->screenSize.width = (int32_t)g->screen_desktop_width;
		o->screenSize.height = (int32_t)g->screen_desktop_height;
		o->screenSizeMeters.width = g->screen_width_m;
		o->screenSizeMeters.height = g->screen_height_m;
		o->isPrimary = g->is_primary ? XR_TRUE : XR_FALSE;
		o->woven = g->woven ? XR_TRUE : XR_FALSE;
		const bool have = g->have_eyes && g->eyes.valid;
		uint32_t ec = have ? g->eyes.count : 0;
		if (ec > XR_WEAVE_MAX_EYES_DXR) {
			ec = XR_WEAVE_MAX_EYES_DXR;
		}
		o->eyeCount = ec;
		for (uint32_t i = 0; i < ec; i++) {
			o->eyes[i].x = g->eyes.eyes[i].x;
			o->eyes[i].y = g->eyes.eyes[i].y;
			o->eyes[i].z = g->eyes.eyes[i].z;
		}
		o->eyesValid = have ? XR_TRUE : XR_FALSE;
		o->eyesTracking = have && g->eyes.is_tracking ? XR_TRUE : XR_FALSE;
	}
	out->segmentCount = m.count;
	out->generation = m.generation;

	struct u_weave_rect_part parts[XR_WEAVE_MAX_RECT_PARTS_DXR];
	const uint32_t n = u_weave_rect_parts(&m, rects, rect_count, parts, XR_WEAVE_MAX_RECT_PARTS_DXR);
	for (uint32_t i = 0; i < n; i++) {
		XrWeaveRectPartDXR *o = &out->parts[i];
		o->rectIndex = parts[i].rect_index;
		o->segmentIndex = parts[i].segment_index;
		o->windowRect.offset.x = parts[i].window_rect.offset.w;
		o->windowRect.offset.y = parts[i].window_rect.offset.h;
		o->windowRect.extent.width = parts[i].window_rect.extent.w;
		o->windowRect.extent.height = parts[i].window_rect.extent.h;
		o->rectRelative.offset.x = parts[i].rect_rel.offset.w;
		o->rectRelative.offset.y = parts[i].rect_rel.offset.h;
		o->rectRelative.extent.width = parts[i].rect_rel.extent.w;
		o->rectRelative.extent.height = parts[i].rect_rel.extent.h;
		o->screenRect.offset.x = parts[i].screen_rect.offset.w;
		o->screenRect.offset.y = parts[i].screen_rect.offset.h;
		o->screenRect.extent.width = parts[i].screen_rect.extent.w;
		o->screenRect.extent.height = parts[i].screen_rect.extent.h;
	}
	out->partCount = n;
	return XR_SUCCESS;
}

/*!
 * xrWeaveSubmitDXR for the window the bridges are pointed at: @p win, or the
 * session's implicit window when NULL.
 */
static XrResult
weave_submit(const struct oxr_logger *caller_log,
             struct oxr_session *sess,
             struct oxr_weave_window_dxr *win,
             const XrWeaveSubmitInfoDXR *submitInfo,
             XrWeaveOutputDXR *output)
{
	struct oxr_logger log = *caller_log;
	struct oxr_weave_handed_out *handed_out = win != NULL ? &win->out : &sess->weave.out;

	// Spec v3 batched submit: a chained XrWeaveSubmitRectsDXR switches the
	// input-layout contract (window-sized input, content at each rect's own
	// window position; base rect ignored). Absent chain = legacy single-rect,
	// byte-equivalent to spec v2.
	uint32_t rect_count = 0;
	struct xrt_rect rects[XR_WEAVE_SUBMIT_MAX_RECTS_DXR];
	const XrWeaveSubmitRectsDXR *batch =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_RECTS_DXR, XrWeaveSubmitRectsDXR);
	// Spec v27: a window object has no single-rect layout, and may declare that it
	// has no 3D area this frame (rectCount 0).
	if (win != NULL && batch == NULL) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrWeaveSubmitDXR: a submit for an XrWeaveWindowDXR needs a chained "
		                 "XrWeaveSubmitRectsDXR");
	}
	const bool empty = win != NULL && batch->rectCount == 0;
	if (batch != NULL && !empty) {
		if (batch->rectCount < 1 || batch->rectCount > XR_WEAVE_SUBMIT_MAX_RECTS_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitRectsDXR::rectCount (%u) must be "
			                 "1..XR_WEAVE_SUBMIT_MAX_RECTS_DXR (%u)",
			                 batch->rectCount, (uint32_t)XR_WEAVE_SUBMIT_MAX_RECTS_DXR);
		}
		OXR_VERIFY_ARG_NOT_NULL(&log, batch->rects);
		rect_count = batch->rectCount;
		for (uint32_t i = 0; i < rect_count; i++) {
			// xrt_offset names its fields w/h (see the @todo in xrt_defines.h);
			// they are x/y here.
			rects[i].offset.w = batch->rects[i].offset.x;
			rects[i].offset.h = batch->rects[i].offset.y;
			rects[i].extent.w = (int)batch->rects[i].extent.width;
			rects[i].extent.h = (int)batch->rects[i].extent.height;
		}
	}

	// Spec v4 (browser#18): a chained XrWeaveSubmitOverlaysDXR carries a
	// window-sized premul-RGBA overlay atlas (a second shared texture) the DP
	// composites over the woven output; overlayCount 0 = whole atlas.
	xrt_graphics_buffer_handle_t overlay_handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	bool overlay_is_dxgi = false;
	uint32_t overlay_rect_count = 0;
	struct xrt_rect overlay_rects[XR_WEAVE_SUBMIT_MAX_RECTS_DXR];
	const XrWeaveSubmitOverlaysDXR *ov =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR, XrWeaveSubmitOverlaysDXR);
	if (ov != NULL && ov->overlayTexture != NULL) {
		if (ov->rectCount > XR_WEAVE_SUBMIT_MAX_RECTS_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitOverlaysDXR::rectCount (%u) must be "
			                 "0..XR_WEAVE_SUBMIT_MAX_RECTS_DXR (%u)",
			                 ov->rectCount, (uint32_t)XR_WEAVE_SUBMIT_MAX_RECTS_DXR);
		}
		if (ov->rectCount > 0) {
			OXR_VERIFY_ARG_NOT_NULL(&log, ov->rects);
		}
		overlay_handle = (xrt_graphics_buffer_handle_t)(intptr_t)ov->overlayTexture; // fd int on Linux
		overlay_is_dxgi = ov->overlayIsDxgi == XR_TRUE;
		overlay_rect_count = ov->rectCount;
		for (uint32_t i = 0; i < overlay_rect_count; i++) {
			overlay_rects[i].offset.w = ov->rects[i].offset.x;
			overlay_rects[i].offset.h = ov->rects[i].offset.y;
			overlay_rects[i].extent.w = (int)ov->rects[i].extent.width;
			overlay_rects[i].extent.h = (int)ov->rects[i].extent.height;
		}
	}

	// Spec v7 (#1036): a chained XrWeaveSubmitHandlesDXR declares what the
	// handles ARE. It changes no layout contract — it only lets us reject a
	// cross-platform mistake here instead of dereferencing an alien pointer in
	// the service. PLATFORM_DEFAULT (and an absent chain) = pre-v7 behaviour.
	const XrWeaveSubmitHandlesDXR *kinds =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_HANDLES_DXR, XrWeaveSubmitHandlesDXR);
	if (kinds != NULL) {
		if (!weave_handle_kind_ok(kinds->inputKind)) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitHandlesDXR::inputKind (%d) is not a "
			                 "handle kind this platform accepts",
			                 (int)kinds->inputKind);
		}
		if (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID && !weave_handle_kind_ok(kinds->overlayKind)) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitHandlesDXR::overlayKind (%d) is not a "
			                 "handle kind this platform accepts",
			                 (int)kinds->overlayKind);
		}
	}

	// Spec v8 (browser#88): a chained XrWeaveSubmitFlatRegionsDXR names the
	// regions of this submit that must be PHYSICALLY FLAT. The service subtracts
	// them from the weave rects to derive the per-region hardware wish it
	// publishes to the DP. Purely advisory and hardware-only (ADR-027 D6 /
	// ADR-030) — it gates no content, so validation here is bounds only and an
	// absent chain is byte-for-byte pre-v8.
	uint32_t flat_rect_count = 0;
	struct xrt_rect flat_rects[XR_WEAVE_SUBMIT_MAX_FLAT_RECTS_DXR];
	const XrWeaveSubmitFlatRegionsDXR *flat = OXR_GET_INPUT_FROM_CHAIN(
	    submitInfo, XR_TYPE_WEAVE_SUBMIT_FLAT_REGIONS_DXR, XrWeaveSubmitFlatRegionsDXR);
	if (flat != NULL && flat->rectCount > 0) {
		if (flat->rectCount > XR_WEAVE_SUBMIT_MAX_FLAT_RECTS_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitFlatRegionsDXR::rectCount (%u) must be "
			                 "0..XR_WEAVE_SUBMIT_MAX_FLAT_RECTS_DXR (%u)",
			                 flat->rectCount, (uint32_t)XR_WEAVE_SUBMIT_MAX_FLAT_RECTS_DXR);
		}
		OXR_VERIFY_ARG_NOT_NULL(&log, flat->rects);
		flat_rect_count = flat->rectCount;
		for (uint32_t i = 0; i < flat_rect_count; i++) {
			// xrt_offset names its fields w/h; they are x/y here.
			flat_rects[i].offset.w = flat->rects[i].offset.x;
			flat_rects[i].offset.h = flat->rects[i].offset.y;
			flat_rects[i].extent.w = (int)flat->rects[i].extent.width;
			flat_rects[i].extent.h = (int)flat->rects[i].extent.height;
		}
	}

	// Spec v13: a chained XrWeaveSubmitMonoIn2DDXR asks for one flat view
	// instead of the weave while this session's hardware state is 2D. The
	// desktop-Linux engine honours it; every other service ignores it. Per
	// submit, no latch — an absent chain is byte-for-byte pre-v13.
	const XrWeaveSubmitMonoIn2DDXR *mono =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_MONO_IN_2D_DXR, XrWeaveSubmitMonoIn2DDXR);
	const bool mono_in_2d = mono != NULL && mono->monoIn2D == XR_TRUE;

	// Spec v14: a chained XrWeaveSubmitOverlayUnchangedDXR declares the overlay
	// atlas unchanged since the previous submit (advisory; the IPC client drops
	// it when this submit carries no overlay).
	const XrWeaveSubmitOverlayUnchangedDXR *ovu = OXR_GET_INPUT_FROM_CHAIN(
	    submitInfo, XR_TYPE_WEAVE_SUBMIT_OVERLAY_UNCHANGED_DXR, XrWeaveSubmitOverlayUnchangedDXR);
	const bool overlay_unchanged = ovu != NULL && ovu->overlayUnchanged == XR_TRUE;

	// Spec v15: a chained XrWeaveSubmitOverlayFilterDXR sets the lens-filter
	// strength for the overlay; absent = the display processor's default (-1 on
	// the wire). (x >= 0 && x <= 1) is false for NaN.
	float overlay_filter_strength = -1.0f;
	const XrWeaveSubmitOverlayFilterDXR *ovf = OXR_GET_INPUT_FROM_CHAIN(
	    submitInfo, XR_TYPE_WEAVE_SUBMIT_OVERLAY_FILTER_DXR, XrWeaveSubmitOverlayFilterDXR);
	if (ovf != NULL) {
		if (!(ovf->filterStrength >= 0.0f && ovf->filterStrength <= 1.0f)) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitOverlayFilterDXR::filterStrength (%f) must be "
			                 "in [0, 1]",
			                 (double)ovf->filterStrength);
		}
		overlay_filter_strength = ovf->filterStrength;
	}

	// Spec v21: a chained XrWeaveSubmitPresentFeedbackDXR reports when earlier
	// woven frames were presented. Validated on every platform; sent to the
	// service (below, right before the submit) only on Android, whose engine is
	// the one that acts on it — elsewhere it is accepted and ignored. The
	// entries themselves are never an error: an unusable one is dropped by the
	// engine.
	const XrWeaveSubmitPresentFeedbackDXR *pfb = OXR_GET_INPUT_FROM_CHAIN(
	    submitInfo, XR_TYPE_WEAVE_SUBMIT_PRESENT_FEEDBACK_DXR, XrWeaveSubmitPresentFeedbackDXR);
	if (pfb != NULL && pfb->entryCount > XR_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES_DXR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrWeaveSubmitDXR: XrWeaveSubmitPresentFeedbackDXR::entryCount (%u) must be "
		                 "0..XR_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES_DXR (%u)",
		                 pfb->entryCount, (uint32_t)XR_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES_DXR);
	}

	// Spec v24: a fenced input (no keyed mutex). Windows only; elsewhere the
	// struct is ignored, as by a pre-v24 runtime.
	uint64_t input_fence_value = 0;
#if defined(XR_USE_PLATFORM_WIN32)
	const XrWeaveSubmitInputFenceDXR *inf =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_INPUT_FENCE_DXR, XrWeaveSubmitInputFenceDXR);
	if (inf != NULL) {
		if (inf->inputFenceValue == 0 || !sess->weave.input_fence_exported) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitInputFenceDXR needs inputFenceValue > 0 and a "
			                 "successful xrWeaveGetInputFenceDXR on this session");
		}
		input_fence_value = inf->inputFenceValue;
	}
#endif

	// Spec v6 (#774): a chained XrWeaveSubmitLayoutDXR declares that the input
	// is a worst-case-sized N-view atlas (tiles packed contiguously from the
	// top-left at contentViewWidth/Height) instead of per-rect squeezed SBS.
	// Absent chain = legacy layout, byte-for-byte unchanged.
	struct xrt_weave_atlas_layout layout = {0};
	const XrWeaveSubmitLayoutDXR *lay =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_LAYOUT_DXR, XrWeaveSubmitLayoutDXR);
	if (lay != NULL) {
		if (lay->tileColumns == 0 || lay->tileRows == 0) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitLayoutDXR::tileColumns (%u) and "
			                 "tileRows (%u) must both be non-zero",
			                 lay->tileColumns, lay->tileRows);
		}
		if (lay->viewCount == 0 || lay->viewCount > XR_WEAVE_MAX_EYES_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitLayoutDXR::viewCount (%u) must be "
			                 "1..%u",
			                 lay->viewCount, (uint32_t)XR_WEAVE_MAX_EYES_DXR);
		}
		// Each factor is bounded first so the 32-bit product cannot wrap
		// (e.g. 0x80000001 * 2 == 2) and let a huge column count through.
		if (lay->tileColumns > XR_WEAVE_MAX_EYES_DXR || lay->tileRows > XR_WEAVE_MAX_EYES_DXR ||
		    lay->viewCount != lay->tileColumns * lay->tileRows) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitLayoutDXR::viewCount (%u) must equal "
			                 "tileColumns * tileRows (%u * %u)",
			                 lay->viewCount, lay->tileColumns, lay->tileRows);
		}
		if (lay->contentViewWidth == 0 || lay->contentViewHeight == 0) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitLayoutDXR content view dims "
			                 "(%ux%u) must both be non-zero",
			                 lay->contentViewWidth, lay->contentViewHeight);
		}
		layout.view_count = lay->viewCount;
		layout.tile_columns = lay->tileColumns;
		layout.tile_rows = lay->tileRows;
		layout.content_view_w = lay->contentViewWidth;
		layout.content_view_h = lay->contentViewHeight;
	}

	/*
	 * Spec v10 (#1699): desktop-Linux dma-buf transport. An input descriptor
	 * selects the DMABUF kind (fd + DRM fourcc + modifier + plane layout instead
	 * of an opaque pointer); the sync chain adds an acquire sync_file. The OUT
	 * chains (XrWeaveOutputDmabufDXR / XrWeaveOutputSyncDXR) are portable —
	 * every platform writes -1 into what it has nothing for — so they are read
	 * unconditionally below.
	 */
	// The INPUT's descriptor, by its type, anywhere on the chain. The cursor
	// sprite's dma-buf has another type (oxr_weave_chain.h) and is never it.
	const XrWeaveDmabufDescDXR *dmabuf_in = oxr_weave_chain_input_dmabuf(submitInfo);
	const XrWeaveOverlayDmabufDescDXR *dmabuf_ov = OXR_GET_INPUT_FROM_CHAIN(
	    submitInfo, XR_TYPE_WEAVE_OVERLAY_DMABUF_DESC_DXR, XrWeaveOverlayDmabufDescDXR);
	const XrWeaveSubmitSyncDXR *sync_in =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_SYNC_DXR, XrWeaveSubmitSyncDXR);
	XrWeaveOutputDmabufDXR *out_dmabuf =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_WEAVE_OUTPUT_DMABUF_DXR, XrWeaveOutputDmabufDXR);
	XrWeaveOutputSyncDXR *out_sync =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_WEAVE_OUTPUT_SYNC_DXR, XrWeaveOutputSyncDXR);
	// Spec v12 (browser-pvt#180): portable like the two above — every path
	// that has no origin to report writes valid = XR_FALSE, serial 0.
	XrWeaveOutputOriginDXR *out_origin =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_WEAVE_OUTPUT_ORIGIN_DXR, XrWeaveOutputOriginDXR);
	struct xrt_weave_woven_origin woven = {0};

#if defined(XRT_OS_ANDROID)
	// Spec v20: the sync_file pair rides an AHardwareBuffer submit (no dma-buf
	// descriptor — the AHardwareBuffer IS the Android transport).
	if (dmabuf_in != NULL || dmabuf_ov != NULL) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrWeaveSubmitDXR: XrWeaveDmabufDescDXR / XrWeaveOverlayDmabufDescDXR are "
		                 "desktop-Linux only (spec v10)");
	}
	int acquire_fd = -1;
	if (sync_in != NULL) {
		if (sync_in->acquireFenceFd < -1) {
			return oxr_error(
			    &log, XR_ERROR_VALIDATION_FAILURE,
			    "xrWeaveSubmitDXR: XrWeaveSubmitSyncDXR::acquireFenceFd (%d) must be >= 0 or -1",
			    sync_in->acquireFenceFd);
		}
		acquire_fd = sync_in->acquireFenceFd;
	}
#elif !defined(XRT_OS_LINUX_DESKTOP)
	if (dmabuf_in != NULL || dmabuf_ov != NULL || sync_in != NULL) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrWeaveSubmitDXR: XrWeaveDmabufDescDXR / XrWeaveOverlayDmabufDescDXR / "
		                 "XrWeaveSubmitSyncDXR are desktop-Linux and Android only (spec v10 / v20)");
	}
#else
	struct xrt_weave_dmabuf_desc in_desc = {0};
	struct xrt_weave_dmabuf_desc ov_desc = {0};
	int acquire_fd = -1;
	if (kinds != NULL) {
		// DMABUF needs its descriptor; OPAQUE_FD (and every non-Linux kind,
		// already refused above) contradicts one.
		if (kinds->inputKind == XR_WEAVE_HANDLE_KIND_DMABUF_DXR && dmabuf_in == NULL) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: inputKind DMABUF requires a chained XrWeaveDmabufDescDXR");
		}
		if (dmabuf_in != NULL && kinds->inputKind != XR_WEAVE_HANDLE_KIND_DMABUF_DXR &&
		    kinds->inputKind != XR_WEAVE_HANDLE_KIND_PLATFORM_DEFAULT_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: a chained XrWeaveDmabufDescDXR requires inputKind DMABUF "
			                 "or PLATFORM_DEFAULT (got %d)",
			                 (int)kinds->inputKind);
		}
		if (dmabuf_ov != NULL && kinds->overlayKind != XR_WEAVE_HANDLE_KIND_DMABUF_DXR &&
		    kinds->overlayKind != XR_WEAVE_HANDLE_KIND_PLATFORM_DEFAULT_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: a chained XrWeaveOverlayDmabufDescDXR requires overlayKind "
			                 "DMABUF or PLATFORM_DEFAULT (got %d)",
			                 (int)kinds->overlayKind);
		}
		if (kinds->overlayKind == XR_WEAVE_HANDLE_KIND_DMABUF_DXR && ov != NULL && dmabuf_ov == NULL) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: overlayKind DMABUF requires a chained "
			                 "XrWeaveOverlayDmabufDescDXR");
		}
	}
	if (dmabuf_in == NULL && (dmabuf_ov != NULL || sync_in != NULL)) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrWeaveSubmitDXR: XrWeaveOverlayDmabufDescDXR and XrWeaveSubmitSyncDXR are only "
		                 "valid with a dma-buf input (XrWeaveDmabufDescDXR)");
	}
	if (dmabuf_in != NULL) {
		const char *why = "";
		if (!weave_dmabuf_from_xr(dmabuf_in, &in_desc, &why)) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "xrWeaveSubmitDXR: XrWeaveDmabufDescDXR: %s",
			                 why);
		}
		// One transport per submit: a dma-buf input takes a dma-buf overlay.
		if (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: with a dma-buf input the overlay must be an "
			                 "XrWeaveOverlayDmabufDescDXR (overlayTexture must be NULL)");
		}
		if (dmabuf_ov != NULL) {
			if (ov == NULL) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: XrWeaveOverlayDmabufDescDXR needs the "
				                 "XrWeaveSubmitOverlaysDXR it describes");
			}
			if (ov->rectCount > XR_WEAVE_SUBMIT_MAX_RECTS_DXR) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: XrWeaveSubmitOverlaysDXR::rectCount (%u) must be "
				                 "0..XR_WEAVE_SUBMIT_MAX_RECTS_DXR (%u)",
				                 ov->rectCount, (uint32_t)XR_WEAVE_SUBMIT_MAX_RECTS_DXR);
			}
			overlay_rect_count = ov->rectCount; // hint count only; rects never cross the wire
			if (!weave_dmabuf_from_xr((const XrWeaveDmabufDescDXR *)(const void *)dmabuf_ov, &ov_desc, &why)) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: XrWeaveOverlayDmabufDescDXR: %s", why);
			}
		}
		if (sync_in != NULL) {
			if (sync_in->acquireFenceFd < -1) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: XrWeaveSubmitSyncDXR::acquireFenceFd (%d) must be "
				                 ">= 0 or -1",
				                 sync_in->acquireFenceFd);
			}
			acquire_fd = sync_in->acquireFenceFd;
		}
	}
#endif

#ifdef OXR_HAVE_DXR_lift
	// XR_DXR_lift (ADR-042): rects whose content is 2D and must be lifted
	// before weaving. Sent as its own call right before the submit it belongs
	// to (same connection, so the order is the service's order); the service
	// consumes the set with that submit. Ignored unless XR_DXR_lift is enabled.
	const XrWeaveSubmitLiftRectsDXR *lifts =
	    OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_WEAVE_SUBMIT_LIFT_RECTS_DXR, XrWeaveSubmitLiftRectsDXR);
	if (lifts != NULL && lifts->liftCount > 0 && !empty && sess->sys->inst->extensions.DXR_lift) {
		if (lifts->liftCount > XR_WEAVE_SUBMIT_MAX_LIFT_RECTS_DXR || lifts->lifts == NULL) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitLiftRectsDXR::liftCount (%u) must be 1..%u with "
			                 "a non-NULL lifts array",
			                 lifts->liftCount, (uint32_t)XR_WEAVE_SUBMIT_MAX_LIFT_RECTS_DXR);
		}
		if (rect_count == 0) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrWeaveSubmitLiftRectsDXR needs XrWeaveSubmitRectsDXR (the "
			                 "lift indexes its rects)");
		}
		struct xrt_lift_weave_rect lr[XR_WEAVE_SUBMIT_MAX_LIFT_RECTS_DXR];
		memset(lr, 0, sizeof(lr));
		for (uint32_t i = 0; i < lifts->liftCount; i++) {
			const XrWeaveRectLiftDXR *e = &lifts->lifts[i];
			if (e->type != XR_TYPE_WEAVE_RECT_LIFT_DXR || e->rectIndex >= rect_count) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: lifts[%u] has a bad type or rectIndex (%u >= %u)", i,
				                 e->rectIndex, rect_count);
			}
			struct oxr_lift_stream_dxr *ls = XRT_CAST_OXR_HANDLE_TO_PTR(struct oxr_lift_stream_dxr *, e->stream);
			if (ls == NULL || ls->handle.debug != OXR_XR_DEBUG_LIFTSTREAM ||
			    ls->handle.state != OXR_HANDLE_STATE_LIVE || ls->sess != sess) {
				return oxr_error(&log, XR_ERROR_HANDLE_INVALID, "xrWeaveSubmitDXR: lifts[%u].stream", i);
			}
			if (ls->mode != XRT_DP_LIFT_MODE_SBS && ls->mode != XRT_DP_LIFT_MODE_NVIEW) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: lifts[%u].stream must be an SBS or NVIEW stream", i);
			}
			lr[i].stream_id = ls->id;
			lr[i].rect_index = e->rectIndex;
			const XrLiftOptionsDXR *o = OXR_GET_INPUT_FROM_CHAIN(e, XR_TYPE_LIFT_OPTIONS_DXR, XrLiftOptionsDXR);
			if (o != NULL) {
				// #2005 G2: NVIEW viewCount is bounded by the module's maxViews.
				if (sess->lift_max_views > 0) {
					ls->max_views = sess->lift_max_views;
				}
				if (!oxr_lift_view_count_ok(ls->mode, o->viewCount, ls->max_views) ||
				    (o->viewpointSource != XR_LIFT_VIEWPOINT_SOURCE_TRACKED_DXR &&
				     o->viewpointSource != XR_LIFT_VIEWPOINT_SOURCE_EXPLICIT_DXR)) {
					return oxr_error(
					    &log, XR_ERROR_VALIDATION_FAILURE,
					    "xrWeaveSubmitDXR: lifts[%u] options: viewCount <= %u (maxViews) and a valid "
					    "viewpointSource",
					    i,
					    ls->mode == XRT_DP_LIFT_MODE_NVIEW ? oxr_lift_view_bound(ls->max_views)
					                                       : (uint32_t)XR_LIFT_MAX_VIEWS_DXR);
				}
				// XR_DXR_lift v3: EXPLICIT viewpoints on a lifted rect, with the
				// same validation as on a submit.
				if (o->viewpointSource == XR_LIFT_VIEWPOINT_SOURCE_EXPLICIT_DXR) {
					if (o->viewCount == 0 || o->viewpoints == NULL) {
						return oxr_error(
						    &log, XR_ERROR_VALIDATION_FAILURE,
						    "xrWeaveSubmitDXR: lifts[%u] options: EXPLICIT viewpoints need "
						    "viewCount >= 1 and viewpoints",
						    i);
					}
					for (uint32_t k = 0; k < o->viewCount; k++) {
						lr[i].viewpoints[3 * k + 0] = o->viewpoints[k].x;
						lr[i].viewpoints[3 * k + 1] = o->viewpoints[k].y;
						lr[i].viewpoints[3 * k + 2] = o->viewpoints[k].z;
					}
					lr[i].viewpoint_floats = 3 * o->viewCount;
				}
				lr[i].has_params = true;
				lr[i].params.struct_size = (uint32_t)sizeof(lr[i].params);
				lr[i].params.convergence =
				    o->convergence < 0.0f ? -1.0f : (o->convergence > 1.0f ? 1.0f : o->convergence);
				lr[i].params.strength = o->strength >= 0.0f ? o->strength : 1.0f;
				lr[i].params.inpaint = o->inpaint == XR_TRUE ? 1u : 0u;
				lr[i].params.view_count = o->viewCount;
				lr[i].params.focal_px = o->focalPx > 0.0f ? o->focalPx : 0.0f;
			}
			// Spec v2 (ADR-048): the viewpoint policy, chained directly on the
			// rect (wins) or on its XrLiftOptionsDXR.
			const XrLiftViewControlDXR *v =
			    OXR_GET_INPUT_FROM_CHAIN(e, XR_TYPE_LIFT_VIEW_CONTROL_DXR, XrLiftViewControlDXR);
			if (v == NULL && o != NULL) {
				v = OXR_GET_INPUT_FROM_CHAIN(o, XR_TYPE_LIFT_VIEW_CONTROL_DXR, XrLiftViewControlDXR);
			}
			if (v != NULL) {
				XrResult vr = oxr_lift_view_control_from_xr(&log, v, &lr[i].view_control);
				if (vr != XR_SUCCESS) {
					return vr;
				}
				lr[i].has_view_control = true;
			}
			// Spec v3 (ADR-048 Addendum A): an app rig, directly on the rect
			// (wins) or on its XrLiftOptionsDXR.
			(void)oxr_lift_rig_from_chain(e, o, &lr[i].rig);
#ifdef OXR_HAVE_DXR_cursor_depth
			// XR_DXR_cursor_depth v6 (ADR-046 Amendment 1): the runtime draws
			// the depth cursor into this rect's lifted views.
			if (sess->sys->inst->extensions.DXR_cursor_depth) {
				const XrCursorDepthLiftRectDXR *dc = OXR_GET_INPUT_FROM_CHAIN(
				    e, XR_TYPE_CURSOR_DEPTH_LIFT_RECT_DXR, XrCursorDepthLiftRectDXR);
				lr[i].depth_cursor = dc != NULL;
				// Spec v9 (ADR-046 Amendment 5): the range bit rides the flags.
				// Unknown bits are carried and ignored, never an error.
				lr[i].depth_cursor_flags = dc != NULL ? dc->flags : 0u;
			}
#endif
		}
		xrt_result_t lx = comp_ipc_client_compositor_lift_weave_rects(&sess->xcn->base, lifts->liftCount, lr);
		if (lx == XRT_ERROR_IPC_FAILURE) {
			OXR_CHECK_XRET_MSG(&log, sess, lx, "xrWeaveSubmitDXR: lift rects failed (xrt_result=%d)", (int)lx);
		}
		// Any other refusal is non-fatal: the rects are then woven as drawn.
	}
#endif

#ifdef OXR_HAVE_DXR_cursor_depth
	// XR_DXR_cursor_depth v8 (ADR-046 Amendment 4): the runtime draws the cursor
	// on the caller's weave rects. Like the lift rects, staged by its own call
	// right before the submit it belongs to (same connection, same order); a
	// submit without the struct sends nothing (ADR-046 section 0).
	bool cursor_requested = false;
	const XrCursorDepthWeaveRequestDXR *creq = NULL;
	if (sess->sys->inst->extensions.DXR_cursor_depth) {
		creq = OXR_GET_INPUT_FROM_CHAIN(submitInfo, XR_TYPE_CURSOR_DEPTH_WEAVE_REQUEST_DXR,
		                                XrCursorDepthWeaveRequestDXR);
	}
	if (creq != NULL && !empty) {
		if (creq->rectCount > XR_WEAVE_SUBMIT_MAX_RECTS_DXR || (creq->rectCount > 0 && creq->rects == NULL)) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrCursorDepthWeaveRequestDXR::rectCount (%u) must be 0..%u with "
			                 "a non-NULL rects array",
			                 creq->rectCount, (uint32_t)XR_WEAVE_SUBMIT_MAX_RECTS_DXR);
		}
		if (creq->rectCount > 0 && rect_count == 0) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrCursorDepthWeaveRequestDXR needs XrWeaveSubmitRectsDXR (its "
			                 "rects index it)");
		}
		const XrCursorDepthWeaveSpriteDXR *sp = &creq->sprite;
		if ((uint32_t)sp->kind > (uint32_t)XR_CURSOR_DEPTH_WEAVE_SPRITE_TEXTURE_DXR) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: XrCursorDepthWeaveSpriteDXR::kind (%d) is not a valid kind",
			                 (int)sp->kind);
		}
		bool sprite_texture_missing = sp->texture == NULL;
#ifdef XRT_OS_LINUX_DESKTOP
		// Spec v10: a dma-buf carrier is described by its OWN struct type,
		// XrCursorDepthWeaveSpriteDmabufDescDXR, found by type anywhere on the
		// submit's chain (oxr_weave_chain.h: a next chain is one list, so the
		// input's XrWeaveDmabufDescDXR is never taken for it, nor the reverse,
		// whatever the order of the links). The texture field is then ignored,
		// exactly as inputTexture is for a dma-buf input.
		const XrCursorDepthWeaveSpriteDmabufDescDXR *sprite_dmabuf = NULL;
		if (sp->kind == XR_CURSOR_DEPTH_WEAVE_SPRITE_TEXTURE_DXR) {
			const XrCursorDepthWeaveSpriteDmabufDescDXR *sd = oxr_weave_chain_sprite_dmabuf(submitInfo);
			const char *why = NULL;
			const enum oxr_weave_sprite_carrier carrier =
			    oxr_weave_sprite_carrier_linux(sp->textureKind, sd != NULL, &why);
			if (carrier == OXR_WEAVE_SPRITE_CARRIER_INVALID) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: TEXTURE sprite: %s",
				                 why != NULL ? why : "invalid carrier");
			}
			if (carrier == OXR_WEAVE_SPRITE_CARRIER_DMABUF) {
				sprite_dmabuf = sd;
				sprite_texture_missing = false;
			}
		}
#endif
		if (sp->kind == XR_CURSOR_DEPTH_WEAVE_SPRITE_TEXTURE_DXR &&
		    (sprite_texture_missing || sp->extent.width <= 0 || sp->extent.height <= 0 ||
		     sp->extent.width > 256 || sp->extent.height > 256 || !weave_handle_kind_ok(sp->textureKind))) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "xrWeaveSubmitDXR: a TEXTURE sprite needs a texture handle this platform accepts and "
			                 "an extent of 1..256 x 1..256 (got %dx%d, kind %d)",
			                 sp->extent.width, sp->extent.height, (int)sp->textureKind);
		}
		struct xrt_weave_cursor_request xreq;
		memset(&xreq, 0, sizeof(xreq));
		xreq.sprite_kind = (uint32_t)sp->kind;
		xreq.sprite_generation = sp->generation;
		xreq.os_cursor = sp->osCursor;
		xreq.size_m = sp->sizeMeters;
		xreq.rect_count = creq->rectCount;
		for (uint32_t i = 0; i < creq->rectCount; i++) {
			const XrCursorDepthWeaveRectDXR *e = &creq->rects[i];
			if (e->rectIndex >= rect_count) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "xrWeaveSubmitDXR: XrCursorDepthWeaveRequestDXR rects[%u].rectIndex (%u) >= "
				                 "rectCount (%u)",
				                 i, e->rectIndex, rect_count);
			}
			xreq.rects[i].rect_index = e->rectIndex;
			xreq.rects[i].has_content = e->hasContent == XR_TRUE ? 1u : 0u;
			xreq.rects[i].disparity_px = e->disparityPx;
			xreq.rects[i].sample_u = e->sampleUV.x;
			xreq.rects[i].sample_v = e->sampleUV.y;
			// Spec v9: bit 0 = XR_CURSOR_DEPTH_RECT_RANGE_BOTH_BIT_DXR. Carried
			// as sent; the service ignores bits it does not know.
			xreq.rects[i].flags = e->flags;
		}
#if defined(XR_USE_PLATFORM_WIN32) || defined(XR_USE_PLATFORM_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
		// The texture carrier crosses once per generation, with its handle
		// (Windows since v8; macOS and desktop Linux since v10). The handle
		// stays the caller's on every platform.
		if (sp->kind == XR_CURSOR_DEPTH_WEAVE_SPRITE_TEXTURE_DXR &&
		    sp->generation != handed_out->cursor_tex_generation_sent) {
			struct xrt_weave_cursor_sprite_texture ti;
			memset(&ti, 0, sizeof(ti));
			ti.generation = sp->generation;
			ti.width = (uint32_t)sp->extent.width;
			ti.height = (uint32_t)sp->extent.height;
			ti.hot_x = sp->hotSpotPx.x;
			ti.hot_y = sp->hotSpotPx.y;
			ti.size_m = sp->sizeMeters;
#if defined(XR_USE_PLATFORM_WIN32)
			ti.is_dxgi = sp->textureKind == XR_WEAVE_HANDLE_KIND_D3D11_DXGI_DXR ? 1u : 0u;
			xrt_result_t tx = comp_ipc_client_compositor_weave_cursor_sprite_texture(
			    &sess->xcn->base, (xrt_graphics_buffer_handle_t)sp->texture, &ti);
#elif defined(XR_USE_PLATFORM_MACOS)
			// An IOSurfaceRef (PLATFORM_DEFAULT = IOSURFACE).
			xrt_result_t tx = comp_ipc_client_compositor_weave_cursor_sprite_texture(
			    &sess->xcn->base, (xrt_graphics_buffer_handle_t)(intptr_t)sp->texture, &ti);
#else
			// A dma-buf with its descriptor, or (no descriptor) a same-driver
			// Vulkan OPAQUE_FD passed as (void *)(intptr_t)fd.
			xrt_result_t tx;
			if (sprite_dmabuf != NULL) {
				struct xrt_weave_dmabuf_desc sd;
				const char *why = NULL;
				// Same layout as XrWeaveDmabufDescDXR (pinned above): one reader.
				if (!weave_dmabuf_from_xr((const XrWeaveDmabufDescDXR *)sprite_dmabuf, &sd, &why) ||
				    sd.width < ti.width || sd.height < ti.height) {
					return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
					                 "xrWeaveSubmitDXR: the TEXTURE sprite's dma-buf descriptor "
					                 "is invalid: %s",
					                 why != NULL ? why : "it is smaller than the sprite's extent");
				}
				tx = comp_ipc_client_compositor_weave_cursor_sprite_dmabuf(&sess->xcn->base, &sd, &ti);
			} else {
				tx = comp_ipc_client_compositor_weave_cursor_sprite_texture(
				    &sess->xcn->base, (xrt_graphics_buffer_handle_t)(intptr_t)sp->texture, &ti);
			}
#endif
			if (tx == XRT_ERROR_IPC_FAILURE) {
				OXR_CHECK_XRET_MSG(&log, sess, tx, "xrWeaveSubmitDXR: cursor sprite texture failed (xrt_result=%d)",
				                   (int)tx);
			}
			if (tx == XRT_SUCCESS) {
				handed_out->cursor_tex_generation_sent = sp->generation;
			}
		}
#endif
		xrt_result_t cx = comp_ipc_client_compositor_weave_cursor_request(&sess->xcn->base, &xreq);
		if (cx == XRT_ERROR_IPC_FAILURE) {
			OXR_CHECK_XRET_MSG(&log, sess, cx, "xrWeaveSubmitDXR: cursor request failed (xrt_result=%d)", (int)cx);
		}
		cursor_requested = cx == XRT_SUCCESS;
	}
#endif

#if defined(XRT_OS_ANDROID) || defined(XRT_OS_WINDOWS) || defined(XRT_OS_LINUX_DESKTOP)
	// Spec v21 (Windows: v22, desktop Linux: v25): hand the present feedback to
	// the engine by its own call right before the submit (same connection, same
	// order), so this submit's weave already predicts with it. A submit without
	// entries sends nothing — a pre-v21 caller's messages are unchanged. Best
	// effort: only a dead connection fails the submit.
	if (pfb != NULL && pfb->entryCount > 0) {
		struct xrt_weave_present_feedback xfb;
		memset(&xfb, 0, sizeof(xfb));
		xfb.entry_count = pfb->entryCount;
		for (uint32_t i = 0; i < pfb->entryCount; i++) {
			xfb.entries[i].fence_value = pfb->entries[i].fenceValue;
			xfb.entries[i].actual_present_time_ns = pfb->entries[i].actualPresentTimeNs;
		}
		xrt_result_t fx = comp_ipc_client_compositor_weave_present_feedback(&sess->xcn->base, &xfb);
		if (fx == XRT_ERROR_IPC_FAILURE) {
			OXR_CHECK_XRET_MSG(&log, sess, fx, "xrWeaveSubmitDXR: present feedback failed (xrt_result=%d)",
			                   (int)fx);
		}
	}
#endif

	bool have_out = false;
	uint32_t w = 0, h = 0;
	uint64_t fence_value = 0;
	struct xrt_eye_positions eyes = {0};
	uint32_t submit_segment_count = 0; // v19: screens this submit was woven on (0 = one DP)
	uint32_t lift_cursor_mask = 0; // XR_DXR_cursor_depth v6; the dma-buf path never draws one
	struct xrt_weave_display_time display_time = {0}; // v23 (desktop Linux: v25)
	int release_fd = -1; // v10: per-frame release sync_file, owned by us until handed out
	xrt_result_t xret;
	if (empty) {
		xret = comp_ipc_client_compositor_weave_window_submit_empty(&sess->xcn->base);
	} else
#ifdef XRT_OS_LINUX_DESKTOP
	    if (dmabuf_in != NULL) {
		// The bridge sends copies of every fd (SCM_RIGHTS); the caller's
		// originals are closed only once this call is certain to return
		// XR_SUCCESS (bottom of this function) — the spec's Vulkan-style rule.
		xret = comp_ipc_client_compositor_weave_submit_dmabuf(
		    &sess->xcn->base, &in_desc, dmabuf_ov != NULL ? &ov_desc : NULL, acquire_fd,
		    submitInfo->rect.offset.x, submitInfo->rect.offset.y, (uint32_t)submitInfo->rect.extent.width,
		    (uint32_t)submitInfo->rect.extent.height, rect_count, rect_count > 0 ? rects : NULL,
		    overlay_rect_count, submitInfo->firstChunk == XR_TRUE, layout.view_count > 0 ? &layout : NULL,
		    flat_rect_count, flat_rect_count > 0 ? flat_rects : NULL, mono_in_2d, overlay_unchanged,
		    overlay_filter_strength, &release_fd, &have_out, &w, &h, &fence_value, &eyes, &woven,
		    &display_time);
	} else
#endif
#ifdef XRT_OS_ANDROID
	    if (acquire_fd >= 0 || out_sync != NULL) {
		// Spec v20: only a caller that chained a fence takes this path, so a
		// v9 caller sends exactly the pre-v20 messages. The bridge sends a copy
		// of the acquire fd (SCM_RIGHTS); the caller's original is closed only
		// once this call is certain to return XR_SUCCESS (bottom of function).
		xret = comp_ipc_client_compositor_weave_submit_sync(
		    &sess->xcn->base, (xrt_graphics_buffer_handle_t)(intptr_t)submitInfo->inputTexture,
		    submitInfo->rect.offset.x, submitInfo->rect.offset.y, (uint32_t)submitInfo->rect.extent.width,
		    (uint32_t)submitInfo->rect.extent.height, rect_count, rect_count > 0 ? rects : NULL, overlay_handle,
		    overlay_rect_count, overlay_rect_count > 0 ? overlay_rects : NULL,
		    submitInfo->firstChunk == XR_TRUE, layout.view_count > 0 ? &layout : NULL, flat_rect_count,
		    flat_rect_count > 0 ? flat_rects : NULL, mono_in_2d, overlay_unchanged, overlay_filter_strength,
		    acquire_fd, out_sync != NULL, &release_fd, &have_out, &w, &h, &fence_value, &eyes,
		    &submit_segment_count, &lift_cursor_mask, &display_time);
	} else
#endif
	{
		xret = comp_ipc_client_compositor_weave_submit(
		    &sess->xcn->base, (xrt_graphics_buffer_handle_t)(intptr_t)submitInfo->inputTexture,
		    submitInfo->inputIsDxgi == XR_TRUE, submitInfo->rect.offset.x, submitInfo->rect.offset.y,
		    (uint32_t)submitInfo->rect.extent.width, (uint32_t)submitInfo->rect.extent.height, rect_count,
		    rect_count > 0 ? rects : NULL, overlay_handle, overlay_is_dxgi, overlay_rect_count,
		    overlay_rect_count > 0 ? overlay_rects : NULL, submitInfo->firstChunk == XR_TRUE,
		    layout.view_count > 0 ? &layout : NULL, flat_rect_count, flat_rect_count > 0 ? flat_rects : NULL,
		    mono_in_2d, overlay_unchanged, overlay_filter_strength, input_fence_value, &have_out, &w, &h,
		    &fence_value, &eyes, &submit_segment_count, &lift_cursor_mask, &woven, &display_time);
	}
	if (xret == XRT_ERROR_FEATURE_NOT_SUPPORTED) {
		// The service has no weave engine for this platform (desktop Linux
		// built without XRT_FEATURE_COMP_MULTI_WEAVE_LINUX, #1699): permanent,
		// not a retry — the same answer an in-process session gets. No other
		// platform's service ever returns it for a submit.
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveSubmitDXR: this runtime's service carries no weave engine");
	}
	// XRT_ERROR_WEAVE_REFUSED (the service said "not this frame") lands on the
	// non-fatal branch; only a dead pipe loses the session. See the file header.
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveSubmitDXR: weave failed (xrt_result=%d)", (int)xret);

	// Spec v27: whether this window was woven. Every state but WOVEN came back
	// without an output (have_out false, every scalar 0), so the code below hands
	// out nothing for it.
	struct xrt_weave_window_state window_state = {.state = XRT_WEAVE_WINDOW_STATE_WOVEN};
	if (win != NULL) {
		comp_ipc_client_compositor_weave_window_last_state(&sess->xcn->base, &window_state);
	}
	XrWeaveOutputWindowStateDXR *out_state =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_WEAVE_OUTPUT_WINDOW_STATE_DXR, XrWeaveOutputWindowStateDXR);
	if (out_state != NULL) {
		out_state->state = (XrWeaveWindowStateDXR)window_state.state;
		out_state->geometryGeneration = window_state.geometry_generation;
	} else if (!empty && window_state.state != XRT_WEAVE_WINDOW_STATE_WOVEN) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
		                 "xrWeaveSubmitDXR: the window was not woven (state %u); chain "
		                 "XrWeaveOutputWindowStateDXR to be told so",
		                 window_state.state);
	}
#ifdef OXR_HAVE_DXR_cursor_depth
	if (window_state.state != XRT_WEAVE_WINDOW_STATE_WOVEN) {
		cursor_requested = false; // nothing was drawn, so there is no state to fetch
	}
#endif

	// Per-frame scalars are always valid; the shared HANDLEs are handed back
	// only on the first submit and on re-allocation (resize → dims change).
	output->weavedTexture = NULL;
	output->width = w;
	output->height = h;
	output->fence = NULL;
	output->fenceValue = fence_value;
	if (out_dmabuf != NULL) {
		// Steady-state default; filled below on the export frames only.
		out_dmabuf->fd = -1;
		out_dmabuf->width = 0;
		out_dmabuf->height = 0;
		out_dmabuf->drmFourcc = 0;
		out_dmabuf->drmModifier = 0;
		out_dmabuf->planeCount = 0;
		memset(out_dmabuf->offsets, 0, sizeof(out_dmabuf->offsets));
		memset(out_dmabuf->strides, 0, sizeof(out_dmabuf->strides));
		out_dmabuf->size = 0;
	}
	if (out_sync != NULL) {
		out_sync->releaseFenceFd = -1;
	}
	if (out_origin != NULL) {
		// Echoed as the service latched it; no conversion here either.
		const bool ov = woven.valid;
		const bool lv = ov && woven.logical_valid;
		out_origin->valid = ov ? XR_TRUE : XR_FALSE;
		out_origin->wovenOriginOnScreen.x = ov ? woven.x : 0;
		out_origin->wovenOriginOnScreen.y = ov ? woven.y : 0;
		out_origin->logicalValid = lv ? XR_TRUE : XR_FALSE;
		out_origin->wovenOriginLogical.x = lv ? woven.logical_x : 0;
		out_origin->wovenOriginLogical.y = lv ? woven.logical_y : 0;
		out_origin->logicalScale = lv ? woven.logical_scale : 0.0f;
		out_origin->serial = woven.serial;
	}

	// Eyes flow OUT: the caller renders its NEXT pre-weave frame's off-axis
	// projection from these tracked positions (look-around). The interlace
	// itself is DP-internal.
	uint32_t ec = eyes.count;
	if (ec > XR_WEAVE_MAX_EYES_DXR) {
		ec = XR_WEAVE_MAX_EYES_DXR;
	}
	output->eyeCount = ec;
	for (uint32_t i = 0; i < ec; i++) {
		output->eyes[i].x = eyes.eyes[i].x;
		output->eyes[i].y = eyes.eyes[i].y;
		output->eyes[i].z = eyes.eyes[i].z;
	}
	output->eyesValid = eyes.valid ? XR_TRUE : XR_FALSE;
	output->eyesTracking = eyes.is_tracking ? XR_TRUE : XR_FALSE;

	// Spec v19 (#1884, ADR-047 Amendment 4): a window across a seam is woven
	// per screen; the caller that asks gets every screen's eyes and its rects
	// cut at the seams. Fetched only when the struct is chained, so a pre-v19
	// caller sends exactly the pre-v19 messages — and only when the submit's
	// reply says it was woven per screen (segment count > 0), so a window
	// on one screen costs a v19 caller nothing either.
	// Spec v23: the scan-out the service predicted for this submit's woven frame
	// and for the next submit, from the caller's present feedback. The service
	// states it on the monotonic clock (os_monotonic_get_ns, the clock the
	// present-feedback reports are compared on: QPC ns on Windows,
	// CLOCK_MONOTONIC on Android and desktop Linux, one clock for every
	// process on the machine);
	// XrTime is that minus this instance's offset, the conversion every other
	// XrTime the runtime hands out goes through. A caller that does not chain
	// the struct is unaffected.
	XrWeaveOutputDisplayTimeDXR *out_display =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_WEAVE_OUTPUT_DISPLAY_TIME_DXR, XrWeaveOutputDisplayTimeDXR);
	if (out_display != NULL) {
		const bool dv = display_time.valid != 0 && display_time.display_time_ns > 0;
		struct time_state *ts = sess->sys->inst->timekeeping;
		out_display->valid = dv ? XR_TRUE : XR_FALSE;
		out_display->displayTime = dv ? time_state_monotonic_to_ts_ns(ts, display_time.display_time_ns) : 0;
		out_display->nextDisplayTime =
		    dv ? time_state_monotonic_to_ts_ns(ts, display_time.next_display_time_ns) : 0;
		out_display->refreshPeriod = dv ? display_time.refresh_period_ns : 0;
	}

	XrWeaveOutputRectPartsDXR *out_parts =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_WEAVE_OUTPUT_RECT_PARTS_DXR, XrWeaveOutputRectPartsDXR);
	if (out_parts != NULL) {
		XrResult pr = oxr_weave_fill_rect_parts(&log, sess, rect_count, rects, submit_segment_count, out_parts);
		if (pr != XR_SUCCESS) {
			return pr; // a dead connection only
		}
	}

#ifdef OXR_HAVE_DXR_cursor_depth
	XrCursorDepthLiftStateDXR *cursor_state =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_CURSOR_DEPTH_LIFT_STATE_DXR, XrCursorDepthLiftStateDXR);
	if (cursor_state != NULL) {
		cursor_state->drawnLiftMask = lift_cursor_mask;
	}
	// v8: what this submit's weave-rect cursor drew. Fetched only for a submit
	// that carried a request AND chained the state (a missing state = not drawn).
	XrCursorDepthWeaveStateDXR *weave_cursor_state =
	    OXR_GET_OUTPUT_FROM_CHAIN(output, XR_TYPE_CURSOR_DEPTH_WEAVE_STATE_DXR, XrCursorDepthWeaveStateDXR);
	if (weave_cursor_state != NULL) {
		struct xrt_weave_cursor_state cs;
		memset(&cs, 0, sizeof(cs));
		if (cursor_requested) {
			xrt_result_t sx = comp_ipc_client_compositor_weave_cursor_state(&sess->xcn->base, &cs);
			if (sx == XRT_ERROR_IPC_FAILURE) {
				OXR_CHECK_XRET_MSG(&log, sess, sx, "xrWeaveSubmitDXR: cursor state failed (xrt_result=%d)",
				                   (int)sx);
			}
		}
		weave_cursor_state->drawnRectMask = cs.drawn_rect_mask;
		weave_cursor_state->spriteGeneration = cs.sprite_generation;
		weave_cursor_state->drawnBounds.offset.x = cs.bounds_x;
		weave_cursor_state->drawnBounds.offset.y = cs.bounds_y;
		weave_cursor_state->drawnBounds.extent.width = cs.bounds_w;
		weave_cursor_state->drawnBounds.extent.height = cs.bounds_h;
	}
#else
	(void)lift_cursor_mask;
#endif

	bool need_export = !handed_out->exported || w != handed_out->last_w || h != handed_out->last_h;
	if (have_out && w != 0 && h != 0 && need_export) {
		bool have_tex = false;
		bool got_tex = false;
#ifdef XRT_OS_LINUX_DESKTOP
		// v10: a caller that chained XrWeaveOutputDmabufDXR gets the woven output
		// as a typed dma-buf (independent of the INPUT's kind); one that did not
		// keeps the stage-A OPAQUE_FD export in weavedTexture below.
		struct xrt_weave_dmabuf_output_desc od = {0};
		od.fd = -1;
		if (out_dmabuf != NULL) {
			xret = comp_ipc_client_compositor_weave_get_output_dmabuf(&sess->xcn->base, &have_tex, &od);
			if (xret != XRT_SUCCESS && release_fd >= 0) {
				close(release_fd); // not handing out a frame: drop its fence
			}
			OXR_CHECK_XRET_MSG(&log, sess, xret,
			                   "xrWeaveSubmitDXR: weave dma-buf output export failed (xrt_result=%d)", (int)xret);
			got_tex = have_tex && od.fd >= 0;
			if (got_tex) {
				out_dmabuf->fd = od.fd; // caller-owned from here (spec v10)
				out_dmabuf->width = od.width;
				out_dmabuf->height = od.height;
				out_dmabuf->drmFourcc = od.drm_fourcc;
				out_dmabuf->drmModifier = od.drm_modifier;
				out_dmabuf->planeCount = od.plane_count;
				for (uint32_t i = 0; i < od.plane_count && i < XR_WEAVE_DMABUF_MAX_PLANES_DXR; i++) {
					out_dmabuf->offsets[i] = od.offsets[i];
					out_dmabuf->strides[i] = od.strides[i];
				}
				out_dmabuf->size = od.size;
			}
		} else
#endif
		{
			uint32_t gw = 0, gh = 0;
			xrt_graphics_buffer_handle_t tex_h = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
			xret = comp_ipc_client_compositor_weave_get_output(&sess->xcn->base, &have_tex, &gw, &gh, &tex_h);
#ifdef OXR_WEAVE_HAVE_SYNC_FD
			if (xret != XRT_SUCCESS && release_fd >= 0) {
				close(release_fd);
			}
#endif
			// #1427: a designed "nothing to hand out" is XRT_SUCCESS with
			// have_tex == false (Windows before the output exists; Android while
			// the #1277 weave satellite presents it itself —
			// ipc_handle_weave_get_output never turns that into an error), and
			// stays a retry on the next frame. A real transport failure is NOT
			// that: XRT_ERROR_IPC_FAILURE must reach the caller as
			// XR_ERROR_INSTANCE_LOST like every other bridge here, instead of
			// being swallowed by an `== XRT_SUCCESS` test as "no handle".
			OXR_CHECK_XRET_MSG(&log, sess, xret,
			                   "xrWeaveSubmitDXR: weave output export failed (xrt_result=%d)", (int)xret);
			got_tex = have_tex && tex_h != XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
			if (got_tex) {
				// (intptr_t hop: on desktop Linux the handle is an OPAQUE_FD int.)
				output->weavedTexture = (void *)(intptr_t)tex_h;
			}
		}

		bool have_fence = false;
		xrt_graphics_sync_handle_t fence_h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
		xret = comp_ipc_client_compositor_weave_get_fence(&sess->xcn->base, &have_fence, &fence_h);
#ifdef OXR_WEAVE_HAVE_SYNC_FD
		if (xret != XRT_SUCCESS) {
			// Not handing out this frame: drop what it already produced.
			if (release_fd >= 0) {
				close(release_fd);
			}
#ifdef XRT_OS_LINUX_DESKTOP
			if (out_dmabuf != NULL && out_dmabuf->fd >= 0) {
				close(out_dmabuf->fd);
				out_dmabuf->fd = -1;
			}
#endif
		}
#endif
		OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveSubmitDXR: weave fence export failed (xrt_result=%d)",
		                   (int)xret);
		bool got_fence = have_fence && fence_h != XRT_GRAPHICS_SYNC_HANDLE_INVALID;
		if (got_fence) {
			// (intptr_t hop: the handle is an fd int on POSIX — macOS never
			// exports a fence (#759, completion is synchronous), and desktop
			// Linux's fence is v10's per-frame XrWeaveOutputSyncDXR instead, so
			// this branch fires on Windows HANDLEs only.)
			output->fence = (void *)(intptr_t)fence_h;
		}

		// #1427: arm the one-shot latch ONLY when every export this platform is
		// expected to produce actually produced a handle — the texture
		// everywhere, plus the fence on Windows (the caller cannot safely sample
		// the woven texture without it). Latching on a miss is what turned a
		// transient into a NULL weavedTexture for the life of the session.
		// The rule itself lives in oxr_weave_latch.h so it can be pinned on the
		// host without a service. v10's per-frame release fence is deliberately
		// NOT part of it (see oxr_weave_latch.h).
		if (oxr_weave_should_latch_export(oxr_weave_platform_exports_fence(), got_tex, got_fence)) {
			handed_out->exported = true;
			handed_out->last_w = w;
			handed_out->last_h = h;
			// One-off (never per-frame): pairs with the miss WARN below, so a
			// field log shows the whole latch class in two lines.
			if (handed_out->warned_export_miss && !handed_out->warned_export_recovered) {
				handed_out->warned_export_recovered = true;
				U_LOG_W(
				    "xrWeaveSubmitDXR: weave handle export RECOVERED at %ux%u — the caller now "
				    "has the woven texture%s (#1427).",
				    w, h, got_fence ? " + fence" : "");
			}
		} else if (!handed_out->warned_export_miss) {
			// One-off (never per-frame): the per-frame retry is otherwise
			// silent, so this is the only trace that a session ever ran without
			// a woven handle.
			handed_out->warned_export_miss = true;
			U_LOG_W(
			    "xrWeaveSubmitDXR: weave handle export produced nothing at %ux%u (texture=%s, "
			    "fence=%s) — NOT latching, will retry every frame (#1427).",
			    w, h, got_tex ? "yes" : "no", got_fence ? "yes" : "no");
		}
	}

#ifdef OXR_WEAVE_HAVE_SYNC_FD
	// v10 / v20 release fence, PER FRAME: to the caller if it asked for it,
	// otherwise honour the v9 synchronous contract for it by waiting here. (On
	// Android the service only produces one when asked, so the wait branch
	// sees -1 there.)
	if (out_sync != NULL) {
		out_sync->releaseFenceFd = release_fd; // caller-owned (or -1 = already complete)
	} else {
		weave_wait_and_close_release_fd(release_fd);
	}
#endif

#ifdef XRT_OS_ANDROID
	// Spec v20, XR_SUCCESS is now certain: the acquire fd the caller passed IN
	// is ours; the service holds its own copy, so the original is closed.
	if (acquire_fd >= 0) {
		close(acquire_fd);
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP

	// XR_SUCCESS is now certain: the fds the caller passed IN are ours. The
	// service holds its own copies, so these originals are simply closed.
	if (dmabuf_in != NULL) {
		close(in_desc.fd);
		if (dmabuf_ov != NULL) {
			close(ov_desc.fd);
		}
		if (acquire_fd >= 0) {
			close(acquire_fd);
		}
	}
#elif !defined(OXR_WEAVE_HAVE_SYNC_FD)
	(void)release_fd;
#endif

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveSubmitDXR(XrSession session, const XrWeaveSubmitInfoDXR *submitInfo, XrWeaveOutputDXR *output)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveSubmitDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, submitInfo, XR_TYPE_WEAVE_SUBMIT_INFO_DXR);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, output, XR_TYPE_WEAVE_OUTPUT_DXR);

	if (!oxr_weave_session_is_ipc(sess)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveSubmitDXR: the weave service is only available on the "
		                 "out-of-process (service) path");
	}

	struct oxr_weave_scope scope;
	XrResult res = oxr_weave_scope_enter(&log, sess, submitInfo->next, &scope);
	if (res != XR_SUCCESS) {
		return res;
	}
	const bool implicit = scope.win == NULL;
	res = weave_submit(&log, sess, scope.win, submitInfo, output);
	oxr_weave_scope_leave(&scope);
	if (implicit && res == XR_SUCCESS) {
		oxr_weave_latch_implicit(sess);
	}
	return res;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveSnapWindowRectDXR(XrSession session,
                             const XrRect2Di *originRect,
                             const XrRect2Di *targetRect,
                             XrRect2Di *snappedRect)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveSnapWindowRectDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);
	OXR_VERIFY_ARG_NOT_NULL(&log, originRect);
	OXR_VERIFY_ARG_NOT_NULL(&log, targetRect);
	OXR_VERIFY_ARG_NOT_NULL(&log, snappedRect);

	// Only the top-left is phase-snapped; the size passes through unchanged.
	// On no DP snap support every route below returns the target unchanged, so
	// the result is always a valid rect.
	int32_t sx = targetRect->offset.x, sy = targetRect->offset.y;

	if (!oxr_weave_session_is_ipc(sess)) {
		/*
		 * In-process route (#1588). Unlike every other entry point here
		 * this one needs no weave service: it moves no pixels and owns no
		 * transport — it asks the display processor a question. The window
		 * owner on desktop Linux is the APP (an X11 handle app dragging its
		 * own undecorated window), and it is in-process by construction, so
		 * refusing here would put the snap out of reach of the only caller
		 * that can act on it.
		 */
#if defined(XRT_HAVE_VK_NATIVE_COMPOSITOR) && defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
		if (sess->is_vk_native_compositor) {
			// Identity when the DP has no snap_window_rect slot
			// (sim_display, any plug-in built before #1588) — the outputs
			// are written either way, so the return value only says
			// whether the position moved.
			(void)comp_vk_native_compositor_snap_window_rect(&sess->xcn->base, originRect->offset.x,
			                                                 originRect->offset.y, targetRect->offset.x,
			                                                 targetRect->offset.y, &sx, &sy);
			snappedRect->offset.x = sx;
			snappedRect->offset.y = sy;
			snappedRect->extent = targetRect->extent;
			return XR_SUCCESS;
		}
#endif
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
		if (sess->is_metal_native_compositor) {
			// Backing px of the Metal DP's lattice; identity when the DP has
			// no snap_window_rect slot (sim_display by default, older
			// plug-ins) or declines (no tracked viewer yet).
			(void)comp_metal_compositor_snap_window_rect(&sess->xcn->base, originRect->offset.x,
			                                             originRect->offset.y, targetRect->offset.x,
			                                             targetRect->offset.y, &sx, &sy);
			snappedRect->offset.x = sx;
			snappedRect->offset.y = sy;
			snappedRect->extent = targetRect->extent;
			return XR_SUCCESS;
		}
#endif
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveSnapWindowRectDXR: no in-process snap route for this session's "
		                 "compositor (the rest of the weave service is out-of-process only)");
	}

	XrResult kind_res = oxr_weave_check_implicit(&log, sess);
	if (kind_res != XR_SUCCESS) {
		return kind_res;
	}

	bool snapped = false;
	xrt_result_t xret = comp_ipc_client_compositor_weave_snap_window_rect(
	    &sess->xcn->base, originRect->offset.x, originRect->offset.y, targetRect->offset.x, targetRect->offset.y,
	    &snapped, &sx, &sy);
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveSnapWindowRectDXR: snap failed (xrt_result=%d)", (int)xret);

	snappedRect->offset.x = sx;
	snappedRect->offset.y = sy;
	snappedRect->extent = targetRect->extent;
	return XR_SUCCESS;
}

#if defined(XRT_HAVE_VK_NATIVE_COMPOSITOR) && defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
//! u_snap_grid_point_fn over the in-process vk_native DP's per-point snap.
static bool
grid_point_vk_native(void *userdata,
                     int32_t origin_x,
                     int32_t origin_y,
                     int32_t target_x,
                     int32_t target_y,
                     int32_t *out_x,
                     int32_t *out_y)
{
	return comp_vk_native_compositor_snap_window_rect((struct xrt_compositor *)userdata, origin_x, origin_y,
	                                                  target_x, target_y, out_x, out_y);
}
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
//! u_snap_grid_point_fn over the in-process Metal DP's per-point snap (ADR-050).
static bool
grid_point_metal_native(void *userdata,
                        int32_t origin_x,
                        int32_t origin_y,
                        int32_t target_x,
                        int32_t target_y,
                        int32_t *out_x,
                        int32_t *out_y)
{
	return comp_metal_compositor_snap_window_rect((struct xrt_compositor *)userdata, origin_x, origin_y, target_x,
	                                              target_y, out_x, out_y);
}
#endif

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveSnapWindowGridDXR(XrSession session,
                             const XrWeaveSnapGridInfoDXR *gridInfo,
                             uint32_t pointCapacityInput,
                             uint32_t *pointCountOutput,
                             XrWeaveSnapGridPointDXR *points,
                             XrBool32 *declined)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveSnapWindowGridDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, gridInfo, XR_TYPE_WEAVE_SNAP_GRID_INFO_DXR);
	OXR_VERIFY_ARG_NOT_NULL(&log, pointCountOutput);

	// Same shape the IPC wire and every service arm validate (u_snap_grid.h):
	// bounded before anything is allocated or looped.
	const struct u_snap_grid grid = {
	    .origin_x = gridInfo->originRect.offset.x,
	    .origin_y = gridInfo->originRect.offset.y,
	    .first_x = gridInfo->firstTarget.x,
	    .first_y = gridInfo->firstTarget.y,
	    .step_x = gridInfo->step.width,
	    .step_y = gridInfo->step.height,
	    .count_x = gridInfo->countX,
	    .count_y = gridInfo->countY,
	};
	const char *why = NULL;
	if (!u_snap_grid_validate(&grid, &why)) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "(gridInfo) %s", why);
	}
	const uint32_t n = u_snap_grid_point_count(&grid);
	*pointCountOutput = n;
	if (pointCapacityInput == 0) {
		return XR_SUCCESS; // two-call idiom: the count only, nothing evaluated
	}
	if (pointCapacityInput < n) {
		return oxr_error(&log, XR_ERROR_SIZE_INSUFFICIENT, "(pointCapacityInput == %u) need %u",
		                 pointCapacityInput, n);
	}
	OXR_VERIFY_ARG_NOT_NULL(&log, points);
	// XrWeaveSnapGridPointDXR is exactly the {int8 dx, int8 dy} pair
	// u_snap_grid writes, so the loop fills the caller's array directly.
	int8_t *out = (int8_t *)points;
	bool dec = false;

	if (!oxr_weave_session_is_ipc(sess)) {
		// In-process: the same route the per-point call takes (#1588), looped
		// here. Anywhere that call reports FEATURE_UNSUPPORTED, so does this.
#if defined(XRT_HAVE_VK_NATIVE_COMPOSITOR) && defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
		if (sess->is_vk_native_compositor) {
			u_snap_grid_eval(&grid, grid_point_vk_native, &sess->xcn->base, out, &dec, NULL, NULL);
			if (declined != NULL) {
				*declined = dec ? XR_TRUE : XR_FALSE;
			}
			return XR_SUCCESS;
		}
#endif
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
		if (sess->is_metal_native_compositor) {
			u_snap_grid_eval(&grid, grid_point_metal_native, &sess->xcn->base, out, &dec, NULL, NULL);
			if (declined != NULL) {
				*declined = dec ? XR_TRUE : XR_FALSE;
			}
			return XR_SUCCESS;
		}
#endif
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveSnapWindowGridDXR: no in-process snap route for this session's "
		                 "compositor (the rest of the weave service is out-of-process only)");
	}

	struct oxr_weave_scope scope;
	XrResult res = oxr_weave_scope_enter(&log, sess, gridInfo->next, &scope); // spec v27: which window
	if (res != XR_SUCCESS) {
		return res;
	}
	xrt_result_t xret = comp_ipc_client_compositor_weave_snap_window_grid(&sess->xcn->base, &grid, out, &dec);
	oxr_weave_scope_leave(&scope);
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveSnapWindowGridDXR: grid snap failed (xrt_result=%d)", (int)xret);
	if (declined != NULL) {
		*declined = dec ? XR_TRUE : XR_FALSE;
	}
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveGetInputFenceDXR(XrSession session, void **inputFence)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveGetInputFenceDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);
	OXR_VERIFY_ARG_NOT_NULL(&log, inputFence);
	*inputFence = NULL;

#if defined(XR_USE_PLATFORM_WIN32)
	if (!oxr_weave_session_is_ipc(sess)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveGetInputFenceDXR: the weave service is only available on the "
		                 "out-of-process (service) path");
	}
	bool have = false;
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xrt_result_t xret = comp_ipc_client_compositor_weave_get_input_fence(&sess->xcn->base, &have, &h);
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveGetInputFenceDXR: export failed (xrt_result=%d)", (int)xret);
	if (!have || h == XRT_GRAPHICS_SYNC_HANDLE_INVALID) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "xrWeaveGetInputFenceDXR: no input fence");
	}
	sess->weave.input_fence_exported = true;
	*inputFence = (void *)h; // a NEW handle, the caller's to close
	return XR_SUCCESS;
#else
	return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED, "xrWeaveGetInputFenceDXR: Windows only (spec v24)");
#endif
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveSetScreenFlatRegionsDXR(XrSession session, uint32_t rectCount, const XrRect2Di *screenRects)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWeaveSetScreenFlatRegionsDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);

	if (rectCount > XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrWeaveSetScreenFlatRegionsDXR: rectCount (%u) must be "
		                 "0..XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR (%u)",
		                 rectCount, (uint32_t)XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR);
	}
	// rectCount 0 CLEARS the latch, so screenRects is only required when there is
	// something to read.
	if (rectCount > 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, screenRects);
	}

	if (!oxr_weave_session_is_ipc(sess)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveSetScreenFlatRegionsDXR: the weave service is only available on the "
		                 "out-of-process (service) path");
	}
	XrResult kind_res = oxr_weave_check_implicit(&log, sess);
	if (kind_res != XR_SUCCESS) {
		return kind_res;
	}

	struct xrt_rect rects[XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR];
	for (uint32_t i = 0; i < rectCount; i++) {
		// xrt_offset names its fields w/h; they are x/y here. Absolute PHYSICAL
		// screen pixels — unlike the per-submit list these are not
		// window-relative, so no origin is applied on this side.
		rects[i].offset.w = screenRects[i].offset.x;
		rects[i].offset.h = screenRects[i].offset.y;
		rects[i].extent.w = (int)screenRects[i].extent.width;
		rects[i].extent.h = (int)screenRects[i].extent.height;
	}

	xrt_result_t xret = comp_ipc_client_compositor_weave_set_screen_flat_regions(&sess->xcn->base, rectCount,
	                                                                            rectCount > 0 ? rects : NULL);
	OXR_CHECK_XRET_MSG(&log, sess, xret, "xrWeaveSetScreenFlatRegionsDXR: latch failed (xrt_result=%d)", (int)xret);
	oxr_weave_latch_implicit(sess);
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveExportIpcConnectionDXR(XrInstance instance, XrWeaveIpcConnectionDXR *connection)
{
	OXR_TRACE_MARKER();

	struct oxr_instance *inst = NULL;
	struct oxr_logger log;
	OXR_VERIFY_INSTANCE_AND_INIT_LOG(&log, instance, inst, "xrWeaveExportIpcConnectionDXR");
	OXR_VERIFY_EXTENSION(&log, inst, DXR_weave);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, connection, XR_TYPE_WEAVE_IPC_CONNECTION_DXR);

	connection->handle = NULL;
	connection->fd = -1;

	// Instance-level, so there is no session to read session_is_ipc() off — and
	// deliberately so: a broker is not required to be a present-owner, and may
	// well export before it ever creates a session. Reject only when we can
	// POSITIVELY prove this instance is in-process (a system compositor exists
	// and says so); otherwise let the connect itself be the test.
	struct xrt_system_compositor *xsysc = inst->system.xsysc;
	if (xsysc != NULL && !xsysc->info.is_service_mode) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "xrWeaveExportIpcConnectionDXR: there is no IPC connection to export on an "
		                 "in-process session");
	}

	xrt_ipc_handle_t exported = XRT_IPC_HANDLE_INVALID;
	xrt_result_t xret = ipc_client_connection_export(u_log_get_global_level(), &exported);
	if (xret != XRT_SUCCESS) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
		                 "xrWeaveExportIpcConnectionDXR: could not open a service endpoint "
		                 "(xrt_result=%d)",
		                 (int)xret);
	}

#ifdef XRT_OS_WINDOWS
	connection->handle = (void *)exported;
#else
	connection->fd = (int32_t)exported;
#endif
	return XR_SUCCESS;
}

#endif // OXR_HAVE_DXR_weave
