// Copyright 2019-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Session entrypoints for the OpenXR state tracker.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup oxr_api
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "math/m_space.h"
#include "xrt/xrt_compiler.h"
#include "xrt/xrt_session.h" // #1499 denial reason enum

#include "os/os_threading.h"

#include "os/os_time.h"
#include "util/u_rendering_modes.h"
#include "util/u_debug.h"
#include "util/u_trace_marker.h"

#include "oxr_segment_views.h"
#include "oxr_frame_sync.h"
#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_two_call.h"

#include "oxr_api_funcs.h"
#include "oxr_api_verify.h"
#include "oxr_handle.h"
#include "oxr_chain.h"
#include "oxr_mcp_tools.h"
#include "oxr_legacy_mode_rule.h" // #1499 mode floor / fillability rule

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
#include "d3d11/comp_d3d11_compositor.h"
#endif

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
#include "metal/comp_metal_compositor.h"
#endif

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
#include "gl/comp_gl_compositor.h"
#endif

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
#include "vk_native/comp_vk_native_compositor.h"
#endif

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
#include "d3d12/comp_d3d12_compositor.h"
#endif


XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrCreateSession(XrInstance instance, const XrSessionCreateInfo *createInfo, XrSession *out_session)
{
	OXR_TRACE_MARKER();

	XrResult ret;
	struct oxr_instance *inst;
	struct oxr_session *sess;
	struct oxr_session **link;
	struct oxr_logger log;
	OXR_VERIFY_INSTANCE_AND_INIT_LOG(&log, instance, inst, "xrCreateSession");

	ret = oxr_verify_XrSessionCreateInfo(&log, inst, createInfo);
	if (ret != XR_SUCCESS) {
		return ret;
	}

	ret = oxr_session_create(&log, &inst->system, createInfo, &sess);
	if (ret != XR_SUCCESS) {
		return ret;
	}

	*out_session = oxr_session_to_openxr(sess);

	/* Add to session list (under lock — concurrent with poll/destroy). */
	os_mutex_lock(&inst->sessions_mutex);
	link = &inst->sessions;
	while (*link) {
		link = &(*link)->next;
	}
	*link = sess;
	os_mutex_unlock(&inst->sessions_mutex);

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrDestroySession(XrSession session)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_session **link;
	struct oxr_instance *inst;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrDestroySession");

	/* Remove from the session list under lock BEFORE freeing the session, so a
	 * concurrent oxr_poll_event walk never reaches a freed session. The actual
	 * teardown runs outside the lock — once unlinked, no walker can reach it. */
	inst = sess->sys->inst;
	os_mutex_lock(&inst->sessions_mutex);
	link = &inst->sessions;
	while (*link != sess) {
		link = &(*link)->next;
	}
	*link = sess->next;
	os_mutex_unlock(&inst->sessions_mutex);

	return oxr_handle_destroy(&log, &sess->handle);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrBeginSession(XrSession session, const XrSessionBeginInfo *beginInfo)
{
	OXR_TRACE_MARKER();

	U_LOG_D("[DisplayXR] xrBeginSession: API ENTRY viewConfig=%d",
	        beginInfo ? (int)beginInfo->primaryViewConfigurationType : -1);

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrBeginSession");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, beginInfo, XR_TYPE_SESSION_BEGIN_INFO);

	// in a headless session there is no compositor and primaryViewConfigurationType must be ignored
	if (sess->compositor != NULL) {
		OXR_VERIFY_VIEW_CONFIG_TYPE(&log, sess->sys->inst, beginInfo->primaryViewConfigurationType);
	}

	// Going to effectively double check this, but this gives us an early out.
	if (oxr_frame_sync_is_session_running(&sess->frame_sync)) {
		U_LOG_D("[DisplayXR] xrBeginSession: FAILED - already running");
		return oxr_error(&log, XR_ERROR_SESSION_RUNNING, "Session is already running");
	}

	XrResult ret = oxr_session_begin(&log, sess, beginInfo);

	U_LOG_D("[DisplayXR] xrBeginSession: ret=%d", (int)ret);

	return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrEndSession(XrSession session)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrEndSession");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_SESSION_RUNNING(&log, sess);

	return oxr_session_end(&log, sess);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrWaitFrame(XrSession session, const XrFrameWaitInfo *frameWaitInfo, XrFrameState *frameState)
{
	OXR_TRACE_MARKER();

	U_LOG_D("[DisplayXR] oxr_xrWaitFrame: API ENTRY");

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrWaitFrame");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_SESSION_RUNNING(&log, sess);
	OXR_VERIFY_ARG_TYPE_CAN_BE_NULL(&log, frameWaitInfo, XR_TYPE_FRAME_WAIT_INFO);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, frameState, XR_TYPE_FRAME_STATE);
	OXR_VERIFY_ARG_NOT_NULL(&log, frameState);

	U_LOG_D("[DisplayXR] oxr_xrWaitFrame: Calling oxr_session_frame_wait");

	XrResult res = oxr_session_frame_wait(&log, sess, frameState);

	U_LOG_D("[DisplayXR] oxr_xrWaitFrame: result=%d", (int)res);

	return res;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrBeginFrame(XrSession session, const XrFrameBeginInfo *frameBeginInfo)
{
	OXR_TRACE_MARKER();

	U_LOG_D("[DisplayXR] oxr_xrBeginFrame: API ENTRY");

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrBeginFrame");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_SESSION_RUNNING(&log, sess);
	// NULL explicitly allowed here because it's a basically empty struct.
	OXR_VERIFY_ARG_TYPE_CAN_BE_NULL(&log, frameBeginInfo, XR_TYPE_FRAME_BEGIN_INFO);

	XrResult res = oxr_session_frame_begin(&log, sess);

	U_LOG_D("[DisplayXR] oxr_xrBeginFrame: result=%d", (int)res);

#ifdef XRT_FEATURE_RENDERDOC
	if (sess->sys->inst->rdoc_api) {
#ifndef XR_USE_PLATFORM_ANDROID
		sess->sys->inst->rdoc_api->StartFrameCapture(NULL, NULL);
#endif
	}
#endif

	return res;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrEndFrame(XrSession session, const XrFrameEndInfo *frameEndInfo)
{
	OXR_TRACE_MARKER();

	U_LOG_D("[DisplayXR] oxr_xrEndFrame: API ENTRY");

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrEndFrame");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_SESSION_RUNNING(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, frameEndInfo, XR_TYPE_FRAME_END_INFO);

	// Get from compositor.
	struct xrt_system_compositor_info *info = sess->sys->xsysc ? &sess->sys->xsysc->info : NULL;

	// headless extension does not modify the layer count
	uint32_t max_layers = XRT_MAX_LAYERS;
	if (info) {
		max_layers = info->max_layers;
	}

	if (frameEndInfo->layerCount > max_layers) {
		return oxr_error(&log, XR_ERROR_LAYER_LIMIT_EXCEEDED, "(layerCount == %u) exceeds limit %u",
		                 frameEndInfo->layerCount, max_layers);
	}


#ifdef XRT_FEATURE_RENDERDOC
	if (sess->sys->inst->rdoc_api) {
#ifndef XR_USE_PLATFORM_ANDROID
		sess->sys->inst->rdoc_api->EndFrameCapture(NULL, NULL);
#endif
	}
#endif

	XrResult res = oxr_session_frame_end(&log, sess, frameEndInfo);

	return res;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrRequestExitSession(XrSession session)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrRequestExitSession");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_SESSION_RUNNING(&log, sess);

	/* #2467: an app may call this on one thread while it polls events on
	 * another (`session` is not externsync here). xrPollEvent makes its state
	 * changes (VISIBLE -> FOCUSED) under sessions_mutex; without the same lock
	 * a promotion could land between this walk's VISIBLE and STOPPING and leave
	 * the session FOCUSED, so the app's xrEndSession fails NOT_STOPPING. */
	struct oxr_instance *inst = sess->sys->inst;
	os_mutex_lock(&inst->sessions_mutex);
	XrResult ret = oxr_session_request_exit(&log, sess);
	os_mutex_unlock(&inst->sessions_mutex);

	return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrLocateViews(XrSession session,
                  const XrViewLocateInfo *viewLocateInfo,
                  XrViewState *viewState,
                  uint32_t viewCapacityInput,
                  uint32_t *viewCountOutput,
                  XrView *views)
{
	OXR_TRACE_MARKER();

	U_LOG_D("[DisplayXR] xrLocateViews: API ENTRY viewConfig=%d cap=%u",
	        viewLocateInfo ? (int)viewLocateInfo->viewConfigurationType : -1, viewCapacityInput);

	struct oxr_session *sess;
	struct oxr_space *spc;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrLocateViews");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, viewLocateInfo, XR_TYPE_VIEW_LOCATE_INFO);
	OXR_VERIFY_SPACE_NOT_NULL(&log, viewLocateInfo->space, spc);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, viewState, XR_TYPE_VIEW_STATE);
	OXR_VERIFY_VIEW_CONFIG_TYPE(&log, sess->sys->inst, viewLocateInfo->viewConfigurationType);

	if (viewCapacityInput == 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, viewCountOutput);
	} else {
		OXR_VERIFY_ARG_NOT_NULL(&log, views);
	}

	for (uint32_t i = 0; i < viewCapacityInput; i++) {
		OXR_VERIFY_ARG_ARRAY_ELEMENT_TYPE(&log, views, i, XR_TYPE_VIEW);
	}

	if (viewLocateInfo->displayTime <= (XrTime)0) {
		return oxr_error(&log, XR_ERROR_TIME_INVALID, "(time == %" PRIi64 ") is not a valid time.",
		                 viewLocateInfo->displayTime);
	}

	// #1486: the view configuration THIS session was begun with - the system
	// may advertise more than one, but a session locates in exactly one.
	if (viewLocateInfo->viewConfigurationType != sess->view_config_type) {
		return oxr_error(&log, XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED,
		                 "(viewConfigurationType == 0x%08x) "
		                 "unsupported view configuration type",
		                 viewLocateInfo->viewConfigurationType);
	}

#ifdef OXR_HAVE_DXR_win32_window_binding
	// v9 (ADR-060): a texture target chained on the locate frames THESE views
	// only (the window metrics read during it); xrEndFrame's value is untouched.
	oxr_texture_target_locate(&log, sess, viewLocateInfo);
#endif
#ifdef OXR_HAVE_DXR_weave
	// XR_DXR_weave v27 (ADR-067): a chained select names the weave window these
	// views are for.
	XrResult res = oxr_weave_window_locate_views( //
	    &log,                                     //
	    sess,                                     //
	    viewLocateInfo,                           //
	    viewState,                                //
	    viewCapacityInput,                        //
	    viewCountOutput,                          //
	    views);                                   //
#else
	XrResult res = oxr_session_locate_views( //
	    &log,                                //
	    sess,                                //
	    viewLocateInfo,                      //
	    0,                                   //
	    viewState,                           //
	    viewCapacityInput,                   //
	    viewCountOutput,                     //
	    views);                              //
#endif
#ifdef OXR_HAVE_DXR_win32_window_binding
	oxr_texture_target_locate_end(sess);
#endif

	// Cache recommended-view signal for MCP introspection.
	if (res == XR_SUCCESS && viewCapacityInput > 0 && views != NULL) {
		uint32_t n = viewCountOutput != NULL ? *viewCountOutput : viewCapacityInput;
		if (n > viewCapacityInput) {
			n = viewCapacityInput;
		}
		uint64_t t_ns = time_state_ts_to_monotonic_ns(sess->sys->inst->timekeeping,
		                                              viewLocateInfo->displayTime);
		oxr_mcp_tools_record_recommended(sess, n, views, t_ns);
	}

	return res;
}


/*
 *
 * XR_KHR_visibility_mask
 *
 */

#ifdef OXR_HAVE_KHR_visibility_mask
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetVisibilityMaskKHR(XrSession session,
                           XrViewConfigurationType viewConfigurationType,
                           uint32_t viewIndex,
                           XrVisibilityMaskTypeKHR visibilityMaskType,
                           XrVisibilityMaskKHR *visibilityMask)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrGetVisibilityMaskKHR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);

	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, KHR_visibility_mask);

	visibilityMask->vertexCountOutput = 0;
	visibilityMask->indexCountOutput = 0;

	OXR_VERIFY_VIEW_CONFIG_TYPE(&log, sess->sys->inst, viewConfigurationType);
	if (viewConfigurationType != sess->view_config_type) {
		return oxr_error(&log, XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED,
		                 "(viewConfigurationType == 0x%08x) unsupported view configuration type",
		                 viewConfigurationType);
	}

	OXR_VERIFY_VIEW_INDEX(&log, viewIndex);

	if (visibilityMaskType != XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR &&
	    visibilityMaskType != XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR &&
	    visibilityMaskType != XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "(visibilityMaskType == %d) is invalid",
		                 visibilityMaskType);
	}

	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, visibilityMask, XR_TYPE_VISIBILITY_MASK_KHR);

	if (visibilityMask->vertexCapacityInput != 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, visibilityMask->vertices);
	}

	if (visibilityMask->indexCapacityInput != 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, visibilityMask->indices);
	}

	return oxr_session_get_visibility_mask(&log, sess, visibilityMaskType, viewIndex, visibilityMask);
}
#endif // OXR_HAVE_KHR_visibility_mask


