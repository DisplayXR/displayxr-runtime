// Copyright 2020, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Client side wrapper of compositor.
 * @author Pete Black <pblack@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup ipc_client
 */

#include "xrt/xrt_device.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_weave_dmabuf.h"

#include <stdbool.h>


#include "os/os_time.h"

#include "util/u_misc.h"
#include "util/u_wait.h"
#include "util/u_handles.h"
#include "util/u_trace_marker.h"
#include "util/u_limited_unique_id.h"
#include "util/u_snap_grid.h"
#include "util/u_logging.h"
#include "util/u_cursor_depth.h" // XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4)

#ifdef XRT_OS_WINDOWS
#include "util/u_capture_intent.h"
#include "util/u_image_capture.h"
#include <displayxr_mcp/mcp_capture.h>
#endif

#ifdef IPC_CLIENT_HAVE_DRAG_SNAP
#include "util/comp_texture_target_drag_snap_win32.h"
#endif

#include "shared/ipc_protocol.h"
#include "client/ipc_client.h"
#include "client/ipc_client_weave_window.h"
#include "client/ipc_client_connection.h"
#include "client/ipc_client_lift.h"
#include "ipc_client_generated.h"

// Phase 2.D: the workspace input-event bridge translates wire events into
// the public extension struct so the state tracker can pass its public-API
// array through without seeing IPC types. Pulling the public header here
// is fine — it lives outside the IPC layer's coupling concerns.
#include <openxr/XR_DXR_spatial_workspace.h>
#include <openxr/XR_DXR_workspace_client_input.h>

#include <math.h>

#include <string.h>
#include <stdio.h>
#if !defined(XRT_OS_WINDOWS)
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif
#include <errno.h>
#include <assert.h>

#ifdef XRT_GRAPHICS_SYNC_HANDLE_IS_FD
#include <unistd.h>
#endif


/*
 *
 * Internal structs and helpers.
 *
 */

//! Define to test the loopback allocator.
#undef IPC_USE_LOOPBACK_IMAGE_ALLOCATOR

/*!
 * Client proxy for an xrt_compositor_native implementation over IPC.
 * @implements xrt_compositor_native
 */
struct ipc_client_compositor
{
	struct xrt_compositor_native base;

	//! Should be turned into its own object.
	struct xrt_system_compositor system;

	struct ipc_connection *ipc_c;

	//! XR_DXR_weave v27: the weave window the weave calls are about. Zeroed for
	//! a session without window objects, which then sends exactly the pre-v27
	//! messages.
	struct ipc_client_weave_window weave_window;

	//! Optional image allocator.
	struct xrt_image_native_allocator *xina;

	struct
	{
		//! Id that we are currently using for submitting layers.
		uint32_t slot_id;

		uint32_t layer_count;
	} layers;

	//! Has the native compositor been created, only supports one for now.
	bool compositor_created;

	//! Initial visibility state returned from server (avoids race condition)
	bool initial_visible;
	//! Initial focus state returned from server (avoids race condition)
	bool initial_focused;

	//! To get better wake up in wait frame.
	struct os_precise_sleeper sleeper;

	//! Phase 2 — latest per-frame value the upper-layer client compositor
	//! signaled on its imported workspace_sync_fence (or 0 if no fence is
	//! in use). Read by ipc_compositor_layer_commit{,_with_semaphore} when
	//! it fires the per-frame layer-sync RPC. The d3d11 client compositor
	//! sets this via comp_ipc_client_compositor_set_workspace_sync_fence_value
	//! right before invoking xrt_comp_layer_commit; legacy / non-D3D11
	//! clients leave it at 0, which the service treats as a "no fence"
	//! sentinel and the legacy KeyedMutex path stays in effect.
	uint64_t workspace_sync_fence_value;

#ifdef XRT_OS_WINDOWS
	//! #1810: MCP capture_frame request box — the same hand-off the in-process
	//! compositors install, serviced at the end of layer_commit by asking the
	//! SERVICE for this client's per-client atlas (see ipc_client_capture_poll).
	struct mcp_capture_request mcp_capture;
	//! #1810: per-commit capture intent (MCP request or %TEMP% trigger file).
	struct u_capture_intent capture_intent;
	//! True while @ref mcp_capture is installed as the process's handler.
	bool mcp_capture_installed;
#endif

#ifdef IPC_CLIENT_HAVE_DRAG_SNAP
	//! Window-drag phase snap of the app's own window (window-bound session):
	//! the subclass that asks the service over compositor_snap_window_rect.
	//! Created with the native compositor, destroyed first thing in its
	//! destroy, while the connection is still up.
	struct comp_tt_drag_snap *app_drag_snap;
	//! The service said it will never snap this session (or the call failed):
	//! stop asking. Read and written only by the snap callback, which runs on
	//! the window's thread (and once, the prewarm, on the creating thread
	//! before the subclass exists).
	bool app_snap_never;
#endif

#ifdef IPC_USE_LOOPBACK_IMAGE_ALLOCATOR
	//! To test image allocator.
	struct xrt_image_native_allocator loopback_xina;
#endif

	//! XR_DXR_cursor_depth v7 over IPC: the newest measurement the service
	//! returned (ADR-046 Amendment 3 point 6). Written and read on the app's
	//! frame thread only (xrEndFrame / xrLocateViews).
	struct u_cursor_measure_result cursor_measure_result;
};

/*!
 * Client proxy for an xrt_swapchain_native implementation over IPC.
 * @implements xrt_swapchain_native
 */
struct ipc_client_swapchain
{
	struct xrt_swapchain_native base;

	struct ipc_client_compositor *icc;

	uint32_t id;
};

/*!
 * Client proxy for an xrt_compositor_semaphore implementation over IPC.
 * @implements xrt_compositor_semaphore
 */
struct ipc_client_compositor_semaphore
{
	struct xrt_compositor_semaphore base;

	struct ipc_client_compositor *icc;

	uint32_t id;
};


/*
 *
 * Helper functions.
 *
 */

static inline struct ipc_client_compositor *
ipc_client_compositor(struct xrt_compositor *xc)
{
	return (struct ipc_client_compositor *)xc;
}

static inline struct ipc_client_swapchain *
ipc_client_swapchain(struct xrt_swapchain *xs)
{
	return (struct ipc_client_swapchain *)xs;
}

static inline struct ipc_client_compositor_semaphore *
ipc_client_compositor_semaphore(struct xrt_compositor_semaphore *xcsem)
{
	return (struct ipc_client_compositor_semaphore *)xcsem;
}


/*
 *
 * Misc functions
 *
 */

static xrt_result_t
get_info(struct xrt_compositor *xc, struct xrt_compositor_info *out_info)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	xrt_result_t xret = ipc_call_compositor_get_info(icc->ipc_c, out_info);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_get_info");
}

static xrt_result_t
get_system_info(struct ipc_client_compositor *icc, struct xrt_system_compositor_info *out_info)
{
	xrt_result_t xret = ipc_call_system_compositor_get_info(icc->ipc_c, out_info);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_system_compositor_get_info");
}

/*!
 * Pull per-client window metrics over IPC.
 *
 * Used by the OpenXR state tracker for IPC-client sessions (Chrome WebXR,
 * any sandboxed app) to drive window-scoped Kooima FOV in workspace mode.
 * Returns false if the round trip fails or the server reports no valid
 * per-client slot (headless, workspace mode off, pre-render race) — caller
 * then falls back to display-dimension metrics.
 *
 * Caller MUST only invoke this on a compositor that is actually an
 * `ipc_client_compositor`. The OpenXR state tracker gates on
 * !is_*_native_compositor && xmcc==NULL, which is the only case where
 * `xc` is an IPC client compositor.
 */
bool
comp_ipc_client_compositor_get_window_metrics(struct xrt_compositor *xc, struct xrt_window_metrics *out_metrics)
{
	if (xc == NULL || out_metrics == NULL) {
		return false;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}

	xrt_result_t xret = ipc_call_compositor_get_window_metrics(icc->ipc_c, out_metrics);
	if (xret != XRT_SUCCESS) {
		return false;
	}

	return out_metrics->valid;
}

/*
 * Multi-screen M6/M3 over IPC (ADR-047 Amendment 3). Same gating contract as
 * comp_ipc_client_compositor_get_window_metrics. See ipc_client.h.
 */
void
comp_ipc_client_compositor_segments_enable(struct xrt_compositor *xc, uint64_t pinned_display_id)
{
	if (xc == NULL) {
		return;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return;
	}
	xrt_result_t xret = ipc_call_compositor_segments_enable(icc->ipc_c, pinned_display_id);
	if (xret != XRT_SUCCESS) {
		U_LOG_W(
		    "multi-screen: compositor_segments_enable failed (%d) — this session's window is woven by one DP",
		    (int)xret);
	}
}

bool
comp_ipc_client_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics)
{
	if (out_metrics == NULL) {
		return false;
	}
	memset(out_metrics, 0, sizeof(*out_metrics));
	if (xc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}
	xrt_result_t xret = ipc_call_compositor_get_segment_metrics(icc->ipc_c, out_metrics);
	if (xret != XRT_SUCCESS || out_metrics->count > XRT_MAX_SEGMENTS) {
		memset(out_metrics, 0, sizeof(*out_metrics)); // one view set
		return false;
	}
	return out_metrics->count > 0;
}

bool
comp_ipc_client_compositor_get_effective_table(struct xrt_compositor *xc, struct xrt_effective_mode_table *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (xc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL || icc->ipc_c->ism == NULL) {
		return false;
	}
	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	// The service writes the generation LAST: a copy that straddles a rewrite
	// is retried once, else dropped (the next locate / poll reads it again).
	for (int attempt = 0; attempt < 2; attempt++) {
		const uint32_t gen = ism->hmd.effective_table_generation;
		*out = ism->hmd.effective_table;
		if (ism->hmd.effective_table_generation == gen) {
			return out->valid;
		}
	}
	memset(out, 0, sizeof(*out));
	return false;
}

/*
 * XR_DXR_weave v19 (#1884): the per-screen segment table of this session's
 * last weave. Asked for only by a caller that chained XrWeaveOutputRectPartsDXR
 * (oxr_weave.c), so a pre-v19 caller sends nothing new.
 */
xrt_result_t
comp_ipc_client_compositor_weave_get_segments(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics)
{
	if (out_metrics == NULL) {
		return XRT_SUCCESS; // nothing to fill
	}
	memset(out_metrics, 0, sizeof(*out_metrics));
	if (xc == NULL) {
		return XRT_SUCCESS; // no compositor: one eye set
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_SUCCESS;
	}
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	xrt_result_t xret = ipc_call_weave_get_segments(icc->ipc_c, out_metrics);
	if (xret != XRT_SUCCESS || out_metrics->count > XRT_MAX_SEGMENTS) {
		memset(out_metrics, 0, sizeof(*out_metrics)); // one eye set
	}
	return xret;
}

void
comp_ipc_client_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing)
{
	if (xc == NULL || routing == NULL) {
		return;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return;
	}
	(void)ipc_call_compositor_set_view_routing(icc->ipc_c, routing);
}

/*
 * XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4). Only reached on a frame
 * whose locate armed the runtime-drawn cursor (the state tracker's one bool
 * test), so a session that never asks sends nothing (ADR-046 §0).
 */
bool
comp_ipc_client_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req)
{
	if (xc == NULL || req == NULL) {
		return false;
	}
	if (req->image != NULL) {
		// The app's sprite swapchain would have to be resolved to its IPC id
		// through whichever client compositor wraps it; the service draws
		// only the default look for now. Refuse honestly: willDraw = false,
		// the app keeps its OS cursor (ADR-046 Phase 4 follow-up).
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_SPRITE_UNUSABLE);
		return true;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}

	struct ipc_cursor_draw_request wire;
	memset(&wire, 0, sizeof(wire));
	wire.view_count = req->view_count < XRT_MAX_VIEWS ? req->view_count : XRT_MAX_VIEWS;
	for (uint32_t i = 0; i < wire.view_count; i++) {
		wire.view[i][0] = req->view[i].origin[0];
		wire.view[i][1] = req->view[i].origin[1];
		wire.view[i][2] = req->view[i].axis_x[0];
		wire.view[i][3] = req->view[i].axis_x[1];
		wire.view[i][4] = req->view[i].axis_y[0];
		wire.view[i][5] = req->view[i].axis_y[1];
	}
	wire.hot_u = req->hot_u;
	wire.hot_v = req->hot_v;
	wire.size_m = req->size_m;
	wire.disparity = req->disparity;
	wire.report_only = req->report_only ? 1 : 0;
	wire.zone_valid = req->zone_valid ? 1 : 0;
	wire.zone_id = req->zone_id;
	wire.zone_rect[0] = req->zone_rect.offset.w;
	wire.zone_rect[1] = req->zone_rect.offset.h;
	wire.zone_rect[2] = req->zone_rect.extent.w;
	wire.zone_rect[3] = req->zone_rect.extent.h;

	struct ipc_cursor_draw_outcome outcome;
	memset(&outcome, 0, sizeof(outcome));
	xrt_result_t xret = ipc_call_compositor_set_cursor_draw_request(icc->ipc_c, &wire, &outcome);
	if (xret != XRT_SUCCESS) {
		// A dead connection: the commit will fail too. Report it as the
		// refusal it is rather than leave willDraw true.
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_NOT_REACHED);
		return true;
	}
	if (!outcome.answered) {
		return false; // the service has nothing to report yet (first request)
	}
	if (outcome.drew) {
		u_cursor_draw_report_drew(req);
	} else {
		const uint32_t reason = outcome.reason < U_CURSOR_DRAW_REFUSAL_COUNT && outcome.reason != 0
		                            ? outcome.reason
		                            : (uint32_t)U_CURSOR_DRAW_REFUSAL_NOT_REACHED;
		u_cursor_draw_report_refused(req, (enum u_cursor_draw_refusal)reason);
	}
	return true;
}

/*
 * XR_DXR_cursor_depth v7 over IPC (ADR-046 Amendment 3 point 6). Only reached
 * on a frame whose locate armed the measured-disparity source (the state
 * tracker's one bool test), so a session that never asks sends nothing.
 */
bool
comp_ipc_client_compositor_set_cursor_measure_request(struct xrt_compositor *xc,
                                                      const struct u_cursor_measure_request *req)
{
	if (xc == NULL || req == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}

	struct ipc_cursor_measure_request wire;
	memset(&wire, 0, sizeof(wire));
	wire.tag = req->tag;
	wire.u = req->u;
	wire.v = req->v;
	wire.height = req->height;
	wire.view_index[0] = req->view_index[0];
	wire.view_index[1] = req->view_index[1];

	struct ipc_cursor_measure_result res;
	memset(&res, 0, sizeof(res));
	xrt_result_t xret = ipc_call_compositor_set_cursor_measure_request(icc->ipc_c, &wire, &res);
	if (xret != XRT_SUCCESS) {
		return false;
	}
	if (res.valid && res.tag > icc->cursor_measure_result.tag) {
		struct u_cursor_measure_result *r = &icc->cursor_measure_result;
		r->valid = true;
		r->tag = res.tag;
		r->confident = res.confident != 0;
		r->disparity_px = res.disparity_px;
		r->sub_w = res.sub_w;
		r->ncc = res.ncc;
		r->matched = res.matched;
		r->lr_rejected = res.lr_rejected;
		r->reused = res.reused != 0;
	}
	return true;
}

bool
comp_ipc_client_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out)
{
	if (xc == NULL || out == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL) {
		return false;
	}
	*out = icc->cursor_measure_result;
	return out->valid;
}

/*
 * Push the session's eye-tracking control mode (MANAGED=0 / MANUAL=1) to the
 * out-of-process display processor (#522). Same gating contract as
 * comp_ipc_client_compositor_get_window_metrics: only call when `xc` is an
 * ipc_client_compositor (the OpenXR state tracker gates on is_service_mode &&
 * !is_*_native_compositor). Best-effort — no-op on IPC failure.
 */
void
comp_ipc_client_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode)
{
	if (xc == NULL) {
		return;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return;
	}

	(void)ipc_call_compositor_set_eye_tracking_mode(icc->ipc_c, mode);
}

