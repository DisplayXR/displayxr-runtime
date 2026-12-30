// Copyright 2019-2021, Collabora, Ltd.
// Copyright 2024-2025, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Multi client wrapper compositor.
 * @author Pete Black <pblack@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_multi
 *
 * @note This file is the PRODUCTION per-client compositor on macOS, Linux and
 * Android: `compositor/null/null_compositor.c` is comp_multi's sole entry point,
 * and `targets/common/target_instance.c` selects it whenever `XRT_D3D11_SERVICE_ONLY`
 * is unset. Windows ships `compositor/d3d11_service/` instead, so comp_multi is
 * a non-shipping fallback there. Design: `docs/architecture/comp-multi-one-pipeline.md`
 * (#967); platform shape: `docs/architecture/service-architecture.md` §7.
 */

#include "util/u_rendering_modes.h"
#include "util/u_logging.h"
#include "xrt/xrt_display_processor_vk.h" // N6 Part 1 (#2144): the target-time eye slot on the VK variant
#include "xrt/xrt_session.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_display_metrics.h"

#include "os/os_time.h"

#include "util/u_var.h"
#include "util/u_wait.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_debug.h"
#include "util/u_handles.h"
#include "util/u_trace_marker.h"
#include "util/u_distortion_mesh.h"
#include "util/u_weave_window_metrics.h"

#include "multi/comp_multi_private.h"
#include "multi/comp_multi_workspace.h"
#include "multi/comp_multi_mode_wish.h"
#include "util/comp_bg2d.h"
#include "main/comp_target.h"

// Vulkan helpers needed for Y-flip SBS cleanup (not Leia-specific)
#include "vk/vk_helpers.h"

#include "xrt/xrt_device.h"
#include "xrt/xrt_system.h"

#ifdef XRT_OS_MACOS
#include "xrt/xrt_display_processor_metal.h" // weave Metal backend DP (#759)
#endif

#ifdef XRT_OS_WINDOWS
#include "comp_d3d11_window.h"
#include <windows.h>
#endif

#include <math.h>
#include <stdio.h>
#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_GRAPHICS_SYNC_HANDLE_IS_FD
#include <unistd.h>
#endif

#ifdef XRT_OS_ANDROID
#include "android/android_custom_surface.h"
#include "android/android_globals.h"
#include "android/android_main_thread.h"
#include "xrt/xrt_display_processor_vk.h" // #568: transparent-background alpha-gate
#include <sys/system_properties.h>

//! #568: transparency is requested via the debug.dxr.transparent sysprop for now
//! (Layer A will carry a per-session XR_DXR_android_surface_binding flag over IPC).
//! This is the transparent-texture / alpha-gate path (NOT chroma-key, which is
//! deprecated): the compositor tells the vendor DP to reconstruct alpha post-weave,
//! exactly as the Windows transparent-present path does.
static bool
android_transparent_requested(struct multi_compositor *mc)
{
	// #1073 (formal-flag cleanup): the app's own declaration comes first.
	// XR_DXR_android_surface_binding already carries
	// XrAndroidSurfaceBindingCreateInfoDXR::transparentBackgroundEnabled; it
	// reaches xrt_session_info in oxr_session.c and crosses IPC inside the
	// struct, but until now the ONLY compositor that read the field was
	// comp_d3d11_service — so on Android a correctly-written app's request was
	// parsed and dropped, and transparency depended entirely on overlay mode or
	// a sysprop. Read it here and that dangling seam is closed.
	if (mc != NULL && mc->xsi.transparent_background_enabled) {
		return true;
	}
	// #558 per-app: transparency follows overlay mode (see-through overlay app vs
	// opaque normal app), set per-session in android_globals; sysprop is a dev override.
	if (android_globals_get_overlay_mode()) {
		return true;
	}
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.transparent", value) > 0) {
		return value[0] == '1' || value[0] == 't' || value[0] == 'T' || value[0] == 'y' || value[0] == 'Y';
	}
	return false;
}

//! Context for marshaling the vendor DP factory call onto the service main thread.
struct dp_factory_call_ctx
{
	xrt_dp_factory_vk_fn_t factory;
	void *vk_bundle;
	void *vk_cmd_pool;
	void *window_handle;
	int32_t target_format;
	struct xrt_display_processor **out_xdp;
	xrt_result_t result;
};

static void
run_dp_factory_on_main_thread(void *data)
{
	struct dp_factory_call_ctx *c = (struct dp_factory_call_ctx *)data;
	c->result =
	    c->factory(c->vk_bundle, c->vk_cmd_pool, c->window_handle, c->target_format, c->out_xdp);
}
#endif

xrt_result_t
multi_dp_factory_create(xrt_dp_factory_vk_fn_t factory,
                        void *vk_bundle,
                        void *vk_cmd_pool,
                        void *window_handle,
                        int32_t target_format,
                        struct xrt_display_processor **out_xdp)
{
	if (factory == NULL || out_xdp == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
#ifdef XRT_OS_ANDROID
	struct dp_factory_call_ctx ctx = {
	    .factory = factory,
	    .vk_bundle = vk_bundle,
	    .vk_cmd_pool = vk_cmd_pool,
	    .window_handle = window_handle,
	    .target_format = target_format,
	    .out_xdp = out_xdp,
	    .result = XRT_SUCCESS,
	};
	xrt_result_t ret =
	    android_run_on_main_thread_timeout(run_dp_factory_on_main_thread, &ctx, 2000 * U_TIME_1MS_IN_NS);
	return ret == XRT_SUCCESS ? ctx.result : ret;
#else
	return factory(vk_bundle, vk_cmd_pool, window_handle, target_format, out_xdp);
#endif
}

DEBUG_GET_ONCE_LOG_OPTION(app_frame_lag_level, "XRT_APP_FRAME_LAG_LOG_AS_LEVEL", U_LOGGING_DEBUG)
#define LOG_FRAME_LAG(...) U_LOG_IFL(debug_get_log_option_app_frame_lag_level(), u_log_get_global_level(), __VA_ARGS__)

// Kill switch for the standing hardware wish across a session end -> begin
// bounce (comp_multi_mode_wish.h). 0 restores the old rule: a request that
// arrives before the render path is rebuilt is dropped, and a reused DP is only
// ever told a 2D wish. On Android: setprop debug.xrt.DXR_MULTI_MODE_WISH_KEEP 0
// before the service starts.
DEBUG_GET_ONCE_BOOL_OPTION(multi_mode_wish_keep, "DXR_MULTI_MODE_WISH_KEEP", true)

// A client's rendering-mode request is answered by the service: the hardware
// follows the mode and the client hears XRT_SESSION_EVENT_RENDERING_MODE_CHANGE
// (multi_compositor_client_request_rendering_mode). Kill switch, default on. 0
// restores the old rule: the mode is recorded and the client is told nothing.
// On Android: setprop debug.xrt.DXR_MULTI_MODE_REQUEST_EVENT 0
DEBUG_GET_ONCE_BOOL_OPTION(multi_mode_request_event, "DXR_MULTI_MODE_REQUEST_EVENT", true)

// Global bridge-relay flag: true when a headless+display_info session is
// connected. Read by d3d11_service compositor to switch legacy sessions
// to mode-native tile layout instead of compromise rescaling.
bool g_bridge_relay_active = false;

/*
 *
 * Slot management functions.
 *
 */


/*!
 * Clear a slot, need to have the list_and_timing_lock held.
 */
static void
slot_clear_locked(struct multi_compositor *mc, struct multi_layer_slot *slot)
{
	if (slot->active) {
		int64_t now_ns = os_monotonic_get_ns();
		u_pa_retired(mc->upa, slot->data.frame_id, now_ns);
	}

	for (size_t i = 0; i < slot->layer_count; i++) {
		for (size_t k = 0; k < ARRAY_SIZE(slot->layers[i].xscs); k++) {
			xrt_swapchain_reference(&slot->layers[i].xscs[k], NULL);
		}
	}

	U_ZERO(slot);
	slot->data.frame_id = -1;
}

/*!
 * Clear a slot, need to have the list_and_timing_lock held.
 */
static void
slot_move_into_cleared(struct multi_layer_slot *dst, struct multi_layer_slot *src)
{
	assert(!dst->active);
	assert(dst->data.frame_id == -1);

	// All references are kept.
	*dst = *src;

	U_ZERO(src);
	src->data.frame_id = -1;
}

/*!
 * Move a slot into a cleared slot, must be cleared before.
 */
static void
slot_move_and_clear_locked(struct multi_compositor *mc, struct multi_layer_slot *dst, struct multi_layer_slot *src)
{
	slot_clear_locked(mc, dst);
	slot_move_into_cleared(dst, src);
}


/*
 *
 * Event management functions.
 *
 */

xrt_result_t
multi_compositor_push_event(struct multi_compositor *mc, const union xrt_session_event *xse)
{
	// Dispatch to the current event sink.
	return xrt_session_event_sink_push(mc->xses, xse);
}


/*
 *
 * Wait helper thread.
 *
 */

static bool
is_pushed_or_waiting_locked(struct multi_compositor *mc)
{
	return mc->wait_thread.waiting ||     //
	       mc->wait_thread.xcf != NULL || //
	       mc->wait_thread.xcsem != NULL; //
}

static void
wait_fence(struct multi_compositor *mc, struct xrt_compositor_fence **xcf_ptr)
{
	COMP_TRACE_MARKER();
	xrt_result_t ret = XRT_SUCCESS;

	// 100ms
	int64_t timeout_ns = 100 * U_TIME_1MS_IN_NS;

	do {
		ret = xrt_compositor_fence_wait(*xcf_ptr, timeout_ns);
		if (ret != XRT_TIMEOUT) {
			break;
		}

		U_LOG_W("Waiting on client fence timed out > 100ms!");
	} while (os_thread_helper_is_running(&mc->wait_thread.oth));

	xrt_compositor_fence_destroy(xcf_ptr);

	if (ret != XRT_SUCCESS) {
		U_LOG_E("Fence waiting failed!");
	}
}

static void
wait_semaphore(struct multi_compositor *mc, struct xrt_compositor_semaphore **xcsem_ptr, uint64_t value)
{
	COMP_TRACE_MARKER();
	xrt_result_t ret = XRT_SUCCESS;

	// 100ms
	int64_t timeout_ns = 100 * U_TIME_1MS_IN_NS;

	do {
		ret = xrt_compositor_semaphore_wait(*xcsem_ptr, value, timeout_ns);
		if (ret != XRT_TIMEOUT) {
			break;
		}

		U_LOG_W("Waiting on client semaphore value '%" PRIu64 "' timed out > 100ms!", value);
	} while (os_thread_helper_is_running(&mc->wait_thread.oth));

	xrt_compositor_semaphore_reference(xcsem_ptr, NULL);

	if (ret != XRT_SUCCESS) {
		U_LOG_E("Semaphore waiting failed!");
	}
}

static void
wait_for_scheduled_free(struct multi_compositor *mc)
{
	COMP_TRACE_MARKER();

	os_mutex_lock(&mc->slot_lock);

	struct multi_compositor volatile *v_mc = mc;

	// Block here if the scheduled slot is not clear.
	while (v_mc->scheduled.active) {
		int64_t now_ns = os_monotonic_get_ns();

		// This frame is for the next frame, drop the old one no matter what.
		if (time_is_within_half_ms(mc->progress.data.display_time_ns, mc->slot_next_frame_display)) {
			LOG_FRAME_LAG("%.3fms: Dropping old missed frame in favour for completed new frame",
			              time_ns_to_ms_f(now_ns));
			break;
		}

		// Replace the scheduled frame if it's in the past.
		if (v_mc->scheduled.data.display_time_ns < now_ns) {
			U_LOG_T("%.3fms: Replacing frame for time in past in favour of completed new frame",
			        time_ns_to_ms_f(now_ns));
			break;
		}

		U_LOG_D(
		    "Two frames have completed GPU work and are waiting to be displayed."
		    "\n\tnext frame: %fms (%" PRIu64
		    ") (next time for compositor to pick up frame)"
		    "\n\tprogress: %fms (%" PRIu64
		    ")  (latest completed frame)"
		    "\n\tscheduled: %fms (%" PRIu64 ") (oldest waiting frame)",
		    time_ns_to_ms_f((int64_t)v_mc->slot_next_frame_display - now_ns),        //
		    v_mc->slot_next_frame_display,                                           //
		    time_ns_to_ms_f((int64_t)v_mc->progress.data.display_time_ns - now_ns),  //
		    v_mc->progress.data.display_time_ns,                                     //
		    time_ns_to_ms_f((int64_t)v_mc->scheduled.data.display_time_ns - now_ns), //
		    v_mc->scheduled.data.display_time_ns);                                   //

		os_mutex_unlock(&mc->slot_lock);

		os_precise_sleeper_nanosleep(&mc->scheduled_sleeper, U_TIME_1MS_IN_NS);

		os_mutex_lock(&mc->slot_lock);
	}

	os_mutex_unlock(&mc->slot_lock);

	/*
	 * Need to take list_and_timing_lock before slot_lock because slot_lock
	 * is taken in multi_compositor_deliver_any_frames with list_and_timing_lock
	 * held to stop clients from going away.
	 */
	os_mutex_lock(&mc->msc->list_and_timing_lock);
	os_mutex_lock(&mc->slot_lock);
	slot_move_and_clear_locked(mc, &mc->scheduled, &mc->progress);
	os_mutex_unlock(&mc->slot_lock);
	os_mutex_unlock(&mc->msc->list_and_timing_lock);
}

static void *
run_func(void *ptr)
{
	struct multi_compositor *mc = (struct multi_compositor *)ptr;

	U_TRACE_SET_THREAD_NAME("Multi Client Module: Waiter");
	os_thread_helper_name(&mc->wait_thread.oth, "Multi Client Module: Waiter");

	os_thread_helper_lock(&mc->wait_thread.oth);

	// Signal the start function that we are enterting the loop.
	mc->wait_thread.alive = true;
	os_thread_helper_signal_locked(&mc->wait_thread.oth);

	/*
	 * One can view the layer_commit function and the wait thread as a
	 * producer/consumer pair. This loop is the consumer side of that pair.
	 * We look for either a fence or a semaphore on each loop, if none are
	 * found we check if we are running then wait on the conditional
	 * variable once again waiting to be signalled by the producer.
	 */
	while (os_thread_helper_is_running_locked(&mc->wait_thread.oth)) {
		/*
		 * Here we wait for the either a semaphore or a fence, if
		 * neither has been set we wait/sleep here (again).
		 */
		if (mc->wait_thread.xcsem == NULL && mc->wait_thread.xcf == NULL) {
			// Spurious wakeups are handled below.
			os_thread_helper_wait_locked(&mc->wait_thread.oth);
			// Fall through here on stopping to clean up and outstanding waits.
		}

		int64_t frame_id = mc->wait_thread.frame_id;
		struct xrt_compositor_fence *xcf = mc->wait_thread.xcf;
		struct xrt_compositor_semaphore *xcsem = mc->wait_thread.xcsem; // No need to ref, a move.
		uint64_t value = mc->wait_thread.value;

		// Ok to clear these on spurious wakeup as they are empty then anyways.
		mc->wait_thread.frame_id = 0;
		mc->wait_thread.xcf = NULL;
		mc->wait_thread.xcsem = NULL;
		mc->wait_thread.value = 0;

		// We are being stopped, or a spurious wakeup, loop back and check running.
		if (xcf == NULL && xcsem == NULL) {
			continue;
		}

		// We now know that we should wait.
		mc->wait_thread.waiting = true;

		os_thread_helper_unlock(&mc->wait_thread.oth);

		if (xcsem != NULL) {
			wait_semaphore(mc, &xcsem, value);
		}
		if (xcf != NULL) {
			wait_fence(mc, &xcf);
		}

		// Sample time outside of lock.
		int64_t now_ns = os_monotonic_get_ns();

		os_mutex_lock(&mc->msc->list_and_timing_lock);
		u_pa_mark_gpu_done(mc->upa, frame_id, now_ns);
		os_mutex_unlock(&mc->msc->list_and_timing_lock);

		// Wait for the delivery slot.
		wait_for_scheduled_free(mc);

		os_thread_helper_lock(&mc->wait_thread.oth);

		/*
		 * Finally no longer waiting, this must be done after
		 * wait_for_scheduled_free because it moves the slots/layers
		 * from progress to scheduled to be picked up by the compositor.
		 */
		mc->wait_thread.waiting = false;

		if (mc->wait_thread.blocked) {
			// Release one thread
			mc->wait_thread.blocked = false;
			os_thread_helper_signal_locked(&mc->wait_thread.oth);
		}
	}

	os_thread_helper_unlock(&mc->wait_thread.oth);

	return NULL;
}

static void
wait_for_wait_thread_locked(struct multi_compositor *mc)
{
	// Should we wait for the last frame.
	if (is_pushed_or_waiting_locked(mc)) {
		COMP_TRACE_IDENT(blocked);

		// There should only be one thread entering here.
		assert(mc->wait_thread.blocked == false);

		// OK, wait until the wait thread releases us by setting blocked to false
		mc->wait_thread.blocked = true;
		while (mc->wait_thread.blocked) {
			os_thread_helper_wait_locked(&mc->wait_thread.oth);
		}
	}
}

static void
wait_for_wait_thread(struct multi_compositor *mc)
{
	os_thread_helper_lock(&mc->wait_thread.oth);

	wait_for_wait_thread_locked(mc);

	os_thread_helper_unlock(&mc->wait_thread.oth);
}

static void
push_fence_to_wait_thread(struct multi_compositor *mc, int64_t frame_id, struct xrt_compositor_fence *xcf)
{
	os_thread_helper_lock(&mc->wait_thread.oth);

	// The function begin_layer should have waited, but just in case.
	assert(!mc->wait_thread.waiting);
	wait_for_wait_thread_locked(mc);

	assert(mc->wait_thread.xcf == NULL);

	mc->wait_thread.frame_id = frame_id;
	mc->wait_thread.xcf = xcf;

	os_thread_helper_signal_locked(&mc->wait_thread.oth);

	os_thread_helper_unlock(&mc->wait_thread.oth);
}

static void
push_semaphore_to_wait_thread(struct multi_compositor *mc,
                              int64_t frame_id,
                              struct xrt_compositor_semaphore *xcsem,
                              uint64_t value)
{
	os_thread_helper_lock(&mc->wait_thread.oth);

	// The function begin_layer should have waited, but just in case.
	assert(!mc->wait_thread.waiting);
	wait_for_wait_thread_locked(mc);

	assert(mc->wait_thread.xcsem == NULL);

	mc->wait_thread.frame_id = frame_id;
	xrt_compositor_semaphore_reference(&mc->wait_thread.xcsem, xcsem);
	mc->wait_thread.value = value;

	os_thread_helper_signal_locked(&mc->wait_thread.oth);

	os_thread_helper_unlock(&mc->wait_thread.oth);
}


/*
 *
 * Compositor functions.
 *
 */

static xrt_result_t
multi_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                                 const struct xrt_swapchain_create_info *info,
                                                 struct xrt_swapchain_create_properties *xsccp)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	return xrt_comp_get_swapchain_create_properties(&mc->msc->xcn->base, info, xsccp);
}

