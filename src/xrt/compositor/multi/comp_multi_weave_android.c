// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave on the Android service path (#1036) — the Android
 *         sibling of comp_multi_weave_macos.c (#759).
 * @author David Fattal
 * @ingroup comp_multi
 *
 * A window-bound synchronous weave service for present-owners (the Chromium GPU
 * process of `displayxr-browser`, any app that owns its own SurfaceView and
 * present): the caller hands the runtime pre-weave side-by-side stereo pixels +
 * window-relative rect(s) and composites back a weaved shared buffer. The caller
 * NEVER weaves (ADR-007 / ADR-019) — the interlace is the vendor DP's calibrated
 * per-display shader, behind the plug-in.
 *
 * Android platform mapping (vs the macOS original):
 *
 *  - Input texture   = a caller-allocated AHardwareBuffer. It crosses the IPC as
 *    the buffer itself (`AHardwareBuffer_sendHandleToUnixSocket`,
 *    ipc_message_channel_unix.c) and arrives here as an owned
 *    `AHardwareBuffer *`, imported into a VkImage by the tree's existing
 *    @ref vk_create_image_from_native (VK_ANDROID_external_memory_android_hardware_buffer,
 *    dedicated allocation) — no hand-rolled import like the macOS Metal path
 *    needed.
 *  - Output texture  = an AHardwareBuffer the RUNTIME allocates
 *    (@ref ahardwarebuffer_image_allocate, GPU_SAMPLED | GPU_FRAMEBUFFER) and
 *    imports into its own VkImage, so one code path serves both directions. It
 *    is handed back to the caller once per (re)allocation over the same socket.
 *  - Input-ready sync: no keyed mutex exists here either. By default the
 *    contract is the macOS one — the caller completes its GPU writes into the
 *    input buffer before calling xrWeaveSubmitDXR. From spec v20 a caller may
 *    instead chain an acquire sync_file (XrWeaveSubmitSyncDXR), waited on the
 *    GPU by the first batch that reads the input (see "sync_file weave").
 *  - Completion sync: by default SYNCHRONOUS — the service vkWaitForFences
 *    before the IPC reply returns, so xrWeaveSubmitDXR returning IS the
 *    completion signal. weave_get_fence reports no fence; XrWeaveOutputDXR::fence
 *    stays NULL and fenceValue is a plain monotonic counter. From spec v20 a
 *    caller that chains XrWeaveOutputSyncDXR gets a per-frame release sync_file
 *    instead, and the reply no longer waits for the weave; the engine then
 *    keeps up to `debug.dxr.weave_frames` (default 1) such frames in flight,
 *    one command-buffer / fence / semaphore slot each (see "sync_file weave").
 *  - Window geometry: Android has no HWND, and a SurfaceView's on-screen
 *    position is known only to the app (a pure MOVE raises no resize, so nothing
 *    in the pipeline can observe it). The caller therefore publishes it
 *    explicitly with the spec-v7 XrWeaveWindowGeometryDXR chained onto
 *    xrWeaveBindWindow2DXR, and we forward it to the DP's per-window phase slot
 *    (`set_window_screen_rect`, ADR-036 D6 / #1033) before every weave. Without
 *    it the DP weaves display-scoped — correct only for a full-screen window at
 *    the panel origin.
 *  - DP creation is marshalled onto the service main thread: the Leia CNSDK (and
 *    likely other Android vendor DPs) must have their async init kicked off from
 *    a Looper-bearing thread, and this code runs on an IPC handler thread. Same
 *    hop as multi_compositor's own lazy DP init (#510 M2). The vendor DP itself
 *    is a pure offscreen weaver — it takes no window handle and renders into the
 *    VkImage we give it via set_target_color_view.
 *
 * The weave itself is ONE xrt_display_processor process_atlas per submit — the
 * same one-weave-per-frame batch strategy as Windows and macOS (per-rect weave()
 * calls degrade a vendor weaver's predictor).
 *
 * Per-session state only: everything lives on `multi_compositor`, so the path is
 * identical whether the client runs in the main service or in a satellite
 * compositor process (ADR-036 Architecture C, #1053).
 */

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_processor.h"
#include "xrt/xrt_session.h"

#include "xrt/xrt_display_processor_vk.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_handles.h"

#include "util/u_misc.h"
#include "util/u_logging.h"
#include "util/u_handles.h"
#include "util/u_debug.h"
#include "util/u_weave_window_metrics.h"

// Kill-switch for the self-submitting-DP split submission (default ON).
DEBUG_GET_ONCE_BOOL_OPTION(dxr_android_weave_split, "DXR_ANDROID_WEAVE_SPLIT", true)
static inline bool
weave_split_enabled(void)
{
	return debug_get_bool_option_dxr_android_weave_split();
}


#include "vk/vk_helpers.h"
#include "vk/vk_local2d_composite.h"

#include "comp_multi_private.h"

#ifdef XRT_OS_ANDROID

#include "android/android_ahardwarebuffer_allocator.h"
#include "android/android_main_thread.h"
#include "android/android_custom_surface.h"
#include "android/android_globals.h"

#include <android/native_window.h>
#include <sys/system_properties.h>
#include <pthread.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <math.h>
#include <sys/resource.h>

#include "os/os_time.h"

/*
 *
 * Stage timing of the weave handler (DXR_ANDROID_WEAVE_STAGE_TRACE).
 *
 * The whole weave runs on the client's IPC thread (ipc_server_client_thread,
 * one per connection), inside the synchronous submit the caller blocks on: the
 * handler waits the previous weave's GPU work, imports, records, runs the
 * display processor's weave, submits and returns. When a heavy app loads every
 * core (a video call on an Android 13 tablet) the caller's synchronous submit
 * grew from ~3-4 ms to ~11-12 ms while the runtime's own work stayed under
 * 1 ms; this line says where the handler's time goes, and how much of the
 * caller's time is spent before the handler even runs (its submit time minus
 * "total").
 *
 */

/*
 * debug.xrt.DXR_ANDROID_WEAVE_STAGE_TRACE — one WARN every 5 s while a client
 * weaves, "weave stages (5 s)": p50 / p95 / max of each stage of the submit,
 * the client's IPC calls per weave and the handler thread's nice value. Default
 * off (a measurement aid, like DXR_ANDROID_OOP_TIMING_TRACE); set it to 1
 * before the service starts.
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_weave_stage_trace, "DXR_ANDROID_WEAVE_STAGE_TRACE", false)

//! Period of the "weave stages" line.
#define WEAVE_STAGE_LOG_PERIOD_NS (5ULL * U_TIME_1S_IN_NS)

//! The calling thread's nice value (0 if it cannot be read).
static int
weave_thread_get_nice(void)
{
	errno = 0;
	const int v = getpriority(PRIO_PROCESS, (id_t)gettid());
	return (v == -1 && errno != 0) ? 0 : v;
}

static inline int64_t
weave_stage_ns(uint64_t from, uint64_t to)
{
	return (from != 0 && to >= from) ? (int64_t)(to - from) : 0;
}

/*!
 * Record one submit's stages (weave mutex held) and emit the 5 s line when due.
 * A stamp of 0 means the submit never reached that point: the stage is not
 * sampled. @p ok = the submit wove.
 */
static void
weave_stage_record(struct multi_compositor *mc,
                   bool ok,
                   uint64_t t_entry,
                   uint64_t t_wait0,
                   uint64_t t_wait1,
                   uint64_t t_rec0,
                   uint64_t t_dp0,
                   uint64_t t_dp1,
                   uint64_t t_sub0,
                   uint64_t t_sub1,
                   uint64_t t_return)
{
	struct comp_weave_stage_stats *st = &mc->weave.stages;
	comp_weave_stage_open(st, t_entry);
	comp_weave_stage_note_ipc(st, COMP_WEAVE_IPC_SUBMIT);
	if (!ok) {
		st->refused++;
	} else {
		st->weaves++;
		if (mc->weave.stage_last_return_ns != 0) {
			comp_weave_stage_add(st, COMP_WEAVE_STAGE_GAP,
			                     weave_stage_ns(mc->weave.stage_last_return_ns, t_entry));
		}
		comp_weave_stage_add(st, COMP_WEAVE_STAGE_GPU_WAIT, weave_stage_ns(t_wait0, t_wait1));
		comp_weave_stage_add(st, COMP_WEAVE_STAGE_IMPORT, weave_stage_ns(t_wait1, t_rec0));
		// Recording is split around the DP call: before it, and after it up to the submit.
		comp_weave_stage_add(st, COMP_WEAVE_STAGE_RECORD,
		                     weave_stage_ns(t_rec0, t_dp0) + weave_stage_ns(t_dp1, t_sub0));
		comp_weave_stage_add(st, COMP_WEAVE_STAGE_DP, weave_stage_ns(t_dp0, t_dp1));
		comp_weave_stage_add(st, COMP_WEAVE_STAGE_SUBMIT, weave_stage_ns(t_sub0, t_sub1));
		comp_weave_stage_add(st, COMP_WEAVE_STAGE_TOTAL, weave_stage_ns(t_entry, t_return));
	}
	mc->weave.stage_last_return_ns = t_return;

	if (!comp_weave_stage_due(st, t_return, WEAVE_STAGE_LOG_PERIOD_NS)) {
		return;
	}
	struct comp_weave_stage_summary s;
	comp_weave_stage_take(st, t_return, &s);
	if (s.weaves == 0 && s.refused == 0) {
		return;
	}
#define WSF "%.2f/%.2f/%.2f"
#define WSA(i) s.stage[i].p50_ns / 1e6, s.stage[i].p95_ns / 1e6, s.stage[i].max_ns / 1e6
	U_LOG_W("weave stages (5 s): weaves %u (%.1f/s) refused %u | p50/p95/max ms: gap " WSF " gpu_wait " WSF
	        " import " WSF " record " WSF " dp " WSF " submit " WSF " total " WSF
	        " | ipc/weave %.2f (pf %u fence %u submit %u) | tid %d nice %d%s",
	        s.weaves, s.window_ns != 0 ? s.weaves * 1e9 / (double)s.window_ns : 0.0, s.refused,
	        WSA(COMP_WEAVE_STAGE_GAP), WSA(COMP_WEAVE_STAGE_GPU_WAIT), WSA(COMP_WEAVE_STAGE_IMPORT),
	        WSA(COMP_WEAVE_STAGE_RECORD), WSA(COMP_WEAVE_STAGE_DP), WSA(COMP_WEAVE_STAGE_SUBMIT),
	        WSA(COMP_WEAVE_STAGE_TOTAL), s.ipc_per_weave, s.ipc[COMP_WEAVE_IPC_PRESENT_FEEDBACK],
	        s.ipc[COMP_WEAVE_IPC_ACQUIRE_FENCE], s.ipc[COMP_WEAVE_IPC_SUBMIT], (int)gettid(),
	        weave_thread_get_nice(), s.dropped != 0 ? " (window full: samples dropped)" : "");
#undef WSA
#undef WSF
}


/*
 *
 * Helpers.
 *
 */

/*!
 * Everything is RGBA8 UNORM end-to-end. AHardwareBuffer has no inherent sRGB
 * (see the note in vk_create_image_from_native), so the runtime-side pipeline
 * stays UNORM and the DP factory gets the same format so its render pass and
 * pipelines match the output framebuffer.
 */
#define WEAVE_VK_FORMAT VK_FORMAT_R8G8B8A8_UNORM

static struct vk_bundle *
weave_get_vk(struct multi_compositor *mc)
{
	if (mc == NULL || mc->msc == NULL || mc->msc->target_service == NULL) {
		return NULL;
	}
	return comp_target_service_get_vk(mc->msc->target_service);
}

/*!
 * Serializes the lazy creation of every client's weave engine lock.
 *
 * #1387 defect 1: this used to be `msc->list_and_timing_lock`, which made
 * @ref weave_ensure_mutex illegal to call from anything that already holds it
 * — and `render_per_session_clients_locked()` (`comp_multi_system.c`, the
 * per-session render path #1377 has to drive the satellite from) runs holding
 * exactly that lock, so the ensure would have self-deadlocked the render
 * thread. `os_mutex` is not recursive and the lock is one of the multi
 * module's outermost, so the fix is to stop borrowing it for a job that needs
 * no ordering with anything: a file-static LEAF mutex whose only critical
 * section is the two stores below. It is never held while any other lock is
 * taken, so @ref weave_ensure_mutex is now safe to call under ANY caller's
 * lock, including `list_and_timing_lock` and `mc->weave.mutex` itself.
 *
 * (Publication still needs a lock: the ensure runs on IPC handler threads
 * while `android_window_transition_locked()` reads `mutex_initialized` from
 * the IPC 20 Hz main loop.)
 */
static pthread_mutex_t g_weave_mutex_init_lock = PTHREAD_MUTEX_INITIALIZER;

/*!
 * Lazily create the per-client engine lock (multi_compositor is zero-alloced).
 *
 * Callable with any other lock held — see @ref g_weave_mutex_init_lock.
 */
static void
weave_ensure_mutex(struct multi_compositor *mc)
{
	pthread_mutex_lock(&g_weave_mutex_init_lock);
	if (!mc->weave.mutex_initialized) {
		os_mutex_init(&mc->weave.mutex);
		mc->weave.mutex_initialized = true;
	}
	pthread_mutex_unlock(&g_weave_mutex_init_lock);
}

//! The swapchain-create-info shape the AHB helpers speak, for one 2D RGBA8 image.
static struct xrt_swapchain_create_info
weave_sci(uint32_t w, uint32_t h, enum xrt_swapchain_usage_bits bits)
{
	struct xrt_swapchain_create_info info = {
	    .create = 0,
	    .bits = bits,
	    .format = WEAVE_VK_FORMAT,
	    .sample_count = 1,
	    .width = w,
	    .height = h,
	    .face_count = 1,
	    .array_size = 1,
	    .mip_count = 1,
	};
	return info;
}

/*!
 * Import an AHardwareBuffer the caller owns into a VkImage (+ full-image view).
 *
 * @p ahb is BORROWED — we take our own reference for the cache, and hand a
 * second one to @ref vk_create_image_from_native, which consumes it (the Android
 * branch unrefs after the import has added the driver's own reference).
 */
static bool
weave_import_ahb(struct vk_bundle *vk,
                 void *ahb,
                 enum xrt_swapchain_usage_bits bits,
                 VkImage *out_image,
                 VkDeviceMemory *out_memory,
                 VkImageView *out_view,
                 uint32_t *out_w,
                 uint32_t *out_h,
                 const char *what)
{
	AHardwareBuffer_Desc desc = {0};
	AHardwareBuffer_describe((AHardwareBuffer *)ahb, &desc);
	if (desc.width == 0 || desc.height == 0) {
		U_LOG_E("weave(#1036): %s AHardwareBuffer has zero dimensions", what);
		return false;
	}

	struct xrt_swapchain_create_info info = weave_sci(desc.width, desc.height, bits);

	// vk_create_image_from_native consumes the handle it is given (Android:
	// unref after the import took its own reference), so hand it a ref we can
	// afford to lose. The caller's ref stays with the cache.
	xrt_graphics_buffer_handle_t consumed = u_graphics_buffer_ref((xrt_graphics_buffer_handle_t)ahb);
	if (!xrt_graphics_buffer_is_valid(consumed)) {
		U_LOG_E("weave(#1036): %s AHardwareBuffer ref failed", what);
		return false;
	}
	struct xrt_image_native image_native = {
	    .handle = consumed,
	    .size = 0,
	    .use_dedicated_allocation = true,
	};

	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkResult ret = vk_create_image_from_native(vk, &info, &image_native, &image, &memory);
	// On any outcome the helper owns what it was handed; clean up if it did not.
	u_graphics_buffer_unref(&image_native.handle);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vk_create_image_from_native(%s) failed: %s", what, vk_result_string(ret));
		return false;
	}

	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	VkImageView view = VK_NULL_HANDLE;
	ret = vk_create_view(vk, image, VK_IMAGE_VIEW_TYPE_2D, WEAVE_VK_FORMAT, range, &view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vk_create_view(%s) failed: %s", what, vk_result_string(ret));
		vk->vkFreeMemory(vk->device, memory, NULL);
		vk->vkDestroyImage(vk->device, image, NULL);
		return false;
	}

	*out_image = image;
	*out_memory = memory;
	*out_view = view;
	*out_w = desc.width;
	*out_h = desc.height;
	return true;
}

/*
 * AHardwareBuffer identity across IPC (#1865).
 *
 * Every AHardwareBuffer_recvHandleFromUnixSocket() wraps the received native
 * handle in a NEW GraphicBuffer, so the AHardwareBuffer * the IPC receive hands
 * us is different on every submit even when the caller re-sends the same
 * buffer — and since the cache holds the previous reference, the new pointer can
 * never alias it. Keyed by pointer, both caches below therefore missed on every
 * frame: the input and the v4 overlay were released and re-imported (Vulkan
 * AHB import + memory + view) per submit, and the overlay path logged a WARN
 * each time.
 *
 * AHardwareBuffer_getId() returns a system-wide id that is stable across
 * processes for the lifetime of the allocation, which is the right key. It is
 * API 31; the runtime's minSdk is 29, so it is resolved at run time. Where it is
 * missing the key falls back to the pointer, i.e. the old behaviour.
 */
typedef int (*weave_pfn_ahb_get_id)(const AHardwareBuffer *buffer, uint64_t *out_id);
static weave_pfn_ahb_get_id weave_ahb_get_id_fn;
static pthread_once_t weave_ahb_get_id_once = PTHREAD_ONCE_INIT;

static void
weave_resolve_ahb_get_id(void)
{
	weave_ahb_get_id_fn = (weave_pfn_ahb_get_id)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getId");
	U_LOG_W("weave(#1865): AHardwareBuffer_getId %s — import caches keyed by %s",
	        weave_ahb_get_id_fn != NULL ? "available" : "unavailable (API < 31)",
	        weave_ahb_get_id_fn != NULL ? "buffer id" : "pointer only");
}

//! System-wide buffer id, or 0 when unknown.
static uint64_t
weave_ahb_id(const void *ahb)
{
	pthread_once(&weave_ahb_get_id_once, weave_resolve_ahb_get_id);
	uint64_t id = 0;
	if (ahb == NULL || weave_ahb_get_id_fn == NULL ||
	    weave_ahb_get_id_fn((const AHardwareBuffer *)ahb, &id) != 0) {
		return 0;
	}
	return id;
}

//! Does the incoming buffer name the buffer behind the cached import?
static bool
weave_ahb_matches(const void *cached, uint64_t cached_id, const void *incoming, uint64_t incoming_id)
{
	if (cached == NULL || incoming == NULL) {
		return false;
	}
	return cached == incoming || (cached_id != 0 && cached_id == incoming_id);
}

static void
weave_release_input(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (mc->weave.in_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, mc->weave.in_view, NULL);
		mc->weave.in_view = VK_NULL_HANDLE;
	}
	if (mc->weave.in_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, mc->weave.in_image, NULL);
		mc->weave.in_image = VK_NULL_HANDLE;
	}
	if (mc->weave.in_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, mc->weave.in_memory, NULL);
		mc->weave.in_memory = VK_NULL_HANDLE;
	}
	if (mc->weave.in_ahb != NULL) {
		xrt_graphics_buffer_handle_t h = (xrt_graphics_buffer_handle_t)mc->weave.in_ahb;
		u_graphics_buffer_unref(&h);
		mc->weave.in_ahb = NULL;
	}
	mc->weave.in_ahb_id = 0;
	mc->weave.in_w = 0;
	mc->weave.in_h = 0;
}

static void
weave_release_overlay(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (mc->weave.overlay_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, mc->weave.overlay_view, NULL);
		mc->weave.overlay_view = VK_NULL_HANDLE;
	}
	if (mc->weave.overlay_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, mc->weave.overlay_image, NULL);
		mc->weave.overlay_image = VK_NULL_HANDLE;
	}
	if (mc->weave.overlay_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, mc->weave.overlay_memory, NULL);
		mc->weave.overlay_memory = VK_NULL_HANDLE;
	}
	if (mc->weave.overlay_ahb != NULL) {
		xrt_graphics_buffer_handle_t h = (xrt_graphics_buffer_handle_t)mc->weave.overlay_ahb;
		u_graphics_buffer_unref(&h);
		mc->weave.overlay_ahb = NULL;
	}
	mc->weave.overlay_ahb_id = 0;
	mc->weave.overlay_w = 0;
	mc->weave.overlay_h = 0;
}

//! Plain device-local image + view (the SBS scratch atlas / the v6 crop staging).
static bool
weave_create_local(struct vk_bundle *vk,
                   uint32_t w,
                   uint32_t h,
                   VkImage *out_image,
                   VkDeviceMemory *out_memory,
                   VkImageView *out_view)
{
	VkExtent2D extent = {.width = w, .height = h};
	// COLOR_ATTACHMENT: the rect-scoped un-squeeze draws into the SBS scratch.
	// TRANSFER_SRC: the #2501 capture reads the DP input back.
	VkResult ret = vk_create_image_simple(vk, extent, WEAVE_VK_FORMAT,
	                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
	                                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                                      out_memory, out_image);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vk_create_image_simple(%ux%u) failed: %s", w, h, vk_result_string(ret));
		return false;
	}

	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	ret = vk_create_view(vk, *out_image, VK_IMAGE_VIEW_TYPE_2D, WEAVE_VK_FORMAT, range, out_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vk_create_view(local) failed: %s", vk_result_string(ret));
		return false;
	}
	return true;
}

static void
weave_release_local(struct vk_bundle *vk, VkImage *image, VkDeviceMemory *memory, VkImageView *view)
{
	if (*view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, *view, NULL);
		*view = VK_NULL_HANDLE;
	}
	if (*image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, *image, NULL);
		*image = VK_NULL_HANDLE;
	}
	if (*memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, *memory, NULL);
		*memory = VK_NULL_HANDLE;
	}
}

/*!
 * Per-eye un-squeeze staging (struct comp_multi_weave_eye_stage): free one
 * slot's image. The caller guarantees no in-flight GPU work still reads it.
 */
static void
weave_eye_stage_release(struct vk_bundle *vk, struct comp_multi_weave_eye_stage *s)
{
	if (s->image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, s->image, NULL);
		s->image = VK_NULL_HANDLE;
	}
	if (s->memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, s->memory, NULL);
		s->memory = VK_NULL_HANDLE;
	}
	s->w = 0;
	s->h = 0;
	s->format = VK_FORMAT_UNDEFINED;
}

static void
weave_eye_stage_release_all(struct vk_bundle *vk, struct multi_compositor *mc)
{
	for (uint32_t i = 0; i < COMP_MULTI_WEAVE_EYE_STAGE_SLOTS; i++) {
		weave_eye_stage_release(vk, &mc->weave.eye_stage[i][0]);
		weave_eye_stage_release(vk, &mc->weave.eye_stage[i][1]);
	}
}

/*!
 * The staging image of rect @p slot / @p eye, EXACTLY @p w x @p h in @p format,
 * (re)allocated only when one of those changes (rects are stable frame to frame,
 * so steady state allocates nothing). VK_NULL_HANDLE on failure: the caller then
 * stretches straight out of the input (the pre-fix, edge-bleeding path) rather
 * than drop the rect. Called while recording, before this frame's first use.
 */
static VkImage
weave_eye_stage_get(struct vk_bundle *vk,
                    struct multi_compositor *mc,
                    uint32_t slot,
                    uint32_t eye,
                    uint32_t w,
                    uint32_t h,
                    VkFormat format)
{
	if (slot >= COMP_MULTI_WEAVE_EYE_STAGE_SLOTS || eye > 1 || w == 0 || h == 0) {
		return VK_NULL_HANDLE;
	}
	struct comp_multi_weave_eye_stage *s = &mc->weave.eye_stage[slot][eye];
	if (s->image != VK_NULL_HANDLE && s->w == w && s->h == h && s->format == format) {
		return s->image;
	}
	if (s->image != VK_NULL_HANDLE) {
		// A resized rect (rare): an earlier submit whose fence wait timed out may
		// still read the old image — never free it under the GPU.
		vk_queue_lock(vk->main_queue);
		vk->vkQueueWaitIdle(vk->main_queue->queue);
		vk_queue_unlock(vk->main_queue);
		weave_eye_stage_release(vk, s);
	}

	VkExtent2D extent = {.width = w, .height = h};
	VkResult ret = vk_create_image_simple(vk, extent, format,
	                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	                                      &s->memory, &s->image);
	if (ret != VK_SUCCESS) {
		s->image = VK_NULL_HANDLE;
		s->memory = VK_NULL_HANDLE;
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_E(
			    "weave(#1036): eye staging vk_create_image_simple(%ux%u) failed: %s — "
			    "stretching from the input (edge bleed)",
			    w, h, vk_result_string(ret));
		}
		return VK_NULL_HANDLE;
	}
	s->w = w;
	s->h = h;
	s->format = format;
	return s->image;
}

