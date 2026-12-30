// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan session using native compositors for presentation.
 *
 * On macOS, Vulkan apps can use:
 *   1. VK native compositor (preferred): App (VK) → VK native → VkSurfaceKHR (Metal) → Display
 *   2. Metal native compositor (fallback): App (VK) → comp_vk_client → Metal → CAMetalLayer
 *
 * On Windows, Vulkan apps use the VK native compositor directly:
 *   App (Vulkan) → VK native compositor → Win32 surface → Display
 *
 * @author David Fattal
 * @ingroup oxr_main
 */

#include <stdlib.h>

#include "util/comp_dp_factory.h"
#include "util/u_vk_queue_lock.h"
#include "util/u_misc.h"
#include "util/u_logging.h"
#include "util/u_debug.h"

#include "xrt/xrt_instance.h"
#include "xrt/xrt_config_have.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_gfx_vk.h"

#include "vk/vk_helpers.h"

#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_handle.h"

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XR_USE_GRAPHICS_API_VULKAN)

#include "metal/comp_metal_compositor.h"

DEBUG_GET_ONCE_BOOL_OPTION(force_timeline_semaphores_vk_native, "OXR_DEBUG_FORCE_TIMELINE_SEMAPHORES", false)

/*!
 * Convert Metal pixel format enum values to Vulkan format enum values.
 * Metal and Vulkan use different numbering; this is needed when routing
 * Vulkan apps through the Metal native compositor.
 */
static int64_t
metal_format_to_vulkan(int64_t metal_fmt)
{
	switch (metal_fmt) {
	case 70:  return 37;  // MTLPixelFormatRGBA8Unorm → VK_FORMAT_R8G8B8A8_UNORM
	case 71:  return 43;  // MTLPixelFormatRGBA8Unorm_sRGB → VK_FORMAT_R8G8B8A8_SRGB
	case 80:  return 44;  // MTLPixelFormatBGRA8Unorm → VK_FORMAT_B8G8R8A8_UNORM
	case 81:  return 50;  // MTLPixelFormatBGRA8Unorm_sRGB → VK_FORMAT_B8G8R8A8_SRGB
	case 115: return 97;  // MTLPixelFormatRGBA16Float → VK_FORMAT_R16G16B16A16_SFLOAT
	case 90:  return 64;  // MTLPixelFormatRGB10A2Unorm → VK_FORMAT_A2B10G10R10_UNORM_PACK32
	case 252: return 126; // MTLPixelFormatDepth32Float → VK_FORMAT_D32_SFLOAT
	default:  return metal_fmt; // pass through unknown formats
	}
}

XrResult
oxr_session_populate_vk_with_metal_native(struct oxr_logger *log,
                                           struct oxr_system *sys,
                                           XrGraphicsBindingVulkanKHR const *next,
                                           void *window_handle,
                                           void *shared_iosurface,
                                           bool transparent_background,
                                           struct oxr_session *sess)
{
	struct xrt_device *xdev = get_role_head(sess->sys);
	struct xrt_compositor_native *xcn = NULL;

	// Get Metal display processor factory from system compositor info
	void *dp_factory_metal = NULL;
	if (sys->xsysc != NULL) {
		dp_factory_metal = sys->xsysc->info.dp_factory_metal;
	}

	bool offscreen = (window_handle == NULL && shared_iosurface != NULL);

	// Create the Metal native compositor
	// (it will create its own MTLDevice + MTLCommandQueue internally)
	xrt_result_t xret = comp_metal_compositor_create(
	    xdev,
	    window_handle,
	    NULL,  // command_queue — compositor creates its own Metal device
	    dp_factory_metal,
	    offscreen,
	    shared_iosurface,
	    transparent_background,
	    &xcn);
	if (xret != XRT_SUCCESS) {
		return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
		                 "Failed to create Metal native compositor for Vulkan app: %d", xret);
	}

	// Set system devices for qwerty driver support
	comp_metal_compositor_set_system_devices(&xcn->base, sess->sys->xsysd);

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget: the VK-via-Metal route runs comp_metal's policy.
	comp_metal_compositor_set_rear_budget_requested(&xcn->base, sys->inst->extensions.DXR_depth_budget);
