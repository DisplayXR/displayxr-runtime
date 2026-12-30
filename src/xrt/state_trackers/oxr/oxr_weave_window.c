// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27: window objects (see the header).
 * @ingroup oxr_api
 */

#include "oxr_weave_window.h"

#include "util/u_logging.h"
#include "util/u_misc.h"
#include "util/u_rendering_modes.h"
#include "util/u_trace_marker.h"

#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_results.h"

#include "oxr_api_funcs.h"
#include "oxr_api_verify.h"
#include "oxr_chain.h"
#include "oxr_handle.h"
#include "oxr_logger.h"
#include "oxr_xret.h"

#include "shared/ipc_protocol.h" // the rig locate's wire structs, as in oxr_session.c

#include <assert.h>
#include <pthread.h>
#include <stdlib.h>

#ifdef OXR_HAVE_DXR_weave

static_assert(XR_WEAVE_MAX_WINDOWS_DXR == XRT_WEAVE_MAX_WINDOWS, "weave window bound mismatch");

// Forward decls of the IPC bridges (ipc_client_compositor.c), as in oxr_weave.c.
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
xrt_result_t
comp_ipc_client_compositor_weave_snap_window_rect(struct xrt_compositor *xc,
                                                  int32_t origin_x,
                                                  int32_t origin_y,
                                                  int32_t target_x,
                                                  int32_t target_y,
                                                  bool *out_snapped,
                                                  int32_t *out_x,
                                                  int32_t *out_y);
xrt_result_t
comp_ipc_client_compositor_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                                         uint32_t rect_count,
                                                         const struct xrt_rect *screen_rects);
xrt_result_t
comp_ipc_client_compositor_locate_views_rig(struct xrt_compositor *xc,
                                            const struct ipc_view_rig_info *rig,
                                            int64_t at_timestamp_ns,
                                            uint32_t view_count,
                                            struct ipc_info_locate_views_rig *out_info);
xrt_result_t
comp_ipc_client_compositor_weave_window_locate_views(struct xrt_compositor *xc,
                                                     uint32_t window_id,
                                                     const struct ipc_view_rig_info *rig,
                                                     int64_t at_timestamp_ns,
                                                     uint32_t view_count,
                                                     struct ipc_info_locate_views_rig *out_info);

//! What a session with window objects carries.
struct oxr_weave_windows
{
	//! Held for a whole call about a window, so its messages stay together on
	//! the connection. Never taken by a session without window objects.
	struct os_mutex mutex;
	uint32_t live_count;
	bool mode_request_logged;
};

//! Every live window of the process, so a handle is looked up and never followed.
static pthread_mutex_t s_table_lock = PTHREAD_MUTEX_INITIALIZER;
static struct oxr_weave_window_dxr *s_table;
static uint64_t s_last_key;


/*
 *
 * Table.
 *
 */

static void
table_add(struct oxr_weave_window_dxr *win)
{
	pthread_mutex_lock(&s_table_lock);
	win->key = ++s_last_key;
	win->next = s_table;
	s_table = win;
	pthread_mutex_unlock(&s_table_lock);
}

static void
table_remove(struct oxr_weave_window_dxr *win)
{
	pthread_mutex_lock(&s_table_lock);
	for (struct oxr_weave_window_dxr **p = &s_table; *p != NULL; p = &(*p)->next) {
		if (*p == win) {
			*p = win->next;
			break;
		}
	}
	pthread_mutex_unlock(&s_table_lock);
}

//! NULL for a value that is not a live window.
static struct oxr_weave_window_dxr *
table_find(XrWeaveWindowDXR window)
{
	const uint64_t key = (uint64_t)(uintptr_t)window;
	struct oxr_weave_window_dxr *found = NULL;
	pthread_mutex_lock(&s_table_lock);
	for (struct oxr_weave_window_dxr *w = s_table; w != NULL && key != 0; w = w->next) {
		if (w->key == key) {
			found = w;
			break;
		}
	}
	pthread_mutex_unlock(&s_table_lock);
	return found;
}


