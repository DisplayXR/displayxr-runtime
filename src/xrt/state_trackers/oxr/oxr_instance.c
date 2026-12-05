// Copyright 2018-2024, Collabora, Ltd.
// Copyright 2024-2025, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Holds instance related functions.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup oxr_main
 */

#include "oxr_bindings/b_oxr_generated_bindings.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_config_build.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_stereo_camera.h"

#include "math/m_mathinclude.h"
#include "util/u_var.h"
#include "util/u_time.h"
#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_client_failure_log.h"
#include "util/u_git_tag.h"
#include "util/u_logging.h"
#include "util/u_builders.h"
#include "util/u_sandbox.h"
#include <displayxr_mcp/mcp_server.h>
#include "oxr_mcp_tools.h"

#ifdef XRT_FEATURE_CLIENT_DEBUG_GUI
#include "util/u_debug_gui.h"
#endif

#ifdef XRT_OS_ANDROID
#include "android/android_globals.h"
#endif

#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_handle.h"
#include "oxr_extension_support.h"
#include "oxr_subaction.h"
#include "oxr_chain.h"

#include <openxr/XR_DXR_result_codes.h>

#include <sys/types.h>
#ifdef XRT_OS_UNIX
#include <unistd.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#ifdef XRT_OS_WINDOWS
#include <windows.h>
#include <timeapi.h> // timeBeginPeriod / timeEndPeriod
#endif

/*
 * Stub for the post-destroy dispatch table.
 *
 * Unity's OpenXR dispatch template reads *(void**)instance as a vtable
 * pointer and calls a function pointer from it after xrDestroyInstance.
 * Every slot in our stub table points here.  Ignoring arguments is safe
 * on ARM64 and x86_64 C calling convention (args in registers, not stack).
 */
static XrResult
oxr_tombstone_stub(void)
{
	return XR_EVENT_UNAVAILABLE;
}

typedef XrResult (*oxr_stub_fn)(void);
static oxr_stub_fn g_tombstone_dispatch[512];

static void
oxr_tombstone_dispatch_init(void)
{
	for (int i = 0; i < 512; i++) {
		g_tombstone_dispatch[i] = oxr_tombstone_stub;
	}
}

/*
 * Tombstone for the most recently destroyed oxr_instance.
 *
 * Unity's OpenXR loader caches the runtime's XrInstance handle (which is a
 * raw pointer to our oxr_instance) and continues calling xrPollEvent after
 * xrDestroyInstance.  The loader's dispatch reads from the XrInstance handle
 * BEFORE reaching our g_live_instance guard in oxr_xrPollEvent.  If the
 * memory has been freed (and unmapped by the VM for large allocations), the
 * read faults with SIGSEGV.
 *
 * By keeping the last destroyed instance allocation alive as a "tombstone",
 * the memory remains mapped and readable.  The handle's state has already
 * been set to OXR_HANDLE_STATE_DESTROYED by oxr_handle_do_destroy, so any
 * VERIFY macro will reject the stale handle gracefully.  The tombstone is
 * freed when the next instance is destroyed (or never, which is fine — it's
 * a single allocation per process lifetime).
 */
static struct oxr_instance *g_instance_tombstone = NULL;

DEBUG_GET_ONCE_BOOL_OPTION(debug_views, "OXR_DEBUG_VIEWS", false)
DEBUG_GET_ONCE_BOOL_OPTION(debug_spaces, "OXR_DEBUG_SPACES", false)
DEBUG_GET_ONCE_BOOL_OPTION(debug_bindings, "OXR_DEBUG_BINDINGS", false)
DEBUG_GET_ONCE_BOOL_OPTION(lifecycle_verbose, "OXR_LIFECYCLE_VERBOSE", false)
DEBUG_GET_ONCE_TRISTATE_OPTION(parallel_views, "OXR_PARALLEL_VIEWS")
DEBUG_GET_ONCE_BOOL_OPTION(map_stage_to_local_floor, "OXR_RECENTER_STAGE", false)


#ifdef XRT_OS_ANDROID
static bool
on_activity_lifecycle_state_changed(struct xrt_instance_android *xinst_android,
                                    enum xrt_android_lifecycle_event event,
                                    void *userdata)
{
	struct oxr_instance *inst = (struct oxr_instance *)userdata;
	inst->activity_state = event;

	// Return false to not be removed from the list of callbacks
	return false;
}

static bool
on_window_focus_changed(struct xrt_instance_android *xinst_android,
                        enum xrt_android_lifecycle_event event,
                        void *userdata)
{
	struct oxr_instance *inst = (struct oxr_instance *)userdata;
	// Kept apart from activity_state: focus is not a lifecycle state and must
	// not overwrite the pause/resume the session poll steers by.
	inst->window_focus = event == XRT_ANDROID_LIVECYCLE_EVENT_ON_WINDOW_FOCUS_GAINED ? 1 : -1;
	U_LOG_I("Activity window %s input focus", inst->window_focus > 0 ? "gained" : "lost");
	return false;
}
#endif // #ifdef XRT_OS_ANDROID