#endif

	// Set system compositor info for display dimensions
	if (sys->xsysc != NULL) {
		comp_metal_compositor_set_sys_info(&xcn->base, &sys->xsysc->info);
	}

	// Convert format list from Metal pixel format values to Vulkan format values.
	// Metal and Vulkan use different enum numbering (e.g., MTLPixelFormatRGBA8Unorm=70
	// vs VK_FORMAT_R8G8B8A8_UNORM=37), and comp_vk_client passes them to Vulkan directly.
	for (uint32_t i = 0; i < xcn->base.info.format_count; i++) {
		xcn->base.info.formats[i] = metal_format_to_vulkan(xcn->base.info.formats[i]);
	}

	// Now wrap the Metal native compositor with a Vulkan client compositor.
	// comp_vk_client will import Metal textures as VkImages via
	// VK_EXT_external_memory_metal (supported by MoltenVK).
	bool timeline_semaphore_enabled = sess->sys->vk.timeline_semaphore_enabled;
	bool external_fence_fd_enabled = sess->sys->vk.external_fence_fd_enabled;
	bool external_semaphore_fd_enabled = sess->sys->vk.external_semaphore_fd_enabled;
	bool image_format_list_enabled =
	    sys->inst->extensions.KHR_vulkan_enable || sess->sys->vk.image_format_list_enabled;
	bool debug_utils_enabled = false;
	bool renderdoc_enabled = false;

#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
	if (sys->inst->extensions.KHR_vulkan_enable && sys->inst->extensions.KHR_vulkan_enable2 &&
	    !external_fence_fd_enabled && !external_semaphore_fd_enabled) {
		external_fence_fd_enabled = true;
		external_semaphore_fd_enabled = true;
	} else if (sys->inst->extensions.KHR_vulkan_enable) {
		external_fence_fd_enabled = true;
		external_semaphore_fd_enabled = true;
	}
#endif

	if (!timeline_semaphore_enabled && debug_get_bool_option_force_timeline_semaphores_vk_native()) {
		timeline_semaphore_enabled = true;
	}

#ifdef OXR_HAVE_KHR_vulkan_enable2
	if (sys->inst->extensions.KHR_vulkan_enable2) {
		debug_utils_enabled = sess->sys->vk.debug_utils_enabled;
	}
#endif

	struct xrt_compositor_vk *xcvk = xrt_gfx_vk_provider_create(
	    xcn,
	    next->instance,
	    vkGetInstanceProcAddr,
	    next->physicalDevice,
	    next->device,
	    external_fence_fd_enabled,
	    external_semaphore_fd_enabled,
	    timeline_semaphore_enabled,
	    image_format_list_enabled,
	    debug_utils_enabled,
	    renderdoc_enabled,
	    next->queueFamilyIndex,
	    next->queueIndex);

	if (xcvk == NULL) {
		xrt_comp_native_destroy(&xcn);
		return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
		                 "Failed to create Vulkan client compositor wrapping Metal native");
	}

	sess->xcn = xcn;
	sess->compositor = &xcvk->base;
	sess->create_swapchain = oxr_swapchain_vk_create;

	/*
	 * sess->xcn IS a comp_metal compositor on this route (the comp_vk_client
	 * wrapper only lives in sess->compositor), so every per-compositor query
	 * the state tracker routes on is_metal_native_compositor — eye positions,
	 * window metrics, display-mode requests, zones, segments, set_screens,
	 * placement, snap — must take the Metal branch. Without the flag those
	 * dispatchers fell through to the in-process multi-compositor branch
	 * (xmcc != NULL on macOS) and cast this comp_metal to a multi_compositor:
	 * the SIGBUS in multi_compositor_get_predicted_eye_positions at the first
	 * xrLocateViews, intermittent because it read whatever lay at that offset.
	 * Others (capture, weave, workspace) classify a session with NO native
	 * flag as an IPC client and would have called comp_ipc_client_* on it.
	 *
	 * The flag names the COMPOSITOR, not the app's graphics API: code that
	 * needs the app API reads sess->gfx_ext (VULKAN here), and the swapchains
	 * are client_vk ones (sess->create_swapchain above).
	 */
	sess->is_metal_native_compositor = true;
	sess->is_vk_via_metal = true;

	// Same as the Metal-native path: no multi-compositor event system here.
	sess->compositor_visible = true;
	sess->compositor_focused = true;

	// Propagate native compositor's visibility/focus flags to the client wrapper.
	// oxr_session_create_impl reads these from sess->compositor->info to drive
	// the SYNCHRONIZED → VISIBLE → FOCUSED state transitions.
	xcvk->base.info.initial_visible = xcn->base.info.initial_visible;
	xcvk->base.info.initial_focused = xcn->base.info.initial_focused;

	U_LOG_W("Using Metal native compositor for Vulkan app (VK → Metal via MoltenVK)");

	return XR_SUCCESS;
}