/*
 *
 * Session kind.
 *
 */

static enum oxr_weave_session_kind
session_kind(struct oxr_session *sess)
{
	return (enum oxr_weave_session_kind)sess->weave_kind;
}

XrResult
oxr_weave_check_implicit(struct oxr_logger *log, struct oxr_session *sess)
{
	if (session_kind(sess) == OXR_WEAVE_SESSION_WINDOWS) {
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
		                 "this session weaves XrWeaveWindowDXR objects, so the call has to name one "
		                 "(XrWeaveWindowSelectDXR, or the call's xrWeaveWindow* form)");
	}
	return XR_SUCCESS;
}

void
oxr_weave_latch_implicit(struct oxr_session *sess)
{
	if (session_kind(sess) == OXR_WEAVE_SESSION_UNDECIDED) {
		(void)xrt_atomic_s32_cmpxchg(&sess->weave_kind, OXR_WEAVE_SESSION_UNDECIDED,
		                             OXR_WEAVE_SESSION_IMPLICIT);
	}
}

bool
oxr_weave_window_ignore_mode_request(struct oxr_session *sess, const char *function)
{
	if (session_kind(sess) != OXR_WEAVE_SESSION_WINDOWS) {
		return false;
	}
	if (!sess->weave_windows->mode_request_logged) {
		sess->weave_windows->mode_request_logged = true;
		U_LOG_W(
		    "%s: ignored. This session weaves several windows, and the 3D areas they declare are its only "
		    "say over the panel (XR_DXR_weave v27). Logged once.",
		    function);
	}
	return true;
}

void
oxr_weave_window_session_fini(struct oxr_session *sess)
{
	struct oxr_weave_windows *ww = sess->weave_windows;
	sess->weave_windows = NULL;
	if (ww != NULL) {
		os_mutex_destroy(&ww->mutex);
		free(ww);
	}
}


/*
 *
 * Select and scope.
 *
 */

//! The live window of @p sess that a select chained in @p next names; NULL = no select.
static XrResult
select_from_chain(struct oxr_logger *log,
                  struct oxr_session *sess,
                  const void *next,
                  struct oxr_weave_window_dxr **out_win)
{
	*out_win = NULL;
	const XrWeaveWindowSelectDXR *sel =
	    OXR_GET_INPUT_FROM_CHAIN(next, XR_TYPE_WEAVE_WINDOW_SELECT_DXR, XrWeaveWindowSelectDXR);
	if (sel == NULL) {
		return XR_SUCCESS;
	}
	struct oxr_weave_window_dxr *win = table_find(sel->window);
	if (win != NULL && win->sess == sess) {
		*out_win = win;
		return XR_SUCCESS;
	}
	if (session_kind(sess) != OXR_WEAVE_SESSION_WINDOWS) {
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
		                 "XrWeaveWindowSelectDXR on a session without XrWeaveWindowDXR objects");
	}
	return oxr_error(log, XR_ERROR_HANDLE_INVALID,
	                 "XrWeaveWindowSelectDXR::window is destroyed or belongs to another session");
}

XrResult
oxr_weave_window_id_from_chain(struct oxr_logger *log, struct oxr_session *sess, const void *next, uint32_t *out_id)
{
	*out_id = 0;
	if (!sess->sys->inst->extensions.DXR_weave) {
		return XR_SUCCESS; // an unknown struct to this instance: skipped
	}
	struct oxr_weave_window_dxr *win = NULL;
	XrResult res = select_from_chain(log, sess, next, &win);
	if (win != NULL) {
		*out_id = win->id;
	}
	return res;
}