static XrResult
oxr_instance_destroy(struct oxr_logger *log, struct oxr_handle_base *hb)
{
	struct oxr_instance *inst = (struct oxr_instance *)hb;

	// Stop the MCP server before tearing down the runtime so that no
	// in-flight tool handler can read freed state.
	mcp_server_stop();

	// Does a null-ptr check.
	xrt_syscomp_destroy(&inst->system.xsysc);

	u_var_remove_root((void *)inst);

	oxr_binding_destroy_all(log, inst);

	oxr_path_destroy(log, inst);

	u_hashset_destroy(&inst->action_sets.name_store);
	u_hashset_destroy(&inst->action_sets.loc_store);
	// Every action set (and action) child was destroyed before this callback
	// ran, so nothing holds or wants the name lock any more.
	os_mutex_recursive_destroy(&inst->action_sets.mutex);

	// Free the mask here, no system destroy yet.
	for (uint32_t i = 0; i < ARRAY_SIZE(inst->system.visibility_mask); i++) {
		free(inst->system.visibility_mask[i]);
		inst->system.visibility_mask[i] = NULL;
	}

	xrt_space_overseer_destroy(&inst->system.xso);
	os_mutex_destroy(&inst->system.sync_actions_mutex);
	oxr_views_change_fini(&inst->system.views_change); // #1488
	xrt_system_devices_destroy(&inst->system.xsysd);
	xrt_system_destroy(&inst->system.xsys);

#ifdef XRT_FEATURE_CLIENT_DEBUG_GUI
	u_debug_gui_stop(&inst->debug_ui);
#endif

	xrt_instance_destroy(&inst->xinst);

	// Does null checking and sets to null.
	time_state_destroy(&inst->timekeeping);

	// Mutex goes last.
	os_mutex_destroy(&inst->sessions_mutex);
	os_mutex_destroy(&inst->event.mutex);

#ifdef XRT_OS_WINDOWS
	// Balance the timeBeginPeriod(1) raised in oxr_instance_create. (#589)
	timeEndPeriod(1);
#endif

	// Keep the allocation alive as a tombstone so that post-destroy
	// reads from the stale XrInstance handle don't fault.  Free the
	// previous tombstone first (at most one outstanding at a time).
	//
	// Zero out pointer fields that Unity's dispatch trampoline might
	// chase past the handle header.  The sub-objects they pointed to
	// have already been freed above, so these are dangling.
	inst->sessions = NULL;
	inst->system.xsysd = NULL;
	inst->system.xsys = NULL;
	inst->system.xso = NULL;
	inst->system.xsysc = NULL;
	inst->xinst = NULL;
	inst->timekeeping = NULL;
	inst->path_store = NULL;
	inst->path_array = NULL;
	inst->profiles = NULL;
	inst->event.next = NULL;
	inst->event.last = NULL;

	// Initialize the stub dispatch table (idempotent, cheap).
	oxr_tombstone_dispatch_init();

	// Replace debug magic with pointer to stub dispatch table.
	// Unity's dispatch template reads *(void**)instance as a vtable;
	// every entry returns XR_EVENT_UNAVAILABLE.
	inst->handle.debug = (uint64_t)(uintptr_t)g_tombstone_dispatch;

	free(g_instance_tombstone);
	g_instance_tombstone = inst;

	return XR_SUCCESS;
}

static void
cache_path(struct oxr_logger *log, struct oxr_instance *inst, const char *str, XrPath *out_path)
{
	oxr_path_get_or_create(log, inst, str, strlen(str), out_path);
}

static bool
starts_with(const char *with, const char *string)
{
	assert(with != NULL);

	if (string == NULL) {
		return false;
	}

	for (uint32_t i = 0; with[i] != 0; i++) {
		if (string[i] != with[i]) {
			return false;
		}
	}

	return true;
}