/*
 *
 * XR_EXT_performance_settings
 *
 */

#ifdef OXR_HAVE_EXT_performance_settings
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrPerfSettingsSetPerformanceLevelEXT(XrSession session,
                                         XrPerfSettingsDomainEXT domain,
                                         XrPerfSettingsLevelEXT level)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrPerfSettingsSetPerformanceLevelEXT");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, EXT_performance_settings);
	// check parameters
	if (domain != XR_PERF_SETTINGS_DOMAIN_CPU_EXT && domain != XR_PERF_SETTINGS_DOMAIN_GPU_EXT) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid domain %d, must be 1(CPU) or 2(GPU)",
		                 domain);
	}

	if (level != XR_PERF_SETTINGS_LEVEL_POWER_SAVINGS_EXT && level != XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT &&
	    level != XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT && level != XR_PERF_SETTINGS_LEVEL_BOOST_EXT) {
		return oxr_error(
		    &log, XR_ERROR_VALIDATION_FAILURE,
		    "Invalid level %d, must be 0(POWER SAVE), 25(SUSTAINED LOW), 50(SUSTAINED_HIGH) or 75(BOOST)",
		    level);
	}

	return oxr_session_set_perf_level(&log, sess, domain, level);
}
#endif // OXR_HAVE_EXT_performance_settings


/*
 *
 * XR_EXT_thermal_query
 *
 */

#ifdef XR_EXT_thermal_query

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrThermalGetTemperatureTrendEXT(XrSession session,
                                    XrPerfSettingsDomainEXT domain,
                                    XrPerfSettingsNotificationLevelEXT *notificationLevel,
                                    float *tempHeadroom,
                                    float *tempSlope)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrThermalGetTemperatureTrendEXT");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);

	return oxr_error(&log, XR_ERROR_HANDLE_INVALID, "Not implemented");
}

#endif

/*
 *
 * XR_EXT_hand_tracking
 *
 */

#ifdef OXR_HAVE_EXT_hand_tracking

static XrResult
oxr_hand_tracker_destroy_cb(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	struct oxr_hand_tracker *hand_tracker = (struct oxr_hand_tracker *)hb;

	free(hand_tracker);

	return XR_SUCCESS;
}

/*!
 * The hand-tracking roles are dynamic (ADR-034 Amendment 3): multiple input
 * providers may carry hand tracking, and which one is the source follows
 * provider presence, exactly like the controller roles. This resolves the
 * tracker's data-source devices from the session's cached dynamic roles —
 * once at create, and again from the joint-locate path whenever the
 * generation moves (the cache itself is refreshed by `xrSyncActions`; a
 * client that never syncs actions gets a direct `get_roles` on first use
 * via the generation-0 cache state below).
 */
void
oxr_hand_tracker_resolve_sources(struct oxr_logger *log, struct oxr_hand_tracker *hand_tracker)
{
	struct oxr_session *sess = hand_tracker->sess;
	struct oxr_system *sys = sess->sys;

	struct xrt_system_roles roles = XRT_STRUCT_INIT;
	bool have_roles = false;

	if (0 == os_mutex_trylock(&sys->sync_actions_mutex)) {
		if (sys->dynamic_roles_cache.generation_id != 0) {
			roles = sys->dynamic_roles_cache;
			have_roles = true;
		}
		os_mutex_unlock(&sys->sync_actions_mutex);
	}
	if (!have_roles) {
		// No sync has run yet (or the lock was contended) — ask the
		// system directly; over IPC this is the same forwarded call
		// xrSyncActions makes.
		xrt_system_devices_get_roles(sys->xsysd, &roles);
	}

	if (hand_tracker->roles_generation == roles.generation_id) {
		return; // Nothing moved.
	}
	hand_tracker->roles_generation = roles.generation_id;

	const bool is_left = hand_tracker->hand == XR_HAND_LEFT_EXT;

#define OXR_SET_HT_DATA_SOURCE(SRC, SRC_TYPE)                                                                          \
	{                                                                                                              \
		int32_t idx = is_left ? roles.hand_tracking.SRC.left : roles.hand_tracking.SRC.right;                 \
		struct xrt_device *xdev = NULL;                                                                        \
		if (idx >= 0 && (size_t)idx < sys->xsysd->xdev_count) {                                                \
			xdev = sys->xsysd->xdevs[idx];                                                                 \
		}                                                                                                      \
                                                                                                                       \
		hand_tracker->SRC.xdev = NULL;                                                                         \
		if (xdev != NULL && xdev->supported.hand_tracking) {                                                   \
			const enum xrt_input_name ht_input_name =                                                      \
			    is_left ? XRT_INPUT_HT_##SRC_TYPE##_LEFT : XRT_INPUT_HT_##SRC_TYPE##_RIGHT;                \
			struct xrt_input *input = NULL;                                                                \
			if (oxr_xdev_find_input(xdev, ht_input_name, &input) && input != NULL) {                       \
				hand_tracker->SRC = (struct oxr_hand_tracking_data_source){                            \
				    .xdev = xdev,                                                                      \
				    .input_name = ht_input_name,                                                       \
				};                                                                                     \
			}                                                                                              \
		}                                                                                                      \
                                                                                                                       \
		if (xdev != NULL && hand_tracker->SRC.xdev == NULL)                                                    \
			oxr_warn(log, "We got hand tracking xdev (%s) but it didn't have a hand tracking input.",      \
			         #SRC);                                                                                \
	}

	OXR_SET_HT_DATA_SOURCE(unobstructed, UNOBSTRUCTED)
	OXR_SET_HT_DATA_SOURCE(conforming, CONFORMING)
#undef OXR_SET_HT_DATA_SOURCE
}

XrResult
oxr_hand_tracker_create(struct oxr_logger *log,
                        struct oxr_session *sess,
                        const XrHandTrackerCreateInfoEXT *createInfo,
                        struct oxr_hand_tracker **out_hand_tracker)
{
	if (!oxr_system_get_hand_tracking_support(log, sess->sys->inst)) {
		return oxr_error(log, XR_ERROR_FEATURE_UNSUPPORTED, "System does not support hand tracking");
	}

	struct oxr_hand_tracker *hand_tracker = NULL;
	OXR_ALLOCATE_HANDLE_OR_RETURN(log, hand_tracker, OXR_XR_DEBUG_HTRACKER, oxr_hand_tracker_destroy_cb,
	                              &sess->handle);

	hand_tracker->sess = sess;
	hand_tracker->hand = createInfo->hand;
	hand_tracker->hand_joint_set = createInfo->handJointSet;

	// Find the assigned devices (dynamic roles; re-resolved on
	// generation moves from the joint-locate path).
	oxr_hand_tracker_resolve_sources(log, hand_tracker);

	hand_tracker->requested_sources_count = ARRAY_SIZE(hand_tracker->requested_sources);
	hand_tracker->requested_sources[0] = &hand_tracker->unobstructed;
	hand_tracker->requested_sources[1] = &hand_tracker->conforming;

#ifdef OXR_HAVE_EXT_hand_tracking_data_source
	const XrHandTrackingDataSourceInfoEXT *data_source_info = NULL;
	if (sess->sys->inst->extensions.EXT_hand_tracking_data_source) {
		data_source_info = OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT,
		                                            XrHandTrackingDataSourceInfoEXT);
	}

	if (data_source_info != NULL) {

		const uint32_t source_count =
		    MIN(data_source_info->requestedDataSourceCount, hand_tracker->requested_sources_count);
		hand_tracker->requested_sources_count = 0;
		memset((void *)hand_tracker->requested_sources, 0, sizeof(hand_tracker->requested_sources));

		for (uint32_t i = 0; i < source_count; ++i) {
			const struct oxr_hand_tracking_data_source *requested_source = NULL;
			switch (data_source_info->requestedDataSources[i]) {
			case XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT:
				requested_source = &hand_tracker->unobstructed;
				break;
			case XR_HAND_TRACKING_DATA_SOURCE_CONTROLLER_EXT:
				requested_source = &hand_tracker->conforming;
				break;
			default: break;
			}
			if (requested_source && requested_source->xdev != NULL) {
				hand_tracker->requested_sources[hand_tracker->requested_sources_count++] =
				    requested_source;
			}
		}

		if (hand_tracker->requested_sources_count == 0) {
			return oxr_error(
			    log, XR_ERROR_FEATURE_UNSUPPORTED,
			    "None of the requested data sources are supported by the current hand-tracking device(s).");
		}

		const size_t sort_size = hand_tracker->requested_sources_count;
		const size_t elem_size = sizeof(const struct oxr_hand_tracking_data_source *);
		qsort((void *)hand_tracker->requested_sources, sort_size, elem_size, oxr_hand_tracking_data_source_cmp);
	}
#endif

	*out_hand_tracker = hand_tracker;

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrCreateHandTrackerEXT(XrSession session,
                           const XrHandTrackerCreateInfoEXT *createInfo,
                           XrHandTrackerEXT *handTracker)
{
	OXR_TRACE_MARKER();

	struct oxr_hand_tracker *hand_tracker = NULL;
	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	XrResult ret;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrCreateHandTrackerEXT");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, createInfo, XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT);
	OXR_VERIFY_ARG_NOT_NULL(&log, handTracker);

	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, EXT_hand_tracking);

	if (createInfo->hand != XR_HAND_LEFT_EXT && createInfo->hand != XR_HAND_RIGHT_EXT) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid hand value %d\n", createInfo->hand);
	}

