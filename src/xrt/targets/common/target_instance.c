// Copyright 2020-2024, Collabora, Ltd.
// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shared default implementation of the instance with compositor.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @author David Fattal
 */

#include "xrt/xrt_space.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_screen.h"
#include "xrt/xrt_config_build.h"
#include "xrt/xrt_config_os.h"


#include "os/os_time.h"
#include "os/os_threading.h"
#include "os/os_display_edid.h"
#include "os/os_display_desktop.h"

#include "util/u_debug.h"
#include "util/u_misc.h"
#include "util/u_rendering_modes.h"
#include "xrt/xrt_display_status.h"
#include "util/u_setting.h"
#include "util/u_system.h"
#include "util/u_time.h"
#include "util/u_tiling.h"
#include "util/u_trace_marker.h"
#include "util/u_system_helpers.h"

// comp_main (Vulkan server compositor) has been removed — lightweight runtime
// uses null compositor + native compositors (D3D11/Metal) only.

// D3D11 service compositor is used when available (both service and hybrid client)
#ifdef XRT_USE_D3D11_SERVICE_COMPOSITOR
#include "d3d11_service/comp_d3d11_service.h"
#endif

// Vendor display-info (Leia SR, etc.) is sourced from the plug-in DLL's
// xrt_plugin_iface — see target_plugin_loader. The runtime DLL no
// longer link-includes any vendor drv_* code (ADR-019 / #256 / #263).

#include "target_plugin_loader.h"
#include "target_screens.h"
#include "target_screen_modes.h"
#include "util/u_screen_modes.h"
#include "target_display_hotplug.h"
#include "target_viewer_tracking.h"

#include "target_instance_parts.h"

#ifdef XRT_OS_WINDOWS
// The one place that answers "which adapter scans out the 3D panel?" (#918).
#include "d3d/d3d_scanout_helpers.h"
// ...and its render-side sibling, "which adapter should render?" (ADR-037 §2).
#include "d3d/d3d_render_adapter.h"
#endif

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_ANDROID
#include "android/android_instance_base.h"
#endif

// In D3D11-only service mode, prefer D3D11 service compositor over null.
// Otherwise, use null compositor (no Vulkan server compositor in lightweight runtime).
#ifdef XRT_D3D11_SERVICE_ONLY
#define USE_NULL_DEFAULT (false)
#else
#define USE_NULL_DEFAULT (true)
#endif

DEBUG_GET_ONCE_BOOL_OPTION(use_null, "XRT_COMPOSITOR_NULL", USE_NULL_DEFAULT)

// When D3D11 service compositor is available, prefer it to avoid Vulkan-D3D11 interop issues
// This is enabled for both the service (target_instance) and client (target_instance_hybrid)
#ifdef XRT_USE_D3D11_SERVICE_COMPOSITOR
DEBUG_GET_ONCE_BOOL_OPTION(use_d3d11_service, "XRT_SERVICE_USE_D3D11", true)
#endif

xrt_result_t
null_compositor_create_system(struct xrt_device *xdev, struct xrt_system_compositor **out_xsysc);

xrt_result_t
null_compositor_create_system_with_dims(struct xrt_device *xdev,
                                        uint32_t recommended_width,
                                        uint32_t recommended_height,
                                        float refresh_rate_hz,
                                        uint64_t scanout_adapter_luid,
                                        uint64_t render_adapter_luid,
                                        struct xrt_system_compositor **out_xsysc);



/*
 *
 * Internal functions.
 *
 */

/*!
 * Copy the per-graphics-API DP factories from a plug-in iface into the system
 * compositor info. Used both at instance create (after `get_display_info`
 * succeeded) and from the @ref refresh_display_processors_cb callback at
 * per-client compositor create. NULL plug-in is a no-op so the callback path
 * survives an empty-discovery-root start.
 */
static void
fill_dp_factories_from_plugin(struct xrt_system_compositor_info *info, const struct xrt_plugin_iface *plugin)
{
	if (info == NULL || plugin == NULL) {
		return;
	}
	// #1521: record WHICH plug-in the scalars below come from, so
	// comp_dp_factory_for_window can name both sides when the per-monitor
	// registry resolves to a different one.
	if (plugin->id != NULL) {
		snprintf(info->active_plugin_id, sizeof(info->active_plugin_id), "%s", plugin->id);
	}
	// ADR-045: drives the service's slow fallback re-probe timer.
	info->active_plugin_is_fallback = target_plugin_iface_is_fallback(plugin);
	// #1243/#1244: this is the path Android takes, and it was NOT covered by the
	// original guard — a config-skewed plug-in reached the compositor here and
	// faulted inside the Adreno driver instead of being refused. Same check as
	// the per-display-claims path in target_plugin_loader.c.
	if (plugin->create_dp_vk != NULL && xrt_plugin_vk_abi_compatible(plugin, plugin->id)) {
		info->dp_factory_vk = (void *)plugin->create_dp_vk;
	}
#ifdef XRT_OS_WINDOWS
	if (plugin->create_dp_d3d11 != NULL) {
		info->dp_factory_d3d11 = (void *)plugin->create_dp_d3d11;
	}
	// ADR-042: the optional lift-only factory, appended to the iface (read only
	// when the plug-in's struct_size covers it).
	info->dp_factory_d3d11_lift = NULL;
	if (plugin->struct_size >= offsetof(struct xrt_plugin_iface, create_dp_d3d11_lift) +
	                               sizeof(plugin->create_dp_d3d11_lift) &&
	    plugin->create_dp_d3d11_lift != NULL) {
		info->dp_factory_d3d11_lift = (void *)plugin->create_dp_d3d11_lift;
	}
	if (plugin->create_dp_d3d12 != NULL) {
		info->dp_factory_d3d12 = (void *)plugin->create_dp_d3d12;
	}
#endif
	if (plugin->create_dp_gl != NULL) {
		info->dp_factory_gl = (void *)plugin->create_dp_gl;
	}
#ifdef __APPLE__
	if (plugin->create_dp_metal != NULL) {
		info->dp_factory_metal = (void *)plugin->create_dp_metal;
	}
#endif
}

/*!
 * Enumerate connected monitors (vendor-neutral EDID), ask the registered
 * plug-ins which they claim, and build the per-monitor DP factory registry
 * (issue #69 / ADR-015). The scalar `dp_factory_*` fields are the authoritative
 * input for the scalar-routed compositors (in-process D3D11/D3D12/VK/Metal),
 * while the registry feeds the registry-routed ones (in-process GL, the D3D11
 * service compositor) via `comp_dp_factory_for_window`. They agree because the
 * loader now ENFORCES it (#1521): the active plug-in wins any monitor it claims,
 * so the primary-monitor winner is the active plug-in whenever it claims that
 * monitor — it is no longer merely assumed from EDID confidence. Populated on
 * Windows, desktop Linux (RandR joined to DRM sysfs, multi-screen M0) and
 * macOS (CoreGraphics displays joined to IOKit EDID); a no-op (empty
 * registry) on Android, where the EDID enumerator returns no monitors.
 */
/*!
 * Enumerate the monitors and resolve every one's winner into @p out — the
 * work of @ref build_dp_registry without the publish, so a caller may run it
 * WITHOUT g_display_info_mutex (the display-hotplug sweep does: a vendor
 * plug-in's probe_displays may wait seconds for its service to describe a
 * panel that just came up, and readers of the screen list must not wait with
 * it). Takes only the loader's lock, inside.
 */
static void
resolve_dp_registry(struct xrt_dp_factory_registry *out)
{
	struct os_display_edid_list edid = {0};
	os_display_edid_enumerate(&edid);

	struct xrt_display_descriptor descs[XRT_DP_REGISTRY_MAX_ENTRIES];
	uint32_t dn = target_plugin_build_descriptors(&edid, descs, XRT_DP_REGISTRY_MAX_ENTRIES);
	target_plugin_resolve_displays(descs, dn, out);
}

static void
build_dp_registry(struct xrt_system_compositor_info *info)
{
	if (info == NULL) {
		return;
	}
	// Resolve into a local and publish it in one copy: the resolver zeroes its
	// output before it takes the loader's lock, so resolving in place would
	// expose an empty / half-built registry to a concurrent reader. Callers
	// hold g_display_info_mutex (lock order: g_display_info_mutex, then the
	// loader's g_refresh_mutex inside the resolver), which is what
	// t_instance_enumerate_displays reads under (multi-screen M1).
	struct xrt_dp_factory_registry reg;
	resolve_dp_registry(&reg);
	info->dp_registry = reg;

	// Resolving the claims loaded every registered plug-in once, so the
	// loader now knows each one's DP factories — including one that declined
	// (no panel attached yet). macOS VK routing reads this.
	(void)target_plugin_find_metal_only(info->metal_only_plugin_id, sizeof(info->metal_only_plugin_id));
}

static void
fill_display_desktop_info(struct xrt_system_compositor_info *info);

/*!
 * #2305: the registry monitor the panel rect was last resolved to by the claim
 * rule (0 = another rule, or no resolve yet), and the plug-in that claimed it.
 * A re-resolve keeps that monitor while it is still claimed, and keeps the
 * last rect while the claim is gone (target_screens_panel_reresolve_decide).
 * Reset at system create, so a new system starts from the plain rules.
 */
static uint64_t g_panel_claim_monitor_id = 0;
static char g_panel_claim_plugin[64] = "";
static bool g_panel_kept_logged = false;

static void
panel_claim_state_reset(void)
{
	g_panel_claim_monitor_id = 0;
	g_panel_claim_plugin[0] = '\0';
	g_panel_kept_logged = false;
}

/*!
 * Display dashboard phase 7: a per-screen preference that forces the
 * SYSTEM-DEFAULT screen to a plug-in other than the active one moves that
 * screen's DP — the session's own (primary) DP — to the preferred plug-in too:
 * its registry entry is flagged `primary_override` (what the registry-routed
 * compositors pick for `COMP_DP_PRIMARY_MONITOR`) and the scalar
 * `dp_factory_*` (what the scalar-routed in-process compositors use) follow it,
 * API by API where it offers a factory. The head device, eye tracking and the
 * rendering modes stay the active plug-in's — only a global `dp use` changes
 * those.
 *
 * Run after the registry and the desktop rect are built — at instance create
 * (a new in-process session; the service at start) and on every refresh. A
 * refresh only changes what the NEXT primary DP is made from: the service never
 * swaps a live primary DP (plugin-discovery §4.2), so for the system-default
 * screen a preference applies at the next session / service start.
 */
static void
apply_default_screen_preference(struct xrt_system_compositor_info *info)
{
	struct xrt_dp_factory_registry *reg = &info->dp_registry;
	for (uint32_t i = 0; i < reg->entry_count && i < XRT_DP_REGISTRY_MAX_ENTRIES; i++) {
		reg->entries[i].primary_override = false;
	}
	if (reg->entry_count == 0) {
		return;
	}
	struct target_screens_system sys;
	target_screens_system_from_info(info, &sys);
	const struct xrt_dp_registry_entry *def = target_screens_pick_default(reg, info->active_plugin_id, &sys, NULL);
	if (def == NULL || !def->forced || strcmp(def->plugin_id, info->active_plugin_id) == 0) {
		return;
	}
	struct xrt_dp_registry_entry *e = &reg->entries[def - reg->entries];
	e->primary_override = true;
	if (e->dp_factory_vk != NULL) {
		info->dp_factory_vk = e->dp_factory_vk;
	}
	if (e->dp_factory_d3d11 != NULL) {
		info->dp_factory_d3d11 = e->dp_factory_d3d11;
	}
	if (e->dp_factory_d3d12 != NULL) {
		info->dp_factory_d3d12 = e->dp_factory_d3d12;
	}
	if (e->dp_factory_gl != NULL) {
		info->dp_factory_gl = e->dp_factory_gl;
	}
	if (e->dp_factory_metal != NULL) {
		info->dp_factory_metal = e->dp_factory_metal;
	}
	// Once per (monitor, plug-in): this runs on every client connect.
	static uint64_t logged_monitor = 0;
	static char logged_plugin[64] = {0};
	if (logged_monitor != e->monitor_id || strcmp(logged_plugin, e->plugin_id) != 0) {
		logged_monitor = e->monitor_id;
		(void)snprintf(logged_plugin, sizeof(logged_plugin), "%s", e->plugin_id);
		U_LOG_W(
		    "per-screen preference: the system-default screen 0x%016llx is woven by '%s' (forced); the head "
		    "device, eye tracking and rendering modes stay the active plug-in '%s''s",
		    (unsigned long long)e->monitor_id, e->plugin_id, info->active_plugin_id);
	}
}

