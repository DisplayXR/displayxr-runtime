// Copyright 2018-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Holds Vulkan related functions.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup oxr_main
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#include "xrt/xrt_config_os.h"
#ifdef XRT_OS_LINUX_DESKTOP
#include <link.h> // dl_iterate_phdr: translation-layer host detection
#endif

#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_string_list.h"

#include "vk/vk_helpers.h"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_gfx_vk.h"

#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_two_call.h"
#ifdef XRT_OS_ANDROID

#include <sys/system_properties.h>
#endif

/*
 * A Wayland-enabled build whose Vulkan headers were included without
 * VK_USE_PLATFORM_WAYLAND_KHR would silently drop VK_KHR_wayland_surface from
 * every instance-extension list in this TU, while comp_vk_native still compiles
 * its Wayland present path — the session would then fail at xrCreateSession
 * with "vkCreateWaylandSurfaceKHR not available". The macro comes from
 * xrt_config_vulkan.h (set from XRT_HAVE_WAYLAND in the top-level CMakeLists);
 * refuse to build rather than ship that skew.
 */
#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND) && !defined(VK_KHR_wayland_surface)
#error "XRT_HAVE_WAYLAND without VK_KHR_wayland_surface: see xrt_config_vulkan.h"
#endif


/*
 *
 * Helpers
 *
 */

#define GET_PROC(name) PFN_##name name = (PFN_##name)getProc(vkInstance, #name)

#define UUID_STR_SIZE (XRT_UUID_SIZE * 3 + 1)

static void
snprint_uuid(char *str, size_t size, const xrt_uuid_t *uuid)
{
	for (size_t i = 0, offset = 0; i < ARRAY_SIZE(uuid->data) && offset < size; i++, offset += 3) {
		snprintf(str + offset, size - offset, "%02x ", uuid->data[i]);
	}
}

static void
snprint_luid(char *str, size_t size, xrt_luid_t *luid)
{
	for (size_t i = 0, offset = 0; i < ARRAY_SIZE(luid->data) && offset < size; i++, offset += 3) {
		snprintf(str + offset, size - offset, "%02x ", luid->data[i]);
	}
}


/*
 *
 * Misc functions (to be organized).
 *
 */

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * `DXR_VK_ENABLE1_NO_LINUX_WSI`: `auto` (default) drops the Linux window-system
 * surface extensions from the enable1 instance answer only inside a Windows-API
 * translation-layer host process (see oxr_vk_host_is_translation_layer());
 * `1` always drops them, `0` never does.
 */
DEBUG_GET_ONCE_TRISTATE_OPTION(vk_enable1_no_linux_wsi, "DXR_VK_ENABLE1_NO_LINUX_WSI")

static int
oxr_vk_find_unix_ntdll(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	(void)data;
	const char *name = info->dlpi_name;
	if (name == NULL) {
		return 0;
	}
	// The translation layer's Unix-side core is "<...>/<arch>-unix/ntdll.so".
	const char *suffix = "-unix/ntdll.so";
	size_t n = strlen(name);
	size_t s = strlen(suffix);
	return (n >= s && strcmp(name + n - s, suffix) == 0) ? 1 : 0;
}

/*!
 * True when this runtime is loaded into the Unix side of a Windows-API
 * translation layer: a Windows app reaching the Linux runtime through a
 * bridged OpenXR loader. That host builds the app's VkInstance through its own
 * Vulkan thunks, which know the Windows surface names and the host's
 * VK_KHR_xlib_surface but not VK_KHR_xcb_surface / VK_KHR_wayland_surface.
 */
static bool
oxr_vk_host_is_translation_layer(void)
{
	static int cached = -1;
	if (cached < 0) {
		cached = dl_iterate_phdr(oxr_vk_find_unix_ntdll, NULL) != 0 ? 1 : 0;
	}
	return cached == 1;
}

static bool
oxr_vk_enable1_drop_linux_wsi(void)
{
	switch (debug_get_tristate_option_vk_enable1_no_linux_wsi()) {
	case DEBUG_TRISTATE_ON: return true;
	case DEBUG_TRISTATE_OFF: return false;
	case DEBUG_TRISTATE_AUTO:
	default: return oxr_vk_host_is_translation_layer();
	}
}

/*!
 * Copy @p in to @p out without the Linux window-system surface extension names.
 * VK_KHR_surface stays: every host knows it.
 */
static void
oxr_vk_strip_linux_wsi(const char *in, char *out, size_t out_size)
{
	static const char *const drop[] = {"VK_KHR_xcb_surface", "VK_KHR_wayland_surface"};
	size_t o = 0;
	out[0] = '\0';
	const char *p = in;
	while (*p != '\0') {
		while (*p == ' ') {
			p++;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ') {
			p++;
		}
		size_t len = (size_t)(p - start);
		if (len == 0) {
			break;
		}
		bool skip = false;
		for (size_t i = 0; i < ARRAY_SIZE(drop); i++) {
			if (strlen(drop[i]) == len && strncmp(drop[i], start, len) == 0) {
				skip = true;
			}
		}
		if (skip || o + len + 2 > out_size) {
			continue;
		}
		if (o > 0) {
			out[o++] = ' ';
		}
		memcpy(out + o, start, len);
		o += len;
		out[o] = '\0';
	}
}
#endif

XrResult
oxr_vk_get_instance_exts(struct oxr_logger *log,
                         struct oxr_system *sys,
                         uint32_t namesCapacityInput,
                         uint32_t *namesCountOutput,
                         char *namesString)
{
	const char *exts = xrt_gfx_vk_instance_extensions;

#ifdef XRT_OS_LINUX_DESKTOP
	/*
	 * An enable1 app must enable this string verbatim. Inside a Windows-API
	 * translation layer the app's VkInstance is created by the layer's own
	 * Vulkan thunks, which cannot enable the Linux surface extensions, so
	 * vkCreateInstance fails with VK_ERROR_EXTENSION_NOT_PRESENT and the app
	 * sees XR_ERROR_RUNTIME_UNAVAILABLE. The hosted window still presents: the
	 * native target falls back to an Xlib surface over the same X11 window
	 * when the instance has no VK_KHR_xcb_surface (#2322).
	 */
	char filtered[512];
	if (oxr_vk_enable1_drop_linux_wsi()) {
		oxr_vk_strip_linux_wsi(exts, filtered, sizeof(filtered));
		static bool logged = false;
		if (!logged) {
			logged = true;
			oxr_warn(log,
			         "enable1 instance extensions without the Linux surface names "
			         "(translation-layer host or DXR_VK_ENABLE1_NO_LINUX_WSI=1): %s",
			         filtered);
		}
		exts = filtered;
	}
#endif

	size_t length = strlen(exts) + 1;

	OXR_TWO_CALL_HELPER(log, namesCapacityInput, namesCountOutput, namesString, length, exts, XR_SUCCESS);
}

/*!
 * #1539/#1576: the enable1 answer, filtered against the suggested physical
 * device. Defined below with the extension lists; writes into @p buf and
 * returns it, or returns the static string when no filtering applies. @p buf
 * must hold at least `strlen(xrt_gfx_vk_device_extensions) + 1`.
 */
static const char *
oxr_vk_device_exts_for_system(struct oxr_logger *log, struct oxr_system *sys, char *buf, size_t buf_size);

XrResult
oxr_vk_get_device_exts(struct oxr_logger *log,
                       struct oxr_system *sys,
                       uint32_t namesCapacityInput,
                       uint32_t *namesCountOutput,
                       char *namesString)
{
	/*
	 * #1539/#1576: `xrt_gfx_vk_device_extensions` (comp_vk_glue.c) is a
	 * compile-time string the app must enable VERBATIM, so it cannot itself
	 * express "optional-if-present" the way the enable2 list can. Filter it
	 * here instead — on a real GPU driver every name survives and the answer is
	 * byte-identical to before; on a software ICD this platform's optional
	 * external extensions drop out and vkCreateDevice stops failing.
	 */
	char filtered[1024];
	const char *exts = oxr_vk_device_exts_for_system(log, sys, filtered, ARRAY_SIZE(filtered));

	size_t length = strlen(exts) + 1;

	OXR_TWO_CALL_HELPER(log, namesCapacityInput, namesCountOutput, namesString, length, exts, XR_SUCCESS);
}