static void
debug_print_devices(struct oxr_logger *log, struct oxr_system *sys)
{
#define D(INDEX) (roles.INDEX < 0 ? NULL : sys->xsysd->xdevs[roles.INDEX])
#define P(XDEV) (XDEV != NULL ? XDEV->str : "<none>")

	// Static roles.
	struct xrt_device *h = GET_XDEV_BY_ROLE(sys, head);
	struct xrt_device *e = GET_XDEV_BY_ROLE(sys, eyes);
	struct xrt_device *uhl = GET_XDEV_BY_ROLE(sys, hand_tracking_unobstructed_left);
	struct xrt_device *uhr = GET_XDEV_BY_ROLE(sys, hand_tracking_unobstructed_right);
	struct xrt_device *chl = GET_XDEV_BY_ROLE(sys, hand_tracking_conforming_left);
	struct xrt_device *chr = GET_XDEV_BY_ROLE(sys, hand_tracking_conforming_right);

	// Dynamic roles, the system cache might not have been updated yet.
	struct xrt_system_roles roles = XRT_SYSTEM_ROLES_INIT;
	xrt_system_devices_get_roles(sys->xsysd, &roles);

	struct xrt_device *l = D(left);
	struct xrt_device *r = D(right);
	struct xrt_device *gp = D(gamepad);

	oxr_log(log,
	        "Selected devices"
	        "\n\tHead: '%s'"
	        "\n\tEyes: '%s'"
	        "\n\tLeft: '%s'"
	        "\n\tRight: '%s'"
	        "\n\tGamepad: '%s'"
	        "\n\tHand-Tracking Left (unobstructed): '%s'"
	        "\n\tHand-Tracking Right (unobstructed): '%s'"
	        "\n\tHand-Tracking Left (conforming): '%s'"
	        "\n\tHand-Tracking Right (conforming): '%s'",
	        P(h), P(e), P(l), P(r), P(gp), P(uhl), P(uhr), P(chl), P(chr));

#undef P
#undef D
}

static void
detect_engine(struct oxr_logger *log, struct oxr_instance *inst, const XrInstanceCreateInfo *createInfo)
{
	if (starts_with("UnrealEngine4", createInfo->applicationInfo.engineName)) {
		inst->appinfo.detected.engine.name = "UnrealEngine";
		inst->appinfo.detected.engine.major = 4;
		inst->appinfo.detected.engine.minor = (createInfo->applicationInfo.engineVersion >> 16) & 0xffff;
		inst->appinfo.detected.engine.patch = createInfo->applicationInfo.engineVersion & 0xffff;
	}

	if (starts_with("UnrealEngine5", createInfo->applicationInfo.engineName)) {
		inst->appinfo.detected.engine.name = "UnrealEngine";
		inst->appinfo.detected.engine.major = 5;
		inst->appinfo.detected.engine.minor = (createInfo->applicationInfo.engineVersion >> 16) & 0xffff;
		inst->appinfo.detected.engine.patch = createInfo->applicationInfo.engineVersion & 0xffff;
	}
}

static void
apply_quirks(struct oxr_logger *log, struct oxr_instance *inst)
{
	// Reset.
	inst->quirks.skip_end_session = false;
	inst->quirks.disable_vulkan_format_depth_stencil = false;
	inst->quirks.no_validation_error_in_create_ref_space = false;

	if (starts_with("UnrealEngine", inst->appinfo.detected.engine.name) && //
	    inst->appinfo.detected.engine.major == 4 &&                        //
	    inst->appinfo.detected.engine.minor <= 27) {
		inst->quirks.skip_end_session = true;
	}

	// Currently always true.
	inst->quirks.no_validation_error_in_create_ref_space = true;

	enum debug_tristate_option parallel_view = debug_get_tristate_option_parallel_views();

	// Only override hardcoded quirks when explicitly enabling or disabling, not on auto.
	if (parallel_view == DEBUG_TRISTATE_OFF) {
		inst->quirks.parallel_views = false;
	} else if (parallel_view == DEBUG_TRISTATE_ON) {
		inst->quirks.parallel_views = true;
	}

	inst->quirks.map_stage_to_local_floor = debug_get_bool_option_map_stage_to_local_floor();
}

XrResult
oxr_instance_create(struct oxr_logger *log,
                    const XrInstanceCreateInfo *createInfo,
                    XrVersion major_minor,
                    const struct oxr_extension_status *extensions,
                    struct oxr_instance **out_instance)
{
	struct oxr_instance *inst = NULL;
	int m_ret;
	int h_ret;
	xrt_result_t xret;
	XrResult ret;

#ifdef OXR_HAVE_DXR_app_share
	// XR_DXR_app_share spec §2: a dependent extension of XR_DXR_stereo_camera.
	if (extensions->DXR_app_share && !extensions->DXR_stereo_camera) {
		return oxr_error(log, XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED,
		                 "XR_DXR_app_share requires XR_DXR_stereo_camera to be enabled too");
	}
#endif

	OXR_ALLOCATE_HANDLE_OR_RETURN(log, inst, OXR_XR_DEBUG_INSTANCE, oxr_instance_destroy, NULL);

#ifdef XRT_OS_WINDOWS
	// Identify which DisplayXRClient.dll the loader actually mapped, and what
	// XR_RUNTIME_JSON pointed at. Resolves the "is my dev build actually loaded
	// or did the loader fall back to Program Files?" question without guesswork.
	// Uses FROM_ADDRESS so we always find *this* DLL regardless of how it was
	// loaded (LoadLibrary by full path, by name, etc.).
	{
		HMODULE h = NULL;
		wchar_t path[MAX_PATH] = {0};
		const wchar_t *env = _wgetenv(L"XR_RUNTIME_JSON");
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
		                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                   (LPCWSTR)&oxr_instance_create, &h);
		if (h) {
			GetModuleFileNameW(h, path, MAX_PATH);
		}
		U_LOG_W("DisplayXR runtime v%u.%u.%u '%s' loaded from: %ls (XR_RUNTIME_JSON=%ls)",
		        u_version_major, u_version_minor, u_version_patch, u_git_tag,
		        path[0] ? path : L"<unknown>", env ? env : L"<unset>");

