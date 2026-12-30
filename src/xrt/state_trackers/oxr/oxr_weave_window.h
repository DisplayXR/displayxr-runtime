// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067): the window objects of a session that
 *         weaves several windows. Lifetime, lookup and the bracket that points
 *         the weave bridges at one window; the calls themselves are oxr_weave.c.
 *
 * A session weaves EITHER its one implicit window (everything before v27) OR
 * window objects. The first call that succeeds as one kind decides, for the
 * session's life. The implicit path takes no lock, allocates nothing and sends
 * nothing new.
 *
 * An XrWeaveWindowDXR is a number that is never reused in the process, not a
 * pointer, so a destroyed window's handle is recognised instead of dereferenced.
 *
 * @ingroup oxr_main
 */

#pragma once

#include "oxr_objects.h"

#include <openxr/XR_DXR_weave.h>

#ifdef OXR_HAVE_DXR_weave

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * One window object.
 *
 * Parent type/handle is @ref oxr_session
 *
 * @obj{XrWeaveWindowDXR}
 * @extends oxr_handle_base
 */
struct oxr_weave_window_dxr
{
	struct oxr_handle_base handle;
	struct oxr_session *sess;
	uint32_t id;                     //!< the service's id, never 0
	void *window_handle;             //!< what it was created with; never re-bound
	struct oxr_weave_handed_out out; //!< what the caller holds of this window's output

	uint64_t key;                      //!< the value of the app's handle
	struct oxr_weave_window_dxr *next; //!< in the process's table
};

//! The window a weave call is about: @c win NULL = the implicit window.
struct oxr_weave_scope
{
	struct oxr_session *sess;
	struct oxr_weave_window_dxr *win;
};

/*!
 * Find the window @p next selects, check it, and point the session's weave
 * bridges at it until @ref oxr_weave_scope_leave. Without a select the scope is
 * the implicit window's and nothing is locked or changed.
 */
XrResult
oxr_weave_scope_enter(struct oxr_logger *log,
                      struct oxr_session *sess,
                      const void *next,
                      struct oxr_weave_scope *out_scope);

void
oxr_weave_scope_leave(struct oxr_weave_scope *scope);

//! XR_ERROR_VALIDATION_FAILURE for a session-level weave call on a session with window objects.
XrResult
oxr_weave_check_implicit(struct oxr_logger *log, struct oxr_session *sess);

//! A call for the implicit window succeeded: the session weaves that one from now on.
void
oxr_weave_latch_implicit(struct oxr_session *sess);

/*!
 * Read the geometry (v7) and logical origin (v12) chained on a bind or a create.
 * @p out is zeroed (valid 0) when none is chained.
 */
XrResult
oxr_weave_geometry_from_chain(struct oxr_logger *log, const void *info, struct xrt_weave_window_geometry *out);

/*!
 * IPC sessions hold a native-compositor handle (the IPC client compositor) but
 * none of the in-process native-compositor flags are set. Mirrors oxr_capture.c.
 */
static inline bool
oxr_weave_session_is_ipc(const struct oxr_session *sess)
{
	if (sess == NULL || sess->xcn == NULL || sess->sys == NULL || sess->sys->xsysc == NULL) {
		return false;
	}
	bool inprocess = sess->is_d3d11_native_compositor || sess->is_d3d12_native_compositor ||
	                 sess->is_metal_native_compositor || sess->is_gl_native_compositor ||
	                 sess->is_vk_native_compositor;
	return !inprocess;
}

#ifdef __cplusplus
}
#endif

#endif // OXR_HAVE_DXR_weave