static void
weave_release_scratch(struct vk_bundle *vk, struct multi_compositor *mc)
{
	weave_eye_stage_release_all(vk, mc);
	if (mc->weave.sbs_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, mc->weave.sbs_fb, NULL);
		mc->weave.sbs_fb = VK_NULL_HANDLE;
	}
	mc->weave.sbs_dirty_count = 0;
	mc->weave.sbs_dirty_full = true;
	weave_release_local(vk, &mc->weave.sbs_image, &mc->weave.sbs_memory, &mc->weave.sbs_view);
	mc->weave.sbs_w = 0;
	mc->weave.sbs_h = 0;
}

static void
weave_release_crop(struct vk_bundle *vk, struct multi_compositor *mc)
{
	weave_release_local(vk, &mc->weave.crop_image, &mc->weave.crop_memory, &mc->weave.crop_view);
	mc->weave.crop_w = 0;
	mc->weave.crop_h = 0;
}

/*!
 * Rect-scoped batch weave (the Android browser perf audit, 2026-10-11): the
 * runtime's per-frame GPU cost was proportional to WINDOW pixels — a whole
 * 2 x window SBS clear every frame plus a staging copy + blit per eye — while
 * the content is a few element rects. `debug.dxr.weave_rect_scoped` = 0 restores
 * the full-clear + copy/blit path (read once per client, logged once).
 */
static bool
weave_rect_scoped_wanted(struct multi_compositor *mc)
{
	if (!mc->weave.rect_scoped_checked) {
		char value[PROP_VALUE_MAX] = {0};
		const bool set = __system_property_get("debug.dxr.weave_rect_scoped", value) > 0 && value[0] != '\0';
		mc->weave.rect_scoped = !(set && value[0] == '0');
		mc->weave.rect_scoped_checked = true;
		U_LOG_W("weave(#1036): rect-scoped weave %s (debug.dxr.weave_rect_scoped=%s)",
		        mc->weave.rect_scoped ? "ON: clear only vacated rects, one clamped draw per eye"
		                              : "OFF: full SBS clear + per-eye staging copy/blit",
		        set ? value : "unset");
	}
	return mc->weave.rect_scoped && !mc->weave.unsqueeze_failed;
}

/*!
 * The clamped-copy pipeline + the SBS scratch framebuffer for it, created on
 * first use / after the scratch is reallocated. false = stay on the copy+blit
 * path for this frame (and for good, if the pipeline itself failed).
 */
static bool
weave_unsqueeze_ready(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (!mc->weave.unsqueeze_initialized) {
		if (!vk_local2d_composite_init(&mc->weave.unsqueeze, vk, WEAVE_VK_FORMAT, WEAVE_VK_FORMAT) ||
		    !vk_local2d_composite_init_clamped_copy(&mc->weave.unsqueeze, vk)) {
			vk_local2d_composite_fini(&mc->weave.unsqueeze, vk);
			mc->weave.unsqueeze_failed = true;
			U_LOG_E("weave(#1036): rect-scoped un-squeeze pipeline init failed — copy+blit path");
			return false;
		}
		mc->weave.unsqueeze_initialized = true;
	}
	if (mc->weave.sbs_fb == VK_NULL_HANDLE) {
		if (mc->weave.sbs_view == VK_NULL_HANDLE) {
			return false;
		}
		VkFramebufferCreateInfo fb_ci = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = mc->weave.unsqueeze.flatten_rp,
		    .attachmentCount = 1,
		    .pAttachments = &mc->weave.sbs_view,
		    .width = mc->weave.sbs_w,
		    .height = mc->weave.sbs_h,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &mc->weave.sbs_fb) != VK_SUCCESS) {
			mc->weave.sbs_fb = VK_NULL_HANDLE;
			U_LOG_E("weave(#1036): SBS scratch framebuffer failed — copy+blit path");
			return false;
		}
	}
	return true;
}

/*!
 * @p a minus the union of @p b[0..nb): appends up to 4 pieces per subtraction
 * step to @p out (capacity @p cap). Returns the count, or UINT32_MAX when the
 * result does not fit (the caller then clears the whole image).
 */
static uint32_t
weave_rect_subtract(VkRect2D a, const VkRect2D *b, uint32_t nb, VkRect2D *out, uint32_t cap)
{
	VkRect2D work[64];
	uint32_t n = 0;
	work[n++] = a;
	for (uint32_t j = 0; j < nb && n > 0; j++) {
		const int32_t bx0 = b[j].offset.x, by0 = b[j].offset.y;
		const int32_t bx1 = bx0 + (int32_t)b[j].extent.width, by1 = by0 + (int32_t)b[j].extent.height;
		VkRect2D next[64];
		uint32_t m = 0;
		for (uint32_t i = 0; i < n; i++) {
			const int32_t ax0 = work[i].offset.x, ay0 = work[i].offset.y;
			const int32_t ax1 = ax0 + (int32_t)work[i].extent.width;
			const int32_t ay1 = ay0 + (int32_t)work[i].extent.height;
			if (bx1 <= ax0 || bx0 >= ax1 || by1 <= ay0 || by0 >= ay1) { // disjoint
				if (m >= 64) {
					return UINT32_MAX;
				}
				next[m++] = work[i];
				continue;
			}
			const int32_t ix0 = bx0 > ax0 ? bx0 : ax0, ix1 = bx1 < ax1 ? bx1 : ax1;
			const int32_t iy0 = by0 > ay0 ? by0 : ay0, iy1 = by1 < ay1 ? by1 : ay1;
			// Top band, bottom band (full width), left + right of the overlap row.
			const VkRect2D pieces[4] = {
			    {{ax0, ay0}, {(uint32_t)(ax1 - ax0), (uint32_t)(iy0 - ay0)}},
			    {{ax0, iy1}, {(uint32_t)(ax1 - ax0), (uint32_t)(ay1 - iy1)}},
			    {{ax0, iy0}, {(uint32_t)(ix0 - ax0), (uint32_t)(iy1 - iy0)}},
			    {{ix1, iy0}, {(uint32_t)(ax1 - ix1), (uint32_t)(iy1 - iy0)}},
			};
			for (uint32_t k = 0; k < 4; k++) {
				if (pieces[k].extent.width == 0 || pieces[k].extent.height == 0) {
					continue;
				}
				if (m >= 64) {
					return UINT32_MAX;
				}
				next[m++] = pieces[k];
			}
		}
		memcpy(work, next, sizeof(VkRect2D) * m);
		n = m;
	}
	if (n > cap) {
		return UINT32_MAX;
	}
	memcpy(out, work, sizeof(VkRect2D) * n);
	return n;
}

/*!
 * AHardwareBuffer-backed output image + view + framebuffer. The buffer is
 * allocated by the runtime and kept referenced for the client's lifetime; each
 * weave_get_output hands the caller its own reference.
 */
static bool
weave_create_output(struct vk_bundle *vk, struct multi_compositor *mc, uint32_t w, uint32_t h)
{
	struct xrt_swapchain_create_info info =
	    weave_sci(w, h, XRT_SWAPCHAIN_USAGE_COLOR | XRT_SWAPCHAIN_USAGE_SAMPLED);

	xrt_graphics_buffer_handle_t ahb = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	if (ahardwarebuffer_image_allocate(&info, &ahb) != XRT_SUCCESS) {
		U_LOG_E("weave(#1036): output AHardwareBuffer_allocate(%ux%u) failed", w, h);
		return false;
	}

	// The VkImage adds TRANSFER_SRC (the satellite present blits from it, the
	// #2501 capture reads it back); no AHardwareBuffer usage bit is needed for it.
	if (!weave_import_ahb(vk, (void *)ahb, info.bits | XRT_SWAPCHAIN_USAGE_TRANSFER_SRC, &mc->weave.out_image,
	                      &mc->weave.out_memory, &mc->weave.out_view, &mc->weave.out_w, &mc->weave.out_h,
	                      "output")) {
		u_graphics_buffer_unref(&ahb);
		return false;
	}
	mc->weave.out_ahb = (void *)ahb; // keep the runtime's reference

	VkFramebufferCreateInfo fb_ci = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = mc->weave.render_pass,
	    .attachmentCount = 1,
	    .pAttachments = &mc->weave.out_view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &mc->weave.out_fb) != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vkCreateFramebuffer(output) failed");
		return false;
	}
	return true;
}

static void
weave_release_output(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (mc->weave.out_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, mc->weave.out_fb, NULL);
		mc->weave.out_fb = VK_NULL_HANDLE;
	}
	if (mc->weave.out_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, mc->weave.out_view, NULL);
		mc->weave.out_view = VK_NULL_HANDLE;
	}
	if (mc->weave.out_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, mc->weave.out_image, NULL);
		mc->weave.out_image = VK_NULL_HANDLE;
	}
	if (mc->weave.out_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, mc->weave.out_memory, NULL);
		mc->weave.out_memory = VK_NULL_HANDLE;
	}
	if (mc->weave.out_ahb != NULL) {
		xrt_graphics_buffer_handle_t h = (xrt_graphics_buffer_handle_t)mc->weave.out_ahb;
		u_graphics_buffer_unref(&h);
		mc->weave.out_ahb = NULL;
	}
	mc->weave.out_w = 0;
	mc->weave.out_h = 0;
	mc->weave.out_layout = VK_IMAGE_LAYOUT_UNDEFINED; // #1387: a fresh import starts undefined
}

//! Marshalling shim: the vendor DP's async init must start on a Looper thread.
struct weave_dp_factory_ctx
{
	xrt_dp_factory_vk_fn_t factory;
	void *vk_bundle;
	void *cmd_pool;
	struct xrt_display_processor **out_xdp;
	xrt_result_t result;
};

static void
weave_run_dp_factory_on_main_thread(void *data)
{
	struct weave_dp_factory_ctx *c = (struct weave_dp_factory_ctx *)data;
	c->result = c->factory(c->vk_bundle, c->cmd_pool, NULL /* window_handle */, (int32_t)WEAVE_VK_FORMAT,
	                       c->out_xdp);
}

/*!
 * Apply a HARDWARE 2D/3D request to the engine's own DP and, once the DP
 * confirmed a CHANGE, tell this client's session (#961: the event follows the
 * DP, never the bookkeeping). The Android twin of the desktop-Linux engine's
 * weave_apply_display_mode_locked. Call with mc->weave.mutex held and
 * mc->weave.dp non-NULL.
 *
 * The vendor call is cheap and thread-safe for the IPC thread: the CNSDK DP
 * only records the wish (an atomic) and its weave loop switches the backlight
 * on the next process_atlas, which is why the event carries the REQUESTED state
 * once the DP accepted it, never a read-back (logged as information only).
 *
 * A DP without a request_display_mode slot is mode-neutral (sim_display): the
 * request counts as accepted. A DP that HAS the slot and returns false rejected
 * it — nothing is recorded or reported, so the session never believes in a
 * panel state the hardware did not reach.
 */
static bool
weave_apply_display_mode_locked(struct multi_compositor *mc, bool want_3d, const char *why)
{
	struct xrt_display_processor *dp = mc->weave.dp;
	const bool has_slot = XRT_DP_HAS_SLOT(dp, request_display_mode) && dp->request_display_mode != NULL;
	const bool accepted = has_slot ? xrt_display_processor_request_display_mode(dp, want_3d) : true;
	if (!accepted) {
		U_LOG_W(
		    "weave(#1036): the display processor REJECTED hardware %s (%s) — panel state unchanged, no "
		    "event sent",
		    want_3d ? "3D" : "2D", why);
		return false;
	}

	const bool prev_3d = !mc->weave.hw_2d_confirmed;
	mc->weave.hw_2d_confirmed = !want_3d;
	if (prev_3d == want_3d) {
		return true; // already there as far as THIS client knows: silent, no event
	}

	// One WARN per transition (a human-rate event: a page's 2D/3D toggle).
	bool panel_3d = false;
	const bool have_readback = xrt_display_processor_get_hardware_3d_state(dp, &panel_3d);
	U_LOG_W("weave(#1036): hardware %s -> %s (%s) on the weave engine's display processor (%s); DP readback: %s",
	        prev_3d ? "3D" : "2D", want_3d ? "3D" : "2D", why,
	        has_slot ? "request_display_mode accepted" : "mode-neutral DP, nothing to switch",
	        have_readback ? (panel_3d ? "3D (may lag — the backlight switches on the next weave)"
	                                  : "2D (may lag — the backlight switches on the next weave)")
	                      : "none (the DP has no get_hardware_3d_state)");

	union xrt_session_event xse = {0};
	xse.hardware_display_state_change.type = XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE;
	xse.hardware_display_state_change.hardware_display_3d = want_3d;
	const xrt_result_t xret = multi_compositor_push_event(mc, &xse);
	if (xret != XRT_SUCCESS) {
		U_LOG_W("weave(#1036): could not push the hardware-state event to the session: %d", xret);
	}
	return true;
}

/*!
 * One-time engine bring-up: command pool + buffer, fence, render pass
 * (compatible with the DP's own — same single RGBA8 color attachment), and the
 * DP instance from the plug-in's Vulkan factory.
 */
/*!
 * `debug.dxr.weave_frames` (1..COMP_MULTI_WEAVE_ANDROID_MAX_FRAMES, default 1):
 * how many v20 submits the engine may have on the GPU at once, i.e. how far
 * ahead of the GPU the caller's submit thread may run. 1 (the default): every
 * v20 submit CPU-waits the previous weave before recording, which holds the
 * caller's thread for about one GPU frame whenever the GPU is the bottleneck.
 * 2 (opt-in) removes that wait but puts a frame of content latency between the
 * caller's render and scan-out, and gains no frame rate when the GPU is the
 * bottleneck, so it only pays off for a caller limited by the submit wait
 * itself. Pair it with v21 present feedback so the weave's scan-out target
 * follows the extra frame. Read once per process at engine bring-up; only
 * callers that chain the v20 release fence ever have more than one frame
 * pending.
 */
static uint32_t
weave_frames_wanted(void)
{
	static int cached = -1; // benign race: every reader computes the same value
	if (cached < 0) {
		char value[PROP_VALUE_MAX] = {0};
		int n = 1;
		if (__system_property_get("debug.dxr.weave_frames", value) > 0) {
			const long v = strtol(value, NULL, 10);
			if (v >= 1 && v <= COMP_MULTI_WEAVE_ANDROID_MAX_FRAMES) {
				n = (int)v;
			}
		}
		cached = n;
		U_LOG_W("weave(#1036): %d v20 frame(s) in flight (debug.dxr.weave_frames=%s)", n,
		        value[0] != '\0' ? value : "<unset>");
	}
	return (uint32_t)cached;
}

static bool
weave_ensure_engine(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (mc->weave.engine_initialized) {
		return true;
	}
	if (mc->weave.engine_failed) {
		return false; // one-shot: don't re-run a hopeless bring-up every frame
	}
	mc->weave.engine_failed = true; // cleared on success below

	VkCommandPoolCreateInfo pool_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .queueFamilyIndex = vk->main_queue->family_index,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
	};
	if (vk->vkCreateCommandPool(vk->device, &pool_info, NULL, &mc->weave.cmd_pool) != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vkCreateCommandPool failed");
		return false;
	}
	VkCommandBufferAllocateInfo cb_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = mc->weave.cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	mc->weave.frame_count = weave_frames_wanted();
	mc->weave.frame_next = 0;
	for (uint32_t i = 0; i < mc->weave.frame_count; i++) {
		struct comp_multi_weave_android_frame *fr = &mc->weave.frames[i];
		if (vk->vkAllocateCommandBuffers(vk->device, &cb_info, &fr->cmd_post) != VK_SUCCESS) {
			U_LOG_E("weave(#1036): vkAllocateCommandBuffers (post, frame %u) failed", i);
			return false;
		}
		if (vk->vkAllocateCommandBuffers(vk->device, &cb_info, &fr->cmd) != VK_SUCCESS) {
			U_LOG_E("weave(#1036): vkAllocateCommandBuffers (frame %u) failed", i);
			return false;
		}
		if (vk->vkCreateFence(vk->device, &fence_info, NULL, &fr->fence) != VK_SUCCESS) {
			U_LOG_E("weave(#1036): vkCreateFence (frame %u) failed", i);
			return false;
		}
		fr->fence_pending = false;
	}

	// Render pass the output framebuffer is created against. Compatibility with
	// the DP's internal render pass only needs matching attachment count /
	// format / samples (load-store ops and layouts don't participate).
	VkAttachmentDescription color_attachment = {
	    .format = WEAVE_VK_FORMAT,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
	    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkAttachmentReference color_ref = {.attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkSubpassDescription subpass = {
	    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	    .colorAttachmentCount = 1,
	    .pColorAttachments = &color_ref,
	};
	VkRenderPassCreateInfo rp_info = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &color_attachment,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	};
	if (vk->vkCreateRenderPass(vk->device, &rp_info, NULL, &mc->weave.render_pass) != VK_SUCCESS) {
		U_LOG_E("weave(#1036): vkCreateRenderPass failed");
		return false;
	}

	// The DP that weaves. Same Vulkan plug-in factory the per-session Android
	// render path drives; the vendor DP takes no window (pure offscreen weaver)
	// and renders into whatever we hand it via set_target_color_view. Its async
	// init must be kicked off from a Looper-bearing thread, and we are on an IPC
	// handler thread — so hop to the service main thread (#510 M2).
	// One DP by design (#2218 item 6 audit): an Android device has one panel;
	// per-screen weaving is the desktop-Linux engine's (comp_multi_weave_linux.c).
	xrt_dp_factory_vk_fn_t factory = (xrt_dp_factory_vk_fn_t)mc->msc->base.info.dp_factory_vk;
	if (factory == NULL) {
		U_LOG_E("weave(#1036): no Vulkan DP factory — cannot weave");
		return false;
	}
	struct weave_dp_factory_ctx ctx = {
	    .factory = factory,
	    .vk_bundle = vk,
	    .cmd_pool = (void *)(uintptr_t)mc->weave.cmd_pool,
	    .out_xdp = &mc->weave.dp,
	    .result = XRT_SUCCESS,
	};
	android_run_on_main_thread_blocking(weave_run_dp_factory_on_main_thread, &ctx);
	if (ctx.result != XRT_SUCCESS || mc->weave.dp == NULL) {
		U_LOG_E("weave(#1036): Vulkan DP factory failed: %d", ctx.result);
		return false;
	}

	mc->weave.engine_initialized = true;
	mc->weave.engine_failed = false;
	U_LOG_W(
	    "weave(#1036): Android weave engine initialized (RGBA8, AHardwareBuffer; up to %u v20 frame(s) "
	    "in flight, debug.dxr.weave_frames)",
	    mc->weave.frame_count);
	if (mc->weave.eye_tracking_mode_plus1 != 0) {
		const uint32_t mode = mc->weave.eye_tracking_mode_plus1 - 1;
		xrt_display_processor_set_eye_tracking_mode(mc->weave.dp, mode);
		U_LOG_W("weave(#1036): eye-tracking mode %u applied at engine bring-up", mode);
	}
	if (mc->weave.display_mode_requested) {
		// A hardware request arrived before the DP existed: apply the standing
		// wish now. Only when the client asked — one that never did keeps the
		// DP's own default, as before. Runs under mc->weave.mutex (submit path).
		(void)weave_apply_display_mode_locked(mc, mc->hardware_display_3d,
		                                      "deferred request, applied at engine bring-up");
	}
	return true;
}

void
comp_multi_weave_android_set_eye_tracking_mode(struct multi_compositor *mc, uint32_t mode)
{
	mc->weave.eye_tracking_mode_plus1 = mode + 1;
	if (mc->weave.dp != NULL) {
		xrt_display_processor_set_eye_tracking_mode(mc->weave.dp, mode);
	}
	U_LOG_W("weave(#1036): eye-tracking mode %u requested (%s)", mode,
	        mc->weave.dp != NULL ? "applied to the weave DP" : "held until the engine is up");
}

bool
comp_multi_weave_android_request_display_mode(struct multi_compositor *mc, bool enable_3d)
{
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	mc->hardware_display_3d = enable_3d; // the standing wish
	bool ok = true;
	if (mc->weave.dp != NULL) {
		ok = weave_apply_display_mode_locked(mc, enable_3d, "xrRequestDisplayModeDXR");
	} else {
		mc->weave.display_mode_requested = true;
		U_LOG_W(
		    "weave(#1036): hardware %s requested before the weave engine exists — recorded, applied when "
		    "the engine comes up",
		    enable_3d ? "3D" : "2D");
	}
	os_mutex_unlock(&mc->weave.mutex);
	return ok;
}


/*
 *
 * sync_file weave (XR_DXR_weave v20).
 *
 * The caller's acquire sync_file is imported (temporarily) into a binary
 * semaphore and waited by the first batch that reads the input; the final batch
 * signals an exportable semaphore whose SYNC_FD export is the caller's release
 * fence, and the submit then returns without the CPU vkWaitForFences.
 *
 * Frame ring: each submit records into its own slot (command buffers, fence,
 * the four semaphores below, a descriptor pool in each local2d helper), round-
 * robin over `debug.dxr.weave_frames` slots, and waits only that slot's fence
 * — the submit frame_count back — before reusing it. With a single slot the
 * next submit waited the previous weave's fence before recording anything,
 * which held the caller's thread for about one GPU frame whenever the GPU was
 * the bottleneck, so only one frame was ever in flight. The images every slot
 * shares (input, overlay, scratch, output) need no slot of their own: the
 * caller's acquire fence for frame N+1 also covers its read of frame N's woven
 * output, which cannot start before frame N's release fence, so the GPU work
 * of consecutive weaves never overlaps. Re-importing an input or overlay
 * (a new buffer id) waits every slot first.
 *
 * A
 * self-submitting DP (CNSDK) sits between the two runtime batches, so it must
 * join the chain through set_weave_sync: pre_sem (runtime -> DP) and dp_sem
 * (DP -> runtime). Every path that cannot honour the chain falls back to the
 * v9 behaviour for that frame — acquire CPU-polled, synchronous completion,
 * release -1 — which is always correct, only slower.
 *
 */

//! Decisions, for the WARN-on-change log (never per frame).
enum weave_sync_mode
{
	WEAVE_SYNC_MODE_NONE = 0,
	WEAVE_SYNC_MODE_GPU_RECORDING_DP,     //!< one batch: wait acquire, signal release
	WEAVE_SYNC_MODE_GPU_DP_CHAIN,         //!< pre -> DP (set_weave_sync) -> post
	WEAVE_SYNC_MODE_FALLBACK_KILLSWITCH,  //!< debug.dxr.weave_sync_fd=0
	WEAVE_SYNC_MODE_FALLBACK_NO_SYNC_FD,  //!< device cannot move SYNC_FD semaphores
	WEAVE_SYNC_MODE_FALLBACK_SATELLITE,   //!< #1277 satellite presents after the fence
	WEAVE_SYNC_MODE_FALLBACK_NO_SPLIT,    //!< self-submitting DP with DXR_ANDROID_WEAVE_SPLIT=0
	WEAVE_SYNC_MODE_FALLBACK_DP_DECLINED, //!< DP lacks / declined set_weave_sync
};

static const char *
weave_sync_mode_str(enum weave_sync_mode m)
{
	switch (m) {
	case WEAVE_SYNC_MODE_GPU_RECORDING_DP:
		return "GPU chain (recording DP: one batch waits acquire, signals release)";
	case WEAVE_SYNC_MODE_GPU_DP_CHAIN: return "GPU chain (self-submitting DP took set_weave_sync)";
	case WEAVE_SYNC_MODE_FALLBACK_KILLSWITCH: return "FALLBACK: debug.dxr.weave_sync_fd=0 (CPU waits, release -1)";
	case WEAVE_SYNC_MODE_FALLBACK_NO_SYNC_FD:
		return "FALLBACK: device has no SYNC_FD semaphores (CPU waits, release -1)";
	case WEAVE_SYNC_MODE_FALLBACK_SATELLITE: return "FALLBACK: weave satellite presents (CPU waits, release -1)";
	case WEAVE_SYNC_MODE_FALLBACK_NO_SPLIT:
		return "FALLBACK: self-submitting DP without the split submit (CPU waits, release -1)";
	case WEAVE_SYNC_MODE_FALLBACK_DP_DECLINED:
		return "FALLBACK: DP lacks set_weave_sync or declined it (CPU waits, release -1)";
	default: return "none";
	}
}

static void
weave_sync_log_mode(struct multi_compositor *mc, enum weave_sync_mode m)
{
	if (mc->weave.sync_last_mode != (uint8_t)m) {
		mc->weave.sync_last_mode = (uint8_t)m;
		U_LOG_W("weave v20 sync_file: %s", weave_sync_mode_str(m));
	}
}

/*!
 * `debug.dxr.weave_sync_fd` (default 1): 0 ignores the chained sync structs —
 * the acquire fence is CPU-polled, completion is synchronous, the release fence
 * is -1. Read per request (a property lookup, no I/O) so it can be flipped
 * live for an A/B; logged on change.
 */
static bool
weave_sync_fd_enabled(void)
{
	static int last = -1;
	char value[PROP_VALUE_MAX] = {0};
	const bool off = __system_property_get("debug.dxr.weave_sync_fd", value) > 0 && value[0] == '0';
	const int now = off ? 0 : 1;
	if (now != last) {
		last = now;
		U_LOG_W("weave v20 sync_file: GPU chain %s (debug.dxr.weave_sync_fd=%s)", off ? "DISABLED" : "enabled",
		        value[0] != '\0' ? value : "<unset>");
	}
	return !off;
}