static xrt_result_t
multi_compositor_create_swapchain(struct xrt_compositor *xc,
                                  const struct xrt_swapchain_create_info *info,
                                  struct xrt_swapchain **out_xsc)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	return xrt_comp_create_swapchain(&mc->msc->xcn->base, info, out_xsc);
}

static xrt_result_t
multi_compositor_import_swapchain(struct xrt_compositor *xc,
                                  const struct xrt_swapchain_create_info *info,
                                  struct xrt_image_native *native_images,
                                  uint32_t image_count,
                                  struct xrt_swapchain **out_xsc)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	return xrt_comp_import_swapchain(&mc->msc->xcn->base, info, native_images, image_count, out_xsc);
}

static xrt_result_t
multi_compositor_import_fence(struct xrt_compositor *xc,
                              xrt_graphics_sync_handle_t handle,
                              struct xrt_compositor_fence **out_xcf)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	return xrt_comp_import_fence(&mc->msc->xcn->base, handle, out_xcf);
}

static xrt_result_t
multi_compositor_create_semaphore(struct xrt_compositor *xc,
                                  xrt_graphics_sync_handle_t *out_handle,
                                  struct xrt_compositor_semaphore **out_xcsem)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	// We don't wrap the semaphore and it's safe to pass it out directly.
	return xrt_comp_create_semaphore(&mc->msc->xcn->base, out_handle, out_xcsem);
}


/*!
 * Take the session-render display processor out of @p mc under
 * `list_and_timing_lock`, then destroy it with the lock DROPPED (#1007).
 *
 * Two constraints meet here:
 *  - the render thread reads `session_render.display_processor` under the
 *    lock while @p mc is still in `msc->clients[]` — on Android the
 *    per-frame convergence pass (`android_window_transition_locked` →
 *    `multi_compositor_set_window_visible_locked`) calls on_pause/on_resume
 *    on it. Destroying it in place with the lock dropped was a
 *    use-after-free: the pointer was freed while still published.
 *  - the destroy itself must NOT run under the lock: CNSDK core release can
 *    join a thread that never exits (displayxr-leia-plugin#39), and a hang
 *    there under `list_and_timing_lock` would freeze every client.
 *
 * So unpublish first (pointer NULL + visibility UNKNOWN, under render_lock +
 * list_and_timing_lock), destroy the private copy after with neither held.
 * Safe to call when there is no DP.
 */
static void
multi_compositor_detach_and_destroy_dp(struct multi_compositor *mc)
{
	// #1005: the render thread uses the DP under render_lock (not
	// list_and_timing_lock) — take both, in order. Caller must hold neither.
	os_mutex_lock(&mc->msc->render_lock);
	os_mutex_lock(&mc->msc->list_and_timing_lock);
	struct xrt_display_processor *xdp = mc->session_render.display_processor;
	mc->session_render.display_processor = NULL;
	mc->session_render.dp_visibility = MULTI_DP_VIS_UNKNOWN;
	os_mutex_unlock(&mc->msc->list_and_timing_lock);
	os_mutex_unlock(&mc->msc->render_lock);

#if defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
	comp_multi_conv_eyes_retire((uint64_t)(uintptr_t)xdp); // its eyes key (roadmap §5.2)
#endif
	xrt_display_processor_destroy(&xdp);
}

#ifdef XRT_OS_ANDROID
/*
 * #1039. SINGLE WRITER: this is called from exactly one place — the multi main
 * loop's per-frame convergence pass (`android_window_transition_locked`), with
 * `list_and_timing_lock` held. It deliberately is NOT called from
 * begin_session / end_session / init_session_render: those run on IPC handler
 * threads that drop the lock around the expensive parts, and a second writer
 * races the vendor call (a binder round-trip of tens of ms) against this
 * function's state update — observed on an NP02J as a session-end pause landing
 * AFTER a surface-state resume had already recorded VISIBLE, leaving the DP
 * released while the runtime believed it was asserted, with no further edge to
 * correct it. Those sites now only move the inputs (`state.session_active`),
 * and the next pass converges within a frame.
 */
void
multi_compositor_set_window_visible_locked(struct multi_compositor *mc, bool visible, const char *reason)
{
	if (mc == NULL) {
		return;
	}

	const int want = visible ? MULTI_DP_VIS_VISIBLE : MULTI_DP_VIS_HIDDEN;
	if (mc->session_render.dp_visibility == want) {
		return;
	}

	// No DP yet: leave the state UNKNOWN so the next pass pushes as soon as
	// one exists. Recording it here would silently swallow the first
	// transition for a session whose DP is still being created.
	if (mc->session_render.display_processor == NULL) {
		return;
	}

	mc->session_render.dp_visibility = want;

	// Edge-triggered, so this WARN is one line per transition, not per frame.
	// The wording IS the contract (#1039): a window that is not visible
	// RELEASES its lens preference; it never commands the panel to 2D. With N
	// windows on one panel the vendor arbiter ORs the votes, so the lens only
	// goes out when the last vote is released (which is #563).
	if (visible) {
		U_LOG_W("multi[#1039]: window visible (%s) - resuming DP, re-asserting its lens preference",
		        reason);
		xrt_display_processor_on_resume(mc->session_render.display_processor);
	} else {
		U_LOG_W("multi[#1039]: window not visible (%s) - pausing DP, releasing its lens preference",
		        reason);
		xrt_display_processor_on_pause(mc->session_render.display_processor);
	}
}

#endif // XRT_OS_ANDROID