/*
 * Request the HARDWARE 2D/3D display mode on the out-of-process DP (#533). This
 * is the hardware weave-state signal, DECOUPLED from the per-frame content (how
 * many tiles the app submits): the app requests "panel → 2D/3D" here while it
 * independently submits 1- or 2-tile atlases. Same gating contract as
 * comp_ipc_client_compositor_set_eye_tracking_mode. Best-effort — no-op on IPC failure.
 */
void
comp_ipc_client_compositor_request_display_mode(struct xrt_compositor *xc, uint32_t enable_3d)
{
	if (xc == NULL) {
		return;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return;
	}

	(void)ipc_call_compositor_request_display_mode(icc->ipc_c, enable_3d);
}

/*
 * Push the active CONTENT rendering mode (the atlas recipe, ADR-028) to the
 * out-of-process server (#553). Deliberately a SEPARATE channel from the
 * hardware 2D/3D request above — mode is the content recipe, hardware state
 * is orthogonal. Without this the server's mode copy is stale and the multi
 * compositor had to derive the atlas grid from the submission (the recurring
 * bug class ADR-028 documents). Same gating contract as
 * comp_ipc_client_compositor_request_display_mode. Best-effort — no-op on
 * IPC failure.
 */
void
comp_ipc_client_compositor_request_rendering_mode(struct xrt_compositor *xc, uint32_t mode_index)
{
	if (xc == NULL) {
		return;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return;
	}

	(void)ipc_call_compositor_request_rendering_mode(icc->ipc_c, mode_index);
}

/*
 * Full DP eye-position struct incl. is_tracking, over IPC (#441 Phase 2).
 * Same gating contract as comp_ipc_client_compositor_get_window_metrics:
 * only safe to call when `xc` is an ipc_client_compositor (the OpenXR state
 * tracker gates on is_service_mode && !is_*_native_compositor).
 *
 * Consumed ONLY for the derived isTracking value + tracking-state event —
 * NOT for view poses, which stay server-computed. Returns false on IPC
 * failure or when the server has no DP data (out->valid == false).
 */
bool
comp_ipc_client_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                                       int64_t target_ns,
                                                       struct xrt_eye_positions *out_eyes)
{
	if (xc == NULL || out_eyes == NULL) {
		return false;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}

	// N6 Part 1 (#2144): the server answers for @p target_ns (the frame's
	// displayTime), from the client's DP's own target-time slot or its ring.
	xrt_result_t xret = ipc_call_compositor_get_predicted_eye_positions(icc->ipc_c, target_ns, out_eyes);
	if (xret != XRT_SUCCESS) {
		return false;
	}

	return out_eyes->valid;
}

/*
 * Same fetch reached through the SYSTEM compositor (#449). Compositor-less
 * sessions — headless XR_MND_headless clients like the WebXR bridge — have no
 * xcn to route through, but their xsysc IS the embedded system proxy of this
 * file's ipc_client_compositor, so container_of recovers the connection.
 * Only safe to call when `xsysc` is the IPC client system compositor (the
 * OpenXR state tracker gates on info.is_service_mode && xmcc == NULL).
 */
bool
comp_ipc_client_system_compositor_get_predicted_eye_positions(struct xrt_system_compositor *xsysc,
                                                              int64_t target_ns,
                                                              struct xrt_eye_positions *out_eyes)
{
	if (xsysc == NULL || out_eyes == NULL) {
		return false;
	}

	struct ipc_client_compositor *icc = container_of(xsysc, struct ipc_client_compositor, system);
	if (icc->ipc_c == NULL) {
		return false;
	}

	xrt_result_t xret = ipc_call_compositor_get_predicted_eye_positions(icc->ipc_c, target_ns, out_eyes);
	if (xret != XRT_SUCCESS) {
		return false;
	}

	return out_eyes->valid;
}

/*
 * XR_DXR_display_info v25 (XrViewLocateFixedViewerDXR): the service frames
 * this client's views and hosts the viewer-tracking provider, so the hint has
 * to cross the wire. Same gating contracts as the eye-position pair above.
 */
bool
comp_ipc_client_compositor_set_fixed_viewer(struct xrt_compositor *xc, bool fixed)
{
	if (xc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}
	return ipc_call_compositor_set_fixed_viewer(icc->ipc_c, fixed) == XRT_SUCCESS;
}