/*
 *
 * Present feedback (XR_DXR_weave v21) — #206 on the present-owner route.
 *
 * The in-process Vulkan compositor measures the weave->scanout residual by
 * correlating its own presentID with the driver's actualPresentTime, and
 * publishes it to the DP's set_predicted_scanout slot before each weave
 * (comp_vk_native_compositor.c, "#206"). This route never presents, so the
 * same quantity has to come from the caller: it reports "the frame you
 * returned fenceValue F for was presented at T", and comp_weave_pf pairs F
 * with the weave start stamped below, right before process_atlas.
 *
 */

/*!
 * `debug.dxr.weave_present_feedback` (default 1): 0 ignores the caller's
 * present feedback, so nothing is published and the DP keeps its own default
 * horizon (the pre-v21 frame). Read once per process, logged once.
 */
static bool
weave_present_feedback_enabled(void)
{
	static int cached = -1; // benign race: every reader computes the same value
	if (cached < 0) {
		char value[PROP_VALUE_MAX] = {0};
		const bool off =
		    __system_property_get("debug.dxr.weave_present_feedback", value) > 0 && value[0] == '0';
		cached = off ? 0 : 1;
		U_LOG_W("#206: weave present feedback (v21) %s (debug.dxr.weave_present_feedback=%s)",
		        off ? "IGNORED" : "enabled", value[0] != '\0' ? value : "<unset>");
	}
	return cached != 0;
}

/*!
 * `debug.dxr.weave_pf_grid` (default 1): 0 publishes the median residual for
 * every weave (the v21 behaviour before the grid) instead of the vsync this
 * weave is predicted to hit. Read per weave (a property lookup, no I/O) so it
 * can be flipped live for an A/B in one sitting; logged on change. Only
 * matters while `debug.dxr.weave_present_feedback` is on, and only for weaves
 * the queue-aware target does not decide: set `debug.dxr.weave_pf_queue` to 0
 * as well to publish the grid or the median for every weave.
 */
static bool
weave_pf_grid_enabled(void)
{
	// Process-wide and unsynchronised: it only decides when to log, so two
	// sessions racing on it at worst log the change twice.
	static int last = -1;
	char value[PROP_VALUE_MAX] = {0};
	const bool off = __system_property_get("debug.dxr.weave_pf_grid", value) > 0 && value[0] == '0';
	const int now = off ? 0 : 1;
	if (now != last) {
		last = now;
		U_LOG_W("#206: weave present feedback horizon = %s (debug.dxr.weave_pf_grid=%s)",
		        off ? "the MEDIAN residual for every weave" : "the vsync each weave is predicted to hit (grid)",
		        value[0] != '\0' ? value : "<unset>");
	}
	return !off;
}

/*!
 * `debug.dxr.weave_pf_queue` (default 1): publish the vsync this weave is
 * predicted to hit COUNTING THE FRAMES QUEUED BEFORE IT
 * (comp_weave_pf_predict_queue), falling back to what `debug.dxr.weave_pf_grid`
 * selects; 0 publishes only what that one selects. Read per weave like that one,
 * logged on change. Every predictor is scored on every weave whatever this says,
 * so it is not needed to compare them.
 */
static bool
weave_pf_queue_enabled(void)
{
	static int last = -1; // only decides when to log, see weave_pf_grid_enabled
	char value[PROP_VALUE_MAX] = {0};
	const bool on = !(__system_property_get("debug.dxr.weave_pf_queue", value) > 0 && value[0] == '0');
	const int now = on ? 1 : 0;
	if (now != last) {
		last = now;
		U_LOG_W(
		    "#206: weave present feedback horizon counts the frames queued before the weave: %s "
		    "(debug.dxr.weave_pf_queue=%s)",
		    on ? "YES" : "no", value[0] != '\0' ? value : "<unset>");
	}
	return on;
}

/*!
 * `debug.dxr.weave_pf_trace` (default 0): 1 writes one INFO line per 32 weaves
 * with each weave's start, what every predictor stated and where the frame
 * landed (comp_weave_pf_trace.h; replay with scripts/weave_pf_replay.sh). Read
 * per weave, logged on change.
 */
static bool
weave_pf_trace_enabled(void)
{
	static int last = 0; // off is the default: say nothing until it is switched on
	char value[PROP_VALUE_MAX] = {0};
	const bool on = __system_property_get("debug.dxr.weave_pf_trace", value) > 0 && value[0] == '1';
	const int now = on ? 1 : 0;
	if (now != last) {
		last = now;
		U_LOG_W("#206: per-weave prediction trace %s (debug.dxr.weave_pf_trace=%s)", on ? "ON" : "off",
		        value[0] != '\0' ? value : "<unset>");
	}
	return on;
}

//! Same bound, for the same reason, as the in-process route's publish site.
#define WEAVE_PF_HORIZON_MAX_NS (200ULL * U_TIME_1MS_IN_NS)
//! Period of the summary line.
#define WEAVE_PF_LOG_PERIOD_NS (5ULL * U_TIME_1S_IN_NS)

/*!
 * Publish the horizon for the weave that starts at @p weave_start_ns. Call
 * with the weave mutex held, right before process_atlas. A session that never
 * reported touches nothing.
 *
 * The horizon is the vsync this weave is predicted to hit, minus its start:
 * the queue-aware target, else the grid's (comp_weave_pf_predict_grid), else the
 * median residual while the grid is not established.
 * `debug.dxr.weave_pf_queue=0` leaves the first out, `debug.dxr.weave_pf_grid=0`
 * the second.
 *
 * @param      joins_previous this submit belongs to the same presented frame as the last one
 * @param[out] out_all        what every predictor says for this weave, for the scores
 *
 * @return the scan-out time stated to the DP (absolute), 0 = nothing published;
 *         pass it to comp_weave_pf_record_weave so the report can check it.
 */
static uint64_t
weave_pf_publish(struct multi_compositor *mc,
                 uint64_t weave_start_ns,
                 bool joins_previous,
                 struct comp_weave_pf_statement *out_all)
{
	// v23: every frame's start counts for the caller's frame interval.
	if (!joins_previous) {
		comp_weave_ndt_note_frame(&mc->weave.pf_ndt, weave_start_ns);
	}
	U_ZERO(&mc->weave.pf_display);
	// The display's refresh as the platform reports it: a hint that divides a
	// period read at a caller's sub-rate back to the panel's (0 = unknown).
	comp_weave_pf_set_panel_period(&mc->weave.pf, mc->current_refresh_rate_hz > 0.0f
	                                                  ? (uint64_t)(1e9 / (double)mc->current_refresh_rate_hz)
	                                                  : 0);
	if (!mc->weave.pf_seen) {
		return 0;
	}
	enum comp_weave_pf_source source = COMP_WEAVE_PF_SOURCE_NONE;
	// 0 = unknown (no fresh report): the DP keeps its own heuristic.
	uint64_t horizon_ns = 0;
	const bool grid_on = weave_pf_grid_enabled();
	const bool queue_on = weave_pf_queue_enabled();
	*out_all = comp_weave_pf_state_all(&mc->weave.pf, weave_start_ns, weave_start_ns, joins_previous,
	                                   WEAVE_PF_HORIZON_MAX_NS);
	if (queue_on && out_all->queue_used) {
		horizon_ns = out_all->scanout_ns[COMP_WEAVE_PF_QUEUE] - weave_start_ns;
		source = COMP_WEAVE_PF_SOURCE_QUEUE;
	}
	if (horizon_ns == 0 && grid_on) {
		horizon_ns = comp_weave_pf_predict_grid(&mc->weave.pf, weave_start_ns, weave_start_ns);
		if (horizon_ns != 0 && horizon_ns <= WEAVE_PF_HORIZON_MAX_NS) {
			source = COMP_WEAVE_PF_SOURCE_GRID;
		} else {
			horizon_ns = 0; // out of bounds: try the median before giving up
		}
	}
	if (horizon_ns == 0) {
		horizon_ns = comp_weave_pf_predict(&mc->weave.pf, weave_start_ns);
		if (horizon_ns != 0) {
			source = COMP_WEAVE_PF_SOURCE_MEDIAN;
		}
	}
	if (horizon_ns > WEAVE_PF_HORIZON_MAX_NS) {
		// WARN on the good->bad edge only: the median moves with nearly every
		// report, so a value-change guard would log about once per frame.
		if (!mc->weave.pf_bad) {
			mc->weave.pf_bad = true;
			mc->weave.pf_last_bad_ns = horizon_ns;
			U_LOG_W("#206: weave present feedback — predicted weave->scanout horizon %" PRIu64
			        " ms (median of the measured residuals; the grid's was out of bounds too or off) "
			        "is outside [0, 200] — NOT published; the DP keeps its own heuristic. A value this "
			        "large means the fenceValue/actualPresentTime correlation is wrong.",
			        horizon_ns / U_TIME_1MS_IN_NS);
		}
		horizon_ns = 0;
		source = COMP_WEAVE_PF_SOURCE_NONE;
	} else {
		mc->weave.pf_bad = false;
	}
	if (source == COMP_WEAVE_PF_SOURCE_GRID && !mc->weave.pf_grid_logged) {
		mc->weave.pf_grid_logged = true;
		U_LOG_W(
		    "#206: weave present feedback — horizon now on the panel's vsync grid: period %.3f ms (%.2f Hz, "
		    "from the reported present times), deadline offset %.2f ms, this weave's target %.2f ms out",
		    mc->weave.pf.grid.period_ns / 1e6, 1e9 / (double)mc->weave.pf.grid.period_ns,
		    mc->weave.pf.deadline_ns / 1e6, horizon_ns / 1e6);
	}
	char note[256];
	if (comp_weave_pf_take_period_note(&mc->weave.pf, note, sizeof(note))) {
		U_LOG_W("#206: weave present feedback — %s", note);
	}
	comp_weave_pf_note_publish(&mc->weave.pf, source);
	xrt_display_processor_vk_set_predicted_scanout((struct xrt_display_processor_vk *)mc->weave.dp, horizon_ns);
	if (source != COMP_WEAVE_PF_SOURCE_NONE && horizon_ns != 0) {
		// v23: the caller gets back exactly what the DP was told, plus the
		// next frame's (comp_weave_next_display.h).
		const uint64_t period_ns = comp_weave_pf_published_period(&mc->weave.pf, source);
		const uint64_t display_ns = weave_start_ns + horizon_ns;
		mc->weave.pf_display.valid = 1u;
		mc->weave.pf_display.display_time_ns = (int64_t)display_ns;
		mc->weave.pf_display.next_display_time_ns = (int64_t)comp_weave_ndt_next_display(
		    display_ns, period_ns, comp_weave_ndt_median_interval(&mc->weave.pf_ndt));
		mc->weave.pf_display.refresh_period_ns = (int64_t)period_ns;
	}

	if (weave_start_ns - mc->weave.pf_last_log_ns > WEAVE_PF_LOG_PERIOD_NS) {
		mc->weave.pf_last_log_ns = weave_start_ns;
		const struct comp_weave_pf_stats st = comp_weave_pf_take_stats(&mc->weave.pf, weave_start_ns);
		const struct comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&mc->weave.pf);
		const struct comp_weave_pf_scores sc = comp_weave_pf_take_scores(&mc->weave.pf);
		if (st.accepted != 0 || st.rejected != 0) {
			U_LOG_I("#206: weave->scanout residual over 5 s (present feedback) — n=%" PRIu64
			        " median %.2f ms%s, min %.2f ms, max %.2f ms, rejected %" PRIu64,
			        st.accepted, st.median_ns / 1e6, st.median_ns == 0 ? " (unknown)" : "", st.min_ns / 1e6,
			        st.max_ns / 1e6, st.rejected);
			const uint64_t landed = g.landed[0] + g.landed[1] + g.landed[2] + g.landed[3];
			const uint64_t stated = g.exact + g.late + g.early;
			const double lp = landed != 0 ? 100.0 / (double)landed : 0.0;
			const double sp = stated != 0 ? 100.0 / (double)stated : 0.0;
			// Both modes log the same numbers: the before/after figure is "exact".
			U_LOG_I("#206: weave horizon over 5 s — mode %s, published grid %" PRIu64 " / median %" PRIu64
			        " / none %" PRIu64
			        "; landed on vsync #1 %.0f%% #2 %.0f%% #3 %.0f%% #4+ %.0f%% after weave start",
			        queue_on ? "queue" : (grid_on ? "grid" : "median"),
			        g.published[COMP_WEAVE_PF_SOURCE_GRID], g.published[COMP_WEAVE_PF_SOURCE_MEDIAN],
			        g.published[COMP_WEAVE_PF_SOURCE_NONE], g.landed[0] * lp, g.landed[1] * lp,
			        g.landed[2] * lp, g.landed[3] * lp);
			U_LOG_I(
			    "#206: weave horizon over 5 s — stated minus actual scan-out of %" PRIu64
			    " weaves (unstated %" PRIu64
			    "): exact %.0f%% late %.0f%% early %.0f%% (half-period bins), "
			    "median %+.2f ms, |err| p50 %.2f p95 %.2f max %.2f ms; period %.3f ms, deadline %.2f ms, "
			    "period changes %u",
			    stated, g.unstated, g.exact * sp, g.late * sp, g.early * sp, g.err_median_ms,
			    g.abs_err_p50_ms, g.abs_err_p95_ms, g.abs_err_max_ms, g.period_ns / 1e6,
			    g.deadline_ns / 1e6, g.period_changes);
			// Whichever of them is published: the same weaves, the same reports.
			const struct comp_weave_pf_score *m = &sc.by[COMP_WEAVE_PF_MEDIAN_ONLY];
			const struct comp_weave_pf_score *gr = &sc.by[COMP_WEAVE_PF_GRID];
			const struct comp_weave_pf_score *q = &sc.by[COMP_WEAVE_PF_QUEUE];
			const double fp = sc.frames != 0 ? 100.0 / (double)sc.frames : 0.0;
			U_LOG_I("#206: weave predictors over 5 s — the same %" PRIu64
			        " weaves, exact/late/early: median %.1f/%.1f/%.1f%% grid %.1f/%.1f/%.1f%% "
			        "queue %.1f/%.1f/%.1f%%; published queue %" PRIu64 ", queue held back %" PRIu64
			        ", queue period %.3f ms, unqueued deadline %.2f ms",
			        sc.frames, m->exact * fp, m->late * fp, m->early * fp, gr->exact * fp, gr->late * fp,
			        gr->early * fp, q->exact * fp, q->late * fp, q->early * fp,
			        g.published[COMP_WEAVE_PF_SOURCE_QUEUE], sc.held_back,
			        mc->weave.pf.queue.period_ns / 1e6, mc->weave.pf.queue.deadline_ns / 1e6);
		}
	}
	return horizon_ns != 0 ? weave_start_ns + horizon_ns : 0;
}

//! The per-weave trace: remember this weave, write a line when a batch is complete.
static void
weave_pf_trace(struct multi_compositor *mc,
               uint64_t weave_start_ns,
               const struct comp_weave_pf_statement *all,
               bool joins_previous)
{
	if (!weave_pf_trace_enabled()) {
		mc->weave.pf_trace.first = 0; // idle: a later switch-on starts a new batch
		return;
	}
	comp_weave_pf_trace_weave(&mc->weave.pf_trace, mc->weave.fence_value, weave_start_ns, all, joins_previous);
	char line[COMP_WEAVE_PF_TRACE_LINE];
	if (comp_weave_pf_trace_take_line(&mc->weave.pf_trace, line)) {
		U_LOG_I("#206: %s", line);
	}
}

void
comp_multi_weave_android_present_feedback(struct xrt_compositor *xc, const struct xrt_weave_present_feedback *feedback)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || feedback == NULL || feedback->entry_count == 0) {
		return;
	}
	if (!weave_present_feedback_enabled()) {
		return;
	}
	const uint32_t count = feedback->entry_count < XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES
	                           ? feedback->entry_count
	                           : XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES;
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	const uint64_t now_ns = os_monotonic_get_ns();
	mc->weave.pf_seen = true;
	for (uint32_t i = 0; i < count; i++) {
		const enum comp_weave_pf_verdict v =
		    comp_weave_pf_report(&mc->weave.pf, feedback->entries[i].fence_value,
		                         feedback->entries[i].actual_present_time_ns, now_ns);
		if (v == COMP_WEAVE_PF_ACCEPTED) {
			comp_weave_pf_trace_report(&mc->weave.pf_trace, feedback->entries[i].fence_value,
			                           (uint64_t)feedback->entries[i].actual_present_time_ns);
		}
		if (v == COMP_WEAVE_PF_ACCEPTED && !mc->weave.pf_logged_first) {
			mc->weave.pf_logged_first = true;
			U_LOG_W("#206: weave present feedback (v21) — first report accepted (fence %" PRIu64
			        "): weave->scanout residual %.2f ms; the DP's predicted scanout now follows the "
			        "caller's present times",
			        feedback->entries[i].fence_value, comp_weave_pf_predict(&mc->weave.pf, now_ns) / 1e6);
		}
	}
	os_mutex_unlock(&mc->weave.mutex);
}

bool
comp_multi_weave_android_get_display_time(struct xrt_compositor *xc, struct xrt_weave_display_time *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	// A prediction for an older fence than the one just returned is stale.
	const bool ok = mc->weave.pf_display_fence != 0 && mc->weave.pf_display_fence == mc->weave.fence_value &&
	                mc->weave.pf_display.valid != 0;
	if (ok) {
		*out = mc->weave.pf_display;
	}
	os_mutex_unlock(&mc->weave.mutex);
	return ok;
}

//! CPU-wait a sync_file (readable once signalled), bounded, and close it.
static bool
weave_sync_poll_and_close(int fd)
{
	if (fd < 0) {
		return true;
	}
	struct pollfd pfd = {.fd = fd, .events = POLLIN};
	int r;
	do {
		r = poll(&pfd, 1, 1000);
	} while (r < 0 && errno == EINTR);
	close(fd);
	if (r <= 0) {
		U_LOG_E("weave v20: acquire sync_file not signalled after 1 s (%s) — refusing this submit",
		        r == 0 ? "timeout" : strerror(errno));
		return false;
	}
	return true;
}

static void
weave_sync_destroy_sems(struct vk_bundle *vk, struct multi_compositor *mc)
{
	for (uint32_t f = 0; f < COMP_MULTI_WEAVE_ANDROID_MAX_FRAMES; f++) {
		struct comp_multi_weave_android_frame *fr = &mc->weave.frames[f];
		VkSemaphore *sems[] = {&fr->sync_acquire_sem, &fr->sync_pre_sem, &fr->sync_dp_sem,
		                       &fr->sync_release_sem};
		for (size_t i = 0; i < ARRAY_SIZE(sems); i++) {
			if (*sems[i] != VK_NULL_HANDLE) {
				vk->vkDestroySemaphore(vk->device, *sems[i], NULL);
				*sems[i] = VK_NULL_HANDLE;
			}
		}
	}
	mc->weave.sync_sems_ok = false;
}

//! Create every slot's four semaphores once; false = this device cannot do the GPU chain.
static bool
weave_sync_ensure_sems(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (mc->weave.sync_sems_tried) {
		return mc->weave.sync_sems_ok;
	}
	mc->weave.sync_sems_tried = true;
	mc->weave.sync_sems_ok = false;
	if (!vk_has_external_semaphore_fd(vk) || !vk->external.binary_semaphore_sync_fd) {
		U_LOG_W("weave v20: device lacks SYNC_FD binary semaphores (ext=%d, sync_fd=%d) — fences stay CPU-side",
		        (int)vk_has_external_semaphore_fd(vk), (int)vk->external.binary_semaphore_sync_fd);
		return false;
	}
	VkSemaphoreCreateInfo plain = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	VkExportSemaphoreCreateInfo export_info = {
	    .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
	    .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
	};
	VkSemaphoreCreateInfo exportable = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &export_info};
	for (uint32_t f = 0; f < mc->weave.frame_count; f++) {
		struct comp_multi_weave_android_frame *fr = &mc->weave.frames[f];
		if (vk->vkCreateSemaphore(vk->device, &plain, NULL, &fr->sync_acquire_sem) != VK_SUCCESS ||
		    vk->vkCreateSemaphore(vk->device, &plain, NULL, &fr->sync_pre_sem) != VK_SUCCESS ||
		    vk->vkCreateSemaphore(vk->device, &plain, NULL, &fr->sync_dp_sem) != VK_SUCCESS ||
		    vk->vkCreateSemaphore(vk->device, &exportable, NULL, &fr->sync_release_sem) != VK_SUCCESS) {
			U_LOG_W("weave v20: sync semaphore creation failed — fences stay CPU-side");
			weave_sync_destroy_sems(vk, mc);
			return false;
		}
	}
	mc->weave.sync_sems_ok = true;
	return true;
}

/*!
 * A semaphore may hold a signal nobody will wait (a dropped DP frame, a failed
 * submit, a failed export) or an unconsumed temporary payload: drain the queue
 * and start from fresh ones. Rare; never on the steady-state path.
 */
static void
weave_sync_recreate_sems(struct vk_bundle *vk, struct multi_compositor *mc)
{
	vk_queue_lock(vk->main_queue);
	vk->vkQueueWaitIdle(vk->main_queue->queue);
	vk_queue_unlock(vk->main_queue);
	weave_sync_destroy_sems(vk, mc);
	mc->weave.sync_sems_tried = false;
	mc->weave.sync_dirty = false;
	(void)weave_sync_ensure_sems(vk, mc);
}

//! Temporary SYNC_FD import; consumes @p fd on every path.
static bool
weave_sync_import(struct vk_bundle *vk, VkSemaphore sem, int fd)
{
	VkImportSemaphoreFdInfoKHR info = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
	    .semaphore = sem,
	    .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
	    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
	    .fd = fd,
	};
	VkResult ret = vk->vkImportSemaphoreFdKHR(vk->device, &info);
	if (ret != VK_SUCCESS) {
		// A failed import does not transfer ownership.
		U_LOG_E("weave v20: vkImportSemaphoreFdKHR(SYNC_FD) failed: %s", vk_result_string(ret));
		close(fd);
		return false;
	}
	return true;
}

/*!
 * Wait one slot's fence if its submit returned asynchronously (v20). Must run
 * before anything reuses that slot's command buffers or semaphores. False =
 * still not done after 1 s (the submit is refused; the fence stays pending and
 * the next submit on this slot re-waits it).
 */
static bool
weave_frame_wait(struct vk_bundle *vk, struct comp_multi_weave_android_frame *fr)
{
	if (!fr->fence_pending) {
		return true;
	}
	VkResult ret = vk->vkWaitForFences(vk->device, 1, &fr->fence, VK_TRUE, 1000ULL * 1000ULL * 1000ULL);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave v20: an earlier weave did not complete within 1s: %s", vk_result_string(ret));
		return false;
	}
	vk->vkResetFences(vk->device, 1, &fr->fence);
	fr->fence_pending = false;
	return true;
}

/*!
 * Wait every slot (v20). For what any in-flight frame may still read and is
 * about to be destroyed: a re-imported input or overlay. Rare — the caches are
 * keyed by buffer id and a caller re-sends the same buffers.
 */
static bool
weave_frames_wait_all(struct vk_bundle *vk, struct multi_compositor *mc)
{
	bool ok = true;
	for (uint32_t i = 0; i < mc->weave.frame_count; i++) {
		ok = weave_frame_wait(vk, &mc->weave.frames[i]) && ok;
	}
	return ok;
}

/*
 *
 * Public entry points (called from ipc_server_handler.c).
 *
 */

bool
comp_multi_weave_bind_window(struct xrt_compositor *xc, uint64_t window_id)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	// Opaque on Android: there is no window handle the runtime can act on. The
	// geometry that actually matters arrives through set_window_geometry.
	const bool first = !mc->weave.window_bound;
	const bool changed = first || mc->weave.window_id != window_id;
	mc->weave.window_bound = true;
	mc->weave.window_id = window_id;
	os_mutex_unlock(&mc->weave.mutex);
	// A present-owner may re-bind on every move: one WARN for the session's
	// first bind, INFO when the id changes, silence on a repeat (as Linux).
	if (first) {
		U_LOG_W("weave(#1036): bound present-owner window id 0x%" PRIx64, window_id);
	} else if (changed) {
		U_LOG_I("weave(#1036): present-owner window id now 0x%" PRIx64, window_id);
	}
	return true;
}