static xrt_result_t
multi_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	assert(!mc->state.session_active);
	if (!mc->state.session_active) {
#ifdef XRT_OS_WINDOWS
		// Store external window handle for per-session rendering (Phase 2)
		if (mc->xsi.external_window_handle != NULL) {
			mc->session_render.external_window_handle = mc->xsi.external_window_handle;
			U_LOG_I("Session has external HWND %p, will use per-session rendering",
			        mc->session_render.external_window_handle);

			// Also pass to system compositor for backward compatibility
			if (mc->msc->external_window_handle == NULL) {
				mc->msc->external_window_handle = mc->xsi.external_window_handle;
			}
		}
		// Propagate readback callback and shared texture handle (offscreen modes)
		if (mc->xsi.readback_callback != NULL) {
			mc->session_render.readback_callback = mc->xsi.readback_callback;
			mc->session_render.readback_userdata = mc->xsi.readback_userdata;
			U_LOG_I("Session has readback callback (Windows offscreen mode)");
		}
		if (mc->xsi.shared_texture_handle != NULL) {
			mc->session_render.shared_texture_handle = mc->xsi.shared_texture_handle;
			U_LOG_I("Session has shared texture handle %p (Windows zero-copy mode)",
			        mc->session_render.shared_texture_handle);
		}
		if (mc->xsi.external_window_handle == NULL && mc->xsi.readback_callback == NULL &&
		    mc->xsi.shared_texture_handle == NULL) {
			// No external window - create our own at native display resolution
			uint32_t win_w = mc->msc->base.info.display_pixel_width;
			uint32_t win_h = mc->msc->base.info.display_pixel_height;
			if (win_w == 0 || win_h == 0) {
				win_w = 1920;
				win_h = 1080;
			}
			U_LOG_W("No external HWND provided, creating self-owned window (%ux%u)", win_w, win_h);
			struct comp_d3d11_window *own_win = NULL;
			xrt_result_t xret = comp_d3d11_window_create(
			    win_w, win_h,
			    mc->msc->base.info.display_screen_left,
			    mc->msc->base.info.display_screen_top,
			    &own_win);
			if (xret == XRT_SUCCESS && own_win != NULL) {
				mc->session_render.own_window = own_win;
				mc->session_render.owns_window = true;
				mc->session_render.external_window_handle = comp_d3d11_window_get_hwnd(own_win);
				U_LOG_W("Created self-owned window: HWND=%p",
				        mc->session_render.external_window_handle);

				// Enable qwerty keyboard/mouse input on the self-owned window
				if (mc->xsysd != NULL) {
					comp_d3d11_window_set_system_devices(own_win, mc->xsysd);
				}
			} else {
				U_LOG_E("Failed to create self-owned window: %d", xret);
			}
		}
#endif

#ifdef XRT_OS_MACOS
		if (mc->xsi.external_window_handle != NULL) {
			// External NSView provided — use per-session rendering.
			// No runtime window needed (factory is deferred, skips creation).
			mc->session_render.external_window_handle = mc->xsi.external_window_handle;
			U_LOG_I("Session has external NSView %p, will use per-session rendering",
			        mc->session_render.external_window_handle);
		} else if (mc->xsi.readback_callback != NULL) {
			// Offscreen readback — composited pixels delivered via callback.
			mc->session_render.readback_callback = mc->xsi.readback_callback;
			mc->session_render.readback_userdata = mc->xsi.readback_userdata;
			U_LOG_I("Session has readback callback, will use offscreen rendering");
		} else if (mc->xsi.shared_texture_handle != NULL) {
			// Zero-copy shared texture — IOSurface for Metal texture sharing.
			mc->session_render.shared_texture_handle = mc->xsi.shared_texture_handle;
			U_LOG_I("Session has shared IOSurface %p, will use zero-copy rendering",
			        mc->session_render.shared_texture_handle);
		} else {
			// No external view — the service owns the window (shell Tier 1,
			// #48). Engage per-session rendering; the macOS comp_target
			// (comp_window_macos) creates the runtime-owned NSWindow +
			// CAMetalLayer in init_post_vulkan. Mirrors the Android
			// use_android_surface signal. (The dead init_main_target vtable
			// slot — never assigned anywhere — was the old, non-functional
			// path here.)
			mc->session_render.use_macos_surface = true;
			U_LOG_I("macOS: enabling per-session rendering (service-owned NSWindow)");
		}
#endif

#ifdef XRT_OS_ANDROID
		// Out-of-process Android (#510): the app's surface reaches the service
		// over the IPC injection path (Client.java passAppSurface →
		// MonadoImpl → android_globals), not as an external_window_handle
		// through IPC. Engage per-session rendering; the Android comp_target
		// (comp_window_android) pulls the live surface from android_globals.
		mc->session_render.use_android_surface = true;
		U_LOG_I("Android: enabling per-session rendering (surface via android_globals)");

		// Counterpart of end_session's release (#563/#1039): the DP is cached
		// across end→begin (#39), so it has to re-assert its lens preference.
		// Nothing to call here — `state.session_active` below is the input,
		// and the main loop's convergence pass re-asserts on the next frame
		// IF the output surface is also live. That subsumes #1046's fix (a
		// resume issued here was a no-op because session_render.display_processor
		// is still NULL until the lazy init_session_render) and refuses to take
		// a lens vote for a session begun while its window is still gone.
#endif
		// A new session gets an immediate per-session init attempt (#1006).
		mc->session_render.init_retry_after_ns = 0;
		mc->session_render.init_fail_count = 0;
		multi_system_compositor_update_session_status(mc->msc, true);
		mc->state.session_active = true;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_end_session(struct xrt_compositor *xc)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	assert(mc->state.session_active);
	if (mc->state.session_active) {
		// Deactivate the session FIRST, under the lock the render thread holds
		// in transfer_layers_locked: on Android use_android_surface keeps
		// has_session_render() true even after the handle clears below, so the
		// lazy re-init gate keys on session_active — flipping it only after
		// the teardown left a window where the render thread rebuilt the very
		// target we are tearing down, racing vkCreateAndroidSurfaceKHR against
		// the old swapchain's BufferQueue connection (#528,
		// VK_ERROR_NATIVE_WINDOW_IN_USE_KHR storm).
		//
		// #1005: and under render_lock — the frame no longer runs under
		// list_and_timing_lock, so this is what waits out a frame in flight.
		os_mutex_lock(&mc->msc->render_lock);
		os_mutex_lock(&mc->msc->list_and_timing_lock);
		mc->state.session_active = false;
		os_mutex_unlock(&mc->msc->list_and_timing_lock);
		os_mutex_unlock(&mc->msc->render_lock);
		multi_system_compositor_update_session_status(mc->msc, false);

		// Clean up per-session render resources
		if (mc->session_render.initialized) {
			// Save handle for logging before we NULL it
			void *saved_window_handle = mc->session_render.external_window_handle;

			// Mark as not initialized AND clear the window handle under
			// the compositor lock. Both must be cleared atomically so the
			// compositor thread's has_session_render() returns false and
			// won't attempt re-initialization during teardown.
			// #1005: render_lock first, so a frame still rendering this
			// session finishes before its resources are torn down below.
			os_mutex_lock(&mc->msc->render_lock);
			os_mutex_lock(&mc->msc->list_and_timing_lock);
			mc->session_render.initialized = false;
			mc->session_render.external_window_handle = NULL;
			mc->session_render.readback_callback = NULL;
			mc->session_render.shared_texture_handle = NULL;
			// macOS (#48): unlike Android (which keeps use_android_surface true
			// across end→begin via the session_active gate), the service-owned
			// window is cheap to recreate, so clear it here like the handle
			// fields — begin_session re-sets it on the next session.
			mc->session_render.use_macos_surface = false;
			os_mutex_unlock(&mc->msc->list_and_timing_lock);
			os_mutex_unlock(&mc->msc->render_lock);

			struct vk_bundle *vk = comp_target_service_get_vk(mc->msc->target_service);

			// Wait for any pending GPU work to complete before cleanup —
			// bounded (#1007). If it never lands (wedged device / hung DP),
			// LEAK this session's Vulkan objects (vk = NULL skips every
			// destroy below) instead of freeing memory the GPU may still
			// read, and instead of parking this IPC thread forever.
			if (vk != NULL && mc->session_render.fenced_buffer >= 0) {
				if (multi_wait_fences_bounded(
				        vk, 1, &mc->session_render.fences[mc->session_render.fenced_buffer],
				        MULTI_FENCE_DEADLINE_NS, "end_session") == VK_TIMEOUT) {
					U_LOG_E(
					    "end_session: GPU work still pending after %d ms - leaking per-session "
					    "Vulkan objects (#1007)",
					    (int)(MULTI_FENCE_DEADLINE_NS / U_TIME_1MS_IN_NS));
					vk = NULL;
				}
				mc->session_render.fenced_buffer = -1;
			}

#ifdef XRT_OS_ANDROID
			// Keep the display processor (and, below, its borrowed command
			// pool) alive across end→begin: session end/begin is a routine
			// cycle now (SAF picker round-trip, #528), vendor DP creation is
			// expensive (CNSDK init ~1 s), and CNSDK teardown is unreliable —
			// leiaCore 0.10.x core release joins an internal thread that never
			// exits, hanging this IPC handler and deadlocking the client in
			// xrEndSession (displayxr-leia-plugin#39). init_session_render
			// reuses the cached pair; the real destroy happens at client
			// teardown.
			//
			// But it MUST release its lens preference: this session no
			// longer has a window, so it must stop weaving and give its
			// vote back (#1039). Not by forcing the panel to 2D — with a
			// sibling window still weaving that would flatten the panel
			// underneath it; when this was the LAST vote the vendor
			// arbiter drops the lens itself, which is what keeps the home
			// screen / picker out of a 3D lens (#563).
			//
			// The release is driven by `state.session_active`, cleared at
			// the top of this function, plus the main loop's convergence
			// pass. Calling the DP from here instead would race that pass
			// (this runs on an IPC handler thread with the lock dropped)
			// — see the note on multi_compositor_set_window_visible_locked.
#else
			// Destroy display processor (owns any vendor SDK handles).
			// Unpublished under the lock first (#1007).
			multi_compositor_detach_and_destroy_dp(mc);
#endif

			// Destroy fences (generic Vulkan)
			if (vk != NULL && mc->session_render.fences != NULL) {
				for (uint32_t i = 0; i < mc->session_render.buffer_count; i++) {
					if (mc->session_render.fences[i] != VK_NULL_HANDLE) {
						vk->vkDestroyFence(vk->device, mc->session_render.fences[i], NULL);
					}
				}
			}
			free(mc->session_render.fences);
			mc->session_render.fences = NULL;

			// Free command buffer array (command buffers destroyed with pool)
#ifdef XRT_OS_ANDROID
			// The pool survives end_session here (cached with the DP), so the
			// buffers must be freed explicitly.
			if (vk != NULL && mc->session_render.cmd_buffers != NULL &&
			    mc->session_render.cmd_pool != VK_NULL_HANDLE && mc->session_render.buffer_count > 0) {
				vk->vkFreeCommandBuffers(vk->device, mc->session_render.cmd_pool,
				                         mc->session_render.buffer_count,
				                         mc->session_render.cmd_buffers);
			}
#endif
			free(mc->session_render.cmd_buffers);
			mc->session_render.cmd_buffers = NULL;

			// Destroy framebuffers and render pass
			if (vk != NULL && mc->session_render.framebuffers != NULL) {
				for (uint32_t i = 0; i < mc->session_render.buffer_count; i++) {
					if (mc->session_render.framebuffers[i] != VK_NULL_HANDLE) {
						vk->vkDestroyFramebuffer(vk->device, mc->session_render.framebuffers[i],
						                         NULL);
					}
				}
			}
			free(mc->session_render.framebuffers);
			mc->session_render.framebuffers = NULL;
			mc->session_render.buffer_count = 0;

			if (mc->session_render.render_pass != VK_NULL_HANDLE) {
				if (vk != NULL) {
					vk->vkDestroyRenderPass(vk->device, mc->session_render.render_pass, NULL);
				}
				mc->session_render.render_pass = VK_NULL_HANDLE;
			}

			// Destroy command pool
#ifndef XRT_OS_ANDROID
			// On Android the pool is cached across end→begin together with
			// the display processor, which borrowed it at factory time and
			// allocates per-frame command buffers from it (#528).
			if (mc->session_render.cmd_pool != VK_NULL_HANDLE) {
				if (vk != NULL) {
					vk->vkDestroyCommandPool(vk->device, mc->session_render.cmd_pool, NULL);
				}
				mc->session_render.cmd_pool = VK_NULL_HANDLE;
			}
#endif

			// Destroy per-session target using the service
			if (mc->session_render.target != NULL && mc->msc->target_service != NULL) {
				comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
				U_LOG_I("Destroyed per-session target for HWND %p", saved_window_handle);
			}

			U_LOG_I("Cleaned up per-session render resources for HWND %p", saved_window_handle);
		}
#ifdef XRT_OS_WINDOWS
		if (mc->session_render.owns_window && mc->session_render.own_window != NULL) {
			comp_d3d11_window_destroy(&mc->session_render.own_window);
			U_LOG_W("Destroyed self-owned window");
		}
		mc->session_render.owns_window = false;
#endif
		mc->session_render.window_close_exit_sent = false;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_predict_frame(struct xrt_compositor *xc,
                               int64_t *out_frame_id,
                               int64_t *out_wake_time_ns,
                               int64_t *out_predicted_gpu_time_ns,
                               int64_t *out_predicted_display_time_ns,
                               int64_t *out_predicted_display_period_ns)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);
	int64_t now_ns = os_monotonic_get_ns();
	os_mutex_lock(&mc->msc->list_and_timing_lock);

	u_pa_predict(                         //
	    mc->upa,                          //
	    now_ns,                           //
	    out_frame_id,                     //
	    out_wake_time_ns,                 //
	    out_predicted_display_time_ns,    //
	    out_predicted_display_period_ns); //

	os_mutex_unlock(&mc->msc->list_and_timing_lock);

	*out_predicted_gpu_time_ns = 0;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_mark_frame(struct xrt_compositor *xc,
                            int64_t frame_id,
                            enum xrt_compositor_frame_point point,
                            int64_t when_ns)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	int64_t now_ns = os_monotonic_get_ns();

	switch (point) {
	case XRT_COMPOSITOR_FRAME_POINT_WOKE:
		os_mutex_lock(&mc->msc->list_and_timing_lock);
		u_pa_mark_point(mc->upa, frame_id, U_TIMING_POINT_WAKE_UP, now_ns);
		os_mutex_unlock(&mc->msc->list_and_timing_lock);
		break;
	default: assert(false);
	}

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_wait_frame(struct xrt_compositor *xc,
                            int64_t *out_frame_id,
                            int64_t *out_predicted_display_time_ns,
                            int64_t *out_predicted_display_period_ns)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

#ifdef XRT_OS_WINDOWS
	// Check if self-owned window was closed (ESC, close button, ALT+F4)
	if (mc->session_render.owns_window && mc->session_render.own_window != NULL &&
	    !comp_d3d11_window_is_valid(mc->session_render.own_window)) {
		if (!mc->session_render.window_close_exit_sent) {
			U_LOG_W("Self-owned window closed - requesting session exit");
			union xrt_session_event xse = XRT_STRUCT_INIT;
			xse.type = XRT_SESSION_EVENT_EXIT_REQUEST;
			(void)multi_compositor_push_event(mc, &xse);
			mc->session_render.window_close_exit_sent = true;
		}
		// Return frame_id = -1 so do_wait_frame_and_checks() returns
		// XR_ERROR_RUNTIME_FAILURE, causing xrWaitFrame to fail and the
		// app to exit its frame loop cleanly.
		*out_frame_id = -1;
		*out_predicted_display_time_ns = (int64_t)os_monotonic_get_ns();
		*out_predicted_display_period_ns = U_TIME_1S_IN_NS / 60;
		return XRT_SUCCESS;
	}
#endif
#ifdef XRT_OS_MACOS
	// Check if macOS window was closed (close button or Escape key).
	// The flag is set by oxr_macos_pump_events() on the main thread.
	{
		extern bool oxr_macos_window_closed(void);
		if (oxr_macos_window_closed()) {
			if (!mc->session_render.window_close_exit_sent) {
				U_LOG_W("macOS window closed - requesting session exit");
				union xrt_session_event xse = XRT_STRUCT_INIT;
				xse.type = XRT_SESSION_EVENT_EXIT_REQUEST;
				(void)multi_compositor_push_event(mc, &xse);
				mc->session_render.window_close_exit_sent = true;
			}
			// Return frame_id = -1 so do_wait_frame_and_checks()
			// returns XR_ERROR_RUNTIME_FAILURE, causing xrWaitFrame
			// to fail and the app to exit its frame loop cleanly.
			*out_frame_id = -1;
			*out_predicted_display_time_ns = (int64_t)os_monotonic_get_ns();
			*out_predicted_display_period_ns = U_TIME_1S_IN_NS / 60;
			return XRT_SUCCESS;
		}
	}
#endif

	int64_t frame_id = -1;
	int64_t wake_up_time_ns = 0;
	int64_t predicted_gpu_time_ns = 0;

	xrt_comp_predict_frame(               //
	    xc,                               //
	    &frame_id,                        //
	    &wake_up_time_ns,                 //
	    &predicted_gpu_time_ns,           //
	    out_predicted_display_time_ns,    //
	    out_predicted_display_period_ns); //

	// Wait until the given wake up time.
	u_wait_until(&mc->frame_sleeper, wake_up_time_ns);

	int64_t now_ns = os_monotonic_get_ns();

	// Signal that we woke up.
	xrt_comp_mark_frame(xc, frame_id, XRT_COMPOSITOR_FRAME_POINT_WOKE, now_ns);

	*out_frame_id = frame_id;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	os_mutex_lock(&mc->msc->list_and_timing_lock);
	int64_t now_ns = os_monotonic_get_ns();
	u_pa_mark_point(mc->upa, frame_id, U_TIMING_POINT_BEGIN, now_ns);
	os_mutex_unlock(&mc->msc->list_and_timing_lock);

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);
	int64_t now_ns = os_monotonic_get_ns();

	os_mutex_lock(&mc->msc->list_and_timing_lock);
	u_pa_mark_discarded(mc->upa, frame_id, now_ns);
	os_mutex_unlock(&mc->msc->list_and_timing_lock);

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	// As early as possible.
	int64_t now_ns = os_monotonic_get_ns();
	os_mutex_lock(&mc->msc->list_and_timing_lock);
	u_pa_mark_delivered(mc->upa, data->frame_id, now_ns, data->display_time_ns);
	os_mutex_unlock(&mc->msc->list_and_timing_lock);

	/*
	 * We have to block here for the waiting thread to push the last
	 * submitted frame from the progress slot to the scheduled slot,
	 * it only does after the sync object has signaled completion.
	 *
	 * If the previous frame's GPU work has not completed that means we
	 * will block here, but that is okay as the app has already submitted
	 * the GPU for this frame. This should have very little impact on GPU
	 * utilisation, if any.
	 */
	wait_for_wait_thread(mc);

	assert(mc->progress.layer_count == 0);
	U_ZERO(&mc->progress);

	mc->progress.active = true;
	mc->progress.data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_projection(struct xrt_compositor *xc,
                                  struct xrt_device *xdev,
                                  struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                  const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);
	(void)mc;

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	for (uint32_t i = 0; i < data->view_count; ++i) {
		xrt_swapchain_reference(&mc->progress.layers[index].xscs[i], xsc[i]);
	}
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_projection_depth(struct xrt_compositor *xc,
                                        struct xrt_device *xdev,
                                        struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                        struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                        const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;

	for (uint32_t i = 0; i < data->view_count; ++i) {
		xrt_swapchain_reference(&mc->progress.layers[index].xscs[i], xsc[i]);
		xrt_swapchain_reference(&mc->progress.layers[index].xscs[i + data->view_count], d_xsc[i]);
	}
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_quad(struct xrt_compositor *xc,
                            struct xrt_device *xdev,
                            struct xrt_swapchain *xsc,
                            const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_cube(struct xrt_compositor *xc,
                            struct xrt_device *xdev,
                            struct xrt_swapchain *xsc,
                            const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_cylinder(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc,
                                const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_equirect1(struct xrt_compositor *xc,
                                 struct xrt_device *xdev,
                                 struct xrt_swapchain *xsc,
                                 const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_equirect2(struct xrt_compositor *xc,
                                 struct xrt_device *xdev,
                                 struct xrt_swapchain *xsc,
                                 const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

/*!
 * Passthrough layer (#1547). No swapchain — the app is asking for an
 * environment-blend composition, not handing over pixels — so only the xdev
 * and the layer data are enqueued. comp_multi_system's transfer switch hands
 * it to the target compositor (do_passthrough_layer), which accepts it and
 * draws nothing, exactly like the native compositors do.
 *
 * Wiring the slot is the point: ipc_server_handler's
 * _update_passthrough_layer() calls xrt_comp_layer_passthrough() on this
 * compositor, and a NULL slot there was a call through a null function
 * pointer on the service thread (the same gap #1544 fixed in the GL lane).
 */
static xrt_result_t
multi_compositor_layer_passthrough(struct xrt_compositor *xc,
                                   struct xrt_device *xdev,
                                   const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_window_space(struct xrt_compositor *xc,
                                    struct xrt_device *xdev,
                                    struct xrt_swapchain *xsc,
                                    const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

/*!
 * Local-2D layer (XR_DXR_local_3d_zone v3, #439 Phase 3). The
 * service/multi-compositor consumer is out of scope for v1 (in-process
 * native compositors first — docs/roadmap/unified-2d-3d-phase3-impl.md §2),
 * so drop with a one-time WARN; never an error (layers are advisory
 * compositing). Deliberately NOT enqueued into progress — the
 * comp_multi_system transfer switch would log an unhandled-type error.
 */
static xrt_result_t
multi_compositor_layer_local_2d(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc,
                                const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	// Enqueue like a window-space layer (single swapchain). The per-session
	// render path (Android OOP, #568) blits it into the target's 2D region;
	// the shared/downstream path drops it quietly (comp_multi_system switch).
	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	xrt_swapchain_reference(&mc->progress.layers[index].xscs[0], xsc);
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

/*!
 * 3D display zone layer (XR_DXR_display_zones P5, ADR-027). Enqueued into
 * the progress slot projection-style (one swapchain reference per view);
 * comp_multi_system's transfer switch hands it to the target compositor,
 * which drops with its own one-shot WARN if it has no zone consumer.
 */
static xrt_result_t
multi_compositor_layer_zone_3d(struct xrt_compositor *xc,
                               struct xrt_device *xdev,
                               struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                               const struct xrt_layer_data *data)
{
	struct multi_compositor *mc = multi_compositor(xc);

	size_t index = mc->progress.layer_count++;
	mc->progress.layers[index].xdev = xdev;
	for (uint32_t i = 0; i < data->view_count; ++i) {
		xrt_swapchain_reference(&mc->progress.layers[index].xscs[i], xsc[i]);
	}
	mc->progress.layers[index].data = *data;

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);
	struct xrt_compositor_fence *xcf = NULL;
	int64_t frame_id = mc->progress.data.frame_id;
	mc->progress.commit_ns = os_monotonic_get_ns();

	do {
		if (!xrt_graphics_sync_handle_is_valid(sync_handle)) {
			break;
		}

		xrt_result_t xret = xrt_comp_import_fence( //
		    &mc->msc->xcn->base,                   //
		    sync_handle,                           //
		    &xcf);                                 //
		/*!
		 * If import_fence succeeded, we have transferred ownership to
		 * the compositor; no need to do anything more. If the call
		 * failed we need to close the handle.
		 */
		if (xret == XRT_SUCCESS) {
			break;
		}

		u_graphics_sync_unref(&sync_handle);
	} while (false); // Goto without the labels.

	if (xcf != NULL) {
		push_fence_to_wait_thread(mc, frame_id, xcf);
	} else {
		// Assume that the app side compositor waited.
		int64_t now_ns = os_monotonic_get_ns();

		os_mutex_lock(&mc->msc->list_and_timing_lock);
		u_pa_mark_gpu_done(mc->upa, frame_id, now_ns);
		os_mutex_unlock(&mc->msc->list_and_timing_lock);

		wait_for_scheduled_free(mc);
	}

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_layer_commit_with_semaphore(struct xrt_compositor *xc,
                                             struct xrt_compositor_semaphore *xcsem,
                                             uint64_t value)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);
	int64_t frame_id = mc->progress.data.frame_id;
	mc->progress.commit_ns = os_monotonic_get_ns();

	push_semaphore_to_wait_thread(mc, frame_id, xcsem, value);

	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_set_thread_hint(struct xrt_compositor *xc, enum xrt_thread_hint hint, uint32_t thread_id)
{
	// No-op
	return XRT_SUCCESS;
}

static xrt_result_t
multi_compositor_get_display_refresh_rate(struct xrt_compositor *xc, float *out_display_refresh_rate_hz)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	return xrt_comp_get_display_refresh_rate(&mc->msc->xcn->base, out_display_refresh_rate_hz);
}

static xrt_result_t
multi_compositor_request_display_refresh_rate(struct xrt_compositor *xc, float display_refresh_rate_hz)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	xrt_comp_request_display_refresh_rate(&mc->msc->xcn->base, display_refresh_rate_hz);

#ifdef XRT_OS_ANDROID
	// TODO: notify the display refresh changed event by android display callback function.
	float current_refresh_rate_hz =
	    android_custom_surface_get_display_refresh_rate(android_globals_get_vm(), android_globals_get_context());

	if (current_refresh_rate_hz != 0 && current_refresh_rate_hz != mc->current_refresh_rate_hz) {
		xrt_syscomp_notify_display_refresh_changed(&mc->msc->base, xc, mc->current_refresh_rate_hz,
		                                           current_refresh_rate_hz);
		mc->current_refresh_rate_hz = current_refresh_rate_hz;
	}
#endif

	return XRT_SUCCESS;
}

static void
multi_compositor_destroy(struct xrt_compositor *xc);

bool
multi_compositor_is(const struct xrt_compositor *xc)
{
	return xc != NULL && xc->destroy == multi_compositor_destroy;
}

static void
multi_compositor_destroy(struct xrt_compositor *xc)
{
	COMP_TRACE_MARKER();

	struct multi_compositor *mc = multi_compositor(xc);

	// Drop any workspace chrome registered for this client (#48) so a reused
	// compositor pointer never inherits a stale entry / dangling swapchain ref.
	comp_multi_workspace_chrome_clear(xc);

#ifdef COMP_MULTI_HAVE_WEAVE
	// XR_DXR_weave present-owner resources (#759 macOS / #1036 Android /
	// #1699 desktop Linux) — no-op if this client never used the weave service.
	comp_multi_weave_fini(mc);
#endif

	if (mc->state.session_active) {
		multi_system_compositor_update_session_status(mc->msc, false);
		mc->state.session_active = false;
	}

	// #1005: unlist FIRST, under render_lock + list_and_timing_lock. Holding
	// render_lock means no frame is in flight; once we are off msc->clients
	// the next frame's snapshot cannot contain us, so everything below runs
	// with no lock and no frame can touch this client again.
	os_mutex_lock(&mc->msc->render_lock);
	os_mutex_lock(&mc->msc->list_and_timing_lock);

	// Remove it from the list of clients.
	bool was_bridge = mc->xsi.is_bridge_relay;
	for (size_t i = 0; i < MULTI_MAX_CLIENTS; i++) {
		if (mc->msc->clients[i] == mc) {
			mc->msc->clients[i] = NULL;
		}
	}

	if (was_bridge) {
		extern bool g_bridge_relay_active;
		bool any_bridge = false;
		for (size_t i = 0; i < MULTI_MAX_CLIENTS; i++) {
			if (mc->msc->clients[i] != NULL && mc->msc->clients[i]->xsi.is_bridge_relay) {
				any_bridge = true;
				break;
			}
		}
		g_bridge_relay_active = any_bridge;
#ifdef XRT_BUILD_DRIVER_QWERTY
		extern void qwerty_set_bridge_relay_active(bool);
		qwerty_set_bridge_relay_active(any_bridge);
#endif
		if (!any_bridge) {
			U_LOG_W("Bridge relay session disconnected — legacy sessions revert to compromise scaling");
		}
	}

	os_mutex_unlock(&mc->msc->list_and_timing_lock);
	os_mutex_unlock(&mc->msc->render_lock);

	// The display processor can outlive session_render.initialized: the
	// Android end_session path deliberately caches it across end->begin
	// (leia-plugin#39), so a client that ended its session before
	// disconnecting reaches this destroy with initialized == false and the
	// DP still alive. Destroy it unconditionally — DP destroy implies
	// on_pause, i.e. it releases whatever lens preference the DP still held
	// (#1039), which is what turns the lens off once the LAST window on the
	// panel is gone (#563); the
	// initialized-gated block below destroys it for the still-initialized
	// case (xrt_display_processor_destroy NULLs the pointer, so at most one
	// of the two calls acts).
	//
	// #1007: never destroy it in place. mc is already off msc->clients[] here
	// (the #1005 unlist above, under both locks), so no later frame snapshot
	// reaches it; detach_and_destroy still clears the pointer under
	// render_lock + list_and_timing_lock, the locks every reader of it holds,
	// and destroys it with them dropped (CNSDK release can hang, #39).
	if (!mc->session_render.initialized && mc->session_render.display_processor != NULL) {
		multi_compositor_detach_and_destroy_dp(mc);
	}

	// Clean up per-session render resources if still initialized
	if (mc->session_render.initialized) {
		// Mark as not initialized AND clear the window handle under
		// the compositor lock. Both must be cleared atomically so the
		// compositor thread's has_session_render() returns false and
		// won't attempt re-initialization during teardown.
		os_mutex_lock(&mc->msc->list_and_timing_lock);
		mc->session_render.initialized = false;
		mc->session_render.external_window_handle = NULL;
		mc->session_render.readback_callback = NULL;
		os_mutex_unlock(&mc->msc->list_and_timing_lock);

		struct vk_bundle *vk = comp_target_service_get_vk(mc->msc->target_service);

		// Wait for any pending GPU work to complete before cleanup —
		// bounded (#1007); on expiry leak rather than free in-use objects
		// (vk = NULL skips every Vulkan destroy below).
		if (vk != NULL && mc->session_render.fenced_buffer >= 0) {
			if (multi_wait_fences_bounded(vk, 1,
			                              &mc->session_render.fences[mc->session_render.fenced_buffer],
			                              MULTI_FENCE_DEADLINE_NS, "client destroy") == VK_TIMEOUT) {
				U_LOG_E(
				    "multi_compositor_destroy: GPU work still pending after %d ms - leaking "
				    "per-session Vulkan objects (#1007)",
				    (int)(MULTI_FENCE_DEADLINE_NS / U_TIME_1MS_IN_NS));
				vk = NULL;
			}
			mc->session_render.fenced_buffer = -1;
		}

		// Destroy display processor (owns any vendor SDK handles).
		// Unpublished under the lock first (#1007).
		multi_compositor_detach_and_destroy_dp(mc);

		// Destroy composite resources (intermediate pre-display-processing targets)
		if (vk != NULL && mc->session_render.composite_initialized) {
			if (mc->session_render.composite_ubo_buffer != VK_NULL_HANDLE) {
				vk->vkDestroyBuffer(vk->device, mc->session_render.composite_ubo_buffer, NULL);
			}
			if (mc->session_render.composite_ubo_memory != VK_NULL_HANDLE) {
				vk->vkFreeMemory(vk->device, mc->session_render.composite_ubo_memory, NULL);
			}
			vk->vkDestroyDescriptorPool(vk->device, mc->session_render.composite_desc_pool, NULL);
			vk->vkDestroySampler(vk->device, mc->session_render.composite_sampler, NULL);
			vk->vkDestroyPipeline(vk->device, mc->session_render.composite_pipeline, NULL);
			vk->vkDestroyPipelineLayout(vk->device, mc->session_render.composite_pipe_layout, NULL);
			vk->vkDestroyDescriptorSetLayout(vk->device, mc->session_render.composite_desc_layout, NULL);
			for (int i = 0; i < 2; i++) {
				if (mc->session_render.composite_framebuffers[i] != VK_NULL_HANDLE) {
					vk->vkDestroyFramebuffer(vk->device, mc->session_render.composite_framebuffers[i], NULL);
				}
			}
			vk->vkDestroyRenderPass(vk->device, mc->session_render.composite_render_pass, NULL);
			for (int i = 0; i < 2; i++) {
				if (mc->session_render.composite_eye_views[i] != VK_NULL_HANDLE) {
					vk->vkDestroyImageView(vk->device, mc->session_render.composite_eye_views[i], NULL);
				}
				if (mc->session_render.composite_images[i] != VK_NULL_HANDLE) {
					vk->vkDestroyImage(vk->device, mc->session_render.composite_images[i], NULL);
				}
				if (mc->session_render.composite_memories[i] != VK_NULL_HANDLE) {
					vk->vkFreeMemory(vk->device, mc->session_render.composite_memories[i], NULL);
				}
			}
			if (mc->session_render.shaders_loaded) {
				render_shaders_fini(&mc->session_render.shaders, vk);
				mc->session_render.shaders_loaded = false;
			}
			if (mc->session_render.pipeline_cache != VK_NULL_HANDLE) {
				vk->vkDestroyPipelineCache(vk->device, mc->session_render.pipeline_cache, NULL);
				mc->session_render.pipeline_cache = VK_NULL_HANDLE;
			}
			mc->session_render.composite_initialized = false;
		}

		// Destroy HUD resources
		if (vk != NULL && mc->session_render.hud_gpu_initialized) {
			vk_hud_blend_fini(&mc->session_render.hud_blend, vk);
			if (mc->session_render.hud_staging_mapped != NULL && mc->session_render.hud_staging_memory != VK_NULL_HANDLE) {
				vk->vkUnmapMemory(vk->device, mc->session_render.hud_staging_memory);
				mc->session_render.hud_staging_mapped = NULL;
			}
			if (mc->session_render.hud_staging_buffer != VK_NULL_HANDLE) {
				vk->vkDestroyBuffer(vk->device, mc->session_render.hud_staging_buffer, NULL);
			}
			if (mc->session_render.hud_staging_memory != VK_NULL_HANDLE) {
				vk->vkFreeMemory(vk->device, mc->session_render.hud_staging_memory, NULL);
			}
			if (mc->session_render.hud_image != VK_NULL_HANDLE) {
				vk->vkDestroyImage(vk->device, mc->session_render.hud_image, NULL);
			}
			if (mc->session_render.hud_memory != VK_NULL_HANDLE) {
				vk->vkFreeMemory(vk->device, mc->session_render.hud_memory, NULL);
			}
			mc->session_render.hud_gpu_initialized = false;
		}
		u_hud_destroy(&mc->session_render.hud);

		// #1073 T0: release the runtime-supplied compose-under backdrop.
		comp_bg2d_teardown(&mc->session_render.bg2d, vk);

		// Destroy workspace chrome blend (#48) — its own flag, independent of
		// the HUD (chrome can be present without the FPS HUD being enabled).
		if (vk != NULL && mc->session_render.chrome_blend_initialized) {
			vk_hud_blend_fini(&mc->session_render.chrome_blend, vk);
			mc->session_render.chrome_blend_initialized = false;
		}

		// Destroy fences (generic Vulkan)
		if (vk != NULL && mc->session_render.fences != NULL) {
			for (uint32_t i = 0; i < mc->session_render.buffer_count; i++) {
				if (mc->session_render.fences[i] != VK_NULL_HANDLE) {
					vk->vkDestroyFence(vk->device, mc->session_render.fences[i], NULL);
				}
			}
		}
		free(mc->session_render.fences);
		mc->session_render.fences = NULL;

		free(mc->session_render.cmd_buffers);
		mc->session_render.cmd_buffers = NULL;

		// Destroy framebuffers and render pass
		if (vk != NULL && mc->session_render.framebuffers != NULL) {
			for (uint32_t i = 0; i < mc->session_render.buffer_count; i++) {
				if (mc->session_render.framebuffers[i] != VK_NULL_HANDLE) {
					vk->vkDestroyFramebuffer(vk->device, mc->session_render.framebuffers[i], NULL);
				}
			}
		}
		free(mc->session_render.framebuffers);
		mc->session_render.framebuffers = NULL;
		mc->session_render.buffer_count = 0;

		if (mc->session_render.render_pass != VK_NULL_HANDLE) {
			if (vk != NULL) {
				vk->vkDestroyRenderPass(vk->device, mc->session_render.render_pass, NULL);
			}
			mc->session_render.render_pass = VK_NULL_HANDLE;
		}

		if (mc->session_render.cmd_pool != VK_NULL_HANDLE) {
			if (vk != NULL) {
				vk->vkDestroyCommandPool(vk->device, mc->session_render.cmd_pool, NULL);
			}
			mc->session_render.cmd_pool = VK_NULL_HANDLE;
		}

		// Destroy display processor crop images (imageRect sub-region extraction)
		if (vk != NULL && mc->session_render.dp_crop_initialized) {
			for (int i = 0; i < 2; i++) {
				if (mc->session_render.dp_crop_views[i] != VK_NULL_HANDLE)
					vk->vkDestroyImageView(vk->device, mc->session_render.dp_crop_views[i], NULL);
				if (mc->session_render.dp_crop_images[i] != VK_NULL_HANDLE)
					vk->vkDestroyImage(vk->device, mc->session_render.dp_crop_images[i], NULL);
				if (mc->session_render.dp_crop_memories[i] != VK_NULL_HANDLE)
					vk->vkFreeMemory(vk->device, mc->session_render.dp_crop_memories[i], NULL);
			}
			mc->session_render.dp_crop_initialized = false;
		}

		// Destroy SBS flip image (Y-flip before display processing — not vendor-specific)
		if (vk != NULL && mc->session_render.flip_initialized) {
			if (mc->session_render.flip_sbs_view != VK_NULL_HANDLE)
				vk->vkDestroyImageView(vk->device, mc->session_render.flip_sbs_view, NULL);
			if (mc->session_render.flip_sbs_image != VK_NULL_HANDLE)
				vk->vkDestroyImage(vk->device, mc->session_render.flip_sbs_image, NULL);
			if (mc->session_render.flip_sbs_memory != VK_NULL_HANDLE)
				vk->vkFreeMemory(vk->device, mc->session_render.flip_sbs_memory, NULL);
			mc->session_render.flip_initialized = false;
		}

		if (mc->session_render.target != NULL && mc->msc->target_service != NULL) {
			comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
		}
	}

#ifdef XRT_OS_WINDOWS
	// Destroy self-owned window if we created one
	if (mc->session_render.owns_window && mc->session_render.own_window != NULL) {
		comp_d3d11_window_destroy(&mc->session_render.own_window);
		mc->session_render.owns_window = false;
		U_LOG_W("Destroyed self-owned window in compositor destroy");
	}
#endif

	// Destroy the wait thread, destroy also stops the thread.
	os_thread_helper_destroy(&mc->wait_thread.oth);

	// We are now off the rendering list, clear slots for any swapchains.
	os_mutex_lock(&mc->msc->list_and_timing_lock);
	slot_clear_locked(mc, &mc->progress);
	slot_clear_locked(mc, &mc->scheduled);
	slot_clear_locked(mc, &mc->delivered);
	os_mutex_unlock(&mc->msc->list_and_timing_lock);

	// Does null checking.
	u_pa_destroy(&mc->upa);

	os_precise_sleeper_deinit(&mc->frame_sleeper);
	os_precise_sleeper_deinit(&mc->scheduled_sleeper);

	os_mutex_destroy(&mc->slot_lock);

	free(mc);
}

static void
log_frame_time_diff(int64_t frame_time_ns, int64_t display_time_ns)
{
	int64_t diff_ns = (int64_t)frame_time_ns - (int64_t)display_time_ns;
	bool late = false;
	if (diff_ns < 0) {
		diff_ns = -diff_ns;
		late = true;
	}

	LOG_FRAME_LAG("Frame %s by %.2fms!", late ? "late" : "early", time_ns_to_ms_f(diff_ns));
}

void
multi_compositor_deliver_any_frames(struct multi_compositor *mc, int64_t display_time_ns)
{
	os_mutex_lock(&mc->slot_lock);

	if (!mc->scheduled.active) {
		os_mutex_unlock(&mc->slot_lock);
		return;
	}

	if (time_is_greater_then_or_within_half_ms(display_time_ns, mc->scheduled.data.display_time_ns)) {
		slot_move_and_clear_locked(mc, &mc->delivered, &mc->scheduled);

		int64_t frame_time_ns = mc->delivered.data.display_time_ns;
		if (!time_is_within_half_ms(frame_time_ns, display_time_ns)) {
			log_frame_time_diff(frame_time_ns, display_time_ns);
		}
	}

	os_mutex_unlock(&mc->slot_lock);
}

void
multi_compositor_latch_frame_locked(struct multi_compositor *mc, int64_t when_ns, int64_t system_frame_id)
{
	u_pa_latched(mc->upa, mc->delivered.data.frame_id, when_ns, system_frame_id);
}

void
multi_compositor_retire_delivered_locked(struct multi_compositor *mc, int64_t when_ns)
{
	slot_clear_locked(mc, &mc->delivered);
}

bool
multi_compositor_init_session_render(struct multi_compositor *mc)
{
	// Already initialized
	if (mc->session_render.initialized) {
		return true;
	}

	// No external window handle, readback callback, or shared texture - use shared native compositor.
	// On Android (#510) the surface arrives out-of-band via android_globals, so use_android_surface
	// is the signal to proceed even though all the handle fields are NULL. On macOS (#48) the service
	// owns the NSWindow, so use_macos_surface plays the same role.
	if (mc->session_render.external_window_handle == NULL && mc->session_render.readback_callback == NULL &&
	    mc->session_render.shared_texture_handle == NULL && !mc->session_render.use_android_surface &&
	    !mc->session_render.use_macos_surface) {
		U_LOG_I("init_session_render: no window handle, readback callback, or shared texture, using shared "
		        "compositor");
		return false;
	}

	// Don't try to (re-)init if window close is in progress — the HWND is destroyed
	if (mc->session_render.window_close_exit_sent) {
		return false;
	}

	U_LOG_W("init_session_render: window=%p readback=%p shared_texture=%p — initializing per-session rendering",
	        mc->session_render.external_window_handle,
	        (void *)(uintptr_t)mc->session_render.readback_callback,
	        mc->session_render.shared_texture_handle);

	// Check if target service is available
	if (mc->msc->target_service == NULL) {
		U_LOG_E("No target service available for per-session rendering");
		return false;
	}

#ifdef XRT_OS_WINDOWS
	// Make this thread DPI-aware so Win32 APIs (GetClientRect, ClientToScreen)
	// return physical pixel coordinates. Without this, DPI-virtualized coordinates
	// are mixed with the SR SDK's physical display resolution, causing the
	// interlacing pattern to drift across the screen.
	{
		typedef void *(WINAPI *PFN_SetThreadDpiAwarenessContext)(void *);
		HMODULE user32 = GetModuleHandleA("user32.dll");
		if (user32 != NULL) {
			PFN_SetThreadDpiAwarenessContext pfn =
			    (PFN_SetThreadDpiAwarenessContext)GetProcAddress(
			        user32, "SetThreadDpiAwarenessContext");
			if (pfn != NULL) {
				// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = ((void*)-4)
				pfn((void *)(intptr_t)-4);
				U_LOG_W("Set compositor thread DPI awareness to per-monitor aware v2");
			}
		}
	}
#endif

	// Create per-session comp_target using the target service
	xrt_result_t ret;
	if (mc->session_render.readback_callback != NULL) {
		// Offscreen readback path — no window, composited pixels via callback
		U_LOG_W("About to create offscreen readback comp_target");
		ret = comp_target_service_create_offscreen(mc->msc->target_service,
		                                           mc->session_render.readback_callback,
		                                           mc->session_render.readback_userdata,
		                                           &mc->session_render.target);
	} else {
		// Window path — create from external window handle
		U_LOG_W("About to create per-session comp_target for HWND %p",
		        mc->session_render.external_window_handle);
		ret = comp_target_service_create(mc->msc->target_service,
		                                 mc->session_render.external_window_handle,
		                                 &mc->session_render.target);
	}

	U_LOG_W("comp_target_service_create returned %d, target=%p", ret, (void *)mc->session_render.target);

	if (ret != XRT_SUCCESS) {
		U_LOG_E("Failed to create per-session target: %d", ret);
		return false;
	}

	U_LOG_W("Created per-session comp_target for HWND %p", mc->session_render.external_window_handle);

	//
	// GENERIC VULKAN SETUP (not SR-specific)
	// Command pool, command buffers, fences, render pass, framebuffers
	//

	struct vk_bundle *vk = comp_target_service_get_vk(mc->msc->target_service);
	if (vk == NULL) {
		U_LOG_E("Failed to get Vulkan bundle for per-session rendering");
		comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
		return false;
	}
	U_LOG_W("Got Vulkan bundle: device=%p, physical=%p, queue=%p",
	        (void *)vk->device, (void *)vk->physical_device, (void *)vk->main_queue->queue);

	// Create command pool — unless one survived a previous end_session (Android
	// caches it together with the display processor that borrowed it, #528).
	VkResult vk_ret;
	if (mc->session_render.cmd_pool == VK_NULL_HANDLE) {
		VkCommandPoolCreateInfo pool_info = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		    .queueFamilyIndex = vk->main_queue->family_index,
		    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		};

		vk_ret = vk->vkCreateCommandPool(vk->device, &pool_info, NULL, &mc->session_render.cmd_pool);
		if (vk_ret != VK_SUCCESS) {
			U_LOG_E("Failed to create command pool: %d", vk_ret);
			comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
			return false;
		}
	}

	// Allocate command buffer ring and fences (one per swapchain image)
	uint32_t image_count = mc->session_render.target->image_count;
	U_LOG_W("Allocating command buffer ring: %u buffers", image_count);

	mc->session_render.cmd_buffers = U_TYPED_ARRAY_CALLOC(VkCommandBuffer, image_count);
	mc->session_render.fences = U_TYPED_ARRAY_CALLOC(VkFence, image_count);
	if (mc->session_render.cmd_buffers == NULL || mc->session_render.fences == NULL) {
		U_LOG_E("Failed to allocate command buffer/fence arrays");
		vk->vkDestroyCommandPool(vk->device, mc->session_render.cmd_pool, NULL);
		mc->session_render.cmd_pool = VK_NULL_HANDLE;
		comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
		free(mc->session_render.cmd_buffers);
		free(mc->session_render.fences);
		mc->session_render.cmd_buffers = NULL;
		mc->session_render.fences = NULL;
		return false;
	}

	VkCommandBufferAllocateInfo cb_alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = mc->session_render.cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = image_count,
	};

	vk_ret = vk->vkAllocateCommandBuffers(vk->device, &cb_alloc_info, mc->session_render.cmd_buffers);
	if (vk_ret != VK_SUCCESS) {
		U_LOG_E("Failed to allocate command buffers: %d", vk_ret);
		vk->vkDestroyCommandPool(vk->device, mc->session_render.cmd_pool, NULL);
		mc->session_render.cmd_pool = VK_NULL_HANDLE;
		comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
		free(mc->session_render.cmd_buffers);
		free(mc->session_render.fences);
		mc->session_render.cmd_buffers = NULL;
		mc->session_render.fences = NULL;
		return false;
	}

	// Create fences (signaled so first wait succeeds)
	VkFenceCreateInfo fence_info = {
	    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
	    .flags = VK_FENCE_CREATE_SIGNALED_BIT,
	};

	for (uint32_t i = 0; i < image_count; i++) {
		vk_ret = vk->vkCreateFence(vk->device, &fence_info, NULL, &mc->session_render.fences[i]);
		if (vk_ret != VK_SUCCESS) {
			U_LOG_E("Failed to create fence %u: %d", i, vk_ret);
			for (uint32_t j = 0; j < i; j++) {
				vk->vkDestroyFence(vk->device, mc->session_render.fences[j], NULL);
			}
			vk->vkDestroyCommandPool(vk->device, mc->session_render.cmd_pool, NULL);
			mc->session_render.cmd_pool = VK_NULL_HANDLE;
			comp_target_service_destroy(mc->msc->target_service, &mc->session_render.target);
			free(mc->session_render.cmd_buffers);
			free(mc->session_render.fences);
			mc->session_render.cmd_buffers = NULL;
			mc->session_render.fences = NULL;
			return false;
		}
	}

	mc->session_render.buffer_count = image_count;
	mc->session_render.fenced_buffer = -1;
	U_LOG_W("Created %u command buffers and fences for per-session rendering", image_count);

	// Create render pass (single color attachment, no depth)
	struct comp_target *ct = mc->session_render.target;
	VkAttachmentDescription color_attachment = {
	    .format = ct->format,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
	    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};

	VkAttachmentReference color_ref = {
	    .attachment = 0,
	    .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};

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

	vk_ret = vk->vkCreateRenderPass(vk->device, &rp_info, NULL, &mc->session_render.render_pass);
	if (vk_ret != VK_SUCCESS) {
		U_LOG_E("Failed to create render pass: %d", vk_ret);
		// Continue without framebuffers
	} else {
		U_LOG_W("Created render pass: %p (format=%d)", (void *)mc->session_render.render_pass, ct->format);

		// Create framebuffers for each swapchain image
		mc->session_render.framebuffers = U_TYPED_ARRAY_CALLOC(VkFramebuffer, image_count);
		if (mc->session_render.framebuffers != NULL) {
			for (uint32_t i = 0; i < image_count; i++) {
				VkFramebufferCreateInfo fb_info = {
				    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
				    .renderPass = mc->session_render.render_pass,
				    .attachmentCount = 1,
				    .pAttachments = &ct->images[i].view,
				    .width = ct->width,
				    .height = ct->height,
				    .layers = 1,
				};

				vk_ret = vk->vkCreateFramebuffer(vk->device, &fb_info, NULL,
				                                  &mc->session_render.framebuffers[i]);
				if (vk_ret != VK_SUCCESS) {
					U_LOG_E("Failed to create framebuffer %u: %d", i, vk_ret);
					mc->session_render.framebuffers[i] = VK_NULL_HANDLE;
				}
			}
			U_LOG_W("Created %u framebuffers (%ux%u)", image_count, ct->width, ct->height);
		}
	}

	//
	// DISPLAY PROCESSOR: create via factory (set by driver at init time)
	//

	// The DP below may be reused from an earlier session (#528): it then still
	// holds whatever mode it was told last (comp_multi_mode_wish.h).
	const bool dp_reused = mc->session_render.display_processor != NULL;
	(void)dp_reused; // read on Android only
	if (mc->session_render.display_processor != NULL) {
		// Cached from a previous end_session (Android, #528): vendor DP
		// creation is expensive and CNSDK teardown can hang
		// (displayxr-leia-plugin#39), so the DP rides across session
		// end→begin. It is not bound to the (recreated) swapchain — the
		// target color view is set per frame — and its borrowed command
		// pool was cached alongside it.
		U_LOG_W("Reusing cached display processor for HWND %p (#528)",
		        mc->session_render.external_window_handle);
#ifdef XRT_OS_ANDROID
		// #1032: resume the cached DP HERE, not in begin_session.
		// multi_compositor_end_session pauses it (backlight forced to flat
		// 2D so the home screen behind us isn't shown through a 3D lens),
		// and begin_session is supposed to undo that — but begin_session
		// runs BEFORE this lazy init, so at that point
		// session_render.display_processor is still NULL and its
		// on_resume is a no-op. The vendor DP then stayed paused forever:
		// frames kept presenting but nothing weaved and the panel stayed
		// 2D after the first background/foreground cycle. Observed on the
		// NP02J with two satellite compositors, but it is not
		// satellite-specific — one app backgrounding once is enough.
		//
		// #1039 moved the actual push to the main loop's convergence pass,
		// which keys on (live output surface AND session active) and runs on
		// the same thread as this lazy init — so the cached DP is re-asserted
		// on the next frame, and only if its window really is back.
#endif
	} else {
		xrt_dp_factory_vk_fn_t factory =
		    (xrt_dp_factory_vk_fn_t)mc->msc->base.info.dp_factory_vk;
		if (factory != NULL) {
			// The Leia CNSDK (and likely other Android vendor DPs) must have their
			// async init kicked off from a Looper-bearing thread. This code runs on
			// the comp_multi render worker (no Looper), so on Android
			// multi_dp_factory_create marshals the call onto the service main
			// thread (#510 M2), bounded at 2 s (#1007): the render thread holds
			// render_lock + list_and_timing_lock here, so a wedged main Looper
			// must not freeze every client.
#if defined(COMP_MULTI_SHARED_SURFACE) && defined(COMP_MULTI_PER_SESSION_TARGET)
			// #1006 / R2 measurement: a paused shared-surface DP from an
			// earlier workspace overlay is still alive in this process.
			if (mc->msc->shared_dp != NULL) {
				U_LOG_W(
				    "[#1006] creating a per-session DP while the (paused) shared DP is alive in this "
				    "process - two vendor cores in one process (R2)");
			}
#endif
			xrt_result_t dp_ret =
			    multi_dp_factory_create(factory,                                        //
			                            vk,                                             // vk_bundle
			                            (void *)(uintptr_t)mc->session_render.cmd_pool, // cmd_pool
			                            mc->session_render.external_window_handle,      // window_handle
			                            (int32_t)ct->format,                            // target_format
			                            &mc->session_render.display_processor);         // out_xdp
			if (dp_ret != XRT_SUCCESS) {
				U_LOG_W("Display processor factory failed: %d (continuing without)", dp_ret);
				mc->session_render.display_processor = NULL;
			} else {
				U_LOG_W("Created display processor via factory for HWND %p",
				        mc->session_render.external_window_handle);
			}
		}
	}

#ifdef XRT_OS_ANDROID
	// #568: enable the transparent-background alpha-gate on the vendor DP so the
	// weaved avatar floats over the live screen (the DP reconstructs alpha that
	// the weave destroys — the same transparent-texture path as Windows; NOT
	// chroma-key). Safe on any DP: the wrapper struct_size-gates and no-ops if
	// the plug-in didn't advertise the xrt_display_processor_vk variant. Covers
	// both the freshly-created and the cached (#528) DP. On Android the platform
	// (SurfaceFlinger) always presents, so client_presents = true.
	mc->session_render.dp_transparent = android_transparent_requested(mc);
	// A hardware request recorded before the display processor existed
	// (media-player idle splash, #64: xrRequestDisplayRenderingModeDXR is legal
	// from session begin, session_render is initialised by the render worker
	// later). Apply it now. A fresh DP starts in 3D, so only a 2D wish needs
	// acting on; a REUSED DP may still hold the 2D an xrEndSession asked for,
	// so it is told a 3D wish too (comp_multi_mode_wish.h).
	{
		bool want_3d = true;
		if (mc->session_render.display_processor != NULL &&
		    comp_multi_mode_wish_apply_at_init(dp_reused, mc->hardware_display_3d,
		                                       debug_get_bool_option_multi_mode_wish_keep(), &want_3d)) {
			const bool ok =
			    xrt_display_processor_request_display_mode(mc->session_render.display_processor, want_3d);
			U_LOG_W("HW3D_DBG applied the standing %s wish after session_render init (%s DP) -> %d",
			        want_3d ? "3D" : "2D", dp_reused ? "reused" : "new", (int)ok);
		}
	}
	if (mc->session_render.display_processor != NULL && mc->session_render.dp_transparent) {
		xrt_display_processor_vk_set_transparent_background(
		    (struct xrt_display_processor_vk *)mc->session_render.display_processor,
		    true,  // enabled
		    true); // client_presents
		U_LOG_W("#568: requested transparent-background alpha-gate on the Android DP"
		        " (xsi flag=%d, overlay/sysprop otherwise)",
		        mc->xsi.transparent_background_enabled ? 1 : 0);
	}
#endif

	// Create HUD overlay for runtime-owned windows
	mc->session_render.hud = NULL;
	mc->session_render.hud_image = VK_NULL_HANDLE;
	mc->session_render.hud_memory = VK_NULL_HANDLE;
	mc->session_render.hud_staging_buffer = VK_NULL_HANDLE;
	mc->session_render.hud_staging_memory = VK_NULL_HANDLE;
	mc->session_render.hud_staging_mapped = NULL;
	mc->session_render.hud_gpu_initialized = false;
	mc->session_render.hud_last_frame_time_ns = 0;
	mc->session_render.hud_smoothed_frame_time_ms = 16.67f;
	// Create HUD for all per-session windows (both self-owned and app-provided).
	// The D3D11 compositor already renders HUD for all sessions; match that behavior
	// for the Vulkan per-session path so ext apps see HUD in both compositors.
	{
		uint32_t disp_w = mc->msc->base.info.display_pixel_width;
		if (disp_w == 0) {
			disp_w = mc->msc->base.info.views[0].recommended.width_pixels;
		}
		u_hud_create(&mc->session_render.hud, disp_w);
	}

	U_LOG_W("Setting session_render.initialized = true...");
	mc->session_render.initialized = true;
	U_LOG_W("Per-session render resources initialized for HWND %p", mc->session_render.external_window_handle);

	return true;
}

#if defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
/*!
 * ADR-053 P5 step C (roadmap §5.2): every eye query comp_multi answers
 * publishes the answering DP's eyes into the conversion core, keyed by that DP
 * -- the D3D11 service's per-DP eyes sink. A lifted weave rect names its weave
 * engine's DP, so its stream reads exactly these.
 */
static bool
eyes_published(const void *dp, bool ok, const struct xrt_eye_positions *eyes)
{
	if (ok) {
		comp_multi_conv_eyes_publish((uint64_t)(uintptr_t)dp, eyes);
	}
	return ok;
}
#define EYES_PUBLISHED(dp, call) eyes_published((dp), (call), out_eye_pos)
#else
#define EYES_PUBLISHED(dp, call) (call)
#endif

bool
multi_compositor_get_predicted_eye_positions(struct multi_compositor *mc, struct xrt_eye_positions *out_eye_pos)
{
	if (mc == NULL || out_eye_pos == NULL) {
		return false;
	}

	if (mc->session_render.initialized && mc->session_render.display_processor != NULL) {
		return EYES_PUBLISHED(mc->session_render.display_processor,
		                      xrt_display_processor_get_predicted_eye_positions(
		                          mc->session_render.display_processor, out_eye_pos));
	}

#ifdef COMP_MULTI_HAVE_WEAVE
	// #1116 sibling (macOS / Android / desktop Linux #1699): a weave-only
	// present-owner session has no session_render
	// and therefore no per-session DP — but its weave engine holds the DP that
	// is already steering the head-tracked weave. Without this, the view-pose
	// path falls back to the nominal viewer and rig locates lose parallax while
	// the weave itself visibly tracks the head. Same lock-free read trade as
	// the weave-geometry metrics branch above.
	if (MULTI_WEAVE(mc)->dp != NULL) {
		return EYES_PUBLISHED(MULTI_WEAVE(mc)->dp, xrt_display_processor_get_predicted_eye_positions(
		                                               MULTI_WEAVE(mc)->dp, out_eye_pos));
	}
#if defined(XRT_OS_MACOS) && defined(COMP_MULTI_WEAVE_HAVE_METAL)
	// The macOS weave's Metal backend keeps its DP apart: `weave.dp` only ever
	// holds a Vulkan-vtable DP. Read through the backend so the vendor call
	// runs inside an autorelease pool (this is an IPC pthread with none).
	if (mc->weave.dp_metal != NULL) {
		return EYES_PUBLISHED(mc->weave.dp_metal,
		                      comp_multi_weave_macos_metal_predicted_eyes(mc->weave.dp_metal, out_eye_pos));
	}
#endif
#endif

#ifdef COMP_MULTI_SHARED_SURFACE
	// A shared-surface client (#59 / #710) has no per-session DP: the ONE shared
	// DP weaves it, so its eyes are the ones steering this client's weave.
	// Without this a tracked panel's locates fell back to the nominal viewer.
	// shared_dp lives until the system compositor is destroyed (lock-free read,
	// as above).
	if (mc->msc != NULL && multi_shared_surface_active(mc->msc) && mc->msc->shared_dp != NULL) {
		return EYES_PUBLISHED(mc->msc->shared_dp, xrt_display_processor_get_predicted_eye_positions(
		                                              mc->msc->shared_dp, out_eye_pos));
	}
#endif

	out_eye_pos->valid = false;
	return false;
}

bool
multi_compositor_get_eye_positions_at(struct multi_compositor *mc,
                                      int64_t target_ns,
                                      struct xrt_eye_positions *out_eye_pos)
{
	if (mc == NULL || out_eye_pos == NULL) {
		return false;
	}
	if (target_ns <= 0) {
		// 0 = "latest" (the pre-N6 IPC wire meaning).
		return multi_compositor_get_predicted_eye_positions(mc, out_eye_pos);
	}

	// N6 Part 1 (#2144): the same source order as the "latest" query above,
	// asking each Vulkan-vtable DP's target-time slot (on the VK variant —
	// every DP a Vulkan factory hands out is one) when it has it. A DP
	// without the slot keeps the unchanged "latest" answer; the multi
	// compositor keeps no ring of its own (the per-frame weave queries live
	// in the weave engines — Part 1b).
	struct xrt_display_processor *dp = NULL;
	if (mc->session_render.initialized && mc->session_render.display_processor != NULL) {
		dp = mc->session_render.display_processor;
	}
#ifdef COMP_MULTI_HAVE_WEAVE
	if (dp == NULL && MULTI_WEAVE(mc)->dp != NULL) {
		dp = MULTI_WEAVE(mc)->dp;
	}
#endif
#ifdef COMP_MULTI_SHARED_SURFACE
	if (dp == NULL && mc->msc != NULL && multi_shared_surface_active(mc->msc) && mc->msc->shared_dp != NULL) {
		dp = mc->msc->shared_dp;
	}
#endif
	struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)dp;
	if (xrt_display_processor_vk_has_eye_positions_at(vdp) &&
	    xrt_display_processor_vk_get_eye_positions_at(vdp, target_ns, out_eye_pos) && out_eye_pos->valid) {
		return true;
	}
	// No slot (or it failed; there is no ring here): the DP's own "latest"
	// answer, unchanged — exactly the pre-N6 behaviour.
	return multi_compositor_get_predicted_eye_positions(mc, out_eye_pos);
}

#ifdef XRT_OS_WINDOWS
/*!
 * Compute window metrics from Win32 APIs and system compositor info.
 * This is the vendor-neutral fallback when no SR weaver is available.
 * Vendor-neutral: uses MonitorFromWindow
 * and xrt_system_compositor_info instead of cached SR data.
 */
static bool
compute_window_metrics_generic(void *window_handle,
                               const struct xrt_system_compositor_info *info,
                               struct xrt_window_metrics *out_metrics)
{
	HWND hwnd = (HWND)window_handle;
	if (hwnd == NULL || info == NULL || out_metrics == NULL) {
		return false;
	}

	memset(out_metrics, 0, sizeof(*out_metrics));

	float disp_w_m = info->display_width_m;
	float disp_h_m = info->display_height_m;
	if (disp_w_m <= 0.0f || disp_h_m <= 0.0f) {
		return false;
	}

	// Get display pixel dimensions and screen position from the monitor
	HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfo(hmon, &mi)) {
		return false;
	}

	uint32_t disp_px_w = (uint32_t)(mi.rcMonitor.right - mi.rcMonitor.left);
	uint32_t disp_px_h = (uint32_t)(mi.rcMonitor.bottom - mi.rcMonitor.top);
	int32_t disp_left = (int32_t)mi.rcMonitor.left;
	int32_t disp_top = (int32_t)mi.rcMonitor.top;

	if (disp_px_w == 0 || disp_px_h == 0) {
		return false;
	}

	// Override with xsysc->info values if they were populated (e.g. by SR SDK)
	if (info->display_pixel_width > 0 && info->display_pixel_height > 0) {
		disp_px_w = info->display_pixel_width;
		disp_px_h = info->display_pixel_height;
	}
	if (info->display_screen_left != 0 || info->display_screen_top != 0) {
		disp_left = info->display_screen_left;
		disp_top = info->display_screen_top;
	}

	// Get window client rect
	RECT rect;
	if (!GetClientRect(hwnd, &rect)) {
		return false;
	}
	uint32_t win_px_w = (uint32_t)(rect.right - rect.left);
	uint32_t win_px_h = (uint32_t)(rect.bottom - rect.top);
	if (win_px_w == 0 || win_px_h == 0) {
		return false;
	}

	// Get window screen position
	POINT client_origin = {0, 0};
	ClientToScreen(hwnd, &client_origin);

	// Compute pixel size (meters per pixel)
	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

	// Window physical size
	float win_w_m = (float)win_px_w * pixel_size_x;
	float win_h_m = (float)win_px_h * pixel_size_y;

	// Window center in pixels (relative to display origin in screen coords)
	float win_center_px_x = (float)(client_origin.x - disp_left) + (float)win_px_w / 2.0f;
	float win_center_px_y = (float)(client_origin.y - disp_top) + (float)win_px_h / 2.0f;

	// Display center in pixels
	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;

	// Window center offset in meters
	// X: +right (screen coords and eye coords both +right)
	// Y: negated because screen coords Y-down, eye coords Y-up
	float offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	float offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	// Fill output
	out_metrics->display_width_m = disp_w_m;
	out_metrics->display_height_m = disp_h_m;
	out_metrics->display_pixel_width = disp_px_w;
	out_metrics->display_pixel_height = disp_px_h;
	out_metrics->display_screen_left = disp_left;
	out_metrics->display_screen_top = disp_top;

	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;
	out_metrics->window_screen_left = (int32_t)client_origin.x;
	out_metrics->window_screen_top = (int32_t)client_origin.y;

	out_metrics->window_width_m = win_w_m;
	out_metrics->window_height_m = win_h_m;
	out_metrics->window_center_offset_x_m = offset_x_m;
	out_metrics->window_center_offset_y_m = offset_y_m;

	out_metrics->valid = true;
	return true;
}
#endif // XRT_OS_WINDOWS

bool
multi_compositor_get_window_metrics(struct multi_compositor *mc, struct xrt_window_metrics *out_metrics)
{
	if (mc == NULL || out_metrics == NULL) {
		return false;
	}

	// Per-session rendering paths (ext apps with their own window)
	if (mc->session_render.initialized) {
		// Prefer display processor path (vendor-specific, e.g. SR SDK precise display position)
		if (mc->session_render.display_processor != NULL) {
			if (xrt_display_processor_get_window_metrics(
			        mc->session_render.display_processor, out_metrics)) {
				return true;
			}
		}

#ifdef XRT_OS_WINDOWS
		// Generic fallback: compute from HWND + system compositor info
		if (mc->session_render.external_window_handle != NULL) {
			const struct xrt_system_compositor_info *info = &mc->msc->base.info;
			return compute_window_metrics_generic(
			    mc->session_render.external_window_handle, info, out_metrics);
		}
#endif

#ifdef XRT_OS_ANDROID
		// Out-of-process Android (#510): report the live present-target extent
		// in pixels so the client's oxr can swap the display meters to match the
		// held orientation (#499 Kooima aspect — landscape atlas on a portrait
		// panel). Pixels only; oxr derives meters from the display dims + the
		// orientation swap. Runs after the DP path so a vendor DP (Leia) can
		// still provide precise metrics; sim_display's DP returns none.
		if (mc->session_render.use_android_surface && mc->session_render.target != NULL) {
			struct comp_target *ct = mc->session_render.target;
			if (ct->width > 0 && ct->height > 0) {
				out_metrics->window_pixel_width = ct->width;
				out_metrics->window_pixel_height = ct->height;
				out_metrics->display_pixel_width = ct->width;
				out_metrics->display_pixel_height = ct->height;
				out_metrics->window_screen_left = 0;
				out_metrics->window_screen_top = 0;
				out_metrics->display_screen_left = 0;
				out_metrics->display_screen_top = 0;
				out_metrics->window_orientation = (struct xrt_quat){0, 0, 0, 1};
				out_metrics->valid = true;
				return true;
			}
		}
#endif
	}

#ifdef COMP_MULTI_HAVE_WEAVE
	// XR_DXR_weave present-owner sessions (#1116; desktop Linux #1699).
	//
	// A weave-only session (`xrWeaveSubmitDXR` caller: its own window, its own
	// present, no runtime swapchain) never brings up `session_render`, so every
	// branch above is unreachable for it and the session used to fall out here
	// with no metrics at all. Downstream that reads as "this session owns the
	// whole panel": `ipc_try_get_oop_view_poses` takes have_wm=false, the
	// XR_DXR_display_zones gate drops the chained zone rect, and the Kooima
	// frustum is built display-scoped over the NATURAL-orientation panel — wrong
	// aspect AND wrong centre for a rotated or sub-panel window.
	//
	// The geometry authority for exactly these sessions already exists: the rect
	// `xrWeaveBindWindow2DXR` / `xrWeaveSetWindowGeometryDXR` publishes, which
	// ADR-033 makes the placement owner's own report (the present-owner places
	// its pixels, so it reports where they land). It was previously consumed only
	// for the DP's per-window phase slot; the very same rect is what window
	// metrics need. Geometry only — no phase is derived here, and none crosses
	// the boundary.
	//
	// GUARD ORDER: this is deliberately the LAST resort. A vendor DP's precise
	// report, the Win32 client rect and the Android present-target extent are all
	// richer sources (live, and orientation-authoritative), so any session that
	// has one keeps it; weave geometry only fills the hole they cannot.
	//
	// Read without the weave mutex on purpose — the same trade
	// multi_compositor_get_window_screen_rect() and the DP phase feed already
	// make. A torn read during a drag costs one frame of a stale rect, which the
	// next locate corrects; taking the submit lock on the per-frame locate path
	// would not.
	if (MULTI_WEAVE(mc)->have_geometry && MULTI_WEAVE(mc)->win_w > 0 && MULTI_WEAVE(mc)->win_h > 0 &&
	    mc->msc != NULL) {
		const struct xrt_system_compositor_info *info = &mc->msc->base.info;
		const int32_t win_x = MULTI_WEAVE(mc)->win_x;
		const int32_t win_y = MULTI_WEAVE(mc)->win_y;
		const uint32_t win_w = MULTI_WEAVE(mc)->win_w;
		const uint32_t win_h = MULTI_WEAVE(mc)->win_h;

		U_ZERO(out_metrics);

		out_metrics->window_pixel_width = win_w;
		out_metrics->window_pixel_height = win_h;
		out_metrics->window_screen_left = win_x;
		out_metrics->window_screen_top = win_y;
		out_metrics->window_orientation = (struct xrt_quat){0.0f, 0.0f, 0.0f, 1.0f};

		// The caller's rect is in the CURRENTLY HELD orientation; the runtime's
		// display info is the natural-orientation panel (this class of device is
		// natively portrait and is often run landscape). A window is always a
		// sub-rect of its panel, so a rect that overflows the natural ordering
		// proves the panel is held rotated — transpose the baseline to match,
		// exactly as the display-zones rebase in ipc_server_handler.c does.
		uint32_t panel_w = info->display_pixel_width;
		uint32_t panel_h = info->display_pixel_height;
		float panel_w_m = info->display_width_m;
		float panel_h_m = info->display_height_m;
#ifdef XRT_OS_LINUX_DESKTOP
		// Desktop Linux (#1699): the published rect is desktop-ABSOLUTE (the
		// panel is one monitor of a multi-monitor desktop), and a desktop
		// panel is not held rotated, so there is no transpose to infer — a
		// window larger than the panel is just a window spilling off it. The
		// panel's own screen origin re-bases the centre offset below.
		const int32_t disp_left = info->display_screen_left;
		const int32_t disp_top = info->display_screen_top;
		const bool may_transpose = false;
#else
		const int32_t disp_left = 0;
		const int32_t disp_top = 0;
		const bool may_transpose = true;
#endif
#ifdef XRT_OS_ANDROID
		// Half of a split screen fits both orientations: use the held one the
		// weave engine asked the platform for (#3190).
		const bool turned = u_weave_panel_is_turned(panel_w, panel_h, mc->weave.panel_live_w,
		                                            mc->weave.panel_live_h, win_x, win_y, win_w, win_h);
#else
		const bool turned = win_w > panel_w || win_h > panel_h;
#endif
		if (may_transpose && panel_w > 0 && panel_h > 0 && turned) {
			uint32_t t_px = panel_w;
			panel_w = panel_h;
			panel_h = t_px;
			float t_m = panel_w_m;
			panel_w_m = panel_h_m;
			panel_h_m = t_m;
		}
		out_metrics->display_pixel_width = panel_w;
		out_metrics->display_pixel_height = panel_h;
		out_metrics->display_width_m = panel_w_m;
		out_metrics->display_height_m = panel_h_m;
		out_metrics->display_screen_left = disp_left;
		out_metrics->display_screen_top = disp_top;

		// Square-pixel pitch from the NATIVE dims — orientation-invariant, so it
		// stays valid against the (possibly transposed) baseline above. Unknown
		// physical size leaves the metres zeroed and reports pixels only, which is
		// what the Android present-target branch above already does.
		float pitch = 0.0f;
		if (info->display_pixel_width > 0 && info->display_width_m > 0.0f) {
			pitch = info->display_width_m / (float)info->display_pixel_width;
		}
		if (pitch > 0.0f && panel_w > 0 && panel_h > 0) {
			out_metrics->window_width_m = (float)win_w * pitch;
			out_metrics->window_height_m = (float)win_h * pitch;
			const float win_center_x = (float)(win_x - disp_left) + (float)win_w * 0.5f;
			const float win_center_y = (float)(win_y - disp_top) + (float)win_h * 0.5f;
			// +x right in both frames; y negated because screen pixels are
			// y-down and eye coordinates are y-up.
			out_metrics->window_center_offset_x_m = (win_center_x - (float)panel_w * 0.5f) * pitch;
			out_metrics->window_center_offset_y_m = -((win_center_y - (float)panel_h * 0.5f) * pitch);
		}

		out_metrics->valid = true;

		// Lifecycle only: one line the first time a weave session sources its
		// metrics this way. The rect itself is re-published every frame, and
		// comp_multi_weave_*::set_window_geometry already logs the changes.
		if (!MULTI_WEAVE(mc)->metrics_logged) {
			MULTI_WEAVE(mc)->metrics_logged = true;
			U_LOG_W(
			    "weave(#1116): window metrics from bound geometry %d,%d %ux%u "
			    "(panel %ux%u, %.4fx%.4fm)",
			    win_x, win_y, win_w, win_h, panel_w, panel_h, (double)panel_w_m, (double)panel_h_m);
		}
		return true;
	}
#endif

	// No main compositor available — metrics only from per-session paths above.
	return false;
}

bool
multi_compositor_get_window_screen_rect(struct multi_compositor *mc,
                                        int32_t *out_x,
                                        int32_t *out_y,
                                        uint32_t *out_w,
                                        uint32_t *out_h,
                                        uint32_t *out_disp_w,
                                        uint32_t *out_disp_h)
{
#ifdef XRT_OS_ANDROID
	if (mc == NULL || !mc->session_render.initialized) {
		return false;
	}
	// Filled by update_window_screen_rect() on the per-session render thread from
	// the client's Choreographer samples (#1033). Generation 0 = the client has
	// never reported, and a zero panel extent means an older client that predates
	// the #1034 field — both keep the caller display-scoped.
	if (mc->session_render.window_rect_generation == 0 || mc->session_render.window_screen_w == 0 ||
	    mc->session_render.window_screen_h == 0 || mc->session_render.window_screen_disp_w == 0 ||
	    mc->session_render.window_screen_disp_h == 0) {
		return false;
	}
	// Plain int reads against the render thread's plain int writes: a torn read
	// costs at most one frame of a stale/mixed rect during a drag, which the next
	// locate corrects. Deliberately no lock on the per-frame locate path — the
	// same trade the DP feed already makes.
	if (out_x != NULL) {
		*out_x = mc->session_render.window_screen_x;
	}
	if (out_y != NULL) {
		*out_y = mc->session_render.window_screen_y;
	}
	if (out_w != NULL) {
		*out_w = mc->session_render.window_screen_w;
	}
	if (out_h != NULL) {
		*out_h = mc->session_render.window_screen_h;
	}
	if (out_disp_w != NULL) {
		*out_disp_w = mc->session_render.window_screen_disp_w;
	}
	if (out_disp_h != NULL) {
		*out_disp_h = mc->session_render.window_screen_disp_h;
	}
	return true;
#else
	(void)mc;
	(void)out_x;
	(void)out_y;
	(void)out_w;
	(void)out_h;
	(void)out_disp_w;
	(void)out_disp_h;
	return false;
#endif
}

bool
multi_compositor_request_display_mode(struct multi_compositor *mc, bool enable_3d)
{
#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_LINUX_DESKTOP)
	// Desktop-Linux XR_DXR_weave present-owner (browser#55 on Linux): it has no
	// window, so session_render is never initialised and the gate below dropped
	// every hardware request on the floor — the panel's lens stayed on over a
	// 2D tab while the browser believed the request had landed. Its DP is the
	// weave engine's own instance (mc->weave.dp), so the request goes there.
	//
	// #710: with the shared spatial surface, a composited (non-weave) client
	// also has no session_render; only a client that has bound a weave window
	// is a weave client. Any other request is recorded below as the wish the
	// shared surface converges on (the weave engine reads the same wish at its
	// bring-up, so a pre-bind request from a present-owner is not lost).
	// A client that weaves window objects (XR_DXR_weave v27) is a weave client
	// too; the engine ignores its request (its windows' 3D areas are its say).
	if (mc != NULL && !mc->session_render.initialized && (mc->weave.window_bound || mc->weave_windows != NULL)) {
		return comp_multi_weave_linux_request_display_mode(mc, enable_3d);
	}
#endif
#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_MACOS)
	// The macOS twin (#759): a weave-only present-owner (a browser) has no
	// session_render either, so a 2D page could never switch the lens off.
	// Its DP is the weave engine's (vk or Metal backend). Only a client that
	// has touched the weave service (bind_window comes first) is routed here,
	// so a shared-surface app keeps its old behaviour.
	if (mc != NULL && !mc->session_render.initialized && mc->weave.mutex_initialized) {
		return comp_multi_weave_macos_request_display_mode(mc, enable_3d);
	}
#endif
#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_ANDROID)
	// The Android twin: the DisplayXR Browser's weaving session lives in its GPU
	// process and is a weave-only present-owner, so it has no session_render
	// either and the gate below dropped every hardware request — a page's
	// requestRenderingMode / setStereoEnabled(false) never turned the lens off
	// and no event came back (browser-pvt#334). Its DP is the weave engine's
	// (mc->weave.dp). Only a client that has touched the weave service (bind
	// comes first) is routed here, so an app-class session keeps its old path.
	if (mc != NULL && !mc->session_render.initialized && mc->weave.mutex_initialized) {
		return comp_multi_weave_android_request_display_mode(mc, enable_3d);
	}
#endif
#ifdef COMP_MULTI_SHARED_SURFACE
	// D-5 (#967): a shared-surface client has no per-session DP; its wish is
	// applied to the ONE shared display processor by the render thread
	// (shared_converge_display_mode_locked), which also emits the hardware
	// state event once the DP accepted it.
	if (mc != NULL && multi_shared_surface_active(mc->msc) && !mc->session_render.initialized) {
		mc->hardware_display_3d = enable_3d;
		return true;
	}
#endif
	if (mc == NULL) {
		return false;
	}
	if (!mc->session_render.initialized) {
		// The render path is down (between xrEndSession and the render
		// worker's rebuild after xrBeginSession): record the wish so the
		// rebuild applies it (comp_multi_mode_wish.h). Dropping it left the
		// 2D that xrEndSession asked for in place for good.
		if (comp_multi_mode_wish_record_while_down(debug_get_bool_option_multi_mode_wish_keep())) {
			if (mc->hardware_display_3d != enable_3d) {
				U_LOG_W("HW3D_DBG multi request enable_3d=%d recorded while the render path is down",
				        (int)enable_3d);
			}
			mc->hardware_display_3d = enable_3d;
		}
		return false;
	}

	// #533: this is the authoritative HARDWARE 2D/3D signal (the weave-state),
	// DECOUPLED from the per-frame content (the app's submitted tile count). Record
	// it so the per-session render drives the DP's mode_3d from the request, not from
	// how many tiles the app happened to submit this frame. (Out-of-process the
	// device-mode sync can't see this — OUTPUT_MODE doesn't cross IPC — so this flag
	// IS the source of truth there.)
	mc->hardware_display_3d = enable_3d;
	U_LOG_W("HW3D_DBG multi request enable_3d=%d dp=%p", (int)enable_3d, (void *)mc->session_render.display_processor);

	// Prefer display processor path (vendor-specific, e.g. SR SwitchableLensHint)
	if (mc->session_render.display_processor != NULL) {
		if (xrt_display_processor_request_display_mode(
		        mc->session_render.display_processor, enable_3d)) {
			return true;
		}
	}

	// Generic device output mode save/restore for 2D/3D transitions
	// NOTE: May be replaced by XR_EXT_display_render_mode / xrSetDisplayRenderModeEXT()
	struct xrt_device *head = mc->xsysd ? mc->xsysd->static_roles.head : NULL;
	if (head != NULL && head->set_property != NULL) {
		// ADR-065: two run-time modes, so 2D is mode 0 and 3D is mode 1. (This
		// used to park the device in OUTPUT_MODE 2 for "2D" — a stale index
		// that, on the old multi-mode sim_display table, was a 3D layout.)
		if (!enable_3d) {
			int32_t current_mode = 0;
			xrt_device_get_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, &current_mode);
			mc->session_render.saved_output_mode = current_mode;
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)U_RENDERING_MODE_2D);
		} else {
			int saved = mc->session_render.saved_output_mode;
			int32_t restore_mode = (saved > 0) ? saved : (int32_t)U_RENDERING_MODE_3D;
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, restore_mode);
			mc->session_render.saved_output_mode = -1;
		}
		return true;
	}

	return false;
}