/*
 * DXR_MACOS_VK_VIA_METAL: unset (auto) = decide from the active DP's factories;
 * 1 = always present VK apps through comp_metal; 0 = never (keep vk_native even
 * for a Metal-only DP, i.e. run unwoven — the pre-routing behaviour).
 */
DEBUG_GET_ONCE_TRISTATE_OPTION(macos_vk_via_metal, "DXR_MACOS_VK_VIA_METAL")

bool
oxr_vk_route_via_metal(struct oxr_system *sys)
{
#if defined(XRT_OS_MACOS)
	static bool logged = false;

	const void *dp_vk = NULL;
	const void *dp_metal = NULL;
	const char *metal_only = "";
	if (sys->xsysc != NULL) {
		dp_vk = sys->xsysc->info.dp_factory_vk;
		dp_metal = sys->xsysc->info.dp_factory_metal;
		metal_only = sys->xsysc->info.metal_only_plugin_id;
	}

	bool route = false;
	const char *why = NULL;
	switch (debug_get_tristate_option_macos_vk_via_metal()) {
	case DEBUG_TRISTATE_ON:
		route = true;
		why = "forced by DXR_MACOS_VK_VIA_METAL=1";
		break;
	case DEBUG_TRISTATE_OFF:
		route = false;
		why = "forced off by DXR_MACOS_VK_VIA_METAL=0";
		break;
	default:
		/*
		 * ANY registered display plug-in that can weave only with Metal —
		 * not just the active one. A plug-in that declined at start (no
		 * panel attached yet) still counts: with display hotplug (ADR-047
		 * Amendment 7) its panel can arrive mid-session and be woven in a
		 * segment, which only comp_metal does on macOS; a session started
		 * on vk_native would never light it up. A box with only VK-capable
		 * plug-ins (sim-display) keeps vk_native.
		 */
		if (metal_only[0] != '\0') {
			route = true;
			why = "a registered display plug-in weaves with Metal only";
		} else if (dp_vk == NULL && dp_metal != NULL) {
			route = true;
			why = "active display processor offers a Metal weaver but no Vulkan one";
		} else {
			route = false;
			why = dp_vk != NULL ? "every registered display plug-in offers a Vulkan weaver"
			                    : "no display processor factory for either API";
		}
		break;
	}

	// The Metal route also needs the Metal compositor itself to be usable
	// (in-process, not disabled by OXR_ENABLE_METAL_NATIVE_COMPOSITOR=0).
	if (route && !oxr_metal_native_compositor_supported(sys, NULL)) {
		route = false;
		why = "Metal native compositor unavailable (service mode or disabled)";
	}

	if (!logged) {
		logged = true;
		U_LOG_W(
		    "macOS Vulkan app route: %s (%s; active dp_factory_vk=%s dp_factory_metal=%s; Metal-only "
		    "plug-in registered: %s)",
		    route ? "Metal compositor (VK -> comp_vk_client -> comp_metal)" : "vk_native compositor", why,
		    dp_vk != NULL ? "yes" : "no", dp_metal != NULL ? "yes" : "no",
		    metal_only[0] != '\0' ? metal_only : "none");
	}
	return route;
#else
	(void)sys;
	return false;
#endif
}

#endif /* XRT_HAVE_METAL_NATIVE_COMPOSITOR && XR_USE_GRAPHICS_API_VULKAN */

/*
 *
 * Windows: VK native compositor (direct Vulkan, no multi-compositor)
 *
 */

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
#include "vk_native/comp_vk_native_compositor.h"
#endif

#ifdef XRT_OS_ANDROID
#include <android/looper.h>
#include "android/android_custom_surface.h"
#include "android/android_globals.h"
#include "android/android_glue_pump.h"
#include "os/os_time.h"
#endif