bool
comp_multi_weave_set_window_geometry(struct xrt_compositor *xc,
                                     int32_t origin_x,
                                     int32_t origin_y,
                                     uint32_t client_w,
                                     uint32_t client_h,
                                     int32_t display_id)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || client_w == 0 || client_h == 0) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	const bool changed = !mc->weave.have_geometry || mc->weave.win_x != origin_x || mc->weave.win_y != origin_y ||
	                     mc->weave.win_w != client_w || mc->weave.win_h != client_h ||
	                     mc->weave.win_display_id != display_id;
	const bool geometry_lifecycle = !mc->weave.have_geometry || mc->weave.win_display_id != display_id;
	mc->weave.have_geometry = true;
	mc->weave.win_x = origin_x;
	mc->weave.win_y = origin_y;
	mc->weave.win_w = client_w;
	mc->weave.win_h = client_h;
	mc->weave.win_display_id = display_id;
	mc->weave.geometry_dirty = mc->weave.geometry_dirty || changed;
	mc->weave.panel_live_stale = mc->weave.panel_live_stale || changed;
	os_mutex_unlock(&mc->weave.mutex);
	if (changed) {
		// The caller re-publishes every frame and a drag / resize changes the
		// rect on every one: WARN for the first geometry and a display change,
		// INFO for a move or resize.
		U_LOG_IFL((geometry_lifecycle ? U_LOGGING_WARN : U_LOGGING_INFO), u_log_get_global_level(),
		          "weave(#1036): present-owner window %d,%d %ux%u on display %d", origin_x, origin_y, client_w,
		          client_h, display_id);
	}
	return true;
}


//! Ask for the panel's held orientation at most this often while the window moves...
#define WEAVE_PANEL_LIVE_MOVING_NS (100 * U_TIME_1MS_IN_NS)
//! ...and this often while it does not (a turn that leaves the rect as it is).
#define WEAVE_PANEL_LIVE_IDLE_NS (1000 * U_TIME_1MS_IN_NS)

/*!
 * Keep @c panel_live_w/h current. Not under weave.mutex: only the client's IPC
 * thread touches these, and the call goes to the platform.
 */
static void
weave_refresh_panel_live(struct multi_compositor *mc)
{
	const uint64_t now_ns = os_monotonic_get_ns();
	const uint64_t age_ns = now_ns - mc->weave.panel_live_ns;
	if (mc->weave.panel_live_ns != 0 &&
	    age_ns < (mc->weave.panel_live_stale ? WEAVE_PANEL_LIVE_MOVING_NS : WEAVE_PANEL_LIVE_IDLE_NS)) {
		return;
	}
	mc->weave.panel_live_ns = now_ns;
	mc->weave.panel_live_stale = false;
	uint32_t w = 0, h = 0;
	if (android_custom_surface_get_display_real_size(android_globals_get_vm(), android_globals_get_context(), 0, &w,
	                                                 &h)) {
		mc->weave.panel_live_w = w;
		mc->weave.panel_live_h = h;
	}
}

bool
comp_multi_weave_android_window_metrics(struct multi_compositor *mc, struct xrt_window_metrics *out)
{
	// Lock-free read, as comp_multi_weave_macos_window_on_panel: the client's
	// IPC thread is the only writer, serialized with its locates.
	if (mc == NULL || mc->msc == NULL || !mc->weave.have_geometry || mc->weave.win_w == 0 || mc->weave.win_h == 0) {
		return false;
	}
	// The panel this service weaves for is the built-in display (0). A rect on
	// another display is not in the panel's coordinates.
	if (mc->weave.win_display_id > 0) {
		return false;
	}
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	if (info->display_pixel_width == 0 || info->display_pixel_height == 0 || info->display_width_m <= 0.0f) {
		return false;
	}
	weave_refresh_panel_live(mc);

	const bool turned = u_weave_panel_is_turned(info->display_pixel_width, info->display_pixel_height,
	                                            mc->weave.panel_live_w, mc->weave.panel_live_h, mc->weave.win_x,
	                                            mc->weave.win_y, mc->weave.win_w, mc->weave.win_h);
	// Square pixels: the pitch of the native width holds in both orientations.
	const float pitch = info->display_width_m / (float)info->display_pixel_width;
	const uint32_t panel_w = turned ? info->display_pixel_height : info->display_pixel_width;
	const uint32_t panel_h = turned ? info->display_pixel_width : info->display_pixel_height;
	const struct u_weave_window_metrics_in in = {
	    .win_x = mc->weave.win_x,
	    .win_y = mc->weave.win_y,
	    .win_w = mc->weave.win_w,
	    .win_h = mc->weave.win_h,
	    .screen_w = panel_w,
	    .screen_h = panel_h,
	    .screen_w_m = (float)panel_w * pitch,
	    .screen_h_m = (float)panel_h * pitch,
	};
	u_weave_window_metrics(&in, out);
	return out->valid;
}


/*
 *
 * Arch-C weave satellite (#1277 P0) — service-presented weave.
 *
 * `debug.dxr.weave_satellite=1` diverts the woven output onto a SERVICE-owned
 * full-panel overlay surface instead of returning it to the caller. The
 * overlay is the #558 machinery (android_custom_surface: an Activity-free
 * TYPE_APPLICATION_OVERLAY MonadoView, translucent with debug.dxr.transparent)
 * — so it is never scaled by the window manager: it IS the physical-pixel
 * canvas, which is the entire point. An OEM freeform "mini window" scales the
 * app's surface AFTER an in-app weave (measured 0.67x on NP02J,
 * browser#173/#186), destroying the interlace; here the weave lands after any
 * such transform, so the scaled window is structurally weavable.
 *
 * The caller needs no changes: spec v7 already allows returning no woven
 * texture (comp_multi_weave_export_output reports none while the satellite is
 * active), so the browser's over-plane draws nothing and the page's own 2D
 * shows under the overlay.
 *
 * Placement: the woven output is blitted at the caller-reported window
 * geometry; `debug.dxr.satellite_scale` (float, default 1.0) maps a logical
 * window size to its physical footprint under an OEM container scale until
 * the platform exposes the real factor (OEM-asks list).
 *
 * Every failure is one-shot latched (sat_failed) and falls back to the
 * return-the-output path bit-for-bit.
 */

static bool
weave_satellite_wanted(struct multi_compositor *mc)
{
	if (!mc->weave.sat_checked) {
		char value[PROP_VALUE_MAX] = {0};
		mc->weave.sat_enabled =
		    __system_property_get("debug.dxr.weave_satellite", value) > 0 && value[0] == '1';
		mc->weave.sat_checked = true;
		if (mc->weave.sat_enabled) {
			U_LOG_W("weave satellite(#1277): ENABLED via debug.dxr.weave_satellite");
		}
	}
	return mc->weave.sat_enabled && !mc->weave.sat_failed;
}

static float
weave_satellite_scale(void)
{
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.satellite_scale", value) > 0 && value[0] != '\0') {
		float f = (float)atof(value);
		if (f > 0.05f && f <= 4.0f) {
			return f;
		}
	}
	return 1.0f;
}

//! Queue-idles first: swapchain images may be in flight with the present engine.
static void
weave_satellite_release(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (vk != NULL && vk->device != VK_NULL_HANDLE &&
	    (mc->weave.sat_swapchain != VK_NULL_HANDLE || mc->weave.sat_surface != VK_NULL_HANDLE)) {
		vk_queue_lock(vk->main_queue);
		vk->vkQueueWaitIdle(vk->main_queue->queue);
		vk_queue_unlock(vk->main_queue);
	}
	if (mc->weave.sat_acquire_sem != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, mc->weave.sat_acquire_sem, NULL);
		mc->weave.sat_acquire_sem = VK_NULL_HANDLE;
	}
	if (mc->weave.sat_done_sem != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, mc->weave.sat_done_sem, NULL);
		mc->weave.sat_done_sem = VK_NULL_HANDLE;
	}
	if (mc->weave.sat_fence != VK_NULL_HANDLE) {
		vk->vkDestroyFence(vk->device, mc->weave.sat_fence, NULL);
		mc->weave.sat_fence = VK_NULL_HANDLE;
	}
	if (mc->weave.sat_cmd != VK_NULL_HANDLE && mc->weave.cmd_pool != VK_NULL_HANDLE) {
		vk->vkFreeCommandBuffers(vk->device, mc->weave.cmd_pool, 1, &mc->weave.sat_cmd);
		mc->weave.sat_cmd = VK_NULL_HANDLE;
	}
	if (mc->weave.sat_swapchain != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, mc->weave.sat_swapchain, NULL);
		mc->weave.sat_swapchain = VK_NULL_HANDLE;
	}
	if (mc->weave.sat_surface != VK_NULL_HANDLE) {
		vk->vkDestroySurfaceKHR(vk->instance, mc->weave.sat_surface, NULL);
		mc->weave.sat_surface = VK_NULL_HANDLE;
	}
	if (mc->weave.sat_csurface != NULL) {
		android_custom_surface_destroy(&mc->weave.sat_csurface);
	}
	mc->weave.sat_image_count = 0;
	mc->weave.sat_presented = false;
}

/*!
 * (Re)build the swapchain on the EXISTING surface, chaining oldSwapchain —
 * the canonical Vulkan resize path. Keeping the VkSurface + MonadoView alive
 * avoids Android's asynchronous BufferQueue producer disconnect, which made a
 * destroy-then-recreate race VK_ERROR_NATIVE_WINDOW_IN_USE for ~2 s (121
 * retry frames measured on a rotation) and latch the satellite off.
 */
static bool
weave_satellite_build_swapchain(struct vk_bundle *vk, struct multi_compositor *mc)
{
	VkSurfaceCapabilitiesKHR caps = {0};
	VkResult ret =
	    vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical_device, mc->weave.sat_surface, &caps);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave satellite(#1277): surface caps: %s", vk_result_string(ret));
		return false;
	}

	VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	char opq[PROP_VALUE_MAX] = {0};
	const bool force_opaque = __system_property_get("debug.dxr.satellite_opaque", opq) > 0 && opq[0] == '1';
	if (!force_opaque && (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)) {
		alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
	} else if (!force_opaque && (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)) {
		alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	}

	// Prefer PASS_THROUGH (no compositor CSC — the weave output is calibrated
	// panel values); see the long comment at the first ensure.
	VkColorSpaceKHR colorspace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	{
		VkSurfaceFormatKHR formats[16];
		uint32_t n_formats = ARRAY_SIZE(formats);
		VkResult fret = vk->vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical_device, mc->weave.sat_surface,
		                                                         &n_formats, formats);
		if (fret == VK_SUCCESS || fret == VK_INCOMPLETE) {
			for (uint32_t i = 0; i < n_formats; i++) {
				if (formats[i].format == WEAVE_VK_FORMAT &&
				    formats[i].colorSpace == VK_COLOR_SPACE_PASS_THROUGH_EXT) {
					colorspace = VK_COLOR_SPACE_PASS_THROUGH_EXT;
				}
			}
		}
	}

	uint32_t min_images = caps.minImageCount + 1;
	if (caps.maxImageCount != 0 && min_images > caps.maxImageCount) {
		min_images = caps.maxImageCount;
	}

	VkSwapchainKHR old_sc = mc->weave.sat_swapchain;
	if (old_sc != VK_NULL_HANDLE) {
		// Nothing may be in flight against the old images.
		vk_queue_lock(vk->main_queue);
		vk->vkQueueWaitIdle(vk->main_queue->queue);
		vk_queue_unlock(vk->main_queue);
	}

	VkSwapchainCreateInfoKHR sc_info = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
	    .surface = mc->weave.sat_surface,
	    .minImageCount = min_images,
	    .imageFormat = WEAVE_VK_FORMAT,
	    .imageColorSpace = colorspace,
	    .imageExtent = caps.currentExtent,
	    .imageArrayLayers = 1,
	    .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	    .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
	    .compositeAlpha = alpha,
	    .presentMode = VK_PRESENT_MODE_FIFO_KHR,
	    .clipped = VK_TRUE,
	    .oldSwapchain = old_sc,
	};
	VkSwapchainKHR new_sc = VK_NULL_HANDLE;
	ret = vk->vkCreateSwapchainKHR(vk->device, &sc_info, NULL, &new_sc);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave satellite(#1277): vkCreateSwapchainKHR: %s", vk_result_string(ret));
		return false;
	}
	if (old_sc != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, old_sc, NULL);
	}
	mc->weave.sat_swapchain = new_sc;
	mc->weave.sat_w = caps.currentExtent.width;
	mc->weave.sat_h = caps.currentExtent.height;

	mc->weave.sat_image_count = ARRAY_SIZE(mc->weave.sat_images);
	ret = vk->vkGetSwapchainImagesKHR(vk->device, mc->weave.sat_swapchain, &mc->weave.sat_image_count,
	                                  mc->weave.sat_images);
	if (ret != VK_SUCCESS && ret != VK_INCOMPLETE) {
		U_LOG_E("weave satellite(#1277): vkGetSwapchainImagesKHR: %s", vk_result_string(ret));
		vk->vkDestroySwapchainKHR(vk->device, mc->weave.sat_swapchain, NULL);
		mc->weave.sat_swapchain = VK_NULL_HANDLE;
		return false;
	}
	for (uint32_t i = 0; i < mc->weave.sat_image_count; i++) {
		mc->weave.sat_image_first[i] = true;
	}

	// Overlay origin (see the header comment): recompute per build — the
	// inset can change with orientation.
	mc->weave.sat_off_x = 0;
	mc->weave.sat_off_y = 0;
	{
		struct xrt_android_display_metrics metrics = {0};
		struct _JavaVM *mvm = android_globals_get_vm();
		void *mctx = android_globals_get_context();
		if (mvm != NULL && mctx != NULL &&
		    android_custom_surface_get_display_metrics(mvm, mctx, &metrics)) {
			int32_t pw = metrics.width_pixels, ph = metrics.height_pixels;
			if ((mc->weave.sat_w > mc->weave.sat_h) != (pw > ph)) {
				int32_t t = pw;
				pw = ph;
				ph = t;
			}
			if (ph > (int32_t)mc->weave.sat_h) {
				mc->weave.sat_off_y = ph - (int32_t)mc->weave.sat_h;
			}
			if (pw > (int32_t)mc->weave.sat_w) {
				mc->weave.sat_off_x = pw - (int32_t)mc->weave.sat_w;
			}
			mc->weave.sat_panel_w = (uint32_t)pw;
			mc->weave.sat_panel_h = (uint32_t)ph;
		}
	}
	U_LOG_W("weave satellite(#1277): swapchain %s %ux%u images=%u origin (%d,%d)",
	        old_sc != VK_NULL_HANDLE ? "REBUILT" : "live", mc->weave.sat_w, mc->weave.sat_h,
	        mc->weave.sat_image_count, mc->weave.sat_off_x, mc->weave.sat_off_y);
	return true;
}

/*!
 * P1 auto-derivation of the container scale (#1277). Per WINDOW, not global:
 *
 *   1. `debug.dxr.satellite_scale` != 1.0 -> diagnostic override, wins.
 *   2. The OEM-scaled tell fires -> `debug.dxr.satellite_miniwindow_scale`
 *      (default 0.67, the leash factor measured on NP02J).
 *   3. Otherwise 1.0 (fullscreen / unscaled windows).
 *
 * The tell (measured, browser#128/#186 + dumpsys on NP02J): an OEM "mini
 * window" is a fixed phone-profile task (sw540dp -> 1080x1685 logical here)
 * whose WM bounds are a HYBRID — physical origin + LOGICAL size — while the
 * leash scales presentation (tr=[0.67,0][0,0.67]). So the caller-reported
 * rect EXCEEDS the panel while its origin lies inside: that is app-visibly
 * unique to a container-scaled window on this platform. The factor itself is
 * app-invisible (leash-only; a11y bounds are logical-clipped, no config /
 * settings / prop carries it — all probed), hence the per-device default
 * until the OEM exposes it (platform-requirements ask).
 *
 * Caveat, direction-of-failure: an unscaled freeform window dragged off-edge
 * would also trip the tell and get wrongly scale-woven — but this OEM clamps
 * mini windows inside the panel and offers no unscaled-freeform UX, and the
 * satellite is gated off elsewhere. Revisit if either changes.
 *
 * Call with mc->weave.mutex held (reads the geometry fields).
 */
static float
weave_satellite_effective_scale(struct multi_compositor *mc)
{
	const float override = weave_satellite_scale();
	if (override != 1.0f) {
		return override;
	}
	if (!mc->weave.have_geometry) {
		return 1.0f;
	}
	uint32_t pw = mc->weave.sat_panel_w, ph = mc->weave.sat_panel_h;
	bool exceeds;
	if (pw != 0 && ph != 0) {
		exceeds = (mc->weave.win_x + (int32_t)mc->weave.win_w > (int32_t)pw) ||
		          (mc->weave.win_y + (int32_t)mc->weave.win_h > (int32_t)ph);
	} else {
		// Satellite swapchain not up yet: rotation unknown, so only trust a
		// rect that exceeds the panel in BOTH orientations (the measured mini
		// case does). Ambiguous fits stay 1.0 until the panel extent lands.
		struct xrt_android_display_metrics metrics = {0};
		struct _JavaVM *vm = android_globals_get_vm();
		void *ctx = android_globals_get_context();
		if (vm == NULL || ctx == NULL ||
		    !android_custom_surface_get_display_metrics(vm, ctx, &metrics)) {
			return 1.0f;
		}
		const int32_t a = metrics.width_pixels, b = metrics.height_pixels;
		const int32_t rx = mc->weave.win_x + (int32_t)mc->weave.win_w;
		const int32_t ry = mc->weave.win_y + (int32_t)mc->weave.win_h;
		exceeds = (rx > a || ry > b) && (rx > b || ry > a);
	}
	if (!exceeds || mc->weave.win_x < 0 || mc->weave.win_y < 0) {
		return 1.0f;
	}
	float s = 0.67f;
	char v[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.satellite_miniwindow_scale", v) > 0 && v[0] != '\0') {
		float parsed = strtof(v, NULL);
		if (parsed > 0.05f && parsed <= 1.0f) {
			s = parsed;
		}
	}
	return s;
}

static bool
weave_satellite_ensure(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (mc->weave.sat_swapchain != VK_NULL_HANDLE) {
		return true;
	}

	// 1. The service-owned overlay surface (the #558 machinery, no Activity).
	if (mc->weave.sat_csurface == NULL) {
		struct _JavaVM *vm = android_globals_get_vm();
		void *ctx = android_globals_get_context();
		if (vm == NULL || ctx == NULL) {
			U_LOG_E("weave satellite(#1277): no JavaVM/context; disabled");
			goto fail;
		}
		if (!android_custom_surface_can_draw_overlays(vm, ctx)) {
			U_LOG_E("weave satellite(#1277): SYSTEM_ALERT_WINDOW not granted; disabled");
			goto fail;
		}
		mc->weave.sat_csurface =
		    android_custom_surface_async_start(vm, ctx, /*display_id=*/0, "DisplayXR Weave Satellite", 0,
		                                       /*span_system_bars=*/true);
		if (mc->weave.sat_csurface == NULL) {
			U_LOG_E("weave satellite(#1277): overlay surface start failed; disabled");
			goto fail;
		}
	}
	ANativeWindow *window = android_custom_surface_wait_get_surface(mc->weave.sat_csurface, 2000);
	if (window == NULL) {
		U_LOG_E("weave satellite(#1277): overlay ANativeWindow timeout; disabled");
		goto fail;
	}

	// 2. VkSurface + swapchain on it (comp_window_android's recipe).
	{
		VkAndroidSurfaceCreateInfoKHR surface_info = {
		    .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
		    .window = window,
		};
		VkResult ret = vk->vkCreateAndroidSurfaceKHR(vk->instance, &surface_info, NULL, &mc->weave.sat_surface);
		if (ret == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
			// A just-destroyed swapchain's BufferQueue connection lingers for
			// a few ms after vkDestroySwapchainKHR. Transient: retry on later
			// frames rather than latching a permanent fallback; bound it so a
			// genuinely stuck window still falls back.
			static int in_use_retries = 0;
			if (++in_use_retries <= 120) {
				return false; // not latched — next submit retries
			}
			U_LOG_E("weave satellite(#1277): window stuck IN_USE after %d retries; disabled",
			        in_use_retries);
			goto fail;
		}
		if (ret != VK_SUCCESS) {
			U_LOG_E("weave satellite(#1277): vkCreateAndroidSurfaceKHR: %s; disabled",
			        vk_result_string(ret));
			goto fail;
		}

		if (!weave_satellite_build_swapchain(vk, mc)) {
			goto fail;
		}
	}

	// 3. Sync + command buffer (out of the engine's own pool).
	{
		VkSemaphoreCreateInfo sem_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (vk->vkCreateSemaphore(vk->device, &sem_info, NULL, &mc->weave.sat_acquire_sem) != VK_SUCCESS ||
		    vk->vkCreateSemaphore(vk->device, &sem_info, NULL, &mc->weave.sat_done_sem) != VK_SUCCESS ||
		    vk->vkCreateFence(vk->device, &fence_info, NULL, &mc->weave.sat_fence) != VK_SUCCESS) {
			U_LOG_E("weave satellite(#1277): sync object creation failed; disabled");
			goto fail;
		}
		VkCommandBufferAllocateInfo alloc = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .commandPool = mc->weave.cmd_pool,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = 1,
		};
		if (vk->vkAllocateCommandBuffers(vk->device, &alloc, &mc->weave.sat_cmd) != VK_SUCCESS) {
			U_LOG_E("weave satellite(#1277): command buffer allocation failed; disabled");
			goto fail;
		}
	}

	U_LOG_W("weave satellite(#1277): overlay swapchain live %ux%u images=%u — service-presented weave ACTIVE",
	        mc->weave.sat_w, mc->weave.sat_h, mc->weave.sat_image_count);
	return true;

fail:
	weave_satellite_release(vk, mc);
	mc->weave.sat_failed = true;
	return false;
}

/*
 *
 * Occlusion (#1277 P1) — a11y-fed window subtraction.
 *
 * The satellite overlay sits above the entire app window stack, so a 2D window
 * overlapping the woven client would be painted over by the weave. The only
 * app-reachable source of other windows' rects + z-order is an
 * AccessibilityService: WindowWatcherService (runtime APK, user/adb-enabled)
 * serializes every interactive window as {type, layer, bounds} into
 * files/dxr_occlusion.bin (atomic rename) on every windows-changed event. The
 * file transport crosses the slot processes for free. Service absent/disabled
 * -> zero occluders -> exactly today's behavior.
 *
 * Rules (v1):
 *  - IME windows always occlude (they layer above apps, and the overlay
 *    layers above THEM).
 *  - Application windows occlude when their a11y layer is above the client's.
 *    The client's a11y window is matched by exact origin (+-4 px) — reliable
 *    for freeform/mini windows, whose reported origin is physical. A client
 *    that covers >=90% of the panel (fullscreen) instead treats every
 *    intersecting NON-fullscreen application window as an occluder (a mini
 *    window floating over a fullscreen client is always presented above it on
 *    this OEM, but its a11y layer ordering is not trustworthy).
 *  - A scaled occluder (OEM mini window) reports hybrid bounds — physical
 *    origin + logical size (same tell as the client derivation) — so its
 *    extent is corrected by the mini-window factor before subtraction.
 */

#define DXR_SAT_MAX_PIECES 64
#define DXR_SAT_MAX_OCCLUDERS 24

#define DXR_A11Y_TYPE_APPLICATION 1
#define DXR_A11Y_TYPE_INPUT_METHOD 2

struct dxr_occ_window
{
	int32_t type;
	int32_t layer;
	int32_t l, t, r, b;
};

static struct
{
	pthread_mutex_t mutex;
	bool path_resolved;
	char path[256];
	int64_t last_mtime_ns;
	int64_t last_size;
	uint32_t count;
	struct dxr_occ_window win[DXR_SAT_MAX_OCCLUDERS];
} g_dxr_occ = {.mutex = PTHREAD_MUTEX_INITIALIZER};

static void
dxr_occ_resolve_path(void)
{
	if (g_dxr_occ.path_resolved) {
		return;
	}
	g_dxr_occ.path_resolved = true;
	char cmdline[256] = {0};
	FILE *f = fopen("/proc/self/cmdline", "r");
	if (f == NULL) {
		return;
	}
	size_t n = fread(cmdline, 1, sizeof(cmdline) - 1, f);
	fclose(f);
	if (n == 0) {
		return;
	}
	char *colon = strchr(cmdline, ':');
	if (colon != NULL) {
		*colon = 0; // slot process "<pkg>:dxrN" -> "<pkg>"
	}
	snprintf(g_dxr_occ.path, sizeof(g_dxr_occ.path), "/data/user/0/%s/files/dxr_occlusion.bin", cmdline);
	struct stat st;
	if (stat(g_dxr_occ.path, &st) != 0) {
		// Not written yet (or legacy layout); /data/data is a compat symlink.
		snprintf(g_dxr_occ.path, sizeof(g_dxr_occ.path), "/data/data/%s/files/dxr_occlusion.bin", cmdline);
	}
}

