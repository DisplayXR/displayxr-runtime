// Copyright 2020-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Handling functions called from generated dispatch function.
 * @author Pete Black <pblack@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup ipc_server
 */

#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_handles.h"
#include "util/u_pretty_print.h"
#include "util/u_visibility_mask.h"
#include "util/u_trace_marker.h"
#include "util/u_mono_auto_2d.h" // u_mono_auto_2d_keep_eye_set
#include "util/u_canvas.h" // XR_DXR_display_zones P5: zone-scoped locate rebase
#include "util/u_snap_grid.h" // XR_DXR_weave v11: bulk grid snap (#1723)
#include "util/u_weave_rect_parts.h" // ADR-047 Amendment 4 addendum: per-screen element views
#include "util/u_weave_peer.h"       // ... and a present-owner's window from its other sessions
#include "util/u_cursor_depth.h"      // XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4)

#include "server/ipc_server.h"
#include "server/ipc_server_peer_creds.h"
#include "server/ipc_server_stereo_camera.h" // in-process camera consumers share the CAMERA_CONSUMER quota
#include "util/u_exe_basename.h"
#include "server/ipc_server_interface.h"
#include "shared/ipc_lift_caps.h"
#include "server/ipc_server_conv.h"
#include "util/u_client_class.h"
#include "ipc_server_generated.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_config_have.h"

#include "math/m_api.h"
#include "math/m_view_rig_follow.h"

#ifdef XRT_GRAPHICS_SYNC_HANDLE_IS_FD
#include <unistd.h>
#endif

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
/*
 * The D3D11 service compositor exposes vendor-agnostic helpers used by the
 * IPC handlers for per-client window metrics, predicted eye positions, and
 * the Kooima view-pose compute path. The helpers themselves dispatch through
 * the display-processor iface at runtime — no static dependency on any
 * specific vendor (issue #256 / ADR-019).
 */
#include "d3d11_service/comp_d3d11_service.h"
#endif

// COMP_MULTI_HAVE_WEAVE: the one gate for "this build has a comp_multi
// XR_DXR_weave engine" (macOS, Android, desktop Linux behind
// XRT_FEATURE_COMP_MULTI_WEAVE_LINUX — #1699). Header-only, safe everywhere.
#include "multi/comp_multi_interface.h"

#if defined(XRT_OS_ANDROID) || defined(XRT_OS_MACOS) || defined(COMP_MULTI_HAVE_WEAVE) ||                              \
    defined(COMP_MULTI_SHARED_SURFACE)
// Out-of-process non-D3D11 service path (Android #510, macOS #48): the per-client
// compositor is a multi_compositor; the server pulls its live present-target
// extent for the client's Kooima and runs the server-side Kooima for the
// null+comp_multi path (no D3D11 service). The comp_multi weave engine's entry
// points (comp_multi_weave_*) are declared here too.
#include "multi/comp_multi_private.h"
#include "xrt/xrt_display_metrics.h" // struct xrt_eye_positions (DP-tracked eyes; Leia M2)
#endif

#if defined(XRT_HAVE_VK_CONV_SERVICE)
// XR_DXR_lift §6 on the macOS / desktop-Linux weave engines (lift_weave_rects).
#include "multi/comp_multi_weave_lift.h"
#endif

#if defined(COMP_MULTI_SHARED_SURFACE)
// Shared-surface service input forwarding (macOS #48, desktop Linux #710): drain
// the generic per-target queues fed by the service window's input capture
// (ipc_server_macos_appkit.m / ipc_server_linux_input.c).
#include "ipc_server_input_queue.h"
// Workspace chrome / pose / cursor / overlays (#48): the generic comp_multi
// workspace registry the shared surface composites from (the cross-platform
// analogue of the D3D11 monolith's per-slot storage).
#include "multi/comp_multi_workspace.h"
// Forward decl: the canonical-id → per-session compositor resolver is defined
// lower in this file (alongside the chrome RPC handlers) but is also used by
// the earlier get_window_pose handler.
static struct xrt_compositor *
multi_workspace_find_client_xc(struct ipc_server *s, uint32_t client_id);
#endif

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR) || defined(XRT_OS_ANDROID) || defined(XRT_OS_MACOS) ||                  \
    defined(COMP_MULTI_HAVE_WEAVE) || defined(COMP_MULTI_SHARED_SURFACE)
// Shared Kooima rig math (#396 W7): same displayxr-common core as the
// in-process oxr_session.c path and every app/engine consumer. Both server-side
// Kooima paths (D3D11 service on Windows, null+comp_multi on Android/macOS and
// on desktop Linux with the weave engine, #1699) use it.
#include "displayxr_math_xrt.h"
#endif

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty_interface.h"
#endif

#include "xrt/xrt_rig_travel.h" // XR_DXR_view_rig spec 6: the service owns the rig composer
#include "xrt/xrt_system.h"
#include "xrt/xrt_viewer_tracking.h" // ADR-054 N6 Part 2: the service hosts the viewer-tracking provider


/*
 *
 * Viewer tracking (ADR-054 N6 Part 2, service hosting).
 *
 * The service's own native system arbitrates the viewer per screen exactly
 * as an in-process runtime does (target_viewer_tracking.c) and hosts the one
 * chosen provider for every IPC client: every place below that hands an IPC
 * client eyes for its VIEWS (locate, the raw rig channel, the tracking state,
 * the per-screen segment table) asks it here. A screen whose display tracks
 * — or whose policy is not EXTERNAL_OK — answers false and the DP's eyes
 * stand. The weave keeps the DP's eyes always (ADR-033).
 *
 */

/*!
 * Splice the provider's eyes for @p screen_id (XRT_VIEWER_SCREEN_PRIMARY or a
 * monitor id) at @p target_ns over @p inout when the service's arbitration
 * routed that screen to a provider. False = untouched.
 */
XRT_MAYBE_UNUSED static bool
ipc_viewer_override_eyes(volatile struct ipc_client_state *ics,
                         uint64_t screen_id,
                         int64_t target_ns,
                         struct xrt_eye_positions *inout,
                         bool have_dp)
{
	struct ipc_server *s = ics != NULL ? ics->server : NULL;
	// XR_DXR_display_info v25: a fixed-viewer client asks for no viewer —
	// the provider is never started (or kept alive) on its behalf.
	if (ics != NULL && ics->fixed_viewer) {
		return false;
	}
	struct xrt_viewer_tracking *vt = (s != NULL && s->xsysd != NULL) ? s->xsysd->viewer_tracking : NULL;
	// ADR-066 Part B: a screen set to "3d" follows the provider only in the 3D
	// slot. The client's own mode does not cross IPC (OUTPUT_MODE), so the
	// service head's active mode decides, as it does for the view count.
	enum xrt_viewer_mode vmode = XRT_VIEWER_MODE_UNKNOWN;
	struct xrt_device *head = (s != NULL && s->xsysd != NULL) ? s->xsysd->static_roles.head : NULL;
	if (head != NULL && head->hmd != NULL && head->rendering_mode_count > 0 &&
	    head->hmd->active_rendering_mode_index < head->rendering_mode_count) {
		vmode = head->rendering_modes[head->hmd->active_rendering_mode_index].hardware_display_3d
		            ? XRT_VIEWER_MODE_3D
		            : XRT_VIEWER_MODE_2D;
	}
	const bool spliced = xrt_viewer_tracking_override_eyes_mode(vt, screen_id, vmode, target_ns, inout, have_dp);
	static bool logged = false;
	if (spliced && !logged) {
		logged = true;
		IPC_WARN(s,
		         "viewer tracking (ADR-054 N6): IPC client views from the service-hosted provider "
		         "(screen 0x%016llx, tracking=%d)",
		         (unsigned long long)screen_id, (int)inout->is_tracking);
	}
	return spliced;
}


/*
 *
 * Workspace controller authentication
 *
 * The standalone displayxr-service registers a provider that returns the PID
 * of the orchestrator-spawned workspace controller. Other consumers of the
 * IPC server (sdl_test, Android service module) leave this NULL → manual
 * mode, where the first client to call workspace_activate wins. Calling out
 * to a function pointer (rather than an unconditional symbol reference)
 * keeps ipc_server independent of the service-only orchestrator code.
 *
 */

static ipc_server_workspace_pid_provider_fn s_workspace_pid_provider = NULL;

void
ipc_server_set_workspace_pid_provider(ipc_server_workspace_pid_provider_fn fn)
{
	s_workspace_pid_provider = fn;
}

static unsigned long
get_orchestrator_workspace_pid(void)
{
	return s_workspace_pid_provider ? s_workspace_pid_provider() : 0;
}

// #959: public accessor for the accept path (ipc_server_process.c).
unsigned long
ipc_server_get_orchestrator_workspace_pid(void)
{
	return get_orchestrator_workspace_pid();
}

/*
 *
 * Weave windows (XR_DXR_weave v27, ADR-067): what other sessions, and the
 * session's own locates, are told about a window object.
 *
 */

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
#define WEAVE_WINDOW_ENGINE(NAME) comp_d3d11_service_weave_window_##NAME
#elif defined(COMP_MULTI_HAVE_WEAVE)
#define WEAVE_WINDOW_ENGINE(NAME) comp_multi_weave_window_##NAME
#endif

//! ADR-067 kill switch: several weave windows per session (XR_DXR_weave v27).
//! Off = xrCreateWeaveWindowDXR answers XR_ERROR_FEATURE_UNSUPPORTED, so no
//! session has a window object and nothing below asks an engine about one.
DEBUG_GET_ONCE_BOOL_OPTION(weave_multi_window, "DXR_WEAVE_MULTI_WINDOW", false)

#ifdef WEAVE_WINDOW_ENGINE
/*!
 * The live window objects of @p ics, oldest first; 0 for every session that weaves
 * its implicit window. For another client than the caller's own, global_state.lock
 * must be held (its xc is detached under it before it is destroyed, #1988).
 */
static uint32_t
ipc_weave_window_ids(volatile struct ipc_client_state *ics, uint32_t out_ids[XRT_WEAVE_MAX_WINDOWS])
{
	struct xrt_compositor *xc = (struct xrt_compositor *)ics->xc;
	if (xc == NULL || !debug_get_bool_option_weave_multi_window()) {
		return 0;
	}
	const uint32_t n = WEAVE_WINDOW_ENGINE(enumerate)(xc, out_ids, XRT_WEAVE_MAX_WINDOWS);
	return n < XRT_WEAVE_MAX_WINDOWS ? n : XRT_WEAVE_MAX_WINDOWS;
}

//! What the engine published for window @p id of @p ics; false = no such window.
static bool
ipc_weave_window_published(volatile struct ipc_client_state *ics, uint32_t id, struct u_weave_window_published *out)
{
	memset(out, 0, sizeof(*out));
	struct xrt_compositor *xc = (struct xrt_compositor *)ics->xc;
	if (xc == NULL || id == 0 || !WEAVE_WINDOW_ENGINE(get_published)(xc, id, out)) {
		memset(out, 0, sizeof(*out));
		return false;
	}
	out->key.is_object = true;
	return true;
}

/*!
 * May a window of @p a be the same window as one of @p b, when at least one is a
 * window object? On native Wayland an object's id is a token its app chose, unique
 * in that app only, so both must be connections of one application. Elsewhere the id
 * is the window system's.
 */
static bool
ipc_weave_window_may_be_peers(volatile struct ipc_client_state *a, volatile struct ipc_client_state *b)
{
#ifdef XRT_OS_LINUX_DESKTOP
	return ipc_app_group_same_family((const char *)a->client_state.info.application_name,
	                                 (const long *)a->peer_lineage, //
	                                 (const char *)b->client_state.info.application_name,
	                                 (const long *)b->peer_lineage);
#else
	(void)a;
	(void)b;
	return true;
#endif
}

/*!
 * The per-screen table (with each screen's eyes) of the last weave of window object
 * @p window_id of @p ics: its own weave first, then a weave of the SAME window by
 * another session of the app (the DisplayXR Browser locates from its browser process
 * and weaves from its GPU process). False when no weave of it is per screen.
 */
static bool
ipc_weave_window_segments(volatile struct ipc_client_state *ics, uint32_t window_id, struct xrt_segment_metrics *out)
{
	struct u_weave_window_published pub;
	memset(out, 0, sizeof(*out));
	if (!ipc_weave_window_published(ics, window_id, &pub)) {
		return false;
	}
	if (pub.weaves || pub.segments.count > 0) {
		*out = pub.segments;
		return out->count > 0;
	}
	const struct u_weave_window_key self_key = pub.key;
	struct ipc_server *s = ics->server;
	bool found = false;
	os_mutex_lock(&s->global_state.lock);
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS && !found; i++) {
		volatile struct ipc_client_state *other = &s->threads[i].ics;
		if (other == ics || other->xc == NULL || !ipc_weave_window_may_be_peers(ics, other)) {
			continue;
		}
		uint32_t ids[XRT_WEAVE_MAX_WINDOWS];
		const uint32_t n = ipc_weave_window_ids(other, ids);
		for (uint32_t w = 0; w < n && !found; w++) {
			if (ipc_weave_window_published(other, ids[w], &pub) &&
			    u_weave_window_key_same(&self_key, &pub.key) && pub.segments.count > 0) {
				*out = pub.segments;
				found = true;
			}
		}
	}
	os_mutex_unlock(&s->global_state.lock);
	return found;
}
#endif // WEAVE_WINDOW_ENGINE

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR) ||                                                                      \
    ((defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)) && defined(COMP_MULTI_HAVE_WEAVE))
#define IPC_HAVE_EFFECTIVE_TABLE
//! One client's published table + window, from whichever compositor this service runs.
static void
ipc_client_table_source(struct ipc_server *s, volatile struct ipc_client_state *ics, struct u_weave_table_source *out)
{
	memset(out, 0, sizeof(*out));
	struct xrt_compositor *xc = (struct xrt_compositor *)ics->xc;
	if (xc == NULL) {
		return;
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// The D3D11 service: a direct client's app window, a present-owner's bound
	// window, or a workspace tile's footprint (ADR-052 D2).
	out->weaves = comp_d3d11_service_get_published_table(s->xsysc, xc, &out->key, &out->table);
#else
	// A present-owner's weave engine (desktop Linux / macOS).
	(void)s;
	out->weaves = comp_multi_weave_get_published_table(xc, &out->key, &out->table);
#endif
}

//! The same for each window object of a client, oldest first; 0 = it has none.
static uint32_t
ipc_client_window_table_sources(volatile struct ipc_client_state *ics,
                                struct u_weave_table_source out[XRT_WEAVE_MAX_WINDOWS])
{
	uint32_t ids[XRT_WEAVE_MAX_WINDOWS];
	const uint32_t n = ipc_weave_window_ids(ics, ids);
	for (uint32_t i = 0; i < n; i++) {
		struct u_weave_window_published pub;
		(void)ipc_weave_window_published(ics, ids[i], &pub);
		out[i] = (struct u_weave_table_source){.key = pub.key, .table = pub.table, .weaves = pub.weaves};
	}
	return n;
}
#endif

void
ipc_server_client_effective_table(struct ipc_server *s,
                                  volatile struct ipc_client_state *ics,
                                  struct xrt_effective_mode_table *out)
{
	memset(out, 0, sizeof(*out));
	if (s == NULL || ics == NULL || ics->xc == NULL) {
		return;
	}
#ifdef IPC_HAVE_EFFECTIVE_TABLE
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || !comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		return;
	}
#endif
	// Its own compositor's table when it is woven / located; else the table
	// of the session weaving the same window (the DisplayXR Browser enumerates
	// from its browser process and weaves from its GPU process).
	struct u_weave_table_source self;
	struct u_weave_table_source windows[XRT_WEAVE_MAX_WINDOWS];
	const uint32_t window_count = ipc_client_window_table_sources(ics, windows);
	if (window_count > 0) {
		// ADR-067: one table per session, and never the CURRENT window's: that
		// changes with every submit.
		const struct u_weave_table_source *w = u_weave_session_table_window(windows, window_count);
		if (w == NULL) {
			return;
		}
		self = *w;
	} else {
		ipc_client_table_source(s, ics, &self);
	}
	if (self.weaves || !self.key.valid) {
		(void)u_weave_pick_effective_table(&self, NULL, 0, out);
		return;
	}
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *other = &s->threads[i].ics;
		if (other == ics || other->xc == NULL) {
			continue;
		}
		const uint32_t n = ipc_client_window_table_sources(other, windows);
		if ((n > 0 || self.key.is_object) && !ipc_weave_window_may_be_peers(ics, other)) {
			continue;
		}
		if (n > 0) {
			if (u_weave_pick_effective_table(&self, windows, n, out) >= 0) {
				return;
			}
			continue;
		}
		struct u_weave_table_source src;
		ipc_client_table_source(s, other, &src);
		if (u_weave_pick_effective_table(&self, &src, 1, out) == 0) {
			return;
		}
	}
#else
	(void)s;
#endif
}

/*
 *
 * #960: client classes — declared by the client, VERIFIED here, stored on
 * ics->client_state.client_class. See enum xrt_client_class (xrt_instance.h) and
 * ADR-035 D1/D6. Only the verified class ever drives auth, quotas or leases.
 *
 */

static ipc_server_client_class_verify_fn s_class_verify_provider = NULL;

void
ipc_server_set_client_class_verify_provider(ipc_server_client_class_verify_fn fn)
{
	s_class_verify_provider = fn;
}

#ifdef XRT_OS_ANDROID
static ipc_server_android_controller_verify_fn s_android_controller_verify = NULL;
static ipc_server_android_overlay_fn s_android_overlay_hook = NULL;

void
ipc_server_set_android_controller_verify_provider(ipc_server_android_controller_verify_fn fn)
{
	s_android_controller_verify = fn;
}

void
ipc_server_set_android_overlay_hook(ipc_server_android_overlay_fn fn)
{
	s_android_overlay_hook = fn;
}

void
ipc_server_android_notify_overlay(bool active, long controller_uid)
{
	U_LOG_W("[#1006] workspace overlay %s (controller uid %ld)", active ? "ON" : "OFF", controller_uid);
	if (s_android_overlay_hook != NULL) {
		s_android_overlay_hook(active, controller_uid);
	}
}
#endif

const char *
ipc_server_client_class_str(uint32_t client_class)
{
	switch (client_class) {
	case XRT_CLIENT_CLASS_APP: return "APP";
	case XRT_CLIENT_CLASS_CONTROLLER: return "CONTROLLER";
	case XRT_CLIENT_CLASS_PRESENT_OWNER: return "PRESENT_OWNER";
	case XRT_CLIENT_CLASS_RELAY: return "RELAY";
	case XRT_CLIENT_CLASS_PROVIDER_HOST: return "PROVIDER_HOST";
	case XRT_CLIENT_CLASS_DIAG: return "DIAG";
	case XRT_CLIENT_CLASS_CAMERA_CONSUMER: return "CAMERA_CONSUMER";
	default: return "?";
	}
}

uint32_t
ipc_server_client_class_quota(const struct ipc_server *s, uint32_t client_class)
{
	switch (client_class) {
	case XRT_CLIENT_CLASS_CONTROLLER: return 1;
	case XRT_CLIENT_CLASS_RELAY: return 1;
	case XRT_CLIENT_CLASS_PRESENT_OWNER: return 2;
	case XRT_CLIENT_CLASS_DIAG: return 4;
	case XRT_CLIENT_CLASS_PROVIDER_HOST: return 2;
	case XRT_CLIENT_CLASS_CAMERA_CONSUMER: return 4;
	case XRT_CLIENT_CLASS_APP:
	default:
		// APP gets the rest of the admitted cap minus the reserved controller slot.
		return s->max_clients > 1 ? s->max_clients - 1 : 1;
	}
}

// DXR_ALLOW_UNVERIFIED_CONTROLLER=1: dev override — accept a CONTROLLER claim from
// a binary that is neither orchestrator-spawned nor registered (a worktree shell).
// Loud by design; never set on a production box.
DEBUG_GET_ONCE_BOOL_OPTION(allow_unverified_controller, "DXR_ALLOW_UNVERIFIED_CONTROLLER", false)

// Verify a declared class against what the server knows. Returns the class to
// store; a failed claim demotes to APP (never refuses — a demoted client is
// simply powerless). peer_exe_path is best-effort (may be "").
static uint32_t
verify_client_class(volatile struct ipc_client_state *ics, uint32_t declared, const char *peer_exe_path)
{
	struct ipc_server *s = ics->server;
	long pid = ics->peer_pid;
	const char *why = NULL;

	switch (declared) {
	case XRT_CLIENT_CLASS_APP: return XRT_CLIENT_CLASS_APP;
	case XRT_CLIENT_CLASS_RELAY:
	case XRT_CLIENT_CLASS_PRESENT_OWNER:
	case XRT_CLIENT_CLASS_CAMERA_CONSUMER:
		// Verified by use: a RELAY may never create a compositor (session_create
		// refuses), only a PRESENT_OWNER may call the weave_* handlers, and a
		// CAMERA_CONSUMER may never create a session at all (ADR-043 R3) — the
		// class buys camera calls and nothing else, so there is nothing to spoof.
		return declared;
	case XRT_CLIENT_CLASS_CONTROLLER: {
		unsigned long orch = get_orchestrator_workspace_pid();
		if (orch != 0 && (unsigned long)pid == orch) {
			return declared; // spawned by our orchestrator
		}
#ifdef XRT_OS_ANDROID
		// #1006: an Android controller is a package, identified by the peer UID
		// (manifest meta-data + the runtime's signing certificate).
		{
			long uid = ipc_server_derive_peer_uid(ics->imc.ipc_handle);
			if (uid >= 0 && s_android_controller_verify != NULL && s_android_controller_verify(uid)) {
				IPC_WARN(s, "[CLASS] pid %ld uid %ld: verified Android workspace controller (#1006).", pid,
				         uid);
				return declared;
			}
		}
#endif
		if (s_class_verify_provider != NULL && s_class_verify_provider(pid, peer_exe_path, declared)) {
			return declared; // a registered controller binary
		}
		if (debug_get_bool_option_allow_unverified_controller()) {
			IPC_WARN(s,
			         "[CLASS] pid %ld ('%s') claims CONTROLLER and is NOT a registered controller binary — "
			         "ACCEPTED under DXR_ALLOW_UNVERIFIED_CONTROLLER=1 (dev override, #960).",
			         pid, peer_exe_path);
			return declared;
		}
#ifdef XRT_OS_ANDROID
		why = "not a verified Android workspace controller (needs the com.displayxr.workspace_controller "
		      "meta-data and the runtime's signing certificate)";
#else
		why = "not orchestrator-spawned and not a registered controller binary";
#endif
		break;
	}
	case XRT_CLIENT_CLASS_DIAG:
		if (s_class_verify_provider != NULL && s_class_verify_provider(pid, peer_exe_path, declared)) {
			return declared;
		}
		why = "not a binary in the runtime install directory";
		break;
	case XRT_CLIENT_CLASS_PROVIDER_HOST:
		// Phase 4 (#968): verified iff spawned by the service. No spawner yet.
		if (s_class_verify_provider != NULL && s_class_verify_provider(pid, peer_exe_path, declared)) {
			return declared;
		}
		why = "no service-spawned provider host exists";
		break;
	default: why = "unknown class value"; break;
	}

	IPC_WARN(s, "[CLASS] pid %ld exe='%s' declared %s but %s — demoted to APP (#960).", pid,
	         peer_exe_path[0] ? peer_exe_path : "?", ipc_server_client_class_str(declared), why);
	return XRT_CLIENT_CLASS_APP;
}

// PRESENT_OWNER quota counts OWNERS, not connections: one browser is several
// processes of one executable (its GPU process weaves, the browser process binds
// the window), and all of them are the one owner competing for the panel. A
// connection from the same executable as an already-admitted PRESENT_OWNER is a
// SIBLING and takes no new slot; otherwise the quota is compared against the
// number of DISTINCT owner executables. A peer whose image path the OS will not
// reveal ("") is never a sibling and counts as its own owner (fails closed). The
// browser's video-capture utility declares CAMERA_CONSUMER (ADR-043 R3) and is
// not in this count at all — the rule itself is the pure
// u_client_class_present_owner_count() so it can be tested host-side. Caller
// holds global_state.lock; the exe lookups run at admission only.
static uint32_t
count_present_owners_locked(struct ipc_server *s, volatile struct ipc_client_state *ics, const char *ics_exe)
{
	static char exes[IPC_MAX_CLIENTS][512]; // under global_state.lock
	struct u_client_class_peer peers[IPC_MAX_CLIENTS];
	uint32_t n = 0;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *o = &s->threads[i].ics;
		if (o == ics || o->server_thread_index < 0 || !o->class_verified) {
			continue;
		}
		exes[n][0] = '\0';
		ipc_server_peer_exe_path(o->peer_pid, exes[n], sizeof(exes[n]));
		peers[n].client_class = o->client_state.client_class;
		peers[n].exe = exes[n];
		n++;
	}
	return u_client_class_present_owner_count(peers, n, ics_exe);
}

// Count connected clients of a class, EXCLUDING ics. Caller holds global_state.lock.
static uint32_t
count_class_locked(struct ipc_server *s, volatile struct ipc_client_state *ics, uint32_t client_class)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *o = &s->threads[i].ics;
		if (o == ics || o->server_thread_index < 0 || !o->class_verified) {
			continue;
		}
		if (o->client_state.client_class == client_class) {
			n++;
		}
	}
	return n;
}

uint32_t
ipc_server_client_class_count(struct ipc_server *s, uint32_t client_class)
{
	os_mutex_lock(&s->global_state.lock);
	uint32_t n = count_class_locked(s, NULL, client_class);
	os_mutex_unlock(&s->global_state.lock);
	return n;
}

// The effective workspace-controller pid for input/command authorization. The
// orchestrator only knows a pid for a controller it SPAWNED (Windows launch-hotkey
// trampoline). A manually-launched controller — the macOS shell (#61), and any
// dev/CLI-launched shell — instead registers itself via xrActivateWorkspaceEXT,
// which sets s->workspace_controller_pid. Prefer that activate-registered pid and
// fall back to the orchestrator's. On Windows both agree (the orchestrator spawns
// the shell, which then activates), so this is a no-op there; on macOS it closes
// the otherwise-open input gate so the controller — not a content app polling
// xrEnumerateWorkspaceInputEventsDXR — owns the forwarded input stream.
static unsigned long
effective_workspace_controller_pid(struct ipc_server *s)
{
	if (s != NULL && s->workspace_controller_pid != 0) {
		return s->workspace_controller_pid;
	}
	return get_orchestrator_workspace_pid();
}

// #955: authorization for the controller-only workspace mutators (window
// placement, capture clients, cursor/overlay/chrome, input grab). These are
// XR_DXR_spatial_workspace operations — only the workspace controller may issue
// them once one exists. Caller identity is the OS-derived peer pid (#954), so it
// cannot be spoofed. Same shape as the existing workspace gates:
//   - a controller IS established (orchestrator-spawned pid, or a pid that called
//     workspace_activate) -> ONLY that pid passes; every other client is denied.
//   - no controller yet (effective == 0, e.g. a manually-launched shell doing its
//     pre-activate setup on a box with no orchestrator) -> permit, mirroring
//     workspace_activate's own first-claim rule. There is nothing to protect
//     before a controller exists: no client is captured into a workspace slot
//     until workspace mode is active. Tightening the first-claim itself (so a
//     griefer cannot BE the first controller on a shell-less box) is the
//     verified-controller-binary follow-up on #955.
//
// #960 UPDATE: the gate now fails CLOSED on the verified client class. Only a
// client admitted as CONTROLLER (orchestrator-spawned, a registered controller
// binary, or DXR_ALLOW_UNVERIFIED_CONTROLLER=1) passes; the pid check below then
// pins it to the controller that activated the workspace (CONTROLLER quota is 1,
// so this is belt-and-braces). This closes the "no controller yet -> permit"
// first-claim hole noted above.
static xrt_result_t
require_workspace_controller(volatile struct ipc_client_state *ics, const char *what)
{
	struct ipc_server *s = ics->server;
	unsigned long expected = effective_workspace_controller_pid(s);
	unsigned long caller = (unsigned long)ics->client_state.pid;

	if (ics->client_state.client_class != XRT_CLIENT_CLASS_CONTROLLER) {
		IPC_WARN(s,
		         "%s: denied — caller pid %lu is class %s, not a verified CONTROLLER; this is a "
		         "controller-only operation (#960).",
		         what, caller, ipc_server_client_class_str(ics->client_state.client_class));
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	if (expected != 0 && caller != expected) {
		IPC_WARN(s,
		         "%s: denied — caller pid %lu is not the workspace controller (%lu); this is a "
		         "controller-only operation (#955).",
		         what, caller, expected);
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	return XRT_SUCCESS;
}

// #960: the XR_DXR_weave handlers are PRESENT_OWNER-only. A client that did not
// declare the class at connect (i.e. did not enable XR_DXR_weave) may not bind a
// window to the weaver or submit through it.
static xrt_result_t
require_present_owner(volatile struct ipc_client_state *ics, const char *what)
{
	if (ics->client_state.client_class != XRT_CLIENT_CLASS_PRESENT_OWNER) {
		IPC_WARN(ics->server, "%s: denied — caller pid %ld is class %s, not PRESENT_OWNER (#960).", what,
		         ics->peer_pid, ipc_server_client_class_str(ics->client_state.client_class));
		ipc_server_set_failure_detail(ics, "denied: client class is %s, not PRESENT_OWNER",
		                              ipc_server_client_class_str(ics->client_state.client_class));
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	return XRT_SUCCESS;
}

// #957: resolve a client id to its compositor pointer under global_state.lock,
// then RELEASE the lock before the caller touches the compositor. The per-client
// window/focus ops take render_mutex inside comp_d3d11_service_*; holding the
// server's only mutex across those parked every other client's connect / disconnect
// / session-activate behind the render thread (report C: global_state.lock ->
// render_mutex nesting). Capturing the pointer here and calling out-of-lock removes
// the nesting. find_slot_by_xc and the set/get_client_* calls match the compositor
// by POINTER IDENTITY and never dereference it, so a client that tears its session
// down in the gap is safe: its unregistered xc simply fails to match a slot.
static struct xrt_compositor *
find_client_xc_by_id(struct ipc_server *s, uint32_t client_id)
{
	struct xrt_compositor *xc = NULL;
	os_mutex_lock(&s->global_state.lock);
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->client_state.id == client_id && ics->server_thread_index >= 0) {
			xc = (struct xrt_compositor *)ics->xc;
			break;
		}
	}
	os_mutex_unlock(&s->global_state.lock);
	return xc;
}

static ipc_server_workspace_supports_file_dialog_fn s_workspace_file_dialog_provider = NULL;

void
ipc_server_set_workspace_supports_file_dialog_provider(ipc_server_workspace_supports_file_dialog_fn fn)
{
	s_workspace_file_dialog_provider = fn;
}

static bool
orchestrator_workspace_supports_file_dialog(void)
{
	return s_workspace_file_dialog_provider ? s_workspace_file_dialog_provider() : false;
}

static ipc_server_workspace_summon_fn s_workspace_summon_provider = NULL;

void
ipc_server_set_workspace_summon_provider(ipc_server_workspace_summon_fn fn)
{
	s_workspace_summon_provider = fn;
}

bool
ipc_server_request_workspace_summon(void)
{
	if (s_workspace_summon_provider == NULL) {
		return false;
	}
	s_workspace_summon_provider();
	return true;
}

// Display dashboard phase 8: the service's launch-settings hooks (see the
// system_reload_service_config / system_workspace_launch handlers).
static ipc_server_service_config_reload_fn s_service_config_reload_provider = NULL;
static ipc_server_workspace_launch_fn s_workspace_launch_provider = NULL;
// ADR-054 N3d (#2051): the service's live re-select hook.
static ipc_server_component_reselect_fn s_component_reselect_provider = NULL;

void
ipc_server_set_service_config_reload_provider(ipc_server_service_config_reload_fn fn)
{
	s_service_config_reload_provider = fn;
}

void
ipc_server_set_component_reselect_provider(ipc_server_component_reselect_fn fn)
{
	s_component_reselect_provider = fn;
}

void
ipc_server_set_workspace_launch_provider(ipc_server_workspace_launch_fn fn)
{
	s_workspace_launch_provider = fn;
}

static ipc_server_workspace_hotkey_suspend_fn s_workspace_hotkey_suspend_provider = NULL;

void
ipc_server_set_workspace_hotkey_suspend_provider(ipc_server_workspace_hotkey_suspend_fn fn)
{
	s_workspace_hotkey_suspend_provider = fn;
}


/*
 *
 * Helper functions.
 *
 */

static xrt_result_t
validate_device_id(volatile struct ipc_client_state *ics, int64_t device_id, struct xrt_device **out_device)
{
	if (device_id >= XRT_SYSTEM_MAX_DEVICES) {
		IPC_ERROR(ics->server, "Invalid device ID (device_id >= XRT_SYSTEM_MAX_DEVICES)!");
		return XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_device *xdev = ics->server->idevs[device_id].xdev;
	if (xdev == NULL) {
		IPC_ERROR(ics->server, "Invalid device ID (xdev is NULL)!");
		return XRT_ERROR_IPC_FAILURE;
	}

	*out_device = xdev;

	return XRT_SUCCESS;
}

#define GET_XDEV_OR_RETURN(ics, device_id, out_device)                                                                 \
	do {                                                                                                           \
		xrt_result_t res = validate_device_id(ics, device_id, &out_device);                                    \
		if (res != XRT_SUCCESS) {                                                                              \
			return res;                                                                                    \
		}                                                                                                      \
	} while (0)

// #956: reject an out-of-range client swapchain/semaphore id before it indexes
// ics->xscs[] / ics->xcsems[] (raw wire uint32s indexing fixed arrays = OOB read/write).
#define IPC_CHECK_SWAPCHAIN_ID(ICS, ID) do { if ((ID) >= IPC_MAX_CLIENT_SWAPCHAINS) { IPC_ERROR((ICS)->server, "swapchain id %u out of range", (ID)); return XRT_ERROR_IPC_FAILURE; } } while (0)
#define IPC_CHECK_SEMAPHORE_ID(ICS, ID) do { if ((ID) >= IPC_MAX_CLIENT_SEMAPHORES) { IPC_ERROR((ICS)->server, "semaphore id %u out of range", (ID)); return XRT_ERROR_IPC_FAILURE; } } while (0)
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR) || defined(XRT_OS_ANDROID) || defined(XRT_OS_MACOS) ||                  \
    defined(COMP_MULTI_HAVE_WEAVE) || defined(COMP_MULTI_SHARED_SURFACE)
/*!
 * Fill surplus view slots [from, view_count) with valid poses.
 *
 * xrLocateViews always reports the system MAX view count (e.g. 4 for a display
 * whose Quad mode has 4 views), but the SR path below only computes poses for
 * the active eye_count (<=2). The caller (`ipc_handle_device_get_view_poses`)
 * sends ALL view_count poses to the client from an uninitialized stack array,
 * so any unfilled slot carries garbage -> invalid quaternion ->
 * xrLocateViews/xrEndFrame rejection (the app hangs on an infinite spinner
 * under the workspace). Mirror the in-process oxr_session_locate_views
 * extension: derive each surplus view from view 0 plus the device's per-view
 * eye offset, with identity orientation. These views are located but not
 * submitted (submit uses the active mode's view count).
 */
static void
fill_surplus_view_poses(struct xrt_device *xdev,
                        uint32_t from,
                        uint32_t view_count,
                        struct xrt_fov *out_fovs,
                        struct xrt_pose *out_poses)
{
	for (uint32_t i = from; i < view_count && i < XRT_MAX_VIEWS; i++) {
		out_poses[i].orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		out_poses[i].position = out_poses[0].position;
		if (xdev != NULL && xdev->hmd != NULL) {
			const struct xrt_vec3 *off = xdev->hmd->view_eye_offsets;
			out_poses[i].position.x += off[i].x - off[0].x;
			out_poses[i].position.y += off[i].y - off[0].y;
			out_poses[i].position.z += off[i].z - off[0].z;
			out_fovs[i] = xdev->hmd->distortion.fov[i];
		} else {
			out_fovs[i] = out_fovs[0];
		}
	}
}
#endif // D3D11 service || Android || macOS || comp_multi weave (Linux) — fill_surplus_view_poses

//! The element a zone-scoped locate is for, window px; NULL = the whole window.
XRT_MAYBE_UNUSED static const struct xrt_rect *
ipc_view_rig_zone_rect(const struct ipc_view_rig_info *rig, struct xrt_rect *storage)
{
	if (rig == NULL || rig->zone_valid == 0 || rig->zone_w_px <= 0 || rig->zone_h_px <= 0) {
		return NULL;
	}
	storage->offset.w = rig->zone_x_px; // xrt_offset names its fields w/h
	storage->offset.h = rig->zone_y_px;
	storage->extent.w = rig->zone_w_px;
	storage->extent.h = rig->zone_h_px;
	return storage;
}

/*!
 * XR_DXR_weave v27: a weave window's views are the 3D mode's (the client forwards
 * its count), whatever the display does now. In 2D a display processor may answer
 * with one centred eye, or coincident ones: make a set around it again. Distinct
 * eyes are left as they are.
 */
XRT_MAYBE_UNUSED static void
ipc_weave_window_eye_set(const struct ipc_view_rig_info *rig,
                         const struct xrt_vec3 *eye_relation,
                         struct xrt_eye_positions *eyes)
{
	uint32_t want = rig != NULL ? rig->render_view_count : 0;
	if (want < 2 || !eyes->valid) {
		return;
	}
	if (eyes->count > 1 && eyes->count < want) {
		want = eyes->count; // a tracked pair under a mode with more views stays a pair
	}
	const float ipd = (eye_relation != NULL && eye_relation->x > 0.0f) ? eye_relation->x : 0.063f;
	(void)u_mono_auto_2d_keep_eye_set(eyes, want, ipd);
}

/*!
 * XR_DXR_view_rig spec 4 (#2189): record in the rig reply the canvas this
 * locate's eyes were rebased by and the physical display plane, so the client
 * maps rig-scoped hand joints into the same frame as these views.
 */
XRT_MAYBE_UNUSED static void
fill_rig_canvas(struct ipc_info_locate_views_rig *r,
                float width_m,
                float height_m,
                struct xrt_vec3 center,
                struct xrt_quat orientation,
                bool has_orientation,
                const struct xrt_vec3 *nominal,
                const struct xrt_pose *phys_plane)
{
	r->canvas.valid = width_m > 0.0f && height_m > 0.0f ? 1u : 0u;
	r->canvas.width_m = width_m;
	r->canvas.height_m = height_m;
	r->canvas.center = center;
	r->canvas.orientation = orientation;
	r->canvas.has_orientation = has_orientation ? 1u : 0u;
	r->canvas.nominal_y_m = nominal->y;
	r->canvas.nominal_z_m = nominal->z;
	r->canvas.plane = *phys_plane;
}

/*
 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): follow navigation for IPC
 * clients. The kill switch is read in THIS process (the service), through the
 * settings chain like every managed name - the client's environment never
 * reaches it.
 */
DEBUG_GET_ONCE_BOOL_OPTION(view_rig_follow_nav, "DXR_VIEW_RIG_FOLLOW_NAV", true)

/*!
 * Compose the service's travelled rig onto a client's forwarded rig pose
 * (`P' = P o S_k(L)`, math/m_view_rig_follow.h) when the client chained the
 * NAVIGATION bit. @p wire_rig is the CLIENT's rig as it arrived - never the
 * workspace override (the controller owns view geometry) nor the qwerty
 * synthesis. @p canvas_height_m is the canvas this locate resolved (the display
 * rig's k). Records the result in @p rig_reply (may be NULL). Returns whether it
 * composed; @p inout_pose is untouched otherwise.
 */
XRT_MAYBE_UNUSED static bool
ipc_view_rig_follow(struct ipc_server *s,
                    const struct ipc_view_rig_info *wire_rig,
                    int64_t at_timestamp_ns,
                    float canvas_height_m,
                    struct xrt_pose *inout_pose,
                    struct ipc_info_locate_views_rig *rig_reply)
{
	if (rig_reply != NULL) {
		rig_reply->follow_applied = 0;
		rig_reply->follow_scaled = (struct xrt_pose)XRT_POSE_IDENTITY;
	}
	if (wire_rig == NULL || (wire_rig->follow_flags & IPC_VIEW_RIG_FOLLOW_NAVIGATION_BIT) == 0 ||
	    (wire_rig->rig_type != IPC_VIEW_RIG_DISPLAY && wire_rig->rig_type != IPC_VIEW_RIG_CAMERA)) {
		return false;
	}
	if (!debug_get_bool_option_view_rig_follow_nav()) {
		static bool warned_killed = false;
		if (!warned_killed) {
			warned_killed = true;
			IPC_WARN(s,
			         "XR_DXR_view_rig: a client asks its view rig to follow navigation, but the service's "
			         "DXR_VIEW_RIG_FOLLOW_NAV=0 - the declared pose is used unchanged. Logged once.");
		}
		return false;
	}
	struct xrt_rig_travel *rt = (s != NULL && s->xsysd != NULL) ? s->xsysd->rig_travel : NULL;
	struct xrt_pose travel;
	if (!xrt_rig_travel_get(rt, at_timestamp_ns, &travel)) {
		static bool warned_no_rig = false;
		if (!warned_no_rig) {
			warned_no_rig = true;
			IPC_WARN(s,
			         "XR_DXR_view_rig: a client asks its view rig to follow navigation, but the service "
			         "has no rig (no fly camera and no navigation device) - nothing to follow. Logged "
			         "once.");
		}
		return false;
	}
	const float k = wire_rig->rig_type == IPC_VIEW_RIG_CAMERA
	                    ? m_view_rig_follow_k_camera(wire_rig->m2v)
	                    : m_view_rig_follow_k_display(wire_rig->virtual_display_height, canvas_height_m);
	struct xrt_pose scaled;
	m_view_rig_follow_scale(&travel, k, &scaled);
	struct xrt_pose composed;
	m_view_rig_follow_apply(inout_pose, &scaled, &composed);
	*inout_pose = composed;
	if (rig_reply != NULL) {
		rig_reply->follow_applied = 1;
		rig_reply->follow_scaled = scaled;
	}
	static bool logged = false;
	if (!logged) {
		logged = true;
		IPC_WARN(s,
		         "XR_DXR_view_rig: first client view rig that follows navigation (spec 6), %s rig, "
		         "travel pos=(%.3f,%.3f,%.3f) k=%.3f.",
		         wire_rig->rig_type == IPC_VIEW_RIG_CAMERA ? "camera" : "display", scaled.position.x,
		         scaled.position.y, scaled.position.z, k);
	}
	return true;
}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
/*!
 * Try to get SR-aware view poses for IPC clients.
 * Returns true if SR view poses were computed, false to fall back to device poses.
 */
// rig / rig_reply (#396 W7, XR_DXR_view_rig over IPC): when `rig` carries a
// chained descriptor it drives the two-rig branch below exactly like the
// in-process oxr_session.c path — rig tunables replace the qwerty stereo
// state, the rig pose replaces the qwerty/zero display pose, and the
// use_qwerty_head forcing is lifted (the explicit descriptor is the knowledge
// that forcing substituted for). `rig_reply` (optional) receives the raw
// input set (XrViewDisplayRawDXR payload) + the world-space rig eyes. Both
// NULL on the legacy device_get_view_poses path — zero behavior change.
/*!
 * XR_DXR_display_info v25: the nominal viewer's eye pair for a fixed-viewer
 * client — straight in front of the display centre at @p nominal_z_m, one IPD
 * apart, untracked. Same rule as the in-process locate (oxr_session.c: the
 * nominal y never leaks into the eye, only into the parallax pivot).
 */
XRT_MAYBE_UNUSED static void
ipc_fixed_viewer_eyes(const struct xrt_vec3 *eye_relation, float nominal_z_m, struct xrt_eye_positions *out)
{
	const float ipd = (eye_relation != NULL && eye_relation->x > 0.0f) ? eye_relation->x : 0.063f;
	const float z = nominal_z_m > 0.0f ? nominal_z_m : 0.6f;
	memset(out, 0, sizeof(*out));
	out->count = 2;
	out->valid = true;
	out->is_tracking = false;
	out->eyes[0] = (struct xrt_eye_position){-ipd * 0.5f, 0.0f, z};
	out->eyes[1] = (struct xrt_eye_position){ipd * 0.5f, 0.0f, z};
}

/*!
 * Look-ahead for a present-owner client's view locates, in nanoseconds, from
 * DXR_WEAVE_LOCATE_HORIZON_US (0 or unset = none, today's behaviour).
 *
 * A present-owner weave session (XR_DXR_weave: the browser) runs no frame
 * loop, so it has no predicted display time and locates its views at "now"
 * (measured 2026-12-12: target minus now -0.2 ms at the median, against
 * +33 ms for an app with a frame loop). The page then renders with eyes that
 * are not predicted at all. This adds a route look-ahead to such a locate. A
 * knob until a mirror sweep picks the value and its permanent home.
 *
 * Only an ask at about "now" gets it: a caller that passes a real future
 * display time (XR_DXR_weave v23, XrWeaveOutputDisplayTimeDXR) is already
 * predicted, and adding the horizon on top would push its eyes past the frame.
 */
static int64_t
weave_locate_horizon_ns(void)
{
	static int64_t s_ns = -1;
	if (s_ns < 0) {
		const char *e = getenv("DXR_WEAVE_LOCATE_HORIZON_US");
		long v = (e != NULL && e[0] != 0) ? atol(e) : 0;
		if (v < 0 || v > 200000) {
			v = 0;
		}
		s_ns = (int64_t)v * 1000;
		if (v != 0) {
			U_LOG_W("#206: present-owner view locates are predicted %ld us ahead of the time asked "
			        "(DXR_WEAVE_LOCATE_HORIZON_US)",
			        v);
		}
	}
	return s_ns;
}

//! The knob's horizon for an ask at @p at_ns: none once the caller asks for a
//! time more than 2 ms ahead (it passed its own display time).
static int64_t
weave_locate_horizon_for_ns(int64_t at_ns)
{
	const int64_t h = weave_locate_horizon_ns();
	if (h == 0 || at_ns > (int64_t)os_monotonic_get_ns() + (int64_t)2000000) {
		return 0;
	}
	return h;
}

// weave_window_id (ADR-067): frame the views for this window object instead of the
// session's window; 0 = as ever.
static bool
ipc_try_get_sr_view_poses(volatile struct ipc_client_state *ics,
                          struct xrt_compositor *xc,
                          uint32_t weave_window_id,
                          struct xrt_device *xdev,
                          const struct xrt_vec3 *fallback_eye_relation,
                          int64_t at_timestamp_ns,
                          uint32_t view_count,
                          const struct ipc_view_rig_info *rig,
                          struct ipc_info_locate_views_rig *rig_reply,
                          struct xrt_space_relation *out_head_relation,
                          struct xrt_fov *out_fovs,
                          struct xrt_pose *out_poses)
{
	struct ipc_server *s = ics->server;
	if (ics->client_state.client_class == XRT_CLIENT_CLASS_PRESENT_OWNER) {
		at_timestamp_ns += weave_locate_horizon_for_ns(at_timestamp_ns);
	}
	// Log that we're being called (first call only)
	static bool first_call = true;
	if (first_call) {
		first_call = false;
		IPC_WARN(s, "ipc_try_get_sr_view_poses: FIRST CALL - view_count=%u xsysc=%p xsysd=%p",
		         view_count, (void*)s->xsysc, (void*)s->xsysd);
		IPC_WARN(s, "  IPC server xdev=%p (%s)", (void*)xdev, xdev ? xdev->str : "NULL");
	}

	if (view_count < 1 || view_count > XRT_MAX_VIEWS) {
		static bool logged_view_count = false;
		if (!logged_view_count) {
			logged_view_count = true;
			IPC_WARN(s, "ipc_try_get_sr_view_poses: view_count=%u out of range, skipping", view_count);
		}
		return false;
	}

	if (s->xsysc == NULL) {
		static bool logged_null_xsysc = false;
		if (!logged_null_xsysc) {
			logged_null_xsysc = true;
			IPC_WARN(s, "ipc_try_get_sr_view_poses: xsysc is NULL, skipping SR poses");
		}
		return false;
	}

	// Check if we have D3D11 service compositor with SR
	if (!comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		static bool logged_not_d3d11_service = false;
		if (!logged_not_d3d11_service) {
			logged_not_d3d11_service = true;
			IPC_WARN(s, "ipc_try_get_sr_view_poses: NOT d3d11_service compositor, skipping SR poses");
		}
		return false;
	}

	// ADR-052 D2 — per-screen views of a workspace tile: a window wholly (or,
	// for this one-view-set locate, mostly) on another presenter's screen is
	// framed from THAT screen's eyes, geometry and nominal viewer, not the
	// primary's. False for everything else (a non-workspace client, a tile on
	// the primary, a one-presenter workspace): the path below is unchanged.
	// Headless relays own no window and are never tiles.
	struct xrt_window_metrics ws_wm = {0};
	struct xrt_eye_positions ws_eyes = {0};
	struct xrt_vec3 ws_nominal = {0};
	const bool ws_framed =
	    xc != NULL && weave_window_id == 0 &&
	    comp_d3d11_service_get_client_workspace_view_frame(s->xsysc, xc, &ws_wm, &ws_eyes, &ws_nominal);
	// A weave window's eyes, from its own display processor when that is on the
	// session screen. The session's getters below answer for whichever window the
	// engine holds as current.
	struct xrt_eye_positions window_eyes = {0};
	const bool have_window_eyes =
	    weave_window_id != 0 && !ics->fixed_viewer &&
	    comp_d3d11_service_weave_window_get_eyes(xc, weave_window_id, at_timestamp_ns, &window_eyes) &&
	    window_eyes.valid && window_eyes.count > 0;
	if (have_window_eyes) {
		ipc_weave_window_eye_set(rig, fallback_eye_relation, &window_eyes);
	}

	// Get eye positions from SR weaver (currently 2 eyes; array for future N-view)
	struct xrt_vec3 raw_eyes[XRT_MAX_VIEWS] = {0};
	uint32_t eye_count = (view_count < 2) ? view_count : 2; // DP currently reports max 2
	// XR_DXR_display_info v25: a fixed-viewer client is framed for the nominal
	// viewer of the screen it is framed against — never the DP's tracked eyes
	// (its weave keeps those) and never a provider's.
	const bool fixed_viewer = ics->fixed_viewer;
	struct xrt_eye_positions fixed_eyes = {0};
	if (fixed_viewer) {
		ipc_fixed_viewer_eyes(fallback_eye_relation,
		                      ws_framed ? ws_nominal.z : s->xsysc->info.nominal_viewer_z_m, &fixed_eyes);
		for (uint32_t i = 0; i < eye_count; i++) {
			raw_eyes[i] =
			    (struct xrt_vec3){fixed_eyes.eyes[i].x, fixed_eyes.eyes[i].y, fixed_eyes.eyes[i].z};
		}
	} else if (ws_framed) {
		// That screen's eyes, in its own display space (the window metrics
		// below are in the same space). A one-eye answer is used for both.
		for (uint32_t i = 0; i < eye_count; i++) {
			const uint32_t k = (i < ws_eyes.count) ? i : 0;
			raw_eyes[i] = (struct xrt_vec3){ws_eyes.eyes[k].x, ws_eyes.eyes[k].y, ws_eyes.eyes[k].z};
		}
	} else {
		struct xrt_vec3 left_eye, right_eye;
		// Ask THIS client's DP (#625). Each client gets its own DP at
		// session-create, so a client that never renders a frame — the
		// browser's submit-only weave session, say — still has a live,
		// tracking DP. The xc-less query could only see the compositor that
		// rendered most recently, so such a client failed here and silently
		// fell through to device-default view poses (rig_applied=0): a
		// static, symmetric frustum with the rig and zone rect ignored.
		// xc == NULL (headless relay) keeps the previous behaviour.
		// N6 Part 1 (#2144): at the locate's display time, not "latest".
		bool have_dp_pair = false;
		if (weave_window_id == 0) {
			have_dp_pair = comp_d3d11_service_get_predicted_eye_positions_for_client_at(
			    s->xsysc, xc, at_timestamp_ns, &left_eye, &right_eye);
		} else if (have_window_eyes) {
			const uint32_t k = window_eyes.count > 1 ? 1 : 0;
			left_eye =
			    (struct xrt_vec3){window_eyes.eyes[0].x, window_eyes.eyes[0].y, window_eyes.eyes[0].z};
			right_eye =
			    (struct xrt_vec3){window_eyes.eyes[k].x, window_eyes.eyes[k].y, window_eyes.eyes[k].z};
			have_dp_pair = true;
		}
		// ADR-054 N6 Part 2: the primary screen's viewer source — the
		// service-hosted provider when the arbitration chose one (the DP
		// does not track, policy EXTERNAL_OK), else the DP's pair unchanged.
		struct xrt_eye_positions pair = {0};
		if (have_dp_pair) {
			pair.count = 2;
			pair.valid = true;
			pair.eyes[0] = (struct xrt_eye_position){left_eye.x, left_eye.y, left_eye.z};
			pair.eyes[1] = (struct xrt_eye_position){right_eye.x, right_eye.y, right_eye.z};
		}
		const bool spliced =
		    ipc_viewer_override_eyes(ics, XRT_VIEWER_SCREEN_PRIMARY, at_timestamp_ns, &pair, have_dp_pair);
		if (!have_dp_pair && !spliced && comp_d3d11_service_weave_idle_released(s->xsysc)) {
			// A weave present-owner that stopped submitting (a browser window
			// the user sent to 2D, a page with its tile withheld) has no DP on
			// purpose. It still renders, so it keeps its view rig, framed for
			// the nominal viewer: returning false here would hand it the
			// device-default poses, a symmetric frustum with the rig and the
			// element rect ignored, and its picture would change size and
			// place a few seconds after it stopped weaving.
			// ONE eye, at the nominal viewer's centre, for every view: what it
			// renders is shown flat (nothing weaves it), so a pair would show
			// one eye of two, half an eye distance off centre, where the
			// tracked 2D view it had until the release was a single eye.
			static bool logged_idle_nominal = false;
			if (!logged_idle_nominal) {
				logged_idle_nominal = true;
				IPC_WARN(s,
				         "ipc_try_get_sr_view_poses: no display processor while weave-idle "
				         "released, views framed for one eye at the nominal viewer");
			}
			struct xrt_eye_positions nominal = {0};
			ipc_fixed_viewer_eyes(fallback_eye_relation, s->xsysc->info.nominal_viewer_z_m, &nominal);
			left_eye = (struct xrt_vec3){0.5f * (nominal.eyes[0].x + nominal.eyes[1].x),
			                             0.5f * (nominal.eyes[0].y + nominal.eyes[1].y),
			                             0.5f * (nominal.eyes[0].z + nominal.eyes[1].z)};
			right_eye = left_eye;
		} else if (!have_dp_pair && !spliced && weave_window_id != 0) {
			// ADR-067: nothing on the session screen sees the viewer for this
			// window yet. It is still framed for its own rect, from the nominal
			// viewer: the device poses know no window at all.
			struct xrt_eye_positions nominal = {0};
			ipc_fixed_viewer_eyes(fallback_eye_relation, s->xsysc->info.nominal_viewer_z_m, &nominal);
			left_eye = (struct xrt_vec3){nominal.eyes[0].x, nominal.eyes[0].y, nominal.eyes[0].z};
			right_eye = (struct xrt_vec3){nominal.eyes[1].x, nominal.eyes[1].y, nominal.eyes[1].z};
		} else if (!have_dp_pair && !spliced) {
			static bool logged_no_eye_pos = false;
			if (!logged_no_eye_pos) {
				logged_no_eye_pos = true;
				IPC_WARN(s, "ipc_try_get_sr_view_poses: get_predicted_eye_positions FAILED, skipping");
			}
			return false;
		}
		if (spliced) {
			left_eye = (struct xrt_vec3){pair.eyes[0].x, pair.eyes[0].y, pair.eyes[0].z};
			right_eye = (struct xrt_vec3){pair.eyes[1].x, pair.eyes[1].y, pair.eyes[1].z};
		}
		raw_eyes[0] = left_eye;
		if (eye_count > 1) raw_eyes[1] = right_eye;
	}

	// XR_DXR_view_rig raw channel (#396 W7): report the DP's eyes VERBATIM —
	// the FULL per-view set the DP provides (sim_display fills N for >2-view
	// modes; Leia is 2-view), not the 2-eye render pair above. The runtime
	// never synthesizes eyes; multi-view fill is the DP's responsibility, so
	// the raw consumer (WebXR bridge / aware app over IPC) gets every view's
	// eye — not a truncated 2. Raw is the untransformed input set (pre
	// window/canvas rebase below — the consumer applies the resolve itself).
	// Timestamp + tracking lock come from the same full DP eye query.
	if (rig_reply != NULL) {
		struct xrt_eye_positions full_eyes = {0};
		if (fixed_viewer) {
			full_eyes = fixed_eyes; // XR_DXR_display_info v25: the nominal pair
		} else if (ws_framed) {
			full_eyes = ws_eyes; // the framing screen's set (ADR-052 D2)
		} else if (have_window_eyes) {
			full_eyes = window_eyes; // ADR-067
		}
		bool have_full =
		    fixed_viewer || ws_framed || have_window_eyes ||
		    (weave_window_id == 0 && comp_d3d11_service_get_predicted_eye_positions_full_for_client_at(
		                                 s->xsysc, xc, at_timestamp_ns, &full_eyes));
		// ADR-054 N6 Part 2: the raw channel reports the eyes the views
		// follow — the provider's on a screen routed to it (primary only
		// here; a workspace tile framed on another screen keeps its DP's).
		if (!ws_framed && ipc_viewer_override_eyes(ics, XRT_VIEWER_SCREEN_PRIMARY, at_timestamp_ns, &full_eyes,
		                                           have_full && full_eyes.valid)) {
			have_full = true;
		}
		if (have_full && full_eyes.valid) {
			uint32_t raw_n = full_eyes.count;
			if (raw_n > XRT_MAX_VIEWS) {
				raw_n = XRT_MAX_VIEWS;
			}
			for (uint32_t i = 0; i < raw_n; i++) {
				rig_reply->raw.eyes[i] = (struct xrt_vec3){
				    full_eyes.eyes[i].x, full_eyes.eyes[i].y, full_eyes.eyes[i].z};
			}
			rig_reply->raw.eye_count = raw_n;
			rig_reply->raw.sample_time_ns = full_eyes.timestamp_ns;
			rig_reply->raw.is_tracking = full_eyes.is_tracking ? 1u : 0u;
		} else {
			// Full query unavailable — fall back to the 2-eye render pair.
			for (uint32_t i = 0; i < eye_count; i++) {
				rig_reply->raw.eyes[i] = raw_eyes[i];
			}
			rig_reply->raw.eye_count = eye_count;
		}
		rig_reply->raw.valid = 1;
	}

	// Get screen dimensions for Kooima FOV
	// Try per-client window metrics first (workspace mode dynamic windows),
	// then fall back to global window metrics, then display dimensions.
	//
	// Headless clients (xc == NULL) — e.g., the WebXR bridge — don't
	// render and don't own a window. They relay raw DP-tracked eye
	// positions to a browser-side app that does its own window-relative
	// math. Skip the window lookup entirely; return display-centric eyes.
	float screen_width_m, screen_height_m;
	float eye_offset_x = 0.0f, eye_offset_y = 0.0f, eye_offset_z = 0.0f;
	struct xrt_quat win_orient = {0, 0, 0, 1};
	bool win_has_orientation = false;
	bool headless_client = (xc == NULL);
	// ADR-047 Amendment 4, addendum: a zone-scoped locate of an element that
	// lies wholly on a NON-primary screen of a window woven per screen is framed
	// against that screen — its eyes, its nominal viewer, its geometry.
	bool zone_reframed = false;
	struct xrt_segment_metric zone_screen = {0};
	{
		struct xrt_window_metrics wm = {0};
		bool have_wm = false;
		bool wm_from_app_window = false;

		// Per-client metrics: virtual window size + center offset from pose
		if (ws_framed) {
			// ADR-052 D2: the tile as seen from the screen it is on.
			wm = ws_wm;
			have_wm = wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f;
		} else if (weave_window_id != 0) {
			// ADR-067: this window or, until it is placed, the display. Never
			// the session's or the service's window.
			have_wm = comp_d3d11_service_weave_window_get_metrics(xc, weave_window_id, &wm) && wm.valid &&
			          wm.window_width_m > 0.0f && wm.window_height_m > 0.0f;
		} else if (xc != NULL) {
			have_wm = comp_d3d11_service_get_client_window_metrics(s->xsysc, xc, &wm) &&
			          wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f;
		}
		// XR_DXR_view_rig locates (#396 W7): non-workspace IPC clients have
		// no virtual-window slot, so the per-client lookup above fails and
		// the math would run against the GLOBAL service window (native-res,
		// effectively display-scoped) — but the in-process path is always
		// scoped to the APP's window for external-window apps, and the rig
		// A/B (runtime-vs-app math) only matches if the server consumes the
		// same window rect the app's own math does. Resolve it from the
		// client's real HWND, BEFORE the global fallback. Legacy locates
		// (rig_reply == NULL) keep today's behavior exactly.
		if (!have_wm && !headless_client && rig_reply != NULL && xc != NULL && weave_window_id == 0) {
			have_wm = comp_d3d11_service_get_client_app_window_metrics(s->xsysc, xc, &wm) &&
			          wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f;
			wm_from_app_window = have_wm;
			static bool hwnd_wm_logged = false;
			if (!hwnd_wm_logged && have_wm) {
				hwnd_wm_logged = true;
				IPC_WARN(s, "VIEW-RIG IPC: window-scoped via client HWND (%ux%u px, %.4fx%.4fm)",
				         wm.window_pixel_width, wm.window_pixel_height,
				         wm.window_width_m, wm.window_height_m);
			}
		}
		// Global window metrics fallback — skipped for headless clients so
		// the bridge doesn't pick up Chrome's window offset and double-
		// subtract it from eye positions sent onward to the browser sample.
		if (!have_wm && !headless_client && weave_window_id == 0) {
			have_wm = comp_d3d11_service_get_window_metrics(s->xsysc, &wm) &&
			          wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f;
		}

		// ADR-047 Amendment 4, addendum (displayxr-browser-pvt#272): a
		// present-owner's bound window can be woven per screen; its locates
		// were still framed from the primary screen (the session DP's eyes, the
		// window relative to the primary's display). An element that lies
		// WHOLLY on another screen now gets that screen's eyes and is framed
		// against that screen's display: swap in the whole window relative to
		// it, and the zone rebase below places the element on it exactly as it
		// places one on the primary. A straddling element, an element on the
		// primary, and every window on one screen keep the framing above, byte
		// for byte (no per-screen table exists for a window on one screen: the
		// lookup answers false before anything else is touched). Per-part views
		// for a straddling element need a second view set per element
		// (displayxr-browser-pvt#272).
		if (have_wm && wm_from_app_window && rig != NULL && rig->zone_valid != 0 && rig->zone_w_px > 0 &&
		    rig->zone_h_px > 0) {
			struct xrt_rect zone_rect;
			zone_rect.offset.w = rig->zone_x_px; // xrt_offset names its fields w/h
			zone_rect.offset.h = rig->zone_y_px;
			zone_rect.extent.w = rig->zone_w_px;
			zone_rect.extent.h = rig->zone_h_px;
			struct xrt_segment_metrics wseg;
			uint32_t k = 0;
			struct xrt_window_metrics swm;
			// That screen's DP must have eyes for it (a segment with no DP is
			// flat 2D anyway): otherwise the element keeps the primary's views.
			if (comp_d3d11_service_get_zone_weave_screen(s->xsysc, xc, &zone_rect, wm.window_pixel_width,
			                                             wm.window_pixel_height, &wseg, &k) &&
			    wseg.seg[k].have_eyes && wseg.seg[k].eyes.valid && wseg.seg[k].eyes.count > 0 &&
			    u_weave_segment_window_metrics(&wseg, k, &swm)) {
				wm = swm;
				zone_reframed = true;
				zone_screen = wseg.seg[k];
				// Change-only (never per frame): which screen elements were
				// last re-framed onto. Not logged back: a page with elements on
				// both screens would flip it every locate.
				static uint64_t s_zone_screen_logged = 0;
				if (zone_screen.screen_id != s_zone_screen_logged) {
					s_zone_screen_logged = zone_screen.screen_id;
					IPC_WARN(
					    s,
					    "multi-screen: element (%d,%d %dx%d) wholly on screen 0x%016llx - views "
					    "from that screen's eyes and geometry (ADR-047 Amendment 4 addendum)",
					    rig->zone_x_px, rig->zone_y_px, rig->zone_w_px, rig->zone_h_px,
					    (unsigned long long)zone_screen.screen_id);
				}
			}
		}

		// ADR-067: the same for a weave window, from ITS table: the element (or,
		// without one, the whole window) that lies wholly on another screen.
		if (have_wm && weave_window_id != 0) {
			struct xrt_segment_metrics wseg;
			struct u_weave_reframe rf;
			struct xrt_rect zr;
			const struct xrt_rect *zp = ipc_view_rig_zone_rect(rig, &zr);
			if (ipc_weave_window_segments(ics, weave_window_id, &wseg) &&
			    u_weave_locate_reframe(&wseg, zp, wm.window_pixel_width, wm.window_pixel_height, &rf)) {
				wm = rf.wm;
				zone_reframed = true;
				zone_screen = wseg.seg[rf.segment_index];
			}
		}

		// XR_DXR_display_zones P5 — zone-scoped locate over IPC: rebase
		// the resolved window metrics to the client's forwarded zone rect,
		// exactly like the in-process oxr_session.c zone block. The rect
		// IS the canvas: everything below (Kooima meters, eye offsets,
		// the raw canvas rect) then describes the zone with zero further
		// changes. Read from the wire `rig` BEFORE the workspace-override
		// substitution below — the zone is the app's framing request and
		// is honored regardless of who owns the rig.
		//
		// Workspace caveat (v1, ADR-027): for a workspace client the
		// metrics describe a VIRTUAL window whose meters aren't tied to
		// the display pixel pitch, so the rebase below is approximate
		// there — zones under a workspace are deferred anyway (the
		// service compositor doesn't consume zone layers yet).
		if (have_wm && rig != NULL && rig->zone_valid != 0) {
			struct u_canvas_rect zone_canvas = {
			    .valid = true,
			    .x = rig->zone_x_px,
			    .y = rig->zone_y_px,
			    .w = (uint32_t)rig->zone_w_px,
			    .h = (uint32_t)rig->zone_h_px,
			};
			u_canvas_apply_to_metrics(&wm, &zone_canvas);
			static bool zone_locate_logged = false;
			if (!zone_locate_logged) {
				zone_locate_logged = true;
				IPC_WARN(s, "ZONES IPC: first zone-scoped locate, rect=(%d,%d %dx%d) px",
				         rig->zone_x_px, rig->zone_y_px, rig->zone_w_px, rig->zone_h_px);
			}
		}

		if (have_wm) {
			screen_width_m = wm.window_width_m;
			screen_height_m = wm.window_height_m;
			eye_offset_x = wm.window_center_offset_x_m;
			eye_offset_y = wm.window_center_offset_y_m;
			eye_offset_z = wm.window_center_offset_z_m;
			// A never-filled (zero) quaternion is the identity.
			win_has_orientation = u_canvas_window_orientation(&wm, &win_orient);
			// XR_DXR_view_rig raw channel: the effective canvas on the
			// panel — wm already describes the canvas sub-rect when one
			// is set (u_canvas_apply_to_metrics), the client area
			// otherwise. Same gate as the screen dims above so rect and
			// meters always describe the same canvas.
			if (rig_reply != NULL && wm.valid) {
				rig_reply->raw.rect_x_px = wm.window_screen_left - wm.display_screen_left;
				rig_reply->raw.rect_y_px = wm.window_screen_top - wm.display_screen_top;
				rig_reply->raw.rect_w_px = (int32_t)wm.window_pixel_width;
				rig_reply->raw.rect_h_px = (int32_t)wm.window_pixel_height;
				rig_reply->raw.size_w_m = wm.window_width_m;
				rig_reply->raw.size_h_m = wm.window_height_m;
			}
		} else if (!comp_d3d11_service_get_display_dimensions(s->xsysc, &screen_width_m, &screen_height_m)) {
			static bool logged_no_dims = false;
			if (!logged_no_dims) {
				logged_no_dims = true;
				IPC_WARN(s, "ipc_try_get_sr_view_poses: get_display_dimensions FAILED, skipping SR poses");
			}
			return false;
		}
	}

	// ADR-047 Amendment 4, addendum: the re-framed element's eyes are its
	// screen's (that screen's display space, the frame wm now describes), both
	// for the render pair and the raw channel.
	if (zone_reframed) {
		// ADR-054 N6 Part 2: that screen's viewer source — the provider,
		// mapped into its display space, when the arbitration routed it there.
		(void)ipc_viewer_override_eyes(ics, zone_screen.screen_id, at_timestamp_ns, &zone_screen.eyes, true);
		if (fixed_viewer) {
			// XR_DXR_display_info v25: that screen's nominal viewer.
			ipc_fixed_viewer_eyes(fallback_eye_relation, zone_screen.nominal_viewer_z_m, &zone_screen.eyes);
		}
		if (weave_window_id != 0) {
			ipc_weave_window_eye_set(rig, fallback_eye_relation, &zone_screen.eyes);
		}
		const struct xrt_eye_positions *ze = &zone_screen.eyes;
		const uint32_t zn = ze->count < XRT_MAX_VIEWS ? ze->count : XRT_MAX_VIEWS;
		for (uint32_t i = 0; i < eye_count; i++) {
			const uint32_t src = i < zn ? i : zn - 1;
			raw_eyes[i] = (struct xrt_vec3){ze->eyes[src].x, ze->eyes[src].y, ze->eyes[src].z};
		}
		if (rig_reply != NULL) {
			for (uint32_t i = 0; i < zn; i++) {
				rig_reply->raw.eyes[i] = (struct xrt_vec3){ze->eyes[i].x, ze->eyes[i].y, ze->eyes[i].z};
			}
			rig_reply->raw.eye_count = zn;
			rig_reply->raw.sample_time_ns = ze->timestamp_ns;
			rig_reply->raw.is_tracking = ze->is_tracking ? 1u : 0u;
			rig_reply->raw.valid = 1;
		}
	}

	// #575: render input — 2D / mono collapses to a CENTERED eye so the
	// off-axis Kooima frustum is symmetric and matches the centered pose oxr
	// derives for mono (active_view_count==1). The gate is the ACTIVE mode's
	// view count, forwarded by the client in rig->render_view_count (the
	// located view_count is the app's stereo view-config — always 2 for Leia —
	// and does NOT drop in 2D). This is the Windows D3D11-service analogue of
	// the #521 collapse already in ipc_try_get_android_view_poses; without it
	// the SR path returned the per-eye (off-axis) fovs[0], oxr centroided the
	// pose but kept fovs[0] → center origin + left-eye frustum → 2D left-shift.
	// The raw channel above already reported the verbatim per-eye set, so
	// collapsing the render pair here doesn't affect the app's HUD face-dots.
	{
		uint32_t active_view_count = view_count;
		if (rig != NULL && rig->render_view_count > 0) {
			active_view_count = rig->render_view_count;
		}
		if (active_view_count == 1 && eye_count > 1) {
			raw_eyes[0] = (struct xrt_vec3){
			    0.5f * (raw_eyes[0].x + raw_eyes[1].x),
			    0.5f * (raw_eyes[0].y + raw_eyes[1].y),
			    0.5f * (raw_eyes[0].z + raw_eyes[1].z)};
			eye_count = 1;
		}
	}

	// Transform eyes to window-local frame:
	// 1. Subtract window position (eye relative to window center)
	// 2. If rotated, apply inverse rotation (eye in window's local space)
	for (uint32_t i = 0; i < eye_count; i++) {
		struct xrt_vec3 delta = {
		    raw_eyes[i].x - eye_offset_x,
		    raw_eyes[i].y - eye_offset_y,
		    raw_eyes[i].z - eye_offset_z};
		if (win_has_orientation) {
			struct xrt_quat inv_q;
			math_quat_invert(&win_orient, &inv_q);
			math_quat_rotate_vec3(&inv_q, &delta, &raw_eyes[i]);
		} else {
			raw_eyes[i] = delta;
		}
	}

	// Log success on first successful call
	static bool first_success = true;
	if (first_success) {
		first_success = false;
		IPC_WARN(s, "ipc_try_get_sr_view_poses: SUCCESS! eyes=%u screen=%.3fx%.3fm offset=(%.3f,%.3f)",
		         eye_count, screen_width_m, screen_height_m,
		         eye_offset_x, eye_offset_y);
	}

	// Get qwerty device pose as "player transform"
	struct xrt_space_relation qwerty_relation = XRT_SPACE_RELATION_ZERO;
	xrt_result_t xret = xrt_device_get_tracked_pose(xdev, XRT_INPUT_GENERIC_HEAD_POSE,
	                                                 at_timestamp_ns, &qwerty_relation);

	// Log qwerty pose retrieval (first call only)
	static bool first_qwerty_log = true;
	if (first_qwerty_log) {
		first_qwerty_log = false;
		IPC_WARN(s, "ipc_try_get_sr_view_poses: Qwerty xdev=%p (%s) xret=%d flags=0x%x",
		         (void*)xdev, xdev ? xdev->str : "NULL", xret, qwerty_relation.relation_flags);
		IPC_WARN(s, "  qwerty pose: pos=(%.3f,%.3f,%.3f) ori=(%.3f,%.3f,%.3f,%.3f)",
		         qwerty_relation.pose.position.x, qwerty_relation.pose.position.y, qwerty_relation.pose.position.z,
		         qwerty_relation.pose.orientation.x, qwerty_relation.pose.orientation.y,
		         qwerty_relation.pose.orientation.z, qwerty_relation.pose.orientation.w);
	}

	// Rate-limited logging to detect pose changes
	static int pose_log_counter = 0;
	static bool pose_changed_logged = false;
	bool ori_non_identity = qwerty_relation.pose.orientation.x != 0.0f ||
	                        qwerty_relation.pose.orientation.y != 0.0f ||
	                        qwerty_relation.pose.orientation.z != 0.0f ||
	                        qwerty_relation.pose.orientation.w != 1.0f;
	bool pos_non_default = qwerty_relation.pose.position.x != 0.0f ||
	                       qwerty_relation.pose.position.y != 1.6f ||
	                       qwerty_relation.pose.position.z != 0.0f;
	if ((ori_non_identity || pos_non_default) && !pose_changed_logged) {
		pose_changed_logged = true;
		IPC_WARN(s, "ipc_try_get_sr_view_poses: POSE CHANGED! pos=(%.3f,%.3f,%.3f) ori=(%.3f,%.3f,%.3f,%.3f)",
		         qwerty_relation.pose.position.x, qwerty_relation.pose.position.y, qwerty_relation.pose.position.z,
		         qwerty_relation.pose.orientation.x, qwerty_relation.pose.orientation.y,
		         qwerty_relation.pose.orientation.z, qwerty_relation.pose.orientation.w);
	}
	// Also log periodically (every 300 frames = ~5 sec at 60fps) if pose is still identity
	if (++pose_log_counter >= 300) {
		pose_log_counter = 0;
		if (!pose_changed_logged) {
			IPC_WARN(s, "ipc_try_get_sr_view_poses: pose still identity after input");
		}
	}

	// #964: per-client — "does the RUNTIME own this client's window", i.e. is
	// its presenter the service window (hosted). Was previously answered from
	// whichever client committed last.
	bool compositor_owns_window = comp_d3d11_service_owns_window(s->xsysc, xc);

	// Workspace-mode distinction: the workspace compositor renders the workspace UI
	// via DP eye tracker (Kooima) with no qwerty offset — otherwise WASD
	// would shift the entire workspace UI. But Chrome WebXR running inside the
	// workspace is like non-workspace Chrome on a smaller screen: it wants qwerty
	// as the player transform so WASD walks inside its scene.
	//
	// Discriminator between Chrome and handle apps in workspace mode:
	// XR_EXT_win32_appcontainer_compatible. Chrome WebXR enables this
	// extension because it's sandboxed; handle apps don't. In non-workspace mode,
	// Chrome runs with has_external_window=false (no HWND passed to the
	// runtime — it renders into its WebGL canvas) and goes through the
	// client-side Kooima path with stereo tunables. In workspace mode, Chrome
	// passes its tab HWND for window-metrics so has_external_window=true,
	// dropping it onto the server's IPC view-pose path. Without this
	// flag, server can't tell Chrome apart from a handle app and either
	// breaks Chrome's convergence (default tunables) or breaks handle
	// apps (stereo tunables with qwerty head). With the flag, we route
	// each to the formulation it had in non-workspace mode.
	//
	// `comp_d3d11_service_owns_window` is false across the board in workspace
	// mode (intentional — it suppresses qwerty for workspace-controller-self rendering).
	// Here we re-enable qwerty on a per-session basis.
	bool workspace_mode = s->xsysc != NULL && s->xsysc->info.workspace_mode;
	unsigned long workspace_pid = get_orchestrator_workspace_pid();
	bool is_workspace_controller_session =
	    workspace_pid != 0 &&
	    (unsigned long)ics->client_state.pid == workspace_pid;
	bool is_appcontainer_app =
	    ics->client_state.info.ext_win32_appcontainer_compatible_enabled;
	bool use_qwerty_head = compositor_owns_window ||
	                       (workspace_mode && !is_workspace_controller_session && is_appcontainer_app);

	struct xrt_vec3 display_pos = qwerty_relation.pose.position;
	struct xrt_quat display_ori = qwerty_relation.pose.orientation;

	// Query qwerty stereo state for camera-centric controls
#ifdef XRT_BUILD_DRIVER_QWERTY
	struct qwerty_view_state stereo_state = {0};
	bool have_stereo_state = false;
	{
		// Build xrt_device* array from ipc_server idevs
		struct xrt_device *xdevs[XRT_SYSTEM_MAX_DEVICES] = {0};
		for (size_t i = 0; i < XRT_SYSTEM_MAX_DEVICES; i++) {
			xdevs[i] = s->idevs[i].xdev;
		}
		have_stereo_state = qwerty_get_view_state(xdevs, XRT_SYSTEM_MAX_DEVICES, &stereo_state);
	}
#else
	struct { bool camera_mode; float ipd_factor, parallax_factor, inv_convergence_distance,
	         half_tan_vfov, m2v, virtual_display_height, perspective_factor,
	         nominal_viewer_z, screen_height_m; } stereo_state = {0};
	bool have_stereo_state = false;
#endif

	out_head_relation->relation_flags = XRT_SPACE_RELATION_POSITION_VALID_BIT |
	                                    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                    XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	                                    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT;

	// Headless-client fast path (WebXR bridge). Skip display3d/camera3d
	// processing entirely — those functions scale eyes by perspectiveFactor
	// × m2v, apply ipd/parallax factors, and transform via the qwerty pose.
	// The bridge just relays raw DP-tracked eye positions to a browser app
	// which does its own Kooima math and window-relative transformations.
	// Return the raw display-centric eyes and device-default FOVs.
	if (headless_client) {
		out_head_relation->pose.position = (struct xrt_vec3){0, 0, 0};
		out_head_relation->pose.orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		for (uint32_t i = 0; i < eye_count; i++) {
			out_poses[i].position = raw_eyes[i];
			out_poses[i].orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
			if (xdev != NULL && xdev->hmd != NULL && i < XRT_MAX_VIEWS) {
				out_fovs[i] = xdev->hmd->distortion.fov[i];
			} else {
				out_fovs[i] = (struct xrt_fov){0};
			}
		}
		fill_surplus_view_poses(xdev, eye_count, view_count, out_fovs, out_poses);

		// XR_DXR_view_rig raw channel (#396 W7 bridge-raw tail): complete the
		// raw block for headless relays. Eyes/count/sampleTime/isTracking were
		// captured above (verbatim, pre-rebase — and the rebase is a no-op for
		// headless clients, so raw eyes == out_poses positions by
		// construction). The window-keyed display_pose + canvas fields are
		// skipped above (no window lookup runs for headless), so fill them
		// here: identity display plane (matches the identity head this path
		// returns) and the full display rect (a relay owns no window). Mirrors
		// the in-process oxr_session.c display-rect fallback semantics.
		if (rig_reply != NULL) {
			rig_reply->raw.display_pose = (struct xrt_pose){{0, 0, 0, 1}, {0, 0, 0}};
			rig_reply->raw.rect_x_px = 0;
			rig_reply->raw.rect_y_px = 0;
			rig_reply->raw.rect_w_px = (int32_t)s->xsysc->info.display_pixel_width;
			rig_reply->raw.rect_h_px = (int32_t)s->xsysc->info.display_pixel_height;
			rig_reply->raw.size_w_m = screen_width_m;
			rig_reply->raw.size_h_m = screen_height_m;
		}
		return true;
	}

	// Workspace rig override (#396 W7): in workspace mode an app's own rig is
	// honored by default (app visual policy within its canvas), but the
	// controller can take over via xrSetWorkspaceViewRigDXR. When an override
	// is set, substitute it for the forwarded rig on NON-controller locates —
	// this is the sole enforcement point ("workspace can own view geometry"),
	// no client-side gate. The controller's own chrome locates (caller PID ==
	// workspace controller PID) keep whatever they chained. ws_override is
	// function-scoped so `rig` can point at it for the rest of this call.
	// Spec 6: the CLIENT's rig as it arrived, before the workspace override or
	// the qwerty synthesis below may replace `rig` - only it may follow.
	const struct ipc_view_rig_info *wire_rig = rig;
	struct ipc_view_rig_info ws_override;
	{
		unsigned long caller_pid = (unsigned long)ics->client_state.pid;
		bool is_controller = s->workspace_controller_pid != 0 && caller_pid == s->workspace_controller_pid;
		struct xrt_view_rig ws_rig;
		if (!is_controller && comp_d3d11_service_get_workspace_view_rig(s->xsysc, &ws_rig) &&
		    ws_rig.type != XRT_VIEW_RIG_NONE) {
			ws_override = (struct ipc_view_rig_info){
			    .rig_type = (ws_rig.type == XRT_VIEW_RIG_CAMERA) ? IPC_VIEW_RIG_CAMERA : IPC_VIEW_RIG_DISPLAY,
			    .pose = ws_rig.pose,
			    .virtual_display_height = ws_rig.virtual_display_height,
			    .perspective_factor = ws_rig.perspective_factor,
			    .inv_convergence_distance = ws_rig.inv_convergence_distance,
			    .half_tan_vfov = ws_rig.half_tan_vfov,
			    .m2v = ws_rig.m2v,
			    .ipd_factor = ws_rig.ipd_factor,
			    .parallax_factor = ws_rig.parallax_factor,
			    // #575 (workspace leg): the controller override replaces the app's
			    // rig GEOMETRY, but the app's active-mode view count is NOT geometry
			    // — it's the 2D/3D collapse signal ipc_try_get_sr_view_poses needs to
			    // fold the render eyes to a CENTERED eye in 2D. Dropping it (leaving
			    // it 0) makes the server fall back to the located view_count (always
			    // 2) → no collapse → left-eye fov paired with the centroid pose →
			    // the mild workspace 2D left-shift (same root cause as the standalone
			    // leg). Carry the app's forwarded value through the override.
			    .render_view_count = (rig != NULL) ? rig->render_view_count : 0,
			};
			rig = &ws_override;
		}
	}

	// #595: route the legacy qwerty debug state through the SAME ipc_view_rig_info
	// structure the extension apps use, so the server, the in-process oxr_session.c
	// path, and the qwerty toggle all share ONE Kooima-input resolution — input
	// drift (nominal / H / tunables) becomes structurally impossible. When no rig
	// is already present (a chained descriptor or the workspace override above both
	// take precedence) and the runtime owns the qwerty head, synthesize a rig from
	// stereo_state and let the single rig branch below drive the math. The pose is
	// the qwerty head pose, so the pose-substitution below is a self-assign. The
	// #575 collapse already ran upstream (eye_count is fixed before this call), so
	// render_view_count / zone fields are left 0 — they are not consumed past it.
	struct ipc_view_rig_info rig_synth;
	if (rig == NULL && have_stereo_state && use_qwerty_head) {
		rig_synth = (struct ipc_view_rig_info){
		    .rig_type = stereo_state.camera_mode ? IPC_VIEW_RIG_CAMERA : IPC_VIEW_RIG_DISPLAY,
		    .pose = {display_ori, display_pos},
		    .virtual_display_height = stereo_state.virtual_display_height,
		    .perspective_factor = stereo_state.perspective_factor,
		    .inv_convergence_distance = stereo_state.inv_convergence_distance,
		    .half_tan_vfov = stereo_state.half_tan_vfov,
		    .m2v = stereo_state.m2v,
		    .ipd_factor = stereo_state.ipd_factor,
		    .parallax_factor = stereo_state.parallax_factor,
		};
		rig = &rig_synth;
	}

	// XR_DXR_view_rig (#396 W7): a chained rig drives the math below in
	// place of the qwerty debug state — its pose replaces the qwerty/zero
	// display pose, its tunables take the corresponding branch regardless
	// of use_qwerty_head (lifting the identity-m2v forcing, mirroring the
	// in-process oxr_session.c semantics). Strictly per-locate: the rig
	// arrives in the call payload (or the workspace override above), nothing
	// is latched. Values arrive pre-clamped.
	const bool rig_display = rig != NULL && rig->rig_type == IPC_VIEW_RIG_DISPLAY;
	const bool rig_camera = rig != NULL && rig->rig_type == IPC_VIEW_RIG_CAMERA;
	// #2189: the PHYSICAL display plane (before a rig pose replaces it) — what
	// rig-scoped hand joints are undone by on the client.
	const struct xrt_pose phys_plane = {display_ori, display_pos};
	if (rig_display || rig_camera) {
		// The wire pose is in the head device's TRACKING-ORIGIN space - the
		// frame this math (and the qwerty pose above) runs in. The client
		// re-expressed the app's locate-space rig pose before sending it and
		// re-expresses eye_world / display_pose on the way back (#1370: the
		// client owns XrViewLocateInfo::space; the server never sees it).
		display_pos = rig->pose.position;
		display_ori = rig->pose.orientation;
		// XR_DXR_view_rig spec 6: a client rig that follows navigation
		// (a workspace override wins: `rig` is then not the wire rig).
		if (rig == wire_rig) {
			struct xrt_pose p = {display_ori, display_pos};
			if (ipc_view_rig_follow(s, wire_rig, at_timestamp_ns, screen_height_m, &p, rig_reply)) {
				display_pos = p.position;
				display_ori = p.orientation;
			}
		}
		static bool rig_logged = false;
		if (!rig_logged) {
			rig_logged = true;
			IPC_WARN(s, "VIEW-RIG IPC: first rig locate, type=%u (1=display 2=camera)", rig->rig_type);
		}
	}

	// No-window fallback for the raw rect: report the full display.
	if (rig_reply != NULL && rig_reply->raw.rect_w_px == 0) {
		rig_reply->raw.rect_x_px = 0;
		rig_reply->raw.rect_y_px = 0;
		rig_reply->raw.rect_w_px = (int32_t)s->xsysc->info.display_pixel_width;
		rig_reply->raw.rect_h_px = (int32_t)s->xsysc->info.display_pixel_height;
		rig_reply->raw.size_w_m = screen_width_m;
		rig_reply->raw.size_h_m = screen_height_m;
	}

	// Both paths use the canonical display3d/camera3d math via the shared
	// displayxr-common core (displayxr_math_xrt.h) — the SAME code as the
	// in-process oxr_session.c path and every app/engine consumer (#396 W7).
	dxr_screen scr = {screen_width_m, screen_height_m};
	struct xrt_pose display_pose = {display_ori, display_pos};

	// Nominal viewer = the parallax-lerp target. The runtime owns the window on
	// this path (headless bridge relays returned earlier), so it holds the full
	// Kooima input set — INCLUDING the real nominal in xsysc->info. The legacy
	// qwerty path now flows through a synthesized rig (#595), so rig_display ||
	// rig_camera is true whenever a Kooima compute runs (chained, workspace
	// override, or qwerty) — one condition, one nominal. qwerty_toggle_camera_mode
	// resolves the display<->camera equivalent against this SAME nominal
	// (qs->nominal_viewer_z, seeded from the same pdi as xsysc->info), so the
	// render matches it and the P-toggle is shift-free. (Passing NULL here once
	// defaulted the converter to 0.5 while the toggle used 0.6 — the old WebXR
	// toggle shift, the sole reason this path diverged from oxr_session.c.)
	struct xrt_vec3 nominal_viewer = {0.0f, s->xsysc->info.nominal_viewer_y_m, s->xsysc->info.nominal_viewer_z_m};
	if (ws_framed && ws_nominal.z > 0.0f) {
		// ADR-052 D2: the framing screen's own nominal viewer (its display space).
		nominal_viewer = (struct xrt_vec3){0.0f, ws_nominal.y, ws_nominal.z};
	}
	if (zone_reframed && zone_screen.nominal_viewer_z_m > 0.0f) {
		// The element's own screen's nominal viewer (its display space). Never
		// together with ws_framed: an element is re-framed only on app-window
		// metrics, which a workspace-framed tile never resolves to.
		nominal_viewer.y = zone_screen.nominal_viewer_y_m;
		nominal_viewer.z = zone_screen.nominal_viewer_z_m;
	}
	const struct xrt_vec3 *rig_nominal = (rig_display || rig_camera) ? &nominal_viewer : NULL;

	if (rig_reply != NULL) {
		rig_reply->raw.display_pose = display_pose;
		rig_reply->rig_applied =
		    rig_camera ? IPC_VIEW_RIG_CAMERA : (rig_display ? IPC_VIEW_RIG_DISPLAY : IPC_VIEW_RIG_NONE);
		// #2189: the canvas the eyes above were rebased by.
		fill_rig_canvas(rig_reply, screen_width_m, screen_height_m,
		                (struct xrt_vec3){eye_offset_x, eye_offset_y, eye_offset_z}, win_orient,
		                win_has_orientation, &nominal_viewer, &phys_plane);
	}

	if (rig_camera) {
		// CAMERA-CENTRIC PATH (canonical camera3d math, shared core)
		// rig_camera is set either by a chained XrCameraRigDXR or by the qwerty
		// synthesis above (#595) — both feed `rig`, one tunable source. In
		// workspace mode, app sessions take this path with the qwerty pose as
		// the camera position. qwerty_toggle_camera_mode preserves the
		// convergence plane across the P-key toggle: cam->disp moves the
		// qwerty pose forward by 1/cam_convergence and sets disp_vHeight
		// from cam_half_tan_vfov, so the screen plane in display mode and
		// the convergence plane in camera mode coincide. Both paths must
		// be reachable in workspace mode for app sessions or the toggle becomes
		// asymmetric (works in non-workspace mode, no-op in workspace mode).
		dxr_camera3d_tunables ct = (dxr_camera3d_tunables){
		    .ipd_factor = rig->ipd_factor,
		    .parallax_factor = rig->parallax_factor,
		    .inv_convergence_distance = rig->inv_convergence_distance,
		    .half_tan_vfov = rig->half_tan_vfov,
		    .m2v = rig->m2v,
		};
		struct dxr_xrt_view cam_views[XRT_MAX_VIEWS];
		dxr_xrt_camera3d_compute_views(raw_eyes, eye_count, rig_nominal, &scr, &ct,
		                               &display_pose, cam_views);

		out_head_relation->pose.position = display_pos;
		out_head_relation->pose.orientation = display_ori;

		// Convert world-space eye positions to head-local
		struct xrt_quat inv_ori;
		math_quat_invert(&display_ori, &inv_ori);
		for (uint32_t i = 0; i < eye_count; i++) {
			out_fovs[i] = cam_views[i].fov;
			struct xrt_vec3 diff = {
			    cam_views[i].eye_world.x - display_pos.x,
			    cam_views[i].eye_world.y - display_pos.y,
			    cam_views[i].eye_world.z - display_pos.z,
			};
			math_quat_rotate_vec3(&inv_ori, &diff, &out_poses[i].position);
			out_poses[i].orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
			if (rig_reply != NULL) {
				rig_reply->eye_world[i] = cam_views[i].eye_world;
			}
		}
	} else {
		// DISPLAY-CENTRIC PATH (canonical display3d math, shared core)
		if (use_qwerty_head || rig_display) {
			out_head_relation->pose.position = display_pos;
			out_head_relation->pose.orientation = display_ori;
		} else {
			out_head_relation->pose.position = (struct xrt_vec3){0, 0, 0};
			out_head_relation->pose.orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		}

		dxr_display3d_tunables dt = dxr_display3d_default_tunables();
		if (rig_display) {
			// Chained XrDisplayRigDXR or the qwerty synthesis above (#595) —
			// both feed `rig`. Lifts the identity-m2v forcing for non-qwerty
			// clients too, exactly like in-process. For the qwerty case this
			// carries disp_vHeight (the user-tuned virtual display size) so the
			// P-key toggle from camera mode lands on the matching display height
			// instead of shifting the convergence plane.
			dt.ipd_factor = rig->ipd_factor;
			dt.parallax_factor = rig->parallax_factor;
			dt.perspective_factor = rig->perspective_factor;
			dt.virtual_display_height = rig->virtual_display_height;
		} else {
			dt.virtual_display_height = screen_height_m; // identity m2v
		}

		struct dxr_xrt_view disp_views[XRT_MAX_VIEWS];
		dxr_xrt_display3d_compute_views(raw_eyes, eye_count, rig_nominal, &scr, &dt,
		                                &display_pose, disp_views);

		// Convert world-space eye positions to head-local
		struct xrt_quat inv_ori;
		math_quat_invert(&display_ori, &inv_ori);
		for (uint32_t i = 0; i < eye_count; i++) {
			out_fovs[i] = disp_views[i].fov;
			struct xrt_vec3 diff = {
			    disp_views[i].eye_world.x - display_pos.x,
			    disp_views[i].eye_world.y - display_pos.y,
			    disp_views[i].eye_world.z - display_pos.z,
			};
			math_quat_rotate_vec3(&inv_ori, &diff, &out_poses[i].position);
			out_poses[i].orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
			if (rig_reply != NULL) {
				rig_reply->eye_world[i] = disp_views[i].eye_world;
			}
		}
	}

	// Log periodically
	static int log_counter = 0;
	if (++log_counter >= 300) {  // Every ~5 sec at 60fps
		log_counter = 0;
		float left_h = (out_fovs[0].angle_right - out_fovs[0].angle_left) * 180.0f / 3.14159265f;
		float left_v = (out_fovs[0].angle_up - out_fovs[0].angle_down) * 180.0f / 3.14159265f;
		IPC_WARN(s, "IPC SR: mode=%s display=(%.2f,%.2f,%.2f) FOV H=%.1f° V=%.1f°"
		         " pose[0]=(%.3f,%.3f,%.3f) pose[1]=(%.3f,%.3f,%.3f)"
		         " owns_win=%d workspace=%d workspace_host=%d appc=%d use_qwerty=%d app='%s'",
		         rig_camera ? "camera" : "display",
		         display_pos.x, display_pos.y, display_pos.z,
		         left_h, left_v,
		         out_poses[0].position.x, out_poses[0].position.y, out_poses[0].position.z,
		         out_poses[1].position.x, out_poses[1].position.y, out_poses[1].position.z,
		         compositor_owns_window, workspace_mode, is_workspace_controller_session,
		         is_appcontainer_app, use_qwerty_head,
		         (const char *)ics->client_state.info.application_name);
	}

	// #575/#533: for the 2D collapse (eye_count==1) duplicate the centered eye
	// into the surplus eye_world entries the client reads up to view_count.
	// oxr's mono path averages view_eye_world[0..nc) (nc = DP eye count = 2) to
	// derive XrView.pose; without the duplication the surplus stays 0 and the
	// centroid is HALF the centered eye → asset ~2x zoomed + shifted. Mirrors
	// the Android path's duplication. (out_fovs/out_poses are duplicated by
	// fill_surplus_view_poses below.)
	if (rig_reply != NULL && eye_count > 0) {
		for (uint32_t i = eye_count; i < XRT_MAX_VIEWS; i++) {
			rig_reply->eye_world[i] = rig_reply->eye_world[eye_count - 1];
		}
	}

	fill_surplus_view_poses(xdev, eye_count, view_count, out_fovs, out_poses);

	return true;
}
#endif // XRT_HAVE_D3D11_SERVICE_COMPOSITOR

#if defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_HAVE_WEAVE)
/*!
 * ADR-047 Amendment 4 addendum on desktop Linux: the per-screen table (with
 * each screen's eyes) of the last weave of the window session @p ics is bound
 * to — its own weave first, then any session weaving the SAME window (the
 * DisplayXR Browser locates from its browser process and weaves from its GPU
 * process, both bound to its window). False when no weave of that window is
 * per screen (every window on one screen: one DP).
 */
static bool
ipc_weave_segments_for_window(volatile struct ipc_client_state *ics, struct xrt_segment_metrics *out)
{
	struct u_weave_window_key self_key;
	if (comp_multi_weave_get_published_segments((struct xrt_compositor *)ics->xc, &self_key, out)) {
		return true;
	}
	if (!self_key.valid) {
		return false;
	}
	struct ipc_server *s = ics->server;
	bool found = false;
	// Every client's xc is detached under this lock before it is destroyed
	// (#1988); the engines' published copies are behind a leaf mutex.
	os_mutex_lock(&s->global_state.lock);
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS && !found; i++) {
		volatile struct ipc_client_state *other = &s->threads[i].ics;
		if (other == ics || other->xc == NULL) {
			continue;
		}
		uint32_t ids[XRT_WEAVE_MAX_WINDOWS];
		const uint32_t n = ipc_weave_window_ids(other, ids);
		if (n > 0) {
			// ADR-067: a peer with window objects is matched per window.
			for (uint32_t w = 0; w < n && !found && ipc_weave_window_may_be_peers(ics, other); w++) {
				struct u_weave_window_published pub;
				if (ipc_weave_window_published(other, ids[w], &pub) &&
				    u_weave_window_key_same(&self_key, &pub.key) && pub.segments.count > 0) {
					*out = pub.segments;
					found = true;
				}
			}
			continue;
		}
		struct u_weave_window_key key;
		if (comp_multi_weave_get_published_segments((struct xrt_compositor *)other->xc, &key, out) &&
		    u_weave_window_key_same(&self_key, &key)) {
			found = true;
		}
	}
	os_mutex_unlock(&s->global_state.lock);
	if (!found) {
		memset(out, 0, sizeof(*out));
	}
	return found;
}
#endif

#if defined(COMP_MULTI_HAVE_WEAVE)
//! The per-screen table a locate is framed with: window @p weave_window_id's, or
//! with 0 the session's (desktop Linux only, as before ADR-067).
static bool
ipc_weave_segments_for_locate(volatile struct ipc_client_state *ics,
                              uint32_t weave_window_id,
                              struct xrt_segment_metrics *out)
{
	if (weave_window_id != 0) {
		return ipc_weave_window_segments(ics, weave_window_id, out);
	}
#ifdef XRT_OS_LINUX_DESKTOP
	return ipc_weave_segments_for_window(ics, out);
#else
	return false;
#endif
}
#endif

#if defined(XRT_OS_ANDROID) || defined(XRT_OS_MACOS) || defined(COMP_MULTI_HAVE_WEAVE) ||                              \
    defined(COMP_MULTI_SHARED_SURFACE)
/*!
 * Server-side Kooima for the out-of-process null+comp_multi path (Android #510,
 * macOS #48, desktop Linux with the weave engine #1699).
 *
 * On Android and macOS the runtime service runs the null compositor + comp_multi
 * (NOT the D3D11 service compositor), so ipc_try_get_sr_view_poses above is
 * compiled out. This is its analogue for the null+comp_multi path: it computes
 * orientation-aware, render-ready off-axis FOVs + head-local poses via the SAME
 * shared displayxr-common Kooima core (dxr_xrt_display3d_compute_views) used by
 * the D3D11 server and the in-process oxr_session.c path — sourcing eye
 * positions from the generic xrt_display_processor (multi_compositor_get_-
 * predicted_eye_positions / the system-compositor nominal viewer), NOT the
 * device get_view_poses. Without it, the locate handlers fall back to
 * xrt_device_get_view_poses → sim_display's device FOV, which on macOS is
 * contaminated by the qwerty standing head pose (1.6 m → a steep vertical
 * sliver) and on Android is the FIXED landscape FOV (portrait stretched).
 *
 * Inputs mirror the in-process block (oxr_session.c:1512-1797):
 *   - screen meters: the head display dims from xrt_system_compositor_info.
 *   - live window px + orientation swap: multi_compositor_get_window_metrics
 *     (#499 — a vendor DP can report a fixed landscape size while the panel
 *     rotates; swap the meters so the Kooima aspect matches the held orientation).
 *   - eyes: DP-tracked if the per-session DP provides them (Leia/M2), else the
 *     nominal viewer from the system compositor info (sim_display has no tracking).
 *
 * @p weave_window_id (ADR-067): frame the views for this window object instead of
 * the session's window; 0 = as ever.
 *
 * Returns true on success; false → caller's legacy device-poses fallback.
 */
static bool
ipc_try_get_oop_view_poses(volatile struct ipc_client_state *ics,
                           uint32_t weave_window_id,
                           struct xrt_device *head,
                           const struct xrt_vec3 *fallback_eye_relation,
                           int64_t at_timestamp_ns,
                           uint32_t view_count,
                           const struct ipc_view_rig_info *rig,
                           struct ipc_info_locate_views_rig *rig_reply,
                           struct xrt_space_relation *out_head_relation,
                           struct xrt_fov *out_fovs,
                           struct xrt_pose *out_poses)
{
	struct ipc_server *s = ics->server;

	if (view_count < 1 || view_count > XRT_MAX_VIEWS) {
		return false;
	}
	if (s->xsysc == NULL || ics->xc == NULL) {
		return false;
	}
	struct multi_compositor *mc = multi_compositor(ics->xc);
	if (mc == NULL) {
		return false;
	}

	// Screen meters from the head display dims (sim_display 0.344x0.194
	// landscape; a vendor DP reports its panel). Bail to the legacy path if
	// unknown — the Kooima needs a real physical size.
	float screen_width_m = s->xsysc->info.display_width_m;
	float screen_height_m = s->xsysc->info.display_height_m;
	// Per-window Kooima: when this session owns a WINDOW rather than the panel —
	// a placed workspace window on macOS (#59), a freeform window on Android
	// (ADR-036 D6, #1034) — screen_*_m becomes the window's metres and the render
	// eyes are rebased to the window centre so the off-axis frustum looks THROUGH
	// the window (both set below). 0 = display-centric.
	float win_eye_offset_x = 0.0f, win_eye_offset_y = 0.0f, win_eye_offset_z = 0.0f;
	if (screen_width_m <= 0.0f || screen_height_m <= 0.0f) {
		static bool logged_no_dims = false;
		if (!logged_no_dims) {
			logged_no_dims = true;
			IPC_WARN(s, "oop Kooima: no display dims from xsysc, using legacy poses");
		}
		return false;
	}

	// Live window px + #499 orientation swap: if the held orientation disagrees
	// with the physical-dims orientation, swap the meters so the FOV aspect
	// follows the panel. This is the DISPLAY-scoped baseline; on Android the
	// #1034 block below replaces it outright once the client has published a
	// window rect (the swap then only matters as the pre-rect fallback), and on
	// macOS the #59 block does the same from the controller-placed window pose.
	struct xrt_window_metrics wm = {0};
	bool have_wm = false;
	if (weave_window_id == 0) {
		have_wm = multi_compositor_get_window_metrics(mc, &wm);
	} else {
#ifdef COMP_MULTI_HAVE_WEAVE
		// This window or, until it is placed, the display. Never the
		// engine's current window.
		have_wm = comp_multi_weave_window_get_metrics(ics->xc, weave_window_id, &wm) && wm.valid &&
		          wm.window_width_m > 0.0f && wm.window_height_m > 0.0f;
#endif
	}
	if (have_wm && wm.window_pixel_width > 0 && wm.window_pixel_height > 0) {
		bool win_landscape = wm.window_pixel_width >= wm.window_pixel_height;
		bool dims_landscape = screen_width_m >= screen_height_m;
		if (win_landscape != dims_landscape) {
			float tmp = screen_width_m;
			screen_width_m = screen_height_m;
			screen_height_m = tmp;
		}
	}
	// A controller-PLACED window (macOS #59) is the analogue of a Windows
	// workspace tile: it gets the identity head below, never the rig head.
	bool placed_window = false;
	(void)placed_window;
	// wm's pixels are the caller's own window in the orientation it is held in
	// (Android weave present-owner, #3190), so the zone below needs no guess.
	bool window_held = false;

#ifdef XRT_OS_ANDROID
	bool session_rect = false; // framed from the session's own window rect
	// PER-WINDOW Kooima (ADR-036 D6, epic #1031, #1034).
	//
	// With N windows on one panel every session composites into ITS OWN window, so
	// the Kooima canvas is that window's physical rectangle — not the panel. Left
	// display-scoped, every app renders as if it owned the whole panel: the frustum
	// is ~2x too wide for a half-width window and its off-axis skew is referenced to
	// the panel centre, so only a window that happens to be centred looks right and
	// two side-by-side cubes read as two independent centred views instead of one
	// shared space seen through two apertures.
	//
	// Same shape as the macOS #59 block below and the Windows per-client
	// window-metrics path (ipc_try_get_sr_view_poses): screen = the window's metres,
	// and the render eyes are rebased to the WINDOW centre (subtracted further down,
	// alongside the zone offset) so the off-axis frustum looks THROUGH the window.
	// Geometry only — ADR-033 is unchanged, the weaver still owns all phase (that is
	// the sibling #1033 feed of the same rect).
	//
	// Source is the #1033 window rect the client publishes each frame: physical
	// screen pixels in the CURRENT rotation, y down, window origin inclusive of any
	// caption, together with the panel extent in that same rotation. Both are needed
	// — the runtime's own display info is the NATURAL-orientation panel (this class
	// of device is natively portrait and runs landscape), and a sub-panel window fits
	// inside both orderings, so the held orientation cannot be recovered from the
	// rect alone. No rect yet (or a client that predates the panel-extent field) →
	// fall through to the display-scoped behaviour above, exactly as today.
	// (A weave window object has its own rect, below.)
	if (weave_window_id == 0) {
		int32_t win_x = 0, win_y = 0;
		uint32_t win_w = 0, win_h = 0, panel_w = 0, panel_h = 0;
		if (multi_compositor_get_window_screen_rect(mc, &win_x, &win_y, &win_w, &win_h, &panel_w,
		                                            &panel_h)) {
			// Square-pixel pitch from the NATIVE panel dims — orientation-
			// invariant, so it is valid against the current-rotation pixels above
			// (same derivation the display-zones rebase below uses).
			float pitch = 0.0f;
			if (s->xsysc->info.display_pixel_width > 0 && s->xsysc->info.display_width_m > 0.0f) {
				pitch = s->xsysc->info.display_width_m / (float)s->xsysc->info.display_pixel_width;
			}
			if (pitch > 0.0f) {
				session_rect = true;
				screen_width_m = (float)win_w * pitch;
				screen_height_m = (float)win_h * pitch;
				const float win_center_x = (float)win_x + (float)win_w * 0.5f;
				const float win_center_y = (float)win_y + (float)win_h * 0.5f;
				// +x right in both frames; y is negated because screen pixels are
				// y-down and eye coordinates are y-up.
				win_eye_offset_x = (win_center_x - (float)panel_w * 0.5f) * pitch;
				win_eye_offset_y = -((win_center_y - (float)panel_h * 0.5f) * pitch);
				win_eye_offset_z = 0.0f;

				// Lifecycle only (a window moved or resized), never per frame.
				static int32_t logged_x = INT32_MIN, logged_y = INT32_MIN;
				static uint32_t logged_w = 0, logged_h = 0;
				if (win_x != logged_x || win_y != logged_y || win_w != logged_w ||
				    win_h != logged_h) {
					logged_x = win_x;
					logged_y = win_y;
					logged_w = win_w;
					logged_h = win_h;
					IPC_WARN(s,
					         "oop Kooima: per-window rect=(%d,%d %ux%u)px panel=%ux%u "
					         "canvas=%.4fx%.4fm offset=(%.4f,%.4f)m (#1034)",
					         win_x, win_y, win_w, win_h, panel_w, panel_h,
					         (double)screen_width_m, (double)screen_height_m,
					         (double)win_eye_offset_x, (double)win_eye_offset_y);
				}
			}
		}
	}
#endif

	// ADR-067: a weave window object is framed from its own metrics on every
	// platform. Not logged: a page's windows take turns.
	if (weave_window_id != 0 && have_wm) {
		screen_width_m = wm.window_width_m;
		screen_height_m = wm.window_height_m;
		win_eye_offset_x = wm.window_center_offset_x_m;
		win_eye_offset_y = wm.window_center_offset_y_m;
		win_eye_offset_z = 0.0f;
	}

#ifdef XRT_OS_LINUX_DESKTOP
	// PER-WINDOW Kooima for a desktop-Linux weave present-owner (#1699) — the
	// Linux counterpart of the Android #1034 block above. The window metrics
	// come from the geometry the caller published (xrWeaveBindWindow2DXR /
	// set_window_geometry, desktop-absolute device pixels, re-based to the
	// panel by multi_compositor_get_window_metrics): screen = the window's
	// metres, render eyes rebased to the window centre, so the off-axis frustum
	// looks THROUGH the window instead of spanning the panel. Same shape as the
	// in-process vk_native path (window metrics -> Kooima). No published rect →
	// the display-scoped behaviour above, unchanged.
	if (weave_window_id == 0 && have_wm && wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f) {
		screen_width_m = wm.window_width_m;
		screen_height_m = wm.window_height_m;
		win_eye_offset_x = wm.window_center_offset_x_m;
		win_eye_offset_y = wm.window_center_offset_y_m;
		win_eye_offset_z = 0.0f;
		// Lifecycle only (a window moved or resized), never per frame.
		static int32_t logged_x = INT32_MIN, logged_y = INT32_MIN;
		static uint32_t logged_w = 0, logged_h = 0;
		if (wm.window_screen_left != logged_x || wm.window_screen_top != logged_y ||
		    wm.window_pixel_width != logged_w || wm.window_pixel_height != logged_h) {
			logged_x = wm.window_screen_left;
			logged_y = wm.window_screen_top;
			logged_w = wm.window_pixel_width;
			logged_h = wm.window_pixel_height;
			IPC_WARN(
			    s,
			    "oop Kooima: per-window rect=(%d,%d %ux%u)px canvas=%.4fx%.4fm offset=(%.4f,%.4f)m (#1699)",
			    logged_x, logged_y, logged_w, logged_h, (double)screen_width_m, (double)screen_height_m,
			    (double)win_eye_offset_x, (double)win_eye_offset_y);
		}
	}
#endif

	// ADR-047 Amendment 4 addendum on desktop Linux (the bug class runtime
	// #2757 fixed in-process): a present-owner's window woven per screen. An
	// inline element (a zone-scoped locate) or the whole window (a plain
	// locate) that lies WHOLLY on a non-primary screen is framed against THAT
	// screen: its own DP's eyes (nominal where it does not track, or its
	// viewer-tracking provider) and its geometry — never this session's DP,
	// whose eyes are the session screen's (the 3D panel's) camera. Straddling
	// elements and everything on the primary keep the framing above.
	bool reframed = false;
	float reframe_pitch_m = 0.0f;
	float reframe_nominal_z_m = 0.0f;
	struct xrt_eye_positions reframe_eyes = {0};
#if defined(COMP_MULTI_HAVE_WEAVE)
	if (have_wm && wm.valid && wm.window_pixel_width > 0 && wm.window_pixel_height > 0) {
		struct xrt_rect zone_rect;
		const struct xrt_rect *zp = ipc_view_rig_zone_rect(rig, &zone_rect);
		struct xrt_segment_metrics wseg;
		struct u_weave_reframe rf;
		if (ipc_weave_segments_for_locate(ics, weave_window_id, &wseg) &&
		    u_weave_locate_reframe(&wseg, zp, wm.window_pixel_width, wm.window_pixel_height, &rf)) {
			reframed = true;
			reframe_eyes = rf.eyes;
			// ADR-054 N6 Part 2: that screen's viewer source - the provider,
			// mapped into its display space, when the arbitration routed it there.
			(void)ipc_viewer_override_eyes(ics, rf.screen_id, at_timestamp_ns, &reframe_eyes, true);
			reframe_pitch_m = rf.pitch_x_m;
			reframe_nominal_z_m = rf.nominal_viewer_z_m;
			wm = rf.wm;
			screen_width_m = wm.window_width_m;
			screen_height_m = wm.window_height_m;
			win_eye_offset_x = wm.window_center_offset_x_m;
			win_eye_offset_y = wm.window_center_offset_y_m;
			win_eye_offset_z = 0.0f;
			// Change-only (never per frame): which screen locates were last
			// re-framed onto. Not logged back (a page with elements on both
			// screens would flip it every locate).
			static uint64_t s_reframe_logged = 0;
			if (weave_window_id == 0 && rf.screen_id != s_reframe_logged) {
				s_reframe_logged = rf.screen_id;
				IPC_WARN(s,
				         "multi-screen: %s wholly on screen 0x%016llx - views from that screen's eyes "
				         "(tracking=%d) and geometry, not the session screen's (ADR-047 Amendment 4 "
				         "addendum)",
				         zp != NULL ? "element" : "window", (unsigned long long)rf.screen_id,
				         (int)reframe_eyes.is_tracking);
			}
		}
	}
#endif

#ifdef COMP_MULTI_SHARED_SURFACE
	// Shared spatial surface (#59; macOS, and desktop Linux #710) PER-WINDOW Kooima. Each client composites into a
	// TILED window, not the full display, so the Kooima screen must be the WINDOW's
	// physical size — otherwise the client renders for the wide display aspect and a
	// tall window squishes the blit. Use the controller-placed window pose: its
	// width/height become the screen, and its centre (display-centric metres) rebases
	// the render eyes below so the off-axis frustum looks THROUGH the window. This is
	// the macOS analogue of the Windows per-client window-metrics path
	// (ipc_try_get_sr_view_poses, screen = wm.window_*_m + window_center_offset). The
	// shared surface's per-eye rect placement (shared_project_rect_for_eye) handles
	// the window's POSITION parallax separately; the two are complementary (content-
	// through-window perspective here, window-in-space placement there), exactly like
	// D3D11's slot_pose_to_pixel_rect_for_eye + window-metrics Kooima. An unplaced
	// window (no set_window_pose yet) keeps the display-centric fallback above.
	struct xrt_quat win_orient = {0.0f, 0.0f, 0.0f, 1.0f};
	bool win_has_orientation = false;
	{
		struct xrt_pose wpose = XRT_STRUCT_INIT;
		float ww_m = 0.0f, wh_m = 0.0f;
		if (weave_window_id == 0 && comp_multi_workspace_load_window_pose(ics->xc, &wpose, &ww_m, &wh_m) &&
		    ww_m > 0.0f && wh_m > 0.0f) {
			placed_window = true;
			screen_width_m = ww_m;
			screen_height_m = wh_m;
			win_eye_offset_x = wpose.position.x;
			win_eye_offset_y = wpose.position.y;
			win_eye_offset_z = wpose.position.z;
			// #59 Task 10: a ROTATED window (shell rotate gesture). The render
			// eyes must be re-expressed in the window's LOCAL (un-rotated) frame
			// so the client renders flat content whose parallax matches the tilt;
			// the compositor's projected-quad placement (shared_project_quad_for_eye)
			// then tilts that flat content geometrically. This is the second half
			// of the 2-stage Kooima — the exact analogue of the Windows D3D11 path
			// (ipc_try_get_sr_view_poses applying inv(win_orient) to the eye delta).
			// Without it the client renders for an axis-aligned window and the quad
			// warp distorts the content.
			win_orient = wpose.orientation;
			win_has_orientation = (fabsf(win_orient.x) > 0.0001f || fabsf(win_orient.y) > 0.0001f ||
			                       fabsf(win_orient.z) > 0.0001f || fabsf(win_orient.w - 1.0f) > 0.0001f);
		}
	}
#endif // COMP_MULTI_SHARED_SURFACE

#ifdef XRT_OS_MACOS
	// PER-WINDOW Kooima for a macOS weave present-owner (the DisplayXR Browser)
	// — the macOS counterpart of the desktop-Linux #1699 block above. The
	// window is the geometry the caller bound (xrWeaveBindWindow2DXR /
	// xrWeaveSetWindowGeometryDXR: global CoreGraphics BACKING px, y down),
	// re-based by the weave front end to the SAME panel and origin it feeds the
	// DP phase slot. screen = the window's metres, render eyes rebased to the
	// window centre, so the off-axis frustum looks THROUGH the window instead
	// of spanning the panel. multi_compositor_get_window_metrics() cannot do
	// this re-base on macOS (it has no panel origin for a global CG rect), so
	// without it the window's offset from the panel centre was dropped and
	// every off-centre window rendered as if centred. A controller-placed
	// window (#59 above) keeps its pose; no bound geometry → display-scoped.
	if (!placed_window && weave_window_id == 0) {
		int32_t wx = 0, wy = 0;
		uint32_t ww = 0, wh = 0, pw = 0, ph = 0;
		// Square-pixel pitch from the panel's physical size, as the Linux arm
		// and the display-zones rebase below use it.
		float pitch = 0.0f;
		if (s->xsysc->info.display_pixel_width > 0 && s->xsysc->info.display_width_m > 0.0f) {
			pitch = s->xsysc->info.display_width_m / (float)s->xsysc->info.display_pixel_width;
		}
		if (pitch > 0.0f && comp_multi_weave_macos_window_on_panel(mc, &wx, &wy, &ww, &wh, &pw, &ph)) {
			screen_width_m = (float)ww * pitch;
			screen_height_m = (float)wh * pitch;
			// +x right in both frames; y negated because screen pixels are
			// y-down and eye coordinates are y-up.
			win_eye_offset_x = ((float)wx + (float)ww * 0.5f - (float)pw * 0.5f) * pitch;
			win_eye_offset_y = -(((float)wy + (float)wh * 0.5f - (float)ph * 0.5f) * pitch);
			win_eye_offset_z = 0.0f;
			// Lifecycle only (a window moved or resized), never per frame.
			static int32_t logged_x = INT32_MIN, logged_y = INT32_MIN;
			static uint32_t logged_w = 0, logged_h = 0;
			if (wx != logged_x || wy != logged_y || ww != logged_w || wh != logged_h) {
				logged_x = wx;
				logged_y = wy;
				logged_w = ww;
				logged_h = wh;
				IPC_WARN(s,
				         "oop Kooima: per-window rect=(%d,%d %ux%u)px on panel %ux%u canvas=%.4fx%.4fm "
				         "offset=(%.4f,%.4f)m (macOS weave)",
				         wx, wy, ww, wh, pw, ph, (double)screen_width_m, (double)screen_height_m,
				         (double)win_eye_offset_x, (double)win_eye_offset_y);
			}
		}
	}
#endif

#ifdef XRT_OS_ANDROID
	// PER-WINDOW Kooima for an Android weave present-owner (the DisplayXR
	// Browser, #3190) - the Android counterpart of the macOS block above. The
	// #1034 block near the top does not reach it: that rect lives on
	// session_render, which a session that presents itself never brings up. The
	// window is the geometry the caller bound (xrWeaveBindWindow2DXR), the rect
	// the weave feeds the DP phase slot. Without it the window's offset from
	// the panel centre was dropped: a browser below the status bar saw its
	// views half a bar too low, and one half of a split screen a quarter of the
	// panel off. A session framed from its own rect, a controller-placed window
	// and a window on another screen keep theirs; no bound geometry ->
	// display-scoped.
	if (!session_rect && !placed_window && !reframed && weave_window_id == 0) {
		struct xrt_window_metrics wwm;
		if (comp_multi_weave_android_window_metrics(mc, &wwm)) {
			wm = wwm;
			have_wm = true;
			window_held = true;
			screen_width_m = wwm.window_width_m;
			screen_height_m = wwm.window_height_m;
			win_eye_offset_x = wwm.window_center_offset_x_m;
			win_eye_offset_y = wwm.window_center_offset_y_m;
			win_eye_offset_z = 0.0f;
			// Lifecycle only (a window moved or resized, the panel turned),
			// never per frame.
			static int32_t logged_x = INT32_MIN, logged_y = INT32_MIN;
			static uint32_t logged_w = 0, logged_h = 0, logged_pw = 0;
			if (wwm.window_screen_left != logged_x || wwm.window_screen_top != logged_y ||
			    wwm.window_pixel_width != logged_w || wwm.window_pixel_height != logged_h ||
			    wwm.display_pixel_width != logged_pw) {
				logged_x = wwm.window_screen_left;
				logged_y = wwm.window_screen_top;
				logged_w = wwm.window_pixel_width;
				logged_h = wwm.window_pixel_height;
				logged_pw = wwm.display_pixel_width;
				IPC_WARN(s,
				         "oop Kooima: per-window rect=(%d,%d %ux%u)px on panel %ux%u canvas=%.4fx%.4fm "
				         "offset=(%.4f,%.4f)m (Android weave, #3190)",
				         logged_x, logged_y, logged_w, logged_h, wwm.display_pixel_width,
				         wwm.display_pixel_height, (double)screen_width_m, (double)screen_height_m,
				         (double)win_eye_offset_x, (double)win_eye_offset_y);
			}
		}
	}
#endif

	// Full-window meters + pixel dims, captured BEFORE the zone rebase below
	// overwrites screen_*_m AND wm.window_pixel_* with the zone values — the raw
	// canvas channel must keep reporting the WHOLE window, not the zone.
	// (u_canvas_apply_to_metrics sets metrics->window_pixel_{width,height} =
	// canvas->{w,h}, so reading wm.window_pixel_* after the rebase would leak the
	// zone dims into the raw rect. The app feeds raw.rect back as the canvas it
	// re-derives its 75% zone from each frame, so a zone-sized raw rect makes the
	// zone shrink ×0.75 every frame → the woven band collapses to nothing → the
	// avatar vanishes. #570.)
	const float canvas_w_m = screen_width_m;
	const float canvas_h_m = screen_height_m;
	const int32_t canvas_w_px = (have_wm && wm.window_pixel_width > 0)
	                                ? (int32_t)wm.window_pixel_width
	                                : (int32_t)s->xsysc->info.display_pixel_width;
	const int32_t canvas_h_px = (have_wm && wm.window_pixel_height > 0)
	                                ? (int32_t)wm.window_pixel_height
	                                : (int32_t)s->xsysc->info.display_pixel_height;

	// XR_DXR_display_zones P5 (#570) — zone-scoped locate on Android OOP.
	// Reframe the Kooima to the zone rect exactly like the in-process
	// oxr_session.c zone block and the D3D11 server's ipc_try_get_sr_view_poses:
	// screen = zone meters, render eyes re-expressed relative to the zone centre.
	// The zone is the bottom-75% band, so u_canvas yields a NEGATIVE
	// window_center_offset_y_m (zone centre below display centre); subtracting it
	// from the render eyes below folds the vertical offset into the off-axis FOV
	// so the framing drops into the band (fixes "rides high / top truncated").
	float zone_eye_offset_x = 0.0f, zone_eye_offset_y = 0.0f, zone_eye_offset_z = 0.0f;
	bool zone_applied = false;
	if (have_wm && rig != NULL && rig->zone_valid != 0 && rig->zone_w_px > 0 && rig->zone_h_px > 0 &&
	    wm.window_pixel_width > 0 && wm.window_pixel_height > 0) {
		// Canvas pixel dims in the ZONE's held orientation. The window-metrics
		// source can report a FIXED orientation while the panel rotates — a
		// vendor DP (Leia) does this, and the live present-target extent can lag
		// a rotation (#528) — but the app submits the zone in the CURRENT
		// orientation. u_canvas_zone_canvas_dims transposes the baseline when
		// that is the orientation the zone fits (or fits better). Without this
		// the offset math mixes a landscape zone with a portrait display centre
		// → wrong-signed vertical offset → the avatar is framed off-screen.
		//
		// It never REJECTS the zone (#1458). The old fits-or-bust gate fell back
		// to the full-canvas frame for any zone hanging past the bottom or right
		// edge — a tile half scrolled in, or a browser whose layout viewport has
		// drifted from its visual one — so a square tile got the whole panel's
		// frustum and rendered ~2.2x too wide. A rect off the canvas edge is an
		// ordinary windowed-weave case: the Kooima only needs the zone's metres
		// and centre offset, which u_canvas_apply_to_metrics derives for any
		// rect. The in-process oxr_session.c zone block never had a gate.
		struct u_canvas_rect zone_canvas = {
		    .valid = true,
		    .x = rig->zone_x_px,
		    .y = rig->zone_y_px,
		    .w = (uint32_t)rig->zone_w_px,
		    .h = (uint32_t)rig->zone_h_px,
		};
		uint32_t canvas_w = 0;
		uint32_t canvas_h = 0;
		bool zone_transposed = false;
		if (window_held) {
			// Known, not inferred: an element that hangs off the bottom of a
			// landscape window would fit the turned one and be framed there.
			canvas_w = wm.window_pixel_width;
			canvas_h = wm.window_pixel_height;
		} else {
			zone_transposed = u_canvas_zone_canvas_dims(wm.window_pixel_width, wm.window_pixel_height,
			                                            &zone_canvas, &canvas_w, &canvas_h);
		}
		// Square-pixel pitch from the NATIVE panel dims (orientation-invariant),
		// so the meters baseline matches the (possibly transposed) canvas pixels
		// regardless of how the metrics source or the #499 swap oriented them.
		float pitch = 0.0f;
		if (s->xsysc->info.display_pixel_width > 0 && s->xsysc->info.display_width_m > 0.0f) {
			pitch = s->xsysc->info.display_width_m / (float)s->xsysc->info.display_pixel_width;
		}
		if (reframed && reframe_pitch_m > 0.0f) {
			pitch = reframe_pitch_m; // the framing screen's pixels (ADR-047 Amendment 4 addendum)
		}
		if (pitch <= 0.0f) {
			// The only remaining reason to keep the full-canvas frame, and it is
			// named: no metres-per-pixel means no zone metres either.
			static bool zone_no_pitch_logged = false;
			if (!zone_no_pitch_logged) {
				zone_no_pitch_logged = true;
				IPC_WARN(s,
				         "ZONES IPC: zone-scoped locate skipped — no pixel pitch "
				         "(display_pixel_width=%u display_width_m=%.4f); using the full-canvas frame",
				         s->xsysc->info.display_pixel_width, (double)s->xsysc->info.display_width_m);
			}
		} else {
			wm.display_pixel_width = canvas_w;
			wm.display_pixel_height = canvas_h;
			wm.display_width_m = (float)canvas_w * pitch;
			wm.display_height_m = (float)canvas_h * pitch;
			wm.display_screen_left = 0;
			wm.display_screen_top = 0;
			wm.window_screen_left = 0;
			wm.window_screen_top = 0;
			u_canvas_apply_to_metrics(&wm, &zone_canvas);
			screen_width_m = wm.window_width_m;   // zone meters → scr below
			screen_height_m = wm.window_height_m;
			zone_eye_offset_x = wm.window_center_offset_x_m;
			zone_eye_offset_y = wm.window_center_offset_y_m;
			zone_eye_offset_z = wm.window_center_offset_z_m;
			zone_applied = true;
			static bool zone_locate_logged = false;
			if (!zone_locate_logged) {
				zone_locate_logged = true;
				IPC_WARN(s,
				         "ZONES IPC: first zone-scoped locate, rect=(%d,%d %dx%d) px, "
				         "canvas=%ux%u (transposed=%d) screen=%.3fx%.3fm offset=(%.4f,%.4f)m",
				         rig->zone_x_px, rig->zone_y_px, rig->zone_w_px, rig->zone_h_px, canvas_w,
				         canvas_h, zone_transposed ? 1 : 0, (double)screen_width_m,
				         (double)screen_height_m, (double)zone_eye_offset_x, (double)zone_eye_offset_y);
			}
		}
	}

	// The ACTIVE rendering mode's view count (1 = 2D/mono, 2 = stereo, 4 = Quad).
	// NOT the locate's `view_count` param: an extension app locates against its
	// stereo view-config (always >=2) and merely *submits* fewer in 2D, so
	// `view_count` doesn't track the mode. The client forwards the active mode's
	// view count in rig->render_view_count (OUTPUT_MODE doesn't cross IPC); for
	// non-rig locates the server head device's active mode is authoritative. Used
	// below to size the per-view eye set and the 2D mono-collapse.
	uint32_t active_view_count = view_count;
	if (rig != NULL && rig->render_view_count > 0) {
		active_view_count = rig->render_view_count;
	} else if (head != NULL && head->hmd != NULL && head->rendering_mode_count > 0 &&
	           head->hmd->active_rendering_mode_index < head->rendering_mode_count) {
		active_view_count = head->rendering_modes[head->hmd->active_rendering_mode_index].view_count;
	}

	// Eyes: DP-tracked if available (Leia/M2 plugs in here unchanged), else the
	// nominal viewer layout. head_eyes is the head's per-view eye set (N entries —
	// nothing special about 2 views in DXR: Quad is 4 views with an elevated upper
	// row); raw_eyes is the render input (collapsed to a centered eye for 2D).
	// The DP owns the per-view optical layout; the runtime never synthesizes it.
	struct xrt_vec3 head_eyes[XRT_MAX_VIEWS];
	uint32_t head_eye_count = 0;
	bool is_tracking = false;
	int64_t sample_time_ns = 0;
	struct xrt_eye_positions eyes = {0};
	// N6 Part 1 (#2144): the eyes at the locate's display time, not "latest".
	// XR_DXR_display_info v25: a fixed-viewer client's views are the nominal
	// layout below even on a display that tracks (its weave keeps the DP's).
	bool have_dp_eyes = false;
	if (reframed && !ics->fixed_viewer) {
		// A window / element wholly on a non-primary screen: THAT screen's eyes.
		eyes = reframe_eyes;
		have_dp_eyes = eyes.valid && eyes.count > 0;
	} else if (!reframed && weave_window_id != 0) {
#ifdef COMP_MULTI_HAVE_WEAVE
		// ADR-067: for this window, not the engine's current one.
		have_dp_eyes = !ics->fixed_viewer &&
		               comp_multi_weave_window_get_eyes(ics->xc, weave_window_id, at_timestamp_ns, &eyes) &&
		               eyes.valid && eyes.count > 0;
#endif
	} else if (!reframed) {
		have_dp_eyes = !ics->fixed_viewer &&
		               multi_compositor_get_eye_positions_at(mc, at_timestamp_ns, &eyes) && eyes.valid &&
		               eyes.count > 0;
	}
	if (have_dp_eyes && weave_window_id != 0) {
		ipc_weave_window_eye_set(rig, fallback_eye_relation, &eyes);
	}
	if (have_dp_eyes) {
		head_eye_count = (eyes.count < XRT_MAX_VIEWS) ? eyes.count : XRT_MAX_VIEWS;
		for (uint32_t i = 0; i < head_eye_count; i++) {
			head_eyes[i] = (struct xrt_vec3){eyes.eyes[i].x, eyes.eyes[i].y, eyes.eyes[i].z};
		}
		is_tracking = eyes.is_tracking;
		sample_time_ns = eyes.timestamp_ns;
	} else {
		float ipd = (fallback_eye_relation != NULL && fallback_eye_relation->x > 0.0f)
		                ? fallback_eye_relation->x
		                : 0.063f;
		float nx = s->xsysc->info.nominal_viewer_x_m;
		float ny = s->xsysc->info.nominal_viewer_y_m;
		float nz = s->xsysc->info.nominal_viewer_z_m;
		if (reframed && reframe_nominal_z_m > 0.0f) {
			nx = 0.0f; // the framing screen's nominal viewer (ADR-047 Amendment 4 addendum)
			ny = 0.0f;
			nz = reframe_nominal_z_m;
		}
		if (nz <= 0.0f) {
			nz = 0.6f; // sane default if the DP left it unset
		}
		// One nominal eye per active view. The device's per-view eye offsets carry
		// the optical layout (sim fills N: views 0-1 stereo, 2-3 elevated for Quad;
		// they're absolute display-space eyes). Fall back to a stereo pair around
		// the nominal viewer when the device exposes none (or for 2-view modes).
		head_eye_count = (active_view_count < XRT_MAX_VIEWS) ? active_view_count : XRT_MAX_VIEWS;
		if (head_eye_count < 2) {
			head_eye_count = 2; // always keep a head pair for the raw channel
		}
		bool have_offsets = head != NULL && head->hmd != NULL &&
		                    (head->hmd->view_eye_offsets[1].x != 0.0f ||
		                     head->hmd->view_eye_offsets[1].y != 0.0f);
		for (uint32_t i = 0; i < head_eye_count; i++) {
			if (have_offsets) {
				const struct xrt_vec3 *o = &head->hmd->view_eye_offsets[i];
				head_eyes[i] = (struct xrt_vec3){nx + o->x, o->y, o->z > 0.0f ? o->z : nz};
			} else {
				head_eyes[i] =
				    (struct xrt_vec3){nx + ((i & 1u) ? ipd * 0.5f : -ipd * 0.5f), ny, nz};
			}
		}
	}

	// ADR-054 N6 Part 2: the primary screen's viewer source. When the
	// service's arbitration routed it to a viewer-tracking provider (the DP
	// does not track, policy EXTERNAL_OK), the provider's pair replaces the
	// head set above — the DP's or the nominal layout, whose N-view shape is
	// kept and translated onto the pair (xrt_viewer_tracking_splice). A
	// tracking DP's eyes are never replaced (the call answers false).
	{
		struct xrt_eye_positions cur = {0};
		cur.count = head_eye_count;
		cur.valid = head_eye_count > 0;
		for (uint32_t i = 0; i < head_eye_count && i < XRT_MAX_VIEWS; i++) {
			cur.eyes[i] = (struct xrt_eye_position){head_eyes[i].x, head_eyes[i].y, head_eyes[i].z};
		}
		// A re-framed locate already took its screen's provider (above).
		if (!reframed &&
		    ipc_viewer_override_eyes(ics, XRT_VIEWER_SCREEN_PRIMARY, at_timestamp_ns, &cur, cur.valid)) {
			head_eye_count = cur.count < XRT_MAX_VIEWS ? cur.count : XRT_MAX_VIEWS;
			for (uint32_t i = 0; i < head_eye_count; i++) {
				head_eyes[i] = (struct xrt_vec3){cur.eyes[i].x, cur.eyes[i].y, cur.eyes[i].z};
			}
			is_tracking = cur.is_tracking;
			sample_time_ns = cur.timestamp_ns;
			have_dp_eyes = true;
		}
	}

	// Render input. 2D / mono: collapse to a CENTERED eye so the off-axis frustum
	// is symmetric (no off-center crop / parallax shift). 3D: per-eye off-axis.
	//
	// Re-express the render eyes relative to the zone centre when a zone is
	// applied (display-zones P5, #570) — display-local shift, BEFORE the Kooima
	// compute folds in the rig display_pose. zone_eye_offset_* is (0,0,0) for
	// non-zone locates, so this is identity then. head_eyes stays unshifted (the
	// raw face-dot channel below reports it verbatim). Mirrors oxr_session.c.
	struct xrt_vec3 raw_eyes[XRT_MAX_VIEWS] = {0};
	uint32_t eye_count;
	if (active_view_count == 1) {
		// 2D / mono: collapse the head pair to a centered eye.
		uint32_t nc = head_eye_count < 2 ? head_eye_count : 2;
		struct xrt_vec3 c = {0, 0, 0};
		for (uint32_t i = 0; i < nc; i++) {
			c.x += head_eyes[i].x;
			c.y += head_eyes[i].y;
			c.z += head_eyes[i].z;
		}
		float inv = nc > 0 ? 1.0f / (float)nc : 1.0f;
		raw_eyes[0] = (struct xrt_vec3){c.x * inv - zone_eye_offset_x - win_eye_offset_x,
		                                c.y * inv - zone_eye_offset_y - win_eye_offset_y,
		                                c.z * inv - zone_eye_offset_z - win_eye_offset_z};
		eye_count = 1;
	} else {
		// N-view: one render eye per active view (2 stereo, 4 Quad, …). The DP's
		// per-view layout already encodes the elevated rows; just rebase by the zone.
		eye_count = active_view_count < head_eye_count ? active_view_count : head_eye_count;
		if (eye_count > XRT_MAX_VIEWS) {
			eye_count = XRT_MAX_VIEWS;
		}
		for (uint32_t i = 0; i < eye_count; i++) {
			raw_eyes[i] = (struct xrt_vec3){head_eyes[i].x - zone_eye_offset_x - win_eye_offset_x,
			                                head_eyes[i].y - zone_eye_offset_y - win_eye_offset_y,
			                                head_eyes[i].z - zone_eye_offset_z - win_eye_offset_z};
		}
	}

#ifdef COMP_MULTI_SHARED_SURFACE
	// #59 Task 10: rotate the (window-centre-relative) render eyes into the
	// window's LOCAL frame by the inverse window orientation — the eyes above are
	// already centre-relative (win_eye_offset subtracted), so this is exactly the
	// Windows `inv_q * delta`. The client then renders flat window content with
	// tilt-correct parallax; the compositor's quad places it in space.
	if (win_has_orientation) {
		struct xrt_quat inv_q;
		math_quat_invert(&win_orient, &inv_q);
		for (uint32_t i = 0; i < eye_count; i++) {
			struct xrt_vec3 r;
			math_quat_rotate_vec3(&inv_q, &raw_eyes[i], &r);
			raw_eyes[i] = r;
		}
	}
#endif

	// A chained XR_DXR_view_rig descriptor supplies the world-space rig pose +
	// tunables. DISPLAY rigs (the cube's orbit camera) run display-centric math;
	// CAMERA rigs (EarthView's fly camera) run the camera-centric math so the
	// convergence (zero-parallax) plane sits at 1/convergenceDiopters, NOT pinned
	// to the display plane. The display3d fallback ignored the camera rig's
	// inv_convergence_distance, collapsing the convergence onto the nominal
	// viewing distance — the ~2x-too-close ZDP on Android (the Windows D3D11
	// server + the in-process oxr_session.c both already branch on camera vs
	// display; this path was the lone holdout).
	const bool rig_display = rig != NULL && rig->rig_type == IPC_VIEW_RIG_DISPLAY;
	const bool rig_camera = rig != NULL && rig->rig_type == IPC_VIEW_RIG_CAMERA;
	const bool rig_any = rig_display || rig_camera;
	// The wire rig pose is in the head device's tracking-origin space (the
	// client converted it from the app's locate space, #1370).
	//
	// #1370, legacy (no-rig) clients: the display plane is the HEAD DEVICE
	// pose, exactly like the D3D11 server's use_qwerty_head path for a
	// runtime-owned window. It rides back in out_head_relation, so the
	// client's standard T_base_head chain carries the head motion in
	// whatever base space the app asked for (the #739 lesson: carry motion
	// through the chain), while the per-view poses stay head-local below -
	// #48's plane-relative transport is unchanged. A controller-placed window
	// keeps the identity head (a workspace tile). On Android the head pose is
	// the nominal eye the per-client LOCAL is seeded from, so a LOCAL locate
	// is byte-identical to the pre-#1370 result.
	// #2189: the PHYSICAL plane is resolved whether or not a rig replaces it
	// (rig-scoped hand joints are undone by it); the display pose is then the
	// rig's, else that plane — exactly as before.
	struct xrt_vec3 phys_pos = {0, 0, 0};
	struct xrt_quat phys_ori = XRT_QUAT_IDENTITY;
	if (!placed_window && head != NULL) {
		struct xrt_space_relation head_rel = XRT_SPACE_RELATION_ZERO;
		xrt_device_get_tracked_pose(head, XRT_INPUT_GENERIC_HEAD_POSE, at_timestamp_ns, &head_rel);
		const enum xrt_space_relation_flags head_valid = (enum xrt_space_relation_flags)(
		    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT);
		if ((head_rel.relation_flags & head_valid) == head_valid) {
			phys_pos = head_rel.pose.position;
			phys_ori = head_rel.pose.orientation;
		}
	}
	const struct xrt_pose phys_plane = {phys_ori, phys_pos};
	struct xrt_vec3 display_pos = phys_pos;
	struct xrt_quat display_ori = phys_ori;
	if (rig_any) {
		display_pos = rig->pose.position;
		display_ori = rig->pose.orientation;
		// XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): follow navigation.
		// This path has no workspace rig override, so `rig` is the wire rig.
		struct xrt_pose p = {display_ori, display_pos};
		if (ipc_view_rig_follow(s, rig, at_timestamp_ns, screen_height_m, &p, rig_reply)) {
			display_pos = p.position;
			display_ori = p.orientation;
		}
	}

	dxr_screen scr = {screen_width_m, screen_height_m};
	struct xrt_pose display_pose = {display_ori, display_pos};

	struct xrt_vec3 nominal_viewer = {0.0f, s->xsysc->info.nominal_viewer_y_m, s->xsysc->info.nominal_viewer_z_m};
	if (reframed && reframe_nominal_z_m > 0.0f) {
		nominal_viewer = (struct xrt_vec3){0.0f, 0.0f, reframe_nominal_z_m}; // the framing screen's
	}
	const struct xrt_vec3 *rig_nominal = rig_any ? &nominal_viewer : NULL;

	struct dxr_xrt_view rig_views[XRT_MAX_VIEWS];
	if (rig_camera) {
		// CAMERA-CENTRIC PATH — canonical camera3d math (mirrors the D3D11/SR
		// server ipc_try_get_sr_view_poses and oxr_session.c in-process). The
		// convergence plane = 1/inv_convergence_distance; screen height only sets
		// the FOV aspect, never the convergence.
		dxr_camera3d_tunables ct = (dxr_camera3d_tunables){
		    .ipd_factor = rig->ipd_factor,
		    .parallax_factor = rig->parallax_factor,
		    .inv_convergence_distance = rig->inv_convergence_distance,
		    .half_tan_vfov = rig->half_tan_vfov,
		    .m2v = rig->m2v,
		};
		dxr_xrt_camera3d_compute_views(raw_eyes, eye_count, rig_nominal, &scr, &ct, &display_pose,
		                               rig_views);
	} else {
		dxr_display3d_tunables dt = dxr_display3d_default_tunables();
		if (rig_display) {
			dt.ipd_factor = rig->ipd_factor;
			dt.parallax_factor = rig->parallax_factor;
			dt.perspective_factor = rig->perspective_factor;
			dt.virtual_display_height = rig->virtual_display_height;
		} else {
			dt.virtual_display_height = screen_height_m; // identity m2v
		}
		dxr_xrt_display3d_compute_views(raw_eyes, eye_count, rig_nominal, &scr, &dt, &display_pose,
		                                rig_views);
	}

	out_head_relation->relation_flags =
	    (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_POSITION_VALID_BIT |
	                                    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                    XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	                                    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);
	out_head_relation->pose.position = display_pos;
	out_head_relation->pose.orientation = display_ori;

	// Convert the world-space rig eyes to head-local poses (mirrors the D3D11
	// server tail, ipc_server_handler.c display-centric branch).
	struct xrt_quat inv_ori;
	math_quat_invert(&display_ori, &inv_ori);
	for (uint32_t i = 0; i < eye_count; i++) {
		out_fovs[i] = rig_views[i].fov;
		struct xrt_vec3 diff = {
		    rig_views[i].eye_world.x - display_pos.x,
		    rig_views[i].eye_world.y - display_pos.y,
		    rig_views[i].eye_world.z - display_pos.z,
		};
		math_quat_rotate_vec3(&inv_ori, &diff, &out_poses[i].position);
		out_poses[i].orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		if (rig_reply != NULL) {
			rig_reply->eye_world[i] = rig_views[i].eye_world;
		}
	}

	// #533: when the active mode is 2D, oxr's locate path treats the view as mono
	// (active_view_count==1) and sets XrView.pose to the CENTROID of
	// view_eye_world[0..nc) / nc (nc = DP eye count, typically 2). But here we
	// already collapsed to the cyclopean and filled only eye_world[0..eye_count);
	// for a 2D collapse (eye_count==1) the surplus stays 0, so oxr averages
	// (cyclopean + 0)/2 → HALF the eye distance → the asset renders ~2x zoomed.
	// Duplicate the collapsed eye into the surplus entries so the centroid equals
	// it. (out_fovs/out_poses are duplicated separately by fill_surplus_view_poses.)
	if (rig_reply != NULL && eye_count > 0) {
		for (uint32_t i = eye_count; i < XRT_MAX_VIEWS; i++) {
			rig_reply->eye_world[i] = rig_reply->eye_world[eye_count - 1];
		}
	}

	// XR_DXR_view_rig raw channel: the head's actual display-space eyes (the
	// face-dot the app HUD reads), plus the display plane + canvas. Reported
	// independent of the 2D render collapse above.
	if (rig_reply != NULL) {
		uint32_t raw_n = head_eye_count;
		if (raw_n > XRT_MAX_VIEWS) {
			raw_n = XRT_MAX_VIEWS;
		}
		for (uint32_t i = 0; i < raw_n; i++) {
			rig_reply->raw.eyes[i] = head_eyes[i];
		}
		rig_reply->raw.eye_count = raw_n;
		rig_reply->raw.sample_time_ns = sample_time_ns;
		rig_reply->raw.is_tracking = is_tracking ? 1u : 0u;
		rig_reply->raw.display_pose = display_pose;
		// Raw canvas channel reports the FULL window/canvas (the app reads it as
		// its full surface for tile sizing + its own zone math, NOT the zone
		// sub-rect). The zone is conveyed separately via the zone chain, so leave
		// this describing the whole window even when a zone is applied to the FOV.
		// MUST use the pre-zone-rebase pixel dims (canvas_*_px) — wm.window_pixel_*
		// was overwritten with the ZONE dims by u_canvas_apply_to_metrics above,
		// and leaking those here collapses the app's zone ×0.75/frame (#570).
		rig_reply->raw.rect_x_px = 0;
		rig_reply->raw.rect_y_px = 0;
		rig_reply->raw.rect_w_px = canvas_w_px;
		rig_reply->raw.rect_h_px = canvas_h_px;
		rig_reply->raw.size_w_m = canvas_w_m;
		rig_reply->raw.size_h_m = canvas_h_m;
		rig_reply->raw.valid = 1;
		// #2189: the canvas the render eyes were rebased by — the zone and window
		// centre offsets, and (shared-surface builds) the window orientation.
		{
#ifdef COMP_MULTI_SHARED_SURFACE
			const bool canvas_rotated = win_has_orientation;
#else
			const bool canvas_rotated = false;
#endif
			fill_rig_canvas(rig_reply, screen_width_m, screen_height_m,
			                (struct xrt_vec3){zone_eye_offset_x + win_eye_offset_x,
			                                  zone_eye_offset_y + win_eye_offset_y,
			                                  zone_eye_offset_z + win_eye_offset_z},
			                win_orient, canvas_rotated, &nominal_viewer, &phys_plane);
		}
		rig_reply->rig_applied =
		    rig_camera ? IPC_VIEW_RIG_CAMERA : (rig_display ? IPC_VIEW_RIG_DISPLAY : IPC_VIEW_RIG_NONE);
	}

	fill_surplus_view_poses(head, eye_count, view_count, out_fovs, out_poses);

	// First-call + periodic (~5s @ 60fps) diagnostics — never per-frame.
	static bool first_call = true;
	if (first_call) {
		first_call = false;
		IPC_WARN(s,
		         "oop Kooima: FIRST CALL view_count=%u dp_eyes=%d screen=%.3fx%.3fm win_px=%ux%u "
		         "winOffset=(%.4f,%.4f)m",
		         view_count, (int)have_dp_eyes, (double)screen_width_m, (double)screen_height_m,
		         (unsigned)wm.window_pixel_width, (unsigned)wm.window_pixel_height,
		         (double)win_eye_offset_x, (double)win_eye_offset_y);
	}
	static int log_counter = 0;
	if (++log_counter >= 300) {
		log_counter = 0;
		float h = (out_fovs[0].angle_right - out_fovs[0].angle_left) * 180.0f / 3.14159265f;
		float v = (out_fovs[0].angle_up - out_fovs[0].angle_down) * 180.0f / 3.14159265f;
		float fov_aspect = (v != 0.0f) ? (h / v) : 0.0f;
		IPC_WARN(s,
		         "oop Kooima: views=%u screen=%.3fx%.3fm winOffset=(%.4f,%.4f)m FOV H=%.1f° V=%.1f° "
		         "fovAspect=%.3f dp_eyes=%d tracking=%d rig=%d zone=%d",
		         view_count, (double)screen_width_m, (double)screen_height_m, (double)win_eye_offset_x,
		         (double)win_eye_offset_y, (double)h, (double)v,
		         (double)fov_aspect, (int)have_dp_eyes, (int)is_tracking, (int)rig_display, (int)zone_applied);
	}

	return true;
}
#endif // XRT_OS_ANDROID || XRT_OS_MACOS || COMP_MULTI_HAVE_WEAVE || COMP_MULTI_SHARED_SURFACE


static xrt_result_t
validate_origin_id(volatile struct ipc_client_state *ics, int64_t origin_id, struct xrt_tracking_origin **out_xtrack)
{
	if (origin_id >= XRT_SYSTEM_MAX_DEVICES) {
		IPC_ERROR(ics->server, "Invalid origin ID (origin_id >= XRT_SYSTEM_MAX_DEVICES)!");
		return XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_tracking_origin *xtrack = ics->server->xtracks[origin_id];
	if (xtrack == NULL) {
		IPC_ERROR(ics->server, "Invalid origin ID (xtrack is NULL)!");
		return XRT_ERROR_IPC_FAILURE;
	}

	*out_xtrack = xtrack;

	return XRT_SUCCESS;
}

static xrt_result_t
validate_swapchain_state(volatile struct ipc_client_state *ics, uint32_t *out_index)
{
	// Our handle is just the index for now.
	uint32_t index = 0;
	for (; index < IPC_MAX_CLIENT_SWAPCHAINS; index++) {
		if (!ics->swapchain_data[index].active) {
			break;
		}
	}

	if (index >= IPC_MAX_CLIENT_SWAPCHAINS) {
		IPC_ERROR(ics->server, "Too many swapchains!");
		return XRT_ERROR_IPC_FAILURE;
	}

	*out_index = index;

	return XRT_SUCCESS;
}

static void
set_swapchain_info(volatile struct ipc_client_state *ics,
                   uint32_t index,
                   const struct xrt_swapchain_create_info *info,
                   struct xrt_swapchain *xsc)
{
	ics->xscs[index] = xsc;
	ics->swapchain_data[index].active = true;
	ics->swapchain_data[index].width = info->width;
	ics->swapchain_data[index].height = info->height;
	ics->swapchain_data[index].format = info->format;
	ics->swapchain_data[index].image_count = xsc->image_count;
}

static xrt_result_t
validate_reference_space_type(volatile struct ipc_client_state *ics, enum xrt_reference_space_type type)
{
	if ((uint32_t)type >= XRT_SPACE_REFERENCE_TYPE_COUNT) {
		IPC_ERROR(ics->server, "Invalid reference space type %u", type);
		return XRT_ERROR_IPC_FAILURE;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
validate_device_feature_type(volatile struct ipc_client_state *ics, enum xrt_device_feature_type type)
{
	if ((uint32_t)type >= XRT_DEVICE_FEATURE_MAX_ENUM) {
		IPC_ERROR(ics->server, "Invalid device feature type %u", type);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	return XRT_SUCCESS;
}


static xrt_result_t
validate_space_id(volatile struct ipc_client_state *ics, int64_t space_id, struct xrt_space **out_xspc)
{
	if (space_id < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}

	if (space_id >= IPC_MAX_CLIENT_SPACES) {
		return XRT_ERROR_IPC_FAILURE;
	}

	if (ics->xspcs[space_id] == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	*out_xspc = (struct xrt_space *)ics->xspcs[space_id];

	return XRT_SUCCESS;
}

static xrt_result_t
get_new_space_id(volatile struct ipc_client_state *ics, uint32_t *out_id)
{
	// Our handle is just the index for now.
	uint32_t index = 0;
	for (; index < IPC_MAX_CLIENT_SPACES; index++) {
		if (ics->xspcs[index] == NULL) {
			break;
		}
	}

	if (index >= IPC_MAX_CLIENT_SPACES) {
		IPC_ERROR(ics->server, "Too many spaces!");
		return XRT_ERROR_IPC_FAILURE;
	}

	*out_id = index;

	return XRT_SUCCESS;
}

static xrt_result_t
track_space(volatile struct ipc_client_state *ics, struct xrt_space *xs, uint32_t *out_id)
{
	uint32_t id = UINT32_MAX;
	xrt_result_t xret = get_new_space_id(ics, &id);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	// Remove volatile
	struct xrt_space **xs_ptr = (struct xrt_space **)&ics->xspcs[id];
	xrt_space_reference(xs_ptr, xs);

	*out_id = id;

	return XRT_SUCCESS;
}


static xrt_result_t
get_new_localspace_id(volatile struct ipc_client_state *ics, uint32_t *out_local_id, uint32_t *out_local_floor_id)
{
	// Our handle is just the index for now.
	uint32_t index = 0;
	for (; index < IPC_MAX_CLIENT_SPACES; index++) {
		if (ics->server->xso->localspace[index] == NULL) {
			break;
		}
	}

	if (index >= IPC_MAX_CLIENT_SPACES) {
		IPC_ERROR(ics->server, "Too many localspaces!");
		return XRT_ERROR_IPC_FAILURE;
	}

	ics->local_space_overseer_index = index;
	index = 0;
	for (; index < IPC_MAX_CLIENT_SPACES; index++) {
		if (ics->xspcs[index] == NULL) {
			break;
		}
	}

	if (index >= IPC_MAX_CLIENT_SPACES) {
		IPC_ERROR(ics->server, "Too many spaces!");
		return XRT_ERROR_IPC_FAILURE;
	}

	ics->local_space_index = index;
	*out_local_id = index;

	for (index = 0; index < IPC_MAX_CLIENT_SPACES; index++) {
		if (ics->server->xso->localfloorspace[index] == NULL) {
			break;
		}
	}

	if (index >= IPC_MAX_CLIENT_SPACES) {
		IPC_ERROR(ics->server, "Too many localfloorspaces!");
		return XRT_ERROR_IPC_FAILURE;
	}

	ics->local_floor_space_overseer_index = index;

	for (index = 0; index < IPC_MAX_CLIENT_SPACES; index++) {
		if (ics->xspcs[index] == NULL && index != ics->local_space_index) {
			break;
		}
	}

	if (index >= IPC_MAX_CLIENT_SPACES) {
		IPC_ERROR(ics->server, "Too many spaces!");
		return XRT_ERROR_IPC_FAILURE;
	}

	ics->local_floor_space_index = index;
	*out_local_floor_id = index;

	return XRT_SUCCESS;
}

static xrt_result_t
create_localspace(volatile struct ipc_client_state *ics, uint32_t *out_local_id, uint32_t *out_local_floor_id)
{
	uint32_t local_id = UINT32_MAX;
	uint32_t local_floor_id = UINT32_MAX;
	xrt_result_t xret = get_new_localspace_id(ics, &local_id, &local_floor_id);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	struct xrt_space_overseer *xso = ics->server->xso;
	struct xrt_space **xslocal_ptr = (struct xrt_space **)&ics->xspcs[local_id];
	struct xrt_space **xslocalfloor_ptr = (struct xrt_space **)&ics->xspcs[local_floor_id];

	xret = xrt_space_overseer_create_local_space(xso, &xso->localspace[ics->local_space_overseer_index],
	                                             &xso->localfloorspace[ics->local_floor_space_overseer_index]);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	xrt_space_reference(xslocal_ptr, xso->localspace[ics->local_space_overseer_index]);
	xrt_space_reference(xslocalfloor_ptr, xso->localfloorspace[ics->local_floor_space_overseer_index]);
	*out_local_id = local_id;
	*out_local_floor_id = local_floor_id;

	return XRT_SUCCESS;
}

/*
 *
 * Handle functions.
 *
 */

xrt_result_t
ipc_handle_instance_get_shm_fd(volatile struct ipc_client_state *ics,
                               uint32_t max_handle_capacity,
                               xrt_shmem_handle_t *out_handles,
                               uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	assert(max_handle_capacity >= 1);

	out_handles[0] = get_ism_handle(ics);
	*out_handle_count = 1;

	// browser#103 RC-1: the first handle to cross. Any peer declaration after
	// this point is too late — this one already went to whoever the connection
	// was attributed to when it was sent.
	ics->handles_sent = true;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_instance_declare_peer(volatile struct ipc_client_state *ics,
                                 const struct ipc_peer_declaration *decl,
                                 uint32_t *out_accepted)
{
	IPC_TRACE_MARKER();

	*out_accepted = 0;

	// A refused declaration is NOT a connection failure — the caller carries on
	// with opener attribution, which is exactly what every client that never
	// declares anything gets. So every path below returns XRT_SUCCESS with
	// out_accepted 0, and the connection stays usable.
	const char *why = NULL;

	if (decl->flags != 0) {
		why = "reserved flags are not zero";
	} else if (ics->peer_declared) {
		// Settle ONCE. Otherwise a client could move its identity after a gate
		// has already run against the old one.
		why = "this connection has already settled its peer declaration";
	} else if (ics->handles_sent) {
		why = "a handle has already been duplicated to this client";
	} else if (!ipc_server_peer_declaration_allowed(ics->opener_pid, (long)decl->target_pid, &why)) {
		// why is filled in by the callee.
	} else {
		long declared = (long)decl->target_pid;
		bool delegated = declared != ics->opener_pid;

		ics->peer_declared = true;
		ics->peer_pid = declared;
		ics->client_state.pid = (int)declared;
		// ADR-034 Am.5: the declared peer is the app whose per-app pin applies.
		ipc_server_client_resolve_input_identity(ics, declared);
		// The only site that actually changes behaviour: ipc_send_handles's
		// open_target_process_dup_handle now duplicates into the declared peer
		// instead of the pipe opener.
		ics->imc.dup_target_pid = declared;

		// Re-derive the PID-reuse guard for the new identity; unreadable (a
		// restricted-token peer) is fine and matches accept-time behaviour.
		ics->peer_create_ns = 0;
		if (delegated) {
			IPC_WARN(ics->server,
			         "[PEER] client id=%u: pid %ld delegated this connection to pid %ld — handles "
			         "duplicate there and it is the peer identity (browser#103).",
			         ics->client_state.id, ics->opener_pid, declared);
		}
		*out_accepted = 1;
		return XRT_SUCCESS;
	}

	IPC_WARN(ics->server,
	         "[PEER] client id=%u: REFUSING a peer declaration of pid %lld from opener pid %ld — %s. The "
	         "connection stays attributed to the opener (browser#103).",
	         ics->client_state.id, (long long)decl->target_pid, ics->opener_pid, why != NULL ? why : "refused");
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_instance_describe_client(volatile struct ipc_client_state *ics,
                                    const struct ipc_client_description *client_desc)
{
	// #954: the client-sent pid is NO LONGER authoritative — client_state.pid is
	// the OS-derived peer pid, set at accept. Keep the client's claim only as a
	// diagnostic, and log loudly when it disagrees (a spoof attempt, or just an
	// app that reported the wrong pid). The gates read client_state.pid, so this
	// handler must not overwrite it.
	if (ics->peer_pid != 0 && (long)client_desc->pid != ics->peer_pid) {
		IPC_WARN(ics->server,
		         "describe_client: client claims pid %i but the OS-derived peer pid is %ld — "
		         "ignoring the claim (#954).",
		         client_desc->pid, ics->peer_pid);
	}
	ics->client_state.info = client_desc->info;

	// #960: verify the declared class and admit against the per-class quota.
	// The class is settled ONCE per connection; a repeat describe_client keeps it.
	if (!ics->class_verified) {
		char exe[512];
		ipc_server_peer_exe_path(ics->peer_pid, exe, sizeof(exe));
		// Input focus by application (ipc_app_group.h): keep the peer's
		// executable and parent for the sibling test on flush.
		snprintf((char *)ics->peer_exe_path, sizeof(ics->peer_exe_path), "%s", exe);
		ics->peer_parent_pid = ipc_server_peer_parent_pid(ics->peer_pid);
#ifdef XRT_OS_LINUX_DESKTOP
		// ADR-067: on native Wayland a weave window's id is its app's own token
		// (ipc_weave_window_may_be_peers).
		long ancestor = ics->peer_pid;
		for (uint32_t i = 0; i < IPC_APP_LINEAGE_MAX; i++) {
			ics->peer_lineage[i] = ancestor > 1 ? ancestor : 0;
			ancestor = ancestor > 1 ? ipc_server_peer_parent_pid(ancestor) : 0;
		}
#endif
		uint32_t verified = verify_client_class(ics, client_desc->info.declared_client_class, exe);

		struct ipc_server *s = ics->server;
		os_mutex_lock(&s->global_state.lock);
		uint32_t in_use = verified == XRT_CLIENT_CLASS_PRESENT_OWNER ? count_present_owners_locked(s, ics, exe)
		                                                           : count_class_locked(s, ics, verified);
		if (verified == XRT_CLIENT_CLASS_CAMERA_CONSUMER) {
			// The service's in-process camera consumers (input providers on the
			// shared-camera host slot) take from the same quota.
			in_use += ipc_server_stereo_camera_internal_consumer_count();
		}
		uint32_t quota = ipc_server_client_class_quota(s, verified);
		bool refused = quota != 0 && in_use >= quota;
		if (!refused) {
			ics->client_state.client_class = verified;
			ics->class_verified = true;
		}
		os_mutex_unlock(&s->global_state.lock);

		if (refused) {
			IPC_WARN(s, "[CAP] refusing client pid=%ld ('%s'): class %s quota %u/%u exhausted (#960).",
			         ics->peer_pid, client_desc->info.application_name,
			         ipc_server_client_class_str(verified), in_use, quota);
			return XRT_ERROR_CLIENT_LIMIT_REACHED;
		}
		IPC_WARN(s, "[CLASS] client id=%u pid=%ld ('%s') admitted as %s (declared %s; %u/%u of class in use).",
		         ics->client_state.id, ics->peer_pid, client_desc->info.application_name,
		         ipc_server_client_class_str(verified),
		         ipc_server_client_class_str(client_desc->info.declared_client_class), in_use + 1, quota);
	}

	struct u_pp_sink_stack_only sink;
	u_pp_delegate_t dg = u_pp_sink_stack_only_init(&sink);

#define P(...) u_pp(dg, __VA_ARGS__)
#define PNT(...) u_pp(dg, "\n\t" __VA_ARGS__)
#define PNTT(...) u_pp(dg, "\n\t\t" __VA_ARGS__)
#define EXT(NAME) PNTT(#NAME ": %s", client_desc->info.NAME ? "true" : "false")

	P("Client info:");
	PNT("id: %u", ics->client_state.id);
	PNT("application_name: '%s'", client_desc->info.application_name);
	PNT("pid: %ld (OS-derived; claimed %i)", ics->peer_pid, client_desc->pid);
	PNT("class: %s (declared %s)", ipc_server_client_class_str(ics->client_state.client_class),
	    ipc_server_client_class_str(client_desc->info.declared_client_class));
	PNT("extensions:");

	EXT(ext_hand_tracking_enabled);
	EXT(ext_hand_tracking_data_source_enabled);
	EXT(ext_eye_gaze_interaction_enabled);
	EXT(ext_hand_interaction_enabled);
	EXT(htc_facial_tracking_enabled);
	EXT(fb_body_tracking_enabled);
	EXT(meta_body_tracking_full_body_enabled);
	EXT(meta_body_tracking_calibration_enabled);
	EXT(fb_face_tracking2_enabled);
	EXT(ext_win32_appcontainer_compatible_enabled);
	EXT(ext_spatial_workspace_enabled);
	EXT(ext_weave_enabled);

#undef EXT
#undef PTT
#undef PT
#undef P

	// Log the pretty message.
	IPC_INFO(ics->server, "%s", sink.buffer);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_system_compositor_get_info(volatile struct ipc_client_state *ics,
                                      struct xrt_system_compositor_info *out_info)
{
	IPC_TRACE_MARKER();

	*out_info = ics->server->xsysc->info;

	return XRT_SUCCESS;
}

/*!
 * Multi-screen M1 (`XR_DXR_display_info` v22): the service's screen list, so an
 * IPC client's `xrEnumerateDisplaysDXR` returns exactly what an in-process app
 * would. A separate message on purpose — `xrt_system_compositor_info` crosses
 * the wire by value and is not grown for this.
 */
xrt_result_t
ipc_handle_system_enumerate_displays(volatile struct ipc_client_state *ics, struct xrt_screen_list *out_list)
{
	IPC_TRACE_MARKER();

	xrt_result_t xret = xrt_instance_enumerate_displays(ics->server->xinst, out_list);
	if (xret == XRT_ERROR_FEATURE_NOT_SUPPORTED) {
		// An instance that cannot enumerate has no screens to report.
		memset(out_list, 0, sizeof(*out_list));
		return XRT_SUCCESS;
	}
	return xret;
}

xrt_result_t
ipc_handle_session_create(volatile struct ipc_client_state *ics,
                          const struct xrt_session_info *xsi,
                          bool create_native_compositor,
                          bool *out_initial_visible,
                          bool *out_initial_focused)
{
	IPC_TRACE_MARKER();

	struct xrt_session *xs = NULL;
	struct xrt_compositor_native *xcn = NULL;

	if (ics->xs != NULL) {
		return XRT_ERROR_IPC_SESSION_ALREADY_CREATED;
	}

	// For headless sessions (create_native_compositor=false), pass NULL
	// for out_xcn so u_system::create_session registers the session for
	// event broadcasting without returning a compositor to the caller.
	//
	// Populate application_name on the session info from the IPC client's
	// instance-describe record so the compositor can surface meaningful
	// slot titles for clients that don't set XR_DXR_win32_window_binding
	// (notably Chrome WebXR, which connects without an HWND and would
	// otherwise show as "App N"). Local copy so we can modify the const
	// input without touching the caller's struct.
	struct xrt_session_info xsi_local = *xsi;
	strncpy(xsi_local.application_name,
	        (const char *)ics->client_state.info.application_name,
	        sizeof(xsi_local.application_name) - 1);
	xsi_local.application_name[sizeof(xsi_local.application_name) - 1] = '\0';

	// #960: the compositor-facing role flags follow the VERIFIED class, not the
	// client's session_info claim. A RELAY is headless by contract — it may not
	// create a compositor (that is what would make it renderable / slot-eligible).
	{
		uint32_t cls = ics->client_state.client_class;
		xsi_local.is_workspace_controller = (cls == XRT_CLIENT_CLASS_CONTROLLER);
		xsi_local.is_present_owner = (cls == XRT_CLIENT_CLASS_PRESENT_OWNER);
		xsi_local.is_bridge_relay = (cls == XRT_CLIENT_CLASS_RELAY);
		if (cls == XRT_CLIENT_CLASS_RELAY && create_native_compositor) {
			IPC_WARN(ics->server,
			         "session_create: denied — RELAY client pid %ld asked for a native compositor (#960).",
			         ics->peer_pid);
			ipc_server_set_failure_detail(ics, "denied: a RELAY client asked for a native compositor");
			return XRT_ERROR_NOT_AUTHORIZED;
		}
		if (cls == XRT_CLIENT_CLASS_CAMERA_CONSUMER) {
			// ADR-043 R3: a camera consumer has no session by contract — that is
			// what keeps it out of the panel quota.
			IPC_WARN(ics->server,
			         "session_create: denied — CAMERA_CONSUMER client pid %ld may only use the stereo "
			         "camera entry points (ADR-043 R3).",
			         ics->peer_pid);
			ipc_server_set_failure_detail(ics, "denied: a CAMERA_CONSUMER client has no session");
			return XRT_ERROR_NOT_AUTHORIZED;
		}
		if ((xsi->is_workspace_controller && cls != XRT_CLIENT_CLASS_CONTROLLER) ||
		    (xsi->is_bridge_relay && cls != XRT_CLIENT_CLASS_RELAY)) {
			IPC_WARN(ics->server,
			         "session_create: client pid %ld (class %s) claimed controller=%d relay=%d in session "
			         "info — ignored, flags follow the verified class (#960).",
			         ics->peer_pid, ipc_server_client_class_str(cls), xsi->is_workspace_controller,
			         xsi->is_bridge_relay);
		}
	}

	xrt_result_t xret = xrt_system_create_session(
	    ics->server->xsys, &xsi_local, &xs,
	    create_native_compositor ? &xcn : NULL);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	ics->client_state.session_overlay = xsi->is_overlay;
	ics->client_state.z_order = xsi->z_order;
	ics->app_share_opt_out = xsi->app_share_not_shareable; // ADR-061 spec §5

	ics->xs = xs;
	ics->xc = xcn != NULL ? &xcn->base : NULL;
	ipc_server_stereo_camera_apps_changed(ics->server->stereo_camera); // ADR-061: a new shareable session?

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// #1018: hand the compositor this client's OS-derived pid so the
	// foreground focus rule can match a client by PROCESS when no HWND matches
	// — an engine app presents through a provider overlay while the user
	// Alt-Tabs to the engine's main window. peer_pid is the #954
	// server-derived identity; the client's own claim is never trusted.
	if (ics->xc != NULL) {
		comp_d3d11_service_compositor_set_client_pid((struct xrt_compositor *)ics->xc, ics->peer_pid);
	}
#endif

	// #962: the initial visible/focused state comes from the ONE focus
	// authority (the controller's compositor focus, or the default policy) —
	// not an unconditional visible+focused, which used to leave every new
	// session FOCUSED (and its inputs live) regardless of who held focus. The
	// actual VISIBLE/FOCUSED state change events to the app are deferred for
	// AppContainer apps in oxr_session_begin().
	ipc_server_client_initial_state(ics, out_initial_visible, out_initial_focused);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_session_poll_events(volatile struct ipc_client_state *ics, union xrt_session_event *out_xse)
{
	if (ics->xs == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_session_poll_events(ics->xs, out_xse);
}

xrt_result_t
ipc_handle_session_begin(volatile struct ipc_client_state *ics)
{
	IPC_TRACE_MARKER();

	if (ics->xs == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_COMPOSITOR_NOT_CREATED;
	}

	//! @todo Pass the view type down.
	const struct xrt_begin_session_info begin_session_info = {
	    .view_type = XRT_VIEW_TYPE_STEREO,
	    .ext_hand_tracking_enabled = ics->client_state.info.ext_hand_tracking_enabled,
	    .ext_hand_tracking_data_source_enabled = ics->client_state.info.ext_hand_tracking_data_source_enabled,
	    .ext_eye_gaze_interaction_enabled = ics->client_state.info.ext_eye_gaze_interaction_enabled,
	    .ext_hand_interaction_enabled = ics->client_state.info.ext_hand_interaction_enabled,
	    .htc_facial_tracking_enabled = ics->client_state.info.htc_facial_tracking_enabled,
	    .fb_body_tracking_enabled = ics->client_state.info.fb_body_tracking_enabled,
	    .fb_face_tracking2_enabled = ics->client_state.info.fb_face_tracking2_enabled,
	    .meta_body_tracking_full_body_enabled = ics->client_state.info.meta_body_tracking_full_body_enabled,
	    .meta_body_tracking_calibration_enabled = ics->client_state.info.meta_body_tracking_calibration_enabled,
	};

	xrt_result_t xret = xrt_comp_begin_session(ics->xc, &begin_session_info);
	ipc_server_stereo_camera_apps_changed(ics->server->stereo_camera); // ADR-061
	return xret;
}

xrt_result_t
ipc_handle_session_end(volatile struct ipc_client_state *ics)
{
	IPC_TRACE_MARKER();

	// Have we created the session?
	if (ics->xs == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	// Need to check both because end session is handled by compositor.
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_COMPOSITOR_NOT_CREATED;
	}

	xrt_result_t xret = xrt_comp_end_session(ics->xc);
	ipc_server_stereo_camera_apps_changed(ics->server->stereo_camera); // ADR-061
	return xret;
}

xrt_result_t
ipc_handle_session_destroy(volatile struct ipc_client_state *ics)
{
	IPC_TRACE_MARKER();

	// Have we created the session?
	if (ics->xs == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	ipc_server_client_destroy_session_and_compositor(ics);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_session_request_file_picker(volatile struct ipc_client_state *ics,
                                       const struct ipc_file_picker_info *info,
                                       uint64_t *out_request_id)
{
	IPC_TRACE_MARKER();

	if (out_request_id != NULL) {
		*out_request_id = 0;
	}

	// XR_DXR_workspace_file_dialog Tier 1: app-side xrRequestFilePickerDXR.
	// The runtime allocates a monotonic request_id, stores (request_id ->
	// requesting slot, info) on the multi-compositor, and emits a
	// FILE_PICKER_REQUEST event into the workspace input drain so the
	// controller can spawn its picker exe. Any workspace client may call
	// this — no PID auth (the OXR layer's recursion guard already rejects
	// calls from the active workspace controller's own session).

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct ipc_server *s = ics->server;
	if (s->xsysc == NULL || ics->xc == NULL || info == NULL || out_request_id == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, (struct xrt_compositor *)ics->xc);
	if (slot < 0) {
		// Caller isn't a workspace participant (standalone in-process
		// compositor) — there's no controller to forward to. Surface
		// as IPC failure so the OXR layer can return the fallback
		// result code to the app.
		return XRT_ERROR_IPC_FAILURE;
	}
	if (!orchestrator_workspace_supports_file_dialog()) {
		// Controller is registered but did not advertise
		// `SupportsFileDialog = 1`. Queuing the event would
		// strand it on the drain channel forever; surface as
		// failure so the OXR layer returns
		// XR_FILE_PICKER_FALLBACK_TIER0_DXR and the app falls
		// back to a flat OS dialog (Tier 0 hook handles z/focus).
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_d3d11_service_workspace_post_file_picker_request(s->xsysc, slot, info, out_request_id);
#else
	(void)ics;
	(void)info;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_session_set_modal_state(volatile struct ipc_client_state *ics, bool is_open)
{
	IPC_TRACE_MARKER();

	// spec_version 10: app-side CBT hook (oxr_workspace_modal_win32) tells
	// the runtime that this client just opened (true) or closed (false) a
	// Win32 modal popup. The compositor records the bool on the per-client
	// slot; the workspace-input-event drain emits MODAL_OPEN / MODAL_CLOSE
	// to the controller so the shell can dim + drop swap-chain topmost +
	// 3D→2D toggle, and the frame-starvation timeout extension keeps
	// presenting the last-good frame for the duration. Any client may set
	// its own modal state — no PID auth (unlike workspace_set_focused_client
	// which is controller-only).

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct ipc_server *s = ics->server;
	if (s->xsysc == NULL || ics->xc == NULL) {
		// No D3D11 service compositor or this client has no compositor
		// (headless relay etc.) — modal state is meaningless. Succeed
		// silently so the client doesn't have to special-case.
		return XRT_SUCCESS;
	}
	int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, (struct xrt_compositor *)ics->xc);
	if (slot < 0) {
		// Caller isn't a workspace participant (e.g., standalone in-
		// process compositor that bypassed multi-comp). No-op success.
		return XRT_SUCCESS;
	}
	comp_d3d11_service_set_client_modal_state(s->xsysc, slot, is_open);
#else
	(void)ics;
	(void)is_open;
#endif
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_space_create_semantic_ids(volatile struct ipc_client_state *ics,
                                     uint32_t *out_root_id,
                                     uint32_t *out_view_id,
                                     uint32_t *out_local_id,
                                     uint32_t *out_local_floor_id,
                                     uint32_t *out_stage_id,
                                     uint32_t *out_unbounded_id)
{
	IPC_TRACE_MARKER();

	struct xrt_space_overseer *xso = ics->server->xso;

#define CREATE(NAME)                                                                                                   \
	do {                                                                                                           \
		*out_##NAME##_id = UINT32_MAX;                                                                         \
		if (xso->semantic.NAME == NULL) {                                                                      \
			break;                                                                                         \
		}                                                                                                      \
		uint32_t id = 0;                                                                                       \
		xrt_result_t xret = track_space(ics, xso->semantic.NAME, &id);                                         \
		if (xret != XRT_SUCCESS) {                                                                             \
			break;                                                                                         \
		}                                                                                                      \
		*out_##NAME##_id = id;                                                                                 \
	} while (false)

	CREATE(root);
	CREATE(view);
	CREATE(stage);
	CREATE(unbounded);

#undef CREATE

	xrt_result_t xret = create_localspace(ics, out_local_id, out_local_floor_id);

	return xret;
}

xrt_result_t
ipc_handle_space_create_offset(volatile struct ipc_client_state *ics,
                               uint32_t parent_id,
                               const struct xrt_pose *offset,
                               uint32_t *out_space_id)
{
	IPC_TRACE_MARKER();

	struct xrt_space_overseer *xso = ics->server->xso;

	struct xrt_space *parent = NULL;
	xrt_result_t xret = validate_space_id(ics, parent_id, &parent);
	if (xret != XRT_SUCCESS) {
		return xret;
	}


	struct xrt_space *xs = NULL;
	xret = xrt_space_overseer_create_offset_space(xso, parent, offset, &xs);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	uint32_t space_id = UINT32_MAX;
	xret = track_space(ics, xs, &space_id);

	// Track space grabs a reference, or it errors and we don't want to keep it around.
	xrt_space_reference(&xs, NULL);

	if (xret != XRT_SUCCESS) {
		return xret;
	}

	*out_space_id = space_id;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_space_create_pose(volatile struct ipc_client_state *ics,
                             uint32_t xdev_id,
                             enum xrt_input_name name,
                             uint32_t *out_space_id)
{
	IPC_TRACE_MARKER();

	struct xrt_space_overseer *xso = ics->server->xso;

	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, xdev_id, xdev);

	struct xrt_space *xs = NULL;
	xrt_result_t xret = xrt_space_overseer_create_pose_space(xso, xdev, name, &xs);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	uint32_t space_id = UINT32_MAX;
	xret = track_space(ics, xs, &space_id);

	// Track space grabs a reference, or it errors and we don't want to keep it around.
	xrt_space_reference(&xs, NULL);

	if (xret != XRT_SUCCESS) {
		return xret;
	}

	*out_space_id = space_id;

	return xret;
}

xrt_result_t
ipc_handle_space_locate_space(volatile struct ipc_client_state *ics,
                              uint32_t base_space_id,
                              const struct xrt_pose *base_offset,
                              int64_t at_timestamp,
                              uint32_t space_id,
                              const struct xrt_pose *offset,
                              struct xrt_space_relation *out_relation)
{
	IPC_TRACE_MARKER();

	struct xrt_space_overseer *xso = ics->server->xso;
	struct xrt_space *base_space = NULL;
	struct xrt_space *space = NULL;
	xrt_result_t xret;

	xret = validate_space_id(ics, base_space_id, &base_space);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Invalid base_space_id!");
		return xret;
	}

	xret = validate_space_id(ics, space_id, &space);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Invalid space_id!");
		return xret;
	}

	return xrt_space_overseer_locate_space( //
	    xso,                                //
	    base_space,                         //
	    base_offset,                        //
	    at_timestamp,                       //
	    space,                              //
	    offset,                             //
	    out_relation);                      //
}

xrt_result_t
ipc_handle_space_locate_spaces(volatile struct ipc_client_state *ics,
                               uint32_t base_space_id,
                               const struct xrt_pose *base_offset,
                               uint32_t space_count,
                               int64_t at_timestamp)
{
	IPC_TRACE_MARKER();
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_server *s = ics->server;

	struct xrt_space_overseer *xso = ics->server->xso;
	struct xrt_space *base_space = NULL;
	struct xrt_space **xspaces = NULL;
	struct xrt_pose *offsets = NULL;
	struct xrt_space_relation *out_relations = NULL;
	uint32_t *space_ids = NULL;
	xrt_result_t xret;

	// #956: bound the client-supplied count BEFORE allocating anything — it was
	// four unchecked U_TYPED_ARRAY_CALLOCs scaled by a wire uint32, i.e. a
	// ~64 GB-allocation + NULL-deref vector. A client cannot own more spaces
	// than IPC_MAX_CLIENT_SPACES, so a larger count is invalid; report it as an
	// allocation failure through the existing handshake so the client does not
	// then stream ids/offsets and desync the pipe.
	if (space_count > IPC_MAX_CLIENT_SPACES) {
		IPC_ERROR(s, "locate_spaces: space_count %u exceeds max %u — rejecting", space_count,
		          (uint32_t)IPC_MAX_CLIENT_SPACES);
		xret = XRT_ERROR_ALLOCATION;
		(void)ipc_send(imc, &xret, sizeof(enum xrt_result));
		return xret;
	}

	xspaces = U_TYPED_ARRAY_CALLOC(struct xrt_space *, space_count);
	offsets = U_TYPED_ARRAY_CALLOC(struct xrt_pose, space_count);
	out_relations = U_TYPED_ARRAY_CALLOC(struct xrt_space_relation, space_count);
	space_ids = U_TYPED_ARRAY_CALLOC(uint32_t, space_count);
	bool alloc_ok = xspaces != NULL && offsets != NULL && out_relations != NULL && space_ids != NULL;

	// #956: no global_state.lock across the wire. The handshake (send alloc
	// result, receive ids + offsets) and the final send run lock-free; the lock
	// is taken only around the space validation + overseer locate, so a client
	// that stalls mid-message can no longer freeze every other client behind
	// the server's only mutex.

	// we need to send back whether allocation succeeded so the client knows whether to send more data
	xret = alloc_ok ? XRT_SUCCESS : XRT_ERROR_ALLOCATION;
	xret = ipc_send(imc, &xret, sizeof(enum xrt_result));
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to send spaces allocate result");
		goto out_locate_spaces;
	}

	// only after sending the allocation result can we skip to the end in the allocation error case
	if (!alloc_ok) {
		IPC_ERROR(s, "Failed to allocate space for receiving spaces ids");
		xret = XRT_ERROR_ALLOCATION;
		goto out_locate_spaces;
	}

	xret = ipc_receive(imc, space_ids, space_count * sizeof(uint32_t));
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to receive spaces ids");
		goto out_locate_spaces;
	}

	xret = ipc_receive(imc, offsets, space_count * sizeof(struct xrt_pose));
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to receive spaces offsets");
		goto out_locate_spaces;
	}

	os_mutex_lock(&ics->server->global_state.lock);

	xret = validate_space_id(ics, base_space_id, &base_space);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Invalid base_space_id %d!", base_space_id);
		os_mutex_unlock(&ics->server->global_state.lock);
		// Client is receiving out_relations now, it will get xret on this receive.
		goto out_locate_spaces;
	}

	for (uint32_t i = 0; i < space_count; i++) {
		if (space_ids[i] == UINT32_MAX) {
			xspaces[i] = NULL;
		} else {
			xret = validate_space_id(ics, space_ids[i], &xspaces[i]);
			if (xret != XRT_SUCCESS) {
				U_LOG_E("Invalid space_id space_ids[%d] = %d!", i, space_ids[i]);
				os_mutex_unlock(&ics->server->global_state.lock);
				// Client is receiving out_relations now, it will get xret on this receive.
				goto out_locate_spaces;
			}
		}
	}
	xret = xrt_space_overseer_locate_spaces( //
	    xso,                                 //
	    base_space,                          //
	    base_offset,                         //
	    at_timestamp,                        //
	    xspaces,                             //
	    space_count,                         //
	    offsets,                             //
	    out_relations);                      //

	os_mutex_unlock(&ics->server->global_state.lock);

	xret = ipc_send(imc, out_relations, sizeof(struct xrt_space_relation) * space_count);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to send spaces relations");
		goto out_locate_spaces;
	}

out_locate_spaces:
	free(xspaces);
	free(offsets);
	free(out_relations);
	free(space_ids);
	return xret;
}

xrt_result_t
ipc_handle_space_locate_device(volatile struct ipc_client_state *ics,
                               uint32_t base_space_id,
                               const struct xrt_pose *base_offset,
                               int64_t at_timestamp,
                               uint32_t xdev_id,
                               struct xrt_space_relation *out_relation)
{
	IPC_TRACE_MARKER();

	struct xrt_space_overseer *xso = ics->server->xso;
	struct xrt_space *base_space = NULL;
	struct xrt_device *xdev = NULL;
	xrt_result_t xret;

	xret = validate_space_id(ics, base_space_id, &base_space);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Invalid base_space_id!");
		return xret;
	}

	xret = validate_device_id(ics, xdev_id, &xdev);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Invalid device_id!");
		return xret;
	}

	return xrt_space_overseer_locate_device( //
	    xso,                                 //
	    base_space,                          //
	    base_offset,                         //
	    at_timestamp,                        //
	    xdev,                                //
	    out_relation);                       //
}

xrt_result_t
ipc_handle_space_destroy(volatile struct ipc_client_state *ics, uint32_t space_id)
{
	struct xrt_space *xs = NULL;
	xrt_result_t xret;

	xret = validate_space_id(ics, space_id, &xs);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Invalid space_id!");
		return xret;
	}

	assert(xs != NULL);
	xs = NULL;

	// Remove volatile
	struct xrt_space **xs_ptr = (struct xrt_space **)&ics->xspcs[space_id];
	xrt_space_reference(xs_ptr, NULL);

	if (space_id == ics->local_space_index) {
		struct xrt_space **xslocal_ptr =
		    (struct xrt_space **)&ics->server->xso->localspace[ics->local_space_overseer_index];
		xrt_space_reference(xslocal_ptr, NULL);
	}

	if (space_id == ics->local_floor_space_index) {
		struct xrt_space **xslocalfloor_ptr =
		    (struct xrt_space **)&ics->server->xso->localfloorspace[ics->local_floor_space_overseer_index];
		xrt_space_reference(xslocalfloor_ptr, NULL);
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_space_mark_ref_space_in_use(volatile struct ipc_client_state *ics, enum xrt_reference_space_type type)
{
	struct xrt_space_overseer *xso = ics->server->xso;
	xrt_result_t xret;

	xret = validate_reference_space_type(ics, type);
	if (xret != XRT_SUCCESS) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Is this space already used?
	if (ics->ref_space_used[type]) {
		IPC_ERROR(ics->server, "Space '%u' already used!", type);
		return XRT_ERROR_IPC_FAILURE;
	}

	xret = xrt_space_overseer_ref_space_inc(xso, type);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_space_overseer_ref_space_inc failed");
		return xret;
	}

	// Can now mark it as used.
	ics->ref_space_used[type] = true;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_space_unmark_ref_space_in_use(volatile struct ipc_client_state *ics, enum xrt_reference_space_type type)
{
	struct xrt_space_overseer *xso = ics->server->xso;
	xrt_result_t xret;

	xret = validate_reference_space_type(ics, type);
	if (xret != XRT_SUCCESS) {
		return XRT_ERROR_IPC_FAILURE;
	}

	if (!ics->ref_space_used[type]) {
		IPC_ERROR(ics->server, "Space '%u' not used!", type);
		return XRT_ERROR_IPC_FAILURE;
	}

	xret = xrt_space_overseer_ref_space_dec(xso, type);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_space_overseer_ref_space_dec failed");
		return xret;
	}

	// Now we can mark it as not used.
	ics->ref_space_used[type] = false;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_space_recenter_local_spaces(volatile struct ipc_client_state *ics)
{
	struct xrt_space_overseer *xso = ics->server->xso;

	return xrt_space_overseer_recenter_local_spaces(xso);
}

xrt_result_t
ipc_handle_space_get_tracking_origin_offset(volatile struct ipc_client_state *ics,
                                            uint32_t origin_id,
                                            struct xrt_pose *out_offset)
{
	struct xrt_space_overseer *xso = ics->server->xso;
	struct xrt_tracking_origin *xto;
	xrt_result_t xret = validate_origin_id(ics, origin_id, &xto);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return xrt_space_overseer_get_tracking_origin_offset(xso, xto, out_offset);
}

xrt_result_t
ipc_handle_space_set_tracking_origin_offset(volatile struct ipc_client_state *ics,
                                            uint32_t origin_id,
                                            const struct xrt_pose *offset)
{
	struct xrt_space_overseer *xso = ics->server->xso;
	struct xrt_tracking_origin *xto;
	xrt_result_t xret = validate_origin_id(ics, origin_id, &xto);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return xrt_space_overseer_set_tracking_origin_offset(xso, xto, offset);
}

xrt_result_t
ipc_handle_space_get_reference_space_offset(volatile struct ipc_client_state *ics,
                                            enum xrt_reference_space_type type,
                                            struct xrt_pose *out_offset)
{
	struct xrt_space_overseer *xso = ics->server->xso;
	return xrt_space_overseer_get_reference_space_offset(xso, type, out_offset);
}

xrt_result_t
ipc_handle_space_set_reference_space_offset(volatile struct ipc_client_state *ics,
                                            enum xrt_reference_space_type type,
                                            const struct xrt_pose *offset)
{
	struct xrt_space_overseer *xso = ics->server->xso;
	return xrt_space_overseer_set_reference_space_offset(xso, type, offset);
}

xrt_result_t
ipc_handle_compositor_get_info(volatile struct ipc_client_state *ics, struct xrt_compositor_info *out_info)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	*out_info = ics->xc->info;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_window_metrics(volatile struct ipc_client_state *ics,
                                         struct xrt_window_metrics *out_metrics)
{
	IPC_TRACE_MARKER();

	struct xrt_window_metrics wm = {0};

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Per-client window metrics are only meaningful when the D3D11 service
	// compositor is in workspace mode and has assigned a slot to this client.
	// `xc` is NULL for headless / pre-render sessions; comp_d3d11_service_*
	// returns false in that case and we surface valid=false to the client.
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL) {
		(void)comp_d3d11_service_get_client_window_metrics(
		    ics->server->xsysc, ics->xc, &wm);
	}

	// One-shot diagnostic per IPC client so we can see metrics flowing.
	// Keyed on server_thread_index (one slot per concurrent client thread).
	{
		static bool logged_per_thread[IPC_MAX_CLIENTS] = {false};
		int idx = ics->server_thread_index;
		if (idx >= 0 && idx < IPC_MAX_CLIENTS && !logged_per_thread[idx]) {
			logged_per_thread[idx] = true;
			IPC_INFO(ics->server,
			         "compositor_get_window_metrics: thread=%d valid=%d "
			         "win_px=%ux%u win_m=%.3fx%.3f offset=(%.3f,%.3f,%.3f)",
			         idx, (int)wm.valid,
			         (unsigned)wm.window_pixel_width, (unsigned)wm.window_pixel_height,
			         (double)wm.window_width_m, (double)wm.window_height_m,
			         (double)wm.window_center_offset_x_m,
			         (double)wm.window_center_offset_y_m,
			         (double)wm.window_center_offset_z_m);
		}
	}
#elif defined(XRT_OS_ANDROID)
	// Out-of-process Android (#510): the per-client compositor is a
	// multi_compositor driving a per-session comp_window_android target. Return
	// its live extent so the client's oxr swaps the Kooima display meters to the
	// held orientation (#499). xc is NULL for headless / pre-render sessions.
	if (ics->xc != NULL) {
		(void)multi_compositor_get_window_metrics(multi_compositor(ics->xc), &wm);
	}
#else
	(void)ics;
#endif

	*out_metrics = wm;

	return XRT_SUCCESS;
}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
/*!
 * ADR-047 Amendment 7: this client's session-level "is anyone tracked" — its
 * own DP's answer @p own ORed with every other DP presenting for it
 * (comp_d3d11_service_get_other_screens_tracking), through @p state's
 * hand-over debounce (util/u_tracking_any.h). With no other DP presenting the
 * answer is @p own, exactly as before. Called on the client's own IPC thread.
 */
static bool
session_tracking_or(volatile struct ipc_client_state *ics, struct u_tracking_any *state, bool own)
{
	uint32_t others = 0;
	bool others_tracked = false;
	if (ics->server != NULL && ics->server->xsysc != NULL) {
		others_tracked = comp_d3d11_service_get_other_screens_tracking(
		    ics->server->xsysc, (struct xrt_compositor *)ics->xc, &others, NULL);
	}
	return u_tracking_any_update(state, os_monotonic_get_ns(), own, others_tracked, others, U_TRACKING_ANY_HOLD_NS);
}
#endif

xrt_result_t
ipc_handle_compositor_set_fixed_viewer(volatile struct ipc_client_state *ics, bool fixed)
{
	IPC_TRACE_MARKER();

	// XR_DXR_display_info v25 (XrViewLocateFixedViewerDXR): the client sends
	// this on change, before the locate it applies to; every view, eye and
	// segment query it makes from then on is framed for the nominal viewer
	// and posts no viewer-tracking demand (ipc_viewer_override_eyes).
	if (ics->fixed_viewer != fixed) {
		ics->fixed_viewer = fixed;
		IPC_INFO(ics->server, "client %u: fixed-viewer locates %s (XR_DXR_display_info v25)",
		         ics->client_state.id, fixed ? "on" : "off");
	}
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_predicted_eye_positions(volatile struct ipc_client_state *ics,
                                                  int64_t target_ns,
                                                  struct xrt_eye_positions *out_eye_positions)
{
	IPC_TRACE_MARKER();

	struct xrt_eye_positions eyes = {0};

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Full DP eye-position struct incl. is_tracking (#441 Phase 2). The
	// client's OpenXR state tracker consumes this ONLY for the derived
	// XrViewEyeTrackingStateDXR.isTracking value + the tracking-state
	// event — view poses stay server-computed (ipc_try_get_sr_view_poses),
	// so these positions never feed the client-side Kooima path.
	if (ics->server != NULL && ics->server->xsysc != NULL &&
	    comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		// Scope to THIS client's DP (#625) — same reason as the locate path:
		// a client that never renders still owns a live DP, and the xc-less
		// query would report isTracking=false for it (or another app's state)
		// even while its own located views are tracked. N6 Part 1 (#2144):
		// at the client's target time (its frame's displayTime).
		// A present-owner's locates carry a look-ahead (see
		// ipc_try_get_sr_view_poses); this ask belongs to the same
		// xrLocateViews and must name the same time, or the DP's predictor
		// is asked for two different times back to back.
		if (ics->client_state.client_class == XRT_CLIENT_CLASS_PRESENT_OWNER && target_ns > 0) {
			target_ns += weave_locate_horizon_for_ns(target_ns);
		}
		const bool have_dp = comp_d3d11_service_get_predicted_eye_positions_full_for_client_at(
		    ics->server->xsysc, (struct xrt_compositor *)ics->xc, target_ns, &eyes);
		// ADR-054 N6 Part 2: on a screen routed to the service-hosted
		// provider, the live tracking state is the provider's (its lock, its
		// staleness) — the eyes the views follow, not a display that does
		// not track.
		(void)ipc_viewer_override_eyes(ics, XRT_VIEWER_SCREEN_PRIMARY, target_ns, &eyes, have_dp && eyes.valid);

		// ADR-047 Amendment 7: the session is tracked when ANY DP presenting
		// for it sees a viewer — its own (above), or a segment DP / workspace
		// presenter / present-owner weave segment on another screen. Only
		// the boolean changes; the eyes stay this client's own screen's.
		// The client passes this answer straight through (oxr_session.c).
		eyes.is_tracking = session_tracking_or(ics, &((struct ipc_client_state *)ics)->tracking_any_locate,
		                                       u_tracking_dp_viewer_present(&eyes));
	}
#elif defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_ANDROID)
	// macOS / desktop-Linux / Android comp_multi service: THIS client's DP — its
	// per-session DP, else its weave engine's (vk or Metal backend), the same eye
	// source ipc_try_get_oop_view_poses uses for its views. Without this branch an
	// IPC session's XrViewEyeTrackingStateDXR.isTracking was constant FALSE (and
	// the tracking-state edge event never fired) even while its located views and
	// the weave itself tracked the head: the reply's eyes.valid=false made the
	// client's fetch return false, so the derived value stayed at its default.
	// Android was the last platform on the #else arm below: every
	// Android IPC app read isTracking FALSE on a tracking Leia panel.
	if (ics->xc != NULL) {
		// N6 Part 1 (#2144): at the client's target time.
		const bool have_dp = multi_compositor_get_eye_positions_at(multi_compositor(ics->xc), target_ns, &eyes);
		// ADR-054 N6 Part 2: the service-hosted provider's state when it serves the screen.
		(void)ipc_viewer_override_eyes(ics, XRT_VIEWER_SCREEN_PRIMARY, target_ns, &eyes, have_dp && eyes.valid);
	}
#else
	(void)ics;
	(void)target_ns;
#endif

	// eyes.valid == false signals "no DP / no data" to the client.
	*out_eye_positions = eyes;

	return XRT_SUCCESS;
}

/*
 * Multi-screen M6/M3 over IPC (ADR-047 Amendment 3): per-screen weaving of a
 * direct client's window, and per-segment views for its xrLocateViews. The
 * service owns the screen registry (its own instance), so the client sends
 * only its session's display pin; the table and the routing then cross the
 * wire by value. Off the D3D11 service compositor these are inert: enable is
 * a no-op, the table is empty (one view set), the routing is dropped.
 */
static_assert(sizeof(struct ipc_compositor_get_segment_metrics_reply) <= IPC_BUF_SIZE,
              "compositor_get_segment_metrics reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_compositor_set_view_routing_msg) <= IPC_BUF_SIZE,
              "compositor_set_view_routing message exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_compositor_segments_enable(volatile struct ipc_client_state *ics, uint64_t pinned_display_id)
{
	IPC_TRACE_MARKER();

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL &&
	    comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
		if (list == NULL) {
			return XRT_ERROR_ALLOCATION;
		}
		if (xrt_instance_enumerate_displays(ics->server->xinst, list) != XRT_SUCCESS) {
			memset(list, 0, sizeof(*list)); // no screens: the manager stays disabled
		}
		comp_d3d11_service_set_client_segment_screens(ics->server->xsysc, (struct xrt_compositor *)ics->xc,
		                                              list, pinned_display_id);
		free(list);
	}
#else
	(void)ics;
	(void)pinned_display_id;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_segment_metrics(volatile struct ipc_client_state *ics,
                                          struct xrt_segment_metrics *out_metrics)
{
	IPC_TRACE_MARKER();

	memset(out_metrics, 0, sizeof(*out_metrics));
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL) {
		(void)comp_d3d11_service_get_client_segment_metrics(ics->server->xsysc,
		                                                    (struct xrt_compositor *)ics->xc, out_metrics);
		// ADR-054 N6 Part 2, per screen: the client computes each segment's
		// views from this table, so the service splices the provider's eyes
		// (mapped into each routed screen's display space) here. The message
		// carries no target time: "now" — the ring extrapolates a bounded
		// distance, the same horizon the DP's own "latest" answer has.
		const int64_t now_ns = (int64_t)os_monotonic_get_ns();
		for (uint32_t i = 0; i < out_metrics->count && i < XRT_MAX_SEGMENTS; i++) {
			if (ipc_viewer_override_eyes(ics, out_metrics->seg[i].screen_id, now_ns,
			                             &out_metrics->seg[i].eyes, out_metrics->seg[i].have_eyes)) {
				out_metrics->seg[i].have_eyes = true;
			}
		}
	}
#else
	(void)ics;
#endif

	return XRT_SUCCESS;
}

/*
 * XR_DXR_weave v19 (#1884, ADR-047 Amendment 4): the present-owner's per-screen
 * segment table of its last weave, with every screen's eyes. Inert (an empty
 * table) off the D3D11 service compositor and for a client that never enabled
 * segments.
 */
static_assert(sizeof(struct ipc_weave_get_segments_reply) <= IPC_BUF_SIZE,
              "weave_get_segments reply exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_weave_get_segments(volatile struct ipc_client_state *ics, struct xrt_segment_metrics *out_metrics)
{
	IPC_TRACE_MARKER();

	memset(out_metrics, 0, sizeof(*out_metrics));
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL &&
	    comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		(void)comp_d3d11_service_weave_get_segments((struct xrt_compositor *)ics->xc, out_metrics);
	}
#else
	(void)ics;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_set_view_routing(volatile struct ipc_client_state *ics,
                                       const struct xrt_segment_view_routing *routing)
{
	IPC_TRACE_MARKER();

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL) {
		comp_d3d11_service_set_client_view_routing(ics->server->xsysc, (struct xrt_compositor *)ics->xc,
		                                           routing);
	}
#else
	(void)ics;
	(void)routing;
#endif

	return XRT_SUCCESS;
}

/*
 * XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4). The D3D11 service stores
 * the request for the commit that follows and answers with the outcome of the
 * previous one. Every other service answers "refused" (it has no drawer), so
 * the client's willDraw stays honest and the app keeps its OS cursor.
 * Per-frame while armed: never log here.
 */
static_assert(sizeof(struct ipc_compositor_set_cursor_draw_request_msg) <= IPC_BUF_SIZE,
              "compositor_set_cursor_draw_request message exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_compositor_set_cursor_draw_request(volatile struct ipc_client_state *ics,
                                              const struct ipc_cursor_draw_request *request,
                                              struct ipc_cursor_draw_outcome *out_outcome)
{
	IPC_TRACE_MARKER();

	memset(out_outcome, 0, sizeof(*out_outcome));
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL &&
	    comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		comp_d3d11_service_set_cursor_draw_request((struct xrt_compositor *)ics->xc, request, out_outcome);
		return XRT_SUCCESS;
	}
#endif
	(void)ics;
	(void)request;
	out_outcome->answered = 1;
	out_outcome->drew = 0;
	out_outcome->reason = (uint32_t)U_CURSOR_DRAW_REFUSAL_NO_COMPOSE_PASS;
	return XRT_SUCCESS;
}

/*
 * XR_DXR_cursor_depth v7 over IPC (ADR-046 Amendment 3 point 6). The D3D11
 * service measures at the commit that follows and answers with its newest
 * finished measurement. Every other service answers "no result" (valid = 0):
 * the client then has no content and the cursor sits on the screen plane.
 * Per-frame while armed: never log here.
 */
static_assert(sizeof(struct ipc_compositor_set_cursor_measure_request_msg) <= IPC_BUF_SIZE,
              "compositor_set_cursor_measure_request message exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_compositor_set_cursor_measure_request(volatile struct ipc_client_state *ics,
                                                 const struct ipc_cursor_measure_request *request,
                                                 struct ipc_cursor_measure_result *out_measurement)
{
	IPC_TRACE_MARKER();

	memset(out_measurement, 0, sizeof(*out_measurement));
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && ics->server->xsysc != NULL && ics->xc != NULL &&
	    comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		comp_d3d11_service_set_cursor_measure_request((struct xrt_compositor *)ics->xc, request, out_measurement);
		return XRT_SUCCESS;
	}
#endif
	(void)ics;
	(void)request;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_predict_frame(volatile struct ipc_client_state *ics,
                                    int64_t *out_frame_id,
                                    int64_t *out_wake_up_time_ns,
                                    int64_t *out_predicted_display_time_ns,
                                    int64_t *out_predicted_display_period_ns)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	/*
	 * We use this to signal that the session has started (session_active).
	 * #962: this promotes the client to focus ONLY under the default policy
	 * (no controller connected). With a controller, focus is the compositor's
	 * focused slot and predict_frame promotes nobody.
	 */
	ipc_server_activate_session(ics);

	int64_t gpu_time_ns = 0;
	return xrt_comp_predict_frame(        //
	    ics->xc,                          //
	    out_frame_id,                     //
	    out_wake_up_time_ns,              //
	    &gpu_time_ns,                     //
	    out_predicted_display_time_ns,    //
	    out_predicted_display_period_ns); //
}

xrt_result_t
ipc_handle_compositor_wait_woke(volatile struct ipc_client_state *ics, int64_t frame_id)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_mark_frame(ics->xc, frame_id, XRT_COMPOSITOR_FRAME_POINT_WOKE, os_monotonic_get_ns());
}

xrt_result_t
ipc_handle_compositor_begin_frame(volatile struct ipc_client_state *ics, int64_t frame_id)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_begin_frame(ics->xc, frame_id);
}

xrt_result_t
ipc_handle_compositor_discard_frame(volatile struct ipc_client_state *ics, int64_t frame_id)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_discard_frame(ics->xc, frame_id);
}

xrt_result_t
ipc_handle_compositor_get_display_refresh_rate(volatile struct ipc_client_state *ics,
                                               float *out_display_refresh_rate_hz)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_get_display_refresh_rate(ics->xc, out_display_refresh_rate_hz);
}

xrt_result_t
ipc_handle_compositor_request_display_refresh_rate(volatile struct ipc_client_state *ics, float display_refresh_rate_hz)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_request_display_refresh_rate(ics->xc, display_refresh_rate_hz);
}

xrt_result_t
ipc_handle_compositor_set_eye_tracking_mode(volatile struct ipc_client_state *ics, uint32_t mode)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	// Per-session DP policy (MANAGED/MANUAL). On the Android null+comp_multi
	// service the per-client compositor is a multi_compositor with its own DP
	// (#510/#522). On the Windows D3D11 service one panel DP is shared, so the
	// mode is the client's wish, applied while it holds the panel on the direct
	// path and handed back (next holder's wish or the default) when it loses
	// it; under a controller's compose the workspace owns mode.
#ifdef XRT_OS_ANDROID
	struct multi_compositor *mc = multi_compositor((struct xrt_compositor *)ics->xc);
	if (mc != NULL) {
		multi_compositor_set_eye_tracking_mode(mc, mode);
	}
#elif defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	comp_d3d11_service_set_eye_tracking_mode((struct xrt_compositor *)ics->xc, mode);
#else
	(void)mode;
#endif
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_request_display_mode(volatile struct ipc_client_state *ics, uint32_t enable_3d)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	// HARDWARE 2D/3D request (#533) — the weave-state signal, DECOUPLED from the
	// per-frame content (atlas tile count). Dispatch polymorphically through the
	// compositor vtable (#575): the per-client compositor drives its display
	// processor — multi_compositor on the Android null+comp_multi service,
	// comp_d3d11_service on the Windows D3D11 service. No-op for backends that
	// don't implement it. This replaces the former Android-only #ifdef, which
	// left Windows standalone forced-IPC clients with the SR stuck at its last
	// hardware state while the app rendered the other mode.
	return xrt_comp_request_display_mode((struct xrt_compositor *)ics->xc, enable_3d != 0u);
}

xrt_result_t
ipc_handle_compositor_request_rendering_mode(volatile struct ipc_client_state *ics, uint32_t mode_index)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	// CONTENT rendering mode (#553) — the atlas recipe (ADR-028), DECOUPLED
	// from the hardware 2D/3D channel above. Resolve the index against the
	// server's head device (the mode-list authority; the per-client
	// multi_compositor has no xsysd out-of-process) and record the resolved
	// grid on the per-client compositor so the per-session atlas no longer
	// has to be derived from the submission.
	struct ipc_server *s = ics->server;
	struct xrt_device *head = (s != NULL && s->xsysd != NULL) ? s->xsysd->static_roles.head : NULL;
	if (head == NULL || mode_index >= head->rendering_mode_count) {
		U_LOG_W("compositor_request_rendering_mode: invalid mode_index %u (count %u) — ignored",
		        mode_index, head != NULL ? head->rendering_mode_count : 0);
		return XRT_SUCCESS;
	}

	uint32_t tile_columns = head->rendering_modes[mode_index].tile_columns;
	uint32_t tile_rows = head->rendering_modes[mode_index].tile_rows;

	// Rare lifecycle event (mode switch / session begin+end), not per-frame —
	// and the line Windows forced-IPC validation greps for.
	U_LOG_W("CONTENT rendering mode %u arrived over IPC (grid %ux%u)", mode_index, tile_columns, tile_rows);

	// Dispatch the CONTENT mode through the compositor vtable (#575) so each
	// per-client compositor backend records it (multi_compositor on Android,
	// comp_d3d11_service on Windows) and clamps its per-session atlas to the grid.
#ifdef XRT_OS_ANDROID
	// The Android service answers the request itself: a service-mode session
	// writes nothing locally and waits for the mode-changed event (#961), and
	// only the Windows service sent one. Without it the app never learned that
	// its own 2D/3D switch took, so it asked for the same mode again.
	multi_compositor_client_request_rendering_mode(multi_compositor((struct xrt_compositor *)ics->xc), mode_index,
	                                               tile_columns, tile_rows,
	                                               head->rendering_modes[mode_index].hardware_display_3d);
#else
	xrt_comp_request_rendering_mode((struct xrt_compositor *)ics->xc, mode_index, tile_columns, tile_rows);
#endif

#if defined(XRT_OS_MACOS)
	// macOS single-process service (#48): the per-session render path
	// (render_session_to_own_target, comp_multi_system.c) syncs the CONTENT grid,
	// the hardware 2D/3D weave-state, AND the DP's output composition FROM the head
	// device's active rendering mode — it treats the device as the authority "as
	// in-process", because unlike Android's OOP runtime the service shares the
	// process with the real head device (mc->xsysd is non-NULL). So the recorded
	// grid above is re-derived from the device every frame; drive the device here
	// (mirroring the in-process oxr_xrRequestDisplayRenderingModeDXR path) so the
	// requested mode actually reaches the DP. XRT_DEVICE_PROPERTY_OUTPUT_MODE also
	// switches sim_display's output weave (2D / anaglyph / SBS / quad). (Windows
	// uses the D3D11 service's own mode path; Android records on mc with no device
	// sync — both already work, so this is scoped to macOS.)
	xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)mode_index);
#endif
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_set_performance_level(volatile struct ipc_client_state *ics,
                                            enum xrt_perf_domain domain,
                                            enum xrt_perf_set_level level)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_COMPOSITOR_NOT_CREATED;
	}

	if (ics->xc->set_performance_level == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	return xrt_comp_set_performance_level(ics->xc, domain, level);
}

static bool
_update_projection_layer(struct xrt_compositor *xc,
                         volatile struct ipc_client_state *ics,
                         volatile struct ipc_layer_entry *layer,
                         uint32_t i)
{
	// xdev
	uint32_t device_id = layer->xdev_id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for projection layer!");
		return false;
	}

	// Cast away volatile.
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	// #1486: the LAYER's own view count (the app's submitted views), like the
	// projection-depth and zone-3D variants do. The device's view count is the
	// max across rendering modes, so looking up that many swapchain ids reads
	// ids the client never wrote whenever the app submits fewer views than the
	// device can drive - and a session on PRIMARY_STEREO submits exactly 2 on a
	// 4-view device.
	uint32_t view_count = data->view_count;
	if (view_count > XRT_MAX_VIEWS) {
		U_LOG_E("Invalid view count %u for projection layer!", view_count);
		return false;
	}

	struct xrt_swapchain *xcs[XRT_MAX_VIEWS];
	for (uint32_t k = 0; k < view_count; k++) {
		const uint32_t xsci = layer->swapchain_ids[k];
		xcs[k] = ics->xscs[xsci];
		if (xcs[k] == NULL) {
			U_LOG_E("Invalid swap chain for projection layer!");
			return false;
		}
	}

	xrt_comp_layer_projection(xc, xdev, xcs, data);

	return true;
}

static bool
_update_projection_layer_depth(struct xrt_compositor *xc,
                               volatile struct ipc_client_state *ics,
                               volatile struct ipc_layer_entry *layer,
                               uint32_t i)
{
	// xdev
	uint32_t xdevi = layer->xdev_id;

	// Cast away volatile.
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, xdevi, xdev);
	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for projection layer #%u!", i);
		return false;
	}

	// #1486: bound the layer's own view count before it indexes anything, like
	// the projection and zone-3D variants do. The client writes 2*view_count
	// swapchain ids here (colour then depth), so an out-of-range count would
	// walk off both the xcs[]/d_xcs[] arrays and layer->swapchain_ids[].
	uint32_t view_count = data->view_count;
	if (view_count > XRT_MAX_VIEWS) {
		U_LOG_E("Invalid view count %u for projection layer #%u!", view_count, i);
		return false;
	}

	struct xrt_swapchain *xcs[XRT_MAX_VIEWS];
	struct xrt_swapchain *d_xcs[XRT_MAX_VIEWS];

	for (uint32_t j = 0; j < view_count; j++) {
		int xsci = layer->swapchain_ids[j];
		int d_xsci = layer->swapchain_ids[j + view_count];

		xcs[j] = ics->xscs[xsci];
		d_xcs[j] = ics->xscs[d_xsci];
		if (xcs[j] == NULL || d_xcs[j] == NULL) {
			U_LOG_E("Invalid swap chain for projection layer #%u!", i);
			return false;
		}
	}

	xrt_comp_layer_projection_depth(xc, xdev, xcs, d_xcs, data);

	return true;
}

static bool
do_single(struct xrt_compositor *xc,
          volatile struct ipc_client_state *ics,
          volatile struct ipc_layer_entry *layer,
          uint32_t i,
          const char *name,
          struct xrt_device **out_xdev,
          struct xrt_swapchain **out_xcs,
          struct xrt_layer_data **out_data)
{
	uint32_t device_id = layer->xdev_id;
	uint32_t sci = layer->swapchain_ids[0];

	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);
	struct xrt_swapchain *xcs = ics->xscs[sci];

	if (xcs == NULL) {
		U_LOG_E("Invalid swapchain for layer #%u, '%s'!", i, name);
		return false;
	}

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for layer #%u, '%s'!", i, name);
		return false;
	}

	// Cast away volatile.
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	*out_xdev = xdev;
	*out_xcs = xcs;
	*out_data = data;

	return true;
}

static bool
_update_quad_layer(struct xrt_compositor *xc,
                   volatile struct ipc_client_state *ics,
                   volatile struct ipc_layer_entry *layer,
                   uint32_t i)
{
	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "quad", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_quad(xc, xdev, xcs, data);

	return true;
}

static bool
_update_cube_layer(struct xrt_compositor *xc,
                   volatile struct ipc_client_state *ics,
                   volatile struct ipc_layer_entry *layer,
                   uint32_t i)
{
	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "cube", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_cube(xc, xdev, xcs, data);

	return true;
}

static bool
_update_cylinder_layer(struct xrt_compositor *xc,
                       volatile struct ipc_client_state *ics,
                       volatile struct ipc_layer_entry *layer,
                       uint32_t i)
{
	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "cylinder", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_cylinder(xc, xdev, xcs, data);

	return true;
}

static bool
_update_equirect1_layer(struct xrt_compositor *xc,
                        volatile struct ipc_client_state *ics,
                        volatile struct ipc_layer_entry *layer,
                        uint32_t i)
{
	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "equirect1", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_equirect1(xc, xdev, xcs, data);

	return true;
}

static bool
_update_equirect2_layer(struct xrt_compositor *xc,
                        volatile struct ipc_client_state *ics,
                        volatile struct ipc_layer_entry *layer,
                        uint32_t i)
{
	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "equirect2", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_equirect2(xc, xdev, xcs, data);

	return true;
}

static bool
_update_passthrough_layer(struct xrt_compositor *xc,
                          volatile struct ipc_client_state *ics,
                          volatile struct ipc_layer_entry *layer,
                          uint32_t i)
{
	// xdev
	uint32_t xdevi = layer->xdev_id;

	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, xdevi, xdev);

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for passthrough layer #%u!", i);
		return false;
	}

	// Cast away volatile.
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	xrt_comp_layer_passthrough(xc, xdev, data);

	return true;
}

static bool
_update_window_space_layer(struct xrt_compositor *xc,
                           volatile struct ipc_client_state *ics,
                           volatile struct ipc_layer_entry *layer,
                           uint32_t i)
{
	// Window-space layers are silently skipped if the compositor doesn't implement them.
	// Both service compositors render them: D3D11 service inline (ws_snapshot HUD path),
	// comp_multi via composite_layers_to_intermediate (#506).
	if (xc->layer_window_space == NULL) {
		return true;
	}

	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "window_space", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_window_space(xc, xdev, xcs, data);

	return true;
}

static bool
_update_local_2d_layer(struct xrt_compositor *xc,
                       volatile struct ipc_client_state *ics,
                       volatile struct ipc_layer_entry *layer,
                       uint32_t i)
{
	// Local-2D layers are silently skipped if the compositor doesn't
	// implement them (the consumer is per-API; the service path drops
	// with a one-time WARN — #439 Phase 3).
	if (xc->layer_local_2d == NULL) {
		return true;
	}

	struct xrt_device *xdev;
	struct xrt_swapchain *xcs;
	struct xrt_layer_data *data;

	if (!do_single(xc, ics, layer, i, "local_2d", &xdev, &xcs, &data)) {
		return false;
	}

	xrt_comp_layer_local_2d(xc, xdev, xcs, data);

	return true;
}

static bool
_update_zone_3d_layer(struct xrt_compositor *xc,
                      volatile struct ipc_client_state *ics,
                      volatile struct ipc_layer_entry *layer,
                      uint32_t i)
{
	// Zone-3D layers (XR_DXR_display_zones P5) are silently skipped if
	// the compositor doesn't implement them — the consumers own their
	// one-shot drop WARNs (matches the local_2d precedent).
	if (xc->layer_zone_3d == NULL) {
		return true;
	}

	uint32_t device_id = layer->xdev_id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for zone-3D layer #%u!", i);
		return false;
	}

	// Cast away volatile.
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	// Multi-swapchain lookup, projection-style: one id per view. Use the
	// layer's own view_count (the app's submitted views), like the
	// projection-depth path — zone tiles are not tied to the device's
	// view config.
	uint32_t view_count = data->view_count;
	if (view_count > XRT_MAX_VIEWS) {
		U_LOG_E("Invalid view count %u for zone-3D layer #%u!", view_count, i);
		return false;
	}

	struct xrt_swapchain *xcs[XRT_MAX_VIEWS];
	for (uint32_t k = 0; k < view_count; k++) {
		const uint32_t xsci = layer->swapchain_ids[k];
		xcs[k] = ics->xscs[xsci];
		if (xcs[k] == NULL) {
			U_LOG_E("Invalid swap chain for zone-3D layer #%u!", i);
			return false;
		}
	}

	xrt_comp_layer_zone_3d(xc, xdev, xcs, data);

	return true;
}

static bool
_update_layers(volatile struct ipc_client_state *ics, struct xrt_compositor *xc, struct ipc_layer_slot *slot)
{
	IPC_TRACE_MARKER();

	for (uint32_t i = 0; i < slot->layer_count; i++) {
		volatile struct ipc_layer_entry *layer = &slot->layers[i];

		switch (layer->data.type) {
		case XRT_LAYER_PROJECTION:
			if (!_update_projection_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_PROJECTION_DEPTH:
			if (!_update_projection_layer_depth(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_QUAD:
			if (!_update_quad_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_CUBE:
			if (!_update_cube_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_CYLINDER:
			if (!_update_cylinder_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_EQUIRECT1:
			if (!_update_equirect1_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_EQUIRECT2:
			if (!_update_equirect2_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_PASSTHROUGH:
			if (!_update_passthrough_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_WINDOW_SPACE:
			if (!_update_window_space_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_LOCAL_2D:
			if (!_update_local_2d_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		case XRT_LAYER_ZONE_3D:
			if (!_update_zone_3d_layer(xc, ics, layer, i)) {
				return false;
			}
			break;
		default: U_LOG_E("Unhandled layer type '%i'!", layer->data.type); break;
		}
	}

	return true;
}

xrt_result_t
ipc_handle_compositor_layer_sync(volatile struct ipc_client_state *ics,
                                 uint32_t slot_id,
                                 uint64_t workspace_sync_fence_value,
                                 uint32_t *out_free_slot_id,
                                 const xrt_graphics_sync_handle_t *handles,
                                 const uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Phase 2 — relay the per-frame fence value to the d3d11 service
	// compositor BEFORE dispatching the layer commit, so the per-view loop
	// in compositor_layer_commit reads a fresh value. Legacy clients send 0
	// (sentinel), and clients without a fence imported simply pass 0 every
	// frame; either way the per-view loop falls through to the legacy
	// KeyedMutex AcquireSync path. No-op for non-D3D11 native compositors.
	comp_d3d11_service_compositor_set_workspace_sync_fence_value(ics->xc, workspace_sync_fence_value);
#else
	(void)workspace_sync_fence_value;
#endif

	struct ipc_shared_memory *ism = get_ism(ics);
	struct ipc_layer_slot *slot = &ism->slots[slot_id];
	xrt_graphics_sync_handle_t sync_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	// If we have one or more save the first handle.
	if (handle_count >= 1) {
		sync_handle = handles[0];
	}

	// Free all sync handles after the first one.
	for (uint32_t i = 1; i < handle_count; i++) {
		// Checks for valid handle.
		xrt_graphics_sync_handle_t tmp = handles[i];
		u_graphics_sync_unref(&tmp);
	}

	// Copy current slot data.
	struct ipc_layer_slot copy = *slot;


	/*
	 * Transfer data to underlying compositor.
	 */

	xrt_comp_layer_begin(ics->xc, &copy.data);

	_update_layers(ics, ics->xc, &copy);

	xrt_result_t commit_ret = xrt_comp_layer_commit(ics->xc, sync_handle);

	/*
	 * Manage shared state.
	 */

	os_mutex_lock(&ics->server->global_state.lock);

	*out_free_slot_id = (ics->server->current_slot_index + 1) % IPC_MAX_SLOTS;
	ics->server->current_slot_index = *out_free_slot_id;

	os_mutex_unlock(&ics->server->global_state.lock);

	return commit_ret;
}

xrt_result_t
ipc_handle_compositor_layer_sync_with_semaphore(volatile struct ipc_client_state *ics,
                                                uint32_t slot_id,
                                                uint32_t semaphore_id,
                                                uint64_t semaphore_value,
                                                uint64_t workspace_sync_fence_value,
                                                uint32_t *out_free_slot_id)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Phase 2 — see the matching comment in ipc_handle_compositor_layer_sync.
	comp_d3d11_service_compositor_set_workspace_sync_fence_value(ics->xc, workspace_sync_fence_value);
#else
	(void)workspace_sync_fence_value;
#endif

	if (semaphore_id >= IPC_MAX_CLIENT_SEMAPHORES) {
		IPC_ERROR(ics->server, "Invalid semaphore_id");
		return XRT_ERROR_IPC_FAILURE;
	}
	if (ics->xcsems[semaphore_id] == NULL) {
		IPC_ERROR(ics->server, "Semaphore of id %u not created!", semaphore_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_compositor_semaphore *xcsem = ics->xcsems[semaphore_id];

	struct ipc_shared_memory *ism = get_ism(ics);
	struct ipc_layer_slot *slot = &ism->slots[slot_id];

	// Copy current slot data.
	struct ipc_layer_slot copy = *slot;



	/*
	 * Transfer data to underlying compositor.
	 */

	xrt_comp_layer_begin(ics->xc, &copy.data);

	_update_layers(ics, ics->xc, &copy);

	xrt_result_t commit_ret = xrt_comp_layer_commit_with_semaphore(ics->xc, xcsem, semaphore_value);

	/*
	 * Manage shared state.
	 */

	os_mutex_lock(&ics->server->global_state.lock);

	*out_free_slot_id = (ics->server->current_slot_index + 1) % IPC_MAX_SLOTS;
	ics->server->current_slot_index = *out_free_slot_id;

	os_mutex_unlock(&ics->server->global_state.lock);

	return commit_ret;
}

xrt_result_t
ipc_handle_compositor_create_passthrough(volatile struct ipc_client_state *ics,
                                         const struct xrt_passthrough_create_info *info)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_create_passthrough(ics->xc, info);
}

xrt_result_t
ipc_handle_compositor_create_passthrough_layer(volatile struct ipc_client_state *ics,
                                               const struct xrt_passthrough_layer_create_info *info)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_create_passthrough_layer(ics->xc, info);
}

xrt_result_t
ipc_handle_compositor_destroy_passthrough(volatile struct ipc_client_state *ics)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	xrt_comp_destroy_passthrough(ics->xc);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_set_thread_hint(volatile struct ipc_client_state *ics,
                                      enum xrt_thread_hint hint,
                                      uint32_t thread_id)

{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_set_thread_hint(ics->xc, hint, thread_id);
}

xrt_result_t
ipc_handle_compositor_get_reference_bounds_rect(volatile struct ipc_client_state *ics,
                                                enum xrt_reference_space_type reference_space_type,
                                                struct xrt_vec2 *bounds)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_get_reference_bounds_rect(ics->xc, reference_space_type, bounds);
}

xrt_result_t
ipc_handle_system_get_clients(volatile struct ipc_client_state *_ics, struct ipc_client_list *list)
{
	struct ipc_server *s = _ics->server;

	// Look client list.
	os_mutex_lock(&s->global_state.lock);

	uint32_t count = 0;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {

		volatile struct ipc_client_state *ics = &s->threads[i].ics;

		// Is this thread running?
		if (ics->server_thread_index < 0) {
			continue;
		}

		list->ids[count++] = ics->client_state.id;
	}

	list->id_count = count;

	// Unlock now.
	os_mutex_unlock(&s->global_state.lock);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_system_get_display_status(volatile struct ipc_client_state *_ics, struct ipc_display_status *out_status)
{
	struct ipc_server *s = _ics->server;
	struct ipc_display_status st = {0};

	struct xrt_device *head = s->xsysd != NULL ? s->xsysd->static_roles.head : NULL;
	if (head != NULL && head->hmd != NULL) {
		st.mode_valid = true;
		st.active_rendering_mode = head->hmd->active_rendering_mode_index;
	}

	// Live tracking state straight from a display processor (#558). The
	// Windows D3D11 service owns one system-wide DP; on Android the DP
	// hangs off whichever client session is rendering, so borrow the first
	// session's multi_compositor (same per-acquire read the locate path
	// uses — eyes.valid=false simply means "no DP / nothing rendering").
	struct xrt_eye_positions eyes = {0};
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc != NULL && comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		(void)comp_d3d11_service_get_predicted_eye_positions_full(s->xsysc, &eyes);
	}
#elif defined(XRT_OS_ANDROID)
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->server_thread_index < 0 || ics->xc == NULL) {
			continue;
		}
		struct multi_compositor *mc = multi_compositor((struct xrt_compositor *)ics->xc);
		if (mc != NULL && multi_compositor_get_predicted_eye_positions(mc, &eyes)) {
			break;
		}
	}
#endif
	if (eyes.valid) {
		st.tracking_valid = true;
		st.is_tracking = eyes.is_tracking;
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// ADR-047 Amendment 7: the system is tracking when any presenting DP is —
	// the panel DP above, or any secondary workspace presenter / segment DP
	// on another screen. A status read, not a decision: undebounced.
	if (s->xsysc != NULL && comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		uint32_t others = 0;
		if (comp_d3d11_service_get_other_screens_tracking(s->xsysc, NULL, &others, NULL)) {
			st.is_tracking = true;
		}
		if (others > 0) {
			st.tracking_valid = true;
		}
	}
#endif

	*out_status = st;
	return XRT_SUCCESS;
}

/*
 * ADR-051 D3 (display dashboard phase 2): the service's display status
 * snapshot, session-free, for DIAG clients only (`displayxr-cli status`, the
 * Dashboard through it, the MCP surface through the CLI). Read-only. The
 * snapshot crosses in fixed-size pieces — the head with one screen row per
 * `system_get_status_snapshot(screen_index)`, one client row per
 * `system_get_client_segments(client_id)` — each carrying the generation it
 * belongs to, so a reader that sees two generations refetches.
 */
static xrt_result_t
require_status_diag(volatile struct ipc_client_state *ics, const char *what)
{
	if (ics->client_state.client_class != XRT_CLIENT_CLASS_DIAG) {
		IPC_WARN(ics->server, "%s: denied — caller pid %ld is class %s (display status: DIAG only).", what,
		         (long)ics->client_state.pid, ipc_server_client_class_str(ics->client_state.client_class));
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	return XRT_SUCCESS;
}

static_assert(sizeof(struct ipc_system_get_status_snapshot_msg) <= IPC_BUF_SIZE,
              "system_get_status_snapshot message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_system_get_client_segments_msg) <= IPC_BUF_SIZE,
              "system_get_client_segments message exceeds IPC_BUF_SIZE");
// ADR-053 (#2006): each conversion row crosses in its own reply, which stays
// under the 1 KB DIAG limit -- that is why the rows are fetched by index.
static_assert(sizeof(struct ipc_system_get_conv_provider_row_reply) <= IPC_BUF_SIZE,
              "system_get_conv_provider_row reply exceeds the 1 KB DIAG limit");
static_assert(sizeof(struct ipc_system_get_conv_task_row_reply) <= IPC_BUF_SIZE,
              "system_get_conv_task_row reply exceeds the 1 KB DIAG limit");

xrt_result_t
ipc_handle_system_get_conv_provider_row(volatile struct ipc_client_state *ics,
                                        uint32_t index,
                                        struct xrt_status_conv_provider *out_row,
                                        struct xrt_status_generation *out_generation)
{
	memset(out_row, 0, sizeof(*out_row));
	memset(out_generation, 0, sizeof(*out_generation));
	xrt_result_t xret = require_status_diag(ics, "system_get_conv_provider_row");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return ipc_server_status_get_conv_provider(ics->server, index, out_row, out_generation);
}

xrt_result_t
ipc_handle_system_get_conv_task_row(volatile struct ipc_client_state *ics,
                                    uint32_t index,
                                    struct xrt_status_conv_task *out_row,
                                    struct xrt_status_generation *out_generation)
{
	memset(out_row, 0, sizeof(*out_row));
	memset(out_generation, 0, sizeof(*out_generation));
	xrt_result_t xret = require_status_diag(ics, "system_get_conv_task_row");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return ipc_server_status_get_conv_task(ics->server, index, out_row, out_generation);
}

xrt_result_t
ipc_handle_system_get_status_generation(volatile struct ipc_client_state *ics,
                                        struct xrt_status_generation *out_generation)
{
	memset(out_generation, 0, sizeof(*out_generation));
	xrt_result_t xret = require_status_diag(ics, "system_get_status_generation");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return ipc_server_status_get_generation(ics->server, out_generation);
}

xrt_result_t
ipc_handle_system_get_status_snapshot(volatile struct ipc_client_state *ics,
                                      uint32_t screen_index,
                                      struct xrt_status_head *out_head,
                                      struct xrt_status_screen *out_screen)
{
	memset(out_head, 0, sizeof(*out_head));
	memset(out_screen, 0, sizeof(*out_screen));
	xrt_result_t xret = require_status_diag(ics, "system_get_status_snapshot");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return ipc_server_status_get_snapshot_piece(ics->server, screen_index, out_head, out_screen);
}

xrt_result_t
ipc_handle_system_get_client_segments(volatile struct ipc_client_state *ics,
                                      uint32_t client_id,
                                      struct xrt_status_client *out_client,
                                      struct xrt_segment_metrics *out_metrics,
                                      struct xrt_status_generation *out_generation)
{
	memset(out_client, 0, sizeof(*out_client));
	memset(out_metrics, 0, sizeof(*out_metrics));
	memset(out_generation, 0, sizeof(*out_generation));
	xrt_result_t xret = require_status_diag(ics, "system_get_client_segments");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	// Any client's table, read-only — compositor_get_segment_metrics stays
	// own-session.
	return ipc_server_status_get_client(ics->server, client_id, out_client, out_metrics, out_generation);
}

/*
 * Display dashboard phase 7: `displayxr-cli dp use|reset --screen` (and the
 * dashboard through it) wrote a per-screen display-processor preference; ask
 * the re-probe worker to re-resolve now instead of at the next world event.
 * Session-free, DIAG only, and it does nothing but flag the debounced request
 * (the worker re-reads the preference stores before it resolves).
 */
xrt_result_t
ipc_handle_system_request_display_reprobe(volatile struct ipc_client_state *ics)
{
	xrt_result_t xret = require_status_diag(ics, "system_request_display_reprobe");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
#ifndef XRT_OS_ANDROID
	ipc_server_request_display_reprobe("per-screen DP preference changed");
#endif
	return XRT_SUCCESS;
}

/*
 * ADR-054 N3d (#2051): `displayxr-cli dp|input|conv use|reset|enable|disable`
 * just wrote a class's Enabled / Preferred policy — re-select now rather than
 * at the next service start. Session-free, DIAG only. The service's watch
 * thread also catches edits made without the CLI; this is the no-wait path.
 */
xrt_result_t
ipc_handle_system_request_component_reselect(volatile struct ipc_client_state *ics, uint32_t component_class)
{
	xrt_result_t xret = require_status_diag(ics, "system_request_component_reselect");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	if (s_component_reselect_provider == NULL) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
	xret = s_component_reselect_provider(component_class);
	IPC_INFO(ics->server, "system_request_component_reselect: class %u requested by pid %ld (%d).",
	         (unsigned)component_class, (long)ics->client_state.pid, (int)xret);
	return xret;
}

/*
 * Display dashboard phase 8: `displayxr-cli workspace set` (and the dashboard
 * through it) rewrote the workspace controllers' launch settings in
 * service.json; re-read and apply them now (new hotkey hook, mode) instead of
 * at the next service start. Session-free, DIAG only. A service without an
 * orchestrator (Android, sdl_test) has no provider: XRT_ERROR_NOT_IMPLEMENTED,
 * which the CLI reports as "applies on next service start".
 */
xrt_result_t
ipc_handle_system_reload_service_config(volatile struct ipc_client_state *ics)
{
	xrt_result_t xret = require_status_diag(ics, "system_reload_service_config");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	if (s_service_config_reload_provider == NULL) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
	if (!s_service_config_reload_provider()) {
		IPC_WARN(ics->server, "system_reload_service_config: the service could not apply the reload.");
		return XRT_ERROR_IPC_FAILURE;
	}
	IPC_INFO(ics->server, "system_reload_service_config: reload requested by pid %ld.",
	         (long)ics->client_state.pid);
	return XRT_SUCCESS;
}

/*
 * Display dashboard phase 8: `displayxr-cli workspace launch <id>` — spawn the
 * workspace controller now, through the same path as the launch hotkey.
 * Session-free, DIAG only. The refusals (not the active controller, disabled,
 * already running, none registered) come back in `out_status`, so the CLI can
 * say which.
 */
xrt_result_t
ipc_handle_system_workspace_launch(volatile struct ipc_client_state *ics,
                                   const struct ipc_workspace_controller_id *controller,
                                   uint32_t *out_status)
{
	*out_status = IPC_WORKSPACE_LAUNCH_UNSUPPORTED;
	xrt_result_t xret = require_status_diag(ics, "system_workspace_launch");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	if (s_workspace_launch_provider == NULL) {
		return XRT_SUCCESS;
	}
	char id[sizeof(controller->id) + 1];
	memcpy(id, controller->id, sizeof(controller->id));
	id[sizeof(controller->id)] = '\0'; // never trust the wire to terminate
	*out_status = s_workspace_launch_provider(id);
	IPC_WARN(ics->server, "system_workspace_launch('%s') by pid %ld: status %u.", id, (long)ics->client_state.pid,
	         (unsigned)*out_status);
	return XRT_SUCCESS;
}

/*
 * Display dashboard phase 8: a hotkey-capture box (the dashboard, through
 * `displayxr-cli workspace hotkey-suspend on|off`) must see the CURRENT combo
 * instead of the service's hook swallowing it. true = take the hook out
 * (config and a running controller untouched), false = put it back from the
 * current config. Session-free, DIAG only. Deliberately NOT tied to the
 * caller's connection (the caller is a one-shot CLI that exits at once):
 * resumed only by an explicit false or by the service's 60 s safety timeout,
 * which every true re-arms. The service logs the suspend / resume WARNs.
 */
xrt_result_t
ipc_handle_system_workspace_hotkey_suspend(volatile struct ipc_client_state *ics, bool suspend)
{
	xrt_result_t xret = require_status_diag(ics, "system_workspace_hotkey_suspend");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	if (s_workspace_hotkey_suspend_provider == NULL) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
	if (!s_workspace_hotkey_suspend_provider(suspend)) {
		IPC_WARN(ics->server, "system_workspace_hotkey_suspend(%s): the service could not apply it.",
		         suspend ? "true" : "false");
		return XRT_ERROR_IPC_FAILURE;
	}
	IPC_INFO(ics->server, "system_workspace_hotkey_suspend(%s) by pid %ld.", suspend ? "true" : "false",
	         (long)ics->client_state.pid);
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_system_get_properties(volatile struct ipc_client_state *_ics, struct xrt_system_properties *out_properties)
{
	struct ipc_server *s = _ics->server;

	return ipc_server_get_system_properties(s, out_properties);
}

xrt_result_t
ipc_handle_system_get_client_info(volatile struct ipc_client_state *_ics,
                                  uint32_t client_id,
                                  struct ipc_app_state *out_ias)
{
	struct ipc_server *s = _ics->server;

	return ipc_server_get_client_app_state(s, client_id, out_ias);
}

xrt_result_t
ipc_handle_system_get_client_window_metrics(volatile struct ipc_client_state *_ics,
                                            uint32_t client_id,
                                            struct xrt_window_metrics *out_metrics)
{
	IPC_TRACE_MARKER();

	struct xrt_window_metrics wm = {0};

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct ipc_server *s = _ics->server;

	// Per-client window metrics are only meaningful when the D3D11 service
	// compositor is in workspace mode and has assigned a slot to the target
	// client. Resolve client_id → xc (NULL for headless relay clients such
	// as the WebXR bridge itself) and ask the compositor.
	struct xrt_compositor *target_xc = NULL;
	xrt_result_t xret = ipc_server_get_client_xc(s, client_id, &target_xc);
	if (xret == XRT_SUCCESS && s != NULL && s->xsysc != NULL && target_xc != NULL) {
		(void)comp_d3d11_service_get_client_window_metrics(s->xsysc, target_xc, &wm);
	}

	// One-shot diagnostic per (caller_thread, target_id) so the service
	// log shows exactly which id resolved to which metrics the first time
	// each caller asks. Keyed on caller thread index to avoid spam from
	// e.g. the bridge's periodic re-polls of the same id.
	{
		static bool logged_per_thread[IPC_MAX_CLIENTS] = {false};
		int idx = _ics->server_thread_index;
		if (idx >= 0 && idx < IPC_MAX_CLIENTS && !logged_per_thread[idx]) {
			logged_per_thread[idx] = true;
			IPC_INFO(s,
			         "system_get_client_window_metrics: caller_thread=%d target_id=%u valid=%d "
			         "win_px=%ux%u win_m=%.3fx%.3f offset=(%.3f,%.3f,%.3f)",
			         idx, (unsigned)client_id, (int)wm.valid,
			         (unsigned)wm.window_pixel_width, (unsigned)wm.window_pixel_height,
			         (double)wm.window_width_m, (double)wm.window_height_m,
			         (double)wm.window_center_offset_x_m,
			         (double)wm.window_center_offset_y_m,
			         (double)wm.window_center_offset_z_m);
		}
	}
#elif defined(COMP_MULTI_SHARED_SURFACE) && defined(XRT_OS_LINUX_DESKTOP)
	// Desktop-Linux null + comp_multi service (ADR-051 D3): the rect the
	// service composites the client at in its shared surface, or a weave
	// present-owner's published window geometry. The compositor pointer is
	// only matched against the system's live client list, never dereferenced
	// unless found there (multi_compositor_status_get_client).
	struct ipc_server *s = _ics->server;
	struct xrt_compositor *target_xc = NULL;
	if (ipc_server_get_client_xc(s, client_id, &target_xc) == XRT_SUCCESS && s->xsysc != NULL &&
	    target_xc != NULL) {
		struct multi_compositor_status_client mcs;
		if (multi_compositor_status_get_client(s->xsysc, target_xc, &mcs)) {
			wm = mcs.window;
		}
	}
#else
	(void)_ics;
	(void)client_id;
#endif

	*out_metrics = wm;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_system_set_primary_client(volatile struct ipc_client_state *_ics, uint32_t client_id)
{
	struct ipc_server *s = _ics->server;

	// #962: focus is a controller policy; nobody else may move it. (No in-tree
	// caller — inherited Monado debug-GUI surface. Under a controller the
	// compositor mirror overrides this within one mainloop tick anyway.)
	xrt_result_t auth = require_workspace_controller(_ics, "system_set_primary_client");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	IPC_INFO(s, "System setting active client to %d.", client_id);

	return ipc_server_set_active_client(s, client_id);
}

xrt_result_t
ipc_handle_system_set_focused_client(volatile struct ipc_client_state *ics, uint32_t client_id)
{
	struct ipc_server *s = ics->server;

	// #962: controller-only (see system_set_primary_client).
	xrt_result_t auth = require_workspace_controller(ics, "system_set_focused_client");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	IPC_INFO(s, "System setting focused client to %u", client_id);
	return ipc_server_set_active_client(s, client_id);
}

xrt_result_t
ipc_handle_system_toggle_io_client(volatile struct ipc_client_state *_ics, uint32_t client_id)
{
	struct ipc_server *s = _ics->server;

	// #962: muting another client's inputs is a controller operation.
	xrt_result_t auth = require_workspace_controller(_ics, "system_toggle_io_client");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	IPC_INFO(s, "System toggling io for client %u.", client_id);

	return ipc_server_toggle_io_client(s, client_id);
}

xrt_result_t
ipc_handle_system_toggle_io_device(volatile struct ipc_client_state *ics, uint32_t device_id)
{
	if (device_id >= IPC_MAX_DEVICES) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// #962: this mutes a device for EVERY client — controller-only.
	xrt_result_t auth = require_workspace_controller(ics, "system_toggle_io_device");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	struct ipc_device *idev = &ics->server->idevs[device_id];

	idev->io_active = !idev->io_active;

	return XRT_SUCCESS;
}

/*!
 * ADR-052: rebuild the workspace's screen set from this server's screen
 * registry (the instance's `enumerate_displays`). @p activation: a controller
 * just (re)activated, so it starts un-opted-in to SCREENS_CHANGED.
 */
static void
workspace_refresh_screens(struct ipc_server *s, bool activation)
{
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s == NULL || s->xsysc == NULL || s->xinst == NULL || !comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		return;
	}
	struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
	if (list == NULL) {
		return;
	}
	if (xrt_instance_enumerate_displays(s->xinst, list) == XRT_SUCCESS) {
		comp_d3d11_service_workspace_update_screens(s->xsysc, list, activation);
	}
	free(list);
#else
	(void)s;
	(void)activation;
#endif
}

xrt_result_t
ipc_handle_workspace_activate(volatile struct ipc_client_state *_ics)
{
	struct ipc_server *s = _ics->server;

	// PID-match auth. In service-managed mode the orchestrator spawned a
	// known workspace controller; only that PID may activate workspace
	// mode. In manual mode (no orchestrator-spawned process, e.g. dev
	// running displayxr-service --workspace and launching the workspace controller
	// by hand) the provider returns 0 → first-claim wins.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;

	// #960: fail closed on the verified class — this replaces the old
	// "no orchestrator -> first-claim wins" rule. A manually-launched shell is a
	// registered controller binary and verifies at connect; a worktree shell
	// needs DXR_ALLOW_UNVERIFIED_CONTROLLER=1 on the service.
	if (_ics->client_state.client_class != XRT_CLIENT_CLASS_CONTROLLER) {
		IPC_WARN(s,
		         "workspace_activate: denied — caller pid %lu is class %s, not a verified CONTROLLER (#960).",
		         caller_pid, ipc_server_client_class_str(_ics->client_state.client_class));
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	if (expected_pid != 0 && caller_pid != expected_pid) {
		IPC_WARN(s,
		         "workspace_activate: PID mismatch (caller=%lu, expected=%lu) — denied",
		         caller_pid, expected_pid);
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	// ADR-052: the workspace's screens as of this activation.
	workspace_refresh_screens(s, true);

	if (s->workspace_mode) {
		IPC_INFO(s, "Workspace: already in workspace mode — ensuring window for relaunch");
		// Re-ensure the workspace window even when already in workspace mode.
		// If the previous session was dismissed (ESC), ensure_workspace_window
		// tears down the stale resources and creates a fresh window.
		if (s->xsysc != NULL) {
#ifdef XRT_OS_WINDOWS
			comp_d3d11_service_ensure_workspace_window(s->xsysc);
#endif
#if defined(COMP_MULTI_SHARED_SURFACE)
			// A service started in workspace mode lands here on the first
			// activate: the shared surface must still learn a controller is up.
			comp_multi_system_set_workspace_active(s->xsysc, true);
#endif
#ifdef XRT_OS_ANDROID
			s->workspace_controller_pid = caller_pid;
			s->workspace_controller_uid = ipc_server_derive_peer_uid(_ics->imc.ipc_handle);
			ipc_server_android_notify_overlay(true, s->workspace_controller_uid);
#endif
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
			// Force-reset to 3D on EVERY activate, including this
			// already-in-workspace-mode path. The service is normally
			// started with --shell which sets s->workspace_mode=true
			// from boot, so every shell's activate call lands here
			// (not the "not yet in workspace mode" branch below). If
			// we don't force_3d here too, the shell inherits whatever
			// state the previous session / DP defaults left behind.
			(void)comp_d3d11_service_force_display_3d(s->xsysc);
#endif
		}
		return XRT_SUCCESS;
	}

	IPC_INFO(s, "Workspace: activating workspace mode via IPC (controller PID %lu)",
	         caller_pid);

	s->workspace_mode = true;
	s->workspace_controller_pid = caller_pid;
	if (s->xsysc != NULL) {
		s->xsysc->info.workspace_mode = true;

#ifdef XRT_OS_WINDOWS
		// Eagerly create the workspace window so Ctrl+O works even with no apps.
		comp_d3d11_service_ensure_workspace_window(s->xsysc);
#endif

#ifdef COMP_MULTI_SHARED_SURFACE
		// #61: keep the shared spatial surface rendering (empty backdrop + DXR
		// splash + launcher band) while the controller is connected, even with no
		// content app — wakes the render thread (the shared-surface analogue of
		// eagerly creating the workspace window above). On Android this is the
		// workspace OVERLAY MODE (#1006): the render thread switches every
		// main-service client into the controller's surface through one DP.
		comp_multi_system_set_workspace_active(s->xsysc, true);
#endif
#ifdef XRT_OS_ANDROID
		s->workspace_controller_uid = ipc_server_derive_peer_uid(_ics->imc.ipc_handle);
		ipc_server_android_notify_overlay(true, s->workspace_controller_uid);
#endif

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		// Force-reset to 3D (mode 1) on every workspace activate (#234).
		// Use the direct DP-force helper instead of routing through the
		// acked-flip state machine: the state machine's no-op guard skips
		// when active_rendering_mode_index already says mode 1, but the
		// runtime's view can disagree with the actual hardware (zero-init
		// at service start leaves sys->hardware_display_3d=false; external
		// SR Dashboard toggles aren't tracked by the runtime). Force-3D
		// unconditionally guarantees "shell always opens in 3D" regardless
		// of what the previous session, or external state, left behind.
		(void)comp_d3d11_service_force_display_3d(s->xsysc);
#endif
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_deactivate(volatile struct ipc_client_state *_ics)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_deactivate");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

	if (!s->workspace_mode) {
		IPC_INFO(s, "Workspace: already deactivated — ignoring");
		return XRT_SUCCESS;
	}

	IPC_INFO(s, "Workspace: deactivating workspace mode via IPC");

	s->workspace_mode = false;
	s->workspace_controller_pid = 0;
	if (s->xsysc != NULL) {
		s->xsysc->info.workspace_mode = false;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		comp_d3d11_service_deactivate_workspace(s->xsysc);
#endif
#ifdef COMP_MULTI_SHARED_SURFACE
		// #61: let the shared-surface render thread idle again (no controller),
		// and drop the controller's cursor / overlays / focus.
		comp_multi_system_set_workspace_active(s->xsysc, false);
		comp_multi_workspace_reset_controller_state();
		ipc_server_input_queue_set_input_grab(false);
		ipc_server_input_queue_set_pointer_capture(false);
		ipc_server_input_queue_clear_frame_tick();
		ipc_server_input_queue_set_reserved_keys(NULL);
#endif
	}
#ifdef XRT_OS_ANDROID
	s->workspace_controller_uid = -1;
	ipc_server_android_notify_overlay(false, -1);
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_request_display_mode(volatile struct ipc_client_state *_ics, uint32_t mode_index)
{
	struct ipc_server *s = _ics->server;

	// PID-match auth: only the registered workspace controller can drive a
	// mode flip via this RPC. The shell typically owns this; bridge-relay
	// uses a different (legacy) path.
	unsigned long expected_pid = s->workspace_controller_pid;
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid == 0 || caller_pid != expected_pid) {
		IPC_WARN(s,
		         "workspace_request_display_mode: PID mismatch (caller=%lu, controller=%lu) — denied",
		         caller_pid, expected_pid);
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (!comp_d3d11_service_workspace_request_mode_flip(s->xsysc, mode_index)) {
		// No multi_comp (workspace not active / non-d3d11 backend) —
		// caller falls back to legacy device-property path on the client.
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// #967 D-5: the shared display processor's hardware 2D/3D, from the mode's
	// own hardware flag (the same mode table the clients enumerate).
	{
		struct xrt_device *head = s->xsysd != NULL ? s->xsysd->static_roles.head : NULL;
		if (head == NULL || mode_index >= head->rendering_mode_count) {
			return XRT_ERROR_NOT_IMPLEMENTED;
		}
		if (!comp_multi_system_request_workspace_display_mode(
		        s->xsysc, head->rendering_modes[mode_index].hardware_display_3d)) {
			return XRT_ERROR_NOT_IMPLEMENTED;
		}
	}
#else
	(void)mode_index;
	return XRT_ERROR_NOT_IMPLEMENTED;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_set_view_rig(volatile struct ipc_client_state *_ics, const struct ipc_view_rig_info *rig)
{
	struct ipc_server *s = _ics->server;

	// PID-match auth: only the registered workspace controller may impose a
	// rig on the workspace's app clients (mirrors workspace_request_display_mode).
	unsigned long expected_pid = s->workspace_controller_pid;
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid == 0 || caller_pid != expected_pid) {
		IPC_WARN(s, "workspace_set_view_rig: PID mismatch (caller=%lu, controller=%lu) — denied", caller_pid,
		         expected_pid);
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct xrt_view_rig xr = {0};
	xr.type = (rig->rig_type == IPC_VIEW_RIG_CAMERA)
	              ? XRT_VIEW_RIG_CAMERA
	              : (rig->rig_type == IPC_VIEW_RIG_DISPLAY ? XRT_VIEW_RIG_DISPLAY : XRT_VIEW_RIG_NONE);
	xr.pose = rig->pose;
	xr.virtual_display_height = rig->virtual_display_height;
	xr.perspective_factor = rig->perspective_factor;
	xr.inv_convergence_distance = rig->inv_convergence_distance;
	xr.half_tan_vfov = rig->half_tan_vfov;
	xr.ipd_factor = rig->ipd_factor;
	xr.parallax_factor = rig->parallax_factor;
	if (!comp_d3d11_service_set_workspace_view_rig(s->xsysc, &xr)) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
#else
	(void)rig;
	return XRT_ERROR_NOT_IMPLEMENTED;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_get_state(volatile struct ipc_client_state *_ics, bool *out_active)
{
	struct ipc_server *s = _ics->server;
	*out_active = s->workspace_mode;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_set_input_grab(volatile struct ipc_client_state *_ics, bool grab)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_input_grab");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	IPC_INFO(s, "Workspace: set_input_grab %s", grab ? "true" : "false");
	comp_d3d11_service_set_input_grab(s->xsysc, grab);
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// #61: the launcher band grabs all input. Flag the AppKit router so every
	// event goes to the controller queue only (no content forwarding) until the
	// band closes and the shell releases the grab.
	(void)s;
	ipc_server_input_queue_set_input_grab(grab);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)grab;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_cursor_depth(volatile struct ipc_client_state *_ics,
                                      float hit_z_m,
                                      uint32_t over_window,
                                      float dim_factor)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_cursor_depth");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Per-frame; never log here (would flood the service log).
	comp_d3d11_service_workspace_set_cursor_depth(s->xsysc, hit_z_m, over_window != 0, dim_factor);
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	(void)s;
	(void)dim_factor; // v1 cursor is flat; dim not yet applied.
	comp_multi_workspace_set_cursor_depth(hit_z_m, over_window != 0);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)hit_z_m;
	(void)over_window;
	(void)dim_factor;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

// #304 id-unification: workspace clients are addressed by the unified
// "1000 + slot" id everywhere (enumerate / get_focused / events all use it).
// Handlers whose bodies look a client up by the canonical IPC id call this
// first to translate a 1000+slot id back to the canonical id. Pass-through
// for ids that are already canonical (< 1000) or that don't resolve to a
// live OpenXR slot (e.g. capture clients, which have no canonical id — those
// handlers carry their own >= 1000 slot branch).
static uint32_t
ipc_workspace_normalize_client_id(struct ipc_server *s, uint32_t client_id)
{
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (client_id >= 1000u && s != NULL && s->xsysc != NULL) {
		int slot = (int)(client_id - 1000u);
		os_mutex_lock(&s->global_state.lock);
		uint32_t canon = 0;
		for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
			volatile struct ipc_client_state *ics = &s->threads[i].ics;
			if (ics->server_thread_index < 0 || ics->xc == NULL) {
				continue;
			}
			if (comp_d3d11_service_workspace_find_slot_by_xc(
			        s->xsysc, (struct xrt_compositor *)ics->xc) == slot) {
				canon = ics->client_state.id;
				break;
			}
		}
		os_mutex_unlock(&s->global_state.lock);
		if (canon != 0) {
			return canon;
		}
	}
#endif
	return client_id;
}

xrt_result_t
ipc_handle_workspace_set_window_pose(volatile struct ipc_client_state *_ics,
                                  uint32_t client_id,
                                  const struct xrt_pose *pose,
                                  float width_m,
                                  float height_m)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_window_pose");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	IPC_INFO(s, "Workspace: set_window_pose client_id=%u pos=(%.3f,%.3f,%.3f) size=%.3fx%.3f",
	         client_id, pose->position.x, pose->position.y, pose->position.z,
	         width_m, height_m);

	// id >= 1000 is the slot-addressing form (slot = id - 1000). The setter
	// is type-agnostic — it poses mc->clients[slot] regardless of client
	// type — so this serves both capture clients (whose canonical id IS
	// 1000+slot) and OpenXR clients addressed by slot (e.g. the
	// CLIENT_NEEDS_POSE event carries 1000+slot). Canonical OpenXR ids
	// (< 1000) take the find-by-id path below.
	if (client_id >= 1000) {
		int slot = (int)(client_id - 1000);
		bool ok = comp_d3d11_service_set_capture_client_window_pose(
		    s->xsysc, slot, pose, width_m, height_m);
		return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
	}

	// #957: resolve id -> xc under the lock, call the compositor out-of-lock.
	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id);
	if (target_xc == NULL) {
		IPC_WARN(s, "Workspace: set_window_pose - client %u not found", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	bool ok = comp_d3d11_service_set_client_window_pose(s->xsysc, target_xc, pose, width_m, height_m);

	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// Tier-2 (#59): reposition + resize the client's runtime-owned NSWindow into a
	// display sub-rect so multiple apps tile instead of stacking full-screen. The
	// shell's grid/drag/resize layout primitives all funnel here through the same
	// xrSetWorkspaceClientWindowPoseDXR path the Windows monolith uses.
	IPC_INFO(s, "Workspace: set_window_pose client_id=%u pos=(%.3f,%.3f,%.3f) size=%.3fx%.3f (macOS)",
	         client_id, pose->position.x, pose->position.y, pose->position.z, width_m, height_m);
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	bool ok = comp_multi_workspace_set_client_window_pose(target_xc, pose, width_m, height_m);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#else
	(void)s;
	(void)client_id;
	(void)pose;
	(void)width_m;
	(void)height_m;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_window_visibility(volatile struct ipc_client_state *_ics,
                                 uint32_t client_id,
                                 bool visible)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_window_visibility");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	client_id = ipc_workspace_normalize_client_id(s, client_id); // #304: accept 1000+slot

	IPC_INFO(s, "Workspace: set_visibility client_id=%u visible=%d", client_id, visible);

	// Pure capture clients stay slot-addressed after normalize (they have no
	// canonical id) — route them straight to the slot setter, mirroring
	// set_window_pose's 1000+slot branch.
	if (client_id >= 1000u) {
		int slot = (int)(client_id - 1000u);
		bool capture_ok = comp_d3d11_service_set_capture_client_visibility(s->xsysc, slot, visible);
		return capture_ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id); // #957
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool ok = comp_d3d11_service_set_client_visibility(s->xsysc, target_xc, visible);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS OOP: record the minimized/hidden state in the workspace registry. The
	// per-session render path (render_per_session_clients_locked) reads it and
	// renders a black desktop canvas + overlays for a hidden client instead of
	// skipping it, so the taskbar stays visible while minimized (#61).
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	comp_multi_workspace_set_window_visibility(target_xc, visible);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)client_id;
	(void)visible;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_get_window_pose(volatile struct ipc_client_state *_ics,
                                  uint32_t client_id,
                                  struct xrt_pose *out_pose,
                                  float *out_width_m,
                                  float *out_height_m)
{
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Capture clients use IDs >= 1000
	if (client_id >= 1000) {
		int slot = (int)(client_id - 1000);
		bool ok = comp_d3d11_service_get_capture_client_window_pose(
		    s->xsysc, slot, out_pose, out_width_m, out_height_m);
		return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id); // #957
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	bool ok = comp_d3d11_service_get_client_window_pose(s->xsysc, target_xc, out_pose, out_width_m, out_height_m);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS OOP single-app model: the client fills the display, so its window
	// IS the display. Return the display dims (consistent with where the chrome
	// composite, session_render_chrome_overlay, places chrome) + an identity
	// pose. This unblocks the shell's per-client chrome sizing (#61); true
	// per-client window placement is Tier-2 (#59).
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	bool ok = comp_multi_workspace_get_client_window_dims(target_xc, out_pose, out_width_m, out_height_m);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#else
	(void)s;
	(void)client_id;
	(void)out_pose;
	(void)out_width_m;
	(void)out_height_m;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_add_capture_client(volatile struct ipc_client_state *_ics,
                                     uint64_t hwnd,
                                     uint32_t *out_client_id)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_add_capture_client");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	IPC_INFO(s, "Workspace: add_capture_client hwnd=0x%llx", (unsigned long long)hwnd);

	int slot = comp_d3d11_service_add_capture_client(s->xsysc, hwnd, NULL);
	if (slot < 0) {
		IPC_WARN(s, "Workspace: add_capture_client failed for hwnd=0x%llx",
		         (unsigned long long)hwnd);
		return XRT_ERROR_IPC_FAILURE;
	}

	// Capture client IDs use offset 1000+ to distinguish from IPC client IDs
	*out_client_id = 1000 + (uint32_t)slot;
	IPC_INFO(s, "Workspace: capture client added — slot=%d client_id=%u", slot, *out_client_id);

	return XRT_SUCCESS;
#else
	(void)s;
	(void)hwnd;
	(void)out_client_id;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_remove_capture_client(volatile struct ipc_client_state *_ics,
                                        uint32_t client_id)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_remove_capture_client");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	if (client_id < 1000) {
		IPC_WARN(s, "Workspace: remove_capture_client — invalid client_id %u (not a capture client)",
		         client_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	int slot = (int)(client_id - 1000);
	IPC_INFO(s, "Workspace: remove_capture_client client_id=%u slot=%d", client_id, slot);

	bool ok = comp_d3d11_service_remove_capture_client(s->xsysc, slot);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#else
	(void)s;
	(void)client_id;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_focused_client(volatile struct ipc_client_state *_ics, uint32_t client_id)
{
	struct ipc_server *s = _ics->server;

	// Focus is policy controlled by the workspace; only the controller may set it.
	xrt_result_t auth = require_workspace_controller(_ics, "workspace_set_focused_client");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	// #962: the compositor's focused slot is the ONE focus authority. This
	// handler writes ONLY the compositor; the IPC layer's active_client_index
	// (session VISIBLE/FOCUSED events, input gating) is mirrored from it by the
	// mainloop within one tick. Writing both here (the pre-#962 shape) raced
	// the async WS_CMD_SET_FOCUS drain and could flap the session state.

	// XR_NULL_WORKSPACE_CLIENT_ID (0) clears focus.
	if (client_id == 0) {
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		if (s->xsysc != NULL) {
			comp_d3d11_service_set_focused_slot(s->xsysc, -1);
		}
#elif defined(COMP_MULTI_SHARED_SURFACE)
		// #59 Task 10: clear the focus tint (no client tinted).
		comp_multi_workspace_set_focused_client(NULL);
#else
		os_mutex_lock(&s->global_state.lock);
		s->global_state.active_client_index = -1;
		s->global_state.last_active_client_index = -1;
		os_mutex_unlock(&s->global_state.lock);
#endif
		return XRT_SUCCESS;
	}

	// The workspace controller may pass EITHER form of client id:
	//   - the canonical IPC client id (xrEnumerateWorkspaceClientsDXR form,
	//     always < 1000 for OpenXR clients), or
	//   - the legacy "1000 + slot" form that POINTER / POINTER_MOTION /
	//     HOVER / FOCUS_CHANGED events report as hit_client_id.
	// Click-to-focus (LMB/RMB), TAB cycle, and the FULLSCREEN_TOGGLED event
	// all hand the controller the pointer hit id (1000 + slot), so accept
	// that form here. We can't route it through ipc_server_set_active_client
	// (which looks up by canonical id and would fail for 1000+slot); instead
	// map it straight to the compositor slot for the glow + key forwarding,
	// and resolve the slot's occupying IPC client to keep the active-client
	// index — which drives session-focus events — in sync. Capture clients
	// have no IPC session, so focused_slot alone is the whole story.
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (client_id >= 1000u) {
		comp_d3d11_service_set_focused_slot(s->xsysc, (int)(client_id - 1000u));
		return XRT_SUCCESS;
	}
	// Canonical id: resolve the client's compositor pointer under the lock,
	// then map it to a slot OUT of the lock (#957 shape — find_slot_by_xc takes
	// render_mutex and matches by pointer identity, never dereferencing).
	struct xrt_compositor *xc = find_client_xc_by_id(s, client_id);
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	int mc_slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, xc);
	comp_d3d11_service_set_focused_slot(s->xsysc, mc_slot);
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// #59 Task 10: the compositor's focus-tint gate is the authority on macOS.
	// The macOS shell passes canonical client ids (no 1000+slot form).
	struct xrt_compositor *xc = multi_workspace_find_client_xc(s, client_id);
	if (xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	comp_multi_workspace_set_focused_client(xc);
	return XRT_SUCCESS;
#else
	// No compositor focus authority on this platform: the IPC layer is it.
	return ipc_server_set_active_client(s, client_id);
#endif
}

xrt_result_t
ipc_handle_workspace_get_focused_client(volatile struct ipc_client_state *_ics, uint32_t *out_client_id)
{
	struct ipc_server *s = _ics->server;

	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	if (out_client_id == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	*out_client_id = 0;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// The compositor's focused_slot is the workspace focus source of truth —
	// BOTH set_focused id forms update it (incl. capture clients, which have
	// no IPC session and never touch active_client_index), as do the clear
	// path, click-to-focus, and visibility-hide of the focused slot. Deriving
	// the answer from active_client_index instead broke the set→get roundtrip
	// for capture clients (set updated focused_slot only; the index stayed
	// stale). Return the unified 1000+slot form (matches enumerate + events).
	if (s->xsysc != NULL) {
		int slot = comp_d3d11_service_get_focused_slot(s->xsysc);
		*out_client_id = (slot >= 0) ? (1000u + (uint32_t)slot) : 0;
		return XRT_SUCCESS;
	}
#endif

	os_mutex_lock(&s->global_state.lock);
	int idx = s->global_state.active_client_index;
	if (idx >= 0 && idx < IPC_MAX_CLIENTS) {
		volatile struct ipc_client_state *ics = &s->threads[idx].ics;
		*out_client_id = ics->client_state.id;
	}
	os_mutex_unlock(&s->global_state.lock);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_set_client_frame_rate_cap(volatile struct ipc_client_state *_ics,
                                               uint32_t client_id,
                                               float max_fps)
{
	struct ipc_server *s = _ics->server;

	// Policy is the workspace controller's; only it may cap clients.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	if (client_id == 0 || max_fps < 0.0f) {
		return XRT_ERROR_IPC_FAILURE;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	os_mutex_lock(&s->global_state.lock);

	// Accept both client-id forms (see ipc_handle_workspace_set_focused_client):
	// the canonical IPC id (< 1000) from xrEnumerateWorkspaceClientsDXR, and the
	// "1000 + slot" form the controller carries from POINTER / FOCUS_CHANGED
	// events. The shell's focus-policy caps the previously/newly focused client
	// using whatever id form it last saw, so both must resolve to the same xc.
	volatile struct ipc_client_state *target_ics = NULL;
	if (client_id >= 1000u) {
		int slot = (int)(client_id - 1000u);
		for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
			volatile struct ipc_client_state *ics = &s->threads[i].ics;
			if (ics->server_thread_index < 0 || ics->xc == NULL) {
				continue;
			}
			if (comp_d3d11_service_workspace_find_slot_by_xc(
			        s->xsysc, (struct xrt_compositor *)ics->xc) == slot) {
				target_ics = ics;
				break;
			}
		}
	} else {
		for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
			volatile struct ipc_client_state *ics = &s->threads[i].ics;
			if (ics->client_state.id == client_id && ics->server_thread_index >= 0) {
				target_ics = ics;
				break;
			}
		}
	}

	if (target_ics == NULL || target_ics->xc == NULL) {
		os_mutex_unlock(&s->global_state.lock);
		return XRT_ERROR_IPC_FAILURE;
	}

	bool ok = comp_d3d11_service_set_client_frame_rate_cap(
	    s->xsysc, (struct xrt_compositor *)target_ics->xc, max_fps);

	os_mutex_unlock(&s->global_state.lock);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#else
	(void)s;
	(void)client_id;
	(void)max_fps;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_enumerate_input_events(volatile struct ipc_client_state *_ics,
                                            uint32_t capacity,
                                            struct ipc_workspace_input_event_batch *out_batch)
{
	struct ipc_server *s = _ics->server;

	unsigned long expected_pid = effective_workspace_controller_pid(s);
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
#ifndef COMP_MULTI_SHARED_SURFACE
	// Single shared queue (Windows/Android): the activate-registered controller
	// pid gates the drain so a content app can't steal the controller's input.
	// The shared surface (macOS #61, desktop Linux) has per-client queues, so it
	// keys by caller below instead.
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}
#endif

	if (out_batch == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	out_batch->count = 0;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	bool ok = comp_d3d11_service_workspace_drain_input_events(s->xsysc, capacity, out_batch);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS null+comp_multi service (#48/#61): the AppKit router hit-tests each
	// NSEvent and pushes it onto a per-target queue. Each client drains only its
	// own: the workspace controller drains the controller queue (NULL key); a
	// content app drains the queue keyed by its own per-session compositor. With
	// no controller registered (bare XRT_FORCE_MODE=ipc app, no shell) the router
	// can't hit-test/focus anything, so all events land on the controller queue —
	// drain that for everyone, preserving the original single-queue behavior.
	void *key;
	if (expected_pid == 0) {
		key = IPC_INPUT_TARGET_CONTROLLER;
	} else if (caller_pid == expected_pid) {
		key = IPC_INPUT_TARGET_CONTROLLER; // controller drains the workspace queue
	} else {
		key = (void *)_ics->xc; // content app drains its own routed queue
	}
	ipc_server_input_queue_drain(key, capacity, out_batch);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)capacity;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

// XR_DXR_workspace_client_input: a CONTENT app drains the input the workspace
// routed to it. Only the shared-surface service (desktop Linux, macOS; the
// arm also compiles on Android, where nothing feeds the queues) has per-client
// queues. Every other build (the Windows D3D11 service, which posts window
// messages into the app's own hidden HWND instead) answers zero events and
// touches nothing.
xrt_result_t
ipc_handle_workspace_client_enumerate_input_events(volatile struct ipc_client_state *_ics,
                                                   uint32_t capacity,
                                                   struct ipc_workspace_input_event_batch *out_batch)
{
	if (out_batch == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	out_batch->count = 0;

#if defined(COMP_MULTI_SHARED_SURFACE) && !defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct ipc_server *s = _ics->server;
	const unsigned long controller_pid = effective_workspace_controller_pid(s);
	const unsigned long caller_pid = (unsigned long)_ics->client_state.pid;

	// No workspace: the app's own window gets input natively — never
	// duplicate it (and never steal the controller queue a lone forced-IPC
	// app drains through XR_DXR_spatial_workspace). The controller itself
	// drains its stream through xrEnumerateWorkspaceInputEventsDXR.
	if (controller_pid == 0 || caller_pid == controller_pid || _ics->xc == NULL || capacity == 0) {
		return XRT_SUCCESS;
	}
	ipc_server_input_queue_drain((void *)_ics->xc, capacity, out_batch);
	return XRT_SUCCESS;
#else
	(void)_ics;
	(void)capacity;
	return XRT_SUCCESS;
#endif
}

xrt_result_t
ipc_handle_workspace_pointer_capture_set(volatile struct ipc_client_state *_ics, bool enabled, uint32_t button)
{
	struct ipc_server *s = _ics->server;

	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	bool ok = comp_d3d11_service_workspace_pointer_capture_set(s->xsysc, enabled, button);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS has no OS-level pointer capture to toggle: the appkit pump already
	// publishes POINTER_MOTION every cycle from a global CGEventGetLocation poll
	// (carrying the pressed-button mask), so a gesture's motion flows whether or
	// not the cursor is over the window. But we DO record the capture state (#61
	// input routing): while a controller drag/resize/rotate gesture holds capture,
	// the router must send all pointer/scroll/motion to the controller only — even
	// when the cursor passes over a content window — so the gesture isn't stolen
	// by content forwarding. The shell enables capture at gesture start and
	// disables it at gesture end.
	(void)s;
	(void)button;
	ipc_server_input_queue_set_pointer_capture(enabled);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)enabled;
	(void)button;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_request_client_exit(volatile struct ipc_client_state *_ics, uint32_t client_id)
{
	struct ipc_server *s = _ics->server;

	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Capture-client ids resolve directly via the convention slot = id-1000.
	if (client_id >= 1000) {
		return comp_d3d11_service_workspace_request_exit_by_slot(s->xsysc,
		                                                         (int)(client_id - 1000));
	}

	// OpenXR client: find the IPC thread by client_id, take its xrt_compositor,
	// and ask the multi-compositor for the matching slot.
	// #957: resolve id -> xc under the lock; find_slot_by_xc (render_mutex) runs out-of-lock.
	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, target_xc);
	if (slot < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_d3d11_service_workspace_request_exit_by_slot(s->xsysc, slot);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS OOP (#59): resolve the canonical client id to its per-session
	// compositor and push an exit request — the chrome close (X) button / DELETE
	// key path. The window-close global never fires in this route (the service
	// pump doesn't track NSWindows), so this is the app-quit mechanism.
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_multi_workspace_request_client_exit(target_xc) ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#else
	(void)s;
	(void)client_id;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_request_client_fullscreen(volatile struct ipc_client_state *_ics,
                                               uint32_t client_id,
                                               bool fullscreen)
{
	struct ipc_server *s = _ics->server;

	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	if (client_id >= 1000) {
		return comp_d3d11_service_workspace_request_fullscreen_by_slot(
		    s->xsysc, (int)(client_id - 1000), fullscreen);
	}

	// #957: resolve id -> xc under the lock; find_slot_by_xc (render_mutex) runs out-of-lock.
	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, target_xc);
	if (slot < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_d3d11_service_workspace_request_fullscreen_by_slot(s->xsysc, slot, fullscreen);
#else
	(void)s;
	(void)client_id;
	(void)fullscreen;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_enumerate_clients(volatile struct ipc_client_state *_ics, struct ipc_client_list *list)
{
	struct ipc_server *s = _ics->server;

	xrt_result_t auth = require_workspace_controller(_ics, "workspace_enumerate_clients");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	if (list == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Workspace-scoped enumerate is identical in shape to the existing
	// system enumerate — both walk the IPC thread table — but the auth
	// model differs: only the registered workspace controller may see
	// the full client list.
	// #960/#963 follow-up (monkey-test F3): only WINDOW-BEARING classes are
	// workspace clients — APP and PRESENT_OWNER. CONTROLLER (the caller's own
	// session), RELAY (the WebXR bridge's headless session) and DIAG (the
	// bridge's introspection connection, displayxr-cli) have no window; the old
	// code skipped only slot-less *compositor* clients and let the xc==NULL
	// ones fall through as canonical ids, so the shell listed — and could
	// focus — the bridge as two windows.
	//
	// #957 shape: snapshot (id, xc) under global_state.lock, resolve slots
	// OUT of it (find_slot_by_xc takes render_mutex; pointer identity only).
	struct
	{
		uint32_t id;
		struct xrt_compositor *xc;
	} cand[IPC_MAX_CLIENTS];
	uint32_t n_cand = 0;
	os_mutex_lock(&s->global_state.lock);
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->server_thread_index < 0) {
			continue;
		}
		uint32_t cls = ics->client_state.client_class;
		if (cls != XRT_CLIENT_CLASS_APP && cls != XRT_CLIENT_CLASS_PRESENT_OWNER) {
			continue;
		}
		// #964 Phase A: the shell composes ONLY what was launched under it.
		// A client that did not come up inside a workspace session (no
		// DISPLAYXR_WORKSPACE_SESSION=1) is somebody else's app: it keeps its
		// own window and reaches the panel through the foreground override,
		// so the controller must never see it, place it or compose it.
		// Invisible to enumerate == never `placed` == never composed.
		if (!ics->client_state.info.workspace_session) {
			continue;
		}
		cand[n_cand].id = ics->client_state.id;
		cand[n_cand].xc = (struct xrt_compositor *)ics->xc;
		n_cand++;
	}
	os_mutex_unlock(&s->global_state.lock);

	uint32_t count = 0;
	for (uint32_t i = 0; i < n_cand; i++) {
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		// #304 id-unification: return the unified 1000+slot workspace id so
		// it matches what the events report and what set_*/chrome accept.
		// Clients not yet bound to a compositor slot are skipped — they
		// reappear once slotted; they can't be posed/chromed/focused before.
		if (s->xsysc != NULL) {
			if (cand[i].xc == NULL) {
				continue;
			}
			int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, cand[i].xc);
			if (slot < 0) {
				continue;
			}
			list->ids[count++] = 1000u + (uint32_t)slot;
			continue;
		}
#endif
		list->ids[count++] = cand[i].id;
	}
	list->id_count = count;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_get_client_info(volatile struct ipc_client_state *_ics,
                                     uint32_t client_id,
                                     struct ipc_app_state *out_state)
{
	struct ipc_server *s = _ics->server;

	xrt_result_t auth = require_workspace_controller(_ics, "workspace_get_client_info");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	if (out_state == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	client_id = ipc_workspace_normalize_client_id(s, client_id); // #304: accept 1000+slot

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Pure capture clients stay slot-addressed after normalize (no IPC
	// client_state to read). Enumerate hands out these 1000+slot ids, so the
	// controller must be able to introspect them — fill from the compositor
	// slot instead (captured window title, owning pid, workspace
	// minimize/focus state).
	if (client_id >= 1000u && s->xsysc != NULL) {
		int slot = (int)(client_id - 1000u);
		char cap_name[XRT_MAX_APPLICATION_NAME_SIZE] = {0};
		uint32_t cap_pid = 0;
		bool ws_visible = false, ws_focused = false;
		if (!comp_d3d11_service_get_capture_client_info(s->xsysc, slot, cap_name,
		                                                sizeof(cap_name), &cap_pid,
		                                                &ws_visible, &ws_focused)) {
			return XRT_ERROR_IPC_FAILURE;
		}
		memset(out_state, 0, sizeof(*out_state));
		out_state->id = client_id;
		out_state->pid = (pid_t)cap_pid;
		out_state->session_active = true;
		out_state->session_visible = ws_visible;
		out_state->session_focused = ws_focused;
		snprintf(out_state->info.application_name, sizeof(out_state->info.application_name),
		         "%s", cap_name);
		return XRT_SUCCESS;
	}
#endif

	xrt_result_t xret = ipc_server_get_client_app_state(s, client_id, out_state);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	// #964 Phase A: same scope as enumerate — a client that did not come up
	// inside a workspace session is not a workspace client, so it must not be
	// introspectable either (the controller could otherwise still address one
	// by a guessed / stale id). Same error as "no such client": to the
	// controller it simply is not there.
	if (!out_state->info.workspace_session) {
		memset(out_state, 0, sizeof(*out_state));
		return XRT_ERROR_IPC_FAILURE;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Override session_visible / session_focused with the WORKSPACE state
	// (the compositor's minimized flag + focused_slot). The IPC session
	// flags describe xrSession lifecycle, not workspace minimize/focus —
	// the controller's auto-focus must skip minimized windows, which the
	// session flags do not capture. Resolve client_id → xc → slot state.
	if (s->xsysc != NULL) {
		struct xrt_compositor *target_xc = NULL;
		if (ipc_server_get_client_xc(s, client_id, &target_xc) == XRT_SUCCESS &&
		    target_xc != NULL) {
			bool ws_visible = false, ws_focused = false;
			if (comp_d3d11_service_workspace_get_client_state(
			        s->xsysc, target_xc, &ws_visible, &ws_focused)) {
				out_state->session_visible = ws_visible;
				out_state->session_focused = ws_focused;
			}
		}
	}
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS shared surface: like the D3D11 path above, report session_visible
	// from the WORKSPACE minimize state, not the xrSession lifecycle flag. A
	// freshly-connected OOP client sits in a non-VISIBLE session state until the
	// compositor promotes it, so its raw session_visible is false even while it
	// renders on the shared surface. That made the controller's focus
	// eligibility (isVisible) reject it, so TAB / cold-start auto-focus never
	// seeded — the user had to click a window first (the click path bypasses the
	// visibility gate). Report visible = !hidden so a connected, non-minimized
	// window is focusable; a minimized one (set_window_visibility) still reports
	// false and TAB skips it. (#59/#61)
	{
		struct xrt_compositor *target_xc = NULL;
		if (ipc_server_get_client_xc(s, client_id, &target_xc) == XRT_SUCCESS &&
		    target_xc != NULL) {
			out_state->session_visible = !comp_multi_workspace_is_window_hidden(target_xc);
		}
	}
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_workspace_capture_frame(volatile struct ipc_client_state *_ics,
                                const struct ipc_capture_request *request,
                                struct ipc_capture_result *out_capture_result)
{
	struct ipc_server *s = _ics->server;

	if (out_capture_result == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	memset((void *)out_capture_result, 0, sizeof(*out_capture_result));

	// #960 / ADR-035 D2: the atlas capture reads the WHOLE composited atlas under
	// render_mutex. CONTROLLER and DIAG may always capture; an APP may capture only
	// its own content — which, until per-slot capture exists, means only outside
	// workspace mode (its standalone atlas IS its own content). Under a workspace
	// an app capture would read every other client's pixels — denied.
	{
		uint32_t cls = _ics->client_state.client_class;
		bool privileged = cls == XRT_CLIENT_CLASS_CONTROLLER || cls == XRT_CLIENT_CLASS_DIAG;
		if (!privileged && s->workspace_mode) {
			IPC_WARN(s,
			         "workspace_capture_frame: denied — pid %ld (class %s) may not capture the workspace "
			         "atlas; only CONTROLLER/DIAG may (#960).",
			         _ics->peer_pid, ipc_server_client_class_str(cls));
			return XRT_ERROR_NOT_AUTHORIZED;
		}
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || request == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	IPC_INFO(s, "Workspace: capture_frame prefix=%s flags=0x%x",
	         request->path_prefix, request->flags);

	// Ensure NUL terminator (defense in depth — IPC marshalling should already
	// preserve the trailing NUL, but the buffer is fixed-size).
	char prefix[IPC_CAPTURE_PATH_MAX];
	memcpy(prefix, request->path_prefix, sizeof(prefix));
	prefix[sizeof(prefix) - 1] = '\0';

	// #1810: flags == 0 means "runtime picks" — that is what the shell's MCP
	// capture_frame sends (`req.flags = 0`), and comp_d3d11_service_capture_frame
	// rejects a zero stage mask outright, so every shell capture came back
	// {"ok":false} with nothing written and nothing logged. Default the STAGE
	// bits only, keeping any modifier bit (RAW_ALPHA) the caller set.
	uint32_t flags = request->flags;
	if ((flags & (IPC_CAPTURE_FLAG_ATLAS | IPC_CAPTURE_FLAG_PROJECTION_ONLY)) == 0) {
		flags |= IPC_CAPTURE_FLAG_ALL;
	}

	// #1810: an APP (allowed only outside workspace mode, above) captures its
	// OWN per-client atlas, not whichever client rendered last. ics->xc is this
	// thread's own compositor, and its teardown runs on this same thread, so it
	// outlives the call. CONTROLLER/DIAG keep the historical source.
	struct xrt_compositor *self_xc = NULL;
	{
		uint32_t cls = _ics->client_state.client_class;
		bool privileged = cls == XRT_CLIENT_CLASS_CONTROLLER || cls == XRT_CLIENT_CLASS_DIAG;
		if (!privileged) {
			self_xc = (struct xrt_compositor *)_ics->xc;
		}
	}

	bool ok = comp_d3d11_service_capture_frame_for_client(s->xsysc, self_xc, prefix, flags, out_capture_result);
	if (!ok) {
		IPC_WARN(s, "workspace_capture_frame: nothing written for pid %ld (prefix=%s flags=0x%x)",
		         _ics->peer_pid, prefix, flags);
	}
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
#else
	(void)s;
	(void)request;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

// Phase 2.C: controller-owned chrome RPCs. The IPC handler resolves the
// controller-supplied client_id + swapchain_id pair to a target slot + the
// corresponding xrt_swapchain (held in the controller's xscs table), then
// dispatches to comp_d3d11_service. Layout has the same client_id→slot
// resolution.

#if defined(COMP_MULTI_SHARED_SURFACE)
// Resolve a canonical workspace client id to its per-session compositor
// (== ics->xc == the multi_compositor the render path keys chrome by, #48). The
// macOS service hands the controller canonical ids from EnumerateWorkspaceClients,
// so no 1000+slot normalization is needed here (that is the D3D11-only form).
static struct xrt_compositor *
multi_workspace_find_client_xc(struct ipc_server *s, uint32_t client_id)
{
	struct xrt_compositor *xc = NULL;
	os_mutex_lock(&s->global_state.lock);
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->client_state.id == client_id && ics->server_thread_index >= 0 && ics->xc != NULL) {
			xc = (struct xrt_compositor *)ics->xc;
			break;
		}
	}
	os_mutex_unlock(&s->global_state.lock);
	return xc;
}
#endif

xrt_result_t
ipc_handle_workspace_register_chrome_swapchain(volatile struct ipc_client_state *_ics,
                                               uint32_t client_id,
                                               uint32_t swapchain_id)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_register_chrome_swapchain");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Resolve the controller-side swapchain via the calling client's xscs[].
	if (swapchain_id >= IPC_MAX_CLIENT_SWAPCHAINS) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_swapchain *xsc = (struct xrt_swapchain *)_ics->xscs[swapchain_id];
	if (xsc == NULL) {
		IPC_WARN(s, "Workspace: register_chrome_swapchain - swapchain %u not bound", swapchain_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	// #304: accept the unified 1000+slot id. Normalize translates an OpenXR
	// client's 1000+slot back to its canonical id (so the find-by-id below
	// works); a capture client has no canonical id so it stays >= 1000 and
	// hits the reject below (captures aren't decorated with chrome).
	client_id = ipc_workspace_normalize_client_id(s, client_id);
	int slot = -1;
	if (client_id >= 1000u) {
		// Capture clients aren't decorated with chrome — reject for now.
		IPC_WARN(s, "Workspace: register_chrome_swapchain - capture clients (id=%u) not supported", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	os_mutex_lock(&s->global_state.lock);
	volatile struct ipc_client_state *target_ics = NULL;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->client_state.id == client_id && ics->server_thread_index >= 0) {
			target_ics = ics;
			break;
		}
	}
	if (target_ics == NULL || target_ics->xc == NULL) {
		os_mutex_unlock(&s->global_state.lock);
		IPC_WARN(s, "Workspace: register_chrome_swapchain - client %u not found", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, (struct xrt_compositor *)target_ics->xc);
	os_mutex_unlock(&s->global_state.lock);

	if (slot < 0) {
		// Slot may not be bound yet — controller retries.
		IPC_WARN(s, "Workspace: register_chrome_swapchain - slot for client %u not bound yet", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	IPC_INFO(s, "Workspace: register_chrome_swapchain client_id=%u swapchain_id=%u → slot=%d",
	         client_id, swapchain_id, slot);
	return comp_d3d11_service_workspace_register_chrome_swapchain_by_slot(s->xsysc, slot, client_id, swapchain_id, xsc);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// Generic comp_multi path (#48): store the controller's chrome swapchain in
	// the chrome registry, keyed by the *target* client's compositor; the
	// per-session render path composites it (no D3D11 monolith / slots here).
	if (swapchain_id >= IPC_MAX_CLIENT_SWAPCHAINS) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_swapchain *xsc = (struct xrt_swapchain *)_ics->xscs[swapchain_id];
	if (xsc == NULL) {
		IPC_WARN(s, "Workspace: register_chrome_swapchain - swapchain %u not bound", swapchain_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		// Client may not be bound yet — controller retries.
		IPC_WARN(s, "Workspace: register_chrome_swapchain - client %u not bound yet", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	IPC_INFO(s, "Workspace: register_chrome_swapchain client_id=%u swapchain_id=%u (macOS comp_multi)",
	         client_id, swapchain_id);
	comp_multi_workspace_chrome_register(target_xc, swapchain_id, xsc);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)client_id;
	(void)swapchain_id;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_unregister_chrome_swapchain(volatile struct ipc_client_state *_ics,
                                                 uint32_t swapchain_id)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_unregister_chrome_swapchain");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	IPC_INFO(s, "Workspace: unregister_chrome_swapchain swapchain_id=%u", swapchain_id);
	return comp_d3d11_service_workspace_unregister_chrome_swapchain(s->xsysc, swapchain_id);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	IPC_INFO(s, "Workspace: unregister_chrome_swapchain swapchain_id=%u (macOS)", swapchain_id);
	comp_multi_workspace_chrome_unregister_by_id(swapchain_id);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)swapchain_id;
	return XRT_SUCCESS;
#endif
}

xrt_result_t
ipc_handle_workspace_set_chrome_layout(volatile struct ipc_client_state *_ics,
                                       uint32_t client_id,
                                       const struct ipc_workspace_chrome_layout *layout)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_chrome_layout");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || layout == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	client_id = ipc_workspace_normalize_client_id(s, client_id); // #304: accept 1000+slot
	int slot = -1;
	if (client_id >= 1000u) {
		IPC_WARN(s, "Workspace: set_chrome_layout - capture clients (id=%u) not supported", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	os_mutex_lock(&s->global_state.lock);
	volatile struct ipc_client_state *target_ics = NULL;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->client_state.id == client_id && ics->server_thread_index >= 0) {
			target_ics = ics;
			break;
		}
	}
	if (target_ics == NULL || target_ics->xc == NULL) {
		os_mutex_unlock(&s->global_state.lock);
		IPC_WARN(s, "Workspace: set_chrome_layout - client %u not found", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, (struct xrt_compositor *)target_ics->xc);
	os_mutex_unlock(&s->global_state.lock);
	if (slot < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}

	return comp_d3d11_service_workspace_set_chrome_layout_by_slot(s->xsysc, slot, layout);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	if (layout == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		IPC_WARN(s, "Workspace: set_chrome_layout - client %u not found", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	// Translate the IPC wire layout into the compositor-local form (keeps
	// comp_multi free of ipc_protocol.h).
	struct comp_multi_chrome_layout cml = {
	    .pose_in_client = layout->pose_in_client,
	    .size_w_m = layout->size_w_m,
	    .size_h_m = layout->size_h_m,
	    .follows_window_orient = layout->follows_window_orient != 0,
	    .depth_bias_meters = layout->depth_bias_meters,
	    .anchor_to_window_top_edge = layout->anchor_to_window_top_edge != 0,
	    .width_as_fraction_of_window = layout->width_as_fraction_of_window,
	};
	comp_multi_workspace_chrome_set_layout(target_xc, &cml);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)client_id;
	(void)layout;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_reserved_keys(volatile struct ipc_client_state *_ics,
                                       const struct ipc_workspace_reserved_keys *table)
{
	struct ipc_server *s = _ics->server;

	// PID-auth gate matches workspace_activate / set_focused_client: the
	// reserved-key policy is owned by the registered workspace controller.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || table == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_d3d11_service_workspace_set_reserved_keys(s->xsysc, table);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS / desktop Linux: the shared router holds the table and applies it
	// to the focused-app key forwarding (same policy as the Windows window).
	(void)s;
	if (table == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	ipc_server_input_queue_set_reserved_keys(table);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)table;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_cursor(volatile struct ipc_client_state *_ics,
                                 const struct ipc_workspace_cursor_info *info)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_cursor");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// UINT32_MAX (sentinel) or out-of-range = hide. Otherwise resolve to
	// the controller's swapchain from its xscs[] table.
	struct xrt_swapchain *xsc = NULL;
	if (info->swapchain_id != UINT32_MAX && info->swapchain_id < IPC_MAX_CLIENT_SWAPCHAINS) {
		xsc = (struct xrt_swapchain *)_ics->xscs[info->swapchain_id];
	}

	return comp_d3d11_service_workspace_set_cursor(s->xsysc, xsc,
	                                                info->hot_x, info->hot_y,
	                                                info->size_meters,
	                                                info->visible != 0);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	(void)s;
	if (info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_swapchain *xsc = NULL;
	if (info->swapchain_id != UINT32_MAX && info->swapchain_id < IPC_MAX_CLIENT_SWAPCHAINS) {
		xsc = (struct xrt_swapchain *)_ics->xscs[info->swapchain_id];
	}
	comp_multi_workspace_set_cursor(xsc, info->hot_x, info->hot_y, info->size_meters, info->visible != 0);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)info;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

/*!
 * Shared body of workspace_set_overlay (screen 0 = the primary, pre-v26) and
 * spec_version 26's workspace_set_overlay_on_screen (ADR-052 Amendment 2).
 */
static xrt_result_t
workspace_set_overlay_common(volatile struct ipc_client_state *_ics,
                             const struct ipc_workspace_overlay_info *info,
                             uint64_t screen_id,
                             const char *what)
{
	xrt_result_t authz = require_workspace_controller(_ics, what);
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// UINT32_MAX (sentinel) or out-of-range = hide. Otherwise resolve to
	// the controller's swapchain from its xscs[] table.
	struct xrt_swapchain *xsc = NULL;
	if (info->swapchain_id != UINT32_MAX && info->swapchain_id < IPC_MAX_CLIENT_SWAPCHAINS) {
		xsc = (struct xrt_swapchain *)_ics->xscs[info->swapchain_id];
	}

	return comp_d3d11_service_workspace_set_overlay_on_screen(s->xsysc, info->overlay_id, xsc,
	                                                           info->anchor_x, info->anchor_y,
	                                                           info->pivot_x, info->pivot_y,
	                                                           info->size_w_m, info->size_h_m,
	                                                           info->visible != 0,
	                                                           info->stereo_sbs != 0, screen_id);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	(void)s;
	// One presenter: every screen tag falls back to the primary (ADR-052 Amendment 2).
	(void)screen_id;
	if (info == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_swapchain *xsc = NULL;
	if (info->swapchain_id != UINT32_MAX && info->swapchain_id < IPC_MAX_CLIENT_SWAPCHAINS) {
		xsc = (struct xrt_swapchain *)_ics->xscs[info->swapchain_id];
	}
	comp_multi_workspace_set_overlay(info->overlay_id, xsc, info->anchor_x, info->anchor_y, info->pivot_x,
	                                 info->pivot_y, info->size_w_m, info->size_h_m, info->visible != 0,
	                                 info->stereo_sbs != 0);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)info;
	(void)screen_id;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_overlay(volatile struct ipc_client_state *_ics,
                                  const struct ipc_workspace_overlay_info *info)
{
	return workspace_set_overlay_common(_ics, info, 0, "workspace_set_overlay");
}

xrt_result_t
ipc_handle_workspace_set_overlay_on_screen(volatile struct ipc_client_state *_ics,
                                            const struct ipc_workspace_overlay_info *info,
                                            uint64_t screen_id)
{
	return workspace_set_overlay_common(_ics, info, screen_id, "workspace_set_overlay_on_screen");
}

xrt_result_t
ipc_handle_workspace_update_chrome_layer_pose(volatile struct ipc_client_state *_ics,
                                              uint32_t client_id,
                                              const struct xrt_pose *pose_in_client)
{
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_update_chrome_layer_pose");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || pose_in_client == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	client_id = ipc_workspace_normalize_client_id(s, client_id); // #304: accept 1000+slot
	if (client_id >= 1000u) {
		IPC_WARN(s, "Workspace: update_chrome_layer_pose - capture clients (id=%u) not supported", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}

	os_mutex_lock(&s->global_state.lock);
	volatile struct ipc_client_state *target_ics = NULL;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->client_state.id == client_id && ics->server_thread_index >= 0) {
			target_ics = ics;
			break;
		}
	}
	if (target_ics == NULL || target_ics->xc == NULL) {
		os_mutex_unlock(&s->global_state.lock);
		// Per-frame call — quieter log than set_chrome_layout (which warns).
		return XRT_ERROR_IPC_FAILURE;
	}
	int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, (struct xrt_compositor *)target_ics->xc);
	os_mutex_unlock(&s->global_state.lock);
	if (slot < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}

	return comp_d3d11_service_workspace_update_chrome_layer_pose_by_slot(s->xsysc, slot, pose_in_client);
#elif defined(COMP_MULTI_SHARED_SURFACE)
	if (pose_in_client == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		// Per-frame call — quieter than set_chrome_layout (no warn).
		return XRT_ERROR_IPC_FAILURE;
	}
	comp_multi_workspace_chrome_update_pose(target_xc, pose_in_client);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)client_id;
	(void)pose_in_client;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_get_file_picker_request(volatile struct ipc_client_state *_ics,
                                             uint64_t request_id,
                                             uint32_t *out_found,
                                             uint32_t *out_client_id,
                                             struct ipc_file_picker_info *out_info)
{
	struct ipc_server *s = _ics->server;

	if (out_found != NULL) *out_found = 0;
	if (out_client_id != NULL) *out_client_id = 0;
	if (out_info != NULL) memset(out_info, 0, sizeof(*out_info));

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Auth: only the workspace controller may read the full picker info.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	return comp_d3d11_service_workspace_get_file_picker_request(s->xsysc, request_id,
	                                                            out_found, out_client_id, out_info);
#else
	(void)s;
	(void)request_id;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_file_dialog_result(volatile struct ipc_client_state *_ics,
                                        uint64_t request_id,
                                        uint32_t result_code,
                                        const struct ipc_file_picker_result_path *path)
{
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Auth: only the workspace controller may post a picker result. Without
	// this, a malicious workspace client could complete another client's
	// pending picker with an arbitrary path.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	return comp_d3d11_service_workspace_file_picker_result(s->xsysc, request_id, result_code, path);
#else
	(void)s;
	(void)request_id;
	(void)result_code;
	(void)path;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_set_client_style(volatile struct ipc_client_state *_ics,
                                      uint32_t client_id,
                                      const struct ipc_workspace_client_style *style)
{
	struct ipc_server *s = _ics->server;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || style == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Auth: only the workspace controller may push per-client style.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	IPC_INFO(s,
	         "Workspace: set_client_style client_id=%u corner=%.3f feather=%.4fm glow=(%.2f,%.2f,%.2f,%.2f) "
	         "intensity=%.2f falloff=%.4fm",
	         client_id, style->corner_radius, style->edge_feather_meters, style->focus_glow_color[0],
	         style->focus_glow_color[1], style->focus_glow_color[2], style->focus_glow_color[3],
	         style->focus_glow_intensity, style->focus_glow_falloff_meters);

	// Capture clients use IDs >= 1000 (slot index = client_id - 1000)
	if (client_id >= 1000u) {
		int slot = (int)(client_id - 1000u);
		bool ok = comp_d3d11_service_set_capture_client_style(s->xsysc, slot, style);
		return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
	}

	// IPC client lookup by ID, then map to compositor slot.
	os_mutex_lock(&s->global_state.lock);
	volatile struct ipc_client_state *target_ics = NULL;
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s->threads[i].ics;
		if (ics->client_state.id == client_id && ics->server_thread_index >= 0) {
			target_ics = ics;
			break;
		}
	}
	if (target_ics == NULL || target_ics->xc == NULL) {
		os_mutex_unlock(&s->global_state.lock);
		IPC_WARN(s, "Workspace: set_client_style - client %u not found", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	int slot = comp_d3d11_service_workspace_find_slot_by_xc(s->xsysc, (struct xrt_compositor *)target_ics->xc);
	os_mutex_unlock(&s->global_state.lock);
	if (slot < 0) {
		return XRT_ERROR_IPC_FAILURE;
	}

	return comp_d3d11_service_set_client_style_by_slot(s->xsysc, slot, style)
	           ? XRT_SUCCESS
	           : XRT_ERROR_IPC_FAILURE;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// macOS shared surface (#59 Task 10): store the controller's per-client style.
	// The content compositing loop applies the focus tint to the focused client's
	// edge — the macOS analogue of the D3D11 service per-slot style, which renders
	// the glow on the content quad (so it follows the window's tilt for free). The
	// controller toggles focus_glow_intensity by focus state, so no separate focus
	// tracking is needed. (This supersedes the earlier shell-side overlay ring,
	// which couldn't rotate with the window.)
	if (s == NULL || style == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_compositor *target_xc = multi_workspace_find_client_xc(s, client_id);
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct comp_multi_client_style cstyle = {
	    .valid = true,
	    .corner_radius = style->corner_radius,
	    .edge_feather_meters = style->edge_feather_meters,
	    .focus_glow_color = {style->focus_glow_color[0], style->focus_glow_color[1],
	                         style->focus_glow_color[2], style->focus_glow_color[3]},
	    .focus_glow_intensity = style->focus_glow_intensity,
	};
	comp_multi_workspace_set_client_style(target_xc, &cstyle);
	return XRT_SUCCESS;
#else
	(void)s;
	(void)client_id;
	(void)style;
	return XRT_ERROR_IPC_FAILURE;
#endif
}

xrt_result_t
ipc_handle_workspace_acquire_wakeup_event(volatile struct ipc_client_state *_ics,
                                          uint32_t max_handle_count,
                                          xrt_graphics_sync_handle_t *out_handles,
                                          uint32_t *out_handle_count)
{
	struct ipc_server *s = _ics->server;
	*out_handle_count = 0;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR) && defined(_WIN32)
	if (s->xsysc == NULL || max_handle_count == 0 || out_handles == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Auth: only the workspace controller may acquire the wakeup event.
	unsigned long expected_pid = get_orchestrator_workspace_pid();
	unsigned long caller_pid = (unsigned long)_ics->client_state.pid;
	if (expected_pid != 0 && caller_pid != expected_pid) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}

	// Lazy-create the source HANDLE on the runtime side. The first call
	// allocates; subsequent calls return the same source handle and just
	// re-duplicate it into whatever process is asking.
	HANDLE src = (HANDLE)comp_d3d11_service_workspace_get_wakeup_event(s->xsysc);
	if (src == NULL) {
		IPC_WARN(s, "Workspace: wakeup event creation failed");
		return XRT_ERROR_IPC_FAILURE;
	}

	// Duplicate into the controller's process. The IPC message-channel
	// layer marshals xrt_graphics_sync_handle_t (= HANDLE on Win32) by
	// duplicating into the receiving process. We just hand it the source
	// HANDLE in our (server) process and the IPC layer takes care of the
	// cross-process duplication transparently.
	out_handles[0] = src;
	*out_handle_count = 1;
	return XRT_SUCCESS;
#elif defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_SHARED_SURFACE)
	// POSIX form (#710): an eventfd made readable by every push onto the
	// controller's input queue. The generated dispatch sends it without
	// closing, so the server keeps its copy; the controller receives its own
	// duplicate (SCM_RIGHTS), polls it for POLLIN and read()s to reset.
	if (max_handle_count == 0 || out_handles == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (_ics->client_state.client_class != XRT_CLIENT_CLASS_CONTROLLER) {
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	int fd = ipc_server_input_queue_get_wakeup_fd();
	if (fd < 0) {
		IPC_WARN(s, "Workspace: wakeup eventfd creation failed");
		return XRT_ERROR_IPC_FAILURE;
	}
	out_handles[0] = fd;
	*out_handle_count = 1;
	return XRT_SUCCESS;
#else
	(void)s;
	(void)max_handle_count;
	(void)out_handles;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

xrt_result_t
ipc_handle_swapchain_get_properties(volatile struct ipc_client_state *ics,
                                    const struct xrt_swapchain_create_info *info,
                                    struct xrt_swapchain_create_properties *xsccp)
{
	IPC_TRACE_MARKER();

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	return xrt_comp_get_swapchain_create_properties(ics->xc, info, xsccp);
}

xrt_result_t
ipc_handle_swapchain_create(volatile struct ipc_client_state *ics,
                            const struct xrt_swapchain_create_info *info,
                            uint32_t *out_id,
                            uint32_t *out_image_count,
                            uint64_t *out_size,
                            bool *out_use_dedicated_allocation,
                            bool *out_is_d3d11_texture,
                            uint32_t max_handle_capacity,
                            xrt_graphics_buffer_handle_t *out_handles,
                            uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	xrt_result_t xret = XRT_SUCCESS;
	uint32_t index = 0;

	xret = validate_swapchain_state(ics, &index);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	// Create the swapchain
	struct xrt_swapchain *xsc = NULL; // Has to be NULL.
	xret = xrt_comp_create_swapchain(ics->xc, info, &xsc);
	if (xret != XRT_SUCCESS) {
		if (xret == XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED) {
			IPC_WARN(ics->server,
			         "xrt_comp_create_swapchain: Attempted to create valid, but unsupported swapchain");
		} else {
			IPC_ERROR(ics->server, "Error xrt_comp_create_swapchain failed!");
		}
		return xret;
	}

	// It's now safe to increment the number of swapchains.
	ics->swapchain_count++;

	IPC_TRACE(ics->server, "Created swapchain %d.", index);

	set_swapchain_info(ics, index, info, xsc);

	// return our result to the caller.
	struct xrt_swapchain_native *xscn = (struct xrt_swapchain_native *)xsc;

	// Limit checking
	assert(xsc->image_count <= XRT_MAX_SWAPCHAIN_IMAGES);
	assert(xsc->image_count <= max_handle_capacity);

	for (size_t i = 1; i < xsc->image_count; i++) {
		assert(xscn->images[0].size == xscn->images[i].size);
		assert(xscn->images[0].use_dedicated_allocation == xscn->images[i].use_dedicated_allocation);
		assert(xscn->images[0].is_d3d11_texture == xscn->images[i].is_d3d11_texture);
	}

	// Assuming all images allocated in the same swapchain have the same allocation requirements.
	*out_size = xscn->images[0].size;
	*out_use_dedicated_allocation = xscn->images[0].use_dedicated_allocation;
	*out_is_d3d11_texture = xscn->images[0].is_d3d11_texture;
	*out_id = index;
	*out_image_count = xsc->image_count;

	// Setup the fds.
	*out_handle_count = xsc->image_count;
	for (size_t i = 0; i < xsc->image_count; i++) {
		out_handles[i] = xscn->images[i].handle;
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_swapchain_import(volatile struct ipc_client_state *ics,
                            const struct xrt_swapchain_create_info *info,
                            const struct ipc_arg_swapchain_from_native *args,
                            uint32_t *out_id,
                            const xrt_graphics_buffer_handle_t *handles,
                            uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	xrt_result_t xret = XRT_SUCCESS;
	uint32_t index = 0;

	xret = validate_swapchain_state(ics, &index);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	struct xrt_image_native xins[XRT_MAX_SWAPCHAIN_IMAGES] = XRT_STRUCT_INIT;
	for (uint32_t i = 0; i < handle_count; i++) {
		xins[i].handle = handles[i];
		xins[i].size = args->sizes[i];
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
		// DXGI handles need to be dealt with differently, they are identified
		// by having their lower bit set to 1 during transfer
		if ((size_t)xins[i].handle & 1) {
			xins[i].handle = (HANDLE)((size_t)xins[i].handle - 1);
			xins[i].is_dxgi_handle = true;
		}
#endif
	}

	// create the swapchain
	struct xrt_swapchain *xsc = NULL;
	xret = xrt_comp_import_swapchain(ics->xc, info, xins, handle_count, &xsc);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	// It's now safe to increment the number of swapchains.
	ics->swapchain_count++;

	IPC_TRACE(ics->server, "Created swapchain %d.", index);

	set_swapchain_info(ics, index, info, xsc);
	*out_id = index;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_swapchain_wait_image(volatile struct ipc_client_state *ics, uint32_t id, int64_t timeout_ns, uint32_t index)
{
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	IPC_CHECK_SWAPCHAIN_ID(ics, id);
	uint32_t sc_index = id;
	struct xrt_swapchain *xsc = ics->xscs[sc_index];

	return xrt_swapchain_wait_image(xsc, timeout_ns, index);
}

xrt_result_t
ipc_handle_swapchain_acquire_image(volatile struct ipc_client_state *ics, uint32_t id, uint32_t *out_index)
{
	if (ics->xc == NULL) {
		U_LOG_W("[#151] ipc server acquire_image: session not created -> IPC_SESSION_NOT_CREATED");
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	IPC_CHECK_SWAPCHAIN_ID(ics, id);
	uint32_t sc_index = id;
	struct xrt_swapchain *xsc = ics->xscs[sc_index];

	if (xsc == NULL) {
		U_LOG_W("[#151] ipc server acquire_image: xsc[%u]=NULL -> IPC_FAILURE", sc_index);
		return XRT_ERROR_IPC_FAILURE;
	}

	xrt_result_t xret = xrt_swapchain_acquire_image(xsc, out_index);
	U_LOG_D("[#151] ipc server acquire_image: sc_id=%u xret=%d out_index=%u",
	        sc_index, (int)xret, *out_index);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_swapchain_release_image(volatile struct ipc_client_state *ics, uint32_t id, uint32_t index)
{
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	IPC_CHECK_SWAPCHAIN_ID(ics, id);
	uint32_t sc_index = id;
	struct xrt_swapchain *xsc = ics->xscs[sc_index];

	xrt_swapchain_release_image(xsc, index);

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_swapchain_destroy(volatile struct ipc_client_state *ics, uint32_t id)
{
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	IPC_CHECK_SWAPCHAIN_ID(ics, id);
	ics->swapchain_count--;

	// Drop our reference, does NULL checking. Cast away volatile.
	xrt_swapchain_reference((struct xrt_swapchain **)&ics->xscs[id], NULL);
	ics->swapchain_data[id].active = false;

	return XRT_SUCCESS;
}


/*
 *
 * Compositor semaphore function..
 *
 */

xrt_result_t
ipc_handle_compositor_semaphore_create(volatile struct ipc_client_state *ics,
                                       uint32_t *out_id,
                                       uint32_t max_handle_count,
                                       xrt_graphics_sync_handle_t *out_handles,
                                       uint32_t *out_handle_count)
{
	xrt_result_t xret;

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	int id = 0;
	for (; id < IPC_MAX_CLIENT_SEMAPHORES; id++) {
		if (ics->xcsems[id] == NULL) {
			break;
		}
	}

	if (id == IPC_MAX_CLIENT_SEMAPHORES) {
		IPC_ERROR(ics->server, "Too many compositor semaphores alive!");
		return XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_compositor_semaphore *xcsem = NULL;
	xrt_graphics_sync_handle_t handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;

	xret = xrt_comp_create_semaphore(ics->xc, &handle, &xcsem);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to create compositor semaphore!");
		return xret;
	}

	// Set it directly, no need to use reference here.
	ics->xcsems[id] = xcsem;

	// Set out parameters.
	*out_id = id;
	out_handles[0] = handle;
	*out_handle_count = 1;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_workspace_sync_fence(volatile struct ipc_client_state *ics,
                                               bool *out_have_fence,
                                               uint32_t max_handle_count,
                                               xrt_graphics_sync_handle_t *out_handles,
                                               uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_fence = false;
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Phase 2 — only the d3d11_service compositor exposes a per-client
	// shared ID3D11Fence. The exporter does the type-tag check and returns
	// false for any other backend (or when the fence creation failed at
	// session start). The IPC machinery (ipc_send_handles_*) DuplicateHandle's
	// the source NT handle into the client process; the source handle stays
	// owned by the d3d11_service_compositor and is closed on session destroy.
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	if (comp_d3d11_service_compositor_export_workspace_sync_fence(ics->xc, &h)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_fence = true;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_read_done_fence(volatile struct ipc_client_state *ics,
                                          bool *out_have_fence,
                                          uint32_t max_handle_count,
                                          xrt_graphics_sync_handle_t *out_handles,
                                          uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_fence = false;
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// #1215 -- reverse-direction twin of the workspace_sync_fence export just
	// above: the service signals, the client waits in wait_image. Same
	// ownership rules (source handle stays with the compositor, IPC machinery
	// DuplicateHandle's a copy into the client).
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	if (comp_d3d11_service_compositor_export_read_done_fence(ics->xc, &h)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_fence = true;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_transparent_output(volatile struct ipc_client_state *ics,
                                             bool *out_have_output,
                                             uint32_t *out_width,
                                             uint32_t *out_height,
                                             uint64_t *out_hwnd,
                                             uint32_t max_handle_count,
                                             xrt_graphics_buffer_handle_t *out_handles,
                                             uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_hwnd = 0;
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// #551 — only the d3d11_service compositor exposes a transparent-output
	// shared texture (and only for a client that requested a transparent
	// background). The IPC machinery DuplicateHandle's it into the client.
	xrt_graphics_buffer_handle_t h = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	uint32_t w = 0, ht = 0;
	uint64_t wnd = 0;
	if (comp_d3d11_service_compositor_export_transparent_output(ics->xc, &h, &w, &ht, &wnd)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_output = true;
		*out_width = w;
		*out_height = ht;
		*out_hwnd = wnd;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_follow_transparent_output(volatile struct ipc_client_state *ics,
                                                uint32_t have_width,
                                                uint32_t have_height,
                                                bool *out_have_output,
                                                uint32_t *out_width,
                                                uint32_t *out_height,
                                                uint64_t *out_first_fence_value,
                                                uint32_t max_handle_count,
                                                xrt_graphics_buffer_handle_t *out_handles,
                                                uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_first_fence_value = 0;
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// #3134: runs on the client's own IPC thread, the one that weaves its
	// commits, so the output never changes under a weave.
	xrt_graphics_buffer_handle_t h = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	uint32_t w = 0, ht = 0;
	uint64_t first = 0;
	if (comp_d3d11_service_compositor_follow_transparent_output(ics->xc, have_width, have_height, &h, &w, &ht,
	                                                            &first)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_output = true;
		*out_width = w;
		*out_height = ht;
		*out_first_fence_value = first;
	}
#else
	(void)have_width;
	(void)have_height;
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_compositor_get_transparent_output_fence(volatile struct ipc_client_state *ics,
                                                   bool *out_have_fence,
                                                   uint32_t max_handle_count,
                                                   xrt_graphics_sync_handle_t *out_handles,
                                                   uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_fence = false;
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	if (comp_d3d11_service_compositor_export_transparent_output_fence(ics->xc, &h)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_fence = true;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
/*!
 * ADR-060 R2: offer the screen list. Inert unless this client's weave DP
 * turns out windowless; then the service cuts the window per screen itself
 * (the vendor's own 2D-region logic is gone with the window). A bind is
 * rare (once per window), so the enumeration is not a per-frame cost.
 */
static void
weave_offer_screens(volatile struct ipc_client_state *ics)
{
	if (ics->server != NULL && ics->server->xsysc != NULL &&
	    comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
		if (list != NULL) {
			if (xrt_instance_enumerate_displays(ics->server->xinst, list) == XRT_SUCCESS) {
				comp_d3d11_service_weave_offer_screens(ics->server->xsysc,
				                                       (struct xrt_compositor *)ics->xc, list);
			}
			free(list);
		}
	}
}
#endif

/*
 * XR_DXR_weave (#625) — window-bound synchronous weave service. The DP weaves
 * server-side (ADR-007 / ADR-019); these handlers only marshal the wire to the
 * service compositor's additive weave entry points: the D3D11 service on
 * Windows, the comp_multi Vulkan weave engine on macOS (#759).
 */
xrt_result_t
ipc_handle_weave_bind_window(volatile struct ipc_client_state *ics, uint64_t hwnd)
{
	IPC_TRACE_MARKER();

	xrt_result_t auth = require_present_owner(ics, "weave_bind_window");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	// A refusal from the weave engine is NOT a transport failure — see
	// XRT_ERROR_WEAVE_REFUSED (browser#103). The client's session must survive it.
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (!comp_d3d11_service_weave_bind_window(ics->xc, hwnd)) {
		ipc_server_set_failure_detail(ics, "the weave engine refused the window");
		return XRT_ERROR_WEAVE_REFUSED;
	}
	if (hwnd != 0) {
		weave_offer_screens(ics);
	}
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_HAVE_WEAVE)
	if (!comp_multi_weave_bind_window(ics->xc, hwnd)) {
		ipc_server_set_failure_detail(ics, "the weave engine refused the window");
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return XRT_SUCCESS;
#else
	(void)hwnd;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

/*!
 * XR_DXR_weave spec v7 (#1036): the present-owner's client-area rect on the
 * panel. The weave phase is absolute-screen, so a window that is not at the
 * panel origin needs its origin fed to the DP (`set_window_screen_rect`, ADR-036
 * D6 / #1033). Windows derives the same numbers from the bound HWND and ignores
 * this call; Android has no handle to derive them from, so this IS the channel.
 */
xrt_result_t
ipc_handle_weave_set_window_geometry(volatile struct ipc_client_state *ics,
                                     int32_t origin_x,
                                     int32_t origin_y,
                                     uint32_t client_w,
                                     uint32_t client_h,
                                     int32_t display_id,
                                     uint32_t logical_valid,
                                     int32_t logical_x,
                                     int32_t logical_y,
                                     float logical_scale)
{
	IPC_TRACE_MARKER();

	xrt_result_t auth = require_present_owner(ics, "weave_set_window_geometry");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_LINUX_DESKTOP)
	// v12 (browser-pvt#180): the logical half is latched with the device half
	// under one engine lock. The wire is not trusted: a non-positive or
	// non-finite scale (the client validated it) is treated as "no logical".
	struct xrt_weave_logical_origin logical = {0};
	if (logical_valid != 0 && logical_scale > 0.0f && logical_scale <= 64.0f) {
		logical.valid = true;
		logical.x = logical_x;
		logical.y = logical_y;
		logical.scale = logical_scale;
	}
	if (!comp_multi_weave_set_window_geometry_logical(ics->xc, origin_x, origin_y, client_w, client_h, display_id,
	                                                  &logical)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_HAVE_WEAVE)
	// macOS / Android: no logical coordinate space in the drag protocol there,
	// so v12's logical origin is accepted and dropped.
	(void)logical_valid;
	(void)logical_x;
	(void)logical_y;
	(void)logical_scale;
	// Engine refusal, not a dead pipe (browser#103).
	if (!comp_multi_weave_set_window_geometry(ics->xc, origin_x, origin_y, client_w, client_h, display_id)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return XRT_SUCCESS;
#else
	(void)logical_valid;
	(void)logical_x;
	(void)logical_y;
	(void)logical_scale;
	// Windows: the D3D11 service reads the client rect off the bound HWND, so an
	// explicit publication is redundant rather than unsupported — accept and drop
	// it, keeping the call portable for a caller that always sends it.
	(void)origin_x;
	(void)origin_y;
	(void)client_w;
	(void)client_h;
	(void)display_id;
	return XRT_SUCCESS;
#endif
}

/*!
 * XR_DXR_weave spec v8 (browser#88): latch the present-owner's STICKY
 * screen-space flat regions (xrWeaveSetScreenFlatRegionsDXR). Absolute physical
 * screen pixels, held until the next call; the service intersects them with the
 * bound window and subtracts them from every subsequent submit's hardware wish
 * (Windows), or paints them flat in every subsequent woven output (desktop Linux).
 * Applied immediately on Windows — if a wish is already published the service re-rasters and
 * republishes before returning, so screen furniture goes flat without waiting for
 * the next frame.
 */
xrt_result_t
ipc_handle_weave_set_screen_flat_regions(volatile struct ipc_client_state *ics,
                                         const struct ipc_arg_weave_screen_flat_regions *args)
{
	IPC_TRACE_MARKER();

	xrt_result_t auth = require_present_owner(ics, "weave_set_screen_flat_regions");
	if (auth != XRT_SUCCESS) {
		return auth;
	}

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
	// The wire is not trusted.
	if (args->rect_count > IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX) {
		return XRT_ERROR_IPC_FAILURE;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct xrt_rect rects[IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX];
	for (uint32_t i = 0; i < args->rect_count; i++) {
		rects[i].offset.w = args->rects[i].x; // xrt_offset fields are named w/h
		rects[i].offset.h = args->rects[i].y;
		rects[i].extent.w = (int)args->rects[i].w;
		rects[i].extent.h = (int)args->rects[i].h;
	}
	// Engine refusal, not a dead pipe (browser#103).
	if (!comp_d3d11_service_weave_set_screen_flat_regions(ics->xc, args->rect_count,
	                                                      args->rect_count > 0 ? rects : NULL)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_LINUX_DESKTOP)
	// Desktop Linux: latched in the weave engine and painted flat from the next
	// submit (no Linux DP has a per-region lens to wish to).
	struct xrt_rect rects[IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX];
	for (uint32_t i = 0; i < args->rect_count; i++) {
		rects[i].offset.w = args->rects[i].x; // xrt_offset fields are named w/h
		rects[i].offset.h = args->rects[i].y;
		rects[i].extent.w = (int)args->rects[i].w;
		rects[i].extent.h = (int)args->rects[i].h;
	}
	if (!comp_multi_weave_set_screen_flat_regions(ics->xc, args->rect_count, args->rect_count > 0 ? rects : NULL)) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return XRT_SUCCESS;
#else
	// No per-region hardware wish channel on this platform yet (macOS /
	// Android). Accept and drop rather than fail, so a portable caller can always
	// publish its flat furniture — the same accept-and-ignore contract v7's
	// window geometry has on Windows.
	(void)args;
	return XRT_SUCCESS;
#endif
}

/*!
 * Release graphics-buffer handles a weave_submit received but is not handing to
 * a weave engine. The IPC receive installs them in this process and nobody else
 * owns them, so every return path that does not pass them on must drop them.
 *
 * Only POSIX handle kinds (fd, AHardwareBuffer, IOSurfaceRef) are released here;
 * u_graphics_buffer_unref skips invalid slots (the fd receive marks unfilled
 * slots -1). Win32 handles carry a DXGI-vs-NT low-bit tag and are the D3D11
 * service's business, so this is a no-op there.
 *
 * weave_submit_dmabuf (v10, #1699) passes its WHOLE in_handles array here, so the
 * acquire sync_file slot is covered too: on desktop Linux both handle typedefs
 * are `int`, and closing a sync_file is the same close() as closing a dma-buf.
 */
static void
weave_submit_release_handles(const xrt_graphics_buffer_handle_t *handles, uint32_t handle_count)
{
#if !defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	for (uint32_t i = 0; i < handle_count; i++) {
		xrt_graphics_buffer_handle_t h = handles[i];
		u_graphics_buffer_unref(&h);
	}
#else
	(void)handles;
	(void)handle_count;
#endif
}

#if (defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)) && defined(COMP_MULTI_HAVE_WEAVE)
//! ADR-047 Amendment 10: hand the head device's two slots to this session's weave engine.
static void
ipc_weave_set_head_modes(volatile struct ipc_client_state *ics)
{
	struct ipc_server *s = ics->server;
	struct xrt_device *head = (s != NULL && s->xsysd != NULL) ? s->xsysd->static_roles.head : NULL;
	if (head == NULL || ics->xc == NULL) {
		return;
	}
#ifdef XRT_OS_MACOS
	comp_multi_weave_macos_set_head_modes(ics->xc, head->rendering_modes, head->rendering_mode_count);
#else
	comp_multi_weave_linux_set_head_modes(ics->xc, head->rendering_modes, head->rendering_mode_count);
#endif
}
#endif

xrt_result_t
ipc_handle_weave_submit(volatile struct ipc_client_state *ics,
                        const struct ipc_arg_weave_submit *args,
                        bool *out_have_output,
                        uint32_t *out_width,
                        uint32_t *out_height,
                        uint64_t *out_fence_value,
                        struct xrt_eye_positions *out_eyes,
                        uint32_t *out_segment_count,
                        uint32_t *out_lift_cursor_mask,
                        struct ipc_weave_woven_origin *out_origin,
                        struct xrt_weave_display_time *out_display_time,
                        const xrt_graphics_buffer_handle_t *handles,
                        uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_output = false;
	// v12 §5e: no woven origin unless the D3D11 service reports one (ADR-060 R3).
	memset(out_origin, 0, sizeof(*out_origin));
	// v23: no predicted display time unless the engine published one for this
	// weave (Windows D3D11 service, Android, desktop Linux); macOS never does.
	memset(out_display_time, 0, sizeof(*out_display_time));
	// XR_DXR_weave v19 cheap split signal: 0 = woven by one display processor
	// (every platform but the D3D11 service, every window on one screen).
	*out_segment_count = 0;
	*out_lift_cursor_mask = 0;
	xrt_result_t auth = require_present_owner(ics, "weave_submit");
	if (auth != XRT_SUCCESS) {
		weave_submit_release_handles(handles, handle_count);
		return auth;
	}
	*out_width = 0;
	*out_height = 0;
	*out_fence_value = 0;
	U_ZERO(out_eyes);

	if (ics->xc == NULL) {
		// Client state, not transport — same code the bind/geometry/flat
		// siblings already return for this (browser#103).
		weave_submit_release_handles(handles, handle_count);
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
	if (handle_count < 1) {
		// Malformed request: the wire is not trusted, so this one IS a
		// transport-class failure.
		return XRT_ERROR_IPC_FAILURE;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Decode the DXGI-vs-NT low-bit tag (same convention as swapchain_import).
	xrt_graphics_buffer_handle_t in_handle = handles[0];
	bool in_is_dxgi = false;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	if ((size_t)in_handle & 1) {
		in_handle = (HANDLE)((size_t)in_handle - 1);
		in_is_dxgi = true;
	}
#endif

	// rect_count == 0 = legacy single-rect layout; >= 1 = batch layout
	// (window-sized input, rects[]). See ipc_arg_weave_submit. Converted to
	// xrt_rect here — the service compositor API stays IPC-type-free.
	if (args->rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_rect rects[IPC_WEAVE_SUBMIT_RECTS_MAX];
	for (uint32_t i = 0; i < args->rect_count; i++) {
		rects[i].offset.w = args->rects[i].x; // xrt_offset fields are named w/h
		rects[i].offset.h = args->rects[i].y;
		rects[i].extent.w = (int)args->rects[i].w;
		rects[i].extent.h = (int)args->rects[i].h;
	}

	// v8 (browser#88): the flat (physically-2D) regions of this submit. Bounds
	// re-checked here because the wire is not trusted, same as rect_count.
	if (args->flat_rect_count > IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_rect flat_rects[IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX];
	for (uint32_t i = 0; i < args->flat_rect_count; i++) {
		flat_rects[i].offset.w = args->flat_rects[i].x; // xrt_offset fields are named w/h
		flat_rects[i].offset.h = args->flat_rects[i].y;
		flat_rects[i].extent.w = (int)args->flat_rects[i].w;
		flat_rects[i].extent.h = (int)args->flat_rects[i].h;
	}

	// v4 overlay atlas (browser#18): when have_overlay is set the second
	// in_handle is a window-sized premul-RGBA atlas the runtime composites over
	// the weave. Decode its DXGI-vs-NT tag like the input handle. Per-overlay
	// scope rects are not carried on the wire (whole-atlas composite).
	xrt_graphics_buffer_handle_t overlay_handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	bool overlay_is_dxgi = false;
	if (args->have_overlay && handle_count >= 2) {
		overlay_handle = handles[1];
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
		if ((size_t)overlay_handle & 1) {
			overlay_handle = (HANDLE)((size_t)overlay_handle - 1);
			overlay_is_dxgi = true;
		}
#endif
	}

	// v6 (#774): a non-zero view_count means the input is a worst-case-sized
	// N-view atlas (tiles packed contiguously top-left at content_view_w/h)
	// rather than per-rect squeezed SBS. Validated client-side in oxr_weave.c;
	// re-checked here because the wire is not trusted.
	struct xrt_weave_atlas_layout layout = {0};
	if (args->view_count > 0) {
		if (args->tile_columns == 0 || args->tile_rows == 0 || args->content_view_w == 0 ||
		    args->content_view_h == 0 || args->view_count > XRT_MAX_VIEWS ||
		    args->view_count != args->tile_columns * args->tile_rows) {
			return XRT_ERROR_IPC_FAILURE;
		}
		layout.view_count = args->view_count;
		layout.tile_columns = args->tile_columns;
		layout.tile_rows = args->tile_rows;
		layout.content_view_w = args->content_view_w;
		layout.content_view_h = args->content_view_h;
	}

	uint32_t w = 0, h = 0;
	uint64_t fv = 0;
	struct xrt_eye_positions eyes = {0};
	// v14: per submit — a submit without XrWeaveSubmitOverlayUnchangedDXR clears it.
	comp_d3d11_service_weave_set_overlay_unchanged(ics->xc, args->overlay_unchanged != 0);
	// v15: per submit — negative = not set by the app, the DP's own default applies.
	comp_d3d11_service_weave_set_overlay_filter_strength(ics->xc, args->overlay_filter_strength);
	// v24: per submit, 0 = the keyed-mutex contract.
	comp_d3d11_service_weave_set_input_fence_value(ics->xc, args->input_fence_value);
	// #2289: the client's exe basename tags its per-client capture trigger (the #2207 twin).
	comp_d3d11_service_weave_set_capture_tag(ics->xc, (const char *)ics->input_exe_basename);
	bool ok = comp_d3d11_service_weave_submit(                  //
	    ics->xc, in_handle, in_is_dxgi,                         //
	    args->rect_x, args->rect_y, args->rect_w, args->rect_h, //
	    args->rect_count, args->rect_count > 0 ? rects : NULL,  //
	    overlay_handle, overlay_is_dxgi,                        //
	    args->overlay_rect_count, NULL,                         //
	    args->weave_frame_first != 0,                           //
	    layout.view_count > 0 ? &layout : NULL,                 //
	    args->flat_rect_count,                                  //
	    args->flat_rect_count > 0 ? flat_rects : NULL,           //
	    &w, &h, &fv, &eyes);
	if (!ok) {
		// TRANSIENT, and the distinction is load-bearing (browser#103): the
		// commonest `false` here is the 4 ms input AcquireSync timeout — the
		// caller is still writing the shared input and the submit is retried
		// next frame. Reporting XRT_ERROR_IPC_FAILURE would make the state
		// tracker declare the session lost over a perfectly healthy pipe.
		// browser-pvt#378: the one PERSISTENT producer — a bound window that
		// has died refuses every submit until the client rebinds — rides the
		// same code on purpose: the client's refusal streak is what sends it
		// to its reconnect path, and the session itself is still healthy.
		return XRT_ERROR_WEAVE_REFUSED;
	}
	*out_have_output = true;
	*out_width = w;
	*out_height = h;
	*out_fence_value = fv;
	// ADR-047 Amendment 7: eyesTracking is "is anyone tracked" over every DP
	// weaving this window (the session's weave DP + its per-screen segment
	// DPs). The eyes stay the session weave DP's; per-screen eyes ride
	// XrWeaveOutputRectPartsDXR as before. eyesValid false keeps eyesTracking false.
	if (eyes.valid) {
		eyes.is_tracking = session_tracking_or(ics, &((struct ipc_client_state *)ics)->tracking_any_weave,
		                                       u_tracking_dp_viewer_present(&eyes));
	}
	*out_eyes = eyes;
	// #1884 (ADR-047 Amendment 4, addendum): how many screens this very submit
	// was woven on, so the client fetches the per-screen table
	// (weave_get_segments) only when the window actually spans screens.
	*out_segment_count = comp_d3d11_service_weave_segment_count(ics->xc);
	// XR_DXR_cursor_depth v6: which lift rects of this submit got the cursor.
	*out_lift_cursor_mask = comp_d3d11_service_weave_lift_cursor_mask(ics->xc);
	// ADR-060 R3: the origin a windowless weave DP was phased for; field by
	// field onto the wire POD. No logical space on Windows.
	{
		int32_t ox = 0, oy = 0;
		uint64_t serial = 0;
		if (comp_d3d11_service_weave_get_woven_origin(ics->xc, &ox, &oy, &serial)) {
			out_origin->valid = 1u;
			out_origin->x = ox;
			out_origin->y = oy;
			out_origin->serial = serial;
		}
	}
	// v23: the display time published to the DP for this weave, and the next submit's.
	comp_d3d11_service_weave_get_display_time(ics->xc, out_display_time);
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_HAVE_WEAVE)
	// handles[0] is the retained IOSurfaceRef (macOS) / acquired AHardwareBuffer
	// (Android) / received dma-buf fd (desktop Linux, #1699) the IPC receive
	// looked up; the
	// weave engine takes ownership (adopts it into its import cache or
	// releases it). No DXGI low-bit tag exists on POSIX handles.
	// v4 overlay atlas (browser#18): handles[1] is a second retained IOSurfaceRef
	// (a window-sized premul-RGBA atlas) when the caller chained
	// XrWeaveSubmitOverlaysDXR. Pass ownership to the engine (do NOT unref) — it
	// adopts it into its overlay cache or releases it.
	xrt_graphics_buffer_handle_t overlay_handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	if (args->have_overlay && handle_count >= 2) {
		overlay_handle = handles[1];
	}
	if (args->rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX) {
		xrt_graphics_buffer_handle_t reject = handles[0];
		u_graphics_buffer_unref(&reject); // don't leak the retained IOSurfaceRef
		if (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
			u_graphics_buffer_unref(&overlay_handle); // nor the overlay ref
		}
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_rect rects[IPC_WEAVE_SUBMIT_RECTS_MAX];
	for (uint32_t i = 0; i < args->rect_count; i++) {
		rects[i].offset.w = args->rects[i].x; // xrt_offset fields are named w/h
		rects[i].offset.h = args->rects[i].y;
		rects[i].extent.w = (int)args->rects[i].w;
		rects[i].extent.h = (int)args->rects[i].h;
	}

	// v8 (browser#88): the flat (physically-2D) regions of this submit. The
	// macOS / Android weave engines accept and ignore them for now — there is no
	// per-region hardware wish channel on those platforms yet, exactly as v7's
	// Windows-only handle kinds are accepted and ignored here. The desktop-Linux
	// engine paints them flat in the woven output instead.
	if (args->flat_rect_count > IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX) {
		xrt_graphics_buffer_handle_t reject = handles[0];
		u_graphics_buffer_unref(&reject); // don't leak the retained IOSurfaceRef
		if (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
			u_graphics_buffer_unref(&overlay_handle); // nor the overlay ref
		}
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_rect flat_rects[IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX];
	for (uint32_t i = 0; i < args->flat_rect_count; i++) {
		flat_rects[i].offset.w = args->flat_rects[i].x; // xrt_offset fields are named w/h
		flat_rects[i].offset.h = args->flat_rects[i].y;
		flat_rects[i].extent.w = (int)args->flat_rects[i].w;
		flat_rects[i].extent.h = (int)args->flat_rects[i].h;
	}

	// v6 (#774): a non-zero view_count means the input is a worst-case-sized
	// N-view atlas (tiles packed contiguously top-left at content_view_w/h)
	// rather than per-rect squeezed SBS. Validated client-side in oxr_weave.c;
	// re-checked here because the wire is not trusted.
	struct xrt_weave_atlas_layout layout = {0};
	if (args->view_count > 0) {
		if (args->tile_columns == 0 || args->tile_rows == 0 || args->content_view_w == 0 ||
		    args->content_view_h == 0 || args->view_count > XRT_MAX_VIEWS ||
		    args->view_count != args->tile_columns * args->tile_rows) {
			xrt_graphics_buffer_handle_t reject = handles[0];
			u_graphics_buffer_unref(&reject); // don't leak the retained IOSurfaceRef
			if (overlay_handle != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
				u_graphics_buffer_unref(&overlay_handle); // nor the overlay ref
			}
			return XRT_ERROR_IPC_FAILURE;
		}
		layout.view_count = args->view_count;
		layout.tile_columns = args->tile_columns;
		layout.tile_rows = args->tile_rows;
		layout.content_view_w = args->content_view_w;
		layout.content_view_h = args->content_view_h;
	}

	uint32_t w = 0, h = 0;
	uint64_t fv = 0;
	struct xrt_eye_positions eyes = {0};
#ifdef XRT_OS_LINUX_DESKTOP
	// v13: per submit — a submit without XrWeaveSubmitMonoIn2DDXR clears it.
	comp_multi_weave_linux_set_mono_in_2d(ics->xc, args->mono_in_2d != 0);
	// v14/v15: per submit, read only when the DP composites the overlay.
	comp_multi_weave_linux_set_overlay_hints(ics->xc, args->overlay_unchanged != 0, args->overlay_filter_strength);
	// #2207: the client's exe basename tags its per-client capture trigger.
	comp_multi_weave_linux_set_capture_tag(ics->xc, (const char *)ics->input_exe_basename);
	// ADR-047 Amendment 10: the head's two slots (the per-client mc has no xsysd).
	ipc_weave_set_head_modes(ics);
#elif defined(XRT_OS_ANDROID)
	// v14/v15: same per-submit hints for the Android weave (2D under the lens).
	comp_multi_weave_android_set_overlay_hints(ics->xc, args->overlay_unchanged != 0,
	                                           args->overlay_filter_strength);
	// #2501: the client's package name (from its uid) tags its capture trigger.
	comp_multi_weave_android_set_capture_uid(ics->xc, ics->peer_uid);
#elif defined(XRT_OS_MACOS)
	// #2470: the client's exe basename tags its per-client capture trigger (the #2207 twin).
	comp_multi_weave_macos_set_capture_tag(ics->xc, (const char *)ics->input_exe_basename);
	// ADR-047 Amendment 10: the head's two slots (the per-client mc has no xsysd).
	ipc_weave_set_head_modes(ics);
#endif
	bool ok = comp_multi_weave_submit(                        //
	    ics->xc, handles[0],                                    //
	    args->rect_x, args->rect_y, args->rect_w, args->rect_h, //
	    args->rect_count, args->rect_count > 0 ? rects : NULL,  //
	    overlay_handle, args->weave_frame_first != 0,           //
	    layout.view_count > 0 ? &layout : NULL,                 //
	    args->flat_rect_count,                                  //
	    args->flat_rect_count > 0 ? flat_rects : NULL,           //
	    &w, &h, &fv, &eyes);
	if (!ok) {
		// Transient engine refusal, not a dead pipe (browser#103).
		return XRT_ERROR_WEAVE_REFUSED;
	}
	*out_have_output = true;
	*out_width = w;
	*out_height = h;
	*out_fence_value = fv;
	*out_eyes = eyes;
#if defined(XRT_OS_ANDROID)
	// v23: the display time published to the DP for this weave, and the next submit's.
	comp_multi_weave_android_get_display_time(ics->xc, out_display_time);
#elif defined(XRT_OS_LINUX_DESKTOP)
	// v23: the same on the desktop-Linux engine (the OPAQUE_FD stage-A submit).
	comp_multi_weave_linux_get_display_time(ics->xc, out_display_time);
#endif
	// Stereo camera A2: this uid presents woven 3D (the front-camera gate).
	ics->last_weave_ns = (int64_t)os_monotonic_get_ns();
	return XRT_SUCCESS;
#else
	// No weave engine in this build (e.g. desktop Linux until #1699 R2). The
	// handles are still ours: on an fd platform they are live descriptors the
	// kernel installed in this process, so refusing without closing them leaks
	// one per submit — a present-owner retrying every frame exhausts the fd table.
	(void)args;
	weave_submit_release_handles(handles, handle_count);
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

/*
 *
 * XR_DXR_cursor_depth v8 (ADR-046 Amendment 4): the weave-rect cursor. The
 * request is staged for the NEXT weave_submit on this connection (one
 * connection = one thread, so the submit that follows is the one it belongs
 * to); the state reports what that submit drew. Only a caller that chained
 * XrCursorDepthWeaveRequestDXR sends any of these (ADR-046 section 0).
 *
 */

static_assert(sizeof(struct ipc_weave_cursor_request_msg) <= IPC_BUF_SIZE,
              "weave_cursor_request message exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_weave_cursor_request(volatile struct ipc_client_state *ics, const struct xrt_weave_cursor_request *req)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_present_owner(ics, "weave_cursor_request");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
	if (req->rect_count > XRT_WEAVE_CURSOR_MAX_RECTS) {
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	comp_d3d11_service_weave_set_cursor_request(ics->xc, req);
	return XRT_SUCCESS;
#elif (defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)) && defined(COMP_MULTI_HAVE_WEAVE)
	// Spec v10 (ADR-046 Amendment 6): the POSIX weave engines draw it.
	comp_multi_weave_set_cursor_request(ics->xc, req);
	return XRT_SUCCESS;
#else
	// No weave-rect cursor drawer on this platform (Android: touch first, no
	// hover cursor): the request is accepted and ignored, the state reports
	// nothing drawn, the caller keeps its fallback.
	return XRT_SUCCESS;
#endif
}

/*
 *
 * XR_DXR_weave v21: present feedback. A present-owner reports when earlier
 * woven frames of this session were presented; the Android, Windows D3D11
 * service (v22) and desktop-Linux weave engines turn that into the #206
 * weave->scanout horizon they publish to their display processor. Applied at
 * once (it describes EARLIER submits, so there is nothing to stage). Only a
 * caller that chained XrWeaveSubmitPresentFeedbackDXR sends it. Every other
 * platform's engine (macOS) has no use for it: accepted, ignored.
 *
 */

xrt_result_t
ipc_handle_weave_present_feedback(volatile struct ipc_client_state *ics,
                                  const struct xrt_weave_present_feedback *feedback)
{
	IPC_TRACE_MARKER();
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Also sent by the runtime's own client library for a session that presents
	// its woven frames itself (ADR-029 client-presents): any class may report,
	// and a report only ever times the caller's own session.
#else
	xrt_result_t auth = require_present_owner(ics, "weave_present_feedback");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
#endif
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
	if (feedback->entry_count > XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES) {
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
#if defined(XRT_OS_ANDROID) && defined(COMP_MULTI_HAVE_WEAVE)
	comp_multi_weave_android_note_ipc(ics->xc, COMP_WEAVE_IPC_PRESENT_FEEDBACK); // stage trace
	comp_multi_weave_android_present_feedback(ics->xc, feedback);
#elif defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ics->server != NULL && comp_d3d11_service_is_d3d11_service(ics->server->xsysc)) {
		comp_d3d11_service_weave_present_feedback(ics->xc, feedback);
	}
#elif defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_HAVE_WEAVE)
	// Desktop Linux (the browser presents the woven dma-buf itself): present
	// times are CLOCK_MONOTONIC ns of the first pixel (wp_presentation
	// `presented`, VK_EXT_present_timing IMAGE_FIRST_PIXEL_OUT).
	comp_multi_weave_linux_present_feedback(ics->xc, feedback);
#endif
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_weave_cursor_sprite_texture(volatile struct ipc_client_state *ics,
                                       const struct xrt_weave_cursor_sprite_texture *info,
                                       const xrt_graphics_buffer_handle_t *handles,
                                       uint32_t handle_count)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_present_owner(ics, "weave_cursor_sprite_texture");
	if (auth != XRT_SUCCESS || ics->xc == NULL || handle_count < 1) {
		weave_submit_release_handles(handles, handle_count);
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
		for (uint32_t i = 0; i < handle_count; i++) {
			if (handles[i] != NULL && ((size_t)handles[i] & 1) == 0) {
				CloseHandle(handles[i]); // an NT handle duplicated into us
			}
		}
#endif
		return auth != XRT_SUCCESS ? auth
		                           : (ics->xc == NULL ? XRT_ERROR_IPC_SESSION_NOT_CREATED : XRT_ERROR_IPC_FAILURE);
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	xrt_graphics_buffer_handle_t h = handles[0];
	bool is_dxgi = false;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	if ((size_t)h & 1) {
		h = (HANDLE)((size_t)h - 1);
		is_dxgi = true;
	}
	for (uint32_t i = 1; i < handle_count; i++) {
		if (handles[i] != NULL && ((size_t)handles[i] & 1) == 0) {
			CloseHandle(handles[i]);
		}
	}
#endif
	// The compositor takes ownership of h (closes it once imported or replaced).
	comp_d3d11_service_weave_set_cursor_sprite_texture(ics->xc, h, is_dxgi, info);
	return XRT_SUCCESS;
#elif defined(XRT_OS_MACOS) && defined(COMP_MULTI_HAVE_WEAVE)
	// Spec v10: an IOSurface. Its pixels are read now; the received reference
	// is dropped like every other received handle.
	comp_multi_weave_macos_set_cursor_sprite(ics->xc, handles[0], info);
	weave_submit_release_handles(handles, handle_count);
	return XRT_SUCCESS;
#elif defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_HAVE_WEAVE)
	// Spec v10: a same-driver OPAQUE_FD (a dma-buf comes with its descriptor,
	// through weave_cursor_sprite_dmabuf). The engine owns handles[0] from here.
	comp_multi_weave_linux_set_cursor_sprite(ics->xc, handles[0], NULL, info);
	if (handle_count > 1) {
		weave_submit_release_handles(handles + 1, handle_count - 1);
	}
	return XRT_SUCCESS;
#else
	(void)info;
	weave_submit_release_handles(handles, handle_count);
	return XRT_SUCCESS;
#endif
}

#if defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_HAVE_WEAVE)
static bool
weave_unpack_dmabuf(const struct ipc_weave_dmabuf *src, int fd, struct xrt_weave_dmabuf_desc *dst);
#endif

/*
 * XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the TEXTURE sprite carrier as
 * a dma-buf (desktop Linux) - the fd in handles[0] and what it is. Every other
 * platform accepts and ignores it (and closes what it was sent).
 */
xrt_result_t
ipc_handle_weave_cursor_sprite_dmabuf(volatile struct ipc_client_state *ics,
                                      const struct xrt_weave_cursor_sprite_texture *info,
                                      const struct ipc_weave_dmabuf *dmabuf,
                                      const xrt_graphics_buffer_handle_t *handles,
                                      uint32_t handle_count)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_present_owner(ics, "weave_cursor_sprite_dmabuf");
	if (auth != XRT_SUCCESS || ics->xc == NULL || handle_count < 1) {
		weave_submit_release_handles(handles, handle_count);
		return auth != XRT_SUCCESS
		           ? auth
		           : (ics->xc == NULL ? XRT_ERROR_IPC_SESSION_NOT_CREATED : XRT_ERROR_IPC_FAILURE);
	}
#if defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_HAVE_WEAVE)
	struct xrt_weave_dmabuf_desc desc;
	if (!weave_unpack_dmabuf(dmabuf, handles[0], &desc) || info->width == 0 || info->height == 0 ||
	    info->width > 256 || info->height > 256 || desc.width < info->width || desc.height < info->height) {
		weave_submit_release_handles(handles, handle_count);
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
	// The engine owns handles[0] from here.
	comp_multi_weave_linux_set_cursor_sprite(ics->xc, handles[0], &desc, info);
	if (handle_count > 1) {
		weave_submit_release_handles(handles + 1, handle_count - 1);
	}
	return XRT_SUCCESS;
#else
	(void)info;
	(void)dmabuf;
	weave_submit_release_handles(handles, handle_count);
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	for (uint32_t i = 0; i < handle_count; i++) {
		if (handles[i] != NULL && ((size_t)handles[i] & 1) == 0) {
			CloseHandle(handles[i]); // an NT handle duplicated into us
		}
	}
#endif
	return XRT_SUCCESS;
#endif
}

xrt_result_t
ipc_handle_weave_cursor_state(volatile struct ipc_client_state *ics, struct xrt_weave_cursor_state *out_state)
{
	IPC_TRACE_MARKER();
	U_ZERO(out_state);
	xrt_result_t auth = require_present_owner(ics, "weave_cursor_state");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	comp_d3d11_service_weave_get_cursor_state(ics->xc, out_state);
#elif (defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)) && defined(COMP_MULTI_HAVE_WEAVE)
	comp_multi_weave_get_cursor_state(ics->xc, out_state);
#endif
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_weave_get_output(volatile struct ipc_client_state *ics,
                            bool *out_have_output,
                            uint32_t *out_width,
                            uint32_t *out_height,
                            uint32_t max_handle_count,
                            xrt_graphics_buffer_handle_t *out_handles,
                            uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_output = false;
	xrt_result_t auth = require_present_owner(ics, "weave_get_output");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	*out_width = 0;
	*out_height = 0;
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	xrt_graphics_buffer_handle_t h = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	uint32_t w = 0, ht = 0;
	if (comp_d3d11_service_weave_export_output(ics->xc, &h, &w, &ht)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_output = true;
		*out_width = w;
		*out_height = ht;
	}
#elif defined(COMP_MULTI_HAVE_WEAVE)
	xrt_graphics_buffer_handle_t h = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	uint32_t w = 0, ht = 0;
	if (comp_multi_weave_export_output(ics->xc, &h, &w, &ht)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_output = true;
		*out_width = w;
		*out_height = ht;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_weave_get_input_fence(volatile struct ipc_client_state *ics,
                                 bool *out_have_fence,
                                 uint32_t max_handle_count,
                                 xrt_graphics_sync_handle_t *out_handles,
                                 uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_fence = false;
	xrt_result_t auth = require_present_owner(ics, "weave_get_input_fence");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	if (comp_d3d11_service_weave_export_input_fence(ics->xc, &h)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_fence = true;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_weave_get_fence(volatile struct ipc_client_state *ics,
                           bool *out_have_fence,
                           uint32_t max_handle_count,
                           xrt_graphics_sync_handle_t *out_handles,
                           uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_fence = false;
	xrt_result_t auth = require_present_owner(ics, "weave_get_fence");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	*out_handle_count = 0;

	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	if (comp_d3d11_service_weave_export_fence(ics->xc, &h)) {
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_fence = true;
	}
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

/*
 * XR_DXR_weave v10 (#1699): the desktop-Linux dma-buf calls.
 *
 * Ownership, end to end (fds only; nothing here is shared memory):
 *
 *   in_handles[*]  received by SCM_RIGHTS = new fds owned by THIS handler. They
 *                  pass to comp_multi_weave_submit_dmabuf, which owns them from
 *                  the call on (xrt_weave_dmabuf.h: import consumes, cache hit or
 *                  failure closes). Every return BEFORE that call closes them
 *                  (weave_submit_release_handles).
 *   release fence  a fresh fd the engine returns per frame, owned by this
 *                  handler; sent as the reply's out handle (the client gets its
 *                  own copy) and parked in ics->weave_deferred_close_fds, closed
 *                  by the next dma-buf weave call or client teardown.
 *   output fd      one dup per comp_multi_weave_export_output_dmabuf call, owned
 *                  by this handler; same send-then-park rule.
 */
#ifdef XRT_OS_LINUX // desktop Linux (v10) + Android (v20)
void
ipc_server_client_weave_flush_deferred_fds(volatile struct ipc_client_state *ics)
{
	uint32_t n = ics->weave_deferred_close_count;
	if (n > ARRAY_SIZE(ics->weave_deferred_close_fds)) {
		n = ARRAY_SIZE(ics->weave_deferred_close_fds);
	}
	for (uint32_t i = 0; i < n; i++) {
		int fd = ics->weave_deferred_close_fds[i];
		if (fd >= 0) {
			close(fd);
		}
		ics->weave_deferred_close_fds[i] = -1;
	}
	ics->weave_deferred_close_count = 0;
}

#if defined(COMP_MULTI_HAVE_WEAVE)
//! Park @p fd to be closed once the reply carrying it is sent. The slots are
//! drained at the top of every dma-buf weave call, so at most two are ever live
//! (one release fence + one output dup); if that invariant ever breaks, close
//! the OLDEST now rather than leak — its reply went out calls ago.
static void
weave_defer_close(volatile struct ipc_client_state *ics, int fd)
{
	if (fd < 0) {
		return;
	}
	const uint32_t cap = ARRAY_SIZE(ics->weave_deferred_close_fds);
	if (ics->weave_deferred_close_count >= cap) {
		close(ics->weave_deferred_close_fds[0]);
		for (uint32_t i = 1; i < cap; i++) {
			ics->weave_deferred_close_fds[i - 1] = ics->weave_deferred_close_fds[i];
		}
		ics->weave_deferred_close_count = cap - 1;
	}
	ics->weave_deferred_close_fds[ics->weave_deferred_close_count++] = fd;
}
#endif // COMP_MULTI_HAVE_WEAVE
#endif // XRT_OS_LINUX

#if defined(XRT_OS_LINUX_DESKTOP) && defined(COMP_MULTI_HAVE_WEAVE)
//! DRM_FORMAT_MOD_INVALID, spelled out so the IPC server needs no libdrm header.
#define WEAVE_DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL

//! Wire POD + received fd -> the engine's descriptor. False = malformed.
static bool
weave_unpack_dmabuf(const struct ipc_weave_dmabuf *src, int fd, struct xrt_weave_dmabuf_desc *dst)
{
	if (fd < 0 || src->width == 0 || src->height == 0 || src->drm_fourcc == 0 ||
	    src->drm_modifier == WEAVE_DRM_FORMAT_MOD_INVALID || src->plane_count == 0 ||
	    src->plane_count > IPC_WEAVE_DMABUF_MAX_PLANES || src->plane_count > XRT_WEAVE_DMABUF_MAX_PLANES) {
		return false;
	}
	U_ZERO(dst);
	dst->fd = fd;
	dst->width = src->width;
	dst->height = src->height;
	dst->drm_fourcc = src->drm_fourcc;
	dst->drm_modifier = src->drm_modifier;
	dst->plane_count = src->plane_count;
	for (uint32_t i = 0; i < src->plane_count; i++) {
		dst->offsets[i] = src->offsets[i];
		dst->strides[i] = src->strides[i];
	}
	dst->buffer_id = src->buffer_id;
	return true;
}
#endif // XRT_OS_LINUX_DESKTOP && COMP_MULTI_HAVE_WEAVE

// The dma-buf submit is the largest message on the wire; keep it honest.
static_assert(sizeof(struct ipc_weave_submit_dmabuf_msg) <= IPC_BUF_SIZE,
              "weave_submit_dmabuf message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_submit_msg) <= IPC_BUF_SIZE, "weave_submit message exceeds IPC_BUF_SIZE");
// v12 (browser-pvt#180): the per-frame origin appended to the dma-buf submit
// reply. Its layout is part of the wire; pin it.
static_assert(sizeof(struct ipc_weave_woven_origin) == 40, "ipc_weave_woven_origin layout changed");
static_assert(sizeof(struct ipc_weave_submit_dmabuf_reply) <= IPC_BUF_SIZE,
              "weave_submit_dmabuf reply exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_weave_submit_dmabuf(volatile struct ipc_client_state *ics,
                               const struct ipc_arg_weave_submit *args,
                               const struct ipc_arg_weave_dmabuf *dmabuf,
                               bool *out_have_output,
                               uint32_t *out_width,
                               uint32_t *out_height,
                               uint64_t *out_fence_value,
                               struct xrt_eye_positions *out_eyes,
                               struct ipc_weave_woven_origin *out_origin,
                               struct xrt_weave_display_time *out_display_time,
                               uint32_t max_release_fence_count,
                               xrt_graphics_sync_handle_t *out_release_fences,
                               uint32_t *out_release_fence_count,
                               const xrt_graphics_buffer_handle_t *handles,
                               uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_fence_value = 0;
	U_ZERO(out_eyes);
	U_ZERO(out_origin);
	// v23: no predicted display time unless the engine published one for this weave.
	U_ZERO(out_display_time);
	*out_release_fence_count = 0;

#ifdef XRT_OS_LINUX_DESKTOP
	// The previous dma-buf reply is on the wire by now: drop what it carried.
	ipc_server_client_weave_flush_deferred_fds(ics);
#endif

	xrt_result_t auth = require_present_owner(ics, "weave_submit_dmabuf");
	if (auth != XRT_SUCCESS) {
		weave_submit_release_handles(handles, handle_count);
		return auth;
	}
	if (ics->xc == NULL) {
		weave_submit_release_handles(handles, handle_count);
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_LINUX_DESKTOP)
	// The wire is not trusted: every bound is re-checked, and every malformed
	// request still closes what it was sent.
	const uint32_t expect_handles =
	    1u + (args->have_overlay ? 1u : 0u) + (dmabuf->acquire_fence_slot != 0 ? 1u : 0u);
	bool bad = handle_count != expect_handles || max_release_fence_count < 1 ||
	           args->rect_count > IPC_WEAVE_SUBMIT_RECTS_MAX ||
	           args->flat_rect_count > IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX ||
	           (dmabuf->acquire_fence_slot != 0 && dmabuf->acquire_fence_slot != expect_handles - 1u);

	struct xrt_weave_dmabuf_desc in_desc;
	struct xrt_weave_dmabuf_desc overlay_desc;
	if (!bad) {
		bad = !weave_unpack_dmabuf(&dmabuf->input, handles[0], &in_desc);
	}
	if (!bad && args->have_overlay) {
		bad = !weave_unpack_dmabuf(&dmabuf->overlay, handles[1], &overlay_desc);
	}
	int acquire_fd = -1;
	if (!bad && dmabuf->acquire_fence_slot != 0) {
		acquire_fd = handles[dmabuf->acquire_fence_slot];
		bad = acquire_fd < 0;
	}

	struct xrt_weave_atlas_layout layout = {0};
	if (!bad && args->view_count > 0) {
		bad = args->tile_columns == 0 || args->tile_rows == 0 || args->content_view_w == 0 ||
		      args->content_view_h == 0 || args->view_count > XRT_MAX_VIEWS ||
		      args->view_count != args->tile_columns * args->tile_rows;
		layout.view_count = args->view_count;
		layout.tile_columns = args->tile_columns;
		layout.tile_rows = args->tile_rows;
		layout.content_view_w = args->content_view_w;
		layout.content_view_h = args->content_view_h;
	}
	if (bad) {
		weave_submit_release_handles(handles, handle_count);
		return XRT_ERROR_IPC_FAILURE;
	}

	struct xrt_rect rects[IPC_WEAVE_SUBMIT_RECTS_MAX];
	for (uint32_t i = 0; i < args->rect_count; i++) {
		rects[i].offset.w = args->rects[i].x; // xrt_offset fields are named w/h
		rects[i].offset.h = args->rects[i].y;
		rects[i].extent.w = (int)args->rects[i].w;
		rects[i].extent.h = (int)args->rects[i].h;
	}
	struct xrt_rect flat_rects[IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX];
	for (uint32_t i = 0; i < args->flat_rect_count; i++) {
		flat_rects[i].offset.w = args->flat_rects[i].x;
		flat_rects[i].offset.h = args->flat_rects[i].y;
		flat_rects[i].extent.w = (int)args->flat_rects[i].w;
		flat_rects[i].extent.h = (int)args->flat_rects[i].h;
	}

	// From here on every received fd is the ENGINE's (xrt_weave_dmabuf.h), on
	// success and on refusal alike — nothing below may close them.
	int release_fd = -1;
	uint32_t w = 0, h = 0;
	uint64_t fv = 0;
	struct xrt_eye_positions eyes = {0};
	struct xrt_weave_woven_origin woven = {0};
	// v13: per submit — a submit without XrWeaveSubmitMonoIn2DDXR clears it.
	comp_multi_weave_linux_set_mono_in_2d(ics->xc, args->mono_in_2d != 0);
	// v14/v15: per submit, read only when the DP composites the overlay.
	comp_multi_weave_linux_set_overlay_hints(ics->xc, args->overlay_unchanged != 0, args->overlay_filter_strength);
	// #2207: the client's exe basename tags its per-client capture trigger.
	comp_multi_weave_linux_set_capture_tag(ics->xc, (const char *)ics->input_exe_basename);
	// ADR-047 Amendment 10: the head's two slots (the per-client mc has no xsysd).
	ipc_weave_set_head_modes(ics);
	bool ok = comp_multi_weave_submit_dmabuf(                   //
	    ics->xc, &in_desc,                                      //
	    args->have_overlay ? &overlay_desc : NULL,              //
	    acquire_fd,                                             //
	    args->rect_x, args->rect_y, args->rect_w, args->rect_h, //
	    args->rect_count, args->rect_count > 0 ? rects : NULL,  //
	    args->weave_frame_first != 0,                           //
	    layout.view_count > 0 ? &layout : NULL,                 //
	    args->flat_rect_count,                                  //
	    args->flat_rect_count > 0 ? flat_rects : NULL,          //
	    &release_fd, &w, &h, &fv, &eyes, &woven);
	if (!ok) {
		// Transient engine refusal, not a dead pipe (browser#103). A refused
		// submit owes the caller no fence; never leak one an engine returned.
		if (release_fd >= 0) {
			close(release_fd);
		}
		return XRT_ERROR_WEAVE_REFUSED;
	}
	if (release_fd >= 0) {
		out_release_fences[0] = release_fd;
		*out_release_fence_count = 1;
		weave_defer_close(ics, release_fd); // closed after this reply is sent
	}
	*out_have_output = true;
	*out_width = w;
	*out_height = h;
	*out_fence_value = fv;
	*out_eyes = eyes;
	// v12 (browser-pvt#180): the origin THIS submit's weave used, field by
	// field onto the wire POD (never a byte copy between the two layouts).
	out_origin->serial = woven.serial;
	out_origin->valid = woven.valid ? 1u : 0u;
	out_origin->x = woven.x;
	out_origin->y = woven.y;
	out_origin->logical_valid = (woven.valid && woven.logical_valid) ? 1u : 0u;
	out_origin->logical_x = woven.logical_x;
	out_origin->logical_y = woven.logical_y;
	out_origin->logical_scale = woven.logical_scale;
	// v23: the display time published to the DP for this weave, and the next
	// submit's (from the caller's present feedback; valid 0 until it reports).
	comp_multi_weave_linux_get_display_time(ics->xc, out_display_time);
	return XRT_SUCCESS;
#else
	// No desktop-Linux weave engine in this build (every other platform, and
	// Linux with XRT_FEATURE_COMP_MULTI_WEAVE_LINUX off). The fds are still
	// live descriptors in this process — close them, or a present owner that
	// retries every frame exhausts the fd table.
	(void)args;
	(void)dmabuf;
	(void)max_release_fence_count;
	(void)out_release_fences;
	weave_submit_release_handles(handles, handle_count);
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

/*
 *
 * XR_DXR_weave v20: Android sync_file fences.
 *
 * Fd ownership, handler by handler:
 *
 *   weave_set_acquire_fence  the received fd is parked in
 *                  ics->weave_pending_acquire_fd (one slot: a newer one closes
 *                  the older) until the next weave_submit_sync takes it.
 *   weave_submit_sync  the parked acquire fd passes to the engine
 *                  (comp_multi_weave_android_set_sync), which owns it from then
 *                  on — imported into a semaphore, CPU-polled, or closed on a
 *                  refusal. The release fence the engine produces is owned by
 *                  this handler, sent as the reply's out handle and parked in
 *                  ics->weave_deferred_close_fds like the desktop-Linux one.
 *
 */

xrt_result_t
ipc_handle_weave_set_acquire_fence(volatile struct ipc_client_state *ics,
                                   const xrt_graphics_sync_handle_t *acquire_fences,
                                   const uint32_t acquire_fence_count)
{
	IPC_TRACE_MARKER();

#if defined(XRT_OS_ANDROID) && defined(COMP_MULTI_HAVE_WEAVE)
	// Every fd past the first is malformed; never leak one.
	for (uint32_t i = 1; i < acquire_fence_count; i++) {
		if (acquire_fences[i] >= 0) {
			close(acquire_fences[i]);
		}
	}
	int fd = acquire_fence_count >= 1 ? acquire_fences[0] : -1;
	xrt_result_t auth = require_present_owner(ics, "weave_set_acquire_fence");
	if (auth != XRT_SUCCESS || acquire_fence_count != 1 || fd < 0) {
		if (fd >= 0) {
			close(fd);
		}
		return auth != XRT_SUCCESS ? auth : XRT_ERROR_IPC_FAILURE;
	}
	if (ics->weave_have_pending_acquire && ics->weave_pending_acquire_fd >= 0) {
		close(ics->weave_pending_acquire_fd); // a submit that never came; the newer fence covers it
	}
	ics->weave_pending_acquire_fd = fd;
	ics->weave_have_pending_acquire = true;
	if (ics->xc != NULL) {
		comp_multi_weave_android_note_ipc(ics->xc, COMP_WEAVE_IPC_ACQUIRE_FENCE); // stage trace
	}
	return XRT_SUCCESS;
#else
	// Android only. On an fd platform the received descriptors are live in this
	// process; close them so a misbehaving client cannot exhaust the table.
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	for (uint32_t i = 0; i < acquire_fence_count; i++) {
		xrt_graphics_sync_handle_t h = acquire_fences[i];
		u_graphics_sync_unref(&h);
	}
#else
	(void)acquire_fences;
	(void)acquire_fence_count;
#endif
	(void)ics;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

xrt_result_t
ipc_handle_weave_submit_sync(volatile struct ipc_client_state *ics,
                             const struct ipc_arg_weave_submit *args,
                             uint32_t want_release_fence,
                             bool *out_have_output,
                             uint32_t *out_width,
                             uint32_t *out_height,
                             uint64_t *out_fence_value,
                             struct xrt_eye_positions *out_eyes,
                             uint32_t *out_segment_count,
                             uint32_t *out_lift_cursor_mask,
                             struct xrt_weave_display_time *out_display_time,
                             uint32_t max_release_fence_count,
                             xrt_graphics_sync_handle_t *out_release_fences,
                             uint32_t *out_release_fence_count,
                             const xrt_graphics_buffer_handle_t *handles,
                             const uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	*out_release_fence_count = 0;

#if defined(XRT_OS_ANDROID) && defined(COMP_MULTI_HAVE_WEAVE)
	// The previous v20 reply is on the wire by now: drop the fence it carried.
	ipc_server_client_weave_flush_deferred_fds(ics);

	int acquire_fd = -1;
	if (ics->weave_have_pending_acquire) {
		acquire_fd = ics->weave_pending_acquire_fd;
		ics->weave_have_pending_acquire = false;
		ics->weave_pending_acquire_fd = -1;
	}
	if (ics->xc != NULL) {
		// The engine owns acquire_fd from here, whatever the submit does.
		comp_multi_weave_android_set_sync(ics->xc, acquire_fd, want_release_fence != 0);
	} else if (acquire_fd >= 0) {
		close(acquire_fd);
	}

	// Everything else — auth, validation, the weave — is the v9 submit's,
	// byte for byte.
	// weave_submit_sync's reply carries no origin (Android has none to report).
	struct ipc_weave_woven_origin unused_origin;
	xrt_result_t xret = ipc_handle_weave_submit(ics, args, out_have_output, out_width, out_height, out_fence_value,
	                                            out_eyes, out_segment_count, out_lift_cursor_mask, &unused_origin,
	                                            out_display_time, handles, handle_count);

	// Always collect: also drops a sync request a refused submit never reached.
	int release_fd = ics->xc != NULL ? comp_multi_weave_android_take_sync_result(ics->xc) : -1;
	if (xret != XRT_SUCCESS || max_release_fence_count < 1) {
		if (release_fd >= 0) {
			close(release_fd); // a refused submit owes the caller no fence
		}
		return xret != XRT_SUCCESS ? xret : XRT_ERROR_IPC_FAILURE;
	}
	if (release_fd >= 0) {
		out_release_fences[0] = release_fd;
		*out_release_fence_count = 1;
		weave_defer_close(ics, release_fd); // closed after this reply is sent
	}
	return XRT_SUCCESS;
#else
	(void)args;
	(void)want_release_fence;
	(void)out_have_output;
	(void)out_width;
	(void)out_height;
	(void)out_fence_value;
	(void)out_eyes;
	(void)out_segment_count;
	(void)out_lift_cursor_mask;
	memset(out_display_time, 0, sizeof(*out_display_time));
	(void)max_release_fence_count;
	(void)out_release_fences;
	(void)ics;
	weave_submit_release_handles(handles, handle_count);
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

/*
 *
 * XR_DXR_weave v27 (ADR-067): several weave windows per session.
 *
 * The engines keep their per-window entry points; a client's weave calls act on
 * its CURRENT window, which weave_window_select and the window submits set. A
 * client that never names a window never gets here and is untouched.
 *
 */

static_assert(sizeof(struct xrt_weave_window_state) == 16, "xrt_weave_window_state layout changed");
static_assert(sizeof(struct xrt_weave_window_geometry) == 40, "xrt_weave_window_geometry layout changed");
static_assert(sizeof(struct ipc_weave_window_submit_msg) <= IPC_BUF_SIZE,
              "weave_window_submit message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_submit_reply) <= IPC_BUF_SIZE,
              "weave_window_submit reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_submit_dmabuf_msg) <= IPC_BUF_SIZE,
              "weave_window_submit_dmabuf message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_submit_dmabuf_reply) <= IPC_BUF_SIZE,
              "weave_window_submit_dmabuf reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_submit_sync_msg) <= IPC_BUF_SIZE,
              "weave_window_submit_sync message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_submit_sync_reply) <= IPC_BUF_SIZE,
              "weave_window_submit_sync reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_locate_views_msg) <= IPC_BUF_SIZE,
              "weave_window_locate_views message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_weave_window_locate_views_reply) <= IPC_BUF_SIZE,
              "weave_window_locate_views reply exceeds IPC_BUF_SIZE");

//! Drop what a window submit received but no engine will see, on every platform.
static void
weave_window_drop_handles(const xrt_graphics_buffer_handle_t *handles, uint32_t handle_count)
{
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	for (uint32_t i = 0; i < handle_count; i++) {
		// Low bit = a DXGI global handle: a name, not ours to close.
		if (handles[i] != NULL && handles[i] != INVALID_HANDLE_VALUE && ((size_t)handles[i] & 1) == 0) {
			CloseHandle(handles[i]);
		}
	}
#else
	weave_submit_release_handles(handles, handle_count);
#endif
}

//! May this client use window objects here at all?
static xrt_result_t
weave_window_check(volatile struct ipc_client_state *ics, const char *what)
{
	xrt_result_t auth = require_present_owner(ics, what);
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
#ifdef WEAVE_WINDOW_ENGINE
	return debug_get_bool_option_weave_multi_window() ? XRT_SUCCESS : XRT_ERROR_FEATURE_NOT_SUPPORTED;
#else
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

//! Check, then make @p window_id the client's current window.
static xrt_result_t
weave_window_make_current(volatile struct ipc_client_state *ics, uint32_t window_id, const char *what)
{
	xrt_result_t xret = weave_window_check(ics, what);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
#ifdef WEAVE_WINDOW_ENGINE
	if (window_id == 0 || !WEAVE_WINDOW_ENGINE(select)((struct xrt_compositor *)ics->xc, window_id)) {
		ipc_server_set_failure_detail(ics, "%s: no weave window %u", what, window_id);
		return XRT_ERROR_WEAVE_REFUSED;
	}
#else
	(void)window_id;
#endif
	return XRT_SUCCESS;
}

/*!
 * Turn the engine's answer to a window submit into the wire's: a window that
 * could not be woven is a successful reply that says so; every other refusal
 * keeps its result (XRT_ERROR_WEAVE_REFUSED = retry).
 */
static xrt_result_t
weave_window_submit_result(volatile struct ipc_client_state *ics,
                           uint32_t window_id,
                           xrt_result_t submit_xret,
                           struct xrt_weave_window_state *out_state)
{
	U_ZERO(out_state);
	if (submit_xret != XRT_SUCCESS && submit_xret != XRT_ERROR_WEAVE_REFUSED) {
		return submit_xret;
	}
#ifdef WEAVE_WINDOW_ENGINE
	struct xrt_weave_window_state state = {0};
	if (!WEAVE_WINDOW_ENGINE(get_state)((struct xrt_compositor *)ics->xc, window_id, &state)) {
		U_ZERO(&state);
	}
	if (submit_xret == XRT_SUCCESS) {
		state.state = XRT_WEAVE_WINDOW_STATE_WOVEN;
	} else if (state.state <= XRT_WEAVE_WINDOW_STATE_WOVEN) {
		return submit_xret; // refused, and not because of the window
	}
	*out_state = state;
	return XRT_SUCCESS;
#else
	(void)ics;
	(void)window_id;
	return submit_xret;
#endif
}

xrt_result_t
ipc_handle_weave_window_create(volatile struct ipc_client_state *ics,
                               uint64_t hwnd,
                               const struct xrt_weave_window_geometry *geometry,
                               uint32_t *out_window_id)
{
	IPC_TRACE_MARKER();

	*out_window_id = 0;
	xrt_result_t xret = weave_window_check(ics, "weave_window_create");
	if (xret != XRT_SUCCESS) {
		// Not PRESENT_OWNER was logged by the check. A create before the
		// session has a compositor had no line: once per client (two threads
		// that race here write it twice at worst).
		static uint32_t s_logged_client_id = 0;
		if (xret == XRT_ERROR_IPC_SESSION_NOT_CREATED && s_logged_client_id != ics->client_state.id) {
			s_logged_client_id = ics->client_state.id;
			IPC_WARN(ics->server,
			         "weave_window_create: refused - client %u (pid %ld) has no session compositor yet",
			         (uint32_t)ics->client_state.id, ics->peer_pid);
		}
		return xret;
	}

#ifdef WEAVE_WINDOW_ENGINE
	// The wire is not trusted: a scale the client would not have sent is "no
	// logical origin", an empty client area "no geometry" (as on a bind).
	struct xrt_weave_window_geometry g = *geometry;
	if (g.valid == 0 || g.client_w == 0 || g.client_h == 0) {
		U_ZERO(&g);
	}
	if (g.logical_valid != 0 && !(g.logical_scale > 0.0f && g.logical_scale <= 64.0f)) {
		g.logical_valid = 0;
	}

#ifdef XRT_OS_LINUX_DESKTOP
	// The desktop shell lists a window by its process: the client's own, the
	// one that opened its connection, and its parent (a multi-process
	// present-owner maps its windows from another process than it weaves in).
	const int32_t window_pids[3] = {(int32_t)ics->peer_pid, (int32_t)ics->opener_pid,
	                                (int32_t)ics->peer_parent_pid};
	comp_multi_weave_linux_set_window_pids((struct xrt_compositor *)ics->xc, window_pids, 3);
#endif

	uint32_t id = 0;
	xret = WEAVE_WINDOW_ENGINE(create)((struct xrt_compositor *)ics->xc, hwnd, &g, &id);
	if (xret != XRT_SUCCESS) {
		ipc_server_set_failure_detail(ics, "the weave engine refused another window");
		return xret;
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (hwnd != 0 && comp_d3d11_service_weave_window_select((struct xrt_compositor *)ics->xc, id)) {
		weave_offer_screens(ics);
	}
#endif
	*out_window_id = id;
	return XRT_SUCCESS;
#else
	(void)hwnd;
	(void)geometry;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

xrt_result_t
ipc_handle_weave_window_destroy(volatile struct ipc_client_state *ics, uint32_t window_id)
{
	IPC_TRACE_MARKER();

	xrt_result_t xret = weave_window_check(ics, "weave_window_destroy");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
#ifdef WEAVE_WINDOW_ENGINE
	return WEAVE_WINDOW_ENGINE(destroy)((struct xrt_compositor *)ics->xc, window_id);
#else
	(void)window_id;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

xrt_result_t
ipc_handle_weave_window_select(volatile struct ipc_client_state *ics, uint32_t window_id)
{
	IPC_TRACE_MARKER();

	return weave_window_make_current(ics, window_id, "weave_window_select");
}

xrt_result_t
ipc_handle_weave_window_submit_empty(volatile struct ipc_client_state *ics,
                                     uint32_t window_id,
                                     struct xrt_weave_window_state *out_window_state)
{
	IPC_TRACE_MARKER();

	U_ZERO(out_window_state);
	xrt_result_t xret = weave_window_make_current(ics, window_id, "weave_window_submit_empty");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
#ifdef WEAVE_WINDOW_ENGINE
	struct xrt_compositor *xc = (struct xrt_compositor *)ics->xc;
	if (!WEAVE_WINDOW_ENGINE(submit_empty)(xc, window_id) ||
	    !WEAVE_WINDOW_ENGINE(get_state)(xc, window_id, out_window_state)) {
		U_ZERO(out_window_state);
		return XRT_ERROR_WEAVE_REFUSED;
	}
#endif
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_weave_window_submit(volatile struct ipc_client_state *ics,
                               uint32_t window_id,
                               const struct ipc_arg_weave_submit *args,
                               bool *out_have_output,
                               uint32_t *out_width,
                               uint32_t *out_height,
                               uint64_t *out_fence_value,
                               struct xrt_eye_positions *out_eyes,
                               uint32_t *out_segment_count,
                               uint32_t *out_lift_cursor_mask,
                               struct ipc_weave_woven_origin *out_origin,
                               struct xrt_weave_display_time *out_display_time,
                               struct xrt_weave_window_state *out_window_state,
                               const xrt_graphics_buffer_handle_t *handles,
                               uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	U_ZERO(out_window_state);
	xrt_result_t xret = weave_window_make_current(ics, window_id, "weave_window_submit");
	if (xret == XRT_SUCCESS && args->rect_count == 0) {
		xret = XRT_ERROR_IPC_FAILURE; // 0 = the single-rect layout, which windows do not have
	}
	if (xret != XRT_SUCCESS) {
		weave_window_drop_handles(handles, handle_count);
		return xret;
	}
	xret = ipc_handle_weave_submit(ics, args, out_have_output, out_width, out_height, out_fence_value, out_eyes,
	                               out_segment_count, out_lift_cursor_mask, out_origin, out_display_time, handles,
	                               handle_count);
	return weave_window_submit_result(ics, window_id, xret, out_window_state);
}

xrt_result_t
ipc_handle_weave_window_submit_dmabuf(volatile struct ipc_client_state *ics,
                                      uint32_t window_id,
                                      const struct ipc_arg_weave_submit *args,
                                      const struct ipc_arg_weave_dmabuf *dmabuf,
                                      bool *out_have_output,
                                      uint32_t *out_width,
                                      uint32_t *out_height,
                                      uint64_t *out_fence_value,
                                      struct xrt_eye_positions *out_eyes,
                                      struct ipc_weave_woven_origin *out_origin,
                                      struct xrt_weave_display_time *out_display_time,
                                      struct xrt_weave_window_state *out_window_state,
                                      uint32_t max_release_fence_count,
                                      xrt_graphics_sync_handle_t *out_release_fences,
                                      uint32_t *out_release_fence_count,
                                      const xrt_graphics_buffer_handle_t *handles,
                                      uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	U_ZERO(out_window_state);
	*out_release_fence_count = 0;
	xrt_result_t xret = weave_window_make_current(ics, window_id, "weave_window_submit_dmabuf");
	if (xret == XRT_SUCCESS && args->rect_count == 0) {
		xret = XRT_ERROR_IPC_FAILURE;
	}
	if (xret != XRT_SUCCESS) {
		weave_window_drop_handles(handles, handle_count);
		return xret;
	}
	xret = ipc_handle_weave_submit_dmabuf(ics, args, dmabuf, out_have_output, out_width, out_height,
	                                      out_fence_value, out_eyes, out_origin, out_display_time,
	                                      max_release_fence_count, out_release_fences, out_release_fence_count,
	                                      handles, handle_count);
	return weave_window_submit_result(ics, window_id, xret, out_window_state);
}

xrt_result_t
ipc_handle_weave_window_submit_sync(volatile struct ipc_client_state *ics,
                                    uint32_t window_id,
                                    const struct ipc_arg_weave_submit *args,
                                    uint32_t want_release_fence,
                                    bool *out_have_output,
                                    uint32_t *out_width,
                                    uint32_t *out_height,
                                    uint64_t *out_fence_value,
                                    struct xrt_eye_positions *out_eyes,
                                    uint32_t *out_segment_count,
                                    uint32_t *out_lift_cursor_mask,
                                    struct xrt_weave_display_time *out_display_time,
                                    struct xrt_weave_window_state *out_window_state,
                                    uint32_t max_release_fence_count,
                                    xrt_graphics_sync_handle_t *out_release_fences,
                                    uint32_t *out_release_fence_count,
                                    const xrt_graphics_buffer_handle_t *handles,
                                    uint32_t handle_count)
{
	IPC_TRACE_MARKER();

	U_ZERO(out_window_state);
	*out_release_fence_count = 0;
	xrt_result_t xret = weave_window_make_current(ics, window_id, "weave_window_submit_sync");
	if (xret == XRT_SUCCESS && args->rect_count == 0) {
		xret = XRT_ERROR_IPC_FAILURE;
	}
	if (xret != XRT_SUCCESS) {
		// An acquire fence parked for this submit stays parked: the next one
		// replaces it, and the session's end closes it.
		weave_window_drop_handles(handles, handle_count);
		return xret;
	}
	xret = ipc_handle_weave_submit_sync(ics, args, want_release_fence, out_have_output, out_width, out_height,
	                                    out_fence_value, out_eyes, out_segment_count, out_lift_cursor_mask,
	                                    out_display_time, max_release_fence_count, out_release_fences,
	                                    out_release_fence_count, handles, handle_count);
	return weave_window_submit_result(ics, window_id, xret, out_window_state);
}

xrt_result_t
ipc_handle_weave_get_output_dmabuf(volatile struct ipc_client_state *ics,
                                   bool *out_have_output,
                                   struct ipc_weave_dmabuf_output *out_desc,
                                   uint32_t max_handle_count,
                                   xrt_graphics_buffer_handle_t *out_handles,
                                   uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();

	*out_have_output = false;
	U_ZERO(out_desc);
	*out_handle_count = 0;

#ifdef XRT_OS_LINUX_DESKTOP
	ipc_server_client_weave_flush_deferred_fds(ics);
#endif

	xrt_result_t auth = require_present_owner(ics, "weave_get_output_dmabuf");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->xc == NULL || max_handle_count < 1) {
		return XRT_SUCCESS;
	}

#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_LINUX_DESKTOP)
	struct xrt_weave_dmabuf_output_desc d;
	U_ZERO(&d);
	d.fd = -1;
	if (!comp_multi_weave_export_output_dmabuf(ics->xc, &d)) {
		if (d.fd >= 0) {
			close(d.fd); // defensive: a refusal hands nothing out
		}
		return XRT_SUCCESS; // designed "nothing yet" (#1427), not an error
	}
	if (d.fd < 0 || d.plane_count == 0 || d.plane_count > IPC_WEAVE_DMABUF_MAX_PLANES) {
		if (d.fd >= 0) {
			close(d.fd);
		}
		return XRT_SUCCESS;
	}
	out_desc->drm_modifier = d.drm_modifier;
	out_desc->size = d.size;
	out_desc->width = d.width;
	out_desc->height = d.height;
	out_desc->drm_fourcc = d.drm_fourcc;
	out_desc->plane_count = d.plane_count;
	for (uint32_t i = 0; i < d.plane_count; i++) {
		out_desc->offsets[i] = d.offsets[i];
		out_desc->strides[i] = d.strides[i];
	}
	out_handles[0] = d.fd;
	*out_handle_count = 1;
	*out_have_output = true;
	weave_defer_close(ics, d.fd); // the dup is ours; the client gets its own copy
#else
	(void)out_handles;
#endif

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_weave_snap_window_rect(volatile struct ipc_client_state *ics,
                                  int32_t origin_x,
                                  int32_t origin_y,
                                  int32_t target_x,
                                  int32_t target_y,
                                  bool *out_snapped,
                                  int32_t *out_snapped_x,
                                  int32_t *out_snapped_y)
{
	IPC_TRACE_MARKER();

	xrt_result_t auth = require_present_owner(ics, "weave_snap_window_rect");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	// Default = no-op snap (the caller keeps its proposed target).
	*out_snapped = false;
	*out_snapped_x = target_x;
	*out_snapped_y = target_y;

	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	int32_t sx = target_x, sy = target_y;
	if (comp_d3d11_service_weave_snap_window_rect(ics->xc, origin_x, origin_y, target_x, target_y, &sx, &sy)) {
		*out_snapped = true;
		*out_snapped_x = sx;
		*out_snapped_y = sy;
	}
	return XRT_SUCCESS;
#elif defined(COMP_MULTI_HAVE_WEAVE)
	// The weave engine owns the service-side display processor, so the snap
	// routes through it: its xrt_display_processor_vk's snap_window_rect slot
	// (the same slot the in-process vk_native compositor uses). Identity on
	// Android; on desktop Linux it is the real snap through the weave engine's
	// own DP (#1699 R2); on macOS the Metal backend routes it to the Metal DP's
	// snap slot (ADR-050; the vk backend stays identity). Identity until the
	// first submit has brought that DP up.
	int32_t sx = target_x, sy = target_y;
	if (comp_multi_weave_snap_window_rect(ics->xc, origin_x, origin_y, target_x, target_y, &sx, &sy)) {
		*out_snapped = true;
		*out_snapped_x = sx;
		*out_snapped_y = sy;
	}
	return XRT_SUCCESS;
#else
	(void)origin_x;
	(void)origin_y;
	return XRT_SUCCESS;
#endif
}

/*
 * Window-drag phase snap for an ordinary session client (class APP): a handle
 * app on the IPC path whose own window the service presents into. The app's
 * runtime subclasses that window and asks here from inside its move loop. Read
 * only — it changes no service state — and it answers only for the caller's own
 * session. `never` tells the caller to stop asking for the rest of the session
 * (a class that snaps by other means or has no window of its own, or a build
 * with no service compositor that could answer); a plain "not snapped" can
 * change with focus and is asked again on the next drag step.
 */
xrt_result_t
ipc_handle_compositor_snap_window_rect(volatile struct ipc_client_state *ics,
                                       int32_t origin_x,
                                       int32_t origin_y,
                                       int32_t target_x,
                                       int32_t target_y,
                                       bool *out_snapped,
                                       int32_t *out_snapped_x,
                                       int32_t *out_snapped_y,
                                       bool *out_never)
{
	IPC_TRACE_MARKER();

	// Default = no-op snap (the caller keeps its proposed target).
	*out_snapped = false;
	*out_snapped_x = target_x;
	*out_snapped_y = target_y;
	*out_never = false;

	// A present-owner snaps through weave_snap_window_rect; a controller, a
	// relay or a diagnostic client has no window the service presents into.
	if (ics->client_state.client_class != XRT_CLIENT_CLASS_APP) {
		*out_never = true;
		return XRT_SUCCESS;
	}
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	int32_t sx = target_x, sy = target_y;
	if (comp_d3d11_service_app_snap_window_rect(ics->xc, origin_x, origin_y, target_x, target_y, &sx, &sy)) {
		*out_snapped = true;
		*out_snapped_x = sx;
		*out_snapped_y = sy;
	}
	return XRT_SUCCESS;
#else
	(void)origin_x;
	(void)origin_y;
	*out_never = true;
	return XRT_SUCCESS;
#endif
}

/*
 * XR_DXR_weave v11 (#1723): the per-point snap above, looped HERE, next to the
 * display processor, so a drag-lattice probe costs the client one round trip
 * instead of one per point. No new DP slot: each arm loops exactly the
 * per-point function its weave_snap_window_rect arm calls.
 */
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
static bool
grid_point_d3d11_service(void *userdata,
                         int32_t origin_x,
                         int32_t origin_y,
                         int32_t target_x,
                         int32_t target_y,
                         int32_t *out_x,
                         int32_t *out_y)
{
	// The D3D11 helper leaves the outputs alone on false; u_snap_grid ignores
	// them then (a false return is the decline).
	return comp_d3d11_service_weave_snap_window_rect((struct xrt_compositor *)userdata, origin_x, origin_y,
	                                                 target_x, target_y, out_x, out_y);
}
#elif defined(COMP_MULTI_HAVE_WEAVE)
static bool
grid_point_comp_multi(void *userdata,
                      int32_t origin_x,
                      int32_t origin_y,
                      int32_t target_x,
                      int32_t target_y,
                      int32_t *out_x,
                      int32_t *out_y)
{
	return comp_multi_weave_snap_window_rect((struct xrt_compositor *)userdata, origin_x, origin_y, target_x,
	                                         target_y, out_x, out_y);
}
#endif

/*!
 * Varlen reply: struct ipc_weave_snap_window_grid_reply {result, declined,
 * point_count}, then — only when result is XRT_SUCCESS — point_count
 * {int8 dx, int8 dy} pairs (u_snap_grid.h encoding) in ONE send. Every
 * rejection is carried in reply.result over a healthy pipe; only a failed send
 * is returned (which drops the connection, as for any varlen call).
 */
xrt_result_t
ipc_handle_weave_snap_window_grid(volatile struct ipc_client_state *ics,
                                  int32_t origin_x,
                                  int32_t origin_y,
                                  int32_t first_x,
                                  int32_t first_y,
                                  int32_t step_x,
                                  int32_t step_y,
                                  uint32_t count_x,
                                  uint32_t count_y)
{
	IPC_TRACE_MARKER();
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_weave_snap_window_grid_reply reply = XRT_STRUCT_INIT;
	reply.result = XRT_SUCCESS;
	reply.declined = false;
	reply.point_count = 0;

	const struct u_snap_grid grid = {
	    .origin_x = origin_x,
	    .origin_y = origin_y,
	    .first_x = first_x,
	    .first_y = first_y,
	    .step_x = step_x,
	    .step_y = step_y,
	    .count_x = count_x,
	    .count_y = count_y,
	};
	const char *why = NULL;
	int8_t *dxdy = NULL;

	reply.result = require_present_owner(ics, "weave_snap_window_grid");
	if (reply.result == XRT_SUCCESS && ics->xc == NULL) {
		reply.result = XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
	if (reply.result == XRT_SUCCESS && !u_snap_grid_validate(&grid, &why)) {
		// Validated BEFORE anything is allocated or looped: the counts come
		// off the wire.
		// Reported as an allocation refusal (the #956 locate_spaces
		// precedent), NOT XRT_ERROR_IPC_FAILURE: the pipe is healthy and the
		// client must not read this as a lost connection.
		IPC_WARN(ics->server, "weave_snap_window_grid: rejected — %s (%ux%u points)", why, count_x, count_y);
		reply.result = XRT_ERROR_ALLOCATION;
	}
	if (reply.result == XRT_SUCCESS) {
		reply.point_count = u_snap_grid_point_count(&grid);
		dxdy = U_TYPED_ARRAY_CALLOC(int8_t, 2 * (size_t)reply.point_count);
		if (dxdy == NULL) {
			reply.result = XRT_ERROR_ALLOCATION;
			reply.point_count = 0;
		}
	}
	if (reply.result == XRT_SUCCESS) {
		bool declined = true; // no snap route in this build: identity, as per point
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		u_snap_grid_eval(&grid, grid_point_d3d11_service, (void *)ics->xc, dxdy, &declined, NULL, NULL);
#elif defined(COMP_MULTI_HAVE_WEAVE)
		u_snap_grid_eval(&grid, grid_point_comp_multi, (void *)ics->xc, dxdy, &declined, NULL, NULL);
#endif
		reply.declined = declined;
	}

	xrt_result_t xret = ipc_send(imc, &reply, sizeof(reply));
	if (xret == XRT_SUCCESS && reply.result == XRT_SUCCESS && reply.point_count > 0) {
		xret = ipc_send(imc, dxdy, 2 * (size_t)reply.point_count);
	}
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "weave_snap_window_grid: failed to send the reply");
	}
	free(dxdy);
	return xret;
}

xrt_result_t
ipc_handle_compositor_semaphore_destroy(volatile struct ipc_client_state *ics, uint32_t id)
{
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}

	IPC_CHECK_SEMAPHORE_ID(ics, id);
	if (ics->xcsems[id] == NULL) {
		IPC_ERROR(ics->server, "Client tried to delete non-existent compositor semaphore!");
		return XRT_ERROR_IPC_FAILURE;
	}

	ics->compositor_semaphore_count--;

	// Drop our reference, does NULL checking. Cast away volatile.
	xrt_compositor_semaphore_reference((struct xrt_compositor_semaphore **)&ics->xcsems[id], NULL);

	return XRT_SUCCESS;
}


/*
 *
 * Device functions.
 *
 */

// #962: server-side input focus. A client's device reads are live only while
// it holds focus (session_focused — controller / relay / overlay sessions are
// always focused, see handle_focused_client_events) — or, since input focus
// follows the APPLICATION (ipc_app_group.h), while it is a sibling connection
// of the focused client (input_focus_shared) — and its io is not muted.
// Reads both bools racily on purpose: they are written under
// global_state.lock on flush; this is the per-frame hot path and must not lock.
static inline bool
client_input_allowed(volatile struct ipc_client_state *ics)
{
	return ics->io_active && (ics->client_state.session_focused || ics->input_focus_shared);
}

xrt_result_t
ipc_handle_device_update_input(volatile struct ipc_client_state *ics, uint32_t id)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct ipc_shared_memory *ism = get_ism(ics);
	struct ipc_device *idev = get_idev(ics, device_id);
	struct xrt_device *xdev = idev->xdev;
	struct ipc_shared_device *isdev = &ism->isdevs[device_id];

	// Update inputs.
	xrt_result_t xret = xrt_device_update_inputs(xdev);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to update input");
		return xret;
	}

	// Copy data into the shared memory.
	struct xrt_input *src = xdev->inputs;
	struct xrt_input *dst = &ism->inputs[isdev->first_input_index];
	size_t size = sizeof(struct xrt_input) * isdev->input_count;

	bool io_active = client_input_allowed(ics) && idev->io_active;
	if (io_active) {
		memcpy(dst, src, size);
	} else {
		memset(dst, 0, size);

		for (uint32_t i = 0; i < isdev->input_count; i++) {
			dst[i].name = src[i].name;

			// Special case the rotation of the head.
			if (dst[i].name == XRT_INPUT_GENERIC_HEAD_POSE) {
				dst[i].active = src[i].active;
			}
		}
	}

	// Reply.
	return XRT_SUCCESS;
}

static struct xrt_input *
find_input(volatile struct ipc_client_state *ics, uint32_t device_id, enum xrt_input_name name)
{
	struct ipc_shared_memory *ism = get_ism(ics);
	struct ipc_shared_device *isdev = &ism->isdevs[device_id];
	struct xrt_input *io = &ism->inputs[isdev->first_input_index];

	for (uint32_t i = 0; i < isdev->input_count; i++) {
		if (io[i].name == name) {
			return &io[i];
		}
	}

	return NULL;
}

xrt_result_t
ipc_handle_device_get_tracked_pose(volatile struct ipc_client_state *ics,
                                   uint32_t id,
                                   enum xrt_input_name name,
                                   int64_t at_timestamp,
                                   struct xrt_space_relation *out_relation)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct ipc_device *isdev = &ics->server->idevs[device_id];
	struct xrt_device *xdev = isdev->xdev;

	// Find the input
	struct xrt_input *input = find_input(ics, device_id, name);
	if (input == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Special case the headpose (view-locate must keep working while unfocused).
	bool disabled = (!isdev->io_active || !client_input_allowed(ics)) && name != XRT_INPUT_GENERIC_HEAD_POSE;
	bool active_on_client = input->active;

	// We have been disabled but the client hasn't called update.
	if (disabled && active_on_client) {
		U_ZERO(out_relation);
		return XRT_SUCCESS;
	}

	if (disabled || !active_on_client) {
		return XRT_ERROR_POSE_NOT_ACTIVE;
	}

	// Get the pose.
	return xrt_device_get_tracked_pose(xdev, name, at_timestamp, out_relation);
}

xrt_result_t
ipc_handle_device_get_hand_tracking(volatile struct ipc_client_state *ics,
                                    uint32_t id,
                                    enum xrt_input_name name,
                                    int64_t at_timestamp,
                                    struct xrt_hand_joint_set *out_value,
                                    int64_t *out_timestamp)
{

	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	// #962: hand tracking follows input focus like every other device read —
	// an unfocused client gets an inactive joint set, not the tracked hands.
	if (!client_input_allowed(ics)) {
		U_ZERO(out_value);
		*out_timestamp = at_timestamp;
		return XRT_SUCCESS;
	}

	// Get the pose.
	return xrt_device_get_hand_tracking(xdev, name, at_timestamp, out_value, out_timestamp);
}

xrt_result_t
ipc_handle_device_get_view_poses(volatile struct ipc_client_state *ics,
                                 uint32_t id,
                                 const struct xrt_vec3 *fallback_eye_relation,
                                 int64_t at_timestamp_ns,
                                 uint32_t view_count)
{
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_device_get_view_poses_reply reply = XRT_STRUCT_INIT;
	struct ipc_server *s = ics->server;
	xrt_result_t xret;

	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);


	if (view_count == 0 || view_count > IPC_MAX_RAW_VIEWS) {
		IPC_ERROR(s, "Client asked for zero or too many views! (%u)", view_count);

		reply.result = XRT_ERROR_IPC_FAILURE;
		// Send the full reply, the client expects it.
		return ipc_send(imc, &reply, sizeof(reply));
	}

	// Data to get.
	struct xrt_fov fovs[IPC_MAX_RAW_VIEWS];
	struct xrt_pose poses[IPC_MAX_RAW_VIEWS];

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Try SR-aware view poses first (pass client compositor for per-client window metrics)
	if (ipc_try_get_sr_view_poses(ics, (struct xrt_compositor *)ics->xc, 0, xdev, fallback_eye_relation,
	                              at_timestamp_ns, view_count, NULL, NULL, &reply.head_relation, fovs, poses)) {
		reply.result = XRT_SUCCESS;
	} else
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// Out-of-process macOS (#48): DP-sourced server-side Kooima (see
	// ipc_handle_device_get_view_poses_2 for the rationale).
	if (ipc_try_get_oop_view_poses(ics, 0, xdev, fallback_eye_relation, at_timestamp_ns, view_count, NULL, NULL,
	                               &reply.head_relation, fovs, poses)) {
		reply.result = XRT_SUCCESS;
	} else
#endif
	{
		// Fall back to device view poses
		reply.result = xrt_device_get_view_poses( //
		    xdev,                                 //
		    fallback_eye_relation,                //
		    at_timestamp_ns,                      //
		    view_count,                           //
		    &reply.head_relation,                 //
		    fovs,                                 //
		    poses);                               //
	}

	/*
	 * This isn't really needed, but demonstrates the server sending the
	 * length back in the reply, a common pattern for other functions.
	 */
	reply.view_count = view_count;

	/*
	 * Send the reply first isn't required for functions in general, but it
	 * will need to match what the client expects. This demonstrates the
	 * server sending the length back in the reply, a common pattern for
	 * other functions.
	 */
	xret = ipc_send(imc, &reply, sizeof(reply));
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to send reply!");
		return xret;
	}

	// Send the fovs that we got.
	xret = ipc_send(imc, fovs, sizeof(struct xrt_fov) * view_count);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to send fovs!");
		return xret;
	}

	// And finally the poses.
	xret = ipc_send(imc, poses, sizeof(struct xrt_pose) * view_count);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to send poses!");
		return xret;
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_device_get_view_poses_2(volatile struct ipc_client_state *ics,
                                   uint32_t id,
                                   const struct xrt_vec3 *default_eye_relation,
                                   int64_t at_timestamp_ns,
                                   uint32_t view_count,
                                   struct ipc_info_get_view_poses_2 *out_info)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// Try SR-aware view poses first (pass client compositor for per-client window metrics)
	if (ipc_try_get_sr_view_poses(ics, (struct xrt_compositor *)ics->xc, 0, xdev, default_eye_relation,
	                              at_timestamp_ns, view_count, NULL, NULL, &out_info->head_relation, out_info->fovs,
	                              out_info->poses)) {
		return XRT_SUCCESS;
	}
#elif defined(COMP_MULTI_SHARED_SURFACE)
	// Out-of-process macOS (#48): null+comp_multi service path. Legacy apps locate
	// via the non-rig device_get_view_poses, so route them through the same
	// DP-sourced server-side Kooima as the rig path — otherwise the fallback below
	// runs sim_display's device get_view_poses, whose head pose is contaminated by
	// the qwerty standing height (1.6 m → a steep vertical sliver FOV). (Android
	// keeps the device fallback here; its OOP apps use the rig locate path.)
	if (ipc_try_get_oop_view_poses(ics, 0, xdev, default_eye_relation, at_timestamp_ns, view_count, NULL, NULL,
	                               &out_info->head_relation, out_info->fovs, out_info->poses)) {
		return XRT_SUCCESS;
	}
#endif

	// Fall back to device view poses
	return xrt_device_get_view_poses( //
	    xdev,                         //
	    default_eye_relation,         //
	    at_timestamp_ns,              //
	    view_count,                   //
	    &out_info->head_relation,     //
	    out_info->fovs,               //
	    out_info->poses);             //
}

/*!
 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): the service's travelled rig
 * `L(t)` (unscaled), for a client that frames a SEGMENTED window's views itself
 * (ADR-047 Amendment 3: per-segment locates never take the rig call, so the
 * service cannot compose for them). The client scales L with each segment's own
 * length scale and composes it (math/m_view_rig_follow.h), exactly as
 * ipc_view_rig_follow does for a whole-window locate. Answers "nothing to
 * follow" (valid 0, identity) when the service's kill switch is engaged, the
 * service has no rig, or a workspace override replaces this client's rig (the
 * controller owns view geometry; the override wins over the follow).
 */
xrt_result_t
ipc_handle_session_get_rig_travel(volatile struct ipc_client_state *ics,
                                  int64_t at_timestamp_ns,
                                  uint32_t *out_valid,
                                  struct xrt_pose *out_travel)
{
	struct ipc_server *s = ics->server;

	*out_valid = 0;
	*out_travel = (struct xrt_pose)XRT_POSE_IDENTITY;
	if (s == NULL || !debug_get_bool_option_view_rig_follow_nav()) {
		return XRT_SUCCESS;
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	{
		const unsigned long caller_pid = (unsigned long)ics->client_state.pid;
		const bool is_controller =
		    s->workspace_controller_pid != 0 && caller_pid == s->workspace_controller_pid;
		struct xrt_view_rig ws_rig;
		if (!is_controller && s->xsysc != NULL &&
		    comp_d3d11_service_get_workspace_view_rig(s->xsysc, &ws_rig) && ws_rig.type != XRT_VIEW_RIG_NONE) {
			return XRT_SUCCESS;
		}
	}
#endif
	struct xrt_rig_travel *rt = s->xsysd != NULL ? s->xsysd->rig_travel : NULL;
	if (xrt_rig_travel_get(rt, at_timestamp_ns, out_travel)) {
		*out_valid = 1;
	}
	return XRT_SUCCESS;
}

/*!
 * The rig-aware locate of a session (@p weave_window_id 0) or of one of its weave
 * window objects (ADR-067).
 */
static xrt_result_t
locate_views_rig(volatile struct ipc_client_state *ics,
                 uint32_t weave_window_id,
                 const struct ipc_view_rig_info *rig,
                 int64_t at_timestamp_ns,
                 uint32_t view_count,
                 struct ipc_info_locate_views_rig *out_info)
{
	struct ipc_server *s = ics->server;

	if (view_count == 0 || view_count > XRT_MAX_VIEWS) {
		IPC_ERROR(s, "session_locate_views_rig: bad view_count %u", view_count);
		return XRT_ERROR_IPC_FAILURE;
	}

	// Views are always computed for the head device — resolve it from the
	// system roles rather than a wire device id (this call is session-
	// scoped, not device-scoped).
	struct xrt_device *head = s->xsysd != NULL ? s->xsysd->static_roles.head : NULL;
	if (head == NULL) {
		IPC_ERROR(s, "session_locate_views_rig: no head device");
		return XRT_ERROR_IPC_FAILURE;
	}

	U_ZERO(out_info);

	/*
	 * XR_DXR_depth_budget (Phase 1): filled here, before any of the rig
	 * branches, so EVERY return path carries it - including the legacy
	 * device-poses fallback at the bottom. A client of this service is
	 * running under a workspace controller, which owns what is behind it;
	 * no live desktop shows through, so there is no occlusion-vs-disparity
	 * conflict to budget against.
	 */
	out_info->rear_far_offset_vh = 1000.0f;
	out_info->rear_state = 1; // U_REAR_BUDGET_UNRESTRICTED_WORKSPACE
	out_info->rear_cue = 0.0f;

	// The legacy path's fallback eye relation is the client's IPD-based
	// default; this call always runs against the DP-tracked path, so a
	// nominal IPD is only consumed if the SR path is unavailable.
	struct xrt_vec3 fallback_eye_relation = {0.063f, 0.0f, 0.0f};

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (ipc_try_get_sr_view_poses(ics, (struct xrt_compositor *)ics->xc, weave_window_id, head,
	                              &fallback_eye_relation, at_timestamp_ns, view_count, rig, out_info,
	                              &out_info->head_relation, out_info->fovs, out_info->poses)) {
		return XRT_SUCCESS;
	}
#elif defined(XRT_OS_ANDROID) || defined(XRT_OS_MACOS) || defined(COMP_MULTI_HAVE_WEAVE) ||                            \
    defined(COMP_MULTI_SHARED_SURFACE)
	// Out-of-process Android (#510) / macOS (#48) / desktop Linux (#1699): the
	// service runs null+comp_multi, not the D3D11 service compositor, so run the
	// server-side Kooima for that path.
	if (ipc_try_get_oop_view_poses(ics, weave_window_id, head, &fallback_eye_relation, at_timestamp_ns, view_count,
	                               rig, out_info, &out_info->head_relation, out_info->fovs, out_info->poses)) {
		return XRT_SUCCESS;
	}
#else
	(void)rig;
#endif

	// The device poses below know no window: views of something else than asked.
	if (weave_window_id != 0) {
		ipc_server_set_failure_detail(ics, "weave_window_locate_views: no views for window %u",
		                              weave_window_id);
		return XRT_ERROR_WEAVE_REFUSED;
	}

	// No SR path (no DP / no eyes / not the D3D11 service): legacy device
	// poses, rig inert, raw left invalid — the client falls back to the
	// plain locate behavior.
	out_info->rig_applied = IPC_VIEW_RIG_NONE;
	out_info->raw.valid = 0;
	return xrt_device_get_view_poses( //
	    head,                         //
	    &fallback_eye_relation,       //
	    at_timestamp_ns,              //
	    view_count,                   //
	    &out_info->head_relation,     //
	    out_info->fovs,               //
	    out_info->poses);             //
}

xrt_result_t
ipc_handle_session_locate_views_rig(volatile struct ipc_client_state *ics,
                                    const struct ipc_view_rig_info *rig,
                                    int64_t at_timestamp_ns,
                                    uint32_t view_count,
                                    struct ipc_info_locate_views_rig *out_info)
{
	return locate_views_rig(ics, 0, rig, at_timestamp_ns, view_count, out_info);
}

xrt_result_t
ipc_handle_weave_window_locate_views(volatile struct ipc_client_state *ics,
                                     uint32_t window_id,
                                     const struct ipc_view_rig_info *rig,
                                     int64_t at_timestamp_ns,
                                     uint32_t view_count,
                                     struct ipc_info_locate_views_rig *out_info)
{
	IPC_TRACE_MARKER();

	U_ZERO(out_info);
	xrt_result_t xret = weave_window_check(ics, "weave_window_locate_views");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
#ifdef WEAVE_WINDOW_ENGINE
	// An unknown id is refused: views framed for another window would look right
	// and be wrong. The current window stays what it is.
	struct u_weave_window_published pub;
	if (!ipc_weave_window_published(ics, window_id, &pub)) {
		ipc_server_set_failure_detail(ics, "weave_window_locate_views: no weave window %u", window_id);
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return locate_views_rig(ics, window_id, rig, at_timestamp_ns, view_count, out_info);
#else
	(void)window_id;
	(void)rig;
	(void)at_timestamp_ns;
	(void)view_count;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

xrt_result_t
ipc_handle_device_compute_distortion(volatile struct ipc_client_state *ics,
                                     uint32_t id,
                                     uint32_t view,
                                     float u,
                                     float v,
                                     struct xrt_uv_triplet *out_triplet)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	return xrt_device_compute_distortion(xdev, view, u, v, out_triplet);
}

xrt_result_t
ipc_handle_device_begin_plane_detection_ext(volatile struct ipc_client_state *ics,
                                            uint32_t id,
                                            uint64_t plane_detection_id,
                                            uint64_t *out_plane_detection_id)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	uint64_t new_count = ics->plane_detection_count + 1;

	if (new_count > ics->plane_detection_size) {
		IPC_TRACE(ics->server, "Plane detections tracking size: %u -> %u", (uint32_t)ics->plane_detection_count,
		          (uint32_t)new_count);

		U_ARRAY_REALLOC_OR_FREE(ics->plane_detection_ids, uint64_t, new_count);
		U_ARRAY_REALLOC_OR_FREE(ics->plane_detection_xdev, struct xrt_device *, new_count);
		ics->plane_detection_size = new_count;
	}

	struct xrt_plane_detector_begin_info_ext *begin_info = &get_ism(ics)->plane_begin_info_ext;

	enum xrt_result xret =
	    xrt_device_begin_plane_detection_ext(xdev, begin_info, plane_detection_id, out_plane_detection_id);
	if (xret != XRT_SUCCESS) {
		IPC_TRACE(ics->server, "xrt_device_begin_plane_detection_ext error: %d", xret);
		return xret;
	}

	if (*out_plane_detection_id != 0) {
		uint64_t index = ics->plane_detection_count;
		ics->plane_detection_ids[index] = *out_plane_detection_id;
		ics->plane_detection_xdev[index] = xdev;
		ics->plane_detection_count = new_count;
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_device_destroy_plane_detection_ext(volatile struct ipc_client_state *ics,
                                              uint32_t id,
                                              uint64_t plane_detection_id)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	enum xrt_result xret = xrt_device_destroy_plane_detection_ext(xdev, plane_detection_id);

	// Iterate through plane detection ids. Once found, move every item one slot to the left.
	bool compact_right = false;
	for (uint32_t i = 0; i < ics->plane_detection_count; i++) {
		if (ics->plane_detection_ids[i] == plane_detection_id) {
			compact_right = true;
		}
		if (compact_right && (i + 1) < ics->plane_detection_count) {
			ics->plane_detection_ids[i] = ics->plane_detection_ids[i + 1];
			ics->plane_detection_xdev[i] = ics->plane_detection_xdev[i + 1];
		}
	}
	// if the plane detection was correctly tracked compact_right should always be true
	if (compact_right) {
		ics->plane_detection_count -= 1;
	} else {
		IPC_ERROR(ics->server, "Destroyed plane detection that was not tracked");
	}

	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_device_destroy_plane_detection_ext error: %d", xret);
		return xret;
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_device_get_plane_detection_state_ext(volatile struct ipc_client_state *ics,
                                                uint32_t id,
                                                uint64_t plane_detection_id,
                                                enum xrt_plane_detector_state_ext *out_state)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	xrt_result_t xret = xrt_device_get_plane_detection_state_ext(xdev, plane_detection_id, out_state);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_device_get_plane_detection_state_ext error: %d", xret);
		return xret;
	}

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_device_get_plane_detections_ext(volatile struct ipc_client_state *ics,
                                           uint32_t id,
                                           uint64_t plane_detection_id)

{
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_device_get_plane_detections_ext_reply reply = XRT_STRUCT_INIT;
	struct ipc_server *s = ics->server;

	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	struct xrt_plane_detections_ext out = {0};

	xrt_result_t xret = xrt_device_get_plane_detections_ext(xdev, plane_detection_id, &out);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_device_get_plane_detections_ext error: %d", xret);
		// probably nothing allocated on error, but make sure
		xrt_plane_detections_ext_clear(&out);
		return xret;
	}

	reply.result = XRT_SUCCESS;
	reply.location_size = out.location_count; // because we initialized to 0, now size == count
	reply.polygon_size = out.polygon_info_size;
	reply.vertex_size = out.vertex_size;

	xret = ipc_send(imc, &reply, sizeof(reply));
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to send reply!");
		goto out;
	}

	// send expected contents

	if (out.location_count > 0) {
		xret =
		    ipc_send(imc, out.locations, sizeof(struct xrt_plane_detector_location_ext) * out.location_count);
		if (xret != XRT_SUCCESS) {
			IPC_ERROR(s, "Failed to send locations!");
			goto out;
		}

		xret = ipc_send(imc, out.polygon_info_start_index, sizeof(uint32_t) * out.location_count);
		if (xret != XRT_SUCCESS) {
			IPC_ERROR(s, "Failed to send locations!");
			goto out;
		}
	}

	if (out.polygon_info_size > 0) {
		xret =
		    ipc_send(imc, out.polygon_infos, sizeof(struct xrt_plane_polygon_info_ext) * out.polygon_info_size);
		if (xret != XRT_SUCCESS) {
			IPC_ERROR(s, "Failed to send polygon_infos!");
			goto out;
		}
	}

	if (out.vertex_size > 0) {
		xret = ipc_send(imc, out.vertices, sizeof(struct xrt_vec2) * out.vertex_size);
		if (xret != XRT_SUCCESS) {
			IPC_ERROR(s, "Failed to send vertices!");
			goto out;
		}
	}

out:
	xrt_plane_detections_ext_clear(&out);
	return xret;
}

xrt_result_t
ipc_handle_device_get_presence(volatile struct ipc_client_state *ics, uint32_t id, bool *presence)
{
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, id, xdev);
	return xrt_device_get_presence(xdev, presence);
}

xrt_result_t
ipc_handle_device_set_output(volatile struct ipc_client_state *ics,
                             uint32_t id,
                             enum xrt_output_name name,
                             const struct xrt_output_value *value)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	// Set the output.
	return xrt_device_set_output(xdev, name, value);
}

xrt_result_t
ipc_handle_device_set_haptic_output(volatile struct ipc_client_state *ics,
                                    uint32_t id,
                                    enum xrt_output_name name,
                                    const struct ipc_pcm_haptic_buffer *buffer)
{
	IPC_TRACE_MARKER();
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_server *s = ics->server;

	xrt_result_t xret;

	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	// #956: bound the client-supplied sample count before allocating — it was an
	// unchecked calloc scaled by a wire uint32. 1M samples (4 MB) is far beyond
	// any real haptic buffer; a larger request is rejected through the handshake.
	if (buffer->num_samples > IPC_MAX_HAPTIC_SAMPLES) {
		IPC_ERROR(s, "set_haptic_output: num_samples %u exceeds max %u — rejecting", buffer->num_samples,
		          (uint32_t)IPC_MAX_HAPTIC_SAMPLES);
		xret = XRT_ERROR_ALLOCATION;
		(void)ipc_send(imc, &xret, sizeof xret);
		return xret;
	}

	// #956: no global_state.lock across the wire — alloc + handshake + receive
	// run lock-free; the lock is taken only around the device output call.
	float *samples = U_TYPED_ARRAY_CALLOC(float, buffer->num_samples);

	// send the allocation result
	xret = samples ? XRT_SUCCESS : XRT_ERROR_ALLOCATION;
	xret = ipc_send(imc, &xret, sizeof xret);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to send samples allocate result");
		goto set_haptic_output_end;
	}

	if (!samples) {
		IPC_ERROR(s, "Failed to allocate samples for haptic output");
		xret = XRT_ERROR_ALLOCATION;
		goto set_haptic_output_end;
	}

	xret = ipc_receive(imc, samples, sizeof(float) * buffer->num_samples);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to receive samples");
		goto set_haptic_output_end;
	}

	uint32_t samples_consumed;
	struct xrt_output_value value = {
	    .type = XRT_OUTPUT_VALUE_TYPE_PCM_VIBRATION,
	    .pcm_vibration =
	        {
	            .append = buffer->append,
	            .buffer_size = buffer->num_samples,
	            .sample_rate = buffer->sample_rate,
	            .samples_consumed = &samples_consumed,
	            .buffer = samples,
	        },
	};

	// Set the output.
	os_mutex_lock(&ics->server->global_state.lock);
	xrt_device_set_output(xdev, name, &value);
	os_mutex_unlock(&ics->server->global_state.lock);

	xret = ipc_send(imc, &samples_consumed, sizeof samples_consumed);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "Failed to send samples consumed");
		goto set_haptic_output_end;
	}

	xret = XRT_SUCCESS;

set_haptic_output_end:
	free(samples);

	return xret;
}

xrt_result_t
ipc_handle_device_get_output_limits(volatile struct ipc_client_state *ics,
                                    uint32_t id,
                                    struct xrt_output_limits *limits)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);

	// Set the output.
	return xrt_device_get_output_limits(xdev, limits);
}

xrt_result_t
ipc_handle_device_get_visibility_mask(volatile struct ipc_client_state *ics,
                                      uint32_t device_id,
                                      enum xrt_visibility_mask_type type,
                                      uint32_t view_index)
{
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_device_get_visibility_mask_reply reply = XRT_STRUCT_INIT;
	struct ipc_server *s = ics->server;
	xrt_result_t xret;

	// @todo verify
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);
	struct xrt_visibility_mask *mask = NULL;
	if (xdev->get_visibility_mask) {
		xret = xrt_device_get_visibility_mask(xdev, type, view_index, &mask);
		if (xret != XRT_SUCCESS) {
			IPC_ERROR(s, "Failed to get visibility mask");
			return xret;
		}
	} else {
		struct xrt_fov fov = xdev->hmd->distortion.fov[view_index];
		u_visibility_mask_get_default(type, &fov, &mask);
	}

	if (mask == NULL) {
		IPC_ERROR(s, "Failed to get visibility mask");
		reply.mask_size = 0;
	} else {
		reply.mask_size = xrt_visibility_mask_get_size(mask);
	}

	xret = ipc_send(imc, &reply, sizeof(reply));
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to send reply");
		goto out_free;
	}

	xret = ipc_send(imc, mask, reply.mask_size);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(s, "Failed to send mask");
		goto out_free;
	}

out_free:
	free(mask);
	return xret;
}

xrt_result_t
ipc_handle_device_is_form_factor_available(volatile struct ipc_client_state *ics,
                                           uint32_t id,
                                           enum xrt_form_factor form_factor,
                                           bool *out_available)
{
	// To make the code a bit more readable.
	uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);
	*out_available = xrt_device_is_form_factor_available(xdev, form_factor);
	return XRT_SUCCESS;
}

static void
input_client_ref(volatile struct ipc_client_state *ics, struct xrt_input_selection_client *out);
static struct xrt_input_selection *
input_selection_of(volatile struct ipc_client_state *ics);

xrt_result_t
ipc_handle_system_devices_get_roles(volatile struct ipc_client_state *ics, struct xrt_system_roles *out_roles)
{
	// ADR-034 Am.5 (#2181): THIS connection's roles — its preference overlay
	// applied, its own monotonic generation. Without selection support, the
	// system-wide roles as before.
	struct xrt_input_selection *xis = input_selection_of(ics);
	if (xis != NULL && xis->get_roles != NULL) {
		struct xrt_input_selection_client client;
		input_client_ref(ics, &client);
		return xrt_input_selection_get_roles(xis, &client, out_roles);
	}
	return xrt_system_devices_get_roles(ics->server->xsysd, out_roles);
}

xrt_result_t
ipc_handle_system_devices_begin_feature(volatile struct ipc_client_state *ics, enum xrt_device_feature_type type)
{
	struct xrt_system_devices *xsysd = ics->server->xsysd;
	xrt_result_t xret;

	xret = validate_device_feature_type(ics, type);
	if (xret != XRT_SUCCESS) {
		return XRT_ERROR_IPC_FAILURE;
	}

	// Is this feature already used?
	if (ics->device_feature_used[type]) {
		IPC_ERROR(ics->server, "feature '%u' already used!", type);
		return XRT_ERROR_IPC_FAILURE;
	}

	xret = xrt_system_devices_feature_inc(xsysd, type);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_system_devices_feature_inc failed");
		return xret;
	}

	// Can now mark it as used.
	ics->device_feature_used[type] = true;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_system_devices_end_feature(volatile struct ipc_client_state *ics, enum xrt_device_feature_type type)
{
	struct xrt_system_devices *xsysd = ics->server->xsysd;
	xrt_result_t xret;

	xret = validate_device_feature_type(ics, type);
	if (xret != XRT_SUCCESS) {
		return XRT_ERROR_IPC_FAILURE;
	}

	if (!ics->device_feature_used[type]) {
		IPC_ERROR(ics->server, "feature '%u' not used!", type);
		return XRT_ERROR_IPC_FAILURE;
	}

	xret = xrt_system_devices_feature_dec(xsysd, type);
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "xrt_system_devices_feature_dec failed");
		return xret;
	}

	// Now we can mark it as not used.
	ics->device_feature_used[type] = false;

	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_device_get_face_tracking(volatile struct ipc_client_state *ics,
                                    uint32_t id,
                                    enum xrt_input_name facial_expression_type,
                                    int64_t at_timestamp_ns,
                                    struct xrt_facial_expression_set *out_value)
{
	const uint32_t device_id = id;
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, device_id, xdev);
	// Get facial expression data.
	return xrt_device_get_face_tracking(xdev, facial_expression_type, at_timestamp_ns, out_value);
}

xrt_result_t
ipc_handle_device_get_body_skeleton(volatile struct ipc_client_state *ics,
                                    uint32_t id,
                                    enum xrt_input_name body_tracking_type,
                                    struct xrt_body_skeleton *out_value)
{
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, id, xdev);
	return xrt_device_get_body_skeleton(xdev, body_tracking_type, out_value);
}

xrt_result_t
ipc_handle_device_get_body_joints(volatile struct ipc_client_state *ics,
                                  uint32_t id,
                                  enum xrt_input_name body_tracking_type,
                                  int64_t desired_timestamp_ns,
                                  struct xrt_body_joint_set *out_value)
{
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, id, xdev);
	return xrt_device_get_body_joints(xdev, body_tracking_type, desired_timestamp_ns, out_value);
}

xrt_result_t
ipc_handle_device_reset_body_tracking_calibration_meta(volatile struct ipc_client_state *ics, uint32_t id)
{
	struct xrt_device *xdev = get_xdev(ics, id);
	return xrt_device_reset_body_tracking_calibration_meta(xdev);
}

xrt_result_t
ipc_handle_device_set_body_tracking_calibration_override_meta(volatile struct ipc_client_state *ics,
                                                              uint32_t id,
                                                              float new_body_height)
{
	struct xrt_device *xdev = get_xdev(ics, id);
	return xrt_device_set_body_tracking_calibration_override_meta(xdev, new_body_height);
}

xrt_result_t
ipc_handle_device_get_battery_status(
    volatile struct ipc_client_state *ics, uint32_t id, bool *out_present, bool *out_charging, float *out_charge)
{
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, id, xdev);
	return xrt_device_get_battery_status(xdev, out_present, out_charging, out_charge);
}

xrt_result_t
ipc_handle_device_get_brightness(volatile struct ipc_client_state *ics, uint32_t id, float *out_brightness)
{
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, id, xdev);

	if (!xdev->supported.brightness_control) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	return xrt_device_get_brightness(xdev, out_brightness);
}

xrt_result_t
ipc_handle_device_set_brightness(volatile struct ipc_client_state *ics, uint32_t id, float brightness, bool relative)
{
	struct xrt_device *xdev = NULL;
	GET_XDEV_OR_RETURN(ics, id, xdev);

	if (!xdev->supported.brightness_control) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	return xrt_device_set_brightness(xdev, brightness, relative);
}


/*
 *
 * XR_DXR_lift (ADR-042) — 2D→3D conversion streams.
 *
 * Streams belong to the CONNECTION (ics->lift_owner), not to a session: the
 * calls need no compositor, so `displayxr-cli lift` can drive them headless.
 * Implemented on the Windows D3D11 service; every other service answers
 * XRT_ERROR_FEATURE_NOT_SUPPORTED over a healthy pipe (the client reports
 * XR_ERROR_FEATURE_UNSUPPORTED). A transient refusal (keyed-mutex miss) is
 * XRT_ERROR_WEAVE_REFUSED, never XRT_ERROR_IPC_FAILURE — the latter would mark
 * the caller's session lost over a perfectly healthy pipe (browser#103).
 *
 */

//! Who may use lift: the browser (PRESENT_OWNER), ordinary apps, and the
//! diagnostic probe (DIAG, `displayxr-cli lift`).
static xrt_result_t
require_lift_client(volatile struct ipc_client_state *ics, const char *what)
{
	uint32_t cls = ics->client_state.client_class;
	if (cls != XRT_CLIENT_CLASS_PRESENT_OWNER && cls != XRT_CLIENT_CLASS_APP && cls != XRT_CLIENT_CLASS_DIAG) {
		IPC_WARN(ics->server, "%s: denied — caller pid %ld is class %s (lift: PRESENT_OWNER / APP / DIAG).", what,
		         ics->peer_pid, ipc_server_client_class_str(cls));
		return XRT_ERROR_NOT_AUTHORIZED;
	}
	return XRT_SUCCESS;
}

//! This connection's owner token, taken on first use from a server-wide
//! counter. Also the conversion core's client id (ADR-053, #2005).
static uint64_t
lift_owner(volatile struct ipc_client_state *ics)
{
	if (ics->lift_owner == 0) {
		static uint64_t s_next_owner = 0;
		os_mutex_lock(&ics->server->global_state.lock);
		ics->lift_owner = ++s_next_owner;
		os_mutex_unlock(&ics->server->global_state.lock);
	}
	return ics->lift_owner;
}

struct conv_core *
ipc_server_conv_core(struct ipc_server *server)
{
	(void)server; // one conversion core per service process
	return ipc_server_conv_get_core(ipc_server_get_conv());
}

/*
 * ADR-053: every v3 lift handler below is served by the conversion core
 * (ipc_server_conv.h). The `dp-lift` row serves DEPTH / SBS / NVIEW from the
 * display plug-in's module; GAUSSIANS routes only when a SPLATS_MONO provider
 * exists. Anything the routing rule does not take is an honest refusal on the
 * v3 wire (properties: modes 0, UNAVAILABLE; create: FEATURE_UNSUPPORTED) —
 * the pre-core svc_lift path was deleted in P1b (#2028).
 */

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
static struct xrt_system_compositor *
lift_xsysc(volatile struct ipc_client_state *ics)
{
	struct xrt_system_compositor *xsysc = ics->server != NULL ? ics->server->xsysc : NULL;
	return comp_d3d11_service_is_d3d11_service(xsysc) ? xsysc : NULL;
}
#endif

/*
 *
 * XR_DXR_input_providers (ADR-034 Amendment 5, #2181).
 *
 * The connection is the client. Its identity for the per-app pin is the peer
 * executable resolved at accept (ics->input_exe_basename), its key the
 * server's monotonic client id — never anything the client sent. The policy
 * itself lives behind xsysd->input_selection (the arbiter, in this process):
 * these handlers only build the client reference and forward.
 *
 */

void
ipc_server_client_resolve_input_identity(volatile struct ipc_client_state *ics, long pid)
{
	char exe_path[512];
	char base[XRT_INPUT_EXE_BASENAME_SIZE] = {0};
	if (pid != 0 && ipc_server_peer_exe_path(pid, exe_path, sizeof(exe_path))) {
		(void)u_exe_basename_from_path(exe_path, base, sizeof(base));
	}
	memcpy((char *)ics->input_exe_basename, base, sizeof(base));
}

static void
input_client_ref(volatile struct ipc_client_state *ics, struct xrt_input_selection_client *out)
{
	memset(out, 0, sizeof(*out));
	out->key = (uint64_t)ics->client_state.id; // ++id_generator: never 0, never reused
	memcpy(out->exe_basename, (const char *)ics->input_exe_basename, sizeof(out->exe_basename));
	out->exe_basename[sizeof(out->exe_basename) - 1] = '\0';
}

static struct xrt_input_selection *
input_selection_of(volatile struct ipc_client_state *ics)
{
	struct ipc_server *s = ics->server;
	return (s != NULL && s->xsysd != NULL) ? s->xsysd->input_selection : NULL;
}

void
ipc_server_client_input_release(volatile struct ipc_client_state *ics)
{
	struct xrt_input_selection *xis = ics != NULL ? input_selection_of(ics) : NULL;
	if (xis == NULL) {
		return;
	}
	struct xrt_input_selection_client client;
	input_client_ref(ics, &client);
	if (client.key == 0) {
		// Key 0 is the service's own implicit client; a connection never owns
		// it. Reaching here means client_state was already cleared — refuse
		// rather than wipe the service's row (the stale-holder bug, row 6).
		U_LOG_W("input selection: release on a connection with no client id — skipped");
		return;
	}
	xrt_input_selection_client_detach(xis, &client);
}

xrt_result_t
ipc_handle_input_providers_enumerate(volatile struct ipc_client_state *ics,
                                     uint32_t start,
                                     struct xrt_input_provider_page *out_page)
{
	IPC_TRACE_MARKER();

	memset(out_page, 0, sizeof(*out_page));
	// The service's arbiter publishes xsysd->input_selection when it is
	// installed; without one (no provider resident) the client lists none.
	struct xrt_input_selection *xis = input_selection_of(ics);
	struct xrt_input_selection_client client;
	input_client_ref(ics, &client);
	return xrt_input_selection_enumerate(xis, &client, start, out_page);
}

static_assert(sizeof(struct xrt_input_client_holders) + 16 <= IPC_BUF_SIZE,
              "system_get_input_holders reply exceeds IPC_BUF_SIZE");

/*!
 * ADR-034 Am.5 decision 6: one attached client's LIVE holder per family, for
 * `displayxr-cli input list --json` and the ADR-051 status snapshot. DIAG only
 * (it names other apps' executables). XRT_ERROR_FEATURE_NOT_SUPPORTED past the
 * end, or when the system has no per-client selection.
 */
xrt_result_t
ipc_handle_system_get_input_holders(volatile struct ipc_client_state *ics,
                                    uint32_t index,
                                    struct xrt_input_client_holders *out_holders)
{
	IPC_TRACE_MARKER();

	memset(out_holders, 0, sizeof(*out_holders));
	xrt_result_t xret = require_status_diag(ics, "system_get_input_holders");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return xrt_input_selection_query_holders(input_selection_of(ics), index, out_holders);
}

xrt_result_t
ipc_handle_system_get_recent_failure(volatile struct ipc_client_state *ics,
                                     uint32_t index,
                                     struct xrt_status_failure *out_row)
{
	IPC_TRACE_MARKER();

	memset(out_row, 0, sizeof(*out_row));
	xrt_result_t xret = require_status_diag(ics, "system_get_recent_failure");
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	return ipc_server_status_get_recent_failure(ics->server, index, out_row);
}

xrt_result_t
ipc_handle_input_set_provider_preference(volatile struct ipc_client_state *ics,
                                         uint32_t family,
                                         const struct ipc_input_provider_id *provider,
                                         bool persist)
{
	IPC_TRACE_MARKER();

	if (family >= XRT_INPUT_ROLE_FAMILY_COUNT || provider == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	char id[XRT_INPUT_PROVIDER_ID_SIZE];
	memcpy(id, provider->id, sizeof(id));
	id[sizeof(id) - 1] = '\0'; // the wire is untrusted

	struct xrt_input_selection *xis = input_selection_of(ics);
	struct xrt_input_selection_client client;
	input_client_ref(ics, &client);
	if (persist && client.exe_basename[0] == '\0') {
		// No executable identity (a restricted-token peer): nothing to key a pin on.
		IPC_WARN(ics->server,
		         "input_set_provider_preference: client id=%u pid=%ld has no resolvable executable — "
		         "a persisted pin cannot be keyed; refused (#2181).",
		         ics->client_state.id, ics->peer_pid);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	return xrt_input_selection_set_preference(xis, &client, (enum xrt_input_role_family)family, id, persist);
}

void
ipc_server_client_lift_release(volatile struct ipc_client_state *ics)
{
	if (ics == NULL || ics->lift_owner == 0) {
		return;
	}
	// The conversion core's streams / jobs of this connection die with it.
	ipc_server_conv_client_gone(ipc_server_get_conv(), ics->lift_owner);
	ics->lift_owner = 0;
}

xrt_result_t
ipc_handle_lift_get_properties(volatile struct ipc_client_state *ics, struct ipc_lift_properties *out_props)
{
	IPC_TRACE_MARKER();
	U_ZERO(out_props);
	xrt_result_t auth = require_lift_client(ics, "lift_get_properties");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	struct ipc_server_conv *sc = ipc_server_get_conv();
	if (ipc_server_conv_routes_properties(sc)) {
		struct xrt_dp_lift_caps caps;
		ipc_server_conv_lift_properties(sc, &caps);
		ipc_lift_properties_from_caps(&caps, out_props);
		return XRT_SUCCESS;
	}
	// No conversion core / no GPU glue / no candidate: modes 0, UNAVAILABLE — a
	// successful answer, not an error.
	struct xrt_dp_lift_caps none;
	xrt_dp_lift_caps_init(&none);
	ipc_lift_properties_from_caps(&none, out_props);
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_lift_stream_create(volatile struct ipc_client_state *ics,
                              uint32_t mode,
                              uint32_t content_hint,
                              float input_scale,
                              uint32_t aux_outputs,
                              uint32_t aux_depth_format,
                              uint64_t *out_stream_id)
{
	IPC_TRACE_MARKER();
	*out_stream_id = 0;
	xrt_result_t auth = require_lift_client(ics, "lift_stream_create");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	struct ipc_server_conv *sc = ipc_server_get_conv();
	if (ipc_server_conv_routes_create(sc, mode, content_hint)) {
		return ipc_server_conv_lift_stream_create(sc, lift_owner(ics), mode, content_hint, input_scale,
		                                          aux_outputs, aux_depth_format, out_stream_id);
	}
	// Not routable (GAUSSIANS without a SPLATS_MONO provider, no candidate for
	// the task, no GPU glue): XR_ERROR_FEATURE_UNSUPPORTED on the v3 wire.
	(void)input_scale;
	(void)aux_outputs;
	(void)aux_depth_format;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

xrt_result_t
ipc_handle_lift_stream_destroy(volatile struct ipc_client_state *ics, uint64_t stream_id)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_lift_client(ics, "lift_stream_destroy");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->lift_owner != 0 && ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		return ipc_server_conv_lift_stream_destroy(ipc_server_get_conv(), ics->lift_owner, stream_id);
	}
	// v3: destroy of an unknown stream is a no-op.
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_lift_submit_frame(volatile struct ipc_client_state *ics,
                             const struct ipc_arg_lift_submit *args,
                             uint64_t *out_frame_id,
                             const xrt_graphics_buffer_handle_t *handles,
                             uint32_t handle_count)
{
	IPC_TRACE_MARKER();
	*out_frame_id = 0;
	xrt_result_t auth = require_lift_client(ics, "lift_submit_frame");
	if (auth != XRT_SUCCESS) {
		weave_submit_release_handles(handles, handle_count);
		return auth;
	}
	if (handle_count < 1) {
		return XRT_ERROR_IPC_FAILURE; // malformed request: the wire is not trusted
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), args->stream_id)) {
		// The core route: the glue imports the input (and owns the handle from here).
		xrt_graphics_buffer_handle_t ch = handles[0];
		bool ch_is_dxgi = false;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
		if ((size_t)ch & 1) {
			ch = (HANDLE)((size_t)ch - 1);
			ch_is_dxgi = true;
		}
#endif
		if (handle_count > 1) {
			weave_submit_release_handles(handles + 1, handle_count - 1);
		}
		// ADR-048: the session's window is the lifted rect, as svc_lift had it.
		struct xrt_lift_rect_frame frame = {0};
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		struct xrt_system_compositor *fxsysc = lift_xsysc(ics);
		if (fxsysc != NULL) {
			comp_d3d11_service_conv_rect_frame(fxsysc, ics->xc, &frame);
		}
#endif
		return ipc_server_conv_lift_submit_framed(ipc_server_get_conv(), lift_owner(ics), args, ch, ch_is_dxgi,
		                                          &frame, out_frame_id);
	}
	// Not a stream of this connection: non-fatal, the handle is released here.
	weave_submit_release_handles(handles, handle_count);
	return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
}

xrt_result_t
ipc_handle_lift_acquire_result(volatile struct ipc_client_state *ics,
                               uint64_t stream_id,
                               bool *out_ready,
                               struct ipc_lift_result *out_lift_result)
{
	IPC_TRACE_MARKER();
	*out_ready = false;
	U_ZERO(out_lift_result);
	xrt_result_t auth = require_lift_client(ics, "lift_acquire_result");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		return ipc_server_conv_lift_acquire(ipc_server_get_conv(), lift_owner(ics), stream_id, out_ready,
		                                    out_lift_result);
	}
	return XRT_ERROR_OUTPUT_REQUEST_FAILURE; // unknown stream: non-fatal
}

xrt_result_t
ipc_handle_lift_get_output(volatile struct ipc_client_state *ics,
                           uint64_t stream_id,
                           bool *out_have_output,
                           uint32_t *out_width,
                           uint32_t *out_height,
                           uint32_t *out_format,
                           uint32_t max_handle_count,
                           xrt_graphics_buffer_handle_t *out_handles,
                           uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_format = 0;
	*out_handle_count = 0;
	xrt_result_t auth = require_lift_client(ics, "lift_get_output");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (max_handle_count < 1) {
		return XRT_SUCCESS;
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		xrt_graphics_buffer_handle_t ch = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
		if (ipc_server_conv_lift_export_output(ipc_server_get_conv(), lift_owner(ics), stream_id, false, &ch,
		                                       out_width, out_height, out_format)) {
			// Service-owned: the transport DuplicateHandle's it into the caller.
			out_handles[0] = ch;
			*out_handle_count = 1;
			*out_have_output = true;
		}
		return XRT_SUCCESS;
	}
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_lift_get_depth_output(volatile struct ipc_client_state *ics,
                                 uint64_t stream_id,
                                 bool *out_have_depth,
                                 uint32_t *out_width,
                                 uint32_t *out_height,
                                 uint32_t *out_format,
                                 uint32_t max_handle_count,
                                 xrt_graphics_buffer_handle_t *out_handles,
                                 uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();
	*out_have_depth = false;
	*out_width = 0;
	*out_height = 0;
	*out_format = 0;
	*out_handle_count = 0;
	xrt_result_t auth = require_lift_client(ics, "lift_get_depth_output");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (max_handle_count < 1) {
		return XRT_SUCCESS;
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		xrt_graphics_buffer_handle_t ch = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
		if (ipc_server_conv_lift_export_output(ipc_server_get_conv(), lift_owner(ics), stream_id, true, &ch,
		                                       out_width, out_height, out_format)) {
			// Service-owned: the transport DuplicateHandle's it into the caller.
			out_handles[0] = ch;
			*out_handle_count = 1;
			*out_have_depth = true;
		}
		return XRT_SUCCESS;
	}
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_lift_get_fence(volatile struct ipc_client_state *ics,
                          uint64_t stream_id,
                          bool *out_have_fence,
                          uint32_t max_handle_count,
                          xrt_graphics_sync_handle_t *out_handles,
                          uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();
	*out_have_fence = false;
	*out_handle_count = 0;
	xrt_result_t auth = require_lift_client(ics, "lift_get_fence");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (max_handle_count < 1) {
		return XRT_SUCCESS;
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		xrt_graphics_sync_handle_t ch = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
		if (ipc_server_conv_lift_export_fence(ipc_server_get_conv(), lift_owner(ics), stream_id, &ch)) {
			out_handles[0] = ch;
			*out_handle_count = 1;
			*out_have_fence = true;
		}
		return XRT_SUCCESS;
	}
	return XRT_SUCCESS;
}

/*!
 * Varlen reply: struct ipc_lift_acquire_blob_reply {result, ready, frame_id,
 * source_time, format, byte_count, camera_bytes, facts_bytes, failed,
 * failure_reason}, then -- only when result is XRT_SUCCESS and ready --
 * camera_bytes of camera-block JSON and facts_bytes of facts JSON (spec 6, no
 * NUL, on the size query and the delivery alike), then -- only when capacity
 * >= byte_count -- byte_count blob bytes in ONE send. With a smaller capacity
 * the blob stays latched service-side for the second call. A failed
 * conversion (spec 6) is ready = false, failed = true, no payload.
 * Rejections ride in reply.result over a healthy pipe.
 */
xrt_result_t
ipc_handle_lift_acquire_blob(volatile struct ipc_client_state *ics, uint64_t stream_id, uint64_t capacity)
{
	IPC_TRACE_MARKER();
	struct ipc_message_channel *imc = (struct ipc_message_channel *)&ics->imc;
	struct ipc_lift_acquire_blob_reply reply = XRT_STRUCT_INIT;
	reply.result = require_lift_client(ics, "lift_acquire_blob");
	uint8_t *bytes = NULL;
	struct ipc_server_conv_blob_extra extra = {0};

	if (reply.result == XRT_SUCCESS && ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		// #2003: the GAUSSIANS photo facade over the job lane (G8).
		uint64_t cap = capacity > IPC_LIFT_BLOB_MAX_BYTES ? IPC_LIFT_BLOB_MAX_BYTES : capacity;
		struct xrt_lift_blob_info info = {0};
		bool ready = false;
		reply.result = ipc_server_conv_lift_acquire_blob_ex(ipc_server_get_conv(), lift_owner(ics), stream_id,
		                                                    cap, &ready, &info, &bytes, &extra);
		reply.ready = ready;
		reply.frame_id = info.frame_id;
		reply.source_time = info.source_time;
		reply.format = info.format;
		reply.byte_count = info.byte_count;
		reply.failed = extra.failed;
		reply.failure_reason = extra.failure_reason;
		const size_t cam_n = extra.camera_json != NULL ? strlen(extra.camera_json) : 0;
		const size_t facts_n = extra.facts_json != NULL ? strlen(extra.facts_json) : 0;
		if (ready && cam_n <= IPC_LIFT_BLOB_JSON_MAX_BYTES && facts_n <= IPC_LIFT_BLOB_JSON_MAX_BYTES) {
			reply.camera_bytes = (uint32_t)cam_n;
			reply.facts_bytes = (uint32_t)facts_n;
		}
		if (reply.result == XRT_SUCCESS && info.byte_count > IPC_LIFT_BLOB_MAX_BYTES) {
			reply.result = XRT_ERROR_ALLOCATION;
			free(bytes);
			bytes = NULL;
		}
	} else if (reply.result == XRT_SUCCESS) {
		reply.result = XRT_ERROR_OUTPUT_REQUEST_FAILURE; // unknown stream: non-fatal
	}

	xrt_result_t xret = ipc_send(imc, &reply, sizeof(reply));
	const bool payload = xret == XRT_SUCCESS && reply.result == XRT_SUCCESS && reply.ready;
	if (payload && reply.camera_bytes > 0) {
		xret = ipc_send(imc, extra.camera_json, reply.camera_bytes);
	}
	if (payload && xret == XRT_SUCCESS && reply.facts_bytes > 0) {
		xret = ipc_send(imc, extra.facts_json, reply.facts_bytes);
	}
	if (payload && xret == XRT_SUCCESS && bytes != NULL && reply.byte_count > 0) {
		xret = ipc_send(imc, bytes, (size_t)reply.byte_count);
	}
	if (xret != XRT_SUCCESS) {
		IPC_ERROR(ics->server, "lift_acquire_blob: failed to send the reply");
	}
	free(bytes);
	free(extra.camera_json);
	free(extra.facts_json);
	return xret;
}

// XR_DXR_lift v3 grew the lift messages (rig per rect; explicit viewpoints
// ride their own call precisely so these stay inside one pipe message).
static_assert(sizeof(struct ipc_lift_weave_rects_msg) <= IPC_BUF_SIZE, "lift_weave_rects message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_lift_weave_rect_viewpoints_msg) <= IPC_BUF_SIZE,
              "lift_weave_rect_viewpoints message exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_lift_submit_frame_msg) <= IPC_BUF_SIZE,
              "lift_submit_frame message exceeds IPC_BUF_SIZE");

/*
 * ADR-053 roadmap 11.2 must-verify (#2005): IPC handle capacity per message
 * and the DIAG row reply size. The generated server receives at most
 * XRT_MAX_IPC_HANDLES handles per message (proto.py: in_ / out_ handle arrays
 * are XRT_MAX_IPC_HANDLES long and a larger count is refused).
 *  - v3 lift_submit_frame: 1 in-handle; lift_get_output / _depth_output /
 *    _fence: 1 out-handle each.
 *  - conv_submit (spec 4): XRT_CONV_WIRE_MAX_SUBMIT_IMAGES images, each with
 *    at most one sync handle -> 2 x 2 = 4 in-handles.
 *  - conv_acquire_result (spec 4): handles ride the separate get-output calls
 *    (the v3 pattern); a combined export would need 4 targets + 1 fence = 5.
 * The status rows cross one per reply, each under the 1 KB DIAG limit, which
 * IS IPC_BUF_SIZE (the generated row replies are asserted above).
 */
static_assert(XRT_CONV_WIRE_MAX_SUBMIT_IMAGES * 2 <= XRT_MAX_IPC_HANDLES,
              "a conv_submit's image + sync handles exceed XRT_MAX_IPC_HANDLES");
static_assert(4 + 1 <= XRT_MAX_IPC_HANDLES, "a combined conv result export (4 targets + fence) exceeds the handle cap");
static_assert(XRT_STATUS_CONV_ROW_REPLY_MAX == IPC_BUF_SIZE, "the DIAG row reply limit must be IPC_BUF_SIZE");
static_assert(XRT_CONV_WIRE_MSG_MAX_BYTES == IPC_BUF_SIZE, "XRT_CONV_WIRE_MSG_MAX_BYTES != IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_conv_hint_interest_msg) <= IPC_BUF_SIZE, "conv_hint_interest exceeds IPC_BUF_SIZE");

/*!
 * conv_hint_interest (ADR-053, the prewarm trigger): a lift-capable session's
 * client sends it once when its instance enabled XR_DXR_lift. The core's
 * PrewarmOn policy decides (interest: warm now; first-create: wait for the
 * first create; start: already warm). Never blocks; a malformed struct is an
 * untrusted-wire failure.
 */
xrt_result_t
ipc_handle_conv_hint_interest(volatile struct ipc_client_state *ics, const struct xrt_conv_wire_hint_interest *hint)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_lift_client(ics, "conv_hint_interest");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (hint->struct_size < sizeof(*hint) || hint->family_version != XRT_CONV_WIRE_FAMILY_VERSION_CURRENT) {
		return XRT_ERROR_IPC_FAILURE;
	}
	ipc_server_conv_hint_interest(ipc_server_get_conv(), lift_owner(ics), hint->task_mask);
	return XRT_SUCCESS;
}

static_assert(sizeof(struct ipc_conv_warm_msg) <= IPC_BUF_SIZE, "conv_warm exceeds IPC_BUF_SIZE");

/*!
 * conv_warm (ADR-053 §6.2, #2029): `displayxr-cli conv warm` on its DIAG
 * connection. Warms the task's selected capability; READY is a no-op; an
 * all-terminal task is retried (the explicit-warm retry trigger, spec §4.3).
 * Never blocks: the reply carries the state before and right after, and the
 * CLI follows the rest through the status rows. A malformed struct is an
 * untrusted-wire failure.
 */
xrt_result_t
ipc_handle_conv_warm(volatile struct ipc_client_state *ics,
                     const struct xrt_conv_wire_task_request *request,
                     uint32_t *out_prev_state,
                     uint32_t *out_state)
{
	IPC_TRACE_MARKER();
	*out_prev_state = 0;
	*out_state = 0;
	xrt_result_t auth = require_lift_client(ics, "conv_warm");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (request->struct_size < sizeof(*request) ||
	    request->family_version != XRT_CONV_WIRE_FAMILY_VERSION_CURRENT) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_server_conv_warm(ipc_server_get_conv(), request->task, out_prev_state, out_state);
}

/*
 * XR_DXR_lift spec 4 (ADR-053 P3, #2054): the conv_* family. Same callers as
 * the v3 lift calls (require_lift_client), same connection-owned streams
 * (lift_owner). Spec-4 streams are ordinary core-route streams, so submit /
 * export / priority / stats / destroy stay the v3 lift_* calls.
 */

static_assert(sizeof(struct ipc_conv_enum_task_reply) <= IPC_BUF_SIZE, "conv_enum_task reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_conv_stream_create_msg) <= IPC_BUF_SIZE, "conv_stream_create exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_conv_acquire_result_reply) <= IPC_BUF_SIZE,
              "conv_acquire_result reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_conv_poll_event_reply) <= IPC_BUF_SIZE, "conv_poll_event reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_conv_submit_frame_msg) <= IPC_BUF_SIZE, "conv_submit_frame exceeds IPC_BUF_SIZE");

static bool
conv_header_ok(uint32_t struct_size, uint32_t family_version, size_t min_size)
{
	return struct_size >= min_size && family_version == XRT_CONV_WIRE_FAMILY_VERSION_CURRENT;
}

xrt_result_t
ipc_handle_conv_get_generation(volatile struct ipc_client_state *ics, struct xrt_conv_wire_generation *out_generation)
{
	IPC_TRACE_MARKER();
	U_ZERO(out_generation);
	xrt_result_t auth = require_lift_client(ics, "conv_get_generation");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	ipc_server_conv_v4_get_generation(ipc_server_get_conv(), lift_owner(ics), out_generation);
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_conv_enum_task(volatile struct ipc_client_state *ics,
                          uint32_t task,
                          struct xrt_conv_wire_task_desc *out_desc,
                          uint64_t *out_image_kinds,
                          uint64_t *out_export_kinds)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_lift_client(ics, "conv_enum_task");
	if (auth != XRT_SUCCESS) {
		U_ZERO(out_desc);
		*out_image_kinds = 0;
		*out_export_kinds = 0;
		return auth;
	}
	return ipc_server_conv_v4_enum_task(ipc_server_get_conv(), lift_owner(ics), task, out_desc, out_image_kinds,
	                                    out_export_kinds);
}

xrt_result_t
ipc_handle_conv_request_warm(volatile struct ipc_client_state *ics, const struct xrt_conv_wire_task_request *request)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_lift_client(ics, "conv_request_warm");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (!conv_header_ok(request->struct_size, request->family_version, sizeof(*request))) {
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
	return ipc_server_conv_v4_warm(ipc_server_get_conv(), lift_owner(ics), request->task);
}

xrt_result_t
ipc_handle_conv_stream_create(volatile struct ipc_client_state *ics,
                              const struct xrt_conv_wire_stream_desc *desc,
                              uint64_t required_outputs,
                              uint32_t legacy_mode,
                              float input_scale,
                              struct xrt_conv_wire_stream_created *out_created)
{
	IPC_TRACE_MARKER();
	U_ZERO(out_created);
	xrt_result_t auth = require_lift_client(ics, "conv_stream_create");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (!conv_header_ok(desc->struct_size, desc->family_version, sizeof(*desc))) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_server_conv_v4_stream_create(ipc_server_get_conv(), lift_owner(ics), desc, required_outputs,
	                                        legacy_mode, input_scale, out_created);
}

/*
 * XR_DXR_lift spec 5 (#2178): read-only candidates + the per-create
 * preference hint. Same callers as the rest of the family.
 */

static_assert(sizeof(struct ipc_conv_enum_candidates_reply) <= IPC_BUF_SIZE,
              "conv_enum_candidates reply exceeds IPC_BUF_SIZE");
static_assert(sizeof(struct ipc_conv_stream_create_v5_msg) <= IPC_BUF_SIZE,
              "conv_stream_create_v5 exceeds IPC_BUF_SIZE");

xrt_result_t
ipc_handle_conv_enum_candidates(volatile struct ipc_client_state *ics,
                                uint32_t task,
                                uint32_t index,
                                uint32_t *out_count,
                                struct xrt_conv_wire_generation *out_generation,
                                struct xrt_conv_wire_candidate *out_candidate)
{
	IPC_TRACE_MARKER();
	*out_count = 0;
	U_ZERO(out_generation);
	U_ZERO(out_candidate);
	xrt_result_t auth = require_lift_client(ics, "conv_enum_candidates");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	return ipc_server_conv_v5_enum_candidates(ipc_server_get_conv(), lift_owner(ics), task, index, out_count,
	                                          out_generation, out_candidate);
}

xrt_result_t
ipc_handle_conv_stream_create_v5(volatile struct ipc_client_state *ics,
                                 const struct xrt_conv_wire_stream_desc *desc,
                                 uint64_t required_outputs,
                                 uint32_t legacy_mode,
                                 float input_scale,
                                 const struct xrt_conv_wire_provider_pref *pref,
                                 struct xrt_conv_wire_stream_created *out_created)
{
	IPC_TRACE_MARKER();
	U_ZERO(out_created);
	xrt_result_t auth = require_lift_client(ics, "conv_stream_create_v5");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (!conv_header_ok(desc->struct_size, desc->family_version, sizeof(*desc)) ||
	    !conv_header_ok(pref->struct_size, pref->family_version, sizeof(*pref))) {
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
	// Untrusted wire: terminate the string before anything reads it.
	char hint[XRT_CONV_WIRE_PREFERENCE_MAX];
	memcpy(hint, (const void *)pref->provider, sizeof(hint));
	hint[sizeof(hint) - 1] = '\0';
	return ipc_server_conv_v5_stream_create(ipc_server_get_conv(), lift_owner(ics), desc, required_outputs,
	                                        legacy_mode, input_scale, hint, out_created);
}

xrt_result_t
ipc_handle_conv_stream_reset(volatile struct ipc_client_state *ics, uint64_t stream_id)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_lift_client(ics, "conv_stream_reset");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->lift_owner == 0) {
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	return ipc_server_conv_v4_stream_reset(ipc_server_get_conv(), ics->lift_owner, stream_id);
}

xrt_result_t
ipc_handle_conv_acquire_result(volatile struct ipc_client_state *ics,
                               uint64_t stream_id,
                               bool *out_ready,
                               bool *out_discontinuity,
                               struct ipc_lift_result *out_lift_result,
                               struct xrt_conv_wire_result *out_meta)
{
	IPC_TRACE_MARKER();
	*out_ready = false;
	*out_discontinuity = false;
	U_ZERO(out_lift_result);
	U_ZERO(out_meta);
	xrt_result_t auth = require_lift_client(ics, "conv_acquire_result");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->lift_owner == 0 || !ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE; // only core-route streams carry spec-4 metadata
	}
	return ipc_server_conv_v4_acquire(ipc_server_get_conv(), ics->lift_owner, stream_id, out_ready,
	                                  out_discontinuity, out_lift_result, out_meta);
}

xrt_result_t
ipc_handle_conv_submit_frame(volatile struct ipc_client_state *ics,
                             const struct ipc_arg_lift_submit *args,
                             const struct xrt_conv_wire_image *image,
                             uint32_t region_x,
                             uint32_t region_y,
                             uint64_t *out_frame_id,
                             const xrt_graphics_buffer_handle_t *handles,
                             uint32_t handle_count)
{
	IPC_TRACE_MARKER();
	*out_frame_id = 0;
	xrt_result_t auth = require_lift_client(ics, "conv_submit_frame");
	if (auth != XRT_SUCCESS) {
		weave_submit_release_handles(handles, handle_count);
		return auth;
	}
	bool fence = image->sync_kind == XRT_CONV_SYNC_FENCE_NT;
#if !defined(XRT_OS_WINDOWS)
	// Step E: a sync_file or a timeline semaphore fd rides as the second handle.
	fence = fence || image->sync_kind == XRT_CONV_SYNC_SYNC_FD || image->sync_kind == XRT_CONV_SYNC_VK_SEMAPHORE_FD;
#endif
	if (handle_count < (fence ? 2u : 1u) || !ipc_server_conv_owns_stream(ipc_server_get_conv(), args->stream_id)) {
		weave_submit_release_handles(handles, handle_count);
		return handle_count < 1 ? XRT_ERROR_IPC_FAILURE : XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	struct conv_input_import in;
	memset(&in, 0, sizeof(in));
	in.handle = handles[0];
	in.sync_handle = fence ? handles[1] : XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	switch (image->memory_kind) {
	case XRT_CONV_MEM_WIN32_NT_HANDLE: in.kind = CONV_INPUT_NT; break;
	case XRT_CONV_MEM_WIN32_KMT_HANDLE:
		in.kind = CONV_INPUT_DXGI;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
		if ((size_t)in.handle & 1) {
			in.handle = (HANDLE)((size_t)in.handle - 1); // legacy DXGI handles cross low-bit tagged
		}
#endif
		break;
	case XRT_CONV_MEM_CPU: in.kind = CONV_INPUT_CPU; break;
#if !defined(XRT_OS_WINDOWS)
	// Step E: the POSIX GPU kinds (the CPU table's GPU glue imports them).
	case XRT_CONV_MEM_IOSURFACE: in.kind = CONV_INPUT_IOSURFACE; break;
	case XRT_CONV_MEM_VK_OPAQUE_FD: in.kind = CONV_INPUT_OPAQUE_FD; break;
	case XRT_CONV_MEM_DMABUF: in.kind = CONV_INPUT_DMABUF; break;
#endif
	default:
		weave_submit_release_handles(handles, handle_count);
		return XRT_ERROR_INPUT_UNSUPPORTED; // a kind the service does not take (validated client-side)
	}
	if (handle_count > (fence ? 2u : 1u)) {
		weave_submit_release_handles(handles + (fence ? 2 : 1), handle_count - (fence ? 2u : 1u));
	}
	in.sync_kind = image->sync_kind;
	in.sync_value = image->sync_acquire_value;
	in.x = region_x;
	in.y = region_y;
	in.cpu_row_pitch = image->row_stride;
	in.cpu_bgra = image->format == XRT_CONV_FMT_BGRA8_UNORM || image->format == XRT_CONV_FMT_BGRA8_SRGB;
#if !defined(XRT_OS_WINDOWS)
	in.img_w = image->width;
	in.img_h = image->height;
	in.img_format = image->format;
	in.drm_modifier = image->drm_modifier;
#endif
	// ADR-048: the session's window is the lifted rect, as for the v3 submit.
	struct xrt_lift_rect_frame frame = {0};
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	struct xrt_system_compositor *fxsysc = lift_xsysc(ics);
	if (fxsysc != NULL) {
		comp_d3d11_service_conv_rect_frame(fxsysc, ics->xc, &frame);
	}
#endif
	// ADR-053 P5: no window (and no compositor helper filled the panel): the
	// panel's size, still invalid -- ipc_server_conv_submit_rect fits the
	// submitted extent's aspect inside it.
	if (!frame.valid && !(frame.width_m > 0.0f) && ics->server != NULL && ics->server->xsysc != NULL) {
		frame.width_m = ics->server->xsysc->info.display_width_m;
		frame.height_m = ics->server->xsysc->info.display_height_m;
	}
	return ipc_server_conv_v4_submit(ipc_server_get_conv(), lift_owner(ics), args, &in, &frame, out_frame_id);
}

xrt_result_t
ipc_handle_conv_get_cpu_output(volatile struct ipc_client_state *ics,
                               uint64_t stream_id,
                               bool *out_have_output,
                               uint32_t *out_width,
                               uint32_t *out_height,
                               uint32_t *out_format,
                               uint64_t *out_bytes,
                               uint32_t max_handle_count,
                               xrt_graphics_buffer_handle_t *out_handles,
                               uint32_t *out_handle_count)
{
	IPC_TRACE_MARKER();
	*out_have_output = false;
	*out_width = 0;
	*out_height = 0;
	*out_format = 0;
	*out_bytes = 0;
	*out_handle_count = 0;
	xrt_result_t auth = require_lift_client(ics, "conv_get_cpu_output");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (max_handle_count < 1 || ics->lift_owner == 0) {
		return XRT_SUCCESS;
	}
	xrt_graphics_buffer_handle_t h = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	if (ipc_server_conv_v4_cpu_output(ipc_server_get_conv(), ics->lift_owner, stream_id, &h, out_width, out_height,
	                                  out_format, out_bytes)) {
		// Glue-owned: the transport DuplicateHandle's it into the caller.
		out_handles[0] = h;
		*out_handle_count = 1;
		*out_have_output = true;
	}
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_conv_poll_event(volatile struct ipc_client_state *ics, bool *out_has_event, struct xrt_conv_wire_event *out_event)
{
	IPC_TRACE_MARKER();
	*out_has_event = false;
	U_ZERO(out_event);
	xrt_result_t auth = require_lift_client(ics, "conv_poll_event");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->lift_owner == 0) {
		return XRT_SUCCESS; // never latched: no events
	}
	return ipc_server_conv_v4_poll_event(ipc_server_get_conv(), ics->lift_owner, out_has_event, out_event);
}

xrt_result_t
ipc_handle_lift_weave_rect_viewpoints(volatile struct ipc_client_state *ics,
                                      const struct ipc_arg_lift_rect_viewpoints *args)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_present_owner(ics, "lift_weave_rect_viewpoints");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (args->viewpoint_count == 0 || args->viewpoint_count > IPC_LIFT_MAX_VIEWS) {
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
	if (ics->lift_staged_vps_count >= IPC_LIFT_WEAVE_RECTS_MAX) {
		return XRT_ERROR_WEAVE_REFUSED; // more than one weave submit's worth: drop
	}
	// Staged until the next lift_weave_rects on this connection (which clears it).
	struct ipc_arg_lift_rect_viewpoints *slot =
	    (struct ipc_arg_lift_rect_viewpoints *)&ics->lift_staged_vps[ics->lift_staged_vps_count];
	*slot = *args;
	ics->lift_staged_vps_count++;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_handle_lift_weave_rects(volatile struct ipc_client_state *ics, const struct ipc_arg_lift_weave_rects *args)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_present_owner(ics, "lift_weave_rects");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ics->xc == NULL) {
		return XRT_ERROR_IPC_SESSION_NOT_CREATED;
	}
	if (args->count > IPC_LIFT_WEAVE_RECTS_MAX) {
		return XRT_ERROR_IPC_FAILURE; // untrusted wire
	}
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR) || defined(XRT_HAVE_VK_CONV_SERVICE)
	// The POSIX arm (ADR-053 P5 step C): the macOS / desktop-Linux Vulkan weave
	// engines lift through vk_conv_weave; the wire and this conversion are shared.
	struct xrt_lift_weave_rect rects[IPC_LIFT_WEAVE_RECTS_MAX];
	for (uint32_t i = 0; i < args->count; i++) {
		const struct ipc_lift_weave_rect *w = &args->rects[i];
		U_ZERO(&rects[i]);
		rects[i].stream_id = w->stream_id;
		rects[i].rect_index = w->rect_index;
		rects[i].has_params = w->has_params != 0;
		rects[i].params.struct_size = (uint32_t)sizeof(rects[i].params);
		rects[i].params.convergence = w->convergence;
		rects[i].params.strength = w->strength;
		rects[i].params.inpaint = w->inpaint;
		rects[i].params.view_count = w->view_count > IPC_LIFT_MAX_VIEWS ? IPC_LIFT_MAX_VIEWS : w->view_count;
		rects[i].params.focal_px = w->focal_px;
		rects[i].has_view_control = w->has_view_control != 0;
		rects[i].view_control = w->view_control;
		rects[i].rig = w->rig;
		rects[i].depth_cursor = w->depth_cursor != 0;
		rects[i].depth_cursor_flags = w->depth_cursor_flags;
		// XR_DXR_lift v3: this rect's EXPLICIT viewpoints, staged by
		// lift_weave_rect_viewpoints just before (none staged = tracked).
		if (w->viewpoint_count > 0) {
			for (uint32_t k = 0; k < ics->lift_staged_vps_count; k++) {
				const struct ipc_arg_lift_rect_viewpoints *sv =
				    (const struct ipc_arg_lift_rect_viewpoints *)&ics->lift_staged_vps[k];
				if (sv->stream_id == w->stream_id) {
					uint32_t n = sv->viewpoint_count > XRT_LIFT_MAX_VIEWS ? XRT_LIFT_MAX_VIEWS
					                                                      : sv->viewpoint_count;
					rects[i].viewpoint_floats = 3 * n;
					memcpy(rects[i].viewpoints, sv->viewpoints, (size_t)n * 3 * sizeof(float));
					break;
				}
			}
		}
	}
	ics->lift_staged_vps_count = 0;
#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (!comp_d3d11_service_lift_set_weave_rects(ics->xc, lift_owner(ics), args->count, rects)) {
#else
	if (!comp_multi_weave_lift_set_rects(ics->xc, lift_owner(ics), args->count, rects)) {
#endif
		// A rect naming a stream this connection does not own (or a non-SBS/NVIEW
		// one): refused, non-fatal. The submit then weaves those rects as drawn.
		return XRT_ERROR_WEAVE_REFUSED;
	}
	return XRT_SUCCESS;
#else
	return args->count == 0 ? XRT_SUCCESS : XRT_ERROR_FEATURE_NOT_SUPPORTED;
#endif
}

xrt_result_t
ipc_handle_lift_stream_set_priority(volatile struct ipc_client_state *ics, uint64_t stream_id, uint32_t priority)
{
	IPC_TRACE_MARKER();
	xrt_result_t auth = require_lift_client(ics, "lift_stream_set_priority");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		return ipc_server_conv_lift_set_priority(ipc_server_get_conv(), lift_owner(ics), stream_id, priority);
	}
	return XRT_ERROR_OUTPUT_REQUEST_FAILURE; // unknown stream: non-fatal
}

xrt_result_t
ipc_handle_lift_stream_stats(volatile struct ipc_client_state *ics,
                             uint64_t stream_id,
                             struct xrt_lift_stream_stats *out_stats)
{
	IPC_TRACE_MARKER();
	U_ZERO(out_stats);
	xrt_result_t auth = require_lift_client(ics, "lift_stream_stats");
	if (auth != XRT_SUCCESS) {
		return auth;
	}
	if (ipc_server_conv_owns_stream(ipc_server_get_conv(), stream_id)) {
		return ipc_server_conv_lift_stats(ipc_server_get_conv(), lift_owner(ics), stream_id, out_stats);
	}
	return XRT_ERROR_OUTPUT_REQUEST_FAILURE; // unknown stream: non-fatal
}


/*
 *
 * The workspace on N screens (ADR-052, XR_DXR_spatial_workspace v25).
 *
 */

#if !defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
//! No multi-presenter compositor here: list every screen, the system default as the one presenter.
static void
workspace_screens_fill_single(const struct xrt_screen_list *list, struct ipc_workspace_screen_list *out)
{
	for (uint32_t i = 0; i < list->count && i < XRT_SCREEN_LIST_MAX && out->count < IPC_WORKSPACE_MAX_SCREENS;
	     i++) {
		const struct xrt_screen *x = &list->screens[i];
		if (x->desktop_width == 0 || x->desktop_height == 0) {
			continue;
		}
		struct ipc_workspace_screen *w = &out->screens[out->count++];
		w->id = x->id;
		w->desktop_x = x->desktop_left;
		w->desktop_y = x->desktop_top;
		w->desktop_w = x->desktop_width;
		w->desktop_h = x->desktop_height;
		w->width_m = x->info.width_m > 0.0f ? x->info.width_m : (float)x->physical_width_mm / 1000.0f;
		w->height_m = x->info.height_m > 0.0f ? x->info.height_m : (float)x->physical_height_mm / 1000.0f;
		w->nominal_viewer_m[0] = x->info.nominal_viewer_x_m;
		w->nominal_viewer_m[1] = x->info.nominal_viewer_y_m;
		w->nominal_viewer_m[2] = x->info.nominal_viewer_z_m;
		(void)snprintf(w->plugin_id, sizeof(w->plugin_id), "%s", x->plugin_id);
		if ((x->flags & XRT_SCREEN_FLAG_TRACKED) != 0) {
			w->flags |= 8u; // XR_WORKSPACE_SCREEN_TRACKED_BIT_DXR
		}
		if (x->plugin_id[0] != '\0') {
			w->flags |= 2u; // XR_WORKSPACE_SCREEN_3D_BIT_DXR
		}
		if ((x->flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) != 0) {
			w->flags |= 1u | 4u; // PRIMARY | PRESENTER
		}
	}
}
#endif

xrt_result_t
ipc_handle_workspace_enumerate_screens(volatile struct ipc_client_state *_ics,
                                       struct ipc_workspace_screen_list *out_list)
{
	IPC_TRACE_MARKER();
	struct ipc_server *s = _ics->server;
	memset(out_list, 0, sizeof(*out_list));

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL || !comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	// Re-read the registry so the answer is never staler than the call (a
	// change found here also raises SCREENS_CHANGED for any later drain).
	workspace_refresh_screens(s, false);
	// Only a workspace controller's enumeration subscribes it to the event.
	const bool is_controller = _ics->client_state.client_class == XRT_CLIENT_CLASS_CONTROLLER;
	if (!comp_d3d11_service_workspace_get_screens(s->xsysc, is_controller, out_list)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return XRT_SUCCESS;
#else
	if (s->xinst == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
	if (list == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	if (xrt_instance_enumerate_displays(s->xinst, list) == XRT_SUCCESS) {
		workspace_screens_fill_single(list, out_list);
	}
	free(list);
	return XRT_SUCCESS;
#endif
}

xrt_result_t
ipc_handle_workspace_set_window_placement(volatile struct ipc_client_state *_ics,
                                          uint32_t client_id,
                                          const struct ipc_workspace_window_placement *placement)
{
	IPC_TRACE_MARKER();
	xrt_result_t authz = require_workspace_controller(_ics, "workspace_set_window_placement");
	if (authz != XRT_SUCCESS) {
		return authz;
	}
	struct ipc_server *s = _ics->server;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	IPC_INFO(s, "Workspace: set_window_placement client_id=%u screen=0x%llx pos=(%.3f,%.3f,%.3f) size=%.3fx%.3f",
	         client_id, (unsigned long long)placement->screen_id, placement->pose.position.x,
	         placement->pose.position.y, placement->pose.position.z, placement->width_m, placement->height_m);

	// Same addressing as workspace_set_window_pose: 1000+slot, else by id.
	if (client_id >= 1000) {
		return comp_d3d11_service_workspace_set_window_placement(s->xsysc, NULL, (int)(client_id - 1000),
		                                                         placement);
	}
	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id); // #957
	if (target_xc == NULL) {
		IPC_WARN(s, "Workspace: set_window_placement - client %u not found", client_id);
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_d3d11_service_workspace_set_window_placement(s->xsysc, target_xc, -1, placement);
#else
	// One presenter, no per-screen mapping: only the primary's space exists.
	if (placement->screen_id != 0) {
		struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
		bool primary = false;
		if (list != NULL && s->xinst != NULL &&
		    xrt_instance_enumerate_displays(s->xinst, list) == XRT_SUCCESS) {
			const struct xrt_screen *x = xrt_screen_list_find(list, placement->screen_id);
			primary = x != NULL && (x->flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) != 0;
		}
		free(list);
		if (!primary) {
			return XRT_ERROR_INPUT_UNSUPPORTED;
		}
	}
	return ipc_handle_workspace_set_window_pose(_ics, client_id, &placement->pose, placement->width_m,
	                                            placement->height_m);
#endif
}

xrt_result_t
ipc_handle_workspace_get_window_placement(volatile struct ipc_client_state *_ics,
                                          uint32_t client_id,
                                          struct ipc_workspace_window_placement *out_placement)
{
	IPC_TRACE_MARKER();
	struct ipc_server *s = _ics->server;
	memset(out_placement, 0, sizeof(*out_placement));

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	if (s->xsysc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (client_id >= 1000) {
		return comp_d3d11_service_workspace_get_window_placement(s->xsysc, NULL, (int)(client_id - 1000),
		                                                         out_placement);
	}
	struct xrt_compositor *target_xc = find_client_xc_by_id(s, client_id); // #957
	if (target_xc == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return comp_d3d11_service_workspace_get_window_placement(s->xsysc, target_xc, -1, out_placement);
#else
	xrt_result_t xret = ipc_handle_workspace_get_window_pose(_ics, client_id, &out_placement->pose,
	                                                         &out_placement->width_m, &out_placement->height_m);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
	if (list != NULL && s->xinst != NULL && xrt_instance_enumerate_displays(s->xinst, list) == XRT_SUCCESS) {
		for (uint32_t i = 0; i < list->count && i < XRT_SCREEN_LIST_MAX; i++) {
			if ((list->screens[i].flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) != 0) {
				out_placement->screen_id = list->screens[i].id;
				break;
			}
		}
	}
	free(list);
	return XRT_SUCCESS;
#endif
}