		// #1229: a vulkan-1.dll sitting NEXT TO this DLL shadows the system
		// loader. The runtime /DELAYLOADs vulkan-1.dll, and delay-load
		// resolution searches this directory before C:\Windows\System32, so a
		// stray left by a pre-#105 install wins forever — every Vulkan app
		// access-violates inside the vendor ICD, the Windows event log blames
		// the GPU driver, and no driver/runtime/plug-in update ever clears it.
		// Cheap existence check: the DLL is delay-loaded, so at this point it
		// may not be mapped yet and enumerating loaded modules would miss it.
		if (path[0]) {
			// L"vulkan-1.dll" is 12 chars + NUL. memcpy rather than
			// wcsncpy/wcscat: those are C4996-deprecated under MSVC.
			static const wchar_t vk_name[] = L"vulkan-1.dll";
			const size_t vk_len = (sizeof(vk_name) / sizeof(vk_name[0])); // incl. NUL
			wchar_t stray[MAX_PATH] = {0};
			size_t n = wcslen(path);
			while (n > 0 && path[n - 1] != L'\\' && path[n - 1] != L'/') {
				n--;
			}
			if (n > 0 && n + vk_len <= MAX_PATH) {
				memcpy(stray, path, n * sizeof(wchar_t));
				memcpy(stray + n, vk_name, vk_len * sizeof(wchar_t));
				if (GetFileAttributesW(stray) != INVALID_FILE_ATTRIBUTES) {
					U_LOG_W(
					    "#1229: STRAY vulkan-1.dll found beside the runtime: %ls — it SHADOWS "
					    "the system loader in C:\\Windows\\System32 and is a known cause of "
					    "access violations inside the GPU vendor's ICD (which the event log "
					    "misattributes to the driver). DELETE IT; the runtime uses the system "
					    "loader.",
					    stray);
				}
			}
		}
	}

	// Raise the process timer resolution to 1ms for the in-process runtime's
	// lifetime. Windows' default ~15.6ms tick quantizes every Sleep()/wait in
	// the frame loop, so in-process frame pacing (and any app-side sleep in the
	// same process) overshoots by up to a full tick — fine for a smooth display
	// but enough to blow the OpenXR CTS Timed_Pipelined_Frame_Submission overhead
	// budget (avg frame time must stay < 1.5x the predicted display period). The
	// IPC server already does this (ipc_server_process.c); mirror it here so the
	// in-process path gets the same precise pacing. Balanced in oxr_instance_destroy.
	// (#589)
	timeBeginPeriod(1);
#endif

	inst->extensions = *extensions; // Sets the enabled extensions.
	inst->openxr_version.major_minor = major_minor;
	inst->lifecycle_verbose = debug_get_bool_option_lifecycle_verbose();
	inst->debug_spaces = debug_get_bool_option_debug_spaces();
	inst->debug_views = debug_get_bool_option_debug_views();
	inst->debug_bindings = debug_get_bool_option_debug_bindings();

	m_ret = os_mutex_init(&inst->event.mutex);
	if (m_ret < 0) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to init mutex");
		return ret;
	}

	m_ret = os_mutex_init(&inst->sessions_mutex);
	if (m_ret < 0) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to init sessions mutex");
		return ret;
	}

	m_ret = os_mutex_init(&inst->system.sync_actions_mutex);
	if (m_ret < 0) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to init sync action mutex");
		return ret;
	}

	// #1488: dedicated lock for the live-view-size shadow. Deliberately NOT
	// event.mutex (the event push already holds it) and NOT
	// sync_actions_mutex (trylock-probed by the GET_XDEV_BY_ROLE macros).
	// Must be initialised before oxr_system_fill_in() below seeds it.
	m_ret = oxr_views_change_init(&inst->system.views_change);
	if (m_ret < 0) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to init views change mutex");
		return ret;
	}

	m_ret = os_mutex_recursive_init(&inst->action_sets.mutex);
	if (m_ret < 0) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to init action set name mutex");
		return ret;
	}

#ifdef XRT_FEATURE_CLIENT_DEBUG_GUI
	struct u_debug_gui_create_info udgci = {
	    .window_title = "DisplayXR Debug",
	    .open = U_DEBUG_GUI_OPEN_AUTO,
	};

	u_debug_gui_create(&udgci, &inst->debug_ui);
