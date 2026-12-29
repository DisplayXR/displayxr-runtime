// Copyright 2020-2023, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Common client side code.
 * @author Pete Black <pblack@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup ipc_client
 */

#pragma once

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_config_os.h"

#include "util/u_threading.h"
#include "util/u_logging.h"

#include "shared/ipc_utils.h"
#include "shared/ipc_protocol.h"
#include "shared/ipc_message_channel.h"

#include <stdio.h>


/*
 *
 * Logging
 *
 */

#define IPC_TRACE(IPC_C, ...) U_LOG_IFL_T((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_DEBUG(IPC_C, ...) U_LOG_IFL_D((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_INFO(IPC_C, ...) U_LOG_IFL_I((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_WARN(IPC_C, ...) U_LOG_IFL_W((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_ERROR(IPC_C, ...) U_LOG_IFL_E((IPC_C)->imc.log_level, __VA_ARGS__)

#define IPC_CHK_AND_RET(IPC_C, ...) U_LOG_CHK_AND_RET((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_CHK_WITH_GOTO(IPC_C, ...) U_LOG_CHK_WITH_GOTO((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_CHK_WITH_RET(IPC_C, ...) U_LOG_CHK_WITH_RET((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_CHK_ONLY_PRINT(IPC_C, ...) U_LOG_CHK_ONLY_PRINT((IPC_C)->imc.log_level, __VA_ARGS__)
#define IPC_CHK_ALWAYS_RET(IPC_C, ...) U_LOG_CHK_ALWAYS_RET((IPC_C)->imc.log_level, __VA_ARGS__)


/*
 *
 * Structs
 *
 */

struct xrt_compositor_native;


/*!
 * Connection.
 */
struct ipc_connection
{
	struct ipc_message_channel imc;

	struct ipc_shared_memory *ism;
	xrt_shmem_handle_t ism_handle;

	struct os_mutex mutex;

	/*!
	 * browser#103 / #1056: this connection was ADOPTED (handed to us
	 * already-connected) rather than dialled by us. The transport end was
	 * therefore created by some other process, which is what the OS reports as
	 * the peer — see ipc_client_connection_adopt_fd / _adopt_handle.
	 */
	bool adopted;

#ifdef XRT_OS_ANDROID
	struct ipc_client_android *ica;
#endif // XRT_OS_ANDROID
};


/*
 *
 * Internal functions.
 *
 */

/*!
 * Create an IPC client system compositor.
 *
 * It owns a special implementation of the @ref xrt_system_compositor interface.
 *
 * This actually creates an IPC client "native" compositor with deferred
 * initialization. The @ref ipc_client_create_native_compositor function
 * actually completes the deferred initialization of the compositor, effectively
 * finishing creation of a compositor IPC proxy.
 *
 * @param ipc_c IPC connection
 * @param xina Optional native image allocator for client-side allocation. Takes
 * ownership if one is supplied.
 * @param xdev Taken in but not used currently @todo remove this param?
 * @param[out] out_xcs Pointer to receive the created xrt_system_compositor.
 */
xrt_result_t
ipc_client_create_system_compositor(struct ipc_connection *ipc_c,
                                    struct xrt_image_native_allocator *xina,
                                    struct xrt_device *xdev,
                                    struct xrt_system_compositor **out_xcs);

/*!
 * Create a native compositor from a system compositor, this is used instead
 * of the normal xrt_system_compositor::create_native_compositor function
 * because it doesn't support events being generated on the app side. This will
 * also create the session on the service side.
 *
 * @param xsysc        IPC created system compositor.
 * @param xsi          Session information struct.
 * @param[out] out_xcn Pointer to receive the created xrt_compositor_native.
 */
xrt_result_t
ipc_client_create_native_compositor(struct xrt_system_compositor *xsysc,
                                    const struct xrt_session_info *xsi,
                                    struct xrt_compositor_native **out_xcn);

struct xrt_device *
ipc_client_hmd_create(struct ipc_connection *ipc_c, struct xrt_tracking_origin *xtrack, uint32_t device_id);

struct xrt_device *
ipc_client_device_create(struct ipc_connection *ipc_c, struct xrt_tracking_origin *xtrack, uint32_t device_id);

struct xrt_system *
ipc_client_system_create(struct ipc_connection *ipc_c, struct xrt_system_compositor *xsysc);

