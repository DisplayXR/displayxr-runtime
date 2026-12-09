// Copyright 2018-2020, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Holds event related functions.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup oxr_main
 */

#include "xrt/xrt_session.h" // #1499 denial reason enum

#include "os/os_threading.h"

#include "util/u_misc.h"
#include "util/u_logging.h"

#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_conversions.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/*
 * Display events are gated on the extension that defines them. The OpenXR spec
 * forbids returning an event structure from an extension the application did
 * not enable, and these events fire on their own (the panel goes 3D, a viewer
 * is found or lost). An app that never enabled the extension, such as a legacy
 * app behind a translation layer, can fail on an event type it does not know.
 */

/*
 *
 * Struct and defines.
 *
 */

struct oxr_event
{
	struct oxr_event *next;
	size_t length;
	XrResult result;
};


/*
 *
 * Internal helpers.
 *
 */

void
lock(struct oxr_instance *inst)
{
	os_mutex_lock(&inst->event.mutex);
}

void
unlock(struct oxr_instance *inst)
{
	os_mutex_unlock(&inst->event.mutex);
}

void *
oxr_event_extra(struct oxr_event *event)
{
	return &event[1];
}

struct oxr_event *
pop(struct oxr_instance *inst)
{
	struct oxr_event *ret = inst->event.next;
	if (ret == NULL) {
		return NULL;
	}

	inst->event.next = ret->next;
	ret->next = NULL;

	if (ret == inst->event.last) {
		inst->event.last = NULL;
	}

	return ret;
}

void
push(struct oxr_instance *inst, struct oxr_event *event)
{
	struct oxr_event *last = inst->event.last;
	if (last != NULL) {
		last->next = event;
	}
	inst->event.last = event;

	if (inst->event.next == NULL) {
		inst->event.next = event;
	}
}

#define ALLOC(log, inst, event, extra)                                                                                 \
	do {                                                                                                           \
		XrResult ret = oxr_event_alloc(log, inst, sizeof(**extra), event);                                     \
		if (ret != XR_SUCCESS) {                                                                               \
			return ret;                                                                                    \
		}                                                                                                      \
		*((void **)extra) = oxr_event_extra(*event);                                                           \
	} while (false)

static XrResult
oxr_event_alloc(struct oxr_logger *log, struct oxr_instance *inst, size_t size, struct oxr_event **out_event)
{
	struct oxr_event *event = U_CALLOC_WITH_CAST(struct oxr_event, sizeof(struct oxr_event) + size);

	if (event == NULL) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Out of memory");
	}

	event->next = NULL;
	event->length = size;
	event->result = XR_SUCCESS;

	*out_event = event;

	return XR_SUCCESS;
}