//! Refresh the cached window list if the a11y service rewrote the file.
static void
dxr_occ_refresh(void)
{
	dxr_occ_resolve_path();
	if (g_dxr_occ.path[0] == 0) {
		return;
	}
	struct stat st;
	if (stat(g_dxr_occ.path, &st) != 0) {
		g_dxr_occ.count = 0;
		return;
	}
	const int64_t mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
	if (mtime_ns == g_dxr_occ.last_mtime_ns && (int64_t)st.st_size == g_dxr_occ.last_size) {
		return;
	}
	g_dxr_occ.last_mtime_ns = mtime_ns;
	g_dxr_occ.last_size = (int64_t)st.st_size;
	g_dxr_occ.count = 0;

	FILE *f = fopen(g_dxr_occ.path, "rb");
	if (f == NULL) {
		return;
	}
	uint32_t hdr[3] = {0};
	if (fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == 0x434f5844 /*'DXOC'*/ && hdr[1] == 1) {
		uint32_t count = hdr[2];
		if (count > DXR_SAT_MAX_OCCLUDERS) {
			count = DXR_SAT_MAX_OCCLUDERS;
		}
		if (fread(g_dxr_occ.win, sizeof(struct dxr_occ_window), count, f) == count) {
			g_dxr_occ.count = count;
		}
	}
	fclose(f);
}

//! Subtract rect o from every rect in list (dst space); returns new count.
static uint32_t
dxr_occ_subtract(struct xrt_rect *list, uint32_t count, int32_t ol, int32_t ot, int32_t or_, int32_t ob)
{
	struct xrt_rect out[DXR_SAT_MAX_PIECES];
	uint32_t n = 0;
	for (uint32_t i = 0; i < count; i++) {
		const int32_t pl = list[i].offset.w, pt = list[i].offset.h;
		const int32_t pr = pl + (int32_t)list[i].extent.w, pb = pt + (int32_t)list[i].extent.h;
		if (or_ <= pl || ol >= pr || ob <= pt || ot >= pb) {
			if (n < DXR_SAT_MAX_PIECES) {
				out[n++] = list[i];
			}
			continue;
		}
		// Up to 4 bands around the occluder.
		if (ot > pt && n < DXR_SAT_MAX_PIECES) { // top
			out[n++] = (struct xrt_rect){{pl, pt}, {(uint32_t)(pr - pl), (uint32_t)(ot - pt)}};
		}
		if (ob < pb && n < DXR_SAT_MAX_PIECES) { // bottom
			out[n++] = (struct xrt_rect){{pl, ob}, {(uint32_t)(pr - pl), (uint32_t)(pb - ob)}};
		}
		const int32_t mt = ot > pt ? ot : pt, mb = ob < pb ? ob : pb;
		if (ol > pl && mb > mt && n < DXR_SAT_MAX_PIECES) { // left
			out[n++] = (struct xrt_rect){{pl, mt}, {(uint32_t)(ol - pl), (uint32_t)(mb - mt)}};
		}
		if (or_ < pr && mb > mt && n < DXR_SAT_MAX_PIECES) { // right
			out[n++] = (struct xrt_rect){{or_, mt}, {(uint32_t)(pr - or_), (uint32_t)(mb - mt)}};
		}
	}
	memcpy(list, out, n * sizeof(*out));
	return n;
}

/*!
 * Clip one dst-space blit rect to the overlay and subtract occluding windows.
 * Returns the number of pieces written to out (up to DXR_SAT_MAX_PIECES).
 * Called with the weave mutex held (reads the geometry fields).
 */
static uint32_t
weave_satellite_clip_and_occlude(
    struct multi_compositor *mc, int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, struct xrt_rect *out)
{
	if (dx0 < 0) dx0 = 0;
	if (dy0 < 0) dy0 = 0;
	if (dx1 > (int32_t)mc->weave.sat_w) dx1 = (int32_t)mc->weave.sat_w;
	if (dy1 > (int32_t)mc->weave.sat_h) dy1 = (int32_t)mc->weave.sat_h;
	if (dx1 <= dx0 || dy1 <= dy0) {
		return 0;
	}
	out[0] = (struct xrt_rect){{dx0, dy0}, {(uint32_t)(dx1 - dx0), (uint32_t)(dy1 - dy0)}};
	uint32_t n = 1;

	pthread_mutex_lock(&g_dxr_occ.mutex);
	dxr_occ_refresh();
	if (g_dxr_occ.count == 0 || !mc->weave.have_geometry) {
		pthread_mutex_unlock(&g_dxr_occ.mutex);
		return n;
	}

	const int32_t pw = (int32_t)mc->weave.sat_panel_w, ph = (int32_t)mc->weave.sat_panel_h;
	// Client identification: exact-origin match, else the fullscreen rule.
	int32_t client_layer = INT32_MIN;
	for (uint32_t i = 0; i < g_dxr_occ.count; i++) {
		const struct dxr_occ_window *w = &g_dxr_occ.win[i];
		if (w->type != DXR_A11Y_TYPE_APPLICATION) {
			continue;
		}
		if (w->l >= mc->weave.win_x - 4 && w->l <= mc->weave.win_x + 4 && w->t >= mc->weave.win_y - 4 &&
		    w->t <= mc->weave.win_y + 4 && w->layer > client_layer) {
			client_layer = w->layer;
		}
	}
	const bool client_fullscreen = pw > 0 && ph > 0 &&
	                               (int64_t)mc->weave.win_w * mc->weave.win_h * 10 >= (int64_t)pw * ph * 9;

	static bool logged_active = false;
	for (uint32_t i = 0; i < g_dxr_occ.count && n > 0; i++) {
		const struct dxr_occ_window *w = &g_dxr_occ.win[i];
		bool occludes = false;
		if (w->type == DXR_A11Y_TYPE_INPUT_METHOD) {
			occludes = true;
		} else if (w->type == DXR_A11Y_TYPE_APPLICATION) {
			// Skip the client's own window (origin match).
			const bool is_client = w->l >= mc->weave.win_x - 4 && w->l <= mc->weave.win_x + 4 &&
			                       w->t >= mc->weave.win_y - 4 && w->t <= mc->weave.win_y + 4;
			if (is_client) {
				continue;
			}
			if (client_layer != INT32_MIN) {
				occludes = w->layer > client_layer;
			} else if (client_fullscreen && pw > 0 && ph > 0) {
				const bool w_fullscreen =
				    (int64_t)(w->r - w->l) * (w->b - w->t) * 10 >= (int64_t)pw * ph * 9;
				occludes = !w_fullscreen;
			}
		}
		if (!occludes) {
			continue;
		}
		int32_t wl = w->l, wt = w->t, wr = w->r, wb = w->b;
		// Scaled-occluder correction: hybrid bounds (same tell as the client
		// scale derivation) -> physical extent = logical * miniwindow factor.
		if (pw > 0 && ph > 0 && wl >= 0 && wt >= 0 && (wr > pw || wb > ph)) {
			float ms = 0.67f;
			char v[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.satellite_miniwindow_scale", v) > 0 &&
			    v[0] != 0) {
				float parsed = strtof(v, NULL);
				if (parsed > 0.05f && parsed <= 1.0f) {
					ms = parsed;
				}
			}
			wr = wl + (int32_t)((float)(wr - wl) * ms + 0.5f);
			wb = wt + (int32_t)((float)(wb - wt) * ms + 0.5f);
		}
		// Panel -> overlay coords.
		wl -= mc->weave.sat_off_x;
		wr -= mc->weave.sat_off_x;
		wt -= mc->weave.sat_off_y;
		wb -= mc->weave.sat_off_y;
		if (!logged_active) {
			logged_active = true;
			U_LOG_W("weave satellite(#1277): occlusion ACTIVE — first occluder type=%d layer=%d "
			        "%d,%d-%d,%d (client layer %d)",
			        w->type, w->layer, wl, wt, wr, wb, client_layer);
		}
		n = dxr_occ_subtract(out, n, wl, wt, wr, wb);
	}
	pthread_mutex_unlock(&g_dxr_occ.mutex);
	return n;
}

void
comp_multi_weave_android_satellite_clear(struct multi_compositor *mc)
{
	if (mc->weave.sat_swapchain == VK_NULL_HANDLE || mc->weave.sat_cmd == VK_NULL_HANDLE) {
		return;
	}
	struct vk_bundle *vk = weave_get_vk(mc);
	if (vk == NULL) {
		return;
	}

	uint32_t idx = 0;
	VkResult ret = vk->vkAcquireNextImageKHR(vk->device, mc->weave.sat_swapchain, 50ULL * 1000ULL * 1000ULL,
	                                         mc->weave.sat_acquire_sem, VK_NULL_HANDLE, &idx);
	if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
		// Transient (timeout / out-of-date): the overlay stays stale one
		// more tick; the 20 Hz caller retries while the client stays idle.
		return;
	}

	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
	VkCommandBuffer cmd = mc->weave.sat_cmd;
	vk->vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo begin = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &begin);
	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = mc->weave.sat_images[idx],
	    .subresourceRange = range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &to_dst);
	mc->weave.sat_image_first[idx] = false;
	VkClearColorValue clear = {.float32 = {0.f, 0.f, 0.f, 0.f}};
	vk->vkCmdClearColorImage(cmd, mc->weave.sat_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
	                         &range);
	VkImageMemoryBarrier to_present = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = mc->weave.sat_images[idx],
	    .subresourceRange = range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
	                         0, NULL, 1, &to_present);
	vk->vkEndCommandBuffer(cmd);

	VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkSubmitInfo submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &mc->weave.sat_acquire_sem,
	    .pWaitDstStageMask = &wait_stage,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	    .signalSemaphoreCount = 1,
	    .pSignalSemaphores = &mc->weave.sat_done_sem,
	};
	vk_queue_lock(vk->main_queue);
	vk->vkResetFences(vk->device, 1, &mc->weave.sat_fence);
	ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit, mc->weave.sat_fence);
	if (ret == VK_SUCCESS) {
		vk->vkWaitForFences(vk->device, 1, &mc->weave.sat_fence, VK_TRUE, 100ULL * 1000ULL * 1000ULL);
		VkPresentInfoKHR present = {
		    .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
		    .waitSemaphoreCount = 1,
		    .pWaitSemaphores = &mc->weave.sat_done_sem,
		    .swapchainCount = 1,
		    .pSwapchains = &mc->weave.sat_swapchain,
		    .pImageIndices = &idx,
		};
		vk->vkQueuePresentKHR(vk->main_queue->queue, &present);
	}
	vk_queue_unlock(vk->main_queue);
	mc->weave.sat_presented = false;
	U_LOG_W("weave satellite(#1277): overlay CLEARED on weave-idle (stale-frame guard)");
}

/*
 *
 * #2501: file-trigger capture (comp_multi_weave_capture.h).
 *
 */

/*!
 * Point `$TMPDIR` — where u_capture_intent resolves the trigger and output
 * paths — at a directory `adb` can reach, once per process, before the first
 * poll. An Android service process has no usable `$TMPDIR` (the POSIX fallback
 * `/tmp` does not exist), and `/data/local/tmp` is not writable by an app uid.
 * Order: the `debug.dxr.capture_dir` property (a tester's override), then this
 * package's external files dir (`/sdcard/Android/data/<pkg>/files`, created by
 * the call, readable and writable by `adb shell` without root), then
 * an inherited writable `$TMPDIR`, then the cache dir. Logged once.
 */
static pthread_once_t weave_capture_dir_once = PTHREAD_ONCE_INIT;

static void
weave_capture_resolve_dir(void)
{
	char dir[MCP_CAPTURE_PATH_MAX] = {0};
	const char *source = NULL;
	char prop[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.capture_dir", prop) > 0 && prop[0] != '\0') {
		snprintf(dir, sizeof(dir), "%s", prop);
		source = "debug.dxr.capture_dir";
	} else if (android_globals_get_app_dir(true, dir, sizeof(dir))) {
		source = "external files dir";
	} else {
		const char *tmp = getenv("TMPDIR");
		if (tmp != NULL && tmp[0] != '\0' && access(tmp, W_OK | X_OK) == 0) {
			snprintf(dir, sizeof(dir), "%s", tmp);
			source = "$TMPDIR (inherited)";
		} else if (android_globals_get_app_dir(false, dir, sizeof(dir))) {
			source = "cache dir (adb needs run-as)";
		}
	}
	if (source == NULL || dir[0] == '\0') {
		U_LOG_W(
		    "weave capture (#2501): no capture directory (no Context, no property) — triggers are not polled");
		return;
	}
	setenv("TMPDIR", dir, 1);
	U_LOG_W("weave capture (#2501): capture dir %s (%s); touch %s/displayxr_atlas_trigger[.<client-pkg>]", dir,
	        source, dir);
}

void
comp_multi_weave_android_set_capture_uid(struct xrt_compositor *xc, long peer_uid)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	const bool resolved = mc->weave.capture_tag_resolved && mc->weave.capture_tag_uid == peer_uid;
	os_mutex_unlock(&mc->weave.mutex);
	if (resolved) {
		return;
	}
	// The JNI lookup runs outside the weave mutex (it may attach this thread).
	char name[sizeof(mc->weave.capture.tag)] = {0};
	if (!android_globals_get_name_for_uid(peer_uid, name, sizeof(name))) {
		name[0] = '\0';
	}
	// A shared uid answers "<sharedUserId>:<uid>": not a usable file suffix.
	if (strchr(name, ':') != NULL || strchr(name, '/') != NULL) {
		name[0] = '\0';
	}
	os_mutex_lock(&mc->weave.mutex);
	snprintf(mc->weave.capture.tag, sizeof(mc->weave.capture.tag), "%s", name);
	mc->weave.capture_tag_resolved = true;
	mc->weave.capture_tag_uid = peer_uid;
	os_mutex_unlock(&mc->weave.mutex);
	U_LOG_W("weave capture (#2501): client uid %ld -> per-client trigger tag '%s'", peer_uid,
	        name[0] != '\0' ? name : "(none: global triggers only)");
}

/*!
 * `debug.dxr.overlay_filter_strength` (a float in [0, 1]): a dev override of the
 * 2D-under-the-lens filter strength the app sent, for A/B runs without an app
 * rebuild. Unset / empty / out of range = pass the app's value through. Read once
 * per client (a client restart re-reads it), logged once when set.
 */
static float
weave_filter_strength(struct multi_compositor *mc)
{
	if (!mc->weave.filter_strength_override_checked) {
		mc->weave.filter_strength_override_checked = true;
		mc->weave.filter_strength_override = NAN;
		char value[PROP_VALUE_MAX] = {0};
		if (__system_property_get("debug.dxr.overlay_filter_strength", value) > 0 && value[0] != '\0') {
			char *end = NULL;
			const float f = strtof(value, &end);
			if (end != value && f >= 0.0f && f <= 1.0f) {
				mc->weave.filter_strength_override = f;
				U_LOG_W(
				    "weave(#1036) v15: debug.dxr.overlay_filter_strength=%s OVERRIDES the app's 2D "
				    "filter strength (dev knob)",
				    value);
			} else {
				U_LOG_W("weave(#1036) v15: debug.dxr.overlay_filter_strength='%s' ignored (want 0..1)",
				        value);
			}
		}
	}
	return isnan(mc->weave.filter_strength_override) ? mc->weave.overlay_filter_strength
	                                                 : mc->weave.filter_strength_override;
}

void
comp_multi_weave_android_set_overlay_hints(struct xrt_compositor *xc, bool overlay_unchanged, float filter_strength)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	mc->weave.overlay_unchanged = overlay_unchanged;
	// Out of range (incl. NaN) = not set by the app: the DP's own default.
	mc->weave.overlay_filter_strength =
	    (filter_strength >= 0.0f && filter_strength <= 1.0f) ? filter_strength : -1.0f;
	os_mutex_unlock(&mc->weave.mutex);
}

void
comp_multi_weave_android_set_sync(struct xrt_compositor *xc, int acquire_fence_fd, bool want_release_fence)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		if (acquire_fence_fd >= 0) {
			close(acquire_fence_fd);
		}
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	if (mc->weave.sync_have_acquire && mc->weave.sync_acquire_fd >= 0) {
		close(mc->weave.sync_acquire_fd); // an unconsumed request (never happens: take_sync_result drops it)
	}
	mc->weave.sync_requested = true;
	mc->weave.sync_have_acquire = acquire_fence_fd >= 0;
	mc->weave.sync_acquire_fd = acquire_fence_fd;
	mc->weave.sync_want_release = want_release_fence;
	os_mutex_unlock(&mc->weave.mutex);
}

void
comp_multi_weave_android_note_ipc(struct xrt_compositor *xc, enum comp_weave_ipc kind)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || !debug_get_bool_option_android_weave_stage_trace()) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);
	comp_weave_stage_note_ipc(&mc->weave.stages, kind);
	os_mutex_unlock(&mc->weave.mutex);
}

int
comp_multi_weave_android_take_sync_result(struct xrt_compositor *xc)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || !mc->weave.mutex_initialized) {
		return -1;
	}
	os_mutex_lock(&mc->weave.mutex);
	// A refused submit may never have reached the request: drop it.
	if (mc->weave.sync_have_acquire && mc->weave.sync_acquire_fd >= 0) {
		close(mc->weave.sync_acquire_fd);
	}
	mc->weave.sync_have_acquire = false;
	mc->weave.sync_acquire_fd = -1;
	mc->weave.sync_requested = false;
	mc->weave.sync_want_release = false;
	int fd = mc->weave.sync_have_release ? mc->weave.sync_release_fd : -1;
	mc->weave.sync_have_release = false;
	mc->weave.sync_release_fd = -1;
	os_mutex_unlock(&mc->weave.mutex);
	return fd;
}

bool
comp_multi_weave_android_satellite_presented(struct multi_compositor *mc)
{
	return mc != NULL && mc->weave.sat_presented;
}

/*!
 * Blit the completed woven output onto the overlay at the window's physical
 * rect and present. Called with the weave mutex held, AFTER the weave fence
 * has been waited (out_image is GPU-complete, in mc->weave.out_layout).
 * Best-effort: any failure releases the swapchain; the next submit either
 * recreates it (transient, e.g. OUT_OF_DATE) or latched-fails via ensure.
 */
static void
weave_satellite_present(struct vk_bundle *vk,
                        struct multi_compositor *mc,
                        uint32_t rect_count,
                        const struct xrt_rect *rects)
{
	if (!weave_satellite_ensure(vk, mc)) {
		return;
	}

	// Rotation: tolerating SUBOPTIMAL (correct — it is Android's steady state
	// on a rotated panel) also removed the only rotation signal, so a
	// portrait swapchain survived into landscape and Android SCALED its
	// content into the re-laid-out overlay view — a squished stale weave over
	// the caller's mono draw (field report, morning after). The reliable
	// signal is the weave itself: the output tracks the caller's reported
	// geometry, so an orientation mismatch between output and swapchain means
	// the panel rotated — release and recreate at the new extent.
	if (mc->weave.out_w != 0 && mc->weave.out_h != 0 &&
	    ((mc->weave.out_w > mc->weave.out_h) != (mc->weave.sat_w > mc->weave.sat_h))) {
		U_LOG_W("weave satellite(#1277): orientation changed (out %ux%u vs overlay %ux%u) — recreating",
		        mc->weave.out_w, mc->weave.out_h, mc->weave.sat_w, mc->weave.sat_h);
		// Swapchain-only rebuild: the overlay view survives rotation with a
		// surfaceChanged in place (same holder, new extent — measured), so the
		// VkSurface stays valid. A full release/re-ensure here destroys a live
		// view and collides with the #558 single-window globals (stale window
		// republished -> VK_ERROR_NATIVE_WINDOW_IN_USE latch).
		if (!weave_satellite_build_swapchain(vk, mc)) {
			weave_satellite_release(vk, mc);
			return;
		}
	}

	uint32_t idx = 0;
	VkResult ret = vk->vkAcquireNextImageKHR(vk->device, mc->weave.sat_swapchain, 100ULL * 1000ULL * 1000ULL,
	                                         mc->weave.sat_acquire_sem, VK_NULL_HANDLE, &idx);
	if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
		U_LOG_W("weave satellite(#1277): swapchain out of date — rebuilding");
		if (!weave_satellite_build_swapchain(vk, mc)) {
			weave_satellite_release(vk, mc);
		}
		return;
	}
	// SUBOPTIMAL is Android's steady state on a rotated panel when the
	// swapchain's preTransform is IDENTITY (the compositor applies the
	// rotation). It is NOT a recreate signal — treating it as one is a
	// teardown/recreate thrash that ends in VK_ERROR_NATIVE_WINDOW_IN_USE.
	if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
		U_LOG_E("weave satellite(#1277): acquire: %s", vk_result_string(ret));
		weave_satellite_release(vk, mc);
		return;
	}

	VkCommandBuffer cmd = mc->weave.sat_cmd;
	vk->vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo begin = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &begin);

	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};

	// Swapchain image -> TRANSFER_DST (UNDEFINED on first use; discard old
	// present contents otherwise — we repaint the whole surface every frame).
	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = mc->weave.sat_images[idx],
	    .subresourceRange = range,
	};
	// Woven output -> TRANSFER_SRC. #1387 defect 3: the oldLayout is the one
	// the weave's command buffer ACTUALLY retired in, tracked in out_layout —
	// not the COLOR_ATTACHMENT_OPTIMAL this used to assert. The weave ends with
	// an explicit transition to GENERAL for the caller's cross-process read
	// (`out_to_general`), so this ran with a mismatched, non-UNDEFINED
	// oldLayout every frame: undefined behaviour per the spec, working only by
	// accident of the driver. Access/stage masks are layout-agnostic (MEMORY_*
	// + ALL_COMMANDS) so no future resting layout can reintroduce the mismatch.
	VkImageMemoryBarrier out_to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .oldLayout = mc->weave.out_layout,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = mc->weave.out_image,
	    .subresourceRange = range,
	};
	VkImageMemoryBarrier pre[2] = {to_dst, out_to_src};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 2, pre);
	mc->weave.sat_image_first[idx] = false;

	// Everything outside the woven rect is TRANSPARENT — the desktop shows
	// through (pre-multiplied alpha: all-zero = fully clear).
	VkClearColorValue clear = {.float32 = {0.f, 0.f, 0.f, 0.f}};
	vk->vkCmdClearColorImage(cmd, mc->weave.sat_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
	                         &range);

	// Placement: caller-reported window geometry x the container-scale prop,
	// clamped to the panel. No geometry yet -> panel origin at output size.
	const float scale = weave_satellite_scale();
	// Phase-meter nudge (diagnostic): debug.dxr.satellite_shift_x / _y shift the
	// blit destination by whole pixels (may be negative). A left/right-asymmetric
	// crosstalk that a +-1..3 px x-nudge cures IS a sub-lens-pitch displacement,
	// and the value that cures it measures the displacement directly.
	int32_t nudge_x = 0, nudge_y = 0;
	{
		char v[PROP_VALUE_MAX] = {0};
		if (__system_property_get("debug.dxr.satellite_shift_x", v) > 0) {
			nudge_x = atoi(v);
		}
		v[0] = 0;
		if (__system_property_get("debug.dxr.satellite_shift_y", v) > 0) {
			nudge_y = atoi(v);
		}
		static int32_t last_nx = INT32_MIN, last_ny = INT32_MIN;
		if (nudge_x != last_nx || nudge_y != last_ny) {
			last_nx = nudge_x;
			last_ny = nudge_y;
			U_LOG_W("weave satellite(#1277): blit nudge (%d,%d)", nudge_x, nudge_y);
		}
	}
	int32_t dst_x = 0, dst_y = 0;
	int32_t dst_w = (int32_t)mc->weave.out_w, dst_h = (int32_t)mc->weave.out_h;
	if (mc->weave.have_geometry) {
		// Panel coordinates -> overlay-local (see sat_off_* in the header).
		dst_x = mc->weave.win_x - mc->weave.sat_off_x + nudge_x;
		dst_y = mc->weave.win_y - mc->weave.sat_off_y + nudge_y;
		// Physical-rect mode weaves at win*scale already, so the output IS the
		// on-panel size: present 1:1. (scale re-applied only if the weave ran
		// logical — the legacy/pre-physical behaviour.)
		if (mc->weave.out_w != mc->weave.win_w || mc->weave.out_h != mc->weave.win_h) {
			dst_w = (int32_t)mc->weave.out_w;
			dst_h = (int32_t)mc->weave.out_h;
		} else {
			dst_w = (int32_t)((float)mc->weave.win_w * scale + 0.5f);
			dst_h = (int32_t)((float)mc->weave.win_h * scale + 0.5f);
		}
	}
	// dst_x/dst_y may be negative and dst rect may exceed the overlay (an
	// off-edge window, or a transitional geometry): the mapping stays linear
	// and each blit below is clipped in DST space with source compensation.
	// Pre-loop clamping here broke that linearity (the immersive-toggle bug:
	// dst_y = -inset clamped to 0 shifted the whole weave by the inset).

	// Per-RECT blits, not the whole output: the DP's non-tile region carries a
	// low-alpha backdrop (the compose-under transparency model), and copying it
	// panel-wide put a visible dark film over the page (measured round 5). The
	// submitted rects are exactly the woven regions — copy those, leave every
	// other overlay pixel at the transparent clear. This is also occlusion-lite:
	// the overlay only ever owns pixels a weave actually claimed this frame.
	const float sx = (dst_w > 0 && mc->weave.out_w > 0) ? (float)dst_w / (float)mc->weave.out_w : 1.0f;
	const float sy = (dst_h > 0 && mc->weave.out_h > 0) ? (float)dst_h / (float)mc->weave.out_h : 1.0f;
	// Physical-rect mode: the submitted rects are LOGICAL window coords, but the
	// woven output is physical-sized — scale the source rects by out/logical.
	// Identity in normal mode (out == logical).
	const float rrx = (mc->weave.have_geometry && mc->weave.win_w > 0)
	                      ? (float)mc->weave.out_w / (float)mc->weave.win_w
	                      : 1.0f;
	const float rry = (mc->weave.have_geometry && mc->weave.win_h > 0)
	                      ? (float)mc->weave.out_h / (float)mc->weave.win_h
	                      : 1.0f;
	for (uint32_t i = 0; i < rect_count && rects != NULL; i++) {
		const struct xrt_rect *r = &rects[i];
		if (r->extent.w <= 0 || r->extent.h <= 0) {
			continue;
		}
		int32_t sx0 = (int32_t)((float)r->offset.w * rrx + 0.5f);
		int32_t sy0 = (int32_t)((float)r->offset.h * rry + 0.5f);
		int32_t sx1 = sx0 + (int32_t)((float)r->extent.w * rrx + 0.5f);
		int32_t sy1 = sy0 + (int32_t)((float)r->extent.h * rry + 0.5f);
		if (sx0 < 0) sx0 = 0;
		if (sy0 < 0) sy0 = 0;
		if (sx1 > (int32_t)mc->weave.out_w) sx1 = (int32_t)mc->weave.out_w;
		if (sy1 > (int32_t)mc->weave.out_h) sy1 = (int32_t)mc->weave.out_h;
		if (sx1 <= sx0 || sy1 <= sy0) {
			continue;
		}
		int32_t dx0 = dst_x + (int32_t)((float)sx0 * sx + 0.5f);
		int32_t dy0 = dst_y + (int32_t)((float)sy0 * sy + 0.5f);
		int32_t dx1 = dst_x + (int32_t)((float)sx1 * sx + 0.5f);
		int32_t dy1 = dst_y + (int32_t)((float)sy1 * sy + 0.5f);

		// Clip in DST space (overlay bounds now; occlusion pieces subtract
		// here too), then derive the source by the INVERSE mapping so a
		// clipped edge shifts the source with it instead of smearing.
		struct xrt_rect pieces[DXR_SAT_MAX_PIECES];
		uint32_t n_pieces = weave_satellite_clip_and_occlude(mc, dx0, dy0, dx1, dy1, pieces);
		for (uint32_t pi = 0; pi < n_pieces; pi++) {
			const struct xrt_rect *p = &pieces[pi];
			const int32_t px0 = p->offset.w, py0 = p->offset.h;
			const int32_t px1 = px0 + (int32_t)p->extent.w, py1 = py0 + (int32_t)p->extent.h;
			int32_t qx0 = (int32_t)((float)(px0 - dst_x) / sx + 0.5f);
			int32_t qy0 = (int32_t)((float)(py0 - dst_y) / sy + 0.5f);
			int32_t qx1 = (int32_t)((float)(px1 - dst_x) / sx + 0.5f);
			int32_t qy1 = (int32_t)((float)(py1 - dst_y) / sy + 0.5f);
			if (qx0 < 0) qx0 = 0;
			if (qy0 < 0) qy0 = 0;
			if (qx1 > (int32_t)mc->weave.out_w) qx1 = (int32_t)mc->weave.out_w;
			if (qy1 > (int32_t)mc->weave.out_h) qy1 = (int32_t)mc->weave.out_h;
			if (qx1 <= qx0 || qy1 <= qy0) {
				continue;
			}
			VkImageBlit blit = {
			    .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
			    .srcOffsets = {{qx0, qy0, 0}, {qx1, qy1, 1}},
			    .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
			    .dstOffsets = {{px0, py0, 0}, {px1, py1, 1}},
			};
			// NEAREST: at 1:1 this is exact-copy semantics with zero filter
			// risk; under a scale the physical-size weave is the real answer,
			// not a nicer filter.
			vk->vkCmdBlitImage(cmd, mc->weave.out_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			                   mc->weave.sat_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
			                   VK_FILTER_NEAREST);
		}
	}

	// Output back to the layout the weave path owns as its resting state
	// (#1387 defect 3: borrow-and-return, so out_layout stays true and the
	// caller's GENERAL cross-process read is unaffected when the satellite is
	// on but export is not suppressed); swapchain image to PRESENT.
	VkImageMemoryBarrier out_back = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .newLayout = mc->weave.out_layout,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = mc->weave.out_image,
	    .subresourceRange = range,
	};
	VkImageMemoryBarrier sc_to_present = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = mc->weave.sat_images[idx],
	    .subresourceRange = range,
	};
	VkImageMemoryBarrier post[2] = {out_back, sc_to_present};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
	                         NULL, 2, post);
	vk->vkEndCommandBuffer(cmd);

	VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkSubmitInfo submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &mc->weave.sat_acquire_sem,
	    .pWaitDstStageMask = &wait_stage,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	    .signalSemaphoreCount = 1,
	    .pSignalSemaphores = &mc->weave.sat_done_sem,
	};
	vk_queue_lock(vk->main_queue);
	ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit, mc->weave.sat_fence);
	vk_queue_unlock(vk->main_queue);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave satellite(#1277): blit submit: %s", vk_result_string(ret));
		weave_satellite_release(vk, mc);
		return;
	}
	// Same bounded synchronous contract as the weave itself.
	ret = vk->vkWaitForFences(vk->device, 1, &mc->weave.sat_fence, VK_TRUE, 1000ULL * 1000ULL * 1000ULL);
	vk->vkResetFences(vk->device, 1, &mc->weave.sat_fence);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave satellite(#1277): blit did not complete: %s", vk_result_string(ret));
		weave_satellite_release(vk, mc);
		return;
	}

	VkPresentInfoKHR present = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &mc->weave.sat_done_sem,
	    .swapchainCount = 1,
	    .pSwapchains = &mc->weave.sat_swapchain,
	    .pImageIndices = &idx,
	};
	vk_queue_lock(vk->main_queue);
	ret = vk->vkQueuePresentKHR(vk->main_queue->queue, &present);
	vk_queue_unlock(vk->main_queue);
	if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
		weave_satellite_release(vk, mc);
	} else if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
		U_LOG_E("weave satellite(#1277): present: %s", vk_result_string(ret));
		weave_satellite_release(vk, mc);
	} else {
		// #1387 defect 2: this client's pixels are now on the panel-global
		// overlay, and stay there until someone clears them.
		mc->weave.sat_presented = true;
	}
}

