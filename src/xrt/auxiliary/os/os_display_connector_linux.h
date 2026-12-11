// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Desktop Linux, aux_os-internal: the DEVICE mode behind each X11
 *         monitor, from the compositor (Mutter DisplayConfig) or the kernel
 *         (DRM sysfs).
 * @ingroup aux_os
 *
 * X11/RandR reports a monitor's rect in X11 pixels. Under XWayland that is not
 * the device mode: with Mutter's `xwayland-native-scaling` a 3840x2160 output at
 * 150 % is a 5120x2880 X11 rect (device x ceil(scale) / scale). Anything that
 * must know what the HARDWARE is running — identifying the 3D panel, deciding
 * whether an X11 window reaches it 1:1 — needs the device mode, keyed by the
 * connector name both sides share. This file supplies it (#1831).
 *
 * Not a public aux_os interface: the result lands in
 * `os_display_desktop_info::native_width/native_height/scale`, which is what
 * every consumer reads.
 */

#pragma once

#include "os_display_desktop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * "HDMI-A-1" -> "HDMI-1", "DP-2" -> "DP-2". The kernel names a connector with
 * a one-letter subtype segment Mutter and XWayland's RandR drop; this removes
 * it so the two can be compared.
 */
void
os_display_connector_normalise(const char *in, char *out, size_t out_size);

/*!
 * Fill `native_width`, `native_height`, `scale` and `native_source` on each
 * monitor from the best source available, matched by connector name:
 *
 * 1. Mutter `org.gnome.Mutter.DisplayConfig.GetCurrentState` on the session
 *    bus — the CURRENT mode and the logical monitor's scale. libdbus is
 *    dlopen'd (aux_os no-DSO rule) and the call is bounded; a non-GNOME
 *    session simply has no answer.
 * 2. `/sys/class/drm/card*-<connector>/modes` — the mode LIST, so the current
 *    one is inferred: the X11 size when it is itself a mode, else the
 *    preferred (first) mode. No scale.
 *
 * Monitors neither source knows keep 0, which every consumer treats as
 * "unknown — keep current behaviour".
 */
void
os_display_connector_annotate(struct os_display_desktop_info *mons, uint32_t count);


/*
 *
 * Mutter's monitor layout, the fallback placement source.
 *
 */

//! Upper bound on physical monitors @ref os_display_mutter_state holds.
#define OS_DISPLAY_MUTTER_MAX_MONITORS 32

//! Mutter's `layout-mode` property (GetCurrentState properties).
enum os_display_mutter_layout
{
	OS_DISPLAY_MUTTER_LAYOUT_UNKNOWN = 0,
	//! Logical monitor positions and sizes are LOGICAL px (mode / scale).
	OS_DISPLAY_MUTTER_LAYOUT_LOGICAL = 1,
	//! Logical monitor positions and sizes are DEVICE px (integer scales only).
	OS_DISPLAY_MUTTER_LAYOUT_PHYSICAL = 2,
};

/*!
 * One physical monitor (connector) as `GetCurrentState` describes it, with
 * the logical monitor it belongs to.
 */
struct os_display_mutter_monitor
{
	char connector[64]; //!< Mutter's connector name, verbatim ("HDMI-1", "eDP-1").
	uint32_t mode_w;    //!< The CURRENT mode (`is-current`), device px; 0 = none (disabled).
	uint32_t mode_h;
	uint32_t refresh_mhz; //!< The current mode's refresh; 0 = unknown.
	uint32_t pref_w;      //!< The preferred mode (`is-preferred`); 0 = unknown.
	uint32_t pref_h;
	//! The connector is in a logical monitor (enabled and placed); the fields
	//! below are only valid when it is.
	bool placed;
	int32_t logical_x; //!< The logical monitor's top-left, in the layout mode's units.
	int32_t logical_y;
	double scale;       //!< The logical monitor's scale (1.6667, 2.0).
	uint32_t transform; //!< wl_output transform (1/3/5/7 swap width and height).
	bool primary;       //!< The logical monitor is the primary one.
};

//! Mutter's whole monitor state, parsed (no D-Bus types).
struct os_display_mutter_state
{
	uint32_t count;
	struct os_display_mutter_monitor monitors[OS_DISPLAY_MUTTER_MAX_MONITORS];
	enum os_display_mutter_layout layout;
};

/*!
 * Parse a `GetCurrentState` reply. @p dbus_message is a `DBusMessage *` (typed
 * `void *` so the header needs no dbus headers); libdbus is dlopen'd. Exposed
 * so a test can feed a hand-built reply.
 *
 * @return false when libdbus cannot be loaded or the reply has no monitor list.
 */
bool
os_display_mutter_parse_reply(void *dbus_message, struct os_display_mutter_state *out);

/*!
 * Ask Mutter for its current state over the session bus (bounded, no
 * autolaunch). False when there is no session bus, no libdbus, or no Mutter.
 */
bool
os_display_mutter_query(struct os_display_mutter_state *out);

/*!
 * Mutter's layout turned into the monitor list the X11 resolver would have
 * produced, for a process with no X11 display to ask (a systemd user unit
 * whose manager lost DISPLAY / WAYLAND_DISPLAY).
 *
 * The rects are in the X11 window-placement space every consumer of
 * @ref os_display_desktop_info expects: logical px times the X root's global
 * scale G. In PHYSICAL layout mode G = 1 and the layout is already device px.
 * In LOGICAL layout mode G is Mutter's XWayland scale under
 * `xwayland-native-scaling` — the integer ceiling of the largest monitor scale
 * (u_x11_scale.h) — which is assumed: without that feature the X root is
 * logical px (G = 1) and cannot be told apart without an X connection. The
 * service weave path is G-invariant (the panel origin is converted back to
 * device px by desktop_w * scale / native_w, which is G), so the assumption
 * only touches an X11 app's placement, which has a DISPLAY of its own anyway.
 *
 * Each record carries the device mode, the preferred mode and the scale
 * (native_source COMPOSITOR) and rect_source COMPOSITOR. Disabled connectors
 * are skipped. Pure arithmetic.
 *
 * @return the number of records written.
 */
uint32_t
os_display_mutter_to_desktop(const struct os_display_mutter_state *state,
                             struct os_display_desktop_info *out,
                             uint32_t max);

/*!
 * Which placement source the desktop-Linux resolver uses: the X11 server when
 * it answered with any monitor, else Mutter's layout when that has any. Pure,
 * so the policy is pinned by a test.
 */
enum os_display_rect_source
os_display_linux_pick_rect_source(uint32_t x11_count, uint32_t compositor_count);

#ifdef __cplusplus
}
#endif