struct xrt_space_overseer *
ipc_client_space_overseer_create(struct ipc_connection *ipc_c);

struct xrt_system_devices *
ipc_client_system_devices_create(struct ipc_connection *ipc_c);

struct xrt_session *
ipc_client_session_create(struct ipc_connection *ipc_c);

/*!
 * Pull per-client workspace window metrics over IPC.
 *
 * Only safe to call when `xc` is known to be an ipc_client_compositor
 * (e.g. the OpenXR state tracker's IPC branch in
 * `oxr_session_get_window_metrics`). Returns false if the call fails
 * or the server reports no valid per-client slot — caller should fall
 * back to display-dimension metrics.
 */
struct xrt_compositor;
struct xrt_window_metrics;

bool
comp_ipc_client_compositor_get_window_metrics(struct xrt_compositor *xc, struct xrt_window_metrics *out_metrics);

/*!
 * Multi-screen M6/M3 over IPC (ADR-047 Amendment 3) — same gating contract as
 * comp_ipc_client_compositor_get_window_metrics (only valid when @p xc is an
 * ipc_client_compositor).
 *
 * - `segments_enable`: ask the service to weave this session's window per
 *   screen when it spans monitors (the service owns the screen registry;
 *   @p pinned_display_id is the session's XrSessionDisplayBindingDXR pin, 0 =
 *   none). Sent once, at session create.
 * - `get_segment_metrics`: the segment table the service's last weave of this
 *   window took, eyes predicted now (count 0 = one view set). False on an
 *   empty table or a failed call.
 * - `set_view_routing`: where each segment's views are in the next frame's
 *   projection layer (count 0 = unrouted). Best-effort.
 */
struct xrt_segment_metrics;
struct xrt_segment_view_routing;

void
comp_ipc_client_compositor_segments_enable(struct xrt_compositor *xc, uint64_t pinned_display_id);

bool
comp_ipc_client_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics);

void
comp_ipc_client_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing);

/*!
 * ADR-047 Amendment 10 over IPC: the rendering-mode table this client's app is
 * told, as the service computed it from where the client's window (or the
 * present-owner window it shares) is. Read from the client's shared memory —
 * no round trip, so it is cheap per locate / poll. @return its validity
 * (invalid = the head device's table stands).
 */
struct xrt_effective_mode_table;
bool
comp_ipc_client_compositor_get_effective_table(struct xrt_compositor *xc, struct xrt_effective_mode_table *out);

/*!
 * XR_DXR_display_info v25 over IPC: tell the service whether this client's
 * locates are fixed-viewer (XrViewLocateFixedViewerDXR) — framed for the
 * nominal viewer, asking the service-hosted viewer tracking for nothing. The
 * service applies it to every view / eye / segment query from this client
 * until the next call. Sent on change only. The system-compositor variant
 * serves sessions without a compositor (same contract as the
 * get_predicted_eye_positions pair). False on a failed call.
 */
struct xrt_system_compositor;

bool
comp_ipc_client_compositor_set_fixed_viewer(struct xrt_compositor *xc, bool fixed);

bool
comp_ipc_client_system_compositor_set_fixed_viewer(struct xrt_system_compositor *xsysc, bool fixed);

/*!
 * XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4): hand the service this
 * frame's runtime-drawn cursor request (call it right before the commit it
 * belongs to). The service answers with the outcome of the PREVIOUS request
 * (#1952; its draw happens at or after that commit), which this writes into
 * @p req's report.
 *
 * Same gating contract as comp_ipc_client_compositor_get_window_metrics. The
 * app's own sprite swapchain does not cross yet: such a request is refused
 * here (SPRITE_UNUSABLE) without IPC traffic.
 *
 * @return true when @p req's report was written (an answer exists); false
 *         before the service has answered anything, or on IPC failure.
 */
struct u_cursor_draw_request;

bool
comp_ipc_client_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req);

/*!
 * XR_DXR_cursor_depth v7 over IPC (ADR-046 Amendment 3 point 6): hand the
 * D3D11 service this frame's measured-disparity request (for the commit that
 * follows) and keep the newest measurement it returns. Same gating contract as
 * comp_ipc_client_compositor_set_cursor_draw_request.
 *
 * @return false on IPC failure (the placement then has no content).
 */