/*
 * Environment variable to enable/disable VK native compositor.
 * Default is TRUE — VK native compositor is enabled by default for in-process mode.
 * Set OXR_ENABLE_VK_NATIVE_COMPOSITOR=0 to force multi-compositor (for debugging).
 */
DEBUG_GET_ONCE_BOOL_OPTION(enable_vk_native_compositor, "OXR_ENABLE_VK_NATIVE_COMPOSITOR", true)

/*
 * Same override the client path already honours, reachable from the in-process
 * VK native path too. Only consumed by the VK-0 deposit (#1178) — an app that
 * enabled VK_KHR_timeline_semaphore without the runtime being able to observe it
 * (enable1, where the app builds its own device) can say so here.
 */
DEBUG_GET_ONCE_BOOL_OPTION(force_timeline_semaphores_vk_deposit, "OXR_DEBUG_FORCE_TIMELINE_SEMAPHORES", false)

bool
oxr_vk_native_compositor_supported(struct oxr_system *sys, void *window_handle)
{
#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
	(void)window_handle;

	bool is_service_mode = sys->xsysc != NULL && sys->xsysc->info.is_service_mode;
	bool env_enabled = debug_get_bool_option_enable_vk_native_compositor();

	U_LOG_IFL_I(U_LOGGING_INFO,
	            "VK native compositor check: XRT_HAVE_VK_NATIVE_COMPOSITOR=defined, "
	            "OXR_ENABLE_VK_NATIVE_COMPOSITOR=%s, window_handle=%p, is_service_mode=%s",
	            env_enabled ? "1 (enabled)" : "0 (disabled)", window_handle,
	            is_service_mode ? "true" : "false");

	if (is_service_mode) {
		U_LOG_IFL_I(U_LOGGING_INFO,
		            "VK native compositor DISABLED - running in service mode");
		return false;
	}

	if (!env_enabled) {
		U_LOG_IFL_I(U_LOGGING_INFO,
		            "VK native compositor DISABLED - falling back to multi-compositor");
		return false;
	}

	U_LOG_IFL_I(U_LOGGING_INFO, "VK native compositor ENABLED");
	return true;
#else
	U_LOG_IFL_I(U_LOGGING_INFO,
	            "VK native compositor check: XRT_HAVE_VK_NATIVE_COMPOSITOR=NOT defined");
	(void)sys;
	(void)window_handle;
	return false;
#endif
}

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR

/*!
 * Desktop Linux true present times: what oxr_vulkan.c enabled on the device it
 * built (vulkan_enable2). Under enable1 the app built the device and nothing
 * can be read back, so 0 — the compositor keeps the wp_presentation / X11
 * Present feed only.
 */
static uint32_t
oxr_vk_present_timing_bits(const struct oxr_system *sys)
{
	uint32_t bits = 0;
	if (sys->inst->extensions.KHR_vulkan_enable2 && sys->vk.present_timing_enabled) {
		bits |= COMP_VK_NATIVE_PRESENT_TIMING_ENABLED;
		if (sys->vk.calibrated_timestamps_enabled) {
			bits |= COMP_VK_NATIVE_PRESENT_TIMING_CALIBRATED;
		}
	}
	return bits;
}

// Forward declaration — use VK native swapchain create
extern XrResult
oxr_swapchain_vk_create(struct oxr_logger *log,
                        struct oxr_session *sess,
                        const XrSwapchainCreateInfo *createInfo,
                        struct oxr_swapchain **out_swapchain);

XrResult
oxr_session_populate_vk_native(struct oxr_logger *log,
                                struct oxr_system *sys,
                                XrGraphicsBindingVulkanKHR const *next,
                                void *window_handle,
                                bool window_is_wayland,
                                void *shared_texture_handle,
                                bool transparent_background,
                                uint64_t bound_display_id,
                                const void *texture_target_binding,
                                struct oxr_session *sess)
{
	struct xrt_device *xdev = get_role_head(sess->sys);
	struct xrt_compositor_native *xcn = NULL;

