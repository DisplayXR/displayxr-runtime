// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan presentation target (Win32 surface + VkSwapchainKHR).
 * @author David Fattal
 * @ingroup comp_vk_native
 */

#include "comp_vk_native_target.h"
#include "comp_vk_native_compositor.h"
#include "comp_vk_native_swapchain.h"
#include "comp_vk_native_lost_latch.h"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_vulkan_includes.h"
#include "vk/vk_helpers.h"

#include "util/u_logging.h"
#include "util/u_debug.h"
#include "util/u_setting.h"
#include "util/u_misc.h"
#include "util/u_git_tag.h"
#include "util/comp_late_weave_lookahead.h"

#include "os/os_threading.h"

#ifdef XRT_OS_WINDOWS
// #912 — the #850 saturation governor now also runs the VK bridge pacing
// (present_wait-less drivers, i.e. every Intel iGPU). on_stats never fires
// here (bridge frame statistics are DISJOINT); period_ns is seeded via
// set_display_period and everything else (on_mark saturation EMA, depth
// transitions, occlusion reset) is clock-source-agnostic. File scope for the
// same memset reason as the weave-latency log.
#include "util/comp_weave_latency_win.h"
static late_weave_governor g_lw_gov_vk_bridge;
// Defined later in this file; dcomp_setup consults it at creation so the
// bridge waitable is never built on devices where VK's own present_wait
// will pace (nothing should double-pace on NVIDIA).
static PFN_vkWaitForPresentKHR
target_present_wait_fn(struct comp_vk_native_target *target);
#include <atomic>
// #868 interplay: repaint presents release bridge-waitable tokens nobody
// consumed; the app's next acquire drains the surplus (see the D3D targets).
static std::atomic<uint32_t> g_vk_repaint_presents_since_app{0};
#endif
#include "os/os_time.h"

// Portable (all OSes) — the witness is exactly for paths/platforms the
// Windows-only latency harness cannot measure.
#include "util/comp_vblank_grid.h"
#include "util/comp_residual_window.h"
#include "util/comp_queue_drain.h"
#include "util/comp_grid_rate_cap.h"
#include "util/comp_grid_pace_mode.h"
#include "util/comp_frame_witness.h"
static comp_frame_witness g_frame_witness_vk{"vk"};

#ifdef XRT_OS_ANDROID
#include <sys/system_properties.h>


//! Float-valued sysprop; default on unset or unparseable.
static float
get_prop_float_local(const char *name, float default_val)
{
	char buf[PROP_VALUE_MAX] = {0};
	if (__system_property_get(name, buf) <= 0) {
		return default_val;
	}
	char *end = NULL;
	const float v = strtof(buf, &end);
	return (end == buf || !std::isfinite(v)) ? default_val : v;
}
#else
/*
 * Non-Android: there are no sysprops, so every lookup is the default. Defined
 * rather than left absent because the CALL SITES are unconditional — a helper
 * that exists only under XRT_OS_ANDROID while its callers do not is a build
 * break on every other platform, which is exactly how this file reached CI
 * broken (the Android-only local builds could never see it).
 */
static float
get_prop_float_local(const char *name, float default_val)
{
	(void)name;
	return default_val;
}
#endif


//! Diagnostic gate for the periodic #206 residual row — see the compositor's
//! dxr_weave_cadence_trace() for the reasoning. The residual MEASUREMENT is
//! always taken (it feeds comp_vk_native_target_weave_to_scanout_ns); only the
//! ~5 s WARN row is gated, since WARN is reserved for one-off events.
static bool
dxr_weave_cadence_trace_target(void)
{
	static int on = -1;
	if (on < 0) {
		on = 0;
		const char *e = getenv("DXR_WEAVE_CADENCE_TRACE");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] == '0') ? 0 : 1;
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.weave_cadence_trace", sp) > 0 &&
			    sp[0] == '1') {
				on = 1;
			}
		}
#endif
	}
	return on == 1;
}

/*
 * Forward declaration: the Windows-only late-weave call sites (the earliest is
 * ~line 713) precede this helper's definition further down the file. Android
 * and macOS compile those sites out, so their first use already followed the
 * definition and the omission was invisible on both — it broke only the Windows
 * build, which is why local Android/macOS builds could not catch it.
 */
static bool
dxr_late_weave_enabled();

#ifdef XRT_OS_ANDROID
// POSIX, and used ONLY by the Android frame-rate pin below
// (dlopen("libandroid.so") for ANativeWindow_setFrameRate, which is API 30/31
// against minSdk 29). Unguarded it breaks the Windows build, which has no
// dlfcn.h — and this file IS compiled on Windows.
#include <dlfcn.h>
#endif
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>

#ifdef XRT_OS_WINDOWS
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan_win32.h>
#include "comp_vk_native_import.h"
// Transparent-background present path: VK -> D3D11 KMT shared textures ->
// DComp + CreateSwapChainForComposition flip-model swapchain -> HWND.
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <dcomp.h>

// Decoupled presentation (#833): with DXR_PRESENT_OPAQUE=1 the bridge
// presents through an HWND flip-model swapchain (ALPHA_MODE_IGNORE, no DComp
// visual) - eligible for Hardware Independent Flip on the app's
// WS_EX_NOREDIRECTIONBITMAP window - while the DP keeps compose-under-bg, so
// the see-through look survives (the baked desktop makes the output opaque
// by construction). A DComp visual costs full Composed: Flip regardless of
// alpha mode, and the VK WSI opaque path needs a redirection surface NRB
// windows lack - both measured dead ends on Intel UHD.
DEBUG_GET_ONCE_BOOL_OPTION(present_opaque, "DXR_PRESENT_OPAQUE", false)

/*
 * #2708 — CPU-readback route of the DComp bridge. Engages only when the
 * D3D11 → VK import is unavailable (Adreno X2: vkAllocateMemory -3 for every
 * handle type, and the VK swapchain offers OPAQUE compositeAlpha only), so a
 * transparent VK app still gets live per-pixel alpha through DWM. "0" is the
 * kill switch back to the opaque-WSI fallback.
 */
DEBUG_GET_ONCE_BOOL_OPTION(vk_transparency_readback, "DXR_VK_TRANSPARENCY_READBACK", true)

// #2708: the readback route's present worker (defined with the route below).
struct dcomp_rb_worker;

/*
 * #870/#912 — DXR_VK_BRIDGE_PACING: pace the VK live/DComp path on the
 * bridge's DXGI frame-latency waitable. Intel iGPUs expose NO Vulkan
 * presentation-timing extension (no present_wait / present_id /
 * GOOGLE_display_timing — verified per-device with vulkaninfo), so VK
 * late-weave is otherwise permanently dormant on the very adapter that scans
 * out the panel. The transparent path already presents through a DXGI
 * object, which can carry the pacing Vulkan cannot.
 *
 * Semantics (getenv NULL is distinct from "0"):
 *   unset -> GOVERNOR mode (default ON where present_wait is absent): depth
 *            starts at the #850 governor's base and auto-backs-off on
 *            saturation, exactly like the D3D paths.
 *   "0"   -> off (kill switch).
 *   N 1-3 -> pin the depth (governor transitions disabled).
 */
#define DXR_VK_BRIDGE_PACING_GOVERNOR (-1)
static int
dxr_vk_bridge_pacing_mode(void)
{
	static int mode = -2;
	if (mode == -2) {
		const char *e = getenv("DXR_VK_BRIDGE_PACING");
		if (e == NULL || e[0] == '\0') {
			mode = DXR_VK_BRIDGE_PACING_GOVERNOR;
		} else {
			int v = atoi(e);
			if (v < 0) {
				v = 0;
			}
			if (v > 3) {
				v = 3;
			}
			mode = v;
		}
	}
	return mode;
}

static inline DXGI_ALPHA_MODE
dxr_present_alpha_mode(void)
{
	if (debug_get_bool_option_present_opaque()) {
		U_LOG_W("DXR_PRESENT_OPAQUE: composition swapchain uses ALPHA_MODE_IGNORE "
		        "(opaque present, DP compose-under-bg keeps the look, #833)");
		return DXGI_ALPHA_MODE_IGNORE;
	}
	return DXGI_ALPHA_MODE_PREMULTIPLIED;
}

#endif

#ifdef XRT_OS_MACOS
#include <vulkan/vulkan_metal.h>
#endif

#ifdef XRT_OS_ANDROID
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan_android.h>
#include <android/native_window.h>
#include <sys/system_properties.h>
#include "android/android_globals.h"

/*!
 * #1146 secondary — latch a hard acquire failure until the next surface
 * generation, instead of re-attempting it every frame.
 *
 * Between `surfaceDestroyed` on the Java UI thread and the #507 poll running
 * `android_custom_surface_refresh_window()` on the app thread, the render /
 * repaint path keeps acquiring against a BufferQueue that has already been
 * abandoned. `vkAcquireNextImageKHR` returns VK_ERROR_SURFACE_LOST_KHR
 * (-1000000000) and nothing latches, so the loop spins at frame rate and emits
 * hundreds of `dequeueBuffer: BufferQueue has been abandoned` /
 * `Failed to acquire target` lines per second. comp_target_swapchain's #528
 * path already does exactly this ("give up until the next generation instead
 * of spinning a hot recreate-fail loop"); this brings the #507 in-process
 * target in line.
 *
 * Kill switch: `setprop debug.dxr.surface_lost_latch 0` restores the
 * retry-every-frame behaviour. Read once per process.
 */
static bool
dxr_surface_lost_latch_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char prop[PROP_VALUE_MAX] = {0};
		cached = (__system_property_get("debug.dxr.surface_lost_latch", prop) > 0 && prop[0] == '0') ? 0 : 1;
	}
	return cached != 0;
}

/*!
 * #2629: the grid tier's FIFO queue drain (comp_queue_drain.h) — skip one
 * vblank when the present queue is provably deep. Default ON wherever the
 * grid late-weave tier runs; `setprop debug.dxr.queue_drain 0` disables it.
 * Late weave off ⟹ drain off (it lives inside that tier). Read once.
 */
static bool
dxr_queue_drain_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char prop[PROP_VALUE_MAX] = {0};
		cached = (__system_property_get("debug.dxr.queue_drain", prop) > 0 && prop[0] == '0') ? 0 : 1;
		if (cached == 0) {
			U_LOG_W(
			    "#2629: queue drain OFF (debug.dxr.queue_drain=0) — a FIFO queue filled by a "
			    "refresh-rate drop stays full");
		}
	}
	return cached != 0 && dxr_late_weave_enabled();
}

/*!
 * #2629: one weave per vblank in the grid tier (comp_grid_rate_cap.h).
 * Default ON; `setprop debug.dxr.grid_rate_cap 0` restores the old aim (sleep
 * only while the next vblank is further than the budget, which stops pacing
 * once the budget reaches a period). Off with late weave. Read once.
 */
static bool
dxr_grid_rate_cap_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char prop[PROP_VALUE_MAX] = {0};
		cached = (__system_property_get("debug.dxr.grid_rate_cap", prop) > 0 && prop[0] == '0') ? 0 : 1;
		if (cached == 0) {
			U_LOG_W(
			    "#2629: grid rate cap OFF (debug.dxr.grid_rate_cap=0) — the grid tier stops pacing once "
			    "its weave budget reaches a period");
		}
	}
	return cached != 0 && dxr_late_weave_enabled();
}

/*!
 * #2629 A/B knob: `setprop debug.dxr.vk_min_images 1` makes swapchain
 * creation request the surface's minImageCount instead of +1 while late weave
 * is on — one fewer FIFO slot an unpaced producer can fill. Default OFF: the
 * +1 exists for acquire throughput, and on a GPU-bound app that cost is
 * unmeasured. Read once.
 */
static bool
dxr_vk_min_images_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char prop[PROP_VALUE_MAX] = {0};
		cached = (__system_property_get("debug.dxr.vk_min_images", prop) > 0 && prop[0] == '1') ? 1 : 0;
	}
	return cached != 0 && dxr_late_weave_enabled();
}
#endif

/*!
 * #1394: optional BOUND on vkAcquireNextImageKHR, in nanoseconds.
 *
 * Both acquires below pass UINT64_MAX, which is an unbounded wait taken on the
 * weave thread while it holds c->mutex — the exact shape the workspace-stability
 * rules exist to forbid. It is reachable whenever the acquire budget is
 * exhausted, which is what a stranded swapchain image does (see the #1394 drop
 * branch in vk_dp_weave_and_present; that path no longer strands one, and this
 * is the belt for the braces).
 *
 * DEFAULT IS UNCHANGED — 0 means UINT64_MAX, i.e. today's behaviour on every
 * platform. This is off by default on purpose: FIFO acquire legitimately blocks
 * until a vsync frees an image, and much longer than that when the window is
 * backgrounded or the device is dozing, so any finite value risks turning a
 * normal stall into an error storm. Shipping it armed would be an unvalidated
 * behaviour change on a hot path for Windows, macOS and Linux as well as
 * Android. Same reasoning as #1397's off-by-default guard: the mechanism exists
 * and is one setprop away for a hardware session that needs it.
 *
 *   adb shell setprop debug.dxr.vk_acquire_timeout_ms 1000
 *   DXR_VK_ACQUIRE_TIMEOUT_MS=1000
 */
static uint64_t
dxr_acquire_timeout_ns(void)
{
	static int64_t cached = -1;
	if (cached < 0) {
		long ms = 0;
		const char *e = getenv("DXR_VK_ACQUIRE_TIMEOUT_MS");
		if (e != NULL && e[0] != '\0') {
			ms = strtol(e, NULL, 10);
		}
#ifdef XRT_OS_ANDROID
		if (ms <= 0) {
			char prop[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.vk_acquire_timeout_ms", prop) > 0) {
				ms = strtol(prop, NULL, 10);
			}
		}
#endif
		cached = ms > 0 ? ms : 0;
		if (cached > 0) {
			U_LOG_W("#1394: vkAcquireNextImageKHR bounded at %ld ms (default is an "
			        "unbounded wait; a timeout fails the frame)",
			        (long)cached);
		}
	}
	return cached > 0 ? (uint64_t)cached * 1000000ULL : UINT64_MAX;
}

#ifdef XRT_OS_LINUX_DESKTOP
// X11/XCB present path: vkCreateXcbSurfaceKHR from a connection + window id
// carried in struct comp_vk_native_xcb_handle. (VK_USE_PLATFORM_XCB_KHR is
// defined by CMake via xrt_config_vulkan.h when XRT_HAVE_XCB.)
#include <vulkan/vulkan_xcb.h>
#include <X11/Xlib.h>
#include <vulkan/vulkan_xlib.h> // Xlib surface fallback (#2322)
#include "os/os_xlib_lock.h"
#include <xcb/xcb.h>
#include "comp_vk_native_window_xcb.h"
// #902: the desktop-Linux vblank-grid source (wp_presentation / X11 Present).
#include "comp_vk_native_present_feedback.h"
#include "util/comp_late_weave_adapt.h"
#include "util/comp_feedback_pace.h"
#include "util/comp_late_weave_depth.h"
// #206 forward horizon from this target's own present times (shared with the
// present-owner routes; reused unchanged).
#include "util/comp_weave_present_feedback.h"

/*
 * True present times: VK_EXT_present_timing + VK_KHR_present_id2. Only against
 * Vulkan headers that carry them (not Ubuntu 22.04's); the runtime then also
 * needs the device features, which only the vulkan_enable2 path enables
 * (oxr_vulkan.c, COMP_VK_NATIVE_PRESENT_TIMING_*).
 */
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2) && defined(VK_KHR_calibrated_timestamps) &&          \
    defined(VK_KHR_get_surface_capabilities2)
#define VK_NATIVE_HAVE_PRESENT_TIMING 1
#endif

//! Same bound the compositor applies to the measured residual.
#define TARGET_FWD_HORIZON_MAX_NS (200ULL * 1000ULL * 1000ULL)
#define TARGET_FWD_LOG_PERIOD_NS (5ULL * 1000ULL * 1000ULL * 1000ULL)

// #206 forward horizon helpers (defined beside the present feedback feeder).
static bool
dxr_weave_present_feedback_enabled();
static int
target_fwd_mode();
static bool
target_pt_live(const struct comp_vk_native_target *target);
static void
target_fwd_log_summary(struct comp_vk_native_target *target, uint64_t now_ns, int mode);

//! vkCreateXcbSurfaceKHR on this instance, or NULL when VK_KHR_xcb_surface is
//! not enabled on it (the instance is the app's, vk_init_from_given).
static PFN_vkCreateXcbSurfaceKHR
target_xcb_surface_fn(struct vk_bundle *vk)
{
	PFN_vkCreateXcbSurfaceKHR fn = vk->vkCreateXcbSurfaceKHR;
	if (fn == NULL) {
		fn = (PFN_vkCreateXcbSurfaceKHR)vk->vkGetInstanceProcAddr(vk->instance, "vkCreateXcbSurfaceKHR");
	}
	return fn;
}

//! The Xlib connection the Xlib-surface fallback builds on (#2322). One per
//! process, opened on first use and kept open: every VkSurfaceKHR built on it
//! must not outlive it, and a surface is rebuilt per session.
//!
//! The open runs under the runtime's Xlib lock (os_xlib_lock.h): XOpenDisplay
//! touches Xlib's process-global state, unguarded unless the host called
//! XInitThreads, and the in-process display hotplug sweep opens its own
//! connections from another thread. The lock is released before any Vulkan
//! call builds on the connection.
static Display *
target_xlib_display(void)
{
	// C++11: initialized once, thread-safe.
	static Display *dpy = [] {
		os_xlib_lock();
		Display *d = XOpenDisplay(NULL);
		os_xlib_unlock();
		return d;
	}();
	return dpy;
}

extern "C" bool
comp_vk_native_target_instance_has_xcb_surface(struct comp_vk_native_compositor *c)
{
	return target_xcb_surface_fn(comp_vk_native_compositor_get_vk(c)) != NULL;
}

struct comp_vk_native_target;
static void
target_present_feedback_create(struct comp_vk_native_target *target, void *hwnd, bool is_wayland);

#endif

#define DCOMP_RING 2 // Number of shared back-buffers in the bridge ring
#define DCOMP_RB_RING 3 // #2708: host-visible readback buffers (CPU-readback route)

// Upper bound on swapchain images we track. The driver may create more than
// the minImageCount we request (it's a floor, not a cap) — Adreno commonly
// hands back 5-6 — and vkAcquireNextImageKHR can return ANY index in
// [0, actual_count), so this must be ≥ the largest count any driver returns.
// Was 4, which silently under-captured on Adreno and made get_current_image
// read out of bounds for the surplus images (garbage image/view handles).
#define MAX_TARGET_IMAGES 8

#ifdef XRT_OS_WINDOWS
/*
 * Weave-latency measurement harness (env-gated; VK twin of the D3D11 service
 * harness). DXR_WEAVE_LATENCY_CSV=<prefix> writes <prefix>.vknative.csv with
 * the same row shapes the shared parser understands:
 *   H,qpc_freq
 *   F,seq,qpc_weave,qpc_present_ret,present_id,repaint
 *   S,present_id,0,0,scanout_qpc,qpc_now
 * The trailing F field marks a repaint (re-weave of an unchanged atlas, #868)
 * so the two present populations can be counted apart — same shape as the
 * D3D11/D3D12 sites; dropping it here made every capped-app VK run read as
 * one mixed population (#1048). Older readers ignore the extra column.
 * Scanout truth comes from VK_KHR_present_wait: each present is tagged with a
 * VkPresentIdKHR and a waiter thread timestamps vkWaitForPresentKHR(id)
 * returning — the moment the frame is on glass. Requires the app to have
 * enabled the presentId/presentWait features at device creation (our test
 * apps do when the runtime advertises the extensions); when the proc is
 * missing the harness stays dormant.
 */
#endif // XRT_OS_WINDOWS

#if defined(XRT_OS_WINDOWS) || defined(XRT_OS_LINUX_DESKTOP)
/*
 * Late-weave (DXR_LATE_WEAVE=1): pace the frame on the PREVIOUS present
 * hitting glass (vkWaitForPresentKHR in acquire) — the VK equivalent of the
 * D3D11 frame-latency waitable. The whole record+weave+submit+present then
 * runs inside one refresh interval and the FIFO queue stays empty.
 */

// #850: DXR_LATE_WEAVE_MAX_LATENCY=N (1..4, default 1). N>1 paces on the
// present N-1 back, restoring N-1 frames of CPU/GPU overlap on a saturated
// pipeline at the cost of that much extra weave-time prediction horizon.
// (The DXGI paths auto-back-off on measured saturation in
// comp_weave_latency_win.h. On desktop Linux the present_wait pacer derives
// its depth from measurements since #2119 — max(commit-to-glass lag floor,
// slip level), util/comp_late_weave_depth.h + util/comp_feedback_pace.h — and
// an explicit value here pins the depth for the session. The Windows VK pacer
// still honours the knob only.)
#ifdef XRT_OS_LINUX_DESKTOP
//! True when DXR_LATE_WEAVE_MAX_LATENCY was set (non-empty) in the environment.
static bool
vk_late_weave_max_latency_explicit()
{
	const char *e = getenv("DXR_LATE_WEAVE_MAX_LATENCY");
	return e != nullptr && e[0] != '\0';
}
#endif

static int
vk_late_weave_max_latency()
{
	static int lat = -1;
	if (lat < 0) {
		const char *e = getenv("DXR_LATE_WEAVE_MAX_LATENCY");
		int v = (e != nullptr && e[0] != '\0') ? atoi(e) : 1;
		// Ceiling matches LATE_WEAVE_MAX_DEPTH on the DXGI paths: a 16 ms
		// frame on a 240 Hz panel wants ceil(16/4.17) = 4 frames of queue.
		lat = v < 1 ? 1 : (v > 4 ? 4 : v);
	}
	return lat;
}
#endif // XRT_OS_WINDOWS || XRT_OS_LINUX_DESKTOP

#ifdef XRT_OS_WINDOWS
struct wl_harness
{
	FILE *f = nullptr;
	uint64_t pending_weave_qpc = 0;
	//! #1048: whether the pending weave is a repaint (re-weave of an unchanged
	//! atlas, #868). Set at the mark alongside pending_weave_qpc, consumed by
	//! the F-row write — the D3D11/D3D12 sites already tag this; dropping it
	//! here made every capped-app VK run read as one mixed population.
	bool pending_repaint = false;
	//! #1044: F rows actually written; teardown WARNs when the harness armed
	//! but produced nothing (e.g. the DComp bridge path, which never presents
	//! through the VK swapchain the waiter watches).
	uint64_t rows_written = 0;
	std::thread waiter;
	std::mutex mtx;
	std::condition_variable cv;
	std::deque<uint64_t> ids;
	bool stop = false;
};

static struct wl_harness *
wl_get(struct comp_vk_native_target *target);
static void
wl_teardown(struct comp_vk_native_target *target);
#endif

/*!
 * Vulkan target structure.
 */
//! Which swapchain call SWAP_DIAG is recording (#1424).
enum target_swap_site
{
	TARGET_SWAP_ACQUIRE = 0,
	TARGET_SWAP_ACQUIRE_RETRY,
	TARGET_SWAP_PRESENT,
};

struct comp_vk_native_target
{
	//! Vulkan bundle (borrowed).
	struct vk_bundle *vk;

	//! Readback submits that keep failing mean the device is lost; see the header.
	struct comp_vk_lost_latch rb_submit_lost;

	//! Win32 surface.
	VkSurfaceKHR surface;

	//! Swapchain.
	VkSwapchainKHR swapchain;

	/*!
	 * Guards the LIFETIME of @ref swapchain (and, in DComp-bridge mode, the
	 * imported ring that stands in for it) against threads that touch it
	 * WITHOUT the compositor lock.
	 *
	 * The compositor lock (`c->mutex`) serialises the frame path against the
	 * #868 repaint replay, but the repaint's PACING deliberately runs
	 * unlocked — @ref comp_vk_native_target_repaint_pace blocks for up to
	 * 100 ms and holding `c->mutex` there would stall the app's frame path
	 * for the same. That left it dereferencing @ref swapchain while the app
	 * thread was in @ref comp_vk_native_target_resize, which nulls the handle
	 * before recreating it: `vkWaitForPresentKHR(device, VK_NULL_HANDLE, …)`
	 * → the ICD takes an SRW lock at `null+0x198` → hard process death. That
	 * is the fullscreen crash; a window resize is the only moment the handle
	 * is ever null.
	 *
	 * A `vkDeviceWaitIdle` does NOT substitute for this: it drains the GPU,
	 * and the race is entirely on the CPU. Vulkan requires the swapchain to
	 * be externally synchronised and this is that synchronisation.
	 *
	 * Held (briefly) by every unlocked swapchain user and (for the whole
	 * destroy+create) by every recreate path.
	 */
	struct os_mutex swapchain_mutex;

	/*!
	 * A recreate wants @ref swapchain_mutex. A HINT ONLY — the mutex is the
	 * correctness mechanism; this just lets a sliced wait bail at its next
	 * slice boundary instead of making the recreate wait out the slice. A
	 * stale read costs one extra slice and nothing else, so a plain bool is
	 * deliberate (this struct is `U_TYPED_CALLOC`'d, so it cannot hold a
	 * `std::atomic` — no constructor ever runs).
	 */
	bool recreate_pending;

	//! Swapchain images.
	VkImage images[MAX_TARGET_IMAGES];

	//! Swapchain image views.
	VkImageView views[MAX_TARGET_IMAGES];

	//! @ref images carry VK_IMAGE_USAGE_SAMPLED_BIT (see
	//! comp_vk_native_target_images_sampled).
	bool images_sampled;

	//! Number of swapchain images.
	uint32_t image_count;

	//! Current acquired image index.
	uint32_t current_index;

	/*!
	 * An image that was ACQUIRED but never presented, held for the next
	 * acquire (see comp_vk_native_target_hold_unpresented). Valid only for
	 * the image set it came from: @ref held_generation must equal
	 * @ref generation, and a recreate bumps that.
	 */
	bool held_valid;
	uint32_t held_index;
	uint32_t held_generation;

	//! Semaphore signaled when image is available.
	VkSemaphore image_available;

	//! Semaphore signaled when rendering is done.
	VkSemaphore render_finished;

	//! Current dimensions.
	uint32_t width;
	uint32_t height;

	//! #602: monotonic counter bumped every time the target image set is
	//! (re)created (window resize → swapchain / DComp-bridge ring rebuild).
	//! The display processor watches this to invalidate any cache it keeps
	//! keyed by the target VkImage handle — Vulkan recycles freed image
	//! handles, so a stale cache entry can otherwise alias a destroyed image
	//! and fault the device on use.
	uint32_t generation;

	//! Surface format.
	VkFormat format;

#ifdef XRT_OS_ANDROID
	//! #1074: last DISPLAY orientation seen (1 landscape / 0 portrait / -1
	//! unknown), from the panel extent published with the window rect. Used
	//! ONLY to tell a device rotation apart from a window resize — never to
	//! decide whether to recreate, which every extent change requires.
	int last_display_landscape;
#endif

	/*!
	 * #868/#902 Android: the vblank grid fed from VK_GOOGLE_display_timing.
	 *
	 * Adreno exposes no VK_KHR_present_wait, so the blocking pacing primitive
	 * below never resolves there and both late weave and the repaint loop fall
	 * back to an open-loop guess against a hardcoded refresh rate — while the
	 * platform switches the panel across [60, 90, 120, 144] underneath them.
	 * This is the retrospective substitute: where presents actually landed,
	 * plus a measured period, projected forward. Untrusted until both halves
	 * exist and are fresh; see comp_vblank_grid.h.
	 */
	struct comp_vblank_grid vblank_grid;
	//! Cached vkGetRefreshCycleDurationGOOGLE result; re-read on recreate.
	bool refresh_cycle_probed;
	//! One-shot check that the driver's present timestamps share our clock.
	bool timebase_checked;
	bool timebase_ok;
	//! Present id for VkPresentTimesInfoGOOGLE tagging. Cross-platform: the
	//! present_id_counter below is inside the Windows block, and this path is
	//! specifically for platforms that have no present_wait.
	uint32_t display_timing_present_id;
	/*!
	 * #902 late weave: a DECAYING HIGH-WATER estimate of how long a weave
	 * takes, acquire to present-return.
	 *
	 * Deliberately not an EMA. This is a BUDGET, and the cost of
	 * underestimating it is asymmetric: too small and the weave misses the
	 * vblank it was aimed at, costing a whole frame; too large and it merely
	 * starts a little early, which is exactly today's behaviour. A mean would
	 * miss roughly half the time. The slow decay lets it come back down when
	 * the scene gets cheaper without tracking every dip.
	 */
	uint64_t weave_cost_ns;
	//! Set at acquire, consumed after present, to measure the above.
	uint64_t weave_start_ns;

	/*!
	 * @name Swapchain-result diagnostics (#1424)
	 *
	 * "The app renders fine but nothing reaches glass" is currently invisible
	 * in a released build: present success is not logged, because a per-frame
	 * U_LOG_W is banned outright. So a frozen mini-window with a healthy app
	 * frame counter left no trace at all in a 900 MB capture and the mechanism
	 * had to be guessed at.
	 *
	 * TWO tallies, because they mean opposite things. HARD failures (negative
	 * VkResult: OUT_OF_DATE, SURFACE_LOST, ...) arm the WARN. VK_SUBOPTIMAL_KHR
	 * does NOT: it is a success code, and MEASURED on device it fires on
	 * EVERY present in EVERY mode -- ~48/s in plain FULLSCREEN as much as ~46/s in
	 * a mini-window, against a live ~45-49/s weave, with only 2 acquire failures
	 * in 122k presents -- so
	 * treating it as a fault made this diagnostic pure noise in the one place it
	 * was built for. It is reported as CONTEXT on the hard-failure line instead.
	 *
	 * At most ONE line per @ref TARGET_SWAP_DIAG_PERIOD_NS, and silent when the
	 * only thing happening is SUBOPTIMAL or plain success -- one comparison per
	 * frame and no log volume.
	 * Per-target (hence per-compositor) rather than static: two compositors in
	 * one process must not share a throttle or a count.
	 * @{
	 */
	uint64_t swap_diag_last_log_ns;
	uint64_t swap_diag_acquire_err;
	uint64_t swap_diag_present_err;
	uint64_t swap_diag_suboptimal;
	uint64_t swap_diag_suboptimal_since_log;
	uint64_t swap_diag_err_since_log;
	int32_t swap_diag_last_res;
	enum target_swap_site swap_diag_last_site;
	/*! @} */
	//! One-shot log guard for the late-weave tier engaging.
	bool late_weave_grid_logged;

	/*!
	 * #206-on-Android: the TRUE weave->scanout residual.
	 *
	 * Not the same as the grid's time-to-next-vblank. That is a lower bound —
	 * it assumes the frame scans out at the very next vblank, which only holds
	 * when nothing is queued ahead of it. Whenever presents queue (and at ~36
	 * fps on a 60 Hz panel they do) the real residual is one or more whole
	 * periods larger.
	 *
	 * This is the quantity the vendor eye predictor actually needs: CNSDK's
	 * facePredictLatencyMs is "how far past NOW to extrapolate", measured from
	 * the GetPrimaryFace call inside the weave to the moment those pixels are
	 * lit. Measured by correlating our own presentID with the actualPresentTime
	 * the driver later reports for it — the same shape as the R measurement
	 * comp_weave_latency_win.h derives from DXGI statistics.
	 */
	struct
	{
		uint32_t id;
		uint64_t weave_start_ns;
	} residual_ring[16];
	//! Decaying-high-water residual, ns. 0 = not yet measured.
	uint64_t residual_ns;
	uint32_t residual_samples;
	uint64_t residual_last_log_ns;
	//! #2068: every residual sample of the current 5 s trace window, so the
	//! trace reports a distribution rather than the last sample.
	struct comp_residual_window residual_win;

#ifdef XRT_OS_ANDROID
	/*!
	 * #2629: when the swapchain image for this weave was acquired — the start
	 * of the published #206 horizon (post-acquire weave start -> actual
	 * present). weave_start_ns stays pre-acquire, but with the grid rate cap
	 * on the acquire's own duration (@ref acquire_ns) is subtracted from
	 * weave_cost_ns: a blocking acquire on a full queue must not inflate the
	 * aim budget, or the tier stops pacing and the queue stays full. This
	 * stamp itself is unconditional (it changes what is reported, not
	 * pacing). 0 = no acquire ran for this
	 * frame (a held image), fall back to weave_start_ns.
	 */
	uint64_t residual_start_ns;
	//! #2629: how long this frame's vkAcquireNextImageKHR call(s) took.
	uint64_t acquire_ns;
	//! #2629: the vblank the previous present will be SHOWN at (FIFO, from
	//! where its present returned; 0 = none), for one frame per vblank
	//! (comp_grid_rate_cap.h). Set at present, by every producer.
	uint64_t lw_last_shown_vblank_ns;
	//! #2629: this frame's host wait on the acquired image (dummy submit +
	//! vkQueueWaitIdle), runtime-owned queue only (a repaint).
	uint64_t acquire_wait_ns;
	//! #2629: AIM/THROUGHPUT pacing for late weaves, and the p90 weave
	//! budget that replaces the high-water while the rate cap is on
	//! (comp_grid_pace_mode.h).
	struct comp_grid_pace pace;
	struct comp_weave_budget wbudget;
	uint32_t qd_rebound_logged;
	//! #2629: 5 s cadence-trace tallies (DXR_WEAVE_CADENCE_TRACE).
	uint32_t cap_aimed, cap_now, cap_pushed, cap_late, cap_late_sleep;
	uint64_t cap_acq_sum_ns, cap_wait_sum_ns, cap_budget_sum_ns;
	uint32_t cap_acq_n, cap_wait_n, cap_budget_n;
	//! #2629: the grid tier's FIFO queue drain (comp_queue_drain.h).
	struct comp_queue_drain qdrain;
	//! The swapchain's real image count has been logged (queue depth).
	bool swapchain_depth_logged;
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	/*!
	 * #902 desktop Linux: the window system's presentation feedback, the grid
	 * source where the driver has no VK_GOOGLE_display_timing (measured: every
	 * Intel iGPU). wp_presentation on native Wayland, Present CompleteNotify
	 * on X11. NULL when the driver HAS display timing (that path stays the
	 * source), when the window system offers neither, or with
	 * DXR_VK_PRESENT_FEEDBACK=0.
	 */
	struct comp_vk_native_present_feedback *present_fb;
	//! What the samples did to the grid (trust, debounced state, totals).
	struct comp_present_feedback pf_state;
	bool pf_period_refused_logged;
	/*!
	 * Does the desktop scan this surface out directly (ZERO_COPY / FLIP) or
	 * composite it? -1 = not known yet. Debounced: logged when
	 * @ref TARGET_ZC_DEBOUNCE presented frames in a row disagree with it.
	 */
	int pf_zc_state;
	uint32_t pf_zc_run;
	uint32_t pf_zc_changes;
	/*!
	 * #2068: per-request bookkeeping, keyed by the feedback tag (a sequence
	 * number): when the weave started (the #206 residual) and which vblank
	 * the grid gate aimed it at (0 = not aimed — the gate did not sleep).
	 */
	uint64_t pf_seq;
	//! #2119: highest request tag the feeder has answered (presented or
	//! discarded) — pf_seq minus this = our presents still outstanding.
	uint64_t pf_answered_seq;
	struct
	{
		uint64_t seq;
		uint64_t weave_start_ns;
		uint64_t aimed_vblank_ns;
		//! vkQueuePresentKHR return — the WSI's wl_surface.commit is inside it.
		uint64_t commit_ns;
		//! #2119: our own presents still outstanding when this one was committed.
		uint32_t queued_ahead;
		//! #206 forward: the comp_weave_pf key of this present (0 = not recorded).
		uint64_t fwd_seq;
		//! #867: the display time xrWaitFrame handed the app for this frame (0 = none).
		uint64_t display_ns;
	} pf_ring[16];

	/*!
	 * #206 FORWARD horizon (comp_weave_present_feedback.h): the vsync each
	 * weave is predicted to hit, from this target's own present times, handed
	 * to the DP's set_predicted_scanout instead of the last MEASURED residual
	 * (which is backward-looking: it describes the previous frame). Keyed by
	 * fwd_seq, one per counted present whose weave stated a horizon. Fed by
	 * present timing when it is live on the swapchain, else by the
	 * wp_presentation feedback. DXR_WEAVE_PRESENT_FEEDBACK=0 turns it off (the
	 * measured residual is published, as before).
	 */
	struct comp_weave_pf fwd;
	struct comp_weave_pf_statement fwd_all; //!< what every predictor said for the pending weave
	uint64_t fwd_start_ns;                  //!< the pending weave's start (when its horizon was stated)
	uint64_t fwd_stated_ns;                 //!< its stated scan-out (absolute), 0 = none
	bool fwd_pending;                       //!< a horizon was stated and the present has not been recorded yet
	uint64_t fwd_seq;
	uint64_t fwd_last_log_ns;
	bool fwd_first_logged;
	bool fwd_grid_logged;
	bool fwd_bad;

	/*!
	 * #867 on desktop Linux: xrWaitFrame's predicted display time from the same
	 * present statistics as the #206 horizon. la_rwin holds the last measured
	 * weave start -> first pixel intervals (the start stamp the wait->weave EMA
	 * ends on). The display time the compositor handed out at the last
	 * xrWaitFrame is noted, carried by the next app weave to its counted
	 * present, and scored against that present's real time (la_err).
	 */
	struct late_weave_r_window la_rwin;
	//! This frame's horizon start: right after its image was acquired (0 =
	//! none yet, or DXR_WEAVE_HORIZON_AFTER_ACQUIRE=0: weave_start_ns is used).
	uint64_t horizon_start_ns;
	uint64_t la_wait_display_ns;  //!< noted at xrWaitFrame, taken by the next app weave
	uint64_t la_frame_display_ns; //!< the current app weave's display time, taken by its present
	struct late_weave_display_err la_err;
	uint64_t la_last_log_ns;
	uint64_t la_lookahead_sum_ns; //!< measured lookaheads handed out since the last summary
	uint32_t la_lookahead_n;
	uint32_t la_fallback_n; //!< wait_frames that fell back (unmeasured) since the last summary
	bool la_logged;

#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	/*!
	 * True present times (VK_EXT_present_timing): each counted present asks
	 * for IMAGE_FIRST_PIXEL_OUT, vkGetPastPresentationTimingEXT drains them
	 * each frame. Measured on Mesa/Intel under GNOME Wayland: equal to
	 * wp_presentation's presented time to the ns, in the PRESENT_STAGE_LOCAL
	 * domain, which vkGetCalibratedTimestampsKHR maps to CLOCK_MONOTONIC
	 * within ~60 ns. While live it is the timestamp source of the #206
	 * residual and of the forward predictor; the vblank grid keeps its
	 * wp_presentation / X11 Present feed (vsync flag, vblank counter).
	 */
	uint32_t pt_bits;     //!< COMP_VK_NATIVE_PRESENT_TIMING_* from the compositor
	bool pt_active;       //!< this swapchain carries PRESENT_TIMING + PRESENT_ID_2 and times convert
	int pt_logged_reason; //!< last state logged (one line per change)
	VkTimeDomainKHR pt_domain;
	uint64_t pt_domain_id;
	int64_t pt_offset_ns; //!< CLOCK_MONOTONIC minus pt_domain (calibrated domains)
	bool pt_offset_valid;
	uint64_t pt_calib_ns; //!< when pt_offset_ns was last measured
	uint64_t pt_samples;  //!< FIRST_PIXEL_OUT times taken
	uint64_t pt_unconverted;
	struct
	{
		uint64_t id;
		uint64_t weave_start_ns;
		uint64_t fwd_seq;
		uint64_t display_ns; //!< #867: see pf_ring
	} pt_ring[16];
	PFN_vkSetSwapchainPresentTimingQueueSizeEXT pt_set_queue_size;
	PFN_vkGetSwapchainTimeDomainPropertiesEXT pt_get_domains;
	PFN_vkGetPastPresentationTimingEXT pt_get_past;
	PFN_vkGetCalibratedTimestampsKHR pt_calibrate;
#endif
	//! Set by the grid gate when it aims a weave, consumed by the request.
	uint64_t lw_aimed_vblank_ns;
	//! #2068: the compositor lead the grid gate learned (comp_late_weave_adapt.h).
	struct comp_lw_lead lw_lead;
	uint32_t lw_raise_logs;
	bool lw_grid_optin_logged;