void
multi_compositor_set_rendering_mode(struct multi_compositor *mc,
                                    uint32_t mode_index,
                                    uint32_t tile_columns,
                                    uint32_t tile_rows)
{
	if (mc == NULL) {
		return;
	}

	// #553: the authoritative CONTENT rendering mode (the atlas recipe,
	// ADR-028) — pure state, deliberately no DP side effects (hardware keeps
	// its own channel via multi_compositor_request_display_mode). Not gated on
	// session_render.initialized: the session-begin push may arrive before the
	// per-session render path spins up, and the value must not be lost.
	mc->active_mode_index = mode_index;
	mc->mode_tile_columns = tile_columns > 0 ? tile_columns : 1;
	mc->mode_tile_rows = tile_rows > 0 ? tile_rows : 1;
	mc->active_mode_valid = true;
}

void
multi_compositor_client_request_rendering_mode(
    struct multi_compositor *mc, uint32_t mode_index, uint32_t tile_columns, uint32_t tile_rows, bool hardware_3d)
{
	if (mc == NULL) {
		return;
	}

	// The first request of a client is the seed xrBeginSession sends: there is
	// no earlier mode to report a change from, and the client sent its own
	// hardware request with it.
	const bool had_mode = mc->active_mode_valid;
	const uint32_t prev_index = mc->active_mode_index;