bool
comp_multi_weave_submit(struct xrt_compositor *xc,
                        xrt_graphics_buffer_handle_t in_handle,
                        int32_t rect_x,
                        int32_t rect_y,
                        uint32_t rect_w,
                        uint32_t rect_h,
                        uint32_t rect_count,
                        const struct xrt_rect *rects,
                        xrt_graphics_buffer_handle_t overlay_handle,
                        bool weave_frame_first,
                        const struct xrt_weave_atlas_layout *layout,
                        uint32_t flat_rect_count,
                        const struct xrt_rect *flat_rects,
                        uint32_t *out_width,
                        uint32_t *out_height,
                        uint64_t *out_fence_value,
                        struct xrt_eye_positions *out_eyes)
{
	// v8 (browser#88): accepted and ignored — the per-region hardware wish is
	// published through the D3D11 service's zone-wish channel and has no Android
	// counterpart yet. Ignoring it is CONFORMANT, not a stub: the wish is advisory
	// and hardware-only (ADR-027 D6), so the woven pixels are unaffected and the
	// panel simply stays as 3D as it was pre-v8.
	(void)flat_rect_count;
	(void)flat_rects;

	// Stage timing: entry of the handler's weave (see weave_stage_record).
	const uint64_t t_entry = os_monotonic_get_ns();

	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || in_handle == XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
		return false;
	}
	struct vk_bundle *vk = weave_get_vk(mc);
	if (vk == NULL) {
		return false;
	}

	// The handler hands us ownership of the AHardwareBuffer references the IPC
	// receive produced; we either adopt them into the caches or release them.
	xrt_graphics_buffer_handle_t input = in_handle;
	xrt_graphics_buffer_handle_t overlay = overlay_handle; // may be INVALID

	weave_ensure_mutex(mc);
	os_mutex_lock(&mc->weave.mutex);

	// XR_DXR_weave v20 sync_file state for THIS submit (see "sync_file weave"
	// above). All false / -1 for a caller that chained nothing, which leaves
	// every line below exactly as it was before v20.
	int acquire_fd = -1;           // owned here until imported, polled or closed
	bool want_release = false;     // the caller chained XrWeaveOutputSyncDXR
	bool sync_gpu = false;         // this frame runs the GPU chain
	bool acquire_imported = false; // acquire_fd now lives in sync_acquire_sem
	bool acquire_consumed = false; // ... and a submitted batch waits it
	bool dp_sync_armed = false;    // the DP took set_weave_sync for the next process_atlas
	bool atlas_done = false;       // process_atlas ran (the DP consumed the pair)
	bool dp_dropped = false;       // ... and reported the frame dropped
	bool capturing = false;        // #2501: this submit consumed a capture trigger
	uint64_t weave_start_ns = 0;   // v21: stamped right before process_atlas
	uint64_t weave_stated_ns = 0;  // v21: the scan-out published for this weave (0 = none)
	struct comp_weave_pf_statement weave_stated_all; // ... and what every predictor said
	U_ZERO(&weave_stated_all);
	const bool weave_joins = comp_weave_pf_begin_submit(&mc->weave.pf, weave_frame_first);
	U_ZERO(&mc->weave.pf_display);                    // v23: filled by weave_pf_publish when this weave publishes
	struct comp_multi_weave_android_frame *fr = NULL; // this submit's ring slot
	uint32_t fr_index = 0;
	// Stage stamps (0 = not reached): previous-slot GPU wait, record start,
	// process_atlas start / end, final submit start / completion.
	uint64_t t_wait0 = 0, t_wait1 = 0, t_rec0 = 0, t_dp0 = 0, t_dp1 = 0, t_sub0 = 0, t_sub1 = 0;

	bool ok = false;
	do {
		if (!weave_ensure_engine(vk, mc)) {
			break;
		}

		// v20 frame ring: record into the next slot, waiting only ITS previous
		// submit — the one frame_count submits back — before reusing its
		// command buffers and semaphores. With one slot this is the pre-ring
		// wait on the immediately previous weave, which held the caller's
		// thread for about one GPU frame. No-op for a caller that never asked
		// for a release fence (fence_pending is only ever set by one).
		fr_index = mc->weave.frame_next;
		fr = &mc->weave.frames[fr_index];
		t_wait0 = os_monotonic_get_ns();
		if (!weave_frame_wait(vk, fr)) {
			break;
		}
		t_wait1 = os_monotonic_get_ns();
		mc->weave.frame_next = (fr_index + 1) % mc->weave.frame_count;
		if (mc->weave.sync_dirty) {
			weave_sync_recreate_sems(vk, mc);
		}

		// v20: take this submit's sync request and decide how to honour it.
		if (mc->weave.sync_requested) {
			mc->weave.sync_requested = false;
			if (mc->weave.sync_have_acquire) {
				acquire_fd = mc->weave.sync_acquire_fd;
				mc->weave.sync_have_acquire = false;
				mc->weave.sync_acquire_fd = -1;
			}
			want_release = mc->weave.sync_want_release;
			mc->weave.sync_want_release = false;
			if (acquire_fd >= 0 || want_release) {
				const bool selfsub = xrt_display_processor_is_self_submitting(mc->weave.dp);
				enum weave_sync_mode mode;
				if (!weave_sync_fd_enabled()) {
					mode = WEAVE_SYNC_MODE_FALLBACK_KILLSWITCH;
				} else if (!weave_sync_ensure_sems(vk, mc)) {
					mode = WEAVE_SYNC_MODE_FALLBACK_NO_SYNC_FD;
				} else if (weave_satellite_wanted(mc)) {
					mode = WEAVE_SYNC_MODE_FALLBACK_SATELLITE; // presents after the fence
				} else if (selfsub && !weave_split_enabled()) {
					// The DP would submit before our pre-weave batch exists.
					mode = WEAVE_SYNC_MODE_FALLBACK_NO_SPLIT;
				} else {
					sync_gpu = true;
					// A self-submitting DP is confirmed (or not) by set_weave_sync below.
					mode = selfsub ? WEAVE_SYNC_MODE_NONE : WEAVE_SYNC_MODE_GPU_RECORDING_DP;
				}
				if (mode != WEAVE_SYNC_MODE_NONE) {
					weave_sync_log_mode(mc, mode);
				}
				if (!sync_gpu) {
					// v9 behaviour for this frame: the caller's GPU work is
					// done before ours starts.
					const bool signalled = weave_sync_poll_and_close(acquire_fd);
					acquire_fd = -1;
					if (!signalled) {
						break;
					}
				}
			}
		}

		// (Re)import the input on identity change. NOT pointer identity: every
		// IPC receive produces a fresh AHardwareBuffer * for the same buffer, so
		// the key is the system-wide buffer id (#1865, weave_ahb_id). On a hit the
		// per-call reference stays in `input` and is released at the end.
		const uint64_t input_id = weave_ahb_id((void *)input);
		if (mc->weave.in_image == VK_NULL_HANDLE ||
		    !weave_ahb_matches(mc->weave.in_ahb, mc->weave.in_ahb_id, (void *)input, input_id)) {
			// An earlier slot may still be reading the cached import.
			if (!weave_frames_wait_all(vk, mc)) {
				break;
			}
			weave_release_input(vk, mc);
			if (!weave_import_ahb(vk, (void *)input,
			                      XRT_SWAPCHAIN_USAGE_SAMPLED | XRT_SWAPCHAIN_USAGE_TRANSFER_SRC,
			                      &mc->weave.in_image, &mc->weave.in_memory, &mc->weave.in_view,
			                      &mc->weave.in_w, &mc->weave.in_h, "input")) {
				break;
			}
			mc->weave.in_ahb = (void *)input; // adopt the reference
			mc->weave.in_ahb_id = input_id;
			mc->weave.in_first_use = true;
			const uint32_t n = mc->weave.in_imports++;
			if (n == 0 || (n % 300) == 0) {
				U_LOG_W("weave(#1036) input import #%u (%ux%u, id=%" PRIu64 ")", n + 1, mc->weave.in_w,
				        mc->weave.in_h, input_id);
			}
			input = XRT_GRAPHICS_BUFFER_HANDLE_INVALID; // ownership transferred
		}

		// v4 overlay: same, into the SEPARATE overlay cache.
		//
		// XR_DXR_weave v18 (browser-pvt#226), two rules the desktop-Linux engine
		// has had since v16 and the D3D11 service always had:
		//  1. PER SUBMIT. The cache is keyed by buffer identity because the
		//     caller re-sends the same AHardwareBuffer every frame, but a cached
		//     import is NOT a standing overlay: a submit that chains none is woven
		//     with none. Before v18 the last imported overlay was composited on
		//     every later submit, so a caller that stops sending one (the
		//     browser's whole-page overlay switches itself off while the page
		//     scrolls) got its last page composited over a page that had moved.
		//  2. REFUSE, don't drop. A chained overlay that cannot be imported
		//     refuses the submit HERE, before anything is recorded, so the woven
		//     output is left exactly as the previous accepted submit left it. A
		//     caller that hands its whole 2D over as the overlay reads "accepted
		//     with the overlay chained" as "composited" and presents the woven
		//     output as the frame; before v18 that frame would have had its 2D
		//     missing.
		mc->weave.overlay_this_submit = overlay != XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
		const uint64_t overlay_id = weave_ahb_id((void *)overlay);
		if (overlay != XRT_GRAPHICS_BUFFER_HANDLE_INVALID &&
		    (mc->weave.overlay_image == VK_NULL_HANDLE ||
		     !weave_ahb_matches(mc->weave.overlay_ahb, mc->weave.overlay_ahb_id, (void *)overlay, overlay_id))) {
			// An earlier slot may still be reading the cached import.
			if (!weave_frames_wait_all(vk, mc)) {
				break;
			}
			weave_release_overlay(vk, mc);
			if (weave_import_ahb(
			        vk, (void *)overlay,
			        XRT_SWAPCHAIN_USAGE_SAMPLED | XRT_SWAPCHAIN_USAGE_TRANSFER_SRC, // #2501 capture
			        &mc->weave.overlay_image, &mc->weave.overlay_memory, &mc->weave.overlay_view,
			        &mc->weave.overlay_w, &mc->weave.overlay_h, "overlay")) {
				mc->weave.overlay_ahb = (void *)overlay;
				mc->weave.overlay_ahb_id = overlay_id;
				mc->weave.overlay_first_use = true;
				overlay = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
				// Throttled: a producer that really does change buffers every frame
				// must not turn this into a per-frame WARN (#1865).
				const uint32_t n = mc->weave.overlay_imports++;
				if (n == 0 || (n % 300) == 0) {
					U_LOG_W("weave(#1036) v4: overlay import #%u cached (%ux%u, id=%" PRIu64 ")", n + 1,
					        mc->weave.overlay_w, mc->weave.overlay_h, overlay_id);
				}
			} else {
				const uint32_t n = mc->weave.overlay_refusals++;
				if (n == 0 || (n % 300) == 0) {
					U_LOG_W("weave(#1036) v18: overlay import failed — submit REFUSED, woven output "
					        "untouched (refusals=%u)",
					        n + 1);
				}
				break;
			}
		}

		// Spec-v6 N-view atlas (#774): the caller already packed the atlas the way
		// every DisplayXR app does — tiles contiguous from the top-left at
		// (content_view_w, content_view_h) in a worst-case-sized input (ADR-010).
		// No SBS scratch, no per-rect unpack blits, no firstChunk clear: crop the
		// top-left packed region if the worst case is bigger (ADR-030
		// crop-before-DP) and weave once.
		const bool nview = (layout != NULL && layout->view_count > 0);
		uint32_t cvw = 0, cvh = 0, packed_w = 0, packed_h = 0;
		if (nview) {
			cvw = layout->content_view_w;
			cvh = layout->content_view_h;
			packed_w = layout->tile_columns * cvw;
			packed_h = layout->tile_rows * cvh;
			if (packed_w > mc->weave.in_w || packed_h > mc->weave.in_h) {
				U_LOG_E("weave(#1036) v6: packed region %ux%u exceeds input atlas %ux%u "
				        "(views=%u grid=%ux%u content=%ux%u)",
				        packed_w, packed_h, mc->weave.in_w, mc->weave.in_h, layout->view_count,
				        layout->tile_columns, layout->tile_rows, cvw, cvh);
				break;
			}
		}

		// Satellite physical-rect weave (#1277 P0, second half): under an OEM
		// container scale the window's PIXELS ON PANEL are logical*scale, and a
		// weave computed at logical size then resampled is destroyed. When the
		// satellite presents (and only then — the in-app path returns the
		// output to a caller that expects logical dims), weave at the PHYSICAL
		// size: output + scratch sized *scale, content blits scaled INTO the
		// atlas, the DP phase slot fed the physical rect, and the overlay blit
		// becomes 1:1 (the present path's ratios collapse automatically since
		// out dims == physical). Factor from debug.dxr.satellite_scale until
		// the platform exposes the real container scale (OEM-asks list).
		// Batch path only: legacy clients keep logical semantics.
		float sat_pscale = 1.0f;
		if (weave_satellite_wanted(mc) && rect_count > 0) {
			sat_pscale = weave_satellite_effective_scale(mc);
			if (sat_pscale != 1.0f) {
				static float logged_pscale = -1.0f;
				if (logged_pscale != sat_pscale) {
					logged_pscale = sat_pscale;
					U_LOG_W("weave satellite(#1277): PHYSICAL-RECT weave, scale %.3f "
					        "(window %d,%d %ux%u vs panel %ux%u)",
					        (double)sat_pscale, mc->weave.win_x, mc->weave.win_y,
					        mc->weave.win_w, mc->weave.win_h, mc->weave.sat_panel_w,
					        mc->weave.sat_panel_h);
				}
			}
		}

		// Output dims: v6 = one content view; batch = the (window-client-sized)
		// input; legacy = rect offset+extent.
		uint32_t want_w = 0, want_h = 0;
		if (nview) {
			want_w = cvw;
			want_h = cvh;
		} else if (rect_count > 0) {
			want_w = (uint32_t)((float)mc->weave.in_w * sat_pscale + 0.5f);
			want_h = (uint32_t)((float)mc->weave.in_h * sat_pscale + 0.5f);
		} else {
			want_w = (uint32_t)rect_x + rect_w;
			want_h = (uint32_t)rect_y + rect_h;
		}
		if (want_w == 0 || want_h == 0) {
			break;
		}

		// (Re)allocate output (+ SBS scratch on the non-v6 paths) on resize.
		if (mc->weave.out_image == VK_NULL_HANDLE || mc->weave.out_w != want_w || mc->weave.out_h != want_h) {
			// Never yank resources out from under in-flight GPU work.
			vk_queue_lock(vk->main_queue);
			vk->vkQueueWaitIdle(vk->main_queue->queue);
			vk_queue_unlock(vk->main_queue);
			weave_release_output(vk, mc);
			weave_release_scratch(vk, mc);
			if (!weave_create_output(vk, mc, want_w, want_h)) {
				break;
			}
			if (!nview) {
				if (!weave_create_local(vk, want_w * 2, want_h, &mc->weave.sbs_image,
				                        &mc->weave.sbs_memory, &mc->weave.sbs_view)) {
					break;
				}
				mc->weave.sbs_w = want_w * 2;
				mc->weave.sbs_h = want_h;
				mc->weave.sbs_first_use = true;
			}
			// The first output is a WARN; a re-allocation follows every resize step.
			U_LOG_IFL((mc->weave.out_allocs_logged == 0 ? U_LOGGING_WARN : U_LOGGING_INFO),
			          u_log_get_global_level(), "weave(#1036): output %ux%u (%s layout)", want_w, want_h,
			          nview ? "v6 N-view" : (rect_count > 0 ? "v3 batch" : "legacy"));
			mc->weave.out_allocs_logged++;
		}

		// v6 crop staging: (re)create when the packed region is smaller than the
		// input (the common ADR-010 case). Zero-copy (packed == input) samples the
		// input directly and needs no crop image.
		const bool v6_zero_copy = nview && (packed_w == mc->weave.in_w && packed_h == mc->weave.in_h);
		if (nview && !v6_zero_copy &&
		    (mc->weave.crop_image == VK_NULL_HANDLE || mc->weave.crop_w != packed_w ||
		     mc->weave.crop_h != packed_h)) {
			vk_queue_lock(vk->main_queue);
			vk->vkQueueWaitIdle(vk->main_queue->queue);
			vk_queue_unlock(vk->main_queue);
			weave_release_crop(vk, mc);
			if (!weave_create_local(vk, packed_w, packed_h, &mc->weave.crop_image, &mc->weave.crop_memory,
			                        &mc->weave.crop_view)) {
				break;
			}
			mc->weave.crop_w = packed_w;
			mc->weave.crop_h = packed_h;
			mc->weave.crop_first_use = true;
		}

		// #2501: file-trigger capture. One poll per submit; only a submit that
		// consumed a trigger records readbacks (input / atlas / overlay / woven)
		// and writes the PNGs after its own completion. A capturing submit
		// completes synchronously, so its readback buffers are idle before any
		// later submit (whatever its ring slot) can poll again.
		pthread_once(&weave_capture_dir_once, weave_capture_resolve_dir);
		capturing = comp_multi_weave_capture_begin(&mc->weave.capture, vk);

		// ---- Record ----
		t_rec0 = os_monotonic_get_ns();
		VkCommandBuffer cmd = fr->cmd;
		vk->vkResetCommandBuffer(cmd, 0);
		VkCommandBufferBeginInfo begin = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};
		if (vk->vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
			break;
		}

		VkImageSubresourceRange range = {
		    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};

		// #2501: the caller's buffer as received. It rests in GENERAL between
		// submits; a freshly imported one is still UNDEFINED (its first barrier
		// below discards), so the import frame records no input stage.
		if (capturing && !mc->weave.in_first_use) {
			comp_multi_weave_capture_record(&mc->weave.capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_INPUT,
			                                mc->weave.in_image, mc->weave.in_w, mc->weave.in_h,
			                                WEAVE_VK_FORMAT, VK_IMAGE_LAYOUT_GENERAL,
			                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT);
		}

		VkImage dp_src_image = mc->weave.sbs_image;
		VkImageView dp_src_view = mc->weave.sbs_view;
		uint32_t atlas_view_w = mc->weave.out_w;
		uint32_t atlas_view_h = mc->weave.out_h;
		uint32_t grid_cols = 2, grid_rows = 1;

		if (nview) {
			if (v6_zero_copy) {
				// The packed atlas fills the input exactly — sample it directly.
				VkImageMemoryBarrier in_to_read = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .oldLayout = mc->weave.in_first_use ? VK_IMAGE_LAYOUT_UNDEFINED
				                                        : VK_IMAGE_LAYOUT_GENERAL,
				    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .image = mc->weave.in_image,
				    .subresourceRange = range,
				};
				mc->weave.in_first_use = false;
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &in_to_read);
				dp_src_image = mc->weave.in_image;
				dp_src_view = mc->weave.in_view;
			} else {
				// Crop the top-left packed region — tiles are contiguous, so it is
				// a single rectangle: ONE box copy, not a per-tile gather.
				VkImageMemoryBarrier in_to_src = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
				    .oldLayout = mc->weave.in_first_use ? VK_IMAGE_LAYOUT_UNDEFINED
				                                        : VK_IMAGE_LAYOUT_GENERAL,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				    .image = mc->weave.in_image,
				    .subresourceRange = range,
				};
				mc->weave.in_first_use = false;
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &in_to_src);

				VkImageMemoryBarrier crop_to_dst = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .oldLayout = mc->weave.crop_first_use ? VK_IMAGE_LAYOUT_UNDEFINED
				                                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .image = mc->weave.crop_image,
				    .subresourceRange = range,
				};
				mc->weave.crop_first_use = false;
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &crop_to_dst);

				VkImageCopy copy = {
				    .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
				    .srcOffset = {0, 0, 0},
				    .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
				    .dstOffset = {0, 0, 0},
				    .extent = {packed_w, packed_h, 1},
				};
				vk->vkCmdCopyImage(cmd, mc->weave.in_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				                   mc->weave.crop_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

				VkImageMemoryBarrier crop_to_read = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .image = mc->weave.crop_image,
				    .subresourceRange = range,
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &crop_to_read);
				dp_src_image = mc->weave.crop_image;
				dp_src_view = mc->weave.crop_view;
			}
			atlas_view_w = cvw;
			atlas_view_h = cvh;
			grid_cols = layout->tile_columns;
			grid_rows = layout->tile_rows;
		} else if (weave_rect_scoped_wanted(mc) && weave_unsqueeze_ready(vk, mc)) {
			// Rect-scoped batch record (debug.dxr.weave_rect_scoped, default ON).
			// Same scratch contents as the copy+blit path below, bought for the
			// rects' pixels instead of the window's: (1) the scratch is cleared
			// only where an earlier frame wrote and this frame does not — it is
			// otherwise transparent already, which is exactly what the whole-image
			// firstChunk clear guaranteed; (2) each eye is un-squeezed by ONE
			// draw sampling the input with the sample point clamped to the half-
			// rect's outermost texel centres — the clamp the per-eye staging image
			// existed to provide — so there is no staging copy and no staging
			// image to reallocate (and vkQueueWaitIdle for) when a rect resizes.
			struct xrt_rect legacy_rect = {
			    .offset = {.w = 0, .h = 0},
			    .extent = {.w = (int)want_w, .h = (int)want_h},
			};
			const struct xrt_rect *src_rects = rect_count > 0 ? rects : &legacy_rect;
			uint32_t src_count = rect_count > 0 ? rect_count : 1;
			if (src_count > COMP_MULTI_WEAVE_EYE_STAGE_SLOTS) {
				src_count = COMP_MULTI_WEAVE_EYE_STAGE_SLOTS; // The IPC server already rejects more.
			}
			struct vk_local2d_clamped_copy copies[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
			VkRect2D written[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
			uint32_t copy_count = 0;
			for (uint32_t i = 0; i < src_count; i++) {
				// xrt_offset names its fields w/h; they hold x/y here.
				const int32_t rx = src_rects[i].offset.w;
				const int32_t ry = src_rects[i].offset.h;
				const int32_t rw = src_rects[i].extent.w;
				const int32_t rh = src_rects[i].extent.h;
				if (rw <= 0 || rh <= 0 || rx < 0 || ry < 0 || (uint32_t)(rx + rw) > mc->weave.in_w ||
				    (uint32_t)(ry + rh) > mc->weave.in_h) {
					continue;
				}
				const int32_t half = rw / 2;
				if (half <= 0) {
					continue;
				}
				const int32_t dx0 = (int32_t)((float)rx * sat_pscale + 0.5f);
				const int32_t dy0 = (int32_t)((float)ry * sat_pscale + 0.5f);
				const int32_t dx1 = (int32_t)((float)(rx + rw) * sat_pscale + 0.5f);
				const int32_t dy1 = (int32_t)((float)(ry + rh) * sat_pscale + 0.5f);
				if (dx1 <= dx0 || dy1 <= dy0) {
					continue;
				}
				const int32_t src_x[2] = {rx, rx + half};
				const int32_t src_w[2] = {half, rw - half};
				const int32_t tile_x[2] = {0, (int32_t)mc->weave.out_w};
				for (uint32_t e = 0; e < 2; e++) {
					copies[copy_count] = (struct vk_local2d_clamped_copy){
					    .dst_x = tile_x[e] + dx0,
					    .dst_y = dy0,
					    .dst_w = (uint32_t)(dx1 - dx0),
					    .dst_h = (uint32_t)(dy1 - dy0),
					    .src_x = src_x[e],
					    .src_y = ry,
					    .src_w = (uint32_t)src_w[e],
					    .src_h = (uint32_t)rh,
					};
					written[copy_count] =
					    (VkRect2D){{copies[copy_count].dst_x, dy0},
					               {copies[copy_count].dst_w, copies[copy_count].dst_h}};
					copy_count++;
				}
			}

			// What to clear. A fresh scratch (UNDEFINED contents) is cleared whole
			// whatever chunk this is; otherwise only the first chunk of a frame
			// clears — the rects an earlier frame wrote, minus this chunk's.
			const bool fresh = mc->weave.sbs_first_use;
			bool full_clear = fresh || (weave_frame_first && mc->weave.sbs_dirty_full);
			VkRect2D clears[64];
			uint32_t clear_count = 0;
			if (weave_frame_first && !full_clear) {
				for (uint32_t d = 0; d < mc->weave.sbs_dirty_count && !full_clear; d++) {
					uint32_t n = weave_rect_subtract(mc->weave.sbs_dirty[d], written, copy_count,
					                                 &clears[clear_count], 64 - clear_count);
					if (n == UINT32_MAX) {
						full_clear = true;
					} else {
						clear_count += n;
					}
				}
			}
			if (full_clear) {
				clear_count = 0;
			}
			// Track what the scratch now holds outside "transparent".
			if (full_clear || weave_frame_first) {
				mc->weave.sbs_dirty_count = 0;
				mc->weave.sbs_dirty_full = false;
			}
			for (uint32_t k = 0; k < copy_count; k++) {
				if (mc->weave.sbs_dirty_count >= COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2) {
					mc->weave.sbs_dirty_full = true; // Next frame clears it all.
					break;
				}
				mc->weave.sbs_dirty[mc->weave.sbs_dirty_count++] = written[k];
			}

			// Input: GENERAL -> SHADER_READ for the draw (external writes visible).
			VkImageMemoryBarrier in_to_read = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
			    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
			    .oldLayout = mc->weave.in_first_use ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
			    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    .image = mc->weave.in_image,
			    .subresourceRange = range,
			};
			mc->weave.in_first_use = false;
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1,
			                         &in_to_read);

			// Scratch: (UNDEFINED | SHADER_READ from the last DP sample) ->
			// [TRANSFER_DST + whole clear] -> COLOR_ATTACHMENT (LOAD keeps the rest).
			VkImageLayout sbs_layout =
			    fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			mc->weave.sbs_first_use = false;
			if (full_clear) {
				VkImageMemoryBarrier sbs_to_dst = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .oldLayout = sbs_layout,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .image = mc->weave.sbs_image,
				    .subresourceRange = range,
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &sbs_to_dst);
				VkClearColorValue sbs_transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
				vk->vkCmdClearColorImage(cmd, mc->weave.sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				                         &sbs_transparent, 1, &range);
				sbs_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			}
			VkImageMemoryBarrier sbs_to_attach = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = full_clear ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT,
			    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			    .oldLayout = sbs_layout,
			    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			    .image = mc->weave.sbs_image,
			    .subresourceRange = range,
			};
			vk->vkCmdPipelineBarrier(
			    cmd, full_clear ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &sbs_to_attach);

			if (copy_count > 0 || clear_count > 0) {
				(void)vk_local2d_composite_begin_frame_slot(&mc->weave.unsqueeze, vk, fr_index);
				if (!vk_local2d_composite_clamped_copy(
				        &mc->weave.unsqueeze, vk, cmd, mc->weave.sbs_fb, mc->weave.sbs_w,
				        mc->weave.sbs_h, mc->weave.in_view, mc->weave.in_w, mc->weave.in_h, clears,
				        clear_count, copies, copy_count)) {
					static bool logged = false;
					if (!logged) {
						logged = true;
						U_LOG_E(
						    "weave(#1036): rect-scoped un-squeeze recorded nothing (%u copies, "
						    "%u clears)",
						    copy_count, clear_count);
					}
					mc->weave.sbs_dirty_full = true;
				}
			}

			// Scratch -> SHADER_READ for the DP sample; input back to GENERAL so
			// the next frame's barrier and the caller's external writes agree.
			VkImageMemoryBarrier post[2] = {
			    {
			        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
			        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			        .image = mc->weave.sbs_image,
			        .subresourceRange = range,
			    },
			    {
			        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
			        .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
			        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
			        .image = mc->weave.in_image,
			        .subresourceRange = range,
			    },
			};
			vk->vkCmdPipelineBarrier(
			    cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
			    NULL, 2, post);
		} else {
			// Copy+blit batch record (debug.dxr.weave_rect_scoped=0, or the clamped
			// draw is unavailable). The old path's scratch is not tracked by the
			// rect-scoped dirty list, so the next scoped frame clears it whole.
			mc->weave.sbs_dirty_full = true;

			// Input: keep GENERAL across frames (UNDEFINED would discard the caller's
			// pixels); the barrier makes external writes visible.
			VkImageMemoryBarrier in_barrier = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
			    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
			    .oldLayout = mc->weave.in_first_use ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
			    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
			    .image = mc->weave.in_image,
			    .subresourceRange = range,
			};
			mc->weave.in_first_use = false;
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &in_barrier);

			// Scratch -> TRANSFER_DST (persists across frames: stale regions from
			// closed elements re-weave harmlessly; the caller composites back only its
			// current rects — same contract as the Windows output).
			VkImageMemoryBarrier sbs_to_dst = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
			    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			    .oldLayout = mc->weave.sbs_first_use ? VK_IMAGE_LAYOUT_UNDEFINED
			                                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			    .image = mc->weave.sbs_image,
			    .subresourceRange = range,
			};
			mc->weave.sbs_first_use = false;
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &sbs_to_dst);

			// v5 firstChunk (browser#22): clear the SBS scratch to premultiplied
			// transparent on the first submit of a frame, so regions BETWEEN the woven
			// tiles come out alpha 0 instead of stale.
			if (weave_frame_first) {
				VkClearColorValue sbs_transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
				vk->vkCmdClearColorImage(cmd, mc->weave.sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				                         &sbs_transparent, 1, &range);
				// Order the whole-image clear before the per-rect blits (both TRANSFER
				// writes to overlapping regions — no implicit ordering within a stage).
				VkImageMemoryBarrier clear_to_blit = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .image = mc->weave.sbs_image,
				    .subresourceRange = range,
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &clear_to_blit);
			}

			// Un-squeeze each rect's SBS halves into the two atlas tiles: left half ->
			// left tile at the rect's window position (stretched to full rect width),
			// right half -> right tile offset by out_w. A LINEAR blit clamps at the
			// edge of the whole SOURCE IMAGE, not at srcOffsets, so stretching straight
			// out of the input would read 25 % of the texel beyond each half-rect (the
			// caller's never-cleared ring on the outer edges = a dark 1-px border; the
			// other eye at the midline). Each half is therefore first copied 1:1 into
			// an image of exactly its size and that WHOLE image is stretched: the edge
			// clamp is then the half-rect's own outermost texel centres. Odd widths
			// keep the split they always had: left = rw / 2, right = the rest.
			struct xrt_rect legacy_rect = {
			    .offset = {.w = 0, .h = 0},
			    .extent = {.w = (int)want_w, .h = (int)want_h},
			};
			const struct xrt_rect *blit_rects = rect_count > 0 ? rects : &legacy_rect;
			uint32_t blit_count = rect_count > 0 ? rect_count : 1;
			if (blit_count > COMP_MULTI_WEAVE_EYE_STAGE_SLOTS) {
				blit_count = COMP_MULTI_WEAVE_EYE_STAGE_SLOTS; // The IPC server already rejects more.
			}

			VkImageBlit eye_blits[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
			VkImage
			    eye_src[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2]; // VK_NULL_HANDLE = straight from the input.
			VkImage stage_images[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
			VkImageCopy stage_copies[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
			VkImageMemoryBarrier stage_barriers[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
			uint32_t eye_count = 0;
			uint32_t staged_count = 0;
			const VkImageSubresourceLayers color_layer = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			                                              .layerCount = 1};

			for (uint32_t i = 0; i < blit_count; i++) {
				// xrt_offset names its fields w/h; they hold x/y here.
				int32_t rx = blit_rects[i].offset.w;
				int32_t ry = blit_rects[i].offset.h;
				int32_t rw = blit_rects[i].extent.w;
				int32_t rh = blit_rects[i].extent.h;
				if (rw <= 0 || rh <= 0) {
					continue;
				}
				// Clamp to the input.
				if (rx < 0 || ry < 0 || (uint32_t)(rx + rw) > mc->weave.in_w ||
				    (uint32_t)(ry + rh) > mc->weave.in_h) {
					continue;
				}
				int32_t half = rw / 2;
				if (half <= 0) {
					continue;
				}

				// Physical-rect mode: content lands in the (physical-sized) atlas
				// at scaled coordinates; identity when sat_pscale == 1.
				const int32_t dx0 = (int32_t)((float)rx * sat_pscale + 0.5f);
				const int32_t dy0 = (int32_t)((float)ry * sat_pscale + 0.5f);
				const int32_t dx1 = (int32_t)((float)(rx + rw) * sat_pscale + 0.5f);
				const int32_t dy1 = (int32_t)((float)(ry + rh) * sat_pscale + 0.5f);
				const int32_t src_x[2] = {rx, rx + half};
				const int32_t src_w[2] = {half, rw - half};
				const int32_t tile_x[2] = {0, (int32_t)mc->weave.out_w}; // Right tile (+out_w).
				for (uint32_t e = 0; e < 2; e++) {
					VkImage stage = weave_eye_stage_get(vk, mc, i, e, (uint32_t)src_w[e],
					                                    (uint32_t)rh, WEAVE_VK_FORMAT);
					eye_blits[eye_count] = (VkImageBlit){
					    .srcSubresource = color_layer,
					    .srcOffsets = {{src_x[e], ry, 0}, {src_x[e] + src_w[e], ry + rh, 1}},
					    .dstSubresource = color_layer,
					    .dstOffsets = {{tile_x[e] + dx0, dy0, 0}, {tile_x[e] + dx1, dy1, 1}},
					};
					if (stage != VK_NULL_HANDLE) {
						// Stretch the WHOLE staged image instead of the input sub-rect.
						eye_blits[eye_count].srcOffsets[0] = (VkOffset3D){0, 0, 0};
						eye_blits[eye_count].srcOffsets[1] = (VkOffset3D){src_w[e], rh, 1};
						stage_images[staged_count] = stage;
						stage_copies[staged_count] = (VkImageCopy){
						    .srcSubresource = color_layer,
						    .srcOffset = {src_x[e], ry, 0},
						    .dstSubresource = color_layer,
						    .dstOffset = {0, 0, 0},
						    .extent = {(uint32_t)src_w[e], (uint32_t)rh, 1},
						};
						// Fully overwritten by the copy: discard from UNDEFINED. The
						// TRANSFER src scope orders it after an earlier submit's
						// stretch read of the same image (WAR — execution only).
						stage_barriers[staged_count] = (VkImageMemoryBarrier){
						    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
						    .srcAccessMask = 0,
						    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
						    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
						    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
						    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
						    .image = stage,
						    .subresourceRange = range,
						};
						staged_count++;
					}
					eye_src[eye_count] = stage;
					eye_count++;
				}
			}

			if (staged_count > 0) {
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
				                         staged_count, stage_barriers);
				for (uint32_t k = 0; k < staged_count; k++) {
					vk->vkCmdCopyImage(cmd, mc->weave.in_image, VK_IMAGE_LAYOUT_GENERAL,
					                   stage_images[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
					                   &stage_copies[k]);
				}
				// Copy writes -> stretch reads.
				for (uint32_t k = 0; k < staged_count; k++) {
					stage_barriers[k].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					stage_barriers[k].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
					stage_barriers[k].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
					stage_barriers[k].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				}
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
				                         staged_count, stage_barriers);
			}

			// Stretches, in rect order (a later rect still overwrites an overlapping
			// earlier one).
			for (uint32_t k = 0; k < eye_count; k++) {
				const bool staged = eye_src[k] != VK_NULL_HANDLE;
				VkImage src = staged ? eye_src[k] : mc->weave.in_image;
				VkImageLayout src_layout =
				    staged ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
				vk->vkCmdBlitImage(cmd, src, src_layout, mc->weave.sbs_image,
				                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &eye_blits[k],
				                   VK_FILTER_LINEAR);
			}

			// Scratch -> SHADER_READ for the DP sample.
			VkImageMemoryBarrier sbs_to_read = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
			    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    .image = mc->weave.sbs_image,
			    .subresourceRange = range,
			};
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
			                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1,
			                         &sbs_to_read);
		} // end !nview (legacy/batch SBS record)

		// Output -> COLOR_ATTACHMENT (fully re-rendered every submit, so the
		// discard from UNDEFINED is fine).
		VkImageMemoryBarrier out_to_attach = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .image = mc->weave.out_image,
		    .subresourceRange = range,
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1,
		                         &out_to_attach);

		// Per-window weave phase (#1033 / ADR-036 D6): the interlace phase is
		// absolute-screen, so hand the DP the present-owner's client rect on the
		// panel before the weave. Sticky on the DP side and deduped there, but
		// re-asserted every submit so a DP created later never misses it. No
		// geometry (or a DP without the slot) = display-scoped, which is correct
		// only for a full-screen window at the panel origin.
		if (mc->weave.have_geometry) {
			// Physical-rect mode scales the on-panel client size; origin is
			// already physical (the geometry feed reports screen coordinates).
			const uint32_t dp_w = (uint32_t)((float)mc->weave.win_w * sat_pscale + 0.5f);
			const uint32_t dp_h = (uint32_t)((float)mc->weave.win_h * sat_pscale + 0.5f);
			bool fed = xrt_display_processor_vk_set_window_screen_rect(
			    (struct xrt_display_processor_vk *)mc->weave.dp, mc->weave.win_x, mc->weave.win_y,
			    dp_w, dp_h, mc->weave.win_display_id);
			if (mc->weave.geometry_dirty) {
				// Dirty on every drag step: WARN once per verdict, INFO after.
				mc->weave.geometry_dirty = false;
				const int verdict = fed ? 1 : 2;
				U_LOG_IFL((mc->weave.rect_fed_logged != verdict ? U_LOGGING_WARN : U_LOGGING_INFO),
				          u_log_get_global_level(), "weave(#1036): window rect %s the DP phase slot",
				          fed ? "fed to" : "NOT accepted by");
				mc->weave.rect_fed_logged = verdict;
			}
		}

		// SELF-SUBMITTING DP ORDERING (the one-frame scroll-trail root cause).
		// A self-submitting DP (Leia CNSDK: is_self_submitting == true) submits
		// its interlace batch to the queue DURING process_atlas — i.e. BEFORE the
		// cmd buffer holding THIS frame's input blits into the SBS scratch is
		// submitted (below). Batches execute in submission order, so the
		// interlacer sampled the scratch BEFORE this frame's blits executed and
		// wove LAST frame's tiles at LAST frame's positions — a clean, exactly
		// one-frame positional trail under scroll (invisible at rest because the
		// scratch then holds identical pixels). sim_display records its weave
		// INTO cmd and was never affected. Fix: flush the pre-weave batch to the
		// queue first; same-queue submission order then guarantees the DP's
		// self-submitted batch executes after it. No CPU wait needed here — the
		// existing fence on the final batch still provides the synchronous
		// completion contract for the whole frame.
		// Kill-switch: debug.xrt.DXR_ANDROID_WEAVE_SPLIT=0 restores the old
		// single-submission behaviour.
		// 2D under the lens (ADR-027 Amendment): offer the v4 overlay to the DP so
		// it composites the layer INSIDE the weave and band-limits it for the lens,
		// instead of the post-weave blend below (which aliases per eye wherever the
		// lens is on). Only when the layer is exactly the process_atlas target size
		// (the slot's contract; the satellite physical-rect and v6 N-view targets
		// are not window-sized). The layer is put in SHADER_READ_ONLY here, BEFORE
		// the self-submit split, so it is ready when a self-submitting DP (CNSDK)
		// samples it during process_atlas. A DP that declines leaves the post-weave
		// blend to do exactly what it did before. Per submit (#1835): the import
		// is cached by AHB pointer, so a submit that chains no overlay must not
		// hand the DP the last one.
		// #2501: the atlas the DP is about to consume (SBS scratch / v6 crop / the
		// zero-copy input, all in SHADER_READ_ONLY here). Recorded before the
		// self-submitting split, so it reads what the DP reads.
		if (capturing) {
			uint32_t src_w = mc->weave.sbs_w, src_h = mc->weave.sbs_h;
			if (dp_src_image == mc->weave.crop_image) {
				src_w = mc->weave.crop_w;
				src_h = mc->weave.crop_h;
			} else if (dp_src_image == mc->weave.in_image) {
				src_w = mc->weave.in_w;
				src_h = mc->weave.in_h;
			}
			comp_multi_weave_capture_record(
			    &mc->weave.capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_ATLAS, dp_src_image, src_w, src_h,
			    WEAVE_VK_FORMAT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
		}

		struct xrt_display_processor_vk *dp_vk = (struct xrt_display_processor_vk *)mc->weave.dp;
		bool ov_in_dp = false;
		if (mc->weave.overlay_image != VK_NULL_HANDLE && mc->weave.overlay_this_submit &&
		    mc->weave.overlay_w == mc->weave.out_w &&
		    mc->weave.overlay_h == mc->weave.out_h && xrt_display_processor_vk_supports_overlay_2d(dp_vk)) {
			VkImageMemoryBarrier ov_to_read = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
			    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
			    .oldLayout = mc->weave.overlay_first_use ? VK_IMAGE_LAYOUT_UNDEFINED
			                                             : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    .image = mc->weave.overlay_image,
			    .subresourceRange = range,
			};
			mc->weave.overlay_first_use = false;
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                         0, 0, NULL, 0, NULL, 1, &ov_to_read);
			// #2501: the 2D layer exactly as handed to the DP.
			if (capturing) {
				comp_multi_weave_capture_record(
				    &mc->weave.capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_OVERLAY,
				    mc->weave.overlay_image, mc->weave.overlay_w, mc->weave.overlay_h, WEAVE_VK_FORMAT,
				    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				    VK_ACCESS_SHADER_READ_BIT);
			}
			// v15 strength first: the D3D11 / Linux order.
			xrt_display_processor_vk_set_overlay_2d_filter_strength(dp_vk, weave_filter_strength(mc));
			ov_in_dp = xrt_display_processor_vk_set_overlay_2d(
			    dp_vk, mc->weave.overlay_view, (VkFormat_XDP)WEAVE_VK_FORMAT, mc->weave.overlay_w,
			    mc->weave.overlay_h, XRT_ATLAS_ENCODING_ENCODED, mc->weave.overlay_unchanged);
		}
		if (mc->weave.overlay_image != VK_NULL_HANDLE && mc->weave.overlay_this_submit) {
			const uint8_t verdict = ov_in_dp ? 2u : 1u;
			if (verdict != mc->weave.overlay_in_dp) {
				mc->weave.overlay_in_dp = verdict;
				U_LOG_W("weave(#1036) v4: 2D overlay %ux%u (target %ux%u) -> %s", mc->weave.overlay_w,
				        mc->weave.overlay_h, mc->weave.out_w, mc->weave.out_h,
				        ov_in_dp ? "composited by the DP inside the weave (2D under the lens)"
				                 : "runtime post-weave premul-over blend");
			}
		}

		bool weave_split = weave_split_enabled() && xrt_display_processor_is_self_submitting(mc->weave.dp);

		// v20, self-submitting DP: its interlace batch sits between our two
		// batches, so it has to wait pre_sem (our pre-weave batch, which reads
		// the input) and signal dp_sem (its last target write) for the chain to
		// hold without a CPU wait. Armed before the pre-weave submit — only
		// set_target_color_view lies between here and process_atlas. A DP that
		// lacks the slot or declines it gets the v9 frame.
		if (sync_gpu && weave_split) {
			if (xrt_display_processor_vk_set_weave_sync(dp_vk, (VkSemaphore_XDP)fr->sync_pre_sem, 0,
			                                            (VkSemaphore_XDP)fr->sync_dp_sem, 0)) {
				dp_sync_armed = true;
				weave_sync_log_mode(mc, WEAVE_SYNC_MODE_GPU_DP_CHAIN);
			} else {
				sync_gpu = false;
				weave_sync_log_mode(mc, WEAVE_SYNC_MODE_FALLBACK_DP_DECLINED);
				const bool signalled = weave_sync_poll_and_close(acquire_fd);
				acquire_fd = -1;
				if (!signalled) {
					break;
				}
			}
		}
		// v20: the acquire fence goes into a semaphore the FIRST batch of this
		// frame waits (the pre-weave batch under the split, else the only one).
		// An import failure CPU-polls it instead and keeps the release chain.
		if (sync_gpu && acquire_fd >= 0) {
			const int dup_fd = fcntl(acquire_fd, F_DUPFD_CLOEXEC, 0);
			if (dup_fd >= 0 && weave_sync_import(vk, fr->sync_acquire_sem, dup_fd)) {
				close(acquire_fd);
				acquire_imported = true;
			} else {
				// Once per session at WARN: a failing import fails every frame.
				U_LOG_IFL((mc->weave.sync_import_warned ? U_LOGGING_INFO : U_LOGGING_WARN),
				          u_log_get_global_level(),
				          "weave v20: acquire sync_file import failed — CPU-polling it this frame");
				mc->weave.sync_import_warned = true;
				const bool signalled = weave_sync_poll_and_close(acquire_fd);
				if (!signalled) {
					acquire_fd = -1;
					break;
				}
			}
			acquire_fd = -1;
		}
		const VkPipelineStageFlags sync_wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

		if (weave_split) {
			if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
				U_LOG_E("weave(#1036): vkEndCommandBuffer (pre-weave) failed");
				break;
			}
			VkSubmitInfo pre_submit = {
			    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			    .waitSemaphoreCount = acquire_imported ? 1u : 0u,
			    .pWaitSemaphores = &fr->sync_acquire_sem,
			    .pWaitDstStageMask = &sync_wait_stage,
			    .commandBufferCount = 1,
			    .pCommandBuffers = &cmd,
			    .signalSemaphoreCount = dp_sync_armed ? 1u : 0u,
			    .pSignalSemaphores = &fr->sync_pre_sem,
			};
			vk_queue_lock(vk->main_queue);
			VkResult pre_ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &pre_submit, VK_NULL_HANDLE);
			vk_queue_unlock(vk->main_queue);
			if (pre_ret != VK_SUCCESS) {
				U_LOG_E("weave(#1036): pre-weave vkQueueSubmit failed: %s", vk_result_string(pre_ret));
				break;
			}
			acquire_consumed = acquire_imported;
			// Everything after the weave records into the second buffer; the
			// final submit's fence then retires BOTH batches (same queue, in
			// order), so the next submit on this slot may reset either once
			// it has waited that fence.
			cmd = fr->cmd_post;
			vk->vkResetCommandBuffer(cmd, 0);
			VkCommandBufferBeginInfo post_begin = {
			    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
			};
			if (vk->vkBeginCommandBuffer(cmd, &post_begin) != VK_SUCCESS) {
				U_LOG_E("weave(#1036): vkBeginCommandBuffer (post-weave) failed");
				break;
			}
			static uint64_t split_frames = 0;
			if ((split_frames++ % 300) == 0) {
				U_LOG_W("weave(#1036): SELF-SUBMIT SPLIT active (frame=%llu): pre-weave batch flushed before process_atlas",
				        (unsigned long long)split_frames);
			}
		}

		// #206 / v21: the weave starts HERE — everything before is the runtime's
		// own unpack, and the DP samples the tracker inside process_atlas, so
		// this is the instant its eye prediction is anchored to (the in-process
		// route stamps its weave start at the same place relative to the weave:
		// after any wait, before the DP call). Recorded against this submit's
		// fence value below; the horizon published now is the vsync this weave
		// is predicted to hit (or, until the grid is established or with
		// debug.dxr.weave_pf_grid=0, the median of what the caller reported for
		// earlier frames; 0 = unknown, DP default). See weave_pf_publish.
		weave_start_ns = os_monotonic_get_ns();
		t_dp0 = weave_start_ns;
		weave_stated_ns = weave_pf_publish(mc, weave_start_ns, weave_joins, &weave_stated_all);

		// ONE process_atlas per submit. Legacy/batch: 2x1 SBS, per-eye dims = the
		// window. v6: the caller's grid at content_view dims.
		xrt_display_processor_set_target_color_view(mc->weave.dp, mc->weave.out_view);
		xrt_display_processor_process_atlas(mc->weave.dp, cmd,                      //
		                                    (VkImage_XDP)dp_src_image, dp_src_view, //
		                                    atlas_view_w, atlas_view_h,             //
		                                    grid_cols, grid_rows,                   //
		                                    (VkFormat_XDP)WEAVE_VK_FORMAT,          //
		                                    mc->weave.out_fb,                       //
		                                    (VkImage_XDP)mc->weave.out_image,       //
		                                    mc->weave.out_w, mc->weave.out_h,       //
		                                    (VkFormat_XDP)WEAVE_VK_FORMAT,          //
		                                    0, 0, 0, 0);
		atlas_done = true;
		t_dp1 = os_monotonic_get_ns();
		// v20: a dropped frame may not have signalled dp_sem (the slot contract
		// asks the DP to signal anyway, but the runtime does not bet a GPU hang
		// on it): no GPU wait on it, CPU completion, fresh semaphores next time.
		if (dp_sync_armed) {
			dp_dropped = xrt_display_processor_vk_get_last_frame_dropped(dp_vk);
		}

		// v6: restore the input atlas to GENERAL so the next frame's barrier
		// (oldLayout=GENERAL) is correct and the caller's external writes land into
		// a defined layout.
		if (nview) {
			VkImageMemoryBarrier in_restore = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = v6_zero_copy ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT,
			    .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
			    .oldLayout = v6_zero_copy ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			                              : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
			    .image = mc->weave.in_image,
			    .subresourceRange = range,
			};
			vk->vkCmdPipelineBarrier(cmd,
			                         v6_zero_copy ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
			                                      : VK_PIPELINE_STAGE_TRANSFER_BIT,
			                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &in_restore);
		}

		// v4 overlay atlas (browser#18): composite the caller's window-sized
		// premultiplied-alpha 2D atlas OVER the woven output with a premul "over"
		// blend, so crisp 2D lands on top of the interlaced 3D at screen depth.
		// The overlay is NOT woven — it is drawn after process_atlas onto the same
		// output attachment.
		if (mc->weave.overlay_image != VK_NULL_HANDLE && mc->weave.overlay_this_submit && !ov_in_dp) {
			bool blend_ready = mc->weave.overlay_blend_initialized;
			if (!blend_ready) {
				blend_ready = vk_local2d_composite_init(&mc->weave.overlay_blend, vk, WEAVE_VK_FORMAT,
				                                        WEAVE_VK_FORMAT);
				mc->weave.overlay_blend_initialized = blend_ready;
				if (blend_ready) {
					U_LOG_W("weave(#1036) v4: premul-over blend pipeline ready");
				} else {
					U_LOG_E("weave(#1036) v4: premul-over blend init failed");
				}
			}
			if (blend_ready) {
				VkImageMemoryBarrier ov_to_read = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .oldLayout = mc->weave.overlay_first_use
				                     ? VK_IMAGE_LAYOUT_UNDEFINED
				                     : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .image = mc->weave.overlay_image,
				    .subresourceRange = range,
				};
				mc->weave.overlay_first_use = false;
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &ov_to_read);
				// #2501: the 2D layer as the runtime's own blend takes it.
				if (capturing) {
					comp_multi_weave_capture_record(
					    &mc->weave.capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_OVERLAY,
					    mc->weave.overlay_image, mc->weave.overlay_w, mc->weave.overlay_h,
					    WEAVE_VK_FORMAT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
					    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
				}

				VkImageMemoryBarrier out_weave_to_blend = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				    .dstAccessMask =
				        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
				    .image = mc->weave.out_image,
				    .subresourceRange = range,
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0,
				                         NULL, 1, &out_weave_to_blend);

				(void)vk_local2d_composite_begin_frame_slot(&mc->weave.overlay_blend, vk, fr_index);
				vk_local2d_composite_flatten_draw(&mc->weave.overlay_blend, vk, cmd, mc->weave.out_fb,
				                                  mc->weave.out_w, mc->weave.out_h,
				                                  mc->weave.overlay_view,                 //
				                                  0, 0, mc->weave.out_w, mc->weave.out_h, // dst = full window
				                                  0.0f, 0.0f, 1.0f, 1.0f,                 // src = whole atlas
				                                  /*unpremultiplied*/ false);
			}
		}

		// #2501: the woven output, everything drawn (weave, flat 2D, the overlay
		// whether the DP or the runtime composited it). Under the self-submit
		// split `cmd` is the post-weave buffer here, so the copy follows the
		// DP's own submit in queue order.
		if (capturing) {
			comp_multi_weave_capture_record(
			    &mc->weave.capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_WOVEN, mc->weave.out_image,
			    mc->weave.out_w, mc->weave.out_h, WEAVE_VK_FORMAT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
		}

		// Output -> GENERAL for the caller's cross-process read.
		VkImageMemoryBarrier out_to_general = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
		    .image = mc->weave.out_image,
		    .subresourceRange = range,
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &out_to_general);
		// #1387 defect 3: THIS is the layout the command buffer retires in, and
		// therefore the one the satellite present (which runs after the fence)
		// must declare. Recording it here keeps one authority instead of two
		// call sites each asserting a layout from memory.
		mc->weave.out_layout = VK_IMAGE_LAYOUT_GENERAL;

		if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
			break;
		}

		// ---- Submit + completion ----
		t_sub0 = os_monotonic_get_ns();
		// v9 (no sync chained): synchronous — the bounded CPU wait below, so the
		// IPC reply IS the completion signal (the Android/macOS contract).
		// v20 GPU chain: this batch waits the acquire (no split) and/or the DP's
		// dp_sem, signals release_sem, and its SYNC_FD export is the caller's
		// release fence; the CPU wait moves to the next submit on this slot.
		VkSemaphore final_waits[2];
		VkPipelineStageFlags final_stages[2];
		uint32_t final_wait_count = 0;
		if (!weave_split && acquire_imported) {
			final_waits[final_wait_count] = fr->sync_acquire_sem;
			final_stages[final_wait_count++] = sync_wait_stage;
		}
		if (dp_sync_armed && !dp_dropped) {
			final_waits[final_wait_count] = fr->sync_dp_sem;
			final_stages[final_wait_count++] = sync_wait_stage;
		}
		// #2501: a capturing submit completes synchronously (release -1 is a
		// valid "already complete" answer) so its readbacks resolve below.
		const bool signal_release = sync_gpu && want_release && !dp_dropped && !capturing;
		VkSubmitInfo submit = {
		    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		    .waitSemaphoreCount = final_wait_count,
		    .pWaitSemaphores = final_waits,
		    .pWaitDstStageMask = final_stages,
		    .commandBufferCount = 1,
		    .pCommandBuffers = &cmd,
		    .signalSemaphoreCount = signal_release ? 1u : 0u,
		    .pSignalSemaphores = &fr->sync_release_sem,
		};
		vk_queue_lock(vk->main_queue);
		VkResult ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit, fr->fence);
		vk_queue_unlock(vk->main_queue);
		if (ret != VK_SUCCESS) {
			U_LOG_E("weave(#1036): vkQueueSubmit failed: %s", vk_result_string(ret));
			break;
		}
		if (!weave_split) {
			acquire_consumed = acquire_imported;
		}

		bool completed_async = false;
		if (signal_release) {
			VkSemaphoreGetFdInfoKHR get_info = {
			    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
			    .semaphore = fr->sync_release_sem,
			    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
			};
			int release_fd = -1;
			VkResult gret = vk->vkGetSemaphoreFdKHR(vk->device, &get_info, &release_fd);
			if (gret == VK_SUCCESS) {
				// -1 is a valid "already signalled" sync_file; either way the
				// caller is answered without our CPU wait.
				mc->weave.sync_release_fd = release_fd;
				mc->weave.sync_have_release = true;
				fr->fence_pending = true;
				completed_async = true;
			} else {
				// release_sem now holds a signal nobody consumes: synchronous
				// this frame, fresh semaphores next time.
				U_LOG_E("weave v20: vkGetSemaphoreFdKHR(SYNC_FD) failed: %s — synchronous this frame",
				        vk_result_string(gret));
				mc->weave.sync_dirty = true;
			}
		}
		if (!completed_async) {
			// Bounded wait (#967b style): a wedged vendor weaver must not hang
			// the caller's present thread forever behind a synchronous IPC call.
			ret = vk->vkWaitForFences(vk->device, 1, &fr->fence, VK_TRUE, 1000ULL * 1000ULL * 1000ULL);
			vk->vkResetFences(vk->device, 1, &fr->fence);
			if (ret != VK_SUCCESS) {
				U_LOG_E("weave(#1036): weave did not complete within 1s: %s", vk_result_string(ret));
				break;
			}
		}
		t_sub1 = os_monotonic_get_ns();
		if (dp_dropped) {
			// The DP cannot know whether its vendor weaver consumed pre_sem on a
			// drop (and must not wait it twice), and it signals dp_sem itself
			// with an empty submit we never wait: destroy and recreate the pair
			// NOW (queue drained first), before any later weave can reuse them.
			weave_sync_recreate_sems(vk, mc);
			static uint32_t dropped_logs = 0;
			if ((dropped_logs++ % 300) == 0) {
				U_LOG_W(
				    "weave v20: DP dropped a sync'd frame (#%u) — CPU completion, release -1, "
				    "semaphores recreated",
				    dropped_logs);
			}
		}

		// #2501: the fence above was waited, so every recorded readback is done.
		if (capturing) {
			char what[192];
			snprintf(what, sizeof(what), "backend=android client=%s %s layout, output %ux%u, overlay %s",
			         mc->weave.capture.tag[0] != 0 ? mc->weave.capture.tag : "?",
			         nview ? "v6 N-view" : (rect_count > 0 ? "v3 batch" : "legacy"), mc->weave.out_w,
			         mc->weave.out_h,
			         !mc->weave.overlay_this_submit ? "none"
			                                        : (ov_in_dp ? "DP-composited" : "runtime-blended"));
			comp_multi_weave_capture_finish(&mc->weave.capture, vk, what);
		}

		mc->weave.fence_value++;
		// v21: the caller's present feedback names this frame by this value.
		comp_weave_pf_record_weave(&mc->weave.pf, mc->weave.fence_value, weave_start_ns, weave_stated_ns,
		                           &weave_stated_all, weave_joins);
		mc->weave.pf_display_fence = mc->weave.fence_value; // v23: pf_display is this weave's
		weave_pf_trace(mc, weave_start_ns, &weave_stated_all, weave_joins);
		mc->weave.last_submit_ns = os_monotonic_get_ns(); // #1278 idle tracking
		if (mc->weave.idle_released) {
			// #1278: weaving resumed after an idle release. The lens re-binds
			// via this weave's own apply path; on_resume keeps the DP contract
			// symmetric (a vendor may re-assert more than the lens).
			mc->weave.idle_released = false;
			if (mc->weave.dp != NULL) {
				xrt_display_processor_on_resume(mc->weave.dp);
			}
			U_LOG_W("weave(#1278): weave resumed after idle release — lens re-asserted");
		}

		// Arch-C satellite (#1277 P0): present the woven output ourselves.
		// Best-effort AFTER the weave is complete — a satellite failure logs,
		// latches sat_failed, and the very same frame still exports normally,
		// so the caller never sees a black gap during a fallback.
		if (weave_satellite_wanted(mc)) {
			weave_satellite_present(vk, mc, rect_count, rects);
		}

		*out_width = mc->weave.out_w;
		*out_height = mc->weave.out_h;
		*out_fence_value = mc->weave.fence_value;

		// Eyes flow OUT (runtime -> caller) for the caller's next off-axis frame;
		// the weave itself reads the tracker DP-internally.
		U_ZERO(out_eyes);
		if (!xrt_display_processor_get_predicted_eye_positions(mc->weave.dp, out_eyes)) {
			U_ZERO(out_eyes);
		}

		ok = true;
	} while (false);

	// v20 cleanup for a submit that stopped part-way.
	if (acquire_fd >= 0) {
		close(acquire_fd); // never reached a batch
	}
	if (dp_sync_armed && !atlas_done) {
		// The DP holds the pair for a process_atlas that never ran: clear it
		// (NULL = nothing to wait / signal) so it cannot leak into a later frame.
		(void)xrt_display_processor_vk_set_weave_sync((struct xrt_display_processor_vk *)mc->weave.dp,
		                                              (VkSemaphore_XDP)VK_NULL_HANDLE, 0,
		                                              (VkSemaphore_XDP)VK_NULL_HANDLE, 0);
		mc->weave.sync_dirty = true; // pre_sem may hold an unwaited signal
	}
	if (acquire_imported && !acquire_consumed) {
		mc->weave.sync_dirty = true; // sync_acquire_sem holds an unconsumed temporary payload
	}
	if (!ok && mc->weave.sync_have_release) {
		// Never hand out a fence for a refused frame.
		if (mc->weave.sync_release_fd >= 0) {
			close(mc->weave.sync_release_fd);
		}
		mc->weave.sync_have_release = false;
		mc->weave.sync_release_fd = -1;
	}

	const uint64_t t_return = os_monotonic_get_ns();
	if (debug_get_bool_option_android_weave_stage_trace()) {
		weave_stage_record(mc, ok, t_entry, t_wait0, t_wait1, t_rec0, t_dp0, t_dp1, t_sub0, t_sub1, t_return);
	}

	os_mutex_unlock(&mc->weave.mutex);

	// Release the per-call references that weren't adopted into a cache.
	if (input != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
		u_graphics_buffer_unref(&input);
	}
	if (overlay != XRT_GRAPHICS_BUFFER_HANDLE_INVALID) {
		u_graphics_buffer_unref(&overlay);
	}
	return ok;
}