#ifdef OXR_HAVE_EXT_hand_tracking_data_source
	const XrHandTrackingDataSourceInfoEXT *data_source_info = NULL;
	if (sess->sys->inst->extensions.EXT_hand_tracking_data_source) {
		data_source_info = OXR_GET_INPUT_FROM_CHAIN(createInfo, XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT,
		                                            XrHandTrackingDataSourceInfoEXT);
	}
	OXR_VERIFY_HAND_TRACKING_DATA_SOURCE_OR_NULL(&log, data_source_info);
#endif

	ret = oxr_hand_tracker_create(&log, sess, createInfo, &hand_tracker);
	if (ret != XR_SUCCESS) {
		return ret;
	}

	*handTracker = oxr_hand_tracker_to_openxr(hand_tracker);

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrDestroyHandTrackerEXT(XrHandTrackerEXT handTracker)
{
	OXR_TRACE_MARKER();

	struct oxr_hand_tracker *hand_tracker;
	struct oxr_logger log;
	OXR_VERIFY_HAND_TRACKER_AND_INIT_LOG(&log, handTracker, hand_tracker, "xrDestroyHandTrackerEXT");

	return oxr_handle_destroy(&log, &hand_tracker->handle);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrLocateHandJointsEXT(XrHandTrackerEXT handTracker,
                          const XrHandJointsLocateInfoEXT *locateInfo,
                          XrHandJointLocationsEXT *locations)
{
	OXR_TRACE_MARKER();

	struct oxr_hand_tracker *hand_tracker;
	struct oxr_space *spc;
	struct oxr_logger log;
	OXR_VERIFY_HAND_TRACKER_AND_INIT_LOG(&log, handTracker, hand_tracker, "xrLocateHandJointsEXT");
	OXR_VERIFY_SESSION_NOT_LOST(&log, hand_tracker->sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, locateInfo, XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, locations, XR_TYPE_HAND_JOINT_LOCATIONS_EXT);
	OXR_VERIFY_ARG_NOT_NULL(&log, locations->jointLocations);
	OXR_VERIFY_SPACE_NOT_NULL(&log, locateInfo->baseSpace, spc);


	if (locateInfo->time <= (XrTime)0) {
		return oxr_error(&log, XR_ERROR_TIME_INVALID, "(time == %" PRIi64 ") is not a valid time.",
		                 locateInfo->time);
	}

	if (hand_tracker->hand_joint_set == XR_HAND_JOINT_SET_DEFAULT_EXT) {
		if (locations->jointCount != XR_HAND_JOINT_COUNT_EXT) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "joint count must be %d, not %d\n",
			                 XR_HAND_JOINT_COUNT_EXT, locations->jointCount);
		}
	};

	XrHandJointVelocitiesEXT *vel =
	    OXR_GET_OUTPUT_FROM_CHAIN(locations, XR_TYPE_HAND_JOINT_VELOCITIES_EXT, XrHandJointVelocitiesEXT);
	if (vel) {
		if (vel->jointCount <= 0) {
			return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
			                 "XrHandJointVelocitiesEXT joint count "
			                 "must be >0, is %d\n",
			                 vel->jointCount);
		}
		if (hand_tracker->hand_joint_set == XR_HAND_JOINT_SET_DEFAULT_EXT) {
			if (vel->jointCount != XR_HAND_JOINT_COUNT_EXT) {
				return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
				                 "XrHandJointVelocitiesEXT joint count must "
				                 "be %d, not %d\n",
				                 XR_HAND_JOINT_COUNT_EXT, locations->jointCount);
			}
		}
	}

#ifdef OXR_HAVE_EXT_hand_tracking_data_source
	const XrHandTrackingDataSourceStateEXT *data_source_state = NULL;
	if (hand_tracker->sess->sys->inst->extensions.EXT_hand_tracking_data_source) {
		data_source_state = OXR_GET_OUTPUT_FROM_CHAIN(locations, XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT,
		                                              XrHandTrackingDataSourceStateEXT);
	}

	if (data_source_state != NULL) {
		OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, data_source_state, XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT);
		OXR_VERIFY_ARG_NOT_ZERO(&log, hand_tracker->requested_sources_count);
	}
#endif

	return oxr_session_hand_joints(&log, hand_tracker, locateInfo, locations);
}

#endif

/*
 *
 * XR_MNDX_force_feedback_curl
 *
 */

#ifdef XR_MNDX_force_feedback_curl

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrApplyForceFeedbackCurlMNDX(XrHandTrackerEXT handTracker, const XrForceFeedbackCurlApplyLocationsMNDX *locations)
{
	OXR_TRACE_MARKER();

	struct oxr_hand_tracker *hand_tracker;
	struct oxr_logger log;
	OXR_VERIFY_HAND_TRACKER_AND_INIT_LOG(&log, handTracker, hand_tracker, "xrApplyForceFeedbackCurlMNDX");
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, locations, XR_TYPE_FORCE_FEEDBACK_CURL_APPLY_LOCATIONS_MNDX);

	return oxr_session_apply_force_feedback(&log, hand_tracker, locations);
}

#endif

/*
 *
 * XR_FB_display_refresh_rate
 *
 */

#ifdef OXR_HAVE_FB_display_refresh_rate

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrEnumerateDisplayRefreshRatesFB(XrSession session,
                                     uint32_t displayRefreshRateCapacityInput,
                                     uint32_t *displayRefreshRateCountOutput,
                                     float *displayRefreshRates)
{
	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrEnumerateDisplayRefreshRatesFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);

	// headless
	if (!sess->sys->xsysc) {
		*displayRefreshRateCountOutput = 0;
		return XR_SUCCESS;
	}

	OXR_TWO_CALL_HELPER(&log, displayRefreshRateCapacityInput, displayRefreshRateCountOutput, displayRefreshRates,
	                    sess->sys->xsysc->info.refresh_rate_count, sess->sys->xsysc->info.refresh_rates_hz,
	                    XR_SUCCESS);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetDisplayRefreshRateFB(XrSession session, float *displayRefreshRate)
{
	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrGetDisplayRefreshRateFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);

	// headless
	if (!sess->sys->xsysc) {
		*displayRefreshRate = 0.0f;
		return XR_SUCCESS;
	}

	if (sess->sys->xsysc->info.refresh_rate_count < 1) {
		return XR_ERROR_RUNTIME_FAILURE;
	}

	return oxr_session_get_display_refresh_rate(&log, sess, displayRefreshRate);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrRequestDisplayRefreshRateFB(XrSession session, float displayRefreshRate)
{
	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrRequestDisplayRefreshRateFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);

	if (displayRefreshRate == 0.0f) {
		return XR_SUCCESS;
	}

	/*
	 * For the requested display refresh rate, truncating to two decimal
	 * places and checking if it's in the supported refresh rates.
	 */
	bool found = false;
	for (int i = 0; i < (int)sess->sys->xsysc->info.refresh_rate_count; ++i) {
		if ((int)(displayRefreshRate * 100.0f) == (int)(sess->sys->xsysc->info.refresh_rates_hz[i] * 100.0f)) {
			found = true;
			break;
		}
	}
	if (!found) {
		return XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB;
	}

	return oxr_session_request_display_refresh_rate(&log, sess, displayRefreshRate);
}