/*
 *
 * Plug-in display info: startup pull + post-startup refresh.
 *
 * A long-lived service can start BEFORE the vendor backend has identified the
 * panel (a Windows-Update reboot from idle sleep leaves the panel asleep; even
 * a healthy boot needs several seconds after the SR platform's own service is
 * up). `get_display_info` then returns false at instance create and, until
 * this block existed, was never asked again — `xsysc->info.display_*` stayed 0
 * for the life of the process and every later IPC client got
 * "get_display_dimensions FAILED, skipping SR poses". The refresh callback now
 * re-pulls on every client connect / compositor create and re-applies when the
 * plug-in finally has (or changes) real geometry.
 *
 * One system per process on the service path, so the head device and the
 * last-applied snapshot live in file statics, guarded by a mutex: the callback
 * runs on per-client threads and two clients can connect at once.
 *
 */

//! The head device the display info describes; NULL until a system exists.
static struct xrt_device *g_display_info_head = NULL;
//! The system compositor info the per-monitor registry and the display info
//! live in — what `xrt_instance::enumerate_displays` builds the screen list
//! from (multi-screen M1). NULL until a system with a compositor exists.
static const struct xrt_system_compositor_info *g_screens_info = NULL;
//! The plug-in display info that was last APPLIED to `xsysc->info` — what the
//! refresh compares against, so it is idempotent regardless of what
//! `fill_display_desktop_info` later overrides on the info struct itself.
static struct xrt_plugin_display_info g_display_info_applied;
static bool g_display_info_applied_valid = false;
static struct os_mutex g_display_info_mutex;
static bool g_display_info_mutex_initialized = false;

/*!
 * ADR-047 Amendment 10 decision 1: the instance's worst case over EVERY
 * claimed screen's mode list, taken once when the system's screens are first
 * published and fixed from then on (ADR-010: size once, never recreate).
 * apply_plugin_display_info max-merges it back after recomputing the head
 * screen's part, so a later refresh never shrinks what apps were told.
 */
static struct
{
	bool valid;
	uint32_t atlas_w, atlas_h;
	uint32_t view_w, view_h;
} g_instance_worst;
//! When the plug-in last DECLINED (returned false); re-asking is throttled for
//! @ref DISPLAY_INFO_DECLINE_RETRY_NS after that. A compliant plug-in declines
//! fast, but a pre-contract one may spend its whole SR query budget inside the
//! call — and the callback fires twice per client (connect + compositor
//! create), on the IPC accept path, under the server's global lock, plus once
//! a second from the IPC main loop while the info is unknown (#1721). The
//! window matches that tick so a periodic caller is never silently halved.
static int64_t g_display_info_last_decline_ns = 0;
#define DISPLAY_INFO_DECLINE_RETRY_NS ((int64_t)U_TIME_1S_IN_NS)

/*!
 * `get_display_info` through the struct_size gate every caller uses; false
 * when the plug-in is absent, too old to carry the method, or declined.
 */
static bool
query_plugin_display_info(const struct xrt_plugin_iface *plugin,
                          struct xrt_device *head,
                          struct xrt_plugin_display_info *out_pdi)
{
	if (plugin == NULL || head == NULL ||
	    plugin->struct_size <
	        offsetof(struct xrt_plugin_iface, get_display_info) + sizeof(plugin->get_display_info) ||
	    plugin->get_display_info == NULL) {
		return false;
	}
	U_ZERO(out_pdi);
	out_pdi->struct_size = (uint32_t)sizeof(*out_pdi);
	return plugin->get_display_info(target_plugin_get_active_instance(), head, out_pdi);
}

/*!
 * Does @p b describe a different panel geometry than @p a? Only the fields
 * that change when the vendor backend goes from "default display" to the real
 * panel: physical size, pixel size, nominal viewer, screen origin.
 */
static bool
plugin_display_info_geometry_differs(const struct xrt_plugin_display_info *a, const struct xrt_plugin_display_info *b)
{
	return a->display_width_m != b->display_width_m || a->display_height_m != b->display_height_m ||
	       a->display_pixel_width != b->display_pixel_width || a->display_pixel_height != b->display_pixel_height ||
	       a->nominal_viewer_x_m != b->nominal_viewer_x_m || a->nominal_viewer_y_m != b->nominal_viewer_y_m ||
	       a->nominal_viewer_z_m != b->nominal_viewer_z_m || a->display_screen_left != b->display_screen_left ||
	       a->display_screen_top != b->display_screen_top ||
	       ((a->display_flags ^ b->display_flags) & XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID) != 0;
}

/*!
 * Copy a successful `get_display_info` answer into the system compositor info
 * and derive everything that hangs off it: per-mode tiling + the worst-case
 * atlas on the head's mode table, the recommended view scale, the per-API DP
 * factories. Runs at instance create and again from the refresh callback when
 * the plug-in's geometry changes after startup; the caller owns the ordering
 * with `build_dp_registry` / `fill_display_desktop_info`.
 *
 * Caller holds @ref g_display_info_mutex on the refresh path (instance create
 * is single-threaded).
 */
static void
apply_plugin_display_info(struct xrt_system_compositor_info *info,
                          struct xrt_device *head,
                          const struct xrt_plugin_iface *plugin,
                          const struct xrt_plugin_display_info *pdi)
{
	// Steers the active plug-in's back-compat display claim onto its panel's
	// monitor when build_dp_registry runs next (multi-screen M0).
	target_plugin_note_active_panel(pdi);

	info->display_width_m = pdi->display_width_m;
	info->display_height_m = pdi->display_height_m;
	info->nominal_viewer_x_m = pdi->nominal_viewer_x_m;
	info->nominal_viewer_y_m = pdi->nominal_viewer_y_m;
	info->nominal_viewer_z_m = pdi->nominal_viewer_z_m;
	info->display_pixel_width = pdi->display_pixel_width;
	info->display_pixel_height = pdi->display_pixel_height;
	info->display_screen_left = pdi->display_screen_left;
	info->display_screen_top = pdi->display_screen_top;
	info->supported_eye_tracking_modes = pdi->supported_eye_tracking_modes;
	info->default_eye_tracking_mode = pdi->default_eye_tracking_mode;

	// Consistency rule (#441): supported_eye_tracking_modes != 0
	// ⇔ at least one rendering mode claims HAS_TRACKING. A
	// mismatch means the plug-in's capability advertisement and
	// its per-mode flags disagree — apps would see impossible
	// combinations (e.g. MANAGED offered but isTracking pinned
	// FALSE). One-shot WARN per apply, not fatal.
	{
		bool any_tracked = false;
		const uint32_t n_modes = u_device_rendering_modes_envelope_count(head);
		for (uint32_t mi = 0; mi < n_modes; mi++) {
			if (head->rendering_modes[mi].mode_flags & XRT_RENDERING_MODE_FLAG_HAS_TRACKING) {
				any_tracked = true;
				break;
			}
		}
		if ((pdi->supported_eye_tracking_modes != 0) != any_tracked) {
			U_LOG_W(
			    "Plug-in '%s' tracking advertisement inconsistent: "
			    "supported_eye_tracking_modes=0x%x but %s rendering "
			    "mode sets XRT_RENDERING_MODE_FLAG_HAS_TRACKING "
			    "(see #441 consistency rule)",
			    plugin->id ? plugin->id : "?", pdi->supported_eye_tracking_modes,
			    any_tracked ? "at least one" : "no");
		}
	}

	// ADR-054 N6 Part 2: whose eyes the views follow on this screen, and the
	// composed XR_DXR_display_info advertisement that follows from it (a
	// display without its own tracker, policy EXTERNAL_OK, and a viewer-
	// tracking provider with a usable source → MANAGED|MANUAL + HAS_TRACKING
	// on the 3D modes). Runs AFTER the #441 check above: that check is about
	// the plug-in's own honesty, the composition is the trunk's.
	target_viewer_tracking_apply(info, head, plugin, pdi);

	// ADR-065: the two-mode contract, re-asserted on every apply. Already met
	// after t_instance_create_system's enforce (a no-op here then); this
	// catches a plug-in that fills or rewrites its table lazily (re-trimmed
	// keeping the same kind; serialised by g_display_info_mutex on the refresh
	// path, single-threaded at create), and runs
	// BEFORE the tiling + worst-case atlas below so both are computed from
	// the table the runtime actually serves.
	(void)u_device_reenforce_two_rendering_modes(head, plugin->id);

	// ADR-066 C1.4: everything below is computed over the ENVELOPE - the full
	// declared list the device keeps behind its two slots - so a live config
	// switch that remaps slot 1 finds its entry already tiled and the worst-
	// case atlas already large enough.
	const uint32_t env_count = u_device_rendering_modes_envelope_count(head);

	// Compute tiling once we have native pixel dims. The per-mode
	// fields are filled for the current orientation, but the
	// system-wide atlas is the worst case ACROSS orientations for
	// modes that can rotate (XRT_RENDERING_MODE_FLAG_CAN_ROTATE) —
	// on Android the app's render swapchain is never recreated on a
	// device flip, so it must be allocated large enough for either.
	if (pdi->display_pixel_width > 0 && pdi->display_pixel_height > 0) {
		for (uint32_t mi = 0; mi < env_count; mi++) {
			u_tiling_compute_mode(&head->rendering_modes[mi], pdi->display_pixel_width,
			                      pdi->display_pixel_height);
		}
		u_tiling_compute_system_atlas_oriented(head->rendering_modes, env_count, pdi->display_pixel_width,
		                                       pdi->display_pixel_height, &info->atlas_width_pixels,
		                                       &info->atlas_height_pixels);
	}

	// Recommended view scale: prefer iface-supplied (Leia SR
	// gives this from its weaver); otherwise derive worst-case
	// from rendering modes (the sim_display path).
	//
	// THIS IS THE ONLY WRITER. The field is the display-level
	// baseline and is immutable between applies: mode changes do
	// not overwrite it, because the active mode's scale is
	// derived from head->rendering_modes[] on demand through
	// xrt_device_get_active_mode_view_scale().
	if (pdi->recommended_view_scale_x > 0.0f && pdi->recommended_view_scale_y > 0.0f) {
		info->recommended_view_scale_x = pdi->recommended_view_scale_x;
		info->recommended_view_scale_y = pdi->recommended_view_scale_y;
	} else {
		// ADR-047 Amendment 10 (the app-side review): the 3D SLOT's scale -
		// what an app in 3D renders on this screen - not the smallest scale
		// anywhere in the declared list. With ADR-066 C1 the list holds every
		// kind the user may pick (half-resolution anaglyph next to the
		// full-resolution "Same as 2D" default), so the minimum named a mode
		// the screen is not in and halved every app's recommended size.
		const uint32_t slot =
		    head->rendering_mode_count > U_RENDERING_MODE_3D ? U_RENDERING_MODE_3D : U_RENDERING_MODE_2D;
		float sx = head->rendering_mode_count > 0 ? head->rendering_modes[slot].view_scale_x : 1.0f;
		float sy = head->rendering_mode_count > 0 ? head->rendering_modes[slot].view_scale_y : 1.0f;
		info->recommended_view_scale_x = sx > 0.0f ? sx : 1.0f;
		info->recommended_view_scale_y = sy > 0.0f ? sy : 1.0f;
	}

	// ADR-047 Amendment 10: the largest per-view rect of the head screen's
	// list (maxImageRect*), then the instance's worst case over every claimed
	// screen once it is known (fixed per instance).
	if (pdi->display_pixel_width > 0 && pdi->display_pixel_height > 0) {
		uint32_t vw = 0, vh = 0;
		for (uint32_t mi = 0; mi < env_count; mi++) {
			if (head->rendering_modes[mi].view_count > XRT_MAX_VIEWS) {
				continue;
			}
			if (head->rendering_modes[mi].view_width_pixels > vw) {
				vw = head->rendering_modes[mi].view_width_pixels;
			}
			if (head->rendering_modes[mi].view_height_pixels > vh) {
				vh = head->rendering_modes[mi].view_height_pixels;
			}
		}
		info->worst_view_width_pixels = vw;
		info->worst_view_height_pixels = vh;
	}
	if (g_instance_worst.valid) {
		if (g_instance_worst.atlas_w > info->atlas_width_pixels) {
			info->atlas_width_pixels = g_instance_worst.atlas_w;
		}
		if (g_instance_worst.atlas_h > info->atlas_height_pixels) {
			info->atlas_height_pixels = g_instance_worst.atlas_h;
		}
		if (g_instance_worst.view_w > info->worst_view_width_pixels) {
			info->worst_view_width_pixels = g_instance_worst.view_w;
		}
		if (g_instance_worst.view_h > info->worst_view_height_pixels) {
			info->worst_view_height_pixels = g_instance_worst.view_h;
		}
	}

	// Per-API DP factories from the iface — factored into
	// a helper so the refresh callback uses the same
	// per-platform mask. See @ref fill_dp_factories_from_plugin.
	fill_dp_factories_from_plugin(info, plugin);

	U_LOG_W(
	    "XR_DXR_display_info (iface=%s): display=%.4f x %.4f m, "
	    "nominal=(%.4f, %.4f, %.4f) m, scale=%.4f x %.4f, "
	    "pixels=%ux%u, atlas=%ux%u",
	    plugin->id ? plugin->id : "?", pdi->display_width_m, pdi->display_height_m, pdi->nominal_viewer_x_m,
	    pdi->nominal_viewer_y_m, pdi->nominal_viewer_z_m, info->recommended_view_scale_x,
	    info->recommended_view_scale_y, pdi->display_pixel_width, pdi->display_pixel_height,
	    info->atlas_width_pixels, info->atlas_height_pixels);

	g_display_info_applied = *pdi;
	g_display_info_applied_valid = true;
}

