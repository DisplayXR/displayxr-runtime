// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Report a session's 2D/3D and tracking state to the runtime (Android, P2b).
 *
 * The runtime's main process cannot see an app that runs the runtime in-process, nor a
 * satellite, so each session reports itself (SessionStatusReporter -> the oneway
 * ISessionRegistry), and the status provider hands that to the DXR Dashboard.
 *
 * Cost: one compare of five values per xrEndFrame. A change is sent at most once a second
 * from the frame path (tracking can flap), and immediately on a session state change (an
 * app that stops rendering stops ticking, so its last state must not wait for a frame).
 *
 * @ingroup oxr_main
 */

#include "oxr_objects.h"
#include "util/u_logging.h"

#ifdef XRT_OS_ANDROID

#include "os/os_time.h"
#include "android/android_session_status.h"
#include "multi/comp_multi_private.h"

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
#include "vk_native/comp_vk_native_compositor.h"
#endif

#include <stdlib.h>
#include <sys/system_properties.h>

#define OXR_SESSION_STATUS_MIN_INTERVAL_NS (1000ULL * 1000ULL * 1000ULL)

static uint32_t
next_session_key(void)
{
	static uint32_t counter = 0;
	return __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
}

/*!
 * Kill switch: `adb shell setprop debug.dxr.session_status 0` turns reporting off for
 * sessions created afterwards (read once per process). Used for the start-to-3D timing
 * comparison, and as an escape hatch if the reporter ever misbehaves on a device.
 */
static bool
status_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char v[PROP_VALUE_MAX] = {0};
		__system_property_get("debug.dxr.session_status", v);
		cached = (v[0] == '0' && v[1] == '\0') ? 0 : 1;
		if (cached == 0) {
			U_LOG_W("session status reporting off (debug.dxr.session_status=0)");
		}
	}
	return cached == 1;
}

/*!
 * Whether the panel is in 3D for this session right now, not what the session asked for.
 *
 * @ref oxr_session::hardware_display_3d is the session's choice, recorded when a
 * compositor ACCEPTS the request, and a compositor with no weaver yet accepts it as a
 * promise. If the weaver never comes (the vendor plug-in's VK DP factory refused on an
 * ABI mismatch, #1243) the frames reach the panel unwoven while that flag still says 3D.
 * So also require: a weaver exists, auto-2D is not holding the panel, and the window is
 * not hidden.
 */
static bool
panel_3d(struct oxr_session *sess)
{
	if (!sess->hardware_display_3d || sess->mono_auto_2d.active || oxr_session_window_hidden(sess)) {
		return false;
	}
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor && sess->xcn != NULL &&
	    !comp_vk_native_compositor_has_weaver(&sess->xcn->base)) {
		// Android in-process (#1031): the weave may hang off the system compositor.
		return sess->sys->xsysc != NULL && sess->sys->xsysc->xmcc != NULL &&
		       multi_system_any_display_processor(sess->sys->xsysc);
	}
#endif
	// IPC: the service answers with a hardware-state event once the panel moved
	// (#961), so the flag is already the panel's truth.
	return true;
}

static void
status_send(struct oxr_session *sess, bool force)
{
	if (!status_enabled()) {
		return;
	}
	const uint32_t mode = sess->last_rendering_mode_index;
	const bool d3 = panel_3d(sess);
	const int32_t tracking = sess->last_is_tracking < 0 ? -1 : (sess->last_is_tracking != 0 ? 1 : 0);
	const bool focused = sess->state == XR_SESSION_STATE_FOCUSED;
	const bool visible = focused || sess->state == XR_SESSION_STATE_VISIBLE;

	struct oxr_session_status_report *r = &sess->status_report;
	if (r->sent && r->mode == mode && r->display_3d == d3 && r->tracking == tracking && r->visible == visible &&
	    r->focused == focused) {
		return;
	}
	const uint64_t now = os_monotonic_get_ns();
	if (!force && r->sent && now - r->last_sent_ns < OXR_SESSION_STATUS_MIN_INTERVAL_NS) {
		return; // a later frame sends it
	}
	if (r->key == 0) {
		r->key = next_session_key();
	}
	const bool in_process = sess->sys->xsysc == NULL || !sess->sys->xsysc->info.is_service_mode;
	const bool ok = android_session_status_report(
	    r->key, in_process ? ANDROID_SESSION_STATUS_IN_PROCESS : ANDROID_SESSION_STATUS_IPC, mode, d3, tracking,
	    visible, focused);
	if (!ok) {
		return; // the bridge retries on a later call
	}
	r->sent = true;
	r->mode = mode;
	r->display_3d = d3;
	r->tracking = tracking;
	r->visible = visible;
	r->focused = focused;
	r->last_sent_ns = now;
}

void
oxr_session_status_tick(struct oxr_session *sess)
{
	status_send(sess, false);
}

void
oxr_session_status_state_changed(struct oxr_session *sess)
{
	status_send(sess, true);
}

void
oxr_session_status_end(struct oxr_session *sess)
{
	struct oxr_session_status_report *r = &sess->status_report;
	if (r->key != 0 && r->sent) {
		android_session_status_end(r->key);
	}
	r->sent = false;
}

#endif // XRT_OS_ANDROID