XrResult
oxr_weave_window_locate_views(struct oxr_logger *log,
                              struct oxr_session *sess,
                              const XrViewLocateInfo *viewLocateInfo,
                              XrViewState *viewState,
                              uint32_t viewCapacityInput,
                              uint32_t *viewCountOutput,
                              XrView *views)
{
	uint32_t id = 0;
	XrResult res = oxr_weave_window_id_from_chain(log, sess, viewLocateInfo->next, &id);
	if (res != XR_SUCCESS) {
		return res;
	}
	return oxr_session_locate_views(log, sess, viewLocateInfo, id, viewState, viewCapacityInput, viewCountOutput,
	                                views);
}

uint32_t
oxr_weave_window_view_count(struct oxr_session *sess, uint32_t active_view_count)
{
	// The table of the session's oldest weaving window knows a screen the head does
	// not. A flat slot 1 there is that screen's; another window may be on a 3D one.
	if (sess->eff_table.valid && sess->eff_table.slot[U_RENDERING_MODE_3D].view_count > 1) {
		return sess->eff_table.slot[U_RENDERING_MODE_3D].view_count;
	}
	const struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	const uint32_t n =
	    head != NULL ? u_rendering_modes_3d_view_count(head->rendering_modes, head->rendering_mode_count) : 0;
	return n > 0 ? n : active_view_count;
}

xrt_result_t
oxr_weave_window_locate_rig(struct oxr_session *sess,
                            uint32_t weave_window_id,
                            const struct ipc_view_rig_info *rig,
                            int64_t at_timestamp_ns,
                            uint32_t view_count,
                            struct ipc_info_locate_views_rig *out_info)
{
	if (weave_window_id == 0) {
		return comp_ipc_client_compositor_locate_views_rig(&sess->xcn->base, rig, at_timestamp_ns, view_count,
		                                                   out_info);
	}
	struct ipc_view_rig_info window_rig = *rig;
	window_rig.render_view_count = oxr_weave_window_view_count(sess, rig->render_view_count);
	return comp_ipc_client_compositor_weave_window_locate_views(&sess->xcn->base, weave_window_id, &window_rig,
	                                                            at_timestamp_ns, view_count, out_info);
}

static void
scope_begin(struct oxr_weave_window_dxr *win, struct oxr_weave_scope *out_scope)
{
	os_mutex_lock(&win->sess->weave_windows->mutex);
	comp_ipc_client_compositor_weave_window_begin(&win->sess->xcn->base, win->id);
	out_scope->sess = win->sess;
	out_scope->win = win;
}

XrResult
oxr_weave_scope_enter(struct oxr_logger *log,
                      struct oxr_session *sess,
                      const void *next,
                      struct oxr_weave_scope *out_scope)
{
	out_scope->sess = sess;
	out_scope->win = NULL;

	struct oxr_weave_window_dxr *win = NULL;
	XrResult res = select_from_chain(log, sess, next, &win);
	if (res != XR_SUCCESS) {
		return res;
	}
	if (win == NULL) {
		return oxr_weave_check_implicit(log, sess);
	}
	scope_begin(win, out_scope);
	return XR_SUCCESS;
}

void
oxr_weave_scope_leave(struct oxr_weave_scope *scope)
{
	if (scope->win == NULL) {
		return;
	}
	comp_ipc_client_compositor_weave_window_end(&scope->sess->xcn->base, NULL);
	os_mutex_unlock(&scope->sess->weave_windows->mutex);
	scope->win = NULL;
}


/*
 *
 * Geometry.
 *
 */