	/*!
	 * #2068 feedback pacing (default on, DXR_LATE_WEAVE_LINUX_PACE=0 off): the
	 * present_wait latency-1 behaviour for enable1 apps, paced on the
	 * wp_presentation feedback the feeder already receives.
	 */
	struct comp_fb_pace fb_pace;
	bool fb_pace_inited;
	bool fb_pace_logged;
	bool fb_pace_unavailable_logged;
	//! When the last paced APP frame's wait returned (the doubled-frame test).
	uint64_t fb_pace_last_ns;
	uint32_t fb_pace_suspend_logs;
	//! The compositor reported a surface change (comp_vk_native_target_note_surface_change).
	bool fb_pace_settle_pending;
	//! The swapchain's real image count has been logged (queue depth).
	bool swapchain_depth_logged;

	/*!
	 * #2060 / #902 desktop Linux: the VK_KHR_present_wait late-weave tier —
	 * the Windows tier's twin, minus the QPC harness. The enable2 path enables
	 * present_id + present_wait on every device it creates (oxr_vulkan.c), and
	 * Mesa supports both on Wayland and X11, so enable2 apps pace on the
	 * previous present hitting glass. Ids are per-swapchain; reset on
	 * recreate. Where it is absent (enable1 apps that did not chain the
	 * features) the grid tier above takes over.
	 */
	PFN_vkWaitForPresentKHR present_wait_fn;
	bool present_wait_probed;
	//! The wait never resolved (features not enabled by an enable1 app):
	//! the tier stands down for the session, the grid tier takes over.
	bool present_wait_latched_off;
	bool present_wait_ever_ok;
	bool present_wait_logged;
	uint32_t present_wait_timeouts;
	uint64_t present_id_counter;
	uint64_t last_present_id;
	/*!
	 * #2119: the present_wait tier's depth governor. effective depth =
	 * max(commit-to-glass lag floor, slip level), base 1, ceiling 4:
	 * pw_pace is the shared slip machine (comp_feedback_pace.h), pw_lag the
	 * measured floor fed to it (comp_late_weave_depth.h). Pinned by an
	 * explicit DXR_LATE_WEAVE_MAX_LATENCY, held at 1 by AUTOBACKOFF=0.
	 */
	struct comp_fb_pace pw_pace;
	struct comp_lw_lag pw_lag;
	bool pw_pace_inited;
	bool pw_governing;
	//! A correlated wp_presentation sample arrived: the lag comes from the
	//! feeder from now on, not from present_wait returns.
	bool pw_lag_from_feedback;
	uint64_t pw_last_frame_ns;
	uint32_t pw_depth_changes;
	//! Our presents outstanding when the last present was committed.
	uint32_t pw_last_outstanding;
	uint64_t pw_cap_log_ns;
	uint32_t pw_cap_windows;
	uint32_t pw_drains;
	//! #2119/#867: xrWaitFrame return (mark) and the EMA of mark -> weave
	//! start, the app-side half of the lookahead (every tier since #867 on Linux).
	uint64_t pw_wait_frame_ns;
	double pw_wait_to_weave_ema_ns;
	//! vkQueuePresentKHR return per present id (id % 8, keyed by
	//! present_weave_ring_id) — the commit time for the present_wait lag.
	uint64_t present_commit_ring_ns[8];
	//! #2119: presents queued ahead at commit (effective depth − 1), so the
	//! lag floor only takes samples committed with nothing of ours ahead.
	uint32_t present_commit_queued[8];
	//! Weave start per present id (id % 8), for the residual at wait return.
	uint64_t present_weave_ring_id[8];
	uint64_t present_weave_ring_ns[8];
#endif

	//! When the refresh period was last re-read (ns). The panel is
	//! variable-refresh, so this is polled rather than latched.
	uint64_t refresh_last_probe_ns;

#ifdef XRT_OS_WINDOWS
	//! Weave-latency harness state (nullptr unless DXR_WEAVE_LATENCY_CSV set).
	struct wl_harness *wl;

	//! Present-id state shared by the harness and late-weave pacing.
	//! Ids are per-swapchain; reset on recreate. 0 = present_wait probed
	//! and unavailable; resolved lazily.
	PFN_vkWaitForPresentKHR present_wait_fn;
	bool present_wait_probed;
	uint64_t present_id_counter;
	uint64_t last_present_id;

	//! Weave→scanout measurement for the DP timing feedback loop
	//! (set_frame_timing): the acquire pacer waits for the previous
	//! present to hit glass, so at wait-return "now − that frame's
	//! weave-record QPC" IS the measured residual.
	uint64_t weave_mark_qpc;
	uint64_t last_present_weave_qpc;
	uint64_t measured_r_ns;

	//! #850: per-present weave-record QPC ring (indexed id % 8) so the pacer
	//! can resolve the residual of the present it actually waited on when
	//! DXR_LATE_WEAVE_MAX_LATENCY > 1 targets an older id. Sized well above
	//! the depth ceiling (4) so a slot is never aliased by a newer present
	//! before the pacer reads it.
	uint64_t present_qpc_ring_id[8];
	uint64_t present_qpc_ring[8];

	//! #867: weave-mark to weave-mark EMA — the app's own frame cost, the
	//! other half of the wait_frame->scanout lookahead alongside measured R.
	uint64_t last_mark_qpc;
	double interval_ema_ns;
	double period_hint_ns;
	//! #867: wait_frame-return → weave span (app render + pacer wait).
	uint64_t wait_frame_qpc;
	double wait_to_weave_ema_ns;
#endif

	//! Window handle.
	void *hwnd;

	//! True when @ref surface was created and is owned by an external backend
	//! (the direct-scanout window backend builds the display-plane surface
	//! itself). Teardown then skips vkDestroySurfaceKHR — the backend releases
	//! it, after the display, on its own destroy. ST-5539.
	bool external_surface;

#ifdef XRT_OS_ANDROID
	//! The ANativeWindow the current VkSurfaceKHR was built from (owns one
	//! reference, released when the surface is torn down). Distinct from @ref
	//! hwnd, which is the launch window and is not re-pointed on resume.
	void *android_window;

	//! android_globals surface generation this target's VkSurfaceKHR matches.
	//! A mismatch on the next frame means the SurfaceView handed us a new
	//! surface (resume) — rebuild — or lost it (background) — tear down. #507
	uint64_t surface_generation;

	//! True while there is no live output surface (backgrounded). The compositor
	//! skips acquire/present so the render thread never blocks on a dead window.
	bool surface_lost;
#endif

	//! Queue family index for present support check.
	uint32_t queue_family_index;

	//! True if the swapchain was requested with a transparent compositeAlpha.
	bool transparent_background;

#ifdef XRT_OS_WINDOWS
	// VK -> D3D11 -> DComp transparent present bridge. Active when
	// transparent_background is set AND the bridge initialized successfully.
	// In this mode @ref swapchain stays VK_NULL_HANDLE — VK doesn't go through
	// WSI at all. The compositor renders into @ref dcomp_vk_image[i]; present
	// dispatches to the bridge, which copies to a flip-model DXGI swapchain
	// back buffer that DComp targets the HWND.
	bool dcomp_active;
	ID3D11Device *dcomp_dx_device;
	ID3D11DeviceContext *dcomp_dx_context;
	IDXGISwapChain1 *dcomp_swapchain;
	//! #870 — creation flags, so ResizeBuffers can pass them back (DXGI
	//! E_INVALIDARGs a mismatch; this is the #848 trap, and adding the
	//! waitable flag below is exactly what would have re-armed it).
	UINT dcomp_swapchain_flags;
	//! #870 — requested bridge queue depth (DXR_VK_BRIDGE_PACING), 0 = off.
	int dcomp_pacing_depth;
	//! Drag-shallow (#912): while the present origin is moving (window drag)
	//! the weave phase is anchored to the origin sampled at WEAVE time, but
	//! the frame reaches glass queue-depth ticks later — at governor depth
	//! 2-3 that is a 30-50 ms phase error, visible as 3D stutter during the
	//! drag (repro: avatar RMB-move; the repaint path paces shallow and was
	//! clean). While origin motion is recent, clamp the bridge queue to 1
	//! (banked tokens drained) so phase error returns to ~1 tick; restore
	//! the governor depth when the drag ends.
	uint64_t origin_motion_until_ns;
	bool drag_shallow;
	//! #870 — frame-latency waitable on the BRIDGE swapchain. Intel iGPUs
	//! expose no Vulkan presentation-timing extension at all, so VK
	//! late-weave pacing (VK_KHR_present_wait) is permanently dormant there
	//! — on the adapter that scans out our panels. The transparent path
	//! already presents through this DXGI object, so it can carry the pacing
	//! Vulkan cannot. NULL when late-weave is off or the QI failed.
	HANDLE dcomp_frame_latency_waitable;
	IDCompositionDevice *dcomp_dcomp_device;
	IDCompositionTarget *dcomp_dcomp_target;
	IDCompositionVisual *dcomp_dcomp_visual;
	ID3D11Texture2D *dcomp_shared_dx[DCOMP_RING];
	IDXGIKeyedMutex *dcomp_shared_mutex[DCOMP_RING];
	VkImage dcomp_vk_image[DCOMP_RING];
	VkImageView dcomp_vk_view[DCOMP_RING];
	VkDeviceMemory dcomp_vk_memory[DCOMP_RING];
	uint32_t dcomp_ring_idx;

	/*!
	 * #2708 — CPU-readback route of the bridge. Set when the D3D11 → VK
	 * import is unavailable (no VK_KHR_external_memory_win32, or the first
	 * dcomp_import_one fails — Adreno X2 returns -3 for every handle type).
	 * The ring images are then plain VK-owned images (still in
	 * @ref dcomp_vk_image), and each present copies the woven image into a
	 * host-visible buffer, waits its fence and UpdateSubresource()s the
	 * bytes into the same premultiplied DComp swapchain. Never set when the
	 * import works: zero-copy stays the path wherever the driver allows it.
	 */
	bool dcomp_readback;
	VkCommandPool rb_cmd_pool;
	VkCommandBuffer rb_cmd[DCOMP_RB_RING];
	VkFence rb_fence[DCOMP_RB_RING];
	//! Present worker (thread + slot queue); NULL until the route starts.
	struct dcomp_rb_worker *rb_worker;
	//! Per-slot submit counter, and which slot/submit last read each ring
	//! image (dcomp_rb_wait_image). Frame thread only.
	uint32_t rb_slot_seq[DCOMP_RB_RING];
	uint32_t rb_img_slot[DCOMP_RING];
	uint32_t rb_img_seq[DCOMP_RING];
	bool rb_img_valid[DCOMP_RING];
	VkBuffer rb_buf[DCOMP_RB_RING];
	VkDeviceMemory rb_buf_mem[DCOMP_RB_RING];
	void *rb_map[DCOMP_RB_RING];
	//! Dimensions of the frame each slot holds (a resize drops pending slots).
	uint32_t rb_w[DCOMP_RB_RING];
	uint32_t rb_h[DCOMP_RB_RING];
	//! Next slot to record into.
	uint32_t rb_slot;
	//! Slot memory is HOST_COHERENT (else invalidated after the fence).
	bool rb_coherent;
	PFN_vkInvalidateMappedMemoryRanges rb_invalidate;
	//! 10 s INFO accumulators (worker thread only): copy (submit → landed)
	//! and upload ms, and frames superseded by a newer one before presenting.
	uint64_t rb_stat_t0_ns;
	uint32_t rb_stat_n;
	uint32_t rb_stat_skipped;
	double rb_stat_copy_ms;
	double rb_stat_upload_ms;
	double rb_stat_max_ms;
#endif

	//! The present carries alpha to the window system (a transparent
	//! compositeAlpha, or the DComp bridge). False when a transparent
	//! request fell back to an OPAQUE swapchain (#2708).
	bool alpha_capable;
};

namespace {
/*!
 * RAII holder for @ref comp_vk_native_target::swapchain_mutex, taken by the
 * paths that DESTROY and rebuild the swapchain / imported ring.
 *
 * Sets `recreate_pending` before blocking on the lock so a sliced waiter
 * (repaint pacing, harness) yields at its next slice instead of making us wait
 * the slice out. RAII rather than bare lock/unlock because the recreate paths
 * are studded with early returns.
 *
 * NOT recursive: never construct one while another is live on this thread.
 * `wl_teardown` joins a thread that takes this mutex, so it must be called
 * BEFORE the guard is constructed, never inside its scope.
 */
struct target_recreate_guard
{
	struct comp_vk_native_target *t;
	explicit target_recreate_guard(struct comp_vk_native_target *t_) : t(t_)
	{
		t->recreate_pending = true;
		os_mutex_lock(&t->swapchain_mutex);
	}
	~target_recreate_guard()
	{
		t->recreate_pending = false;
		os_mutex_unlock(&t->swapchain_mutex);
	}
	target_recreate_guard(const target_recreate_guard &) = delete;
	target_recreate_guard &operator=(const target_recreate_guard &) = delete;
};
} // namespace

static void
destroy_swapchain_views(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;
	for (uint32_t i = 0; i < target->image_count; i++) {
		if (target->views[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, target->views[i], NULL);
			target->views[i] = VK_NULL_HANDLE;
		}
	}
}

static xrt_result_t
create_swapchain_views(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;
	for (uint32_t i = 0; i < target->image_count; i++) {
		VkImageViewCreateInfo ci = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		    .image = target->images[i],
		    .viewType = VK_IMAGE_VIEW_TYPE_2D,
		    .format = target->format,
		    .subresourceRange = {
		        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
		        .baseMipLevel = 0,
		        .levelCount = 1,
		        .baseArrayLayer = 0,
		        .layerCount = 1,
		    },
		};

		VkResult res = vk->vkCreateImageView(vk->device, &ci, NULL, &target->views[i]);
		if (res != VK_SUCCESS) {
			U_LOG_E("Failed to create target image view %u: %d", i, res);
			return XRT_ERROR_VULKAN;
		}
	}
	return XRT_SUCCESS;
}

#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
/*
 * True present times (VK_EXT_present_timing) — see the pt_* fields. Desktop
 * Linux only; every failure leaves pt_active false, which is exactly the
 * pre-existing behaviour (wp_presentation / X11 Present feed).
 */
enum target_pt_reason
{
	TARGET_PT_UNLOGGED = 0,
	TARGET_PT_NOT_ENABLED,
	TARGET_PT_ENV_OFF,
	TARGET_PT_NO_QUERY,
	TARGET_PT_SURFACE,
	TARGET_PT_NO_ENTRY_POINTS,
	TARGET_PT_NO_DOMAIN,
	TARGET_PT_ON,
};

//! DXR_VK_PRESENT_TIMING=0 keeps present timing off (wp_presentation / X11 Present only).
static bool
dxr_vk_present_timing_enabled()
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("DXR_VK_PRESENT_TIMING");
		v = (e != nullptr && e[0] == '0') ? 0 : 1;
	}
	return v == 1;
}

//! One WARN per state change (sessions recreate swapchains on every resize).
static void
target_pt_log(struct comp_vk_native_target *target, enum target_pt_reason reason, const char *what)
{
	if (target->pt_logged_reason == (int)reason) {
		return;
	}
	target->pt_logged_reason = (int)reason;
	U_LOG_W("#206: present timing (VK_EXT_present_timing) — %s", what);
}

/*!
 * Before vkCreateSwapchainKHR: may this swapchain ask for present timing?
 * Needs the device features (compositor bits), the instance's surface query,
 * and a surface that reports IMAGE_FIRST_PIXEL_OUT (a Wayland surface on Mesa
 * does; an X11 one does not).
 */
static bool
target_pt_surface_ok(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;
	if ((target->pt_bits & COMP_VK_NATIVE_PRESENT_TIMING_ENABLED) == 0) {
		target_pt_log(target, TARGET_PT_NOT_ENABLED,
		              "not enabled on this device (a vulkan_enable1 app, or a driver without it) — "
		              "present times come from wp_presentation / X11 Present");
		return false;
	}
	if (!dxr_vk_present_timing_enabled()) {
		target_pt_log(target, TARGET_PT_ENV_OFF,
		              "DXR_VK_PRESENT_TIMING=0, off — present times come from wp_presentation / X11 Present");
		return false;
	}
	PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR caps2 =
	    (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)vk->vkGetInstanceProcAddr(
	        vk->instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
	if (caps2 == nullptr) {
		target_pt_log(target, TARGET_PT_NO_QUERY, "no vkGetPhysicalDeviceSurfaceCapabilities2KHR — off");
		return false;
	}
	VkSurfaceCapabilitiesPresentId2KHR id2_caps = {};
	id2_caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR;
	VkPresentTimingSurfaceCapabilitiesEXT pt_caps = {};
	pt_caps.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT;
	pt_caps.pNext = &id2_caps;
	VkSurfaceCapabilities2KHR c2 = {};
	c2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
	c2.pNext = &pt_caps;
	VkPhysicalDeviceSurfaceInfo2KHR si = {};
	si.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
	si.surface = target->surface;
	if (caps2(vk->physical_device, &si, &c2) != VK_SUCCESS || !pt_caps.presentTimingSupported ||
	    (pt_caps.presentStageQueries & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT) == 0 ||
	    !id2_caps.presentId2Supported) {
		target_pt_log(target, TARGET_PT_SURFACE,
		              "this surface reports no IMAGE_FIRST_PIXEL_OUT (X11 surfaces do not) — present "
		              "times come from wp_presentation / X11 Present");
		return false;
	}
	target->pt_set_queue_size = (PFN_vkSetSwapchainPresentTimingQueueSizeEXT)vk->vkGetDeviceProcAddr(
	    vk->device, "vkSetSwapchainPresentTimingQueueSizeEXT");
	target->pt_get_domains = (PFN_vkGetSwapchainTimeDomainPropertiesEXT)vk->vkGetDeviceProcAddr(
	    vk->device, "vkGetSwapchainTimeDomainPropertiesEXT");
	target->pt_get_past =
	    (PFN_vkGetPastPresentationTimingEXT)vk->vkGetDeviceProcAddr(vk->device, "vkGetPastPresentationTimingEXT");
	target->pt_calibrate =
	    (target->pt_bits & COMP_VK_NATIVE_PRESENT_TIMING_CALIBRATED) != 0
	        ? (PFN_vkGetCalibratedTimestampsKHR)vk->vkGetDeviceProcAddr(vk->device, "vkGetCalibratedTimestampsKHR")
	        : nullptr;
	if (target->pt_set_queue_size == nullptr || target->pt_get_domains == nullptr ||
	    target->pt_get_past == nullptr) {
		target_pt_log(target, TARGET_PT_NO_ENTRY_POINTS, "the device does not resolve its entry points — off");
		return false;
	}
	return true;
}

/*!
 * Measure CLOCK_MONOTONIC minus the swapchain's present-stage clock. False when
 * the device cannot calibrate it or the reading is too uncertain (> 1 ms).
 */
static bool
target_pt_calibrate(struct comp_vk_native_target *target)
{
	if (target->pt_domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
		target->pt_offset_ns = 0;
		target->pt_offset_valid = true;
		return true;
	}
	if (target->pt_calibrate == nullptr) {
		return false;
	}
	VkSwapchainCalibratedTimestampInfoEXT sci = {};
	sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT;
	sci.swapchain = target->swapchain;
	sci.presentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
	sci.timeDomainId = target->pt_domain_id;
	VkCalibratedTimestampInfoKHR ci[2] = {};
	ci[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
	ci[0].pNext = &sci;
	ci[0].timeDomain = target->pt_domain;
	ci[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
	ci[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
	uint64_t ts[2] = {0, 0};
	uint64_t max_dev = 0;
	if (target->pt_calibrate(target->vk->device, 2, ci, ts, &max_dev) != VK_SUCCESS || max_dev > 1000000ULL) {
		return false;
	}
	target->pt_offset_ns = (int64_t)(ts[1] - ts[0]);
	target->pt_offset_valid = true;
	target->pt_calib_ns = os_monotonic_get_ns();
	return true;
}

/*!
 * After vkCreateSwapchainKHR with the present-timing flags: size the result
 * queue, pick the time domain (CLOCK_MONOTONIC if offered, else the
 * present-stage-local clock, calibrated), and go live.
 */
static void
target_pt_swapchain_created(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;
	if (target->pt_set_queue_size(vk->device, target->swapchain, 64) != VK_SUCCESS) {
		target_pt_log(target, TARGET_PT_NO_ENTRY_POINTS,
		              "vkSetSwapchainPresentTimingQueueSizeEXT failed — off");
		return;
	}
	VkTimeDomainKHR domains[8];
	uint64_t ids[8];
	VkSwapchainTimeDomainPropertiesEXT tdp = {};
	tdp.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
	tdp.timeDomainCount = 8;
	tdp.pTimeDomains = domains;
	tdp.pTimeDomainIds = ids;
	uint64_t counter = 0;
	const VkResult r = target->pt_get_domains(vk->device, target->swapchain, &tdp, &counter);
	if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
		tdp.timeDomainCount = 0;
	}
	int pick = -1;
	for (uint32_t i = 0; i < tdp.timeDomainCount && i < 8; i++) {
		if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
			pick = (int)i;
			break;
		}
		if (pick < 0 && (domains[i] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT ||
		                 domains[i] == VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT)) {
			pick = (int)i;
		}
	}
	if (pick < 0) {
		target_pt_log(target, TARGET_PT_NO_DOMAIN, "no usable time domain on this swapchain — off");
		return;
	}
	target->pt_domain = domains[pick];
	target->pt_domain_id = ids[pick];
	target->pt_offset_valid = false;
	if (!target_pt_calibrate(target)) {
		target_pt_log(target, TARGET_PT_NO_DOMAIN,
		              "the swapchain reports times in its own clock and it cannot be calibrated to "
		              "CLOCK_MONOTONIC (no VK_KHR_calibrated_timestamps, or > 1 ms uncertain) — off");
		return;
	}
	target->pt_active = true;
	if (target->pt_logged_reason != (int)TARGET_PT_ON) {
		target->pt_logged_reason = (int)TARGET_PT_ON;
		U_LOG_W(
		    "#206: present timing (VK_EXT_present_timing) — LIVE: every present asks for "
		    "IMAGE_FIRST_PIXEL_OUT, time domain %s (id %llu, offset to CLOCK_MONOTONIC %+lld ns); it is the "
		    "timestamp of the weave->scanout residual and the forward horizon from now on "
		    "(DXR_VK_PRESENT_TIMING=0 turns it off)",
		    target->pt_domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR       ? "CLOCK_MONOTONIC"
		    : target->pt_domain == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT ? "PRESENT_STAGE_LOCAL"
		                                                                  : "SWAPCHAIN_LOCAL",
		    (unsigned long long)target->pt_domain_id, (long long)target->pt_offset_ns);
	}
}
#endif // VK_NATIVE_HAVE_PRESENT_TIMING

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * Desktop-Linux A/B knob, the twin of Android's debug.dxr.vk_min_images:
 * DXR_VK_MIN_IMAGES=1 requests the surface's minImageCount instead of +1.
 *
 * Where the desktop offers wp_fifo_v1 (Mutter 48+, KWin 6.3+), Mesa's FIFO
 * present no longer waits for the frame callback: every present is committed
 * at once behind a FIFO barrier and queues in the desktop compositor, and only
 * running out of images stops the producer. Mesa lowers minImageCount to 3 for
 * that reason; the +1 makes it 4, one more frame the queue can hold between a
 * weave and its scan-out. Default OFF: the +1 is acquire headroom for a GPU-
 * bound app, and its cost there is unmeasured. Read once.
 */
static bool
dxr_vk_min_images_linux(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("DXR_VK_MIN_IMAGES");
		v = (e != nullptr && e[0] == '1') ? 1 : 0;
	}
	return v == 1;
}
#endif

static xrt_result_t
create_swapchain(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;

	// Query surface capabilities
	VkSurfaceCapabilitiesKHR caps;
	VkResult res = vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
	    vk->physical_device, target->surface, &caps);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to get surface capabilities: %d", res);
		return XRT_ERROR_VULKAN;
	}

	// Use requested dimensions or surface extent
	VkExtent2D extent = {target->width, target->height};
	if (caps.currentExtent.width != UINT32_MAX) {
		extent = caps.currentExtent;
	}
	target->width = extent.width;
	target->height = extent.height;

	uint32_t image_count = caps.minImageCount + 1;
#ifdef XRT_OS_WINDOWS
	// Late-weave: request the floor. The +1 exists for acquire throughput,
	// but every extra image is another refresh of FIFO present-queue depth —
	// measured 95.8 ms weave->scanout on this path with the default chain.
	// With present_wait pacing (below) the queue never fills anyway.
	// At depth N > 1 (#850) the pacer deliberately keeps N-1 frames in
	// flight, so the chain needs N+1 images or acquire becomes the
	// bottleneck instead of the pacer. At depth 1 this reduces to the floor
	// (minImageCount is 2 on every driver we ship against).
	if (dxr_late_weave_enabled()) {
		const uint32_t want = (uint32_t)vk_late_weave_max_latency() + 1;
		image_count = (caps.minImageCount > want) ? caps.minImageCount : want;
	}
#endif
#ifdef XRT_OS_ANDROID
	// #2629 A/B (debug.dxr.vk_min_images=1, default off): request the floor,
	// one fewer FIFO slot for the grid tier to fill. Not the default — the +1
	// is acquire throughput, unmeasured on GPU-bound apps.
	const bool min_images = dxr_vk_min_images_enabled();
	if (min_images) {
		image_count = caps.minImageCount;
	}
	// A new swapchain starts with an empty queue: nothing to drain, nothing
	// learned about this one's floor.
	comp_queue_drain_reset(&target->qdrain);
	target->residual_start_ns = 0;
	target->acquire_ns = 0;
	target->lw_last_shown_vblank_ns = 0;
	// (The pacing mode and the weave budget describe the app and the panel,
	// not this swapchain: kept across a recreate, reset on a period change.)
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	// A new swapchain: what feedback pacing learned described the old one.
	if (target->fb_pace_inited) {
		comp_fb_pace_surface_changed(&target->fb_pace, os_monotonic_get_ns());
	}
	target->fb_pace_last_ns = 0;
	const bool min_images = dxr_vk_min_images_linux();
	if (min_images) {
		image_count = caps.minImageCount;
	}
#endif
	if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
		image_count = caps.maxImageCount;
	}
	if (image_count > MAX_TARGET_IMAGES) {
		image_count = MAX_TARGET_IMAGES;
	}

	// Pick surface format
	uint32_t format_count = 0;
	vk->vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical_device, target->surface,
	                                          &format_count, NULL);
	VkSurfaceFormatKHR formats[32];
	if (format_count > 32) format_count = 32;
	vk->vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical_device, target->surface,
	                                          &format_count, formats);

	// Prefer BGRA8_UNORM, fall back to first available
	target->format = formats[0].format;
	VkColorSpaceKHR color_space = formats[0].colorSpace;
	for (uint32_t i = 0; i < format_count; i++) {
		if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) {
			target->format = formats[i].format;
			color_space = formats[i].colorSpace;
			break;
		}
	}

	// Pick present mode: FIFO (VSync) is always available
	VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;

	// Pick the surface pre-transform. Default: match the surface's current
	// transform so the WSI rotates our output for us (correct for normal 2D/3D
	// content).
	VkSurfaceTransformFlagBitsKHR pre_transform = caps.currentTransform;
#ifdef XRT_OS_ANDROID
	// LOXR-730/733 (landscape weave ghost): a Leia-WOVEN image cannot be
	// rotated by the WSI — the interlaced sub-pixel pattern must stay aligned to
	// the physically-bonded, panel-native lenticular. With Android pre-rotation,
	// in landscape the surface is panel-native portrait (currentExtent
	// 1600x2560) + currentTransform=ROTATE_90, so presenting our woven buffer
	// with preTransform=ROTATE_90 shears the weave off the lenticular (ghosting;
	// portrait is clean because currentTransform is IDENTITY there). Force
	// IDENTITY so the woven buffer scans out 1:1 onto the panel; content is
	// rotated per-orientation upstream instead of rotating the woven image.
	if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
		pre_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	}
	U_LOG_W("HW_XFORM: currentTransform=0x%x supported=0x%x chosen_preTransform=0x%x extent=%ux%u",
	        (unsigned)caps.currentTransform, (unsigned)caps.supportedTransforms,
	        (unsigned)pre_transform, extent.width, extent.height);
#endif

	// Pick compositeAlpha. The DP's chroma-key strip pass writes premultiplied
	// alpha into the swapchain image, so we want PRE_MULTIPLIED. INHERIT works
	// on some Win32 WSI drivers where DWM still respects the alpha channel.
	// Most Win32 ICDs only expose OPAQUE — in that case transparency silently
	// no-ops at the WSI layer (the strip pass still runs but the alpha is
	// dropped on present); we log a one-time warning so the failure mode is
	// visible without spamming per-frame.
	VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	if (target->transparent_background) {
		U_LOG_I("VK target: transparent_background requested, supportedCompositeAlpha=0x%x",
		        (unsigned)caps.supportedCompositeAlpha);
		if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) {
			composite_alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
			U_LOG_I("VK target: transparent_background using PRE_MULTIPLIED");
#if defined(XRT_OS_MACOS)
		} else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) {
			// MoltenVK does not expose PRE_MULTIPLIED, but it honors
			// POST_MULTIPLIED by forcing CAMetalLayer.opaque = NO. It does
			// not premultiply/un-premultiply — Core Animation always
			// composites premultiplied bytes, and our content is already
			// premultiplied (renderer emits alpha = 1 - T premultiplied), so
			// the present is correct. This is more reliable than INHERIT,
			// which depends on the app's CAMetalLayer.opaque state surviving
			// AppKit's layer-backed-view sync. macOS-only on purpose: on
			// Win32 ICDs POST_MULTIPLIED would mean straight alpha and break
			// the (premultiplied) content — Windows uses the DComp bridge or
			// PRE_MULTIPLIED instead.
			composite_alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
			U_LOG_I("VK target: transparent_background using POST_MULTIPLIED (macOS/MoltenVK)");
#endif
		} else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
			composite_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
			U_LOG_I("VK target: transparent_background using INHERIT (PRE_MULTIPLIED unavailable)");
		} else {
			U_LOG_W("VK target: transparent_background requested but no transparent "
			        "compositeAlpha is supported (caps=0x%x); falling back to OPAQUE — "
			        "alpha will be dropped at WSI present",
			        (unsigned)caps.supportedCompositeAlpha);
		}
	}
	// #2708: the compositor reads this to treat a transparent request that
	// landed on OPAQUE as opaque (flatten the Local2D composite).
	target->alpha_capable = (composite_alpha != VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);

	// SAMPLED: the post-weave Local2D composite snapshots the woven target
	// into its weave scratch with a draw rather than a per-frame
	// vkCmdCopyImage (DXR_VK_ZONES_COPY_TO_DRAW, default on). Only when the
	// surface allows it; otherwise the snapshot keeps the copy.
	VkImageUsageFlags image_usage =
	    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	target->images_sampled = false;
	if (comp_vk_native_zones_copy_to_draw_enabled() &&
	    (caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
		image_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
		target->images_sampled = true;
	}

	VkSwapchainCreateInfoKHR ci = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
	    .surface = target->surface,
	    .minImageCount = image_count,
	    .imageFormat = target->format,
	    .imageColorSpace = color_space,
	    .imageExtent = extent,
	    .imageArrayLayers = 1,
	    .imageUsage = image_usage,
	    .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .preTransform = pre_transform,
	    .compositeAlpha = composite_alpha,
	    .presentMode = present_mode,
	    .clipped = VK_TRUE,
	    .oldSwapchain = VK_NULL_HANDLE,
	};

#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	// Present ids and present-timing state are per swapchain.
	target->pt_active = false;
	memset(target->pt_ring, 0, sizeof(target->pt_ring));
	const bool pt_flags = target->surface != VK_NULL_HANDLE && target_pt_surface_ok(target);
	if (pt_flags) {
		ci.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT | VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
	}
#endif

	res = vk->vkCreateSwapchainKHR(vk->device, &ci, NULL, &target->swapchain);
#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	if (res != VK_SUCCESS && pt_flags) {
		// Never lose the window over a diagnostic: retry without the flags.
		U_LOG_W("#206: present timing — swapchain creation with it failed (%d); retrying without", res);
		ci.flags &= ~(VkSwapchainCreateFlagsKHR)(VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT |
		                                         VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR);
		res = vk->vkCreateSwapchainKHR(vk->device, &ci, NULL, &target->swapchain);
	} else if (res == VK_SUCCESS && pt_flags) {
		target_pt_swapchain_created(target);
	}
#endif
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to create swapchain: %d", res);
		return XRT_ERROR_VULKAN;
	}

	/*
	 * Get swapchain images. The driver may create MORE images than the
	 * minImageCount we asked for (Adreno does), and acquire can return any
	 * index in [0, count), so we must capture all of them — under-capturing
	 * makes get_current_image read past images[]/views[] and hand the DP a
	 * garbage handle.
	 *
	 * ONE call, not the usual size-query-then-fill pair (#1542). `images` is
	 * already a fixed MAX_TARGET_IMAGES array — the cap is ours, not the
	 * driver's — so asking with the capacity preset is equivalent: the
	 * driver writes min(capacity, actual) handles and returns VK_INCOMPLETE
	 * iff it has more than we can hold. VK_INCOMPLETE therefore IS the
	 * "exceeds the cap" condition the size query used to detect, and it is
	 * reported with the same diagnostic.
	 *
	 * The size-query form is spec-legal but passes pSwapchainImages = NULL,
	 * and the OpenXR CTS conformance layer — which registers a VULKAN layer
	 * as well (VK_LAYER_OPENXR_xr_runtime_conformance, OpenXR-CTS
	 * src/conformance/conformance_layer/VulkanLayer.cpp:495-503) — hooks
	 * vkGetSwapchainImagesKHR and unconditionally indexes pSwapchainImages
	 * after calling down. On the NULL query that is a read through a null
	 * pointer, which SIGSEGVs conformance_cli before xrCreateSession can
	 * return. Nothing about that is driver- or lavapipe-specific: it is any
	 * Vulkan CTS run with the conformance layer on. Avoiding the NULL form
	 * costs us nothing and keeps the lane alive; the layer bug is reported
	 * upstream separately.
	 */
	target->image_count = MAX_TARGET_IMAGES;
	res = vk->vkGetSwapchainImagesKHR(vk->device, target->swapchain,
	                                    &target->image_count, target->images);
	if (res == VK_INCOMPLETE) {
		U_LOG_E("Swapchain has more than MAX_TARGET_IMAGES=%u images — raise the cap",
		        (uint32_t)MAX_TARGET_IMAGES);
		return XRT_ERROR_VULKAN;
	}
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to get swapchain images: %d", res);
		return XRT_ERROR_VULKAN;
	}
#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_ANDROID)
	// #2068: the FIFO queue an unpaced producer can fill is this deep — the
	// number the weave->scanout residual is read against. Once per target.
	if (!target->swapchain_depth_logged) {
		target->swapchain_depth_logged = true;
		const char *requested = "";
#ifdef XRT_OS_ANDROID
		// #2629: say which request the debug.dxr.vk_min_images A/B made.
		requested = min_images ? ", requested minImageCount (debug.dxr.vk_min_images=1)"
		                       : ", requested minImageCount+1";
#elif defined(XRT_OS_LINUX_DESKTOP)
		requested =
		    min_images ? ", requested minImageCount (DXR_VK_MIN_IMAGES=1)" : ", requested minImageCount+1";
#endif
		U_LOG_W(
		    "#2068: VK native swapchain — %u images (surface minImageCount %u, maxImageCount %u), "
		    "FIFO, %ux%u%s",
		    target->image_count, caps.minImageCount, caps.maxImageCount, target->width, target->height,
		    requested);
	}
#endif

	// Create image views
	xrt_result_t vres = create_swapchain_views(target);
	if (vres == XRT_SUCCESS) {
		// #602: a new image set. Bumped HERE, not at the call sites, so every
		// rebuild -- resize, the Android surface re-sync (#507), the
		// acquire-side VK_ERROR_OUT_OF_DATE_KHR retry -- reaches the DP through
		// vk_dp_weave_and_present's generation check (notify_target_recreated).
		// The re-sync and acquire paths never bumped it before, and a DP that
		// keys caches on our VkImageView handles (the driver recycles them) then
		// hit stale entries: one swapchain slot weaving into a dead image after
		// every Android background/resume cycle.
		target->generation++;
	}
	return vres;
}

#ifdef XRT_OS_WINDOWS