bool
comp_multi_weave_export_output(struct xrt_compositor *xc,
                               xrt_graphics_buffer_handle_t *out_handle,
                               uint32_t *out_width,
                               uint32_t *out_height)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || !mc->weave.mutex_initialized) {
		return false;
	}
	os_mutex_lock(&mc->weave.mutex);
	bool ok = false;
	// Arch-C satellite (#1277): while the service presents the weave itself,
	// report no output — the caller's over-plane then draws nothing and its
	// page-owned 2D shows under the overlay (spec v7 permits absent output).
	const bool satellite_live = mc->weave.sat_enabled && !mc->weave.sat_failed &&
	                            mc->weave.sat_swapchain != VK_NULL_HANDLE;
	if (!satellite_live && mc->weave.out_ahb != NULL && mc->weave.out_w != 0) {
		// Hand out the CACHED handle without taking a reference. The generated
		// out_handles send path only READS the handle — it never releases it
		// (proto.py) — and AHardwareBuffer_sendHandleToUnixSocket does not
		// consume one either; the receiving process gets its own reference from
		// AHardwareBuffer_recvHandleFromUnixSocket. Adding a reference here
		// would therefore strand the whole buffer (~15 MB at panel size) on
		// every re-allocation, since nothing on this side would ever drop it.
		// Ownership stays with the cache, which releases on resize / teardown.
		*out_handle = (xrt_graphics_buffer_handle_t)mc->weave.out_ahb;
		*out_width = mc->weave.out_w;
		*out_height = mc->weave.out_h;
		ok = true;
	}
	os_mutex_unlock(&mc->weave.mutex);
	return ok;
}