XrResult
oxr_vk_get_requirements(struct oxr_logger *log,
                        struct oxr_system *sys,
                        XrGraphicsRequirementsVulkanKHR *graphicsRequirements)
{
	struct xrt_api_requirements ver;

	xrt_gfx_vk_get_versions(&ver);
	graphicsRequirements->minApiVersionSupported = XR_MAKE_VERSION(ver.min_major, ver.min_minor, ver.min_patch);
	graphicsRequirements->maxApiVersionSupported = XR_MAKE_VERSION(ver.max_major, ver.max_minor, ver.max_patch);

	sys->gotten_requirements = true;

	return XR_SUCCESS;
}

DEBUG_GET_ONCE_LOG_OPTION(compositor_log, "XRT_COMPOSITOR_LOG", U_LOGGING_WARN)

//! @todo extension lists are duplicated as long strings in comp_vk_glue.c
static const char *required_vk_instance_extensions[] = {
    VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,      //
    VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,     //
    VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,  //
    VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, //
#if defined(VK_KHR_win32_surface) && defined(XRT_OS_WINDOWS)
    // VK native compositor on Windows needs VkSurfaceKHR via VK_KHR_win32_surface
    VK_KHR_SURFACE_EXTENSION_NAME,       //
    VK_KHR_WIN32_SURFACE_EXTENSION_NAME, //
#elif defined(VK_EXT_metal_surface) && defined(XRT_OS_MACOS)
    // VK native compositor on macOS needs VkSurfaceKHR via VK_EXT_metal_surface
    VK_KHR_SURFACE_EXTENSION_NAME,        //
    VK_EXT_METAL_SURFACE_EXTENSION_NAME,  //
#elif defined(VK_KHR_android_surface) && defined(XRT_OS_ANDROID)
    // VK native compositor on Android needs VkSurfaceKHR via VK_KHR_android_surface
    // (ANativeWindow -> VkSurfaceKHR in comp_vk_native_target). Without this the
    // instance-level vkCreateAndroidSurfaceKHR PFN is never loaded and the
    // compositor fails target creation at xrCreateSession.
    VK_KHR_SURFACE_EXTENSION_NAME,         //
    VK_KHR_ANDROID_SURFACE_EXTENSION_NAME, //
#elif defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID)
    // VK native compositor on desktop Linux needs VkSurfaceKHR plus whichever
    // window-system surface extension the app's binding will end up using
    // (xcb_connection_t + xcb_window_t, or wl_display* + wl_surface* ->
    // VkSurfaceKHR in comp_vk_native_target). Without them the instance-level
    // vkCreateXcbSurfaceKHR / vkCreateWaylandSurfaceKHR PFN is never loaded and
    // the compositor fails target creation at xrCreateSession.
    //
    // ADDITIVE, not either/or: this list is baked into the VkInstance that
    // xrCreateVulkanInstanceKHR builds, which runs long before xrCreateSession
    // — so the runtime does not yet know whether the app will chain
    // XR_DXR_xlib_window_binding or XR_DXR_wayland_surface_binding. Both
    // compiled-in platforms must therefore be enabled whenever available; an
    // unused surface extension costs nothing on any Linux ICD, whereas a
    // missing one is unrecoverable by the time the binding is known.
    //
    // VK_KHR_wayland_surface is in optional_vk_instance_extensions below, not
    // here: requested whenever the loader advertises it, but a loader/ICD
    // without Wayland WSI must not fail instance creation for an X11 session.
    VK_KHR_SURFACE_EXTENSION_NAME, //
#ifdef VK_KHR_xcb_surface
    VK_KHR_XCB_SURFACE_EXTENSION_NAME, //
#endif
#endif
};

/*
 * Linux present timing (VK_EXT_present_timing + VK_KHR_present_id2): the VK
 * native compositor reads each present's IMAGE_FIRST_PIXEL_OUT time from the
 * driver (comp_vk_native_target.cpp) and turns it into the #206 forward
 * horizon. It needs the surface query (VK_KHR_get_surface_capabilities2) on
 * the instance and, where the driver reports times in a swapchain-local
 * domain, VK_KHR_calibrated_timestamps on the device. Compiled only against
 * Vulkan headers that carry all four (not Ubuntu 22.04's).
 */
#if defined(XRT_OS_LINUX_DESKTOP) && defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2) &&                  \
    defined(VK_KHR_calibrated_timestamps) && defined(VK_KHR_get_surface_capabilities2)
#define OXR_VK_HAVE_PRESENT_TIMING 1
#endif

static const char *optional_vk_instance_extensions[] = {
#if defined(VK_EXT_debug_utils)
    VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
#endif
#if defined(XRT_OS_LINUX_DESKTOP) && defined(VK_KHR_wayland_surface)
    // Wayland present path (XR_DXR_wayland_surface_binding): see the desktop
    // Linux arm of required_vk_instance_extensions above for why it is always
    // requested. Availability-checked, so an ICD without Wayland WSI degrades to
    // a clear error at xrCreateSession for a Wayland binding only.
    VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
    // Present timing: the per-surface support query (VkPresentTimingSurfaceCapabilitiesEXT).
    VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
#endif
};

// The device extensions do vary by platform, but in a very regular way.
// This should match the list in comp_compositor, except it shouldn't include
// VK_KHR_SWAPCHAIN_EXTENSION_NAME
static const char *required_vk_device_extensions[] = {
    VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,      //
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,           //
    VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, //
#if !defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
    // Windows: optional-if-present, with the Win32 trio — see
    // optional_filtered_device_extensions[] below.
    VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,     //
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, //
#endif

// Platform version of "external_memory"
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
#if (defined(VK_KHR_xcb_surface) || defined(VK_KHR_wayland_surface)) && defined(XRT_OS_LINUX) &&                       \
    !defined(XRT_OS_ANDROID)
    // VK native compositor on desktop Linux presents on the app's VkDevice via a
    // swapchain over the XCB *or* Wayland surface (comp_vk_native_target) — the
    // gate has to name both, or an XRT_HAVE_XCB=OFF / XRT_HAVE_WAYLAND=ON build
    // enables a surface it can never present on.
    VK_KHR_SWAPCHAIN_EXTENSION_NAME,
#endif

#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_AHARDWAREBUFFER)
    VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
    VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
    VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    VK_KHR_SWAPCHAIN_EXTENSION_NAME, // VK native compositor presents to the ANativeWindow surface via a swapchain

#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_METAL)
    VK_EXT_EXTERNAL_MEMORY_METAL_EXTENSION_NAME,
    VK_EXT_METAL_OBJECTS_EXTENSION_NAME,
    VK_KHR_SWAPCHAIN_EXTENSION_NAME, // VK native compositor needs swapchain for presentation

#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
    // VK_KHR_external_memory_win32 is OPTIONAL — see optional_device_extensions[] (#1539).
    // VK native compositor on Windows needs swapchain for direct presentation
    VK_KHR_SWAPCHAIN_EXTENSION_NAME,
#else
#error "Need port!"
#endif

// Platform version of "external_fence" and "external_semaphore"
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD) // Optional

#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE) // Optional too, since #1539

#else
#error "Need port!"
#endif
};

/*!
 * The external-object device extensions that are OPTIONAL-if-present, kept as
 * their own list so the enable1 string can be filtered against the physical
 * device (`oxr_vk_device_exts_for_system()`) and so the kill switches below can
 * put them back in the REQUIRED set verbatim.
 *
 * **Windows (#1539)** — the Win32 trio was required of every Windows Vulkan
 * app, but only the IPC client compositor genuinely needs it (cross-process
 * image + sync import); the in-process `_handle`/`_hosted` compositors run on
 * the app's own VkDevice with no cross-device sharing at all, and the three
 * sub-paths that do import (texture-class shared texture, the DComp
 * transparent bridge, the DXR_VK_DEPOSIT path) are optional and gated.
 *
 * **Desktop Linux (#1576)** — the same shape, one platform over. `dma_buf` +
 * `drm_format_modifier` (#757) are consumed only by the display processor's
 * PipeWire desktop-background import, which `vk_bundle_init.c` already gates on
 * a physical-device query; `semaphore_fd` + `fence_fd` are reached only from
 * the IPC client and from the service's own device. The in-process XCB/Wayland
 * `vk_native` path asks for none of the four — `comp_vk_native_compositor.c`
 * passes `external_{fence,semaphore}_fd_enabled = false` outright. All four
 * are ALREADY in `optional_device_extensions[]` below, so enable2 has always
 * treated them as optional; this list is what finally makes enable1 agree.
 *
 * Requiring any of them blocked every software ICD — lavapipe fails
 * vkCreateDevice outright, which is what killed the CTS `vulkan` arms on both
 * lanes (#1523, #1525, #1527).
 *
 * NOT listed here: `VK_KHR_external_memory_fd`. It stays REQUIRED on the FD
 * platforms — it is how the IPC client imports the service's swapchain images,
 * it has no Linux equivalent of the Win32 fallback story, and lavapipe reports
 * it anyway (proven by the `vulkan2` arm passing on the same ICD).
 */
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
#define OXR_HAVE_OPTIONAL_FILTERED_LIST
static const char *optional_filtered_device_extensions[] = {
    VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,    //
    VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME, //
    VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME,     //
    /*
     * The base sync pair, optional on Windows for the same reason as the trio:
     * only the IPC client imports semaphores/fences, and it already fails with
     * a named error without the Win32 variants. Both are core since Vulkan 1.1,
     * and the Qualcomm Adreno X driver (Windows on ARM, Vulkan 1.4) does not
     * list either name — requiring them failed vkCreateDevice with
     * VK_ERROR_EXTENSION_NOT_PRESENT for every Vulkan app on Snapdragon.
     */
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, //
    VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,     //
};