/*
 *
 * VK -> D3D11 -> DComp transparent present bridge.
 *
 * Win32 Vulkan WSI doesn't expose any path to alpha-correct desktop
 * composition (most ICDs only advertise OPAQUE compositeAlpha). To get real
 * desktop see-through under VK we side-step WSI entirely:
 *   1. Create a D3D11 device (anyone — DXGI factory + DComp don't care which
 *      adapter the VK GPU is on, we'll Copy across them via the system bus).
 *   2. For each ring slot create an ID3D11Texture2D with KMT_BIT shared NT
 *      handle + KEYEDMUTEX. Open the KMT handle in VK via
 *      VK_KHR_external_memory_win32 — OPTIONAL-if-present since #1539, so
 *      dcomp_setup() checks for it and falls back to opaque WSI when absent.
 *   3. Create a flip-model DXGI swapchain via CreateSwapChainForComposition
 *      with PRE_MULTIPLIED alpha. Bind to the HWND through DComp visual+target.
 *   4. Each frame: VK renders into ring[i]'s VkImage. After vkQueueWaitIdle,
 *      D3D11 IDXGIKeyedMutex::AcquireSync(0,0) flushes the writer caches
 *      (per memory feedback_acquiresync_load_bearing.md), CopyResource into
 *      the swapchain back buffer, ReleaseSync, swapchain->Present(1, 0),
 *      dcomp_device->Commit().
 *
 * Ring index is bumped by acquire(); compositor renders into the slot
 * returned by get_current_image(); present() copies that slot.
 *
 */

/*!
 * Release the size-bound half of the bridge: the ring images (imported or,
 * on the #2708 readback route, VK-owned), the shared D3D11 textures and the
 * readback buffers. The caller has drained the GPU (vkDeviceWaitIdle).
 * Leaves the D3D11 device, the swapchain, the DComp binding and the readback
 * command pool / fences alone, so a resize keeps the window bound.
 */
static void
dcomp_release_ring(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;

	for (uint32_t i = 0; i < DCOMP_RING; i++) {
		if (target->dcomp_vk_view[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, target->dcomp_vk_view[i], NULL);
			target->dcomp_vk_view[i] = VK_NULL_HANDLE;
		}
		if (target->dcomp_vk_image[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImage(vk->device, target->dcomp_vk_image[i], NULL);
			target->dcomp_vk_image[i] = VK_NULL_HANDLE;
		}
		if (target->dcomp_vk_memory[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, target->dcomp_vk_memory[i], NULL);
			target->dcomp_vk_memory[i] = VK_NULL_HANDLE;
		}
		if (target->dcomp_shared_mutex[i]) {
			target->dcomp_shared_mutex[i]->Release();
			target->dcomp_shared_mutex[i] = NULL;
		}
		if (target->dcomp_shared_dx[i]) {
			target->dcomp_shared_dx[i]->Release();
			target->dcomp_shared_dx[i] = NULL;
		}
		target->views[i] = VK_NULL_HANDLE;
		target->images[i] = VK_NULL_HANDLE;
	}
	for (uint32_t i = 0; i < DCOMP_RB_RING; i++) {
		if (target->rb_map[i] != NULL) {
			vk->vkUnmapMemory(vk->device, target->rb_buf_mem[i]);
			target->rb_map[i] = NULL;
		}
		if (target->rb_buf[i] != VK_NULL_HANDLE) {
			vk->vkDestroyBuffer(vk->device, target->rb_buf[i], NULL);
			target->rb_buf[i] = VK_NULL_HANDLE;
		}
		if (target->rb_buf_mem[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, target->rb_buf_mem[i], NULL);
			target->rb_buf_mem[i] = VK_NULL_HANDLE;
		}
		// Callers drained the worker first: nothing queued reads these.
		target->rb_w[i] = 0;
		target->rb_h[i] = 0;
	}
	target->image_count = 0;
}

static void
dcomp_rb_drain(struct comp_vk_native_target *target);
static void
dcomp_rb_worker_stop(struct comp_vk_native_target *target);
static bool
dcomp_rb_worker_start(struct comp_vk_native_target *target);
static void
dcomp_rb_wait_image(struct comp_vk_native_target *target, uint32_t idx);

static void
dcomp_destroy(struct comp_vk_native_target *target)
{
	if (target == NULL)
		return;
	struct vk_bundle *vk = target->vk;

	// #2708: the present worker uses the ring, the swapchain and the D3D11
	// context — retire it (it presents what is queued) before any of them go.
	dcomp_rb_worker_stop(target);
	dcomp_release_ring(target);
	for (uint32_t i = 0; i < DCOMP_RB_RING; i++) {
		if (target->rb_fence[i] != VK_NULL_HANDLE) {
			vk->vkDestroyFence(vk->device, target->rb_fence[i], NULL);
			target->rb_fence[i] = VK_NULL_HANDLE;
		}
		target->rb_cmd[i] = VK_NULL_HANDLE; // freed with the pool
	}
	if (target->rb_cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, target->rb_cmd_pool, NULL);
		target->rb_cmd_pool = VK_NULL_HANDLE;
	}
	if (target->dcomp_dcomp_visual) { target->dcomp_dcomp_visual->Release(); target->dcomp_dcomp_visual = NULL; }
	if (target->dcomp_dcomp_target) { target->dcomp_dcomp_target->Release(); target->dcomp_dcomp_target = NULL; }
	if (target->dcomp_dcomp_device) { target->dcomp_dcomp_device->Release(); target->dcomp_dcomp_device = NULL; }
	if (target->dcomp_swapchain)    { target->dcomp_swapchain->Release();    target->dcomp_swapchain = NULL; }
	if (target->dcomp_dx_context)   { target->dcomp_dx_context->Release();   target->dcomp_dx_context = NULL; }
	if (target->dcomp_dx_device)    { target->dcomp_dx_device->Release();    target->dcomp_dx_device = NULL; }
	target->dcomp_active = false;
	target->dcomp_readback = false;
}

// Import a single D3D11 NT-handle-shared texture as a VkImage in the ring.
static bool
dcomp_import_one(struct comp_vk_native_target *target,
                 uint32_t i,
                 ID3D11Texture2D *dx_tex,
                 HANDLE shared_nt,
                 uint32_t w,
                 uint32_t h,
                 VkFormat vk_format)
{
	struct vk_bundle *vk = target->vk;

	VkExternalMemoryImageCreateInfo external_ci = {
	    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
	    .pNext = NULL,
	    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
	};

	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .pNext = &external_ci,
	    .flags = 0,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = vk_format,
	    .extent = {w, h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	             VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
	             VK_IMAGE_USAGE_SAMPLED_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};

	VkResult res = vk->vkCreateImage(vk->device, &image_ci, NULL, &target->dcomp_vk_image[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge: vkCreateImage failed for ring[%u]: %d", i, res);
		return false;
	}

	VkMemoryRequirements requirements = {};
	vk->vkGetImageMemoryRequirements(vk->device, target->dcomp_vk_image[i], &requirements);

	VkImportMemoryWin32HandleInfoKHR import_info = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
	    .pNext = NULL,
	    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
	    .handle = shared_nt,
	};
	VkMemoryDedicatedAllocateInfoKHR dedicated_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR,
	    .pNext = &import_info,
	    .image = target->dcomp_vk_image[i],
	    .buffer = VK_NULL_HANDLE,
	};

	// The handle's legal types, not just the image's (VUID-...-memoryTypeIndex-00645).
	const uint32_t memory_type_index = comp_vk_native_import_memory_type(
	    vk, requirements.memoryTypeBits, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, shared_nt);
	if (memory_type_index == UINT32_MAX) {
		U_LOG_E("DComp bridge: no compatible memory type for ring[%u]", i);
		return false;
	}

	VkMemoryAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .pNext = &dedicated_info,
	    .allocationSize = requirements.size,
	    .memoryTypeIndex = memory_type_index,
	};
	res = vk->vkAllocateMemory(vk->device, &alloc_info, NULL, &target->dcomp_vk_memory[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge: vkAllocateMemory failed for ring[%u]: %d", i, res);
		return false;
	}

	res = vk->vkBindImageMemory(vk->device, target->dcomp_vk_image[i],
	                            target->dcomp_vk_memory[i], 0);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge: vkBindImageMemory failed for ring[%u]: %d", i, res);
		return false;
	}

	VkImageViewCreateInfo view_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = target->dcomp_vk_image[i],
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = vk_format,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	res = vk->vkCreateImageView(vk->device, &view_ci, NULL, &target->dcomp_vk_view[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge: vkCreateImageView failed for ring[%u]: %d", i, res);
		return false;
	}

	// Cache the IDXGIKeyedMutex for the cross-API sync.
	HRESULT hr = dx_tex->QueryInterface(__uuidof(IDXGIKeyedMutex),
	                                     (void **)&target->dcomp_shared_mutex[i]);
	if (FAILED(hr) || target->dcomp_shared_mutex[i] == NULL) {
		U_LOG_E("DComp bridge: QueryInterface(IDXGIKeyedMutex) failed for ring[%u]: 0x%08x", i, hr);
		return false;
	}

	return true;
}

/*
 *
 * #2708 — CPU-readback route.
 *
 * When the driver cannot import the D3D11 shared textures (Adreno X2 on
 * Windows-on-ARM64: vkAllocateMemory -3 for every handle type, VK→D3D open
 * fails, no shareable semaphores, OPAQUE-only compositeAlpha), the bridge
 * keeps its D3D11 premultiplied DComp swapchain on the window and moves the
 * pixels through the CPU instead:
 *   1. the compositor renders + weaves into a VK-owned ring image (same
 *      usage, format and layout contract as the imported one);
 *   2. present records vkCmdCopyImageToBuffer into one of DCOMP_RB_RING
 *      host-visible buffers (cached memory when the device offers it, the
 *      CPU reads every byte) and signals a VkFence;
 *   3. the host waits that fence — this frame's by default, the previous
 *      frame's with DXR_VK_TRANSPARENCY_READBACK_LAG=1 — and
 *      UpdateSubresource()s the bytes into the swapchain back buffer, then
 *      Present + Commit exactly as the zero-copy route does.
 * The bytes are not converted: the ring holds the same premultiplied BGRA
 * the zero-copy route CopyResource()s into the same PREMULTIPLIED swapchain.
 * Measured on Adreno X2-45 (x64 under Prism): +1.9 ms per 1080p frame,
 * +7.8 ms at 4K.
 *
 */

static void
dcomp_rb_announce(const char *reason)
{
	U_LOG_W(
	    "DComp bridge #2708: D3D11 -> VK import unavailable (%s) — CPU-readback route: VK-owned "
	    "ring + vkCmdCopyImageToBuffer into %u host-visible buffers, UpdateSubresource into the "
	    "premultiplied DComp swapchain on a present worker (live per-pixel alpha, no capture lag, "
	    "no host wait on the frame thread; DXR_VK_TRANSPARENCY_READBACK=0 disables)",
	    reason, (unsigned)DCOMP_RB_RING);
}

//! Command pool, command buffers and fences — size-independent, built once.
static bool
dcomp_rb_init_static(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;
	if (target->rb_cmd_pool != VK_NULL_HANDLE) {
		return true;
	}

	VkCommandPoolCreateInfo pool_ci = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
	    .queueFamilyIndex = target->queue_family_index,
	};
	VkResult res = vk->vkCreateCommandPool(vk->device, &pool_ci, NULL, &target->rb_cmd_pool);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkCreateCommandPool failed: %d", res);
		return false;
	}
	VkCommandBufferAllocateInfo cb_ai = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = target->rb_cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = DCOMP_RB_RING,
	};
	res = vk->vkAllocateCommandBuffers(vk->device, &cb_ai, target->rb_cmd);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkAllocateCommandBuffers failed: %d", res);
		return false;
	}
	for (uint32_t i = 0; i < DCOMP_RB_RING; i++) {
		VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		res = vk->vkCreateFence(vk->device, &fci, NULL, &target->rb_fence[i]);
		if (res != VK_SUCCESS) {
			U_LOG_E("DComp bridge #2708: vkCreateFence[%u] failed: %d", i, res);
			return false;
		}
	}
	target->rb_invalidate =
	    (PFN_vkInvalidateMappedMemoryRanges)vk->vkGetDeviceProcAddr(vk->device, "vkInvalidateMappedMemoryRanges");
	target->rb_slot = 0;
	target->rb_stat_t0_ns = 0;
	if (!dcomp_rb_worker_start(target)) {
		U_LOG_E("DComp bridge #2708: could not start the present worker");
		return false;
	}
	return true;
}

//! A plain VK-owned ring image for slot @p i (the readback route's render target).
static bool
dcomp_rb_create_image(struct comp_vk_native_target *target, uint32_t i, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = target->vk;

	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .extent = {w, h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    // Same usage as the imported ring (dcomp_import_one), so nothing
	    // downstream can tell the routes apart.
	    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkResult res = vk->vkCreateImage(vk->device, &image_ci, NULL, &target->dcomp_vk_image[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkCreateImage[%u] failed: %d", i, res);
		return false;
	}
	VkMemoryRequirements req = {};
	vk->vkGetImageMemoryRequirements(vk->device, target->dcomp_vk_image[i], &req);
	uint32_t mti = 0;
	if (!vk_get_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mti) &&
	    !vk_get_memory_type(vk, req.memoryTypeBits, 0, &mti)) {
		U_LOG_E("DComp bridge #2708: no memory type for ring image[%u]", i);
		return false;
	}
	VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = req.size,
	    .memoryTypeIndex = mti,
	};
	res = vk->vkAllocateMemory(vk->device, &ai, NULL, &target->dcomp_vk_memory[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkAllocateMemory(image[%u]) failed: %d", i, res);
		return false;
	}
	res = vk->vkBindImageMemory(vk->device, target->dcomp_vk_image[i], target->dcomp_vk_memory[i], 0);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkBindImageMemory[%u] failed: %d", i, res);
		return false;
	}
	VkImageViewCreateInfo view_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = target->dcomp_vk_image[i],
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	res = vk->vkCreateImageView(vk->device, &view_ci, NULL, &target->dcomp_vk_view[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkCreateImageView[%u] failed: %d", i, res);
		return false;
	}
	return true;
}

//! A persistently mapped host-visible readback buffer for slot @p i.
static bool
dcomp_rb_create_buffer(struct comp_vk_native_target *target, uint32_t i, VkDeviceSize size)
{
	struct vk_bundle *vk = target->vk;

	VkBufferCreateInfo bci = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = size,
	    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	VkResult res = vk->vkCreateBuffer(vk->device, &bci, NULL, &target->rb_buf[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkCreateBuffer[%u] failed: %d", i, res);
		return false;
	}
	VkMemoryRequirements req = {};
	vk->vkGetBufferMemoryRequirements(vk->device, target->rb_buf[i], &req);

	// The CPU reads every byte: cached first. Non-coherent memory needs an
	// invalidate after the fence, so it is only taken when that entry point
	// resolved.
	const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
	const VkMemoryPropertyFlags prefs[3] = {
	    hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	    hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
	    hv | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	};
	uint32_t mti = UINT32_MAX;
	for (uint32_t p = 0; p < 3 && mti == UINT32_MAX; p++) {
		if (p == 1 && target->rb_invalidate == NULL) {
			continue;
		}
		uint32_t t = 0;
		if (vk_get_memory_type(vk, req.memoryTypeBits, prefs[p], &t)) {
			mti = t;
		}
	}
	if (mti == UINT32_MAX) {
		U_LOG_E("DComp bridge #2708: no host-visible memory type for readback buffer[%u]", i);
		return false;
	}
	const VkMemoryPropertyFlags props = vk->device_memory_props.memoryTypes[mti].propertyFlags;
	target->rb_coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

	VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = req.size,
	    .memoryTypeIndex = mti,
	};
	res = vk->vkAllocateMemory(vk->device, &ai, NULL, &target->rb_buf_mem[i]);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkAllocateMemory(buffer[%u], %llu bytes) failed: %d", i,
		        (unsigned long long)req.size, res);
		return false;
	}
	res = vk->vkBindBufferMemory(vk->device, target->rb_buf[i], target->rb_buf_mem[i], 0);
	if (res != VK_SUCCESS) {
		U_LOG_E("DComp bridge #2708: vkBindBufferMemory[%u] failed: %d", i, res);
		return false;
	}
	res = vk->vkMapMemory(vk->device, target->rb_buf_mem[i], 0, VK_WHOLE_SIZE, 0, &target->rb_map[i]);
	if (res != VK_SUCCESS || target->rb_map[i] == NULL) {
		U_LOG_E("DComp bridge #2708: vkMapMemory[%u] failed: %d", i, res);
		target->rb_map[i] = NULL;
		return false;
	}
	if (i == 0) {
		U_LOG_W("DComp bridge #2708: readback buffers %llu bytes each, memory type %u (%s%s)",
		        (unsigned long long)size, mti,
		        (props & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0 ? "cached" : "uncached",
		        target->rb_coherent ? ", coherent" : ", non-coherent + invalidate");
	}
	return true;
}

/*!
 * Build the size-bound ring at @p w x @p h: the imported shared textures, or
 * — when the import is unavailable — the readback route's VK-owned images and
 * host buffers. An import failure on the zero-copy route switches the target
 * to the readback route (unless DXR_VK_TRANSPARENCY_READBACK=0) instead of
 * failing, so the capability is probed by the real import once per target.
 * Publishes the images as the target's own on success.
 */
static bool
dcomp_build_ring(struct comp_vk_native_target *target, uint32_t w, uint32_t h)
{
	if (!target->dcomp_readback) {
		bool ok = true;
		for (uint32_t i = 0; i < DCOMP_RING && ok; i++) {
			D3D11_TEXTURE2D_DESC tdesc = {};
			tdesc.Width = w;
			tdesc.Height = h;
			tdesc.MipLevels = 1;
			tdesc.ArraySize = 1;
			tdesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			tdesc.SampleDesc.Count = 1;
			tdesc.Usage = D3D11_USAGE_DEFAULT;
			tdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			// NT-handle sharing (CreateSharedHandle + VK import via the NT
			// D3D11_TEXTURE bit). The legacy KMT path silently yields a
			// never-updated — hence fully transparent — surface on Intel UHD
			// 30.0.100.x, while the NT path is the one proven to share pixels
			// with that driver (it is what the WGC bg-capture import uses).
			// The keyed mutex is kept: the reader's AcquireSync(0,0) is the
			// cross-API cache barrier (see present()).
			tdesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

			HRESULT hr =
			    target->dcomp_dx_device->CreateTexture2D(&tdesc, NULL, &target->dcomp_shared_dx[i]);
			if (FAILED(hr)) {
				U_LOG_W("DComp bridge: CreateTexture2D[%u] failed: 0x%08x", i, hr);
				ok = false;
				break;
			}

			// NT shared handle for the VK import. Ownership stays here — Vulkan
			// does not adopt NT handles, so it is closed right after the import.
			IDXGIResource1 *dxgi_res = NULL;
			hr = target->dcomp_shared_dx[i]->QueryInterface(__uuidof(IDXGIResource1), (void **)&dxgi_res);
			if (FAILED(hr) || dxgi_res == NULL) {
				U_LOG_W("DComp bridge: QueryInterface(IDXGIResource1)[%u] failed: 0x%08x", i, hr);
				ok = false;
				break;
			}
			HANDLE shared_nt = NULL;
			hr = dxgi_res->CreateSharedHandle(NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
			                                  NULL, &shared_nt);
			dxgi_res->Release();
			if (FAILED(hr) || shared_nt == NULL) {
				U_LOG_W("DComp bridge: CreateSharedHandle[%u] failed: 0x%08x", i, hr);
				ok = false;
				break;
			}

			ok = dcomp_import_one(target, i, target->dcomp_shared_dx[i], shared_nt, w, h,
			                      VK_FORMAT_B8G8R8A8_UNORM);
			CloseHandle(shared_nt);
		}
		if (!ok) {
			dcomp_release_ring(target);
			if (!debug_get_bool_option_vk_transparency_readback()) {
				U_LOG_W(
				    "DComp bridge: shared-texture import failed and DXR_VK_TRANSPARENCY_READBACK=0 — "
				    "falling back to opaque WSI (#2708)");
				return false;
			}
			target->dcomp_readback = true;
			dcomp_rb_announce("D3D11 shared-texture import failed");
		}
	}

	if (target->dcomp_readback) {
		if (!dcomp_rb_init_static(target)) {
			dcomp_release_ring(target);
			return false;
		}
		bool ok = true;
		for (uint32_t i = 0; i < DCOMP_RING && ok; i++) {
			ok = dcomp_rb_create_image(target, i, w, h);
		}
		for (uint32_t i = 0; i < DCOMP_RB_RING && ok; i++) {
			ok = dcomp_rb_create_buffer(target, i, (VkDeviceSize)w * h * 4);
		}
		if (!ok) {
			dcomp_release_ring(target);
			return false;
		}
	}

	// Match the public target fields so the rest of the compositor sees the
	// ring images as if they were swapchain images.
	target->image_count = DCOMP_RING;
	for (uint32_t i = 0; i < DCOMP_RING; i++) {
		target->images[i] = target->dcomp_vk_image[i];
		target->views[i] = target->dcomp_vk_view[i];
	}
	target->images_sampled = true; // both routes create the ring SAMPLED
	target->format = VK_FORMAT_B8G8R8A8_UNORM;
	target->width = w;
	target->height = h;
	target->dcomp_ring_idx = 0;
	target->current_index = 0;
	return true;
}

// Initialize the DComp bridge: D3D11 device, swapchain, DComp visual+target,
// and the ring of KMT-shared textures imported as VkImages. Returns false
// (with a U_LOG_W) if any prerequisite is missing — caller falls back to
// opaque WSI.
// Packed LUID (HighPart<<32 | LowPart) of the VkPhysicalDevice, 0 if unknown.
static uint64_t
vk_device_packed_luid(struct vk_bundle *vk)
{
	if (vk->vkGetPhysicalDeviceProperties2 == NULL) {
		return 0;
	}
	VkPhysicalDeviceIDProperties id_props = {};
	id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
	VkPhysicalDeviceProperties2 props2 = {};
	props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	props2.pNext = &id_props;
	vk->vkGetPhysicalDeviceProperties2(vk->physical_device, &props2);
	if (!id_props.deviceLUIDValid) {
		return 0;
	}
	uint64_t luid = 0;
	memcpy(&luid, id_props.deviceLUID, sizeof(luid));
	return luid;
}

static bool
dcomp_setup(struct comp_vk_native_target *target, HWND hwnd, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = target->vk;

	// #1539: the bridge opens KMT-shared D3D11 textures in VK, which needs
	// VK_KHR_external_memory_win32 — no longer required of every app. Returning
	// false here takes the caller's existing fall-through to the opaque WSI
	// path, so a device without it still renders, just without see-through.
	//
	// #2708: unless the CPU-readback route can carry it instead — that route
	// needs no external-memory extension at all.
	target->dcomp_readback = false;
	if (!vk_has_external_memory_win32(vk)) {
		if (!debug_get_bool_option_vk_transparency_readback()) {
			U_LOG_W(
			    "DComp bridge: VK_KHR_external_memory_win32 not enabled on this VkDevice - "
			    "transparent background unavailable, falling back to opaque WSI");
			return false;
		}
		target->dcomp_readback = true;
		dcomp_rb_announce("VK_KHR_external_memory_win32 not enabled on this VkDevice");
	}

	// The bridge's D3D11 device MUST live on the same adapter as the
	// VkDevice: the ring textures are KMT-shared between the two, and a
	// shared surface does not carry pixels across adapters — on an Optimus
	// box with the VkDevice forced to the iGPU, a default-adapter bridge
	// device silently presents a never-written (fully transparent) surface.
	// Match by LUID; fall back to opaque WSI rather than to a mismatched
	// default device.
	const uint64_t want_luid = vk_device_packed_luid(vk);
	IDXGIAdapter1 *create_adapter = NULL;
	if (want_luid != 0) {
		IDXGIFactory1 *enum_factory = NULL;
		if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&enum_factory))) {
			for (UINT i = 0; enum_factory->EnumAdapters1(i, &create_adapter) != DXGI_ERROR_NOT_FOUND;
			     i++) {
				DXGI_ADAPTER_DESC1 ad = {};
				uint64_t luid = 0;
				if (SUCCEEDED(create_adapter->GetDesc1(&ad))) {
					luid = ((uint64_t)(uint32_t)ad.AdapterLuid.HighPart << 32) |
					       (uint64_t)(uint32_t)ad.AdapterLuid.LowPart;
				}
				if (luid == want_luid) {
					U_LOG_W("DComp bridge: matching VkDevice adapter LUID 0x%016llx (%ls)",
					        (unsigned long long)luid, ad.Description);
					break;
				}
				create_adapter->Release();
				create_adapter = NULL;
			}
			enum_factory->Release();
		}
		if (create_adapter == NULL) {
			if (!target->dcomp_readback) {
				U_LOG_W(
				    "DComp bridge: no DXGI adapter matches VkDevice LUID 0x%016llx — "
				    "falling back to opaque WSI",
				    (unsigned long long)want_luid);
				return false;
			}
			// #2708: the readback route shares nothing between the devices
			// (the bytes cross on the CPU), so any adapter will do.
			U_LOG_W(
			    "DComp bridge #2708: no DXGI adapter matches VkDevice LUID 0x%016llx — "
			    "readback route uses the default D3D11 adapter",
			    (unsigned long long)want_luid);
		}
	} else {
		U_LOG_W("DComp bridge: VkDevice LUID unavailable — using default D3D11 adapter");
	}

	HRESULT hr = D3D11CreateDevice(
	    create_adapter, create_adapter != NULL ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL,
	    D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
	    &target->dcomp_dx_device, NULL, &target->dcomp_dx_context);
	if (create_adapter != NULL) {
		create_adapter->Release();
	}
	if (FAILED(hr) || target->dcomp_dx_device == NULL) {
		U_LOG_W("DComp bridge: D3D11CreateDevice failed: 0x%08x — falling back to opaque WSI", hr);
		return false;
	}

	// Create flip-model swapchain via DXGI factory bound to the D3D11 device.
	IDXGIDevice *dxgi_device = NULL;
	hr = target->dcomp_dx_device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_device);
	if (FAILED(hr) || dxgi_device == NULL) {
		U_LOG_W("DComp bridge: QueryInterface(IDXGIDevice) failed: 0x%08x", hr);
		return false;
	}
	IDXGIAdapter *dxgi_adapter = NULL;
	dxgi_device->GetAdapter(&dxgi_adapter);
	dxgi_device->Release();
	if (dxgi_adapter == NULL) {
		U_LOG_W("DComp bridge: GetAdapter failed");
		return false;
	}
	IDXGIFactory2 *dxgi_factory = NULL;
	hr = dxgi_adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&dxgi_factory);
	dxgi_adapter->Release();
	if (FAILED(hr) || dxgi_factory == NULL) {
		U_LOG_W("DComp bridge: GetParent(IDXGIFactory2) failed: 0x%08x", hr);
		return false;
	}

	// Decoupled presentation (#833): with DXR_PRESENT_OPAQUE=1, present the
	// bridge through an HWND flip-model swapchain instead of DComp. The app's
	// WS_EX_NOREDIRECTIONBITMAP window takes flip-model presents directly and
	// is eligible for Hardware Independent Flip; a DComp visual stays at full
	// Composed: Flip cost regardless of alpha mode (measured), and the VK WSI
	// opaque path presents via a GDI/redirection mechanism NRB windows lack.
	// The transparent look survives via the DP's compose-under-bg.
	const bool present_opaque = debug_get_bool_option_present_opaque();

	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = w;
	desc.Height = h;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = DCOMP_RING;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.AlphaMode = dxr_present_alpha_mode(); // #833: IGNORE when present_opaque
	// #870/#912 — make the bridge swapchain waitable so the VK path can be
	// paced on drivers with no VK_KHR_present_wait (every Intel iGPU).
	// Governor-managed default-ON there (the #850 saturation auto-backoff
	// protects throughput — the reason the earlier opt-in shipped default-off
	// no longer holds); never created when VK's own present_wait exists
	// (nothing should double-pace on NVIDIA) and never when late-weave is
	// globally off.
	const int pacing_mode = dxr_vk_bridge_pacing_mode();
	target->dcomp_pacing_depth = 0;
	if (dxr_late_weave_enabled() && pacing_mode != 0 && target_present_wait_fn(target) == NULL) {
		target->dcomp_pacing_depth =
		    (pacing_mode == DXR_VK_BRIDGE_PACING_GOVERNOR) ? g_lw_gov_vk_bridge.base_latency()
		                                                   : pacing_mode;
		desc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
	}
	target->dcomp_swapchain_flags = desc.Flags;

	if (present_opaque) {
		DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs_desc = {};
		fs_desc.Windowed = TRUE;
		// #2564: DXGI_SCALING_NONE, not the default STRETCH. During a resize
		// drag DWM keeps showing the last presented buffer until a frame of
		// the new size arrives, and STRETCH rescales it to the new window,
		// which rescales the interlace pattern: the 3D breaks up on every
		// drag step, at a steady 60 fps and constant weave timing. NONE shows
		// the stale frame 1:1 from the top-left, still correctly woven.
		// Found on Leia SR's own D3D12 sample (LeiaSR#854) and A/B'd on the
		// panel. HWND chains only: CreateSwapChainForComposition requires
		// STRETCH.
		desc.Scaling = DXGI_SCALING_NONE;
		hr = dxgi_factory->CreateSwapChainForHwnd(target->dcomp_dx_device, hwnd, &desc, &fs_desc,
		                                           NULL, &target->dcomp_swapchain);
		if (SUCCEEDED(hr)) {
			dxgi_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
			U_LOG_W("DXR_PRESENT_OPAQUE: bridge presents via HWND flip-model swapchain "
			        "(no DComp visual, #833)");
		}
	} else {
		hr = dxgi_factory->CreateSwapChainForComposition(target->dcomp_dx_device, &desc, NULL,
		                                                  &target->dcomp_swapchain);
	}
	dxgi_factory->Release();
	if (FAILED(hr) || target->dcomp_swapchain == NULL) {
		U_LOG_W("DComp bridge: swapchain create failed (present_opaque=%d): 0x%08x", (int)present_opaque,
		        hr);
		return false;
	}

	// #870 — pick up the frame-latency waitable. This is the pacing signal for
	// drivers that expose no Vulkan presentation-timing extension (all Intel
	// iGPUs), where VK late-weave would otherwise stay dormant on exactly the
	// adapter that scans out the panel. Best-effort: a failure here just leaves
	// the path unpaced, which is today's behaviour.
	if ((target->dcomp_swapchain_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
		IDXGISwapChain2 *sc2 = NULL;
		if (SUCCEEDED(target->dcomp_swapchain->QueryInterface(__uuidof(IDXGISwapChain2),
		                                                       (void **)&sc2)) &&
		    sc2 != NULL) {
			sc2->SetMaximumFrameLatency((UINT)target->dcomp_pacing_depth);
			target->dcomp_frame_latency_waitable = sc2->GetFrameLatencyWaitableObject();
			sc2->Release();
		}
		U_LOG_W("#870: bridge frame-latency waitable %s (waitable=%p)",
		        target->dcomp_frame_latency_waitable != NULL ? "acquired" : "UNAVAILABLE",
		        target->dcomp_frame_latency_waitable);
	}

	// DComp binding only on the transparent-present path — the opaque path's
	// swapchain is HWND-bound already (#833).
	if (!present_opaque) {
		hr = DCompositionCreateDevice2(NULL, __uuidof(IDCompositionDevice),
		                                (void **)&target->dcomp_dcomp_device);
		if (FAILED(hr) || target->dcomp_dcomp_device == NULL) {
			U_LOG_W("DComp bridge: DCompositionCreateDevice2 failed: 0x%08x", hr);
			return false;
		}
		hr = target->dcomp_dcomp_device->CreateTargetForHwnd(hwnd, /*topmost*/ TRUE,
		                                                      &target->dcomp_dcomp_target);
		if (FAILED(hr) || target->dcomp_dcomp_target == NULL) {
			U_LOG_W("DComp bridge: CreateTargetForHwnd failed: 0x%08x", hr);
			return false;
		}
		hr = target->dcomp_dcomp_device->CreateVisual(&target->dcomp_dcomp_visual);
		if (FAILED(hr) || target->dcomp_dcomp_visual == NULL) {
			U_LOG_W("DComp bridge: CreateVisual failed: 0x%08x", hr);
			return false;
		}
		if (FAILED(target->dcomp_dcomp_visual->SetContent(target->dcomp_swapchain)) ||
		    FAILED(target->dcomp_dcomp_target->SetRoot(target->dcomp_dcomp_visual)) ||
		    FAILED(target->dcomp_dcomp_device->Commit())) {
			U_LOG_W("DComp bridge: visual setup failed");
			return false;
		}
	}

	// Build the size-bound ring: imported shared textures, or the #2708
	// readback route's VK-owned images + host buffers when the import is
	// unavailable (decided here, by the real import, once per target).
	if (!dcomp_build_ring(target, w, h)) {
		return false;
	}
	target->dcomp_active = true;
	// PREMULTIPLIED composition swapchain, unless #833 opaque present.
	target->alpha_capable = !present_opaque;

	U_LOG_W(
	    "DComp bridge active: %ux%u, %u-deep ring, %s, "
	    "PRE_MULTIPLIED + DComp -> HWND",
	    w, h, (unsigned)DCOMP_RING, target->dcomp_readback ? "CPU readback (#2708)" : "NT shared");
	return true;
}

//! Present the back buffer both routes filled, then Commit the DComp binding.
static xrt_result_t
dcomp_present_swap(struct comp_vk_native_target *target)
{
	HRESULT hr = target->dcomp_swapchain->Present(/*SyncInterval*/ 1, /*Flags*/ 0);

	// #870 — probe once whether this swapchain can report scanout truth. On
	// Intel there is no VK presentation-timing extension, so the weave-latency
	// harness has no R number on the very adapter that drives the panel: we
	// cannot currently measure how bad the unpaced case is. DXGI frame
	// statistics on a COMPOSITION swapchain are not guaranteed (DWM may report
	// DXGI_ERROR_FRAME_STATISTICS_DISJOINT or nothing at all), so state
	// plainly which it is rather than assuming — this decides whether #870's
	// measurement half is possible here or has to fall back to estimation.
	{
		static bool stats_probed = false;
		if (!stats_probed && SUCCEEDED(hr)) {
			stats_probed = true;
			DXGI_FRAME_STATISTICS fs = {};
			HRESULT shr = target->dcomp_swapchain->GetFrameStatistics(&fs);
			if (SUCCEEDED(shr)) {
				U_LOG_W("#870: bridge frame statistics USABLE "
				        "(PresentCount=%u SyncQPCTime=%lld) — scanout truth available "
				        "without VK_KHR_present_wait",
				        fs.PresentCount, (long long)fs.SyncQPCTime.QuadPart);
			} else {
				U_LOG_W("#870: bridge frame statistics unavailable (0x%08x) — measurement "
				        "half needs estimation, pacing is unaffected",
				        shr);
			}
		}
	}
	if (FAILED(hr)) {
		U_LOG_E("DComp bridge: Present failed: 0x%08x", hr);
		return XRT_ERROR_VULKAN;
	}
	if (target->dcomp_dcomp_device != NULL) { target->dcomp_dcomp_device->Commit(); }
	return XRT_SUCCESS;
}

// Zero-copy route — submit the just-rendered ring slot to DComp: D3D11
// acquires sync on the shared texture (which flushes VK writer caches per
// feedback_acquiresync_load_bearing.md), CopyResource into the next swapchain
// back buffer, releases sync, Present, Commit.
static xrt_result_t
dcomp_present_shared(struct comp_vk_native_target *target)
{
	uint32_t idx = target->current_index;
	if (idx >= DCOMP_RING || target->dcomp_shared_mutex[idx] == NULL) {
		U_LOG_E("DComp bridge: present called with invalid ring index %u", idx);
		return XRT_ERROR_VULKAN;
	}

	// Acquire (key=0) — also flushes VK writer caches into the shared resource.
	HRESULT hr = target->dcomp_shared_mutex[idx]->AcquireSync(0, INFINITE);
	if (FAILED(hr)) {
		U_LOG_E("DComp bridge: AcquireSync[%u] failed: 0x%08x", idx, hr);
		return XRT_ERROR_VULKAN;
	}

	ID3D11Texture2D *back = NULL;
	hr = target->dcomp_swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
	if (FAILED(hr) || back == NULL) {
		U_LOG_E("DComp bridge: GetBuffer failed: 0x%08x", hr);
		target->dcomp_shared_mutex[idx]->ReleaseSync(0);
		return XRT_ERROR_VULKAN;
	}

	target->dcomp_dx_context->CopyResource(back, target->dcomp_shared_dx[idx]);
	back->Release();

	target->dcomp_shared_mutex[idx]->ReleaseSync(0);

	return dcomp_present_swap(target);
}

/*!
 * #2708 — the readback route's present worker.
 *
 * The frame thread never host-waits the copy of the frame it just rendered:
 * it records + submits the copy (fenced) and hands the slot to this thread,
 * which waits that fence, UpdateSubresource()s the bytes into the DComp back
 * buffer and presents. The window therefore gets each frame as soon as its
 * copy lands (~1-2 ms), with no extra frame of latency and no stall on the
 * thread that weaves the next frame. If the worker falls behind it presents
 * only the NEWEST finished slot (an older one would only add latency).
 *
 * Owns the D3D11 immediate context and the swapchain while the route is
 * active; the frame thread touches them only after dcomp_rb_drain() (resize,
 * destroy).
 */
struct dcomp_rb_worker
{
	std::thread th;
	std::mutex mtx;
	std::condition_variable work_cv; //!< a slot was queued, or stop
	std::condition_variable idle_cv; //!< a batch retired
	std::deque<uint32_t> queue;      //!< submitted slots, oldest first
	bool busy = false;
	bool stop = false;
	//! Submitted and not yet retired by the worker (guards slot reuse).
	bool inflight[DCOMP_RB_RING] = {};
	//! os_monotonic_get_ns() at submit, for the copy-latency INFO.
	uint64_t submit_ns[DCOMP_RB_RING] = {};
	bool error_logged = false;
};