	multi_compositor_set_rendering_mode(mc, mode_index, tile_columns, tile_rows);

	if (!had_mode || prev_index == mode_index || !debug_get_bool_option_multi_mode_request_event()) {
		return;
	}

	// The hardware follows the mode, as on the Windows service: the client
	// takes its hardware state from the mode named in the event, so the two
	// must not be left to disagree. The request is the client's standing wish
	// either way (it is recorded even while the render path is down).
	(void)multi_compositor_request_display_mode(mc, hardware_3d);

	union xrt_session_event xse = XRT_STRUCT_INIT;
	xse.rendering_mode_change.type = XRT_SESSION_EVENT_RENDERING_MODE_CHANGE;
	xse.rendering_mode_change.previous_mode_index = prev_index;
	xse.rendering_mode_change.current_mode_index = mode_index;
	const xrt_result_t xret = multi_compositor_push_event(mc, &xse);

	// A person's 2D/3D switch: one line per change.
	U_LOG_W("client rendering mode %u -> %u (hardware %s): mode-changed event %s", prev_index, mode_index,
	        hardware_3d ? "3D" : "2D", xret == XRT_SUCCESS ? "sent" : "NOT sent (push failed)");
}

//! @copydoc xrt_compositor::request_display_mode
//! Vtable dispatch target (#575): the IPC server handler now calls through the
//! xrt_compositor vtable instead of an XRT_OS_ANDROID-only direct call, so the
//! Windows D3D11 service can implement the same contract. Delegates to the
//! existing hardware-channel helper.
static xrt_result_t
multi_compositor_vtable_request_display_mode(struct xrt_compositor *xc, bool enable_3d)
{
	struct multi_compositor *mc = multi_compositor(xc);
	multi_compositor_request_display_mode(mc, enable_3d);
	return XRT_SUCCESS;
}