/*!
 * What @ref refresh_display_info_from_plugin found, so the caller can tell
 * "nothing to do" apart from "nothing known yet".
 */
enum display_info_refresh_result
{
	//! The plug-in reported new geometry and `info` was re-applied.
	DISPLAY_INFO_REFRESH_APPLIED,
	//! Geometry is known and did not change (same answer, throttled, or not asked).
	DISPLAY_INFO_REFRESH_UNCHANGED,
	//! Still nothing: the plug-in declined again (or is absent / too old to be
	//! asked) and no geometry has ever been applied.
	DISPLAY_INFO_REFRESH_UNKNOWN,
};

/*!
 * Post-startup half: ask the plug-in again and re-apply only if it now
 * reports geometry different from what was last applied (or reports for the
 * first time after declining at startup). Cheap and idempotent when nothing
 * changed — the plug-in contract is "false fast while the panel is unknown,
 * true with real numbers once identified" (see docs/reference/xrt_plugin_iface.md).
 *
 * Caller holds @ref g_display_info_mutex.
 *
 * @return @ref DISPLAY_INFO_REFRESH_APPLIED if `info` was re-applied and the
 *         caller should re-resolve the desktop rect; see the enum for the rest.
 */
static enum display_info_refresh_result
refresh_display_info_from_plugin(struct xrt_system_compositor_info *info, const struct xrt_plugin_iface *plugin)
{
	// Caller holds g_display_info_mutex (refresh_display_processors_cb).
	if (info == NULL || plugin == NULL || !g_display_info_mutex_initialized) {
		return g_display_info_applied_valid ? DISPLAY_INFO_REFRESH_UNCHANGED : DISPLAY_INFO_REFRESH_UNKNOWN;
	}

	bool applied = false;
	struct xrt_device *head = g_display_info_head;
	struct xrt_plugin_display_info pdi;
	const int64_t now_ns = os_monotonic_get_ns();
	const bool throttled = g_display_info_last_decline_ns != 0 &&
	                       now_ns - g_display_info_last_decline_ns < DISPLAY_INFO_DECLINE_RETRY_NS;
	bool answered = false;
	if (head != NULL && !throttled) {
		answered = query_plugin_display_info(plugin, head, &pdi);
		g_display_info_last_decline_ns = answered ? 0 : now_ns;
	}
	if (answered &&
	    (!g_display_info_applied_valid || plugin_display_info_geometry_differs(&g_display_info_applied, &pdi))) {
		const struct xrt_plugin_display_info before = g_display_info_applied;
		const bool had_before = g_display_info_applied_valid;
		apply_plugin_display_info(info, head, plugin, &pdi);
		U_LOG_W(
		    "display info refreshed from plug-in after startup: %s -> %ux%u px, %.4f x %.4f m, "
		    "nominal=(%.4f, %.4f, %.4f) m, origin=(%d, %d) (iface=%s)",
		    had_before ? "geometry changed" : "startup query had failed, first real answer",
		    pdi.display_pixel_width, pdi.display_pixel_height, pdi.display_width_m, pdi.display_height_m,
		    pdi.nominal_viewer_x_m, pdi.nominal_viewer_y_m, pdi.nominal_viewer_z_m,
		    (int)pdi.display_screen_left, (int)pdi.display_screen_top, plugin->id ? plugin->id : "?");
		if (had_before) {
			U_LOG_W("  previous: %ux%u px, %.4f x %.4f m, nominal=(%.4f, %.4f, %.4f) m, origin=(%d, %d)",
			        before.display_pixel_width, before.display_pixel_height, before.display_width_m,
			        before.display_height_m, before.nominal_viewer_x_m, before.nominal_viewer_y_m,
			        before.nominal_viewer_z_m, (int)before.display_screen_left,
			        (int)before.display_screen_top);
		}
		applied = true;
	}
	enum display_info_refresh_result result = DISPLAY_INFO_REFRESH_UNKNOWN;
	if (applied) {
		result = DISPLAY_INFO_REFRESH_APPLIED;
	} else if (g_display_info_applied_valid) {
		result = DISPLAY_INFO_REFRESH_UNCHANGED;
	}

	return result;
}

/*!
 * Installed on @ref xrt_system_compositor_info::refresh_display_processors so a
 * long-lived service-mode compositor can pick up a vendor plug-in registered
 * AFTER the service started (issue #342), and display geometry the plug-in
 * could only report after startup (panel identified late). Invoked once per
 * client connect (before the IPC shared-memory snapshot of the head's mode
 * table), once per per-client compositor create, before any DP-factory read,
 * and at ~1 Hz from the IPC server's main loop while the display info is still
 * unknown (#1721 — so a client that connected before identification is not
 * the last one to ever ask); cheap when nothing changed. See ADR-020 /
 * `target_plugin_refresh_active`.
 */
static void
refresh_display_processors_impl(struct xrt_system_compositor_info *info, bool world_event);

static bool
publish_screens_if_hotplug_info_locked(const struct xrt_system_compositor_info *info);

static void
viewer_settings_recheck_locked(const struct xrt_system_compositor_info *info);

static void
refresh_display_processors_cb(struct xrt_system_compositor_info *info)
{
	refresh_display_processors_impl(info, false);
}

/*!
 * Shared body of @ref refresh_display_processors_cb and
 * @ref refresh_display_processors_world_cb. A @p world_event refresh (a display
 * was plugged / unplugged / reconfigured — ADR-045 R-c, ADR-051 D6) always
 * re-resolves the per-monitor registry and the panel desktop rect and publishes
 * the screen table; the client-event refresh keeps its cheap path.
 */
static void
refresh_display_processors_impl(struct xrt_system_compositor_info *info, bool world_event)
{
	// refresh_active signals a swap through its return value only: it hands
	// back the unchanged current iface, or the newly loaded one (the previous
	// DLL is leaked, never unmapped, so the pointers cannot alias).
	const struct xrt_plugin_iface *before = target_plugin_get_active();
	const struct xrt_plugin_iface *plugin = target_plugin_refresh_active();
	const bool swapped = plugin != before;
	if (swapped && before != NULL && !info->head_device_stale) {
		// ADR-045 complete adoption: the weaving DP and display info switch
		// below, but the head device the system was built on (its rendering
		// modes, eye tracking, pose binding) belongs to the previous plug-in
		// and is referenced by the system compositor and every client's
		// shared-memory snapshot — it cannot be replaced under them. Flag it;
		// the service restarts once it is idle so the next client gets a
		// system built on the new plug-in end to end.
		info->head_device_stale = true;
		U_LOG_W(
		    "plug-in adoption: '%s' -> '%s' — weaving DP and display info follow now; the head device (modes, "
		    "eye tracking) is still the previous plug-in's until the service restarts (when no client is "
		    "connected).",
		    before->id ? before->id : "?", plugin->id ? plugin->id : "?");
	}
	fill_dp_factories_from_plugin(info, plugin);

	// One critical section for the display info, the per-monitor registry
	// and the desktop rect: t_instance_enumerate_displays (multi-screen M1)
	// reads all three under this mutex, and two client connects run this
	// callback concurrently. Lock order: g_display_info_mutex, then the
	// loader's g_refresh_mutex (taken inside build_dp_registry's resolver and
	// target_plugin_note_active_panel) — never the reverse.
	const bool locked = g_display_info_mutex_initialized;
	if (locked) {
		os_mutex_lock(&g_display_info_mutex);
	}
	const enum display_info_refresh_result refreshed = refresh_display_info_from_plugin(info, plugin);
	// #1721/#1722: while the panel is still unidentified this runs once a
	// second from the IPC main loop, and a registry rebuild is not free — it
	// re-enumerates the monitors and round-trips every plug-in's
	// probe_displays, where vendor plug-ins log (335 WARN lines in 62 s on
	// hardware). Declined again with no new plug-in = nothing to re-resolve
	// against; the registry from instance create still stands. Known geometry
	// (client connect / compositor create, #342) keeps rebuilding as before.
	//
	// A world event is the exception: the monitor list itself moved, so the
	// registry (EDID claims) and the desktop rect are re-resolved whatever the
	// active plug-in answered — otherwise a screen unplugged while the active
	// plug-in declines keeps its stale claim row in every screen list.
	if (!swapped && refreshed == DISPLAY_INFO_REFRESH_UNKNOWN && !world_event) {
		// The scalars were just re-filled from the active plug-in.
		apply_default_screen_preference(info);
		if (locked) {
			viewer_settings_recheck_locked(info);
			os_mutex_unlock(&g_display_info_mutex);
		}
		return;
	}
	// Rebuild the per-monitor registry too — refresh_active invalidates the
	// loader's source cache on a swap, so this re-resolves against the new
	// winner (#69 / ADR-015).
	build_dp_registry(info);
	// New geometry means a new panel rect / device name for apps (#1301) —
	// same order as instance create: apply, registry, then the desktop rect.
	if (refreshed == DISPLAY_INFO_REFRESH_APPLIED || world_event) {
		fill_display_desktop_info(info);
	}
	apply_default_screen_preference(info);
	if (world_event && locked) {
		// Same publication as the hotplug sweep: bump the display-topology
		// generation (and log the table) iff the screen list changed.
		(void)publish_screens_if_hotplug_info_locked(info);
	}
	if (locked) {
		viewer_settings_recheck_locked(info);
		os_mutex_unlock(&g_display_info_mutex);
	}
}

