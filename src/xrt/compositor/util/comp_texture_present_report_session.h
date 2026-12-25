// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-session, locked present-report state for a client-presents
 *         texture session (XR_DXR_win32_window_binding v10). The ONE helper
 *         every in-process tier (D3D11 own legs, the D3D11 hub's
 *         client-presents arm, D3D12, Vulkan) calls.
 * @ingroup comp_util
 *
 * The logic is comp_texture_present_report.h; this layer adds what every tier
 * needs the same way: the lock, the kill switch, the predictor env switches
 * and the diagnostics.
 *
 * Threading: the weave calls (@ref comp_tpr_session_begin_weave,
 * @ref comp_tpr_session_end_weave) run on the tier's weave thread, the wait
 * calls on the xrWaitFrame thread, and @ref comp_tpr_session_report on ANY
 * thread (an engine reports from its render or present thread). Every call
 * takes the session's own mutex for a short, bounded section (no waits, no
 * GPU calls inside); the tier's own locks are never taken here, so the order
 * against them cannot invert.
 *
 * Kill switch: DXR_TEXTURE_PRESENT_REPORT=0 makes @ref comp_tpr_session_create
 * return NULL. Every call accepts NULL and then does exactly what the tier did
 * before this existed (no slot calls where there were none, 0 where there
 * were explicit zeros, reports ignored).
 */

#pragma once

#include "util/comp_texture_present_report.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct comp_tpr_session;

/*!
 * One per shared-texture session. @p tier names the route in the log lines
 * ("d3d11", "d3d12", "vk"; the hub arm logs as "<tier> hub"). NULL when the
 * kill switch is set or the allocation failed.
 */
struct comp_tpr_session *
comp_tpr_session_create(const char *tier);

void
comp_tpr_session_destroy(struct comp_tpr_session **s_ptr);

/*!
 * A weave into the shared texture is about to start (now). Writes the two
 * values for the DP's timing slots: @p out_residual_ns for set_frame_timing
 * (the retrospective median residual) and @p out_horizon_ns for
 * set_predicted_scanout (this weave's forward horizon); both 0 = unknown.
 *
 * @return whether a tier that used to call NEITHER slot should call them now:
 *         true once a horizon was ever published on this session (so a stale
 *         stretch hands the DP an explicit 0 instead of the last value).
 *         false for a NULL session.
 */
bool
comp_tpr_session_begin_weave(struct comp_tpr_session *s, uint64_t *out_residual_ns, uint64_t *out_horizon_ns);

/*!
 * The weave begun above is done (now). D3D11 tiers call it after the flush
 * that submits the weave (submit time); D3D12 and Vulkan after the GPU wait
 * their shared-texture path already does (GPU-complete time).
 */
void
comp_tpr_session_end_weave(struct comp_tpr_session *s);

/*!
 * Up to COMP_TPR_MAX_ENTRIES entries from the app (more are ignored). Any
 * thread. Unusable entries are counted and ignored, never an error.
 */
void
comp_tpr_session_report(struct comp_tpr_session *s, const struct comp_tpr_entry *entries, uint32_t count);

//! QPC-ns of the newest finished weave (lastWovenTimeNs), 0 = none / NULL session.
uint64_t
comp_tpr_session_last_woven_ns(struct comp_tpr_session *s);

//! xrWaitFrame is returning (now).
void
comp_tpr_session_mark_wait_frame(struct comp_tpr_session *s);

//! xrWaitFrame lookahead from the reports, 0 = unknown (keep the fallback).
uint64_t
comp_tpr_session_lookahead_ns(struct comp_tpr_session *s, uint64_t period_ns);

#ifdef __cplusplus
}
#endif