//! @copydoc xrt_compositor::request_rendering_mode
static xrt_result_t
multi_compositor_vtable_request_rendering_mode(struct xrt_compositor *xc,
                                               uint32_t mode_index,
                                               uint32_t tile_columns,
                                               uint32_t tile_rows)
{
	struct multi_compositor *mc = multi_compositor(xc);
	multi_compositor_set_rendering_mode(mc, mode_index, tile_columns, tile_rows);
	return XRT_SUCCESS;
}

void
multi_compositor_set_eye_tracking_mode(struct multi_compositor *mc, uint32_t mode)
{
#if defined(COMP_MULTI_HAVE_WEAVE) && defined(XRT_OS_ANDROID)
	// A weave-only client (XR_DXR_weave present-owner) has no session_render, so
	// the gate below dropped its MANAGED/MANUAL request. Its DP is the weave
	// engine's own instance: hold the mode and apply it there, now if the engine
	// is up, otherwise at bring-up (comp_multi_weave_android.c).
	if (mc != NULL && !mc->session_render.initialized) {
		comp_multi_weave_android_set_eye_tracking_mode(mc, mode);
		return;
	}
#endif
	if (mc == NULL || !mc->session_render.initialized) {
		return;
	}

	// Policy counterpart to multi_compositor_request_display_mode: tell the
	// out-of-process DP whether the vendor (MANAGED) or the app (MANUAL) owns
	// the tracking-loss lifecycle. No-op for DPs that don't react to the slot.
	if (mc->session_render.display_processor != NULL) {
		xrt_display_processor_set_eye_tracking_mode(mc->session_render.display_processor, mode);
	}
}