struct u_cursor_measure_request;
struct u_cursor_measure_result;

bool
comp_ipc_client_compositor_set_cursor_measure_request(struct xrt_compositor *xc,
                                                      const struct u_cursor_measure_request *req);

/*!
 * The newest measurement comp_ipc_client_compositor_set_cursor_measure_request
 * received. @return @p out->valid.
 */
bool
comp_ipc_client_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out);

/*!
 * XR_DXR_weave v19 (#1884, ADR-047 Amendment 4): the per-screen segment table
 * of this present-owner's last weave, every screen's eyes included (count 0 =
 * woven by one display processor). Zeroed on any failure; the result is
 * XRT_ERROR_IPC_FAILURE only for a dead connection.
 */
xrt_result_t
comp_ipc_client_compositor_weave_get_segments(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics);

/*!
 * Phase 2 workspace_sync_fence bridges. Same gating contract as
 * comp_ipc_client_compositor_get_window_metrics — only valid when @p xc is
 * an ipc_client_compositor. Used by the D3D11 client compositor to import
 * the per-IPC-client shared `ID3D11Fence` once and to ship the per-frame
 * monotonic value through the existing layer-sync RPC each xrEndFrame.
 *
 * `comp_ipc_client_compositor_get_workspace_sync_fence` fetches the handle
 * from the service. `out_have_fence` is set to false when the underlying
 * native compositor is not the D3D11 service compositor (legacy path runs
 * unchanged) or when the service-side fence creation failed.
 *
 * `comp_ipc_client_compositor_set_workspace_sync_fence_value` caches the
 * latest value the client just signaled; the next layer-sync RPC ships it
 * to the service. Calling with `value=0` is the "no fence" sentinel and is
 * what legacy / non-D3D11 client paths leave it as.
 */
#include "xrt/xrt_handles.h"

xrt_result_t
comp_ipc_client_compositor_get_workspace_sync_fence(struct xrt_compositor *xc,
                                                    bool *out_have_fence,
                                                    xrt_graphics_sync_handle_t *out_handle);

void
comp_ipc_client_compositor_set_workspace_sync_fence_value(struct xrt_compositor *xc, uint64_t value);

/*!
 * #1215 -- fetch the per-client service->client "read executed" fence. The
 * service signals it (with the client's own workspace_sync value) once every
 * read it will ever make of that commit's swapchain images has been queued on
 * its immediate context; a client waits on it in `wait_image` before letting
 * the app rewrite the single shared swapchain image. Reverse direction of
 * `workspace_sync_fence`; `out_have_fence` false = service too old / non-D3D11
 * backend / creation failed, and the client must leave wait_image unchanged.
 */
xrt_result_t
comp_ipc_client_compositor_get_read_done_fence(struct xrt_compositor *xc,
                                               bool *out_have_fence,
                                               xrt_graphics_sync_handle_t *out_handle);

/*!
 * #551 — fetch the per-client SHARED transparent-output texture handle (+ its
 * pixel dims) the service weaves into, for the client to present transparently
 * via its own DirectComposition swap chain. `out_have_output` is false unless
 * the native compositor is the D3D11 service compositor AND the client
 * requested a transparent background. Same gating contract as the workspace
 * fence accessors.
 */
xrt_result_t
comp_ipc_client_compositor_get_transparent_output(struct xrt_compositor *xc,
                                                  bool *out_have_output,
                                                  uint32_t *out_width,
                                                  uint32_t *out_height,
                                                  uint64_t *out_hwnd,
                                                  xrt_graphics_buffer_handle_t *out_handle);

/*!
 * #551 — fetch the service→client transparent-output fence handle (service
 * signals after each weave; client GPU-waits before presenting).
 */
xrt_result_t
comp_ipc_client_compositor_get_transparent_output_fence(struct xrt_compositor *xc,
                                                        bool *out_have_fence,
                                                        xrt_graphics_sync_handle_t *out_handle);