/*!
 * Kill switch for #1539. `DXR_VK_REQUIRE_WIN32_EXTERNAL=1` restores the old
 * behaviour — the trio goes back into the required device-extension set for
 * `xrCreateVulkanDeviceKHR` and back into the verbatim string returned by
 * `xrGetVulkanDeviceExtensionsKHR`. This lever exists because the change
 * touches device creation for *every* Windows Vulkan app.
 */
DEBUG_GET_ONCE_BOOL_OPTION(vk_require_optional_filtered, "DXR_VK_REQUIRE_WIN32_EXTERNAL", false)
#define OXR_OPTIONAL_FILTERED_ENV "DXR_VK_REQUIRE_WIN32_EXTERNAL"
#define OXR_OPTIONAL_FILTERED_WHAT "external semaphore/fence + Win32 external memory/semaphore/fence"
/*!
 * On Windows #1539 moved the trio OUT of `required_vk_device_extensions[]`, so
 * the kill switch has to put it back there for `xrCreateVulkanDeviceKHR` too.
 * Not so on Linux — see the note on the sibling below.
 */
#define OXR_OPTIONAL_FILTERED_WAS_REQUIRED

#elif defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
#define OXR_HAVE_OPTIONAL_FILTERED_LIST
static const char *optional_filtered_device_extensions[] = {
#if defined(VK_EXT_external_memory_dma_buf)
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,   //
#endif
#if defined(VK_EXT_image_drm_format_modifier)
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, //
#endif
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,     //
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,         //
};

/*!
 * Kill switch for #1576, the desktop-Linux sibling of the Win32 one above.
 * `DXR_VK_REQUIRE_LINUX_EXTERNAL=1` puts the four names back into the verbatim
 * `xrGetVulkanDeviceExtensionsKHR` answer.
 *
 * Deliberately a SEPARATE variable rather than a rename of
 * `DXR_VK_REQUIRE_WIN32_EXTERNAL`: that one shipped in v2.17.x and is recorded
 * in the env-var census, and the two platform arms must be revertible
 * independently — a Windows regression must not force Linux back too.
 */
DEBUG_GET_ONCE_BOOL_OPTION(vk_require_optional_filtered, "DXR_VK_REQUIRE_LINUX_EXTERNAL", false)
#define OXR_OPTIONAL_FILTERED_ENV "DXR_VK_REQUIRE_LINUX_EXTERNAL"
#define OXR_OPTIONAL_FILTERED_WHAT "desktop-Linux dma-buf / DRM-modifier / fd-sync"
/*
 * Deliberately NOT defining OXR_OPTIONAL_FILTERED_WAS_REQUIRED here. Unlike the
 * Win32 trio, these four were ALREADY optional for xrCreateVulkanDeviceKHR
 * before #1576 — they are in optional_device_extensions[] and always have been.
 * #1576 changed only the enable1 string, so the kill switch must restore only
 * the enable1 string. Forcing them into the enable2 required set would be a new
 * behaviour, not a rollback, and would break enable2 on the very software ICDs
 * this lever exists to debug.
 */
#endif

static const char *optional_device_extensions[] = {
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,

#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
    /*
     * #1539: optional-if-present, mirroring the FD arm above. The import/export
     * call sites ask `vk_has_external_{memory,semaphore,fence}_win32()` before
     * they touch the entry points, and the IPC client compositor — the one path
     * that cannot work without them — fails session creation with a named
     * error instead of crashing.
     */
    VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME,
    // Base pair: core since 1.1, unlisted by Adreno X (see the filtered list).
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,

#else
#error "Need port!"
#endif

#ifdef VK_KHR_image_format_list
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
#endif
#ifdef VK_KHR_timeline_semaphore
    VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
#else
    NULL, // avoid zero sized array with UB
#endif

#if defined(VK_KHR_present_id) && defined(VK_KHR_present_wait)
    // Late-weave presentation pacing (default-on): the VK native compositor
    // vsync-locks the weave by waiting on the previous present hitting glass
    // (vkWaitForPresentKHR). The features are chained below when supported —
    // enable2 apps get this with zero app-side code (enable1 apps must chain
    // the features themselves; INV-5.9).
    VK_KHR_PRESENT_ID_EXTENSION_NAME,
    VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
#endif

#if defined(VK_GOOGLE_display_timing)
    // The Android arm of the same lever. Adreno exposes NO present_wait /
    // present_id (measured on the NP02J: 113 device extensions, present_wait=0,
    // display_timing=1), so the pair above never resolves there and late weave
    // — the single largest motion-to-photon win we have — stays dormant on the
    // one platform that cannot fall back to a DXGI path.
    //
    // This extension is the Android equivalent SOURCE, but NOT an equivalent
    // mechanism: vkWaitForPresentKHR BLOCKS until a present reaches glass,
    // whereas display timing is retrospective — vkGetPastPresentationTimingGOOGLE
    // reports when past presents landed and vkGetRefreshCycleDurationGOOGLE gives
    // a measured refresh period. The consumer therefore cannot wait on it; it
    // builds a vblank grid and schedules against it, the same shape
    // comp_weave_latency_win.h already derives from DXGI frame statistics.
    //
    // Listing it here only makes it AVAILABLE to that consumer: this is the
    // optional list, filtered against what the driver actually reports, so a
    // device without it is unaffected. Enabling without a consumer is inert.
    VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME,
#endif

#ifdef OXR_VK_HAVE_PRESENT_TIMING
    // Desktop Linux: true present times (#206 forward horizon). The VK native
    // compositor asks each present for IMAGE_FIRST_PIXEL_OUT and reads it back
    // with vkGetPastPresentationTimingEXT; the features are chained below when
    // supported. Calibrated timestamps convert a swapchain-local time domain to
    // CLOCK_MONOTONIC. Without them the wp_presentation / X11 Present feed
    // stays the only source, exactly as before.
    VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
    VK_EXT_PRESENT_TIMING_EXTENSION_NAME,
    VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
#endif

#if defined(VK_KHR_win32_keyed_mutex) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
    // ADR-039 same-adapter deposit sync: on drivers that cannot import a
    // D3D12_FENCE timeline semaphore (Intel iGPU), the VK side of the
    // keyed-mutex handshake rides the atlas submit
    // (VkWin32KeyedMutexAcquireReleaseInfoKHR) — which requires this
    // extension enabled on the APP's device.
    VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME,
#endif

#if defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID) && defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
    // Desktop-background capture (runtime#757): dma-buf import on the app's
    // VkDevice so the display processor can consume PipeWire screencast
    // buffers. Optional here (checked against the physical device); the
    // enable1 string in comp_vk_glue.c lists them unconditionally.
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
#endif
};

static bool
vk_check_extension(VkExtensionProperties *props, uint32_t prop_count, const char *ext)
{
	for (uint32_t i = 0; i < prop_count; i++) {
		if (strcmp(props[i].extensionName, ext) == 0) {
			return true;
		}
	}

	return false;
}

