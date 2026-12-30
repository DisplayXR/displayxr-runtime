// Copyright 2018-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Holds session related functions.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Moshi Turner <moshiturner@protonmail.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup oxr_main
 */

#include "oxr_frame_sync.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_session.h"
#include "xrt/xrt_config_build.h" // IWYU pragma: keep
#include "xrt/xrt_config_have.h"  // IWYU pragma: keep
#include "xrt/xrt_config_os.h"    // IWYU pragma: keep

#ifdef XR_USE_PLATFORM_XLIB
#include "xrt/xrt_gfx_xlib.h" // IWYU pragma: keep

#endif // XR_USE_PLATFORM_XLIB

#ifdef XRT_HAVE_VULKAN
#include "xrt/xrt_gfx_vk.h" // IWYU pragma: keep

#endif // XRT_HAVE_VULKAN

#if defined(XRT_HAVE_VK_NATIVE_COMPOSITOR) && defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
// comp_vk_native_xlib_handle — the Display*/Window pair from
// XR_DXR_xlib_window_binding, packed for comp_vk_native_compositor_create's
// single type-erased window-handle param.
#include "vk_native/comp_vk_native_window_xcb.h"
#endif

#ifdef XRT_OS_ANDROID
#include "android/android_globals.h"
#include "android/android_custom_surface.h"
#include <sys/system_properties.h>
#endif

#include "os/os_time.h"

#include "util/u_rendering_modes.h"
#include "util/u_screen_modes.h"
#include "util/u_debug.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_visibility_mask.h"
#include "util/u_verify.h"
#include "util/u_canvas.h" // XR_DXR_display_zones zone-scoped locate
#include "util/u_rear_budget.h" // XR_DXR_depth_budget policy state machine
#include "util/u_camera_profile.h"

#include "math/m_api.h"
#include "math/m_view_rig_follow.h"
#include "math/m_view_rig_point.h"
#include "xrt/xrt_rig_travel.h"
#include "math/m_mathinclude.h"
#include "math/m_space.h"

// Shared Kooima rig math (#396 W7): the xrt-typed FOV-only wrapper over
// displayxr-common's type-neutral core — the same core every app/engine
// consumer links through the OpenXR-typed wrapper, so runtime render-ready
// views ≡ app-from-raw views by construction (XR_DXR_view_rig guarantee).
#include "displayxr_math_xrt.h"

// MUST precede oxr_objects.h → oxr_extension_support.h: that header defines
// OXR_HAVE_DXR_xlib_window_binding only when XR_DXR_xlib_window_binding is
// already defined. Including the ext header here (desktop Linux) makes the
// handle-class app-window extraction block in xrCreateSession compile + fire,
// so has_external_window/EXT_APP_MODE are set and the runtime does
// window-scoped (not display-scoped) Kooima. Order bug otherwise → the block
// silently compiles out and every Linux handle app fell back to display-scoped.
#if defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
#include "openxr/XR_DXR_xlib_window_binding.h"
#endif

#include "oxr_objects.h"
#include "oxr_hosted_raw_views_rule.h"
#include "oxr_service_link.h"
#include "oxr_session_window_binding.h"
#include "oxr_workspace_window_linux.h"
#include "oxr_mcp_tools.h"
#include "oxr_logger.h"
#include "oxr_two_call.h"
#include "oxr_handle.h"
#include "oxr_chain.h"
#include "oxr_api_verify.h"
#include "oxr_pretty_print.h"
#include "oxr_segment_views.h"
#include "oxr_conversions.h"
#include "oxr_xret.h"
#include "oxr_legacy_mode_rule.h" // #1510/#1499 mode floor
#include "oxr_mode_observed_rule.h" // #2801 compositor-moved mode -> event

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>

// Vendor-neutral display metric types (eye positions, window metrics, Kooima FOV)
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_viewer_tracking.h" // ADR-054 N6 Part 2: the trunk viewer source

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty_interface.h"
#endif

#include "multi/comp_multi_private.h"

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
#include "d3d11/comp_d3d11_compositor.h"
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
#include "d3d12/comp_d3d12_compositor.h"
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
#include "metal/comp_metal_compositor.h"
#ifdef XRT_HAVE_OPENGL
#include "openxr/XR_DXR_macos_gl_binding.h"
#endif
#endif

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
#include "gl/comp_gl_compositor.h"
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
#include "vk_native/comp_vk_native_compositor.h"
#endif

// IPC-client window metrics (for Chrome WebXR in workspace mode etc.).
// Declared here rather than via ipc_client.h because st_oxr doesn't pull
// the ipc_client include path; the runtime DLL links ipc_client so the
// symbol resolves at link time.
struct xrt_compositor;
struct xrt_window_metrics;
bool
comp_ipc_client_compositor_get_window_metrics(struct xrt_compositor *xc, struct xrt_window_metrics *out_metrics);

// XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4) — same linkage pattern.
// Writes req->report from the service's answer; see ipc_client.h.
struct u_cursor_draw_request;
bool
comp_ipc_client_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req);

// XR_DXR_cursor_depth v7 over IPC (ADR-046 Amendment 3 point 6) — same linkage pattern.
struct u_cursor_measure_request;
struct u_cursor_measure_result;
bool
comp_ipc_client_compositor_set_cursor_measure_request(struct xrt_compositor *xc,
                                                      const struct u_cursor_measure_request *req);
bool
comp_ipc_client_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out);

// Multi-screen M6/M3 over IPC (ADR-047 Amendment 3) — same linkage pattern.
// The table / routing travel by value; see ipc_client.h.
struct xrt_segment_metrics;
void
comp_ipc_client_compositor_segments_enable(struct xrt_compositor *xc, uint64_t pinned_display_id);
bool
comp_ipc_client_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out_metrics);
// ADR-047 Amendment 10 over IPC: this client's effective rendering-mode table,
// from its shared memory (no round trip).
struct xrt_effective_mode_table;
bool
comp_ipc_client_compositor_get_effective_table(struct xrt_compositor *xc, struct xrt_effective_mode_table *out);

// IPC-client DP tracking state (#441 Phase 2) — same linkage pattern as
// above. Consumed ONLY for the derived isTracking value + tracking-state
// event; view poses stay server-computed (ipc_try_get_sr_view_poses).
struct xrt_eye_positions;
bool
comp_ipc_client_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                                       int64_t target_ns,
                                                       struct xrt_eye_positions *out_eyes);

// IPC-client eye-tracking-mode push to the out-of-process DP (#522) — same
// linkage pattern as above. Best-effort; no-op on IPC failure.
void
comp_ipc_client_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode);

// IPC-client HARDWARE 2D/3D request to the out-of-process DP (#533) — same
// linkage pattern. The hardware weave-state, decoupled from per-frame content.
void
comp_ipc_client_compositor_request_display_mode(struct xrt_compositor *xc, uint32_t enable_3d);

// IPC-client CONTENT rendering-mode push to the out-of-process server (#553) —
// same linkage pattern. The atlas recipe (ADR-028), deliberately a separate
// channel from the hardware bit above.
void
comp_ipc_client_compositor_request_rendering_mode(struct xrt_compositor *xc, uint32_t mode_index);

// Same fetch via the SYSTEM compositor (#449) for compositor-less sessions
// (headless XR_MND_headless clients like the WebXR bridge, which have no
// xcn). Same linkage pattern as above.
struct xrt_system_compositor;
bool
comp_ipc_client_system_compositor_get_predicted_eye_positions(struct xrt_system_compositor *xsysc,
                                                              int64_t target_ns,
                                                              struct xrt_eye_positions *out_eyes);

// XR_DXR_display_info v25 over IPC: this client's locates are framed for the
// nominal viewer and ask the service-hosted viewer tracking for nothing. Same
// linkage pattern as above; the system-compositor variant serves sessions
// without an xcn.
bool
comp_ipc_client_compositor_set_fixed_viewer(struct xrt_compositor *xc, bool fixed);
bool
comp_ipc_client_system_compositor_set_fixed_viewer(struct xrt_system_compositor *xsysc, bool fixed);

#ifdef OXR_HAVE_DXR_view_rig
// XR_DXR_view_rig over IPC (#396 W7) — same linkage pattern as above; the
// wire structs come from shared/ipc_protocol.h (include precedent:
// oxr_capture.c / oxr_workspace.c).
#include "shared/ipc_protocol.h"
xrt_result_t
comp_ipc_client_compositor_locate_views_rig(struct xrt_compositor *xc,
                                            const struct ipc_view_rig_info *rig,
                                            int64_t at_timestamp_ns,
                                            uint32_t view_count,
                                            struct ipc_info_locate_views_rig *out_info);
// Bridge-relay variant (headless, xcn == NULL): keyed off the system
// compositor the bridge session always holds. See ipc_client.h.
xrt_result_t
comp_ipc_client_system_compositor_locate_views_rig(struct xrt_system_compositor *xsysc,
                                                   const struct ipc_view_rig_info *rig,
                                                   int64_t at_timestamp_ns,
                                                   uint32_t view_count,
                                                   struct ipc_info_locate_views_rig *out_info);
// Spec 6 (ADR-034 Amendment 9): the service's travelled rig, for the segmented
// locates this client frames itself. See ipc_client.h.
bool
comp_ipc_client_compositor_get_rig_travel(struct xrt_compositor *xc,
                                          int64_t at_timestamp_ns,
                                          struct xrt_pose *out_travel);
#endif

#ifdef XRT_OS_WINDOWS
// GH #227 Tier 0: install / tear down the in-app CBT hook that re-parents
// owned modal popups (file dialogs etc.) from the hidden app HWND onto a
// visible offscreen owner. Implementation lives in oxr_workspace_modal_win32.c.
void
oxr_workspace_modal_win32_init(struct oxr_session *sess, void *app_hwnd);
void
oxr_workspace_modal_win32_fini(struct oxr_session *sess);
#endif


DEBUG_GET_ONCE_NUM_OPTION(ipd, "OXR_DEBUG_IPD_MM", 63)
DEBUG_GET_ONCE_NUM_OPTION(wait_frame_sleep, "OXR_DEBUG_WAIT_FRAME_EXTRA_SLEEP_MS", 0)
DEBUG_GET_ONCE_BOOL_OPTION(frame_timing_spew, "OXR_FRAME_TIMING_SPEW", false)
// Auto hardware 2D on a flat stereo submission (util/u_mono_auto_2d.h). Kill switch.
DEBUG_GET_ONCE_BOOL_OPTION(mono_auto_2d, "DXR_MONO_AUTO_2D", true)
// #2322: a hosted session of an XR_DXR_display_info app takes the RAW view
// contract (oxr_session_views_display_relative). Opt-in; see the census.
DEBUG_GET_ONCE_BOOL_OPTION(hosted_raw_views, "DXR_HOSTED_RAW_VIEWS", false)
DEBUG_GET_ONCE_BOOL_OPTION(cursor_measure, "DXR_CURSOR_MEASURE", true)
// XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): the kill switch for follow
// navigation. A persisted runtime setting (u_setting.c allow-list), the
// environment winning as for every managed name. Default on: the bit only acts
// when an app sets it. Read in the process that applies the follow - the app
// in-process, the SERVICE for IPC clients (ipc_server_handler.c).
DEBUG_GET_ONCE_BOOL_OPTION(view_rig_follow_nav, "DXR_VIEW_RIG_FOLLOW_NAV", true)
DEBUG_GET_ONCE_OPTION(comfort_zone, "DXR_COMFORT_ZONE", NULL)
DEBUG_GET_ONCE_FLOAT_OPTION(comfort_depth_scale, "DXR_COMFORT_DEPTH_SCALE", 1.0f)
DEBUG_GET_ONCE_BOOL_OPTION(hand_tracking_prioritize_conforming, "OXR_HAND_TRACKING_PRIORITIZE_CONFORMING", false)

/*
 * #1499 kill switch. DXR_MODE_FLOOR=0 restores the pre-#1499 behaviour for
 * EXTENSION sessions: xrBeginSession leaves the display in whatever mode it
 * found, and xrRequestDisplayRenderingModeDXR honours a request the session
 * cannot fill. The under-submit clamp then does what it always did (paint the
 * first tiles, leave the rest at the clear colour) — which is the state the
 * issue objected to, kept reachable for one release in case a shipped app
 * turns out to depend on landing in a mode it under-fills.
 *
 * ONE switch for BOTH halves on purpose: a floor without the denial would let
 * an app walk straight back into the mode the floor removed it from, and a
 * denial without the floor would refuse a mode the session is already sitting
 * in. Half of this feature is not a state anyone should be able to bisect into.
 *
 * DEBUG_GET_ONCE_* caches PER TRANSLATION UNIT, so it is read in this file and
 * nowhere else; oxr_api_session.c reaches it through
 * oxr_session_mode_floor_enabled() below. #1510's LEGACY floor is NOT affected
 * — a legacy app was sized for its floored mode at xrGetSystem, so leaving it
 * in a wider one would make the compromise view scale and the mode disagree.
 */
DEBUG_GET_ONCE_BOOL_OPTION(mode_floor, "DXR_MODE_FLOOR", true)

bool
oxr_session_mode_floor_enabled(void)
{
	return debug_get_bool_option_mode_floor();
}

bool
oxr_session_may_move_display_mode(struct oxr_session *sess,
                                  struct xrt_device *head,
                                  bool *out_pinned,
                                  bool *out_service)
{
	/*
	 * #1499: the TWO carve-outs, read in ONE place.
	 *
	 * The begin-time floor and the xrRequestDisplayRenderingModeDXR denial
	 * are the same rule pointing in two directions, so they must agree about
	 * when the runtime is allowed to have an opinion on the display mode at
	 * all. They did not, at first: the denial was written without these, and
	 * the result was that a PINNED session could not re-request the mode it
	 * was already sitting in, and a service-mode client's request was refused
	 * locally instead of reaching the panel-lease holder that owns the answer.
	 * Both directly contradicted the carve-outs the floor documents.
	 *
	 * Hence one helper rather than two copies of the same four lines.
	 *
	 *   - mode_pinned: the device answered
	 *     XRT_DEVICE_PROPERTY_OUTPUT_MODE_PINNED (sim-display's
	 *     SIM_DISPLAY_FORCE_MODE). The pin exists to hold a mode against
	 *     every later request, which is what keeps the N-view under-submit
	 *     path testable at all - so the runtime does not floor it, and it
	 *     does not refuse an app's request on its behalf either (the DEVICE
	 *     refuses, and says so).
	 *   - service_mode: the panel lease, not this session, owns the
	 *     display-global mode (ADR-035 D2). A client's request must be
	 *     FORWARDED to the lease holder; deciding it here would answer a
	 *     question that is not ours.
	 *
	 * The pure decision is @ref oxr_may_demote; this only gathers its inputs.
	 */
	int32_t mode_pinned = 0;
	if (head == NULL ||
	    xrt_device_get_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE_PINNED, &mode_pinned) != XRT_SUCCESS) {
		mode_pinned = 0; // no device, or it doesn't implement the query ⟹ not pinned
	}
	const bool service_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;

	if (out_pinned != NULL) {
		*out_pinned = mode_pinned != 0;
	}
	if (out_service != NULL) {
		*out_service = service_mode;
	}
	return oxr_may_demote(mode_pinned != 0, service_mode);
}

/*!
 * #1499 / ADR-065: tell the in-process native compositor how many views this
 * session can fill, so its V / '1' key paths (u_rendering_modes_key_target_allowed)
 * refuse a mode this session cannot fill - the key-path twin of the begin floor
 * and the request denial, with the same exemptions: no limit (0) when the floor
 * is off, for an orchestrator (workspace controller / bridge relay), for a
 * pinned device and in service mode. A legacy session submits a fixed two
 * views; an extension session one segment's share of its view configuration.
 * IPC sessions are answered by the service, not here.
 */
static void
oxr_session_publish_mode_fill_views(struct oxr_session *sess, struct xrt_device *head, bool legacy_session)
{
	uint32_t fill = 0;
	if (oxr_session_mode_floor_enabled() && !sess->is_active_workspace_controller && !sess->is_bridge_relay &&
	    oxr_session_may_move_display_mode(sess, head, NULL, NULL)) {
		fill = legacy_session ? OXR_LEGACY_MAX_SUBMITTED_VIEWS
		                      : oxr_segment_views_per_segment_capacity(
		                            sess->view_config_view_count != 0 ? sess->view_config_view_count : 2,
		                            sess->view_config_type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR,
		                            head->hmd->view_count);
	}
	if (sess->xcn == NULL) {
		return;
	}
	struct xrt_compositor *xc = &sess->xcn->base;
	(void)xc;
	(void)fill;
#if defined(XRT_HAVE_D3D11_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	if (sess->is_d3d11_native_compositor) {
		comp_d3d11_compositor_set_mode_fill_views(xc, fill);
	}
#endif
#if defined(XRT_HAVE_D3D12_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	if (sess->is_d3d12_native_compositor) {
		comp_d3d12_compositor_set_mode_fill_views(xc, fill);
	}
#endif
#if defined(XRT_HAVE_GL_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	if (sess->is_gl_native_compositor) {
		comp_gl_compositor_set_mode_fill_views(xc, fill);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		comp_vk_native_compositor_set_mode_fill_views(xc, fill);
	}
#endif
#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XRT_OS_MACOS)
	if (sess->is_metal_native_compositor) {
		comp_metal_compositor_set_mode_fill_views(xc, fill);
	}
#endif
}



/*
 *
 * Helpers.
 *
 */

static bool
should_render(XrSessionState state)
{
	switch (state) {
	case XR_SESSION_STATE_VISIBLE:
	case XR_SESSION_STATE_FOCUSED:
	case XR_SESSION_STATE_STOPPING: return true;
	default: return false;
	}
}

XRT_MAYBE_UNUSED static const char *
to_string(XrSessionState state)
{
	switch (state) {
	case XR_SESSION_STATE_UNKNOWN: return "XR_SESSION_STATE_UNKNOWN";
	case XR_SESSION_STATE_IDLE: return "XR_SESSION_STATE_IDLE";
	case XR_SESSION_STATE_READY: return "XR_SESSION_STATE_READY";
	case XR_SESSION_STATE_SYNCHRONIZED: return "XR_SESSION_STATE_SYNCHRONIZED";
	case XR_SESSION_STATE_VISIBLE: return "XR_SESSION_STATE_VISIBLE";
	case XR_SESSION_STATE_FOCUSED: return "XR_SESSION_STATE_FOCUSED";
	case XR_SESSION_STATE_STOPPING: return "XR_SESSION_STATE_STOPPING";
	case XR_SESSION_STATE_LOSS_PENDING: return "XR_SESSION_STATE_LOSS_PENDING";
	case XR_SESSION_STATE_EXITING: return "XR_SESSION_STATE_EXITING";
	case XR_SESSION_STATE_MAX_ENUM: return "XR_SESSION_STATE_MAX_ENUM";
	default: return "";
	}
}

/*!
 * Get the eye positions for @p target_ns from the session's compositor
 * (ADR-054 §4.1 / N6 Part 1, #2144): xrLocateViews passes the frame's
 * displayTime (monotonic), so the eyes the app renders for are the eyes at
 * the instant its pixels are seen — the DP's own target-time slot when it
 * has one; a DP without the slot keeps the vendor's "latest" prediction
 * unchanged (today's behaviour).
 * Returns false if eye tracking is not available.
 */
static bool
oxr_session_get_predicted_eye_positions_raw(struct oxr_session *sess,
                                            int64_t target_ns,
                                            struct xrt_eye_positions *out_eye_pos)
{
	if (sess == NULL || sess->xcn == NULL || out_eye_pos == NULL) {
		return false;
	}

	// Each compositor now passes xrt_eye_positions through directly from the
	// display processor — no left/right decomposition, N-view aware.

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_get_eye_positions_at(&sess->xcn->base, target_ns, out_eye_pos);
	}
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_get_eye_positions_at(&sess->xcn->base, target_ns, out_eye_pos);
	}
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return comp_metal_compositor_get_eye_positions_at(&sess->xcn->base, target_ns, out_eye_pos);
	}
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_get_eye_positions_at(&sess->xcn->base, target_ns, out_eye_pos);
	}
#endif

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return comp_gl_compositor_get_eye_positions_at(&sess->xcn->base, target_ns, out_eye_pos);
	}
#endif

	// Multi-compositor path (Vulkan) — only valid for in-process mode.
	// In IPC mode, sess->xcn is an IPC proxy, not a multi_compositor.
	// xmcc is only non-NULL for in-process multi_system_compositor.
	if (sess->sys->xsysc->xmcc != NULL) {
		// xmcc says the SYSTEM is in-process multi, not that THIS session's
		// compositor is a multi_compositor (see multi_compositor_is()).
		if (!multi_compositor_is(&sess->xcn->base)) {
			return false;
		}
		struct multi_compositor *mc = multi_compositor(&sess->xcn->base);
		return multi_compositor_get_eye_positions_at(mc, target_ns, out_eye_pos);
	}
	return false;
}

/*!
 * The eye count comes from the vendor display processor (or a viewer-tracking
 * provider, or a per-segment table); everything downstream indexes
 * XRT_MAX_VIEWS-sized arrays with it. Clamp it where it is acquired (#2619).
 */
static void
oxr_session_clamp_eye_count(struct xrt_eye_positions *eye_pos)
{
	// eyes[] is declared [8] = XRT_MAX_VIEWS; take the smaller in case either moves.
	const size_t arr = ARRAY_SIZE(eye_pos->eyes);
	const uint32_t cap = arr < (size_t)XRT_MAX_VIEWS ? (uint32_t)arr : (uint32_t)XRT_MAX_VIEWS;
	if (eye_pos->count > cap) {
		eye_pos->count = cap;
	}
}

static bool
oxr_session_get_predicted_eye_positions(struct oxr_session *sess,
                                        int64_t target_ns,
                                        struct xrt_eye_positions *out_eye_pos)
{
	const bool got = oxr_session_get_predicted_eye_positions_raw(sess, target_ns, out_eye_pos);
	if (out_eye_pos != NULL) {
		oxr_session_clamp_eye_count(out_eye_pos);
	}
	return got;
}

/*!
 * ADR-047 Amendment 8 (#2305): whether this session's compositor has another
 * screen's DP in its primary slot, i.e. the eye source above is that screen's
 * DP. Only the in-process compositors that segment a window (D3D11 and the
 * #918 hub, OpenGL, Vulkan) keep that record; every other compositor (and an
 * IPC client, whose service splices its views) answers false, and the
 * session's own "home unlisted" state stands alone, as before.
 */
/*!
 * #2639: does the hub run automatic 2D for this LEGACY session (measured on
 * the submitted eyes)? Like the mono auto-2D hold it is presentation-only, so
 * xrLocateViews keeps the per-eye set whenever the DP's is collapsed.
 * Only the in-process D3D11 / D3D12 tiers weave through that hub.
 */
static bool
oxr_session_legacy_auto_2d_on(struct oxr_session *sess)
{
	if (sess == NULL || sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_legacy_auto_2d_on(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_legacy_auto_2d_on(&sess->xcn->base);
	}
#endif
	return false;
}

static bool
oxr_session_slot_holds_other_screen(struct oxr_session *sess)
{
	if (sess == NULL || sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_slot_holds_other_screen(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_slot_holds_other_screen(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return comp_gl_compositor_slot_holds_other_screen(&sess->xcn->base);
	}
#endif
	return false;
}

/*!
 * Get display dimensions for Kooima asymmetric FOV calculation.
 *
 * Vendor-neutral: reads from xrt_system_compositor_info which is populated
 * at init time by either SR SDK or sim_display. The D3D11 native compositor
 * path is kept for backward compatibility.
 */
static bool
oxr_session_get_display_dimensions(struct oxr_session *sess, float *out_width_m, float *out_height_m)
{
	if (sess == NULL || out_width_m == NULL || out_height_m == NULL) {
		return false;
	}

	// XrSessionDisplayBindingDXR (multi-screen M1): a session pinned to a
	// non-default display uses THAT display's physical size, ahead of the
	// compositor's (whose DP describes the system default panel).
	if (sess->bound_display_overrides) {
		*out_width_m = sess->bound_display_info.width_m;
		*out_height_m = sess->bound_display_info.height_m;
		return true;
	}

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	// D3D11 native compositor path (has its own display dimension query)
	if (sess->xcn != NULL && sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_get_display_dimensions(&sess->xcn->base, out_width_m, out_height_m);
	}
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	// D3D12 native compositor path
	if (sess->xcn != NULL && sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_get_display_dimensions(&sess->xcn->base, out_width_m, out_height_m);
	}
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->xcn != NULL && sess->is_metal_native_compositor) {
		if (comp_metal_compositor_get_display_dimensions(&sess->xcn->base, out_width_m, out_height_m)) {
			return true;
		}
		// Fall through to generic path (e.g., sim_display with no display_processor)
	}
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	// VK native compositor path
	if (sess->xcn != NULL && sess->is_vk_native_compositor) {
		if (comp_vk_native_compositor_get_display_dimensions(&sess->xcn->base, out_width_m,
		                                                     out_height_m) &&
		    *out_width_m > 0.0f && *out_height_m > 0.0f) {
			return true;
		}
		// Fall through to the generic info path (mirrors the Metal branch
		// above). A vendor DP — e.g. the Leia CNSDK plug-in — may report its
		// physical size via get_display_info (→ xsysc->info) but return 0 (or
		// false) from the separate get_display_dimensions hook, and the
		// compositor's own sys_info copy can be empty. Without this fall-
		// through the Kooima FOV gets zero screen dims and falls back to a
		// default symmetric square FOV (#499 — Leia 3D aspect + focus).
	}
#endif

	// Generic path: read from system compositor info (populated at init by SR or sim_display)
	const struct xrt_system_compositor_info *info = &sess->sys->xsysc->info;
	if (info->display_width_m <= 0.0f || info->display_height_m <= 0.0f) {
		return false;
	}
	*out_width_m = info->display_width_m;
	*out_height_m = info->display_height_m;
	return true;
}

/*!
 * The nominal viewer's height and distance for the session's untracked Kooima
 * (display space): the system panel's, or — for a session pinned to another
 * display with XrSessionDisplayBindingDXR (multi-screen M1) — that display's.
 * Either out-param may be NULL.
 */
static void
oxr_session_get_nominal_viewer(struct oxr_session *sess, float *out_y_m, float *out_z_m)
{
	float y = 0.0f;
	float z = 0.0f;
	if (sess->bound_display_overrides) {
		y = sess->bound_display_info.nominal_viewer_y_m;
		z = sess->bound_display_info.nominal_viewer_z_m;
	} else if (sess->sys->xsysc != NULL) {
		y = sess->sys->xsysc->info.nominal_viewer_y_m;
		z = sess->sys->xsysc->info.nominal_viewer_z_m;
	}
	if (out_y_m != NULL) {
		*out_y_m = y;
	}
	if (out_z_m != NULL) {
		*out_z_m = z;
	}
}

/*!
 * Get window metrics for adaptive FOV and eye position adjustment.
 *
 * Vendor-neutral: works with both SR SDK (via per-session weaver) and
 * sim_display (via generic Win32 APIs in multi compositor).
 */
/*!
 * #1488 PR B: remember a successful sample so the frame-end view-size poll can
 * be served without a second IPC round trip. Called on every path below that
 * returns true, so the cache tracks whichever source actually answered.
 *
 * #2305: an in-process sample still measured against the panel's session-start
 * origin is first rebased on the origin the latest hotplug re-push published
 * (a DP that cached its origin at creation never sees an arrangement change).
 */
static bool
session_cache_window_metrics(struct oxr_session *sess, struct xrt_window_metrics *wm, bool ok)
{
	if (ok && wm->valid && sess->panel_origin_valid) {
		(void)u_canvas_rebase_display_origin(wm, sess->panel_origin_start_left, sess->panel_origin_start_top,
		                                     sess->panel_origin_now_left, sess->panel_origin_now_top);
	}
	if (ok && wm->valid) {
		sess->last_window_metrics = *wm;
		sess->last_window_metrics_valid = true;
		sess->last_window_metrics_ns = os_monotonic_get_ns();
	}
	return ok;
}

bool
oxr_session_get_window_metrics_cached(struct oxr_session *sess, struct xrt_window_metrics *out_metrics)
{
	if (sess == NULL || out_metrics == NULL) {
		return false;
	}

	// The hit path - including the fact that a hit COPIES the sample into
	// out_metrics - lives in oxr_views_change.c so it is unit tested rather
	// than reviewed. See oxr_views_change_cached_window_metrics().
	if (oxr_views_change_cached_window_metrics(&sess->last_window_metrics, sess->last_window_metrics_valid,
	                                           sess->last_window_metrics_ns, os_monotonic_get_ns(),
	                                           OXR_VIEWS_CHANGE_WM_MAX_AGE_NS, out_metrics)) {
		return true;
	}

	return oxr_session_get_window_metrics(sess, out_metrics);
}

bool
oxr_session_get_window_metrics(struct oxr_session *sess,
                                struct xrt_window_metrics *out_metrics)
{
	if (sess == NULL || sess->xcn == NULL || out_metrics == NULL) {
		return false;
	}

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return session_cache_window_metrics(
		    sess, out_metrics, comp_d3d11_compositor_get_window_metrics(&sess->xcn->base, out_metrics));
	}
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return session_cache_window_metrics(
		    sess, out_metrics, comp_d3d12_compositor_get_window_metrics(&sess->xcn->base, out_metrics));
	}
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return session_cache_window_metrics(
		    sess, out_metrics, comp_metal_compositor_get_window_metrics(&sess->xcn->base, out_metrics));
	}
#endif

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return session_cache_window_metrics(
		    sess, out_metrics, comp_gl_compositor_get_window_metrics(&sess->xcn->base, out_metrics));
	}
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return session_cache_window_metrics(
		    sess, out_metrics, comp_vk_native_compositor_get_window_metrics(&sess->xcn->base, out_metrics));
	}
#endif

	// Vendor-neutral path — works for both SR and sim_display (in-process only).
	// IPC clients have an ipc_client_compositor, not a multi_compositor.
	if (sess->sys->xsysc->xmcc != NULL) {
		if (!multi_compositor_is(&sess->xcn->base)) {
			return false; // never an IPC proxy in-process either
		}
		struct multi_compositor *mc = multi_compositor(&sess->xcn->base);
		return session_cache_window_metrics(sess, out_metrics,
		                                    multi_compositor_get_window_metrics(mc, out_metrics));
	}

	// IPC-client path. When the service compositor is in workspace mode the
	// per-client window rect lives server-side; pull it over IPC so
	// Kooima computes window-scoped FOV. Bridge-relay sessions stay on
	// the display-dimension fallback (they forward raw eye positions to
	// the browser, which does its own math — Stage 3 territory).
	if (!sess->is_bridge_relay) {
		if (comp_ipc_client_compositor_get_window_metrics(&sess->xcn->base, out_metrics)) {
			return session_cache_window_metrics(sess, out_metrics, true);
		}
	}

	return false;
}

#ifdef OXR_HAVE_DXR_display_info
XrResult
oxr_session_request_display_mode(struct oxr_logger *log, struct oxr_session *sess, bool enable_3d)
{
	if (sess == NULL || sess->xcn == NULL) {
		return oxr_error(log, XR_ERROR_HANDLE_INVALID, "Invalid session");
	}

	bool success = false;

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		success = comp_d3d11_compositor_request_display_mode(&sess->xcn->base, enable_3d);
		if (success) {
			sess->hardware_display_3d = enable_3d;
		}
		return XR_SUCCESS;
	}
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		success = comp_d3d12_compositor_request_display_mode(&sess->xcn->base, enable_3d);
		if (success) {
			sess->hardware_display_3d = enable_3d;
		}
		return XR_SUCCESS;
	}
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		success = comp_metal_compositor_request_display_mode(&sess->xcn->base, enable_3d);
		if (success) {
			sess->hardware_display_3d = enable_3d;
		}
		return XR_SUCCESS;
	}
#endif

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		success = comp_gl_compositor_request_display_mode(&sess->xcn->base, enable_3d);
		if (success) {
			sess->hardware_display_3d = enable_3d;
		}
		return XR_SUCCESS;
	}
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		success = comp_vk_native_compositor_request_display_mode(&sess->xcn->base, enable_3d);
		if (success) {
			sess->hardware_display_3d = enable_3d;
			return XR_SUCCESS;
		}
		// Android in-process (#1031): the session's vk_native compositor is the
		// app-side leg and owns no display processor; the weaving DP hangs off a
		// multi_compositor client of the system compositor. Ask the system to
		// route it there (never cast sess->xcn to a multi_compositor — it is not one).
		if (sess->sys->xsysc != NULL && sess->sys->xsysc->xmcc != NULL &&
		    multi_system_request_display_mode_any(sess->sys->xsysc, enable_3d)) {
			sess->hardware_display_3d = enable_3d;
		}
		return XR_SUCCESS;
	}
#endif

	// In-process multi compositor path (not used for IPC clients).
	// IPC clients have an ipc_client_compositor, not a multi_compositor.
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->xmcc != NULL) {
		if (!multi_compositor_is(&sess->xcn->base)) {
			return XR_SUCCESS;
		}
		struct multi_compositor *mc = multi_compositor(&sess->xcn->base);
		success = multi_compositor_request_display_mode(mc, enable_3d);
		if (success) {
			sess->hardware_display_3d = enable_3d;
		}
		return XR_SUCCESS;
	}

	// Out-of-process IPC client (single-app OOP Android, #533): push the HARDWARE
	// 2D/3D request to the server DP over IPC. This is the weave-state signal,
	// decoupled from the per-frame content (the app's submitted view count). Without
	// it the request was a no-op out-of-process and the runtime had to infer the
	// hardware mode from the tile count (the old conflation). Bridge-relay sessions
	// forward to the browser and own no DP.
	if (!sess->is_bridge_relay) {
		comp_ipc_client_compositor_request_display_mode(&sess->xcn->base, enable_3d ? 1u : 0u);
		// #961: do NOT record the state locally — the service holds the panel
		// lease and answers with XrEventDataHardwareDisplayStateChangedDXR once
		// the panel really moved, or XrEventDataDisplayModeRequestDeniedDXR.
	}

	(void)success;
	return XR_SUCCESS;
}

void
oxr_session_push_rendering_mode_ipc(struct oxr_session *sess, uint32_t mode_index)
{
	if (sess == NULL || sess->xcn == NULL) {
		return;
	}

	// Out-of-process IPC client only (single-app OOP Android, #553): push the
	// CONTENT rendering mode (the atlas recipe, ADR-028) to the server, where
	// the per-client multi_compositor records it and clamps the submission to
	// the mode grid. In-process the head device IS the mode authority and the
	// compositors read it directly — nothing to push. Deliberately a separate
	// channel from the hardware 2D/3D request above (the two are orthogonal).
	// Mirrors oxr_session_request_display_mode's dispatch gating.
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return;
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return;
	}
#endif
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return;
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return;
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return;
	}
#endif

	// In-process multi compositor path — head device covers it.
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->xmcc != NULL) {
		return;
	}

	// Bridge-relay sessions forward to the browser and own no server compositor.
	if (sess->is_bridge_relay) {
		return;
	}

	comp_ipc_client_compositor_request_rendering_mode(&sess->xcn->base, mode_index);
}

void
oxr_session_set_eye_tracking_mode(struct oxr_session *sess, uint32_t mode)
{
	if (sess == NULL || sess->xcn == NULL) {
		return;
	}

	// Policy push to the display processor (MANAGED=0 / MANUAL=1), mirroring the
	// oxr_session_request_display_mode dispatch. The DP enacts whatever the
	// vendor advertised; the runtime carries no MANAGED/MANUAL assumption.
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		comp_d3d11_compositor_set_eye_tracking_mode(&sess->xcn->base, mode);
		return;
	}
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		comp_d3d12_compositor_set_eye_tracking_mode(&sess->xcn->base, mode);
		return;
	}
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		comp_metal_compositor_set_eye_tracking_mode(&sess->xcn->base, mode);
		return;
	}
#endif

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		comp_gl_compositor_set_eye_tracking_mode(&sess->xcn->base, mode);
		return;
	}
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		comp_vk_native_compositor_set_eye_tracking_mode(&sess->xcn->base, mode);
		return;
	}
#endif

	// In-process multi compositor path (not used for IPC clients).
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->xmcc != NULL) {
		if (!multi_compositor_is(&sess->xcn->base)) {
			return;
		}
		struct multi_compositor *mc = multi_compositor(&sess->xcn->base);
		multi_compositor_set_eye_tracking_mode(mc, mode);
		return;
	}

	// Out-of-process IPC client (single-app OOP Android, #522; the Windows D3D11
	// service, which applies it while this client holds the panel): the
	// per-client compositor is an ipc_client_compositor; push the mode to the
	// server DP over IPC. Bridge-relay sessions forward eyes to the browser and
	// own no DP.
	if (!sess->is_bridge_relay) {
		comp_ipc_client_compositor_set_eye_tracking_mode(&sess->xcn->base, mode);
	}
}

/*
 *
 * Auto hardware 2D on a flat stereo submission (util/u_mono_auto_2d.h).
 *
 */

/*!
 * Ask the session's compositor to hold the panel in hardware 2D with the flat
 * view filling the output and no weave (@p hold), or to release that hold and
 * restore the session's own hardware state. Returns false when the compositor
 * cannot enact it; the detector then stays off for the session.
 *
 * Deliberately NOT @ref oxr_session_request_display_mode: that is the
 * HARDWARE-only override (#542) — the lens drops but the DP keeps weaving the
 * atlas, which is exactly the soft picture this exists to remove. The hold
 * also has to restore the session's choice rather than force 3D, which is what
 * the compositor's runtime hold (util/u_display_mode_hold.h) already does for
 * the refuse-rather-than-resample degrade; auto-2D is a second reason for the
 * same hold.
 */
static bool
mono_auto_2d_dispatch(struct oxr_session *sess, bool hold)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_set_mono_2d_hold(&sess->xcn->base, hold);
	}
#endif
	// Every other compositor: not wired yet (a follow-up per compositor). The
	// service weave route already has its own caller-driven flat path
	// (XR_DXR_weave v13 MONO); the in-process D3D11/D3D12/GL/Metal compositors
	// would each need the tile-0 collapse vk_native has.
	(void)hold;
	return false;
}

//! The session's own display-mode authority and the compositor's support.
static bool
mono_auto_2d_eligible(struct oxr_session *sess)
{
	if (!debug_get_bool_option_mono_auto_2d()) {
		return false;
	}
	if (sess->display_mode_explicit || sess->mono_auto_2d_unsupported) {
		return false;
	}
	// A session already in a 2D mode is flat by its own choice: nothing to do,
	// and auto-2D must never be what turns it back to 3D.
	if (!sess->hardware_display_3d) {
		return false;
	}
	// Orchestrators drive the panel for others; service-mode sessions do not
	// own it (the panel lease does).
	if (sess->is_active_workspace_controller || sess->is_bridge_relay) {
		return false;
	}
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode) {
		return false;
	}
	// A display-zones app mixes 2D and 3D regions itself (ADR-027); a frame of
	// it is never "one flat picture" for the runtime to decide about.
	if (sess->sys->inst->extensions.DXR_display_zones) {
		return false;
	}
	return true;
}

/*!
 * This frame is one flat picture: every layer is a projection layer and every
 * projection layer's views (>= 2) name the same swapchain, array index and
 * image rect. Anything else is placed in depth by the compositor, so the frame
 * is not flat even if the projection under it is.
 */
static bool
mono_auto_2d_frame_is_flat(const XrFrameEndInfo *frameEndInfo)
{
	if (frameEndInfo->layerCount == 0) {
		return false;
	}
	for (uint32_t i = 0; i < frameEndInfo->layerCount; i++) {
		const XrCompositionLayerBaseHeader *layer = frameEndInfo->layers[i];
		if (layer == NULL || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
			return false;
		}
		const XrCompositionLayerProjection *proj = (const XrCompositionLayerProjection *)layer;
		if (proj->viewCount < 2 || proj->viewCount > XRT_MAX_VIEWS || proj->views == NULL) {
			return false;
		}
		struct u_mono_view_ref refs[XRT_MAX_VIEWS];
		for (uint32_t v = 0; v < proj->viewCount; v++) {
			const XrSwapchainSubImage *si = &proj->views[v].subImage;
			refs[v].swapchain = (uint64_t)(uintptr_t)si->swapchain;
			refs[v].array_index = si->imageArrayIndex;
			refs[v].x = si->imageRect.offset.x;
			refs[v].y = si->imageRect.offset.y;
			refs[v].w = si->imageRect.extent.width;
			refs[v].h = si->imageRect.extent.height;
		}
		if (!u_mono_views_identical(refs, proj->viewCount)) {
			return false;
		}
	}
	return true;
}

static void
mono_auto_2d_push_event(struct oxr_logger *log, struct oxr_session *sess, bool hardware_3d)
{
	// The event type belongs to XR_DXR_display_info: never queue it for an
	// instance that did not enable the extension (the client class this
	// exists for usually has not).
	if (sess->sys->inst->extensions.DXR_display_info) {
		oxr_event_push_XrEventDataHardwareDisplayStateChanged(log, sess, hardware_3d ? XR_TRUE : XR_FALSE);
	}
}

bool
oxr_session_window_hidden(struct oxr_session *sess)
{
	if (sess == NULL || sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_window_hidden(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_window_hidden(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return comp_gl_compositor_window_hidden(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_window_hidden(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return comp_metal_compositor_window_hidden(&sess->xcn->base);
	}
#endif
	return false;
}

void
oxr_session_visibility_poll(struct oxr_logger *log, struct oxr_session *sess)
{
	const bool hidden = oxr_session_window_hidden(sess);
	if (hidden == sess->window_hidden_seen) {
		return;
	}
	sess->window_hidden_seen = hidden;
	// A 3D request denied with WINDOW_HIDDEN is owed its answer now: the 3D it
	// asked for is applied, and this is the app's own request's result.
	if (!hidden && sess->window_hidden_3d_owed) {
		sess->window_hidden_3d_owed = false;
		if (sess->hardware_display_3d && !sess->mono_auto_2d.active) {
			mono_auto_2d_push_event(log, sess, true);
		}
	}
	// The lens moved only for a session that wants 3D and is not already
	// flat for another reason (auto-2D holds the panel 2D under its own
	// events). Never the answer to a request: a 3D request made while hidden
	// gets XR_DISPLAY_MODE_DENIAL_REASON_WINDOW_HIDDEN_DXR instead.
	if (!sess->hardware_display_3d || sess->mono_auto_2d.active) {
		return;
	}
	/*
	 * Deliberately NOT reported as a hardware display state change. Apps
	 * follow that event with their own rendering-mode request (an engine
	 * provider measured on hardware switched to its 2D mode on the hidden
	 * edge), which makes 2D the session's own choice, so the visible edge
	 * restores 2D and the app never returns to 3D. An app that wants to know
	 * why the lens moved enables XR_DXR_window_visibility and gets its event.
	 */
	U_LOG_W("ADR-062: the session's window is %s - the runtime %s the lens (not reported as a hardware state "
	        "change; the session's 3D choice is kept)",
	        hidden ? "hidden" : "visible again", hidden ? "drops" : "restores");
}

/*
 *
 * ADR-062 D4 (tier 3): XR_DXR_window_visibility.
 *
 */

static const char *
window_visibility_reason_str(enum xrt_window_visibility_reason r)
{
	switch (r) {
	case XRT_WINDOW_VISIBILITY_REASON_VISIBLE: return "visible";
	case XRT_WINDOW_VISIBILITY_REASON_MINIMIZED: return "minimized";
	case XRT_WINDOW_VISIBILITY_REASON_CLOAKED: return "cloaked";
	case XRT_WINDOW_VISIBILITY_REASON_COVERED: return "covered";
	case XRT_WINDOW_VISIBILITY_REASON_NOT_SHOWN: return "not-shown";
	case XRT_WINDOW_VISIBILITY_REASON_LOCKED: return "locked";
	case XRT_WINDOW_VISIBILITY_REASON_DISPLAY_OFF: return "display-off";
	case XRT_WINDOW_VISIBILITY_REASON_WINDOW_HIDDEN: return "window-hidden";
	default: return "unknown";
	}
}

void
oxr_session_window_visibility_init(struct oxr_logger *log, struct oxr_session *sess, const XrSessionCreateInfo *createInfo)
{
	(void)log;
	(void)createInfo;
	memset(&sess->window_visibility, 0, sizeof(sess->window_visibility));
	sess->window_visibility.last.visible = true;
	sess->window_visibility.last.reason = XRT_WINDOW_VISIBILITY_REASON_VISIBLE;
	// AppContainer (WebXR) sessions keep their own state shortcut: untouched.
	if (sess->is_appcontainer) {
		return;
	}
	bool opted_out = false;
#ifdef OXR_HAVE_DXR_window_visibility
	if (sess->sys->inst->extensions.DXR_window_visibility) {
		sess->window_visibility.active = true;
		sess->window_visibility.events = true;
		const XrSessionWindowVisibilityInfoDXR *info = OXR_GET_INPUT_FROM_CHAIN(
		    createInfo, XR_TYPE_SESSION_WINDOW_VISIBILITY_INFO_DXR, XrSessionWindowVisibilityInfoDXR);
		sess->window_visibility.opted_in = info != NULL && info->demoteWhenHidden == XR_TRUE;
		opted_out = info != NULL && info->demoteWhenHidden != XR_TRUE;
		U_LOG_W("XR_DXR_window_visibility: window visibility events on; demotion to SYNCHRONIZED while hidden %s",
		        sess->window_visibility.opted_in ? "opted in (never while foreground, never before first shown)"
		        : opted_out                      ? "declined (demoteWhenHidden = XR_FALSE: never demoted)"
		                                         : "not asked for (the default applies)");
	}
#endif
	if (!sess->window_visibility.opted_in && !opted_out) {
		sess->window_visibility.force = u_wv_demote_force_get();
		if (sess->window_visibility.force == U_WV_DEMOTE_FORCE_MINIMIZE) {
			sess->window_visibility.active = true;
			U_LOG_W("ADR-062: this session stops rendering (SYNCHRONIZED, shouldRender false) while its window is "
			        "minimized, and resumes when it is restored (never while foreground, never before first "
			        "shown). The default; %s=off turns it off.",
			        U_WINDOW_VISIBILITY_ENV_DEMOTE_FORCE);
		} else if (sess->window_visibility.force == U_WV_DEMOTE_FORCE_ALL) {
			sess->window_visibility.active = true;
			U_LOG_W("ADR-062 TEST LEVER %s=all is ON: this session is demoted to SYNCHRONIZED while its window is "
			        "hidden for any reason, although it did not opt in (never while foreground, never before "
			        "first shown). A compatibility test lever, not a feature: turn it off when done.",
			        U_WINDOW_VISIBILITY_ENV_DEMOTE_FORCE);
		} else {
			U_LOG_W("ADR-062: %s=off: this session sees no session-state change from window visibility",
			        U_WINDOW_VISIBILITY_ENV_DEMOTE_FORCE);
		}
	}
}

//! #3005: a demoted session submits no frames; the hub's keep-tracking hears it here.
static void
window_visibility_demoted_to_compositor(struct oxr_session *sess, bool demoted)
{
	if (sess->xcn == NULL) {
		return;
	}
	struct xrt_compositor *xc = &sess->xcn->base;
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		comp_d3d11_compositor_set_session_demoted(xc, demoted);
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		comp_d3d12_compositor_set_session_demoted(xc, demoted);
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		comp_gl_compositor_set_session_demoted(xc, demoted);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		comp_vk_native_compositor_set_session_demoted(xc, demoted);
	}
#endif
	(void)xc;
	(void)demoted;
}

void
oxr_session_window_visibility_apply(struct oxr_logger *log, struct oxr_session *sess, const struct u_wv_report *r)
{
	if (!sess->window_visibility.active || r == NULL) {
		return;
	}
	struct u_wv_report *last = &sess->window_visibility.last;
	if (!u_wv_report_same_for_app(last, r)) {
#ifdef OXR_HAVE_DXR_window_visibility
		if (sess->window_visibility.events) {
			// The tracker's transition time for an edge; now for a reason
			// that changed while the window stayed hidden.
			const uint64_t when =
			    (r->since_ns != 0 && r->since_ns != last->since_ns) ? r->since_ns : os_monotonic_get_ns();
			oxr_event_push_XrEventDataWindowVisibilityChangedDXR(
			    log, sess, r->visible ? XR_TRUE : XR_FALSE, (XrWindowVisibilityReasonDXR)r->reason,
			    time_state_monotonic_to_ts_ns(sess->sys->inst->timekeeping, when));
		}
#endif
	}
	*last = *r;
	const bool demote =
	    u_wv_report_should_demote(sess->window_visibility.opted_in, sess->window_visibility.force, r);
	if (demote != sess->window_visibility.demoted) {
		sess->window_visibility.demoted = demote;
		window_visibility_demoted_to_compositor(sess, demote);
		U_LOG_W("ADR-062: session %s (window %s, %s%s)",
		        demote ? "demoted: held at SYNCHRONIZED, shouldRender false"
		               : "released: back to VISIBLE then FOCUSED",
		        r->visible ? "visible" : "hidden", window_visibility_reason_str(r->reason),
		        r->foreground ? ", foreground" : "");
	}
}

void
oxr_session_window_visibility_poll(struct oxr_logger *log, struct oxr_session *sess)
{
	if (!sess->window_visibility.active || sess->xcn == NULL) {
		return;
	}
	const struct u_window_visibility *wv = NULL;
	bool native = false;
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		native = true;
		wv = comp_d3d11_compositor_window_visibility(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		native = true;
		wv = comp_d3d12_compositor_window_visibility(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		native = true;
		wv = comp_gl_compositor_window_visibility(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		native = true;
		wv = comp_vk_native_compositor_window_visibility(&sess->xcn->base);
	}
#endif
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		native = true;
		wv = comp_metal_compositor_window_visibility(&sess->xcn->base);
	}
#endif
	// Out-of-process sessions hear the service's events instead; an
	// in-process session without a tracked window stays visible.
	if (!native || (wv == NULL && !sess->window_visibility.last.tracked)) {
		return;
	}
	struct u_wv_report r;
	u_wv_report_get(wv, &r);
	oxr_session_window_visibility_apply(log, sess, &r);
}

void
oxr_session_mono_auto_2d_frame(struct oxr_logger *log,
                               struct oxr_session *sess,
                               const XrFrameEndInfo *frameEndInfo,
                               uint64_t now_ns)
{
	const bool eligible = mono_auto_2d_eligible(sess);
	if (!eligible && !sess->mono_auto_2d.active) {
		return; // a session that opted out pays nothing per frame
	}
	const bool flat = eligible && mono_auto_2d_frame_is_flat(frameEndInfo);

	switch (u_mono_auto_2d_step(&sess->mono_auto_2d, eligible, flat, now_ns, U_MONO_AUTO_2D_ENTER_NS)) {
	case U_MONO_AUTO_2D_ENTER: {
		// Snapshot the view count the app renders now: auto-2D is
		// presentation-only, xrLocateViews keeps this set while held.
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		sess->mono_auto_2d_view_count = 0;
		if (head != NULL && head->hmd != NULL &&
		    head->hmd->active_rendering_mode_index < head->rendering_mode_count) {
			sess->mono_auto_2d_view_count =
			    head->rendering_modes[head->hmd->active_rendering_mode_index].view_count;
		}
	}
		if (!mono_auto_2d_dispatch(sess, true)) {
			(void)u_mono_auto_2d_release(&sess->mono_auto_2d);
			sess->mono_auto_2d_unsupported = true;
			U_LOG_W(
			    "auto-2D: this session submits the same image for every view, but its compositor cannot "
			    "present it flat - staying 3D (auto-2D is wired on the in-process Vulkan compositor on "
			    "desktop Linux only)");
			return;
		}
		U_LOG_W(
		    "auto-2D: ENTER - every view of the projection layer has referenced the same swapchain, "
		    "imageArrayIndex and imageRect for %u ms: hardware 2D, the flat view fills the output, no "
		    "weave (DXR_MONO_AUTO_2D=0 disables)",
		    (unsigned)(U_MONO_AUTO_2D_ENTER_NS / 1000000ull));
		mono_auto_2d_push_event(log, sess, false);
		break;
	case U_MONO_AUTO_2D_LEAVE:
		(void)mono_auto_2d_dispatch(sess, false);
		U_LOG_W("auto-2D: LEAVE - %s: restoring the session's hardware %s",
		        eligible ? "the views differ again (or a non-projection layer joined the frame)"
		                 : "the session is no longer eligible",
		        sess->hardware_display_3d ? "3D" : "2D");
		if (sess->hardware_display_3d) {
			mono_auto_2d_push_event(log, sess, true);
		}
		break;
	case U_MONO_AUTO_2D_NONE:
	default: break;
	}
}

bool
oxr_session_mono_auto_2d_explicit(struct oxr_logger *log, struct oxr_session *sess, bool push_event)
{
	sess->display_mode_explicit = true;
	if (!u_mono_auto_2d_release(&sess->mono_auto_2d)) {
		return false;
	}
	(void)mono_auto_2d_dispatch(sess, false);
	U_LOG_W("auto-2D: LEAVE - the app made an explicit display-mode request; auto-2D stays off for this session");
	if (push_event && sess->hardware_display_3d) {
		mono_auto_2d_push_event(log, sess, true);
	}
	return true;
}

/*!
 * #2801: tell an in-process session that the compositor moved the rendering
 * mode. The runtime's mode keys (V, '0', '1', ADR-065) are applied by the
 * in-process compositor that owns the window: it writes the head device's
 * active index and asks the display processor for the hardware state, and it
 * owns no session event sink. So the app of a runtime-owned window was never
 * told, and its mode table and this session's hardware state went stale. A
 * window-bound app handles the keys itself and is answered by
 * xrRequestDisplayRenderingModeDXR, which sends these same two events.
 *
 * Called from xrPollEvent; one compare when nothing moved. Every writer of the
 * index in this file and the request path record what they wrote in
 * last_rendering_mode_index, so only a change made behind the session's back
 * is reported, once (oxr_mode_observed_rule.h).
 */
static void
oxr_session_mode_observed_poll(struct oxr_logger *log, struct oxr_session *sess)
{
	struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	if (head == NULL || head->hmd == NULL) {
		return;
	}
	const bool in_process = sess->sys->xsysc == NULL || !sess->sys->xsysc->info.is_service_mode;
	const bool hidden = oxr_session_window_hidden(sess);
	const struct oxr_mode_observed_decision d =
	    oxr_mode_observed_decide(head->rendering_modes, head->rendering_mode_count, sess->last_rendering_mode_index,
	                             head->hmd->active_rendering_mode_index, sess->hardware_display_3d, in_process,
	                             oxr_frame_sync_is_session_running(&sess->frame_sync),
	                             sess->sys->inst->extensions.DXR_display_info, hidden || sess->mono_auto_2d.active);
	if (!d.sync) {
		return;
	}
	sess->last_rendering_mode_index = d.current;
	if (d.sync_hardware) {
		sess->hardware_display_3d = d.hardware_3d;
		// ADR-062 D1, as on the request path: 3D chosen while the window is
		// hidden is reported on the visible edge.
		if (hidden && d.hardware_3d) {
			sess->window_hidden_seen = true;
			sess->window_hidden_3d_owed = true;
		}
	}
	if (d.push_mode_event) {
		oxr_event_push_XrEventDataRenderingModeChanged(log, sess, d.previous, d.current);
	}
	if (d.push_hardware_event) {
		oxr_event_push_XrEventDataHardwareDisplayStateChanged(log, sess, d.hardware_3d ? XR_TRUE : XR_FALSE);
	}
}
#endif // OXR_HAVE_DXR_display_info

static XrResult
emit_reference_space_change_pending(struct oxr_logger *log,
                                    struct oxr_session *sess,
                                    struct xrt_session_event_reference_space_change_pending *ref_change,
                                    XrReferenceSpaceType type)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrTime changeTime = time_state_monotonic_to_ts_ns(inst->timekeeping, ref_change->timestamp_ns);
	const XrPosef *poseInPreviousSpace = (XrPosef *)&ref_change->pose_in_previous_space;
	bool poseValid = ref_change->pose_valid;

	//! @todo properly handle return (not done yet because requires larger rewrite),
	oxr_event_push_XrEventDataReferenceSpaceChangePending( //
	    log,                                               // log
	    sess,                                              // sess
	    type,                                              // referenceSpaceType
	    changeTime,                                        // changeTime
	    poseValid,                                         // poseValid
	    poseInPreviousSpace);                              // poseInPreviousSpace

	return XR_SUCCESS;
}

static XrResult
handle_reference_space_change_pending(struct oxr_logger *log,
                                      struct oxr_session *sess,
                                      struct xrt_session_event_reference_space_change_pending *ref_change)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrReferenceSpaceType type = XR_REFERENCE_SPACE_TYPE_MAX_ENUM;

	if (inst->quirks.map_stage_to_local_floor) {
		/* When stage is mapped to local_floor:
		 * ignore stage changes
		 * for local_floor changes, send a duplicate envent for stage
		 * */
		switch (ref_change->ref_type) {
		case XRT_SPACE_REFERENCE_TYPE_STAGE: return XR_SUCCESS;
		case XRT_SPACE_REFERENCE_TYPE_LOCAL_FLOOR:
			emit_reference_space_change_pending(log, sess, ref_change, XR_REFERENCE_SPACE_TYPE_STAGE);
			break;
		default: break;
		}
	}

	switch (ref_change->ref_type) {
	case XRT_SPACE_REFERENCE_TYPE_VIEW: type = XR_REFERENCE_SPACE_TYPE_VIEW; break;
	case XRT_SPACE_REFERENCE_TYPE_LOCAL: type = XR_REFERENCE_SPACE_TYPE_LOCAL; break;
	case XRT_SPACE_REFERENCE_TYPE_STAGE: type = XR_REFERENCE_SPACE_TYPE_STAGE; break;
	case XRT_SPACE_REFERENCE_TYPE_LOCAL_FLOOR:
#ifdef OXR_HAVE_EXT_local_floor
		if (inst->extensions.EXT_local_floor) {
			type = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT;
			break;
		} else {
			// Silently ignored, extension not enabled.
			return XR_SUCCESS;
		}
#else
		// Silently ignored, not compiled with this extension supported.
		return XR_SUCCESS;
#endif
	case XRT_SPACE_REFERENCE_TYPE_UNBOUNDED:
#ifdef OXR_HAVE_MSFT_unbounded_reference_space
		if (inst->extensions.MSFT_unbounded_reference_space) {
			type = XR_REFERENCE_SPACE_TYPE_UNBOUNDED_MSFT;
			break;
		} else {
			// Silently ignored, extension not enabled.
			return XR_SUCCESS;
		}
#else
		// Silently ignored, not compiled with this extension supported.
		return XR_SUCCESS;
#endif
	}

	if (type == XR_REFERENCE_SPACE_TYPE_MAX_ENUM) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "invalid reference space type");
	}

	emit_reference_space_change_pending(log, sess, ref_change, type);

	return XR_SUCCESS;
}


/*
 *
 * 'Exported' functions.
 *
 */

/*
 * #2467: callers hold inst->sessions_mutex across the check that decides a
 * transition and the change itself. The poll does (oxr_poll_event), and so does
 * every API path that changes the state: xrBeginSession, xrEndSession,
 * xrRequestExitSession, and the first-frame / AppContainer transitions in
 * xrWaitFrame, xrBeginFrame and xrEndFrame. The one exception is
 * oxr_session_create, before the session is in the instance's list. With every
 * writer serialised, writing the state before pushing its event means an app
 * never pops an event before its state, out of order, or twice.
 */
void
oxr_session_change_state(struct oxr_logger *log, struct oxr_session *sess, XrSessionState state, XrTime time)
{
	if (sess->state == state) {
		oxr_warn(log,
		         "Session state changed to the same state (%s), not sending XrEventDataSessionStateChanged",
		         to_string(state));
		return;
	}

	// Most callers pass 0 for "now", but XrEventDataSessionStateChanged::time
	// must be a valid XrTime (the CTS conformance layer rejects 0).
	if (time == 0) {
		time = time_state_monotonic_to_ts_ns(sess->sys->inst->timekeeping, os_monotonic_get_ns());
	}

	// #2467: the session is in the new state before its event can be popped.
	// xrPollEvent pops outside sessions_mutex, so with the push first another
	// thread could see e.g. STOPPING and call xrEndSession before the write.
	sess->state = state;
	oxr_event_push_XrEventDataSessionStateChanged(log, sess, state, time);
#ifdef XRT_OS_ANDROID
	// P2b: tell the runtime at once; an app that stops rendering stops ticking.
	oxr_session_status_state_changed(sess);
#endif
}

XrResult
oxr_session_enumerate_formats(struct oxr_logger *log,
                              struct oxr_session *sess,
                              uint32_t formatCapacityInput,
                              uint32_t *formatCountOutput,
                              int64_t *formats)
{
	struct oxr_instance *inst = sess->sys->inst;
	struct xrt_compositor *xc = sess->compositor;
	if (formatCountOutput == NULL) {
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE, "(formatCountOutput == NULL) cannot be null");
	}
	if (xc == NULL) {
		if (formatCountOutput != NULL) {
			*formatCountOutput = 0;
		}
		return oxr_session_success_result(sess);
	}

	uint32_t filtered_count = 0;
	int64_t filtered_formats[XRT_MAX_SWAPCHAIN_FORMATS];
	for (uint32_t i = 0; i < xc->info.format_count; i++) {
		int64_t format = xc->info.formats[i];

		if (inst->quirks.disable_vulkan_format_depth_stencil &&
		    format == 130 /* VK_FORMAT_D32_SFLOAT_S8_UINT */) {
			continue;
		}

		filtered_formats[filtered_count++] = format;
	}

	OXR_TWO_CALL_HELPER(log, formatCapacityInput, formatCountOutput, formats, filtered_count, filtered_formats,
	                    oxr_session_success_result(sess));
}

XrResult
oxr_session_begin(struct oxr_logger *log, struct oxr_session *sess, const XrSessionBeginInfo *beginInfo)
{
	/*
	 * If the session is not running when the application calls xrBeginSession, but the session is not yet in the
	 * XR_SESSION_STATE_READY state, the runtime must return error XR_ERROR_SESSION_NOT_READY.
	 */
	if (sess->state != XR_SESSION_STATE_READY) {
		return oxr_error(log, XR_ERROR_SESSION_NOT_READY, "Session is not ready to begin");
	}

	/*
	 * #1486: membership test + record, for EVERY session class.
	 *
	 * A headless session has no compositor and the spec says it must IGNORE
	 * primaryViewConfigurationType, so an unadvertised value is not an error
	 * there - but when the app did name an advertised one, honouring it costs
	 * nothing and is what makes xrLocateViews answer in the configuration the
	 * app asked for (the bridge-relay / headless classes locate views too).
	 * A graphics-bound session still rejects anything unadvertised, exactly as
	 * before.
	 */
	{
		const XrViewConfigurationType begin_view_type = beginInfo->primaryViewConfigurationType;
		uint32_t begun_view_count = 0;
		if (oxr_system_lookup_view_config(sess->sys, begin_view_type, &begun_view_count)) {
			sess->view_config_type = begin_view_type;
			sess->view_config_view_count = begun_view_count;
		} else if (sess->compositor != NULL) {
			return oxr_error(log, XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED,
			                 "(beginInfo->primaryViewConfigurationType == "
			                 "0x%08x) view configuration type not supported",
			                 begin_view_type);
		}
	}

	struct xrt_compositor *xc = sess->compositor;
	if (xc != NULL) {
		const struct oxr_extension_status *extensions = &sess->sys->inst->extensions;

		/*
		 * #1486: an EXPLICIT mapping, not a cast. XrViewConfigurationType and
		 * enum xrt_view_type are unrelated enumerations that happened to agree
		 * on 1 (MONO) and 2 (STEREO); PRIMARY_MULTIVIEW_DXR's value is
		 * 1004999212 and casting THAT would hand the compositor a garbage view
		 * type. Everything that is not mono is stereo-or-wider at the xrt
		 * layer - the per-mode view count is what carries "wider", not this.
		 */
		const enum xrt_view_type xrt_view_type =
		    (beginInfo->primaryViewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MONO)
		        ? XRT_VIEW_TYPE_MONO
		        : XRT_VIEW_TYPE_STEREO;

		const struct xrt_begin_session_info begin_session_info = {
		    .view_type = xrt_view_type,
#ifdef OXR_HAVE_EXT_hand_tracking
		    .ext_hand_tracking_enabled = extensions->EXT_hand_tracking,
#endif
#ifdef OXR_HAVE_EXT_hand_tracking_data_source
		    .ext_hand_tracking_data_source_enabled = extensions->EXT_hand_tracking_data_source,
#endif
#ifdef OXR_HAVE_EXT_eye_gaze_interaction
		    .ext_eye_gaze_interaction_enabled = extensions->EXT_eye_gaze_interaction,
#endif
#ifdef OXR_HAVE_EXT_hand_interaction
		    .ext_hand_interaction_enabled = extensions->EXT_hand_interaction,
#endif
#ifdef OXR_HAVE_HTC_facial_tracking
		    .htc_facial_tracking_enabled = extensions->HTC_facial_tracking,
#endif
#ifdef OXR_HAVE_FB_body_tracking
		    .fb_body_tracking_enabled = extensions->FB_body_tracking,
#endif
#ifdef OXR_HAVE_FB_face_tracking2
		    .fb_face_tracking2_enabled = extensions->FB_face_tracking2,
#endif
#ifdef OXR_HAVE_META_body_tracking_full_body
		    .meta_body_tracking_full_body_enabled = extensions->META_body_tracking_full_body,
#endif
#ifdef OXR_HAVE_META_body_tracking_calibration
		    .meta_body_tracking_calibration_enabled = extensions->META_body_tracking_calibration,
#endif
		};

		xrt_result_t xret = xrt_comp_begin_session(xc, &begin_session_info);
		OXR_CHECK_XRET(log, sess, xret, xrt_comp_begin_session);

#ifdef OXR_HAVE_EXT_user_presence
		struct xrt_device *xdev = GET_XDEV_BY_ROLE(sess->sys, head);
		if (extensions->EXT_user_presence && xdev->supported.presence) {
			bool presence = false;
			xret = xrt_device_get_presence(xdev, &presence);
			OXR_CHECK_XRET(log, sess, xret, xrt_device_get_presence);
			oxr_event_push_XrEventDataUserPresenceChangedEXT(log, sess, presence);
		}
#endif

		// #2467: the flags and the state below change under sessions_mutex, as
		// in the poll (see oxr_session_change_state).
		os_mutex_lock(&sess->sys->inst->sessions_mutex);

		// For AppContainer apps (Chrome WebXR), force visibility/focus flags to true
		// to avoid race condition where client calls xrBeginSession before polling events.
		if (sess->is_appcontainer && (!sess->compositor_visible || !sess->compositor_focused)) {
			sess->compositor_visible = true;
			sess->compositor_focused = true;
		}

		// AppContainer (WebXR) keeps the begin-time SYNCHRONIZED shortcut; its
		// VISIBLE/FOCUSED are completed later (do_synchronize_state_change / the
		// poll loop). Normal graphics apps must NOT advance past READY here: per
		// the OpenXR spec the runtime may only move READY->SYNCHRONIZED once the
		// app begins its frame loop. oxr_session_frame_begin() fires that
		// transition on the first xrBeginFrame, and the xrPollEvent loop then
		// advances SYNCHRONIZED->VISIBLE->FOCUSED (every native compositor sets
		// initial_visible/focused = true). Firing the whole chain here was the
		// CTS SessionState failure: "must not move from READY to SYNCHRONIZED
		// without submitting frames".
		if (sess->is_appcontainer && sess->compositor_visible && sess->compositor_focused) {
			oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
		}
		os_mutex_unlock(&sess->sys->inst->sessions_mutex);
	} else {
		// #2467: under sessions_mutex, so a poll on another thread cannot
		// promote (and push) in between and reorder or repeat these events.
		os_mutex_lock(&sess->sys->inst->sessions_mutex);

		// Headless, pretend we got event from the compositor.
		sess->compositor_visible = true;
		sess->compositor_focused = true;

		// Transition into focused.
		oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
		oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
		oxr_session_change_state(log, sess, XR_SESSION_STATE_FOCUSED, 0);

		os_mutex_unlock(&sess->sys->inst->sessions_mutex);
	}
	XrResult ret = oxr_frame_sync_begin_session(&sess->frame_sync);
	if (ret != XR_SUCCESS) {
		return oxr_error(log, ret,
		                 "Frame sync object refused to let us begin session, probably already running");
	}

	// Auto-switch to default rendering mode on session begin
#ifdef OXR_HAVE_DXR_display_info
	{
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL && head->hmd != NULL) {
			// #1041: undo oxr_session_end()'s local drop-to-2D when this is
			// an end→begin cycle (Android resizes/pauses an app into one; the
			// app is emphatically NOT gone). Guarded on the index still being
			// the 0 we ourselves wrote, so a mode set by anyone else in
			// between — the workspace/panel lease, another client's request
			// re-synced onto the IPC proxy — wins and is never stomped by a
			// stale restore.
			//
			// #939: the memory lives on the SYSTEM, not the session. The
			// drop below is written into the shared head device, which
			// outlives the session, so a NEW XrSession in the same process
			// (plain-Chrome WebXR: one session per immersive entry, one XR
			// utility process for all of them) inherited mode 0 and came up
			// 2D under a 2D lens until the user toggled twice.
			if (sess->sys->has_ended_rendering_mode) {
				uint32_t restore = sess->sys->ended_rendering_mode_index;
				sess->sys->has_ended_rendering_mode = false;
				if (head->hmd->active_rendering_mode_index == 0 &&
				    restore < head->rendering_mode_count) {
					head->hmd->active_rendering_mode_index = restore;
					// One-off lifecycle event (WARN so it survives the
					// default log level — this is the evidence that the
					// end->begin bounce did not downgrade the app).
					U_LOG_W("oxr: xrBeginSession restoring content mode %u after an "
					        "end->begin cycle (#1041)",
					        restore);
				}
			}
			uint32_t default_mode = head->hmd->active_rendering_mode_index;

			/*
			 * #1499: which of the two mode floors applies. A LEGACY app
			 * (no XR_DXR_display_info) was sized by oxr_system_fill_in()
			 * for the mode #1510 already picked, so it must keep exactly
			 * that mode; an EXTENSION app is floored here, from the view
			 * configuration it just begun. The two are mutually exclusive
			 * on purpose - re-flooring a legacy session would move it away
			 * from the mode its compromise view scale was computed from.
			 */
			const bool legacy_session = !sess->sys->inst->extensions.DXR_display_info;

			/*
			 * #1510 legacy mode floor. A legacy session submits a fixed
			 * two views; a mode with more tiles than that leaves the rest
			 * at the clear colour. oxr_system_fill_in() already sized the
			 * app for the floored mode, so this is where the display
			 * actually moves there — do it BEFORE the set_property below,
			 * so the hardware state, the device index and the compromise
			 * scale come up as one coherent set. The decision (including
			 * "not allowed to move": pinned device, service mode) was made
			 * at xrGetSystem; this never re-decides it.
			 */
			if (legacy_session && sess->sys->legacy_rendering_mode_forced &&
			    sess->sys->legacy_rendering_mode_index < head->rendering_mode_count &&
			    default_mode < head->rendering_mode_count &&
			    sess->sys->legacy_rendering_mode_index != default_mode) {
				const uint32_t floored = sess->sys->legacy_rendering_mode_index;
				U_LOG_W(
				    "oxr: LEGACY mode floor (#1510) - rendering mode %u ('%s', %u views) "
				    "cannot be filled by a 2-view legacy submission; switching to "
				    "mode %u ('%s', %u views)",
				    default_mode, head->rendering_modes[default_mode].mode_name,
				    head->rendering_modes[default_mode].view_count, floored,
				    head->rendering_modes[floored].mode_name,
				    head->rendering_modes[floored].view_count);
				default_mode = floored;
				// The device's set_property below normally owns this write;
				// do it here too so a driver that only tracks the mode
				// internally still reports the floored index to the
				// compositor (which derives its tile grid from it).
				head->hmd->active_rendering_mode_index = floored;
			}

			/*
			 * #1499: the same floor for an EXTENSION session, which #1510
			 * deliberately left alone. An app that enabled
			 * XR_DXR_display_info can see the modes and request one, but it
			 * still submits only as many views as the primary view
			 * configuration it BEGAN reports - 2 under PRIMARY_STEREO, even
			 * on a device sitting in a 4-view mode - so the capability loss
			 * is identical: the compositor's under-submit clamp paints the
			 * first tiles and the per-frame clear leaves the rest flat.
			 *
			 * BEGIN-time, not xrGetSystem-time like #1510's: this is the
			 * first moment sess->view_config_view_count is authoritative
			 * (it is seeded to the system's first advertised type at
			 * xrCreateSession and overwritten by the block at the top of
			 * this function). Nothing is resized - an extension app's
			 * swapchain is worst-case-sized across all modes (ADR-010), so
			 * only the recommended view SCALES move.
			 *
			 * A PRIMARY_MULTIVIEW_DXR session passes the device max here, so
			 * oxr_pick_fillable_mode_index() returns the active index for
			 * every mode and this whole block is inert - #1486's capability
			 * is untouched by construction.
			 */
			if (!legacy_session && oxr_session_mode_floor_enabled()) {
				// Multi-screen M3: a multiview session reports one view set
				// per segment; what fills a mode is ONE segment's share.
				const uint32_t max_submit = oxr_segment_views_per_segment_capacity(
				    sess->view_config_view_count != 0 ? sess->view_config_view_count : 2,
				    sess->view_config_type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR,
				    head->hmd->view_count);

				// The two carve-outs, shared verbatim with the denial in
				// oxr_xrRequestDisplayRenderingModeDXR so they cannot diverge.
				if (oxr_session_may_move_display_mode(sess, head, NULL, NULL) &&
				    default_mode < head->rendering_mode_count) {
					const uint32_t floored = oxr_pick_fillable_mode_index(
					    head->rendering_modes, head->rendering_mode_count, default_mode,
					    max_submit);
					if (floored != default_mode && floored < head->rendering_mode_count) {
						const uint32_t prev = default_mode;
						U_LOG_W(
						    "oxr: MODE FLOOR (#1499) - rendering mode %u ('%s', %u "
						    "views) cannot be filled by a %u-view session (view "
						    "config 0x%08x); switching to mode %u ('%s', %u views)",
						    prev, head->rendering_modes[prev].mode_name,
						    head->rendering_modes[prev].view_count, max_submit,
						    (uint32_t)sess->view_config_type, floored,
						    head->rendering_modes[floored].mode_name,
						    head->rendering_modes[floored].view_count);
						default_mode = floored;
						// Mirrors #1510's write-through above: the
						// set_property below normally owns this, but a
						// driver that only tracks the mode internally must
						// still report the floored index to the compositor,
						// which derives its tile grid from it.
						head->hmd->active_rendering_mode_index = floored;

						/*
						 * Nothing to cache for the floored mode's per-view
						 * scales. The write above is the whole update: the
						 * scale of the mode now active is derived from the
						 * mode table on demand
						 * (xrt_device_get_active_mode_view_scale), so this
						 * path, the request path (oxr_api_session.c, step 4)
						 * and the RENDERING_MODE_CHANGE poll arm below cannot
						 * disagree the way three hand-maintained copies of
						 * one number could.
						 *
						 * The #1488 live-views shadow (oxr_views_change_*)
						 * is deliberately NOT written here, and the reason
						 * is NOT "it derives from these scales" - it does
						 * not. The shadow is fed at xrEndFrame from the
						 * RENDERER's view dims
						 * (comp_*_compositor_get_recommended_view_size),
						 * which the renderer recomputes from
						 * active_rendering_mode_index - the mode's
						 * view_width_pixels through
						 * u_tiling_compute_canvas_view() - not from these
						 * scales at all.
						 *
						 * So the right thing is to leave it alone and let
						 * the seeded-but-frozen shadow do its job:
						 * oxr_views_change_seed() baselines the edge
						 * detector on the FROZEN xrCreateInstance snapshot
						 * precisely so that the first sample which differs
						 * from it counts as a change, and the first
						 * xrEndFrame after this floor is exactly such a
						 * sample. The clamp, the 1 Hz throttle and the EXT
						 * doorbell all follow from there.
						 *
						 * Writing it here would also be writing a number we
						 * do not have: a hosted/IPC-class session has no
						 * pixel dims at xrBeginSession (no window yet, no
						 * first frame), so the value would be a guess that
						 * could ring the doorbell for a size the compositor
						 * never adopts. Consequence worth knowing: an
						 * XR_EXT_view_configuration_views_change app sees
						 * PRE-floor dims until its first xrEndFrame.
						 */

						/*
						 * Tell the app. It enumerated the modes before
						 * xrBeginSession (the windowspace probe does
						 * exactly that), so a cached isActive would
						 * otherwise be stale from the first frame - and an
						 * extension app is entitled to know which mode it
						 * is painting.
						 *
						 * sess->hardware_display_3d is NOT written here.
						 * Every other writer sets it only once the mode
						 * change has actually taken (on the request path's
						 * success, or from the service's
						 * HARDWARE_DISPLAY_STATE_CHANGE event), and
						 * oxr_session_request_display_mode() below sets it
						 * on success anyway. Setting it optimistically here
						 * would make a LATER, real hardware toggle look
						 * like a no-op if this request failed.
						 */
						oxr_event_push_XrEventDataRenderingModeChanged(log, sess, prev,
						                                               floored);
					}
				}

				/*
				 * The two carve-outs: a device that PINS its mode
				 * (SIM_DISPLAY_FORCE_MODE) and service mode, where the panel
				 * lease owns the display-global mode. In both the floor is
				 * not applied and the under-submit clamp stands - but it is
				 * never SILENT, which was the whole complaint in #1499.
				 * WARNed here and not at xrCreateSession (unlike #1510's
				 * legacy twin) because the session's view configuration does
				 * not exist yet at create time.
				 */
				if (default_mode < head->rendering_mode_count &&
				    !oxr_mode_fillable_by(&head->rendering_modes[default_mode], max_submit)) {
					U_LOG_W(
					    "oxr: session in an UNFILLABLE rendering mode (#1499): mode %u "
					    "('%s') has %u views, this session can submit %u - the remaining "
					    "tiles stay at the clear colour (device pins its mode, or the "
					    "panel lease owns it in service mode)",
					    default_mode, head->rendering_modes[default_mode].mode_name,
					    head->rendering_modes[default_mode].view_count, max_submit);
				}
			}

			sess->last_rendering_mode_index = default_mode;

			// #1499 / ADR-065: the same fill limit, handed to the in-process
			// compositor for its V / '1' keys, so a key never moves this
			// session into the mode the floor above took it out of.
			oxr_session_publish_mode_fill_views(sess, head, legacy_session);

			if (default_mode < head->rendering_mode_count) {
				struct xrt_rendering_mode *mode = &head->rendering_modes[default_mode];
				oxr_session_request_display_mode(log, sess, mode->hardware_display_3d);
				xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, default_mode);
				// #553: seed the server's CONTENT mode copy before the
				// first frame (out-of-process only; no-op in-process).
				oxr_session_push_rendering_mode_ipc(sess, default_mode);
			} else {
				oxr_session_request_display_mode(log, sess, true);
			}
		} else {
			oxr_session_request_display_mode(log, sess, true);
		}
	}
#endif

#ifdef OXR_HAVE_DXR_android_surface_binding
	// #1396: an app that STARTS inside an OEM-scaled container has already
	// published its rect (session create seeds one, and its Choreographer runs
	// before the first frame), so the hint may have been computed before it had
	// any chance to poll. Re-deliver it here — the first xrPollEvent after
	// xrBeginSession is the earliest point every app is listening.
	oxr_android_window_hint_reemit(log, sess);
#endif

	// ADR-061 arm 2: an in-process session offers itself for sharing over its
	// service link (background connect; no-op for IPC sessions / sharing off).
	oxr_service_link_session_begin(sess);

	return oxr_session_success_result(sess);
}

XrResult
oxr_session_end(struct oxr_logger *log, struct oxr_session *sess)
{
	// there is a bug in Unreal 4 where calling this function will result in a crash, so skip it.
	if (sess->sys->inst->quirks.skip_end_session) {
		return XR_SUCCESS;
	}

	/*
	 * If the session is not running when the application calls xrEndSession, the runtime must return
	 * error XR_ERROR_SESSION_NOT_RUNNING
	 */
	if (!oxr_frame_sync_is_session_running(&sess->frame_sync)) {
		return oxr_error(log, XR_ERROR_SESSION_NOT_RUNNING, "Session is not running");
	}

#ifdef XRT_OS_ANDROID
	// P2b: the session leaves the runtime's session registry.
	oxr_session_status_end(sess);
#endif

	/*
	 * If the session is still running when the application calls xrEndSession, but the session is not yet in
	 * the XR_SESSION_STATE_STOPPING state, the runtime must return error XR_ERROR_SESSION_NOT_STOPPING.
	 */
	if (sess->state != XR_SESSION_STATE_STOPPING) {
		return oxr_error(log, XR_ERROR_SESSION_NOT_STOPPING, "Session is not stopping");
	}

	// Release the panel on session end: hardware 2D, and reset THIS session's
	// content mode to 0.
	//
	// What must NOT happen here is pushing that reset to the server. The
	// server's head device is shared by every client for the whole service
	// lifetime, so `oxr_session_push_rendering_mode_ipc(sess, 0)` did not
	// "reset on exit" — it installed 2D as the DEFAULT that the next client
	// inherits. oxr_session_begin() reads `active_rendering_mode_index` and
	// faithfully requests that mode's hardware_display_3d, so after the first
	// app exited, EVERY later standalone client on that service came up flat:
	// mono views, collapsed Kooima, and no way back except restarting the
	// service. In-process never showed it because the reset dies with the
	// process. (#762 family — mode state decoupled from the panel.)
	//
	// The service already had the right rule elsewhere: the #814 teardown
	// failsafe drives hardware 2D but explicitly CLEARS pending_content_mode
	// so "a half-applied mode switch from a dying client must not ride along".
	// The push below was the one place that violated it, so it is gone. The
	// local reset stays (it is this process's own state), and the hardware-2D
	// request stays — releasing the lens on exit is correct and is what
	// actually makes the panel go flat.
#ifdef OXR_HAVE_DXR_display_info
	{
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL && head->rendering_mode_count > 0 &&
		    !head->rendering_modes[0].hardware_display_3d) {
			// #1041: xrEndSession is NOT always "the app is going away" —
			// Android bounces an app through end→begin on a window
			// resize/pause. Remember what we are dropping so
			// oxr_session_begin() can restore it; without this the begin
			// faithfully republishes mode 0 and the app is stuck in flat
			// 2D content next to a 3D lens. Nothing is pushed to the
			// server here (see above), so this is purely this session's
			// own state — the single mode field stays the only authority.
			if (head->hmd != NULL && head->hmd->active_rendering_mode_index != 0) {
				// #939: on the system, so the next session in this process
				// restores it too (see oxr_session_begin).
				sess->sys->ended_rendering_mode_index = head->hmd->active_rendering_mode_index;
				sess->sys->has_ended_rendering_mode = true;
			}
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, 0);
			head->hmd->active_rendering_mode_index = 0;
			// Our own write, not a change to report (#2801).
			sess->last_rendering_mode_index = 0;
		}
		oxr_session_request_display_mode(log, sess, false);
	}
#endif

	struct xrt_compositor *xc = sess->compositor;
	if (xc != NULL) {
		if (sess->frame_id.waited > 0) {
			xrt_comp_discard_frame(xc, sess->frame_id.waited);
			sess->frame_id.waited = -1;
		}
		if (sess->frame_id.begun > 0) {
			xrt_comp_discard_frame(xc, sess->frame_id.begun);
			sess->frame_id.begun = -1;
		}
		sess->frame_started = false;

		xrt_result_t xret = xrt_comp_end_session(xc);
		OXR_CHECK_XRET(log, sess, xret, xrt_comp_end_session);
	} else {
		// Headless, pretend we got event from the compositor.
		sess->compositor_visible = false;
		sess->compositor_focused = false;
	}

	// #2467: under sessions_mutex, as in the poll (see oxr_session_change_state).
	os_mutex_lock(&sess->sys->inst->sessions_mutex);
	oxr_session_change_state(log, sess, XR_SESSION_STATE_IDLE, 0);
	if (sess->exiting) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_EXITING, 0);
	} else {
#ifndef XRT_OS_ANDROID
		// @todo In multi-clients scenario with a session being reused, changing session
		//       state to XR_SESSION_STATE_READY would cause application to call xrBeginSession
		//       immediately and this is not desired. On Android platform, runtime would
		//       change session state to XR_SESSION_STATE_READY once application goes to
		//       foreground again. But on other platform it's not handled yet.
		oxr_session_change_state(log, sess, XR_SESSION_STATE_READY, 0);
#endif // !XRT_OS_ANDROID
	}
	os_mutex_unlock(&sess->sys->inst->sessions_mutex);
	XrResult ret = oxr_frame_sync_end_session(&sess->frame_sync);
	if (ret != XR_SUCCESS) {
		return oxr_error(log, ret, "Frame sync object refused to let us end session, probably not running");
	}
	sess->has_ended_once = false;

	// ADR-061 arm 2: no longer listed as a share source (the link stays for lift).
	oxr_service_link_session_end(sess);

	return oxr_session_success_result(sess);
}

XrResult
oxr_session_request_exit(struct oxr_logger *log, struct oxr_session *sess)
{
	if (sess->state == XR_SESSION_STATE_FOCUSED) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
	}
	if (sess->state == XR_SESSION_STATE_VISIBLE) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
	}
	if (!sess->has_ended_once && sess->state != XR_SESSION_STATE_SYNCHRONIZED) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
		// Fake the synchronization.
		sess->has_ended_once = true;
	}

	//! @todo start fading out the app.
	oxr_session_change_state(log, sess, XR_SESSION_STATE_STOPPING, 0);
	sess->exiting = true;
	return oxr_session_success_result(sess);
}

/*!
 * Runtime-INITIATED session exit: the user closed the window the runtime owns.
 *
 * Drives the app to STOPPING so it calls xrEndSession, with `exiting` set first
 * so xrEndSession then goes IDLE → EXITING rather than IDLE → READY. Without
 * that, an app that restarts VR whenever it sees READY (Blender) immediately
 * opens a new window, in a loop. Idempotent: repeat calls are no-ops once
 * `exiting` is set.
 *
 * Shared by the out-of-process route (@ref XRT_SESSION_EVENT_EXIT_REQUEST,
 * pushed by the multi/service compositor) and the in-process one (#999:
 * @ref XRT_ERROR_COMPOSITOR_WINDOW_CLOSED from wait_frame — the native
 * compositors have no session event sink to push an event through).
 */
static void
session_begin_runtime_exit(struct oxr_logger *log, struct oxr_session *sess)
{
	if (sess->exiting) {
		return;
	}
	sess->exiting = true;

	if (sess->state == XR_SESSION_STATE_FOCUSED) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
	}
	if (sess->state == XR_SESSION_STATE_VISIBLE) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
	}
	if (!sess->has_ended_once && sess->state != XR_SESSION_STATE_SYNCHRONIZED) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
		sess->has_ended_once = true;
	}
	oxr_session_change_state(log, sess, XR_SESSION_STATE_STOPPING, 0);
}

#ifdef OXR_HAVE_FB_passthrough
static inline XrPassthroughStateChangedFlagsFB
xrt_to_passthrough_state_flags(enum xrt_passthrough_state state)
{
	XrPassthroughStateChangedFlagsFB res = 0;
	if (state & XRT_PASSTHROUGH_STATE_CHANGED_REINIT_REQUIRED_BIT) {
		res |= XR_PASSTHROUGH_STATE_CHANGED_REINIT_REQUIRED_BIT_FB;
	}
	if (state & XRT_PASSTHROUGH_STATE_CHANGED_NON_RECOVERABLE_ERROR_BIT) {
		res |= XR_PASSTHROUGH_STATE_CHANGED_NON_RECOVERABLE_ERROR_BIT_FB;
	}
	if (state & XRT_PASSTHROUGH_STATE_CHANGED_RECOVERABLE_ERROR_BIT) {
		res |= XR_PASSTHROUGH_STATE_CHANGED_RECOVERABLE_ERROR_BIT_FB;
	}
	if (state & XRT_PASSTHROUGH_STATE_CHANGED_RESTORED_ERROR_BIT) {
		res |= XR_PASSTHROUGH_STATE_CHANGED_RESTORED_ERROR_BIT_FB;
	}
	return res;
}
#endif


// ADR-047 Amendment 10 (defined with the locate path below).
static bool
oxr_session_is_ipc_client(const struct oxr_session *sess);
static void
locate_note_effective_table(struct oxr_session *sess, const struct xrt_segment_metrics *m);

#ifdef OXR_HAVE_DXR_display_info
//! ADR-066 C1.6: at most one table-changed event per session per second.
#define OXR_MODE_TABLE_EVENT_MIN_NS (1000ull * 1000ull * 1000ull)

/*!
 * ADR-066 C1: tell the app when a 3D-mode switch remapped the head's slot 1.
 *
 * Polled from oxr_session_poll, i.e. from the app's own xrPollEvent: first
 * u_device_rendering_modes_sync makes the table current (in-process: re-read
 * the screen's 3D-mode choice and the driver's default at most once a second;
 * IPC: re-copy the service's table when its generation moved). Then, on a new
 * generation:
 *  - the slot index does NOT move (the app owns its 2D/3D state) - except when
 *    this session sits in slot 1 and cannot fill the new entry (a 2-view
 *    session facing a 4-view slot 1): it is floored to slot 0 exactly as at
 *    xrBeginSession (#1499), and told with XrEventDataRenderingModeChangedDXR
 *    1 -> 0, queued FIRST;
 *  - then one XrEventDataRenderingModeTableChangedDXR (XR_DXR_display_info v27)
 *    carrying the active index, flags 0 (C1 never asks for recreation). It is
 *    queued here, never inside xrRequestDisplayRenderingModeDXR, so it is
 *    never the answer to a request; at most one per second per session,
 *    coalesced to the latest table (a newer generation inside the second waits
 *    and is reported once). XrEventDataRenderingModeChangedDXR is never sent
 *    with an unchanged index;
 *  - in-process, when the session is in slot 1 and the new entry wants the
 *    other lens state (a passthrough entry vs a 3D one), the lens follows, with
 *    the usual hardware-state event.
 */
static void
oxr_session_rendering_modes_poll(struct oxr_logger *log, struct oxr_session *sess)
{
	struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	if (head == NULL || head->hmd == NULL) {
		return;
	}
	const uint64_t now = os_monotonic_get_ns();
	// ADR-047 Amendment 10: every other screen's 3D-mode choice too (in-process:
	// the registry re-reads the store at most once a second; empty elsewhere).
	(void)u_screen_modes_refresh_choices(now, false);
	// Over IPC the service keeps this client's effective table in its shared
	// memory: follow it here too, so an app that polls without locating (or
	// between locates) is told when its window changes screen.
	if (oxr_session_is_ipc_client(sess)) {
		struct xrt_segment_metrics m;
		memset(&m, 0, sizeof(m));
		(void)comp_ipc_client_compositor_get_effective_table(&sess->xcn->base, &m.table);
		locate_note_effective_table(sess, &m);
	}
	const uint32_t gen = u_device_rendering_modes_sync(head, now);
	const bool slots_moved = gen != sess->rendering_mode_generation;
	const bool screen_moved = sess->eff_table_gen != sess->eff_table_gen_told;
	if (!slots_moved && !screen_moved) {
		return;
	}
	if (!sess->sys->inst->extensions.DXR_display_info) {
		sess->rendering_mode_generation = gen;
		sess->eff_table_gen_told = sess->eff_table_gen;
		return; // a legacy app cannot be told; its table is current anyway
	}
	if (sess->rendering_mode_table_event_ns != 0 &&
	    now - sess->rendering_mode_table_event_ns < OXR_MODE_TABLE_EVENT_MIN_NS) {
		return; // coalesce: the next poll past the second reports the latest table
	}
	sess->rendering_mode_generation = gen;
	sess->eff_table_gen_told = sess->eff_table_gen;
	uint32_t cur = head->hmd->active_rendering_mode_index;
	if (cur >= head->rendering_mode_count) {
		return;
	}
	const bool service_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;

	if (!slots_moved) {
		// Only the window's screen changed: the app's slot does not move and
		// no lens is asked for (each screen's DP renders the app's mode).
		const struct xrt_effective_mode_table *e = &sess->eff_table;
		if (e->valid) {
			U_LOG_W(
			    "oxr: rendering-mode table changed (ADR-047 Amendment 10): the window moved - slot 1 is "
			    "now '%s' (%u views, %ux%u tiles, scale %.3f x %.3f) on screen 0x%016llx",
			    e->slot[1].mode_name, e->slot[1].view_count, e->slot[1].tile_columns, e->slot[1].tile_rows,
			    (double)e->slot[1].view_scale_x, (double)e->slot[1].view_scale_y,
			    (unsigned long long)e->majority_screen_id);
		} else {
			U_LOG_W(
			    "oxr: rendering-mode table changed (ADR-047 Amendment 10): the window is back on the "
			    "session screen - its display's table");
		}
		sess->rendering_mode_table_event_ns = now;
		oxr_event_push_XrEventDataRenderingModeTableChanged(log, sess, cur, 0);
		return;
	}

	if (cur == U_RENDERING_MODE_3D && oxr_session_mode_floor_enabled() &&
	    oxr_frame_sync_is_session_running(&sess->frame_sync) && sess->view_config_view_count > 0 &&
	    oxr_session_may_move_display_mode(sess, head, NULL, NULL)) {
		const uint32_t max_submit = oxr_segment_views_per_segment_capacity(
		    sess->view_config_view_count,
		    sess->view_config_type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR, head->hmd->view_count);
		if (!oxr_mode_fillable_by(&head->rendering_modes[cur], max_submit)) {
			U_LOG_W(
			    "oxr: 3D-mode switch (ADR-066 C1) put '%s' (%u views) in slot 1, which this %u-view "
			    "session "
			    "cannot fill - floored to 2D (#1499)",
			    head->rendering_modes[cur].mode_name, head->rendering_modes[cur].view_count, max_submit);
			head->hmd->active_rendering_mode_index = U_RENDERING_MODE_2D;
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)U_RENDERING_MODE_2D);
			oxr_session_request_display_mode(log, sess, false);
			sess->last_rendering_mode_index = U_RENDERING_MODE_2D;
			oxr_event_push_XrEventDataRenderingModeChanged(log, sess, cur, U_RENDERING_MODE_2D);
			cur = U_RENDERING_MODE_2D;
		}
	}

	if (cur == U_RENDERING_MODE_3D && !service_mode) {
		const bool want_hw =
		    u_rendering_modes_index_wants_hw_3d(head->rendering_modes, head->rendering_mode_count, cur);
		if (want_hw != sess->hardware_display_3d) {
			oxr_session_request_display_mode(log, sess, want_hw);
			if (!oxr_session_window_hidden(sess)) {
				oxr_event_push_XrEventDataHardwareDisplayStateChanged(log, sess,
				                                                      want_hw ? XR_TRUE : XR_FALSE);
			}
		}
	}
	U_LOG_W("oxr: rendering-mode table changed (ADR-066 C1, generation %u): slot 1 is now '%s' (%u views)", gen,
	        head->rendering_mode_count > 1 ? head->rendering_modes[1].mode_name : "-",
	        head->rendering_mode_count > 1 ? head->rendering_modes[1].view_count : 0);
	sess->rendering_mode_table_event_ns = now;
	oxr_event_push_XrEventDataRenderingModeTableChanged(log, sess, cur, 0);
}
#endif // OXR_HAVE_DXR_display_info

XrResult
oxr_session_poll(struct oxr_logger *log, struct oxr_session *sess)
{
	struct xrt_session *xs = sess->xs;
	xrt_result_t xret;

	if (xs == NULL) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "xrt_session is null");
	}

	// #999: in-process native-compositor sessions get "the user closed my
	// window" as XRT_ERROR_COMPOSITOR_WINDOW_CLOSED out of wait_frame (they
	// own no session event sink), which arms runtime_exit_pending. Run the
	// same exit the event route runs, so ESC / X / Alt+F4 ends the session
	// the OpenXR way — STOPPING here, then the app's xrEndSession →
	// EXITING → xrDestroySession — instead of leaving the app spinning on a
	// dead session.
	if (sess->runtime_exit_pending) {
		session_begin_runtime_exit(log, sess);
	}

	// ADR-062 D1: report a visibility-driven lens edge (in-process sessions).
	oxr_session_visibility_poll(log, sess);

#ifdef OXR_HAVE_DXR_display_info
	// ADR-066 C1 / ADR-047 Amendment 10: a live config switch (a screen's 3D
	// mode) remapped slot 1, or the window's screen changed the table. FIRST:
	// its #1499 floor records last_rendering_mode_index and queues its own
	// mode-changed event, so the #2801 poll below finds nothing left to report
	// (one event per index change, never two).
	oxr_session_rendering_modes_poll(log, sess);
	// #2801: report a mode the in-process compositor's keys moved.
	oxr_session_mode_observed_poll(log, sess);
#endif

	// Device loss (XRT_ERROR_COMPOSITOR_DEVICE_LOST, armed by
	// oxr_session_device_lost from whichever call hit it): the transition the out-of-process path gets from
	// XRT_SESSION_EVENT_LOSS_PENDING. Once, and never over EXITING.
	if (sess->runtime_loss_pending) {
		sess->runtime_loss_pending = false;
		if (sess->state != XR_SESSION_STATE_LOSS_PENDING && sess->state != XR_SESSION_STATE_EXITING) {
			oxr_session_change_state(log, sess, XR_SESSION_STATE_LOSS_PENDING, 0);
		}
	}

#ifdef XRT_OS_MACOS
	// Skip macOS event pump if the compositor has already been destroyed
	// or the session has ended (IDLE/EXITING). After xrEndSession calls
	// xrt_comp_end_session(), the compositor is in a half-torn-down state
	// but xcn is still non-null. Pumping events (CATransaction flush,
	// CFRunLoop) with a torn-down compositor triggers AppKit/Metal
	// callbacks into freed resources → SIGSEGV.
	if (sess->xcn == NULL ||
	    sess->state == XR_SESSION_STATE_IDLE ||
	    sess->state == XR_SESSION_STATE_EXITING) {
		// Skip macOS event pump AND window close detection — compositor
		// is torn down or tearing down. But fall through to the
		// xrt_session_poll_events loop below so state transitions
		// (IDLE→EXITING) are still delivered to the application.
		goto skip_macos_pump;
	}

	// Pump macOS events on the main thread. NSWindow and CAMetalLayer
	// require periodic run loop processing for the Window Server to
	// commit rendered content to the screen. This is the only place
	// where the app's main thread calls into the runtime each frame.
	extern void oxr_macos_pump_events(struct xrt_device **xdevs, uint32_t xdev_count, struct xrt_device *head,
	                                  bool legacy_app, bool external_window, bool exiting, bool service_mode);
	struct xrt_device *head_dev = GET_XDEV_BY_ROLE(sess->sys, head);
	bool legacy = sess->sys->xsysc != NULL && sess->sys->xsysc->info.legacy_app_tile_scaling;
	bool svc_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;
	oxr_macos_pump_events(sess->sys->xsysd->xdevs, sess->sys->xsysd->xdev_count, head_dev, legacy,
	                      sess->has_external_window, sess->exiting, svc_mode);

	// Check if macOS window was closed (close button or Escape key).
	// For the Vulkan multi compositor this is also handled via
	// XRT_SESSION_EVENT_EXIT_REQUEST, but the Metal native compositor
	// has no session event sink. Checking directly here covers both.
	// Skip this check for external-window / offscreen sessions (Unity plugin
	// sends viewHandle=NULL; the hidden window can't be closed by the user).
	{
		extern bool oxr_macos_window_closed(void);
		if (oxr_macos_window_closed() && !sess->exiting && !sess->has_external_window) {
			U_LOG_W("macOS window closed — requesting session exit");
			session_begin_runtime_exit(log, sess);
		}
	}
#endif

#ifdef XRT_OS_ANDROID
	// Pull the live SurfaceView surface each poll and republish it to
	// android_globals: clears it on background (surface gone) and publishes the
	// fresh surface on resume, so the compositor's per-frame surface re-sync tears
	// down / rebuilds its VkSurfaceKHR instead of wedging on a dead window. This
	// runs every tick (even while backgrounded, since the app keeps polling
	// events), on this JVM-attached thread — the robust alternative to JNI
	// surface-callback registration. #507
	{
		void *cs = android_globals_get_custom_surface();
		if (cs != NULL) {
			android_custom_surface_refresh_window(cs);
		}
	}

	// #558 overlay mode: the avatar intentionally backgrounds its Activity
	// (moveTaskToBack) so the launcher stays the interactive foreground app while
	// the runtime weaves the tiger into a service-owned TYPE_APPLICATION_OVERLAY
	// on top. In that mode the ON_PAUSE lifecycle must NOT stop the session — the
	// overlay is still on-screen, so the client must keep submitting frames. This
	// runs in the CLIENT process, so overlay mode is THIS app's own choice: it's
	// per-app via the app's manifest flag (com.displayxr.overlay_mode), with
	// debug.dxr.overlay as a dev force-all override. When OFF, the normal
	// pause→stopping behavior stands. Resolved once.
	static int s_overlay_mode = -1;
	if (s_overlay_mode < 0) {
		char prop[PROP_VALUE_MAX] = {0};
		bool force = __system_property_get("debug.dxr.overlay", prop) > 0 && prop[0] == '1';
		s_overlay_mode = (force || android_globals_self_declares_overlay()) ? 1 : 0;
	}

	// #1006: a client composited into a workspace controller's overlay is on
	// screen through the controller's surface even while its own Activity is
	// paused behind it — same exemption as the #558 overlay mode.
	const bool workspace_member = android_globals_get_workspace_overlay_member();

	// Most recent Android activity lifecycle event was OnPause: move toward stopping
	if (s_overlay_mode == 0 && !workspace_member &&
	    sess->sys->inst->activity_state == XRT_ANDROID_LIVECYCLE_EVENT_ON_PAUSE) {
		if (sess->state == XR_SESSION_STATE_FOCUSED) {
			U_LOG_I("Activity paused: changing session state FOCUSED->VISIBLE");
			oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
		}

		if (sess->state == XR_SESSION_STATE_VISIBLE) {
			U_LOG_I("Activity paused: changing session state VISIBLE->SYNCHRONIZED");
			oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
		}

		if (sess->state == XR_SESSION_STATE_SYNCHRONIZED) {
			U_LOG_I("Activity paused: changing session state SYNCHRONIZED->STOPPING");
			oxr_session_change_state(log, sess, XR_SESSION_STATE_STOPPING, 0);
		}
		// TODO return here to avoid polling other events?
		// see https://gitlab.freedesktop.org/monado/monado/-/issues/419
	}

	// Most recent Android activity lifecycle event was OnResume: move toward ready
	if (sess->sys->inst->activity_state == XRT_ANDROID_LIVECYCLE_EVENT_ON_RESUME) {
		if (sess->state == XR_SESSION_STATE_IDLE) {
			U_LOG_I("Activity resumed: changing session state IDLE->READY");
			oxr_session_change_state(log, sess, XR_SESSION_STATE_READY, 0);
		}
	}
#endif // XRT_OS_ANDROID

	bool read_more_events = true;
#ifdef XRT_OS_MACOS
skip_macos_pump:
	read_more_events = true;
#endif
	while (read_more_events) {
		union xrt_session_event xse = {0};
		xret = xrt_session_poll_events(xs, &xse);
		OXR_CHECK_XRET(log, sess, xret, "xrt_session_poll_events");

		// dispatch based on event type
		switch (xse.type) {
		case XRT_SESSION_EVENT_NONE:
			// No more events.
			read_more_events = false;
			break;
		case XRT_SESSION_EVENT_STATE_CHANGE:
			sess->compositor_visible = xse.state.visible;
			sess->compositor_focused = xse.state.focused;
			break;
		case XRT_SESSION_EVENT_WINDOW_VISIBILITY_CHANGE: {
			// ADR-062 D4: the service's default policy judged the presenter.
			struct u_wv_report r = {0};
			r.tracked = true;
			r.visible = xse.window_visibility.visible;
			r.foreground = xse.window_visibility.foreground;
			r.reason = (enum xrt_window_visibility_reason)xse.window_visibility.reason;
			r.since_ns = (uint64_t)xse.window_visibility.timestamp_ns;
			oxr_session_window_visibility_apply(log, sess, &r);
			break;
		}
		case XRT_SESSION_EVENT_OVERLAY_CHANGE:
#ifdef OXR_HAVE_EXTX_overlay
			oxr_event_push_XrEventDataMainSessionVisibilityChangedEXTX(log, sess, xse.overlay.visible);
#endif
			break;
		case XRT_SESSION_EVENT_LOSS_PENDING:
			oxr_session_change_state(
			    log, sess, XR_SESSION_STATE_LOSS_PENDING,
			    time_state_monotonic_to_ts_ns(sess->sys->inst->timekeeping, xse.loss_pending.loss_time_ns));
			break;
		case XRT_SESSION_EVENT_LOST:
			// Logged here: the calls that fail because of it are quiet.
			if (!sess->has_lost) {
				oxr_warn(log, "The service reported the session lost");
			}
			sess->has_lost = true;
			break;
		case XRT_SESSION_EVENT_DISPLAY_REFRESH_RATE_CHANGE:
#ifdef OXR_HAVE_FB_display_refresh_rate
			oxr_event_push_XrEventDataDisplayRefreshRateChangedFB( //
			    log,                                               //
			    sess,                                              //
			    xse.display.from_display_refresh_rate_hz,          //
			    xse.display.to_display_refresh_rate_hz);           //
#endif
			break;
		case XRT_SESSION_EVENT_REFERENCE_SPACE_CHANGE_PENDING:
			handle_reference_space_change_pending(log, sess, &xse.ref_change);
			break;
		case XRT_SESSION_EVENT_PERFORMANCE_CHANGE:
#ifdef OXR_HAVE_EXT_performance_settings
			oxr_event_push_XrEventDataPerfSettingsEXTX(
			    log, sess, xse.performance.domain, xse.performance.sub_domain, xse.performance.from_level,
			    xse.performance.to_level);
#endif // OXR_HAVE_EXT_performance_settings
			break;
		case XRT_SESSION_EVENT_PASSTHRU_STATE_CHANGE:
#ifdef OXR_HAVE_FB_passthrough
			oxr_event_push_XrEventDataPassthroughStateChangedFB(
			    log, sess, xrt_to_passthrough_state_flags(xse.passthru.state));
#endif // OXR_HAVE_FB_passthrough
			break;
		case XRT_SESSION_EVENT_VISIBILITY_MASK_CHANGE:
#ifdef OXR_HAVE_KHR_visibility_mask
			oxr_event_push_XrEventDataVisibilityMaskChangedKHR(log, sess, sess->view_config_type,
			                                                   xse.mask_change.view_index);
			break;
#endif // OXR_HAVE_KHR_visibility_mask
		case XRT_SESSION_EVENT_USER_PRESENCE_CHANGE:
#ifdef OXR_HAVE_EXT_user_presence
			oxr_event_push_XrEventDataUserPresenceChangedEXT(log, sess,
			                                                 xse.presence_change.is_user_present);
#endif // OXR_HAVE_EXT_user_presence
			break;
		case XRT_SESSION_EVENT_RENDERING_MODE_CHANGE:
#ifdef OXR_HAVE_DXR_display_info
		{
			struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
			uint32_t cur = xse.rendering_mode_change.current_mode_index;
			if (head != NULL && head->hmd != NULL && cur < head->rendering_mode_count) {
				const struct xrt_rendering_mode *mode = &head->rendering_modes[cur];
				sess->hardware_display_3d = mode->hardware_display_3d;
				// #776 blocker 3: refresh the head's active-mode index from the
				// authoritative event so xrEnumerateDisplayRenderingModesDXR
				// reports a fresh `isActive`. Over IPC `head` is the client
				// proxy whose active_rendering_mode_index is otherwise synced
				// only by ipc_client_hmd_update_inputs — which a submit-only
				// weave present-owner (browser/CEF/WebXR bridge) never calls,
				// since it runs no xrWaitFrame. It DOES pump this event via
				// xrPollEvent, so this keeps its "what mode am I in?" answer
				// current (needed to size contentViewWidth/Height, #774). Writes
				// the same value the device already holds in-process, so it is a
				// harmless idempotent store on the non-IPC path.
				head->hmd->active_rendering_mode_index = cur;
				// That index IS the update: the active mode's per-view scale is
				// derived from the mode table on demand
				// (xrt_device_get_active_mode_view_scale), never cached into
				// xsysc->info.recommended_view_scale_*, which stays the immutable
				// display-level baseline.

				/*
				 * #1499 S4: the honest half for the two cases the
				 * floor cannot cover. The mode moved UNDER this
				 * session - a service-mode panel-lease holder took
				 * the display somewhere, or a pinned device came up
				 * there - and the session cannot fill where it
				 * landed. Nothing is clamped here: the lease holder
				 * decides the mode (ADR-035 D2) and the under-submit
				 * clamp is the documented outcome. What #1499 adds is
				 * that it is no longer SILENT.
				 *
				 * Edge-triggered on `cur != last_rendering_mode_index`
				 * rather than latched in a new session field: this arm
				 * can be re-entered with the same index (the IPC
				 * re-sync writes it idempotently), and a per-entry
				 * one-shot is both what "once per mode" means here and
				 * what avoids growing struct oxr_session.
				 *
				 * Gated on DXR_MODE_FLOOR like the floor and the
				 * denial: the switch promises PRE-#1499 behaviour, and
				 * a log line the runtime never used to print is part
				 * of that promise. Observation-only, so silencing it
				 * costs nothing but the diagnosis.
				 */
				if (oxr_session_mode_floor_enabled() && cur != sess->last_rendering_mode_index &&
				    sess->view_config_view_count > 0 &&
				    oxr_frame_sync_is_session_running(&sess->frame_sync) &&
				    mode->view_count > sess->view_config_view_count) {
					U_LOG_W(
					    "oxr: the display moved into an UNFILLABLE rendering mode "
					    "(#1499): mode %u ('%s') has %u views, this session can submit "
					    "%u - the remaining tiles stay at the clear colour. The mode is "
					    "display-global and this session does not own it (panel lease / "
					    "pinned device); begin on PRIMARY_MULTIVIEW_DXR to fill it",
					    cur, mode->mode_name, mode->view_count, sess->view_config_view_count);
				}
			}
			sess->last_rendering_mode_index = cur;
			oxr_event_push_XrEventDataRenderingModeChanged(
			    log, sess,
			    xse.rendering_mode_change.previous_mode_index,
			    xse.rendering_mode_change.current_mode_index);
		}
#endif // OXR_HAVE_DXR_display_info
			break;
		case XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE:
#ifdef OXR_HAVE_DXR_display_info
			// #961: the service emits this only once the panel state is REAL,
			// so it is the authoritative source for the session's view of it
			// (a service-mode app no longer writes it locally at request time).
			sess->hardware_display_3d = xse.hardware_display_state_change.hardware_display_3d;
			oxr_event_push_XrEventDataHardwareDisplayStateChanged(
			    log, sess,
			    xse.hardware_display_state_change.hardware_display_3d ? XR_TRUE : XR_FALSE);
#endif // OXR_HAVE_DXR_display_info
			break;
		case XRT_SESSION_EVENT_DISPLAY_MODE_REQUEST_DENIED:
#ifdef OXR_HAVE_DXR_display_info
			oxr_event_push_XrEventDataDisplayModeRequestDenied(
			    log, sess, xse.display_mode_request_denied.requested_mode_index,
			    xse.display_mode_request_denied.requested_hw_3d, xse.display_mode_request_denied.reason);
#endif // OXR_HAVE_DXR_display_info
			break;
		case XRT_SESSION_EVENT_FILE_PICKER_COMPLETE:
#ifdef OXR_HAVE_DXR_workspace_file_dialog
			oxr_event_push_XrEventDataFilePickerComplete(
			    log, sess,
			    (XrAsyncRequestIdDXR)xse.file_picker_complete.request_id,
			    (XrFilePickerResultDXR)xse.file_picker_complete.result,
			    xse.file_picker_complete.path);
#endif // OXR_HAVE_DXR_workspace_file_dialog
			break;
		case XRT_SESSION_EVENT_EXIT_REQUEST:
			// Runtime-initiated session exit (e.g. own window was closed).
			// With EXITING, apps destroy the session and stay alive — the user
			// can start a new VR session manually.
			session_begin_runtime_exit(log, sess);
			break;
		default: U_LOG_W("unhandled event type! %d", xse.type); break;
		}
	}

	// ADR-062 D4: the in-process window-visibility verdict (a no-op unless
	// XR_DXR_window_visibility or the minimize default covers the session).
	oxr_session_window_visibility_poll(log, sess);

	// A demoted session (ADR-062 D4) reads as neither visible nor focused:
	// FOCUSED -> VISIBLE -> SYNCHRONIZED in this poll, and back on release.
	const bool comp_visible = sess->compositor_visible && !sess->window_visibility.demoted;
	bool comp_focused = sess->compositor_focused && !sess->window_visibility.demoted;
#ifdef XRT_OS_ANDROID
	// The compositor reports every on-screen session as focused, so in split
	// screen or freeform both apps would read FOCUSED. The app's own window
	// focus says which one the user is in. Unknown (no Activity) keeps the
	// compositor's answer, and a workspace member's focus is the controller's.
	if (sess->sys->inst->window_focus < 0 && !android_globals_get_workspace_overlay_member()) {
		comp_focused = false;
	}
#endif // XRT_OS_ANDROID

	// For AppContainer apps, delay VISIBLE/FOCUSED until the poll AFTER SYNCHRONIZED.
	if (sess->is_appcontainer && sess->state == XR_SESSION_STATE_SYNCHRONIZED) {
		if (sess->appcontainer_synchronized_polled) {
			if (sess->compositor_visible) {
				oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
			}
		} else {
			sess->appcontainer_synchronized_polled = true;
		}
	} else if (!sess->is_appcontainer && sess->state == XR_SESSION_STATE_SYNCHRONIZED && comp_visible) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
	}

	if (sess->state == XR_SESSION_STATE_VISIBLE && comp_focused && !sess->is_appcontainer) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_FOCUSED, 0);
	} else if (sess->is_appcontainer && sess->state == XR_SESSION_STATE_VISIBLE && sess->compositor_focused) {
		// AppContainer: deliver FOCUSED right after VISIBLE
		oxr_session_change_state(log, sess, XR_SESSION_STATE_FOCUSED, 0);
	}

	if (sess->state == XR_SESSION_STATE_FOCUSED && !comp_focused) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
	}

	if (sess->state == XR_SESSION_STATE_VISIBLE && !comp_visible) {
		oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
	}

	return XR_SUCCESS;
}

static inline XrViewStateFlags
xrt_to_view_state_flags(enum xrt_space_relation_flags flags)
{
	XrViewStateFlags res = 0;
	if (flags & XRT_SPACE_RELATION_ORIENTATION_VALID_BIT) {
		res |= XR_VIEW_STATE_ORIENTATION_VALID_BIT;
	}
	if (flags & XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT) {
		res |= XR_VIEW_STATE_ORIENTATION_TRACKED_BIT;
	}
	if (flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) {
		res |= XR_VIEW_STATE_POSITION_VALID_BIT;
	}
	if (flags & XRT_SPACE_RELATION_POSITION_TRACKED_BIT) {
		res |= XR_VIEW_STATE_POSITION_TRACKED_BIT;
	}
	return res;
}

static void
adjust_fov(const struct xrt_fov *original_fov, const struct xrt_quat *original_rotation, struct xrt_fov *adjusted_fov)
{
	struct xrt_quat identity = XRT_QUAT_IDENTITY;

	struct xrt_quat original_rotation_inv;
	math_quat_invert(original_rotation, &original_rotation_inv);

	struct xrt_quat rotation_diff;
	math_quat_rotate(&original_rotation_inv, &identity, &rotation_diff);

	struct xrt_vec3 euler_angles;
	math_quat_to_euler_angles(&rotation_diff, &euler_angles);

	*adjusted_fov = (struct xrt_fov){
	    .angle_left = original_fov->angle_left + euler_angles.y,
	    .angle_right = original_fov->angle_right + euler_angles.y,
	    .angle_up = original_fov->angle_up + euler_angles.x,
	    .angle_down = original_fov->angle_down + euler_angles.x,
	};
}

#ifdef OXR_HAVE_DXR_stereo_comfort
/*
 * XR_DXR_stereo_comfort - the comfort zone for the current viewer.
 *
 * V: the tracked eyes' mean distance from the display plane (the app's raw
 * block when it chains one and it is tracking - that covers IPC - else the
 * in-process cache), else the nominal viewer. Zone: the app's request, else
 * DXR_COMFORT_ZONE (shibata | percival | <diopters>), else Shibata, the web
 * SDK's default. DXR_COMFORT_DEPTH_SCALE (0, 1] is the user's preference.
 */
static void
oxr_session_fill_stereo_comfort(struct oxr_session *sess,
                                const XrViewLocateInfo *info,
                                const void *view_raw_ptr,
                                XrStereoComfortDXR *out)
{
	enum u_stereo_comfort_zone zone = U_STEREO_COMFORT_ZONE_SHIBATA;
	float custom = 0.0f;
	(void)u_stereo_comfort_parse_zone(debug_get_option_comfort_zone(), &zone, &custom);

	const XrStereoComfortRequestDXR *req =
	    OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_STEREO_COMFORT_REQUEST_DXR, XrStereoComfortRequestDXR);
	if (req != NULL) {
		if (req->zone == XR_STEREO_COMFORT_ZONE_SHIBATA_DXR) {
			zone = U_STEREO_COMFORT_ZONE_SHIBATA;
		} else if (req->zone == XR_STEREO_COMFORT_ZONE_PERCIVAL_DXR) {
			zone = U_STEREO_COMFORT_ZONE_PERCIVAL;
		} else if (req->zone == XR_STEREO_COMFORT_ZONE_CUSTOM_DXR && req->customDiopters > 0.0f) {
			zone = U_STEREO_COMFORT_ZONE_CUSTOM;
			custom = req->customDiopters;
		}
	}

	float viewer = 0.0f;
	bool tracked = false;
#ifdef OXR_HAVE_DXR_view_rig
	const XrViewDisplayRawDXR *raw = (const XrViewDisplayRawDXR *)view_raw_ptr;
	if (raw != NULL && raw->isTracking && raw->eyeCountOutput > 0) {
		float zsum = 0.0f;
		for (uint32_t i = 0; i < raw->eyeCountOutput; i++) {
			zsum += raw->rawEyes[i].z;
		}
		viewer = zsum / (float)raw->eyeCountOutput;
		tracked = viewer > 0.0f;
	}
#else
	(void)view_raw_ptr;
#endif
	if (!tracked && sess->comfort_eye_tracked && sess->comfort_eye_z_m > 0.0f) {
		viewer = sess->comfort_eye_z_m;
		tracked = true;
	}
	if (!tracked) {
		oxr_session_get_nominal_viewer(sess, NULL, &viewer);
	}

	struct u_stereo_comfort c;
	u_stereo_comfort_compute(zone, custom, viewer, debug_get_float_option_comfort_depth_scale(), &c);

	out->zone = c.zone == U_STEREO_COMFORT_ZONE_PERCIVAL ? XR_STEREO_COMFORT_ZONE_PERCIVAL_DXR
	            : c.zone == U_STEREO_COMFORT_ZONE_CUSTOM ? XR_STEREO_COMFORT_ZONE_CUSTOM_DXR
	                                                     : XR_STEREO_COMFORT_ZONE_SHIBATA_DXR;
	out->viewerDistanceMeters = c.viewer_m;
	out->viewerTracked = tracked ? XR_TRUE : XR_FALSE;
	out->frontDiopters = c.front_diopters;
	out->behindDiopters = c.behind_diopters;
	out->frontDisparityMeters = c.front_disparity_m;
	out->behindDisparityMeters = c.behind_disparity_m;
	out->userDepthScale = c.user_scale;
}
#endif

#ifdef OXR_HAVE_DXR_depth_budget
/*
 * XR_DXR_depth_budget - the app-facing half of the rear depth budget.
 *
 * The policy itself lives in the compositor (u_rear_budget, fed by the DP's
 * background preview); everything here is transport: read whatever the
 * compositor last decided, convert vH to metres with the session's rig, and
 * fire ONE event per state change — judged once per locate, after the last
 * writer (on IPC the service's reply overwrites the client-side pre-fill).
 */

//! Pull the compositor's latest budget. False = this backend has no policy
//! wired yet, and the caller falls back to the conservative default.
static bool
oxr_session_get_rear_budget(struct oxr_session *sess, struct u_rear_budget_out *out)
{
	if (sess == NULL || sess->xcn == NULL || out == NULL) {
		return false;
	}
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_get_rear_budget(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_get_rear_budget(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_get_rear_budget(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	// Also the VK-via-Metal route: sess->xcn is a comp_metal there too.
	if (sess->is_metal_native_compositor) {
		return comp_metal_compositor_get_rear_budget(&sess->xcn->base, out);
	}
#endif
	// TODO(rear-budget): GL has the DP slot but no preview wiring yet.
	// Returning false here is not a gap in correctness - it is exactly the
	// CLIPPED_NO_SOURCE default, which IS today's shipped behaviour there.
	return false;
}

//! Write @p out. Emits NOTHING: the state-change event is fired once per
//! locate by oxr_session_emit_rear_budget_event(), after the last writer.
static void
oxr_session_write_rear_budget(struct oxr_session *sess,
                              XrRearDepthBudgetDXR *out,
                              float far_offset_vh,
                              XrRearDepthBudgetStateDXR state,
                              float cue_energy)
{
	out->farOffsetVH = far_offset_vh;
	out->state = state;
	out->backgroundCueEnergy = cue_energy;

	// Metres are a convenience, not a second source of truth: without a rig
	// there is no virtual display height to scale by, and 0 says so honestly
	// rather than inventing a scale.
	const float vh = sess->view_rig.virtual_display_height;
	out->farOffsetMeters = (vh > 0.0f) ? far_offset_vh * vh : 0.0f;
}

/*!
 * Fire the state-change event if the state @p out carries differs from the
 * last one this session announced. ONE call per locate, after the last
 * writer.
 *
 * Two writers exist: the in-process policy (or the no-policy default) written
 * before the view math, and, on an IPC session, the service's answer, which
 * overwrites it once the rig reply lands. Emitting from each writer fired two
 * contradictory events per frame under a workspace controller —
 * CLIPPED_NO_SOURCE from the client-side default, then UNRESTRICTED_WORKSPACE
 * from the service — ~120 events/s plus a WARN line for each, on a struct
 * whose final value never changed.
 */
static void
oxr_session_emit_rear_budget_event(struct oxr_session *sess, const XrRearDepthBudgetDXR *out)
{
	const XrRearDepthBudgetStateDXR state = out->state;
	if (!sess->rear_depth_budget_state_known) {
		sess->rear_depth_budget_state_known = true;
		sess->rear_depth_budget_state = state;
		return;
	}
	if (state == sess->rear_depth_budget_state) {
		return;
	}

	const XrRearDepthBudgetStateDXR prev = sess->rear_depth_budget_state;
	sess->rear_depth_budget_state = state;

	struct oxr_logger log;
	oxr_log_init(&log, "rear_depth_budget");
	oxr_event_push_XrEventDataRearDepthBudgetStateChanged(&log, sess, prev, state);
}

//! Fill the chained struct for this locate (no event — see the emit helper).
static void
oxr_session_fill_rear_depth_budget(struct oxr_session *sess, XrRearDepthBudgetDXR *out)
{
	struct u_rear_budget_out b = {0};
	if (oxr_session_get_rear_budget(sess, &b)) {
		oxr_session_write_rear_budget(sess, out, b.far_offset_vh, (XrRearDepthBudgetStateDXR)b.state,
		                              b.cue_energy);
		return;
	}

	// No policy behind this session (yet): the zero-default rule. A
	// transparent session clips at the ZDP - which is what its app already
	// does today - and an opaque one was never restricted in the first place.
	// On an IPC session this is only the pre-fill: the service's answer
	// overwrites it once the rig reply lands, before the event is judged.
	if (sess->transparent_background) {
		oxr_session_write_rear_budget(sess, out, 0.0f, XR_REAR_DEPTH_BUDGET_STATE_CLIPPED_NO_SOURCE_DXR,
		                              0.0f);
	} else {
		oxr_session_write_rear_budget(sess, out, U_REAR_BUDGET_UNRESTRICTED_VH,
		                              XR_REAR_DEPTH_BUDGET_STATE_UNRESTRICTED_OPAQUE_DXR, 0.0f);
	}
}
#endif // OXR_HAVE_DXR_depth_budget

#ifdef OXR_HAVE_DXR_view_rig
/*
 * XR_DXR_view_rig (#396 W7) — descriptor validation policy: CLAMP out-of-range
 * values (one-shot WARN per session), never reject. Per-frame error handling
 * would be awkward for apps animating tunables.
 */
/*
 * What the clamp changed, so the one-shot WARN can name it: the FIRST field
 * that was out of range, its value as given and the value used.
 */
struct view_rig_clamp
{
	bool any;
	const char *field;
	float in;
	float out;
};

static void
view_rig_clamp_note(struct view_rig_clamp *c, const char *field, float in, float out)
{
	if (!c->any) {
		c->field = field;
		c->in = in;
		c->out = out;
	}
	c->any = true;
}

static float
view_rig_clampf_named(float v, float lo, float hi, struct view_rig_clamp *c, const char *field)
{
	// Written as !(v >= lo) so NaN, which compares false both ways, maps to
	// the low bound instead of passing through (#2619).
	if (!(v >= lo)) {
		view_rig_clamp_note(c, field, v, lo);
		return lo;
	}
	if (v > hi) {
		view_rig_clamp_note(c, field, v, hi);
		return hi;
	}
	return v;
}

//! Clamp @p v to [lo, hi], recording the field's source text for the WARN.
#define view_rig_clampf(v, lo, hi, c) view_rig_clampf_named((v), (lo), (hi), (c), #v)

/*
 * Same clamp-never-reject policy for the rig pose's orientation: a quaternion
 * that is not (within 1 %) a unit quaternion, NaN included, becomes identity.
 */
static void
view_rig_sanitize_orientation(struct xrt_pose *pose, struct view_rig_clamp *c)
{
	if (!math_quat_validate_within_1_percent(&pose->orientation)) {
		float len =
		    sqrtf(pose->orientation.x * pose->orientation.x + pose->orientation.y * pose->orientation.y +
		          pose->orientation.z * pose->orientation.z + pose->orientation.w * pose->orientation.w);
		pose->orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		view_rig_clamp_note(c, "pose.orientation (|q|)", len, 1.0f);
	}
}

/*
 * Walk XrViewLocateInfo::next for a chained rig descriptor and parse it into
 * the per-session rig state. Returns the rig type chained on THIS locate —
 * OXR_VIEW_RIG_NONE when nothing is chained. The rig is strictly per-locate
 * (chain it on every locate you want it to drive): a non-chained locate keeps
 * the default behavior, including the raw-eye transport contract in
 * XrView.pose for external-window apps.
 * Values are stored post-clamp and post-boundary-conversion so the locate path
 * consumes them directly: convergenceDiopters (1/m) IS the inverse convergence
 * distance the math takes (identity conversion); full-angle verticalFov
 * converts to half-tan.
 */
static enum oxr_view_rig_type
view_rig_parse_chain(struct oxr_view_rig_state *rig, const void *chain_head)
{
	const XrDisplayRigDXR *drig = OXR_GET_INPUT_FROM_CHAIN(chain_head, XR_TYPE_DISPLAY_RIG_DXR, XrDisplayRigDXR);
	const XrCameraRigDXR *crig = OXR_GET_INPUT_FROM_CHAIN(chain_head, XR_TYPE_CAMERA_RIG_DXR, XrCameraRigDXR);
	// Spec 6 (ADR-034 Amendment 9): follow navigation, per locate.
	const XrViewRigFollowDXR *follow =
	    OXR_GET_INPUT_FROM_CHAIN(chain_head, XR_TYPE_VIEW_RIG_FOLLOW_DXR, XrViewRigFollowDXR);
	rig->follow_flags = follow != NULL ? (uint64_t)follow->flags : 0;
	if (drig == NULL && crig == NULL) {
		if (follow != NULL && !rig->follow_alone_warned) {
			rig->follow_alone_warned = true;
			U_LOG_W(
			    "XR_DXR_view_rig: XrViewRigFollowDXR chained without an XrDisplayRigDXR / XrCameraRigDXR "
			    "- ignored (it modifies a descriptor). Logged once per session.");
		}
		rig->follow_flags = 0;
		return OXR_VIEW_RIG_NONE;
	}

	struct view_rig_clamp clamped = {0};

	// Workspace note: a non-controller workspace client's own rig is honored
	// by default (app visual policy within its canvas). The workspace
	// controller can take it over via xrSetWorkspaceViewRigDXR, applied
	// SERVER-side (ipc_try_get_sr_view_poses substitutes the controller
	// override for the forwarded rig on non-controller locates). There is no
	// client-side gate — gating here would drop the locate off the rig IPC
	// route and break a rig-consuming app's render-ready expectation.

	if (drig != NULL && crig != NULL && !rig->clamp_warned) {
		U_LOG_W("XR_DXR_view_rig: both XrDisplayRigDXR and XrCameraRigDXR chained — "
		        "chain exactly one; using the camera rig");
		rig->clamp_warned = true;
	}

	if (crig != NULL) {
		rig->type = OXR_VIEW_RIG_CAMERA;
		rig->pose = (struct xrt_pose){
		    {crig->pose.orientation.x, crig->pose.orientation.y, crig->pose.orientation.z,
		     crig->pose.orientation.w},
		    {crig->pose.position.x, crig->pose.position.y, crig->pose.position.z}};
		view_rig_sanitize_orientation(&rig->pose, &clamped);
		// Camera-rig ipd/parallax are ABSOLUTE eye-separation / parallax scales (a
		// stereo camera's inter-axial can be any positive value — miniature or
		// giant scenes, or the display-rig equivalent of a zoomed virtual display
		// where es>1). They are NOT the display rig's relative [0,1] comfort
		// factor, so do not clamp them to [0,1] (that truncated the converted
		// rig and shifted the camera<->display toggle). Allow any positive value;
		// divergence comfort is guarded on convergence (comfort_factor =
		// ipd*m2v*invd*N), the correct quantity — not by bounding ipd here.
		rig->ipd_factor = view_rig_clampf(crig->ipdFactor, 0.0f, 1.0e4f, &clamped);
		rig->parallax_factor = view_rig_clampf(crig->parallaxFactor, 0.0f, 1.0e4f, &clamped);
		rig->inv_convergence_distance = view_rig_clampf(crig->convergenceDiopters, 0.0f, 20.0f, &clamped);
		float vfov = view_rig_clampf(crig->verticalFov, 0.01f, 3.13f, &clamped);
		rig->half_tan_vfov = tanf(vfov * 0.5f);
		// metersToVirtual 0/unset → 1.0 (pre-v3 behavior: world unit == meter).
		rig->m2v = crig->metersToVirtual > 0.0f
		               ? view_rig_clampf(crig->metersToVirtual, 0.0001f, 100000.0f, &clamped)
		               : 1.0f;
	} else {
		rig->type = OXR_VIEW_RIG_DISPLAY;
		rig->pose = (struct xrt_pose){
		    {drig->pose.orientation.x, drig->pose.orientation.y, drig->pose.orientation.z,
		     drig->pose.orientation.w},
		    {drig->pose.position.x, drig->pose.position.y, drig->pose.position.z}};
		view_rig_sanitize_orientation(&rig->pose, &clamped);
		rig->virtual_display_height = view_rig_clampf(drig->virtualDisplayHeight, 0.01f, 1000.0f, &clamped);
		// ipd/parallax are NOT clamped to [0,1] here while we are validating the
		// rig math/transition: a near-convergence camera rig converts to a display
		// rig with ipd > 1, and truncating it would mask whether the converter is
		// exact. Comfort is enforced upstream (convergence clamp), not by bounding
		// the display ipd. (Was [0,1]; widened to the camera-rig range.)
		rig->ipd_factor = view_rig_clampf(drig->ipdFactor, 0.0f, 1.0e4f, &clamped);
		rig->parallax_factor = view_rig_clampf(drig->parallaxFactor, 0.0f, 1.0e4f, &clamped);
		rig->perspective_factor = view_rig_clampf(drig->perspectiveFactor, 0.1f, 10.0f, &clamped);
	}

	if (clamped.any && !rig->clamp_warned) {
		U_LOG_W("XR_DXR_view_rig: descriptor value(s) out of range — clamped (first: %s = %g, used %g)",
		        clamped.field, clamped.in, clamped.out);
		rig->clamp_warned = true;
	}

	return rig->type;
}

//! The view locate's rig: parsed into the per-session state the locate path reads.
static enum oxr_view_rig_type
view_rig_update_from_chain(struct oxr_session *sess, const XrViewLocateInfo *viewLocateInfo)
{
	return view_rig_parse_chain(&sess->view_rig, viewLocateInfo);
}

/*
 * XR_DXR_view_rig (#396 W7) workspace-controller override: parse + clamp a rig
 * descriptor (NULL clears) into the xrt-boundary shape and push it to the
 * system compositor, which applies it to the workspace's app-client locates
 * server-side. Same clamp policy + boundary conversions as the per-locate
 * chain parser above. Caller (oxr_xrSetWorkspaceViewRigDXR) has already
 * verified the session is the active workspace controller.
 */
XrResult
oxr_session_set_workspace_view_rig(struct oxr_logger *log, struct oxr_session *sess, const void *rig)
{
	struct xrt_system_compositor *xsysc = sess->sys != NULL ? sess->sys->xsysc : NULL;
	if (xsysc == NULL || xsysc->set_workspace_view_rig == NULL) {
		return oxr_error(log, XR_ERROR_FUNCTION_UNSUPPORTED,
		                 "xrSetWorkspaceViewRigDXR: not supported by this compositor");
	}

	struct xrt_view_rig out = {0};
	out.type = XRT_VIEW_RIG_NONE;

	const XrBaseInStructure *base = (const XrBaseInStructure *)rig;
	if (base != NULL && base->type == XR_TYPE_CAMERA_RIG_DXR) {
		const XrCameraRigDXR *crig = (const XrCameraRigDXR *)rig;
		struct view_rig_clamp clamped = {0};
		out.type = XRT_VIEW_RIG_CAMERA;
		out.pose = (struct xrt_pose){
		    {crig->pose.orientation.x, crig->pose.orientation.y, crig->pose.orientation.z,
		     crig->pose.orientation.w},
		    {crig->pose.position.x, crig->pose.position.y, crig->pose.position.z}};
		view_rig_sanitize_orientation(&out.pose, &clamped);
		// Camera-rig ipd/parallax are ABSOLUTE scales (any positive value), NOT
		// the display rig's relative [0,1] comfort factor — see the matching note
		// above. Bounding them to [0,1] truncated the converted rig and shifted
		// the toggle; comfort is guarded on convergence, not ipd.
		out.ipd_factor = view_rig_clampf(crig->ipdFactor, 0.0f, 1.0e4f, &clamped);
		out.parallax_factor = view_rig_clampf(crig->parallaxFactor, 0.0f, 1.0e4f, &clamped);
		out.inv_convergence_distance = view_rig_clampf(crig->convergenceDiopters, 0.0f, 20.0f, &clamped);
		out.half_tan_vfov = tanf(view_rig_clampf(crig->verticalFov, 0.01f, 3.13f, &clamped) * 0.5f);
		out.m2v = crig->metersToVirtual > 0.0f
		              ? view_rig_clampf(crig->metersToVirtual, 0.0001f, 100000.0f, &clamped)
		              : 1.0f;
		if (clamped.any) {
			U_LOG_W(
			    "xrSetWorkspaceViewRigDXR: camera rig value(s) out of range — clamped (first: %s = %g, "
			    "used %g)",
			    clamped.field, clamped.in, clamped.out);
		}
	} else if (base != NULL && base->type == XR_TYPE_DISPLAY_RIG_DXR) {
		const XrDisplayRigDXR *drig = (const XrDisplayRigDXR *)rig;
		struct view_rig_clamp clamped = {0};
		out.type = XRT_VIEW_RIG_DISPLAY;
		out.pose = (struct xrt_pose){
		    {drig->pose.orientation.x, drig->pose.orientation.y, drig->pose.orientation.z,
		     drig->pose.orientation.w},
		    {drig->pose.position.x, drig->pose.position.y, drig->pose.position.z}};
		view_rig_sanitize_orientation(&out.pose, &clamped);
		out.virtual_display_height = view_rig_clampf(drig->virtualDisplayHeight, 0.01f, 1000.0f, &clamped);
		// Not clamped to [0,1] — see the matching note in oxr_session_set_view_rig.
		out.ipd_factor = view_rig_clampf(drig->ipdFactor, 0.0f, 1.0e4f, &clamped);
		out.parallax_factor = view_rig_clampf(drig->parallaxFactor, 0.0f, 1.0e4f, &clamped);
		out.perspective_factor = view_rig_clampf(drig->perspectiveFactor, 0.1f, 10.0f, &clamped);
		if (clamped.any) {
			U_LOG_W(
			    "xrSetWorkspaceViewRigDXR: display rig value(s) out of range — clamped (first: %s = %g, "
			    "used %g)",
			    clamped.field, clamped.in, clamped.out);
		}
	} else if (base != NULL) {
		return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrSetWorkspaceViewRigDXR: rig must be XrDisplayRigDXR, XrCameraRigDXR, or NULL");
	}
	// base == NULL → clear the override (out.type stays XRT_VIEW_RIG_NONE).

	if (!xsysc->set_workspace_view_rig(xsysc, &out)) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "xrSetWorkspaceViewRigDXR: compositor rejected the rig");
	}
	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_view_rig

/*
 * #1370 - the two legs of the base-space conversion in xrLocateViews.
 *
 * The view math in oxr_session_locate_views runs in the head device's
 * TRACKING-ORIGIN space (the root on every DisplayXR head: the qwerty rig
 * pose, the display plane, the render-ready eyes all live there). The app
 * speaks XrViewLocateInfo::space. T_base_origin is that origin space located
 * in the base space - exactly what oxr_space_locate_device returns for the
 * head (the overseer links a device to its origin space, not to its pose;
 * the tracked head pose rides separately in T_xdev_head). NOT T_base_head:
 * that already carries the head motion the eyes carry too and would apply
 * it twice.
 *
 *   IN : a chained rig pose, documented "in the locate space", is re-expressed
 *        origin-side before the math consumes it.
 *   OUT: the eyes and displayPlanePose are re-expressed base-side on the way
 *        out.
 *
 * Both legs or nothing: every shipping rig app locates in LOCAL and treats
 * the result as rig-local, so converting one leg alone shifts them by the
 * LOCAL offset; converting both is a numerical no-op for them and makes the
 * result spec-correct for everyone else. A base relation with no valid pose
 * bits degrades to the identity (never garbage).
 */
static void
locate_views_pose_base_to_origin(const struct xrt_space_relation *T_base_origin,
                                 const struct xrt_pose *pose_base,
                                 struct xrt_pose *out_pose_origin)
{
	const enum xrt_space_relation_flags valid =
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
	if ((T_base_origin->relation_flags & valid) != valid) {
		*out_pose_origin = *pose_base;
		return;
	}
	struct xrt_pose T_origin_base;
	math_pose_invert(&T_base_origin->pose, &T_origin_base);
	math_pose_transform(&T_origin_base, pose_base, out_pose_origin);
}

static void
locate_views_pose_origin_to_base(const struct xrt_space_relation *T_base_origin,
                                 const struct xrt_pose *pose_origin,
                                 struct xrt_pose *out_pose_base)
{
	const enum xrt_space_relation_flags valid =
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
	if ((T_base_origin->relation_flags & valid) != valid) {
		*out_pose_base = *pose_origin;
		return;
	}
	math_pose_transform(&T_base_origin->pose, pose_origin, out_pose_base);
}

/*
 * #1502 - the VIEW reference space carries the eye-centroid offset.
 *
 * xrLocateViews is the only thing that knows where the eyes ended up: the
 * offset is a function of the DP's eyes, the nominal viewer, the window-centre
 * offset (ADR-012) and the active rendering mode, none of which xrLocateSpace
 * sees. So the offset is MEASURED off the poses this function just wrote and
 * published here, rather than re-derived in oxr_space.c - re-deriving is how
 * the two answers would drift apart, and the whole point is that they cannot.
 *
 * Orientation stays identity: the reported views carry the head orientation,
 * which VIEW already has.
 */
void
oxr_session_get_view_space_offset(struct oxr_session *sess, struct xrt_pose *out_offset)
{
	os_mutex_lock(&sess->view_space_offset_lock);
	*out_offset = sess->view_space_offset;
	os_mutex_unlock(&sess->view_space_offset_lock);
}

void
oxr_session_set_view_space_offset(struct oxr_session *sess, const struct xrt_pose *offset)
{
	os_mutex_lock(&sess->view_space_offset_lock);
	sess->view_space_offset = *offset;
	os_mutex_unlock(&sess->view_space_offset_lock);
}

#ifdef OXR_HAVE_DXR_cursor_depth
/*
 * XR_DXR_cursor_depth v2 - the depth-layer source (ADR-046 Phase 3a).
 *
 * Dispatch to whichever native compositor can read a patch of the submitted
 * depth. Reached only from a frame that requested the source (see
 * oxr_session_frame_end.c), so a compositor never sees a request otherwise.
 */
bool
oxr_session_cursor_depth_hand_request(struct oxr_session *sess, const struct u_cursor_depth_patch_request *req)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		comp_metal_compositor_set_cursor_depth_request(&sess->xcn->base, req);
		return true;
	}
#endif
	// TODO(ADR-046 3a): vk_native, D3D11, D3D12, GL and the IPC/service path
	// do not read the patch yet. The placement then falls back to "no content"
	// (cursor on the display plane) - never an error.
	(void)req;
	return false;
}

/*
 * ADR-046 Phase 4: is this session an IPC client of the D3D11 service (which
 * draws the runtime-drawn cursor for it)? Same gate as every other IPC-bridge
 * call here: service mode, no in-process multi-compositor, none of the native
 * compositors, not a bridge relay. Windows only - the D3D11 service is the
 * Windows service; another service answers every request "not drawn".
 */
static bool
oxr_session_cursor_draw_via_service(struct oxr_session *sess)
{
#ifdef XRT_OS_WINDOWS
	if (sess->xcn == NULL || sess->is_bridge_relay || sess->sys->xsysc == NULL ||
	    !sess->sys->xsysc->info.is_service_mode || sess->sys->xsysc->xmcc != NULL) {
		return false;
	}
	return !sess->is_d3d11_native_compositor && !sess->is_d3d12_native_compositor &&
	       !sess->is_gl_native_compositor && !sess->is_vk_native_compositor && !sess->is_metal_native_compositor;
#else
	(void)sess;
	return false;
#endif
}

/*
 * XR_DXR_cursor_depth v5 - the runtime draws the cursor (ADR-046 Amendment 2
 * B). The in-process Metal, vk_native, GL, D3D11 and D3D12 compositors draw,
 * and (Phase 4) so does the D3D11 service for its IPC clients. Anything else
 * reports "cannot draw", so locates report willDraw = false and the app keeps
 * its flat OS cursor - never no cursor.
 */
bool
oxr_session_cursor_draw_supported(struct oxr_session *sess)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return true;
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return true;
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return true;
	}
#endif
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return true;
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return true;
	}
#endif
	// ADR-046 Phase 4: an IPC client of the D3D11 service - the service draws
	// it (svc_draw_cursor_quads): into the client's atlas for a direct client,
	// or by lifting the workspace cursor onto its window under the shell.
	if (oxr_session_cursor_draw_via_service(sess)) {
		return true;
	}
	return false;
}

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XRT_HAVE_VULKAN)
// From compositor/client/comp_vk_client.c (same forward decl as oxr_workspace.c,
// which keeps the Vulkan headers out of this file).
struct xrt_swapchain *
comp_vk_client_get_inner_xrt_swapchain(struct xrt_swapchain *xsc);
#endif

bool
oxr_session_cursor_draw_hand_request(struct oxr_session *sess, const struct u_cursor_draw_request *req)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		/*
		 * #1948: the request goes straight to the NATIVE compositor
		 * (sess->xcn), bypassing sess->compositor - so a custom sprite
		 * swapchain must be the native one. On the VK-via-Metal route the
		 * app's swapchains are client_vk_swapchain wrappers (created
		 * through the comp_vk_client in sess->compositor), and comp_metal
		 * casts req->image straight to its own comp_metal_swapchain.
		 * Unwrap it exactly as comp_vk_client unwraps every layer's
		 * swapchains before forwarding them to comp_metal.
		 */
		struct u_cursor_draw_request native_req = *req;
#ifdef XRT_HAVE_VULKAN
		if (sess->is_vk_via_metal && native_req.image != NULL) {
			native_req.image = comp_vk_client_get_inner_xrt_swapchain(native_req.image);
		}
#endif
		comp_metal_compositor_set_cursor_draw_request(&sess->xcn->base, &native_req);
		return true;
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		comp_vk_native_compositor_set_cursor_draw_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		comp_gl_compositor_set_cursor_draw_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		comp_d3d11_compositor_set_cursor_draw_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		comp_d3d12_compositor_set_cursor_draw_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_OS_WINDOWS
	// ADR-046 Phase 4: to the D3D11 service, which answers with the outcome of
	// the PREVIOUS request (its draw happens at or after the commit), written
	// into req->report here - so the willDraw latch runs one frame later than
	// in-process. False (nothing to fold) until the service has answered once.
	if (oxr_session_cursor_draw_via_service(sess)) {
		return comp_ipc_client_compositor_set_cursor_draw_request(&sess->xcn->base, req);
	}
#endif
	(void)req;
	return false;
}

/*
 * XR_DXR_cursor_depth v7 - measured disparity (ADR-046 Amendment 3). Every
 * in-process native compositor copies the patch, and (point 6) so does the
 * D3D11 service for its IPC clients; the matcher is the shared
 * u_cursor_measure_run(). Anything else reports "cannot measure", and the
 * placement then has no content (cursor on the plane) - never an error.
 */
bool
oxr_session_cursor_measure_hand_request(struct oxr_session *sess, const struct u_cursor_measure_request *req)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		comp_metal_compositor_set_cursor_measure_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		comp_vk_native_compositor_set_cursor_measure_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		comp_gl_compositor_set_cursor_measure_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		comp_d3d11_compositor_set_cursor_measure_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		comp_d3d12_compositor_set_cursor_measure_request(&sess->xcn->base, req);
		return true;
	}
#endif
#ifdef XRT_OS_WINDOWS
	// ADR-046 Amendment 3 point 6: to the D3D11 service, which measures at the
	// commit that follows and returns its newest finished measurement - the
	// same one-to-three-frame lag as in-process.
	if (oxr_session_cursor_draw_via_service(sess)) {
		return comp_ipc_client_compositor_set_cursor_measure_request(&sess->xcn->base, req);
	}
#endif
	(void)req;
	return false;
}

static bool
oxr_session_cursor_measure_get_result(struct oxr_session *sess, struct u_cursor_measure_result *out)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return comp_metal_compositor_get_cursor_measure_result(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_get_cursor_measure_result(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
	if (sess->is_gl_native_compositor) {
		return comp_gl_compositor_get_cursor_measure_result(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
	if (sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_get_cursor_measure_result(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
	if (sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_get_cursor_measure_result(&sess->xcn->base, out);
	}
#endif
#ifdef XRT_OS_WINDOWS
	if (oxr_session_cursor_draw_via_service(sess)) {
		return comp_ipc_client_compositor_get_cursor_measure_result(&sess->xcn->base, out);
	}
#endif
	(void)out;
	return false;
}

/*!
 * The content disparity under the cursor, measured from the submitted views
 * (spec v7): arm the next xrEndFrame's measurement, and use the newest one
 * that has come back (one or two frames old).
 *
 * Reached only from a hinted locate whose geometry solved - i.e. with the
 * pointer over the canvas - that chained the measured-disparity source.
 *
 * @return true and the content's disparity (eye baselines), or false for "no
 *         confident content" (the screen plane).
 */
static bool
oxr_session_cursor_depth_measured(struct oxr_session *sess,
                                  const XrCursorDepthHintDXR *hint,
                                  const struct u_cursor_depth_view *a,
                                  const struct u_cursor_depth_view *b,
                                  const struct u_cursor_depth_geometry *g,
                                  uint32_t active_view_count,
                                  float *out_disparity)
{
	// Kill switch: decline as "no content", which the spec allows and leaves the OS cursor.
	if (!debug_get_bool_option_cursor_measure()) {
		return false;
	}
	if (!sess->cursor_measure.announced) {
		sess->cursor_measure.announced = true;
		U_LOG_W(
		    "XR_DXR_cursor_depth: measured-disparity source requested - block-matching a cursor-sized "
		    "patch of the submitted views from now on (ADR-046 Amendment 3, one-time notice)");
	}
	float height = hint->cursorHeight;
	if (!(height > 0.0f) || !isfinite(height)) {
		height = U_CURSOR_DEPTH_DEFAULT_HEIGHT;
	}
	sess->cursor_measure.armed = true;
	sess->cursor_measure.u = hint->cursorUV.x;
	sess->cursor_measure.v = hint->cursorUV.y;
	sess->cursor_measure.height = height;
	sess->cursor_measure.active_view_count = active_view_count;

	struct u_cursor_measure_result res;
	if (!oxr_session_cursor_measure_get_result(sess, &res) || !res.valid) {
		return false;
	}
	// Older than ~8 frames: the measurements stopped coming (pointer left,
	// compositor stopped answering) - not evidence about this frame.
	const uint64_t newest = sess->cursor_measure.next_tag;
	if (res.tag == 0 || res.tag > newest || newest - res.tag >= 8) {
		return false;
	}
	if (!res.confident) {
		return false; // sky, flat wall, repetitive texture: the screen plane
	}
	return u_cursor_measure_to_baselines(a, b, g, res.disparity_px, res.sub_w, out_disparity, NULL);
}

static bool
oxr_session_cursor_depth_get_result(struct oxr_session *sess, struct u_cursor_depth_patch_result *out)
{
	if (sess->xcn == NULL) {
		return false;
	}
#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
	if (sess->is_metal_native_compositor) {
		return comp_metal_compositor_get_cursor_depth_result(&sess->xcn->base, out);
	}
#endif
	(void)out;
	return false;
}

/*!
 * The nearest content under the cursor, from the depth the app submitted with
 * its projection layer: arm the next xrEndFrame's patch read, and use the
 * newest read that has come back (one or two frames old).
 *
 * @return true and the content's disparity, or false for "no content".
 */
static bool
oxr_session_cursor_depth_from_layer(struct oxr_session *sess,
                                    const XrViewLocateInfo *viewLocateInfo,
                                    const XrCursorDepthHintDXR *hint,
                                    const struct u_cursor_depth_view *a,
                                    const struct u_cursor_depth_geometry *g,
                                    uint32_t active_view_count,
                                    float *out_disparity)
{
	if (!sess->cursor_depth_source.announced) {
		sess->cursor_depth_source.announced = true;
		U_LOG_W(
		    "XR_DXR_cursor_depth: depth-layer source requested - reading a cursor-sized patch of the "
		    "submitted depth from now on (ADR-046 3a, one-time notice)");
	}

	// Footprint = the sprite plus 50%, as the v1 app guidance says. The canvas
	// aspect comes from the fov tangents: every Kooima view frames the canvas.
	float height = hint->cursorHeight;
	if (!(height > 0.0f) || !isfinite(height)) {
		height = U_CURSOR_DEPTH_DEFAULT_HEIGHT;
	}
	const float tw = tanf(a->fov.angle_right) - tanf(a->fov.angle_left);
	const float th = tanf(a->fov.angle_up) - tanf(a->fov.angle_down);
	const float radius_v = 0.75f * height;
	sess->cursor_depth_source.armed = true;
	sess->cursor_depth_source.u = hint->cursorUV.x;
	sess->cursor_depth_source.v = hint->cursorUV.y;
	sess->cursor_depth_source.radius_v = radius_v;
	sess->cursor_depth_source.radius_u = (tw > 0.0f && th > 0.0f) ? radius_v * th / tw : radius_v;
	sess->cursor_depth_source.active_view_count = active_view_count;

	struct u_cursor_depth_patch_result res;
	if (!oxr_session_cursor_depth_get_result(sess, &res) || !res.valid) {
		return false;
	}
	// A result older than its record slot's lifetime is stale (the cursor has
	// stopped being read, or the compositor stopped answering).
	const uint64_t newest = sess->cursor_depth_source.next_tag;
	if (res.tag == 0 || res.tag > newest || newest - res.tag >= ARRAY_SIZE(sess->cursor_depth_source.frames)) {
		return false;
	}
	const uint32_t slot = (uint32_t)(res.tag % ARRAY_SIZE(sess->cursor_depth_source.frames));
	if (sess->cursor_depth_source.frames[slot].tag != res.tag) {
		return false;
	}
	if (sess->cursor_depth_source.frames[slot].space != viewLocateInfo->space) {
		// v2 requires the projection layer in the locate space: the point is
		// reconstructed from the layer's own poses, and converting between two
		// app spaces is not worth a per-frame space locate for a cursor.
		if (!sess->cursor_depth_source.warned_space) {
			sess->cursor_depth_source.warned_space = true;
			U_LOG_W(
			    "XR_DXR_cursor_depth: the depth layer's space is not the locate space - the "
			    "depth-layer source needs them to be the same XrSpace (one-time warning)");
		}
		return false;
	}

	bool found = false;
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		const struct u_cursor_depth_patch_sample *s = &res.view[i];
		struct xrt_vec3 p;
		float d;
		if (!s->valid ||
		    !u_cursor_depth_point_from_depth_sample(&sess->cursor_depth_source.frames[slot].view[i],
		                                            &sess->cursor_depth_source.frames[slot].depth[i], s->su,
		                                            s->sv, s->raw_depth, &p) ||
		    !u_cursor_depth_point_disparity(g, &p, &d)) {
			continue;
		}
		if (!found || d < *out_disparity) {
			found = true;
			*out_disparity = d;
		}
	}
	return found;
}

/*!
 * Multi-screen M3 (ADR-047): where a split locate places the cursor - the
 * segment under the pointer (oxr_segment_views_cursor_segment) and its view
 * set. Passed as NULL by every locate that keeps one view set.
 */
struct oxr_cursor_segment
{
	//! A segment holds the pointer; false = no cursor this locate.
	bool held;
	//! The pointer, normalised over that segment.
	float u, v;
	//! Its views in the located (and submitted) array.
	uint32_t first_view, view_count;
	//! The segment and its canvas, window px (the frame's routing).
	struct xrt_rect rect, canvas;
};

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): this locate's placement is
 * active and the app asked the runtime to draw it. Keep what the frame's
 * xrEndFrame needs to hand the compositor a draw request, and report
 * willDraw - unless the cursor cannot be drawn, in which case the app keeps
 * its flat OS cursor.
 *
 * Reached only from a hinted locate that chained XrCursorDepthDrawInfoDXR.
 */
static void
oxr_session_arm_cursor_draw(struct oxr_session *sess,
                            const XrViewLocateInfo *viewLocateInfo,
                            const XrCursorDepthDrawInfoDXR *draw_info,
                            const struct u_cursor_depth_geometry *g,
                            float disparity,
                            const struct xrt_vec3 *position,
                            const XrView *views,
                            uint32_t active_view_count,
                            const struct oxr_cursor_segment *cs,
                            XrCursorDepthDrawStateDXR *draw_state)
{
	if (!draw_info->visible) {
		return;
	}
	if (!sess->cursor_draw.announced) {
		sess->cursor_draw.announced = true;
		U_LOG_W(
		    "XR_DXR_cursor_depth: runtime-drawn cursor requested (%s) - drawing it while content pops "
		    "out under it (ADR-046 Amendment 2 B, one-time notice)",
		    draw_info->image != XR_NULL_HANDLE ? "app sprite" : "default look");
	}
	if (!oxr_session_cursor_draw_supported(sess)) {
		if (!sess->cursor_draw.warned_backend) {
			sess->cursor_draw.warned_backend = true;
			U_LOG_W(
			    "XR_DXR_cursor_depth: this compositor cannot draw the cursor yet - reporting willDraw = "
			    "false, the app keeps its OS cursor (one-time warning)");
		}
		return;
	}
	// The last armed frame's projection layer was not in the locate space,
	// or its placement mapped to no pixels in the submitted views: still arm
	// (xrEndFrame re-checks, so a fixed app recovers), but report and draw
	// nothing for this frame.
	// #1952: ... or the compositor refused the last request it was handed.
	const bool will_draw = !(sess->cursor_draw.cannot_draw && sess->cursor_draw.space == viewLocateInfo->space) &&
	                       !sess->cursor_draw.draw_failed &&
	                       u_cursor_draw_latch_allows(&sess->cursor_draw.refusal_latch);

	struct oxr_swapchain *image = NULL;
	if (draw_info->image != XR_NULL_HANDLE) {
		image = XRT_CAST_OXR_HANDLE_TO_PTR(struct oxr_swapchain *, draw_info->image);
		if (image->handle.debug != OXR_XR_DEBUG_SWAPCHAIN || image->sess != sess || image->swapchain == NULL) {
			if (!sess->cursor_draw.warned_image) {
				sess->cursor_draw.warned_image = true;
				U_LOG_W(
				    "XR_DXR_cursor_depth: XrCursorDepthDrawInfoDXR::image is not a live swapchain of "
				    "this session - not drawing (one-time warning)");
			}
			return;
		}
	}

	const float t = 1.0f / (1.0f - disparity);
	const float unit = g->canvas_height * t;
	if (!(unit > 0.0f) || !isfinite(unit)) {
		return;
	}

	// The willDraw contract: report true only for a placement that maps to
	// cursor pixels in THESE views - the same projection xrEndFrame and the
	// compositor use. Otherwise the app would hide its OS cursor for a frame
	// that draws no cursor at all.
	struct u_cursor_depth_view located[XRT_MAX_VIEWS];
	const uint32_t n = active_view_count < XRT_MAX_VIEWS ? active_view_count : XRT_MAX_VIEWS;
	for (uint32_t i = 0; i < n; i++) {
		// XrPosef/XrFovf are layout-identical to xrt_pose/xrt_fov.
		located[i].pose = *(const struct xrt_pose *)&views[i].pose;
		located[i].fov = *(const struct xrt_fov *)&views[i].fov;
	}
	if (!u_cursor_draw_placement_drawable(located, n, position, &g->orientation, unit, NULL)) {
		if (!sess->cursor_draw.warned_undrawable) {
			sess->cursor_draw.warned_undrawable = true;
			U_LOG_W(
			    "XR_DXR_cursor_depth: the cursor placement maps to no pixels in the located views - not "
			    "drawn, reporting willDraw = false (one-time warning)");
		}
		return;
	}

	sess->cursor_draw.armed = true;
	sess->cursor_draw.will_draw = will_draw;
	sess->cursor_draw.space = viewLocateInfo->space;
	sess->cursor_draw.position = *position;
	sess->cursor_draw.orientation = g->orientation;
	sess->cursor_draw.unit = unit;
	sess->cursor_draw.disparity = disparity;
	sess->cursor_draw.view_count = n;
	sess->cursor_draw.image = image;
	sess->cursor_draw.hot_u = draw_info->hotSpot.x;
	sess->cursor_draw.hot_v = draw_info->hotSpot.y;
	sess->cursor_draw.size_m = isfinite(draw_info->sizeMeters) ? draw_info->sizeMeters : 0.0f;
	// Multi-screen M3: xrEndFrame draws with the pointer segment's views.
	sess->cursor_draw.segment_valid = cs != NULL;
	sess->cursor_draw.segment_first_view = cs != NULL ? cs->first_view : 0;
	sess->cursor_draw.segment_rect = cs != NULL ? cs->rect : (struct xrt_rect){{0, 0}, {0, 0}};
	sess->cursor_draw.segment_canvas = cs != NULL ? cs->canvas : (struct xrt_rect){{0, 0}, {0, 0}};
	// #1949: a zone-scoped locate framed its views (and cursorUV, and the
	// unit above) to that zone; xrEndFrame draws through the zone's layer.
	sess->cursor_draw.zone_valid = false;
	sess->cursor_draw.zone_id = 0;
#ifdef OXR_HAVE_DXR_display_zones
	if (sess->sys->inst->extensions.DXR_display_zones) {
		const XrDisplayZoneDXR *zone =
		    OXR_GET_INPUT_FROM_CHAIN(viewLocateInfo, XR_TYPE_DISPLAY_ZONE_DXR, XrDisplayZoneDXR);
		if (zone != NULL && zone->rect.extent.width > 0 && zone->rect.extent.height > 0) {
			sess->cursor_draw.zone_valid = true;
			sess->cursor_draw.zone_id = zone->zoneId;
		}
	}
#endif
	if (draw_state != NULL) {
		draw_state->willDraw = will_draw ? XR_TRUE : XR_FALSE;
	}
}

/*!
 * XR_DXR_cursor_depth (ADR-046): place the depth-aware cursor for this locate.
 *
 * Runs only when the app chained BOTH the hint (the per-frame request) and the
 * placement output - the extension's zero-cost-unless-asked rule. Solved from
 * the views this locate just produced (outermost active pair), so it is
 * correct for every rig, scale, zone and view count >= 2 without reaching into
 * the rig math above.
 */
static void
oxr_session_fill_cursor_depth(struct oxr_session *sess,
                              const XrViewLocateInfo *viewLocateInfo,
                              XrViewState *viewState,
                              const XrView *views,
                              uint32_t active_view_count,
                              const struct oxr_cursor_segment *cs)
{
	// Spec v5: the draw report. Filled (false) whenever chained, so an app
	// never reads a stale willDraw; set true only at the very end below.
	XrCursorDepthDrawStateDXR *draw_state =
	    OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_CURSOR_DEPTH_DRAW_STATE_DXR, XrCursorDepthDrawStateDXR);
	if (draw_state != NULL) {
		draw_state->willDraw = XR_FALSE;
	}

	XrCursorDepthPlacementDXR placement_scratch = {.type = XR_TYPE_CURSOR_DEPTH_PLACEMENT_DXR, .next = NULL};
	XrCursorDepthPlacementDXR *out =
	    OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_CURSOR_DEPTH_PLACEMENT_DXR, XrCursorDepthPlacementDXR);
	const XrCursorDepthHintDXR *hint =
	    OXR_GET_INPUT_FROM_CHAIN(viewLocateInfo, XR_TYPE_CURSOR_DEPTH_HINT_DXR, XrCursorDepthHintDXR);
	// Spec v5: the draw request is looked up ONLY behind the hint - a session
	// that never chains it never reaches the drawing path.
	const XrCursorDepthDrawInfoDXR *draw_info =
	    hint != NULL ? OXR_GET_INPUT_FROM_CHAIN(hint, XR_TYPE_CURSOR_DEPTH_DRAW_INFO_DXR, XrCursorDepthDrawInfoDXR)
	                 : NULL;
	if (out == NULL) {
		if (draw_info == NULL) {
			return; // nothing asked for: no placement output, no draw request
		}
		// A runtime-drawn cursor needs the placement even if the app does
		// not read it.
		out = &placement_scratch;
	}
	out->isActive = XR_FALSE;
	out->pose = (XrPosef){{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
	out->height = 0.0f;
	out->disparity = 0.0f;
	out->targetDisparity = 0.0f;
	if (draw_info != NULL) {
		// This locate decides the frame's draw; it re-arms below only if
		// it will draw.
		sess->cursor_draw.armed = false;
	}

	if (hint == NULL || active_view_count < 2) {
		return;
	}

	// Multi-screen M3: a split locate places the cursor with the views of the
	// segment under the pointer (@p views is that set), the uv over it. No
	// segment under the pointer (a part of the canvas no screen covers): no
	// cursor - the app keeps its OS cursor.
	XrCursorDepthHintDXR seg_hint;
	if (cs != NULL) {
		if (!cs->held) {
			return;
		}
		seg_hint = *hint;
		seg_hint.cursorUV.x = cs->u;
		seg_hint.cursorUV.y = cs->v;
		hint = &seg_hint;
	}

	// XrPosef/XrFovf are layout-identical to xrt_pose/xrt_fov.
	const XrView *first = &views[0];
	const XrView *last = &views[active_view_count - 1];
	struct u_cursor_depth_view a = {*(const struct xrt_pose *)&first->pose, *(const struct xrt_fov *)&first->fov};
	struct u_cursor_depth_view b = {*(const struct xrt_pose *)&last->pose, *(const struct xrt_fov *)&last->fov};

	struct u_cursor_depth_geometry g;
	if (!u_cursor_depth_geometry_solve(&a, &b, hint->cursorUV.x, hint->cursorUV.y, &g)) {
		return;
	}

	struct u_cursor_depth_tuning tuning;
	u_cursor_depth_tuning_defaults(&tuning);

	// Spec v3: optional anchor mode + margin, read only behind the hint.
	// Absent = HYBRID + the default margin.
	enum u_cursor_depth_anchor_mode anchor_mode = U_CURSOR_DEPTH_ANCHOR_HYBRID;
	const XrCursorDepthOptionsDXR *options =
	    OXR_GET_INPUT_FROM_CHAIN(hint, XR_TYPE_CURSOR_DEPTH_OPTIONS_DXR, XrCursorDepthOptionsDXR);
	if (options != NULL) {
		if (options->anchorMode == XR_CURSOR_DEPTH_ANCHOR_MODE_SCREEN_DXR) {
			anchor_mode = U_CURSOR_DEPTH_ANCHOR_SCREEN;
		} else if (options->anchorMode == XR_CURSOR_DEPTH_ANCHOR_MODE_WORLD_DXR) {
			anchor_mode = U_CURSOR_DEPTH_ANCHOR_WORLD;
		}
		if (options->margin > 0.0f && isfinite(options->margin)) {
			tuning.margin = options->margin;
		}
	}
	// Spec v9 (ADR-046 Amendment 5): the depth range, read only behind the
	// hint. Absent, or any value but BOTH = FRONT_ONLY (never behind the glass).
	const XrCursorDepthRangeDXR *range =
	    OXR_GET_INPUT_FROM_CHAIN(hint, XR_TYPE_CURSOR_DEPTH_RANGE_DXR, XrCursorDepthRangeDXR);
	if (range != NULL && range->range == XR_CURSOR_DEPTH_RANGE_MODE_BOTH_DXR) {
		tuning.range = U_CURSOR_DEPTH_RANGE_BOTH;
	}

	float content = 0.0f;
	bool has_content;
	// Spec v2: the source struct is looked up ONLY here, behind the hint -
	// a session that never chains it never reaches the depth-layer path.
	const XrCursorDepthSourceDXR *source =
	    OXR_GET_INPUT_FROM_CHAIN(hint, XR_TYPE_CURSOR_DEPTH_SOURCE_DXR, XrCursorDepthSourceDXR);
	if (source != NULL && source->source == XR_CURSOR_DEPTH_SOURCE_SUBMITTED_DEPTH_DXR) {
		has_content = oxr_session_cursor_depth_from_layer(sess, viewLocateInfo, hint, &a, &g, active_view_count,
		                                                  &content);
	} else if (source != NULL && source->source == XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR) {
		// Spec v7 (ADR-046 Amendment 3): stereo content with no depth.
		has_content = oxr_session_cursor_depth_measured(sess, hint, &a, &b, &g, active_view_count, &content);
	} else {
		const struct xrt_vec3 nearest = {hint->nearestPoint.x, hint->nearestPoint.y, hint->nearestPoint.z};
		has_content = hint->hasContent && u_cursor_depth_point_disparity(&g, &nearest, &content);
	}
	const float target = u_cursor_depth_target(&tuning, has_content, content);
	const uint64_t now_ns = (uint64_t)viewLocateInfo->displayTime;
	const bool reprimed = u_cursor_depth_filter_will_prime(&sess->cursor_depth_filter, &tuning, now_ns);
	if (reprimed) {
		sess->cursor_depth_anchor.has_anchor = false;
	}
	const float disparity = u_cursor_depth_filter_step(&sess->cursor_depth_filter, &tuning, target, now_ns);

	struct xrt_vec3 position;
	float height;
	u_cursor_depth_place_anchored(&g, disparity, hint->cursorHeight, anchor_mode, &sess->cursor_depth_anchor,
	                              hint->cursorUV.x, hint->cursorUV.y, reprimed, now_ns, &position, &height);

	// Diagnostics are filled whether or not a sprite is drawn (spec v4).
	out->disparity = disparity;
	out->targetDisparity = target;

	// Amendment 2 A.3: on the plane it is the OS cursor. isActive (= "draw
	// a sprite, hide the OS cursor") only while the FILTERED disparity is in
	// front of the draw threshold (Amendment 5, RANGE_BOTH: or as far behind
	// the plane, or crossing it toward a target that is). The filter and the
	// anchor above stepped regardless, so the drawn cursor hands back and
	// returns smoothly.
	if (!u_cursor_depth_should_draw_toward(&tuning, disparity, target)) {
		return;
	}
	out->isActive = XR_TRUE;
	out->pose.orientation = (XrQuaternionf){g.orientation.x, g.orientation.y, g.orientation.z, g.orientation.w};
	out->pose.position = (XrVector3f){position.x, position.y, position.z};
	out->height = height;

	if (draw_info != NULL) {
		oxr_session_arm_cursor_draw(sess, viewLocateInfo, draw_info, &g, disparity, &position, views,
		                            active_view_count, cs, draw_state);
	}
}
#endif // OXR_HAVE_DXR_cursor_depth

/*!
 * Multi-screen M3: what one segment's locate uses instead of the session's own
 * DP + window (ADR-047 D3). NULL everywhere below = the single-screen path,
 * byte for byte.
 *
 * Everything is expressed in the REFERENCE frame — the display space of the
 * screen holding most of the window (oxr_segment_views_layout): the eyes are
 * already translated into it, and @ref wm puts the segment's canvas centre
 * there too, so `eye - canvas centre` is the eye relative to the segment as it
 * sits on its own screen (that screen's Kooima).
 */
//! What a per-segment locate reports back to the wrapper (#1502).
struct oxr_locate_segment_out
{
	//! Every segment's locate could measure the VIEW centroid (AND).
	bool measurable;
	//! VIEW's pose in the locate's base space (the same for every segment).
	struct xrt_space_relation T_base_head;
};

/*!
 * #1502: publish the VIEW-space offset that makes `xrLocateSpace(VIEW, base)`
 * equal the centroid of @p views[0, count) — the ACTIVE views.
 */
static void
locate_publish_view_offset(struct oxr_session *sess,
                           const XrView *views,
                           uint32_t count,
                           const struct xrt_space_relation *T_base_head)
{
	if (count == 0) {
		return;
	}
	struct xrt_vec3 centroid = {0.0f, 0.0f, 0.0f};
	for (uint32_t i = 0; i < count; i++) {
		centroid.x += views[i].pose.position.x;
		centroid.y += views[i].pose.position.y;
		centroid.z += views[i].pose.position.z;
	}
	const float inv = 1.0f / (float)count;
	centroid.x *= inv;
	centroid.y *= inv;
	centroid.z *= inv;

	struct xrt_vec3 delta = {centroid.x - T_base_head->pose.position.x, centroid.y - T_base_head->pose.position.y,
	                         centroid.z - T_base_head->pose.position.z};
	struct xrt_quat inv_head;
	math_quat_invert(&T_base_head->pose.orientation, &inv_head);

	struct xrt_pose view_offset = XRT_POSE_IDENTITY;
	math_quat_rotate_vec3(&inv_head, &delta, &view_offset.position);
	oxr_session_set_view_space_offset(sess, &view_offset);
}

struct oxr_locate_segment
{
	//! The canvas: this segment (or, for a stereo session, the whole window).
	struct xrt_window_metrics wm;
	//! The screen DP's eyes, reference frame. have_eyes false = nominal viewer.
	struct xrt_eye_positions eyes;
	bool have_eyes;
	//! The screen's nominal viewer (its own display space).
	float nominal_y_m;
	float nominal_z_m;
	//! Own-screen -> reference-frame translation (applied to the nominal eyes).
	float eye_dx;
	float eye_dy;
	//! This canvas centre minus the whole window's centre, reference metres:
	//! a window-centred display rig puts the WINDOW at its pose, so each
	//! segment's virtual canvas is offset by m2v times this.
	float rig_dx;
	float rig_dy;
	//! A display rig's virtual display height factor for this canvas (its
	//! share of the window's height, oxr_segment_views_vdh_scale); 0 = 1.
	float vdh_scale;
	//! The screen this canvas is on (logs only).
	uint64_t screen_id;
	//! Views this call locates (the per-segment count); 0 = the session's.
	uint32_t view_count;
	//! Publish session-level side effects (#441 tracking edge): only the
	//! majority segment's call does.
	bool side_effects;
	//! Filled by each call for the #1502 VIEW offset, which the wrapper
	//! publishes once over ALL segments' active views. NULL = not wanted.
	struct oxr_locate_segment_out *out;
	//! XR_DXR_cursor_depth: the wrapper places the cursor itself, with the
	//! views of the segment under the pointer.
	bool skip_cursor_depth;
};

/*!
 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): the follow a view locate
 * publishes for rig-frame hand joints (sess->rig_canvas.follow_*). It rides the
 * SAME critical section as the canvas + plane that locate records
 * (session_record_rig_canvas), so a concurrent joint locate never pairs one
 * locate's plane with another's travel; a locate that records no canvas
 * publishes it on its own at the end (session_publish_rig_follow).
 */
struct oxr_rig_follow_pub
{
	//! This locate owes a publish (it owns the session-level side effects).
	bool pending;
	bool valid;
	struct xrt_pose scaled;
};

#ifdef OXR_HAVE_DXR_view_rig
/*!
 * The service's travelled rig for a SEGMENTED locate this service-mode client
 * frames itself (ADR-047 Amendment 3): one round trip per display time, shared
 * by every segment of the window. False = nothing to follow (see
 * comp_ipc_client_compositor_get_rig_travel).
 */
static bool
session_seg_rig_travel(struct oxr_session *sess, int64_t at_ns, struct xrt_pose *out_travel)
{
	if (!sess->seg_rig_travel.cached || sess->seg_rig_travel.at_ns != at_ns) {
		sess->seg_rig_travel.valid =
		    sess->xcn != NULL &&
		    comp_ipc_client_compositor_get_rig_travel(&sess->xcn->base, at_ns, &sess->seg_rig_travel.travel);
		if (!sess->seg_rig_travel.valid) {
			sess->seg_rig_travel.travel = (struct xrt_pose)XRT_POSE_IDENTITY;
		}
		sess->seg_rig_travel.at_ns = at_ns;
		sess->seg_rig_travel.cached = true;
	}
	*out_travel = sess->seg_rig_travel.travel;
	return sess->seg_rig_travel.valid;
}

/*!
 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): the scaled travelled rig
 * `S_k(L(t))` a following locate composes onto its declared pose
 * (`P' = P o S_k(L)`, m_view_rig_follow.h). @p canvas_height_m is the canvas
 * this locate resolved and @p vdh_scale its segment's share of the window's
 * height (0 = not a segment): together the display rig's k, the one the views
 * use. L comes from this process's rig composer, or - @p from_service, a
 * segmented locate of a service-mode session - from the SERVICE, whose kill
 * switch and workspace override then govern. Returns false - and @p out_scaled
 * the identity - when the locate does not follow: the bit is clear, the kill
 * switch is engaged (one WARN per process), or there is no rig (one WARN per
 * session).
 */
static bool
session_view_rig_follow(struct oxr_session *sess,
                        struct oxr_view_rig_state *vr,
                        int64_t at_ns,
                        float vdh_scale,
                        float canvas_height_m,
                        bool from_service,
                        struct xrt_pose *out_scaled)
{
	*out_scaled = (struct xrt_pose)XRT_POSE_IDENTITY;
	if ((vr->follow_flags & (uint64_t)XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR) == 0) {
		return false;
	}
	if (!from_service && !debug_get_bool_option_view_rig_follow_nav()) {
		static bool warned_killed = false;
		if (!warned_killed) {
			warned_killed = true;
			U_LOG_W(
			    "XR_DXR_view_rig: an app asks its view rig to follow navigation, but "
			    "DXR_VIEW_RIG_FOLLOW_NAV=0 - the declared pose is used unchanged. Logged once.");
		}
		return false;
	}
	struct xrt_pose travel;
	bool have_travel;
	if (from_service) {
		have_travel = session_seg_rig_travel(sess, at_ns, &travel);
	} else {
		struct xrt_rig_travel *rt = sess->sys->xsysd != NULL ? sess->sys->xsysd->rig_travel : NULL;
		have_travel = xrt_rig_travel_get(rt, at_ns, &travel);
	}
	if (!have_travel) {
		if (!vr->follow_no_rig_warned) {
			vr->follow_no_rig_warned = true;
			U_LOG_W(
			    "XR_DXR_view_rig: the view rig asks to follow navigation, but %s - nothing to follow. "
			    "Logged once per session.",
			    from_service ? "the service answers no travel for this segmented window (no rig there, "
			                   "its DXR_VIEW_RIG_FOLLOW_NAV=0, or a workspace override)"
			                 : "this process has no rig (no fly camera and no navigation device)");
		}
		return false;
	}
	const float k =
	    vr->type == OXR_VIEW_RIG_CAMERA
	        ? m_view_rig_follow_k_camera(vr->m2v)
	        : m_view_rig_follow_k_display_segment(vr->virtual_display_height, vdh_scale, canvas_height_m);
	m_view_rig_follow_scale(&travel, k, out_scaled);
	return true;
}
#endif // OXR_HAVE_DXR_view_rig

//! Spec 6: publish a follow no canvas record carried (see struct oxr_rig_follow_pub).
static void
session_publish_rig_follow(struct oxr_session *sess, struct oxr_rig_follow_pub *fp)
{
	if (fp == NULL || !fp->pending) {
		return;
	}
	os_mutex_lock(&sess->rig_canvas.lock);
	sess->rig_canvas.follow_valid = fp->valid;
	sess->rig_canvas.follow_scaled = fp->valid ? fp->scaled : (struct xrt_pose)XRT_POSE_IDENTITY;
	os_mutex_unlock(&sess->rig_canvas.lock);
	fp->pending = false;
}

/*!
 * XR_DXR_view_rig spec 4 (#2189): publish the canvas + physical display plane a
 * view locate just resolved, for rig-scoped hand joints (sess->rig_canvas).
 */
static void
session_record_rig_canvas(struct oxr_session *sess,
                          XrTime display_time,
                          const struct m_view_rig_canvas *canvas,
                          const struct xrt_pose *plane_origin,
                          const struct m_view_rig *rig_origin,
                          const struct m_view_rig *glass_rig,
                          struct oxr_rig_follow_pub *follow)
{
	if (canvas == NULL || !canvas->valid) {
		return;
	}

	/*
	 * The display plane the session sees once it declares a rig: where the
	 * rig puts the physical plane's origin (display point 0), unscaled. A
	 * RIG_LOCAL pose L is then located at rig_plane o L (oxr_space.c,
	 * rig_local_plane_correction) — the views' frame, so an unscaled rig's
	 * hands and controllers coincide with its views in base space, and equal
	 * the spec-4 rig-frame joints for that rig. The mapping is the shared
	 * point core (m_view_rig_map_relation), the one the joints use, so the
	 * canvas centre / orientation and a camera rig's glass (its convergence
	 * plane, XR_DXR_view_rig spec 5) come out exactly as for a joint. Bridge relays keep the physical plane:
	 * their descriptors are inert.
	 */
	bool rig_plane_valid = false;
	struct xrt_pose rig_plane = XRT_POSE_IDENTITY;
	// RIG_LOCAL_PHYSICAL (ADR-034 Amendment 8): where the rig the VIEWS were
	// computed with puts the GLASS, for every session class but the bridge
	// relay. That is the chained rig when there is one, and otherwise the rig
	// the runtime synthesises from its fly-camera state for an unchained
	// runtime-window session (#595): in that session's default CAMERA mode the
	// head device pose is the camera, not the glass, and the glass is the
	// convergence plane in front of it — a pen at rig(t) o L would sit in the
	// eye plane, 1 / convergence in front of the panel it is drawn on.
	const struct m_view_rig *glass = glass_rig != NULL ? glass_rig : rig_origin;
	bool phys_plane_valid = false;
	struct xrt_pose phys_plane = XRT_POSE_IDENTITY;
	struct xrt_pose phys_scale_origin = XRT_POSE_IDENTITY;
	float phys_scale = 1.0f;
	if (glass != NULL && glass->kind != M_VIEW_RIG_NONE && !sess->is_bridge_relay) {
		m_view_rig_physical_plane(canvas, glass, plane_origin, &phys_plane, &phys_scale_origin, &phys_scale);
		phys_plane_valid = true;
	}
	if (rig_origin != NULL && rig_origin->kind != M_VIEW_RIG_NONE && !sess->is_bridge_relay) {
		if (sess->has_external_window) {
			// RIG_LOCAL is canvas-relative (ADR-034 Amendment 7): a session
			// that owns its canvas places L on the CANVAS centre through
			// the rig — the point a full-display canvas has at display 0.
			m_view_rig_canvas_plane(canvas, rig_origin, plane_origin, &rig_plane);
		} else {
			struct xrt_space_relation at_plane = XRT_SPACE_RELATION_ZERO;
			at_plane.pose = *plane_origin;
			struct xrt_space_relation mapped;
			m_view_rig_map_relation(canvas, rig_origin, plane_origin, &at_plane, 0.0f, &mapped, NULL);
			rig_plane = mapped.pose;
		}
		rig_plane_valid = true;
	}

	os_mutex_lock(&sess->rig_canvas.lock);
	sess->rig_canvas.valid = true;
	sess->rig_canvas.display_time = display_time;
	sess->rig_canvas.canvas = *canvas;
	sess->rig_canvas.plane_origin = *plane_origin;
	sess->rig_canvas.rig_plane_valid = rig_plane_valid;
	sess->rig_canvas.rig_plane_origin = rig_plane;
	sess->rig_canvas.phys_plane_valid = phys_plane_valid;
	sess->rig_canvas.phys_plane_origin = phys_plane;
	sess->rig_canvas.phys_scale_origin = phys_scale_origin;
	sess->rig_canvas.phys_scale = phys_scale;
	// Spec 6: the follow this same locate composed, in the same critical
	// section (NULL = this record does not carry it; the follow stands).
	if (follow != NULL && follow->pending) {
		sess->rig_canvas.follow_valid = follow->valid;
		sess->rig_canvas.follow_scaled = follow->valid ? follow->scaled : (struct xrt_pose)XRT_POSE_IDENTITY;
		follow->pending = false;
	}
	os_mutex_unlock(&sess->rig_canvas.lock);
}

/*!
 * The physical display height, in the orientation of a canvas the SERVICE
 * resolved (@p canvas_w_m x @p canvas_h_m) — the RIG_LOCAL scale reference
 * (ADR-034 Amendment 7) for a canvas whose wire record carries no display
 * size. A canvas that is the display transposed (the #499 portrait swap)
 * takes the display's width. 0 = unknown (scale 1).
 */
static float
rig_canvas_display_height_m(struct oxr_session *sess, float canvas_w_m, float canvas_h_m)
{
	float w = 0.0f, h = 0.0f;
	if (!oxr_session_get_display_dimensions(sess, &w, &h) || !(w > 0.0f) || !(h > 0.0f)) {
		return 0.0f;
	}
	const bool transposed =
	    fabsf(canvas_w_m - h) <= 1e-4f * h && fabsf(canvas_h_m - w) <= 1e-4f * w && fabsf(w - h) > 1e-4f * h;
	return transposed ? w : h;
}

//! A view locate that chains no rig: RIG_LOCAL goes back to the physical plane.
static void
session_clear_rig_plane(struct oxr_session *sess)
{
	os_mutex_lock(&sess->rig_canvas.lock);
	sess->rig_canvas.rig_plane_valid = false;
	sess->rig_canvas.phys_plane_valid = false;
	os_mutex_unlock(&sess->rig_canvas.lock);
}

//! The view locate's rig, in the tracking-origin space, as the point core takes it.
static void
session_view_rig_to_m(const struct oxr_view_rig_state *vr,
                      enum m_view_rig_kind kind,
                      const struct xrt_pose *pose_origin,
                      struct m_view_rig *out)
{
	memset(out, 0, sizeof(*out));
	out->kind = kind;
	out->pose = *pose_origin;
	out->virtual_display_height = vr->virtual_display_height;
	out->perspective_factor = vr->perspective_factor;
	out->m2v = vr->m2v;
	out->inv_convergence_distance = vr->inv_convergence_distance;
	out->half_tan_vfov = vr->half_tan_vfov;
}

/*!
 * The canvas a view locate resolves (#2189 refactor, no behaviour change): the
 * window / segment / zone metrics, the Kooima screen size (after the #499
 * portrait swap) and the canvas centre offset + orientation the eyes are
 * rebased by. Factored out of locate_views_one so the hand-joint locate
 * (XR_DXR_view_rig spec 4) resolves the SAME canvas the views use.
 */
struct oxr_locate_canvas
{
	struct m_view_rig_canvas canvas; //!< size, centre, orientation (nominal filled by the caller)
	struct xrt_window_metrics wm;
	bool have_wm;
};

static void
locate_resolve_canvas(struct oxr_session *sess,
                      const struct oxr_locate_segment *seg,
#ifdef OXR_HAVE_DXR_display_zones
                      const XrDisplayZoneDXR *zone,
#endif
                      bool should_log,
                      struct oxr_locate_canvas *out)
{
	float screen_width_m = 0.0f;
	float screen_height_m = 0.0f;
	float eye_offset_x = 0.0f; // window center offset from display center (meters)
	float eye_offset_y = 0.0f;
	float eye_offset_z = 0.0f;
	struct xrt_quat win_orient = {0, 0, 0, 1}; // identity
	bool win_has_orientation = false;
	bool window_canvas = false;

	struct xrt_window_metrics wm = {0};
	bool have_wm = false;
	if (seg != NULL) {
		// Multi-screen M3: the segment (or, stereo, the whole window
		// framed from the majority screen) instead of the session
		// DP's window metrics.
		wm = seg->wm;
		have_wm = wm.valid;
	} else {
		have_wm = oxr_session_get_window_metrics(sess, &wm);
	}

#ifdef OXR_HAVE_DXR_display_zones
	// Zone-scoped locate: rebase the window metrics to the
	// zone rect — the rect IS the canvas. Everything below
	// (Kooima meters, eye offsets, the raw channel) then
	// describes the zone with zero further changes.
	//
	// @todo P2: for _texture sessions get_window_metrics has
	// already applied the session output rect, so the zone
	// composes relative to that rect rather than the client
	// window; zones frames ignore the output rect at the
	// compositor in P2 (ADR-027 rule 2).
	if (zone != NULL && have_wm && wm.valid) {
		struct u_canvas_rect zone_canvas = {
		    .valid = true,
		    .x = zone->rect.offset.x,
		    .y = zone->rect.offset.y,
		    .w = (uint32_t)zone->rect.extent.width,
		    .h = (uint32_t)zone->rect.extent.height,
		};
		u_canvas_apply_to_metrics(&wm, &zone_canvas);
	}
#endif

	if (have_wm && wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f) {
		// Window-relative Kooima: use actual window dims as screen,
		// offset eyes to be relative to window center (not display center)
		screen_width_m = wm.window_width_m;
		screen_height_m = wm.window_height_m;
		window_canvas = true;
		eye_offset_x = wm.window_center_offset_x_m;
		eye_offset_y = wm.window_center_offset_y_m;
		eye_offset_z = wm.window_center_offset_z_m;
		// Non-identity only; a never-filled (zero) quaternion is the identity.
		win_has_orientation = u_canvas_window_orientation(&wm, &win_orient);

		if (should_log) {
			char seg_tag[40] = "";
			if (seg != NULL) {
				snprintf(seg_tag, sizeof(seg_tag), " [segment 0x%016llx]",
				         (unsigned long long)seg->screen_id);
			}
			U_LOG_I(
			    "Window-relative Kooima%s: screen=%.4fx%.4fm, "
			    "eye_offset=(%.4f,%.4f,%.4f)m, rotated=%d",
			    seg_tag, screen_width_m, screen_height_m, eye_offset_x, eye_offset_y, eye_offset_z,
			    win_has_orientation);
		}
	} else if (oxr_session_get_display_dimensions(sess, &screen_width_m, &screen_height_m) &&
	           screen_width_m > 0.0f && screen_height_m > 0.0f) {
		// Fallback: full display dimensions (fullscreen or no window metrics)
		// eye_offset stays (0,0) — identity behavior
	}

	// #499 portrait: a vendor DP can report a FIXED (landscape-major)
	// physical size while the live surface rotates (e.g. the Leia CNSDK
	// plug-in on the portrait-natural nubia). CNSDK weaves to the panel
	// in either orientation; the runtime only needs the Kooima FOV
	// aspect to match the held orientation. So if the live window px
	// orientation disagrees with the physical-dims orientation, swap the
	// meters. On Windows/macOS the window-metrics meters already track
	// orientation, so this is a no-op there.
	if (have_wm && wm.window_pixel_width > 0 && wm.window_pixel_height > 0 && screen_width_m > 0.0f &&
	    screen_height_m > 0.0f) {
		bool win_landscape = wm.window_pixel_width >= wm.window_pixel_height;
		bool dims_landscape = screen_width_m >= screen_height_m;
		if (win_landscape != dims_landscape) {
			float tmp = screen_width_m;
			screen_width_m = screen_height_m;
			screen_height_m = tmp;
		}
	}

	// The physical display the canvas sits on, in the canvas's orientation:
	// the RIG_LOCAL scale reference (canvas height / display height, ADR-034
	// Amendment 7). A full-display canvas IS the display (scale exactly 1);
	// a window canvas takes the metrics' display, swapped by the same #499
	// rule when its pixel orientation disagrees with its metres.
	float display_height_m = screen_height_m;
	if (window_canvas) {
		float dw = wm.display_width_m;
		float dh = wm.display_height_m;
		if (wm.display_pixel_width > 0 && wm.display_pixel_height > 0 && dw > 0.0f && dh > 0.0f &&
		    (wm.display_pixel_width >= wm.display_pixel_height) != (dw >= dh)) {
			const float tmp = dw;
			dw = dh;
			dh = tmp;
		}
		display_height_m = dh; // 0 (unknown) = scale 1
	}

	memset(out, 0, sizeof(*out));
	out->wm = wm;
	out->have_wm = have_wm;
	out->canvas.valid = screen_width_m > 0.0f && screen_height_m > 0.0f;
	out->canvas.width_m = screen_width_m;
	out->canvas.height_m = screen_height_m;
	out->canvas.center = (struct xrt_vec3){eye_offset_x, eye_offset_y, eye_offset_z};
	out->canvas.orientation = win_orient;
	out->canvas.has_orientation = win_has_orientation;
	out->canvas.display_height_m = display_height_m;
}

bool
oxr_session_get_rig_local_plane(struct oxr_session *sess, struct xrt_pose *out_plane, float *out_scale)
{
	*out_plane = (struct xrt_pose)XRT_POSE_IDENTITY;
	*out_scale = 1.0f;

	struct m_view_rig_canvas canvas;
	os_mutex_lock(&sess->rig_canvas.lock);
	const bool rig_plane = sess->rig_canvas.rig_plane_valid;
	if (rig_plane) {
		*out_plane = sess->rig_canvas.rig_plane_origin;
	}
	bool have_canvas = sess->rig_canvas.valid;
	if (have_canvas) {
		canvas = sess->rig_canvas.canvas;
	}
	os_mutex_unlock(&sess->rig_canvas.lock);

	// Only a session that owns its canvas maps RIG_LOCAL onto it (ADR-034
	// Amendment 7); a runtime-window session's canvas is the display it was
	// already on, and a bridge relay keeps the physical plane.
	if (!sess->has_external_window || sess->is_bridge_relay) {
		return rig_plane;
	}
	if (!have_canvas) {
		// Before the first view locate: the session's own canvas, through the
		// helper the views use (in-process only — service mode never derives
		// a window rect locally; it keeps the physical plane until a view
		// locate records the service's canvas).
		const bool service_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;
		if (service_mode) {
			return rig_plane;
		}
		struct oxr_locate_canvas lc;
		locate_resolve_canvas(sess, NULL,
#ifdef OXR_HAVE_DXR_display_zones
		                      NULL,
#endif
		                      false, &lc);
		canvas = lc.canvas;
		have_canvas = canvas.valid;
	}
	if (!have_canvas || !canvas.valid) {
		return rig_plane;
	}
	*out_scale = m_view_rig_canvas_scale(&canvas);
	if (!rig_plane) {
		// The physical plane is the identity at the head's tracking origin
		// for these sessions (xrLocateViews' default display plane).
		m_view_rig_canvas_pose(&canvas, out_plane);
	}
	return rig_plane;
}

bool
oxr_session_get_rig_local_physical_plane(struct oxr_session *sess,
                                         struct xrt_pose *out_plane,
                                         struct xrt_pose *out_scale_origin,
                                         float *out_scale)
{
	*out_plane = (struct xrt_pose)XRT_POSE_IDENTITY;
	*out_scale_origin = (struct xrt_pose)XRT_POSE_IDENTITY;
	*out_scale = 1.0f;

	os_mutex_lock(&sess->rig_canvas.lock);
	const bool valid = sess->rig_canvas.phys_plane_valid;
	if (valid) {
		*out_plane = sess->rig_canvas.phys_plane_origin;
		*out_scale_origin = sess->rig_canvas.phys_scale_origin;
		*out_scale = sess->rig_canvas.phys_scale;
	}
	os_mutex_unlock(&sess->rig_canvas.lock);

	// A ratio within 1e-4 of 1 is exactly 1 (as for the canvas scale).
	if (fabsf(*out_scale - 1.0f) <= 1e-4f) {
		*out_scale = 1.0f;
	}
	return valid;
}

/*!
 * XR_DXR_display_info v25: does this locate chain XrViewLocateFixedViewerDXR
 * with fixedViewer set? Such a locate is framed for the nominal viewer and
 * asks nothing that tracks a viewer — neither the DP's eyes nor a
 * viewer-tracking provider (whose start is the demand this hint exists to
 * withhold: a provider opens its camera on the first request, target_viewer_
 * tracking.c vt_get_eyes_at). Runtime gate: an instance that did not enable
 * the extension keeps today's behaviour whatever it chains.
 */
static bool
locate_wants_fixed_viewer(struct oxr_session *sess, const XrViewLocateInfo *info)
{
#ifdef OXR_HAVE_DXR_display_info
	if (!sess->sys->inst->extensions.DXR_display_info) {
		return false;
	}
	const XrViewLocateFixedViewerDXR *fv =
	    OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_VIEW_LOCATE_FIXED_VIEWER_DXR, XrViewLocateFixedViewerDXR);
	return fv != NULL && fv->fixedViewer != XR_FALSE;
#else
	(void)sess;
	(void)info;
	return false;
#endif
}

//! An out-of-process session: its compositor is the IPC client compositor.
static bool
oxr_session_is_ipc_client(const struct oxr_session *sess)
{
	if (sess == NULL || sess->xcn == NULL || sess->sys == NULL || sess->sys->xsysc == NULL ||
	    !sess->sys->xsysc->info.is_service_mode) {
		return false;
	}
	return !(sess->is_d3d11_native_compositor || sess->is_d3d12_native_compositor ||
	         sess->is_metal_native_compositor || sess->is_gl_native_compositor || sess->is_vk_native_compositor);
}

/*!
 * XR_DXR_display_info v25 over IPC: the SERVICE computes this client's views
 * and hosts the viewer-tracking provider, so it has to know. The flag rides
 * one call per change (not per locate) and the service applies it to every
 * view, eye and segment query this client makes until the next change — the
 * app's own calls are serialised on its connection, so that is exactly the
 * locate it was set for. Same gate as the #441 IPC tracking-state fetch below.
 */
static void
locate_sync_fixed_viewer_ipc(struct oxr_session *sess, bool fixed)
{
	const uint8_t want = fixed ? 2 : 1;
	if (sess->ipc_fixed_viewer_sent == want) {
		return;
	}
	struct xrt_system_compositor *xsysc = sess->sys->xsysc;
	if (xsysc == NULL || !xsysc->info.is_service_mode || xsysc->xmcc != NULL || sess->is_d3d11_native_compositor ||
	    sess->is_d3d12_native_compositor || sess->is_gl_native_compositor || sess->is_vk_native_compositor ||
	    sess->is_metal_native_compositor) {
		return;
	}
	const bool ok = sess->xcn != NULL ? comp_ipc_client_compositor_set_fixed_viewer(&sess->xcn->base, fixed)
	                                  : comp_ipc_client_system_compositor_set_fixed_viewer(xsysc, fixed);
	if (ok) {
		sess->ipc_fixed_viewer_sent = want;
	}
}

static XrResult
locate_views_one(struct oxr_logger *log,
                 struct oxr_session *sess,
                 const XrViewLocateInfo *viewLocateInfo,
                 uint32_t weave_window_id,
                 XrViewState *viewState,
                 uint32_t viewCapacityInput,
                 uint32_t *viewCountOutput,
                 XrView *views,
                 const struct oxr_locate_segment *seg)
{
	struct oxr_sink_logger slog = {0};
	bool print = sess->sys->inst->debug_views;
	struct xrt_device *xdev = GET_XDEV_BY_ROLE(sess->sys, head);
	struct oxr_space *baseSpc = XRT_CAST_OXR_HANDLE_TO_PTR(struct oxr_space *, viewLocateInfo->space);
	// XR_DXR_display_info v25: framed for the nominal viewer, no viewer asked for.
	const bool fixed_viewer = locate_wants_fixed_viewer(sess, viewLocateInfo);
	/*
	 * #1486: TWO counts, and the distinction is the whole point.
	 *
	 * `view_count` is the DEVICE max across rendering modes. It sizes every
	 * XRT_MAX_VIEWS array below and is what the device-facing calls
	 * (xrt_device_get_view_poses, the IPC rig reply) are asked for, because
	 * those compute in device space.
	 *
	 * `reported_view_count` is what the APP's view configuration says it gets:
	 * 1 under PRIMARY_MONO, exactly 2 under PRIMARY_STEREO, the device max
	 * under PRIMARY_MULTIVIEW_DXR. It is the two-call count, the
	 * SIZE_INSUFFICIENT bound, and the bound of every loop that writes into
	 * views[] - the app's array is only that long.
	 */
	uint32_t view_count = xdev->hmd->view_count;
	uint32_t reported_view_count = sess->view_config_view_count;
	// Multi-screen M3: PRIMARY_MULTIVIEW_DXR legitimately reports MORE views
	// than the device has — one set per window segment
	// (oxr_segment_views_multiview_count). Every other type is bounded by the
	// device.
	uint32_t reported_cap = view_count;
#ifdef OXR_HAVE_DXR_display_info
	if (sess->view_config_type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR) {
		reported_cap = oxr_segment_views_multiview_count(view_count, sess->sys->multiview_set_capacity);
	}
#endif
	if (reported_view_count == 0) {
		// Defensive: a session begun before the field was seeded.
		reported_view_count = view_count;
	} else if (reported_view_count > reported_cap) {
		// Defensive: a view config claiming more views than it may.
		reported_view_count = reported_cap;
	}
	if (seg != NULL && seg->view_count != 0 && seg->view_count <= view_count) {
		// One segment's locate: exactly that segment's view set.
		reported_view_count = seg->view_count;
	}
	// The views the device math below fills: never more than the device has.
	// Views past it are the multiview tail and are aliased further down.
	const uint32_t located_view_count = reported_view_count < view_count ? reported_view_count : view_count;

	// Active rendering mode's view count — controls mono vs 3D eye assignment.
	// view_count is the max across all modes, but active_view_count reflects
	// the current mode (e.g., 1 for 2D, 2 for stereo).
	uint32_t active_mode_idx = xdev->hmd->active_rendering_mode_index;
	uint32_t active_view_count = (active_mode_idx < xdev->rendering_mode_count)
	    ? xdev->rendering_modes[active_mode_idx].view_count
	    : view_count;
	// ADR-047 Amendment 10: the slot's view count on the window's screen.
	if (sess->eff_table.valid && active_mode_idx < 2 && sess->eff_table.slot[active_mode_idx].view_count > 0) {
		active_view_count = sess->eff_table.slot[active_mode_idx].view_count;
	}
#ifdef OXR_HAVE_DXR_weave
	// XR_DXR_weave v27: a window's views are the 3D mode's, whatever is active.
	if (weave_window_id != 0) {
		active_view_count = oxr_weave_window_view_count(sess, active_view_count);
	}
#endif

#ifdef OXR_HAVE_DXR_display_info
	// Auto-2D is presentation-only: the vk_native hold never touches the
	// rendering mode, but if anything moved the device to a narrower mode
	// while the hold is on, the app keeps the view count it was rendering at
	// ENTER — a 1-view count here would collapse every view to the centre eye
	// (below) and lock the hold in.
	if (sess->mono_auto_2d.active && sess->mono_auto_2d_view_count > active_view_count) {
		static bool warned_view_count = false;
		if (!warned_view_count) {
			warned_view_count = true;
			U_LOG_W(
			    "auto-2D: the active rendering mode reports %u view(s) while the auto-2D hold is on - "
			    "xrLocateViews keeps the %u-view set the session rendered at ENTER. Logged once.",
			    (unsigned)active_view_count, (unsigned)sess->mono_auto_2d_view_count);
		}
		active_view_count = sess->mono_auto_2d_view_count;
	}
#endif

	// #1486: the eye-padding and fov save/restore loops below are bounded by
	// active_view_count, and some of them land in the app's views[]. A mode
	// wider than the app's view configuration (a 4-view Quad mode under
	// PRIMARY_STEREO) must never push them past what the app allocated.
	if (active_view_count > reported_view_count) {
		active_view_count = reported_view_count;
	}

	// Start two call handling.
	if (viewCountOutput != NULL) {
		*viewCountOutput = reported_view_count;
	}
	if (viewCapacityInput == 0) {
		return oxr_session_success_result(sess);
	}
	if (viewCapacityInput < reported_view_count) {
		return oxr_error(log, XR_ERROR_SIZE_INSUFFICIENT, "(viewCapacityInput == %u) need %u",
		                 viewCapacityInput, reported_view_count);
	}
	// End two call handling.

	if (print) {
		oxr_slog(&slog, "\n\tviewLocateInfo->displayTime: %" PRIu64, viewLocateInfo->displayTime);
		oxr_pp_space_indented(&slog, baseSpc, "viewLocateInfo->baseSpace");
	}

	/*
	 * Get head relation, fovs and view poses.
	 */

	// To be passed down to the devices, some can override this.
	// Start with static IPD-based calculation.
	struct xrt_vec3 default_eye_relation = {
	    sess->ipd_meters,
	    0.0f,
	    0.0f,
	};

	const uint64_t xdisplay_time =
	    time_state_ts_to_monotonic_ns(sess->sys->inst->timekeeping, viewLocateInfo->displayTime);

	// The head pose as in the xdev's space, aka XRT_INPUT_GENERIC_HEAD_POSE.
	struct xrt_space_relation T_xdev_head = XRT_SPACE_RELATION_ZERO;
	struct xrt_fov fovs[XRT_MAX_VIEWS] = {0};
	struct xrt_pose poses[XRT_MAX_VIEWS] = {0};

	// Eye pair and tracking state (vendor-neutral types)
	struct xrt_eye_positions eye_pos = {0};
	bool have_kooima_fov = false;

	// Throttled logging for display/Kooima diagnostics
	static int log_counter = 0;
	// Log every ~2 seconds at 60fps. Multi-screen M3: one locate runs once
	// per segment (the majority last), so only the majority call advances
	// the counter and every segment logs on the SAME locate.
	bool should_log;
	if (seg != NULL && !seg->side_effects) {
		should_log = ((log_counter + 1) % 120) == 1;
	} else {
		should_log = (++log_counter % 120) == 1;
	}

	// The display-plane / camera pose the view math composes the eyes on, in
	// the head device's TRACKING-ORIGIN space. Declared here so it is
	// reachable in the view loop below. The default is the origin itself - the
	// physical display plane - which is what an external-window session keeps
	// (its head device never moves the plane); runtime-window sessions
	// overwrite it with the head device pose, a chained rig with its pose.
	// (#1370: no standing-height placeholder any more - the ONE standing-
	// height constant is the qwerty rig seed, and LOCAL absorbs it.)
	struct xrt_vec3 world_head_pos = {0.0f, 0.0f, 0.0f};
	struct xrt_quat world_head_ori = XRT_QUAT_IDENTITY;

	// View override: when set, view poses come from view_eye_world[] -
	// tracking-origin-space eyes, converted to the base space on the way out
	// (#1370)... except when raw_eye_override is ALSO set: then they are the
	// display-plane-relative RAW eyes of an external-window / bridge-relay
	// session, passed through verbatim by contract (ADR-024, INV-6.1).
	bool have_eye_override = false;
	bool raw_eye_override = false;
	struct xrt_vec3 view_eye_world[XRT_MAX_VIEWS] = {{0}};
#ifdef XRT_BUILD_DRIVER_QWERTY
	struct qwerty_view_state view_state = {0};
	bool have_view_state = qwerty_get_view_state(
	    sess->sys->xsysd->xdevs, sess->sys->xsysd->xdev_count, &view_state);
	if (should_log) {
		U_LOG_I("VIEW STATE: have=%d cam=%d ipd=%.3f conv=%.2f vH=%.2f persp=%.2f m2v=%.2f",
		        have_view_state, view_state.camera_mode, view_state.ipd_factor,
		        view_state.inv_convergence_distance, view_state.virtual_display_height,
		        view_state.perspective_factor, view_state.m2v);
	}
#else
	struct { bool camera_mode; float ipd_factor, parallax_factor, inv_convergence_distance,
	         half_tan_vfov, m2v, virtual_display_height, perspective_factor,
	         nominal_viewer_z, screen_height_m; } view_state = {0};
	bool have_view_state = false;
#endif

	// XR_DXR_view_rig (#396 W7): parse a chained rig descriptor (per-locate)
	// and locate the optional raw-result output struct. A chained rig drives
	// the view math below in place of the qwerty debug state and lifts the
	// external-window display-centric forcing — the explicit descriptor is
	// the knowledge that guard substituted for. Locates that chain nothing
	// keep today's behavior exactly.
	bool rig_camera = false;
	bool rig_display = false;
#ifdef OXR_HAVE_DXR_view_rig
	XrViewDisplayRawDXR *view_raw = NULL;
	if (sess->sys->inst->extensions.DXR_view_rig) {
		enum oxr_view_rig_type rig_type = view_rig_update_from_chain(sess, viewLocateInfo);
		rig_camera = rig_type == OXR_VIEW_RIG_CAMERA;
		rig_display = rig_type == OXR_VIEW_RIG_DISPLAY;
		if (rig_type == OXR_VIEW_RIG_NONE) {
			session_clear_rig_plane(sess);
		}

		view_raw = OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_VIEW_DISPLAY_RAW_DXR, XrViewDisplayRawDXR);
		if (view_raw != NULL) {
			// Defaults for frames with no eye/window data (e.g. IPC
			// proxies, pre-tracking frames); overwritten below when
			// the Kooima input set is resolved. Don't touch ->next.
			U_ZERO_ARRAY(view_raw->rawEyes);
			view_raw->eyeCountOutput = 0;
			view_raw->displayPlanePose = (XrPosef){{0, 0, 0, 1}, {0, 0, 0}};
			view_raw->canvasRectPx = (XrRect2Di){{0, 0}, {0, 0}};
			view_raw->canvasSizeMeters = (XrExtent2Df){0, 0};
			view_raw->sampleTimeNs = 0;
			view_raw->isTracking = XR_FALSE;
		}
	}
#endif

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget: the advisory rear budget, chained beside the raw
	// block on the SAME XrViewState. Filled unconditionally when chained -
	// there is no "not filled yet" value an app would have to handle, only the
	// conservative default: a transparent session clips at the ZDP (today's
	// behaviour) and everything else is unrestricted.
	XrRearDepthBudgetDXR *rear_budget = NULL;
	if (sess->sys->inst->extensions.DXR_depth_budget) {
		rear_budget = OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_REAR_DEPTH_BUDGET_DXR, XrRearDepthBudgetDXR);
		if (rear_budget != NULL) {
			oxr_session_fill_rear_depth_budget(sess, rear_budget);
		}
	}
#endif

	// #595: route the legacy qwerty debug state through the SAME view_rig
	// structures the extension apps use, so in-process / IPC / qwerty-toggle
	// all share one Kooima-input resolution and input drift (nominal / H /
	// tunables) is structurally impossible. When nothing is chained, synthesize
	// an oxr_view_rig_state from the qwerty view_state; the compute branch below
	// reads its tunables via active_rig. A chained descriptor always wins. The
	// external-window gate is preserved: a legacy app that owns its own window
	// keeps falling through to the identity-m2v display fallback (the runtime
	// doesn't own that head).
	//
	// IMPORTANT: the qwerty path is NOT a chained descriptor — it deliberately
	// does NOT set rig_camera / rig_display. Those flags mean "an extension rig
	// is chained" and drive extension-only machinery the qwerty path must keep
	// out of: the rig_active world_head pose override (which reads
	// sess->view_rig.pose, NOT this local synthesis — setting rig_active here
	// fed it a zero-orientation quat → xrLocateViews/xrEndFrame POSE_INVALID →
	// frames rejected, white window) and the XR_DXR_view_rig IPC route. The
	// qwerty path keeps the qwerty device pose for world_head exactly as before;
	// only the Kooima tunables are unified. The separate qwerty_camera /
	// qwerty_display selectors gate the compute branch.
	struct oxr_view_rig_state qwerty_rig = {0};
	const struct oxr_view_rig_state *active_rig = NULL;
	bool qwerty_camera = false;
	bool qwerty_display = false;
	if (rig_camera || rig_display) {
		active_rig = &sess->view_rig;
	} else if (have_view_state && !sess->has_external_window && !sess->hosted_raw_views) {
		qwerty_rig = (struct oxr_view_rig_state){
		    .type = view_state.camera_mode ? OXR_VIEW_RIG_CAMERA : OXR_VIEW_RIG_DISPLAY,
		    .ipd_factor = view_state.ipd_factor,
		    .parallax_factor = view_state.parallax_factor,
		    .inv_convergence_distance = view_state.inv_convergence_distance,
		    .half_tan_vfov = view_state.half_tan_vfov,
		    .m2v = view_state.m2v,
		    .virtual_display_height = view_state.virtual_display_height,
		    .perspective_factor = view_state.perspective_factor,
		    // pose unused — qwerty keeps the device pose for world_head below
		};
		active_rig = &qwerty_rig;
		qwerty_camera = view_state.camera_mode;
		qwerty_display = !view_state.camera_mode;
	}

	// XR_DXR_display_zones (ADR-027): a zone-scoped locate chains an
	// XrDisplayZoneDXR on XrViewLocateInfo — the zone rect IS the canvas
	// for this locate's Kooima framing (applied to the window metrics
	// below; the view_rig raw channel then reports the zone rect for
	// free). A locate that chains nothing keeps today's behavior exactly.
#ifdef OXR_HAVE_DXR_display_zones
	const XrDisplayZoneDXR *zone = NULL;
	if (sess->sys->inst->extensions.DXR_display_zones) {
		zone = OXR_GET_INPUT_FROM_CHAIN(viewLocateInfo, XR_TYPE_DISPLAY_ZONE_DXR, XrDisplayZoneDXR);
		if (zone != NULL && (zone->rect.extent.width <= 0 || zone->rect.extent.height <= 0)) {
			// Clamp-don't-reject (view_rig policy): treat as absent.
			if (!sess->display_zones.warned_bad_locate_rect) {
				sess->display_zones.warned_bad_locate_rect = true;
				U_LOG_W("Zone-scoped locate: zone %u has non-positive rect extent %dx%d — "
				        "ignoring the zone chain (one-time warning)",
				        zone->zoneId, zone->rect.extent.width, zone->rect.extent.height);
			}
			zone = NULL;
		}
		if (zone != NULL) {
			// Record for VALIDATE_BIT locate<->submit cross-checks
			// (approximate ring bookkeeping; one-shot WARNs only).
			uint32_t zi = 0;
			for (; zi < sess->display_zones.located_count; zi++) {
				if (sess->display_zones.located[zi].id == zone->zoneId) {
					break;
				}
			}
			if (zi == sess->display_zones.located_count) {
				if (sess->display_zones.located_count < OXR_DISPLAY_ZONES_MAX_ZONES_3D) {
					sess->display_zones.located_count++;
				} else {
					zi = sess->display_zones.located_next_slot++ %
					     OXR_DISPLAY_ZONES_MAX_ZONES_3D;
				}
			}
			sess->display_zones.located[zi].id = zone->zoneId;
			sess->display_zones.located[zi].rect = zone->rect;
		}
	}
#endif
	const bool rig_active = rig_camera || rig_display;

	// Query eye tracking (vendor-neutral — returns false if no backend available).
	// Safe to call unconditionally: oxr_session_get_predicted_eye_positions()
	// checks xmcc != NULL before casting to multi_compositor, so IPC proxies
	// are handled safely (returns false). In IPC mode, the server handles
	// eye tracking via ipc_try_get_sr_view_poses.
	bool got_eye_positions = false;
	if (seg != NULL) {
		eye_pos = seg->eyes;
		got_eye_positions = seg->have_eyes;
		if (should_log) {
			if (seg->have_eyes && seg->eyes.count >= 2) {
				U_LOG_I(
				    "Segment 0x%016llx eyes from its DP (%u, tracking=%d): [0]=(%.4f,%.4f,%.4f) "
				    "[1]=(%.4f,%.4f,%.4f) (reference frame)",
				    (unsigned long long)seg->screen_id, seg->eyes.count, (int)seg->eyes.is_tracking,
				    seg->eyes.eyes[0].x, seg->eyes.eyes[0].y, seg->eyes.eyes[0].z, seg->eyes.eyes[1].x,
				    seg->eyes.eyes[1].y, seg->eyes.eyes[1].z);
			} else {
				U_LOG_I(
				    "Segment 0x%016llx eyes: its screen's nominal viewer (no DP eye set covering "
				    "its views)",
				    (unsigned long long)seg->screen_id);
			}
		}
	} else if (fixed_viewer) {
		// XR_DXR_display_info v25: the app said its content does not depend
		// on the viewer. Neither the DP's eyes (a tracking display keeps them
		// for its weave, ADR-033) nor a viewer-tracking provider (whose first
		// request would start it — the camera this hint keeps closed): the
		// nominal viewer below fills the views.
		got_eye_positions = false;
		static bool logged_fixed = false;
		if (!logged_fixed) {
			logged_fixed = true;
			U_LOG_W(
			    "xrLocateViews: XrViewLocateFixedViewerDXR - views for the nominal viewer, no "
			    "viewer-tracking demand (XR_DXR_display_info v25). Logged once.");
		}
	} else {
		// N6 Part 1 (#2144): the eyes at the frame's displayTime, not "latest".
		got_eye_positions = oxr_session_get_predicted_eye_positions(sess, (int64_t)xdisplay_time, &eye_pos);

		// N6 Part 2: the trunk's viewer arbitration. Only when it chose a
		// viewer-tracking provider for this screen (the display does not
		// track and declared EXTERNAL_OK) — a tracking display's eyes are
		// never replaced. No sample yet → the DP's (nominal) answer stands.
		// The primary screen: the session DP's panel. (An IPC client has no
		// arbitration here — vt NULL — the service spliced its views.)
		struct xrt_viewer_tracking *vt = sess->sys->xsysd != NULL ? sess->sys->xsysd->viewer_tracking : NULL;
		// ADR-066 Part B: the 2D / 3D slot decides for a screen set to "3d".
		const enum xrt_viewer_mode vmode = sess->hardware_display_3d ? XRT_VIEWER_MODE_3D : XRT_VIEWER_MODE_2D;
		if (xrt_viewer_tracking_override_eyes_mode(vt, XRT_VIEWER_SCREEN_PRIMARY, vmode, (int64_t)xdisplay_time,
		                                           &eye_pos, got_eye_positions)) {
			got_eye_positions = true;
			static bool logged_provider = false;
			if (!logged_provider) {
				logged_provider = true;
				U_LOG_W(
				    "N6: xrLocateViews eyes from the viewer-tracking provider: tracking=%d "
				    "count=%u "
				    "L=(%.3f,%.3f,%.3f) R=(%.3f,%.3f,%.3f)",
				    (int)eye_pos.is_tracking, (unsigned)eye_pos.count, eye_pos.eyes[0].x,
				    eye_pos.eyes[0].y, eye_pos.eyes[0].z, eye_pos.eyes[1].x, eye_pos.eyes[1].y,
				    eye_pos.eyes[1].z);
			}
		}
		static bool logged_target = false;
		if (!logged_target && got_eye_positions) {
			logged_target = true;
			U_LOG_W("N6: xrLocateViews eyes at displayTime (now %+.1f ms): valid=%d tracking=%d count=%u",
			        (double)((int64_t)xdisplay_time - (int64_t)os_monotonic_get_ns()) / 1e6,
			        (int)eye_pos.valid, (int)eye_pos.is_tracking, (unsigned)eye_pos.count);
		}

		// ADR-047 Amendment 8 (#2305): with the home panel unplugged, the
		// session DP can be the DP of the screen the window was handed to
		// when the bounded wait ended. Its eyes count only as that screen's
		// segment's did: a set short of the mode's views (a sim_display DP in
		// another vendor's session reports one eye) gives way to the nominal
		// viewer below, so the view does not change at the bound. Keyed on
		// the compositor's slot, which still holds that DP for a few ms after
		// the screen list names the home again. Only a set the rule would
		// refuse asks the compositor (a covering set counts either way).
		if (got_eye_positions &&
		    !oxr_segment_views_session_eyes_usable(true, got_eye_positions, eye_pos.valid, eye_pos.count,
		                                           active_view_count) &&
		    oxr_segment_views_session_dp_away(sess->display_home_away,
		                                      oxr_session_slot_holds_other_screen(sess))) {
			got_eye_positions = false;
			static bool logged_away_eyes = false;
			static bool logged_slot_eyes = false;
			if (sess->display_home_away && !logged_away_eyes) {
				logged_away_eyes = true;
				U_LOG_W(
				    "locate: the home panel is unplugged and the session DP reports %u eye(s) for "
				    "a %u-view mode — the nominal viewer fills the views, as for that screen's "
				    "segment (ADR-047 Amendment 8, #2305). Logged once.",
				    (unsigned)eye_pos.count, (unsigned)active_view_count);
			} else if (!sess->display_home_away && !logged_slot_eyes) {
				logged_slot_eyes = true;
				U_LOG_W(
				    "locate: the home panel is listed again, but the session DP is still another "
				    "screen's until the compositor's next update and reports %u eye(s) for a %u-view "
				    "mode — the nominal viewer fills the views, as for that screen's segment "
				    "(ADR-047 Amendment 8, #2305). Logged once.",
				    (unsigned)eye_pos.count, (unsigned)active_view_count);
			}
		}
	}
	// #2619: whichever source filled it (a segment's table, the DP, a
	// viewer-tracking provider), the count indexes XRT_MAX_VIEWS arrays below.
	oxr_session_clamp_eye_count(&eye_pos);

	// One-shot diagnostic: log stereo gate values for first frames
	{
		static int view_3d_gate_log = 0;
		if (view_3d_gate_log < 3) {
			U_LOG_W("3D-GATE[%d]: got_eyes=%d valid=%d count=%d "
			        "have_view_state=%d is_gl=%d has_ext_win=%d "
			        "eye0=(%.4f,%.4f,%.4f) eye1=(%.4f,%.4f,%.4f)",
			        view_3d_gate_log, got_eye_positions, eye_pos.valid, eye_pos.count,
			        have_view_state, sess->is_gl_native_compositor,
			        sess->has_external_window,
			        eye_pos.eyes[0].x, eye_pos.eyes[0].y, eye_pos.eyes[0].z,
			        eye_pos.eyes[1].x, eye_pos.eyes[1].y, eye_pos.eyes[1].z);
			view_3d_gate_log++;
		}
	}

	if (should_log) {
		U_LOG_I("Eye tracking: got_positions=%d, valid=%d, is_d3d11=%d, is_d3d12=%d, is_metal=%d",
		        got_eye_positions, eye_pos.valid, sess->is_d3d11_native_compositor,
		        sess->is_d3d12_native_compositor, sess->is_metal_native_compositor);
		if (got_eye_positions) {
			U_LOG_I("  left=(%.3f,%.3f,%.3f) right=(%.3f,%.3f,%.3f)",
			        eye_pos.eyes[0].x, eye_pos.eyes[0].y, eye_pos.eyes[0].z,
			        eye_pos.eyes[1].x, eye_pos.eyes[1].y, eye_pos.eyes[1].z);
		}
	}

	/*
	 * #1370: the requested base space, resolved ONCE and used on both legs.
	 *
	 * T_base_xdev is the head device's tracking-origin space located in
	 * XrViewLocateInfo::space (see locate_views_pose_base_to_origin above).
	 * It is also the T_base_xdev the standard T_base_head chain below has
	 * always composed - resolved here, before the rig pose is consumed,
	 * because the IN leg needs it first. One IPC round trip either way.
	 */
	struct xrt_space_relation T_base_xdev = XRT_SPACE_RELATION_ZERO;
	XrResult ret = oxr_space_locate_device( //
	    log,                                //
	    xdev,                               //
	    baseSpc,                            //
	    viewLocateInfo->displayTime,        //
	    &T_base_xdev);                      //
	if (ret != XR_SUCCESS || T_base_xdev.relation_flags == 0) {
		// In IPC mode, the device tracking proxy may return zero flags on
		// early frames before the server's tracking is ready. For handle apps
		// with external windows (has_ext_win) and bridge-relay sessions, use
		// identity pose so the app can still render - it does its own Kooima
		// projection via its HWND / forwards raw display-local eyes to a
		// browser app.
		if (T_base_xdev.relation_flags == 0 && oxr_session_views_display_relative(sess)) {
			T_base_xdev.pose = (struct xrt_pose)XRT_POSE_IDENTITY;
			T_base_xdev.relation_flags = (enum xrt_space_relation_flags)(
			    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
			    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT);
			U_LOG_W("xrLocateViews: device relation_flags=0, using identity for ext_win/bridge app");
		} else {
			if (print) {
				oxr_slog(&slog, "\n\tReturning invalid poses");
				oxr_log_slog(log, &slog);
			} else {
				oxr_slog_cancel(&slog);
			}
			// Never hand back XR_SUCCESS with views[] unwritten (a latent
			// route to app-side zero quats). Report "no valid pose" per the
			// spec: identity poses, viewStateFlags = 0.
			if (ret == XR_SUCCESS) {
				viewState->viewStateFlags = 0;
				for (uint32_t i = 0; i < viewCapacityInput && i < reported_view_count; i++) {
					views[i].pose = (XrPosef){{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
				}
			}
			return ret;
		}
	}

	// Get device pose for 3D world-space computation (qwerty = virtual display)
	// Bridge-relay sessions (headless, XR_DXR_display_info) forward raw
	// DP-tracked eye positions to a browser app; treat them like handle
	// apps (display-local views) and keep the display plane at the origin.
	if (!oxr_session_views_display_relative(sess)) {
		struct xrt_space_relation display_relation = XRT_SPACE_RELATION_ZERO;
		xrt_device_get_tracked_pose(xdev, XRT_INPUT_GENERIC_HEAD_POSE, xdisplay_time, &display_relation);
		world_head_pos = display_relation.pose.position;
		world_head_ori = display_relation.pose.orientation;

		if (should_log) {
			U_LOG_I("Display pose: pos=(%.3f,%.3f,%.3f) ori=(%.3f,%.3f,%.3f,%.3f)",
			        world_head_pos.x, world_head_pos.y, world_head_pos.z,
			        world_head_ori.x, world_head_ori.y, world_head_ori.z, world_head_ori.w);
		}
	}

	// XR_DXR_view_rig: the chained rig pose IS the display-plane / camera
	// pose - it replaces the qwerty device pose (runtime-window sessions)
	// and the identity default (external-window sessions). The app hands it
	// over in the LOCATE space (XR_DXR_view_rig.h); the math below runs in
	// the tracking-origin space - this is the IN leg of #1370.
	// #2189: the PHYSICAL display plane (tracking-origin space), before a rig
	// pose replaces it — what a rig-scoped hand joint is undone by.
	const struct xrt_pose phys_plane_origin = {world_head_ori, world_head_pos};
	// XR_DXR_view_rig spec 6: the follow this locate publishes for rig-frame
	// hand joints. EVERY locate owning the session-level side effects publishes
	// one - a locate without a descriptor (or without the bit) publishes "not
	// followed", so no earlier travel outlives the views it belonged to. It is
	// carried by this locate's canvas record (one critical section), else
	// published on its own after the service call below.
	struct oxr_rig_follow_pub follow_pub = {
	    .pending = seg == NULL || seg->side_effects,
	    .valid = false,
	    .scaled = XRT_POSE_IDENTITY,
	};
	const bool svc_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;
	// A whole-window rig locate of a service-mode session takes the rig call
	// below (rig_route_native): the SERVICE composes and its reply carries the
	// follow, with the service's canvas. The client-side canvas this locate
	// may record first must not publish a "not followed" in between.
	const bool follow_from_reply =
	    svc_mode && seg == NULL && rig_active && !sess->is_bridge_relay && sess->xcn != NULL;
	if (rig_active) {
		struct xrt_pose rig_origin = sess->view_rig.pose;
		locate_views_pose_base_to_origin(&T_base_xdev, &sess->view_rig.pose, &rig_origin);
#ifdef OXR_HAVE_DXR_view_rig
		// XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): follow navigation.
		// P' = P o S_k(L), L the travelled rig at displayTime. L on the
		// RIGHT acts in the descriptor's own frame, so composing after the
		// base->origin re-expression gives the same answer as before it.
		// In-process, L is this process's rig composer. A service-mode
		// whole-window locate is composed by the SERVICE (the composer lives
		// there; the flags ride ipc_view_rig_info below); a service-mode
		// SEGMENT locate is framed here from the segment's own eyes and
		// canvas (ADR-047 Amendment 3), so it composes here too, with the
		// service's L (session_seg_rig_travel). Bridge relays keep their
		// descriptors inert. One view locate per segment on a split window:
		// each composes with its own canvas's k - the window's m2v, the one
		// its views use (seg->vdh_scale), so the travel meets at the seams.
		const bool follow_here =
		    (sess->view_rig.follow_flags & (uint64_t)XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR) != 0 &&
		    !sess->is_bridge_relay && (!svc_mode || seg != NULL);
		if (follow_here) {
			float canvas_h = 0.0f;
			if (rig_display) {
				struct oxr_locate_canvas flc;
				locate_resolve_canvas(sess, seg,
#ifdef OXR_HAVE_DXR_display_zones
				                      zone,
#endif
				                      false, &flc);
				canvas_h = flc.canvas.height_m;
			}
			const float vdh_scale = seg != NULL ? seg->vdh_scale : 0.0f;
			struct xrt_pose scaled;
			const bool followed = session_view_rig_follow(sess, &sess->view_rig, (int64_t)xdisplay_time,
			                                              vdh_scale, canvas_h, svc_mode, &scaled);
			if (followed) {
				struct xrt_pose composed;
				m_view_rig_follow_apply(&rig_origin, &scaled, &composed);
				rig_origin = composed;
			}
			follow_pub.valid = followed;
			follow_pub.scaled = scaled;
			if (followed && !sess->view_rig.follow_logged) {
				sess->view_rig.follow_logged = true;
				U_LOG_W(
				    "XR_DXR_view_rig: the %s rig follows navigation (spec 6) - first travel "
				    "pos=(%.3f,%.3f,%.3f) ori=(%.3f,%.3f,%.3f,%.3f), %s. Logged once per "
				    "session.",
				    rig_camera ? "camera" : "display", scaled.position.x, scaled.position.y,
				    scaled.position.z, scaled.orientation.x, scaled.orientation.y, scaled.orientation.z,
				    scaled.orientation.w,
				    svc_mode ? "segmented window, the service's travel" : "in-process");
			}
		}
#endif
		world_head_pos = rig_origin.position;
		world_head_ori = rig_origin.orientation;
	}

	bool have_eyes = got_eye_positions && eye_pos.valid;

#ifdef OXR_HAVE_DXR_display_info
	// Auto-2D is presentation-only (util/u_mono_auto_2d.h): while its hold
	// keeps the panel 2D the app must go on rendering its per-eye 3D views,
	// or it renders identical eyes, keeps submitting a flat picture and the
	// hold never releases. A DP in hardware 2D may report one centred eye;
	// restore the stereo set around it BEFORE the #615 guard below would
	// duplicate that eye into every view. The raw-eye channel is filled from
	// this set too, so it stays per-eye as well.
	// The hub's legacy automatic 2D (#2639) decides from the submitted
	// pictures, so the rule holds for the whole session, not only while it
	// holds 2D: the DP still reports its one 2D eye for a few hundred ms
	// after the lens returns to 3D (the tracker wakes up), and flat frames
	// there send the lens straight back to 2D, about once a second.
	if ((sess->mono_auto_2d.active || oxr_session_legacy_auto_2d_on(sess)) && have_eyes &&
	    u_mono_auto_2d_keep_eye_set(&eye_pos, active_view_count, sess->ipd_meters)) {
		static bool warned_keep_eyes = false;
		if (!warned_keep_eyes) {
			warned_keep_eyes = true;
			U_LOG_W(
			    "auto-2D: the display processor reports a collapsed eye set in hardware 2D - "
			    "xrLocateViews keeps the session's per-eye %u-view set around it (auto-2D is "
			    "presentation-only). Logged once.",
			    (unsigned)active_view_count);
		}
	}
#endif

	// #615 eye-set/mode coherence guard at a rendering-mode switch.
	//
	// At a 2D->3D switch the runtime flips the active mode to N views on the
	// request frame, but the DP's predicted-eye set lags by up to one frame:
	// it still reports the single centered 2D eye (count=1, sep=0) for one
	// locate before catching up to N tracked eyes. Consuming that stale set in
	// an N-view mode leaves the surplus view(s) without a tracked eye, so they
	// fall back to device-default (full-disparity, off-axis) FOV below — a
	// one-frame full-disparity snap the app's per-frame IPD ramp can't absorb.
	// It's a race (DP update vs mode flip), hence intermittent (issue #615).
	//
	// Hold coherence: when the DP under-reports for the active mode, duplicate
	// the last reported eye into the surplus slots so every view renders from
	// the (centered) mono eye — a flat frame that matches the just-ended 2D
	// state. The next frame the DP delivers N eyes and the ramp proceeds from
	// flat. The mode's view count is untouched (atlas recipe = the MODE); only
	// the eye-set is made consistent with it for the lagging frame.
	if (have_eyes && eye_pos.count >= 1 && eye_pos.count < active_view_count &&
	    active_view_count <= XRT_MAX_VIEWS) {
		uint32_t under = eye_pos.count;
		for (uint32_t ei = under; ei < active_view_count; ei++) {
			eye_pos.eyes[ei] = eye_pos.eyes[under - 1];
		}
		eye_pos.count = active_view_count;
		static bool warned_coherence_guard = false;
		if (!warned_coherence_guard) {
			warned_coherence_guard = true;
			U_LOG_W("#615: DP under-reported %u eye(s) for a %u-view mode at a mode "
			        "switch; duplicating last eye into surplus slot(s) to hold "
			        "coherence (avoids a one-frame full-disparity snap). Logged once.",
			        under, active_view_count);
		}
	}

	// Kooima FOV computation (vendor-neutral)
	// Works with either tracked eye positions or nominal viewer position
	{
		struct xrt_eye_position adj_eyes[XRT_MAX_VIEWS] = {{0}};
		uint32_t eye_count = 0;
		bool have_eye_positions = false;

		if (have_eyes) {
			// Tracked eyes (from eye tracking SDK)
			eye_count = eye_pos.count;
			for (uint32_t ei = 0; ei < eye_count && ei < XRT_MAX_VIEWS; ei++) {
				adj_eyes[ei] = eye_pos.eyes[ei];
			}
			have_eye_positions = true;
		} else {
			// Nominal viewer from system compositor info (sim_display, etc.),
			// or from the bound display (XrSessionDisplayBindingDXR, M1).
			float nominal_z_m = 0.0f;
			oxr_session_get_nominal_viewer(sess, NULL, &nominal_z_m);
			if (seg != NULL) {
				nominal_z_m = seg->nominal_z_m;
			}
			if (should_log) {
				U_LOG_I("Kooima: nominal_z=%.3f", nominal_z_m);
			}
			if (nominal_z_m > 0.0f) {
				float ipd_m = sess->ipd_meters;
				// Untracked → the eye sits at the REFERENCE: directly in front
				// of the display centre at the nominal distance, i.e. (0,0,Nz).
				// nominal_y must NOT leak into the eye: an eye lateral offset
				// shears the frustum (dy = (eye_y - 0)*invd), so a non-zero
				// nominal_y would tilt the untracked frustum vertically — a
				// residual Y shift the display rig (convergence-locked) cannot
				// reproduce, so the camera/display rigs would disagree.
				// nominal_y belongs only to the parallax / zero-parallax pivot
				// (the `nominal` vector below), never to the eye position.
				// One eye per active view (a 2-view mode: exactly the
				// pair this always was), so an N-view mode never leaves
				// views with zero FOVs. For a segment: in front of THAT
				// screen, carried into the reference frame.
				eye_count = oxr_segment_views_nominal_eyes(ipd_m, nominal_z_m, active_view_count,
				                                           seg != NULL ? seg->eye_dx : 0.0f,
				                                           seg != NULL ? seg->eye_dy : 0.0f, adj_eyes);
				have_eye_positions = true;
				if (should_log) {
					U_LOG_I("Nominal eyes: [0]=(%.4f,%.4f,%.4f) [1]=(%.4f,%.4f,%.4f), IPD=%.1fmm",
					        adj_eyes[0].x, adj_eyes[0].y, adj_eyes[0].z,
					        adj_eyes[1].x, adj_eyes[1].y, adj_eyes[1].z,
					        ipd_m * 1000.0f);
				}
			}
		}

#ifdef OXR_HAVE_DXR_view_rig
		// XR_DXR_view_rig raw channel: report the DP's eyes verbatim in
		// display space — the full per-view set the DP provides (sim_display
		// fills N for >2-view modes; Leia is 2-view), or the nominal-viewer
		// pair (isTracking=false) when no DP eyes. The runtime never
		// synthesizes eyes; multi-view fill is the DP's responsibility.
		// Captured before the legacy-2D center override below (a render-side
		// concept, not a raw input).
#ifdef OXR_HAVE_DXR_stereo_comfort
		// XR_DXR_stereo_comfort: remember the tracked viewer distance even when
		// the app chains no raw block (eyes are display-space, +z toward the viewer).
		if (have_eye_positions && have_eyes && eye_pos.is_tracking && eye_count > 0) {
			float zsum = 0.0f;
			for (uint32_t ei = 0; ei < eye_count; ei++) {
				zsum += adj_eyes[ei].z;
			}
			sess->comfort_eye_z_m = zsum / (float)eye_count;
			sess->comfort_eye_tracked = true;
		} else {
			sess->comfort_eye_tracked = false;
		}
#endif
		if (view_raw != NULL && have_eye_positions) {
			uint32_t raw_count = eye_count;
			if (raw_count > XR_VIEW_RIG_MAX_RAW_EYES_DXR) {
				raw_count = XR_VIEW_RIG_MAX_RAW_EYES_DXR;
			}
			for (uint32_t ei = 0; ei < raw_count; ei++) {
				view_raw->rawEyes[ei] = (XrVector3f){adj_eyes[ei].x, adj_eyes[ei].y, adj_eyes[ei].z};
			}
			view_raw->eyeCountOutput = raw_count;
			view_raw->sampleTimeNs = have_eyes ? eye_pos.timestamp_ns : 0;
			view_raw->isTracking = (have_eyes && eye_pos.is_tracking) ? XR_TRUE : XR_FALSE;
		}
#endif

		// 2D / mono render input: collapse the eye set to the CENTRE eye.
		//
		// A single-view mode has exactly one render eye, and the view fill
		// below already sets XrView.pose to the CENTROID of the eyes for
		// active_view_count == 1. The FOV must come from the same eye: it is
		// taken verbatim from fovs[0] (the Kooima frustum built from
		// adj_eyes[0]), so leaving the per-eye set in place pairs a centred
		// pose with the LEFT eye's off-axis frustum — the image then shifts
		// laterally (modelviewer#100: "2D mode shifts the asset left"; the
		// shift is tan(frustum skew)/tan(half FOV) of the half width, ~14 %
		// of the canvas at a 65 mm IPD over a 235 mm panel).
		//
		// This is the in-process twin of the collapse the service path has
		// had since #521/#575 (ipc_server_handler.c: the mono branch of
		// ipc_try_get_sr_view_poses and the render-input collapse keyed on
		// ipc_view_rig_info::render_view_count). An app that used to run over
		// IPC and now runs in-process lost it, which is why the bug surfaced
		// on Android when the demo moved in-process.
		//
		// DP-agnostic: a DP that already reports one centred eye in 2D (the
		// Windows Leia SR path) makes the centroid that same eye, so this is
		// a no-op there. Untouched for active_view_count > 1 (per-eye
		// off-axis frusta are the whole point of a 3D mode), and the
		// XR_DXR_view_rig raw channel above was captured BEFORE this — it
		// keeps reporting the DP's verbatim per-eye set (the app's face-dot
		// HUD is unaffected). Supersedes the old legacy_app_tile_scaling-only
		// override: legacy apps hit the same centroid through this gate (the
		// compositor crops a legacy 2D app to the left view, which must
		// therefore be rendered from the centre eye — unchanged behaviour).
		if (have_eye_positions && eye_count >= 2 && active_view_count == 1) {
			struct xrt_eye_position center = {0.0f, 0.0f, 0.0f};
			for (uint32_t ei = 0; ei < eye_count; ei++) {
				center.x += adj_eyes[ei].x;
				center.y += adj_eyes[ei].y;
				center.z += adj_eyes[ei].z;
			}
			const float inv = 1.0f / (float)eye_count;
			center.x *= inv;
			center.y *= inv;
			center.z *= inv;
			for (uint32_t ei = 0; ei < eye_count; ei++) {
				adj_eyes[ei] = center;
			}
		}

		if (have_eye_positions) {
			struct oxr_locate_canvas lc;
			locate_resolve_canvas(sess, seg,
#ifdef OXR_HAVE_DXR_display_zones
			                      zone,
#endif
			                      should_log, &lc);
			float screen_width_m = lc.canvas.width_m;
			float screen_height_m = lc.canvas.height_m;
			struct xrt_window_metrics wm = lc.wm;
			bool have_wm = lc.have_wm;

#ifdef OXR_HAVE_DXR_view_rig
			// XR_DXR_view_rig raw channel: the effective canvas + display
			// plane — exactly the input set the rig math below consumes.
			// For texture apps these wm fields already describe the canvas
			// sub-rect, not the window client area: every compositor's
			// get_window_metrics runs u_canvas_apply_to_metrics(), which
			// rewrites window_pixel_*/window_screen_*/window_*_m to the
			// effective canvas when one is set.
			if (view_raw != NULL) {
				// Same gate as the window-relative branch above, so the
				// rect and the meters always describe the same canvas.
				if (have_wm && wm.valid && wm.window_width_m > 0.0f && wm.window_height_m > 0.0f) {
					view_raw->canvasRectPx = (XrRect2Di){
					    {wm.window_screen_left - wm.display_screen_left,
					     wm.window_screen_top - wm.display_screen_top},
					    {(int32_t)wm.window_pixel_width, (int32_t)wm.window_pixel_height}};
				} else if (have_wm && wm.valid) {
					view_raw->canvasRectPx = (XrRect2Di){
					    {0, 0}, {(int32_t)wm.display_pixel_width, (int32_t)wm.display_pixel_height}};
				}
				view_raw->canvasSizeMeters = (XrExtent2Df){screen_width_m, screen_height_m};
				// OUT leg (#1370): the plane in the LOCATE space, not the
				// tracking-origin space the math runs in.
				{
					struct xrt_pose plane_origin = {world_head_ori, world_head_pos};
					struct xrt_pose plane_base;
					locate_views_pose_origin_to_base(&T_base_xdev, &plane_origin, &plane_base);
					OXR_XRT_POSE_TO_XRPOSEF(plane_base, view_raw->displayPlanePose);
				}
			}
#endif

			if (should_log) {
					U_LOG_I("KOOIMA GATE: have_eyes=%d screen=%.4fx%.4f have_view=%d cam=%d ext_win=%d",
					        have_eye_positions, screen_width_m, screen_height_m,
					        have_view_state, view_state.camera_mode,
					        sess->has_external_window);
				}

				if (screen_width_m > 0.0f && screen_height_m > 0.0f) {
				// Nominal viewer for view math (parallax lerp target)
				struct xrt_vec3 nominal = {0, 0, 0};
				oxr_session_get_nominal_viewer(sess, &nominal.y, &nominal.z);
				if (seg != NULL) {
					nominal.y = seg->nominal_y_m;
					nominal.z = seg->nominal_z_m;
				}
				// #2189: the canvas these views use, for rig-scoped hand joints —
				// recorded for the one-view-set-per-window locates (a per-segment
				// multiview canvas is that segment's, not the window's).
				lc.canvas.nominal_y_m = nominal.y;
				lc.canvas.nominal_z_m = nominal.z;
				if (seg == NULL || (seg->side_effects && seg->rig_dx == 0.0f && seg->rig_dy == 0.0f &&
				                    seg->vdh_scale <= 0.0f)) {
					struct m_view_rig rec_rig;
					const struct xrt_pose rec_rig_pose = {world_head_ori, world_head_pos};
					session_view_rig_to_m(&sess->view_rig,
					                      rig_camera    ? M_VIEW_RIG_CAMERA
					                      : rig_display ? M_VIEW_RIG_DISPLAY
					                                    : M_VIEW_RIG_NONE,
					                      &rec_rig_pose, &rec_rig);
					// The rig the views below are computed with: the chained
					// one, or the fly-camera synthesis (qwerty_*, #595) for an
					// unchained runtime-window session. RIG_LOCAL_PHYSICAL
					// registers on ITS glass (ADR-034 Amendment 8); RIG_LOCAL
					// keeps following only a chained rig.
					struct m_view_rig glass_rig = rec_rig;
					if (glass_rig.kind == M_VIEW_RIG_NONE && active_rig != NULL &&
					    (qwerty_camera || qwerty_display)) {
						session_view_rig_to_m(active_rig,
						                      qwerty_camera ? M_VIEW_RIG_CAMERA : M_VIEW_RIG_DISPLAY,
						                      &rec_rig_pose, &glass_rig);
					}
					session_record_rig_canvas(sess, viewLocateInfo->displayTime, &lc.canvas,
					                          &phys_plane_origin, &rec_rig, &glass_rig,
					                          follow_from_reply ? NULL : &follow_pub);
				}
				struct xrt_vec3 raw_eyes[XRT_MAX_VIEWS];

				// The DP owns multi-view eye fill: it must report one eye
				// position per active view (sim_display fills N; Leia is
				// 2-view, 2 eyes). The runtime never synthesizes eyes — the
				// per-mode optical layout is DP knowledge, and the
				// XR_DXR_view_rig raw channel reports the DP's eyes verbatim.
				// If a DP ever under-reports vs the active mode, surface it
				// once rather than papering over it: views beyond eye_count
				// then fall back to device-default FOV below.
				if (active_view_count > eye_count) {
					static bool warned_dp_under_report = false;
					if (!warned_dp_under_report) {
						warned_dp_under_report = true;
						U_LOG_W("DP reported %u eye position(s) for a %u-view mode — "
						        "the DP must report one eye per active view; views "
						        "beyond %u use device-default FOV",
						        eye_count, active_view_count, eye_count);
					}
				}

				for (uint32_t ei = 0; ei < eye_count; ei++) {
					// Transform eye to window-local frame (the canvas rebase the
					// hand-joint locate shares, m_view_rig_point.h):
					// 1. Subtract window position (eye relative to window center)
					// 2. If rotated, apply inverse rotation (eye in window's local space)
					const struct xrt_vec3 eye_display = {adj_eyes[ei].x, adj_eyes[ei].y,
					                                     adj_eyes[ei].z};
					m_view_rig_canvas_rebase(&lc.canvas, &eye_display, &raw_eyes[ei]);
				}
				dxr_screen scr = {screen_width_m, screen_height_m};
				struct xrt_pose display_pose = {
				    {world_head_ori.x, world_head_ori.y, world_head_ori.z, world_head_ori.w},
				    {world_head_pos.x, world_head_pos.y, world_head_pos.z}};

				// Camera-centric path: canonical camera3d math (shared core).
				// Entered by a chained XrCameraRigDXR (#396 W7) or the qwerty
				// synthesis above — both feed active_rig, so a single tunable
				// source drives the compute. The chained descriptor takes it
				// regardless of has_external_window (the qwerty synthesis already
				// excluded that case).
				if (rig_camera || qwerty_camera) {
					dxr_camera3d_tunables ct = (dxr_camera3d_tunables){
					    .ipd_factor = active_rig->ipd_factor,
					    .parallax_factor = active_rig->parallax_factor,
					    .inv_convergence_distance = active_rig->inv_convergence_distance,
					    .half_tan_vfov = active_rig->half_tan_vfov,
					    .m2v = active_rig->m2v,
					};
					struct dxr_xrt_view cam_views[XRT_MAX_VIEWS];
					dxr_xrt_camera3d_compute_views(raw_eyes, eye_count, &nominal, &scr, &ct,
					                               &display_pose, cam_views);

					// Extract {fov, eye_world} — FOV-only wrapper, no matrices
					for (uint32_t ei = 0; ei < eye_count; ei++) {
						fovs[ei] = cam_views[ei].fov;
						view_eye_world[ei] = cam_views[ei].eye_world;
					}
					have_kooima_fov = true;
					have_eye_override = true;
				} else {
					// Display-centric (Kooima) path: canonical display3d math (shared core)
					dxr_display3d_tunables dt = dxr_display3d_default_tunables();
					if (rig_display || qwerty_display) {
						// Chained XrDisplayRigDXR (#396 W7) or the qwerty
						// synthesis above (both feed active_rig) — lifts the
						// identity-m2v forcing for external windows too.
						dt.ipd_factor = active_rig->ipd_factor;
						dt.parallax_factor = active_rig->parallax_factor;
						dt.perspective_factor = active_rig->perspective_factor;
						dt.virtual_display_height = active_rig->virtual_display_height;
						// Multi-screen M3: the rig sizes the WINDOW; this
						// canvas is its share of it (one m2v for all segments).
						if (seg != NULL && seg->vdh_scale > 0.0f) {
							dt.virtual_display_height *= seg->vdh_scale;
						}
					} else {
						dt.virtual_display_height = screen_height_m; // identity m2v
					}

					// Multi-screen M3: a display rig centres the WINDOW on
					// its pose; this segment's canvas sits m2v x its offset
					// from the window centre (ref frame -> rig frame).
					if (seg != NULL && (seg->rig_dx != 0.0f || seg->rig_dy != 0.0f) &&
					    screen_height_m > 0.0f) {
						const float m2v = dt.virtual_display_height / screen_height_m;
						const struct xrt_vec3 off = {seg->rig_dx * m2v, seg->rig_dy * m2v,
						                             0.0f};
						struct xrt_vec3 off_rot;
						math_quat_rotate_vec3(&display_pose.orientation, &off, &off_rot);
						display_pose.position.x += off_rot.x;
						display_pose.position.y += off_rot.y;
						display_pose.position.z += off_rot.z;
					}

					struct dxr_xrt_view disp_views[XRT_MAX_VIEWS];
					dxr_xrt_display3d_compute_views(raw_eyes, eye_count, &nominal, &scr,
					                                &dt, &display_pose, disp_views);

					// Extract {fov, eye_world} — FOV-only wrapper, no matrices
					for (uint32_t ei = 0; ei < eye_count; ei++) {
						fovs[ei] = disp_views[ei].fov;
					}
					have_kooima_fov = true;

					if (rig_display || qwerty_display) {
						for (uint32_t ei = 0; ei < eye_count; ei++) {
							view_eye_world[ei] = disp_views[ei].eye_world;
						}
						have_eye_override = true;
					}
				}

				// Compare FOVs between eyes (throttled logging)
				if (should_log) {
					float left_h_fov = (fovs[0].angle_right - fovs[0].angle_left) * 57.2958f;
					float right_h_fov = (fovs[1].angle_right - fovs[1].angle_left) * 57.2958f;
					float left_v_fov = (fovs[0].angle_up - fovs[0].angle_down) * 57.2958f;
					float right_v_fov = (fovs[1].angle_up - fovs[1].angle_down) * 57.2958f;
					U_LOG_I("FOV: Left H=%.2f° V=%.2f°, Right H=%.2f° V=%.2f°",
					        left_h_fov, left_v_fov, right_h_fov, right_v_fov);
				}
			} else if (have_eyes) {
				// Eye tracking active but no display dims — fallback to device FOV
				for (uint32_t ei = 0; ei < view_count; ei++) {
					fovs[ei] = xdev->hmd->distortion.fov[ei];
				}
			}

			// Ext apps (standalone) and bridge-relay sessions with NO rig
			// chained: RAW contract (ADR-024, INV-6.1) - the DP's eyes,
			// display-plane-relative, identity orientation, passed through
			// verbatim whatever the locate space (displayPlanePose says where
			// that plane is in the locate space). FOVs come from the device.
			// Skip in IPC/workspace mode: the server provides them in view poses.
			if (oxr_session_views_display_relative(sess) && !have_eye_override && have_eyes) {
				for (uint32_t ei = 0; ei < eye_count; ei++) {
					view_eye_world[ei] = (struct xrt_vec3){
					    adj_eyes[ei].x, adj_eyes[ei].y, adj_eyes[ei].z};
				}
				have_eye_override = true;
				raw_eye_override = true;
			}
		}
	}

	// XR_DXR_view_rig over IPC (#396 W7): on a service-mode session the
	// client-side Kooima block above never runs (IPC proxies have no eye
	// accessor; the SERVER computes views in ipc_try_get_sr_view_poses).
	// When this locate chains a rig and/or the raw result struct, route it
	// through the rig-aware server call instead of the device proxy — the
	// SAME server code path as device_get_view_poses, plus the rig
	// overrides and the raw-inputs block. Strictly per-locate: a locate
	// that chains nothing takes the legacy path below untouched, keeping
	// the raw-eye transport contract in XrView.pose.
	//
	// Two routes (#396 W7 bridge-raw tail):
	//  - native: external-window / texture / hosted service sessions that
	//    own a per-session compositor (sess->xcn). They may chain a rig
	//    descriptor AND/OR the raw struct; the rig overrides apply.
	//  - bridge: headless bridge-relay sessions (XR_MND_headless +
	//    XR_DXR_display_info) own no xcn but still hold sess->sys->xsysc.
	//    They route view_raw-chained locates through the system-compositor
	//    conduit so the WebXR bridge consumes the SAME formal raw inputs as
	//    a native aware app. Chained rig DESCRIPTORS stay inert for bridge
	//    relays — the server's headless fast path returns before rig
	//    handling, so we force rig_type NONE to keep that explicit and the
	//    XrView.pose headless contract byte-identical (raw eyes verbatim).
	bool ipc_rig_done = false;
#ifdef OXR_HAVE_DXR_view_rig
	const bool ipc_service_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;
	// XR_DXR_display_zones P5: a zone-chained locate must also ride the
	// server call — the client-side Kooima block (where the in-process
	// zone rebase lives) never runs on IPC sessions, so the zone rect can
	// only be applied where the window metrics are resolved: server-side.
#ifdef OXR_HAVE_DXR_display_zones
	const bool zone_chained = zone != NULL;
#else
	const bool zone_chained = false;
#endif
	// Multi-screen over IPC (ADR-047 Amendment 3): a per-segment locate is
	// framed HERE, from the segment's own eyes and canvas the service sent
	// (seg); the server's rig call computes one view set for the whole window
	// and would overwrite it, so a segment locate never takes it.
	// ADR-067: only this call can name a weave window, so a locate for one takes
	// it with or without a rig.
	const bool rig_route_native = (rig_active || view_raw != NULL || zone_chained || weave_window_id != 0) &&
	                              !sess->is_bridge_relay && sess->xcn != NULL && seg == NULL;
	const bool rig_route_bridge = view_raw != NULL && sess->is_bridge_relay;
	if ((rig_route_native || rig_route_bridge) && ipc_service_mode) {
		struct ipc_view_rig_info rig_info = {0};
#ifdef OXR_HAVE_DXR_display_zones
		// Zone-scoped locate over IPC (P5): forward the zone rect; the
		// server rebases its resolved window metrics with
		// u_canvas_apply_to_metrics (ipc_try_get_sr_view_poses),
		// mirroring the in-process zone block above. The raw channel
		// (XrViewDisplayRawDXR.canvasRectPx) then reports the zone rect
		// for free — it reads the rewritten metrics. Bridge relays stay
		// inert — the server's headless fast path returns before window
		// resolution, matching the rig-descriptor policy.
		//
		// The wish mask does NOT ride this call: the service derives the
		// auto wish from the committed zone-3D layers and publishes it to
		// the per-client DP itself (#551, service_update_zone_wish_publish)
		// — no extra cross-process transport needed.
		if (zone != NULL && rig_route_native) {
			rig_info.zone_valid = 1;
			rig_info.zone_x_px = zone->rect.offset.x;
			rig_info.zone_y_px = zone->rect.offset.y;
			rig_info.zone_w_px = zone->rect.extent.width;
			rig_info.zone_h_px = zone->rect.extent.height;
		}
#endif
		// Bridge relays keep rig_type NONE (descriptors inert); only native
		// routes carry the chained rig overrides. In workspace mode the app's
		// own rig is honored by default (app visual policy within its canvas);
		// the workspace controller can take over via xrSetWorkspaceViewRigDXR,
		// applied SERVER-side in ipc_try_get_sr_view_poses (the override
		// substitutes for the forwarded rig on non-controller locates).
		if (rig_route_native && rig_camera) {
			rig_info.rig_type = IPC_VIEW_RIG_CAMERA;
		} else if (rig_route_native && rig_display) {
			rig_info.rig_type = IPC_VIEW_RIG_DISPLAY;
		}
		if (rig_route_native && rig_active) {
			// Values are already clamped by view_rig_update_from_chain.
			// #1370 IN leg, applied above: world_head_* is the chained rig
			// pose re-expressed in the tracking-origin space - the frame the
			// server's math runs in (ipc_view_rig_info::pose is a
			// tracking-origin pose on the wire; the client owns the base).
			rig_info.pose = (struct xrt_pose){world_head_ori, world_head_pos};
			rig_info.virtual_display_height = sess->view_rig.virtual_display_height;
			rig_info.perspective_factor = sess->view_rig.perspective_factor;
			rig_info.inv_convergence_distance = sess->view_rig.inv_convergence_distance;
			rig_info.half_tan_vfov = sess->view_rig.half_tan_vfov;
			rig_info.m2v = sess->view_rig.m2v;
			rig_info.ipd_factor = sess->view_rig.ipd_factor;
			rig_info.parallax_factor = sess->view_rig.parallax_factor;
			// Spec 6 (ADR-034 Amendment 9): the service composes the
			// travelled rig; world_head_* above is still the declared pose
			// (the in-process follow is skipped in service mode).
			// Translated bit by bit (only the bits this runtime knows).
			rig_info.follow_flags =
			    (sess->view_rig.follow_flags & (uint64_t)XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR) != 0
			        ? IPC_VIEW_RIG_FOLLOW_NAVIGATION_BIT
			        : 0;
		}

		// #521: forward the ACTIVE rendering mode's view count (1 = mono/2D,
		// 2 = stereo/3D). The wire below asks for the DEVICE view count — the
		// server computes in device space and OUTPUT_MODE doesn't cross IPC —
		// so this is how the server learns the app is in 2D and collapses to a
		// centered eye. (#1486: it is NOT the app's view-configuration count;
		// that one only bounds what is copied back into views[].) The client
		// head proxy's active_rendering_mode_index is kept current by
		// xrRequestDisplayRenderingModeDXR.
		rig_info.render_view_count = 0;
		if (xdev != NULL && xdev->hmd != NULL && xdev->rendering_mode_count > 0 &&
		    xdev->hmd->active_rendering_mode_index < xdev->rendering_mode_count) {
			rig_info.render_view_count =
			    xdev->rendering_modes[xdev->hmd->active_rendering_mode_index].view_count;
		}

		uint32_t wire_views = (view_count < XRT_MAX_VIEWS) ? view_count : XRT_MAX_VIEWS;
		struct ipc_info_locate_views_rig reply = {0};
		xrt_result_t xret = rig_route_bridge
		                        ? comp_ipc_client_system_compositor_locate_views_rig(
		                              sess->sys->xsysc, &rig_info, xdisplay_time, wire_views, &reply)
#ifdef OXR_HAVE_DXR_weave
		                        : oxr_weave_window_locate_rig(sess, weave_window_id, &rig_info, xdisplay_time,
		                                                      wire_views, &reply);
#else
		                        : comp_ipc_client_compositor_locate_views_rig(
		                              &sess->xcn->base, &rig_info, xdisplay_time, wire_views, &reply);
#endif
		if (weave_window_id != 0) {
			// No fallback: the device locate below knows nothing of windows,
			// and views framed for something else are worse than an error.
			OXR_CHECK_XRET_MSG(log, sess, xret, "The service refused to locate for this weave window: %i",
			                   (int)xret);
		}
		if (xret == XRT_SUCCESS) {
			ipc_rig_done = true;
			T_xdev_head = reply.head_relation;
			// Spec 6: what the service followed with, for rig-frame joints -
			// published with the service's canvas below (one critical
			// section), or on its own after this block if it sent none.
			if (rig_route_native) {
				follow_pub.pending = true;
				follow_pub.valid = reply.follow_applied != 0;
				follow_pub.scaled = reply.follow_scaled;
			}
			if (reply.follow_applied != 0 && !sess->view_rig.follow_logged) {
				sess->view_rig.follow_logged = true;
				U_LOG_W(
				    "XR_DXR_view_rig: the rig follows navigation (spec 6) - applied by the service, "
				    "first travel pos=(%.3f,%.3f,%.3f). Logged once per session.",
				    reply.follow_scaled.position.x, reply.follow_scaled.position.y,
				    reply.follow_scaled.position.z);
			}
			// #2189: the canvas + physical plane the SERVICE resolved for these
			// views — rig-scoped hand joints use it, never a local re-derivation.
			if (reply.canvas.valid) {
				const struct m_view_rig_canvas rc = {
				    .valid = true,
				    .width_m = reply.canvas.width_m,
				    .height_m = reply.canvas.height_m,
				    .center = reply.canvas.center,
				    .orientation = reply.canvas.orientation,
				    .has_orientation = reply.canvas.has_orientation != 0,
				    .nominal_y_m = reply.canvas.nominal_y_m,
				    .nominal_z_m = reply.canvas.nominal_z_m,
				    // The RIG_LOCAL scale reference: this client's view
				    // of the physical display (the wire carries none).
				    .display_height_m =
				        rig_canvas_display_height_m(sess, reply.canvas.width_m, reply.canvas.height_m),
				};
				// Only for a rig THIS app chained (the server also
				// synthesises a camera rig from qwerty for unchained
				// runtime-window clients, #595 — their plane stays the head
				// pose). The kind and pose are what the SERVER applied (a
				// workspace override may replace the forwarded rig):
				// raw.display_pose is that rig pose, tracking-origin space.
				struct m_view_rig rec_rig;
				const enum m_view_rig_kind applied =
				    rig_info.rig_type == IPC_VIEW_RIG_NONE      ? M_VIEW_RIG_NONE
				    : reply.rig_applied == IPC_VIEW_RIG_CAMERA  ? M_VIEW_RIG_CAMERA
				    : reply.rig_applied == IPC_VIEW_RIG_DISPLAY ? M_VIEW_RIG_DISPLAY
				                                                : M_VIEW_RIG_NONE;
				const struct xrt_pose rec_rig_pose = reply.raw.display_pose;
				session_view_rig_to_m(&sess->view_rig, applied, &rec_rig_pose, &rec_rig);
				session_record_rig_canvas(sess, viewLocateInfo->displayTime, &rc, &reply.canvas.plane,
				                          &rec_rig, NULL, &follow_pub);
			}
			for (uint32_t i = 0; i < wire_views; i++) {
				fovs[i] = reply.fovs[i];
				poses[i] = reply.poses[i];
			}

			// Raw block, server-gathered from the same inputs its rig
			// math consumed.
			if (view_raw != NULL && reply.raw.valid) {
				uint32_t rc = reply.raw.eye_count;
				if (rc > XR_VIEW_RIG_MAX_RAW_EYES_DXR) {
					rc = XR_VIEW_RIG_MAX_RAW_EYES_DXR;
				}
				for (uint32_t i = 0; i < rc; i++) {
					view_raw->rawEyes[i] = (XrVector3f){
					    reply.raw.eyes[i].x, reply.raw.eyes[i].y, reply.raw.eyes[i].z};
				}
				view_raw->eyeCountOutput = rc;
				// OUT leg (#1370): the server reports the plane in the
				// tracking-origin space; the app gets it in the LOCATE space.
				{
					struct xrt_pose plane_base;
					locate_views_pose_origin_to_base(&T_base_xdev, &reply.raw.display_pose,
					                                 &plane_base);
					OXR_XRT_POSE_TO_XRPOSEF(plane_base, view_raw->displayPlanePose);
				}
				view_raw->canvasRectPx = (XrRect2Di){{reply.raw.rect_x_px, reply.raw.rect_y_px},
				                                     {reply.raw.rect_w_px, reply.raw.rect_h_px}};
				view_raw->canvasSizeMeters =
				    (XrExtent2Df){reply.raw.size_w_m, reply.raw.size_h_m};
				view_raw->sampleTimeNs = reply.raw.sample_time_ns;
				view_raw->isTracking = reply.raw.is_tracking ? XR_TRUE : XR_FALSE;
			}

#ifdef OXR_HAVE_DXR_depth_budget
			// XR_DXR_depth_budget: the SERVICE runs the display processor, so
			// the service computes the budget. Overwrite the conservative
			// default written above - one authority per session, never a
			// client-side second opinion. The event is judged ONCE, after
			// this block, so the pre-fill never announces a state the
			// service is about to overrule.
			if (rear_budget != NULL) {
				oxr_session_write_rear_budget(sess, rear_budget, reply.rear_far_offset_vh,
				                              (XrRearDepthBudgetStateDXR)reply.rear_state,
				                              reply.rear_cue);
			}
#endif

			// Rig applied server-side: surface the world-space rig eyes
			// through the existing view-override machinery, exactly like
			// the in-process rig path (override block below writes
			// XrView.pose from view_eye_world + world_head_ori).
			if (reply.rig_applied != IPC_VIEW_RIG_NONE) {
				for (uint32_t ei = 0; ei < wire_views; ei++) {
					view_eye_world[ei] = reply.eye_world[ei];
				}
				have_eye_override = true;
				world_head_pos = reply.head_relation.pose.position;
				world_head_ori = reply.head_relation.pose.orientation;
			}

			static bool ipc_rig_logged = false;
			if (!ipc_rig_logged) {
				ipc_rig_logged = true;
				U_LOG_W("VIEW-RIG IPC client: locate ok, rig_applied=%u raw_valid=%u eyes=%u",
				        reply.rig_applied, reply.raw.valid, reply.raw.eye_count);
			}
			// The first locate often lands during DP tracking warmup (the
			// server falls back to device poses with an empty reply), so the
			// one-shot above can permanently show zeros. Log the first
			// SUCCESSFUL rig locate separately so a warmup-only failure is
			// not mistaken for a persistently dead rig path (#551).
			static bool ipc_rig_success_logged = false;
			if (!ipc_rig_success_logged &&
			    (reply.rig_applied != IPC_VIEW_RIG_NONE || reply.raw.valid != 0)) {
				ipc_rig_success_logged = true;
				U_LOG_W(
				    "VIEW-RIG IPC client: first successful locate, "
				    "rig_applied=%u raw_valid=%u eyes=%u",
				    reply.rig_applied, reply.raw.valid, reply.raw.eye_count);
			}
		} else {
			static bool ipc_rig_fail_logged = false;
			if (!ipc_rig_fail_logged) {
				ipc_rig_fail_logged = true;
				U_LOG_W("VIEW-RIG IPC client: locate call failed (xret=%d), "
				        "falling back to legacy device locate",
				        xret);
			}
			// Bridge route fallback: the legacy device locate (below) still
			// fills XrView.pose with raw eyes via the headless fast path, but
			// it does NOT touch view_raw. The in-process pre-fill above
			// (the eye-count>0 branch) may have left CLIENT-NOMINAL eyes in
			// view_raw — re-zero to the no-data defaults so eyeCountOutput==0
			// stays a reliable "no server-authoritative raw data" signal for
			// the bridge (its validity gate). Native routes don't need this:
			// their pre-fill is the same data the server would return.
			if (rig_route_bridge && view_raw != NULL) {
				U_ZERO_ARRAY(view_raw->rawEyes);
				view_raw->eyeCountOutput = 0;
				view_raw->displayPlanePose = (XrPosef){{0, 0, 0, 1}, {0, 0, 0}};
				view_raw->canvasRectPx = (XrRect2Di){{0, 0}, {0, 0}};
				view_raw->canvasSizeMeters = (XrExtent2Df){0, 0};
				view_raw->sampleTimeNs = 0;
				view_raw->isTracking = XR_FALSE;
			}
		}
	}
#endif
	// Spec 6: a follow no canvas record carried (a segment locate whose canvas
	// is not the window's, a locate with no eyes, a service reply without a
	// canvas) is published on its own - after every writer above.
	session_publish_rig_follow(sess, &follow_pub);

#ifdef OXR_HAVE_DXR_stereo_comfort
	// XR_DXR_stereo_comfort: after every eye writer (in-process above, the
	// service's raw reply on IPC), so the raw block is final here.
	if (sess->sys->inst->extensions.DXR_stereo_comfort) {
		XrStereoComfortDXR *comfort =
		    OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_STEREO_COMFORT_DXR, XrStereoComfortDXR);
		if (comfort != NULL) {
#ifdef OXR_HAVE_DXR_view_rig
			oxr_session_fill_stereo_comfort(sess, viewLocateInfo, view_raw, comfort);
#else
			oxr_session_fill_stereo_comfort(sess, viewLocateInfo, NULL, comfort);
#endif
		}
	}
#endif

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget: one event per locate, now that every writer (the
	// client-side pre-fill above and, on IPC, the service's reply) is done.
	if (rear_budget != NULL) {
		oxr_session_emit_rear_budget_event(sess, rear_budget);
	}
#endif

	// Always get view poses from device (provides T_xdev_head and poses[])
	// Save Kooima fovs before xrt_device_get_view_poses overwrites them.
	// Save/restore is bounded by active_view_count: Kooima only populated
	// fovs[0..active_view_count-1] (see #246). Entries beyond active are
	// filled by the device's get_view_poses and must not be overwritten.
	if (!ipc_rig_done) {
		// Multi-screen over IPC: a segment's views are computed client-side
		// from that segment's eyes (the server knows one view set only), so
		// its Kooima FOVs are the answer, not the device's.
		const bool seg_ipc_fov = seg != NULL && sess->seg_ipc;
		struct xrt_fov kooima_fovs[XRT_MAX_VIEWS];
		uint32_t fov_save_count = (active_view_count < view_count) ? active_view_count : view_count;
		if (have_kooima_fov && (have_view_state || rig_active || seg_ipc_fov)) {
			for (uint32_t ei = 0; ei < fov_save_count; ei++) {
				kooima_fovs[ei] = fovs[ei];
			}
		}

		xrt_result_t xret = xrt_device_get_view_poses( //
		    xdev,                                      //
		    &default_eye_relation,                     //
		    xdisplay_time,                             //
		    view_count,                                //
		    &T_xdev_head,                              //
		    fovs,                                      //
		    poses);
		OXR_CHECK_XRET(log, sess, xret, xrt_device_get_view_poses);

		// Restore client-side Kooima FOVs only when the client has local
		// 3D state (non-IPC mode) or a chained view rig. In IPC mode, the
		// server already computes 3D-adjusted Kooima FOVs and returns them
		// via get_view_poses — don't override those.
		if (have_kooima_fov && (have_view_state || rig_active || seg_ipc_fov)) {
			for (uint32_t ei = 0; ei < fov_save_count; ei++) {
				fovs[ei] = kooima_fovs[ei];
			}
		}

		if (should_log) {
			float h0 = (fovs[0].angle_right - fovs[0].angle_left) * 57.2958f;
			float v0 = (fovs[0].angle_up - fovs[0].angle_down) * 57.2958f;
			U_LOG_I("FINAL FOV: kooima=%d override=%d H=%.2f° V=%.2f° "
			        "L=%.4f R=%.4f U=%.4f D=%.4f",
			        have_kooima_fov, have_eye_override, h0, v0,
			        fovs[0].angle_left, fovs[0].angle_right,
			        fovs[0].angle_up, fovs[0].angle_down);
		}
	}

	struct xrt_space_relation T_base_head;
	struct xrt_relation_chain xrc = {0};
	m_relation_chain_push_relation(&xrc, &T_xdev_head);
	m_relation_chain_push_relation(&xrc, &T_base_xdev);
	m_relation_chain_resolve(&xrc, &T_base_head);


	if (print) {
		for (uint32_t i = 0; i < located_view_count; i++) {
			char tmp[32];
			snprintf(tmp, 32, "xdev.view[%i]", i);
			oxr_pp_fov_indented_as_object(&slog, &fovs[i], tmp);
			oxr_pp_pose_indented_as_object(&slog, &poses[i], tmp);
		}
		oxr_pp_relation_indented(&slog, &T_xdev_head, "T_xdev_head");
		oxr_pp_relation_indented(&slog, &T_base_xdev, "T_base_xdev");
	}

	// #1502: how many of the views below ended up expressed in the BASE space
	// (as opposed to the display-plane-relative RAW contract). Only when every
	// active view did can their centroid be compared with VIEW, which is the
	// one thing the published VIEW-space offset must be.
	uint32_t base_space_view_count = 0;

	// #1486: bounded by what the app's view configuration reports, not by the
	// device max — views[] is only reported_view_count long. Multi-screen M3:
	// and by the device, whose math filled only that many; the multiview tail
	// past it is aliased below with the other inactive views.
	for (uint32_t i = 0; i < located_view_count; i++) {
		/*
		 * Pose
		 */

		struct xrt_pose view_pose = poses[i];

		//! #1502: cleared by every branch that writes a plane-relative pose.
		bool view_in_base_space = true;

		if (sess->sys->inst->quirks.parallel_views) {
			view_pose.orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		}

		// Do the magical space relation dance here.
		struct xrt_space_relation result = {0};

		// External-window (handle/texture) and bridge-relay sessions with no
		// rig: the server already returned display-plane-relative eyes - the
		// RAW contract (ADR-024, INV-6.1) - so they pass through untouched.
		// (#48's macOS OOP transport - the SERVER returning plane-relative
		// per-view poses - is a server-side property and is unaffected here.)
		//
		// Everything else takes the standard chain: T_base_head = T_base_xdev
		// (tracking origin in the base space) o T_xdev_head (the server's /
		// device's head pose). That carries the head motion for every legacy
		// client, hosted-over-IPC included, in whatever base space the app
		// asked for - the #739 lesson (never route a legacy client through
		// the eye override; carry motion through the chain). #1370 deleted the
		// hosted world-absolute concession that used to sit between these two
		// branches (hosted_ipc_world_absolute / server_sent_head_pose / the
		// T_xdev_head-only chain / the non-Windows service-mode skip): it
		// re-added the standing height for one class of in-tree test cube, and
		// those cubes now simply locate in STAGE.
		const bool server_display_relative = oxr_session_views_display_relative(sess);
		if (server_display_relative && !have_eyes && !have_eye_override) {
			// Use server poses directly (display-plane-relative)
			result.pose = view_pose;
			result.relation_flags = T_base_head.relation_flags;
			view_in_base_space = false; // #1502
		} else {
			// Standard path: apply space relation chain
			struct xrt_relation_chain xrc = {0};
			m_relation_chain_push_pose_if_not_identity(&xrc, &view_pose);
			m_relation_chain_push_relation(&xrc, &T_base_head);
			m_relation_chain_resolve(&xrc, &result);
		}
		OXR_XRT_POSE_TO_XRPOSEF(result.pose, views[i].pose);

		// Override view poses for view controls or eye tracking.
		// view_eye_world[] is set by either camera-centric or display-centric path
		// to ensure FOV and view position are consistent.
		// Apply for mono too (active_view_count==1, i.e. 2D mode): centroid of all eye positions.
		//
		// #1370 OUT leg: the eyes below are computed in the head device's
		// tracking-origin space (view_eye_world / world_head_*), and
		// XrView.pose is specified relative to XrViewLocateInfo::space - so
		// each pose is re-expressed through T_base_xdev (origin -> base) on
		// the way out. The one deliberate exception is the RAW branch
		// (raw_eye_override, and the tracked-eye SESSION TARGET branch):
		// display-plane-relative eyes by contract (ADR-024, INV-6.1).
		if (have_eyes || have_eye_override) {
			uint32_t eye_idx = i;
			bool origin_pose_valid = false;
			struct xrt_pose origin_pose = {world_head_ori, {0.0f, 0.0f, 0.0f}};

			if (have_eye_override && raw_eye_override) {
				// RAW contract: display-plane-relative eyes, identity
				// orientation, verbatim - whatever the locate space.
				struct xrt_vec3 raw_eye = view_eye_world[eye_idx];
				if (active_view_count == 1) {
					float cx = 0, cy = 0, cz = 0;
					uint32_t nc = eye_pos.count > 0 ? eye_pos.count : 2;
					for (uint32_t ei = 0; ei < nc; ei++) {
						cx += view_eye_world[ei].x;
						cy += view_eye_world[ei].y;
						cz += view_eye_world[ei].z;
					}
					raw_eye = (struct xrt_vec3){cx / (float)nc, cy / (float)nc, cz / (float)nc};
				}
				views[i].pose.position = (XrVector3f){raw_eye.x, raw_eye.y, raw_eye.z};
				views[i].pose.orientation = (XrQuaternionf){0.0f, 0.0f, 0.0f, 1.0f};
				view_in_base_space = false; // #1502
			} else if (have_eye_override) {
				// VIEW OVERRIDE: use pre-computed eye positions (tracking-origin space)
				if (active_view_count == 1) {
					// Mono: centroid of all eyes
					float cx = 0, cy = 0, cz = 0;
					uint32_t nc = eye_pos.count > 0 ? eye_pos.count : 2;
					for (uint32_t ei = 0; ei < nc; ei++) {
						cx += view_eye_world[ei].x;
						cy += view_eye_world[ei].y;
						cz += view_eye_world[ei].z;
					}
					origin_pose.position =
					    (struct xrt_vec3){cx / (float)nc, cy / (float)nc, cz / (float)nc};
				} else {
					origin_pose.position = view_eye_world[eye_idx];
				}
				origin_pose_valid = true;
			} else if (have_eyes) {
				// Get tracked eye position for this view (in display-local coords)
				struct xrt_vec3 tracked_eye;
				if (active_view_count == 1) {
					// Mono: centroid of all tracked eyes
					float cx = 0, cy = 0, cz = 0;
					for (uint32_t ei = 0; ei < eye_pos.count; ei++) {
						cx += eye_pos.eyes[ei].x;
						cy += eye_pos.eyes[ei].y;
						cz += eye_pos.eyes[ei].z;
					}
					float inv = 1.0f / (float)eye_pos.count;
					tracked_eye = (struct xrt_vec3){cx * inv, cy * inv, cz * inv};
				} else if (eye_idx < eye_pos.count) {
					tracked_eye = (struct xrt_vec3){
					    eye_pos.eyes[eye_idx].x,
					    eye_pos.eyes[eye_idx].y,
					    eye_pos.eyes[eye_idx].z};
				} else {
					tracked_eye = (struct xrt_vec3){0, 0, 0.5f};
				}

				if (!oxr_session_views_display_relative(sess)) {
					// DISPLAY MODE (runtime window): compose the tracked eye
					// on the display-plane pose (tracking-origin space).
					struct xrt_vec3 rotated_eye;
					math_quat_rotate_vec3(&world_head_ori, &tracked_eye, &rotated_eye);
					origin_pose.position = (struct xrt_vec3){world_head_pos.x + rotated_eye.x,
					                                         world_head_pos.y + rotated_eye.y,
					                                         world_head_pos.z + rotated_eye.z};
					origin_pose_valid = true;
				} else {
					// SESSION TARGET (handle app or bridge relay): RAW
					// contract - display-plane-relative DP-tracked eye
					// positions, identity orientation.
					views[i].pose.position =
					    (XrVector3f){tracked_eye.x, tracked_eye.y, tracked_eye.z};
					views[i].pose.orientation = (XrQuaternionf){0.0f, 0.0f, 0.0f, 1.0f};
					view_in_base_space = false; // #1502
				}
			}

			if (origin_pose_valid) {
				struct xrt_pose base_pose;
				locate_views_pose_origin_to_base(&T_base_xdev, &origin_pose, &base_pose);
				OXR_XRT_POSE_TO_XRPOSEF(base_pose, views[i].pose);
			}

			if (should_log) {
				U_LOG_I("Eye %d: view=(%.3f,%.3f,%.3f) mode=%s",
				        i, views[i].pose.position.x, views[i].pose.position.y,
				        views[i].pose.position.z,
				        have_eye_override ? "camera" : "display");
			}
		}

		/*
		 * Fov
		 */

		struct xrt_fov fov = fovs[i];

		if (sess->sys->inst->quirks.parallel_views) {
			adjust_fov(&fovs[i], &poses[i].orientation, &fov);
		}

		OXR_XRT_FOV_TO_XRFOVF(fov, views[i].fov);

		if (oxr_qtrace_enabled()) {
			U_LOG_W(
			    "[QTRACE] LV[%u/%u] sess=%p base=%s(%p) t=%lld head=(%.4f,%.4f,%.4f|%.4f,%.4f,%.4f,%.4f) "
			    "view=(%.4f,%.4f,%.4f|%.4f,%.4f,%.4f,%.4f) fov=(%.3f,%.3f,%.3f,%.3f) eyeovr=%d eyes=%d "
			    "qcam=%d qdisp=%d extwin=%d",
			    i, reported_view_count, (void *)sess, oxr_qtrace_space_str(baseSpc), (void *)baseSpc,
			    (long long)viewLocateInfo->displayTime, world_head_pos.x, world_head_pos.y,
			    world_head_pos.z, world_head_ori.x, world_head_ori.y, world_head_ori.z, world_head_ori.w,
			    views[i].pose.position.x, views[i].pose.position.y, views[i].pose.position.z,
			    views[i].pose.orientation.x, views[i].pose.orientation.y, views[i].pose.orientation.z,
			    views[i].pose.orientation.w, views[i].fov.angleLeft, views[i].fov.angleRight,
			    views[i].fov.angleUp, views[i].fov.angleDown, have_eye_override, have_eyes, qwerty_camera,
			    qwerty_display, sess->has_external_window);
		}

		if (should_log && i == 0) {
			U_LOG_I("VIEW[0] FINAL: pos=(%.3f,%.3f,%.3f) fov_L=%.4f fov_R=%.4f fov_U=%.4f fov_D=%.4f",
			        views[0].pose.position.x, views[0].pose.position.y, views[0].pose.position.z,
			        views[0].fov.angleLeft, views[0].fov.angleRight,
			        views[0].fov.angleUp, views[0].fov.angleDown);
		}


		/*
		 * Printing.
		 */

		if (print) {
			char tmp[16];
			snprintf(tmp, 16, "view[%i]", i);
			oxr_pp_pose_indented_as_object(&slog, &result.pose, tmp);
		}

		/*
		 * Checking, debug and flag handling.
		 */

		struct xrt_pose *pose = (struct xrt_pose *)&views[i].pose;
		if ((result.relation_flags & XRT_SPACE_RELATION_ORIENTATION_VALID_BIT) != 0 &&
		    !math_quat_ensure_normalized(&pose->orientation)) {
			struct xrt_quat *q = &pose->orientation;
			struct xrt_quat norm = *q;
			math_quat_normalize(&norm);
			oxr_slog_cancel(&slog);
			return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
			                 "Quaternion %a %a %a %a (normalized %a %a %a %a) "
			                 "in xrLocateViews was invalid",
			                 q->x, q->y, q->z, q->w, norm.x, norm.y, norm.z, norm.w);
		}

		if (i == 0) {
			viewState->viewStateFlags = xrt_to_view_state_flags(result.relation_flags);
		} else {
			viewState->viewStateFlags &= xrt_to_view_state_flags(result.relation_flags);
		}

		if (view_in_base_space) {
			base_space_view_count++; // #1502
		}
	}

	// Inactive views (active_view_count < reported_view_count): duplicate view 0.
	// The reported count is fixed by the session's view configuration so the
	// array shape is stable across the session, but only `active_view_count`
	// views are "live" in the current rendering mode. Apps that care read
	// `active_view_count` from XR_DXR_display_info. See #246 (#1486: bounded by
	// the app's reported count, not the device max).
	for (uint32_t i = active_view_count; i < reported_view_count; i++) {
		views[i].pose = views[0].pose;
		views[i].fov = views[0].fov;
	}

#ifdef OXR_HAVE_DXR_display_info
	/*
	 * ADR-041: publish that split. The inactive tail above is exactly why the
	 * app can submit the full reported count without rendering it — every view
	 * in [active_view_count, reported_view_count) is a valid, locatable view
	 * whose content the runtime discards, so aliasing view 0's subimage onto it
	 * costs nothing and satisfies core OpenXR's "all views must be supplied".
	 *
	 * This is the SINGLE locate path: an IPC/service-mode session reaches it
	 * through the same oxr_session_locate_views (only the device-facing pose
	 * fetch further up differs), so the field is filled identically in-process
	 * and out-of-process.
	 */
	if (sess->sys->inst->extensions.DXR_display_info) {
		// Runtime gate, not just the compile-time one: an instance that did
		// not ENABLE XR_DXR_display_info must not be written through a struct
		// from an extension it never turned on, even if it chained the type by
		// accident. Same gate the xrEndFrame verdict path uses.
		XrViewActivityStateDXR *act =
		    OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_VIEW_ACTIVITY_STATE_DXR, XrViewActivityStateDXR);
		if (act != NULL) {
			act->activeViewCount = active_view_count;
		}
	}
#endif

#ifdef OXR_HAVE_DXR_cursor_depth
	// XR_DXR_cursor_depth (ADR-046): runtime gate, then the helper's own
	// hint gate - no hint chained, no cursor work.
	// Multi-screen M3: a split locate places the cursor once, after every
	// segment is located (oxr_session_locate_views), not per segment.
	if (sess->sys->inst->extensions.DXR_cursor_depth && (seg == NULL || !seg->skip_cursor_depth)) {
		oxr_session_fill_cursor_depth(sess, viewLocateInfo, viewState, views, active_view_count, NULL);
	}
#endif

	/*
	 * #1502: publish the VIEW-space eye-centroid offset.
	 *
	 * The spec's VIEW is "the centroid of the view origins". DisplayXR's head
	 * device is the display PLANE and must stay parallax-free (ADR-034
	 * Amendment 2), so the difference goes into a VIEW-space offset exactly as
	 * ADR-024 Amendment 1 foresaw, and xrLocateSpace applies it on both legs.
	 *
	 * MEASURED, not re-derived: the centroid is taken from the ACTIVE poses
	 * just written into views[] — not the inactive tail, which only aliases
	 * view 0 and would drag the centroid toward it now that a multiview
	 * session can report more views than it renders (multi-screen M3) — and
	 * VIEW's own pose in the same base is T_base_head. With one segment this
	 * is (L+R)/2 exactly as before; with several, the per-segment wrapper
	 * publishes it over every segment's active views
	 * (locate_publish_view_offset). So the offset is whatever makes
	 * `xrLocateSpace(VIEW, base) == centroid` true, for free, in every base.
	 * It is base-independent by the #1370 invariant, which is why publishing it
	 * from a locate in ANY base is sound - including a locate in VIEW itself,
	 * whose fixed point is the same vector.
	 *
	 * Skipped, leaving the previous value (identity for a session that never
	 * qualified), when:
	 *   - a rig is chained: the app has placed its OWN camera for that locate,
	 *     and VIEW must not flip-flop between rig and non-rig frames;
	 *   - any active view is display-plane-relative (the RAW classes, INV-6.1):
	 *     those poses are not in the base space at all, so no centroid of them
	 *     can be compared with VIEW;
	 *   - T_base_head has no valid pose: there is nothing to measure against.
	 */
	{
		const enum xrt_space_relation_flags need =
		    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
		const bool measurable = !rig_active && active_view_count > 0 && reported_view_count > 0 &&
		                        base_space_view_count >= active_view_count &&
		                        (T_base_head.relation_flags & need) == need;
		if (seg != NULL) {
			// One segment's locate: report, the wrapper publishes over
			// every segment's active views.
			if (seg->out != NULL) {
				seg->out->measurable = seg->out->measurable && measurable;
				seg->out->T_base_head = T_base_head;
			}
		} else if (measurable) {
			locate_publish_view_offset(sess, views,
			                           active_view_count < reported_view_count ? active_view_count
			                                                                   : reported_view_count,
			                           &T_base_head);
		}
	}

#ifdef OXR_HAVE_DXR_display_info
	if (sess->sys->inst->extensions.DXR_display_info) {
		// Derived per-frame tracking state (#441):
		//   isTracking = active_mode.has_tracking && dp.is_tracking
		// The active rendering mode's capability gates the DP value, so
		// untracked modes (and trackerless displays — every sim_display
		// mode) are always FALSE. This replaces the old fallback
		// heuristic that guessed TRUE for sim_display / IPC sessions.
		bool mode_has_tracking = false;
		struct xrt_device *et_head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (et_head != NULL && et_head->hmd != NULL &&
		    et_head->hmd->active_rendering_mode_index < et_head->rendering_mode_count) {
			uint32_t ami = et_head->hmd->active_rendering_mode_index;
			mode_has_tracking =
			    (et_head->rendering_modes[ami].mode_flags & XRT_RENDERING_MODE_FLAG_HAS_TRACKING) != 0;
		}
		bool is_tracking = mode_has_tracking && got_eye_positions && eye_pos.valid && eye_pos.is_tracking;
		// The answer came over IPC: the service already ORed this client's
		// other presenting DPs into it, with its own hand-over debounce.
		bool from_ipc = false;

		// IPC sessions (#441 Phase 2): the in-process eye-position getters
		// all miss (sess->xcn is an IPC proxy), so fetch the DP tracking
		// state over IPC. Consumed ONLY here — feeding these positions
		// into got_eye_positions would activate the client-side Kooima
		// path and double-apply window math on top of the
		// server-computed view poses (the Phase-0 multi-comp regression).
		// Skipped when the active mode is untracked: the result would be
		// FALSE either way, so don't pay the round-trip.
		if (!got_eye_positions && mode_has_tracking && !fixed_viewer && sess->sys->xsysc != NULL &&
		    sess->sys->xsysc->info.is_service_mode && !sess->is_d3d11_native_compositor &&
		    !sess->is_d3d12_native_compositor && !sess->is_gl_native_compositor &&
		    !sess->is_vk_native_compositor && !sess->is_metal_native_compositor &&
		    sess->sys->xsysc->xmcc == NULL) {
			struct xrt_eye_positions ipc_eyes;
			bool got = false;
			// N6 Part 1 (#2144): ask for the frame's displayTime — the
			// server samples this client's DP / ring at that instant.
			if (sess->xcn != NULL) {
				got = comp_ipc_client_compositor_get_predicted_eye_positions(
				    &sess->xcn->base, (int64_t)xdisplay_time, &ipc_eyes);
			} else {
				// Compositor-less sessions (#449): headless clients
				// like the WebXR bridge have no xcn — route the same
				// RPC through the IPC system-compositor proxy so
				// their derived isTracking (and the edge event) is
				// truthful instead of constant-FALSE.
				got = comp_ipc_client_system_compositor_get_predicted_eye_positions(
				    sess->sys->xsysc, (int64_t)xdisplay_time, &ipc_eyes);
			}
			if (got) {
				is_tracking = ipc_eyes.is_tracking;
				from_ipc = true;
				static bool logged_ipc_target = false;
				if (!logged_ipc_target) {
					logged_ipc_target = true;
					U_LOG_W("N6: IPC eye query at displayTime (now %+.1f ms): valid=%d tracking=%d",
					        (double)((int64_t)xdisplay_time - (int64_t)os_monotonic_get_ns()) / 1e6,
					        (int)ipc_eyes.valid, (int)ipc_eyes.is_tracking);
				}
			}
		}

		// ADR-047 Amendment 7: the session is tracked when ANY DP presenting
		// for it reports a viewer — its own (above) or another segment's
		// (oxr_session_locate_views counted them) — falling only after a
		// hand-over hold when more than one DP presents. A window on one
		// screen has no other DP: the pass-through, byte for byte. Advanced
		// only by the locate that owns the session-level side effects.
		//
		// XR_DXR_display_info v25: a fixed-viewer locate's views follow no
		// viewer, so it reports isTracking FALSE and leaves the session's
		// tracking state (the hand-over hold, the edge event below) to the
		// locates that do ask for a viewer — an app alternating the hint must
		// not see an eye-tracking event per toggle.
		const bool track_side_effects = (seg == NULL || seg->side_effects) && !fixed_viewer;
		if (fixed_viewer) {
			is_tracking = false;
		}
		if (track_side_effects) {
			if (!mode_has_tracking) {
				u_tracking_any_reset(&sess->tracking_any);
				is_tracking = false;
			} else {
				const bool own = is_tracking;
				const uint32_t others = from_ipc ? 0 : sess->locate_others_count;
				is_tracking =
				    u_tracking_any_update(&sess->tracking_any, os_monotonic_get_ns(), own,
				                          sess->locate_others_tracked, others, U_TRACKING_ANY_HOLD_NS);
				const bool via_other = is_tracking && !own;
				if (via_other != sess->tracking_via_other) {
					sess->tracking_via_other = via_other;
					U_LOG_W("session tracking: %s (ADR-047 Amendment 7; %u other presenting DP(s))",
					        via_other ? "tracked through another screen's display processor — the "
					                    "session's own screen sees no viewer"
					                  : "back to the session's own screen's display processor",
					        others);
				}
			}
		}

		XrViewEyeTrackingStateDXR *ets = OXR_GET_OUTPUT_FROM_CHAIN(
		    viewState, XR_TYPE_VIEW_EYE_TRACKING_STATE_DXR, XrViewEyeTrackingStateDXR);
		if (ets) {
			ets->activeMode = (XrEyeTrackingModeDXR)sess->eye_tracking_mode;
			ets->isTracking = is_tracking ? XR_TRUE : XR_FALSE;
		}

		// Edge-triggered XrEventDataEyeTrackingStateChangedDXR (#441) —
		// fires on DP tracking loss/recovery AND on mode switches
		// into/out of untracked modes. last_is_tracking == -1 means "no
		// sample yet": the first locate establishes the baseline
		// without firing (apps read the initial state from
		// XrViewEyeTrackingStateDXR).
		if (track_side_effects) {
			if (sess->last_is_tracking >= 0 && (sess->last_is_tracking != 0) != is_tracking) {
				oxr_event_push_XrEventDataEyeTrackingStateChanged(
				    log, sess, is_tracking ? XR_TRUE : XR_FALSE,
				    (XrEyeTrackingModeDXR)sess->eye_tracking_mode);
			}
			sess->last_is_tracking = is_tracking ? 1 : 0;
		}
	}
#endif // OXR_HAVE_DXR_display_info

	if (print) {
		oxr_log_slog(log, &slog);
	} else {
		oxr_slog_cancel(&slog);
	}

	return oxr_session_success_result(sess);
}


/*
 *
 * Multi-screen M3 (ADR-047 D3): per-segment views.
 *
 */

//! The compositor's segment table, when this session's compositor segments its
//! window (in-process Vulkan on desktop Linux and Windows, in-process D3D11 /
//! D3D12 on Windows, the D3D11 service for a Windows IPC session that enabled it — one
//! round trip, only on a box with two DP-backed screens). Everything else —
//! the other native compositors, every other service session — answers false
//! and keeps one view set.
static bool
locate_fetch_segment_metrics(struct oxr_session *sess, struct xrt_segment_metrics *out)
{
	memset(out, 0, sizeof(*out));
	if (oxr_session_is_ipc_client(sess)) {
		// ADR-047 Amendment 10 over IPC: the service computes this client's
		// effective table from where its window is and keeps it in the
		// client's shared memory; the per-screen segment table (Windows, two
		// DP-backed screens) still comes by message.
		const bool have_segs =
		    sess->seg_ipc && comp_ipc_client_compositor_get_segment_metrics(&sess->xcn->base, out);
		if (!have_segs) {
			memset(out, 0, sizeof(*out));
		}
		const bool have_table = comp_ipc_client_compositor_get_effective_table(&sess->xcn->base, &out->table);
		return have_segs || have_table;
	}
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->xcn != NULL && sess->is_vk_native_compositor) {
		return comp_vk_native_compositor_get_segment_metrics(&sess->xcn->base, out);
	}
#endif
#if defined(XRT_HAVE_D3D11_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	if (sess->xcn != NULL && sess->is_d3d11_native_compositor) {
		return comp_d3d11_compositor_get_segment_metrics(&sess->xcn->base, out);
	}
#endif
#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XRT_OS_MACOS)
	if (sess->xcn != NULL && sess->is_metal_native_compositor) {
		return comp_metal_compositor_get_segment_metrics(&sess->xcn->base, out);
	}
#endif
#if defined(XRT_HAVE_D3D12_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	if (sess->xcn != NULL && sess->is_d3d12_native_compositor) {
		return comp_d3d12_compositor_get_segment_metrics(&sess->xcn->base, out);
	}
#endif
#if defined(XRT_HAVE_GL_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	// Multi-screen M6/M3: the in-process OpenGL compositor on Windows.
	if (sess->xcn != NULL && sess->is_gl_native_compositor) {
		return comp_gl_compositor_get_segment_metrics(&sess->xcn->base, out);
	}
#endif
	(void)sess;
	return false;
}

/*!
 * ADR-047 Amendment 10: keep the table the compositor computed for this
 * window (@p m NULL / invalid = the head device's table). A change bumps the
 * session's table generation; oxr_session_poll tells the app.
 */
static void
locate_note_effective_table(struct oxr_session *sess, const struct xrt_segment_metrics *m)
{
	struct xrt_effective_mode_table next;
	memset(&next, 0, sizeof(next));
#ifdef OXR_HAVE_DXR_display_info
	if (m != NULL && m->table.valid && sess->sys->inst->extensions.DXR_display_info) {
		next = m->table;
	}
#else
	(void)m;
#endif
	if (memcmp(&next, &sess->eff_table, sizeof(next)) != 0) {
		const bool size_moved =
		    next.valid != sess->eff_table.valid ||
		    (next.valid && (memcmp(next.slot, sess->eff_table.slot, sizeof(next.slot)) != 0));
		sess->eff_table = next;
		if (size_moved) {
			sess->eff_table_gen++;
		}
	}
}

//! The compositor's segment table (see locate_fetch_segment_metrics), and the effective table it carries.
static bool
locate_get_segment_metrics(struct oxr_session *sess, struct xrt_segment_metrics *out)
{
	const bool ok = locate_fetch_segment_metrics(sess, out);
	locate_note_effective_table(sess, ok ? out : NULL);
	return ok && out->count > 0;
}

/*!
 * Can this locate be split per segment? Per-segment views are a display-centric
 * notion: each segment is a canvas the eye looks through. A camera-centric
 * locate (a chained XrCameraRigDXR, or the qwerty camera synthesis of a
 * runtime-window session) frames a fixed-FOV camera on the whole window and has
 * no per-canvas meaning, and a zone-scoped locate already names its own canvas;
 * both keep one view set (the compositor then crops it per segment, as in M2).
 */
static bool
locate_can_split(struct oxr_session *sess, const XrViewLocateInfo *info)
{
#ifdef OXR_HAVE_DXR_display_zones
	if (sess->sys->inst->extensions.DXR_display_zones &&
	    OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_DISPLAY_ZONE_DXR, XrDisplayZoneDXR) != NULL) {
		return false;
	}
#endif
#ifdef OXR_HAVE_DXR_view_rig
	if (sess->sys->inst->extensions.DXR_view_rig) {
		if (OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_CAMERA_RIG_DXR, XrCameraRigDXR) != NULL) {
			return false;
		}
		if (OXR_GET_INPUT_FROM_CHAIN(info, XR_TYPE_DISPLAY_RIG_DXR, XrDisplayRigDXR) != NULL) {
			return true;
		}
	}
#else
	(void)info;
#endif
#ifdef XRT_BUILD_DRIVER_QWERTY
	if (!sess->has_external_window) {
		struct qwerty_view_state vs = {0};
		if (qwerty_get_view_state(sess->sys->xsysd->xdevs, sess->sys->xsysd->xdev_count, &vs) &&
		    vs.camera_mode) {
			return false;
		}
	}
#endif
	return true;
}

/*!
 * ADR-047 Amendment 7: note, for the side-effects locate, whether any segment
 * other than the one it takes its eyes from has a DP reporting a viewer.
 * @p own is that segment's index, or -1 for "the primary segment" (a locate
 * without an override uses the session's own DP, which serves the primary).
 * A segment counts when its DP answered (`have_eyes`); a flat-2D segment has
 * no DP and does not.
 */
static void
locate_note_others_tracking(struct oxr_session *sess, const struct xrt_segment_metrics *m, int32_t own)
{
	sess->locate_others_tracked = false;
	sess->locate_others_count = 0;
	for (uint32_t k = 0; k < m->count && k < XRT_MAX_SEGMENTS; k++) {
		const struct xrt_segment_metric *s = &m->seg[k];
		if ((own >= 0 && (int32_t)k == own) || (own < 0 && s->is_primary) || !s->have_eyes) {
			continue;
		}
		sess->locate_others_count++;
		if (u_tracking_dp_viewer_present(&s->eyes)) {
			sess->locate_others_tracked = true;
		}
	}
}

//! Segment @p i of @p m as a locate override (see struct oxr_locate_segment).
static void
locate_segment_override(const struct xrt_segment_metrics *m,
                        const struct oxr_segment_layout *l,
                        uint32_t i,
                        uint32_t views_needed,
                        struct oxr_locate_segment *o)
{
	memset(o, 0, sizeof(*o));
	const struct xrt_segment_metric *s = &m->seg[i];
	oxr_segment_views_window_metrics(m, l, i, &o->wm);

	float dx = 0.0f, dy = 0.0f;
	oxr_segment_views_own_to_ref(l, i, &dx, &dy);
	o->eye_dx = dx;
	o->eye_dy = dy;
	o->nominal_y_m = s->nominal_viewer_y_m;
	o->nominal_z_m = s->nominal_viewer_z_m;

	// The screen's DP eyes whenever it reports a valid set covering the
	// segment's views (tracked or not, exactly like the single-screen path);
	// else the screen's nominal viewer.
	o->have_eyes = oxr_segment_views_segment_eyes(s, dx, dy, views_needed, &o->eyes);
	o->screen_id = s->screen_id;

	o->rig_dx = l->seg[i].ref_cx - l->window_ref_cx;
	o->rig_dy = l->seg[i].ref_cy - l->window_ref_cy;
	o->vdh_scale = oxr_segment_views_vdh_scale(l, i);
}

static void
locate_fill_bindings(struct oxr_session *sess, XrViewState *viewState, const struct xrt_segment_view_routing *r)
{
#ifdef OXR_HAVE_DXR_display_info
	if (!sess->sys->inst->extensions.DXR_display_info) {
		return;
	}
	XrViewDisplayBindingsDXR *vb =
	    OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_VIEW_DISPLAY_BINDINGS_DXR, XrViewDisplayBindingsDXR);
	if (vb == NULL) {
		return;
	}
	vb->bindingCountOutput = r->count;
	if (vb->bindingCapacityInput < r->count || vb->bindings == NULL) {
		return; // count query, or too small: the count only (the views are still located)
	}
	for (uint32_t k = 0; k < r->count; k++) {
		XrViewDisplayBindingDXR *b = &vb->bindings[k];
		b->displayId = r->screen_id[k];
		b->segmentRect =
		    (XrRect2Di){{r->rect[k].offset.w, r->rect[k].offset.h}, {r->rect[k].extent.w, r->rect[k].extent.h}};
		b->firstView = r->first_view[k];
		b->viewCount = r->view_count[k];
	}
#else
	(void)sess;
	(void)viewState;
	(void)r;
#endif
}

//! One INFO line per change of the per-segment view layout (never per frame).
static void
locate_log_route_change(struct oxr_session *sess, const struct xrt_segment_view_routing *r)
{
	if (memcmp(r, &sess->seg_route_logged, sizeof(*r)) == 0) {
		return;
	}
	sess->seg_route_logged = *r;
	if (r->count == 0) {
		U_LOG_I("per-segment views: off — one view set for the whole window");
		return;
	}
	char buf[512];
	int n = 0;
	for (uint32_t k = 0; k < r->count && n >= 0 && (size_t)n < sizeof(buf); k++) {
		n += snprintf(buf + n, sizeof(buf) - (size_t)n,
		              "%s[%u] display 0x%016llx views %u..%u canvas %d,%d %dx%d", k > 0 ? "; " : "", k,
		              (unsigned long long)r->screen_id[k], r->first_view[k],
		              r->first_view[k] + r->view_count[k] - 1, r->rect[k].offset.w, r->rect[k].offset.h,
		              r->rect[k].extent.w, r->rect[k].extent.h);
	}
	U_LOG_I("per-segment views: %u segment(s): %s", r->count, buf);
}

void
oxr_session_take_segment_view_routing(struct oxr_session *sess, struct xrt_segment_view_routing *out)
{
	oxr_segment_views_route_take(&sess->seg_route, out);
	locate_log_route_change(sess, out);
}

XrResult
oxr_session_locate_views(struct oxr_logger *log,
                         struct oxr_session *sess,
                         const XrViewLocateInfo *viewLocateInfo,
                         uint32_t weave_window_id,
                         XrViewState *viewState,
                         uint32_t viewCapacityInput,
                         uint32_t *viewCountOutput,
                         XrView *views)
{
	struct xrt_segment_metrics m;
	struct xrt_device *xdev = GET_XDEV_BY_ROLE(sess->sys, head);
	// ADR-047 Amendment 7: no other presenting DP unless the table says so.
	sess->locate_others_tracked = false;
	sess->locate_others_count = 0;

	// XR_DXR_display_info v25: record the hint for the runtime's own per-frame
	// locate, and hand it to the service BEFORE any IPC query below (the
	// segment table included) so this locate posts no viewer demand there.
	const bool fixed_viewer = locate_wants_fixed_viewer(sess, viewLocateInfo);
	sess->locate_fixed_viewer = fixed_viewer;
	locate_sync_fixed_viewer_ipc(sess, fixed_viewer);

	// A weave window (ADR-067) is framed by the service, screen included: the
	// session's segment table is another window's.
	if (weave_window_id != 0 || xdev == NULL || xdev->hmd == NULL || !locate_get_segment_metrics(sess, &m)) {
		// The window is on one screen (or nothing segments it): the
		// single-screen path, byte for byte.
		XrResult ret = locate_views_one(log, sess, viewLocateInfo, weave_window_id, viewState,
		                                viewCapacityInput, viewCountOutput, views, NULL);
		if (viewCapacityInput > 0 && ret == XR_SUCCESS) {
			// One view set: no bindings. The frame's routing record is
			// NOT touched — only a splitting locate writes it.
			const struct xrt_segment_view_routing none = {0};
			locate_fill_bindings(sess, viewState, &none);
		}
		return ret;
	}

	// ADR-054 N6 Part 2, per screen: a segment on a screen the arbitration
	// routed to a viewer-tracking provider (its own DP does not track and
	// declared EXTERNAL_OK) takes the provider's eyes, mapped into THAT
	// screen's display space; a tracking DP keeps its own. In-process only:
	// over IPC (`seg_ipc`) the service spliced the table it sent.
	if (fixed_viewer) {
		// XR_DXR_display_info v25: every segment is framed for its screen's
		// nominal viewer — no DP eyes, and no provider asked (the service
		// already left its table unspliced for this client).
		for (uint32_t i = 0; i < m.count && i < XRT_MAX_SEGMENTS; i++) {
			m.seg[i].have_eyes = false;
		}
	} else if (!sess->seg_ipc) {
		struct xrt_viewer_tracking *vt = sess->sys->xsysd != NULL ? sess->sys->xsysd->viewer_tracking : NULL;
		const int64_t t =
		    (int64_t)time_state_ts_to_monotonic_ns(sess->sys->inst->timekeeping, viewLocateInfo->displayTime);
		for (uint32_t i = 0; vt != NULL && i < m.count && i < XRT_MAX_SEGMENTS; i++) {
			if (xrt_viewer_tracking_override_eyes_mode(vt, m.seg[i].screen_id,
			                                           sess->hardware_display_3d ? XRT_VIEWER_MODE_3D
			                                                                     : XRT_VIEWER_MODE_2D,
			                                           t, &m.seg[i].eyes, m.seg[i].have_eyes)) {
				m.seg[i].have_eyes = true;
			}
		}
	}
	// #2619: each segment's eye count came from its DP (or the service's
	// table, or a provider); clamp it before anything indexes with it.
	for (uint32_t i = 0; i < m.count && i < XRT_MAX_SEGMENTS; i++) {
		oxr_session_clamp_eye_count(&m.seg[i].eyes);
	}

	const uint32_t mj = oxr_segment_views_majority(&m);
	// Every locate below that takes the session's own DP (no override) uses
	// the primary segment's eyes; every override locate publishing the side
	// effects uses the majority's. Count the OTHER segments' DPs for each.
	locate_note_others_tracking(sess, &m, -1);
	bool is_multiview = false;
#ifdef OXR_HAVE_DXR_display_info
	is_multiview = sess->view_config_type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR;
#endif

	/*
	 * PRIMARY_STEREO (and MONO): the app submits a fixed view set, so the
	 * window keeps ONE — framed from the screen holding most of the window
	 * (its eyes, the window relative to it). The compositor crops that set
	 * per segment, each woven by its own screen's DP or flat 2D (M2). When
	 * the majority is the primary screen this IS the single-screen path.
	 */
	// An app that cannot learn the per-segment sum (no XrViewActivityStateDXR,
	// no XrViewDisplayBindingsDXR on this call) renders ONE set: it keeps the
	// one-set path too (oxr_segment_views_can_split).
	bool chained_activity = false;
	bool chained_bindings = false;
#ifdef OXR_HAVE_DXR_display_info
	if (sess->sys->inst->extensions.DXR_display_info && viewState != NULL) {
		chained_activity = OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_VIEW_ACTIVITY_STATE_DXR,
		                                             XrViewActivityStateDXR) != NULL;
		chained_bindings = OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_VIEW_DISPLAY_BINDINGS_DXR,
		                                             XrViewDisplayBindingsDXR) != NULL;
	}
#endif
	// Latched per session: once the app chained either struct it is aware,
	// so a call that chains neither does not flip the split.
	bool can_split;
	if (sess->locate_internal) {
		// The runtime's own locate chains nothing (and no rig / zone): it
		// takes the app's last decision, so its cameras are the app's views.
		can_split = sess->app_locate_can_split;
	} else {
		const bool aware =
		    oxr_segment_views_aware_latch(&sess->segment_views_aware, chained_activity, chained_bindings);
		const bool rig_allows = is_multiview && locate_can_split(sess, viewLocateInfo);
		can_split = oxr_segment_views_can_split(is_multiview, rig_allows, aware, false);
		sess->app_locate_can_split = can_split;
	}
	const bool rig_allows = is_multiview && !sess->locate_internal && locate_can_split(sess, viewLocateInfo);
	if (is_multiview && rig_allows && !can_split && m.count > 1 && !sess->warned_split_needs_activity) {
		sess->warned_split_needs_activity = true;
		U_LOG_W(
		    "per-segment views: the window spans %u screens but this app chains neither "
		    "XrViewActivityStateDXR nor XrViewDisplayBindingsDXR on xrLocateViews, so it cannot render "
		    "one view set per screen — one view set for the whole window, framed from the screen "
		    "holding most of it and cropped per screen (ADR-047 M2). Logged once.",
		    m.count);
	}
	if (!can_split) {
		XrResult ret;
		if (m.seg[mj].is_primary) {
			ret = locate_views_one(log, sess, viewLocateInfo, 0, viewState, viewCapacityInput,
			                       viewCountOutput, views, NULL);
		} else {
			struct oxr_locate_segment o;
			memset(&o, 0, sizeof(o));
			oxr_segment_views_whole_window_metrics(&m, mj, &o.wm);
			const struct xrt_segment_metric *s = &m.seg[mj];
			o.nominal_y_m = s->nominal_viewer_y_m;
			o.nominal_z_m = s->nominal_viewer_z_m;
			o.have_eyes = oxr_segment_views_segment_eyes(s, 0.0f, 0.0f, 2, &o.eyes);
			o.screen_id = s->screen_id;
			o.side_effects = true;
			if (o.wm.valid) {
				locate_note_others_tracking(sess, &m, (int32_t)mj);
			}
			struct oxr_locate_segment_out so = {.measurable = true};
			o.out = &so;
			ret = locate_views_one(log, sess, viewLocateInfo, 0, viewState, viewCapacityInput,
			                       viewCountOutput, views, o.wm.valid ? &o : NULL);
			if (ret == XR_SUCCESS && viewCapacityInput > 0 && o.wm.valid && so.measurable) {
				// #1502 over the ACTIVE views of this one set.
				uint32_t n = sess->view_config_view_count != 0 ? sess->view_config_view_count : 2;
				if (xdev->hmd->active_rendering_mode_index < xdev->rendering_mode_count &&
				    xdev->rendering_modes[xdev->hmd->active_rendering_mode_index].view_count < n) {
					n = xdev->rendering_modes[xdev->hmd->active_rendering_mode_index].view_count;
				}
				locate_publish_view_offset(sess, views, n, &so.T_base_head);
			}
		}
		if (viewCapacityInput > 0 && ret == XR_SUCCESS) {
			// One view set: no bindings. The frame's routing record is
			// NOT touched — only a splitting locate writes it.
			const struct xrt_segment_view_routing none = {0};
			locate_fill_bindings(sess, viewState, &none);
		}
		return ret;
	}

	/*
	 * PRIMARY_MULTIVIEW_DXR: one view set per segment, contiguous, in table
	 * order (left to right). Per segment: that screen's eyes, Kooima with the
	 * segment (relative to its own screen) as the canvas, the active mode's
	 * view count (the mode is session-wide in M3).
	 */
	const uint32_t dev_views = xdev->hmd->view_count;
	uint32_t active = dev_views;
	if (xdev->hmd->active_rendering_mode_index < xdev->rendering_mode_count) {
		active = xdev->rendering_modes[xdev->hmd->active_rendering_mode_index].view_count;
	}
	if (active == 0 || active > dev_views) {
		active = dev_views;
	}
	uint32_t reported = sess->view_config_view_count != 0 ? sess->view_config_view_count : dev_views;
	const uint32_t reported_cap = oxr_segment_views_multiview_count(dev_views, sess->sys->multiview_set_capacity);
	if (reported > reported_cap) {
		reported = reported_cap;
	}

	struct oxr_segment_layout l;
	uint32_t first[XRT_MAX_SEGMENTS] = {0};
	uint32_t cnt[XRT_MAX_SEGMENTS] = {0};
	uint32_t total = 0;
	// The system's set capacity is the contract the app sized for: never
	// hand out more view sets than it advertised.
	if (m.count <= XRT_MAX_SEGMENTS && m.count <= sess->sys->multiview_set_capacity &&
	    oxr_segment_views_layout(&m, &l)) {
		total = oxr_segment_views_assign(m.count, active, reported, first, cnt);
	}
	{
		// Change-only diagnostic: the inputs of the split decision, so a
		// window that is woven per segment but located as one view set can
		// be explained from the log (a screen of unknown size, a capacity
		// of 1, more segments than sets). Never per frame.
		static uint32_t last_sig = 0;
		const uint32_t sig = (m.count << 28) ^ (total << 20) ^ (active << 12) ^ (reported << 4) ^
		                     (uint32_t)sess->sys->multiview_set_capacity;
		if (sig != last_sig) {
			last_sig = sig;
			U_LOG_W("per-segment views: segments=%u capacity=%u active=%u reported=%u -> total=%u; "
			        "[0] %.3fx%.3f m desk %ux%u win %dx%d; [1] %.3fx%.3f m desk %ux%u win %dx%d",
			        m.count, sess->sys->multiview_set_capacity, active, reported, total, m.seg[0].screen_width_m,
			        m.seg[0].screen_height_m, m.seg[0].screen_desktop_width, m.seg[0].screen_desktop_height,
			        m.seg[0].window_rect.extent.w, m.seg[0].window_rect.extent.h, m.seg[1].screen_width_m,
			        m.seg[1].screen_height_m, m.seg[1].screen_desktop_width, m.seg[1].screen_desktop_height,
			        m.seg[1].window_rect.extent.w, m.seg[1].window_rect.extent.h);
		}
	}
	if (total == 0) {
		// More segments than view sets, or a screen of unknown size: one
		// view set for the whole window (the M2 crop path).
		XrResult ret = locate_views_one(log, sess, viewLocateInfo, 0, viewState, viewCapacityInput,
		                                viewCountOutput, views, NULL);
		if (viewCapacityInput > 0 && ret == XR_SUCCESS) {
			// One view set: no bindings. The frame's routing record is
			// NOT touched — only a splitting locate writes it.
			const struct xrt_segment_view_routing none = {0};
			locate_fill_bindings(sess, viewState, &none);
		}
		return ret;
	}

	// Two-call handling: the same count the single path reports.
	if (viewCountOutput != NULL) {
		*viewCountOutput = reported;
	}
	if (viewCapacityInput == 0) {
		return oxr_session_success_result(sess);
	}
	if (viewCapacityInput < reported) {
		return oxr_error(log, XR_ERROR_SIZE_INSUFFICIENT, "(viewCapacityInput == %u) need %u",
		                 viewCapacityInput, reported);
	}

	// Majority last: its locate is the one that writes the app's chained
	// outputs (raw block, depth budget, tracking state) and the session-level
	// side effects; the others locate into a bare XrViewState.
	locate_note_others_tracking(sess, &m, (int32_t)mj);
	XrViewStateFlags flags = 0;
	bool first_flags = true;
	struct oxr_locate_segment_out seg_out = {.measurable = true};
	for (uint32_t pass = 0; pass < 2; pass++) {
		for (uint32_t k = 0; k < m.count; k++) {
			if ((k == mj) != (pass == 1)) {
				continue;
			}
			struct oxr_locate_segment o;
			locate_segment_override(&m, &l, k, cnt[k], &o);
			o.view_count = cnt[k];
			o.side_effects = (k == mj);
			o.out = &seg_out;
			o.skip_cursor_depth = true;

			XrView tmp[XRT_MAX_VIEWS];
			for (uint32_t v = 0; v < XRT_MAX_VIEWS; v++) {
				tmp[v] = (XrView){.type = XR_TYPE_VIEW, .next = NULL};
			}
			XrViewState bare = {.type = XR_TYPE_VIEW_STATE, .next = NULL};
			XrViewState *vs = (k == mj) ? viewState : &bare;
			uint32_t n = 0;
			XrResult ret = locate_views_one(log, sess, viewLocateInfo, 0, vs, XRT_MAX_VIEWS, &n, tmp, &o);
			if (ret != XR_SUCCESS) {
				return ret;
			}
			for (uint32_t v = 0; v < cnt[k] && first[k] + v < reported; v++) {
				views[first[k] + v].pose = tmp[v].pose;
				views[first[k] + v].fov = tmp[v].fov;
			}
			flags = first_flags ? vs->viewStateFlags : (flags & vs->viewStateFlags);
			first_flags = false;
		}
	}
	viewState->viewStateFlags = flags;

	// #1502: VIEW is the centroid of every segment's ACTIVE views.
	if (seg_out.measurable) {
		locate_publish_view_offset(sess, views, total, &seg_out.T_base_head);
	}

	// The inactive tail aliases view 0, exactly as the single path does (ADR-041).
	for (uint32_t i = total; i < reported; i++) {
		const uint32_t src = oxr_segment_views_alias_source(i, total);
		views[i].pose = views[src].pose;
		views[i].fov = views[src].fov;
	}

#ifdef OXR_HAVE_DXR_display_info
	if (sess->sys->inst->extensions.DXR_display_info) {
		XrViewActivityStateDXR *act =
		    OXR_GET_OUTPUT_FROM_CHAIN(viewState, XR_TYPE_VIEW_ACTIVITY_STATE_DXR, XrViewActivityStateDXR);
		if (act != NULL) {
			act->activeViewCount = total; // the sum over segments
		}
	}
#endif

	struct xrt_segment_view_routing route;
	memset(&route, 0, sizeof(route));
	route.count = m.count;
	route.canvas = m.canvas;
	for (uint32_t k = 0; k < m.count; k++) {
		route.screen_id[k] = m.seg[k].screen_id;
		route.rect[k] = m.seg[k].window_rect;
		route.first_view[k] = first[k];
		route.view_count[k] = cnt[k];
	}

#ifdef OXR_HAVE_DXR_cursor_depth
	// XR_DXR_cursor_depth (ADR-046): one placement for the frame, from the
	// view set of the segment under the pointer - its own screen's eyes and
	// canvas - so the cursor is drawn on whichever screen the pointer is on.
	if (sess->sys->inst->extensions.DXR_cursor_depth) {
		struct oxr_cursor_segment cs = {0};
		const XrCursorDepthHintDXR *hint =
		    OXR_GET_INPUT_FROM_CHAIN(viewLocateInfo, XR_TYPE_CURSOR_DEPTH_HINT_DXR, XrCursorDepthHintDXR);
		uint32_t k = 0;
		if (hint != NULL &&
		    oxr_segment_views_cursor_segment(&route, hint->cursorUV.x, hint->cursorUV.y, &k, &cs.u, &cs.v)) {
			cs.held = true;
			cs.first_view = first[k];
			cs.view_count = cnt[k];
			cs.rect = route.rect[k];
			cs.canvas = route.canvas;
		}
		oxr_session_fill_cursor_depth(sess, viewLocateInfo, viewState, cs.held ? &views[cs.first_view] : views,
		                              cs.held ? cs.view_count : 0, &cs);
	}
#endif

	oxr_segment_views_route_record(&sess->seg_route, &route);
	locate_fill_bindings(sess, viewState, &route);
	return oxr_session_success_result(sess);
}

/*
 * #1580 — the frame's per-view cameras, for the compositor.
 *
 * WHY THIS EXISTS. A compositor cannot re-derive the view the app was handed.
 * `oxr_session_locate_views` above resolves the frustum from session state that
 * never reaches the compositor: a chained XR_DXR_view_rig descriptor, or — for
 * every runtime-window session on a box with the qwerty driver built in, which
 * is what an in-process hosted app is — the qwerty debug rig synthesised at
 * `active_rig = &qwerty_rig` (see the block above, ~line 2408). qwerty defaults
 * to `camera_mode = true` (qwerty_device.c `qs->camera_mode = true`), so the
 * CAMERA-centric branch runs: a FIXED half_tan_vfov with the eye displacement
 * times the convergence as shear. That frustum is not the panel's Kooima
 * frustum and does not even depend on the nominal viewer distance. Re-deriving
 * it from the DP eye and the canvas metres — which is all a compositor has —
 * cannot reproduce it.
 *
 * SPACE (#1594 / #1607). The cameras come back in the head device's
 * TRACKING-ORIGIN ("root") frame — the one frame every layer pose in the frame
 * is expressed in since #1607 deleted handle_space()'s VIEW special case. That
 * is achieved by locating the views in a stack VIEW space and then running each
 * located pose through `oxr_session_layer_pose_in_compositor_frame()`, i.e.
 * THE function handle_space() forwards to, with THE same stack VIEW space. So
 * "the camera for view i" is literally "handle_space() of a VIEW-space quad at
 * the view origin": the two cannot disagree about their frame, because there is
 * only one implementation to disagree with.
 *
 * What this replaced was `math_pose_transform(view_offset, views[i].pose)` —
 * the old head-relative composition, deliberately matching the pre-#1607 VIEW
 * branch. Composing `oxr_space_ref_offset` here on TOP of the generic locate
 * would double it (the locate already applies it as its base offset), so the
 * explicit composition is gone, not merely extended.
 *
 * NO SIDE EFFECTS. `oxr_session_locate_views` publishes the #1502 VIEW-space
 * offset as a side effect of running. This call snapshots that offset first and
 * restores it BEFORE the conversion below — so the conversion's locate reads
 * exactly the offset the app's own `xrLocateViews` published, which is the same
 * value `handle_space()` reads later in the same frame, and `xrEndFrame` leaves
 * the published value untouched. Still needed after #1607: the offset is no
 * longer composed by hand here, but it is still the base offset the locate
 * applies. `xrLocateViews` itself is untouched: this is a second caller of it,
 * not a change to it.
 *
 * SIDE-EFFECT AUDIT (asked of #1580 on 2026-09-20: can this second locate per
 * frame perturb what the app's own `xrLocateViews` returns?). Every PERSISTENT
 * write inside `oxr_session_locate_views`:
 *   - the #1502 VIEW-offset publish (:3601) — snapshotted and restored here;
 *   - `sess->display_zones.{warned_bad_locate_rect,located_count,
 *     located_next_slot}` (:2442-2463) — gated on a chained XrDisplayZoneDXR,
 *     and this locate chains NOTHING, so the ring is never rotated;
 *   - `sess->last_is_tracking` + the #441 eye-tracking event (:3663-3672) —
 *     edge-triggered, so the event still fires exactly once with the correct
 *     value; only its timing moves at most one frame earlier. No output struct
 *     is chained here, so XrViewEyeTrackingStateDXR is untouched;
 *   - static log counters / `warned_*` flags — throttling only;
 *   - `qwerty_get_tracked_pose()` (qwerty_device.c:347) — genuinely stateful:
 *     time-based integration plus CONSUME-ONCE mouse deltas. An extra poll
 *     delivers the accumulated mouse-look one frame earlier and splits that
 *     frame's dt in two; magnitudes are preserved (nothing double-applies or
 *     scales), and it is qwerty-only, so it cannot move a sim rig's eye
 *     geometry.
 * None of these changes the pose or FOV a subsequent `xrLocateViews` reports.
 * The 0.1422 VIEW eye_y on the 4-view sim rig is NOT from here: it is the
 * intended #1502 centroid, computed at :3582-3601 over the views just written
 * (the spec's "centroid of the view origins"), and equals (0.0953 + 0.1890)/2
 * for that rig exactly.
 *
 * The base space is a STACK `oxr_space`, not a handle: `oxr_session_locate_views`
 * reaches into `baseSpc` only through `oxr_space_locate_device()` (which reads
 * `space_type`, `pose` and `sess`) and the debug pretty-printer (same three), so
 * no handle registration, ref-count or destroy is involved.
 */
XrResult
oxr_session_frame_view_cameras(struct oxr_logger *log,
                               struct oxr_session *sess,
                               XrTime display_time,
                               uint32_t *out_count,
                               struct xrt_frame_view_camera *out_cameras)
{
	if (sess == NULL || out_count == NULL || out_cameras == NULL) {
		return XR_ERROR_VALIDATION_FAILURE;
	}
	*out_count = 0;

	/*
	 * KNOWN GAP, deliberately reported as "no cameras" rather than as a
	 * wrong one. An XR_DXR_view_rig descriptor drives the view math only on
	 * the locate that CHAINS it (view_rig_update_from_chain returns NONE and
	 * touches nothing when nothing is chained), and this locate chains
	 * nothing — so for a session that has ever chained a rig, the cameras
	 * below would be computed without it and would NOT be what the app was
	 * handed. Bail out and let the compositor fall back.
	 *
	 * In practice a rig app submits a projection layer, which outranks these
	 * cameras anyway (the tile IS its frustum), so this costs nothing today.
	 * Closing it properly means re-chaining sess->view_rig here as a
	 * descriptor, which is a follow-up.
	 */
	if (sess->view_rig.type != OXR_VIEW_RIG_NONE) {
		return XR_SUCCESS;
	}

	// The VIEW-space offset the app's own locate published. Snapshot before,
	// restore after: this call must not move it.
	struct xrt_pose view_offset = XRT_POSE_IDENTITY;
	oxr_session_get_view_space_offset(sess, &view_offset);

	struct oxr_space view_space = {0};
	view_space.sess = sess;
	view_space.pose = (struct xrt_pose)XRT_POSE_IDENTITY;
	view_space.space_type = OXR_SPACE_TYPE_REFERENCE_VIEW;

	XrViewLocateInfo info = {
	    .type = XR_TYPE_VIEW_LOCATE_INFO,
	    .next = NULL,
	    .viewConfigurationType = sess->view_config_type,
	    .displayTime = display_time,
	    .space = XRT_CAST_PTR_TO_OXR_HANDLE(XrSpace, &view_space),
	};
#ifdef OXR_HAVE_DXR_display_info
	// XR_DXR_display_info v25: the app's views were framed for the nominal
	// viewer, so these cameras are too — and this locate must not be the one
	// that starts a viewer-tracking provider the app's own locates withheld.
	const XrViewLocateFixedViewerDXR fixed_viewer = {
	    .type = XR_TYPE_VIEW_LOCATE_FIXED_VIEWER_DXR,
	    .next = NULL,
	    .fixedViewer = XR_TRUE,
	};
	if (sess->locate_fixed_viewer) {
		info.next = &fixed_viewer;
	}
#endif

	XrViewState view_state = {.type = XR_TYPE_VIEW_STATE, .next = NULL};
	XrView views[XRT_MAX_VIEWS];
	for (uint32_t i = 0; i < XRT_MAX_VIEWS; i++) {
		views[i] = (XrView){.type = XR_TYPE_VIEW, .next = NULL};
	}

	// Multi-screen M3: the per-segment view routing the app's own locate
	// recorded is what this frame's projection layer was rendered against;
	// this internal locate (which chains nothing) must not replace it.
	const struct xrt_segment_view_routing route = sess->seg_route;
	const struct xrt_segment_view_routing route_logged = sess->seg_route_logged;

	uint32_t count = 0;
	// The app's last split decision, not one taken from this chain-less
	// locate: per-segment view sets when the app took them, one set when it
	// did not (oxr_objects.h app_locate_can_split).
	sess->locate_internal = true;
	XrResult ret = oxr_session_locate_views(log, sess, &info, 0, &view_state, XRT_MAX_VIEWS, &count, views);
	sess->locate_internal = false;

	// Undo the #1502 publish this locate performed — BEFORE the conversion
	// loop below, whose locate reads the offset back as its base offset. The
	// app's published value is what handle_space() will read for this frame's
	// VIEW layers, so the camera must read the same one.
	oxr_session_set_view_space_offset(sess, &view_offset);
	sess->seg_route = route;
	sess->seg_route_logged = route_logged;

	if (ret != XR_SUCCESS) {
		return ret;
	}

	const XrViewStateFlags need = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
	if ((view_state.viewStateFlags & need) != need) {
		// Warm-up / tracking-less frame. Nothing to report; the caller
		// leaves cameras_valid false and the compositor falls back.
		return XR_SUCCESS;
	}

	if (count > XRT_MAX_VIEWS) {
		count = XRT_MAX_VIEWS;
	}

	for (uint32_t i = 0; i < count; i++) {
		// VIEW-relative -> ROOT, through the SAME function handle_space()
		// forwards to, with the SAME stack VIEW space (#1594/#1607). No
		// offset is composed here: the locate inside applies
		// oxr_space_ref_offset() as its base offset already.
		union {
			XrPosef oxr;
			struct xrt_pose xrt;
		} p = {views[i].pose};
		union {
			XrFovf oxr;
			struct xrt_fov xrt;
		} f = {views[i].fov};

		struct xrt_pose in_view = p.xrt;
		if (!oxr_session_layer_pose_in_compositor_frame(log, sess, &view_space, &in_view, display_time,
		                                               &out_cameras[i].pose)) {
			// Defensive: unreachable for a VIEW space today, because
			// the VIEW leg of the conversion degrades to the
			// pre-#1594 head-relative composition (behind its own
			// once-latched warning) instead of failing — which is
			// also what this frame's VIEW layers will do, so the
			// camera still matches them. If that ever changes,
			// report NO cameras rather than a camera in a frame the
			// layers are not in.
			*out_count = 0;
			return XR_SUCCESS;
		}
		out_cameras[i].fov = f.xrt;
	}

	*out_count = count;
	return XR_SUCCESS;
}

static double
ns_to_ms(int64_t ns)
{
	double ms = ((double)ns) * 1. / 1000. * 1. / 1000.;
	return ms;
}

static double
ts_ms(struct oxr_session *sess)
{
	timepoint_ns now = time_state_get_now(sess->sys->inst->timekeeping);
	int64_t monotonic = time_state_ts_to_monotonic_ns(sess->sys->inst->timekeeping, now);
	return ns_to_ms(monotonic);
}

static XrResult
do_wait_frame_and_checks(struct oxr_logger *log,
                         struct oxr_session *sess,
                         int64_t *out_frame_id,
                         int64_t *out_predicted_display_time,
                         int64_t *out_predicted_display_period,
                         XrTime *out_converted_time)
{
	assert(sess->compositor != NULL);

	int64_t frame_id = -1;
	int64_t predicted_display_time = 0;
	int64_t predicted_display_period = 0;

	xrt_result_t xret = xrt_comp_wait_frame( //
	    sess->compositor,                    // compositor
	    &frame_id,                           // out_frame_id
	    &predicted_display_time,             // out_predicted_display_time
	    &predicted_display_period);          // out_predicted_display_period

	// #999: the runtime's own window was closed (ESC / X / Alt+F4) on an
	// in-process native-compositor session. Not a failure of the session —
	// arm the graceful exit for the next xrPollEvent (which takes the app to
	// STOPPING → xrEndSession → EXITING) and fail only THIS frame, exactly
	// like the out-of-process path does via frame_id = -1. Must not fall into
	// OXR_CHECK_XRET: it would flag the session lost, and then the app could
	// no longer poll the event, end the session, or exit on its own terms.
	if (xret == XRT_ERROR_COMPOSITOR_WINDOW_CLOSED) {
		if (!sess->runtime_exit_pending) {
			sess->runtime_exit_pending = true;
			oxr_warn(log, "Runtime window closed — exiting the session");
		}
		// Quiet after the first frame: the app keeps calling xrWaitFrame
		// until it has drained the event and ended the session.
		return XR_ERROR_RUNTIME_FAILURE;
	}
	// A removed or reset presenting device, unlike the closed window, IS a lost
	// session: OXR_CHECK_XRET maps it (oxr_session_device_lost).
	OXR_CHECK_XRET(log, sess, xret, xrt_comp_wait_frame);

	if (frame_id < 0) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Got a negative frame id '%" PRIi64 "'", frame_id);
	}

	if ((int64_t)predicted_display_time <= 0) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Got a negative display time '%" PRIi64 "'",
		                 (int64_t)predicted_display_time);
	}

	XrTime converted_time = time_state_monotonic_to_ts_ns(sess->sys->inst->timekeeping, predicted_display_time);
	if (converted_time <= 0) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Got '%" PRIi64 "' from time_state_monotonic_to_ts_ns",
		                 converted_time);
	}

	*out_frame_id = frame_id;
	*out_predicted_display_time = predicted_display_time;
	*out_predicted_display_period = predicted_display_period;
	*out_converted_time = converted_time;

	return XR_SUCCESS;
}

XrResult
oxr_session_frame_wait(struct oxr_logger *log, struct oxr_session *sess, XrFrameState *frameState)
{
	//! @todo this should be carefully synchronized, because there may be
	//! more than one session per instance.
	XRT_MAYBE_UNUSED timepoint_ns now = time_state_get_now_and_update(sess->sys->inst->timekeeping);

	struct xrt_compositor *xc = sess->compositor;
	if (xc == NULL) {
		frameState->shouldRender = XR_FALSE;
		return oxr_session_success_result(sess);
	}

#ifdef OXR_HAVE_DXR_win32_window_binding
	// v9 (ADR-060): what the last woven frame used (diagnostic).
	oxr_texture_target_wait(sess, frameState);
#endif

	// For AppContainer apps (Chrome WebXR), deliver the deferred VISIBLE/FOCUSED
	// state transitions at the start of xrWaitFrame. This is earlier than xrEndFrame
	// and allows Chrome to proceed with its frame loop.
	// #2467: decided and changed under sessions_mutex, as in the poll; the
	// unlocked check only keeps the lock off the steady-state frame path.
	if (sess->is_appcontainer && sess->state == XR_SESSION_STATE_SYNCHRONIZED) {
		os_mutex_lock(&sess->sys->inst->sessions_mutex);
		if (sess->state == XR_SESSION_STATE_SYNCHRONIZED && sess->compositor_visible &&
		    sess->compositor_focused) {
			oxr_session_change_state(log, sess, XR_SESSION_STATE_VISIBLE, 0);
			oxr_session_change_state(log, sess, XR_SESSION_STATE_FOCUSED, 0);
		}
		os_mutex_unlock(&sess->sys->inst->sessions_mutex);
	}

	if (sess->frame_timing_spew) {
		oxr_log(log, "Called at %8.3fms", ts_ms(sess));
	}

#ifdef OXR_HAVE_DXR_android_surface_binding
	// #1401: deliver a layout hint that was coalesced during a burst of
	// container resizes, once the burst goes quiet. Two loads and a compare
	// when nothing is pending, which is every frame on a device whose scaled
	// container is a fixed placement — and NOTHING is logged from here unless
	// an event is actually pushed.
	oxr_android_window_hint_flush(log, sess);
#endif

	/*
	 * A subsequent xrWaitFrame call must: block until the previous frame
	 * has been begun. It's extremely forbidden to call xrWaitFrame from
	 * multiple threads. We do this before so we call predicted after any
	 * waiting for xrBeginFrame has happened, for better timing information.
	 */
	XrResult ret = oxr_frame_sync_wait_frame(&sess->frame_sync);
	if (XR_SUCCESS != ret) {
		return ret;
	}

	if (sess->frame_timing_spew) {
		oxr_log(log, "Finished waiting for previous frame begin at %8.3fms", ts_ms(sess));
	}

	int64_t frame_id = -1;
	int64_t predicted_display_time = 0;
	int64_t predicted_display_period = 0;
	XrTime converted_time = 0;

	ret = do_wait_frame_and_checks( //
	    log,                        // log
	    sess,                       // sess
	    &frame_id,                  // out_frame_id
	    &predicted_display_time,    // out_predicted_display_time
	    &predicted_display_period,  // out_predicted_display_period
	    &converted_time);           // out_converted_time
	if (ret != XR_SUCCESS) {
		// On error we need to release the semaphore ourselves as xrBeginFrame won't do it.
		// Should not get an error.
		XrResult release_ret = oxr_frame_sync_release(&sess->frame_sync);
		assert(release_ret == XR_SUCCESS);
		(void)release_ret;
		// Error already logged.
		return ret;
	}
	assert(predicted_display_time != 0);
	assert(predicted_display_period != 0);
	assert(converted_time != 0);

	/*
	 * We set the frame_id along with the number of active waited frames to
	 * avoid races with xrBeginFrame. The function xrBeginFrame will only
	 * allow xrWaitFrame to continue from the semaphore above once it has
	 * cleared the `sess->frame_id.waited`.
	 */
	os_mutex_lock(&sess->active_wait_frames_lock);
	sess->active_wait_frames++;
	sess->frame_id.waited = frame_id;
	os_mutex_unlock(&sess->active_wait_frames_lock);

	frameState->shouldRender = should_render(sess->state);
	frameState->predictedDisplayPeriod = predicted_display_period;
	frameState->predictedDisplayTime = converted_time;

	if (sess->frame_timing_spew) {
		oxr_log(log,
		        "Waiting finished at %8.3fms. Predicted display time "
		        "%8.3fms, "
		        "period %8.3fms",
		        ts_ms(sess), ns_to_ms(predicted_display_time), ns_to_ms(predicted_display_period));
	}

	if (sess->frame_timing_wait_sleep_ms > 0) {
		int64_t sleep_ns = U_TIME_1MS_IN_NS * sess->frame_timing_wait_sleep_ms;
		os_precise_sleeper_nanosleep(&sess->sleeper, sleep_ns);
	}

	return oxr_session_success_result(sess);
}

XrResult
oxr_session_frame_begin(struct oxr_logger *log, struct oxr_session *sess)
{
	struct xrt_compositor *xc = sess->compositor;

	os_mutex_lock(&sess->active_wait_frames_lock);
	int active_wait_frames = sess->active_wait_frames;
	os_mutex_unlock(&sess->active_wait_frames_lock);

	XrResult ret;
	if (active_wait_frames == 0) {
		return oxr_error(log, XR_ERROR_CALL_ORDER_INVALID, "xrBeginFrame without xrWaitFrame");
	}

	// Display hotplug (ADR-047 Amendment 8): a changed screen table reaches
	// the compositor here, on the app's thread, before this frame's commit.
	oxr_session_poll_display_topology(log, sess);

	/*
	 * #1528: latch the active rendering mode's view count for THIS frame.
	 *
	 * The app renders the frame it was told about here, at begin. The runtime
	 * owns the mode switch, and a 2D->3D switch lands mid-frame — so without
	 * this latch the one in-flight frame that was begun in a 1-view mode and
	 * submitted after the flip is rejected by xrEndFrame
	 * (XR_ERROR_VALIDATION_FAILURE, viewCount == 1 against a now-2-view mode).
	 * verify_projection_view_count() consults this alongside the live mode, so
	 * that one frame is granted and the frame after it is not.
	 *
	 * Read exactly the way verify_projection_view_count() reads the active
	 * mode — same head/hmd/count/index guards — except that the "cannot
	 * determine it" answer here is 0 (contributes nothing) rather than 2: this
	 * is an additional allowance, never a tightening, so an unreadable mode
	 * must leave the rule exactly where it was.
	 */
	sess->frame_begin_mode_view_count = 0;
	{
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL && head->hmd != NULL && head->rendering_mode_count > 0 &&
		    head->hmd->active_rendering_mode_index < head->rendering_mode_count) {
			sess->frame_begin_mode_view_count =
			    head->rendering_modes[head->hmd->active_rendering_mode_index].view_count;
		}
	}

	if (sess->frame_started) {
		// max 2 xrWaitFrame can be in flight so a second xrBeginFrame
		// is only valid if we have a second xrWaitFrame in flight
		if (active_wait_frames != 2) {
			return oxr_error(log, XR_ERROR_CALL_ORDER_INVALID, "xrBeginFrame without xrWaitFrame");
		}


		ret = XR_FRAME_DISCARDED;
		if (xc != NULL) {
			xrt_result_t xret = xrt_comp_discard_frame(xc, sess->frame_id.begun);
			OXR_CHECK_XRET(log, sess, xret, xrt_comp_discard_frame);
			sess->frame_id.begun = -1;

			os_mutex_lock(&sess->active_wait_frames_lock);
			sess->active_wait_frames--;
			os_mutex_unlock(&sess->active_wait_frames_lock);
		}
	} else {
		ret = oxr_session_success_result(sess);
		sess->frame_started = true;
	}
	if (xc != NULL) {
		xrt_result_t xret = xrt_comp_begin_frame(xc, sess->frame_id.waited);
		OXR_CHECK_XRET(log, sess, xret, xrt_comp_begin_frame);
		sess->frame_id.begun = sess->frame_id.waited;
		sess->frame_id.waited = -1;
	}

	// beginFrame is about to succeed, we can release an xrWaitFrame, if available.
	XrResult osh_ret = oxr_frame_sync_release(&sess->frame_sync);
	if (XR_SUCCESS != osh_ret) {
		U_LOG_W("[frame_begin] frame_sync_release FAILED: %d", (int)osh_ret);
		return osh_ret;
	}

	// First xrBeginFrame: synchronize the session. The OpenXR spec requires
	// READY->SYNCHRONIZED only once the app begins its frame loop (not at
	// xrBeginSession). Trigger here, on begin-frame, rather than on a successful
	// xrEndFrame, so an app that submits an empty/zero-size first frame while not
	// yet visible still progresses; the xrPollEvent loop then advances
	// SYNCHRONIZED->VISIBLE->FOCUSED. AppContainer/WebXR keeps its begin-time
	// path; headless (xc==NULL) synchronizes at xrBeginSession.
	// #2467: decided and changed under sessions_mutex, as in the poll; the
	// unlocked check only keeps the lock off the steady-state frame path. The
	// re-check matters: an exit requested on another thread may have moved
	// READY -> STOPPING since, and writing SYNCHRONIZED over it would lose it.
	if (xc != NULL && !sess->is_appcontainer && sess->state == XR_SESSION_STATE_READY) {
		os_mutex_lock(&sess->sys->inst->sessions_mutex);
		if (sess->state == XR_SESSION_STATE_READY) {
			oxr_session_change_state(log, sess, XR_SESSION_STATE_SYNCHRONIZED, 0);
		}
		os_mutex_unlock(&sess->sys->inst->sessions_mutex);
	}

	return ret;
}

static XrResult
oxr_session_destroy(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	struct oxr_session *sess = (struct oxr_session *)hb;

#ifdef XRT_OS_ANDROID
	// P2b: idempotent; covers a session destroyed without xrEndSession.
	oxr_session_status_end(sess);
#endif

	// Detach before we start tearing down the session so any in-flight
	// MCP tool handler stops reading.
	oxr_mcp_tools_detach_session(sess);

	// ADR-061 arm 2: the compositor's share tap must not reach the link past here.
	oxr_service_link_session_fini(sess);

#ifdef OXR_HAVE_DXR_weave
	// ADR-067: the weave windows (children) are already destroyed.
	oxr_weave_window_session_fini(sess);
#endif

#ifdef OXR_HAVE_DXR_lift
	// ADR-049: the lift streams (children) are already destroyed; close the
	// in-process session's service link behind them.
	oxr_lift_session_fini(sess);
#endif

#ifdef OXR_HAVE_DXR_mcp_tools
	// Unregister the session's app-defined tools (XR_DXR_mcp_tools) and
	// fail their pending calls before the event queue is drained below.
	oxr_mcp_app_tools_session_destroy(sess);
#endif

#ifdef XRT_OS_WINDOWS
	// GH #227 Tier 0: tear down the modal-dialog hook before sess->xcn is
	// destroyed — the hook proc dereferences sess->xcn->base via its
	// stashed bridge pointer. fini clears that pointer under the same
	// critical section it uses for HCBT_CREATEWND, then unhooks.
	oxr_workspace_modal_win32_fini(sess);
#endif

	// XR_EXT_conformance_automation: free synthetic-input state (incl. mutex).
	// No-op if the extension was never used. Done here so nothing outlives the
	// session across the CTS's rapid create/destroy cycling.
	oxr_conformance_teardown(sess);

#ifdef OXR_HAVE_DXR_desktop_control
	// XR_DXR_desktop_control: join the action worker BEFORE the event drain
	// below, so no completion / state event can land after it (spec §4).
	oxr_desktop_control_session_fini(sess);
#endif

	XrResult ret = oxr_event_remove_session_events(log, sess);

	oxr_session_binding_destroy_all(log, sess);

	for (size_t i = 0; i < sess->action_set_attachment_count; ++i) {
		oxr_action_set_attachment_teardown(&sess->act_set_attachments[i]);
	}
	free(sess->act_set_attachments);
	sess->act_set_attachments = NULL;
	sess->action_set_attachment_count = 0;

	// If we tore everything down correctly, these are empty now.
	assert(sess->act_sets_attachments_by_key == NULL || u_hashmap_int_empty(sess->act_sets_attachments_by_key));
	assert(sess->act_attachments_by_key == NULL || u_hashmap_int_empty(sess->act_attachments_by_key));

	u_hashmap_int_destroy(&sess->act_sets_attachments_by_key);
	u_hashmap_int_destroy(&sess->act_attachments_by_key);

	// For native compositors (D3D11, Metal), sess->compositor and
	// sess->xcn->base point to the same object. Only destroy once.
	if (sess->compositor != NULL && sess->xcn != NULL &&
	    sess->compositor == &sess->xcn->base) {
		xrt_comp_native_destroy(&sess->xcn);
		sess->compositor = NULL;
	} else {
		xrt_comp_destroy(&sess->compositor);
		xrt_comp_native_destroy(&sess->xcn);
	}
	xrt_session_destroy(&sess->xs);

	// #2619: EXT_APP_MODE lives on the head device, which outlives the session.
	// Hand it back so a later (e.g. hosted) session on the same instance does
	// not inherit this session's external-window head pose.
	if (sess->ext_app_mode_set) {
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL) {
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_EXT_APP_MODE, 0);
		}
		sess->ext_app_mode_set = false;
	}

	os_precise_sleeper_deinit(&sess->sleeper);
	oxr_frame_sync_fini(&sess->frame_sync);
	os_mutex_destroy(&sess->active_wait_frames_lock);
	os_mutex_destroy(&sess->view_space_offset_lock); // #1502
	os_mutex_destroy(&sess->rig_canvas.lock);        // #2189
#ifdef OXR_HAVE_DXR_desktop_control
	os_mutex_destroy(&sess->desktop_control_mutex);
#endif

#ifdef OXR_HAVE_DXR_android_surface_binding
	// Drop the reference XR_DXR_android_surface_binding took on the app's
	// window. AFTER the compositor teardown above, which is what still had a
	// VkSurfaceKHR built from it. The app keeps owning the Surface itself.
	oxr_android_surface_session_fini(sess);
	if (sess->android_hint_mutex_ready) {
		sess->android_hint_mutex_ready = false;
		os_mutex_destroy(&sess->android_hint_mutex);
	}
#endif

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget v3: the content-mask double buffer. AFTER the
	// compositor teardown above, which is what could still have been reading
	// the copy the last xrEndFrame forwarded.
	for (uint32_t i = 0; i < 2; i++) {
		free(sess->content_mask.cells[i]);
		sess->content_mask.cells[i] = NULL;
		sess->content_mask.cap[i] = 0;
	}
#endif

	free(sess->display_last_pushed);
	sess->display_last_pushed = NULL;

	free(sess);

	return ret;
}

static XrResult
oxr_session_allocate_and_init(struct oxr_logger *log,
                              struct oxr_system *sys,
                              enum oxr_session_graphics_ext gfx_ext,
                              struct oxr_session **out_session)
{
	struct oxr_session *sess = NULL;
	OXR_ALLOCATE_HANDLE_OR_RETURN(log, sess, OXR_XR_DEBUG_SESSION, oxr_session_destroy, &sys->inst->handle);

	// What graphics API type was this created with.
	sess->gfx_ext = gfx_ext;

	// What system is this session based on.
	sess->sys = sys;

	// #1486: a sane default before xrBeginSession - the system's FIRST
	// advertised view configuration (PRIMARY_STEREO when there is one).
	// xrBeginSession overwrites both with the app's actual choice.
	sess->view_config_type = sys->view_config_types[0];
	sess->view_config_view_count = sys->view_config_view_counts[0];

	// Init the begin/wait frame handler.
	oxr_frame_sync_init(&sess->frame_sync);

	// Init the wait frame precise sleeper.
	os_precise_sleeper_init(&sess->sleeper);

	sess->active_wait_frames = 0;
	os_mutex_init(&sess->active_wait_frames_lock);

	// #1502: VIEW is the head pose until the first locate publishes the eye
	// centroid. The handle allocation zeroes the session, and a zero quaternion
	// is not a pose - seed the identity explicitly.
	sess->view_space_offset = (struct xrt_pose)XRT_POSE_IDENTITY;
	os_mutex_init(&sess->view_space_offset_lock);
	os_mutex_init(&sess->rig_canvas.lock); // #2189
	sess->rig_joints_verdict = -1;

#ifdef OXR_HAVE_DXR_desktop_control
	os_mutex_init(&sess->desktop_control_mutex);
#endif

	// Debug and user options.
	sess->ipd_meters = debug_get_num_option_ipd() / 1000.0f;
	sess->frame_timing_spew = debug_get_bool_option_frame_timing_spew();
	sess->frame_timing_wait_sleep_ms = debug_get_num_option_wait_frame_sleep();

#ifdef OXR_HAVE_DXR_display_info
	// Initialize eye tracking mode from driver's default. We do NOT push this to
	// the DP here: out-of-process the DP is created lazily on the first frame, so
	// a push now would no-op. The DP self-initializes to the same advertised
	// default (the vendor owns it); the runtime only pushes on an explicit
	// xrRequestEyeTrackingModeDXR (#522, oxr_session_set_eye_tracking_mode).
	if (sys->xsysc) {
		sess->eye_tracking_mode = sys->xsysc->info.default_eye_tracking_mode;
	}
	// No derived-isTracking sample yet (#441) — first xrLocateViews
	// establishes the baseline without firing the state-changed event.
	sess->last_is_tracking = -1;
#endif

	// Action system hashmaps.
	u_hashmap_int_create(&sess->act_sets_attachments_by_key);
	u_hashmap_int_create(&sess->act_attachments_by_key);

	// Done with basic init, set out variable.
	*out_session = sess;

	return XR_SUCCESS;
}

#define OXR_CHECK_XSYSC(LOG, SYS)                                                                                      \
	do {                                                                                                           \
		if (sys->xsysc == NULL) {                                                                              \
			return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,                                             \
			                 " Can not use graphics bindings when have asked to not create graphics");     \
		}                                                                                                      \
	} while (false)

#define OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(LOG, XSI, SESS)                                                   \
	do {                                                                                                           \
		if ((SESS)->sys->xsysc == NULL) {                                                                      \
			return oxr_error((LOG), XR_ERROR_RUNTIME_FAILURE,                                              \
			                 "The system compositor wasn't created, can't create native compositor!");     \
		}                                                                                                      \
		xrt_result_t xret = xrt_system_create_session((SESS)->sys->xsys, (XSI), &(SESS)->xs, &(SESS)->xcn);    \
		if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {                                                 \
			return oxr_error((LOG), XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");  \
		}                                                                                                      \
		if (xret != XRT_SUCCESS) {                                                                             \
			return oxr_error((LOG), XR_ERROR_RUNTIME_FAILURE,                                              \
			                 "Failed to create xrt_session and xrt_compositor_native! '%i'", xret);        \
		}                                                                                                      \
		if ((SESS)->sys->xsysc->xmcc != NULL) {                                                                \
			xrt_syscomp_set_state((SESS)->sys->xsysc, &(SESS)->xcn->base, true, true);                     \
			xrt_syscomp_set_z_order((SESS)->sys->xsysc, &(SESS)->xcn->base, 0);                            \
			/* Pass system devices to multi_compositor for qwerty input */                                  \
			struct multi_compositor *_mc = multi_compositor(&(SESS)->xcn->base);                            \
			_mc->xsysd = (SESS)->sys->xsysd;                                                              \
		}                                                                                                      \
	} while (false)

#define OXR_SESSION_ALLOCATE_AND_INIT(LOG, SYS, GFX_TYPE, OUT)                                                         \
	do {                                                                                                           \
		XrResult ret = oxr_session_allocate_and_init(LOG, SYS, GFX_TYPE, &OUT);                                \
		if (ret != XR_SUCCESS) {                                                                               \
			return ret;                                                                                    \
		}                                                                                                      \
	} while (0)


#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
/*!
 * ADR-050: did the app chain XrCocoaWindowPlacementInfoDXR with APP_OWNED (on
 * the Cocoa binding's next chain, which this walk reaches too)? Shared by every
 * session that comp_metal presents — Metal apps and Vulkan apps routed to it.
 */
XRT_MAYBE_UNUSED static bool
oxr_cocoa_window_placement_app_owned(const XrSessionCreateInfo *createInfo)
{
#ifdef XR_TYPE_COCOA_WINDOW_PLACEMENT_INFO_DXR
	const XrCocoaWindowPlacementInfoDXR *placement = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_COCOA_WINDOW_PLACEMENT_INFO_DXR, XrCocoaWindowPlacementInfoDXR);
	return placement != NULL && (placement->flags & XR_COCOA_WINDOW_PLACEMENT_APP_OWNED_BIT_DXR) != 0;
#else
	(void)createInfo;
	return false;
#endif
}
#endif

//! oxr_session::display_home_logged for "gone, the last list kept" (past every u_screen_home_outcome).
#define OXR_SCREEN_HOME_LOGGED_KEPT_LIST 0x100

/*
 * Does allocation, population and basic init, so we can use early-returns to
 * simplify code flow and avoid weird if/else.
 */
/*!
 * Hand the session's in-process compositor the system's screens and the
 * system info (its per-monitor DP registry) they were built from — one
 * consistent snapshot (`xrt_instance::get_display_snapshot`), so a display
 * hotplug's claim sweep can never pair one list with another registry. Called
 * at session create and again every time the display-topology generation
 * moves (ADR-047 Amendment 8). The compositors copy both and rebuild their
 * segment manager on their next weave, on the app's thread.
 */
void
oxr_session_push_screens(struct oxr_logger *log, struct oxr_session *sess, bool initial)
{
	(void)log;
	struct oxr_system *sys = sess->sys;
	if (sess->xcn == NULL || sys == NULL || sys->xsysc == NULL) {
		return;
	}
	if (!(sess->is_vk_native_compositor || sess->is_d3d11_native_compositor || sess->is_metal_native_compositor ||
	      sess->is_d3d12_native_compositor || sess->is_gl_native_compositor)) {
		return;
	}
	struct xrt_screen_list *screens = U_TYPED_CALLOC(struct xrt_screen_list);
	struct xrt_system_compositor_info *info = U_TYPED_CALLOC(struct xrt_system_compositor_info);
	if (screens == NULL || info == NULL) {
		free(screens);
		free(info);
		return;
	}
	uint64_t generation = 0;
	struct xrt_instance *xinst = sys->inst != NULL ? sys->inst->xinst : NULL;
	if (xrt_instance_get_display_snapshot(xinst, screens, info, &generation) != XRT_SUCCESS ||
	    screens->count == 0) {
		// No live claim sweep (or nothing enumerated): the list as before,
		// with the system's own info.
		oxr_system_get_screens(sys, screens);
		*info = sys->xsysc->info;
		generation = xrt_instance_get_display_generation(xinst);
	}
	sess->display_generation = generation;

	// #2305: the panel origin the resolver published with this list (see
	// oxr_session::panel_origin_valid). The start is what the session's DP was
	// made against; later lists only move "now". Panel-confirmed rects only: a
	// rect that is not the panel (unplugged: the nearest monitor) says nothing
	// about where the panel went, so the last confirmed origin stands.
	const bool panel_confirmed = !sess->is_metal_native_compositor && info->display_desktop_rect_is_panel &&
	                             info->display_desktop_width > 0 && info->display_desktop_height > 0;
	if (initial) {
		sess->panel_origin_valid = panel_confirmed;
		sess->panel_origin_start_left = info->display_screen_left;
		sess->panel_origin_start_top = info->display_screen_top;
		sess->panel_origin_now_left = info->display_screen_left;
		sess->panel_origin_now_top = info->display_screen_top;
	} else if (sess->panel_origin_valid && panel_confirmed &&
	           (info->display_screen_left != sess->panel_origin_now_left ||
	            info->display_screen_top != sess->panel_origin_now_top)) {
		sess->panel_origin_now_left = info->display_screen_left;
		sess->panel_origin_now_top = info->display_screen_top;
		U_LOG_W(
		    "display hotplug: the panel is at (%d, %d) now (it was at (%d, %d) when this session started) — "
		    "window metrics still measured from the start origin are rebased on it, so window-relative "
		    "views follow the panel",
		    (int)sess->panel_origin_now_left, (int)sess->panel_origin_now_top,
		    (int)sess->panel_origin_start_left, (int)sess->panel_origin_start_top);
	}

	// #2305: the session DP's home screen. Recorded from the first list; on a
	// hotplug re-push the non-Metal compositors get the list re-anchored on
	// it (Metal tracks its session DP's identity itself).
	if (initial || !sess->display_home.valid) {
		u_screen_home_record(&sess->display_home, screens);
		sess->display_home_logged = (int)U_SCREEN_HOME_IN_PLACE;
	}
	// ADR-047 Amendment 8, home gone (#2305). While the home panel is merely
	// unplugged — its plug-in wins no screen, and every monitor left is where
	// the last list has it — the compositor keeps that list for up to
	// U_SCREEN_HOME_KEEP_BOUND_NS: a window that the OS moved to another
	// screen stays with that screen's segment DP and per-segment views, and a
	// re-seat comes back with no rebuild in between. No second weaver can
	// result: nothing is claimed by the panel's plug-in. After the bound, or
	// as soon as the list changes in another way, the list goes through and
	// the home-gone rule applies: no screen carries the default, and (the
	// panel unplugged) a manager that can move the window handle gives the
	// window to a screen whose DP is ready, never to a new DP for the
	// departed screen (on Windows hardware that DP never became ready, and
	// the laptop showed one eye of a whole-panel frustum until the replug).
	bool keep_last_list = false;
	if (!initial && !sess->is_metal_native_compositor) {
		const enum u_screen_home_outcome o = u_screen_home_anchor(&sess->display_home, screens);
		const uint64_t now_ns = os_monotonic_get_ns();
		const enum u_screen_home_keep k =
		    u_screen_home_keep_decide(&sess->display_home, o, screens, sess->display_last_pushed,
		                              sess->display_keeping, sess->display_keep_since_ns, now_ns,
		                              U_SCREEN_HOME_KEEP_BOUND_NS);
		const double bound_s = (double)U_SCREEN_HOME_KEEP_BOUND_NS / 1e9;
		const double held_s =
		    sess->display_keeping ? (double)(now_ns - sess->display_keep_since_ns) / 1e9 : 0.0;
		int logged = (int)o;
		if (k == U_SCREEN_HOME_KEEP_START) {
			sess->display_keeping = true;
			sess->display_keep_since_ns = now_ns;
			keep_last_list = true;
			logged = OXR_SCREEN_HOME_LOGGED_KEPT_LIST;
			U_LOG_W(
			    "display hotplug: the session's own display processor stays on screen 0x%016llx ('%s') — "
			    "gone, and '%s' wins no screen now (unplugged); the compositor keeps its last screen list "
			    "for up to %.0f s, so a window on another screen stays with that screen's DP (ADR-047 "
			    "Amendment 8, #2305)",
			    (unsigned long long)sess->display_home.screen_id, sess->display_home.plugin_id,
			    sess->display_home.plugin_id, bound_s);
		} else if (k == U_SCREEN_HOME_KEEP_HOLD) {
			keep_last_list = true;
			logged = OXR_SCREEN_HOME_LOGGED_KEPT_LIST;
		} else if (k == U_SCREEN_HOME_KEEP_EXPIRED) {
			sess->display_keeping = false;
			U_LOG_W(
			    "display hotplug: screen 0x%016llx ('%s') has been gone for %.1f s (bound %.0f s) — the "
			    "compositor takes the list without it now; per-screen segments are off until it returns "
			    "(ADR-047 Amendment 8, #2305)",
			    (unsigned long long)sess->display_home.screen_id, sess->display_home.plugin_id, held_s,
			    bound_s);
		} else if (sess->display_keeping) {
			sess->display_keeping = false;
			U_LOG_W("display hotplug: the kept screen list ends after %.1f s — %s (#2305)", held_s,
			        (o == U_SCREEN_HOME_IN_PLACE || o == U_SCREEN_HOME_REANCHORED)
			            ? "the home screen is back"
			            : "the screen list changed in another way (a monitor added or moved, or the panel "
			              "re-identified)");
		}
		if (k != U_SCREEN_HOME_KEEP_EXPIRED && logged != sess->display_home_logged &&
		    logged != OXR_SCREEN_HOME_LOGGED_KEPT_LIST) {
			U_LOG_W(
			    "display hotplug: the session's own display processor stays on screen 0x%016llx ('%s') "
			    "— %s%s",
			    (unsigned long long)sess->display_home.screen_id, sess->display_home.plugin_id,
			    u_screen_home_outcome_str(o),
			    (o == U_SCREEN_HOME_GONE || o == U_SCREEN_HOME_RECLAIMED)
			        ? "; per-screen segments are off until it returns (ADR-047 Amendment 8)"
			        : "");
		}
		sess->display_home_logged = logged;
		if (!keep_last_list) {
			// The list goes through: with the home unplugged, the session DP
			// may be another screen's DP from here (locate_views_one).
			sess->display_home_away = u_screen_home_away_next(
			    sess->display_home_away, o, u_screen_home_plugin_unlisted(&sess->display_home, screens));
		}
	} else if (initial) {
		sess->display_home_away = false;
	}
	if (keep_last_list) {
		free(screens);
		free(info);
		return;
	}
	uint64_t pinned = 0;
#ifdef OXR_HAVE_DXR_display_info
	pinned = sess->bound_display_id;
#endif
	(void)pinned;
	(void)initial;

#if defined(XRT_HAVE_VK_NATIVE_COMPOSITOR) && (defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_WINDOWS))
	// Multi-screen M2 (Linux) / M6 (Windows): the in-process Vulkan compositor
	// weaves a window that spans screens per segment, each with its own
	// screen's DP; it needs the screen list and the registry it was built
	// from (#2305: a hotplugged screen's DP is only in the fresh one), and
	// stays single-DP for a session pinned to one display. On Windows under
	// the #918 split the compositor hands both on to the split's D3D11
	// segment manager.
	if (sess->is_vk_native_compositor && sess->xcn != NULL) {
		comp_vk_native_compositor_set_screens(&sess->xcn->base, screens, info, pinned);
	}
#endif

#if defined(XRT_HAVE_D3D11_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	// Multi-screen M6: the Windows twin — the in-process D3D11 compositor
	// weaves a window that spans monitors per segment, each with its own
	// screen's DP (windowless, phase from set_present_origin); the primary
	// screen's DP keeps the real HWND.
	if (sess->is_d3d11_native_compositor && sess->xcn != NULL) {
		comp_d3d11_compositor_set_screens(&sess->xcn->base, screens, info, pinned);
	}
#endif

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XRT_OS_MACOS)
	// Multi-screen on macOS: the in-process Metal compositor weaves a window
	// that spans displays per segment, each with its own display's DP
	// (windowless, phase from set_present_origin); the primary display's DP
	// keeps the app's NSView.
	if (sess->is_metal_native_compositor && sess->xcn != NULL && sys->xsysc != NULL) {
		comp_metal_compositor_set_screens(&sess->xcn->base, screens, info, pinned);
	}
#endif

#if defined(XRT_HAVE_D3D12_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	// Multi-screen M6: the same hand-off to the in-process D3D12 compositor
	// (the Unity display provider's path) — per-segment DPs, windowless, phase
	// from set_present_origin; the primary screen's DP keeps the real HWND.
	if (sess->is_d3d12_native_compositor && sess->xcn != NULL) {
		comp_d3d12_compositor_set_screens(&sess->xcn->base, screens, info, pinned);
	}
#endif

#if defined(XRT_HAVE_GL_NATIVE_COMPOSITOR) && defined(XRT_OS_WINDOWS)
	// Multi-screen M6: the same hand-off to the in-process OpenGL compositor —
	// per-segment DPs (windowless, phase from set_present_origin); the real
	// HWND follows the majority screen's DP.
	if (sess->is_gl_native_compositor && sess->xcn != NULL && sys->xsysc != NULL) {
		comp_gl_compositor_set_screens(&sess->xcn->base, screens, info, pinned);
	}
#endif

	// What the compositor holds now (u_screen_home_keep_decide compares the
	// next list with it). No copy = never keep: the re-push as before.
	if (sess->display_last_pushed == NULL) {
		sess->display_last_pushed = U_TYPED_CALLOC(struct xrt_screen_list);
	}
	if (sess->display_last_pushed != NULL) {
		*sess->display_last_pushed = *screens;
	}

	free(screens);
	free(info);
}

/*!
 * Display hotplug (ADR-047 Amendment 8), once per frame on the app's thread:
 * when the system's display topology moved since this session last looked,
 * re-push the screens to the compositor and queue XrEventDataDisplaysChangedDXR.
 * One unlocked read of the generation when nothing changed (plus one clock
 * read while a kept list waits out its bound, #2305).
 */
void
oxr_session_poll_display_topology(struct oxr_logger *log, struct oxr_session *sess)
{
	struct xrt_instance *xinst = (sess->sys != NULL && sess->sys->inst != NULL) ? sess->sys->inst->xinst : NULL;
	const uint64_t gen = xrt_instance_get_display_generation(xinst);
	// #2305: also due once a kept list (the home panel unplugged) has waited
	// out its bound with no sweep published since — then the compositor
	// takes the current list (the home-gone rule).
	const uint64_t now_ns = sess->display_keeping ? os_monotonic_get_ns() : 0;
	if (!u_screen_home_poll_due(gen, sess->display_generation, sess->display_keeping, sess->display_keep_since_ns,
	                            now_ns, U_SCREEN_HOME_KEEP_BOUND_NS)) {
		return;
	}
	const bool bound_passed = gen == 0 || gen == sess->display_generation;
	const uint64_t before = sess->display_generation;
	oxr_session_push_screens(log, sess, false);
	const struct u_screen_home_poll_after after =
	    u_screen_home_poll_settle(gen, before, sess->display_generation, sess->display_keeping, bound_passed);
	sess->display_generation = after.follow;
	if (after.abandon_keep) {
		// The push returned before deciding (no in-process compositor took
		// the list): stop waiting instead of retrying every frame.
		sess->display_keeping = false;
		U_LOG_W(
		    "display hotplug: the kept screen list for screen 0x%016llx ('%s') could not be handed on — the "
		    "session stops waiting for it (#2305)",
		    (unsigned long long)sess->display_home.screen_id, sess->display_home.plugin_id);
	}
	if (!after.announce) {
		// Only the bound's own push: the topology did not move, the app saw
		// the change at the unplug — no event.
		return;
	}
	struct xrt_screen_list *list = U_TYPED_CALLOC(struct xrt_screen_list);
	uint32_t count = 0;
	if (list != NULL) {
		oxr_system_get_screens(sess->sys, list);
		count = list->count;
		free(list);
	}
	U_LOG_W("display hotplug: session takes display topology generation %llu -> %llu (%u display(s)) — %s, no restart",
	        (unsigned long long)before, (unsigned long long)sess->display_generation, count,
	        sess->display_keeping ? "the compositor keeps its last screen list for now (the session's panel is "
	                                "unplugged, #2305)"
	                              : "screens re-pushed to the compositor");
#ifdef OXR_HAVE_DXR_display_info
	if (sess->sys->inst->extensions.DXR_display_info) {
		oxr_event_push_XrEventDataDisplaysChangedDXR(log, sess, count);
	}
#endif
}

static XrResult
oxr_session_create_impl(struct oxr_logger *log,
                        struct oxr_system *sys,
                        const XrSessionCreateInfo *createInfo,
                        const struct xrt_session_info *xsi,
                        struct oxr_session **out_session)
{
#if defined(XR_USE_PLATFORM_XLIB) && defined(XR_USE_GRAPHICS_API_OPENGL)
	XrGraphicsBindingOpenGLXlibKHR const *opengl_xlib = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_GRAPHICS_BINDING_OPENGL_XLIB_KHR, XrGraphicsBindingOpenGLXlibKHR);
	if (opengl_xlib != NULL) {
		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called "
			                 "xrGetOpenGL[ES]GraphicsRequirementsKHR");
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_XLIB_GL, *out_session);
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_gl_xlib(log, sys, opengl_xlib, *out_session);
	}
#endif


#if defined(XR_USE_PLATFORM_ANDROID) && defined(XR_USE_GRAPHICS_API_OPENGL_ES)
	XrGraphicsBindingOpenGLESAndroidKHR const *opengles_android = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR, XrGraphicsBindingOpenGLESAndroidKHR);
	if (opengles_android != NULL) {
		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called "
			                 "xrGetOpenGLESGraphicsRequirementsKHR");
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_ANDROID_GLES, *out_session);
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_gles_android(log, sys, opengles_android, *out_session);
	}
#endif

#if defined(XR_USE_PLATFORM_WIN32) && defined(XR_USE_GRAPHICS_API_OPENGL)
	XrGraphicsBindingOpenGLWin32KHR const *opengl_win32 = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR, XrGraphicsBindingOpenGLWin32KHR);
	if (opengl_win32 != NULL) {
		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called xrGetOpenGLGraphicsRequirementsKHR");
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_WIN32_GL, *out_session);

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
		// Check if GL native compositor should be used (bypasses Vulkan)
		if (oxr_gl_native_compositor_supported(sys)) {
			// Create session without Vulkan compositor
			xrt_result_t xret = xrt_system_create_session(sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
				return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
			}
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create xrt_session! '%i'", xret);
			}

			// Extract window handle and shared texture from win32 window binding
			void *ext_window_handle = NULL;
			void *shared_texture_handle = NULL;
			const XrWin32WindowBindingCreateInfoDXR *win32_binding = OXR_GET_INPUT_FROM_CHAIN(
			    createInfo, XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR, XrWin32WindowBindingCreateInfoDXR);
			if (win32_binding != NULL) {
				if (win32_binding->windowHandle != NULL) {
					ext_window_handle = (void *)win32_binding->windowHandle;
				}
				if (win32_binding->sharedTextureHandle != NULL) {
					shared_texture_handle = (void *)win32_binding->sharedTextureHandle;
				}
			}

			// XR_DXR_win32_window_binding v9 (ADR-060, #2721): the texture target binding.
			const void *tt_binding = NULL;
#ifdef OXR_HAVE_DXR_win32_window_binding
			tt_binding = oxr_texture_target_find_binding(createInfo);
#endif

			// Use GL native compositor — no Vulkan involvement
			return oxr_session_populate_gl_native(log, sys, ext_window_handle,
			                                       (void *)opengl_win32->hGLRC,
			                                       (void *)opengl_win32->hDC,
			                                       shared_texture_handle,
			                                       xsi->transparent_background_enabled,
			                                       xsi->bound_display_id, tt_binding,
			                                       *out_session);
		}
#endif
		// Fall back to Vulkan-backed GL compositor
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_gl_win32(log, sys, opengl_win32, *out_session);
	}
#endif

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XRT_HAVE_OPENGL)
	// macOS OpenGL apps: route through Metal native compositor via IOSurface
	{
		const XrGraphicsBindingOpenGLMacOSDXR *opengl_macos = OXR_GET_INPUT_FROM_CHAIN(
		    createInfo, XR_TYPE_GRAPHICS_BINDING_OPENGL_MACOS_DXR, XrGraphicsBindingOpenGLMacOSDXR);
		if (opengl_macos != NULL) {
			OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_MACOS_GL, *out_session);
			// Create session without Vulkan compositor — Metal handles presentation
			xrt_result_t xret = xrt_system_create_session(sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
				return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
			}
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create xrt_session! '%i'", xret);
			}
			// Extract external window handle and shared IOSurface from cocoa_window_binding if present
			void *window_handle = NULL;
			void *shared_iosurface = NULL;
			const XrCocoaWindowBindingCreateInfoDXR *cocoa_binding = OXR_GET_INPUT_FROM_CHAIN(
			    createInfo, XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR, XrCocoaWindowBindingCreateInfoDXR);
			if (cocoa_binding != NULL) {
				if (cocoa_binding->viewHandle != NULL) {
					window_handle = (void *)cocoa_binding->viewHandle;
				}
				if (cocoa_binding->sharedIOSurface != NULL) {
					shared_iosurface = (void *)cocoa_binding->sharedIOSurface;
				}
			}
			XrResult ret = oxr_session_populate_gl_macos(log, sys, opengl_macos, window_handle, shared_iosurface, xsi->transparent_background_enabled, xsi->bound_display_id, *out_session);
			if (ret == XR_SUCCESS && window_handle != NULL) {
				(*out_session)->has_external_window = true;
				struct xrt_device *head = GET_XDEV_BY_ROLE((*out_session)->sys, head);
				if (head != NULL) {
					xrt_device_set_property(head, XRT_DEVICE_PROPERTY_EXT_APP_MODE, 1);
					(*out_session)->ext_app_mode_set = true; // cleared at session destroy (#2619)
				}
			}
			return ret;
		}
	}
#endif

#ifdef XR_USE_GRAPHICS_API_VULKAN
	XrGraphicsBindingVulkanKHR const *vulkan =
	    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR, XrGraphicsBindingVulkanKHR);
	if (vulkan != NULL) {
		OXR_CHECK_XSYSC(log, sys);

		OXR_VERIFY_ARG_NOT_ZERO(log, vulkan->instance);
		OXR_VERIFY_ARG_NOT_ZERO(log, vulkan->physicalDevice);
		if (vulkan->device == VK_NULL_HANDLE) {
			return oxr_error(log, XR_ERROR_GRAPHICS_DEVICE_INVALID, "VkDevice must not be VK_NULL_HANDLE");
		}

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called "
			                 "xrGetVulkanGraphicsRequirementsKHR");
		}

		if (sys->suggested_vulkan_physical_device == VK_NULL_HANDLE) {
			char *fn = sys->inst->extensions.KHR_vulkan_enable ? "xrGetVulkanGraphicsDeviceKHR"
			                                                   : "xrGetVulkanGraphicsDevice2KHR";
			return oxr_error(log, XR_ERROR_VALIDATION_FAILURE, "Has not called %s", fn);
		}

		if (sys->suggested_vulkan_physical_device != vulkan->physicalDevice) {
			char *fn = sys->inst->extensions.KHR_vulkan_enable ? "xrGetVulkanGraphicsDeviceKHR"
			                                                   : "xrGetVulkanGraphicsDevice2KHR";
			return oxr_error(
			    log, XR_ERROR_VALIDATION_FAILURE,
			    "XrGraphicsBindingVulkanKHR::physicalDevice %p must match device %p specified by %s",
			    (void *)vulkan->physicalDevice, (void *)sys->suggested_vulkan_physical_device, fn);
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_VULKAN, *out_session);

#if defined(XRT_HAVE_VK_NATIVE_COMPOSITOR)
		// Direct Vulkan path (Windows + macOS via MoltenVK).
		// On macOS, this takes priority over the Metal compositor path
		// unless the active DP can only weave with Metal (see
		// oxr_vk_route_via_metal — e.g. Leia SR on macOS), or the env var
		// disables it.
		bool vk_via_metal = false;
#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR)
		vk_via_metal = oxr_vk_route_via_metal(sys);
#endif
		if (!vk_via_metal && oxr_vk_native_compositor_supported(sys, xsi->external_window_handle)) {
			void *window_handle = xsi->external_window_handle;
			void *shared_texture_handle = xsi->shared_texture_handle;

#ifdef XRT_OS_MACOS
			// On macOS, extract from cocoa_window_binding
			const XrCocoaWindowBindingCreateInfoDXR *cocoa_binding = OXR_GET_INPUT_FROM_CHAIN(
			    createInfo, XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR, XrCocoaWindowBindingCreateInfoDXR);
			if (cocoa_binding != NULL) {
				if (cocoa_binding->viewHandle != NULL) {
					window_handle = (void *)cocoa_binding->viewHandle;
				}
				if (cocoa_binding->sharedIOSurface != NULL) {
					shared_texture_handle = (void *)cocoa_binding->sharedIOSurface;
				}
			}
			// Shared texture (IOSurface) is now handled by VK native compositor
			// via VK_EXT_metal_objects import.
#endif

			bool window_is_wayland = false;
#if defined(OXR_HAVE_DXR_xlib_window_binding)
			// On desktop Linux, extract from xlib_window_binding.
			// vkCreateXcbSurfaceKHR needs both the Display-derived connection
			// and the Window, so pack the pair into a comp_vk_native_xlib_handle;
			// comp_vk_native_compositor_create copies the fields synchronously,
			// so stack lifetime is fine.
			struct comp_vk_native_xlib_handle xlib_handle = {0};
			const XrXlibWindowBindingCreateInfoDXR *xlib_binding = OXR_GET_INPUT_FROM_CHAIN(
			    createInfo, XR_TYPE_XLIB_WINDOW_BINDING_CREATE_INFO_DXR, XrXlibWindowBindingCreateInfoDXR);
			if (xlib_binding != NULL) {
				// A chained-but-empty binding used to be dropped SILENTLY: the
				// session fell through to the hosted path and the first sign of
				// trouble was an XCB error from a window the app never asked the
				// runtime to create. Name the field instead.
				if (xlib_binding->xDisplay == NULL) {
					return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
					                 "(" XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME
					                 ") XrXlibWindowBindingCreateInfoDXR::xDisplay must not be "
					                 "NULL");
				}
				if (xlib_binding->window == 0) {
					return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
					                 "(" XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME
					                 ") XrXlibWindowBindingCreateInfoDXR::window must not be None "
					                 "(0)");
				}
				xlib_handle.display = (void *)xlib_binding->xDisplay;
				xlib_handle.window = (unsigned long)xlib_binding->window;
				window_handle = &xlib_handle;
			}
#endif

#if defined(OXR_HAVE_DXR_wayland_surface_binding)
			// App-provided Wayland surface (WS3b). Packs the wl_display*/wl_surface*
			// pair; the target builds a VkWaylandSurfaceKHR. Takes precedence over
			// the xlib binding if (implausibly) both are chained.
			struct comp_vk_native_wayland_handle wayland_handle = {0};
			const XrWaylandSurfaceBindingCreateInfoDXR *wayland_binding = OXR_GET_INPUT_FROM_CHAIN(
			    createInfo, XR_TYPE_WAYLAND_SURFACE_BINDING_CREATE_INFO_DXR, XrWaylandSurfaceBindingCreateInfoDXR);
			if (wayland_binding != NULL) {
				// Same silent-drop as the xlib sibling above, and worse here:
				// falling through would try comp_vk_native_window_xcb_create and
				// fail with an XCB diagnostic that never mentions Wayland.
				if (wayland_binding->wlDisplay == NULL) {
					return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
					                 "(" XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME
					                 ") XrWaylandSurfaceBindingCreateInfoDXR::wlDisplay must not "
					                 "be NULL");
				}
				if (wayland_binding->wlSurface == NULL) {
					return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
					                 "(" XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME
					                 ") XrWaylandSurfaceBindingCreateInfoDXR::wlSurface must not "
					                 "be NULL");
				}
				wayland_handle.display = (void *)wayland_binding->wlDisplay;
				wayland_handle.surface = (void *)wayland_binding->wlSurface;
				window_handle = &wayland_handle;
				window_is_wayland = true;

				// Spec v2: the SIZE half of the binding. A wl_surface has no
				// intrinsic size — the WSI answers currentExtent == UINT32_MAX
				// and the buffer the runtime attaches DEFINES the surface — so
				// without this the compositor sizes to the panel and thereby
				// RESIZES the app's window. Only the app knows: it acked the
				// xdg_toplevel.configure, and the compositor-side geometry
				// service cannot bootstrap the value because Mutter lists a
				// window only once it has a mapped buffer. Optional: absent (or
				// zeroed) keeps the pre-v2 panel-sized behaviour.
				const XrWaylandSurfaceGeometryDXR *wayland_geom = OXR_GET_INPUT_FROM_CHAIN(
				    createInfo, XR_TYPE_WAYLAND_SURFACE_GEOMETRY_DXR, XrWaylandSurfaceGeometryDXR);
				if (wayland_geom != NULL) {
					wayland_handle.width = wayland_geom->width;
					wayland_handle.height = wayland_geom->height;
					wayland_handle.refresh_mhz = wayland_geom->refreshMilliHertz;
				}
			}
#endif

			xrt_result_t xret = xrt_system_create_session(
			    sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
				return oxr_error(log, XR_ERROR_LIMIT_REACHED,
				                 "Per instance multi-session not supported.");
			}
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
				                 "Failed to create xrt_session! '%i'", xret);
			}
			// XR_DXR_win32_window_binding v9 (ADR-060, #2721): the texture target binding.
			const void *tt_binding = NULL;
#ifdef OXR_HAVE_DXR_win32_window_binding
			tt_binding = oxr_texture_target_find_binding(createInfo);
#endif
			return oxr_session_populate_vk_native(
			    log, sys, vulkan, window_handle, window_is_wayland, shared_texture_handle,
			    xsi->transparent_background_enabled, xsi->bound_display_id, tt_binding, *out_session);
		}
#endif

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR)
		// Fallback: route Vulkan apps through Metal native compositor
		// (cross-API interop via MoltenVK).
		if (oxr_metal_native_compositor_supported(sys, xsi->external_window_handle)) {
			xrt_result_t xret = xrt_system_create_session(
			    sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
				                 "Failed to create xrt_session!");
			}
			// Extract external window handle and shared IOSurface from cocoa_window_binding if present
			void *window_handle = NULL;
			void *shared_iosurface = NULL;
			const XrCocoaWindowBindingCreateInfoDXR *cocoa_binding = OXR_GET_INPUT_FROM_CHAIN(
			    createInfo, XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR, XrCocoaWindowBindingCreateInfoDXR);
			if (cocoa_binding != NULL) {
				if (cocoa_binding->viewHandle != NULL) {
					window_handle = (void *)cocoa_binding->viewHandle;
				}
				if (cocoa_binding->sharedIOSurface != NULL) {
					shared_iosurface = (void *)cocoa_binding->sharedIOSurface;
				}
			}
			XrResult ret = oxr_session_populate_vk_with_metal_native(
			    log, sys, vulkan, window_handle, shared_iosurface,
			    xsi->transparent_background_enabled, *out_session);
			if (ret != XR_SUCCESS) {
				return ret;
			}
			if (window_handle != NULL) {
				(*out_session)->has_external_window = true;
				struct xrt_device *head = GET_XDEV_BY_ROLE((*out_session)->sys, head);
				if (head != NULL) {
					xrt_device_set_property(head, XRT_DEVICE_PROPERTY_EXT_APP_MODE, 1);
					(*out_session)->ext_app_mode_set = true; // cleared at session destroy (#2619)
				}
			}
			// ADR-050: comp_metal presents this session, so it owns the
			// window's drag + resize exactly as for a Metal app (same
			// XrCocoaWindowPlacementInfoDXR opt-out on the Cocoa binding).
			oxr_session_metal_native_setup_window_placement(
			    *out_session, oxr_cocoa_window_placement_app_owned(createInfo));
			return XR_SUCCESS;
		}
#endif

		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_vk(log, sys, vulkan, *out_session);
	}
#endif

#ifdef XR_USE_PLATFORM_EGL
	XrGraphicsBindingEGLMNDX const *egl =
	    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_GRAPHICS_BINDING_EGL_MNDX, XrGraphicsBindingEGLMNDX);
	if (egl != NULL) {
		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called "
			                 "xrGetOpenGL[ES]GraphicsRequirementsKHR");
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_EGL, *out_session);
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_egl(log, sys, egl, *out_session);
	}
#endif

#ifdef XR_USE_GRAPHICS_API_D3D11
	XrGraphicsBindingD3D11KHR const *d3d11 =
	    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, XrGraphicsBindingD3D11KHR);
	if (d3d11 != NULL) {
		// we know the fields of this struct are OK by now since they were checked with XrSessionCreateInfo

		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called xrGetD3D11GraphicsRequirementsKHR");
		}
		XrResult result = oxr_d3d11_check_device(log, sys, d3d11->device);

		if (!XR_SUCCEEDED(result)) {
			return result;
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_D3D11, *out_session);

		// Log which compositor path we're taking (use U_LOG_IFL_I to always log)
		U_LOG_IFL_I(U_LOGGING_INFO, "D3D11 session creation - checking compositor options...");

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
		// Check if D3D11 native compositor should be used (bypasses Vulkan)
		if (oxr_d3d11_native_compositor_supported(sys, xsi->external_window_handle)) {
			// Create session without Vulkan compositor
			xrt_result_t xret = xrt_system_create_session(sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
				return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
			}
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create xrt_session! '%i'", xret);
			}
			// Use D3D11 native compositor - no Vulkan involvement
			const void *tt_binding = NULL;
#ifdef OXR_HAVE_DXR_win32_window_binding
			tt_binding = oxr_texture_target_find_binding(createInfo);
#endif
			return oxr_session_populate_d3d11_native(log, sys, d3d11, xsi->external_window_handle,
			                                          xsi->shared_texture_handle,
			                                          xsi->transparent_background_enabled,
			                                          xsi->bound_display_id, tt_binding,
			                                          *out_session);
		}
#else
		U_LOG_IFL_I(U_LOGGING_INFO, "D3D11 native compositor NOT compiled in (XRT_HAVE_D3D11_NATIVE_COMPOSITOR not defined)");
#endif
		// Fall back to Vulkan-backed D3D11 compositor
		U_LOG_IFL_I(U_LOGGING_INFO, "Using IPC D3D11 client compositor (server-side rendering)");
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_d3d11(log, sys, d3d11, *out_session);
	}
#endif

#ifdef XR_USE_GRAPHICS_API_D3D12
	XrGraphicsBindingD3D12KHR const *d3d12 =
	    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_GRAPHICS_BINDING_D3D12_KHR, XrGraphicsBindingD3D12KHR);
	if (d3d12 != NULL) {
		// we know the fields of this struct are OK by now since they were checked with XrSessionCreateInfo

		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called xrGetD3D12GraphicsRequirementsKHR");
		}
		XrResult result = oxr_d3d12_check_device(log, sys, d3d12->device);

		if (!XR_SUCCEEDED(result)) {
			return result;
		}


		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_D3D12, *out_session);

		U_LOG_IFL_I(U_LOGGING_INFO, "D3D12 session creation - checking compositor options...");

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
		// Check if D3D12 native compositor should be used (bypasses Vulkan)
		if (oxr_d3d12_native_compositor_supported(sys, xsi->external_window_handle)) {
			xrt_result_t xret = xrt_system_create_session(sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
				return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
			}
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create xrt_session! '%i'", xret);
			}
			// XR_DXR_win32_window_binding v9 (ADR-060, #2382): the texture target binding.
			const void *tt_binding = NULL;
#ifdef OXR_HAVE_DXR_win32_window_binding
			tt_binding = oxr_texture_target_find_binding(createInfo);
#endif
			return oxr_session_populate_d3d12_native(log, sys, d3d12, xsi->external_window_handle,
			                                         xsi->shared_texture_handle,
			                                         xsi->transparent_background_enabled,
			                                         xsi->bound_display_id, tt_binding,
			                                         *out_session);
		}
#else
		U_LOG_IFL_I(U_LOGGING_INFO, "D3D12 native compositor NOT compiled in");
#endif
		// Fall back to Vulkan-backed D3D12 compositor
		U_LOG_IFL_I(U_LOGGING_INFO, "Using IPC D3D12 client compositor (server-side rendering)");
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_session_populate_d3d12(log, sys, d3d12, *out_session);
	}
#endif

#ifdef XR_USE_GRAPHICS_API_METAL
	XrGraphicsBindingMetalKHR const *metal =
	    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_GRAPHICS_BINDING_METAL_KHR, XrGraphicsBindingMetalKHR);
	if (metal != NULL) {
		OXR_CHECK_XSYSC(log, sys);

		if (!sys->gotten_requirements) {
			return oxr_error(log, XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING,
			                 "Has not called xrGetMetalGraphicsRequirementsKHR");
		}

		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_METAL, *out_session);

		U_LOG_IFL_I(U_LOGGING_INFO, "Metal session creation - checking compositor options...");

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
		// Check if Metal native compositor should be used (bypasses Vulkan)
		if (oxr_metal_native_compositor_supported(sys, xsi->external_window_handle)) {
			xrt_result_t xret = xrt_system_create_session(sys->xsys, xsi, &(*out_session)->xs, NULL);
			if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
				return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
			}
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create xrt_session! '%i'", xret);
			}

			// Set ext_app_mode before early return (this path bypasses the common code below).
			// Must match the common-path check: include readback_callback (our plugin always
			// sets it even before creating the shared IOSurface).
			(*out_session)->has_external_window =
			    (xsi->external_window_handle != NULL || xsi->readback_callback != NULL ||
			     xsi->shared_texture_handle != NULL);
			U_LOG_I("Metal native: external_window=%p, readback=%p, shared_tex=%p, has_ext=%d",
			        xsi->external_window_handle, (void *)xsi->readback_callback,
			        xsi->shared_texture_handle, (*out_session)->has_external_window);
			if ((*out_session)->has_external_window) {
				struct xrt_device *head = GET_XDEV_BY_ROLE((*out_session)->sys, head);
				if (head != NULL) {
					xrt_device_set_property(head, XRT_DEVICE_PROPERTY_EXT_APP_MODE, 1);
					(*out_session)->ext_app_mode_set = true; // cleared at session destroy (#2619)
				}
			}

			// Offscreen mode: Cocoa binding present with viewHandle=NULL
			// but readback or shared texture requested.
			bool offscreen = (xsi->external_window_handle == NULL) &&
			                 (xsi->readback_callback != NULL || xsi->shared_texture_handle != NULL);

			XrResult mret = oxr_session_populate_metal_native(
			    log, sys, metal, xsi->external_window_handle, offscreen, xsi->shared_texture_handle,
			    xsi->transparent_background_enabled, xsi->bound_display_id, *out_session);
			if (mret != XR_SUCCESS) {
				return mret;
			}

			// ADR-050: the runtime owns the window's drag + resize unless the
			// app chained XrCocoaWindowPlacementInfoDXR with APP_OWNED.
			oxr_session_metal_native_setup_window_placement(
			    *out_session, oxr_cocoa_window_placement_app_owned(createInfo));
			return XR_SUCCESS;
		}
#else
		U_LOG_IFL_I(U_LOGGING_INFO, "Metal native compositor NOT compiled in (XRT_HAVE_METAL_NATIVE_COMPOSITOR not defined)");
#endif
		// Fall back to Vulkan-backed Metal compositor
		U_LOG_IFL_I(U_LOGGING_INFO, "Using Vulkan compositor for Metal session");
		OXR_CREATE_XRT_SESSION_AND_NATIVE_COMPOSITOR(log, xsi, *out_session);
		return oxr_error(log, XR_ERROR_GRAPHICS_DEVICE_INVALID,
		                 "Metal without native compositor is not yet supported");
	}
#endif

	/*
	 * Add any new graphics binding structs here - before the headless
	 * check. (order for non-headless checks not specified in standard.)
	 * Any new addition will also need to be added to
	 * oxr_verify_XrSessionCreateInfo and have its own associated verify
	 * function added.
	 */

#ifdef OXR_HAVE_MND_headless
	if (sys->inst->extensions.MND_headless) {
		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_HEADLESS, *out_session);
		(*out_session)->compositor = NULL;
		(*out_session)->create_swapchain = NULL;

		xrt_result_t xret = xrt_system_create_session(sys->xsys, xsi, &(*out_session)->xs, NULL);
		if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
			return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
		}
		if (xret != XRT_SUCCESS) {
			return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create xrt_session! '%i'", xret);
		}

		return XR_SUCCESS;
	}
#endif

#ifdef OXR_HAVE_DXR_spatial_workspace
	// Phase 2.I-followup: workspace controllers need
	// an IPC-mode session to dispatch xrActivateSpatialWorkspaceDXR etc. but
	// never render swapchains. Allow xrCreateSession with no graphics binding
	// when the instance enabled XR_DXR_spatial_workspace — the runtime still
	// allocates the IPC client compositor for transport, but skips the
	// graphics-API wrapping so no redundant client window is created.
	if (sys->inst->extensions.DXR_spatial_workspace) {
		OXR_CHECK_XSYSC(log, sys);
		OXR_SESSION_ALLOCATE_AND_INIT(log, sys, OXR_SESSION_GRAPHICS_EXT_WORKSPACE_CONTROLLER, *out_session);
		(*out_session)->compositor = NULL;
		(*out_session)->create_swapchain = NULL;

		// Mark the session so the service-side compositor skips registering
		// it as a renderable tile in its own workspace. Otherwise the controller
		// shows up as a slot titled with its own application name inside the
		// workspace it is supposed to be controlling.
		struct xrt_session_info local_xsi = *xsi;
		local_xsi.is_workspace_controller = true;

		xrt_result_t xret = xrt_system_create_session(sys->xsys, &local_xsi, &(*out_session)->xs,
		                                              &(*out_session)->xcn);
		if (xret == XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED) {
			return oxr_error(log, XR_ERROR_LIMIT_REACHED, "Per instance multi-session not supported.");
		}
		if (xret != XRT_SUCCESS) {
			return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
			                 "Failed to create workspace-controller session! '%i'", xret);
		}
		U_LOG_I("Created workspace-controller session (no graphics binding, no client window)");
		return XR_SUCCESS;
	}
#endif

	return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
	                 "(createInfo->next->type) doesn't contain a valid "
	                 "graphics binding structs");
}

#ifdef XRT_BUILD_DRIVER_QWERTY
static void
seed_legacy_camera_profile(struct oxr_session *sess, bool profile_external_binding)
{
	// The first eligible native camera session seeds its instance. Headless-only
	// instances never seed; headless siblings of an eligible native session share
	// the same head/tuning. External/bridge/workspace sessions do not trigger it.
	bool native = sess->is_d3d11_native_compositor || sess->is_d3d12_native_compositor ||
	              sess->is_gl_native_compositor || sess->is_vk_native_compositor ||
	              sess->is_metal_native_compositor;
	if (!native || sess->xcn == NULL || profile_external_binding || sess->is_bridge_relay ||
	    (sess->sys->xsysc != NULL && sess->sys->xsysc->info.workspace_mode))
		return;
#ifdef OXR_HAVE_DXR_display_info
	if (sess->sys->inst->extensions.DXR_display_info)
		return;
#endif
	struct qwerty_view_state state = {0};
	if (!qwerty_get_view_state(sess->sys->xsysd->xdevs, sess->sys->xsysd->xdev_count, &state) || !state.camera_mode)
		return;
	// The qwerty head/tuning belongs to the instance. Claim its one lookup
	// before any file I/O; concurrent session creation must not reseed it.
	struct oxr_instance *inst = sess->sys->inst;
	os_mutex_lock(&inst->sessions_mutex);
	bool already_checked = inst->camera_profile_checked;
	inst->camera_profile_checked = true;
	os_mutex_unlock(&inst->sessions_mutex);
	if (already_checked)
		return;
	float width = 0.0f, height = 0.0f;
	struct xrt_window_metrics metrics = {0};
	if (oxr_session_get_window_metrics(sess, &metrics) && metrics.valid && metrics.window_width_m > 0.0f &&
	    metrics.window_height_m > 0.0f) {
		width = metrics.window_width_m;
		height = metrics.window_height_m;
	} else {
		oxr_session_get_display_dimensions(sess, &width, &height);
	}
	float aspect = height > 0.0f ? width / height : 0.0f;
	struct u_camera_profile profile;
	char error[192] = {0};
	enum u_camera_profile_result result = u_camera_profile_load_for_process(aspect, &profile, error, sizeof(error));
	if (result == U_CAMERA_PROFILE_NONE)
		return;
	if (result == U_CAMERA_PROFILE_INVALID) {
		U_LOG_W("Legacy camera profile ignored: %s", error);
		return;
	}
	if (error[0] != '\0') {
		// #2450: the known keys still apply; name the skipped ones once.
		U_LOG_W("Legacy camera profile: %s", error);
	}
	if (!(state.nominal_viewer_z > 0.0f) || !isfinite(state.nominal_viewer_z)) {
		U_LOG_W("Legacy camera profile ignored: nominal viewer distance is unavailable");
		return;
	}
	struct dxr_camera_rig rig = {
	    .ipd_factor = profile.ipd_factor,
	    .parallax_factor = profile.parallax_factor,
	    .inv_convergence_distance = profile.inv_convergence_distance,
	    .half_tan_vfov = profile.half_tan_vfov,
	    .m2v = profile.m2v,
	};
	struct dxr_rig_display_info display = {height, aspect, state.nominal_viewer_z};
	dxr_rig_clamp_for_comfort(&rig, &display, 0.0f);
	profile.inv_convergence_distance = rig.inv_convergence_distance;
	// Chained per-locate rigs still win in view_rig_update_from_chain; this only
	// seeds the existing qwerty fallback and its Space reset target.
	bool applied = qwerty_set_camera_profile(sess->sys->xsysd->xdevs, sess->sys->xsysd->xdev_count, &profile);
	if (applied) {
		U_LOG_W(
		    "Legacy camera profile: ipd=%.6g parallax=%.6g convergenceDiopters=%.6g verticalFov=%.6g "
		    "metersToVirtual=%.6g pitchDegrees=%.6g pullbackMeters=%.6g",
		    profile.ipd_factor, profile.parallax_factor, profile.inv_convergence_distance,
		    2.0f * atanf(profile.half_tan_vfov), profile.m2v, profile.pitch_rad * (180.0f / 3.14159265f),
		    profile.pullback_m);
	}
}
#endif

XrResult
oxr_session_create(struct oxr_logger *log,
                   struct oxr_system *sys,
                   const XrSessionCreateInfo *createInfo,
                   struct oxr_session **out_session)
{
	struct oxr_session *sess = NULL;

	struct xrt_session_info xsi = {0};
	const XrSessionCreateInfoOverlayEXTX *overlay_info = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_SESSION_CREATE_INFO_OVERLAY_EXTX, XrSessionCreateInfoOverlayEXTX);
	if (overlay_info) {
		xsi.is_overlay = true;
		xsi.flags = overlay_info->createFlags;
		xsi.z_order = overlay_info->sessionLayersPlacement;
	}

#ifdef XRT_OS_WINDOWS
	// Parse XR_DXR_win32_window_binding extension - allows app to provide its own window,
	// offscreen readback callback, or shared GPU texture handle
	const XrWin32WindowBindingCreateInfoDXR *target_info = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR, XrWin32WindowBindingCreateInfoDXR);
	if (target_info) {
#ifdef OXR_HAVE_DXR_win32_window_binding
		// v9 (ADR-060): a texture target binding's valid usage, before any
		// of the binding is acted on.
		XrResult tt_ret = oxr_texture_target_verify_create(log, createInfo);
		if (tt_ret != XR_SUCCESS) {
			return tt_ret;
		}
#endif
		if (target_info->windowHandle) {
			xsi.external_window_handle = (void *)target_info->windowHandle;
		}
		if (target_info->readbackCallback) {
			xsi.readback_callback = target_info->readbackCallback;
			xsi.readback_userdata = target_info->readbackUserdata;
		}
		if (target_info->sharedTextureHandle) {
			xsi.shared_texture_handle = target_info->sharedTextureHandle;
		}
		if (target_info->transparentBackgroundEnabled) {
			xsi.transparent_background_enabled = true;
			// #551: exclude the app window from the vendor DP's WGC desktop
			// capture so the DP composites its weave over the desktop BEHIND
			// the window (compose-under-bg), not the window's own content.
			// SetWindowDisplayAffinity must run in the window-OWNING process —
			// the OpenXR layer runs in the app's process, so this works even
			// when the DP runs out-of-process in the service for an IPC client
			// (there the service-side DP gets ACCESS_DENIED and detects this
			// pre-set affinity instead of falling back to chroma-key, #551).
			// WDA_EXCLUDEFROMCAPTURE needs Win10 2004+; on older OS the call
			// fails and the DP keeps chroma-key — graceful.
			if (target_info->windowHandle) {
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
				if (!SetWindowDisplayAffinity((HWND)target_info->windowHandle,
				                              WDA_EXCLUDEFROMCAPTURE)) {
					U_LOG_W(
					    "xrCreateSession: SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) "
					    "failed (err=%lu) — DP compose-under-bg disabled for this window",
					    (unsigned long)GetLastError());
				}
			}
		}
	} else {
		// #833: no window binding at all — a HOSTED session, where the runtime
		// self-creates the window. `transparent_background_enabled` is reachable
		// ONLY from this chain, so a hosted session is opaque by construction and
		// there is no way for the app to ask otherwise.
		//
		// Say so, because the failure is otherwise SILENT: an app that sets
		// DISPLAYXR_TRANSPARENT_BG (or submits ALPHA_BLEND) gets an opaque session
		// with no diagnostic, and an A/B run that way produces two identical arms
		// that read as "the transparency flag does nothing" when in fact it was
		// never armed in either arm. A void result wearing the costume of a null
		// one. One line at create is cheap; the confusion it prevents is not.
		U_LOG_W(
		    "xrCreateSession: no XR_DXR_win32_window_binding — hosted session, runtime-created "
		    "window. Transparent background is UNAVAILABLE here (compose-under-bg needs an "
		    "app-supplied HWND); DISPLAYXR_TRANSPARENT_BG / ALPHA_BLEND will have no effect.");
	}
#endif

#ifdef XRT_OS_MACOS
	// Parse XR_DXR_cocoa_window_binding extension - allows app to provide its own NSView
	// or offscreen readback (viewHandle=NULL + readbackCallback)
	const XrCocoaWindowBindingCreateInfoDXR *macos_target_info = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR, XrCocoaWindowBindingCreateInfoDXR);
	if (macos_target_info) {
		U_LOG_W("Cocoa binding parsed: viewHandle=%p, readback=%p, sharedIOSurface=%p",
		        macos_target_info->viewHandle,
		        (void *)macos_target_info->readbackCallback,
		        macos_target_info->sharedIOSurface);
		if (macos_target_info->viewHandle) {
			xsi.external_window_handle = (void *)macos_target_info->viewHandle;
		}
		if (macos_target_info->readbackCallback) {
			xsi.readback_callback = macos_target_info->readbackCallback;
			xsi.readback_userdata = macos_target_info->readbackUserdata;
		}
		if (macos_target_info->sharedIOSurface) {
			xsi.shared_texture_handle = macos_target_info->sharedIOSurface;
		}
		if (macos_target_info->transparentBackgroundEnabled) {
			xsi.transparent_background_enabled = true;
		}
	} else {
		U_LOG_W("No cocoa window binding found in session create chain");
	}
#endif

#if defined(OXR_HAVE_DXR_xlib_window_binding)
	// Parse XR_DXR_xlib_window_binding extension (desktop Linux) — only the
	// transparent-background opt-in is read here (upstream, where xsi is
	// mutable). The Display/Window pair is resolved later, in the vk_native
	// branch of oxr_session_populate_graphics, and packed into a
	// comp_vk_native_xlib_handle. Sibling of the win32/cocoa flags above.
	const XrXlibWindowBindingCreateInfoDXR *xlib_target_info = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_XLIB_WINDOW_BINDING_CREATE_INFO_DXR, XrXlibWindowBindingCreateInfoDXR);
	if (xlib_target_info != NULL && xlib_target_info->transparentBackgroundEnabled) {
		xsi.transparent_background_enabled = true;
	}
#endif

#if defined(OXR_HAVE_DXR_wayland_surface_binding)
	// Wayland transparency opt-in (WS3b) — sibling of the xlib block above.
	const XrWaylandSurfaceBindingCreateInfoDXR *wayland_target_info = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_WAYLAND_SURFACE_BINDING_CREATE_INFO_DXR, XrWaylandSurfaceBindingCreateInfoDXR);
	if (wayland_target_info != NULL && wayland_target_info->transparentBackgroundEnabled) {
		xsi.transparent_background_enabled = true;
	}
#endif

#if defined(OXR_HAVE_DXR_android_surface_binding)
	// XR_DXR_android_surface_binding (#1037, ADR-036 D2): the app hands us its
	// OWN Surface. Resolve it here (upstream, where xsi is still mutable) and
	// publish it through android_globals, which is the same channel the
	// vk_native target polls per frame to (re)build its VkSurfaceKHR. The
	// window then flows to the compositor as xsi.external_window_handle, so
	// oxr_session_gfx_vk_native's runtime-spawned-SurfaceView branch is skipped
	// and stays what it now is: the `_hosted` fullscreen fallback.
	//
	// The reference taken here is adopted by the session below
	// (sess->android_bound_window) — assigned after oxr_session_create_impl so
	// the create path can't leak it on an early error, because the release is
	// keyed on the session existing.
	void *android_bound_window = NULL;
	const XrAndroidSurfaceBindingCreateInfoDXR *android_binding = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR, XrAndroidSurfaceBindingCreateInfoDXR);
	if (android_binding != NULL) {
		oxr_android_surface_publish(log, NULL, android_binding, &android_bound_window);
		if (android_bound_window != NULL) {
			xsi.external_window_handle = android_bound_window;
		}
		if (android_binding->transparentBackgroundEnabled) {
			xsi.transparent_background_enabled = true;
		}
	}
#endif

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget: enabling the extension IS the opt-in. The
	// background preview fetch + neutrality analysis is real per-frame work on
	// the render thread, so it must never run for a session that did not ask
	// for it - and an app that did not ask still gets the conservative
	// zero-default from the locate path, i.e. today's behaviour exactly.
	xsi.rear_depth_budget_requested = sys->inst->extensions.DXR_depth_budget;
#endif

#ifdef OXR_HAVE_DXR_app_share
	// XR_DXR_app_share spec §5: the app's own opt-out from every share. It
	// travels on the session's IPC connection, or in the registration of an
	// in-process session's service link (ADR-061 arm 2).
	if (sys->inst->extensions.DXR_app_share) {
		const XrSessionShareabilityDXR *sh =
		    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_SESSION_SHAREABILITY_DXR, XrSessionShareabilityDXR);
		if (sh != NULL && sh->shareable == XR_FALSE) {
			xsi.app_share_not_shareable = true;
			U_LOG_W("XR_DXR_app_share: this session opted out of app share (XrSessionShareabilityDXR)");
		}
	}
#endif

	U_LOG_W("xsi after parsing: external_window=%p, readback=%p, shared_tex=%p",
	        xsi.external_window_handle, (void *)xsi.readback_callback, xsi.shared_texture_handle);

#ifdef XRT_OS_WINDOWS
	// Workspace mode: resize the app's HWND to fill the display BEFORE the IPC call.
	// This must happen client-side because SetWindowPos sends synchronous WM messages
	// to the target window — if done server-side during session_create, the client's
	// thread is blocked waiting for the IPC response and can't process WM, deadlocking.
	{
		const char *workspace_session = getenv("DISPLAYXR_WORKSPACE_SESSION");
		// Only apply borderless+hide when workspace mode is currently active.
		// After workspace_deactivate, info.workspace_mode is false — apps that
		// recreate their session (e.g., after LOSS_PENDING) come up in
		// standalone mode with a normal visible HWND.
		if (workspace_session != NULL && strcmp(workspace_session, "1") == 0 &&
		    xsi.external_window_handle != NULL && sys->xsysc != NULL &&
		    sys->xsysc->info.workspace_mode) {
			HWND hwnd = (HWND)xsi.external_window_handle;
			// Workspace mode: just hide the HWND, keep decorations and size
			// intact. On hot-switch deactivate, ShowWindowAsync(SW_SHOW)
			// reveals it as a normal decorated window. The compositor's
			// auto-resize handler adapts the swap chain to client rect.
			ShowWindow(hwnd, SW_HIDE);
			U_LOG_W("Workspace session: HWND %p hidden (decorations preserved)", hwnd);
		}
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	// Desktop-Linux twin of the SW_HIDE block above, same gate: in a workspace
	// session the service composites this app, so its own window must not show.
	// X11 windows are withdrawn here; an app-owned Wayland surface cannot be
	// unmapped safely from outside the app (see oxr_workspace_window_linux.c),
	// so that leg only logs and relies on the app not mapping it. A later
	// standalone session on a window withdrawn here maps it again.
	{
		const char *workspace_session = getenv("DISPLAYXR_WORKSPACE_SESSION");
		bool ws_active = workspace_session != NULL && strcmp(workspace_session, "1") == 0 &&
		                 sys->xsysc != NULL && sys->xsysc->info.workspace_mode;
		void *ws_x_display = NULL;
		unsigned long ws_x_window = 0;
		bool ws_have_wayland = false;
#if defined(OXR_HAVE_DXR_xlib_window_binding)
		const XrXlibWindowBindingCreateInfoDXR *ws_xlib = OXR_GET_INPUT_FROM_CHAIN(
		    createInfo, XR_TYPE_XLIB_WINDOW_BINDING_CREATE_INFO_DXR, XrXlibWindowBindingCreateInfoDXR);
		if (ws_xlib != NULL) {
			ws_x_display = (void *)ws_xlib->xDisplay;
			ws_x_window = (unsigned long)ws_xlib->window;
		}
#endif
#if defined(OXR_HAVE_DXR_wayland_surface_binding)
		const XrWaylandSurfaceBindingCreateInfoDXR *ws_wl = OXR_GET_INPUT_FROM_CHAIN(
		    createInfo, XR_TYPE_WAYLAND_SURFACE_BINDING_CREATE_INFO_DXR, XrWaylandSurfaceBindingCreateInfoDXR);
		ws_have_wayland = ws_wl != NULL && ws_wl->wlSurface != NULL;
		if (ws_have_wayland) {
			// The Wayland binding wins over an (implausible) xlib one,
			// matching oxr_session_create_impl's precedence.
			ws_x_display = NULL;
			ws_x_window = 0;
		}
#endif
		oxr_workspace_linux_app_window_on_session_create(ws_x_display, ws_x_window, ws_have_wayland, ws_active);
	}
#endif

#ifdef OXR_HAVE_DXR_display_info
	if (sys->inst->extensions.DXR_display_info && sys->inst->extensions.MND_headless) {
		xsi.is_bridge_relay = true;
	}
#endif

#ifdef OXR_HAVE_DXR_spatial_workspace
	// Phase 2.C: any session enabling XR_DXR_spatial_workspace is a workspace
	// controller — even when it provides a graphics binding (e.g. shell with
	// D3D11 for chrome rendering, or workspace_minimal_d3d11_win as an API
	// smoke). The d3d11_service compositor uses this flag to skip
	// slot-registering the controller as a renderable tile.
	if (sys->inst->extensions.DXR_spatial_workspace) {
		xsi.is_workspace_controller = true;
	}
#endif

#ifdef OXR_HAVE_DXR_display_info
	// XrSessionDisplayBindingDXR (spec v22, multi-screen M1): validate before
	// anything is created so a bad id fails cleanly. 0 = runtime decides.
	uint64_t bound_display_id = 0;
	struct xrt_screen bound_display;
	memset(&bound_display, 0, sizeof(bound_display));
	const XrSessionDisplayBindingDXR *display_binding =
	    OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_SESSION_DISPLAY_BINDING_DXR, XrSessionDisplayBindingDXR);
	if (display_binding != NULL && sys->inst->extensions.DXR_display_info && display_binding->displayId != 0) {
		struct xrt_screen_list screens;
		oxr_system_get_screens(sys, &screens);
		const struct xrt_screen *found = xrt_screen_list_find(&screens, display_binding->displayId);
		if (found == NULL) {
			return oxr_error(log, XR_ERROR_VALIDATION_FAILURE,
			                 "(XrSessionDisplayBindingDXR::displayId == 0x%016llx) is not a display "
			                 "xrEnumerateDisplaysDXR reports",
			                 (unsigned long long)display_binding->displayId);
		}
		bound_display_id = display_binding->displayId;
		bound_display = *found;
	}
#endif

#ifdef OXR_HAVE_DXR_display_info
	// #2218: the in-process compositor creates its display processor from the bound display.
	xsi.bound_display_id = bound_display_id;
#endif

	/* Try allocating and populating. */
	XrResult ret = oxr_session_create_impl(log, sys, createInfo, &xsi, &sess);
	if (ret != XR_SUCCESS) {
		if (sess != NULL) {
			/* clean up allocation first */
			XrResult cleanup_result = oxr_handle_destroy(log, &sess->handle);
			assert(cleanup_result == XR_SUCCESS);
			(void)cleanup_result;
		}
		return ret;
	}

#ifdef OXR_HAVE_DXR_win32_window_binding
	// v9 (ADR-060): say so when a texture target binding is not honoured.
	oxr_texture_target_note_ignored(sess, createInfo);
#endif

	/*
	 * Track whether this session has an APP-PROVIDED window / readback / shared
	 * texture — i.e. is it an extension (`_handle`/`_texture`) session, or a
	 * `_hosted` one whose window the runtime owns?
	 *
	 * This used to be a plain assignment from `xsi` alone, which OVERWROTE the
	 * answer the graphics backend had already reached. On desktop Linux that was
	 * always the wrong answer: `oxr_session_populate_vk_native()` sets the flag
	 * from its `window_handle`, which for XR_DXR_xlib_window_binding /
	 * XR_DXR_wayland_surface_binding is a stack-local
	 * `comp_vk_native_xlib_handle` / `comp_vk_native_wayland_handle` decoded in
	 * `oxr_session_create_impl` — deliberately NOT stored in `xsi`. `xsi`'s three
	 * pointer slots are all NULL for such a session, so every Linux `_handle`
	 * app was classified as HOSTED: xrLocateViews took the qwerty-synthesis and
	 * space-chain branches meant for a runtime-owned window
	 * (`server_display_relative` false) and the qwerty device stayed bound to it.
	 *
	 * Why the pointer is not simply stuffed into `xsi.external_window_handle`:
	 * that field is dereferenced as an HWND (the workspace resize + modal init
	 * below) and as an NSView, and `comp_multi_compositor.c` hands it to
	 * `comp_target` factories as a platform window. A Linux Display + Window
	 * pair there would be a foreign pointer to those consumers — and a dangling
	 * one besides, since both handle structs are locals the compositor copies
	 * synchronously. Deriving the BOOL from both sources leaves every
	 * platform-specific dereference exactly as gated as it is today.
	 *
	 * The desktop-Linux qualifier inside the helper is load-bearing in the other
	 * direction: on Android the same backend flag describes a RUNTIME-created
	 * hosted SurfaceView, which must stay classified as hosted.
	 *
	 * Consumers audited — oxr_session_frame_end.c (window-space / local-2D /
	 * zones gates), oxr_display_zones.c (caps), oxr_input.c (qwerty gate),
	 * oxr_mcp_tools.c (reporting) and the xrLocateViews rig branches — all read
	 * it as a bool; none dereferences anything. The three layer gates also OR in
	 * `is_vk_native_compositor`, so zones / local-2D admission on Linux is
	 * unchanged by this.
	 */
#if defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
	const bool desktop_linux = true;
#else
	const bool desktop_linux = false;
#endif
	// ADR-061 spec §5: an in-process session sends the opt-out on its service link.
	sess->app_share_opt_out = xsi.app_share_not_shareable;

	sess->has_external_window =
	    oxr_session_has_external_window_binding(desktop_linux, sess->has_external_window, &xsi);

	// One line per session (a create is a lifecycle event, not a hot path): the
	// class this session was actually given. The absence of any such line is
	// what let the Linux misclassification sit unnoticed.
	U_LOG_W("Session class: %s (has_external_window=%d; xsi.external_window=%p, readback=%p, shared_tex=%p)",
	        sess->has_external_window ? "APP-PROVIDED window/surface/texture"
	                                  : "HOSTED - the runtime owns the window",
	        (int)sess->has_external_window, xsi.external_window_handle, (void *)xsi.readback_callback,
	        xsi.shared_texture_handle);

#ifdef XRT_BUILD_DRIVER_QWERTY
	// The legacy-camera-profile gate wants exactly the classification above; it
	// used to call the helper itself because the assignment here had already
	// discarded the backend's answer.
	const bool profile_external_binding = sess->has_external_window;
#endif

#if defined(OXR_HAVE_DXR_android_surface_binding)
	// Adopt the ANativeWindow reference the binding parse took, so session
	// destroy (and every later xrSetAndroidSurfaceDXR) releases exactly one.
	sess->android_bound_window = android_bound_window;
	/*
	 * #1401 review: the mini-window hint block is written from two app threads
	 * (the geometry channel and xrWaitFrame's coalesced flush), so it needs its
	 * own lock. Created here rather than in the impl because nothing can reach
	 * the block until this function hands the handle back.
	 */
	if (os_mutex_init(&sess->android_hint_mutex) == 0) {
		sess->android_hint_mutex_ready = true;
	} else {
		oxr_warn(log,
		         "XR_DXR_android_surface_binding: could not create the layout-hint mutex; "
		         "mini-window layout hints are disabled for this session (#1401)");
	}
#endif
	sess->is_bridge_relay = xsi.is_bridge_relay;

#ifdef OXR_HAVE_DXR_display_info
	// #2322: the raw view contract for a hosted session, by explicit opt-in.
	// Only an in-process hosted session of a display-aware app qualifies: a
	// legacy app has no use for display-relative eyes, and over IPC the
	// server's per-view poses for a hosted client are head-local, not
	// plane-relative (the client cannot pass them through).
	{
		const bool service_mode = sys->xsysc != NULL && sys->xsysc->info.is_service_mode;
		if (oxr_hosted_raw_views_eligible(debug_get_bool_option_hosted_raw_views(), sess->has_external_window,
		                                  sess->is_bridge_relay, service_mode,
		                                  sys->inst->extensions.DXR_display_info)) {
			sess->hosted_raw_views = true;
			U_LOG_W(
			    "DXR_HOSTED_RAW_VIEWS: this hosted session takes the RAW view contract - XrView.pose is "
			    "the display processor's eyes relative to the display plane, identity orientation "
			    "(ADR-024 Amendment 1, #2322)");
		} else if (debug_get_bool_option_hosted_raw_views() && !sess->has_external_window) {
			U_LOG_W(
			    "DXR_HOSTED_RAW_VIEWS is set but ignored for this session (display_info=%d, "
			    "service_mode=%d, bridge_relay=%d): only an in-process hosted session of an "
			    "XR_DXR_display_info app takes it",
			    (int)sys->inst->extensions.DXR_display_info, (int)service_mode, (int)sess->is_bridge_relay);
		}
	}
#endif

#ifdef OXR_HAVE_DXR_display_info
	if (bound_display_id != 0) {
		sess->bound_display_id = bound_display_id;
		const bool is_default = (bound_display.flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) != 0;
		// Bound to the system default = today's behaviour exactly. Bound
		// elsewhere: that display's size and nominal viewer drive the
		// session's display-scoped Kooima (M1); an in-process compositor weaves
		// with that display's plug-in (#2218); over IPC the service's own DP still
		// does, and per-view display bindings are M3.
		sess->bound_display_overrides =
		    !is_default && bound_display.info.width_m > 0.0f && bound_display.info.height_m > 0.0f;
		sess->bound_display_info = bound_display.info;
		U_LOG_W(
		    "xrCreateSession: XrSessionDisplayBindingDXR -> display 0x%016llx ('%s', plug-in '%s', %.4f x %.4f "
		    "m, "
		    "nominal z %.3f m)%s",
		    (unsigned long long)bound_display_id, bound_display.device_name, bound_display.plugin_id,
		    bound_display.info.width_m, bound_display.info.height_m, bound_display.info.nominal_viewer_z_m,
		    is_default ? " — the system default display, nothing changes"
		    : sess->bound_display_overrides
		        ? " — its size + nominal viewer back this session's display-scoped Kooima; an in-process "
		          "session weaves with this display's plug-in (#2218), over IPC the service still weaves "
		          "with its own display processor"
		        : " — its physical size is unknown, so the session keeps the system default display's "
		          "Kooima inputs");
	}
#endif

	// Multi-screen (M2/M6, macOS): hand the in-process compositor the screen
	// list (and the registry it was built from) so it can weave a window per
	// screen. Re-run on every display-topology change (ADR-047 Amendment 8).
	oxr_session_push_screens(log, sess, true);

#ifdef XRT_OS_WINDOWS
	// Multi-screen M6/M3 over IPC (ADR-047 Amendment 3): the D3D11 service
	// weaves a direct client's window per screen the same way. It owns the
	// screen registry, so only the session's pin crosses the wire. Asked for
	// only where a window can split at all (two DP-backed screens: the set
	// capacity), so a single-screen box never sends it and never pays the
	// per-locate table fetch.
	if (sys->xsysc != NULL && sys->xsysc->info.is_service_mode && sys->xsysc->xmcc == NULL && sess->xcn != NULL &&
	    !sess->is_bridge_relay && !xsi.is_workspace_controller && sys->multiview_set_capacity > 1) {
		uint64_t pinned = 0;
#ifdef OXR_HAVE_DXR_display_info
		pinned = bound_display_id;
#endif
		comp_ipc_client_compositor_segments_enable(&sess->xcn->base, pinned);
		sess->seg_ipc = true;
	}
#endif

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget: the create-info chain is gone by locate time, and
	// the rear-depth DEFAULT is a function of transparency, so remember it.
	sess->transparent_background = xsi.transparent_background_enabled;
#endif

#ifdef OXR_HAVE_DXR_display_info
	// Authoritative legacy WARN: fires only when the compromise view scale
	// computed in oxr_system_fill_in() will actually drive rendering — i.e.
	// a real session exists on an instance without XR_DXR_display_info.
	// Engine probe instances (created with zero extensions, then destroyed)
	// never reach this point, so they no longer emit a misleading "Legacy
	// app" WARN at xrCreateInstance.
	if (!sys->inst->extensions.DXR_display_info && sys->xsysc != NULL &&
	    sys->xsysc->info.legacy_app_tile_scaling) {
		U_LOG_W("LEGACY session: app did not enable XR_DXR_display_info - "
		        "compromise view scale %.2fx%.2f (%ux%u per view) is in effect",
		        sys->xsysc->info.legacy_view_scale_x, sys->xsysc->info.legacy_view_scale_y,
		        sys->xsysc->info.legacy_view_width_pixels, sys->xsysc->info.legacy_view_height_pixels);

		/*
		 * #1510: the one case the mode floor cannot fix. The app will submit
		 * two views into a wider grid and the compositor's under-submit clamp
		 * will paint the first two tiles, leaving the rest at the clear colour.
		 * That is the documented behaviour when a dev pin or the panel lease
		 * outranks the runtime — but it must never be SILENT, which was the
		 * whole complaint in the issue.
		 */
		if (sys->legacy_mode_unfillable) {
			struct xrt_device *lhead = GET_XDEV_BY_ROLE(sys, head);
			uint32_t idx = sys->legacy_rendering_mode_index;
			const char *name = "?";
			uint32_t views = 0;
			if (lhead != NULL && idx < lhead->rendering_mode_count) {
				name = lhead->rendering_modes[idx].mode_name;
				views = lhead->rendering_modes[idx].view_count;
			}
			U_LOG_W(
			    "LEGACY session in an UNFILLABLE rendering mode (#1510): mode %u ('%s') has "
			    "%u views, this session can submit 2 - the remaining tiles stay at the clear "
			    "colour. The mode floor could not move the display (device pins its mode, or "
			    "the panel lease owns it in service mode)",
			    idx, name, views);
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	// GH #227 Tier 0: when workspace mode hid the app HWND above (the
	// ShowWindow(SW_HIDE) site at line ~2669), install the CBT hook that
	// re-parents owned modal popups onto a visible offscreen owner so file
	// dialogs / MessageBoxes display correctly over the spatial workspace.
	// Same gate as the SW_HIDE block.
	{
		const char *workspace_session = getenv("DISPLAYXR_WORKSPACE_SESSION");
		if (workspace_session != NULL && strcmp(workspace_session, "1") == 0 &&
		    xsi.external_window_handle != NULL && sys->xsysc != NULL &&
		    sys->xsysc->info.workspace_mode) {
			oxr_workspace_modal_win32_init(sess, xsi.external_window_handle);
		}
	}
#endif

	// Tell the head device to return raw eye positions (no qwerty compose)
	// and disable qwerty input processing for _ext/_shared apps
	if (sess->has_external_window) {
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL) {
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_EXT_APP_MODE, 1);
			sess->ext_app_mode_set = true; // cleared at session destroy (#2619)
		}
#ifdef XRT_BUILD_DRIVER_QWERTY
		qwerty_set_process_keys(sess->sys->xsysd->xdevs, sess->sys->xsysd->xdev_count, false);
#endif
	}

	// Track whether this is an AppContainer app (Chrome WebXR)
	// Used to delay session state transitions for sandbox compatibility
#ifdef OXR_HAVE_EXT_win32_appcontainer_compatible
	sess->is_appcontainer = sys->inst->extensions.EXT_win32_appcontainer_compatible;
#else
	sess->is_appcontainer = false;
#endif

	// ADR-062 D4: XR_DXR_window_visibility opt-in / opt-out and the minimize default.
	oxr_session_window_visibility_init(log, sess, createInfo);

	// Initialize compositor visibility/focus from compositor info (IPC long-term fix)
	// This eliminates the race condition where events must be polled before flags are set
	if (sess->compositor != NULL) {
		sess->compositor_visible = sess->compositor->info.initial_visible;
		sess->compositor_focused = sess->compositor->info.initial_focused;
	}

	// Initialize last_rendering_mode_index to the device's current active mode
	// so that oxr_session_poll doesn't fire a spurious mode change event
	// before oxr_session_begin has a chance to sync it.
#ifdef OXR_HAVE_DXR_display_info
	{
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL && head->hmd != NULL) {
			sess->last_rendering_mode_index = head->hmd->active_rendering_mode_index;
			// ADR-066 C1: the table this session starts from; a later
			// generation is a live config switch (oxr_session_poll).
			sess->rendering_mode_generation = u_device_rendering_modes_generation(head);
			// Seed the hardware 2D/3D belief from the ACTIVE mode too. It was
			// zero-initialised ("2D") regardless of the panel, so on a display
			// that boots in its 3D mode the first xrRequestDisplayRenderingModeDXR
			// for a flat mode compared false against false, decided nothing had
			// changed, and never asked the display processor to drop to 2D —
			// the media player's idle-splash 2D borrow (#64) stayed woven on
			// Android. Only a later request BACK to 3D reached the plug-in, as
			// a no-op. hardware_display_3d is otherwise updated by successful
			// requests and by RENDERING_MODE_CHANGE session events.
			const uint32_t cur = head->hmd->active_rendering_mode_index;
			if (cur < head->rendering_mode_count) {
				sess->hardware_display_3d = head->rendering_modes[cur].hardware_display_3d;
			}
		}
	}
#endif

#ifdef XRT_BUILD_DRIVER_QWERTY
	seed_legacy_camera_profile(sess, profile_external_binding);
#endif

	// Everything is in order, start the state changes.
	oxr_session_change_state(log, sess, XR_SESSION_STATE_IDLE, 0);
	oxr_session_change_state(log, sess, XR_SESSION_STATE_READY, 0);

	// Publish the session to the MCP server (no-op when MCP is disabled).
	oxr_mcp_tools_attach_session(sess);

#ifdef OXR_HAVE_DXR_lift
	// ADR-053 (#2005): conv_hint_interest, the conversion prewarm trigger.
	oxr_lift_session_hint_interest(sess);
#endif

	*out_session = sess;

	return ret;
}

void
xrt_to_xr_pose(struct xrt_pose *xrt_pose, XrPosef *xr_pose)
{
	xr_pose->orientation.x = xrt_pose->orientation.x;
	xr_pose->orientation.y = xrt_pose->orientation.y;
	xr_pose->orientation.z = xrt_pose->orientation.z;
	xr_pose->orientation.w = xrt_pose->orientation.w;

	xr_pose->position.x = xrt_pose->position.x;
	xr_pose->position.y = xrt_pose->position.y;
	xr_pose->position.z = xrt_pose->position.z;
}

/*!
 * Report "no hand" the way the spec demands: `isActive` false *and* every
 * joint location — plus every joint velocity, when one is chained — with its
 * flags cleared.
 *
 * Locate Hand Joints: "If the returned isActive is false, it indicates the
 * hand tracker did not detect the hand input or the application lost input
 * focus. In this case, the runtime must return all jointLocations with
 * neither XR_SPACE_LOCATION_POSITION_VALID_BIT nor
 * XR_SPACE_LOCATION_ORIENTATION_VALID_BIT set."
 *
 * The runtime owns that contract, so it is enforced here rather than trusted
 * to the device: a `xrt_device::get_hand_tracking` may report
 * `is_active == false` while still handing back its last joint set with the
 * valid bits still set in `relation_flags`. An app is also entitled to pass
 * an uninitialised `jointLocations` array and read it back after a successful
 * call — which is exactly what the CTS `XR_EXT_hand_tracking-simple-queries`
 * "Query joint locations" case does, and how #1543 surfaced.
 *
 * @p ds is the chained `XrHandTrackingDataSourceStateEXT`, or NULL when the
 * app did not chain one (or `XR_EXT_hand_tracking_data_source` is not built
 * in). Its `isActive` must mirror @ref XrHandJointLocationsEXT::isActive —
 * the two cannot disagree about whether a hand was located — so an inactive
 * locate clears it here too. `dataSource` is left alone: it is only
 * meaningful once a source device is known, and the later exits have already
 * written it by the time they get here. (Quoting the extension by name: the
 * local `openxr.h` carries only the struct declaration, no prose, and no
 * OpenXR-CTS case for the extension is checked out on this box.)
 */
static void
oxr_hand_joints_report_inactive(XrHandJointLocationsEXT *locations,
                                XrHandJointVelocitiesEXT *vel,
                                XrHandTrackingDataSourceStateEXT *ds)
{
	locations->isActive = XR_FALSE;

	if (ds != NULL) {
		ds->isActive = XR_FALSE;
	}

	for (uint32_t i = 0; i < locations->jointCount; i++) {
		locations->jointLocations[i].locationFlags = 0;
	}

	if (vel == NULL) {
		return;
	}

	for (uint32_t i = 0; i < vel->jointCount; i++) {
		vel->jointVelocities[i].velocityFlags = 0;
	}
}

#ifdef OXR_HAVE_DXR_view_rig
/*!
 * XR_DXR_view_rig spec 4 (#2189): everything a rig-scoped joint locate needs —
 * the canvas the most recent view locate resolved (in service mode: the
 * SERVICE's), the physical display plane in the joint locate's base space at
 * the joint time, and the chained rig. Before the session's first view locate,
 * the session's own canvas (in-process; the same helper the views use) or the
 * full display (service mode — never a local window-rect derivation).
 * Returns false when the plane cannot be related to the base space (the
 * joints then stay in base space).
 */
static bool
hand_joints_resolve_rig(struct oxr_logger *log,
                        struct oxr_session *sess,
                        struct oxr_space *base_spc,
                        XrTime at_time,
                        struct m_view_rig_canvas *out_canvas,
                        struct xrt_pose *out_plane_base,
                        struct m_view_rig *out_rig,
                        int64_t *out_canvas_age_ns,
                        bool source_rig_local)
{
	*out_canvas_age_ns = -1; // no recorded canvas
	struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	if (head == NULL) {
		return false;
	}

	struct xrt_pose plane_origin = XRT_POSE_IDENTITY;
	// XR_DXR_view_rig spec 6: the follow the latest view locate composed, read
	// in the SAME critical section as its canvas + plane (the locate published
	// them together), so the joints use one view locate's geometry.
	bool follow_valid = false;
	struct xrt_pose follow_scaled = XRT_POSE_IDENTITY;
	os_mutex_lock(&sess->rig_canvas.lock);
	const bool recorded = sess->rig_canvas.valid;
	follow_valid = sess->rig_canvas.follow_valid;
	follow_scaled = sess->rig_canvas.follow_scaled;
	if (recorded) {
		*out_canvas = sess->rig_canvas.canvas;
		// The plane the base-space joints sit on: the rig plane when the
		// latest view locate chained a rig (RIG_LOCAL lands there,
		// oxr_space.c), else the physical one. Either way undoing it
		// recovers the same display-space point, so the spec-4 mapping
		// below is unchanged by which plane RIG_LOCAL landed on.
		// Stage-anchored (non-RIG_LOCAL) sources never moved: physical.
		if (source_rig_local && sess->rig_canvas.rig_plane_valid) {
			plane_origin = sess->rig_canvas.rig_plane_origin;
			if (sess->has_external_window) {
				// A canvas-owning session put RIG_LOCAL at
				// rig_plane o (s L), rig_plane = the CANVAS centre
				// through the rig (ADR-034 Amendment 7). Undoing
				// rig_plane o inverse(canvas pose) yields the display
				// point canvas_pose o (s L), which the canvas rebase
				// in the mapping turns back into s L.
				struct xrt_pose cp, cp_inv, undo;
				m_view_rig_canvas_pose(out_canvas, &cp);
				math_pose_invert(&cp, &cp_inv);
				math_pose_transform(&plane_origin, &cp_inv, &undo);
				plane_origin = undo;
			}
		} else {
			plane_origin = sess->rig_canvas.plane_origin;
		}
		*out_canvas_age_ns = (int64_t)(at_time - sess->rig_canvas.display_time);
	}
	os_mutex_unlock(&sess->rig_canvas.lock);

	if (!recorded) {
		const bool service_mode = sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode;
		memset(out_canvas, 0, sizeof(*out_canvas));
		out_canvas->orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
		if (!service_mode) {
			struct oxr_locate_canvas lc;
			locate_resolve_canvas(sess, NULL,
#ifdef OXR_HAVE_DXR_display_zones
			                      NULL,
#endif
			                      false, &lc);
			*out_canvas = lc.canvas;
		} else {
			float w = 0.0f, h = 0.0f;
			if (oxr_session_get_display_dimensions(sess, &w, &h)) {
				out_canvas->valid = w > 0.0f && h > 0.0f;
				out_canvas->width_m = w;
				out_canvas->height_m = h;
				out_canvas->display_height_m = h; // the full display: scale 1
			}
		}
		oxr_session_get_nominal_viewer(sess, &out_canvas->nominal_y_m, &out_canvas->nominal_z_m);
		if (!oxr_session_views_display_relative(sess)) {
			struct xrt_space_relation dr = XRT_SPACE_RELATION_ZERO;
			const int64_t t_ns = time_state_ts_to_monotonic_ns(sess->sys->inst->timekeeping, at_time);
			xrt_device_get_tracked_pose(head, XRT_INPUT_GENERIC_HEAD_POSE, t_ns, &dr);
			plane_origin = dr.pose;
		}
	}
	if (!out_canvas->valid) {
		return false;
	}

	// The plane in the JOINT locate's base space, at the joint time (#1370:
	// the head device's tracking origin located in that space).
	struct xrt_space_relation T_base_origin = XRT_SPACE_RELATION_ZERO;
	if (oxr_space_locate_device(log, head, base_spc, at_time, &T_base_origin) != XR_SUCCESS) {
		return false;
	}
	const enum xrt_space_relation_flags valid =
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT;
	if ((T_base_origin.relation_flags & valid) != valid) {
		if (!oxr_session_views_display_relative(sess)) {
			return false;
		}
		T_base_origin.pose = (struct xrt_pose)XRT_POSE_IDENTITY; // as the view locate does for these
	}
	math_pose_transform(&T_base_origin.pose, &plane_origin, out_plane_base);

	// The rig as chained (post-clamp), its pose in the base space.
	const struct oxr_view_rig_state *jr = &sess->joint_rig;
	memset(out_rig, 0, sizeof(*out_rig));
	out_rig->kind = jr->type == OXR_VIEW_RIG_CAMERA ? M_VIEW_RIG_CAMERA : M_VIEW_RIG_DISPLAY;
	out_rig->pose = jr->pose;
	// XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): a following joint locate
	// composes the travel the latest view locate followed with (the same
	// staleness contract as the canvas), so hands do not lag the camera. L on
	// the right: base-space independent, like the views.
	if ((jr->follow_flags & (uint64_t)XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR) != 0 && follow_valid) {
		struct xrt_pose composed;
		m_view_rig_follow_apply(&jr->pose, &follow_scaled, &composed);
		out_rig->pose = composed;
	}
	out_rig->virtual_display_height = jr->virtual_display_height;
	out_rig->perspective_factor = jr->perspective_factor;
	out_rig->m2v = jr->m2v;
	out_rig->inv_convergence_distance = jr->inv_convergence_distance;
	out_rig->half_tan_vfov = jr->half_tan_vfov;
	return true;
}
#endif // OXR_HAVE_DXR_view_rig

XrResult
oxr_session_hand_joints(struct oxr_logger *log,
                        struct oxr_hand_tracker *hand_tracker,
                        const XrHandJointsLocateInfoEXT *locateInfo,
                        XrHandJointLocationsEXT *locations)
{
	struct oxr_space *baseSpc = XRT_CAST_OXR_HANDLE_TO_PTR(struct oxr_space *, locateInfo->baseSpace);

	struct oxr_session *sess = hand_tracker->sess;
	struct oxr_instance *inst = sess->sys->inst;

	XrHandJointVelocitiesEXT *vel =
	    OXR_GET_OUTPUT_FROM_CHAIN(locations, XR_TYPE_HAND_JOINT_VELOCITIES_EXT, XrHandJointVelocitiesEXT);

	// Resolved up here, not next to the `dataSource` assignment below, so
	// that EVERY exit — including the no-device one — can answer it. #1543.
	XrHandTrackingDataSourceStateEXT *data_source_state = NULL;
#ifdef OXR_HAVE_EXT_hand_tracking_data_source
	if (inst->extensions.EXT_hand_tracking_data_source) {
		data_source_state = OXR_GET_OUTPUT_FROM_CHAIN(locations, XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT,
		                                              XrHandTrackingDataSourceStateEXT);
	}
#endif

	const XrTime at_time = locateInfo->time;

	//! Convert at_time to monotonic and give to device.
	const int64_t at_timestamp_ns = time_state_ts_to_monotonic_ns(inst->timekeeping, at_time);

	// The hand-tracking source follows input-provider presence (ADR-034
	// Amendment 3) — rebind the data-source devices if the roles moved.
	// requested_sources[] holds pointers to the tracker's own source
	// structs, so an in-place rebind propagates.
	oxr_hand_tracker_resolve_sources(log, hand_tracker);

	const struct oxr_hand_tracking_data_source *data_sources[ARRAY_SIZE(hand_tracker->requested_sources)] = {0};
	memcpy(data_sources, hand_tracker->requested_sources, sizeof(data_sources));

	if (debug_get_bool_option_hand_tracking_prioritize_conforming() && //
	    hand_tracker->requested_sources_count > 1) {
		const struct oxr_hand_tracking_data_source *tmp = data_sources[0];
		data_sources[0] = data_sources[1];
		data_sources[1] = tmp;
	}

	struct xrt_hand_joint_set value;
	const struct oxr_hand_tracking_data_source *data_source = NULL;
	for (uint32_t i = 0; i < hand_tracker->requested_sources_count; ++i) {
		data_source = data_sources[i];
		if (data_source == NULL || data_source->xdev == NULL)
			continue;
		int64_t ignored;
		value = (struct xrt_hand_joint_set){0};
		xrt_result_t xret = xrt_device_get_hand_tracking(data_source->xdev, data_source->input_name,
		                                                 at_timestamp_ns, &value, &ignored);
		OXR_CHECK_XRET(log, sess, xret, xrt_device_get_hand_tracking);
		if (value.is_active) {
			break;
		}
	}

	if (data_source == NULL || data_source->xdev == NULL) {
		// No device holds the hand-tracking role — e.g. the input
		// provider reported its hardware ABSENT, so the arbiter left
		// the slot at -1. Still an inactive *locate*, not an error,
		// so the joint flags owe the app a clear. #1543.
		oxr_hand_joints_report_inactive(locations, vel, data_source_state);
		return XR_SUCCESS;
	}

#ifdef OXR_HAVE_EXT_hand_tracking_data_source
	// The source device is known, so `dataSource` can be answered — but
	// `isActive` cannot yet: two exits below still report "no hand". It is
	// set at the success path, where it mirrors `locations->isActive`.
	if (data_source_state != NULL) {
		data_source_state->dataSource = xrt_hand_tracking_data_source_to_xr(data_source->input_name);
	}
#endif

	// The hand pose is returned in the xdev's space.
	struct xrt_space_relation T_xdev_hand = value.hand_pose;

	// Get the xdev's pose in the base space.
	struct xrt_space_relation T_base_xdev = XRT_SPACE_RELATION_ZERO;

	XrResult ret = oxr_space_locate_device(log, data_source->xdev, baseSpc, at_time, &T_base_xdev);
	if (ret != XR_SUCCESS) {
		// Error printed logged oxr_space_locate_device
		return ret;
	}
	if (T_base_xdev.relation_flags == 0) {
		oxr_hand_joints_report_inactive(locations, vel, data_source_state);
		return XR_SUCCESS;
	}

	// Get the hands pose in the base space.
	struct xrt_space_relation T_base_hand;
	struct xrt_relation_chain xrc = {0};
	m_relation_chain_push_relation(&xrc, &T_xdev_hand);
	m_relation_chain_push_relation(&xrc, &T_base_xdev);
	m_relation_chain_resolve(&xrc, &T_base_hand);

	// Can we not relate to this space or did we not get values?
	if (T_base_hand.relation_flags == 0 || !value.is_active) {
		oxr_hand_joints_report_inactive(locations, vel, data_source_state);
		return XR_SUCCESS;
	}

	// We know we are active.
	locations->isActive = true;
	if (data_source_state != NULL) {
		data_source_state->isActive = XR_TRUE;
	}

	// RIG_LOCAL is canvas-relative (ADR-034 Amendment 7): oxr_space_locate_device
	// placed the source rigidly at the session's plane, so a session that owns
	// a canvas of a different height still owes the joints the canvas scale —
	// positions about the canvas centre, radii, linear velocities. s = 1 (full
	// display, runtime-window, bridge relay, a RIG_LOCAL base) is a no-op.
	// Hand joints from a RIG_LOCAL_PHYSICAL origin stay canvas-relative too
	// (ADR-034 Amendment 8: the glass registration is for tool poses), the
	// same kind oxr_space_locate_device placed the source origin with.
	const bool source_rig_local =
	    data_source->xdev->tracking_origin != NULL &&
	    (data_source->xdev->tracking_origin->type == XRT_TRACKING_TYPE_RIG_LOCAL ||
	     data_source->xdev->tracking_origin->type == XRT_TRACKING_TYPE_RIG_LOCAL_PHYSICAL);
	struct xrt_vec3 rl_origin = {0.0f, 0.0f, 0.0f};
	float rl_scale = 1.0f;
	if (source_rig_local && !oxr_space_rig_local_scale(log, baseSpc, at_time, &rl_origin, &rl_scale)) {
		rl_scale = 1.0f;
	}

	// XR_DXR_view_rig spec 4 (#2189): a rig chained on the locate info returns
	// the joints in the RIG frame — the transform its views get. Nothing
	// chained: base-space metres, exactly as before.
	bool rig_joints = false;
#ifdef OXR_HAVE_DXR_view_rig
	struct m_view_rig_canvas rig_canvas;
	struct xrt_pose rig_plane_base;
	struct m_view_rig rig;
	if (inst->extensions.DXR_view_rig && view_rig_parse_chain(&sess->joint_rig, locateInfo) != OXR_VIEW_RIG_NONE) {
		int64_t age_ns = -1;
		rig_joints = hand_joints_resolve_rig(log, sess, baseSpc, at_time, &rig_canvas, &rig_plane_base, &rig,
		                                     &age_ns, source_rig_local);
		// Per session, on every verdict change (never per frame).
		const int32_t verdict = rig_joints ? 1 : 0;
		if (verdict != sess->rig_joints_verdict) {
			sess->rig_joints_verdict = verdict;
			U_LOG_W("XR_DXR_view_rig: rig-scoped hand joints (%s rig) %s; canvas %s.",
			        sess->joint_rig.type == OXR_VIEW_RIG_CAMERA ? "camera" : "display",
			        rig_joints ? "mapped into the rig frame"
			                   : "NOT mapped (no canvas, or the display plane is not relatable to the base "
			                     "space) - joints stay in base space",
			        age_ns < 0 ? "resolved for this locate (no view locate yet)"
			                   : "from the latest view locate");
			if (age_ns >= 0) {
				U_LOG_W(
				    "XR_DXR_view_rig: that canvas is %.1f ms older than the joint time - joints follow "
				    "the "
				    "most recent xrLocateViews; locate views first each frame.",
				    (double)age_ns / 1e6);
			}
		}
	}
#endif

	for (uint32_t i = 0; i < locations->jointCount; i++) {
		locations->jointLocations[i].locationFlags =
		    xrt_to_xr_space_location_flags(value.values.hand_joint_set_default[i].relation.relation_flags);
		locations->jointLocations[i].radius = value.values.hand_joint_set_default[i].radius;

		struct xrt_space_relation r = value.values.hand_joint_set_default[i].relation;

		struct xrt_space_relation result;
		struct xrt_relation_chain chain = {0};
		m_relation_chain_push_relation(&chain, &r);
		m_relation_chain_push_relation(&chain, &T_base_hand);
		m_relation_chain_resolve(&chain, &result);

		if (rl_scale != 1.0f) {
			struct xrt_space_relation scaled;
			m_view_rig_scale_relation(&rl_origin, rl_scale, &result, locations->jointLocations[i].radius,
			                          &scaled, &locations->jointLocations[i].radius);
			result = scaled;
		}

#ifdef OXR_HAVE_DXR_view_rig
		if (rig_joints) {
			struct xrt_space_relation mapped;
			m_view_rig_map_relation(&rig_canvas, &rig, &rig_plane_base, &result,
			                        locations->jointLocations[i].radius, &mapped,
			                        &locations->jointLocations[i].radius);
			result = mapped;
		}
#else
		(void)rig_joints;
#endif

		xrt_to_xr_pose(&result.pose, &locations->jointLocations[i].pose);

		if (vel) {
			XrHandJointVelocityEXT *v = &vel->jointVelocities[i];

			v->velocityFlags = 0;
			if ((result.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT)) {
				v->velocityFlags |= XR_SPACE_VELOCITY_LINEAR_VALID_BIT;
			}
			if ((result.relation_flags & XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT)) {
				v->velocityFlags |= XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
			}

			v->linearVelocity.x = result.linear_velocity.x;
			v->linearVelocity.y = result.linear_velocity.y;
			v->linearVelocity.z = result.linear_velocity.z;

			v->angularVelocity.x = result.angular_velocity.x;
			v->angularVelocity.y = result.angular_velocity.y;
			v->angularVelocity.z = result.angular_velocity.z;
		}
	}

	return XR_SUCCESS;
}

/*
 * Gets the body pose in the base space.
 */
XrResult
oxr_get_base_body_pose(struct oxr_logger *log,
                       const struct xrt_body_joint_set *body_joint_set,
                       struct oxr_space *base_spc,
                       struct xrt_device *body_xdev,
                       XrTime at_time,
                       struct xrt_space_relation *out_base_body)
{
	const struct xrt_space_relation space_relation_zero = XRT_SPACE_RELATION_ZERO;
	*out_base_body = space_relation_zero;

	// The body pose is returned in the xdev's space.
	const struct xrt_space_relation *T_xdev_body = &body_joint_set->body_pose;

	// Get the xdev's pose in the base space.
	struct xrt_space_relation T_base_xdev = XRT_SPACE_RELATION_ZERO;

	XrResult ret = oxr_space_locate_device(log, body_xdev, base_spc, at_time, &T_base_xdev);
	if (ret != XR_SUCCESS) {
		return ret;
	}
	if (T_base_xdev.relation_flags == 0) {
		return XR_SUCCESS;
	}

	struct xrt_relation_chain xrc = {0};
	m_relation_chain_push_relation(&xrc, T_xdev_body);
	m_relation_chain_push_relation(&xrc, &T_base_xdev);
	m_relation_chain_resolve(&xrc, out_base_body);

	return XR_SUCCESS;
}

static enum xrt_output_name
xr_hand_to_force_feedback_output(XrHandEXT hand)
{
	switch (hand) {
	case XR_HAND_LEFT_EXT: return XRT_OUTPUT_NAME_FORCE_FEEDBACK_LEFT;
	case XR_HAND_RIGHT_EXT: return XRT_OUTPUT_NAME_FORCE_FEEDBACK_RIGHT;
	default: assert(false); return 0;
	}
}

XrResult
oxr_session_apply_force_feedback(struct oxr_logger *log,
                                 struct oxr_hand_tracker *hand_tracker,
                                 const XrForceFeedbackCurlApplyLocationsMNDX *locations)
{
	struct xrt_output_value result = {0};
	result.type = XRT_OUTPUT_VALUE_TYPE_FORCE_FEEDBACK;
	result.force_feedback.force_feedback_location_count = locations->locationCount;
	for (uint32_t i = 0; i < locations->locationCount; i++) {
		result.force_feedback.force_feedback[i].location =
		    (enum xrt_force_feedback_location)locations->locations[i].location;
		result.force_feedback.force_feedback[i].value = locations->locations[i].value;
	}

	const struct oxr_hand_tracking_data_source *data_sources[2] = {
	    &hand_tracker->unobstructed,
	    &hand_tracker->conforming,
	};
	for (uint32_t i = 0; i < ARRAY_SIZE(data_sources); ++i) {
		struct xrt_device *xdev = data_sources[i]->xdev;
		if (xdev) {
			xrt_result_t xret =
			    xrt_device_set_output(xdev, xr_hand_to_force_feedback_output(hand_tracker->hand), &result);
			if (xret != XRT_SUCCESS) {
				return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "xr_device_set_output failed");
			}
		}
	}

	return XR_SUCCESS;
}

#ifdef OXR_HAVE_KHR_android_thread_settings
static enum xrt_thread_hint
xr_thread_type_to_thread_hint(XrAndroidThreadTypeKHR type)
{
	switch (type) {
	case XR_ANDROID_THREAD_TYPE_APPLICATION_MAIN_KHR: return XRT_THREAD_HINT_APPLICATION_MAIN;
	case XR_ANDROID_THREAD_TYPE_APPLICATION_WORKER_KHR: return XRT_THREAD_HINT_APPLICATION_WORKER;
	case XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR: return XRT_THREAD_HINT_RENDERER_MAIN;
	case XR_ANDROID_THREAD_TYPE_RENDERER_WORKER_KHR: return XRT_THREAD_HINT_RENDERER_WORKER;
	default: assert(false); return 0;
	}
}

XrResult
oxr_session_android_thread_settings(struct oxr_logger *log,
                                    struct oxr_session *sess,
                                    XrAndroidThreadTypeKHR threadType,
                                    uint32_t threadId)
{
	struct xrt_compositor *xc = &sess->xcn->base;

	if (xc == NULL) {
		return oxr_error(log, XR_ERROR_FUNCTION_UNSUPPORTED,
		                 "Extension XR_KHR_android_thread_settings not be implemented");
	}

	// Convert.
	enum xrt_thread_hint xhint = xr_thread_type_to_thread_hint(threadType);

	// Do the call!
	xrt_result_t xret = xrt_comp_set_thread_hint(xc, xhint, threadId);
	OXR_CHECK_XRET(log, sess, xret, oxr_session_android_thread_settings);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_KHR_android_thread_settings

#ifdef OXR_HAVE_KHR_visibility_mask

static enum xrt_visibility_mask_type
convert_mask_type(XrVisibilityMaskTypeKHR type)
{
	switch (type) {
	case XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR: return XRT_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH;
	case XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR: return XRT_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH;
	case XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR: return XRT_VISIBILITY_MASK_TYPE_LINE_LOOP;
	default: return (enum xrt_visibility_mask_type)0;
	}
}

XrResult
oxr_session_get_visibility_mask(struct oxr_logger *log,
                                struct oxr_session *sess,
                                XrVisibilityMaskTypeKHR visibilityMaskType,
                                uint32_t viewIndex,
                                XrVisibilityMaskKHR *visibilityMask)
{
	struct oxr_system *sys = sess->sys;
	enum xrt_visibility_mask_type type = convert_mask_type(visibilityMaskType);

	assert(viewIndex < ARRAY_SIZE(sys->visibility_mask));

	struct xrt_visibility_mask *mask = sys->visibility_mask[viewIndex];

	// Do we need to free the mask.
	if (mask != NULL && mask->type != type) {
		free(mask);
		mask = NULL;
		sys->visibility_mask[viewIndex] = NULL;
	}

	// If we didn't have any cached mask, build one. DisplayXR drives flat
	// panels with no lens occlusion, so nothing is hidden and the whole view is
	// visible — represented as an empty mask. (The head device's FoV-scaled
	// default mask is invalid for the off-axis Kooima projection: its winding
	// fails the CTS counter-clockwise-around-origin check.)
	if (mask == NULL) {
		u_visibility_mask_get_empty(type, &mask);
		if (mask == NULL) {
			return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "failed to allocate visibility mask");
		}
		sys->visibility_mask[viewIndex] = mask;
	}

	visibilityMask->vertexCountOutput = mask->vertex_count;
	visibilityMask->indexCountOutput = mask->index_count;

	if (visibilityMask->vertexCapacityInput == 0 || visibilityMask->indexCapacityInput == 0) {
		return XR_SUCCESS;
	}

	if (visibilityMask->vertexCapacityInput < mask->vertex_count) {
		return oxr_error(log, XR_ERROR_SIZE_INSUFFICIENT, "vertexCapacityInput is %u, need %u",
		                 visibilityMask->vertexCapacityInput, mask->vertex_count);
	} else if (visibilityMask->indexCapacityInput < mask->index_count) {
		return oxr_error(log, XR_ERROR_SIZE_INSUFFICIENT, "indexCapacityInput is %u, need %u",
		                 visibilityMask->indexCapacityInput, mask->index_count);
	}

	memcpy(visibilityMask->vertices, xrt_visibility_mask_get_vertices(mask),
	       sizeof(struct xrt_vec2) * mask->vertex_count);
	memcpy(visibilityMask->indices, xrt_visibility_mask_get_indices(mask), sizeof(uint32_t) * mask->index_count);

	return XR_SUCCESS;
}

#endif // OXR_HAVE_KHR_visibility_mask

#ifdef OXR_HAVE_FB_display_refresh_rate
XrResult
oxr_session_get_display_refresh_rate(struct oxr_logger *log, struct oxr_session *sess, float *displayRefreshRate)
{
	struct xrt_compositor *xc = &sess->xcn->base;

	if (xc == NULL) {
		return oxr_session_success_result(sess);
	}

	// The in-process native compositors don't implement get; the system
	// compositor already knows the panel rate, so report that rather than fail.
	if (xc->get_display_refresh_rate == NULL) {
		if (sess->sys->xsysc->info.refresh_rate_count >= 1) {
			*displayRefreshRate = sess->sys->xsysc->info.refresh_rates_hz[0];
			return XR_SUCCESS;
		}
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED, "No display refresh rate available");
	}

	xrt_result_t xret = xrt_comp_get_display_refresh_rate(xc, displayRefreshRate);
	OXR_CHECK_XRET(log, sess, xret, xrt_comp_get_display_refresh_rate);

	return XR_SUCCESS;
}

XrResult
oxr_session_request_display_refresh_rate(struct oxr_logger *log, struct oxr_session *sess, float displayRefreshRate)
{
	struct xrt_compositor *xc = &sess->xcn->base;

	if (xc == NULL) {
		return oxr_session_success_result(sess);
	}

	// The in-process native compositors don't implement the request, yet the
	// null-based system compositor advertises the panel's current rate. A
	// request for that rate is a request for the current state, so succeed;
	// anything else is genuinely unsupported. (Two-decimal compare, matching
	// oxr_xrRequestDisplayRefreshRateFB's list check.) The header helper is a
	// backstop; this keeps a spec-following app that requests an enumerated rate
	// from getting an error for a no-op.
	if (xc->request_display_refresh_rate == NULL) {
		if (sess->sys->xsysc->info.refresh_rate_count >= 1 &&
		    (int)(displayRefreshRate * 100.0f) == (int)(sess->sys->xsysc->info.refresh_rates_hz[0] * 100.0f)) {
			return XR_SUCCESS;
		}
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "Compositor does not support changing the display refresh rate");
	}

	xrt_result_t xret = xrt_comp_request_display_refresh_rate(xc, displayRefreshRate);
	OXR_CHECK_XRET(log, sess, xret, xrt_comp_request_display_refresh_rate);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_FB_display_refresh_rate

#ifdef OXR_HAVE_EXT_performance_settings
XrResult
oxr_session_set_perf_level(struct oxr_logger *log,
                           struct oxr_session *sess,
                           XrPerfSettingsDomainEXT domain,
                           XrPerfSettingsLevelEXT level)
{
	struct xrt_compositor *xc = &sess->xcn->base;

	if (xc->set_performance_level == NULL) {
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "Compositor does not support performance level changes");
	}
	enum xrt_perf_domain oxr_domain = xr_perf_domain_to_xrt(domain);
	enum xrt_perf_set_level oxr_level = xr_perf_level_to_xrt(level);
	xrt_comp_set_performance_level(xc, oxr_domain, oxr_level);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_EXT_performance_settings