/*!
 * XR_DXR_weave bridges (#625) — the window-bound synchronous weave service.
 * The OpenXR state tracker (oxr_weave.c) forward-declares these and the runtime
 * DLL links them; only valid when `xc` is an ipc_client_compositor (service
 * path). The DP weaves server-side (ADR-007 / ADR-019).
 *
 * @c weave_bind_window registers the present-owner's HWND for DP phase-snap.
 * @c weave_submit hands a pre-weave SBS texture (in_handle) + window-relative
 *   rect(s) across per frame and returns the weaved dims + the fence wait
 *   value. @p rect_count == 0 selects the legacy single-rect layout
 *   (@p rect_x/y/w/h, element-sized SBS-atlas input, spec v2 wire bytes);
 *   @p rect_count 1..IPC_WEAVE_SUBMIT_RECTS_MAX selects the spec-v3 batch
 *   layout (window-sized input, each rect's content at its own window
 *   position, @p rects used, @p rect_x/y/w/h ignored).
 *   @p flat_rect_count / @p flat_rects (spec v8) name regions of the submit that
 *   must be physically FLAT; the service publishes union(rects) minus
 *   union(flat_rects) as the per-region hardware wish. Advisory and hardware-only
 *   — 0 is byte-for-byte pre-v8.
 *   @p mono_in_2d (spec v13): while the session's hardware state is 2D, the
 *   desktop-Linux engine presents one view (stereo: the left) flat instead of weaving.
 *   @p out_segment_count (optional, spec v19 cheap split signal): how many
 *   screens the service wove this submit on — 0 for a window on one screen, so
 *   the caller fetches the per-screen table (weave_get_segments) only past 0.
 * @c weave_set_screen_flat_regions latches the STICKY screen-space flat regions
 *   (spec v8, absolute physical screen px, held until the next call).
 * @c weave_get_output / @c weave_get_fence fetch the persistent server-allocated
 *   weaved-texture handle + fence handle ONCE (the caller caches them).
 */
xrt_result_t
comp_ipc_client_compositor_weave_bind_window(struct xrt_compositor *xc, uint64_t hwnd);

/*
 * XR_DXR_weave v27 (ADR-067): window objects.
 *
 * _create / _destroy make and drop the service's window. Every other weave
 * bridge acts on the session's implicit window unless it runs between _begin(id)
 * and _end, which name the window it is about; the state tracker holds a
 * per-session lock across that bracket. _submit_empty is the submit of a window
 * without a 3D area. _last_state / _end report what the bracket's last submit did.
 * _locate_views (next to its session-wide twin below) names its window itself and
 * needs no bracket.
 */
struct xrt_weave_window_geometry; // xrt/xrt_display_metrics.h
struct xrt_weave_window_state;    // xrt/xrt_display_metrics.h

xrt_result_t
comp_ipc_client_compositor_weave_window_create(struct xrt_compositor *xc,
                                               uint64_t hwnd,
                                               const struct xrt_weave_window_geometry *geometry,
                                               uint32_t *out_window_id);

xrt_result_t
comp_ipc_client_compositor_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id);

void
comp_ipc_client_compositor_weave_window_begin(struct xrt_compositor *xc, uint32_t window_id);

void
comp_ipc_client_compositor_weave_window_end(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state);

void
comp_ipc_client_compositor_weave_window_last_state(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state);

xrt_result_t
comp_ipc_client_compositor_weave_window_submit_empty(struct xrt_compositor *xc);

struct xrt_weave_woven_origin; // xrt/xrt_weave_dmabuf.h
struct xrt_weave_display_time; // xrt/xrt_display_metrics.h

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

/*!
 * XR_DXR_cursor_depth v8 (ADR-046 Amendment 4): stage the weave-rect cursor
 * request of the NEXT weave_submit on this connection. Sent only by a submit
 * that chained XrCursorDepthWeaveRequestDXR (zero cost otherwise).
 */
xrt_result_t
comp_ipc_client_compositor_weave_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req);

/*!
 * XR_DXR_weave v21: present feedback for earlier woven frames of this
 * present-owner session (XrWeaveSubmitPresentFeedbackDXR). Sent only by a
 * submit that chained the struct with at least one entry, and only where the
 * service's weave engine acts on it (Android) — zero cost otherwise.
 */
xrt_result_t
comp_ipc_client_compositor_weave_present_feedback(struct xrt_compositor *xc,
                                                  const struct xrt_weave_present_feedback *feedback);

/*!
 * XR_DXR_cursor_depth v8: hand over the texture carrier of a new sprite
 * generation (the handle is copied, not consumed). Sent on a sprite change only.
 */
xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_texture(struct xrt_compositor *xc,
                                                       xrt_graphics_buffer_handle_t handle,
                                                       const struct xrt_weave_cursor_sprite_texture *info);

#ifdef XRT_OS_LINUX_DESKTOP
struct xrt_weave_dmabuf_desc;
/*!
 * XR_DXR_cursor_depth v10: the texture carrier of a new sprite as a dma-buf
 * (desktop Linux). @p desc->fd stays the caller's.
 */
xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_dmabuf(struct xrt_compositor *xc,
                                                      const struct xrt_weave_dmabuf_desc *desc,
                                                      const struct xrt_weave_cursor_sprite_texture *info);
#endif

//! XR_DXR_cursor_depth v8: what the last weave_submit's cursor request drew.
xrt_result_t
comp_ipc_client_compositor_weave_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state);

/*!
 * Workspace controller bridges (XR_DXR_spatial_workspace).
 *
 * Thin accessors used by the OpenXR state tracker to dispatch workspace
 * extension calls over IPC. Each extracts the underlying ipc_connection from
 * the compositor and calls the matching generated RPC. Same gating contract
 * as comp_ipc_client_compositor_get_window_metrics — only valid when `xc` is
 * an ipc_client_compositor.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_activate(struct xrt_compositor *xc);

xrt_result_t
comp_ipc_client_compositor_workspace_deactivate(struct xrt_compositor *xc);

/*!
 * Tier 0 modal-dialog hook (GH #227, Win32 workspace shell only). Called
 * from the in-app `WH_CBT` hook when an owned modal popup is created /
 * destroyed against the (hidden) app HWND. Server-side, this updates the
 * per-client `modal_open` flag used by the workspace input event drain
 * (MODAL_OPEN / MODAL_CLOSE emission to the controller) and by the
 * compositor's frame-starvation timeout extension. Same gating contract
 * as the other bridges — only valid when @p xc is an ipc_client_compositor.
 */
xrt_result_t
comp_ipc_client_compositor_session_set_modal_state(struct xrt_compositor *xc, bool is_open);

/*!
 * XR_DXR_workspace_file_dialog Tier 1: app-side `xrRequestFilePickerDXR`
 * dispatches here. The runtime forwards the (info) struct to the active
 * workspace controller and returns a monotonic 64-bit request_id; the
 * eventual completion is delivered through the session event channel as
 * @ref XRT_SESSION_EVENT_FILE_PICKER_COMPLETE.
 */
struct ipc_file_picker_info;
struct ipc_file_picker_result_path;
xrt_result_t
comp_ipc_client_compositor_session_request_file_picker(struct xrt_compositor *xc,
                                                       const struct ipc_file_picker_info *info,
                                                       uint64_t *out_request_id);

