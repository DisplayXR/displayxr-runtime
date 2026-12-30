// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Service and session fake for tests_oxr_weave_window (see the .cpp).
 *
 * Real: oxr_weave.c, oxr_weave_window.c, the handle and logger code, and
 * ipc_client_weave_window.c (which window a connection's calls are about).
 * Faked here: the generated wire calls for windows (ipc_call_weave_window_*), and
 * the weave bridges of ipc_client_compositor.c, each reduced to a trace line and
 * a scripted answer. A bridge asks ipc_client_weave_window_ensure first exactly
 * where the real one does.
 */

#include "tests_oxr_weave_window_fake.h"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_lift.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_weave_dmabuf.h"

#include "os/os_time.h"
#include "util/u_misc.h"
#include "util/u_snap_grid.h"
#include "util/u_time.h"

#include "oxr_handle.h"
#include "oxr_logger.h"
#include "oxr_xret.h"

#include "client/ipc_client.h"
#include "client/ipc_client_weave_window.h"
#include "ipc_client_generated.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/*
 *
 * Trace and script.
 *
 */

static char s_trace[WF_TRACE_MAX][WF_TRACE_LINE];
static size_t s_trace_count;

static struct
{
	xrt_result_t create_xret;
	xrt_result_t submit_xret;
	xrt_result_t locate_xret;
	struct xrt_weave_window_state state;
	uint32_t w, h;
	uint32_t next_id;
	bool alive[256];
	uint32_t current;
	void (*on_create)(void *);
	void *on_create_ptr;
} s_svc;

static void
trace(const char *fmt, ...)
{
	if (s_trace_count >= WF_TRACE_MAX) {
		return;
	}
	va_list args;
	va_start(args, fmt);
	vsnprintf(s_trace[s_trace_count++], WF_TRACE_LINE, fmt, args);
	va_end(args);
}

size_t
wf_trace_count(void)
{
	return s_trace_count;
}

const char *
wf_trace_line(size_t i)
{
	return i < s_trace_count ? s_trace[i] : "";
}

void
wf_trace_clear(void)
{
	s_trace_count = 0;
}

void
wf_reset(void)
{
	s_trace_count = 0;
	memset(&s_svc, 0, sizeof(s_svc));
	s_svc.w = 640;
	s_svc.h = 480;
	s_svc.state.state = XRT_WEAVE_WINDOW_STATE_WOVEN;
	s_svc.state.geometry_generation = 1;
}

void
wf_set_create_xret(int xret)
{
	s_svc.create_xret = (xrt_result_t)xret;
}

void
wf_set_submit(int xret, uint32_t state, uint64_t generation)
{
	s_svc.submit_xret = (xrt_result_t)xret;
	s_svc.state.state = state;
	s_svc.state.geometry_generation = generation;
}

void
wf_set_output_size(uint32_t w, uint32_t h)
{
	s_svc.w = w;
	s_svc.h = h;
}

void
wf_set_locate_xret(int xret)
{
	s_svc.locate_xret = (xrt_result_t)xret;
}

uint32_t
wf_live_windows(void)
{
	uint32_t n = 0;
	for (size_t i = 0; i < ARRAY_SIZE(s_svc.alive); i++) {
		n += s_svc.alive[i] ? 1 : 0;
	}
	return n;
}

void
wf_on_next_create(void (*fn)(void *), void *ptr)
{
	s_svc.on_create = fn;
	s_svc.on_create_ptr = ptr;
}


/*
 *
 * The wire.
 *
 */

static bool
svc_alive(uint32_t id)
{
	return id < ARRAY_SIZE(s_svc.alive) && s_svc.alive[id];
}

xrt_result_t
ipc_call_weave_window_create(struct ipc_connection *ipc_c,
                             uint64_t hwnd,
                             const struct xrt_weave_window_geometry *geometry,
                             uint32_t *out_window_id)
{
	(void)ipc_c;
	trace("window_create hwnd=0x%x geometry=%u %d,%d %ux%u display=%d logical=%u", (unsigned)hwnd, geometry->valid,
	      geometry->origin_x, geometry->origin_y, geometry->client_w, geometry->client_h, geometry->display_id,
	      geometry->logical_valid);
	if (s_svc.on_create != NULL) {
		void (*fn)(void *) = s_svc.on_create;
		s_svc.on_create = NULL;
		fn(s_svc.on_create_ptr);
	}
	if (s_svc.create_xret != XRT_SUCCESS) {
		return s_svc.create_xret;
	}
	*out_window_id = ++s_svc.next_id;
	s_svc.alive[*out_window_id] = true;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_call_weave_window_destroy(struct ipc_connection *ipc_c, uint32_t window_id)
{
	(void)ipc_c;
	trace("window_destroy %u", window_id);
	if (!svc_alive(window_id)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	s_svc.alive[window_id] = false;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_call_weave_window_select(struct ipc_connection *ipc_c, uint32_t window_id)
{
	(void)ipc_c;
	trace("window_select %u", window_id);
	if (!svc_alive(window_id)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	s_svc.current = window_id;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_call_weave_window_submit_empty(struct ipc_connection *ipc_c,
                                   uint32_t window_id,
                                   struct xrt_weave_window_state *out_window_state)
{
	(void)ipc_c;
	trace("window_submit_empty %u", window_id);
	s_svc.current = window_id;
	out_window_state->state = XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY;
	out_window_state->geometry_generation = s_svc.state.geometry_generation;
	return s_svc.submit_xret;
}

//! One locate message, the session's or a window's. The mark says what it framed for.
static xrt_result_t
svc_locate(bool window_message,
           uint32_t window_id,
           const struct ipc_view_rig_info *rig,
           int64_t at_timestamp_ns,
           uint32_t view_count,
           struct ipc_info_locate_views_rig *out_info)
{
	if (!window_message) {
		trace("session_locate rig=%u t=%d views=%u render=%u", rig->rig_type, (int)at_timestamp_ns, view_count,
		      rig->render_view_count);
	} else {
		trace("window_locate %u rig=%u t=%d views=%u render=%u", window_id, rig->rig_type, (int)at_timestamp_ns,
		      view_count, rig->render_view_count);
	}
	if (window_message && !svc_alive(window_id)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	if (s_svc.locate_xret != XRT_SUCCESS) {
		return s_svc.locate_xret;
	}
	U_ZERO(out_info);
	out_info->raw.eye_count = 100 + window_id;
	return XRT_SUCCESS;
}


/*
 *
 * The bridges (ipc_client_compositor.c).
 *
 */

struct wf_xcn
{
	struct xrt_compositor_native base;
	struct ipc_client_weave_window ww;
	bool in_scope;
};

static struct wf_xcn *
wf_xcn(struct xrt_compositor *xc)
{
	return (struct wf_xcn *)xc;
}

#define ENSURE(XC)                                                                                                     \
	do {                                                                                                           \
		xrt_result_t ex = ipc_client_weave_window_ensure(NULL, &wf_xcn(XC)->ww);                               \
		if (ex != XRT_SUCCESS) {                                                                               \
			return ex;                                                                                     \
		}                                                                                                      \
	} while (0)

xrt_result_t
comp_ipc_client_compositor_weave_window_create(struct xrt_compositor *xc,
                                               uint64_t hwnd,
                                               const struct xrt_weave_window_geometry *geometry,
                                               uint32_t *out_window_id)
{
	(void)xc;
	return ipc_client_weave_window_create(NULL, hwnd, geometry, out_window_id);
}

xrt_result_t
comp_ipc_client_compositor_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id)
{
	return ipc_client_weave_window_destroy(NULL, &wf_xcn(xc)->ww, window_id);
}

xrt_result_t
comp_ipc_client_compositor_weave_window_locate_views(struct xrt_compositor *xc,
                                                     uint32_t window_id,
                                                     const struct ipc_view_rig_info *rig,
                                                     int64_t at_timestamp_ns,
                                                     uint32_t view_count,
                                                     struct ipc_info_locate_views_rig *out_info)
{
	(void)xc;
	return svc_locate(true, window_id, rig, at_timestamp_ns, view_count, out_info);
}

xrt_result_t
comp_ipc_client_compositor_locate_views_rig(struct xrt_compositor *xc,
                                            const struct ipc_view_rig_info *rig,
                                            int64_t at_timestamp_ns,
                                            uint32_t view_count,
                                            struct ipc_info_locate_views_rig *out_info)
{
	(void)xc;
	return svc_locate(false, 0, rig, at_timestamp_ns, view_count, out_info);
}

void
comp_ipc_client_compositor_weave_window_begin(struct xrt_compositor *xc, uint32_t window_id)
{
	if (wf_xcn(xc)->in_scope) {
		trace("NESTED SCOPE");
	}
	wf_xcn(xc)->in_scope = true;
	os_nanosleep(50 * 1000); // room for another thread to get in, if the lock let it
	ipc_client_weave_window_begin(&wf_xcn(xc)->ww, window_id);
}

void
comp_ipc_client_compositor_weave_window_end(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state)
{
	wf_xcn(xc)->in_scope = false;
	ipc_client_weave_window_end(&wf_xcn(xc)->ww, out_state);
}

void
comp_ipc_client_compositor_weave_window_last_state(struct xrt_compositor *xc, struct xrt_weave_window_state *out_state)
{
	*out_state = wf_xcn(xc)->ww.last;
}

xrt_result_t
comp_ipc_client_compositor_weave_window_submit_empty(struct xrt_compositor *xc)
{
	return ipc_client_weave_window_submit_empty(NULL, &wf_xcn(xc)->ww);
}

xrt_result_t
comp_ipc_client_compositor_weave_bind_window(struct xrt_compositor *xc, uint64_t hwnd)
{
	(void)xc;
	trace("bind 0x%x", (unsigned)hwnd);
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_set_window_geometry(struct xrt_compositor *xc,
                                                     int32_t origin_x,
                                                     int32_t origin_y,
                                                     uint32_t client_w,
                                                     uint32_t client_h,
                                                     int32_t display_id,
                                                     const struct xrt_weave_logical_origin *logical)
{
	ENSURE(xc);
	trace("geometry %d,%d %ux%u display=%d logical=%d", origin_x, origin_y, client_w, client_h, display_id,
	      logical->valid);
	return XRT_SUCCESS;
}

//! The three submit bridges: a message for the scope's window, or the pre-v27 one.
static xrt_result_t
submit(struct xrt_compositor *xc,
       const char *what,
       uint32_t rect_count,
       bool *out_have_output,
       uint32_t *out_width,
       uint32_t *out_height,
       uint64_t *out_fence_value)
{
	struct ipc_client_weave_window *ww = &wf_xcn(xc)->ww;
	if (ww->scope_id == 0) {
		trace("submit%s rects=%u", what, rect_count);
	} else {
		trace("window_submit%s %u rects=%u", what, ww->scope_id, rect_count);
		s_svc.current = ww->scope_id;
		ipc_client_weave_window_submitted(ww, s_svc.submit_xret, &s_svc.state);
	}
	if (s_svc.submit_xret == XRT_SUCCESS &&
	    (ww->scope_id == 0 || s_svc.state.state <= XRT_WEAVE_WINDOW_STATE_WOVEN)) {
		*out_have_output = true;
		*out_width = s_svc.w;
		*out_height = s_svc.h;
		*out_fence_value = 7;
	}
	return s_svc.submit_xret;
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
	return submit(xc, "", rect_count, out_have_output, out_width, out_height, out_fence_value);
}

#ifdef XRT_OS_LINUX_DESKTOP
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
                                               struct xrt_weave_woven_origin *out_origin)
{
	return submit(xc, "_dmabuf", rect_count, out_have_output, out_width, out_height, out_fence_value);
}

xrt_result_t
comp_ipc_client_compositor_weave_get_output_dmabuf(struct xrt_compositor *xc,
                                                   bool *out_have_output,
                                                   struct xrt_weave_dmabuf_output_desc *out_desc)
{
	ENSURE(xc);
	trace("get_output_dmabuf");
	*out_have_output = false;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_dmabuf(struct xrt_compositor *xc,
                                                      const struct xrt_weave_dmabuf_desc *desc,
                                                      const struct xrt_weave_cursor_sprite_texture *info)
{
	ENSURE(xc);
	trace("cursor_sprite_dmabuf");
	return XRT_SUCCESS;
}
#endif

xrt_result_t
comp_ipc_client_compositor_weave_get_segments(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics)
{
	ENSURE(xc);
	trace("get_segments");
	U_ZERO(out_metrics);
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req)
{
	(void)req;
	ENSURE(xc);
	trace("cursor_request");
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_present_feedback(struct xrt_compositor *xc,
                                                  const struct xrt_weave_present_feedback *feedback)
{
	(void)feedback;
	ENSURE(xc);
	trace("present_feedback");
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_cursor_sprite_texture(struct xrt_compositor *xc,
                                                       xrt_graphics_buffer_handle_t handle,
                                                       const struct xrt_weave_cursor_sprite_texture *info)
{
	(void)handle;
	(void)info;
	ENSURE(xc);
	trace("cursor_sprite_texture");
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state)
{
	ENSURE(xc);
	trace("cursor_state");
	U_ZERO(out_state);
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                                         uint32_t rect_count,
                                                         const struct xrt_rect *screen_rects)
{
	ENSURE(xc);
	trace("screen_flat_regions %u%s", rect_count, screen_rects == NULL ? " (none)" : "");
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_get_output(struct xrt_compositor *xc,
                                            bool *out_have_output,
                                            uint32_t *out_width,
                                            uint32_t *out_height,
                                            xrt_graphics_buffer_handle_t *out_handle)
{
	ENSURE(xc);
	trace("get_output");
	*out_have_output = true;
	*out_width = s_svc.w;
	*out_height = s_svc.h;
	// A number that says whose output it is; nothing dereferences or closes it.
	*out_handle = (xrt_graphics_buffer_handle_t)(intptr_t)(0x1000 + wf_xcn(xc)->ww.scope_id);
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_get_fence(struct xrt_compositor *xc,
                                           bool *out_have_fence,
                                           xrt_graphics_sync_handle_t *out_handle)
{
	ENSURE(xc);
	trace("get_fence");
#ifdef XRT_OS_WINDOWS
	*out_have_fence = true;
	*out_handle = (xrt_graphics_sync_handle_t)(intptr_t)(0x2000 + wf_xcn(xc)->ww.scope_id);
#else
	(void)out_handle;
	*out_have_fence = false;
#endif
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_get_input_fence(struct xrt_compositor *xc,
                                                 bool *out_have_fence,
                                                 xrt_graphics_sync_handle_t *out_handle)
{
	(void)xc;
	(void)out_handle;
	trace("get_input_fence");
	*out_have_fence = false;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_snap_window_rect(struct xrt_compositor *xc,
                                                  int32_t origin_x,
                                                  int32_t origin_y,
                                                  int32_t target_x,
                                                  int32_t target_y,
                                                  bool *out_snapped,
                                                  int32_t *out_x,
                                                  int32_t *out_y)
{
	ENSURE(xc);
	trace("snap_rect %d,%d -> %d,%d", origin_x, origin_y, target_x, target_y);
	*out_snapped = true;
	*out_x = target_x + 1;
	*out_y = target_y;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_weave_snap_window_grid(struct xrt_compositor *xc,
                                                  const struct u_snap_grid *grid,
                                                  int8_t *out_points,
                                                  bool *out_declined)
{
	(void)grid;
	(void)out_points;
	ENSURE(xc);
	trace("snap_grid");
	*out_declined = true;
	return XRT_SUCCESS;
}

xrt_result_t
comp_ipc_client_compositor_lift_weave_rects(struct xrt_compositor *xc,
                                            uint32_t count,
                                            const struct xrt_lift_weave_rect *rects)
{
	(void)rects;
	ENSURE(xc);
	trace("lift_rects %u", count);
	return XRT_SUCCESS;
}

// Reached only by calls these tests do not make.
XrResult
oxr_lift_view_control_from_xr(struct oxr_logger *log, const XrLiftViewControlDXR *v, struct xrt_lift_view_control *out)
{
	(void)log;
	(void)v;
	(void)out;
	return XR_SUCCESS;
}

bool
oxr_lift_rig_from_chain(const void *direct, const void *options, struct xrt_lift_rig *out)
{
	(void)direct;
	(void)options;
	(void)out;
	return false;
}

xrt_result_t
ipc_client_connection_export(enum u_logging_level log_level, xrt_ipc_handle_t *out_handle)
{
	(void)log_level;
	(void)out_handle;
	return XRT_ERROR_IPC_FAILURE;
}


/*
 *
 * Sessions.
 *
 */

struct wf_session
{
	struct oxr_session sess; // first: the XrSession is this pointer
	struct oxr_system sys;
	struct oxr_instance inst;
	struct wf_xcn xcn;
	struct xrt_system_devices xsysd;
	struct xrt_device head;
	struct xrt_hmd_parts hmd;
	int xsysc_dummy;
};

static XrResult
session_destroy_cb(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	(void)log;
	struct oxr_session *sess = (struct oxr_session *)hb;
	oxr_weave_window_session_fini(sess); // as oxr_session.c does, after the children
	trace("session_gone");
	free((struct wf_session *)sess);
	return XR_SUCCESS;
}

XrSession
wf_session_create(bool ipc, bool weave_enabled)
{
	struct wf_session *w = U_TYPED_CALLOC(struct wf_session);
	w->inst.extensions.DXR_weave = weave_enabled;
	w->sys.inst = &w->inst;
	w->sys.xsysc = (struct xrt_system_compositor *)&w->xsysc_dummy; // only "is there one"

	struct oxr_logger log;
	oxr_log_init(&log, "wf_session_create");
	oxr_handle_init(&log, &w->sess.handle, OXR_XR_DEBUG_SESSION, session_destroy_cb, NULL);
	w->head.hmd = &w->hmd;
	w->xsysd.static_roles.head = &w->head;
	w->sys.xsysd = &w->xsysd;
	w->sess.sys = &w->sys;
	w->sess.xcn = &w->xcn.base;
	w->sess.is_gl_native_compositor = !ipc;
	XrSession session = (XrSession)(uintptr_t)&w->sess;
	wf_set_modes(session, 2);
	wf_set_active_mode(session, 1);
	return session;
}

void
wf_set_modes(XrSession session, uint32_t views_3d)
{
	struct xrt_device *head = &((struct wf_session *)(uintptr_t)session)->head;
	head->rendering_modes[0].view_count = 1;
	head->rendering_modes[1].view_count = views_3d;
	head->rendering_modes[1].hardware_display_3d = views_3d > 0;
	head->rendering_mode_count = views_3d > 0 ? 2 : 1;
	head->hmd->active_rendering_mode_index = 0;
}

void
wf_set_active_mode(XrSession session, uint32_t index)
{
	((struct wf_session *)(uintptr_t)session)->hmd.active_rendering_mode_index = index;
}

void
wf_set_table_3d_views(XrSession session, uint32_t views)
{
	struct oxr_session *sess = (struct oxr_session *)(uintptr_t)session;
	sess->eff_table.valid = views > 0;
	sess->eff_table.slot[1].view_count = views;
}

void
wf_session_destroy(XrSession session)
{
	struct oxr_logger log;
	oxr_log_init(&log, "wf_session_destroy");
	oxr_handle_destroy(&log, &((struct oxr_session *)(uintptr_t)session)->handle);
}

//! oxr_session.c's, reduced to its question to the service.
XrResult
oxr_session_locate_views(struct oxr_logger *log,
                         struct oxr_session *sess,
                         const XrViewLocateInfo *viewLocateInfo,
                         uint32_t weave_window_id,
                         XrViewState *viewState,
                         uint32_t viewCapacityInput,
                         uint32_t *viewCountOutput,
                         XrView *views)
{
	(void)viewState;
	(void)views;
	const struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	struct ipc_view_rig_info rig = {
	    .rig_type = IPC_VIEW_RIG_DISPLAY,
	    .render_view_count = head->rendering_modes[head->hmd->active_rendering_mode_index].view_count,
	};
	struct ipc_info_locate_views_rig reply = {0};
	xrt_result_t xret = oxr_weave_window_locate_rig(sess, weave_window_id, &rig, viewLocateInfo->displayTime,
	                                                viewCapacityInput, &reply);
	OXR_CHECK_XRET_MSG(log, sess, xret, "refused: %i", (int)xret);
	*viewCountOutput = reply.raw.eye_count;
	return XR_SUCCESS;
}

XrResult
wf_locate(XrSession session, const void *next, uint32_t *out_views)
{
	struct oxr_logger log;
	oxr_log_init(&log, "wf_locate");
	XrViewLocateInfo info = {.type = XR_TYPE_VIEW_LOCATE_INFO, .next = next, .displayTime = 7};
	XrViewState state = {.type = XR_TYPE_VIEW_STATE};
	XrView views[2] = {{.type = XR_TYPE_VIEW}, {.type = XR_TYPE_VIEW}};
	*out_views = 0;
	return oxr_weave_window_locate_views(&log, (struct oxr_session *)(uintptr_t)session, &info, &state, 2,
	                                     out_views, views);
}

bool
wf_session_lost(XrSession session)
{
	return ((struct oxr_session *)(uintptr_t)session)->has_lost;
}

bool
wf_ignore_mode_request(XrSession session)
{
	return oxr_weave_window_ignore_mode_request((struct oxr_session *)(uintptr_t)session, "test");
}

XrResult
wf_window_id_from_chain(XrSession session, const void *next, uint32_t *out_id)
{
	struct oxr_logger log;
	oxr_log_init(&log, "wf_window_id_from_chain");
	return oxr_weave_window_id_from_chain(&log, (struct oxr_session *)(uintptr_t)session, next, out_id);
}
