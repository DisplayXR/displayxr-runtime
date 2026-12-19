// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The ONE canonical `weave placement:` line, for every graphics API.
 * @ingroup aux_d3d
 *
 * ADR-037 §1 says render and weave may land on different adapters, and §3 says
 * every degradation off that rule must be logged with a reason. Since #918
 * Phase 3 made the split the DEFAULT, those two sentences became a support
 * contract: "send me the `weave placement:` line" has to be a complete answer
 * on any box, under any graphics API, in any regime.
 *
 * It could not be, while five compositors each formatted their own version of
 * the line and two of them (Vulkan, OpenGL) emitted nothing at all. So the line
 * lives here, once, and each compositor supplies only what it alone knows: its
 * render adapter, the panel rect, and whether its split engaged.
 *
 * Windows only — it is the only platform with more than one adapter under a
 * DisplayXR panel. Callers guard with `XRT_OS_WINDOWS`.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Emit exactly one `weave placement:` WARN naming the render adapter, the
 * scanout adapter, whether they differ, and the resulting regime.
 *
 * The regime is DERIVED here, from the two adapters, so a caller cannot report
 * a placement it did not get:
 *
 * - scanout unresolvable → `split=0 reason=scanout_unresolvable`
 * - render == scanout → `split=0 reason=same_adapter` (not a failure — the rule
 *   degenerates on a MUX'd / single-GPU box)
 * - render != scanout, @p split_active → `split=1`
 * - render != scanout, not active → `split=0 reason=<@p short_reason>`, which is
 *   the ADR-037 §3 rung-2 degradation and the only case where the caller's
 *   reason is printed.
 *
 * Costs one `QueryDisplayConfig` plus one DXGI enumeration, once per session.
 *
 * @param render_packed_luid The adapter the caller renders on, packed the way
 *        `VkPhysicalDeviceIDProperties::deviceLUID` and
 *        @ref d3d_scanout_adapter_luid pack it (raw LUID bytes, LowPart first).
 *        0 when the caller genuinely cannot know — OpenGL exposes no adapter
 *        identity — and the line then says `render=UNKNOWN` rather than guessing.
 * @param panel_screen_left Panel left edge in OS virtual-screen coordinates.
 * @param panel_screen_top Panel top edge in OS virtual-screen coordinates.
 * @param panel_pixel_width Panel width in physical pixels (0 = unknown).
 * @param panel_pixel_height Panel height in physical pixels (0 = unknown).
 * @param split_active Whether the caller's output-device split actually engaged.
 * @param short_reason One of the `COMP_SPLIT_REASON_*` tokens
 *        (comp_split_gate.h) when @p split_active is false. NULL prints
 *        `unknown`, which is a bug in the caller, not a state.
 */
void
d3d_log_weave_placement(uint64_t render_packed_luid,
                        int32_t panel_screen_left,
                        int32_t panel_screen_top,
                        uint32_t panel_pixel_width,
                        uint32_t panel_pixel_height,
                        bool split_active,
                        const char *short_reason);

/*!
 * @ref d3d_log_weave_placement for a rect that may be the screen the WINDOW is
 * on instead of the session panel (ADR-047 Amendment 11). With
 * @p window_screen false this is @ref d3d_log_weave_placement, byte for byte;
 * with it true the line says `window-screen scanout=` where it says
 * `panel scanout=`.
 */
void
d3d_log_weave_placement_for_window(uint64_t render_packed_luid,
                                   int32_t screen_left,
                                   int32_t screen_top,
                                   uint32_t screen_pixel_width,
                                   uint32_t screen_pixel_height,
                                   bool window_screen,
                                   bool split_active,
                                   const char *short_reason);

/*
 * ADR-047 Amendment 11: the output adapter follows the window's screen.
 *
 * A process-wide cache maps each monitor to the adapter that scans it out
 * (getScanoutAdapter per monitor, quiet). It is filled on first use and dropped
 * by @ref d3d_placement_invalidate, which every compositor calls from its
 * screen-list re-push. On a desktop with one monitor nothing is enumerated, and
 * on a desktop with one scanout adapter every function here answers "no
 * change" without logging.
 */

//! One screen and the adapter that scans it out.
struct d3d_placement_screen
{
	void *monitor;         //!< HMONITOR
	int32_t left;          //!< monitor rect, in this process's screen coordinates
	int32_t top;
	uint32_t width;
	uint32_t height;
	uint64_t adapter_luid; //!< packed as @ref d3d_scanout_adapter_luid packs it; 0 = unknown
};

//! Are the desktop's monitors scanned out by more than one adapter?
bool
d3d_placement_adapters_distinct(void);

//! Drop the monitor cache (display change, hot-plug). Trackers re-arm on their next poll.
void
d3d_placement_invalidate(void);

/*!
 * The rect to resolve the scanout adapter from at session create.
 *
 * In: the session panel's rect. Out: the rect of the screen @p hwnd is on, when
 * @p enabled, the desktop has more than one scanout adapter, the window is
 * usable (exists, not minimized, on a monitor), that monitor is not the
 * panel's, and its adapter is known. Otherwise the rect is left untouched.
 *
 * @return true when the rect was replaced.
 */
bool
d3d_placement_scanout_rect(bool enabled, void *hwnd, int32_t *left, int32_t *top, uint32_t *width, uint32_t *height);

/*!
 * Follows which screen a window is on, with Amendment 2's 0.5 s dwell. One per
 * session, polled from the frame path under the compositor's lock. Polling
 * costs one integer compare while there is a single scanout adapter, and one
 * `MonitorFromWindow` otherwise.
 */
struct d3d_placement_tracker
{
	bool enabled;         //!< the caller's kill switches allow following
	bool armed;           //!< and the desktop has more than one scanout adapter
	uint32_t generation;  //!< the cache generation `armed` was read at
	void *stable_monitor; //!< HMONITOR the placement in force was decided for
	void *cand_monitor;   //!< HMONITOR the window is on now, while it dwells
	uint64_t cand_since_ns;
	bool pinned_logged; //!< the caller's "cannot move mid-session" WARN was printed
};

//! Start following. @p hwnd and the panel rect are the ones the create-time
//! decision used (@ref d3d_placement_scanout_rect).
void
d3d_placement_tracker_init(struct d3d_placement_tracker *t,
                           bool enabled,
                           void *hwnd,
                           int32_t panel_left,
                           int32_t panel_top,
                           uint32_t panel_width,
                           uint32_t panel_height);

/*!
 * @return true once, when the window has been on another screen than the
 *         placement was decided for, for the dwell. @p out is that screen;
 *         its `adapter_luid` is 0 when unknown.
 */
bool
d3d_placement_tracker_poll(struct d3d_placement_tracker *t,
                           void *hwnd,
                           uint64_t now_ns,
                           struct d3d_placement_screen *out);

//! "the window is on the screen at (x,y) WxH, scanned out by '<adapter>' LUID=...",
//! for the placement-change lines.
void
d3d_placement_describe(const struct d3d_placement_screen *screen, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