#endif

	ret = oxr_path_init(log, inst);
	if (ret != XR_SUCCESS) {
		return ret;
	}

	h_ret = u_hashset_create(&inst->action_sets.name_store);
	if (h_ret != 0) {
		oxr_instance_destroy(log, &inst->handle);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create name_store hashset");
	}

	h_ret = u_hashset_create(&inst->action_sets.loc_store);
	if (h_ret != 0) {
		oxr_instance_destroy(log, &inst->handle);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create loc_store hashset");
	}


	// Cache certain often looked up paths.


#define CACHE_SUBACTION_PATHS(NAME, NAME_CAPS, PATH) cache_path(log, inst, PATH, &inst->path_cache.NAME);
	OXR_FOR_EACH_SUBACTION_PATH_DETAILED(CACHE_SUBACTION_PATHS)

#undef CACHE_SUBACTION_PATHS

	for (uint32_t i = 0; i < OXR_BINDINGS_PROFILE_TEMPLATE_COUNT; i++) {
		cache_path(log, inst, profile_templates[i].path, &profile_templates[i].path_cache);
	}

	// fill in our application info - @todo - replicate all createInfo
	// fields?

	struct xrt_instance_info i_info = {0};
	i_info.app_info = (struct xrt_application_info){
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
#ifdef OXR_HAVE_EXT_win32_appcontainer_compatible
	    .ext_win32_appcontainer_compatible_enabled = extensions->EXT_win32_appcontainer_compatible,
#endif
#ifdef OXR_HAVE_DXR_spatial_workspace
	    .ext_spatial_workspace_enabled = extensions->DXR_spatial_workspace,
#endif
#ifdef OXR_HAVE_DXR_weave
	    .ext_weave_enabled = extensions->DXR_weave,
#endif
	};
	// #1744: an app that binds its OWN window/surface is not a present-owner
	// even when it enables XR_DXR_weave (the Linux demos do, only for the
	// in-process xrWeaveSnapWindowRectDXR / ...GridDXR). The hybrid router in
	// xrt_instance_create reads this. Enabling the extension is the signal —
	// whether a binding struct actually reaches xrCreateSession is not known
	// yet here. Not in app_info: that struct is the IPC wire (see the field).
	i_info.window_binding_enabled = false;
#ifdef OXR_HAVE_DXR_wayland_surface_binding
	i_info.window_binding_enabled |= extensions->DXR_wayland_surface_binding;
#endif
#ifdef OXR_HAVE_DXR_xlib_window_binding
	i_info.window_binding_enabled |= extensions->DXR_xlib_window_binding;
#endif
#ifdef OXR_HAVE_DXR_win32_window_binding
	i_info.window_binding_enabled |= extensions->DXR_win32_window_binding;
#endif
#ifdef OXR_HAVE_DXR_cocoa_window_binding
	i_info.window_binding_enabled |= extensions->DXR_cocoa_window_binding;
#endif
#ifdef OXR_HAVE_DXR_android_surface_binding
	i_info.window_binding_enabled |= extensions->DXR_android_surface_binding;
#endif
	// #960: declare the IPC client class from the enabled extension set. The
	// service verifies the claim (ADR-035 D1); an unverifiable claim is demoted
	// to APP server-side, never trusted.
	i_info.app_info.declared_client_class = XRT_CLIENT_CLASS_APP;
	if (i_info.app_info.ext_spatial_workspace_enabled) {
		i_info.app_info.declared_client_class = XRT_CLIENT_CLASS_CONTROLLER;
	}
#if defined(OXR_HAVE_MND_headless) && defined(OXR_HAVE_DXR_display_info)
	else if (extensions->MND_headless && extensions->DXR_display_info) {
		i_info.app_info.declared_client_class = XRT_CLIENT_CLASS_RELAY;
	}
#endif
	else if (i_info.app_info.ext_weave_enabled) {
		i_info.app_info.declared_client_class = XRT_CLIENT_CLASS_PRESENT_OWNER;
	}
#ifdef OXR_HAVE_DXR_stereo_camera
	// ADR-043 R3: a camera-only consumer says so explicitly (a browser's
	// video-capture utility process, `displayxr-cli camera`). It outranks the
	// weave-derived PRESENT_OWNER claim: such a process never presents, so it
	// must not take a panel-owner slot. The service refuses it any session.
	if (extensions->DXR_stereo_camera) {
		const XrStereoCameraClientInfoDXR *ci = OXR_GET_INPUT_FROM_CHAIN(
		    createInfo, XR_TYPE_STEREO_CAMERA_CLIENT_INFO_DXR, XrStereoCameraClientInfoDXR);
		if (ci != NULL && (ci->flags & XR_STEREO_CAMERA_CLIENT_CONSUMER_ONLY_BIT_DXR) != 0) {
			i_info.app_info.declared_client_class = XRT_CLIENT_CLASS_CAMERA_CONSUMER;
		}
		// Spec v3: the flags travel to the service as declared (same bit
		// values as XRT_STEREO_CAMERA_CLIENT_*); it acts on
		// DECLINE_DELEGATION_BIT and ignores bits it does not know. Only the
		// public bits: the high ones are the runtime's own (below).
		if (ci != NULL) {
			i_info.app_info.stereo_camera_client_flags =
			    (uint64_t)ci->flags & XRT_STEREO_CAMERA_CLIENT_PUBLIC_MASK;
		}
	}