//! Worker side: present the newest slot of a retired batch.
static void
dcomp_rb_present_slot(struct comp_vk_native_target *target, uint32_t p, uint64_t submit_ns)
{
	struct vk_bundle *vk = target->vk;
	if (!target->rb_coherent && target->rb_invalidate != NULL) {
		VkMappedMemoryRange range = {
		    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
		    .memory = target->rb_buf_mem[p],
		    .offset = 0,
		    .size = VK_WHOLE_SIZE,
		};
		target->rb_invalidate(vk->device, 1, &range);
	}
	const uint64_t t1 = os_monotonic_get_ns();

	ID3D11Texture2D *back = NULL;
	HRESULT hr = target->dcomp_swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
	if (FAILED(hr) || back == NULL) {
		U_LOG_E("DComp bridge #2708: GetBuffer failed: 0x%08x", hr);
		return;
	}
	// Same premultiplied BGRA bytes the zero-copy route CopyResource()s. The
	// slot was copied at the current target size (a resize drains first).
	D3D11_BOX box = {0, 0, 0, target->rb_w[p], target->rb_h[p], 1};
	target->dcomp_dx_context->UpdateSubresource(back, 0, &box, target->rb_map[p], target->rb_w[p] * 4, 0);
	back->Release();
	const uint64_t t2 = os_monotonic_get_ns();
	(void)dcomp_present_swap(target);

	// #2708: one INFO per 10 s with the readback cost, never per frame.
	const double copy_ms = (double)(t1 - submit_ns) / 1e6;
	const double up_ms = (double)(t2 - t1) / 1e6;
	if (target->rb_stat_t0_ns == 0) {
		target->rb_stat_t0_ns = t2;
	}
	target->rb_stat_n++;
	target->rb_stat_copy_ms += copy_ms;
	target->rb_stat_upload_ms += up_ms;
	if (copy_ms + up_ms > target->rb_stat_max_ms) {
		target->rb_stat_max_ms = copy_ms + up_ms;
	}
	if (t2 - target->rb_stat_t0_ns >= 10ull * 1000 * 1000 * 1000) {
		const double n = (double)target->rb_stat_n;
		U_LOG_I(
		    "DComp bridge #2708: readback %ux%u over %u presents (%u superseded) — submit->copy landed %.2f "
		    "ms, "
		    "upload %.2f ms, total %.2f ms mean (max %.2f ms), off the frame thread",
		    target->rb_w[p], target->rb_h[p], target->rb_stat_n, target->rb_stat_skipped,
		    target->rb_stat_copy_ms / n, target->rb_stat_upload_ms / n,
		    (target->rb_stat_copy_ms + target->rb_stat_upload_ms) / n, target->rb_stat_max_ms);
		target->rb_stat_t0_ns = t2;
		target->rb_stat_n = 0;
		target->rb_stat_skipped = 0;
		target->rb_stat_copy_ms = 0.0;
		target->rb_stat_upload_ms = 0.0;
		target->rb_stat_max_ms = 0.0;
	}
}

static void
dcomp_rb_worker_main(struct comp_vk_native_target *target)
{
	struct dcomp_rb_worker *w = target->rb_worker;
	struct vk_bundle *vk = target->vk;
	uint32_t batch[DCOMP_RB_RING];
	uint64_t batch_ns[DCOMP_RB_RING];

	std::unique_lock<std::mutex> lk(w->mtx);
	for (;;) {
		w->work_cv.wait(lk, [w] { return w->stop || !w->queue.empty(); });
		if (w->queue.empty()) {
			break; // stop, nothing left
		}
		uint32_t n = 0;
		while (!w->queue.empty() && n < DCOMP_RB_RING) {
			batch[n] = w->queue.front();
			batch_ns[n] = w->submit_ns[batch[n]];
			w->queue.pop_front();
			n++;
		}
		w->busy = true;
		lk.unlock();

		// Retire every slot of the batch (the fence must be waited before the
		// frame thread may reuse it), present only the newest.
		bool ok = true;
		for (uint32_t i = 0; i < n; i++) {
			VkResult res = vk->vkWaitForFences(vk->device, 1, &target->rb_fence[batch[i]], VK_TRUE,
			                                   1000ull * 1000 * 1000);
			if (res != VK_SUCCESS) {
				ok = false;
				if (!w->error_logged) {
					w->error_logged = true;
					U_LOG_E("DComp bridge #2708: readback fence[%u] wait failed: %d (logged once)",
					        batch[i], res);
				}
			}
		}
		if (ok) {
			target->rb_stat_skipped += n - 1;
			dcomp_rb_present_slot(target, batch[n - 1], batch_ns[n - 1]);
		}

		lk.lock();
		for (uint32_t i = 0; i < n; i++) {
			w->inflight[batch[i]] = false;
		}
		w->busy = false;
		w->idle_cv.notify_all();
	}
}

//! Start the worker once per target (the readback route's static half).
static bool
dcomp_rb_worker_start(struct comp_vk_native_target *target)
{
	if (target->rb_worker != NULL) {
		return true;
	}
	target->rb_worker = new (std::nothrow) dcomp_rb_worker();
	if (target->rb_worker == NULL) {
		return false;
	}
	target->rb_worker->th = std::thread(dcomp_rb_worker_main, target);
	return true;
}

//! Frame thread: wait until every queued readback has been presented and retired.
static void
dcomp_rb_drain(struct comp_vk_native_target *target)
{
	struct dcomp_rb_worker *w = target->rb_worker;
	if (w == NULL) {
		return;
	}
	std::unique_lock<std::mutex> lk(w->mtx);
	w->idle_cv.wait(lk, [w] { return w->queue.empty() && !w->busy; });
}

static void
dcomp_rb_worker_stop(struct comp_vk_native_target *target)
{
	struct dcomp_rb_worker *w = target->rb_worker;
	if (w == NULL) {
		return;
	}
	{
		std::lock_guard<std::mutex> lk(w->mtx);
		w->stop = true;
	}
	w->work_cv.notify_all();
	if (w->th.joinable()) {
		w->th.join();
	}
	delete w;
	target->rb_worker = NULL;
}

/*!
 * Frame thread, at acquire: the ring image about to be rendered into must not
 * still be read by an earlier readback copy. The copy may sit on a different
 * VkQueue than the next render (the repaint queue), so queue order alone does
 * not cover it. The copy that last read it is a frame old by now, so this
 * wait is normally already satisfied.
 */
static void
dcomp_rb_wait_image(struct comp_vk_native_target *target, uint32_t idx)
{
	struct vk_bundle *vk = target->vk;
	if (idx >= DCOMP_RING || !target->rb_img_valid[idx]) {
		return;
	}
	const uint32_t s = target->rb_img_slot[idx];
	// Only while the slot still holds that copy: a later submit into the slot
	// (seq moved) means its earlier fence was already retired by the worker.
	if (target->rb_slot_seq[s] == target->rb_img_seq[idx]) {
		(void)vk->vkWaitForFences(vk->device, 1, &target->rb_fence[s], VK_TRUE, 1000ull * 1000 * 1000);
	}
	target->rb_img_valid[idx] = false;
}

/*!
 * #2708 readback route — record + submit the copy of the woven ring image
 * into a host-visible slot and hand the slot to the present worker. Never
 * waits on this frame's copy. @p wait_sem (the ADR-055 chain's present
 * semaphore, or VK_NULL_HANDLE when the caller drained on the host) is waited
 * by the copy, so a chained frame is consumed here exactly as a WSI present
 * would.
 */
static xrt_result_t
dcomp_present_readback(struct comp_vk_native_target *target, VkQueue queue, VkSemaphore wait_sem)
{
	struct vk_bundle *vk = target->vk;
	struct dcomp_rb_worker *w = target->rb_worker;
	const uint32_t idx = target->current_index;
	if (w == NULL || idx >= DCOMP_RING || target->dcomp_vk_image[idx] == VK_NULL_HANDLE ||
	    target->rb_cmd_pool == VK_NULL_HANDLE) {
		U_LOG_E("DComp bridge #2708: present called with invalid ring index %u", idx);
		return XRT_ERROR_VULKAN;
	}
	const uint32_t width = target->width;
	const uint32_t height = target->height;

	// Next slot. Back-pressure only when the worker is a whole ring behind
	// (the slot's previous copy has not been retired yet).
	const uint32_t s = target->rb_slot;
	target->rb_slot = (s + 1) % DCOMP_RB_RING;
	{
		std::unique_lock<std::mutex> lk(w->mtx);
		w->idle_cv.wait(lk, [w, s] { return !w->inflight[s]; });
	}

	VkCommandBuffer cmd = target->rb_cmd[s];
	vk->vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &bi);

	// The compositor hands the ring image over in PRESENT_SRC_KHR, the layout
	// it presents a WSI image in (the DP's weave ends there too).
	VkImageMemoryBarrier to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask =
	        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = target->dcomp_vk_image[idx],
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &to_src);

	// The ring image is window-sized, so this IS the window rect.
	VkBufferImageCopy region = {};
	region.bufferRowLength = 0; // tightly packed: width * 4 bytes per row
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = {width, height, 1};
	vk->vkCmdCopyImageToBuffer(cmd, target->dcomp_vk_image[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                           target->rb_buf[s], 1, &region);

	VkBufferMemoryBarrier to_host = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .buffer = target->rb_buf[s],
	    .offset = 0,
	    .size = VK_WHOLE_SIZE,
	};
	VkImageMemoryBarrier back_to_present = to_src;
	back_to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	back_to_present.dstAccessMask = 0;
	back_to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	back_to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                         VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 1,
	                         &to_host, 1, &back_to_present);
	vk->vkEndCommandBuffer(cmd);

	const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = wait_sem != VK_NULL_HANDLE ? 1u : 0u,
	    .pWaitSemaphores = wait_sem != VK_NULL_HANDLE ? &wait_sem : NULL,
	    .pWaitDstStageMask = wait_sem != VK_NULL_HANDLE ? &wait_stage : NULL,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	vk->vkResetFences(vk->device, 1, &target->rb_fence[s]);
	const uint64_t submit_ns = os_monotonic_get_ns();
	VkResult res = vk->vkQueueSubmit(queue, 1, &si, target->rb_fence[s]);
	if (comp_vk_lost_latch_note(&target->rb_submit_lost, res)) {
		if (target->rb_submit_lost.lost) {
			U_LOG_E("DComp bridge #2708: readback submit failed: %d (%u in a row) - treating the Vulkan "
			        "device as lost",
			        res, target->rb_submit_lost.consecutive_failures);
		} else {
			U_LOG_E("DComp bridge #2708: readback submit failed: %d (further failures in this run are "
			        "not logged)",
			        res);
		}
	}
	if (res != VK_SUCCESS) {
		return XRT_ERROR_VULKAN;
	}
	target->rb_w[s] = width;
	target->rb_h[s] = height;
	target->rb_slot_seq[s]++;
	target->rb_img_slot[idx] = s;
	target->rb_img_seq[idx] = target->rb_slot_seq[s];
	target->rb_img_valid[idx] = true;

	{
		std::lock_guard<std::mutex> lk(w->mtx);
		w->inflight[s] = true;
		w->submit_ns[s] = submit_ns;
		w->queue.push_back(s);
	}
	w->work_cv.notify_one();
	return XRT_SUCCESS;
}

static xrt_result_t
dcomp_present(struct comp_vk_native_target *target, VkQueue queue, VkSemaphore wait_sem)
{
	if (target->dcomp_readback) {
		return dcomp_present_readback(target, queue, wait_sem);
	}
	(void)queue;
	(void)wait_sem;
	return dcomp_present_shared(target);
}

#endif // XRT_OS_WINDOWS


xrt_result_t
comp_vk_native_target_create(struct comp_vk_native_compositor *c,
                              void *hwnd,
                              bool is_wayland,
                              uint32_t width,
                              uint32_t height,
                              bool transparent_background,
                              struct comp_vk_native_target **out_target)
{
	(void)is_wayland; // used only in the XRT_HAVE_WAYLAND Linux branch below
	struct vk_bundle *vk = comp_vk_native_compositor_get_vk(c);
	uint32_t queue_family_index = comp_vk_native_compositor_get_queue_family(c);

	struct comp_vk_native_target *target = U_TYPED_CALLOC(struct comp_vk_native_target);
	if (target == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	target->vk = vk;
	target->hwnd = hwnd;
	target->width = width;
	target->height = height;
#ifdef XRT_OS_ANDROID
	target->last_display_landscape = -1; // unknown until a rect is published (#1074)
	comp_grid_pace_reset(&target->pace); // #2629
	comp_weave_budget_reset(&target->wbudget);
#endif
	target->queue_family_index = queue_family_index;
	target->transparent_background = transparent_background;
#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	target->pt_bits = comp_vk_native_compositor_get_present_timing(c);
#endif
	os_mutex_init(&target->swapchain_mutex);

#ifdef XRT_OS_ANDROID
	// Track the surface we build from + the generation it matches, so the
	// per-frame re-sync can detect surface loss / replacement on resume. #507
	//
	// #1040: hold our OWN reference on it. `hwnd` is the window android_globals
	// published (and still owns); adopting that single reference made a second
	// target in the same process — an xrEndSession→xrBeginSession cycle —
	// release a reference nobody had taken, destroying the native Surface under
	// the live Java Surface (SIGSEGV in Surface.finalize).
	target->android_window = hwnd;
	if (target->android_window != NULL) {
		ANativeWindow_acquire((ANativeWindow *)target->android_window);
	}
	target->surface_lost = false;
	android_globals_get_window_state(NULL, &target->surface_generation, NULL);
#endif

#ifdef XRT_OS_WINDOWS
	// Transparent-background path: VK -> D3D11 KMT shared -> DComp bridge,
	// no WSI swapchain at all. Falls back to opaque WSI on failure.
	if (transparent_background && hwnd != NULL) {
		if (dcomp_setup(target, (HWND)hwnd, width, height)) {
			*out_target = target;
			return XRT_SUCCESS;
		}
		// Setup failed: tear down anything dcomp_setup partially created and
		// fall through to the standard WSI path below (will end up OPAQUE).
		dcomp_destroy(target);
	}

	// Create Win32 surface
	// Note: vkCreateWin32SurfaceKHR is an instance-level function loaded
	// into vk_bundle by vk_get_instance_functions(). Access via vk->vkCreateWin32SurfaceKHR.
	PFN_vkCreateWin32SurfaceKHR pvkCreateWin32SurfaceKHR =
	    (PFN_vkCreateWin32SurfaceKHR)vk->vkGetInstanceProcAddr(vk->instance, "vkCreateWin32SurfaceKHR");
	if (pvkCreateWin32SurfaceKHR == NULL) {
		U_LOG_E("Failed to load vkCreateWin32SurfaceKHR");
		free(target);
		return XRT_ERROR_VULKAN;
	}

	VkWin32SurfaceCreateInfoKHR surface_ci = {
	    .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
	    .hinstance = GetModuleHandle(NULL),
	    .hwnd = (HWND)hwnd,
	};

	VkResult res = pvkCreateWin32SurfaceKHR(vk->instance, &surface_ci, NULL, &target->surface);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to create Win32 surface: %d", res);
		free(target);
		return XRT_ERROR_VULKAN;
	}

	// Check present support
	VkBool32 present_support = VK_FALSE;
	vk->vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical_device,
	                                          queue_family_index,
	                                          target->surface, &present_support);
	if (!present_support) {
		U_LOG_E("Queue family does not support presentation to Win32 surface");
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}
#elif defined(XRT_OS_MACOS)
	// Create Metal surface via VK_EXT_metal_surface
	// hwnd parameter is actually a CAMetalLayer* on macOS
	// Try vk_bundle's pre-loaded function pointer first,
	// fall back to runtime lookup via vkGetInstanceProcAddr
	PFN_vkCreateMetalSurfaceEXT pfnCreateMetalSurface = vk->vkCreateMetalSurfaceEXT;
	if (pfnCreateMetalSurface == NULL) {
		pfnCreateMetalSurface = (PFN_vkCreateMetalSurfaceEXT)
		    vk->vkGetInstanceProcAddr(vk->instance, "vkCreateMetalSurfaceEXT");
	}
	if (pfnCreateMetalSurface == NULL) {
		U_LOG_E("vkCreateMetalSurfaceEXT not available — VK_EXT_metal_surface must be enabled");
		free(target);
		return XRT_ERROR_VULKAN;
	}

	U_LOG_I("Creating Metal surface from CAMetalLayer %p", hwnd);

	VkMetalSurfaceCreateInfoEXT surface_ci = {
	    .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
	    .pLayer = (const CAMetalLayer *)hwnd,
	};

	VkResult res = pfnCreateMetalSurface(vk->instance, &surface_ci, NULL, &target->surface);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to create Metal surface: %d", res);
		free(target);
		return XRT_ERROR_VULKAN;
	}

	// Check present support
	VkBool32 present_support = VK_FALSE;
	vk->vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical_device,
	                                          queue_family_index,
	                                          target->surface, &present_support);
	if (!present_support) {
		U_LOG_E("Queue family does not support presentation to Metal surface");
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}
#elif defined(XRT_OS_ANDROID)
	if (vk->vkCreateAndroidSurfaceKHR == NULL) {
		U_LOG_E("vkCreateAndroidSurfaceKHR not loaded — VK_KHR_android_surface must be enabled");
		free(target);
		return XRT_ERROR_VULKAN;
	}
	if (hwnd == NULL) {
		U_LOG_E("VK native target: ANativeWindow* is NULL on Android");
		free(target);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	VkAndroidSurfaceCreateInfoKHR surface_ci = {
	    .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
	    .pNext = NULL,
	    .flags = 0,
	    .window = (ANativeWindow *)hwnd,
	};

	/*
	 * #1389 belt-and-braces: retry a bounded number of times on
	 * VK_ERROR_NATIVE_WINDOW_IN_USE_KHR.
	 *
	 * The Android loader maps EVERY `native_window_api_connect()` failure onto
	 * that one code, so it does NOT only mean "another VkSurface holds this
	 * window" — it is also what an ANativeWindow whose BufferQueue is being
	 * torn down on the UI thread reports. Both shapes are transient: the losing
	 * side is a teardown already in flight on another thread. A hosted app's
	 * Activity RELAUNCH is where this bites (#1389) — the previous window's
	 * removal is a posted main-thread message, and `xrCreateSession` on the
	 * relaunched Activity's native thread can beat it.
	 *
	 * The real fix is upstream of here (the hosted window is now taken down
	 * synchronously at Activity destroy, and a stale publication can no longer
	 * be adopted by the next session) — this only keeps a lost race from
	 * failing the whole session. Bounded and short: ~5 x 20 ms, then the
	 * original error. Not a loop that can hang session creation.
	 */
	VkResult res = vk->vkCreateAndroidSurfaceKHR(vk->instance, &surface_ci, NULL, &target->surface);
	if (res == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
		const int retries = 5;
		for (int i = 0; i < retries && res == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR; i++) {
			U_LOG_W("Android surface window in use (%d) — retry %d/%d in 20 ms (#1389)", res, i + 1,
			        retries);
			os_nanosleep(20 * 1000 * 1000);
			res = vk->vkCreateAndroidSurfaceKHR(vk->instance, &surface_ci, NULL, &target->surface);
		}
		if (res == VK_SUCCESS) {
			U_LOG_W("Android surface created after retry (#1389)");
		}
	}
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to create Android surface: %d", res);
		free(target);
		return XRT_ERROR_VULKAN;
	}

	/*
	 * Ask the platform to hold the panel at ONE refresh rate.
	 *
	 * The panel is variable-refresh and the platform moves it between 59.86
	 * and 119.71 Hz on interaction — a policy tuned for scroll smoothness,
	 * where more updates are strictly better. A 3D weave wants the opposite:
	 * the eye grades CADENCE STABILITY, and every switch is a discontinuity
	 * in the schedule the weave is phase-locked to. Measured across every
	 * scheduling arm tried on this device, interval CoV sat at ~34%
	 * regardless of what the repaint loop did; the one run that reached panel
	 * rate (59.9 fps) was the one where no switch occurred.
	 *
	 * `debug.dxr.pin_frame_rate` = Hz. Unset or 0 leaves platform policy
	 * alone, which is today's behaviour.
	 *
	 * HONEST LIMIT: setFrameRate is a HINT, not a pin. The platform may
	 * ignore it, and FIXED_SOURCE at 60 can legitimately be served by a
	 * 120 Hz mode showing each frame twice — stable, which is what we
	 * actually want, but it will read as 119.71 in the grid. A hard pin needs
	 * WindowManager.LayoutParams.preferredDisplayModeId on the Java side.
	 * Resolved by dlsym because minSdk is 29 and this is API 30/31.
	 */
	{
		const float want_hz = get_prop_float_local("debug.dxr.pin_frame_rate", 0.0f);
		if (want_hz > 0.0f) {
			void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
			bool applied = false;
			if (lib != NULL) {
				// API 31: lets us say "change modes even if not seamless",
				// which is the whole point — a seamless-only hint is exactly
				// what the platform is already doing.
				using PFN_setRateCS = int32_t (*)(ANativeWindow *, float, int8_t, int8_t);
				PFN_setRateCS with_strategy = (PFN_setRateCS)dlsym(
				    lib, "ANativeWindow_setFrameRateWithChangeStrategy");
				if (with_strategy != NULL) {
					applied = with_strategy((ANativeWindow *)hwnd, want_hz,
					                        1 /*COMPATIBILITY_FIXED_SOURCE*/,
					                        1 /*CHANGE_FRAME_RATE_ALWAYS*/) == 0;
				} else {
					using PFN_setRate = int32_t (*)(ANativeWindow *, float, int8_t);
					PFN_setRate set_rate =
					    (PFN_setRate)dlsym(lib, "ANativeWindow_setFrameRate");
					if (set_rate != NULL) {
						applied = set_rate((ANativeWindow *)hwnd, want_hz,
						                   1 /*COMPATIBILITY_FIXED_SOURCE*/) == 0;
					}
				}
				dlclose(lib);
			}
			U_LOG_W("#902: frame-rate pin requested %.2f Hz — %s "
			        "(debug.dxr.pin_frame_rate; a HINT, verify against the grid's "
			        "measured refresh)",
			        (double)want_hz, applied ? "accepted by the platform" : "NOT applied");
		}
	}

	VkBool32 present_support = VK_FALSE;
	vk->vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical_device,
	                                          queue_family_index,
	                                          target->surface, &present_support);
	if (!present_support) {
		U_LOG_E("Queue family does not support presentation to Android surface");
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}
#elif defined(XRT_OS_LINUX_DESKTOP)
#ifdef XRT_HAVE_WAYLAND
	if (is_wayland) {
		// App-provided Wayland surface (XR_DXR_wayland_surface_binding, WS3b):
		// build a VkWaylandSurfaceKHR from the wl_display* + wl_surface* pair.
		if (hwnd == NULL) {
			U_LOG_E("VK native target: Wayland handle is NULL");
			free(target);
			return XRT_ERROR_DEVICE_CREATION_FAILED;
		}
		const struct comp_vk_native_wayland_handle *wl_handle =
		    (const struct comp_vk_native_wayland_handle *)hwnd;
		PFN_vkCreateWaylandSurfaceKHR pfnCreateWaylandSurface =
		    (PFN_vkCreateWaylandSurfaceKHR)vk->vkGetInstanceProcAddr(vk->instance, "vkCreateWaylandSurfaceKHR");
		if (pfnCreateWaylandSurface == NULL) {
			// The app's VkInstance was created without VK_KHR_wayland_surface.
			// This runtime asks for it on both enable paths (#1561), so the
			// usual causes are: a runtime that predates that (check the
			// "loaded from:" line and this tag), an enable1 app that did not
			// enable every name xrGetVulkanInstanceExtensionsKHR returned, or
			// a Vulkan loader/ICD with no Wayland WSI (enable2 then logs the
			// instance's extension list without it).
			U_LOG_E(
			    "vkCreateWaylandSurfaceKHR not available — the app's VkInstance lacks "
			    "VK_KHR_wayland_surface (runtime %s requests it on vulkan_enable2 and returns it "
			    "from xrGetVulkanInstanceExtensionsKHR on vulkan_enable1; an enable1 app must "
			    "enable every name in that string, and the loader must advertise it)",
			    u_git_tag);
			free(target);
			return XRT_ERROR_VULKAN;
		}
		VkWaylandSurfaceCreateInfoKHR wl_surface_ci = {
		    .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
		    .pNext = NULL,
		    .flags = 0,
		    .display = (struct wl_display *)wl_handle->display,
		    .surface = (struct wl_surface *)wl_handle->surface,
		};
		VkResult wl_res = pfnCreateWaylandSurface(vk->instance, &wl_surface_ci, NULL, &target->surface);
		if (wl_res != VK_SUCCESS) {
			U_LOG_E("Failed to create Wayland surface: %d", wl_res);
			free(target);
			return XRT_ERROR_VULKAN;
		}
		VkBool32 wl_present_support = VK_FALSE;
		vk->vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical_device, queue_family_index, target->surface,
		                                         &wl_present_support);
		if (!wl_present_support) {
			U_LOG_E("Queue family does not support presentation to Wayland surface");
			vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
			free(target);
			return XRT_ERROR_VULKAN;
		}
	} else
#endif
	{
	// hwnd is a struct comp_vk_native_xcb_handle* carrying both the
	// xcb_connection_t* and the xcb_window_t (a single void* can't hold both).
	if (hwnd == NULL) {
		U_LOG_E("VK native target: XCB handle is NULL on Linux");
		free(target);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	const struct comp_vk_native_xcb_handle *xcb_handle =
	    (const struct comp_vk_native_xcb_handle *)hwnd;

	PFN_vkCreateXcbSurfaceKHR pfnCreateXcbSurface = target_xcb_surface_fn(vk);
	const char *surface_kind = "XCB";
	if (pfnCreateXcbSurface != NULL) {
		VkXcbSurfaceCreateInfoKHR surface_ci = {
		    .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
		    .pNext = NULL,
		    .flags = 0,
		    .connection = (xcb_connection_t *)xcb_handle->connection,
		    .window = (xcb_window_t)xcb_handle->window,
		};

		VkResult res = pfnCreateXcbSurface(vk->instance, &surface_ci, NULL, &target->surface);
		if (res != VK_SUCCESS) {
			U_LOG_E("Failed to create XCB surface: %d", res);
			free(target);
			return XRT_ERROR_VULKAN;
		}
	} else {
		// The app's VkInstance has no VK_KHR_xcb_surface. A hosted Windows app
		// running under a translation layer gets a host instance that enables
		// VK_KHR_xlib_surface only. An X11 window id is the same server object
		// to both bindings, so build an Xlib surface over the same window (#2322).
		PFN_vkCreateXlibSurfaceKHR pfnCreateXlibSurface =
		    (PFN_vkCreateXlibSurfaceKHR)vk->vkGetInstanceProcAddr(vk->instance, "vkCreateXlibSurfaceKHR");
		Display *dpy = pfnCreateXlibSurface != NULL ? target_xlib_display() : NULL;
		if (dpy == NULL) {
			U_LOG_E(
			    "vkCreateXcbSurfaceKHR not available — VK_KHR_xcb_surface must be enabled "
			    "(Xlib fallback: vkCreateXlibSurfaceKHR=%p, display=%p)",
			    (void *)pfnCreateXlibSurface, (void *)dpy);
			free(target);
			return XRT_ERROR_VULKAN;
		}
		VkXlibSurfaceCreateInfoKHR xlib_ci = {
		    .sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR,
		    .pNext = NULL,
		    .flags = 0,
		    .dpy = dpy,
		    .window = (Window)xcb_handle->window,
		};
		VkResult xres = pfnCreateXlibSurface(vk->instance, &xlib_ci, NULL, &target->surface);
		if (xres != VK_SUCCESS) {
			U_LOG_E("Failed to create Xlib surface: %d", xres);
			free(target);
			return XRT_ERROR_VULKAN;
		}
		surface_kind = "Xlib";
		U_LOG_W(
		    "VK native target: no VK_KHR_xcb_surface on this instance — created an Xlib surface for window "
		    "0x%x (#2322)",
		    (unsigned)xcb_handle->window);
	}

	VkBool32 present_support = VK_FALSE;
	vk->vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical_device, queue_family_index, target->surface,
		                                 &present_support);
	if (!present_support) {
		U_LOG_E("Queue family does not support presentation to %s surface", surface_kind);
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}
	} // end XCB (non-Wayland) branch
	target_present_feedback_create(target, hwnd, is_wayland);
#else
	U_LOG_E("VK native target: no supported surface type on this platform");
	free(target);
	return XRT_ERROR_DEVICE_CREATION_FAILED;
#endif

	// Create synchronization primitives
	VkSemaphoreCreateInfo sem_ci = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
	};
	VkResult vk_res;
	vk_res = vk->vkCreateSemaphore(vk->device, &sem_ci, NULL, &target->image_available);
	if (vk_res != VK_SUCCESS) {
		U_LOG_E("Failed to create image_available semaphore");
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}
	vk_res = vk->vkCreateSemaphore(vk->device, &sem_ci, NULL, &target->render_finished);
	if (vk_res != VK_SUCCESS) {
		U_LOG_E("Failed to create render_finished semaphore");
		vk->vkDestroySemaphore(vk->device, target->image_available, NULL);
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}

	// Create swapchain
	xrt_result_t xret = create_swapchain(target);
	if (xret != XRT_SUCCESS) {
		vk->vkDestroySemaphore(vk->device, target->render_finished, NULL);
		vk->vkDestroySemaphore(vk->device, target->image_available, NULL);
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		free(target);
		return xret;
	}

	*out_target = target;

	U_LOG_I("Created VK native target: %ux%u, %u images, format %d",
	        target->width, target->height, target->image_count, target->format);

	return XRT_SUCCESS;
}

xrt_result_t
comp_vk_native_target_create_from_surface(struct comp_vk_native_compositor *c,
                                          VkSurfaceKHR surface,
                                          uint32_t width,
                                          uint32_t height,
                                          struct comp_vk_native_target **out_target)
{
	// Direct-scanout path (ST-5539): the window backend already built the
	// display-plane surface (only it has the display/mode/plane context), so we
	// skip per-platform surface creation entirely and reuse the shared
	// semaphore + swapchain tail. The surface is borrowed, not owned — the
	// backend destroys it on its own teardown (external_surface = true).
	struct vk_bundle *vk = comp_vk_native_compositor_get_vk(c);
	uint32_t queue_family_index = comp_vk_native_compositor_get_queue_family(c);

	if (surface == VK_NULL_HANDLE) {
		U_LOG_E("VK native target: NULL surface handed to create_from_surface");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	struct comp_vk_native_target *target = U_TYPED_CALLOC(struct comp_vk_native_target);
	if (target == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	target->vk = vk;
	target->hwnd = NULL;
	target->width = width;
	target->height = height;
#ifdef XRT_OS_ANDROID
	target->last_display_landscape = -1; // unknown until a rect is published (#1074)
	comp_grid_pace_reset(&target->pace); // #2629
	comp_weave_budget_reset(&target->wbudget);
#endif
	target->queue_family_index = queue_family_index;
	target->surface = surface;
	target->external_surface = true;
	os_mutex_init(&target->swapchain_mutex);

	VkBool32 present_support = VK_FALSE;
	vk->vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical_device, queue_family_index, target->surface,
	                                          &present_support);
	if (!present_support) {
		U_LOG_E("Queue family does not support presentation to the direct-scanout surface");
		free(target);
		return XRT_ERROR_VULKAN;
	}

	VkSemaphoreCreateInfo sem_ci = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
	};
	VkResult vk_res = vk->vkCreateSemaphore(vk->device, &sem_ci, NULL, &target->image_available);
	if (vk_res != VK_SUCCESS) {
		U_LOG_E("Failed to create image_available semaphore");
		free(target);
		return XRT_ERROR_VULKAN;
	}
	vk_res = vk->vkCreateSemaphore(vk->device, &sem_ci, NULL, &target->render_finished);
	if (vk_res != VK_SUCCESS) {
		U_LOG_E("Failed to create render_finished semaphore");
		vk->vkDestroySemaphore(vk->device, target->image_available, NULL);
		free(target);
		return XRT_ERROR_VULKAN;
	}

	xrt_result_t xret = create_swapchain(target);
	if (xret != XRT_SUCCESS) {
		vk->vkDestroySemaphore(vk->device, target->render_finished, NULL);
		vk->vkDestroySemaphore(vk->device, target->image_available, NULL);
		free(target);
		return xret;
	}

	*out_target = target;
	U_LOG_I("Created VK native direct-scanout target: %ux%u, %u images, format %d", target->width,
	        target->height, target->image_count, target->format);
	return XRT_SUCCESS;
}

void
comp_vk_native_target_destroy(struct comp_vk_native_target **target_ptr)
{
	if (target_ptr == NULL || *target_ptr == NULL) {
		return;
	}

	struct comp_vk_native_target *target = *target_ptr;
	struct vk_bundle *vk = target->vk;

#ifdef XRT_OS_WINDOWS
	// Stop the harness waiter BEFORE the swapchain goes away — an in-flight
	// vkWaitForPresentKHR on a destroyed swapchain is invalid.
	wl_teardown(target);
#endif

	vk->vkDeviceWaitIdle(vk->device);

#ifdef XRT_OS_LINUX_DESKTOP
	// Before the surface: the protocol objects reference the app's surface /
	// window, and the connection outlives the target (the compositor tears
	// the target down before its window and before the app's own teardown).
	comp_vk_native_present_feedback_destroy(&target->present_fb);
#endif

#ifdef XRT_OS_WINDOWS
	if (target->dcomp_active) {
		dcomp_destroy(target);
		// dcomp_active path doesn't allocate semaphores / surface / swapchain.
		// The repaint thread was joined before we got here (see the destroy
		// order in comp_vk_native_compositor.c), so nothing can be blocked on
		// swapchain_mutex.
		os_mutex_destroy(&target->swapchain_mutex);
		free(target);
		*target_ptr = NULL;
		return;
	}
#endif

	destroy_swapchain_views(target);

	if (target->swapchain != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, target->swapchain, NULL);
	}
	if (target->render_finished != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, target->render_finished, NULL);
	}
	if (target->image_available != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, target->image_available, NULL);
	}
	if (target->surface != VK_NULL_HANDLE && !target->external_surface) {
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
	}

#ifdef XRT_OS_ANDROID
	// Release the ANativeWindow reference aux_android handed us (the one the
	// current VkSurfaceKHR was built from). #507
	if (target->android_window != NULL) {
		ANativeWindow_release((ANativeWindow *)target->android_window);
		target->android_window = NULL;
	}
#endif

	// See the dcomp branch above: the repaint thread is already joined.
	os_mutex_destroy(&target->swapchain_mutex);

	free(target);
	*target_ptr = NULL;
}

enum comp_vk_native_target_surface_state
comp_vk_native_target_sync_surface(struct comp_vk_native_target *target)
{
#ifndef XRT_OS_ANDROID
	(void)target;
	return COMP_VK_NATIVE_TARGET_SURFACE_READY;
#else
	struct vk_bundle *vk = target->vk;

	struct _ANativeWindow *cur_window = NULL;
	uint64_t cur_gen = 0;
	bool cur_valid = false;
	android_globals_get_window_state(&cur_window, &cur_gen, &cur_valid);

	// Surface unchanged since we (re)built — nothing to do here. The HW_XFORM
	// rotation-extent poll still runs in target_acquire for the live surface.
	if (cur_gen == target->surface_generation) {
		return target->surface_lost ? COMP_VK_NATIVE_TARGET_SURFACE_LOST
		                            : COMP_VK_NATIVE_TARGET_SURFACE_READY;
	}

	// The SurfaceView handed us a different surface (or lost it). Idle the GPU
	// and tear the old swapchain + VkSurfaceKHR down before touching the new one
	// — vkDestroySwapchainKHR must precede a new swapchain on the same window,
	// and we must not present to the dead surface.
	vk->vkDeviceWaitIdle(vk->device);
	destroy_swapchain_views(target);
	if (target->swapchain != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, target->swapchain, NULL);
		target->swapchain = VK_NULL_HANDLE;
	}
	if (target->surface != VK_NULL_HANDLE) {
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		target->surface = VK_NULL_HANDLE;
	}
	if (target->android_window != NULL) {
		// Release the reference aux_android handed us for the old window.
		ANativeWindow_release((ANativeWindow *)target->android_window);
		target->android_window = NULL;
	}

	target->surface_generation = cur_gen;

	if (!cur_valid || cur_window == NULL) {
		// Backgrounded: no live surface. Stay torn down; caller skips present so
		// the render thread never blocks on a dead window. #507
		target->surface_lost = true;
		U_LOG_I("Android output surface lost — target torn down (#507)");
		return COMP_VK_NATIVE_TARGET_SURFACE_LOST;
	}

	// Resume: rebuild VkSurfaceKHR + swapchain from the new ANativeWindow.
	// #1040: take our own reference, atomically with the read — `cur_window`
	// above is only safe to compare, a concurrent publish can free it.
	uint64_t acq_gen = 0;
	bool acq_valid = false;
	struct _ANativeWindow *win = android_globals_acquire_window(&acq_gen, &acq_valid);
	if (win == NULL || !acq_valid) {
		if (win != NULL) {
			ANativeWindow_release((ANativeWindow *)win);
		}
		target->surface_lost = true;
		return COMP_VK_NATIVE_TARGET_SURFACE_LOST;
	}
	target->surface_generation = acq_gen;

	VkAndroidSurfaceCreateInfoKHR surface_ci = {
	    .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
	    .pNext = NULL,
	    .flags = 0,
	    .window = (ANativeWindow *)win,
	};
	VkResult res = vk->vkCreateAndroidSurfaceKHR(vk->instance, &surface_ci, NULL, &target->surface);
	if (res != VK_SUCCESS) {
		U_LOG_E("sync_surface: vkCreateAndroidSurfaceKHR failed: %d", res);
		ANativeWindow_release((ANativeWindow *)win);
		target->surface = VK_NULL_HANDLE;
		target->surface_lost = true;
		return COMP_VK_NATIVE_TARGET_SURFACE_LOST;
	}
	target->android_window = (void *)win;

	// Adopt the new surface's current extent (covers a portrait<->landscape flip
	// that happened while backgrounded).
	VkSurfaceCapabilitiesKHR caps;
	if (vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical_device, target->surface, &caps) == VK_SUCCESS &&
	    caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width != 0 &&
	    caps.currentExtent.height != 0) {
		target->width = caps.currentExtent.width;
		target->height = caps.currentExtent.height;
	}

	xrt_result_t xret = create_swapchain(target);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("sync_surface: create_swapchain failed after resume");
		vk->vkDestroySurfaceKHR(vk->instance, target->surface, NULL);
		target->surface = VK_NULL_HANDLE;
		ANativeWindow_release((ANativeWindow *)target->android_window);
		target->android_window = NULL;
		target->surface_lost = true;
		return COMP_VK_NATIVE_TARGET_SURFACE_LOST;
	}

	target->surface_lost = false;
	// create_swapchain bumped target->generation: the DP is told about this
	// image set on the next weave (notify_target_recreated). This path used to
	// be the one rebuild that never bumped it -- see create_swapchain.
	U_LOG_I("Android output surface recreated %ux%u (#507), image set generation %u",
	        target->width, target->height, target->generation);
	return COMP_VK_NATIVE_TARGET_SURFACE_RECREATED;
#endif
}

/*!
 * Late-weave master switch. Product behaviour on every path (measured
 * 96->17 ms VK, 62->17 D3D12, 32->17 D3D11, 29->17 workspace);
 * DXR_LATE_WEAVE=0 opts out for A/B or triage.
 *
 * Lives at top level rather than inside the Windows block because the #902
 * grid tier is the Android substitute for the same lever and consults the same
 * switch — one knob, both mechanisms, so an A/B means the same thing on either
 * platform. Also reads the Android sysprop, since getenv reaches nothing there.
 */
