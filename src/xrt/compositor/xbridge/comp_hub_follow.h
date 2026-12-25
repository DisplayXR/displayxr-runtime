// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118: the D3D11 hub follows the window's screen — the re-home decision.
 * @ingroup comp_xbridge
 *
 * ADR-047 Amendment 9 phase C (the adapter half, done through the hub): the
 * in-process D3D11 hub lives on the adapter that scans out the screen holding
 * most of the session's window. At session create Stage A resolves that
 * adapter from the window's monitor; when the window's majority screen later
 * moves to a screen scanned out by ANOTHER adapter, the hub raises a
 * "re-home wanted" flag and the owning tier, at its next frame boundary,
 * moves the hub there.
 *
 * This file is the pure decision — no graphics types, no Win32 — so the
 * debounce and the failure latch are unit-tested (tests_comp_hub_follow):
 *
 *  - the new adapter must hold for a dwell (@ref COMP_HUB_FOLLOW_DEFAULT_HOLD_NS)
 *    and not while the window is in an interactive move/size loop, so an
 *    edge drag never thrashes the hub (a re-home rebuilds a device, a
 *    weaver and a swapchain);
 *  - a re-home that failed (or that the placement policy refused) latches
 *    its target adapter for the rest of the session: no retry loop.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * The kill switch, read through the settings chain (env > per-user >
 * machine; comp_split_gate_setting_policy): a false spelling (`0`, `off`, ...)
 * makes every session resolve the hub's adapter from the HEAD PANEL, as
 * before #3118, and never re-home. Unset or any other value: follow the
 * window's screen.
 */
#define COMP_HUB_FOLLOW_SETTING "DXR_HUB_FOLLOW_WINDOW_SCREEN"

//! `home=` of the `hub placement:` line: the head panel's screen decided the hub's adapter.
#define COMP_HUB_HOME_HEAD_PANEL "head_panel"
//! `home=` of the `hub placement:` line: the window's (non-head) screen decided it.
#define COMP_HUB_HOME_WINDOW_SCREEN "window_screen"
//! `reason=` of the `hub placement: CHANGED` line a re-home prints.
#define COMP_HUB_REASON_WINDOW_SCREEN_ADAPTER "window_screen_adapter"

//! How long the window's new screen (on another adapter) must hold before the hub moves.
#define COMP_HUB_FOLLOW_DEFAULT_HOLD_NS (500ull * 1000ull * 1000ull)

//! How many target adapters a session can latch (a laptop has two; four is room to spare).
#define COMP_HUB_FOLLOW_MAX_LATCHED 4u

//! Unlatched parser of @ref COMP_HUB_FOLLOW_SETTING's value. NULL / "" = on.
bool
comp_hub_follow_parse_enabled(const char *value);

//! @ref COMP_HUB_FOLLOW_SETTING, latched for the process lifetime.
bool
comp_hub_follow_enabled(void);

/*!
 * The re-home decision state of one session. Packed LUIDs
 * (HighPart<<32 | LowPart); 0 = unknown.
 */
struct comp_hub_follow
{
	uint64_t hold_ns;
	//! The adapter the hub lives on now.
	uint64_t home_luid;
	//! The adapter of the window's screen, when it is not @ref home_luid (0 = none).
	uint64_t candidate_luid;
	uint64_t candidate_since_ns;
	//! The raised flag: the tier should re-home to this adapter (0 = no).
	uint64_t wanted_luid;
	//! Target adapters a re-home failed (or was refused) on; never asked again.
	uint64_t latched[COMP_HUB_FOLLOW_MAX_LATCHED];
	uint32_t latched_count;
};

//! Start with the hub on @p home_luid. @p hold_ns 0 = the default dwell.
void
comp_hub_follow_init(struct comp_hub_follow *f, uint64_t home_luid, uint64_t hold_ns);

//! @p luid is latched (a re-home to it failed or was refused this session).
bool
comp_hub_follow_is_latched(const struct comp_hub_follow *f, uint64_t luid);

/*!
 * One observation of the window, at @p now_ns.
 *
 * @param observed_luid  The adapter that scans out the window's home screen
 *                       now (0 = unknown: the window is on no screen or its
 *                       adapter could not be resolved — nothing moves).
 * @param interactive    The window is in a move/size loop: the dwell restarts
 *                       (it counts from the end of the drag).
 * @return the adapter the hub should move to now (the raised flag, held until
 *         @ref comp_hub_follow_done or @ref comp_hub_follow_cancel), or 0.
 */
uint64_t
comp_hub_follow_update(struct comp_hub_follow *f, uint64_t observed_luid, bool interactive, uint64_t now_ns);

/*!
 * A re-home toward @p target_luid ran. @p reached: the hub now lives on it;
 * false (the hub fell back, or the policy refused the move) latches it.
 * @p home_luid: where the hub lives now. Clears the flag and the candidate.
 */
void
comp_hub_follow_done(struct comp_hub_follow *f, uint64_t target_luid, bool reached, uint64_t home_luid);

//! Drop the flag and the candidate without latching (the window moved on meanwhile).
void
comp_hub_follow_cancel(struct comp_hub_follow *f);

#ifdef __cplusplus
}
#endif