	// Get VK display processor factory and display top-left from system compositor info
	void *dp_factory_vk = NULL;
	/*
	 * #918 VK-1 (#1178): the D3D11 factory travels beside the Vulkan one on
	 * Windows. It is NOT a second weaver — the compositor asks exactly one
	 * factory per session, and which one depends on where the weave lands.
	 * Under the output-device split the target is a DXGI swapchain on a
	 * runtime-owned scanout-adapter device, so the plug-in is asked for a
	 * D3D11 weaver; with the split off this stays unread.
	 */
	void *dp_factory_d3d11 = NULL;
	int32_t display_screen_left = 0;
	int32_t display_screen_top = 0;
	if (sys->xsysc != NULL) {
		// #2218: a session bound to a display takes that monitor's plug-in (both arms).
		dp_factory_vk = comp_dp_factory_for_session(&sys->xsysc->info, bound_display_id, COMP_DP_API_VK);
		dp_factory_d3d11 = comp_dp_factory_for_session(&sys->xsysc->info, bound_display_id, COMP_DP_API_D3D11);
		display_screen_left = sys->xsysc->info.display_screen_left;
		display_screen_top = sys->xsysc->info.display_screen_top;
	}

#ifdef XRT_OS_ANDROID
	/*
	 * Vendor display processors are created below, on THIS thread, and some
	 * vendor SDKs post their async init to the calling thread's Looper — with
	 * no Looper the init tears down immediately and the DP never comes up
	 * (#510 M2). `native_app_glue`'s android_main thread and a Java UI thread
	 * both have one; a bare pthread render thread (the engine shape) does not.
	 * In-process the runtime has no hook on the app's main thread to marshal
	 * onto (that hook, android_main_thread_dispatch_init(), is installed by the
	 * SERVICE's own JNI entry point), so name the condition instead of hanging.
	 */
	if (ALooper_forThread() == NULL) {
		U_LOG_W("Android: xrCreateSession is running on a thread with NO ALooper. A vendor display "
		        "processor whose init posts to the calling thread's Looper will not come up. Call "
		        "xrCreateSession from your Activity's main thread or from native_app_glue's "
		        "android_main thread.");
	}

	/*
	 * No XR_DXR_android_surface_binding chained ⟹ the `_hosted` fallback:
	 * spawn a SurfaceView on the activity via android_custom_surface and block
	 * briefly for its ANativeWindow.
	 *
	 * Multi-window: a RESIZE of the task (an activity that declares the
	 * multi-window configChanges, so the freeform toggle is a surfaceChanged)
	 * works — the view reports its on-screen rect to native (#1367,
	 * MonadoView.nativeWindowRectChanged) so the per-window Kooima, the DP
	 * phase origin and the backdrop crop all follow the window. A RELAUNCH
	 * (a config change the app does not declare, a locale change, the
	 * lockscreen bring-up) used to kill the app: the SurfaceView went to the
	 * WindowManager directly, so its only ViewParent was the ViewRootImpl,
	 * which nulls it while tearing the window down — and a still-pending
	 * attach or draw-finished callback then dereferenced it
	 * (`NullPointerException … ViewParent.requestTransparentRegion`, #1358).
	 * MonadoView now interposes a FrameLayout between the SurfaceView and the
	 * WindowManager, so that parent outlives the window. An app that wants
	 * full control of this path still owns its own SurfaceView and chains the
	 * binding (#1037, ADR-036 D2).
	 */
	if (window_handle == NULL) {
		struct _JavaVM *vm = (struct _JavaVM *)android_globals_get_vm();
		void *activity = android_globals_get_activity();
		if (vm == NULL || activity == NULL) {
			return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
			                 "Android: VM=%p activity=%p — both must be set "
			                 "before xrCreateSession (call android_globals_store_vm_and_activity "
			                 "from JNI_OnLoad / Activity onCreate)",
			                 (void *)vm, activity);
		}
		/*
		 * #1389: retire the PREVIOUS hosted surface before making a new one.
		 *
		 * The custom surface is deliberately kept alive across
		 * xrEndSession/xrBeginSession (#507) and was never retired at all — so
		 * after an Activity relaunch the process still holds the dead
		 * Activity's `android_custom_surface`, AND `android_globals` still
		 * publishes that Activity's ANativeWindow as VALID (the #507 poll that
		 * would have cleared it stopped when the old app thread exited). The
		 * reuse branch in `android_custom_surface_wait_get_surface()` then
		 * honours that publication and hands the NEW session the DEAD window;
		 * `vkCreateAndroidSurfaceKHR` on it fails
		 * `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR` (-1000000001) and the session
		 * never comes up (2 of 11 relaunches, #1389).
		 *
		 * Dropping it here both frees the old view and — via
		 * `android_globals_clear_window()` — invalidates the stale publication,
		 * so the reuse branch cannot fire against it. The window pointer itself
		 * is kept referenced by the globals (the #1040/#1146 contract), so
		 * nothing dangles. Java-side the container is normally already gone by
		 * now (MonadoView tears it down on the host Activity's onDestroy), and
		 * `removeFromWindow` is idempotent, so this is safe either way.
		 */
		{
			struct android_custom_surface *prev =
			    (struct android_custom_surface *)android_globals_get_custom_surface();
			if (prev != NULL) {
				U_LOG_IFL_W(U_LOGGING_WARN,
				            "Android: retiring the previous hosted surface before creating a "
				            "new one (#1389)");
				android_globals_set_custom_surface(NULL);
				android_globals_clear_window();
				android_custom_surface_destroy(&prev);
			}
		}