#endif

/*
 *
 * XR_FB_haptic_pcm
 *
 */

#ifdef OXR_HAVE_FB_haptic_pcm

static bool
get_action_output_pcm_sample_rate(struct oxr_session *sess, struct oxr_action_cache *cache, float *sample_rate)
{
	for (uint32_t i = 0; i < cache->output_count; i++) {
		struct oxr_action_output *output = &cache->outputs[i];
		struct xrt_device *xdev = output->xdev;

		struct xrt_output_limits output_limits;
		xrt_result_t result = xrt_device_get_output_limits(xdev, &output_limits);
		if (result != XRT_SUCCESS) {
			// default to something sane
			output_limits = (struct xrt_output_limits){0};
		}

		(*sample_rate) = output_limits.haptic_pcm_sample_rate;
		if (output_limits.haptic_pcm_sample_rate > 0) {
			return true;
		}
	}

	return false;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetDeviceSampleRateFB(XrSession session,
                            const XrHapticActionInfo *hapticActionInfo,
                            XrDevicePcmSampleRateGetInfoFB *deviceSampleRate)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_action *act = NULL;
	struct oxr_subaction_paths subaction_paths = {0};
	struct oxr_logger log;
	XrResult ret;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrGetDeviceSampleRateFB");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, hapticActionInfo, XR_TYPE_HAPTIC_ACTION_INFO);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, deviceSampleRate, XR_TYPE_DEVICE_PCM_SAMPLE_RATE_GET_INFO_FB);
	OXR_VERIFY_ACTION_NOT_NULL(&log, hapticActionInfo->action, act);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, FB_haptic_pcm);

	// get the subaction paths
	ret = oxr_verify_subaction_path_get(&log, act->act_set->inst, hapticActionInfo->subactionPath,
	                                    &act->data->subaction_paths, &subaction_paths, "getInfo->subactionPath");
	if (ret != XR_SUCCESS) {
		return ret;
	}

	// make sure it's a vibration action
	if (act->data->action_type != XR_ACTION_TYPE_VIBRATION_OUTPUT) {
		return oxr_error(&log, XR_ERROR_ACTION_TYPE_MISMATCH, "Not created with output vibration type");
	}

	// get the attached action
	struct oxr_action_attachment *act_attached = NULL;

	oxr_session_get_action_attachment(sess, act->act_key, &act_attached);
	if (act_attached == NULL) {
		return oxr_error(&log, XR_ERROR_ACTIONSET_NOT_ATTACHED, "Action has not been attached to this session");
	}

	// find any device with a valid sample rate, and return it
#define GET_SAMPLE_RATE(X)                                                                                             \
	if (subaction_paths.X || subaction_paths.any) {                                                                \
		if (get_action_output_pcm_sample_rate(sess, &act_attached->X, &deviceSampleRate->sampleRate))          \
			return oxr_session_success_focused_result(sess);                                               \
	}

	OXR_FOR_EACH_SUBACTION_PATH(GET_SAMPLE_RATE)
#undef GET_SAMPLE_RATE

	// no devices found
	deviceSampleRate->sampleRate = 0;

	return XR_SUCCESS;
}

#endif

/*
 *
 * XR_KHR_android_thread_settings
 *
 */

#ifdef OXR_HAVE_KHR_android_thread_settings

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrSetAndroidApplicationThreadKHR(XrSession session, XrAndroidThreadTypeKHR threadType, uint32_t threadId)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrSetAndroidApplicationThreadKHR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);

	if (threadType != XR_ANDROID_THREAD_TYPE_APPLICATION_MAIN_KHR &&
	    threadType != XR_ANDROID_THREAD_TYPE_APPLICATION_WORKER_KHR &&
	    threadType != XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR &&
	    threadType != XR_ANDROID_THREAD_TYPE_RENDERER_WORKER_KHR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "(threadType == %d) is invalid", threadType);
	}

	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, KHR_android_thread_settings);

	return oxr_session_android_thread_settings(&log, sess, threadType, threadId);
}

#endif

#ifdef OXR_HAVE_EXT_plane_detection