bool
comp_ipc_client_system_compositor_set_fixed_viewer(struct xrt_system_compositor *xsysc, bool fixed)
{
	if (xsysc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = container_of(xsysc, struct ipc_client_compositor, system);
	if (icc->ipc_c == NULL) {
		return false;
	}
	return ipc_call_compositor_set_fixed_viewer(icc->ipc_c, fixed) == XRT_SUCCESS;
}

/*
 * Phase 2 — workspace_sync_fence bridges (D3D11 client compositor only).
 * Same gating contract: only safe to call when `xc` is an ipc_client_compositor.
 *
 * The d3d11 client compositor calls comp_ipc_client_compositor_get_workspace_sync_fence
 * once after creation to fetch the per-IPC-client shared fence handle, then
 * comp_ipc_client_compositor_set_workspace_sync_fence_value once per
 * xrEndFrame (right before xrt_comp_layer_commit) to ship the latest
 * monotonic value over the per-frame layer-sync RPC. Other client backends
 * (Vulkan, GL, etc.) do not call these and the IPC handler treats a
 * 0-handle / 0-value as the legacy KeyedMutex sentinel.
 */
xrt_result_t
comp_ipc_client_compositor_get_workspace_sync_fence(struct xrt_compositor *xc,
                                                    bool *out_have_fence,
                                                    xrt_graphics_sync_handle_t *out_handle)
{
	if (xc == NULL || out_have_fence == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_fence = false;
	*out_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xrt_result_t xret = ipc_call_compositor_get_workspace_sync_fence(icc->ipc_c, &have, &h, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_fence = have;
	*out_handle = h;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_get_read_done_fence(struct xrt_compositor *xc,
                                               bool *out_have_fence,
                                               xrt_graphics_sync_handle_t *out_handle)
{
	if (xc == NULL || out_have_fence == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_fence = false;
	*out_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xrt_result_t xret = ipc_call_compositor_get_read_done_fence(icc->ipc_c, &have, &h, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_fence = have;
	*out_handle = h;
	return XRT_SUCCESS;
}

void
comp_ipc_client_compositor_set_workspace_sync_fence_value(struct xrt_compositor *xc, uint64_t value)
{
	if (xc == NULL) {
		return;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL) {
		return;
	}
	icc->workspace_sync_fence_value = value;
}

xrt_result_t
comp_ipc_client_compositor_get_transparent_output(struct xrt_compositor *xc,
                                                  bool *out_have_output,
                                                  uint32_t *out_width,
                                                  uint32_t *out_height,
                                                  uint64_t *out_hwnd,
                                                  xrt_graphics_buffer_handle_t *out_handle)
{
	if (xc == NULL || out_have_output == NULL || out_width == NULL || out_height == NULL ||
	    out_hwnd == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_hwnd = 0;
	*out_handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	uint32_t w = 0, h = 0;
	uint64_t wnd = 0;
	xrt_graphics_buffer_handle_t handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	xrt_result_t xret =
	    ipc_call_compositor_get_transparent_output(icc->ipc_c, &have, &w, &h, &wnd, &handle, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_output = have;
	*out_width = w;
	*out_height = h;
	*out_hwnd = wnd;
	*out_handle = handle;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_follow_transparent_output(struct xrt_compositor *xc,
                                                     uint32_t have_width,
                                                     uint32_t have_height,
                                                     bool *out_have_output,
                                                     uint32_t *out_width,
                                                     uint32_t *out_height,
                                                     uint64_t *out_first_fence_value,
                                                     xrt_graphics_buffer_handle_t *out_handle)
{
	if (xc == NULL || out_have_output == NULL || out_width == NULL || out_height == NULL ||
	    out_first_fence_value == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_first_fence_value = 0;
	*out_handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_compositor_follow_transparent_output(icc->ipc_c, have_width, have_height, out_have_output,
	                                                     out_width, out_height, out_first_fence_value, out_handle,
	                                                     1);
}

xrt_result_t
comp_ipc_client_compositor_get_transparent_output_fence(struct xrt_compositor *xc,
                                                        bool *out_have_fence,
                                                        xrt_graphics_sync_handle_t *out_handle)
{
	if (xc == NULL || out_have_fence == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_fence = false;
	*out_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xrt_result_t xret = ipc_call_compositor_get_transparent_output_fence(icc->ipc_c, &have, &h, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_fence = have;
	*out_handle = h;
	return XRT_SUCCESS;
}


/*
 * XR_DXR_weave bridges (#625) — the window-bound synchronous weave service.
 * Thin accessors the OpenXR state tracker (oxr_weave.c) forward-declares and
 * the runtime DLL links at runtime; same pattern as the transparent-output
 * bridges above. The DP weaves server-side (ADR-007 / ADR-019); these only
 * marshal the wire.
 */
xrt_result_t
comp_ipc_client_compositor_weave_bind_window(struct xrt_compositor *xc, uint64_t hwnd)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_weave_bind_window(icc->ipc_c, hwnd);
}

/*!
 * Spec v7 (#1036): push the present-owner's explicit client-area geometry on the
 * panel. Separate from bind so the caller can re-publish it every time the
 * window moves without re-binding the handle, and so Windows (which derives the
 * same numbers from the HWND) keeps its existing bind path byte-for-byte.
 */
xrt_result_t
comp_ipc_client_compositor_weave_set_window_geometry(struct xrt_compositor *xc,
                                                     int32_t origin_x,
                                                     int32_t origin_y,
                                                     uint32_t client_w,
                                                     uint32_t client_h,
                                                     int32_t display_id,
                                                     const struct xrt_weave_logical_origin *logical)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	// v12 (browser-pvt#180): the logical origin rides the same call, so the
	// service latches the device + logical pair as one unit. NULL / !valid
	// clears the service's latch.
	const bool lv = logical != NULL && logical->valid;
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_set_window_geometry(icc->ipc_c, origin_x, origin_y, client_w, client_h, display_id,
	                                          lv ? 1u : 0u, lv ? logical->x : 0, lv ? logical->y : 0,
	                                          lv ? logical->scale : 0.0f);
}

/*
 * XR_DXR_weave v27 (ADR-067): window objects. The state tracker brackets the
 * calls about one window with begin / end; the bridges in this file then act on
 * that window (ipc_client_weave_window.h).
 */
xrt_result_t
comp_ipc_client_compositor_weave_window_create(struct xrt_compositor *xc,
                                               uint64_t hwnd,
                                               const struct xrt_weave_window_geometry *geometry,
                                               uint32_t *out_window_id)
{
	struct ipc_client_compositor *icc = xc != NULL ? ipc_client_compositor(xc) : NULL;
	if (icc == NULL || icc->ipc_c == NULL || geometry == NULL || out_window_id == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_client_weave_window_create(icc->ipc_c, hwnd, geometry, out_window_id);
}

xrt_result_t
comp_ipc_client_compositor_weave_window_locate_views(struct xrt_compositor *xc,
                                                     uint32_t window_id,
                                                     const struct ipc_view_rig_info *rig,
                                                     int64_t at_timestamp_ns,
                                                     uint32_t view_count,
                                                     struct ipc_info_locate_views_rig *out_info)
{
	struct ipc_client_compositor *icc = xc != NULL ? ipc_client_compositor(xc) : NULL;
	if (icc == NULL || icc->ipc_c == NULL || rig == NULL || out_info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_weave_window_locate_views(icc->ipc_c, window_id, rig, at_timestamp_ns, view_count, out_info);
}

xrt_result_t
comp_ipc_client_compositor_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id)
{
	struct ipc_client_compositor *icc = xc != NULL ? ipc_client_compositor(xc) : NULL;
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_client_weave_window_destroy(icc->ipc_c, &icc->weave_window, window_id);
}

void
comp_ipc_client_compositor_weave_window_begin(struct xrt_compositor *xc, uint32_t window_id)
{
	ipc_client_weave_window_begin(&ipc_client_compositor(xc)->weave_window, window_id);
}

void
comp_ipc_client_compositor_weave_window_end(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state)
{
	ipc_client_weave_window_end(&ipc_client_compositor(xc)->weave_window, out_state);
}

void
comp_ipc_client_compositor_weave_window_last_state(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state)
{
	*out_state = ipc_client_compositor(xc)->weave_window.last;
}

xrt_result_t
comp_ipc_client_compositor_weave_window_submit_empty(struct xrt_compositor *xc)
{
	struct ipc_client_compositor *icc = xc != NULL ? ipc_client_compositor(xc) : NULL;
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_client_weave_window_submit_empty(icc->ipc_c, &icc->weave_window);
}

/*!
 * Pack the platform-neutral half of a weave submit into its wire POD. Shared by
 * weave_submit and the desktop-Linux weave_submit_dmabuf (#1699), so the two
 * calls cannot drift in what rects / overlay / layout / flat regions mean.
 */
static void
weave_pack_submit_args(struct ipc_arg_weave_submit *args,
                       int32_t rect_x,
                       int32_t rect_y,
                       uint32_t rect_w,
                       uint32_t rect_h,
                       uint32_t rect_count,
                       const struct xrt_rect *rects,
                       bool have_overlay,
                       uint32_t overlay_rect_count,
                       const struct xrt_rect *overlay_rects,
                       bool weave_frame_first,
                       const struct xrt_weave_atlas_layout *layout,
                       uint32_t flat_rect_count,
                       const struct xrt_rect *flat_rects,
                       bool mono_in_2d,
                       bool overlay_unchanged,
                       float overlay_filter_strength)
{
	U_ZERO(args);
	args->rect_x = rect_x;
	args->rect_y = rect_y;
	args->rect_w = rect_w;
	args->rect_h = rect_h;
	// rect_count == 0 keeps the legacy single-rect layout (spec v2 wire
	// bytes); >= 1 selects the batch layout (window-sized input, rects[]).
	args->rect_count = rect_count;
	for (uint32_t i = 0; i < rect_count; i++) {
		args->rects[i].x = rects[i].offset.w; // xrt_offset fields are named w/h
		args->rects[i].y = rects[i].offset.h;
		args->rects[i].w = (uint32_t)rects[i].extent.w;
		args->rects[i].h = (uint32_t)rects[i].extent.h;
	}

	// v4 overlay atlas (browser#18): a valid overlay_handle rides as a SECOND
	// in_handle (index 1); have_overlay signals its presence to the server. The
	// whole atlas is composited (premul alpha authoritative), so per-overlay
	// rects are NOT marshalled — only the hint count crosses (keeps the message
	// within IPC_BUF_SIZE; a second rects[] array would overflow it).
	args->have_overlay = have_overlay ? 1u : 0u;
	args->overlay_rect_count = overlay_rect_count;
	(void)overlay_rects;

	// v5 (browser#22): the first submit of a frame clears the runtime's woven
	// output to transparent so gaps between tiles are transparent (not stale),
	// letting a present-owner draw the woven output back WHOLE-WINDOW.
	args->weave_frame_first = weave_frame_first ? 1u : 0u;

	// v6 (#774): a declared N-view layout switches the input contract from
	// per-rect squeezed SBS to a worst-case-sized multiview atlas (tiles packed
	// contiguously top-left at content_view_w/h). view_count 0 — including a
	// NULL layout from a pre-v6 caller — keeps the legacy behaviour.
	if (layout != NULL && layout->view_count > 0) {
		args->view_count = layout->view_count;
		args->tile_columns = layout->tile_columns;
		args->tile_rows = layout->tile_rows;
		args->content_view_w = layout->content_view_w;
		args->content_view_h = layout->content_view_h;
	}

	// v8 (browser#88): regions of this submit that must be physically flat. The
	// service subtracts them from the weave rects to derive the published
	// per-region hardware wish. Advisory and hardware-only — count 0 (a pre-v8
	// caller) leaves the wire bytes and the behaviour unchanged.
	args->flat_rect_count = flat_rect_count;
	for (uint32_t i = 0; i < flat_rect_count; i++) {
		args->flat_rects[i].x = flat_rects[i].offset.w; // xrt_offset fields are named w/h
		args->flat_rects[i].y = flat_rects[i].offset.h;
		args->flat_rects[i].w = (uint32_t)flat_rects[i].extent.w;
		args->flat_rects[i].h = (uint32_t)flat_rects[i].extent.h;
	}

	// v13: one flat view instead of the weave while the hardware is 2D. 0 (a
	// pre-v13 caller) is byte-for-byte the old behaviour.
	args->mono_in_2d = mono_in_2d ? 1u : 0u;

	// v14: the overlay atlas is unchanged since the previous submit, so a DP may
	// reuse its lens prefilter of it. Only meaningful with an overlay; 0 (a
	// pre-v14 caller) is "may have changed", the old behaviour.
	args->overlay_unchanged = (have_overlay && overlay_unchanged) ? 1u : 0u;

	// v15: the caller's lens-filter strength for the overlay; negative = not set
	// (the DP's own default). Only meaningful with an overlay.
	args->overlay_filter_strength = have_overlay ? overlay_filter_strength : -1.0f;
}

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
                                        struct xrt_weave_display_time *out_display_time)
{
	if (out_origin != NULL) {
		memset(out_origin, 0, sizeof(*out_origin));
	}
	if (out_display_time != NULL) {
		memset(out_display_time, 0, sizeof(*out_display_time));
	}
	if (xc == NULL || out_have_output == NULL || out_width == NULL || out_height == NULL ||
	    out_fence_value == NULL || out_eyes == NULL || out_lift_cursor_mask == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_lift_cursor_mask = 0;
	if (rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX || (rect_count > 0 && rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (overlay_rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX || (overlay_rect_count > 0 && overlay_rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (flat_rect_count > IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX || (flat_rect_count > 0 && flat_rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_fence_value = 0;
	U_ZERO(out_eyes);
	if (out_segment_count != NULL) {
		*out_segment_count = 0;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_arg_weave_submit args = {0};
	const bool have_overlay = (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID);
	weave_pack_submit_args(&args, rect_x, rect_y, rect_w, rect_h, rect_count, rects, have_overlay,
	                       overlay_rect_count, overlay_rects, weave_frame_first, layout, flat_rect_count,
	                       flat_rects, mono_in_2d, overlay_unchanged, overlay_filter_strength);
	args.input_fence_value = input_fence_value;

	xrt_graphics_buffer_handle_t handles[2] = {in_handle, overlay_handle};
	uint32_t handle_count = have_overlay ? 2u : 1u;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	// DXGI handles are identified by setting their lower bit to 1 during
	// transfer (same convention as swapchain_import).
	if (in_is_dxgi && handles[0] != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
		handles[0] = (void *)((size_t)handles[0] | 1);
	}
	if (have_overlay && overlay_is_dxgi && handles[1] != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
		handles[1] = (void *)((size_t)handles[1] | 1);
	}
#else
	(void)in_is_dxgi;
	(void)overlay_is_dxgi;
#endif

	bool have = false;
	uint32_t w = 0, h = 0;
	uint64_t fv = 0;
	struct xrt_eye_positions eyes = {0};
	uint32_t segs = 0;
	uint32_t lift_cursor_mask = 0;
	struct ipc_weave_woven_origin origin = {0};
	struct xrt_weave_display_time display_time = {0};
	// Generated arg order: in args, then in_handles (handles, count), then out
	// args. This copies the handles, it does not consume them.
	xrt_result_t xret;
	if (icc->weave_window.scope_id != 0) {
		struct xrt_weave_window_state window_state = {0};
		xret = ipc_call_weave_window_submit(icc->ipc_c, icc->weave_window.scope_id, &args, handles,
		                                    handle_count, &have, &w, &h, &fv, &eyes, &segs, &lift_cursor_mask,
		                                    &origin, &display_time, &window_state);
		ipc_client_weave_window_submitted(&icc->weave_window, xret, &window_state);
	} else {
		xret = ipc_call_weave_submit(icc->ipc_c, &args, handles, handle_count, &have, &w, &h, &fv, &eyes, &segs,
		                             &lift_cursor_mask, &origin, &display_time);
	}
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_output = have;
	*out_width = w;
	*out_height = h;
	*out_fence_value = fv;
	*out_eyes = eyes;
	if (out_segment_count != NULL) {
		*out_segment_count = segs;
	}
	*out_lift_cursor_mask = lift_cursor_mask;
	// v12 §5e on Windows (ADR-060 R3): field by field off the wire POD.
	if (out_origin != NULL) {
		out_origin->valid = origin.valid != 0;
		out_origin->x = origin.x;
		out_origin->y = origin.y;
		out_origin->logical_valid = origin.valid != 0 && origin.logical_valid != 0;
		out_origin->logical_x = origin.logical_x;
		out_origin->logical_y = origin.logical_y;
		out_origin->logical_scale = origin.logical_scale;
		out_origin->serial = origin.serial;
	}
	// v23: monotonic ns as the service published it; XrTime conversion is the state tracker's.
	if (out_display_time != NULL) {
		*out_display_time = display_time;
	}
	return XRT_SUCCESS;
}

/*!
 * Spec v8 (browser#88): latch the STICKY screen-space flat regions. Separate
 * entry point rather than a submit field because the lifetime is different — the
 * latch outlives any one frame and is expressed in absolute screen pixels, so a
 * caller sets it when its chrome layout changes, not every submit.
 */
xrt_result_t
comp_ipc_client_compositor_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                                         uint32_t rect_count,
                                                         const struct xrt_rect *screen_rects)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (rect_count > IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX || (rect_count > 0 && screen_rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_arg_weave_screen_flat_regions args = {0};
	args.rect_count = rect_count;
	for (uint32_t i = 0; i < rect_count; i++) {
		args.rects[i].x = screen_rects[i].offset.w; // xrt_offset fields are named w/h
		args.rects[i].y = screen_rects[i].offset.h;
		args.rects[i].w = (uint32_t)screen_rects[i].extent.w;
		args.rects[i].h = (uint32_t)screen_rects[i].extent.h;
	}
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_set_screen_flat_regions(icc->ipc_c, &args);
}

xrt_result_t
comp_ipc_client_compositor_weave_get_output(struct xrt_compositor *xc,
                                            bool *out_have_output,
                                            uint32_t *out_width,
                                            uint32_t *out_height,
                                            xrt_graphics_buffer_handle_t *out_handle)
{
	if (xc == NULL || out_have_output == NULL || out_width == NULL || out_height == NULL ||
	    out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	uint32_t w = 0, h = 0;
	xrt_graphics_buffer_handle_t handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	xrt_result_t xret = ipc_call_weave_get_output(icc->ipc_c, &have, &w, &h, &handle, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_output = have;
	*out_width = w;
	*out_height = h;
	*out_handle = handle;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_get_input_fence(struct xrt_compositor *xc,
                                                 bool *out_have_fence,
                                                 xrt_graphics_sync_handle_t *out_handle)
{
	if (xc == NULL || out_have_fence == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_fence = false;
	*out_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_weave_get_input_fence(icc->ipc_c, out_have_fence, out_handle, 1);
}

xrt_result_t
comp_ipc_client_compositor_weave_get_fence(struct xrt_compositor *xc,
                                           bool *out_have_fence,
                                           xrt_graphics_sync_handle_t *out_handle)
{
	if (xc == NULL || out_have_fence == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_fence = false;
	*out_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	xrt_result_t xret = ipc_call_weave_get_fence(icc->ipc_c, &have, &h, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_have_fence = have;
	*out_handle = h;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req)
{
	if (xc == NULL || req == NULL || req->rect_count > XRT_WEAVE_CURSOR_MAX_RECTS) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_cursor_request(icc->ipc_c, req);
}

xrt_result_t
comp_ipc_client_compositor_weave_present_feedback(struct xrt_compositor *xc,
                                                  const struct xrt_weave_present_feedback *feedback)
{
	if (xc == NULL || feedback == NULL || feedback->entry_count > XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_present_feedback(icc->ipc_c, feedback);
}

xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_texture(struct xrt_compositor *xc,
                                                       xrt_graphics_buffer_handle_t handle,
                                                       const struct xrt_weave_cursor_sprite_texture *info)
{
	if (xc == NULL || info == NULL || handle == XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_graphics_buffer_handle_t h = handle;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	// DXGI handles carry the low-bit tag across the wire (swapchain_import
	// convention); NT handles are duplicated into the service.
	if (info->is_dxgi) {
		h = (void *)((size_t)h | 1);
	}
#endif
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_cursor_sprite_texture(icc->ipc_c, info, &h, 1);
}

#ifdef XRT_OS_LINUX_DESKTOP
static void
weave_pack_dmabuf(struct ipc_weave_dmabuf *dst, const struct xrt_weave_dmabuf_desc *src);

xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_dmabuf(struct xrt_compositor *xc,
                                                      const struct xrt_weave_dmabuf_desc *desc,
                                                      const struct xrt_weave_cursor_sprite_texture *info)
{
	if (xc == NULL || info == NULL || desc == NULL || desc->fd < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_weave_dmabuf wire;
	weave_pack_dmabuf(&wire, desc);
	// SCM_RIGHTS duplicates the fd into the service: it stays the caller's.
	xrt_graphics_buffer_handle_t h = desc->fd;
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_cursor_sprite_dmabuf(icc->ipc_c, info, &wire, &h, 1);
}
#endif

xrt_result_t
comp_ipc_client_compositor_weave_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state)
{
	if (xc == NULL || out_state == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	U_ZERO(out_state);
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	return ipc_call_weave_cursor_state(icc->ipc_c, out_state);
}

#ifdef XRT_OS_LINUX_DESKTOP
static void
weave_pack_dmabuf(struct ipc_weave_dmabuf *dst, const struct xrt_weave_dmabuf_desc *src)
{
	U_ZERO(dst);
	dst->drm_modifier = src->drm_modifier;
	dst->buffer_id = src->buffer_id;
	dst->width = src->width;
	dst->height = src->height;
	dst->drm_fourcc = src->drm_fourcc;
	dst->plane_count = src->plane_count;
	for (uint32_t i = 0; i < src->plane_count && i < IPC_WEAVE_DMABUF_MAX_PLANES; i++) {
		dst->offsets[i] = src->offsets[i];
		dst->strides[i] = src->strides[i];
	}
}

/*!
 * XR_DXR_weave v10 (#1699): the desktop-Linux dma-buf submit. Same POD as
 * weave_submit for everything platform-neutral; the input / overlay dma-buf
 * layouts ride beside it, and the fds (input, overlay, acquire sync_file) ride as
 * in_handles — see @ref ipc_arg_weave_dmabuf for the slot map.
 *
 * FD ownership: this does NOT consume @p in->fd, @p overlay->fd or
 * @p acquire_fence_fd — SCM_RIGHTS installs copies in the service and the
 * originals stay the caller's (oxr_weave.c closes them only once the whole
 * xrWeaveSubmitDXR has succeeded, per the spec's "runtime-owned on XR_SUCCESS"
 * rule). @p out_release_fence_fd is a NEW fd this process owns, or -1 when the
 * service completed the weave synchronously.
 */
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
                                               struct xrt_weave_display_time *out_display_time)
{
	if (out_origin != NULL) {
		memset(out_origin, 0, sizeof(*out_origin));
	}
	if (out_display_time != NULL) {
		memset(out_display_time, 0, sizeof(*out_display_time));
	}
	if (xc == NULL || in == NULL || out_release_fence_fd == NULL || out_have_output == NULL ||
	    out_width == NULL || out_height == NULL || out_fence_value == NULL || out_eyes == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_release_fence_fd = -1;
	if (in->fd < 0 || (overlay != NULL && overlay->fd < 0)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX || (rect_count > 0 && rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (overlay_rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (flat_rect_count > IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX || (flat_rect_count > 0 && flat_rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_fence_value = 0;
	U_ZERO(out_eyes);

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_arg_weave_submit args;
	weave_pack_submit_args(&args, rect_x, rect_y, rect_w, rect_h, rect_count, rects, overlay != NULL,
	                       overlay_rect_count, NULL, weave_frame_first, layout, flat_rect_count, flat_rects,
	                       mono_in_2d, overlay_unchanged, overlay_filter_strength);

	struct ipc_arg_weave_dmabuf dmabuf = {0};
	weave_pack_dmabuf(&dmabuf.input, in);

	// Slot map (ipc_arg_weave_dmabuf): [0] input, [1] overlay iff have_overlay,
	// then the acquire sync_file. Both handle typedefs are `int` on desktop
	// Linux, which is what lets a sync_file ride the buffer-typed array.
	xrt_graphics_buffer_handle_t handles[3] = {in->fd, -1, -1};
	uint32_t handle_count = 1;
	if (overlay != NULL) {
		weave_pack_dmabuf(&dmabuf.overlay, overlay);
		handles[handle_count++] = overlay->fd;
	}
	if (acquire_fence_fd >= 0) {
		dmabuf.acquire_fence_slot = handle_count;
		handles[handle_count++] = acquire_fence_fd;
	}

	bool have = false;
	uint32_t w = 0, h = 0;
	uint64_t fv = 0;
	struct xrt_eye_positions eyes = {0};
	struct ipc_weave_woven_origin origin = {0};
	struct xrt_weave_display_time display_time = {0};
	xrt_graphics_sync_handle_t release[1] = {XRT_GRAPHICS_SYNC_HANDLE_INVALID};
	// Generated arg order: in args, in_handles (copied, not consumed), out args,
	// then the out handles (the reply's release sync_file, received into
	// release[] — a new descriptor in this process, or -1).
	xrt_result_t xret;
	if (icc->weave_window.scope_id != 0) {
		struct xrt_weave_window_state window_state = {0};
		xret = ipc_call_weave_window_submit_dmabuf(icc->ipc_c, icc->weave_window.scope_id, &args, &dmabuf,
		                                           handles, handle_count, &have, &w, &h, &fv, &eyes, &origin,
		                                           &display_time, &window_state, release, 1);
		ipc_client_weave_window_submitted(&icc->weave_window, xret, &window_state);
	} else {
		xret = ipc_call_weave_submit_dmabuf(icc->ipc_c, &args, &dmabuf, handles, handle_count, &have, &w, &h,
		                                    &fv, &eyes, &origin, &display_time, release, 1);
	}
	if (xret != XRT_SUCCESS) {
		// The reply carries the result; a refused submit sends no fence, but
		// never leak one if a service did.
		if (release[0] >= 0) {
			u_graphics_sync_unref(&release[0]);
		}
		return xret;
	}
	*out_release_fence_fd = release[0];
	*out_have_output = have;
	*out_width = w;
	*out_height = h;
	*out_fence_value = fv;
	*out_eyes = eyes;
	if (out_origin != NULL) {
		// v12 (browser-pvt#180): wire POD -> xrt, field by field (never a
		// byte copy between the two layouts).
		out_origin->valid = origin.valid != 0;
		out_origin->x = origin.x;
		out_origin->y = origin.y;
		out_origin->logical_valid = origin.valid != 0 && origin.logical_valid != 0;
		out_origin->logical_x = origin.logical_x;
		out_origin->logical_y = origin.logical_y;
		out_origin->logical_scale = origin.logical_scale;
		out_origin->serial = origin.serial;
	}
	if (out_display_time != NULL) {
		*out_display_time = display_time; // v23 (desktop Linux: v25), monotonic ns
	}
	return XRT_SUCCESS;
}

/*!
 * XR_DXR_weave v10 (#1699): export the woven output as a dma-buf with its
 * layout. @p out_desc->fd is a NEW descriptor this process owns (-1 when there is
 * nothing to hand out — before the first weave, or on a service without the
 * desktop-Linux engine). A designed "nothing" is XRT_SUCCESS with
 * @p out_have_output false, exactly like weave_get_output (#1427).
 */
xrt_result_t
comp_ipc_client_compositor_weave_get_output_dmabuf(struct xrt_compositor *xc,
                                                   bool *out_have_output,
                                                   struct xrt_weave_dmabuf_output_desc *out_desc)
{
	if (xc == NULL || out_have_output == NULL || out_desc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	U_ZERO(out_desc);
	out_desc->fd = -1;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool have = false;
	struct ipc_weave_dmabuf_output desc = {0};
	xrt_graphics_buffer_handle_t handle[1] = {XRT_GRAPHICS_BUFFER_HANDLE_INVALID};
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	xrt_result_t xret = ipc_call_weave_get_output_dmabuf(icc->ipc_c, &have, &desc, handle, 1);
	if (xret != XRT_SUCCESS) {
		if (handle[0] >= 0) {
			u_graphics_buffer_unref(&handle[0]);
		}
		return xret;
	}
	if (!have || handle[0] < 0 || desc.plane_count == 0 || desc.plane_count > IPC_WEAVE_DMABUF_MAX_PLANES) {
		// Nothing usable: never hand the caller an fd without a layout.
		if (handle[0] >= 0) {
			u_graphics_buffer_unref(&handle[0]);
		}
		return XRT_SUCCESS;
	}
	*out_have_output = true;
	out_desc->fd = handle[0];
	out_desc->width = desc.width;
	out_desc->height = desc.height;
	out_desc->drm_fourcc = desc.drm_fourcc;
	out_desc->drm_modifier = desc.drm_modifier;
	out_desc->plane_count = desc.plane_count;
	for (uint32_t i = 0; i < desc.plane_count; i++) {
		out_desc->offsets[i] = desc.offsets[i];
		out_desc->strides[i] = desc.strides[i];
	}
	out_desc->size = desc.size;
	return XRT_SUCCESS;
}
#endif // XRT_OS_LINUX_DESKTOP

#ifdef XRT_OS_ANDROID
/*!
 * XR_DXR_weave v20: the Android sync_file submit. A call carries one handle
 * type and the submit's in_handles are AHardwareBuffers, so the acquire
 * sync_file goes first in its own weave_set_acquire_fence call (only when there
 * is one), and the service consumes it with the weave_submit_sync right after
 * it on this same connection. The reply's out handle is the per-frame release
 * sync_file, present only when @p want_release_fence asked for one and the
 * service produced it.
 *
 * FD ownership: @p acquire_fence_fd is NOT consumed (SCM_RIGHTS installs a copy
 * in the service; oxr_weave.c closes the original once the whole
 * xrWeaveSubmitDXR has succeeded). @p out_release_fence_fd is a NEW fd this
 * process owns, or -1 (= the weave completed synchronously).
 */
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
                                             struct xrt_weave_display_time *out_display_time)
{
	if (out_display_time != NULL) {
		memset(out_display_time, 0, sizeof(*out_display_time));
	}
	if (xc == NULL || out_release_fence_fd == NULL || out_have_output == NULL || out_width == NULL ||
	    out_height == NULL || out_fence_value == NULL || out_eyes == NULL || out_lift_cursor_mask == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_release_fence_fd = -1;
	*out_lift_cursor_mask = 0;
	if (rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX || (rect_count > 0 && rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (overlay_rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX || (overlay_rect_count > 0 && overlay_rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (flat_rect_count > IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX || (flat_rect_count > 0 && flat_rects == NULL)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_fence_value = 0;
	U_ZERO(out_eyes);
	if (out_segment_count != NULL) {
		*out_segment_count = 0;
	}

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_arg_weave_submit args = {0};
	const bool have_overlay = (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID);
	weave_pack_submit_args(&args, rect_x, rect_y, rect_w, rect_h, rect_count, rects, have_overlay,
	                       overlay_rect_count, overlay_rects, weave_frame_first, layout, flat_rect_count,
	                       flat_rects, mono_in_2d, overlay_unchanged, overlay_filter_strength);

	xrt_result_t xret = XRT_SUCCESS;
	if (acquire_fence_fd >= 0) {
		// Copies the fd into the service; does not consume ours.
		xrt_graphics_sync_handle_t acquire[1] = {acquire_fence_fd};
		xret = ipc_call_weave_set_acquire_fence(icc->ipc_c, acquire, 1);
		if (xret != XRT_SUCCESS) {
			return xret;
		}
	}

	xrt_graphics_buffer_handle_t handles[2] = {in_handle, overlay_handle};
	uint32_t handle_count = have_overlay ? 2u : 1u;

	bool have = false;
	uint32_t w = 0, h = 0;
	uint64_t fv = 0;
	struct xrt_eye_positions eyes = {0};
	uint32_t segs = 0;
	uint32_t lift_cursor_mask = 0;
	struct xrt_weave_display_time display_time = {0};
	xrt_graphics_sync_handle_t release[1] = {XRT_GRAPHICS_SYNC_HANDLE_INVALID};
	if (icc->weave_window.scope_id != 0) {
		struct xrt_weave_window_state window_state = {0};
		xret = ipc_call_weave_window_submit_sync(
		    icc->ipc_c, icc->weave_window.scope_id, &args, want_release_fence ? 1u : 0u, handles, handle_count,
		    &have, &w, &h, &fv, &eyes, &segs, &lift_cursor_mask, &display_time, &window_state, release, 1);
		ipc_client_weave_window_submitted(&icc->weave_window, xret, &window_state);
	} else {
		xret = ipc_call_weave_submit_sync(icc->ipc_c, &args, want_release_fence ? 1u : 0u, handles,
		                                  handle_count, &have, &w, &h, &fv, &eyes, &segs, &lift_cursor_mask,
		                                  &display_time, release, 1);
	}
	if (xret != XRT_SUCCESS) {
		// A refused submit sends no fence, but never leak one if a service did.
		if (release[0] >= 0) {
			u_graphics_sync_unref(&release[0]);
		}
		return xret;
	}
	*out_release_fence_fd = release[0];
	*out_have_output = have;
	*out_width = w;
	*out_height = h;
	*out_fence_value = fv;
	*out_eyes = eyes;
	if (out_segment_count != NULL) {
		*out_segment_count = segs;
	}
	*out_lift_cursor_mask = lift_cursor_mask;
	if (out_display_time != NULL) {
		*out_display_time = display_time; // v23, monotonic ns
	}
	return XRT_SUCCESS;
}
#endif // XRT_OS_ANDROID

xrt_result_t
comp_ipc_client_compositor_weave_snap_window_rect(struct xrt_compositor *xc,
                                                  int32_t origin_x,
                                                  int32_t origin_y,
                                                  int32_t target_x,
                                                  int32_t target_y,
                                                  bool *out_snapped,
                                                  int32_t *out_snapped_x,
                                                  int32_t *out_snapped_y)
{
	if (xc == NULL || out_snapped == NULL || out_snapped_x == NULL || out_snapped_y == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	// Default = no-op snap (caller keeps the proposed target).
	*out_snapped = false;
	*out_snapped_x = target_x;
	*out_snapped_y = target_y;

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool snapped = false;
	int32_t sx = target_x, sy = target_y;
	xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}
	xrt_result_t xret = ipc_call_weave_snap_window_rect(icc->ipc_c, origin_x, origin_y, target_x, target_y,
	                                                    &snapped, &sx, &sy);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	*out_snapped = snapped;
	*out_snapped_x = sx;
	*out_snapped_y = sy;
	return XRT_SUCCESS;
}


/*!
 * XR_DXR_weave v11 (#1723): the whole grid in ONE round trip. Varlen call: the
 * fixed message carries the grid, the reply header says how many points
 * follow, and the points arrive as one payload of point_count {dx, dy} int8
 * pairs written straight into the caller's buffer.
 *
 * A reply whose point_count is not the grid's (a service/client mismatch) is
 * still drained in full, so the connection stays framed, and then reported as
 * version skew (not XRT_ERROR_IPC_FAILURE, which would mark the session lost).
 */
xrt_result_t
comp_ipc_client_compositor_weave_snap_window_grid(struct xrt_compositor *xc,
                                                  const struct u_snap_grid *grid,
                                                  int8_t *out_dxdy,
                                                  bool *out_declined)
{
	if (xc == NULL || grid == NULL || out_dxdy == NULL || out_declined == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_connection *ipc_c = icc->ipc_c;
	const uint32_t want = u_snap_grid_point_count(grid);
	*out_declined = false;

	xrt_result_t wx = ipc_client_weave_window_ensure(ipc_c, &icc->weave_window);
	if (wx != XRT_SUCCESS) {
		return wx;
	}

	ipc_client_connection_lock(ipc_c);

	xrt_result_t xret =
	    ipc_send_weave_snap_window_grid_locked(ipc_c, grid->origin_x, grid->origin_y, grid->first_x, grid->first_y,
	                                           grid->step_x, grid->step_y, grid->count_x, grid->count_y);
	if (xret != XRT_SUCCESS) {
		ipc_client_connection_unlock(ipc_c);
		return xret;
	}

	bool declined = false;
	uint32_t count = 0;
	xrt_result_t result = ipc_receive_weave_snap_window_grid_locked(ipc_c, &declined, &count);
	if (result != XRT_SUCCESS) {
		// Either the receive itself failed (xret-class, pipe broken) or the
		// service rejected the grid; in both cases no payload follows.
		ipc_client_connection_unlock(ipc_c);
		return result;
	}

	if (count == want) {
		xret = count > 0 ? ipc_receive(&ipc_c->imc, out_dxdy, 2 * (size_t)count) : XRT_SUCCESS;
	} else {
		// Drain what the service says it sent, then fail: never desync.
		IPC_ERROR(ipc_c, "weave_snap_window_grid: service sent %u points for a %u-point grid", count, want);
		int8_t *junk = count > 0 && count <= U_SNAP_GRID_MAX_POINTS ? malloc(2 * (size_t)count) : NULL;
		xret = junk != NULL ? ipc_receive(&ipc_c->imc, junk, 2 * (size_t)count) : XRT_ERROR_IPC_FAILURE;
		free(junk);
		if (xret == XRT_SUCCESS) {
			xret = XRT_ERROR_IPC_VERSION_SKEW; // drained: the pipe is still framed
		}
	}
	ipc_client_connection_unlock(ipc_c);

	if (xret == XRT_SUCCESS) {
		*out_declined = declined;
	}
	return xret;
}

/*
 * Workspace controller bridges — thin accessors used by the OpenXR state
 * tracker's XR_DXR_spatial_workspace implementation. The state tracker does
 * not pull ipc_client headers; it forward-declares these wrappers and the
 * runtime DLL resolves the symbols at link time. Each one extracts the
 * underlying ipc_connection and dispatches the matching generated RPC.
 *
 * Caller is responsible for only invoking these on an ipc_client_compositor
 * (same gate as comp_ipc_client_compositor_get_window_metrics).
 */
xrt_result_t
comp_ipc_client_compositor_workspace_activate(struct xrt_compositor *xc)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_activate(icc->ipc_c);
}

xrt_result_t
comp_ipc_client_compositor_workspace_deactivate(struct xrt_compositor *xc)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_deactivate(icc->ipc_c);
}

xrt_result_t
comp_ipc_client_compositor_session_set_modal_state(struct xrt_compositor *xc, bool is_open)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_session_set_modal_state(icc->ipc_c, is_open);
}

xrt_result_t
comp_ipc_client_compositor_session_request_file_picker(struct xrt_compositor *xc,
                                                       const struct ipc_file_picker_info *info,
                                                       uint64_t *out_request_id)
{
	if (xc == NULL || info == NULL || out_request_id == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_request_id = 0;
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_session_request_file_picker(icc->ipc_c, info, out_request_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_get_file_picker_request(struct xrt_compositor *xc,
                                                             uint64_t request_id,
                                                             uint32_t *out_found,
                                                             uint32_t *out_client_id,
                                                             struct ipc_file_picker_info *out_info)
{
	if (xc == NULL || out_found == NULL || out_client_id == NULL || out_info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_get_file_picker_request(icc->ipc_c, request_id, out_found, out_client_id, out_info);
}

xrt_result_t
comp_ipc_client_compositor_workspace_file_dialog_result(struct xrt_compositor *xc,
                                                        uint64_t request_id,
                                                        uint32_t result_code,
                                                        const struct ipc_file_picker_result_path *path)
{
	if (xc == NULL || path == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_file_dialog_result(icc->ipc_c, request_id, result_code, path);
}

xrt_result_t
comp_ipc_client_compositor_workspace_get_state(struct xrt_compositor *xc, bool *out_active)
{
	if (xc == NULL || out_active == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_get_state(icc->ipc_c, out_active);
}

xrt_result_t
comp_ipc_client_compositor_workspace_add_capture_client(struct xrt_compositor *xc,
                                                        uint64_t hwnd,
                                                        uint32_t *out_client_id)
{
	if (xc == NULL || out_client_id == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_add_capture_client(icc->ipc_c, hwnd, out_client_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_remove_capture_client(struct xrt_compositor *xc, uint32_t client_id)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_remove_capture_client(icc->ipc_c, client_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_window_pose(struct xrt_compositor *xc,
                                                     uint32_t client_id,
                                                     const struct xrt_pose *pose,
                                                     float width_m,
                                                     float height_m)
{
	if (xc == NULL || pose == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_window_pose(icc->ipc_c, client_id, pose, width_m, height_m);
}

xrt_result_t
comp_ipc_client_compositor_workspace_get_window_pose(struct xrt_compositor *xc,
                                                     uint32_t client_id,
                                                     struct xrt_pose *out_pose,
                                                     float *out_width_m,
                                                     float *out_height_m)
{
	if (xc == NULL || out_pose == NULL || out_width_m == NULL || out_height_m == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_get_window_pose(icc->ipc_c, client_id, out_pose, out_width_m, out_height_m);
}

xrt_result_t
comp_ipc_client_compositor_workspace_enumerate_screens(struct xrt_compositor *xc,
                                                       struct ipc_workspace_screen_list *out_list)
{
	if (xc == NULL || out_list == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_enumerate_screens(icc->ipc_c, out_list);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_window_placement(struct xrt_compositor *xc,
                                                          uint32_t client_id,
                                                          const struct ipc_workspace_window_placement *placement)
{
	if (xc == NULL || placement == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_window_placement(icc->ipc_c, client_id, placement);
}

xrt_result_t
comp_ipc_client_compositor_workspace_get_window_placement(struct xrt_compositor *xc,
                                                          uint32_t client_id,
                                                          struct ipc_workspace_window_placement *out_placement)
{
	if (xc == NULL || out_placement == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_get_window_placement(icc->ipc_c, client_id, out_placement);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_window_visibility(struct xrt_compositor *xc,
                                                           uint32_t client_id,
                                                           bool visible)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_window_visibility(icc->ipc_c, client_id, visible);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_focused_client(struct xrt_compositor *xc, uint32_t client_id)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_focused_client(icc->ipc_c, client_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_reserved_keys(struct xrt_compositor *xc,
                                                       const struct ipc_workspace_reserved_keys *table)
{
	if (xc == NULL || table == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_reserved_keys(icc->ipc_c, table);
}

xrt_result_t
comp_ipc_client_compositor_workspace_get_focused_client(struct xrt_compositor *xc, uint32_t *out_client_id)
{
	if (xc == NULL || out_client_id == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_get_focused_client(icc->ipc_c, out_client_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_client_frame_rate_cap(struct xrt_compositor *xc,
                                                               uint32_t client_id,
                                                               float max_fps)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_client_frame_rate_cap(icc->ipc_c, client_id, max_fps);
}

xrt_result_t
comp_ipc_client_compositor_workspace_enumerate_input_events(struct xrt_compositor *xc,
                                                            uint32_t requested_capacity,
                                                            uint32_t *out_count,
                                                            void *out_events_buf,
                                                            size_t event_stride,
                                                            size_t event_buf_capacity)
{
	if (xc == NULL || out_count == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_count = 0;
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// When the caller has no buffer space we ask the server for zero
	// events so the (destructive) drain doesn't lose anything. capacity=0
	// is the only valid count-query because drained events are not
	// returned by a subsequent call.
	uint32_t cap = requested_capacity;
	if (out_events_buf == NULL || event_buf_capacity == 0 || event_stride == 0) {
		cap = 0;
	}
	if (cap > event_buf_capacity) {
		cap = (uint32_t)event_buf_capacity;
	}
	if (cap > IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX) {
		cap = IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX;
	}

	struct ipc_workspace_input_event_batch batch = {0};
	xrt_result_t xret = ipc_call_workspace_enumerate_input_events(icc->ipc_c, cap, &batch);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	if (cap == 0 || out_events_buf == NULL) {
		*out_count = 0;
		return XRT_SUCCESS;
	}

	// Translate wire events → public XrWorkspaceInputEventDXR records.
	// The caller's stride lets the bridge stay agnostic to the public
	// struct's exact layout — but we know what fields it carries because
	// the public header is part of the runtime ABI we own.
	uint32_t copy = batch.count;
	if (copy > cap) {
		copy = cap;
	}
	uint8_t *dst = (uint8_t *)out_events_buf;
	for (uint32_t i = 0; i < copy; i++) {
		const struct ipc_workspace_input_event *src = &batch.events[i];
		XrWorkspaceInputEventDXR *out =
		    (XrWorkspaceInputEventDXR *)(dst + (size_t)i * event_stride);
		memset(out, 0, sizeof(*out));
		out->eventType = (XrWorkspaceInputEventTypeDXR)src->event_type;
		out->timestampMs = src->timestamp_ms;
		switch (src->event_type) {
		case IPC_WORKSPACE_INPUT_EVENT_POINTER:
			out->pointer.hitClientId = (XrWorkspaceClientId)src->u.pointer.hit_client_id;
			out->pointer.hitRegion = (XrWorkspaceHitRegionDXR)src->u.pointer.hit_region;
			out->pointer.localUV.x = src->u.pointer.local_u;
			out->pointer.localUV.y = src->u.pointer.local_v;
			out->pointer.cursorX = (int32_t)src->u.pointer.cursor_x;
			out->pointer.cursorY = (int32_t)src->u.pointer.cursor_y;
			out->pointer.button = src->u.pointer.button;
			out->pointer.isDown = src->u.pointer.is_down ? XR_TRUE : XR_FALSE;
			out->pointer.modifiers = src->u.pointer.modifiers;
			out->pointer.chromeRegionId = (XrWorkspaceChromeRegionIdDXR)src->u.pointer.chrome_region_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_POINTER_HOVER:
			out->pointerHover.prevClientId =
			    (XrWorkspaceClientId)src->u.pointer_hover.prev_client_id;
			out->pointerHover.prevRegion =
			    (XrWorkspaceHitRegionDXR)src->u.pointer_hover.prev_region;
			out->pointerHover.currentClientId =
			    (XrWorkspaceClientId)src->u.pointer_hover.curr_client_id;
			out->pointerHover.currentRegion =
			    (XrWorkspaceHitRegionDXR)src->u.pointer_hover.curr_region;
			out->pointerHover.prevChromeRegionId =
			    (XrWorkspaceChromeRegionIdDXR)src->u.pointer_hover.prev_chrome_region_id;
			out->pointerHover.currentChromeRegionId =
			    (XrWorkspaceChromeRegionIdDXR)src->u.pointer_hover.curr_chrome_region_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_KEY:
			out->key.vkCode = src->u.key.vk_code;
			out->key.isDown = src->u.key.is_down ? XR_TRUE : XR_FALSE;
			out->key.modifiers = src->u.key.modifiers;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_SCROLL:
			out->scroll.deltaY = src->u.scroll.delta_y;
			out->scroll.cursorX = (int32_t)src->u.scroll.cursor_x;
			out->scroll.cursorY = (int32_t)src->u.scroll.cursor_y;
			out->scroll.modifiers = src->u.scroll.modifiers;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_POINTER_MOTION:
			out->pointerMotion.hitClientId =
			    (XrWorkspaceClientId)src->u.pointer_motion.hit_client_id;
			out->pointerMotion.hitRegion =
			    (XrWorkspaceHitRegionDXR)src->u.pointer_motion.hit_region;
			out->pointerMotion.localUV.x = src->u.pointer_motion.local_u;
			out->pointerMotion.localUV.y = src->u.pointer_motion.local_v;
			out->pointerMotion.cursorX = (int32_t)src->u.pointer_motion.cursor_x;
			out->pointerMotion.cursorY = (int32_t)src->u.pointer_motion.cursor_y;
			out->pointerMotion.buttonMask = src->u.pointer_motion.button_mask;
			out->pointerMotion.modifiers = src->u.pointer_motion.modifiers;
			out->pointerMotion.chromeRegionId = (XrWorkspaceChromeRegionIdDXR)src->u.pointer_motion.chrome_region_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_FRAME_TICK:
			out->frameTick.timestampNs = src->u.frame_tick.timestamp_ns;
			// spec_version 20: live viewer eye-midpoint for billboarding.
			out->frameTick.viewerPosInDisplaySpace.x = src->u.frame_tick.viewer_x;
			out->frameTick.viewerPosInDisplaySpace.y = src->u.frame_tick.viewer_y;
			out->frameTick.viewerPosInDisplaySpace.z = src->u.frame_tick.viewer_z;
			out->frameTick.viewerTracked = (XrBool32)src->u.frame_tick.viewer_valid;
			// spec_version 22: OS cursor position for the controller's per-frame hit-test.
			out->frameTick.cursorX = src->u.frame_tick.cursor_x;
			out->frameTick.cursorY = src->u.frame_tick.cursor_y;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_FOCUS_CHANGED:
			out->focusChanged.prevClientId =
			    (XrWorkspaceClientId)src->u.focus_changed.prev_client_id;
			out->focusChanged.currentClientId =
			    (XrWorkspaceClientId)src->u.focus_changed.curr_client_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_WINDOW_POSE_CHANGED:
			out->windowPoseChanged.clientId = (XrWorkspaceClientId)src->u.window_pose_changed.client_id;
			out->windowPoseChanged.pose.orientation.x = src->u.window_pose_changed.pose_orient_x;
			out->windowPoseChanged.pose.orientation.y = src->u.window_pose_changed.pose_orient_y;
			out->windowPoseChanged.pose.orientation.z = src->u.window_pose_changed.pose_orient_z;
			out->windowPoseChanged.pose.orientation.w = src->u.window_pose_changed.pose_orient_w;
			out->windowPoseChanged.pose.position.x = src->u.window_pose_changed.pose_pos_x;
			out->windowPoseChanged.pose.position.y = src->u.window_pose_changed.pose_pos_y;
			out->windowPoseChanged.pose.position.z = src->u.window_pose_changed.pose_pos_z;
			out->windowPoseChanged.widthMeters = src->u.window_pose_changed.width_m;
			out->windowPoseChanged.heightMeters = src->u.window_pose_changed.height_m;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_MODAL_OPEN:
		case IPC_WORKSPACE_INPUT_EVENT_MODAL_CLOSE:
			out->modal.clientId = (XrWorkspaceClientId)src->u.modal.client_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_FILE_PICKER_REQUEST:
			out->filePickerRequest.clientId = (XrWorkspaceClientId)src->u.file_picker_request.client_id;
			out->filePickerRequest.requestId = src->u.file_picker_request.request_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_FULLSCREEN_TOGGLED:
			out->fullscreenToggled.clientId = (XrWorkspaceClientId)src->u.fullscreen_toggled.client_id;
			out->fullscreenToggled.isFullscreen = src->u.fullscreen_toggled.is_fullscreen ? XR_TRUE : XR_FALSE;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_CLIENT_CONNECTED:
			out->clientConnected.clientId = (XrWorkspaceClientId)src->u.client_connected.client_id;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_SCREENS_CHANGED: // spec_version 25 (ADR-052)
			out->screensChanged.generation = src->u.screens_changed.generation;
			out->screensChanged.screenCount = src->u.screens_changed.screen_count;
			break;
		default:
			break;
		}
	}
	*out_count = copy;
	return XRT_SUCCESS;
}

static void
client_input_set_position(XrWorkspaceClientInputEventDXR *out, float u, float v)
{
	// The router writes NaN when the app has no placed rect.
	if (!isnan(u) && !isnan(v)) {
		out->positionValid = XR_TRUE;
		out->position.x = u;
		out->position.y = v;
	}
}

xrt_result_t
comp_ipc_client_compositor_workspace_client_enumerate_input_events(struct xrt_compositor *xc,
                                                                   uint32_t capacity,
                                                                   uint32_t *out_count,
                                                                   void *out_events)
{
	if (xc == NULL || out_count == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_count = 0;
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	// capacity 0 drains nothing: no round trip at all.
	if (capacity == 0 || out_events == NULL) {
		return XRT_SUCCESS;
	}
	if (capacity > IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX) {
		capacity = IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX;
	}

	struct ipc_workspace_input_event_batch batch = {0};
	xrt_result_t xret = ipc_call_workspace_client_enumerate_input_events(icc->ipc_c, capacity, &batch);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	XrWorkspaceClientInputEventDXR *dst = (XrWorkspaceClientInputEventDXR *)out_events;
	uint32_t n = batch.count < capacity ? batch.count : capacity;
	uint32_t written = 0;
	for (uint32_t i = 0; i < n; i++) {
		const struct ipc_workspace_input_event *src = &batch.events[i];
		XrWorkspaceClientInputEventDXR *out = &dst[written];
		memset(out, 0, sizeof(*out));
		out->timestampMs = src->timestamp_ms;
		switch (src->event_type) {
		case IPC_WORKSPACE_INPUT_EVENT_KEY:
			out->eventType = XR_WORKSPACE_CLIENT_INPUT_EVENT_KEY_DXR;
			out->vkCode = src->u.key.vk_code;
			out->isDown = src->u.key.is_down ? XR_TRUE : XR_FALSE;
			out->modifiers = src->u.key.modifiers;
			break;
		case IPC_WORKSPACE_INPUT_EVENT_POINTER:
			out->eventType = XR_WORKSPACE_CLIENT_INPUT_EVENT_BUTTON_DXR;
			out->button = src->u.pointer.button;
			out->isDown = src->u.pointer.is_down ? XR_TRUE : XR_FALSE;
			out->modifiers = src->u.pointer.modifiers;
			client_input_set_position(out, src->u.pointer.local_u, src->u.pointer.local_v);
			break;
		case IPC_WORKSPACE_INPUT_EVENT_POINTER_MOTION:
			out->eventType = XR_WORKSPACE_CLIENT_INPUT_EVENT_MOTION_DXR;
			out->buttonMask = src->u.pointer_motion.button_mask;
			out->modifiers = src->u.pointer_motion.modifiers;
			client_input_set_position(out, src->u.pointer_motion.local_u, src->u.pointer_motion.local_v);
			break;
		case IPC_WORKSPACE_INPUT_EVENT_SCROLL:
			out->eventType = XR_WORKSPACE_CLIENT_INPUT_EVENT_SCROLL_DXR;
			out->scrollDeltaY = src->u.scroll.delta_y;
			out->modifiers = src->u.scroll.modifiers;
			client_input_set_position(out, src->u.scroll.local_u, src->u.scroll.local_v);
			break;
		default: continue; // nothing else is routed to a content app
		}
		written++;
	}
	*out_count = written;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_workspace_pointer_capture_set(struct xrt_compositor *xc,
                                                         bool enabled,
                                                         uint32_t button)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_pointer_capture_set(icc->ipc_c, enabled, button);
}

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
                                                   float out_eye_right_m[3])
{
	if (xc == NULL || path_prefix == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_capture_request req = {0};
	size_t plen = strlen(path_prefix);
	if (plen >= sizeof(req.path_prefix)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	memcpy(req.path_prefix, path_prefix, plen);
	req.path_prefix[plen] = '\0';
	req.flags = flags;

	struct ipc_capture_result result = {0};
	xrt_result_t xret = ipc_call_workspace_capture_frame(icc->ipc_c, &req, &result);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	if (out_timestamp_ns)   *out_timestamp_ns   = result.timestamp_ns;
	if (out_atlas_w)        *out_atlas_w        = result.atlas_width;
	if (out_atlas_h)        *out_atlas_h        = result.atlas_height;
	if (out_eye_w)          *out_eye_w          = result.eye_width;
	if (out_eye_h)          *out_eye_h          = result.eye_height;
	if (out_views_written)  *out_views_written  = result.views_written;
	if (out_tile_columns)   *out_tile_columns   = result.tile_columns;
	if (out_tile_rows)      *out_tile_rows      = result.tile_rows;
	if (out_display_w_m)    *out_display_w_m    = result.display_width_m;
	if (out_display_h_m)    *out_display_h_m    = result.display_height_m;
	if (out_eye_left_m) {
		out_eye_left_m[0] = result.eye_left_m[0];
		out_eye_left_m[1] = result.eye_left_m[1];
		out_eye_left_m[2] = result.eye_left_m[2];
	}
	if (out_eye_right_m) {
		out_eye_right_m[0] = result.eye_right_m[0];
		out_eye_right_m[1] = result.eye_right_m[1];
		out_eye_right_m[2] = result.eye_right_m[2];
	}
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_locate_views_rig(struct xrt_compositor *xc,
                                            const struct ipc_view_rig_info *rig,
                                            int64_t at_timestamp_ns,
                                            uint32_t view_count,
                                            struct ipc_info_locate_views_rig *out_info)
{
	if (xc == NULL || rig == NULL || out_info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_session_locate_views_rig(icc->ipc_c, rig, at_timestamp_ns, view_count, out_info);
}

bool
comp_ipc_client_compositor_get_rig_travel(struct xrt_compositor *xc,
                                          int64_t at_timestamp_ns,
                                          struct xrt_pose *out_travel)
{
	if (out_travel == NULL) {
		return false;
	}
	*out_travel = (struct xrt_pose)XRT_POSE_IDENTITY;
	if (xc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}
	uint32_t valid = 0;
	struct xrt_pose travel = XRT_POSE_IDENTITY;
	if (ipc_call_session_get_rig_travel(icc->ipc_c, at_timestamp_ns, &valid, &travel) != XRT_SUCCESS ||
	    valid == 0) {
		return false;
	}
	*out_travel = travel;
	return true;
}

xrt_result_t
comp_ipc_client_system_compositor_locate_views_rig(struct xrt_system_compositor *xsysc,
                                                   const struct ipc_view_rig_info *rig,
                                                   int64_t at_timestamp_ns,
                                                   uint32_t view_count,
                                                   struct ipc_info_locate_views_rig *out_info)
{
	// Bridge-relay sessions (#396 W7) are headless: they have no per-session
	// native compositor (sess->xcn == NULL), so the xc-keyed sibling above
	// can't reach the IPC connection. Resolve it from the system compositor
	// instead, which the bridge session always holds. The container_of below
	// is only valid on an IPC client system compositor — gated by the
	// is_service_mode flag, which is set exclusively by
	// ipc_client_create_system_compositor (the bridge also forces
	// XRT_FORCE_MODE=ipc, so this is always the IPC variant in practice).
	if (xsysc == NULL || rig == NULL || out_info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (!xsysc->info.is_service_mode) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = container_of(xsysc, struct ipc_client_compositor, system);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_session_locate_views_rig(icc->ipc_c, rig, at_timestamp_ns, view_count, out_info);
}

xrt_result_t
comp_ipc_client_compositor_workspace_enumerate_clients(struct xrt_compositor *xc,
                                                       uint32_t capacity,
                                                       uint32_t *out_count,
                                                       uint32_t *out_ids)
{
	if (xc == NULL || out_count == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_count = 0;
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_client_list list = {0};
	xrt_result_t xret = ipc_call_workspace_enumerate_clients(icc->ipc_c, &list);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	uint32_t copy = list.id_count;
	if (out_ids != NULL && capacity > 0) {
		if (copy > capacity) {
			copy = capacity;
		}
		for (uint32_t i = 0; i < copy; i++) {
			out_ids[i] = list.ids[i];
		}
	} else {
		copy = 0;
	}
	*out_count = (out_ids == NULL || capacity == 0) ? list.id_count : copy;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_workspace_get_client_info(struct xrt_compositor *xc,
                                                     uint32_t client_id,
                                                     char *out_name,
                                                     size_t name_capacity,
                                                     uint64_t *out_pid,
                                                     uint32_t *out_z_order,
                                                     bool *out_is_focused,
                                                     bool *out_is_visible)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	struct ipc_app_state state = {0};
	xrt_result_t xret = ipc_call_workspace_get_client_info(icc->ipc_c, client_id, &state);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	if (out_name != NULL && name_capacity > 0) {
		size_t copy = name_capacity - 1;
		if (copy > sizeof(state.info.application_name) - 1) {
			copy = sizeof(state.info.application_name) - 1;
		}
		memcpy(out_name, state.info.application_name, copy);
		out_name[copy] = '\0';
	}
	if (out_pid)        *out_pid        = (uint64_t)state.pid;
	if (out_z_order)    *out_z_order    = state.z_order;
	if (out_is_focused) *out_is_focused = state.session_focused;
	if (out_is_visible) *out_is_visible = state.session_visible;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_workspace_request_client_exit(struct xrt_compositor *xc, uint32_t client_id)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_request_client_exit(icc->ipc_c, client_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_request_client_fullscreen(struct xrt_compositor *xc,
                                                               uint32_t client_id,
                                                               bool fullscreen)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_request_client_fullscreen(icc->ipc_c, client_id, fullscreen);
}

/*
 * Phase 2.C: chrome swapchain register/unregister + layout setter.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_register_chrome_swapchain(struct xrt_compositor *xc,
                                                               uint32_t client_id,
                                                               uint32_t swapchain_id)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_register_chrome_swapchain(icc->ipc_c, client_id, swapchain_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_unregister_chrome_swapchain(struct xrt_compositor *xc,
                                                                 uint32_t swapchain_id)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_unregister_chrome_swapchain(icc->ipc_c, swapchain_id);
}

/*!
 * Phase 2.C: helper to extract the IPC swapchain id from an xrt_swapchain.
 * Used by the state-tracker dispatch wrappers to register/unregister chrome
 * swapchains without pulling IPC headers into oxr_workspace.c.
 */
uint32_t
comp_ipc_client_compositor_get_swapchain_id(struct xrt_swapchain *xsc)
{
	if (xsc == NULL) {
		return 0;
	}
	struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc);
	return ics->id;
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_chrome_layout(struct xrt_compositor *xc,
                                                       uint32_t client_id,
                                                       const struct ipc_workspace_chrome_layout *layout)
{
	if (xc == NULL || layout == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_chrome_layout(icc->ipc_c, client_id, layout);
}

xrt_result_t
comp_ipc_client_compositor_workspace_update_chrome_layer_pose(struct xrt_compositor *xc,
                                                              uint32_t client_id,
                                                              const struct xrt_pose *pose_in_client)
{
	if (xc == NULL || pose_in_client == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_update_chrome_layer_pose(icc->ipc_c, client_id, pose_in_client);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_cursor(struct xrt_compositor *xc,
                                                 const struct ipc_workspace_cursor_info *info)
{
	if (xc == NULL || info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_cursor(icc->ipc_c, info);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_overlay(struct xrt_compositor *xc,
                                                  const struct ipc_workspace_overlay_info *info)
{
	if (xc == NULL || info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_overlay(icc->ipc_c, info);
}

// spec_version 26 (ADR-052 Amendment 2): an overlay composed only by @p screen_id's presenter.
xrt_result_t
comp_ipc_client_compositor_workspace_set_overlay_on_screen(struct xrt_compositor *xc,
                                                            const struct ipc_workspace_overlay_info *info,
                                                            uint64_t screen_id)
{
	if (xc == NULL || info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_overlay_on_screen(icc->ipc_c, info, screen_id);
}

xrt_result_t
comp_ipc_client_compositor_workspace_acquire_wakeup_event(struct xrt_compositor *xc,
                                                          xrt_graphics_sync_handle_t *out_handle)
{
	if (xc == NULL || out_handle == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	xrt_graphics_sync_handle_t handles[1] = {XRT_GRAPHICS_SYNC_HANDLE_INVALID};
	xrt_result_t xret = ipc_call_workspace_acquire_wakeup_event(icc->ipc_c, handles, 1);
	if (xret == XRT_SUCCESS) {
		*out_handle = handles[0];
	}
	return xret;
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_client_style(struct xrt_compositor *xc,
                                                      uint32_t client_id,
                                                      const struct ipc_workspace_client_style *style)
{
	if (xc == NULL || style == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_client_style(icc->ipc_c, client_id, style);
}

/*
 * Modal input grab bridge (XR_DXR_spatial_workspace, spec_version 18).
 *
 * Same gating contract as the workspace_* family: only valid when `xc` is
 * an ipc_client_compositor. The OpenXR state tracker forward-declares this
 * and the runtime DLL resolves it at link time.
 */
xrt_result_t
comp_ipc_client_compositor_workspace_set_input_grab(struct xrt_compositor *xc, bool grab)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_input_grab(icc->ipc_c, grab);
}

xrt_result_t
comp_ipc_client_compositor_workspace_set_cursor_depth(struct xrt_compositor *xc,
                                                       float hit_z_m,
                                                       bool over_window,
                                                       float dim_factor)
{
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	if (icc == NULL || icc->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_workspace_set_cursor_depth(icc->ipc_c, hit_z_m, over_window ? 1u : 0u, dim_factor);
}


/*
 *
 * Swapchain.
 *
 */

static void
ipc_compositor_swapchain_destroy(struct xrt_swapchain *xsc)
{
	struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc);
	struct ipc_client_compositor *icc = ics->icc;
	xrt_result_t xret;

	xret = ipc_call_swapchain_destroy(icc->ipc_c, ics->id);

	// Can't return anything here, just continue.
	IPC_CHK_ONLY_PRINT(icc->ipc_c, xret, "ipc_call_compositor_semaphore_destroy");

	free(xsc);
}

static xrt_result_t
ipc_compositor_swapchain_wait_image(struct xrt_swapchain *xsc, int64_t timeout_ns, uint32_t index)
{
	struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc);
	struct ipc_client_compositor *icc = ics->icc;
	xrt_result_t xret;

	xret = ipc_call_swapchain_wait_image(icc->ipc_c, ics->id, timeout_ns, index);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_swapchain_wait_image");
}

static xrt_result_t
ipc_compositor_swapchain_acquire_image(struct xrt_swapchain *xsc, uint32_t *out_index)
{
	struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc);
	struct ipc_client_compositor *icc = ics->icc;
	xrt_result_t xret;

	xret = ipc_call_swapchain_acquire_image(icc->ipc_c, ics->id, out_index);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_swapchain_acquire_image");
}

static xrt_result_t
ipc_compositor_swapchain_release_image(struct xrt_swapchain *xsc, uint32_t index)
{
	struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc);
	struct ipc_client_compositor *icc = ics->icc;
	xrt_result_t xret;

	xret = ipc_call_swapchain_release_image(icc->ipc_c, ics->id, index);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_swapchain_release_image");
}


/*
 *
 * Compositor semaphore functions.
 *
 */

static xrt_result_t
ipc_client_compositor_semaphore_wait(struct xrt_compositor_semaphore *xcsem, uint64_t value, uint64_t timeout_ns)
{
	struct ipc_client_compositor_semaphore *iccs = ipc_client_compositor_semaphore(xcsem);
	struct ipc_client_compositor *icc = iccs->icc;

	IPC_ERROR(icc->ipc_c, "Cannot call wait on client side!");

	return XRT_ERROR_IPC_FAILURE;
}

static void
ipc_client_compositor_semaphore_destroy(struct xrt_compositor_semaphore *xcsem)
{
	struct ipc_client_compositor_semaphore *iccs = ipc_client_compositor_semaphore(xcsem);
	struct ipc_client_compositor *icc = iccs->icc;
	xrt_result_t xret;

	xret = ipc_call_compositor_semaphore_destroy(icc->ipc_c, iccs->id);

	// Can't return anything here, just continue.
	IPC_CHK_ONLY_PRINT(icc->ipc_c, xret, "ipc_call_compositor_semaphore_destroy");

	free(iccs);
}


/*
 *
 * Compositor functions.
 *
 */

static xrt_result_t
ipc_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                               const struct xrt_swapchain_create_info *info,
                                               struct xrt_swapchain_create_properties *xsccp)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_swapchain_get_properties(icc->ipc_c, info, xsccp);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_swapchain_get_properties");
}

static xrt_result_t
swapchain_server_create(struct ipc_client_compositor *icc,
                        const struct xrt_swapchain_create_info *info,
                        struct xrt_swapchain **out_xsc)
{
	xrt_graphics_buffer_handle_t remote_handles[XRT_MAX_SWAPCHAIN_IMAGES] = {0};
	xrt_result_t xret;
	uint32_t handle;
	uint32_t image_count;
	uint64_t size;
	bool use_dedicated_allocation;
	bool is_d3d11_texture;

	xret = ipc_call_swapchain_create( //
	    icc->ipc_c,                   // connection
	    info,                         // in
	    &handle,                      // out
	    &image_count,                 // out
	    &size,                        // out
	    &use_dedicated_allocation,    // out
	    &is_d3d11_texture,            // out
	    remote_handles,               // handles
	    XRT_MAX_SWAPCHAIN_IMAGES);    // handles
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_swapchain_create");

	struct ipc_client_swapchain *ics = U_TYPED_CALLOC(struct ipc_client_swapchain);
	ics->base.base.image_count = image_count;
	ics->base.base.wait_image = ipc_compositor_swapchain_wait_image;
	ics->base.base.acquire_image = ipc_compositor_swapchain_acquire_image;
	ics->base.base.release_image = ipc_compositor_swapchain_release_image;
	ics->base.base.destroy = ipc_compositor_swapchain_destroy;
	ics->base.base.reference.count = 1;
	ics->base.limited_unique_id = u_limited_unique_id_get();
	ics->icc = icc;
	ics->id = handle;

	for (uint32_t i = 0; i < image_count; i++) {
		ics->base.images[i].handle = remote_handles[i];
		ics->base.images[i].size = size;
		ics->base.images[i].use_dedicated_allocation = use_dedicated_allocation;
		ics->base.images[i].is_d3d11_texture = is_d3d11_texture;
	}

	*out_xsc = &ics->base.base;

	return XRT_SUCCESS;
}

static xrt_result_t
swapchain_server_import(struct ipc_client_compositor *icc,
                        const struct xrt_swapchain_create_info *info,
                        struct xrt_image_native *native_images,
                        uint32_t image_count,
                        struct xrt_swapchain **out_xsc)
{
	struct ipc_arg_swapchain_from_native args = {0};
	xrt_graphics_buffer_handle_t handles[XRT_MAX_SWAPCHAIN_IMAGES] = {0};
	xrt_result_t xret;
	uint32_t id = 0;

	for (uint32_t i = 0; i < image_count; i++) {
		handles[i] = native_images[i].handle;
		args.sizes[i] = native_images[i].size;

#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
		// DXGI handles need to be dealt with differently, they are identified
		// by having their lower bit set to 1 during transfer
		if (native_images[i].is_dxgi_handle) {
			handles[i] = (void *)((size_t)handles[i] | 1);
		}
#endif
	}

	// This does not consume the handles, it copies them.
	xret = ipc_call_swapchain_import( //
	    icc->ipc_c,                   // connection
	    info,                         // in
	    &args,                        // in
	    handles,                      // handles
	    image_count,                  // handles
	    &id);                         // out
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_swapchain_create");

	struct ipc_client_swapchain *ics = U_TYPED_CALLOC(struct ipc_client_swapchain);
	ics->base.base.image_count = image_count;
	ics->base.base.wait_image = ipc_compositor_swapchain_wait_image;
	ics->base.base.acquire_image = ipc_compositor_swapchain_acquire_image;
	ics->base.base.release_image = ipc_compositor_swapchain_release_image;
	ics->base.base.destroy = ipc_compositor_swapchain_destroy;
	ics->base.base.reference.count = 1;
	ics->base.limited_unique_id = u_limited_unique_id_get();
	ics->icc = icc;
	ics->id = id;

	// The handles were copied in the IPC call so we can reuse them here.
	for (uint32_t i = 0; i < image_count; i++) {
		ics->base.images[i] = native_images[i];
	}

	*out_xsc = &ics->base.base;

	return XRT_SUCCESS;
}

static xrt_result_t
swapchain_allocator_create(struct ipc_client_compositor *icc,
                           struct xrt_image_native_allocator *xina,
                           const struct xrt_swapchain_create_info *info,
                           struct xrt_swapchain **out_xsc)
{
	struct xrt_swapchain_create_properties xsccp = {0};
	struct xrt_image_native *images = NULL;
	xrt_result_t xret;

	// Get any needed properties.
	xret = ipc_compositor_get_swapchain_create_properties(&icc->base.base, info, &xsccp);
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_compositor_get_swapchain_create_properties");

	// Alloc the array of structs for the images.
	images = U_TYPED_ARRAY_CALLOC(struct xrt_image_native, xsccp.image_count);

	// Now allocate the images themselves
	xret = xrt_images_allocate(xina, info, xsccp.image_count, images);
	IPC_CHK_WITH_GOTO(icc->ipc_c, xret, "xrt_images_allocate", out_free);

	/*
	 * The import function takes ownership of the handles,
	 * we do not need free them if the call succeeds.
	 */
	xret = swapchain_server_import(icc, info, images, xsccp.image_count, out_xsc);
	IPC_CHK_ONLY_PRINT(icc->ipc_c, xret, "swapchain_server_import");
	if (xret != XRT_SUCCESS) {
		xrt_images_free(xina, xsccp.image_count, images);
	}

out_free:
	free(images);

	return xret;
}

static xrt_result_t
ipc_compositor_swapchain_create(struct xrt_compositor *xc,
                                const struct xrt_swapchain_create_info *info,
                                struct xrt_swapchain **out_xsc)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	struct xrt_image_native_allocator *xina = icc->xina;
	xrt_result_t xret;

	if (xina == NULL) {
		xret = swapchain_server_create(icc, info, out_xsc);
	} else {
		xret = swapchain_allocator_create(icc, xina, info, out_xsc);
	}

	// Errors already printed.
	return xret;
}

static xrt_result_t
ipc_compositor_create_passthrough(struct xrt_compositor *xc, const struct xrt_passthrough_create_info *info)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_create_passthrough(icc->ipc_c, info);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_create_passthrough");
}

static xrt_result_t
ipc_compositor_create_passthrough_layer(struct xrt_compositor *xc, const struct xrt_passthrough_layer_create_info *info)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_create_passthrough_layer(icc->ipc_c, info);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_create_passthrough_layer");
}

static xrt_result_t
ipc_compositor_destroy_passthrough(struct xrt_compositor *xc)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_destroy_passthrough(icc->ipc_c);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_destroy_passthrough");
}

static xrt_result_t
ipc_compositor_swapchain_import(struct xrt_compositor *xc,
                                const struct xrt_swapchain_create_info *info,
                                struct xrt_image_native *native_images,
                                uint32_t image_count,
                                struct xrt_swapchain **out_xsc)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	// Errors already printed.
	return swapchain_server_import(icc, info, native_images, image_count, out_xsc);
}

static xrt_result_t
ipc_compositor_semaphore_create(struct xrt_compositor *xc,
                                xrt_graphics_sync_handle_t *out_handle,
                                struct xrt_compositor_semaphore **out_xcsem)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_graphics_sync_handle_t handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xrt_result_t xret;
	uint32_t id = 0;

	xret = ipc_call_compositor_semaphore_create(icc->ipc_c, &id, &handle, 1);
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_compositor_semaphore_create");

	struct ipc_client_compositor_semaphore *iccs = U_TYPED_CALLOC(struct ipc_client_compositor_semaphore);
	iccs->base.reference.count = 1;
	iccs->base.wait = ipc_client_compositor_semaphore_wait;
	iccs->base.destroy = ipc_client_compositor_semaphore_destroy;
	iccs->id = id;
	iccs->icc = icc;

	*out_handle = handle;
	*out_xcsem = &iccs->base;

	return XRT_SUCCESS;
}

static xrt_result_t
ipc_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	IPC_TRACE(icc->ipc_c, "Compositor begin session.");

	xret = ipc_call_session_begin(icc->ipc_c);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_session_begin");
}

static xrt_result_t
ipc_compositor_end_session(struct xrt_compositor *xc)
{
	IPC_TRACE_MARKER();

	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	IPC_TRACE(icc->ipc_c, "Compositor end session.");

	xret = ipc_call_session_end(icc->ipc_c);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_session_end");
}

static xrt_result_t
ipc_compositor_wait_frame(struct xrt_compositor *xc,
                          int64_t *out_frame_id,
                          int64_t *out_predicted_display_time,
                          int64_t *out_predicted_display_period)
{
	IPC_TRACE_MARKER();
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	int64_t frame_id = -1;
	int64_t wake_up_time_ns = 0;
	int64_t predicted_display_time = 0;
	int64_t predicted_display_period = 0;

	xret = ipc_call_compositor_predict_frame( //
	    icc->ipc_c,                           // Connection
	    &frame_id,                            // Frame id
	    &wake_up_time_ns,                     // When we should wake up
	    &predicted_display_time,              // Display time
	    &predicted_display_period);           // Current period
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_compositor_predict_frame");

	// Wait until the given wake up time.
	u_wait_until(&icc->sleeper, wake_up_time_ns);

	// Signal that we woke up.
	xret = ipc_call_compositor_wait_woke(icc->ipc_c, frame_id);
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_compositor_wait_woke");

	// Only write arguments once we have fully waited.
	*out_frame_id = frame_id;
	*out_predicted_display_time = predicted_display_time;
	*out_predicted_display_period = predicted_display_period;

	return xret;
}

static xrt_result_t
ipc_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_begin_frame(icc->ipc_c, frame_id);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_begin_frame");
}

static xrt_result_t
ipc_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];

	slot->data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
ipc_compositor_layer_projection(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                const struct xrt_layer_data *data)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	assert(data->type == XRT_LAYER_PROJECTION);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];
	struct ipc_layer_entry *layer = &slot->layers[icc->layers.layer_count];
	layer->xdev_id = 0; //! @todo Real id.
	layer->data = *data;
	for (uint32_t i = 0; i < data->view_count; ++i) {
		struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc[i]);
		layer->swapchain_ids[i] = ics->id;
	}
	// Increment the number of layers.
	icc->layers.layer_count++;

	return XRT_SUCCESS;
}

static xrt_result_t
ipc_compositor_layer_projection_depth(struct xrt_compositor *xc,
                                      struct xrt_device *xdev,
                                      struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                      struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                      const struct xrt_layer_data *data)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	assert(data->type == XRT_LAYER_PROJECTION_DEPTH);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];
	struct ipc_layer_entry *layer = &slot->layers[icc->layers.layer_count];
	struct ipc_client_swapchain *xscn[XRT_MAX_VIEWS];
	struct ipc_client_swapchain *d_xscn[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < data->view_count; ++i) {
		xscn[i] = ipc_client_swapchain(xsc[i]);
		d_xscn[i] = ipc_client_swapchain(d_xsc[i]);

		layer->swapchain_ids[i] = xscn[i]->id;
		layer->swapchain_ids[i + data->view_count] = d_xscn[i]->id;
	}

	layer->xdev_id = 0; //! @todo Real id.

	layer->data = *data;

	// Increment the number of layers.
	icc->layers.layer_count++;

	return XRT_SUCCESS;
}

static xrt_result_t
handle_layer(struct xrt_compositor *xc,
             struct xrt_device *xdev,
             struct xrt_swapchain *xsc,
             const struct xrt_layer_data *data,
             enum xrt_layer_type type)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	assert(data->type == type);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];
	struct ipc_layer_entry *layer = &slot->layers[icc->layers.layer_count];
	struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc);

	layer->xdev_id = 0; //! @todo Real id.
	layer->swapchain_ids[0] = ics->id;
	layer->swapchain_ids[1] = -1;
	layer->swapchain_ids[2] = -1;
	layer->swapchain_ids[3] = -1;
	layer->data = *data;

	// Increment the number of layers.
	icc->layers.layer_count++;

	return XRT_SUCCESS;
}

static xrt_result_t
ipc_compositor_layer_quad(struct xrt_compositor *xc,
                          struct xrt_device *xdev,
                          struct xrt_swapchain *xsc,
                          const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_QUAD);
}

static xrt_result_t
ipc_compositor_layer_cube(struct xrt_compositor *xc,
                          struct xrt_device *xdev,
                          struct xrt_swapchain *xsc,
                          const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_CUBE);
}

static xrt_result_t
ipc_compositor_layer_cylinder(struct xrt_compositor *xc,
                              struct xrt_device *xdev,
                              struct xrt_swapchain *xsc,
                              const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_CYLINDER);
}

static xrt_result_t
ipc_compositor_layer_equirect1(struct xrt_compositor *xc,
                               struct xrt_device *xdev,
                               struct xrt_swapchain *xsc,
                               const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_EQUIRECT1);
}

static xrt_result_t
ipc_compositor_layer_equirect2(struct xrt_compositor *xc,
                               struct xrt_device *xdev,
                               struct xrt_swapchain *xsc,
                               const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_EQUIRECT2);
}

static xrt_result_t
ipc_compositor_layer_passthrough(struct xrt_compositor *xc, struct xrt_device *xdev, const struct xrt_layer_data *data)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	assert(data->type == XRT_LAYER_PASSTHROUGH);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];
	struct ipc_layer_entry *layer = &slot->layers[icc->layers.layer_count];

	layer->xdev_id = 0; //! @todo Real id.
	layer->data = *data;

	// Increment the number of layers.
	icc->layers.layer_count++;

	return XRT_SUCCESS;
}

static xrt_result_t
ipc_compositor_layer_window_space(struct xrt_compositor *xc,
                                  struct xrt_device *xdev,
                                  struct xrt_swapchain *xsc,
                                  const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_WINDOW_SPACE);
}

static xrt_result_t
ipc_compositor_layer_local_2d(struct xrt_compositor *xc,
                              struct xrt_device *xdev,
                              struct xrt_swapchain *xsc,
                              const struct xrt_layer_data *data)
{
	return handle_layer(xc, xdev, xsc, data, XRT_LAYER_LOCAL_2D);
}

/*!
 * Zone-3D layers (XR_DXR_display_zones P5) carry view_count swapchains —
 * serialized projection-style: one swapchain id per view; the rest of the
 * layer (per-view proj data + zone rect + zone id) rides the xrt_layer_data
 * union verbatim in the shared-memory slot.
 */
static xrt_result_t
ipc_compositor_layer_zone_3d(struct xrt_compositor *xc,
                             struct xrt_device *xdev,
                             struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                             const struct xrt_layer_data *data)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	assert(data->type == XRT_LAYER_ZONE_3D);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];
	struct ipc_layer_entry *layer = &slot->layers[icc->layers.layer_count];
	layer->xdev_id = 0; //! @todo Real id.
	layer->data = *data;
	for (uint32_t i = 0; i < data->view_count; ++i) {
		struct ipc_client_swapchain *ics = ipc_client_swapchain(xsc[i]);
		layer->swapchain_ids[i] = ics->id;
	}
	// Increment the number of layers.
	icc->layers.layer_count++;

	return XRT_SUCCESS;
}

#ifdef XRT_OS_WINDOWS
/*!
 * #1810 — service a capture request for an IPC client.
 *
 * The in-process compositors read their own atlas back; an IPC client owns no
 * atlas, so before this the MCP @c capture_frame tool answered "not wired" and
 * the per-exe trigger file sat on disk forever. Both now ask the SERVICE for this
 * client's per-client atlas — the pre-weave, content-sized buffer its display
 * processor consumes, encoded bytes as stored (ADR-044 §5), alpha forced opaque
 * unless DXR_ATLAS_CAPTURE_RAW_ALPHA=1 here — over the existing
 * workspace_capture_frame call (the xrCaptureAtlasDXR IPC branch), then move the
 * file to the exact path the in-process compositors would have written, so every
 * recipe keeps its filename.
 *
 * Both MCP modes map to the service's PROJECTION_ONLY stage: that is the only
 * per-client buffer the service has, and it is everything this client sends the
 * DP (Local2D / window-space included on the standalone path). Under a
 * workspace an app may not capture (#960) and this reports failure.
 *
 * Runs on the app's thread right after the commit's layer-sync call returned,
 * once per commit — the same cadence as the in-process u_capture_intent_poll.
 * The service call is bounded (copy + Map under render_mutex, on an explicit
 * request only); nothing here waits on another process otherwise.
 */
static void
ipc_client_capture_poll(struct ipc_client_compositor *icc)
{
	if (!icc->mcp_capture_installed) {
		return;
	}

	u_capture_intent_poll(&icc->capture_intent, &icc->mcp_capture);
	if (!icc->capture_intent.pending) {
		return;
	}

	const char *path = icc->capture_intent.path;
	bool ok = false;

	// Prefix = the target path minus ".png"; the service appends
	// "_atlas_<views>_<cols>x<rows>.png" and we rename it onto the target.
	struct ipc_capture_request req = {0};
	size_t plen = strlen(path);
	if (plen > 4 && _stricmp(path + plen - 4, ".png") == 0) {
		plen -= 4;
	}
	if (plen > 0 && plen < sizeof(req.path_prefix)) {
		memcpy(req.path_prefix, path, plen);
		req.path_prefix[plen] = '\0';
		req.flags = IPC_CAPTURE_FLAG_PROJECTION_ONLY |
		            (u_image_capture_raw_alpha() ? IPC_CAPTURE_FLAG_RAW_ALPHA : 0u);

		struct ipc_capture_result result = {0};
		xrt_result_t xret = ipc_call_workspace_capture_frame(icc->ipc_c, &req, &result);
		if (xret == XRT_SUCCESS && (result.views_written & IPC_CAPTURE_FLAG_PROJECTION_ONLY) != 0) {
			uint32_t cols = result.tile_columns > 0 ? result.tile_columns : 1;
			uint32_t rows = result.tile_rows > 0 ? result.tile_rows : 1;
			char written[IPC_CAPTURE_PATH_MAX + 48];
			snprintf(written, sizeof(written), "%s_atlas_%u_%ux%u.png", req.path_prefix, cols * rows,
			         cols, rows);
			ok = MoveFileExA(written, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0;
			if (ok) {
				U_LOG_W("[capture] IPC client atlas -> %s (%ux%u, grid %ux%u, mode=%u, raw_alpha=%d)", path,
				        result.atlas_width, result.atlas_height, cols, rows, icc->capture_intent.mode,
				        (int)((req.flags & IPC_CAPTURE_FLAG_RAW_ALPHA) != 0));
			} else {
				U_LOG_W("[capture] IPC client atlas: service wrote %s but the move to %s failed (%lu)",
				        written, path, (unsigned long)GetLastError());
			}
		} else {
			U_LOG_W("[capture] IPC client atlas: service wrote nothing for %s (xret=%d views_written=0x%x) "
			        "-- an app cannot capture under a workspace controller (#960); see the service log",
			        path, (int)xret, result.views_written);
		}
	} else {
		U_LOG_W("[capture] IPC client atlas: path too long for the capture request: %s", path);
	}

	u_capture_intent_complete(&icc->capture_intent, &icc->mcp_capture, ok);
}
#endif

static xrt_result_t
ipc_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	bool valid_sync = xrt_graphics_sync_handle_is_valid(sync_handle);

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];

	// Last bit of data to put in the shared memory area.
	slot->layer_count = icc->layers.layer_count;

	xret = ipc_call_compositor_layer_sync( //
	    icc->ipc_c,                        //
	    icc->layers.slot_id,               //
	    icc->workspace_sync_fence_value,   //
	    &sync_handle,                      //
	    valid_sync ? 1 : 0,                //
	    &icc->layers.slot_id);             //

	/*
	 * We are probably in a really bad state if we fail, at
	 * least print out the error and continue as best we can.
	 */
	IPC_CHK_ONLY_PRINT(icc->ipc_c, xret, "ipc_call_compositor_layer_sync_with_semaphore");

	// Reset.
	icc->layers.layer_count = 0;

	// Need to consume this handle.
	if (valid_sync) {
		u_graphics_sync_unref(&sync_handle);
	}

#ifdef XRT_OS_WINDOWS
	ipc_client_capture_poll(icc); // #1810
#endif

	return xret;
}

static xrt_result_t
ipc_compositor_layer_commit_with_semaphore(struct xrt_compositor *xc,
                                           struct xrt_compositor_semaphore *xcsem,
                                           uint64_t value)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	struct ipc_client_compositor_semaphore *iccs = ipc_client_compositor_semaphore(xcsem);
	xrt_result_t xret;

	struct ipc_shared_memory *ism = icc->ipc_c->ism;
	struct ipc_layer_slot *slot = &ism->slots[icc->layers.slot_id];

	// Last bit of data to put in the shared memory area.
	slot->layer_count = icc->layers.layer_count;

	xret = ipc_call_compositor_layer_sync_with_semaphore( //
	    icc->ipc_c,                                       //
	    icc->layers.slot_id,                              //
	    iccs->id,                                         //
	    value,                                            //
	    icc->workspace_sync_fence_value,                  //
	    &icc->layers.slot_id);                            //

	/*
	 * We are probably in a really bad state if we fail, at
	 * least print out the error and continue as best we can.
	 */
	IPC_CHK_ONLY_PRINT(icc->ipc_c, xret, "ipc_call_compositor_layer_sync_with_semaphore");

	// Reset.
	icc->layers.layer_count = 0;

#ifdef XRT_OS_WINDOWS
	ipc_client_capture_poll(icc); // #1810
#endif

	return xret;
}

static xrt_result_t
ipc_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_discard_frame(icc->ipc_c, frame_id);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_discard_frame");
}

static xrt_result_t
ipc_compositor_set_performance_level(struct xrt_compositor *xc,
                                     enum xrt_perf_domain domain,
                                     enum xrt_perf_set_level level)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;
	xret = ipc_call_compositor_set_performance_level(icc->ipc_c, domain, level);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_set_performance_level");
}

static xrt_result_t
ipc_compositor_set_thread_hint(struct xrt_compositor *xc, enum xrt_thread_hint hint, uint32_t thread_id)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_set_thread_hint(icc->ipc_c, hint, thread_id);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_set_thread_hint");
}

static xrt_result_t
ipc_compositor_get_display_refresh_rate(struct xrt_compositor *xc, float *out_display_refresh_rate_hz)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_get_display_refresh_rate(icc->ipc_c, out_display_refresh_rate_hz);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_get_display_refresh_rate");
}

static xrt_result_t
ipc_compositor_request_display_refresh_rate(struct xrt_compositor *xc, float display_refresh_rate_hz)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_request_display_refresh_rate(icc->ipc_c, display_refresh_rate_hz);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_request_display_refresh_rate");
}

static xrt_result_t
ipc_compositor_get_reference_bounds_rect(struct xrt_compositor *xc,
                                         enum xrt_reference_space_type reference_space_type,
                                         struct xrt_vec2 *bounds)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	xrt_result_t xret;

	xret = ipc_call_compositor_get_reference_bounds_rect(icc->ipc_c, reference_space_type, bounds);
	IPC_CHK_ALWAYS_RET(icc->ipc_c, xret, "ipc_call_compositor_get_reference_bounds_rect");
}

#ifdef IPC_CLIENT_HAVE_DRAG_SNAP
/*!
 * Drag snap of a window-bound IPC session's own window. Runs on the window's
 * thread inside its modal move loop (WM_WINDOWPOSCHANGING), under the drag-snap
 * binding's shared lock; the prewarm runs once on the thread creating the
 * compositor. The IPC call serialises with every other call of this connection
 * on ipc_c->mutex, so a drag step can wait out one in-flight call of the app's
 * render thread, and then the service's render_mutex for its own answer. No
 * thread holding ipc_c->mutex ever waits on this window's thread (the pipe read
 * is a plain blocking ReadFile, which dispatches no window messages), and the
 * drag-snap destroy that waits out a snap in flight is never called with
 * ipc_c->mutex held.
 */
static bool
ipc_client_app_drag_snap(void *userdata,
                         int32_t origin_x,
                         int32_t origin_y,
                         int32_t target_x,
                         int32_t target_y,
                         int32_t *out_x,
                         int32_t *out_y)
{
	struct ipc_client_compositor *icc = (struct ipc_client_compositor *)userdata;
	*out_x = target_x;
	*out_y = target_y;
	if (icc == NULL || icc->ipc_c == NULL || icc->app_snap_never) {
		return false;
	}

	bool snapped = false;
	bool never = false;
	int32_t sx = target_x, sy = target_y;
	xrt_result_t xret = ipc_call_compositor_snap_window_rect(icc->ipc_c, origin_x, origin_y, target_x, target_y,
	                                                         &snapped, &sx, &sy, &never);
	if (xret != XRT_SUCCESS || never) {
		icc->app_snap_never = true;
		U_LOG_W("IPC client: the service does not snap this window's drags (%s) — it moves unsnapped",
		        xret != XRT_SUCCESS ? "call failed" : "not for this session");
		return false;
	}
	if (!snapped) {
		return false;
	}
	*out_x = sx;
	*out_y = sy;
	return true;
}
#endif

static void
ipc_compositor_destroy(struct xrt_compositor *xc)
{
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);

	assert(icc->compositor_created);

#ifdef IPC_CLIENT_HAVE_DRAG_SNAP
	// Before anything else: once this returns no snap is in flight and none
	// will start, so the connection the callback uses may go away after it.
	comp_tt_drag_snap_destroy(&icc->app_drag_snap);
#endif

	os_precise_sleeper_deinit(&icc->sleeper);

#ifdef XRT_OS_WINDOWS
	// #1810: drop the MCP capture hand-off before its storage can be reused.
	if (icc->mcp_capture_installed) {
		mcp_capture_uninstall();
		mcp_capture_fini(&icc->mcp_capture);
		icc->mcp_capture_installed = false;
	}
#endif

	icc->compositor_created = false;
}

static void
ipc_compositor_init(struct ipc_client_compositor *icc, struct xrt_compositor_native **out_xcn)
{
	icc->base.base.get_swapchain_create_properties = ipc_compositor_get_swapchain_create_properties;
	icc->base.base.create_swapchain = ipc_compositor_swapchain_create;
	icc->base.base.import_swapchain = ipc_compositor_swapchain_import;
	icc->base.base.create_semaphore = ipc_compositor_semaphore_create;
	icc->base.base.create_passthrough = ipc_compositor_create_passthrough;
	icc->base.base.create_passthrough_layer = ipc_compositor_create_passthrough_layer;
	icc->base.base.destroy_passthrough = ipc_compositor_destroy_passthrough;
	icc->base.base.begin_session = ipc_compositor_begin_session;
	icc->base.base.end_session = ipc_compositor_end_session;
	icc->base.base.wait_frame = ipc_compositor_wait_frame;
	icc->base.base.begin_frame = ipc_compositor_begin_frame;
	icc->base.base.discard_frame = ipc_compositor_discard_frame;
	icc->base.base.layer_begin = ipc_compositor_layer_begin;
	icc->base.base.layer_projection = ipc_compositor_layer_projection;
	icc->base.base.layer_projection_depth = ipc_compositor_layer_projection_depth;
	icc->base.base.layer_quad = ipc_compositor_layer_quad;
	icc->base.base.layer_cube = ipc_compositor_layer_cube;
	icc->base.base.layer_cylinder = ipc_compositor_layer_cylinder;
	icc->base.base.layer_equirect1 = ipc_compositor_layer_equirect1;
	icc->base.base.layer_equirect2 = ipc_compositor_layer_equirect2;
	icc->base.base.layer_passthrough = ipc_compositor_layer_passthrough;
	icc->base.base.layer_window_space = ipc_compositor_layer_window_space;
	icc->base.base.layer_local_2d = ipc_compositor_layer_local_2d;
	icc->base.base.layer_zone_3d = ipc_compositor_layer_zone_3d;
	icc->base.base.layer_commit = ipc_compositor_layer_commit;
	icc->base.base.layer_commit_with_semaphore = ipc_compositor_layer_commit_with_semaphore;
	icc->base.base.destroy = ipc_compositor_destroy;
	icc->base.base.set_thread_hint = ipc_compositor_set_thread_hint;
	icc->base.base.get_display_refresh_rate = ipc_compositor_get_display_refresh_rate;
	icc->base.base.request_display_refresh_rate = ipc_compositor_request_display_refresh_rate;
	icc->base.base.set_performance_level = ipc_compositor_set_performance_level;
	icc->base.base.get_reference_bounds_rect = ipc_compositor_get_reference_bounds_rect;

	// Using in wait frame.
	os_precise_sleeper_init(&icc->sleeper);

#ifdef XRT_OS_WINDOWS
	// #1810: wire the per-app MCP capture_frame tool + the %TEMP% atlas trigger
	// files for this IPC session, exactly as the in-process compositors do at
	// create. Windows-only: only the D3D11 service answers the capture call.
	memset(&icc->capture_intent, 0, sizeof(icc->capture_intent));
	mcp_capture_init(&icc->mcp_capture);
	mcp_capture_install(&icc->mcp_capture);
	icc->mcp_capture_installed = true;
#endif

	// Fetch info from the compositor, among it the format format list.
	get_info(&(icc->base.base), &icc->base.base.info);

	*out_xcn = &icc->base;
}


/*
 *
 * Loopback image allocator.
 *
 */

#ifdef IPC_USE_LOOPBACK_IMAGE_ALLOCATOR
static inline xrt_result_t
ipc_compositor_images_allocate(struct xrt_image_native_allocator *xina,
                               const struct xrt_swapchain_create_info *xsci,
                               size_t in_image_count,
                               struct xrt_image_native *out_images)
{
	struct ipc_client_compositor *icc = container_of(xina, struct ipc_client_compositor, loopback_xina);

	int remote_fds[IPC_MAX_SWAPCHAIN_FDS] = {0};
	xrt_result_t xret;
	uint32_t image_count;
	uint32_t handle;
	uint64_t size;

	for (size_t i = 0; i < ARRAY_SIZE(remote_fds); i++) {
		remote_fds[i] = -1;
	}

	for (size_t i = 0; i < in_image_count; i++) {
		out_images[i].fd = -1;
		out_images[i].size = 0;
	}

	xret = ipc_call_swapchain_create( //
	    icc->ipc_c,                   // connection
	    xsci,                         // in
	    &handle,                      // out
	    &image_count,                 // out
	    &size,                        // out
	    remote_fds,                   // fds
	    IPC_MAX_SWAPCHAIN_FDS);       // fds
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_swapchain_create");

	/*
	 * It's okay to destroy it immediately, the native handles are
	 * now owned by us and we keep the buffers alive that way.
	 */
	xret = ipc_call_swapchain_destroy(icc->ipc_c, handle);
	assert(xret == XRT_SUCCESS);

	// Clumsy way of handling this.
	if (image_count < in_image_count) {
		for (uint32_t k = 0; k < image_count && k < in_image_count; k++) {
			/*
			 * Overly-broad condition: we know that any fd not touched by
			 * ipc_call_swapchain_create will be -1.
			 */
			if (remote_fds[k] >= 0) {
				close(remote_fds[k]);
				remote_fds[k] = -1;
			}
		}

		return XRT_ERROR_IPC_FAILURE;
	}

	// Copy up to in_image_count, or image_count what ever is lowest.
	uint32_t i = 0;
	for (; i < image_count && i < in_image_count; i++) {
		out_images[i].fd = remote_fds[i];
		out_images[i].size = size;
	}

	// Close any fds we are not interested in.
	for (; i < image_count; i++) {
		/*
		 * Overly-broad condition: we know that any fd not touched by
		 * ipc_call_swapchain_create will be -1.
		 */
		if (remote_fds[i] >= 0) {
			close(remote_fds[i]);
			remote_fds[i] = -1;
		}
	}

	return XRT_SUCCESS;
}

static inline xrt_result_t
ipc_compositor_images_free(struct xrt_image_native_allocator *xina,
                           size_t image_count,
                           struct xrt_image_native *out_images)
{
	for (uint32_t i = 0; i < image_count; i++) {
		close(out_images[i].fd);
		out_images[i].fd = -1;
		out_images[i].size = 0;
	}

	return XRT_SUCCESS;
}

static inline void
ipc_compositor_images_destroy(struct xrt_image_native_allocator *xina)
{
	// Noop
}
#endif


/*
 *
 * System compositor.
 *
 */

xrt_result_t
ipc_syscomp_create_native_compositor(struct xrt_system_compositor *xsc,
                                     const struct xrt_session_info *xsi,
                                     struct xrt_session_event_sink *xses,
                                     struct xrt_compositor_native **out_xcn)
{
	struct ipc_client_compositor *icc = container_of(xsc, struct ipc_client_compositor, system);

	IPC_ERROR(icc->ipc_c, "This function shouldn't be called!");

	return XRT_ERROR_IPC_FAILURE;
}

/*!
 * Workspace controller mode-flip hook (#234). Marshals to the server-side
 * comp_d3d11_service_workspace_request_mode_flip via the workspace_request_
 * display_mode IPC RPC. Returns true on success so the OXR layer's
 * xrRequestDisplayRenderingModeDXR skips its legacy immediate-flip path.
 */
static bool
ipc_syscomp_request_workspace_mode_flip(struct xrt_system_compositor *xsc, uint32_t mode_index)
{
	if (xsc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = container_of(xsc, struct ipc_client_compositor, system);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}
	xrt_result_t r = ipc_call_workspace_request_display_mode(icc->ipc_c, mode_index);
	return r == XRT_SUCCESS;
}

/*!
 * Workspace controller view-rig override hook (#396 W7). Marshals the xrt rig
 * into the IPC wire shape and forwards it to the server-side
 * comp_d3d11_service_set_workspace_view_rig via the workspace_set_view_rig RPC.
 * The server applies it to the workspace's app-client locates. Returns true on
 * success so the OXR layer reports XR_SUCCESS.
 */
static bool
ipc_syscomp_set_workspace_view_rig(struct xrt_system_compositor *xsc, const struct xrt_view_rig *rig)
{
	if (xsc == NULL) {
		return false;
	}
	struct ipc_client_compositor *icc = container_of(xsc, struct ipc_client_compositor, system);
	if (icc == NULL || icc->ipc_c == NULL) {
		return false;
	}
	struct ipc_view_rig_info wire = {0};
	if (rig != NULL) {
		wire.rig_type = (rig->type == XRT_VIEW_RIG_CAMERA)
		                    ? IPC_VIEW_RIG_CAMERA
		                    : (rig->type == XRT_VIEW_RIG_DISPLAY ? IPC_VIEW_RIG_DISPLAY : IPC_VIEW_RIG_NONE);
		wire.pose = rig->pose;
		wire.virtual_display_height = rig->virtual_display_height;
		wire.perspective_factor = rig->perspective_factor;
		wire.inv_convergence_distance = rig->inv_convergence_distance;
		wire.half_tan_vfov = rig->half_tan_vfov;
		wire.m2v = rig->m2v;
		wire.ipd_factor = rig->ipd_factor;
		wire.parallax_factor = rig->parallax_factor;
	}
	xrt_result_t r = ipc_call_workspace_set_view_rig(icc->ipc_c, &wire);
	return r == XRT_SUCCESS;
}

static void
ipc_syscomp_destroy(struct xrt_system_compositor *xsc)
{
	struct ipc_client_compositor *icc = container_of(xsc, struct ipc_client_compositor, system);

	// Does null checking.
	xrt_images_destroy(&icc->xina);

	//! @todo Implement
	IPC_TRACE(icc->ipc_c, "NOT IMPLEMENTED compositor destroy.");

	free(icc);
}


/*
 *
 * 'Exported' functions.
 *
 */

xrt_result_t
ipc_client_create_native_compositor(struct xrt_system_compositor *xsysc,
                                    const struct xrt_session_info *xsi,
                                    struct xrt_compositor_native **out_xcn)
{
	struct ipc_client_compositor *icc = container_of(xsysc, struct ipc_client_compositor, system);
	xrt_result_t xret;

	if (icc->compositor_created) {
		return XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED;
	}

	/*
	 * Needs to be done before init, we don't own the service side session
	 * the session does. But we create it here in case any extra arguments
	 * that only the compositor knows about needs to be sent.
	 */
	bool initial_visible = false;
	bool initial_focused = false;
	xret = ipc_call_session_create( //
	    icc->ipc_c,                 // ipc_c
	    xsi,                        // xsi
	    true,                       // create_native_compositor
	    &initial_visible,           // out_initial_visible
	    &initial_focused);          // out_initial_focused
	IPC_CHK_AND_RET(icc->ipc_c, xret, "ipc_call_session_create");

	// Store initial state for the OpenXR layer to query (avoids race condition)
	icc->initial_visible = initial_visible;
	icc->initial_focused = initial_focused;

	// Needs to be done after session create call.
	ipc_compositor_init(icc, out_xcn);

	// Set initial visibility/focus in compositor info (for OpenXR layer to read)
	// This avoids the race condition where events must be polled before these are set
	icc->base.base.info.initial_visible = initial_visible;
	icc->base.base.info.initial_focused = initial_focused;

#ifdef IPC_CLIENT_HAVE_DRAG_SNAP
	// A window-bound session whose window the service may present into: snap
	// the window's drags to the display processor's phase, as the in-process
	// path's window-bound weaver does. The target is the window's client-area
	// origin (the service presents the whole client area). A shared-texture
	// session presents itself and is never woven into its window. The service
	// decides per drag step whether it weaves this window right now, so the
	// binding is always active here. The create prewarms one snap from this
	// thread (no lock held: the call takes ipc_c->mutex like any other).
	icc->app_snap_never = false;
	icc->app_drag_snap = NULL;
	if (xsi != NULL && xsi->external_window_handle != NULL && xsi->shared_texture_handle == NULL) {
		icc->app_drag_snap = comp_tt_drag_snap_create(xsi->external_window_handle, 0, 0,
		                                              ipc_client_app_drag_snap, icc, "ipc-handle");
		comp_tt_drag_snap_update(icc->app_drag_snap, xsi->external_window_handle, 0, 0, true);
	}
#endif

	icc->compositor_created = true;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_client_create_system_compositor(struct ipc_connection *ipc_c,
                                    struct xrt_image_native_allocator *xina,
                                    struct xrt_device *xdev,
                                    struct xrt_system_compositor **out_xcs)
{
	struct ipc_client_compositor *c = U_TYPED_CALLOC(struct ipc_client_compositor);

	c->system.create_native_compositor = ipc_syscomp_create_native_compositor;
	c->system.destroy = ipc_syscomp_destroy;
	// #234: workspace controllers' xrRequestDisplayRenderingModeDXR hook.
	// IPC clients (including the shell, which IS a workspace controller)
	// marshal the request to the server-side comp_d3d11_service hook so
	// it routes through the acked-flip + curtain path.
	c->system.request_workspace_mode_flip = ipc_syscomp_request_workspace_mode_flip;
	c->system.set_workspace_view_rig = ipc_syscomp_set_workspace_view_rig;
	c->ipc_c = ipc_c;
	c->xina = xina;


#ifdef IPC_USE_LOOPBACK_IMAGE_ALLOCATOR
	c->loopback_xina.images_allocate = ipc_compositor_images_allocate;
	c->loopback_xina.images_free = ipc_compositor_images_free;
	c->loopback_xina.destroy = ipc_compositor_images_destroy;

	if (c->xina == NULL) {
		c->xina = &c->loopback_xina;
	}
#endif

	// Fetch info from the system compositor.
	get_system_info(c, &c->system.info);

	// Mark that we're running in service mode (IPC client)
	// This flag is used to prevent in-process compositors (like D3D11 native) from being used
	c->system.info.is_service_mode = true;

	*out_xcs = &c->system;

	return XRT_SUCCESS;
}


/*
 * XR_DXR_lift bridges (ADR-042) — thin accessors the OpenXR state tracker
 * (oxr_conv.c, oxr_weave.c) forward-declares, like the weave bridges above:
 * extract the session's connection (and, for weave rects, forward to
 * ipc_client_lift.c). Streams belong to the
 * connection, so a session's streams die with its connection.
 */
static struct ipc_connection *
lift_conn(struct xrt_compositor *xc)
{
	if (xc == NULL) {
		return NULL;
	}
	struct ipc_client_compositor *icc = ipc_client_compositor(xc);
	return icc != NULL ? icc->ipc_c : NULL;
}

/*!
 * The session's connection, for oxr_conv.c: every stream call goes straight to
 * ipc_client_lift.c on it — the same calls an in-process session makes on its
 * lift-only connection (ADR-049), so one code path serves both.
 */
struct ipc_connection *
comp_ipc_client_compositor_lift_connection(struct xrt_compositor *xc)
{
	return lift_conn(xc);
}

xrt_result_t
comp_ipc_client_compositor_lift_weave_rects(struct xrt_compositor *xc,
                                            uint32_t count,
                                            const struct xrt_lift_weave_rect *rects)
{
	struct ipc_client_compositor *icc = xc != NULL ? ipc_client_compositor(xc) : NULL;
	if (icc != NULL && icc->ipc_c != NULL) {
		// v27: the rects belong to the submit of the scope's window.
		xrt_result_t wx = ipc_client_weave_window_ensure(icc->ipc_c, &icc->weave_window);
		if (wx != XRT_SUCCESS) {
			return wx;
		}
	}
	return ipc_client_lift_weave_rects(lift_conn(xc), count, rects);
}
