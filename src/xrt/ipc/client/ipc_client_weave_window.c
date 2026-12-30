// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27: which weave window this connection's weave calls
 *         are about (see the header).
 * @ingroup ipc_client
 */

#include "client/ipc_client_weave_window.h"

#include "util/u_misc.h"

#include "ipc_client_generated.h"

xrt_result_t
ipc_client_weave_window_create(struct ipc_connection *ipc_c,
                               uint64_t hwnd,
                               const struct xrt_weave_window_geometry *geometry,
                               uint32_t *out_window_id)
{
	*out_window_id = 0;

	uint32_t id = 0;
	xrt_result_t xret = ipc_call_weave_window_create(ipc_c, hwnd, geometry, &id);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	if (id == 0) {
		return XRT_ERROR_WEAVE_REFUSED; // 0 names the implicit window: never a valid answer
	}
	*out_window_id = id;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_client_weave_window_destroy(struct ipc_connection *ipc_c, struct ipc_client_weave_window *ww, uint32_t window_id)
{
	if (ww->selected_id == window_id) {
		ww->selected_id = 0;
	}
	return ipc_call_weave_window_destroy(ipc_c, window_id);
}

void
ipc_client_weave_window_begin(struct ipc_client_weave_window *ww, uint32_t window_id)
{
	ww->scope_id = window_id;
	U_ZERO(&ww->last);
}

void
ipc_client_weave_window_end(struct ipc_client_weave_window *ww, struct xrt_weave_window_state *out_state)
{
	if (out_state != NULL) {
		*out_state = ww->last;
	}
	ww->scope_id = 0;
	U_ZERO(&ww->last);
}

xrt_result_t
ipc_client_weave_window_ensure(struct ipc_connection *ipc_c, struct ipc_client_weave_window *ww)
{
	if (ww->scope_id == 0 || ww->scope_id == ww->selected_id) {
		return XRT_SUCCESS;
	}
	xrt_result_t xret = ipc_call_weave_window_select(ipc_c, ww->scope_id);
	ww->selected_id = xret == XRT_SUCCESS ? ww->scope_id : 0;
	return xret;
}

void
ipc_client_weave_window_submitted(struct ipc_client_weave_window *ww,
                                  xrt_result_t xret,
                                  const struct xrt_weave_window_state *state)
{
	// A refused submit may or may not have got as far as selecting: ask again.
	ww->selected_id = xret == XRT_SUCCESS ? ww->scope_id : 0;
	if (xret == XRT_SUCCESS) {
		ww->last = *state;
	}
}

xrt_result_t
ipc_client_weave_window_submit_empty(struct ipc_connection *ipc_c, struct ipc_client_weave_window *ww)
{
	struct xrt_weave_window_state state = {0};
	xrt_result_t xret = ipc_call_weave_window_submit_empty(ipc_c, ww->scope_id, &state);
	ipc_client_weave_window_submitted(ww, xret, &state);
	return xret;
}