xrt_result_t
multi_compositor_create(struct multi_system_compositor *msc,
                        const struct xrt_session_info *xsi,
                        struct xrt_session_event_sink *xses,
                        struct xrt_compositor_native **out_xcn)
{
	COMP_TRACE_MARKER();

	// #342 / ADR-020: re-derive dp_factory_* from the plug-in loader before
	// this client's session_render reads them. Picks up a vendor plug-in
	// registered after the service started (mid-install case) without
	// requiring a service restart. NULL on builds without the loader hook.
	if (msc->base.info.refresh_display_processors != NULL) {
		msc->base.info.refresh_display_processors(&msc->base.info);
	}

	struct multi_compositor *mc = U_TYPED_CALLOC(struct multi_compositor);

	mc->base.base.get_swapchain_create_properties = multi_compositor_get_swapchain_create_properties;
	mc->base.base.create_swapchain = multi_compositor_create_swapchain;
	mc->base.base.import_swapchain = multi_compositor_import_swapchain;
	mc->base.base.import_fence = multi_compositor_import_fence;
	mc->base.base.create_semaphore = multi_compositor_create_semaphore;
	mc->base.base.begin_session = multi_compositor_begin_session;
	mc->base.base.end_session = multi_compositor_end_session;
	mc->base.base.predict_frame = multi_compositor_predict_frame;
	mc->base.base.mark_frame = multi_compositor_mark_frame;
	mc->base.base.wait_frame = multi_compositor_wait_frame;
	mc->base.base.begin_frame = multi_compositor_begin_frame;
	mc->base.base.discard_frame = multi_compositor_discard_frame;
	mc->base.base.layer_begin = multi_compositor_layer_begin;
	mc->base.base.layer_projection = multi_compositor_layer_projection;
	mc->base.base.layer_projection_depth = multi_compositor_layer_projection_depth;
	mc->base.base.layer_quad = multi_compositor_layer_quad;
	mc->base.base.layer_cube = multi_compositor_layer_cube;
	mc->base.base.layer_cylinder = multi_compositor_layer_cylinder;
	mc->base.base.layer_equirect1 = multi_compositor_layer_equirect1;
	mc->base.base.layer_equirect2 = multi_compositor_layer_equirect2;
	mc->base.base.layer_passthrough = multi_compositor_layer_passthrough;
	mc->base.base.layer_window_space = multi_compositor_layer_window_space;
	mc->base.base.layer_local_2d = multi_compositor_layer_local_2d;
	mc->base.base.layer_zone_3d = multi_compositor_layer_zone_3d;
	mc->base.base.layer_commit = multi_compositor_layer_commit;
	mc->base.base.layer_commit_with_semaphore = multi_compositor_layer_commit_with_semaphore;
	mc->base.base.destroy = multi_compositor_destroy;
	mc->base.base.set_thread_hint = multi_compositor_set_thread_hint;
	mc->base.base.get_display_refresh_rate = multi_compositor_get_display_refresh_rate;
	mc->base.base.request_display_refresh_rate = multi_compositor_request_display_refresh_rate;
	mc->base.base.request_display_mode = multi_compositor_vtable_request_display_mode;
	mc->base.base.request_rendering_mode = multi_compositor_vtable_request_rendering_mode;
	mc->msc = msc;
	mc->xses = xses;
	mc->xsi = *xsi;
	mc->hardware_display_3d = true;
	mc->session_render.saved_output_mode = -1;