static bool
dxr_late_weave_enabled()
{
	static int enabled = -1;
	if (enabled < 0) {
		enabled = 1;
		// Environment, then the Dashboard's persisted stores (perf-settings
		// Phase 2B); u_setting keeps the environment authoritative.
		char lw_buf[16];
		const char *e = u_setting_get_raw("DXR_LATE_WEAVE", lw_buf, sizeof(lw_buf), nullptr);
		if (e != nullptr && e[0] != '\0') {
			enabled = (e[0] == '0') ? 0 : 1;
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.late_weave", sp) > 0 && sp[0] != '\0') {
				enabled = (sp[0] == '0') ? 0 : 1;
			}
		}
#endif
	}
	return enabled == 1;
}

/*!
 * #868/#902: pump the vblank grid from VK_GOOGLE_display_timing.
 *
 * Sits next to the present_wait probe above because it is the OTHER pacing
 * source, chosen by what the driver offers. Two reads, called after present:
 *
 *  - vkGetRefreshCycleDurationGOOGLE, once per swapchain — the MEASURED panel
 *    period. This is the half the open-loop path guessed at, and guessed wrong:
 *    the repaint loop announces 60 Hz while the platform runs the panel at 120.
 *  - vkGetPastPresentationTimingGOOGLE, every present — where presents ACTUALLY
 *    landed, which anchors the grid's phase.
 *
 * Deliberately best-effort and non-blocking: display timing is an optimisation
 * source, never a correctness dependency. Every failure path here leaves the
 * grid untrusted, and an untrusted grid makes its consumers keep exactly
 * today's behaviour rather than schedule against a fabricated clock.
 */
/*!
 * #902: the measured panel period, or 0 when the grid cannot vouch for one.
 *
 * The 0 is the contract: the repaint loop keeps its existing behaviour rather
 * than pacing against a value this module cannot stand behind. Callers must
 * not substitute their own fallback for a 0 return — that is what the
 * open-loop path already did, and it is what this exists to replace.
 */
/*!
 * #206: the measured weave->scanout residual in ns, or 0 if not yet measured.
 *
 * NOT the same as the grid's time-to-next-vblank, and the difference is the
 * whole point. That projection assumes the frame scans out at the very next
 * vblank — a lower bound that only holds when nothing is queued ahead of it.
 * Measured here at 2.5-3.4 refresh periods, so the projection would be 3x
 * short. A vendor eye predictor fed the short value extrapolates nowhere near
 * far enough, which presents as under-prediction: the image trailing the
 * viewer under motion.
 */
extern "C" uint64_t
comp_vk_native_target_weave_to_scanout_ns(struct comp_vk_native_target *target)
{
	if (target == NULL) {
		return 0;
	}
	return target->residual_ns;
}

extern "C" uint64_t
comp_vk_native_target_forward_scanout_ns(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_LINUX_DESKTOP
	if (target == NULL || !dxr_weave_present_feedback_enabled()) {
		return 0;
	}
	const uint64_t now_ns = os_monotonic_get_ns();
	const int mode = target_fwd_mode();
	target->fwd_all = comp_weave_pf_state_all(&target->fwd, now_ns, now_ns, false, TARGET_FWD_HORIZON_MAX_NS);
	// state_all fills each slot with its own predictor, else the earlier ones'.
	const uint32_t slot =
	    mode == 2 ? COMP_WEAVE_PF_QUEUE : (mode == 1 ? COMP_WEAVE_PF_GRID : COMP_WEAVE_PF_MEDIAN_ONLY);
	const uint64_t stated = target->fwd_all.scanout_ns[slot];
	const uint64_t horizon_ns = stated > now_ns ? stated - now_ns : 0;
	enum comp_weave_pf_source source = COMP_WEAVE_PF_SOURCE_NONE;
	if (horizon_ns != 0) {
		if (mode == 2 && target->fwd_all.queue_used) {
			source = COMP_WEAVE_PF_SOURCE_QUEUE;
		} else if (mode >= 1 && target->fwd_all.scanout_ns[COMP_WEAVE_PF_GRID] !=
		                            target->fwd_all.scanout_ns[COMP_WEAVE_PF_MEDIAN_ONLY]) {
			source = COMP_WEAVE_PF_SOURCE_GRID;
		} else {
			source = COMP_WEAVE_PF_SOURCE_MEDIAN;
		}
		target->fwd_bad = false;
	} else if (!target->fwd_bad && comp_weave_pf_predict(&target->fwd, now_ns) > TARGET_FWD_HORIZON_MAX_NS) {
		target->fwd_bad = true; // good->bad edge only
		U_LOG_W(
		    "#206: forward horizon — every prediction is outside [0, 200] ms; NOT published, the "
		    "measured residual is (a wrong present-time correlation)");
	}
	if (source == COMP_WEAVE_PF_SOURCE_GRID && !target->fwd_grid_logged) {
		target->fwd_grid_logged = true;
		U_LOG_W(
		    "#206: forward horizon — now on the panel's vsync grid (%s): period %.3f ms, deadline offset "
		    "%.2f ms, this weave's target %.2f ms out",
		    target_pt_live(target) ? "present timing" : "wp_presentation", target->fwd.grid.period_ns / 1e6,
		    target->fwd.deadline_ns / 1e6, horizon_ns / 1e6);
	}
	comp_weave_pf_note_publish(&target->fwd, source);
	if (now_ns - target->fwd_last_log_ns > TARGET_FWD_LOG_PERIOD_NS) {
		target->fwd_last_log_ns = now_ns;
		target_fwd_log_summary(target, now_ns, mode);
	}
	// Recorded at the present whatever was stated: the reports need the weave.
	target->fwd_start_ns = now_ns;
	target->fwd_stated_ns = horizon_ns != 0 ? now_ns + horizon_ns : 0;
	target->fwd_pending = true;
	return horizon_ns;
#else
	(void)target;
	return 0;
#endif
}

extern "C" uint64_t
comp_vk_native_target_vblank_period_ns(struct comp_vk_native_target *target)
{
	if (target == NULL) {
		return 0;
	}
	const uint64_t now_ns = os_monotonic_get_ns();
	if (!comp_vblank_grid_trusted(&target->vblank_grid, now_ns)) {
		return 0;
	}
	return target->vblank_grid.period_ns;
}

/*!
 * #206: report the measured weave->scanout residual periodically. This is the
 * number the whole CNSDK horizon question turns on — whether the vendor's
 * hardcoded 40 ms matches what this pipeline actually does — so it is worth
 * saying out loud rather than only exposing through an accessor nobody reads
 * yet. Shared by both grid sources.
 */
static void
target_log_residual(struct comp_vk_native_target *target)
{
	if (dxr_weave_cadence_trace_target() && target->residual_samples > 0 && target->vblank_grid.period_ns != 0) {
		const uint64_t now2 = os_monotonic_get_ns();
		if (now2 - target->residual_last_log_ns > (5ULL * 1000 * 1000 * 1000)) {
			target->residual_last_log_ns = now2;
			// #2068: the window's distribution, not the last sample — an
			// early transient read as the steady state on a panel A/B.
			const double per = (double)target->vblank_grid.period_ns;
			const struct comp_residual_stats st =
			    comp_residual_window_take(&target->residual_win, target->vblank_grid.period_ns);
			// #2119: the present_wait depth governor's state rides along, so
			// one line says whether the residual moved with the depth.
			char gov[512] = "";
#ifdef XRT_OS_LINUX_DESKTOP
			if (target->pw_pace_inited) {
				snprintf(
				    gov, sizeof(gov),
				    " | depth %d (floor %d, slip level %d, %s), lag at 0 outstanding %.2f periods, "
				    "outstanding at last commit %u, drains %u",
				    comp_fb_pace_effective(&target->pw_pace), target->pw_pace.floor,
				    target->pw_pace.depth, target->pw_governing ? "governed" : "fixed",
				    target->pw_lag.ema_ns / per, target->pw_last_outstanding, target->pw_drains);
			}
#endif
#ifdef XRT_OS_ANDROID
			// #2629: what the rate cap and the drain did over the window.
			snprintf(
			    gov, sizeof(gov),
			    " | pacing %s (weaves/vblank AIM %.2f THROUGHPUT %.2f, probes %u) | cap aimed %u late %u "
			    "now %u pushed %u skipped %u, budget %.2f ms, acquire %.2f ms, repaint wait %.2f ms | "
			    "drain floor %.2f periods (%s), threshold %.2f, drains %u",
			    comp_grid_pace_mode_str(target->pace.mode), target->pace.aim_rate, target->pace.thr_rate,
			    target->pace.probes, target->cap_aimed, target->cap_late_sleep, target->cap_now,
			    target->cap_pushed, target->cap_late,
			    target->cap_budget_n ? target->cap_budget_sum_ns / 1e6 / target->cap_budget_n : 0.0,
			    target->cap_acq_n ? target->cap_acq_sum_ns / 1e6 / target->cap_acq_n : 0.0,
			    target->cap_wait_n ? target->cap_wait_sum_ns / 1e6 / target->cap_wait_n : 0.0,
			    target->qdrain.floor_periods, target->qdrain.floor_probed ? "probed" : "passive",
			    comp_queue_drain_threshold(&target->qdrain), target->qdrain.drains_taken);
			target->cap_aimed = target->cap_now = target->cap_pushed = target->cap_late = 0;
			target->cap_late_sleep = 0;
			target->cap_acq_sum_ns = target->cap_wait_sum_ns = target->cap_budget_sum_ns = 0;
			target->cap_acq_n = target->cap_wait_n = target->cap_budget_n = 0;
#endif
			if (st.n != 0) {
				U_LOG_W(
				    "#206: weave->scanout residual over 5 s — n=%llu mean %.2f ms (%.2f periods), "
				    "p50 %.2f ms (%.2f), p95 %.2f ms (%.2f), max %.2f ms (%.2f), >1.5 periods "
				    "%.1f%%%s%s",
				    (unsigned long long)st.n, st.mean_ns / 1e6, st.mean_ns / per, st.p50_ns / 1e6,
				    (double)st.p50_ns / per, st.p95_ns / 1e6, (double)st.p95_ns / per, st.max_ns / 1e6,
				    (double)st.max_ns / per, st.frac_over_1p5 * 100.0,
				    st.truncated ? " (percentiles over the first 2048)" : "", gov);
			}
#ifdef XRT_OS_LINUX_DESKTOP
			if (target->fb_pace_inited) {
				uint64_t waits = 0, slips = 0, sum = 0;
				comp_fb_pace_take_stats(&target->fb_pace, &waits, &slips, &sum);
				U_LOG_W("#2068: feedback pacing — waits %llu, slips %llu, mean wait %.2f ms (latency %d)%s",
				        (unsigned long long)waits, (unsigned long long)slips,
				        waits != 0 ? (double)sum / (double)waits / 1e6 : 0.0, target->fb_pace.depth,
				        target->fb_pace.off ? " [OFF]" : "");
			}
			if (target->lw_lead.base_vblanks != 0) {
				U_LOG_W("#2068: grid late weave — desktop floor %u vblank(s) commit-to-glass; %s lead "
				        "%.2f ms, aimed hits %llu, misses %llu%s",
				        target->lw_lead.base_vblanks,
				        target->lw_lead.initialised ? "compositor" : "not aiming yet,",
				        target->lw_lead.lead_ns / 1e6, (unsigned long long)target->lw_lead.hits,
				        (unsigned long long)target->lw_lead.misses, target->lw_lead.off ? " [OFF]" : "");
			}
#endif
		}
	}
}

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * #902 desktop Linux: stand up the window-system grid source for this target.
 *
 * Only where the driver has NO VK_GOOGLE_display_timing — that path stays the
 * source wherever it exists, and two sources anchoring one grid would only
 * fight over sub-millisecond phase differences. The protocol objects live on
 * the connection the surface belongs to (the app's wl_display / Xlib
 * connection, or the runtime's own XCB connection for a self-created window),
 * on private queues.
 */
static void
target_present_feedback_create(struct comp_vk_native_target *target, void *hwnd, bool is_wayland)
{
	target->pf_zc_state = -1; // not known until presents come back
	const char *e = getenv("DXR_VK_PRESENT_FEEDBACK");
	if (e != nullptr && e[0] == '0') {
		U_LOG_W(
		    "#902: present-feedback feeder — DXR_VK_PRESENT_FEEDBACK=0, off; the vblank grid "
		    "is unfed unless the driver has VK_GOOGLE_display_timing");
		return;
	}
	if (hwnd == nullptr) {
		return;
	}
	if (target->vk->has_GOOGLE_display_timing) {
		U_LOG_W(
		    "#902: present-feedback feeder — not needed, the driver has "
		    "VK_GOOGLE_display_timing (that feeds the vblank grid)");
		return;
	}
	if (is_wayland) {
		const struct comp_vk_native_wayland_handle *wl = (const struct comp_vk_native_wayland_handle *)hwnd;
		target->present_fb = comp_vk_native_present_feedback_create_wayland(wl->display, wl->surface);
	} else {
		const struct comp_vk_native_xcb_handle *xh = (const struct comp_vk_native_xcb_handle *)hwnd;
		target->present_fb = comp_vk_native_present_feedback_create_xcb(xh->connection, xh->window);
	}
}

/*!
 * #2119: the present_wait tier's effective depth (1 until the governor runs).
 */
static int
target_pw_depth(const struct comp_vk_native_target *target)
{
	return target->pw_pace_inited ? comp_fb_pace_effective(&target->pw_pace) : 1;
}

/*!
 * #2119: one WARN per effective-depth change, throttled to one per 2 s with a
 * suppressed count, naming the signal that drove it. A silent depth change
 * would make A/B numbers non-reproducible (the Windows governor's rule).
 */
static void
target_pw_log_change(struct comp_vk_native_target *target, int from, const char *why, uint64_t now_ns)
{
	// Every transition logs: the governor's dwells bound the rate (a lowering
	// needs a whole dwell of slack), and a suppressed outcome line hid the
	// round-3 probe reverts.
	target->pw_depth_changes++;
	(void)now_ns;
	const uint64_t period_ns = target->vblank_grid.period_ns;
	U_LOG_W(
	    "#2119: late-weave depth %d -> %d (%s; commit-to-glass lag at 0 outstanding %.2f ms = %.2f periods, "
	    "floor %d, slip level %d, period %.3f ms, lowering dwell %llu s; change #%u)",
	    from, target_pw_depth(target), why, target->pw_lag.ema_ns / 1e6,
	    period_ns != 0 ? target->pw_lag.ema_ns / (double)period_ns : 0.0, target->pw_lag.depth,
	    target->pw_pace.depth, period_ns / 1e6, (unsigned long long)(target->pw_lag.dwell_ns / 1000000000ULL),
	    target->pw_depth_changes);
}

/*!
 * #2119: feed one commit-to-glass sample to the lag floor (signal a). Inert
 * unless the governor runs (present_wait tier live, no explicit depth,
 * auto-backoff on).
 */
static void
target_pw_note_lag(struct comp_vk_native_target *target, uint64_t lag_ns, uint32_t queued_ahead, uint64_t now_ns)
{
	if (!target->pw_governing || target->present_wait_latched_off) {
		return;
	}
	const uint64_t period_ns = comp_vk_native_target_vblank_period_ns(target);
	if (period_ns == 0) {
		return; // cannot remove our own queue time without a period
	}
	// #2119: only samples committed with 0 of ours outstanding count, and they
	// can only RAISE the floor — how much of a sample taken behind our own
	// queue is queueing is not observable (FIFO withholding vs a pipelined
	// compositor); lowering is the verified probe's job.
	if (comp_lw_lag_on_sample(&target->pw_lag, lag_ns, queued_ahead, period_ns, now_ns)) {
		const int from = target_pw_depth(target);
		if (comp_fb_pace_set_floor(&target->pw_pace, target->pw_lag.depth, now_ns)) {
			target_pw_log_change(target, from, "commit-to-glass lag", now_ns);
		}
	}
}

/*
 * #206 FORWARD horizon on desktop Linux (comp_weave_present_feedback.h, reused
 * unchanged from the present-owner routes): every weave states the vsync it is
 * predicted to hit; each present time that comes back (present timing, else
 * wp_presentation) is reported against it.
 */
//! DXR_WEAVE_PRESENT_FEEDBACK=0: publish the measured residual, as before (Windows' kill switch name).
static bool
dxr_weave_present_feedback_enabled()
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("DXR_WEAVE_PRESENT_FEEDBACK");
		v = (e != nullptr && e[0] == '0') ? 0 : 1;
		if (v == 0) {
			U_LOG_W(
			    "#206: DXR_WEAVE_PRESENT_FEEDBACK=0 — the VK target publishes the measured "
			    "weave->scanout residual of the last frame, not the forward prediction");
		}
	}
	return v == 1;
}

//! Published predictor: grid unless DXR_WEAVE_PF_QUEUE=1 (queue) or DXR_WEAVE_PF_GRID=0 (median), as on Windows.
static int
target_fwd_mode()
{
	static int s_mode = -1; // 0 median, 1 grid, 2 queue
	if (s_mode < 0) {
		const char *q = getenv("DXR_WEAVE_PF_QUEUE");
		const char *g = getenv("DXR_WEAVE_PF_GRID");
		s_mode = (q != nullptr && q[0] == '1') ? 2 : ((g != nullptr && g[0] == '0') ? 0 : 1);
	}
	return s_mode;
}

static bool
target_pt_live(const struct comp_vk_native_target *target)
{
#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	return target->pt_active;
#else
	(void)target;
	return false;
#endif
}

/*!
 * Whether the desktop scans our buffer out directly or composites it, from the
 * presentation feedback flags. A composited surface goes through the
 * desktop's own render pass before scan-out, which can cost it a vblank
 * against a directly scanned one; this says which case a run measured.
 * One WARN per debounced change, INFO after the first few (a window that
 * flaps between the two would otherwise log per change).
 */
#define TARGET_ZC_DEBOUNCE 30
static void
target_note_zero_copy(struct comp_vk_native_target *target, bool zero_copy, const char *kind)
{
	const int now_state = zero_copy ? 1 : 0;
	if (target->pf_zc_state == now_state) {
		target->pf_zc_run = 0;
		return;
	}
	if (++target->pf_zc_run < TARGET_ZC_DEBOUNCE) {
		return;
	}
	target->pf_zc_run = 0;
	target->pf_zc_state = now_state;
	target->pf_zc_changes++;
	const char *what =
	    zero_copy ? "SCANS OUT this surface directly (zero copy" : "COMPOSITES this surface (no zero copy";
	const char *floor =
	    zero_copy ? "no desktop composite pass before scan-out" : "the desktop composites it before scan-out";
	if (target->pf_zc_changes <= 4) {
		U_LOG_W("#2068: %s — the desktop %s, %u presents in a row; change #%u): %s", kind, what,
		        (unsigned)TARGET_ZC_DEBOUNCE, target->pf_zc_changes, floor);
	} else {
		U_LOG_I("#2068: %s — the desktop %s, %u presents in a row; change #%u): %s", kind, what,
		        (unsigned)TARGET_ZC_DEBOUNCE, target->pf_zc_changes, floor);
	}
}

//! One present time for the forward predictor.
static void
target_fwd_report(struct comp_vk_native_target *target, uint64_t fwd_seq, uint64_t present_ns, uint64_t now_ns)
{
	if (fwd_seq == 0 || present_ns == 0 || !dxr_weave_present_feedback_enabled()) {
		return;
	}
	// Read before the report: an accepted report consumes the ring slot.
	const uint64_t started = target->fwd.ring[fwd_seq % COMP_WEAVE_PF_RING].weave_start_ns;
	const enum comp_weave_pf_verdict v = comp_weave_pf_report(&target->fwd, fwd_seq, (int64_t)present_ns, now_ns);
	if (v == COMP_WEAVE_PF_ACCEPTED && !target->fwd_first_logged) {
		target->fwd_first_logged = true;
		U_LOG_W(
		    "#206: forward horizon — first present time accepted (%s): weave->scanout %.2f ms; the DP's "
		    "predicted scanout follows the vsync each weave will hit once the grid is learned "
		    "(DXR_WEAVE_PRESENT_FEEDBACK=0 publishes the measured residual instead)",
		    target_pt_live(target) ? "VK_EXT_present_timing IMAGE_FIRST_PIXEL_OUT"
		                           : comp_vk_native_present_feedback_kind(target->present_fb),
		    (double)(present_ns - started) / 1e6);
	}
}

/*!
 * #867: score the display time xrWaitFrame handed the app for one frame
 * against the time that frame's first pixel really lit (present timing, else
 * wp_presentation). @p display_ns 0 = the frame carried none (a repaint, or no
 * xrWaitFrame before it).
 */
static void
target_la_score(struct comp_vk_native_target *target, uint64_t display_ns, uint64_t present_ns)
{
	if (display_ns == 0 || present_ns == 0) {
		return;
	}
	const int64_t err = (int64_t)present_ns - (int64_t)display_ns;
	if (err < -200LL * 1000 * 1000 || err > 200LL * 1000 * 1000) {
		return; // not the same frame (a correlation gone wrong), not an error sample
	}
	late_weave_display_err_add(&target->la_err, err, target->vblank_grid.period_ns);
}

static void
target_fwd_log_summary(struct comp_vk_native_target *target, uint64_t now_ns, int mode)
{
	const struct comp_weave_pf_stats st = comp_weave_pf_take_stats(&target->fwd, now_ns);
	const struct comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&target->fwd);
	const struct comp_weave_pf_scores sc = comp_weave_pf_take_scores(&target->fwd);
	if (st.accepted == 0 && st.rejected == 0) {
		return;
	}
	const uint64_t stated = g.exact + g.late + g.early;
	const double sp = stated != 0 ? 100.0 / (double)stated : 0.0;
	U_LOG_I(
	    "#206: [vk_native] forward horizon over 5 s (%s) - residual n=%llu median %.2f ms (min %.2f, max "
	    "%.2f, rejected %llu); published (%s) stated minus actual of %llu weaves: exact %.0f%% late %.0f%% "
	    "early %.0f%%, median %+.2f ms, |err| p50 %.2f p95 %.2f max %.2f ms; period %.3f ms, deadline %.2f ms",
	    target_pt_live(target) ? "present timing" : "wp_presentation", (unsigned long long)st.accepted,
	    st.median_ns / 1e6, st.min_ns / 1e6, st.max_ns / 1e6, (unsigned long long)st.rejected,
	    mode == 2 ? "queue" : (mode == 1 ? "grid" : "median"), (unsigned long long)stated, g.exact * sp,
	    g.late * sp, g.early * sp, g.err_median_ms, g.abs_err_p50_ms, g.abs_err_p95_ms, g.abs_err_max_ms,
	    g.period_ns / 1e6, g.deadline_ns / 1e6);
	const struct comp_weave_pf_score *m = &sc.by[COMP_WEAVE_PF_MEDIAN_ONLY];
	const struct comp_weave_pf_score *gr = &sc.by[COMP_WEAVE_PF_GRID];
	const struct comp_weave_pf_score *q = &sc.by[COMP_WEAVE_PF_QUEUE];
	const double fp = sc.frames != 0 ? 100.0 / (double)sc.frames : 0.0;
	U_LOG_I(
	    "#206: [vk_native] predictors over the same %llu weaves, exact/late/early: median %.1f/%.1f/%.1f%% "
	    "grid %.1f/%.1f/%.1f%% queue %.1f/%.1f/%.1f%%",
	    (unsigned long long)sc.frames, m->exact * fp, m->late * fp, m->early * fp, gr->exact * fp, gr->late * fp,
	    gr->early * fp, q->exact * fp, q->late * fp, q->early * fp);
}

#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
/*!
 * Drain VK_EXT_present_timing results: IMAGE_FIRST_PIXEL_OUT per present,
 * converted to CLOCK_MONOTONIC, into the #206 residual and the forward
 * predictor. Non-blocking (results the driver already has).
 */
static void
target_feed_present_timing(struct comp_vk_native_target *target)
{
	if (!target->pt_active || target->swapchain == VK_NULL_HANDLE) {
		return;
	}
	const uint64_t now_ns = os_monotonic_get_ns();
	if (target->pt_domain != VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR && now_ns - target->pt_calib_ns > 1000000000ULL) {
		(void)target_pt_calibrate(target); // keeps the previous offset on failure
	}
	VkPresentStageTimeEXT stages[16][2];
	VkPastPresentationTimingEXT recs[16];
	for (int round = 0; round < 4; round++) {
		for (uint32_t i = 0; i < 16; i++) {
			recs[i] = {};
			recs[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
			recs[i].presentStageCount = 2;
			recs[i].pPresentStages = stages[i];
		}
		VkPastPresentationTimingInfoEXT info = {};
		info.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT;
		info.flags = VK_PAST_PRESENTATION_TIMING_ALLOW_OUT_OF_ORDER_RESULTS_BIT_EXT;
		info.swapchain = target->swapchain;
		VkPastPresentationTimingPropertiesEXT props = {};
		props.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT;
		props.presentationTimingCount = 16;
		props.pPresentationTimings = recs;
		const VkResult r = target->pt_get_past(target->vk->device, &info, &props);
		if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
			return;
		}
		for (uint32_t i = 0; i < props.presentationTimingCount && i < 16; i++) {
			const VkPastPresentationTimingEXT *rec = &recs[i];
			uint64_t t = 0;
			for (uint32_t k = 0; k < rec->presentStageCount && k < 2; k++) {
				if (rec->pPresentStages[k].stage == VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT) {
					t = rec->pPresentStages[k].time;
				}
			}
			if (t == 0) {
				continue; // never reached the panel
			}
			uint64_t present_ns = 0;
			if (rec->timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
				present_ns = t;
			} else if (rec->timeDomain == target->pt_domain && rec->timeDomainId == target->pt_domain_id &&
			           target->pt_offset_valid) {
				present_ns = (uint64_t)((int64_t)t + target->pt_offset_ns);
			} else {
				target->pt_unconverted++;
				continue;
			}
			const uint32_t slot = (uint32_t)(rec->presentId % 16);
			if (rec->presentId == 0 || target->pt_ring[slot].id != rec->presentId) {
				continue;
			}
			target->pt_samples++;
			const uint64_t started = target->pt_ring[slot].weave_start_ns;
			// #206: the weave->scanout residual, now from the driver's own time.
			if (started != 0 && present_ns > started && present_ns - started < 200ULL * 1000 * 1000) {
				target->residual_ns = present_ns - started;
				target->residual_samples++;
				comp_residual_window_add(&target->residual_win, present_ns - started);
				late_weave_r_window_add(&target->la_rwin, present_ns - started); // #867
			}
			target_la_score(target, target->pt_ring[slot].display_ns, present_ns);
			target_fwd_report(target, target->pt_ring[slot].fwd_seq, present_ns, now_ns);
			target->pt_ring[slot].id = 0; // one report per present
		}
		if (r == VK_SUCCESS && props.presentationTimingCount < 16) {
			break;
		}
	}
}
#endif // VK_NATIVE_HAVE_PRESENT_TIMING

/*!
 * #902 desktop Linux: drain the window system's presentation feedback into the
 * vblank grid. Non-blocking (see comp_vk_native_present_feedback_poll); the
 * decisions — vsync only, discards counted, timebase guard, period from the
 * refresh value or the vblank counter — are comp_present_feedback_apply's and
 * unit-tested on the host.
 */
static void
target_feed_present_feedback(struct comp_vk_native_target *target)
{
	const char *kind = comp_vk_native_present_feedback_kind(target->present_fb);
	struct comp_vk_native_present_feedback_event evs[16];
	uint32_t n = 0;
	do {
		n = comp_vk_native_present_feedback_poll(target->present_fb, evs, 16);
		const uint64_t now_ns = os_monotonic_get_ns();
		for (uint32_t i = 0; i < n; i++) {
			const struct comp_present_feedback_sample *s = &evs[i].sample;
			const uint64_t before = target->vblank_grid.period_ns;
			const struct comp_present_feedback_result r =
			    comp_present_feedback_apply(&target->pf_state, &target->vblank_grid, s, now_ns);

			if (r.period_changed) {
				const uint64_t p = target->vblank_grid.period_ns;
				U_LOG_W("#902: %s grid — refresh %.3f ms (%.2f Hz)%s%s", kind, p / 1e6, 1e9 / (double)p,
				        before == 0 ? " [initial]" : " [CHANGED]",
				        r.period_derived ? " (derived from the vblank counter)" : "");
			}
			if (!s->discarded && s->present_ns != 0) {
				target_note_zero_copy(target, s->zero_copy, kind);
			}
			if (r.period_refused && !target->pf_period_refused_logged) {
				target->pf_period_refused_logged = true;
				U_LOG_W("#902: %s reported an implausible refresh (%llu ns) — ignored", kind,
				        (unsigned long long)s->refresh_ns);
			}
			if (r.state_changed) {
				const struct comp_present_feedback *f = &target->pf_state;
				switch (f->state) {
				case COMP_PRESENT_FEEDBACK_STATE_FEEDING:
					U_LOG_W(
					    "#902: %s feed — feeding the vblank grid (vsync'd presents, hw_clock=%d; "
					    "accepted %llu, not-vsync %llu, discarded %llu)",
					    kind, (int)s->hw_clock, (unsigned long long)f->accepted,
					    (unsigned long long)f->not_vsync, (unsigned long long)f->discarded);
					break;
				case COMP_PRESENT_FEEDBACK_STATE_NOT_VSYNC:
					U_LOG_W(
					    "#902: %s feed — presents are NOT vsync'd, ignored; grid not fed "
					    "(accepted %llu, not-vsync %llu)",
					    kind, (unsigned long long)f->accepted, (unsigned long long)f->not_vsync);
					break;
				case COMP_PRESENT_FEEDBACK_STATE_DISCARDING:
					U_LOG_W(
					    "#902: %s feed — every recent present was discarded (window hidden or "
					    "superseded); grid not fed (accepted %llu, discarded %llu)",
					    kind, (unsigned long long)f->accepted, (unsigned long long)f->discarded);
					break;
				case COMP_PRESENT_FEEDBACK_STATE_TIMEBASE_REFUSED:
					U_LOG_W(
					    "#902: %s feed — presentation time %llu is not in os_monotonic (now %llu) "
					    "— DIFFERENT CLOCK, grid refused",
					    kind, (unsigned long long)s->present_ns, (unsigned long long)now_ns);
					break;
				default: break;
				}
			}

			// Resolve the request this sample answers (Wayland; X11 cannot
			// correlate, tag 0).
			const uint64_t tag = evs[i].tag;
			if (tag > target->pf_answered_seq) {
				target->pf_answered_seq = tag; // #2119 outstanding count
			}
			if (tag == 0 || target->pf_ring[tag % 16].seq != tag) {
				continue;
			}
			const uint64_t started = target->pf_ring[tag % 16].weave_start_ns;
			const uint64_t aimed = target->pf_ring[tag % 16].aimed_vblank_ns;

			// #206: the weave->scanout residual. While present timing is live
			// it supplies this (and the forward reports) from the driver's own
			// IMAGE_FIRST_PIXEL_OUT; wp_presentation keeps feeding the grid.
			if (!target_pt_live(target) && r.anchored && started != 0 && s->present_ns > started) {
				const uint64_t res = s->present_ns - started;
				if (res < 200ULL * 1000 * 1000) { // a stalled frame is not a latency
					target->residual_ns = res;
					target->residual_samples++;
					comp_residual_window_add(&target->residual_win, res);
					late_weave_r_window_add(&target->la_rwin, res); // #867
				}
			}
			if (!target_pt_live(target) && !s->discarded && s->vsync && s->present_ns != 0) {
				target_la_score(target, target->pf_ring[tag % 16].display_ns, s->present_ns);
			}
			if (!target_pt_live(target) && !s->discarded && s->vsync && s->present_ns != 0) {
				target_fwd_report(target, target->pf_ring[tag % 16].fwd_seq, s->present_ns, now_ns);
			}

			// #2068: commit-to-glass in vblanks, against the desktop's own
			// floor — un-aimed frames teach the floor and the starting lead,
			// aimed frames that take one vblank more are misses.
			const uint64_t period = target->vblank_grid.period_ns;
			const uint64_t commit = target->pf_ring[tag % 16].commit_ns;
			// #2119: the same commit-to-glass span is the present_wait
			// tier's lag floor — exact here (compositor timestamps).
			if (commit != 0 && !s->discarded && s->present_ns > commit) {
				target->pw_lag_from_feedback = true;
				target_pw_note_lag(target, s->present_ns - commit,
				                   target->pf_ring[tag % 16].queued_ahead, now_ns);
			}
			if (commit != 0 && period != 0 && !s->discarded && s->vsync && s->present_ns != 0) {
				const enum comp_lw_adapt_event e =
				    comp_lw_lead_observe(&target->lw_lead, commit, s->present_ns, aimed != 0, period,
				                         target->weave_cost_ns, 1500ULL * 1000);
				if (e == COMP_LW_ADAPT_RAISED && target->lw_raise_logs < 3) {
					target->lw_raise_logs++;
					U_LOG_W("#902: grid late weave — an aimed frame took %u vblanks commit-to-glass "
					        "(desktop floor %u): compositor lead now %.2f ms (%s)",
					        comp_lw_lead_vblanks(commit, s->present_ns, period, NULL),
					        target->lw_lead.base_vblanks, target->lw_lead.lead_ns / 1e6,
					        target->lw_raise_logs == 3 ? "further changes in the cadence trace"
					                                   : "learning");
				} else if (e == COMP_LW_ADAPT_DISABLED) {
					U_LOG_W("#902: grid late weave OFF for this session — the desktop compositor needs "
					        "%.2f ms of lead + %.2f ms weave + 1.50 ms margin of a %.3f ms period: no "
					        "slack to weave late into (hits %llu, misses %llu)",
					        target->lw_lead.lead_ns / 1e6, target->weave_cost_ns / 1e6, period / 1e6,
					        (unsigned long long)target->lw_lead.hits,
					        (unsigned long long)target->lw_lead.misses);
				}
			}
		}
	} while (n == 16);
	target_log_residual(target);
}
#endif // XRT_OS_LINUX_DESKTOP

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * #2068: the grid-paced late-weave tier is OPT-IN on desktop Linux
 * (DXR_LATE_WEAVE_LINUX_GRID=1).
 *
 * Measured on an Intel box, native enable1 app, window 1:1 on a 60 Hz panel
 * under GNOME: 40.5-43.4 presents/s with the grid tier pacing at the fixed
 * 1.5 ms margin against 52.9-56.7 with DXR_LATE_WEAVE=0 — the compositor
 * latches before the vblank the weave is aimed at, so aimed frames land a
 * refresh late. The adaptive lead (comp_late_weave_adapt.h) is the fix, but it
 * has no panel A/B yet, and the rule is that default behaviour must not lower
 * the present rate. The feeder keeps running either way (the #206 residual,
 * the repaint loop's measured period). The present_wait tier is unaffected:
 * measured at the panel rate on and off (59.2-60.0 vs 59.4-60.0).
 */
/*!
 * #2068 feedback pacing knobs. Default on; DXR_LATE_WEAVE_LINUX_PACE=0 opts out;
 * DXR_LATE_WEAVE_LINUX_PACE_MAX_LATENCY (1..4, default 1) mirrors
 * DXR_LATE_WEAVE_MAX_LATENCY; DXR_LATE_WEAVE_AUTOBACKOFF=0 holds the latency.
 */
static bool
dxr_late_weave_linux_pace()
{
	static int v = -1;
	if (v < 0) {
		// Default ON since the full-screen measurement (see the pacing block
		// in acquire); "0" turns it off.
		const char *e = getenv("DXR_LATE_WEAVE_LINUX_PACE");
		v = (e != nullptr && e[0] == '0') ? 0 : 1;
		if (v == 0) {
			U_LOG_W(
			    "#902: DXR_LATE_WEAVE_LINUX_PACE=0 — feedback pacing off; enable1 weaves run unpaced "
			    "into the FIFO queue");
		}
	}
	return v == 1;
}

//! DXR_LATE_WEAVE_LINUX_PACE was set to 1 (for the log wording only).
static bool
dxr_late_weave_linux_pace_explicit()
{
	const char *e = getenv("DXR_LATE_WEAVE_LINUX_PACE");
	return e != nullptr && e[0] == '1';
}

static int
dxr_late_weave_linux_pace_latency()
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("DXR_LATE_WEAVE_LINUX_PACE_MAX_LATENCY");
		v = (e != nullptr && e[0] != '\0') ? atoi(e) : 1;
	}
	return v;
}

static bool
dxr_late_weave_autobackoff()
{
	const char *e = getenv("DXR_LATE_WEAVE_AUTOBACKOFF");
	return !(e != nullptr && e[0] == '0');
}

static bool
dxr_late_weave_linux_grid_optin()
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("DXR_LATE_WEAVE_LINUX_GRID");
		v = (e != nullptr && e[0] == '1') ? 1 : 0;
	}
	return v == 1;
}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * #2060: resolve vkWaitForPresentKHR once per target (Linux twin of the
 * Windows resolver). NULL when late weave is off, when the app's device did not
 * enable VK_KHR_present_wait, or once the tier latched off because the wait
 * never resolved.
 */
static PFN_vkWaitForPresentKHR
target_present_wait_fn(struct comp_vk_native_target *target)
{
	if (!dxr_late_weave_enabled() || target->present_wait_latched_off) {
		return nullptr;
	}
	if (!target->present_wait_probed) {
		struct vk_bundle *vk = target->vk;
		target->present_wait_probed = true;
		target->present_wait_fn =
		    (PFN_vkWaitForPresentKHR)vk->vkGetDeviceProcAddr(vk->device, "vkWaitForPresentKHR");
		U_LOG_W("#902: VK_KHR_present_wait %s — %s", target->present_wait_fn != nullptr ? "present" : "absent",
		        target->present_wait_fn != nullptr
		            ? "late weave paces on the previous present hitting glass (enable2 apps)"
		            : "late weave uses the measured vblank grid (enable1 apps that did not chain "
		              "presentId/presentWait)");
	}
	return target->present_wait_fn;
}
#endif

#ifdef XRT_OS_ANDROID
/*!
 * #2629: feed one #206 residual sample to the queue drain and log its
 * verdict. Event lines only: a verdict follows a drain, and drains are
 * bounded by the machine's backoff and run cap.
 */