static XrResult
oxr_plane_detector_destroy_cb(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	struct oxr_plane_detector_ext *pd = (struct oxr_plane_detector_ext *)hb;

	free(pd->xr_locations);

	if (pd->detection_id > 0) {
		enum xrt_result xret = xrt_device_destroy_plane_detection_ext(pd->xdev, pd->detection_id);
		if (xret != XRT_SUCCESS) {
			return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
			                 "Internal error in xrDestroyPlaneDetectorEXT: %d", xret);
		}
	}

	xrt_plane_detections_ext_clear(&pd->detections);

	free(pd);

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrCreatePlaneDetectorEXT(XrSession session,
                             const XrPlaneDetectorCreateInfoEXT *createInfo,
                             XrPlaneDetectorEXT *planeDetector)
{
	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrCreatePlaneDetectorEXT");
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, createInfo, XR_TYPE_PLANE_DETECTOR_CREATE_INFO_EXT);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, EXT_plane_detection);

	//! @todo support planes on other devices
	struct xrt_device *xdev = GET_XDEV_BY_ROLE(sess->sys, head);
	if (!xdev->supported.planes) {
		return XR_ERROR_FEATURE_UNSUPPORTED;
	}

	if (createInfo->flags != 0 && createInfo->flags != XR_PLANE_DETECTOR_ENABLE_CONTOUR_BIT_EXT) {
		//! @todo: Disabled to allow Monado forks with internal extensions to have more values.
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid plane detector creation flags: %lx",
		                 createInfo->flags);
	}

	struct oxr_plane_detector_ext *out_pd = NULL;
	OXR_ALLOCATE_HANDLE_OR_RETURN(&log, out_pd, OXR_XR_DEBUG_PLANEDET, oxr_plane_detector_destroy_cb,
	                              &sess->handle);

	out_pd->sess = sess;
	if ((createInfo->flags & XR_PLANE_DETECTOR_ENABLE_CONTOUR_BIT_EXT) != 0) {
		out_pd->flags |= XRT_PLANE_DETECTOR_FLAGS_CONTOUR_EXT;
	}

	out_pd->xdev = xdev;

	// no plane detection started on creation
	out_pd->state = XR_PLANE_DETECTION_STATE_NONE_EXT;

	out_pd->detection_id = 0;

	out_pd->xr_locations = NULL;

	*planeDetector = oxr_plane_detector_to_openxr(out_pd);

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrDestroyPlaneDetectorEXT(XrPlaneDetectorEXT planeDetector)
{
	struct oxr_logger log;
	struct oxr_plane_detector_ext *pd;

	OXR_VERIFY_PLANE_DETECTOR_AND_INIT_LOG(&log, planeDetector, pd, "xrDestroyPlaneDetectorEXT");

	return oxr_handle_destroy(&log, &pd->handle);
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrBeginPlaneDetectionEXT(XrPlaneDetectorEXT planeDetector, const XrPlaneDetectorBeginInfoEXT *beginInfo)
{
	struct oxr_logger log;
	struct oxr_plane_detector_ext *pd;
	struct oxr_space *spc;

	OXR_VERIFY_PLANE_DETECTOR_AND_INIT_LOG(&log, planeDetector, pd, "xrBeginPlaneDetectionEXT");
	OXR_VERIFY_SPACE_NOT_NULL(&log, beginInfo->baseSpace, spc);
	OXR_VERIFY_ARG_NOT_ZERO(&log, beginInfo->maxPlanes);
	OXR_VERIFY_POSE(&log, beginInfo->boundingBoxPose);
	if (beginInfo->time < 1) {
		return oxr_error(&log, XR_ERROR_TIME_INVALID, "Time %" PRId64 " invalid", beginInfo->time);
	}

	if (!pd->xdev->supported.planes) {
		return XR_ERROR_FEATURE_UNSUPPORTED;
	}

	if (beginInfo->orientationCount > 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, beginInfo->orientations);
	}


	// BoundingBox, pose is relative to baseSpace spc
	struct xrt_pose T_base_bb = {
	    .orientation =
	        {
	            .x = beginInfo->boundingBoxPose.orientation.x,
	            .y = beginInfo->boundingBoxPose.orientation.y,
	            .z = beginInfo->boundingBoxPose.orientation.z,
	            .w = beginInfo->boundingBoxPose.orientation.w,
	        },
	    .position =
	        {
	            .x = beginInfo->boundingBoxPose.position.x,
	            .y = beginInfo->boundingBoxPose.position.y,
	            .z = beginInfo->boundingBoxPose.position.z,
	        },
	};

	// Get plane tracker xdev relation in bounding box baseSpc too. The inverse of this relation is the transform
	// from baseSpace spc to xdev space and can transform bounding box pose into xdev space.
	struct xrt_space_relation T_base_xdev; // What we get, xdev in base space.
	XrResult ret = oxr_space_locate_device(&log, pd->xdev, spc, beginInfo->time, &T_base_xdev);
	if (ret != XR_SUCCESS) {
		return ret;
	}

	if (T_base_xdev.relation_flags == 0) {
		return XR_ERROR_SPACE_NOT_LOCATABLE_EXT;
	}

	struct xrt_space_relation T_xdev_bb; // This is what we want, BoundingBox in xdev space.
	struct xrt_relation_chain xrc = {0};
	m_relation_chain_push_pose_if_not_identity(&xrc, &T_base_bb); // T_base_bb
	m_relation_chain_push_inverted_relation(&xrc, &T_base_xdev);  // T_xdev_base
	m_relation_chain_resolve(&xrc, &T_xdev_bb);

	if (T_xdev_bb.relation_flags == 0) {
		return XR_ERROR_SPACE_NOT_LOCATABLE_EXT;
	}

	struct xrt_plane_detector_begin_info_ext query;
	// the plane detector id is the raw handle (in our implementation: pointer to xrt_plane_detector)
	query.detector_flags = pd->flags;

	//! @todo be more graceful
	if (beginInfo->orientationCount > XRT_MAX_PLANE_ORIENTATIONS_EXT) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Too many plane orientations");
	}

	if (beginInfo->semanticTypeCount > XRT_MAX_PLANE_SEMANTIC_TYPE_EXT) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Too many plane semantic types");
	}

	query.orientation_count = beginInfo->orientationCount;
	for (uint32_t i = 0; i < beginInfo->orientationCount; i++) {
		// 1:1 mapped
		query.orientations[i] = (enum xrt_plane_detector_orientation_ext)beginInfo->orientations[i];
	}

	query.semantic_type_count = beginInfo->semanticTypeCount;
	for (uint32_t i = 0; i < beginInfo->semanticTypeCount; i++) {
		// 1:1 mapped
		query.semantic_types[i] = (enum xrt_plane_detector_semantic_type_ext)beginInfo->semanticTypes[i];
	}

	query.max_planes = beginInfo->maxPlanes;
	query.min_area = beginInfo->minArea;

	// extents are invariant under pose transforms
	query.bounding_box_extent.x = beginInfo->boundingBoxExtent.width;
	query.bounding_box_extent.y = beginInfo->boundingBoxExtent.height;
	query.bounding_box_extent.z = beginInfo->boundingBoxExtent.depth;

	query.bounding_box_pose = T_xdev_bb.pose;


	enum xrt_result xret;

	// The xrt backend tracks plane detections to be able to clean up when the client dies.
	// Because it tracks them as standalone objects, it can not know that this plane detection is replacing a
	// previous one. Therefore we need to explicitly destroy the previous detection.
	if (pd->detection_id > 0) {
		xret = xrt_device_destroy_plane_detection_ext(pd->xdev, pd->detection_id);
		if (xret != XRT_SUCCESS) {
			return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE,
			                 "Internal error in xrBeginPlaneDetectionEXT: Failed to destroy previous plane "
			                 "detection: %d",
			                 xret);
		}
	}

	xret = xrt_device_begin_plane_detection_ext(pd->xdev, &query, pd->detection_id, &pd->detection_id);
	if (xret != XRT_SUCCESS) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Internal error in xrBeginPlaneDetectionEXT: %d",
		                 xret);
	}

	xrt_plane_detections_ext_clear(&pd->detections);

	// This makes sure a call to xrGetPlaneDetectionsEXT won't see a previous state, in particular a previous DONE.
	pd->state = XR_PLANE_DETECTION_STATE_PENDING_EXT;

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetPlaneDetectionStateEXT(XrPlaneDetectorEXT planeDetector, XrPlaneDetectionStateEXT *state)
{
	struct oxr_logger log;
	struct oxr_plane_detector_ext *pd;
	enum xrt_result xret;

	OXR_VERIFY_PLANE_DETECTOR_AND_INIT_LOG(&log, planeDetector, pd, "xrGetPlaneDetectionsEXT");

	enum xrt_plane_detector_state_ext xstate = 0;

	xret = xrt_device_get_plane_detection_state_ext(pd->xdev, pd->detection_id, &xstate);
	if (xret != XRT_SUCCESS) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Internal error in xrGetPlaneDetectionStateEXT: %d",
		                 xret);
	}

	*state = (XrPlaneDetectionStateEXT)xstate; // 1:1 mapped

	pd->state = *state;

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetPlaneDetectionsEXT(XrPlaneDetectorEXT planeDetector,
                            const XrPlaneDetectorGetInfoEXT *info,
                            XrPlaneDetectorLocationsEXT *locations)
{
	struct oxr_logger log;
	struct oxr_plane_detector_ext *pd;
	struct oxr_space *spc;
	enum xrt_result xret;

	OXR_VERIFY_PLANE_DETECTOR_AND_INIT_LOG(&log, planeDetector, pd, "xrGetPlaneDetectionsEXT");
	OXR_VERIFY_SPACE_NOT_NULL(&log, info->baseSpace, spc);
	if (info->time < 1) {
		return oxr_error(&log, XR_ERROR_TIME_INVALID, "Time %" PRId64 " invalid", info->time);
	}

	if (!pd->xdev->supported.planes) {
		return XR_ERROR_FEATURE_UNSUPPORTED;
	}

	if (pd->state != XR_PLANE_DETECTION_STATE_DONE_EXT) {
		locations->planeLocationCountOutput = 0;
		return XR_ERROR_CALL_ORDER_INVALID;
	}

	xret = xrt_device_get_plane_detections_ext(pd->xdev, pd->detection_id, &pd->detections);
	if (xret != XRT_SUCCESS) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Internal error in xrGetPlaneDetectionsEXT: %d", xret);
	}

	struct xrt_space_relation T_base_xdev; // What we get, xdev in base space.
	XrResult ret = oxr_space_locate_device(&log, pd->xdev, spc, info->time, &T_base_xdev);
	if (ret != XR_SUCCESS) {
		return ret;
	}

	if (T_base_xdev.relation_flags == 0) {
		return XR_ERROR_SPACE_NOT_LOCATABLE_EXT;
	}

	// create dynamic array for two call idiom
	U_ARRAY_REALLOC_OR_FREE(pd->xr_locations, XrPlaneDetectorLocationEXT, pd->detections.location_count);
	if (pd->detections.location_count == 0) {
		pd->xr_locations = NULL;
	}

	// populate pd->xr_locations from pd->detections.locations, also transform plane poses into baseSpace.
	for (uint32_t i = 0; i < pd->detections.location_count; i++) {
		pd->xr_locations[i].planeId = pd->detections.locations[i].planeId;
		pd->xr_locations[i].extents.width = pd->detections.locations[i].extents.x;
		pd->xr_locations[i].extents.height = pd->detections.locations[i].extents.y;
		// 1:1 mapped
		pd->xr_locations[i].orientation =
		    (XrPlaneDetectorOrientationEXT)pd->detections.locations[i].orientation;
		pd->xr_locations[i].semanticType =
		    (XrPlaneDetectorSemanticTypeEXT)pd->detections.locations[i].semantic_type;
		pd->xr_locations[i].polygonBufferCount = pd->detections.locations[i].polygon_buffer_count;


		// The plane poses are returned in the xdev's space.
		struct xrt_space_relation T_xdev_plane = pd->detections.locations[i].relation;

		// Get the plane pose in the base space.
		struct xrt_space_relation T_base_plane;
		struct xrt_relation_chain xrc = {0};
		m_relation_chain_push_relation(&xrc, &T_xdev_plane);
		m_relation_chain_push_relation(&xrc, &T_base_xdev);
		m_relation_chain_resolve(&xrc, &T_base_plane);

		OXR_XRT_POSE_TO_XRPOSEF(T_base_plane.pose, pd->xr_locations[i].pose);

		pd->xr_locations[i].locationFlags = 0;
		if ((T_base_plane.relation_flags & XRT_SPACE_RELATION_ORIENTATION_VALID_BIT) != 0) {
			pd->xr_locations[i].locationFlags |= XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
		}
		if ((T_base_plane.relation_flags & XRT_SPACE_RELATION_POSITION_VALID_BIT) != 0) {
			pd->xr_locations[i].locationFlags |= XR_SPACE_LOCATION_POSITION_VALID_BIT;
		}
		if ((T_base_plane.relation_flags & XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT) != 0) {
			pd->xr_locations[i].locationFlags |= XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
		}
		if ((T_base_plane.relation_flags & XRT_SPACE_RELATION_POSITION_TRACKED_BIT) != 0) {
			pd->xr_locations[i].locationFlags |= XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
		}
	}


	OXR_TWO_CALL_HELPER(&log, locations->planeLocationCapacityInput, &locations->planeLocationCountOutput,
	                    locations->planeLocations, pd->detections.location_count, pd->xr_locations, XR_SUCCESS);

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrGetPlanePolygonBufferEXT(XrPlaneDetectorEXT planeDetector,
                               uint64_t planeId,
                               uint32_t polygonBufferIndex,
                               XrPlaneDetectorPolygonBufferEXT *polygonBuffer)
{
	struct oxr_logger log;
	struct oxr_plane_detector_ext *pd;
	OXR_VERIFY_PLANE_DETECTOR_AND_INIT_LOG(&log, planeDetector, pd, "xrGetPlaneDetectionsEXT");

	//! @todo can't reasonably retrieve a polygon without having retrieved plane data first.
	if (pd->state != XR_PLANE_DETECTION_STATE_DONE_EXT) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrGetPlanePolygonBufferEXT called but plane detector state is %d", pd->state);
	}

	// find the index of the plane in both pd->locations and pd->polygons_ptr arrays.
	uint32_t plane_index = UINT32_MAX;
	for (uint32_t i = 0; i < pd->detections.location_count; i++) {
		if (pd->detections.locations[i].planeId == planeId) {
			plane_index = i;
			break;
		}
	}

	if (plane_index == UINT32_MAX) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid plane id %" PRId64, planeId);
	}

	if (polygonBufferIndex + 1 > pd->detections.locations[plane_index].polygon_buffer_count) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid polygon buffer index %u (> %u)",
		                 polygonBufferIndex, pd->detections.locations[plane_index].polygon_buffer_count - 1);
	}

	uint32_t polygons_start_index = pd->detections.polygon_info_start_index[plane_index];
	uint32_t polygon_index = polygons_start_index + polygonBufferIndex;

	uint32_t vertices_start_index = pd->detections.polygon_infos[polygon_index].vertices_start_index;
	// xrt_vec2 should mapped 1:1 to XrVector2f
	XrVector2f *polygon_vertices = (XrVector2f *)&pd->detections.vertices[vertices_start_index];

	uint32_t vertex_count = pd->detections.polygon_infos[polygon_index].vertex_count;

	OXR_TWO_CALL_HELPER(&log, polygonBuffer->vertexCapacityInput, &polygonBuffer->vertexCountOutput,
	                    polygonBuffer->vertices, vertex_count, polygon_vertices, XR_SUCCESS);
}