static const char *
oxr_vk_device_exts_for_system(struct oxr_logger *log, struct oxr_system *sys, char *buf, size_t buf_size)
{
#ifdef OXR_HAVE_OPTIONAL_FILTERED_LIST
	if (buf == NULL || buf_size < strlen(xrt_gfx_vk_device_extensions) + 1) {
		return xrt_gfx_vk_device_extensions;
	}

	// Kill switch: hand back exactly what we always handed back.
	if (debug_get_bool_option_vk_require_optional_filtered()) {
		return xrt_gfx_vk_device_extensions;
	}

	VkPhysicalDevice phys = sys->suggested_vulkan_physical_device;
	VkInstance vk_instance = sys->suggested_vulkan_instance;
	PFN_vkGetInstanceProcAddr get_proc = sys->suggested_vulkan_get_proc;
	if (phys == VK_NULL_HANDLE || vk_instance == VK_NULL_HANDLE || get_proc == NULL) {
		/*
		 * Asked before xrGetVulkanGraphicsDevice[2]KHR, so there is no
		 * physical device to filter against. Answer as before: a conforming
		 * app on real hardware is unaffected, a software ICD will still fail
		 * vkCreateDevice.
		 */
		oxr_warn(log,
		         "xrGetVulkanDeviceExtensionsKHR called before xrGetVulkanGraphicsDeviceKHR - cannot filter "
		         "the optional " OXR_OPTIONAL_FILTERED_WHAT " extensions (#1539/#1576)");
		return xrt_gfx_vk_device_extensions;
	}

	PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties =
	    (PFN_vkEnumerateDeviceExtensionProperties)get_proc(vk_instance, "vkEnumerateDeviceExtensionProperties");
	if (EnumerateDeviceExtensionProperties == NULL) {
		return xrt_gfx_vk_device_extensions;
	}

	uint32_t prop_count = 0;
	if (EnumerateDeviceExtensionProperties(phys, NULL, &prop_count, NULL) != VK_SUCCESS || prop_count == 0) {
		return xrt_gfx_vk_device_extensions;
	}

	VkExtensionProperties *props = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, prop_count);
	if (props == NULL) {
		return xrt_gfx_vk_device_extensions;
	}
	if (EnumerateDeviceExtensionProperties(phys, NULL, &prop_count, props) != VK_SUCCESS) {
		free(props);
		return xrt_gfx_vk_device_extensions;
	}

	// Rebuild the space-separated list, dropping any name in
	// optional_filtered_device_extensions[] the device does not report.
	size_t out = 0;
	bool dropped = false;
	const char *p = xrt_gfx_vk_device_extensions;
	while (*p != '\0') {
		while (*p == ' ') {
			p++;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ') {
			p++;
		}
		size_t len = (size_t)(p - start);
		if (len == 0) {
			continue;
		}

		bool keep = true;
		for (uint32_t i = 0; i < ARRAY_SIZE(optional_filtered_device_extensions); i++) {
			const char *name = optional_filtered_device_extensions[i];
			if (strlen(name) == len && strncmp(start, name, len) == 0) {
				keep = vk_check_extension(props, prop_count, name);
				break;
			}
		}
		if (!keep) {
			dropped = true;
			continue;
		}

		if (out != 0) {
			buf[out++] = ' ';
		}
		memcpy(buf + out, start, len);
		out += len;
	}
	buf[out] = '\0';

	free(props);

	if (dropped) {
		oxr_warn(log,
		         OXR_OPTIONAL_FILTERED_WHAT
		         " not reported by the suggested physical device - dropped from "
		         "xrGetVulkanDeviceExtensionsKHR (#1539/#1576). Answer: %s",
		         buf);
	}

	return buf;
#else
	(void)log;
	(void)sys;
	(void)buf;
	(void)buf_size;
	return xrt_gfx_vk_device_extensions;
#endif
}

static XrResult
vk_get_instance_ext_props(struct oxr_logger *log,
                          VkInstance instance,
                          PFN_vkGetInstanceProcAddr GetInstanceProcAddr,
                          VkExtensionProperties **out_props,
                          uint32_t *out_prop_count)
{
	PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties =
	    (PFN_vkEnumerateInstanceExtensionProperties)vkGetInstanceProcAddr(NULL,
	                                                                      "vkEnumerateInstanceExtensionProperties");

	if (!EnumerateInstanceExtensionProperties) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to get EnumerateInstanceExtensionProperties fp");
	}

	uint32_t prop_count = 0;
	VkResult res = EnumerateInstanceExtensionProperties(NULL, &prop_count, NULL);
	if (res != VK_SUCCESS) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to enumerate instance extension properties count (%d)", res);
	}


	VkExtensionProperties *props = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, prop_count);

	res = EnumerateInstanceExtensionProperties(NULL, &prop_count, props);
	if (res != VK_SUCCESS) {
		free(props);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to enumerate instance extension properties (%d)", res);
	}

	*out_props = props;
	*out_prop_count = prop_count;

	return XR_SUCCESS;
}