		struct android_custom_surface *cs = android_custom_surface_async_start(
		    vm, activity, /*display_id*/ 0, "DisplayXR", /*preferred_display_mode_id*/ 0, false);
		if (cs == NULL) {
			return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
			                 "Android: android_custom_surface_async_start failed");
		}
		/*
		 * #2087 (and #1358 bug 1): do NOT sit in one 5 s wait.
		 *
		 * The view add above is POSTED to the UI thread. When this is
		 * `native_app_glue`'s android_main thread, the UI thread may be
		 * blocked inside the glue (onResume / onPause / a window callback)
		 * until android_main reads the matching command — which it cannot
		 * while it waits here. That is the "first launch after the runtime
		 * starts cold" failure: the wake-up activity pauses and resumes the
		 * app's activity, the RESUME sits unread, and the posted add never
		 * runs. So wait in short slices and service the glue's command
		 * queue between them (android_glue_pump_once() is a no-op on a
		 * thread that is not a glue thread).
		 *
		 * #2982: the activity's window going away during this wait is not
		 * final. An activity that is stopped and started again in quick
		 * succession (launched while the lock screen is being dismissed) loses
		 * its window and gets a new one a moment later, and failing on the
		 * loss left the app with no session and nothing drawn. So a lost
		 * window only suspends the wait: the surface is not taken until a new
		 * window has arrived, and the wait still ends at the same deadline. A
		 * stop or destroy of the activity (pr.teardown) fails at once, as
		 * before: the UI thread is waiting for this thread there.
		 */
		ANativeWindow *win = NULL;
		bool glue_teardown = false;
		bool window_gone = false;
		uint32_t window_losses = 0;
		uint32_t glue_cmds = 0;
		{
			const uint64_t slice_ms = 20;
			const int64_t deadline_ns = os_monotonic_get_ns() + 5000LL * 1000LL * 1000LL;
			while (win == NULL) {
				struct android_glue_pump_result pr = android_glue_pump_once();
				glue_cmds += pr.processed;
				if (pr.teardown) {
					glue_teardown = true;
					break;
				}
				// One pass can carry both: the loss, then the new window.
				if (pr.window_lost) {
					window_gone = true;
					window_losses++;
				}
				if (pr.window_init) {
					window_gone = false;
				}
				if (window_gone) {
					// No window to host the surface on: keep the queue moving
					// and wait for the new one.
					os_nanosleep((int64_t)slice_ms * 1000LL * 1000LL);
				} else {
					win = android_custom_surface_wait_get_surface(cs, slice_ms);
				}
				if (win == NULL && os_monotonic_get_ns() >= deadline_ns) {
					break;
				}
			}
		}
		if (window_losses > 0) {
			U_LOG_IFL_W(U_LOGGING_WARN,
			            "Android: the activity's window went away %u time(s) while waiting for the "
			            "hosted surface (#2982) — %s",
			            window_losses,
			            win != NULL ? "a new window arrived and the wait went on"
			                        : (window_gone ? "no new window arrived" : "a new window arrived"));
		}
		if (glue_cmds > 0) {
			U_LOG_IFL_W(U_LOGGING_WARN,
			            "Android: serviced %u app-glue command(s) while waiting for the hosted "
			            "surface (#2087)%s",
			            glue_cmds, win != NULL ? "" : " — still no surface");
		}
		if (win == NULL) {
			android_custom_surface_destroy(&cs);
			if (glue_teardown) {
				return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
				                 "Android: the activity was stopped or destroyed during xrCreateSession");
			}
			if (window_gone) {
				return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
				                 "Android: the activity's window went away during xrCreateSession and "
				                 "no new one arrived within 5 s");
			}
			return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
			                 "Android: surfaceCreated callback never fired within 5 s");
		}
		android_globals_store_window((struct _ANativeWindow *)win);
		// Keep the custom surface alive + discoverable so oxr_session_poll can pull
		// the live surface each tick and republish it on background/resume — the
		// robust path that doesn't depend on JNI surface-callback registration
		// (unreliable under the in-process runtime's multiple MonadoView
		// classloaders). Last writer wins if the session is (re)created. #507
		android_globals_set_custom_surface(cs);
		window_handle = (void *)win;
		U_LOG_IFL_I(U_LOGGING_INFO,
		            "Android: ANativeWindow %p obtained via android_custom_surface", (void *)win);
	}