	os_mutex_init(&mc->slot_lock);
	os_thread_helper_init(&mc->wait_thread.oth);

	// Passthrough our formats from the native compositor to the client.
	mc->base.base.info = msc->xcn->base.info;

	// Used in wait frame.
	os_precise_sleeper_init(&mc->frame_sleeper);

	// Used in scheduled waiting function.
	os_precise_sleeper_init(&mc->scheduled_sleeper);

	// This is safe to do without a lock since we are not on the list yet.
	u_paf_create(msc->upaf, &mc->upa);

	os_mutex_lock(&msc->list_and_timing_lock);

	// Take a client slot. Exhaustion used to be silent ("just ignore it"):
	// the compositor was still built and returned, but never entered
	// clients[], so the session rendered nothing, forever, with no log.
	// Fail the create instead (#1004) so the app sees an error.
	bool registered = false;
	for (size_t i = 0; i < MULTI_MAX_CLIENTS; i++) {
		if (mc->msc->clients[i] != NULL) {
			continue;
		}
		mc->msc->clients[i] = mc;
		registered = true;
		break;
	}

	if (!registered) {
		os_mutex_unlock(&msc->list_and_timing_lock);

		const char *name = mc->xsi.application_name[0] != '\0' ? mc->xsi.application_name : "(unnamed)";
		U_LOG_E("comp_multi: all %d client slots (MULTI_MAX_CLIENTS) in use, refusing session for '%s'",
		        MULTI_MAX_CLIENTS, name);

		// Release what this function allocated, in reverse order — the
		// destroy tail only: the wait thread has not been started, no
		// swapchain slots were ever filled, and we never made it onto
		// msc->clients[], so none of the list/session teardown in
		// multi_compositor_destroy() applies.
		os_thread_helper_destroy(&mc->wait_thread.oth);
		u_pa_destroy(&mc->upa); // Does null checking.
		os_precise_sleeper_deinit(&mc->frame_sleeper);
		os_precise_sleeper_deinit(&mc->scheduled_sleeper);
		os_mutex_destroy(&mc->slot_lock);
		free(mc);

		// This is a capacity limit, not an out-of-memory condition, and
		// not XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED (that means "more
		// than one session is unsupported here"). XRT_ERROR_CLIENT_LIMIT_REACHED
		// is the runtime's existing "client cap exhausted" result (#960,
		// also used by the IPC server's per-class quota) and the state
		// tracker already maps it to XR_ERROR_LIMIT_REACHED.
		return XRT_ERROR_CLIENT_LIMIT_REACHED;
	}

	if (mc->xsi.is_bridge_relay) {
		extern bool g_bridge_relay_active;
		g_bridge_relay_active = true;
		U_LOG_W("Bridge relay session connected — legacy sessions use mode-native tile layout");
#ifdef XRT_BUILD_DRIVER_QWERTY
		extern void qwerty_set_bridge_relay_active(bool);
		qwerty_set_bridge_relay_active(true);
#endif
	}

	u_pa_info(                                         //
	    mc->upa,                                       //
	    msc->last_timings.predicted_display_time_ns,   //
	    msc->last_timings.predicted_display_period_ns, //
	    msc->last_timings.diff_ns);                    //

	os_mutex_unlock(&msc->list_and_timing_lock);

	// Last start the wait thread.
	os_thread_helper_start(&mc->wait_thread.oth, run_func, mc);

	os_thread_helper_lock(&mc->wait_thread.oth);

	// Wait for the wait thread to fully start.
	while (!mc->wait_thread.alive) {
		os_thread_helper_wait_locked(&mc->wait_thread.oth);
	}

	os_thread_helper_unlock(&mc->wait_thread.oth);

#ifdef XRT_OS_ANDROID
	mc->current_refresh_rate_hz =
	    android_custom_surface_get_display_refresh_rate(android_globals_get_vm(), android_globals_get_context());
#endif

	*out_xcn = &mc->base;

	return XRT_SUCCESS;
}