/*!
 * Controller-only: read the picker info for a pending request by id.
 * Backs xrGetFilePickerRequestDXR.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_get_file_picker_request(struct xrt_compositor *xc,
                                                             uint64_t request_id,
                                                             uint32_t *out_found,
                                                             uint32_t *out_client_id,
                                                             struct ipc_file_picker_info *out_info);

/*!
 * Controller-only: deliver a picker result. Backs xrCompleteFilePickerDXR.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_file_dialog_result(struct xrt_compositor *xc,
                                                        uint64_t request_id,
                                                        uint32_t result_code,
                                                        const struct ipc_file_picker_result_path *path);

xrt_result_t
comp_ipc_client_compositor_workspace_get_state(struct xrt_compositor *xc, bool *out_active);

xrt_result_t
comp_ipc_client_compositor_workspace_add_capture_client(struct xrt_compositor *xc,
                                                        uint64_t hwnd,
                                                        uint32_t *out_client_id);

xrt_result_t
comp_ipc_client_compositor_workspace_remove_capture_client(struct xrt_compositor *xc, uint32_t client_id);

struct xrt_pose;

xrt_result_t
comp_ipc_client_compositor_workspace_set_window_pose(struct xrt_compositor *xc,
                                                     uint32_t client_id,
                                                     const struct xrt_pose *pose,
                                                     float width_m,
                                                     float height_m);

xrt_result_t
comp_ipc_client_compositor_workspace_get_window_pose(struct xrt_compositor *xc,
                                                     uint32_t client_id,
                                                     struct xrt_pose *out_pose,
                                                     float *out_width_m,
                                                     float *out_height_m);

xrt_result_t
comp_ipc_client_compositor_workspace_set_window_visibility(struct xrt_compositor *xc,
                                                           uint32_t client_id,
                                                           bool visible);

xrt_result_t
comp_ipc_client_compositor_workspace_set_focused_client(struct xrt_compositor *xc, uint32_t client_id);

xrt_result_t
comp_ipc_client_compositor_workspace_set_reserved_keys(struct xrt_compositor *xc,
                                                       const struct ipc_workspace_reserved_keys *table);

/*!
 * spec_version 25 (ADR-052): the workspace's screens, and a window placement
 * in any screen's display space.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_enumerate_screens(struct xrt_compositor *xc,
                                                       struct ipc_workspace_screen_list *out_list);
xrt_result_t
comp_ipc_client_compositor_workspace_set_window_placement(struct xrt_compositor *xc,
                                                          uint32_t client_id,
                                                          const struct ipc_workspace_window_placement *placement);
xrt_result_t
comp_ipc_client_compositor_workspace_get_window_placement(struct xrt_compositor *xc,
                                                          uint32_t client_id,
                                                          struct ipc_workspace_window_placement *out_placement);

xrt_result_t
comp_ipc_client_compositor_workspace_get_focused_client(struct xrt_compositor *xc, uint32_t *out_client_id);

xrt_result_t
comp_ipc_client_compositor_workspace_set_client_frame_rate_cap(struct xrt_compositor *xc,
                                                               uint32_t client_id,
                                                               float max_fps);

/*!
 * Phase 2.D: drain the workspace public-event ring.
 *
 * The state tracker passes an opaque buffer + size so it does not need to
 * include shared/ipc_protocol.h. The wire-format event size is
 * @p event_stride bytes; capacity is @p event_capacity entries (clamped to
 * IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX server-side). On return, @p out_count
 * is the number of events actually written.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_enumerate_input_events(struct xrt_compositor *xc,
                                                            uint32_t requested_capacity,
                                                            uint32_t *out_count,
                                                            void *out_events_buf,
                                                            size_t event_stride,
                                                            size_t event_buf_capacity);

/*!
 * XR_DXR_workspace_client_input: drain this content session's routed workspace
 * input into @p out_events (an XrWorkspaceClientInputEventDXR array of
 * @p capacity entries, opaque here so st_oxr's callers need no IPC types).
 * capacity 0 makes no call and drains nothing.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_client_enumerate_input_events(struct xrt_compositor *xc,
                                                                   uint32_t capacity,
                                                                   uint32_t *out_count,
                                                                   void *out_events);

xrt_result_t
comp_ipc_client_compositor_workspace_pointer_capture_set(struct xrt_compositor *xc,
                                                         bool enabled,
                                                         uint32_t button);

/*!
 * Phase 2.I-prequel: capture the workspace composite frame to disk.
 *
 * Bridge accepts raw fields (matching the wire-format struct ipc_capture_request
 * input + ipc_capture_result output) so st_oxr does not see IPC types. The state
 * tracker translates between public XrWorkspaceCaptureRequestDXR/ResultEXT and
 * these primitives.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_capture_frame(struct xrt_compositor *xc,
                                                   const char *path_prefix,
                                                   uint32_t flags,
                                                   uint64_t *out_timestamp_ns,
                                                   uint32_t *out_atlas_w,
                                                   uint32_t *out_atlas_h,
                                                   uint32_t *out_eye_w,
                                                   uint32_t *out_eye_h,
                                                   uint32_t *out_views_written,
                                                   uint32_t *out_tile_columns,
                                                   uint32_t *out_tile_rows,
                                                   float *out_display_w_m,
                                                   float *out_display_h_m,
                                                   float out_eye_left_m[3],
                                                   float out_eye_right_m[3]);

/*!
 * XR_DXR_view_rig over IPC (#396 W7): per-locate rig-driven view computation
 * + raw-inputs fetch for one xrLocateViews call on an IPC session. The
 * caller (oxr_session.c) includes shared/ipc_protocol.h for the wire structs
 * (precedent: oxr_capture.c / oxr_workspace.c). Strictly per-locate — the
 * legacy device_get_view_poses path stays untouched for non-chained locates.
 */