XrResult
oxr_vk_create_vulkan_instance(struct oxr_logger *log,
                              struct oxr_system *sys,
                              const XrVulkanInstanceCreateInfoKHR *createInfo,
                              VkInstance *vulkanInstance,
                              VkResult *vulkanResult)
{

	PFN_vkGetInstanceProcAddr GetInstanceProcAddr = createInfo->pfnGetInstanceProcAddr;

	PFN_vkCreateInstance CreateInstance = (PFN_vkCreateInstance)GetInstanceProcAddr(NULL, "vkCreateInstance");
	if (!CreateInstance) {
		//! @todo: clarify in spec
		*vulkanResult = VK_ERROR_INITIALIZATION_FAILED;
		return XR_SUCCESS;
	}

	VkExtensionProperties *props = NULL;
	uint32_t prop_count = 0;
	XrResult res = vk_get_instance_ext_props(log, sys->vulkan_enable2_instance, createInfo->pfnGetInstanceProcAddr,
	                                         &props, &prop_count);
	if (res != XR_SUCCESS) {
		return res;
	}

	struct u_string_list *instance_ext_list = u_string_list_create_from_array(
	    required_vk_instance_extensions, ARRAY_SIZE(required_vk_instance_extensions));

#if defined(VK_EXT_debug_utils)
	bool debug_utils_enabled = false;
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
	bool surface_caps2_enabled = false;
#endif

	for (uint32_t i = 0; i < ARRAY_SIZE(optional_vk_instance_extensions); i++) {

		if (optional_vk_instance_extensions[i] == NULL ||
		    !vk_check_extension(props, prop_count, optional_vk_instance_extensions[i])) {
			continue;
		}

		u_string_list_append_unique(instance_ext_list, optional_vk_instance_extensions[i]);

#if defined(VK_EXT_debug_utils)
		if (strcmp(optional_vk_instance_extensions[i], VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
			debug_utils_enabled = true;
		}
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
		if (strcmp(optional_vk_instance_extensions[i], VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0) {
			surface_caps2_enabled = true;
		}
#endif
	}

	for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; i++) {
		u_string_list_append_unique(instance_ext_list,
		                            createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
	}

	VkInstanceCreateInfo modified_info = *createInfo->vulkanCreateInfo;
	modified_info.ppEnabledExtensionNames = u_string_list_get_data(instance_ext_list);
	modified_info.enabledExtensionCount = u_string_list_get_size(instance_ext_list);

	/*
	 * #902: inject VK_LAYER_DXR_queue_lock — per-queue submit serialization so
	 * the #868 repaint can share the app's VkQueue on GPUs whose graphics
	 * family exposes a single queue (Intel iGPUs, AMD). enable2 puts the
	 * runtime in-path here, so the app never knows. The compositor engages the
	 * shared-queue tier only after resolving the layer's marker entry point on
	 * the created device (handshake, not hope) — so a failed injection
	 * degrades, never breaks. DXR_VK_QUEUE_MODE=off|queue skips injection.
	 *
	 * Android (#1905): same injection, different job. There the layer's
	 * per-queue locks serialize the app's own vkQueue* calls with every
	 * other submitter on the same queue (unsynchronised same-queue calls
	 * corrupt Adreno's GSL context timestamp; measured cleared by per-queue
	 * scope). The marker resolving there does NOT move the repaint onto the
	 * app's queue: the compositor only takes the shared-queue tier when it
	 * has NO runtime-owned queue, and Adreno gives it idx 1 — so the repaint
	 * keeps its own queue. Discovery: the loader finds
	 * libVkLayer_DXR_queue_lock.so only on its layer search path (the app's
	 * own lib dir, or gpu_debug_layer_app's on a debug setup); when it is
	 * absent the create fails VK_ERROR_LAYER_NOT_PRESENT and the retry below
	 * restores today's behaviour exactly.
	 */
	const char **merged_layers = NULL;
	{
		const char *mode = getenv("DXR_VK_QUEUE_MODE");
		bool inject = !(mode != NULL && (strcmp(mode, "off") == 0 || strcmp(mode, "queue") == 0));
		uint32_t app_layer_count = createInfo->vulkanCreateInfo->enabledLayerCount;
		const char *const *app_layers = createInfo->vulkanCreateInfo->ppEnabledLayerNames;
		for (uint32_t i = 0; inject && i < app_layer_count; i++) {
			if (strcmp(app_layers[i], "VK_LAYER_DXR_queue_lock") == 0) {
				inject = false; // already requested
			}
		}
		if (inject) {
			merged_layers = U_TYPED_ARRAY_CALLOC(const char *, app_layer_count + 1);
			for (uint32_t i = 0; i < app_layer_count; i++) {
				merged_layers[i] = app_layers[i];
			}
			merged_layers[app_layer_count] = "VK_LAYER_DXR_queue_lock";
			modified_info.ppEnabledLayerNames = merged_layers;
			modified_info.enabledLayerCount = app_layer_count + 1;
		}
	}

	*vulkanResult = CreateInstance(&modified_info, createInfo->vulkanAllocator, vulkanInstance);

	// #886: remember who put the layer there, for the compositor's route log.
	sys->vulkan_queue_lock_injected = (merged_layers != NULL && *vulkanResult == VK_SUCCESS);

	/*
	 * #902: the layer is an optimization, never a break. If the FIRST attempt
	 * failed for ANY reason while our layer was injected — the loader could not
	 * find it, or it was found and loaded but its presence broke creation for
	 * this app (the Vulkan media-player demo got VK_ERROR_OUT_OF_HOST_MEMORY)
	 * — strip our layer and retry exactly once with the app's own layer list,
	 * letting the compositor fall back (no marker → repaint stays off on
	 * single-queue GPUs). The retry cannot double-inject: merged_layers is only
	 * non-NULL when the app did NOT request the layer itself, and the retry
	 * restores the app's own array verbatim.
	 */
	if (merged_layers != NULL && *vulkanResult != VK_SUCCESS) {
		VkResult first_result = *vulkanResult;
		if (first_result == VK_ERROR_LAYER_NOT_PRESENT) {
			oxr_warn(log,
			         "#902: VK_LAYER_DXR_queue_lock not found by the Vulkan loader — retrying without "
			         "it (shared-queue late-weave repaint unavailable; check the layer manifest / "
			         "VK_LAYER_PATH)");
		} else {
			oxr_warn(log,
			         "#902: vkCreateInstance failed with %s while VK_LAYER_DXR_queue_lock was injected "
			         "— retrying without it (the layer is an optimization, never a break; shared-queue "
			         "late-weave repaint unavailable)",
			         vk_result_string(first_result));
		}
		modified_info.ppEnabledLayerNames = createInfo->vulkanCreateInfo->ppEnabledLayerNames;
		modified_info.enabledLayerCount = createInfo->vulkanCreateInfo->enabledLayerCount;
		*vulkanInstance = VK_NULL_HANDLE;
		*vulkanResult = CreateInstance(&modified_info, createInfo->vulkanAllocator, vulkanInstance);
		if (*vulkanResult != VK_SUCCESS) {
			oxr_warn(log,
			         "#902: the retry without VK_LAYER_DXR_queue_lock also failed (%s; the first, "
			         "injected attempt returned %s) — reporting the retry's result to the app",
			         vk_result_string(*vulkanResult), vk_result_string(first_result));
		}
	}
	free(merged_layers);
	merged_layers = NULL;


	// Logging
	{
		struct oxr_sink_logger slog = {0};

		oxr_slog(&slog, "Creation of VkInstance:");
		oxr_slog(&slog, "\n\tresult: %s", vk_result_string(*vulkanResult));
		oxr_slog(&slog, "\n\tvulkanInstance: 0x%" PRIx64, (uint64_t)(intptr_t)*vulkanInstance);
		oxr_slog(&slog, "\n\textensions:");
		for (uint32_t i = 0; i < modified_info.enabledExtensionCount; i++) {
			oxr_slog(&slog, "\n\t\t%s", modified_info.ppEnabledExtensionNames[i]);
		}

		oxr_log_slog(log, &slog);
	}

#if defined(VK_EXT_debug_utils)
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.debug_utils_enabled = debug_utils_enabled;
	}
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.surface_caps2_enabled = surface_caps2_enabled;
	}
#endif

	u_string_list_destroy(&instance_ext_list);

	return XR_SUCCESS;
}

static XrResult
vk_get_device_ext_props(struct oxr_logger *log,
                        VkInstance instance,
                        PFN_vkGetInstanceProcAddr GetInstanceProcAddr,
                        VkPhysicalDevice physical_device,
                        VkExtensionProperties **out_props,
                        uint32_t *out_prop_count)
{
	PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties =
	    (PFN_vkEnumerateDeviceExtensionProperties)GetInstanceProcAddr(instance,
	                                                                  "vkEnumerateDeviceExtensionProperties");

	if (!EnumerateDeviceExtensionProperties) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to get vkEnumerateDeviceExtensionProperties fp");
	}

	uint32_t prop_count = 0;
	VkResult res = EnumerateDeviceExtensionProperties(physical_device, NULL, &prop_count, NULL);
	if (res != VK_SUCCESS) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to enumerate device extension properties count (%d)", res);
	}


	VkExtensionProperties *props = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, prop_count);

	res = EnumerateDeviceExtensionProperties(physical_device, NULL, &prop_count, props);
	if (res != VK_SUCCESS) {
		free(props);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to enumerate device extension properties (%d)",
		                 res);
	}

	*out_props = props;
	*out_prop_count = prop_count;

	return XR_SUCCESS;
}

static XrResult
vk_get_device_features(struct oxr_logger *log,
                       VkInstance instance,
                       PFN_vkGetInstanceProcAddr GetInstanceProcAddr,
                       VkPhysicalDevice physical_device,
                       VkPhysicalDeviceFeatures2KHR *physical_device_features)
{
	PFN_vkGetPhysicalDeviceFeatures2KHR GetPhysicalDeviceFeatures2 =
	    (PFN_vkGetPhysicalDeviceFeatures2KHR)GetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2KHR");

	if (!GetPhysicalDeviceFeatures2) {
		oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to get vkGetPhysicalDeviceFeatures2 fp");
	}

	GetPhysicalDeviceFeatures2(    //
	    physical_device,           // physicalDevice
	    physical_device_features); // pFeatures

	return XR_SUCCESS;
}

static inline VkBaseInStructure const *
vk_find_struct_in_chain(const VkBaseInStructure *base, VkStructureType type)
{
	while (base != NULL) {
		if (base->sType == type) {
			return base;
		}
		base = base->pNext;
	}
	return NULL;
}
#ifdef XRT_OS_ANDROID

/*!
 * #1905: the relative priority (pQueuePriorities) of the runtime-owned queue
 * on Android, where it carries the app's own weave (the non-blocking hand-off
 * serves it there) rather than only optional repaints — so it is raised to the
 * top of the range instead of the desktop's 0.5 below the app.
 *
 * GLOBAL priority cannot express the same split. It is set per
 * VkDeviceQueueCreateInfo, and VUID-VkDeviceCreateInfo-pQueueCreateInfos-06654
 * requires every element of pQueueCreateInfos sharing a queueFamilyIndex to
 * carry the same global priority level; two elements may share a family only
 * when their `flags` differ (VUID-VkDeviceCreateInfo-queueFamilyIndex-02802,
 * i.e. protected vs not). Adreno 740 exposes one usable graphics family, so the
 * app's queue and this one are always the same global level: whatever the app
 * chained, or the implicit MEDIUM. (The "QUEUE_GLOBAL_PRIORITY_HIGH" device in
 * the log is the null system compositor's own VkDevice, not the app's.)
 * pQueuePriorities is the only per-queue lever left, and the spec leaves its
 * effect implementation-dependent ("may be allotted more processing time").
 *
 * DXR_RT_QUEUE_PRIORITY / debug.dxr.rt_queue_priority: a float in [0, 1]
 * overrides it, for A/B on device. Logged once per device creation.
 */