#endif
#ifdef OXR_HAVE_DXR_app_share
	// ADR-061 decision 3: enabling XR_DXR_app_share IS the declaration that
	// this instance wants running apps listed — an internal client flag, never
	// a public bit.
	if (extensions->DXR_app_share) {
		i_info.app_info.stereo_camera_client_flags |= XRT_STEREO_CAMERA_CLIENT_INTERNAL_APP_SHARE;
	}
#endif
	// #964 Phase A: is this process part of a workspace session? The workspace
	// controller sets DISPLAYXR_WORKSPACE_SESSION=1 for the apps it launches
	// (so does the service orchestrator's spawn), and ONLY those clients are
	// workspace clients — the controller enumerates, places and composes them.
	// An app the user started themselves keeps its own window and reaches the
	// panel through the foreground override instead of becoming a tile.
	// Unlike the class this is a scoping hint, not a privilege: the server
	// records the claim, there is nothing to verify.
	i_info.app_info.workspace_session = u_sandbox_is_workspace_session();
	snprintf(i_info.app_info.application_name, sizeof(i_info.app_info.application_name), "%s",
	         createInfo->applicationInfo.applicationName);

#ifdef XRT_OS_ANDROID
	/// @todo should not depend on this, use loader init data instead
	XrInstanceCreateInfoAndroidKHR const *create_info_android = OXR_GET_INPUT_FROM_CHAIN(
	    createInfo, XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR, XrInstanceCreateInfoAndroidKHR);
	/// @todo should be removed once we find a proper way to access JavaVM/context through
	///       xrt_instance_android interface
	android_globals_store_vm_and_activity((struct _JavaVM *)create_info_android->applicationVM,
	                                      create_info_android->applicationActivity);
	i_info.platform_info.vm = (struct _JavaVM *)create_info_android->applicationVM;
	i_info.platform_info.context = create_info_android->applicationActivity;
#endif


	/*
	 * Monado initialisation.
	 */

	/*
	 * A failure from here to the end of instance creation never reaches the
	 * service's failure ring (no session exists), and the app may have no UI:
	 * each one appends ONE line to the per-user client_failures.jsonl
	 * (u_client_failure_log.h), with the IPC client's cause when it set one.
	 * Never on a hot path: instance creation, failures only.
	 */
	u_client_failure_clear_cause();
	xret = xrt_instance_create(&i_info, &inst->xinst);
	if (xret == XRT_SUCCESS && inst->xinst != NULL) {
		// Nothing below the state tracker stores it: the service link names the app from here.
		inst->xinst->instance_info = i_info;
		// A hybrid runtime that fell back in-process: an IPC cause no longer applies.
		u_client_failure_clear_cause();
	}
	if (xret == XRT_ERROR_CLIENT_LIMIT_REACHED) {
		// #960: the service refused us at the class quota / client cap.
		u_client_failure_record("xrCreateInstance", "refused", XR_ERROR_LIMIT_REACHED,
		                        "the service refused the connection: client quota reached");
		ret = oxr_error(log, XR_ERROR_LIMIT_REACHED,
		                "The DisplayXR service refused the connection: client quota reached (class %u)",
		                i_info.app_info.declared_client_class);
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}
	if (xret == XRT_ERROR_IPC_VERSION_SKEW) {
		// browser#103: the client library and the running service are from
		// different builds (an in-place upgrade under a live client is the
		// usual cause). Distinct from the generic failure below so a caller
		// that reconnects mid-session can report "relaunch" instead of
		// retrying blind — but still recoverable, so not a permanent state.
		// The client library already logged both git tags.
		u_client_failure_record("xrCreateInstance", "tag_mismatch", XR_ERROR_RUNTIME_VERSION_SKEW_DXR,
		                        "the client library and the running service are different builds");
		ret = oxr_error(log, XR_ERROR_RUNTIME_VERSION_SKEW_DXR,
		                "The DisplayXR client library and the running service are different builds "
		                "(version skew) - relaunch the application");
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}
	if (xret != XRT_SUCCESS) {
		char why[64];
		(void)snprintf(why, sizeof(why), "instance creation failed (xrt_result %d)", (int)xret);
		u_client_failure_record("xrCreateInstance", "instance_failed", XR_ERROR_RUNTIME_FAILURE, why);
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to create instance '%i'", xret);
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}