/*
 *
 * Display hotplug (ADR-047 Amendment 8): the live claim sweep.
 *
 * The per-monitor registry was built once, here, at system create. A worker
 * thread (target_display_hotplug) now re-runs the sweep when the OS reports a
 * display reconfiguration, when the monitor list's signature changes, or when
 * a plug-in asks (request_display_rescan): re-enumerate the monitors, load
 * the plug-ins that are not claim sources yet (a vendor plug-in that declined
 * at instance create), re-resolve every monitor's winner, re-resolve the panel
 * desktop rect, and publish. The active plug-in, the head device and the
 * session's own DP do NOT change (ADR-045 D3, no live swap): a hotplugged
 * panel reaches a running session as a screen with its own segment DP.
 *
 * Publication: the whole rewrite happens under g_display_info_mutex (the lock
 * t_instance_enumerate_displays / t_instance_get_display_snapshot read under),
 * and the generation is bumped — under its own small lock, so the per-frame
 * read in every session never waits on a sweep — only when the screen list a
 * snapshot would return actually changed. Sessions poll the generation once
 * per frame and re-push the screens (one snapshot) when it moved.
 *
 */

static struct target_display_hotplug *g_hotplug = NULL;
//! The info the sweep rewrites (the system compositor's own); NULL once it is destroyed.
static struct xrt_system_compositor_info *g_hotplug_info = NULL;
//! The screen list last published (what the current generation describes).
static struct xrt_screen_list g_published_screens;
//! The display-topology generation: 0 = no system; 1 = as created; +1 per published change.
static uint64_t g_display_generation = 0;
static pthread_mutex_t g_generation_lock = PTHREAD_MUTEX_INITIALIZER;
//! The system compositor's own destroy, wrapped so the sweep stops before the info dies.
static void (*g_syscomp_destroy_orig)(struct xrt_system_compositor *xsysc) = NULL;

static uint64_t
display_generation_read(void)
{
	pthread_mutex_lock(&g_generation_lock);
	const uint64_t g = g_display_generation;
	pthread_mutex_unlock(&g_generation_lock);
	return g;
}

/*!
 * Build the list a snapshot returns now; if it differs from the published one,
 * publish it and bump the generation. Caller holds g_display_info_mutex.
 */
static bool
publish_screens_locked(const struct xrt_system_compositor_info *info, bool initial)
{
	struct xrt_screen_list *now = U_TYPED_CALLOC(struct xrt_screen_list);
	if (now == NULL) {
		return false;
	}
	struct target_screens_system sys;
	target_screens_system_from_info(info, &sys);
	target_screens_build(&info->dp_registry, info->active_plugin_id, &sys, now);

	bool changed = false;
	struct target_screens_change c;
	if (!initial) {
		changed = target_screens_compare(&g_published_screens, now, &c);
	}
	// ADR-054 N6 Part 2: the per-screen viewer sources of the new table (the
	// as-created one, or a new topology: a hotplugged EXTERNAL_OK screen takes
	// the provider, a tracking one keeps its own; the primary stays as
	// created), THEN (ADR-047 Amendment 10) every screen's own mode table,
	// re-read on every publish (a hotplugged screen brings its list; a
	// re-claim swaps it), whose per-entry tracked flags read those decisions.
	// Both before the generation moves, so a session that re-tables on the new
	// generation reads the new tables.
	target_screen_modes_publish_with_viewers(now, &info->dp_registry, g_display_info_head, initial, changed);

	if (initial) {
		g_published_screens = *now;
		pthread_mutex_lock(&g_generation_lock);
		g_display_generation = 1;
		pthread_mutex_unlock(&g_generation_lock);
	} else {
		if (changed) {
			char line[1024];
			target_screens_change_format(&g_published_screens, now, line, sizeof(line));
			pthread_mutex_lock(&g_generation_lock);
			const uint64_t gen = ++g_display_generation;
			pthread_mutex_unlock(&g_generation_lock);
			U_LOG_W(
			    "display hotplug: screen table generation %llu — %u screen(s) (+%u -%u, %u re-claimed, %u "
			    "moved, %u claim-level, %u other): %s",
			    (unsigned long long)gen, now->count, c.added, c.removed, c.claimant_changed,
			    c.geometry_changed, c.claim_changed, c.other_changed, line);
			for (uint32_t i = 0; i < now->count && i < XRT_SCREEN_LIST_MAX; i++) {
				const struct xrt_screen *sc = &now->screens[i];
				U_LOG_W(
				    "display hotplug:   [%u] 0x%016llx '%s' %d,%d %ux%u (native %ux%u, x%.2f) -> '%s' "
				    "confidence=%u%s",
				    i, (unsigned long long)sc->id, sc->device_name, sc->desktop_left, sc->desktop_top,
				    sc->desktop_width, sc->desktop_height, sc->native_width, sc->native_height,
				    (double)sc->desktop_scale, sc->plugin_id, sc->confidence,
				    (sc->flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) != 0 ? " (system default)" : "");
			}
			g_published_screens = *now;
			// ADR-047 Amendment 10 / ADR-066 C2: a screen that arrived after
			// the instance was sized and does not fit its worst case is
			// clamped and resampled for running apps (recreation is C2, a
			// later stage); status reports its entries as restart_app.
			if (g_instance_worst.valid) {
				struct u_screen_mode_table *tbl = calloc(1, sizeof(*tbl));
				for (uint32_t i = 0; tbl != NULL && i < now->count && i < XRT_SCREEN_LIST_MAX; i++) {
					if (u_screen_modes_get(now->screens[i].id, tbl) && tbl->sized &&
					    !u_screen_modes_table_fits(tbl, g_instance_worst.atlas_w,
					                               g_instance_worst.atlas_h)) {
						U_LOG_W(
						    "display hotplug: screen 0x%016llx '%s' needs a larger atlas than "
						    "this "
						    "instance was sized for (%ux%u): running apps see it clamped and "
						    "resampled until they restart (applies: restart_app; ADR-066 C2 is "
						    "a "
						    "later stage)",
						    (unsigned long long)now->screens[i].id, now->screens[i].key,
						    g_instance_worst.atlas_w, g_instance_worst.atlas_h);
					}
				}
				free(tbl);
			}
		} else if (c.metadata_changed != 0) {
			// Only an EDID physical size was refined (macOS: IOKit publishes
			// the EDID blob ~0.5-1 s after CoreGraphics lists the monitor).
			// Not a new generation — that would make every live session
			// re-table and rebuild its segment DPs for nothing — but the
			// baseline follows, so the next sweep compares against it.
			char line[1024];
			target_screens_change_format(&g_published_screens, now, line, sizeof(line));
			U_LOG_I("display hotplug: screen table unchanged (generation %llu kept): %s",
			        (unsigned long long)display_generation_read(), line);
			g_published_screens = *now;
		}
	}
	free(now);
	return changed;
}

//! The sweep (worker thread). Returns true when the published list changed.
static bool
hotplug_rebuild_cb(void *user, uint32_t sources, bool followup)
{
	(void)user;
	(void)sources;
	(void)followup;
	if (!g_display_info_mutex_initialized) {
		return false;
	}
	// The slow half runs WITHOUT g_display_info_mutex: plug-ins that were not
	// claim sources (declined at instance create: no panel then) are probed
	// again — existing sources are kept as they are — and every monitor is
	// resolved into a local registry. A vendor plug-in may wait here for its
	// service to describe a panel that just came up; screen-list readers do not.
	const uint32_t added = target_plugin_rescan_claim_sources();
	if (added > 0) {
		U_LOG_W("display hotplug: %u plug-in(s) newly loaded as display-claim source(s)", added);
	}
	struct xrt_dp_factory_registry *reg = U_TYPED_CALLOC(struct xrt_dp_factory_registry);
	if (reg == NULL) {
		return false;
	}
	resolve_dp_registry(reg);

	os_mutex_lock(&g_display_info_mutex);
	struct xrt_system_compositor_info *info = g_hotplug_info;
	if (info == NULL) {
		os_mutex_unlock(&g_display_info_mutex);
		free(reg);
		return false;
	}
	// Same order as system create: registry, desktop rect, per-screen preference.
	info->dp_registry = *reg;
	free(reg);
	fill_display_desktop_info(info);
	apply_default_screen_preference(info);
	const bool changed = publish_screens_locked(info, false);
	os_mutex_unlock(&g_display_info_mutex);
	return changed;
}

/*!
 * Publish the screen table for @p info when it is the info the sweep tracks
 * (the system compositor's own). Caller holds g_display_info_mutex.
 */
static bool
publish_screens_if_hotplug_info_locked(const struct xrt_system_compositor_info *info)
{
	if (info == NULL || info != g_hotplug_info) {
		return false;
	}
	return publish_screens_locked(info, false);
}

/*!
 * ADR-066 Part B: a per-screen viewer-tracking setting may have been written
 * since the last arbitration (`tracking set --screen`, whose DIAG re-probe
 * reloaded the stores before this refresh): re-run the per-screen
 * arbitration on the published table, so running sessions' views follow
 * within a frame. Cheap when the stores were not reloaded. Caller holds
 * g_display_info_mutex.
 */
static void
viewer_settings_recheck_locked(const struct xrt_system_compositor_info *info)
{
	if (info == NULL || info != g_hotplug_info) {
		return;
	}
	// The mode tables' per-entry tracked flags follow the new decisions.
	(void)target_screen_modes_viewer_settings_changed(&g_published_screens, &info->dp_registry,
	                                                  g_display_info_head);
}

/*!
 * Installed on @ref xrt_system_compositor_info::refresh_display_processors_world:
 * the service's display re-probe worker calls it for world events (Windows
 * WM_DISPLAYCHANGE / WM_DEVICECHANGE, desktop-Linux DRM hotplug, the fallback
 * timer). Debounced by the worker, so the unconditional registry rebuild is
 * rare.
 */
static void
refresh_display_processors_world_cb(struct xrt_system_compositor_info *info)
{
	refresh_display_processors_impl(info, true);
}

static void
t_syscomp_destroy_hook(struct xrt_system_compositor *xsysc)
{
	// Stop the sweep before the info it rewrites goes away.
	target_display_hotplug_stop(&g_hotplug);
	// ADR-054 N6 Part 2: stop the viewer-tracking provider (it restarts on demand for the next system).
	target_viewer_tracking_shutdown();
	if (g_display_info_mutex_initialized) {
		os_mutex_lock(&g_display_info_mutex);
	}
	if (xsysc != NULL && g_screens_info == &xsysc->info) {
		g_screens_info = NULL;
	}
	if (xsysc != NULL && g_hotplug_info == &xsysc->info) {
		g_hotplug_info = NULL;
	}
	// #2617: the head belongs to the system being torn down; a refresh after
	// this point must not query the plug-in about it.
	g_display_info_head = NULL;
	g_display_info_applied_valid = false;
	// ADR-047 Amendment 10: the per-screen tables and the worst case belong
	// to this system.
	g_instance_worst.valid = false;
	u_screen_modes_clear();
	u_screen_modes_set_instance_worst(0, 0);
	if (g_display_info_mutex_initialized) {
		os_mutex_unlock(&g_display_info_mutex);
	}
	pthread_mutex_lock(&g_generation_lock);
	g_display_generation = 0;
	pthread_mutex_unlock(&g_generation_lock);

	void (*orig)(struct xrt_system_compositor *) = g_syscomp_destroy_orig;
	g_syscomp_destroy_orig = NULL;
	if (orig != NULL) {
		orig(xsysc);
	}
}