XrResult
oxr_weave_geometry_from_chain(struct oxr_logger *log, const void *info, struct xrt_weave_window_geometry *out)
{
	U_ZERO(out);

	// Spec v7 (#1036): explicit client-area geometry on the panel. Optional on
	// Windows / macOS (the runtime can read it off the window handle there),
	// required on Android. Forwarded to the DP's per-window phase slot.
	const XrWeaveWindowGeometryDXR *geom =
	    OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR, XrWeaveWindowGeometryDXR);
	// Spec v12 (browser-pvt#180): the caller's own logical origin + scale,
	// latched verbatim with this bind's device geometry and echoed per woven
	// output (XrWeaveOutputOriginDXR). Meaningless without the geometry it
	// describes.
	const XrWeaveWindowLogicalOriginDXR *lgeom =
	    OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_WEAVE_WINDOW_LOGICAL_ORIGIN_DXR, XrWeaveWindowLogicalOriginDXR);
	if (lgeom != NULL) {
		if (geom == NULL) {
			return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrWeaveWindowLogicalOriginDXR requires a chained XrWeaveWindowGeometryDXR");
		}
		// (scale > 0) is false for NaN; the upper bound rejects +inf.
		if (!(lgeom->scale > 0.0f) || lgeom->scale > 64.0f) {
			return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrWeaveWindowLogicalOriginDXR::scale (%f) must be finite and in (0, 64]",
			                 (double)lgeom->scale);
		}
		out->logical_valid = 1;
		out->logical_x = lgeom->logicalOrigin.x;
		out->logical_y = lgeom->logicalOrigin.y;
		out->logical_scale = lgeom->scale;
	}
	if (geom != NULL) {
		if (geom->clientSize.width <= 0 || geom->clientSize.height <= 0) {
			return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrWeaveWindowGeometryDXR::clientSize (%dx%d) must be positive",
			                 geom->clientSize.width, geom->clientSize.height);
		}
		out->valid = 1;
		out->origin_x = geom->windowOriginOnScreen.x;
		out->origin_y = geom->windowOriginOnScreen.y;
		out->client_w = (uint32_t)geom->clientSize.width;
		out->client_h = (uint32_t)geom->clientSize.height;
		out->display_id = geom->displayId;
	}
	return XR_SUCCESS;
}


/*
 *
 * Create and destroy.
 *
 */

static XrResult
weave_window_destroy_cb(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	(void)log;
	struct oxr_weave_window_dxr *win = (struct oxr_weave_window_dxr *)hb;
	struct oxr_session *sess = win->sess;

	if (win->key != 0) { // 0 = the create failed before there was anything to undo
		table_remove(win);
		os_mutex_lock(&sess->weave_windows->mutex);
		// Best effort: after a lost connection the service has already dropped it.
		(void)comp_ipc_client_compositor_weave_window_destroy(&sess->xcn->base, win->id);
		sess->weave_windows->live_count--;
		os_mutex_unlock(&sess->weave_windows->mutex);
	}
	free(win);
	return XR_SUCCESS;
}

//! With the session's window lock held.
static XrResult
create_locked(struct oxr_logger *log,
              struct oxr_session *sess,
              const XrWeaveWindowCreateInfoDXR *info,
              const struct xrt_weave_window_geometry *geometry,
              struct oxr_weave_window_dxr *win)
{
	struct oxr_weave_windows *ww = sess->weave_windows;
	if (ww->live_count >= XR_WEAVE_MAX_WINDOWS_DXR) {
		return oxr_error(log, XR_ERROR_LIMIT_REACHED, "the session has XR_WEAVE_MAX_WINDOWS_DXR (%u) windows",
		                 (uint32_t)XR_WEAVE_MAX_WINDOWS_DXR);
	}