#endif // OXR_HAVE_EXT_plane_detection

#ifdef OXR_HAVE_DXR_display_info

/*!
 * "A workspace controller currently owns display policy" — the ADR-014 authority
 * signal, evaluated so it is valid in the APP's OWN process.
 *
 * #575: the original gate read only `inst->workspace_controller_active`, which is
 * a PER-INSTANCE flag set true ONLY inside oxr_xrActivateSpatialWorkspaceDXR — i.e.
 * exclusively in the workspace controller's (shell's) own process. A separate-
 * process IPC app (a cube launched by the shell) has its own instance where that
 * flag is forever false, so the app-side mode-authority gate never fired and the
 * app's V key (xrRequestDisplayRenderingModeDXR) fell through to the legacy path,
 * pushing itself a local XrEventDataRenderingModeChangedDXR and corrupting its own
 * content under the shell. The fix: also honor the server-synced
 * `info.workspace_mode` (fetched at IPC compositor creation — the shell activates
 * the workspace BEFORE launching apps, so it is already true when the app connects),
 * which DOES cross the process boundary.
 */
static bool
oxr_workspace_owns_display_policy(const struct oxr_session *sess)
{
	if (sess->sys->inst->workspace_controller_active) {
		return true; // controller's own process (in-process / same-instance path)
	}
	const struct xrt_system_compositor *xsysc = sess->sys->xsysc;
	return xsysc != NULL && xsysc->info.is_service_mode && xsysc->info.workspace_mode;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrRequestDisplayModeDXR(XrSession session, XrDisplayModeDXR displayMode)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrRequestDisplayModeDXR");

	if (displayMode != XR_DISPLAY_MODE_2D_DXR && displayMode != XR_DISPLAY_MODE_3D_DXR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid displayMode %d", (int)displayMode);
	}

#ifdef OXR_HAVE_DXR_weave
	if (oxr_weave_window_ignore_mode_request(sess, "xrRequestDisplayModeDXR")) {
		return XR_SUCCESS;
	}
#endif

	// #542: HARDWARE-only override for the current mode. A rendering mode is
	// a complete recipe (layout, view count, scales, default hardware state);
	// xrRequestDisplayRenderingModeDXR requests one and the hardware follows.
	// THIS entry point sets the hardware state ALONE — the active mode, the
	// app's content, and the DP's processing (it weaves or flat-blits per the
	// atlas it is handed) are untouched. E.g. hardware-2D over an active 3D
	// mode keeps the weave running with the lens off: the panel shows the
	// woven atlas flat (blurry), and an app fading its parallax to zero
	// converges back to a sharp image — the MANUAL tracking-loss transition.
	bool want_3d = (displayMode == XR_DISPLAY_MODE_3D_DXR);
	// Auto-2D (util/u_mono_auto_2d.h) may be holding the panel 2D over the
	// session's recorded 3D: compare against what the panel really shows.
	const bool auto_2d_engaged = sess->mono_auto_2d.active;
	// ADR-062 D1: while the session's window is hidden the panel is 2D too; a
	// 3D request is recorded (the compositor applies it when the window is
	// seen again) and answered with a WINDOW_HIDDEN denial, never with a
	// hardware event the app could take for its request's result.
	const bool window_hidden = oxr_session_window_hidden(sess);
	bool changed = ((auto_2d_engaged || window_hidden ? false : sess->hardware_display_3d) != want_3d);

	XrResult res = oxr_session_request_display_mode(&log, sess, want_3d);
	if (res != XR_SUCCESS) {
		return res;
	}

	// An explicit choice wins over auto-2D for the rest of the session. The
	// request above is recorded under the compositor's hold, so releasing the
	// hold after it applies the app's choice in one step (no 3D blip on the
	// way to an explicit 2D). This entry point sends its own event below.
	(void)oxr_session_mono_auto_2d_explicit(&log, sess, /*push_event=*/false);

	if (window_hidden) {
		sess->window_hidden_seen = true; // the visible edge reports the 3D
		if (want_3d && sess->hardware_display_3d && sess->sys->inst->extensions.DXR_display_info) {
			sess->window_hidden_3d_owed = true;
			oxr_event_push_XrEventDataDisplayModeRequestDenied(&log, sess, XR_DISPLAY_MODE_INDEX_NONE_DXR,
			                                                   /*requestedHardware3D=*/1,
			                                                   XRT_DISPLAY_MODE_DENIAL_REASON_WINDOW_HIDDEN);
		}
		// A 2D request while hidden leaves the panel where it is: no event.
		return XR_SUCCESS;
	}

	// oxr_session_request_display_mode records the new state on success;
	// surface the flip to the app the same way a mode-driven change does.
	if (changed && sess->hardware_display_3d == want_3d) {
		oxr_event_push_XrEventDataHardwareDisplayStateChanged(&log, sess, want_3d ? XR_TRUE : XR_FALSE);
	}

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrRequestEyeTrackingModeDXR(XrSession session, XrEyeTrackingModeDXR mode)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrRequestEyeTrackingModeDXR");

	// Validate mode enum
	if (mode != XR_EYE_TRACKING_MODE_MANAGED_DXR && mode != XR_EYE_TRACKING_MODE_MANUAL_DXR) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Invalid mode %d", (int)mode);
	}

	// Check mode is supported by this system
	const struct xrt_system_compositor_info *info =
	    sess->sys->xsysc ? &sess->sys->xsysc->info : NULL;
	uint32_t supported = info ? info->supported_eye_tracking_modes : 0;
	uint32_t bit = (mode == XR_EYE_TRACKING_MODE_MANUAL_DXR) ? 2 : 1;
	if (!(supported & bit)) {
		return oxr_error(&log, XR_ERROR_FEATURE_UNSUPPORTED,
		                 "Eye tracking mode %d not supported by this system", (int)mode);
	}

	// Store the session preference unconditionally (spec: it stays latent until
	// honored — XrViewEyeTrackingStateDXR.activeMode keeps reporting it).
	sess->eye_tracking_mode = (uint32_t)mode;

	// Push the selection to the display processor, but only when this session
	// has authority to drive global vendor policy: in single-app out-of-process
	// (no workspace controller) the lone app owns it; under a workspace only the
	// active controller does. Mirrors the #518 display-mode authority gate.
	bool workspace_gated =
	    oxr_workspace_owns_display_policy(sess) && !sess->is_active_workspace_controller;
	if (!workspace_gated) {
		oxr_session_set_eye_tracking_mode(sess, (uint32_t)mode);
	}
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrRequestDisplayRenderingModeDXR(XrSession session, uint32_t modeIndex)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrRequestDisplayRenderingModeDXR");

#ifdef OXR_HAVE_DXR_weave
	if (oxr_weave_window_ignore_mode_request(sess, "xrRequestDisplayRenderingModeDXR")) {
		return XR_SUCCESS;
	}