xrt_result_t
comp_ipc_client_compositor_locate_views_rig(struct xrt_compositor *xc,
                                            const struct ipc_view_rig_info *rig,
                                            int64_t at_timestamp_ns,
                                            uint32_t view_count,
                                            struct ipc_info_locate_views_rig *out_info);

/*!
 * XR_DXR_weave v27 (ADR-067): the same locate for ONE weave window: its rect, its
 * screen, the shared viewer. XRT_ERROR_WEAVE_REFUSED when the service has no such
 * window.
 */
xrt_result_t
comp_ipc_client_compositor_weave_window_locate_views(struct xrt_compositor *xc,
                                                     uint32_t window_id,
                                                     const struct ipc_view_rig_info *rig,
                                                     int64_t at_timestamp_ns,
                                                     uint32_t view_count,
                                                     struct ipc_info_locate_views_rig *out_info);

/*!
 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9) over IPC: the service's
 * travelled rig `L(t)` at @p at_timestamp_ns (unscaled), for a client that
 * frames a segmented window's views itself and composes the follow there.
 * @return false (and @p out_travel the identity) when there is nothing to
 * follow: no rig in the service, its kill switch engaged, a workspace override
 * in force for this client, or the call failed.
 */
bool
comp_ipc_client_compositor_get_rig_travel(struct xrt_compositor *xc,
                                          int64_t at_timestamp_ns,
                                          struct xrt_pose *out_travel);

/*!
 * XR_DXR_view_rig over IPC (#396 W7), bridge-relay variant: same per-locate
 * rig/raw fetch as comp_ipc_client_compositor_locate_views_rig, but keyed off
 * the system compositor instead of a per-session native compositor. Headless
 * bridge-relay sessions (XR_MND_headless + XR_DXR_display_info) have no xcn,
 * yet still hold sess->sys->xsysc — the conduit to the IPC connection. Only
 * valid when xsysc->info.is_service_mode (the IPC client variant); returns
 * XRT_ERROR_IPC_FAILURE otherwise.
 */
xrt_result_t
comp_ipc_client_system_compositor_locate_views_rig(struct xrt_system_compositor *xsysc,
                                                   const struct ipc_view_rig_info *rig,
                                                   int64_t at_timestamp_ns,
                                                   uint32_t view_count,
                                                   struct ipc_info_locate_views_rig *out_info);

/*!
 * Phase 2.I-prequel: workspace client enumeration. Bridge accepts a primitive
 * id array so st_oxr does not include IPC types.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_enumerate_clients(struct xrt_compositor *xc,
                                                       uint32_t capacity,
                                                       uint32_t *out_count,
                                                       uint32_t *out_ids);

/*!
 * Phase 2.I-prequel: per-client metadata. Bridge unpacks struct ipc_app_state
 * into raw out-params so st_oxr stays free of IPC types. The state tracker
 * projects these into XrWorkspaceClientInfoDXR.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_get_client_info(struct xrt_compositor *xc,
                                                     uint32_t client_id,
                                                     char *out_name,
                                                     size_t name_capacity,
                                                     uint64_t *out_pid,
                                                     uint32_t *out_z_order,
                                                     bool *out_is_focused,
                                                     bool *out_is_visible);

/*!
 * Modal input grab bridge (XR_DXR_spatial_workspace, spec_version 18).
 *
 * Same gating contract as the workspace_* family — only valid when `xc` is
 * an ipc_client_compositor. The state tracker forward-declares this and
 * the runtime DLL links ipc_client so the symbol resolves at link time.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_set_input_grab(struct xrt_compositor *xc, bool grab);

/*!
 * Per-frame cursor depth bridge (XR_DXR_spatial_workspace, spec_version 22;
 * dim_factor added in spec_version 23).
 *
 * Same gating contract as the workspace_* family. The controller owns the
 * eye→cursor hit-test and pushes the resulting depth (and an over-window
 * flag) each frame; the runtime applies it to the cursor sprite's per-eye
 * disparity. Cursor screen position stays runtime-owned. @p dim_factor is the
 * over-window cursor body alpha [0,1] (only applied when @p over_window).
 */
xrt_result_t
comp_ipc_client_compositor_workspace_set_cursor_depth(struct xrt_compositor *xc,
                                                      float hit_z_m,
                                                      bool over_window,
                                                      float dim_factor);