static bool
is_session_link_to_event(struct oxr_event *event, XrSession session)
{
	XrStructureType *type = oxr_event_extra(event);

	switch (*type) {
	case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
		XrEventDataSessionStateChanged *changed = (XrEventDataSessionStateChanged *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED: {
		XrEventDataInteractionProfileChanged *changed = (XrEventDataInteractionProfileChanged *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
		XrEventDataReferenceSpaceChangePending *pending = (XrEventDataReferenceSpaceChangePending *)type;
		return pending->session == session;
	}
	case XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR: {
		XrEventDataRenderingModeChangedDXR *changed = (XrEventDataRenderingModeChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR: {
		XrEventDataHardwareDisplayStateChangedDXR *changed = (XrEventDataHardwareDisplayStateChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR: {
		XrEventDataRenderingModeTableChangedDXR *changed = (XrEventDataRenderingModeTableChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR: {
		XrEventDataEyeTrackingStateChangedDXR *changed = (XrEventDataEyeTrackingStateChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_DISPLAYS_CHANGED_DXR: {
		XrEventDataDisplaysChangedDXR *changed = (XrEventDataDisplaysChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_DISPLAY_MODE_REQUEST_DENIED_DXR: {
		XrEventDataDisplayModeRequestDeniedDXR *denied = (XrEventDataDisplayModeRequestDeniedDXR *)type;
		return denied->session == session;
	}
#ifdef OXR_HAVE_DXR_window_visibility
	case XR_TYPE_EVENT_DATA_WINDOW_VISIBILITY_CHANGED_DXR: {
		XrEventDataWindowVisibilityChangedDXR *changed = (XrEventDataWindowVisibilityChangedDXR *)type;
		return changed->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_local_3d_zone
	case XR_TYPE_EVENT_DATA_LOCAL_3D_ZONE_VIEW_SIZE_CHANGED_DXR: {
		XrEventDataLocal3DZoneViewSizeChangedDXR *changed = (XrEventDataLocal3DZoneViewSizeChangedDXR *)type;
		return changed->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_workspace_file_dialog
	case XR_TYPE_EVENT_DATA_FILE_PICKER_COMPLETE_DXR: {
		XrEventDataFilePickerCompleteDXR *complete = (XrEventDataFilePickerCompleteDXR *)type;
		return complete->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_mcp_tools
	case XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR: {
		XrEventDataMCPToolCallDXR *call = (XrEventDataMCPToolCallDXR *)type;
		return call->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_desktop_control
	case XR_TYPE_EVENT_DATA_DESKTOP_CONTROL_STATE_CHANGED_DXR: {
		XrEventDataDesktopControlStateChangedDXR *changed = (XrEventDataDesktopControlStateChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_DESKTOP_ACTION_COMPLETED_DXR: {
		XrEventDataDesktopActionCompletedDXR *done = (XrEventDataDesktopActionCompletedDXR *)type;
		return done->session == session;
	}
	case XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_STATE_CHANGED_DXR: {
		XrEventDataDesktopCaptureStateChangedDXR *changed = (XrEventDataDesktopCaptureStateChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_COMPLETED_DXR: {
		XrEventDataDesktopCaptureCompletedDXR *done = (XrEventDataDesktopCaptureCompletedDXR *)type;
		return done->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_lift
	case XR_TYPE_EVENT_DATA_LIFT_TASK_STATE_CHANGED_DXR: {
		XrEventDataLiftTaskStateChangedDXR *changed = (XrEventDataLiftTaskStateChangedDXR *)type;
		return changed->session == session;
	}
	case XR_TYPE_EVENT_DATA_LIFT_PROVIDERS_CHANGED_DXR: {
		XrEventDataLiftProvidersChangedDXR *changed = (XrEventDataLiftProvidersChangedDXR *)type;
		return changed->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_android_surface_binding
	case XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR: {
		XrEventDataAndroidWindowLayoutHintDXR *hint = (XrEventDataAndroidWindowLayoutHintDXR *)type;
		return hint->session == session;
	}
#endif
#ifdef OXR_HAVE_DXR_depth_budget
	case XR_TYPE_EVENT_DATA_REAR_DEPTH_BUDGET_STATE_CHANGED_DXR: {
		XrEventDataRearDepthBudgetStateChangedDXR *changed = (XrEventDataRearDepthBudgetStateChangedDXR *)type;
		return changed->session == session;
	}
#endif
#ifdef OXR_HAVE_KHR_visibility_mask
	case XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR: {
		XrEventDataVisibilityMaskChangedKHR *changed = (XrEventDataVisibilityMaskChangedKHR *)type;
		return changed->session == session;
	}
#endif
#ifdef OXR_HAVE_EXT_user_presence
	case XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT: {
		XrEventDataUserPresenceChangedEXT *changed = (XrEventDataUserPresenceChangedEXT *)type;
		return changed->session == session;
	}
#endif
	default: return false;
	}
}


/*
 *
 * 'Exported' functions.
 *
 */

XrResult
oxr_event_push_XrEventDataSessionStateChanged(struct oxr_logger *log,
                                              struct oxr_session *sess,
                                              XrSessionState state,
                                              XrTime time)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataSessionStateChanged *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
	changed->session = oxr_session_to_openxr(sess);
	changed->state = state;
	changed->time = time;

	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: Pushing session state change - state=%d (IDLE=1, READY=2, SYNC=3, VIS=4, FOCUS=5)",
	        (int)state);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataInteractionProfileChanged(struct oxr_logger *log, struct oxr_session *sess)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataInteractionProfileChanged *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED;
	changed->session = oxr_session_to_openxr(sess);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataReferenceSpaceChangePending(struct oxr_logger *log,
                                                      struct oxr_session *sess,
                                                      XrReferenceSpaceType referenceSpaceType,
                                                      XrTime changeTime,
                                                      XrBool32 poseValid,
                                                      const XrPosef *poseInPreviousSpace)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataReferenceSpaceChangePending *pending;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &pending);

	pending->type = XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING;
	pending->session = oxr_session_to_openxr(sess);
	pending->referenceSpaceType = referenceSpaceType;
	pending->changeTime = changeTime;
	pending->poseValid = poseValid;
	pending->poseInPreviousSpace = *poseInPreviousSpace;
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

#ifdef OXR_HAVE_FB_display_refresh_rate
XrResult
oxr_event_push_XrEventDataDisplayRefreshRateChangedFB(struct oxr_logger *log,
                                                      struct oxr_session *sess,
                                                      float fromDisplayRefreshRate,
                                                      float toDisplayRefreshRate)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDisplayRefreshRateChangedFB *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);
	changed->type = XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB;
	changed->fromDisplayRefreshRate = fromDisplayRefreshRate;
	changed->toDisplayRefreshRate = toDisplayRefreshRate;
	event->result = XR_SUCCESS;
	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_FB_display_refresh_rate

#ifdef OXR_HAVE_EXTX_overlay
XrResult
oxr_event_push_XrEventDataMainSessionVisibilityChangedEXTX(struct oxr_logger *log,
                                                           struct oxr_session *sess,
                                                           bool visible)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataMainSessionVisibilityChangedEXTX *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);
	changed->type = XR_TYPE_EVENT_DATA_MAIN_SESSION_VISIBILITY_CHANGED_EXTX;
	changed->flags = 0;
	changed->visible = visible;
	event->result = XR_SUCCESS;
	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_EXTX_overlay


#ifdef OXR_HAVE_EXT_performance_settings
XrResult
oxr_event_push_XrEventDataPerfSettingsEXTX(struct oxr_logger *log,
                                           struct oxr_session *sess,
                                           enum xrt_perf_domain domain,
                                           enum xrt_perf_sub_domain subDomain,
                                           enum xrt_perf_notify_level fromLevel,
                                           enum xrt_perf_notify_level toLevel)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataPerfSettingsEXT *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);
	changed->type = XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT;
	changed->domain = xrt_perf_domain_to_xr(domain);
	changed->subDomain = xrt_perf_sub_domain_to_xr(subDomain);
	changed->fromLevel = xrt_perf_notify_level_to_xr(fromLevel);
	changed->toLevel = xrt_perf_notify_level_to_xr(toLevel);
	event->result = XR_SUCCESS;
	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_EXT_performance_settings

#ifdef OXR_HAVE_FB_passthrough
XrResult
oxr_event_push_XrEventDataPassthroughStateChangedFB(struct oxr_logger *log,
                                                    struct oxr_session *sess,
                                                    XrPassthroughStateChangedFlagsFB flags)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataPassthroughStateChangedFB *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);
	changed->type = XR_TYPE_EVENT_DATA_PASSTHROUGH_STATE_CHANGED_FB;
	changed->flags = flags;
	event->result = XR_SUCCESS;
	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_FB_passthrough

#ifdef OXR_HAVE_KHR_visibility_mask
XrResult
oxr_event_push_XrEventDataVisibilityMaskChangedKHR(struct oxr_logger *log,
                                                   struct oxr_session *sess,
                                                   XrViewConfigurationType viewConfigurationType,
                                                   uint32_t viewIndex)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataVisibilityMaskChangedKHR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);
	changed->type = XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR;
	changed->session = oxr_session_to_openxr(sess);
	changed->viewConfigurationType = viewConfigurationType;
	changed->viewIndex = viewIndex;
	event->result = XR_SUCCESS;
	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_KHR_visibility_mask


#ifdef OXR_HAVE_EXT_user_presence
XrResult
oxr_event_push_XrEventDataUserPresenceChangedEXT(struct oxr_logger *log, struct oxr_session *sess, bool isUserPresent)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataUserPresenceChangedEXT *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);
	changed->type = XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT;
	changed->session = oxr_session_to_openxr(sess);
	changed->isUserPresent = isUserPresent;
	event->result = XR_SUCCESS;
	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_EXT_user_presence

XrResult
oxr_event_push_XrEventDataRenderingModeTableChanged(struct oxr_logger *log,
                                                    struct oxr_session *sess,
                                                    uint32_t activeModeIndex,
                                                    uint64_t flags)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataRenderingModeTableChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->activeModeIndex = activeModeIndex;
	changed->flags = (XrRenderingModeTableChangeFlagsDXR)flags;
	event->result = XR_SUCCESS;

	// WARN: rare lifecycle event (a user's 3D-mode switch), the proof it reached the client.
	U_LOG_W("OXR EVENT: Rendering mode table changed (active mode %u, flags 0x%llx)", activeModeIndex,
	        (unsigned long long)flags);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataRenderingModeChanged(struct oxr_logger *log,
                                                struct oxr_session *sess,
                                                uint32_t previousModeIndex,
                                                uint32_t currentModeIndex)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataRenderingModeChangedDXR *changed;
	struct oxr_event *event = NULL;

	if (!inst->extensions.DXR_display_info) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->previousModeIndex = previousModeIndex;
	changed->currentModeIndex = currentModeIndex;
	event->result = XR_SUCCESS;

	// WARN (not INFO): rare lifecycle event, and the file sink drops INFO
	// past init — this line is the proof a mode flip reached the client.
	U_LOG_W("OXR EVENT: Rendering mode changed %u -> %u", previousModeIndex, currentModeIndex);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataEyeTrackingStateChanged(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  XrBool32 isTracking,
                                                  XrEyeTrackingModeDXR activeMode)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataEyeTrackingStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	if (!inst->extensions.DXR_display_info) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->isTracking = isTracking;
	changed->activeMode = activeMode;
	event->result = XR_SUCCESS;

	// One-off lifecycle edge, not per-frame — WARN is the visible tier (#441).
	U_LOG_W("OXR EVENT: Eye tracking state changed: isTracking=%d mode=%d", isTracking, (int)activeMode);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

#ifdef OXR_HAVE_DXR_window_visibility
XrResult
oxr_event_push_XrEventDataWindowVisibilityChangedDXR(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     XrBool32 visible,
                                                     XrWindowVisibilityReasonDXR reason,
                                                     XrTime time)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataWindowVisibilityChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_WINDOW_VISIBILITY_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->visible = visible;
	changed->reason = reason;
	changed->time = time;
	event->result = XR_SUCCESS;

	// An edge of a debounced verdict, never per frame.
	U_LOG_W("OXR EVENT: Window visibility changed: visible=%d reason=%d (ADR-062)", (int)visible, (int)reason);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif

XrResult
oxr_event_push_XrEventDataDisplaysChangedDXR(struct oxr_logger *log, struct oxr_session *sess, uint32_t displayCount)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDisplaysChangedDXR *changed;
	struct oxr_event *event = NULL;

	if (!inst->extensions.DXR_display_info) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_DISPLAYS_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->displayCount = displayCount;
	event->result = XR_SUCCESS;

	// One-off topology change (a display plugged or unplugged), not per frame.
	U_LOG_W("OXR EVENT: Displays changed: %u display(s)", displayCount);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

#ifdef OXR_HAVE_DXR_android_surface_binding
XrResult
oxr_event_push_XrEventDataAndroidWindowLayoutHint(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  XrBool32 active,
                                                  float scale,
                                                  int32_t layout_w,
                                                  int32_t layout_h,
                                                  int32_t buffer_w,
                                                  int32_t buffer_h,
                                                  int32_t phys_x,
                                                  int32_t phys_y,
                                                  bool repeat)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataAndroidWindowLayoutHintDXR *hint;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &hint);

	hint->type = XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR;
	hint->next = NULL;
	hint->session = oxr_session_to_openxr(sess);
	hint->active = active;
	hint->scale = active ? scale : 0.0f;
	hint->layoutSize.width = active ? layout_w : 0;
	hint->layoutSize.height = active ? layout_h : 0;
	hint->bufferSize.width = active ? buffer_w : 0;
	hint->bufferSize.height = active ? buffer_h : 0;
	hint->physicalRect.offset.x = active ? phys_x : 0;
	hint->physicalRect.offset.y = active ? phys_y : 0;
	hint->physicalRect.extent.width = active ? buffer_w : 0;
	hint->physicalRect.extent.height = active ? buffer_h : 0;
	event->result = XR_SUCCESS;

	// Container transitions only — the user toggling a freeform window. Never
	// per frame, so WARN is the visible tier (#441) and this line is the proof
	// the hint reached the client.
	//
	// EXCEPT a repeat inside one episode (#1401): a container the user can
	// drag-resize answers differently at every intermediate size, and those are
	// a gesture trace, not lifecycle. They drop to INFO so the WARN tier keeps
	// meaning "the container changed". The event itself is identical — the app
	// still has to resize its buffer for each one.
	if (active && repeat) {
		U_LOG_I(
		    "OXR EVENT: Android window layout hint ON (recompute) scale=%.4f layout %dx%d "
		    "buffer %dx%d physical %d,%d %dx%d (#1396/#1401)",
		    (double)scale, layout_w, layout_h, buffer_w, buffer_h, phys_x, phys_y, buffer_w, buffer_h);
	} else if (active) {
		U_LOG_W(
		    "OXR EVENT: Android window layout hint ON scale=%.4f layout %dx%d buffer %dx%d "
		    "physical %d,%d %dx%d (#1396)",
		    (double)scale, layout_w, layout_h, buffer_w, buffer_h, phys_x, phys_y, buffer_w, buffer_h);
	} else {
		U_LOG_W(
		    "OXR EVENT: Android window layout hint OFF — window fits the panel, restore layout "
		    "(#1396)");
	}

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_android_surface_binding

#ifdef OXR_HAVE_DXR_depth_budget
XrResult
oxr_event_push_XrEventDataRearDepthBudgetStateChanged(struct oxr_logger *log,
                                                      struct oxr_session *sess,
                                                      XrRearDepthBudgetStateDXR previousState,
                                                      XrRearDepthBudgetStateDXR newState)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataRearDepthBudgetStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	if (!inst->extensions.DXR_depth_budget) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_REAR_DEPTH_BUDGET_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->previousState = previousState;
	changed->newState = newState;
	event->result = XR_SUCCESS;

	// The budget VALUE ramps every frame; the STATE moves rarely. Only the
	// latter gets here, so WARN is the right tier (#441) and this line can
	// never flood a log.
	U_LOG_W("OXR EVENT: Rear depth budget state changed %d -> %d", (int)previousState, (int)newState);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_depth_budget

#ifdef OXR_HAVE_DXR_local_3d_zone
XrResult
oxr_event_push_XrEventDataLocal3DZoneViewSizeChanged(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     uint32_t recommendedImageRectWidth,
                                                     uint32_t recommendedImageRectHeight)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataLocal3DZoneViewSizeChangedDXR *changed;
	struct oxr_event *event = NULL;

	if (!(inst->extensions.DXR_local_3d_zone || inst->extensions.DXR_display_zones)) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_LOCAL_3D_ZONE_VIEW_SIZE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->recommendedImageRectWidth = recommendedImageRectWidth;
	changed->recommendedImageRectHeight = recommendedImageRectHeight;
	event->result = XR_SUCCESS;

	// Fires on every actual dim change. Originally assumed a one-off lifecycle
	// edge (mask activation / window resize) → WARN tier (#439 Q4, #441). But a
	// P6 content-fit zone (e.g. the avatar tracking its silhouette) renegotiates
	// size continuously — several times a second — so a per-change WARN is log
	// bloat (CLAUDE.md: never spam WARN). Log the first renegotiation at WARN for
	// visibility, then stay silent; the advisory event itself still fires on
	// every change, so consumers are unaffected.
	static bool warned_zone_view_resize = false;
	if (!warned_zone_view_resize) {
		warned_zone_view_resize = true;
		U_LOG_W("OXR EVENT: Local-3D-zone view size changed: %ux%u "
		        "(first renegotiation; subsequent size changes are not logged)",
		        recommendedImageRectWidth, recommendedImageRectHeight);
	}

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_local_3d_zone

#ifdef OXR_HAVE_EXT_view_configuration_views_change
XrResult
oxr_event_push_XrEventDataViewConfigurationViewsChangedEXT(struct oxr_logger *log,
                                                           struct oxr_instance *inst,
                                                           XrSystemId systemId,
                                                           XrViewConfigurationType viewConfigurationType,
                                                           const struct oxr_views_change_stats *stats)
{
	XrEventDataViewConfigurationViewsChangedEXT *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	// Instance-level event: the struct has NO XrSession member, so
	// is_session_link_to_event() deliberately gets no case for it. Its
	// `default: false` is correct - the event is systemId-scoped and must
	// survive oxr_event_remove_session_events(). A conformant consumer
	// filters on BOTH fields below (LOVR does), so both are populated.
	changed->type = XR_TYPE_EVENT_DATA_VIEW_CONFIGURATION_VIEWS_CHANGED_EXT;
	changed->next = NULL;
	changed->systemId = systemId;
	changed->viewConfigurationType = viewConfigurationType;
	event->result = XR_SUCCESS;

	// The throttle already caps this at 1 Hz, but a drag-resize still means
	// one line per second for as long as the drag lasts - and CLAUDE.md
	// forbids a recurring WARN. Log the first doorbell with everything a
	// bug report needs, then stay silent; the event itself keeps firing.
	// The dims come in as parameters rather than being read back out of
	// oxr_system::views_change - that array is only safe to touch under its
	// own lock, and the caller already has the value it just wrote.
	static bool warned_ext_views_change = false;
	if (!warned_ext_views_change) {
		warned_ext_views_change = true;
		U_LOG_W(
		    "OXR EVENT: View configuration views changed (XR_EXT_view_configuration_views_change): "
		    "systemId %" PRIu64
		    ", viewConfigurationType %d, recommendedImageRect now %ux%u "
		    "(first doorbell; subsequent ones are not logged)",
		    (uint64_t)systemId, (int)viewConfigurationType, stats->last_w, stats->last_h);
	}

	// THE SOAK LINE. Exactly one per doorbell, and the literal prefix
	// "views-change:" is what PR B and the hardware soak grep on - do not
	// reword it. A throttled recurring diagnostic, not log bloat: the 1 Hz
	// rate limit is structural (the spec mandates it and
	// oxr_views_change_update enforces it), so this can never exceed one line
	// per second per view configuration. INFO tier per the logging
	// convention; the global default is warn, so a soak needs XRT_LOG=info.
	//
	// suppressed = edges folded into a doorbell rather than getting their own,
	// i.e. how hard the throttle is working. edges - emitted - suppressed is 0
	// by construction at this point.
	U_LOG_I("views-change: edges=%u emitted=%u suppressed=%u last=%ux%u", stats->edges, stats->emitted,
	        stats->suppressed, stats->last_w, stats->last_h);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_EXT_view_configuration_views_change

XrResult
oxr_event_push_XrEventDataHardwareDisplayStateChanged(struct oxr_logger *log,
                                                       struct oxr_session *sess,
                                                       XrBool32 hardwareDisplay3D)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataHardwareDisplayStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	if (!(inst->extensions.DXR_display_info || inst->extensions.DXR_weave)) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->hardwareDisplay3D = hardwareDisplay3D;
	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: Hardware display state changed to %s", hardwareDisplay3D ? "3D" : "2D");

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataDisplayModeRequestDenied(struct oxr_logger *log,
                                                   struct oxr_session *sess,
                                                   uint32_t requestedModeIndex,
                                                   int32_t requestedHardware3D,
                                                   uint32_t reason)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDisplayModeRequestDeniedDXR *denied;
	struct oxr_event *event = NULL;

	if (!inst->extensions.DXR_display_info) {
		return XR_SUCCESS; // the app did not enable it, see the top of the file
	}

	ALLOC(log, inst, &event, &denied);

	denied->type = XR_TYPE_EVENT_DATA_DISPLAY_MODE_REQUEST_DENIED_DXR;
	denied->next = NULL;
	denied->session = oxr_session_to_openxr(sess);
	denied->requestedModeIndex = requestedModeIndex;
	denied->requestedHardware3D = requestedHardware3D;
	denied->reason = (XrDisplayModeDenialReasonDXR)reason;
	event->result = XR_SUCCESS;

	/*
	 * The reason is the whole content of this event, so the log line must
	 * carry it. It used to say "panel lease held elsewhere (#961)"
	 * unconditionally, which became actively misleading once #1499 added a
	 * denial that has nothing to do with the lease: someone reading
	 * "panel lease held elsewhere" while debugging a single-app in-process
	 * session would be hunting a workspace that does not exist.
	 */
	const char *why;
	switch ((enum xrt_display_mode_denial_reason)reason) {
	case XRT_DISPLAY_MODE_DENIAL_REASON_WORKSPACE_OWNS_MODE:
	case XRT_DISPLAY_MODE_DENIAL_REASON_NOT_FOCUSED:
	case XRT_DISPLAY_MODE_DENIAL_REASON_RELAY_OWNS_MODE: why = "panel lease held elsewhere (#961)"; break;
	case XRT_DISPLAY_MODE_DENIAL_REASON_NO_DISPLAY_PROCESSOR:
		why = "no display processor to apply it to (#961)";
		break;
	case XRT_DISPLAY_MODE_DENIAL_REASON_DISPLAY_PROCESSOR_REJECTED:
		why = "the display processor refused the state (#961)";
		break;
	case XRT_DISPLAY_MODE_DENIAL_REASON_VIEW_CONFIG_CANNOT_FILL:
		why = "the session's view configuration cannot fill the mode (#1499)";
		break;
	case XRT_DISPLAY_MODE_DENIAL_REASON_WINDOW_HIDDEN:
		why = "the session's window is hidden; the request applies when it is seen again (ADR-062)";
		break;
	default: why = "unknown reason"; break;
	}
	U_LOG_W("OXR EVENT: Display mode request DENIED (mode=%u hw=%d reason=%u) — %s", requestedModeIndex,
	        requestedHardware3D, reason, why);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

#ifdef OXR_HAVE_DXR_workspace_file_dialog
XrResult
oxr_event_push_XrEventDataFilePickerComplete(struct oxr_logger *log,
                                              struct oxr_session *sess,
                                              XrAsyncRequestIdDXR requestId,
                                              XrFilePickerResultDXR result,
                                              const char *path)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataFilePickerCompleteDXR *complete;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &complete);

	complete->type = XR_TYPE_EVENT_DATA_FILE_PICKER_COMPLETE_DXR;
	complete->next = NULL;
	complete->session = oxr_session_to_openxr(sess);
	complete->requestId = requestId;
	complete->result = result;
	// path[] was already zero-initialised by ALLOC (U_CALLOC_WITH_CAST).
	if (result == XR_FILE_PICKER_RESULT_SUCCESS_DXR && path != NULL && path[0] != '\0') {
		size_t len = strnlen(path, XR_MAX_FILE_PICKER_PATH_LENGTH_DXR - 1);
		memcpy(complete->path, path, len);
		complete->path[len] = '\0';
	}
	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: File picker complete (requestId=%llu, result=%d)",
	        (unsigned long long)requestId, (int)result);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_workspace_file_dialog

#ifdef OXR_HAVE_DXR_mcp_tools
XrResult
oxr_event_push_XrEventDataMCPToolCall(struct oxr_logger *log,
                                      struct oxr_session *sess,
                                      uint64_t call_id,
                                      const char *tool_name,
                                      uint32_t args_size)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataMCPToolCallDXR *call;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &call);

	call->type = XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR;
	call->next = NULL;
	call->session = oxr_session_to_openxr(sess);
	call->callId = call_id;
	// toolName[] was already zero-initialised by ALLOC.
	if (tool_name != NULL) {
		size_t len = strnlen(tool_name, XR_MAX_MCP_TOOL_NAME_SIZE_DXR - 1);
		memcpy(call->toolName, tool_name, len);
		call->toolName[len] = '\0';
	}
	call->argsSize = args_size;
	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: MCP tool call (callId=%llu, tool=%s)", (unsigned long long)call_id,
	        tool_name != NULL ? tool_name : "(null)");

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_mcp_tools

#ifdef OXR_HAVE_DXR_desktop_control
XrResult
oxr_event_push_XrEventDataDesktopControlStateChanged(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     XrDesktopControlStateDXR state)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDesktopControlStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_DESKTOP_CONTROL_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->state = state;
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataDesktopActionCompleted(struct oxr_logger *log,
                                                 struct oxr_session *sess,
                                                 uint64_t actionId,
                                                 XrResult result,
                                                 const char *message)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDesktopActionCompletedDXR *done;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &done);

	done->type = XR_TYPE_EVENT_DATA_DESKTOP_ACTION_COMPLETED_DXR;
	done->next = NULL;
	done->session = oxr_session_to_openxr(sess);
	done->actionId = actionId;
	done->result = result;
	// message[] was already zero-initialised by ALLOC.
	if (message != NULL) {
		size_t len = strnlen(message, XR_MAX_DESKTOP_MESSAGE_SIZE_DXR - 1);
		memcpy(done->message, message, len);
		done->message[len] = '\0';
	}
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataDesktopCaptureStateChanged(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     XrDesktopControlStateDXR state)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDesktopCaptureStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->state = state;
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataDesktopCaptureCompleted(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  uint64_t captureId,
                                                  XrResult result,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  XrRect2Di sourceRect,
                                                  XrTime frameTime,
                                                  const char *message)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataDesktopCaptureCompletedDXR *done;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &done);

	done->type = XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_COMPLETED_DXR;
	done->next = NULL;
	done->session = oxr_session_to_openxr(sess);
	done->captureId = captureId;
	done->result = result;
	done->width = width;
	done->height = height;
	done->sourceRect = sourceRect;
	done->frameTime = frameTime;
	// message[] was already zero-initialised by ALLOC.
	if (message != NULL) {
		size_t len = strnlen(message, XR_MAX_DESKTOP_MESSAGE_SIZE_DXR - 1);
		memcpy(done->message, message, len);
		done->message[len] = '\0';
	}
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_desktop_control

#ifdef OXR_HAVE_DXR_input_providers
XrResult
oxr_event_push_XrEventDataInputProvidersChanged(struct oxr_logger *log,
                                                struct oxr_instance *inst,
                                                XrInputRoleFamilyFlagsDXR changed_families)
{
	XrEventDataInputProvidersChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_INPUT_PROVIDERS_CHANGED_DXR;
	changed->next = NULL;
	changed->changedFamilies = changed_families;
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_input_providers

#ifdef OXR_HAVE_DXR_stereo_camera
XrResult
oxr_event_push_XrEventDataStereoCameraStateChanged(struct oxr_logger *log,
                                                   struct oxr_instance *inst,
                                                   uint64_t cameraId,
                                                   XrStereoCameraStateDXR state)
{
	XrEventDataStereoCameraStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_STEREO_CAMERA_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->cameraId = cameraId;
	changed->state = state;
	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: Stereo camera %llu state -> %d", (unsigned long long)cameraId, (int)state);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataStereoCameraStreamEnded(struct oxr_logger *log,
                                                  struct oxr_instance *inst,
                                                  XrStereoCameraStreamDXR stream,
                                                  XrStereoCameraStreamEndReasonDXR reason)
{
	XrEventDataStereoCameraStreamEndedDXR *ended;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &ended);

	ended->type = XR_TYPE_EVENT_DATA_STEREO_CAMERA_STREAM_ENDED_DXR;
	ended->next = NULL;
	ended->stream = stream;
	ended->reason = reason;
	event->result = XR_SUCCESS;

	U_LOG_W("OXR EVENT: Stereo camera stream ended by the service (reason %d)", (int)reason);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataStereoCamerasChanged(struct oxr_logger *log, struct oxr_instance *inst)
{
	XrEventDataStereoCamerasChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_STEREO_CAMERAS_CHANGED_DXR;
	changed->next = NULL;
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataStereoCameraStillReady(struct oxr_logger *log,
                                                 struct oxr_instance *inst,
                                                 XrStereoCameraStreamDXR stream,
                                                 uint64_t requestId)
{
	XrEventDataStereoCameraStillReadyDXR *ready;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &ready);

	ready->type = XR_TYPE_EVENT_DATA_STEREO_CAMERA_STILL_READY_DXR;
	ready->next = NULL;
	ready->stream = stream;
	ready->requestId = requestId;
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataStereoCameraStillFailed(struct oxr_logger *log,
                                                  struct oxr_instance *inst,
                                                  XrStereoCameraStreamDXR stream,
                                                  uint64_t requestId,
                                                  XrResult result)
{
	XrEventDataStereoCameraStillFailedDXR *failed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &failed);

	failed->type = XR_TYPE_EVENT_DATA_STEREO_CAMERA_STILL_FAILED_DXR;
	failed->next = NULL;
	failed->stream = stream;
	failed->requestId = requestId;
	failed->result = result;
	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: Stereo camera still %llu failed (%d)", (unsigned long long)requestId, (int)result);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_stereo_camera

#ifdef OXR_HAVE_DXR_lift
XrResult
oxr_event_push_XrEventDataLiftTaskStateChangedDXR(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  XrLiftTaskDXR task,
                                                  XrLiftTaskStateDXR state,
                                                  XrLiftTaskStateDXR previousState,
                                                  XrLiftFailureReasonDXR failureReason,
                                                  float progress)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataLiftTaskStateChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_LIFT_TASK_STATE_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	changed->task = task;
	changed->state = state;
	changed->previousState = previousState;
	changed->failureReason = failureReason;
	changed->progress = progress;
	event->result = XR_SUCCESS;

	U_LOG_I("OXR EVENT: Lift task %d state %d -> %d (reason %d, progress %.2f)", (int)task, (int)previousState,
	        (int)state, (int)failureReason, (double)progress);

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_event_push_XrEventDataLiftProvidersChangedDXR(struct oxr_logger *log, struct oxr_session *sess)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrEventDataLiftProvidersChangedDXR *changed;
	struct oxr_event *event = NULL;

	ALLOC(log, inst, &event, &changed);

	changed->type = XR_TYPE_EVENT_DATA_LIFT_PROVIDERS_CHANGED_DXR;
	changed->next = NULL;
	changed->session = oxr_session_to_openxr(sess);
	event->result = XR_SUCCESS;

	lock(inst);
	push(inst, event);
	unlock(inst);

	return XR_SUCCESS;
}
#endif // OXR_HAVE_DXR_lift

XrResult
oxr_event_remove_session_events(struct oxr_logger *log, struct oxr_session *sess)
{
	struct oxr_instance *inst = sess->sys->inst;
	XrSession session = oxr_session_to_openxr(sess);

	lock(inst);

	// Walk the queue removing this session's events, keeping `prev` pointed at
	// the last KEPT node so the list is correctly relinked. The old code only
	// fixed event.next/last and never updated the predecessor's ->next, so
	// removing a *middle* event left a dangling ->next to freed memory — a later
	// walk/pop then read a freed-and-reused node (use-after-free). The CTS
	// multithreading test intersperses events from rapid session create/destroy,
	// so it routinely removes middle events and hit this.
	struct oxr_event *prev = NULL;
	struct oxr_event *e = inst->event.next;
	while (e != NULL) {
		struct oxr_event *cur = e;
		e = e->next;

		if (!is_session_link_to_event(cur, session)) {
			prev = cur;
			continue;
		}

		// Unlink cur from the list.
		if (prev != NULL) {
			prev->next = cur->next;
		} else {
			inst->event.next = cur->next;
		}
		if (cur == inst->event.last) {
			inst->event.last = prev;
		}
		free(cur);
		// prev stays the same — cur is gone.
	}

	unlock(inst);

	return XR_SUCCESS;
}

XrResult
oxr_poll_event(struct oxr_logger *log, struct oxr_instance *inst, XrEventDataBuffer *eventData)
{
	XrResult ret;

	// Walk the session list under its lock so a concurrent xrCreateSession /
	// xrDestroySession can't mutate the list or free a session mid-walk. The
	// CTS multithreading test calls all three from different threads at once;
	// without this the walk reads a freed session's ->next -> heap corruption.
	// oxr_session_poll is non-blocking on this path, so holding the lock across
	// it does not meaningfully stall create/destroy.
	os_mutex_lock(&inst->sessions_mutex);
	for (struct oxr_session *sess = inst->sessions; sess != NULL; sess = sess->next) {
		ret = oxr_session_poll(log, sess);
		if (ret != XR_SUCCESS) {
			os_mutex_unlock(&inst->sessions_mutex);
			return ret;
		}
	}
	os_mutex_unlock(&inst->sessions_mutex);

#ifdef OXR_HAVE_DXR_stereo_camera
	// ADR-043 R3: instance-level camera events (no session needed) ride the
	// same queue; the service queued them per connection.
	if (inst->extensions.DXR_stereo_camera) {
		ret = oxr_stereo_camera_poll_events(log, inst);
		if (ret != XR_SUCCESS) {
			return ret;
		}
	}
#endif

#ifdef OXR_HAVE_DXR_lift
	// Spec 4 (#2054): task / provider events of the sessions that opted in.
	ret = oxr_conv_poll_events(log, inst);
	if (ret != XR_SUCCESS) {
		return ret;
	}
#endif

	lock(inst);
	struct oxr_event *event = pop(inst);
	unlock(inst);

	if (event == NULL) {
		return XR_EVENT_UNAVAILABLE;
	}

	ret = event->result;
	memcpy(eventData, oxr_event_extra(event), event->length);

	// Log session state events being polled
	if (eventData->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
		XrEventDataSessionStateChanged *changed = (XrEventDataSessionStateChanged *)eventData;
		U_LOG_I("OXR EVENT: Polled session state change - state=%d", (int)changed->state);
	}

	free(event);

	return ret;
}