	xrt_result_t xret = comp_ipc_client_compositor_weave_window_create(
	    &sess->xcn->base, (uint64_t)(uintptr_t)info->windowHandle, geometry, &win->id);
	if (xret == XRT_ERROR_FEATURE_NOT_SUPPORTED) {
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "this runtime's service weaves one window per session here");
	}
	if (xret == XRT_ERROR_WEAVE_WINDOW_LIMIT) {
		return oxr_error(log, XR_ERROR_LIMIT_REACHED, "the service has no room for another window");
	}
	OXR_CHECK_XRET_MSG(log, sess, xret, "xrCreateWeaveWindowDXR: create failed (xrt_result=%d)", (int)xret);

	// Another thread may have used the implicit window meanwhile: it keeps the session.
	const int32_t was =
	    xrt_atomic_s32_cmpxchg(&sess->weave_kind, OXR_WEAVE_SESSION_UNDECIDED, OXR_WEAVE_SESSION_WINDOWS);
	if (was == OXR_WEAVE_SESSION_IMPLICIT) {
		(void)comp_ipc_client_compositor_weave_window_destroy(&sess->xcn->base, win->id);
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE, "the session already weaves its implicit window");
	}

	win->window_handle = info->windowHandle;
	ww->live_count++;
	table_add(win);
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrCreateWeaveWindowDXR(XrSession session, const XrWeaveWindowCreateInfoDXR *createInfo, XrWeaveWindowDXR *window)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrCreateWeaveWindowDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_weave);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, createInfo, XR_TYPE_WEAVE_WINDOW_CREATE_INFO_DXR);
	OXR_VERIFY_ARG_NOT_NULL(&log, window);

	if (!oxr_weave_session_is_ipc(sess)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "the weave service is only available on the out-of-process (service) path");
	}
	if (session_kind(sess) == OXR_WEAVE_SESSION_IMPLICIT) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "the session already weaves its implicit window");
	}
	struct xrt_weave_window_geometry geometry;
	XrResult res = oxr_weave_geometry_from_chain(&log, createInfo, &geometry);
	if (res != XR_SUCCESS) {
		return res;
	}

	// The session's bookkeeping, on its first create. The table lock serialises
	// two threads that both come first.
	pthread_mutex_lock(&s_table_lock);
	if (sess->weave_windows == NULL) {
		struct oxr_weave_windows *ww = U_TYPED_CALLOC(struct oxr_weave_windows);
		if (ww != NULL && os_mutex_init(&ww->mutex) != 0) {
			free(ww);
			ww = NULL;
		}
		sess->weave_windows = ww;
	}
	struct oxr_weave_windows *ww = sess->weave_windows;
	pthread_mutex_unlock(&s_table_lock);
	if (ww == NULL) {
		return oxr_error(&log, XR_ERROR_OUT_OF_MEMORY, "no memory for the window list");
	}

	struct oxr_weave_window_dxr *win = NULL;
	OXR_ALLOCATE_HANDLE_OR_RETURN(&log, win, OXR_XR_DEBUG_WEAVEWINDOW, weave_window_destroy_cb, &sess->handle);
	win->sess = sess;

	os_mutex_lock(&ww->mutex);
	res = create_locked(&log, sess, createInfo, &geometry, win);
	os_mutex_unlock(&ww->mutex);
	if (res != XR_SUCCESS) {
		(void)oxr_handle_destroy(&log, &win->handle);
		return res;
	}

	*window = (XrWeaveWindowDXR)(uintptr_t)win->key;
	return XR_SUCCESS;
}

//! Verify a window handle passed on its own (no session to verify first).
#define VERIFY_WINDOW_AND_INIT_LOG(LOG, HANDLE, WIN, NAME)                                                             \
	do {                                                                                                           \
		oxr_log_init(LOG, NAME);                                                                               \
		WIN = table_find(HANDLE);                                                                              \
		if (WIN == NULL) {                                                                                     \
			return oxr_error(LOG, XR_ERROR_HANDLE_INVALID, "(window) is not a live XrWeaveWindowDXR");     \
		}                                                                                                      \
		oxr_log_set_instance(LOG, WIN->sess->sys->inst);                                                       \
	} while (0)

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrDestroyWeaveWindowDXR(XrWeaveWindowDXR window)
{
	OXR_TRACE_MARKER();

	struct oxr_weave_window_dxr *win = NULL;
	struct oxr_logger log;
	VERIFY_WINDOW_AND_INIT_LOG(&log, window, win, "xrDestroyWeaveWindowDXR");

	return oxr_handle_destroy(&log, &win->handle);
}