/*!
 * Hook @p xsysc's destroy so the file statics that point into it
 * (g_screens_info, g_hotplug_info, g_display_info_head) are cleared and viewer
 * tracking is shut down when it goes away. Installed for every system
 * compositor, whether or not display hotplug runs: with hotplug off (Android,
 * DXR_DISPLAY_HOTPLUG=0) a second sequential XrInstance otherwise read the
 * first one's freed info (#2617). Returns true if this call installed it.
 */
static bool
syscomp_destroy_hook_install(struct xrt_system_compositor *xsysc)
{
	if (xsysc == NULL || xsysc->destroy == NULL || xsysc->destroy == t_syscomp_destroy_hook ||
	    g_syscomp_destroy_orig != NULL) {
		return false;
	}
	g_syscomp_destroy_orig = xsysc->destroy;
	xsysc->destroy = t_syscomp_destroy_hook;
	return true;
}

/*!
 * Publish the as-created screen table (generation 1) and start the sweep for
 * @p xsysc. Called once the system's registry and desktop rect are built, after
 * @ref syscomp_destroy_hook_install. The sweep only starts for the system whose
 * destroy the hook owns, since the hook is what stops it.
 */
static void
display_hotplug_begin(struct xrt_system_compositor *xsysc)
{
	if (xsysc == NULL || !g_display_info_mutex_initialized) {
		return;
	}
	os_mutex_lock(&g_display_info_mutex);
	g_hotplug_info = &xsysc->info;
	(void)publish_screens_locked(&xsysc->info, true);
	// ADR-047 Amendment 10 decision 1: size the instance over every claimed
	// screen (the per-dimension union), once, now that every screen's list is
	// known. apply_plugin_display_info keeps it from here on.
	{
		struct xrt_system_compositor_info *info = &xsysc->info;
		const uint32_t head_w = info->atlas_width_pixels, head_h = info->atlas_height_pixels;
		uint32_t aw = head_w, ah = head_h;
		uint32_t vw = info->worst_view_width_pixels, vh = info->worst_view_height_pixels;
		u_screen_modes_registry_union(&aw, &ah, &vw, &vh);
		g_instance_worst.valid = true;
		g_instance_worst.atlas_w = aw;
		g_instance_worst.atlas_h = ah;
		g_instance_worst.view_w = vw;
		g_instance_worst.view_h = vh;
		info->atlas_width_pixels = aw;
		info->atlas_height_pixels = ah;
		info->worst_view_width_pixels = vw;
		info->worst_view_height_pixels = vh;
		u_screen_modes_set_instance_worst(aw, ah);
		U_LOG_W(
		    "instance worst case over every claimed screen (ADR-047 Amendment 10): atlas %ux%u (the head "
		    "screen alone %ux%u), largest view %ux%u",
		    aw, ah, head_w, head_h, vw, vh);
	}
	// ADR-066 Part B: the primary's viewer-tracking setting is known now (its
	// screen key): recompose its advertisement before any session reads it.
	target_viewer_tracking_recompose(&xsysc->info, g_display_info_head);
	os_mutex_unlock(&g_display_info_mutex);

	if (g_hotplug == NULL && xsysc->destroy == t_syscomp_destroy_hook) {
		g_hotplug = target_display_hotplug_start(hotplug_rebuild_cb, NULL);
	}
}

/*!
 * `DXR_VK_FORCE_GPU=scanout` (#918 Phase 0, closes the #846 gap): resolve the
 * LUID of the adapter that owns the output the 3D panel is scanned out on, so
 * the Vulkan device selection down in aux_vk — which can see neither the
 * display-processor plug-in nor DXGI — has something to match against.
 *
 * This is the only layer that holds both halves: the plug-in's panel rect and
 * (on Windows) DXGI. The D3D side does the same resolution against the same
 * helper from `oxr_d3d.cpp`, where the rect is already on `xsysc->info`.
 *
 * Costs nothing unless the keyword is actually requested. Any failure to
 * resolve is exactly one WARN and a 0 return — the caller then leaves normal
 * selection in place, so a copied-around env var can never brick an app.
 *
 * @param pdi The plug-in's display info, or NULL if it could not be obtained.
 * @return the packed LUID, or 0 when not requested / not resolvable.
 */
static uint64_t
resolve_scanout_adapter_luid(const struct xrt_plugin_display_info *pdi)
{
	const char *val = getenv("DXR_VK_FORCE_GPU");
	if (val == NULL || strcmp(val, "scanout") != 0) {
		return 0;
	}

#ifdef XRT_OS_WINDOWS
	if (pdi == NULL || pdi->display_pixel_width == 0 || pdi->display_pixel_height == 0) {
		U_LOG_W("DXR_VK_FORCE_GPU=scanout: no panel dimensions from the display processor — ignoring");
		return 0;
	}

	uint64_t luid = 0;
	if (!d3d_scanout_adapter_luid(pdi->display_screen_left, pdi->display_screen_top, pdi->display_pixel_width,
	                              pdi->display_pixel_height, &luid) ||
	    luid == 0) {
		U_LOG_W(
		    "DXR_VK_FORCE_GPU=scanout: could not resolve the panel's scanout adapter "
		    "(panel %ux%u at %d,%d) — ignoring",
		    pdi->display_pixel_width, pdi->display_pixel_height, (int)pdi->display_screen_left,
		    (int)pdi->display_screen_top);
		return 0;
	}

	U_LOG_W("DXR_VK_FORCE_GPU=scanout: panel scans out on adapter LUID=%08lx:%08lx", (unsigned long)(luid >> 32),
	        (unsigned long)(luid & 0xffffffffu));
	return luid;
#else
	// Windows-only semantics; env_forced_gpu_index() emits the one WARN.
	(void)pdi;
	return 0;
#endif
}

/*!
 * ADR-037 §2 (#918): resolve the LUID of the adapter the runtime's capability
 * ranking chose to RENDER on, so the Vulkan device selection down in aux_vk —
 * which can see neither the display-processor plug-in nor DXGI — has something
 * to rank against besides its own `device_type_priority()`.
 *
 * Same layering argument as @ref resolve_scanout_adapter_luid above, and the
 * same one-WARN-then-fall-back failure policy: a machine we cannot read cannot
 * be allowed to break device selection. Unlike the scanout resolve, this one
 * runs unconditionally on Windows — it is policy, not an override, and the
 * resolver memoizes its only expensive step so the cost is paid once.
 *
 * @param pdi The plug-in's display info, or NULL if it could not be obtained.
 *        Only `DXR_D3D_FORCE_GPU=scanout` needs it; the ranking does not.
 * @return the packed LUID, or 0 when not resolvable.
 */
static uint64_t
resolve_render_adapter_luid(const struct xrt_plugin_display_info *pdi)
{
#ifdef XRT_OS_WINDOWS
	uint64_t luid = 0;
	const char *provenance = NULL;
	int32_t left = pdi != NULL ? pdi->display_screen_left : 0;
	int32_t top = pdi != NULL ? pdi->display_screen_top : 0;
	uint32_t width = pdi != NULL ? pdi->display_pixel_width : 0;
	uint32_t height = pdi != NULL ? pdi->display_pixel_height : 0;

	if (!d3d_render_adapter_luid(left, top, width, height, &luid, &provenance) || luid == 0) {
		U_LOG_W("ADR-037: could not resolve a render adapter — Vulkan keeps its device-type priority");
		return 0;
	}

	U_LOG_W("ADR-037 render adapter for Vulkan selection: LUID=%08lx:%08lx (%s)", (unsigned long)(luid >> 32),
	        (unsigned long)(luid & 0xffffffffu), provenance != NULL ? provenance : "unknown");
	return luid;
#else
	// No DXGI, no LUIDs: aux_vk's own ranking is the only answer there is.
	(void)pdi;
	return 0;
#endif
}

/*!
 * Fill the panel's desktop rect + device name for the panel the display
 * processor described (#1301).
 *
 * The plug-in's `display_screen_left/top` identifies the monitor when it is
 * reported; this widens it to the full rect apps need for `SetWindowPos`, plus
 * the device name they need to re-resolve the monitor after a hotplug or
 * arrangement change.
 *
 * When no position is reported — sim_display expressing no preference, and
 * LeiaSR on Linux, whose `srDisplayGetLocation()` identifies the panel by EDID
 * physical size and returns a (0,0) origin under a Wayland compositor — the
 * resolver matches on the panel's size instead, because a 3D panel is a SECOND
 * monitor on every real rig and "fall back to the primary" would silently pick
 * the laptop screen. @ref os_display_desktop_info_for_panel owns those rules;
 * this function feeds it the plug-in's numbers and reports which rule fired.
 *
 * `display_desktop_rect_is_panel` remains the honesty flag and keeps its exact
 * meaning: the resolved monitor's current mode EQUALS the panel's reported
 * native resolution, so the rect is 1:1 and weaving into it can be
 * phase-correct.
 *
 * On a size match this function also becomes the AUTHORITY on the panel's
 * origin, overriding the plug-in's (0, 0) — see the comment at the assignment
 * for why a wrong origin is worse than an unknown one.
 *
 * Before any of that, the active plug-in's own per-monitor claim (the
 * registry `build_dp_registry` just resolved) is consulted — the claim rule,
 * displayxr-leia-plugin#430: a plug-in that identified its panel through
 * `probe_displays` but could not report an origin from `get_display_info`
 * used to get the primary monitor on Windows, which has no enumeration for
 * the size rules. Callers must build the registry first.
 */
#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * The 2026-11-30 incident made loud: the socket-activated `displayxr.service`
 * user unit inherits the systemd user manager's environment, which had lost
 * DISPLAY and WAYLAND_DISPLAY. The X11 resolver then had nothing to ask, the
 * panel origin stayed at the plug-in's (0, 0) for a panel at x = 3456, and the
 * weave engine painted parallax without depth — with no line anywhere saying
 * why. The resolver now falls back to the compositor's layout (Mutter
 * DisplayConfig, aux_os); this says, once, that it had to and how to fix the
 * environment, and whether the fallback found the panel.
 */
static void
warn_session_display_env_once(bool resolved, const struct os_display_desktop_info *desktop)
{
	static bool warned = false;
	if (warned) {
		return;
	}
	struct os_display_session_env env;
	os_display_session_env_read(&env);
	const bool from_compositor = resolved && desktop->rect_source == OS_DISPLAY_RECT_SOURCE_COMPOSITOR;
	if (env.have_x11 && !from_compositor) {
		return; // the X11 resolver ran (or failed for a reason the env cannot fix)
	}
	warned = true;

	char cause[160];
	if (!env.have_x11) {
		(void)snprintf(cause, sizeof(cause), "This process's environment has no %s", env.missing);
	} else {
		(void)snprintf(cause, sizeof(cause), "The X11 display '%s' did not answer", getenv("DISPLAY"));
	}
	char outcome[256];
	if (from_compositor) {
		(void)snprintf(outcome, sizeof(outcome),
		               "the panel rect came from the compositor's layout instead (Mutter DisplayConfig): "
		               "'%s' %ux%u at (%d, %d)",
		               desktop->device_name[0] != '\0' ? desktop->device_name : "?", desktop->width,
		               desktop->height, (int)desktop->left, (int)desktop->top);
	} else {
		(void)snprintf(outcome, sizeof(outcome),
		               "the compositor fallback (Mutter DisplayConfig on the session bus) found no monitors "
		               "either, so the panel origin is UNRESOLVED and window placement, the weave phase and "
		               "every window's Kooima offset on the panel will be wrong");
	}
	U_LOG_W(
	    "%s, so there is no X11 desktop to read the 3D panel's position from; %s. If this is the "
	    "displayxr.service user unit, fix its environment: `systemctl --user import-environment DISPLAY "
	    "WAYLAND_DISPLAY` then `systemctl --user restart displayxr.service`.",
	    cause, outcome);
}
#endif