static float
oxr_vk_runtime_queue_priority(struct oxr_logger *log, const VkDeviceQueueCreateInfo *qci)
{
	float prio = 1.0f;
	const char *src = "default";
	char sp[PROP_VALUE_MAX] = {0};
	const char *e = getenv("DXR_RT_QUEUE_PRIORITY");
	if (e == NULL || e[0] == '\0') {
		e = __system_property_get("debug.dxr.rt_queue_priority", sp) > 0 ? sp : NULL;
	}
	if (e != NULL && e[0] != '\0') {
		char *end = NULL;
		const float v = strtof(e, &end);
		if (end != e && v >= 0.0f && v <= 1.0f) {
			prio = v;
			src = "override";
		}
	}

	int app_global = -1; // -1: not chained, implicit MEDIUM
	const VkBaseInStructure *gp = vk_find_struct_in_chain(
	    (const VkBaseInStructure *)qci, VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_EXT);
	if (gp != NULL) {
		app_global = (int)((const VkDeviceQueueGlobalPriorityCreateInfoEXT *)gp)->globalPriority;
	}
	const float app_prio = qci->pQueuePriorities != NULL ? qci->pQueuePriorities[0] : 1.0f;
	U_LOG_W(
	    "#1905: runtime-owned queue relative priority %.2f (%s), app queue %.2f; global priority %s for "
	    "BOTH (one family; per-queue global priority is not expressible, VUID-06654)",
	    prio, src, app_prio,
	    app_global < 0       ? "MEDIUM (implicit)"
	    : app_global >= 1024 ? "REALTIME"
	    : app_global >= 512  ? "HIGH"
	    : app_global >= 256  ? "MEDIUM"
	                         : "LOW");
	(void)log;
	return prio;
}
#endif // XRT_OS_ANDROID

XrResult
oxr_vk_create_vulkan_device(struct oxr_logger *log,
                            struct oxr_system *sys,
                            const XrVulkanDeviceCreateInfoKHR *createInfo,
                            VkDevice *vulkanDevice,
                            VkResult *vulkanResult)
{
	XrResult res;

	PFN_vkGetInstanceProcAddr GetInstanceProcAddr = createInfo->pfnGetInstanceProcAddr;

	PFN_vkCreateDevice CreateDevice =
	    (PFN_vkCreateDevice)GetInstanceProcAddr(sys->vulkan_enable2_instance, "vkCreateDevice");
	if (!CreateDevice) {
		//! @todo: clarify in spec
		*vulkanResult = VK_ERROR_INITIALIZATION_FAILED;
		return XR_SUCCESS;
	}

	VkPhysicalDevice physical_device = createInfo->vulkanPhysicalDevice;

	struct u_string_list *device_extension_list =
	    u_string_list_create_from_array(required_vk_device_extensions, ARRAY_SIZE(required_vk_device_extensions));

#ifdef OXR_OPTIONAL_FILTERED_WAS_REQUIRED
	// #1539 kill switch: put the extensions this platform moved out of
	// required_vk_device_extensions[] back into it. Linux does not define
	// OXR_OPTIONAL_FILTERED_WAS_REQUIRED — #1576 never took anything out of
	// that list there, so there is nothing for the lever to restore here.
	if (debug_get_bool_option_vk_require_optional_filtered()) {
		oxr_log(log, OXR_OPTIONAL_FILTERED_ENV "=1: " OXR_OPTIONAL_FILTERED_WHAT " forced REQUIRED");
		for (uint32_t i = 0; i < ARRAY_SIZE(optional_filtered_device_extensions); i++) {
			u_string_list_append_unique(device_extension_list, optional_filtered_device_extensions[i]);
		}
	}
#endif

	for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; i++) {
		u_string_list_append_unique(device_extension_list,
		                            createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
	}



	VkExtensionProperties *props = NULL;
	uint32_t prop_count = 0;
	res = vk_get_device_ext_props(log, sys->vulkan_enable2_instance, createInfo->pfnGetInstanceProcAddr,
	                              physical_device, &props, &prop_count);
	if (res != XR_SUCCESS) {
		return res;
	}

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	bool external_fence_fd_enabled = false;
	bool external_semaphore_fd_enabled = false;
#endif
	bool image_format_list_enabled = false;
#if defined(VK_KHR_win32_keyed_mutex) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	bool win32_keyed_mutex_enabled = false;
#endif
#if defined(VK_KHR_present_id) && defined(VK_KHR_present_wait)
	bool present_id_in_list = false;
	bool present_wait_in_list = false;
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
	bool present_id2_in_list = false;
	bool present_timing_in_list = false;
	bool calibrated_in_list = false;
#endif

	for (uint32_t i = 0; i < ARRAY_SIZE(optional_device_extensions); i++) {
		// Empty list or a not supported extension.
		if (optional_device_extensions[i] == NULL ||
		    !vk_check_extension(props, prop_count, optional_device_extensions[i])) {
			continue;
		}
#ifdef OXR_VK_HAVE_PRESENT_TIMING
		// VK_KHR_present_id2 (and so present timing) depends on
		// VK_KHR_get_surface_capabilities2 on the INSTANCE.
		if (!sys->vk.surface_caps2_enabled &&
		    (strcmp(optional_device_extensions[i], VK_KHR_PRESENT_ID_2_EXTENSION_NAME) == 0 ||
		     strcmp(optional_device_extensions[i], VK_EXT_PRESENT_TIMING_EXTENSION_NAME) == 0)) {
			continue;
		}
#endif

		u_string_list_append_unique(device_extension_list, optional_device_extensions[i]);

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
		if (strcmp(optional_device_extensions[i], VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME) == 0) {
			external_fence_fd_enabled = true;
		}
		if (strcmp(optional_device_extensions[i], VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) == 0) {
			external_semaphore_fd_enabled = true;
		}
#endif

		if (strcmp(optional_device_extensions[i], VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) == 0) {
			image_format_list_enabled = true;
		}

#if defined(VK_KHR_win32_keyed_mutex) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
		if (strcmp(optional_device_extensions[i], VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME) == 0) {
			win32_keyed_mutex_enabled = true;
		}
#endif

#if defined(VK_KHR_present_id) && defined(VK_KHR_present_wait)
		if (strcmp(optional_device_extensions[i], VK_KHR_PRESENT_ID_EXTENSION_NAME) == 0) {
			present_id_in_list = true;
		}
		if (strcmp(optional_device_extensions[i], VK_KHR_PRESENT_WAIT_EXTENSION_NAME) == 0) {
			present_wait_in_list = true;
		}
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
		if (strcmp(optional_device_extensions[i], VK_KHR_PRESENT_ID_2_EXTENSION_NAME) == 0) {
			present_id2_in_list = true;
		}
		if (strcmp(optional_device_extensions[i], VK_EXT_PRESENT_TIMING_EXTENSION_NAME) == 0) {
			present_timing_in_list = true;
		}
		if (strcmp(optional_device_extensions[i], VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) == 0) {
			calibrated_in_list = true;
		}
#endif
	}

	free(props);


	VkPhysicalDeviceFeatures2KHR physical_device_features = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2_KHR,
	    .pNext = NULL,
	};

#ifdef VK_KHR_timeline_semaphore
	VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timeline_semaphore_info = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR,
	    .pNext = NULL,
	    .timelineSemaphore = VK_FALSE,
	};

	if (u_string_list_contains(device_extension_list, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
		physical_device_features.pNext = &timeline_semaphore_info;
	}
#endif

#if defined(VK_KHR_present_id) && defined(VK_KHR_present_wait)
	VkPhysicalDevicePresentIdFeaturesKHR present_id_info = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
	    .pNext = NULL,
	    .presentId = VK_FALSE,
	};
	VkPhysicalDevicePresentWaitFeaturesKHR present_wait_info = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,
	    .pNext = NULL,
	    .presentWait = VK_FALSE,
	};

	if (present_id_in_list && present_wait_in_list) {
		present_id_info.pNext = physical_device_features.pNext;
		present_wait_info.pNext = &present_id_info;
		physical_device_features.pNext = &present_wait_info;
	}
#endif