static void
target_queue_drain_on_residual(struct comp_vk_native_target *target, uint32_t present_id, uint64_t r, uint64_t now_ns)
{
	const uint64_t period_ns = target->vblank_grid.period_ns;
	const uint64_t pre = target->qdrain.pre_drain_residual_ns;
	const enum comp_queue_drain_verdict v =
	    comp_queue_drain_on_residual(&target->qdrain, present_id, r, period_ns, now_ns);
	// Verdicts are on minima: the post-settle min of 3 against the pre-drain
	// min of 3 (comp_queue_drain.h).
	const uint64_t post = target->qdrain.post_min_ns;
	const double per = period_ns != 0 ? (double)post / (double)period_ns : 0.0;
	switch (v) {
	case COMP_QD_VERDICT_DRAINED:
		U_LOG_W("#2629: queue drain: drained — post min %.1f ms = %.2f periods (pre min %.1f ms)", post / 1e6,
		        per, pre / 1e6);
		break;
	case COMP_QD_VERDICT_LENIENT:
		U_LOG_W(
		    "#2629: queue drain: drained (no pre-drain residual to compare) — post min %.1f ms = %.2f periods",
		    post / 1e6, per);
		break;
	case COMP_QD_VERDICT_NOT_QUEUE:
		U_LOG_W(
		    "#2629: queue drain: not queue — post min %.1f ms (pre min %.1f ms): floor learned %.2f periods, "
		    "backoff %.0f s",
		    post / 1e6, pre / 1e6, target->qdrain.floor_periods, target->qdrain.applied_backoff_ns / 1e9);
		break;
	case COMP_QD_VERDICT_IMPLAUSIBLE:
		U_LOG_W(
		    "#2629: queue drain: not drained (%.2f periods is not a plausible floor; not learned) — post min "
		    "%.1f ms (pre min %.1f ms), backoff %.0f s",
		    per, post / 1e6, pre / 1e6, target->qdrain.applied_backoff_ns / 1e9);
		break;
	case COMP_QD_VERDICT_CAPPED:
		U_LOG_W(
		    "#2629: queue drain: %d drains in a row without the residual settling (post min %.1f ms = %.2f "
		    "periods) — backoff %.0f s",
		    COMP_QD_MAX_SUCCESS_RUN, post / 1e6, per, target->qdrain.applied_backoff_ns / 1e9);
		break;
	default: break;
	}
}
#endif

static void
target_feed_vblank_grid(struct comp_vk_native_target *target)
{
	struct vk_bundle *vk = target->vk;
	{
		// One-shot: say WHY the grid never populated. A silent bail here is
		// indistinguishable from "the extension works but the panel is idle",
		// which is a slow thing to diagnose from the outside.
		static bool announced = false;
		if (!announced) {
			announced = true;
			U_LOG_W("#902: display-timing feeder — vk=%d has_ext=%d swapchain=%d "
			        "get_past=%d get_refresh=%d",
			        vk != NULL, vk != NULL ? (int)vk->has_GOOGLE_display_timing : -1,
			        target->swapchain != VK_NULL_HANDLE,
			        (vk != NULL && vk->vkGetPastPresentationTimingGOOGLE != NULL),
			        (vk != NULL && vk->vkGetRefreshCycleDurationGOOGLE != NULL));
		}
	}
#ifdef XRT_OS_LINUX_DESKTOP
#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	// True present times first: the residual and forward reports it supplies
	// are read below by nobody else, and the grid feed is unaffected.
	target_feed_present_timing(target);
#endif
	// Created only where the driver has no display timing, so it is the
	// grid's sole source whenever it exists.
	if (target->present_fb != NULL) {
		target_feed_present_feedback(target);
		return;
	}
#endif
	if (vk == NULL || !vk->has_GOOGLE_display_timing || target->swapchain == VK_NULL_HANDLE) {
		return;
	}

	/*
	 * Re-probe the period PERIODICALLY, not once.
	 *
	 * The first version asked once per swapchain on the reasoning that the
	 * period cannot change without a recreate. That is wrong on this hardware:
	 * the panel is variable-refresh and the platform moves it between 60 and
	 * 120 on interaction, with no swapchain recreate involved. A once-only
	 * probe would latch whichever rate happened to be live at startup — and
	 * since the boost is touch-triggered, launching the app is exactly the
	 * moment most likely to sample the WRONG one.
	 *
	 * Every ~500 ms: far cheaper than a frame, and fast enough that a stale
	 * period cannot survive long enough to matter.
	 */
	const uint64_t probe_now_ns = os_monotonic_get_ns();
	const bool due = !target->refresh_cycle_probed ||
	                 (probe_now_ns - target->refresh_last_probe_ns) > (500ULL * 1000 * 1000);
	if (due && vk->vkGetRefreshCycleDurationGOOGLE != NULL) {
		target->refresh_cycle_probed = true;
		target->refresh_last_probe_ns = probe_now_ns;
		VkRefreshCycleDurationGOOGLE rc = {};
		if (vk->vkGetRefreshCycleDurationGOOGLE(vk->device, target->swapchain, &rc) == VK_SUCCESS) {
			const uint64_t prev = target->vblank_grid.period_ns;
			if (comp_vblank_grid_set_period(&target->vblank_grid, rc.refreshDuration)) {
				// Only on a CHANGE: this now runs twice a second, and a
				// per-probe line would bury the thing worth seeing, which is
				// the panel actually moving between rates.
				if (prev != target->vblank_grid.period_ns) {
					U_LOG_W("#902: display-timing grid — refresh %.3f ms (%.2f Hz)%s",
					        rc.refreshDuration / 1e6, 1e9 / (double)rc.refreshDuration,
					        prev == 0 ? " [initial]" : " [CHANGED]");
#ifdef XRT_OS_ANDROID
					// #2629: a slower panel means the tier wove at the old,
					// faster cadence until now and filled the FIFO queue.
					// The previous aim is on the old grid.
					target->lw_last_shown_vblank_ns = 0;
					if (prev != 0 && dxr_queue_drain_enabled()) {
						comp_queue_drain_on_period_change(
						    &target->qdrain, prev, target->vblank_grid.period_ns, probe_now_ns);
						target->qdrain.absolute_only = false; // pacing returns to AIM
					}
					// #2629: a new rate re-probes AIM; the weave cost of the old
					// rate says little about the new one's deadline.
					if (prev != 0 &&
					    comp_grid_pace_on_period_change(&target->pace) == COMP_PACE_EV_RESET_AIM) {
						U_LOG_W(
						    "#2629: grid pacing THROUGHPUT -> AIM (refresh period changed)");
					}
					comp_weave_budget_reset(&target->wbudget);
#endif
				}
			} else {
				U_LOG_W("#902: display-timing reported an implausible refresh "
				        "duration (%llu ns) — grid stays untrusted",
				        (unsigned long long)rc.refreshDuration);
			}
		}
	}

	if (vk->vkGetPastPresentationTimingGOOGLE == NULL) {
		return;
	}

	// Ask for the count first rather than guessing a fixed size, which would
	// silently truncate on a driver that batches more than expected.
	uint32_t count = 0;
	if (vk->vkGetPastPresentationTimingGOOGLE(vk->device, target->swapchain, &count, NULL) !=
	        VK_SUCCESS ||
	    count == 0) {
		return;
	}
	if (count > 16) {
		count = 16;
	}
	VkPastPresentationTimingGOOGLE timings[16] = {};
	if (vk->vkGetPastPresentationTimingGOOGLE(vk->device, target->swapchain, &count, timings) !=
	    VK_SUCCESS) {
		return;
	}

	/*
	 * TIMEBASE GUARD. The grid projects forward from these timestamps using
	 * os_monotonic_get_ns() as "now", which is only meaningful if the driver
	 * reports actualPresentTime in the SAME clock. The spec ties it to
	 * VkPresentTimeGOOGLE::desiredPresentTime, CLOCK_MONOTONIC on Android — but
	 * a driver reporting in another domain would leave the grid looking
	 * perfectly trusted and being entirely wrong, projecting vblanks into a
	 * clock nobody else uses. That is the single failure this module cannot
	 * detect on its own, so check it once, out loud, and refuse the feed
	 * rather than schedule against a clock we do not share.
	 */
	const uint64_t now_ns = os_monotonic_get_ns();
	if (!target->timebase_checked && count > 0 && timings[count - 1].actualPresentTime != 0) {
		target->timebase_checked = true;
		const uint64_t t = timings[count - 1].actualPresentTime;
		const int64_t delta_ms = ((int64_t)t - (int64_t)now_ns) / 1000000;
		// A present that already happened sits slightly BEHIND now. Anything
		// beyond a second either way is a different clock, not jitter.
		target->timebase_ok = (delta_ms > -1000 && delta_ms < 1000);
		U_LOG_W("#902: display-timing timebase check — actualPresentTime %llu vs "
		        "os_monotonic %llu (delta %lld ms) => %s",
		        (unsigned long long)t, (unsigned long long)now_ns, (long long)delta_ms,
		        target->timebase_ok ? "SAME CLOCK, grid usable"
		                            : "DIFFERENT CLOCK — grid refused");
	}
	if (target->timebase_checked && !target->timebase_ok) {
		return;
	}

	// Records can arrive out of order; observe() only ever moves the anchor
	// forward, so feeding them in whatever order the driver returns is safe.
	for (uint32_t i = 0; i < count; i++) {
		comp_vblank_grid_observe(&target->vblank_grid, timings[i].actualPresentTime);

		// #206: resolve this record against the weave that produced it.
		const uint32_t slot = timings[i].presentID % 16;
		if (target->residual_ring[slot].id != timings[i].presentID) {
			continue; // ring wrapped past it; not an error, just too old
		}
		const uint64_t started = target->residual_ring[slot].weave_start_ns;
		if (started == 0 || timings[i].actualPresentTime <= started) {
			continue;
		}
		const uint64_t r = timings[i].actualPresentTime - started;
		if (r > 200ULL * 1000 * 1000) {
			continue; // a stalled frame is not a latency measurement
		}
		/*
		 * The LAST MEASURED sample, per frame — not a high-water.
		 *
		 * This previously kept a high-water with slow decay, on the reasoning
		 * that under-predicting produces visible judder so the estimate should
		 * lean pessimistic. That reasoning is correct for a WEAVE BUDGET
		 * (reserving too much time is safe; missing a deadline is not) and
		 * WRONG for a PREDICTION HORIZON, where the asymmetry runs the other
		 * way: over-predicting extrapolates the head past where it actually
		 * goes and overshoots at every turnaround, which reads as a hard 3D
		 * break, while under-predicting merely lags and reads as softness.
		 *
		 * Measured, not assumed. With the true horizon fixed at 35 ms and the
		 * value FED to the predictor swept, over a labelled capture set (171
		 * turnaround + 26 onset events, both light levels), turnaround p90:
		 *
		 *     fed 25 ms (-10)  0.096      fed 35 ms (truth)  0.073
		 *     fed 45 ms (+10)  0.109      fed 50 ms (+15)    0.139
		 *
		 * The minimum sits at the truth, and a +10 ms error costs ~13% more
		 * than a -10 ms one. Rest jitter also rises monotonically with the fed
		 * value (0.777 -> 0.921 across the sweep), so an inflated horizon costs
		 * even when nothing is moving. A high-water is biased in the expensive
		 * direction by construction.
		 *
		 * Deliberately unsmoothed: the residual is bimodal on GPU governor
		 * state (p50 42.9 ms vs 29.1 ms) and shifts mid-session, so an average
		 * over a window spanning a governor change is a number that was never
		 * true at any instant.
		 */
		target->residual_ns = r;
		target->residual_samples++;
		comp_residual_window_add(&target->residual_win, r);
#ifdef XRT_OS_LINUX_DESKTOP
		late_weave_r_window_add(&target->la_rwin, r); // #867 (a driver with display timing)
#endif
#ifdef XRT_OS_ANDROID
		if (dxr_queue_drain_enabled()) {
			target_queue_drain_on_residual(target, timings[i].presentID, r, now_ns);
		}
#endif
	}

	target_log_residual(target);
}

#ifdef XRT_OS_WINDOWS
/*
 * Lazily create the harness on first present (env-gated). Returns nullptr
 * when disabled or when vkWaitForPresentKHR is unavailable on this device
 * (extension/feature not enabled by the app).
 */
/*
 * Resolve vkWaitForPresentKHR once per target. Non-null only when the app
 * enabled the present_id/present_wait features at device creation.
 */
static PFN_vkWaitForPresentKHR
target_present_wait_fn(struct comp_vk_native_target *target)
{
	if (!target->present_wait_probed) {
		struct vk_bundle *vk = target->vk;
		target->present_wait_fn =
		    (PFN_vkWaitForPresentKHR)vk->vkGetDeviceProcAddr(vk->device, "vkWaitForPresentKHR");
		target->present_wait_probed = true;
		if (target->present_wait_fn == nullptr && (dxr_late_weave_enabled() || getenv("DXR_WEAVE_LATENCY_CSV"))) {
			U_LOG_W("vkWaitForPresentKHR unavailable (app did not enable "
			        "VK_KHR_present_wait) — late-weave pacing/harness dormant");
		}
	}
	return target->present_wait_fn;
}



static struct wl_harness *
wl_get(struct comp_vk_native_target *target)
{
	static int probed = -1; // process-wide env probe
	if (probed == 0) {
		return nullptr;
	}
	if (target->wl != nullptr) {
		return target->wl;
	}
	const char *prefix = getenv("DXR_WEAVE_LATENCY_CSV");
	if (probed < 0) {
		probed = (prefix != nullptr && prefix[0] != '\0') ? 1 : 0;
		if (probed == 0) {
			return nullptr;
		}
	}

	if (target_present_wait_fn(target) == nullptr) {
		probed = 0;
		return nullptr;
	}

	char path[512];
	snprintf(path, sizeof(path), "%s.vknative.csv", prefix);
	FILE *f = fopen(path, "a");
	if (f == nullptr) {
		probed = 0;
		return nullptr;
	}

	auto *wl = new wl_harness();
	wl->f = f;
	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	fprintf(f, "H,%lld\n", (long long)freq.QuadPart);

	// Waiter: timestamps each present id hitting glass. 100 ms wait slices so
	// teardown/recreate never blocks long on an in-flight wait.
	PFN_vkWaitForPresentKHR wait_fn = target->present_wait_fn;
	wl->waiter = std::thread([target, wl, wait_fn]() {
		struct vk_bundle *vk = target->vk;
		for (;;) {
			uint64_t id = 0;
			{
				std::unique_lock<std::mutex> lock(wl->mtx);
				wl->cv.wait(lock, [wl]() { return wl->stop || !wl->ids.empty(); });
				if (wl->stop) {
					return;
				}
				id = wl->ids.front();
				wl->ids.pop_front();
			}
			for (int i = 0; i < 20; i++) { // ≤2 s per id, sliced
				// Same lifetime guard as comp_vk_native_target_repaint_pace:
				// this thread has no compositor lock either, and a resize can
				// null target->swapchain underneath it. Held per slice only —
				// wl_teardown joins this thread and must never be called with
				// swapchain_mutex held.
				os_mutex_lock(&target->swapchain_mutex);
				if (target->recreate_pending || target->swapchain == VK_NULL_HANDLE) {
					os_mutex_unlock(&target->swapchain_mutex);
					break;
				}
				VkResult r = wait_fn(vk->device, target->swapchain, id, 100ull * 1000 * 1000);
				os_mutex_unlock(&target->swapchain_mutex);
				if (r == VK_TIMEOUT && !wl->stop) {
					continue;
				}
				if (r == VK_SUCCESS) {
					LARGE_INTEGER now;
					QueryPerformanceCounter(&now);
					std::lock_guard<std::mutex> lock(wl->mtx);
					fprintf(wl->f, "S,%llu,0,0,%llu,%llu\n", (unsigned long long)id,
					        (unsigned long long)now.QuadPart, (unsigned long long)now.QuadPart);
					fflush(wl->f);
				}
				break;
			}
		}
	});

	target->wl = wl;
	// #1044: the DComp bridge never presents through the VK swapchain the
	// waiter watches (present dispatches to dcomp_present before the F-row
	// writer), so on that path this CSV gets a header and nothing else. The
	// bridge is set up in target_create, before any mark/present can reach
	// this first wl_get, so dcomp_active is already settled here — one-shot
	// by construction (wl_get creates the harness once per target). Never
	// claim "active" on that path: the first line is the one a log reader
	// takes as the verdict (measured — the avatar dGPU ladder read the old
	// "active" line as a working instrument over an empty CSV).
	if (target->dcomp_active) {
		U_LOG_W(
		    "Weave-latency harness: ARMED-DORMANT — DComp-bridge presentation "
		    "never reaches the VK swapchain the waiter watches; %s will "
		    "contain a header and NO rows (#1044). Use DXR_FRAME_WITNESS=1 "
		    "for rate counters on this path.",
		    path);
	} else {
		U_LOG_W("Weave-latency harness: VK present_wait scanout timing active (%s)", path);
	}
	return wl;
}



static void
wl_teardown(struct comp_vk_native_target *target)
{
	struct wl_harness *wl = target->wl;
	if (wl == nullptr) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(wl->mtx);
		wl->stop = true;
	}
	wl->cv.notify_all();
	if (wl->waiter.joinable()) {
		wl->waiter.join();
	}
	// #1044: an armed harness that measured nothing must say so — a silent
	// header-only CSV reads as "no latency problem" instead of "cannot
	// measure on this presentation path".
	if (wl->rows_written == 0) {
		U_LOG_W(
		    "Weave-latency harness: armed but wrote zero F rows — this "
		    "presentation path cannot measure scanout (#1044)");
	}
	fclose(wl->f);
	delete wl;
	target->wl = nullptr;
}
#endif // XRT_OS_WINDOWS

void
comp_vk_native_target_weave_mark_repaint(struct comp_vk_native_target *target, bool mode_3d)
{
	g_frame_witness_vk.count_weave(true, mode_3d);
#ifdef XRT_OS_WINDOWS
	/*
	 * Deliberately NOT the app-frame mark. A repaint updates only
	 * weave_mark_qpc (so the harness can still timestamp this weave's own
	 * scanout) and leaves last_mark_qpc, wait_frame_qpc, interval_ema_ns and
	 * wait_to_weave_ema_ns alone — those describe the APP's cadence, and a
	 * repaint is not an app frame.
	 */
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	target->weave_mark_qpc = (uint64_t)now.QuadPart;
	struct wl_harness *wl = wl_get(target);
	if (wl != nullptr) {
		wl->pending_weave_qpc = (uint64_t)now.QuadPart;
		wl->pending_repaint = true; // #1048: this weave is a repaint — tag its F row
	}
	// #912/#868 interplay: this repaint's present will release a bridge
	// waitable token nobody waits for; the app's next acquire drains it.
	g_vk_repaint_presents_since_app.fetch_add(1, std::memory_order_relaxed);
	// #1339 on the VK bridge (#2708): stamp the repaint for the bridge
	// governor too, as the D3D11 target does. Without it an app that slows
	// down while repaints keep the weave at panel rate (no viewer, SR
	// services restarting) reads as saturation: the bridge escalated to depth
	// 4 and stayed there for two hours on the Adreno box, ~3 frames of queue
	// in front of every repaint. With it the governor holds the base depth
	// while repaints flow and walks an escalation back one level per mark.
	g_lw_gov_vk_bridge.note_repaint((uint64_t)now.QuadPart);
#else
	(void)target;
#endif
}

void
comp_vk_native_target_repaint_pace(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_WINDOWS
	/*
	 * Scanout-only pacing. See the header for why this must never wait on an
	 * acquire/frame-latency token. When present_wait is unavailable (Intel
	 * iGPUs expose no VK present-timing extensions) there is nothing to wait
	 * on and the repaint thread's own sleep does the pacing.
	 */
	PFN_vkWaitForPresentKHR wait_fn = target_present_wait_fn(target);
	if (wait_fn == nullptr || target->last_present_id == 0) {
		return;
	}

	/*
	 * SLICED, and under swapchain_mutex — this is the fullscreen-crash site.
	 *
	 * This runs on the repaint thread WITHOUT the compositor lock (by design:
	 * see the header). A window resize on the app thread nulls
	 * target->swapchain inside comp_vk_native_target_resize, and a single
	 * 100 ms wait straddling that gave the ICD a VK_NULL_HANDLE swapchain →
	 * SRW lock on null → hard process death. Fullscreen is simply the resize
	 * that always lands mid-pace.
	 *
	 * The mutex alone would be correct but would make a recreate wait out the
	 * whole 100 ms. Slicing keeps the total budget identical while bounding
	 * how long a recreate can be held off to ONE slice — the same trade the
	 * harness waiter already makes (see wl_setup).
	 */
	const uint64_t total_ns = 100ull * 1000 * 1000;
	const uint64_t slice_ns = 12ull * 1000 * 1000;
	for (uint64_t waited_ns = 0; waited_ns < total_ns; waited_ns += slice_ns) {
		os_mutex_lock(&target->swapchain_mutex);
		// Re-read under the lock every slice: a recreate between slices
		// replaces the handle, and the id sequence restarts at 0 with it.
		if (target->recreate_pending || target->swapchain == VK_NULL_HANDLE ||
		    target->last_present_id == 0) {
			os_mutex_unlock(&target->swapchain_mutex);
			return;
		}
		VkResult wres =
		    wait_fn(target->vk->device, target->swapchain, target->last_present_id, slice_ns);
		os_mutex_unlock(&target->swapchain_mutex);
		if (wres != VK_TIMEOUT) {
			break; // presented (or the swapchain went out of date) — stop waiting
		}
	}

	/*
	 * LATE-weave, not early-weave.
	 *
	 * The wait above returns just after the PREVIOUS frame hit glass, which is
	 * the START of a refresh period — weaving there would sample the eyes a
	 * whole period before the pixels are actually scanned out, i.e. the
	 * staleness this feature exists to remove.
	 *
	 * The next scanout is one period away, and `measured_r_ns` is how long a
	 * weave takes to reach glass. So the last safe moment to begin is
	 * period - R. Sleeping that much converts the repaint from "as early as
	 * possible" to "as late as still lands", which is the whole point of
	 * decoupling weave rate from render rate: the eye position used is the
	 * freshest one that can still make the frame.
	 *
	 * Clamped hard. With no measurement yet (R = 0) we would sleep a full
	 * period and miss the frame entirely, so a floor of a quarter period is
	 * kept in hand, and anything that would not fit simply weaves immediately.
	 * A repaint that arrives late is a dropped repaint; a repaint that arrives
	 * early is merely stale. Never gamble the frame.
	 */
	const double period_ns = target->period_hint_ns;
	const double residual_ns = (double)target->measured_r_ns;
	if (period_ns <= 0.0 || residual_ns <= 0.0) {
		return; // unmeasured — weave now rather than guess
	}
	double slack_ns = period_ns - residual_ns;
	const double floor_ns = period_ns * 0.25; // never cut it finer than this
	if (slack_ns > period_ns - floor_ns) {
		slack_ns = period_ns - floor_ns;
	}
	if (slack_ns <= 0.0) {
		return; // the weave already fills the period; go now
	}
	os_nanosleep((int64_t)slack_ns);
#else
	(void)target;
#endif
}

void
comp_vk_native_target_weave_mark(struct comp_vk_native_target *target, bool mode_3d)
{
	g_frame_witness_vk.count_weave(false, mode_3d);
#ifdef XRT_OS_WINDOWS
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	// #867/#912: the #850 governor is now the single owner of the frame-cost
	// and wait_frame→weave EMAs (its on_mark carries the identical constants,
	// the 250 ms pause reset, and — new here — the saturation depth logic for
	// the bridge pacing). The hand-rolled duplicates this replaced would have
	// drifted from it. App frames only: weave_mark_repaint deliberately never
	// calls on_mark (a repaint is not an app frame; its one-period cadence
	// would collapse the saturation signal).
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	const int tr = g_lw_gov_vk_bridge.on_mark((uint64_t)f.QuadPart);
	// drag_shallow: while a drag clamps the queue to 1, do not let a governor
	// transition re-deepen it mid-drag — the clamp owner restores depth.
	if (tr != 0 && target->dcomp_frame_latency_waitable != NULL && !target->drag_shallow &&
	    dxr_vk_bridge_pacing_mode() == DXR_VK_BRIDGE_PACING_GOVERNOR) {
		IDXGISwapChain2 *sc2 = NULL;
		if (target->dcomp_swapchain != NULL &&
		    SUCCEEDED(target->dcomp_swapchain->QueryInterface(__uuidof(IDXGISwapChain2),
		                                                       (void **)&sc2)) &&
		    sc2 != NULL) {
			sc2->SetMaximumFrameLatency((UINT)g_lw_gov_vk_bridge.effective);
			sc2->Release();
			target->dcomp_pacing_depth = g_lw_gov_vk_bridge.effective;
		}
		static bool logged_backoff = false, logged_return = false;
		bool &logged = (tr > 0) ? logged_backoff : logged_return;
		if (!logged) {
			logged = true;
			U_LOG_W("#912: bridge saturation %s -> max latency %d "
			        "(frame interval %.1f ms vs display period %.1f ms)",
			        tr > 0 ? "backoff engaged" : "cleared, probing return",
			        g_lw_gov_vk_bridge.effective, g_lw_gov_vk_bridge.interval_ema_ns / 1e6,
			        g_lw_gov_vk_bridge.period_ns / 1e6);
		}
	}
	target->weave_mark_qpc = (uint64_t)now.QuadPart; // always: feeds set_frame_timing
	struct wl_harness *wl = wl_get(target);
	if (wl != nullptr) {
		wl->pending_weave_qpc = (uint64_t)now.QuadPart;
		wl->pending_repaint = false; // #1048: an app frame, not a repaint
	}
#else
	(void)target;
#endif
}

void
comp_vk_native_target_mark_wait_frame(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_WINDOWS
	(void)target;
	g_lw_gov_vk_bridge.on_wait_frame(); // #912: governor owns the EMAs now
#elif defined(XRT_OS_LINUX_DESKTOP)
	if (target != NULL) {
		target->pw_wait_frame_ns = os_monotonic_get_ns();
	}
#else
	(void)target;
#endif
}

void
comp_vk_native_target_note_surface_change(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_LINUX_DESKTOP
	if (target != NULL) {
		target->fb_pace_settle_pending = true;
	}
#else
	(void)target;
#endif
}

void
comp_vk_native_target_note_predicted_display(struct comp_vk_native_target *target, int64_t display_ns)
{
#ifdef XRT_OS_LINUX_DESKTOP
	if (target != NULL) {
		target->la_wait_display_ns = display_ns > 0 ? (uint64_t)display_ns : 0;
	}
#else
	(void)target;
	(void)display_ns;
#endif
}

void
comp_vk_native_target_set_display_period(struct comp_vk_native_target *target, uint64_t period_ns)
{
#ifdef XRT_OS_WINDOWS
	target->period_hint_ns = (double)period_ns;
	// #912: seed the governor's saturation reference — on_stats never fires
	// on the bridge (frame statistics are DISJOINT), so this is its only
	// period source.
	if (g_lw_gov_vk_bridge.period_ns <= 0.0 && period_ns > 0) {
		g_lw_gov_vk_bridge.period_ns = (double)period_ns;
	}
#else
	(void)target;
	(void)period_ns;
#endif
}

void
comp_vk_native_target_note_origin_motion(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_WINDOWS
	// See drag_shallow in the target struct. 300 ms: a live drag refreshes
	// this every frame; one dwell past the last movement restores depth.
	target->origin_motion_until_ns = os_monotonic_get_ns() + 300ull * 1000000ull;
#else
	(void)target;
#endif
}

uint64_t
comp_vk_native_target_get_predicted_lookahead_ns(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_WINDOWS
	return late_weave_lookahead_ns(g_lw_gov_vk_bridge.wait_to_weave_ema_ns, target->measured_r_ns,
	                               target->period_hint_ns);
#elif defined(XRT_OS_LINUX_DESKTOP)
	/*
	 * #867 on desktop Linux, every pacing tier: the measured form the Windows
	 * paths use. xrWaitFrame -> weave start (EMA), plus weave start -> first
	 * pixel from the same present statistics as the #206 horizon (present
	 * timing, else wp_presentation / X11 Present, else present_wait), as the
	 * median of the last few frames. Both halves meet at the same weave-start
	 * stamp, so the sum is xrWaitFrame -> first pixel.
	 *
	 * Was measured only at present_wait depth > 1 (#2119) and the period x 2
	 * constant everywhere else, which is right only when a frame lights two
	 * periods after xrWaitFrame. On a composited desktop with a FIFO queue it
	 * lights ~3-4 periods after (an enable1 app: wait -> weave plus ~55 ms
	 * weave -> scanout measured at 60 Hz), so the app rendered for a moment
	 * ~20 ms before its frame lit. 0 (the caller's period x 2) until both
	 * halves are measured; DXR_PREDICT_LEGACY=1 restores the constant.
	 */
	if (target == NULL) {
		return 0;
	}
	const uint64_t period_ns = comp_vk_native_target_vblank_period_ns(target);
	const uint64_t lookahead_ns =
	    late_weave_lookahead_from_window_ns(target->pw_wait_to_weave_ema_ns, &target->la_rwin, (double)period_ns);
	const uint64_t now_ns = os_monotonic_get_ns();
	if (lookahead_ns != 0) {
		target->la_lookahead_sum_ns += lookahead_ns;
		target->la_lookahead_n++;
		if (!target->la_logged) {
			target->la_logged = true;
			U_LOG_W(
			    "#867: xrWaitFrame display time now measured on this target — wait->weave %.2f ms + "
			    "weave->first pixel %.2f ms (median of the last %u presents, %s) = %.2f ms ahead, was "
			    "2 periods = %.2f ms (DXR_PREDICT_LEGACY=1 restores that)",
			    target->pw_wait_to_weave_ema_ns / 1e6, late_weave_r_window_median(&target->la_rwin) / 1e6,
			    target->la_rwin.count,
			    target_pt_live(target)       ? "present timing"
			    : target->present_fb != NULL ? comp_vk_native_present_feedback_kind(target->present_fb)
			                                 : "present_wait",
			    lookahead_ns / 1e6, 2.0 * (double)period_ns / 1e6);
		}
	} else {
		target->la_fallback_n++;
	}
	if (now_ns - target->la_last_log_ns > 5ULL * 1000 * 1000 * 1000) {
		target->la_last_log_ns = now_ns;
		const struct late_weave_display_err e = late_weave_display_err_take(&target->la_err);
		if (target->la_lookahead_n != 0 || target->la_fallback_n != 0) {
			U_LOG_I(
			    "#867: [vk_native] xrWaitFrame display time over 5 s - %u measured (mean %.2f ms ahead: "
			    "wait->weave %.2f + weave->first pixel %.2f), %u fallback (2 periods); frame lit minus "
			    "display time of %u frames: mean %+.2f ms, mean |err| %.2f ms, min %+.2f, max %+.2f, "
			    "within half a period %.0f%%",
			    target->la_lookahead_n,
			    target->la_lookahead_n != 0
			        ? (double)target->la_lookahead_sum_ns / target->la_lookahead_n / 1e6
			        : 0.0,
			    target->pw_wait_to_weave_ema_ns / 1e6, late_weave_r_window_median(&target->la_rwin) / 1e6,
			    target->la_fallback_n, e.n, e.n != 0 ? (double)e.sum_ns / e.n / 1e6 : 0.0,
			    e.n != 0 ? (double)e.sum_abs_ns / e.n / 1e6 : 0.0, e.min_ns / 1e6, e.max_ns / 1e6,
			    e.n != 0 ? 100.0 * e.within_half_period / e.n : 0.0);
		}
		target->la_lookahead_sum_ns = 0;
		target->la_lookahead_n = 0;
		target->la_fallback_n = 0;
	}
	return lookahead_ns;
#else
	(void)target;
	return 0;
#endif
}

uint64_t
comp_vk_native_target_get_measured_weave_ns(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_WINDOWS
	return target->measured_r_ns;
#elif defined(XRT_OS_LINUX_DESKTOP)
	// The last MEASURED weave->scanout residual (present timing, else
	// wp_presentation / present_wait) — what set_frame_timing describes. The
	// forward prediction goes through set_predicted_scanout.
	return target != NULL ? target->residual_ns : 0;
#else
	(void)target;
	return 0;
#endif
}


//! One line per this many ns while acquire/present keep returning non-success (#1424).
#define TARGET_SWAP_DIAG_PERIOD_NS (5ULL * 1000 * 1000 * 1000)

//! Which swapchain call produced the result SWAP_DIAG is recording (#1424).
static const char *
target_swap_site_name(enum target_swap_site site)
{
	switch (site) {
	case TARGET_SWAP_ACQUIRE: return "acquire";
	case TARGET_SWAP_ACQUIRE_RETRY: return "acquire-retry";
	case TARGET_SWAP_PRESENT: return "present";
	default: return "?";
	}
}

/*!
 * Record a swapchain acquire/present result and, at most once every
 * @ref TARGET_SWAP_DIAG_PERIOD_NS, say so (#1424).
 *
 * VK_SUCCESS and VK_SUBOPTIMAL_KHR are both "a frame reached the presentation
 * engine", but SUBOPTIMAL is counted anyway: a swapchain that reports it every
 * frame and is never recreated is exactly the state in which an app renders
 * happily and the picture never changes.
 */
static void
target_note_swap_result(struct comp_vk_native_target *target, VkResult res, enum target_swap_site site)
{
	if (target == NULL || res == VK_SUCCESS) {
		return;
	}

	/*
	 * VK_SUBOPTIMAL_KHR is a SUCCESS code -- the frame DID reach the
	 * presentation engine; the swapchain is merely no longer an ideal match for
	 * the surface. MEASURED (#1424 device leg): on this device present returns it
	 * on essentially EVERY frame in EVERY mode -- ~48/s in plain fullscreen, ~46/s
	 * in a mini-window, against a live ~45-49/s weave, with 2 acquire failures in
	 * 122k presents. It is the device's permanent normal, not a mini-window
	 * quirk, and must never be a reason to warn.
	 *
	 * Counted for context and returning WITHOUT touching the throttle, which is
	 * the load-bearing part: were it to arm the throttle, a healthy mini-window
	 * would hold the once-per-period slot open forever and a REAL failure
	 * arriving later would be silently throttled away behind it.
	 */
	if (res == VK_SUBOPTIMAL_KHR) {
		target->swap_diag_suboptimal++;
		target->swap_diag_suboptimal_since_log++;
		return;
	}

	if (site == TARGET_SWAP_PRESENT) {
		target->swap_diag_present_err++;
	} else {
		target->swap_diag_acquire_err++;
	}
	target->swap_diag_err_since_log++;
	target->swap_diag_last_res = (int32_t)res;
	target->swap_diag_last_site = site;

	const uint64_t now = os_monotonic_get_ns();
	if (target->swap_diag_last_log_ns != 0 && now - target->swap_diag_last_log_ns < TARGET_SWAP_DIAG_PERIOD_NS) {
		return;
	}
	target->swap_diag_last_log_ns = now;
	U_LOG_W("SWAP_DIAG: %llu HARD failure(s) in the last window (acquire %llu, present %llu total) — "
	        "last %s returned VkResult %d. [%llu VK_SUBOPTIMAL_KHR in the same window, %llu total: "
	        "SUBOPTIMAL on every present is NORMAL on this device in EVERY mode, fullscreen included; "
	        "it is context here, not a fault.] A burst of hard failures around a resize or rotation is expected -- it precedes "
	        "the recreate. A SUSTAINED stream of them while the image is not updating is the freeze "
	        "signal (#1424)",
	        (unsigned long long)target->swap_diag_err_since_log,
	        (unsigned long long)target->swap_diag_acquire_err,
	        (unsigned long long)target->swap_diag_present_err, target_swap_site_name(site),
	        (int)target->swap_diag_last_res,
	        (unsigned long long)target->swap_diag_suboptimal_since_log,
	        (unsigned long long)target->swap_diag_suboptimal);
	target->swap_diag_err_since_log = 0;
	target->swap_diag_suboptimal_since_log = 0;
}

xrt_result_t
comp_vk_native_target_acquire(struct comp_vk_native_target *target, uint32_t *out_index, VkQueue queue, bool is_repaint)
{
	return comp_vk_native_target_acquire_ex(target, out_index, queue, is_repaint, VK_NULL_HANDLE, NULL);
}

void
comp_vk_native_target_consume_acquire_signal(struct comp_vk_native_target *target, VkQueue queue, VkSemaphore sem)
{
	struct vk_bundle *vk = target->vk;
	VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	VkSubmitInfo wait_submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &sem,
	    .pWaitDstStageMask = &wait_stage,
	};
#ifdef XRT_OS_ANDROID
	comp_vk_native_queue_submit_retry(vk, queue, &wait_submit, VK_NULL_HANDLE, "acquire-stale-consume");
#else
	vk->vkQueueSubmit(queue, 1, &wait_submit, VK_NULL_HANDLE);
#endif
	vk->vkQueueWaitIdle(queue);
}

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * Where the published weave->scanout horizon of this frame starts: after the
 * image acquire (DXR_WEAVE_HORIZON_AFTER_ACQUIRE, default on), else the weave
 * start the pacing tiers stamped.
 */
static uint64_t
target_horizon_start(const struct comp_vk_native_target *target)
{
	return target->horizon_start_ns != 0 ? target->horizon_start_ns : target->weave_start_ns;
}

/*!
 * DXR_WEAVE_HORIZON_AFTER_ACQUIRE=0: start the #206 horizon (and the #867
 * lookahead's split point) at the pre-acquire weave stamp, as before.
 */
static bool
dxr_horizon_after_acquire(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("DXR_WEAVE_HORIZON_AFTER_ACQUIRE");
		v = (e != nullptr && e[0] == '0') ? 0 : 1;
		if (v == 0) {
			U_LOG_W(
			    "#206: DXR_WEAVE_HORIZON_AFTER_ACQUIRE=0 — the weave->scanout horizon starts before the "
			    "image acquire (a blocking acquire is counted in it)");
		}
	}
	return v == 1;
}

/*!
 * #2119/#867: xrWaitFrame -> this frame's horizon start, the app-side half of
 * the lookahead. Called once the frame has its image (acquired or held), so
 * the split point is the same stamp every measured weave->scanout sample
 * starts from (target_horizon_start): the two halves then add up to
 * xrWaitFrame return -> first pixel whatever the pacing tier and the acquire
 * did in between. A repaint is not an app frame and leaves the mark for the
 * app weave that follows.
 */
static void
target_note_app_weave_start(struct comp_vk_native_target *target, bool is_repaint)
{
	if (is_repaint) {
		return;
	}
	const uint64_t start = target_horizon_start(target);
	if (target->pw_wait_frame_ns != 0 && start > target->pw_wait_frame_ns) {
		const double phi = (double)(start - target->pw_wait_frame_ns);
		if (phi < 250e6) {
			target->pw_wait_to_weave_ema_ns = target->pw_wait_to_weave_ema_ns == 0.0
			                                      ? phi
			                                      : target->pw_wait_to_weave_ema_ns * 0.9 + phi * 0.1;
		}
	}
	target->pw_wait_frame_ns = 0;
	// The display time this app frame was promised rides to its present.
	target->la_frame_display_ns = target->la_wait_display_ns;
	target->la_wait_display_ns = 0;
}
#endif