#endif

	// An explicit mode choice: auto-2D (util/u_mono_auto_2d.h) stays out of
	// this session's way from here on, whatever the outcome below. An engaged
	// hold is released after the request is applied (end of this function);
	// on the early-return paths the next xrEndFrame releases it.
	sess->display_mode_explicit = true;

	// Workspace/IPC mode: the workspace controller drives rendering mode changes, not the app.
	// The app receives mode changes via XrEventDataRenderingModeChanged events
	// (synced from server via IPC shared memory).
	// Exception: headless sessions (bridge relay) ARE allowed to change modes —
	// the bridge acts as the mode controller on behalf of the WebXR page.
	// Exception: graphics-bound workspace controllers (the shell, after
	// xrActivateSpatialWorkspaceDXR) also retain mode authority. They have
	// `compositor != NULL` because they render chrome, so the original
	// headless-only exemption misses them (#234).
	//
	// This is THE enforcement point for the "workspace owns display mode" rule
	// (#233). DO NOT enforce by filtering xrEnumerateDisplayRenderingModesDXR
	// to count=1 — apps index local rendering-mode arrays by the reported
	// `modeIndex` (== array position since ADR-065). Filtering causes
	// `renderingModeViewCounts[active_idx]=0` reads and `XR_ERROR_POSE_INVALID`
	// at xrEndFrame across cube/gauss/others. Apps need the full enumerator
	// to interpret indices that arrive via XrEventDataRenderingModeChangedDXR.
	// #518: only gate when a workspace controller is ACTUALLY active. In
	// single-app out-of-process (no shell), no controller exists, so the lone app
	// owns its display mode — otherwise nobody could ever switch 2D<->3D in OOP.
	//
	// #961 UPDATE: a service-mode app no longer decides anything locally and is
	// no longer silently dropped. Its request is FORWARDED to the service, which
	// holds the panel lease (the controller while one is active, else the
	// focused client) and answers by event: XrEventDataRenderingModeChangedDXR /
	// XrEventDataHardwareDisplayStateChangedDXR when applied (the poll arm in
	// oxr_session.c then updates the local device index / view scales), or
	// XrEventDataDisplayModeRequestDeniedDXR with a reason. See below, after the
	// controller path.

	// Workspace controller path (#234): controllers legitimately own mode
	// authority. Route through the compositor's acked-flip hook so the
	// broadcast / per-slot ack / DP flip are properly sequenced with curtain
	// masking, instead of doing the immediate device-mode-update below
	// (which exposes the raw-atlas glitch every controller-driven mode
	// change). Both headless controllers (bridge relay, compositor==NULL)
	// and graphics-bound controllers (shell with active workspace) hit this.
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode &&
	    (sess->compositor == NULL || sess->is_active_workspace_controller) &&
	    sess->sys->xsysc->request_workspace_mode_flip != NULL) {
		if (sess->sys->xsysc->request_workspace_mode_flip(sess->sys->xsysc, modeIndex)) {
			return XR_SUCCESS;
		}
		// Fall through to legacy immediate path if the compositor declined
		// (no multi_comp — non-workspace bridge mode, etc.).
	}

	struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	if (head == NULL) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "No head device available");
	}

	// modeIndex is an ARRAY POSITION (== the served mode_index, see the
	// enumerate below and u_rendering_modes_trim, ADR-065): index the table
	// with it directly. Under the two-mode contract it is 0 (2D) or 1 (3D).
	if (modeIndex >= head->rendering_mode_count) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "modeIndex %u >= rendering_mode_count %u",
		                 modeIndex, head->rendering_mode_count);
	}

	/*
	 * #1499: a session may not move the display into a mode it could not
	 * fill. The same rule xrBeginSession applies as a floor, applied here as
	 * a denial - otherwise an app could walk straight back into the mode the
	 * floor just took it out of, and the runtime would have no honest answer
	 * for the tiles that stay at the clear colour.
	 *
	 * THE SAME TWO CARVE-OUTS AS THE FLOOR, through the same helper. This is
	 * not symmetry for its own sake:
	 *   - a PINNED device (SIM_DISPLAY_FORCE_MODE) is never floored, so it is
	 *     sitting in its pinned mode - and denying it would mean refusing a
	 *     session permission to re-request the mode it is already in. The
	 *     DEVICE is the authority there; it swallows the request and says so.
	 *   - in service mode the panel lease owns the display-global mode, so
	 *     this request has to REACH the lease holder (the forward just below).
	 *     Answering it here would decide a question that is not ours, and the
	 *     lease holder may legitimately be moving the panel for someone else.
	 * Getting this wrong is exactly what the first cut of this gate did.
	 *
	 * Gated on the session having BEGUN a view configuration, because that is
	 * what makes "how many views can it submit?" a real question, and on the
	 * session not being an ORCHESTRATOR. A workspace controller and a bridge
	 * relay drive the PANEL on behalf of their clients rather than painting
	 * into it, so a painter's constraint does not apply to them: the shell's
	 * controller session (shell_openxr.cpp) never begins a frame loop at all,
	 * and the two explicit flags cover the in-process controller and relay
	 * cases that a has-begun test alone would catch by accident.
	 *
	 * The relay case is not hypothetical and not narrow: is_bridge_relay is
	 * set for ANY session with XR_DXR_display_info + XR_MND_headless
	 * (oxr_session.c), i.e. every headless display-aware session. Such a
	 * session has no compositor and submits nothing, so its own view count
	 * measures the wrong thing entirely - the pixels belong to a separate,
	 * graphics-bound session elsewhere, which gets the S4 observation warning
	 * if the resulting mode does not suit it. The controller path above
	 * already treats `compositor == NULL` as a mode-authority holder for the
	 * same reason. CONSEQUENCE FOR TESTS: this rule can only be exercised
	 * end-to-end by a GRAPHICS-BOUND session; the headless suite pins the
	 * exemption instead.
	 *
	 * Placed AFTER the range check and BEFORE the service-mode forward, so a
	 * request the caller could not fill never leaves the process - while a
	 * request we are not entitled to judge still does.
	 *
	 * Returns XR_SUCCESS with an event, not an error: both request entry
	 * points answer at call time and report the outcome by event (v17/#961).
	 */
	if (oxr_session_mode_floor_enabled() && oxr_frame_sync_is_session_running(&sess->frame_sync) &&
	    !sess->is_active_workspace_controller && !sess->is_bridge_relay &&
	    oxr_session_may_move_display_mode(sess, head, NULL, NULL)) {
		// Same fallback as the floor: a session that somehow has no view
		// count yet is a 2-view session, NOT a session that can fill nothing
		// (passing 0 to oxr_mode_fillable_by would deny every mode).
		// Multi-screen M3: a multiview session reports one view set per
		// window segment; what fills a mode is ONE segment's share.
		const uint32_t max_submit = oxr_segment_views_per_segment_capacity(
		    sess->view_config_view_count != 0 ? sess->view_config_view_count : 2,
		    sess->view_config_type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR, head->hmd->view_count);

		if (!oxr_mode_fillable_by(&head->rendering_modes[modeIndex], max_submit)) {
			U_LOG_W(
			    "oxr: DENYING rendering mode %u ('%s', %u views) - this session's view "
			    "configuration (0x%08x) reports %u views, so it cannot fill that mode (#1499)",
			    modeIndex, head->rendering_modes[modeIndex].mode_name,
			    head->rendering_modes[modeIndex].view_count, (uint32_t)sess->view_config_type, max_submit);
			oxr_event_push_XrEventDataDisplayModeRequestDenied(
			    &log, sess, modeIndex, /*requestedHardware3D=*/-1,
			    XRT_DISPLAY_MODE_DENIAL_REASON_VIEW_CONFIG_CANNOT_FILL);
			return XR_SUCCESS;
		}
	}

	// #961: service-mode APP path — forward to the panel-lease holder and let
	// the service's events drive local state (no eager local writes, no local
	// success events: the panel may not move at all).
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode && sess->compositor != NULL &&
	    !sess->is_active_workspace_controller && !sess->is_bridge_relay) {
		oxr_session_push_rendering_mode_ipc(sess, modeIndex);
		return XR_SUCCESS;
	}

	uint32_t previousModeIndex = head->hmd->active_rendering_mode_index;

	// 1. Ask the device to change mode.
	xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, modeIndex);

	// 2. Resolve the EFFECTIVE mode. The device owns the active mode: it may PIN
	//    it and ignore the request (sim_display's SIM_DISPLAY_FORCE_MODE dev/test
	//    override). When pinned, honor the mode the device actually holds instead
	//    of the app's request; otherwise apply the requested index. That direct
	//    write is also what updates the client-local OOP proxy, whose set_property
	//    is a no-op across IPC (#553) — so it must still run on the non-pinned path.
	int32_t pinned = 0;
	if (xrt_device_get_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE_PINNED, &pinned) != XRT_SUCCESS) {
		pinned = 0; // device doesn't implement the query ⟹ not pinned
	}
	uint32_t effectiveModeIndex = modeIndex;
	if (pinned) {
		effectiveModeIndex = head->hmd->active_rendering_mode_index;
	} else {
		head->hmd->active_rendering_mode_index = modeIndex;
	}
	// This request reports its own change (step 5); the poll that reports a
	// mode the compositor moved (#2801) must not report it a second time.
	sess->last_rendering_mode_index = effectiveModeIndex;
	struct xrt_rendering_mode *mode = &head->rendering_modes[effectiveModeIndex];
	bool hardware_state_changed = (mode->hardware_display_3d != sess->hardware_display_3d);
	U_LOG_I("HW3D_DBG request mode=%u eff=%u mode_hw3d=%d sess_hw3d=%d changed=%d vk_native=%d xmcc=%d bridge=%d",
	        modeIndex, effectiveModeIndex, (int)mode->hardware_display_3d, (int)sess->hardware_display_3d,
	        (int)hardware_state_changed, (int)sess->is_vk_native_compositor,
	        (int)(sess->sys->xsysc != NULL && sess->sys->xsysc->xmcc != NULL), (int)sess->is_bridge_relay);

	// 3. Toggle hardware 3D mode if needed (to the EFFECTIVE mode's 3D state).
	if (hardware_state_changed) {
		oxr_session_request_display_mode(&log, sess, mode->hardware_display_3d);
	}

	// 3b. Push the CONTENT mode to the server (#553) so its multi_compositor can
	// clamp the atlas to the mode grid. No-op in-process / bridge-relay.
	oxr_session_push_rendering_mode_ipc(sess, effectiveModeIndex);

	// 4. Nothing to cache. The per-view scale of the mode now active is derived
	//    on demand from the mode table via xrt_device_get_active_mode_view_scale()
	//    (head->rendering_modes[active_rendering_mode_index]), which step 2 above
	//    has already pointed at the effective mode. The scalar
	//    xsysc->info.recommended_view_scale_* stays the immutable display-level
	//    baseline it was initialised to.

	// 5. Push rendering mode changed event only on an ACTUAL change. A pinned
	//    device that refused leaves effective == previous → no event, correctly
	//    telling the app its request did not take.
	if (effectiveModeIndex != previousModeIndex) {
		oxr_event_push_XrEventDataRenderingModeChanged(&log, sess, previousModeIndex, effectiveModeIndex);
	}

	// 6. Push hardware display state changed event (only when hardware state flips)
	// ADR-062 D1: not while the window is hidden — the panel stays 2D; a mode
	// that wants 3D is answered with a WINDOW_HIDDEN denial of its hardware
	// half (its content half applied above), and the visible edge reports 3D.
	if (hardware_state_changed && oxr_session_window_hidden(sess)) {
		sess->window_hidden_seen = true;
		if (mode->hardware_display_3d) {
			sess->window_hidden_3d_owed = true;
			oxr_event_push_XrEventDataDisplayModeRequestDenied(&log, sess, XR_DISPLAY_MODE_INDEX_NONE_DXR,
			                                                   /*requestedHardware3D=*/1,
			                                                   XRT_DISPLAY_MODE_DENIAL_REASON_WINDOW_HIDDEN);
		}
	} else if (hardware_state_changed) {
		oxr_event_push_XrEventDataHardwareDisplayStateChanged(
			&log, sess, mode->hardware_display_3d ? XR_TRUE : XR_FALSE);
	}

	// 7. Release an engaged auto-2D hold now that the mode's own hardware
	//    state is recorded under it: the panel goes straight to that state.
	//    Sends the 3D event when the release turns the panel back to 3D.
	(void)oxr_session_mono_auto_2d_explicit(&log, sess, /*push_event=*/true);

	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrSetWorkspaceViewRigDXR(XrSession session, const void *rig)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrSetWorkspaceViewRigDXR");

#ifdef OXR_HAVE_DXR_view_rig
	// Workspace controller only: this imposes view geometry on the workspace's
	// app clients (the "workspace owns view geometry" contract). A non-
	// controller caller has no authority here. The server also PID-gates the
	// IPC RPC, so an app cannot forge the call.
	if (!sess->is_active_workspace_controller) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrSetWorkspaceViewRigDXR: caller is not the active workspace controller");
	}
	return oxr_session_set_workspace_view_rig(&log, sess, rig);
#else
	(void)rig;
	return oxr_error(&log, XR_ERROR_FUNCTION_UNSUPPORTED, "XR_DXR_view_rig not supported");
#endif
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrEnumerateDisplayRenderingModesDXR(XrSession session,
                                        uint32_t modeCapacityInput,
                                        uint32_t *modeCountOutput,
                                        XrDisplayRenderingModeInfoDXR *modes)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrEnumerateDisplayRenderingModesDXR");

	struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
	if (head == NULL) {
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "No head device available");
	}

	// ADR-066 C1: answer from the current slots (an IPC client re-copies the
	// service's table when it moved; in-process the table is the device's).
	(void)u_device_rendering_modes_sync(head, os_monotonic_get_ns());
	uint32_t count = head->rendering_mode_count;

	OXR_VERIFY_ARG_NOT_NULL(&log, modeCountOutput);
	if (modeCapacityInput > 0) {
		OXR_VERIFY_ARG_NOT_NULL(&log, modes);
	}
	*modeCountOutput = count;

	if (modeCapacityInput == 0) {
		return XR_SUCCESS;
	}
	if (modeCapacityInput < count) {
		return oxr_error(&log, XR_ERROR_SIZE_INSUFFICIENT, "modeCapacityInput");
	}

	// `isRequestable` per session (v13): the gate in
	// oxr_xrRequestDisplayRenderingModeDXR drops non-controller sessions
	// running under workspace mode. Mirror that gate here so apps can
	// passively learn whether their request would be a no-op.
	XrBool32 session_is_requestable = XR_TRUE;
	if (sess->sys->xsysc != NULL && sess->sys->xsysc->info.is_service_mode &&
	    sess->compositor != NULL &&
	    oxr_workspace_owns_display_policy(sess) && // #518/#575: only when a workspace owns policy
	    !sess->is_active_workspace_controller) {
		session_is_requestable = XR_FALSE;
	}
	uint32_t active_idx = (head->hmd != NULL) ? head->hmd->active_rendering_mode_index : 0;

	/*
	 * ONE notion of a mode index: the ARRAY POSITION in head->rendering_modes[].
	 * xrRequestDisplayRenderingModeDXR indexes the array with the app's
	 * modeIndex, active_rendering_mode_index is a position, and the events
	 * carry positions. The runtime renumbers every table it serves so that
	 * mode_index == position (u_rendering_modes_trim, ADR-065), so reporting
	 * `i` here is the same number the vendor's mode_index carries - asserted.
	 * (Before ADR-065 this reported mode_index and compared it against the
	 * position for isActive, which only worked while the two agreed.)
	 */
	for (uint32_t i = 0; i < count; i++) {
		assert(head->rendering_modes[i].mode_index == i);
		// v14 (#441): apps opt into per-element chain processing by
		// pre-setting type on input (standard OpenXR convention). The
		// handshake matters: v13-and-earlier binaries leave type/next
		// uninitialized (the runtime always overwrote them), so the
		// chain must never be walked without it.
		bool app_chained = (modes[i].type == XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR);
		XrDisplayRenderingModeTrackingInfoDXR *tracking = NULL;
		if (app_chained) {
			tracking = OXR_GET_OUTPUT_FROM_CHAIN(&modes[i],
			                                     XR_TYPE_DISPLAY_RENDERING_MODE_TRACKING_INFO_DXR,
			                                     XrDisplayRenderingModeTrackingInfoDXR);
		}
		if (tracking != NULL) {
			tracking->hasTracking =
			    (head->rendering_modes[i].mode_flags & XRT_RENDERING_MODE_FLAG_HAS_TRACKING)
			        ? XR_TRUE
			        : XR_FALSE;
		}

		modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
		if (!app_chained) {
			modes[i].next = NULL; // v13 behavior for non-opted-in callers.
		}
		modes[i].modeIndex = i;
		snprintf(modes[i].modeName, XR_MAX_SYSTEM_NAME_SIZE, "%s",
		         head->rendering_modes[i].mode_name);
		modes[i].viewCount = head->rendering_modes[i].view_count;
		modes[i].viewScaleX = head->rendering_modes[i].view_scale_x;
		modes[i].viewScaleY = head->rendering_modes[i].view_scale_y;
		modes[i].hardwareDisplay3D = head->rendering_modes[i].hardware_display_3d ? XR_TRUE : XR_FALSE;
		modes[i].tileColumns = head->rendering_modes[i].tile_columns;
		modes[i].tileRows = head->rendering_modes[i].tile_rows;
		modes[i].viewWidthPixels = head->rendering_modes[i].view_width_pixels;
		modes[i].viewHeightPixels = head->rendering_modes[i].view_height_pixels;
		// v13 fields.
		modes[i].isActive = (i == active_idx) ? XR_TRUE : XR_FALSE;
		modes[i].isRequestable = session_is_requestable;

		// ADR-047 Amendment 10: the view size follows the window's screen.
		// While the window is on (or across) another screen, each slot
		// describes THAT screen's entry (a straddle: the per-dimension
		// maximum scale; the layout of the covered entry with the most views).
		if (sess->eff_table.valid && i < 2) {
			const struct xrt_effective_mode_slot *e = &sess->eff_table.slot[i];
			snprintf(modes[i].modeName, XR_MAX_SYSTEM_NAME_SIZE, "%s", e->mode_name);
			modes[i].viewCount = e->view_count;
			modes[i].viewScaleX = e->view_scale_x;
			modes[i].viewScaleY = e->view_scale_y;
			modes[i].hardwareDisplay3D = e->hardware_display_3d ? XR_TRUE : XR_FALSE;
			modes[i].tileColumns = e->tile_columns;
			modes[i].tileRows = e->tile_rows;
			modes[i].viewWidthPixels = e->view_width_pixels;
			modes[i].viewHeightPixels = e->view_height_pixels;
			if (tracking != NULL) {
				tracking->hasTracking =
				    (e->mode_flags & XRT_RENDERING_MODE_FLAG_HAS_TRACKING) != 0 ? XR_TRUE : XR_FALSE;
			}
		}
	}

	return XR_SUCCESS;
}

#endif // OXR_HAVE_DXR_display_info


#ifdef OXR_HAVE_DXR_wayland_surface_binding
/*
 * XR_DXR_wayland_surface_binding spec v2 — the SIZE half of the binding.
 *
 * Why a runtime call at all, when X11 needs none: a wl_surface has no intrinsic
 * size. Wayland's WSI answers `currentExtent == {UINT32_MAX, UINT32_MAX}`
 * precisely to say "the client chooses", and the buffer the runtime attaches is
 * what DEFINES the surface — so a runtime that guesses does not mis-size the
 * window, it RESIZES it. There is nothing to poll the way the XCB leg polls
 * xcb_get_geometry, and the compositor-side geometry service (#817) cannot
 * bootstrap the value either: Mutter lists a window only once it has a mapped
 * buffer, and the first buffer comes from the very swapchain whose size is in
 * question. The app is the only party that knows — it received and acked the
 * xdg_toplevel.configure. Position keeps coming from the geometry service
 * (ADR-033 unchanged: both channels report geometry, the weaver owns phase).
 *
 * Shaped after the Android sibling xrSetAndroidWindowGeometryDXR (ADR-036 D6),
 * which exists for the same underlying reason.
 */
XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrSetWaylandSurfaceGeometryDXR(XrSession session, uint32_t width, uint32_t height, uint32_t refreshMilliHertz)
{
	OXR_TRACE_MARKER();

	struct oxr_session *sess = NULL;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrSetWaylandSurfaceGeometryDXR");
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, DXR_wayland_surface_binding);

	if (width == 0 || height == 0) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "xrSetWaylandSurfaceGeometryDXR: width and height must be non-zero (%ux%u)", width,
		                 height);
	}

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	if (sess->is_vk_native_compositor && comp_vk_native_compositor_set_wayland_surface_geometry(
	                                         &sess->xcn->base, width, height, refreshMilliHertz)) {
		// De-duplicated + logged inside, so this stays silent per frame.
		return XR_SUCCESS;
	}
#endif

	return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
	                 "xrSetWaylandSurfaceGeometryDXR: this session was not created with a chained "
	                 "XrWaylandSurfaceBindingCreateInfoDXR");
}
#endif // OXR_HAVE_DXR_wayland_surface_binding