#ifdef OXR_VK_HAVE_PRESENT_TIMING
	VkPhysicalDevicePresentId2FeaturesKHR present_id2_info = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR,
	    .pNext = NULL,
	    .presentId2 = VK_FALSE,
	};
	VkPhysicalDevicePresentTimingFeaturesEXT present_timing_info = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT,
	    .pNext = NULL,
	    .presentTiming = VK_FALSE,
	};

	if (present_id2_in_list && present_timing_in_list) {
		present_id2_info.pNext = physical_device_features.pNext;
		present_timing_info.pNext = &present_id2_info;
		physical_device_features.pNext = &present_timing_info;
	}
#endif

	res = vk_get_device_features(log, sys->vulkan_enable2_instance, createInfo->pfnGetInstanceProcAddr,
	                             physical_device, &physical_device_features);
	if (res != XR_SUCCESS) {
		return res;
	}


	VkDeviceCreateInfo modified_info = *createInfo->vulkanCreateInfo;
	modified_info.ppEnabledExtensionNames = u_string_list_get_data(device_extension_list);
	modified_info.enabledExtensionCount = u_string_list_get_size(device_extension_list);

	/*
	 * #868: ask for ONE extra queue on the app's graphics family, for the
	 * runtime's own use.
	 *
	 * A VkQueue is externally synchronised — the APPLICATION must serialise
	 * access to it — so the runtime must never submit from a repaint thread on
	 * a queue the app also submits to. Measured consequence of doing so:
	 * VK_ERROR_DEVICE_LOST, with validation reporting
	 * "UNASSIGNED-Threading-MultipleThreads-Write ... VkQueue is simultaneously
	 * used in current thread A and thread B".
	 *
	 * We only get this lever under vulkan_enable2, where the runtime creates
	 * the device and therefore owns VkDeviceCreateInfo. It is already rewritten
	 * above for extensions; one more queue is the same kind of edit. Under
	 * vulkan_enable1 the app creates the device and there is nothing to do —
	 * the repaint simply stays off there.
	 *
	 * Strictly best-effort: if the family has no spare queue we leave the
	 * request untouched rather than fail device creation over a nicety.
	 */
	VkDeviceQueueCreateInfo *mod_queues = NULL;
	float *mod_prios = NULL;
	sys->vulkan_runtime_queue_family = -1;
	sys->vulkan_runtime_queue_index = -1;
	{
		PFN_vkGetPhysicalDeviceQueueFamilyProperties GetQFP =
		    (PFN_vkGetPhysicalDeviceQueueFamilyProperties)GetInstanceProcAddr(
		        sys->vulkan_enable2_instance, "vkGetPhysicalDeviceQueueFamilyProperties");
		const uint32_t qci_count = createInfo->vulkanCreateInfo->queueCreateInfoCount;
		if (GetQFP != NULL && qci_count > 0) {
			uint32_t fam_count = 0;
			GetQFP(physical_device, &fam_count, NULL);
			VkQueueFamilyProperties *fams =
			    fam_count > 0 ? U_TYPED_ARRAY_CALLOC(VkQueueFamilyProperties, fam_count) : NULL;
			if (fams != NULL) {
				GetQFP(physical_device, &fam_count, fams);

				mod_queues = U_TYPED_ARRAY_CALLOC(VkDeviceQueueCreateInfo, qci_count);
				for (uint32_t i = 0; i < qci_count; i++) {
					mod_queues[i] = createInfo->vulkanCreateInfo->pQueueCreateInfos[i];
				}

				for (uint32_t i = 0; i < qci_count; i++) {
					const uint32_t fam = mod_queues[i].queueFamilyIndex;
					if (fam >= fam_count ||
					    (fams[fam].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
						continue;
					}
					const uint32_t want = mod_queues[i].queueCount + 1;
					if (want > fams[fam].queueCount) {
						oxr_log(log,
						        "#868: graphics family %u is saturated (%u/%u) — no "
						        "runtime-owned queue, VK repaint stays disabled",
						        fam, mod_queues[i].queueCount, fams[fam].queueCount);
						break;
					}
					mod_prios = U_TYPED_ARRAY_CALLOC(float, want);
					for (uint32_t q = 0; q < mod_queues[i].queueCount; q++) {
						mod_prios[q] = mod_queues[i].pQueuePriorities != NULL
						                   ? mod_queues[i].pQueuePriorities[q]
						                   : 1.0f;
					}
					// Lower priority than the app's: the repaint must never
					// out-schedule the frame it stands in for.
					mod_prios[want - 1] = 0.5f;
#ifdef XRT_OS_ANDROID
					mod_prios[want - 1] = oxr_vk_runtime_queue_priority(log, &mod_queues[i]);
#endif

					sys->vulkan_runtime_queue_family = (int32_t)fam;
					sys->vulkan_runtime_queue_index = (int32_t)mod_queues[i].queueCount;
					mod_queues[i].queueCount = want;
					mod_queues[i].pQueuePriorities = mod_prios;

					modified_info.pQueueCreateInfos = mod_queues;
					oxr_log(log,
					        "#868: requesting a runtime-owned queue (family %u index %u) so "
					        "the weave can run off the app's frame thread",
					        fam, (uint32_t)sys->vulkan_runtime_queue_index);
					break;
				}
				free(fams);
			}
		}
	}

#ifdef VK_KHR_timeline_semaphore
	VkPhysicalDeviceTimelineSemaphoreFeatures timeline_semaphore = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
	    .pNext = NULL,
	    .timelineSemaphore = timeline_semaphore_info.timelineSemaphore,
	};

	if (timeline_semaphore_info.timelineSemaphore) {
		// Check if the user has already put the struct into the chain
		const VkBaseInStructure *existing = vk_find_struct_in_chain(
		    (VkBaseInStructure *)&modified_info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
		if (existing != NULL) {
			VkPhysicalDeviceTimelineSemaphoreFeatures *existing_timeline_semaphore_info =
			    (VkPhysicalDeviceTimelineSemaphoreFeatures *)existing;
			if (!existing_timeline_semaphore_info->timelineSemaphore) {
				oxr_warn(log, "Timeline semaphores are explicitly disabled by application");
				timeline_semaphore_info.timelineSemaphore = VK_FALSE;
			}
			// Timeline semaphores are already enabled so we don't have to do anything
		} else {
			// Insert struct at the front of the chain
			// Have to cast away const.
			timeline_semaphore.pNext = (void *)modified_info.pNext;
			modified_info.pNext = &timeline_semaphore;
		}
	}
#endif

#if defined(VK_KHR_present_id) && defined(VK_KHR_present_wait)
	// Enable present_id + present_wait when the device supports them, so the
	// VK native compositor's late-weave pacing (default-on) works with zero
	// app-side code on the enable2 path. Skip either struct if the app
	// already chained its own (its choice wins, matching the timeline-
	// semaphore precedent above).
	VkPhysicalDevicePresentIdFeaturesKHR present_id_enable = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
	    .pNext = NULL,
	    .presentId = present_id_info.presentId,
	};
	VkPhysicalDevicePresentWaitFeaturesKHR present_wait_enable = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,
	    .pNext = NULL,
	    .presentWait = present_wait_info.presentWait,
	};

	if (present_id_info.presentId && present_wait_info.presentWait) {
		if (vk_find_struct_in_chain((VkBaseInStructure *)&modified_info,
		                            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR) == NULL) {
			present_id_enable.pNext = (void *)modified_info.pNext;
			modified_info.pNext = &present_id_enable;
		}
		if (vk_find_struct_in_chain((VkBaseInStructure *)&modified_info,
		                            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR) == NULL) {
			present_wait_enable.pNext = (void *)modified_info.pNext;
			modified_info.pNext = &present_wait_enable;
		}
	}
#endif

#ifdef OXR_VK_HAVE_PRESENT_TIMING
	// Present timing: enable presentId2 + presentTiming (feedback only — the
	// absolute/relative scheduling features stay off) when the device has
	// them. An app that chained its own struct keeps its choice; then the
	// compositor only uses the extension if that choice enabled it, which it
	// cannot read back, so it is not used (present_timing_ok stays false).
	VkPhysicalDevicePresentId2FeaturesKHR present_id2_enable = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR,
	    .pNext = NULL,
	    .presentId2 = VK_TRUE,
	};
	VkPhysicalDevicePresentTimingFeaturesEXT present_timing_enable = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT,
	    .pNext = NULL,
	    .presentTiming = VK_TRUE,
	};
	bool present_timing_ok = false;
	if (present_id2_info.presentId2 && present_timing_info.presentTiming &&
	    vk_find_struct_in_chain((VkBaseInStructure *)&modified_info,
	                            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR) == NULL &&
	    vk_find_struct_in_chain((VkBaseInStructure *)&modified_info,
	                            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT) == NULL) {
		present_id2_enable.pNext = (void *)modified_info.pNext;
		present_timing_enable.pNext = &present_id2_enable;
		modified_info.pNext = &present_timing_enable;
		present_timing_ok = true;
	}