xrt_result_t
comp_vk_native_target_acquire_ex(struct comp_vk_native_target *target,
                                 uint32_t *out_index,
                                 VkQueue queue,
                                 bool is_repaint,
                                 VkSemaphore acquire_sem,
                                 bool *out_acquire_sem_signalled)
{
	struct vk_bundle *vk = target->vk;

	// #2095 / ADR-055: which semaphore this acquire signals. The target's own
	// is consumed below by the dummy submit (host-wait path); a caller-owned
	// one is left signalled for the caller's first GPU batch to wait.
	const VkSemaphore acq_sem = acquire_sem != VK_NULL_HANDLE ? acquire_sem : target->image_available;
	if (out_acquire_sem_signalled != NULL) {
		*out_acquire_sem_signalled = false;
	}

	// #1236: refuse to enter the driver with a destroyed swapchain. A failed
	// recreate below leaves this NULL, and vkAcquireNextImageKHR(…, VK_NULL_HANDLE, …)
	// faults inside the Adreno driver (SIGSEGV at 0x0 in AcquireNextImageKHR, reached
	// from vk_repaint_thread). Every caller already handles the error return, so
	// failing here is strictly better than a null dereference one frame later.
	//
	// EXCEPTION — the Windows DComp bridge. On that path VK never goes through WSI
	// at all (see the @ref dcomp_active doc block): the compositor renders into the
	// imported ring and the branch below returns a ring index without ever calling
	// vkAcquireNextImageKHR, so target->swapchain is legitimately VK_NULL_HANDLE.
	// Guarding it there fails EVERY frame of EVERY transparent-window app.
	bool needs_vk_swapchain = true;
#ifdef XRT_OS_WINDOWS
	needs_vk_swapchain = !target->dcomp_active;
#endif
	if (needs_vk_swapchain && target->swapchain == VK_NULL_HANDLE) {
#ifdef XRT_OS_ANDROID
		// Latch so sync_surface reports LOST and the compositor skips frames until
		// the next surface generation, rather than retrying into the same hole.
		// Honours the same kill switch as the other two latch sites. Note the
		// GUARD above is not optional and is deliberately outside it: refusing a
		// NULL acquire IS the crash fix. The switch only controls whether we also
		// latch, so `debug.dxr.surface_lost_latch 0` means what it says.
		if (dxr_surface_lost_latch_enabled() && !target->surface_lost) {
			target->surface_lost = true;
			U_LOG_W("acquire with no swapchain — surface latched LOST until the next "
			        "generation (#1236)");
		}
#else
		U_LOG_E("acquire with no swapchain (#1236)");
#endif
		return XRT_ERROR_VULKAN;
	}

	/*
	 * #902 LATE WEAVE, grid flavour.
	 *
	 * The present_wait tier BLOCKS until the previous present hits glass and
	 * weaves immediately after. Display timing cannot block — it is
	 * retrospective — so the equivalent is to compute where the next vblank
	 * is and sleep until just enough time remains to weave into it.
	 *
	 * Unlike the repaint pacing change, this adds NO GPU work: it moves when
	 * a weave starts, not how many happen. The failure mode is therefore
	 * bounded — a bad estimate weaves early, which is precisely the current
	 * behaviour — and it cannot overcommit the queue the way chasing the
	 * panel's boost did.
	 *
	 * Skipped entirely where present_wait exists; that tier is better (it is
	 * a real sync point rather than a projection) and this is its substitute,
	 * not its competitor.
	 */
	bool have_present_wait = false;
#if defined(XRT_OS_WINDOWS) || defined(XRT_OS_LINUX_DESKTOP)
	// present_wait is the better tier where it exists — a real sync point
	// rather than a projection — so the grid stands down for it. (Desktop
	// Linux since #2060.)
	have_present_wait = (target_present_wait_fn(target) != NULL);
#endif
	/*
	 * #2068: stamp the weave start UNCONDITIONALLY, so the #206 weave->scanout
	 * residual exists in every arm of an A/B — DXR_LATE_WEAVE=0 and the
	 * grid-not-engaged default included. It was stamped only inside the
	 * pacing tiers, so the off arm of a panel A/B printed no residual and the
	 * benefit could not be stated. A pacing tier below re-stamps it after its
	 * wait/sleep (the weave starts then); without one the weave starts here.
	 * Also feeds weave_cost_ns, which nothing reads unless a tier engages.
	 */
	target->weave_start_ns = os_monotonic_get_ns();
#ifdef XRT_OS_LINUX_DESKTOP
	target->horizon_start_ns = 0; // set once this frame's image is acquired
#endif

	bool have_fb_pacing = false;
#ifdef XRT_OS_LINUX_DESKTOP
	/*
	 * #2068 FEEDBACK PACING: before weaving frame N, wait — bounded at 1.5
	 * periods — until the wp_presentation feedback for commit N-latency has
	 * arrived, i.e. that frame is on glass (or was discarded). The
	 * present_wait latency-1 behaviour for apps whose device has no
	 * present_wait (enable1): nothing queues in FIFO, so a commit is shown at
	 * the compositor's next cycle instead of behind the queue. Same blocking
	 * point as the present_wait tier (acquire, inside xrEndFrame's commit).
	 * Where present_wait exists it stays the pacer; the grid gate stands down
	 * for either.
	 *
	 * Default ON where the surface has wp_presentation feedback (Wayland);
	 * DXR_LATE_WEAVE_LINUX_PACE=0 (or DXR_LATE_WEAVE=0) turns it off. It was
	 * opt-in because latency 1 cost ~8% of presents on a windowed session
	 * with no timeout to show it; a vsync-doubled paced frame now counts as a
	 * slip (comp_fb_pace_on_frame), so that case escalates to latency 2,
	 * which cost nothing there. Measured full screen on a 60 Hz 4K panel
	 * under GNOME: weave->scanout 55 -> 17 ms at latency 1, no weaves lost.
	 */
	if (dxr_late_weave_enabled() && dxr_late_weave_linux_pace() && target_present_wait_fn(target) == nullptr) {
		if (!comp_vk_native_present_feedback_can_pace(target->present_fb)) {
			if (!target->fb_pace_unavailable_logged) {
				target->fb_pace_unavailable_logged = true;
				if (dxr_late_weave_linux_pace_explicit()) {
					U_LOG_W(
					    "#902: DXR_LATE_WEAVE_LINUX_PACE=1 but this surface has no wp_presentation "
					    "feedback (X11, or the compositor lacks it) — feedback pacing not "
					    "available");
				} else {
					U_LOG_I(
					    "#902: feedback pacing not available on this surface (no wp_presentation "
					    "feedback: X11, or the compositor lacks it)");
				}
			}
		} else {
			if (!target->fb_pace_inited) {
				target->fb_pace_inited = true;
				comp_fb_pace_init_feedback(&target->fb_pace, dxr_late_weave_linux_pace_latency(),
				                           dxr_late_weave_autobackoff(), os_monotonic_get_ns());
			}
			// A surface change the compositor reported since the last frame
			// (NOT_1TO1 / surface geometry): settle before judging anything.
			if (target->fb_pace_settle_pending) {
				target->fb_pace_settle_pending = false;
				comp_fb_pace_settle(&target->fb_pace, os_monotonic_get_ns());
			}
			// Suspended (the surface stopped being presented): resume as soon
			// as the desktop presents frames of this surface again, judged on
			// the feeder's presented count, not on our newest commit.
			if (!comp_fb_pace_blocking(&target->fb_pace) && !target->fb_pace.off) {
				target_feed_present_feedback(target);
				if (comp_fb_pace_try_resume(&target->fb_pace, target->pf_state.accepted,
				                            os_monotonic_get_ns()) &&
				    target->fb_pace_suspend_logs < 6) {
					target->fb_pace_suspend_logs++;
					U_LOG_W(
					    "#902: feedback pacing resumed at latency %d — the desktop presents this "
					    "surface "
					    "again (%d frames since the suspension); 1 s settle",
					    comp_fb_pace_effective(&target->fb_pace), COMP_FB_PACE_RESUME_PRESENTS);
				}
			}
			const uint64_t wait_seq = comp_fb_pace_wait_target(&target->fb_pace, target->pf_seq);
			have_fb_pacing = !target->fb_pace.off;
			if (wait_seq != 0 && comp_fb_pace_blocking(&target->fb_pace)) {
				const uint64_t period_ns = target->vblank_grid.period_ns;
				const uint64_t t0 = os_monotonic_get_ns();
				const bool ok = comp_vk_native_present_feedback_wait(
				    target->present_fb, wait_seq, comp_fb_pace_timeout_ns(period_ns));
				const uint64_t t1 = os_monotonic_get_ns();
				const int from = comp_fb_pace_effective(&target->fb_pace);
				// The interval between paced APP frames is the doubled-frame
				// test; a repaint is not judged on it.
				const uint64_t interval =
				    (!is_repaint && target->fb_pace_last_ns != 0) ? t1 - target->fb_pace_last_ns : 0;
				const enum comp_fb_pace_event e = comp_fb_pace_on_frame(
				    &target->fb_pace, ok, interval, period_ns, t1 - t0, t1, target->pf_state.accepted);
				if (!is_repaint) {
					target->fb_pace_last_ns = t1;
				}
				if (!comp_fb_pace_blocking(&target->fb_pace) && !target->fb_pace.off &&
				    target->fb_pace_suspend_logs < 6) {
					target->fb_pace_suspend_logs++;
					U_LOG_W(
					    "#902: feedback pacing suspended — %u waits in a row timed out after "
					    "feedback had "
					    "arrived, outside a settle (surface hidden or not presented); not waiting "
					    "until "
					    "the desktop presents it again",
					    (unsigned)COMP_FB_PACE_STALLED);
				}
				if (ok && !target->fb_pace_logged) {
					target->fb_pace_logged = true;
					U_LOG_W(
					    "#902: pacing enable1 weaves on wp_presentation feedback (latency %d)%s",
					    target->fb_pace.depth,
					    dxr_late_weave_linux_pace_explicit()
					        ? ""
					        : " — default on desktop Linux; DXR_LATE_WEAVE_LINUX_PACE=0 turns it "
					          "off");
				}
				if (e == COMP_FB_PACE_DEEPER || e == COMP_FB_PACE_SHALLOWER) {
					U_LOG_W(
					    "#902: feedback pacing latency %d -> %d (%s; next return probe after %.0f "
					    "s clean)",
					    from, comp_fb_pace_effective(&target->fb_pace),
					    e == COMP_FB_PACE_DEEPER ? "slip-rate escalation: timeouts or "
					                               "vsync-doubled frames over two windows"
					                             : "return probe",
					    target->fb_pace.dwell_ns / 1e9);
				} else if (e == COMP_FB_PACE_OFF) {
					U_LOG_W("#902: feedback pacing OFF for this session — no wp_presentation feedback "
					        "arrived within 1.5 periods, 3 times in a row, before any did");
					have_fb_pacing = false;
				}
				// The weave starts now, after the pacing wait.
				target->weave_start_ns = os_monotonic_get_ns();
			}
		}
	}
#endif

	bool grid_tier_allowed = true;
#ifdef XRT_OS_LINUX_DESKTOP
	// #2068: opt-in on desktop Linux, and off for the session once the learned
	// compositor lead leaves no slack (see dxr_late_weave_linux_grid_optin).
	grid_tier_allowed = dxr_late_weave_linux_grid_optin() && !target->lw_lead.off;
	if (!dxr_late_weave_linux_grid_optin() && !have_present_wait && dxr_late_weave_enabled() &&
	    !target->lw_grid_optin_logged &&
	    comp_vblank_grid_trusted(&target->vblank_grid, os_monotonic_get_ns())) {
		target->lw_grid_optin_logged = true;
		U_LOG_W(
		    "#902: grid late weave NOT engaged — opt-in on desktop Linux (DXR_LATE_WEAVE_LINUX_GRID=1): "
		    "on a composited desktop it cost presents (#2068). The grid is still fed.");
	}
#endif
	if (dxr_late_weave_enabled() && !have_present_wait && !have_fb_pacing && grid_tier_allowed) {
		const uint64_t now_ns = os_monotonic_get_ns();
		const uint64_t next_vblank =
		    comp_vblank_grid_next_vblank_after(&target->vblank_grid, now_ns);
		const uint64_t period_ns = target->vblank_grid.period_ns;
		if (next_vblank != 0 && period_ns != 0) {
			// Margin covers scheduler wake jitter. Cheap insurance: being a
			// millisecond early costs a millisecond of staleness, being a
			// millisecond late costs a whole refresh.
			const uint64_t margin_ns = 1500ULL * 1000;
			uint64_t budget_ns = target->weave_cost_ns + margin_ns;
			bool may_aim = true;
#ifdef XRT_OS_LINUX_DESKTOP
			// #2068: plus the lead the desktop compositor's latch needs. It
			// starts from what the desktop has SHOWN — the smallest
			// commit-to-vblank gap of an un-aimed frame that still made the
			// pipeline's floor — so nothing is aimed until that is known.
			if (!target->lw_lead.initialised && comp_lw_lead_primed(&target->lw_lead)) {
				comp_lw_lead_init(&target->lw_lead, margin_ns);
				U_LOG_W(
				    "#902: grid late weave aiming — the desktop shows a commit %u vblank(s) later at "
				    "best; starting lead %.2f ms (smallest commit-to-vblank gap that made it, %u "
				    "frames watched)",
				    target->lw_lead.base_vblanks, target->lw_lead.lead_ns / 1e6,
				    target->lw_lead.observed);
			}
			may_aim = target->lw_lead.initialised;
			budget_ns += target->lw_lead.lead_ns;
#endif
			bool rate_capped = false;
#ifdef XRT_OS_ANDROID
			/*
			 * #2629: at most one frame per vblank. The old condition below
			 * sleeps only while the next vblank is further than the budget,
			 * so once the budget reaches a period (a blocking acquire used to
			 * inflate it) the tier stops pacing and the producer free-runs
			 * into a full FIFO queue. With the cap: the usual late-weave aim
			 * when the next vblank is reachable; when it is not, AIM mode
			 * sleeps toward the vblank after and THROUGHPUT mode weaves at
			 * once (comp_grid_pace_mode.h picks, from measured weave rates);
			 * and a push past the vblank the previous present will be shown
			 * at when this one would land on it. App frames and repaints
			 * alike; the shown vblank is booked at present
			 * (comp_grid_rate_cap_on_present).
			 */
			if (dxr_grid_rate_cap_enabled()) {
				uint64_t cap_sleep_ns = 0;
				enum comp_grid_rate_cap_kind kind = COMP_GRID_CAP_NONE;
				const bool throughput = target->pace.mode == COMP_PACE_THROUGHPUT;
				const uint64_t aim = comp_grid_rate_cap_target(&target->vblank_grid, now_ns, budget_ns,
				                                               target->lw_last_shown_vblank_ns,
				                                               throughput, &cap_sleep_ns, &kind);
				if (aim != 0) {
					rate_capped = true;
					if (cap_sleep_ns != 0) {
						os_nanosleep((int64_t)cap_sleep_ns);
					}
					const bool late = kind == COMP_GRID_CAP_LATE || kind == COMP_GRID_CAP_NOW;
					target->cap_late_sleep += kind == COMP_GRID_CAP_LATE ? 1 : 0;
					const enum comp_grid_pace_event ev = comp_grid_pace_on_weave(
					    &target->pace, late, os_monotonic_get_ns(), period_ns);
					if (ev != COMP_PACE_EV_NONE) {
						// Rare by construction: a probe at most every 5-60 s,
						// a verdict one window after it.
						const char *what =
						    ev == COMP_PACE_EV_PROBE    ? "AIM -> THROUGHPUT (probe)"
						    : ev == COMP_PACE_EV_PROVEN ? "THROUGHPUT proven, staying"
						                                : "THROUGHPUT -> AIM (no gain)";
						U_LOG_W(
						    "#2629: grid pacing %s — weaves/vblank AIM %.2f, THROUGHPUT %.2f; "
						    "late %.0f%% of "
						    "weaves; next probe backoff %.0f s",
						    what, target->pace.aim_rate, target->pace.thr_rate,
						    target->pace.last_late_share * 100.0,
						    target->pace.backoff_ns / 1e9);
						if (ev == COMP_PACE_EV_PROBE || ev == COMP_PACE_EV_REJECTED) {
							// The drain's floor is per mode: early THROUGHPUT
							// weaves are not a backlog (#2629 round 3).
							comp_queue_drain_on_mode_change(
							    &target->qdrain, target->pace.mode == COMP_PACE_THROUGHPUT);
						}
					}
					target->cap_aimed += kind == COMP_GRID_CAP_AIMED ? 1 : 0;
					target->cap_now += kind == COMP_GRID_CAP_NOW ? 1 : 0;
					target->cap_pushed += kind == COMP_GRID_CAP_PUSHED ? 1 : 0;
					target->cap_budget_sum_ns += budget_ns;
					target->cap_budget_n++;
				}
			}
#endif
			if (!rate_capped && may_aim && next_vblank > now_ns + budget_ns) {
				uint64_t sleep_ns = next_vblank - budget_ns - now_ns;
				// Never sleep past one period, whatever the grid says. A
				// wrong anchor must cost at most a frame, not a stall — the
				// lesson from the boost-chasing wedge.
				if (sleep_ns > period_ns) {
					sleep_ns = period_ns;
				}
				os_nanosleep((int64_t)sleep_ns);
#ifdef XRT_OS_LINUX_DESKTOP
				// Aimed: the feedback for this weave says whether it made it.
				target->lw_aimed_vblank_ns = next_vblank;
#endif
			}
			if (!target->late_weave_grid_logged) {
				target->late_weave_grid_logged = true;
				const char *grid_source = "VK_GOOGLE_display_timing";
#ifdef XRT_OS_LINUX_DESKTOP
				if (target->present_fb != NULL) {
					grid_source = comp_vk_native_present_feedback_kind(target->present_fb);
				}
#endif
				U_LOG_W(
				    "#902: late weave on the measured grid — period %.3f ms, "
				    "weave budget %.3f ms (no present_wait on this device; grid source: %s)",
				    period_ns / 1e6, budget_ns / 1e6, grid_source);
			}
#ifdef XRT_OS_ANDROID
			/*
			 * #2629 QUEUE DRAIN. Weaving at the panel rate can never shrink
			 * the FIFO queue (a rate drop fills it, and nothing here waits on
			 * a previous present), so when the drain machine says the queue
			 * is deep, sleep one extra period: the display consumes one more
			 * buffer than we produce. The upcoming counted present carries
			 * display_timing_present_id + 1 — the sequence its verdict sample
			 * will be tagged with.
			 */
			if (dxr_queue_drain_enabled()) {
				const uint64_t drain_now_ns = os_monotonic_get_ns();
				enum comp_queue_drain_reason reason = COMP_QD_REASON_NONE;
				const uint64_t next_seq =
				    (uint32_t)(target->display_timing_present_id + 1); // presentID is 32-bit
				const bool took =
				    comp_queue_drain_take(&target->qdrain, next_seq, drain_now_ns, &reason);
				if (target->qdrain.rebound_backoffs != target->qd_rebound_logged) {
					target->qd_rebound_logged = target->qdrain.rebound_backoffs;
					U_LOG_W(
					    "#2629: queue drain: more than %d drains in 5 s without the level staying "
					    "down — "
					    "not the queue; backoff %.0f s",
					    COMP_QD_MAX_REBOUNDS, target->qdrain.applied_backoff_ns / 1e9);
				}
				if (took) {
					// Baseline = min of the last 3 residuals (0 = none: a
					// rate drop judged leniently).
					const uint64_t pre = target->qdrain.pre_drain_residual_ns;
					char base[64];
					if (pre != 0) {
						snprintf(base, sizeof(base), "%.1f ms = %.2f periods", pre / 1e6,
						         (double)pre / (double)period_ns);
					} else {
						snprintf(base, sizeof(base), "n/a");
					}
					U_LOG_W(
					    "#2629: queue drain: skipping one vblank (%s, residual min %s, threshold "
					    "%.2f)",
					    comp_queue_drain_reason_str(reason), base,
					    comp_queue_drain_threshold(&target->qdrain));
					os_nanosleep((int64_t)period_ns);
					// The rate cap books where this present actually lands.
				}
			}
#endif
		}
		target->weave_start_ns = os_monotonic_get_ns();
	}

#ifdef XRT_OS_WINDOWS
	if (target->dcomp_active) {
		// #870 — late-weave pacing for the bridge. Block until DXGI says the
		// previous present has been consumed, so the frame that follows
		// (record → weave with a fresh eye prediction → present) starts on a
		// known phase instead of free-running. This is the fallback for
		// drivers with no VK_KHR_present_wait — i.e. every Intel iGPU, which
		// is the adapter that scans out the panel — and it is deliberately
		// skipped when Vulkan's own mechanism is available, so nothing
		// double-paces on NVIDIA. Bounded wait: a lost/occluded present must
		// not wedge the render thread.
		//
		// INVARIANT — ONLY THE PRESENTING THREAD MAY WAIT ON THIS HANDLE.
		// The DXGI frame-latency waitable is a SEMAPHORE, not an event: every
		// wait consumes a token that a present is supposed to replace. A
		// second waiter (a repaint pacer, a stats thread, a "just check if
		// we're behind" poll) steals tokens from the present loop and starves
		// it — measured elsewhere in this runtime as 31.9 -> 16.9 fps while
		// the offending thread issued essentially zero presents, with every
		// counter reading zero because nothing looked wrong. This wait is
		// safe only because acquire and present are both called from
		// vk_compositor_layer_commit, i.e. the same thread, once per frame:
		// one wait, one present. If you add a path that presents WITHOUT
		// acquiring (e.g. re-presenting the last atlas), do not reuse this
		// wait — either pair each extra present with its own wait on this
		// same thread, or pace that path passively (frame statistics /
		// present-wait polling) and never touch this handle.
		// #912: repaints NEVER touch the waitable (the invariant above — and
		// on tier-2 single-queue iGPUs the repaint shares the app's VkQueue,
		// so the queue cannot discriminate; the caller passes is_repaint).
		if (!is_repaint && target->dcomp_frame_latency_waitable != NULL &&
		    target_present_wait_fn(target) == NULL) {
			static bool logged = false;
			if (!logged) {
				logged = true;
				U_LOG_W("#912: pacing the VK bridge on the DXGI waitable, depth %d%s "
				        "(no VK_KHR_present_wait on this device)",
				        target->dcomp_pacing_depth,
				        (dxr_vk_bridge_pacing_mode() == DXR_VK_BRIDGE_PACING_GOVERNOR)
				            ? " + saturation auto-backoff"
				            : " (pinned)");
			}
			// #868 interplay: repaint presents released tokens nobody
			// consumed — drain the surplus or this wait returns instantly
			// for that many frames after every idle stretch.
			const uint32_t rp =
			    g_vk_repaint_presents_since_app.exchange(0, std::memory_order_relaxed);
			if (rp > 0) {
				uint32_t drained = 0;
				while (drained < rp + LATE_WEAVE_MAX_DEPTH &&
				       WaitForSingleObjectEx(target->dcomp_frame_latency_waitable, 0, TRUE) ==
				           WAIT_OBJECT_0) {
					drained++;
				}
				static bool logged_drain = false;
				if (!logged_drain && drained > 2) {
					logged_drain = true;
					U_LOG_W("#912: drained %u surplus bridge tokens after repaints "
					        "(#868 interplay; logged once)",
					        drained);
				}
			}
			// Drag-shallow (see the struct field): clamp the queue to 1 while
			// the present origin is moving, restore governor depth after.
			const bool origin_moving =
			    os_monotonic_get_ns() < target->origin_motion_until_ns;
			if (origin_moving != target->drag_shallow) {
				IDXGISwapChain2 *ds2 = NULL;
				if (target->dcomp_swapchain != NULL &&
				    SUCCEEDED(target->dcomp_swapchain->QueryInterface(
				        __uuidof(IDXGISwapChain2), (void **)&ds2)) &&
				    ds2 != NULL) {
					// Governor mode: restore to the CURRENT effective —
					// a transition that fired mid-drag was skipped and
					// would otherwise be lost.
					int restore = (dxr_vk_bridge_pacing_mode() ==
					               DXR_VK_BRIDGE_PACING_GOVERNOR)
					                  ? g_lw_gov_vk_bridge.effective
					                  : target->dcomp_pacing_depth;
					if (restore < 1) {
						restore = 1;
					}
					if (!origin_moving) {
						target->dcomp_pacing_depth = restore;
					}
					ds2->SetMaximumFrameLatency(origin_moving ? 1 : (UINT)restore);
					ds2->Release();
					if (origin_moving) {
						// Reducing the cap does not revoke banked
						// tokens — drain them, or the next waits
						// return instantly and the queue stays deep.
						int drained = 0;
						while (drained < LATE_WEAVE_MAX_DEPTH &&
						       WaitForSingleObjectEx(
						           target->dcomp_frame_latency_waitable, 0,
						           TRUE) == WAIT_OBJECT_0) {
							drained++;
						}
					}
					target->drag_shallow = origin_moving;
					static bool logged_shallow = false;
					if (origin_moving && !logged_shallow) {
						logged_shallow = true;
						U_LOG_W("#912: origin moving (window drag) — bridge "
						        "queue clamped to 1 for phase snap; "
						        "governor depth restored when the drag ends "
						        "(logged once)");
					}
				}
			}
			const uint64_t wait_t0 = os_monotonic_get_ns();
			const DWORD wr =
			    WaitForSingleObjectEx(target->dcomp_frame_latency_waitable, 100, TRUE);
			const uint64_t wait_t1 = os_monotonic_get_ns();
			const bool wait_blocked = (wait_t1 - wait_t0) > 2000000; // >2 ms
			// Catch-up guard: if the LAST frame overran its period (GPU
			// contention pushed the weave past a tick) the pipeline is
			// already a vsync behind — tick-aligning now waits for yet
			// another tick and turns one late pickup into a dropped frame.
			// Measured on the iGPU: align-always put 20% of frames at
			// 2 vsyncs (60 -> 51 fps) with identical per-frame GPU cost.
			// Skip the align once; the queue slack absorbs the late frame
			// and the next on-time frame re-aligns.
			static uint64_t s_last_pace_done_ns;
			const double cu_period_ns =
			    (target->period_hint_ns > 0.0) ? target->period_hint_ns : 16.7e6;
			const bool running_late =
			    s_last_pace_done_ns != 0 &&
			    (double)(wait_t1 - s_last_pace_done_ns) > cu_period_ns * 1.15;
			if (wr == WAIT_TIMEOUT) {
				// Occlusion, not saturation (see on_wait_timeout).
				g_lw_gov_vk_bridge.on_wait_timeout();
			} else if (!wait_blocked && !running_late && !origin_moving &&
			           g_lw_gov_vk_bridge.align_ok()) {
				// Instant release (banked token, unknown phase): align to
				// the DComp compositor tick so the weave gets a constant
				// phase. A BLOCKING release is already tick-aligned — a
				// clock wait on top adds a whole period (measured on the
				// D3D legs: 2x-period intervals + spurious backoff).
				late_weave_wait_compositor_clock(target->period_hint_ns);
			}
			s_last_pace_done_ns = os_monotonic_get_ns();
		}
		// Round-robin through the bridge ring. No WSI to acquire from.
		// vkQueueWaitIdle in the compositor's render path covers the GPU
		// fence; D3D11's IDXGIKeyedMutex::AcquireSync in dcomp_present
		// flushes the writer caches before D3D11 reads the shared resource.
		target->dcomp_ring_idx = (target->dcomp_ring_idx + 1) % DCOMP_RING;
		target->current_index = target->dcomp_ring_idx;
		if (target->dcomp_readback) {
			// #2708: an earlier readback copy may still read this image.
			dcomp_rb_wait_image(target, target->current_index);
		}
		*out_index = target->current_index;
		return XRT_SUCCESS;
	}
#endif

#ifdef XRT_OS_ANDROID
	// LOXR-730/733: Adreno does NOT report VK_ERROR_OUT_OF_DATE_KHR on device
	// rotation, so without this the swapchain would stay at the launch
	// orientation's extent forever (portrait 1600x2560 <-> landscape 2560x1600).
	// The Leia weave must map 1:1 to the panel, so a stale extent breaks the
	// weave in whichever orientation we did NOT launch in. Poll the surface
	// extent each acquire and recreate the target (with preTransform=IDENTITY)
	// when it flips. vkGetPhysicalDeviceSurfaceCapabilitiesKHR is cheap.
	{
		VkSurfaceCapabilitiesKHR caps;
		VkResult cres = vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
		    vk->physical_device, target->surface, &caps);
		if (cres == VK_SUCCESS && caps.currentExtent.width != UINT32_MAX &&
		    caps.currentExtent.width != 0 && caps.currentExtent.height != 0 &&
		    (caps.currentExtent.width != target->width ||
		     caps.currentExtent.height != target->height)) {
			// #1074: the extent changing is NOT proof the DEVICE rotated.
			// In a freeform / split-screen window the surface follows the
			// WINDOW, so an aspect-crossing resize (1000x1500 -> 1500x1000)
			// swaps the extent on a display that never moved. Ask the
			// display, whose extent in the current rotation rides along
			// with the window rect (#1034). Diagnostic only here — this leg
			// recreates on ANY extent change, which is what a resize needs;
			// what was wrong was calling every one of them a rotation.
			bool disp_landscape = false;
			const char *why = "window resize";
			if (android_globals_get_display_landscape(&disp_landscape)) {
				const int now_landscape = disp_landscape ? 1 : 0;
				if (target->last_display_landscape >= 0 &&
				    target->last_display_landscape != now_landscape) {
					why = "device rotation";
				}
				target->last_display_landscape = now_landscape;
			} else {
				// Nothing published a rect (no window-geometry extension):
				// no rotation signal exists, so say so rather than guess.
				why = "extent change";
			}
			U_LOG_W("HW_XFORM: surface extent %ux%u -> %ux%u (%s), recreating target",
			        target->width, target->height, caps.currentExtent.width,
			        caps.currentExtent.height, why);
			xrt_result_t rret = comp_vk_native_target_resize(
			    target, caps.currentExtent.width, caps.currentExtent.height);
			if (rret != XRT_SUCCESS) {
				U_LOG_E("Failed to recreate target swapchain on rotation");
				return rret;
			}
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	// Late-weave pacing: block until the PREVIOUS present hit glass before
	// starting this frame. Everything downstream (record, weave with a fresh
	// eye prediction, submit, present) then runs inside the current refresh
	// interval and the FIFO present queue never accumulates depth — the VK
	// twin of the D3D11 waitable-swapchain pacing. Timeout covers occluded
	// windows where presents stop reaching glass.
	if (dxr_late_weave_enabled() && target->last_present_id != 0) {
		PFN_vkWaitForPresentKHR wait_fn = target_present_wait_fn(target);
		if (wait_fn != nullptr) {
			// #850: at depth L>1 pace on the present L-1 back instead of
			// the latest one, restoring L-1 frames of overlap.
			const uint64_t relax = (uint64_t)(vk_late_weave_max_latency() - 1);
			const uint64_t wait_id =
			    target->last_present_id > relax ? target->last_present_id - relax : 0;
			if (wait_id != 0) {
				VkResult wres =
				    wait_fn(vk->device, target->swapchain, wait_id, 100ull * 1000 * 1000);
				const uint64_t weave_qpc =
				    (target->present_qpc_ring_id[wait_id % 8] == wait_id)
				        ? target->present_qpc_ring[wait_id % 8]
				        : 0;
				if (wres == VK_SUCCESS && weave_qpc != 0) {
					LARGE_INTEGER now2, freq2;
					QueryPerformanceCounter(&now2);
					QueryPerformanceFrequency(&freq2);
					target->measured_r_ns = (uint64_t)(
					    (double)((uint64_t)now2.QuadPart - weave_qpc) *
					    1000000000.0 / (double)freq2.QuadPart);
				}
			}
		}
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	// #2060: the same pacing on desktop Linux — block until the previous
	// present hit glass, so record + weave + present run inside one refresh.
	if (target->last_present_id != 0) {
		PFN_vkWaitForPresentKHR wait_fn = target_present_wait_fn(target);
		if (wait_fn != nullptr) {
			// #2119: the depth comes from the governor — max(commit-to-glass
			// lag floor, slip level), base 1 — unless DXR_LATE_WEAVE_MAX_LATENCY
			// pins it or DXR_LATE_WEAVE_AUTOBACKOFF=0 holds it at the base.
			const bool lat_explicit = vk_late_weave_max_latency_explicit();
			if (!target->pw_pace_inited) {
				target->pw_pace_inited = true;
				target->pw_governing = !lat_explicit && dxr_late_weave_autobackoff();
				comp_fb_pace_init(&target->pw_pace, vk_late_weave_max_latency(), target->pw_governing);
				// The slip machine's "never resolved -> off" rule is for
				// feedback pacing; this tier has its own latch (below), and a
				// composited window's first depth-1 frames are all slips.
				target->pw_pace.ever_ok = true;
				// No banked level above the measured floor on this tier: on a
				// 58 fps app slipping from GPU jitter it bought no frames and
				// cost a full period of residual (#2119, second CI build).
				target->pw_pace.banked = 0;
				comp_lw_lag_init(&target->pw_lag);
			}
			const int depth = target_pw_depth(target);
			const uint64_t relax = (uint64_t)(depth - 1);
			const uint64_t wait_id = comp_fb_pace_wait_target(&target->pw_pace, target->last_present_id);
			if (wait_id != 0) {
				const uint64_t wait_t0 = os_monotonic_get_ns();
				const VkResult wres =
				    wait_fn(vk->device, target->swapchain, wait_id, 100ull * 1000 * 1000);
				const uint64_t now_ns = os_monotonic_get_ns();
				if (wres != VK_SUCCESS) {
					// Occluded / not reaching glass: not saturation.
					target->pw_last_frame_ns = 0;
				} else if (target->pw_governing) {
					// (a) lag floor where the feeder cannot correlate per
					// present (X11, no wp_presentation): a wait that blocked
					// returned at glass (+ wake-up), so now − commit is the lag.
					// A wait that did not block says only "already on glass".
					const uint64_t commit = (target->present_weave_ring_id[wait_id % 8] == wait_id)
					                            ? target->present_commit_ring_ns[wait_id % 8]
					                            : 0;
					if (!target->pw_lag_from_feedback && commit != 0 && now_ns > commit &&
					    now_ns - wait_t0 > 200ULL * 1000) {
						target_pw_note_lag(target, now_ns - commit,
						                   target->present_commit_queued[wait_id % 8], now_ns);
					}
					// (b) slip level: a paced frame interval over 1.55
					// periods is a vsync-doubled frame (Windows slip test).
					const uint64_t period_ns = comp_vk_native_target_vblank_period_ns(target);
					const uint64_t dt =
					    target->pw_last_frame_ns != 0 ? now_ns - target->pw_last_frame_ns : 0;
					{
						// Floor: raised by starvation (the wait is the frame),
						// lowered by slack (the waited-on present was already on
						// glass for a whole dwell). Both are free to measure.
						const int from = target_pw_depth(target);
						const uint32_t reverted = target->pw_lag.lowers_reverted;
						const enum comp_lw_lag_event le = comp_lw_lag_on_frame(
						    &target->pw_lag, dt, now_ns - wait_t0, period_ns, now_ns);
						if (le != COMP_LW_LAG_NONE) {
							comp_fb_pace_set_floor(&target->pw_pace, target->pw_lag.depth,
							                       now_ns);
							char why[160];
							if (le == COMP_LW_LAG_LOWERED_SLACK) {
								snprintf(why, sizeof(why),
								         "slack: %.0f%% of present waits < 0.1 period "
								         "over the dwell",
								         target->pw_lag.last_slack_share * 100.0);
							} else {
								snprintf(why, sizeof(why),
								         "starvation: the pacer's wait was the frame%s",
								         target->pw_lag.lowers_reverted != reverted
								             ? " — the last lowering was wrong, dwell "
								               "doubled"
								             : "");
							}
							target_pw_log_change(target, from, why, now_ns);
						}
					}
					if (period_ns != 0 && dt != 0 && dt < 250ULL * 1000 * 1000) {
						const int from = target_pw_depth(target);
						const enum comp_fb_pace_event e = comp_fb_pace_on_wait(
						    &target->pw_pace, !comp_lw_lag_is_slip(dt, period_ns),
						    now_ns - wait_t0, now_ns);
						if (target_pw_depth(target) != from) {
							target_pw_log_change(target, from,
							                     e == COMP_FB_PACE_DEEPER
							                         ? "saturation: slip-rate escalation"
							                         : "slip-level return probe",
							                     now_ns);
						} else if (e == COMP_FB_PACE_AT_CAP) {
							target->pw_cap_windows++;
							if (target->pw_cap_log_ns == 0 ||
							    now_ns - target->pw_cap_log_ns >
							        30ULL * 1000 * 1000 * 1000) {
								U_LOG_W(
								    "#2119: slip window at the depth cap (depth %d = "
								    "measured floor): "
								    "not escalating, a level above the floor buys no "
								    "frames here "
								    "(%u such windows so far)",
								    from, target->pw_cap_windows);
								target->pw_cap_log_ns = now_ns;
							}
						}
					}
					// Drain: never admit a frame with more of ours outstanding
					// than the depth allows — after a raise the frames admitted
					// at the lower depth would otherwise stay queued for good
					// (round 4: residual 2.97 periods for ~50 s after a revert).
					// Wayland only: X11 Present carries no tag of ours.
					if (target->pw_lag_from_feedback && target->present_fb != NULL) {
						const int d = target_pw_depth(target);
						uint64_t tag =
						    comp_lw_lag_drain_tag(target->pf_seq, target->pf_answered_seq, d);
						if (tag != 0) {
							target_feed_present_feedback(target); // count may be stale
							tag = comp_lw_lag_drain_tag(target->pf_seq,
							                            target->pf_answered_seq, d);
						}
						if (tag != 0) {
							const uint64_t ahead = target->pf_seq - target->pf_answered_seq;
							(void)comp_vk_native_present_feedback_wait(
							    target->present_fb, tag,
							    comp_fb_pace_timeout_ns(period_ns));
							target_feed_present_feedback(target);
							if (target->pw_drains++ == 0) {
								U_LOG_W(
								    "#2119: drained the present queue to depth %d "
								    "before admitting a "
								    "frame (%llu of ours were outstanding); further "
								    "drains are counted "
								    "on the #206 line",
								    d, (unsigned long long)ahead);
							}
						}
					}
					target->pw_last_frame_ns = now_ns;
				}
				if (wres == VK_SUCCESS) {
					target->present_wait_timeouts = 0;
					target->present_wait_ever_ok = true;
					if (!target->present_wait_logged) {
						target->present_wait_logged = true;
						U_LOG_W(
						    "#902: late weave on VK_KHR_present_wait — pacing on present id "
						    "N-%llu hitting glass (%s)",
						    (unsigned long long)relax,
						    lat_explicit
						        ? "depth pinned by DXR_LATE_WEAVE_MAX_LATENCY, governor off"
						    : target->pw_governing
						        ? "depth governed (#2119): max(commit-to-glass lag floor, slip "
						          "level), "
						          "base 1, changes logged as '#2119: late-weave depth'"
						        : "governor off (DXR_LATE_WEAVE_AUTOBACKOFF=0), depth 1");
					}
					// #206 residual, only where no window-system feedback
					// measures it more exactly (wait return = glass + wake-up).
					const uint64_t started = (target->present_weave_ring_id[wait_id % 8] == wait_id)
					                             ? target->present_weave_ring_ns[wait_id % 8]
					                             : 0;
					if (target->present_fb == NULL && started != 0 && now_ns > started &&
					    now_ns - started < 200ULL * 1000 * 1000) {
						target->residual_ns = now_ns - started;
						target->residual_samples++;
						comp_residual_window_add(&target->residual_win, now_ns - started);
						late_weave_r_window_add(&target->la_rwin, now_ns - started); // #867
						// No feeder to call the trace (it logs from its pump).
						target_log_residual(target);
					}
				} else if (wres == VK_TIMEOUT && !target->present_wait_ever_ok &&
				           ++target->present_wait_timeouts >= 3) {
					// Never resolved once: the entry point exists but the
					// features were not enabled (an enable1 app), or the
					// WSI cannot report. Occlusion is not this case — that
					// only times out AFTER waits have succeeded.
					target->present_wait_latched_off = true;
					U_LOG_W(
					    "#902: VK_KHR_present_wait never resolved (3 timeouts, 0 successes) — "
					    "present_wait tier OFF for this session, the measured vblank grid takes "
					    "over");
				}
				// The weave starts now, after the pacing wait: the budget
				// and the residual measure from here.
				target->weave_start_ns = os_monotonic_get_ns();
			}
		}
	}

#endif

	/*
	 * An image a dropped fill acquired but never presented (see
	 * comp_vk_native_target_hold_unpresented) is still OURS: hand it out
	 * again instead of asking the presentation engine for another. Its
	 * acquire semaphore was already waited on (the dummy submit below ran
	 * for it), so nothing is waited here. Only for the image set it came
	 * from — a recreate bumps the generation and the old image is gone.
	 */
	if (target->held_valid) {
		target->held_valid = false;
		if (target->held_generation == target->generation && target->swapchain != VK_NULL_HANDLE &&
		    target->held_index < target->image_count) {
#ifdef XRT_OS_ANDROID
			// #2629: no acquire runs for a held image; its residual starts
			// at weave_start_ns, not at the dropped fill's old acquire.
			target->residual_start_ns = 0;
			target->acquire_ns = 0;
			target->acquire_wait_ns = 0;
#endif
			target->current_index = target->held_index;
			*out_index = target->current_index;
#ifdef XRT_OS_LINUX_DESKTOP
			// No acquire ran: the horizon starts at the weave stamp.
			target_note_app_weave_start(target, is_repaint);
#endif
			return XRT_SUCCESS;
		}
	}

	// Use the semaphore for acquire, then do a dummy submit that waits on it
	// to ensure the image is actually available before the compositor renders.
#ifdef XRT_OS_ANDROID
	target->residual_start_ns = 0; // set again once the acquire succeeds
	target->acquire_ns = 0;
	target->acquire_wait_ns = 0;
	uint64_t acq_begin_ns = os_monotonic_get_ns();
#endif
	VkResult res = vk->vkAcquireNextImageKHR(vk->device, target->swapchain, dxr_acquire_timeout_ns(), acq_sem,
	                                         VK_NULL_HANDLE, &target->current_index);
#ifdef XRT_OS_ANDROID
	uint64_t acq_end_ns = os_monotonic_get_ns();
	target->acquire_ns = acq_end_ns - acq_begin_ns;
#endif
	target_note_swap_result(target, res, TARGET_SWAP_ACQUIRE);
	if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
		// Swapchain invalidated (window resize, minimize, etc.) — recreate and retry
		U_LOG_I("Swapchain out of date, recreating");

#ifdef XRT_OS_WINDOWS
		// Present ids are per-swapchain; drop the harness (it lazily
		// re-arms on the new swapchain) and reset the id sequence.
		// MUST precede the guard: wl_teardown joins a thread that takes
		// swapchain_mutex.
		wl_teardown(target);
		target->present_id_counter = 0;
		target->last_present_id = 0;
#endif

		// #902: the grid's PHASE is meaningless across a new swapchain, but
		// the panel's period usually is not — reset_phase keeps the period so
		// the grid re-anchors on the first present instead of re-probing.
		// refresh_cycle_probed clears too: a recreate can follow a mode change.
		comp_vblank_grid_reset_phase(&target->vblank_grid);
		target->refresh_cycle_probed = false;
#ifdef XRT_OS_LINUX_DESKTOP
		comp_present_feedback_reset_phase(&target->pf_state);
		target->present_id_counter = 0; // present ids are per-swapchain (#2060)
		target->last_present_id = 0;
		target->pw_last_frame_ns = 0; // #2119: no interval across a recreate
		target->fb_pace_last_ns = 0;  // nor for feedback pacing
#endif

		{
			// Same lifetime guard as comp_vk_native_target_resize. This
			// path runs under the compositor lock, but the compositor
			// lock is exactly what the unlocked pacing does NOT hold —
			// and either recreate path can be the one that nulls the
			// handle under it.
			target_recreate_guard guard(target);

			vk->vkDeviceWaitIdle(vk->device);
			destroy_swapchain_views(target);

			// Destroy old swapchain BEFORE creating new one — MoltenVK requires
			// the native window to be free (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR).
			if (target->swapchain != VK_NULL_HANDLE) {
				vk->vkDestroySwapchainKHR(vk->device, target->swapchain, NULL);
				target->swapchain = VK_NULL_HANDLE;
			}

			xrt_result_t xret = create_swapchain(target);
			if (xret != XRT_SUCCESS) {
				// #1236: the old swapchain is already destroyed, so returning
				// here leaves target->swapchain NULL. On Android that is the
				// backgrounding race — the surface died between the
				// OUT_OF_DATE and this recreate — so latch, exactly as the
				// VK_ERROR_SURFACE_LOST_KHR path below does. Without the latch
				// the repaint thread comes straight back and acquires from a
				// NULL swapchain.
				U_LOG_E("Failed to recreate swapchain");
#ifdef XRT_OS_ANDROID
				if (dxr_surface_lost_latch_enabled() && !target->surface_lost) {
					target->surface_lost = true;
					U_LOG_W("swapchain recreate failed — output surface latched "
					        "LOST until the next surface generation (#1236)");
				}
#endif
				return XRT_ERROR_VULKAN;
			}
		}

		// #2095: a VK_SUBOPTIMAL_KHR first acquire DID acquire an image and
		// signalled acq_sem; the recreate above idled the device, so that
		// signal is now stale with nothing pending on it, and the retry
		// below may not re-signal a signalled binary semaphore
		// (VUID-vkAcquireNextImageKHR-semaphore-01286). Consume it the way
		// the host-wait path always did. Caller-owned semaphore only: the
		// target's own keeps its pre-existing behaviour byte for byte.
		if (res == VK_SUBOPTIMAL_KHR && acquire_sem != VK_NULL_HANDLE) {
			comp_vk_native_target_consume_acquire_signal(target, queue, acq_sem);
		}

		// Retry acquire with new swapchain. VK_SUBOPTIMAL_KHR IS a success
		// here: an image was acquired and acq_sem signalled, so treating it
		// as a failure would strand that signal (#2095 review) — the next
		// frame presents it and the swapchain is recreated on the following
		// acquire if it is still suboptimal.
#ifdef XRT_OS_ANDROID
		acq_begin_ns = os_monotonic_get_ns(); // the recreate is not an acquire block
#endif
		res = vk->vkAcquireNextImageKHR(vk->device, target->swapchain, dxr_acquire_timeout_ns(), acq_sem,
		                                VK_NULL_HANDLE, &target->current_index);
#ifdef XRT_OS_ANDROID
		acq_end_ns = os_monotonic_get_ns();
		target->acquire_ns += acq_end_ns - acq_begin_ns;
#endif
		target_note_swap_result(target, res, TARGET_SWAP_ACQUIRE_RETRY);
		if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
			U_LOG_E("Failed to acquire after swapchain recreation: %d", res);
#ifdef XRT_OS_ANDROID
			// #1236: same reasoning as the primary acquire path — a surface that
			// died under the recreate is unrecoverable without a new generation.
			if (res == VK_ERROR_SURFACE_LOST_KHR && dxr_surface_lost_latch_enabled() &&
			    !target->surface_lost) {
				target->surface_lost = true;
			}
#endif
			return XRT_ERROR_VULKAN;
		}
	} else if (res != VK_SUCCESS) {
#ifdef XRT_OS_ANDROID
		// #1146 secondary: the SurfaceView's surface is gone but the #507 poll
		// has not published the clear yet. Latch, so comp_vk_native_target_sync_surface
		// returns SURFACE_LOST on the following frames and the compositor skips
		// them — instead of hammering an abandoned BufferQueue at frame rate.
		// The latch is released by the next generation bump (clear or resume),
		// which is the same recovery edge sync_surface already implements.
		//
		// Narrow on purpose: only VK_ERROR_SURFACE_LOST_KHR is definitionally
		// unrecoverable without a new surface. Any other code keeps the old
		// retry-every-frame behaviour, so a transient failure can still heal.
		if (res == VK_ERROR_SURFACE_LOST_KHR && dxr_surface_lost_latch_enabled() && !target->surface_lost) {
			target->surface_lost = true;
			U_LOG_W(
			    "Failed to acquire swapchain image: %d — output surface latched LOST until the "
			    "next surface generation (#1146; setprop debug.dxr.surface_lost_latch 0 to "
			    "disable)",
			    res);
			return XRT_ERROR_VULKAN;
		}
#endif
		/*
		 * #1394: VK_TIMEOUT is only reachable when dxr_acquire_timeout_ns() has
		 * been armed, and it is NOT an error in the way the codes below it are
		 * — it means the presentation engine had no image ready inside the
		 * bound, which under FIFO is a normal (if slow) state. Falling into the
		 * generic branch would emit an unthrottled U_LOG_E every frame for as
		 * long as the condition lasted, i.e. exactly the error storm the knob's
		 * own documentation warns about. Report it at most once per 5 s, with a
		 * running count, and still fail the frame.
		 */
		if (res == VK_TIMEOUT || res == VK_NOT_READY) {
			static uint64_t s_timeouts = 0;
			static uint64_t s_last_log_ns = 0;
			const uint64_t now_ns = os_monotonic_get_ns();
			s_timeouts++;
			if (s_timeouts == 1 || now_ns - s_last_log_ns > 5ULL * 1000 * 1000 * 1000) {
				s_last_log_ns = now_ns;
				U_LOG_W("#1394: vkAcquireNextImageKHR timed out (%llu so far) — the frame "
				        "is failed. Only reachable with the acquire bound armed; set it "
				        "to 0 to restore the unbounded wait.",
				        (unsigned long long)s_timeouts);
			}
			return XRT_ERROR_VULKAN;
		}
		U_LOG_E("Failed to acquire swapchain image: %d", res);
		return XRT_ERROR_VULKAN;
	}

#ifdef XRT_OS_ANDROID
	// #2629 Part 2: the #206 horizon starts HERE, after the acquire — a full
	// FIFO queue blocks the acquire, and the eye sample is taken after it.
	target->residual_start_ns = acq_end_ns;
	// #2629: a blocking acquire on a FIFO swapchain means the queue is full.
	if (dxr_queue_drain_enabled()) {
		comp_queue_drain_on_acquire_block(&target->qdrain, acq_end_ns - acq_begin_ns,
		                                  target->vblank_grid.period_ns, acq_end_ns);
	}
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	/*
	 * The #206 horizon starts HERE, after the acquire, as on Android (#2629):
	 * a FIFO acquire blocks until the desktop releases a buffer, and the eye
	 * sample the horizon is for is taken after it (the DP weaves later still).
	 * Counted in, it overstated the published horizon by the acquire wait and
	 * inflated the grid tier's weave budget. With feedback pacing bounding the
	 * queue the acquire rarely blocks, so the two stamps then nearly agree.
	 */
	if (dxr_horizon_after_acquire()) {
		target->horizon_start_ns = os_monotonic_get_ns();
	}
	target_note_app_weave_start(target, is_repaint);
#endif

	if (acquire_sem != VK_NULL_HANDLE) {
		// #2095 / ADR-055: the caller's semaphore now carries one pending
		// signal, which the caller's first batch on the image waits on the
		// GPU. No dummy submit, no vkQueueWaitIdle — that pair is exactly
		// the acquire-side host drain the chain exists to remove.
		if (out_acquire_sem_signalled != NULL) {
			*out_acquire_sem_signalled = true;
		}
		*out_index = target->current_index;
		return XRT_SUCCESS;
	}

	// Wait for the acquired image to be available by doing a dummy submit
	// that waits on the image_available semaphore.
	VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	VkSubmitInfo wait_submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &target->image_available,
	    .pWaitDstStageMask = &wait_stage,
	};
	// #868: whichever queue the CALLER owns — the app frame uses the app's,
	// a repaint uses the runtime-owned one. Never mix: a VkQueue is externally
	// synchronised and the runtime cannot serialise the app's own submits.