#endif

#ifdef XRT_OS_ANDROID
	else {
		// App-provided Surface (XR_DXR_android_surface_binding). The window is
		// already published in android_globals by the session-create parse, and
		// the session owns the reference — nothing to acquire or leak here.
		U_LOG_IFL_I(U_LOGGING_INFO, "Android: using the APP-provided ANativeWindow %p (#1037)",
		            window_handle);
	}
#endif

	// XR_DXR_win32_window_binding v9 (ADR-060, #2721): the texture target binding.
	struct comp_texture_target_info tt_info = {0};
#ifdef OXR_HAVE_DXR_win32_window_binding
	oxr_texture_target_fill_info(sys, (const XrWin32TextureTargetBindingDXR *)texture_target_binding,
	                             bound_display_id, &tt_info);
#else
	(void)texture_target_binding;
#endif

	// Create the VK native compositor
	xrt_result_t xret = comp_vk_native_compositor_create(
	    xdev, window_handle, window_is_wayland,
	    (void *)next->instance,
	    (void *)next->physicalDevice,
	    (void *)next->device,
	    next->queueFamilyIndex,
	    next->queueIndex,
	    // #868: a queue the runtime owns exclusively, when vulkan_enable2 let us
	    // ask for one. -1 = none, and the repaint stays off (see oxr_vulkan.c).
	    sess->sys->vulkan_runtime_queue_family,
	    sess->sys->vulkan_runtime_queue_index,
	    dp_factory_vk, dp_factory_d3d11, shared_texture_handle,
	    transparent_background,
	    display_screen_left, display_screen_top,
	    // VK-0 (#1178): does the APP's device carry VK_KHR_timeline_semaphore?
	    // Only the D3D11 deposit reads this, and only under DXR_VK_DEPOSIT=1 —
	    // its GPU-side sync is a D3D fence imported as a timeline semaphore,
	    // which cannot be created on a device that never enabled the feature.
	    sess->sys->vk.timeline_semaphore_enabled || debug_get_bool_option_force_timeline_semaphores_vk_deposit(),
	    // ADR-039: was VK_KHR_win32_keyed_mutex enabled on the app's device?
	    // The deposit's same-adapter sync rung needs the submit-time
	    // keyed-mutex handshake, which is invalid without the extension.
	    sess->sys->vk.win32_keyed_mutex_enabled,
	    // #2393: vulkan_enable1 = the app created the device. Needed at create
	    // (the weave-thread ownership is decided there), not only at the
	    // set_vk_device_origin call below.
	    !sys->inst->extensions.KHR_vulkan_enable2,
	    // Desktop Linux true present times: only the enable2 path knows what
	    // the device carries (the runtime built it, oxr_vulkan.c).
	    oxr_vk_present_timing_bits(sess->sys),
	    &tt_info,
	    &xcn);
	if (xret != XRT_SUCCESS) {
		return oxr_error(log, XR_ERROR_INITIALIZATION_FAILED,
		                 "Failed to create VK native compositor: %d", xret);
	}

	// Set system devices for qwerty driver support
	comp_vk_native_compositor_set_system_devices(&xcn->base, sess->sys->xsysd);

#ifdef OXR_HAVE_DXR_depth_budget
	// XR_DXR_depth_budget: latch the extension opt-in the same way the
	// transparency flag is latched. Without it the compositor would either
	// poll the DP for every session or for none.
	comp_vk_native_compositor_set_rear_budget_requested(&xcn->base, sys->inst->extensions.DXR_depth_budget);