#ifdef XRT_OS_ANDROID
	xret = xrt_instance_android_register_activity_lifecycle_callback(
	    inst->xinst->android_instance, on_activity_lifecycle_state_changed,
	    XRT_ANDROID_LIVECYCLE_EVENT_ON_RESUME | XRT_ANDROID_LIVECYCLE_EVENT_ON_PAUSE, inst);
	// overlay application might be a service instead of an activity, so do not return error if
	// failed to register activity lifecycle callback.
	if (xret != XRT_SUCCESS) {
		oxr_warn(log, "Failed to register activity lifecycle callback '%i'", xret);
	} else {
		xret = xrt_instance_android_register_activity_lifecycle_callback(
		    inst->xinst->android_instance, on_window_focus_changed,
		    XRT_ANDROID_LIVECYCLE_EVENT_ON_WINDOW_FOCUS_GAINED |
		        XRT_ANDROID_LIVECYCLE_EVENT_ON_WINDOW_FOCUS_LOST,
		    inst);
		if (xret != XRT_SUCCESS) {
			oxr_warn(log, "Failed to register window focus callback '%i'", xret);
		}
	}
#endif // XRT_OS_ANDROID

	struct oxr_system *sys = &inst->system;

	// Create the compositor if we are not headless, currently always create it.
	bool should_create_compositor = true /* !inst->extensions.MND_headless */;

	// Create the system.
	if (should_create_compositor) {
		xret = xrt_instance_create_system(inst->xinst, &sys->xsys, &sys->xsysd, &sys->xso, &sys->xsysc);
	} else {
		xret = xrt_instance_create_system(inst->xinst, &sys->xsys, &sys->xsysd, &sys->xso, NULL);
	}

	if (xret != XRT_SUCCESS) {
		char why[64];
		(void)snprintf(why, sizeof(why), "system creation failed (xrt_result %d)", (int)xret);
		u_client_failure_record("xrCreateInstance", "system_failed", XR_ERROR_INITIALIZATION_FAILED, why);
		ret = oxr_error(log, XR_ERROR_INITIALIZATION_FAILED, "Failed to create the system '%i'", xret);
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}

	ret = XR_SUCCESS;
	if (sys->xsysd == NULL) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Huh?! Field sys->xsysd was NULL?");
	} else if (should_create_compositor && sys->xsysc == NULL) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Huh?! Field sys->xsysc was NULL?");
	} else if (!should_create_compositor && sys->xsysc != NULL) {
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Huh?! Field sys->xsysc was not NULL?");
	}

	if (ret != XR_SUCCESS) {
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}

	// Did we find any HMD
	// @todo Headless with only controllers?
	struct xrt_device *dev = GET_XDEV_BY_ROLE(sys, head);
	if (dev == NULL) {
		u_client_failure_record("xrCreateInstance", "no_display", XR_ERROR_RUNTIME_FAILURE,
		                        "no display device (no display processor found)");
		ret = oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to find any HMD device");
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}
	uint32_t view_count = dev->hmd->view_count;
	ret = oxr_system_fill_in(log, inst, XRT_SYSTEM_ID, view_count, &inst->system);
	if (ret != XR_SUCCESS) {
		oxr_instance_destroy(log, &inst->handle);
		return ret;
	}

	inst->timekeeping = time_state_create(inst->xinst->startup_timestamp);

	//! @todo check if this (and other creates) failed?

	// Detect game engine.
	detect_engine(log, inst, createInfo);

	// Apply any quirks
	apply_quirks(log, inst);

	u_var_add_root((void *)inst, "XrInstance", true);

#ifdef XRT_FEATURE_CLIENT_DEBUG_GUI
	u_debug_gui_start(inst->debug_ui, inst->xinst, sys->xsysd);
#endif

	oxr_log(log,
	        "Instance created\n"
	        "\tcreateInfo->applicationInfo.applicationName: %s\n"
	        "\tcreateInfo->applicationInfo.applicationVersion: %i\n"
	        "\tcreateInfo->applicationInfo.engineName: %s\n"
	        "\tcreateInfo->applicationInfo.engineVersion: %i\n"
	        "\tcreateInfo->applicationInfo.apiVersion: %d.%d.%d\n"
	        "\tappinfo.detected.engine.name: %s\n"
	        "\tappinfo.detected.engine.version: %i.%i.%i\n"
	        "\tquirks.disable_vulkan_format_depth_stencil: %s\n"
	        "\tquirks.no_validation_error_in_create_ref_space: %s\n"
	        "\tquirks.skip_end_session: %s\n"
	        "\tquirks.parallel_views: %s\n",
	        createInfo->applicationInfo.applicationName,                             //
	        createInfo->applicationInfo.applicationVersion,                          //
	        createInfo->applicationInfo.engineName,                                  //
	        createInfo->applicationInfo.engineVersion,                               //
	        XR_VERSION_MAJOR(createInfo->applicationInfo.apiVersion),                //
	        XR_VERSION_MINOR(createInfo->applicationInfo.apiVersion),                //
	        XR_VERSION_PATCH(createInfo->applicationInfo.apiVersion),                //
	        inst->appinfo.detected.engine.name,                                      //
	        inst->appinfo.detected.engine.major,                                     //
	        inst->appinfo.detected.engine.minor,                                     //
	        inst->appinfo.detected.engine.patch,                                     //
	        inst->quirks.disable_vulkan_format_depth_stencil ? "true" : "false",     //
	        inst->quirks.no_validation_error_in_create_ref_space ? "true" : "false", //
	        inst->quirks.skip_end_session ? "true" : "false",                        //
	        inst->quirks.parallel_views ? "true" : "false"                           //
	);                                                                               //

	debug_print_devices(log, sys);