bool
comp_multi_weave_export_fence(struct xrt_compositor *xc, xrt_graphics_sync_handle_t *out_handle)
{
	// No cross-process GPU fence on Android — completion is synchronous
	// (xrWeaveSubmitDXR returns after the weave finished on the GPU). A
	// sync_file-fd variant is a documented follow-up, not a correctness gap.
	(void)xc;
	(void)out_handle;
	return false;
}

bool
comp_multi_weave_snap_window_rect(struct xrt_compositor *xc,
                                  int32_t origin_x,
                                  int32_t origin_y,
                                  int32_t target_x,
                                  int32_t target_y,
                                  int32_t *out_snapped_x,
                                  int32_t *out_snapped_y)
{
	// Identity snap: on Android the app does not drag its own window pixel by
	// pixel (the window manager does), so there is nothing to snap. The VK DP
	// vtable does carry a snap slot since #1588, but Android's per-window phase
	// contract is set_window_screen_rect, which reports geometry and leaves ALL
	// phase to the weaver (ADR-033).
	(void)xc;
	(void)origin_x;
	(void)origin_y;
	(void)target_x;
	(void)target_y;
	(void)out_snapped_x;
	(void)out_snapped_y;
	return false;
}

void
comp_multi_weave_fini(struct multi_compositor *mc)
{
	if (mc == NULL || !mc->weave.mutex_initialized) {
		return;
	}
	struct vk_bundle *vk = weave_get_vk(mc);
	os_mutex_lock(&mc->weave.mutex);
	if (vk != NULL) {
		if (mc->weave.engine_initialized) {
			// A v20 submit may have returned with its weave still in flight
			// (release sync_file instead of the CPU wait): drain first.
			vk_queue_lock(vk->main_queue);
			vk->vkQueueWaitIdle(vk->main_queue->queue);
			vk_queue_unlock(vk->main_queue);
		}
		weave_satellite_release(vk, mc);
		weave_release_input(vk, mc);
		weave_release_overlay(vk, mc);
		weave_release_scratch(vk, mc);
		weave_release_crop(vk, mc);
		weave_release_output(vk, mc);
		comp_multi_weave_capture_release(&mc->weave.capture, vk); // #2501 (queue idle above)
		if (mc->weave.overlay_blend_initialized) {
			vk_local2d_composite_fini(&mc->weave.overlay_blend, vk);
			mc->weave.overlay_blend_initialized = false;
		}
		if (mc->weave.unsqueeze_initialized) {
			vk_local2d_composite_fini(&mc->weave.unsqueeze, vk);
			mc->weave.unsqueeze_initialized = false;
		}
		if (mc->weave.dp != NULL) {
			// The vendor's no-face policy can be per device core, not per DP:
			// hand MANAGED back so a MANUAL client doesn't leave it off for
			// whoever weaves next.
			if (mc->weave.eye_tracking_mode_plus1 > 1) {
				xrt_display_processor_set_eye_tracking_mode(mc->weave.dp, 0);
			}
			mc->weave.eye_tracking_mode_plus1 = 0;
			xrt_display_processor_destroy(&mc->weave.dp);
		}
		if (mc->weave.render_pass != VK_NULL_HANDLE) {
			vk->vkDestroyRenderPass(vk->device, mc->weave.render_pass, NULL);
			mc->weave.render_pass = VK_NULL_HANDLE;
		}
		// v20: the queue is idle (above), so no batch still waits or signals these.
		weave_sync_destroy_sems(vk, mc);
		mc->weave.sync_sems_tried = false;
		for (uint32_t i = 0; i < COMP_MULTI_WEAVE_ANDROID_MAX_FRAMES; i++) {
			struct comp_multi_weave_android_frame *fr = &mc->weave.frames[i];
			fr->fence_pending = false;
			if (fr->fence != VK_NULL_HANDLE) {
				vk->vkDestroyFence(vk->device, fr->fence, NULL);
				fr->fence = VK_NULL_HANDLE;
			}
			// Freed with the pool below.
			fr->cmd = VK_NULL_HANDLE;
			fr->cmd_post = VK_NULL_HANDLE;
		}
		if (mc->weave.cmd_pool != VK_NULL_HANDLE) {
			vk->vkDestroyCommandPool(vk->device, mc->weave.cmd_pool, NULL);
			mc->weave.cmd_pool = VK_NULL_HANDLE;
		}
	}
	// v20: fds a request or a result still held.
	if (mc->weave.sync_have_acquire && mc->weave.sync_acquire_fd >= 0) {
		close(mc->weave.sync_acquire_fd);
	}
	if (mc->weave.sync_have_release && mc->weave.sync_release_fd >= 0) {
		close(mc->weave.sync_release_fd);
	}
	mc->weave.sync_have_acquire = false;
	mc->weave.sync_have_release = false;
	mc->weave.sync_requested = false;
	mc->weave.engine_initialized = false;
	os_mutex_unlock(&mc->weave.mutex);

	// Retire the mutex under list_and_timing_lock. The IPC mainloop's
	// convergence pass (android_window_transition_locked, #1278 weave-idle
	// edge) reads mutex_initialized and then takes this mutex, both with
	// list_and_timing_lock held — so clearing the flag under that lock means
	// the pass is either done with the mutex or will never touch it again.
	// Destroying it with the flag still set let the pass lock a destroyed
	// mutex and never wake (an emulator's pause -> resume freeze). Lock order is
	// list_and_timing_lock -> weave.mutex everywhere; nothing is held here.
	if (mc->msc != NULL) {
		os_mutex_lock(&mc->msc->list_and_timing_lock);
	}
	mc->weave.mutex_initialized = false;
	if (mc->msc != NULL) {
		os_mutex_unlock(&mc->msc->list_and_timing_lock);
	}
	os_mutex_destroy(&mc->weave.mutex);
}

#endif // XRT_OS_ANDROID
