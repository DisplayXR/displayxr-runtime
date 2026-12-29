// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Service and session fake for tests_oxr_weave_window.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "oxr_objects.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WF_TRACE_MAX 128
#define WF_TRACE_LINE 192

//! Forget the trace and every script; the service is one that weaves several windows.
void
wf_reset(void);

size_t
wf_trace_count(void);
const char *
wf_trace_line(size_t i);
void
wf_trace_clear(void);

//! What the service answers a create with (an xrt_result_t); XRT_SUCCESS = makes one.
void
wf_set_create_xret(int xret);

//! What the next submits do: the call's result, and the window state the reply carries.
void
wf_set_submit(int xret, uint32_t state, uint64_t generation);

//! The size of what a woven submit reports.
void
wf_set_output_size(uint32_t w, uint32_t h);

//! Windows the service still has.
uint32_t
wf_live_windows(void);

//! Runs once, during the next create, as another thread's call would.
void
wf_on_next_create(void (*fn)(void *), void *ptr);

//! An IPC session, or an in-process one. Several may be alive.
XrSession
wf_session_create(bool ipc, bool weave_enabled);

//! Destroys the children first, as xrDestroySession does.
void
wf_session_destroy(XrSession session);

//! The two hooks other files call (oxr_api_session.c).
bool
wf_ignore_mode_request(XrSession session);
//! xrLocateViews from its window select on, over a locate that only asks the service
//! for the views. @p out_views is what the service framed them for: 100 + the window.
XrResult
wf_locate(XrSession session, const void *next, uint32_t *out_views);
//! The display's modes: 2D, and with @p views_3d > 0 a 3D mode of so many views. 2D is active.
void
wf_set_modes(XrSession session, uint32_t views_3d);
void
wf_set_active_mode(XrSession session, uint32_t index);
//! The session's mode table says this for its 3D slot; 0 = there is no table.
void
wf_set_table_3d_views(XrSession session, uint32_t views);
//! Whether that locate marked the session lost.
bool
wf_session_lost(XrSession session);
//! What the service answers the next locates with, when it has the window.
void
wf_set_locate_xret(int xret);
XrResult
wf_window_id_from_chain(XrSession session, const void *next, uint32_t *out_id);

#ifdef __cplusplus
}
#endif