#ifdef XRT_FEATURE_RENDERDOC

#ifdef __GNUC__
// Keep the warnings about normal usage of dlsym away.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif // __GNUC_

#if defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
	void *mod = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
	if (mod) {
		pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
		XRT_MAYBE_UNUSED int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_5_0, (void **)&inst->rdoc_api);
		assert(ret == 1);
	}
#endif
#ifdef XRT_OS_ANDROID
	void *mod = dlopen("libVkLayer_GLES_RenderDoc.so", RTLD_NOW | RTLD_NOLOAD);
	if (mod) {
		pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
		int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_5_0, (void **)&inst->rdoc_api);
		assert(ret == 1);
	}
#endif
#ifdef XRT_OS_WINDOWS
	HMODULE mod = GetModuleHandleA("renderdoc.dll");
	if (mod) {
		pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)GetProcAddress(mod, "RENDERDOC_GetAPI");
		int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_5_0, (void **)&inst->rdoc_api);
		assert(ret == 1);
	}
#endif

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif // __GNUC_

#endif

	*out_instance = inst;

	// Opt-in AI introspection surface — Phase A. Gate is installer-first,
	// env-var-overrides: install the MCP Tools package (writes the
	// capability marker — REG_DWORD Enabled=1 on Windows, a one-byte
	// file under /Library/Application Support/DisplayXR/Capabilities/MCP/
	// on macOS, ~/.config/displayxr/capabilities/mcp/Enabled or
	// /etc/displayxr/capabilities/mcp/Enabled on Linux) and the MCP server
	// starts in every handle-app process.
	// DISPLAYXR_MCP=1/0 in the environment wins as an explicit override
	// (CI, dev iteration, quick disable). No marker + no env var ⇒
	// zero runtime cost. See oxr_mcp_capability_enabled().
	oxr_mcp_tools_register_all();
	if (mcp_check_env_or(oxr_mcp_capability_enabled())) {
		mcp_server_start();
	}

	return XR_SUCCESS;
}


XrResult
oxr_instance_get_properties(struct oxr_logger *log, struct oxr_instance *inst, XrInstanceProperties *instanceProperties)
{
	instanceProperties->runtimeVersion = XR_MAKE_VERSION(u_version_major, u_version_minor, u_version_patch);
	snprintf(instanceProperties->runtimeName, XR_MAX_RUNTIME_NAME_SIZE - 1, "%s '%s'", u_runtime_description,
	         u_git_tag);

	return XR_SUCCESS;
}

#ifdef XR_USE_TIMESPEC

XrResult
oxr_instance_convert_time_to_timespec(struct oxr_logger *log,
                                      struct oxr_instance *inst,
                                      XrTime time,
                                      struct timespec *timespecTime)
{
	time_state_to_timespec(inst->timekeeping, time, timespecTime);
	return XR_SUCCESS;
}

XrResult
oxr_instance_convert_timespec_to_time(struct oxr_logger *log,
                                      struct oxr_instance *inst,
                                      const struct timespec *timespecTime,
                                      XrTime *time)
{
	*time = time_state_from_timespec(inst->timekeeping, timespecTime);
	return XR_SUCCESS;
}
#endif // XR_USE_TIMESPEC

#ifdef XR_USE_PLATFORM_WIN32

XrResult
oxr_instance_convert_time_to_win32perfcounter(struct oxr_logger *log,
                                              struct oxr_instance *inst,
                                              XrTime time,
                                              LARGE_INTEGER *win32perfcounterTime)
{
	time_state_to_win32perfcounter(inst->timekeeping, time, win32perfcounterTime);
	return XR_SUCCESS;
}

XrResult
oxr_instance_convert_win32perfcounter_to_time(struct oxr_logger *log,
                                              struct oxr_instance *inst,
                                              const LARGE_INTEGER *win32perfcounterTime,
                                              XrTime *time)
{
	*time = time_state_from_win32perfcounter(inst->timekeeping, win32perfcounterTime);
	return XR_SUCCESS;
}

#endif // XR_USE_PLATFORM_WIN32
