// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native Vulkan compositor implementation.
 * @author David Fattal
 * @ingroup comp_vk_native
 *
 * Follows the D3D11 native compositor pattern: direct Vulkan rendering +
 * display processor, no multi-compositor involvement. Uses the app's
 * VkDevice directly via vk_bundle (Monado's Vulkan wrapper).
 */

#include "comp_vk_native_compositor.h"
#include "comp_vk_native_deposit.h"
#include "hub_d3d11/comp_hub_d3d11.h"
#include "comp_vk_native_swapchain.h"
#include "comp_vk_native_target.h"
#include "comp_vk_native_renderer.h"
#include "comp_vk_native_alpha_probe.h"
#include "comp_vk_native_segments.h"
#include "comp_vk_native_async_handoff.h"

#include "util/comp_swapchain_ring.h"
#include "util/comp_cursor_look.h"
#include "util/comp_zone_tier1.h"
#include "util/comp_layer_accum.h"
#include "util/comp_bg2d.h"
// XR_DXR_depth_budget: the API-agnostic runner (validate -> analyse -> policy
// -> publish -> dump). Only the typed get_background_preview call stays here.
#include "util/comp_rear_budget.h"
#include "util/comp_lazy_transparency.h"
#include "util/comp_segments.h"
#include "util/comp_segments_route.h"
#include "util/comp_segments_view_size.h"
#include "util/comp_weave_screens.h"
#ifdef XRT_OS_WINDOWS
#include "util/comp_display_refresh_win.h"
#include "util/comp_texture_target_win32.h"   // ADR-060 texture target binding (#2721)
#include "util/comp_texture_target_drag_snap_win32.h" // #2725: drag snap of the reference window
#include "util/comp_dp_windowless_vk.h"       // ADR-060 windowless DP rule (#2721)
#include "util/comp_texture_target_screens.h" // ADR-060 coverage of the 3D screen (#2721)
#endif

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_handles.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_vulkan_includes.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_display_processor.h"
#include "xrt/xrt_display_processor_vk.h"

#include "vk/vk_helpers.h"
#include "vk/vk_hud_blend.h"
#include "vk/vk_local2d_composite.h"

#include "util/u_rendering_modes.h"
#include "util/u_logging.h"
#include "util/u_window_visibility.h"
#include "util/u_setting.h"
#include "util/u_vk_queue_lock.h"
#include "util/u_weave_scope.h"
#include "util/u_display_mode_hold.h"
#include "util/u_window_visibility.h"
#include "util/u_debug.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_hud.h"
#include "os/os_time.h"
#include "util/u_eye_history.h" // N6 Part 1 (#2144): eyes sampled at a target time
#include "os/os_threading.h"
#ifdef XRT_OS_ANDROID
#include <sys/system_properties.h>
#endif

#include "math/m_api.h"
#include "util/u_color_encoding.h"
#include "util/u_tiling.h"
#include "util/u_canvas.h"
#include "util/u_capture_intent.h"
#include "util/u_cursor_depth.h"
#include "util/u_repaint_gate.h"
#include "util/u_fill_thread_win.h"
#include "util/u_image_capture.h"
#include <displayxr_mcp/mcp_capture.h>

/*
 * Multi-screen segments (ADR-047 D2): the in-process Vulkan compositor weaves a
 * window that spans screens per segment on desktop Linux (M2) and on Windows
 * (M6). Everywhere else (Android, macOS) a window is never segmented.
 */
#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_WINDOWS)
#define VK_NATIVE_HAVE_SEGMENTS 1
#endif

// STB_IMAGE_WRITE_STATIC scopes all stbi_write_* to this TU so linking
// alongside other compositors that also implement stb doesn't produce
// duplicate symbols.
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty_interface.h"
#endif

#ifdef XRT_OS_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "d3d11/comp_d3d11_window.h"
// #918 Phase 3 — the shared `weave placement:` line, plus the canonical reason
// tokens. This compositor DOES have an output-device split (VK-1, #1178), but
// every call into the transport goes through hub_d3d11/comp_hub_d3d11.h; what is
// needed here are the reason tokens and, since VK-1b, the PLANE indices the
// plane pass stages against. Both are macros — still no direct bridge call.
#include "d3d/d3d_weave_placement.h"
#include "comp_split_gate.h"
#include "comp_xbridge.h"
#endif

#ifdef XRT_OS_MACOS
#include "vk_native/comp_vk_native_window_macos.h"
#include <IOSurface/IOSurface.h>
#endif

#ifdef XRT_OS_LINUX_DESKTOP
#include "vk_native/comp_vk_native_window_xcb.h"
#include "os/os_display_scale.h"
#include "util/u_x11_scale.h"
#endif

#ifdef XRT_OS_ANDROID
// #1037/#1033: the app publishes its window's on-screen rect through
// android_globals (XR_DXR_android_surface_binding); we consume it for both the
// DP weave phase and the per-window Kooima canvas.
#include "android/android_globals.h"
// #1401: the container-scaled tell itself, shared with the state tracker.
#include "android/android_mini_window_tell.h"

/*
 * #1905: mid-frame fills — the repaint loop may fill at panel rate while the
 * app is mid-frame. Android-only by construction: every block it adds is
 * behind this one macro, so no other platform compiles a byte of it. (A
 * separate macro, rather than bare XRT_OS_ANDROID, only so the platform-neutral
 * logic can be compile-checked off-device with -DVK_MIDFRAME_FILL=1.)
 */
#define VK_MIDFRAME_FILL 1
#endif

// Direct-scanout present path (ST-5539). Only compiled when the bundle carries
// the display + acquire-xlib platform (CMake: XRT_HAVE_XLIB_XRANDR); the whole
// direct branch below is gated on the same macro so its symbols exist.
#if defined(VK_USE_PLATFORM_XLIB_XRANDR_EXT) && defined(VK_USE_PLATFORM_DISPLAY_KHR)
#define DXR_HAVE_DIRECT_SCANOUT
#include "vk_native/comp_vk_native_window_direct.h"
#endif

// Wayland windowed weaving (#817): the window's absolute position comes from
// the compositor-published session-bus geometry service, since Wayland never
// tells a client where its surface sits. D-Bus is optional; without it the
// Wayland path weaves display-scoped as before.
#if defined(XRT_HAVE_WAYLAND) && defined(XRT_HAVE_DBUS)
#define DXR_HAVE_WL_GEOM
#include "vk_native/comp_vk_native_wl_geom.h"
#include "vk_native/comp_vk_native_wl_move_sync.h"
// THE logical->device conversion + the 1:1 decision (#1595/#1596).
#include "util/u_wayland_geom.h"
#endif

#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef XRT_OS_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

// Decoupled presentation (#833): same env the targets read. On a transparent
// session the DP's alpha-gate flattens against the captured desktop (plugin
// #116), so the post-weave Local2D composite must flatten too instead of
// emitting DWM-dependent alpha.
DEBUG_GET_ONCE_BOOL_OPTION(present_opaque, "DXR_PRESENT_OPAQUE", false)
//! Restore the old per-frame generation bump on the split/hub zone publish (A/B only).
DEBUG_GET_ONCE_BOOL_OPTION(vk_zone_wish_seq_perframe, "DXR_ZONE_WISH_SEQ_PERFRAME", false)
// #862 — clip the Local2D composite to the pixels where it is not the
// identity. On by default; DXR_L2D_CLIP=0 restores the full-region pass for
// A/B measurement (the win is GPU fill, so compare GPU busy time, not the
// frame-stage timer — that stage also spans the submit + whole-frame wait).
DEBUG_GET_ONCE_BOOL_OPTION(local2d_clip, "DXR_L2D_CLIP", true)
// Lazy transparency: a transparency-CAPABLE session only runs the DP's
// transparency machinery (desktop capture, compose-under, alpha-gate) while its
// content actually carries alpha < 1. On by default where the DP supports
// set_transparency_active; DXR_LAZY_TRANSPARENCY=0 keeps it active for the
// whole session (the pre-slot behaviour) for A/B measurement.
DEBUG_GET_ONCE_BOOL_OPTION(lazy_transparency, "DXR_LAZY_TRANSPARENCY", true)
// D3D11 hub DIRECT route: do not host-wait the compose submit in layer_commit
// (the hub already GPU-waits the deposit timeline); retire it one frame later
// instead. OPT-IN for now (DXR_VK_HUB_DEFER_COMPOSE_WAIT=1) until it has run on
// Windows hardware; unset or 0 keeps the per-frame host wait.
// Windows-only in effect (the hub is). See comp_vk_native_renderer_set_defer_wait.
#ifdef XRT_OS_WINDOWS
DEBUG_GET_ONCE_BOOL_OPTION(vk_hub_defer_compose_wait, "DXR_VK_HUB_DEFER_COMPOSE_WAIT", false)
#endif

// Frame pipelining (#837): per-stage CPU timing of the windowed layer_commit
// path — where does the non-GPU-busy frame time go? Accumulates per stage and
// logs a one-line summary ~1/sec (WARN so it survives the hot-path filter).
DEBUG_GET_ONCE_BOOL_OPTION(frame_stage_timing, "DXR_FRAME_STAGE_TIMING", false)

/*!
 * #837 timing knob, reachable on Android.
 *
 * DEBUG_GET_ONCE_BOOL_OPTION resolves through u_setting, which on Android looks
 * up the system property `debug.xrt.<NAME>`. PROP_NAME_MAX is 32 INCLUDING the
 * NUL, so a name has 31 usable characters and that prefix eats 10 — leaving 21.
 * "DXR_FRAME_STAGE_TIMING" is 22, so `debug.xrt.DXR_FRAME_STAGE_TIMING` is 32
 * and cannot be found. Nothing logs and nothing errors; the knob just reads as
 * unset, which is exactly how it behaved when it was needed on device.
 *
 * The short alias below (28 chars) fits. Env still wins, per the resolution
 * order in u_setting.h. 33 of the runtime's 80 option knobs have this problem;
 * the census in docs/roadmap/control-panel-performance-settings.md lists them.
 */
static bool
dxr_frame_stage_timing_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		on = debug_get_bool_option_frame_stage_timing() ? 1 : 0;
#ifdef XRT_OS_ANDROID
		if (on == 0) {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.frame_stage_timing", sp) > 0 &&
			    (sp[0] == '1' || sp[0] == 't' || sp[0] == 'T' || sp[0] == 'y' ||
			     sp[0] == 'Y')) {
				on = 1;
			}
		}
#endif
	}
	return on == 1;
}

enum vk_frame_stage
{
	VK_FSTAGE_PRE = 0,   // commit entry → pre-DP cmd recorded (renderer, accum, crops)
	VK_FSTAGE_PREFLUSH,  // pre-DP submit (+ queue drain on the host-wait path; submit only under the #2095 chain)
	VK_FSTAGE_WEAVE,     // xrt_display_processor_process_atlas (SDK-internal submit, + its own wait if it has one)
	VK_FSTAGE_POSTWAIT,  // post-weave queue drain (host-wait path only; ~0 under the chain — nothing is waited)
	VK_FSTAGE_COMPOSITE, // Local2D composite + HUD record + submit (+ fence wait on the host-wait path only)
	                     // #2095: under the chain no stage contains GPU completion — that is observed at the
	                     // NEXT commit's wait on this frame's fence (the #1905 trace's wsync_prev / #1962 drain).
	VK_FSTAGE_PRESENT,   // comp_vk_native_target_present (bridge copy + DXGI Present)
	VK_FSTAGE_COUNT
};

struct vk_frame_timing
{
	uint64_t stage_ns[VK_FSTAGE_COUNT];
	uint32_t frames;
	uint64_t last_log_ns;
};

static void
vk_frame_timing_add(struct vk_frame_timing *t, enum vk_frame_stage s, uint64_t t0, uint64_t t1)
{
	t->stage_ns[s] += t1 - t0;
}

static void
vk_frame_timing_flush(struct vk_frame_timing *t, uint64_t now)
{
	t->frames++;
	if (t->last_log_ns == 0) {
		t->last_log_ns = now;
		return;
	}
	if (now - t->last_log_ns < 1000000000ull || t->frames == 0) {
		return;
	}
	const double per = 1.0e-6 / (double)t->frames; // ns → ms per frame
	// NB the label: this stage spans the composite + HUD RECORDING *and* the
	// submit and whole-frame GPU drain, so at a paced frame rate it mostly
	// measures the wait, not the composite. Reading it as "composite cost"
	// invites optimising the wrong thing (#862) — name it for what it is.
	U_LOG_W("[FRAME_STAGES] n=%u pre=%.2f preflush=%.2f weave=%.2f postwait=%.2f composite+wait=%.2f "
	        "present=%.2f (ms/frame)",
	        t->frames, t->stage_ns[VK_FSTAGE_PRE] * per, t->stage_ns[VK_FSTAGE_PREFLUSH] * per,
	        t->stage_ns[VK_FSTAGE_WEAVE] * per, t->stage_ns[VK_FSTAGE_POSTWAIT] * per,
	        t->stage_ns[VK_FSTAGE_COMPOSITE] * per, t->stage_ns[VK_FSTAGE_PRESENT] * per);
	memset(t->stage_ns, 0, sizeof(t->stage_ns));
	t->frames = 0;
	t->last_log_ns = now;
}

/*!
 * Minimal settings struct for Vulkan compositor.
 */
struct comp_vk_settings
{
	struct
	{
		uint32_t width;
		uint32_t height;
	} preferred;

	int64_t nominal_frame_interval_ns;
};

/*!
 * VK-1b (#1178) — depth of the plane pass's command-buffer ring. See
 * `plane_cmd` for why it is a ring rather than one buffer freed per frame.
 */
#define VK_SPLIT_PLANE_CMD_RING 3

/*!
 * #2095 / ADR-055 — the in-process weave-sync ring: frames in flight on the
 * GPU semaphore chain (pre batch → self-submitting DP → post batch → present).
 * Slot count: VK_WEAVE_SYNC_RING, bounded by the target's image count.
 */
#define VK_WEAVE_SYNC_RING 2
/*!
 * Bound on every wait against a ring fence (#925: no unbounded waits). ONE
 * second, deliberately shorter than the 2 s hand-off expiry (#1394,
 * weave_hand): a slot that does not retire is reported and the ring latched
 * off while the frame's requester is still waiting, so the ring's bounded
 * recovery resolves BEFORE the abandon path can declare the weave wedged. A
 * fence that is still pending after 1 s is a GPU that is not coming back,
 * not a slow frame (a whole chained frame is a few ms of GPU time).
 */
#define VK_WEAVE_SYNC_WAIT_NS (1ULL * 1000 * 1000 * 1000)

struct vk_weave_sync_slot
{
	//! Signalled by the slot's post batch — proves the whole chain retired.
	VkFence fence;
	//! Acquire → pre batch (the target's image_available, per slot).
	VkSemaphore image_available;
	//! Pre batch → DP (set_weave_sync wait).
	VkSemaphore pre_sem;
	//! DP → post batch (set_weave_sync signal).
	VkSemaphore post_sem;
	//! Post batch → vkQueuePresentKHR.
	VkSemaphore present_sem;
	//! The two batches, parked until the fence retires (they are pending).
	VkCommandBuffer cmd_pre, cmd_post;
	VkCommandPool pool;
	//! Commit serial of the frame in flight (the swapchain read-serial key).
	uint64_t serial;
	bool in_flight; //!< fence submitted and not yet observed signalled + reset
};

struct vk_weave_sync_ring
{
	/*!
	 * Leaf lock: ring bookkeeping + the swapchain read serials. Taken by the
	 * frame path under c->mutex and by the app thread (xrWaitSwapchainImage,
	 * swapchain destroy, the top of layer_commit) WITHOUT c->mutex. Never
	 * take c->mutex or weave_hand.mutex while holding it. A fence wait may
	 * run under it: every waiter is waiting the same GPU work, so holding
	 * it across the wait only serialises waiters that would block anyway.
	 */
	struct os_mutex mutex;
	struct vk_weave_sync_slot slot[VK_WEAVE_SYNC_RING];
	uint32_t count, next;
	//! Monotone commit serial (0 = none yet), assigned when a slot is taken.
	//! There is deliberately NO "highest retired serial" shortcut: the serve
	//! queue toggles between the runtime-owned queue (non-blocking serve) and
	//! the app's (blocking), so frame N+1's fence retiring on one queue says
	//! nothing about frame N's post batch on the other. "No in-flight slot
	//! carries the serial" is the only sound test (the ring is 2 deep).
	uint64_t serial;
	bool created;     //!< ring resources exist
	bool failed;      //!< creation failed or a slot never retired: host-wait path for the session
	bool dp_declined; //!< the DP returned false from set_weave_sync: host-wait path for this DP
	int last_mode;    //!< enum vk_weave_sync_mode, for the on-change log
	uint64_t last_warn_ns;
	uint64_t wait_prev_ema_ns; //!< TRACE: the app thread's wait on the previous chained weave at commit
};

/*!
 * The Vulkan native compositor structure.
 */
struct comp_vk_native_compositor
{
	//! Base type - must be first!
	struct xrt_compositor_native base;

	//! The device we are rendering for.
	struct xrt_device *xdev;

	//! Vulkan bundle (initialized from app's VkDevice via vk_init_from_given).
	struct vk_bundle vk;

	//! Queue family index.
	uint32_t queue_family_index;

	//! Output target (VkSwapchainKHR).
	struct comp_vk_native_target *target;

	//! Renderer for layer compositing.
	struct comp_vk_native_renderer *renderer;

	//! VK-0 (#1178): the app's VkDevice has VK_KHR_timeline_semaphore enabled.
	//! Read only by the deposit, which cannot exist without it.
	bool app_timeline_semaphores;

	//! ADR-039: the app's VkDevice has VK_KHR_win32_keyed_mutex enabled.
	//! Read only by the deposit's same-adapter sync rung.
	bool app_keyed_mutex;

	//! Accumulated layers for the current frame.
	struct comp_layer_accum layer_accum;

#ifdef VK_MIDFRAME_FILL
	/*!
	 * #1905: the APP's private accumulator. On Android the app thread
	 * accumulates into this (begin_frame / layer_begin / layer_* / discard,
	 * none of which hold c->mutex) and layer_commit publishes it into
	 * @ref layer_accum under c->mutex. layer_accum is therefore only ever
	 * written under the lock, so a fill may read it at any moment — including
	 * while the app is mid-frame, which is what lets the repaint loop drop the
	 * app_frame_in_progress bail. Without this a mid-frame fill reads
	 * layer_count / Local2D / zone rects while the app rewrites them
	 * (vk_composite_local_2d's reuse_twod path), and a 2D-over app flickers
	 * its overlay at fill rate.
	 */
	struct comp_layer_accum layer_stage;
#endif

	//! Compositor settings.
	struct comp_vk_settings settings;

#ifdef XRT_OS_WINDOWS
	//! Window handle (either from app or self-created).
	void *hwnd;

	//! Self-created window (NULL if app provided window).
	struct comp_d3d11_window *own_window;

	//! True if we created the window ourselves.
	bool owns_window;

	/*!
	 * @name #918 output-device split (VK-1, #1178)
	 *
	 * Non-NULL ⟹ the weave, the repaint tick and the present live on the
	 * SCANOUT adapter and this compositor's Vulkan display processor and
	 * Vulkan target were never created. Everything the split owns is behind
	 * the opaque handle — see hub_d3d11/comp_hub_d3d11.h.
	 * @{
	 */
	struct comp_hub_d3d11 *split;

#ifdef XRT_OS_WINDOWS
	/*!
	 * DXR_HUB_FILL — the present-paced fill on the hub, run by the repaint
	 * thread WITHOUT c->mutex (see vk_hub_fill_tick).
	 *
	 * @ref life guards the lifetime of @ref split against that fill: the fill
	 * holds it (try-lock) while it uses the hub; vk_split_retire_locked takes it
	 * around comp_hub_d3d11_retire. Lock order: c->mutex -> dp_swap_mutex ->
	 * life -> the hub's own mutex. The fill never takes c->mutex or
	 * dp_swap_mutex while it holds @ref life.
	 */
	struct
	{
		volatile LONG on; //!< set once at create, after the hub is wired
		struct os_mutex life;
		bool fire_logged;
	} hub_fill;
#endif

	//! Packed LUID of the VkPhysicalDevice — the split's gate and the
	//! `weave placement:` line both need it, resolved once.
	uint64_t render_packed_luid;

	/*!
	 * The canonical short reason the ONE `weave placement:` line prints when
	 * the split is not running, and what `[RENDER] split=0 reason=` names.
	 * NULL while the split is active.
	 */
	const char *split_off_reason;

	/*!
	 * The compose-wait mode last logged for the hub route (0 = never logged,
	 * else 1 + enum vk_hub_compose_wait). One WARN when the split is first
	 * driven, then only on a change (e.g. the hub leaving DIRECT) — never per
	 * frame.
	 */
	int hub_compose_wait_logged;

	/*!
	 * Kept so the RETIRE can build the Vulkan weaver the split skipped, and
	 * the Vulkan target with it. Not read while the split is up.
	 */
	void *dp_factory_vk_saved;
	bool transparent_background_saved;
	uint32_t queue_index_saved;
	void *app_hwnd_saved;

	/*!
	 * @name VK-1b (#1178) — the bridge PLANES.
	 *
	 * Under the split the 2D flattens cannot stay in their private VkImage
	 * scratches: their pixels have to reach the scanout adapter. They are
	 * therefore redirected into deposit-backed, NT-shared D3D11 textures
	 * (comp_vk_deposit_plane_ensure) that the flatten renders straight into.
	 *
	 * The framebuffer is compositor-owned rather than deposit-owned because it
	 * is built over the local2d flatten RENDER PASS, which lives here.
	 * @{
	 */
	VkFramebuffer plane_bd_fb;
	//! The view plane_bd_fb was built over — rebuilt when the plane realloc.
	VkImageView plane_bd_fb_view;
	VkFramebuffer plane_l2d_fb;
	VkImageView plane_l2d_fb_view;

	/*!
	 * The plane pass records into its own command buffers, and it may not free
	 * or reset one that is still executing — nor may it WAIT for one, which is
	 * the whole invariant of this ladder. So they ride a small ring whose entries
	 * are recycled against the deposit's TIMELINE: each submit signals a value,
	 * and an entry is reusable once `vkGetSemaphoreCounterValue` has passed the
	 * value that entry last signalled. That query does not block.
	 *
	 * Three deep because the deposit ring is two and the bridge's egress is
	 * three; in practice entry N is long retired by the time the ring comes back
	 * round, and an entry that is somehow still busy costs a SKIPPED plane update
	 * for one frame (the bridge change-skips and the previous backdrop stands),
	 * never a stall and never a torn plane.
	 */
	VkCommandPool plane_cmd_pool;
	VkCommandBuffer plane_cmd[VK_SPLIT_PLANE_CMD_RING];
	uint64_t plane_cmd_value[VK_SPLIT_PLANE_CMD_RING];
	uint32_t plane_cmd_next;
	/*!
	 * #1406 — the window-space (HUD) pass's own ring, recycled the same way.
	 * Separate storage rather than a shared ring: both passes run on the same
	 * frame, so sharing entries would let one starve the other into a skip.
	 */
	VkCommandPool ws_cmd_pool;
	VkCommandBuffer ws_cmd[VK_SPLIT_PLANE_CMD_RING];
	uint64_t ws_cmd_value[VK_SPLIT_PLANE_CMD_RING];
	uint32_t ws_cmd_next;
	//! #2340 — the PQ re-encode pass's own ring, recycled the same way.
	VkCommandPool pq_cmd_pool;
	VkCommandBuffer pq_cmd[VK_SPLIT_PLANE_CMD_RING];
	uint64_t pq_cmd_value[VK_SPLIT_PLANE_CMD_RING];
	uint32_t pq_cmd_next;
	/*!
	 * Last frame's composite region. A change means the panel-sized plane holds
	 * stale pixels outside the new region, so the whole surface is re-cleared and
	 * every egress slot is told it owes a full refresh (#918 review F4).
	 */
	uint32_t plane_region_w, plane_region_h;
	//! @}
	//! @}
#endif

#ifdef XRT_OS_MACOS
	//! macOS window helper (self-owned or external view).
	struct comp_vk_native_window_macos *macos_window;

	//! True if we created the window ourselves.
	bool owns_window;
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	//! XCB window helper (self-owned, hosted class). NULL when the app
	//! supplied its own window via XR_DXR_xlib_window_binding (handle class).
	struct comp_vk_native_window_xcb *xcb_window;

	//! Connection + window id handed to the target as the type-erased hwnd.
	//! Stored here (outlives the target) so the surface's borrowed connection
	//! stays valid for the target's lifetime.
	struct comp_vk_native_xcb_handle xcb_handle;

	//! True if we created the window ourselves.
	bool owns_window;

#ifdef DXR_HAVE_DIRECT_SCANOUT
	//! Direct-scanout backend (owns the acquired connector + display-plane
	//! surface). Non-NULL only when DXR_LINUX_DIRECT_SCANOUT opted in AND the
	//! acquire succeeded; NULL means we stayed on the XCB path. ST-5539.
	struct comp_vk_native_window_direct *direct_window;
#endif
#ifdef XRT_HAVE_WAYLAND
	//! True when the app supplied a Wayland surface (XR_DXR_wayland_surface_binding)
	//! instead of an X11 window — the target builds a VkWaylandSurfaceKHR.
	bool use_wayland;
	//! wl_display* + wl_surface* handed to the target as the type-erased hwnd.
	struct comp_vk_native_wayland_handle wayland_handle;
	/*!
	 * Live app-declared surface size (XR_DXR_wayland_surface_binding spec v2,
	 * XrWaylandSurfaceGeometryDXR + xrSetWaylandSurfaceGeometryDXR).
	 *
	 * This is the Wayland substitute for the XCB `query_geometry` poll, and it
	 * has to come from the app: a wl_surface has no intrinsic size, the WSI
	 * answers `currentExtent == UINT32_MAX`, and the buffer this compositor
	 * attaches is what DEFINES the surface — so a guess does not mis-size the
	 * window, it RESIZES it. Only the app has seen the xdg_toplevel.configure,
	 * and the compositor-side geometry service cannot bootstrap the value
	 * because Mutter lists a window only once it has a mapped buffer.
	 *
	 * Written by the app thread inside
	 * comp_vk_native_compositor_set_wayland_surface_geometry, read by the
	 * compositor thread in begin_frame; both take @p mutex. 0 = never declared,
	 * which keeps the pre-v2 panel-sized behaviour.
	 */
	uint32_t wl_declared_width;
	uint32_t wl_declared_height;
#endif
#ifdef DXR_HAVE_WL_GEOM
	//! Compositor-side window-geometry provider (#817). NULL when the session
	//! bus is unreachable; the provider itself degrades to "no data" when the
	//! GNOME Shell extension is absent.
	struct comp_vk_native_wl_geom *wl_geom;
	/*!
	 * #1748: the per-commit frame tag that lets the GNOME extension show each
	 * frame at the position it was woven for during a compositor move (move
	 * sync). Created whenever the extension supports it; NULL when it does
	 * not, or with DXR_WL_MOVE_SYNC=0 — the drag-lattice path.
	 */
	struct comp_vk_native_wl_move_sync *wl_move_sync;
	/*!
	 * Move-sync state, all written under c->mutex by the weave. The repaint
	 * loop reads @ref wl_ms_moving and @ref wl_ms_last_weave_ns WITHOUT the
	 * lock as a hint only, and re-checks under it (like repaint.armed).
	 */
	struct
	{
		//! The last snapshot said the extension syncs this window.
		bool active;
		//! ...and a move grab is running on it: re-weave every refresh.
		bool moving;
		//! When the last weave (app frame or fill) chose its origin.
		uint64_t last_weave_ns;
		//! The position the weave in progress was woven for (logical).
		bool have_pending;
		int32_t pending_x, pending_y;
		//! One-shot log guards.
		bool logged_active, logged_fill;
	} wl_ms;
#endif
#endif

	//! Shared texture VkImage (imported from HANDLE).
	VkImage shared_image;

	//! Shared texture memory.
	VkDeviceMemory shared_memory;

	//! Shared texture image view.
	VkImageView shared_view;

	//! True if shared texture mode is active.
	bool has_shared_texture;

	//! Shared texture HANDLE (Win32).
	void *shared_texture_handle;

#ifdef XRT_OS_WINDOWS
	/*!
	 * ADR-060 texture target binding (XR_DXR_win32_window_binding v9, #2721 —
	 * the vk_native twin of comp_d3d12_compositor::tt): the reference window
	 * + rect the app draws the shared texture at. TWO slots under `mutex`,
	 * because an engine locates frame N+1 on its game thread while its render
	 * thread is inside xrEndFrame N:
	 *  - `frame`: written only by xrEndFrame; the weave, the canvas, the zone
	 *    anchor and the state reply read it (resolved live, at weave time);
	 *  - `locate`: written only by xrLocateViews for the duration of that
	 *    locate; only the window metrics read it, falling back to `frame`.
	 * `frame.bound` is set at create and never changes. `windowless` = the
	 * primary DP is windowless and phases from set_present_origin;
	 * `anchor_fallback` = it is the windowHandle-bound DP of SPEC_VERSION 8.
	 * The reference window is only read, never handed to a DP.
	 */
	struct
	{
		struct os_mutex mutex;
		struct comp_texture_target frame;
		struct comp_texture_target locate;
		bool locate_valid;
		bool windowless;
		bool anchor_fallback;
		//! The session screen's DP registry entry (system-owned): the windowless DP source.
		const struct xrt_dp_registry_entry *entry;
		//! The windowless primary DP's screen origin, desktop device px.
		int32_t panel_left;
		int32_t panel_top;
		//! The imported shared texture's size (the clamp of every resolve).
		uint32_t tex_w;
		uint32_t tex_h;
		bool clamp_warned;
		bool origin_logged;
		bool anchor_offset_warned;
		//! The resolve the last weave-path metrics read used (weave thread
		//! only): the state reply reports exactly what the weave was fed.
		struct comp_texture_target_resolved weave_r;
		struct comp_texture_target weave_named;
		//! weave_r was taken at the top of this frame's shared-texture
		//! branch: the weave path's metrics read reuses it (one resolve).
		bool weave_fresh;
		//! Windowless path: the target is wholly on another screen since
		//! this time (0 = it is not), for the lens wish's 0.5 s dwell.
		uint64_t off_panel_since_ns;
		//! The last coverage logged (cov + 1), and the flat fill's one WARN.
		int coverage_logged;
		bool flat_unavailable_warned;
		//! What the last woven bound frame used (under `mutex`).
		struct comp_texture_target_state state;
		//! #2725: phase-snaps user drags of the reference window while the
		//! windowless DP weaves the target (NULL: not armed — anchor fallback,
		//! or a DP without the snap_window_rect slot).
		struct comp_tt_drag_snap *drag_snap;
	} tt;
#endif

	//! Command pool for display processor factory.
	VkCommandPool cmd_pool;

	//! Generic Vulkan display processor (vendor-agnostic weaving).
	struct xrt_display_processor *display_processor;

	//! The DP's output survives a display-server resample
	//! (XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE). Read at DP creation and again
	//! whenever the head's rendering mode changes (sim_display's answer
	//! follows its output mode: INTERLACED needs 1:1) — never per frame.
	//! Relaxes the #1595 / #1831 refuse-rather-than-resample gates (M2).
	bool dp_tolerates_resample;
	//! The rendering-mode index @ref dp_tolerates_resample was last read at.
	uint32_t dp_caps_mode_index;
	//! ADR-066 C1: the slot-table generation the caps above were read under (a
	//! 3D-mode switch remaps slot 1 without moving the index).
	uint32_t dp_caps_mode_gen;
	//! vk_make_dp_vk called the factory (whether or not it succeeded).
	bool dp_create_attempted;

	/*!
	 * #1484 — the atlas encoding last DECLARED to `display_processor` via base
	 * slot 14, as an `int` so `-1` can mean "unknown / never declared". The
	 * weave sites assert it before every `process_atlas` and the asserter
	 * no-ops on no change: the declaration is a per-frame contract but the
	 * value is stable, and these are per-frame paths (same shape as the D3D11
	 * service's `weave_dp_encoding`). Reset to `-1` wherever the DP pointer
	 * moves — a fresh DP's state is unknown.
	 */
	int dp_atlas_encoding_latched;

	/*!
	 * #2340 DXR_ATLAS_ENCODING=pq (experimental, needs DXR_ATLAS_FORMAT=rgb10a2).
	 *
	 * Vulkan DP path: @ref pq_dp_asked is the DP the `accepts_atlas_encoding`
	 * answer in @ref pq_dp_accepts belongs to (NULL = not asked; reset
	 * wherever the DP pointer moves, like @ref dp_atlas_encoding_latched).
	 * @ref pq_atlas_now says the atlas the DP is about to read holds PQ code
	 * values — set per APP frame, kept across a repaint (which replays the
	 * same, already encoded, atlas) — and is what
	 * @ref vk_native_atlas_encoding declares.
	 *
	 * Split path: the split's D3D11 DP is asked once (@ref pq_split_checked);
	 * @ref pq_split_active while it weaves PQ.
	 */
	struct xrt_display_processor *pq_dp_asked;
	bool pq_dp_accepts;
	bool pq_atlas_now;
	bool pq_split_checked;
	bool pq_split_active;
	//! One WARN each, never per frame.
	bool pq_warned_format;
	bool pq_warned_override;
	bool pq_warned_pass;

	//! A 2D/3D request that arrived BEFORE the display processor existed (it is
	//! created lazily with the first target, while xrRequestDisplayRenderingModeDXR
	//! is legal from session begin). Applied right after creation. Without this the
	//! media player's idle-splash 2D borrow (#64) was silently lost on Android.
	bool hw3d_request_pending;
	bool hw3d_request_value;
	//! Whether a DP factory was handed to this compositor at all (Android
	//! in-process: none — the weaving DP is the multi-compositor's).
	bool dp_factory_available;

	//! Transparent-background present requested at create (XR_EXT_*_window_binding
	//! transparentBackgroundEnabled). The atlas/DP clear to alpha=0 and the
	//! present uses a transparent compositeAlpha. Cached for the macOS Local2D
	//! flat-2D-over-desktop rule (#568) in vk_composite_local_2d.
	bool transparent_background;

	/*!
	 * Lazy transparency (xrt_display_processor_vk::set_transparency_active).
	 * `alpha_probe` measures, per app frame, whether the atlas handed to the
	 * DP has any alpha < 1; `lazy` debounces that into DP transitions. Both
	 * NULL / disengaged ⟹ the DP's transparency stays active all session.
	 */
	struct comp_vk_alpha_probe *alpha_probe;
	struct comp_lazy_transparency lazy;

	/*!
	 * XR_DXR_depth_budget (rear depth budget).
	 *
	 * The weave thread pulls a small background preview from the VK DP (at
	 * most every 66 ms, and only when it advanced), analyses it, and feeds the
	 * policy; the app's locate thread reads the published triple through the
	 * runner's own lock, never @ref mutex.
	 *
	 * Ticked ONCE per app frame, from the pass that just handed the DP an
	 * atlas — never from a repaint, which replays RENDERING only and must not
	 * advance a per-frame state machine.
	 */
	struct comp_rear_budget rear_budget;

	//! Compose-under backdrop for the base-DP slot-16 seam (#1073). The
	//! out-of-process path produces this in comp_multi_system.c; in-process
	//! this is the same producer, so an Arch-A app (its own translucent
	//! window, no service overlay, no anti-tapjacking alpha clamp) gets the
	//! same opaque-band weave. Only ever populated when nothing else already
	//! claimed the slot — see vk_bg2d_backdrop.
	struct comp_bg2d_state bg2d;

	//! True when display is in 3D mode (weaver active). False = 2D passthrough.
	bool hardware_display_3d;

	//! Per-frame effective CONTENT layout (#542): the atlas grid actually
	//! painted and handed to the DP this frame — submission-derived,
	//! decoupled from hardware_display_3d. views == 0 until the first
	//! layer commit computes it.
	struct comp_vk_native_eff_layout eff_layout;

	//! True if app is legacy (no XR_DXR_display_info) — gates 0/1 key mode selection.
	bool legacy_app_tile_scaling;

	//! #1499 / ADR-065: the most views this session can fill, for the V / 0 / 1 key
	//! paths (comp_*_compositor_set_mode_fill_views); 0 = no limit.
	uint32_t mode_fill_views;

	//! System devices (for qwerty driver).
	struct xrt_system_devices *xsysd;

	//! Current frame ID.
	int64_t frame_id;

	//! Display refresh rate in Hz.
	float display_refresh_rate;

	//! #1264 S1: a repaint ("fill") is parked in vkWaitForFences with
	//! c->mutex RELEASED, its command buffer still executing. Set and cleared
	//! under c->mutex. Anything that frees an object a weave references must
	//! check it (multi-screen M2: the segment manager defers its releases).
	bool fill_parked;

	//! Last present origin handed to the DP (panel-relative px) — an origin
	//! change means the window is being dragged; the target clamps its queue
	//! shallow for the duration so the weave phase stays snapped (#912).
	int last_present_origin_x;
	int last_present_origin_y;
	bool have_last_present_origin;

	//! Last CLIENT-AREA size seen by @ref vk_update_present_origin, in panel
	//! pixels. Cached rather than re-queried because @ref vk_dp_canvas_rect
	//! runs immediately after that call on every weave and must add no window-
	//! system round trip of its own (an X11 `get_window_metrics` already costs
	//! a `xcb_get_geometry` + `xcb_translate_coordinates` per frame).
	uint32_t last_window_px_w;
	uint32_t last_window_px_h;
	bool have_last_window_size;

	//! Last canvas / view / submitted-tile sizes logged by the handle-app
	//! VIEW_DIMS line in layer_commit — logged on change only, never per frame.
	uint32_t view_dims_logged[7];

#ifdef XRT_OS_LINUX_DESKTOP
	//! One-shot guard for the X11 present-origin refusal WARN (see
	//! @ref vk_x11_present_origin_is_panel_native). Never per frame.
	bool warned_x11_origin_units;

#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	/*
	 * Wayland post-drag phase snap (#1609). A Wayland client cannot position
	 * itself, so the X11 per-step snap has no equivalent: the window is
	 * snapped ONCE, after the user drops it, through the compositor
	 * (WindowPlacement1). These fields track the drag.
	 */
	//! Last observed content origin, DEVICE px relative to the panel.
	int32_t wl_snap_last_x, wl_snap_last_y;
	bool wl_snap_have_last;
	//! Where this move started — the phase reference the DP is given.
	int32_t wl_snap_anchor_x, wl_snap_anchor_y;
	bool wl_snap_moving;    //!< a move is in progress
	//! #2071: the window-geometry publisher generation this compositor last
	//! re-synced to (comp_vk_native_wl_geom_publisher_generation).
	uint32_t wl_geom_publisher_gen_seen;
	//! A move request is out and its landing has not been read back yet.
	bool wl_snap_verify_pending;
	int32_t wl_snap_want_x, wl_snap_want_y; //!< what that request asked for
	uint32_t wl_snap_verify_polls;          //!< polls spent waiting for it to apply
	uint32_t wl_snap_still; //!< consecutive polls with an unchanged origin
	uint32_t wl_snap_tries; //!< move requests made for THIS settle (cap 2)
	bool warned_wl_snap_grab;
#endif
	//! Last SPAN_2D band count logged, so the line fires on change only.
	uint32_t last_offpanel_band_count;
	//! This frame was woven per screen (segments): its off-panel parts are
	//! the segment record's (each screen's DP, or flat), not SPAN_2D bands.
	bool frame_woven_per_screen;
	/*!
	 * #1748 measurement hook (DXR_WL_ORIGIN_STAMP=1): a host-visible buffer
	 * holding a barcode of this frame's present origin, copied into the
	 * top-left of the target after the weave so a compositor-side audit can
	 * compare where a frame is painted with where it was woven for.
	 */
	VkBuffer stamp_buffer;
	VkDeviceMemory stamp_memory;
	uint8_t *stamp_map;
	uint32_t stamp_seq;
	//! X11 placement quantum (#1588 follow-up): measured once, on the first
	//! snap request, by @ref vk_x11_placement_quantum. 0 = unknown, 1 = every
	//! device pixel is addressable, >1 = window origins land only on
	//! multiples of it (XWayland global scale). Never re-measured per frame.
	uint32_t x11_quantum;
	bool x11_quantum_measured;
	//! One-shot guards for the snap-path WARNs. Never per frame.
	bool warned_snap_units;
	bool warned_snap_lattice;
	bool warned_snap_no_lattice_point;
	//! One-shot: window-scoped metrics took the runtime-resolved panel origin over the DP's (0,0).
	bool warned_metrics_origin_override;
	//! One-shot: the Wayland surface turned out to be on an output that is not
	//! the 3D panel, so it has no panel-scoped metrics (#1596).
	bool warned_wl_window_off_panel;
	/*!
	 * #1595, desktop-Linux twin of @ref android_container_scaled: the display
	 * server cannot present our buffer to the panel 1:1, so the compositor
	 * degrades to flat 2D rather than weave into a resample. Set only on a
	 * transition — see @ref vk_linux_update_surface_not_1to1.
	 */
	bool linux_surface_not_1to1;
	/*!
	 * Auto hardware 2D on a flat stereo submission (util/u_mono_auto_2d.h):
	 * what the state tracker last asked for (@ref
	 * comp_vk_native_compositor_set_mono_2d_hold, app thread, plain write),
	 * and the state applied at the top of the composed frame. Applied, it is
	 * the same degrade as @ref linux_surface_not_1to1: hardware 2D through the
	 * hold below, the frame collapsed to tile 0, no weave.
	 */
	bool mono_2d_wanted;
	bool mono_2d_hold;
	/*!
	 * The session's own hardware 2D/3D choice, and whether a runtime degrade
	 * (@ref vk_linux_update_surface_not_1to1, or auto-2D on a flat submission
	 * — @ref mono_2d_hold) is holding the panel in 2D over it. Every request through
	 * @ref comp_vk_native_compositor_request_display_mode records the choice;
	 * while held it is not forwarded, and releasing the hold restores it —
	 * never a forced 3D. Under a vendor where the first explicit lens call
	 * takes ownership from the weaver (Leia srSDK, LeiaSR #266) that restore
	 * is the only thing that ever turns the lens back on.
	 * docs/specs/vendor/lens-preference-ownership.md.
	 */
	struct u_display_mode_hold display_mode_hold;
	//! One-shot: said once that the 1:1 gate has nothing to measure.
	bool warned_1to1_unknown;
	//! #1831: the X11 arm of the 1:1 gate has been evaluated (once — its
	//! inputs are the static desktop resolution in sys_info).
	bool x11_1to1_evaluated;
#endif // XRT_OS_LINUX_DESKTOP

#ifdef VK_NATIVE_HAVE_SEGMENTS
	/*!
	 * Multi-screen M2 (ADR-047 D2): per-screen segment DPs for a window that
	 * spans screens. @ref segments is created lazily, on the first weave
	 * after @ref comp_vk_native_compositor_set_screens, once the DP command
	 * pool exists. The window's desktop rect is cached by
	 * @ref vk_update_present_origin from the same metrics read the present
	 * origin uses, so segmentation costs no window-system round trip.
	 */
	struct comp_vk_native_segments *segments;
	struct xrt_screen_list *seg_screens; //!< heap copy; NULL = never set
	//! heap copy of the info @ref seg_screens was built from (its DP registry;
	//! #2305: not @ref sys_info, which stays as it was at session create)
	struct xrt_system_compositor_info *seg_sys_info;
	uint64_t seg_pinned_display_id;
	struct comp_seg_rect seg_window;
	bool have_seg_window;
	//! set_screens() handed over a new list; the manager is rebuilt on the
	//! next weave with no fill in flight.
	bool seg_rebuild;
	//! ADR-047 Amendment 8 (#2305, Windows): the screen whose DP
	//! display_processor is while the home screen is gone (screen_id 0 = the
	//! home's); kept across rebuilds.
	struct comp_segments_away seg_away;
	/*!
	 * #2218: the last weave found the window NOT wholly on the primary screen,
	 * so the compose step must not hand the app's image to the DP as-is
	 * (zero-copy) — the frame is composed into our atlas and woven per screen.
	 * Written by the weave, read by layer_commit, under seg_pub_mutex.
	 */
	bool seg_zero_copy_withheld;

	/*!
	 * Multi-screen M3: per-segment views. @ref seg_pub is the segment table
	 * the weave last took (count 0 = not split) — what xrLocateViews
	 * frames each segment's views from; @ref seg_route is which of the
	 * committed frame's views belong to which segment (set by the state
	 * tracker at xrEndFrame). Both cross threads (app thread vs weave), so
	 * they — and the @ref segments pointer when it is created or destroyed —
	 * are guarded by this leaf lock.
	 */
	struct os_mutex seg_pub_mutex;
	struct xrt_segment_metrics seg_pub;
	struct xrt_segment_view_routing seg_route;
	struct comp_vk_native_eff_layout seg_route_logged;
	/*!
	 * #1883: the per-segment partition the renderer atlas is painted with
	 * (eff_layout's routing; count 0 = unrouted), set with eff_layout so a
	 * repaint replays it with the atlas it describes. Under the #918 split the
	 * woven egress slot can be a frame or two older, so the split records
	 * each submitted frame's partition by its own sequence.
	 */
	struct comp_segments_content seg_content;
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	/*!
	 * Native Wayland (ADR-047 on #1596 geometry): the screens projected into
	 * the window's own pixel frame (@ref vk_wl_seg_place) — what the manager's
	 * screen rects were last set to (NULL = not applied to this manager yet).
	 * A window not wholly on the primary screen is woven per screen in that
	 * frame, as the service weave engine weaves a present-owner.
	 */
	struct xrt_screen_list *seg_wl_proj;
	//! Scratch for the placement (heap: an xrt_screen_list is a few KB).
	struct xrt_screen_list *seg_wl_next;
	//! The last placement outcome + monitor index logged (change-only WARN).
	int seg_wl_logged_result;
	uint32_t seg_wl_logged_monitor;
	/*!
	 * The last weave could weave this window per screen: placed, segmentation
	 * enabled, and a DP path the split records (not self-submitting, a render
	 * pass). Read by the 1:1 hold (@ref vk_linux_update_surface_not_1to1).
	 *
	 * Locking (this, seg_wl_win_on_primary, seg_wl_win_dp): written only by
	 * the weave (vk_segments_frame_update_split / vk_wl_seg_after_update,
	 * inside vk_dp_weave_and_present), and every weave runs under c->mutex -
	 * the commit's direct weave, the weave thread's hand-off serve and the
	 * repaint loop's fill all take it first. The reader is
	 * vk_compositor_layer_commit_locked, also under c->mutex. Not racy; the
	 * value is at worst the previous weave's (one frame old), by design.
	 */
	bool seg_wl_weave_ready;
	//! The window's own monitor is the primary screen (last weave's table).
	bool seg_wl_win_on_primary;
	//! What the window's own monitor's segment DP says about a resample.
	enum comp_seg_dp_resample seg_wl_win_dp;
	//! The primary DP was last phased from the panel segment (change-only WARN).
	bool seg_wl_primary_phased;
	//! A one-screen table is published for xrLocateViews (change-only WARN).
	bool seg_wl_published;
	uint64_t seg_wl_published_screen;
#endif
#endif // VK_NATIVE_HAVE_SEGMENTS
	/*!
	 * #2247: the last weave's table does not cover the primary screen (the
	 * window has been off it for the hand-off's dwell), so the session's DP —
	 * which weaves the primary — is asked for 2D whatever the session's mode,
	 * and gets the session's mode back when the window returns. Written by
	 * the segment weave (VK_NATIVE_HAVE_SEGMENTS); read on every platform by
	 * vk_dp_request_display_mode, so declared unconditionally (always false
	 * where there are no segments).
	 */
	bool seg_primary_uncovered;

	/*!
	 * #2671: the session's 3D window is hidden (minimized, unmapped, on
	 * another desktop / Space, or every pixel on the 3D screen covered).
	 * Written only by @ref visibility's transition callback (its thread,
	 * plain write — the convention for these one-writer flags); read by
	 * vk_dp_request_display_mode and the #2247 edge, which then ask the DP for
	 * 2D whatever the session's mode. A gate like @ref seg_primary_uncovered,
	 * not a hold: the frame is still woven, only the lens wish drops.
	 */
	bool window_hidden;
	/*!
	 * #2671: the session's own last hardware 2D/3D request (every platform;
	 * on desktop Linux @ref display_mode_hold records the same value for its
	 * own release). What a hidden window's return restores, never a forced 3D
	 * (docs/specs/vendor/lens-preference-ownership.md).
	 */
	bool session_wants_3d;
	//! #2671: low-rate visibility tracker for the window (NULL = always visible).
	struct u_window_visibility *visibility;

	/*!
	 * N6 Part 1 (#2144): every eye answer this compositor gets from its DP
	 * (the per-frame HUD / camera query, xrLocateViews) is pushed here.
	 * It is read (at the target, clamped — never
	 * extrapolated) only when the DP's own target-time slot fails; a DP
	 * without the slot keeps its "latest" answer unchanged.
	 */
	struct u_eye_history eye_hist;

#ifdef XRT_OS_WINDOWS
	/*!
	 * ADR-047 Amendment 2 on Vulkan (multi-screen M6): the segment manager can
	 * swap @ref display_processor for a windowless per-screen DP (and back)
	 * between two weaves, when another screen takes the majority of the
	 * window. The weave thread swaps under c->mutex; this leaf lock also
	 * guards the app-thread readers (eyes, panel geometry, 2D/3D and
	 * eye-tracking requests, the snap) so none of them calls into a DP that
	 * is being retired. Never held across c->mutex.
	 */
	struct os_mutex dp_swap_mutex;
	//! The DP holding the window when it is another screen's segment DP
	//! (NULL = the session's primary DP): the snap asks it.
	struct xrt_display_processor *snap_dp;
	//! The session's eye-tracking mode, re-sent to a swapped-in primary DP.
	uint32_t eye_tracking_mode;
	bool eye_tracking_mode_set;

	/*!
	 * #2671 (Windows): the window went hidden; the next zone publish after it
	 * is seen again starts from scratch (clear, then publish). Set by the
	 * callback. On Windows @ref window_hidden and @ref session_wants_3d are
	 * latched under dp_swap_mutex, and under the split the hub holds the same
	 * latch.
	 */
	volatile LONG zone_reeval_owed;
#endif

#ifdef XRT_OS_ANDROID
	//! Last window-rect generation (android_globals) already handed to the DP
	//! / already logged, so the per-window rect feed and its Kooima line stay
	//! lifecycle events rather than per-frame noise (#1037).
	uint64_t android_rect_generation_fed;
	/*!
	 * The last published rect whose extent matched the weave target, and the
	 * bounded hold that feeds it while a newer rect is ahead of (or behind) the
	 * swapchain. See @ref vk_android_rect_for_weave.
	 */
	struct
	{
		bool valid;
		int32_t x, y, display_id;
		uint32_t w, h, disp_w, disp_h;
		//! Generation of the rect currently being held back (0 = no hold).
		uint64_t hold_generation;
		uint64_t hold_since_ns;
		//! A hold expired without the target ever matching: gate off until a
		//! coherent pair is seen again, so a structural mismatch never stalls.
		bool bypass;
		uint32_t corrections;
	} android_rect_coherent;
	//! #1367: last rect generation the view-dims log line reported.
	uint64_t android_rect_generation_viewed;
	uint64_t android_rect_generation_logged;
	/*!
	 * #1367/#1277: the window's CONTAINER is scaling our surface (an OEM
	 * freeform "mini window"). While set the compositor degrades to mono —
	 * see @ref vk_android_update_container_scaled.
	 */
	bool android_container_scaled;
	/*!
	 * Throttle for the OFF_PANEL_PLACEMENT note (#1424).
	 *
	 * A monotonic deadline, NOT a one-shot latch cleared when the window stops
	 * spilling: @ref vk_android_update_container_scaled runs every frame, so a
	 * window jittering across the panel edge alternates spill/no-spill and a
	 * latch cleared on the no-spill side re-arms every other frame. Never
	 * reset, so the rate is bounded at one line per period however the geometry
	 * behaves.
	 */
	uint64_t android_offpanel_last_log_ns;
#endif

	/*!
	 * #602: the target image-set generation the display processor has already
	 * been told about.
	 *
	 * begin_frame notifies when IT recreates the target, but that is not the
	 * only recreate path: comp_vk_native_target_acquire rebuilds the swapchain
	 * itself on VK_ERROR_OUT_OF_DATE_KHR, and nothing told the DP. It then
	 * kept a strip-framebuffer cache keyed by VkImage handles that no longer
	 * exist — Vulkan recycles freed handles, so the cache silently aliases
	 * destroyed images and the next use faults the device
	 * (VK_ERROR_DEVICE_LOST from vkQueueSubmit). Comparing against this makes
	 * the notification happen for EVERY recreate, whoever caused it.
	 */
	uint32_t dp_notified_target_generation;

	/*!
	 * #868: serialises the frame path against the repaint replay.
	 *
	 * VK had no compositor lock at all. It needs one for the same reason D3D11
	 * did, plus a stronger one: `vk->main_queue->queue` is the APP's queue, and
	 * a VkQueue requires EXTERNAL SYNCHRONISATION — two threads calling
	 * vkQueueSubmit/vkQueuePresentKHR on it is undefined behaviour, not merely
	 * a lost render target. The vendor weave records into our command buffer
	 * (setCommandBuffer + weave()), but its texture-reload path submits and
	 * waits on that same queue from inside weave(), and which weaver binary is
	 * loaded varies by installed SR version. Holding this across the whole
	 * replay means the queue and the display processor only ever see one
	 * caller, whichever weaver is in play.
	 */
	struct os_mutex mutex;

	//! #868: the repaint loop. See vk_repaint_thread.
	struct os_thread_helper repaint_thread;

	/*!
	 * #868: a VkQueue the RUNTIME owns exclusively, used ONLY by the repaint
	 * replay. VK_NULL_HANDLE when none was obtainable, in which case the
	 * repaint stays disabled.
	 *
	 * The app's queue cannot be used: a VkQueue is externally synchronised and
	 * the APP submits to it on its own thread, outside any lock the runtime
	 * controls. Sharing it produced VK_ERROR_DEVICE_LOST and validation's
	 * "UNASSIGNED-Threading-MultipleThreads-Write". Requested at device
	 * creation under vulkan_enable2 — see oxr_vk_create_vulkan_device.
	 */
	VkQueue repaint_queue;
	int32_t repaint_queue_family;
	int32_t repaint_queue_index;

	/*!
	 * #886: VK_LAYER_DXR_queue_lock as resolved on THIS device at create,
	 * plus who created the device (set by the state tracker right after
	 * create, comp_vk_native_compositor_set_vk_device_origin). Read-only
	 * after that, except the one-shot log flag.
	 */
	struct
	{
		bool layer_live;             //!< #902 marker resolved
		uint32_t activation;         //!< enum u_vk_ql_activation from the layer
		uint32_t family_queue_count; //!< queues in the app's graphics family
		bool origin_known;           //!< set_vk_device_origin was called
		bool app_created_device;     //!< vulkan_enable1
		bool runtime_injected;       //!< the runtime named the layer (enable2)
		enum u_vk_ql_route route;    //!< resolved at set_vk_device_origin
		bool serialisation_noted;    //!< one-shot runtime#2039 guard line
	} ql;

	/*!
	 * #868: fence and command pool used ONLY by the repaint replay.
	 *
	 * frame_fence and the renderer's command pool cannot be shared once the
	 * replay runs on its own queue. With a single queue the app frame's fence
	 * wait drained everything before a repaint could start; with two queues
	 * nothing does, and validation reports the whole "still in use" family:
	 * vkQueueSubmit-fence-00064 (fence already in use),
	 * vkResetFences-pFences-01123 (reset while in flight),
	 * vkBeginCommandBuffer-commandBuffer-00049 and
	 * vkQueueSubmit-pCommandBuffers-00071 (buffer re-recorded / resubmitted
	 * while still pending). Separate objects remove the sharing entirely.
	 */
	VkFence repaint_fence;
	VkCommandPool repaint_cmd_pool;

	/*!
	 * #1264 S1: count of successful presents through vk_dp_weave_and_present
	 * (both frame classes; c->mutex held at every increment). The fence-park
	 * path snapshots it before releasing the lock across a fill's GPU wait
	 * and DROPS the fill's present if it moved — a fresher frame reached the
	 * screen while we waited, and presenting an older fill behind it would
	 * step the panel backwards.
	 */
	uint64_t present_serial;

	/*!
	 * #1394: dropped-frame accounting for the log throttle. Per compositor and
	 * not function-local statics, because vk_dp_weave_and_present runs on BOTH
	 * the app thread and the repaint thread and there is one instance per
	 * window — statics would interleave two threads' counts and merge every
	 * window's into one. Written under c->mutex, like every other field here.
	 */
	struct
	{
		uint64_t total;       //!< Drops seen by this compositor this session.
		uint64_t runs;        //!< Drop RUNS (a run = consecutive dropped weaves).
		uint64_t run_len;     //!< Length of the run in progress.
		uint64_t last_log_ns; //!< Monotonic time of the last "dropped" line.
		uint64_t last_rec_ns; //!< Monotonic time of the last "recovered" line.
		bool in_run;          //!< The previous weave was dropped.
	} weave_drop;

	/*!
	 * #868: everything the repaint thread needs to replay the last app frame's
	 * weave WITHOUT touching app-owned state. Published by layer_commit.
	 */
	struct
	{
		int enabled;                    //!< DXR_WEAVE_REPAINT=0 disables.
		int force;                      //!< DXR_WEAVE_REPAINT_FORCE=1 correctness probe.

		/*!
		 * #902: shared-queue tier — no runtime-owned queue exists (single
		 * graphics-queue GPU), but VK_LAYER_DXR_queue_lock is live in the
		 * device chain (marker resolved), so the repaint submits on the APP's
		 * queue and the layer serializes every vkQueue* call per-queue. Set
		 * only after the marker handshake; never assumed.
		 */
		int shared_queue;
		bool armed;                     //!< False on zero-copy: the atlas IS the app's image.
		bool app_frame_in_progress;     //!< Set by layer_begin, cleared by layer_commit.
		//! #1394: set by begin_frame (xrBeginFrame), cleared by layer_commit
		//! and discard_frame. Spans the app's OWN vkQueueSubmit calls, which
		//! app_frame_in_progress does not — see vk_compositor_begin_frame.
		bool app_submit_window;
		/*!
		 * #1394: when the app's submission window OPENED, so a window left
		 * open forever cannot silence the repaint loop permanently.
		 *
		 * An app that calls xrBeginFrame and then never reaches xrEndFrame
		 * (a discarded frame that skips discard_frame, a wedged render
		 * thread) would otherwise pin app_submit_window and stop every
		 * repaint for the life of the session. After
		 * VK_APP_SUBMIT_WINDOW_MAX_NS the gate treats the window as closed:
		 * an app rendering slower than ~2 Hz is not in a submit-tight loop,
		 * so the #1394 hazard the window exists to avoid is not present
		 * either.
		 */
		uint64_t app_frame_begin_ns;
		uint64_t last_app_frame_ns;     //!< Quiet-gate key. Never touched by a repaint.
		struct u_repaint_gate gate;     //!< #1257 interval-aware quiet gate.
		struct u_repaint_trace trace;   //!< DXR_WEAVE_REPAINT_TRACE=1 loop instrumentation.
		//! #902: EMA of the app's own frame interval, for repaint phase placement.
		uint64_t app_interval_ns;
		//! #902: one-shot log for the phase target engaging.
		bool phase_logged;

		//! #902: last measured grid period the loop paced on; 0 = assumed rate.
		//! Only used to log the transitions, so a variable-refresh panel does
		//! not produce a line per tick.
		uint64_t last_grid_period_ns;
		//! #902: one-shot guard for the clamp log, so a panel that boosts
		//! repeatedly does not produce a line per boost.
		bool grid_clamp_logged;

		//! Last target image-set generation this loop observed, and when it
		//! last moved. Keys the recreate-quiescence guard at the fire site.
		uint32_t last_gen;
		uint64_t last_gen_change_ns;
		//! One-shot guard for the quiescence log — launch extent churn
		//! produces a burst of recreates and one line per skipped tick
		//! would bury the trace.
		bool gen_quiesce_logged;
		struct u_app_partition partition; //!< #1257 slot partition: xrWaitFrame throttle state.

		//! Effective content layout the last app frame actually painted.
		uint32_t view_w, view_h, cols, rows;

		//! Compositor-owned atlas the last app frame wove from.
		uint64_t atlas_image, atlas_view;
		int32_t atlas_format;
		uint32_t atlas_w, atlas_h;

		/*!
		 * The 2D-under backdrop the last app frame FLATTENED. Cached, never
		 * re-flattened: the flatten samples the app's own Local2D swapchain
		 * images, which it has since reacquired and overwritten. Re-reading
		 * them is what made the D3D11/D3D12 bubble flicker.
		 */
		uint64_t backdrop_view;
		uint32_t backdrop_w, backdrop_h;

		//! The zone/Local2D mask the last app frame RESOLVED. Replayed as-is —
		//! a repaint neither re-rasterises it nor re-publishes the wish.
		uint64_t mask_view;

		uint64_t count, ticks;          //!< Diagnostics.

#ifdef VK_MIDFRAME_FILL
		/*!
		 * #1905: mid-frame fill state. Written and read only by the repaint
		 * thread (enabled/layer_live: once at create, before it starts), so
		 * it needs no lock.
		 */
		struct
		{
			//! The resolved switch (dxr_midframe_fill_resolve): auto = ON
			//! iff the queue-lock layer is live on this device; the
			//! env/property forces it either way.
			bool enabled;
			//! #902 marker handshake resolved on THIS device's chain at
			//! create — VK_LAYER_DXR_queue_lock serialises every vkQueue*
			//! call in the process, the app's own included.
			bool layer_live;
			//! Unlocked fence-park time inside the current fill (#1264 S1
			//! park site), and its EMA. TRACE ONLY — fill_ema / the duty
			//! deliberately keep the park in (see fill_ema_ns).
			uint64_t fill_parked_ns, parked_ema_ns;
			//! When the last app-frame weave this thread SERVED started / ended.
			uint64_t serve_start_ns, serve_end_ns;
			//! EMA of the spacing between served app weaves (the app's frame
			//! interval as the weave thread sees it). Trace-only; 0 = no data.
			uint64_t serve_iv_ema_ns;
			//! Consecutive serve-interval samples rejected as outliers.
			uint32_t serve_iv_rejects;
			/*!
			 * EMA of a fill's WALL time (fire_t0 -> fire_t1, the unlocked
			 * fence-park INCLUDED), over EVERY fill — legacy and mid-frame —
			 * seeded from the first. The duty governor's only input; never
			 * frozen, because it does not gate the fills that feed it to
			 * zero. The park stays in on purpose: it is where a fill's GPU
			 * cost shows up (round 4 measured excluding it as a regression).
			 */
			uint64_t fill_ema_ns;
			//! This fill holds c->mutex across its own GPU wait (no fence-park).
			//! Set by this thread under c->mutex right before the fill.
			bool hold_lock;
			//! Trace window: start, and summed fill wall time inside it.
			uint64_t win_start_ns, win_busy_ns;
			//! Trace-window tallies (#1257 row; zeroed when a row goes out).
			uint32_t legacy_fires, midframe_fires, in_frame, skip_pending, skip_duty;
			//! Last duty refusal counted into skip_duty. The loop ticks at
			//! P/4, so one deferred fill used to count ~4 times; a refusal
			//! now counts once per 0.9 P (the fill spacing floor) — i.e.
			//! per fill the cap actually withheld, not per tick.
			uint64_t last_duty_skip_ns;
		} mf;
#endif
	} repaint;

	/*!
	 * #1196: single-weave-thread hand-off.
	 *
	 * The vendor DP may be thread-affine. The Leia CNSDK interlacer binds to
	 * the thread that first calls it and then REJECTS every call from any
	 * other thread (`CHECK_INTERLACER_THREAD` — not log-only, it returns
	 * before weaving). Driving the DP from both the app's xrEndFrame thread
	 * (layer_commit) and the repaint thread therefore silently discards one
	 * of the two weave streams, while the present still runs — measured as
	 * a 60 Hz stream of stale frames interleaved with real ones (judder),
	 * and as which stream dies flipping on every surface recreate.
	 *
	 * Fix: while a repaint thread exists, the app frame's weave is executed
	 * BY the repaint thread. layer_commit publishes the call's arguments
	 * here, wakes the thread, and waits (c->mutex released) for the result.
	 * One OS thread ever touches the DP; xrEndFrame keeps its blocking
	 * semantics and the app's queue is still only used while the app is
	 * inside xrEndFrame. Without a repaint thread nothing changes — that
	 * path is single-threaded already.
	 */
	struct
	{
		int enabled;            //!< Resolved once at init; see the gate.
		bool pending;           //!< A request is posted and not yet served.
		bool zero_copy;
		uint64_t zc_image_u64, zc_view_u64;
		int32_t zc_format;
		uint32_t zc_width, zc_height, tgt_width, tgt_height;
		bool ftime;
		//! #1394: the requester's own fp[0] (frame-path start). The serve loop
		//! seeds its marks from this; without it VK_FSTAGE_PRE measured from
		//! zero, i.e. from the epoch.
		uint64_t fp0;
#ifdef VK_MIDFRAME_FILL
		//! #1905 ask 2: the requester did NOT wait for this serve (non-blocking
		//! hand-off). The serve loop then runs the app frame's post-weave tail
		//! itself (vk_async_handoff_tail) — nobody else is left to run it.
		bool async;
#endif
		/*
		 * There is deliberately no pointer to the requester's fp[] here. It
		 * used to be one, and it was only valid while that frame was still
		 * waiting: once the wait can be abandoned (see `wedged`) the requester
		 * returns and its stack is gone, so a late serve would write through a
		 * dangling pointer. The serve loop keeps its own array instead, seeded
		 * from fp0 above, and consumes every mark itself — nothing is copied
		 * back, because `fp` is write-only from the requester's side.
		 */
		xrt_result_t result;
		bool skip_frame;
		uint64_t served;        //!< Diagnostics.
		uint64_t seq;           //!< #1394: request serial; an abandoned request is never served late.
		/*!
		 * #1394: the weave thread stopped coming back and the hand-off was
		 * abandoned. Sticky.
		 *
		 * The weave runs under c->mutex, so a weave thread parked inside the
		 * vendor weaver holds that lock forever. Every later frame path would
		 * block on it — including the wrapper's own os_mutex_lock, which is
		 * BEFORE any code that could notice. Checked without the lock at the
		 * top of layer_commit so xrEndFrame keeps returning and the app stays
		 * alive and responsive instead of freezing behind a dead DP.
		 */
		bool wedged;
		/*!
		 * #1394: liveness evidence, so `wedged` is not a one-way door.
		 *
		 * The 2 s deadline fires on ANY weave that takes longer than that —
		 * a thermal hitch, a target-recreate storm, a debugger, or the fill
		 * fence-park (which does NOT hold c->mutex). Blackening the session
		 * for those would be strictly worse than #1196, which failed one
		 * frame and carried on. So a wedge is only declared when c->mutex is
		 * OBSERVABLY unavailable (os_mutex_trylock fails), and it is lifted
		 * again when the loop is observably alive: `heartbeat` is bumped once
		 * per iteration of vk_repaint_thread, so a value that has moved past
		 * `wedged_heartbeat` means the thread came back.
		 *
		 * Plain reads/writes, no stdatomic (CLAUDE.md forbids C11 atomics in
		 * portable code). This IS a benign data race by construction: a torn
		 * or stale read costs one extra short-circuited frame or one extra
		 * trylock, never correctness, and the trylock is the authority.
		 */
		uint64_t heartbeat;
		uint64_t wedged_heartbeat;
		/*!
		 * #1394: consecutive 2 s expiries, so the "late, not gone" arm cannot
		 * become its own permanent hang.
		 *
		 * That arm deliberately does NOT declare a wedge when c->mutex is
		 * free, because a fill parked in OUR OWN fence-park releases the lock
		 * across its wait — so a free lock is not evidence the thread is
		 * gone. But a thread parked there forever (device loss, GPU hang) is
		 * gone, and without an escalation every xrEndFrame would pay the full
		 * 2 s deadline for the life of the session (~0.5 fps) while `wedged`
		 * stayed false — which also means vk_compositor_destroy would take
		 * the JOINING path and hang on exactly the thread that is never
		 * coming back. Escalating on repetition routes that case into the
		 * leak path instead.
		 *
		 * App-thread only (the requester and vk_weave_unwedged are both on
		 * it), so no lock of its own is needed. Reset by any completed serve
		 * and by an un-wedge — both mean the loop is producing again.
		 */
		uint32_t consecutive_expiries;
		/*!
		 * #1394: the hand-off handshake's OWN lock — deliberately NOT c->mutex.
		 *
		 * The 2 s deadline below was unbounded in practice while the handshake
		 * lived on c->mutex: os_cond_wait_timeout_ns times out, then must
		 * re-acquire the mutex before it can return, and the mutex is held by
		 * the weave thread that is not coming back. Measured on an NP02J: the
		 * app thread sat in pthread_mutex_lock INSIDE pthread_cond_timedwait
		 * for the whole 14 s of the capture and the abandon path never ran
		 * once in six captured wedges. A leaf lock nothing else takes is what
		 * makes the deadline real.
		 */
		struct os_mutex mutex;
		struct os_cond cond;
	} weave_hand;
#ifdef VK_MIDFRAME_FILL
	/*!
	 * #1905 ask 2: non-blocking in-process hand-off (Android, single ownership).
	 *
	 * xrEndFrame posts the weave request and returns once the frame is
	 * COMMITTED: layers published to layer_accum and the app's projection
	 * images blitted into the runtime atlas (renderer_draw waits its own
	 * submit, so those reads are complete). The bound — at most ONE posted,
	 * unserved weave — is enforced at the top of the NEXT layer_commit
	 * (vk_async_handoff_drain), before anything the outstanding weave reads
	 * (layer_accum, eff_layout, the atlas) is overwritten. See the design
	 * note at vk_async_handoff_eligible.
	 */
	struct
	{
		//! Resolved once at create (dxr_async_handoff_resolve).
		bool enabled;
		//! The serial of the posted-but-not-awaited request; 0 = none.
		//! Under weave_hand.mutex: set at the post, cleared only by
		//! layer_commit's drain. Other app-thread drains (the zone-mask
		//! entry points, which may run on any app thread) only wait on it.
		uint64_t outstanding_seq;
		//! TRACE, all under weave_hand.mutex: EMA of the app thread's
		//! hand-off wait — the post->served wait on a blocking frame, the
		//! commit drain on a non-blocking one — and the window tallies
		//! (snapshotted + zeroed with the #1905 row): frames posted
		//! non-blocking / blocking, and commit drains that actually had to
		//! wait (> 0.5 ms — the previous weave was still unserved: the bound).
		uint64_t wait_ema_ns;
		uint32_t win_async, win_sync, win_stalls;
		//! #2356 TRACE (under weave_hand.mutex like the tallies above):
		//! frames whose window-space layers were composited at commit, and
		//! the EMA of that composite's app-thread cost (record + submit + wait).
		uint32_t win_ws_commit;
		uint64_t ws_commit_ema_ns;
		//! #2356 TRACE breakdown (same lock): the serve thread's submit of
		//! the stamp (EMA), and app-thread waits for it — at
		//! xrWaitSwapchainImage (count + EMA of the waits that blocked) and
		//! before renderer_draw (EMA).
		uint64_t ws_sub_ema_ns;
		uint32_t win_ws_img_waits;
		uint64_t ws_img_wait_ema_ns;
		uint64_t ws_retire_ema_ns;
		//! #2356 TRACE: wall time of an app-frame serve on the weave thread
		//! (c->mutex taken -> weave returned), EMA — what a commit drain
		//! stands behind when the serve has not finished.
		uint64_t serve_ema_ns;
		//! #2356 TRACE breakdown of the commit's own host time (EMAs):
		//! c->mutex acquisition in layer_commit; and, inside the stamp's
		//! ws_commit, the ws_stamp.mutex wait, the recording proper and
		//! vkEndCommandBuffer (where a tiler driver may build its per-bin
		//! command streams).
		uint64_t commit_lock_ema_ns;
		uint64_t ws_lock_ema_ns, ws_rec_ema_ns, ws_end_ema_ns;
		//! #2356 TRACE: the stamp's recording (on the serve) split at the
		//! enum vk_ws_prof probes — each entry is the time since the previous
		//! probe reached (EMA).
		uint64_t ws_prof_ema_ns[8];
		/*!
		 * #1905/#1962: harm-scored fallback to the blocking hand-off. On an
		 * app that runs frames ahead (a command-buffer ring that never
		 * waits), the serve's GPU work lands behind the app's queued frames
		 * — the two queues share one global priority (see oxr_vulkan.c) —
		 * so the commit drain waits ~a frame. That wait alone is NOT harm:
		 * on a vsync-paced app it replaces time the app would have spent
		 * blocked anyway (#1962: model viewer, Lume phone, v2.37.1 — drains
		 * of 8-16 ms on nearly every frame at 55-59 fps non-blocking, vs
		 * 31 fps blocking). It became harm only before #1959 removed the
		 * per-frame sRGB copy (#1939: 22.5 -> 13.4 fps). So the scorer
		 * judges the APP's frame interval (admit to admit, attributed to the
		 * mode the previous frame was posted in), after a warm-up, over
		 * windows — see vk_async_fallback_admit for the rules.
		 *
		 * `forced` is the resolved knob (1 = forced ON: never falls back).
		 * Everything below `forced` is app-thread only (layer_commit —
		 * xrEndFrame is externally synchronised), except: `fallback`,
		 * `probing`, `trips`, `recoveries` are additionally written under
		 * weave_hand.mutex so the trace row may read them there, and
		 * `sc_gen` is only touched under weave_hand.mutex (bumped by
		 * create_swapchain on whatever thread the app calls it from).
		 */
		int forced;
		bool fallback;
		bool probing;
		uint32_t trips, recoveries, probe_fails;
		uint32_t sc_gen;
		//! Scorer state (app thread).
		bool fb_prev_valid; //!< fb_prev_async describes the previous admitted frame
		bool fb_prev_async; //!< ...which was posted non-blocking
		bool fb_rearm;      //!< the drain abandoned a serve: restart the warm-up
		uint32_t fb_sc_gen_seen;
		uint64_t fb_cfg_key;
		uint64_t fb_last_admit_ns;
		uint64_t fb_last_drain_ns; //!< this commit's drain wait (0 = nothing was outstanding)
		uint32_t fb_warm_frames;
		uint64_t fb_warm_until_ns;
		uint32_t fb_settle; //!< samples still to discard after a mode switch
		uint32_t fb_n, fb_over_p;
		uint64_t fb_iv_ns, fb_drain_ns;
		uint64_t fb_blk_ref_iv_ns; //!< mean app interval of the last full BLOCKING window; 0 = none
		uint64_t fb_next_probe_ns;
		/*!
		 * The weave thread is serving a non-blocking request right now.
		 * Weave thread only, set and cleared under c->mutex around the
		 * vk_dp_weave_and_present call. Routes that serve's queue work —
		 * acquire wait, pre-DP flush, weave submit + frame fence, present —
		 * onto the runtime-owned queue (see the comment at the queue choice).
		 */
		bool serving;
	} hand_async;
#endif
	//! Paired with c->mutex. #1394 moved the weave hand-off onto its own
	//! leaf lock (weave_hand.mutex/cond), so nothing signals this today; it
	//! stays as the compositor-lock condvar for future use.
	struct os_cond weave_cond;

	//! Time of the last predicted display time.
	uint64_t last_display_time_ns;

	//! System compositor info (display dimensions, nominal viewer position).
	bool sys_info_set;
	struct xrt_system_compositor_info sys_info;

	//! HUD overlay (shared u_hud system).
	struct u_hud *hud;

	//! HUD texture (VkImage, CPU-uploadable).
	VkImage hud_image;
	VkDeviceMemory hud_memory;
	uint32_t hud_width;
	uint32_t hud_height;

	//! Smoothed frame time for HUD FPS display.
	float smoothed_frame_time_ms;

	//! Last frame timestamp for dt calculation.
	uint64_t last_frame_ns;

	//! Lazily allocated intermediate image for cropping atlas to content dims.
	VkImage dp_input_image;
	VkImageView dp_input_view;
	VkDeviceMemory dp_input_memory;
	uint32_t dp_input_width, dp_input_height;


	//! Alpha-blend pipeline for window-space (HUD) layers rendered per-tile
	//! INTO the atlas pre-weave (matches d3d11/d3d12/metal/gl). Lazy-init
	//! with the atlas format on first window-space submission. The DP weaver
	//! then interlaces the layer along with the projection content, giving
	//! HUD per-eye disparity / parallax (#210).
	struct vk_hud_blend window_space_blend;
	bool window_space_blend_attempted;
	/*!
	 * #1795: the LINEAR window-space path. The layers blend into the
	 * renderer's private compose target through its `_SRGB` view, sampled
	 * as their declared format, so a window-space layer obeys the same
	 * ADR-044 contract as a projection layer. @ref window_space_blend stays
	 * as the encoded-space fallback (legacy hatch, or no compose target).
	 * @{
	 */
	struct vk_hud_blend window_space_blend_linear;
	VkFramebuffer ws_linear_fb;
	VkImageView ws_linear_fb_view;
	uint32_t ws_linear_fb_w, ws_linear_fb_h;
	bool ws_linear_failed; //!< sticky: init failed once, stay on the fallback
	bool ws_linear_logged;
	//! @}
	/*!
	 * #2356: this frame's window-space layers were already composited into
	 * the atlas by layer_commit (vk_async_composite_window_space_at_commit),
	 * so the weave must not stamp them again. Reset by every layer_commit
	 * before its draw; read by the weave under c->mutex. Only ever set on the
	 * Android non-blocking hand-off path.
	 */
	bool ws_composited_at_commit;
	/*!
	 * #2356: the commit-time window-space stamp — at most ONE in flight.
	 *
	 * DECIDED at commit (app thread: it only tags the layer images), RECORDED
	 * and SUBMITTED by the serve as its first act, on the runtime queue — so
	 * the app thread does no Vulkan work for it at all (submitting or
	 * recording it on the app thread measured 5.5-6 ms there, at any GPU
	 * clock). Never host-waited on the frame path. What then waits for it,
	 * and only when needed:
	 *  - the served weave: queue order on that same queue (plus a full
	 *    barrier at the stamp's end), never the host;
	 *  - the next stamp and the next renderer_draw (which rewrites the atlas
	 *    on the app's queue): the fence, at the top of the next commit —
	 *    normally long signalled, since the serve that follows the stamp on
	 *    the same queue was already drained;
	 *  - the app re-acquiring a layer image the stamp reads:
	 *    xrWaitSwapchainImage waits the fence when that image carries the
	 *    in-flight stamp's serial (comp_vk_native_compositor_wait_swapchain_read)
	 *    — backpressure only if the app laps the compositor. If the stamp is
	 *    still only recorded, the wait first lets the outstanding serve run
	 *    (the #1905 quiesce), so the fence it waits is one that will signal;
	 *    a stamp the serve never submitted (a dropped frame) read nothing and
	 *    is simply discarded.
	 * Everything below is under @ref mutex (any thread: commit, wait_image,
	 * swapchain destroy).
	 */
	struct
	{
		struct os_mutex mutex;
		VkCommandPool pool; //!< on the runtime queue's family
		VkCommandBuffer cmd;
		VkFence fence;
		bool in_flight;      //!< submitted; the fence is pending until retired
		bool pending_submit; //!< decided at commit; the serve records + submits it
		//! the serve is recording it right now — WITHOUT the mutex held, so
		//! xrWaitSwapchainImage on any swapchain never stands behind the
		//! recording; a wait on a tagged image treats it like pending_submit
		bool recording;
		/*!
		 * #2356 TRACE: timestamps the composite drops while the serve records
		 * the stamp (prof_on), so the row can bisect the recording. Indexed by
		 * enum vk_ws_prof; 0 = that point was not reached this frame.
		 */
		bool prof_on;
		uint64_t prof[8];
		uint64_t serial;     //!< of the last recorded stamp (images are tagged with it)
	} ws_stamp;
	/*!
	 * Swapchain images destroyed since the last window-space pass (#1782).
	 *
	 * window_space_blend caches a view per source VkImage, and the driver
	 * reuses a destroyed image's handle for the next image it creates: an app
	 * that resizes a HUD (destroy + create its swapchain) then gets the old
	 * entry back, and the pass samples freed memory (VK_ERROR_DEVICE_LOST).
	 * Swapchain destroy queues the images here and the pass forgets them
	 * before it looks anything up. A leaf lock of its own: destroy runs on
	 * the app thread, the pass can run on the weave thread, and c->mutex may
	 * be held by a wedged weave thread (#1394).
	 */
	struct
	{
		struct os_mutex mutex;
		VkImage images[VK_HUD_BLEND_MAX_IMAGES];
		uint32_t count;
		//! More images died than fit: forget the whole cache instead.
		bool overflow;
	} ws_dead;
	//! Cached framebuffer for atlas window-space pass (one per atlas view).
	/*!
	 * Framebuffer for the window-space-into-atlas pass, keyed by the atlas
	 * view it wraps. Sized to the VK-0 deposit ring (#1178): with the
	 * renderer's own atlas exactly one entry is ever used, but under the
	 * deposit the atlas view alternates every frame, and a single slot would
	 * mean a destroy+create per frame on the render path.
	 */
	VkFramebuffer atlas_ws_fb;
	VkFramebuffer atlas_ws_fb_ring[COMP_VK_DEPOSIT_RING];
	//! Extent each ring framebuffer was built for. The atlas is re-sized on a
	//! rendering-mode change (2560x1600 mono → 3840x1600 stereo on NP02J) and the
	//! driver recycles view handles, so a view-keyed hit can return a framebuffer
	//! for a dead image: the HUD is then stamped into nothing. Key on extent too.
	uint32_t atlas_ws_fb_ring_w[COMP_VK_DEPOSIT_RING];
	uint32_t atlas_ws_fb_ring_h[COMP_VK_DEPOSIT_RING];
	VkImageView atlas_ws_fb_ring_view[COMP_VK_DEPOSIT_RING];

	//! MCP capture_frame request box (serviced at end of layer_commit).
	//! Mirrors the pattern in comp_metal/gl/d3d11_compositor. See issue #210.
	struct mcp_capture_request mcp_capture;

	//! Per-frame capture intent (mode + path), populated by
	//! u_capture_intent_poll at the top of layer_commit and consumed
	//! at the projection-done boundary (PROJECTION_ONLY) or end of
	//! frame (POST_COMPOSE).
	struct u_capture_intent capture_intent;
	/*!
	 * #2342 P2c: on a hub route the HUB is the one capture site. A pending
	 * capture intent is moved here at the top of the frame (so this tier's
	 * own projection / post dispatch points stay idle), handed to the hub
	 * before the app-frame weave, and completed after it.
	 */
	struct u_capture_intent hub_capture;

	//! Composite-tap diagnostics (#833 debugging): the Local2D composite
	//! stashes this frame's target + scratch state here so the
	//! `displayxr_composite_tap_trigger` file (in %TEMP%) can dump the
	//! final target, the weave snapshot (post-DP/gate) and the flattened
	//! 2D scratch as PNGs at end of layer_commit. Zeroed at the top of
	//! each commit; only valid on frames where the composite ran.
	VkImage tap_target_image;
	VkImageLayout tap_target_layout;
	uint32_t tap_target_w, tap_target_h;
	uint32_t tap_region_w, tap_region_h;

	//! #837 — fence for the windowed path's per-frame submit. Waiting this
	//! instead of vkQueueWaitIdle scopes the CPU stall to OUR submission
	//! (identical on a single-queue iGPU, strictly narrower elsewhere) and
	//! is the stepping stone for deferred present. Lazily created. Host-wait
	//! path only: a #2095 chained frame signals its ring slot's fence instead.
	VkFence frame_fence;

	//! #2095 / ADR-055 — the weave-sync ring (see the struct). Lazily created
	//! on the first chained frame; the mutex is initialised at create.
	struct vk_weave_sync_ring wsync;

	//! #1917: signalled by the shared-texture commit's OWN submits, which
	//! wait on it instead of vkQueueWaitIdle(main_queue) — the app's queue,
	//! so idling it also waited for work other threads queued after ours.
	//! Created once (lazily), reset after every wait — never per frame.
	VkFence shared_submit_fence;

	//! #439 Phase 3 — masked 2D-over-3D composite (post-weave). Pipelines +
	//! render passes; created eagerly at compositor init (formats are fixed
	//! B8G8R8A8_UNORM for both the target and the scratch — see the init).
	struct vk_local2d_composite local2d;
	bool local2d_initialized;
	//! #1795 — local2d's `_SRGB` (B8G8R8A8_SRGB) flatten pipelines exist.
	bool local2d_srgb_flatten_ready;
	//! The weave snapshot runs as a draw (DXR_VK_ZONES_COPY_TO_DRAW, default
	//! on): vk_local2d_composite_init_snapshot succeeded for weave_scratch's
	//! format. Per frame it still needs a SAMPLED target
	//! (comp_vk_native_target_images_sampled); otherwise the copy.
	bool local2d_snapshot_ready;

	//! twod flatten scratch (B8G8R8A8_UNORM, COLOR_ATTACHMENT|SAMPLED). The
	//! frame's OVER Local2D layers (after the projection in list order) are
	//! flattened here, then sampled as `twod` by the masked composite. Lazily
	//! (re)allocated to the window region dims.
	VkImage local2d_scratch;
	VkDeviceMemory local2d_scratch_mem;
	VkImageView local2d_scratch_view;
	VkFramebuffer local2d_scratch_fb;
	uint32_t local2d_scratch_w, local2d_scratch_h;
	//! #1795 / ADR-044 §7 — the flatten's `_SRGB` view of local2d_scratch
	//! (MUTABLE, {UNORM,_SRGB}). Non-NULL ⟺ local2d_scratch_fb is built over it
	//! and local2d.flatten_srgb_rp, so the layers blend in linear light and the
	//! attachment encodes once; local2d_scratch_view (UNORM) still reads the
	//! ENCODED bytes every downstream reader expects. NULL = legacy hatch.
	VkImageView local2d_scratch_srgb_view;

	//! #491 part 3 — 2D-under backdrop scratch (same fmt/usage as
	//! local2d_scratch). The frame's UNDER Local2D layers (before the projection
	//! in list order) are flattened here PRE-weave and handed to the DP via
	//! set_background_2d, so the DP composites `backdrop over captured-desktop`
	//! as the under-3D background. Compositor-owned so it outlives process_atlas
	//! (the DP samples it). Left in SHADER_READ_ONLY_OPTIMAL after the flatten.
	VkImage backdrop_scratch;
	VkDeviceMemory backdrop_scratch_mem;
	VkImageView backdrop_scratch_view;
	VkFramebuffer backdrop_scratch_fb;
	uint32_t backdrop_scratch_w, backdrop_scratch_h;
	//! #1795 — same contract as local2d_scratch_srgb_view.
	VkImageView backdrop_scratch_srgb_view;

	//! Weave snapshot scratch (B8G8R8A8_UNORM, TRANSFER_DST|SAMPLED, plus
	//! COLOR_ATTACHMENT when the snapshot is a draw). The DP wrote the woven
	//! 3D into the target (RT≠SRV), so the lerp reads this snapshot. Lazily
	//! (re)allocated to the window region dims.
	VkImage weave_scratch;
	VkDeviceMemory weave_scratch_mem;
	VkImageView weave_scratch_view;
	//! Over local2d.snapshot_rp; VK_NULL_HANDLE unless local2d_snapshot_ready.
	VkFramebuffer weave_scratch_fb;
	uint32_t weave_scratch_w, weave_scratch_h;

	//! Runtime-owned IMPLICIT zone mask (R8_UNORM, COLOR_ATTACHMENT|SAMPLED),
	//! rasterized each frame from the Local2D layer rects (M=1 keep weave, M=0
	//! inside the rects). Sampled by the composite when no explicit mask is
	//! submitted. No staged sibling needed — raster + sample share one cmd
	//! buffer with a barrier between (unlike the cross-call explicit mask).
	VkImage implicit_mask_tex;
	VkDeviceMemory implicit_mask_mem;
	VkImageView implicit_mask_view;
	VkFramebuffer implicit_mask_fb;
	uint32_t implicit_mask_w, implicit_mask_h;

	//! Zones COMPOSITE mask with per-zone opt-in feather (runtime#800).
	//! Allocated only when a frame's zones request feather — the published
	//! wish must stay binary (implicit_mask above), so a feathered composite
	//! needs its own image. All-hard frames reuse implicit_mask for both.
	VkImage feather_mask_tex;
	VkDeviceMemory feather_mask_mem;
	VkImageView feather_mask_view;
	VkFramebuffer feather_mask_fb;
	uint32_t feather_mask_w, feather_mask_h;

	//! Composite-target framebuffer cache (over the rotating swapchain/shared
	//! image view, keyed by view — the DP target image rotates per frame).
	VkFramebuffer composite_target_fb;
	VkImageView composite_target_fb_view;
	uint32_t composite_fb_w, composite_fb_h;

	//! Active authored zone mask (#439 Phase 1, XR_DXR_local_3d_zone). Sticky
	//! last-submit-wins; cleared on destroy. NOT owned (the oxr handle owns it).
	struct comp_vk_native_zone_mask *active_zone_mask;

	//! True when the last committed frame carried Local2D layers — makes the
	//! implicit mask's canvas-supersede visible to vk_effective_canvas. Set once
	//! under the frame path at the top of layer_commit.
	bool local_2d_last_frame;

	//! XR_DXR_display_zones (ADR-027): true when the current frame's
	//! accumulator carries XRT_LAYER_ZONE_3D layers (a "zones frame"). The
	//! effective canvas is the full client window; the wish drives the
	//! post-weave lerp (the implicit-mask + sticky-mask rules are inert).
	//! P4: the hardware leg is the per-frame wish publish below for
	//! zone-capable DPs; legacy DPs keep the tier-1 global fallback.
	bool zones_frame;

	//! Explicit per-frame wish (XrDisplayZonesFrameEndInfoDXR.wishMask) set
	//! via comp_vk_native_compositor_zones_set_frame_wish before commit;
	//! NULL = auto-derive from the zone rects. Not owned.
	struct comp_vk_native_zone_mask *frame_wish;

	//! Tier-1 fallback edge state: request_display_mode(true) fired once on
	//! the zones rising edge ("any zone active => request 3D"); never forces
	//! 2D on the falling edge (mode restore stays with the V-toggle logic).
	//! P4: only taken for legacy DPs (caps.supported == 0) — a zone-capable
	//! DP gets the per-frame wish publish instead (vk_sync_zone_mask_to_dp).
	bool zones_mode_requested;

	//! Frame's effective atlas-capture source — the image the DP actually
	//! received this frame: the renderer atlas for normal frames, or the app's
	//! zero-copy swapchain when the submission exactly filled the worst-case
	//! atlas (full-fill modes like Quad). Set each frame in layer_commit so the
	//! atlas capture reflects what the DP got, independent of render mode —
	//! otherwise a zero-copy frame captures the (unpainted) renderer atlas =
	//! black. SHADER_READ_ONLY_OPTIMAL at the capture point (the DP sampled it).
	uint64_t capture_src_image_u64;
	int32_t capture_src_format;
	uint32_t capture_src_atlas_w, capture_src_atlas_h;

	//! #224 / ADR-027 hardware-DP zone leg (P4): cached get_local_zone_caps
	//! result. 0 = not queried yet (calloc default), 1 = supported,
	//! 2 = legacy DP (slot absent / caps unsupported — never publish).
	int zone_dp_state;
	//! DP zone caps when zone_dp_state == 1.
	struct xrt_dp_local_zone_caps zone_dp_caps;
	//! Published-content generation: bumped on zone_mask_submit (legacy
	//! sticky mask), on an auto-wish re-raster whose rect set / dims
	//! actually changed, and on an explicit-frame-wish source change —
	//! NOT per frame (VK re-rasters the wish in-cmd every zones frame;
	//! identical content keeps its generation so vendors evaluate once).
	uint64_t zone_publish_seq;
	//! Split/hub route: content signature of the last published zone wish, so
	//! zone_publish_seq advances on a CONTENT change only (0 = no wish standing).
	//! See vk_split_wish_content_sig.
	uint64_t split_wish_content_sig;
	//! True while this client's mask is published to the DP — drives the
	//! clear-on-deactivate edge.
	bool zone_published;
	//! This frame's resolved wish view + dims, set by vk_composite_local_2d
	//! in zones frames (explicit frame wish staged view, or the auto raster
	//! reusing implicit_mask_view) and reset at the top of layer_commit.
	//! The publish runs AFTER the frame's queue submit + wait-idle, so the
	//! view content is GPU-complete and in SHADER_READ_ONLY_OPTIMAL —
	//! exactly the publish contract. Stays VK_NULL_HANDLE on paths that
	//! never run the composite (e.g. shared-image zones frames).
	VkImageView zone_wish_view;
	uint32_t zone_wish_w, zone_wish_h;
	//! Seq-bump caches: last explicit wish pointer actually published, and
	//! the auto raster's rect set + dims (mirrors d3d11's wish_rects).
	struct comp_vk_native_zone_mask *zone_frame_wish_last;
	struct xrt_rect zone_wish_rects[XRT_MAX_LAYERS];
	uint32_t zone_wish_rect_count;

	//! #491 part 3 — guards vk_local2d_composite_begin_frame (which resets the
	//! shared descriptor pool) to run at most once per frame. Both the pre-weave
	//! backdrop flatten and the post-weave overlay composite allocate from the
	//! one pool; resetting it twice while a shared cmd buffer still references
	//! the earlier sets is a use-after-reset. Cleared at the top of layer_commit.
	bool local2d_pool_reset_this_frame;

	/*!
	 * XR_DXR_cursor_depth v5, the runtime draws the cursor (ADR-046
	 * Amendment 2 B).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero for a session that never chained
	 * XrCursorDepthDrawInfoDXR. layer_commit tests `req.requested` and does
	 * nothing else; the default look and the renderer's sprite image are
	 * built on the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_draw_request req;
		//! The shared default look, uploaded to the renderer on change.
		struct comp_cursor_look look;
		uint64_t default_gen;
		bool default_uploaded;
		bool warned_zones;
		bool warned_routed;
	} cursor_draw;

	/*!
	 * XR_DXR_cursor_depth v7, measured disparity (ADR-046 Amendment 3).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero for a session that never chained
	 * the measured-disparity source. layer_commit tests `req.requested` and
	 * `in_flight` and does nothing else; the command pool, staging buffers,
	 * fences and query pool are created on the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_measure_request req;
		VkCommandPool pool;
		VkQueryPool queries; //!< 2 timestamps per slot (GPU cost evidence), or null
		float ts_period_ns;
		struct
		{
			VkBuffer buf;
			VkDeviceMemory mem;
			uint8_t *mapped;
			VkDeviceSize size;
			VkCommandBuffer cmd;
			VkFence fence;
			bool in_flight;
			struct u_cursor_measure_request req;
			struct u_cursor_measure_plan plan;
			enum u_cursor_measure_format format;
			uint32_t pitch;      //!< bytes per row of each view's copy
			uint32_t view_bytes; //!< offset of view B's copy
		} slot[3];
		uint32_t next_slot;
		uint32_t in_flight;
		bool announced;
		bool warned_format;
		bool failed; //!< setup failed once: stop trying (one-time WARN)
		struct u_cursor_measure_cache cache;
		//! Newest finished measurement; guarded by `cursor_measure_mutex`.
		struct u_cursor_measure_result result;
		uint32_t stat_n, stat_reused;
		uint64_t stat_cpu_ns, stat_cpu_max_ns;
		bool warned_uncached;
		double stat_gpu_ns, stat_gpu_max_ns;
	} cursor_measure;
	//! Guards cursor_measure.result: the locate may run on another thread.
	//! A leaf lock (c->mutex can stay held across a weave hand-off).
	struct os_mutex cursor_measure_mutex;
};

/*
 *
 * Helper functions
 *
 */

#ifdef XRT_OS_MACOS
/*!
 * Import an IOSurface as a VkImage for shared texture rendering.
 *
 * Uses VK_EXT_metal_objects to import the IOSurface, export the MTLTexture,
 * and allocate memory via VK_EXT_external_memory_metal.
 */
static bool
import_shared_iosurface(struct comp_vk_native_compositor *c, void *iosurface_handle)
{
	struct vk_bundle *vk = &c->vk;

#if defined(VK_EXT_metal_objects) && defined(VK_EXT_external_memory_metal)
	if (!vk->has_EXT_metal_objects || !vk->has_EXT_external_memory_metal) {
		U_LOG_E("VK_EXT_metal_objects or VK_EXT_external_memory_metal not available");
		return false;
	}

	IOSurfaceRef surface = (IOSurfaceRef)iosurface_handle;
	uint32_t width = (uint32_t)IOSurfaceGetWidth(surface);
	uint32_t height = (uint32_t)IOSurfaceGetHeight(surface);

	if (width == 0 || height == 0) {
		U_LOG_E("IOSurface has zero dimensions");
		return false;
	}

	U_LOG_W("Importing IOSurface %ux%u as VkImage for shared texture", width, height);

	// Chain: VkImageCreateInfo -> VkImportMetalIOSurfaceInfoEXT -> VkExportMetalObjectCreateInfoEXT
	VkExportMetalObjectCreateInfoEXT export_metal_tex_info = {
	    .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT,
	    .pNext = NULL,
	    .exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT,
	};
	VkImportMetalIOSurfaceInfoEXT import_iosurface_info = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_METAL_IO_SURFACE_INFO_EXT,
	    .pNext = &export_metal_tex_info,
	    .ioSurface = surface,
	};

	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .pNext = &import_iosurface_info,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,  // IOSurface is BGRA8
	    .extent = {width, height, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	             VK_IMAGE_USAGE_SAMPLED_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};

	VkResult ret = vk->vkCreateImage(vk->device, &image_ci, NULL, &c->shared_image);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkCreateImage for shared IOSurface failed: %d", ret);
		return false;
	}

	// Export MTLTexture from the VkImage (MoltenVK created it from the IOSurface)
	VkExportMetalTextureInfoEXT export_tex_info = {
	    .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT,
	    .image = c->shared_image,
	    .imageView = VK_NULL_HANDLE,
	    .bufferView = VK_NULL_HANDLE,
	    .plane = VK_IMAGE_ASPECT_COLOR_BIT,
	    .mtlTexture = NULL,
	};
	VkExportMetalObjectsInfoEXT export_objects_info = {
	    .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
	    .pNext = &export_tex_info,
	};
	vk->vkExportMetalObjectsEXT(vk->device, &export_objects_info);

	void *metal_texture_handle = (void *)export_tex_info.mtlTexture;
	if (metal_texture_handle == NULL) {
		U_LOG_E("Failed to export MTLTexture from shared VkImage");
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		return false;
	}

	// Get memory requirements
	VkMemoryRequirements requirements = {0};
	vk->vkGetImageMemoryRequirements(vk->device, c->shared_image, &requirements);

	// Get valid memory type bits from the MTLTexture
	VkMemoryMetalHandlePropertiesEXT metal_props = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_METAL_HANDLE_PROPERTIES_EXT,
	};
	ret = vk->vkGetMemoryMetalHandlePropertiesEXT(
	    vk->device,
	    VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLTEXTURE_BIT_EXT,
	    metal_texture_handle,
	    &metal_props);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkGetMemoryMetalHandlePropertiesEXT failed: %d", ret);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		return false;
	}

	requirements.memoryTypeBits = metal_props.memoryTypeBits;

	// Import memory using the MTLTexture handle with dedicated allocation
	// (matches vk_helpers.c pattern for Metal texture import)
	VkImportMemoryMetalHandleInfoEXT import_memory_info = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_METAL_HANDLE_INFO_EXT,
	    .pNext = NULL,
	    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLTEXTURE_BIT_EXT,
	    .handle = metal_texture_handle,
	};

	VkMemoryDedicatedAllocateInfoKHR dedicated_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR,
	    .pNext = &import_memory_info,
	    .image = c->shared_image,
	    .buffer = VK_NULL_HANDLE,
	};

	// Find a valid memory type
	VkPhysicalDeviceMemoryProperties mem_props;
	vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mem_props);

	uint32_t memory_type_index = UINT32_MAX;
	for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
		if ((requirements.memoryTypeBits & (1u << i)) != 0) {
			memory_type_index = i;
			break;
		}
	}
	if (memory_type_index == UINT32_MAX) {
		U_LOG_E("No valid memory type for shared IOSurface");
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		return false;
	}

	VkMemoryAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .pNext = &dedicated_info,
	    .allocationSize = requirements.size,
	    .memoryTypeIndex = memory_type_index,
	};

	ret = vk->vkAllocateMemory(vk->device, &alloc_info, NULL, &c->shared_memory);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkAllocateMemory for shared IOSurface failed: %d", ret);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		return false;
	}

	ret = vk->vkBindImageMemory(vk->device, c->shared_image, c->shared_memory, 0);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkBindImageMemory for shared IOSurface failed: %d", ret);
		vk->vkFreeMemory(vk->device, c->shared_memory, NULL);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		c->shared_memory = VK_NULL_HANDLE;
		return false;
	}

	// Create image view
	VkImageViewCreateInfo view_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = c->shared_image,
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
	                   VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
	    .subresourceRange = {
	        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	        .baseMipLevel = 0,
	        .levelCount = 1,
	        .baseArrayLayer = 0,
	        .layerCount = 1,
	    },
	};

	ret = vk->vkCreateImageView(vk->device, &view_ci, NULL, &c->shared_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkCreateImageView for shared IOSurface failed: %d", ret);
		vk->vkFreeMemory(vk->device, c->shared_memory, NULL);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		c->shared_memory = VK_NULL_HANDLE;
		return false;
	}

	c->has_shared_texture = true;
	c->settings.preferred.width = width;
	c->settings.preferred.height = height;

	U_LOG_W("Shared IOSurface imported: %ux%u, VkImage=%p, VkImageView=%p",
	        width, height, (void *)(uintptr_t)c->shared_image,
	        (void *)(uintptr_t)c->shared_view);
	return true;
#else
	U_LOG_E("VK_EXT_metal_objects not available at compile time");
	return false;
#endif
}
#endif // XRT_OS_MACOS

#ifdef XRT_OS_WINDOWS
/*!
 * Import a D3D11 shared texture HANDLE as a VkImage for shared texture rendering.
 *
 * Uses VK_KHR_external_memory_win32 to import the D3D11 MISC_SHARED handle
 * as VkDeviceMemory backed by the same GPU resource.
 */
static bool
import_shared_d3d11_texture(struct comp_vk_native_compositor *c, void *shared_handle)
{
	struct vk_bundle *vk = &c->vk;

	if (shared_handle == NULL) {
		U_LOG_E("shared_handle is NULL");
		return false;
	}

	/*
	 * #1539: VK_KHR_external_memory_win32 is optional-if-present now. The
	 * texture class has no fallback — the whole point is to weave into the
	 * app's shared texture — so fail cleanly here and let create() turn it
	 * into XRT_ERROR_VULKAN at xrCreateSession.
	 */
	if (!vk_has_external_memory_win32(vk)) {
		U_LOG_E(
		    "Texture-class Vulkan app: VK_KHR_external_memory_win32 is not enabled on this VkDevice - "
		    "cannot import the shared D3D11 texture. Enable the extension returned by "
		    "xrGetVulkanDeviceExtensionsKHR, or use a handle/hosted-class app.");
		return false;
	}

	// Size the VkImage to match the app's shared texture exactly. The app sizes
	// it to the display-native worst-case atlas (ADR-010 — display pixels), and
	// `settings.preferred` isn't populated yet at import time (the HWND/screen
	// sizing runs later in create), so reading it here gives 0 → a 1920x1080
	// guess that aliases only a sub-rect of the real 3840x2160 texture and weaves
	// the content squished into a corner (#613). Use the head device's native
	// screen dimensions — the same source the app's displayPixelWidth/Height
	// comes from — mirroring the macOS path that reads the actual IOSurface size.
	uint32_t width = 0, height = 0;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		width = c->xdev->hmd->screens[0].w_pixels;
		height = c->xdev->hmd->screens[0].h_pixels;
	}
	if (width == 0 || height == 0) {
		width = 1920;
		height = 1080;
	}

	U_LOG_W("Importing D3D11 shared texture as VkImage: %ux%u, handle=%p",
	        width, height, shared_handle);

	// Create VkImage with external memory info for D3D11 KMT handle
	VkExternalMemoryImageCreateInfo external_ci = {
	    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
	    .pNext = NULL,
	    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT,
	};

	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .pNext = &external_ci,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .extent = {width, height, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	             VK_IMAGE_USAGE_SAMPLED_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};

	VkResult ret = vk->vkCreateImage(vk->device, &image_ci, NULL, &c->shared_image);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkCreateImage for shared D3D11 texture failed: %d", ret);
		return false;
	}

	// Get memory requirements
	VkMemoryRequirements requirements = {0};
	vk->vkGetImageMemoryRequirements(vk->device, c->shared_image, &requirements);

	// Import D3D11 KMT handle as Vulkan memory
	VkImportMemoryWin32HandleInfoKHR import_memory_info = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
	    .pNext = NULL,
	    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT,
	    .handle = (HANDLE)shared_handle,
	};

	VkMemoryDedicatedAllocateInfoKHR dedicated_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR,
	    .pNext = &import_memory_info,
	    .image = c->shared_image,
	    .buffer = VK_NULL_HANDLE,
	};

	// Find a valid memory type (device-local preferred)
	VkPhysicalDeviceMemoryProperties mem_props;
	vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mem_props);

	/*
	 * #879: an IMPORT must pick its memoryTypeIndex from
	 * VkMemoryWin32HandlePropertiesKHR::memoryTypeBits — the plain image
	 * requirements alone chose index 0 where the handle's legal set differed
	 * (VUID-VkMemoryAllocateInfo-memoryTypeIndex-00645). Both constraints
	 * apply, so intersect; fall back to the image bits if the proc is
	 * unavailable.
	 */
	uint32_t import_legal_bits = requirements.memoryTypeBits;
#if defined(VK_USE_PLATFORM_WIN32_KHR)
	/*
	 * Resolved LOCALLY, not via vk_bundle: the bundle struct crosses the
	 * plug-in ABI boundary (the DP factory receives &c->vk), so adding a slot
	 * mid-struct is an ADR-020 break — and vk_init_from_given loads the
	 * external-memory procs conditionally anyway.
	 */
	PFN_vkGetMemoryWin32HandlePropertiesKHR get_handle_props =
	    (PFN_vkGetMemoryWin32HandlePropertiesKHR)vk->vkGetDeviceProcAddr(
	        vk->device, "vkGetMemoryWin32HandlePropertiesKHR");
	if (get_handle_props != NULL) {
		VkMemoryWin32HandlePropertiesKHR hp = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR,
		};
		if (get_handle_props(vk->device,
		                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT,
		                     (HANDLE)shared_handle, &hp) == VK_SUCCESS &&
		    hp.memoryTypeBits != 0) {
			import_legal_bits = hp.memoryTypeBits & requirements.memoryTypeBits;
			if (import_legal_bits == 0) {
				import_legal_bits = hp.memoryTypeBits;
			}
		}
	}
#endif

	uint32_t memory_type_index = UINT32_MAX;
	for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
		if ((import_legal_bits & (1u << i)) != 0) {
			memory_type_index = i;
			break;
		}
	}
	if (memory_type_index == UINT32_MAX) {
		U_LOG_E("No valid memory type for shared D3D11 texture");
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		return false;
	}

	VkMemoryAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .pNext = &dedicated_info,
	    .allocationSize = requirements.size,
	    .memoryTypeIndex = memory_type_index,
	};

	ret = vk->vkAllocateMemory(vk->device, &alloc_info, NULL, &c->shared_memory);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkAllocateMemory for shared D3D11 texture failed: %d", ret);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		return false;
	}

	ret = vk->vkBindImageMemory(vk->device, c->shared_image, c->shared_memory, 0);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkBindImageMemory for shared D3D11 texture failed: %d", ret);
		vk->vkFreeMemory(vk->device, c->shared_memory, NULL);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		c->shared_memory = VK_NULL_HANDLE;
		return false;
	}

	// Create image view
	VkImageViewCreateInfo view_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = c->shared_image,
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
	                   VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
	    .subresourceRange = {
	        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	        .baseMipLevel = 0,
	        .levelCount = 1,
	        .baseArrayLayer = 0,
	        .layerCount = 1,
	    },
	};

	ret = vk->vkCreateImageView(vk->device, &view_ci, NULL, &c->shared_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("vkCreateImageView for shared D3D11 texture failed: %d", ret);
		vk->vkFreeMemory(vk->device, c->shared_memory, NULL);
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
		c->shared_image = VK_NULL_HANDLE;
		c->shared_memory = VK_NULL_HANDLE;
		return false;
	}

	c->has_shared_texture = true;
	c->tt.tex_w = width; // ADR-060: the clamp of every texture target resolve
	c->tt.tex_h = height;

	U_LOG_W("Shared D3D11 texture imported: %ux%u, VkImage=%p, VkImageView=%p",
	        width, height, (void *)(uintptr_t)c->shared_image,
	        (void *)(uintptr_t)c->shared_view);
	return true;
}
#endif // XRT_OS_WINDOWS

#ifdef XRT_OS_WINDOWS
/*
 *
 * ADR-060 texture target binding helpers (#2721; the vk_native twins of the
 * d3d12_tt_* helpers in comp_d3d12_compositor.cpp).
 *
 */

static inline bool
vk_tt_bound(const struct comp_vk_native_compositor *c)
{
	return c->tt.frame.bound; // set at create, immutable after
}

/*!
 * Resolve the named (reference window, rect) NOW, clamped to the shared
 * texture. One computation for phase, metrics and canvas (ADR-060 §2). With
 * @p remember (the weave path's metrics read, weave thread only) the resolve
 * is kept for the present origin and the state reply of the same frame.
 */
static bool
vk_tt_resolve(struct comp_vk_native_compositor *c,
              bool for_locate,
              bool remember,
              struct comp_texture_target_resolved *out)
{
	out->valid = false;
	if (!vk_tt_bound(c)) {
		return false;
	}
	if (remember && c->tt.weave_fresh) {
		// The frame's one resolve, taken at the top of the shared-texture branch.
		c->tt.weave_fresh = false;
		*out = c->tt.weave_r;
		return out->valid;
	}
	struct comp_texture_target named;
	os_mutex_lock(&c->tt.mutex);
	named = (for_locate && c->tt.locate_valid) ? c->tt.locate : c->tt.frame;
	os_mutex_unlock(&c->tt.mutex);
	const bool ok = comp_texture_target_resolve_win32(&named, c->tt.tex_w, c->tt.tex_h, out);
	if (ok && remember) {
		c->tt.weave_r = *out;
		c->tt.weave_named = named;
	}
	return ok;
}

/*!
 * The client region zone / Local2D / mask rects are expressed in, and (when
 * @p out_origin is non-NULL) its origin on the desktop. Under a texture target
 * binding that region IS the target (ADR-060 §3) — the xrEndFrame slot, or
 * with @p for_locate the current locate's target if it chained one; otherwise
 * the window's client area. False when it cannot be resolved.
 */
static bool
vk_client_geometry_ex(struct comp_vk_native_compositor *c,
                      uint32_t *out_w,
                      uint32_t *out_h,
                      POINT *out_origin,
                      bool for_locate,
                      bool remember)
{
	if (vk_tt_bound(c)) {
		struct comp_texture_target_resolved r;
		if (!vk_tt_resolve(c, for_locate, remember, &r)) {
			return false;
		}
		*out_w = r.screen.w;
		*out_h = r.screen.h;
		if (out_origin != NULL) {
			out_origin->x = r.screen.x;
			out_origin->y = r.screen.y;
		}
		return true;
	}
	HWND wnd = (HWND)c->hwnd;
	RECT rc;
	if (wnd == NULL || !GetClientRect(wnd, &rc) || rc.right <= 0 || rc.bottom <= 0) {
		return false;
	}
	if (out_origin != NULL) {
		out_origin->x = 0;
		out_origin->y = 0;
		if (!ClientToScreen(wnd, out_origin)) {
			return false;
		}
	}
	*out_w = (uint32_t)rc.right;
	*out_h = (uint32_t)rc.bottom;
	return true;
}

static inline bool
vk_client_geometry(
    struct comp_vk_native_compositor *c, uint32_t *out_w, uint32_t *out_h, POINT *out_origin, bool for_locate)
{
	return vk_client_geometry_ex(c, out_w, out_h, out_origin, for_locate, false);
}

/*!
 * The window whose monitor answers DPI / refresh questions: our window, else
 * the bound reference window.
 */
static HWND
vk_geometry_hwnd(struct comp_vk_native_compositor *c)
{
	if (c->hwnd != NULL || !vk_tt_bound(c)) {
		return (HWND)c->hwnd;
	}
	os_mutex_lock(&c->tt.mutex);
	HWND ref = (HWND)c->tt.frame.ref;
	os_mutex_unlock(&c->tt.mutex);
	return ref;
}

//! Store what a bound frame used — XrWin32TextureTargetStateDXR at the next xrWaitFrame.
static void
vk_tt_store_state(struct comp_vk_native_compositor *c, uint64_t flags)
{
	const struct comp_texture_target_resolved *r = &c->tt.weave_r;
	os_mutex_lock(&c->tt.mutex);
	c->tt.state.valid = true;
	c->tt.state.flags = flags;
	c->tt.state.screen_x = r->screen.x;
	c->tt.state.screen_y = r->screen.y;
	c->tt.state.rect_x = c->tt.weave_named.x;
	c->tt.state.rect_y = c->tt.weave_named.y;
	c->tt.state.rect_w = r->screen.w;
	c->tt.state.rect_h = r->screen.h;
	c->tt.state.display_time_ns = c->layer_accum.data.display_time_ns;
	os_mutex_unlock(&c->tt.mutex);
}
/*!
 * ADR-060 (#2721), windowless path: the lens wish of the DP's screen follows
 * the target the way the segment manager's primary follows a window (#2247):
 * 2D once the target has been wholly on another screen for the hand-off's
 * 0.5 s, back to the session's wish at once. Edges only. Weave thread.
 */
static void
vk_tt_lens_follow(struct comp_vk_native_compositor *c, enum comp_texture_target_coverage cov)
{
	const uint64_t now = os_monotonic_get_ns();
	if (cov != COMP_TEXTURE_TARGET_COVERAGE_OFF_PANEL) {
		c->tt.off_panel_since_ns = 0;
	} else if (c->tt.off_panel_since_ns == 0) {
		c->tt.off_panel_since_ns = now;
	}
	const bool uncovered =
	    c->tt.off_panel_since_ns != 0 && now - c->tt.off_panel_since_ns >= (uint64_t)U_TIME_1S_IN_NS / 2;
	if (uncovered == c->seg_primary_uncovered || c->display_processor == NULL) {
		return;
	}
	// The same latch the request_display_mode entry point reads, so a mode
	// request while the target is away keeps the screen at 2D.
	c->seg_primary_uncovered = uncovered;
	const bool want = c->hardware_display_3d && !uncovered && !c->window_hidden;
	(void)xrt_display_processor_request_display_mode(c->display_processor, want);
	U_LOG_W("ADR-060: the texture target %s the 3D screen%s — its lens wish %s (vk, #2721)",
	        uncovered ? "has been off" : "is back on", uncovered ? " for 0.5 s" : "", want ? "3D" : "2D");
}
#endif // XRT_OS_WINDOWS

static inline struct comp_vk_native_compositor *
vk_comp(struct xrt_compositor *xc)
{
	return (struct comp_vk_native_compositor *)xc;
}

/*
 *
 * xrt_compositor member functions
 *
 */

static xrt_result_t
vk_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                               const struct xrt_swapchain_create_info *info,
                                               struct xrt_swapchain_create_properties *xsccp)
{
	// Must agree with what comp_vk_native_swapchain_create actually allocates:
	// one image for a static swapchain, triple buffering otherwise (#1504).
	xsccp->image_count = comp_swapchain_image_count(info->create, 3);
	xsccp->extra_bits = (enum xrt_swapchain_usage_bits)0;
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_create_swapchain(struct xrt_compositor *xc,
                                const struct xrt_swapchain_create_info *info,
                                struct xrt_swapchain **out_xsc)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	// #1962: a new swapchain restarts the hand-off scorer's warm-up.
	os_mutex_lock(&c->weave_hand.mutex);
	c->hand_async.sc_gen++;
	os_mutex_unlock(&c->weave_hand.mutex);
#endif
	return comp_vk_native_swapchain_create(c, info, out_xsc);
}

static xrt_result_t
vk_compositor_import_swapchain(struct xrt_compositor *xc,
                                const struct xrt_swapchain_create_info *info,
                                struct xrt_image_native *native_images,
                                uint32_t image_count,
                                struct xrt_swapchain **out_xsc)
{
	return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
}

static xrt_result_t
vk_compositor_import_fence(struct xrt_compositor *xc,
                            xrt_graphics_sync_handle_t handle,
                            struct xrt_compositor_fence **out_xcf)
{
	return XRT_ERROR_FENCE_CREATE_FAILED;
}

static xrt_result_t
vk_compositor_create_semaphore(struct xrt_compositor *xc,
                                xrt_graphics_sync_handle_t *out_handle,
                                struct xrt_compositor_semaphore **out_xcsem)
{
	return XRT_ERROR_FENCE_CREATE_FAILED;
}

static xrt_result_t
vk_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	U_LOG_I("VK native compositor session begin - target=%p, renderer=%p",
	        (void *)c->target, (void *)c->renderer);

	// Notify the DP that the host activity is foregrounded. On Android
	// this propagates to the vendor SDK's on_resume hook so the plug-in
	// can re-enable face-tracking + restore backlight after a pause.
	xrt_display_processor_on_resume(c->display_processor);

	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_end_session(struct xrt_compositor *xc)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	U_LOG_I("VK native compositor session end");

	// Counterpart of begin_session: notify the DP we're backgrounding
	// so the vendor SDK can stop face-tracking + dim the backlight for
	// power. Safe even if the DP doesn't implement on_pause — the
	// helper NULL-checks the vtable slot.
	xrt_display_processor_on_pause(c->display_processor);

	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_predict_frame(struct xrt_compositor *xc,
                             int64_t *out_frame_id,
                             int64_t *out_wake_time_ns,
                             int64_t *out_predicted_gpu_time_ns,
                             int64_t *out_predicted_display_time_ns,
                             int64_t *out_predicted_display_period_ns)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	c->frame_id++;
	*out_frame_id = c->frame_id;

	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	int64_t period_ns = (int64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate);

	// #867: measured wait_frame->scanout lookahead when available; the
	// period*2 constant only holds for an app keeping up at queue depth 1.
	int64_t lookahead_ns = period_ns * 2;
	if (c->target != NULL) {
		uint64_t measured = comp_vk_native_target_get_predicted_lookahead_ns(c->target);
		if (measured != 0) {
			lookahead_ns = (int64_t)measured;
		}
		comp_vk_native_target_mark_wait_frame(c->target);
	}
#ifdef XRT_OS_WINDOWS
	else if (c->split != NULL) {
		// #2327: under the split there is no VK target — the hub's target owns
		// the weave and the present, so ITS #867 ledger is the measured one.
		// The fixed two-period fallback over-promised by ~0.75 ms (D < 0).
		const uint64_t measured = comp_hub_d3d11_get_predicted_lookahead_ns(c->split);
		if (measured != 0) {
			lookahead_ns = (int64_t)measured;
		}
		comp_hub_d3d11_mark_wait_frame(c->split);
	}
#endif
	*out_predicted_display_time_ns = now_ns + lookahead_ns;
	// #1257 partition: panel period on purpose — see wait_frame's note on
	// the double-pacing failure.
	*out_predicted_display_period_ns = period_ns;
	*out_wake_time_ns = now_ns;
	*out_predicted_gpu_time_ns = period_ns;

	// The spec requires predictedDisplayTime to strictly increase across
	// xrWaitFrame calls, and CTS enforces it. The old period*2 constant
	// satisfied that for free — `now` only advances — but a MEASURED
	// lookahead can shrink between calls (the EMA moves), and if it shrinks
	// by more than `now` advanced the prediction would step backwards.
	// Clamp forward; `now` overtakes the floor again within a frame or two.
	if (*out_predicted_display_time_ns <= (int64_t)c->last_display_time_ns) {
		*out_predicted_display_time_ns = (int64_t)c->last_display_time_ns + 1;
	}
	c->last_display_time_ns = (uint64_t)*out_predicted_display_time_ns;

	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_wait_frame(struct xrt_compositor *xc,
                          int64_t *out_frame_id,
                          int64_t *out_predicted_display_time_ns,
                          int64_t *out_predicted_display_period_ns)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

#ifdef XRT_OS_WINDOWS
	if (c->owns_window && c->own_window != NULL &&
	    !comp_d3d11_window_is_valid(c->own_window)) {
		// #999: graceful exit request, not a lost session.
		U_LOG_I("Window closed - requesting session exit");
		return XRT_ERROR_COMPOSITOR_WINDOW_CLOSED;
	}
	// The hub's output device was removed/reset (display hotplug, driver
	// reset): every weave now fails fast, so report the session lost rather
	// than commit black frames forever. Read without c->mutex, as the hub
	// reads further down this function already are; the latch only ever goes
	// false -> true.
	if (c->split != NULL && comp_hub_d3d11_is_device_lost(c->split)) {
		return XRT_ERROR_COMPOSITOR_DEVICE_LOST;
	}
#endif
	// The app's Vulkan device stopped accepting submits (driver reset / GPU
	// engine timeout): the compose or the readback submit has failed on every
	// frame for a while, so nothing new can reach the window. Report the
	// session lost so the app can recreate it or exit, instead of committing
	// frames that are dropped forever. Lock-free reads of false -> true
	// latches, like the hub's above.
	if (comp_vk_native_renderer_is_device_lost(c->renderer) ||
	    (c->target != NULL && comp_vk_native_target_is_device_lost(c->target))) {
		return XRT_ERROR_COMPOSITOR_DEVICE_LOST;
	}

#ifdef XRT_OS_MACOS
	if (c->owns_window && c->macos_window != NULL &&
	    !comp_vk_native_window_macos_is_valid(c->macos_window)) {
		// #999: graceful exit request, not a lost session.
		U_LOG_I("Window closed - requesting session exit");
		return XRT_ERROR_COMPOSITOR_WINDOW_CLOSED;
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	if (c->owns_window && c->xcb_window != NULL &&
	    !comp_vk_native_window_xcb_is_valid(c->xcb_window)) {
		// #999: graceful exit request, not a lost session.
		U_LOG_I("Window closed - requesting session exit");
		return XRT_ERROR_COMPOSITOR_WINDOW_CLOSED;
	}
#endif

	int64_t period_ns = (int64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate);

	// #1257 partition: block until the app's next slot BEFORE taking any
	// lock — the repaint loop keeps weaving the other slots underneath
	// this sleep. No-op unless DXR_APP_FRAME_DIVISOR >= 2. Supported tier
	// = the #918 split's d3d11 fill arm, hybrid OR same-adapter (ADR-039
	// Phase A accepted) — the measured configs; the throttle refuses
	// cleanly elsewhere (see u_app_partition.h). Keying on the split
	// being ACTIVE is what couples this gate to DXR_SPLIT_SAME_ADAPTER's
	// default by construction.
	{
		bool part_tier_ok = false;
#ifdef XRT_OS_WINDOWS
		part_tier_ok = (c->split != NULL);
#endif
#ifdef XRT_OS_ANDROID
		/*
		 * #902 + #1257: the partition's precondition is a STEADY, KNOWN
		 * schedule — which is why it was gated on the #918 split, the only
		 * arm that had one. Purely in-process tiers were refused because they
		 * tick with 17-23 ms holes and cannot hold a fill schedule.
		 *
		 * The vblank grid supplies that schedule on Android for the first
		 * time: a measured period and a real phase anchor from
		 * VK_GOOGLE_display_timing, rather than an assumed rate. The
		 * supporting evidence that this tier can now sustain it is the grid
		 * pacing result — a panel-rate 59.9 fps against a 59.86 Hz panel,
		 * from an app running at ~28. Serving a known schedule is strictly
		 * less work than discovering one.
		 *
		 * Still gated on the grid actually being trusted, not merely on the
		 * platform: with no display timing this is exactly the in-process
		 * tier the original gate refused, and it should keep refusing.
		 */
		part_tier_ok = (c->target != NULL &&
		                comp_vk_native_target_vblank_period_ns(c->target) != 0);
#endif
		u_app_partition_throttle(&c->repaint.partition, (uint64_t)period_ns, part_tier_ok);
#ifdef XRT_OS_WINDOWS
		// #1482: the app's frame-latency wait lives on the split's d3d11
		// target, so that target is what has to stop draining surplus
		// tokens (#868) while the grid is pacing — otherwise the drain
		// takes the app's own credit and the app blocks for the full wait
		// bound on a signal it just deleted. Same key as everywhere else:
		// this compositor's own grid, not the process-wide state.
		if (c->split != NULL) {
			comp_hub_d3d11_set_app_paced(c->split, c->repaint.partition.next_release_ns != 0);
		}
#endif
	}

	c->frame_id++;
	*out_frame_id = c->frame_id;

	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	// #867: measured wait_frame->scanout lookahead when available; the
	// period*2 constant only holds for an app keeping up at queue depth 1.
	int64_t lookahead_ns = period_ns * 2;
	if (c->target != NULL) {
		uint64_t measured = comp_vk_native_target_get_predicted_lookahead_ns(c->target);
		if (measured != 0) {
			lookahead_ns = (int64_t)measured;
		}
		comp_vk_native_target_mark_wait_frame(c->target);
	}
#ifdef XRT_OS_WINDOWS
	else if (c->split != NULL) {
		// #2327: under the split there is no VK target — the hub's target owns
		// the weave and the present, so ITS #867 ledger is the measured one.
		// The fixed two-period fallback over-promised by ~0.75 ms (D < 0).
		const uint64_t measured = comp_hub_d3d11_get_predicted_lookahead_ns(c->split);
		if (measured != 0) {
			lookahead_ns = (int64_t)measured;
		}
		comp_hub_d3d11_mark_wait_frame(c->split);
	}
#endif
	*out_predicted_display_time_ns = now_ns + lookahead_ns;
	// #1257 partition: deliberately still the PANEL period, never D x period.
	// Reporting the stretched period made well-behaved apps pace themselves
	// by it ON TOP of the wait_frame throttle; with a vsync-blocking present
	// the two stacked into ~(stride + period) cycles and the app slid off
	// its slots (measured: 14/s against a 20/s schedule on this tier, while
	// the non-blocking bridge held 20.0). Pacing lives in exactly one place
	// — the throttle — and animation steps by predictedDisplayTime deltas,
	// which stride honestly under the partition.
	*out_predicted_display_period_ns = period_ns;

	// The spec requires predictedDisplayTime to strictly increase across
	// xrWaitFrame calls, and CTS enforces it. The old period*2 constant
	// satisfied that for free — `now` only advances — but a MEASURED
	// lookahead can shrink between calls (the EMA moves), and if it shrinks
	// by more than `now` advanced the prediction would step backwards.
	// Clamp forward; `now` overtakes the floor again within a frame or two.
	if (*out_predicted_display_time_ns <= (int64_t)c->last_display_time_ns) {
		*out_predicted_display_time_ns = (int64_t)c->last_display_time_ns + 1;
	}
	c->last_display_time_ns = (uint64_t)*out_predicted_display_time_ns;

	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_mark_frame(struct xrt_compositor *xc,
                          int64_t frame_id,
                          enum xrt_compositor_frame_point point,
                          int64_t when_ns)
{
	return XRT_SUCCESS;
}

/*!
 * #868: a target or atlas recreate invalidates everything the repaint replay
 * cached — the target images it would weave into, and the backdrop / mask /
 * atlas views it deliberately reuses rather than re-deriving. Disarm it and
 * drop the handles so no replay can resurrect them.
 *
 * Costs at most one frame of repaint: layer_commit re-arms unconditionally
 * (`c->repaint.armed = !zero_copy`) on the next real app frame, so this
 * self-heals without any re-arm bookkeeping here.
 *
 * Caller MUST hold c->mutex.
 */
static void
vk_repaint_disarm_locked(struct comp_vk_native_compositor *c)
{
	c->repaint.armed = false;
	c->repaint.backdrop_view = 0;
	c->repaint.backdrop_w = 0;
	c->repaint.backdrop_h = 0;
	c->repaint.mask_view = 0;
	c->repaint.atlas_image = 0;
	c->repaint.atlas_view = 0;
}

/*!
 * #1178 — THE WINDOW-FOLLOW. Resize whichever object owns the present.
 *
 * This compositor has two possible presentation surfaces and exactly one of them
 * exists at a time:
 *
 *  - the **Vulkan swapchain** on the app's own adapter (`c->target`), or
 *  - under the output-device split (#918 VK-1), a **DXGI swapchain on the SCANOUT
 *    adapter**, owned by `c->split`. There `c->target` is NULL for the entire
 *    session — not transiently, by construction (see the `c->split == NULL`
 *    guards around the Vulkan weaver and target creation in the session setup).
 *
 * The resize path used to be spelled `if (c->target != NULL) { resize it }`,
 * which reads like a null check and is really a MODE test — and under the split
 * it silently selected "resize nothing". Nothing else on the path noticed:
 * `settings.preferred` still followed the window, so the view dims, the content
 * box, the bridge's egress ring and every `[RENDER]` counter tracked it frame by
 * frame. The one thing left behind was the surface actually being scanned out,
 * so the picture kept its old geometry with DXGI scaling or clipping it into the
 * new window — a defect no counter in the pipeline can see.
 *
 * So the dispatch lives here, in one function whose contract is the whole
 * invariant: **the output follows the window**. A third output owner has to be
 * added to this function or it will present at the wrong size — and the tripwire
 * in `comp_hub_d3d11_weave_and_present` says so out loud if one ever is not.
 *
 * Returns false only when the split's scanout chain refused the size for a
 * reason OTHER than a lost device — the caller then leaves the preferred size
 * unapplied so the next begin_frame retries. A lost device returns true: there
 * is nothing to retry, and wait_frame reports the session lost.
 *
 * Caller MUST hold c->mutex.
 */
static bool
vk_output_follow_window_locked(struct comp_vk_native_compositor *c, uint32_t width, uint32_t height)
{
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		// The scanout chain is the runtime's own, on the runtime's own
		// device; no Vulkan object is involved and there is nothing to
		// drain on the app's Vulkan device.
		if (comp_hub_d3d11_resize_target(c->split, width, height)) {
			return true;
		}
		return comp_hub_d3d11_is_device_lost(c->split);
	}
#endif

	if (c->target != NULL) {
		comp_vk_native_target_resize(c->target, width, height);
		/*
		 * #602: drain the GPU after recreating the swapchain. The
		 * steady-state per-frame path no longer calls vkDeviceWaitIdle (it
		 * used to, incidentally, via the renderer resize), so without this
		 * an in-flight frame can present/sample a just-destroyed swapchain
		 * image → VK_ERROR_DEVICE_LOST. Window resizes are rare, so the
		 * stall here is fine.
		 *
		 * #602: the DP's target-handle-keyed caches are now stale. The
		 * notification is NOT issued here — it is issued once, for every
		 * recreate, at the acquire boundary in vk_dp_weave_and_present (see
		 * dp_notified_target_generation). Notifying only here missed the
		 * recreate that target_acquire performs on VK_ERROR_OUT_OF_DATE_KHR,
		 * which is how a stale cache reached the GPU and lost the device.
		 * Deferring to the acquire is safe: nothing uses the DP in between.
		 */
		c->vk.vkDeviceWaitIdle(c->vk.device);
	}
	return true;
}

static bool
dxr_weave_app_submit_guard(void);
static bool
vk_weave_blocked(struct comp_vk_native_compositor *c);
//! #2095: the depth-1 wait on the newest chained weave (defined with the ring helpers).
static uint64_t
vk_weave_sync_wait_latest(struct comp_vk_native_compositor *c, const char *who);

static xrt_result_t
vk_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	/*
	 * #1394: never take c->mutex once the weave is wedged.
	 *
	 * The window-follow blocks below all lock it on a size change, and a
	 * wedged weave holds it forever — so the first resize after a wedge would
	 * freeze xrBeginFrame exactly the way xrEndFrame used to freeze. Skipping
	 * the follow costs a stale output size on a display that is not updating
	 * anyway.
	 */
	const bool weave_blocked = vk_weave_blocked(c);
	// Android has no window-follow block below (the surface is republished
	// through XR_DXR_android_surface_binding, not polled here), so begin_frame
	// takes no lock there and the guard has nothing to gate.
	(void)weave_blocked;

#ifdef XRT_OS_WINDOWS
	if (c->hwnd != NULL && !weave_blocked) {
		RECT rect;
		if (GetClientRect((HWND)c->hwnd, &rect)) {
			uint32_t new_width = (uint32_t)(rect.right - rect.left);
			uint32_t new_height = (uint32_t)(rect.bottom - rect.top);

			if (new_width > 0 && new_height > 0 &&
			    (new_width != c->settings.preferred.width ||
			     new_height != c->settings.preferred.height)) {

				/*
				 * #868: the recreate below MUST hold the compositor lock.
				 *
				 * It destroys the target images, the swapchain and the DP's
				 * target-keyed caches, and the #868 repaint thread uses all
				 * three from its own thread under exactly this lock. Without
				 * it, a fullscreen transition tore the target down underneath
				 * a live repaint — the VK fullscreen crash. vkDeviceWaitIdle
				 * below drains the GPU and does nothing for that: the race is
				 * on the CPU, and a drain is not a mutex.
				 *
				 * d3d11_compositor_begin_frame and d3d12_compositor_begin_frame
				 * have always taken theirs here; VK was the outlier. Taken only
				 * on an actual size change, so the per-frame GetClientRect poll
				 * stays lock-free.
				 */
				os_mutex_lock(&c->mutex);

				// Before anything is torn down, so a repaint already queued
				// on the lock finds nothing to replay.
				vk_repaint_disarm_locked(c);

				U_LOG_I("Window resized: %ux%u -> %ux%u",
				        c->settings.preferred.width, c->settings.preferred.height,
				        new_width, new_height);

				// #1178: whichever surface owns the present — the Vulkan
				// swapchain, or the split's chain on the scanout adapter.
				// A refused resize (not a lost device) leaves the preferred
				// size unapplied so the next frame retries it; marking it
				// applied anyway left the chain bufferless with no retry.
				const bool followed = vk_output_follow_window_locked(c, new_width, new_height);
				if (followed) {
					c->settings.preferred.width = new_width;
					c->settings.preferred.height = new_height;
				}

				// #602: the atlas is owned by layer_commit for extension apps
				// (it allocates the stable mode atlas and derives the scaled
				// content view every frame). Only legacy apps — which skip the
				// layer_commit view resize — need the window-derived atlas
				// resize here. Driving it for extension apps fed a raw window
				// height the high-water then ratcheted on (→ device loss).
				if (followed && c->legacy_app_tile_scaling) {
					uint32_t new_vw = new_width / 2;
					uint32_t new_vh = new_height;
					uint32_t tc, tr;
					comp_vk_native_renderer_get_tile_layout(c->renderer, &tc, &tr);
					comp_vk_native_renderer_resize(c->renderer, new_vw, new_vh,
					                                tc * new_vw, tr * new_vh);
				}

				os_mutex_unlock(&c->mutex);
			}
		}
	}
#endif

#ifdef XRT_OS_MACOS
	if (c->macos_window != NULL && !weave_blocked) {
		uint32_t new_width = 0, new_height = 0;
		comp_vk_native_window_macos_get_dimensions(c->macos_window, &new_width, &new_height);

		if (new_width > 0 && new_height > 0 &&
		    (new_width != c->settings.preferred.width ||
		     new_height != c->settings.preferred.height)) {

			// #868: same lock as the Windows branch — see the rationale there.
			os_mutex_lock(&c->mutex);
			vk_repaint_disarm_locked(c);

			U_LOG_I("Window resized: %ux%u -> %ux%u",
			        c->settings.preferred.width, c->settings.preferred.height,
			        new_width, new_height);

			// MoltenVK derives the surface currentExtent from the
			// CAMetalLayer drawableSize — sync it to the live view
			// bounds before recreating the swapchain (#524).
			comp_vk_native_window_macos_sync_drawable_size(c->macos_window);

			// #1178: one window-follow for every platform (there is no split
			// off Windows, so this resolves to the Vulkan target here).
			vk_output_follow_window_locked(c, new_width, new_height);
			c->settings.preferred.width = new_width;
			c->settings.preferred.height = new_height;

			// #602: extension apps' atlas is owned by layer_commit; only legacy
			// apps need the window-derived resize here (see Windows branch).
			if (c->legacy_app_tile_scaling) {
				uint32_t new_vw = new_width / 2;
				uint32_t new_vh = new_height;
				uint32_t tc, tr;
				comp_vk_native_renderer_get_tile_layout(c->renderer, &tc, &tr);
				comp_vk_native_renderer_resize(c->renderer, new_vw, new_vh,
				                                tc * new_vw, tr * new_vh);
			}

			os_mutex_unlock(&c->mutex);
		}
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	if (!weave_blocked) {
		uint32_t new_width = 0, new_height = 0;
		if (c->xcb_window != NULL) {
			comp_vk_native_window_xcb_get_dimensions(c->xcb_window, &new_width, &new_height);
		} else if (!c->owns_window && c->xcb_handle.connection != NULL) {
			// App-provided window (XR_DXR_xlib_window_binding): poll the live
			// geometry — no helper tracking ConfigureNotify for this window.
			comp_vk_native_window_xcb_query_geometry(&c->xcb_handle, &new_width, &new_height);
		}
#ifdef XRT_HAVE_WAYLAND
		else if (c->use_wayland) {
			// Wayland: nothing to poll. The app republishes its acked
			// xdg_toplevel.configure size through
			// xrSetWaylandSurfaceGeometryDXR; read the latest under the same
			// lock the setter writes it with, then fall into the shared
			// compare-and-follow below.
			os_mutex_lock(&c->mutex);
			new_width = c->wl_declared_width;
			new_height = c->wl_declared_height;
			os_mutex_unlock(&c->mutex);
		}
#endif

		if (new_width > 0 && new_height > 0 &&
		    (new_width != c->settings.preferred.width ||
		     new_height != c->settings.preferred.height)) {

			// #868: same lock as the Windows branch — see the rationale there.
			os_mutex_lock(&c->mutex);
			vk_repaint_disarm_locked(c);

			U_LOG_I("Window resized: %ux%u -> %ux%u",
			        c->settings.preferred.width, c->settings.preferred.height,
			        new_width, new_height);

			// #1178: one window-follow for every platform (see the Windows branch).
			vk_output_follow_window_locked(c, new_width, new_height);
			c->settings.preferred.width = new_width;
			c->settings.preferred.height = new_height;

			// #602: extension apps' atlas is owned by layer_commit; only legacy
			// apps need the window-derived resize here (see Windows branch).
			if (c->legacy_app_tile_scaling) {
				uint32_t new_vw = new_width / 2;
				uint32_t new_vh = new_height;
				uint32_t tc, tr;
				comp_vk_native_renderer_get_tile_layout(c->renderer, &tc, &tr);
				comp_vk_native_renderer_resize(c->renderer, new_vw, new_vh,
				                                tc * new_vw, tr * new_vh);
			}

			os_mutex_unlock(&c->mutex);
		}
	}
#endif

	/*
	 * #1394: the app's SUBMIT window opens HERE, at xrBeginFrame — not at
	 * layer_begin.
	 *
	 * An OpenXR app records and submits its own rendering between
	 * xrBeginFrame and xrEndFrame. layer_begin runs INSIDE xrEndFrame, i.e.
	 * after all of that, so the flag it sets covered only the tail of the
	 * frame and left the app's actual vkQueueSubmit calls completely
	 * unguarded against a concurrent repaint weave.
	 *
	 * That gap is the #1394 wedge. On Adreno the "dedicated" runtime-owned
	 * VkQueue (a second queue in the app's own family) is NOT an independent
	 * submission context: every submit in the process lands on one GSL
	 * context, and two threads submitting at once lose the timestamp race —
	 * `gsl_context_base_next_timestamp: next client ts N must be greater than
	 * current ts N`, and one vkQueueSubmit returns
	 * VK_ERROR_INITIALIZATION_FAILED. VK_LAYER_DXR_queue_lock, the mechanism
	 * that would serialize this, is not present in the loader on Android
	 * (logged at every xrCreateVulkanInstanceKHR), so nothing else does.
	 *
	 * When the losing submit is ours it is benign — we fail the frame and the
	 * app retries. When it is the vendor weaver's own internal submit, CNSDK
	 * asserts (RendererVulkan.cpp Apply2DEffect), returns without submitting,
	 * and the NEXT weave parks forever in vkWaitForFences (LeiaInc/CNSDK#733).
	 * Measured on an NP02J in the OEM mini-window: 3 wedges in 11 toggles,
	 * every one immediately preceded by that GSL line on the weave thread,
	 * and 6 in 8 with the repaint forced every refresh.
	 *
	 * With the window opened here a repaint can only fire between xrEndFrame
	 * and the next xrBeginFrame — the app's wait/simulate phase, where it
	 * submits nothing. Cleared in layer_commit and in discard_frame.
	 *
	 * Only consulted when the guard is on (default OFF): it costs more than
	 * half the weave rate and does not close every window the app can submit
	 * in. See dxr_weave_app_submit_guard for the measured trade.
	 */
	c->repaint.app_submit_window = true;
	// Only the guard reads the timestamp (for its staleness escape), so do not
	// pay a clock read per frame when it is off — which is the default.
	c->repaint.app_frame_begin_ns = dxr_weave_app_submit_guard() ? os_monotonic_get_ns() : 0;

#ifdef VK_MIDFRAME_FILL
	c->layer_stage.layer_count = 0;
#else
	c->layer_accum.layer_count = 0;
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	// #1394: a discarded frame submits nothing more — close the window the
	// matching begin_frame opened, or the repaint loop stays gated on it.
	c->repaint.app_submit_window = false;
#ifdef VK_MIDFRAME_FILL
	c->layer_stage.layer_count = 0;
#else
	c->layer_accum.layer_count = 0;
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	// #868: the app's layer-accumulation window opens here and closes in
	// layer_commit. The compositor lock does NOT span it (layer_begin returns
	// without holding anything), so a repaint could otherwise win the lock
	// partway through the app filling layer_accum and replay a half-written
	// frame.
	//
	// #1394: the app's own vkQueueSubmit calls are NOT in this window — they
	// happen before xrEndFrame is ever entered. repaint.app_submit_window,
	// opened at begin_frame, is the one that covers them.
	c->repaint.app_frame_in_progress = true;

#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_begin(&c->layer_stage, data);
#else
	comp_layer_accum_begin(&c->layer_accum, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_projection(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_projection(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_projection(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_projection_depth(struct xrt_compositor *xc,
                                      struct xrt_device *xdev,
                                      struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                      struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                      const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_projection_depth(&c->layer_stage, xsc, d_xsc, data);
#else
	comp_layer_accum_projection_depth(&c->layer_accum, xsc, d_xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_quad(struct xrt_compositor *xc,
                          struct xrt_device *xdev,
                          struct xrt_swapchain *xsc,
                          const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_quad(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_quad(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_cube(struct xrt_compositor *xc,
                          struct xrt_device *xdev,
                          struct xrt_swapchain *xsc,
                          const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_cube(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_cube(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_cylinder(struct xrt_compositor *xc,
                              struct xrt_device *xdev,
                              struct xrt_swapchain *xsc,
                              const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_cylinder(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_cylinder(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_equirect1(struct xrt_compositor *xc,
                               struct xrt_device *xdev,
                               struct xrt_swapchain *xsc,
                               const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_equirect1(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_equirect1(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_equirect2(struct xrt_compositor *xc,
                               struct xrt_device *xdev,
                               struct xrt_swapchain *xsc,
                               const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_equirect2(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_equirect2(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_passthrough(struct xrt_compositor *xc,
                                 struct xrt_device *xdev,
                                 const struct xrt_layer_data *data)
{
	return XRT_SUCCESS;
}

static xrt_result_t
vk_compositor_layer_window_space(struct xrt_compositor *xc,
                                  struct xrt_device *xdev,
                                  struct xrt_swapchain *xsc,
                                  const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_window_space(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_window_space(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

/*!
 * Local-2D layer (XR_DXR_local_3d_zone v3, #439 Phase 3) — accumulate only;
 * the VK consumer is Windows leg 2 of
 * docs/roadmap/unified-2d-3d-phase3-impl.md §7 (un-parks the crossapi
 * §4 decision).
 */
static xrt_result_t
vk_compositor_layer_local_2d(struct xrt_compositor *xc,
                             struct xrt_device *xdev,
                             struct xrt_swapchain *xsc,
                             const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_local_2d(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_local_2d(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

/*!
 * 3D display zone layer (XR_DXR_display_zones, ADR-027) — multi-swapchain
 * accumulate like projection; consumed by the zones-frame branch of
 * layer_commit (scaled blit into the window-spanning atlas at the zone rect).
 */
static xrt_result_t
vk_compositor_layer_zone_3d(struct xrt_compositor *xc,
                            struct xrt_device *xdev,
                            struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                            const struct xrt_layer_data *data)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	comp_layer_accum_zone_3d(&c->layer_stage, xsc, data);
#else
	comp_layer_accum_zone_3d(&c->layer_accum, xsc, data);
#endif
	return XRT_SUCCESS;
}

/*!
 * Composite window-space (HUD) layers per-tile INTO the atlas image,
 * pre-weave, with proper alpha blending. Mirrors the per-tile rendering
 * model used by d3d11 / d3d12 / metal / gl, so atlas-capture parity
 * shows HUD on every tile and the DP weaver gives the layer per-eye
 * disparity (parallax) just like a projection layer.
 *
 * Atlas must be in SHADER_READ_ONLY_OPTIMAL on entry (the renderer
 * leaves it there after the projection-blit pass); on exit it is
 * returned to SHADER_READ_ONLY_OPTIMAL for the DP. No-op when no
 * window-space layers are present.
 *
 * @param c             The compositor.
 * @param cmd           Active command buffer to record into.
 * @param atlas_image   Atlas VkImage.
 * @param atlas_view    Atlas VkImageView (framebuffer attachment).
 * @param atlas_w       Allocated atlas width in pixels.
 * @param atlas_h       Allocated atlas height in pixels.
 * @param view_w        Per-tile view width.
 * @param view_h        Per-tile view height.
 * @param tile_columns  Atlas tile columns.
 * @param tile_rows     Atlas tile rows.
 */

//! #2356 TRACE: probe points of the window-space composite's recording.
enum vk_ws_prof
{
	VK_WS_PROF_START = 0, //!< before vkResetCommandBuffer
	VK_WS_PROF_BEGUN,     //!< after reset + begin + the leading barrier
	VK_WS_PROF_DEAD,      //!< after forgetting destroyed images
	VK_WS_PROF_SETUP,     //!< after the path's target / framebuffer setup
	VK_WS_PROF_CIN,       //!< after the linear path's copy-in
	VK_WS_PROF_STAMP,     //!< after the stamp render passes
	VK_WS_PROF_COUT,      //!< after the linear path's copy-out (or the encoded path's barrier)
	VK_WS_PROF_END,       //!< after the trailing barrier + vkEndCommandBuffer
};

//! #2356 TRACE: drop a probe timestamp (only while the serve records the stamp).
static inline void
vk_ws_prof(struct comp_vk_native_compositor *c, enum vk_ws_prof at)
{
	if (c->ws_stamp.prof_on) {
		c->ws_stamp.prof[at] = os_monotonic_get_ns();
	}
}

/*!
 * Drop window_space_blend's cache entries for swapchain images destroyed since
 * the last call (#1782). See comp_vk_native_compositor::ws_dead.
 */
static void
vk_compositor_forget_dead_window_space_images(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;

	os_mutex_lock(&c->ws_dead.mutex);
	if (c->ws_dead.overflow) {
		while (c->window_space_blend.image_count > 0) {
			vk_hud_blend_forget_image(&c->window_space_blend, vk,
			                          c->window_space_blend.cached_images[0].image);
		}
		while (c->window_space_blend_linear.image_count > 0) {
			vk_hud_blend_forget_image(&c->window_space_blend_linear, vk,
			                          c->window_space_blend_linear.cached_images[0].image);
		}
	} else {
		for (uint32_t i = 0; i < c->ws_dead.count; i++) {
			vk_hud_blend_forget_image(&c->window_space_blend, vk, c->ws_dead.images[i]);
			vk_hud_blend_forget_image(&c->window_space_blend_linear, vk, c->ws_dead.images[i]);
		}
	}
	c->ws_dead.count = 0;
	c->ws_dead.overflow = false;
	os_mutex_unlock(&c->ws_dead.mutex);
}

/*!
 * The atlas-pixel rect window-space layer @p ws is stamped at in view @p eye
 * of a @p tile_columns x @p tile_rows grid of @p view_w x @p view_h tiles —
 * the ONE placement rule, shared by the stamp and by the #2356 bounds of the
 * linear path's copies (so the two can never disagree).
 */
static void
vk_ws_eye_rect(const struct xrt_layer_window_space_data *ws,
               uint32_t eye,
               uint32_t tile_columns,
               uint32_t tile_rows,
               uint32_t view_w,
               uint32_t view_h,
               int32_t *out_x,
               int32_t *out_y,
               int32_t *out_w,
               int32_t *out_h)
{
	const uint32_t effective_views = tile_columns * tile_rows;
	const uint32_t tile_x = eye % tile_columns;
	const uint32_t tile_y = eye / tile_columns;

	const float tile_origin_x = (float)(tile_x * view_w);
	const float tile_origin_y = (float)(tile_y * view_h);
	const float tile_w = (float)view_w;
	const float tile_h = (float)view_h;

	// Per-view horizontal disparity, graded across the view sweep
	// (view index = baseline order, same as the projection views):
	// first view = -half, last = +half. Degenerates to the classic
	// -/+ pair for 2-view modes and to 0 for a single view.
	const float half_disp = ws->disparity / 2.0f;
	float eye_shift = 0.0f;
	if (effective_views > 1) {
		float t = (float)eye / (float)(effective_views - 1);
		eye_shift = -half_disp + ws->disparity * t;
	}

	*out_x = (int32_t)(tile_origin_x + (ws->x + eye_shift) * tile_w);
	*out_y = (int32_t)(tile_origin_y + ws->y * tile_h);
	*out_w = (int32_t)(ws->width * tile_w);
	*out_h = (int32_t)(ws->height * tile_h);
}

/*!
 * #2356: the atlas region every window-space stamp of this frame touches (the
 * union of the per-view rects, clamped to the atlas). False when nothing would
 * be drawn. The linear path copies only this region to and from its compose
 * target: two whole-atlas copies were most of the composite's GPU cost (a
 * 600x1024 panel on a ~3 K atlas), and the bytes outside it are never touched.
 */
static bool
vk_ws_stamp_bounds(const struct comp_vk_native_compositor *c,
                   uint32_t atlas_w,
                   uint32_t atlas_h,
                   uint32_t view_w,
                   uint32_t view_h,
                   uint32_t tile_columns,
                   uint32_t tile_rows,
                   VkOffset3D *out_off,
                   VkExtent3D *out_ext)
{
	int64_t x0 = INT64_MAX, y0 = INT64_MAX, x1 = INT64_MIN, y1 = INT64_MIN;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_WINDOW_SPACE || layer->sc_array[0] == NULL) {
			continue;
		}
		const uint32_t views = tile_columns * tile_rows;
		for (uint32_t eye = 0; eye < views; eye++) {
			int32_t dx, dy, dw, dh;
			vk_ws_eye_rect(&layer->data.window_space, eye, tile_columns, tile_rows, view_w, view_h, &dx,
			               &dy, &dw, &dh);
			if (dw <= 0 || dh <= 0) {
				continue;
			}
			x0 = dx < x0 ? dx : x0;
			y0 = dy < y0 ? dy : y0;
			x1 = (int64_t)dx + dw > x1 ? (int64_t)dx + dw : x1;
			y1 = (int64_t)dy + dh > y1 ? (int64_t)dy + dh : y1;
		}
	}
	// One pixel of margin each side: the stamp's rasterisation never reaches
	// past its rect, but the margin costs nothing and absorbs any rounding.
	x0 = x0 - 1 < 0 ? 0 : x0 - 1;
	y0 = y0 - 1 < 0 ? 0 : y0 - 1;
	x1 = x1 + 1 > (int64_t)atlas_w ? (int64_t)atlas_w : x1 + 1;
	y1 = y1 + 1 > (int64_t)atlas_h ? (int64_t)atlas_h : y1 + 1;
	if (x1 <= x0 || y1 <= y0) {
		return false;
	}
	*out_off = (VkOffset3D){(int32_t)x0, (int32_t)y0, 0};
	*out_ext = (VkExtent3D){(uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1};
	return true;
}

/*!
 * Stamp every window-space layer, per tile, into @p fb (#1795: shared by the
 * linear and the encoded-space paths). The target must be in
 * COLOR_ATTACHMENT_OPTIMAL; it is left there. Each source is transitioned to
 * SHADER_READ_ONLY_OPTIMAL for its draws and handed back to the app.
 *
 * @p honest selects the source view: true → the swapchain's declared format,
 * for a target that blends in linear and encodes on write; false → the legacy
 * non-decoding view, for the encoded atlas.
 */
static void
vk_compositor_stamp_window_space_layers(struct comp_vk_native_compositor *c,
                                        VkCommandBuffer cmd,
                                        struct vk_hud_blend *blend,
                                        VkFramebuffer fb,
                                        bool honest,
                                        uint32_t atlas_w,
                                        uint32_t atlas_h,
                                        uint32_t view_w,
                                        uint32_t view_h,
                                        uint32_t tile_columns,
                                        uint32_t tile_rows)
{
	struct vk_bundle *vk = &c->vk;

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_WINDOW_SPACE) {
			continue;
		}
		struct xrt_swapchain *xsc = layer->sc_array[0];
		if (xsc == NULL) {
			continue;
		}

		const struct xrt_layer_window_space_data *ws = &layer->data.window_space;
		uint32_t sc_index = ws->sub.image_index;

		// #1786: same rule as D3D11/D3D12's window-space pass —
		// SOURCE_ALPHA_BIT clear means premultiplied bytes, set means
		// straight. Deliberately not comp_layer_blend_mode() (#1599): see
		// the comment in comp_d3d11_renderer.cpp's window-space draw.
		bool ws_premultiplied = (layer->data.flags & XRT_LAYER_COMPOSITION_BLEND_TEXTURE_SOURCE_ALPHA_BIT) == 0;

		VkImage src_image = (VkImage)(uintptr_t)
		    comp_vk_native_swapchain_get_image(xsc, sc_index);
		if (src_image == VK_NULL_HANDLE) {
			continue;
		}
		// #1795: honest → sample the app's bytes as their declared format
		// (decode an _SRGB source, read UNORM as linear, keep BGRA's channel
		// order); encoded-space → the legacy R8G8B8A8_UNORM view.
		const VkFormat src_fmt = honest ? (VkFormat)comp_vk_native_swapchain_get_declared_format(xsc)
		                                : VK_FORMAT_UNDEFINED;

		// Source: COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL.
		VkImageMemoryBarrier src_to_sample = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .image = src_image,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
		                         ws->sub.array_index, 1},
		};
		vk->vkCmdPipelineBarrier(cmd,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		    0, 0, NULL, 0, NULL, 1, &src_to_sample);

		// Per-view pass with disparity shift in tile-fraction → atlas px.
		// Mirrors the metal/GL compositors (#413). The caller passes the
		// frame's EFFECTIVE content grid (#542): mono content arrives as a
		// 1×1 grid whose tile spans the full content region, so the old
		// hardware-keyed full-region special case is just the grid math.
		uint32_t effective_views = tile_columns * tile_rows;
		for (uint32_t eye = 0; eye < effective_views; eye++) {
			int32_t dx, dy, dw_i, dh_i;
			vk_ws_eye_rect(ws, eye, tile_columns, tile_rows, view_w, view_h, &dx, &dy, &dw_i, &dh_i);
			if (dw_i <= 0 || dh_i <= 0) {
				continue;
			}

			// One-shot per-geometry diagnostic (#413): logs the resolved
			// per-view placement whenever the mode/layout/dims change, so a
			// missing-HUD report can be pinned to placement vs crop without
			// a custom build. Not per-frame (see debug-logging conventions).
			{
				static uint32_t logged_key = 0;
				uint32_t key = (tile_columns << 28) ^ (tile_rows << 24) ^
				               (effective_views << 20) ^ (view_w << 8) ^ view_h ^
				               ((uint32_t)c->hardware_display_3d << 31);
				if (key != logged_key && eye == 0) {
					logged_key = key;
					U_LOG_W("[VK native] window-space placement: 3d=%d tiles=%ux%u "
					        "views=%u view=%ux%u atlas=%ux%u first stamp dst=(%d,%d "
					        "%dx%d) ws=(%.3f,%.3f %.3fx%.3f disp=%.3f)",
					        (int)c->hardware_display_3d, tile_columns, tile_rows,
					        effective_views, view_w, view_h, atlas_w, atlas_h,
					        dx, dy, dw_i, dh_i,
					        ws->x, ws->y, ws->width, ws->height, ws->disparity);
				}
			}

			vk_hud_blend_draw_no_layout_fmt(blend, vk, cmd, fb, atlas_w, atlas_h, src_image, src_fmt, dx, dy,
			                                (uint32_t)dw_i, (uint32_t)dh_i, ws_premultiplied);
		}

		// Source back to COLOR_ATTACHMENT_OPTIMAL so the app can rerender.
		VkImageMemoryBarrier src_back = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .image = src_image,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
		                         ws->sub.array_index, 1},
		};
		vk->vkCmdPipelineBarrier(cmd,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		    0, 0, NULL, 0, NULL, 1, &src_back);
	}
}

//! Record one layout transition for a single-mip, single-layer colour image.
static void
ws_linear_barrier(struct vk_bundle *vk,
                  VkCommandBuffer cmd,
                  VkImage image,
                  VkImageLayout from,
                  VkImageLayout to,
                  VkAccessFlags src_access,
                  VkAccessFlags dst_access,
                  VkPipelineStageFlags src_stage,
                  VkPipelineStageFlags dst_stage)
{
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = src_access,
	    .dstAccessMask = dst_access,
	    .oldLayout = from,
	    .newLayout = to,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

/*!
 * #1795 - composite the window-space layers in LINEAR light.
 *
 * The atlas is plain B8G8R8A8_UNORM holding encoded bytes, and it cannot be
 * given an `_SRGB` view (the deposit atlas is an imported D3D texture). So,
 * the same shape as the D3D11 window-space pass drawing into its compose RTV
 * and then publishing to the atlas:
 *
 *  1. raw-copy the published atlas into the private compose target;
 *  2. blend each layer onto it through the target's `_SRGB` view, sampling
 *     the layer as its DECLARED format (an `_SRGB` source decodes, a UNORM
 *     source is read as the linear values it holds, BGRA keeps its channel
 *     order), so the blend happens in linear light and the view encodes
 *     once on write;
 *  3. raw-copy the result back into the atlas.
 *
 * Both copies are vkCmdCopyImage between two B8G8R8A8_UNORM images: bytes,
 * never a conversion. The cost, two atlas copies, is paid only on frames
 * that carry window-space layers.
 *
 * Returns false, recording nothing, when the path is unavailable; the caller
 * then takes the encoded-space path, which is what every frame did before.
 */
static bool
vk_compositor_render_window_space_linear(struct comp_vk_native_compositor *c,
                                         VkCommandBuffer cmd,
                                         VkImage atlas_image,
                                         uint32_t atlas_w,
                                         uint32_t atlas_h,
                                         uint32_t view_w,
                                         uint32_t view_h,
                                         uint32_t tile_columns,
                                         uint32_t tile_rows)
{
	struct vk_bundle *vk = &c->vk;

	if (c->ws_linear_failed) {
		return false;
	}
	if ((VkFormat)comp_vk_native_renderer_get_format(c->renderer) != VK_FORMAT_B8G8R8A8_UNORM) {
		return false; // a raw copy to/from the compose target would swap channels
	}
	uint64_t img_u = 0;
	uint64_t view_u = 0;
	uint32_t cw = 0;
	uint32_t ch = 0;
	if (!comp_vk_native_renderer_get_linear_compose_target(c->renderer, &img_u, &view_u, &cw, &ch)) {
		return false;
	}
	if (cw != atlas_w || ch != atlas_h) {
		return false; // a resize in flight: this frame keeps the old path
	}
	VkImage comp_image = (VkImage)(uintptr_t)img_u;
	VkImageView comp_view = (VkImageView)(uintptr_t)view_u;

	if (!c->window_space_blend_linear.initialized) {
		// Alpha written too, as on the encoded path (#1780).
		if (!vk_hud_blend_init_ex(&c->window_space_blend_linear, vk, VK_FORMAT_B8G8R8A8_SRGB, true)) {
			U_LOG_E("[VK native] linear window-space blend init failed; staying on the encoded path");
			c->ws_linear_failed = true;
			return false;
		}
	}
	if (c->ws_linear_fb == VK_NULL_HANDLE || c->ws_linear_fb_view != comp_view || c->ws_linear_fb_w != cw ||
	    c->ws_linear_fb_h != ch) {
		// Safe to destroy: the previous frame's submit is waited on before
		// this recording begins (same rule as the atlas_ws_fb ring).
		if (c->ws_linear_fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, c->ws_linear_fb, NULL);
			c->ws_linear_fb = VK_NULL_HANDLE;
		}
		VkFramebufferCreateInfo fb_ci = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = c->window_space_blend_linear.render_pass,
		    .attachmentCount = 1,
		    .pAttachments = &comp_view,
		    .width = cw,
		    .height = ch,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &c->ws_linear_fb) != VK_SUCCESS) {
			U_LOG_E("[VK native] linear window-space framebuffer failed (%ux%u); staying on the encoded path",
			        cw, ch);
			c->ws_linear_fb = VK_NULL_HANDLE;
			c->ws_linear_failed = true;
			return false;
		}
		c->ws_linear_fb_view = comp_view;
		c->ws_linear_fb_w = cw;
		c->ws_linear_fb_h = ch;
	}

	// #2356: only the region the stamps touch makes the round trip. The blend
	// render pass loads its target and draws only inside the stamp rects, so
	// the compose target outside the region (undefined after the UNDEFINED
	// transition below) is never read back into the atlas.
	VkOffset3D region_off = {0, 0, 0};
	VkExtent3D region_ext = {cw, ch, 1};
	if (!vk_ws_stamp_bounds(c, atlas_w, atlas_h, view_w, view_h, tile_columns, tile_rows, &region_off,
	                        &region_ext)) {
		return true; // nothing would be drawn: the atlas is already right
	}
	vk_ws_prof(c, VK_WS_PROF_SETUP);
	const VkImageCopy whole = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffset = region_off,
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffset = region_off,
	    .extent = region_ext,
	};

	// 1. atlas -> compose target (bytes).
	ws_linear_barrier(vk, cmd, atlas_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
	                  VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	                  VK_PIPELINE_STAGE_TRANSFER_BIT);
	ws_linear_barrier(vk, cmd, comp_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                  VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	                  VK_PIPELINE_STAGE_TRANSFER_BIT);
	vk->vkCmdCopyImage(cmd, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, comp_image,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
	vk_ws_prof(c, VK_WS_PROF_CIN);

	// 2. blend in linear light.
	ws_linear_barrier(vk, cmd, comp_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
	                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	vk_compositor_stamp_window_space_layers(c, cmd, &c->window_space_blend_linear, c->ws_linear_fb,
	                                        /*honest=*/true, atlas_w, atlas_h, view_w, view_h, tile_columns,
	                                        tile_rows);
	vk_ws_prof(c, VK_WS_PROF_STAMP);

	// 3. compose target -> atlas (bytes), atlas back to the DP's layout.
	ws_linear_barrier(vk, cmd, comp_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                  VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                  VK_PIPELINE_STAGE_TRANSFER_BIT);
	ws_linear_barrier(vk, cmd, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
	                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                  VK_PIPELINE_STAGE_TRANSFER_BIT);
	vk->vkCmdCopyImage(cmd, comp_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, atlas_image,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
	ws_linear_barrier(vk, cmd, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
	                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	vk_ws_prof(c, VK_WS_PROF_COUT);

	if (!c->ws_linear_logged) {
		c->ws_linear_logged = true;
		U_LOG_W("[VK native] window-space layers composite in linear light, sampled as their declared "
		        "format (#1795)");
	}
	return true;
}

static void
vk_compositor_render_window_space_into_atlas(struct comp_vk_native_compositor *c,
                                               VkCommandBuffer cmd,
                                               VkImage atlas_image,
                                               VkImageView atlas_view,
                                               uint32_t atlas_w,
                                               uint32_t atlas_h,
                                               uint32_t view_w,
                                               uint32_t view_h,
                                               uint32_t tile_columns,
                                               uint32_t tile_rows)
{
	struct vk_bundle *vk = &c->vk;

	// #1782: before any lookup can hit a reused handle. Safe to free here for
	// the same reason the framebuffer eviction below is: the previous frame's
	// submit is waited on before this recording begins.
	vk_compositor_forget_dead_window_space_images(c);
	vk_ws_prof(c, VK_WS_PROF_DEAD);

	bool has_ws = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_WINDOW_SPACE) {
			has_ws = true;
			break;
		}
	}
	if (!has_ws || tile_columns == 0 || tile_rows == 0 || view_w == 0 || view_h == 0) {
		return;
	}

	if (vk_compositor_render_window_space_linear(c, cmd, atlas_image, atlas_w, atlas_h, view_w, view_h,
	                                             tile_columns, tile_rows)) {
		return;
	}

	if (!c->window_space_blend.initialized && !c->window_space_blend_attempted) {
		c->window_space_blend_attempted = true;
		VkFormat atlas_fmt = (VkFormat)comp_vk_native_renderer_get_format(c->renderer);
		// #1780: write alpha. The atlas alpha is the window's transparency in
		// a transparent session, so an RGB-only stamp leaves the HUD invisible
		// wherever no 3D content sits under it. Same blend as D3D11 (#225);
		// an opaque atlas (alpha 1) is unchanged by it. Not keyed on the
		// session's transparency: that can switch on mid-session (lazy
		// transparency) and this pipeline is built once.
		if (!vk_hud_blend_init_ex(&c->window_space_blend, vk, atlas_fmt, true)) {
			U_LOG_E("[VK native] window-space alpha-blend init failed; "
			        "layers will be skipped");
		}
	}
	if (!c->window_space_blend.initialized) {
		return;
	}

	c->atlas_ws_fb = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < COMP_VK_DEPOSIT_RING; i++) {
		if (c->atlas_ws_fb_ring[i] != VK_NULL_HANDLE && c->atlas_ws_fb_ring_view[i] == atlas_view) {
			if (c->atlas_ws_fb_ring_w[i] == atlas_w && c->atlas_ws_fb_ring_h[i] == atlas_h) {
				c->atlas_ws_fb = c->atlas_ws_fb_ring[i];
				break;
			}
			// Same view handle, different atlas: a recycled handle over a new image.
			vk->vkDestroyFramebuffer(vk->device, c->atlas_ws_fb_ring[i], NULL);
			c->atlas_ws_fb_ring[i] = VK_NULL_HANDLE;
			c->atlas_ws_fb_ring_view[i] = VK_NULL_HANDLE;
			U_LOG_W("[VK native] window-space atlas fb evicted: view reused at %ux%u (was %ux%u)",
			        atlas_w, atlas_h, c->atlas_ws_fb_ring_w[i], c->atlas_ws_fb_ring_h[i]);
			break;
		}
	}
	if (c->atlas_ws_fb == VK_NULL_HANDLE) {
		uint32_t slot = 0;
		bool found_free = false;
		for (uint32_t i = 0; i < COMP_VK_DEPOSIT_RING; i++) {
			if (c->atlas_ws_fb_ring[i] == VK_NULL_HANDLE) {
				slot = i;
				found_free = true;
				break;
			}
		}
		if (!found_free) {
			// Atlas resize: the old views are gone, so evict. Safe here
			// only because the previous frame's submit is already waited
			// on before this recording begins.
			vk->vkDestroyFramebuffer(vk->device, c->atlas_ws_fb_ring[0], NULL);
			c->atlas_ws_fb_ring[0] = VK_NULL_HANDLE;
			c->atlas_ws_fb_ring_view[0] = VK_NULL_HANDLE;
			slot = 0;
		}
		VkFramebufferCreateInfo fb_ci = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = c->window_space_blend.render_pass,
		    .attachmentCount = 1,
		    .pAttachments = &atlas_view,
		    .width = atlas_w,
		    .height = atlas_h,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &c->atlas_ws_fb_ring[slot]) != VK_SUCCESS) {
			U_LOG_E("[VK native] atlas framebuffer creation failed (%ux%u); "
			        "window-space layers will be skipped",
			        atlas_w, atlas_h);
			c->atlas_ws_fb_ring[slot] = VK_NULL_HANDLE;
			c->atlas_ws_fb = VK_NULL_HANDLE;
			return;
		}
		c->atlas_ws_fb_ring_view[slot] = atlas_view;
		c->atlas_ws_fb_ring_w[slot] = atlas_w;
		c->atlas_ws_fb_ring_h[slot] = atlas_h;
		c->atlas_ws_fb = c->atlas_ws_fb_ring[slot];
	}

	vk_ws_prof(c, VK_WS_PROF_SETUP);
	// Atlas: SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL.
	VkImageMemoryBarrier atlas_to_color = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .image = atlas_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    0, 0, NULL, 0, NULL, 1, &atlas_to_color);

	vk_compositor_stamp_window_space_layers(c, cmd, &c->window_space_blend, c->atlas_ws_fb, /*honest=*/false,
	                                        atlas_w, atlas_h, view_w, view_h, tile_columns, tile_rows);
	vk_ws_prof(c, VK_WS_PROF_STAMP);

	// Atlas: COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL for DP.
	VkImageMemoryBarrier atlas_back = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = atlas_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    0, 0, NULL, 0, NULL, 1, &atlas_back);
}

/*
 *
 * HUD overlay (shared u_hud system)
 *
 */

/*!
 * Render the diagnostic HUD overlay onto the target image.
 * Uses vkCmdBlitImage for an opaque blit (no alpha blending).
 * The u_hud pixel buffer has pre-composited semi-transparent background.
 */
/*!
 * @name "The display processor, whichever one this session has" (#918 VK-1)
 *
 * Under the output-device split the weaver is an `xrt_display_processor_d3d11`
 * on the scanout adapter — a different vtable TYPE from the Vulkan
 * `xrt_display_processor` this compositor holds everywhere else, so
 * `c->display_processor` is legitimately NULL. These four forward the
 * graphics-API-free queries that must keep working either way: without them a
 * split session silently loses its eye positions, its panel geometry and its
 * 2D/3D mode control, and the Kooima projection quietly falls back to
 * display-scoped.
 *
 * Everything VULKAN-shaped about a display processor — render passes,
 * self-submission, target-recreate notifications — has no D3D11 counterpart and
 * no caller while the split is up, so nothing is forwarded for it.
 * @{
 */
static bool
vk_dp_display_pixel_info(
    struct comp_vk_native_compositor *c, uint32_t *out_w, uint32_t *out_h, int32_t *out_left, int32_t *out_top)
{
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		return comp_hub_d3d11_get_display_pixel_info(c->split, out_w, out_h, out_left, out_top);
	}
#endif
#ifdef XRT_OS_WINDOWS
	// ADR-047 Amendment 2: the weave may swap the primary DP; never call into
	// one being retired.
	os_mutex_lock(&c->dp_swap_mutex);
	const bool ok = c->display_processor != NULL && xrt_display_processor_get_display_pixel_info(
	                                                    c->display_processor, out_w, out_h, out_left, out_top);
	os_mutex_unlock(&c->dp_swap_mutex);
	return ok;
#else
	if (c->display_processor == NULL) {
		return false;
	}
	return xrt_display_processor_get_display_pixel_info(c->display_processor, out_w, out_h, out_left, out_top);
#endif
}

static bool
vk_dp_display_dimensions(struct comp_vk_native_compositor *c, float *out_w_m, float *out_h_m)
{
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		return comp_hub_d3d11_get_display_dimensions(c->split, out_w_m, out_h_m);
	}
#endif
#ifdef XRT_OS_WINDOWS
	os_mutex_lock(&c->dp_swap_mutex); // ADR-047 Amendment 2 swap
	const bool ok = c->display_processor != NULL &&
	                xrt_display_processor_get_display_dimensions(c->display_processor, out_w_m, out_h_m);
	os_mutex_unlock(&c->dp_swap_mutex);
	return ok;
#else
	if (c->display_processor == NULL) {
		return false;
	}
	return xrt_display_processor_get_display_dimensions(c->display_processor, out_w_m, out_h_m);
#endif
}

static bool
vk_dp_predicted_eyes(struct comp_vk_native_compositor *c, struct xrt_eye_positions *out_eye_pos)
{
	bool ok;
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		ok = comp_hub_d3d11_get_predicted_eye_positions(c->split, out_eye_pos);
	} else {
		os_mutex_lock(&c->dp_swap_mutex); // ADR-047 Amendment 2 swap
		ok = c->display_processor != NULL &&
		     xrt_display_processor_get_predicted_eye_positions(c->display_processor, out_eye_pos);
		os_mutex_unlock(&c->dp_swap_mutex);
	}
#else
	if (c->display_processor == NULL) {
		return false;
	}
	ok = xrt_display_processor_get_predicted_eye_positions(c->display_processor, out_eye_pos);
#endif
	// N6 Part 1 (#2144): every "latest" answer feeds the ring, keyed by the
	// time it was ASKED (the vendor's horizon is unknown; the ring's own
	// extrapolation is relative to query time).
	if (ok && out_eye_pos->valid) {
		u_eye_history_push(&c->eye_hist, out_eye_pos, (int64_t)os_monotonic_get_ns());
	}
	return ok;
}

/*!
 * N6 Part 1 (#2144): the eyes for @p target_ns — the DP's own target-time
 * slot when it has one (if it fails, this compositor's ring — fed by every
 * per-frame query above — read at the target, clamped); a DP without the
 * slot gets its plain "latest" answer unchanged.
 */
static bool
vk_dp_eyes_at(struct comp_vk_native_compositor *c, int64_t target_ns, struct xrt_eye_positions *out_eye_pos)
{
	// N6 Part 1 (#2144): a DP WITHOUT the target-time slot keeps today's
	// behaviour exactly — its own get_predicted_eye_positions answer,
	// unchanged (it is already vendor-predicted; sampling it again at the
	// target would double the horizon). Only a DP that HAS the slot gets
	// display-time sampling; if that slot fails, the ring is read at the
	// target CLAMPED to its newest sample (never extrapolated).
	bool has = false;
	bool ok = false;
#ifdef XRT_OS_WINDOWS
	if (c->split == NULL) {
		os_mutex_lock(&c->dp_swap_mutex); // ADR-047 Amendment 2 swap
		struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)c->display_processor;
		has = xrt_display_processor_vk_has_eye_positions_at(vdp);
		ok = has && xrt_display_processor_vk_get_eye_positions_at(vdp, target_ns, out_eye_pos);
		os_mutex_unlock(&c->dp_swap_mutex);
	}
#else
	struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)c->display_processor;
	has = xrt_display_processor_vk_has_eye_positions_at(vdp);
	ok = has && xrt_display_processor_vk_get_eye_positions_at(vdp, target_ns, out_eye_pos);
#endif
	if (ok && out_eye_pos->valid) {
		return true;
	}
	if (has && u_eye_history_get_clamped(&c->eye_hist, target_ns, out_eye_pos) != U_EYE_HISTORY_RESULT_EMPTY) {
		return out_eye_pos->valid;
	}
	return vk_dp_predicted_eyes(c, out_eye_pos);
}

static bool
vk_dp_has_any(struct comp_vk_native_compositor *c)
{
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		return true;
	}
#endif
	return c->display_processor != NULL;
}
/*! @} */

/*!
 * Build this frame's HUD bitmap. Graphics-API-free by construction: `u_hud`
 * rasterises to a CPU pixel buffer, and everything above the `u_hud_update` call
 * is state the compositor already owns.
 *
 * Split out from @ref vk_compositor_render_hud for VK-1b-2. Under the split the
 * HUD is copied onto a back buffer that lives on the SCANOUT adapter, so the
 * Vulkan half below cannot run — but the bitmap is the same bitmap, and there is
 * nothing to transport. Both D3D legs already do exactly this
 * (`d3d11_render_hud_overlay(c, d3d11_out_device(c), …)`), so this keeps three
 * legs with one story rather than two stories and an exception.
 *
 * @param[out] out_dirty The bitmap changed and must be re-uploaded.
 * @return false when the HUD is off or unavailable.
 */
static bool
vk_hud_prepare(struct comp_vk_native_compositor *c, uint32_t target_width, uint32_t target_height, bool *out_dirty)
{
	*out_dirty = false;
	if (c->hud == NULL || !u_hud_is_visible()) {
		return false;
	}

	// Frame timing
	uint64_t now_ns = os_monotonic_get_ns();
	float dt = (c->last_frame_ns > 0) ? (float)(now_ns - c->last_frame_ns) / 1e9f : 0.016f;
	c->last_frame_ns = now_ns;

	float dt_ms = dt * 1000.0f;
	if (dt_ms > 0.0f) {
		c->smoothed_frame_time_ms = c->smoothed_frame_time_ms * 0.9f + dt_ms * 0.1f;
	}
	float fps = (c->smoothed_frame_time_ms > 0.0f) ? (1000.0f / c->smoothed_frame_time_ms) : 0.0f;

	// Display dimensions and nominal viewer position from sys_info (fallback from DP)
	float disp_w_mm = 0, disp_h_mm = 0;
	float nom_x = 0, nom_y = 0, nom_z = 600.0f;
	if (c->sys_info_set) {
		disp_w_mm = c->sys_info.display_width_m * 1000.0f;
		disp_h_mm = c->sys_info.display_height_m * 1000.0f;
		nom_y = c->sys_info.nominal_viewer_y_m * 1000.0f;
		nom_z = c->sys_info.nominal_viewer_z_m * 1000.0f;
	} else if (c->display_processor != NULL) {
		float dw_m = 0, dh_m = 0;
		if (vk_dp_display_dimensions(c, &dw_m, &dh_m)) {
			disp_w_mm = dw_m * 1000.0f;
			disp_h_mm = dh_m * 1000.0f;
		}
	}

	// Eye positions from display processor
	struct xrt_eye_positions eye_pos = {0};
	if (c->display_processor != NULL) {
		vk_dp_predicted_eyes(c, &eye_pos);
	}
	if (!eye_pos.valid) {
		eye_pos.count = 2;
		eye_pos.eyes[0] = (struct xrt_eye_position){-0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
		eye_pos.eyes[1] = (struct xrt_eye_position){ 0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
	}

	// Fill HUD data
	struct u_hud_data data = {0};
	data.device_name = (c->xdev != NULL) ? c->xdev->str : "Unknown";
	data.fps = fps;
	data.frame_time_ms = c->smoothed_frame_time_ms;
	data.mode_3d = c->hardware_display_3d;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count) {
			data.rendering_mode_name = c->xdev->rendering_modes[idx].mode_name;
		}
	}
	if (c->renderer != NULL) {
		uint32_t vw, vh;
		comp_vk_native_renderer_get_view_dimensions(c->renderer, &vw, &vh);
		data.render_width = vw;
		data.render_height = vh;
	}
	if (c->xdev != NULL && c->xdev->rendering_mode_count > 0) {
		u_tiling_compute_system_atlas(c->xdev->rendering_modes,
		                              u_device_rendering_modes_envelope_count(c->xdev), &data.swapchain_width,
		                              &data.swapchain_height);
	}
	data.window_width = target_width;
	data.window_height = target_height;
	data.display_width_mm = disp_w_mm;
	data.display_height_mm = disp_h_mm;
	data.nominal_x = nom_x;
	data.nominal_y = nom_y;
	data.nominal_z = nom_z;
	data.eye_count = eye_pos.count;
	for (uint32_t e = 0; e < eye_pos.count && e < 8; e++) {
		data.eyes[e].x = eye_pos.eyes[e].x * 1000.0f;
		data.eyes[e].y = eye_pos.eyes[e].y * 1000.0f;
		data.eyes[e].z = eye_pos.eyes[e].z * 1000.0f;
	}
	data.eye_tracking_active = eye_pos.is_tracking;

#ifdef XRT_BUILD_DRIVER_QWERTY
	if (c->xsysd != NULL) {
		struct xrt_pose qwerty_pose;
		if (qwerty_get_hmd_pose(c->xsysd->xdevs, c->xsysd->xdev_count, &qwerty_pose)) {
			data.vdisp_x = qwerty_pose.position.x;
			data.vdisp_y = qwerty_pose.position.y;
			data.vdisp_z = qwerty_pose.position.z;
			struct xrt_vec3 fwd_in = {0, 0, -1};
			struct xrt_vec3 fwd_out;
			math_quat_rotate_vec3(&qwerty_pose.orientation, &fwd_in, &fwd_out);
			data.forward_x = fwd_out.x;
			data.forward_y = fwd_out.y;
			data.forward_z = fwd_out.z;
		}

		struct qwerty_view_state ss;
		if (qwerty_get_view_state(c->xsysd->xdevs, c->xsysd->xdev_count, &ss)) {
			data.camera_mode = ss.camera_mode;
			data.ipd_factor = ss.ipd_factor;
			data.parallax_factor = ss.parallax_factor;
			data.inv_convergence_distance = ss.inv_convergence_distance;
			data.half_tan_vfov = ss.half_tan_vfov;
			data.m2v = ss.m2v;
			data.virtual_display_height = ss.virtual_display_height;
			data.perspective_factor = ss.perspective_factor;
			data.nominal_viewer_z = ss.nominal_viewer_z;
			data.screen_height_m = ss.screen_height_m;
		}
	}
#endif

	*out_dirty = u_hud_update(c->hud, &data);
	return true;
}


/*
 *
 * Off-panel 2D (a window that spans the 3D panel and another monitor) — #1654.
 *
 */

#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND)
/*
 * #1748 MEASUREMENT HOOK (DXR_WL_ORIGIN_STAMP=1, off by default, Linux only).
 *
 * Writes a barcode of the present origin this frame was woven for into the
 * top-left 352x8 device px of the target: 44 blocks of 8x8, white = 1. Blocks
 * 0-3 are a 1010 marker, then origin x + 32768 (16 bits, MSB first), origin
 * y + 32768 (16 bits), and an 8-bit frame counter. The GNOME extension's paint
 * audit (DISPLAYXR_STAMP_AUDIT=1) reads it back from the window's texture and
 * compares it with where the stage painted the window, per painted frame. It
 * overwrites real content, so it is a test hook and nothing else.
 */
#define VK_STAMP_BLOCK 8u
#define VK_STAMP_BLOCKS 44u
#define VK_STAMP_W (VK_STAMP_BLOCK * VK_STAMP_BLOCKS)
#define VK_STAMP_H VK_STAMP_BLOCK

static void
vk_debug_origin_stamp(struct comp_vk_native_compositor *c,
                      VkCommandBuffer cmd,
                      VkImage target_image,
                      uint32_t target_width,
                      uint32_t target_height,
                      VkImageLayout target_layout)
{
	static int enabled = -1;
	if (enabled < 0) {
		const char *e = getenv("DXR_WL_ORIGIN_STAMP");
		enabled = (e != NULL && e[0] == '1') ? 1 : 0;
	}
	if (enabled == 0 || cmd == VK_NULL_HANDLE || target_image == VK_NULL_HANDLE || target_width < VK_STAMP_W ||
	    target_height < VK_STAMP_H || !c->have_last_present_origin) {
		return;
	}
	struct vk_bundle *vk = &c->vk;
	if (c->stamp_buffer == VK_NULL_HANDLE) {
		if (!vk_buffer_init(vk, VK_STAMP_W * VK_STAMP_H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		                    &c->stamp_buffer, &c->stamp_memory)) {
			enabled = 0;
			return;
		}
		void *map = NULL;
		if (vk->vkMapMemory(vk->device, c->stamp_memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
			enabled = 0;
			return;
		}
		c->stamp_map = map;
		U_LOG_W(
		    "DXR_WL_ORIGIN_STAMP=1: stamping each frame's present origin into its top-left %ux%u px "
		    "(#1748 measurement hook - overwrites content)",
		    VK_STAMP_W, VK_STAMP_H);
	}
	uint8_t bits[VK_STAMP_BLOCKS];
	const uint32_t ux = (uint32_t)(c->last_present_origin_x + 32768) & 0xffffu;
	const uint32_t uy = (uint32_t)(c->last_present_origin_y + 32768) & 0xffffu;
	const uint32_t seq = (c->stamp_seq++) & 0xffu;
	bits[0] = 1;
	bits[1] = 0;
	bits[2] = 1;
	bits[3] = 0;
	for (uint32_t i = 0; i < 16; i++) {
		bits[4 + i] = (uint8_t)((ux >> (15 - i)) & 1u);
		bits[20 + i] = (uint8_t)((uy >> (15 - i)) & 1u);
	}
	for (uint32_t i = 0; i < 8; i++) {
		bits[36 + i] = (uint8_t)((seq >> (7 - i)) & 1u);
	}
	// Same bytes in RGBA and BGRA: white (ff ff ff ff) or opaque black.
	for (uint32_t y = 0; y < VK_STAMP_H; y++) {
		for (uint32_t x = 0; x < VK_STAMP_W; x++) {
			uint8_t *px = c->stamp_map + (y * VK_STAMP_W + x) * 4;
			const uint8_t v = bits[x / VK_STAMP_BLOCK] ? 0xff : 0x00;
			px[0] = v;
			px[1] = v;
			px[2] = v;
			px[3] = 0xff;
		}
	}

	const VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = target_layout,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = target_image,
	    .subresourceRange = color,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &to_dst);
	const VkBufferImageCopy region = {
	    .bufferOffset = 0,
	    .bufferRowLength = 0,
	    .bufferImageHeight = 0,
	    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .imageOffset = {0, 0, 0},
	    .imageExtent = {VK_STAMP_W, VK_STAMP_H, 1},
	};
	vk->vkCmdCopyBufferToImage(cmd, c->stamp_buffer, target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
	                           &region);
	VkImageMemoryBarrier back = to_dst;
	back.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	back.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
	back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	back.newLayout = target_layout;
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &back);
}

/*!
 * Paint the off-panel part of the woven target with flat 2D (#1654).
 *
 * Source: one view's tile from the atlas the display processor just wove — a
 * single eye is what a flat presentation of a stereo pair is, and it is
 * already the exact content, in register with the weave at the seam. Scaled
 * with a linear blit because the tile is the view size and the target is the
 * window size, which differ whenever the mode packs more than one view.
 *
 * Runs after the weave and after the Local2D composite, before the HUD, so a
 * band never overwrites chrome the app asked for and the HUD stays readable on
 * either side of the seam.
 *
 * DXR_SPAN_2D=0 (or DXR_WAYLAND_SPAN_2D=0) turns it off (the whole surface is then woven, which
 * is the pre-#1654 behaviour and shows the interlace on the other monitor).
 */
static void
vk_composite_offpanel_2d(struct comp_vk_native_compositor *c,
                         VkCommandBuffer cmd,
                         VkImage target_image,
                         uint32_t target_width,
                         uint32_t target_height,
                         VkImageLayout target_layout)
{
	static int enabled = -1;
	if (enabled < 0) {
		// DXR_SPAN_2D is the platform-neutral name the service weave engine
		// reads too; DXR_WAYLAND_SPAN_2D is the original one.
		const char *e = getenv("DXR_SPAN_2D");
		if (e == NULL) {
			e = getenv("DXR_WAYLAND_SPAN_2D");
		}
		enabled = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	if (enabled == 0 || !c->use_wayland || cmd == VK_NULL_HANDLE || target_image == VK_NULL_HANDLE) {
		return;
	}
	// Woven per screen: every part off the panel is the segment record's —
	// its own screen's DP, or flat where none can weave (the #1654 rule, per
	// screen, as in the service weave engine). No bands over it.
	if (c->frame_woven_per_screen) {
		if (c->last_offpanel_band_count != 0) {
			c->last_offpanel_band_count = 0;
			U_LOG_W(
			    "SPAN_2D: window woven per screen — no off-panel bands (each screen's DP draws its part)");
		}
		return;
	}
	// Where the window is, and how big the panel is. Both from the same
	// metrics read the present origin uses, so the bands and the weave phase
	// can never disagree.
	if (!c->have_last_present_origin || !c->have_last_window_size) {
		return;
	}
	uint32_t panel_w = 0, panel_h = 0;
	{
		int32_t ignored_left = 0, ignored_top = 0;
		if (!(vk_dp_has_any(c) &&
		      vk_dp_display_pixel_info(c, &panel_w, &panel_h, &ignored_left, &ignored_top) && panel_w > 0 &&
		      panel_h > 0)) {
			panel_w = c->sys_info_set ? c->sys_info.display_pixel_width : 0;
			panel_h = c->sys_info_set ? c->sys_info.display_pixel_height : 0;
		}
	}
	// The band geometry is pure arithmetic and lives with its sibling rules in
	// u_wayland_geom.h, where tests_aux_wayland_geom pins it.
	// DXR_TEST_SPAN_2D_INSET=N (test hook, off by default) pretends the panel
	// is N px narrower and shorter than it is, so the band path is reachable on
	// a box where nothing can be dragged past the panel's edge. Diagnostics
	// only: it makes the runtime paint 2D over pixels that really are on the
	// panel.
	{
		static long inset = -1;
		if (inset < 0) {
			const char *e = getenv("DXR_TEST_SPAN_2D_INSET");
			inset = e != NULL ? strtol(e, NULL, 10) : 0;
			if (inset < 0) {
				inset = 0;
			}
		}
		if (inset > 0 && panel_w > (uint32_t)inset && panel_h > (uint32_t)inset) {
			panel_w -= (uint32_t)inset;
			panel_h -= (uint32_t)inset;
		}
	}

	struct u_wl_rect_px bands[4];
	const uint32_t band_count = u_wl_offpanel_bands(c->last_present_origin_x, c->last_present_origin_y, panel_w,
	                                                panel_h, target_width, target_height, bands);
	if (band_count != c->last_offpanel_band_count) {
		c->last_offpanel_band_count = band_count;
		U_LOG_W(
		    "SPAN_2D: window at (%d, %d) %ux%u on a %ux%u panel — %u off-panel band(s) painted flat 2D "
		    "(the weave is only correct where the lens is)",
		    c->last_present_origin_x, c->last_present_origin_y, target_width, target_height, panel_w, panel_h,
		    band_count);
	}
	if (band_count == 0) {
		return;
	}

	// The view tile to show: the middle one, which for a stereo pair is the
	// left eye and for an odd view count is the centre view.
	uint32_t cols = 1, rows = 1, view_w = 0, view_h = 0;
	if (c->eff_layout.views > 0 && c->eff_layout.tile_w > 0 && c->eff_layout.tile_h > 0) {
		cols = c->eff_layout.cols;
		rows = c->eff_layout.rows;
		view_w = c->eff_layout.tile_w;
		view_h = c->eff_layout.tile_h;
	} else {
		comp_vk_native_renderer_get_tile_layout(c->renderer, &cols, &rows);
		comp_vk_native_renderer_get_view_dimensions(c->renderer, &view_w, &view_h);
	}
	if (cols == 0 || rows == 0 || view_w == 0 || view_h == 0) {
		return;
	}
	const uint32_t view_index = (cols * rows) / 2 > 0 ? ((cols * rows) - 1) / 2 : 0;
	const uint32_t tile_x = (view_index % cols) * view_w;
	const uint32_t tile_y = (view_index / cols) * view_h;

	uint64_t atlas_u64 = c->capture_src_image_u64 != 0 ? c->capture_src_image_u64
	                                                   : comp_vk_native_renderer_get_atlas_image(c->renderer);
	VkImage atlas_image = (VkImage)(uintptr_t)atlas_u64;
	if (atlas_image == VK_NULL_HANDLE) {
		return;
	}

	struct vk_bundle *vk = &c->vk;
	const VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

	VkImageMemoryBarrier to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .image = atlas_image,
	    .subresourceRange = color,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL,
	                         0, NULL, 1, &to_src);

	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = target_layout,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .image = target_image,
	    .subresourceRange = color,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
	                         0, NULL, 0, NULL, 1, &to_dst);

	for (uint32_t i = 0; i < band_count; i++) {
		const struct u_wl_rect_px r = bands[i];
		// Target-local px -> the view tile's own pixels.
		const double sx0 = (double)r.x / (double)target_width;
		const double sy0 = (double)r.y / (double)target_height;
		const double sx1 = (double)(r.x + r.w) / (double)target_width;
		const double sy1 = (double)(r.y + r.h) / (double)target_height;
		VkImageBlit blit = {
		    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .srcOffsets =
		        {
		            {(int32_t)(tile_x + (uint32_t)(sx0 * view_w)), (int32_t)(tile_y + (uint32_t)(sy0 * view_h)),
		             0},
		            {(int32_t)(tile_x + (uint32_t)(sx1 * view_w)), (int32_t)(tile_y + (uint32_t)(sy1 * view_h)),
		             1},
		        },
		    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .dstOffsets =
		        {
		            {r.x, r.y, 0},
		            {r.x + r.w, r.y + r.h, 1},
		        },
		};
		if (blit.srcOffsets[1].x <= blit.srcOffsets[0].x || blit.srcOffsets[1].y <= blit.srcOffsets[0].y) {
			continue; // a band thinner than one source pixel
		}
		vk->vkCmdBlitImage(cmd, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target_image,
		                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
	}

	VkImageMemoryBarrier back_target = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = target_layout,
	    .image = target_image,
	    .subresourceRange = color,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
	                         0, NULL, 1, &back_target);

	VkImageMemoryBarrier back_atlas = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = atlas_image,
	    .subresourceRange = color,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL,
	                         0, NULL, 1, &back_atlas);
}
#endif // XRT_OS_LINUX_DESKTOP && XRT_HAVE_WAYLAND

static void
vk_compositor_render_hud(struct comp_vk_native_compositor *c,
                         VkCommandBuffer cmd,
                         VkImage target_image,
                         uint32_t target_width,
                         uint32_t target_height,
                         VkImageLayout target_layout)
{
	struct vk_bundle *vk = &c->vk;

	bool dirty = false;
	if (!vk_hud_prepare(c, target_width, target_height, &dirty)) {
		return;
	}

	uint32_t hud_w = u_hud_get_width(c->hud);
	uint32_t hud_h = u_hud_get_height(c->hud);

	// Lazy-create HUD VkImage (host-visible for CPU upload)
	if (c->hud_image == VK_NULL_HANDLE && hud_w > 0 && hud_h > 0) {
		VkImageCreateInfo image_ci = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		    .imageType = VK_IMAGE_TYPE_2D,
		    .format = VK_FORMAT_R8G8B8A8_UNORM,
		    .extent = {hud_w, hud_h, 1},
		    .mipLevels = 1,
		    .arrayLayers = 1,
		    .samples = VK_SAMPLE_COUNT_1_BIT,
		    .tiling = VK_IMAGE_TILING_LINEAR,
		    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
		    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		    .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
		};
		VkResult ret = vk->vkCreateImage(vk->device, &image_ci, NULL, &c->hud_image);
		if (ret != VK_SUCCESS) {
			U_LOG_E("Failed to create HUD VkImage: %d", ret);
			return;
		}

		VkMemoryRequirements mem_reqs;
		vk->vkGetImageMemoryRequirements(vk->device, c->hud_image, &mem_reqs);

		// Find host-visible memory type
		VkPhysicalDeviceMemoryProperties mem_props;
		vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mem_props);
		uint32_t mem_type = UINT32_MAX;
		for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
			if ((mem_reqs.memoryTypeBits & (1u << i)) &&
			    (mem_props.memoryTypes[i].propertyFlags &
			     (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
			        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
				mem_type = i;
				break;
			}
		}
		if (mem_type == UINT32_MAX) {
			U_LOG_E("No host-visible memory type for HUD image");
			vk->vkDestroyImage(vk->device, c->hud_image, NULL);
			c->hud_image = VK_NULL_HANDLE;
			return;
		}

		VkMemoryAllocateInfo alloc_info = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		    .allocationSize = mem_reqs.size,
		    .memoryTypeIndex = mem_type,
		};
		ret = vk->vkAllocateMemory(vk->device, &alloc_info, NULL, &c->hud_memory);
		if (ret != VK_SUCCESS) {
			U_LOG_E("Failed to allocate HUD memory: %d", ret);
			vk->vkDestroyImage(vk->device, c->hud_image, NULL);
			c->hud_image = VK_NULL_HANDLE;
			return;
		}
		vk->vkBindImageMemory(vk->device, c->hud_image, c->hud_memory, 0);

		c->hud_width = hud_w;
		c->hud_height = hud_h;
		dirty = true;
	}

	if (c->hud_image == VK_NULL_HANDLE) {
		return;
	}

	// Upload pixels if changed
	if (dirty) {
		const uint8_t *pixels = u_hud_get_pixels(c->hud);
		void *mapped = NULL;

		VkMemoryRequirements mem_reqs;
		vk->vkGetImageMemoryRequirements(vk->device, c->hud_image, &mem_reqs);

		VkResult ret = vk->vkMapMemory(vk->device, c->hud_memory, 0, mem_reqs.size, 0, &mapped);
		if (ret == VK_SUCCESS) {
			// Get subresource layout for proper row pitch
			VkImageSubresource subres = {
			    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			    .mipLevel = 0,
			    .arrayLayer = 0,
			};
			VkSubresourceLayout layout;
			vk->vkGetImageSubresourceLayout(vk->device, c->hud_image, &subres, &layout);

			uint32_t src_row_bytes = hud_w * 4;
			uint8_t *dst = (uint8_t *)mapped + layout.offset;
			for (uint32_t row = 0; row < hud_h; row++) {
				memcpy(dst + row * layout.rowPitch, pixels + row * src_row_bytes, src_row_bytes);
			}
			vk->vkUnmapMemory(vk->device, c->hud_memory);
		}
	}

	/*
	 * The target is NOT always in PRESENT_SRC_KHR here. A self-submitting DP
	 * runs its own render pass whose finalLayout leaves it in
	 * COLOR_ATTACHMENT_OPTIMAL, so the caller passes the layout it actually
	 * has. Hardcoding PRESENT_SRC_KHR declared a wrong oldLayout and tripped
	 * VUID-VkImageMemoryBarrier-oldLayout-01197 (20x per run measured on
	 * cube_zones_vk_win). Restored to the same layout on the way out so the
	 * caller's own follow-up barrier still finds what it expects.
	 */
	// Transition target from its current layout to TRANSFER_DST
	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = target_layout,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .image = target_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    0, 0, NULL, 0, NULL, 1, &to_dst);

	// Transition HUD image to TRANSFER_SRC
	VkImageMemoryBarrier hud_to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .image = c->hud_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_HOST_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    0, 0, NULL, 0, NULL, 1, &hud_to_src);

	// Blit HUD to bottom-left corner of target
	uint32_t margin = 10;
	VkImageBlit blit = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffsets = {{0, 0, 0}, {(int32_t)hud_w, (int32_t)hud_h, 1}},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffsets = {
	        {(int32_t)margin, (int32_t)(target_height - hud_h - margin), 0},
	        {(int32_t)(margin + hud_w), (int32_t)(target_height - margin), 1},
	    },
	};
	vk->vkCmdBlitImage(cmd,
	    c->hud_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    1, &blit, VK_FILTER_NEAREST);

	// Transition HUD image back to PREINITIALIZED for next upload
	VkImageMemoryBarrier hud_back = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_HOST_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
	    .image = c->hud_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_HOST_BIT,
	    0, 0, NULL, 0, NULL, 1, &hud_back);

	// Transition target back to whatever the caller handed us
	VkImageMemoryBarrier to_present = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = target_layout,
	    .image = target_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
	    0, 0, NULL, 0, NULL, 1, &to_present);
}

/*!
 * Lazily (re)create the DP input intermediate image at content dimensions.
 * Returns true on success.
 */
static bool
vk_ensure_dp_input_image(struct comp_vk_native_compositor *c,
                          uint32_t content_w, uint32_t content_h)
{
	struct vk_bundle *vk = &c->vk;

	if (c->dp_input_width == content_w && c->dp_input_height == content_h &&
	    c->dp_input_image != VK_NULL_HANDLE) {
		return true;
	}

	// Destroy old resources
	if (c->dp_input_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, c->dp_input_view, NULL);
		c->dp_input_view = VK_NULL_HANDLE;
	}
	if (c->dp_input_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, c->dp_input_image, NULL);
		c->dp_input_image = VK_NULL_HANDLE;
	}
	if (c->dp_input_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, c->dp_input_memory, NULL);
		c->dp_input_memory = VK_NULL_HANDLE;
	}

	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    // The atlas's own format: the crop below is a raw vkCmdCopyImage, so any
	    // other format reinterprets the bits (a 10-bit atlas reached the weaver
	    // as garbage this way before this followed the atlas).
	    .format = (VkFormat)comp_vk_native_renderer_get_format(c->renderer),
	    .extent = {content_w, content_h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    // TRANSFER_SRC: a display processor may read this image with a
	    // transfer, not only sample it. The Leia Linux DP's 2D path presents
	    // it with vkCmdBlitImage; without the bit that blit and the barriers
	    // into TRANSFER_SRC_OPTIMAL are invalid usage (VUID-vkCmdBlitImage-
	    // srcImage-00219, VUID-VkImageMemoryBarrier-oldLayout-01212/01197).
	    .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};

	VkResult res = vk->vkCreateImage(vk->device, &image_ci, NULL, &c->dp_input_image);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to create VK DP input image %ux%u: %d", content_w, content_h, res);
		return false;
	}

	VkMemoryRequirements mem_reqs;
	vk->vkGetImageMemoryRequirements(vk->device, c->dp_input_image, &mem_reqs);

	uint32_t mem_type_index = 0;
	VkPhysicalDeviceMemoryProperties mem_props;
	vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mem_props);
	for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
		if ((mem_reqs.memoryTypeBits & (1 << i)) &&
		    (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
			mem_type_index = i;
			break;
		}
	}

	VkMemoryAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = mem_reqs.size,
	    .memoryTypeIndex = mem_type_index,
	};

	res = vk->vkAllocateMemory(vk->device, &alloc_info, NULL, &c->dp_input_memory);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to allocate VK DP input memory: %d", res);
		return false;
	}

	res = vk->vkBindImageMemory(vk->device, c->dp_input_image, c->dp_input_memory, 0);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to bind VK DP input memory: %d", res);
		return false;
	}

	VkImageViewCreateInfo view_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = c->dp_input_image,
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = (VkFormat)comp_vk_native_renderer_get_format(c->renderer),
	    .subresourceRange = {
	        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	        .baseMipLevel = 0,
	        .levelCount = 1,
	        .baseArrayLayer = 0,
	        .layerCount = 1,
	    },
	};

	res = vk->vkCreateImageView(vk->device, &view_ci, NULL, &c->dp_input_view);
	if (res != VK_SUCCESS) {
		U_LOG_E("Failed to create VK DP input view: %d", res);
		return false;
	}

	c->dp_input_width = content_w;
	c->dp_input_height = content_h;
	U_LOG_I("VK crop: created DP input image %ux%u", content_w, content_h);

	return true;
}

/*!
 * Record crop-blit commands to copy the content region from an oversized atlas
 * into the DP input intermediate image. Updates *src_image_u64 and *src_view_u64
 * to point to the intermediate if cropping was performed.
 */
static void
vk_crop_atlas_for_dp(struct comp_vk_native_compositor *c,
                      VkCommandBuffer cmd,
                      uint64_t *src_image_u64,
                      uint64_t *src_view_u64,
                      uint32_t content_w,
                      uint32_t content_h,
                      uint32_t atlas_w,
                      uint32_t atlas_h)
{
	if (content_w == atlas_w && content_h == atlas_h) {
		return;
	}

	if (!vk_ensure_dp_input_image(c, content_w, content_h)) {
		return; // fallback: pass oversized atlas
	}

	struct vk_bundle *vk = &c->vk;
	VkImage src_image = (VkImage)(uintptr_t)*src_image_u64;

	// Transition src → TRANSFER_SRC
	VkImageMemoryBarrier src_to_transfer = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .image = src_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    0, 0, NULL, 0, NULL, 1, &src_to_transfer);

	// Transition intermediate → TRANSFER_DST
	VkImageMemoryBarrier dst_to_transfer = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .image = c->dp_input_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    0, 0, NULL, 0, NULL, 1, &dst_to_transfer);

	// Copy content region
	VkImageCopy region = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffset = {0, 0, 0},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffset = {0, 0, 0},
	    .extent = {content_w, content_h, 1},
	};
	vk->vkCmdCopyImage(cmd,
	    src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    c->dp_input_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    1, &region);

	// Transition src back → SHADER_READ_ONLY
	VkImageMemoryBarrier src_back = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = src_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};

	// Transition intermediate → SHADER_READ_ONLY (for DP sampling)
	VkImageMemoryBarrier dst_to_read = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = c->dp_input_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};

	VkImageMemoryBarrier barriers[2] = {src_back, dst_to_read};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    0, 0, NULL, 0, NULL, 2, barriers);

	// Update output pointers to intermediate
	*src_image_u64 = (uint64_t)(uintptr_t)c->dp_input_image;
	*src_view_u64 = (uint64_t)(uintptr_t)c->dp_input_view;
}

/*
 *
 * MCP capture helpers
 *
 */

// Helper: find a host-visible memory type.
static bool
vk_native_find_host_visible_memory_type(struct vk_bundle *vk, uint32_t type_bits, uint32_t *out_index)
{
	VkPhysicalDeviceMemoryProperties props;
	vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &props);
	const VkMemoryPropertyFlags want =
	    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
		if ((type_bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
			*out_index = i;
			return true;
		}
	}
	return false;
}

// Read the content region of the renderer's atlas (tile_columns × view_width
// by tile_rows × view_height — what actually got composited, matching what
// the compositor crops and sends to the DP) into a host-visible staging
// buffer, swap channels if format is BGRA, and write @p path as PNG. Uses
// the renderer's command pool and the main queue.
static bool
vk_native_capture_atlas_to_png(struct comp_vk_native_compositor *c, const char *path)
{
	struct vk_bundle *vk = &c->vk;

	// The DP's actual input this frame — the renderer atlas, or the zero-copy
	// app swapchain — recorded in layer_commit. Fall back to the renderer atlas
	// if a capture somehow fires before layer_commit set it.
	uint64_t atlas_image_u64 = c->capture_src_image_u64 != 0
	    ? c->capture_src_image_u64
	    : comp_vk_native_renderer_get_atlas_image(c->renderer);
	VkImage atlas_image = (VkImage)(uintptr_t)atlas_image_u64;
	if (atlas_image == VK_NULL_HANDLE) {
		return false;
	}

	// #542: capture the frame's effective content region (what the renderer
	// painted), falling back to the mode layout pre-first-commit.
	uint32_t tile_columns = 1, tile_rows = 1;
	uint32_t view_w = 0, view_h = 0;
	if (c->eff_layout.views > 0 && c->eff_layout.tile_w > 0 && c->eff_layout.tile_h > 0) {
		tile_columns = c->eff_layout.cols;
		tile_rows = c->eff_layout.rows;
		view_w = c->eff_layout.tile_w;
		view_h = c->eff_layout.tile_h;
	} else {
		comp_vk_native_renderer_get_tile_layout(c->renderer, &tile_columns, &tile_rows);
		comp_vk_native_renderer_get_view_dimensions(c->renderer, &view_w, &view_h);
	}
	if (tile_columns == 0 || tile_rows == 0 || view_w == 0 || view_h == 0) {
		return false;
	}
	uint32_t atlas_w = c->capture_src_atlas_w, atlas_h = c->capture_src_atlas_h;
	if (atlas_w == 0 || atlas_h == 0) {
		comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w, &atlas_h);
	}

	uint32_t content_w = tile_columns * view_w;
	uint32_t content_h = tile_rows * view_h;
	if (atlas_w > 0 && content_w > atlas_w) content_w = atlas_w;
	if (atlas_h > 0 && content_h > atlas_h) content_h = atlas_h;

	VkFormat atlas_format = (VkFormat)(c->capture_src_format != 0
	    ? c->capture_src_format
	    : comp_vk_native_renderer_get_format(c->renderer));
	bool swap_bgra =
	    (atlas_format == VK_FORMAT_B8G8R8A8_UNORM || atlas_format == VK_FORMAT_B8G8R8A8_SRGB);
	if (!swap_bgra && atlas_format != VK_FORMAT_R8G8B8A8_UNORM && atlas_format != VK_FORMAT_R8G8B8A8_SRGB) {
		// The staging buffer is 4 bytes per texel: a 16F atlas (DXR_ATLAS_FORMAT)
		// would overrun it and a 10-bit one would come out as garbage.
		U_LOG_W("[VK native] capture: atlas format %d is not 8-bit RGBA - skipped", (int)atlas_format);
		return false;
	}

	VkCommandPool cmd_pool = (VkCommandPool)(uintptr_t)comp_vk_native_renderer_get_cmd_pool(c->renderer);
	if (cmd_pool == VK_NULL_HANDLE) {
		return false;
	}

	// Allocate host-visible staging buffer (content_w × content_h × 4).
	VkDeviceSize bytes = (VkDeviceSize)content_w * (VkDeviceSize)content_h * 4;
	VkBuffer staging_buf = VK_NULL_HANDLE;
	VkDeviceMemory staging_mem = VK_NULL_HANDLE;
	uint8_t *mapped = NULL;

	VkBufferCreateInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = bytes,
	    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (vk->vkCreateBuffer(vk->device, &bi, NULL, &staging_buf) != VK_SUCCESS) {
		return false;
	}

	VkMemoryRequirements mreq;
	vk->vkGetBufferMemoryRequirements(vk->device, staging_buf, &mreq);
	uint32_t mem_type = 0;
	if (!vk_native_find_host_visible_memory_type(vk, mreq.memoryTypeBits, &mem_type)) {
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}
	VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = mreq.size,
	    .memoryTypeIndex = mem_type,
	};
	if (vk->vkAllocateMemory(vk->device, &ai, NULL, &staging_mem) != VK_SUCCESS ||
	    vk->vkBindBufferMemory(vk->device, staging_buf, staging_mem, 0) != VK_SUCCESS) {
		if (staging_mem != VK_NULL_HANDLE) vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	// One-shot command buffer to copy atlas -> buffer.
	VkCommandBufferAllocateInfo cbai = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	if (vk->vkAllocateCommandBuffers(vk->device, &cbai, &cmd) != VK_SUCCESS) {
		vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	VkCommandBufferBeginInfo cbi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vk->vkBeginCommandBuffer(cmd, &cbi) != VK_SUCCESS) {
		U_LOG_E("%s: vkBeginCommandBuffer failed; capture skipped", __func__);
		vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
		vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	// Atlas was sampled by the DP/weaver this frame, so its layout is
	// SHADER_READ_ONLY_OPTIMAL by the time we're called from layer_commit.
	// Transition: SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL → SHADER_READ_ONLY_OPTIMAL.
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = atlas_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	};
	vk->vkCmdPipelineBarrier(cmd,
	                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	                         VK_PIPELINE_STAGE_TRANSFER_BIT,
	                         0, 0, NULL, 0, NULL, 1, &b);

	VkBufferImageCopy region = {
	    .bufferOffset = 0,
	    .bufferRowLength = 0,
	    .bufferImageHeight = 0,
	    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .imageOffset = {0, 0, 0},
	    .imageExtent = {content_w, content_h, 1},
	};
	vk->vkCmdCopyImageToBuffer(cmd, atlas_image,
	                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                           staging_buf, 1, &region);

	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vk->vkCmdPipelineBarrier(cmd,
	                         VK_PIPELINE_STAGE_TRANSFER_BIT,
	                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	                         0, 0, NULL, 0, NULL, 1, &b);

	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	VkResult sres = vk->vkEndCommandBuffer(cmd);
	if (sres == VK_SUCCESS) {
		sres = vk->vkQueueSubmit(vk->main_queue->queue, 1, &si, VK_NULL_HANDLE);
	}
	if (sres == VK_SUCCESS) {
		sres = vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
	if (sres != VK_SUCCESS) {
		// The copy never ran (or did not finish): the staging buffer holds
		// garbage, so write no PNG rather than a wrong one.
		U_LOG_E("%s: readback end/submit/wait failed (%d); capture skipped", __func__, (int)sres);
		vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	// Read pixels and encode PNG.
	bool ok = false;
	if (vk->vkMapMemory(vk->device, staging_mem, 0, bytes, 0, (void **)&mapped) == VK_SUCCESS) {
		uint8_t *pixels = mapped;
		uint8_t *swapped = NULL;
		if (swap_bgra) {
			swapped = malloc((size_t)bytes);
			if (swapped != NULL) {
				for (VkDeviceSize i = 0; i < bytes; i += 4) {
					swapped[i + 0] = mapped[i + 2];
					swapped[i + 1] = mapped[i + 1];
					swapped[i + 2] = mapped[i + 0];
					swapped[i + 3] = mapped[i + 3];
				}
				pixels = swapped;
			}
		}
		// Force opaque: swapchain alpha is undefined for display output, and
		// left as-is the PNG renders transparent/black (issue #425). Covers
		// both the BGRA-swapped copy and the direct (mapped) path.
		//
		// DXR_ATLAS_CAPTURE_RAW_ALPHA=1 keeps the atlas's true alpha, which
		// the §10.6.2 opaque-cover check has to read back (0 = unfixed,
		// 255 = fixed). Forcing it unconditionally made that check unable
		// to fail. Default is unchanged.
		if (!u_image_capture_raw_alpha()) {
			u_image_force_opaque_rgba8(pixels, content_w, content_h, (size_t)content_w * 4);
		}
		ok = stbi_write_png(path, (int)content_w, (int)content_h, 4,
		                    pixels, (int)content_w * 4) != 0;
		free(swapped);
		vk->vkUnmapMemory(vk->device, staging_mem);
	}

	vk->vkFreeMemory(vk->device, staging_mem, NULL);
	vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
	return ok;
}

// Composite-tap diagnostics (#833 debugging): dump one BGRA8 image to PNG.
// Same staging pattern as vk_native_capture_atlas_to_png but parameterized on
// image/dims/layout, and optionally KEEPING alpha (the flattened 2D scratch's
// alpha is the diagnostic signal). Restores the image to @p layout.
static bool
vk_native_dump_image_to_png(struct comp_vk_native_compositor *c,
                            VkImage image,
                            uint32_t w,
                            uint32_t h,
                            VkImageLayout layout,
                            VkAccessFlags access,
                            VkPipelineStageFlags stage,
                            bool keep_alpha,
                            const char *path)
{
	struct vk_bundle *vk = &c->vk;
	if (image == VK_NULL_HANDLE || w == 0 || h == 0) {
		return false;
	}
	// #2095: this dump idles main_queue only; under the chain a non-blocking
	// serve's batches run on the runtime queue and may still be sampling or
	// writing the image being read back. Wait the latest chained frame first
	// (bounded; a capture is a diagnostic, not a frame).
	(void)vk_weave_sync_wait_latest(c, "capture");
	VkCommandPool cmd_pool = (VkCommandPool)(uintptr_t)comp_vk_native_renderer_get_cmd_pool(c->renderer);
	if (cmd_pool == VK_NULL_HANDLE) {
		return false;
	}

	VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4;
	VkBuffer staging_buf = VK_NULL_HANDLE;
	VkDeviceMemory staging_mem = VK_NULL_HANDLE;
	uint8_t *mapped = NULL;

	VkBufferCreateInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = bytes,
	    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (vk->vkCreateBuffer(vk->device, &bi, NULL, &staging_buf) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements mreq;
	vk->vkGetBufferMemoryRequirements(vk->device, staging_buf, &mreq);
	uint32_t mem_type = 0;
	if (!vk_native_find_host_visible_memory_type(vk, mreq.memoryTypeBits, &mem_type)) {
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}
	VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = mreq.size,
	    .memoryTypeIndex = mem_type,
	};
	if (vk->vkAllocateMemory(vk->device, &ai, NULL, &staging_mem) != VK_SUCCESS ||
	    vk->vkBindBufferMemory(vk->device, staging_buf, staging_mem, 0) != VK_SUCCESS) {
		if (staging_mem != VK_NULL_HANDLE) vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	VkCommandBufferAllocateInfo cbai = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	if (vk->vkAllocateCommandBuffers(vk->device, &cbai, &cmd) != VK_SUCCESS) {
		vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}
	VkCommandBufferBeginInfo cbi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vk->vkBeginCommandBuffer(cmd, &cbi) != VK_SUCCESS) {
		U_LOG_E("%s: vkBeginCommandBuffer failed; capture skipped", __func__);
		vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
		vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .oldLayout = layout,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    .srcAccessMask = access,
	    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	};
	vk->vkCmdPipelineBarrier(cmd, stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

	VkBufferImageCopy region = {
	    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .imageExtent = {w, h, 1},
	};
	vk->vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging_buf, 1, &region);

	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b.newLayout = layout;
	b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	b.dstAccessMask = access;
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, stage, 0, 0, NULL, 0, NULL, 1, &b);

	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	VkResult sres = vk->vkEndCommandBuffer(cmd);
	if (sres == VK_SUCCESS) {
		sres = vk->vkQueueSubmit(vk->main_queue->queue, 1, &si, VK_NULL_HANDLE);
	}
	if (sres == VK_SUCCESS) {
		sres = vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
	if (sres != VK_SUCCESS) {
		// The copy never ran (or did not finish): the staging buffer holds
		// garbage, so write no PNG rather than a wrong one.
		U_LOG_E("%s: readback end/submit/wait failed (%d); capture skipped", __func__, (int)sres);
		vk->vkFreeMemory(vk->device, staging_mem, NULL);
		vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
		return false;
	}

	bool ok = false;
	if (vk->vkMapMemory(vk->device, staging_mem, 0, bytes, 0, (void **)&mapped) == VK_SUCCESS) {
		// Composite target + scratches are B8G8R8A8_UNORM — swap to RGBA.
		uint8_t *rgba = malloc((size_t)bytes);
		if (rgba != NULL) {
			for (VkDeviceSize i = 0; i < bytes; i += 4) {
				rgba[i + 0] = mapped[i + 2];
				rgba[i + 1] = mapped[i + 1];
				rgba[i + 2] = mapped[i + 0];
				rgba[i + 3] = mapped[i + 3];
			}
			if (!keep_alpha) {
				u_image_force_opaque_rgba8(rgba, w, h, (size_t)w * 4);
			}
			ok = stbi_write_png(path, (int)w, (int)h, 4, rgba, (int)w * 4) != 0;
			free(rgba);
		}
		vk->vkUnmapMemory(vk->device, staging_mem);
	}
	vk->vkFreeMemory(vk->device, staging_mem, NULL);
	vk->vkDestroyBuffer(vk->device, staging_buf, NULL);
	return ok;
}

// Composite-tap trigger (#833 debugging): when %TEMP%\displayxr_composite_tap_trigger
// exists, dump this frame's final target / weave snapshot / flattened 2D
// scratch next to it and delete the trigger. Windows-only diagnostic.
static void
vk_native_dispatch_composite_tap(struct comp_vk_native_compositor *c)
{
#ifdef XRT_OS_WINDOWS
	if (c->tap_target_image == VK_NULL_HANDLE) {
		return;
	}
	static char trigger[512] = {0};
	static char out_dir[512] = {0};
	if (trigger[0] == '\0') {
		const char *tmp = getenv("TEMP");
		if (tmp == NULL || tmp[0] == '\0') {
			tmp = "C:\\Temp";
		}
		snprintf(trigger, sizeof(trigger), "%s\\displayxr_composite_tap_trigger", tmp);
		snprintf(out_dir, sizeof(out_dir), "%s", tmp);
	}
	if (GetFileAttributesA(trigger) == INVALID_FILE_ATTRIBUTES) {
		return;
	}
	DeleteFileA(trigger);

	char path[600];
	snprintf(path, sizeof(path), "%s\\displayxr_tap_target.png", out_dir);
	bool ok_t = vk_native_dump_image_to_png(c, c->tap_target_image, c->tap_target_w, c->tap_target_h,
	                                        c->tap_target_layout, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                                        u_image_capture_raw_alpha(), path); // #2708: presented alpha
	snprintf(path, sizeof(path), "%s\\displayxr_tap_weave.png", out_dir);
	bool ok_w = vk_native_dump_image_to_png(
	    c, c->weave_scratch, c->tap_region_w, c->tap_region_h, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, u_image_capture_raw_alpha(), path);
	snprintf(path, sizeof(path), "%s\\displayxr_tap_twod.png", out_dir);
	bool ok_2 = vk_native_dump_image_to_png(c, c->local2d_scratch, c->tap_region_w, c->tap_region_h,
	                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                                        VK_ACCESS_SHADER_READ_BIT,
	                                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, true, path);
	U_LOG_W("VK composite tap: target=%d weave=%d twod=%d (%ux%u region %ux%u) -> %s",
	        ok_t, ok_w, ok_2, c->tap_target_w, c->tap_target_h, c->tap_region_w, c->tap_region_h,
	        out_dir);
#else
	(void)c;
#endif
}

static void
vk_ws_stamp_wait_submitted(struct comp_vk_native_compositor *c); // #2356, below

// Run the capture readback if the per-frame intent matches @p mode_filter.
// Caller polls intent at top of layer_commit; this fires at each boundary.
static void
vk_native_dispatch_capture(struct comp_vk_native_compositor *c, uint32_t mode_filter)
{
	if (!u_capture_intent_should_capture(&c->capture_intent, mode_filter)) {
		return;
	}
	// #2356: a commit-time window-space stamp writes the atlas on the runtime
	// queue; the capture reads it from another. Trigger-gated, so a host wait
	// is fine here.
	vk_ws_stamp_wait_submitted(c);
	bool ok = vk_native_capture_atlas_to_png(c, c->capture_intent.path);
	if (ok) {
		U_LOG_I("Atlas captured (mode=%u) to %s",
		        c->capture_intent.mode, c->capture_intent.path);
	} else {
		U_LOG_W("Atlas capture failed (mode=%u path=%s)",
		        c->capture_intent.mode, c->capture_intent.path);
	}
#ifdef VK_NATIVE_HAVE_SEGMENTS
	// Multi-screen M2: with the window split across screens, also write each
	// segment's own DP input — `<stem>.seg<i>.png` — so a capture shows the
	// per-screen canvases, not only the whole-window atlas they were cut from.
	if (ok && mode_filter == MCP_CAPTURE_MODE_POST_COMPOSE && c->segments != NULL) {
		const char *path = c->capture_intent.path;
		// The extension's dot only — not one in a directory name.
		const char *dot = strrchr(path, '.');
		const char *slash = strrchr(path, '/');
		if (dot != NULL && slash != NULL && dot < slash) {
			dot = NULL;
		}
		const size_t stem = dot != NULL ? (size_t)(dot - path) : strlen(path);
		for (uint32_t i = 0; i < COMP_SEGMENTS_MAX; i++) {
			VkImage img = VK_NULL_HANDLE;
			uint32_t w = 0, h = 0;
			uint64_t screen_id = 0;
			bool woven = false;
			if (!comp_vk_native_segments_get_capture(c->segments, i, &img, &w, &h, &screen_id, &woven)) {
				break;
			}
			if (!woven || img == VK_NULL_HANDLE) {
				U_LOG_W("Atlas capture: segment %u (screen 0x%016llx) is flat 2D this frame — no DP input",
				        i, (unsigned long long)screen_id);
				continue;
			}
			char seg_path[MCP_CAPTURE_PATH_MAX + 16];
			snprintf(seg_path, sizeof(seg_path), "%.*s.seg%u.png", (int)stem, path, i);
			const bool seg_ok = vk_native_dump_image_to_png(
			    c, img, w, h, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
			    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, u_image_capture_raw_alpha(), seg_path);
			U_LOG_W("Atlas capture: segment %u (screen 0x%016llx) DP input %ux%u -> %s%s", i,
			        (unsigned long long)screen_id, w, h, seg_path, seg_ok ? "" : " FAILED");
		}
	}
#endif
	u_capture_intent_complete(&c->capture_intent, &c->mcp_capture, ok);
}


// #439 Phase 3 — masked 2D-over-3D composite, defined below near the zone-mask
// API. Called from the weave path in layer_commit; release from destroy.
static bool
vk_composite_local_2d(struct comp_vk_native_compositor *c,
                      VkCommandBuffer cmd,
                      VkImage dst_image,
                      VkImageView dst_view,
                      uint32_t dst_w,
                      uint32_t dst_h,
                      VkImageLayout dst_incoming,
                      VkImageLayout dst_outgoing,
                      bool reuse_twod);
// #491 part 3 — pre-weave 2D-under backdrop flatten (defined below near the
// composite). Called before process_atlas; result handed to the DP.
static VkImageView
vk_flatten_backdrop_2d(struct comp_vk_native_compositor *c,
                       VkCommandBuffer cmd,
                       const struct comp_vk_deposit_plane *plane,
                       uint32_t dst_w,
                       uint32_t dst_h,
                       uint32_t *out_w,
                       uint32_t *out_h);
static void
vk_release_local2d_state(struct comp_vk_native_compositor *c);
// runtime#757 / LeiaSR#85 — push the app window's panel-relative origin to the DP
// (windowed-weaving phase anchor). Defined below, next to get_window_metrics.
static void
vk_update_present_origin(struct comp_vk_native_compositor *c);
#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
// #2071: geometry re-sync when the window-geometry publisher reappears.
static void
vk_wl_geom_resync_if_publisher_reappeared(struct comp_vk_native_compositor *c);
#endif
// #1748 move sync (native Wayland) — defined beside vk_update_present_origin;
// no-ops elsewhere.
static void
vk_wl_move_sync_take(struct comp_vk_native_compositor *c, bool *have, int32_t *x, int32_t *y);
static void
vk_wl_move_sync_tag_present(struct comp_vk_native_compositor *c, bool have, int32_t x, int32_t y);
static bool
vk_wl_move_fill_due(const struct comp_vk_native_compositor *c, uint64_t period_ns);
#ifdef XRT_OS_WINDOWS
//! #918 VK-1 (#1178) — defined beside the two creates it re-runs; called from
//! the frame path far above them.
static void
vk_split_retire_locked(struct comp_vk_native_compositor *c, const char *why, const char *short_reason);
//! VK-1b (#1178) — flatten this frame's 2D planes into their deposit-backed
//! surfaces and publish them to the bridge. Defined beside the flatten it drives.
static void
vk_split_stage_planes(struct comp_vk_native_compositor *c, uint32_t tgt_w, uint32_t tgt_h);

static void
vk_split_composite_window_space(struct comp_vk_native_compositor *c);
static bool
vk_split_encode_atlas_pq(struct comp_vk_native_compositor *c);
//! VK-1b-3 - this frame's authoritative app-authored mask, and the ensure that
//! must run BEFORE any command is recorded. Defined with the zone helpers.
struct comp_vk_native_zone_mask;
static struct comp_vk_native_zone_mask *
vk_frame_authored_mask(struct comp_vk_native_compositor *c);
static bool
vk_split_ensure_mask_plane(struct comp_vk_native_compositor *c, struct comp_vk_native_zone_mask *mask);
struct comp_vk_deposit_plane;
static void
vk_split_snapshot_mask_plane(struct comp_vk_native_compositor *c,
                             VkCommandBuffer cmd,
                             const struct comp_vk_deposit_plane *plane,
                             struct comp_vk_native_zone_mask *mask);
static uint64_t
vk_mask_plane_seq(const struct comp_vk_deposit_plane *plane, const struct comp_vk_native_zone_mask *mask);
//! True when this frame carries Local2D content the OUT-DEVICE composite would
//! have to run for — as opposed to a pure 2D-UNDER backdrop, which is a plane and
//! nothing else. Defined with the other layer-scan helpers.
static bool
vk_frame_has_over_local2d(struct comp_vk_native_compositor *c);
#endif
// #224 / ADR-027 hardware-DP zone leg (P4): one-time caps probe + per-frame
// sideband publish of the wish / sticky mask. Defined with the other zone
// helpers near the bottom.
static bool
vk_zone_dp_supported(struct comp_vk_native_compositor *c);
static bool
vk_zone_dp_supported_weaving_arm(struct comp_vk_native_compositor *c);
static void
vk_sync_zone_mask_to_dp(struct comp_vk_native_compositor *c);

#ifdef XRT_OS_ANDROID
/*!
 * #1367/#1277 — detect-and-degrade: is our window's CONTAINER scaling the
 * surface we weave into?
 *
 * The OEM recents-card "freeform" toggle does not resize the task, it puts it
 * in a SCALED mini-window: measured on an NP02J (ZTE Android 13),
 * SurfaceFlinger carries the task layer with
 * `geomLayerTransform (ROT_0) (SCALE TRANSLATE)` and a 732x1137 displayFrame
 * for the app's 1080x1685 buffer (~0.677). A woven buffer bilinear-resampled by
 * ANY factor is a uniform double image: every subpixel lands on the wrong lens,
 * and no geometry we publish can undo a filter applied after we are done. So an
 * in-app weave can never be correct inside that container — the only right
 * answer is to stop weaving and show correct 2D (epic #1277; the browser
 * shipped exactly this as "option 1", displayxr-browser#184 / patch 0123).
 *
 * ## Superseded for the hosted path, by making the resample go away (#1367 S9)
 *
 * The degrade below is now the FALLBACK, not the first answer. The resample is
 * not a property of the container — it is `buffer -> layer` scaling that exists
 * only because the buffer is the LOGICAL size while the layer is `scale x`
 * that. `MonadoView.updateMiniWindowOneToOne` measures the container scale
 * (the OEM's `getDefaultWindowParamByTaskForNormalWr` test-API, or the
 * raw-vs-local ratio of a real touch — S9 probes on #1367), hands the surface a
 * `round(logical * scale)` buffer with `SurfaceHolder.setFixedSize`, and
 * publishes the PHYSICAL rect. SF then composes `(1080/724) x 0.67 = 1.0` and
 * the vendor's strict 1:1 buffer->panel weave holds inside the mini-window.
 *
 * Nothing here had to change for that: the tell reads the PUBLISHED rect, so a
 * physical rect (1757,236 724x1129 on a 2560x1600 panel) simply fits the panel
 * and this clears itself back to weaving. The degrade still covers every case
 * the 1:1 path cannot serve — the scale not measurable, the two sources
 * disagreeing, `debug.dxr.miniwindow_1to1 0`, a surface-binding app that has
 * not opted in, and a window genuinely dragged off-panel.
 *
 * ## The signal
 *
 * Mirrors the browser's heuristic EXACTLY, including its lack of slack: the OEM
 * places a logical-size window in physical panel coordinates, so the window's
 * bounds exceed the display's. The browser reads
 * `WindowManager.getCurrentWindowMetrics()` vs `getMaximumWindowMetrics()`; we
 * read the same fact off the rect the window already publishes into
 * @ref android_globals_set_window_screen_rect (the app's
 * `xrSetAndroidWindowGeometryDXR`, or the hosted MonadoView's own report,
 * #1367) against the panel extent published with it — which is the panel in the
 * CURRENT rotation, the frame the rect lives in (#1034). Measured scaled:
 * rect 1757,236 1080x1685 on a 2560x1600 panel — 1757+1080 = 2837 > 2560 and
 * 236+1685 = 1921 > 1600.
 *
 * Computing it here rather than adding a flag to XrAndroidWindowGeometryDXR is
 * deliberate: one authority, and extension struct growth would need every
 * consumer resynced. A window merely dragged off-panel trips this too; that
 * false positive costs 2D content, never a broken weave, which is the direction
 * to fail in.
 *
 * ## The degrade
 *
 * Nothing here drives the panel. The transition asks the DP for hardware 2D
 * through the same call an app's `xrRequestDisplayModeDXR` reaches
 * (@ref comp_vk_native_compositor_request_display_mode) and, because a scaled
 * window genuinely stops weaving, releases this session's lens preference with
 * the DP's existing `on_pause` / `on_resume` pair — the contract is "stop
 * weaving and RELEASE your lens preference" (#1039), and the Leia Android DP
 * only ever re-asserts the lens from inside a weave, so with the weave gone
 * nothing else would ever let go. Both are no-ops on a DP that implements
 * neither slot.
 *
 * The content half is @ref vk_compute_effective_layout, which collapses the
 * frame to tile 0.
 */
//! Rate cap on the OFF_PANEL_PLACEMENT note (#1424) — see the field's comment.
#define VK_OFFPANEL_LOG_PERIOD_NS (5ULL * 1000 * 1000 * 1000)

static void
vk_android_update_container_scaled(struct comp_vk_native_compositor *c)
{
	int32_t x = 0, y = 0, display_id = -1;
	uint32_t w = 0, h = 0, disp_w = 0, disp_h = 0;
	uint64_t generation = 0;
	if (!android_globals_get_window_screen_rect(&x, &y, &w, &h, &display_id, &disp_w, &disp_h, &generation) ||
	    w == 0 || h == 0 || disp_w == 0 || disp_h == 0) {
		// Nothing published a rect, or no panel extent to compare against.
		// Never degrade on ignorance: keep whatever state we were in.
		return;
	}

	// ONE definition, shared with oxr_android_surface.c and pinned against the
	// Java copy by tests_aux_mini_window_tell (#1401).
	//
	// #1424: the raw tell is the geometric spill and is NOT on its own a reason
	// to stop weaving. Degrade only when the EXTENT cannot fit the panel, i.e. a
	// genuinely scaled container. A spill whose extent fits is an off-panel
	// PLACEMENT — the rect is already physical, the 1:1 layout is already
	// applied, the phase origin is still correct and SurfaceFlinger clips the
	// part that hangs over the edge. The OEM's drop-zone gesture lands exactly
	// there ((2137,84) 723x1129 on a 2560x1600 panel) and degrading left the app
	// stuck in flat 2D until the user moved the window.
	const bool scaled = android_mini_window_is_container_scaled(x, y, w, h, disp_w, disp_h);
	const bool spills = android_mini_window_is_tell(x, y, w, h, disp_w, disp_h);

	// Lifecycle-only note for the case the degrade no longer covers, so a
	// partly-off-panel window is visible in a capture rather than silent.
	const uint64_t offpanel_now_ns = os_monotonic_get_ns();
	if (spills && !scaled &&
	    (c->android_offpanel_last_log_ns == 0 ||
	     offpanel_now_ns - c->android_offpanel_last_log_ns >= VK_OFFPANEL_LOG_PERIOD_NS)) {
		c->android_offpanel_last_log_ns = offpanel_now_ns;
		/*
		 * The ON-PANEL visible extent next to the FIXED buffer extent (#1424).
		 *
		 * These two disagreeing is the standing hypothesis for the frozen
		 * mini-window: MonadoView pins the buffer with setFixedSize() to the
		 * full physical size, but a SurfaceView whose window is clipped has its
		 * surface sized to the VISIBLE frame, and a buffer that permanently
		 * disagrees with its surface is how an app renders every frame while
		 * nothing new ever reaches glass. Printing the number costs nothing and
		 * turns "presumably clipped" into evidence; pair it with SWAP_DIAG,
		 * which says whether present/acquire are actually unhappy.
		 */
		const int64_t vis_x0 = x > 0 ? x : 0;
		const int64_t vis_y0 = y > 0 ? y : 0;
		const int64_t vis_x1 = (int64_t)x + (int64_t)w < (int64_t)disp_w ? (int64_t)x + (int64_t)w : (int64_t)disp_w;
		const int64_t vis_y1 = (int64_t)y + (int64_t)h < (int64_t)disp_h ? (int64_t)y + (int64_t)h : (int64_t)disp_h;
		const int64_t vis_w = vis_x1 > vis_x0 ? vis_x1 - vis_x0 : 0;
		const int64_t vis_h = vis_y1 > vis_y0 ? vis_y1 - vis_y0 : 0;
		U_LOG_W("OFF_PANEL_PLACEMENT: physical %ux%u at %d,%d on a %ux%u panel: %lldx%lld visible "
		        "(%lld px of %u clipped right/left, %lld of %u clipped bottom/top) — extent fits, "
		        "keeping the weave (#1424)",
		        w, h, x, y, disp_w, disp_h, (long long)vis_w, (long long)vis_h,
		        (long long)((int64_t)w - vis_w), w, (long long)((int64_t)h - vis_h), h);
	}

	if (scaled == c->android_container_scaled) {
		return;
	}
	c->android_container_scaled = scaled;

	// ONE line per transition — this is a lifecycle event (the user toggling a
	// freeform container), never a per-frame one.
	U_LOG_W("CONTAINER_SCALED: window %d,%d %ux%u %s panel %ux%u -> %s (#1367/#1277)", x, y, w, h,
	        scaled ? "exceeds" : "fits inside", disp_w, disp_h,
	        scaled ? "presenting 2D (no weave)" : "weaving again");

	comp_vk_native_compositor_request_display_mode(&c->base.base, !scaled);
	if (scaled) {
		xrt_display_processor_on_pause(c->display_processor);
	} else {
		xrt_display_processor_on_resume(c->display_processor);
	}
}
#endif // XRT_OS_ANDROID

static bool
vk_dp_request_display_mode(struct comp_vk_native_compositor *c, bool enable_3d);

static void
vk_visibility_changed(void *userdata, bool hidden);

#ifdef XRT_OS_LINUX_DESKTOP
static void
vk_linux_apply_not_1to1(struct comp_vk_native_compositor *c, bool not_1to1);

/*!
 * Whether this frame is collapsed to flat 2D for a runtime reason: a surface
 * that cannot be presented 1:1 (#1595/#1831), or auto-2D on a flat stereo
 * submission (util/u_mono_auto_2d.h). Either way the frame is tile 0, the DP
 * takes its mono passthrough, and there is no weave.
 */
static inline bool
vk_linux_collapsed_2d(const struct comp_vk_native_compositor *c)
{
	return c->linux_surface_not_1to1 || c->mono_2d_hold;
}

/*!
 * Refuse rather than resample, desktop-Linux edition (#1595).
 *
 * ## The rule
 *
 * A lenticular weave is a ~1-pixel-period interlace. It is correct only if the
 * woven texture reaches scanout UNRESAMPLED, at native panel resolution. Once
 * the display server applies a scaling filter after we are done, every view
 * leaks into its neighbour uniformly across the whole panel: a double image
 * with no vantage point where it resolves, and nothing we publish downstream
 * can undo it. Flat 2D is *correct content in the wrong dimensionality* —
 * legible, honest, and recoverable the instant the session becomes 1:1. So
 * degrading is strictly better than weaving into a resample.
 *
 * The rule was written down in several places and enforced in none. On
 * 2026-09-20 the app helper printed "The weave CANNOT be 1:1 in this session."
 * and the compositor wove six frames anyway.
 *
 * ## Shape: the Android precedent
 *
 * Deliberately the same shape as @ref vk_android_update_container_scaled —
 * one authority, a lifecycle-only log line, a TRANSITION rather than a
 * per-frame decision, `request_display_mode(false)` plus the DP's
 * `on_pause`/`on_resume` pair to release the session's lens preference
 * (#1039), and @ref vk_compute_effective_layout collapsing the frame to tile 0.
 *
 * ## Scope: this is the Wayland arm
 *
 * Wayland's measurement is per surface: the geometry service publishes the
 * surface's monitor and its scale, so the destination extent is a number
 * rather than an inference. X11's is per session — the panel's X11 rect
 * against its connector's device mode — and lives in
 * @ref vk_x11_update_not_1to1 (#1831), which shares the degrade itself
 * (@ref vk_linux_apply_not_1to1).
 *
 * ## Never degrade on ignorance
 *
 * Three states, not two. "Cannot be 1:1" degrades; "is 1:1" weaves; "we do not
 * know" keeps whatever state we are in. Without the geometry service there is
 * no destination extent to compare against, so the session stays exactly as it
 * behaved before this function existed.
 */
static void
vk_linux_update_surface_not_1to1(struct comp_vk_native_compositor *c)
{
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	if (!c->use_wayland || c->wl_geom == NULL || c->target == NULL) {
		return;
	}

	// Panel native size, same preference order get_window_metrics uses: the
	// display processor when it reports pixel info, else the runtime's own
	// resolved system info.
	uint32_t panel_px_w = 0, panel_px_h = 0;
	{
		int32_t ignored_left = 0, ignored_top = 0;
		if (!(vk_dp_has_any(c) &&
		      vk_dp_display_pixel_info(c, &panel_px_w, &panel_px_h, &ignored_left, &ignored_top) &&
		      panel_px_w > 0 && panel_px_h > 0)) {
			panel_px_w = c->sys_info_set ? c->sys_info.display_pixel_width : 0;
			panel_px_h = c->sys_info_set ? c->sys_info.display_pixel_height : 0;
		}
	}

	// What we actually hand the compositor: the swapchain extent, which on
	// this path IS the wl_buffer the WSI attaches.
	uint32_t buf_px_w = 0, buf_px_h = 0;
	comp_vk_native_target_get_dimensions(c->target, &buf_px_w, &buf_px_h);

	// Where it lands, in device pixels. The geometry service is the only
	// source for this: a Wayland client is told its LOGICAL configure size and
	// nothing else, and the logical size is exactly the quantity that hides
	// the resample.
	struct comp_vk_native_wl_window_rect wr = {0};
	const bool have_rect = comp_vk_native_wl_geom_get_window_rect(c->wl_geom, &wr);

	if (panel_px_w == 0 || panel_px_h == 0 || buf_px_w == 0 || buf_px_h == 0 || !have_rect) {
		if (!c->warned_1to1_unknown) {
			c->warned_1to1_unknown = true;
			U_LOG_W(
			    "1:1 gate: nothing to measure yet (panel %ux%u, buffer %ux%u, window geometry %s) "
			    "— keeping the current weave state. Install the window-geometry@displayxr.org "
			    "GNOME Shell extension to arm the refuse-rather-than-resample check (#1595).",
			    panel_px_w, panel_px_h, buf_px_w, buf_px_h, have_rect ? "yes" : "NO");
		}
		return;
	}

	// Two independent ways this session cannot be 1:1, both measured tonight:
	//
	//  (a) the surface is not on the 3D panel at all — no wl_output matched
	//      the panel rect, so xdg_toplevel_set_fullscreen(NULL) let the
	//      compositor choose and it chose the laptop;
	//  (b) the surface IS on the panel, but the buffer we attach is not the
	//      size of the region the compositor paints it into — the classic
	//      "declared the LOGICAL configure size" mistake, which on a 1.6667
	//      desktop hands the weaver an image to be upscaled by 5/3.
	const bool on_panel = (wr.monitor_width_px == panel_px_w && wr.monitor_height_px == panel_px_h);
	// wr.width/height_px is the CONTENT — the committed surface's rect when
	// the geometry service publishes it, not the window frame (#1654): a
	// client-side title bar is part of the frame but not of the surface we
	// present into, and comparing the buffer against bar + content would read
	// every decorated window as a resample.
	const bool fits_window = u_wl_present_is_1to1(buf_px_w, buf_px_h, wr.width_px, wr.height_px);
	//  (c) the compositor did not paint the surface AT the window: the
	//      committed surface spills past the window frame, because the client
	//      mapped no viewport / buffer scale onto its buffer. Measured on a
	//      3840x2160 panel at 200 %: frame 1920x1080, buffer 3840x2160 at
	//      scale 1, i.e. a surface twice the output. A surface INSIDE the frame
	//      (a title bar above it) is fine. Unknown never degrades.
	const bool fits_surface = wr.surface_within_frame;
	// Multi-screen M2: (b) and (c) are resamples; a DP whose output survives
	// one (XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE) is not degraded by them.
	const bool tolerant = c->display_processor != NULL && c->dp_tolerates_resample;
	// (a) is per DP now, not per session: a window off the panel that the
	// last weave could weave per screen is drawn there by its own screen's DP
	// in the app's mode (the service weave engine's "Per-screen display
	// processors", #2218 item 6). The panel's lens still goes 2D because the
	// window left it (#2247); the session is no longer forced to hardware 2D.
	// Without a per-screen weave, off the panel holds exactly as before.
#ifdef VK_NATIVE_HAVE_SEGMENTS
	const bool per_screen = c->seg_wl_weave_ready;
	const enum comp_seg_dp_resample win_dp = c->seg_wl_win_dp;
#else
	const bool per_screen = false;
	const enum comp_seg_dp_resample win_dp = COMP_SEG_DP_RESAMPLE_UNKNOWN;
#endif
	const enum comp_seg_surface_hold verdict =
	    comp_segments_surface_hold(on_panel, per_screen, !fits_window || !fits_surface, tolerant, win_dp);
	if (verdict == COMP_SEG_SURFACE_HOLD_KEEP) {
		return; // the window's screen's DP is not known yet: never degrade on ignorance
	}
	const bool not_1to1 = verdict == COMP_SEG_SURFACE_HOLD_YES;

	if (not_1to1 == c->linux_surface_not_1to1) {
		return;
	}

	// ONE line per transition. A silent 2D fallback is its own debugging trap,
	// so the line names both extents AND which of the two reasons fired.
	if (not_1to1) {
		U_LOG_W(
		    "NOT_1TO1: presenting 2D (no weave) — %s. buffer %ux%u px, surface %ux%u px on a %ux%u px "
		    "output, 3D panel %ux%u px. A resampled weave is a uniform double image; flat 2D is "
		    "correct content and recovers as soon as the session is 1:1. (#1595)",
		    (!on_panel && !per_screen) ? "this surface is not on the 3D panel (and cannot be woven per screen)"
		    : !fits_surface ? "the committed surface spills past the window frame (buffer not mapped to it)"
		    : !on_panel ? "the buffer is resampled on this screen and its display processor needs 1:1 pixels"
		                : "the buffer is not the size of the region the compositor paints it into",
		    buf_px_w, buf_px_h, wr.width_px, wr.height_px, wr.monitor_width_px, wr.monitor_height_px,
		    panel_px_w, panel_px_h);
	} else if (!on_panel) {
		U_LOG_W(
		    "NOT_1TO1 cleared: the window is off the 3D panel (a %ux%u px output) and woven per screen — its "
		    "screen's display processor draws the session's own %s; the panel's lens follows coverage "
		    "(#2247). (#1595 per DP, #2218 item 6)",
		    wr.monitor_width_px, wr.monitor_height_px, c->display_mode_hold.wanted_3d ? "3D" : "2D");
	} else {
		U_LOG_W(
		    "NOT_1TO1 cleared: buffer %ux%u px now lands 1:1 on the %ux%u px panel — weaving again, "
		    "restoring the session's own hardware %s. (#1595)",
		    buf_px_w, buf_px_h, panel_px_w, panel_px_h, c->display_mode_hold.wanted_3d ? "3D" : "2D");
	}

	vk_linux_apply_not_1to1(c, not_1to1);
#else
	(void)c;
#endif
}

/*!
 * Enter or leave the refuse-rather-than-resample state (#1595). The caller has
 * already logged the transition and why; this is the degrade itself, shared by
 * the Wayland and X11 arms.
 */
static void
vk_linux_apply_hold(struct comp_vk_native_compositor *c);

static void
vk_linux_apply_not_1to1(struct comp_vk_native_compositor *c, bool not_1to1)
{
	if (not_1to1 == c->linux_surface_not_1to1) {
		return;
	}
	c->linux_surface_not_1to1 = not_1to1;
	vk_linux_apply_hold(c);
}

/*!
 * Auto-2D on a flat stereo submission: apply the state tracker's last request
 * (comp_vk_native_compositor_set_mono_2d_hold) at the top of the composed
 * frame, beside the #1595 gate. Transitions only. The state tracker logs the
 * edge; this logs nothing.
 */
static void
vk_linux_update_mono_2d(struct comp_vk_native_compositor *c)
{
	const bool want = c->mono_2d_wanted;
	if (want == c->mono_2d_hold) {
		return;
	}
	c->mono_2d_hold = want;
	vk_linux_apply_hold(c);
}

/*!
 * Enter or leave the runtime hardware-2D hold. The hold is the OR of every
 * runtime reason (NOT_1TO1, auto-2D), so one reason clearing while the other
 * stands keeps the panel 2D, and only the last one out restores the session's
 * own choice.
 */
static void
vk_linux_apply_hold(struct comp_vk_native_compositor *c)
{
	const bool hold = vk_linux_collapsed_2d(c);
	if (hold == c->display_mode_hold.held) {
		return;
	}

	// Same degrade the Android arm performs: ask the panel for hardware 2D and
	// release this session's lens preference, because the Leia DP only ever
	// re-asserts the lens from inside a weave and with the weave gone nothing
	// else would let go (#1039). Both no-ops on a DP implementing neither slot.
	//
	// The restore is the SESSION's last choice, not 3D: an app that chose 2D
	// stays 2D. And it must be explicit. Under the Leia srSDK (LeiaSR #266) the
	// 2D request below takes this SR context's lens preference away from the
	// weaver for good, so if the clear edge did not ask for the lens back,
	// nobody ever would. While the hold is on, the session's own requests are
	// recorded, not forwarded (comp_vk_native_compositor_request_display_mode).
	(void)vk_dp_request_display_mode(c, u_display_mode_hold_set(&c->display_mode_hold, hold));
	if (hold) {
		xrt_display_processor_on_pause(c->display_processor);
	} else {
		xrt_display_processor_on_resume(c->display_processor);
	}
}

/*!
 * The X11 arm of refuse-rather-than-resample (#1831).
 *
 * ## The rule
 *
 * An X11 window's pixels reach the panel 1:1 only if the panel's rect in the X
 * root IS its device mode. Under XWayland that is a property of the session,
 * not of the window: Mutter gives the whole X screen one integer scale `G`
 * (the ceiling of the largest monitor scale) and composites each X11 surface
 * onto an output at `scale / G`. So on a 3840x2160 panel at 150 % the X11 rect
 * is 5120x2880 and every X11 window there is drawn at 2x and downsampled by
 * 0.75 with a linear filter; at 200 % the rect is 3840x2160 and the factor is
 * exactly 1. A weave survives the second and is destroyed by the first.
 *
 * No window-level property changes that (Mutter applies the effective scale
 * to every Xwayland surface, and rootless Xwayland's own fractional-scale
 * support is rootful-only). The one exception is a fullscreen client that sets
 * a RandR-emulated mode of the panel's device size, which Xwayland maps through
 * a viewport at exactly 1:1 — the runtime does not drive that today, so it is
 * not what this function sees.
 *
 * ## Why it can speak now when the old X11 note said it could not
 *
 * The old reason for leaving X11 ungated was that the only signal,
 * `display_desktop_rect_is_panel`, is false on every dev box by construction
 * (sim_display's declared panel matches no desktop rect). This gate does not
 * use that flag. It acts only on positive evidence: the resolver identified the
 * panel by its CONNECTOR's device mode (so that monitor really is the panel),
 * that device mode is known, and the X11 rect differs from it. A box where
 * nothing matches, or where the device mode is unknown, keeps today's
 * behaviour exactly — never degrade on ignorance. An integer-scale session
 * (rect == device mode) is 1:1 and keeps weaving exactly as before.
 *
 * Evaluated once: its inputs are the desktop resolution taken at system
 * creation, which is static for the life of the compositor on X11.
 */
/*!
 * Multi-screen M2 review: re-read the DP's resample tolerance when the head's
 * rendering mode changes. sim_display's answer follows its output mode (V /
 * 0 / 1, ADR-065): switching into the INTERLACED kind on a scaled desktop must degrade
 * (#1595 / #1831 — a resampled interlace is a double image), switching back to
 * anaglyph must weave again. A change re-arms the X11 gate's one-shot; the
 * Wayland arm reads the flag on every evaluation. One vtable call per MODE
 * CHANGE, never per frame.
 */
static void
vk_dp_refresh_resample_caps(struct comp_vk_native_compositor *c)
{
	if (c->display_processor == NULL || c->xdev == NULL || c->xdev->hmd == NULL) {
		return;
	}
	const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
	const uint32_t gen = u_device_rendering_modes_generation(c->xdev);
	if (idx == c->dp_caps_mode_index && gen == c->dp_caps_mode_gen) {
		return;
	}
	c->dp_caps_mode_index = idx;
	c->dp_caps_mode_gen = gen;
	const bool tol =
	    xrt_display_processor_vk_tolerates_resample((struct xrt_display_processor_vk *)c->display_processor);
	if (tol == c->dp_tolerates_resample) {
		return;
	}
	U_LOG_I("1:1 gate: rendering mode %u — the display processor's output %s a resample now; re-evaluating",
	        idx, tol ? "tolerates" : "does NOT tolerate");
	c->dp_tolerates_resample = tol;
	c->x11_1to1_evaluated = false;
}

static void
vk_x11_update_not_1to1(struct comp_vk_native_compositor *c)
{
	// Not evaluated until the system info has arrived; then exactly once.
	if (c->x11_1to1_evaluated || !c->sys_info_set) {
		return;
	}
	// Multi-screen M2: the verdict depends on the DP's resample tolerance, so
	// wait until this compositor has tried to create its DP (it is made
	// lazily); a failed create evaluates with "needs 1:1".
	if (c->display_processor == NULL && c->dp_factory_available && !c->dp_create_attempted) {
		return;
	}
	// One-shot per tolerance: vk_dp_refresh_resample_caps re-arms it when a
	// mode switch changes the DP's answer.
	c->x11_1to1_evaluated = true;
#ifdef DXR_HAVE_DIRECT_SCANOUT
	// A leased connector is scanned out by us, not composited: no resample.
	if (c->direct_window != NULL) {
		return;
	}
#endif

	uint32_t panel_px_w = 0, panel_px_h = 0;
	{
		int32_t ignored_left = 0, ignored_top = 0;
		if (!(vk_dp_has_any(c) &&
		      vk_dp_display_pixel_info(c, &panel_px_w, &panel_px_h, &ignored_left, &ignored_top) &&
		      panel_px_w > 0 && panel_px_h > 0)) {
			panel_px_w = c->sys_info.display_pixel_width;
			panel_px_h = c->sys_info.display_pixel_height;
		}
	}

	const struct xrt_system_compositor_info *si = &c->sys_info;
	const uint32_t dev_w = si->display_desktop_native_width;
	const uint32_t dev_h = si->display_desktop_native_height;
	const uint32_t x11_w = si->display_desktop_width;
	const uint32_t x11_h = si->display_desktop_height;

	// Positive evidence only. The resolved monitor must BE the panel by its
	// hardware mode, and that mode must be known.
	const bool panel_identified = panel_px_w > 0 && panel_px_h > 0 && dev_w == panel_px_w && dev_h == panel_px_h;
	if (!panel_identified || x11_w == 0 || x11_h == 0) {
		return;
	}
	if (x11_w == dev_w && x11_h == dev_h) {
		U_LOG_I(
		    "X11 1:1 gate: the panel '%s' is %ux%u in the X root = its %ux%u device mode — X11 pixels "
		    "are device pixels there, weaving as before. (#1831)",
		    si->display_device_name, x11_w, x11_h, dev_w, dev_h);
		return;
	}

	/*
	 * Multi-screen M2: the gate protects a weave that a resample destroys.
	 * A DP whose output survives one (sim_display anaglyph/SBS/blend —
	 * XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE) keeps weaving: there is no
	 * interlace to lose, and degrading it would hide the very 3D a scaled
	 * dev box can show. Every other DP — every lenticular weave — degrades as
	 * before (an absent or silent caps slot reads as "needs 1:1").
	 */
	if (c->display_processor != NULL && c->dp_tolerates_resample) {
		U_LOG_W("X11 1:1 gate: the panel '%s' is resampled (%ux%u in the X root, %ux%u device px), but this "
		        "display processor's output tolerates a resample — weaving%s. (#1831, multi-screen M2)",
		        si->display_device_name, x11_w, x11_h, dev_w, dev_h,
		        c->linux_surface_not_1to1 ? " again (the mode switched to one that does)" : " anyway");
		vk_linux_apply_not_1to1(c, false);
		return;
	}
	if (c->linux_surface_not_1to1) {
		return; // already presenting 2D for this reason
	}

	char scale_str[48] = "";
	if (si->display_desktop_scale > 0.0f) {
		(void)snprintf(scale_str, sizeof(scale_str), " at %.0f%% scale",
		               (double)si->display_desktop_scale * 100.0);
	}
	U_LOG_W(
	    "NOT_1TO1 (X11): presenting 2D (no weave) — this X11 window is on the 3D panel '%s' (%ux%u device "
	    "px%s), which the X server exposes as %ux%u: the display server resamples X11 windows there by "
	    "%.4f, and a resampled weave is a uniform double image. X11 apps cannot be presented 1:1 on an "
	    "output whose scale differs from the X screen's integer scale; run the app natively on Wayland "
	    "to get 3D at this scale. (#1831)",
	    si->display_device_name, dev_w, dev_h, scale_str, x11_w, x11_h, (double)dev_w / (double)x11_w);
	vk_linux_apply_not_1to1(c, true);
}
#endif // XRT_OS_LINUX_DESKTOP

// Per-frame effective CONTENT layout (#542) — same policy as the D3D11/D3D12/
// GL legs: the content recipe is the ACTIVE MODE's, submissions are clamped
// to it (always-stereo apps submit identical views in a mono mode; zone
// layers carry zone-sized imageRects). The hardware weave-state never clamps
// content — divergence is the hardware-state override
// (xrRequestDisplayModeDXR), under which this layout keeps following the
// mode and the DP keeps weaving.
#if !defined(XRT_OS_ANDROID) && (defined(XRT_OS_WINDOWS) || defined(__APPLE__) || defined(XRT_OS_LINUX_DESKTOP))
/*!
 * One line, on change only, that shows how a handle app's tiles were sized and
 * what the app actually submitted into them: canvas (window, buffer px) x the
 * mode's per-view scale = the tile the compositor crops and the DP weaves, next
 * to the first projection view's submitted rect. A submitted rect smaller than
 * the tile is upscaled by the compose pass — the signature of an app that sized
 * its eyes from a different (e.g. logical) window size than the one it declared.
 * Lifecycle only (a resize or a mode switch), so WARN is acceptable.
 */
static void
vk_log_view_dims_on_change(struct comp_vk_native_compositor *c,
                           const struct xrt_rendering_mode *mode,
                           uint32_t view_w,
                           uint32_t view_h)
{
	uint32_t sub_w = 0, sub_h = 0;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const struct xrt_layer_data *d = &c->layer_accum.layers[i].data;
		if (d->type == XRT_LAYER_PROJECTION || d->type == XRT_LAYER_PROJECTION_DEPTH) {
			sub_w = (uint32_t)d->proj.v[0].sub.rect.extent.w;
			sub_h = (uint32_t)d->proj.v[0].sub.rect.extent.h;
			break;
		}
	}
	// Multi-screen M3: under per-segment views each view covers only its
	// segment's part of a tile (the mosaic), so a submission narrower than the
	// tile is the layout, not an upscale.
	uint32_t segments = 0;
#ifdef VK_NATIVE_HAVE_SEGMENTS
	os_mutex_lock(&c->seg_pub_mutex);
	segments = c->seg_route.count;
	os_mutex_unlock(&c->seg_pub_mutex);
#endif
	const uint32_t now[7] = {
	    c->settings.preferred.width, c->settings.preferred.height, view_w, view_h, sub_w, sub_h, segments};
	if (memcmp(now, c->view_dims_logged, sizeof(now)) == 0) {
		return;
	}
	memcpy(c->view_dims_logged, now, sizeof(now));
	if (segments > 0) {
		U_LOG_W(
		    "VIEW_DIMS: canvas %ux%u x mode scale %.3fx%.3f -> tile %ux%u; mosaic: %u segment(s), view 0 "
		    "submits %ux%u into its segment of the tile (per-segment views, not an upscale)",
		    now[0], now[1], (double)mode->view_scale_x, (double)mode->view_scale_y, view_w, view_h, segments,
		    sub_w, sub_h);
		return;
	}
	const bool upscaled = sub_w > 0 && sub_h > 0 && (sub_w < view_w || sub_h < view_h);
	U_LOG_W("VIEW_DIMS: canvas %ux%u x mode scale %.3fx%.3f -> tile %ux%u; app submits %ux%u per view%s", now[0],
	        now[1], (double)mode->view_scale_x, (double)mode->view_scale_y, view_w, view_h, sub_w, sub_h,
	        upscaled ? " — SMALLER than the tile, so the compose pass upscales it" : "");
}
#endif

#ifdef VK_NATIVE_HAVE_SEGMENTS
static void
vk_route_effective_layout(struct comp_vk_native_compositor *c, uint32_t layer_view_count);
#endif

static void
vk_compute_effective_layout(struct comp_vk_native_compositor *c)
{
	// Multi-screen M3: no per-segment routing unless set at the end below.
	c->eff_layout.route_count = 0;

	uint32_t mode_cols = 1, mode_rows = 1;
	uint32_t view_w = 0, view_h = 0;
	comp_vk_native_renderer_get_tile_layout(c->renderer, &mode_cols, &mode_rows);
	comp_vk_native_renderer_get_view_dimensions(c->renderer, &view_w, &view_h);
	if (mode_cols == 0) mode_cols = 1;
	if (mode_rows == 0) mode_rows = 1;
	uint32_t mode_tiles = mode_cols * mode_rows;

#ifdef XRT_OS_ANDROID
	/*
	 * #1367/#1277 content half of detect-and-degrade: a scaled container
	 * collapses the frame to TILE 0 — a 1x1 grid one view wide, not the
	 * mono-submission shape below. The difference matters: the `views == 1`
	 * branch means "the app painted one view across the whole content
	 * region", so it stretches tile 0 over `cols * tile_w`. Here the app is
	 * still painting a full stereo pair at view_w x view_h, and we are
	 * dropping the right one, so the tile keeps its own width. The DP then
	 * receives tc=tr=1 and takes its existing mono passthrough — no weave,
	 * correct 2D, same code path as any mono mode.
	 */
	if (c->android_container_scaled && view_w > 0 && view_h > 0) {
		c->eff_layout.views = 1;
		c->eff_layout.cols = 1;
		c->eff_layout.rows = 1;
		c->eff_layout.tile_w = view_w;
		c->eff_layout.tile_h = view_h;
		return;
	}
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	// #1595 content half, identical in shape to the Android one above: a
	// session that cannot be 1:1 collapses to TILE 0 — still a full stereo
	// pair painted at view_w x view_h, with the right view dropped, so the
	// tile keeps its own width and the DP takes its mono passthrough.
	// Auto-2D on a flat stereo submission takes the same collapse: every view
	// is the same image, so tile 0 IS the picture, painted over the output by
	// the DP's mono passthrough with no weave.
	if (vk_linux_collapsed_2d(c) && view_w > 0 && view_h > 0) {
		c->eff_layout.views = 1;
		c->eff_layout.cols = 1;
		c->eff_layout.rows = 1;
		c->eff_layout.tile_w = view_w;
		c->eff_layout.tile_h = view_h;
		return;
	}
#endif

	uint32_t views = mode_tiles;
	uint32_t proj_layer_views = 0; // M3: the projection layer's full view count (0 = none)
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_PROJECTION ||
		    c->layer_accum.layers[i].data.type == XRT_LAYER_PROJECTION_DEPTH ||
		    c->layer_accum.layers[i].data.type == XRT_LAYER_ZONE_3D) {
			views = c->layer_accum.layers[i].data.view_count;
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				proj_layer_views = views;
			}
			break;
		}
	}
	if (views == 0) {
		views = 1;
	}
	if (views > mode_tiles) {
		views = mode_tiles;
	}
	if (views > XRT_MAX_VIEWS) {
		views = XRT_MAX_VIEWS;
	}

	c->eff_layout.views = views;
	if (views == 1) {
		c->eff_layout.cols = 1;
		c->eff_layout.rows = 1;
		c->eff_layout.tile_w = mode_cols * view_w;
		c->eff_layout.tile_h = mode_rows * view_h;
	} else {
		c->eff_layout.cols = mode_cols;
		c->eff_layout.rows = mode_rows;
		c->eff_layout.tile_w = view_w;
		c->eff_layout.tile_h = view_h;
	}
#ifdef VK_NATIVE_HAVE_SEGMENTS
	if (proj_layer_views > 0) {
		vk_route_effective_layout(c, proj_layer_views);
	}
#else
	(void)proj_layer_views;
#endif
}

/*!
 * #837 frame-stage accumulator. File-scope rather than a function-local
 * static because both the app frame and the repaint replay record into it
 * through the shared weave function below.
 */
static struct vk_frame_timing s_ftiming = {0};

/*!
 * The canvas sub-rect this compositor hands `xrt_display_processor_process_atlas`,
 * window-relative — the ONE place that answers "what region will the DP write".
 *
 * Units, because this is the parameter people get wrong: the offset is in the
 * DP TARGET's own pixels (`xrt_display_processor::process_atlas` doc: "canvas
 * left edge in window client-area pixels"), NOT panel-relative. The window's
 * position on the panel is a separate feed — `set_present_origin` /
 * `set_window_screen_rect` — and the DP ADDS the two (`phase = present_origin +
 * canvas_offset`, see xrt_display_processor_vk.h and
 * `comp_bg2d_backdrop_source_rect`). Putting the panel origin here would
 * double-count it in the weave phase.
 *
 * So the offset is always (0,0): one compositor instance weaves one window, and
 * a zones frame is not an exception (each zone rect is its own canvas and drives
 * the lens mask, while the weave output rect stays the full client window — the
 * same rule `vk_effective_canvas` encodes for the view dims). The out-of-process
 * `comp_multi` path differs: it passes the frame's zone-3D rect down and the DP
 * confines the weave to it.
 *
 * The SIZE, though, used to be a hardcoded 0 as well, and that was a real hole.
 * A zero extent is the ABI's "fills the full target" sentinel, which is true
 * only while the target IS the window. On the shared-texture path it is not: the
 * shared image is worst-case display-sized (ADR-010) while the app blits back
 * only its client rect, so "fill the target" told the DP to weave across a region
 * the app never shows. Nobody noticed because the two in-tree DPs that see this
 * value both discard it — sim_display ignores the canvas entirely, and the
 * Windows shared-texture path had the vendor weaver deriving geometry from the
 * HWND instead — and the one instrument that would have shown it, the
 * `SIM_DISPLAY_STRICT_PANEL` audit, prints exactly what it is handed: `canvas
 * offset (0,0) size 0x0` on every vk_native frame, panel-sized or windowed.
 *
 * Reporting the real client size costs nothing (it is cached by
 * @ref vk_update_present_origin, which every weave site already calls one line
 * earlier) and is a no-op wherever target == window, because an explicit
 * full-target rect and the zero sentinel mean the same thing to every consumer
 * — including `comp_bg2d_backdrop_source_rect`, whose degenerate branch and
 * arithmetic branch agree exactly in that case.
 *
 * It exists as a function, and is read by the `process_atlas` call sites rather
 * than open-coded there, because the compose-under backdrop must be cut to
 * exactly this region: when the two disagree the backdrop is stretched by
 * `target_h / canvas_h` (#1101). One authority, no per-call-site math.
 */
static struct xrt_rect
vk_dp_canvas_rect(struct comp_vk_native_compositor *c)
{
	struct xrt_rect r = {0};
	if (c == NULL || !c->have_last_window_size) {
		// No live window metrics (headless, or a DP that reports no display
		// info): the zero sentinel is the honest answer — "whatever the
		// target is". Byte-for-byte the pre-fix behaviour.
		return r;
	}
	r.extent.w = (int)c->last_window_px_w;
	r.extent.h = (int)c->last_window_px_h;

	// Clamp to the live swapchain target. A window that has just grown reports
	// its new client size here one or more frames before the swapchain is
	// recreated at that size, and a canvas larger than the framebuffer is not a
	// rect any weaver can honour. No clamp when there is no swapchain target
	// (shared-texture mode), where the client rect IS the answer.
	//
	// ADR-060 (#2721): under a texture target binding the canvas is the target
	// rect (0,0,w,h) in the shared texture, already clamped to it by the
	// resolve; a swapchain made on the anchor window says nothing about it.
	bool clamp_to_target = c->target != NULL;
#ifdef XRT_OS_WINDOWS
	clamp_to_target = clamp_to_target && !vk_tt_bound(c);
#endif
	if (clamp_to_target) {
		uint32_t tw = 0, th = 0;
		comp_vk_native_target_get_dimensions(c->target, &tw, &th);
		if (tw > 0 && r.extent.w > (int)tw) {
			r.extent.w = (int)tw;
		}
		if (th > 0 && r.extent.h > (int)th) {
			r.extent.h = (int)th;
		}
	}
	return r;
}

//! #2671: the session's window is hidden (Windows, desktop Linux X11, macOS trackers).
static inline bool
vk_window_hidden(const struct comp_vk_native_compositor *c)
{
	return c->window_hidden;
}

/*!
 * #833 / #2708 — does the Local2D/zones composite flatten (emit α=1) instead
 * of emitting premultiplied alpha for the window system to blend?
 *
 * Yes on a transparent session whose present is opaque: DXR_PRESENT_OPAQUE,
 * or (#2708) a transparent request that fell back to an OPAQUE swapchain
 * because the driver offers no transparent compositeAlpha and the DComp
 * bridge could not engage. Emitting alpha there is wrong twice over: nobody
 * blends it, and the zones blend's M-gated weave leaves the 2D bubble's α=0
 * corners as a black rectangle. The bridge's CPU-readback route presents
 * true alpha, so the bubble keeps its alpha shape there.
 */
static bool
vk_composite_flattens(struct comp_vk_native_compositor *c)
{
	if (!c->transparent_background) {
		return false;
	}
	if (debug_get_bool_option_present_opaque()) {
		return true;
	}
	return c->target != NULL && !comp_vk_native_target_presents_alpha(c->target);
}

#ifdef VK_NATIVE_HAVE_SEGMENTS
/*!
 * #2247: the session's DP weaves the primary screen, so its lens wish is the
 * session's mode while the window covers the primary and 2D once the window
 * has been off it for the hand-off's 0.5 s dwell
 * (comp_vk_native_segments_primary_covered); covered again, the session's mode
 * is re-sent at once. Sends @p dp that wish on a coverage edge, or always with
 * @p force (a freshly swapped-in DP). Not while the desktop-Linux NOT_1TO1
 * hold keeps the panel 2D: its release asks for the session's choice through
 * vk_dp_request_display_mode, which applies the same gate. One WARN per edge.
 * Weave thread.
 */
static void
vk_seg_primary_lens(struct comp_vk_native_compositor *c, struct xrt_display_processor *dp, bool force)
{
	if (dp == NULL) {
		return;
	}
	const bool uncovered = !comp_vk_native_segments_primary_covered(c->segments);
	const bool edge = uncovered != c->seg_primary_uncovered;
	if (!edge && !force) {
		return;
	}
	c->seg_primary_uncovered = uncovered;
	// #2671: and 2D while the window is hidden; the visibility callback restores it.
	const bool want = c->hardware_display_3d && !uncovered && !vk_window_hidden(c);
#ifdef XRT_OS_LINUX_DESKTOP
	const bool held = c->display_mode_hold.held;
#else
	const bool held = false;
#endif
	if (!held) {
		(void)xrt_display_processor_request_display_mode(dp, want);
	}
	if (edge) {
		U_LOG_W("segments: the window %s the primary screen%s — its lens wish %s (#2247)%s",
		        uncovered ? "has been off" : "is back on", uncovered ? " for 0.5 s" : "", want ? "3D" : "2D",
		        held ? " — held 2D (NOT_1TO1) for now" : "");
	}
}

#ifdef XRT_OS_WINDOWS
/*!
 * ADR-047 Amendment 2 hook (multi-screen M6, Vulkan): install @p dp as the
 * session's primary DP (weave thread, c->mutex held) and return the previous
 * one, which the segment manager RETIRES (deferred past any in-flight fill).
 * Re-sends the session-level state a new DP has not seen; the per-frame inputs
 * of the weave in progress are replayed at the weave site.
 */
static struct xrt_display_processor *
vk_segments_swap_primary_cb(void *userdata, struct xrt_display_processor *dp)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)userdata;
	os_mutex_lock(&c->dp_swap_mutex);
	struct xrt_display_processor *old = c->display_processor;
	c->display_processor = dp;
	os_mutex_unlock(&c->dp_swap_mutex);
	// #1484: a fresh DP's colour state is unknown; the weave site re-asserts it.
	c->dp_atlas_encoding_latched = -1;
	// #2340: and it has not been asked about PQ.
	c->pq_dp_asked = NULL;
	c->pq_atlas_now = false;
	if (dp != NULL) {
		struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)dp;
		c->dp_tolerates_resample = xrt_display_processor_vk_tolerates_resample(vdp);
		xrt_display_processor_vk_set_transparent_background(vdp, c->transparent_background, false);
		xrt_display_processor_vk_set_shared_texture_present(vdp, c->has_shared_texture);
		// #2247: the session's mode, but not on a primary screen the window left.
		vk_seg_primary_lens(c, dp, true);
		if (c->eye_tracking_mode_set) {
			xrt_display_processor_set_eye_tracking_mode(dp, c->eye_tracking_mode);
		}
	}
	// A zone mask published to the old DP goes with it; the next publish
	// starts fresh instead of clearing a mask the new DP never saw.
	c->zone_published = false;
	return old;
}

/*!
 * ADR-047 Amendment 2 hook: bracket a hand-off. The snap target is detached
 * before any DP holding the window is retired and re-armed on the DP holding
 * it after (NULL = the session's primary DP).
 */
static void
vk_segments_hwnd_bracket_cb(void *userdata, bool begin, struct xrt_display_processor *hwnd_dp)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)userdata;
	os_mutex_lock(&c->dp_swap_mutex);
	c->snap_dp = begin ? NULL : hwnd_dp;
	os_mutex_unlock(&c->dp_swap_mutex);
}

/*!
 * #2405: drag phase-snap provider for the runtime-owned window (hosted), the
 * Vulkan twin of the D3D11 compositor's: the same DP choice as
 * comp_vk_native_compositor_snap_window_rect's Windows branch. Runs on the
 * window thread, so it only TRIES dp_swap_mutex — a drag step that coincides
 * with a primary swap goes unsnapped rather than waiting on the window thread.
 */
static bool
vk_own_window_snap_cb(void *userdata,
                      int32_t origin_x,
                      int32_t origin_y,
                      int32_t target_x,
                      int32_t target_y,
                      int32_t *out_x,
                      int32_t *out_y)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)userdata;
	if (c == NULL || os_mutex_trylock(&c->dp_swap_mutex) != 0) {
		return false;
	}
	struct xrt_display_processor *sdp = c->snap_dp != NULL ? c->snap_dp : c->display_processor;
	const bool ok = sdp != NULL && xrt_display_processor_vk_snap_window_rect((struct xrt_display_processor_vk *)sdp,
	                                                                         origin_x, origin_y, target_x, target_y,
	                                                                         out_x, out_y);
	os_mutex_unlock(&c->dp_swap_mutex);
	return ok;
}
#endif // XRT_OS_WINDOWS

/*!
 * Multi-screen M2: does THIS weave take the per-screen segment path?
 *
 * Runs the segment manager's metric update (segment table + DP lifecycle)
 * and answers true only when the window covers a screen other than the
 * primary one. Everything that cannot be segmented today answers false and
 * keeps the shipped single-DP path, byte for byte:
 *
 * - native Wayland the window cannot be placed against the screens for: the
 *   geometry service reports a rect relative to the window's own monitor, in
 *   that monitor's device px, not a desktop rect. The screens are placed in
 *   the window's frame instead (@ref vk_wl_seg_place, the service weave
 *   engine's projection); placed, the window is segmented like an X11 one
 *   (each screen's part by its own DP, the 1:1 rule per DP —
 *   comp_segments_surface_hold); not placed, the single-DP path with the
 *   #1595 hold and the #1654 off-panel bands;
 * - Windows under the #918 split (the weave is the split's D3D11 one, which
 *   segments with the D3D11 manager inside hub_d3d11/comp_hub_d3d11.cpp — here
 *   display_processor is NULL);
 * - zero-copy (no compositor-owned atlas to crop per segment);
 * - a self-submitting DP or one with no render pass (the split path records
 *   every segment DP into our command buffer, sharing our framebuffer);
 * - no screens handed over, one screen, a pinned session, mixed vendors.
 *
 * #2218: @p out_would_split is answered on EVERY weave the manager exists for
 * — before and independently of zero-copy / the DP's submission mode — so the
 * compose step can withhold zero-copy for a window off the primary screen.
 * Only the split itself still needs an atlas that is ours to crop.
 */
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
/*!
 * Native Wayland: place the screen list and the window in the window's own
 * pixel frame (comp_weave_screens_project_monitor_relative — the projection
 * the service weave engine uses for a present-owner, fed from wl_geom's
 * monitor-relative rect + logical origins), into @ref seg_wl_next, and the
 * window's rect in that frame into @ref seg_window.
 *
 * The screen list's rects are X11 (XWayland root) px, which on a mixed-scale
 * desktop are neither device px nor one grid with the window's monitor-
 * relative device rect. Each screen is placed by its stage (logical) origin,
 * derived from its X11 rect, device mode and scale by the same rules the
 * panel's own phase uses (u_weave_present_origin.h), so a screen at the
 * window's scale lands exactly where the geometry service says the window's
 * monitor is — the placement is refused unless exactly one screen does.
 *
 * Never touches the drop-time snap (the PHASE consumer stays refused off the
 * panel, #1654); a straddle's panel phase is @ref vk_wl_seg_after_update's.
 * One WARN per outcome change.
 *
 * @return true when placed.
 */
//! Change-only WARN for @ref vk_wl_seg_after_update's panel phase.
static void
vk_wl_seg_phase_log(struct comp_vk_native_compositor *c, bool phased, int32_t x, int32_t y)
{
	if (phased == c->seg_wl_primary_phased) {
		return;
	}
	c->seg_wl_primary_phased = phased;
	if (phased) {
		U_LOG_W(
		    "segments (Wayland): window mostly off the panel but on it in part — the panel's DP phased from "
		    "its segment's present origin (%d,%d) in the window's frame (#2218 item 6)",
		    x, y);
	} else {
		U_LOG_W(
		    "segments (Wayland): the panel's DP is no longer phased from its segment (window on the "
		    "panel, wholly off it, or its part there is flat)");
	}
}

static bool
vk_wl_seg_place(struct comp_vk_native_compositor *c)
{
	if (c->wl_geom == NULL || c->seg_screens == NULL) {
		return false;
	}
	if (c->seg_wl_next == NULL) {
		c->seg_wl_next = U_TYPED_CALLOC(struct xrt_screen_list);
		if (c->seg_wl_next == NULL) {
			return false;
		}
	}
	struct comp_vk_native_wl_window_rect wr = {0};
	enum comp_weave_monitor_match r = COMP_WEAVE_MONITOR_NO_WINDOW;
	struct comp_seg_rect win = {0};
	uint32_t mon = UINT32_MAX;
	if (comp_vk_native_wl_geom_get_window_rect(c->wl_geom, &wr)) {
		// The frame the segments are cut in is the BUFFER's, not the window's
		// monitor's. The geometry service speaks the device px of the window's
		// own monitor, but the app sizes its buffer for the compositor's
		// preferred surface scale, which is the HIGHEST scale among the
		// outputs the surface touches: a 1152x648-logical window whose monitor
		// is a 1.6667 laptop is 1920x1080 there, and the moment it touches a
		// 2.0 panel its buffer is 2304x1296 — 1:1 on the panel, resampled on
		// the laptop. Cutting that buffer with the monitor-px rect put the
		// seam 1.2x too far left and drew a 1920x1080 canvas in the corner of
		// a 2304x1296 target. So rescale the service's rect by buffer/content.
		uint32_t buf_w = 0, buf_h = 0;
		if (c->target != NULL) {
			comp_vk_native_target_get_dimensions(c->target, &buf_w, &buf_h);
		}
		struct comp_weave_monitor_window mw = {
		    .left_px = wr.left_px,
		    .top_px = wr.top_px,
		    .w = wr.width_px,
		    .h = wr.height_px,
		    .monitor_w = wr.monitor_width_px,
		    .monitor_h = wr.monitor_height_px,
		    .content_logical_x = wr.content_logical_x,
		    .content_logical_y = wr.content_logical_y,
		    .mon_logical_x = wr.mon_logical_x,
		    .mon_logical_y = wr.mon_logical_y,
		    .scale = wr.scale,
		};
		comp_weave_monitor_window_to_buffer(&mw, buf_w, buf_h);
		r = comp_weave_screens_project_monitor_relative(c->seg_screens, &mw, c->seg_wl_next, &win, &mon);
	}
	// Lifecycle only: the window changed monitor, or the placement started or
	// stopped working. No window at all (unmapped, no geometry service) stays
	// quiet until something was logged — wl_geom says so itself, once.
	if ((int)r != c->seg_wl_logged_result || mon != c->seg_wl_logged_monitor) {
		const bool was_logged = c->seg_wl_logged_result >= 0;
		c->seg_wl_logged_result = (int)r;
		c->seg_wl_logged_monitor = mon;
		if (r == COMP_WEAVE_MONITOR_OK) {
			const struct xrt_screen *s = &c->seg_screens->screens[mon];
			U_LOG_W(
			    "segments (Wayland): window %d,%d %ux%u (monitor %ux%u, scale %.4f) placed on screen "
			    "0x%016llx ('%s') — screens projected into the window's frame (ADR-047, #1596)",
			    win.x, win.y, win.w, win.h, wr.monitor_width_px, wr.monitor_height_px, (double)wr.scale,
			    (unsigned long long)s->id, s->device_name);
		} else if (r != COMP_WEAVE_MONITOR_NO_WINDOW || was_logged) {
			U_LOG_W(
			    "segments (Wayland): cannot place the window against the screens — %s (monitor %ux%u at "
			    "logical %d,%d, scale %.4f); views keep the session display's eyes and the panel-centred "
			    "projection (#1654)",
			    comp_weave_monitor_match_str(r), wr.monitor_width_px, wr.monitor_height_px,
			    wr.mon_logical_x, wr.mon_logical_y, (double)wr.scale);
		}
	}
	if (r != COMP_WEAVE_MONITOR_OK) {
		return false;
	}
	c->seg_window = win;
	c->have_seg_window = true;
	// The canvas follows the window OFF the panel too: vk_update_present_origin
	// caches the client size only from panel-scoped metrics, which are refused
	// off the panel (#1654), so a window that never reached the panel had no
	// canvas at all, and one that left it kept its size from there. Off the
	// panel the canvas is the placed window — the buffer the segments are cut
	// from. ON the panel that read stays the only source, unchanged: the
	// canvas there feeds the panel-scoped projection, in the panel's own px.
	if ((c->seg_screens->screens[mon].flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) == 0) {
		c->last_window_px_w = win.w;
		c->last_window_px_h = win.h;
		c->have_last_window_size = true;
	}
	return true;
}

/*!
 * Native Wayland, after the manager's update of a weave that can weave per
 * screen:
 *
 * - Record what the 1:1 hold (@ref vk_linux_update_surface_not_1to1) needs
 *   about the window's OWN monitor: is it the primary screen, and what does
 *   its segment DP say about a resample (comp_segments_surface_hold).
 * - A straddling window whose own monitor is NOT the panel has no phase from
 *   @ref vk_update_present_origin (that consumer is refused off the panel,
 *   #1654). Phase the panel's DP from the panel segment's present origin in
 *   the projected frame instead — the window's origin relative to the panel,
 *   in the window's device px: the service weave engine's panel-relative
 *   origin (weave_feed_dp_geometry). Only where the panel is 1:1 for the
 *   window (elsewhere its part is flat, segment record) and never while the
 *   frame is collapsed to 2D. On the panel nothing changes (drag snap, MOVE
 *   SYNC, #1596).
 */
static void
vk_wl_seg_after_update(struct comp_vk_native_compositor *c, bool split, const struct comp_seg_rect *canvas)
{
	c->seg_wl_win_on_primary = true;
	c->seg_wl_win_dp = COMP_SEG_DP_RESAMPLE_UNKNOWN;
	const struct comp_segment_table *t = comp_vk_native_segments_get_table(c->segments);
	const uint32_t mon = c->seg_wl_logged_monitor;
	if (!split || t == NULL || c->seg_screens == NULL || mon >= c->seg_screens->count) {
		vk_wl_seg_phase_log(c, false, 0, 0);
		return;
	}
	const uint64_t mon_id = c->seg_screens->screens[mon].id;
	const struct comp_segment *primary = NULL;
	for (uint32_t k = 0; k < t->count; k++) {
		if (t->seg[k].is_primary) {
			primary = &t->seg[k];
		}
		if (t->seg[k].screen_id == mon_id) {
			c->seg_wl_win_on_primary = t->seg[k].is_primary;
		}
	}
	if (!c->seg_wl_win_on_primary) {
		struct xrt_segment_metrics m;
		if (comp_vk_native_segments_get_metrics(c->segments, &c->seg_window, canvas, true, &m)) {
			for (uint32_t k = 0; k < m.count; k++) {
				if (m.seg[k].screen_id == mon_id && m.seg[k].has_dp) {
					c->seg_wl_win_dp = m.seg[k].tolerates_resample
					                       ? COMP_SEG_DP_RESAMPLE_TOLERATES
					                       : COMP_SEG_DP_RESAMPLE_NEEDS_1TO1;
				}
			}
		}
	}
	const bool phase = !c->seg_wl_win_on_primary && primary != NULL && primary->screen_1to1 != COMP_SEG_1TO1_NO &&
	                   !vk_linux_collapsed_2d(c);
	if (phase) {
		xrt_display_processor_vk_set_present_origin((struct xrt_display_processor_vk *)c->display_processor,
		                                            primary->present_origin_x, primary->present_origin_y);
	}
	vk_wl_seg_phase_log(c, phase, phase ? primary->present_origin_x : 0, phase ? primary->present_origin_y : 0);
}
#endif

static bool
vk_segments_frame_update_split(struct comp_vk_native_compositor *c,
                               const struct xrt_rect *dp_canvas,
                               bool zero_copy,
                               bool dp_self_submits,
                               VkRenderPass dp_render_pass,
                               bool *out_would_split)
{
	*out_would_split = false;
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	// Re-established below only when this weave can weave per screen.
	c->seg_wl_weave_ready = false;
#endif
	if (c->seg_screens == NULL || c->display_processor == NULL || c->cmd_pool == VK_NULL_HANDLE) {
		return false;
	}
	bool wl = false;
#ifdef XRT_HAVE_WAYLAND
	if (c->use_wayland) {
#ifdef DXR_HAVE_WL_GEOM
		wl = true;
		if (!vk_wl_seg_place(c)) {
			// Not placed: no table at all (a stale one would keep framing
			// views for a screen the window may have left) — the
			// single-screen path, exactly as before.
			c->have_seg_window = false;
			if (c->segments != NULL) {
				c->seg_rebuild = true;
			}
		}
#else
		return false;
#endif
	}
#endif
	if (!c->have_seg_window && !(wl && c->seg_rebuild)) {
		return false;
	}
	// A new screen list (set_screens) rebuilds the manager — but never under
	// a parked fill, whose command buffer may still use its DPs and images.
	if (c->seg_rebuild && !c->fill_parked) {
		os_mutex_lock(&c->seg_pub_mutex); // the app thread reads c->segments (M3)
		// The home gone from the new list, the window stays with a ready
		// screen instead (ADR-047 A8, #2305; Windows, hooks set).
		comp_vk_native_segments_destroy_for_rebuild(&c->segments, c->seg_screens);
		memset(&c->seg_pub, 0, sizeof(c->seg_pub));
		os_mutex_unlock(&c->seg_pub_mutex);
		c->seg_rebuild = false;
	}
	if (c->segments != NULL && c->seg_rebuild) {
		return false; // old manager, new list: sit this frame out
	}
	if (!c->have_seg_window) {
		return false;
	}
	if (c->segments == NULL) {
		struct comp_vk_native_segments *segs =
		    comp_vk_native_segments_create(&c->vk, c->cmd_pool, c->repaint_queue);
		if (segs == NULL) {
			return false;
		}
#ifdef XRT_OS_WINDOWS
		// ADR-047 Amendment 2: the window follows the majority screen —
		// sessions with a real window only (a shared-texture session's app
		// HWND is a position anchor, #696).
		if (c->hwnd != NULL && !c->has_shared_texture) {
			struct comp_vk_native_segments_hwnd_hooks hooks = {
			    .hwnd = c->hwnd,
			    .userdata = c,
			    .swap_primary = vk_segments_swap_primary_cb,
			    .bracket = vk_segments_hwnd_bracket_cb,
			    .away = &c->seg_away,
			};
			comp_vk_native_segments_set_hwnd_hooks(segs, &hooks);
		}
#endif
		comp_vk_native_segments_set_screens(segs, c->seg_screens, c->seg_sys_info, c->seg_pinned_display_id);
		os_mutex_lock(&c->seg_pub_mutex);
		c->segments = segs;
		os_mutex_unlock(&c->seg_pub_mutex);
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
		// A new manager holds the list's X11 rects: re-apply the projection.
		free(c->seg_wl_proj);
		c->seg_wl_proj = NULL;
#endif
	}
	if (!comp_vk_native_segments_enabled(c->segments)) {
		return false;
	}
	struct comp_seg_rect canvas = {
	    dp_canvas->offset.w,
	    dp_canvas->offset.h,
	    (uint32_t)(dp_canvas->extent.w > 0 ? dp_canvas->extent.w : 0),
	    (uint32_t)(dp_canvas->extent.h > 0 ? dp_canvas->extent.h : 0),
	};
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	if (wl) {
		/*
		 * The manager takes the screens in the window's frame (its DPs and
		 * screen bindings untouched — a projection change is a geometry
		 * change, comp_weave_screens_compare), the frame the service weave
		 * engine places a present-owner in (weave_segs_update).
		 */
		if (c->seg_wl_proj == NULL ||
		    comp_weave_screens_compare(c->seg_wl_proj, c->seg_wl_next) != COMP_WEAVE_SCREENS_SAME) {
			if (!comp_vk_native_segments_set_screen_geometry(c->segments, c->seg_wl_next)) {
				return false; // cannot happen (same list, same filter)
			}
			if (c->seg_wl_proj == NULL) {
				c->seg_wl_proj = U_TYPED_CALLOC(struct xrt_screen_list);
			}
			if (c->seg_wl_proj != NULL) {
				*c->seg_wl_proj = *c->seg_wl_next;
			}
		}
		if (dp_self_submits || dp_render_pass == VK_NULL_HANDLE) {
			/*
			 * A DP the split cannot record around (the same exclusion the
			 * X11 path makes below): views only, as before per-screen
			 * weaving. The table and the DP lifecycle still run, so a
			 * window wholly on another screen takes that screen's eyes;
			 * the segment DPs stay 2D and never weave; the frame keeps the
			 * single-DP path with the #1595 hold and the #1654 bands.
			 */
			(void)comp_vk_native_segments_update(
			    c->segments, &c->seg_window, &canvas, (int32_t)VK_FORMAT_B8G8R8A8_UNORM, !c->fill_parked,
			    (c->xdev != NULL && c->xdev->hmd != NULL) ? c->xdev->hmd->active_rendering_mode_index : 0);
			comp_vk_native_segments_set_display_mode(c->segments, false);
			return false;
		}
		c->seg_wl_weave_ready = true;
	}
#else
	(void)wl;
#endif
	*out_would_split = comp_vk_native_segments_would_split(c->segments, &c->seg_window, &canvas);
	if (zero_copy || dp_self_submits || dp_render_pass == VK_NULL_HANDLE) {
		return false;
	}
	const bool split = comp_vk_native_segments_update(
	    c->segments, &c->seg_window, &canvas, (int32_t)VK_FORMAT_B8G8R8A8_UNORM, !c->fill_parked,
	    (c->xdev != NULL && c->xdev->hmd != NULL) ? c->xdev->hmd->active_rendering_mode_index : 0);
	// Every segment DP follows the session's 2D/3D mode on the screens the
	// window covers, 2D on one it left (#2247) or on one where the window's
	// part is hidden (#2671) — a DP created by the update above gets it here,
	// before it weaves.
#ifdef XRT_OS_WINDOWS
	comp_vk_native_segments_set_visibility(c->segments, c->visibility);
#endif
	bool seg_3d = c->hardware_display_3d;
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	if (wl) {
		// The app's mode — not the runtime's 2D hold, which collapses the
		// frame to one view (a laptop DP in 3D would draw that one view as
		// a stereo pair of itself).
		seg_3d = seg_3d && !vk_linux_collapsed_2d(c);
		vk_wl_seg_after_update(c, split, &canvas);
	}
#endif
	comp_vk_native_segments_set_display_mode(c->segments, seg_3d);
	return split;
}

static bool
vk_segments_frame_update(struct comp_vk_native_compositor *c,
                         const struct xrt_rect *dp_canvas,
                         bool zero_copy,
                         bool dp_self_submits,
                         VkRenderPass dp_render_pass)
{
	bool would_split = false;
	const bool split =
	    vk_segments_frame_update_split(c, dp_canvas, zero_copy, dp_self_submits, dp_render_pass, &would_split);
	// #2247: the primary screen's lens follows coverage too. Edges only: a
	// window wholly on the primary never leaves "covered", so this never runs.
	vk_seg_primary_lens(c, c->display_processor, false);

	/*
	 * Multi-screen M3: publish the table this weave took, for the next
	 * xrLocateViews to frame per-segment views from. Nothing is published
	 * (count 0 = one view set) unless the window really is woven per
	 * segment — and not while the session is collapsed to flat 2D for a
	 * resampled surface (#1595/#1831), whose single tile cannot hold a
	 * per-segment mosaic.
	 */
	struct xrt_segment_metrics m;
	memset(&m, 0, sizeof(m));
#ifdef XRT_OS_LINUX_DESKTOP
	const bool collapsed_2d = vk_linux_collapsed_2d(c);
#else
	const bool collapsed_2d = false;
#endif
	const struct comp_seg_rect canvas = {
	    dp_canvas->offset.w,
	    dp_canvas->offset.h,
	    (uint32_t)(dp_canvas->extent.w > 0 ? dp_canvas->extent.w : 0),
	    (uint32_t)(dp_canvas->extent.h > 0 ? dp_canvas->extent.h : 0),
	};
	if (split && !collapsed_2d) {
		(void)comp_vk_native_segments_get_metrics(c->segments, &c->seg_window, &canvas,
		                                          c->display_processor != NULL, &m);
	}
	// ADR-047 Amendment 10: the view size follows the window's screen. Runs
	// on every weave with a placed window - also the ones that do not split
	// (zero-copy on the session screen) - so the size follows the window back.
	// Legacy apps never see the table (their size is the compromise).
	if (c->segments != NULL && c->have_seg_window && !c->legacy_app_tile_scaling && c->xdev != NULL) {
		const uint32_t cap_w = c->seg_sys_info != NULL ? c->seg_sys_info->atlas_width_pixels : 0;
		const uint32_t cap_h = c->seg_sys_info != NULL ? c->seg_sys_info->atlas_height_pixels : 0;
		(void)comp_vk_native_segments_update_view_size(c->segments, &c->seg_window, &canvas,
		                                               c->xdev->rendering_modes, c->xdev->rendering_mode_count,
		                                               c->mode_fill_views, cap_w, cap_h);
		(void)comp_vk_native_segments_get_effective_table(c->segments, &m.table);
	}
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	/*
	 * Native Wayland: a split frame publishes its table exactly as above
	 * (per-segment views; the majority screen frames a one-view-set app).
	 * Two Wayland-only additions:
	 *
	 * - a window WHOLLY on one other screen publishes that one-segment table
	 *   also while the session is collapsed to 2D (#1595 / auto-2D): one
	 *   segment is one view set, which the collapse's single tile holds, so
	 *   xrLocateViews still frames the window for that screen (its DP's
	 *   eyes, its size; ADR-047);
	 * - a DP the split cannot record around (views only,
	 *   vk_segments_frame_update_split) never splits, but its table still
	 *   frames a window wholly on another screen the same way.
	 */
	if (c->use_wayland) {
		if (m.count == 0 && c->segments != NULL && comp_vk_native_segments_enabled(c->segments) &&
		    c->have_seg_window) {
			(void)comp_vk_native_segments_get_metrics(c->segments, &c->seg_window, &canvas,
			                                          c->display_processor != NULL, &m);
			if (m.count != 1 || m.seg[0].is_primary) {
				memset(&m, 0, sizeof(m));
			}
		}
		const bool pub = m.count == 1 && !m.seg[0].is_primary;
		const uint64_t pub_screen = pub ? m.seg[0].screen_id : 0;
		if (pub != c->seg_wl_published || pub_screen != c->seg_wl_published_screen) {
			const bool was = c->seg_wl_published;
			c->seg_wl_published = pub;
			c->seg_wl_published_screen = pub_screen;
			if (pub) {
				U_LOG_W(
				    "segments (Wayland): window wholly on screen 0x%016llx (%.3f x %.3f m) — %s; views "
				    "framed for that screen: its DP's eyes (nominal until the DP exists) and its size "
				    "(ADR-047, #2218 item 6)",
				    (unsigned long long)pub_screen, (double)m.seg[0].screen_width_m,
				    (double)m.seg[0].screen_height_m,
				    split ? "drawn by that screen's own DP in the app's mode (flat until the DP exists)"
				          : "views only, the frame is not woven per screen (self-submitting DP)");
			} else if (was) {
				U_LOG_W(
				    "segments (Wayland): window back on the primary screen (or across screens) — views "
				    "framed for the session's display or per segment again");
			}
		}
	}
#endif
	os_mutex_lock(&c->seg_pub_mutex);
	m.generation = c->seg_pub.generation;
	struct xrt_segment_metrics prev = c->seg_pub;
	prev.generation = m.generation;
	if (memcmp(&prev, &m, sizeof(m)) != 0) {
		m.generation++;
	}
	c->seg_pub = m;
	const bool withheld_changed = c->seg_zero_copy_withheld != would_split;
	c->seg_zero_copy_withheld = would_split;
	os_mutex_unlock(&c->seg_pub_mutex);
	if (withheld_changed) {
		U_LOG_W("segments: window %s the primary screen — zero-copy %s (#2218)",
		        would_split ? "left" : "is back on",
		        would_split ? "withheld: frames compose and weave per screen" : "allowed again");
	}
	return split;
}

/*!
 * Multi-screen M3: turn the committed frame's per-segment view routing into
 * the renderer's mosaic (comp_vk_native_eff_layout::route). Each segment's
 * rect inside a tile comes from comp_segments_tile_rect — the mapping the
 * per-segment crop reads with — so a segment DP's cropped input is exactly
 * that segment's own views.
 *
 * Anything inconsistent (the mode changed between the locate and this commit
 * so a segment's view count no longer equals the tile count, a short
 * submission, a degenerate rect) routes nothing: the frame then shows its
 * first view set across the window for that one frame.
 */
static void
vk_route_effective_layout(struct comp_vk_native_compositor *c, uint32_t layer_view_count)
{
	struct xrt_segment_view_routing r;
	os_mutex_lock(&c->seg_pub_mutex);
	r = c->seg_route;
	os_mutex_unlock(&c->seg_pub_mutex);

	struct comp_vk_native_eff_layout *L = &c->eff_layout;
	L->route_count = 0;
	memset(&c->seg_content, 0, sizeof(c->seg_content));
	if (r.count == 0 || r.count > XRT_MAX_SEGMENTS || L->views == 0 || L->tile_w == 0 || L->tile_h == 0) {
		return;
	}
	const struct comp_seg_rect canvas = {
	    r.canvas.offset.w,
	    r.canvas.offset.h,
	    (uint32_t)(r.canvas.extent.w > 0 ? r.canvas.extent.w : 0),
	    (uint32_t)(r.canvas.extent.h > 0 ? r.canvas.extent.h : 0),
	};
	for (uint32_t k = 0; k < r.count; k++) {
		// The route is what the locate handed out. Across a 2D<->3D toggle
		// the mode (tile count) can change between that locate and this
		// commit: route the views the tiles can hold (min of the two) rather
		// than dropping the routing for the frame — unrouted, segment 0's
		// views would stretch over the whole window.
		const uint32_t n = r.view_count[k] < L->views ? r.view_count[k] : L->views;
		if (n == 0 || r.first_view[k] + n > layer_view_count) {
			return;
		}
		const struct comp_seg_rect seg = {
		    r.rect[k].offset.w,
		    r.rect[k].offset.h,
		    (uint32_t)(r.rect[k].extent.w > 0 ? r.rect[k].extent.w : 0),
		    (uint32_t)(r.rect[k].extent.h > 0 ? r.rect[k].extent.h : 0),
		};
		struct comp_seg_rect tr;
		if (!comp_segments_tile_rect(&seg, &canvas, L->tile_w, L->tile_h, &tr)) {
			return;
		}
		L->route[k].first_view = r.first_view[k];
		L->route[k].view_count = n;
		L->route[k].x = tr.x;
		L->route[k].y = tr.y;
		L->route[k].w = tr.w;
		L->route[k].h = tr.h;
	}
	L->route_count = r.count;
	// #1883: the partition these pixels are painted with, for the segment crop.
	comp_segments_content_from_routing(&r, &c->seg_content);

	// One INFO line per routing change (a move, a resize, a mode switch).
	if (memcmp(L->route, c->seg_route_logged.route, sizeof(L->route)) != 0 ||
	    L->route_count != c->seg_route_logged.route_count || L->tile_w != c->seg_route_logged.tile_w ||
	    L->tile_h != c->seg_route_logged.tile_h) {
		c->seg_route_logged = *L;
		U_LOG_I(
		    "segments: per-segment views routed — %u segment(s) x %u view(s), tile %ux%u; [0] views %u.. "
		    "at %d,%d %ux%u; [1] views %u.. at %d,%d %ux%u",
		    L->route_count, L->views, L->tile_w, L->tile_h, L->route[0].first_view, L->route[0].x,
		    L->route[0].y, L->route[0].w, L->route[0].h, L->route_count > 1 ? L->route[1].first_view : 0,
		    L->route_count > 1 ? L->route[1].x : 0, L->route_count > 1 ? L->route[1].y : 0,
		    L->route_count > 1 ? L->route[1].w : 0, L->route_count > 1 ? L->route[1].h : 0);
	}
}
#endif // VK_NATIVE_HAVE_SEGMENTS

/*!
 * #1484 — `DXR_VK_ATLAS_ENCODING`: diagnostic override for the ADR-021 atlas-
 * encoding declaration below. Values:
 *
 *   `off`     — never call the slot at all, restoring the pre-#1484 behaviour
 *               exactly (the DP then assumes ENCODED per the slot's own doc).
 *   `encoded` — declare ENCODED (the default; same as unset).
 *   `linear`  — declare LINEAR. A/B only: vk_native does not produce a linear
 *               atlas today, so this is how you make a DP's encode path visible
 *               (the sim_display VK DP logs what it was handed; the Leia Linux
 *               DP flips `srWeaverSetShaderSRGBConversion`) without a rebuild.
 *
 * Diagnostic-only — it can only make the declaration WRONG, so it must never
 * become a user-facing setting. Registered in
 * docs/roadmap/control-panel-performance-settings.md as tier 4.
 *
 * Read once into a static, like `dxr_repaint_phase_enabled()` above. Note the
 * in-process `getenv` caveat (docs/reference/adapter-selection.md): in-process
 * this reads the APP's environment block, not the service's.
 *
 * Returns -2 when unset (no override — the compositor's own answer stands),
 * -1 for `off`, otherwise the `enum xrt_atlas_encoding` to force.
 */
#define DXR_VK_ATLAS_ENCODING_NO_OVERRIDE (-2)
#define DXR_VK_ATLAS_ENCODING_DISABLED (-1)

static int
dxr_vk_atlas_encoding_override(void)
{
	static int mode = -3; // -3 = not yet read
	if (mode == -3) {
		mode = DXR_VK_ATLAS_ENCODING_NO_OVERRIDE;
		const char *e = getenv("DXR_VK_ATLAS_ENCODING");
		if (e != NULL && e[0] != '\0') {
			if (e[0] == 'o' || e[0] == 'O' || e[0] == '0') {
				mode = DXR_VK_ATLAS_ENCODING_DISABLED;
			} else if (e[0] == 'l' || e[0] == 'L') {
				mode = (int)XRT_ATLAS_ENCODING_LINEAR;
			} else {
				mode = (int)XRT_ATLAS_ENCODING_ENCODED;
			}
			U_LOG_W("#1484 DXR_VK_ATLAS_ENCODING=%s — atlas-encoding declaration is %s", e,
			        mode == DXR_VK_ATLAS_ENCODING_DISABLED   ? "DISABLED (slot never called)"
			        : mode == (int)XRT_ATLAS_ENCODING_LINEAR ? "forced LINEAR"
			                                                 : "forced ENCODED");
		}
	}
	return mode;
}

/*!
 * #1484 — the atlas encoding THIS compositor must declare (ADR-021).
 *
 * Always ENCODED, and deliberately NOT derived from the swapchain or atlas
 * format — the same refusal `service_single_client_atlas_encoding()` documents
 * on the D3D11 service. A format is not a colour space: `*_SRGB` means the
 * bytes are gamma-encoded, but `*_UNORM` is AMBIGUOUS, holding encoded bytes
 * for most apps and genuinely linear bytes for a few, and guessing either way
 * is how you get a washed-out double-encode.
 *
 * What makes ENCODED a FACT here rather than a guess is the compositor, not the
 * app: the vk_native blit passes the app's stored bytes through unchanged
 * (`comp_vk_native_swapchain.c`) into a `VK_FORMAT_B8G8R8A8_UNORM` atlas
 * (`comp_vk_native_renderer.c`), and nothing on this path linearizes. So
 * whatever the app wrote is what the DP receives, and Model-A passthrough is
 * the honest declaration.
 *
 * It exists as a function so that a future linear-composing path changes THIS
 * function and nothing else — the call sites already declare per frame, which
 * is the whole point of doing it per frame rather than once at DP create.
 */
static inline enum xrt_atlas_encoding
vk_native_atlas_encoding(const struct comp_vk_native_compositor *c)
{
	/*
	 * #2340 — the one linear-ish exception so far, and still not a guess from
	 * a format: PQ only after THIS DP said it accepts it and the compositor
	 * itself re-encoded the atlas (vk_maybe_encode_atlas_pq). A DP swapped in
	 * since (ADR-047 Amendment 2) was not asked, so it is told ENCODED until
	 * the next app frame asks it.
	 */
	if (c->pq_atlas_now && c->pq_dp_asked != NULL && c->display_processor == c->pq_dp_asked) {
		return XRT_ATLAS_ENCODING_PQ;
	}
	return XRT_ATLAS_ENCODING_ENCODED;
}

#ifdef VK_NATIVE_HAVE_SEGMENTS
/*!
 * Multi-screen M2: the encoding segment DPs are told — exactly what
 * @ref vk_dp_assert_atlas_encoding tells the primary, DXR_VK_ATLAS_ENCODING
 * included; -1 when the override says never to call the slot.
 */
static int
vk_segments_atlas_encoding(struct comp_vk_native_compositor *c)
{
	const int over = dxr_vk_atlas_encoding_override();
	if (over == DXR_VK_ATLAS_ENCODING_DISABLED) {
		return -1;
	}
	if (over != DXR_VK_ATLAS_ENCODING_NO_OVERRIDE) {
		return over;
	}
	const enum xrt_atlas_encoding enc = vk_native_atlas_encoding(c);
	// #2340: PQ goes only to a DP that accepted it, and the segment DPs on the
	// other screens were not asked — the in-process D3D11 path does not tell
	// its segment DPs either.
	return (int)(enc == XRT_ATLAS_ENCODING_PQ ? XRT_ATLAS_ENCODING_ENCODED : enc);
}
#endif

//! #1484 / #2340 — a declared encoding's name for the WARN lines; -1 = none yet.
static const char *
vk_atlas_encoding_name(int enc)
{
	switch (enc) {
	case (int)XRT_ATLAS_ENCODING_ENCODED: return "ENCODED";
	case (int)XRT_ATLAS_ENCODING_LINEAR: return "LINEAR";
	case (int)XRT_ATLAS_ENCODING_PQ: return "PQ";
	default: return "undeclared";
	}
}

/*!
 * #1484 — assert @p dp's atlas encoding, the way the D3D11 service's
 * `svc_client_weave_dp_assert_state()` does. Same contract: every weave site
 * states what it needs immediately before `process_atlas`, and this no-ops on
 * no change (the plug-in logs every switch and these are per-frame paths).
 *
 * Without this the VK DP is never told anything and — per the slot's own doc —
 * assumes ENCODED, which the Leia Linux plug-in then overrides with its own
 * `target_format`-derived guess. Declaring it removes the guess.
 */
static void
vk_dp_assert_atlas_encoding(struct comp_vk_native_compositor *c,
                            struct xrt_display_processor *dp,
                            enum xrt_atlas_encoding enc)
{
	if (c == NULL || dp == NULL) {
		return;
	}
	const int over = dxr_vk_atlas_encoding_override();
	if (over == DXR_VK_ATLAS_ENCODING_DISABLED) {
		return; // kill switch: pre-#1484 behaviour, slot never called
	}
	if (over != DXR_VK_ATLAS_ENCODING_NO_OVERRIDE) {
		enc = (enum xrt_atlas_encoding)over;
	}
	if (c->dp_atlas_encoding_latched == (int)enc) {
		return;
	}
	xrt_display_processor_set_atlas_encoding(dp, enc);
	// One WARN per CHANGE, never per frame (a first declaration counts as a
	// change, so this fires exactly once on a stable path).
	U_LOG_W("#1484 VK atlas encoding declared to the DP: %s (was %s)", vk_atlas_encoding_name((int)enc),
	        vk_atlas_encoding_name(c->dp_atlas_encoding_latched));
	c->dp_atlas_encoding_latched = (int)enc;
}

/*!
 * #2340 — DXR_ATLAS_ENCODING=pq (experimental, needs DXR_ATLAS_FORMAT=rgb10a2):
 * cached once, like the D3D11 compositor's knob of the same name.
 */
static bool
vk_pq_requested(void)
{
	static int requested = -1;
	if (requested < 0) {
		const char *v = getenv("DXR_ATLAS_ENCODING");
		requested =
		    (v != NULL && (v[0] == 'p' || v[0] == 'P') && (v[1] == 'q' || v[1] == 'Q') && v[2] == '\0') ? 1 : 0;
	}
	return requested == 1;
}

/*!
 * #2340 — PQ code values need the 10-bit atlas (an 8-bit one would band, a
 * float one is not what the D3D11 deposit maps to R10G10B10A2). One WARN when
 * the knob is set over any other format.
 */
static bool
vk_pq_atlas_format_ok(struct comp_vk_native_compositor *c)
{
	if (c->renderer != NULL &&
	    (VkFormat)comp_vk_native_renderer_get_format(c->renderer) == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
		return true;
	}
	if (!c->pq_warned_format) {
		c->pq_warned_format = true;
		U_LOG_W(
		    "DXR_ATLAS_ENCODING=pq (#2340, experimental): atlas is not A2B10G10R10 "
		    "(set DXR_ATLAS_FORMAT=rgb10a2) - keeping the sRGB atlas");
	}
	return false;
}

/*!
 * #2340 — the Vulkan DP path (no split: Linux, macOS, a same-adapter Windows
 * box). Re-encode the composed atlas as PQ in @p cmd, but only for a DP that
 * accepts PQ through the appended `accepts_atlas_encoding` slot; anything else
 * — unset knob, older DP, 8-bit/16F atlas, zero-copy (@p cmd NULL, no atlas) —
 * leaves the atlas and the declared encoding exactly as before, with one WARN
 * saying why. The declaration itself rides vk_native_atlas_encoding, so every
 * weave site's existing #1484 assert sends it.
 *
 * App frames only: a repaint replays the atlas this already encoded.
 */
static void
vk_maybe_encode_atlas_pq(struct comp_vk_native_compositor *c, VkCommandBuffer cmd)
{
	c->pq_atlas_now = false;
	if (!vk_pq_requested() || cmd == VK_NULL_HANDLE || c->display_processor == NULL) {
		return;
	}
	if (dxr_vk_atlas_encoding_override() != DXR_VK_ATLAS_ENCODING_NO_OVERRIDE) {
		if (!c->pq_warned_override) {
			c->pq_warned_override = true;
			U_LOG_W(
			    "DXR_ATLAS_ENCODING=pq (#2340, experimental): DXR_VK_ATLAS_ENCODING overrides the "
			    "declaration - keeping the sRGB atlas");
		}
		return;
	}
	if (!vk_pq_atlas_format_ok(c)) {
		return;
	}
	if (c->pq_dp_asked != c->display_processor) {
		c->pq_dp_asked = c->display_processor;
		c->pq_dp_accepts = xrt_display_processor_vk_accepts_atlas_encoding(
		    (struct xrt_display_processor_vk *)c->display_processor, XRT_ATLAS_ENCODING_PQ);
		U_LOG_W("DXR_ATLAS_ENCODING=pq (#2340, experimental): %s",
		        c->pq_dp_accepts ? "Vulkan DP accepts PQ - weaving a PQ atlas"
		                         : "Vulkan DP does not accept PQ - keeping the sRGB atlas");
	}
	if (!c->pq_dp_accepts) {
		return;
	}
	c->pq_atlas_now = comp_vk_native_renderer_encode_atlas_pq(c->renderer, cmd);
	if (!c->pq_atlas_now && !c->pq_warned_pass) {
		c->pq_warned_pass = true;
		U_LOG_W(
		    "DXR_ATLAS_ENCODING=pq (#2340, experimental): the PQ pass is unavailable - keeping "
		    "the sRGB atlas");
	}
}


/*
 * Compose-under backdrop for the base-DP slot-16 seam (#1073), in-process leg.
 *
 * ## Why this exists twice
 *
 * The weave assigns views per *subpixel* while RGBA carries one alpha per
 * *pixel*, so a mixed-alpha pixel — the silhouette, the parallax de-occlusion
 * band — has no correct alpha at all. The fix is to composite an opaque
 * background under every view BEFORE the per-subpixel collapse, which is what
 * slot 16 delivers. `comp_multi_system.c` does this for the out-of-process
 * session path; this is the same producer for the in-process one, and it is
 * not a duplicate — `comp_bg2d` is shared verbatim, only the geometry the
 * compositor happens to know differs.
 *
 * It matters because the two paths differ in exactly the way that decides
 * whether the result is shippable. Out of process the weave lands on the
 * service's `TYPE_APPLICATION_OVERLAY`, which carries the ≤ 0.80
 * anti-tapjacking alpha clamp — a 20 % launcher ghost over every pixel that no
 * backdrop can remove. In process (ADR-036 Architecture A) the app owns a plain
 * translucent `TYPE_APPLICATION` window: no clamp, no overlay at all, so an
 * opaque-band weave over real captured pixels is the end state rather than a
 * demonstration of one.
 *
 * ## Precedence: an app-supplied Local2D backdrop wins
 *
 * `vk_flatten_backdrop_2d` (#491) already owns this slot when the frame has
 * 2D-UNDER Local2D layers: the app explicitly said "this is what is behind my
 * 3D content", and a captured screenshot is a *guess* at the same question. An
 * explicit answer beats a guess, so the capture only fills the slot on frames
 * where the flatten declined it. The two are never blended — one background,
 * one authority.
 *
 * Returns VK_NULL_HANDLE (leaving @p w / @p h at 0) whenever there is nothing
 * to supply, which is byte-for-byte the pre-#1073 path.
 */
static VkImageView
vk_bg2d_backdrop(struct comp_vk_native_compositor *c, uint32_t *w, uint32_t *h)
{
	*w = 0;
	*h = 0;
#ifdef XRT_OS_ANDROID
	// Same two gates as the OOP path: a backdrop is meaningless under an
	// opaque present, and the whole producer is off unless asked for.
	if (!c->transparent_background || !comp_bg2d_enabled() || c->display_processor == NULL) {
		return VK_NULL_HANDLE;
	}

	// Where the backdrop must be cut from, in panel pixels. A T2 producer sends
	// whole-PANEL pixels while slot 16 promises the DP a backdrop already in the
	// region it will map onto, so comp_bg2d crops to this rect (#174) — and
	// re-crops whenever it moves, which is what makes a device rotation
	// self-correcting.
	//
	// In-process the window rect comes from the app's own
	// xrSetAndroidWindowGeometryDXR publish (#1037) through the same
	// android_globals sink the OOP path reads (#1033). The region *inside* it is
	// whatever `process_atlas` is handed as its canvas sub-rect — read from the
	// one authority below, never re-derived here, because deriving it from the
	// frame's zone-3D rect while the DP is told to fill the whole target is
	// exactly the #1101 vertical stretch.
	int32_t win_x = 0, win_y = 0, display_id = -1;
	uint32_t win_w = 0, win_h = 0, panel_w = 0, panel_h = 0;
	uint64_t generation = 0;
	if (!android_globals_get_window_screen_rect(&win_x, &win_y, &win_w, &win_h, &display_id, &panel_w, &panel_h,
	                                            &generation)) {
		// No geometry published: cropping would be a guess, and a whole-panel
		// backdrop stretched across the canvas is exactly the mis-registration
		// #174 was about. Sit it out.
		return VK_NULL_HANDLE;
	}
	if (panel_w == 0 || panel_h == 0 || win_w == 0 || win_h == 0) {
		return VK_NULL_HANDLE;
	}

	const struct xrt_rect window_on_panel = {
	    .offset = {.w = win_x, .h = win_y},
	    .extent = {.w = (int)win_w, .h = (int)win_h},
	};
	const struct xrt_rect dp_canvas = vk_dp_canvas_rect(c);

	struct xrt_rect canvas_on_panel = {0};
	if (!comp_bg2d_backdrop_source_rect(&window_on_panel, &dp_canvas, &canvas_on_panel)) {
		return VK_NULL_HANDLE;
	}

	struct vk_bundle *vk = &c->vk;
	VkCommandPool pool = (VkCommandPool)(uintptr_t)comp_vk_native_renderer_get_cmd_pool(c->renderer);
	return comp_bg2d_ensure(&c->bg2d, vk, pool, &canvas_on_panel, panel_w, panel_h, w, h);
#else
	(void)c;
	return VK_NULL_HANDLE;
#endif
}

/*!
 * #868: acquire -> weave -> submit -> present. Shared by the app frame and by
 * the repaint replay, so a repaint is constructed exactly like the frame it
 * stands in for rather than by a second code path that has to be kept in
 * agreement with it (which is the bug class that cost D3D11 three fixes).
 *
 * Caller MUST hold c->mutex: this submits to the app's VkQueue and drives the
 * vendor weaver, and neither tolerates two concurrent callers.
 *
 * On a repaint, three things are deliberately NOT re-done, because each reads
 * state the app owns and has since overwritten:
 *   - the window-space layer composite into the atlas,
 *   - the 2D-under backdrop flatten (cached in c->repaint.backdrop_view),
 *   - the app-frame timing marks (see comp_vk_native_target_weave_mark_repaint).
 * The crop IS re-done: it reads the compositor-owned atlas and writes
 * compositor-owned scratch, and skipping it hands the DP a stale image.
 */
/*!
 * Diagnostic gate for the per-kind cadence census and the #206 residual report.
 *
 * Both are PERIODIC (~5 s) WARN rows, so they must not ship on by default —
 * docs/reference/debug-logging.md reserves WARN for one-off init/error/lifecycle
 * events. Everything else this branch logs is one-shot or on-change and stays
 * unconditional.
 *
 * Turn it on when grading ANY change to weave scheduling. The census is the only
 * instrument that separates a live stream from a frozen one: panel-interval
 * statistics improved on every axis (34.4 -> 39.7 fps, CoV 46.8% -> 33.2%) during
 * a run where the app had stopped submitting entirely and the compositor was
 * re-weaving a stale atlas. `app n` is what catches that; smoothness cannot.
 *
 * DXR_WEAVE_CADENCE_TRACE=1 / debug.dxr.weave_cadence_trace 1.
 */
static bool
dxr_weave_cadence_trace(void)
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
 * ── #2095 / ADR-055: in-process weave sync — a GPU semaphore chain ──────────
 *
 * A self-submitting DP (the Android CNSDK weaver) runs its weave in its own
 * vkQueueSubmit, on the runtime-owned queue it captured at factory time
 * (#868, #2012; CNSDK 0.10.78 initialize_with_queue). This path used to order
 * the runtime's batches against that submit with HOST waits — the acquire's
 * dummy submit + vkQueueWaitIdle, a pre-DP vkQueueWaitIdle, the #837
 * post-weave queue drain, and a synchronous frame-fence wait. On an in-order
 * queue those drains now also drain the app's NEXT frame (the non-blocking
 * hand-off has it submitted by then), measured 10-40 % off GPU-bound apps;
 * on a second queue they order nothing at all (#2095).
 *
 * The chain, per frame, on one ring slot:
 *
 *   acquire  —signals→ image_available
 *   pre batch (WS composite, crop, backdrop, target→COLOR)
 *            waits image_available, —signals→ pre_sem
 *   DP (set_weave_sync: waits pre_sem before its first atlas read,
 *       signals post_sem after its last target write, on ITS queue)
 *   post batch (Local2D composite, HUD, COLOR→PRESENT)
 *            waits post_sem, —signals→ present_sem, fence = slot fence
 *   present  waits present_sem
 *
 * Nothing on the commit thread waits for the GPU. What still waits, and why:
 *   - a slot is only REUSED after its fence (binary semaphores: one signal,
 *     one wait, then proof the wait retired);
 *   - the NEXT commit waits the previous chained frame's fence before it
 *     rewrites the single-buffered atlas / crop scratch / backdrop the DP may
 *     still be sampling on the other queue (vk_weave_sync_wait_latest — this
 *     is the depth-1 bound the drain used to give for free);
 *   - xrWaitSwapchainImage waits the fence of the last commit that read THAT
 *     image (comp_vk_native_compositor_wait_swapchain_read): backpressure
 *     only when the app laps the compositor;
 *   - a fill waits the latest chained frame before its own submits (its host
 *     waits only cover its own queue).
 * Every way of leaving the chain part-way (a DP that declines the slot, a
 * dropped frame, a failed submit or present) drains both queues and
 * recreates the ring's semaphores before any later process_atlas — the slot
 * contract's recreate-on-drop, as the browser path does it
 * (comp_multi_weave_android.c, XR_DXR_weave v20).
 *
 * Scope: app frames against a self-submitting DP only. Fills keep their
 * host-wait path (the fence-park's drop-if-superseded check depends on it);
 * a recording DP (sim_display, the desktop weavers) orders itself in one
 * batch and needs none of this.
 */

//! Why a frame is (not) on the chain — logged on change, never per frame.
enum vk_weave_sync_mode
{
	VK_WEAVE_SYNC_MODE_NONE = 0,
	VK_WEAVE_SYNC_MODE_GPU_CHAIN,
	VK_WEAVE_SYNC_MODE_FALLBACK_KILLSWITCH,
	VK_WEAVE_SYNC_MODE_FALLBACK_DP_DECLINED,
	VK_WEAVE_SYNC_MODE_FALLBACK_RING,
};

static const char *
vk_weave_sync_mode_str(enum vk_weave_sync_mode m)
{
	switch (m) {
	case VK_WEAVE_SYNC_MODE_GPU_CHAIN: return "GPU chain (DP took set_weave_sync; no host waits)";
	case VK_WEAVE_SYNC_MODE_FALLBACK_KILLSWITCH:
		return "FALLBACK: DXR_WEAVE_SYNC_INPROC=0 / debug.dxr.weave_sync_inproc=0 (host waits)";
	case VK_WEAVE_SYNC_MODE_FALLBACK_DP_DECLINED:
		return "FALLBACK: DP lacks set_weave_sync or declined it (host waits for this DP)";
	case VK_WEAVE_SYNC_MODE_FALLBACK_RING:
		return "FALLBACK: weave-sync ring unavailable — creation failed or a slot never retired (host waits)";
	default: return "none";
	}
}

static void
vk_weave_sync_log_mode(struct comp_vk_native_compositor *c, enum vk_weave_sync_mode m)
{
	if (c->wsync.last_mode != (int)m) {
		c->wsync.last_mode = (int)m;
		U_LOG_W("#2095: in-process weave sync = %s", vk_weave_sync_mode_str(m));
	}
}

//! Lifecycle-rate WARN for the ring (one line per 5 s at most).
static void
vk_weave_sync_warn_throttled(struct comp_vk_native_compositor *c, const char *what)
{
	const uint64_t now = os_monotonic_get_ns();
	if (c->wsync.last_warn_ns == 0 || now - c->wsync.last_warn_ns > 5ULL * U_TIME_1S_IN_NS) {
		c->wsync.last_warn_ns = now;
		U_LOG_W("#2095: %s (throttled to one line per 5 s)", what);
	}
}

/*!
 * Kill switch for a device A/B (ADR-055 "Consequences"): DXR_WEAVE_SYNC_INPROC=0
 * / Android `debug.dxr.weave_sync_inproc=0` forces the host-wait path for the
 * session. Default ON. Read once, logged once; the env, when set non-empty,
 * wins over the property.
 */
static bool
dxr_weave_sync_inproc_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		on = 1;
		const char *src = "default";
		const char *e = getenv("DXR_WEAVE_SYNC_INPROC");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] == '0') ? 0 : 1;
			src = "DXR_WEAVE_SYNC_INPROC";
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.weave_sync_inproc", sp) > 0 && sp[0] != '\0') {
				on = (sp[0] == '0') ? 0 : 1;
				src = "debug.dxr.weave_sync_inproc";
			}
		}
#endif
		U_LOG_W("#2095: in-process weave sync (GPU semaphore chain) %s (%s)", on ? "ENABLED" : "DISABLED", src);
	}
	return on == 1;
}

//! Every chain submit goes through the #1905 -3 retry on Android, like the rest.
static VkResult
vk_weave_sync_submit(struct vk_bundle *vk, VkQueue queue, const VkSubmitInfo *si, VkFence fence, const char *site)
{
#ifdef XRT_OS_ANDROID
	return comp_vk_native_queue_submit_retry(vk, queue, si, fence, site);
#else
	(void)site;
	return vk->vkQueueSubmit(queue, 1, si, fence);
#endif
}

static void
vk_weave_sync_slot_destroy_sems(struct vk_bundle *vk, struct vk_weave_sync_slot *s)
{
	VkSemaphore *sems[] = {&s->image_available, &s->pre_sem, &s->post_sem, &s->present_sem};
	for (size_t i = 0; i < ARRAY_SIZE(sems); i++) {
		if (*sems[i] != VK_NULL_HANDLE) {
			vk->vkDestroySemaphore(vk->device, *sems[i], NULL);
			*sems[i] = VK_NULL_HANDLE;
		}
	}
}

static bool
vk_weave_sync_slot_create_sems(struct vk_bundle *vk, struct vk_weave_sync_slot *s)
{
	VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	VkSemaphore *sems[] = {&s->image_available, &s->pre_sem, &s->post_sem, &s->present_sem};
	for (size_t i = 0; i < ARRAY_SIZE(sems); i++) {
		if (vk->vkCreateSemaphore(vk->device, &sci, NULL, sems[i]) != VK_SUCCESS) {
			vk_weave_sync_slot_destroy_sems(vk, s);
			return false;
		}
	}
	return true;
}

//! Only after the slot's work is known complete (fence waited / queues idle).
static void
vk_weave_sync_slot_free_cmds(struct vk_bundle *vk, struct vk_weave_sync_slot *s)
{
	if (s->pool == VK_NULL_HANDLE) {
		return;
	}
	if (s->cmd_pre != VK_NULL_HANDLE) {
		vk->vkFreeCommandBuffers(vk->device, s->pool, 1, &s->cmd_pre);
		s->cmd_pre = VK_NULL_HANDLE;
	}
	if (s->cmd_post != VK_NULL_HANDLE) {
		vk->vkFreeCommandBuffers(vk->device, s->pool, 1, &s->cmd_post);
		s->cmd_post = VK_NULL_HANDLE;
	}
	s->pool = VK_NULL_HANDLE;
}

/*!
 * Lazy creation, c->mutex held. K = VK_WEAVE_SYNC_RING bounded by the target's
 * image count (a slot per frame that can be in flight against the presentation
 * engine). A failure latches the host-wait path for the session.
 */
static bool
vk_weave_sync_ring_ensure(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	if (c->wsync.created) {
		return true;
	}
	if (c->wsync.failed) {
		return false;
	}
	uint32_t n = comp_vk_native_target_get_image_count(c->target);
	if (n == 0) {
		n = 1;
	}
	if (n > VK_WEAVE_SYNC_RING) {
		n = VK_WEAVE_SYNC_RING;
	}
	for (uint32_t i = 0; i < n; i++) {
		struct vk_weave_sync_slot *s = &c->wsync.slot[i];
		VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (vk->vkCreateFence(vk->device, &fci, NULL, &s->fence) != VK_SUCCESS ||
		    !vk_weave_sync_slot_create_sems(vk, s)) {
			for (uint32_t j = 0; j <= i; j++) {
				vk_weave_sync_slot_destroy_sems(vk, &c->wsync.slot[j]);
				if (c->wsync.slot[j].fence != VK_NULL_HANDLE) {
					vk->vkDestroyFence(vk->device, c->wsync.slot[j].fence, NULL);
					c->wsync.slot[j].fence = VK_NULL_HANDLE;
				}
			}
			c->wsync.failed = true;
			U_LOG_W("#2095: weave-sync ring creation failed — host-wait path for this session");
			return false;
		}
	}
	c->wsync.count = n;
	c->wsync.next = 0;
	c->wsync.created = true;
	U_LOG_W("#2095: weave-sync ring created: %u slot(s) (target has %u image(s))", n,
	        comp_vk_native_target_get_image_count(c->target));
	return true;
}

//! wsync.mutex held. true = the slot's fence is signalled (or it was never in flight).
static bool
vk_weave_sync_slot_wait_locked(struct comp_vk_native_compositor *c, struct vk_weave_sync_slot *s, uint64_t timeout_ns)
{
	struct vk_bundle *vk = &c->vk;
	if (!s->in_flight) {
		return true;
	}
	return vk->vkWaitForFences(vk->device, 1, &s->fence, VK_TRUE, timeout_ns) == VK_SUCCESS;
}

/*!
 * wsync.mutex held: give up on a slot whose fence did not retire inside the
 * bound. Its fence and parked command buffers are LEAKED on purpose — they
 * are pending on a GPU that is not answering, and destroying or freeing a
 * pending object is worse than a leak (teardown's vkDeviceWaitIdle reclaims
 * them if the device ever does come back). Dropping the bookkeeping is what
 * keeps every later commit, fill and tagged xrWaitSwapchainImage from paying
 * the full bound again for a serial that can never retire.
 */
static void
vk_weave_sync_slot_abandon_locked(struct vk_weave_sync_slot *s)
{
	s->in_flight = false;
	s->cmd_pre = VK_NULL_HANDLE;
	s->cmd_post = VK_NULL_HANDLE;
	s->pool = VK_NULL_HANDLE;
	s->fence = VK_NULL_HANDLE;
}

//! wsync.mutex held: make a slot reusable (fence reset, parked buffers freed).
static bool
vk_weave_sync_slot_retire_locked(struct comp_vk_native_compositor *c, struct vk_weave_sync_slot *s)
{
	struct vk_bundle *vk = &c->vk;
	if (!vk_weave_sync_slot_wait_locked(c, s, VK_WEAVE_SYNC_WAIT_NS)) {
		return false;
	}
	if (s->in_flight) {
		vk->vkResetFences(vk->device, 1, &s->fence);
		s->in_flight = false;
	}
	vk_weave_sync_slot_free_cmds(vk, s);
	return true;
}

/*!
 * c->mutex held, app frame against a self-submitting DP: the slot this frame
 * runs on, or NULL for the host-wait path (reason logged on change).
 * @p out_skip is set when the slot to reuse did not retire inside the bound —
 * a GPU that is not coming back; the caller fails the frame instead of
 * reusing a pending fence, and the ring is latched off for the session.
 */
static struct vk_weave_sync_slot *
vk_weave_sync_take_slot(struct comp_vk_native_compositor *c, bool *out_skip)
{
	*out_skip = false;
	if (!dxr_weave_sync_inproc_enabled()) {
		vk_weave_sync_log_mode(c, VK_WEAVE_SYNC_MODE_FALLBACK_KILLSWITCH);
		return NULL;
	}
	if (c->wsync.dp_declined) {
		return NULL; // logged when it declined
	}
	if (c->wsync.failed || !vk_weave_sync_ring_ensure(c)) {
		vk_weave_sync_log_mode(c, VK_WEAVE_SYNC_MODE_FALLBACK_RING);
		return NULL;
	}
	os_mutex_lock(&c->wsync.mutex);
	struct vk_weave_sync_slot *s = &c->wsync.slot[c->wsync.next];
	const bool ok = vk_weave_sync_slot_retire_locked(c, s);
	const uint64_t stuck_serial = s->serial;
	if (ok) {
		c->wsync.next = (c->wsync.next + 1) % c->wsync.count;
		// The serial is assigned HERE, before the acquire, and the app images
		// this frame reads are tagged with it right after (the caller), so a
		// tagged wait covers the whole GPU window from the pre batch on —
		// not only what comes after the post submit.
		s->serial = ++c->wsync.serial;
	} else {
		vk_weave_sync_slot_abandon_locked(s);
	}
	os_mutex_unlock(&c->wsync.mutex);
	if (!ok) {
		c->wsync.failed = true;
		*out_skip = true;
		U_LOG_W(
		    "#2095: ring slot (commit #%llu) did not retire in %llu ms — failing this frame and "
		    "latching the host-wait path for the session (device loss / hung vendor submit?)",
		    (unsigned long long)stuck_serial, (unsigned long long)(VK_WEAVE_SYNC_WAIT_NS / U_TIME_1MS_IN_NS));
		vk_weave_sync_log_mode(c, VK_WEAVE_SYNC_MODE_FALLBACK_RING);
		return NULL;
	}
	return s;
}

/*!
 * Wait (bounded) for chained commit @p serial to retire. Any thread; takes
 * wsync.mutex. The test is "no in-flight slot carries the serial": a slot
 * only leaves the in-flight state through a waited fence (or an abandon,
 * which is the device not answering). A serial that was assigned but whose
 * slot never went in flight (the frame left the chain, or its post batch is
 * not submitted yet) has nothing on the GPU to wait for — the frame that
 * left the chain host-waited, and a frame between take-slot and submit can
 * only be an app-thread or blocking serve (the app thread is inside the
 * commit) or a non-blocking serve that reads no app image (its eligibility).
 * Returns false on timeout, after a throttled WARN.
 */
static bool
vk_weave_sync_wait_serial(struct comp_vk_native_compositor *c, uint64_t serial, uint64_t timeout_ns, const char *who)
{
	if (serial == 0 || !c->wsync.created) {
		return true;
	}
	bool ok = true;
	os_mutex_lock(&c->wsync.mutex);
	for (uint32_t i = 0; i < c->wsync.count; i++) {
		struct vk_weave_sync_slot *s = &c->wsync.slot[i];
		if (s->in_flight && s->serial == serial) {
			ok = vk_weave_sync_slot_wait_locked(c, s, timeout_ns);
			break;
		}
	}
	os_mutex_unlock(&c->wsync.mutex);
	if (!ok) {
		char buf[160];
		snprintf(buf, sizeof(buf),
		         "%s waited %llu ms for chained weave #%llu and it has not retired — proceeding", who,
		         (unsigned long long)(timeout_ns / U_TIME_1MS_IN_NS), (unsigned long long)serial);
		vk_weave_sync_warn_throttled(c, buf);
	}
	return ok;
}

/*!
 * The depth-1 bound: wait the NEWEST chained frame (the top of layer_commit,
 * before c->mutex; a fill before its submits). Returns the time spent, so the
 * caller can account for it where the old host drain was accounted.
 */
static uint64_t
vk_weave_sync_wait_latest(struct comp_vk_native_compositor *c, const char *who)
{
	if (!c->wsync.created) {
		return 0;
	}
	const uint64_t t0 = os_monotonic_get_ns();
	os_mutex_lock(&c->wsync.mutex);
	const uint64_t serial = c->wsync.serial;
	os_mutex_unlock(&c->wsync.mutex);
	(void)vk_weave_sync_wait_serial(c, serial, VK_WEAVE_SYNC_WAIT_NS, who);
	const uint64_t d = os_monotonic_get_ns() - t0;
	os_mutex_lock(&c->wsync.mutex);
	const uint64_t ema = c->wsync.wait_prev_ema_ns;
	c->wsync.wait_prev_ema_ns = ema == 0 ? d : (ema * 7 + d) / 8;
	os_mutex_unlock(&c->wsync.mutex);
	return d;
}

/*!
 * Host-drain every queue a chain can span: the caller's, the DP's
 * (repaint_queue) and the app's (main_queue). The third matters when the
 * caller IS the runtime queue (a non-blocking serve): the previous frame's
 * post batch and present may have run on main_queue (a blocking serve), and
 * a reset that then destroys their semaphores must have seen them retire.
 * Failure paths only, so draining the app's queue too is acceptable.
 */
static void
vk_weave_sync_drain_queues(struct comp_vk_native_compositor *c, VkQueue queue)
{
	struct vk_bundle *vk = &c->vk;
	vk->vkQueueWaitIdle(queue);
	if (c->repaint_queue != VK_NULL_HANDLE && c->repaint_queue != queue) {
		vk->vkQueueWaitIdle(c->repaint_queue);
	}
	if (vk->main_queue->queue != VK_NULL_HANDLE && vk->main_queue->queue != queue &&
	    vk->main_queue->queue != c->repaint_queue) {
		vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
}

/*!
 * Recreate-on-drop (the slot contract), applied to every way of leaving the
 * chain part-way: drain both queues, retire every slot, destroy and recreate
 * every semaphore. c->mutex held (frame path), after the frame's present.
 *
 * Assumes that once the presenting queue is idle the present's own semaphore
 * wait has executed — queue operations execute in submission order, and the
 * target's recreate path destroys the swapchain on the same assumption.
 */
static void
vk_weave_sync_ring_reset(struct comp_vk_native_compositor *c, VkQueue queue, const char *why)
{
	struct vk_bundle *vk = &c->vk;
	if (!c->wsync.created) {
		return;
	}
	vk_weave_sync_drain_queues(c, queue);
	os_mutex_lock(&c->wsync.mutex);
	for (uint32_t i = 0; i < c->wsync.count; i++) {
		struct vk_weave_sync_slot *s = &c->wsync.slot[i];
		if (!vk_weave_sync_slot_retire_locked(c, s)) {
			// Its fence is pending despite the drain: leave its semaphores
			// alone (destroying objects with pending operations is worse than
			// a stale signal), drop its bookkeeping so no later wait pays the
			// bound for it again, and stop chaining for the session.
			vk_weave_sync_slot_abandon_locked(s);
			c->wsync.failed = true;
			continue;
		}
		vk_weave_sync_slot_destroy_sems(vk, s);
		if (!vk_weave_sync_slot_create_sems(vk, s)) {
			c->wsync.failed = true;
		}
	}
	os_mutex_unlock(&c->wsync.mutex);
	char buf[160];
	snprintf(buf, sizeof(buf), "weave-sync ring reset — %s; queues drained, semaphores recreated%s", why,
	         c->wsync.failed ? " (a slot would not retire: host-wait path from here on)" : "");
	vk_weave_sync_warn_throttled(c, buf);
	if (c->wsync.failed) {
		vk_weave_sync_log_mode(c, VK_WEAVE_SYNC_MODE_FALLBACK_RING);
	}
}

//! Teardown, after vkDeviceWaitIdle: nothing in the ring is pending.
static void
vk_weave_sync_ring_destroy(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	if (!c->wsync.created) {
		return;
	}
	for (uint32_t i = 0; i < c->wsync.count; i++) {
		struct vk_weave_sync_slot *s = &c->wsync.slot[i];
		s->in_flight = false;
		vk_weave_sync_slot_free_cmds(vk, s);
		vk_weave_sync_slot_destroy_sems(vk, s);
		if (s->fence != VK_NULL_HANDLE) {
			vk->vkDestroyFence(vk->device, s->fence, NULL);
			s->fence = VK_NULL_HANDLE;
		}
	}
	c->wsync.created = false;
	c->wsync.count = 0;
}

static void
vk_weave_sync_note_sub(struct xrt_swapchain *xsc, const struct xrt_sub_image *sub, uint64_t serial)
{
	if (xsc != NULL) {
		comp_vk_native_swapchain_note_read(xsc, sub->image_index, serial);
	}
}

/*!
 * wsync.mutex held, c->mutex held: tag every app swapchain image this
 * commit's GPU work reads with its serial. The weave's inputs that are
 * app-owned: the projection views (zero-copy: the DP samples them directly;
 * otherwise the renderer already blitted them, host-waited, before the
 * commit), window-space and Local2D images (composited in the pre/post
 * batches), zone views. Tagging a view the renderer already consumed costs
 * one already-signalled fence check at the app's next wait — nothing.
 */
static void
vk_weave_sync_note_layer_reads_locked(struct comp_vk_native_compositor *c, uint64_t serial)
{
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const struct comp_layer *l = &c->layer_accum.layers[i];
		const struct xrt_layer_data *d = &l->data;
		switch (d->type) {
		case XRT_LAYER_PROJECTION:
			for (uint32_t v = 0; v < d->view_count && v < XRT_MAX_VIEWS; v++) {
				vk_weave_sync_note_sub(l->sc_array[v], &d->proj.v[v].sub, serial);
			}
			break;
		case XRT_LAYER_PROJECTION_DEPTH:
			for (uint32_t v = 0; v < d->view_count && v < XRT_MAX_VIEWS; v++) {
				vk_weave_sync_note_sub(l->sc_array[v], &d->depth.v[v].sub, serial);
				vk_weave_sync_note_sub(l->sc_array[XRT_MAX_VIEWS + v], &d->depth.d[v].sub, serial);
			}
			break;
		case XRT_LAYER_ZONE_3D:
			for (uint32_t v = 0; v < d->view_count && v < XRT_MAX_VIEWS; v++) {
				vk_weave_sync_note_sub(l->sc_array[v], &d->zone_3d.proj.v[v].sub, serial);
			}
			break;
		case XRT_LAYER_QUAD: vk_weave_sync_note_sub(l->sc_array[0], &d->quad.sub, serial); break;
		case XRT_LAYER_CUBE: vk_weave_sync_note_sub(l->sc_array[0], &d->cube.sub, serial); break;
		case XRT_LAYER_CYLINDER: vk_weave_sync_note_sub(l->sc_array[0], &d->cylinder.sub, serial); break;
		case XRT_LAYER_EQUIRECT1: vk_weave_sync_note_sub(l->sc_array[0], &d->equirect1.sub, serial); break;
		case XRT_LAYER_EQUIRECT2: vk_weave_sync_note_sub(l->sc_array[0], &d->equirect2.sub, serial); break;
		case XRT_LAYER_WINDOW_SPACE:
			vk_weave_sync_note_sub(l->sc_array[0], &d->window_space.sub, serial);
			break;
		case XRT_LAYER_LOCAL_2D: vk_weave_sync_note_sub(l->sc_array[0], &d->local_2d.sub, serial); break;
		default: break;
		}
	}
}

//! #2356: bound on any wait for the commit-time window-space stamp.
#define VK_WS_STAMP_WAIT_NS (2ULL * U_TIME_1S_IN_NS)

/*!
 * #2356: ws_stamp.mutex held. Retire the in-flight commit-time stamp, waiting
 * its fence (bounded). Returns false only when it did not retire inside the
 * bound — the fence is then still pending and must not be reset or reused.
 */
static bool
vk_ws_stamp_retire_locked(struct comp_vk_native_compositor *c)
{
	if (!c->ws_stamp.in_flight) {
		return true;
	}
	struct vk_bundle *vk = &c->vk;
	const VkResult r = vk->vkWaitForFences(vk->device, 1, &c->ws_stamp.fence, VK_TRUE, VK_WS_STAMP_WAIT_NS);
	if (r == VK_TIMEOUT) {
		return false;
	}
	// Signalled, or the device is gone (nothing is coming back either way).
	vk->vkResetFences(vk->device, 1, &c->ws_stamp.fence);
	c->ws_stamp.in_flight = false;
	if (r != VK_SUCCESS) {
		U_LOG_E("#2356: waiting the window-space stamp fence failed: %d", r);
	}
	return true;
}

//! #2356 TRACE: fold @p d into an EMA (0 = no data yet).
static inline void
vk_ws_stamp_ema(uint64_t *ema, uint64_t d)
{
	*ema = *ema == 0 ? (d == 0 ? 1 : d) : (*ema * 7 + d) / 8;
}

static void
vk_ws_stamp_warn_timeout(const char *who)
{
	static uint64_t s_warn_ns = 0; // a GPU that is not coming back: throttle
	const uint64_t now = os_monotonic_get_ns();
	if (s_warn_ns == 0 || now - s_warn_ns > 5ULL * U_TIME_1S_IN_NS) {
		s_warn_ns = now;
		U_LOG_W(
		    "#2356: %s waited %llu ms for the window-space stamp and it has not retired — proceeding "
		    "(throttled to one line per 5 s)",
		    who, (unsigned long long)(VK_WS_STAMP_WAIT_NS / U_TIME_1MS_IN_NS));
	}
}

/*!
 * #2356: layer_commit, before renderer_draw rewrites the atlas. The previous
 * commit's serve has been drained by now, so a stamp still only RECORDED was
 * never submitted (its frame was dropped): it read nothing and is discarded.
 * One that was submitted is retired (normally already signalled — the serve
 * that followed it on the same queue was waited by the #2095 commit wait or
 * its own host waits). A timeout is logged; the next stamp then refuses to
 * reuse the pending fence and that frame falls back to the weave-time
 * composite.
 */
static void
vk_ws_stamp_retire_before_draw(struct comp_vk_native_compositor *c)
{
	const uint64_t t0 = os_monotonic_get_ns();
	os_mutex_lock(&c->ws_stamp.mutex);
	c->ws_stamp.pending_submit = false;
	const bool was_in_flight = c->ws_stamp.in_flight;
	const bool ok = vk_ws_stamp_retire_locked(c);
	os_mutex_unlock(&c->ws_stamp.mutex);
	if (!ok) {
		vk_ws_stamp_warn_timeout("layer_commit");
	}
#ifdef VK_MIDFRAME_FILL
	if (was_in_flight) {
		const uint64_t d = os_monotonic_get_ns() - t0;
		os_mutex_lock(&c->weave_hand.mutex);
		vk_ws_stamp_ema(&c->hand_async.ws_retire_ema_ns, d);
		os_mutex_unlock(&c->weave_hand.mutex);
	}
#else
	(void)t0;
	(void)was_in_flight;
#endif
}

/*!
 * #2356: a reader of the atlas off the serve's queue (the post-compose
 * capture) — wait a SUBMITTED stamp only; never discard a recorded one, whose
 * serve may still be about to run. Trigger-gated, so a host wait is fine.
 */
static void
vk_ws_stamp_wait_submitted(struct comp_vk_native_compositor *c)
{
	os_mutex_lock(&c->ws_stamp.mutex);
	const bool ok = vk_ws_stamp_retire_locked(c);
	os_mutex_unlock(&c->ws_stamp.mutex);
	if (!ok) {
		vk_ws_stamp_warn_timeout("atlas capture");
	}
}

#ifdef VK_MIDFRAME_FILL
static bool
vk_async_handoff_quiesce(struct comp_vk_native_compositor *c); // #1905, below
#endif

//! ws_stamp.mutex held: does the latest stamp read image @p index of @p xsc (UINT32_MAX = any)?
static bool
vk_ws_stamp_reads_locked(struct comp_vk_native_compositor *c, struct xrt_swapchain *xsc, uint32_t index)
{
	const uint64_t s = c->ws_stamp.serial;
	if (s == 0) {
		return false;
	}
	if (index != UINT32_MAX) {
		return comp_vk_native_swapchain_get_stamp_serial(xsc, index) == s;
	}
	for (uint32_t i = 0; i < xsc->image_count; i++) {
		if (comp_vk_native_swapchain_get_stamp_serial(xsc, i) == s) {
			return true;
		}
	}
	return false;
}

/*!
 * #2356: xrWaitSwapchainImage / swapchain destroy — hold the app off a layer
 * image the latest commit-time stamp reads until that stamp has retired on the
 * GPU. Only one stamp is ever outstanding, so an image tagged with an older
 * serial has already retired. A stamp that is only RECORDED (its serve has not
 * run yet) is waited by first letting the outstanding serve run (the #1905
 * quiesce: c->mutex is not held here); if the serve then did not submit it, it
 * read nothing and is discarded.
 */
static void
vk_ws_stamp_wait_image(struct comp_vk_native_compositor *c, struct xrt_swapchain *xsc, uint32_t index)
{
	const char *who = index == UINT32_MAX ? "swapchain destroy" : "xrWaitSwapchainImage";
	os_mutex_lock(&c->ws_stamp.mutex);
	bool reads = (c->ws_stamp.in_flight || c->ws_stamp.pending_submit || c->ws_stamp.recording) &&
	             vk_ws_stamp_reads_locked(c, xsc, index);
	const bool pending = reads && (c->ws_stamp.pending_submit || c->ws_stamp.recording);
	os_mutex_unlock(&c->ws_stamp.mutex);
	if (!reads) {
		return; // the common case
	}
	const uint64_t t0 = os_monotonic_get_ns();
#ifdef VK_MIDFRAME_FILL
	if (pending) {
		(void)vk_async_handoff_quiesce(c);
	}
#else
	(void)pending;
#endif
	os_mutex_lock(&c->ws_stamp.mutex);
	if (c->ws_stamp.pending_submit && vk_ws_stamp_reads_locked(c, xsc, index)) {
		c->ws_stamp.pending_submit = false; // never submitted: nothing reads the image
	}
	bool ok = true;
	if (c->ws_stamp.in_flight && vk_ws_stamp_reads_locked(c, xsc, index)) {
		ok = vk_ws_stamp_retire_locked(c);
	}
	os_mutex_unlock(&c->ws_stamp.mutex);
	if (!ok) {
		vk_ws_stamp_warn_timeout(who);
	}
#ifdef VK_MIDFRAME_FILL
	const uint64_t d = os_monotonic_get_ns() - t0;
	os_mutex_lock(&c->weave_hand.mutex);
	c->hand_async.win_ws_img_waits++;
	vk_ws_stamp_ema(&c->hand_async.ws_img_wait_ema_ns, d);
	os_mutex_unlock(&c->weave_hand.mutex);
#else
	(void)t0;
#endif
}

#ifdef VK_MIDFRAME_FILL
/*!
 * #2356: the serve's first act for a frame whose window-space composite was
 * decided at commit — RECORD it (from this frame's published layer state) and
 * submit it on @p queue (the runtime queue: see serve_rt), so queue order puts
 * it ahead of everything this weave submits. c->mutex held (the serve), weave
 * thread — the same thread the weave-time composite always recorded on, so the
 * blend caches keep a single user. On any failure the stamp is discarded: this
 * one frame is woven without its overlay, and nothing reads the app's image.
 *
 * TRACE: ws_rec_ema / ws_end_ema / ws_sub_ema, plus the per-probe split
 * (enum vk_ws_prof) as ws_prof EMAs.
 */
static void
vk_ws_stamp_submit_for_serve(struct comp_vk_native_compositor *c, VkQueue queue)
{
	struct vk_bundle *vk = &c->vk;
	os_mutex_lock(&c->ws_stamp.mutex);
	if (!c->ws_stamp.pending_submit) {
		os_mutex_unlock(&c->ws_stamp.mutex);
		return;
	}
	c->ws_stamp.pending_submit = false;
	const VkCommandBuffer cmd = c->ws_stamp.cmd;
	if (cmd == VK_NULL_HANDLE || c->renderer == NULL) {
		os_mutex_unlock(&c->ws_stamp.mutex);
		return;
	}
	// Record and submit without the mutex: every xrWaitSwapchainImage takes it.
	// cmd, pool and fence have this thread as their only user meanwhile (the
	// next commit drains this serve before it touches them).
	c->ws_stamp.recording = true;
	os_mutex_unlock(&c->ws_stamp.mutex);

	for (uint32_t i = 0; i < ARRAY_SIZE(c->ws_stamp.prof); i++) {
		c->ws_stamp.prof[i] = 0;
	}
	c->ws_stamp.prof_on = true;
	vk_ws_prof(c, VK_WS_PROF_START);
	bool ok = vk->vkResetCommandBuffer(cmd, 0) == VK_SUCCESS;
	VkCommandBufferBeginInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	ok = ok && vk->vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS;
	VkResult res = VK_ERROR_UNKNOWN;
	if (ok) {
		/*
		 * Full barriers either side. Before: anything still reading the
		 * atlas on this queue (a fill's crop or DP pass) completes first —
		 * the composite's own first barrier only waits the fragment stage.
		 * After: the crop (transfer), the transparency probe and the DP,
		 * whatever stage they read in, see the composited atlas — the
		 * composite's own last barrier only makes it visible to the fragment
		 * stage, which was enough when it shared the weave's command buffer.
		 */
		const VkMemoryBarrier full = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
		                         1, &full, 0, NULL, 0, NULL);
		vk_ws_prof(c, VK_WS_PROF_BEGUN);
		uint32_t atlas_w = 0, atlas_h = 0;
		comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w, &atlas_h);
		vk_compositor_render_window_space_into_atlas(
		    c, cmd, (VkImage)(uintptr_t)comp_vk_native_renderer_get_atlas_image(c->renderer),
		    (VkImageView)(uintptr_t)comp_vk_native_renderer_get_atlas_view(c->renderer), atlas_w, atlas_h,
		    c->eff_layout.tile_w, c->eff_layout.tile_h, c->eff_layout.cols, c->eff_layout.rows);
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
		                         1, &full, 0, NULL, 0, NULL);
		const uint64_t t_rec1 = os_monotonic_get_ns();
		ok = vk->vkEndCommandBuffer(cmd) == VK_SUCCESS;
		vk_ws_prof(c, VK_WS_PROF_END);
		const uint64_t t_end = os_monotonic_get_ns();
		if (ok) {
			VkSubmitInfo si = {
			    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			    .commandBufferCount = 1,
			    .pCommandBuffers = &cmd,
			};
			res = comp_vk_native_queue_submit_retry(vk, queue, &si, c->ws_stamp.fence, "ws-stamp");
		}
		const uint64_t t_sub = os_monotonic_get_ns();
		os_mutex_lock(&c->ws_stamp.mutex);
		c->ws_stamp.in_flight = res == VK_SUCCESS;
		os_mutex_unlock(&c->ws_stamp.mutex);

		// TRACE (weave_hand.mutex is a leaf; ws_stamp.mutex is never taken under it).
		const uint64_t *pr = c->ws_stamp.prof;
		os_mutex_lock(&c->weave_hand.mutex);
		vk_ws_stamp_ema(&c->hand_async.ws_rec_ema_ns, t_rec1 - pr[VK_WS_PROF_START]);
		vk_ws_stamp_ema(&c->hand_async.ws_end_ema_ns, t_end - t_rec1);
		vk_ws_stamp_ema(&c->hand_async.ws_sub_ema_ns, t_sub - t_end);
		// Each probe's share: from the previous probe that was reached.
		uint64_t prev = pr[VK_WS_PROF_START];
		for (uint32_t i = VK_WS_PROF_BEGUN; i <= VK_WS_PROF_END; i++) {
			if (pr[i] != 0 && prev != 0 && pr[i] >= prev) {
				vk_ws_stamp_ema(&c->hand_async.ws_prof_ema_ns[i], pr[i] - prev);
				prev = pr[i];
			}
		}
		os_mutex_unlock(&c->weave_hand.mutex);
	}
	c->ws_stamp.prof_on = false;
	os_mutex_lock(&c->ws_stamp.mutex);
	c->ws_stamp.recording = false;
	os_mutex_unlock(&c->ws_stamp.mutex);

	if (res != VK_SUCCESS) {
		static bool s_logged = false;
		if (!s_logged) {
			s_logged = true;
			U_LOG_W(
			    "#2356: window-space stamp record/submit failed (%d) — that frame is woven without its "
			    "overlay",
			    res);
		}
	}
}
#endif

void
comp_vk_native_compositor_wait_swapchain_read(struct comp_vk_native_compositor *c,
                                              struct xrt_swapchain *xsc,
                                              uint32_t index)
{
	if (c == NULL || xsc == NULL) {
		return;
	}
	// #2356: the commit-time window-space stamp (not part of the #2095 ring).
	vk_ws_stamp_wait_image(c, xsc, index);

	// The hub route's deferred compose (no-op unless one reads this image and
	// has not retired).
	if (c->renderer != NULL) {
		comp_vk_native_renderer_wait_image_read(c->renderer, xsc, index);
	}

	// `created` is set once, under c->mutex, by the first chained frame; the
	// app thread reads it bare. Benign: an image can only have been tagged
	// by a chained frame, and that frame's commit happens-before the app's
	// next wait on the image (the hand-off wait, or the same thread).
	if (!c->wsync.created) {
		return;
	}
	uint64_t serial = 0;
	os_mutex_lock(&c->wsync.mutex);
	if (index == UINT32_MAX) {
		for (uint32_t i = 0; i < xsc->image_count; i++) {
			const uint64_t s = comp_vk_native_swapchain_get_read_serial(xsc, i);
			serial = s > serial ? s : serial;
		}
	} else {
		serial = comp_vk_native_swapchain_get_read_serial(xsc, index);
	}
	os_mutex_unlock(&c->wsync.mutex);
	if (serial != 0) {
		(void)vk_weave_sync_wait_serial(c, serial, VK_WEAVE_SYNC_WAIT_NS,
		                                index == UINT32_MAX ? "swapchain destroy" : "xrWaitSwapchainImage");
	}
}

/*
 * ── XR_DXR_depth_budget: rear depth budget (weave thread) ────────────────────
 *
 * A transparent app composites over the LIVE desktop, so anything it draws
 * behind the display plane occludes pixels that sit at zero disparity. Apps
 * avoid that today by clipping at the plane and throwing all rear depth away.
 * The conflict is only visible over a background with HORIZONTAL luminance
 * structure, so the runtime watches the desktop the DP already captures and
 * hands the app a budget instead of a blanket rule (ADR-040).
 *
 * Everything that is NOT the typed vtable call lives in comp_rear_budget, so
 * this backend and the D3D11 one run the SAME policy rather than two that look
 * alike. What is here is the choice of SLOT.
 *
 * ## Which display processor holds the pixels
 *
 * Whichever one is WEAVING this session, because that is the one running the
 * desktop capture the preview is a downsample of:
 *
 * - normally the Vulkan DP on the app's own adapter, and
 * - under the #918 output-device split, the D3D11 DP on the SCANOUT adapter
 *   (`c->split`), where `c->display_processor` is not weaving and not
 *   capturing.
 *
 * The split is not a corner: ADR-039 defaults it ON at every tier, so on a
 * hybrid iGPU/dGPU box EVERY Vulkan session takes it. Treating it as a
 * carve-out would have meant the feature never firing on the shipping Vulkan
 * path at all.
 *
 * The policy itself does not care which slot answered — it lives on the
 * compositor, not on either display processor — so a session that RETIRES the
 * split mid-flight (the only direction that transition runs; Stage A is
 * create-time only) keeps its dwell, its ramp and its published value and
 * simply starts asking the Vulkan slot from the next frame on. For the same
 * reason the arm/latch in comp_vk_native_compositor_set_rear_budget_requested
 * is independent of which arm is live: it tests `requested && transparent`,
 * neither of which is a placement fact.
 *
 * ## Once per APP frame
 *
 * Three call sites, exactly one of which runs per commit, and each excludes the
 * replay tick the same way:
 *
 * - the windowed Vulkan site, inside vk_dp_weave_and_present, skipped on
 *   `is_repaint`,
 * - the split site, after the `is_repaint=false` comp_hub_d3d11_weave_and_present
 *   in layer_commit (the repaint thread's call passes `is_repaint=true` and does
 *   not tick),
 * - the shared-texture site, which has no repaint at all.
 *
 * A repaint replays RENDERING only: it must never advance a per-frame state
 * machine, or the ramp would run off the weave rate rather than the app rate.
 */
static void
vk_rear_budget_tick(struct comp_vk_native_compositor *c)
{
	if (!comp_rear_budget_is_running(&c->rear_budget)) {
		return;
	}

	const uint64_t now_ns = os_monotonic_get_ns();

	// Two cadences on purpose. The DP poll + analysis is throttled to the
	// capture rate: re-reading an unchanged preview is wasted work. The policy
	// update + publish runs EVERY app frame, because the app applies the
	// published far offset as-is and the ramps must advance per frame or the
	// clip plane steps in a handful of visible jumps instead of sliding.
	struct xrt_dp_background_preview pv;
	xrt_dp_background_preview_init(&pv);
	const bool polled = comp_rear_budget_should_poll(&c->rear_budget, now_ns);

	/*
	 * The guard is not decoration: `split` is a WINDOWS-ONLY member of this
	 * struct (the whole #918 block is), so an unguarded read is a compile error
	 * on Linux, macOS and Android — which is exactly how CI caught it.
	 */
	bool got = false;
	if (polled) {
#ifdef XRT_OS_WINDOWS
		if (c->split != NULL) {
			got = comp_hub_d3d11_get_background_preview(c->split, &pv);
		}
#endif
		if (!got && c->display_processor != NULL) {
			got = xrt_display_processor_vk_get_background_preview(
			    (struct xrt_display_processor_vk *)c->display_processor, &pv);
		}
	}

	comp_rear_budget_tick(&c->rear_budget, got ? &pv : NULL, polled, c->transparent_background, now_ns);
}

/*!
 * XR_DXR_depth_budget v2 — hand the runner THIS frame's 3D display zones so it
 * can clamp the app's content-bounds ROI to them (#1365).
 *
 * Reads the SAME accumulator the wish raster and the masked composite read, so
 * this is a second reader of the frame's zone authority and never a second
 * channel. Only XRT_LAYER_ZONE_3D counts: a Local2D layer is a 2D band the DP
 * never weaves, and measuring the desktop behind one is exactly the bug.
 *
 * Called once per APP frame from layer_commit, unconditionally: a frame with no
 * zones must publish ZERO zones (the whole canvas is the 3D zone), not leave
 * the previous frame's list standing.
 *
 * Caller holds c->mutex.
 */
static void
vk_publish_rear_budget_zones(struct comp_vk_native_compositor *c)
{
	if (!comp_rear_budget_is_running(&c->rear_budget)) {
		return;
	}

	// The client-window region the zone rects are expressed in. On Windows
	// that is the app window; elsewhere (desktop Linux/XCB) the target is
	// window-sized already.
	uint32_t win_w = 0, win_h = 0;
#ifdef XRT_OS_WINDOWS
	// Under a texture target binding that region is the target (ADR-060).
	if (!vk_client_geometry(c, &win_w, &win_h, NULL, false)) {
		win_w = 0;
		win_h = 0;
	}
#endif
	if ((win_w == 0 || win_h == 0) && c->target != NULL) {
		comp_vk_native_target_get_dimensions(c->target, &win_w, &win_h);
	}

	struct u_bg_rect_norm zones[COMP_REAR_BUDGET_MAX_ZONES];
	uint32_t count = 0;
	// No resolvable region ⟹ no window-normalised space to express the zones
	// in, so publish none and leave the ROI exactly as v2 had it. A guessed
	// denominator would clamp to the wrong strip of the window.
	if (win_w > 0 && win_h > 0) {
		for (uint32_t i = 0; i < c->layer_accum.layer_count && count < COMP_REAR_BUDGET_MAX_ZONES; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				continue;
			}
			const struct xrt_rect r = c->layer_accum.layers[i].data.zone_3d.rect;
			zones[count].u0 = (float)r.offset.w / (float)win_w;
			zones[count].v0 = (float)r.offset.h / (float)win_h;
			zones[count].u1 = (float)(r.offset.w + r.extent.w) / (float)win_w;
			zones[count].v1 = (float)(r.offset.h + r.extent.h) / (float)win_h;
			count++;
		}
	}

	comp_rear_budget_set_zone_rects(&c->rear_budget, zones, count, os_monotonic_get_ns());
}

/*!
 * #1394: how many dropped-frame RUNS log verbatim before the 5 s throttle takes
 * over. Sized so a realistic episode (measured: 17 drops across 8 forced trials,
 * every one of run length 1) is reported in full.
 *
 * Worst case is drop/good alternation, where a run starts every SECOND frame:
 * at 60 Hz that is 30 runs/s, so the verbose budget is 64 WARN lines (a
 * run-start and a recovered line per run) spread over ~1.07 s, after which both
 * lines fall to one per 5 s. Bounded and short-lived, never per-frame.
 */
#define DXR_DROP_VERBOSE_RUNS 32

/*
 * ── Lazy transparency ────────────────────────────────────────────────────────
 *
 * A session declares transparency CAPABILITY at xrCreateSession, because the
 * window visual and the swapchain alpha mode are fixed there. Whether the
 * content is transparent is a per-frame fact nobody declares: an app that
 * starts opaque and offers a transparent-background toggle submits the same
 * layers, flags and blend mode either way — only the pixels' alpha differs.
 * Before this, such an app paid for the DP's whole transparency machinery on
 * every opaque frame: on Leia/Linux a full-panel mutter ScreenCast over
 * PipeWire re-uploaded each frame, plus the compose-under and alpha-gate
 * passes.
 *
 * Layering (separation-of-concerns: the runtime owns policy, the DP owns
 * pixels, the same split as the rear depth budget):
 * - the runtime MEASURES, on the atlas it hands process_atlas, whether any
 *   alpha < 1 is present (comp_vk_native_alpha_probe),
 * - comp_lazy_transparency DEBOUNCES that (active on the first transparent
 *   frame, idle after a run of opaque ones),
 * - the DP DECIDES what idle means for its resources
 *   (xrt_display_processor_vk::set_transparency_active).
 *
 * Engaged only when the session is transparency-capable, the DP implements the
 * slot, and the frame reaches the DP through vk_dp_weave_and_present. Scoped to
 * desktop Linux for now: the Windows #918 split and the shared-texture path
 * weave through other call sites that do not run the probe, and a DP told
 * "idle" there would never hear "active" again.
 */
static void
vk_lazy_transparency_setup(struct comp_vk_native_compositor *c, bool transparent_background)
{
	c->lazy.engaged = false;
#ifdef XRT_OS_LINUX_DESKTOP
	struct xrt_display_processor_vk *dp_vk = (struct xrt_display_processor_vk *)c->display_processor;
	if (!transparent_background || c->has_shared_texture) {
		return;
	}
	if (!xrt_display_processor_vk_supports_transparency_active(dp_vk)) {
		U_LOG_W(
		    "lazy transparency: display processor has no set_transparency_active slot — "
		    "transparency stays active for the whole session");
		return;
	}
	if (!debug_get_bool_option_lazy_transparency()) {
		U_LOG_W(
		    "lazy transparency: disabled (DXR_LAZY_TRANSPARENCY=0) — transparency stays active "
		    "for the whole session");
		return;
	}
	if (c->alpha_probe == NULL) {
		c->alpha_probe = comp_vk_alpha_probe_create(&c->vk);
	}
	if (c->alpha_probe == NULL) {
		return; // logged by the probe
	}
	// Declare IDLE before the DP enables transparency, so a DP that starts a
	// capture on enable defers it until the content is actually transparent.
	xrt_display_processor_vk_set_transparency_active(dp_vk, false);
	comp_lazy_transparency_engage(&c->lazy, 0);
	U_LOG_W(
	    "lazy transparency: engaged — the DP idles its transparency work until a frame carries "
	    "alpha < 1, and again after %u consecutive opaque frames",
	    c->lazy.idle_after);
#else
	(void)transparent_background;
#endif
}

/*!
 * Once per APP frame (never on a repaint), before process_atlas: consume the
 * previous frame's probe verdict, forward any transition to the DP, then probe
 * this frame's atlas. The verdict lags one frame, so the first transparent
 * frame after an idle stretch is woven with the DP still idle.
 */
static void
vk_lazy_transparency_frame(struct comp_vk_native_compositor *c,
                           VkCommandBuffer cmd,
                           VkImageView atlas_view,
                           uint32_t content_w,
                           uint32_t content_h)
{
	if (!c->lazy.engaged || c->alpha_probe == NULL) {
		return;
	}
	struct comp_vk_alpha_probe_result r;
	if (comp_vk_alpha_probe_read(c->alpha_probe, &r)) {
		const enum comp_lazy_transparency_transition t =
		    comp_lazy_transparency_update(&c->lazy, r.transparent_blocks != 0);
		if (t != COMP_LAZY_TRANSPARENCY_NONE) {
			const bool active = (t == COMP_LAZY_TRANSPARENCY_TO_ACTIVE);
			xrt_display_processor_vk_set_transparency_active(
			    (struct xrt_display_processor_vk *)c->display_processor, active);
			// A transition is a user-visible state change (a transparency
			// toggle), debounced to at most one per second of opaque content:
			// lifecycle-rare, so WARN is the right level.
			if (active) {
				U_LOG_W("lazy transparency: ACTIVE — %u/%u sample blocks carry alpha < 1",
				        r.transparent_blocks, r.total_blocks);
			} else {
				U_LOG_W("lazy transparency: IDLE — content opaque for %u frames", c->lazy.idle_after);
			}
		}
	}
	comp_vk_alpha_probe_record(c->alpha_probe, cmd, atlas_view, content_w, content_h);
}

static xrt_result_t
vk_dp_weave_and_present(struct comp_vk_native_compositor *c,
                        bool is_repaint,
                        bool zero_copy,
                        uint64_t zc_image_u64,
                        uint64_t zc_view_u64,
                        int32_t zc_format,
                        uint32_t zc_width,
                        uint32_t zc_height,
                        uint32_t tgt_width,
                        uint32_t tgt_height,
                        bool ftime,
                        uint64_t *fp,
                        bool *out_skip_frame)
{
	//! #1748: the position this weave's frame is woven for (move sync).
	bool ms_tag = false;
	int32_t ms_tag_x = 0, ms_tag_y = 0;

	/*
	 * #902 cadence census. Every weave — app frame and repaint alike — passes
	 * through here, so this is the one place the OUTPUT stream can be split by
	 * kind.
	 *
	 * The question it answers: with the panel provably pinned (Settings-UI 60
	 * Hz, grid sees a single refresh value all run) the interval CoV is still
	 * ~47%. Three candidates — app delivery, repaint scheduling, or the two
	 * INTERLEAVING badly — and they are indistinguishable from the combined
	 * on-screen interval alone. A stream can have the right rate and the wrong
	 * spacing: repaints that land just after an app frame instead of midway
	 * between them produce exactly this signature, and no amount of counting
	 * weaves reveals it.
	 *
	 * Reports mean and SD per kind, plus the app->repaint phase, i.e. where in
	 * the app's own interval the repaint actually fell (0.5 = ideally midway).
	 */
	if (dxr_weave_cadence_trace()) {
		static uint64_t last_any_ns = 0, last_app_ns = 0;
		static double s_any = 0, q_any = 0, s_app = 0, q_app = 0, s_ph = 0, q_ph = 0;
		static uint32_t n_any = 0, n_app = 0, n_rep = 0, n_ph = 0;
		static uint64_t last_report_ns = 0;
		const uint64_t t = os_monotonic_get_ns();

		if (last_any_ns != 0) {
			const double d = (double)(t - last_any_ns) / 1e6;
			if (d > 0.0 && d < 500.0) {
				n_any++;
				s_any += d;
				q_any += d * d;
			}
		}
		last_any_ns = t;

		if (!is_repaint) {
			if (last_app_ns != 0) {
				const double d = (double)(t - last_app_ns) / 1e6;
				if (d > 0.0 && d < 500.0) {
					n_app++;
					s_app += d;
					q_app += d * d;
				}
			}
			last_app_ns = t;
		} else {
			n_rep++;
			// Phase of this repaint within the app's current interval, using
			// the app's measured mean as the denominator. >1 means the app is
			// late, which is itself informative.
			if (last_app_ns != 0 && n_app > 4) {
				const double mean_app = s_app / (double)n_app;
				if (mean_app > 0.0) {
					const double ph = ((double)(t - last_app_ns) / 1e6) / mean_app;
					if (ph > 0.0 && ph < 4.0) {
						n_ph++;
						s_ph += ph;
						q_ph += ph * ph;
					}
				}
			}
		}

		if (last_report_ns == 0) {
			last_report_ns = t;
		} else if (t - last_report_ns > (5ULL * 1000 * 1000 * 1000) && n_any > 8) {
			const double m_any = s_any / n_any;
			const double sd_any = sqrt(q_any / n_any - m_any * m_any);
			const double m_app = n_app > 1 ? s_app / n_app : 0.0;
			const double sd_app = n_app > 1 ? sqrt(q_app / n_app - m_app * m_app) : 0.0;
			const double m_ph = n_ph > 0 ? s_ph / n_ph : 0.0;
			const double sd_ph = n_ph > 0 ? sqrt(q_ph / n_ph - m_ph * m_ph) : 0.0;
			U_LOG_W("#902 CADENCE: all n=%u mean %.2f ms SD %.2f (CoV %.0f%%) | "
			        "app n=%u mean %.2f ms SD %.2f (CoV %.0f%%) | repaints=%u | "
			        "repaint phase %.2f SD %.2f (0.5=midway)",
			        n_any, m_any, sd_any, 100.0 * sd_any / (m_any > 0 ? m_any : 1),
			        n_app, m_app, sd_app, 100.0 * sd_app / (m_app > 0 ? m_app : 1), n_rep,
			        m_ph, sd_ph);
			s_any = q_any = s_app = q_app = s_ph = q_ph = 0;
			n_any = n_app = n_rep = n_ph = 0;
			last_report_ns = t;
		}
	}

	struct vk_bundle *vk = &c->vk;
	xrt_result_t xret = XRT_SUCCESS;

	/*
	 * #868: every submit and the present below go to THIS queue. The app frame
	 * uses the app's queue (the one it handed us); a repaint uses the
	 * runtime-owned one where the driver gave us one. They must never be the
	 * same object UNSERIALIZED: a VkQueue is externally synchronised, and the
	 * runtime cannot serialise the app's own submits from outside the call —
	 * sharing it bare is undefined behaviour, measured as
	 * VK_ERROR_DEVICE_LOST.
	 *
	 * #902 shared-queue tier: on single-graphics-queue GPUs (Intel iGPUs,
	 * AMD) there IS no runtime-owned queue — the repaint then submits on the
	 * app's queue, made safe by VK_LAYER_DXR_queue_lock serializing every
	 * vkQueue* call per-queue INSIDE the call, app's own submits included.
	 * The repaint loop only starts in this mode after resolving the layer's
	 * marker on the device (see repaint.shared_queue).
	 */
	VkQueue queue =
	    (is_repaint && c->repaint_queue != VK_NULL_HANDLE) ? c->repaint_queue : vk->main_queue->queue;
#ifdef VK_MIDFRAME_FILL
	/*
	 * #1905 ask 2: a NON-BLOCKING app weave goes to the runtime-owned queue
	 * too. Measured on the Lume phone with it on the app's queue: the app had
	 * already submitted its next frame there, so the acquire's
	 * vkQueueWaitIdle, the pre-DP flush's vkQueueWaitIdle and the frame-fence
	 * wait all queued behind the app's GPU work — the serve took ~22 ms wall,
	 * the app's next post was always pending when it ended, and every fill
	 * yielded (fills 28/s -> 0, GetFace 54 -> 32 Hz).
	 *
	 * Safe to move: the atlas is complete on the host before the request is
	 * posted (renderer_draw waits its own submit on the app thread), both
	 * queues are the same family (no ownership transfer), and fills already
	 * sample that same atlas from this queue. The DP was created against this
	 * queue (#868, vk_make_dp_vk), so the vendor weave's own submits are here
	 * already. Fills run on this thread, so the queue holds only this serve's
	 * work and its waits drain nothing of the app's. The non-blocking switch
	 * requires a runtime-owned queue (dxr_async_handoff_resolve).
	 */
	//
	// #2356: and so does ANY serve of a frame whose window-space layers were
	// composited at commit — that composite was submitted on the runtime
	// queue, and queue order on it is what orders it before this weave. A
	// blocking serve (the #1962 fallback) is safe there for the same reason
	// as a non-blocking one, and its requester is parked meanwhile.
	const bool serve_rt = !is_repaint && (c->hand_async.serving || c->ws_composited_at_commit) &&
	                      c->repaint_queue != VK_NULL_HANDLE && c->repaint_cmd_pool != VK_NULL_HANDLE;
	if (serve_rt) {
		queue = c->repaint_queue;
	}
	// #2356: this frame's window-space stamp, recorded at commit, goes first
	// on this queue — ahead of the acquire, the crop and the DP.
	if (!is_repaint && c->ws_composited_at_commit) {
		vk_ws_stamp_submit_for_serve(c, queue);
	}
#endif

	// Re-sync the output surface against the live ANativeWindow (Android).
	// On background→card the SurfaceView's surface is destroyed; presenting
	// to that dead window wedges the render thread (Adreno never reports
	// VK_ERROR_OUT_OF_DATE_KHR there) and the OS freezes the process. Skip
	// acquire/present entirely while no surface exists, and pick up the new
	// surface on resume. No-op on non-Android. #507
	enum comp_vk_native_target_surface_state sstate =
	    comp_vk_native_target_sync_surface(c->target);
	if (sstate == COMP_VK_NATIVE_TARGET_SURFACE_LOST) {
		*out_skip_frame = true;
		return XRT_SUCCESS;
	}

	/*
	 * #2095 / ADR-055 — does THIS frame run on the GPU semaphore chain?
	 *
	 * Only an app frame (not a fill) against a self-submitting DP, with the
	 * switch on, the DP not having declined the slot, and a ring slot that
	 * has retired. `ws` is the slot for the frame; `ws_chain` says the chain
	 * is still intact (it drops to false at the first thing that cannot be
	 * chained — a declined arm, a dropped weave, a failed submit — and the
	 * frame finishes on the host-wait path); `ws_done` says the chained post
	 * batch was submitted on the slot, so the slot is in flight and the
	 * present may wait its semaphore. A slot that was taken and not completed
	 * is drained and its semaphores recreated after the present (a stranded
	 * signal on a binary semaphore would poison its next use).
	 */
	struct vk_weave_sync_slot *ws = NULL;
	bool ws_chain = false;
	bool ws_acq_signalled = false; // ws->image_available carries this frame's acquire
	bool ws_armed = false;         // the DP took set_weave_sync for this frame
	bool ws_done = false;
	const char *ws_fail = NULL; // why the chain was left part-way, for the reset log
	if (is_repaint) {
		// A fill's depth-1 wait on the last chained app frame runs in
		// vk_repaint_thread BEFORE it takes c->mutex (#1264 S1: no GPU wait
		// under the compositor lock), not here.
	} else if (c->display_processor != NULL && xrt_display_processor_is_self_submitting(c->display_processor)) {
		bool ws_skip = false;
		ws = vk_weave_sync_take_slot(c, &ws_skip);
		ws_chain = ws != NULL;
		if (ws_skip) {
			// The slot to reuse did not retire inside the bound: a GPU that
			// is not coming back (device loss, a hung vendor submit). Nothing
			// below could present through it either; fail this frame
			// cleanly rather than reuse a pending fence.
			*out_skip_frame = true;
			return XRT_SUCCESS;
		}
		if (ws != NULL) {
			// Tag the app images this frame's GPU work reads with its serial
			// NOW, so a tagged xrWaitSwapchainImage covers the whole window
			// from the pre batch on (see vk_weave_sync_wait_serial for the
			// taken-but-not-submitted case).
			os_mutex_lock(&c->wsync.mutex);
			vk_weave_sync_note_layer_reads_locked(c, ws->serial);
			os_mutex_unlock(&c->wsync.mutex);
		}
	}

	uint32_t target_index;
	xret = comp_vk_native_target_acquire_ex(c->target, &target_index, queue, is_repaint,
	                                        ws != NULL ? ws->image_available : VK_NULL_HANDLE,
	                                        ws != NULL ? &ws_acq_signalled : NULL);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Failed to acquire target");
		if (ws != NULL) {
			// The slot is not known clean: a SUBOPTIMAL first acquire that
			// then failed its recreate, or a driver that signalled on an
			// error path, leaves image_available signalled. Reset rather
			// than reason about which — this is an error path.
			vk_weave_sync_ring_reset(c, queue, "acquire failed");
		}
		return xret;
	}

	/*
	 * #602: the acquire above may have rebuilt the swapchain itself
	 * (VK_ERROR_OUT_OF_DATE_KHR) — a recreate begin_frame never sees, and so
	 * never told the DP about. Catch every generation change here, whichever
	 * path produced it, BEFORE anything is recorded against the new images.
	 * See dp_notified_target_generation for what a missed notification costs.
	 *
	 * Safe to destroy DP objects at this point: both recreate paths drain the
	 * device, and this runs under the compositor lock on both callers.
	 */
	{
		uint32_t tgen = comp_vk_native_target_get_generation(c->target);
		if (tgen != c->dp_notified_target_generation) {
			c->dp_notified_target_generation = tgen;
			// The window-space (HUD) atlas framebuffers are keyed by image view;
			// a recreate can recycle those handles. Both recreate paths drained the
			// device, so destroying here is safe.
			for (uint32_t i = 0; i < COMP_VK_DEPOSIT_RING; i++) {
				if (c->atlas_ws_fb_ring[i] != VK_NULL_HANDLE) {
					c->vk.vkDestroyFramebuffer(c->vk.device, c->atlas_ws_fb_ring[i], NULL);
					c->atlas_ws_fb_ring[i] = VK_NULL_HANDLE;
				}
				c->atlas_ws_fb_ring_view[i] = VK_NULL_HANDLE;
			}
			c->atlas_ws_fb = VK_NULL_HANDLE;
			if (c->display_processor != NULL) {
				xrt_display_processor_vk_notify_target_recreated(
				    (struct xrt_display_processor_vk *)c->display_processor, tgen);
			}
		}
	}

	/*
	 * #911: that same acquire-side recreate can come back at a DIFFERENT SIZE
	 * — entering or leaving fullscreen is exactly that — and BOTH callers
	 * sampled tgt_width/tgt_height before calling us. Everything below is
	 * sized from that pair, including this frame's target framebuffer.
	 *
	 * Building a 3840x2160 framebuffer over a freshly created 1280x720
	 * attachment is not a cosmetic mismatch, it is a hard GPU fault: the next
	 * vkQueueSubmit returns VK_ERROR_DEVICE_LOST and the app spins in the
	 * failure path forever with the last frame frozen on the panel. Validation
	 * names it exactly — VUID-VkFramebufferCreateInfo-flags-04533/04534,
	 * "attachment has width 1280 smaller than the corresponding framebuffer
	 * width 3840" — immediately before the device dies.
	 *
	 * Once the acquire has returned, the target is the only authority on its
	 * own size, so re-read it. The layout/atlas state derived from the old
	 * size is stale for this one frame and the DP stretches over the
	 * difference; the next frame recomputes it. One slightly-wrong frame beats
	 * a lost device.
	 */
	if (c->target != NULL) {
		uint32_t live_w = 0, live_h = 0;
		comp_vk_native_target_get_dimensions(c->target, &live_w, &live_h);
		if (live_w != 0 && live_h != 0 && (live_w != tgt_width || live_h != tgt_height)) {
			static bool resize_logged = false;
			if (!resize_logged) {
				resize_logged = true;
				U_LOG_W("#911: target resized under the weave (%ux%u -> %ux%u) — the "
				        "acquire recreated the swapchain after this frame was sized; "
				        "using the live dimensions",
				        tgt_width, tgt_height, live_w, live_h);
			}
			tgt_width = live_w;
			tgt_height = live_h;
		}
	}

	// #868: a repaint records from its OWN pool — see repaint_cmd_pool.
	VkCommandPool cmd_pool = is_repaint && c->repaint_cmd_pool != VK_NULL_HANDLE
	                             ? c->repaint_cmd_pool
	                             : (VkCommandPool)(uintptr_t)comp_vk_native_renderer_get_cmd_pool(c->renderer);
#ifdef VK_MIDFRAME_FILL
	// #1905 ask 2: and its own pool — the renderer's belongs to the app
	// thread (renderer_draw, the zone-mask API).
	if (serve_rt) {
		cmd_pool = c->repaint_cmd_pool;
	}
#endif

	VkCommandBufferAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};

	VkCommandBuffer cmd;
	VkFramebuffer target_fb = VK_NULL_HANDLE;
	/*
	 * #1394: set when the DP reports that this frame never became pixels. It
	 * suppresses the overlays, the present COUNT and the timing flush — but
	 * NOT the present itself. See the drop branch after process_atlas for why
	 * the present has to happen anyway.
	 */
	bool frame_dropped = false;
	VkResult res = vk->vkAllocateCommandBuffers(vk->device, &alloc_info, &cmd);
	if (res == VK_SUCCESS) {
		VkCommandBufferBeginInfo begin_info = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};
		vk->vkBeginCommandBuffer(cmd, &begin_info);

		uint64_t target_image, target_view;
		comp_vk_native_target_get_current_image(c->target, &target_image, &target_view);
		{
			// #879: name the images WE own, so the VkImage handle in a validation
			// error can be ATTRIBUTED rather than assumed. The same correlation
			// identified the queue in #868, and the assumption that
			// oldLayout-01197 concerns the TARGET has never been checked — the
			// render pass the DP actually exposes ends in PRESENT_SRC_KHR, so the
			// runtime's assumption may well be right and the offending image
			// something else entirely.
			static int img_logged = 0;
			if (img_logged < 3) {
				img_logged++;
				U_LOG_W("#879: target image=%p weave_scratch=%p local2d_scratch=%p",
				        (void *)(uintptr_t)target_image, (void *)c->weave_scratch,
				        (void *)c->local2d_scratch);
			}
		}

		// Display processor weaving path: record interlacing commands
		// into our command buffer using a framebuffer from our target.
		// This matches the multi-compositor approach where the weaver is
		// a command recorder, not a standalone presenter.
		VkRenderPass dp_render_pass = (c->display_processor != NULL)
		    ? xrt_display_processor_get_render_pass(c->display_processor)
		    : VK_NULL_HANDLE;

		// A self-submitting DP (e.g. the Leia CNSDK weaver) runs its
		// own render pass internally and exposes none to us, so
		// get_render_pass() is NULL. Route it through the DP path
		// anyway — gating solely on a non-NULL render pass would drop
		// it into the blit_to_target fallback below, which on Android
		// faults inside the Adreno driver (HW-3) and never weaves. Only
		// the explicit-cmd-buffer DP path needs our render pass/FB.
		bool dp_self_submits = (c->display_processor != NULL) &&
		    xrt_display_processor_is_self_submitting(c->display_processor);

		{
			// #879: which weave path is live decides what layout the target is
			// actually in after process_atlas, and therefore what the composite
			// and HUD must DECLARE. Never verified before.
			static bool dp_path_logged = false;
			if (!dp_path_logged) {
				dp_path_logged = true;
				U_LOG_W("#879: DP path — self_submits=%d render_pass=%s",
				        (int)dp_self_submits,
				        dp_render_pass != VK_NULL_HANDLE ? "present" : "NULL");
			}
		}
		if (c->display_processor != NULL &&
		    (dp_render_pass != VK_NULL_HANDLE || dp_self_submits)) {
			static bool dp_logged = false;
			if (!dp_logged) {
				U_LOG_W("VK rendering via display processor (compositor-owned swapchain)");
				dp_logged = true;
			}

			uint64_t src_image_u64, src_view_u64;
			int32_t view_format;
			uint32_t view_width, view_height, tc, tr;

			if (zero_copy) {
				src_image_u64 = zc_image_u64;
				src_view_u64 = zc_view_u64;
				view_format = zc_format;
			} else {
				src_image_u64 = comp_vk_native_renderer_get_atlas_image(c->renderer);
				src_view_u64 = comp_vk_native_renderer_get_atlas_view(c->renderer);
				view_format = comp_vk_native_renderer_get_format(c->renderer);
			}

			// #542: the DP and the window-space pass get the frame's
			// EFFECTIVE content layout — the grid the renderer painted
			// (== the mode layout for matched submissions).
			view_width = c->eff_layout.tile_w;
			view_height = c->eff_layout.tile_h;
			tc = c->eff_layout.cols;
			tr = c->eff_layout.rows;

			// Pre-weave: composite window-space layers per-tile INTO the
			// atlas. Skipped in zero-copy (no atlas) and when no
			// window-space layers exist.
			//
			// #868: also skipped on a repaint — it samples the APP's own
			// layer swapchain images, which the app has since reacquired
			// and redrawn. The atlas already carries what the last app
			// frame composited, so replaying the weave over it is both
			// correct and what the repaint is for.
			//
			// #2356: and skipped when layer_commit already composited them
			// (the non-blocking hand-off path) — stamping twice would
			// double the overlay's alpha.
			if (!zero_copy && !is_repaint && !c->ws_composited_at_commit) {
				uint32_t atlas_w_pre, atlas_h_pre;
				comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w_pre, &atlas_h_pre);
				vk_compositor_render_window_space_into_atlas(c, cmd,
				    (VkImage)(uintptr_t)src_image_u64,
				    (VkImageView)(uintptr_t)src_view_u64,
				    atlas_w_pre, atlas_h_pre,
				    view_width, view_height, tc, tr);
			}

			// #2340 HDR10 (experimental): PQ-encode the atlas after the
			// last pass that composes into it and before the crop that
			// hands it to the DP. Zero-copy has no atlas to encode; a
			// repaint replays the one this frame already encoded.
			if (!is_repaint) {
				vk_maybe_encode_atlas_pq(c, zero_copy ? VK_NULL_HANDLE : cmd);
			}

			// Crop atlas to content dimensions before passing to DP
			{
				uint32_t content_w = tc * view_width;
				uint32_t content_h = tr * view_height;
				uint32_t atlas_w, atlas_h;
				if (zero_copy) {
					atlas_w = zc_width;
					atlas_h = zc_height;
				} else {
					comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w, &atlas_h);
				}
				vk_crop_atlas_for_dp(c, cmd, &src_image_u64, &src_view_u64,
				                      content_w, content_h, atlas_w, atlas_h);

				// Lazy transparency: probe the exact atlas the DP weaves.
				// Recorded here, before the dp_self_submits flush below, so it
				// rides the pre-DP submit for a self-submitting DP too.
				if (!is_repaint) {
					vk_lazy_transparency_frame(c, cmd, (VkImageView)(uintptr_t)src_view_u64,
					                           content_w, content_h);
				}
			}

			// Create temporary framebuffer from the target's swapchain image.
			// Must use the DP's render pass for compatibility with vkCmdBeginRenderPass.
			// A self-submitting DP exposes no render pass, so leave target_fb
			// NULL for it (it weaves internally and ignores the FB) — calling
			// vkCreateFramebuffer with a NULL render pass would be invalid.
			if (dp_render_pass != VK_NULL_HANDLE) {
				VkImageView fb_view = (VkImageView)(uintptr_t)target_view;
				VkFramebufferCreateInfo fb_ci = {
				    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
				    .renderPass = dp_render_pass,
				    .attachmentCount = 1,
				    .pAttachments = &fb_view,
				    .width = tgt_width,
				    .height = tgt_height,
				    .layers = 1,
				};
				vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &target_fb);
			}

			// #491 part 3 — flatten this frame's 2D-under layers PRE-weave
			// (into backdrop_scratch) and hand them to the DP so it
			// composites `backdrop over captured-desktop` under the 3D.
			// Recorded into `cmd`; the dp_self_submits flush below makes the
			// backdrop visible (SHADER_READ) before the DP's internal weave
			// samples it. Independent of target_image, so its order vs the
			// pre-weave target barrier is irrelevant. NULL ⟹ no under-layers.
			//
			// #868: the flatten samples the app's own Local2D swapchain
			// images, so a repaint MUST NOT re-run it — it reuses what the
			// last app frame produced. Re-reading them is exactly what made
			// the 2D bubble flicker on D3D11 and D3D12; see
			// [[repaint-never-touches-app-owned-state]].
			uint32_t bd_w = 0, bd_h = 0;
			VkImageView bd_view;
			if (is_repaint) {
				bd_view = (VkImageView)(uintptr_t)c->repaint.backdrop_view;
				bd_w = c->repaint.backdrop_w;
				bd_h = c->repaint.backdrop_h;
			} else {
				bd_view =
				    vk_flatten_backdrop_2d(c, cmd, /*plane=*/NULL, tgt_width, tgt_height, &bd_w, &bd_h);
				c->repaint.backdrop_view = (uint64_t)(uintptr_t)bd_view;
				c->repaint.backdrop_w = bd_w;
				c->repaint.backdrop_h = bd_h;
			}

			// #1073 — nothing app-supplied claimed the slot, so offer the
			// captured desktop instead. Deliberately also on a repaint: the
			// capture is compositor-owned state read off a socket, not the
			// app's Local2D swapchains, so re-running it breaks no #868 rule
			// and lets a repaint after a device rotation pick up the newly
			// re-cropped backdrop instead of re-presenting the stale one.
			if (bd_view == VK_NULL_HANDLE) {
				bd_view = vk_bg2d_backdrop(c, &bd_w, &bd_h);
			}

			// Pre-weave barrier: target → COLOR_ATTACHMENT_OPTIMAL
			VkImageMemoryBarrier pre_weave = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = 0,
			    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			    .image = (VkImage)(uintptr_t)target_image,
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
			};
			vk->vkCmdPipelineBarrier(cmd,
			    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			    0, 0, NULL, 0, NULL, 1, &pre_weave);

			if (ftime) {
				fp[1] = os_monotonic_get_ns();
			}
			if (dp_self_submits && ws_chain) {
				/*
				 * #2095 / ADR-055 — the pre batch joins the chain. It waits
				 * this frame's acquire (the slot's image_available, replacing
				 * the acquire-side dummy submit + vkQueueWaitIdle) and signals
				 * pre_sem, which the DP waits before its first atlas read.
				 * No vkQueueWaitIdle: nothing on the host waits for it.
				 *
				 * Wait stage ALL_COMMANDS rather than COLOR_ATTACHMENT_OUTPUT:
				 * the batch's first write to the target is the pre_weave
				 * layout transition above, whose srcStage is TOP_OF_PIPE — a
				 * narrower wait stage would let that transition run before
				 * the presentation engine has released the image. The batch
				 * is small, so waiting it whole costs nothing measurable.
				 */
				vk->vkEndCommandBuffer(cmd);
				const VkPipelineStageFlags acq_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
				VkSubmitInfo pre_si = {
				    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
				    .waitSemaphoreCount = ws_acq_signalled ? 1u : 0u,
				    .pWaitSemaphores = &ws->image_available,
				    .pWaitDstStageMask = &acq_stage,
				    .commandBufferCount = 1,
				    .pCommandBuffers = &cmd,
				    .signalSemaphoreCount = 1,
				    .pSignalSemaphores = &ws->pre_sem,
				};
				res = vk_weave_sync_submit(vk, queue, &pre_si, VK_NULL_HANDLE, "chain-pre");
				if (res == VK_SUCCESS) {
					// Pending on the GPU: parked in the slot, freed when its
					// fence retires — never by the post-weave block below.
					ws->cmd_pre = cmd;
					ws->pool = cmd_pool;
					ws_acq_signalled = false; // consumed
				} else {
					// A failed submit neither waits nor signals
					// (LeiaInc/CNSDK#734 is the same lesson on the vendor
					// side): the DP must NOT be armed with a pre_sem no one
					// will signal, and the acquire signal is still pending on
					// image_available. Consume it on the host NOW (dummy
					// submit + idle, what the host-wait acquire always did):
					// it orders the DP's weave after the presentation engine
					// released the image, and leaves the semaphore clean for
					// the post-present reset to destroy. Then finish this
					// frame on the host-wait path — which, exactly as before,
					// does not wait for a pre batch that never landed.
					if (ws_acq_signalled) {
						comp_vk_native_target_consume_acquire_signal(c->target, queue,
						                                             ws->image_available);
						ws_acq_signalled = false;
					}
					ws_chain = false;
					ws_fail = "pre-DP submit failed";
				}
			} else if (dp_self_submits) {
				// Host-wait path (no chain: the switch is off, the DP declined
				// the slot, or the ring is unavailable). Flush pre-DP work
				// (WS-layer composite, atlas crop, target-image layout
				// transition) so the DP's internal submit sees the right
				// state on the GPU.
				vk->vkEndCommandBuffer(cmd);
				VkSubmitInfo pre_si = {
				    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
				    .commandBufferCount = 1,
				    .pCommandBuffers = &cmd,
				};
				res = vk->vkQueueSubmit(queue, 1, &pre_si, VK_NULL_HANDLE);
				if (res == VK_SUCCESS) {
					vk->vkQueueWaitIdle(queue);
				}
			}

			if (ftime) {
				fp[2] = os_monotonic_get_ns();
			}
			// Hand the DP our lifecycle-managed view for this target
			// image. A self-submitting DP with no render pass (Leia
			// CNSDK) builds its own destination framebuffer and would
			// otherwise have to create its own VkImageView on the
			// swapchain image — which Adreno faults on. No-op for DPs
			// that don't expose the slot.
			xrt_display_processor_set_target_color_view(
			    c->display_processor, (VkImageView)(uintptr_t)target_view);

			// #491 part 3 — hand the DP this frame's backdrop (NULL ⟹ clears
			// it → desktop-only background). Must precede process_atlas.
			xrt_display_processor_set_background_2d(c->display_processor, bd_view, bd_w, bd_h);

			// Windowed weaving (runtime#757 / LeiaSR#85): anchor the lens phase
			// to the window's panel position. Must precede process_atlas.
			vk_update_present_origin(c);
			// #1748: the position this frame is woven for, for its tag.
			vk_wl_move_sync_take(c, &ms_tag, &ms_tag_x, &ms_tag_y);

			// Weave-latency harness mark (env-gated no-op otherwise). A
			// repaint paced itself unlocked and stays out of the #867
			// frame-cost ledger — it is not an app frame.
			if (is_repaint) {
				comp_vk_native_target_weave_mark_repaint(c->target, c->hardware_display_3d);
			} else {
				comp_vk_native_target_weave_mark(c->target, c->hardware_display_3d);
			}

			// Timing feedback: hand the DP last frame's MEASURED
			// weave→scanout residual so the vendor eye predictor
			// runs with an exact horizon (0 = unknown ⟹ DP heuristic).
			xrt_display_processor_vk_set_frame_timing(
			    (struct xrt_display_processor_vk *)c->display_processor,
			    comp_vk_native_target_get_measured_weave_ns(c->target),
			    (uint64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate));
			/*
			 * #206: the MEASURED weave→scanout residual, per frame.
			 *
			 * This is the horizon a vendor eye predictor must extrapolate
			 * to. Until now the VK path measured it and dropped it on the
			 * floor — only D3D11/D3D12 fed the slot — so on Android the
			 * vendor SDK fell back to a hardcoded constant.
			 *
			 * That constant is not merely imprecise, it inverts our own
			 * platform work. Measured on an NP02J, the residual is BIMODAL
			 * on GPU governor state: p50 42.9 ms at the default governor,
			 * 29.1 ms with the clock pinned. Scored in lenticular phase
			 * units over 170 labelled turnaround events, a correct horizon
			 * at 29 ms scores 0.038 median against 0.054 at 43 ms — a ~30%
			 * win. But pinning the clock while the predictor still assumes
			 * 40 ms scores 0.065, i.e. ~20% WORSE than not pinning at all,
			 * because it then overshoots an 11 ms shorter reality.
			 *
			 * So this feed is the precondition for the GPU-clock platform
			 * ask paying off rather than regressing. It must stay per-frame:
			 * a session-start calibration cannot track a governor that
			 * changes state mid-session, and the measured run-to-run spread
			 * on a single configuration (7 ms) already exceeds the 40→29
			 * difference being chased.
			 *
			 * 0 = no trusted measurement yet ⟹ the DP keeps its own
			 * heuristic, so an unmeasured frame never injects a wrong value.
			 */
			{
				/*
				 * Bound it HERE, at the source, not at the consumer.
				 * A consumer clamp can only fall back to its constant —
				 * it cannot tell anyone the measurement went bad. Bounding
				 * at publish means an absurd residual is both suppressed
				 * AND logged, so a broken correlation shows up as a
				 * diagnosable event instead of a silent reversion to the
				 * vendor's hardcoded horizon.
				 *
				 * [0, 200] ms matches the vendor-side bound. A sane
				 * residual here is 2.5-3.4 refresh periods (22-48 ms
				 * measured), so the ceiling is ~4x the worst legitimate
				 * value: loose enough never to clip a real slow frame,
				 * tight enough to catch a correlation that has gone wrong.
				 */
				const uint64_t horizon_ns = comp_vk_native_target_weave_to_scanout_ns(c->target);
				const uint64_t horizon_max_ns = 200 * U_TIME_1MS_IN_NS;
				if (horizon_ns > horizon_max_ns) {
					// Lifecycle-rare by construction; never per frame.
					static uint64_t s_last_bad_ns = 0;
					if (horizon_ns != s_last_bad_ns) {
						s_last_bad_ns = horizon_ns;
						U_LOG_W("#206: measured weave->scanout residual %" PRIu64
						        " ms is outside [0, 200] — NOT published; the DP keeps "
						        "its own heuristic. A value this large means the "
						        "presentID/actualPresentTime correlation is wrong.",
						        horizon_ns / U_TIME_1MS_IN_NS);
					}
				} else {
					xrt_display_processor_vk_set_predicted_scanout(
					    (struct xrt_display_processor_vk *)c->display_processor, horizon_ns);
				}
			}

			// Call display processor with atlas (or zero-copy swapchain) texture.
			// The canvas sub-rect comes from vk_dp_canvas_rect() — the same
			// authority vk_bg2d_backdrop() cuts the compose-under backdrop to,
			// so the two can never disagree (#1101).
			const struct xrt_rect dp_canvas = vk_dp_canvas_rect(c);

			// #1484 / ADR-021 — declare the atlas's colour state. Must
			// precede process_atlas; no-op on no change.
			vk_dp_assert_atlas_encoding(c, c->display_processor, vk_native_atlas_encoding(c));

#ifdef VK_NATIVE_HAVE_SEGMENTS
			// Multi-screen M2/M6: a window spanning screens is woven per
			// segment, each by its own screen's DP. A window on the primary
			// screen only never takes this branch (byte-for-byte the single-
			// DP call below).
			struct xrt_display_processor *const dp_before_segments = c->display_processor;
			const bool seg_split =
			    vk_segments_frame_update(c, &dp_canvas, zero_copy, dp_self_submits, dp_render_pass);
#ifdef XRT_OS_WINDOWS
			/*
			 * ADR-047 Amendment 2: the update above may have swapped the
			 * session's primary DP (the window handle moved between
			 * screens). The swap re-sent the session-level state; replay
			 * THIS weave's per-frame inputs, which went to the old DP.
			 */
			if (c->display_processor != dp_before_segments && c->display_processor != NULL) {
				xrt_display_processor_set_target_color_view(c->display_processor,
				                                            (VkImageView)(uintptr_t)target_view);
				xrt_display_processor_set_background_2d(c->display_processor, bd_view, bd_w, bd_h);
				xrt_display_processor_vk_set_frame_timing(
				    (struct xrt_display_processor_vk *)c->display_processor,
				    comp_vk_native_target_get_measured_weave_ns(c->target),
				    (uint64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate));
				vk_dp_assert_atlas_encoding(c, c->display_processor, vk_native_atlas_encoding(c));
			}
#else
			(void)dp_before_segments;
#endif
#else
			const bool seg_split = false;
#endif
#ifdef XRT_OS_LINUX_DESKTOP
			c->frame_woven_per_screen = seg_split;
#endif
			if (seg_split && ws_chain) {
				// #2095: the segments branch records its own per-screen
				// process_atlas calls and never arms the primary DP, so the
				// chain cannot hold across it. Unreachable today — a
				// self-submitting DP never splits (vk_segments_frame_update_split)
				// — kept so it stays that way: complete the pre batch on the
				// host and finish on the host-wait path.
				vk->vkQueueWaitIdle(queue);
				ws_chain = false;
				ws_fail = "segments";
			}
			if (seg_split) {
#ifdef VK_NATIVE_HAVE_SEGMENTS
				struct comp_vk_native_segments_frame sf = {
				    .cmd = cmd,
				    .is_repaint = is_repaint,
				    .src_image = (VkImage)(uintptr_t)src_image_u64,
				    .src_format = (VkFormat)view_format,
				    .view_width = view_width,
				    .view_height = view_height,
				    .tile_columns = tc,
				    .tile_rows = tr,
				    .active_slot = (c->xdev != NULL && c->xdev->hmd != NULL)
				                       ? c->xdev->hmd->active_rendering_mode_index
				                       : 0,
				    .target_fb = target_fb,
				    .target_image = (VkImage)(uintptr_t)target_image,
				    .target_view = (VkImageView)(uintptr_t)target_view,
				    .target_width = tgt_width,
				    .target_height = tgt_height,
				    .target_format = (VkFormat)comp_vk_native_target_get_format(c->target),
				    .canvas = {dp_canvas.offset.w, dp_canvas.offset.h,
				               (uint32_t)(dp_canvas.extent.w > 0 ? dp_canvas.extent.w : (int)tgt_width),
				               (uint32_t)(dp_canvas.extent.h > 0 ? dp_canvas.extent.h
				                                                 : (int)tgt_height)},
				    .content = &c->seg_content, // #1883: crop where the views were painted
				    .transparent_background = c->transparent_background,
				    .atlas_encoding = vk_segments_atlas_encoding(c),
				    .primary_dp = c->display_processor,
#ifdef XRT_HAVE_WAYLAND
				    // The panel's part judged by the panel's own 1:1 too:
				    // the session gate judges the window's own monitor.
				    .primary_gate_per_segment = c->use_wayland,
				    .primary_tolerates_resample = c->dp_tolerates_resample,
#endif
				};
				(void)comp_vk_native_segments_record(c->segments, &sf);
#endif
			} else {
				/*
				 * #2095 / ADR-055 — arm the DP IMMEDIATELY before the
				 * process_atlas it applies to (the slot's contract: nothing
				 * but set_target_color_view may come between, and nothing
				 * does). The DP commits to wait pre_sem before its first
				 * atlas read and to signal post_sem after its last target
				 * write, in the submits it issues on its own queue. The pre
				 * batch signalling pre_sem is already in flight.
				 *
				 * false = the DP lacks the slot or declines it (an older
				 * plug-in, or the legacy own-queue init). Then this DP never
				 * takes it: latch, log once, and finish THIS frame the way
				 * the host-wait path would have — the pre batch has to be
				 * complete before the DP's own submit can see it, which the
				 * host-wait flush guaranteed with an idle and we now owe
				 * late. pre_sem keeps a signal nobody waits; the
				 * post-present reset recreates it.
				 */
				if (ws_chain) {
					if (xrt_display_processor_vk_set_weave_sync(
					        (struct xrt_display_processor_vk *)c->display_processor,
					        (VkSemaphore_XDP)ws->pre_sem, 0, (VkSemaphore_XDP)ws->post_sem, 0)) {
						ws_armed = true;
						vk_weave_sync_log_mode(c, VK_WEAVE_SYNC_MODE_GPU_CHAIN);
					} else {
						c->wsync.dp_declined = true;
						vk_weave_sync_log_mode(c, VK_WEAVE_SYNC_MODE_FALLBACK_DP_DECLINED);
						vk->vkQueueWaitIdle(queue);
						ws_chain = false;
						ws_fail = "DP declined set_weave_sync";
					}
				}
				xrt_display_processor_process_atlas(
				    c->display_processor, dp_self_submits ? VK_NULL_HANDLE : cmd,
				    (VkImage_XDP)(uintptr_t)src_image_u64, (VkImageView)(uintptr_t)src_view_u64, view_width,
				    view_height, tc, tr, (VkFormat_XDP)view_format, target_fb,
				    (VkImage_XDP)(uintptr_t)target_image, tgt_width, tgt_height,
				    (VkFormat_XDP)comp_vk_native_target_get_format(c->target), dp_canvas.offset.w,
				    dp_canvas.offset.h, (uint32_t)dp_canvas.extent.w, (uint32_t)dp_canvas.extent.h);
			}

			/*
			 * #1394 — the DP is allowed to say "that frame did not happen".
			 *
			 * A self-submitting DP weaves on its own queue, so a vendor submit
			 * that FAILS looks exactly like one that succeeded from here: we
			 * would present a target the weaver never wrote, COUNT it, and fold
			 * its timing into the next frame. The measured case is an Adreno GSL
			 * timestamp collision failing the CNSDK weaver's internal
			 * vkQueueSubmit (LeiaInc/CNSDK#733/#734).
			 *
			 * What a drop suppresses: the content overlays below, the
			 * present_serial bump, and the frame-timing flush. Nothing from this
			 * frame reaches vk_frame_timing, and the #206 predicted-scanout
			 * horizon is measured from PRESENTS THAT COUNTED, so it is fed
			 * nothing either. The DP owns recovering its own state; the next
			 * weave re-enters through comp_vk_native_target_acquire and the #602
			 * generation compare, so it can never be handed a framebuffer cached
			 * across the drop.
			 *
			 * What a drop does NOT suppress is the present, and that is
			 * deliberate. Vulkan offers exactly two ways to give back an image
			 * from vkAcquireNextImageKHR: present it, or destroy the swapchain.
			 * comp_vk_native_target tracks a single `current_index` and returns
			 * it only in comp_vk_native_target_present, so skipping the present
			 * STRANDS that image for the life of the swapchain. The acquire
			 * budget is finite whatever the driver hands back (image_count -
			 * minImageCount + 1; as few as 2 at the count we ask for), every
			 * drop permanently consumes one, and #1394 collisions come in runs
			 * — so it is a question of WHEN, not whether, the weave thread
			 * blocks inside vkAcquireNextImageKHR(UINT64_MAX) while holding
			 * c->mutex. That is #1394 relocated, not fixed, so a dropped frame
			 * is recycled to the presentation engine instead:
			 * uncounted, untimed, and with no new content composited into it, so
			 * under FIFO the panel shows the older woven frame that image
			 * already held. (This is NOT the shape of the #1264 S1 fence-park
			 * skip, which only fires once another present has landed or the
			 * swapchain generation has changed — both of which release the
			 * image. That skip is self-limiting; a drop has no such pairing.)
			 *
			 * Absent slot / older plug-in ⟹ false ⟹ byte-identical to before.
			 */
			if (xrt_display_processor_vk_get_last_frame_dropped(
			        (struct xrt_display_processor_vk *)c->display_processor)) {
				frame_dropped = true;
				/*
				 * Logging is keyed on the drop RUN, not on the drop and not
				 * on a clock.
				 *
				 * A pure time throttle hides the evidence it exists to
				 * carry: measured on the pad, a second failure 689 ms after
				 * the first produced no line at all — the counter simply
				 * stepped 1 -> 3, and the pairing between a vendor failure
				 * and the frame it cost became unreadable. So the START of
				 * every run logs, and the "recovered" line below always
				 * reports the run's length. An isolated drop — which is what
				 * the vendor fix produces, run-length 1 on every measured
				 * occurrence — therefore yields exactly one line per
				 * occurrence, which IS the per-occurrence evidence.
				 *
				 * The pathological case that a time throttle does defend
				 * against is drop/good alternation at frame rate, where
				 * every drop starts a run. So the first
				 * DXR_DROP_VERBOSE_RUNS runs log unconditionally and the
				 * rest fall back to one line per 5 s. NOTE the run counter,
				 * not the drop counter, is what the line count tracks.
				 */
				const uint64_t now_ns = os_monotonic_get_ns();
				c->weave_drop.total++;
				if (!c->weave_drop.in_run) {
					c->weave_drop.in_run = true;
					c->weave_drop.runs++;
					c->weave_drop.run_len = 0;
					const bool verbose = c->weave_drop.runs <= DXR_DROP_VERBOSE_RUNS;
					if (verbose ||
					    now_ns - c->weave_drop.last_log_ns > 5ULL * U_TIME_1S_IN_NS) {
						c->weave_drop.last_log_ns = now_ns;
						U_LOG_W("#1394: the display processor DROPPED a frame — "
						        "not counted, not timed, recycled to the "
						        "presentation engine (run %" PRIu64 ", %" PRIu64
						        " dropped in total). See the LeiaSDK [Weave] "
						        "line above for the cause.%s",
						        c->weave_drop.runs, c->weave_drop.total,
						        c->weave_drop.runs == DXR_DROP_VERBOSE_RUNS
						            ? " Further lines are rate-limited to one "
						              "per 5 s."
						            : "");
					}
				}
				c->weave_drop.run_len++;
			} else if (c->weave_drop.in_run) {
				/*
				 * The run ended. WARN and not INFO: aux INFO is dropped from
				 * the frame path, so an INFO here would exist in the source and
				 * be absent from the one log a bug report carries. This is the
				 * line that makes a single drop observable per occurrence.
				 *
				 * Carries the SAME verbose-then-throttle budget as the run-start
				 * line above, and on the same run counter, so the two stay
				 * PAIRED: for the first DXR_DROP_VERBOSE_RUNS runs you get both,
				 * after that both are rate-limited. Without this, drop/good
				 * alternation at frame rate would make this line per-frame,
				 * which is the one thing the logging rules forbid outright.
				 */
				c->weave_drop.in_run = false;
				const uint64_t rec_ns = os_monotonic_get_ns();
				if (c->weave_drop.runs <= DXR_DROP_VERBOSE_RUNS ||
				    rec_ns - c->weave_drop.last_rec_ns > 5ULL * U_TIME_1S_IN_NS) {
					c->weave_drop.last_rec_ns = rec_ns;
					U_LOG_W("#1394: weave recovered after %" PRIu64
					        " dropped frame(s) (run %" PRIu64 ")",
					        c->weave_drop.run_len, c->weave_drop.runs);
				}
			}

			/*
			 * #2095 / ADR-055 — the drop clause, as the browser path does it.
			 * The slot's contract asks the DP to wait pre_sem and signal
			 * post_sem even on a dropped frame, but the runtime does not bet a
			 * GPU hang on a vendor submit that may never have been enqueued:
			 * for THIS frame post_sem is not waited on the GPU — the queues
			 * are drained on the host instead (both of them: the DP's own and
			 * the one carrying our batches), the post batch and the present
			 * then wait nothing, and the post-present reset destroys and
			 * recreates the slot's semaphores before any later process_atlas
			 * (so a DP that cannot tell whether its weaver consumed pre_sem is
			 * never asked to wait it again). The #1394 recycle itself —
			 * overlays suppressed, clear to black, uncounted present — is
			 * unchanged and logged by the lines above.
			 */
			if (ws_armed && frame_dropped) {
				vk_weave_sync_drain_queues(c, queue);
				ws_chain = false;
				ws_fail = "DP dropped the frame";
			}

			// XR_DXR_depth_budget: evaluate the rear budget from the background
			// the DP just composited under. AFTER process_atlas, because that is
			// the point at which the DP's capture for this frame is settled, and
			// NOT on a repaint — a replay is not an app frame.
			if (!is_repaint) {
				vk_rear_budget_tick(c);
			}

			if (ftime) {
				fp[3] = os_monotonic_get_ns();
			}
			if (dp_self_submits) {
				if (ws_chain) {
					// #2095 / ADR-055: the vendor weave may still be in flight
					// writing target_image — and that is fine: the post batch
					// below waits post_sem on the GPU before its first touch of
					// the target. Nothing is drained. The pre batch's buffer is
					// parked in the slot (pending), not freed here.
				} else {
					// Host-wait path. DP owned the post-weave submit. The vendor
					// weave's queue submit may still be in flight writing to
					// target_image; the cmd buffer we're about to record
					// (Local2D composite, HUD) writes to the same image, so
					// drain before recording to avoid a target_image race
					// (audit B7). #837: drain only the queue the DP submits on
					// — `vk_make_dp_vk` creates the DP with the runtime-owned
					// queue swapped in as main_queue, and the Android CNSDK DP
					// captures it at initialize_with_queue (#2012 settled it);
					// on the shared-queue tier that is the passed-in queue. A
					// device-wide wait would also drain the app's own queue,
					// which never touches target_image. (The old DEVICE-wide
					// variant and its DXR_WEAVE_POSTWAIT_QUEUE switch are gone
					// with ADR-055; the chain above is the real fix.)
					VkQueue dp_q = (c->repaint_queue != VK_NULL_HANDLE) ? c->repaint_queue : queue;
					vk->vkQueueWaitIdle(dp_q);
					if (ws != NULL && ws->cmd_pre == cmd) {
						// #2095: this frame left the chain AFTER its pre batch
						// was submitted (a declined arm, a dropped weave). The
						// buffer is parked in the slot and freed by the
						// post-present ring reset once both queues are drained
						// — not here, and never twice.
					} else {
						vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
					}
				}

				// Allocate a fresh cmd buffer for any post-DP
				// overlays (HUD), then fall through to the shared
				// end+submit below by re-using `cmd`.
				VkCommandBufferAllocateInfo post_ai = {
				    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
				    .commandPool = cmd_pool,
				    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
				    .commandBufferCount = 1,
				};
				vk->vkAllocateCommandBuffers(vk->device, &post_ai, &cmd);
				VkCommandBufferBeginInfo post_bi = {
				    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
				    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
				};
				vk->vkBeginCommandBuffer(cmd, &post_bi);
			}
			if (ftime) {
				fp[4] = os_monotonic_get_ns();
			}

			// Render pass finalLayout handles transition to PRESENT_SRC_KHR
			// Window-space layers are composed pre-weave into the atlas
			// (see vk_compositor_render_window_space_into_atlas), so we
			// only need the diagnostic HUD on the target post-weave.

			// #439 Phase 3 — overlay the frame's flattened 2D where the
			// zone mask says "2D" (M*weave + (1-M)*twod). No-op unless the
			// frame carries Local2D layers. Target stays PRESENT_SRC so the
			// HUD's own PRESENT_SRC→COLOR→PRESENT transition still applies.
			// #875: reuse the deposited 2D flatten on a repaint — see the
			// reuse_twod half of vk_composite_local_2d.
			/*
			 * #868 bisect: DXR_WEAVE_REPAINT_NO2D=1 makes a repaint skip the
			 * zones/Local2D composite entirely. Diagnostic only — it drops the 2D
			 * bands from repainted frames. It answers whether the zones-only
			 * VK_ERROR_DEVICE_LOST comes from this composite or from the weave
			 * around it. cube_handle_vk_win never calls this and is clean over
			 * 100 s, which is what makes it the prime suspect.
			 */
			static int no2d = -1;
			if (no2d < 0) {
				const char *ne = getenv("DXR_WEAVE_REPAINT_NO2D");
				no2d = (ne != NULL && ne[0] == '1') ? 1 : 0;
			}
			// #1394: a dropped frame gets no new content composited into it —
			// the overlays would paint over whatever stale image is about to be
			// recycled, turning "the older woven frame" into a mix of two.
			if (!(is_repaint && no2d == 1) && !frame_dropped)
			vk_composite_local_2d(c, cmd, (VkImage)(uintptr_t)target_image,
			    (VkImageView)(uintptr_t)target_view, tgt_width, tgt_height,
			    /*
			     * Declare the layout the target ACTUALLY has, not the one the
			     * non-self-submitting path leaves behind.
			     *
			     * A self-submitting DP runs its own render pass whose
			     * finalLayout leaves the target in COLOR_ATTACHMENT_OPTIMAL —
			     * that is exactly why the explicit COLOR -> PRESENT_SRC barrier
			     * further down exists. Passing PRESENT_SRC_KHR here therefore
			     * declared a wrong oldLayout and tripped
			     * VUID-VkImageMemoryBarrier-oldLayout-01197 (measured: 20
			     * occurrences per run on cube_zones_vk_win). The composite must
			     * also LEAVE it in COLOR_ATTACHMENT_OPTIMAL so that barrier
			     * still has the layout it expects.
			     */
			    dp_self_submits ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
			                    : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			    dp_self_submits ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
			                    : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			    /*reuse_twod=*/is_repaint);

#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND)
			// A window that spans the panel and another monitor: the part
			// off the panel gets flat 2D, because the weave is only correct
			// where the lens is (#1654). No-op when the window is entirely
			// on the panel, which is the common case.
			if (!frame_dropped) {
				vk_composite_offpanel_2d(c, cmd, (VkImage)(uintptr_t)target_image, tgt_width,
				                         tgt_height,
				                         dp_self_submits ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
				                                         : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
				vk_debug_origin_stamp(c, cmd, (VkImage)(uintptr_t)target_image, tgt_width, tgt_height,
				                      dp_self_submits ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
				                                      : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
			}
#endif

			// Diagnostic HUD overlay (TAB key toggle)
			if (!frame_dropped) {
				vk_compositor_render_hud(c, cmd,
				    (VkImage)(uintptr_t)target_image, tgt_width, tgt_height,
				    dp_self_submits ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
				                    : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
			}

			/*
			 * #1394: make the recycled frame DEFINED.
			 *
			 * The pre-weave barrier above declares oldLayout=UNDEFINED, and on
			 * the self-submitting path it has already been submitted and waited
			 * on BEFORE process_atlas ran — so by the time the DP tells us the
			 * frame was dropped, the image's previous contents are formally
			 * discarded and a tiler will not fetch the old tiles back. CNSDK
			 * then wrote nothing and the overlays above are suppressed, so
			 * presenting as-is shows UNDEFINED pixels: a garbage flash, varying
			 * by driver, once per drop.
			 *
			 * (An earlier revision of this comment claimed FIFO would show the
			 * older woven frame. That was wrong, and it was the justification
			 * for the whole design — hence this clear.)
			 *
			 * Repeating the previous frame instead is not available: it would
			 * need the UNDEFINED transition deferred until after the drop is
			 * known, and it cannot be — the DP has to weave into a
			 * COLOR_ATTACHMENT_OPTIMAL image, which is what that barrier is
			 * for. Declaring oldLayout=PRESENT_SRC_KHR to preserve the contents
			 * is also out: it is wrong on the self-submit path and trips
			 * VUID-VkImageMemoryBarrier-oldLayout-01197, measured 20x per run.
			 *
			 * So the cost of a dropped frame is ONE BLACK FRAME, deterministic
			 * on every driver, instead of one undefined one. Off the happy path
			 * entirely.
			 */
			if (frame_dropped) {
				const VkImageLayout drop_layout = dp_self_submits
				                                      ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
				                                      : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
				const VkImageSubresourceRange drop_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				const VkClearColorValue black = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}};
				VkImageMemoryBarrier to_xfer = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .oldLayout = drop_layout,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				    .image = (VkImage)(uintptr_t)target_image,
				    .subresourceRange = drop_range,
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &to_xfer);
				vk->vkCmdClearColorImage(cmd, (VkImage)(uintptr_t)target_image,
				                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
				                         &drop_range);
				// Back to whatever this path's present transition expects, so
				// the barrier below (and the non-self-submit render pass's
				// finalLayout contract) still see the layout they were written
				// for.
				VkImageMemoryBarrier from_xfer = to_xfer;
				from_xfer.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				from_xfer.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				from_xfer.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				from_xfer.newLayout = drop_layout;
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL,
				                         0, NULL, 1, &from_xfer);
			}

			// A self-submitting DP (Leia CNSDK) ran its own internal
			// render pass, whose finalLayout leaves the target in
			// COLOR_ATTACHMENT_OPTIMAL — not PRESENT_SRC_KHR. The
			// non-self-submit path above relies on the compositor render
			// pass's finalLayout for that transition, but here there's no
			// such pass, so transition explicitly before present.
			if (dp_self_submits) {
				VkImageMemoryBarrier to_present = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				    .dstAccessMask = 0,
				    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
				    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				    .image = (VkImage)(uintptr_t)target_image,
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
				};
				vk->vkCmdPipelineBarrier(cmd,
				    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
				    0, 0, NULL, 0, NULL, 1, &to_present);
			}
		} else {
			// No display processor (or mono/2D mode): blit atlas texture to target
			comp_vk_native_renderer_blit_to_target(c->renderer, cmd,
			                                        target_image, tgt_width, tgt_height);

			// Diagnostic HUD overlay (TAB key toggle)
			vk_compositor_render_hud(c, cmd,
			    (VkImage)(uintptr_t)target_image, tgt_width, tgt_height,
			    dp_self_submits ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
			                    : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
		}

		vk->vkEndCommandBuffer(cmd);

		VkSubmitInfo submit_info = {
		    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		    .commandBufferCount = 1,
		    .pCommandBuffers = &cmd,
		};

		// #837: wait a fence scoped to THIS submit instead of draining
		// the whole queue — same wall time on the single-queue iGPU,
		// strictly narrower elsewhere, and the prerequisite for
		// deferring the present off the frame's critical path.
		// #868: a repaint signals its OWN fence — see repaint_fence.
		// #2095: a chained frame signals its ring slot's fence, which is
		// never waited here — only before the slot is REUSED, by the next
		// commit's depth-1 wait, and by xrWaitSwapchainImage on an image
		// this frame read.
		VkFence *fence_p = is_repaint ? &c->repaint_fence : ws_chain ? &ws->fence : &c->frame_fence;
		if (*fence_p == VK_NULL_HANDLE) {
			VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
			vk->vkCreateFence(vk->device, &fci, NULL, fence_p);
		}
		/*
		 * #2095 / ADR-055 — the post batch joins the chain: it waits post_sem
		 * (the DP's "last target write done") and signals present_sem for
		 * vkQueuePresentKHR. Wait stage ALL_COMMANDS for the same reason as
		 * the pre batch: the composite's and the drop-clear's internal
		 * barriers include TOP_OF_PIPE-sourced transitions on the target,
		 * which a FRAGMENT|COLOR|TRANSFER mask would not hold back.
		 */
		const VkPipelineStageFlags post_wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		if (ws_chain) {
			submit_info.waitSemaphoreCount = 1;
			submit_info.pWaitSemaphores = &ws->post_sem;
			submit_info.pWaitDstStageMask = &post_wait_stage;
			submit_info.signalSemaphoreCount = 1;
			submit_info.pSignalSemaphores = &ws->present_sem;
		}
#ifdef XRT_OS_ANDROID
		// #1905: one retry on -3 (shared-GSL-context race; see the helper).
		// Clean here: nothing has touched the command buffer or the fence
		// since the failed attempt, which left both unchanged.
		res = comp_vk_native_queue_submit_retry(vk, queue, &submit_info, *fence_p,
		                                        is_repaint ? "fill"
		                                        : ws_chain ? "chain-post"
		                                                   : "app-weave");
#else
		res = vk->vkQueueSubmit(queue, 1, &submit_info, *fence_p);
#endif

		// Tell the DP the weave went to the GPU, and on which queue. The DP
		// RECORDED this weave (into `cmd`) but the submit is ours, so without
		// this it cannot know the frame is in flight — vendor late latching
		// needs exactly that edge to patch the vertex buffer of a queued frame
		// with a freshly predicted eye position. Must be the same queue we
		// submitted to: the vendor counts frames in flight with its own
		// fence-carrying submit on it.
		//
		// NOTE this is currently a no-op in effect, and deliberately still
		// called. We wait on `*fence_p` immediately below, so at most ONE frame
		// is ever in flight on this path and late latching has nothing queued
		// to patch. The call is wired now so the plumbing is correct and
		// testable the moment that synchronous wait is deferred (#837 calls
		// that out as its own goal). Wiring it later would mean discovering
		// this ordering constraint twice.
		// #1394: NOT on a dropped frame. This edge tells the DP a weave is in
		// flight on this queue, which is what vendor late latching counts to
		// decide it has a queued frame worth patching. On a drop there is no
		// such frame — the only thing this submit carries is the clear-to-black
		// above — so signalling it would hand the vendor a phantom.
		if (res == VK_SUCCESS && !frame_dropped && c->display_processor != NULL) {
			xrt_display_processor_vk_weave_submitted(
			    (struct xrt_display_processor_vk *)c->display_processor, queue);
		}

		bool cmd_freed = false;
		if (ws_chain) {
			if (res == VK_SUCCESS) {
				/*
				 * #2095 / ADR-055 — no host wait. The slot is in flight: its
				 * fence retires the pre batch, the DP's weave (post_sem) and
				 * this batch together. Record the commit serial and tag every
				 * app swapchain image this frame's GPU work reads, so
				 * xrWaitSwapchainImage can wait exactly this fence if the app
				 * laps us (vk_swapchain_wait_image). Both command buffers stay
				 * parked in the slot until it retires.
				 */
				os_mutex_lock(&c->wsync.mutex);
				ws->cmd_post = cmd;
				ws->pool = cmd_pool;
				ws->in_flight = true; // serial assigned and images tagged at take-slot
				os_mutex_unlock(&c->wsync.mutex);
				ws_done = true;
				cmd_freed = true;
			} else {
				// post_sem keeps the DP's signal and present_sem is never
				// signalled: the present below must wait nothing, and the
				// post-present reset recreates the slot. Drain first, as the
				// host-wait path effectively did before presenting a target
				// whose post batch never landed.
				vk_weave_sync_drain_queues(c, queue);
				ws_chain = false;
				ws_fail = "post batch submit failed";
			}
		} else if (res == VK_SUCCESS) {
			if (*fence_p != VK_NULL_HANDLE) {
				/*
				 * #1264 S1 fence-park: a FILL must not hold the compositor
				 * lock across its own GPU execution — that hold is the
				 * measured 17-23 ms scheduling hole starving the in-process
				 * fill loops (and it blocks the app's commit path for the
				 * GPU's duration). Release the lock for the wait, retake it,
				 * and re-validate: if the world moved while we waited (a
				 * fresher present landed, the target was recreated, or the
				 * session is tearing down) the fill's present is DROPPED —
				 * a stale fill behind a fresher frame steps the panel
				 * backwards. App frames keep the synchronous wait: their
				 * pacing depends on it (#837 is the separate project that
				 * would change that). DXR_FILL_FENCE_PARK=0 reverts.
				 */
				static int park = -1;
				if (park < 0) {
					const char *pe = getenv("DXR_FILL_FENCE_PARK");
					park = (pe != NULL && pe[0] == '0') ? 0 : 1;
				}
#ifdef VK_MIDFRAME_FILL
				/*
				 * #1905: with midframe_fill_park=0 (A/B only; the default
				 * parks) a mid-frame-schedule fill waits UNDER the lock — see
				 * dxr_midframe_fill_park. Bounded, so a fence that does not
				 * signal falls through to the ordinary park below and
				 * c->mutex is never held indefinitely (#1394 un-wedge needs
				 * it free).
				 */
				if (is_repaint && c->repaint.mf.hold_lock &&
				    vk->vkWaitForFences(vk->device, 1, fence_p, VK_TRUE, 250ULL * 1000 * 1000) ==
				        VK_SUCCESS) {
					vk->vkResetFences(vk->device, 1, fence_p);
				} else if (is_repaint && park == 1 && c->target != NULL) {
#else
				if (is_repaint && park == 1 && c->target != NULL) {
#endif
					const uint32_t gen_park =
					    comp_vk_native_target_get_generation(c->target);
					const uint64_t serial_park = c->present_serial;
					c->fill_parked = true;
#ifdef VK_MIDFRAME_FILL
					const uint64_t park_t0 = os_monotonic_get_ns();
#endif
					os_mutex_unlock(&c->mutex);
					vk->vkWaitForFences(vk->device, 1, fence_p, VK_TRUE, UINT64_MAX);
					vk->vkResetFences(vk->device, 1, fence_p);
					os_mutex_lock(&c->mutex);
					c->fill_parked = false;
#ifdef VK_MIDFRAME_FILL
					// #1905: unlocked time (wait + relock) — trace only
					// (parked_ema); fill_ema / the duty keep it in.
					c->repaint.mf.fill_parked_ns += os_monotonic_get_ns() - park_t0;
#endif
					// GPU is done — the command buffer is free regardless of
					// what the validation below decides.
					vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
					cmd_freed = true;
					static bool park_logged = false;
					if (!park_logged) {
						park_logged = true;
						U_LOG_W("#1264 S1: fill fence-park engaged — the fill's "
						        "GPU wait no longer holds the compositor lock "
						        "(DXR_FILL_FENCE_PARK=0 reverts)");
					}
					if (!os_thread_helper_is_running(&c->repaint_thread) ||
					    c->display_processor == NULL || c->target == NULL ||
					    comp_vk_native_target_get_generation(c->target) != gen_park ||
					    c->present_serial != serial_park) {
						if (target_fb != VK_NULL_HANDLE) {
							vk->vkDestroyFramebuffer(vk->device, target_fb,
							                         NULL);
						}
						/*
						 * The image this fill acquired is NOT presented, so
						 * it must be handed back, or it is gone for the life
						 * of the swapchain: a few such drops and the next
						 * acquire blocks forever, with the app holding
						 * c->mutex (#1748: DXR_WEAVE_REPAINT_FORCE=1 hung the
						 * app in vkAcquireNextImageKHR within seconds). The
						 * next frame renders into it instead. A recreate
						 * (generation moved) drops the hold on its own.
						 */
						if (c->target != NULL) {
							comp_vk_native_target_hold_unpresented(c->target, target_index);
						}
						*out_skip_frame = true;
						return XRT_SUCCESS;
					}
					// Another frame may have acquired (and failed before
					// presenting) while the lock was released: present THIS
					// fill's image.
					comp_vk_native_target_set_current_index(c->target, target_index);
				} else {
					vk->vkWaitForFences(vk->device, 1, fence_p, VK_TRUE, UINT64_MAX);
					vk->vkResetFences(vk->device, 1, fence_p);
				}
			} else {
				vk->vkQueueWaitIdle(queue);
			}
		}

		if (!cmd_freed) {
			vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);
		}
	}

	// Destroy temporary framebuffer after GPU is done
	if (target_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, target_fb, NULL);
	}

	if (ftime) {
		fp[5] = os_monotonic_get_ns();
	}

	// Present
	// #1394: `counted` false ⟹ present it, but measure nothing from it. The
	// present itself is what hands the acquired image back; every measurement
	// hung off it (the frame witness, the presentID chains, the residual ring
	// the #206 horizon is derived from, and the #902 vblank grid) would
	// otherwise be anchored on a frame that never became pixels.
	// #1748: the tag rides this commit — set here, under the lock, right
	// before it, so no other commit can carry it.
	vk_wl_move_sync_tag_present(c, ms_tag, ms_tag_x, ms_tag_y);
	// #2095 / ADR-055: a chained frame's present waits present_sem on the
	// GPU — the post batch signalled it after the COLOR→PRESENT barrier —
	// instead of the host having drained first.
	xret = comp_vk_native_target_present_ex(c->target, queue, /*counted=*/!frame_dropped,
	                                        ws_done ? ws->present_sem : VK_NULL_HANDLE);
	if (xret == XRT_SUCCESS && !frame_dropped) {
		// #1394: a dropped frame IS presented (it is the only way to give the
		// acquired image back) but never COUNTED. present_serial is the
		// fence-park's drop-if-superseded key — bumping it here would let a
		// parked fill mistake a recycled frame for a fresher one.
		c->present_serial++; // #1264 S1: the fence-park's drop-if-superseded key
	}
	/*
	 * #2095 / ADR-055 — a slot that did not complete its chain (left part-way
	 * for any of the reasons in ws_fail, or whose present failed outright)
	 * may hold a signal nothing waits, and a binary semaphore in that state
	 * poisons its next use. Drain both queues and recreate every semaphore
	 * in the ring before any later process_atlas — the slot contract's
	 * recreate-on-drop, applied to every way of leaving the chain.
	 */
	if (ws != NULL && (!ws_done || xret != XRT_SUCCESS)) {
		if (ws_acq_signalled) {
			// The pre batch was never submitted (command-buffer allocation
			// failed, or the DP path was not taken): the acquire signal is
			// still pending and the target was presented with nothing
			// waiting the presentation engine. Consume it on the host
			// before the reset destroys the semaphore.
			comp_vk_native_target_consume_acquire_signal(c->target, queue, ws->image_available);
			ws_acq_signalled = false;
		}
		vk_weave_sync_ring_reset(c, queue, ws_fail != NULL ? ws_fail : "present failed");
	}

	/*
	 * VK-0 (#1178) — one-shot deposit proof, DXR_VK_DEPOSIT_PROBE=1 only.
	 *
	 * Deliberately AFTER the present: it takes the consumer's GPU-side fence
	 * wait for real and then reads the texture back once, so its single CPU
	 * map is off the frame's critical path. No-op with the probe env unset,
	 * with the deposit off, and on every non-Windows platform.
	 */
	comp_vk_deposit_probe_once(comp_vk_native_renderer_get_deposit(c->renderer), queue);

	// #1394: nothing from a dropped frame enters the timing history — a frame
	// whose weave never reached the GPU would report an absurdly fast WEAVE
	// stage and poison every stage's mean.
	if (ftime && fp[1] != 0 && !frame_dropped) {
		fp[6] = os_monotonic_get_ns();
		vk_frame_timing_add(&s_ftiming, VK_FSTAGE_PRE, fp[0], fp[1]);
		vk_frame_timing_add(&s_ftiming, VK_FSTAGE_PREFLUSH, fp[1], fp[2]);
		vk_frame_timing_add(&s_ftiming, VK_FSTAGE_WEAVE, fp[2], fp[3]);
		vk_frame_timing_add(&s_ftiming, VK_FSTAGE_POSTWAIT, fp[3], fp[4]);
		vk_frame_timing_add(&s_ftiming, VK_FSTAGE_COMPOSITE, fp[4], fp[5]);
		vk_frame_timing_add(&s_ftiming, VK_FSTAGE_PRESENT, fp[5], fp[6]);
		vk_frame_timing_flush(&s_ftiming, fp[6]);
	}

#ifdef XRT_OS_WINDOWS
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_signal_paint_done(c->own_window);
	}
#endif

	if (xret != XRT_SUCCESS) {
		// Once the device is latched lost every weave fails, app frame and
		// repaint alike, at panel rate: the latch already logged why, so do
		// not add one error per frame until the app tears the session down.
		if (!comp_vk_native_renderer_is_device_lost(c->renderer) &&
		    !(c->target != NULL && comp_vk_native_target_is_device_lost(c->target))) {
			U_LOG_E("Failed to present");
		}
		return xret;
	}

	return xret;
}

/*!
 * #868 repaint loop: re-weave the last atlas at panel rate while the app is
 * between frames, so the viewer's eye position keeps driving the interlace even
 * when the app cannot keep up. The weave is f(atlas, eye position), and the
 * display processor re-samples the eyes at weave time — so replaying the same
 * atlas is not a wasted frame, it is a fresher one.
 *
 * Fires only once the app has already MISSED a full refresh (>= 2 panel
 * periods). A tighter gate loses the race against the app's next frame, and the
 * repaint then just steals the lock from a submission that was about to happen
 * anyway.
 *
 * Paces itself with the lock RELEASED, then takes it for the whole replay, so
 * the queue and the vendor weaver only ever see one caller.
 */
/*!
 * #902 kill switch: pace the repaint loop on the MEASURED vblank grid instead
 * of the compositor's assumed refresh rate.
 *
 * Default ON where a grid exists — but a grid only exists where the driver
 * supplies display timing, so on every other platform this is inert and the
 * loop keeps its current behaviour untouched.
 *
 * The switch is here because repaint scheduling has a bad track record: five
 * gap-filling variants looked right and lost on hardware before the #1257 slot
 * partition worked, and the failure mode was cadence instability that only an
 * eyeball caught. This one is A/B-able without a rebuild.
 *
 * DXR_VBLANK_GRID_PACING=0 / debug.dxr.vblank_grid_pacing 0 restores the
 * assumed-rate behaviour.
 */
/*!
 * #902: place the repaint at the MIDPOINT of the app's interval, not merely
 * wherever the quiet gate first allows it.
 *
 * Measured cause of this device's cadence problem, and it is not instability.
 * With the panel pinned and the app metronomic (CoV 3%), the repaint was
 * landing at phase 0.70 of the app's interval with SD 0.02 — so the on-screen
 * stream alternated 41.4 ms / 17.7 ms forever. Mean 29.56 ms and SD 11.87 both
 * fall straight out of that alternation; the entire ~40% interval CoV was
 * MISPLACEMENT, not variance.
 *
 * The quiet gate answers "is it safe to repaint yet", which was the right
 * question when the app's cadence was unknown. It is known now — to 3% — and
 * the grid supplies real vblanks, so the midpoint is a schedulable target
 * rather than a guess. Same weave count, same GPU cost; the weaves are simply
 * placed where the eye wants them.
 *
 * DEFAULT OFF, because as written this CANNOT WORK, and the reason is worth
 * more than the code. A hold can only ever DELAY a fire, never advance one —
 * and the repaint already fires LATE, at 0.70. So the hold is a no-op in the
 * best case (measured: phase 0.71 -> 0.70, unchanged) and a cost in the worst
 * (35.1 -> 28.6 fps, since retries burn ticks).
 *
 * Two attempts, both instructive:
 *   1. Hold placed AFTER the pacing block and under the lock. Strictly worse —
 *      phase 0.71 -> 0.83, CoV 41% -> 65% — because each rejected attempt paid
 *      another full pacing block before re-testing, so the retry itself
 *      dragged the fire later. Hold before the thing that blocks, or the hold
 *      becomes a delay.
 *   2. Hold moved above the pacing. Correct placement, still a no-op, for the
 *      structural reason above.
 *
 * What would actually work: the repaint sits at 0.70 because the #1257 gate's
 * WINDOW is placed there, and the fix is to move that window, not to add a
 * second gate downstream of it. That is the code with the five-failed-variant
 * history, so it wants a deliberate session and its own A/B rather than a
 * late-night patch.
 *
 * DXR_REPAINT_PHASE=1 / debug.dxr.repaint_phase 1 re-enables, for anyone who
 * wants to reproduce the above rather than take it on faith.
 */
static bool
dxr_repaint_phase_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		on = 0; // DEFAULT OFF — see the header comment: it cannot work as written.
		const char *e = getenv("DXR_REPAINT_PHASE");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] == '0') ? 0 : 1;
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.repaint_phase", sp) > 0 && sp[0] != '\0') {
				on = (sp[0] == '0') ? 0 : 1;
			}
		}
#endif
	}
	return on == 1;
}

/*!
 * #1394: is the app's own submission window open right now?
 *
 * True between xrBeginFrame and xrEndFrame — the span in which the app records
 * and submits its own rendering. A repaint that weaves inside this span submits
 * concurrently with the app, which on a shared submission context (Adreno: one
 * GSL context for every VkQueue in the process) corrupts the queue timestamp
 * and, when the loser is the vendor weaver's internal submit, wedges the
 * session permanently. See vk_compositor_begin_frame.
 *
 * The staleness escape keeps a never-closed window from disabling repaints for
 * good; see repaint.app_frame_begin_ns.
 */
#define VK_APP_SUBMIT_WINDOW_MAX_NS (500ULL * 1000 * 1000)

/*!
 * #1394: keep the late-weave fill out of the app's own submit window.
 * DXR_WEAVE_APP_SUBMIT_GUARD / `debug.dxr.weave_app_submit_guard`.
 *
 * DEFAULT OFF, and the measurements are why — this is a real trade, not a
 * free correctness win, so it is the panel owner's call rather than mine.
 * Measured on an NP02J (modelviewer, released plug-in v2.6.17 / CNSDK 0.10.67):
 *
 *              weave rate (fullscreen)   mini-window wedges
 *   guard off        40-47 Hz              6 / 21 toggles
 *   guard on         17.6-17.8 Hz          2 / 23 toggles
 *
 * It cuts the wedge rate by roughly two thirds and costs more than half the
 * weave rate, because nearly every fill it suppresses was landing inside the
 * app's render — which is exactly what made those fills unsafe. There is no
 * free lunch in that column.
 *
 * And it is NOT a cure. The app can submit outside any window the runtime can
 * see: the two wedges that survived the guard both landed on the first weave
 * after the mini-window transition, while the app was re-establishing its
 * session (xrBeginSession) rather than inside a frame. Only serialization can
 * close that, and the mechanism for it — VK_LAYER_DXR_queue_lock — cannot be
 * loaded on Android, where the Vulkan loader only discovers layers from the
 * *app's* APK.
 *
 * So the shipping answer to #1394 is the bounded hand-off (see
 * weave_hand.wedged), which makes a wedge survivable wherever it comes from.
 * This switch is here so the trade can be re-measured, and so it can be turned
 * on for a build that values a frozen-free window over fill rate.
 *
 * The clean way out is the vendor half (LeiaInc/CNSDK#733): a bounded fence
 * wait and a submit failure that is reported instead of asserted turns the
 * whole collision into one dropped frame.
 */
static bool
dxr_weave_app_submit_guard(void)
{
	static int on = -1;
	if (on < 0) {
		on = 0;
		const char *e = getenv("DXR_WEAVE_APP_SUBMIT_GUARD");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] == '0') ? 0 : 1;
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.weave_app_submit_guard", sp) > 0 && sp[0] != '\0') {
				on = (sp[0] == '0') ? 0 : 1;
			}
		}
#endif
		U_LOG_W(
		    "#1394: app-submit guard %s — a fill weave %s run while the app is "
		    "between xrBeginFrame and xrEndFrame "
		    "(DXR_WEAVE_APP_SUBMIT_GUARD / debug.dxr.weave_app_submit_guard)",
		    on ? "ON" : "OFF", on ? "will NOT" : "MAY");
	}
	return on == 1;
}

/*!
 * #1394: has the weave thread come back since we declared it wedged?
 *
 * Two independent pieces of evidence, both required: the repaint loop has
 * ticked at least once since the wedge (so the thread is not parked), and
 * c->mutex is free (so nothing is still holding it). Either alone is not
 * enough — the loop can tick while another thread legitimately holds the
 * lock, and the lock can be momentarily free while the weave is still parked
 * inside the vendor call, because the fill fence-park releases it.
 *
 * On success the caller may take c->mutex normally; this leaves it unheld.
 */
static bool
vk_weave_unwedged(struct comp_vk_native_compositor *c)
{
	if (!c->weave_hand.wedged) {
		return true;
	}
	if (c->weave_hand.heartbeat == c->weave_hand.wedged_heartbeat) {
		return false;
	}
	/*
	 * TOCTOU, and deliberately left open: between this unlock and the caller's
	 * real blocking os_mutex_lock, the weave thread can take c->mutex again
	 * and park in the vendor call, so the caller can still block. That is
	 * inherent to probing a lock rather than holding it, and the cost is one
	 * frame's worth of blocking before the next expiry re-declares the wedge —
	 * not the permanent freeze this whole change exists to remove. Closing it
	 * properly means making the caller's acquisition a bounded-retry trylock
	 * as well, which is a wider change than #1394 needs.
	 */
	if (os_mutex_trylock(&c->mutex) != 0) {
		return false;
	}
	os_mutex_unlock(&c->mutex);
	c->weave_hand.wedged = false;
	// The loop is producing again — a later slow frame starts a fresh count
	// rather than escalating on the strength of an episode that is over.
	c->weave_hand.consecutive_expiries = 0;
	U_LOG_W(
	    "#1394: the weave thread came back (repaint loop ticking, c->mutex free) — "
	    "un-wedging; the window resumes updating.");
	return true;
}

/*!
 * #1394: must an app-thread entry point refuse to take c->mutex right now?
 *
 * True only while the weave is wedged AND has not recovered. Every app-thread
 * site that would otherwise block on c->mutex consults this: layer_commit,
 * begin_frame's window-follow, and set_sys_info's atlas realloc. Skipping the
 * work is always safe — the output is frozen anyway — and it is what keeps
 * xrBeginFrame/xrEndFrame returning instead of blocking behind a lock that is
 * never released.
 */
static bool
vk_weave_blocked(struct comp_vk_native_compositor *c)
{
	if (!c->weave_hand.wedged) {
		return false;
	}
	return !vk_weave_unwedged(c);
}

static bool
vk_app_submit_window_open(const struct comp_vk_native_compositor *c)
{
	if (!dxr_weave_app_submit_guard() || !c->repaint.app_submit_window) {
		return false;
	}
	const uint64_t t0 = c->repaint.app_frame_begin_ns;
	if (t0 != 0 && os_monotonic_get_ns() - t0 > VK_APP_SUBMIT_WINDOW_MAX_NS) {
		return false;
	}
	return true;
}

#ifdef VK_MIDFRAME_FILL
/*!
 * #1905: fill at panel rate while the app is MID-FRAME (Android).
 *
 * Enable policy (dxr_midframe_fill_resolve, once at create): ON when
 * VK_LAYER_DXR_queue_lock is live on the app's device — the #902 marker
 * handshake, resolved through THIS device's vkGetDeviceProcAddr, so it is true
 * however the layer got into the chain (the oxr_vulkan.c injection, the app's
 * nativeLibraryDir, or the gpu_debug_layer_app settings path) and never
 * depends on a log line. Absent: OFF. DXR_MIDFRAME_FILL /
 * `debug.dxr.midframe_fill` "1" forces ON (test), "0" forces OFF; empty = auto.
 *
 * Why it needs the layer. Mid-frame fills put a runtime submit on the repaint
 * queue while the app is submitting on its own — and on Adreno both queues
 * land on ONE GSL context. The runtime's submits are serialised by c->mutex;
 * the app's own vkQueueSubmit calls are not, and cannot be from here. The
 * collision corrupts the context timestamp and the NEXT submit fails with
 * VK_ERROR_INITIALIZATION_FAILED: when that next submit is the runtime's,
 * comp_vk_native_queue_submit_retry recovers it; when it is the APP's, the
 * app's frame is lost silently (earthview lost 12 of its own submits in 30 s
 * under forced fills without the layer), and an app that waits a fence on it
 * would hang. The layer's per-queue lock wraps every vkQueue* call in the
 * process, the app's included — measured on the Lume phone with the layer
 * live: 0 GSL warnings, 0 submit -3, across forced and mid-frame fills.
 *
 * Why it exists. A GPU-bound Android app is never between frames: it is
 * either inside xrEndFrame (app_frame_in_progress) or rendering its next one,
 * and the legacy quiet gate ("quiet >= 1.2 periods since the last APP frame")
 * almost never opens inside a ~35 ms interval. Measured on a Lume phone
 * (Adreno 740, 60 Hz): earthview 0.0-0.2 fills/s, weave + face refresh at the
 * app's ~28 Hz while the panel and the vendor SDK sustain 60. With the layer
 * and this on: earthview W 50 Hz, model viewer W 31.5 Hz, app fps = baseline.
 *
 * What it changes (see vk_midframe_gate_open for the rule):
 *   - the `app_frame_in_progress` bail is dropped. Safe because on Android
 *     layer_accum is only written under c->mutex (the app accumulates into
 *     layer_stage, published at layer_commit), so a fill never reads a
 *     half-written frame;
 *   - between app frames a fill fires if the legacy gate says yes OR the
 *     present-paced rule says yes; while the app is mid-frame every fill
 *     (legacy-admitted too) must pass the present-paced spacing + duty rule;
 *   - every fill yields to a posted app frame (weave_hand.pending, re-checked
 *     under the lock); its GPU wait fence-parks unlocked by default
 *     (dxr_midframe_fill_park).
 * Off is the prior gating. (The layer_stage publish stays either way — it is
 * the same frame, published under the lock instead of written in place.)
 */
static bool
dxr_midframe_fill_resolve(bool layer_live)
{
	int forced = -1; // -1 = auto
	const char *e = getenv("DXR_MIDFRAME_FILL");
	if (e != NULL && e[0] != '\0') {
		forced = (e[0] == '1') ? 1 : 0;
	}
#ifdef XRT_OS_ANDROID
	else {
		char sp[PROP_VALUE_MAX] = {0};
		if (__system_property_get("debug.dxr.midframe_fill", sp) > 0 && sp[0] != '\0') {
			forced = (sp[0] == '1') ? 1 : 0;
		}
	}
#endif
	const bool on = forced >= 0 ? (forced == 1) : layer_live;
	U_LOG_W(
	    "#1905: mid-frame fill %s — %s (DXR_MIDFRAME_FILL / debug.dxr.midframe_fill: 1 forces ON, 0 "
	    "forces OFF, empty = auto on the queue-lock layer)",
	    on ? "ON" : "OFF",
	    forced == 1   ? (layer_live ? "forced ON; VK_LAYER_DXR_queue_lock is live"
	                                : "forced ON WITHOUT VK_LAYER_DXR_queue_lock: app submits are NOT "
	                                  "serialised with fills, expect Adreno GSL -3 / lost app submits")
	    : forced == 0 ? (layer_live ? "forced OFF; VK_LAYER_DXR_queue_lock is live"
	                                : "forced OFF; VK_LAYER_DXR_queue_lock absent")
	    : layer_live  ? "auto: VK_LAYER_DXR_queue_lock is live on this device (it serialises the app's "
	                    "submits with the fill's)"
	                  : "auto: VK_LAYER_DXR_queue_lock absent on this device, app submits would race the "
	                    "fill's on a shared GSL context");
	return on;
}

/*!
 * #1905: the duty-cycle cap for present-paced fills, in percent of wall time.
 * DXR_MIDFRAME_FILL_DUTY / `debug.dxr.midframe_fill_duty`, default 60,
 * clamped to [5, 100].
 *
 * The cap is a closed loop on MEASURED cost, not a prediction: fill_ema_ns is
 * a fill's WALL time, the unlocked fence-park included, so allowing one
 * present-paced fill start every fill_ema / duty keeps fills in flight at most
 * `duty` of the time. The park must stay in: a fill's GPU cost shows up as
 * park time, so it is the only brake on the GPU share fills take from a
 * GPU-saturated app. Measured on the Lume phone (layer live, park=1), model
 * viewer: wall-time duty -> fills 10.5/s, app 13.4 -> 9.9 fps = baseline,
 * weave 31.5 Hz; lock-held-only duty (park excluded) -> fills 13.6/s, app
 * 13.4 -> 7.3 fps, weave 25.3 Hz. Earthview was fine either way (~51 Hz).
 * 60 is chosen from the force-probe data (FORCE ran fills at ~18-32/s with no
 * app regression on model viewer and 10-30% on earthview). It applies to EVERY fill
 * that starts while the app is mid-frame — legacy-gate ones included (round 3;
 * exempting them let back-to-back legacy fills run the duty to 43-48%).
 * Between app frames legacy fills keep their old, unthrottled verdict.
 */
static uint32_t
dxr_midframe_fill_duty(void)
{
	static int duty = -1;
	if (duty < 0) {
		duty = 60;
		const char *e = getenv("DXR_MIDFRAME_FILL_DUTY");
#ifdef XRT_OS_ANDROID
		char sp[PROP_VALUE_MAX] = {0};
		if ((e == NULL || e[0] == '\0') && __system_property_get("debug.dxr.midframe_fill_duty", sp) > 0 &&
		    sp[0] != '\0') {
			e = sp;
		}
#endif
		if (e != NULL && e[0] != '\0') {
			const long v = strtol(e, NULL, 10);
			duty = v < 5 ? 5 : (v > 100 ? 100 : (int)v);
		}
		U_LOG_W(
		    "#1905: mid-frame fill duty cap %d%% (DXR_MIDFRAME_FILL_DUTY / "
		    "debug.dxr.midframe_fill_duty)",
		    duty);
	}
	return (uint32_t)duty;
}

/*!
 * #1905: may a mid-frame-schedule fill fence-park (release c->mutex across
 * its GPU wait, the #1264 S1 park)? DXR_MIDFRAME_FILL_PARK /
 * `debug.dxr.midframe_fill_park` — default 1 (park); "0" selects the
 * lock-held wait for A/B.
 *
 * History. Round 2 held c->mutex across the fill's GPU wait as a mitigation
 * for the Adreno GSL -3 (the park was the one window where the repaint
 * thread's wait ran beside the app's renderer_draw submit). It did not fix the
 * race — the race is CPU-side, between the app's own unlocked vkQueueSubmit
 * and any runtime submit; VK_LAYER_DXR_queue_lock fixes it — and it costs a
 * GPU-saturated app: model viewer with the layer, park=0 vs park=1, app fps
 * 13.2 -> 8.9 vs 13.4 -> 9.9 (baseline 13.5 -> 9.9), weave 25.8 vs 31.5 Hz;
 * earthview W 48.3 vs 50.2 Hz. The app's layer_commit waited out every fill's
 * GPU time. The park's other cost (renderer_draw may rewrite the atlas while
 * the fill's weave still reads it on the GPU) is the same as for every legacy
 * fill, which always parked. The lock-held wait stays BOUNDED when selected
 * (see the park site).
 */
static bool
dxr_midframe_fill_park(void)
{
	static int park = -1;
	if (park < 0) {
		park = 1;
		const char *e = getenv("DXR_MIDFRAME_FILL_PARK");
		if (e != NULL && e[0] != '\0') {
			park = (e[0] == '1') ? 1 : 0;
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.midframe_fill_park", sp) > 0 && sp[0] != '\0') {
				park = (sp[0] == '1') ? 1 : 0;
			}
		}
#endif
		U_LOG_W("#1905: mid-frame fill GPU wait: %s (DXR_MIDFRAME_FILL_PARK / debug.dxr.midframe_fill_park)",
		        park ? "fence-park, c->mutex released (default)" : "held under c->mutex (A/B, bounded 250 ms)");
	}
	return park == 1;
}

/*!
 * #1905: does the mid-frame schedule own this tick?
 *
 * Keyed on the resolved switch (c->repaint.mf.enabled), #1196 single weave ownership (the served-weave
 * stamps the rule paces off only exist there), the #1257 partition NOT being
 * engaged (it owns its own schedule), and the FORCE probe off (a probe keeps
 * the old path so it stays comparable). Deliberately NOT keyed on the gate
 * mode: that is 0 until the first u_repaint_gate_open, so keying on it made
 * the first tick of every session take the legacy bail.
 */
static bool
vk_midframe_active(const struct comp_vk_native_compositor *c)
{
	return c->repaint.mf.enabled && c->repaint.partition.next_release_ns == 0 && c->weave_hand.enabled == 1 &&
	       c->repaint.force != 1;
}

/*
 * #1905 ask 2 — non-blocking in-process hand-off.
 *
 * WHAT THE BLOCKING WAIT PROTECTED. Not the app's projection images:
 * comp_vk_native_renderer_draw blits them into the runtime atlas and waits
 * its own submit on the app thread, before the request is posted. What the
 * served weave still reads is (a) the single runtime atlas, (b) compositor
 * state the commit wrote for it (layer_accum, eff_layout, repaint.view_*,
 * the capture source), and (c) on some frames the APP's swapchain images
 * directly — window-space layers composited into the atlas, the Local2D
 * flatten/composite, and zones. (a) and (b) are only rewritten by the NEXT
 * layer_commit, under c->mutex; (c) is rewritten whenever the app reacquires.
 *
 * SO: no second atlas. The next commit drains the outstanding request
 * (vk_async_handoff_drain) before it publishes layer_stage or touches the
 * atlas — that IS the depth-1 bound, and since everything the weave reads is
 * written only after it, the single atlas is never overwritten mid-sample.
 * A second atlas would buy nothing: commit and weave serialise on c->mutex
 * anyway. Frames whose weave reads app images (c) keep the
 * blocking wait (vk_async_handoff_eligible), as do zero-copy frames (the
 * "atlas" is then the app's own image).
 *
 * #2356: window-space layers are no longer one of them on this path —
 * layer_commit submits their composite into the atlas itself, on the serve's
 * queue, before the post (vk_async_composite_window_space_at_commit); the
 * weave then skips its own stamp, and the app's reuse of a layer image is
 * held at xrWaitSwapchainImage until that submit retires — the #2095
 * backpressure. Local2D and zones still read app images from the weave.
 *
 * The served weave now runs while the app is submitting its next frame, so
 * its queue work goes to the runtime-owned queue (see the queue choice in
 * vk_dp_weave_and_present) — on the app's queue it queued behind the app's
 * GPU work and starved the fills. The switch still requires
 * VK_LAYER_DXR_queue_lock (the #902 marker the mid-frame fill keys on): on
 * Adreno the runtime queue shares the GSL context with the app's, the race
 * #1910 measured. Auto-ON on that layer (dxr_async_handoff_resolve).
 */
static bool
dxr_async_handoff_resolve(bool layer_live, bool rt_queue, int single, int *out_forced)
{
	/*
	 * AUTO-ON: on when the queue-lock layer is live, single weave ownership
	 * is on and a runtime-owned queue exists. Measured on the Lume phone
	 * (earthview, layer live, serve on the runtime queue): GetFace 53.8 ->
	 * 59.8 Hz (flat 60 Hz presents), fills 28 -> 26/s, hand-off wait 6.0 ->
	 * 0.54 ms, app +11%. Exactly "1" forces ON (still needs single ownership
	 * and a runtime queue — without them it is unsafe or a regression), exactly
	 * "0" disables, anything else is auto. The env, when set non-empty, wins
	 * over the prop.
	 */
	int forced = -1; // -1 = auto
	const char *e = getenv("DXR_ASYNC_HANDOFF");
	if (e != NULL && e[0] != '\0') {
		forced = strcmp(e, "1") == 0 ? 1 : strcmp(e, "0") == 0 ? 0 : -1;
	}
#ifdef XRT_OS_ANDROID
	else {
		char sp[PROP_VALUE_MAX] = {0};
		if (__system_property_get("debug.dxr.async_handoff", sp) > 0) {
			forced = strcmp(sp, "1") == 0 ? 1 : strcmp(sp, "0") == 0 ? 0 : -1;
		}
	}
#endif
	const bool base = single == 1 && rt_queue;
	const bool on = forced == 0 ? false : forced == 1 ? base : (base && layer_live);
	*out_forced = forced;
	U_LOG_W(
	    "#1905: non-blocking frame hand-off %s — %s (DXR_ASYNC_HANDOFF / debug.dxr.async_handoff: \"1\" forces "
	    "ON with no fallback, \"0\" disables, anything else = auto on the queue-lock layer, falling back to "
	    "blocking only while non-blocking measurably costs the app throughput — #1962)",
	    on ? "ON" : "OFF",
	    forced == 0   ? "disabled"
	    : single != 1 ? "needs single weave ownership (#1196), which is off"
	    : !rt_queue   ? "no runtime-owned VkQueue: the serve would queue behind the app's next frame on its "
	                    "queue and starve the fills"
	    : forced == 1 ? (layer_live ? "forced ON; VK_LAYER_DXR_queue_lock is live"
	                                : "forced ON WITHOUT VK_LAYER_DXR_queue_lock: app submits are NOT serialised "
	                                  "with the weave thread's, expect Adreno GSL -3 / lost app submits")
	    : layer_live  ? "auto: VK_LAYER_DXR_queue_lock is live and the serve runs on the runtime-owned queue"
	                  : "auto: VK_LAYER_DXR_queue_lock absent on this device — xrEndFrame keeps waiting for the "
	                    "weave");
	return on;
}

/*!
 * #1905 ask 2: may THIS frame's weave run without the app waiting for it?
 * Only when the served weave reads nothing the app owns — see the design
 * note above. Called under c->mutex, after the frame's layer scan.
 */
static struct comp_vk_native_async_frame
vk_async_frame_facts(const struct comp_vk_native_compositor *c, bool zero_copy)
{
	struct comp_vk_native_async_frame f = {
	    .enabled = c->hand_async.enabled,
	    // The serve must be able to run on the runtime-owned queue + pool (the
	    // pool is created after the switch resolves and its failure drops the
	    // queue) — on the app's queue it starves the fills.
	    .runtime_queue = c->repaint_queue != VK_NULL_HANDLE && c->repaint_cmd_pool != VK_NULL_HANDLE,
	    .zero_copy = zero_copy,
	    .local_2d = c->local_2d_last_frame,
	    .zones = c->zones_frame,
	    .zone_mask = c->active_zone_mask != NULL,
	    .has_window_space = false,
	    .window_space_at_commit = c->ws_composited_at_commit,
	};
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_WINDOW_SPACE) {
			f.has_window_space = true;
			break;
		}
	}
	return f;
}

static bool
vk_async_handoff_eligible(const struct comp_vk_native_compositor *c, bool zero_copy)
{
	// #2356: a window-space frame qualifies once layer_commit composited its
	// layers itself (vk_async_composite_window_space_at_commit).
	const struct comp_vk_native_async_frame f = vk_async_frame_facts(c, zero_copy);
	return comp_vk_native_async_frame_eligible(&f);
}

/*!
 * #2356: decide, at commit, that this frame's window-space layers are
 * composited into the atlas by a separate stamp batch (instead of inside the
 * weave's own command buffer) — so the frame may take the non-blocking
 * hand-off while the app's layer images stay protected.
 *
 * DECIDED AND TAGGED HERE; RECORDED AND SUBMITTED BY THE SERVE. Every app-
 * thread placement of the Vulkan work cost the app its frame on a Nubia Pad 2:
 * v1 submitted + host-waited here (14 ms at 220 MHz, 33 fps), v2 submitted
 * here (~6 ms inside vkQueueSubmit, 38.5 fps), v3/v4 recorded here (~5.5 ms of
 * recording at any GPU clock, 45.5 fps). Now the app thread only tags the
 * layer images; the serve records and submits the batch as its first act
 * (vk_ws_stamp_submit_for_serve) on the RUNTIME queue — the queue the serve
 * runs on — and it is ordered by the GPU:
 *
 *  - AFTER the app's writes to its layer image and renderer_draw's atlas
 *    writes: renderer_draw host-waited its own fence on the app's queue just
 *    before this, and that fence covers everything submitted there before
 *    it (the app's rendering into the layer image included). Exactly the
 *    reasoning that already lets the non-blocking serve run on this queue.
 *  - BEFORE the served weave: same queue, later in submission order, and the
 *    stamp ends in a full ALL_COMMANDS barrier, so the crop, the transparency
 *    probe and the DP's own submits (the DP was created against this queue,
 *    #868; on the #2095 chain its pre_sem signal covers every earlier
 *    command on the queue) all see the composited atlas. A frame stamped here
 *    is therefore always served on the runtime queue, blocking or not
 *    (vk_dp_weave_and_present's serve_rt).
 *  - BEFORE the app overwrites the layer image: the image is tagged HERE with
 *    the stamp's serial and xrWaitSwapchainImage waits the stamp's fence for
 *    it (vk_ws_stamp_wait_image; if the serve has not yet run it first lets
 *    it run) — the #2095 backpressure, for this one batch. With a
 *    multi-image layer swapchain it has long retired by then.
 *  - BEFORE the next stamp / renderer_draw rewrites the atlas: the fence, at
 *    the top of the next commit (vk_ws_stamp_retire_before_draw) — normally
 *    already signalled, because the serve that followed it on the same queue
 *    was drained.
 *
 * It is the SAME GPU work the weave used to record
 * (vk_compositor_render_window_space_into_atlas, incl. the #1795 linear path),
 * moved, not duplicated; repaints and fills replay the atlas, which now
 * already carries the overlay (#868).
 *
 * Only when the frame would otherwise qualify (comp_vk_native_async_composite_ws_at_commit);
 * every other frame keeps the weave-time composite. On any failure
 * c->ws_composited_at_commit stays false and the weave composites the layers
 * as before (and the frame stays blocking).
 *
 * App thread, c->mutex held, after renderer_draw (the atlas holds the
 * projection content in SHADER_READ_ONLY_OPTIMAL, and stays so until the serve
 * — fills are skipped while a request is pending) and after the commit's drain
 * of the previous non-blocking weave.
 */
static void
vk_async_composite_window_space_at_commit(struct comp_vk_native_compositor *c, bool zero_copy)
{
	struct vk_bundle *vk = &c->vk;

	c->ws_composited_at_commit = false;
	const struct comp_vk_native_async_frame f = vk_async_frame_facts(c, zero_copy);
	if (!comp_vk_native_async_composite_ws_at_commit(&f) || c->renderer == NULL || c->eff_layout.cols == 0 ||
	    c->eff_layout.rows == 0) {
		return;
	}
	const uint64_t t0 = os_monotonic_get_ns();

	os_mutex_lock(&c->ws_stamp.mutex);
	const uint64_t t_lk = os_monotonic_get_ns();
	// One outstanding at most (already retired / discarded at the top of this
	// commit; this is the bound for the case that wait gave up).
	c->ws_stamp.pending_submit = false;
	if (!vk_ws_stamp_retire_locked(c)) {
		os_mutex_unlock(&c->ws_stamp.mutex);
		return;
	}
	if (c->ws_stamp.pool == VK_NULL_HANDLE) {
		// Its own pool, on the runtime queue's family: the renderer's belongs
		// to this thread's renderer_draw, the repaint pool to the weave thread.
		VkCommandPoolCreateInfo pci = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		    .queueFamilyIndex = (uint32_t)c->repaint_queue_family,
		};
		VkCommandBufferAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = 1,
		};
		VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		bool ok = vk->vkCreateCommandPool(vk->device, &pci, NULL, &c->ws_stamp.pool) == VK_SUCCESS;
		if (ok) {
			ai.commandPool = c->ws_stamp.pool;
			ok = vk->vkAllocateCommandBuffers(vk->device, &ai, &c->ws_stamp.cmd) == VK_SUCCESS;
		}
		if (ok && c->ws_stamp.fence == VK_NULL_HANDLE) {
			ok = vk->vkCreateFence(vk->device, &fci, NULL, &c->ws_stamp.fence) == VK_SUCCESS;
		}
		if (!ok) {
			if (c->ws_stamp.pool != VK_NULL_HANDLE) {
				vk->vkDestroyCommandPool(vk->device, c->ws_stamp.pool, NULL);
			}
			c->ws_stamp.pool = VK_NULL_HANDLE;
			c->ws_stamp.cmd = VK_NULL_HANDLE;
			os_mutex_unlock(&c->ws_stamp.mutex);
			return;
		}
	}
	// Decided, not recorded: the serve records AND submits it as its first act
	// (vk_ws_stamp_submit_for_serve), on the runtime queue, from this frame's
	// published layer state (stable under c->mutex until the next commit,
	// which drains that serve first). The app thread does no Vulkan work for
	// it at all: v2 submitted here (~6 ms in that vkQueueSubmit), v3/v4
	// recorded here (~5.5 ms of recording on a Nubia Pad 2, at any GPU
	// clock). The layer images are tagged NOW, so an xrWaitSwapchainImage
	// that races the serve still waits for it (vk_ws_stamp_wait_image).
	c->ws_stamp.pending_submit = true;
	const uint64_t serial = ++c->ws_stamp.serial;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const struct comp_layer *l = &c->layer_accum.layers[i];
		if (l->data.type == XRT_LAYER_WINDOW_SPACE && l->sc_array[0] != NULL) {
			comp_vk_native_swapchain_note_stamp(l->sc_array[0], l->data.window_space.sub.image_index,
			                                    serial);
		}
	}
	c->ws_composited_at_commit = true;
	os_mutex_unlock(&c->ws_stamp.mutex);

	// TRACE: the app thread's cost — the decision and the tags only.
	const uint64_t d = os_monotonic_get_ns() - t0;
	os_mutex_lock(&c->weave_hand.mutex);
	c->hand_async.win_ws_commit++;
	vk_ws_stamp_ema(&c->hand_async.ws_commit_ema_ns, d);
	vk_ws_stamp_ema(&c->hand_async.ws_lock_ema_ns, t_lk - t0);
	os_mutex_unlock(&c->weave_hand.mutex);

	static bool s_logged_on = false;
	if (!s_logged_on) {
		s_logged_on = true;
		U_LOG_W(
		    "#2356: window-space layers are composited by the serve (recorded + submitted on the runtime "
		    "queue as its first act); layer_commit only tags the layer images — no app-thread Vulkan work "
		    "(first frame: %.3f ms on the app thread)",
		    (double)d / 1e6);
	}
}

//! TRACE: fold one app-side hand-off wait into the EMA. weave_hand.mutex held.
static void
vk_async_note_wait(struct comp_vk_native_compositor *c, uint64_t d)
{
	const uint64_t ema = c->hand_async.wait_ema_ns;
	c->hand_async.wait_ema_ns = ema == 0 ? (d == 0 ? 1 : d) : (ema * 7 + d) / 8;
}

/*
 * #1905/#1962: harm-scored fallback (see hand_async.fallback). P = one panel
 * period. The sample is the app's frame interval, admit to admit, attributed
 * to the mode the PREVIOUS frame was posted in (its blocking wait, or the
 * drain the next commit paid for it, both land inside that interval).
 *
 * - WARM-UP: nothing is scored for the first VK_ASYNC_WARMUP_FRAMES frames
 *   AND VK_ASYNC_WARMUP_NS of a session, and again after any swapchain
 *   creation, effective-layout / target / 2D-3D change, a frame that cannot
 *   go non-blocking, an abandoned serve, or a gap > VK_ASYNC_GAP_NS. #1962:
 *   the first 16 frames of every model-viewer launch drained 19-43 ms (app
 *   warm-up) and tripped the old scorer for the whole session.
 * - SETTLE: the first VK_ASYNC_SETTLE samples after a mode switch mix both
 *   modes and are discarded.
 * - TRIP (non-blocking -> blocking), judged per VK_ASYNC_FB_WINDOW samples:
 *   the drain exceeded a FULL P on more than half of them AND the mean app
 *   interval is worse than 2P AND, when a blocking reference exists from an
 *   earlier fallback, worse than 1.1x that reference (hysteresis — async
 *   already proved it beats blocking there). The #1939 case (13 fps, ~42 ms
 *   drains) trips; #1962's model viewer (55-59 fps phone, 38-39 tablet,
 *   8-16 ms drains) does not.
 * - BLOCKING: every full window of blocking samples refreshes the blocking
 *   reference interval. Probing waits for one.
 * - PROBE: VK_ASYNC_FIRST_PROBE_NS after a trip, then every VK_ASYNC_PROBE_NS
 *   after a failed probe, a WINDOW of non-blocking frames (settle +
 *   VK_ASYNC_FB_WINDOW samples). It RECOVERS if its mean app interval is not
 *   worse than 1.05x the blocking reference, or if the window would not trip
 *   on its own. (The old probe judged ONE frame against P/2 straight after a
 *   blocking stretch — it could never pass: no recovery in ~25 #1962 runs.)
 */
#define VK_ASYNC_FB_WINDOW 32
#define VK_ASYNC_FB_STALL_NS (500ULL * 1000) //!< trace-row "stall" (win_stalls), not a scoring input
#define VK_ASYNC_WARMUP_FRAMES 60
#define VK_ASYNC_WARMUP_NS (1ULL * 1000 * 1000 * 1000)
#define VK_ASYNC_GAP_NS (250ULL * 1000 * 1000)
#define VK_ASYNC_SETTLE 2
#define VK_ASYNC_FIRST_PROBE_NS (1ULL * 1000 * 1000 * 1000)
#define VK_ASYNC_PROBE_NS (5ULL * 1000 * 1000 * 1000)
//! Trips / recoveries / probe failures logged at WARN before dropping to INFO.
#define VK_ASYNC_FB_WARN_MAX 4

//! The panel period the compositor was sized for.
static uint64_t
vk_async_period_ns(const struct comp_vk_native_compositor *c)
{
	const double hz = (c->display_refresh_rate > 1.0f) ? (double)c->display_refresh_rate : 60.0;
	return (uint64_t)(U_TIME_1S_IN_NS / hz);
}

//! What, if it changes, restarts the warm-up: the effective layout, the
//! target size and the 2D/3D state. FNV-1a over the fields.
static uint64_t
vk_async_fb_cfg_key(const struct comp_vk_native_compositor *c, uint32_t tgt_w, uint32_t tgt_h)
{
	const uint64_t v[8] = {c->eff_layout.views,
	                       c->eff_layout.cols,
	                       c->eff_layout.rows,
	                       c->eff_layout.tile_w,
	                       c->eff_layout.tile_h,
	                       tgt_w,
	                       tgt_h,
	                       c->hardware_display_3d};
	uint64_t h = 1469598103934665603ULL;
	for (size_t i = 0; i < ARRAY_SIZE(v); i++) {
		h = (h ^ v[i]) * 1099511628211ULL;
	}
	return h;
}

static void
vk_async_fb_window_reset(struct comp_vk_native_compositor *c)
{
	c->hand_async.fb_n = 0;
	c->hand_async.fb_over_p = 0;
	c->hand_async.fb_iv_ns = 0;
	c->hand_async.fb_drain_ns = 0;
}

//! Publish the trace-visible state. App thread.
static void
vk_async_fb_publish(struct comp_vk_native_compositor *c, bool fallback, bool probing, int trip, int rec, int fail)
{
	os_mutex_lock(&c->weave_hand.mutex);
	c->hand_async.fallback = fallback;
	c->hand_async.probing = probing;
	c->hand_async.trips += (uint32_t)trip;
	c->hand_async.recoveries += (uint32_t)rec;
	c->hand_async.probe_fails += (uint32_t)fail;
	os_mutex_unlock(&c->weave_hand.mutex);
}

/*!
 * #1905/#1962: judge a full window of samples — trip, refresh the blocking
 * reference, or settle a probe. App thread, c->mutex held.
 */
static void
vk_async_fb_judge(struct comp_vk_native_compositor *c, uint64_t now, uint64_t p)
{
	const uint32_t n = c->hand_async.fb_n;
	const uint32_t over = c->hand_async.fb_over_p;
	const uint64_t mean_iv = c->hand_async.fb_iv_ns / n;
	const double iv_ms = (double)mean_iv / 1e6;
	const double drain_ms = (double)(c->hand_async.fb_drain_ns / n) / 1e6;
	const uint64_t ref = c->hand_async.fb_blk_ref_iv_ns;
	const double ref_ms = (double)ref / 1e6;
	const double p_ms = (double)p / 1e6;
	const bool harmful = over * 2 > n && mean_iv > 2 * p;
	vk_async_fb_window_reset(c);

	if (c->hand_async.fallback && !c->hand_async.probing) {
		c->hand_async.fb_blk_ref_iv_ns = mean_iv; // newest blocking reference
		return;
	}

	if (!c->hand_async.fallback) {
		if (!harmful || (ref != 0 && mean_iv * 10 <= ref * 11)) {
			return;
		}
		c->hand_async.fb_next_probe_ns = now + VK_ASYNC_FIRST_PROBE_NS;
		c->hand_async.fb_blk_ref_iv_ns = 0; // re-measure blocking before the probe
		vk_async_fb_publish(c, true, false, 1, 0, 0);
		const uint32_t t = c->hand_async.trips;
		if (t > VK_ASYNC_FB_WARN_MAX) {
			U_LOG_I("#1905/#1962: hand-off fallback trip #%u: drain>P %u/%u, app iv %.2f ms", t, over, n,
			        iv_ms);
			return;
		}
		/*
		 * #2095: what "commit drain" measures. Host-wait path: the wait for the
		 * previous serve, whose own host drains contain the weave's GPU time.
		 * GPU chain: the serve returns without waiting the GPU, so the drain is
		 * the wait for the serve's CPU work PLUS the top-of-commit wait on the
		 * previous chained weave's fence (vk_weave_sync_wait_latest) — i.e.
		 * still the whole time this commit stood behind the previous weave,
		 * measured where it is now paid rather than where it used to be. A
		 * trip under the chain means the weave's GPU time itself exceeds the
		 * app's frame, which blocking cannot improve; ADR-055 expects silence.
		 */
		U_LOG_W(
		    "#1905/#1962: non-blocking hand-off -> BLOCKING (trip #%u): over %u frames the commit drain "
		    "(serve wait + previous weave's fence under the #2095 chain) "
		    "exceeded P = %.2f ms on %u (mean drain %.2f ms) and the app interval averaged %.2f ms > 2P "
		    "(last blocking window: %.2f ms, 0 = none) — the served weave runs behind the app's queued "
		    "frames and costs throughput. Probing a %u-frame non-blocking window in %llu s.",
		    t, n, p_ms, over, drain_ms, iv_ms, ref_ms, VK_ASYNC_FB_WINDOW,
		    (unsigned long long)(VK_ASYNC_FIRST_PROBE_NS / 1000000000ULL));
		return;
	}

	// The probe window is complete.
	if (!harmful || mean_iv * 20 <= ref * 21) {
		vk_async_fb_publish(c, false, false, 0, 1, 0);
		const uint32_t r = c->hand_async.recoveries;
		if (r > VK_ASYNC_FB_WARN_MAX) {
			U_LOG_I("#1905/#1962: hand-off recovery #%u: app iv %.2f vs blocking %.2f ms", r, iv_ms,
			        ref_ms);
			return;
		}
		U_LOG_W(
		    "#1905/#1962: hand-off probe window RECOVERED -> non-blocking (recovery #%u): %u frames, app "
		    "interval %.2f ms vs blocking %.2f ms, drain > P = %.2f ms on %u (mean drain %.2f ms).",
		    r, n, iv_ms, ref_ms, p_ms, over, drain_ms);
		return;
	}
	c->hand_async.fb_next_probe_ns = now + VK_ASYNC_PROBE_NS;
	vk_async_fb_publish(c, true, false, 0, 0, 1);
	const uint32_t f = c->hand_async.probe_fails;
	if (f > VK_ASYNC_FB_WARN_MAX) {
		U_LOG_I("#1905/#1962: hand-off probe #%u failed: app iv %.2f vs blocking %.2f ms", f, iv_ms, ref_ms);
		return;
	}
	U_LOG_W(
	    "#1905/#1962: hand-off probe window failed (#%u), staying BLOCKING: %u frames, app interval %.2f ms "
	    "vs blocking %.2f ms, drain > P = %.2f ms on %u (mean drain %.2f ms). Next probe in %llu s.",
	    f, n, iv_ms, ref_ms, p_ms, over, drain_ms, (unsigned long long)(VK_ASYNC_PROBE_NS / 1000000000ULL));
}

/*!
 * #1905/#1962: score the previous frame and decide whether THIS frame goes
 * non-blocking. Every frame on the weave-hand-off path calls it — @p eligible
 * false (vk_async_handoff_eligible said no) always returns false and restarts
 * the warm-up. App thread, c->mutex held. Rules: the block comment above.
 */
static bool
vk_async_fallback_admit(struct comp_vk_native_compositor *c, bool eligible, uint32_t tgt_w, uint32_t tgt_h)
{
	if (!eligible) {
		c->hand_async.fb_prev_valid = false;
		c->hand_async.fb_warm_frames = 0; // forces the re-arm below on the next eligible frame
		c->hand_async.fb_cfg_key = 0;
		return false;
	}
	if (c->hand_async.forced == 1) {
		return true; // forced ON: an experiment, never second-guessed
	}

	const uint64_t now = os_monotonic_get_ns();
	const uint64_t p = vk_async_period_ns(c);
	const uint64_t iv = c->hand_async.fb_last_admit_ns != 0 ? now - c->hand_async.fb_last_admit_ns : 0;
	c->hand_async.fb_last_admit_ns = now;

	os_mutex_lock(&c->weave_hand.mutex);
	const uint32_t sc_gen = c->hand_async.sc_gen;
	os_mutex_unlock(&c->weave_hand.mutex);
	const uint64_t key = vk_async_fb_cfg_key(c, tgt_w, tgt_h);

	const bool cfg_changed = key != c->hand_async.fb_cfg_key || sc_gen != c->hand_async.fb_sc_gen_seen;
	if (cfg_changed || c->hand_async.fb_rearm || iv == 0 || iv > VK_ASYNC_GAP_NS) {
		c->hand_async.fb_cfg_key = key;
		c->hand_async.fb_sc_gen_seen = sc_gen;
		c->hand_async.fb_rearm = false;
		c->hand_async.fb_warm_frames = VK_ASYNC_WARMUP_FRAMES;
		c->hand_async.fb_warm_until_ns = now + VK_ASYNC_WARMUP_NS;
		c->hand_async.fb_prev_valid = false;
		vk_async_fb_window_reset(c);
		if (cfg_changed) {
			c->hand_async.fb_blk_ref_iv_ns = 0; // measured for another configuration
		}
		if (c->hand_async.probing) {
			// An interrupted probe proves nothing: back to blocking, retry soon.
			c->hand_async.fb_next_probe_ns = now + VK_ASYNC_FIRST_PROBE_NS;
			vk_async_fb_publish(c, true, false, 0, 0, 0);
		}
	} else if (c->hand_async.fb_prev_valid) {
		if (c->hand_async.fb_warm_frames > 0 || now < c->hand_async.fb_warm_until_ns) {
			if (c->hand_async.fb_warm_frames > 0) {
				c->hand_async.fb_warm_frames--;
			}
		} else if (c->hand_async.fb_settle > 0) {
			c->hand_async.fb_settle--;
		} else {
			const bool sample_async = c->hand_async.fb_prev_async;
			const bool want_async = !c->hand_async.fallback || c->hand_async.probing;
			if (sample_async == want_async) {
				c->hand_async.fb_n++;
				c->hand_async.fb_iv_ns += iv;
				if (sample_async) {
					c->hand_async.fb_drain_ns += c->hand_async.fb_last_drain_ns;
					if (c->hand_async.fb_last_drain_ns > p) {
						c->hand_async.fb_over_p++;
					}
				}
			}
		}
	}

	if (c->hand_async.fb_n >= VK_ASYNC_FB_WINDOW) {
		vk_async_fb_judge(c, now, p);
	}

	// Decide this frame.
	bool post_async;
	if (!c->hand_async.fallback || c->hand_async.probing) {
		post_async = true;
	} else if (now >= c->hand_async.fb_next_probe_ns && c->hand_async.fb_blk_ref_iv_ns != 0 &&
	           c->hand_async.fb_warm_frames == 0 && now >= c->hand_async.fb_warm_until_ns) {
		vk_async_fb_window_reset(c);
		vk_async_fb_publish(c, true, true, 0, 0, 0);
		post_async = true;
	} else {
		post_async = false;
	}
	if (c->hand_async.fb_prev_valid && post_async != c->hand_async.fb_prev_async) {
		c->hand_async.fb_settle = VK_ASYNC_SETTLE;
	}
	c->hand_async.fb_prev_async = post_async;
	c->hand_async.fb_prev_valid = true;
	return post_async;
}

enum vk_async_drain
{
	VK_ASYNC_DRAIN_CLEAR,      //!< nothing outstanding, or it was served; c->mutex NOT held
	VK_ASYNC_DRAIN_LOCK_TAKEN, //!< abandoned late weave; c->mutex IS held (trylock won)
	VK_ASYNC_DRAIN_WEDGED,     //!< abandoned and c->mutex held by the weave: drop this frame
};

/*!
 * #1905 ask 2: THE BOUND. Wait for the posted-but-unawaited weave before the
 * caller touches anything it reads or records from. In the normal case (app
 * frame longer than the weave) it was served long ago and this returns at once.
 *
 * @p from_commit: layer_commit's drain consumes the request (clears
 * outstanding_seq) and feeds the trace; any other app-thread entry point (the
 * zone-mask API — its state is read by the serve's tail, and the tail's
 * trigger-gated captures record on the renderer's pool and submit on the app
 * queue, as the zone-mask API does) only waits for it.
 *
 * Same 2 s deadline, abandon-by-serial and trylock evidence test as the
 * blocking wait in layer_commit (#1394), for the same reasons — repeated here
 * rather than shared so the non-Android frame path stays byte-identical.
 * Called with c->mutex NOT held.
 */
static enum vk_async_drain
vk_async_handoff_drain(struct comp_vk_native_compositor *c, bool from_commit)
{
	const uint64_t t0 = os_monotonic_get_ns();
	bool abandoned = false;
	os_mutex_lock(&c->weave_hand.mutex);
	const uint64_t my_seq = c->hand_async.outstanding_seq;
	if (my_seq == 0) {
		os_mutex_unlock(&c->weave_hand.mutex);
		if (from_commit) {
			c->hand_async.fb_last_drain_ns = 0; // app thread: the #1962 scorer's input
		}
		return VK_ASYNC_DRAIN_CLEAR;
	}
	if (from_commit) {
		c->hand_async.outstanding_seq = 0;
	}
	const uint64_t deadline_ns = t0 + 2ULL * 1000 * 1000 * 1000;
	while (c->weave_hand.pending && c->weave_hand.seq == my_seq) {
		os_cond_wait_timeout_ns(&c->weave_hand.cond, &c->weave_hand.mutex, 100ULL * 1000 * 1000);
		if (!c->weave_hand.pending || c->weave_hand.seq != my_seq) {
			break;
		}
		if ((uint64_t)os_monotonic_get_ns() < deadline_ns) {
			continue;
		}
		// Expired: withdraw, so a serve that completes later is dropped.
		c->weave_hand.pending = false;
		c->weave_hand.seq++;
		c->weave_hand.result = XRT_SUCCESS;
		c->weave_hand.skip_frame = true;
		abandoned = true;
		break;
	}
	if (!abandoned) {
		c->weave_hand.consecutive_expiries = 0;
	}
	if (from_commit) {
		const uint64_t d = os_monotonic_get_ns() - t0;
		vk_async_note_wait(c, d);
		if (d > VK_ASYNC_FB_STALL_NS) {
			c->hand_async.win_stalls++;
		}
		// #1962: scored at this frame's admit (vk_async_fallback_admit),
		// app thread like this. An abandoned serve restarts the warm-up.
		c->hand_async.fb_last_drain_ns = d;
		if (abandoned) {
			c->hand_async.fb_rearm = true;
		}
	}
	const uint64_t hb_at_expiry = c->weave_hand.heartbeat;
	os_mutex_unlock(&c->weave_hand.mutex);

	if (!abandoned) {
		return VK_ASYNC_DRAIN_CLEAR;
	}

	// The #1394 evidence test, verbatim in intent: a free c->mutex means the
	// weave is late, not gone (escalate only on repetition); a held one means
	// it is parked inside the vendor weaver.
	c->weave_hand.consecutive_expiries++;
	if (os_mutex_trylock(&c->mutex) == 0) {
		c->repaint.armed = false;
		if (c->weave_hand.consecutive_expiries >= 3) {
			c->weave_hand.wedged_heartbeat = hb_at_expiry;
			c->weave_hand.wedged = true;
			U_LOG_E(
			    "#1394/#1905: %u consecutive 2 s expiries on the non-blocking hand-off — treating the "
			    "weave as wedged even though c->mutex is free.",
			    c->weave_hand.consecutive_expiries);
		} else {
			U_LOG_W(
			    "#1394/#1905: the previous frame's weave took over 2 s — dropped it (%u in a row); "
			    "c->mutex is free, so the weave thread is late, not wedged.",
			    c->weave_hand.consecutive_expiries);
		}
		return VK_ASYNC_DRAIN_LOCK_TAKEN;
	}
	c->repaint.armed = false;
	c->weave_hand.wedged_heartbeat = hb_at_expiry;
	c->weave_hand.wedged = true;
	U_LOG_E(
	    "#1394/#1905: weave thread unresponsive for 2 s and c->mutex is held — abandoning the weave "
	    "(non-blocking hand-off drain). The app keeps running; the window will not update until the "
	    "thread returns.");
	return VK_ASYNC_DRAIN_WEDGED;
}

/*!
 * #1905 ask 2: drain for an app-thread entry point outside layer_commit (the
 * zone-mask API). Returns false when the weave is wedged — the caller then
 * fails rather than race a parked weave's tail on the renderer's pool.
 */
static bool
vk_async_handoff_quiesce(struct comp_vk_native_compositor *c)
{
	switch (vk_async_handoff_drain(c, /*from_commit=*/false)) {
	case VK_ASYNC_DRAIN_LOCK_TAKEN: os_mutex_unlock(&c->mutex); return true;
	case VK_ASYNC_DRAIN_WEDGED: return false;
	default: return true;
	}
}

/*!
 * #1905 ask 2: the app frame's post-weave tail, for a request nobody waited
 * on. Mirrors what layer_commit runs after a served blocking weave (the #902
 * app-interval EMA, the #1257 gate, the ADR-027 zone sideband, the
 * post-compose capture and the composite tap). Weave thread, c->mutex held —
 * the same lock the blocking path runs it under, so the serialisation is
 * unchanged; only the thread differs.
 */
static void
vk_async_handoff_tail(struct comp_vk_native_compositor *c, bool skip_frame, xrt_result_t xret)
{
	if (skip_frame) {
		return;
	}
	if (xret != XRT_SUCCESS) {
		// A blocking frame returned this from xrEndFrame; nobody is waiting
		// now, so it is logged (throttled) and the frame is lost — exactly
		// what happens to a failed fill.
		static uint64_t s_logged_ns = 0;
		const uint64_t now_ns = os_monotonic_get_ns();
		if (s_logged_ns == 0 || now_ns - s_logged_ns > 5ULL * 1000 * 1000 * 1000) {
			s_logged_ns = now_ns;
			U_LOG_W(
			    "#1905: non-blocking app weave failed (xrt_result %d) — frame dropped. Throttled to one "
			    "line per 5 s.",
			    (int)xret);
		}
		return;
	}
	const uint64_t now_af = os_monotonic_get_ns();
	if (c->repaint.last_app_frame_ns != 0) {
		const uint64_t d = now_af - c->repaint.last_app_frame_ns;
		if (d > 1000000ULL && d < 500000000ULL) {
			c->repaint.app_interval_ns =
			    c->repaint.app_interval_ns == 0 ? d : (c->repaint.app_interval_ns * 7 + d) / 8;
		}
	}
	c->repaint.last_app_frame_ns = now_af;
	u_repaint_gate_on_app_frame(&c->repaint.gate, c->repaint.last_app_frame_ns);

	vk_sync_zone_mask_to_dp(c);
	vk_native_dispatch_capture(c, MCP_CAPTURE_MODE_POST_COMPOSE);
	vk_native_dispatch_composite_tap(c);
}

/*!
 * #1905: may a present-paced fill start at @p now_ns? OR-ed with the legacy
 * gate between app frames (there it only ever ADDS fills); AND-ed with it while
 * the app is mid-frame (vk_midframe_app_mid), where it is the throttle every
 * fill must pass.
 *
 *  1. HALF A PERIOD past the last present (served app weave END, or fill END),
 *     so the fill targets the NEXT vblank rather than the one the last present
 *     already took.
 *  2. Fill START to fill START >= max(0.9 P, fill_ema * 100 / duty). The 0.9 P
 *     floor keeps it to one fill per panel period (same spacing constant as
 *     the #1257 stall branches); the duty term is the governor — it caps the
 *     share of wall time fills hold c->mutex at `duty` percent, measured from
 *     actual fills (dxr_midframe_fill_duty).
 *
 * No prediction of the app's next post: the round-1 predictor refused ~100%
 * of fills on device and froze its own estimate (it only updated on the fills
 * it refused). App priority is instead structural — a posted app frame always
 * wins the lock race (weave_hand.pending, checked under the lock), and the
 * duty cap bounds how long the app can wait for c->mutex in aggregate.
 *
 * @p duty_refused, when non-NULL, reports that (2)'s duty term was the reason.
 */
static bool
vk_midframe_gate_open(const struct comp_vk_native_compositor *c,
                      uint64_t now_ns,
                      uint64_t period_ns,
                      bool *duty_refused)
{
	if (duty_refused != NULL) {
		*duty_refused = false;
	}
	const uint64_t last_end = c->repaint.mf.serve_end_ns > c->repaint.gate.last_repaint_end_ns
	                              ? c->repaint.mf.serve_end_ns
	                              : c->repaint.gate.last_repaint_end_ns;
	if (last_end == 0 || now_ns < last_end || now_ns - last_end < period_ns / 2) {
		return false;
	}
	const uint64_t last_fill = c->repaint.gate.last_repaint_ns;
	if (last_fill != 0 && now_ns > last_fill) {
		const uint64_t since = now_ns - last_fill;
		if (since < (period_ns * 9) / 10) {
			return false;
		}
		const uint64_t duty_gap = c->repaint.mf.fill_ema_ns * 100 / dxr_midframe_fill_duty();
		if (since < duty_gap) {
			if (duty_refused != NULL) {
				*duty_refused = true;
			}
			return false;
		}
	}
	return true;
}

/*!
 * #1905: is the app MID-FRAME (between xrBeginFrame and the end of its
 * xrEndFrame submit)? This is the window where fills compete with the app for
 * c->mutex and the GPU, so every fill admitted in it — by the legacy gate or
 * the present-paced rule — must also pass vk_midframe_gate_open's spacing +
 * duty rule. Between frames the legacy gate keeps its unthrottled verdict.
 */
static bool
vk_midframe_app_mid(const struct comp_vk_native_compositor *c)
{
	return c->repaint.app_frame_in_progress || c->repaint.app_submit_window;
}

//! #1905: count a duty refusal into the trace tally — once per withheld fill
//! (0.9 P), not once per P/4 loop tick.
static void
vk_midframe_note_duty_skip(struct comp_vk_native_compositor *c, uint64_t now_ns, uint64_t period_ns)
{
	const uint64_t last = c->repaint.mf.last_duty_skip_ns;
	if (last == 0 || now_ns < last || now_ns - last >= (period_ns * 9) / 10) {
		c->repaint.mf.skip_duty++;
		c->repaint.mf.last_duty_skip_ns = now_ns;
	}
}

//! #1905: is an app-frame weave posted and not yet served? Takes the hand-off
//! leaf lock; legal with c->mutex held (c->mutex -> weave_hand.mutex only).
static bool
vk_midframe_app_weave_pending(struct comp_vk_native_compositor *c)
{
	os_mutex_lock(&c->weave_hand.mutex);
	const bool pending = c->weave_hand.pending;
	os_mutex_unlock(&c->weave_hand.mutex);
	return pending;
}
#endif // VK_MIDFRAME_FILL

static bool
dxr_vblank_grid_pacing_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		on = 1;
		const char *e = getenv("DXR_VBLANK_GRID_PACING");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] == '0') ? 0 : 1;
		}
#ifdef XRT_OS_ANDROID
		else {
			char sp[PROP_VALUE_MAX] = {0};
			if (__system_property_get("debug.dxr.vblank_grid_pacing", sp) > 0 && sp[0] != '\0') {
				on = (sp[0] == '0') ? 0 : 1;
			}
		}
#endif
	}
	return on == 1;
}

#ifdef XRT_OS_WINDOWS
/*!
 * DXR_HUB_FILL (default on; "0" = the compositor-locked repaint exactly as
 * before). Read once.
 */
static bool
dxr_hub_fill_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("DXR_HUB_FILL");
		on = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	return on == 1;
}

/*!
 * DXR_HUB_FILL: engage the fill once the hub is wired (create). One WARN
 * stating the mode. The repaint thread may already be running; it reads
 * hub_fill.on per tick and takes the ordinary path until this lands.
 */
static void
vk_hub_fill_engage(struct comp_vk_native_compositor *c)
{
	const bool want = dxr_hub_fill_enabled();
	const bool on = want && comp_hub_d3d11_set_fill_mode(c->split, true);
	InterlockedExchange(&c->hub_fill.on, on ? 1 : 0);
	if (on) {
		U_LOG_W(
		    "VK hub fill: ON (DXR_HUB_FILL) — between app frames the repaint thread re-weaves the last "
		    "atlas with fresh eyes on the hub, at most once per refresh (half a period after the last "
		    "present, 0.9 of a period after the last weave), WITHOUT the compositor lock; plain "
		    "projection frames on xbridge ingress only, not under the #1257 partition. "
		    "DXR_HUB_FILL=0 restores the compositor-locked repaint.");
	} else {
		U_LOG_W("VK hub fill: OFF (%s) — the compositor-locked repaint, as before",
		        want ? "the hub refused it: client-presents or no scanout target" : "DXR_HUB_FILL=0");
	}
}

/*!
 * DXR_HUB_FILL: one repaint-loop tick on the hub route. Returns false when this
 * is not a fill tick (fill off, the #1257 partition engaged, the force probe,
 * or a frame the hub will not fill — planes / masks / zones / DIRECT ingress):
 * the caller then takes the ordinary, compositor-locked path, unchanged.
 *
 * Why no c->mutex and no app_frame_in_progress bail here: the replay re-weaves
 * the egress slot the last app frame already transported, on the hub's own
 * device. It reads no layer_accum, records no Vulkan work and touches no
 * VkSwapchain — the three things that bail protects. What it does touch (the
 * hub's immediate context, its frame state, its target's frame-latency token
 * accounting) is serialised by the hub's own mutex, which the app thread holds
 * across its hub block (comp_hub_d3d11_app_lock) and this only ever TRY-locks.
 * c->split's lifetime is held by hub_fill.life (also try-locked).
 *
 * What it reads of the tier: hub_fill.on, repaint.force, repaint.partition,
 * repaint.armed and the opt-in #1394 submit-window stamps — all read unlocked,
 * as the ordinary path's own pre-checks already read them; armed is re-checked
 * by the hub (fill_app_wove) under its lock. The canvas is the hub's copy of
 * the last app frame's. Repaint-thread-only: the trace and repaint.count.
 *
 * Never blocks except in the hub's pacer (scanout wait + #884 late sleep), and
 * that runs with no lock held. The present is capped by the hub's
 * frame-latency token admission (#1339): no token without waiting, no fill.
 */
static bool
vk_hub_fill_tick(struct comp_vk_native_compositor *c, uint64_t period_ns, double hz)
{
	if (c->hub_fill.on == 0 || c->repaint.force == 1 || c->repaint.partition.next_release_ns != 0) {
		return false;
	}
	if (os_mutex_trylock(&c->hub_fill.life) != 0) {
		u_repaint_trace_bail_race(&c->repaint.trace); // a retire is in progress
		return true;
	}
	struct comp_hub_d3d11 *hub = c->split;
	if (hub == NULL || !comp_hub_d3d11_fill_eligible(hub)) {
		os_mutex_unlock(&c->hub_fill.life);
		return false;
	}
	if (!c->repaint.armed || vk_app_submit_window_open(c)) {
		os_mutex_unlock(&c->hub_fill.life);
		u_repaint_trace_bail_armed(&c->repaint.trace);
		return true;
	}
	if (!comp_hub_d3d11_fill_gate_open(hub, os_monotonic_get_ns(), period_ns)) {
		os_mutex_unlock(&c->hub_fill.life);
		u_repaint_trace_bail_gate(&c->repaint.trace);
		return true;
	}
	void *hold = NULL;
	const bool got_hold = comp_hub_d3d11_fill_pace_hold(hub, &hold);
	os_mutex_unlock(&c->hub_fill.life);
	if (!got_hold) {
		u_repaint_trace_bail_race(&c->repaint.trace); // the app is in the hub
		return true;
	}
	// #2342 P2c / #884: the hub's pacer, unlocked (the hold is AddRef'd).
	const uint64_t pace_t0 = os_monotonic_get_ns();
	comp_hub_d3d11_repaint_pace_wait(hold);
	u_repaint_trace_pace(&c->repaint.trace, pace_t0, os_monotonic_get_ns());

	const uint64_t fire_t0 = os_monotonic_get_ns();
	if (os_mutex_trylock(&c->hub_fill.life) != 0) {
		u_repaint_trace_bail_race(&c->repaint.trace);
		return true;
	}
	hub = c->split;
	const enum comp_hub_d3d11_fill_result r =
	    hub != NULL ? comp_hub_d3d11_fill(hub, period_ns) : COMP_HUB_D3D11_FILL_GATED;
	os_mutex_unlock(&c->hub_fill.life);
	switch (r) {
	case COMP_HUB_D3D11_FILL_FIRED:
		c->repaint.count++;
		u_repaint_trace_fire(&c->repaint.trace, fire_t0, os_monotonic_get_ns());
		if (!c->hub_fill.fire_logged) {
			c->hub_fill.fire_logged = true;
			U_LOG_W(
			    "VK hub fill: first fill presented (panel %.1f Hz) — re-weaving the published egress "
			    "slot on the scanout adapter without the compositor lock",
			    hz);
		}
		break;
	case COMP_HUB_D3D11_FILL_BUSY: u_repaint_trace_bail_race(&c->repaint.trace); break;
	case COMP_HUB_D3D11_FILL_GATED:
	case COMP_HUB_D3D11_FILL_INELIGIBLE:
	default: u_repaint_trace_bail_gate(&c->repaint.trace); break;
	}
	return true;
}
#endif // XRT_OS_WINDOWS

static void *
vk_repaint_thread(void *ptr)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)ptr;

#ifdef XRT_OS_WINDOWS
	// #1264 S2: real-time-media scheduling for the fill thread.
	u_fill_thread_join_mmcss("vk");
#endif

	while (os_thread_helper_is_running(&c->repaint_thread)) {
		const double hz = (c->display_refresh_rate > 1.0f) ? (double)c->display_refresh_rate : 60.0;
		uint64_t period_ns = (uint64_t)(U_TIME_1S_IN_NS / hz);

		/*
		 * #902: prefer the MEASURED panel period over the assumed one.
		 *
		 * `hz` above is what the compositor was told at create time. On a
		 * variable-refresh panel that is a snapshot, not a fact: measured on
		 * the NP02J moving 59.86 <-> 119.71 Hz inside one session with no
		 * swapchain recreate, while this loop paced a hardcoded 60 — so it
		 * targeted half the real rate for as long as the boost lasted, which
		 * is precisely the interactive stretch where cadence matters most.
		 *
		 * 0 means the grid cannot vouch for a period (no display-timing, no
		 * fresh anchor, feed stopped), and then the assumed rate stands. That
		 * is deliberately the ONLY fallback: substituting anything else here
		 * would rebuild the open-loop guess this replaces.
		 */
		if (dxr_vblank_grid_pacing_enabled() && c->target != NULL) {
			bool clamped = false;
			uint64_t measured_ns = comp_vk_native_target_vblank_period_ns(c->target);
			/*
			 * FLOOR THE PERIOD AT THE ASSUMED ONE — never pace FASTER than
			 * the compositor was sized for.
			 *
			 * This is a hang fix, not a tuning choice. Following the panel's
			 * touch-triggered 60 -> 120 boost asks for a weave every 8.35 ms
			 * while a weave costs ~21 ms of GPU at these clocks: a ~2.5x
			 * overcommit. The submissions back up until a fence inside the
			 * vendor weaver stops signalling, and the whole session wedges —
			 * captured on device as the repaint thread parked in
			 * process_atlas_weave -> vkWaitForFences while the app thread sat
			 * in layer_commit's os_cond_wait waiting for it. Reproduced by
			 * rotating the model, which is exactly what triggers the boost.
			 *
			 * So the grid's value here is correcting the period we already
			 * planned for (59.86 vs an assumed 60.00, and any mode change
			 * DOWNWARD in rate), not chasing every boost the platform offers.
			 * Pacing faster needs a measured sustainable-rate budget, which
			 * does not exist yet; until it does, refusing to chase is the only
			 * honest option.
			 */
			// FASTER means a different mode, not rounding: 1e9/60 assumed vs a
			// measured 16666666 ns tripped a strict `<` (#2068). Same 1%
			// deadband the grid itself uses for a mode change.
			if (measured_ns != 0 && measured_ns * 100 < period_ns * 99) {
				if (!c->repaint.grid_clamp_logged) {
					c->repaint.grid_clamp_logged = true;
					U_LOG_W("#902: measured %.3f ms is FASTER than the assumed %.3f ms — "
					        "clamping. Chasing the panel's boost overcommits the GPU "
					        "and wedges the weave; see the comment at this site.",
					        measured_ns / 1e6, period_ns / 1e6);
				}
				measured_ns = 0; // keep the assumed period
				clamped = true;
			}
			if (measured_ns != 0) {
				if (measured_ns != c->repaint.last_grid_period_ns) {
					U_LOG_W("#902: repaint pacing on the measured grid — %.3f ms "
					        "(%.2f Hz); assumed was %.3f ms (%.2f Hz)",
					        measured_ns / 1e6, 1e9 / (double)measured_ns,
					        period_ns / 1e6, hz);
					c->repaint.last_grid_period_ns = measured_ns;
				}
				period_ns = measured_ns;
			} else if (c->repaint.last_grid_period_ns != 0) {
				// Two very different reasons to be on the assumed rate, and
				// conflating them sent me looking for a lost feed when the
				// grid was working perfectly and simply being clamped.
				U_LOG_W("#902: repaint pacing back on the assumed rate (%.2f Hz) — %s",
				        hz,
				        clamped ? "measured rate clamped (panel faster than we can sustain)"
				                : "grid no longer trusted (feed stopped or stale)");
				c->repaint.last_grid_period_ns = 0;
			}
		}

		/*
		 * #1196: this wait doubles as the request inbox. Sleep at most a
		 * quarter period (the old cadence), but wake immediately when
		 * layer_commit posts an app frame, and serve it FIRST — under the
		 * lock, unconditionally: it is not gated by armed / quiet /
		 * app_frame_in_progress, all of which describe REPAINTS. The app
		 * frame is the real thing the repaint exists to keep alive.
		 */
		// #1257 partition: with a known fill schedule the window segments
		// are only a few ms wide, so tick fine enough to land in them.
		// Keyed on the throttle actually being ENGAGED, not the raw env —
		// a refused tier keeps stock behavior.
		const uint64_t tick_ns =
		    (c->repaint.partition.next_release_ns != 0) ? period_ns / 12 : period_ns / 4;

		// #1394: liveness beacon for vk_weave_unwedged. One plain increment per
		// iteration; it stops the instant this thread parks inside the vendor
		// weave, which is exactly the condition it exists to report.
		c->weave_hand.heartbeat++;

		/*
		 * #1394: take the REQUEST under the hand-off's own lock, run the
		 * weave under c->mutex, then publish the result under the hand-off
		 * lock again — never both at once.
		 *
		 * The weave used to run with the inbox lock (c->mutex) held for its
		 * whole duration, which is what made the requester's 2 s deadline
		 * unreachable: its cond wait timed out on schedule and then blocked
		 * re-acquiring c->mutex from a weave thread parked inside the vendor
		 * weaver. Holding only c->mutex here keeps the serialization the
		 * weave actually needs (compositor state, the DP, the queue) while
		 * leaving the requester a lock it can always get back.
		 *
		 * Lock order is one-way: **c->mutex may be held across
		 * weave_hand.mutex, never the reverse.** weave_hand.mutex is the leaf.
		 * The only nesting anywhere is in vk_compositor_layer_commit, where
		 * the frame path holds c->mutex and then takes weave_hand.mutex to
		 * post the request; this loop takes them strictly one at a time. So
		 * the two can never deadlock.
		 */
		bool serve = false;
		uint64_t serve_seq = 0;
		bool h_zero_copy = false, h_ftime = false;
		uint64_t h_fp0 = 0;
		uint64_t h_zc_image = 0, h_zc_view = 0;
		int32_t h_zc_format = 0;
		uint32_t h_zc_w = 0, h_zc_h = 0, h_tgt_w = 0, h_tgt_h = 0;
#ifdef VK_MIDFRAME_FILL
		bool h_async = false;
#endif

		os_mutex_lock(&c->weave_hand.mutex);
		if (!c->weave_hand.pending) {
			os_cond_wait_timeout_ns(&c->weave_hand.cond, &c->weave_hand.mutex, tick_ns);
		}
		if (c->weave_hand.pending) {
			serve = true;
			serve_seq = c->weave_hand.seq;
			h_zero_copy = c->weave_hand.zero_copy;
			h_zc_image = c->weave_hand.zc_image_u64;
			h_zc_view = c->weave_hand.zc_view_u64;
			h_zc_format = c->weave_hand.zc_format;
			h_zc_w = c->weave_hand.zc_width;
			h_zc_h = c->weave_hand.zc_height;
			h_tgt_w = c->weave_hand.tgt_width;
			h_tgt_h = c->weave_hand.tgt_height;
			h_ftime = c->weave_hand.ftime;
			h_fp0 = c->weave_hand.fp0;
#ifdef VK_MIDFRAME_FILL
			h_async = c->weave_hand.async;
#endif
		}
		os_mutex_unlock(&c->weave_hand.mutex);

		if (serve) {
			xrt_result_t h_result = XRT_ERROR_VULKAN;
			bool h_skip = true;
			uint64_t h_fp[8] = {0};
			// The frame path's own start mark, taken by the requester before it
			// handed off. VK_FSTAGE_PRE is measured from it, so a zero here is
			// an epoch-length first interval in DXR_FRAME_STAGE_TIMING.
			h_fp[0] = h_fp0;

#ifdef VK_MIDFRAME_FILL
			// #1905 (trace): the app's interval as this thread sees it, serve
			// START to serve START. Outlier-rejecting: a sample > 2x the EMA
			// (a hitch, a pause) is dropped, and only three in a row reseed —
			// so one 400 ms stall cannot poison it. 0 means "no data".
			{
				const uint64_t s_now = os_monotonic_get_ns();
				const uint64_t s_prev = c->repaint.mf.serve_start_ns;
				if (s_prev != 0 && s_now > s_prev) {
					const uint64_t d = s_now - s_prev;
					const uint64_t ema = c->repaint.mf.serve_iv_ema_ns;
					if (ema == 0 || d <= 2 * ema) {
						c->repaint.mf.serve_iv_ema_ns = ema == 0 ? d : (ema * 7 + d) / 8;
						c->repaint.mf.serve_iv_rejects = 0;
					} else if (++c->repaint.mf.serve_iv_rejects >= 3) {
						c->repaint.mf.serve_iv_ema_ns = d;
						c->repaint.mf.serve_iv_rejects = 0;
					}
				}
				c->repaint.mf.serve_start_ns = s_now;
			}
#endif

			os_mutex_lock(&c->mutex);
			if (os_thread_helper_is_running(&c->repaint_thread) && c->display_processor != NULL &&
			    c->target != NULL) {
				h_skip = false;
#ifdef VK_MIDFRAME_FILL
				c->hand_async.serving = h_async;
				const uint64_t serve_t0 = os_monotonic_get_ns();
#endif
				h_result = vk_dp_weave_and_present(c, /*is_repaint=*/false, h_zero_copy, h_zc_image,
				                                   h_zc_view, h_zc_format, h_zc_w, h_zc_h, h_tgt_w,
				                                   h_tgt_h, h_ftime, h_fp, &h_skip);
#ifdef VK_MIDFRAME_FILL
				c->hand_async.serving = false;
				{
					// #2356 TRACE: serve wall time (weave_hand.mutex: the row reads it there).
					const uint64_t sd = os_monotonic_get_ns() - serve_t0;
					os_mutex_lock(&c->weave_hand.mutex);
					vk_ws_stamp_ema(&c->hand_async.serve_ema_ns, sd);
					os_mutex_unlock(&c->weave_hand.mutex);
				}
#endif
			}
			// else: torn down under the waiter. Fail the frame, never strand it.
#ifdef VK_MIDFRAME_FILL
			// #1905 ask 2: nobody waits for a non-blocking request, so its
			// post-weave tail runs here, still under c->mutex.
			// Only for a request that is still the live one: a serve the
			// requester abandoned (#1394) must not stamp the gate or consume
			// a capture. c->mutex -> weave_hand.mutex is the legal order.
			if (h_async) {
				os_mutex_lock(&c->weave_hand.mutex);
				const bool live = c->weave_hand.pending && c->weave_hand.seq == serve_seq;
				os_mutex_unlock(&c->weave_hand.mutex);
				if (live) {
					vk_async_handoff_tail(c, h_skip, h_result);
				}
			}
#endif
			os_mutex_unlock(&c->mutex);
#ifdef VK_MIDFRAME_FILL
			// #1905: the app weave's present is the "last present" a mid-frame
			// fill paces off — stamped here, on the weave thread, at the END.
			c->repaint.mf.serve_end_ns = os_monotonic_get_ns();
#endif

			os_mutex_lock(&c->weave_hand.mutex);
			// Drop the result if this request was abandoned (or superseded)
			// while we were weaving — the requester has already returned and
			// its frame is gone.
			if (c->weave_hand.pending && c->weave_hand.seq == serve_seq) {
				c->weave_hand.result = h_result;
				c->weave_hand.skip_frame = h_skip;
				c->weave_hand.served++;
				c->weave_hand.pending = false;
				os_cond_broadcast(&c->weave_hand.cond);
			}
			os_mutex_unlock(&c->weave_hand.mutex);
			continue; // an app frame just presented; no repaint this tick
		}
		if (!os_thread_helper_is_running(&c->repaint_thread)) {
			break;
		}
		c->repaint.ticks++;

		if (u_repaint_trace_enabled(&c->repaint.trace)) {
			const uint64_t tn = os_monotonic_get_ns();
			u_repaint_trace_tick(&c->repaint.trace, tn);
#ifdef VK_MIDFRAME_FILL
			const uint64_t mf_row_before = c->repaint.trace.last_report_ns;
#endif
			u_repaint_trace_report(&c->repaint.trace, tn, "vk", &c->repaint.gate, period_ns,
			                       &c->repaint.partition);
#ifdef VK_MIDFRAME_FILL
			// #1905: companion to the #1257 row, emitted only when that row
			// just went out (so at its ~5 s cadence, trace-gated, never per
			// frame) — kept out of u_repaint_gate.h so no other backend's row
			// changes. Window tallies over the same 5 s.
			if (mf_row_before != 0 && c->repaint.trace.last_report_ns != mf_row_before) {
				const uint64_t win = c->repaint.mf.win_start_ns != 0 && tn > c->repaint.mf.win_start_ns
				                         ? tn - c->repaint.mf.win_start_ns
				                         : 0;
				os_mutex_lock(&c->weave_hand.mutex);
				const uint32_t ha_async = c->hand_async.win_async;
				const uint32_t ha_total = c->hand_async.win_async + c->hand_async.win_sync;
				const uint32_t ha_stalls = c->hand_async.win_stalls;
				const double ha_wait_ms = (double)c->hand_async.wait_ema_ns / 1e6;
				const char *ha_mode = !c->hand_async.enabled      ? "blocking"
				                      : c->hand_async.forced == 1 ? "async"
				                      : c->hand_async.probing     ? "probe"
				                      : c->hand_async.fallback    ? "fallback"
				                                                  : "auto";
				const uint32_t ha_trips = c->hand_async.trips;
				const uint32_t ha_rec = c->hand_async.recoveries;
				const uint32_t ha_pfail = c->hand_async.probe_fails;
				const uint32_t ha_ws = c->hand_async.win_ws_commit;
				const double ha_ws_ms = (double)c->hand_async.ws_commit_ema_ns / 1e6;
				const double ha_ws_sub_ms = (double)c->hand_async.ws_sub_ema_ns / 1e6;
				const double ha_ws_ret_ms = (double)c->hand_async.ws_retire_ema_ns / 1e6;
				const uint32_t ha_ws_iw = c->hand_async.win_ws_img_waits;
				const double ha_ws_iw_ms = (double)c->hand_async.ws_img_wait_ema_ns / 1e6;
				const double ha_serve_ms = (double)c->hand_async.serve_ema_ns / 1e6;
				const double ha_clk_ms = (double)c->hand_async.commit_lock_ema_ns / 1e6;
				const double ha_wlk_ms = (double)c->hand_async.ws_lock_ema_ns / 1e6;
				const double ha_wrec_ms = (double)c->hand_async.ws_rec_ema_ns / 1e6;
				const double ha_wend_ms = (double)c->hand_async.ws_end_ema_ns / 1e6;
				double ha_prof[8];
				for (uint32_t pi = 0; pi < 8; pi++) {
					ha_prof[pi] = (double)c->hand_async.ws_prof_ema_ns[pi] / 1e6;
				}
				c->hand_async.win_ws_img_waits = 0;
				c->hand_async.win_async = 0;
				c->hand_async.win_sync = 0;
				c->hand_async.win_stalls = 0;
				c->hand_async.win_ws_commit = 0;
				os_mutex_unlock(&c->weave_hand.mutex);
				// #2095: the app thread's wait on the previous chained weave at
				// the top of layer_commit (EMA) — where GPU completion is now
				// observed; 0 while the host-wait path is live.
				os_mutex_lock(&c->wsync.mutex);
				const double wsync_prev_ms = (double)c->wsync.wait_prev_ema_ns / 1e6;
				os_mutex_unlock(&c->wsync.mutex);
				const double duty_pct =
				    win != 0 ? 100.0 * (double)c->repaint.mf.win_busy_ns / (double)win : 0.0;
				U_LOG_W(
				    "#1905 trace site=vk midframe{on=%d legacy_fires=%u midframe_fires=%u in_frame=%u "
				    "skip_pending=%u skip_duty=%u duty=%.0f%%/%u%% fill_ema=%.2fms parked_ema=%.2fms "
				    "app_iv=%.1fms park=%d layer=%d} handoff{mode=%s async=%d frames=%u/%u "
				    "wait_ema=%.2fms stalls=%u trips=%u recovered=%u probe_fails=%u wsync_prev=%.2fms "
				    "ws_commit=%u ws_commit_ema=%.2fms ws_sub_ema=%.2fms ws_retire_ema=%.2fms "
				    "ws_img_waits=%u ws_img_wait_ema=%.2fms serve_ema=%.2fms commit_lock_ema=%.2fms "
				    "ws_lock_ema=%.2fms ws_rec_ema=%.2fms ws_end_ema=%.2fms rec{begin=%.2f dead=%.2f "
				    "setup=%.2f cin=%.2f stamp=%.2f cout=%.2f end=%.2f}ms}",
				    (int)vk_midframe_active(c), c->repaint.mf.legacy_fires,
				    c->repaint.mf.midframe_fires, c->repaint.mf.in_frame, c->repaint.mf.skip_pending,
				    c->repaint.mf.skip_duty, duty_pct, dxr_midframe_fill_duty(),
				    (double)c->repaint.mf.fill_ema_ns / 1e6, (double)c->repaint.mf.parked_ema_ns / 1e6,
				    (double)c->repaint.mf.serve_iv_ema_ns / 1e6, (int)dxr_midframe_fill_park(),
				    (int)c->repaint.mf.layer_live, ha_mode, (int)c->hand_async.enabled, ha_async,
				    ha_total, ha_wait_ms, ha_stalls, ha_trips, ha_rec, ha_pfail, wsync_prev_ms, ha_ws,
				    ha_ws_ms, ha_ws_sub_ms, ha_ws_ret_ms, ha_ws_iw, ha_ws_iw_ms, ha_serve_ms, ha_clk_ms,
				    ha_wlk_ms, ha_wrec_ms, ha_wend_ms, ha_prof[VK_WS_PROF_BEGUN],
				    ha_prof[VK_WS_PROF_DEAD], ha_prof[VK_WS_PROF_SETUP], ha_prof[VK_WS_PROF_CIN],
				    ha_prof[VK_WS_PROF_STAMP], ha_prof[VK_WS_PROF_COUT], ha_prof[VK_WS_PROF_END]);
				c->repaint.mf.legacy_fires = 0;
				c->repaint.mf.midframe_fires = 0;
				c->repaint.mf.in_frame = 0;
				c->repaint.mf.skip_pending = 0;
				c->repaint.mf.skip_duty = 0;
				c->repaint.mf.win_busy_ns = 0;
				c->repaint.mf.win_start_ns = tn;
			}
#endif
		}

		// #868 diag: where the loop actually goes. A repaint that never fires
		// is indistinguishable from one that fires and produces nothing unless
		// the gate state is sampled — this is what caught the loop never
		// starting at all. Probe-only: at one line/second it is far too noisy
		// for the default path.
		if (c->repaint.force == 1 && (c->repaint.ticks % 240) == 0) {
			U_LOG_W("#868 vk repaint: ticks=%llu count=%llu armed=%d in_frame=%d "
			        "quiet_ns=%llu",
			        (unsigned long long)c->repaint.ticks, (unsigned long long)c->repaint.count,
			        (int)c->repaint.armed, (int)c->repaint.app_frame_in_progress,
			        (unsigned long long)(os_monotonic_get_ns() - c->repaint.last_app_frame_ns));
		}

#ifdef XRT_OS_WINDOWS
		// DXR_HUB_FILL: on the hub route a fill is hub-only work; it runs here,
		// without c->mutex and without the app_frame_in_progress bail below.
		// false = not a fill tick; take the ordinary path.
		if (vk_hub_fill_tick(c, period_ns, hz)) {
			continue;
		}
#endif
#ifdef VK_MIDFRAME_FILL
		// #1905: under the mid-frame schedule the app being inside xrEndFrame
		// is not a reason to skip — layer_accum is only written under the
		// lock, and a posted app frame is checked under it below. `armed` and
		// the opt-in #1394 submit-window guard still apply.
		const bool mf_on = vk_midframe_active(c);
		if (!c->repaint.armed || vk_app_submit_window_open(c) || (c->repaint.app_frame_in_progress && !mf_on)) {
#else
		if (!c->repaint.armed || c->repaint.app_frame_in_progress || vk_app_submit_window_open(c)) {
#endif
			u_repaint_trace_bail_armed(&c->repaint.trace);
			continue;
		}
		// #1748: a move-sync drag wants a weave every refresh (see
		// vk_wl_move_fill_due). An unlocked hint; re-checked under the lock.
		const bool move_fill = vk_wl_move_fill_due(c, period_ns);
		// #1257: cadence-aware gate. Keyed on the last APP frame, never on
		// the last repaint — otherwise repaints pace off their own timestamps
		// and free-run. With a trusted vblank-count cadence (app presents
		// every N vblanks) each app frame gets a budget of N-1 repaints,
		// presented clear of the app's own queue slot; otherwise it is the
		// legacy fixed 2-period gate. See u_repaint_gate.h for the design.
#ifdef VK_MIDFRAME_FILL
		// #1905: legacy verdict OR the present-paced rule. mf_fill marks a
		// fill ONLY the new rule admitted (it re-checks that rule under the
		// lock). While the app is MID-FRAME a legacy-admitted fill must ALSO
		// pass the spacing + duty rule: round 2 exempted it, and on model
		// viewer legacy fills (quiet >= 1.2 P, no spacing of their own) then
		// fired back-to-back mid-frame, each holding c->mutex across its GPU
		// wait — fill_ema 37-43 ms, duty 43-48%, app 12.2 -> 7.5 fps vs the
		// 13.5 -> 9.9 baseline. Between frames the legacy verdict stands.
		bool mf_fill = false;
		if (c->repaint.force != 1 && !move_fill) {
			const uint64_t now_g = os_monotonic_get_ns();
			bool open = u_repaint_gate_open(&c->repaint.gate, now_g, period_ns, &c->repaint.partition);
			if (mf_on && (!open || vk_midframe_app_mid(c))) {
				bool duty_refused = false;
				const bool mf_ok = vk_midframe_gate_open(c, now_g, period_ns, &duty_refused);
				if (duty_refused) {
					vk_midframe_note_duty_skip(c, now_g, period_ns);
				}
				mf_fill = mf_ok && !open;
				open = mf_ok;
			}
			if (!open) {
				u_repaint_trace_bail_gate(&c->repaint.trace);
				continue;
			}
		}
#else
		if (c->repaint.force != 1 && !move_fill &&
		    !u_repaint_gate_open(&c->repaint.gate, os_monotonic_get_ns(), period_ns, &c->repaint.partition)) {
			u_repaint_trace_bail_gate(&c->repaint.trace);
			continue;
		}
#endif

		/*
		 * #902 PHASE HOLD. The gate above says "allowed"; this says "not yet".
		 *
		 * Hold until the midpoint of the app's interval so the two streams
		 * interleave evenly instead of clustering. Measured cause of this
		 * device's cadence problem: with the panel pinned and the app
		 * metronomic (CoV 3%), the repaint landed at phase 0.70 (SD 0.02), so
		 * the on-screen stream alternated 41.4 / 17.7 ms forever. The whole
		 * ~40% interval CoV was MISPLACEMENT, not variance.
		 *
		 * MUST sit here, above the pacing, not below it. The first version put
		 * it after the pacing block and under the lock, which made things
		 * strictly worse — phase 0.71 -> 0.83, CoV 41% -> 65% — because every
		 * rejected attempt paid another full pacing block before re-testing,
		 * so the retry itself dragged the fire later. Hold BEFORE the thing
		 * that blocks, or the hold becomes a delay.
		 *
		 * Escape hatch: once the app is a full interval overdue it is
		 * hitching, not pacing, and the original #868 case applies — fill
		 * immediately rather than waiting for a midpoint that will not come.
		 */
		if (dxr_repaint_phase_enabled() && c->repaint.force != 1 && !move_fill &&
		    c->repaint.app_interval_ns != 0 && c->repaint.last_app_frame_ns != 0) {
			const uint64_t now_ph = os_monotonic_get_ns();
			const uint64_t since = now_ph - c->repaint.last_app_frame_ns;
			const uint64_t target = c->repaint.app_interval_ns / 2;
			if (since < target && since < c->repaint.app_interval_ns) {
				continue;
			}
			if (!c->repaint.phase_logged) {
				c->repaint.phase_logged = true;
				U_LOG_W("#902: repaint phase target engaged — app interval %.2f ms, "
				        "aiming the fill at %.2f ms (debug.dxr.repaint_phase=0 restores)",
				        c->repaint.app_interval_ns / 1e6, target / 1e6);
			}
		}

#ifdef XRT_OS_WINDOWS
		/*
		 * #918 VK-1 — THE ARM THE SPLIT EXISTS FOR.
		 *
		 * The replay re-weaves the egress slot the last app frame published,
		 * entirely on the scanout adapter, with ZERO bridge traffic: no atlas
		 * crosses, no Vulkan work is recorded, no Vulkan queue is touched. That
		 * is the whole #918 claim — the atlas crosses once per APP frame and
		 * never per repaint tick.
		 *
		 * Takes the lock only for the replay (the pacing above already ran
		 * unlocked) and, unlike the Vulkan arm below, needs neither the target
		 * generation dance nor the Local2D pool reset — it touches no VkSwapchain
		 * and allocates no descriptor sets.
		 */
		if (c->split != NULL) {
			// Bail BEFORE pacing+acquire when there is nothing published to
			// replay (warmup, or an app frame that refused its slot).
			if (!comp_hub_d3d11_has_weave_slot(c->split)) {
				continue;
			}
			/*
			 * #2342 P2c: the HUB paces the replay, on its own target — the
			 * native D3D11 leg's pacer (scanout wait + #884 late sleep), held
			 * under the lock so a retire cannot free what the unlocked wait
			 * reads. Skipped under an ENGAGED #1257 partition (the schedule IS
			 * the pacing), as natively. Before P2c the split replay had none.
			 */
			if (c->repaint.partition.next_release_ns == 0) {
				void *hold = NULL;
				os_mutex_lock(&c->mutex);
				if (c->split != NULL) {
					hold = comp_hub_d3d11_repaint_pace_hold(c->split);
				}
				os_mutex_unlock(&c->mutex);
				comp_hub_d3d11_repaint_pace_wait(hold);
			}
			const uint64_t fire_t0 = os_monotonic_get_ns();
			os_mutex_lock(&c->mutex);
			if (!os_thread_helper_is_running(&c->repaint_thread) || !c->repaint.armed ||
			    c->repaint.app_frame_in_progress || vk_app_submit_window_open(c) || c->split == NULL) {
				u_repaint_trace_bail_race(&c->repaint.trace);
				os_mutex_unlock(&c->mutex);
				continue;
			}
			/*
			 * #2345 review: the pace above can block about a period plus the
			 * #884 late sleep, so an app frame may have landed meanwhile —
			 * re-run the cadence gate under the lock, as the native VK arm,
			 * the D3D12 reroute and the D3D11 hub arms do, or the fill fires
			 * right behind the app's own present.
			 */
			{
				const bool move_fill_locked = move_fill && vk_wl_move_fill_due(c, period_ns);
				const uint64_t now_r = os_monotonic_get_ns();
#ifdef VK_MIDFRAME_FILL
				const bool mf_locked = mf_on && vk_midframe_active(c);
				bool relock_gate_ok;
				if (mf_locked && mf_fill) {
					relock_gate_ok = vk_midframe_gate_open(c, now_r, period_ns, NULL);
				} else {
					relock_gate_ok = !(c->repaint.force != 1 && !move_fill_locked &&
					                   !u_repaint_gate_open(&c->repaint.gate, now_r, period_ns,
					                                        &c->repaint.partition));
					if (relock_gate_ok && mf_locked && !move_fill_locked &&
					    vk_midframe_app_mid(c)) {
						relock_gate_ok = vk_midframe_gate_open(c, now_r, period_ns, NULL);
					}
				}
#else
				const bool relock_gate_ok =
				    !(c->repaint.force != 1 && !move_fill_locked &&
				      !u_repaint_gate_open(&c->repaint.gate, now_r, period_ns, &c->repaint.partition));
#endif
				if (!relock_gate_ok) {
					u_repaint_trace_bail_race(&c->repaint.trace);
					os_mutex_unlock(&c->mutex);
					continue;
				}
			}
			// #1339 / #2342 P2c: the hub's one admission + replay — no fill
			// into the arm's flip queue while it holds a pending present (see
			// comp_d3d11_target_repaint_admit).
			const struct xrt_rect rp_canvas = vk_dp_canvas_rect(c);
			// #1339: spacing is stamped from the START of the fire (fire_t0/t1
			// keep measuring DURATION for the trace).
			const uint64_t rp_start_ns = os_monotonic_get_ns();
			const enum comp_hub_d3d11_repaint_result rr =
			    comp_hub_d3d11_repaint(c->split, c->repaint.partition.next_release_ns != 0, &rp_canvas);
			if (rr == COMP_HUB_D3D11_REPAINT_NOT_ADMITTED || rr == COMP_HUB_D3D11_REPAINT_NO_FRAME) {
				u_repaint_trace_bail_gate(&c->repaint.trace);
				os_mutex_unlock(&c->mutex);
				continue;
			}
			c->repaint.count++;
			const uint64_t fire_t1 = os_monotonic_get_ns();
			u_repaint_gate_note_repaint(&c->repaint.gate, rp_start_ns);
			u_repaint_trace_fire(&c->repaint.trace, fire_t0, fire_t1);
			os_mutex_unlock(&c->mutex);

			static bool split_repaint_logged = false;
			if (!split_repaint_logged) {
				split_repaint_logged = true;
				U_LOG_W(
				    "#868/#918: repainting the published egress slot on the scanout "
				    "adapter at %.1f Hz — no bridge traffic per tick",
				    hz);
			}
			continue;
		}
#endif

		struct comp_vk_native_target *tgt = c->target;
		if (tgt == NULL) {
			continue;
		}

		// #868: the pacing below runs UNLOCKED (it blocks for up to a
		// panel period and must not stall the app's frame path), so a
		// recreate can land across it. Sample the image-set generation on
		// either side and drop the replay if it moved — every handle the
		// replay would use belongs to the generation sampled here.
		const uint32_t gen_before = comp_vk_native_target_get_generation(tgt);

		/*
		 * RECREATE QUIESCENCE. Do not weave across a target-generation
		 * flip: hold the repaint off until the generation has been stable
		 * for 100 ms.
		 *
		 * The gen_before/gen_after pair above and below only catches a
		 * recreate that lands INSIDE this iteration. It does not stop a
		 * repaint from weaving immediately AFTER one, and that is where
		 * the vendor weaver loses a fence: measured under
		 * DXR_WEAVE_REPAINT_FORCE=1, the session wedged in 3.4 s with the
		 * repaint thread parked in CNSDK -> Adreno vkWaitForFences while
		 * the GPU sat at busy=0, after three swapchain recreations in
		 * three seconds (launch extent churn 1600 -> 1540 -> 1600). It is
		 * the same signature as the earlier rotation freeze — a fence
		 * that never signals because it belongs to a generation that is
		 * gone.
		 *
		 * Only the REPAINT path is held. App frames never consult this;
		 * their weave runs through the hand-off above and is untouched,
		 * so a recreate costs at most a few skipped fills, never a frame.
		 */
		{
			const uint64_t gen_now_ns = os_monotonic_get_ns();
			if (gen_before != c->repaint.last_gen) {
				c->repaint.last_gen = gen_before;
				c->repaint.last_gen_change_ns = gen_now_ns;
			}
			if (c->repaint.last_gen_change_ns != 0 &&
			    gen_now_ns - c->repaint.last_gen_change_ns < 100ULL * 1000 * 1000) {
				if (!c->repaint.gen_quiesce_logged) {
					c->repaint.gen_quiesce_logged = true;
					U_LOG_W("#868: holding repaints for 100 ms after a target "
					        "recreate (generation %u) — weaving across a "
					        "generation flip loses a fence inside the vendor "
					        "weaver and wedges the session",
					        gen_before);
				}
				continue;
			}
		}

		// #1257 partition: the late-weave pacer is for OCCASIONAL repaints —
		// it can block for periods, which throttles a grid fill to a
		// fraction of its slots (measured on d3d12: fill at ~8/s). Under
		// an ENGAGED partition the schedule IS the pacing; skip it.
		if (c->repaint.partition.next_release_ns == 0) {
			const uint64_t pace_t0 = os_monotonic_get_ns();
			comp_vk_native_target_repaint_pace(tgt);
			const uint64_t pace_t1 = os_monotonic_get_ns();
			u_repaint_trace_pace(&c->repaint.trace, pace_t0, pace_t1);
		}

		// #2095: a fill replays the atlas and the backdrop that the last
		// chained app frame's GPU work may still be sampling or writing on
		// the OTHER queue; the fill's own host waits only ever cover its own.
		// Waited HERE, with c->mutex released — the #1264 S1 rule: a fill
		// never holds the compositor lock across a GPU wait. Bounded, and
		// normally retired long ago.
		(void)vk_weave_sync_wait_latest(c, "fill");

		os_mutex_lock(&c->mutex);

		// Re-check under the lock. app_frame_in_progress is load-bearing and
		// is NOT bypassed by the force probe: replaying into a half-written
		// layer_accum does not exercise the feature, it corrupts the frame.
#ifdef VK_MIDFRAME_FILL
		/*
		 * #1905: under the mid-frame schedule a fill does not need
		 * app_frame_in_progress clear — on Android layer_accum and the
		 * c->repaint.* replay state are only written under THIS lock (the app
		 * accumulates into layer_stage) — but every fill MUST yield to a
		 * posted app frame. layer_commit posts and then releases c->mutex,
		 * so this is exactly the race where a fill that was waiting for the
		 * lock wins it ahead of the weave thread's own serve: bail, and the
		 * loop top serves the app frame next. (app_frame_in_progress is what used to
		 * catch this, by being true for the whole hand-off.)
		 */
		const bool mf_locked = mf_on && vk_midframe_active(c);
		if (!os_thread_helper_is_running(&c->repaint_thread) || !c->repaint.armed ||
		    (c->repaint.app_frame_in_progress && !mf_locked) || vk_app_submit_window_open(c) ||
		    c->display_processor == NULL || c->target == NULL) {
			u_repaint_trace_bail_race(&c->repaint.trace);
			os_mutex_unlock(&c->mutex);
			continue;
		}
		if (mf_locked && vk_midframe_app_weave_pending(c)) {
			c->repaint.mf.skip_pending++;
			u_repaint_trace_bail_race(&c->repaint.trace);
			os_mutex_unlock(&c->mutex);
			continue;
		}
#else
		if (!os_thread_helper_is_running(&c->repaint_thread) || !c->repaint.armed ||
		    c->repaint.app_frame_in_progress || vk_app_submit_window_open(c) || c->display_processor == NULL ||
		    c->target == NULL) {
			u_repaint_trace_bail_race(&c->repaint.trace);
			os_mutex_unlock(&c->mutex);
			continue;
		}
#endif
		if (comp_vk_native_target_get_generation(c->target) != gen_before) {
			// Resized/recreated across the pace. begin_frame's disarm
			// normally catches this first; the acquire-side out-of-date
			// recreate does not go through begin_frame, so this is the
			// path that catches that one.
			os_mutex_unlock(&c->mutex);
			continue;
		}
		// Re-run the gate under the lock: an app frame that landed while we
		// paced resets its quiet key, so this is the race check. (Was a bare
		// `quiet < period` floor; the #1257 adaptive window opens at half a
		// period, which that floor would kill.) A move fill re-checks its own
		// condition: an app frame that just wove has taken this refresh.
		const bool move_fill_locked = move_fill && vk_wl_move_fill_due(c, period_ns);
		if (move_fill && !move_fill_locked) {
			u_repaint_trace_bail_race(&c->repaint.trace);
			os_mutex_unlock(&c->mutex);
			continue;
		}
#ifdef VK_MIDFRAME_FILL
		// #1905: a fill only the present-paced rule admitted re-runs THAT rule
		// — an app weave served while we waited for the lock moved
		// serve_end_ns. A legacy-admitted fill re-runs the legacy gate as
		// before, AND the present-paced rule if the app is mid-frame now (it
		// may have entered xrBeginFrame while this thread waited).
		const uint64_t now_r = os_monotonic_get_ns();
		bool relock_gate_ok;
		if (mf_locked && mf_fill) {
			relock_gate_ok = vk_midframe_gate_open(c, now_r, period_ns, NULL);
		} else {
			relock_gate_ok =
			    !(c->repaint.force != 1 && !move_fill_locked &&
			      !u_repaint_gate_open(&c->repaint.gate, now_r, period_ns, &c->repaint.partition));
			if (relock_gate_ok && mf_locked && !move_fill_locked && vk_midframe_app_mid(c)) {
				relock_gate_ok = vk_midframe_gate_open(c, now_r, period_ns, NULL);
			}
		}
		if (!relock_gate_ok) {
#else
		if (c->repaint.force != 1 && !move_fill_locked &&
		    !u_repaint_gate_open(&c->repaint.gate, os_monotonic_get_ns(), period_ns, &c->repaint.partition)) {
#endif
			u_repaint_trace_bail_race(&c->repaint.trace);
			os_mutex_unlock(&c->mutex);
			continue;
		}

		uint32_t tgt_width = 0, tgt_height = 0;
		comp_vk_native_target_get_dimensions(c->target, &tgt_width, &tgt_height);

		/*
		 * A repaint is a FRAME as far as per-frame GPU resources are
		 * concerned, so it must re-arm them exactly like the top of
		 * layer_commit does.
		 *
		 * The Local2D descriptor pool is reset at most once per frame
		 * (vk_local2d_begin_frame_once) and this guard is what makes that
		 * "once" work. A repaint that leaves the guard set keeps ALLOCATING
		 * sets from a pool nobody resets — it exhausts after a few dozen
		 * replays and the allocation fails hard. That was the zones crash:
		 * cube_handle_vk_win survived only because with no zones/Local2D the
		 * composite early-returns and allocates nothing.
		 *
		 * Resetting here is safe: the frame path waits its fence before
		 * presenting, so no app command buffer is still referencing these sets
		 * by the time a repaint holds the lock.
		 */
		c->local2d_pool_reset_this_frame = false;

		/*
		 * #868 probe: DXR_WEAVE_REPAINT_DRAIN=1 drains the WHOLE DEVICE before
		 * and after the replay, which orders the app's queue against the
		 * repaint queue.
		 *
		 * Diagnostic only — vkDeviceWaitIdle every repaint is far too heavy to
		 * ship. It exists to answer one question: is the zones device-loss a
		 * cross-queue race on the images the two queues now share
		 * (local2d_scratch, weave_scratch, the mask rasters)? Those were
		 * implicitly ordered while everything ran on one queue; with a
		 * dedicated weaving queue nothing orders them, and vkQueueWaitIdle
		 * drains only the queue it is handed. If draining makes the loss go
		 * away, the fix is real cross-queue synchronisation on those images.
		 */
		static int drain = -1;
		if (drain < 0) {
			const char *de = getenv("DXR_WEAVE_REPAINT_DRAIN");
			drain = (de != NULL && de[0] == '1') ? 1 : 0;
		}
		if (drain == 1) {
			c->vk.vkDeviceWaitIdle(c->vk.device);
		}

		uint64_t fp[8] = {0};
		bool skip_frame = false;
		const uint64_t fire_t0 = os_monotonic_get_ns();
		// #1339: spacing is stamped from the START of the fire. Nothing runs
		// between this and fire_t0, so one read serves both: fire_t0 pairs with
		// fire_t1 for DURATION (trace + #1264 shed), rp_start_ns feeds spacing.
		const uint64_t rp_start_ns = fire_t0;
#ifdef VK_MIDFRAME_FILL
		// #1905 trace: the app is MID-FRAME (between xrBeginFrame and the end
		// of xrEndFrame) as this fill starts.
		const bool mf_in_frame_at_fire = c->repaint.app_frame_in_progress || c->repaint.app_submit_window;
		// Lock-held GPU wait only when midframe_fill_park=0 (A/B; the
		// default parks) — see dxr_midframe_fill_park. Read at the park
		// site, under this lock.
		c->repaint.mf.hold_lock = mf_locked && !dxr_midframe_fill_park();
		c->repaint.mf.fill_parked_ns = 0;
#endif
		// zero_copy is hard false: c->repaint.armed is only set off that path.
		vk_dp_weave_and_present(c, /*is_repaint=*/true, /*zero_copy=*/false, 0, 0, 0, 0, 0,
		                        tgt_width, tgt_height, /*ftime=*/false, fp, &skip_frame);

		if (drain == 1) {
			c->vk.vkDeviceWaitIdle(c->vk.device);
		}

		c->repaint.count++;
		const uint64_t fire_t1 = os_monotonic_get_ns();
		u_repaint_gate_note_repaint(&c->repaint.gate, rp_start_ns);
		u_repaint_trace_fire(&c->repaint.trace, fire_t0, fire_t1);
#ifdef VK_MIDFRAME_FILL
		c->repaint.mf.hold_lock = false;
		{
			// #1905: the duty governor's input — EVERY fill's WALL time
			// (late-weave sleep in the acquire, submit, GPU wait — parked or
			// lock-held — and present), seeded from the first fill so it is
			// never frozen. The park stays IN: it carries the fill's GPU cost,
			// and excluding it (round 4) let ~30% more fills through on model
			// viewer at a 25% app-fps cost. A sample over 200 ms (a recreate,
			// a stall) is clamped rather than dropped, so a genuinely slow
			// fill still throttles the next ones.
			uint64_t d = fire_t1 - fire_t0;
			if (d > 200000000ULL) {
				d = 200000000ULL;
			}
			c->repaint.mf.fill_ema_ns =
			    c->repaint.mf.fill_ema_ns == 0 ? d : (c->repaint.mf.fill_ema_ns * 7 + d) / 8;
			// Trace only: how much of that wall time was the unlocked park.
			const uint64_t parked = c->repaint.mf.fill_parked_ns;
			c->repaint.mf.parked_ema_ns = (c->repaint.mf.parked_ema_ns * 7 + parked) / 8;
			if (c->repaint.mf.win_start_ns == 0) {
				c->repaint.mf.win_start_ns = fire_t0;
			}
			c->repaint.mf.win_busy_ns += fire_t1 - fire_t0;
			if (mf_fill) {
				c->repaint.mf.midframe_fires++;
			} else {
				c->repaint.mf.legacy_fires++;
			}
			if (mf_locked && mf_in_frame_at_fire) {
				c->repaint.mf.in_frame++;
			}
		}
#endif
		os_mutex_unlock(&c->mutex);

		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("#868: repainting last atlas at %.1f Hz while the app is between frames "
			        "(set DXR_WEAVE_REPAINT=0 to disable)",
			        hz);
		}
#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
		if (move_fill_locked && !c->wl_ms.logged_fill) {
			c->wl_ms.logged_fill = true;
			U_LOG_W("wl_move_sync: re-weaving every refresh while the window moves (#1748)");
		}
#endif
	}

	// #1196: a request posted after the loop saw `running == false` would
	// otherwise wait forever on a thread that has left. Fail it and wake it.
	// #1394: on the hand-off's own lock, like every other access to it.
	os_mutex_lock(&c->weave_hand.mutex);
	if (c->weave_hand.pending) {
		c->weave_hand.result = XRT_ERROR_VULKAN;
		c->weave_hand.skip_frame = true;
		c->weave_hand.pending = false;
		os_cond_broadcast(&c->weave_hand.cond);
	}
	os_mutex_unlock(&c->weave_hand.mutex);
	return NULL;
}

/*!
 * The frame path proper. Runs with c->mutex HELD — see the locking wrapper
 * vk_compositor_layer_commit below. Keeps its several early returns, which is
 * exactly why the lock lives in the wrapper rather than being taken here.
 *
 * @param[out] out_lock_released Set true on the ONE path that returns without
 * c->mutex: #1394's abandoned weave hand-off, where the lock is held by a weave
 * thread that is never coming back. The wrapper must then not unlock it. Every
 * other return leaves it false and the lock held.
 */
/*!
 * #1917: submit on the main queue and wait for THIS submit only, via a fence
 * created once per compositor. Replaces vkQueueWaitIdle on the shared-texture
 * commit path: on an in-order queue our fence also covers everything queued
 * before it (the app's render of this frame, which the atlas/weave read), so
 * the guarantee is unchanged — what it no longer waits for is work another
 * thread queued AFTER ours.
 */
static VkResult
vk_shared_submit_and_wait(struct comp_vk_native_compositor *c, const VkSubmitInfo *si)
{
	struct vk_bundle *vk = &c->vk;
	if (c->shared_submit_fence == VK_NULL_HANDLE) {
		VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		VkResult fres = vk->vkCreateFence(vk->device, &fci, NULL, &c->shared_submit_fence);
		if (fres != VK_SUCCESS) {
			c->shared_submit_fence = VK_NULL_HANDLE;
			// Old behaviour rather than none.
			VkResult res = vk->vkQueueSubmit(vk->main_queue->queue, 1, si, VK_NULL_HANDLE);
			if (res == VK_SUCCESS) {
				vk->vkQueueWaitIdle(vk->main_queue->queue);
			}
			return res;
		}
	}
	VkResult res = vk->vkQueueSubmit(vk->main_queue->queue, 1, si, c->shared_submit_fence);
	if (res != VK_SUCCESS) {
		return res;
	}
	vk->vkWaitForFences(vk->device, 1, &c->shared_submit_fence, VK_TRUE, UINT64_MAX);
	vk->vkResetFences(vk->device, 1, &c->shared_submit_fence);
	return VK_SUCCESS;
}

/*!
 * Backing pixels per OS point for the runtime-drawn cursor (#2102): on native
 * Wayland the scale of the monitor the window is on, as the window-geometry
 * extension reports it - the scale the desktop draws its own cursor at there,
 * the way D3D passes its window's DPI. Else the platform's.
 */
static float
vk_cursor_backing_scale(struct comp_vk_native_compositor *c)
{
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	struct comp_vk_native_wl_window_rect wr;
	if (c->use_wayland && c->wl_geom != NULL && comp_vk_native_wl_geom_last_rect(c->wl_geom, &wr) &&
	    wr.monitor_scale > 0.0f) {
		return wr.monitor_scale;
	}
#else
	(void)c;
#endif
	return comp_cursor_look_backing_scale();
}

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): turn the state tracker's
 * per-view placement into this frame's renderer cursor - which image, its
 * size in canvas units, and each view's corners in its tile.
 *
 * @param target_w The target (window) width in backing pixels - with @p canvas_px_h, what
 *        a zone rect is scaled against (#1949).
 * @param canvas_px_h The canvas (window) height in backing pixels: the size
 *        the Kooima views were built for, so one unit = canvas height.
 * @return false if nothing can be drawn this frame (the frame is untouched).
 */
static bool
vk_cursor_resolve(struct comp_vk_native_compositor *c,
                  const struct u_cursor_draw_request *req_in,
                  uint32_t target_w,
                  uint32_t canvas_px_h,
                  struct comp_vk_native_cursor_draw *out)
{
	// A zones frame draws only a zone request (the state tracker sends
	// nothing else there) and vice versa; belt and braces.
	// #1952: every way out that draws nothing reports why (the state
	// tracker then reports willDraw = false at the next locate).
	if (c->zones_frame != req_in->zone_valid) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_ZONE_MISMATCH);
		if (!c->cursor_draw.warned_zones) {
			c->cursor_draw.warned_zones = true;
			U_LOG_W(
			    "cursor_draw: zones frame / zone request mismatch - cursor not drawn (one-time warning)");
		}
		return false;
	}
	// #1949: a zone request's views are zone-normalised - re-express them in
	// the tile the way the zone's own layer is placed (zone rect scaled by
	// tile / target, the renderer's zone pass), and clip to the zone.
	struct u_cursor_draw_request zreq = *req_in;
	const struct u_cursor_draw_request *req = &zreq;
	float clip[4];
	if (!u_cursor_draw_into_zone(&zreq, target_w, canvas_px_h, clip)) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_ZONE_UNPLACEABLE);
		return false;
	}
	// The panel px that 0..1 of the (now tile-normalised) views span: the
	// window for a zone request, else the canvas (ADR-046 B.7 ghost offset).
	// Both are the target here (the zone rect is scaled against it).
	const float tile_px_w = (float)target_w;
	const float tile_px_h = (float)canvas_px_h;
	canvas_px_h = u_cursor_draw_canvas_px_h(req, canvas_px_h);
	if (c->eff_layout.route_count > 0) {
		// Multi-screen M3: a tile is a per-segment mosaic, not one view.
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_MULTI_SCREEN);
		if (!c->cursor_draw.warned_routed) {
			c->cursor_draw.warned_routed = true;
			U_LOG_W("cursor_draw: multi-screen routed frame - cursor not drawn (one-time warning)");
		}
		return false;
	}
	// Panel pixel pitch (metres per backing pixel) and the OS point.
	if (!c->sys_info_set || c->sys_info.display_pixel_height == 0 || !(c->sys_info.display_height_m > 0.0f) ||
	    canvas_px_h == 0) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_NO_DISPLAY_INFO);
		return false;
	}
	const float m_per_px = c->sys_info.display_height_m / (float)c->sys_info.display_pixel_height;
	const float backing_scale = vk_cursor_backing_scale(c);
	const float m_per_pt = m_per_px * backing_scale;
	const float canvas_h_m = (float)canvas_px_h * m_per_px;

	float aspect, hot_u, hot_v, size_m;
	memset(out, 0, sizeof(*out));
	if (req->image != NULL) {
		uint32_t w = 0, h = 0;
		comp_vk_native_swapchain_get_dimensions(req->image, &w, &h);
		if (w == 0 || h == 0) {
			u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_SPRITE_UNUSABLE);
			return false;
		}
		aspect = (float)w / (float)h;
		hot_u = req->hot_u;
		hot_v = req->hot_v;
		size_m = req->size_m > 0.0f ? req->size_m : U_CURSOR_DRAW_DEFAULT_POINTS * m_per_pt;
		out->xsc = req->image;
		out->image_index = req->image_index;
		out->premultiplied = false; // spec: the app's sprite is STRAIGHT alpha
	} else {
		struct comp_cursor_look *look = &c->cursor_draw.look;
		if (!comp_cursor_look_update(look, backing_scale)) {
			u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_DEFAULT_LOOK);
			return false;
		}
		if (!c->cursor_draw.default_uploaded || c->cursor_draw.default_gen != look->generation) {
			if (!comp_vk_native_renderer_set_cursor_default_image(c->renderer, look->rgba, look->w,
			                                                      look->h)) {
				u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_DEFAULT_LOOK);
				return false;
			}
			c->cursor_draw.default_gen = look->generation;
			c->cursor_draw.default_uploaded = true;
		}
		aspect = look->aspect;
		hot_u = look->hot_u;
		hot_v = look->hot_v;
		size_m = req->size_m > 0.0f ? req->size_m : look->height_pt * m_per_pt;
		out->premultiplied = true; // the look's pixels are premultiplied
	}
	const float height = size_m / canvas_h_m; // sprite height, in units

	// ADR-046 B.7: soften with lift against crosstalk - blur and opacity
	// both exactly off on the glass (ghost 0, d 0). The blur cap follows the
	// DRAWN sprite: its height in panel px.
	const struct u_cursor_soften soften =
	    u_cursor_draw_soften_sized(req->disparity, u_cursor_draw_ghost_px(req, tile_px_w, tile_px_h),
	                               height * tile_px_h, comp_cursor_soften_params());
	out->blur_px = soften.blur_px;
	out->alpha = soften.alpha;
	out->tile_px_w = tile_px_w;
	out->tile_px_h = tile_px_h;

	memcpy(out->clip, clip, sizeof(out->clip));
	out->view_count = req->view_count < XRT_MAX_VIEWS ? req->view_count : XRT_MAX_VIEWS;
	for (uint32_t i = 0; i < out->view_count; i++) {
		u_cursor_draw_corners(&req->view[i], height, aspect, hot_u, hot_v, out->corners[i]);
	}
	// The renderer reports the rest (drew, or no pass / no sprite view /
	// no tile) through the caller's request, which outlives the draw.
	out->req = req_in;
	out->report_only = req_in->report_only;
	out->active = true;
	return true;
}

void
comp_vk_native_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	c->cursor_draw.req = *req;
}


/*
 *
 * XR_DXR_cursor_depth v7 - measured disparity (ADR-046 Amendment 3).
 *
 * At a requested commit, before any of the compositor's own work, one small
 * command buffer copies the footprint patch of the two outermost views out of
 * the app's projection swapchain (in COLOR_ATTACHMENT_OPTIMAL, the layout the
 * renderer also expects) into a host-visible buffer, with its own fence. A
 * later commit that finds the fence signalled (vkGetFenceStatus, never a
 * wait) runs the shared CPU matcher over the copy and publishes the answer.
 *
 */

static enum u_cursor_measure_format
vk_cursor_measure_format(VkFormat f)
{
	switch (f) {
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB: return U_CURSOR_MEASURE_FORMAT_RGBA8;
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB: return U_CURSOR_MEASURE_FORMAT_BGRA8;
	case VK_FORMAT_R16G16B16A16_SFLOAT: return U_CURSOR_MEASURE_FORMAT_RGBA16F;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return U_CURSOR_MEASURE_FORMAT_RGB10A2;
	default: return U_CURSOR_MEASURE_FORMAT_UNKNOWN;
	}
}

static void
vk_cursor_measure_free_buffer(struct vk_bundle *vk, struct comp_vk_native_compositor *c, uint32_t s)
{
	if (c->cursor_measure.slot[s].mapped != NULL) {
		vk->vkUnmapMemory(vk->device, c->cursor_measure.slot[s].mem);
		c->cursor_measure.slot[s].mapped = NULL;
	}
	if (c->cursor_measure.slot[s].buf != VK_NULL_HANDLE) {
		vk->vkDestroyBuffer(vk->device, c->cursor_measure.slot[s].buf, NULL);
		c->cursor_measure.slot[s].buf = VK_NULL_HANDLE;
	}
	if (c->cursor_measure.slot[s].mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, c->cursor_measure.slot[s].mem, NULL);
		c->cursor_measure.slot[s].mem = VK_NULL_HANDLE;
	}
	c->cursor_measure.slot[s].size = 0;
}

static void
vk_cursor_measure_destroy(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_measure.slot); s++) {
		if (c->cursor_measure.slot[s].in_flight && c->cursor_measure.slot[s].fence != VK_NULL_HANDLE) {
			// Teardown only: the copy is tiny and already queued.
			vk->vkWaitForFences(vk->device, 1, &c->cursor_measure.slot[s].fence, VK_TRUE, UINT64_MAX);
		}
		if (c->cursor_measure.slot[s].fence != VK_NULL_HANDLE) {
			vk->vkDestroyFence(vk->device, c->cursor_measure.slot[s].fence, NULL);
			c->cursor_measure.slot[s].fence = VK_NULL_HANDLE;
		}
		vk_cursor_measure_free_buffer(vk, c, s);
	}
	if (c->cursor_measure.queries != VK_NULL_HANDLE) {
		vk->vkDestroyQueryPool(vk->device, c->cursor_measure.queries, NULL);
		c->cursor_measure.queries = VK_NULL_HANDLE;
	}
	if (c->cursor_measure.pool != VK_NULL_HANDLE) {
		// Frees the command buffers too.
		vk->vkDestroyCommandPool(vk->device, c->cursor_measure.pool, NULL);
		c->cursor_measure.pool = VK_NULL_HANDLE;
	}
}

//! First real request: the command pool, one command buffer + fence per slot, a timestamp pool.
static bool
vk_cursor_measure_init(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	if (c->cursor_measure.pool != VK_NULL_HANDLE) {
		return true;
	}
	VkCommandPoolCreateInfo pci = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
	    .queueFamilyIndex = c->queue_family_index,
	};
	if (vk->vkCreateCommandPool(vk->device, &pci, NULL, &c->cursor_measure.pool) != VK_SUCCESS) {
		c->cursor_measure.pool = VK_NULL_HANDLE;
		return false;
	}
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_measure.slot); s++) {
		VkCommandBufferAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .commandPool = c->cursor_measure.pool,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = 1,
		};
		VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (vk->vkAllocateCommandBuffers(vk->device, &ai, &c->cursor_measure.slot[s].cmd) != VK_SUCCESS ||
		    vk->vkCreateFence(vk->device, &fci, NULL, &c->cursor_measure.slot[s].fence) != VK_SUCCESS) {
			vk_cursor_measure_destroy(c);
			return false;
		}
	}
	// GPU cost evidence: two timestamps per slot, when the queue has them.
	VkPhysicalDeviceProperties props;
	vk->vkGetPhysicalDeviceProperties(vk->physical_device, &props);
	uint32_t qf_count = 0;
	vk->vkGetPhysicalDeviceQueueFamilyProperties(vk->physical_device, &qf_count, NULL);
	VkQueueFamilyProperties qf[16];
	qf_count = qf_count > 16 ? 16 : qf_count;
	vk->vkGetPhysicalDeviceQueueFamilyProperties(vk->physical_device, &qf_count, qf);
	if (c->queue_family_index < qf_count && qf[c->queue_family_index].timestampValidBits > 0 &&
	    props.limits.timestampPeriod > 0.0f) {
		VkQueryPoolCreateInfo qci = {
		    .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
		    .queryType = VK_QUERY_TYPE_TIMESTAMP,
		    .queryCount = 2 * ARRAY_SIZE(c->cursor_measure.slot),
		};
		if (vk->vkCreateQueryPool(vk->device, &qci, NULL, &c->cursor_measure.queries) != VK_SUCCESS) {
			c->cursor_measure.queries = VK_NULL_HANDLE;
		}
		c->cursor_measure.ts_period_ns = props.limits.timestampPeriod;
	}
	return true;
}

static bool
vk_cursor_measure_ensure_buffer(struct comp_vk_native_compositor *c, uint32_t s, VkDeviceSize need)
{
	struct vk_bundle *vk = &c->vk;
	if (c->cursor_measure.slot[s].buf != VK_NULL_HANDLE && c->cursor_measure.slot[s].size >= need) {
		return true;
	}
	vk_cursor_measure_free_buffer(vk, c, s);
	VkBufferCreateInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = need,
	    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (vk->vkCreateBuffer(vk->device, &bi, NULL, &c->cursor_measure.slot[s].buf) != VK_SUCCESS) {
		c->cursor_measure.slot[s].buf = VK_NULL_HANDLE;
		return false;
	}
	VkMemoryRequirements mreq;
	vk->vkGetBufferMemoryRequirements(vk->device, c->cursor_measure.slot[s].buf, &mreq);
	// The matcher reads this memory on the CPU inside xrEndFrame, so it has to be
	// HOST_CACHED: a plain HOST_VISIBLE|HOST_COHERENT type is typically write-combined,
	// and the first one on an NVIDIA discrete GPU. Reading a fullscreen 8K patch from it
	// cost about 90 ms a frame (same class as the capture fix, #2536).
	uint32_t mem_type = UINT32_MAX;
	const VkMemoryPropertyFlags uncached =
	    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	if (!vk_get_memory_type(vk, mreq.memoryTypeBits, uncached | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &mem_type)) {
		if (!vk_get_memory_type(vk, mreq.memoryTypeBits, uncached, &mem_type)) {
			vk_cursor_measure_free_buffer(vk, c, s);
			return false;
		}
		if (!c->cursor_measure.warned_uncached) {
			c->cursor_measure.warned_uncached = true;
			U_LOG_W("cursor_measure: no HOST_CACHED readback memory on this GPU - the CPU match reads "
			        "uncached memory and may slow the frame; DXR_CURSOR_MEASURE=0 turns measuring off "
			        "(one-time warning)");
		}
	}
	VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = mreq.size,
	    .memoryTypeIndex = mem_type,
	};
	if (vk->vkAllocateMemory(vk->device, &ai, NULL, &c->cursor_measure.slot[s].mem) != VK_SUCCESS) {
		c->cursor_measure.slot[s].mem = VK_NULL_HANDLE;
		vk_cursor_measure_free_buffer(vk, c, s);
		return false;
	}
	if (vk->vkBindBufferMemory(vk->device, c->cursor_measure.slot[s].buf, c->cursor_measure.slot[s].mem, 0) !=
	        VK_SUCCESS ||
	    vk->vkMapMemory(vk->device, c->cursor_measure.slot[s].mem, 0, VK_WHOLE_SIZE, 0,
	                    (void **)&c->cursor_measure.slot[s].mapped) != VK_SUCCESS) {
		c->cursor_measure.slot[s].mapped = NULL;
		vk_cursor_measure_free_buffer(vk, c, s);
		return false;
	}
	c->cursor_measure.slot[s].size = need;
	return true;
}

//! Harvest every finished copy, match it, publish the newest. Never blocks on the GPU.
static void
vk_cursor_measure_harvest(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_measure.slot); s++) {
		if (!c->cursor_measure.slot[s].in_flight) {
			continue;
		}
		const VkResult fs = vk->vkGetFenceStatus(vk->device, c->cursor_measure.slot[s].fence);
		if (fs == VK_NOT_READY) {
			continue; // still in flight: look again next commit
		}
		vk->vkResetFences(vk->device, 1, &c->cursor_measure.slot[s].fence);
		c->cursor_measure.slot[s].in_flight = false;
		c->cursor_measure.in_flight--;
		if (fs != VK_SUCCESS) {
			continue;
		}
		double gpu_ns = -1.0;
		if (c->cursor_measure.queries != VK_NULL_HANDLE) {
			uint64_t ts[2] = {0, 0};
			if (vk->vkGetQueryPoolResults(vk->device, c->cursor_measure.queries, 2 * s, 2, sizeof(ts), ts,
			                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
			    ts[1] >= ts[0]) {
				gpu_ns = (double)(ts[1] - ts[0]) * (double)c->cursor_measure.ts_period_ns;
			}
		}
		const uint8_t *base = c->cursor_measure.slot[s].mapped;
		const struct u_cursor_measure_patch pa = {base, c->cursor_measure.slot[s].pitch,
		                                          c->cursor_measure.slot[s].format};
		const struct u_cursor_measure_patch pb = {base + c->cursor_measure.slot[s].view_bytes,
		                                          c->cursor_measure.slot[s].pitch, c->cursor_measure.slot[s].format};
		struct u_cursor_measure_result res;
		const uint64_t t0 = os_monotonic_get_ns();
		if (!u_cursor_measure_run(&c->cursor_measure.slot[s].req, &c->cursor_measure.slot[s].plan, &pa, &pb,
		                          &c->cursor_measure.cache, &res)) {
			continue;
		}
		const uint64_t cpu_ns = os_monotonic_get_ns() - t0;

		os_mutex_lock(&c->cursor_measure_mutex);
		if (res.tag > c->cursor_measure.result.tag) {
			c->cursor_measure.result = res;
		}
		os_mutex_unlock(&c->cursor_measure_mutex);

		// Cost evidence (ADR-046 Amendment 3), throttled: never per frame.
		c->cursor_measure.stat_n++;
		c->cursor_measure.stat_reused += res.reused ? 1 : 0;
		c->cursor_measure.stat_cpu_ns += cpu_ns;
		c->cursor_measure.stat_cpu_max_ns =
		    cpu_ns > c->cursor_measure.stat_cpu_max_ns ? cpu_ns : c->cursor_measure.stat_cpu_max_ns;
		if (gpu_ns >= 0.0) {
			c->cursor_measure.stat_gpu_ns += gpu_ns;
			c->cursor_measure.stat_gpu_max_ns =
			    gpu_ns > c->cursor_measure.stat_gpu_max_ns ? gpu_ns : c->cursor_measure.stat_gpu_max_ns;
		}
		if (c->cursor_measure.stat_n >= 120) {
			const double n = (double)c->cursor_measure.stat_n;
			U_LOG_I(
			    "cursor_measure: %u measured (%u reused) - CPU match avg %.3f ms max %.3f ms, GPU copy avg "
			    "%.4f ms max %.4f ms; last: %s %.2f px (sub_w %.0f, %ux%u work px x%d, matched %u, L-R "
			    "rejected %u, ncc %.3f)",
			    c->cursor_measure.stat_n, c->cursor_measure.stat_reused,
			    (double)c->cursor_measure.stat_cpu_ns / n * 1e-6,
			    (double)c->cursor_measure.stat_cpu_max_ns * 1e-6, c->cursor_measure.stat_gpu_ns / n * 1e-6,
			    c->cursor_measure.stat_gpu_max_ns * 1e-6, res.confident ? "confident" : "no content",
			    res.disparity_px, res.sub_w, c->cursor_measure.slot[s].plan.work_w,
			    c->cursor_measure.slot[s].plan.work_h, c->cursor_measure.slot[s].plan.factor, res.matched,
			    res.lr_rejected, res.ncc);
			c->cursor_measure.stat_n = c->cursor_measure.stat_reused = 0;
			c->cursor_measure.stat_cpu_ns = c->cursor_measure.stat_cpu_max_ns = 0;
			c->cursor_measure.stat_gpu_ns = c->cursor_measure.stat_gpu_max_ns = 0.0;
		}
	}
}

//! Record + submit this frame's two patch copies, if a slot is free. Never waits for one.
static void
vk_cursor_measure_sample(struct comp_vk_native_compositor *c, const struct u_cursor_measure_request *req)
{
	struct vk_bundle *vk = &c->vk;
	if (c->cursor_measure.failed) {
		return;
	}
	struct comp_layer *layer = NULL;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			layer = &c->layer_accum.layers[i];
			break;
		}
	}
	if (layer == NULL) {
		return;
	}
	VkImage img[U_CURSOR_DEPTH_PATCH_VIEWS];
	const struct xrt_sub_image *sub[U_CURSOR_DEPTH_PATCH_VIEWS];
	VkFormat fmt_vk = VK_FORMAT_UNDEFINED;
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		const uint32_t vi = req->view_index[i];
		struct xrt_swapchain *xsc = vi < layer->data.view_count ? layer->sc_array[vi] : NULL;
		if (xsc == NULL) {
			return;
		}
		sub[i] = &layer->data.proj.v[vi].sub;
		img[i] = (VkImage)(uintptr_t)comp_vk_native_swapchain_get_image(xsc, sub[i]->image_index);
		if (img[i] == VK_NULL_HANDLE) {
			return;
		}
		const VkFormat f = (VkFormat)comp_vk_native_swapchain_get_declared_format(xsc);
		if (i > 0 && f != fmt_vk) {
			return;
		}
		fmt_vk = f;
		uint32_t sw = 0, sh = 0;
		comp_vk_native_swapchain_get_dimensions(xsc, &sw, &sh);
		if (sub[i]->rect.offset.w < 0 || sub[i]->rect.offset.h < 0 ||
		    (uint32_t)(sub[i]->rect.offset.w + sub[i]->rect.extent.w) > sw ||
		    (uint32_t)(sub[i]->rect.offset.h + sub[i]->rect.extent.h) > sh) {
			return;
		}
	}
	if (sub[0]->rect.extent.w != sub[1]->rect.extent.w || sub[0]->rect.extent.h != sub[1]->rect.extent.h) {
		return;
	}
	const enum u_cursor_measure_format fmt = vk_cursor_measure_format(fmt_vk);
	if (fmt == U_CURSOR_MEASURE_FORMAT_UNKNOWN) {
		if (!c->cursor_measure.warned_format) {
			c->cursor_measure.warned_format = true;
			U_LOG_W("cursor_measure: VkFormat %d is not read by the matcher - no content (one-time warning)",
			        (int)fmt_vk);
		}
		return;
	}
	struct u_cursor_measure_plan plan;
	if (!u_cursor_measure_make_plan(req, sub[0]->rect.extent.w, sub[0]->rect.extent.h, false, &plan)) {
		return;
	}

	const uint32_t s = c->cursor_measure.next_slot;
	if (c->cursor_measure.slot[s].in_flight) {
		return; // the GPU is three copies behind: skip a frame rather than stall
	}
	if (!vk_cursor_measure_init(c)) {
		c->cursor_measure.failed = true;
		U_LOG_W("cursor_measure: could not create the copy resources - no content (one-time warning)");
		return;
	}
	const uint32_t pitch = (uint32_t)plan.w * u_cursor_measure_format_bytes(fmt);
	const uint32_t view_bytes = pitch * (uint32_t)plan.h;
	if (!vk_cursor_measure_ensure_buffer(c, s, (VkDeviceSize)view_bytes * U_CURSOR_DEPTH_PATCH_VIEWS)) {
		return;
	}

	VkCommandBuffer cmd = c->cursor_measure.slot[s].cmd;
	vk->vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vk->vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
		return;
	}
	if (c->cursor_measure.queries != VK_NULL_HANDLE) {
		vk->vkCmdResetQueryPool(cmd, c->cursor_measure.queries, 2 * s, 2);
		vk->vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, c->cursor_measure.queries, 2 * s);
	}
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		// SBS: both views may be the same image; a second identical
		// barrier pair is harmless and keeps this simple.
		VkImageMemoryBarrier b = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .image = img[i],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, sub[i]->array_index, 1},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         0, 0, NULL, 0, NULL, 1, &b);
		VkBufferImageCopy region = {
		    .bufferOffset = (VkDeviceSize)i * view_bytes,
		    .bufferRowLength = (uint32_t)plan.w,
		    .bufferImageHeight = (uint32_t)plan.h,
		    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, sub[i]->array_index, 1},
		    .imageOffset = {sub[i]->rect.offset.w + plan.x, sub[i]->rect.offset.h + plan.y, 0},
		    .imageExtent = {(uint32_t)plan.w, (uint32_t)plan.h, 1},
		};
		vk->vkCmdCopyImageToBuffer(cmd, img[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->cursor_measure.slot[s].buf,
		                           1, &region);
		b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
		                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         0, 0, NULL, 0, NULL, 1, &b);
	}
	VkBufferMemoryBarrier hb = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .buffer = c->cursor_measure.slot[s].buf,
	    .offset = 0,
	    .size = VK_WHOLE_SIZE,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0,
	                         NULL);
	if (c->cursor_measure.queries != VK_NULL_HANDLE) {
		vk->vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c->cursor_measure.queries, 2 * s + 1);
	}
	if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
		return;
	}
	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	if (vk->vkQueueSubmit(vk->main_queue->queue, 1, &si, c->cursor_measure.slot[s].fence) != VK_SUCCESS) {
		return;
	}
	c->cursor_measure.slot[s].in_flight = true;
	c->cursor_measure.in_flight++;
	c->cursor_measure.next_slot = (s + 1) % ARRAY_SIZE(c->cursor_measure.slot);
	c->cursor_measure.slot[s].req = *req;
	c->cursor_measure.slot[s].plan = plan;
	c->cursor_measure.slot[s].format = fmt;
	c->cursor_measure.slot[s].pitch = pitch;
	c->cursor_measure.slot[s].view_bytes = view_bytes;

	if (!c->cursor_measure.announced) {
		c->cursor_measure.announced = true;
		U_LOG_W("cursor_measure: Vulkan compositor copying a %dx%d px patch per view (%u bytes) for the "
		        "measured-disparity cursor (ADR-046 Amendment 3, first request)",
		        plan.w, plan.h, view_bytes);
	}
}

void
comp_vk_native_compositor_set_cursor_measure_request(struct xrt_compositor *xc,
                                                     const struct u_cursor_measure_request *req)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	c->cursor_measure.req = *req;
}

bool
comp_vk_native_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	os_mutex_lock(&c->cursor_measure_mutex);
	*out = c->cursor_measure.result;
	os_mutex_unlock(&c->cursor_measure_mutex);
	return out->valid;
}

/*
 * ── Deferred compose wait on the D3D11 hub DIRECT route ─────────────────────
 *
 * comp_vk_native_renderer_draw host-waited its compose submit every frame
 * (#837, #1917). The app queue is in order, so that wait also covered the
 * app's own GPU work for the frame — on an 8K single-GPU station, ~5.5 ms of
 * xrEndFrame spent before the weave. On the hub's DIRECT ingress nothing in the
 * frame path needs it: the hub GPU-waits the deposit timeline value the
 * compose (and every later pass) signals (comp_hub_d3d11.cpp, "THE ordering
 * edge"), and the compose GPU-waits the hub's slot release. What the host wait
 * still gave — idle command buffer / descriptor pool / compose target /
 * framebuffers for the next frame, and app images free once
 * xrWaitSwapchainImage returns — is kept by the renderer's deferred mode
 * (comp_vk_native_renderer_set_defer_wait).
 *
 * Gated to exactly that route: a split, DIRECT, a fence-mode deposit (a
 * timeline AND the hub's consumer fence imported — the keyed-mutex ring's
 * slot reuse relies on the host wait, see vk_split_cmd_ring_take), no
 * client-presented shared texture. Everything else keeps the host wait.
 */
enum vk_hub_compose_wait
{
	VK_HUB_COMPOSE_WAIT_DEFERRED = 0,
	VK_HUB_COMPOSE_WAIT_HOST_KILLSWITCH,
	VK_HUB_COMPOSE_WAIT_HOST_NOT_DIRECT,
	VK_HUB_COMPOSE_WAIT_HOST_NO_FENCE,
};

static bool
vk_hub_compose_wait_decide(struct comp_vk_native_compositor *c)
{
#ifdef XRT_OS_WINDOWS
	if (c->split == NULL || c->renderer == NULL || c->has_shared_texture) {
		return false;
	}
	enum vk_hub_compose_wait m = VK_HUB_COMPOSE_WAIT_DEFERRED;
	struct comp_vk_deposit *dep = comp_vk_native_renderer_get_deposit(c->renderer);
	if (!debug_get_bool_option_vk_hub_defer_compose_wait()) {
		m = VK_HUB_COMPOSE_WAIT_HOST_KILLSWITCH;
	} else if (!comp_hub_d3d11_is_direct(c->split)) {
		m = VK_HUB_COMPOSE_WAIT_HOST_NOT_DIRECT;
	} else if (dep == NULL || comp_vk_deposit_get_timeline(dep) == VK_NULL_HANDLE ||
	           comp_vk_deposit_get_hub_timeline(dep) == VK_NULL_HANDLE) {
		m = VK_HUB_COMPOSE_WAIT_HOST_NO_FENCE;
	}
	if (c->hub_compose_wait_logged != 1 + (int)m) {
		c->hub_compose_wait_logged = 1 + (int)m;
		static const char *const why[] = {
		    "DEFERRED (hub DIRECT ingress, fence-mode deposit; the next frame retires it, "
		    "xrWaitSwapchainImage waits it per image)",
		    "host wait per frame (default; DXR_VK_HUB_DEFER_COMPOSE_WAIT=1 defers it)",
		    "host wait per frame (hub ingress is not DIRECT)",
		    "host wait per frame (deposit has no timeline / hub consumer fence)",
		};
		U_LOG_W("VK hub: compose fence wait = %s", why[m]);
	}
	return m == VK_HUB_COMPOSE_WAIT_DEFERRED;
#else
	(void)c;
	return false;
#endif
}

#ifdef XRT_BUILD_DRIVER_QWERTY
/*!
 * One path for the runtime's mode keys (ADR-065): V (@p toggle) and '0' / '1'
 * (@p selected). A digit does exactly what V does for the same target: the
 * #1499 fill check, the active-index write (which the state tracker turns into
 * XrEventDataRenderingModeChangedDXR), OUTPUT_MODE for a driver that
 * implements it, and the hardware 2D/3D request a driver that does NOT
 * implement OUTPUT_MODE needs to switch at all. Before, a digit only set
 * OUTPUT_MODE, so on such a driver '0' / '1' did nothing.
 */
static void
vk_apply_mode_key(struct comp_vk_native_compositor *c, bool toggle, int selected, bool qwerty_force_2d)
{
	struct xrt_device *head = c->xsysd->static_roles.head;
	const bool have_table = head != NULL && head->hmd != NULL;
	const struct u_rendering_mode_key_decision d = u_rendering_modes_decide_key(
	    have_table ? head->rendering_modes : NULL, have_table ? head->rendering_mode_count : 0,
	    have_table ? head->hmd->active_rendering_mode_index : 0, toggle, (int32_t)selected, qwerty_force_2d,
	    c->mode_fill_views);
	switch (d.action) {
	case U_RENDERING_MODE_KEY_APPLY:
		head->hmd->active_rendering_mode_index = d.target;
		xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)d.target);
		comp_vk_native_compositor_request_display_mode(&c->base.base, d.want_3d);
		break;
	case U_RENDERING_MODE_KEY_REFUSED:
		u_rendering_modes_log_key_refused(&head->rendering_modes[d.target], c->mode_fill_views);
		break;
	case U_RENDERING_MODE_KEY_HARDWARE_ONLY: comp_vk_native_compositor_request_display_mode(&c->base.base, d.want_3d); break;
	case U_RENDERING_MODE_KEY_NOTHING:
	default: break;
	}
}
#endif

static xrt_result_t
vk_compositor_layer_commit_locked(struct xrt_compositor *xc,
                                  xrt_graphics_sync_handle_t sync_handle,
                                  bool *out_lock_released)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	struct vk_bundle *vk = &c->vk;

	// #837 frame-stage timing (env-gated) — see vk_frame_timing above. fp[]
	// marks are taken at the windowed-DP path's stage boundaries.
	const bool ftime = dxr_frame_stage_timing_enabled();
	uint64_t fp[7] = {0};
	if (ftime) {
		fp[0] = os_monotonic_get_ns();
	}

	// Capture-intent poll — checks MCP request + trigger files once per
	// frame; consumed at the projection-done boundary or end of frame
	// depending on requested mode. See u_capture_intent.h.
	u_capture_intent_poll(&c->capture_intent, &c->mcp_capture);
#ifdef XRT_OS_WINDOWS
	// #2342 P2c: under the split the hub is the POST-compose capture site; a
	// projection-only intent stays with the native projection-done point.
	if (c->split != NULL && c->capture_intent.pending && c->capture_intent.mode == MCP_CAPTURE_MODE_POST_COMPOSE) {
		if (c->hub_capture.pending) {
			u_capture_intent_complete(&c->hub_capture, &c->mcp_capture, false);
		}
		c->hub_capture = c->capture_intent;
		c->capture_intent.pending = false;
	} else if (c->split == NULL && c->hub_capture.pending) {
		// Handed to a split that retired before weaving it: fail it, never strand it.
		u_capture_intent_complete(&c->hub_capture, &c->mcp_capture, false);
	}
#endif

	// Composite-tap state is per-frame: only valid when this frame's
	// Local2D composite runs and re-stashes it.
	c->tap_target_image = VK_NULL_HANDLE;

	// #439 Phase 3 — per-frame Local2D accumulator flag (read by
	// vk_effective_canvas + vk_composite_local_2d). Set once here so it reflects
	// this frame's committed layers. XR_DXR_display_zones: the zones-frame
	// flag is resolved in the same scan (one coherent per-frame decision).
	c->local_2d_last_frame = false;
	c->zones_frame = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			c->local_2d_last_frame = true;
		} else if (c->layer_accum.layers[i].data.type == XRT_LAYER_ZONE_3D) {
			c->zones_frame = true;
		}
	}

	// XR_DXR_depth_budget v2 (#1365): the rear-budget ROI is clamped to the
	// frame's 3D zones, from the same scan. Unconditional — a frame with no
	// zones publishes none, which is what "the whole canvas is the 3D zone"
	// means to the runner.
	vk_publish_rear_budget_zones(c);

	// XR_DXR_cursor_depth v7 (ADR-046 Amendment 3). ZERO COST UNLESS
	// REQUESTED: two field tests, both false for every session that never
	// chained the measured-disparity source. Submitted before any of this
	// commit's own work: after the app's render on the in-order queue, and
	// before the cursor sprite is drawn anywhere.
	if (c->cursor_measure.req.requested || c->cursor_measure.in_flight > 0) {
		vk_cursor_measure_harvest(c);
		if (u_cursor_measure_should_sample(&c->cursor_measure.req)) {
			vk_cursor_measure_sample(c, &c->cursor_measure.req);
		}
		c->cursor_measure.req.requested = false;
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #918 VK-1b-3 (#1178) - the LAST layer-kind gate, and it is now about the
	 * MACHINE rather than the feature.
	 *
	 * VK-1 was projection-only and retired on ANY 2D. VK-1b-1 moved the 2D-under
	 * backdrop across as a bridge plane; VK-1b-2 moved the Local2D OVER flatten
	 * across and put the masked composite on the output device; this rung moves
	 * the app-AUTHORED (Tier-3) zone mask, the one mask whose pixels the app drew
	 * itself and which therefore cannot be rebuilt from CPU rects over there.
	 *
	 * So no LAYER KIND retires any more. What is left is an allocation failure:
	 * an R8 cross-adapter heap the stack refuses, or an egress the driver will not
	 * hand over. `authored_mask` is exactly that token - comp_split_gate.h records
	 * that its meaning narrowed the same way on the D3D12 leg in D12-5.
	 *
	 * It RETIRES rather than degrades because the split must be VISUALLY
	 * TRANSPARENT: it changes WHERE the weave happens, never WHAT the user sees.
	 * With no transport there is no mask on the scanout adapter at all, so the
	 * choice is the app device or wrong pixels - and wrong pixels here would mean
	 * a different picture on a hybrid box than on a single-GPU one, keyed on
	 * hardware topology the user cannot see.
	 *
	 * Placed HERE, immediately after the scan that resolves the frame's flags and
	 * before a single command is recorded or a single bridge copy is staged, so
	 * the teardown never runs against half-built frame state - which is also what
	 * lets the bind live in the same call as the ensure.
	 *
	 * Window-space layers were never in this test: the Vulkan compositor
	 * composites them INTO the atlas pre-weave, on the app device, so they cross
	 * the bridge with the pixels they were merged into.	 */
	if (c->split != NULL && !vk_split_ensure_mask_plane(c, vk_frame_authored_mask(c))) {
		vk_split_retire_locked(c, "the app-authored zone mask could not be transported to the scanout adapter",
		                       COMP_SPLIT_REASON_AUTHORED_MASK);
	}
#endif

	// XR_DXR_display_zones hardware leg (P4). Zone-capable DP: the per-frame
	// wish publish at the end of this commit drives the per-region switch —
	// skip the global fallback. Legacy DP (no zone slots): tier-1 fallback —
	// "any zone active => request 3D" once on the rising edge, no forced 2D
	// on the falling edge.
	if (c->zones_frame && !c->zones_mode_requested && !vk_zone_dp_supported_weaving_arm(c)) {
		c->zones_mode_requested = true;
		comp_vk_native_compositor_request_display_mode(&c->base.base, true);
	} else if (!c->zones_frame) {
		c->zones_mode_requested = false;
	}

	// Reset this frame's resolved wish view — vk_composite_local_2d sets it
	// in zones frames; a stale view from an earlier frame must never publish.
	// (zone_wish_w/h intentionally persist: they are the previous raster's
	// dims for the auto-wish seq dirty-check.)
	c->zone_wish_view = VK_NULL_HANDLE;

	// #491 part 3 — the Local2D descriptor pool is reset on first use this
	// frame (vk_local2d_begin_frame_once); both the pre-weave backdrop flatten
	// and the post-weave overlay composite share it. Reset the per-frame guard.
	c->local2d_pool_reset_this_frame = false;

	// Phase 1 diagnostic — env-gated per-client commit interval. Mirrors
	// the same `[CLIENT_FRAME_NS]` line emitted by the D3D11 in-process and
	// service compositors so per-app frame rates are directly comparable
	// across graphics APIs in standalone runs. One client per process here
	// so a static cache is fine; the compositor pointer tags the line.
	{
		static int log_client_frame_ns = -1;
		if (log_client_frame_ns < 0) {
			const char *e = getenv("DISPLAYXR_LOG_PRESENT_NS");
			log_client_frame_ns = (e != NULL && e[0] == '1') ? 1 : 0;
		}
		if (log_client_frame_ns) {
			static int64_t last_commit_ns = 0;
			int64_t now_ns = (int64_t)os_monotonic_get_ns();
			if (last_commit_ns != 0) {
				U_LOG_W("[CLIENT_FRAME_NS] client=%p dt_ns=%lld",
				        (void *)c,
				        (long long)(now_ns - last_commit_ns));
			}
			last_commit_ns = now_ns;
		}
	}

	// Get predicted eye positions
	struct xrt_vec3 left_eye = {-0.032f, 0.0f, 0.6f};
	struct xrt_vec3 right_eye = {0.032f, 0.0f, 0.6f};

	if (c->display_processor != NULL) {
		struct xrt_eye_positions eyes;
		if (vk_dp_predicted_eyes(c, &eyes) && eyes.valid) {
			left_eye.x = eyes.eyes[0].x;
			left_eye.y = eyes.eyes[0].y;
			left_eye.z = eyes.eyes[0].z;
			right_eye.x = eyes.eyes[1].x;
			right_eye.y = eyes.eyes[1].y;
			right_eye.z = eyes.eyes[1].z;
		}
	}

	// Runtime mode keys (ADR-065): V toggles 2D <-> 3D, '0' / '1' select mode
	// 0 / 1. One path for both (u_rendering_modes_decide_key).
#ifdef XRT_BUILD_DRIVER_QWERTY
	if (c->xsysd != NULL) {
		bool force_2d = false;
		if (qwerty_check_display_mode_toggle(c->xsysd->xdevs, c->xsysd->xdev_count, &force_2d)) {
			vk_apply_mode_key(c, true, -1, force_2d);
		}

		// Legacy apps (no XR_DXR_display_info) only support the V toggle
		// between mode 0 (2D) and mode 1 (3D) — skip direct mode selection.
		if (!c->legacy_app_tile_scaling) {
			int render_mode = -1;
			if (qwerty_check_rendering_mode_change(c->xsysd->xdevs, c->xsysd->xdev_count, &render_mode)) {
				vk_apply_mode_key(c, false, render_mode, false);
			}
		}
	}
#endif

	/*
	 * THE active mode for this frame: read ONCE, after the key paths above
	 * (which may move it), and used by the renderer sync below and the
	 * zero-copy recipe. The keys used to run after the sync, which kept the
	 * renderer consistent within a frame but let the zero-copy check judge the
	 * frame against the mode the key had just moved to; the index can also be
	 * written from the app's xrRequestDisplayRenderingModeDXR thread.
	 */
	const struct xrt_rendering_mode *frame_mode = NULL;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count) {
			frame_mode = &c->xdev->rendering_modes[idx];
		}
	}
#ifdef VK_NATIVE_HAVE_SEGMENTS
	/*
	 * ADR-047 Amendment 10: the view size follows the window's screen. When
	 * the window is on (or across) other screens, the atlas is laid out and
	 * sized from the table its app was told (the effective table) - the
	 * session's tiles and view scale are the head screen's only while the
	 * window is on it. The lens state stays the app's (its slot's): only the
	 * geometry is overlaid.
	 */
	struct xrt_rendering_mode frame_mode_eff;
#ifdef XRT_OS_WINDOWS
	// #918 VK-1: under the split the D3D11 weave segments the window and
	// computes the effective table (comp_hub_d3d11_set_view_size_policy).
	if (c->split != NULL) {
		comp_hub_d3d11_set_view_size_policy(c->split, !c->legacy_app_tile_scaling, c->mode_fill_views);
		if (frame_mode != NULL && !c->legacy_app_tile_scaling) {
			const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
			struct xrt_effective_mode_table eff;
			if (comp_hub_d3d11_get_effective_table(c->split, &eff) &&
			    comp_segments_view_size_overlay_mode(frame_mode, &eff, idx, &frame_mode_eff)) {
				frame_mode = &frame_mode_eff;
			}
		}
	} else
#endif
	    if (frame_mode != NULL && c->segments != NULL && !c->legacy_app_tile_scaling) {
		const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		struct xrt_effective_mode_table eff;
		if (comp_vk_native_segments_get_effective_table(c->segments, &eff) &&
		    comp_segments_view_size_overlay_mode(frame_mode, &eff, idx, &frame_mode_eff)) {
			frame_mode = &frame_mode_eff;
		}
	}
#endif

	// Sync hardware_display_3d, tile layout, and per-view dimensions
	// from the frame's active mode.
	// Legacy apps: view dims are fixed at compromise scale, only update tile layout.
	if (frame_mode != NULL) {
		{
			const struct xrt_rendering_mode *mode = frame_mode;
			c->hardware_display_3d = mode->hardware_display_3d;
			if (mode->tile_columns > 0 && c->renderer != NULL) {
				if (!c->legacy_app_tile_scaling) {
					// Extension app: sync view dimensions from active mode
					uint32_t new_vw = mode->view_width_pixels;
					uint32_t new_vh = mode->view_height_pixels;
					uint32_t new_aw = mode->atlas_width_pixels;
					uint32_t new_ah = mode->atlas_height_pixels;
#if defined(XRT_OS_ANDROID)
					{
						// #1367: the weave must happen at the VIEWPORT size.
						// The view dims the DP gets are cols×view_w by
						// rows×view_h, cropped out of the atlas — so they must
						// be the WINDOW canvas × the mode's view_scale, exactly
						// what the app renders (INV-4.3, fed to it as the
						// view-rig canvasRectPx from the same rect). Left at
						// the mode's display-sized dims, a freeform window got
						// a display-sized tile crop — the app's window-sized
						// tile plus stale atlas — scaled into the surface:
						// "texture rescaled", wrong parallax. The rect is the
						// one android_globals sink (app binding publish, or the
						// hosted view's own report); fullscreen it equals the
						// panel, so the result is the mode's dims unchanged.
						// No rect (pre-#1037 app, OOP client) → mode dims.
						int32_t win_x = 0, win_y = 0, display_id = -1;
						uint32_t win_w = 0, win_h = 0, panel_w = 0, panel_h = 0;
						uint64_t generation = 0;
						if (android_globals_get_window_screen_rect(&win_x, &win_y, &win_w, &win_h,
						                                           &display_id, &panel_w, &panel_h,
						                                           &generation) &&
						    win_w > 0 && win_h > 0) {
							u_tiling_compute_canvas_view(mode, win_w, win_h, &new_vw, &new_vh);
							if (generation != c->android_rect_generation_viewed) {
								c->android_rect_generation_viewed = generation;
								U_LOG_W("VIEW_DIMS: window %ux%u x mode scale -> view %ux%u "
								        "(mode %ux%u) (#1367)",
								        win_w, win_h, new_vw, new_vh,
								        mode->view_width_pixels, mode->view_height_pixels);
							}
						}
					}
#elif defined(XRT_OS_WINDOWS) || defined(__APPLE__) || defined(XRT_OS_LINUX_DESKTOP)
					if (!c->owns_window && c->settings.preferred.width > 0 &&
					    c->settings.preferred.height > 0) {
						// Handle app: window may be smaller than the display,
						// so scale view dims to the actual window client area
						// (matches the D3D11/D3D12 path) — keeps the atlas
						// content region, DP input, and atlas capture at window
						// resolution.
						u_tiling_compute_canvas_view(mode, c->settings.preferred.width,
						                             c->settings.preferred.height,
						                             &new_vw, &new_vh);
						vk_log_view_dims_on_change(c, mode, new_vw, new_vh);
					}
#endif
					if (new_vw > 0 && new_vh > 0) {
						comp_vk_native_renderer_resize(
						    c->renderer, new_vw, new_vh, new_aw, new_ah);
					}
				}
				// Always update tile layout (both legacy and extension apps)
				comp_vk_native_renderer_set_tile_layout(
				    c->renderer, mode->tile_columns, mode->tile_rows);

				/*
				 * A legacy session's view size is fixed (no resize above),
				 * but its grid follows the mode: one that began in the 1x1
				 * 2D mode was allocated for ONE compromise-scale view, and
				 * the V switch to a 2x1 mode doubles the content, which then
				 * draws past the allocation and the DP crop copies out of
				 * bounds. Grow to the extent a legacy session that began in
				 * this mode is given (comp_vk_native_compositor_set_legacy_*:
				 * tiles x view), never shrinking (#602).
				 */
				uint32_t lvw = 0, lvh = 0, alloc_w = 0, alloc_h = 0;
				comp_vk_native_renderer_get_view_dimensions(c->renderer, &lvw, &lvh);
				comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &alloc_w, &alloc_h);
				if (u_tiling_tile_layout_needs_atlas_grow(c->legacy_app_tile_scaling, alloc_w > 0 && alloc_h > 0,
				                                          mode->tile_columns, mode->tile_rows, lvw, lvh,
				                                          alloc_w, alloc_h)) {
					comp_vk_native_renderer_resize(c->renderer, lvw, lvh, mode->tile_columns * lvw,
					                               mode->tile_rows * lvh);
				}
			}
		}
	}

	// Get target dimensions
	uint32_t tgt_width = c->settings.preferred.width;
	uint32_t tgt_height = c->settings.preferred.height;
	if (c->target != NULL) {
		comp_vk_native_target_get_dimensions(c->target, &tgt_width, &tgt_height);
	}

#ifdef XRT_OS_ANDROID
	// #1367/#1277: must precede the layout — it decides whether this frame
	// weaves at all. Cheap (one atomic read of the published rect) and only
	// acts on a transition.
	vk_android_update_container_scaled(c);
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	// #1595, same position and the same reason: refuse-rather-than-resample
	// decides whether this frame weaves at all, so it must precede the layout.
	// Cheap (a non-blocking D-Bus pump the metrics path already performs) and
	// only acts on a transition.
	vk_dp_refresh_resample_caps(c);
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	// #2071: before the gate, so a publisher that just came back is gated,
	// fed and snapped from a clean slate this very frame.
	vk_wl_geom_resync_if_publisher_reappeared(c);
#endif
	vk_linux_update_surface_not_1to1(c);
#ifdef XRT_HAVE_WAYLAND
	if (!c->use_wayland)
#endif
	{
		// #1831: the X11 arm. One-shot after its first evaluation.
		vk_x11_update_not_1to1(c);
	}
	// Auto-2D on a flat stereo submission: same position, same reason.
	vk_linux_update_mono_2d(c);
#endif

	// Per-frame effective CONTENT layout (#542): tile grid/dims from the
	// SUBMISSION, decoupled from the hardware weave-state. Feeds the
	// renderer draw, the window-space pass, both DP handoffs, and the
	// capture path — they must all agree on the frame's geometry.
	vk_compute_effective_layout(c);

	/*
	 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B). ZERO COST UNLESS
	 * REQUESTED: one field test, false for every session that never chained
	 * XrCursorDepthDrawInfoDXR. The request covers this commit only.
	 */
	// #1952: cursor_req lives for the whole commit - the renderer reports
	// through it (cursor_draw.req) during the draw below.
	struct comp_vk_native_cursor_draw cursor_draw = {0};
	struct u_cursor_draw_request cursor_req;
	if (c->cursor_draw.req.requested) {
		cursor_req = c->cursor_draw.req;
		c->cursor_draw.req.requested = false;
		if (!u_cursor_draw_should_draw(&cursor_req)) {
			u_cursor_draw_report_refused(&cursor_req, U_CURSOR_DRAW_REFUSAL_INVALID_REQUEST);
		} else if (!comp_cursor_draw_debug_refuse(&cursor_req)) {
			(void)vk_cursor_resolve(c, &cursor_req, tgt_width, tgt_height, &cursor_draw);
		}
	}

	// Zero-copy check: can we pass the app's swapchain directly to the DP?
	bool zero_copy = false;
	uint64_t zc_image_u64 = 0;
	uint64_t zc_view_u64 = 0;
	int32_t zc_format = 0;
	uint32_t zc_width = 0, zc_height = 0;

	{
		const struct xrt_rendering_mode *mode = frame_mode;
		if (mode != NULL && c->layer_accum.layer_count == 1) {
			struct comp_layer *layer = &c->layer_accum.layers[0];
			if (layer->data.type == XRT_LAYER_PROJECTION ||
			    layer->data.type == XRT_LAYER_PROJECTION_DEPTH) {
				uint32_t vc = mode->view_count;
				// #542 / ADR-041: the submission must COVER the mode.
				// A layer with FEWER views than the mode has tiles takes
				// the atlas path — the per-view loops below read
				// proj.v[0..vc) and would pick up slots the app never
				// wrote, and zero-copy can't re-tile a short submission.
				// `>=`, not `==`: under ADR-041 the app's view count is
				// fixed by its view configuration and its inactive tail is
				// an alias the runtime never reads, so a WIDER submission
				// is normal. u_tiling_can_zero_copy() remains the sole
				// eligibility gate (ADR-030) and inspects only the first
				// vc rects.
				bool same_sc = (vc > 0 && vc <= XRT_MAX_VIEWS && layer->data.view_count >= vc &&
				                layer->sc_array[0] != NULL);
				for (uint32_t v = 1; v < vc && same_sc; v++) {
					if (layer->sc_array[v] != layer->sc_array[0])
						same_sc = false;
				}
				if (same_sc) {
					uint32_t img_idx = layer->data.proj.v[0].sub.image_index;
					bool same_idx = true;
					for (uint32_t v = 1; v < vc; v++) {
						if (layer->data.proj.v[v].sub.image_index != img_idx) {
							same_idx = false;
							break;
						}
					}
					bool all_array_zero = same_idx;
					for (uint32_t v = 0; v < vc && all_array_zero; v++) {
						if (layer->data.proj.v[v].sub.array_index != 0)
							all_array_zero = false;
					}
					if (all_array_zero) {
						uint32_t sw, sh;
						comp_vk_native_swapchain_get_dimensions(layer->sc_array[0], &sw, &sh);
						int32_t rxs[XRT_MAX_VIEWS], rys[XRT_MAX_VIEWS];
						uint32_t rws[XRT_MAX_VIEWS], rhs_arr[XRT_MAX_VIEWS];
						for (uint32_t v = 0; v < vc; v++) {
							rxs[v] = layer->data.proj.v[v].sub.rect.offset.w;
							rys[v] = layer->data.proj.v[v].sub.rect.offset.h;
							rws[v] = layer->data.proj.v[v].sub.rect.extent.w;
							rhs_arr[v] = layer->data.proj.v[v].sub.rect.extent.h;
						}
						/*
						 * #1559 — zero-copy hands the DP the app's own
						 * swapchain image. A truthful-sRGB one would arrive
						 * as an sRGB VkImage while the handoff declares the
						 * atlas UNORM/ENCODED, so a DP that views the image
						 * rather than the passed view would decode it. Same
						 * shape as the #918 guard below: a placement fact
						 * applied to u_tiling_can_zero_copy()'s RESULT, not
						 * a second eligibility gate folded into it (ADR-030).
						 */
						const bool true_srgb =
						    comp_vk_native_swapchain_is_true_srgb(layer->sc_array[0]);
						/*
						 * #1589: zero-copy also hands the display
						 * processor bytes it is told are ENCODED. That
						 * is only true when the app's REQUESTED format
						 * says so: a UNORM swapchain holds LINEAR values
						 * (ADR-021 §6), and this branch owns no pass in
						 * which to encode them — so the frame takes the
						 * atlas path, where the private _SRGB compose
						 * target does the encode. Again a colour
						 * precondition on u_tiling_can_zero_copy()'s
						 * RESULT, not a second tiling rule (ADR-030).
						 */
						const bool color_needs_encode =
						    !comp_vk_native_swapchain_is_srgb(layer->sc_array[0]) &&
						    !u_color_legacy_unorm_encoded();
						if (!true_srgb &&
						    // #1628: VkViewport.y with a positive height counts
						    // down — top-origin. (A negative-height viewport is an
						    // app-side choice we do not use anywhere.)
						    u_tiling_can_zero_copy(vc, rxs, rys, rws, rhs_arr, sw, sh, mode,
						                           U_TILING_ORIGIN_TOP_LEFT)) {
							if (color_needs_encode) {
								static bool zc_color_warned = false;
								if (!zc_color_warned) {
									zc_color_warned = true;
									U_LOG_W(
									    "[ZC] refused: reason=color_needs_encode "
									    "— a UNORM swapchain is scene-linear and "
									    "owes the sRGB encode, which only the "
									    "compose path can apply (#1589)");
								}
							} else {
								zc_image_u64 = comp_vk_native_swapchain_get_image(
								    layer->sc_array[0], img_idx);
								zc_view_u64 = comp_vk_native_swapchain_get_image_view(
								    layer->sc_array[0], img_idx);
								if (zc_image_u64 != 0 && zc_view_u64 != 0) {
									zero_copy = true;
									zc_format = comp_vk_native_renderer_get_format(
									    c->renderer);
									zc_width = sw;
									zc_height = sh;
								}
							}
						}
					}
				}
			}
		}
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #918 — zero-copy hands the display processor the APP's own swapchain
	 * image, which under the split lives on the wrong adapter and, worse, is
	 * never written into the deposit at all — so no atlas would cross the
	 * bridge and every frame would present nothing (F4).
	 *
	 * `u_tiling_can_zero_copy()` REMAINS the sole eligibility gate (ADR-030);
	 * this is a placement fact applied to its RESULT, not a second gate folded
	 * into the test. Same shape as the D3D12 leg's.
	 */
	if (c->split != NULL) {
		zero_copy = false;
	}
#endif

#ifdef XRT_OS_ANDROID
	/*
	 * #1367/#1277 — zero-copy hands the DP the app's own stereo swapchain
	 * with the mode's tile counts, which is precisely the weave we have just
	 * decided must not happen. Same shape as the #918 guard above: a
	 * placement fact applied to `u_tiling_can_zero_copy()`'s RESULT, not a
	 * second eligibility gate folded into it (ADR-030). Dead weight today
	 * (Android never satisfies the rule) and cheap insurance if it ever does.
	 */
	if (c->android_container_scaled) {
		zero_copy = false;
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	/*
	 * Multi-screen M3: a frame carrying one view set per segment is a mosaic
	 * the renderer builds in the atlas; the app's swapchain is not it. Same
	 * shape as the guards above: a fact applied to the RESULT of
	 * `u_tiling_can_zero_copy()` (ADR-030), never a second gate inside it.
	 */
	if (c->eff_layout.route_count > 0) {
		zero_copy = false;
	}
#endif

#ifdef VK_NATIVE_HAVE_SEGMENTS
	/*
	 * #2218: a window that is not wholly on the primary screen is woven per
	 * screen, so its frame must be composed into our atlas for the segments
	 * to crop; handed to the primary DP as-is it would be woven by the wrong
	 * vendor wherever it sits. Decided by the last weave (one-frame lag, like
	 * the split's own R2 resize lag). Same shape as the guards above: a fact
	 * applied to the RESULT of `u_tiling_can_zero_copy()` (ADR-030).
	 */
	os_mutex_lock(&c->seg_pub_mutex);
	if (c->seg_zero_copy_withheld) {
		zero_copy = false;
	}
	os_mutex_unlock(&c->seg_pub_mutex);
#endif

	/*
	 * XR_DXR_cursor_depth v5: a frame carrying a runtime-drawn cursor
	 * composes into the atlas - the cursor is drawn there, never into the
	 * app's own image. Same shape as the guards above: a fact applied to the
	 * RESULT of `u_tiling_can_zero_copy()` (ADR-030), not a second gate.
	 */
	if (cursor_draw.active) {
		zero_copy = false;
	}

	// Record the frame's effective capture source = exactly what the DP will
	// receive (renderer atlas, or the zero-copy app swapchain). The atlas
	// capture reads this so it shows the DP's input regardless of render mode
	// — a zero-copy frame otherwise captures the unpainted renderer atlas.
	if (zero_copy) {
		c->capture_src_image_u64 = zc_image_u64;
		c->capture_src_format = zc_format;
		c->capture_src_atlas_w = zc_width;
		c->capture_src_atlas_h = zc_height;
	} else {
		c->capture_src_image_u64 = comp_vk_native_renderer_get_atlas_image(c->renderer);
		c->capture_src_format = comp_vk_native_renderer_get_format(c->renderer);
		comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &c->capture_src_atlas_w,
		                                             &c->capture_src_atlas_h);
	}

	// #2356: set again (on the Android non-blocking hand-off path only) once
	// this frame's window-space layers are composited at commit.
	c->ws_composited_at_commit = false;
	// #2356: and the previous commit's stamp, still in flight only if its serve
	// never ran (a dropped frame), must retire before renderer_draw rewrites
	// the atlas it wrote. Normally already signalled: a no-op.
	vk_ws_stamp_retire_before_draw(c);

	// Render projection layers to atlas texture (skip if zero-copy)
	xrt_result_t xret = XRT_SUCCESS;
	// D3D11 hub DIRECT route: the compose submit is not host-waited (decided
	// per frame; every other route keeps the wait). A frame that skips the
	// draw (zero-copy) retires a deferred predecessor here instead, since the
	// draw is where that normally happens and the passes below assume it.
	comp_vk_native_renderer_set_defer_wait(c->renderer, !zero_copy && vk_hub_compose_wait_decide(c));
	if (zero_copy) {
		comp_vk_native_renderer_finish_deferred(c->renderer);
	}
	if (!zero_copy) {
		if (cursor_draw.active) {
			// Consumed by the draw below (drawn last in its compose pass,
			// so the projection-only capture point after it shows it).
			comp_vk_native_renderer_set_cursor(c->renderer, &cursor_draw);
		}
		xret = comp_vk_native_renderer_draw(
		    c->renderer, &c->layer_accum, &left_eye, &right_eye, tgt_width, tgt_height, &c->eff_layout);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to render layers");
			return xret;
		}

		// Projection-only capture point — atlas now contains projection
		// layers across all tiles; window-space layers haven't been
		// composed in yet. Atlas is in SHADER_READ_ONLY_OPTIMAL after
		// renderer's terminating barrier (see comp_vk_native_renderer.c).
		// Skipped in zero-copy mode (no renderer atlas to read).
		vk_native_dispatch_capture(c, MCP_CAPTURE_MODE_PROJECTION_ONLY);
	}

	// Shared texture output path — render to IOSurface-backed VkImage
	if (c->has_shared_texture && c->shared_image != VK_NULL_HANDLE) {
		// ADR-060 (#2721): a windowless target that touches another screen is
		// filled FLAT (one view) instead of woven: this tier weaves a texture
		// session with one DP, and an origin the panel does not cover would
		// weave nonsense. Judged every frame, on the frame's one resolve.
#ifdef XRT_OS_WINDOWS
		bool tt_flat = false;
		uint64_t tt_flat_state = 0;
		if (vk_tt_bound(c)) {
			struct comp_texture_target_resolved r0;
			c->tt.weave_fresh = false;
			c->tt.weave_r.valid = false;
			(void)vk_tt_resolve(c, false, true, &r0);
			c->tt.weave_fresh = true; // vk_update_present_origin's metrics read reuses it
			if (c->tt.windowless && c->tt.weave_r.valid) {
				const enum comp_texture_target_coverage cov = comp_texture_target_coverage_for_entry(
				    &c->tt.weave_r, c->tt.entry, c->seg_screens, c->seg_pinned_display_id);
				vk_tt_lens_follow(c, cov);
				if (c->tt.coverage_logged != (int)cov + 1) {
					c->tt.coverage_logged = (int)cov + 1;
					U_LOG_W("ADR-060: texture target at (%d,%d) %ux%u is %s (vk, #2721)",
					        c->tt.weave_r.screen.x, c->tt.weave_r.screen.y, c->tt.weave_r.screen.w,
					        c->tt.weave_r.screen.h, comp_texture_target_coverage_str(cov));
				}
				if (cov != COMP_TEXTURE_TARGET_COVERAGE_ON_PANEL) {
					tt_flat = !zero_copy && c->eff_layout.cols > 0 && c->eff_layout.rows > 0 &&
					          c->eff_layout.tile_w > 0 && c->eff_layout.tile_h > 0;
					if (!tt_flat && !c->tt.flat_unavailable_warned) {
						c->tt.flat_unavailable_warned = true;
						U_LOG_W(
						    "ADR-060: no flat fill for a zero-copy frame — the off-screen "
						    "target is woven "
						    "as if it were on the 3D screen");
					}
					tt_flat_state = COMP_TEXTURE_TARGET_STATE_WINDOWLESS_PHASE |
					                COMP_TEXTURE_TARGET_STATE_FLAT_SEGMENT |
					                (c->tt.weave_r.clamped ? COMP_TEXTURE_TARGET_STATE_CLAMPED : 0);
				}
				// #2725: drags snap while the frame is phased from the
				// target's origin (anything but the flat fill).
				comp_tt_drag_snap_update(c->tt.drag_snap, c->tt.weave_named.ref, c->tt.weave_named.x,
				                         c->tt.weave_named.y, !tt_flat);
			}
		}
#endif
		VkCommandPool cmd_pool = (VkCommandPool)(uintptr_t)
		    comp_vk_native_renderer_get_cmd_pool(c->renderer);

		VkCommandBufferAllocateInfo cmd_alloc = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .commandPool = cmd_pool,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = 1,
		};

		VkCommandBuffer cmd;
		VkResult res = vk->vkAllocateCommandBuffers(vk->device, &cmd_alloc, &cmd);
		if (res != VK_SUCCESS) {
			U_LOG_E("Failed to allocate command buffer for shared texture");
			return XRT_ERROR_VULKAN;
		}

		VkCommandBufferBeginInfo begin_info = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};
		vk->vkBeginCommandBuffer(cmd, &begin_info);

		bool weaving_done = false;
		bool flat_done = false;

#ifdef XRT_OS_WINDOWS
		if (tt_flat) {
			// ADR-060 (#2721): the middle view (the left eye of a stereo
			// pair), linearly scaled to the canvas — as the segment managers
			// fill a screen they cannot weave. Leaves the image in GENERAL,
			// like the blit fallback below.
			const uint32_t views = c->eff_layout.cols * c->eff_layout.rows;
			const uint32_t vi = (views - 1) / 2;
			comp_vk_native_renderer_blit_view_to_shared(
			    c->renderer, cmd, (uint64_t)(uintptr_t)c->shared_image,
			    (int32_t)((vi % c->eff_layout.cols) * c->eff_layout.tile_w),
			    (int32_t)((vi / c->eff_layout.cols) * c->eff_layout.tile_h), c->eff_layout.tile_w,
			    c->eff_layout.tile_h, c->tt.weave_r.screen.w, c->tt.weave_r.screen.h);
			vk->vkEndCommandBuffer(cmd);
			VkSubmitInfo flat_si = {
			    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			    .commandBufferCount = 1,
			    .pCommandBuffers = &cmd,
			};
			res = vk_shared_submit_and_wait(c, &flat_si); // #1917
			flat_done = true;
			c->tt.weave_fresh = false;
			vk_tt_store_state(c, tt_flat_state);
		}
#endif

		// Display processor path (weaving for 3D, passthrough for 2D)
		if (c->display_processor != NULL && !flat_done) {
			uint64_t src_image_u64, src_view_u64;
			int32_t view_format;
			uint32_t view_width, view_height, tc, tr;

			if (zero_copy) {
				src_image_u64 = zc_image_u64;
				src_view_u64 = zc_view_u64;
				view_format = zc_format;
			} else {
				src_image_u64 = comp_vk_native_renderer_get_atlas_image(c->renderer);
				src_view_u64 = comp_vk_native_renderer_get_atlas_view(c->renderer);
				view_format = comp_vk_native_renderer_get_format(c->renderer);
			}

			// #542: the DP and the window-space pass get the frame's
			// EFFECTIVE content layout — the grid the renderer painted
			// (== the mode layout for matched submissions).
			view_width = c->eff_layout.tile_w;
			view_height = c->eff_layout.tile_h;
			tc = c->eff_layout.cols;
			tr = c->eff_layout.rows;

			// Pre-weave: composite window-space layers per-tile INTO the atlas
			// so the DP weaves them along with the projection content. Skipped
			// in zero-copy (no atlas) and when no window-space layers exist.
			if (!zero_copy) {
				uint32_t atlas_w_pre, atlas_h_pre;
				comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w_pre, &atlas_h_pre);
				vk_compositor_render_window_space_into_atlas(c, cmd,
				    (VkImage)(uintptr_t)src_image_u64,
				    (VkImageView)(uintptr_t)src_view_u64,
				    atlas_w_pre, atlas_h_pre,
				    view_width, view_height, tc, tr);
			}

			// #2340 HDR10 (experimental): as on the windowed path.
			vk_maybe_encode_atlas_pq(c, zero_copy ? VK_NULL_HANDLE : cmd);

			// Crop atlas to content dimensions before passing to DP
			{
				uint32_t content_w = tc * view_width;
				uint32_t content_h = tr * view_height;
				uint32_t atlas_w, atlas_h;
				if (zero_copy) {
					atlas_w = zc_width;
					atlas_h = zc_height;
				} else {
					comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w, &atlas_h);
				}
				vk_crop_atlas_for_dp(c, cmd, &src_image_u64, &src_view_u64,
				                      content_w, content_h, atlas_w, atlas_h);
			}

			VkRenderPass dp_render_pass = xrt_display_processor_get_render_pass(c->display_processor);
			VkFramebuffer shared_fb = VK_NULL_HANDLE;
			if (dp_render_pass != VK_NULL_HANDLE) {
				VkFramebufferCreateInfo fb_ci = {
				    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
				    .renderPass = dp_render_pass,
				    .attachmentCount = 1,
				    .pAttachments = &c->shared_view,
				    .width = tgt_width,
				    .height = tgt_height,
				    .layers = 1,
				};
				vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &shared_fb);
			}

			uint32_t dp_target_w = tgt_width;
			uint32_t dp_target_h = tgt_height;

			// #491 part 3 — flatten this frame's 2D-under layers PRE-weave (into
			// backdrop_scratch) and hand them to the DP so it composites
			// `backdrop over captured-desktop` under the 3D. Recorded into `cmd`
			// here; the dp_self_submits flush below makes the backdrop visible
			// (in SHADER_READ) before the DP's internal weave samples it. On the
			// non-self-submit path the flatten's SHADER_READ barrier orders it
			// within the one submit. VK_NULL_HANDLE ⟹ no under-layers this frame.
			uint32_t bd_w = 0, bd_h = 0;
			VkImageView bd_view =
			    vk_flatten_backdrop_2d(c, cmd, /*plane=*/NULL, dp_target_w, dp_target_h, &bd_w, &bd_h);

			// #1073 — same precedence as the window path: the captured desktop
			// only fills the slot the app's own Local2D backdrop declined. The
			// upload is self-contained (its own one-shot command buffer, waited
			// on), so it is complete before the flush below either way.
			if (bd_view == VK_NULL_HANDLE) {
				bd_view = vk_bg2d_backdrop(c, &bd_w, &bd_h);
			}

			bool dp_self_submits =
			    xrt_display_processor_is_self_submitting(c->display_processor);

			if (dp_self_submits) {
				// Flush pre-DP work (window-space composite, atlas crop,
				// 2D-under backdrop flatten) so the DP's internal submit sees a
				// coherent atlas + backdrop.
				vk->vkEndCommandBuffer(cmd);
				VkSubmitInfo pre_si = {
				    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
				    .commandBufferCount = 1,
				    .pCommandBuffers = &cmd,
				};
				res = vk_shared_submit_and_wait(c, &pre_si); // #1917
			}

			// Hand the DP this frame's backdrop (NULL ⟹ clears it → desktop-only
			// background). Must precede process_atlas.
			xrt_display_processor_set_background_2d(c->display_processor, bd_view, bd_w, bd_h);

			// Windowed weaving (runtime#757 / LeiaSR#85): anchor the lens phase to
			// the window's panel position. Must precede process_atlas.
			vk_update_present_origin(c);

			// Same single canvas authority as the window path (#1101).
			const struct xrt_rect dp_canvas = vk_dp_canvas_rect(c);

			// #1484 / ADR-021 — same declaration as the window path. The
			// shared-texture branch weaves into the app's texture rather
			// than a swapchain, but the atlas the DP reads came through the
			// same never-linearizing blit, so the answer is the same.
			vk_dp_assert_atlas_encoding(c, c->display_processor, vk_native_atlas_encoding(c));

			xrt_display_processor_process_atlas(
			    c->display_processor, dp_self_submits ? VK_NULL_HANDLE : cmd,
			    (VkImage_XDP)(uintptr_t)src_image_u64, (VkImageView)(uintptr_t)src_view_u64, view_width,
			    view_height, tc, tr, (VkFormat_XDP)view_format, shared_fb, (VkImage_XDP)c->shared_image,
			    dp_target_w, dp_target_h, (VkFormat_XDP)view_format, dp_canvas.offset.w, dp_canvas.offset.h,
			    (uint32_t)dp_canvas.extent.w, (uint32_t)dp_canvas.extent.h);

			// XR_DXR_depth_budget — the other arm of this commit (see
			// vk_rear_budget_tick). Mutually exclusive with the windowed site
			// above, and this path has no repaint, so it ticks unconditionally.
			vk_rear_budget_tick(c);

#ifdef XRT_OS_WINDOWS
			// ADR-060 (#2721): what this bound frame was woven with — the
			// resolve vk_update_present_origin just took (one resolve feeds
			// the phase, the canvas and this reply). This tier does not
			// segment a texture session, so SEGMENTED is never reported.
			if (vk_tt_bound(c) && c->tt.weave_r.valid) {
				uint64_t tt_state = 0;
				if (c->tt.weave_r.clamped) {
					tt_state |= COMP_TEXTURE_TARGET_STATE_CLAMPED;
					if (!c->tt.clamp_warned) {
						c->tt.clamp_warned = true;
						U_LOG_W(
						    "ADR-060: target rect larger than the shared texture (%ux%u) — "
						    "woven clamped "
						    "to %ux%u",
						    c->tt.tex_w, c->tt.tex_h, c->tt.weave_r.screen.w,
						    c->tt.weave_r.screen.h);
					}
				} else {
					c->tt.clamp_warned = false; // one WARN per clamp episode
				}
				if (c->tt.windowless) {
					tt_state |= COMP_TEXTURE_TARGET_STATE_WINDOWLESS_PHASE;
				} else if (c->tt.anchor_fallback) {
					tt_state |= COMP_TEXTURE_TARGET_STATE_ANCHOR_FALLBACK;
				}
				vk_tt_store_state(c, tt_state);
			}
#endif

			if (dp_self_submits) {
				// DP owns its own submit — nothing left for us to do this
				// frame except mark woven and clean up.
				weaving_done = true;
			} else {
				vk->vkEndCommandBuffer(cmd);

				VkSubmitInfo submit_info = {
				    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
				    .commandBufferCount = 1,
				    .pCommandBuffers = &cmd,
				};
				res = vk_shared_submit_and_wait(c, &submit_info); // #1917
				if (res == VK_SUCCESS) {
					weaving_done = true;
				}
			}

			if (shared_fb != VK_NULL_HANDLE) {
				vk->vkDestroyFramebuffer(vk->device, shared_fb, NULL);
			}
		}

#ifdef XRT_OS_WINDOWS
		c->tt.weave_fresh = false; // never carried into a later frame
#endif

		// Fallback: blit atlas texture to shared image
		if (!weaving_done && !flat_done) {
			comp_vk_native_renderer_blit_to_shared(c->renderer, cmd,
			    (uint64_t)(uintptr_t)c->shared_image, tgt_width, tgt_height);

			vk->vkEndCommandBuffer(cmd);

			VkSubmitInfo submit_info = {
			    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			    .commandBufferCount = 1,
			    .pCommandBuffers = &cmd,
			};
			res = vk_shared_submit_and_wait(c, &submit_info); // #1917
		}

		vk->vkFreeCommandBuffers(vk->device, cmd_pool, 1, &cmd);

		// #224 / ADR-027 P4: sideband-sync this client's zone mask with
		// the DP (legacy sticky publish / clear edge; the zones wish only
		// exists where the composite ran — not on this shared path yet).
		vk_sync_zone_mask_to_dp(c);

		/*
		 * #2421: the post-compose capture site for a client-presents session
		 * (texture class). The window exits below dispatch it; this branch
		 * returned first, so a `displayxr_atlas_trigger[.<exe>]` was consumed
		 * and nothing was written. Same files as the D3D11/D3D12 legs and the
		 * hub: `<path>` = the DP input (the atlas), `<path>.woven` = the shared
		 * image as the app is about to present it. The DP's process_atlas
		 * returns the target in PRESENT_SRC_KHR (xrt_display_processor_vk.h);
		 * the blit fallback leaves it in GENERAL
		 * (comp_vk_native_renderer_blit_to_shared). The dump restores it.
		 */
		if (u_capture_intent_should_capture(&c->capture_intent, MCP_CAPTURE_MODE_POST_COMPOSE)) {
			char woven[MCP_CAPTURE_PATH_MAX + 16];
			u_capture_intent_sibling_path(c->capture_intent.path, ".woven", woven, sizeof(woven));
			const bool wok =
			    weaving_done
			        ? vk_native_dump_image_to_png(c, c->shared_image, tgt_width, tgt_height,
			                                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			                                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, false, woven)
			        : vk_native_dump_image_to_png(c, c->shared_image, tgt_width, tgt_height,
			                                      VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
			                                      VK_PIPELINE_STAGE_TRANSFER_BIT, false, woven);
			vk_ws_stamp_wait_submitted(c);
			const bool ok = vk_native_capture_atlas_to_png(c, c->capture_intent.path);
			U_LOG_W("#2421 texture capture: DP input -> %s%s; post-weave %ux%u (the caller's image) -> %s%s",
			        c->capture_intent.path, ok ? "" : " FAILED", tgt_width, tgt_height, woven,
			        wok ? "" : " FAILED");
			u_capture_intent_complete(&c->capture_intent, &c->mcp_capture, ok);
		}
		return XRT_SUCCESS;
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #918 VK-1 — hand this frame's deposit slot to the bridge, then weave and
	 * present it on the SCANOUT adapter.
	 *
	 * Everything below the Vulkan atlas submit is replaced: no VkSwapchain
	 * acquire, no Vulkan weave, no vkQueuePresentKHR. The atlas Vulkan just
	 * rendered is already sitting in the D3D11 deposit (VK-0), so the whole
	 * output half is D3D on the other adapter.
	 */
	if (c->split != NULL) {
		/*
		 * DXR_HUB_FILL: from here to the end of this block a fill yields
		 * (app_enter), and from the plane pass on the app holds the hub's own
		 * mutex across every hub call of the frame (app_lock), so a fill can
		 * never land between two of them. The compose and its CPU wait for the
		 * app's GPU work are above this line, outside both.
		 */
		const bool hub_fill_frame = c->hub_fill.on != 0;
		if (hub_fill_frame) {
			comp_hub_d3d11_app_enter(c->split);
		}
		c->repaint.view_w = c->eff_layout.tile_w;
		c->repaint.view_h = c->eff_layout.tile_h;
		c->repaint.cols = c->eff_layout.cols;
		c->repaint.rows = c->eff_layout.rows;

		/*
		 * #1406 — the app's window-space overlay, BEFORE the planes and before
		 * the handoff: the windowed weave site that used to do this is exactly
		 * what the split replaces.
		 */
		vk_split_composite_window_space(c);

		/*
		 * #2340 HDR10 (experimental) — PQ-encode the atlas after the
		 * window-space pass and before the handoff, so the bridge carries a PQ
		 * atlas to the split's D3D11 weaver, which was told PQ.
		 */
		const bool pq_frame_ok = vk_split_encode_atlas_pq(c);

		/*
		 * VK-1b — the PLANE pass, before the handoff is taken.
		 *
		 * Order matters twice. It flattens into deposit-backed surfaces and
		 * claims a timeline value for that submit, so the handoff read below
		 * carries a `fence_value` that covers the planes as well as the atlas —
		 * one GPU-side consumer wait for both. And it stages the plane and the
		 * backdrop extent that comp_hub_d3d11_submit_atlas then stamps onto the
		 * slot's recipe.
		 */
		if (hub_fill_frame) {
			comp_hub_d3d11_app_lock(c->split);
		}
		vk_split_stage_planes(c, tgt_width, tgt_height);

		/*
		 * Deferred compose wait: the planes were this frame's LAST Vulkan
		 * submit (compose, window-space, PQ, planes). Fence them all with one
		 * empty submit, so the next frame retires the whole frame — not just
		 * the compose — before it rewrites anything those passes used. No-op
		 * when this frame's compose was host-waited.
		 */
		comp_vk_native_renderer_fence_frame(c->renderer);

		/*
		 * VK-1b-2 — the diagnostic HUD. Nothing crosses the bridge for it:
		 * u_hud rasterises to a CPU buffer, so the split simply uploads the
		 * bitmap to a scanout-adapter texture and copies it onto the back
		 * buffer after the composite. Refreshed on an app frame only; a repaint
		 * redraws whatever the last app frame produced, like everything else it
		 * replays.
		 */
		{
			bool hud_dirty = false;
			if (vk_hud_prepare(c, tgt_width, tgt_height, &hud_dirty)) {
				comp_hub_d3d11_set_hud(c->split, u_hud_get_pixels(c->hud), u_hud_get_width(c->hud),
				                       u_hud_get_height(c->hud), hud_dirty);
			} else {
				comp_hub_d3d11_set_hud(c->split, NULL, 0, 0, false);
			}
		}

		struct comp_hub_d3d11_handoff handoff = {0};
		struct comp_vk_deposit *dep = comp_vk_native_renderer_get_deposit(c->renderer);
		if (comp_vk_deposit_get_handoff(dep, &handoff)) {
			if (pq_frame_ok) {
				// #1883: the slot carries this frame's segment partition (by its seq).
				comp_hub_d3d11_stage_segment_content(c->split, &c->seg_content);
				struct xrt_normalized_rect share_zones[XRT_MAX_LAYERS];
				comp_hub_d3d11_stage_share_zones(
				    c->split, share_zones,
				    comp_layer_accum_zone_tile_rects(&c->layer_accum, tgt_width, tgt_height,
				                                     share_zones, XRT_MAX_LAYERS));
				comp_hub_d3d11_submit_atlas(c->split, &handoff, c->eff_layout.cols, c->eff_layout.rows,
				                            c->eff_layout.tile_w, c->eff_layout.tile_h);
				// #2317 P2a review: only a handed-off slot may be advanced past.
				comp_vk_deposit_note_handed(dep);
			} else {
				// #2340: an atlas the DP was told is PQ but that missed the
				// pass. Not handed over, so nothing new is woven (F4) and the
				// next frame re-renders this slot.
				U_LOG_I("DXR_ATLAS_ENCODING=pq (#2340): PQ pass skipped this frame - slot not handed over");
			}
			if (!comp_hub_d3d11_is_direct(c->split)) {
				/*
				 * The slot is free again the instant the bridge's staging copy
				 * has been recorded on this same immediate context — release it
				 * so Vulkan's next write into it is ordered, not merely likely.
				 * Queued signal; nothing waits here. (A slot held back above
				 * was never read, so releasing it is immediate and harmless.)
				 */
				comp_vk_deposit_note_consumed(dep, handoff.slot);
				/*
				 * VK-1b — the same edge for the PLANES, and it has to be here
				 * rather than inside the split: comp_hub_d3d11_submit_atlas has
				 * just taken the bridge's `pre_plane_write` wait on this app
				 * immediate context, and this signal must land BEHIND it in that
				 * one ordered stream. Vulkan's next flatten waits for the value.
				 */
				comp_vk_deposit_note_planes_consumed(dep);
			}
			/*
			 * #2317 P2a: DIRECT ingress — the hub reads the slot on its own
			 * device and owes each slot's release once it moves off it (also
			 * the DIRECT era's last slot after a move to xbridge). Bookkeeping
			 * only; Vulkan's next write into the slot waits on the GPU.
			 */
			uint32_t rel_slot = 0;
			uint64_t rel_value = 0;
			while (comp_hub_d3d11_take_slot_release(c->split, &rel_slot, &rel_value)) {
				comp_vk_deposit_note_hub_release(dep, rel_slot, rel_value);
			}
		}

		const struct xrt_rect dp_canvas = vk_dp_canvas_rect(c);
		// #2317 P1c: the D rows of DXR_WEAVE_LATENCY_CSV need this frame's promise.
		// #2327 review: THIS frame's own promise (its xrEndFrame displayTime),
		// not the latest xrWaitFrame's — a pipelined app has already waited
		// for the next frame by the time this one is committed.
		comp_hub_d3d11_set_predicted_display_time(c->split, c->layer_accum.data.display_time_ns > 0
		                                                        ? (uint64_t)c->layer_accum.data.display_time_ns
		                                                        : c->last_display_time_ns);
		/*
		 * ADR-062 D3 (tier 2): hidden on every screen. The atlas was handed to
		 * the hub (it keeps it); nothing is woven or presented, the hub paces
		 * this frame on the panel's grid, and the replay stays armed so the
		 * hub's first repaint after the window is seen again re-weaves it. A
		 * pending capture is answered from the atlas by the frame path's own
		 * post-compose dispatch.
		 */
		const bool t2_skip = comp_hub_d3d11_hidden_skip(c->split, /*pace=*/true);
		if (t2_skip && c->hub_capture.pending && !c->capture_intent.pending) {
			// Handed to the hub for this frame: nothing is woven, so the
			// frame path's own post-compose atlas capture answers it.
			c->capture_intent = c->hub_capture;
			c->hub_capture.pending = false;
		}
		if (t2_skip && c->capture_intent.pending) {
			U_LOG_W("ADR-062 vk: capture while the window is hidden on every screen - the atlas only (no weave "
			        "runs while hidden)");
		}
		// #2342 P2c: a projection-only intent the native point skipped (zero-copy)
		// goes to the hub too (one consumer either way); then arm the hub.
		if (!t2_skip && c->capture_intent.pending && c->capture_intent.mode == MCP_CAPTURE_MODE_PROJECTION_ONLY &&
		    !c->hub_capture.pending) {
			c->hub_capture = c->capture_intent;
			c->capture_intent.pending = false;
		}
		if (!t2_skip && c->hub_capture.pending) {
			char woven[MCP_CAPTURE_PATH_MAX + 16];
			u_capture_intent_sibling_path(c->hub_capture.path, ".woven", woven, sizeof(woven));
			comp_hub_d3d11_capture_arm(c->split, c->hub_capture.mode == MCP_CAPTURE_MODE_PROJECTION_ONLY,
			                           c->hub_capture.path, woven);
		}
		const bool wove = !t2_skip && comp_hub_d3d11_weave_and_present(c->split, /*is_repaint=*/false, &dp_canvas);
		if (!t2_skip) {
			bool cap_ok = false;
			if (comp_hub_d3d11_capture_take(c->split, &cap_ok) && c->hub_capture.pending) {
				u_capture_intent_complete(&c->hub_capture, &c->mcp_capture, cap_ok);
			}
		}

		/*
		 * XR_DXR_depth_budget — the split arm's tick. The preview comes from
		 * the split's D3D11 weaver (see vk_rear_budget_tick), which has just
		 * been handed this frame's atlas, so its capture is settled.
		 *
		 * Deliberately NOT gated on `wove`: a frame that found no usable slot
		 * (#918 F4) is still an APP frame, and the ramp is time-based. Skipping
		 * it would stall the clip plane exactly while the bridge is under
		 * pressure. The DP poll is throttled independently and is answered from
		 * the vendor's own capture, not from anything this weave produced.
		 */
		vk_rear_budget_tick(c);

		/*
		 * #918 F4 — a frame with nothing woven presents NOTHING. With
		 * FLIP_DISCARD the panel keeps the last woven frame, which beats a
		 * cleared one every time. The repaint stays disarmed for that frame so
		 * the replay tick cannot pick up a slot the app frame just refused.
		 */
		c->repaint.armed = wove || t2_skip;
		if (wove) {
			{
				// #902: the app's own interval, for placing the repaint at
				// the MIDPOINT rather than merely "after it goes quiet".
				// Measured metronomic (CoV 3%), so a light EMA is safe here
				// — this is not the varying quantity the #206 lesson warns
				// about smoothing.
				const uint64_t now_af = os_monotonic_get_ns();
				if (c->repaint.last_app_frame_ns != 0) {
					const uint64_t d = now_af - c->repaint.last_app_frame_ns;
					if (d > 1000000ULL && d < 500000000ULL) {
						c->repaint.app_interval_ns =
						    c->repaint.app_interval_ns == 0
						        ? d
						        : (c->repaint.app_interval_ns * 7 + d) / 8;
					}
				}
				c->repaint.last_app_frame_ns = now_af;
			}
			u_repaint_gate_on_app_frame(&c->repaint.gate, c->repaint.last_app_frame_ns);
		}
		comp_hub_d3d11_render_diag(c->split);
		if (hub_fill_frame) {
			comp_hub_d3d11_app_unlock(c->split);
		}

		if (c->owns_window && c->own_window != NULL) {
			comp_d3d11_window_signal_paint_done(c->own_window);
		}
	} else
#endif
		// If we have a target (window), present to it
		if (c->target != NULL) {
			// #868: publish what the repaint thread needs to replay this weave.
			// Armed only off the zero-copy path: there the atlas IS the app's own
			// swapchain image, which it reacquires and overwrites, so replaying it
			// would weave whatever the app has drawn since.
			c->repaint.view_w = c->eff_layout.tile_w;
			c->repaint.view_h = c->eff_layout.tile_h;
			c->repaint.cols = c->eff_layout.cols;
			c->repaint.rows = c->eff_layout.rows;
			c->repaint.armed = !zero_copy;

			bool skip_frame = false;
			if (c->weave_hand.enabled == 1 && os_thread_helper_is_running(&c->repaint_thread)) {
				/*
				 * #1196: publish, wake, wait. The wait runs on
				 * weave_hand.mutex with c->mutex explicitly released, so the
				 * repaint thread can take it to run the weave. Loop on
				 * `pending` AND the request serial: cond waits wake
				 * spuriously, and an abandoned request must never be served
				 * late into a frame that is gone.
				 *
				 * BOUNDED, per the no-unbounded-work rule
				 * (docs/reference/workspace-stability.md, #925). The wait
				 * used to be an os_cond_wait with no deadline, so a weave
				 * thread that never comes back froze the app forever —
				 * captured twice as a double backtrace: the repaint thread
				 * parked in the vendor weaver's vkWaitForFences after a
				 * target recreate, this thread parked here behind it. Two
				 * seconds is deliberately generous: it must never fire on a
				 * merely slow frame, only convert a permanent wedge into one
				 * failed frame.
				 *
				 * #1394 correction: the two sides no longer share c->mutex —
				 * that is exactly what made the deadline unreachable. The
				 * handshake runs on weave_hand.mutex (a leaf), the weave runs
				 * under c->mutex, and the requester releases c->mutex before
				 * waiting. The abandon stays race-free because both sides
				 * re-test `pending` AND the request serial under
				 * weave_hand.mutex before writing anything, so a request
				 * withdrawn here can only be dropped, never served late.
				 */
				uint64_t my_seq;
#ifdef VK_MIDFRAME_FILL
				// #2356: composite the window-space layers into the atlas
				// here, waited, when that is all that keeps this frame off
				// the non-blocking hand-off.
				vk_async_composite_window_space_at_commit(c, zero_copy);
				// #1905 ask 2: decided here, under c->mutex, from this frame's
				// committed layers (see vk_async_handoff_eligible).
				// #1905/#1962: and admitted by the harm-scored fallback,
				// which also scores the previous frame here.
				const bool async_post = vk_async_fallback_admit(
				    c, vk_async_handoff_eligible(c, zero_copy), tgt_width, tgt_height);
#endif
				os_mutex_lock(&c->weave_hand.mutex);
				c->weave_hand.zero_copy = zero_copy;
				c->weave_hand.zc_image_u64 = zc_image_u64;
				c->weave_hand.zc_view_u64 = zc_view_u64;
				c->weave_hand.zc_format = zc_format;
				c->weave_hand.zc_width = zc_width;
				c->weave_hand.zc_height = zc_height;
				c->weave_hand.tgt_width = tgt_width;
				c->weave_hand.tgt_height = tgt_height;
				c->weave_hand.ftime = ftime;
				c->weave_hand.fp0 = fp[0];
				c->weave_hand.result = XRT_SUCCESS;
				c->weave_hand.skip_frame = false;
#ifdef VK_MIDFRAME_FILL
				c->weave_hand.async = async_post;
#endif
				my_seq = ++c->weave_hand.seq;
				c->weave_hand.pending = true;
#ifdef VK_MIDFRAME_FILL
				if (async_post) {
					c->hand_async.outstanding_seq = my_seq;
					c->hand_async.win_async++;
				} else {
					c->hand_async.win_sync++;
				}
#endif
				os_cond_broadcast(&c->weave_hand.cond);
				os_mutex_unlock(&c->weave_hand.mutex);
#ifdef VK_MIDFRAME_FILL
				if (async_post) {
					/*
					 * #1905 ask 2: COMMITTED — return without waiting. The
					 * weave thread serves it as soon as the wrapper drops
					 * c->mutex and runs the frame's tail itself; the next
					 * layer_commit drains it before overwriting anything it
					 * reads (the depth-1 bound). Every return path below
					 * that tail would have taken is the weave thread's now.
					 */
					return XRT_SUCCESS;
				}
				const uint64_t hand_t0 = os_monotonic_get_ns();
#endif

				/*
				 * #1394: hand the compositor lock over EXPLICITLY.
				 *
				 * The wait below is on weave_hand.mutex, not c->mutex, so
				 * nothing else releases it — and the weave thread cannot
				 * start without it.
				 */
				os_mutex_unlock(&c->mutex);

				bool abandoned = false;
				os_mutex_lock(&c->weave_hand.mutex);
				const uint64_t hand_deadline_ns =
				    (uint64_t)os_monotonic_get_ns() + 2ULL * 1000 * 1000 * 1000;
				while (c->weave_hand.pending && c->weave_hand.seq == my_seq) {
					os_cond_wait_timeout_ns(&c->weave_hand.cond, &c->weave_hand.mutex,
					                        100ULL * 1000 * 1000);
					if (!c->weave_hand.pending || c->weave_hand.seq != my_seq) {
						break;
					}
					if ((uint64_t)os_monotonic_get_ns() < hand_deadline_ns) {
						continue;
					}
					/*
					 * Expired. Withdraw the request — bumping the serial so a
					 * serve that eventually completes is dropped instead of
					 * writing into a frame that no longer exists.
					 *
					 * This deadline is only reachable at all because the wait
					 * is on weave_hand.mutex. On c->mutex it timed out and
					 * then blocked forever re-acquiring the lock the parked
					 * weave holds: measured zero abandons across six captured
					 * wedges on an NP02J while xrEndFrame never returned.
					 *
					 * Deliberately does NOT declare a wedge. Two seconds is
					 * generous but not proof: a thermal hitch, a debugger, a
					 * recreate storm or the fill fence-park (which releases
					 * c->mutex across its own wait) all reach here with the
					 * weave perfectly alive. Declaring one here would black
					 * the session out for a frame that was merely late —
					 * strictly worse than #1196, which failed the frame and
					 * carried on. The evidence test is below, outside this
					 * lock.
					 */
					c->weave_hand.pending = false;
					c->weave_hand.seq++;
					c->weave_hand.result = XRT_SUCCESS;
					c->weave_hand.skip_frame = true;
					abandoned = true;
					break;
				}
				if (!abandoned) {
					// Served. Any earlier slow episode is over, so a later
					// expiry starts a fresh count.
					c->weave_hand.consecutive_expiries = 0;
				}
				xret = c->weave_hand.result;
				skip_frame = c->weave_hand.skip_frame;
				// No copy-back: `fp` is write-only from here on. Every mark is
				// consumed inside vk_dp_weave_and_present, which the serve loop
				// runs against its own array seeded from weave_hand.fp0.
				const uint64_t hb_at_expiry = c->weave_hand.heartbeat;
				os_mutex_unlock(&c->weave_hand.mutex);
#ifdef VK_MIDFRAME_FILL
				os_mutex_lock(&c->weave_hand.mutex);
				vk_async_note_wait(c, os_monotonic_get_ns() - hand_t0);
				os_mutex_unlock(&c->weave_hand.mutex);
#endif

				if (abandoned) {
					/*
					 * THE EVIDENCE TEST. Is c->mutex actually unavailable, or
					 * was this weave merely slow?
					 *
					 * A trylock answers it without blocking and without
					 * inverting the lock order — weave_hand.mutex is already
					 * released above, so this is a bare acquisition, not a
					 * nesting.
					 */
					c->weave_hand.consecutive_expiries++;
					if (os_mutex_trylock(&c->mutex) == 0) {
						/*
						 * Free. The weave thread is not holding it, so on the
						 * evidence of this one frame it is late, not gone —
						 * the fill fence-park releases the lock across its
						 * own wait and lands here, as does a thermal hitch or
						 * a recreate storm. Fail THIS frame only, exactly as
						 * #1196 did, and leave the session intact. We now
						 * hold c->mutex, so the frame path continues normally
						 * from here and the wrapper unlocks it.
						 */
						c->repaint.armed = false;
						skip_frame = true;
						xret = XRT_SUCCESS;

						/*
						 * ESCALATE ON REPETITION.
						 *
						 * A free lock says the thread is not holding
						 * c->mutex. It does not say the thread is alive: a
						 * fill parked forever in our OWN fence-park —
						 * vkWaitForFences(UINT64_MAX) on device loss or a GPU
						 * hang — sits exactly here with the lock released.
						 * Without this, every xrEndFrame would pay the full
						 * deadline for the life of the session (~0.5 fps)
						 * while `wedged` stayed false, and that flag is what
						 * vk_compositor_destroy keys on — so teardown would
						 * go down the JOINING path, onto the one thread that
						 * is never coming back. The destroy hang would be
						 * back, just on the other arm.
						 *
						 * Three in a row is ~6 s with nothing served. Any
						 * completed serve resets the count, so a session that
						 * merely stutters never reaches it.
						 */
						if (c->weave_hand.consecutive_expiries >= 3) {
							c->weave_hand.wedged_heartbeat = hb_at_expiry;
							c->weave_hand.wedged = true;
							U_LOG_E(
							    "#1394: %u consecutive 2 s weave expiries — treating "
							    "the weave as wedged even though c->mutex is free. A "
							    "thread parked this long is gone whether or not it "
							    "holds the lock, and this routes teardown onto the "
							    "leak path instead of an unbounded join.",
							    c->weave_hand.consecutive_expiries);
						} else {
							static uint64_t s_slow_logged_ns = 0;
							const uint64_t now_ns = os_monotonic_get_ns();
							if (s_slow_logged_ns == 0 ||
							    now_ns - s_slow_logged_ns > 10ULL * 1000 * 1000 * 1000) {
								s_slow_logged_ns = now_ns;
								U_LOG_W(
								    "#1394: weave took over 2 s — dropped this "
								    "frame (%u in a row). c->mutex is free, so the "
								    "weave thread is late, not wedged; the session "
								    "continues. Throttled to one line per 10 s.",
								    c->weave_hand.consecutive_expiries);
							}
						}
					} else {
						/*
						 * Held, and the only thing that holds it this long is
						 * a weave parked inside the vendor call. Declare the
						 * wedge and do NOT re-take c->mutex: everything below
						 * needs it, so the frame ends here, and every later
						 * app-thread entry point short-circuits on `wedged`
						 * before it would block on the same lock. That is what
						 * keeps the app alive and responsive instead of frozen
						 * inside xrEndFrame.
						 *
						 * Not permanent: `wedged_heartbeat` is the loop's tick
						 * count at this instant, and vk_weave_unwedged lifts
						 * the flag if the thread ever comes back.
						 *
						 * Unlocked writes here are a deliberate, benign data
						 * race — c->mutex is unavailable by construction and
						 * CLAUDE.md rules out C11 atomics in portable code.
						 * The only reader that matters is the repaint gate,
						 * for which a stale read costs one more attempt that
						 * parks on the same lock.
						 */
						c->repaint.armed = false;
						c->weave_hand.wedged_heartbeat = hb_at_expiry;
						c->weave_hand.wedged = true;
						U_LOG_E(
						    "#1394: weave thread unresponsive for 2 s and c->mutex is "
						    "held — abandoning the weave. The app keeps running; the "
						    "window will not update until the thread returns. Known "
						    "signature: the vendor weaver's own vkQueueSubmit lost "
						    "the Adreno GSL timestamp race (\"next client ts N must "
						    "be greater than current ts N\") and asserted, leaving a "
						    "fence that is waited on with no timeout "
						    "(LeiaInc/CNSDK#733).");
						*out_lock_released = true;
						return XRT_SUCCESS;
					}
				} else {
					os_mutex_lock(&c->mutex);
				}
			} else {
				xret = vk_dp_weave_and_present(c, /*is_repaint=*/false, zero_copy, zc_image_u64,
				                               zc_view_u64, zc_format, zc_width, zc_height, tgt_width,
				                               tgt_height, ftime, fp, &skip_frame);
			}
			if (skip_frame) {
				return XRT_SUCCESS;
			}
			if (xret != XRT_SUCCESS) {
				return xret;
			}

			// Only a REAL frame resets the quiet-gate. A repaint must not, or
			// repaints would pace off their own timestamps and free-run.
			{
				// #902: the app's own interval, for placing the repaint at
				// the MIDPOINT rather than merely "after it goes quiet".
				// Measured metronomic (CoV 3%), so a light EMA is safe here
				// — this is not the varying quantity the #206 lesson warns
				// about smoothing.
				const uint64_t now_af = os_monotonic_get_ns();
				if (c->repaint.last_app_frame_ns != 0) {
					const uint64_t d = now_af - c->repaint.last_app_frame_ns;
					if (d > 1000000ULL && d < 500000000ULL) {
						c->repaint.app_interval_ns =
						    c->repaint.app_interval_ns == 0
						        ? d
						        : (c->repaint.app_interval_ns * 7 + d) / 8;
					}
				}
				c->repaint.last_app_frame_ns = now_af;
			}
			u_repaint_gate_on_app_frame(&c->repaint.gate, c->repaint.last_app_frame_ns);
		}

	// #224 / ADR-027 P4: sideband-sync this client's zone state with the DP
	// — in zones frames this publishes the WISH the composite just resolved
	// (the queue submit + wait-idle above made its content GPU-complete);
	// in legacy frames the sticky submitted mask; the clear edge otherwise.
	vk_sync_zone_mask_to_dp(c);

	// Post-compose capture (#210) — captures the fully composed atlas
	// (projection + window-space + quads) the DP just received. Skipped
	// when intent is for projection-only (consumed earlier) or empty.
	vk_native_dispatch_capture(c, MCP_CAPTURE_MODE_POST_COMPOSE);

	// Composite-tap diagnostics (#833 debugging) — trigger-file dump of the
	// final target / weave snapshot / flattened 2D scratch.
	vk_native_dispatch_composite_tap(c);

	return XRT_SUCCESS;
}

/*!
 * #868 locking wrapper. Serialises the whole frame path against the repaint
 * replay, so the app's queue submits, the vendor weave and the present are
 * never concurrent with a repaint's.
 *
 * Clearing app_frame_in_progress here — under the lock, after the frame path
 * has returned — is what closes the submission window opened by layer_begin.
 * It is cleared unconditionally so an early return inside the frame path
 * cannot leak it and wedge the repaint loop off permanently.
 */
static xrt_result_t
vk_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	/*
	 * #1394: once the weave has been abandoned, never take c->mutex again.
	 *
	 * The abandon happens precisely because the weave thread is parked inside
	 * the vendor weaver holding that lock, so os_mutex_lock below would block
	 * forever — before any code that could notice. Short-circuiting here is
	 * what turns "xrEndFrame never returns and the app has to be force-stopped"
	 * into "the window stops updating and the app keeps running". Read without
	 * the lock, and only ever written by this same thread.
	 */
	if (vk_weave_blocked(c)) {
		/*
		 * Throttled so a log taken long after the wedge still says why the
		 * window is frozen — the one-shot U_LOG_E above may be far off the
		 * top of the buffer by then.
		 *
		 * U_LOG_W, not U_LOG_I, and that is measured rather than a style
		 * choice: the INFO version of this line did not appear in a device
		 * capture of a real wedge at all (the compositor's INFO is dropped
		 * from the frame path — docs/reference/debug-logging.md), so it
		 * failed the one job it has. One line per 5 s is lifecycle rate, not
		 * the per-frame WARN the logging rule forbids.
		 */
		static uint64_t s_blocked_logged_ns = 0;
		const uint64_t now_ns = os_monotonic_get_ns();
		if (s_blocked_logged_ns == 0 || now_ns - s_blocked_logged_ns > 5ULL * 1000 * 1000 * 1000) {
			s_blocked_logged_ns = now_ns;
			U_LOG_W(
			    "#1394: frame dropped — the weave thread is still parked and holds "
			    "c->mutex. The app is running normally; the window is frozen. "
			    "Throttled to one line per 5 s.");
		}
		c->repaint.app_frame_in_progress = false;
		c->repaint.app_submit_window = false;
		return XRT_SUCCESS;
	}

	bool lock_released = false;
#ifdef VK_MIDFRAME_FILL
	/*
	 * #1905 ask 2: the depth-1 bound. The previous frame's non-blocking weave
	 * must be served before this frame republishes layer_accum or re-renders
	 * the atlas it samples. Normally long done (returns at once); otherwise
	 * this is where the app waits — at most one frame ahead of the weave.
	 */
	const enum vk_async_drain drain = vk_async_handoff_drain(c, /*from_commit=*/true);
	if (drain == VK_ASYNC_DRAIN_WEDGED) {
		c->repaint.app_frame_in_progress = false;
		c->repaint.app_submit_window = false;
		return XRT_SUCCESS;
	}
	/*
	 * #2095 / ADR-055: the other half of the depth-1 bound. The drain above
	 * proves the previous serve's CPU work is done; under the GPU chain its
	 * GPU work (the DP sampling the atlas / crop scratch / backdrop on the
	 * runtime queue) may still be in flight, and this commit is about to
	 * rewrite every one of those single-buffered inputs. Wait that frame's
	 * fence here — before c->mutex, so a fill is not held off by a GPU wait;
	 * normally long retired. (On the LOCK_TAKEN arm the drain's trylock has
	 * already won c->mutex, so there the wait runs under it: that is the
	 * once-per-2-s abandon path, and the wait is bounded.) Folded into the
	 * #1962 drain: it is the same "this commit stood behind the previous
	 * weave" time, paid here now.
	 */
	{
		const uint64_t w = vk_weave_sync_wait_latest(c, "commit");
		if (w != 0) {
			c->hand_async.fb_last_drain_ns += w; // app thread: the #1962 scorer's input
		}
	}
	if (drain != VK_ASYNC_DRAIN_LOCK_TAKEN) {
		// #2356 TRACE: how long the commit stands behind c->mutex (a fill,
		// or anything else the weave thread holds it for).
		const uint64_t lk0 = os_monotonic_get_ns();
		os_mutex_lock(&c->mutex);
		const uint64_t lkd = os_monotonic_get_ns() - lk0;
		os_mutex_lock(&c->weave_hand.mutex);
		vk_ws_stamp_ema(&c->hand_async.commit_lock_ema_ns, lkd);
		os_mutex_unlock(&c->weave_hand.mutex);
	}
#else
	// #2095: same bound without the non-blocking hand-off (see above).
	(void)vk_weave_sync_wait_latest(c, "commit");
	os_mutex_lock(&c->mutex);
#endif
#ifdef VK_MIDFRAME_FILL
	// #1905: publish the app's privately accumulated frame under the lock —
	// the only place layer_accum is written on Android. Only the used layers
	// are copied (a handful, not XRT_MAX_LAYERS).
	c->layer_accum.data = c->layer_stage.data;
	c->layer_accum.layer_count = c->layer_stage.layer_count;
	if (c->layer_stage.layer_count > 0) {
		memcpy(c->layer_accum.layers, c->layer_stage.layers,
		       sizeof(c->layer_stage.layers[0]) * c->layer_stage.layer_count);
	}
#endif
	xrt_result_t xret = vk_compositor_layer_commit_locked(xc, sync_handle, &lock_released);
	c->repaint.app_frame_in_progress = false;
	c->repaint.app_submit_window = false;
	if (!lock_released) {
		os_mutex_unlock(&c->mutex);
	}

	return xret;
}

static xrt_result_t
vk_compositor_layer_commit_with_semaphore(struct xrt_compositor *xc,
                                           struct xrt_compositor_semaphore *xcsem,
                                           uint64_t value)
{
	return vk_compositor_layer_commit(xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID);
}

static void
vk_compositor_destroy(struct xrt_compositor *xc)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	struct vk_bundle *vk = &c->vk;

	U_LOG_I("Destroying VK native compositor");

	// #2671: join the visibility tracker before anything its callback touches
	// (the split, the DP, dp_swap_mutex). No lock is held here, so the join
	// cannot wait on one. Freed last: the segment manager and the split borrow it.
	u_window_visibility_stop(c->visibility);

	/*
	 * #1394: a wedged weave thread cannot be joined, and nothing below is
	 * safe while it lives.
	 *
	 * os_thread_helper_destroy joins, unbounded, and the thread it would join
	 * is parked in the vendor weaver's vkWaitForFences and never returns — so
	 * this is where the freeze reappears if it is not handled: it moves out of
	 * xrEndFrame and into xrDestroySession, where on Android it looks like the
	 * platform killing the process rather than the app exiting.
	 *
	 * Joining is not the only problem. That thread still holds c->mutex and
	 * still has live references to `c`, the display processor and the target,
	 * so destroying the mutex (UB — destroying a held mutex), the DP, the
	 * target or `c` itself would arm a use-after-free for the moment it wakes.
	 *
	 * So: signal it to stop (it will never see the flag) and LEAK it, along
	 * with everything it can still reach. One session's worth of compositor
	 * state, once, on a device that is already displaying a frozen window — a
	 * bounded, diagnosable leak against an unbounded hang. The MCP capture
	 * hook is process-global and points at `c`, so that one must still come
	 * out or a later capture would dereference the leaked object.
	 */
	if (vk_weave_blocked(c)) {
		U_LOG_W(
		    "#1394: the weave thread is still parked in the vendor weaver — NOT "
		    "joining it, and LEAKING the compositor, its display processor, its "
		    "target and c->mutex. Joining would hang xrDestroySession forever and "
		    "freeing them would arm a use-after-free. See LeiaInc/CNSDK#733.");
		U_LOG_W(
		    "#1394: on a desktop this also leaks the runtime-owned OS window — the "
		    "target/window destroy below is skipped, so it stays on screen showing its "
		    "last frame — and the display processor, so a later in-process "
		    "xrCreateSession builds a SECOND one alongside it. Restart the app to "
		    "clear both.");
		os_thread_helper_signal_stop(&c->repaint_thread);
		mcp_capture_uninstall();
		mcp_capture_fini(&c->mcp_capture);
		return;
	}

	// #868: stop the repaint loop FIRST. It touches the queue, the target and
	// the display processor, all of which are torn down below. Joining before
	// anything is released is what makes the rest of this function safe.
	os_thread_helper_destroy(&c->repaint_thread);

	// Uninstall MCP capture hook before any GPU resources go away — the
	// MCP thread can no longer post requests against us after this returns.
	mcp_capture_uninstall();
	mcp_capture_fini(&c->mcp_capture);

	vk->vkDeviceWaitIdle(vk->device);

	// Compose-under backdrop (#1073). The socket receiver behind it is
	// process-global and deliberately left running: one screen has one
	// background, and a producer is allowed to outlive any single session.
	comp_bg2d_teardown(&c->bg2d, vk);

	// Destroy HUD resources
	if (c->hud_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, c->hud_image, NULL);
	}
	if (c->hud_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, c->hud_memory, NULL);
	}
	u_hud_destroy(&c->hud);

	// Destroy window-space (HUD) alpha-blend pipeline + cached atlas FB
	for (uint32_t i = 0; i < COMP_VK_DEPOSIT_RING; i++) {
		if (c->atlas_ws_fb_ring[i] != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, c->atlas_ws_fb_ring[i], NULL);
			c->atlas_ws_fb_ring[i] = VK_NULL_HANDLE;
		}
		c->atlas_ws_fb_ring_view[i] = VK_NULL_HANDLE;
	}
	c->atlas_ws_fb = VK_NULL_HANDLE;
	vk_hud_blend_fini(&c->window_space_blend, vk);
	if (c->ws_linear_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, c->ws_linear_fb, NULL);
		c->ws_linear_fb = VK_NULL_HANDLE;
	}
	vk_hud_blend_fini(&c->window_space_blend_linear, vk);

	// #439 Phase 3 — masked composite pipelines + scratch images. (The active
	// zone mask is owned by the oxr handle, freed via zone_mask_destroy.)
	// #868: repaint-owned objects. The loop was joined at the top of destroy,
	// so nothing can still be recording or waiting on these.
	if (c->repaint_cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, c->repaint_cmd_pool, NULL);
		c->repaint_cmd_pool = VK_NULL_HANDLE;
	}
	if (c->repaint_fence != VK_NULL_HANDLE) {
		vk->vkDestroyFence(vk->device, c->repaint_fence, NULL);
		c->repaint_fence = VK_NULL_HANDLE;
	}
	// #2356: the commit-time stamp. Its pool's command buffer goes with it.
	if (c->ws_stamp.fence != VK_NULL_HANDLE) {
		vk->vkDestroyFence(vk->device, c->ws_stamp.fence, NULL);
		c->ws_stamp.fence = VK_NULL_HANDLE;
	}
	if (c->ws_stamp.pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, c->ws_stamp.pool, NULL);
		c->ws_stamp.pool = VK_NULL_HANDLE;
		c->ws_stamp.cmd = VK_NULL_HANDLE;
	}
	c->ws_stamp.in_flight = false;

	if (c->frame_fence != VK_NULL_HANDLE) {
		c->vk.vkDestroyFence(c->vk.device, c->frame_fence, NULL);
		c->frame_fence = VK_NULL_HANDLE;
	}
	// #2095: the ring — after the vkDeviceWaitIdle above, so no fence, semaphore
	// or parked command buffer in it is still pending.
	vk_weave_sync_ring_destroy(c);
	if (c->shared_submit_fence != VK_NULL_HANDLE) {
		c->vk.vkDestroyFence(c->vk.device, c->shared_submit_fence, NULL);
		c->shared_submit_fence = VK_NULL_HANDLE;
	}

	vk_release_local2d_state(c);

	// Destroy DP input crop image
	if (c->dp_input_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, c->dp_input_view, NULL);
	}
	if (c->dp_input_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, c->dp_input_image, NULL);
	}
	if (c->dp_input_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, c->dp_input_memory, NULL);
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #918 VK-1 — the split goes FIRST among the output-side objects.
	 *
	 * It owns a display processor that is still sampling the bridge's egress
	 * slots and writing the scanout swapchain's back buffer, so its own
	 * teardown order (quiesce the bridge, then the weaver, then the swapchain,
	 * then the device) has to complete before the renderer below frees the
	 * deposit those slots were copied FROM. The repaint thread was already
	 * joined at the top of this function, which is what makes that safe.
	 */
	comp_hub_d3d11_destroy(&c->split);

	/*
	 * VK-1b — the plane pass's own objects. The framebuffer is built over the
	 * deposit's imported image, so it must go before the renderer frees the
	 * deposit below; the command buffers are freed with their pool, and the
	 * device was drained by the repaint join plus the split teardown above.
	 */
	if (c->plane_bd_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, c->plane_bd_fb, NULL);
		c->plane_bd_fb = VK_NULL_HANDLE;
		c->plane_bd_fb_view = VK_NULL_HANDLE;
	}
	if (c->plane_l2d_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, c->plane_l2d_fb, NULL);
		c->plane_l2d_fb = VK_NULL_HANDLE;
		c->plane_l2d_fb_view = VK_NULL_HANDLE;
	}
	if (c->ws_cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, c->ws_cmd_pool, NULL);
		c->ws_cmd_pool = VK_NULL_HANDLE;
	}
	if (c->pq_cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, c->pq_cmd_pool, NULL);
		c->pq_cmd_pool = VK_NULL_HANDLE;
	}
	if (c->plane_cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, c->plane_cmd_pool, NULL);
		c->plane_cmd_pool = VK_NULL_HANDLE;
	}
#endif

	// Destroy display processor
	// #224 P4: withdraw this client's zone contribution from the vendor's
	// union before the DP goes away (clear-on-teardown edge).
	if (c->zone_published && c->display_processor != NULL) {
		xrt_display_processor_clear_local_zone_mask(c->display_processor);
		c->zone_published = false;
	}
#ifdef XRT_OS_WINDOWS
	// #2405: detach the own window's drag snap before any DP dies (the setter
	// waits out a snap in flight).
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_set_snap_provider(c->own_window, NULL, NULL);
	}
	// #2725: same for the texture target's reference-window snap.
	comp_tt_drag_snap_destroy(&c->tt.drag_snap);
#endif
#ifdef VK_NATIVE_HAVE_SEGMENTS
	// Multi-screen M2: the segment DPs go first (they share the DP pool). No
	// window hand-back at teardown: the primary DP goes too (hooks cleared).
	os_mutex_lock(&c->seg_pub_mutex);
	comp_vk_native_segments_set_hwnd_hooks(c->segments, NULL);
	comp_vk_native_segments_destroy(&c->segments);
	memset(&c->seg_pub, 0, sizeof(c->seg_pub));
	os_mutex_unlock(&c->seg_pub_mutex);
	free(c->seg_screens);
	c->seg_screens = NULL;
	free(c->seg_sys_info);
	c->seg_sys_info = NULL;
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	free(c->seg_wl_proj);
	c->seg_wl_proj = NULL;
	free(c->seg_wl_next);
	c->seg_wl_next = NULL;
#endif
#endif
	xrt_display_processor_destroy(&c->display_processor);

	// Destroy shared texture resources
	if (c->shared_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, c->shared_view, NULL);
	}
	if (c->shared_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, c->shared_image, NULL);
	}
	if (c->shared_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, c->shared_memory, NULL);
	}

	if (c->renderer != NULL) {
		comp_vk_native_renderer_destroy(&c->renderer);
	}
	comp_cursor_look_fini(&c->cursor_draw.look); // XR_DXR_cursor_depth v5 (empty unless requested)

	comp_vk_alpha_probe_destroy(&c->alpha_probe);

	if (c->target != NULL) {
		comp_vk_native_target_destroy(&c->target);
	}

#ifdef XRT_OS_WINDOWS
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_destroy(&c->own_window);
	}
#endif

#ifdef XRT_OS_MACOS
	if (c->macos_window != NULL) {
		comp_vk_native_window_macos_destroy(&c->macos_window);
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	if (c->xcb_window != NULL) {
		comp_vk_native_window_xcb_destroy(&c->xcb_window);
	}
#ifdef DXR_HAVE_WL_GEOM
	comp_vk_native_wl_move_sync_destroy(&c->wl_move_sync);
	if (c->wl_geom != NULL) {
		comp_vk_native_wl_geom_destroy(&c->wl_geom);
	}
#endif
	if (c->stamp_buffer != VK_NULL_HANDLE) {
		c->vk.vkDestroyBuffer(c->vk.device, c->stamp_buffer, NULL);
		c->stamp_buffer = VK_NULL_HANDLE;
	}
	if (c->stamp_memory != VK_NULL_HANDLE) {
		c->vk.vkFreeMemory(c->vk.device, c->stamp_memory, NULL);
		c->stamp_memory = VK_NULL_HANDLE;
		c->stamp_map = NULL;
	}
#ifdef DXR_HAVE_DIRECT_SCANOUT
	// After the target (swapchain) is gone — the backend owns the surface it
	// borrowed to it — release the display back to the X server.
	if (c->direct_window != NULL) {
		comp_vk_native_window_direct_destroy(&c->direct_window);
	}
#endif
#endif

	// Destroy command pool (we created it for the display processor factory)
	if (c->cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, c->cmd_pool, NULL);
	}
	vk_cursor_measure_destroy(c); // XR_DXR_cursor_depth v7 (nothing unless ever requested)

	// Note: we do NOT destroy the VkDevice — it belongs to the app.
	// vk_bundle cleanup is minimal (just mutexes).

	// #868: last, after the repaint thread has been joined above.
	os_cond_destroy(&c->weave_cond);
	os_mutex_destroy(&c->mutex);
	os_mutex_destroy(&c->cursor_measure_mutex);
	os_cond_destroy(&c->weave_hand.cond);
	os_mutex_destroy(&c->weave_hand.mutex);
	os_mutex_destroy(&c->wsync.mutex); // #2095: ring resources went with the device idle above
	os_mutex_destroy(&c->ws_dead.mutex);
	os_mutex_destroy(&c->ws_stamp.mutex); // #2356
#ifdef VK_NATIVE_HAVE_SEGMENTS
	os_mutex_destroy(&c->seg_pub_mutex);
#endif
#ifdef XRT_OS_WINDOWS
	os_mutex_destroy(&c->dp_swap_mutex);
	os_mutex_destroy(&c->tt.mutex);
	os_mutex_destroy(&c->hub_fill.life);
#endif
	u_eye_history_destroy(&c->eye_hist); // N6 Part 1 (#2144)

	// XR_DXR_depth_budget: the runner owns a mutex.
	comp_rear_budget_fini(&c->rear_budget);

	u_window_visibility_destroy(&c->visibility); // #2671: borrowed by nothing now
	free(c);
}

/*!
 * Sanity-check a display-processor's C vtable before the compositor trusts it.
 *
 * The DP is a plug-in-owned struct of function pointers. On Windows we have
 * observed (standalone VK + Leia SR) the DP's small heap block being reused by
 * the GPU driver's Vulkan shader compiler during pipeline creation, leaving the
 * vtable holding garbage (non-code) pointers — a subsequent call through it is a
 * hard ACCESS_VIOLATION. This validates that the load-bearing slots point into
 * committed, executable pages; NULL is left alone (it's a valid "unsupported"
 * sentinel that every xrt_display_processor_* wrapper already tolerates).
 *
 * Returns true if the vtable looks usable. On non-Windows this is a no-op
 * (returns true) — the failure mode is Windows-driver-specific.
 */
static bool
dp_vtable_looks_sane(struct xrt_display_processor *dp)
{
	if (dp == NULL) {
		return false;
	}
#ifdef XRT_OS_WINDOWS
	// Load-bearing slots the compositor calls. process_atlas + destroy are
	// mandatory; the rest are optional (may legitimately be NULL).
	void *fns[] = {
	    (void *)dp->process_atlas,        (void *)dp->destroy,
	    (void *)dp->get_display_pixel_info, (void *)dp->get_render_pass,
	    (void *)dp->get_display_dimensions, (void *)dp->set_eye_tracking_mode,
	};
	if (dp->process_atlas == NULL || dp->destroy == NULL) {
		return false; // mandatory slots
	}
	const DWORD exec = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
	for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
		if (fns[i] == NULL) {
			continue; // valid "unsupported" sentinel
		}
		MEMORY_BASIC_INFORMATION mbi;
		if (VirtualQuery(fns[i], &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT ||
		    (mbi.Protect & exec) == 0) {
			return false;
		}
	}
#endif
	return true;
}

#if defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
/*!
 * Manual override for the self-owned window position: DXR_WINDOW_POS="x,y"
 * (top-down desktop pixels), checked BEFORE the plug-in-reported display
 * position. For dev boxes and DPs with no real panel position — sim_display
 * reports (0, 0) = primary by convention. #715.
 */
static void
apply_window_pos_override(int32_t *left, int32_t *top)
{
	const char *e = getenv("DXR_WINDOW_POS");
	if (e == NULL || e[0] == '\0') {
		return;
	}
	int x = 0;
	int y = 0;
	if (sscanf(e, "%d,%d", &x, &y) == 2) {
		U_LOG_W("DXR_WINDOW_POS=%s overrides plug-in display position (%d, %d)", e, (int)*left, (int)*top);
		*left = (int32_t)x;
		*top = (int32_t)y;
	} else {
		U_LOG_W("DXR_WINDOW_POS='%s' malformed — expected 'x,y'; using plug-in display position", e);
	}
}
#endif


#ifdef XRT_OS_WINDOWS
/*!
 * #2725: the texture target's drag snap — the windowless DP's
 * snap_window_rect, on the reference window's thread. c->display_processor
 * never changes after the lazy create, and the snap is destroyed (detached
 * under its exclusive lock) before the DP is.
 */
static bool
vk_tt_drag_snap_cb(void *userdata,
                   int32_t origin_x,
                   int32_t origin_y,
                   int32_t target_x,
                   int32_t target_y,
                   int32_t *out_x,
                   int32_t *out_y)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)userdata;
	if (c == NULL || c->display_processor == NULL) {
		return false;
	}
	return xrt_display_processor_vk_snap_window_rect((struct xrt_display_processor_vk *)c->display_processor,
	                                                 origin_x, origin_y, target_x, target_y, out_x, out_y);
}

//! #2725: does the (Vulkan-variant) DP carry a snap_window_rect slot at all?
static bool
vk_dp_has_snap_slot(struct xrt_display_processor *dp)
{
	struct xrt_display_processor_vk *v = (struct xrt_display_processor_vk *)dp;
	if (v == NULL) {
		return false;
	}
	const char *slot_end = (const char *)&v->snap_window_rect + sizeof(v->snap_window_rect);
	return slot_end <= (const char *)v + v->base.struct_size && v->snap_window_rect != NULL;
}

/*!
 * ADR-060 §6 (#2721): the primary DP of a bound texture session, made
 * WINDOWLESS through the session screen's per-screen factory (window = NULL —
 * the factory the segment manager makes its per-screen DPs with). Kept only
 * when the plug-in hints windowless phase for that screen AND the DP itself
 * declares XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN (the authority) — the
 * one rule, comp_dp_make_windowless_vk. Decided once per session; c->cmd_pool
 * exists and the caller holds the runtime-owned queue swap.
 */
static bool
vk_tt_make_windowless_dp(struct comp_vk_native_compositor *c)
{
	const struct xrt_dp_registry_entry *e = c->tt.entry;
	struct xrt_display_processor *dp = NULL;
	const char *why = NULL;
	xrt_result_t ret = XRT_SUCCESS;
	if (!comp_dp_make_windowless_vk(e, &c->vk, (void *)(uintptr_t)c->cmd_pool, (int32_t)VK_FORMAT_B8G8R8A8_UNORM,
	                                &dp, &why, &ret)) {
		if (strcmp(why, COMP_DP_WINDOWLESS_NO_FACTORY) == 0) {
			U_LOG_W(
			    "ADR-060: texture target bound, but the session screen's plug-in has no per-screen Vulkan "
			    "factory");
		} else if (strcmp(why, COMP_DP_WINDOWLESS_NO_HINT) == 0) {
			U_LOG_W(
			    "ADR-060: '%s' does not hint windowless phase for this screen — no windowless texture DP",
			    e->plugin_id);
		} else if (strcmp(why, COMP_DP_WINDOWLESS_REFUSED) == 0) {
			U_LOG_W("ADR-060: windowless texture DP refused by '%s' (error %d)", e->plugin_id, (int)ret);
		} else {
			U_LOG_W("ADR-060: '%s' Vulkan DP does not declare PHASE_FROM_PRESENT_ORIGIN — destroyed",
			        e->plugin_id);
		}
		return false;
	}
	c->display_processor = dp;
	c->tt.windowless = true;
	c->tt.panel_left = e->screen_left;
	c->tt.panel_top = e->screen_top;
	U_LOG_W(
	    "ADR-060: texture target bound — WINDOWLESS primary Vulkan DP from '%s' (screen at %d,%d %ux%u), phased "
	    "from the target's present origin; the reference window %p is read, never handed to the vendor",
	    e->plugin_id, e->screen_left, e->screen_top, e->pixel_width, e->pixel_height, c->tt.frame.ref);
	// #2725: frames are woven for where the target IS and presented by the
	// app later, so a drag must keep the window on the weave's phase lattice.
	// Only a DP with the slot is armed: any other leaves the window free.
	if (vk_dp_has_snap_slot(dp)) {
		c->tt.drag_snap = comp_tt_drag_snap_create(c->tt.frame.ref, c->tt.frame.x, c->tt.frame.y,
		                                           vk_tt_drag_snap_cb, c, "vk");
	} else {
		U_LOG_W(
		    "ADR-060 (#2725, vk): the windowless Vulkan DP has no snap_window_rect slot — drags of the "
		    "reference window are not phase-snapped");
	}
	return true;
}
#endif

/*!
 * Create the session's VULKAN display processor on the app device.
 *
 * Extracted from @ref comp_vk_native_compositor_create so it has TWO callers
 * (#918 VK-1, #1178): the session create, and the split's retire — a session
 * that gives the scanout adapter back has to build the Vulkan weaver it
 * originally skipped. One function means the recovery cannot drift from the
 * create.
 *
 * Failure to create the weaver is NOT fatal (the session runs unwoven, exactly
 * as before); only failing to create the command pool it needs is.
 */
static xrt_result_t
vk_make_dp_vk(struct comp_vk_native_compositor *c,
              void *dp_factory_vk,
              uint32_t queue_family_index,
              uint32_t queue_index,
              bool transparent_background)
{
	// Create display processor via factory FIRST — the SR weaver creates
	// its own VkSwapchain on the HWND, so we must not also create one.
	c->dp_factory_available = dp_factory_vk != NULL;
	if (dp_factory_vk != NULL) {
		xrt_dp_factory_vk_fn_t factory = (xrt_dp_factory_vk_fn_t)dp_factory_vk;

		// Create command pool for display processor (SR weaver needs it)
		VkCommandPoolCreateInfo pool_ci = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		    .queueFamilyIndex = c->queue_family_index,
		};
		VkResult pool_ret = c->vk.vkCreateCommandPool(c->vk.device, &pool_ci, NULL, &c->cmd_pool);
		if (pool_ret != VK_SUCCESS) {
			U_LOG_E("Failed to create command pool for display processor: %d", pool_ret);
			return XRT_ERROR_VULKAN;
		}

		// Window handed to the DP → the SR weaver. It is NOT for swapchain
		// creation (the Linux/Vulkan weaver makes none — it renders into our
		// framebuffer); it is the weaver's window-GEOMETRY input for
		// getDrawRegions() — the per-view interlacing draw-regions AND the
		// window-anchored eye-tracked steering. Passing NULL selects the srSDK's
		// windowless/display-scoped path (constructedWithoutWindow=true), which
		// weaves for the DEFAULT viewpoint with no window geometry (#778: view
		// swap on Linux). The working srSDK vulkan_weaving_linux example passes
		// the real X11 window here, which is why it tracks. So on desktop-Linux
		// pass the XCB window XID (populated for BOTH the self-created/hosted and
		// the app-provided/handle window via c->xcb_handle above). macOS keeps
		// NULL — its weave is the IOSurface shared-surface path, no window.
		void *dp_window_handle = NULL;
#ifdef XRT_OS_WINDOWS
		dp_window_handle = c->hwnd;
#elif defined(XRT_OS_LINUX_DESKTOP)
#ifdef XRT_HAVE_WAYLAND
		if (c->use_wayland) {
			/*
			 * Wayland: windowless BY CONSTRUCTION, never whatever XID happens
			 * to be in xcb_handle (an app that chained both bindings leaves
			 * one there, and the Wayland one wins — a weaver scoped to that X
			 * window would anchor to a surface we do not present). A weaver
			 * constructed with window = 0 always weaves; it is confined to
			 * this surface's own swapchain image, with the canvas as its
			 * viewport/scissor (vk_dp_canvas_rect), and its phase comes from
			 * set_present_origin (vk_update_present_origin), fed from the
			 * compositor's window-geometry service.
			 */
			dp_window_handle = NULL;
#ifdef DXR_HAVE_WL_GEOM
			const char *geom = "the window-geometry service";
#else
			const char *geom = "nothing (built without D-Bus: display-scoped)";
#endif
			U_LOG_W(
			    "VK DP factory: Wayland surface — windowless weaver (window = 0), confined to this "
			    "surface's swapchain; phase via set_present_origin from %s",
			    geom);
		} else
#endif
		{
			dp_window_handle = (void *)(uintptr_t)c->xcb_handle.window;
			U_LOG_W(
			    "VK DP factory: passing X11 window XID 0x%lx to the weaver (0 = windowless/display-scoped)",
			    (unsigned long)c->xcb_handle.window);
		}
#endif
		/*
		 * #868: resolve the runtime-owned queue BEFORE the display processor
		 * is created — the DP captures whichever queue it is shown here, once,
		 * and never re-reads it.
		 */
		/*
		 * Belt and braces: refuse a "runtime-owned" queue that is actually the
		 * APP's. Defaulting these to 0 instead of -1 once made them name
		 * family 0 / queue 0 under vulkan_enable1 — the app's own queue — and
		 * the repaint lost the device submitting to it. An identity check costs
		 * nothing and makes that unrepeatable.
		 */
		if (c->repaint_queue_family == (int32_t)queue_family_index &&
		    c->repaint_queue_index == (int32_t)queue_index) {
			U_LOG_W(
			    "#868: refusing repaint queue (family %d index %d) — that is the APP's "
			    "own queue, not a runtime-owned one",
			    c->repaint_queue_family, c->repaint_queue_index);
			c->repaint_queue_family = -1;
			c->repaint_queue_index = -1;
		}
		if (c->repaint_queue_family >= 0 && c->repaint_queue_index >= 0) {
			c->vk.vkGetDeviceQueue(c->vk.device, (uint32_t)c->repaint_queue_family,
			                       (uint32_t)c->repaint_queue_index, &c->repaint_queue);
		}

		/*
		 * #868: hand the display processor the RUNTIME-OWNED queue, not the
		 * app's.
		 *
		 * NOT TRUE FOR EVERY DP — see the note at the end of this comment. The
		 * desktop SR weaver reads vk->main_queue->queue ONCE, here at creation,
		 * and captures it internally for its own submits — the
		 * correction-texture upload, which vkQueueSubmit()s and waits from
		 * inside weave(). weave() is called from the repaint thread too, so
		 * with the app's queue captured, the SDK submits to the APP's queue off
		 * the app's thread. A VkQueue is externally synchronised, so that is
		 * undefined behaviour, and it is what validation reports as
		 * "UNASSIGNED-Threading-MultipleThreads-Write". Confirmed by handle:
		 * the queue named in the error is the app's, never the repaint one.
		 *
		 * The runtime's own submits already moved to the repaint queue, but
		 * that never covered the SDK's internal ones. Since the capture happens
		 * exactly once and reads this pointer, pointing it at the runtime queue
		 * across the factory call moves every weaver-internal submit onto a
		 * queue only the runtime touches, serialised by c->mutex.
		 *
		 * Safe: both queues live in the SAME family, so images need no
		 * queue-family ownership transfer, and the weaver vkQueueWaitIdle()s
		 * its own queue before returning, which CPU-orders those uploads ahead
		 * of whichever queue we later submit the recorded weave on.
		 *
		 * Android CNSDK DP: up to CNSDK 0.10.75 this swap did NOT move its
		 * submits — leia_interlacer_vulkan_initialize took no queue, and
		 * CRendererVulkan::Init picked vkGetDeviceQueue(device, family, 0),
		 * the APP's queue on a two-queue device, live on every weave pass.
		 * Since 0.10.78 (initialize_with_queue, leia-plugin#361 /
		 * runtime#2084) the DP captures the queue it is shown here — this
		 * one — and #2012 is settled: the vendor weave runs on
		 * c->repaint_queue. That is the queue the host-wait path's narrow
		 * post-weave drain idles, and the queue the #2095 / ADR-055 chain's
		 * set_weave_sync semaphores are waited and signalled on.
		 *
		 * The app frame keeps submitting on the APP's queue deliberately — that
		 * is what orders the compositor's work after the app's own rendering
		 * into the swapchain images it just released. Moving the app path to
		 * the runtime queue would silently drop that ordering.
		 *
		 * Restored immediately; the repaint thread does not exist yet.
		 */
		VkQueue saved_main_queue = c->vk.main_queue->queue;
		if (c->repaint_queue != VK_NULL_HANDLE) {
			c->vk.main_queue->queue = c->repaint_queue;
			U_LOG_W(
			    "#868: creating the display processor against the runtime-owned queue %p "
			    "(app queue %p stays the app frame's)",
			    (void *)c->repaint_queue, (void *)saved_main_queue);
		}
		c->dp_create_attempted = true;
		xrt_result_t dp_ret = XRT_SUCCESS;
		bool made_windowless = false;
#ifdef XRT_OS_WINDOWS
		// ADR-060 §6 (#2721): a bound texture session tries a windowless DP
		// first (on the same runtime-owned queue as the factory DP below).
		if (vk_tt_bound(c)) {
			made_windowless = vk_tt_make_windowless_dp(c);
			if (!made_windowless) {
				c->tt.anchor_fallback = c->hwnd != NULL;
				U_LOG_W(c->tt.anchor_fallback
				            ? "ADR-060: texture target cannot phase windowless — the windowHandle "
				              "anchor carries "
				              "the weave (SPEC_VERSION 8 path); the rect still defines the canvas"
				            : "ADR-060: texture target cannot phase windowless and no windowHandle was "
				              "given — "
				              "weaving display-scoped (no window phase)");
			}
		}
#endif
		if (!made_windowless) {
			dp_ret = factory(&c->vk, (void *)(uintptr_t)c->cmd_pool, dp_window_handle,
			                 (int32_t)VK_FORMAT_B8G8R8A8_UNORM, &c->display_processor);
		}
		c->vk.main_queue->queue = saved_main_queue;
		// #1484: a fresh DP's colour state is unknown; the weave sites assert it.
		c->dp_atlas_encoding_latched = -1;
		c->pq_dp_asked = NULL; // #2340: nor been asked about PQ
		if (dp_ret != XRT_SUCCESS) {
			U_LOG_W("VK display processor factory failed (error %d), continuing without", (int)dp_ret);
			c->display_processor = NULL;
		} else {
			U_LOG_W("VK display processor created via factory");
			// Weave scope, once — see the D3D11 leg. VK output is a window.
			// The scope slot lives on the VK VARIANT (the base vtable is
			// embedded by value, so it cannot grow — ADR-020).
			(void)u_weave_scope_report(xrt_display_processor_vk_get_weave_scope(
			                               (struct xrt_display_processor_vk *)c->display_processor),
			                           "VK", /* panel_scoped */ false);
			c->dp_tolerates_resample = xrt_display_processor_vk_tolerates_resample(
			    (struct xrt_display_processor_vk *)c->display_processor);
			c->dp_caps_mode_index = (c->xdev != NULL && c->xdev->hmd != NULL)
			                            ? c->xdev->hmd->active_rendering_mode_index
			                            : UINT32_MAX;
			c->dp_caps_mode_gen = u_device_rendering_modes_generation(c->xdev);
		}
	} else {
		U_LOG_W("No VK display processor factory provided");
	}

	// Forward transparent_background to the display processor (#573 —
	// chroma-key-free). Safe no-op if the DP lacks the slot (sim_display) or
	// display_processor is NULL.
	//
	// client_presents=false — DELIBERATELY; #904's true was reverted after a
	// hardware eyeball. The de-occlusion band (pixels where SOME but not all
	// views are transparent — the parallax fringe around 3D content) cannot
	// come from DWM live blending: the SR weaver destroys per-pixel alpha and
	// the alpha-gate reconstructs only the binary all-views-transparent mask.
	// The band is either the DP's compose-under-bg (~1-frame bake — the
	// product spec: live desktop in the holes, bake only in the band) or it
	// is BLACK. #904 disabled the compose calling it wasted work; the dwm
	// saving partly bought black de-occlusions. WGC cost is attacked via
	// capture throttling instead. client_presents=true remains correct for
	// true client-side presents (#551 IPC) and bandless content.
#ifdef XRT_OS_WINDOWS
	// #2671: a DP created while the window is hidden starts at 2D (the
	// visibility callback could not reach a DP that did not exist yet).
	if (c->display_processor != NULL && vk_window_hidden(c) && !c->hw3d_request_pending) {
		(void)xrt_display_processor_request_display_mode(c->display_processor, false);
	}
#endif
	if (c->display_processor != NULL && c->hw3d_request_pending) {
		c->hw3d_request_pending = false;
		const bool ok = xrt_display_processor_request_display_mode(
		    c->display_processor, c->hw3d_request_value && !c->seg_primary_uncovered && !vk_window_hidden(c));
		U_LOG_W("HW3D_DBG vk_native: applied deferred enable_3d=%d after DP create -> %d",
		        (int)c->hw3d_request_value, (int)ok);
	}
	if (c->display_processor != NULL) {
		vk_lazy_transparency_setup(c, transparent_background);
		// #2708: also on the DComp bridge's CPU-readback route — the DP still
		// composes the desktop capture under the atlas (the de-occlusion band
		// needs desktop pixels before the weave), exactly as on D3D11.
		bool client_presents = false;
#ifdef XRT_OS_WINDOWS
		// ADR-060: a windowless texture DP is told the app presents the woven
		// texture itself, as the D3D11 / D3D12 tiers tell theirs.
		client_presents = c->tt.windowless;
#endif
		xrt_display_processor_vk_set_transparent_background(
		    (struct xrt_display_processor_vk *)c->display_processor, transparent_background, client_presents);

		// #613 / #68 — tell the DP whether the app self-presents only the canvas
		// (shared-texture apps) vs the full target (handle apps). Gates the
		// compose-under-bg desktop-UV remap skip for `_texture` zones frames so
		// the captured desktop isn't magnified. Set once here; safe no-op if the
		// DP lacks the slot (sim_display / older plug-in).
		xrt_display_processor_vk_set_shared_texture_present(
		    (struct xrt_display_processor_vk *)c->display_processor, c->has_shared_texture);
	}

	return XRT_SUCCESS;
}


/*!
 * Create the session's VULKAN present target (VkSwapchainKHR) on the app device.
 *
 * Two callers, for the reason @ref vk_make_dp_vk has two: the session create and
 * the #918 split's retire.
 */
/*!
 * #902: does this physical device advertise VK_GOOGLE_display_timing?
 *
 * The app creates the VkDevice, and Vulkan offers no way to read back which
 * extensions were enabled on it — which is why vk_init_from_given takes a
 * boolean per extension rather than discovering them. The runtime lists this
 * one in the optional set it hands the app (oxr_vulkan.c), filtered against
 * driver support, so "the device advertises it" is the honest proxy for "the
 * app enabled it" on this path.
 *
 * Enumerated straight off the physical device: no VkDevice needed, and the
 * instance-level entry point is always resolvable.
 */
static bool
comp_vk_physical_device_has_display_timing(PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                                           VkInstance instance,
                                           VkPhysicalDevice physical_device)
{
	if (get_instance_proc_addr == NULL || instance == VK_NULL_HANDLE ||
	    physical_device == VK_NULL_HANDLE) {
		return false;
	}
	PFN_vkEnumerateDeviceExtensionProperties enumerate =
	    (PFN_vkEnumerateDeviceExtensionProperties)get_instance_proc_addr(
	        instance, "vkEnumerateDeviceExtensionProperties");
	if (enumerate == NULL) {
		return false;
	}
	uint32_t count = 0;
	if (enumerate(physical_device, NULL, &count, NULL) != VK_SUCCESS || count == 0) {
		return false;
	}
	VkExtensionProperties *props = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, count);
	if (props == NULL) {
		return false;
	}
	bool found = false;
	if (enumerate(physical_device, NULL, &count, props) == VK_SUCCESS) {
		for (uint32_t i = 0; i < count; i++) {
			if (strcmp(props[i].extensionName, "VK_GOOGLE_display_timing") == 0) {
				found = true;
				break;
			}
		}
	}
	free(props);
	return found;
}

static xrt_result_t
vk_make_target_vk(struct comp_vk_native_compositor *c, void *hwnd, bool transparent_background)
{
	// Create output target (VkSwapchainKHR) for presentation.
	// The compositor owns the swapchain — the weaver (display processor)
	// records interlacing commands into a caller-provided command buffer +
	// framebuffer via setCommandBuffer / setOutputFrameBuffer. It does NOT
	// create its own swapchain. The HWND passed to CreateVulkanWeaver is
	// used only for monitor detection and draw-region calculation.
	if (hwnd != NULL

#ifdef XRT_OS_WINDOWS
	    || c->owns_window
#endif
#ifdef XRT_OS_MACOS
	    || c->owns_window
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	    || c->owns_window
#endif
	) {
		xrt_result_t xret;
#ifdef DXR_HAVE_DIRECT_SCANOUT
		if (c->direct_window != NULL) {
			// Direct scanout: the backend already built the display-plane
			// surface — hand it straight to the target (no hwnd).
			xret = comp_vk_native_target_create_from_surface(
			    c, comp_vk_native_window_direct_get_surface(c->direct_window), c->settings.preferred.width,
			    c->settings.preferred.height, &c->target);
		} else
#endif
		{
			void *target_hwnd = hwnd;
			bool target_is_wayland = false;
#ifdef XRT_OS_WINDOWS
			if (target_hwnd == NULL)
				target_hwnd = c->hwnd;
#endif
#ifdef XRT_OS_LINUX_DESKTOP
			if (target_hwnd == NULL && c->xcb_window != NULL)
				target_hwnd = &c->xcb_handle;
#endif
#ifdef XRT_HAVE_WAYLAND
			if (c->use_wayland) {
				target_hwnd = &c->wayland_handle;
				target_is_wayland = true;
			}
#endif
			xret = comp_vk_native_target_create(c, target_hwnd, target_is_wayland,
			                                    c->settings.preferred.width, c->settings.preferred.height,
			                                    transparent_background, &c->target);
		}
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to create VK target");
			return xret;
		}
		// Seed the display period measured above — the two detection blocks
		// run before the target exists, so seeding there was dead code and
		// left period_hint_ns at 0 (no #867 lookahead, and the #912 pacing
		// governor gated itself off entirely: period 0 reads as "unknown").
		if (c->display_refresh_rate > 0.0f) {
			comp_vk_native_target_set_display_period(c->target,
			                                         (uint64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate));
		}
	} else {
		c->target = NULL;
		U_LOG_I("No VK target — offscreen shared texture mode");
	}

	return XRT_SUCCESS;
}

#ifdef XRT_OS_WINDOWS
/*!
 * #918 VK-1 (#1178) — give the scanout adapter back and move the weave home for
 * the rest of the session.
 *
 * Two triggers, both routed here so there is ONE recovery and not two:
 *   - Stage A2 could not wire the transport (cold: nothing has presented yet);
 *   - a frame arrived carrying a layer this rung's transport cannot move
 *     (`layers_unsupported`) — Local2D, a 2D-under backdrop, or a Tier-3
 *     authored zone mask. VK-2 transports those and deletes this trigger.
 *
 * Order matters. The split's own teardown destroys the D3D11 weaver BEFORE its
 * device and before the DXGI swapchain it was writing into, because the vendor
 * bind key is (hwnd, device) — a weaver left alive here would make the Vulkan
 * create below the SECOND weaver on this HWND and be refused silently. Only then
 * is the Vulkan half rebuilt, on the app device, by exactly the functions the
 * session create would have used.
 *
 * The caller must hold `c->mutex` (or be in create, before any other thread
 * exists). Deliberately never takes it here: the layer_commit trigger already
 * holds it.
 *
 * A failure to rebuild the Vulkan weaver is logged at ERROR, not WARN — a
 * session that weaves nowhere must not have to be INFERRED from an absent line.
 */


static void
vk_split_retire_locked(struct comp_vk_native_compositor *c, const char *why, const char *short_reason)
{
	if (c->split == NULL) {
		return;
	}

	// Deferred compose wait: the outstanding frame's compose GPU-waits a slot
	// release on the hub's consumer fence. Retire it while the hub (which
	// queued that signal) is still alive, before the fence is unbound below.
	if (c->renderer != NULL) {
		comp_vk_native_renderer_finish_deferred(c->renderer);
	}
	// #2671: the visibility callback reaches c->split under dp_swap_mutex.
	// DXR_HUB_FILL: and the fill reaches it under hub_fill.life (no c->mutex),
	// so a running fill finishes before the hub is freed.
	os_mutex_lock(&c->dp_swap_mutex);
	os_mutex_lock(&c->hub_fill.life);
	InterlockedExchange(&c->hub_fill.on, 0);
	comp_hub_d3d11_retire(&c->split, why, short_reason);
	os_mutex_unlock(&c->hub_fill.life);
	os_mutex_unlock(&c->dp_swap_mutex);
	c->split_off_reason = short_reason;
	// #2317 P2a: the hub (and the consumer fence it owned) is gone; nothing
	// more is owed. Safe: every submit that waited on it has completed (the
	// per-frame draw-fence wait, or the deferred frame retired above), and the
	// retire runs under c->mutex.
	if (c->renderer != NULL) {
		(void)comp_vk_deposit_bind_consumer_fence(comp_vk_native_renderer_get_deposit(c->renderer), NULL);
	}

	/*
	 * VK-1b — the plane framebuffer is built over the deposit plane's imported
	 * image and is only ever used by the split's plane pass. Drop it here, in
	 * the ONE recovery path, so the app-device flatten below goes back to its
	 * private scratch and no stale framebuffer can outlive the transport that
	 * gave it its attachment. `comp_hub_d3d11_retire` has already quiesced the
	 * bridge, so nothing is still reading it.
	 */
	if (c->plane_bd_fb != VK_NULL_HANDLE) {
		c->vk.vkDestroyFramebuffer(c->vk.device, c->plane_bd_fb, NULL);
		c->plane_bd_fb = VK_NULL_HANDLE;
		c->plane_bd_fb_view = VK_NULL_HANDLE;
	}
	if (c->plane_l2d_fb != VK_NULL_HANDLE) {
		c->vk.vkDestroyFramebuffer(c->vk.device, c->plane_l2d_fb, NULL);
		c->plane_l2d_fb = VK_NULL_HANDLE;
		c->plane_l2d_fb_view = VK_NULL_HANDLE;
	}
	c->plane_region_w = 0;
	c->plane_region_h = 0;

	(void)vk_make_dp_vk(c, c->dp_factory_vk_saved, c->queue_family_index, c->queue_index_saved,
	                    c->transparent_background_saved);
	if (c->display_processor == NULL) {
		U_LOG_E(
		    "#918: no display processor on the app device either, after retiring the split — this "
		    "session will not weave");
	}
	if (vk_make_target_vk(c, c->app_hwnd_saved, c->transparent_background_saved) != XRT_SUCCESS) {
		U_LOG_E("#918: could not rebuild the VK target on the app device after retiring the split");
	}
}
#endif


/*
 *
 * Exported functions
 *
 */

#ifdef XRT_OS_WINDOWS
/*!
 * #2671: the window's visibility changed (tracker thread, at most a few Hz,
 * transitions only). Takes dp_swap_mutex like the app-thread request entry
 * point (vk_dp_request_display_mode) — it guards the primary DP against the
 * Amendment-2 swap, and the split's retire takes it too — and never c->mutex,
 * which a wedged weave can hold for good (#1394). Hidden: the lens wish is 2D;
 * visible: the session's own choice comes back (never a forced 3D).
 */
static void
vk_visibility_changed(void *userdata, bool hidden)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)userdata;
	os_mutex_lock(&c->dp_swap_mutex);
	c->window_hidden = hidden;
	if (hidden) {
		// A published zone wish is withheld from now on (vk_sync_zone_mask_to_dp).
		InterlockedExchange(&c->zone_reeval_owed, 1);
	}
	if (c->display_processor != NULL) {
		// Seen again: the session's mode first, always. A published zone wish
		// then re-sends its own verdict on the next (from-scratch) publish; a
		// publish the DP accepted but never evaluated must not leave the lens 2D.
		(void)xrt_display_processor_request_display_mode(
		    c->display_processor, c->session_wants_3d && !c->seg_primary_uncovered && !hidden);
	} else if (c->split != NULL) {
		comp_hub_d3d11_set_window_hidden(c->split, hidden);
	}
	// No DP yet and no split: the lazy create reads window_hidden.
	os_mutex_unlock(&c->dp_swap_mutex);
}
#endif

xrt_result_t
comp_vk_native_compositor_create(struct xrt_device *xdev,
                                 void *hwnd,
                                 bool window_is_wayland,
                                 void *vk_instance,
                                 void *vk_physical_device,
                                 void *vk_device,
                                 uint32_t queue_family_index,
                                 uint32_t queue_index,
                                 int32_t runtime_queue_family,
                                 int32_t runtime_queue_index,
                                 void *dp_factory_vk,
                                 void *dp_factory_d3d11,
                                 void *shared_texture_handle,
                                 bool transparent_background,
                                 int32_t display_screen_left,
                                 int32_t display_screen_top,
                                 bool app_timeline_semaphores,
                                 bool app_keyed_mutex,
                                 bool app_created_device,
                                 const struct comp_texture_target_info *texture_target,
                                 struct xrt_compositor_native **out_xc)
{
	if (vk_device == NULL) {
		U_LOG_E("VkDevice is null");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	(void)window_is_wayland; // consumed only in the XRT_HAVE_WAYLAND Linux path
#ifndef XRT_OS_WINDOWS
	(void)texture_target; // ADR-060 texture target binding: Windows only
#endif

	U_LOG_I("Creating VK native compositor");

	struct comp_vk_native_compositor *c = U_TYPED_CALLOC(struct comp_vk_native_compositor);
	if (c == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	c->xdev = xdev;
	// #1484: calloc gives 0, which is a VALID encoding (ENCODED). -1 = never
	// declared, so the first weave always declares.
	c->dp_atlas_encoding_latched = -1;
	c->queue_family_index = queue_family_index;
	c->repaint_queue = VK_NULL_HANDLE;
	c->repaint_queue_family = runtime_queue_family;
	c->repaint_queue_index = runtime_queue_index;
	c->shared_texture_handle = shared_texture_handle;
	// VK-0 (#1178): only the deposit reads this. Deliberately NOT forwarded to
	// vk_init_from_given below — that call keeps saying `timeline_semaphore_enabled
	// = false`, which is the runtime declaring what IT uses the bundle for, and
	// changing it would move behaviour on the flag-off path.
	c->app_timeline_semaphores = app_timeline_semaphores;
	c->app_keyed_mutex = app_keyed_mutex;
	c->hardware_display_3d = true;
#ifdef XRT_OS_LINUX_DESKTOP
	u_display_mode_hold_init(&c->display_mode_hold, true); // sessions begin 3D
#endif

	// #868: before ANY path that can reach vk_compositor_destroy — it both
	// joins the repaint thread and destroys this mutex, so they must be valid
	// even on the earliest create failure. os_thread_helper_init only prepares
	// the handle; the loop is started later, once the target exists.
	os_mutex_init(&c->mutex);
	os_mutex_init(&c->cursor_measure_mutex); // XR_DXR_cursor_depth v7 result (leaf)
	os_cond_init(&c->weave_cond);
	// #1394: the hand-off handshake runs on its own leaf lock — see weave_hand.mutex.
	os_mutex_init(&c->weave_hand.mutex);
	os_cond_init(&c->weave_hand.cond);
	// #2095: the weave-sync ring's leaf lock — see vk_weave_sync_ring.
	os_mutex_init(&c->wsync.mutex);
	os_mutex_init(&c->ws_dead.mutex); // #1782
	os_mutex_init(&c->ws_stamp.mutex); // #2356
#ifdef VK_NATIVE_HAVE_SEGMENTS
	os_mutex_init(&c->seg_pub_mutex); // multi-screen M3
#if defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	c->seg_wl_logged_result = -1; // nothing placed or refused yet
	c->seg_wl_logged_monitor = UINT32_MAX;
#endif
#endif
#ifdef XRT_OS_WINDOWS
	os_mutex_init(&c->dp_swap_mutex); // ADR-047 Amendment 2
	os_mutex_init(&c->tt.mutex);      // ADR-060 texture target slots (#2721)
	os_mutex_init(&c->hub_fill.life); // DXR_HUB_FILL: c->split lifetime vs the fill
#endif
	u_eye_history_init(&c->eye_hist); // N6 Part 1 (#2144)
	os_thread_helper_init(&c->repaint_thread);

	// XR_DXR_depth_budget: the policy exists from the first frame so that a
	// locate arriving before any preview reads a real CLIPPED_NO_SOURCE rather
	// than an uninitialised struct. Same reason as the mutex above: it must be
	// valid on every path that can reach vk_compositor_destroy.
	comp_rear_budget_init(&c->rear_budget, "vk");

	// Initialize vk_bundle from the app's existing VkDevice
	VkResult vk_ret = vk_init_from_given(&c->vk, vkGetInstanceProcAddr, (VkInstance)vk_instance,
	                                     (VkPhysicalDevice)vk_physical_device, (VkDevice)vk_device,
	                                     queue_family_index, queue_index,
	                                     false, // external_fence_fd_enabled
	                                     false, // external_semaphore_fd_enabled
	                                     false, // timeline_semaphore_enabled
	                                     false, // image_format_list_enabled
	                                     false, // debug_utils_enabled
	                                     // #902: display_timing_enabled. The runtime lists
	                                     // VK_GOOGLE_display_timing in the optional set it hands
	                                     // the app (oxr_vulkan.c), filtered against driver
	                                     // support — so on a device that advertises it, the app's
	                                     // device has it. Adopted devices never run
	                                     // build_device_extensions, so nothing else would ever
	                                     // set this and the Android vblank grid would stay dark
	                                     // on hardware that supports it.
	                                     comp_vk_physical_device_has_display_timing(
	                                         vkGetInstanceProcAddr, (VkInstance)vk_instance,
	                                         (VkPhysicalDevice)vk_physical_device),
	                                     U_LOGGING_INFO);
	if (vk_ret != VK_SUCCESS) {
		U_LOG_E("Failed to initialize vk_bundle from app device: %d", vk_ret);
		free(c);
		return XRT_ERROR_VULKAN;
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #918 VK-1 (#1178) — the render adapter's LUID, resolved once.
	 *
	 * Feeds two things: the output-device split's gate (is the panel scanned
	 * out by a DIFFERENT adapter than the one this VkDevice lives on?) and the
	 * canonical `weave placement:` line further down, which is emitted whatever
	 * the answer turns out to be.
	 */
	if (c->vk.vkGetPhysicalDeviceProperties2 != NULL) {
		VkPhysicalDeviceIDProperties pdidp = {
		    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
		};
		VkPhysicalDeviceProperties2 pdp2 = {
		    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		    .pNext = &pdidp,
		};
		c->vk.vkGetPhysicalDeviceProperties2(c->vk.physical_device, &pdp2);
		if (pdidp.deviceLUIDValid == VK_TRUE) {
			memcpy(&c->render_packed_luid, pdidp.deviceLUID, sizeof(c->render_packed_luid));
		}
	}
	/*
	 * Until VK-1 this path took ADR-037 §3 rung 2 unconditionally and said so
	 * with `reason=api_unsupported` — an honest NO while no Vulkan split
	 * existed. One does now, so the answer is no longer a constant and the
	 * placement line moved below Stage A, where the real one is known.
	 */
	c->split_off_reason = COMP_SPLIT_REASON_API_UNSUPPORTED;
#endif

#ifdef XRT_OS_MACOS
	// Import shared IOSurface if provided
	if (shared_texture_handle != NULL) {
		if (!import_shared_iosurface(c, shared_texture_handle)) {
			U_LOG_E("Failed to import shared IOSurface");
			free(c);
			return XRT_ERROR_VULKAN;
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	// Import shared D3D11 texture if provided
	if (shared_texture_handle != NULL) {
		if (!import_shared_d3d11_texture(c, shared_texture_handle)) {
			U_LOG_E("Failed to import shared D3D11 texture");
			free(c);
			return XRT_ERROR_VULKAN;
		}
	}

	// ADR-060 (#2721): latch the texture target binding before anything reads
	// the window geometry (refresh rate, DP create). Only a shared-texture
	// session can be bound (oxr validated it).
	if (texture_target != NULL && texture_target->bound && c->has_shared_texture) {
		c->tt.frame.bound = true;
		c->tt.frame.ref = texture_target->reference_window;
		c->tt.frame.x = texture_target->x;
		c->tt.frame.y = texture_target->y;
		c->tt.frame.w = texture_target->w;
		c->tt.frame.h = texture_target->h;
		c->tt.entry = (const struct xrt_dp_registry_entry *)texture_target->windowless_dp_entry;
		U_LOG_W("ADR-060: texture target binding (vk) — reference window %p, initial rect (%d,%d %ux%u)%s",
		        texture_target->reference_window, texture_target->x, texture_target->y, texture_target->w,
		        texture_target->h, hwnd != NULL ? ", windowHandle kept as the fallback anchor" : "");
	}

	// Handle window
	if (hwnd != NULL) {
		c->hwnd = hwnd;
		U_LOG_I("Using app-provided window handle: %p", hwnd);
	} else if (shared_texture_handle != NULL) {
		c->hwnd = NULL;
		U_LOG_I("Offscreen mode — no window (shared texture handle: %p)", shared_texture_handle);
	} else {
		uint32_t win_w = xdev->hmd->screens[0].w_pixels;
		uint32_t win_h = xdev->hmd->screens[0].h_pixels;
		if (win_w == 0 || win_h == 0) {
			win_w = 1920;
			win_h = 1080;
		}
		U_LOG_I("Creating self-owned window (%ux%u)", win_w, win_h);
		xrt_result_t xret = comp_d3d11_window_create(
		    win_w, win_h, display_screen_left, display_screen_top, &c->own_window);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to create self-owned window");
			free(c);
			return xret;
		}
		c->hwnd = comp_d3d11_window_get_hwnd(c->own_window);
		c->owns_window = true;
		U_LOG_I("Created self-owned window: %p", c->hwnd);
	}
#endif

#ifdef XRT_OS_MACOS
	// Handle window on macOS
	if (hwnd != NULL) {
		// hwnd is an NSView* from cocoa_window_binding
		xrt_result_t xret = comp_vk_native_window_macos_setup_external(
		    hwnd, transparent_background, &c->macos_window);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to set up external view for VK native");
			free(c);
			return xret;
		}
		c->owns_window = false;
		U_LOG_I("Using app-provided NSView for VK native compositor");
	} else if (shared_texture_handle != NULL) {
		c->macos_window = NULL;
		U_LOG_I("Offscreen mode — no window (shared texture)");
	} else {
		uint32_t win_w = xdev->hmd->screens[0].w_pixels;
		uint32_t win_h = xdev->hmd->screens[0].h_pixels;
		if (win_w == 0 || win_h == 0) {
			win_w = 1920;
			win_h = 1080;
		}
		// Open on the 3D panel at the plug-in-reported position (as the
		// Windows arm does), with the DXR_WINDOW_POS env override winning. #715.
		int32_t win_left = display_screen_left;
		int32_t win_top = display_screen_top;
		apply_window_pos_override(&win_left, &win_top);
		U_LOG_I("Creating self-owned macOS window (%ux%u at %d,%d)", win_w, win_h, win_left, win_top);
		xrt_result_t xret = comp_vk_native_window_macos_create(
		    win_w, win_h, win_left, win_top, transparent_background, &c->macos_window);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to create self-owned macOS window");
			free(c);
			return xret;
		}
		c->owns_window = true;
	}
	// Set hwnd to the CAMetalLayer for target creation
	if (c->macos_window != NULL) {
		hwnd = comp_vk_native_window_macos_get_layer(c->macos_window);
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	// hwnd is a struct comp_vk_native_xlib_handle* when the app supplied its
	// own X11 window via XR_DXR_xlib_window_binding (handle class, Phase 3);
	// NULL for hosted (runtime self-creates an XCB window, Phase 1).
#ifdef XRT_HAVE_WAYLAND
	if (window_is_wayland && hwnd != NULL) {
		// App-provided Wayland surface (XR_DXR_wayland_surface_binding, WS3b):
		// the target builds a VkWaylandSurfaceKHR from the pair directly — no
		// XCB window, no xdg-shell (the app owns the surface lifecycle).
		const struct comp_vk_native_wayland_handle *wl =
		    (const struct comp_vk_native_wayland_handle *)hwnd;
		c->wayland_handle = *wl;
		c->use_wayland = true;
		c->xcb_window = NULL;
		c->owns_window = false;
		// Spec v2: the app may have declared its surface size + output refresh
		// (XrWaylandSurfaceGeometryDXR). Seed the live value from it so the very
		// first swapchain is already the app's size.
		c->wl_declared_width = wl->width;
		c->wl_declared_height = wl->height;
		U_LOG_I("Using app-provided Wayland surface (XR_DXR_wayland_surface_binding)");
		if (wl->width > 0 && wl->height > 0) {
			U_LOG_W("Wayland surface geometry declared by the app: %ux%u @ %u mHz", wl->width, wl->height,
			        wl->refresh_mhz);
		} else {
			U_LOG_W(
			    "Wayland surface geometry NOT declared (no XrWaylandSurfaceGeometryDXR) — "
			    "sizing the swapchain to the panel, which on Wayland RESIZES the surface to "
			    "the panel. Chain the struct to run windowed.");
		}
#ifdef DXR_HAVE_WL_GEOM
		// Windowed weaving (#817): absolute window position via the
		// compositor's geometry service. NULL / no-data → display-scoped.
		c->wl_geom = comp_vk_native_wl_geom_create();
		// #1748: move-synchronised re-weave — on whenever the extension
		// supports it. DXR_WL_MOVE_SYNC=0 keeps the drag-lattice path.
		{
			const char *ms_env = getenv("DXR_WL_MOVE_SYNC");
			const bool ms_off = ms_env != NULL && ms_env[0] == '0';
			if (ms_off) {
				U_LOG_W("wl_move_sync: DXR_WL_MOVE_SYNC=0 - move sync off, the drag lattice applies");
			} else if (c->wl_geom != NULL) {
				// The tag first: once the extension accepts, it expects
				// tagged commits from this process.
				c->wl_move_sync = comp_vk_native_wl_move_sync_create(wl->display, wl->surface);
				enum comp_vk_native_wl_move_sync_reply r = COMP_VK_NATIVE_WL_MOVE_SYNC_UNSUPPORTED;
				if (c->wl_move_sync != NULL) {
					r = comp_vk_native_wl_geom_enable_move_sync(c->wl_geom);
				}
				if (r == COMP_VK_NATIVE_WL_MOVE_SYNC_UNSUPPORTED) {
					comp_vk_native_wl_move_sync_destroy(&c->wl_move_sync);
				}
				U_LOG_W("wl_move_sync: move-synchronised re-weave %s (#1748)",
				        r == COMP_VK_NATIVE_WL_MOVE_SYNC_ACCEPTED
				            ? "ON - no drag lattice, no drop snap"
				            : (r == COMP_VK_NATIVE_WL_MOVE_SYNC_UNREACHABLE
				                   ? "pending - registers when the window-geometry extension appears"
				                   : "UNAVAILABLE - the drag lattice applies"));
			}
		}
#endif
	} else
#endif
	    if (hwnd != NULL) {
		const struct comp_vk_native_xlib_handle *xlib =
		    (const struct comp_vk_native_xlib_handle *)hwnd;
		// Convert the Xlib display to its XCB connection (libX11-xcb) and
		// hand the target the same comp_vk_native_xcb_handle the hosted path
		// uses — the surface / metrics / resize plumbing downstream is shared.
		xrt_result_t xret = comp_vk_native_window_xcb_wrap_app_window(
		    xlib->display, xlib->window, &c->xcb_handle);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to derive XCB connection from app-provided Xlib display");
			free(c);
			return xret;
		}
		c->xcb_window = NULL;
		c->owns_window = false;
		hwnd = &c->xcb_handle;
		U_LOG_I("Using app-provided X11 window 0x%lx (XR_DXR_xlib_window_binding)",
		        xlib->window);
	} else if (shared_texture_handle != NULL) {
		c->xcb_window = NULL;
		U_LOG_I("Offscreen mode — no window (shared texture)");
		hwnd = NULL;
	} else {
		uint32_t win_w = xdev->hmd->screens[0].w_pixels;
		uint32_t win_h = xdev->hmd->screens[0].h_pixels;
		if (win_w == 0 || win_h == 0) {
			win_w = 1920;
			win_h = 1080;
		}

#ifdef DXR_HAVE_DIRECT_SCANOUT
		// Opt-in direct scanout (ST-5539): fullscreen-only, reclaims the ~44%
		// Xorg+compositor presentation cost. Acquire the 3D-panel connector and
		// scan out to it directly. Any failure (exts absent, no leasable
		// connector) leaves direct_window NULL → fall through to XCB below, so
		// the default path is untouched.
		const char *ds_env = getenv("DXR_LINUX_DIRECT_SCANOUT");
		if (ds_env != NULL && ds_env[0] == '1') {
			xrt_result_t dret = comp_vk_native_window_direct_create(
			    &c->vk, display_screen_left, display_screen_top, &c->direct_window);
			if (dret == XRT_SUCCESS) {
				c->owns_window = true;
				// hwnd stays NULL; the target is built from the backend's
				// display-plane surface after settings init.
				U_LOG_W("Direct-scanout present path active (bypassing Xorg/compositor)");
			} else {
				U_LOG_W("DXR_LINUX_DIRECT_SCANOUT set but direct scanout "
				        "unavailable (%d) — falling back to XCB present",
				        (int)dret);
			}
		}
		if (c->direct_window == NULL)
#endif
		{
			// Open on the 3D panel at the plug-in-reported position (as the
			// Windows arm does), with the DXR_WINDOW_POS env override winning. #715.
			int32_t win_left = display_screen_left;
			int32_t win_top = display_screen_top;
			apply_window_pos_override(&win_left, &win_top);
			U_LOG_I("Creating self-owned XCB window (%ux%u at %d,%d)", win_w, win_h, win_left,
			        win_top);
			// No VK_KHR_xcb_surface on the app's instance means the target will
			// present through the Xlib fallback: a hosted Windows app under a
			// translation layer, which already owns its own X11 top-level.
			// Present as a child of that window rather than a second top-level
			// (#2322).
			const bool adopt_own_window = !comp_vk_native_target_instance_has_xcb_surface(c);
			xrt_result_t xret = comp_vk_native_window_xcb_create(
			    win_w, win_h, win_left, win_top, transparent_background, adopt_own_window, &c->xcb_window);
			if (xret != XRT_SUCCESS) {
				U_LOG_E("Failed to create self-owned XCB window");
				free(c);
				return xret;
			}
			c->owns_window = true;
			// Hand the connection + window id to the target via the type-erased
			// hwnd. c->xcb_handle lives in the compositor, so the connection the
			// surface borrows stays valid for the target's lifetime.
			comp_vk_native_window_xcb_get_handle(c->xcb_window, &c->xcb_handle);
			hwnd = &c->xcb_handle;
		}
	}
#endif

	// Initialize settings
	memset(&c->settings, 0, sizeof(c->settings));
	c->settings.preferred.width = xdev->hmd->screens[0].w_pixels;
	c->settings.preferred.height = xdev->hmd->screens[0].h_pixels;
	if (c->settings.preferred.width == 0 || c->settings.preferred.height == 0) {
		c->settings.preferred.width = 1920;
		c->settings.preferred.height = 1080;
	}
	c->settings.nominal_frame_interval_ns = xdev->hmd->screens[0].nominal_frame_interval_ns;
	if (c->settings.nominal_frame_interval_ns == 0) {
		c->settings.nominal_frame_interval_ns = (1000 * 1000 * 1000) / 60;
	}

#ifdef XRT_OS_WINDOWS
	// Unless the window has no size yet: a minimized (or not yet sized) window
	// reports an empty client rect, and a 0x0 atlas fails xrCreateSession
	// outright. Keep the display-sized default above, as the macOS and Linux
	// branches below already do; begin_frame's window-follow adopts the real
	// size on the first frame it has one (it skips empty client rects).
	if (c->hwnd != NULL) {
		RECT rect;
		if (GetClientRect((HWND)c->hwnd, &rect)) {
			const int32_t cw = (int32_t)(rect.right - rect.left);
			const int32_t ch = (int32_t)(rect.bottom - rect.top);
			const uint32_t fw = c->settings.preferred.width;
			const uint32_t fh = c->settings.preferred.height;
			const enum u_tiling_window_size_source src =
			    u_tiling_pick_window_size(cw, ch, IsIconic((HWND)c->hwnd) != FALSE, fw, fh,
			                              &c->settings.preferred.width, &c->settings.preferred.height);
			if (src != U_TILING_WINDOW_SIZE_CLIENT) {
				U_LOG_W("VK: bound window %p has no usable size at create (%s, client %dx%d) — "
				        "creating at the pre-window default %ux%u (the display) instead of 0x0; "
				        "the real size is adopted on the first frame it has one",
				        c->hwnd, u_tiling_window_size_source_str(src), cw, ch, fw, fh);
			}
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	/*
	 * #918 VK-1 (#1178) — STAGE A1 of the output-device split.
	 *
	 * Here, and not at the D3D legs' position, because of a Vulkan-specific
	 * ordering fact: this compositor's display processor and target are created
	 * far below, and the display processor takes the HWND. The decision has to
	 * be made before that, or the session ends up with a Vulkan weaver bound to
	 * a window the split would then have to evict — and one weaver per HWND is
	 * a hard rule, not a preference.
	 *
	 * So A1 decides and takes the HWND (out device, the plug-in's D3D11 weaver
	 * per ADR-037 §3a, the scanout-adapter swapchain); A2, once the renderer's
	 * deposit exists, wires the transport. Everything here is best-effort: on
	 * ANY failure the reason is logged once and the session runs the stock
	 * single-device Vulkan path it always did.
	 */
	{
		struct comp_hub_d3d11_info si = {
		    .xdev = xdev,
		    .hwnd = c->hwnd,
		    .dp_factory_d3d11 = dp_factory_d3d11,
		    .has_shared_texture = c->has_shared_texture,
		    .transparent_background = transparent_background,
		    .app_timeline_semaphores = app_timeline_semaphores,
		    // #2317 P2a: this caller honours the DIRECT release contract.
		    .ring_direct = true,
		    // #2317 P2c: ...and its plane twin: the plane pass signals the
		    // deposit timeline before the handoff and waits out the hub's last
		    // plane read (vk_split_stage_planes).
		    .ring_direct_planes = true,
		    // ...and takes DIRECT by default on one adapter, as the D3D12
		    // reroute has since #2518. The opt-in waited for a single-dGPU
		    // desktop to run VK fence-mode DIRECT, which #2371 accepted
		    // (2026-11-02); re-checked on an RTX 3080 at 8K (Media Player Pro,
		    // panels up, 60 fps, km=0): the staged ring's copies took ~43 % of
		    // the copy engine and ~6 % without them.
		    // DXR_HUB_INGRESS=xbridge still forces the bridge.
		    .ring_direct_default = true,
		    .render_packed_luid = c->render_packed_luid,
		    .display_screen_left = display_screen_left,
		    .display_screen_top = display_screen_top,
		    .preferred_width = c->settings.preferred.width,
		    .preferred_height = c->settings.preferred.height,
		};
		comp_hub_d3d11_stage_a(&si, &c->split, &c->split_off_reason);
	}
	/*
	 * What a RETIRE needs to rebuild the Vulkan half this session may never
	 * create. Saved unconditionally: a retire can fire on any frame, from a
	 * call site that has none of `comp_vk_native_compositor_create`'s locals.
	 */
	c->dp_factory_vk_saved = dp_factory_vk;
	c->transparent_background_saved = transparent_background;
	c->queue_index_saved = queue_index;
	c->app_hwnd_saved = hwnd;

	/*
	 * #918 — ONE canonical weave-placement line per session, ALWAYS emitted,
	 * in addition to (never instead of) Stage A's own detail lines.
	 *
	 * Without it a hybrid box paying a cross-adapter present produced a Vulkan
	 * log byte-identical to a single-adapter box that pays nothing. The
	 * formatting lives in aux_d3d so this line is one string across all five
	 * compositors. Costs one QueryDisplayConfig per session.
	 *
	 * A later RETIRE emits its own `weave placement: CHANGED …` correction, so
	 * the LAST such line in a log is always the truth.
	 */
	{
		const uint32_t pw = (xdev != NULL && xdev->hmd != NULL) ? xdev->hmd->screens[0].w_pixels : 0;
		const uint32_t ph = (xdev != NULL && xdev->hmd != NULL) ? xdev->hmd->screens[0].h_pixels : 0;
		d3d_log_weave_placement(c->render_packed_luid, display_screen_left, display_screen_top, pw, ph,
		                        c->split != NULL, c->split_off_reason);
	}
#endif

#ifdef XRT_OS_MACOS
	if (c->macos_window != NULL) {
		uint32_t mac_w = 0, mac_h = 0;
		comp_vk_native_window_macos_get_dimensions(c->macos_window, &mac_w, &mac_h);
		if (mac_w > 0 && mac_h > 0) {
			c->settings.preferred.width = mac_w;
			c->settings.preferred.height = mac_h;
		}
	}
	// Shared IOSurface dimensions take priority (import_shared_iosurface set them,
	// but settings init above may have overwritten with screen logical dimensions)
	if (c->has_shared_texture && shared_texture_handle != NULL) {
		IOSurfaceRef surface = (IOSurfaceRef)shared_texture_handle;
		c->settings.preferred.width = (uint32_t)IOSurfaceGetWidth(surface);
		c->settings.preferred.height = (uint32_t)IOSurfaceGetHeight(surface);
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
#ifdef DXR_HAVE_DIRECT_SCANOUT
	if (c->direct_window != NULL) {
		// Direct scanout: dimensions are the connector's fixed native mode.
		uint32_t dw = 0, dh = 0;
		comp_vk_native_window_direct_get_dimensions(c->direct_window, &dw, &dh);
		if (dw > 0 && dh > 0) {
			c->settings.preferred.width = dw;
			c->settings.preferred.height = dh;
		}
	} else
#endif
	    if (c->xcb_window != NULL) {
		uint32_t xw = 0, xh = 0;
		comp_vk_native_window_xcb_get_dimensions(c->xcb_window, &xw, &xh);
		if (xw > 0 && xh > 0) {
			c->settings.preferred.width = xw;
			c->settings.preferred.height = xh;
		}
	} else if (!c->owns_window && c->xcb_handle.connection != NULL) {
		// App-provided window (XR_DXR_xlib_window_binding) — no helper
		// tracking ConfigureNotify, so query the live size directly.
		uint32_t xw = 0, xh = 0;
		if (comp_vk_native_window_xcb_query_geometry(&c->xcb_handle, &xw, &xh) &&
		    xw > 0 && xh > 0) {
			c->settings.preferred.width = xw;
			c->settings.preferred.height = xh;
		}
	}
#ifdef XRT_HAVE_WAYLAND
	// App-provided Wayland surface: there is nothing to query. The WSI reports
	// currentExtent == UINT32_MAX and the buffer we attach DEFINES the surface,
	// so falling through to the panel size does not mis-size the window — it
	// resizes it. The app's declared geometry (spec v2) is the only source.
	if (c->use_wayland && c->wl_declared_width > 0 && c->wl_declared_height > 0) {
		c->settings.preferred.width = c->wl_declared_width;
		c->settings.preferred.height = c->wl_declared_height;
	}
#endif
#endif

	// Default refresh rate, replaced with the monitor's CURRENT mode where we
	// can read it. A hardcoded 60 hands the display processor a frame period
	// 2–4× too long on a high-refresh panel (2.75× on 165 Hz; a 120/144/240 Hz
	// Odyssey held each #868 interlace pattern for several refreshes) — Windows
	// via EnumDisplaySettings, desktop Linux via RandR.
	c->display_refresh_rate = 60.0f;
#ifdef XRT_OS_WINDOWS
	{
		const float hz = comp_display_refresh_hz_win(vk_geometry_hwnd(c)); // ADR-060: bound = the reference
		if (hz > 0.0f) {
			c->display_refresh_rate = hz;
		}
		U_LOG_W("Display refresh rate: %.2f Hz (frame period %.2f ms)", c->display_refresh_rate,
		        1000.0 / c->display_refresh_rate);
		// The target does not exist yet at this point in create — the period
		// is seeded into it right after target creation below.
	}
#endif
#ifdef XRT_OS_LINUX_DESKTOP
	{
		// Works for both the self-owned hosted window and an app-provided
		// xlib/xcb window; either populates an xcb_handle. (Direct-scanout is
		// its connector's fixed native mode — a follow-up, not this windowed
		// path.)
		struct comp_vk_native_xcb_handle refresh_handle = c->xcb_handle;
		if (refresh_handle.connection == NULL && c->xcb_window != NULL) {
			comp_vk_native_window_xcb_get_handle(c->xcb_window, &refresh_handle);
		}
#ifdef XRT_HAVE_WAYLAND
		// Wayland has no XCB connection, so the RandR query above cannot run and
		// the rate stayed at the hardcoded 60 with no diagnostic. The app reads
		// wl_output.mode and hands it over with its surface geometry (spec v2).
		if (c->use_wayland && c->wayland_handle.refresh_mhz > 0) {
			c->display_refresh_rate = (float)c->wayland_handle.refresh_mhz / 1000.0f;
			U_LOG_W(
			    "Display refresh rate: %.2f Hz (frame period %.2f ms) — from the app's "
			    "XrWaylandSurfaceGeometryDXR",
			    c->display_refresh_rate, 1000.0 / c->display_refresh_rate);
		} else if (c->use_wayland) {
			U_LOG_W(
			    "Display refresh rate: %.2f Hz (frame period %.2f ms) — DEFAULT; the app declared "
			    "no wl_output refresh and Wayland has no XCB connection for the RandR query",
			    c->display_refresh_rate, 1000.0 / c->display_refresh_rate);
		}
#endif
		if (refresh_handle.connection != NULL) {
			float hz = 0.0f;
			if (comp_vk_native_window_xcb_query_refresh_hz(&refresh_handle, &hz) && hz > 0.0f) {
				c->display_refresh_rate = hz;
			}
			U_LOG_W("Display refresh rate: %.2f Hz (frame period %.2f ms)", c->display_refresh_rate,
			        1000.0 / c->display_refresh_rate);
			// Seeded into the target right after target creation below.
		}
	}
#endif


	/*
	 * Create display processor via factory FIRST — the SR weaver creates its
	 * own VkSwapchain on the HWND, so we must not also create one.
	 * See vk_make_dp_vk.
	 *
	 * #918 VK-1: skipped entirely when Stage A1 activated the split. The
	 * session's weaver is then the D3D11 one the plug-in already handed us on
	 * the scanout adapter, and creating a SECOND weaver on this HWND would be
	 * refused — silently — by the vendor SDK's (hwnd, device) bind key.
	 */
#ifdef XRT_OS_WINDOWS
	if (c->split == NULL)
#endif
	{
		xrt_result_t dp_ret2 =
		    vk_make_dp_vk(c, dp_factory_vk, queue_family_index, queue_index, transparent_background);
		if (dp_ret2 != XRT_SUCCESS) {
			vk_compositor_destroy(&c->base.base);
			return dp_ret2;
		}
	}

	/*
	 * Create output target (VkSwapchainKHR) for presentation. See
	 * vk_make_target_vk.
	 *
	 * #918 VK-1: skipped under the split — the present lives on the scanout
	 * adapter now, in a DXGI swapchain Stage A1 already created on this same
	 * HWND. Two swapchains of different flavours on one window is not a
	 * thing to have.
	 */
#ifdef XRT_OS_WINDOWS
	if (c->split == NULL)
#endif
	{
		xrt_result_t tgt_ret = vk_make_target_vk(c, hwnd, transparent_background);
		if (tgt_ret != XRT_SUCCESS) {
			vk_compositor_destroy(&c->base.base);
			return tgt_ret;
		}
	}

	// Guard: target/swapchain creation above can trigger GPU-driver Vulkan
	// shader-compiler heap churn that, on some configs (Windows + Leia SR),
	// reuses the display-processor's heap block and corrupts its vtable. A
	// call through a garbage vtable slot (e.g. get_display_pixel_info
	// below) is a hard crash. Validate here and degrade to passthrough
	// (no weaving) instead of crashing. This runs BEFORE the repaint thread
	// starts: the thread reads c->display_processor, so clearing it after
	// the start would race the thread. Do NOT call the DP's destroy — that
	// pointer may itself be garbage; leak the corrupt object on this path.
	if (c->display_processor != NULL && !dp_vtable_looks_sane(c->display_processor)) {
		U_LOG_E("VK display processor vtable corrupt after target creation — "
		        "disabling DP (output will not be woven). Likely a plug-in built "
		        "against a different runtime ABI major (ADR-020), or a driver "
		        "heap-reuse collision.");
		c->display_processor = NULL;
		c->dp_atlas_encoding_latched = -1; // #1484
		c->pq_dp_asked = NULL;             // #2340
	}

	/*
	 * #868: the repaint loop, ON by default (DXR_WEAVE_REPAINT=0 disables),
	 * matching D3D11 and D3D12. Only meaningful with a window target.
 *
 * MUST come after target creation: the display-processor factory runs
 * before it, so at the refresh-rate probe further up c->target is still
 * NULL and the guard below would silently skip the start.
	 */
	{
		/*
		 * Why the repaint needs MORE than the env var on VK.
		 *
		 * vk->main_queue->queue is the APP's queue. A VkQueue is "externally
		 * synchronised", which means the APPLICATION must serialise access —
		 * and the app submits its own scene rendering on its own thread,
		 * outside any OpenXR call and outside any lock the runtime controls.
		 * c->mutex serialises the compositor's own two callers and cannot
		 * cover the app's submits, so a bare repaint thread racing them is
		 * unsafe by construction. Validation confirms it:
		 *
		 *   vkQueueSubmit(): THREADING ERROR : object of type VkQueue is
		 *   simultaneously used in current thread A and thread B
		 *
		 * and the result is VK_ERROR_DEVICE_LOST (-4), after which the app
		 * fails every frame. Measured on cube_zones_vk_win: zero validation
		 * errors with the loop off, five distinct classes with it on.
		 *
		 * D3D11 had the same race on the app's immediate context and WAS
		 * fixable, because ID3D10Multithread::Enter/Leave takes a lock the
		 * DRIVER enforces for every caller including the app. Vulkan exposes
		 * no such lock — so the runtime supplies safety one of two ways
		 * (#902, docs/roadmap/vk-late-weave-queue-serialization.md):
		 *
		 *   tier 1 — a queue the runtime owns exclusively (reserved at
		 *            xrCreateVulkanDeviceKHR when the graphics family has a
		 *            spare queue; NVIDIA);
		 *   tier 2 — the SAME queue as the app, made safe by the injected
		 *            VK_LAYER_DXR_queue_lock, which is the D3D11 driver lock
		 *            recreated at the loader level: every vkQueue* call from
		 *            every in-process caller (app engine, repaint thread,
		 *            vendor DP internals) takes a per-queue mutex INSIDE the
		 *            call (single-graphics-queue GPUs: Intel iGPUs, AMD).
		 *
		 * The loop is gated on actually having one of the two, not merely on
		 * the env var.
		 */
		// #1252: settings chain (env > per-user > machine) — the Control
		// Panel's Compatibility mode turns this off. Same parse as before.
		char rp_buf[64];
		const char *e = u_setting_get_raw("DXR_WEAVE_REPAINT", rp_buf, sizeof(rp_buf), NULL);
		c->repaint.enabled = (e != NULL && e[0] == '0') ? 0 : 1;

		/*
		 * #1196: single weave thread. Default ON where the thread-affine DP
		 * is proven (Android, in-process Leia CNSDK); opt-in elsewhere so a
		 * shipping desktop VK path does not change thread ownership without
		 * having been validated there. Env wins; on Android an app cannot
		 * set env for the in-process runtime, so the same knob is accepted as
		 * a sysprop for `adb shell setprop` — the kill switch has to be
		 * reachable on the device that exhibits the bug.
		 */
		bool single_explicit = false; // DXR_WEAVE_SINGLE_THREAD / sysprop was set
		{
#ifdef XRT_OS_ANDROID
			int single = 1;
#else
			int single = 0;
#endif
			/*
			 * #1261: auto-enable single ownership when the slot partition
			 * will engage on an IN-PROCESS tier. The measured A/B (VK
			 * pinned, D=3): dual-thread ticks 122-161/s with 8-18 ms
			 * intervals and fills 18-21; single-thread ticks 176-205/s at
			 * 3.4-4.4 ms, fills +30%, slips and cadence jitter halved, and
			 * the APP's own weave rate went UP — the mutex convoy between
			 * the app-thread weave and the fill loop is a large piece of
			 * that tier's starvation, with no observed downside. Scoped
			 * tightly: never on the split/bridge path (verified four-for-
			 * four under legacy ownership — do not change a passing
			 * config), and only when the throttle can actually engage here
			 * (bring-up override present; keep this condition in sync with
			 * the tier gate if in-process tiers are ever marked supported).
			 * The explicit env below still wins in both directions.
			 */
			bool split_active = false;
#ifdef XRT_OS_WINDOWS
			split_active = (c->split != NULL);
#endif
			if (u_app_partition_divisor() >= 2 && !split_active &&
			    u_app_partition_any_tier()) {
				single = 1;
				U_LOG_W("#1261: slot partition on an in-process tier — single "
				        "weave-thread ownership auto-enabled (measured: removes "
				        "the app/fill mutex convoy; DXR_WEAVE_SINGLE_THREAD=0 "
				        "overrides)");
			}
			const char *se = getenv("DXR_WEAVE_SINGLE_THREAD");
			if (se != NULL && se[0] != '\0') {
				single = (se[0] == '0') ? 0 : 1;
				single_explicit = true;
			}
#ifdef XRT_OS_ANDROID
			else {
				char sp[PROP_VALUE_MAX] = {0};
				if (__system_property_get("debug.dxr.weave_single_thread", sp) > 0 &&
				    sp[0] != '\0') {
					single = (sp[0] == '0') ? 0 : 1;
					single_explicit = true;
				}
			}
#endif
			// Logged below, once the #2393 enable1 rule has had its say.
			c->weave_hand.enabled = single;
#ifdef VK_MIDFRAME_FILL
			// #1905: resolve (and log, once) the duty + park knobs at
			// startup rather than on the repaint thread's first tick. The
			// switch itself needs the #902 marker — resolved below.
			(void)dxr_midframe_fill_duty();
			(void)dxr_midframe_fill_park();
#endif
		}

		/*
		 * #902: tier selection. DXR_VK_QUEUE_MODE:
		 *   auto (default) — dedicated runtime queue where the driver gave
		 *                    one (tier 1); else shared-queue serialized by
		 *                    VK_LAYER_DXR_queue_lock (tier 2); else repaint
		 *                    off, pacing only (tier 3).
		 *   queue — tier 1 only (no layer use).
		 *   layer — force tier 2 even when a runtime queue exists, so the
		 *           layer path is testable on multi-queue GPUs.
		 *   off   — no layer injection (oxr_vulkan.c) and no repaint.
		 */
		const char *qm = getenv("DXR_VK_QUEUE_MODE");
		bool mode_layer_ok = (qm == NULL) || (strcmp(qm, "auto") == 0) || (strcmp(qm, "layer") == 0);
		if (qm != NULL && strcmp(qm, "off") == 0) {
			c->repaint.enabled = 0;
		}
		if (qm != NULL && strcmp(qm, "layer") == 0 && c->repaint_queue != VK_NULL_HANDLE) {
			U_LOG_W("#902: DXR_VK_QUEUE_MODE=layer — ignoring the runtime-owned queue (test "
			        "override, forcing the shared-queue tier)");
			c->repaint_queue = VK_NULL_HANDLE;
		}

		/*
		 * #902 marker handshake: is the queue-lock layer live in THIS
		 * device's chain? The repaint may only share the app's queue when
		 * the layer actually serializes it — resolve the layer's marker
		 * entry point rather than assume the injection worked.
		 */
		bool layer_live = c->vk.vkGetDeviceProcAddr != NULL &&
		                  c->vk.vkGetDeviceProcAddr(c->vk.device, U_VK_QL_MARKER_FN) != NULL;
		/*
		 * #886: and HOW it got there — the layer reports whether it was
		 * named in the VkInstanceCreateInfo, enabled by its implicit
		 * manifest, or forced by the loader's env. The route itself is
		 * logged once the state tracker says who created the device
		 * (comp_vk_native_compositor_set_vk_device_origin).
		 */
		c->ql.layer_live = layer_live;
		c->ql.activation = U_VK_QL_ACT_UNKNOWN;
		if (layer_live) {
			typedef uint32_t(VKAPI_PTR * PFN_ql_activation)(VkDevice device);
			PFN_ql_activation ql_act =
			    (PFN_ql_activation)c->vk.vkGetDeviceProcAddr(c->vk.device, U_VK_QL_ACTIVATION_FN);
			if (ql_act != NULL) {
				c->ql.activation = ql_act(c->vk.device);
			}
		}
		c->ql.family_queue_count = 0;
		if (c->vk.vkGetPhysicalDeviceQueueFamilyProperties != NULL) {
			uint32_t qf_n = 0;
			c->vk.vkGetPhysicalDeviceQueueFamilyProperties(c->vk.physical_device, &qf_n, NULL);
			if (c->queue_family_index < qf_n && qf_n <= 64) {
				VkQueueFamilyProperties qf_props[64];
				c->vk.vkGetPhysicalDeviceQueueFamilyProperties(c->vk.physical_device, &qf_n, qf_props);
				c->ql.family_queue_count = qf_props[c->queue_family_index].queueCount;
			}
		}
		/*
		 * #1905: a live layer must NOT pull a multi-queue device onto the
		 * shared-queue tier — the repaint_queue == NULL term below is what
		 * keeps Adreno (runtime queue idx 1) on tier 1, where the layer's
		 * per-queue locks serialize every submitter on each queue, the
		 * app's own included. Logged (Android only — desktop log output
		 * stays as it was) so a device run shows the layer engaged.
		 */
#ifdef XRT_OS_ANDROID
		if (layer_live && c->repaint_queue != VK_NULL_HANDLE) {
			U_LOG_W(
			    "#1905: VK_LAYER_DXR_queue_lock is live on a device with a runtime-owned "
			    "queue — repaint stays on its own queue; the layer only serializes");
		}
#endif
		c->repaint.shared_queue = (c->repaint_queue == VK_NULL_HANDLE && layer_live && mode_layer_ok &&
		                           c->repaint.enabled == 1)
		                              ? 1
		                              : 0;

		/*
		 * #2393: a vulkan_enable1 app on the shared-queue tier weaves on ONE
		 * thread by default.
		 *
		 * Under enable1 the app created the VkDevice, so the repaint has no
		 * queue of its own and shares the app's, serialised per call by
		 * VK_LAYER_DXR_queue_lock. With legacy ownership two threads then
		 * weave into the one VkSwapchainKHR: the app thread inside
		 * xrEndFrame, and the repaint thread. That is a circular wait:
		 *
		 *  - a fill acquires target image A, submits, and fence-parks with
		 *    c->mutex RELEASED (#1264 S1) — still holding A unpresented;
		 *  - on the shared queue the fill's work sits behind whatever the
		 *    app has already submitted, so the park lasts about as long as
		 *    the app's GPU frame — the window in which the app reaches
		 *    xrEndFrame;
		 *  - the app thread takes c->mutex and calls vkAcquireNextImageKHR.
		 *    The late-weave chain on Windows is the 2-image floor
		 *    (minImageCount 2), so only ONE image may be acquired at a time
		 *    and A is it: the acquire cannot succeed until A is presented;
		 *  - presenting A (or handing it back) needs c->mutex, which the
		 *    app thread holds while it waits.
		 *
		 * Unbounded that is a hang; with DXR_VK_ACQUIRE_TIMEOUT_MS armed the
		 * acquire times out, the frame fails, and the failed frames make the
		 * app look quiet, so the repaint fills every refresh and re-forms
		 * the cycle on the next commit — every acquire fails (field report:
		 * an enable1 app, hosted, Windows; DXR_WEAVE_SINGLE_THREAD=1 cleared
		 * it). Single ownership puts every acquire and present on the
		 * repaint thread, so no thread can wait in acquire on an image
		 * another thread holds.
		 *
		 * Scoped to exactly that combination: enable2 apps (the runtime made
		 * the device) keep their validated default, and Android already
		 * defaults to single. An explicit DXR_WEAVE_SINGLE_THREAD wins in
		 * both directions — =0 restores the legacy ownership. Not under the
		 * #918 split either: there the weave is the hub's, not this
		 * VkSwapchainKHR's, and #1261 keeps that path's ownership as validated.
		 */
		bool split_engaged = false;
#ifdef XRT_OS_WINDOWS
		split_engaged = (c->split != NULL);
#endif
		const bool enable1_shared_queue = app_created_device && c->repaint.shared_queue == 1 && !split_engaged;
		if (enable1_shared_queue && single_explicit && c->weave_hand.enabled == 0) {
			// Say so, so a log of an explicit =0 run cannot be mistaken
			// for one where the auto default failed to engage.
			U_LOG_W(
			    "#2393: DXR_WEAVE_SINGLE_THREAD=0 OVERRIDES the vulkan_enable1 shared-queue "
			    "default (single ownership) — legacy two-thread ownership kept; the app-frame "
			    "target acquire can starve behind a parked fill");
		} else if (enable1_shared_queue && !single_explicit && c->weave_hand.enabled == 0) {
			c->weave_hand.enabled = 1;
			U_LOG_W(
			    "#2393: vulkan_enable1 app with the repaint sharing its queue "
			    "(VK_LAYER_DXR_queue_lock) — single weave-thread ownership auto-enabled "
			    "(two weaving threads time out the target acquire; "
			    "DXR_WEAVE_SINGLE_THREAD=0 overrides)");
		}
		U_LOG_W(
		    "#1196: weave thread ownership: %s (DXR_WEAVE_SINGLE_THREAD / "
		    "debug.dxr.weave_single_thread; 0 disables)",
		    c->weave_hand.enabled == 1 ? "single — app frames weave on the repaint thread"
		                               : "legacy — app thread and repaint thread both weave");
#ifdef VK_MIDFRAME_FILL
		// #1905 enable policy: mid-frame fill auto-enables on the same
		// marker handshake — the layer is live in this device's chain, so the
		// app's own submits are serialised with the fill's (see
		// dxr_midframe_fill_resolve). Logged once with the reason.
		c->repaint.mf.layer_live = layer_live;
		c->repaint.mf.enabled = dxr_midframe_fill_resolve(layer_live);
		// #1905 ask 2: the non-blocking hand-off keys on the same marker.
		// Its serve runs on the runtime-owned queue (never the app's, where it
		// would queue behind the app's next frame), concurrently with the
		// app's own submits — on Adreno both share one GSL context, so the
		// layer must serialise them, exactly as for the fill.
		c->hand_async.enabled = dxr_async_handoff_resolve(layer_live, c->repaint_queue != VK_NULL_HANDLE,
		                                                  c->weave_hand.enabled, &c->hand_async.forced);
#endif

		if (c->repaint_queue == VK_NULL_HANDLE && c->repaint.shared_queue == 0) {
			if (c->repaint.enabled == 1) {
				U_LOG_W(
				    "#868: no runtime-owned VkQueue (vulkan_enable1, or the graphics "
				    "family was saturated) and no queue-lock layer (#902 marker %s) — "
				    "repaint disabled. Sharing the app's queue bare is undefined "
				    "behaviour and loses the device.%s",
				    layer_live ? "resolved but mode excludes it" : "absent",
				    layer_live ? "" : " For a vulkan_enable1 app: " U_VK_QL_ENABLE1_HINT " (#886).");
			}
			c->repaint.enabled = 0;
		} else {
			/*
			 * A command pool is externally synchronised too, so the replay
			 * cannot record from the renderer's pool while the app frame
			 * uses it concurrently. Give the repaint its own — on the
			 * runtime queue's family (tier 1) or the app's family (tier 2;
			 * same family by construction, it IS the graphics family).
			 */
			uint32_t rp_family = c->repaint_queue != VK_NULL_HANDLE
			                         ? (uint32_t)c->repaint_queue_family
			                         : c->queue_family_index;
			VkCommandPoolCreateInfo rp_ci = {
			    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
			    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
			    .queueFamilyIndex = rp_family,
			};
			if (c->vk.vkCreateCommandPool(c->vk.device, &rp_ci, NULL, &c->repaint_cmd_pool) !=
			    VK_SUCCESS) {
				// Also drop enabled: the old code left it set here, and the
				// start gate below would spin up a repaint thread with no
				// queue to submit on.
				U_LOG_W("#868: failed to create the repaint command pool — repaint disabled");
				c->repaint_queue = VK_NULL_HANDLE;
				c->repaint.shared_queue = 0;
				c->repaint.enabled = 0;
			} else if (c->repaint_queue != VK_NULL_HANDLE) {
				U_LOG_W("#868: repaint will submit on the runtime-owned queue "
				        "(family %d index %d) with its own fence and command pool",
				        c->repaint_queue_family, c->repaint_queue_index);
				// Log both handles so a validation "VkQueue is simultaneously
				// used in thread A and thread B" can be attributed to a
				// specific queue instead of guessed at.
				U_LOG_W("#868: queue handles — app=%p repaint=%p",
				        (void *)c->vk.main_queue->queue, (void *)c->repaint_queue);
			} else {
				U_LOG_W("#902: repaint will submit on the APP's queue %p, serialized "
				        "per-call by VK_LAYER_DXR_queue_lock (shared-queue tier — single "
				        "graphics-queue GPU)",
				        (void *)c->vk.main_queue->queue);
			}
		}
		const char *fe = getenv("DXR_WEAVE_REPAINT_FORCE");
#ifdef XRT_OS_ANDROID
		// getenv reaches nothing on Android; the correctness probe would
		// be permanently unreachable there without this. Env still wins.
		char sp_force[PROP_VALUE_MAX] = {0};
		if ((fe == NULL || fe[0] == '\0') &&
		    __system_property_get("debug.dxr.weave_repaint_force", sp_force) > 0) {
			fe = sp_force;
		}
#endif
		c->repaint.force = (fe != NULL && fe[0] == '1') ? 1 : 0;
		if (c->repaint.force == 1) {
			U_LOG_W("#868: DXR_WEAVE_REPAINT_FORCE=1 — repainting every refresh regardless "
			        "of app rate. Correctness probe; it WILL cost frame rate.");
		}
		/*
		 * #918 VK-1: under the split there IS no VkSwapchain target — the
		 * present is a DXGI one on the scanout adapter — so gating the loop on
		 * c->target would silently disable the repaint tick for exactly the
		 * topology it buys the most on. The split's own arm inside the thread
		 * needs no Vulkan target at all.
		 */
		bool have_present_target = (c->target != NULL);
#ifdef XRT_OS_WINDOWS
		have_present_target = have_present_target || (c->split != NULL);
#endif
		if (c->repaint.enabled == 1 && have_present_target) {
			// Seed the quiet-gate key so the first force-probe counter row
			// doesn't log a garbage quiet_ns (now − 0) before the first app
			// frame publishes (#902 Windows validation, cosmetic). The gate's
			// own seed adds no interval sample (and a >1 s startup gap resets
			// its stats anyway).
			{
				// #902: the app's own interval, for placing the repaint at
				// the MIDPOINT rather than merely "after it goes quiet".
				// Measured metronomic (CoV 3%), so a light EMA is safe here
				// — this is not the varying quantity the #206 lesson warns
				// about smoothing.
				const uint64_t now_af = os_monotonic_get_ns();
				if (c->repaint.last_app_frame_ns != 0) {
					const uint64_t d = now_af - c->repaint.last_app_frame_ns;
					if (d > 1000000ULL && d < 500000000ULL) {
						c->repaint.app_interval_ns =
						    c->repaint.app_interval_ns == 0
						        ? d
						        : (c->repaint.app_interval_ns * 7 + d) / 8;
					}
				}
				c->repaint.last_app_frame_ns = now_af;
			}
			u_repaint_gate_on_app_frame(&c->repaint.gate, c->repaint.last_app_frame_ns);
			int sret = os_thread_helper_start(&c->repaint_thread, vk_repaint_thread, c);
			U_LOG_W("#868: repaint loop start ret=%d (target=%p)", sret, (void *)c->target);
		} else {
			// Silence here is what hid the loop never starting once already.
			U_LOG_W("#868: repaint loop NOT started (enabled=%d target=%p)", c->repaint.enabled,
			        (void *)c->target);
		}
	}

#ifdef XRT_OS_WINDOWS
	// #2405: the runtime-owned window phase-snaps while the user drags it, as
	// on the D3D11 leg (answers "no snap" while no DP exists).
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_set_snap_provider(c->own_window, vk_own_window_snap_cb, c);
	}
#endif

	// Determine view dimensions (half width for a 2-view atlas), never 0 — a
	// 0-sized atlas fails the renderer create, and with it the whole session.
	uint32_t view_width = 1;
	uint32_t view_height = 1;
	u_tiling_compute_window_scaled_view(0, 0, 2, 1, c->settings.preferred.width, c->settings.preferred.height,
	                                    &view_width, &view_height);

	// If display processor is available, query display info for view dimensions
	if (c->display_processor != NULL) {
		uint32_t disp_px_w = 0, disp_px_h = 0;
		int32_t disp_left = 0, disp_top = 0;
		if (vk_dp_display_pixel_info(c, &disp_px_w, &disp_px_h, &disp_left, &disp_top) && disp_px_w > 0 &&
		    disp_px_h > 0) {
			u_tiling_compute_window_scaled_view(disp_px_w, disp_px_h, 2, 1, c->settings.preferred.width,
			                                    c->settings.preferred.height, &view_width, &view_height);
		}
	}

	// Compute atlas dimensions from active rendering mode
	uint32_t tile_cols = 2, tile_rows = 1;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count) {
			const struct xrt_rendering_mode *mode = &c->xdev->rendering_modes[idx];
			if (mode->tile_columns > 0) {
				tile_cols = mode->tile_columns;
				tile_rows = mode->tile_rows;
			}
		}
	}
	uint32_t atlas_width = tile_cols * view_width;
	uint32_t atlas_height = tile_rows * view_height;

	// Create renderer with active mode atlas
	/*
	 * #918 VK-1: an active split has already taken the HWND and has nothing to
	 * bridge without the deposit, so it REQUIRES one whether or not
	 * DXR_VK_DEPOSIT asked. A deposit that then fails to create leaves the
	 * split with no app end, and Stage A2 below retires it cold.
	 */
	bool deposit_required = false;
#ifdef XRT_OS_WINDOWS
	deposit_required = (c->split != NULL);
#endif
	xrt_result_t xret = comp_vk_native_renderer_create(c, view_width, view_height, atlas_width, atlas_height,
	                                                   c->app_timeline_semaphores, c->app_keyed_mutex,
	                                                   deposit_required, &c->renderer);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Failed to create VK renderer");
		vk_compositor_destroy(&c->base.base);
		return xret;
	}

	/*
	 * #918 VK-1 (#1178) — STAGE A2: wire the bridge between the deposit and the
	 * scanout adapter.
	 *
	 * Split from A1 only because the deposit is the RENDERER's and the renderer
	 * could not be created before the display processor. Failing here is not a
	 * weaker guarantee than the D3D legs': nothing has been submitted and
	 * nothing has been presented, so the retire below restores exactly the state
	 * A1 skipped, through the one recovery path a mid-session retire also uses.
	 */
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		struct comp_hub_d3d11_handoff handoff = {0};
		struct comp_vk_deposit *a2_dep = comp_vk_native_renderer_get_deposit(c->renderer);
		bool ok =
		    comp_vk_deposit_get_handoff(a2_dep, &handoff) && comp_hub_d3d11_wire_bridge(c->split, &handoff);
		if (ok) {
			/*
			 * #2317 P2a: on ONE adapter the hub reads the ring DIRECT. In
			 * fence mode its reads are released on its own consumer fence,
			 * which Vulkan must import to order a slot rewrite after them —
			 * no import, no DIRECT (the hub moves to xbridge, one-time, before
			 * any frame). Keyed-mutex deposits need no fence at all.
			 */
			void *cons = comp_hub_d3d11_get_consumer_fence_handle(c->split);
			if (cons != NULL && !comp_vk_deposit_bind_consumer_fence(a2_dep, cons)) {
				comp_hub_d3d11_leave_direct(c->split, COMP_HUB_INGRESS_REASON_DIRECT_FAILED);
			}
			if (c->display_refresh_rate > 0.0f) {
				// #2327: the hub target's governor drives the #867 lookahead
				// wait_frame now reads under the split.
				comp_hub_d3d11_set_display_period(
				    c->split, (uint64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate));
			}
			comp_hub_d3d11_log_placement(c->split, "vk");
			vk_hub_fill_engage(c);
		}
		if (!ok) {
			vk_split_retire_locked(c,
			                       "the cross-adapter transport could not be wired to the "
			                       "VK-0 deposit",
			                       COMP_SPLIT_REASON_STAGE_A_FAILED);
			if (c->target == NULL && c->hwnd != NULL) {
				U_LOG_E("Failed to rebuild the VK target after a cold split retire");
				vk_compositor_destroy(&c->base.base);
				return XRT_ERROR_VULKAN;
			}
		}
	}
#endif

	// Clear the atlas transparent (alpha=0) instead of opaque black when a
	// transparent background was requested, so app alpha<1 regions survive
	// to the present (issue #392). Mirrors the DP weave-clear plumbing above.
	comp_vk_native_renderer_set_transparent(c->renderer, transparent_background);
	c->transparent_background = transparent_background;

	// Set tile layout from active rendering mode
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count && c->xdev->rendering_modes[idx].tile_columns > 0) {
			comp_vk_native_renderer_set_tile_layout(
			    c->renderer,
			    c->xdev->rendering_modes[idx].tile_columns,
			    c->xdev->rendering_modes[idx].tile_rows);
		}
	}

	// Create HUD overlay for runtime-owned windows
#if defined(XRT_OS_WINDOWS) || defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
	if (c->owns_window) {
		u_hud_create(&c->hud, c->settings.preferred.width);
	}
#endif

	// Initialize layer accumulator
	memset(&c->layer_accum, 0, sizeof(c->layer_accum));

	// #439 Phase 3 — masked 2D-over-3D composite pipelines. The target and the
	// runtime-owned scratch are both B8G8R8A8_UNORM (the windowed target prefers
	// it, the shared IOSurface image is it, and the weave snapshot is a raw copy
	// of the target), so the render-pass formats are fixed. Created eagerly so
	// the zone-mask API (which can be called before the first frame) has its R8
	// raster render pass available.
	c->local2d_initialized = vk_local2d_composite_init(&c->local2d, &c->vk, VK_FORMAT_B8G8R8A8_UNORM,
	                                                   VK_FORMAT_B8G8R8A8_UNORM);
	if (!c->local2d_initialized) {
		U_LOG_W("VK Local2D composite init failed — 2D-over-3D masking disabled this session");
	} else if (!u_color_legacy_unorm_encoded()) {
		// #1795 / ADR-044 §7 — the Local2D flattens blend in linear light:
		// a second flatten pipeline pair whose attachment is the scratch's
		// `_SRGB` sibling. The scratch's own format (and every reader of it)
		// is unchanged. The legacy hatch never creates it.
		c->local2d_srgb_flatten_ready =
		    vk_local2d_composite_init_srgb_flatten(&c->local2d, &c->vk, VK_FORMAT_B8G8R8A8_SRGB);
		if (!c->local2d_srgb_flatten_ready) {
			U_LOG_W(
			    "VK Local2D: _SRGB flatten unavailable — Local2D layers flatten byte-passthrough (#1795)");
		}
	}
	// Resolves (and logs, once) DXR_VK_ZONES_COPY_TO_DRAW for the session:
	// the zones compose hand-off and this weave snapshot both read it.
	if (c->local2d_initialized && comp_vk_native_zones_copy_to_draw_enabled()) {
		c->local2d_snapshot_ready =
		    vk_local2d_composite_init_snapshot(&c->local2d, &c->vk, VK_FORMAT_B8G8R8A8_UNORM);
		if (!c->local2d_snapshot_ready) {
			U_LOG_W("VK Local2D: weave snapshot draw unavailable — the snapshot keeps vkCmdCopyImage");
		}
	}

	// Populate supported swapchain formats (Vulkan formats)
	uint32_t format_count = 0;
#ifndef XRT_OS_ANDROID
	// BGRA is the desktop swapchain-native order (DXGI back-buffers and
	// IOSurfaces are BGRA8), so list it first there. On Android it must NOT be
	// advertised: app swapchain images are AHardwareBuffer-backed, and Adreno's
	// gralloc cannot allocate B8G8R8A8 (gralloc rejects format 52 →
	// "isSupported(...,52,...) failed", VK_FORMAT_B8G8R8A8_UNORM probes false).
	// Advertising it makes an app that prefers BGRA (e.g. cube_handle_vk_android)
	// fail xrCreateSwapchain → no reference space → black screen. RGBA8 is the
	// Adreno-allocatable order and is advertised first below. (#496)
	c->base.base.info.formats[format_count++] = VK_FORMAT_B8G8R8A8_UNORM;
	c->base.base.info.formats[format_count++] = VK_FORMAT_B8G8R8A8_SRGB;
#endif
	c->base.base.info.formats[format_count++] = VK_FORMAT_R8G8B8A8_UNORM;
	c->base.base.info.formats[format_count++] = VK_FORMAT_R8G8B8A8_SRGB;
	c->base.base.info.formats[format_count++] = VK_FORMAT_R16G16B16A16_SFLOAT;
	c->base.base.info.formats[format_count++] = VK_FORMAT_R16G16B16A16_UNORM;
	c->base.base.info.formats[format_count++] = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	c->base.base.info.formats[format_count++] = VK_FORMAT_D16_UNORM;
	c->base.base.info.formats[format_count++] = VK_FORMAT_D32_SFLOAT;
	c->base.base.info.formats[format_count++] = VK_FORMAT_D24_UNORM_S8_UINT;
	c->base.base.info.format_count = format_count;

	// Native compositor is always visible and focused
	c->base.base.info.initial_visible = true;
	c->base.base.info.initial_focused = true;

	// Set up compositor interface
	c->base.base.get_swapchain_create_properties = vk_compositor_get_swapchain_create_properties;
	c->base.base.create_swapchain = vk_compositor_create_swapchain;
	c->base.base.import_swapchain = vk_compositor_import_swapchain;
	c->base.base.import_fence = vk_compositor_import_fence;
	c->base.base.create_semaphore = vk_compositor_create_semaphore;
	c->base.base.begin_session = vk_compositor_begin_session;
	c->base.base.end_session = vk_compositor_end_session;
	c->base.base.wait_frame = vk_compositor_wait_frame;
	c->base.base.predict_frame = vk_compositor_predict_frame;
	c->base.base.mark_frame = vk_compositor_mark_frame;
	c->base.base.begin_frame = vk_compositor_begin_frame;
	c->base.base.discard_frame = vk_compositor_discard_frame;
	c->base.base.layer_begin = vk_compositor_layer_begin;
	c->base.base.layer_projection = vk_compositor_layer_projection;
	c->base.base.layer_projection_depth = vk_compositor_layer_projection_depth;
	c->base.base.layer_quad = vk_compositor_layer_quad;
	c->base.base.layer_cube = vk_compositor_layer_cube;
	c->base.base.layer_cylinder = vk_compositor_layer_cylinder;
	c->base.base.layer_equirect1 = vk_compositor_layer_equirect1;
	c->base.base.layer_equirect2 = vk_compositor_layer_equirect2;
	c->base.base.layer_passthrough = vk_compositor_layer_passthrough;
	c->base.base.layer_window_space = vk_compositor_layer_window_space;
	c->base.base.layer_local_2d = vk_compositor_layer_local_2d;
	c->base.base.layer_zone_3d = vk_compositor_layer_zone_3d;
	c->base.base.layer_commit = vk_compositor_layer_commit;
	c->base.base.layer_commit_with_semaphore = vk_compositor_layer_commit_with_semaphore;
	c->base.base.destroy = vk_compositor_destroy;

	// Install MCP capture_frame hook + arm the trigger-file path (#210).
	mcp_capture_init(&c->mcp_capture);
	mcp_capture_install(&c->mcp_capture);

	// #2671: the window's visibility drives the lens wish. Last, so the DP, the
	// split or the DP factory exists before the first transition can reach them
	// (a lazy DP reads the latch at creation); the 3D screen's name arrives
	// with set_sys_info / set_screens. No window, no tracker (NULL = always
	// visible).
	c->session_wants_3d = true;
#ifdef XRT_OS_WINDOWS
	c->visibility = u_window_visibility_create(c->hwnd, NULL, "vk", vk_visibility_changed, c);
	// The split's segment DPs on other 3D screens follow the window's part there.
	comp_hub_d3d11_set_visibility(c->split, c->visibility);
#else
	{
		void *vis_window = NULL;
#if defined(XRT_OS_LINUX_DESKTOP)
		// An X11 window (the app's, or ours). A Wayland surface or direct
		// scanout leaves xcb_handle zeroed.
		if (c->xcb_handle.window != 0) {
			vis_window = (void *)(uintptr_t)c->xcb_handle.window;
		}
#elif defined(XRT_OS_MACOS)
		if (c->macos_window != NULL) {
			vis_window = comp_vk_native_window_macos_get_view(c->macos_window);
		}
#endif
#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND)
		if (vis_window == NULL && c->use_wayland && c->wayland_handle.surface != NULL) {
			// #2689: a native Wayland surface cannot see the stacking order
			// itself; GNOME Shell's window-geometry extension (v20+)
			// publishes this process's window's "hidden". No GNOME / no or an
			// older extension: not tracked, the window counts as visible.
			c->visibility = u_window_visibility_create_wayland(c->wayland_handle.surface, NULL, "vk_native",
			                                                   vk_visibility_changed, c);
		} else
#endif
		{
			c->visibility =
			    u_window_visibility_create(vis_window, NULL, "vk_native", vk_visibility_changed, c);
		}
	}
#endif

	*out_xc = &c->base;

	U_LOG_I("VK native compositor created successfully (%ux%u)",
	        c->settings.preferred.width, c->settings.preferred.height);

	return XRT_SUCCESS;
}

bool
comp_vk_native_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                                      struct xrt_eye_positions *out_eye_pos)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	if (vk_dp_predicted_eyes(c, out_eye_pos) && out_eye_pos->valid) {
		return true;
	}

	return false;
}

bool
comp_vk_native_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                               int64_t target_ns,
                                               struct xrt_eye_positions *out_eye_pos)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	return vk_dp_eyes_at(c, target_ns, out_eye_pos) && out_eye_pos->valid;
}

bool
comp_vk_native_compositor_slot_holds_other_screen(struct xrt_compositor *xc)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef XRT_OS_WINDOWS
	if (c->split != NULL) {
		return comp_hub_d3d11_slot_holds_other_screen(c->split);
	}
#endif
#ifdef VK_NATIVE_HAVE_SEGMENTS
	return comp_segments_away_slot_other(&c->seg_away);
#else
	(void)c;
	return false;
#endif
}

bool
comp_vk_native_compositor_get_display_dimensions(struct xrt_compositor *xc,
                                                  float *out_width_m,
                                                  float *out_height_m)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	if (vk_dp_display_dimensions(c, out_width_m, out_height_m)) {
		return true;
	}

	// Fallback to system compositor info (sim_display DP doesn't implement get_display_dimensions)
	if (c->sys_info_set && c->sys_info.display_width_m > 0.0f && c->sys_info.display_height_m > 0.0f) {
		*out_width_m = c->sys_info.display_width_m;
		*out_height_m = c->sys_info.display_height_m;
		return true;
	}

	*out_width_m = 0.3f;
	*out_height_m = 0.2f;
	return false;
}

/*
 * XR_DXR_depth_budget - thin wrappers over the shared runner, so oxr keeps
 * calling one symbol per backend and knows nothing about comp_rear_budget.
 */
void
comp_vk_native_compositor_set_rear_budget_requested(struct xrt_compositor *xc, bool requested)
{
	if (xc == NULL) {
		return;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	comp_rear_budget_set_requested(&c->rear_budget, requested);
	comp_rear_budget_arm(&c->rear_budget, c->transparent_background);
}

void
comp_vk_native_compositor_set_content_bounds(struct xrt_compositor *xc,
                                             float u0,
                                             float v0,
                                             float u1,
                                             float v1,
                                             uint64_t now_ns)
{
	if (xc == NULL) {
		return;
	}
	comp_rear_budget_set_content_bounds(&vk_comp(xc)->rear_budget, u0, v0, u1, v1, now_ns);
}

void
comp_vk_native_compositor_set_content_mask(struct xrt_compositor *xc,
                                           const uint8_t *cells,
                                           uint32_t w,
                                           uint32_t h,
                                           uint32_t stride,
                                           float margin_normalized,
                                           uint64_t now_ns)
{
	if (xc == NULL) {
		return;
	}
	comp_rear_budget_set_content_mask(&vk_comp(xc)->rear_budget, cells, w, h, stride, margin_normalized, now_ns);
}

bool
comp_vk_native_compositor_get_rear_budget(struct xrt_compositor *xc, struct u_rear_budget_out *out)
{
	if (xc == NULL || out == NULL) {
		return false;
	}
	return comp_rear_budget_get(&vk_comp(xc)->rear_budget, out);
}

/*!
 * Window metrics, for one of two consumers that need different answers when a
 * Wayland window is NOT on the 3D panel (#1654).
 *
 * - The PHASE consumer (@ref vk_update_present_origin, and the drop-time snap
 *   behind it) must be refused: an origin on another monitor is meaningless to
 *   the lens, and a snap there would move a window on the wrong monitor.
 * - The PROJECTION consumer (the session's Kooima) still needs the window's
 *   own ASPECT. Refused, it falls back to display-scoped Kooima, which uses the
 *   panel's 16:9 aspect for a window of any shape. The 2D picture then looked
 *   squashed on the other monitor and correct on the panel: a 1485x799 window
 *   (1.86:1) drew a 16:9 frustum, 4 % short vertically. So with
 *   @p off_panel_for_projection this returns the window's own size, centred on
 *   the panel. It is not a position, and nothing phase-related reads it.
 */
static bool
vk_get_window_metrics(struct comp_vk_native_compositor *c,
                      struct xrt_window_metrics *out_metrics,
                      bool off_panel_for_projection,
                      bool for_locate);

void
comp_vk_native_compositor_set_texture_target(struct xrt_compositor *xc,
                                             bool for_locate,
                                             void *reference_window,
                                             int32_t x,
                                             int32_t y,
                                             uint32_t w,
                                             uint32_t h,
                                             uint64_t flags)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL || w == 0 || h == 0) {
		return;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	if (!vk_tt_bound(c)) {
		return;
	}
	os_mutex_lock(&c->tt.mutex);
	if (for_locate) {
		// Frames only this locate's views; never the weave.
		c->tt.locate = c->tt.frame;
		c->tt.locate.ref = reference_window;
		c->tt.locate.x = x;
		c->tt.locate.y = y;
		c->tt.locate.w = w;
		c->tt.locate.h = h;
		c->tt.locate.flags = flags;
		c->tt.locate_valid = true;
		os_mutex_unlock(&c->tt.mutex);
		return;
	}
	if (reference_window != c->tt.frame.ref) {
		// Dock / undock / full screen: takes effect on this frame, nothing recreated.
		U_LOG_W("ADR-060: texture target reference window %p -> %p", c->tt.frame.ref, reference_window);
	}
	c->tt.frame.ref = reference_window;
	c->tt.frame.x = x;
	c->tt.frame.y = y;
	c->tt.frame.w = w;
	c->tt.frame.h = h;
	c->tt.frame.flags = flags; // advisory (DRAGGING): reserved, no consumer yet (ADR-060 decision 5)
	os_mutex_unlock(&c->tt.mutex);
#else
	(void)xc;
	(void)for_locate;
	(void)reference_window;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	(void)flags;
#endif
}

void
comp_vk_native_compositor_end_texture_target_locate(struct xrt_compositor *xc)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL) {
		return;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	if (!vk_tt_bound(c)) {
		return;
	}
	os_mutex_lock(&c->tt.mutex);
	c->tt.locate_valid = false;
	os_mutex_unlock(&c->tt.mutex);
#else
	(void)xc;
#endif
}

bool
comp_vk_native_compositor_get_texture_target_state(struct xrt_compositor *xc, struct comp_texture_target_state *out)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL || out == NULL) {
		return false;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	if (!vk_tt_bound(c)) {
		return false;
	}
	os_mutex_lock(&c->tt.mutex);
	*out = c->tt.state;
	os_mutex_unlock(&c->tt.mutex);
	if (!out->valid) {
		// Nothing woven yet: still say which path the session took.
		out->flags = c->tt.windowless ? COMP_TEXTURE_TARGET_STATE_WINDOWLESS_PHASE
		                              : (c->tt.anchor_fallback ? COMP_TEXTURE_TARGET_STATE_ANCHOR_FALLBACK : 0);
	}
	return true;
#else
	(void)xc;
	(void)out;
	return false;
#endif
}

bool
comp_vk_native_compositor_get_window_metrics(struct xrt_compositor *xc,
                                              struct xrt_window_metrics *out_metrics)
{
	if (xc == NULL || out_metrics == NULL) {
		if (out_metrics != NULL) out_metrics->valid = false;
		return false;
	}
	// ADR-060: a locate in flight frames its views to the target it chained.
	return vk_get_window_metrics(vk_comp(xc), out_metrics, true, /* for_locate */ true);
}

/*!
 * @p for_locate (Windows, ADR-060 #2721): a bound texture session's metrics
 * are the target's — the one an xrLocateViews in flight chained when true,
 * else the xrEndFrame slot (the frame being woven).
 */
static bool
vk_get_window_metrics(struct comp_vk_native_compositor *c,
                      struct xrt_window_metrics *out_metrics,
                      bool off_panel_for_projection,
                      bool for_locate)
{
	(void)off_panel_for_projection; // read on the Wayland arm only
	(void)for_locate;               // read on the Windows arm only
	memset(out_metrics, 0, sizeof(*out_metrics));

#ifdef XRT_OS_WINDOWS
	// #918 VK-1: under the split the weaver is the D3D11 one on the scanout
	// adapter, so `display_processor` is legitimately NULL. Gating on it here
	// would drop windowed weaving back to a display-scoped Kooima (#396 W7)
	// for exactly the sessions the split is meant to improve.
	// ADR-060 (#2721): a bound texture session needs no window — its
	// metrics are the TARGET's, read below through the one resolve.
	if (!vk_dp_has_any(c) || (c->hwnd == NULL && !vk_tt_bound(c))) {
		return false;
	}

	uint32_t disp_px_w = 0, disp_px_h = 0;
	int32_t disp_left = 0, disp_top = 0;
	if (!vk_dp_display_pixel_info(c, &disp_px_w, &disp_px_h, &disp_left, &disp_top)) {
		return false;
	}
	if (disp_px_w == 0 || disp_px_h == 0) return false;

	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	if (!vk_dp_display_dimensions(c, &disp_w_m, &disp_h_m)) {
		return false;
	}

	// Target (bound) or window client size and desktop origin.
	uint32_t win_px_w = 0, win_px_h = 0;
	POINT client_origin = {0, 0};
	if (vk_tt_bound(c)) {
		// The weave path's read (for_locate false) is the frame's one resolve.
		if (!vk_client_geometry_ex(c, &win_px_w, &win_px_h, &client_origin, for_locate, !for_locate)) {
			return false;
		}
	} else {
		// Unbound: byte for byte the read this function made before #2721
		// (a failed ClientToScreen leaves the origin at 0,0).
		RECT rect;
		if (!GetClientRect((HWND)c->hwnd, &rect))
			return false;
		win_px_w = (uint32_t)(rect.right - rect.left);
		win_px_h = (uint32_t)(rect.bottom - rect.top);
		ClientToScreen((HWND)c->hwnd, &client_origin);
	}
	if (win_px_w == 0 || win_px_h == 0)
		return false;

	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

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

	out_metrics->window_width_m = (float)win_px_w * pixel_size_x;
	out_metrics->window_height_m = (float)win_px_h * pixel_size_y;

	float win_center_px_x = (float)(client_origin.x - disp_left) + (float)win_px_w / 2.0f;
	float win_center_px_y = (float)(client_origin.y - disp_top) + (float)win_px_h / 2.0f;
	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;

	out_metrics->window_center_offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	out_metrics->window_center_offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	out_metrics->valid = true;
	return true;
#elif defined(XRT_OS_MACOS)
	// Compute compositor-side from the live NSView — own window (hosted) or
	// the app's external view (handle). #524: the old code froze the window
	// at settings.preferred (the initial size) and assumed centered, so the
	// rig fov/canvas did not track live resize or window moves. Display info
	// comes from the DP when it implements pixel info, else from sys_info
	// (the VK sim DP implements neither on macOS). Mirrors the Metal
	// compositor's get_window_metrics + the Windows GetClientRect path above.
	if (c->macos_window == NULL) {
		return false;
	}

	uint32_t disp_px_w = 0, disp_px_h = 0;
	int32_t disp_left = 0, disp_top = 0;
	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	bool have_disp = false;
	if (vk_dp_has_any(c) && vk_dp_display_pixel_info(c, &disp_px_w, &disp_px_h, &disp_left, &disp_top) &&
	    disp_px_w > 0 && disp_px_h > 0 && vk_dp_display_dimensions(c, &disp_w_m, &disp_h_m) && disp_w_m > 0.0f &&
	    disp_h_m > 0.0f) {
		have_disp = true;
	}
	if (!have_disp && c->sys_info_set &&
	    c->sys_info.display_pixel_width > 0 && c->sys_info.display_pixel_height > 0 &&
	    c->sys_info.display_width_m > 0.0f && c->sys_info.display_height_m > 0.0f) {
		disp_px_w = c->sys_info.display_pixel_width;
		disp_px_h = c->sys_info.display_pixel_height;
		disp_left = c->sys_info.display_screen_left;
		disp_top = c->sys_info.display_screen_top;
		disp_w_m = c->sys_info.display_width_m;
		disp_h_m = c->sys_info.display_height_m;
		have_disp = true;
	}
	if (!have_disp) {
		return false;
	}

	uint32_t win_px_w = 0, win_px_h = 0;
	comp_vk_native_window_macos_get_dimensions(c->macos_window, &win_px_w, &win_px_h);
	if (win_px_w == 0 || win_px_h == 0) return false;

	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

	out_metrics->display_width_m = disp_w_m;
	out_metrics->display_height_m = disp_h_m;
	out_metrics->display_pixel_width = disp_px_w;
	out_metrics->display_pixel_height = disp_px_h;
	out_metrics->display_screen_left = disp_left;
	out_metrics->display_screen_top = disp_top;

	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;

	out_metrics->window_width_m = (float)win_px_w * pixel_size_x;
	out_metrics->window_height_m = (float)win_px_h * pixel_size_y;

	// Window centre offset within the display: real on-screen position when
	// available (so window-relative 3D tracks window moves), else centred.
	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;
	float win_center_px_x = disp_center_px_x;
	float win_center_px_y = disp_center_px_y;
	int32_t win_left = 0, win_top = 0;
	if (comp_vk_native_window_macos_get_screen_position(
	        c->macos_window, &win_left, &win_top)) {
		win_center_px_x = (float)(win_left - disp_left) + (float)win_px_w / 2.0f;
		win_center_px_y = (float)(win_top - disp_top) + (float)win_px_h / 2.0f;
	}
	out_metrics->window_screen_left = win_left;
	out_metrics->window_screen_top = win_top;

	out_metrics->window_center_offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	out_metrics->window_center_offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	out_metrics->valid = true;
	return true;
#elif defined(XRT_OS_LINUX_DESKTOP)
	// Mirror the macOS path: window metrics from the live XCB window. Display
	// info from the DP (pixel info + dims) when available, else from sys_info;
	// window size + screen position from XCB (X11 exposes absolute window pos,
	// so window-relative 3D tracks window moves — the reason XCB precedes
	// Wayland in the Linux plan).
	//
	// Two window sources: the self-owned helper (hosted class, c->xcb_window)
	// and the app-provided window (handle class via XR_DXR_xlib_window_binding,
	// c->xcb_handle — no helper struct). WITHOUT this handle branch a handle app
	// returned no metrics, so the runtime fell back to DISPLAY-scoped Kooima
	// (#396 W7): a 0.6 m-panel-sized rig drawn into a small window ⟹ oversized
	// cube + oversized disparity. Mirror the live-resize path (which already
	// polls c->xcb_handle geometry).
	const bool have_app_window = (c->xcb_window == NULL && c->xcb_handle.connection != NULL);
	// Third window source (#817): app-provided Wayland surface. Wayland gives
	// us no window to query, so size + position come from the compositor's
	// geometry service instead of XCB.
#ifdef DXR_HAVE_WL_GEOM
	const bool have_wayland_geom = c->use_wayland && c->wl_geom != NULL;
#else
	const bool have_wayland_geom = false;
#endif
	if (c->xcb_window == NULL && !have_app_window && !have_wayland_geom) {
		return false;
	}

	uint32_t disp_px_w = 0, disp_px_h = 0;
	int32_t disp_left = 0, disp_top = 0;
	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	bool have_disp = false;
	if (vk_dp_has_any(c) && vk_dp_display_pixel_info(c, &disp_px_w, &disp_px_h, &disp_left, &disp_top) &&
	    disp_px_w > 0 && disp_px_h > 0 && vk_dp_display_dimensions(c, &disp_w_m, &disp_h_m) && disp_w_m > 0.0f &&
	    disp_h_m > 0.0f) {
		have_disp = true;
	}
	if (!have_disp && c->sys_info_set &&
	    c->sys_info.display_pixel_width > 0 && c->sys_info.display_pixel_height > 0 &&
	    c->sys_info.display_width_m > 0.0f && c->sys_info.display_height_m > 0.0f) {
		disp_px_w = c->sys_info.display_pixel_width;
		disp_px_h = c->sys_info.display_pixel_height;
		disp_left = c->sys_info.display_screen_left;
		disp_top = c->sys_info.display_screen_top;
		disp_w_m = c->sys_info.display_width_m;
		disp_h_m = c->sys_info.display_height_m;
		have_disp = true;
	}
	if (!have_disp) {
		return false;
	}
	// ADR-033: the runtime's resolved panel origin is authoritative for
	// window-scoped metrics. The DP's own screen position is whatever the vendor
	// SDK reports, and on XWayland that is (0,0) — there is no RandR EDID
	// property to match, and srDisplayGetLocation returns the CRTC rect — so
	// taking it here put the window-centre offset, and with it the Kooima
	// projection and the present-origin feed, in laptop-desktop coordinates: a
	// panel-sized window on a second monitor at x=3456 was projected as if it
	// sat 3456 px right of the panel's centre (observed on the DS1, 2026-09-20).
	// sys_info carries the origin the desktop resolver validated or overrode
	// (fill_display_desktop_info), so prefer it whenever it describes this panel.
	if (c->sys_info_set && c->sys_info.display_pixel_width == disp_px_w &&
	    c->sys_info.display_pixel_height == disp_px_h &&
	    (c->sys_info.display_screen_left != disp_left || c->sys_info.display_screen_top != disp_top)) {
		if (!c->warned_metrics_origin_override) {
			U_LOG_W(
			    "get_window_metrics: the display processor reports its panel at (%d, %d) but the runtime "
			    "resolved it at (%d, %d) — using the runtime's origin for window-scoped metrics (Kooima "
			    "projection + present origin), per ADR-033",
			    disp_left, disp_top, c->sys_info.display_screen_left, c->sys_info.display_screen_top);
			c->warned_metrics_origin_override = true;
		}
		disp_left = c->sys_info.display_screen_left;
		disp_top = c->sys_info.display_screen_top;
	}

	uint32_t win_px_w = 0, win_px_h = 0;
#ifdef DXR_HAVE_WL_GEOM
	int32_t wlg_left = 0, wlg_top = 0;
	bool have_wlg_rect = false;
	bool wl_off_panel = false;
	if (have_wayland_geom) {
		/*
		 * #1596. The provider hands back DEVICE pixels with the origin
		 * RELATIVE to the window's own monitor — see
		 * comp_vk_native_wl_geom.h for why an absolute Wayland device
		 * origin is not a well-defined thing on a mixed-scale layout.
		 *
		 * Two consequences here:
		 *
		 * 1. The window is only ON this panel when its monitor's device
		 *    size IS the panel's native size. That test is the one that
		 *    would have caught the 2026-09-20 session: no wl_output matched
		 *    the panel rect, the surface fullscreened on the 2880x1800
		 *    laptop, and every metric below was computed as though it sat
		 *    on the 3840x2160 panel. Refuse instead — display-scoped is the
		 *    honest answer, and the weave itself is stopped separately by
		 *    the 1:1 gate (#1595).
		 * 2. Absolute coordinates are synthesised by adding the runtime's
		 *    own resolved panel origin (already applied just above, per
		 *    ADR-033). The Wayland arm therefore needs no equivalent of the
		 *    X11 origin override: it never reads a plug-in origin at all,
		 *    and `window_screen_* - display_screen_*` is exact by
		 *    construction whatever space that origin is expressed in.
		 */
		struct comp_vk_native_wl_window_rect wr = {0};
		have_wlg_rect = comp_vk_native_wl_geom_get_window_rect(c->wl_geom, &wr);
		if (!have_wlg_rect) {
			// Geometry service has no window for this process yet
			// (extension absent / window unmapped) — no metrics, the
			// caller stays display-scoped.
			return false;
		}
		if (wr.monitor_width_px != disp_px_w || wr.monitor_height_px != disp_px_h) {
			if (!c->warned_wl_window_off_panel) {
				c->warned_wl_window_off_panel = true;
				U_LOG_W(
				    "wl_geom: this surface is on a %ux%u px output, but the 3D panel is %ux%u "
				    "— the window is not on the panel, so it has no panel-scoped metrics and "
				    "no weave phase. Display-scoped. (#1596)",
				    wr.monitor_width_px, wr.monitor_height_px, disp_px_w, disp_px_h);
			}
			if (!off_panel_for_projection || wr.width_px == 0 || wr.height_px == 0) {
				return false;
			}
			// Projection only: the window's own size (hence aspect), centred
			// on the panel. See vk_get_window_metrics.
			wl_off_panel = true;
		}
		wlg_left = wr.left_px;
		wlg_top = wr.top_px;
		win_px_w = wr.width_px;
		win_px_h = wr.height_px;
	} else
#endif
	    if (have_app_window) {
		comp_vk_native_window_xcb_query_geometry(&c->xcb_handle, &win_px_w, &win_px_h);
	} else {
		comp_vk_native_window_xcb_get_dimensions(c->xcb_window, &win_px_w, &win_px_h);
	}
	if (win_px_w == 0 || win_px_h == 0) return false;

	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

	out_metrics->display_width_m = disp_w_m;
	out_metrics->display_height_m = disp_h_m;
	out_metrics->display_pixel_width = disp_px_w;
	out_metrics->display_pixel_height = disp_px_h;
	out_metrics->display_screen_left = disp_left;
	out_metrics->display_screen_top = disp_top;

	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;

	out_metrics->window_width_m = (float)win_px_w * pixel_size_x;
	out_metrics->window_height_m = (float)win_px_h * pixel_size_y;

	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;
	float win_center_px_x = disp_center_px_x;
	float win_center_px_y = disp_center_px_y;
	int32_t win_left = 0, win_top = 0;
	bool have_pos;
#ifdef DXR_HAVE_WL_GEOM
	if (have_wayland_geom) {
		// Monitor-relative DEVICE px + the runtime's resolved panel origin =
		// an absolute rect in the runtime's own space, so the subtraction
		// below (and vk_update_present_origin's) is exact by construction.
		have_pos = have_wlg_rect && !wl_off_panel;
		if (have_pos) {
			win_left = disp_left + wlg_left;
			win_top = disp_top + wlg_top;
		} else {
			// Off the panel: no position on it. Centred, so the frustum is
			// symmetric and only its aspect comes from the window.
			win_left = disp_left + ((int32_t)disp_px_w - (int32_t)win_px_w) / 2;
			win_top = disp_top + ((int32_t)disp_px_h - (int32_t)win_px_h) / 2;
		}
	} else
#endif
	{
		have_pos = have_app_window
		               ? comp_vk_native_window_xcb_query_screen_position(&c->xcb_handle, &win_left, &win_top)
		               : comp_vk_native_window_xcb_get_screen_position(c->xcb_window, &win_left, &win_top);
	}
	if (have_pos) {
		win_center_px_x = (float)(win_left - disp_left) + (float)win_px_w / 2.0f;
		win_center_px_y = (float)(win_top - disp_top) + (float)win_px_h / 2.0f;
	}
	out_metrics->window_screen_left = win_left;
	out_metrics->window_screen_top = win_top;

	out_metrics->window_center_offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	out_metrics->window_center_offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	out_metrics->valid = true;
	return true;
#else
	// Android: report the LIVE (orientation-aware) target surface extent in
	// pixels. The physical panel meters live in the runtime's xsysc->info (the
	// DP's get_display_dimensions is unreliable here — it can return 0), so we
	// populate pixels only and leave meters 0; the Kooima maps the physical
	// dims to this orientation (#499 portrait aspect). CNSDK weaves to the panel
	// regardless of orientation, so we only need the right aspect into Kooima.
	if (c->target == NULL) {
		return false;
	}
	uint32_t win_px_w = 0, win_px_h = 0;
	comp_vk_native_target_get_dimensions(c->target, &win_px_w, &win_px_h);
	if (win_px_w == 0 || win_px_h == 0) {
		return false;
	}
	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;
	out_metrics->display_pixel_width = win_px_w;   // fullscreen: window == display
	out_metrics->display_pixel_height = win_px_h;
	out_metrics->window_screen_left = 0;
	out_metrics->window_screen_top = 0;
	out_metrics->display_screen_left = 0;
	out_metrics->display_screen_top = 0;
	out_metrics->window_orientation = (struct xrt_quat){0, 0, 0, 1};
	// Meters left 0 (see above) — the caller derives them from xsysc->info.
	out_metrics->valid = true;

	/*
	 * PER-WINDOW Kooima, in-process (ADR-036 D6, epic #1031, #1034 in-process
	 * twin). With N windows on one panel every session composites into ITS OWN
	 * window, so the Kooima canvas is that window's physical rectangle — not
	 * the panel. Left display-scoped, a half-width window renders a frustum
	 * ~2x too wide whose off-axis skew is referenced to the panel centre, so
	 * two side-by-side cubes read as two independent centred views instead of
	 * one shared space seen through two apertures.
	 *
	 * Filling window_*_m + window_center_offset_* here is all it takes: the
	 * Kooima block in oxr_session.c already prefers those over the display
	 * dims, and rebases the render eyes to the window centre. Exactly the
	 * shape ipc_try_get_oop_view_poses uses out-of-process.
	 *
	 * Source is the rect the app publishes each frame via
	 * xrSetAndroidWindowGeometryDXR: physical screen pixels in the CURRENT
	 * rotation, y down, together with the panel extent in that same rotation.
	 * Both are needed — the runtime's own display info is the NATURAL-
	 * orientation panel (this device class is natively portrait and runs
	 * landscape) and a sub-panel window fits inside both orderings, so the
	 * held orientation is not recoverable from the rect alone. No rect (or a
	 * pre-#1037 app) → everything above stands unchanged.
	 */
	{
		int32_t win_x = 0, win_y = 0;
		uint32_t rect_w = 0, rect_h = 0, panel_w = 0, panel_h = 0;
		int32_t display_id = -1;
		uint64_t generation = 0;
		float pitch = 0.0f;
		if (c->sys_info_set && c->sys_info.display_pixel_width > 0 && c->sys_info.display_width_m > 0.0f) {
			// Square-pixel pitch from the NATIVE panel dims — orientation-
			// invariant, so it is valid against the current-rotation pixels.
			pitch = c->sys_info.display_width_m / (float)c->sys_info.display_pixel_width;
		}
		if (pitch > 0.0f && android_globals_get_window_screen_rect(&win_x, &win_y, &rect_w, &rect_h,
		                                                          &display_id, &panel_w, &panel_h,
		                                                          &generation) &&
		    rect_w > 0 && rect_h > 0 && panel_w > 0 && panel_h > 0) {
			out_metrics->window_pixel_width = rect_w;
			out_metrics->window_pixel_height = rect_h;
			out_metrics->display_pixel_width = panel_w;
			out_metrics->display_pixel_height = panel_h;
			out_metrics->window_screen_left = win_x;
			out_metrics->window_screen_top = win_y;
			out_metrics->display_width_m = (float)panel_w * pitch;
			out_metrics->display_height_m = (float)panel_h * pitch;
			out_metrics->window_width_m = (float)rect_w * pitch;
			out_metrics->window_height_m = (float)rect_h * pitch;

			const float win_center_x = (float)win_x + (float)rect_w * 0.5f;
			const float win_center_y = (float)win_y + (float)rect_h * 0.5f;
			// +x right in both frames; y is negated because screen pixels
			// are y-down and eye coordinates are y-up.
			out_metrics->window_center_offset_x_m = (win_center_x - (float)panel_w * 0.5f) * pitch;
			out_metrics->window_center_offset_y_m = -((win_center_y - (float)panel_h * 0.5f) * pitch);
			out_metrics->window_center_offset_z_m = 0.0f;

			// Lifecycle only (a window moved or resized), never per frame.
			if (generation != c->android_rect_generation_logged) {
				c->android_rect_generation_logged = generation;
				U_LOG_W("in-process Kooima: per-window rect=(%d,%d %ux%u)px panel=%ux%u "
				        "canvas=%.4fx%.4fm offset=(%.4f,%.4f)m (#1037/#1034)",
				        win_x, win_y, rect_w, rect_h, panel_w, panel_h,
				        (double)out_metrics->window_width_m,
				        (double)out_metrics->window_height_m,
				        (double)out_metrics->window_center_offset_x_m,
				        (double)out_metrics->window_center_offset_y_m);
			}
		}
	}
	return true;
#endif
}

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * Does this DP actually implement the (ADR-020, optional) `set_present_origin`
 * slot? Same struct_size + NULL test the
 * @ref xrt_display_processor_vk_set_present_origin wrapper performs before
 * dispatching — replicated here only so the honesty WARN below can stay silent
 * for a DP that is fed nothing either way (sim_display).
 */
static bool
vk_dp_has_present_origin_slot(const struct comp_vk_native_compositor *c)
{
	if (c->display_processor == NULL) {
		return false;
	}
	const struct xrt_display_processor_vk *xdp = (const struct xrt_display_processor_vk *)c->display_processor;
	const char *slot_end = (const char *)&xdp->set_present_origin + sizeof(xdp->set_present_origin);
	if (slot_end > (const char *)xdp + xdp->base.struct_size) {
		return false;
	}
	return xdp->set_present_origin != NULL;
}

/*!
 * X11 twin of the Wayland refusal in `comp_vk_native_wl_geom.c` (#1557): may the
 * X11 root coordinates this compositor reads be used as a **weave phase**?
 *
 * Only when the desktop rect the runtime resolved for the panel is the panel's
 * own native pixel size. `target_instance.c`'s `fill_display_desktop_info()`
 * already computes exactly that comparison and publishes it as
 * `xrt_system_compositor_info::display_desktop_rect_is_panel` (apps see it as
 * `XrDisplayDesktopInfoDXR::isPanelConfirmed`) — but until now nothing in the
 * runtime ACTED on it.
 *
 * Under XWayland at a non-unit scale the X screen is a fiction: this box reports
 * a 3456x2160 root for a 2880x1800 panel. Window positions read out of that root
 * are in logical, not physical, pixels, so an origin derived from them is wrong
 * by exactly the scale factor — and the display server resamples the surface on
 * its way to the panel anyway, which destroys a 1-pixel-period interlace pattern
 * outright. Feeding it was windowed weaving at a KNOWN-wrong phase; refusing it
 * leaves the DP display-scoped, which is the honest fallback and is what the
 * degradation ladder in docs/specs/runtime/wayland-window-geometry.md §3 already
 * promises for the Wayland side.
 *
 * Deliberately scoped to the PHASE feed only. The window-scoped Kooima /
 * `get_window_metrics` projection path is NOT gated on this flag: its units are
 * ratios of the same root coordinate space (window size and centre offset
 * against the display rect), which stay self-consistent under a uniformly
 * scaled root, and the flag is false on every dev box by construction anyway
 * (sim_display declares a 1920x1080 panel that no real desktop rect matches),
 * so gating projection on it would visibly change sim behaviour everywhere.
 */
static bool
vk_x11_present_origin_is_panel_native(struct comp_vk_native_compositor *c)
{
	if (c->sys_info_set && c->sys_info.display_desktop_rect_is_panel) {
		if (!c->warned_x11_origin_units) {
			c->warned_x11_origin_units = true;
			// One-shot, not per frame: says which way the gate went, so a
			// box that IS feeding a windowed phase can be told apart from
			// one that silently is not.
			U_LOG_I(
			    "X11 present origin accepted: panel desktop rect %ux%u == panel native size — "
			    "root coordinates are physical panel pixels, windowed weave phase is fed.",
			    c->sys_info.display_desktop_width, c->sys_info.display_desktop_height);
		}
		return true;
	}

	// Refused. WARN about the phase only when the DP would have consumed it —
	// sim_display has no set_present_origin slot, so nothing is fed with or
	// without this gate and a phase warning there would be pure noise. The
	// no-slot case still gets one INFO so the gate is observable on a dev box.
	if (!c->warned_x11_origin_units) {
		c->warned_x11_origin_units = true;
		const uint32_t dw = c->sys_info_set ? c->sys_info.display_desktop_width : 0u;
		const uint32_t dh = c->sys_info_set ? c->sys_info.display_desktop_height : 0u;
		const uint32_t pw = c->sys_info_set ? c->sys_info.display_pixel_width : 0u;
		const uint32_t ph = c->sys_info_set ? c->sys_info.display_pixel_height : 0u;
		if (vk_dp_has_present_origin_slot(c)) {
			U_LOG_W(
			    "X11 present origin refused: the panel's desktop rect (%ux%u) is not the panel's "
			    "native size (%ux%u), so root-window coordinates are not physical panel pixels and "
			    "cannot anchor the weave phase. Falling back to display-scoped weaving; set the 3D "
			    "display to 100%% scale, or run a real X11 session instead of XWayland, for "
			    "windowed weaving.",
			    dw, dh, pw, ph);
		} else {
			U_LOG_I(
			    "X11 present origin refused (desktop rect %ux%u != panel native %ux%u) — "
			    "display-scoped weaving. No phase warning: this display processor exposes no "
			    "set_present_origin slot, so nothing was being fed either way.",
			    dw, dh, pw, ph);
		}
	}
	return false;
}
#endif /* XRT_OS_LINUX_DESKTOP */

/*!
 * Windowed weaving (runtime#757 / LeiaSR#85): tell the DP where the app window's
 * client area sits on the 3D panel so it can anchor the interlacing phase there,
 * instead of assuming the window covers the panel from its top-left. The panel
 * origin is the window's client top-left minus the display's screen origin — both
 * already computed by @ref comp_vk_native_compositor_get_window_metrics (the same
 * source the Kooima window metrics use, so the framing and the weave phase agree).
 *
 * No-op unless the DP exposes the (ADR-020) `set_present_origin` slot; a
 * full-panel window (hosted, Android) yields origin (0,0) = display-scoped =
 * today's behavior. Sticky on the DP side, but we refresh it every weave (cheap)
 * so a dragged/moved window keeps a correct phase.
 */
#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
//! Defined further down, next to the X11 drag snap that shares it.
static bool
vk_snap_search_lattice(struct comp_vk_native_compositor *c,
                       struct xrt_display_processor_vk *vdp,
                       int32_t origin_x,
                       int32_t origin_y,
                       int32_t reach_x,
                       int32_t reach_y,
                       int32_t target_x,
                       int32_t target_y,
                       uint32_t q,
                       int32_t *out_x,
                       int32_t *out_y,
                       bool *out_exact);

//! Polls with an unchanged origin before a Wayland move counts as finished,
//! for a publisher too old to report `moving` (~100 ms at 60 Hz).
#define VK_WL_SETTLE_POLLS 6

//! Polls a drop-snap move request may take to apply before its landing is
//! judged (~0.5 s at 60 Hz). Every position change until then is ours.
#define VK_WL_VERIFY_POLLS 30

/*!
 * Snap a Wayland window onto the interlace lattice after the user drops it
 * (#1609).
 *
 * WHY IT IS A DIFFERENT SHAPE FROM X11. On X11 the app owns the drag and
 * snaps every step before the window moves, so the phase is never wrong. A
 * Wayland client cannot position itself at all: the move runs inside the
 * compositor's grab and the client only learns where the window landed. So the
 * snap happens ONCE, after the grab ends, and the move is asked of the
 * compositor through the geometry service's WindowPlacement1 — the same
 * extension that publishes the geometry. Until then the window simply weaves
 * at whatever phase the drop landed on, which is the pre-#1609 behaviour.
 *
 * WHO OWNS WHAT is unchanged (ADR-019): the display processor owns the lens
 * math and answers `snap_window_rect`; the runtime owns the policy — when to
 * snap, which positions are reachable, and whether to ask for the move.
 *
 * REACHABILITY. Mutter positions windows in integer LOGICAL pixels, so on a
 * monitor at scale `q` only every q-th device pixel is reachable — the same
 * sublattice problem XWayland's placement quantum creates, and the same
 * search answers it (@ref vk_snap_search_lattice). A fractional monitor scale
 * has no such lattice (positions round irregularly), so this refuses rather
 * than snap onto a position it cannot name.
 */
static void
vk_wayland_phase_snap(struct comp_vk_native_compositor *c)
{
	if (!c->use_wayland || c->wl_geom == NULL || c->display_processor == NULL) {
		return;
	}
	struct comp_vk_native_wl_window_rect wr = {0};
	if (!comp_vk_native_wl_geom_get_window_rect(c->wl_geom, &wr)) {
		return;
	}

	const int32_t cur_x = wr.left_px, cur_y = wr.top_px;

	/*
	 * Did the move we asked for LAND? (#1609 follow-up.) An accepted
	 * WindowPlacement1 call is not evidence that the window is where we asked:
	 * the compositor constrains a move to keep a window reachable, and a
	 * publisher that moved the FRAME while this lattice was computed for the
	 * CONTENT rect would land a constant bar-height off. So read the achieved
	 * origin back and say, in one line, what actually happened. Checked before
	 * anything else, so the move we caused is never mistaken for a new drag.
	 */
	if (c->wl_snap_verify_pending && wr.have_moving && wr.moving) {
		// The user grabbed it again before our move was judged: that is a new
		// drag, not our landing.
		c->wl_snap_verify_pending = false;
	}
	if (c->wl_snap_verify_pending) {
		/*
		 * The request is ASYNCHRONOUS (a D-Bus call into the shell), so the
		 * next poll usually still sees the drop position. Reading that as
		 * "landed 2 px off" and then taking the move when it did apply for
		 * a NEW drag is exactly how a drop ping-ponged on hardware: drop at
		 * A, ask B, "landed at A", window reaches B, "new drag from A",
		 * snap relative to A asks A, ... forever. So wait until the window
		 * reaches the target, or stops changing for a while, and treat
		 * every change in between as ours.
		 */
		const int32_t dx = cur_x - c->wl_snap_want_x;
		const int32_t dy = cur_y - c->wl_snap_want_y;
		const bool arrived = dx == 0 && dy == 0;
		const bool changed = cur_x != c->wl_snap_last_x || cur_y != c->wl_snap_last_y;
		c->wl_snap_last_x = cur_x;
		c->wl_snap_last_y = cur_y;
		if (!arrived) {
			if (changed) {
				c->wl_snap_verify_polls = 0; // still settling from our move
			}
			if (++c->wl_snap_verify_polls < VK_WL_VERIFY_POLLS) {
				return;
			}
		}
		c->wl_snap_verify_pending = false;
		if (dx == 0 && dy == 0) {
			U_LOG_W("phase snap: LANDED at (%d, %d) px, exactly where the lattice asked", cur_x, cur_y);
		} else {
			U_LOG_W(
			    "phase snap: asked for (%d, %d) px but the window LANDED at (%d, %d) — off by (%d, %d) "
			    "px. The weave is phased to where it actually is (the origin feed is read back every "
			    "frame), but the drop is not on the lattice. A constant offset the size of the title "
			    "bar means the compositor moved the FRAME where this asked for the CONTENT.",
			    c->wl_snap_want_x, c->wl_snap_want_y, cur_x, cur_y, dx, dy);
		}
		c->wl_snap_last_x = cur_x;
		c->wl_snap_last_y = cur_y;
		c->wl_snap_anchor_x = cur_x;
		c->wl_snap_anchor_y = cur_y;
		c->wl_snap_moving = false;
		c->wl_snap_still = 0;
		return;
	}

	if (!c->wl_snap_have_last) {
		c->wl_snap_have_last = true;
		c->wl_snap_last_x = cur_x;
		c->wl_snap_last_y = cur_y;
		c->wl_snap_anchor_x = cur_x;
		c->wl_snap_anchor_y = cur_y;
		return;
	}

	const bool moved = cur_x != c->wl_snap_last_x || cur_y != c->wl_snap_last_y;
	if (moved) {
		if (!c->wl_snap_moving) {
			// Rising edge: the position BEFORE this move is the phase
			// reference the DP wants (the drag's origin).
			c->wl_snap_anchor_x = c->wl_snap_last_x;
			c->wl_snap_anchor_y = c->wl_snap_last_y;
			c->wl_snap_moving = true;
			c->wl_snap_tries = 0;
		}
		c->wl_snap_still = 0;
		c->wl_snap_last_x = cur_x;
		c->wl_snap_last_y = cur_y;
		return;
	}
	if (!c->wl_snap_moving) {
		return;
	}
	if (wr.have_moving && wr.moving) {
		// The user is still holding it: a paused drag is not a finished one.
		c->wl_snap_still = 0;
		return;
	}
	if (!wr.have_moving) {
		// Publisher too old to say — settle on stillness alone.
		if (++c->wl_snap_still < VK_WL_SETTLE_POLLS) {
			return;
		}
		if (!c->warned_wl_snap_grab) {
			c->warned_wl_snap_grab = true;
			U_LOG_W(
			    "phase snap: the geometry service does not report interactive grabs "
			    "(publisher older than version 3), so a drop is detected from %u still frames "
			    "instead. Update the window-geometry@displayxr.org GNOME Shell extension.",
			    VK_WL_SETTLE_POLLS);
		}
	}
	c->wl_snap_moving = false;
	c->wl_snap_still = 0;

	/*
	 * ONE OWNER PER DROP. When the drag ran on the compositor's drag lattice
	 * and ended on it, the lattice already chose this position with the same
	 * display-processor oracle. A second opinion here can only name a
	 * different phase-correct neighbour (the two use different origins), and
	 * two owners of the last 2 px is a visible jitter at the end of a drag.
	 */
	if (wr.lattice_drop) {
		U_LOG_I("phase snap: dropped at (%d, %d) px on the drag lattice — accepted as is", cur_x, cur_y);
		return;
	}

	/*
	 * Reachability at ANY scale (#1609). The compositor places windows at
	 * integer LOGICAL positions and Mutter draws each at
	 * round-half-away((content - monitor) * scale) device px — the same
	 * u_wl_logical_to_px this provider already reports the origin with. So a
	 * logical move m lands at a KNOWN device position, and the search below
	 * runs over logical moves. At an integer scale q that is exactly the old
	 * "multiples of q" lattice; at 1.5 or 1.6667 it is the irregular but
	 * equally known set the old code refused.
	 */
	const double scale = (double)wr.scale;
	if (!(scale > 0.0)) {
		return;
	}

	struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)c->display_processor;

	// The display processor's OWN answer, unconstrained by what a window can
	// reach. Logged next to the reachable one because the difference is the
	// whole question on a scaled output: a 200 % monitor can only place a
	// window on EVEN device pixels, so a phase that wants an odd one cannot be
	// reached by moving at all.
	int32_t dp_x = cur_x, dp_y = cur_y;
	const bool dp_answered =
	    xrt_display_processor_vk_snap_window_rect(vdp, c->wl_snap_anchor_x, c->wl_snap_anchor_y, cur_x, cur_y,
	                                              &dp_x, &dp_y);

	// DXR_WL_SNAP_PROBE=1: ask the DP which nearby positions it considers
	// phase-correct and print the two axes. Pure queries, no moves, once per
	// drop. This is what turns "the lattice is/isn't reachable" from an
	// argument into a measurement: it shows the period AND the parity.
	{
		static int probe = -1;
		if (probe < 0) {
			const char *e = getenv("DXR_WL_SNAP_PROBE");
			probe = (e != NULL && e[0] == '1') ? 1 : 0;
		}
		if (probe == 1) {
			char xs[192] = {0}, ys[192] = {0};
			size_t xn = 0, yn = 0;
			for (int32_t d = -8; d <= 8; d++) {
				int32_t rx = cur_x + d, ry = cur_y;
				if (xrt_display_processor_vk_snap_window_rect(vdp, c->wl_snap_anchor_x,
				                                             c->wl_snap_anchor_y, cur_x + d, cur_y,
				                                             &rx, &ry) &&
				    rx == cur_x + d && xn + 8 < sizeof(xs)) {
					xn += (size_t)snprintf(xs + xn, sizeof(xs) - xn, "%s%d", xn ? "," : "", d);
				}
				int32_t px = cur_x, py = cur_y + d;
				if (xrt_display_processor_vk_snap_window_rect(vdp, c->wl_snap_anchor_x,
				                                             c->wl_snap_anchor_y, cur_x, cur_y + d,
				                                             &px, &py) &&
				    py == cur_y + d && yn + 8 < sizeof(ys)) {
					yn += (size_t)snprintf(ys + yn, sizeof(ys) - yn, "%s%d", yn ? "," : "", d);
				}
			}
			// Per AXIS on purpose: an offset counts when the DP leaves THAT
			// coordinate alone, whatever it does with the other one. Requiring
			// both at once reports "none" for an axis the DP is happy with
			// merely because the other axis is off its lattice.
			U_LOG_W(
			    "snap probe at (%d, %d) px, scale %.4f: DP-accepted dx offsets [%s]; dy offsets "
			    "[%s]. Only the device offsets a whole-logical-pixel move produces at this scale are "
			    "reachable by moving the window.",
			    cur_x, cur_y, scale, xs[0] != '\0' ? xs : "none", ys[0] != '\0' ? ys : "none");
		}
	}

	int32_t sx = cur_x, sy = cur_y;
	int32_t mdx = 0, mdy = 0;
	bool exact = false;
	if (!dp_answered) {
		return; // the DP does not snap; nothing to improve
	}
	{
		// Phase reference: where the move began (the anchor). Candidates: the
		// logical moves nearest the DP's own answer, in the same ring order
		// the X11 search uses (49 within 3 logical px).
		const int32_t bx = (int32_t)lround((double)(dp_x - cur_x) / scale);
		const int32_t by = (int32_t)lround((double)(dp_y - cur_y) / scale);
		const uint32_t n = u_x11_lattice_candidate_count(3);
		for (uint32_t k = 0; k < n && !exact; k++) {
			int32_t i = 0, j = 0;
			u_x11_lattice_candidate(k, &i, &j);
			const int32_t mx = bx + i, my = by + j;
			const int32_t px = u_wl_logical_to_px(wr.content_logical_x + mx - wr.mon_logical_x, scale);
			const int32_t py = u_wl_logical_to_px(wr.content_logical_y + my - wr.mon_logical_y, scale);
			int32_t rx = px, ry = py;
			if (xrt_display_processor_vk_snap_window_rect(vdp, c->wl_snap_anchor_x, c->wl_snap_anchor_y, px,
			                                              py, &rx, &ry) &&
			    rx == px && ry == py) {
				exact = true;
				sx = px;
				sy = py;
				mdx = mx;
				mdy = my;
			}
		}
	}
	if (!exact) {
		/*
		 * No REACHABLE position near the DP's answer is phase-correct. Moving
		 * the window somewhere else just as misphased buys nothing, so
		 * decline. The runtime keeps feeding the TRUE origin, so the weave is
		 * still phased for where the window actually is.
		 */
		U_LOG_W(
		    "phase snap: NOT MOVING — no reachable position is phase-correct. The display processor "
		    "wants (%d, %d) px, and no logical move within 3 px of it lands on a device position it "
		    "accepts at scale %.4f (from (%d, %d)). The weave keeps the phase it was dropped on. (Run "
		    "with DXR_WL_SNAP_PROBE=1 to see which offsets the DP accepts.)",
		    dp_x, dp_y, scale, cur_x, cur_y);
		return;
	}
	if (mdx == 0 && mdy == 0) {
		U_LOG_I("phase snap: dropped at (%d, %d) px, already on the lattice", cur_x, cur_y);
		return;
	}
	if (c->wl_snap_tries >= 2) {
		return; // the compositor is not honouring it; do not oscillate
	}
	c->wl_snap_tries++;

	const bool ok =
	    comp_vk_native_wl_geom_move_window(c->wl_geom, wr.frame_logical_x + mdx, wr.frame_logical_y + mdy);
	U_LOG_W(
	    "phase snap: drop at (%d, %d) px, DP wants (%d, %d) -> reachable phase-correct (%d, %d) at scale "
	    "%.4f; asking the compositor to move the window by (%d, %d) logical px%s",
	    cur_x, cur_y, dp_x, dp_y, sx, sy, scale, mdx, mdy,
	    ok ? ""
	       : " — REFUSED, the window keeps the phase it was dropped on (a drop at a screen edge is "
	         "clamped by the compositor; the origin feed stays truthful either way)");
	if (ok) {
		// Verify the landing on the next poll rather than assume it.
		c->wl_snap_verify_pending = true;
		c->wl_snap_verify_polls = 0;
		c->wl_snap_want_x = sx;
		c->wl_snap_want_y = sy;
	}
}
#endif // XRT_OS_LINUX_DESKTOP && XRT_HAVE_WAYLAND && DXR_HAVE_WL_GEOM

#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
/*!
 * #2071: the window-geometry publisher's bus name gained an owner again — it
 * came back after a lock screen (extensions older than version 14 are disabled
 * there), a shell restart or a re-enable, or it first came up after this window.
 *
 * The provider already dropped its cache, re-took GetWindows and renewed move
 * sync on that edge. Everything THIS compositor derived from the old publisher
 * is re-synced here, once, so a session that lives across the gap never keeps
 * a phase reasoned from before it:
 *
 *  - present origin: the baseline is forgotten, so the next weave re-feeds
 *    the DP's set_present_origin from the fresh snapshot and logs it (the
 *    feed itself runs every weave; this guarantees the INFO line and that the
 *    jump is not mistaken for a drag by the #912 drag-shallow clamp);
 *  - the 1:1 gate (vk_linux_update_surface_not_1to1) runs right after this,
 *    on the fresh snapshot, and its one-shot "nothing to measure" /
 *    off-panel lines are re-armed so a still-missing rect says so again;
 *  - weave phase: a drop-snap verification in flight is abandoned (its target
 *    came from the old publisher), and the gap is treated as a move from the
 *    last position seen before it — so when the snapshot says the window is
 *    still, the drop path re-asks the DP (snap_window_rect) and moves the
 *    window onto the lattice if the gap left it off;
 *  - move sync: the frame tag is re-sent with the next presented frame and
 *    the extension's sync state is re-logged.
 *
 * One WARN per event. Never per frame: the generation moves only on a
 * NameOwnerChanged.
 */
static void
vk_wl_geom_resync_if_publisher_reappeared(struct comp_vk_native_compositor *c)
{
	if (!c->use_wayland || c->wl_geom == NULL) {
		return;
	}
	const uint32_t gen = comp_vk_native_wl_geom_publisher_generation(c->wl_geom);
	if (gen == c->wl_geom_publisher_gen_seen) {
		return;
	}
	c->wl_geom_publisher_gen_seen = gen;

	// Move sync owns the drop when the extension syncs this window: there is
	// no drop snap to re-arm then, only the tag below.
	const bool synced = c->wl_move_sync != NULL && c->wl_ms.active;
	const bool rearm_snap = c->wl_snap_have_last && !synced;

	U_LOG_W(
	    "wl_geom: publisher reappeared — re-syncing geometry (#2071): present origin re-fed, 1:1 gate re-run, "
	    "weave phase %s (%d, %d), move-sync tag %s (publisher generation %u)",
	    rearm_snap ? "re-snap armed from the last position seen before the gap" : "baseline kept at",
	    c->wl_snap_last_x, c->wl_snap_last_y, c->wl_move_sync != NULL ? "re-sent" : "n/a", gen);

	c->have_last_present_origin = false;
	c->warned_1to1_unknown = false;
	c->warned_wl_window_off_panel = false;

	c->wl_snap_verify_pending = false;
	c->wl_snap_still = 0;
	c->wl_snap_tries = 0;
	if (rearm_snap) {
		c->wl_snap_anchor_x = c->wl_snap_last_x;
		c->wl_snap_anchor_y = c->wl_snap_last_y;
		c->wl_snap_moving = true;
	} else if (!c->wl_snap_have_last) {
		c->wl_snap_moving = false;
	}

	comp_vk_native_wl_move_sync_resync(c->wl_move_sync);
	c->wl_ms.logged_active = false;
}

/*!
 * TEST HOOK, off by default (extension v10 harness): DXR_WL_TEST_TAG
 *   off               never map the frame tag — a move-synced process that
 *                     tags no commit (a present-owner showing only 2D)
 *   toggle:ON_MS:OFF_MS  map it for ON_MS, then unmap it for OFF_MS, repeating
 *                     (a 3D element scrolling in and out of view mid-drag)
 * The registration (EnableMoveSync) is unchanged. Never for a real session.
 *
 * @return whether the hook allows the tag to be mapped right now.
 */
static bool
vk_wl_move_sync_test_tag_allowed(void)
{
	static int mode = -1; // 0 = no hook, 1 = off, 2 = toggle
	static int64_t on_ms = 0, off_ms = 0;
	if (mode < 0) {
		mode = 0;
		const char *e = getenv("DXR_WL_TEST_TAG");
		int a = 0, b = 0;
		if (e != NULL && strcmp(e, "off") == 0) {
			mode = 1;
		} else if (e != NULL && sscanf(e, "toggle:%d:%d", &a, &b) == 2 && a > 0 && b > 0) {
			mode = 2;
			on_ms = a;
			off_ms = b;
		}
		if (mode != 0) {
			U_LOG_W("DXR_WL_TEST_TAG=%s: the frame tag is %s (test hook)", e,
			        mode == 1 ? "never mapped" : "toggled");
		}
	}
	if (mode == 0) {
		return true;
	}
	if (mode == 1) {
		return false;
	}
	const int64_t t_ms = (int64_t)(os_monotonic_get_ns() / 1000000);
	return t_ms % (on_ms + off_ms) < on_ms;
}

/*!
 * #1748 move sync, per weave: remember the position THIS weave is woven for
 * (the snapshot vk_get_window_metrics just used, not a newer one) so the
 * present can tag its commit with it, and publish whether a move is running
 * for the repaint loop's per-refresh fill.
 *
 * @return true when the extension syncs this window right now: nothing is
 *         snapped then, during a drag or at the drop — every frame is shown
 *         where it was woven for. False = the drag-lattice path, unchanged
 *         (no extension support, DXR_WL_MOVE_SYNC=0, or the extension has
 *         not accepted the registration yet / again).
 */
static bool
vk_wl_move_sync_note_weave(struct comp_vk_native_compositor *c)
{
	c->wl_ms.have_pending = false;
	c->wl_ms.last_weave_ns = os_monotonic_get_ns();
	if (c->wl_move_sync == NULL || !c->use_wayland) {
		c->wl_ms.active = false;
		c->wl_ms.moving = false;
		return false;
	}
	struct comp_vk_native_wl_window_rect wr = {0};
	if (!comp_vk_native_wl_geom_last_rect(c->wl_geom, &wr)) {
		c->wl_ms.moving = false;
		return c->wl_ms.active;
	}
	// A window that covers its monitor (fullscreen) is never dragged; keep
	// its surface single so mutter can scan it out directly.
	const bool covers_monitor = wr.left_px == 0 && wr.top_px == 0 && wr.width_px == wr.monitor_width_px &&
	                            wr.height_px == wr.monitor_height_px;
	comp_vk_native_wl_move_sync_set_mapped(c->wl_move_sync, !covers_monitor && vk_wl_move_sync_test_tag_allowed());
	c->wl_ms.have_pending = true;
	c->wl_ms.pending_x = wr.content_logical_x;
	c->wl_ms.pending_y = wr.content_logical_y;
	if (wr.move_sync != c->wl_ms.active || !c->wl_ms.logged_active) {
		c->wl_ms.logged_active = true;
		U_LOG_W("wl_move_sync: the window-geometry extension %s this window (#1748)",
		        wr.move_sync ? "move-syncs" : "does NOT move-sync - drag lattice for");
	}
	c->wl_ms.active = wr.move_sync;
	c->wl_ms.moving = wr.move_sync && wr.have_moving && wr.moving;
	return wr.move_sync;
}

/*!
 * Take the position the weave in progress is woven for (see note_weave), into
 * the caller's own storage: the fill fence-park releases c->mutex before its
 * present, and another weave may note its own position meanwhile.
 */
static void
vk_wl_move_sync_take(struct comp_vk_native_compositor *c, bool *have, int32_t *x, int32_t *y)
{
	*have = c->wl_ms.have_pending;
	*x = c->wl_ms.pending_x;
	*y = c->wl_ms.pending_y;
	c->wl_ms.have_pending = false;
}

//! Tag the commit the next present makes. Immediately before it, under the lock.
static void
vk_wl_move_sync_tag_present(struct comp_vk_native_compositor *c, bool have, int32_t x, int32_t y)
{
	if (have && c->wl_move_sync != NULL) {
		comp_vk_native_wl_move_sync_tag(c->wl_move_sync, x, y);
	}
}

/*!
 * #1748: a move-sync window advances on screen only when a frame woven for
 * its new position lands, so while a move is running every display refresh
 * should carry one. The app fills the slots it makes; this says a repaint
 * should fill the one it is missing: a move is running and no weave has
 * chosen an origin for most of a refresh period. Bypasses the repaint quiet
 * gate (which exists to keep fills away from a PACED app's slots — during a
 * drag the point is the opposite) but never app_frame_in_progress or the
 * submit window, and never more than one weave per period, so the FIFO
 * queue — the drag's lag — does not grow.
 */
static bool
vk_wl_move_fill_due(const struct comp_vk_native_compositor *c, uint64_t period_ns)
{
	static int fill = -1;
	if (fill < 0) {
		const char *e = getenv("DXR_WL_MOVE_SYNC_FILL");
		fill = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	if (fill == 0 || c->wl_move_sync == NULL || !c->wl_ms.moving) {
		return false;
	}
	const uint64_t last = c->wl_ms.last_weave_ns;
	const uint64_t now = os_monotonic_get_ns();
	return last == 0 || now - last >= period_ns - period_ns / 8;
}
#else
static void
vk_wl_move_sync_take(struct comp_vk_native_compositor *c, bool *have, int32_t *x, int32_t *y)
{
	(void)c;
	*have = false;
	*x = 0;
	*y = 0;
}
static void
vk_wl_move_sync_tag_present(struct comp_vk_native_compositor *c, bool have, int32_t x, int32_t y)
{
	(void)c;
	(void)have;
	(void)x;
	(void)y;
}
static bool
vk_wl_move_fill_due(const struct comp_vk_native_compositor *c, uint64_t period_ns)
{
	(void)c;
	(void)period_ns;
	return false;
}
#endif

#ifdef XRT_OS_ANDROID
/*!
 * Pick the window rect the weave is fed THIS frame: the published one when its
 * extent matches the target being woven, else the last one that did.
 *
 * The rect and the target reach this point down two different paths: MonadoView
 * publishes the rect from its UI thread the moment surfaceChanged reports the
 * new size, while the swapchain is only recreated at the next acquire that sees
 * the surface's currentExtent move — and on a resume the surface can move FIRST
 * (the WSI reports the new extent a frame before Java's surfaceChanged). Resuming
 * a phone under the lock-screen status bar toggles the window 0,0 1080x2400 <->
 * 0,99 1080x2301 two or three times in two seconds, and on every toggle the DP
 * got a few frames of the NEW origin over the OLD-size target (or the reverse).
 * The Leia DP anchors the lenticular phase on (rect origin, target height) —
 * CNSDK turns it into a bottom origin of panel_h - target_h - y — so a 99-row
 * disagreement is a visibly wrong weave on those frames.
 *
 * The rule: origin and extent are a MATCHED PAIR. While the newest rect's
 * extent disagrees with the target, keep feeding the last rect that agreed —
 * that is the geometry the buffers still being presented were laid out for —
 * and switch the moment the target catches up.
 *
 * BOUNDED (@p hold_ns). A configuration in which the rect extent legitimately
 * never equals the target would otherwise freeze the origin forever; if the
 * hold expires the published rect is fed as before and the gate stays off until
 * a coherent pair is seen again. Transposed extents count as matching: under
 * Android pre-rotation the landscape target is panel-native portrait while the
 * rect is in the current orientation (comp_vk_native_target.cpp, LOXR-730).
 * No target (the shared-texture branch) means nothing to pair with: pass-through.
 */
static void
vk_android_rect_for_weave(struct comp_vk_native_compositor *c,
                          uint64_t generation,
                          int32_t *x,
                          int32_t *y,
                          uint32_t *w,
                          uint32_t *h,
                          int32_t *display_id,
                          uint32_t *disp_w,
                          uint32_t *disp_h)
{
	const uint64_t hold_ns = 250ull * U_TIME_1MS_IN_NS;
	uint32_t tw = 0, th = 0;
	if (c->target != NULL) {
		comp_vk_native_target_get_dimensions(c->target, &tw, &th);
	}
	const bool coherent = tw == 0 || th == 0 || (*w == tw && *h == th) || (*w == th && *h == tw);

	if (coherent) {
		if (c->android_rect_coherent.hold_generation != 0) {
			const uint64_t held_ms =
			    (os_monotonic_get_ns() - c->android_rect_coherent.hold_since_ns) / U_TIME_1MS_IN_NS;
			c->android_rect_coherent.corrections++;
			// One line per correction (a window toggle), never per frame;
			// after the first few, INFO so a resize-drag cannot flood.
			if (c->android_rect_coherent.corrections <= 4) {
				U_LOG_W(
				    "WINDOW_RECT: held %d,%d %ux%u for %llu ms until the target caught up with "
				    "%d,%d %ux%u (target %ux%u) — origin/extent fed as a matched pair",
				    c->android_rect_coherent.x, c->android_rect_coherent.y, c->android_rect_coherent.w,
				    c->android_rect_coherent.h, (unsigned long long)held_ms, *x, *y, *w, *h, tw, th);
			} else {
				U_LOG_I("WINDOW_RECT: held a rect for %llu ms until the target matched %ux%u",
				        (unsigned long long)held_ms, tw, th);
			}
		}
		c->android_rect_coherent.valid = true;
		c->android_rect_coherent.bypass = false;
		c->android_rect_coherent.hold_generation = 0;
		c->android_rect_coherent.x = *x;
		c->android_rect_coherent.y = *y;
		c->android_rect_coherent.w = *w;
		c->android_rect_coherent.h = *h;
		c->android_rect_coherent.display_id = *display_id;
		c->android_rect_coherent.disp_w = *disp_w;
		c->android_rect_coherent.disp_h = *disp_h;
		return;
	}

	if (!c->android_rect_coherent.valid || c->android_rect_coherent.bypass) {
		return; // nothing coherent to hold, or the gate is off: feed as published
	}

	const uint64_t now = os_monotonic_get_ns();
	if (c->android_rect_coherent.hold_generation == 0) {
		c->android_rect_coherent.hold_since_ns = now;
	}
	c->android_rect_coherent.hold_generation = generation;

	if (now - c->android_rect_coherent.hold_since_ns >= hold_ns) {
		U_LOG_W(
		    "WINDOW_RECT: rect %d,%d %ux%u never matched the %ux%u target within %llu ms — "
		    "feeding it as published",
		    *x, *y, *w, *h, tw, th, (unsigned long long)(hold_ns / U_TIME_1MS_IN_NS));
		c->android_rect_coherent.bypass = true;
		c->android_rect_coherent.hold_generation = 0;
		return;
	}

	*x = c->android_rect_coherent.x;
	*y = c->android_rect_coherent.y;
	*w = c->android_rect_coherent.w;
	*h = c->android_rect_coherent.h;
	*display_id = c->android_rect_coherent.display_id;
	*disp_w = c->android_rect_coherent.disp_w;
	*disp_h = c->android_rect_coherent.disp_h;
}
#endif

#ifdef XRT_OS_WINDOWS
/*!
 * ADR-060 (#2721): the present origin a bound texture session's primary DP is
 * fed, from metrics @p m that the weave-path resolve framed to the target.
 *
 * - Windowless primary DP: the target's origin relative to the DP's screen
 *   (its registry entry) — what the D3D tiers hand set_present_origin.
 * - Anchor fallback: today's value, byte for byte — the windowHandle's client
 *   origin relative to the panel. The windowed DP phases from that window;
 *   a target inset from it is woven at the anchor's phase (this tier has no
 *   padded weave yet, unlike D3D11 / D3D12), so that is WARNed once per
 *   episode.
 * - Neither: false (no window to phase from; the weave stays display-scoped).
 */
static bool
vk_tt_present_origin(struct comp_vk_native_compositor *c, const struct xrt_window_metrics *m, int *ox, int *oy)
{
	if (c->tt.windowless) {
		const struct comp_texture_target_resolved r = c->tt.weave_r;
		int32_t x = 0, y = 0;
		comp_texture_target_present_origin(&r, c->tt.panel_left, c->tt.panel_top, &x, &y);
		*ox = x;
		*oy = y;
		if (!c->tt.origin_logged) {
			c->tt.origin_logged = true;
			U_LOG_W(
			    "ADR-060: windowless texture DP phased from present origin (%d,%d) — target at (%d,%d) "
			    "%ux%u, screen at (%d,%d)",
			    x, y, r.screen.x, r.screen.y, r.screen.w, r.screen.h, c->tt.panel_left, c->tt.panel_top);
		}
		return true;
	}
	if (!c->tt.anchor_fallback || c->hwnd == NULL) {
		return false;
	}
	POINT anchor;
	if (!comp_texture_target_client_origin_win32(c->hwnd, &anchor, NULL)) {
		return false;
	}
	*ox = (int)anchor.x - m->display_screen_left;
	*oy = (int)anchor.y - m->display_screen_top;
	const bool offset = m->window_screen_left != (int32_t)anchor.x || m->window_screen_top != (int32_t)anchor.y;
	if (offset && !c->tt.anchor_offset_warned) {
		c->tt.anchor_offset_warned = true;
		U_LOG_W(
		    "ADR-060: target at (%d,%d) is not at the windowHandle anchor's client origin (%d,%d) — the "
		    "windowed DP phases from the anchor, so the weave phase is off by the target's offset "
		    "(no padded anchor weave on the Vulkan tier)",
		    m->window_screen_left, m->window_screen_top, (int)anchor.x, (int)anchor.y);
	} else if (!offset) {
		c->tt.anchor_offset_warned = false; // one WARN per episode
	}
	return true;
}
#endif

static void
vk_update_present_origin(struct comp_vk_native_compositor *c)
{
	if (c->display_processor == NULL) {
		return;
	}

#ifdef XRT_OS_ANDROID
	/*
	 * Android takes the D6 route instead of set_present_origin: the DP needs
	 * the window's full on-panel RECT (x, y, w, h, display_id), because a pure
	 * window MOVE raises no resize and SurfaceFlinger repositions the layer
	 * with the old buffer — nothing else in the pipeline can see it. Same feed
	 * the out-of-process path makes in comp_multi_system.c's
	 * update_window_screen_rect (#1033), from the same android_globals sink;
	 * in-process the publisher is the app's own
	 * xrSetAndroidWindowGeometryDXR (#1037).
	 *
	 * Sticky on the DP side, but re-asserted whenever the rect changes: a DP
	 * recreated mid-session then never misses the origin. No rect published →
	 * the DP stays display-scoped, exactly the behaviour that shipped before.
	 */
	{
		int32_t x = 0, y = 0, display_id = -1;
		uint32_t w = 0, h = 0, disp_w = 0, disp_h = 0;
		uint64_t generation = 0;
		if (android_globals_get_window_screen_rect(&x, &y, &w, &h, &display_id, &disp_w, &disp_h,
		                                           &generation)) {
			if (generation != c->android_rect_generation_fed) {
				c->android_rect_generation_fed = generation;
				// Lifecycle event (a window moved/resized), never per frame.
				U_LOG_W("WINDOW_RECT: in-process window %d,%d %ux%u display %d panel %ux%u "
				        "(#1037/#1033)",
				        x, y, w, h, display_id, disp_w, disp_h);
			}
			vk_android_rect_for_weave(c, generation, &x, &y, &w, &h, &display_id, &disp_w, &disp_h);
			xrt_display_processor_vk_set_window_screen_rect(
			    (struct xrt_display_processor_vk *)c->display_processor, x, y, w, h, display_id);
			/*
			 * The panel size in the CURRENT orientation, from the same
			 * site and the same display_id so the two always agree. A
			 * windowed weave needs it to know which panel dimension is
			 * "height" right now; a vendor SDK may only report
			 * orientation-blind native metrics, and deriving it from the
			 * window's aspect is wrong whenever the window's shape
			 * disagrees with the panel's.
			 */
			if (disp_w != 0 && disp_h != 0) {
				xrt_display_processor_vk_set_panel_size(
				    (struct xrt_display_processor_vk *)c->display_processor, disp_w, disp_h,
				    display_id);
			}
		}
	}
	return;
#endif

	struct xrt_window_metrics m;
	if (!vk_get_window_metrics(c, &m, false, /* for_locate */ false) || !m.valid) {
		// No live window metrics (headless / no window) — leave the DP
		// display-scoped (its present origin defaults to (0,0)).
		return;
	}
	// Cache the client-area SIZE from this metrics read, so vk_dp_canvas_rect()
	// can report the real canvas without a second window-system round trip (it
	// runs a few lines later on every weave). Done BEFORE any phase gate below,
	// because the canvas is geometry inside the target and has nothing to do
	// with whether the ORIGIN is expressed in trustworthy units.
	if (m.window_pixel_width > 0 && m.window_pixel_height > 0) {
		c->last_window_px_w = m.window_pixel_width;
		c->last_window_px_h = m.window_pixel_height;
		c->have_last_window_size = true;
#ifdef VK_NATIVE_HAVE_SEGMENTS
		// Multi-screen M2: the window's desktop rect, for the segment table.
		// X11 root coordinates are desktop-absolute — the same space the
		// screen registry's RandR rects are in. Windows (M6): the client
		// area from ClientToScreen, device px — every DisplayXR executable
		// is per-monitor DPI aware (#1201), the registry's monitor space.
		// Native Wayland: vk_wl_seg_place owns it (this rect is the panel's
		// origin plus a monitor-relative offset, not a desktop rect).
#ifdef XRT_HAVE_WAYLAND
		if (!c->use_wayland)
#endif
		{
			c->seg_window.x = m.window_screen_left;
			c->seg_window.y = m.window_screen_top;
			c->seg_window.w = m.window_pixel_width;
			c->seg_window.h = m.window_pixel_height;
			c->have_seg_window = true;
		}
#endif
	}

	/*
	 * Feed the window's TRUE origin, always. The runtime never quantises it.
	 *
	 * There WAS a "belt-and-braces" snap here (#1588), on the theory that
	 * re-snapping a fed origin could only ever correct a metrics read that
	 * caught an already-snapped window mid-flight. Hardware said otherwise: on
	 * the DS1 with a real Leia DP, a 16-step drag fed an origin that differed
	 * from the true window origin on 12 of 13 logged moves, by up to 2 px — e.g.
	 * window at panel-relative (726, 314), weaver told (726, 316). That is pure
	 * phase error against the lens, the exact failure the block's own comment
	 * described and claimed to avoid.
	 *
	 * It could not have worked. It anchored each snap at its OWN previous
	 * output, not at the drag origin the window owner used, so it ran a second
	 * snap chain whose reference drifted away from the app's; and it had no way
	 * to tell "our read caught the window mid-flight" from "the window is
	 * genuinely off-lattice", which is the premise the guard needed and cannot
	 * have. Only the window owner knows where the window is going, so only the
	 * window owner may snap it — through
	 * comp_vk_native_compositor_snap_window_rect / xrWeaveSnapWindowRectDXR,
	 * before it moves. The compositor's job is to report where the window
	 * actually is.
	 */
	int ox = m.window_screen_left - m.display_screen_left;
	int oy = m.window_screen_top - m.display_screen_top;
#ifdef XRT_OS_WINDOWS
	if (vk_tt_bound(c) && !vk_tt_present_origin(c, &m, &ox, &oy)) {
		return; // bound, no windowless DP and no anchor: display-scoped, nothing to feed
	}
#endif
	// Origin changed ⟹ the window is being dragged: have the target clamp
	// its bridge queue shallow so the weave phase sampled here is still
	// where the window IS when the frame reaches glass (#912 drag-shallow;
	// repro was 3D stutter on avatar RMB-move at governor depth 2-3).
	if (c->have_last_present_origin && c->target != NULL &&
	    (ox != c->last_present_origin_x || oy != c->last_present_origin_y)) {
		comp_vk_native_target_note_origin_motion(c->target);
		/*
		 * #1748 TEST HOOK, off by default: DXR_WL_TEST_STALL=N:MS sleeps MS
		 * ms on every N-th frame whose origin moved - a slow frame (MS about
		 * a refresh) or a stalled app (MS in the hundreds) in the middle of a
		 * drag, without a real workload.
		 */
		static int stall_every = -1, stall_ms = 0;
		static int stall_count = 0;
		if (stall_every < 0) {
			const char *e = getenv("DXR_WL_TEST_STALL");
			stall_every = 0;
			if (e != NULL && sscanf(e, "%d:%d", &stall_every, &stall_ms) != 2) {
				stall_every = 0;
			}
		}
		if (stall_every > 0 && stall_ms > 0 && ++stall_count % stall_every == 0) {
			U_LOG_W("DXR_WL_TEST_STALL: stalling this frame %d ms (test hook)", stall_ms);
			os_nanosleep((int64_t)stall_ms * 1000 * 1000);
		}
	}
	// On-change only (a drag produces a burst, a static window logs once): the
	// one line that lets an unattended run prove WHICH origin reached the weaver
	// — nothing downstream prints it (the DP setter stores it silently and the
	// SDK call logs only on failure). INFO, never WARN: this fires on every
	// pixel of a drag. It prints the window origin unmodified; there is no
	// "snapped from" variant any more, because a divergence here would be a bug,
	// not a feature to annotate.
	if (!c->have_last_present_origin || ox != c->last_present_origin_x || oy != c->last_present_origin_y) {
		U_LOG_I("present origin: (%d, %d) = window (%d, %d) %ux%u - panel (%d, %d) %ux%u", ox, oy,
		        m.window_screen_left, m.window_screen_top, m.window_pixel_width, m.window_pixel_height,
		        m.display_screen_left, m.display_screen_top, m.display_pixel_width, m.display_pixel_height);
	}
	c->last_present_origin_x = ox;
	c->last_present_origin_y = oy;
	c->have_last_present_origin = true;

#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND) && defined(DXR_HAVE_WL_GEOM)
	if (!vk_wl_move_sync_note_weave(c)) {
		// After the feed, never before it: the snap is about where the
		// window will be NEXT, and this frame's weave must use where it is
		// now (#1609).
		vk_wayland_phase_snap(c);
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	/*
	 * Phase-unit honesty, one arm each.
	 *
	 * X11 has no conversion available: root coordinates are whatever the
	 * server's root happens to be, and under XWayland at a non-unit scale that
	 * is a fiction with no published factor to undo it. So the X11 arm still
	 * REFUSES (vk_x11_present_origin_is_panel_native).
	 *
	 * Wayland used to refuse too, inside comp_vk_native_wl_geom_get_window_rect
	 * (#1557), and that is what left this path with no present origin at all on
	 * a scaled desktop (#1596). It no longer does: the payload carries the
	 * monitor rect and Mutter's fractional scale, so the origin is CONVERTED to
	 * device pixels at the provider boundary and arrives here already correct.
	 * What survives of that refusal is the part that was really about pixels
	 * rather than units — whether the buffer reaches glass unresampled — and
	 * that is @ref vk_linux_update_surface_not_1to1 (#1595), which stops the
	 * weave outright rather than merely withholding its phase. Gate on it here
	 * too so a degraded session cannot leave a stale origin latched on the DP.
	 */
#ifdef XRT_HAVE_WAYLAND
	const bool origin_from_x11 = !c->use_wayland;
#else
	const bool origin_from_x11 = true;
#endif
	if (vk_linux_collapsed_2d(c)) {
		return; // degraded to 2D (either arm, or auto-2D); there is no phase to anchor
	}
	if (origin_from_x11 && !vk_x11_present_origin_is_panel_native(c)) {
		return; // display-scoped weaving; the DP's origin stays (0,0)
	}
#endif

	xrt_display_processor_vk_set_present_origin((struct xrt_display_processor_vk *)c->display_processor,
	                                            ox, oy);
}

/*!
 * Forward a hardware 2D/3D request to whatever owns the panel (the DP, the
 * split's weaver, or a deferral until the DP exists). No hold check: the
 * session's entry point is @ref comp_vk_native_compositor_request_display_mode;
 * the runtime's own degrade calls this directly.
 */
static bool
vk_dp_request_display_mode(struct comp_vk_native_compositor *c, bool enable_3d)
{
	// #2247: the session's DP weaves the primary screen; while the window has
	// wholly left it, that screen stays 2D (the weave restores the session's
	// mode when it returns). The split's weaver applies its own gate.
	// #2671: likewise while the window is hidden; the visibility callback
	// restores the session's choice when it is seen again.
	const bool dp_3d = enable_3d && !c->seg_primary_uncovered && !vk_window_hidden(c);
	U_LOG_W("HW3D_DBG vk_native request enable_3d=%d dp=%p has_slot=%d slot=%p", (int)enable_3d,
	        (void *)c->display_processor,
	        c->display_processor ? (int)XRT_DP_HAS_SLOT(c->display_processor, request_display_mode) : -1,
	        c->display_processor ? (void *)c->display_processor->request_display_mode : NULL);
#ifdef XRT_OS_WINDOWS
	{
		// ADR-047 Amendment 2: never call into a primary DP being swapped.
		os_mutex_lock(&c->dp_swap_mutex);
		struct xrt_display_processor *dp = c->display_processor;
		const bool ok = dp != NULL && xrt_display_processor_request_display_mode(dp, dp_3d);
		os_mutex_unlock(&c->dp_swap_mutex);
		if (dp != NULL) {
			return ok;
		}
	}
#else
	if (c->display_processor != NULL) {
		return xrt_display_processor_request_display_mode(c->display_processor, dp_3d);
	}
#endif
#ifdef XRT_OS_WINDOWS
	// #918 VK-1: the split's D3D11 weaver owns the panel's 2D/3D state.
	if (c->split != NULL) {
		return comp_hub_d3d11_request_display_mode(c->split, enable_3d);
	}
#endif
	// No display processor yet. If THIS compositor will create one (it has a
	// factory; creation is lazy, with the first target) keep the wish and apply
	// it then, reporting success so the session's belief tracks the wish that
	// WILL be honoured. If it never will (Android in-process: the weaving DP
	// belongs to the multi-compositor behind us) say so, so the session falls
	// through to the compositor that owns the panel.
	if (!c->dp_factory_available) {
		U_LOG_W("HW3D_DBG vk_native: no display processor and no factory — not ours");
		return false;
	}
	c->hw3d_request_pending = true;
	c->hw3d_request_value = enable_3d;
	U_LOG_W("HW3D_DBG vk_native: no display processor yet — deferring enable_3d=%d", (int)enable_3d);
	return true;
}

/*!
 * #2671: the window's visibility changed (the tracker's thread, transitions
 * only). Takes the locks the app-thread request entry point takes — none on
 * POSIX — so it can never wait on a weave. Hidden: the lens wish is 2D;
 * visible: the session's own choice comes back, never a forced 3D.
 *
 * On desktop Linux it composes with the runtime hold (NOT_1TO1, auto-2D)
 * rather than fighting it: while the hold is on the panel is already 2D and
 * nothing is sent; the hold's release asks for the session's choice through
 * vk_dp_request_display_mode, which applies this gate. Under a vendor where
 * the first explicit lens call takes the preference from its weaver, the
 * hidden edge's 2D is such a call, and the visible edge's restore is what
 * pairs with it.
 */
#ifndef XRT_OS_WINDOWS
static void
vk_visibility_changed(void *userdata, bool hidden)
{
	struct comp_vk_native_compositor *c = (struct comp_vk_native_compositor *)userdata;
	c->window_hidden = hidden;
#ifdef XRT_OS_LINUX_DESKTOP
	if (c->display_mode_hold.held) {
		U_LOG_W("#2671 vk_native: lens wish unchanged — the runtime already holds the panel in 2D (%s)",
		        c->linux_surface_not_1to1 ? "NOT_1TO1" : "auto-2D, flat submission");
		return;
	}
#endif
	(void)vk_dp_request_display_mode(c, c->session_wants_3d);
}
#endif

bool
comp_vk_native_compositor_window_hidden(struct xrt_compositor *xc)
{
	return xc != NULL && u_window_visibility_hidden(vk_comp(xc)->visibility);
}

const struct u_window_visibility *
comp_vk_native_compositor_window_visibility(struct xrt_compositor *xc)
{
	return xc != NULL ? vk_comp(xc)->visibility : NULL;
}

void
comp_vk_native_compositor_set_session_demoted(struct xrt_compositor *xc, bool demoted)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL) {
		return;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	// The split's lifetime is guarded by it, as in vk_visibility_changed.
	os_mutex_lock(&c->dp_swap_mutex);
	comp_hub_d3d11_set_session_demoted(c->split, demoted);
	os_mutex_unlock(&c->dp_swap_mutex);
#else
	(void)xc;
	(void)demoted;
#endif
}

bool
comp_vk_native_compositor_has_weaver(struct xrt_compositor *xc)
{
	if (xc == NULL) return false;
	const struct comp_vk_native_compositor *c = vk_comp(xc);
	return c->display_processor != NULL || c->dp_factory_available;
}

bool
comp_vk_native_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d)
{
	if (xc == NULL) return false;
	struct comp_vk_native_compositor *c = vk_comp(xc);

	// #2671: what a hidden window's return restores.
	c->session_wants_3d = enable_3d;

	// The session's choice (app, V key, zones fallback) is always recorded, so
	// a runtime hold releases back to it. While a hold is on it is not
	// forwarded: the panel stays 2D for the hold's reason. Reported as
	// accepted, because it WILL be applied — the same promise the no-DP-yet
	// deferral in vk_dp_request_display_mode makes.
#ifdef XRT_OS_LINUX_DESKTOP
	// The hold exists only where its degrade does (the Wayland NOT_1TO1 gate).
	// Every other platform forwards the request directly, as before.
	if (!u_display_mode_hold_request(&c->display_mode_hold, enable_3d)) {
		U_LOG_W(
		    "vk_native: hardware %s requested while the runtime holds the panel in 2D "
		    "(%s) — recorded, applied when the hold clears",
		    enable_3d ? "3D" : "2D", c->linux_surface_not_1to1 ? "NOT_1TO1" : "auto-2D, flat submission");
		return true;
	}
#endif
#ifdef XRT_OS_WINDOWS
	// #2671: recorded on every route, so a hidden window's return restores it.
	os_mutex_lock(&c->dp_swap_mutex);
	c->session_wants_3d = enable_3d;
	os_mutex_unlock(&c->dp_swap_mutex);
#endif
	return vk_dp_request_display_mode(c, enable_3d);
}

bool
comp_vk_native_compositor_set_mono_2d_hold(struct xrt_compositor *xc, bool hold)
{
	if (xc == NULL) {
		return false;
	}
#ifdef XRT_OS_LINUX_DESKTOP
	// Recorded here (the app thread, inside xrEndFrame), applied by
	// vk_linux_update_mono_2d at the top of the composed frame under the
	// compositor lock, where the #1595 hold is decided too. Plain write, the
	// convention for these one-writer flags (no C11 atomics in portable code).
	struct comp_vk_native_compositor *c = vk_comp(xc);
	c->mono_2d_wanted = hold;
	return true;
#else
	// The runtime hold and the tile-0 collapse exist only on desktop Linux.
	(void)hold;
	return false;
#endif
}

void
comp_vk_native_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode)
{
	if (xc == NULL) return;
	struct comp_vk_native_compositor *c = vk_comp(xc);

#ifdef XRT_OS_WINDOWS
	// ADR-047 Amendment 2: remembered for a swapped-in primary DP, and never
	// sent to one being swapped.
	os_mutex_lock(&c->dp_swap_mutex);
	c->eye_tracking_mode = mode;
	c->eye_tracking_mode_set = true;
	if (c->display_processor != NULL) {
		xrt_display_processor_set_eye_tracking_mode(c->display_processor, mode);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
#else
	if (c->display_processor != NULL) {
		xrt_display_processor_set_eye_tracking_mode(c->display_processor, mode);
	}
#endif
#ifdef XRT_OS_WINDOWS
	// #918 VK-1: under the split the weaver is the D3D11 one on the scanout
	// adapter, and it owns the vendor's eye-tracking mode for this session.
	if (c->split != NULL) {
		comp_hub_d3d11_set_eye_tracking_mode(c->split, mode);
	}
#endif
}

void
comp_vk_native_compositor_set_system_devices(struct xrt_compositor *xc,
                                              struct xrt_system_devices *xsysd)
{
	if (xc == NULL) return;
	struct comp_vk_native_compositor *c = vk_comp(xc);

	c->xsysd = xsysd;

	if (xsysd != NULL) {
		U_LOG_I("VK native compositor: system devices set");
	}

	// macOS: no window-level input handling needed (uses oxr_macos event pump)

#ifdef XRT_OS_WINDOWS
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_set_system_devices(c->own_window, xsysd);
	}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	// #1727: the self-created XCB window feeds keyboard/mouse into qwerty, the
	// way the Win32 window does. An app-owned window (xlib binding) handles
	// its own input, as on Windows.
	if (c->owns_window && c->xcb_window != NULL) {
		comp_vk_native_window_xcb_set_system_devices(c->xcb_window, xsysd);
	}
#endif
}

bool
comp_vk_native_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
#ifdef VK_NATIVE_HAVE_SEGMENTS
	if (xc == NULL) {
		return false;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef XRT_OS_WINDOWS
	// #918 VK-1: under the split the weave is the D3D11 one on the scanout
	// adapter, which segments with its own manager and publishes its own
	// table (eyes filled per query, like below).
	if (c->split != NULL) {
		// ADR-047 Amendment 10: a valid effective table is an answer too.
		(void)comp_hub_d3d11_get_segment_metrics(c->split, out);
		return out->count > 0 || out->table.valid;
	}
#endif
	os_mutex_lock(&c->seg_pub_mutex);
	*out = c->seg_pub;
	// The eyes are predicted NOW, per segment: the primary from the
	// session's own DP, every other screen from its segment DP (guarded
	// against the weave destroying it).
	for (uint32_t k = 0; k < out->count && k < XRT_MAX_SEGMENTS; k++) {
		struct xrt_segment_metric *s = &out->seg[k];
		if (s->is_primary) {
			s->have_eyes = vk_dp_predicted_eyes(c, &s->eyes) && s->eyes.valid;
		} else {
			s->have_eyes = comp_vk_native_segments_get_eyes(c->segments, s->screen_id, &s->eyes);
		}
	}
	os_mutex_unlock(&c->seg_pub_mutex);
	// ADR-047 Amendment 10: a valid effective table is an answer too - the
	// window wholly back on the session screen keeps the covered screens'
	// table for the dwell, and the app must be told the table the atlas is
	// laid out from.
	return out->count > 0 || out->table.valid;
#else
	(void)xc;
	return false;
#endif
}

void
comp_vk_native_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing)
{
#ifdef VK_NATIVE_HAVE_SEGMENTS
	if (xc == NULL || routing == NULL) {
		return;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	os_mutex_lock(&c->seg_pub_mutex);
	c->seg_route = *routing;
	os_mutex_unlock(&c->seg_pub_mutex);
#else
	(void)xc;
	(void)routing;
#endif
}

void
comp_vk_native_compositor_set_screens(struct xrt_compositor *xc,
                                      const struct xrt_screen_list *list,
                                      const struct xrt_system_compositor_info *info,
                                      uint64_t pinned_display_id)
{
	// #2671: the 3D screen the visibility check clips the window to (a hotplug
	// can move it).
	if (xc != NULL && info != NULL) {
		u_window_visibility_set_panel(vk_comp(xc)->visibility, info->display_device_name);
	}
#ifdef VK_NATIVE_HAVE_SEGMENTS
	if (xc == NULL || list == NULL || info == NULL) {
		return;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef XRT_OS_WINDOWS
	// #2671: the 3D screen the visibility check clips the window to, and every
	// screen a segment DP may weave (each judged on the window's part there).
	u_window_visibility_set_panel(c->visibility, info->display_device_name);
	u_window_visibility_set_screen_list(c->visibility, list);
#endif
	struct xrt_screen_list *copy = U_TYPED_CALLOC(struct xrt_screen_list);
	struct xrt_system_compositor_info *info_copy = U_TYPED_CALLOC(struct xrt_system_compositor_info);
	if (copy == NULL || info_copy == NULL) {
		free(copy);
		free(info_copy);
		return;
	}
	*copy = *list;
	*info_copy = *info;

	// #1394: never block the app thread on a wedged weave.
	if (vk_weave_blocked(c)) {
		free(copy);
		free(info_copy);
		return;
	}
	os_mutex_lock(&c->mutex);
	// The segment manager is rebuilt on the next weave with no fill in flight
	// (destroying it here could free DPs a parked fill is still executing).
	c->seg_rebuild = true;
	// ...and nothing may frame views from the old table meanwhile.
	os_mutex_lock(&c->seg_pub_mutex);
	memset(&c->seg_pub, 0, sizeof(c->seg_pub));
	c->seg_zero_copy_withheld = false; // #2218: re-answered by the next weave
	os_mutex_unlock(&c->seg_pub_mutex);
	free(c->seg_screens);
	c->seg_screens = copy;
	// #2305: the registry this list was built from, not the session-start one
	// in c->sys_info — a screen a display hotplug added is only in this one.
	free(c->seg_sys_info);
	c->seg_sys_info = info_copy;
	c->seg_pinned_display_id = pinned_display_id;
#ifdef XRT_OS_WINDOWS
	// #918 VK-1: under the split the D3D11 weave on the scanout adapter
	// segments the window (ADR-047 Amendment 1); it rebuilds its manager on
	// its next weave. The copies above stay for a retire back to Vulkan.
	if (c->split != NULL) {
		comp_hub_d3d11_set_screens(c->split, list, info, pinned_display_id);
	}
#endif
	os_mutex_unlock(&c->mutex);
#else
	(void)xc;
	(void)list;
	(void)info;
	(void)pinned_display_id;
#endif
}

void
comp_vk_native_compositor_set_sys_info(struct xrt_compositor *xc,
                                        const struct xrt_system_compositor_info *info)
{
	if (xc == NULL || info == NULL) return;
	struct comp_vk_native_compositor *c = vk_comp(xc);
	c->sys_info = *info;
	c->sys_info_set = true;
	// #2671: the 3D screen the visibility check clips the window to.
	u_window_visibility_set_panel(c->visibility, info->display_device_name);
	c->legacy_app_tile_scaling = info->legacy_app_tile_scaling;

	// Legacy apps: fix view dims at the actual recommended size the app was told to render at.
	if (info->legacy_app_tile_scaling && c->renderer != NULL &&
	    info->legacy_view_width_pixels > 0 && info->legacy_view_height_pixels > 0) {
		uint32_t vw = info->legacy_view_width_pixels;
		uint32_t vh = info->legacy_view_height_pixels;
		uint32_t tc = 2, tr = 1;
		if (c->xdev != NULL && c->xdev->hmd != NULL) {
			uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
			if (idx < c->xdev->rendering_mode_count &&
			    c->xdev->rendering_modes[idx].tile_columns > 0) {
				tc = c->xdev->rendering_modes[idx].tile_columns;
				tr = c->xdev->rendering_modes[idx].tile_rows;
			}
		}
		// #868: reallocates the atlas the repaint replay holds a view of.
		// Same lock + disarm as begin_frame's resize path. Normally called
		// once at session setup, but nothing guarantees that.
		//
		// #1394: and if the weave is wedged, c->mutex is never released —
		// so skip the realloc rather than block the app thread here. The
		// atlas it would resize feeds an output that is not updating.
		if (vk_weave_blocked(c)) {
			return;
		}
		os_mutex_lock(&c->mutex);
		vk_repaint_disarm_locked(c);
		comp_vk_native_renderer_resize(c->renderer, vw, vh, tc * vw, tr * vh);
		os_mutex_unlock(&c->mutex);
	}
}

void
comp_vk_native_compositor_set_legacy_app_tile_scaling(struct xrt_compositor *xc, bool legacy)
{
	if (xc == NULL) return;
	struct comp_vk_native_compositor *c = vk_comp(xc);
	c->legacy_app_tile_scaling = legacy;
}

bool
comp_vk_native_compositor_set_wayland_surface_geometry(struct xrt_compositor *xc,
                                                       uint32_t width,
                                                       uint32_t height,
                                                       uint32_t refresh_mhz)
{
#if defined(XRT_OS_LINUX_DESKTOP) && defined(XRT_HAVE_WAYLAND)
	if (xc == NULL || width == 0 || height == 0) {
		return false;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
	if (!c->use_wayland) {
		return false;
	}

	// Same lock the begin_frame reader takes. The app may call this from a
	// different thread than the render thread, and the two u32s are a PAIR —
	// a torn read would size the swapchain from one configure's width and
	// another's height.
	os_mutex_lock(&c->mutex);
	const bool changed = c->wl_declared_width != width || c->wl_declared_height != height;
	c->wl_declared_width = width;
	c->wl_declared_height = height;
	if (refresh_mhz > 0) {
		c->wayland_handle.refresh_mhz = refresh_mhz;
	}
	os_mutex_unlock(&c->mutex);

	// Lifecycle event (the app's toplevel was resized), never per frame — the
	// app is expected to call this once per configure, and re-calls with an
	// unchanged size are de-duplicated to silence right here.
	if (changed) {
		U_LOG_W("Wayland surface geometry republished by the app: %ux%u @ %u mHz", width, height, refresh_mhz);
	}
	return true;
#else
	(void)xc;
	(void)width;
	(void)height;
	(void)refresh_mhz;
	return false;
#endif
}

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * The X11 window-placement quantum, measured once.
 *
 * XWayland runs the whole X screen at ONE integer scale — the ceiling of the
 * most-scaled monitor (Mutter's `xwayland-native-scaling`, MR !3567) — and an
 * X11 window origin survives the round trip through Mutter's logical space
 * only at multiples of it. So a fractionally-scaled LAPTOP makes odd device
 * pixels unreachable on an UNSCALED 3D panel, and when the panel itself sits
 * at 200% every size check the runtime owns still passes (its X11 rect is its
 * native size). Measured on the DS1, 2026-09-20: 54% of snapped targets were
 * odd, 0% of landed positions were.
 *
 * Source order: `DXR_X11_PLACEMENT_QUANTUM` (a forced value, for testing and
 * for the uniform-integer-scale case the geometry cannot see — see
 * util/u_x11_scale.h), else the RandR-vs-DRM solve.
 */
static uint32_t
vk_x11_placement_quantum(struct comp_vk_native_compositor *c)
{
	if (c->x11_quantum_measured) {
		return c->x11_quantum;
	}
	c->x11_quantum_measured = true;

	const char *forced = getenv("DXR_X11_PLACEMENT_QUANTUM");
	if (forced != NULL && forced[0] != '\0') {
		const long v = strtol(forced, NULL, 10);
		c->x11_quantum = (v >= 1 && v <= 8) ? (uint32_t)v : 0u;
		U_LOG_W("X11 placement quantum FORCED to %u by DXR_X11_PLACEMENT_QUANTUM", c->x11_quantum);
		return c->x11_quantum;
	}

	struct os_display_scale_report rep;
	if (!os_display_scale_query(&rep) || rep.verdict.state == U_X11_SCALE_UNKNOWN) {
		c->x11_quantum = 0;
		U_LOG_W(
		    "X11 placement quantum: unknown (%s) — drag snapping unchanged. "
		    "`displayxr-cli info` shows the per-output evidence.",
		    rep.drm_available ? "no consistent global scale"
		                      : "no connector device modes (Mutter DisplayConfig / DRM sysfs)");
		return 0;
	}
	c->x11_quantum = rep.verdict.quantum;
	if (rep.verdict.state == U_X11_SCALE_QUANTIZED) {
		const char *who = (rep.verdict.culprit >= 0) ? rep.outputs[rep.verdict.culprit].name : "?";
		U_LOG_W(
		    "X11 placement quantum = %u: XWayland runs the whole X screen at global scale %u (the ceiling "
		    "of the most-scaled output, here '%s' at %.0f%%; ANY output above 100%% forces it) — window "
		    "origins land only on multiples of %u px, on EVERY output "
		    "including the 3D panel. Drag snapping will search the reachable lattice instead of "
		    "asking for positions the window cannot reach. Every output at 100%% removes the "
		    "quantum. (root %ux%u X11 px vs %u px of native width)",
		    rep.verdict.quantum, rep.verdict.quantum, who, rep.verdict.culprit_scale * 100.0,
		    rep.verdict.quantum, rep.root_w, rep.root_h, rep.native_sum_w);
	} else {
		U_LOG_I("X11 placement quantum = 1: the X root is device pixels on all %u compared output(s).",
		        rep.verdict.outputs_compared);
	}
	return c->x11_quantum;
}

static inline bool
vk_on_reachable_lattice(int32_t anchor, int32_t v, uint32_t q)
{
	const int32_t d = v - anchor;
	return q <= 1 || (d % (int32_t)q) == 0;
}
#endif // XRT_OS_LINUX_DESKTOP

#ifdef XRT_OS_LINUX_DESKTOP
/*
 * Reachable-lattice search statistics (#1609 follow-up). Counts how many display-
 * processor snap calls each quantised drag step needed, so the cost of doing the
 * search outside the vendor SDK is measured rather than assumed. calls = 1 means
 * the DP's own first answer was reachable; 1 + k means the k-th ring candidate
 * was accepted; fallbacks are steps where no candidate within the rings worked.
 * Summarised at INFO every VK_SNAP_STATS_EVERY steps — never per frame.
 */
#define VK_SNAP_STATS_EVERY 64u
static struct
{
	uint64_t steps, calls_sum, fallbacks;
	uint32_t calls_max;
	uint32_t hist[5]; // calls: 1, 2-5, 6-13, 14-29, 30+
} g_snap_stats;

static void
vk_snap_stats_record(uint32_t calls, bool fallback)
{
	g_snap_stats.steps++;
	g_snap_stats.calls_sum += calls;
	if (calls > g_snap_stats.calls_max) {
		g_snap_stats.calls_max = calls;
	}
	if (fallback) {
		g_snap_stats.fallbacks++;
	}
	const uint32_t b = calls <= 1 ? 0 : calls <= 5 ? 1 : calls <= 13 ? 2 : calls <= 29 ? 3 : 4;
	g_snap_stats.hist[b]++;
	if (g_snap_stats.steps % VK_SNAP_STATS_EVERY == 0) {
		U_LOG_I("drag snap stats: %llu steps, mean %.2f DP calls/step, max %u, fallbacks %llu; "
		        "calls histogram [1]=%u [2-5]=%u [6-13]=%u [14-29]=%u [30+]=%u",
		        (unsigned long long)g_snap_stats.steps,
		        (double)g_snap_stats.calls_sum / (double)g_snap_stats.steps, g_snap_stats.calls_max,
		        (unsigned long long)g_snap_stats.fallbacks, g_snap_stats.hist[0], g_snap_stats.hist[1],
		        g_snap_stats.hist[2], g_snap_stats.hist[3], g_snap_stats.hist[4]);
	}
}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * The reachable-lattice search, shared by the X11 drag snap and the Wayland
 * post-drag snap (#1609). Under a placement quantum @p q the window can only
 * land on (@p reach_x, @p reach_y) + q*Z^2, so a phase-correct position must be
 * searched on that sublattice: ask the DP, and if its answer is not reachable,
 * offer it reachable points outward in Chebyshev rings until one comes back
 * unchanged.
 *
 * TWO anchors, and they are not the same thing. @p origin_x/@p origin_y is the
 * PHASE reference handed to the display processor — where the travel began.
 * @p reach_x/@p reach_y is where the window is NOW, which is what it can move
 * relative to. On X11 the app snapped every step from the drag origin, so the
 * two coincide; after a compositor-run Wayland drag the drop is wherever the
 * user let go, and only it says which positions are reachable.
 *
 * The DP stays the only owner of the lens math (ADR-019) — this never computes
 * a phase, it only chooses which positions to offer.
 *
 * @return false when the DP does not snap at all. Otherwise @p out_x/@p out_y
 *         is a reachable position and @p out_exact says which kind: true = the
 *         display processor considers it phase-correct (it is a fixed point of
 *         its own snap), false = NO reachable position is, and this is merely
 *         the nearest reachable point to the DP's answer.
 *
 * That distinction is the caller's to act on, and the two callers act
 * differently. An X11 drag is already moving the window, so landing on the
 * nearest reachable pixel is strictly better than landing on an arbitrary one.
 * A Wayland drop is NOT moving anything yet, so moving the window to a
 * position that is not phase-correct buys nothing and costs a visible jump —
 * it declines instead and lets the true origin stand.
 */
static bool
vk_snap_search_lattice(struct comp_vk_native_compositor *c,
                       struct xrt_display_processor_vk *vdp,
                       int32_t origin_x,
                       int32_t origin_y,
                       int32_t reach_x,
                       int32_t reach_y,
                       int32_t target_x,
                       int32_t target_y,
                       uint32_t q,
                       int32_t *out_x,
                       int32_t *out_y,
                       bool *out_exact)
{
	if (out_exact != NULL) {
		*out_exact = false;
	}
	int32_t sx = target_x, sy = target_y;
	if (!xrt_display_processor_vk_snap_window_rect(vdp, origin_x, origin_y, target_x, target_y, &sx, &sy)) {
		return false; // the DP does not snap; nothing to improve
	}
	if (vk_on_reachable_lattice(reach_x, sx, q) && vk_on_reachable_lattice(reach_y, sy, q)) {
		*out_x = sx;
		*out_y = sy;
		if (out_exact != NULL) {
			*out_exact = true;
		}
		vk_snap_stats_record(1u, false);
		return true;
	}
	const int32_t bx = u_x11_reachable_round(reach_x, sx, q);
	const int32_t by = u_x11_reachable_round(reach_y, sy, q);
	// 3 rings = 49 candidates, within 3q px of the DP's own answer.
	// Each is a pure in-process arithmetic query; this runs only on
	// a drag step, never per frame.
	const uint32_t n = u_x11_lattice_candidate_count(3);
	for (uint32_t k = 0; k < n; k++) {
		int32_t i = 0, j = 0;
		u_x11_lattice_candidate(k, &i, &j);
		const int32_t px = bx + i * (int32_t)q;
		const int32_t py = by + j * (int32_t)q;
		int32_t rx = px, ry = py;
		if (!xrt_display_processor_vk_snap_window_rect(vdp, origin_x, origin_y, px, py, &rx, &ry)) {
			continue;
		}
		if (vk_on_reachable_lattice(reach_x, rx, q) && vk_on_reachable_lattice(reach_y, ry, q)) {
			*out_x = rx;
			*out_y = ry;
			if (out_exact != NULL) {
				*out_exact = true;
			}
			vk_snap_stats_record(2u + k, false);
			return true;
		}
	}
	// Nothing reachable within reach: land on the nearest reachable
	// point so at least the window goes where it will actually go,
	// and report that the snap could not be honoured.
	if (!c->warned_snap_no_lattice_point) {
		c->warned_snap_no_lattice_point = true;
		U_LOG_W(
		    "drag snap: no phase-correct position reachable within %u px of the target "
		    "under quantum %u — landing on the nearest reachable pixel; the 3D may "
		    "stutter on this drag. Every output at 100%% avoids this.",
		    3u * q, q);
	}
	vk_snap_stats_record(1u + n, true);
	*out_x = bx;
	*out_y = by;
	return true;
}

#endif // XRT_OS_LINUX_DESKTOP

bool
comp_vk_native_compositor_snap_window_rect(struct xrt_compositor *xc,
                                           int32_t origin_x,
                                           int32_t origin_y,
                                           int32_t target_x,
                                           int32_t target_y,
                                           int32_t *out_x,
                                           int32_t *out_y)
{
	if (out_x == NULL || out_y == NULL) {
		return false;
	}
	// Identity default — the caller may use the outputs whatever we return.
	*out_x = target_x;
	*out_y = target_y;
	if (xc == NULL) {
		return false;
	}
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef XRT_OS_WINDOWS
	{
		// ADR-047 Amendment 2: the DP holding the window snaps it — another
		// screen's segment DP while that screen holds the majority.
		os_mutex_lock(&c->dp_swap_mutex);
		struct xrt_display_processor *sdp = c->snap_dp != NULL ? c->snap_dp : c->display_processor;
		const bool ok = sdp != NULL && xrt_display_processor_vk_snap_window_rect(
		                                   (struct xrt_display_processor_vk *)sdp, origin_x, origin_y, target_x,
		                                   target_y, out_x, out_y);
		os_mutex_unlock(&c->dp_swap_mutex);
		return ok;
	}
#endif
	if (c->display_processor == NULL) {
		return false;
	}
	// Pure query: the DP computes, we do not move anything here. Whoever owns
	// the window does the moving (that is the whole point — a snapped ORIGIN
	// fed to a window that did not move would displace the interlace against
	// the lens, which is worse than not snapping at all).
	//
	// The app's coordinates go through verbatim. The slot canonicalises
	// target-minus-origin and snaps from there, so the absolute frame cancels;
	// what must hold is that both points share one frame of DEVICE pixels, and
	// they do — they came from the same caller in the same call.
	struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)c->display_processor;

#ifdef XRT_OS_LINUX_DESKTOP
#ifdef XRT_HAVE_WAYLAND
	const bool drag_is_x11 = !c->use_wayland;
#else
	const bool drag_is_x11 = true;
#endif
	if (drag_is_x11) {
		/*
		 * Units gate. The slot needs a displacement in DEVICE pixels. If
		 * the panel's X11 rect is not its native size, one X11 pixel is not
		 * one panel pixel and every snap lands on a wrong-but-plausible
		 * lattice point — so refuse, and say so once. Same condition the
		 * present-origin feed already refuses on
		 * (@ref vk_x11_present_origin_is_panel_native); a snap and a phase
		 * that disagree about units is the one outcome worse than neither.
		 */
		if (!(c->sys_info_set && c->sys_info.display_desktop_rect_is_panel)) {
			if (!c->warned_snap_units) {
				c->warned_snap_units = true;
				U_LOG_W(
				    "drag snap REFUSED: the 3D panel's X11 rect (%ux%u) is not its native size "
				    "(%ux%u), so X11 pixels are not panel pixels and a phase snap computed in "
				    "them is wrong. The window moves unsnapped. Under XWayland this happens when "
				    "another output is scaled higher than the 3D panel; every output at 100%% is "
				    "the supported configuration.",
				    c->sys_info_set ? c->sys_info.display_desktop_width : 0u,
				    c->sys_info_set ? c->sys_info.display_desktop_height : 0u,
				    c->sys_info_set ? c->sys_info.display_pixel_width : 0u,
				    c->sys_info_set ? c->sys_info.display_pixel_height : 0u);
			}
			return false;
		}

		const uint32_t q = vk_x11_placement_quantum(c);
		if (q > 1) {
			/*
			 * Placement is quantised. The DP's snap searches every pixel
			 * within radius 2 and, left alone, answers an odd position
			 * about half the time; the server then silently rounds it to
			 * its even neighbour and the window lands one pixel out of
			 * phase — a stutter that varies frame to frame. So search the
			 * lattice of positions the window CAN reach, origin + q*Z^2,
			 * and take the nearest one the DP itself would snap to a
			 * reachable point. The DP stays the only owner of the lens
			 * math (ADR-019): we never compute a phase, we only choose
			 * which positions to offer it.
			 *
			 * Honest cost: the reachable phase-correct positions are
			 * sparser than q = 1, so the window tracks the pointer in
			 * coarser steps (a few px). That trade — coarser motion, exact
			 * 3D — is the point; a smooth drag at a wrong phase is the
			 * stutter we are removing.
			 */
			if (!c->warned_snap_lattice) {
				c->warned_snap_lattice = true;
				U_LOG_W(
				    "drag snap: placement quantum %u — searching the reachable lattice "
				    "(origin + %u*Z^2) for a phase-correct position.",
				    q, q);
			}
			// X11: the app snapped every step from the drag origin, so the
			// origin is both the phase reference and the reachability anchor.
			// X11 takes the nearest reachable point either way: the window
			// is already moving, so an inexact landing beats an arbitrary one.
			return vk_snap_search_lattice(c, vdp, origin_x, origin_y, origin_x, origin_y, target_x,
			                              target_y, q, out_x, out_y, NULL);
		}
	}
#endif // XRT_OS_LINUX_DESKTOP

	return xrt_display_processor_vk_snap_window_rect(vdp, origin_x, origin_y, target_x, target_y, out_x, out_y);
}

struct vk_bundle *
comp_vk_native_compositor_get_vk(struct comp_vk_native_compositor *c)
{
	return &c->vk;
}

void
comp_vk_native_compositor_set_vk_device_origin(struct xrt_compositor *xc,
                                               bool app_created_device,
                                               bool runtime_injected)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	c->ql.origin_known = true;
	c->ql.app_created_device = app_created_device;
	c->ql.runtime_injected = runtime_injected;
	c->ql.route = u_vk_ql_route_resolve(c->ql.layer_live, c->ql.activation, runtime_injected);

	const char *how = "";
	switch (c->ql.route) {
	case U_VK_QL_ROUTE_ABSENT:
		how = app_created_device ? "not in the app's chain — " U_VK_QL_ENABLE1_HINT
		                         : "not in the chain — the injection at xrCreateVulkanInstanceKHR did not take "
		                           "(see the #902 line there) or DXR_VK_QUEUE_MODE=off|queue";
		break;
	case U_VK_QL_ROUTE_INJECTED: how = "the runtime named it at xrCreateVulkanInstanceKHR"; break;
	case U_VK_QL_ROUTE_APP_ENABLED: how = "the app named it in its own VkInstanceCreateInfo"; break;
	case U_VK_QL_ROUTE_IMPLICIT: how = "implicit manifest, DXR_VK_QUEUE_LOCK=1"; break;
	case U_VK_QL_ROUTE_LOADER_ENV:
		how = "forced by the loader env (VK_INSTANCE_LAYERS / VK_LOADER_LAYERS_ENABLE)";
		break;
	case U_VK_QL_ROUTE_UNKNOWN: how = "live, but the layer predates the activation query"; break;
	}
	const char *tier = c->repaint.enabled != 1              ? "none (repaint off)"
	                   : c->repaint_queue != VK_NULL_HANDLE ? "runtime-owned queue"
	                   : c->repaint.shared_queue == 1       ? "shared app queue (serialised by the layer)"
	                                                        : "none (repaint off)";
	U_LOG_W(
	    "#886: VK_LAYER_DXR_queue_lock route=%s (%s) — %s device, graphics family has %u queue(s), "
	    "repaint tier: %s",
	    u_vk_ql_route_str(c->ql.route), how,
	    app_created_device ? "app-created (vulkan_enable1)" : "runtime-created (vulkan_enable2)",
	    c->ql.family_queue_count, tier);
}

bool
comp_vk_native_compositor_get_queue_lock_state(struct xrt_compositor *xc, bool *out_layer_live, bool *out_repaint)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	if (out_layer_live != NULL) {
		*out_layer_live = c->ql.layer_live;
	}
	if (out_repaint != NULL) {
		*out_repaint = c->repaint.enabled == 1;
	}
	return c->repaint.shared_queue == 1;
}

void
comp_vk_native_compositor_note_app_swapchain(struct comp_vk_native_compositor *c, uint32_t image_count)
{
	/*
	 * #886 / runtime#2039 guard — LOG ONLY. The app's swapchain depth is the
	 * runtime's only view of how many app frames can be queued on the queue
	 * the layer now serialises (one image is the one the compositor reads).
	 * The #2039 collapse was later attributed to a tracked viewer and a low
	 * GPU clock, not to the layer — so this states the condition and the A/B
	 * switch, and changes nothing.
	 */
	uint32_t fif = image_count > 0 ? image_count - 1 : 0;
	if (c->ql.serialisation_noted || !c->ql.origin_known || c->ql.family_queue_count != 1 ||
	    !u_vk_ql_should_note_serialisation(c->ql.app_created_device, c->ql.layer_live, c->repaint.shared_queue == 1,
	                                       fif)) {
		return;
	}
	c->ql.serialisation_noted = true;
	U_LOG_W(
	    "#868: per-call queue serialisation in effect — a vulkan_enable1 app on a single-graphics-queue "
	    "GPU, VK_LAYER_DXR_queue_lock live (route=%s), the repaint sharing the app's queue, and %u-deep "
	    "app swapchains (up to %u app frames in flight on that queue). Every vkQueue* call — the app's "
	    "and the repaint's — now takes the layer's per-queue lock. For an A/B, DXR_WEAVE_REPAINT=0 turns "
	    "the repaint loop off (the layer stays; DXR_VK_QUEUE_LOCK_DISABLE=1 or not enabling it removes it). "
	    "Logged, not acted on (runtime#2039).",
	    u_vk_ql_route_str(c->ql.route), image_count, fif);
}

void
comp_vk_native_compositor_swapchain_images_destroyed(struct comp_vk_native_compositor *c,
                                                     const VkImage *images,
                                                     uint32_t count)
{
	os_mutex_lock(&c->ws_dead.mutex);
	for (uint32_t i = 0; i < count; i++) {
		if (images[i] == VK_NULL_HANDLE) {
			continue;
		}
		if (c->ws_dead.count >= ARRAY_SIZE(c->ws_dead.images)) {
			c->ws_dead.overflow = true;
			break;
		}
		c->ws_dead.images[c->ws_dead.count++] = images[i];
	}
	os_mutex_unlock(&c->ws_dead.mutex);
}

uint32_t
comp_vk_native_compositor_get_queue_family(struct comp_vk_native_compositor *c)
{
	return c->queue_family_index;
}


/*
 *
 * XR_DXR_local_3d_zone — VK consumer leg (#439 Phase 3).
 *
 * Builds the masked-composite mechanism net-new in Vulkan (the D3D11 leg in
 * comp_d3d11_compositor.cpp is the line-by-line algorithm reference). The
 * authored R8 zone mask is rasterized GPU-side (one-shot cmd buffers, since
 * these run outside layer_commit) and snapshotted into a SAMPLED `staged`
 * sibling on submit; the per-frame composite (vk_composite_local_2d, defined
 * above near layer_commit) lerps M*weave + (1-M)*twod into the woven target.
 *
 */

//! Authored zone-mask handle (XR_DXR_local_3d_zone). `tex` is the R8 raster
//! target (COLOR_ATTACHMENT, also app-drawable for Tier-3); `staged` is the
//! SAMPLED snapshot the composite reads, decoupled so in-progress authoring
//! can't tear into a frame.
struct comp_vk_native_zone_mask
{
	uint32_t w, h;
	VkImage tex;
	VkDeviceMemory tex_mem;
	VkImageView tex_view;
	VkFramebuffer fb; //!< Over tex, with local2d.mask_rp.
	VkImage staged;
	VkDeviceMemory staged_mem;
	VkImageView staged_view;
	VkImageLayout tex_layout;
	bool submitted;
	/*!
	 * VK-1b-3 - bumped on every AUTHORING call. The bridged mask plane's
	 * content seq is a hash of this and the plane's allocation generation, so
	 * two different masks that are both at author 1 cannot look like the same
	 * pixels to the change-skip.
	 */
	uint64_t author_seq;
};

static const VkImageSubresourceRange k_color_sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

// One-shot cmd buffer for the cross-call zone-mask raster ops (create / set_* /
// submit run outside layer_commit). Record → submit → wait → free, matching the
// rest of this file's single-threaded GPU-op idiom.
static VkCommandBuffer
vk_oneshot_begin(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	VkCommandPool pool = (VkCommandPool)(uintptr_t)comp_vk_native_renderer_get_cmd_pool(c->renderer);
	VkCommandBufferAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	if (vk->vkAllocateCommandBuffers(vk->device, &ai, &cmd) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	VkCommandBufferBeginInfo bi = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &bi);
	return cmd;
}

static void
vk_oneshot_end(struct comp_vk_native_compositor *c, VkCommandBuffer cmd)
{
	struct vk_bundle *vk = &c->vk;
	VkCommandPool pool = (VkCommandPool)(uintptr_t)comp_vk_native_renderer_get_cmd_pool(c->renderer);
	vk->vkEndCommandBuffer(cmd);
	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	if (vk->vkQueueSubmit(vk->main_queue->queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS) {
		vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	vk->vkFreeCommandBuffers(vk->device, pool, 1, &cmd);
}

// Create/reuse an RT-or-sampled image (+view, +optional framebuffer), freeing
// the old one on a dims change. Returns true if usable.
static bool
vk_ensure_rt(struct comp_vk_native_compositor *c,
             VkImage *img,
             VkDeviceMemory *mem,
             VkImageView *view,
             VkFramebuffer *fb,
             uint32_t *cw,
             uint32_t *ch,
             uint32_t w,
             uint32_t h,
             VkFormat fmt,
             VkImageUsageFlags usage,
             VkRenderPass rp,
             const char *what)
{
	struct vk_bundle *vk = &c->vk;
	if (*img != VK_NULL_HANDLE && *cw == w && *ch == h) {
		return true;
	}
	if (fb != NULL && *fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, *fb, NULL);
		*fb = VK_NULL_HANDLE;
	}
	if (*view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, *view, NULL);
		*view = VK_NULL_HANDLE;
	}
	if (*img != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, *img, NULL);
		*img = VK_NULL_HANDLE;
	}
	if (*mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, *mem, NULL);
		*mem = VK_NULL_HANDLE;
	}
	*cw = 0;
	*ch = 0;

	VkExtent2D ext = {w, h};
	if (vk_create_image_simple(vk, ext, fmt, usage, mem, img) != VK_SUCCESS) {
		U_LOG_E("[local2d] %s: image alloc %ux%u failed", what, w, h);
		return false;
	}
	if (vk_create_view(vk, *img, VK_IMAGE_VIEW_TYPE_2D, fmt, k_color_sub, view) != VK_SUCCESS) {
		U_LOG_E("[local2d] %s: view failed", what);
		return false;
	}
	if (rp != VK_NULL_HANDLE && fb != NULL) {
		VkFramebufferCreateInfo fb_ci = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = rp,
		    .attachmentCount = 1,
		    .pAttachments = view,
		    .width = w,
		    .height = h,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, fb) != VK_SUCCESS) {
			U_LOG_E("[local2d] %s: framebuffer failed", what);
			return false;
		}
	}
	*cw = w;
	*ch = h;
	return true;
}

static void
vk_destroy_rt(struct comp_vk_native_compositor *c,
              VkImage *img,
              VkDeviceMemory *mem,
              VkImageView *view,
              VkFramebuffer *fb)
{
	struct vk_bundle *vk = &c->vk;
	if (fb != NULL && *fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, *fb, NULL);
		*fb = VK_NULL_HANDLE;
	}
	if (*view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, *view, NULL);
		*view = VK_NULL_HANDLE;
	}
	if (*img != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, *img, NULL);
		*img = VK_NULL_HANDLE;
	}
	if (*mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, *mem, NULL);
		*mem = VK_NULL_HANDLE;
	}
}

//! #1795 — vk_destroy_rt plus the flatten scratch's `_SRGB` view, in
//! dependency order (framebuffer, then views, then the image).
static void
vk_destroy_flatten_rt(struct comp_vk_native_compositor *c,
                      VkImage *img,
                      VkDeviceMemory *mem,
                      VkImageView *view,
                      VkImageView *srgb_view,
                      VkFramebuffer *fb)
{
	struct vk_bundle *vk = &c->vk;
	if (fb != NULL && *fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, *fb, NULL);
		*fb = VK_NULL_HANDLE;
	}
	if (*srgb_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, *srgb_view, NULL);
		*srgb_view = VK_NULL_HANDLE;
	}
	vk_destroy_rt(c, img, mem, view, fb);
}

/*!
 * #1795 / ADR-044 §7 — create/reuse a Local2D FLATTEN scratch (B8G8R8A8).
 *
 * Honest path (local2d_srgb_flatten_ready, i.e. not the legacy hatch): the image
 * is B8G8R8A8_UNORM + MUTABLE_FORMAT with a {UNORM, _SRGB} format list — the
 * shape of the renderer's private compose target (#1799). @p view is its UNORM
 * view, so every reader (the masked composite, the DP backdrop, the #73 dumps)
 * still sees ENCODED bytes; @p srgb_view is the `_SRGB` view the flatten
 * renders through, and @p fb is built over it and local2d.flatten_srgb_rp. The
 * attachment does the encode — no blit, no shader arithmetic.
 *
 * Legacy hatch (or if the mutable image cannot be made): exactly the old
 * vk_ensure_rt scratch, UNORM fb over local2d.flatten_rp, @p srgb_view NULL.
 * The caller reads `*srgb_view != VK_NULL_HANDLE` as "this target is _SRGB".
 */
static bool
vk_ensure_flatten_rt(struct comp_vk_native_compositor *c,
                     VkImage *img,
                     VkDeviceMemory *mem,
                     VkImageView *view,
                     VkImageView *srgb_view,
                     VkFramebuffer *fb,
                     uint32_t *cw,
                     uint32_t *ch,
                     uint32_t w,
                     uint32_t h,
                     VkImageUsageFlags usage,
                     const char *what)
{
	struct vk_bundle *vk = &c->vk;
	const bool honest = c->local2d_srgb_flatten_ready;

	if (*img != VK_NULL_HANDLE && *cw == w && *ch == h && (*srgb_view != VK_NULL_HANDLE) == honest) {
		return true;
	}
	// Any reallocation (dims, or the target kind flipping) starts from nothing:
	// a same-dims UNORM image left behind would let vk_ensure_rt early-out
	// with no fb.
	vk_destroy_flatten_rt(c, img, mem, view, srgb_view, fb);
	*cw = 0;
	*ch = 0;

	if (honest) {
		VkFormat list[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
		VkImageFormatListCreateInfo fmt_list = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
		    .viewFormatCount = 2,
		    .pViewFormats = list,
		};
		VkImageCreateInfo ici = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		    .pNext = &fmt_list,
		    .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
		    .imageType = VK_IMAGE_TYPE_2D,
		    .format = VK_FORMAT_B8G8R8A8_UNORM,
		    .extent = {w, h, 1},
		    .mipLevels = 1,
		    .arrayLayers = 1,
		    .samples = VK_SAMPLE_COUNT_1_BIT,
		    .tiling = VK_IMAGE_TILING_OPTIMAL,
		    .usage = usage,
		    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		};
		bool ok = vk->vkCreateImage(vk->device, &ici, NULL, img) == VK_SUCCESS;
		if (!ok) {
			*img = VK_NULL_HANDLE;
		} else {
			VkMemoryRequirements mr;
			vk->vkGetImageMemoryRequirements(vk->device, *img, &mr);
			uint32_t type_id = 0;
			ok = vk_get_memory_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type_id);
			if (ok) {
				VkMemoryAllocateInfo mai = {
				    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
				    .allocationSize = mr.size,
				    .memoryTypeIndex = type_id,
				};
				ok = vk->vkAllocateMemory(vk->device, &mai, NULL, mem) == VK_SUCCESS;
				if (!ok) {
					*mem = VK_NULL_HANDLE;
				}
				ok = ok && vk->vkBindImageMemory(vk->device, *img, *mem, 0) == VK_SUCCESS;
			}
		}
		ok = ok && vk_create_view(vk, *img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, k_color_sub,
		                          view) == VK_SUCCESS;
		ok = ok && vk_create_view(vk, *img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_B8G8R8A8_SRGB, k_color_sub,
		                          srgb_view) == VK_SUCCESS;
		if (ok && fb != NULL) {
			VkFramebufferCreateInfo fb_ci = {
			    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			    .renderPass = c->local2d.flatten_srgb_rp,
			    .attachmentCount = 1,
			    .pAttachments = srgb_view,
			    .width = w,
			    .height = h,
			    .layers = 1,
			};
			ok = vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, fb) == VK_SUCCESS;
		}
		if (ok) {
			*cw = w;
			*ch = h;
			return true;
		}

		// Fall back to the legacy scratch for the rest of the session rather
		// than lose the 2D: the flatten pipelines are fine, the image is not.
		U_LOG_W(
		    "[local2d] %s: MUTABLE {UNORM,_SRGB} %ux%u scratch failed — Local2D flattens "
		    "byte-passthrough from here (#1795)",
		    what, w, h);
		vk_destroy_flatten_rt(c, img, mem, view, srgb_view, fb);
		c->local2d_srgb_flatten_ready = false;
	}

	return vk_ensure_rt(c, img, mem, view, fb, cw, ch, w, h, VK_FORMAT_B8G8R8A8_UNORM, usage, c->local2d.flatten_rp,
	                    what);
}

#ifdef XRT_OS_WINDOWS
/*!
 * VK-1b (#1178) — (re)build the flatten framebuffer over a bridge PLANE's image.
 *
 * The plane's image and view belong to the deposit (they are an imported D3D11
 * texture); the FRAMEBUFFER does not, because it is built over the local2d
 * flatten render pass, which lives on the compositor. Keyed on the VIEW, so a
 * plane reallocation — the only thing that changes the view — rebuilds it and a
 * steady-state frame costs a pointer compare.
 */
static bool
vk_plane_ensure_fb(struct comp_vk_native_compositor *c,
                   VkFramebuffer *fb,
                   VkImageView *fb_view,
                   VkImageView view,
                   uint32_t w,
                   uint32_t h,
                   const char *what)
{
	struct vk_bundle *vk = &c->vk;
	if (view == VK_NULL_HANDLE || w == 0 || h == 0 || c->local2d.flatten_rp == VK_NULL_HANDLE) {
		return false;
	}
	if (*fb != VK_NULL_HANDLE && *fb_view == view) {
		return true;
	}
	if (*fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, *fb, NULL);
		*fb = VK_NULL_HANDLE;
	}
	*fb_view = VK_NULL_HANDLE;

	VkFramebufferCreateInfo fb_ci = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = c->local2d.flatten_rp,
	    .attachmentCount = 1,
	    .pAttachments = &view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, fb) != VK_SUCCESS) {
		U_LOG_E("[local2d] %s: plane framebuffer %ux%u failed", what, w, h);
		*fb = VK_NULL_HANDLE;
		return false;
	}
	*fb_view = view;
	return true;
}
#endif

// #439 Phase 2/3 effective canvas: an active mask or a Local2D-carrying frame
// supersedes the canvas output rect with the client-window rect (the weave
// region, composite region, and view dims share one authority). With neither,
// returns c->canvas verbatim so the no-mask path is unchanged.
static struct u_canvas_rect
vk_effective_canvas(struct comp_vk_native_compositor *c)
{
#ifdef XRT_OS_WINDOWS
	// ADR-060 §3 (#2721): under a texture target binding the rect IS the
	// canvas, every frame, with or without zones (INV-5.6's "zones frame
	// every frame" is the anchor path's rule only).
	if (vk_tt_bound(c)) {
		struct u_canvas_rect tgt = {0};
		uint32_t w = 0, h = 0;
		if (vk_client_geometry(c, &w, &h, NULL, false)) {
			tgt.valid = true;
			tgt.w = w;
			tgt.h = h;
		}
		return tgt;
	}
#endif
	// XR_DXR_display_zones: a zones frame spans the full client window by
	// definition (each zone rect is its own canvas; the output rect is
	// inert) — same supersede geometry as the mask/Local2D rules.
	if (!c->zones_frame && c->active_zone_mask == NULL && !c->local_2d_last_frame) {
		return (struct u_canvas_rect){0};
	}
	struct u_canvas_rect win = {0};
#ifdef XRT_OS_WINDOWS
	if (c->hwnd != NULL) {
		RECT r;
		if (GetClientRect((HWND)c->hwnd, &r) && r.right > 0 && r.bottom > 0) {
			win.valid = true;
			win.x = 0;
			win.y = 0;
			win.w = (uint32_t)r.right;
			win.h = (uint32_t)r.bottom;
			return win;
		}
	}
#endif
	return win; // invalid → existing full-target fallbacks
}

// Compute the window region inside the (worst-case-allocated) dst surface.
static void
vk_window_region(struct comp_vk_native_compositor *c, uint32_t dst_w, uint32_t dst_h, uint32_t *rw, uint32_t *rh)
{
	*rw = dst_w;
	*rh = dst_h;
#ifdef XRT_OS_WINDOWS
	// The window's client area, or the texture target's rect (ADR-060).
	uint32_t cw = 0, ch = 0;
	if (vk_client_geometry(c, &cw, &ch, NULL, false)) {
		*rw = (cw < dst_w) ? cw : dst_w;
		*rh = (ch < dst_h) ? ch : dst_h;
	}
#endif
}

// #491 part 3 — reset the Local2D descriptor pool at most once per frame. Both
// the pre-weave backdrop flatten and the post-weave overlay composite allocate
// sets from the one pool; vk_local2d_composite_begin_frame resets it, which
// would invalidate sets still referenced by a shared (un-submitted) cmd buffer
// if called twice. The per-frame guard is cleared at the top of layer_commit.
static void
vk_local2d_begin_frame_once(struct comp_vk_native_compositor *c)
{
	if (c->local2d_pool_reset_this_frame) {
		return;
	}
	vk_local2d_composite_begin_frame(&c->local2d, &c->vk);
	c->local2d_pool_reset_this_frame = true;
}

// Flatten one Local2D layer into @p target_fb (premultiplied), clamped to the
// region. Shared by the pre-weave backdrop flatten (#491 part 3, under-layers)
// and the post-weave overlay flatten (#439 Phase 3, over-layers) so the source
// geometry / flip / unpremult handling stays identical between the two.
//
// #1795 / ADR-044 §7: @p srgb_target says @p target_fb is an `_SRGB` view built
// over local2d.flatten_srgb_rp (vk_ensure_flatten_rt's honest scratch). The
// SOURCE VIEW FOLLOWS THE TARGET, as on D3D11 (9d8b073d5): into an `_SRGB`
// attachment sample the layer as its declared format — an `_SRGB` swapchain
// decodes on sample, a UNORM one is read as the linear values it holds — so
// the blend is linear and the attachment encodes once. Into a UNORM attachment
// (legacy hatch, or a bridge plane) keep the non-decoding view: bytes pass
// through exactly as before.
static void
vk_flatten_one_local2d_layer(struct comp_vk_native_compositor *c,
                             VkCommandBuffer cmd,
                             VkFramebuffer target_fb,
                             bool srgb_target,
                             struct comp_layer *layer,
                             uint32_t region_w,
                             uint32_t region_h)
{
	struct vk_bundle *vk = &c->vk;
	struct xrt_swapchain *sc = layer->sc_array[0];
	if (sc == NULL) {
		return;
	}
	uint32_t img_idx = layer->data.local_2d.sub.image_index;
	VkImageView src_view =
	    (VkImageView)(uintptr_t)(srgb_target ? comp_vk_native_swapchain_get_true_image_view(sc, img_idx)
	                                         : comp_vk_native_swapchain_get_image_view(sc, img_idx));
	if (src_view == VK_NULL_HANDLE) {
		return;
	}

	const struct xrt_rect *dr = &layer->data.local_2d.rect;
	int32_t dx = dr->offset.w, dy = dr->offset.h, dw = dr->extent.w, dh = dr->extent.h;
	if (dw <= 0 || dh <= 0) {
		return;
	}
	int32_t x0 = dx < 0 ? 0 : dx;
	int32_t y0 = dy < 0 ? 0 : dy;
	int32_t x1 = (dx + dw) > (int32_t)region_w ? (int32_t)region_w : (dx + dw);
	int32_t y1 = (dy + dh) > (int32_t)region_h ? (int32_t)region_h : (dy + dh);
	if (x1 <= x0 || y1 <= y0) {
		return;
	}
	float fx0 = (float)(x0 - dx) / (float)dw;
	float fy0 = (float)(y0 - dy) / (float)dh;
	float fx1 = (float)(x1 - dx) / (float)dw;
	float fy1 = (float)(y1 - dy) / (float)dh;

	struct xrt_normalized_rect nr = layer->data.local_2d.sub.norm_rect;
	if (nr.w <= 0.0f || nr.h <= 0.0f) {
		nr.x = 0.0f;
		nr.y = 0.0f;
		nr.w = 1.0f;
		nr.h = 1.0f;
	}
	float src_x = nr.x + nr.w * fx0;
	float src_w = nr.w * (fx1 - fx0);
	float src_y, src_h;
	if (layer->data.flip_y) {
		src_y = nr.y + nr.h * (1.0f - fy0);
		src_h = -(nr.h * (fy1 - fy0));
	} else {
		src_y = nr.y + nr.h * fy0;
		src_h = nr.h * (fy1 - fy0);
	}
	bool unpremult = (layer->data.flags & XRT_LAYER_COMPOSITION_UNPREMULTIPLIED_ALPHA_BIT) != 0;

	if (srgb_target) {
		vk_local2d_composite_flatten_draw_srgb(&c->local2d, vk, cmd, target_fb, region_w, region_h, src_view,
		                                       x0, y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), src_x, src_y,
		                                       src_w, src_h, unpremult);
	} else {
		vk_local2d_composite_flatten_draw(&c->local2d, vk, cmd, target_fb, region_w, region_h, src_view, x0, y0,
		                                  (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), src_x, src_y, src_w, src_h,
		                                  unpremult);
	}
}

#ifdef XRT_OS_WINDOWS
/*!
 * #1795 / ADR-044 §7 — the HONEST flatten under the weave-on-scanout split.
 *
 * A bridge plane is an imported typed-UNORM D3D11 texture, so it has no `_SRGB`
 * view to render through. Instead the selected Local2D layers flatten into the
 * private MUTABLE scratch through its `_SRGB` view — exactly the non-split
 * flatten — and the region is then vkCmdCopyImage'd into the plane. That copy is
 * a raw texel copy between two B8G8R8A8 images (never a blit, which would
 * convert), so the plane carries the same ENCODED bytes the scratch's UNORM view
 * reads, and the output-device lerp is unchanged.
 *
 * It records into the caller's plane command buffer, so it lands inside the
 * plane-write window the direct flatten used (same timeline signal/wait, same
 * keyed-mutex timing-only ordering, #1274), and like the direct flatten it only
 * runs on an app frame (#868/#875).
 *
 * Pre: @p plane's image has just been CLEARED and is in TRANSFER_DST_OPTIMAL.
 * Post (returns true): the region has been copied in and the plane is still in
 * TRANSFER_DST_OPTIMAL — the caller makes it SHADER_READ. Returns false having
 * recorded nothing when the honest path is unavailable (legacy hatch, no `_SRGB`
 * pipelines, a plane format the raw copy cannot serve, or no mutable scratch);
 * the caller then flattens straight into the plane as before.
 *
 * @param under  true = the 2D-under layers (backdrop plane, backdrop_scratch);
 *               false = the over-layers (Local2D plane, local2d_scratch).
 */
static bool
vk_split_flatten_via_scratch(struct comp_vk_native_compositor *c,
                             VkCommandBuffer cmd,
                             const struct comp_vk_deposit_plane *plane,
                             bool under,
                             int32_t proj_idx,
                             uint32_t region_w,
                             uint32_t region_h)
{
	struct vk_bundle *vk = &c->vk;
	if (!c->local2d_srgb_flatten_ready || plane == NULL || region_w == 0 || region_h == 0) {
		return false;
	}
	// The scratch is B8G8R8A8: a raw copy is only the identity into the same
	// texel layout and channel order.
	if (plane->format != VK_FORMAT_B8G8R8A8_UNORM && plane->format != VK_FORMAT_B8G8R8A8_SRGB) {
		static bool fmt_logged = false;
		if (!fmt_logged) {
			fmt_logged = true;
			U_LOG_W("VK split: plane format %d is not B8G8R8A8 — Local2D flattens byte-passthrough (#1795)",
			        (int)plane->format);
		}
		return false;
	}

	VkImage *s_img = under ? &c->backdrop_scratch : &c->local2d_scratch;
	VkDeviceMemory *s_mem = under ? &c->backdrop_scratch_mem : &c->local2d_scratch_mem;
	VkImageView *s_view = under ? &c->backdrop_scratch_view : &c->local2d_scratch_view;
	VkImageView *s_srgb = under ? &c->backdrop_scratch_srgb_view : &c->local2d_scratch_srgb_view;
	VkFramebuffer *s_fb = under ? &c->backdrop_scratch_fb : &c->local2d_scratch_fb;
	uint32_t *s_w = under ? &c->backdrop_scratch_w : &c->local2d_scratch_w;
	uint32_t *s_h = under ? &c->backdrop_scratch_h : &c->local2d_scratch_h;
	if (*s_img != VK_NULL_HANDLE && (*s_w != region_w || *s_h != region_h) && vk->vkQueueWaitIdle != NULL) {
		// On-change only (a region resize): the plane pass runs on a ring of
		// in-flight command buffers, so the old scratch may still be read by
		// a previous frame's copy when vk_ensure_flatten_rt frees it.
		vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	if (!vk_ensure_flatten_rt(c, s_img, s_mem, s_view, s_srgb, s_fb, s_w, s_h, region_w, region_h,
	                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
	                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                          under ? "backdrop scratch (split)" : "local2d scratch (split)") ||
	    *s_srgb == VK_NULL_HANDLE) {
		return false;
	}

	static bool logged = false;
	if (!logged) {
		logged = true;
		U_LOG_W(
		    "VK split: Local2D flattens in linear light into the private _SRGB scratch, raw-copied "
		    "into the bridge plane (format %d) (#1795)",
		    (int)plane->format);
	}

	// Scratch: clear transparent → COLOR_ATTACHMENT, flatten, → TRANSFER_SRC.
	// The source scope covers the previous frame's copy-out and flatten of this
	// single-buffered scratch (WAR), in case a plane pass is still in flight.
	vk_cmd_image_barrier_locked(vk, cmd, *s_img, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	VkClearColorValue transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
	vk->vkCmdClearColorImage(cmd, *s_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &k_color_sub);
	vk_cmd_image_barrier_locked(vk, cmd, *s_img, VK_ACCESS_TRANSFER_WRITE_BIT,
	                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                            k_color_sub);

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		// Exactly the direct plane flattens' selections: the backdrop takes
		// every Local2D layer before the projection (vk_flatten_backdrop_2d);
		// the overlay skips those unless it is a zones frame, which has no
		// under/over split (vk_split_flatten_local2d).
		const bool before_proj = proj_idx >= 0 && (int32_t)i < proj_idx;
		const bool take = under ? before_proj : !(!c->zones_frame && before_proj);
		if (!take) {
			continue;
		}
		vk_flatten_one_local2d_layer(c, cmd, *s_fb, true, layer, region_w, region_h);
	}

	vk_cmd_image_barrier_locked(vk, cmd, *s_img, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
	                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                            k_color_sub);

	// Plane: order the copy after the caller's whole-surface clear (WAW, same
	// layout), then copy the region top-left — the layout the bridge and the
	// output-device composite assume (#464).
	const VkImage plane_img = (VkImage)(uintptr_t)plane->image;
	vk_cmd_image_barrier_locked(vk, cmd, plane_img, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	VkImageCopy region = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffset = {0, 0, 0},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffset = {0, 0, 0},
	    .extent = {region_w < plane->width ? region_w : plane->width,
	               region_h < plane->height ? region_h : plane->height, 1},
	};
	vk->vkCmdCopyImage(cmd, *s_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, plane_img,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	return true;
}
#endif

// #491 part 3 — flatten the frame's 2D-UNDER Local2D layers (those BEFORE the
// projection in xrEndFrame list order) into backdrop_scratch (premultiplied),
// PRE-weave, and return its view + dims so the caller can hand it to the DP via
// xrt_display_processor_set_background_2d. The DP composites `backdrop over
// captured-desktop` as the under-3D background, so a semi-transparent backdrop
// reveals the desktop. Returns VK_NULL_HANDLE (out dims 0) when there are no
// under-layers (no projection, or all Local2D layers are over-layers) — the
// caller then clears the DP backdrop. Records into @p cmd only (does NOT
// submit); leaves backdrop_scratch in SHADER_READ_ONLY_OPTIMAL so it is
// DP-sampleable and outlives the process_atlas call (compositor-owned image).
static VkImageView
vk_flatten_backdrop_2d(struct comp_vk_native_compositor *c,
                       VkCommandBuffer cmd,
                       const struct comp_vk_deposit_plane *plane,
                       uint32_t dst_w,
                       uint32_t dst_h,
                       uint32_t *out_w,
                       uint32_t *out_h)
{
	struct vk_bundle *vk = &c->vk;
	*out_w = 0;
	*out_h = 0;
	(void)plane;

	if (!c->local2d_initialized || !c->local_2d_last_frame) {
		return VK_NULL_HANDLE;
	}

	// Under = Local2D layers BEFORE the projection in list order. No projection
	// ⟹ everything is an over-layer ⟹ no backdrop.
	int32_t proj_idx = -1;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			proj_idx = (int32_t)i;
			break;
		}
	}
	if (proj_idx < 0) {
		return VK_NULL_HANDLE;
	}
	bool have_under = false;
	for (int32_t i = 0; i < proj_idx; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			have_under = true;
			break;
		}
	}
	if (!have_under) {
		return VK_NULL_HANDLE;
	}

	uint32_t region_w, region_h;
	vk_window_region(c, dst_w, dst_h, &region_w, &region_h);
	if (region_w == 0 || region_h == 0) {
		return VK_NULL_HANDLE;
	}

	/*
	 * VK-1b (#1178) — WHERE THIS FLATTENS.
	 *
	 * Off the split it is the private `backdrop_scratch`, region-sized, exactly
	 * as it always was. Under the split the pixels have to reach the SCANOUT
	 * adapter, so the target is the bridge BACKDROP plane's deposit-backed
	 * VkImage instead — a D3D11 texture Vulkan renders straight into, with no
	 * copy anywhere (comp_vk_native_deposit.h). The plane is PANEL-sized and the
	 * draws stay region-sized: `vk_local2d_composite_flatten_draw` sets the
	 * render area from the region it is passed, so the content is anchored
	 * top-left inside the larger surface, which is the layout the bridge and the
	 * output-device composite both assume (#464).
	 */
	VkImage bd_image;
	VkFramebuffer bd_fb;
	VkImageView bd_view;
	// #1795: only the private scratch can be `_SRGB`-viewed; the bridge plane is
	// a typed-UNORM D3D11 texture, so a DIRECT plane flatten is byte-passthrough
	// (the honest plane route is vk_split_flatten_via_scratch, below).
	bool bd_srgb = false;
#ifdef XRT_OS_WINDOWS
	if (plane != NULL) {
		bd_image = (VkImage)(uintptr_t)plane->image;
		bd_view = (VkImageView)(uintptr_t)plane->view;
		if (!vk_plane_ensure_fb(c, &c->plane_bd_fb, &c->plane_bd_fb_view, bd_view, plane->width, plane->height,
		                        "backdrop plane")) {
			return VK_NULL_HANDLE;
		}
		bd_fb = c->plane_bd_fb;
	} else
#endif
	{
		// #1795: same contract as the over-flatten — `_SRGB` attachment,
		// encoded bytes through backdrop_scratch_view for the DP.
		if (!vk_ensure_flatten_rt(c, &c->backdrop_scratch, &c->backdrop_scratch_mem, &c->backdrop_scratch_view,
		                          &c->backdrop_scratch_srgb_view, &c->backdrop_scratch_fb,
		                          &c->backdrop_scratch_w, &c->backdrop_scratch_h, region_w, region_h,
		                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
		                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
		                          "backdrop scratch")) {
			return VK_NULL_HANDLE;
		}
		bd_image = c->backdrop_scratch;
		bd_view = c->backdrop_scratch_view;
		bd_fb = c->backdrop_scratch_fb;
		bd_srgb = c->backdrop_scratch_srgb_view != VK_NULL_HANDLE;
	}

	vk_local2d_begin_frame_once(c);

	// Clear transparent + → COLOR_ATTACHMENT (mirrors the local2d_scratch prep).
	// The clear covers the WHOLE surface, which on the panel-sized plane is also
	// what keeps pixels outside a shrinking region from surviving as content.
	vk_cmd_image_barrier_locked(vk, cmd, bd_image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	VkClearColorValue transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
	vk->vkCmdClearColorImage(cmd, bd_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &k_color_sub);

	// #1795: under the split, the honest route flattens into the private
	// `_SRGB` scratch and raw-copies the region into the (cleared) plane.
	bool via_scratch = false;
#ifdef XRT_OS_WINDOWS
	if (plane != NULL) {
		via_scratch = vk_split_flatten_via_scratch(c, cmd, plane, /*under=*/true, proj_idx, region_w, region_h);
	}
#endif
	if (via_scratch) {
		vk_cmd_image_barrier_locked(vk, cmd, bd_image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
	} else {
		vk_cmd_image_barrier_locked(vk, cmd, bd_image, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);

		// Flatten ONLY the under-layers (before the projection) into the backdrop.
		for (int32_t i = 0; i < proj_idx; i++) {
			struct comp_layer *layer = &c->layer_accum.layers[i];
			if (layer->data.type != XRT_LAYER_LOCAL_2D) {
				continue;
			}
			vk_flatten_one_local2d_layer(c, cmd, bd_fb, bd_srgb, layer, region_w, region_h);
		}

		vk_cmd_image_barrier_locked(
		    vk, cmd, bd_image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
	}

	static bool logged = false;
	if (!logged) {
		logged = true;
		U_LOG_W("VK #491 part3: flattened 2D-under backdrop %ux%u (handed to DP set_background_2d)",
		        region_w, region_h);
	}

	*out_w = region_w;
	*out_h = region_h;
	return bd_view;
}

#ifdef XRT_OS_WINDOWS
/*!
 * VK-1b (#1178) — the index of this frame's projection layer, or -1.
 *
 * The under/over split is list order around the projection (#491 part 3), so both
 * the backdrop flatten and the over-layer test need this same scan.
 */
static int32_t
vk_frame_proj_index(struct comp_vk_native_compositor *c)
{
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			return (int32_t)i;
		}
	}
	return -1;
}

static bool
vk_frame_has_over_local2d(struct comp_vk_native_compositor *c)
{
	if (!c->local_2d_last_frame) {
		return false;
	}
	/*
	 * A zones frame has no under/over split (2D-under is reserved in v1), so
	 * every Local2D layer in one is an over-layer.
	 */
	if (c->zones_frame) {
		return true;
	}
	const int32_t proj_idx = vk_frame_proj_index(c);
	if (proj_idx < 0) {
		// No projection ⟹ nothing is "under" it ⟹ everything is an overlay.
		return true;
	}
	for (uint32_t i = (uint32_t)proj_idx; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			return true;
		}
	}
	return false;
}

/*!
 * VK-1b (#1178) — a content digest and destination box for one side of the
 * frame's Local2D layers.
 *
 * The digest is the bridge's change-skip key, and it is not an optimisation: a
 * full-window RGBA plane at 4K60 is ~2 GB/s on its own, so a plane that did not
 * change must not be copied. The IMAGE INDEX is what makes it safe rather than
 * optimistic — the swapchain hands indices out round-robin, so an app that
 * redraws hashes differently every frame while an app that has stopped acquiring
 * keeps its index and genuinely has not changed.
 *
 * TODO(#1178 VK-1b): the third copy of this. `d3d11_local2d_digest`
 * (src/xrt/compositor/d3d11/comp_d3d11_compositor.cpp) and `d3d12_local2d_digest`
 * (src/xrt/compositor/d3d12/comp_d3d12_compositor.cpp:7043) are the other two,
 * and all three feed the SAME bridge — a divergence here is a divergence in what
 * "the plane changed" means. Extraction into one shared helper is tracked
 * separately; it touches two shipped legs, and this epic's rule is
 * land-before-restructure.
 *
 * @param proj_idx This frame's projection index, or -1.
 * @param over false selects the UNDER layers (the backdrop), true the OVER ones.
 * @param[out] out_box The union destination box, in region pixels. When the side
 *        carries no layers this is the WHOLE region: the plane is then a cleared
 *        region, and the clear itself is what has to reach the other adapter.
 */
static void
vk_local2d_digest(struct comp_vk_native_compositor *c,
                  int32_t proj_idx,
                  bool over,
                  uint32_t region_w,
                  uint32_t region_h,
                  struct xrt_rect *out_box,
                  uint64_t *out_hash)
{
	uint64_t hash = 1469598103934665603ull;
#define VK_DIGEST_MIX(v)                                                                                               \
	do {                                                                                                           \
		hash = (hash ^ (uint64_t)(v)) * 1099511628211ull;                                                      \
	} while (0)

	VK_DIGEST_MIX(region_w);
	VK_DIGEST_MIX(region_h);

	int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
	uint32_t counted = 0;

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		// Zones frames have no under/over split — every layer is an overlay.
		const bool is_under = !c->zones_frame && proj_idx >= 0 && (int32_t)i < proj_idx;
		if (is_under == over) {
			continue;
		}
		counted++;

		const struct xrt_rect r = layer->data.local_2d.rect;
		const struct xrt_normalized_rect nr = layer->data.local_2d.sub.norm_rect;
		VK_DIGEST_MIX((uint64_t)(uintptr_t)layer->sc_array[0]);
		VK_DIGEST_MIX(layer->data.local_2d.sub.image_index);
		VK_DIGEST_MIX((uint32_t)r.offset.w);
		VK_DIGEST_MIX((uint32_t)r.offset.h);
		VK_DIGEST_MIX((uint32_t)r.extent.w);
		VK_DIGEST_MIX((uint32_t)r.extent.h);
		VK_DIGEST_MIX((uint32_t)layer->data.local_2d.sub.rect.offset.w);
		VK_DIGEST_MIX((uint32_t)layer->data.local_2d.sub.rect.offset.h);
		VK_DIGEST_MIX((uint32_t)layer->data.local_2d.sub.rect.extent.w);
		VK_DIGEST_MIX((uint32_t)layer->data.local_2d.sub.rect.extent.h);
		VK_DIGEST_MIX((uint32_t)(nr.x * 65536.0f));
		VK_DIGEST_MIX((uint32_t)(nr.y * 65536.0f));
		VK_DIGEST_MIX((uint32_t)(nr.w * 65536.0f));
		VK_DIGEST_MIX((uint32_t)(nr.h * 65536.0f));
		VK_DIGEST_MIX((uint32_t)layer->data.flip_y);
		VK_DIGEST_MIX((uint32_t)layer->data.flags);

		if (r.offset.w < x0) {
			x0 = r.offset.w;
		}
		if (r.offset.h < y0) {
			y0 = r.offset.h;
		}
		if (r.offset.w + r.extent.w > x1) {
			x1 = r.offset.w + r.extent.w;
		}
		if (r.offset.h + r.extent.h > y1) {
			y1 = r.offset.h + r.extent.h;
		}
	}
#undef VK_DIGEST_MIX

	if (counted == 0 || x1 <= x0 || y1 <= y0) {
		out_box->offset.w = 0;
		out_box->offset.h = 0;
		out_box->extent.w = (int32_t)region_w;
		out_box->extent.h = (int32_t)region_h;
	} else {
		if (x0 < 0) {
			x0 = 0;
		}
		if (y0 < 0) {
			y0 = 0;
		}
		if (x1 > (int32_t)region_w) {
			x1 = (int32_t)region_w;
		}
		if (y1 > (int32_t)region_h) {
			y1 = (int32_t)region_h;
		}
		out_box->offset.w = x0;
		out_box->offset.h = y0;
		out_box->extent.w = (x1 > x0) ? (x1 - x0) : 0;
		out_box->extent.h = (y1 > y0) ? (y1 - y0) : 0;
	}

	// 0 is the bridge's reserved "this frame does not use the plane".
	*out_hash = (hash == 0) ? 1u : hash;
}

/*!
 * Allocate a split-side pass's own pool + command-buffer ring. Idempotent.
 *
 * Parameterised over the storage so the plane pass and the window-space pass
 * each get their own ring (#1406) without a second copy of the recycling rule.
 */
static bool
vk_split_cmd_ring_ensure(struct comp_vk_native_compositor *c,
                         VkCommandPool *pool,
                         VkCommandBuffer *bufs,
                         uint64_t *values,
                         uint32_t *next,
                         const char *what)
{
	struct vk_bundle *vk = &c->vk;
	if (*pool != VK_NULL_HANDLE) {
		return true;
	}
	VkCommandPoolCreateInfo pool_ci = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
	    .queueFamilyIndex = vk->main_queue->family_index,
	};
	if (vk->vkCreateCommandPool(vk->device, &pool_ci, NULL, pool) != VK_SUCCESS) {
		*pool = VK_NULL_HANDLE;
		U_LOG_W("#918 VK-1b: the %s command pool could not be created — that pass does not "
		        "transport this session; the weave is unaffected",
		        what);
		return false;
	}
	VkCommandBufferAllocateInfo cba = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = *pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = VK_SPLIT_PLANE_CMD_RING,
	};
	if (vk->vkAllocateCommandBuffers(vk->device, &cba, bufs) != VK_SUCCESS) {
		vk->vkDestroyCommandPool(vk->device, *pool, NULL);
		*pool = VK_NULL_HANDLE;
		return false;
	}
	for (uint32_t i = 0; i < VK_SPLIT_PLANE_CMD_RING; i++) {
		values[i] = 0;
	}
	*next = 0;
	return true;
}

/*!
 * Take the next ring entry whose last submit has RETIRED, or -1 when every entry
 * is still in flight.
 *
 * The retirement test is a non-blocking timeline query, never a wait: resetting a
 * command buffer the GPU is still executing is undefined behaviour, and blocking
 * until it is not is the #925 wedge class.
 */
static int32_t
vk_split_cmd_ring_take(struct comp_vk_native_compositor *c,
                       struct comp_vk_deposit *dep,
                       uint64_t *values,
                       uint32_t *next)
{
	struct vk_bundle *vk = &c->vk;
	const VkSemaphore timeline = comp_vk_deposit_get_timeline(dep);

	for (uint32_t n = 0; n < VK_SPLIT_PLANE_CMD_RING; n++) {
		const uint32_t i = (*next + n) % VK_SPLIT_PLANE_CMD_RING;
		if (values[i] == 0) {
			*next = (i + 1) % VK_SPLIT_PLANE_CMD_RING;
			return (int32_t)i; // never used
		}
		if (timeline == VK_NULL_HANDLE || vk->vkGetSemaphoreCounterValue == NULL) {
			// No timeline to ask — fence-less (keyed-mutex, #1274) mode.
			// Reuse is safe by frame structure, not by nothing running:
			// this frame's submits sit behind the PREVIOUS frame's
			// per-frame CPU wait (#837), so an entry submitted last frame
			// has retired by the time this frame asks for it. If #837's
			// wait is removed, this branch needs a real retirement test.
			// (The hub route's deferred compose wait is gated OFF for
			// fence-less deposits for exactly this reason.)
			*next = (i + 1) % VK_SPLIT_PLANE_CMD_RING;
			return (int32_t)i;
		}
		uint64_t now = 0;
		if (vk->vkGetSemaphoreCounterValue(vk->device, timeline, &now) != VK_SUCCESS) {
			return -1;
		}
		if (now >= values[i]) {
			*next = (i + 1) % VK_SPLIT_PLANE_CMD_RING;
			return (int32_t)i;
		}
	}
	return -1;
}

/*!
 * #1406 — composite this frame's window-space (HUD) layers into the atlas on the
 * SPLIT path.
 *
 * The windowed path does this inside @ref vk_dp_weave_and_present, which the
 * split replaces wholesale: with the weave moved to the scanout adapter that
 * function never runs, so on a weave-on-scanout box every app-authored 2D
 * overlay — a transport bar, a button strip — was submitted, validated,
 * accepted, and then silently never drawn. The app still hit-tests it (the
 * layer only ever lost its PIXELS), which is what makes the symptom read as a
 * rendering bug rather than a dropped layer.
 *
 * Ordering, like the plane pass: its own command buffer, its own value claimed
 * on the deposit timeline AFTER the atlas submit, and it must run BEFORE the
 * handoff is taken — @ref comp_vk_deposit_get_handoff reports the latest claimed
 * value, so the single `Wait` @ref comp_hub_d3d11_submit_atlas takes on the other
 * adapter then covers this pass too.
 *
 * A repaint never reaches here (it replays inside the split), which is the same
 * exclusion #868 spells out for the windowed site: this pass samples the APP's
 * own layer swapchain images, and a repaint has no claim on those.
 */
static void
vk_split_composite_window_space(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;

	if (c->split == NULL || c->renderer == NULL) {
		return;
	}
	bool has_ws = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_WINDOW_SPACE) {
			has_ws = true;
			break;
		}
	}
	if (!has_ws) {
		// No overlay this frame: claim nothing, submit nothing.
		return;
	}
	struct comp_vk_deposit *dep = comp_vk_native_renderer_get_deposit(c->renderer);
	if (dep == NULL) {
		return;
	}
	if (!vk_split_cmd_ring_ensure(c, &c->ws_cmd_pool, c->ws_cmd, c->ws_cmd_value, &c->ws_cmd_next,
	                             "window-space")) {
		return;
	}
	const int32_t ring = vk_split_cmd_ring_take(c, dep, c->ws_cmd_value, &c->ws_cmd_next);
	if (ring < 0) {
		/*
		 * Every entry still in flight. Skip the overlay for this frame rather
		 * than stall — one stale frame of a fading HUD, never the #925 wedge.
		 */
		return;
	}
	const VkCommandBuffer cmd = c->ws_cmd[ring];
	if (vk->vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) {
		return;
	}
	VkCommandBufferBeginInfo begin_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &begin_info);

	uint32_t atlas_w = 0, atlas_h = 0;
	comp_vk_native_renderer_get_atlas_dimensions(c->renderer, &atlas_w, &atlas_h);
	vk_compositor_render_window_space_into_atlas(
	    c, cmd, (VkImage)(uintptr_t)comp_vk_native_renderer_get_atlas_image(c->renderer),
	    (VkImageView)(uintptr_t)comp_vk_native_renderer_get_atlas_view(c->renderer), atlas_w, atlas_h,
	    c->eff_layout.tile_w, c->eff_layout.tile_h, c->eff_layout.cols, c->eff_layout.rows);

	vk->vkEndCommandBuffer(cmd);

	/*
	 * Same bidirectional-fence discipline as the plane pass: signal so the
	 * bridge's read is ordered behind this blend, and (fence-less deposits) fall
	 * back to one bounded CPU wait rather than racing the D3D11 staging copy.
	 */
	VkSemaphore sem = VK_NULL_HANDLE;
	uint64_t signal_value = 0;
	comp_vk_deposit_claim_signal(dep, &sem, &signal_value);
	VkTimelineSemaphoreSubmitInfo timeline_info = {
	    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
	};
	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	if (sem != VK_NULL_HANDLE) {
		timeline_info.signalSemaphoreValueCount = 1;
		timeline_info.pSignalSemaphoreValues = &signal_value;
		submit_info.pNext = &timeline_info;
		submit_info.signalSemaphoreCount = 1;
		submit_info.pSignalSemaphores = &sem;
	}

	if (vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit_info, VK_NULL_HANDLE) != VK_SUCCESS) {
		// The claimed value would never be signalled — give it back.
		if (sem != VK_NULL_HANDLE) {
			comp_vk_deposit_abandon_signal(dep);
		}
		return;
	}
	if (sem == VK_NULL_HANDLE && vk->vkQueueWaitIdle != NULL) {
		vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	c->ws_cmd_value[ring] = signal_value;
}

/*!
 * #2340 — DXR_ATLAS_ENCODING=pq on the SPLIT path: re-encode the atlas as PQ
 * for the split's D3D11 weaver, the one that weaves it. That DP is asked once
 * through its `accepts_atlas_encoding` slot (#2294) and, if it accepts, told
 * PQ through the split, which re-sends it to a DP swapped in later. The deposit
 * maps the A2B10G10R10 atlas to R10G10B10A2, the format the D3D11 tier encodes.
 *
 * Same ordering and fencing as the window-space pass above: its own ring entry,
 * a deposit-timeline value claimed AFTER the atlas and window-space submits and
 * BEFORE the handoff, so the one `Wait` comp_hub_d3d11_submit_atlas takes covers
 * it. A repaint replays inside the split over a slot already encoded.
 *
 * A ring with every entry still in flight skips the encode for that frame
 * rather than stall (the #925 rule). The DP has been told PQ, so an atlas
 * that missed the pass must not reach it: false tells the caller to release
 * the slot without handing it over, and that frame presents nothing (#918 F4),
 * leaving the last encoded frame on the panel. The CPU-paced frame structure
 * the ring relies on makes it practically unreachable.
 *
 * @return false only when PQ is in effect and this frame's atlas was NOT
 *         encoded; true otherwise (encoded, or PQ not in effect).
 */
static bool
vk_split_encode_atlas_pq(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;

	if (!vk_pq_requested() || c->split == NULL || c->renderer == NULL) {
		return true;
	}
	if (!c->pq_split_checked) {
		c->pq_split_checked = true;
		c->pq_split_active =
		    vk_pq_atlas_format_ok(c) && comp_hub_d3d11_accepts_atlas_encoding(c->split, XRT_ATLAS_ENCODING_PQ);
		if (!c->pq_warned_format) {
			U_LOG_W("DXR_ATLAS_ENCODING=pq (#2340, experimental): %s",
			        c->pq_split_active ? "split D3D11 DP accepts PQ - weaving a PQ atlas"
			                           : "split D3D11 DP does not accept PQ - keeping the sRGB atlas");
		}
		if (c->pq_split_active) {
			comp_hub_d3d11_set_atlas_encoding(c->split, XRT_ATLAS_ENCODING_PQ);
		}
	}
	if (!c->pq_split_active) {
		return true;
	}
	struct comp_vk_deposit *dep = comp_vk_native_renderer_get_deposit(c->renderer);
	if (dep == NULL) {
		return false;
	}
	if (!vk_split_cmd_ring_ensure(c, &c->pq_cmd_pool, c->pq_cmd, c->pq_cmd_value, &c->pq_cmd_next, "PQ encode")) {
		// No ring at all is permanent, unlike a busy one: stop declaring PQ.
		U_LOG_W("DXR_ATLAS_ENCODING=pq (#2340, experimental): no command ring for the PQ pass - PQ off");
		c->pq_split_active = false;
		comp_hub_d3d11_set_atlas_encoding(c->split, XRT_ATLAS_ENCODING_ENCODED);
		return true;
	}
	const int32_t ring = vk_split_cmd_ring_take(c, dep, c->pq_cmd_value, &c->pq_cmd_next);
	if (ring < 0) {
		return false; // every entry still in flight: see above
	}
	const VkCommandBuffer cmd = c->pq_cmd[ring];
	if (vk->vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) {
		return false;
	}
	VkCommandBufferBeginInfo begin_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &begin_info);
	const bool encoded = comp_vk_native_renderer_encode_atlas_pq(c->renderer, cmd);
	vk->vkEndCommandBuffer(cmd);
	if (!encoded) {
		// The pass cannot be built: stop declaring PQ (nothing was recorded).
		U_LOG_W("DXR_ATLAS_ENCODING=pq (#2340, experimental): the PQ pass is unavailable - PQ off");
		c->pq_split_active = false;
		comp_hub_d3d11_set_atlas_encoding(c->split, XRT_ATLAS_ENCODING_ENCODED);
		return true; // PQ is off from here on, so this sRGB atlas is declared right
	}

	VkSemaphore sem = VK_NULL_HANDLE;
	uint64_t signal_value = 0;
	comp_vk_deposit_claim_signal(dep, &sem, &signal_value);
	VkTimelineSemaphoreSubmitInfo timeline_info = {
	    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
	};
	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	if (sem != VK_NULL_HANDLE) {
		timeline_info.signalSemaphoreValueCount = 1;
		timeline_info.pSignalSemaphoreValues = &signal_value;
		submit_info.pNext = &timeline_info;
		submit_info.signalSemaphoreCount = 1;
		submit_info.pSignalSemaphores = &sem;
	}
	if (vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit_info, VK_NULL_HANDLE) != VK_SUCCESS) {
		// The claimed value would never be signalled — give it back.
		if (sem != VK_NULL_HANDLE) {
			comp_vk_deposit_abandon_signal(dep);
		}
		return false;
	}
	if (sem == VK_NULL_HANDLE && vk->vkQueueWaitIdle != NULL) {
		vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	c->pq_cmd_value[ring] = signal_value;
	return true;
}

/*!
 * VK-1b-2 — flatten this frame's OVER Local2D layers into the LOCAL2D plane.
 *
 * The `twod` half of vk_composite_local_2d, and ONLY that half: under the split
 * the lerp itself runs on the OUTPUT device (comp_d3d11_outcomp), against the
 * pixels this flatten sends across. Which is also why the private
 * `local2d_scratch` is untouched here — it lives on the wrong adapter.
 *
 * This is the one part of the composite that reads app-owned memory (the app's
 * own Local2D swapchain images), which is exactly why it belongs to the app frame
 * and never to a repaint.
 */
static bool
vk_split_flatten_local2d(struct comp_vk_native_compositor *c,
                         VkCommandBuffer cmd,
                         const struct comp_vk_deposit_plane *plane,
                         int32_t proj_idx,
                         uint32_t region_w,
                         uint32_t region_h)
{
	struct vk_bundle *vk = &c->vk;
	const VkImage img = (VkImage)(uintptr_t)plane->image;

	if (!vk_plane_ensure_fb(c, &c->plane_l2d_fb, &c->plane_l2d_fb_view, (VkImageView)(uintptr_t)plane->view,
	                        plane->width, plane->height, "local2d plane")) {
		return false;
	}

	vk_local2d_begin_frame_once(c);

	// Clear the WHOLE surface transparent. On a panel-sized plane that is also
	// what stops pixels outside a shrinking region surviving as content.
	vk_cmd_image_barrier_locked(vk, cmd, img, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	VkClearColorValue transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
	vk->vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &k_color_sub);

	// #1795 / ADR-044 §7: the honest route flattens into the private `_SRGB`
	// scratch and raw-copies the region into the (just cleared) plane.
	if (vk_split_flatten_via_scratch(c, cmd, plane, /*under=*/false, proj_idx, region_w, region_h)) {
		vk_cmd_image_barrier_locked(vk, cmd, img, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
		return true;
	}

	vk_cmd_image_barrier_locked(vk, cmd, img, VK_ACCESS_TRANSFER_WRITE_BIT,
	                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                            k_color_sub);

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		// Under-layers are the DP backdrop and ride the BACKDROP plane. A zones
		// frame has no under/over split (2D-under reserved in v1), so every
		// Local2D layer in one flattens here.
		if (!c->zones_frame && proj_idx >= 0 && (int32_t)i < proj_idx) {
			continue;
		}
		// #1795: legacy route — the plane is a typed-UNORM D3D11 texture
		// (no `_SRGB` view), so a direct flatten is byte-passthrough.
		vk_flatten_one_local2d_layer(c, cmd, c->plane_l2d_fb, false, layer, region_w, region_h);
	}

	vk_cmd_image_barrier_locked(vk, cmd, img, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
	                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
	return true;
}

/*!
 * VK-1b-2 — resolve this frame's mask REQUEST and raster it on the out device.
 *
 * Every input is CPU-side, which is why the mask is REBUILT where it is consumed
 * rather than transported. See comp_hub_d3d11_raster_mask for why this runs in the
 * deposit half here and from a captured request on the D3D12 leg.
 *
 * @return the resolved `COMP_HUB_D3D11_MASK_*` kind, or NONE when the frame needs
 *         no mask (or the raster failed, which degrades only the composite).
 */
static uint32_t
vk_split_raster_frame_mask(struct comp_vk_native_compositor *c, int32_t proj_idx, uint32_t region_w, uint32_t region_h)
{
	struct xrt_rect rects[XRT_MAX_LAYERS];
	float feather[XRT_MAX_LAYERS];
	uint32_t count = 0;
	uint32_t kind = COMP_HUB_D3D11_MASK_NONE;

	memset(feather, 0, sizeof(feather));

	if (c->zones_frame) {
		bool any_feather = false;
		for (uint32_t i = 0; i < c->layer_accum.layer_count && count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				continue;
			}
			feather[count] = c->layer_accum.layers[i].data.zone_3d.feather_px;
			if (feather[count] > 0.0f) {
				any_feather = true;
			}
			rects[count++] = c->layer_accum.layers[i].data.zone_3d.rect;
		}
		/*
		 * #803 — a feathered frame's COMPOSITE samples the ramp; the published
		 * WISH stays binary, because cosmetics never enter the wish. This rung
		 * rasters ONE mask per frame, so a feathered frame gets the ramp and
		 * skips the publish rather than publishing ramped geometry.
		 */
		kind = any_feather ? COMP_HUB_D3D11_MASK_ZONE_FEATHER : COMP_HUB_D3D11_MASK_ZONE_BINARY;
	} else {
		for (uint32_t i = 0; i < c->layer_accum.layer_count && count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_LOCAL_2D) {
				continue;
			}
			if (proj_idx >= 0 && (int32_t)i < proj_idx) {
				continue; // under-layer (backdrop) — not part of the overlay mask
			}
			rects[count++] = c->layer_accum.layers[i].data.local_2d.rect;
		}
		kind = COMP_HUB_D3D11_MASK_IMPLICIT;
	}

	if (count == 0) {
		return COMP_HUB_D3D11_MASK_NONE;
	}
	if (!comp_hub_d3d11_raster_mask(c->split, kind, rects, feather, count, region_w, region_h)) {
		return COMP_HUB_D3D11_MASK_NONE;
	}
	return kind;
}

/*!
 * The split/hub route's zone-wish CONTENT signature: the generation the vendor
 * evaluates must advance when the published geometry changes, and only then.
 *
 * This route used to bump zone_publish_seq on every frame. The publish contract
 * is "republish every frame (the screen anchor rides it), advance the generation
 * on a content change": a vendor reads the wish back once per generation, and a
 * non-blocking reader that restarts its readback for each new generation never
 * finishes one when every frame is new, so the wish was never evaluated and the
 * lens never followed the zones (the D3D12 reroute's same bug, fixed there with
 * d3d12_reroute_wish_content_sig; this mirrors it).
 *
 * Covers both sources unconditionally: the app-authored plane's content key, and
 * the auto raster's kind, region and zone rects. NOT the screen anchor (it rides
 * every publish) and NOT the feather (a composite-only cosmetic; the published
 * wish is binary). A change in the source the publish does not take mints one
 * redundant generation, which costs one evaluation; the reverse could leave stale
 * geometry, so the bias is deliberate.
 */
static uint64_t
vk_split_wish_content_sig(struct comp_vk_native_compositor *c,
                          uint64_t plane_key,
                          uint32_t mask_kind,
                          uint32_t region_w,
                          uint32_t region_h)
{
	uint64_t h = 1469598103934665603ull; // FNV-1a 64 offset basis
#define WISH_MIX(v) (h = (h ^ (uint64_t)(v)) * 1099511628211ull)
	WISH_MIX(plane_key);
	WISH_MIX(mask_kind);
	WISH_MIX(region_w);
	WISH_MIX(region_h);
	for (uint32_t i = 0; i < c->layer_accum.layer_count && i < XRT_MAX_LAYERS; i++) {
		if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
			continue;
		}
		const struct xrt_rect *r = &c->layer_accum.layers[i].data.zone_3d.rect;
		WISH_MIX((uint32_t)r->offset.w);
		WISH_MIX((uint32_t)r->offset.h);
		WISH_MIX((uint32_t)r->extent.w);
		WISH_MIX((uint32_t)r->extent.h);
	}
#undef WISH_MIX
	return h != 0 ? h : 1; // 0 = no wish standing
}

/*!
 * Neither plane transports this frame. The recipe then stamps both invalid,
 * which is the honest answer — a slot must never claim pixels it does not have.
 */
static void
vk_split_unstage_planes(struct comp_vk_native_compositor *c)
{
	comp_hub_d3d11_stage_backdrop(c->split, NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	comp_hub_d3d11_stage_no_composite(c->split);
}

static void
vk_split_stage_planes(struct comp_vk_native_compositor *c, uint32_t tgt_w, uint32_t tgt_h)
{
	struct vk_bundle *vk = &c->vk;

	if (c->split == NULL || c->renderer == NULL) {
		return;
	}
	struct comp_vk_deposit *dep = comp_vk_native_renderer_get_deposit(c->renderer);
	if (dep == NULL || !c->local2d_initialized) {
		vk_split_unstage_planes(c);
		return;
	}

	/*
	 * Sized at the PANEL, once. `comp_xbridge_info::panel_width/height` states
	 * the rule: a window can never exceed the panel, so a plane allocated here
	 * fits every region the session will ever composite — and allocating once
	 * keeps the plane structurally outside the R2 resize hysteresis, where a
	 * per-size realloc of NT-shared textures on the frame path is exactly what
	 * cost 21 of 50 frames on the D3D11 leg (#1091).
	 */
	uint32_t panel_w = 0, panel_h = 0;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		panel_w = c->xdev->hmd->screens[0].w_pixels;
		panel_h = c->xdev->hmd->screens[0].h_pixels;
	}
	if (panel_w == 0 || panel_h == 0) {
		vk_split_unstage_planes(c);
		return;
	}

	const bool want_bd = comp_vk_deposit_plane_ensure(dep, COMP_VK_DEPOSIT_PLANE_BACKDROP, panel_w, panel_h,
	                                                  VK_FORMAT_B8G8R8A8_UNORM);
	const bool want_l2d = comp_vk_deposit_plane_ensure(dep, COMP_VK_DEPOSIT_PLANE_LOCAL2D, panel_w, panel_h,
	                                                   VK_FORMAT_B8G8R8A8_UNORM);
	struct comp_vk_deposit_plane pl = {0};
	struct comp_vk_deposit_plane pl2d = {0};
	const bool have_bd = want_bd && comp_vk_deposit_plane_get(dep, COMP_VK_DEPOSIT_PLANE_BACKDROP, &pl);
	const bool have_l2d = want_l2d && comp_vk_deposit_plane_get(dep, COMP_VK_DEPOSIT_PLANE_LOCAL2D, &pl2d);
	if (!have_bd && !have_l2d) {
		// Feature-local degrade: no 2D this session, weave untouched.
		vk_split_unstage_planes(c);
		return;
	}

	/*
	 * #918 review F4 — the composite REGION moved. The planes are panel-sized, so
	 * a shrink leaves stale pixels outside the new region and the per-slot dirty
	 * box union would carry them across as content. The flattens below re-clear
	 * the whole surface every frame, so all that is owed here is telling every
	 * egress slot it needs a FULL refresh rather than this frame's box.
	 */
	uint32_t region_w = 0, region_h = 0;
	vk_window_region(c, tgt_w, tgt_h, &region_w, &region_h);
	if (region_w != c->plane_region_w || region_h != c->plane_region_h) {
		c->plane_region_w = region_w;
		c->plane_region_h = region_h;
		comp_hub_d3d11_invalidate_plane(c->split, COMP_XBRIDGE_PLANE_BACKDROP);
		comp_hub_d3d11_invalidate_plane(c->split, COMP_XBRIDGE_PLANE_LOCAL2D);
	}

	/*
	 * The plane pass gets its OWN command buffer and its own submit, for one
	 * reason: the atlas submit has already happened inside
	 * comp_vk_native_renderer_draw, and the deposit's timeline value it claimed
	 * is what the bridge waits on. Claiming a SECOND value here — after it, on
	 * the same monotonic timeline — makes the handoff's `fence_value` cover the
	 * planes as well as the atlas, so the single `ID3D11DeviceContext4::Wait`
	 * comp_hub_d3d11_submit_atlas already takes orders BOTH.
	 */
	if (!vk_split_cmd_ring_ensure(c, &c->plane_cmd_pool, c->plane_cmd, c->plane_cmd_value,
	                             &c->plane_cmd_next, "plane")) {
		vk_split_unstage_planes(c);
		return;
	}
	const int32_t ring = vk_split_cmd_ring_take(c, dep, c->plane_cmd_value, &c->plane_cmd_next);
	if (ring < 0) {
		/*
		 * Every entry is still in flight. Skip the plane update for this frame
		 * rather than stall: the bridge change-skips on the unchanged seq and
		 * the previous backdrop stands, which is one frame stale at worst. The
		 * plane is NOT un-staged — un-staging would stamp it invalid and blank
		 * the 2D-under band for a frame, which is a flicker, not a degradation.
		 */
		return;
	}
	const VkCommandBuffer cmd = c->plane_cmd[ring];

	if (vk->vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) {
		vk_split_unstage_planes(c);
		return;
	}
	VkCommandBufferBeginInfo begin_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->vkBeginCommandBuffer(cmd, &begin_info);

	const int32_t proj_idx = vk_frame_proj_index(c);

	uint32_t bd_w = 0, bd_h = 0;
	VkImageView bd_view = VK_NULL_HANDLE;
	if (have_bd) {
		bd_view = vk_flatten_backdrop_2d(c, cmd, &pl, tgt_w, tgt_h, &bd_w, &bd_h);
	}

	/*
	 * VK-1b-2 — the LOCAL2D `twod` flatten, into the second plane and into the
	 * SAME command buffer, so one submit and one timeline value cover both. A
	 * zones frame always flattens (even with zero Local2D layers: MODE_ZONES
	 * writes M·weave over transparent, and pixels outside every zone present
	 * alpha 0), which is why the test is not simply "are there over-layers".
	 */
	// A legacy AUTHORED mask composites even with zero Local2D layers - it is a
	// designer cutout over the weave, and its `twod` side is then a cleared
	// region, which is itself content that has to reach the other adapter.
	const bool want_composite =
	    have_l2d && (c->zones_frame || vk_frame_has_over_local2d(c) || vk_frame_authored_mask(c) != NULL);
	bool l2d_ok = false;
	if (want_composite) {
		l2d_ok = vk_split_flatten_local2d(c, cmd, &pl2d, proj_idx, region_w, region_h);
	}

	/*
	 * VK-1b-3 - the authored mask's snapshot, into the SAME command buffer.
	 * The plane was bound at the top of layer_commit (before anything was
	 * recorded, so a bind failure could retire cleanly); this is the copy that
	 * fills it, and riding the plane pass is what gives it the pass's own
	 * timeline wait against the producer's read of the previous frame.
	 */
	struct comp_vk_native_zone_mask *const amask = vk_frame_authored_mask(c);
	struct comp_vk_deposit_plane plmask = {0};
	bool mask_ok = false;
	if (amask != NULL && comp_vk_deposit_plane_get(dep, COMP_VK_DEPOSIT_PLANE_MASK, &plmask)) {
		vk_split_snapshot_mask_plane(c, cmd, &plmask, amask);
		mask_ok = true;
	}

	vk->vkEndCommandBuffer(cmd);

	if (bd_view == VK_NULL_HANDLE && !l2d_ok && !mask_ok) {
		/*
		 * The frame has no 2D and no authored mask. Nothing was recorded worth
		 * submitting,
		 * and - critically - no timeline value was claimed, so nothing can be
		 * left waiting on one. Un-stage: the weave then CLEARS the display
		 * processor's background and skips the composite, which is what "this
		 * frame has no 2D" means.
		 */
		vk_split_unstage_planes(c);
		return;
	}

	/*
	 * Signal the deposit timeline so the bridge's read of the plane is ordered
	 * behind this flatten, and WAIT on the plane release value so this flatten is
	 * ordered behind the bridge's read of the PREVIOUS frame's. Both halves are
	 * queue operations on one bidirectional fence; neither is a CPU wait, and
	 * they are what let the plane be single-buffered.
	 */
	VkSemaphore sem = VK_NULL_HANDLE;
	uint64_t signal_value = 0;
	comp_vk_deposit_claim_signal(dep, &sem, &signal_value);
	const uint64_t wait_value = comp_vk_deposit_plane_wait_value(dep);
	/*
	 * #2317 P2c: on the hub's DIRECT ingress the planes are read IN PLACE by
	 * every weave and repaint, so this rewrite also waits out the hub's latest
	 * read, on its consumer fence (imported as a second timeline). Fence mode
	 * only — keyed-mutex deposits keep their timing-only planes (#1274).
	 */
	const VkSemaphore hub_sem = comp_vk_deposit_get_hub_timeline(dep);
	const uint64_t hub_value = comp_hub_d3d11_get_plane_release_value(c->split);
	VkPipelineStageFlags wait_stages[2] = {
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
	};
	VkSemaphore wait_sems[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
	uint64_t wait_values[2] = {0, 0};
	uint32_t wait_count = 0;

	VkTimelineSemaphoreSubmitInfo timeline_info = {
	    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
	};
	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	if (sem != VK_NULL_HANDLE) {
		timeline_info.signalSemaphoreValueCount = 1;
		timeline_info.pSignalSemaphoreValues = &signal_value;
		submit_info.pNext = &timeline_info;
		submit_info.signalSemaphoreCount = 1;
		submit_info.pSignalSemaphores = &sem;
		if (wait_value != 0) {
			wait_sems[wait_count] = sem;
			wait_values[wait_count] = wait_value;
			wait_count++;
		}
		if (hub_sem != VK_NULL_HANDLE && hub_value != 0) {
			wait_sems[wait_count] = hub_sem;
			wait_values[wait_count] = hub_value;
			wait_count++;
		}
		if (wait_count != 0) {
			timeline_info.waitSemaphoreValueCount = wait_count;
			timeline_info.pWaitSemaphoreValues = wait_values;
			submit_info.waitSemaphoreCount = wait_count;
			submit_info.pWaitSemaphores = wait_sems;
			submit_info.pWaitDstStageMask = wait_stages;
		}
	}

	if (vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit_info, VK_NULL_HANDLE) != VK_SUCCESS) {
		/*
		 * The submit never reached the queue, so the value it claimed will never
		 * be signalled — and a consumer waiting on a value nothing will signal
		 * hangs forever. Give it back.
		 */
		if (sem != VK_NULL_HANDLE) {
			comp_vk_deposit_abandon_signal(dep);
		}
		vk_split_unstage_planes(c);
		return;
	}

	/*
	 * #1274 — TIMING-ONLY mode's missing forward edge, made explicit.
	 *
	 * With no timeline (keyed-mutex deposits), nothing orders the bridge's
	 * plane copy — recorded at submit_atlas time on the D3D11 context —
	 * behind THIS flatten still executing on the Vulkan queue. The frame's
	 * pre-existing CPU wait covers the ATLAS (its submit precedes that
	 * wait) but not the planes: this submit happens after it. First eyeball
	 * of the timing-only planes showed exactly the race — the transported
	 * bubble alternated complete/blank as the copy won or lost, a fast
	 * periodic blink. So in fence-less mode the flatten takes its own
	 * bounded CPU wait here; frames with no 2D never reach this line, and
	 * fence mode is untouched. Revisited with #837 like every wait.
	 */
	if (sem == VK_NULL_HANDLE && vk->vkQueueWaitIdle != NULL) {
		vk->vkQueueWaitIdle(vk->main_queue->queue);
	}
	// The entry is reusable once the timeline passes this value.
	c->plane_cmd_value[ring] = signal_value;

	if (bd_view != VK_NULL_HANDLE) {
		struct xrt_rect box = {0};
		uint64_t hash = 0;
		vk_local2d_digest(c, proj_idx, /*over=*/false, region_w, region_h, &box, &hash);
		comp_hub_d3d11_stage_backdrop(c->split, pl.shared_handle, pl.generation, pl.width, pl.height, hash,
		                              box.offset.w, box.offset.h, (uint32_t)box.extent.w,
		                              (uint32_t)box.extent.h, bd_w, bd_h);
	} else {
		comp_hub_d3d11_stage_backdrop(c->split, NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	}

	/*
	 * Stage the mask plane BEFORE the composite decision, and independently of
	 * it (#918 review F1/D6). The transport must not depend on whether anything
	 * consumes it this frame: gating it on the composite is what makes a Tier-3
	 * mask unable to bootstrap - no deposit, no recipe, no transport, no mask
	 * next frame either, for ever.
	 */
	bool mask_is_plane = false;
	if (mask_ok) {
		comp_hub_d3d11_stage_mask_plane(c->split, vk_mask_plane_seq(&plmask, amask), plmask.width,
		                                plmask.height);
		/*
		 * ADR-027/#801 - in a ZONES frame an explicit wish is PUBLISH-only and
		 * never a blend gate, so the composite there still gates on the binary
		 * zone raster and the plane feeds only the wish publish below. A legacy
		 * (non-zones) authored mask IS the composite's gate.
		 */
		mask_is_plane = !c->zones_frame;
	} else {
		comp_hub_d3d11_stage_mask_plane(c->split, 0, 0, 0);
	}

	if (!l2d_ok) {
		comp_hub_d3d11_stage_no_composite(c->split);
		return;
	}

	/*
	 * The mask, rastered on the OUT device from this frame's CPU rects, and the
	 * composite recipe. Both are once-per-app-frame: a repaint replays the
	 * raster the last app frame left (#868), which is why the weave takes
	 * `is_repaint` explicitly rather than inferring it from a reuse flag — the
	 * raster is not merely a draw, it also feeds the zone wish publish below.
	 */
	/*
	 * A legacy authored mask is the composite's own gate and needs no raster -
	 * its pixels are on the plane. Every other kind is rebuilt out-side.
	 */
	uint32_t mask_kind = COMP_HUB_D3D11_MASK_NONE;
	if (!mask_is_plane) {
		mask_kind = vk_split_raster_frame_mask(c, proj_idx, region_w, region_h);
		if (mask_kind == COMP_HUB_D3D11_MASK_NONE) {
			comp_hub_d3d11_stage_no_composite(c->split);
			return;
		}
	}

	const struct u_canvas_rect ec = vk_effective_canvas(c);
	const int32_t cx = ec.valid ? ec.x : 0;
	const int32_t cy = ec.valid ? ec.y : 0;
	const uint32_t cw = ec.valid ? ec.w : region_w;
	const uint32_t ch = ec.valid ? ec.h : region_h;

	// The same per-mode blend the app-device composite picks, so a session that
	// retires mid-run does not change what it draws — only where it draws it.
	uint32_t composite_mode;
	if (c->zones_frame) {
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_ZONES;
	} else if (mask_is_plane) {
		// An explicit authored mask keeps the hard M-lerp (designer cutout/portal).
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_LERP;
	} else {
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_ALPHA_OVER;
	}
	const bool opaque_present = vk_composite_flattens(c); // #833 / #2708

	struct xrt_rect l2d_box = {0};
	uint64_t l2d_hash = 0;
	vk_local2d_digest(c, proj_idx, /*over=*/true, region_w, region_h, &l2d_box, &l2d_hash);

	comp_hub_d3d11_stage_local2d(c->split, pl2d.shared_handle, pl2d.generation, pl2d.width, pl2d.height, l2d_hash,
	                             l2d_box.offset.w, l2d_box.offset.h, (uint32_t)l2d_box.extent.w,
	                             (uint32_t)l2d_box.extent.h, region_w, region_h, cx, cy, cw, ch, composite_mode,
	                             opaque_present, mask_is_plane);

	/*
	 * ADR-027 P4 — the hardware zone WISH, on the path an active split takes.
	 *
	 * Off the split vk_sync_zone_mask_to_dp does this, through the VULKAN display
	 * processor; a split session has none, so without this line the publish is
	 * silently inert and the vendor never learns the zone geometry. That is the
	 * #1175 shape the D3D12 leg hit, and this is its exit.
	 *
	 * An APP-AUTHORED wish publishes VERBATIM off its plane (VK-1b-3); the auto
	 * wish publishes the binary raster. Skipped for a feathered AUTO frame: the
	 * wish is hardware geometry and stays binary (#800/#803), and this rung
	 * rasters one mask per frame.
	 */
	if (c->zones_frame && (mask_ok || mask_kind == COMP_HUB_D3D11_MASK_ZONE_BINARY)) {
		// Publish every frame (the anchor rides it); advance the generation only
		// on a content change (vk_split_wish_content_sig).
		const uint64_t sig = vk_split_wish_content_sig(c, mask_ok ? vk_mask_plane_seq(&plmask, amask) : 0,
		                                               mask_kind, region_w, region_h);
		if (sig != c->split_wish_content_sig || debug_get_bool_option_vk_zone_wish_seq_perframe()) {
			c->split_wish_content_sig = sig;
			c->zone_publish_seq++;
		}
		comp_hub_d3d11_publish_zone_wish(c->split, c->zone_publish_seq);
	} else if (!c->zones_frame) {
		// Withdrawn, not unchanged: the next wish is a new generation.
		c->split_wish_content_sig = 0;
		comp_hub_d3d11_clear_zone_wish(c->split);
	}
}
#endif /* XRT_OS_WINDOWS */

// #439 Phase 3 — masked 2D-over-3D composite, POST-weave. The DP has woven the
// 3D into `dst`; this overlays the frame's 2D content where the zone mask says
// "2D". Runs only when the frame carries OVER Local2D layers (the `twod`
// source); under-layers (before the projection) are the DP backdrop and are
// handled pre-weave by vk_flatten_backdrop_2d. A frame whose only Local2D
// layers are under-layers has no over pixels and is skipped. Returns true if it
// composited (dst left in dst_outgoing) or false if it skipped (dst untouched,
// still in dst_incoming).
static bool
vk_composite_local_2d(struct comp_vk_native_compositor *c,
                      VkCommandBuffer cmd,
                      VkImage dst_image,
                      VkImageView dst_view,
                      uint32_t dst_w,
                      uint32_t dst_h,
                      VkImageLayout dst_incoming,
                      VkImageLayout dst_outgoing,
                      bool reuse_twod)
{
	struct vk_bundle *vk = &c->vk;

	// XR_DXR_display_zones: a zones frame ALWAYS runs the composite (the
	// feathered wish edge lerps the weave toward the 2D flatten even with
	// zero Local2D layers); the implicit-mask + sticky-mask rules are inert.
	const bool zones_frame = c->zones_frame;

	if (!c->local2d_initialized || (!c->local_2d_last_frame && !zones_frame) || dst_image == VK_NULL_HANDLE ||
	    dst_view == VK_NULL_HANDLE) {
		return false;
	}

	uint32_t region_w, region_h;
	vk_window_region(c, dst_w, dst_h, &region_w, &region_h);
	if (region_w == 0 || region_h == 0) {
		return false;
	}

	const VkFormat scratch_fmt = VK_FORMAT_B8G8R8A8_UNORM; // matches target (raw weave copy)
	const VkFormat mask_fmt = VK_FORMAT_R8_UNORM;

	// #491 part 3 — split Local2D layers by list order vs the projection. A
	// layer BEFORE the projection is a 2D-under backdrop (handled pre-weave by
	// vk_flatten_backdrop_2d → the DP); AFTER (or with no projection) it is a
	// 2D-over overlay handled here. is_over(i) == !(proj_idx >= 0 && i < proj_idx).
	int32_t proj_idx = -1;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			proj_idx = (int32_t)i;
			break;
		}
	}

	// Collect this frame's OVER Local2D layer rects (for the implicit mask) once
	// — under-layers are the backdrop, not part of the overlay mask. In zones
	// frames there is no under/over split (2D-under reserved in v1): every
	// Local2D layer flattens as 2D-over.
	struct xrt_rect rects[XRT_MAX_LAYERS];
	uint32_t rect_count = 0;
	for (uint32_t i = 0; i < c->layer_accum.layer_count && rect_count < XRT_MAX_LAYERS; i++) {
		if (c->layer_accum.layers[i].data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		if (!zones_frame && proj_idx >= 0 && (int32_t)i < proj_idx) {
			continue; // under-layer (backdrop) — skip
		}
		rects[rect_count++] = c->layer_accum.layers[i].data.local_2d.rect;
	}
	if (rect_count == 0 && !zones_frame) {
		return false; // only under-layers (or stale flag) — nothing to overlay
	}

	// A zones frame with no Local2D layers whose zones cover the WHOLE region has
	// mask == 1 everywhere, so the composite reduces to `weave` — the identity.
	// Running it anyway costs a full-region flatten + lerp per frame (measured
	// ~1.45 ms on an 811x1421 region, Arc iGPU) to produce a bit-identical target.
	if (rect_count == 0 && zones_frame) {
		bool covers_region = false;
		for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				continue;
			}
			const struct xrt_rect r = c->layer_accum.layers[i].data.zone_3d.rect;
			if (c->layer_accum.layers[i].data.zone_3d.feather_px > 0.0f) {
				covers_region = false; // a feathered edge is not the identity
				break;
			}
			if (r.offset.w <= 0 && r.offset.h <= 0 && r.extent.w >= (int32_t)region_w &&
			    r.extent.h >= (int32_t)region_h) {
				covers_region = true;
			}
		}
		if (covers_region) {
			return false;
		}
	}

	// XR_DXR_display_zones: the auto wish rasterizes from the ZONE rects.
	struct xrt_rect zone_rects[XRT_MAX_LAYERS];
	float zone_feathers[XRT_MAX_LAYERS]; // per-zone opt-in feather (runtime#800)
	bool any_feather = false;
	uint32_t zone_rect_count = 0;
	if (zones_frame) {
		for (uint32_t i = 0; i < c->layer_accum.layer_count && zone_rect_count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				continue;
			}
			zone_feathers[zone_rect_count] = c->layer_accum.layers[i].data.zone_3d.feather_px;
			if (zone_feathers[zone_rect_count] > 0.0f) {
				any_feather = true;
			}
			zone_rects[zone_rect_count++] = c->layer_accum.layers[i].data.zone_3d.rect;
		}
	}

	// Resolve the `twod` source: flatten the Local2D layers into local2d_scratch.
	// #1795 / ADR-044 §7: the flatten writes through the scratch's `_SRGB`
	// view, so the layers blend in linear light and are encoded once on write;
	// local2d_scratch_view (UNORM) still holds ENCODED bytes for the lerp
	// against the raw weave snapshot. The legacy hatch keeps the UNORM scratch.
	if (!vk_ensure_flatten_rt(c, &c->local2d_scratch, &c->local2d_scratch_mem, &c->local2d_scratch_view,
	                          &c->local2d_scratch_srgb_view, &c->local2d_scratch_fb, &c->local2d_scratch_w,
	                          &c->local2d_scratch_h, region_w, region_h,
	                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
	                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                          "local2d scratch")) {
		return false;
	}
	// Weave snapshot scratch (the lerp reads a copy; dst is RT≠SRV).
	// With the snapshot draw it is also a COLOR_ATTACHMENT with a framebuffer
	// over snapshot_rp; TRANSFER_DST stays so a non-sampled target can still
	// copy into it.
	if (!vk_ensure_rt(c, &c->weave_scratch, &c->weave_scratch_mem, &c->weave_scratch_view,
	                  c->local2d_snapshot_ready ? &c->weave_scratch_fb : NULL, &c->weave_scratch_w,
	                  &c->weave_scratch_h, region_w, region_h, scratch_fmt,
	                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
	                      (c->local2d_snapshot_ready ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
	                  c->local2d_snapshot_ready ? c->local2d.snapshot_rp : VK_NULL_HANDLE, "local2d weave")) {
		return false;
	}

	vk_local2d_begin_frame_once(c);

	/*
	 * --- twod: clear local2d_scratch transparent, flatten layers, → SHADER_READ.
	 *
	 * #875 DEPOSIT half. This is the ONLY part of the composite that reads
	 * app-owned memory — vk_flatten_one_local2d_layer samples the app's Local2D
	 * swapchain images. It therefore runs on the app frame ONLY. A repaint
	 * (reuse_twod) skips it and lerps from whatever the last app frame left in
	 * local2d_scratch, which is compositor-owned and still valid.
	 *
	 * Re-running it on a repaint would sample images the app has since
	 * reacquired and redrawn — that is precisely the 2D-bubble flicker found on
	 * D3D11 and D3D12. Skipping the barriers too is not an optimisation but a
	 * correctness requirement: the scratch is already in SHADER_READ from the
	 * app frame, so re-issuing a COLOR_ATTACHMENT→SHADER_READ transition would
	 * declare a wrong oldLayout.
	 */
	if (!reuse_twod) {
		vk_cmd_image_barrier_locked(vk, cmd, c->local2d_scratch, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            k_color_sub);
		VkClearColorValue transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
		vk->vkCmdClearColorImage(cmd, c->local2d_scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                         &transparent, 1, &k_color_sub);
		vk_cmd_image_barrier_locked(vk, cmd, c->local2d_scratch, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);

		for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
			struct comp_layer *layer = &c->layer_accum.layers[i];
			if (layer->data.type != XRT_LAYER_LOCAL_2D) {
				continue;
			}
			// #491 part 3 — under-layers are the DP backdrop (handled pre-weave);
			// the overlay flattens only over-layers. Zones frames have no
			// under/over split (2D-under reserved in v1).
			if (!zones_frame && proj_idx >= 0 && (int32_t)i < proj_idx) {
				continue;
			}
			vk_flatten_one_local2d_layer(c, cmd, c->local2d_scratch_fb,
			                             c->local2d_scratch_srgb_view != VK_NULL_HANDLE, layer, region_w,
			                             region_h);
		}
		vk_cmd_image_barrier_locked(vk, cmd, c->local2d_scratch, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
	}

	// --- mask. Zones frame (XR_DXR_display_zones): the WISH — the explicit
	// frame wish (staged in-cmd; referenced-at-frame-end = consume current
	// authored state, no submit required) or the auto ring-feathered raster
	// from the zone rects (reusing the implicit-mask image — the implicit
	// rule is inert in zones frames). Legacy: explicit submitted mask wins;
	// else rasterize the implicit one.
	VkImageView mask_view = VK_NULL_HANDLE;
	struct comp_vk_native_zone_mask *emask = c->active_zone_mask;

	/*
	 * #868: a repaint REUSES the mask the last app frame resolved; it must not
	 * re-resolve it and must not touch the publish state.
	 *
	 * Two separate reasons, both learned on D3D12:
	 *  - The block below does not only rasterise a mask, it PUBLISHES one
	 *    (c->zone_wish_view / zone_wish_w/h / zone_publish_seq++). Those are
	 *    once-per-app-frame values that layer_commit resets at the top and
	 *    vk_sync_zone_mask_to_dp consumes at the bottom. Driving them at panel
	 *    rate from the repaint thread desynchronises that sideband publish.
	 *  - Re-resolving is also just wrong: the repaint replays RENDERING, not
	 *    STATE TRANSITIONS. See [[repaint-never-touches-app-owned-state]].
	 *
	 * D3D11 does this with c->repaint.mask_srv and D3D12 with reuse_mask; VK
	 * was the one backend still re-resolving on every replay, which is why its
	 * 2D band flickered once it finally had content to show.
	 */
	if (reuse_twod) {
		mask_view = (VkImageView)(uintptr_t)c->repaint.mask_view;
		if (mask_view == VK_NULL_HANDLE) {
			return false; // no app frame has resolved one yet — nothing to replay
		}
	} else {

		// XR_DXR_display_zones: the COMPOSITE mask is always the BINARY zone
		// raster — per ADR-027 the wish is HARDWARE-only and composition follows
		// zone geometry + alpha, so an explicit frame wish never gates blending
		// (it publishes below, verbatim). Binary, not ring-feathered: feathering
		// is a cosmetic opt-in (runtime#800) and never belonged in either the
		// composite default or the published wish. The zones composite draw runs
		// MODE_ZONES (twod + (1-a)·(M·weave)), so M only gates the weave and
		// Local2D overlays composite on top by their own alpha — a full-window
		// zone no longer multiplies its toast away, and the window-edge feather
		// ring artifact is gone.
		if (zones_frame) {
			if (zone_rect_count == 0) {
				return false; // defensive — a zones frame always has zones
			}
			if (!vk_ensure_rt(c, &c->implicit_mask_tex, &c->implicit_mask_mem, &c->implicit_mask_view,
			                  &c->implicit_mask_fb, &c->implicit_mask_w, &c->implicit_mask_h, region_w,
			                  region_h, mask_fmt,
			                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			                  c->local2d.mask_rp, "zone mask")) {
				return false;
			}
			vk_cmd_image_barrier_locked(vk, cmd, c->implicit_mask_tex, 0,
			                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
			                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
			vk_local2d_composite_raster_mask(&c->local2d, vk, cmd, c->implicit_mask_fb, region_w, region_h,
			                                 0.0f, zone_rects, zone_rect_count, 1.0f);
			vk_cmd_image_barrier_locked(vk, cmd, c->implicit_mask_tex, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			                            VK_ACCESS_SHADER_READ_BIT,
			                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
			mask_view = c->implicit_mask_view;

			// Per-zone opt-in feather (XrDisplayZoneFeatherDXR, runtime#800):
			// the COMPOSITE samples a separately-rastered mask with each zone's
			// requested inward ramp; the binary raster above still publishes as
			// the hardware wish (cosmetics never enter the wish).
			if (any_feather) {
				if (vk_ensure_rt(c, &c->feather_mask_tex, &c->feather_mask_mem, &c->feather_mask_view,
				                 &c->feather_mask_fb, &c->feather_mask_w, &c->feather_mask_h, region_w,
				                 region_h, mask_fmt,
				                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				                 c->local2d.mask_rp, "zone feather mask")) {
					vk_cmd_image_barrier_locked(
					    vk, cmd, c->feather_mask_tex, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
					    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
					    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
					    k_color_sub);
					vk_local2d_composite_raster_mask_zones(&c->local2d, vk, cmd, c->feather_mask_fb,
					                                       region_w, region_h, zone_rects, zone_feathers,
					                                       zone_rect_count);
					vk_cmd_image_barrier_locked(
					    vk, cmd, c->feather_mask_tex, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
					    VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
					    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
					    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
					    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
					mask_view = c->feather_mask_view;
				} // ensure failure: fall back to the binary mask — hard edges, never a lost frame
			}
		}
		c->repaint.mask_view = (uint64_t)(uintptr_t)mask_view;
	}

	if (zones_frame && c->frame_wish != NULL && c->frame_wish->staged != VK_NULL_HANDLE &&
	    c->frame_wish->tex != VK_NULL_HANDLE) {
		struct comp_vk_native_zone_mask *fw = c->frame_wish;
		// Stage tex → staged inside this frame's cmd (the submit body,
		// inlined): in-progress authoring can't tear into the frame.
		vk_cmd_image_barrier_locked(vk, cmd, fw->tex, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_ACCESS_TRANSFER_READ_BIT,
		                            fw->tex_layout != VK_IMAGE_LAYOUT_UNDEFINED
		                                ? fw->tex_layout
		                                : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                            VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
		vk_cmd_image_barrier_locked(vk, cmd, fw->staged, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            k_color_sub);
		VkImageCopy wish_copy = {
		    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .extent = {fw->w, fw->h, 1},
		};
		vk->vkCmdCopyImage(cmd, fw->tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fw->staged,
		                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &wish_copy);
		vk_cmd_image_barrier_locked(vk, cmd, fw->staged, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
		vk_cmd_image_barrier_locked(vk, cmd, fw->tex, VK_ACCESS_TRANSFER_READ_BIT,
		                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
		fw->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		// NOTE: mask_view stays the binary zone raster from above — the
		// explicit wish is PUBLISH-ONLY (ADR-027: hardware-only, never a
		// compositor blend gate).

		// P4 publish source + seq: the staged explicit wish. Bump the
		// generation on a source change (pointer flip; VK masks carry no
		// author generation, so a same-pointer re-author keeps its seq —
		// vendors treat same-seq as anchor-only updates).
		c->zone_wish_view = fw->staged_view;
		c->zone_wish_w = fw->w;
		c->zone_wish_h = fw->h;
		if (c->zone_frame_wish_last != fw) {
			c->zone_frame_wish_last = fw;
			c->zone_publish_seq++;
		}
	} else if (zones_frame) {
		// Composite mask already rastered (binary) above; this branch is now
		// PUBLISH-ONLY — the auto wish publishes that same binary raster.
		// Feathering removed from the published wish (runtime#800: the wish
		// is the app's to author and defaults binary; feather is a cosmetic
		// composite opt-in, not a hardware signal).

		// P4 publish source + seq: the auto raster. It re-records every
		// zones frame, but identical rect set + dims = identical content —
		// bump the generation only when something actually changed (or the
		// source flipped explicit -> auto).
		bool wish_dirty = c->zone_frame_wish_last != NULL || c->zone_wish_rect_count != zone_rect_count ||
		                  c->zone_wish_w != region_w || c->zone_wish_h != region_h;
		for (uint32_t i = 0; !wish_dirty && i < zone_rect_count; i++) {
			if (memcmp(&c->zone_wish_rects[i], &zone_rects[i], sizeof(zone_rects[i])) != 0) {
				wish_dirty = true;
			}
		}
		if (wish_dirty) {
			c->zone_frame_wish_last = NULL;
			memcpy(c->zone_wish_rects, zone_rects, sizeof(zone_rects[0]) * zone_rect_count);
			c->zone_wish_rect_count = zone_rect_count;
			c->zone_publish_seq++;
		}
		c->zone_wish_view = c->implicit_mask_view;
		c->zone_wish_w = region_w;
		c->zone_wish_h = region_h;
	} else if (emask != NULL && emask->submitted && emask->staged_view != VK_NULL_HANDLE) {
		mask_view = emask->staged_view; // already SHADER_READ from submit
	} else {
		if (!vk_ensure_rt(c, &c->implicit_mask_tex, &c->implicit_mask_mem, &c->implicit_mask_view,
		                  &c->implicit_mask_fb, &c->implicit_mask_w, &c->implicit_mask_h, region_w,
		                  region_h, mask_fmt,
		                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
		                  c->local2d.mask_rp, "implicit mask")) {
			return false;
		}
		vk_cmd_image_barrier_locked(vk, cmd, c->implicit_mask_tex, 0,
		                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
		                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
		// Inverse of set_rects: M=1 (keep weave) everywhere, M=0 inside the
		// Local2D rects (show the flattened 2D there).
		vk_local2d_composite_raster_mask(&c->local2d, vk, cmd, c->implicit_mask_fb, region_w, region_h,
		                                 1.0f, rects, rect_count, 0.0f);
		vk_cmd_image_barrier_locked(vk, cmd, c->implicit_mask_tex, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_ACCESS_SHADER_READ_BIT,
		                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
		mask_view = c->implicit_mask_view;
	}

	// #862 (generalises #858) — clip the snapshot + composite to the pixels
	// where the pass is NOT the identity. The weave already lives in the
	// target (weave_scratch is a copy OF it), so per mode, with an implicit
	// mask, outside every Local2D rect:
	//   ALPHA_OVER  out = twod + (1-twod.a)·weave        → weave (identity)
	//   LERP        out = M·weave + (1-M)·twod, M==1     → weave (identity)
	//   ZONES       out = twod + (1-twod.a)·(M·weave)    → weave only where
	//               M==1, i.e. INSIDE a zone. Outside every zone M==0 and the
	//               pass genuinely clears to 0, so this holds only when the
	//               zones cover the whole region (and no feather ramp softens
	//               an edge — a ramp is not the identity either).
	// An explicitly authored mask may be anything anywhere, so it never clips.
	// Under opaque present the same holds: the collapsed form is twod-over-
	// weave with α forced to 1, and the swapchain is ALPHA_MODE_IGNORE.
	// Cover of the non-identity pixels, in region space. Empty count => the
	// whole pass is the identity (subsumes #858); NULL => no clipping.
	VkRect2D clips[8];
	uint32_t clip_count = 0;
	bool clip_active = false;
	{
		const bool explicit_mask = (emask != NULL && emask->submitted &&
		                            emask->staged_view != VK_NULL_HANDLE) ||
		                           !debug_get_bool_option_local2d_clip();

		// Bounding box of this frame's 2D rects — never the identity in any mode.
		bool have_twod = false;
		VkRect2D twod_box = {{0, 0}, {0, 0}};
		if (rect_count > 0) {
			int32_t x0 = rects[0].offset.w, y0 = rects[0].offset.h;
			int32_t x1 = x0 + rects[0].extent.w, y1 = y0 + rects[0].extent.h;
			for (uint32_t i = 1; i < rect_count; i++) {
				const struct xrt_rect r = rects[i];
				if (r.offset.w < x0) x0 = r.offset.w;
				if (r.offset.h < y0) y0 = r.offset.h;
				if (r.offset.w + r.extent.w > x1) x1 = r.offset.w + r.extent.w;
				if (r.offset.h + r.extent.h > y1) y1 = r.offset.h + r.extent.h;
			}
			if (x0 < 0) x0 = 0;
			if (y0 < 0) y0 = 0;
			if (x1 > (int32_t)region_w) x1 = (int32_t)region_w;
			if (y1 > (int32_t)region_h) y1 = (int32_t)region_h;
			if (x1 > x0 && y1 > y0) {
				twod_box.offset.x = x0;
				twod_box.offset.y = y0;
				twod_box.extent.width = (uint32_t)(x1 - x0);
				twod_box.extent.height = (uint32_t)(y1 - y0);
				have_twod = true;
			}
		}

		if (!explicit_mask && zones_frame) {
			// Largest zone INTERIOR (inset by its own feather, since the ramp is
			// not the identity either) is the identity area. Its complement in
			// the region is at most four bands — which is what makes a feathered
			// zone clippable at all: the leftover is a ring, not a box.
			VkRect2D best = {{0, 0}, {0, 0}};
			uint64_t best_area = 0;
			for (uint32_t i = 0; i < zone_rect_count; i++) {
				const int32_t f = (int32_t)zone_feathers[i];
				int32_t sx0 = zone_rects[i].offset.w + f;
				int32_t sy0 = zone_rects[i].offset.h + f;
				int32_t sx1 = zone_rects[i].offset.w + zone_rects[i].extent.w - f;
				int32_t sy1 = zone_rects[i].offset.h + zone_rects[i].extent.h - f;
				if (sx0 < 0) sx0 = 0;
				if (sy0 < 0) sy0 = 0;
				if (sx1 > (int32_t)region_w) sx1 = (int32_t)region_w;
				if (sy1 > (int32_t)region_h) sy1 = (int32_t)region_h;
				if (sx1 <= sx0 || sy1 <= sy0) {
					continue;
				}
				const uint64_t area = (uint64_t)(sx1 - sx0) * (uint64_t)(sy1 - sy0);
				if (area > best_area) {
					best_area = area;
					best.offset.x = sx0;
					best.offset.y = sy0;
					best.extent.width = (uint32_t)(sx1 - sx0);
					best.extent.height = (uint32_t)(sy1 - sy0);
				}
			}
			if (best_area > 0) {
				const int32_t bx0 = best.offset.x, by0 = best.offset.y;
				const int32_t bx1 = bx0 + (int32_t)best.extent.width;
				const int32_t by1 = by0 + (int32_t)best.extent.height;
				// Four bands around the identity interior (any may be empty).
				const VkRect2D bands[4] = {
				    {{0, 0}, {region_w, (uint32_t)by0}},                                 // top
				    {{0, by1}, {region_w, (uint32_t)((int32_t)region_h - by1)}},          // bottom
				    {{0, by0}, {(uint32_t)bx0, (uint32_t)(by1 - by0)}},                   // left
				    {{bx1, by0}, {(uint32_t)((int32_t)region_w - bx1), (uint32_t)(by1 - by0)}}, // right
				};
				for (uint32_t i = 0; i < 4; i++) {
					if (bands[i].extent.width > 0 && bands[i].extent.height > 0) {
						clips[clip_count++] = bands[i];
					}
				}
				// Only the part of the 2D box INSIDE the interior needs its own
				// rect — the rest is already covered by the bands. Intersecting
				// also keeps every rect disjoint, which vkCmdCopyImage requires
				// of its regions.
				if (have_twod) {
					int32_t ix0 = (int32_t)twod_box.offset.x > bx0 ? twod_box.offset.x : bx0;
					int32_t iy0 = (int32_t)twod_box.offset.y > by0 ? twod_box.offset.y : by0;
					int32_t tx1 = twod_box.offset.x + (int32_t)twod_box.extent.width;
					int32_t ty1 = twod_box.offset.y + (int32_t)twod_box.extent.height;
					int32_t ix1 = tx1 < bx1 ? tx1 : bx1;
					int32_t iy1 = ty1 < by1 ? ty1 : by1;
					if (ix1 > ix0 && iy1 > iy0) {
						clips[clip_count].offset.x = ix0;
						clips[clip_count].offset.y = iy0;
						clips[clip_count].extent.width = (uint32_t)(ix1 - ix0);
						clips[clip_count].extent.height = (uint32_t)(iy1 - iy0);
						clip_count++;
					}
				}
				clip_active = true;
			}
		} else if (!explicit_mask && !zones_frame) {
			// ALPHA_OVER / implicit LERP: identity everywhere outside the 2D rects.
			if (have_twod) {
				clips[clip_count++] = twod_box;
			}
			clip_active = true;
		}

		// Only clip when it actually saves fill — a tiny identity interior would
		// cost four bands that redundantly cover the whole region.
		if (clip_active) {
			uint64_t covered = 0;
			for (uint32_t i = 0; i < clip_count; i++) {
				covered += (uint64_t)clips[i].extent.width * clips[i].extent.height;
			}
			const uint64_t full = (uint64_t)region_w * region_h;
			if (covered * 10u > full * 8u) { // >80% of the region: not worth it
				clip_active = false;
				clip_count = 0;
			}
		}

		// One-shot (NOT per-frame): what the cover resolved to and the geometry
		// that produced it — the first thing to check when the composite stage
		// costs more than the 2D content suggests it should.
		static bool clip_logged = false;
		if (!clip_logged) {
			clip_logged = true;
			if (clip_active) {
				uint64_t covered = 0;
				for (uint32_t i = 0; i < clip_count; i++) {
					covered += (uint64_t)clips[i].extent.width * clips[i].extent.height;
				}
				U_LOG_W("VK Local2D clip (#862): %u rect(s), %u%% of the %ux%u region",
				        clip_count,
				        (unsigned)(covered * 100u / ((uint64_t)region_w * region_h)), region_w,
				        region_h);
				for (uint32_t i = 0; i < clip_count; i++) {
					U_LOG_W("  clip[%u]: %d,%d %ux%u", i, clips[i].offset.x, clips[i].offset.y,
					        clips[i].extent.width, clips[i].extent.height);
				}
			} else {
				U_LOG_W("VK Local2D clip (#862): none, full %ux%u — reason: %s", region_w,
				        region_h,
				        explicit_mask ? "explicit authored mask" : "no worthwhile identity area");
			}
			for (uint32_t i = 0; i < rect_count; i++) {
				U_LOG_W("  Local2D rect[%u]: %d,%d %dx%d", i, rects[i].offset.w,
				        rects[i].offset.h, rects[i].extent.w, rects[i].extent.h);
			}
			for (uint32_t i = 0; i < zone_rect_count; i++) {
				U_LOG_W("  zone rect[%u]: %d,%d %dx%d feather=%.1f", i, zone_rects[i].offset.w,
				        zone_rects[i].offset.h, zone_rects[i].extent.w, zone_rects[i].extent.h,
				        (double)zone_feathers[i]);
			}
		}
		if (clip_active && clip_count == 0) {
			return false; // every pixel is the identity — skip the pass (#858)
		}
	}

	/*
	 * --- weave snapshot: the region (or just the #862 clip rects) of the
	 * woven target → weave_scratch, then dst → COLOR_ATTACHMENT for the
	 * composite render pass.
	 *
	 * Default: a 1:1 point-sampled REPLACE draw (DXR_VK_ZONES_COPY_TO_DRAW).
	 * On Adreno a per-frame vkCmdCopyImage allocates and zeroes driver memory
	 * inside the call; on the repaint thread this copy was ~30% of the
	 * thread's CPU for the avatar demo, and the app's frame hand-off waits
	 * on that thread. Same pixels: the draw writes exactly the rects the copy
	 * wrote, at the same offsets, blending off. One difference, in the draw's
	 * favour — it samples the target as ITS format and writes the scratch as
	 * ITS format, so an R8G8B8A8 target (Android) reaches the B8G8R8A8 scratch
	 * with its channels intact, where the raw copy swapped R and B in the
	 * weave term (visible only through translucent 2D over the weave; the
	 * zones band, where M = 0, never reads it).
	 *
	 * The copy remains for =0, for a target whose images are not SAMPLED, and
	 * when the snapshot draw could not be built.
	 */
	const bool snapshot_draw = c->local2d_snapshot_ready && c->weave_scratch_fb != VK_NULL_HANDLE &&
	                           comp_vk_native_target_images_sampled(c->target);
	{
		static bool snapshot_logged = false;
		if (!snapshot_logged) {
			snapshot_logged = true;
			U_LOG_W("VK Local2D: weave snapshot = %s",
			        snapshot_draw ? "point-sampled draw (no vkCmdCopyImage)"
			                      : "vkCmdCopyImage (DXR_VK_ZONES_COPY_TO_DRAW=0, target not SAMPLED, or "
			                        "draw unavailable)");
		}
	}
	if (snapshot_draw) {
		vk_cmd_image_barrier_locked(
		    vk, cmd, dst_image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, dst_incoming,
		    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
		vk_cmd_image_barrier_locked(vk, cmd, c->weave_scratch, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
		vk_local2d_composite_snapshot_draw(&c->local2d, vk, cmd, c->weave_scratch_fb, region_w, region_h,
		                                   dst_view, dst_w, dst_h, clip_active ? clips : NULL, clip_count);
		vk_cmd_image_barrier_locked(
		    vk, cmd, c->weave_scratch, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
		vk_cmd_image_barrier_locked(
		    vk, cmd, dst_image, VK_ACCESS_SHADER_READ_BIT,
		    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
	} else {
		// --- weave snapshot: dst → TRANSFER_SRC, copy region → weave_scratch, dst
		// → COLOR_ATTACHMENT for the composite render pass.
		vk_cmd_image_barrier_locked(
		    vk, cmd, dst_image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, dst_incoming,
		    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		    VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
		vk_cmd_image_barrier_locked(vk, cmd, c->weave_scratch, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            k_color_sub);
		// #862: snapshot only the clipped sub-rect — the shader samples the scratch
		// 1:1 in region space and only reads inside the scissor, so the rest of the
		// scratch is never touched. Same offsets on both sides keeps that 1:1.
		// #862: snapshot only the rects the composite will actually read. The
		// shader samples the scratch 1:1 in region space and only inside its
		// scissor, so untouched scratch is never read. The clip rects are disjoint
		// by construction, which vkCmdCopyImage requires of its regions.
		VkImageCopy copies[8];
		uint32_t copy_count = 0;
		if (clip_active) {
			for (uint32_t i = 0; i < clip_count; i++) {
				copies[copy_count].srcSubresource =
				    (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
				copies[copy_count].srcOffset = (VkOffset3D){clips[i].offset.x, clips[i].offset.y, 0};
				copies[copy_count].dstSubresource =
				    (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
				copies[copy_count].dstOffset = (VkOffset3D){clips[i].offset.x, clips[i].offset.y, 0};
				copies[copy_count].extent =
				    (VkExtent3D){clips[i].extent.width, clips[i].extent.height, 1};
				copy_count++;
			}
		} else {
			copies[copy_count].srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			copies[copy_count].srcOffset = (VkOffset3D){0, 0, 0};
			copies[copy_count].dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			copies[copy_count].dstOffset = (VkOffset3D){0, 0, 0};
			copies[copy_count].extent = (VkExtent3D){region_w, region_h, 1};
			copy_count++;
		}
		vk->vkCmdCopyImage(cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->weave_scratch,
		                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copy_count, copies);
		vk_cmd_image_barrier_locked(vk, cmd, c->weave_scratch, VK_ACCESS_TRANSFER_WRITE_BIT,
		                            VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
		vk_cmd_image_barrier_locked(vk, cmd, dst_image, VK_ACCESS_TRANSFER_READ_BIT,
		                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
	}

	// --- composite target framebuffer (over the rotating dst view).
	if (c->composite_target_fb_view != dst_view || c->composite_fb_w != dst_w ||
	    c->composite_fb_h != dst_h) {
		if (c->composite_target_fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, c->composite_target_fb, NULL);
			c->composite_target_fb = VK_NULL_HANDLE;
		}
		VkFramebufferCreateInfo fb_ci = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = c->local2d.composite_rp,
		    .attachmentCount = 1,
		    .pAttachments = &dst_view,
		    .width = dst_w,
		    .height = dst_h,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &c->composite_target_fb) != VK_SUCCESS) {
			return false;
		}
		c->composite_target_fb_view = dst_view;
		c->composite_fb_w = dst_w;
		c->composite_fb_h = dst_h;
	}

	// Effective canvas (window rect while active) — carried into the CB; the
	// mask-lerp path ignores it, kept coherent anyway.
	struct u_canvas_rect ec = vk_effective_canvas(c);
	int32_t cx = ec.valid ? ec.x : 0;
	int32_t cy = ec.valid ? ec.y : 0;
	uint32_t cw = ec.valid ? ec.w : region_w;
	uint32_t ch = ec.valid ? ec.h : region_h;

	// #491: the implicit (auto) mask composites the 2D over the weave by its own
	// premultiplied alpha — translucent 2D reveals the 3D scene, not the desktop.
	// An explicit authored mask keeps the hard M-lerp (designer cutout/portal).
	// XR_DXR_display_zones: MODE_ZONES (twod + (1−a)·(M·weave)) — the binary
	// zone raster gates only the WEAVE; Local2D content composites on top by
	// its own alpha (ADR-027: the wish is hardware-only; composition follows
	// zone geometry + alpha). Formerly the hard M-lerp, which multiplied
	// overlays away inside zones and dimmed the feathered edge.
	const bool have_explicit = (emask != NULL && emask->submitted && emask->staged_view != VK_NULL_HANDLE);
	uint32_t composite_mode;
	if (zones_frame) {
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_ZONES;
	} else if (have_explicit) {
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_LERP;
	} else {
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_ALPHA_OVER;
	}
#if defined(XRT_OS_MACOS)
	// #568 macOS flat-2D-over-desktop: on the alpha-native transparent path the
	// desktop shows through wherever the final alpha is 0 (the non-opaque
	// CAMetalLayer composites our premultiplied pixels) — there is NO captured
	// desktop woven under the 2D (that is the Windows WGC 2D-under path). The
	// #491 alpha_over composite (frag = twod + (1-twod.a)·weave) reveals the
	// WEAVE under a transparent flat-2D pixel, so a Local2D zone placed over an
	// unrendered/transparent-intended projection band instead exposes whatever
	// the weave holds there (e.g. an app's uninitialized tile) as an opaque
	// fill — never the desktop. Fall back to the hard M-lerp
	// (frag = M·weave + (1-M)·twod): the implicit mask is M=1 outside the
	// Local2D rects (keep the weave) and M=0 inside them, so a flat-2D region
	// composites 2D-over-transparent — transparent 2D → alpha 0 → desktop,
	// mirroring how the projection layer's own transparency already reaches the
	// CAMetalLayer. Gated to the alpha-native + transparent-background case so
	// opaque presents and chroma-key DPs are untouched; explicit/zones masks
	// already use the hard lerp. Windows keeps alpha_over (its 2D-under path
	// supplies the captured desktop), so no cross-platform regression.
	if (composite_mode == VK_LOCAL2D_COMPOSITE_MODE_ALPHA_OVER && c->transparent_background &&
	    c->display_processor != NULL && xrt_display_processor_is_alpha_native(c->display_processor)) {
		composite_mode = VK_LOCAL2D_COMPOSITE_MODE_LERP;
	}
#endif
	// #833/#116 — opaque present on a transparent session: DWM completes no
	// blends, so the composite flattens against the weave (which the DP's
	// flattened gate already completed against the captured desktop) and
	// emits α=1. Opaque sessions keep today's behavior even with the env set.
	// #2708: so does a transparent request that fell back to an OPAQUE
	// swapchain (vk_composite_flattens).
	const bool opaque_present = vk_composite_flattens(c); // #833 / #2708
	vk_local2d_composite_draw(&c->local2d, vk, cmd, c->composite_target_fb, dst_w, dst_h,
	                          c->local2d_scratch_view, mask_view, c->weave_scratch_view, region_w,
	                          region_h, cx, cy, cw, ch, composite_mode, opaque_present,
	                          clip_active ? clips : NULL, clip_count);

	// One-shot lifecycle log (NOT per-frame): proves the masked composite ran +
	// which mask source resolved. WARN so it survives the hot-path INFO filter.
	{
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("VK Local2D composite: %ux%u region, %u layer(s), %s mask (mode=%u)",
			        region_w, region_h, rect_count, have_explicit ? "explicit" : "implicit",
			        composite_mode);
		}
	}

	// dst → outgoing for the downstream stage (HUD / present / readback).
	vk_cmd_image_barrier_locked(vk, cmd, dst_image, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0,
	                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, dst_outgoing,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, k_color_sub);

	// Composite-tap diagnostics (#833 debugging): stash this frame's images
	// for the end-of-commit trigger dump.
	c->tap_target_image = dst_image;
	c->tap_target_layout = dst_outgoing;
	c->tap_target_w = dst_w;
	c->tap_target_h = dst_h;
	c->tap_region_w = region_w;
	c->tap_region_h = region_h;
	return true;
}

// Release all #439 Phase 3 composite + zone state (called from destroy).
static void
vk_release_local2d_state(struct comp_vk_native_compositor *c)
{
	struct vk_bundle *vk = &c->vk;
	if (c->composite_target_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, c->composite_target_fb, NULL);
		c->composite_target_fb = VK_NULL_HANDLE;
		c->composite_target_fb_view = VK_NULL_HANDLE;
	}
	vk_destroy_flatten_rt(c, &c->local2d_scratch, &c->local2d_scratch_mem, &c->local2d_scratch_view,
	                      &c->local2d_scratch_srgb_view, &c->local2d_scratch_fb);
	vk_destroy_flatten_rt(c, &c->backdrop_scratch, &c->backdrop_scratch_mem, &c->backdrop_scratch_view,
	                      &c->backdrop_scratch_srgb_view, &c->backdrop_scratch_fb);
	vk_destroy_rt(c, &c->weave_scratch, &c->weave_scratch_mem, &c->weave_scratch_view, &c->weave_scratch_fb);
	vk_destroy_rt(c, &c->implicit_mask_tex, &c->implicit_mask_mem, &c->implicit_mask_view,
	              &c->implicit_mask_fb);
	vk_destroy_rt(c, &c->feather_mask_tex, &c->feather_mask_mem, &c->feather_mask_view,
	              &c->feather_mask_fb);
	if (c->local2d_initialized) {
		vk_local2d_composite_fini(&c->local2d, vk);
		c->local2d_initialized = false;
	}
}

// #224 / ADR-027 hardware-DP zone leg (P4) — one-time DP zone-capability
// probe, cached on the compositor. Returns true when the DP consumes
// published zone masks; caps are then in c->zone_dp_caps.
static bool
vk_zone_dp_supported(struct comp_vk_native_compositor *c)
{
	if (c->display_processor == NULL) {
		return false;
	}
	if (c->zone_dp_state == 0) { // 0 = unqueried, 1 = supported, 2 = legacy
		struct xrt_dp_local_zone_caps caps = {0};
		caps.struct_size = sizeof(caps);
		bool ok = xrt_display_processor_get_local_zone_caps(c->display_processor, &caps);
		c->zone_dp_state = (ok && caps.supported != 0) ? 1 : 2;
		if (c->zone_dp_state == 1) {
			c->zone_dp_caps = caps;
			U_LOG_W("VK zone DP: local zones supported, grid %ux%u max_mask %ux%u max_hz %u "
			        "wish_fractional=%u granularity=%u",
			        caps.zone_grid_width, caps.zone_grid_height, caps.max_mask_width,
			        caps.max_mask_height, caps.max_update_hz, caps.wish_fractional,
			        caps.switch_granularity);
		}
	}
	return c->zone_dp_state == 1;
}

/*!
 * What the ADR-027 tier-1 gate actually needs to know: does the display processor
 * that WEAVES this session consume zone masks?
 *
 * @ref vk_zone_dp_supported can only answer for the Vulkan DP, and under the #918
 * split there is none -- the weaver is the scanout adapter's D3D11 one and
 * `c->display_processor` stays NULL by construction (its create is guarded on
 * `c->split == NULL`). It therefore answers "legacy DP" for a weaver that does
 * advertise zone slots, the tier-1 fallback fires on the first zones frame, and the
 * hardware-3D request it makes silently overrides the app's 2D rendering mode for
 * the rest of the session. The mask leg itself was never affected -- it publishes
 * through the arm (@ref comp_hub_d3d11_publish_zone_wish), which is why this only
 * ever showed up as "2D does not stick", never as a lost mask.
 *
 * `comp_hub_d3d11_zone_dp_supported` exists for exactly this question; its doc says
 * outright that the compositor cannot answer it for a split session.
 */
static bool
vk_zone_dp_supported_weaving_arm(struct comp_vk_native_compositor *c)
{
	bool weaver_on_arm = false;
	bool arm_consumes = false;
#ifdef XRT_OS_WINDOWS
	weaver_on_arm = (c->split != NULL);
	if (weaver_on_arm) {
		arm_consumes = comp_hub_d3d11_zone_dp_supported(c->split);
	}
#endif
	// The dispatch is shared with the d3d12 tier and unit-tested without a GPU:
	// tests/tests_comp_zone_tier1.cpp.
	return comp_zone_tier1_dp_consumes_zones(weaver_on_arm, arm_consumes,
	                                         weaver_on_arm ? false : vk_zone_dp_supported(c));
}

// Keep the DP's view of this client's zone mask in sync with the
// compositor's — the VK clone of d3d11_sync_zone_mask_to_dp. Called once per
// layer_commit AFTER the frame's queue submit + wait-idle, so whatever view
// we hand over is GPU-complete and in SHADER_READ_ONLY_OPTIMAL (the publish
// contract). Zones frame: the WISH this frame's composite resolved
// (explicit staged view or the auto raster); legacy frame: the sticky
// submitted mask (new on VK in P4 — parity with d3d11). No resolvable
// source (mask destroyed, shared-image zones frame with no composite,
// teardown) drives the clear-on-deactivate edge, once.
static void
vk_sync_zone_mask_to_dp(struct comp_vk_native_compositor *c)
{
	if (!vk_zone_dp_supported(c)) {
		return; // legacy DP — tier-1 global fallback path unchanged.
	}

	VkImageView view = VK_NULL_HANDLE;
	uint32_t mask_w = 0;
	uint32_t mask_h = 0;
	if (c->zones_frame) {
		view = c->zone_wish_view;
		mask_w = c->zone_wish_w;
		mask_h = c->zone_wish_h;
	} else {
		struct comp_vk_native_zone_mask *mask = c->active_zone_mask;
		if (mask != NULL && mask->submitted && mask->staged_view != VK_NULL_HANDLE) {
			view = mask->staged_view;
			mask_w = mask->w;
			mask_h = mask->h;
		}
	}

	if (view == VK_NULL_HANDLE) {
		if (c->zone_published) {
			xrt_display_processor_clear_local_zone_mask(c->display_processor);
			c->zone_published = false;
			// #2671: a clear hands the lens back to the mode authority; while
			// the window is hidden that stays 2D.
			if (vk_window_hidden(c)) {
				(void)xrt_display_processor_request_display_mode(c->display_processor, false);
			}
		}
		return;
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #2671: no zone wish while the window is hidden. A zone-capable DP turns
	 * its verdict into a lens request on each content change, which would undo
	 * the visibility gate's 2D. Withheld, not cleared (a clear hands the lens to
	 * the mode authority, which may be 3D); the first publish after the window
	 * is seen again starts from scratch, so the DP re-sends its verdict.
	 */
	if (c->window_hidden) {
		return;
	}
	if (InterlockedExchange(&c->zone_reeval_owed, 0) != 0 && c->zone_published) {
		xrt_display_processor_clear_local_zone_mask(c->display_processor);
		c->zone_published = false;
		U_LOG_W("#2671 vk: the window is seen again - the zone wish is re-published from scratch");
	}

	// Screen-anchor the mask: client-area origin in physical screen pixels
	// (same HWND clamp as vk_window_region). No HWND → nothing to anchor
	// to; skip the publish.
	// Under a texture target binding the anchor is the target (ADR-060).
	RECT r = {0};
	POINT origin = {0, 0};
	{
		uint32_t cw = 0, ch = 0;
		if (!vk_client_geometry(c, &cw, &ch, &origin, false)) {
			return;
		}
		r.right = (LONG)cw;
		r.bottom = (LONG)ch;
	}

	bool ok = xrt_display_processor_publish_local_zone_mask(c->display_processor, view, mask_w, mask_h,
	                                                        (int32_t)origin.x, (int32_t)origin.y,
	                                                        (uint32_t)r.right, (uint32_t)r.bottom,
	                                                        c->zone_publish_seq);
	if (ok) {
		c->zone_published = true;
	}
#else
	// No screen-anchor helper on the macOS/Android VK paths yet — skip the
	// publish (Windows-first; the clear edge above still runs).
	(void)mask_w;
	(void)mask_h;
#endif
}

#ifdef XRT_OS_WINDOWS
/*!
 * VK-1b-3 - the frame's AUTHORITATIVE app-authored mask, or NULL.
 *
 * A zones frame's is its explicit frame wish; a legacy frame's is the sticky
 * submitted mask. They are mutually exclusive by construction, which is exactly
 * why the single authored-mask plane needs ONE arbiter rather than two
 * independent binders (#918 review D6): binding one plane from two sites with two
 * generations re-opens it on alternating frames, each re-open a full
 * re-transport.
 */
static struct comp_vk_native_zone_mask *
vk_frame_authored_mask(struct comp_vk_native_compositor *c)
{
	if (c->zones_frame) {
		struct comp_vk_native_zone_mask *fw = c->frame_wish;
		return (fw != NULL && fw->tex != VK_NULL_HANDLE) ? fw : NULL;
	}
	struct comp_vk_native_zone_mask *m = c->active_zone_mask;
	return (m != NULL && m->submitted && m->tex != VK_NULL_HANDLE) ? m : NULL;
}

/*!
 * VK-1b-3 - allocate and bind the authored mask's transport, at the MASK's own
 * dims (#918 review F5).
 *
 * Called from layer_commit BEFORE a single command is recorded, which is what
 * lets a failure retire cleanly: nothing of this frame exists yet to unwind. A
 * dims change reallocates the surface and rebinds - an ON-CHANGE event, never a
 * per-frame one, because the steady-state call is the size compare inside
 * comp_vk_deposit_plane_ensure and the handle+generation early-out inside the
 * bridge.
 *
 * @return false only when a transport that was ASKED FOR could not be made.
 */
static bool
vk_split_ensure_mask_plane(struct comp_vk_native_compositor *c, struct comp_vk_native_zone_mask *mask)
{
	if (c->split == NULL) {
		return true;
	}
	struct comp_vk_deposit *dep = (c->renderer != NULL) ? comp_vk_native_renderer_get_deposit(c->renderer) : NULL;
	if (mask == NULL || dep == NULL) {
		// No authored mask this frame: drop the plane. Not a failure.
		return comp_hub_d3d11_bind_mask_plane(c->split, NULL, 0, 0, 0);
	}
	if (!comp_vk_deposit_plane_ensure(dep, COMP_VK_DEPOSIT_PLANE_MASK, mask->w, mask->h, VK_FORMAT_R8_UNORM)) {
		return false;
	}
	struct comp_vk_deposit_plane pl = {0};
	if (!comp_vk_deposit_plane_get(dep, COMP_VK_DEPOSIT_PLANE_MASK, &pl)) {
		return false;
	}
	return comp_hub_d3d11_bind_mask_plane(c->split, pl.shared_handle, pl.generation, pl.width, pl.height);
}

/*!
 * VK-1b-3 - snapshot the authored mask into its bridge plane, in the frame's own
 * plane command buffer.
 *
 * A snapshot rather than a direct bind, for the same reason the non-split path
 * keeps `staged` beside `tex`: the app may still be drawing into `tex`, and
 * in-progress authoring must not tear into the frame. Under the split the plane
 * IS that snapshot, so the private `staged` image is simply not used.
 *
 * Recording it HERE, in the plane pass, is also what makes the ordering free:
 * the pass's own timeline wait and signal already bound this write against the
 * producer's read of the previous frame. The D3D legs needed
 * `comp_xbridge_pre_plane_write` at the authoring entry point because THEIR mask
 * snapshot runs out of band, from an OpenXR call of the app's, before
 * layer_commit takes the frame's back-fence. Ours never does.
 */
static void
vk_split_snapshot_mask_plane(struct comp_vk_native_compositor *c,
                             VkCommandBuffer cmd,
                             const struct comp_vk_deposit_plane *plane,
                             struct comp_vk_native_zone_mask *mask)
{
	struct vk_bundle *vk = &c->vk;
	const VkImage dst = (VkImage)(uintptr_t)plane->image;

	vk_cmd_image_barrier_locked(
	    vk, cmd, mask->tex, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
	    mask->tex_layout != VK_IMAGE_LAYOUT_UNDEFINED ? mask->tex_layout : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	vk_cmd_image_barrier_locked(vk, cmd, dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	VkImageCopy copy = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .extent = {mask->w < plane->width ? mask->w : plane->width,
	               mask->h < plane->height ? mask->h : plane->height, 1},
	};
	vk->vkCmdCopyImage(cmd, mask->tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
	vk_cmd_image_barrier_locked(vk, cmd, dst, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
	// tex returns to COLOR_ATTACHMENT for the next authoring round.
	vk_cmd_image_barrier_locked(vk, cmd, mask->tex, VK_ACCESS_TRANSFER_READ_BIT,
	                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
	mask->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

/*!
 * The bridged mask's CONTENT generation.
 *
 * Unique across mask OBJECTS as well as across authoring calls on one, since a
 * session can hand this single plane two different masks and two masks both at
 * author_seq 1 must not look like the same pixels to the change-skip. Mixed
 * rather than bit-tagged, so no bit budget is spent on which call site produced
 * it.
 */
static uint64_t
vk_mask_plane_seq(const struct comp_vk_deposit_plane *plane, const struct comp_vk_native_zone_mask *mask)
{
	uint64_t seq = 1469598103934665603ull;
	seq = (seq ^ plane->generation) * 1099511628211ull;
	seq = (seq ^ mask->author_seq) * 1099511628211ull;
	return (seq == 0) ? 1u : seq; // 0 is reserved for "not used this frame"
}
#endif /* XRT_OS_WINDOWS */
xrt_result_t
comp_vk_native_compositor_zone_mask_create(struct xrt_compositor *xc, uint32_t w, uint32_t h, void **out_mask)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	// #1905 ask 2: these record on the renderer's command pool and submit on
	// the app queue, as the outstanding weave's tail may (trigger-gated
	// captures), and they change zone state the tail reads — drain it first.
	if (!vk_async_handoff_quiesce(c)) {
		return XRT_ERROR_VULKAN;
	}
#endif
	struct vk_bundle *vk = &c->vk;
	if (out_mask == NULL || !c->local2d_initialized) {
		return XRT_ERROR_ALLOCATION;
	}

	// 0 → runtime chooses the client-window dims (the mask is window-sized).
	if (w == 0 || h == 0) {
#ifdef XRT_OS_WINDOWS
		uint32_t cw = 0, ch = 0;
		if (vk_client_geometry(c, &cw, &ch, NULL, false)) {
			w = cw;
			h = ch;
		}
#endif
		if (w == 0 || h == 0) {
			w = c->settings.preferred.width;
			h = c->settings.preferred.height;
		}
	}
	if (w == 0 || h == 0) {
		U_LOG_E("zone_mask_create: no window/surface to derive mask dims from");
		return XRT_ERROR_ALLOCATION;
	}

	struct comp_vk_native_zone_mask *mask = U_TYPED_CALLOC(struct comp_vk_native_zone_mask);
	if (mask == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	mask->w = w;
	mask->h = h;
	mask->tex_layout = VK_IMAGE_LAYOUT_UNDEFINED;

	uint32_t tw = 0, th = 0, sw = 0, sh = 0;
	bool ok = vk_ensure_rt(c, &mask->tex, &mask->tex_mem, &mask->tex_view, &mask->fb, &tw, &th, w, h,
	                       VK_FORMAT_R8_UNORM,
	                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
	                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                       c->local2d.mask_rp, "zone_mask tex");
	VkFramebuffer no_fb = VK_NULL_HANDLE;
	ok = ok && vk_ensure_rt(c, &mask->staged, &mask->staged_mem, &mask->staged_view, &no_fb, &sw, &sh, w, h,
	                        VK_FORMAT_R8_UNORM,
	                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_NULL_HANDLE,
	                        "zone_mask staged");
	if (!ok) {
		vk_destroy_rt(c, &mask->staged, &mask->staged_mem, &mask->staged_view, NULL);
		vk_destroy_rt(c, &mask->tex, &mask->tex_mem, &mask->tex_view, &mask->fb);
		free(mask);
		return XRT_ERROR_ALLOCATION;
	}

	// Default all-3D (M=1): an unauthored-but-submitted mask degrades to the
	// full weave, never a blanked canvas.
	VkCommandBuffer cmd = vk_oneshot_begin(c);
	if (cmd != VK_NULL_HANDLE) {
		vk_cmd_image_barrier_locked(vk, cmd, mask->tex, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
		vk_local2d_composite_raster_mask(&c->local2d, vk, cmd, mask->fb, w, h, 1.0f, NULL, 0, 1.0f);
		vk_oneshot_end(c, cmd);
		mask->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}

	U_LOG_W("zone_mask_create: %ux%u (client-window px)", w, h);
	*out_mask = mask;
	return XRT_SUCCESS;
}

xrt_result_t
comp_vk_native_compositor_zone_mask_set_whole(struct xrt_compositor *xc, void *mask_ptr, bool enable_3d)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	// #1905 ask 2: these record on the renderer's command pool and submit on
	// the app queue, as the outstanding weave's tail may (trigger-gated
	// captures), and they change zone state the tail reads — drain it first.
	if (!vk_async_handoff_quiesce(c)) {
		return XRT_ERROR_VULKAN;
	}
#endif
	struct vk_bundle *vk = &c->vk;
	struct comp_vk_native_zone_mask *mask = (struct comp_vk_native_zone_mask *)mask_ptr;
	if (mask == NULL || mask->fb == VK_NULL_HANDLE) {
		return XRT_ERROR_ALLOCATION;
	}
	VkCommandBuffer cmd = vk_oneshot_begin(c);
	if (cmd == VK_NULL_HANDLE) {
		return XRT_ERROR_VULKAN;
	}
	vk_cmd_image_barrier_locked(vk, cmd, mask->tex, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                            mask->tex_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
	vk_local2d_composite_raster_mask(&c->local2d, vk, cmd, mask->fb, mask->w, mask->h,
	                                 enable_3d ? 1.0f : 0.0f, NULL, 0, 0.0f);
	mask->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	mask->author_seq++;
	vk_oneshot_end(c, cmd);
	return XRT_SUCCESS;
}

xrt_result_t
comp_vk_native_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                              void *mask_ptr,
                                              uint32_t count,
                                              const struct xrt_rect *rects)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	// #1905 ask 2: these record on the renderer's command pool and submit on
	// the app queue, as the outstanding weave's tail may (trigger-gated
	// captures), and they change zone state the tail reads — drain it first.
	if (!vk_async_handoff_quiesce(c)) {
		return XRT_ERROR_VULKAN;
	}
#endif
	struct vk_bundle *vk = &c->vk;
	struct comp_vk_native_zone_mask *mask = (struct comp_vk_native_zone_mask *)mask_ptr;
	if (mask == NULL || mask->fb == VK_NULL_HANDLE || (count > 0 && rects == NULL)) {
		return XRT_ERROR_ALLOCATION;
	}
	VkCommandBuffer cmd = vk_oneshot_begin(c);
	if (cmd == VK_NULL_HANDLE) {
		return XRT_ERROR_VULKAN;
	}
	vk_cmd_image_barrier_locked(vk, cmd, mask->tex, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                            mask->tex_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
	// M=0 everywhere, then M=1 inside each rect.
	vk_local2d_composite_raster_mask(&c->local2d, vk, cmd, mask->fb, mask->w, mask->h, 0.0f, rects, count,
	                                 1.0f);
	mask->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	mask->author_seq++;
	vk_oneshot_end(c, cmd);
	return XRT_SUCCESS;
}

xrt_result_t
comp_vk_native_compositor_zone_mask_acquire_rt(struct xrt_compositor *xc,
                                               void *mask_ptr,
                                               void **out_image,
                                               void **out_image_view,
                                               uint32_t *out_w,
                                               uint32_t *out_h)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	// #1905 ask 2: these record on the renderer's command pool and submit on
	// the app queue, as the outstanding weave's tail may (trigger-gated
	// captures), and they change zone state the tail reads — drain it first.
	if (!vk_async_handoff_quiesce(c)) {
		return XRT_ERROR_VULKAN;
	}
#endif
	struct vk_bundle *vk = &c->vk;
	struct comp_vk_native_zone_mask *mask = (struct comp_vk_native_zone_mask *)mask_ptr;
	if (mask == NULL || mask->tex == VK_NULL_HANDLE || out_image == NULL || out_image_view == NULL ||
	    out_w == NULL || out_h == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	// Tier-3: hand the R8 raster image to the app to draw into. Put it in
	// COLOR_ATTACHMENT_OPTIMAL (where the app's own render pass expects it);
	// submit then snapshots it to staged.
	VkCommandBuffer cmd = vk_oneshot_begin(c);
	if (cmd != VK_NULL_HANDLE) {
		vk_cmd_image_barrier_locked(vk, cmd, mask->tex, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                            mask->tex_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
		vk_oneshot_end(c, cmd);
		mask->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}
	// The app is about to draw into it, so the pixels change from here even
	// without a submit (a frame wish is referenced-at-frame-end).
	mask->author_seq++;
	*out_image = (void *)(uintptr_t)mask->tex;
	*out_image_view = (void *)(uintptr_t)mask->tex_view;
	*out_w = mask->w;
	*out_h = mask->h;
	return XRT_SUCCESS;
}

xrt_result_t
comp_vk_native_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask_ptr)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
#ifdef VK_MIDFRAME_FILL
	// #1905 ask 2: these record on the renderer's command pool and submit on
	// the app queue, as the outstanding weave's tail may (trigger-gated
	// captures), and they change zone state the tail reads — drain it first.
	if (!vk_async_handoff_quiesce(c)) {
		return XRT_ERROR_VULKAN;
	}
#endif
	struct vk_bundle *vk = &c->vk;
	struct comp_vk_native_zone_mask *mask = (struct comp_vk_native_zone_mask *)mask_ptr;
	if (mask == NULL || mask->tex == VK_NULL_HANDLE || mask->staged == VK_NULL_HANDLE) {
		return XRT_ERROR_ALLOCATION;
	}
	VkCommandBuffer cmd = vk_oneshot_begin(c);
	if (cmd == VK_NULL_HANDLE) {
		return XRT_ERROR_VULKAN;
	}
	// Snapshot tex → staged so in-progress authoring can't tear into a frame.
	vk_cmd_image_barrier_locked(vk, cmd, mask->tex, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                            VK_ACCESS_TRANSFER_READ_BIT, mask->tex_layout,
	                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, k_color_sub);
	vk_cmd_image_barrier_locked(vk, cmd, mask->staged, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
	                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                            k_color_sub);
	VkImageCopy copy = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .extent = {mask->w, mask->h, 1},
	};
	vk->vkCmdCopyImage(cmd, mask->tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mask->staged,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
	vk_cmd_image_barrier_locked(vk, cmd, mask->staged, VK_ACCESS_TRANSFER_WRITE_BIT,
	                            VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, k_color_sub);
	// tex returns to COLOR_ATTACHMENT for the next authoring round.
	vk_cmd_image_barrier_locked(vk, cmd, mask->tex, VK_ACCESS_TRANSFER_READ_BIT,
	                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, k_color_sub);
	vk_oneshot_end(c, cmd);

	mask->tex_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	mask->submitted = true;
	mask->author_seq++;
	c->active_zone_mask = mask; // sticky last-submit-wins
	c->zone_publish_seq++;      // #224 P4: new content generation for the DP publish
	return XRT_SUCCESS;
}

void
comp_vk_native_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask_ptr)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	struct vk_bundle *vk = &c->vk;
	struct comp_vk_native_zone_mask *mask = (struct comp_vk_native_zone_mask *)mask_ptr;
	if (mask == NULL) {
		return;
	}
#ifdef VK_MIDFRAME_FILL
	/*
	 * #1905 ask 2: an outstanding non-blocking weave runs its tail
	 * (vk_sync_zone_mask_to_dp -> active_zone_mask) on the weave thread, so
	 * drain it, then unhook the mask under c->mutex — the lock that tail (and
	 * every weave) reads it under — before freeing. Skipped only while the
	 * weave is wedged holding c->mutex (#1394): blocking there would hang the
	 * app, and a parked weave reads nothing.
	 */
	(void)vk_async_handoff_quiesce(c);
	const bool zm_locked = !vk_weave_blocked(c);
	if (zm_locked) {
		os_mutex_lock(&c->mutex);
	}
#endif
	vk->vkDeviceWaitIdle(vk->device); // mask may be in flight
	if (c->active_zone_mask == mask) {
		c->active_zone_mask = NULL; // revert to implicit / legacy behavior
	}
	// XR_DXR_display_zones: never leave a dangling frame-wish reference.
	if (c->frame_wish == mask) {
		c->frame_wish = NULL;
	}
	// #224 P4: drop the seq-dedup cache (pointer may be reused by a future
	// alloc) and any per-frame wish view borrowed from this mask.
	if (c->zone_frame_wish_last == mask) {
		c->zone_frame_wish_last = NULL;
	}
	if (c->zone_wish_view == mask->staged_view) {
		c->zone_wish_view = VK_NULL_HANDLE;
	}
#ifdef VK_MIDFRAME_FILL
	if (zm_locked) {
		os_mutex_unlock(&c->mutex);
	}
#endif
	vk_destroy_rt(c, &mask->staged, &mask->staged_mem, &mask->staged_view, NULL);
	vk_destroy_rt(c, &mask->tex, &mask->tex_mem, &mask->tex_view, &mask->fb);
	free(mask);
}

void
comp_vk_native_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);

	// Per-frame reference (XR_DXR_display_zones): oxr sets this on every
	// zones frame before layer_commit, NULL meaning auto-derive. Consumed
	// by the commit's composite; harmlessly stale on zero-zone frames (the
	// zones branch never reads it there).
	c->frame_wish = (struct comp_vk_native_zone_mask *)mask;
}

// #439 Phase 3 Q4 — current recommended per-view render size (the renderer's
// view dims, recomputed each frame from the effective canvas). oxr fires
// XrEventDataLocal3DZoneViewSizeChangedDXR when this changes.
bool
comp_vk_native_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h)
{
	struct comp_vk_native_compositor *c = vk_comp(xc);
	if (out_w == NULL || out_h == NULL || c->renderer == NULL) {
		return false;
	}
	uint32_t vw = 0, vh = 0;
	comp_vk_native_renderer_get_view_dimensions(c->renderer, &vw, &vh);
	if (vw == 0 || vh == 0) {
		return false;
	}
	*out_w = vw;
	*out_h = vh;
	return true;
}

void
comp_vk_native_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views)
{
	if (xc == NULL) {
		return;
	}
	vk_comp(xc)->mode_fill_views = max_views;
}