static void
fill_display_desktop_info(struct xrt_system_compositor_info *info)
{
	struct os_display_desktop_info desktop = {0};
	struct os_display_panel_match match = {0};
	// The origin the PLUG-IN reported, not info->display_screen_left: this
	// function overwrites that field below with the resolver's answer, so on a
	// re-resolve (a world event — a hotplug, a live display-scale or
	// arrangement change, #2251) the field holds the PREVIOUS layout's panel
	// origin. Fed back as the hint it reads as a reported position, flips the
	// rule to ORIGIN (nearest monitor to a stale point: after a laptop-scale
	// change that is the laptop, or the panel by luck) and is never corrected.
	// The plug-in's own answer re-runs exactly the rule instance create ran.
	const bool have_plugin_origin = g_display_info_applied_valid;
	const int32_t plugin_left =
	    have_plugin_origin ? g_display_info_applied.display_screen_left : info->display_screen_left;
	const int32_t plugin_top =
	    have_plugin_origin ? g_display_info_applied.display_screen_top : info->display_screen_top;
	// Only the plug-in's own answer can vouch for (0, 0) (#2577); the
	// fallback above is the published field, which says nothing about it.
	const bool plugin_origin_valid = have_plugin_origin && (g_display_info_applied.display_flags &
	                                                        XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID) != 0;
	const struct os_display_panel_hint hint = {
	    .screen_left = plugin_left,
	    .screen_top = plugin_top,
	    .pixel_width = info->display_pixel_width,
	    .pixel_height = info->display_pixel_height,
	    .width_m = info->display_width_m,
	    .height_m = info->display_height_m,
	    .origin_valid = plugin_origin_valid,
	};

	// The claim rule first (displayxr-leia-plugin#430): the monitor the
	// active plug-in's own probe_displays claimed — the per-screen registry
	// every screen list, the Dashboard and the segment DPs are built from —
	// resolved by OS identity. It fires when the plug-in reported no origin
	// (which on Windows used to go straight to the primary monitor, since
	// Windows has no enumeration for the size rules), or reported one that
	// lands on none of its claimed monitors while one of them is VERIFIED.
	// An origin that agrees with a claim keeps the origin rule untouched.
	bool claim_overrides_origin = false;
	bool resolved = false;
	uint64_t claim_monitor_id = 0;
	const bool same_plugin =
	    strncmp(g_panel_claim_plugin, info->active_plugin_id, sizeof(g_panel_claim_plugin)) == 0;
	// #2305: on a re-resolve the monitor the rect is already on stays the pick
	// while the active plug-in still claims it (a second claimed panel plugged
	// in must not move the rect off the one a live session's DP weaves).
	const uint64_t incumbent = same_plugin ? g_panel_claim_monitor_id : 0;
	const bool claim_resolved =
	    target_screens_panel_from_claims_ex(&info->dp_registry, info->active_plugin_id, &hint, incumbent, &desktop,
	                                        &claim_overrides_origin, &claim_monitor_id);
	// The claim rule also declines when the plug-in's origin agrees with one of
	// its claims; after a claim-rule pick that is the panel coming back (under
	// a new, position-derived id on Windows), not the claim going away.
	const bool claimed_at_origin =
	    !claim_resolved && incumbent != 0 &&
	    target_screens_panel_claimed_at_origin(&info->dp_registry, info->active_plugin_id, &hint, incumbent);
	const enum target_panel_reresolve decision =
	    target_screens_panel_reresolve_decide(g_panel_claim_monitor_id, same_plugin, claim_resolved, claimed_at_origin);
	switch (decision) {
	case TARGET_PANEL_TAKE_CLAIM:
		match.rule = OS_DISPLAY_DESKTOP_RULE_CLAIM;
		resolved = true;
		g_panel_claim_monitor_id = claim_monitor_id;
		(void)snprintf(g_panel_claim_plugin, sizeof(g_panel_claim_plugin), "%s", info->active_plugin_id);
		if (g_panel_kept_logged) {
			U_LOG_W("Panel rect: '%s' claims a monitor again (0x%016llx) — re-resolving the panel rect.",
			        info->active_plugin_id, (unsigned long long)claim_monitor_id);
			g_panel_kept_logged = false;
		}
		break;
	case TARGET_PANEL_KEEP_PREVIOUS:
		// The claimed panel is gone (unplugged, its service restarting, a
		// cable blink): the origin / primary rules would hand the panel rect
		// to the nearest monitor — possibly a virtual one in its place. Keep
		// the last rect; the claim's return re-resolves it.
		if (!g_panel_kept_logged) {
			U_LOG_W(
			    "Panel rect: '%s' no longer claims monitor 0x%016llx (unplugged / not ready) — keeping the "
			    "last panel rect (%d, %d) %ux%u on '%s' instead of falling back to the origin / primary "
			    "rule "
			    "(#2305).",
			    info->active_plugin_id, (unsigned long long)g_panel_claim_monitor_id,
			    (int)info->display_screen_left, (int)info->display_screen_top, info->display_desktop_width,
			    info->display_desktop_height, info->display_device_name);
			g_panel_kept_logged = true;
		}
		return;
	case TARGET_PANEL_TAKE_FALLBACK:
	default:
		if (claimed_at_origin) {
			U_LOG_W(
			    "Panel rect: '%s' claims the monitor at its reported origin (%d, %d) again (the last pick, "
			    "0x%016llx, is gone) — re-resolving the panel rect by the origin rule (#2305).",
			    info->active_plugin_id, (int)plugin_left, (int)plugin_top,
			    (unsigned long long)g_panel_claim_monitor_id);
			g_panel_kept_logged = false;
		}
		g_panel_claim_monitor_id = 0;
		g_panel_claim_plugin[0] = '\0';
		resolved = os_display_desktop_info_for_panel(&hint, &desktop, &match);
		break;
	}

#ifdef XRT_OS_LINUX_DESKTOP
	warn_session_display_env_once(resolved, &desktop);
#endif

	if (!resolved) {
		// No implementation on this platform, or the query failed. Leave the
		// zeroed defaults, which XR_DXR_display_info defines as "unknown".
		//
		// The origin, though, is whatever the plug-in reported — and a
		// plug-in that could not place its panel reports (0, 0). Never let
		// that pass silently: the weave engine and window placement take it
		// as the panel's position (the 2026-11-30 incident: a panel at
		// x = 3456 weaved as if at 0). One WARN per distinct origin, when
		// the plug-in did not vouch for it. Android has no desktop and no
		// resolver at all; its stub answer is not news.
#ifndef XRT_OS_ANDROID
		static bool warned_unresolved = false;
		static int32_t warned_left = 0, warned_top = 0;
		const bool warn_now = !plugin_origin_valid &&
		                      (!warned_unresolved || warned_left != plugin_left || warned_top != plugin_top);
#else
		const bool warn_now = false;
#endif
		if (warn_now) {
#ifndef XRT_OS_ANDROID
			warned_unresolved = true;
			warned_left = plugin_left;
			warned_top = plugin_top;
#endif
			U_LOG_W(
			    "Panel desktop rect UNRESOLVED: no placement source answered, so the plug-in's UNVERIFIED "
			    "origin (%d, %d) stands. Window placement, the weave present origin and per-window Kooima "
			    "offsets all assume it; apps get an 'unknown' desktop rect.",
			    (int)plugin_left, (int)plugin_top);
		} else {
			U_LOG_I("Panel desktop rect unavailable for origin (%d, %d); apps get 'unknown'.",
			        (int)info->display_screen_left, (int)info->display_screen_top);
		}
		return;
	}

	info->display_desktop_width = desktop.width;
	info->display_desktop_height = desktop.height;
	info->display_is_primary = desktop.is_primary;
	info->display_desktop_native_width = desktop.native_width;
	info->display_desktop_native_height = desktop.native_height;
	info->display_desktop_scale = (float)desktop.scale;

	(void)snprintf(info->display_device_name, sizeof(info->display_device_name), "%s", desktop.device_name);

	// Compare in the CALLER's DPI space, not the physical one: the plug-in is a
	// DLL and reports panel dims through whatever awareness its host declared,
	// so under a DPI-unaware host (a game engine's player, say) it reports
	// VIRTUALISED dims. Checking those against the physical rect would fail on
	// every box at non-100% scaling and wrongly claim the panel was not found.
	info->display_desktop_rect_is_panel = info->display_pixel_width > 0 && info->display_pixel_height > 0 &&
	                                      desktop.width_in_caller_dpi == info->display_pixel_width &&
	                                      desktop.height_in_caller_dpi == info->display_pixel_height;

	// The published origin.
	//
	// Under the ORIGIN rule this is the old snap-to-rect: the resolver may have
	// landed on the NEAREST monitor, so the rect's own top-left is what apps
	// can place against, not the point we asked about. Windows always takes
	// this branch and its outcome is unchanged.
	//
	// Under the size-match rule it is the runtime asserting placement
	// authority (ADR-033) over a plug-in that could not have it. The Leia
	// plug-in resolves its panel's desktop position from EDID via RandR, but
	// XWayland's RandR emulation publishes no EDID property, so the lookup
	// fails and it reports (0, 0) — and the compositor then computes the
	// present origin as `window_screen_left - display_screen_left`, which for
	// a window on a panel at x=3456 yields ox≈3456 on a 3840-wide panel:
	// wrong weave phase AND a phantom lateral eye offset. We know where the
	// panel is; the plug-in does not, so we publish what we know.
	//
	// Never on the primary fallback: there the rect origin IS the desktop
	// origin, so the assignment would be a no-op dressed as a decision.
	//
	// The connector rule (#1831) earns the same authority with or without a
	// 1:1 rect: it identified the panel by the mode its connector is running,
	// so the rect's origin IS the panel's origin in the placement space even
	// when that space is scaled — and an app that cannot weave there still
	// belongs on the panel, not on the laptop.
	const bool origin_from_plugin = match.rule == OS_DISPLAY_DESKTOP_RULE_ORIGIN;
	//
	// The claim rule earns it too, for the same reason as the connector rule:
	// the monitor was identified (by the plug-in's own claim, resolved by OS
	// identity), so its origin IS the panel's, whatever the plug-in reported.
	const bool origin_from_size_match =
	    (match.rule == OS_DISPLAY_DESKTOP_RULE_PIXEL_MATCH && info->display_desktop_rect_is_panel) ||
	    match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE || match.rule == OS_DISPLAY_DESKTOP_RULE_CLAIM;

	if (origin_from_size_match &&
	    (desktop.left != info->display_screen_left || desktop.top != info->display_screen_top)) {
		U_LOG_W(
		    "Plug-in reported panel origin (%d, %d); the desktop resolver found the panel at "
		    "(%d, %d) on '%s' by %s — using that. Window placement and the weave present "
		    "origin both follow the resolver.",
		    (int)plugin_left, (int)plugin_top, (int)desktop.left, (int)desktop.top,
		    desktop.device_name[0] != '\0' ? desktop.device_name : "?",
		    match.rule == OS_DISPLAY_DESKTOP_RULE_CLAIM
		        ? (claim_overrides_origin ? "the plug-in's VERIFIED display claim (its origin is on no "
		                                    "monitor it claims)"
		                                  : "the plug-in's display claim")
		    : match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE ? "its connector's mode"
		                                                           : "size");
	}

	if (origin_from_plugin || origin_from_size_match) {
		info->display_screen_left = desktop.left;
		info->display_screen_top = desktop.top;
	}

	// The device mode behind the rect, when the platform knows it — the one
	// number that tells "this rect is the panel, scaled" from "this rect is
	// some other monitor".
	char device_mode[96] = "";
	if (desktop.native_width > 0 && desktop.native_height > 0) {
		char scale_str[32] = "";
		if (desktop.scale > 0.0) {
			(void)snprintf(scale_str, sizeof(scale_str), " at %.0f%%", desktop.scale * 100.0);
		}
		(void)snprintf(device_mode, sizeof(device_mode), "; connector mode %ux%u%s (%s)", desktop.native_width,
		               desktop.native_height, scale_str, os_display_native_source_str(desktop.native_source));
	}

	const int one_to_one = os_display_desktop_info_is_1to1(&desktop);
	char line[512];
	(void)snprintf(line, sizeof(line), "XR_DXR_display_info panel rect: %ux%u at (%d, %d) on '%s'%s [rule: %s]%s%s",
	               desktop.width, desktop.height, (int)desktop.left, (int)desktop.top,
	               desktop.device_name[0] != '\0' ? desktop.device_name : "?",
	               desktop.is_primary ? ", primary" : "", os_display_desktop_rule_str(match.rule), device_mode,
	               info->display_desktop_rect_is_panel ? ""
	               : (match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE && one_to_one == 0)
	                   ? " (panel identified; its X11 rect is not device pixels — X11 windows there are resampled)"
	                   : " (size != panel native — not panel-confirmed)");
	// One WARN per distinct answer: world-event re-resolves (a hotplug, a live
	// display-scale change and its follow-up, #2251) repeat it unchanged.
	static char last_line[sizeof(line)] = "";
	const bool line_changed = strcmp(line, last_line) != 0;
	if (line_changed) {
		(void)snprintf(last_line, sizeof(last_line), "%s", line);
		U_LOG_W("%s", line);
	} else {
		U_LOG_I("%s (unchanged)", line);
	}

	// Two monitors matched the panel's pixel size, so the pick was a
	// tie-break (closest physical size, else the non-primary one) rather than
	// a deduction. Say so once, at init: it is the one case where the rect
	// above could be the wrong monitor while still looking confident.
	if (line_changed &&
	    (match.rule == OS_DISPLAY_DESKTOP_RULE_PIXEL_MATCH ||
	     match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE) &&
	    match.candidate_count > 1) {
		U_LOG_W(
		    "Panel selection was AMBIGUOUS: %u of %u monitors are %ux%u — picked '%s'. "
		    "A plug-in that reports its panel origin would settle this.",
		    match.candidate_count, match.monitor_count, info->display_pixel_width, info->display_pixel_height,
		    desktop.device_name[0] != '\0' ? desktop.device_name : "?");
	}
}

