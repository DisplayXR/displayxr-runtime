// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067): which weave window this connection's
 *         weave calls are about.
 *
 * The per-window calls that existed before v27 (geometry, snap, flat regions,
 * lift rects, cursor, present feedback, output and fence export, segments) keep
 * their messages. The service applies them to the connection's CURRENT window,
 * which weave_window_select and the window submits set. This is the client's half:
 * the state tracker opens a scope for a window, and each bridge asks
 * ipc_client_weave_window_ensure() before its message. In a steady frame loop a
 * window submit already made its window current, so one window costs one round
 * trip per submit, as before.
 *
 * With no scope open (a session without window objects) nothing here sends or
 * changes anything.
 *
 * @ingroup ipc_client
 */

#pragma once

#include "xrt/xrt_results.h"
#include "xrt/xrt_display_metrics.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ipc_connection;

/*!
 * Zeroed = no scope, nothing selected. Only touched between a begin and an end,
 * which the state tracker serialises per session.
 */
struct ipc_client_weave_window
{
	uint32_t scope_id;                  //!< the window the calls are about, 0 = the implicit window
	uint32_t selected_id;               //!< the service's current window as far as we know, 0 = unknown
	struct xrt_weave_window_state last; //!< what the last submit in this scope reported
};

xrt_result_t
ipc_client_weave_window_create(struct ipc_connection *ipc_c,
                               uint64_t hwnd,
                               const struct xrt_weave_window_geometry *geometry,
                               uint32_t *out_window_id);

xrt_result_t
ipc_client_weave_window_destroy(struct ipc_connection *ipc_c, struct ipc_client_weave_window *ww, uint32_t window_id);

void
ipc_client_weave_window_begin(struct ipc_client_weave_window *ww, uint32_t window_id);

//! Close the scope and return what its last submit reported (zeroed if none did).
void
ipc_client_weave_window_end(struct ipc_client_weave_window *ww, struct xrt_weave_window_state *out_state);

//! Make the scope's window current at the service. Sends nothing without a scope, or if it already is.
xrt_result_t
ipc_client_weave_window_ensure(struct ipc_connection *ipc_c, struct ipc_client_weave_window *ww);

//! Note a window submit's reply: on success its window is current and @p state is the scope's.
void
ipc_client_weave_window_submitted(struct ipc_client_weave_window *ww,
                                  xrt_result_t xret,
                                  const struct xrt_weave_window_state *state);

//! The scope's window has no 3D area this frame.
xrt_result_t
ipc_client_weave_window_submit_empty(struct ipc_connection *ipc_c, struct ipc_client_weave_window *ww);

#ifdef __cplusplus
}
#endif