#endif

	// Set system compositor info (display dimensions, nominal viewer, legacy flags).
	// #2305: copied under the display-hotplug sweep's lock — the sweep may be
	// rewriting xsysc->info on its own thread right now.
	if (sess->sys->xsysc != NULL) {
		struct xrt_system_compositor_info *sys_info = U_TYPED_CALLOC(struct xrt_system_compositor_info);
		if (sys_info != NULL && oxr_system_get_info(sess->sys, sys_info)) {
			comp_vk_native_compositor_set_sys_info(&xcn->base, sys_info);
		}
		free(sys_info);
	}

	// Set the compositor directly — no client wrapper needed
	// The VK native compositor creates swapchains with real VkImages
	// that the app renders to directly (same VkDevice).
	sess->xcn = xcn;
	sess->compositor = &xcn->base;
	sess->create_swapchain = oxr_swapchain_vk_create;

	// D3D11 native compositor has is_d3d11_native_compositor flag;
	// we add is_vk_native_compositor for consistency
	sess->is_vk_native_compositor = true;

	/*
	 * #886: the #868 repaint needs a queue the runtime owns, which only exists
	 * when vulkan_enable2 let the runtime create the VkDevice. Under enable1
	 * the app owns the device and the repaint silently stays off — name the
	 * consequence once so this is discoverable rather than silent. (The
	 * enable2-but-family-saturated case logs its own line in oxr_vulkan.c.)
	 */
	const bool app_created_device = !sys->inst->extensions.KHR_vulkan_enable2;
	comp_vk_native_compositor_set_vk_device_origin(&xcn->base, app_created_device,
	                                               sys->vulkan_queue_lock_injected && !app_created_device);
	if (sess->sys->vulkan_runtime_queue_family < 0 && app_created_device) {
		bool ql_live = false;
		bool repaint_on = false;
		bool shared = comp_vk_native_compositor_get_queue_lock_state(&xcn->base, &ql_live, &repaint_on);
		if (shared) {
			// The app brought VK_LAYER_DXR_queue_lock into its own chain
			// (named it, or DXR_VK_QUEUE_LOCK=1 + the implicit manifest):
			// the repaint shares the app's queue, serialised by the layer.
			U_LOG_W(
			    "#886: this Vulkan app uses XR_KHR_vulkan_enable1 — the app created the VkDevice, so "
			    "the runtime has no queue of its own; VK_LAYER_DXR_queue_lock is live on it, so the "
			    "#868 repaint shares the app's queue (layer tier; route in the #886 line above).");
		} else {
			U_LOG_W(
			    "#886: this Vulkan app uses XR_KHR_vulkan_enable1 — the app created the VkDevice, so "
			    "the runtime has no queue of its own and weave rate cannot be decoupled from render "
			    "rate (#868 repaint disabled%s). Fix: " U_VK_QL_ENABLE1_HINT
			    ", or port the app to "
			    "XR_KHR_vulkan_enable2 (xrCreateVulkanDeviceKHR).",
			    ql_live
			        ? "; the queue-lock layer is live but DXR_VK_QUEUE_MODE / DXR_WEAVE_REPAINT excludes it"
			        : "");
		}
	}

	// Native compositor is always visible and focused
	sess->compositor_visible = true;
	sess->compositor_focused = true;

	// Track external window / shared texture mode
	sess->has_external_window =
	    (window_handle != NULL || shared_texture_handle != NULL);
	// ADR-060 (#2721): the binding is honoured by this tier on Windows.
	sess->texture_target_bound = tt_info.bound && shared_texture_handle != NULL;
	if (sess->has_external_window) {
		struct xrt_device *head = GET_XDEV_BY_ROLE(sess->sys, head);
		if (head != NULL) {
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_EXT_APP_MODE, 1);
			sess->ext_app_mode_set = true; // cleared at session destroy (#2619)
		}
	}

	U_LOG_IFL_I(U_LOGGING_INFO, "Using VK native compositor (direct Vulkan, no multi-compositor)%s",
	            shared_texture_handle ? " — shared texture mode" : "");

	return XR_SUCCESS;
}

#endif /* XRT_HAVE_VK_NATIVE_COMPOSITOR */