static bool
head_screen_mode_choice(struct xrt_device *xdev, char *out_name, size_t cap, uint32_t *out_source);

static xrt_result_t
t_instance_create_system(struct xrt_instance *xinst,
                         struct xrt_system **out_xsys,
                         struct xrt_system_devices **out_xsysd,
                         struct xrt_space_overseer **out_xso,
                         struct xrt_system_compositor **out_xsysc)
{
	XRT_TRACE_MARKER();

	assert(out_xsys != NULL);
	assert(*out_xsys == NULL);
	assert(out_xsysd != NULL);
	assert(*out_xsysd == NULL);
	assert(out_xso != NULL);
	assert(*out_xso == NULL);
	assert(out_xsysc == NULL || *out_xsysc == NULL);

	struct u_system *usys = NULL;
	struct xrt_system_compositor *xsysc = NULL;
	struct xrt_space_overseer *xso = NULL;
	struct xrt_system_devices *xsysd = NULL;
	xrt_result_t xret = XRT_SUCCESS;

	usys = u_system_create();
	assert(usys != NULL); // Should never fail.

	xret = u_system_devices_create_from_prober( //
	    xinst,                                  // xinst
	    &usys->broadcast,                       // broadcast
	    &xsysd,                                 // out_xsysd
	    &xso);                                  // out_xso
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	// ADR-065: a display driver's run-time table is [0] = 2D, [1] = 3D. Enforced
	// here, once, before anything reads the head's table: the compositor below
	// (tile layout, V-key toggle), the IPC shared-memory copy, oxr's system
	// view count (hmd->view_count, recomputed by the trim). A longer table is
	// trimmed with one WARN naming the driver.
	// ADR-066 C1: no per-screen 3D-mode resolver until THIS system has
	// published its screens below (a previous instance's are gone).
	u_rendering_modes_set_choice_resolver(NULL);
	if (xsysd->static_roles.head != NULL) {
		const struct xrt_plugin_iface *tm_plugin = target_plugin_get_active();
		(void)u_device_enforce_two_rendering_modes(xsysd->static_roles.head,
		                                           (tm_plugin != NULL) ? tm_plugin->id : NULL);
		// ADR-065 Amendment 1: the runtime, not the driver, picks the start
		// mode of an app that does not ask: slot 1. Once, here; never on the
		// display-info refresh path below.
		(void)u_device_rendering_modes_apply_start_slot(xsysd->static_roles.head,
		                                                (tm_plugin != NULL) ? tm_plugin->id : NULL);
	}

	// Early out if we only want devices.
	if (out_xsysc == NULL) {
		goto out;
	}

	struct xrt_device *head = xsysd->static_roles.head;
	U_LOG_W("System head device: '%s'", head->str);
	u_system_fill_properties(usys, head->str);

	bool use_null = debug_get_bool_option_use_null();

	// Source the panel refresh from the active plug-in BEFORE creating the
	// compositor — the null compositor seeds its frame pacer once at create
	// (the DP plug-in owns present/weave on this path, so there's no swapchain
	// vblank to read). 0/unknown from the plug-in (or no plug-in) falls back to
	// 60 Hz, NOT the null compositor's own 20 FPS placeholder which used to cap
	// xrWaitFrame far below the panel + the ~10 ms/frame app workload (#263
	// dropped the old in-proc leia_edid refresh query). get_display_info is
	// idempotent + cheap; it's called again below to populate the full info.
	float sr_refresh_rate_hz = 60.0f;
	// DXR_VK_FORCE_GPU=scanout (#918 Phase 0): the panel rect is only knowable
	// here — aux_vk sees neither the plug-in nor DXGI — so resolve the scanout
	// adapter's LUID now and hand it to the compositor's Vulkan bundle. Zero
	// unless the keyword is actually asked for, so the DXGI walk costs nothing
	// in the normal case.
	uint64_t scanout_adapter_luid = 0;
	uint64_t render_adapter_luid = 0;
	// The head panel's origin as the plug-in reports it, for the service
	// compositor's create-time adapter + split decisions (the system info's
	// origin is filled only after the compositor exists). 0,0 = unknown.
	int32_t create_panel_left = 0;
	int32_t create_panel_top = 0;
	{
		const struct xrt_plugin_iface *rr_plugin = target_plugin_get_active();
		struct xrt_plugin_display_info rr_pdi;
		if (query_plugin_display_info(rr_plugin, head, &rr_pdi)) {
			if (rr_pdi.refresh_mhz > 0) {
				sr_refresh_rate_hz = (float)rr_pdi.refresh_mhz / 1000.0f;
			}
			scanout_adapter_luid = resolve_scanout_adapter_luid(&rr_pdi);
			render_adapter_luid = resolve_render_adapter_luid(&rr_pdi);
			create_panel_left = rr_pdi.display_screen_left;
			create_panel_top = rr_pdi.display_screen_top;
		} else {
			resolve_scanout_adapter_luid(NULL);
			render_adapter_luid = resolve_render_adapter_luid(NULL);
		}
	}
	U_LOG_W("Null-compositor frame pacing: %.2f Hz", (double)sr_refresh_rate_hz);

#ifdef XRT_MODULE_COMPOSITOR_NULL
	if (use_null) {
		xret = null_compositor_create_system_with_dims(head, 0, 0, sr_refresh_rate_hz, scanout_adapter_luid,
		                                               render_adapter_luid, &xsysc);
	}
#else
	if (use_null) {
		U_LOG_E("The null compositor is not compiled in!");
		xret = XRT_ERROR_VULKAN;
	}
#endif

#ifdef XRT_USE_D3D11_SERVICE_COMPOSITOR
	// Try D3D11 service compositor first (preferred for Windows service mode)
	if (xret == XRT_SUCCESS && xsysc == NULL && debug_get_bool_option_use_d3d11_service()) {
		U_LOG_W("Using D3D11 service compositor");
		xret = comp_d3d11_service_create_system(head, xsysd, usys, create_panel_left, create_panel_top, &xsysc);
		if (xret == XRT_SUCCESS && xsysc != NULL) {
			U_LOG_W("Service compositor ready: D3D11 service compositor (pure D3D11, no Vulkan)");
		}
		if (xret != XRT_SUCCESS) {
#ifdef XRT_D3D11_SERVICE_ONLY
			// D3D11-only mode (service): no Vulkan fallback available
			U_LOG_E("D3D11 service compositor creation failed (no Vulkan fallback in service mode)");
			// Don't reset xret - let the error propagate
#else
			// Hybrid client: can fall back to Vulkan
			U_LOG_W("D3D11 service compositor creation failed, falling back to Vulkan");
			xret = XRT_SUCCESS; // Reset to allow fallback
#endif
		}
	}
#ifdef XRT_D3D11_SERVICE_ONLY
	// D3D11-only mode: if D3D11 was disabled, error out
	if (xret == XRT_SUCCESS && xsysc == NULL && !debug_get_bool_option_use_d3d11_service()) {
		U_LOG_E("D3D11 service compositor disabled via XRT_SERVICE_USE_D3D11=0, but Vulkan is not available in service mode");
		xret = XRT_ERROR_VULKAN;
	}
#endif
#endif

	if (!use_null && xsysc == NULL) {
		U_LOG_E("Explicitly didn't request the null compositor, but no compositor is available!");
		xret = XRT_ERROR_VULKAN;
	}

	if (xret != XRT_SUCCESS) {
		goto err_destroy;
	}

out:
	// ADR-054 N6 Part 2: the viewer source for look-around eyes (decided when
	// the display info is applied below; DP eyes until then).
	xsysd->viewer_tracking = target_viewer_tracking_get_iface();

	*out_xsys = &usys->base;
	*out_xsysd = xsysd;
	*out_xso = xso;

