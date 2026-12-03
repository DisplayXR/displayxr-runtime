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

#ifdef XRT_OS_ANDROID

#include "os/os_time.h"
#include "android/android_session_status.h"

#define OXR_SESSION_STATUS_MIN_INTERVAL_NS (1000ULL * 1000ULL * 1000ULL)

static uint32_t
next_session_key(void)
{
	static uint32_t counter = 0;
	return __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
}

static void
status_send(struct oxr_session *sess, bool force)
{
	const uint32_t mode = sess->last_rendering_mode_index;
	const bool d3 = sess->hardware_display_3d;
	const int32_t tracking = sess->last_is_tracking < 0 ? -1 : (sess->last_is_tracking != 0 ? 1 : 0);
	const bool visible = sess->state == XR_SESSION_STATE_VISIBLE || sess->state == XR_SESSION_STATE_FOCUSED;

	struct oxr_session_status_report *r = &sess->status_report;
	if (r->sent && r->mode == mode && r->display_3d == d3 && r->tracking == tracking && r->visible == visible) {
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
	    visible);
	if (!ok) {
		return; // the bridge retries on a later call
	}
	r->sent = true;
	r->mode = mode;
	r->display_3d = d3;
	r->tracking = tracking;
	r->visible = visible;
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
