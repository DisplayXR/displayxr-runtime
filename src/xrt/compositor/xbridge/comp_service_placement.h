// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118: which device an app window's presenter lives on in the D3D11 service.
 * @ingroup comp_xbridge
 *
 * ADR-047 Amendment 9 phase B, the direct pipeline. Under the output-device
 * split (#918) the service weaves and presents an app window on the ONE output
 * device, the adapter that scans out the head panel. A window on a screen the
 * RENDER adapter scans out then crosses adapters twice per frame. Such a
 * presenter belongs on the render device instead, where present-owner clients
 * already weave: its own chain and weaver there, no crossing at all.
 *
 * This file is the pure decision — no graphics types, no Win32 — so the rule is
 * unit-tested (tests_comp_service_placement). The dwell, the drag rule and the
 * failure latch are @ref comp_hub_follow, the ones the in-process hub uses.
 */

#pragma once

#include "comp_hub_follow.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * The kill switch, an environment variable of the SERVICE process, read once:
 * a false spelling (`0`, `off`, ...) keeps every app window on the output
 * device, as before.
 */
#define COMP_SERVICE_FOLLOW_ENV "DXR_SERVICE_FOLLOW_WINDOW_SCREEN"

//! `reason=` of a presenter that is on the render device because of its window's screen.
#define COMP_SERVICE_REASON_WINDOW_SCREEN_ADAPTER COMP_HUB_REASON_WINDOW_SCREEN_ADAPTER
//! `reason=` of the move back to the output device (the split).
#define COMP_SERVICE_REASON_WINDOW_SCREEN_ON_OUTPUT "window_screen_on_output_adapter"

//! What decides one presenter's placement. LUIDs packed HighPart<<32 | LowPart; 0 = unknown.
struct comp_service_placement_inputs
{
	bool split_available; //!< the process has an output device apart from the render one
	bool app_window;      //!< the presenter is a chain on a window of its own (APP_HWND)
	bool enabled;         //!< @ref COMP_SERVICE_FOLLOW_ENV
	uint64_t render_luid; //!< the render device's adapter
	uint64_t output_luid; //!< the output device's adapter
	uint64_t home_luid;   //!< the adapter scanning out the window's home screen now
};

//! One presenter's placement. All-zero = inert: the process-wide split decides.
struct comp_service_placement
{
	//! False: this presenter never leaves the process-wide placement.
	bool armed;
	//! The presenter lives on the render device (false: on the output device).
	bool on_render;
	uint64_t render_luid;
	uint64_t output_luid;
	struct comp_hub_follow follow;
};

enum comp_service_placement_move
{
	COMP_SERVICE_PLACEMENT_STAY = 0,
	COMP_SERVICE_PLACEMENT_TO_RENDER,
	COMP_SERVICE_PLACEMENT_TO_OUTPUT,
};

/*!
 * The placement a presenter is CREATED with — at once, no dwell: there is
 * nothing to move yet. Only a home screen known to be on the render adapter
 * leaves the split.
 *
 * @return @ref comp_service_placement::on_render.
 */
bool
comp_service_placement_init(struct comp_service_placement *p, const struct comp_service_placement_inputs *in);

/*!
 * One observation of the window. @p home_luid 0 (unknown, minimized) and an
 * adapter that is neither of the two both leave the presenter where it is.
 *
 * @return the move the owner should make at its next frame boundary, held until
 *         @ref comp_service_placement_done or until the window goes back.
 */
enum comp_service_placement_move
comp_service_placement_update(struct comp_service_placement *p, uint64_t home_luid, bool interactive, uint64_t now_ns);

//! Drop a running dwell or a raised move without latching (the presenter is not in charge of the panel path now).
void
comp_service_placement_cancel(struct comp_service_placement *p);

/*!
 * @p move ran. @p reached false (the chain could not be made there, the owner
 * is back on the other device) never asks for that device again. Also reports
 * a failed create: `TO_RENDER, false` right after @ref comp_service_placement_init.
 */
void
comp_service_placement_done(struct comp_service_placement *p, enum comp_service_placement_move move, bool reached);

/*!
 * The frame-latency depth of an app window's chain: 2 on the output-device
 * split, 1 on the render device. @p override_value is `DXR_APP_HWND_LATENCY`
 * (NULL or "" = not set) and wins for both, clamped to 1..3. The measurements
 * are at the service's `dxr_app_hwnd_latency`.
 *
 * @param split The chain's REAL device is the split's output device.
 */
uint32_t
comp_service_app_chain_depth(bool split, const char *override_value);

#ifdef __cplusplus
}
#endif