	if (xsysc != NULL) {
		// Tell the system about the system compositor.
		u_system_set_system_compositor(usys, xsysc);

		// Install the durable-DP-refresh callback (#342, ADR-020): long-
		// lived service compositors invoke this at per-client compositor
		// create so a plug-in registered AFTER the service started is
		// picked up on the first app launch without a service restart.
		// In-process / handle apps never call it — they create a fresh
		// instance per launch, so their initial discovery is already
		// post-install. Install unconditionally so the path works even
		// when the initial `get_display_info` below failed / had no plug-in
		// — that failure is exactly the case the callback's display-info
		// re-pull exists for (panel identified after the service started).
		if (!g_display_info_mutex_initialized) {
			g_display_info_mutex_initialized = os_mutex_init(&g_display_info_mutex) == 0;
		}
		g_display_info_head = head;
		g_display_info_applied_valid = false;
		xsysc->info.refresh_display_processors = refresh_display_processors_cb;
		xsysc->info.refresh_display_processors_world = refresh_display_processors_world_cb;

		// Vendor-neutral display-info population through the plug-in
		// iface (issue #256 / ADR-019). Runs FIRST regardless of whether
		// the active plug-in is leia-sr or sim-display — the
		// iface->get_display_info call returns the same shape of struct
		// for either. After this, dp_factory_* + xsysc->info are
		// populated and the legacy in-proc branches below see the
		// "already filled in" guards and skip themselves.
		bool plugin_filled_display_info = false;
		const struct xrt_plugin_iface *plugin = target_plugin_get_active();
		struct xrt_plugin_display_info pdi;
		if (query_plugin_display_info(plugin, head, &pdi)) {
			apply_plugin_display_info(&xsysc->info, head, plugin, &pdi);
			plugin_filled_display_info = true;
		} else if (plugin != NULL) {
			U_LOG_W(
			    "Plug-in '%s' get_display_info declined at instance create — display info stays "
			    "unknown until the service re-pulls it (~1 Hz while unknown, and at every client "
			    "connect; panel not identified yet?)",
			    plugin->id ? plugin->id : "?");
		}

		// Build the per-monitor DP factory registry (#69 / ADR-015) from the
		// vendor-neutral EDID enumeration + per-plug-in probe_displays claims.
		// Independent of the active plug-in's get_display_info above; the
		// scalar dp_factory_* set there stays the Phase-1 compositor input.
		build_dp_registry(&xsysc->info);

		// Resolve the panel's FULL desktop rect + stable device name from the
		// origin the plug-in reported, so XR_DXR_display_info can tell apps
		// where to put their window (#1301 / displayxr-unity#266). Outside the
		// plug-in branch above on purpose: a (0,0) origin — no plug-in, or
		// sim_display expressing no preference — resolves to the primary
		// monitor, which is the right answer for both readings.
		panel_claim_state_reset(); // #2305: a new system resolves from the plain rules
		fill_display_desktop_info(&xsysc->info);

		// Display dashboard phase 7: a per-screen preference on the
		// system-default screen moves the primary DP with it.
		apply_default_screen_preference(&xsysc->info);

		// Publish the system to xrt_instance::enumerate_displays only now that
		// its display info, registry and desktop rect are all built.
		if (g_display_info_mutex_initialized) {
			os_mutex_lock(&g_display_info_mutex);
		}
		g_screens_info = &xsysc->info;
		if (g_display_info_mutex_initialized) {
			os_mutex_unlock(&g_display_info_mutex);
		}

		// ADR-066 C1: the head screen's 3D-mode choice steers slot 1 from
		// here on (the slot refresh polls it); apply it now, before any session
		// exists, so the first one starts in the chosen entry.
		u_rendering_modes_set_choice_resolver(head_screen_mode_choice);
		// ADR-047 Amendment 10: a stored choice `dp mode set` accepted as
		// `applies: restart_app` (a start-up-only entry: sim_display's Quad)
		// is declared now, at this start, before the instance is sized -
		// then re-tiled, and the worst case widened, like OUTPUT=quad at start.
		if (head != NULL) {
			char start_choice[64] = {0};
			uint32_t start_src = 0;
			if (head_screen_mode_choice(head, start_choice, sizeof(start_choice), &start_src) &&
			    u_device_rendering_modes_promote_choice(head, start_choice) &&
			    xsysc->info.display_pixel_width > 0 && xsysc->info.display_pixel_height > 0) {
				struct xrt_system_compositor_info *si = &xsysc->info;
				const uint32_t env = u_device_rendering_modes_envelope_count(head);
				for (uint32_t mi = 0; mi < env; mi++) {
					u_tiling_compute_mode(&head->rendering_modes[mi], si->display_pixel_width,
					                      si->display_pixel_height);
					if (head->rendering_modes[mi].view_width_pixels > si->worst_view_width_pixels) {
						si->worst_view_width_pixels =
						    head->rendering_modes[mi].view_width_pixels;
					}
					if (head->rendering_modes[mi].view_height_pixels >
					    si->worst_view_height_pixels) {
						si->worst_view_height_pixels =
						    head->rendering_modes[mi].view_height_pixels;
					}
				}
				uint32_t aw = 0, ah = 0;
				u_tiling_compute_system_atlas_oriented(head->rendering_modes, env,
				                                       si->display_pixel_width,
				                                       si->display_pixel_height, &aw, &ah);
				if (aw > si->atlas_width_pixels) {
					si->atlas_width_pixels = aw;
				}
				if (ah > si->atlas_height_pixels) {
					si->atlas_height_pixels = ah;
				}
			}
		}
		if (head != NULL) {
			const struct xrt_plugin_iface *rm_plugin = target_plugin_get_active();
			(void)u_device_rendering_modes_refresh_config(head, rm_plugin != NULL ? rm_plugin->id : NULL);
		}

		// #2617: the destroy hook clears the statics above, hotplug or not.
		(void)syscomp_destroy_hook_install(xsysc);

		// Display hotplug (ADR-047 Amendment 8): generation 1 is the table
		// just built; the sweep keeps it live from here.
		display_hotplug_begin(xsysc);

		// All display-info + DP factories are sourced from the plug-in
		// iface above (ADR-019 / #256 / #263). The runtime DLL no longer
		// link-includes any drv_sim_display symbols.
		(void)plugin_filled_display_info;

		assert(out_xsysc != NULL);
		*out_xsysc = xsysc;
	}

	return xret;


err_destroy:
	xrt_space_overseer_destroy(&xso);
	xrt_system_devices_destroy(&xsysd);
	u_system_destroy(&usys);

	return xret;
}


/*
 *
 * Exported function(s).
 *
 */

/*!
 * xrt_instance::get_active_plugin — the plug-in that claimed the system. The
 * service's stereo camera manager (ADR-043) reads its camera slots through it.
 */
static bool
t_instance_get_active_plugin(struct xrt_instance *xinst,
                             const struct xrt_plugin_iface **out_iface,
                             struct xrt_plugin_instance **out_inst)
{
	(void)xinst;
	const struct xrt_plugin_iface *iface = target_plugin_get_active();
	*out_iface = iface;
	*out_inst = iface != NULL ? target_plugin_get_active_instance() : NULL;
	return iface != NULL;
}

/*!
 * ADR-066 C1: the per-screen 3D-mode choice of the head device's screen — the
 * system-default screen, `screens[0]` of the list below (its DP is the
 * primary). Reads the store fresh (u_setting); called by the runtime's slot
 * refresh at most once a second, with none of u_rendering_modes' locks held.
 */
static bool
head_screen_mode_choice(struct xrt_device *xdev, char *out_name, size_t cap, uint32_t *out_source)
{
	(void)xdev;
	if (!g_display_info_mutex_initialized) {
		return false;
	}
	char key[XRT_SCREEN_NAME_MAX] = {0};
	struct xrt_screen_list *list = calloc(1, sizeof(*list));
	if (list == NULL) {
		return false;
	}
	os_mutex_lock(&g_display_info_mutex);
	if (g_screens_info != NULL) {
		struct target_screens_system sys;
		target_screens_system_from_info(g_screens_info, &sys);
		target_screens_build(&g_screens_info->dp_registry, g_screens_info->active_plugin_id, &sys, list);
		if (list->count > 0) {
			snprintf(key, sizeof(key), "%s", list->screens[0].key);
		}
	}
	os_mutex_unlock(&g_display_info_mutex);
	free(list);
	if (key[0] == '\0') {
		return false;
	}
	enum u_setting_source src = U_SETTING_SOURCE_DEFAULT;
	if (u_setting_get_mode_3d_for_screen(key, out_name, cap, &src) == NULL) {
		return false;
	}
	*out_source =
	    src == U_SETTING_SOURCE_MACHINE ? XRT_STATUS_MODE_3D_SOURCE_MACHINE : XRT_STATUS_MODE_3D_SOURCE_USER;
	return true;
}

/*!
 * xrt_instance::enumerate_displays (multi-screen M1) — the screen list of the
 * system this instance created, built from its per-monitor registry and the
 * display info applied to it. The service answers `system_enumerate_displays`
 * through this too. Reads under g_display_info_mutex, the lock
 * refresh_display_processors_cb holds across its whole rewrite (display info,
 * then the registry — resolved into a local and published in one copy — then
 * the desktop rect), so a reader never sees an empty or half-built registry
 * while another client's connect refreshes it.
 */
static xrt_result_t
t_instance_enumerate_displays(struct xrt_instance *xinst, struct xrt_screen_list *out_list)
{
	(void)xinst;
	if (out_list == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	memset(out_list, 0, sizeof(*out_list));
	if (!g_display_info_mutex_initialized) {
		return XRT_SUCCESS; // no system (or no compositor) yet: no screens
	}

	os_mutex_lock(&g_display_info_mutex);
	if (g_screens_info == NULL) {
		os_mutex_unlock(&g_display_info_mutex);
		return XRT_SUCCESS;
	}
	struct target_screens_system sys;
	target_screens_system_from_info(g_screens_info, &sys);
	target_screens_build(&g_screens_info->dp_registry, g_screens_info->active_plugin_id, &sys, out_list);
	os_mutex_unlock(&g_display_info_mutex);
	return XRT_SUCCESS;
}

/*!
 * xrt_instance::get_display_generation (ADR-047 Amendment 8) — per frame from
 * every session; never waits on a claim sweep.
 */
static uint64_t
t_instance_get_display_generation(struct xrt_instance *xinst)
{
	(void)xinst;
	return display_generation_read();
}

/*!
 * xrt_instance::get_display_snapshot (ADR-047 Amendment 8) — the screen list,
 * the system info it was built from, and their generation, all under
 * g_display_info_mutex (the lock the sweep rewrites them under).
 */
static xrt_result_t
t_instance_get_display_snapshot(struct xrt_instance *xinst,
                                struct xrt_screen_list *out_list,
                                struct xrt_system_compositor_info *out_info,
                                uint64_t *out_generation)
{
	(void)xinst;
	if (out_list == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	memset(out_list, 0, sizeof(*out_list));
	if (out_generation != NULL) {
		*out_generation = 0;
	}
	if (!g_display_info_mutex_initialized) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&g_display_info_mutex);
	if (g_screens_info == NULL) {
		os_mutex_unlock(&g_display_info_mutex);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	struct target_screens_system sys;
	target_screens_system_from_info(g_screens_info, &sys);
	target_screens_build(&g_screens_info->dp_registry, g_screens_info->active_plugin_id, &sys, out_list);
	if (out_info != NULL) {
		*out_info = *g_screens_info;
	}
	if (out_generation != NULL) {
		// Bumped only under g_display_info_mutex too: consistent with the list.
		*out_generation = display_generation_read();
	}
	os_mutex_unlock(&g_display_info_mutex);
	return XRT_SUCCESS;
}

#ifdef XRT_FEATURE_HYBRID_MODE
// In hybrid mode, export as native_instance_create to avoid symbol conflict
// with ipc_instance_create from the IPC client library
xrt_result_t
native_instance_create(struct xrt_instance_info *ii, struct xrt_instance **out_xinst)
#else
xrt_result_t
xrt_instance_create(struct xrt_instance_info *ii, struct xrt_instance **out_xinst)
#endif
{
	struct xrt_prober *xp = NULL;

	u_trace_marker_init();

	XRT_TRACE_MARKER();

	int ret = xrt_prober_create_with_lists(&xp, &target_lists);
	if (ret < 0) {
		return XRT_ERROR_PROBER_CREATION_FAILED;
	}

	struct t_instance *tinst = U_TYPED_CALLOC(struct t_instance);
	tinst->base.create_system = t_instance_create_system;
	tinst->base.get_prober = t_instance_get_prober;
	tinst->base.destroy = t_instance_destroy;
	tinst->base.get_active_plugin = t_instance_get_active_plugin;
	tinst->base.enumerate_displays = t_instance_enumerate_displays;
	tinst->base.get_display_generation = t_instance_get_display_generation;
	tinst->base.get_display_snapshot = t_instance_get_display_snapshot;
	tinst->xp = xp;

	tinst->base.startup_timestamp = os_monotonic_get_ns();

#ifdef XRT_OS_ANDROID
	if (ii != NULL) {
		ret = android_instance_base_init(&tinst->android, &tinst->base, ii);
		if (ret < 0) {
			xrt_prober_destroy(&xp);
			free(tinst);
			return ret;
		}
	}
#endif // XRT_OS_ANDROID

	*out_xinst = &tinst->base;

	return XRT_SUCCESS;
}