/*
 *
 * The per-window forms of two session calls.
 *
 */

static XrResult
snap_rect_scoped(struct oxr_logger *log,
                 struct oxr_session *sess,
                 const XrRect2Di *originRect,
                 const XrRect2Di *targetRect,
                 XrRect2Di *snappedRect)
{
	bool snapped = false;
	int32_t sx = targetRect->offset.x, sy = targetRect->offset.y;
	xrt_result_t xret = comp_ipc_client_compositor_weave_snap_window_rect(
	    &sess->xcn->base, originRect->offset.x, originRect->offset.y, targetRect->offset.x, targetRect->offset.y,
	    &snapped, &sx, &sy);
	OXR_CHECK_XRET_MSG(log, sess, xret, "xrWeaveWindowSnapRectDXR: snap failed (xrt_result=%d)", (int)xret);

	// Only the top-left is phase-snapped; the size passes through unchanged.
	snappedRect->offset.x = sx;
	snappedRect->offset.y = sy;
	snappedRect->extent = targetRect->extent;
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveWindowSnapRectDXR(XrWeaveWindowDXR window,
                             const XrRect2Di *originRect,
                             const XrRect2Di *targetRect,
                             XrRect2Di *snappedRect)
{
	OXR_TRACE_MARKER();

	struct oxr_weave_window_dxr *win = NULL;
	struct oxr_logger log;
	VERIFY_WINDOW_AND_INIT_LOG(&log, window, win, "xrWeaveWindowSnapRectDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, win->sess);
	OXR_VERIFY_ARG_NOT_NULL(&log, originRect);
	OXR_VERIFY_ARG_NOT_NULL(&log, targetRect);
	OXR_VERIFY_ARG_NOT_NULL(&log, snappedRect);

	struct oxr_weave_scope scope;
	scope_begin(win, &scope);
	XrResult res = snap_rect_scoped(&log, win->sess, originRect, targetRect, snappedRect);
	oxr_weave_scope_leave(&scope);
	return res;
}

static XrResult
set_flat_regions_scoped(struct oxr_logger *log, struct oxr_session *sess, uint32_t count, const XrRect2Di *screenRects)
{
	struct xrt_rect rects[XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR];
	for (uint32_t i = 0; i < count; i++) {
		rects[i].offset.w = screenRects[i].offset.x; // xrt_offset names its fields w/h
		rects[i].offset.h = screenRects[i].offset.y;
		rects[i].extent.w = (int)screenRects[i].extent.width;
		rects[i].extent.h = (int)screenRects[i].extent.height;
	}
	xrt_result_t xret =
	    comp_ipc_client_compositor_weave_set_screen_flat_regions(&sess->xcn->base, count, count > 0 ? rects : NULL);
	OXR_CHECK_XRET_MSG(log, sess, xret, "xrWeaveWindowSetScreenFlatRegionsDXR: latch failed (xrt_result=%d)",
	                   (int)xret);
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWeaveWindowSetScreenFlatRegionsDXR(XrWeaveWindowDXR window, uint32_t rectCount, const XrRect2Di *screenRects)
{
	OXR_TRACE_MARKER();

	struct oxr_weave_window_dxr *win = NULL;
	struct oxr_logger log;
	VERIFY_WINDOW_AND_INIT_LOG(&log, window, win, "xrWeaveWindowSetScreenFlatRegionsDXR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, win->sess);
	if (rectCount > XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "rectCount (%u) must be 0..XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR (%u)", rectCount,
		                 (uint32_t)XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR);
	}
	if (rectCount > 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, screenRects);
	}

	struct oxr_weave_scope scope;
	scope_begin(win, &scope);
	XrResult res = set_flat_regions_scoped(&log, win->sess, rectCount, screenRects);
	oxr_weave_scope_leave(&scope);
	return res;
}

#endif // OXR_HAVE_DXR_weave