#ifdef XRT_OS_ANDROID
	// #1905: retried once on -3 — a lost wait leaves image_available signalled
	// and unwaited, which poisons the next acquire on this semaphore.
	comp_vk_native_queue_submit_retry(vk, queue, &wait_submit, VK_NULL_HANDLE, "acquire-wait");
#else
	vk->vkQueueSubmit(queue, 1, &wait_submit, VK_NULL_HANDLE);
#endif
#ifdef XRT_OS_ANDROID
	const uint64_t wait_begin_ns = os_monotonic_get_ns();
#endif
	vk->vkQueueWaitIdle(queue);
#ifdef XRT_OS_ANDROID
	// #2629: on the runtime-owned queue (a repaint) nothing but the image's
	// release fence can be outstanding here — FIFO backpressure, not weave
	// work, so it stays out of the budget like the acquire. On the app's
	// queue the wait also covers the app's own GPU work, which the weave
	// genuinely waits on, so it stays in.
	target->acquire_wait_ns = is_repaint ? os_monotonic_get_ns() - wait_begin_ns : 0;
#endif

	*out_index = target->current_index;
	return XRT_SUCCESS;
}

uint32_t
comp_vk_native_target_get_image_count(struct comp_vk_native_target *target)
{
	return target != NULL ? target->image_count : 0;
}

#ifdef XRT_OS_ANDROID
VkResult
comp_vk_native_queue_submit_retry(
    struct vk_bundle *vk, VkQueue queue, const VkSubmitInfo *submit, VkFence fence, const char *site)
{
	VkResult res = vk->vkQueueSubmit(queue, 1, submit, fence);
	if (res != VK_ERROR_INITIALIZATION_FAILED) {
		return res;
	}
	os_nanosleep(1000 * 1000);
	res = vk->vkQueueSubmit(queue, 1, submit, fence);

	static std::atomic<uint64_t> s_retries{0};
	static std::atomic<uint64_t> s_recovered{0};
	const uint64_t n = ++s_retries;
	const uint64_t ok = (res == VK_SUCCESS) ? ++s_recovered : s_recovered.load();
	if (n == 1 || n % 100 == 0) {
		U_LOG_W(
		    "#1905: vkQueueSubmit returned VK_ERROR_INITIALIZATION_FAILED at %s — retried after 1 ms: "
		    "%d (%llu retries so far, %llu recovered). Mitigation for the shared-GSL-context submit "
		    "race; logged first + every 100th.",
		    site, (int)res, (unsigned long long)n, (unsigned long long)ok);
	}
	return res;
}
#endif

xrt_result_t
comp_vk_native_target_present(struct comp_vk_native_target *target, VkQueue queue, bool counted)
{
	return comp_vk_native_target_present_ex(target, queue, counted, VK_NULL_HANDLE);
}

xrt_result_t
comp_vk_native_target_present_ex(struct comp_vk_native_target *target,
                                 VkQueue queue,
                                 bool counted,
                                 VkSemaphore wait_sem)
{
	struct vk_bundle *vk = target->vk;

	// Witness counts at the dispatch point so the DComp-bridge path (which
	// never reaches the WSI present below) is counted too — the whole point
	// of the witness is holding on paths the latency harness cannot see.
	//
	// #1394: not for an uncounted present. That one exists only to hand a
	// dropped frame's swapchain image back, and a frame that never became
	// pixels must not appear in the witness's population.
	if (counted) {
		g_frame_witness_vk.count_present();
	}

#ifdef XRT_OS_WINDOWS
	if (target->dcomp_active) {
		return dcomp_present(target, queue, wait_sem);
	}
#endif

	// Host-wait callers pass VK_NULL_HANDLE: they drained (vkQueueWaitIdle /
	// a fence) before presenting, so there is nothing to wait. #2095 / ADR-055
	// chained callers pass the semaphore their final batch signals, and have
	// waited nothing on the host.
	VkPresentInfoKHR present_info = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
	    .waitSemaphoreCount = wait_sem != VK_NULL_HANDLE ? 1u : 0u,
	    .pWaitSemaphores = wait_sem != VK_NULL_HANDLE ? &wait_sem : NULL,
	    .swapchainCount = 1,
	    .pSwapchains = &target->swapchain,
	    .pImageIndices = &target->current_index,
	};

#ifdef XRT_OS_WINDOWS
	// Tag this present with a VkPresentIdKHR when either consumer needs it:
	// the weave-latency harness (waiter thread timestamps scanout) or the
	// late-weave pacer (acquire waits on the previous id hitting glass).
	struct wl_harness *wl = wl_get(target);
	uint64_t wl_id = 0;
	VkPresentIdKHR present_id = {};
	// #1394: an uncounted present is never tagged — a present id issued for a
	// dropped frame would be waited on and timed as if it had reached glass.
	if (counted && (wl != nullptr || dxr_late_weave_enabled()) &&
	    target_present_wait_fn(target) != nullptr) {
		wl_id = ++target->present_id_counter;
		present_id.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
		present_id.swapchainCount = 1;
		present_id.pPresentIds = &wl_id;
		present_info.pNext = &present_id;
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	// #2060: tag the present with a VkPresentIdKHR for the present_wait tier
	// (Linux twin of the Windows block above). Never for an uncounted present.
	uint64_t pw_id = 0;
	// Captured now: the counted-present block below consumes weave_start_ns.
	const uint64_t pw_weave_start = target_horizon_start(target);
	VkPresentIdKHR pw_present_id = {};
	if (counted && present_info.pNext == NULL && target_present_wait_fn(target) != nullptr) {
		pw_id = ++target->present_id_counter;
		pw_present_id.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
		pw_present_id.swapchainCount = 1;
		pw_present_id.pPresentIds = &pw_id;
		present_info.pNext = &pw_present_id;
	}
#endif

	/*
	 * #902: tag the present so the driver RECORDS its timing.
	 *
	 * vkGetPastPresentationTimingGOOGLE only reports presents that carried a
	 * VkPresentTimesInfoGOOGLE — an untagged present is simply not recorded,
	 * which is why the feeder can read a valid refresh period and still never
	 * receive a single observation. That failure is silent and looks exactly
	 * like an idle panel.
	 *
	 * desiredPresentTime stays 0: we are asking for FEEDBACK, not scheduling.
	 * Supplying a target here would make the driver hold the frame, which is
	 * the opposite of what late weave wants.
	 *
	 * Mutually exclusive with the VkPresentIdKHR chain above by construction —
	 * that one only builds on a path where present_wait resolved, and this
	 * extension only matters where it did not.
	 */
	VkPresentTimeGOOGLE present_time = {};
	VkPresentTimesInfoGOOGLE present_times = {};
	// #1394: uncounted ⟹ no presentID and no residual_ring slot. This ring is
	// exactly what comp_vk_native_target_weave_to_scanout_ns() derives the #206
	// horizon from, so anchoring a dropped frame here would feed the vendor
	// predictor a scanout that never happened.
	if (counted && vk->has_GOOGLE_display_timing && present_info.pNext == NULL) {
		present_time.presentID = ++target->display_timing_present_id;
		present_time.desiredPresentTime = 0;
		present_times.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
		present_times.swapchainCount = 1;
		present_times.pTimes = &present_time;
		present_info.pNext = &present_times;
		// Remember when THIS present's weave began, so the timing record the
		// driver publishes for this id can be turned into a real residual.
		const uint32_t slot = present_time.presentID % 16;
		target->residual_ring[slot].id = present_time.presentID;
		target->residual_ring[slot].weave_start_ns = target->weave_start_ns;
#ifdef XRT_OS_LINUX_DESKTOP
		target->residual_ring[slot].weave_start_ns = target_horizon_start(target);
#endif
#ifdef XRT_OS_ANDROID
		// #2629: on Android the published #206 horizon is post-acquire weave
		// start -> actual present (a blocking acquire is not horizon the eye
		// sample has to cover). weave_start_ns when no acquire ran (held image).
		if (target->residual_start_ns != 0) {
			target->residual_ring[slot].weave_start_ns = target->residual_start_ns;
		}
		target->residual_start_ns = 0;
#endif
	}

#ifdef XRT_OS_LINUX_DESKTOP
	// #902: ask the window system to report THIS present (Wayland: a
	// wp_presentation.feedback on the commit the WSI makes inside
	// vkQueuePresentKHR below; X11 reports every present without asking).
	// Uncounted presents are not tagged, for the same reason as above.
	// #206 forward: remember this weave's statement under its own key, for the
	// present time that will come back (present timing or wp_presentation).
	uint64_t fwd_seq = 0;
	if (counted && target->fwd_pending) {
		fwd_seq = ++target->fwd_seq;
		comp_weave_pf_record_weave(&target->fwd, fwd_seq, target->fwd_start_ns, target->fwd_stated_ns,
		                           &target->fwd_all, false);
	}
	target->fwd_pending = false;
	uint64_t pf_req_seq = 0;
	if (counted && target->present_fb != NULL) {
		pf_req_seq = ++target->pf_seq;
		target->pf_ring[pf_req_seq % 16].fwd_seq = fwd_seq;
		target->pf_ring[pf_req_seq % 16].seq = pf_req_seq;
		target->pf_ring[pf_req_seq % 16].weave_start_ns = target_horizon_start(target);
		target->pf_ring[pf_req_seq % 16].aimed_vblank_ns = target->lw_aimed_vblank_ns;
		target->pf_ring[pf_req_seq % 16].commit_ns = 0;
		target->pf_ring[pf_req_seq % 16].display_ns = target->la_frame_display_ns;
		// #2119: the ACTUAL number of our presents still outstanding at this
		// commit (not depth - 1: the swapchain lets the app run further
		// ahead). Drain the feedback first so the count is current.
		if (target->pw_governing) {
			target_feed_present_feedback(target);
		}
		const uint64_t prev = pf_req_seq - 1;
		const uint32_t outstanding =
		    prev > target->pf_answered_seq ? (uint32_t)(prev - target->pf_answered_seq) : 0;
		target->pf_ring[pf_req_seq % 16].queued_ahead = outstanding;
		target->pw_last_outstanding = outstanding;
		comp_vk_native_present_feedback_request(target->present_fb, pf_req_seq);
	}
	target->lw_aimed_vblank_ns = 0;

#ifdef VK_NATIVE_HAVE_PRESENT_TIMING
	// True present times: ask THIS present for IMAGE_FIRST_PIXEL_OUT, under a
	// VkPresentId2KHR. When the present_wait tier already tagged it, the same
	// id goes in both structs, so the two can never disagree about the frame.
	uint64_t pt_id = 0;
	VkPresentTimingInfoEXT pt_info = {};
	VkPresentTimingsInfoEXT pt_infos = {};
	VkPresentId2KHR pt_id2 = {};
	if (counted && target->pt_active) {
		pt_id = pw_id != 0 ? pw_id : ++target->present_id_counter;
		pt_info.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
		pt_info.timeDomainId = target->pt_domain_id;
		pt_info.presentStageQueries = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
		pt_infos.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
		pt_infos.pNext = present_info.pNext;
		pt_infos.swapchainCount = 1;
		pt_infos.pTimingInfos = &pt_info;
		pt_id2.sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR;
		pt_id2.pNext = &pt_infos;
		pt_id2.swapchainCount = 1;
		pt_id2.pPresentIds = &pt_id;
		present_info.pNext = &pt_id2;
		const uint32_t slot = (uint32_t)(pt_id % 16);
		target->pt_ring[slot].id = pt_id;
		target->pt_ring[slot].weave_start_ns = target_horizon_start(target);
		target->pt_ring[slot].fwd_seq = fwd_seq;
		target->pt_ring[slot].display_ns = target->la_frame_display_ns;
	}
#endif
	target->la_frame_display_ns = 0; // one present carries it (counted or not)
#endif

	VkResult res = vk->vkQueuePresentKHR(queue, &present_info);
	target_note_swap_result(target, res, TARGET_SWAP_PRESENT);
#ifdef XRT_OS_ANDROID
	// #2629: book the vblank this present will be shown at, from where it
	// actually returned — every present, counted or not (a #1394 recycle
	// still takes a vblank). An overrun moves it later; the next weave then
	// aims past it instead of landing on it.
	if ((res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) && dxr_grid_rate_cap_enabled()) {
		const uint64_t before = target->lw_last_shown_vblank_ns;
		const uint64_t ret_ns = os_monotonic_get_ns();
		const uint64_t shown = comp_grid_rate_cap_on_present(&target->vblank_grid, before, ret_ns);
		const uint64_t p = target->vblank_grid.period_ns;
		if (shown != 0 && before != 0 && p != 0 && shown > before + p + p / 2) {
			target->cap_late++; // skipped a vblank: an overrun (or a slow producer)
		}
		target->lw_last_shown_vblank_ns = shown;
	}
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	const uint64_t present_ret_ns = os_monotonic_get_ns();
	if (pf_req_seq != 0) {
		target->pf_ring[pf_req_seq % 16].commit_ns = present_ret_ns;
	}
#endif

	// #868/#902: anchor the vblank grid on what actually reached the panel.
	// After the present, so the driver has the record; best-effort, so a
	// failure here never affects the present's own result.
	//
	// #1394: "what actually reached the panel" is the whole point, so an
	// uncounted present anchors nothing — neither the grid nor the weave-cost
	// budget the late-weave sleep aims with. target->weave_start_ns is left
	// alone; the next weave overwrites it before the next counted present.
	if (counted && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {
		target_feed_vblank_grid(target);

		/*
		 * #902: update the weave-cost budget the late-weave sleep aims with.
		 *
		 * Decaying high-water rather than a mean, because this is a deadline:
		 * overshooting the vblank costs a whole refresh, undershooting costs
		 * only a little staleness. Rise immediately to any larger cost; decay
		 * ~2% per frame so a cheaper scene is followed within a second or so
		 * without chasing individual dips.
		 */
		if (target->weave_start_ns != 0) {
			uint64_t cost = os_monotonic_get_ns() - target->weave_start_ns;
#ifdef XRT_OS_LINUX_DESKTOP
			// A blocking acquire is the queue, not the weave (as #2629 on Android).
			if (target->horizon_start_ns > target->weave_start_ns) {
				const uint64_t queue_ns = target->horizon_start_ns - target->weave_start_ns;
				if (queue_ns < cost) {
					cost -= queue_ns;
				}
			}
			target->horizon_start_ns = 0;
#endif
#ifdef XRT_OS_ANDROID
			// #2629: a blocking acquire is the queue, not the weave. Left in,
			// it inflated the budget until the grid tier stopped pacing.
			// Part of the rate cap: debug.dxr.grid_rate_cap 0 keeps the old
			// cost (acquire included) so the off arm is the old pacing exactly.
			if (dxr_grid_rate_cap_enabled()) {
				const uint64_t queue_ns = target->acquire_ns + target->acquire_wait_ns;
				if (queue_ns < cost) {
					cost -= queue_ns;
				}
				target->cap_acq_sum_ns += target->acquire_ns;
				target->cap_acq_n++;
				if (target->acquire_wait_ns != 0) {
					target->cap_wait_sum_ns += target->acquire_wait_ns;
					target->cap_wait_n++;
				}
			}
			target->acquire_ns = 0;
			target->acquire_wait_ns = 0;
#endif
			// Ignore absurd samples: a preempted thread or a swapchain
			// recreate mid-frame is not a weave cost.
#ifdef XRT_OS_ANDROID
			// #2629: with the rate cap, the budget is the p90 of the last 32
			// weave costs — a deadline estimate one long frame cannot
			// triple (the high-water went 3.45 -> 12.80 ms in one phase).
			if (dxr_grid_rate_cap_enabled()) {
				if (cost < 100ULL * 1000 * 1000) {
					comp_weave_budget_add(&target->wbudget, cost);
					target->weave_cost_ns = target->wbudget.p90_ns;
				}
			} else
#endif
			    if (cost < 100ULL * 1000 * 1000) {
				if (cost > target->weave_cost_ns) {
					target->weave_cost_ns = cost;
				} else {
					target->weave_cost_ns -= target->weave_cost_ns / 50;
				}
			}
			target->weave_start_ns = 0;
		}
	}

#ifdef XRT_OS_LINUX_DESKTOP
	if (pw_id != 0 && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {
		target->last_present_id = pw_id;
		target->present_weave_ring_id[pw_id % 8] = pw_id;
		target->present_weave_ring_ns[pw_id % 8] = pw_weave_start;
		target->present_commit_ring_ns[pw_id % 8] = present_ret_ns; // #2119 lag
		// X11 / uncorrelated feedback: present_wait only proves glass for the
		// id the pacer waited on, so depth - 1 is the bound it guarantees
		// (the Wayland path above counts the real outstanding presents).
		target->present_commit_queued[pw_id % 8] = (uint32_t)(target_pw_depth(target) - 1);
		if (!target->pw_lag_from_feedback) {
			target->pw_last_outstanding = target->present_commit_queued[pw_id % 8];
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	if (wl_id != 0 && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {
		target->last_present_id = wl_id;
		target->last_present_weave_qpc = target->weave_mark_qpc;
		target->present_qpc_ring_id[wl_id % 8] = wl_id;
		target->present_qpc_ring[wl_id % 8] = target->weave_mark_qpc;
		if (wl != nullptr) {
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			{
				std::lock_guard<std::mutex> lock(wl->mtx);
				if (wl->pending_weave_qpc != 0) {
					// #1048: trailing repaint field, same F-row shape as the
					// D3D11/D3D12 sites (F,seq,qpc_weave,qpc_present_ret,
					// present_count,repaint) so the offline parser can count
					// the two present populations apart.
					fprintf(wl->f, "F,%llu,%llu,%llu,%llu,%d\n", (unsigned long long)wl_id,
					        (unsigned long long)wl->pending_weave_qpc,
					        (unsigned long long)now.QuadPart, (unsigned long long)wl_id,
					        wl->pending_repaint ? 1 : 0);
					wl->pending_weave_qpc = 0;
					wl->pending_repaint = false;
					wl->rows_written++;
				}
				wl->ids.push_back(wl_id);
			}
			wl->cv.notify_one();
		}
	}
#endif

	if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
		return XRT_SUCCESS;
	}
	if (res != VK_SUCCESS) {
		U_LOG_E("Present failed: %d", res);
		return XRT_ERROR_VULKAN;
	}

	return XRT_SUCCESS;
}

void
comp_vk_native_target_get_dimensions(struct comp_vk_native_target *target,
                                      uint32_t *out_width,
                                      uint32_t *out_height)
{
	*out_width = target->width;
	*out_height = target->height;
}

void
comp_vk_native_target_get_current_image(struct comp_vk_native_target *target,
                                         uint64_t *out_image,
                                         uint64_t *out_view)
{
	*out_image = (uint64_t)(uintptr_t)target->images[target->current_index];
	*out_view = (uint64_t)(uintptr_t)target->views[target->current_index];
}

VkFormat
comp_vk_native_target_get_format(struct comp_vk_native_target *target)
{
	return target->format;
}

bool
comp_vk_native_target_images_sampled(struct comp_vk_native_target *target)
{
	return target != NULL && target->images_sampled;
}

bool
comp_vk_native_target_is_device_lost(struct comp_vk_native_target *target)
{
	return target != NULL && target->rb_submit_lost.lost;
}

bool
comp_vk_native_target_presents_alpha(struct comp_vk_native_target *target)
{
#ifdef XRT_OS_WINDOWS
	return target != NULL && target->alpha_capable;
#else
	(void)target;
	return true;
#endif
}

xrt_result_t
comp_vk_native_target_resize(struct comp_vk_native_target *target,
                               uint32_t width,
                               uint32_t height)
{
	struct vk_bundle *vk = target->vk;

	if (width == target->width && height == target->height) {
		return XRT_SUCCESS;
	}

#ifdef XRT_OS_WINDOWS
	// Transparent path: DComp bridge has no WSI surface/swapchain — the
	// dcomp DXGI swapchain and KMT-shared D3D11 textures (imported as
	// VkImages) are size-bound. Tear down the bridge and re-run
	// dcomp_setup at the new dimensions. target->views/images alias
	// dcomp_vk_view/image, and dcomp_destroy frees the underlying handles,
	// so we must NOT call destroy_swapchain_views here (would double-free)
	// and must NOT fall through to create_swapchain (target->surface is
	// VK_NULL_HANDLE in DComp mode → vkGetPhysicalDeviceSurfaceCapabilitiesKHR
	// would crash).
	if (target->dcomp_active) {
		if (target->hwnd == NULL) {
			U_LOG_E("DComp bridge resize: target->hwnd is NULL");
			return XRT_ERROR_VULKAN;
		}
		// Exclude the unlocked swapchain users for the whole rebuild: this
		// branch nulls target->views/images below, and the repaint replay
		// hands those straight to the vendor weaver.
		target_recreate_guard guard(target);
		vk->vkDeviceWaitIdle(vk->device);

		// IN-PLACE resize. Keep the D3D11 device + DComp device/target/visual
		// AND the composition swapchain object bound to the HWND — only the
		// size-bound resources change (ResizeBuffers on the swapchain + rebuild
		// the ring of KMT-shared textures / VkImage imports). The visual is
		// never unbound, so the window keeps showing content.
		//
		// REGRESSION FIX: the previous version called dcomp_destroy()+
		// dcomp_setup() here, which releases the visual/target (CreateTargetForHwnd
		// binding) and rebuilds the whole bridge. begin_frame polls GetClientRect
		// and calls this every frame the size changes, so during a live resize-drag
		// the visual was unbound/rebound every frame → the window was fully
		// transparent for the entire drag. ResizeBuffers preserves the binding.

		// 1. Release only the size-bound ring (VkImages/views/memory + shared D3D11,
		// or the #2708 readback route's VK-owned images + host buffers). The
		// readback route's worker presents what is queued first; it owns the
		// swapchain and the D3D11 context until it is idle.
		dcomp_rb_drain(target);
		dcomp_release_ring(target);
		for (uint32_t i = 0; i < DCOMP_RING; i++) {
			target->rb_img_valid[i] = false;
		}

		// 2. Resize the composition swapchain in place. The swapchain object (and
		// the visual->SetContent binding to it) survives ResizeBuffers; no back
		// buffer is held (dcomp_present releases it each frame) so this succeeds.
		// #870/#848 — ResizeBuffers must receive the creation flags or DXGI
		// fails it with E_INVALIDARG (the waitable flag is now among them).
		HRESULT hr = target->dcomp_swapchain->ResizeBuffers(
		    DCOMP_RING, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, target->dcomp_swapchain_flags);
		if (FAILED(hr)) {
			U_LOG_E("DComp bridge resize: ResizeBuffers(%ux%u) failed: 0x%08x", width, height, hr);
			return XRT_ERROR_VULKAN;
		}

		// 3. Rebuild the ring at the new size on the route this target already
		// took (dcomp_build_ring: NT-shared imports, or the #2708 readback
		// route) and republish images/views + dims. Visual/target/device
		// untouched.
		if (!dcomp_build_ring(target, width, height)) {
			U_LOG_E("DComp bridge resize: ring rebuild at %ux%u failed", width, height);
			return XRT_ERROR_VULKAN;
		}
		target->generation++; // #602: image set rebuilt — invalidate DP caches.
		if (target->dcomp_dcomp_device != NULL) { target->dcomp_dcomp_device->Commit(); }
		return XRT_SUCCESS;
	}
#endif

#ifdef XRT_OS_WINDOWS
	// Present ids are per-swapchain: drop the harness (it lazily re-arms on
	// the new swapchain) and reset the id sequence, exactly as the out-of-date
	// recreate in target_acquire does. MUST precede the guard — wl_teardown
	// joins a thread that takes swapchain_mutex.
	wl_teardown(target);
	target->present_id_counter = 0;
	target->last_present_id = 0;
#endif

	// #902: the grid's PHASE is meaningless across a new swapchain, but
	// the panel's period usually is not — reset_phase keeps the period so
	// the grid re-anchors on the first present instead of re-probing.
	// refresh_cycle_probed clears too: a recreate can follow a mode change.
	comp_vblank_grid_reset_phase(&target->vblank_grid);
	target->refresh_cycle_probed = false;
#ifdef XRT_OS_LINUX_DESKTOP
	comp_present_feedback_reset_phase(&target->pf_state);
	target->present_id_counter = 0; // present ids are per-swapchain (#2060)
	target->last_present_id = 0;
	target->pw_last_frame_ns = 0; // #2119: no interval across a recreate
#endif

	// The crash this exists to stop: below, target->swapchain is set to
	// VK_NULL_HANDLE before create_swapchain repopulates it, and the repaint
	// thread reads it unlocked in comp_vk_native_target_repaint_pace.
	target_recreate_guard guard(target);

	vk->vkDeviceWaitIdle(vk->device);

	destroy_swapchain_views(target);

	// Destroy old swapchain BEFORE creating new one — only one active
	// swapchain per surface is allowed (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR).
	// This matches the destroy-before-create pattern in target_acquire.
	if (target->swapchain != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, target->swapchain, NULL);
		target->swapchain = VK_NULL_HANDLE;
	}

	target->width = width;
	target->height = height;

	return create_swapchain(target); // bumps target->generation on success (#602)
}

uint32_t
comp_vk_native_target_get_generation(struct comp_vk_native_target *target)
{
	return target->generation;
}

void
comp_vk_native_target_hold_unpresented(struct comp_vk_native_target *target, uint32_t index)
{
#ifdef XRT_OS_WINDOWS
	if (target->dcomp_active) {
		return; // a bridge ring slot, not a WSI image: nothing to hand back
	}
#endif
	if (index >= target->image_count) {
		return;
	}
	target->held_valid = true;
	target->held_index = index;
	target->held_generation = target->generation;
}

void
comp_vk_native_target_set_current_index(struct comp_vk_native_target *target, uint32_t index)
{
	if (index < target->image_count) {
		target->current_index = index;
	}
}