#endif

	*vulkanResult = CreateDevice(physical_device, &modified_info, createInfo->vulkanAllocator, vulkanDevice);

	// #868: the rewritten queue arrays are only read by CreateDevice above.
	// If creation failed there is no runtime-owned queue to speak of.
	if (*vulkanResult != VK_SUCCESS) {
		sys->vulkan_runtime_queue_family = -1;
		sys->vulkan_runtime_queue_index = -1;
	}
	free(mod_queues);
	free(mod_prios);

	// Logging
	{
		struct oxr_sink_logger slog = {0};

		oxr_slog(&slog, "Creation of VkDevice:");
		oxr_slog(&slog, "\n\tresult: %s", vk_result_string(*vulkanResult));
		oxr_slog(&slog, "\n\tvulkanDevice: 0x%" PRIx64, (uint64_t)(intptr_t)*vulkanDevice);
		oxr_slog(&slog, "\n\tvulkanInstance: 0x%" PRIx64, (uint64_t)(intptr_t)sys->vulkan_enable2_instance);
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
		oxr_slog(&slog, "\n\texternal_fence_fd: %s", external_fence_fd_enabled ? "true" : "false");
		oxr_slog(&slog, "\n\texternal_semaphore_fd: %s", external_semaphore_fd_enabled ? "true" : "false");
#endif
#ifdef VK_KHR_timeline_semaphore
		oxr_slog(&slog, "\n\ttimelineSemaphore: %s",
		         timeline_semaphore_info.timelineSemaphore ? "true" : "false");
#endif
#if defined(VK_KHR_present_id) && defined(VK_KHR_present_wait)
		oxr_slog(&slog, "\n\tpresentId/presentWait: %s (late-weave pacing)",
		         (present_id_info.presentId && present_wait_info.presentWait) ? "true" : "false");
#endif
#ifdef OXR_VK_HAVE_PRESENT_TIMING
		oxr_slog(&slog, "\n\tpresentId2/presentTiming: %s (true present times; calibrated timestamps %s)",
		         present_timing_ok ? "true" : "false", calibrated_in_list ? "true" : "false");
#endif
		oxr_slog(&slog, "\n\textensions:");
		for (uint32_t i = 0; i < modified_info.enabledExtensionCount; i++) {
			oxr_slog(&slog, "\n\t\t%s", modified_info.ppEnabledExtensionNames[i]);
		}

		oxr_log_slog(log, &slog);
	}

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.external_fence_fd_enabled = external_fence_fd_enabled;
		sys->vk.external_semaphore_fd_enabled = external_semaphore_fd_enabled;
	}
#endif

#ifdef VK_KHR_timeline_semaphore
	// Have timeline semaphores added and as such enabled.
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.timeline_semaphore_enabled = timeline_semaphore_info.timelineSemaphore;
		U_LOG_D("timeline semaphores enabled: %d", timeline_semaphore_info.timelineSemaphore);
	}
#endif

#ifdef VK_KHR_image_format_list
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.image_format_list_enabled = image_format_list_enabled;
	}
#endif

#ifdef OXR_VK_HAVE_PRESENT_TIMING
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.present_timing_enabled = present_timing_ok && sys->vk.surface_caps2_enabled;
		sys->vk.calibrated_timestamps_enabled = calibrated_in_list;
	}
#endif

#if defined(VK_KHR_win32_keyed_mutex) && defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.win32_keyed_mutex_enabled = win32_keyed_mutex_enabled;
	}
#endif

	u_string_list_destroy(&device_extension_list);

	return XR_SUCCESS;
}


XrResult
oxr_vk_get_physical_device(struct oxr_logger *log,
                           struct oxr_instance *inst,
                           struct oxr_system *sys,
                           VkInstance vkInstance,
                           PFN_vkGetInstanceProcAddr getProc,
                           VkPhysicalDevice *vkPhysicalDevice)
{
	GET_PROC(vkEnumeratePhysicalDevices);
	GET_PROC(vkGetPhysicalDeviceProperties2KHR);
	VkResult vk_ret;
	uint32_t count;

	if (sys->xsysc == NULL) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, " sys->xsysc == NULL");
	}

	vk_ret = vkEnumeratePhysicalDevices(vkInstance, &count, NULL);
	if (vk_ret != VK_SUCCESS) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Call to vkEnumeratePhysicalDevices returned %u",
		                 vk_ret);
	}
	if (count == 0) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Call to vkEnumeratePhysicalDevices returned zero VkPhysicalDevices");
	}

	VkPhysicalDevice *phys = U_TYPED_ARRAY_CALLOC(VkPhysicalDevice, count);
	vk_ret = vkEnumeratePhysicalDevices(vkInstance, &count, phys);
	if (vk_ret != VK_SUCCESS) {
		free(phys);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Call to vkEnumeratePhysicalDevices returned %u",
		                 vk_ret);
	}
	if (count == 0) {
		free(phys);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Call to vkEnumeratePhysicalDevices returned zero VkPhysicalDevices");
	}

	char suggested_uuid_str[UUID_STR_SIZE] = {0};
	snprint_uuid(suggested_uuid_str, ARRAY_SIZE(suggested_uuid_str), &sys->xsysc->info.client_vk_deviceUUID);

	enum u_logging_level log_level = debug_get_log_option_compositor_log();
	int gpu_index = -1;
	for (uint32_t i = 0; i < count; i++) {
		VkPhysicalDeviceIDProperties pdidp = {
		    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
		};

		VkPhysicalDeviceProperties2 pdp2 = {
		    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		    .pNext = &pdidp,
		};

		vkGetPhysicalDeviceProperties2KHR(phys[i], &pdp2);

		// These should always be true
		static_assert(VK_UUID_SIZE == XRT_UUID_SIZE, "uuid sizes mismatch");
		static_assert(ARRAY_SIZE(pdidp.deviceUUID) == XRT_UUID_SIZE, "array size mismatch");

		char buffer[UUID_STR_SIZE] = {0};
		if (log_level <= U_LOGGING_DEBUG) {
			snprint_uuid(buffer, ARRAY_SIZE(buffer), (xrt_uuid_t *)pdidp.deviceUUID);
			oxr_log(log, "GPU: #%d, uuid: %s", i, buffer);
			if (pdidp.deviceLUIDValid == VK_TRUE) {
				snprint_luid(buffer, ARRAY_SIZE(buffer), (xrt_luid_t *)pdidp.deviceLUID);
				oxr_log(log, "  LUID: %s", buffer);
			}
		}

		if (memcmp(pdidp.deviceUUID, sys->xsysc->info.client_vk_deviceUUID.data, XRT_UUID_SIZE) == 0) {
			gpu_index = i;
			if (log_level <= U_LOGGING_DEBUG) {
				oxr_log(log, "Using GPU #%d with uuid %s suggested by runtime", gpu_index, buffer);
			}
			break;
		}
	}

	if (gpu_index == -1) {
		oxr_warn(log, "Did not find runtime suggested GPU, fall back to GPU 0\n\tuuid: %s", suggested_uuid_str);
		gpu_index = 0;
	}

	*vkPhysicalDevice = phys[gpu_index];

	// vulkan_enable2 needs the physical device in xrCreateVulkanDeviceKHR
	if (inst->extensions.KHR_vulkan_enable2) {
		sys->vulkan_enable2_instance = vkInstance;
	}
	sys->suggested_vulkan_physical_device = *vkPhysicalDevice;
	/*
	 * #1539: remember how to talk to that physical device, so
	 * xrGetVulkanDeviceExtensionsKHR (enable1) can filter its answer against
	 * what the device actually reports.
	 */
	sys->suggested_vulkan_instance = vkInstance;
	sys->suggested_vulkan_get_proc = getProc;
	if (log_level <= U_LOGGING_DEBUG) {
		oxr_log(log, "Suggesting vulkan physical device %p", (void *)*vkPhysicalDevice);
	}

	free(phys);

	return XR_SUCCESS;
}
