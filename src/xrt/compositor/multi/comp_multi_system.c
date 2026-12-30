// Copyright 2019-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Multi client wrapper compositor.
 * @author Pete Black <pblack@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup comp_multi
 *
 * @note This file is the PRODUCTION system compositor on macOS, Linux and
 * Android: `compositor/null/null_compositor.c` is its sole entry point, and
 * `targets/common/target_instance.c` selects it whenever `XRT_D3D11_SERVICE_ONLY`
 * is unset. Windows ships `compositor/d3d11_service/` instead, so comp_multi is
 * a non-shipping fallback there. Design: `docs/architecture/comp-multi-one-pipeline.md`
 * (#967); platform shape: `docs/architecture/service-architecture.md` §7.
 */

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_handles.h"
#include "xrt/xrt_session.h"
#include "xrt/xrt_display_metrics.h"

#include "os/os_time.h"

#ifdef XRT_OS_ANDROID
#include <stdlib.h>
#include <sys/system_properties.h>
#endif
#include "os/os_threading.h"

#include "util/u_rendering_modes.h"
#include "util/u_var.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_wait.h"
#include "util/u_debug.h"
#include "util/u_trace_marker.h"
#include "util/u_distortion_mesh.h"
#include "util/u_color_encoding.h"

#ifdef XRT_OS_LINUX
#include "util/u_linux.h"
#endif

#include "multi/comp_multi_private.h"
#include "multi/comp_multi_interface.h"
#include "multi/comp_multi_workspace.h"
#include "util/comp_bg2d.h"
#include "main/comp_target.h"
#ifdef XRT_OS_ANDROID
#include "main/comp_target_swapchain.h" // #206: per-session weave->scanout residual
#endif
#include "xrt/xrt_display_processor_vk.h" // #1033: per-window weave phase (set_window_screen_rect)

// Per-session rendering support (Phase 4)
#include "util/comp_swapchain.h"
#include "util/comp_weave_screens.h" // #2218 item 6: the weave engines' screen table
#include "util/comp_render_helpers.h"
#include "util/u_tiling.h"

// Vulkan helpers needed for Y-flip atlas blit (not Leia-specific)
#include "vk/vk_helpers.h"
#include "vk/vk_hud_blend.h"

#include "xrt/xrt_system.h"
#include "math/m_api.h"

#include "render/render_interface.h"

#ifdef XRT_OS_WINDOWS
#include "comp_d3d11_window.h"
#endif

#ifdef XRT_OS_ANDROID
#include "android/android_globals.h"
#include "android/android_perf_hint.h" // ADPF perf-hint session (#663)
#include <unistd.h>                     // gettid()
#endif

#ifdef XRT_OS_MACOS
#include "main/comp_window_macos.h" // per-session NSWindow reposition/resize (#59)
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#endif

#ifdef XRT_HAVE_COMP_LINUX_WINDOW
#include "main/comp_window_linux.h" // shared-surface visibility + cursor (#710)
#endif

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty/qwerty_interface.h"
#include "xrt/xrt_system.h"
#endif

#include <math.h>
#include <stdio.h>

#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_GRAPHICS_SYNC_HANDLE_IS_FD
#include <unistd.h>
#endif

#ifdef XRT_OS_ANDROID
/*
 * Android OOP present-loop diagnostics + DVFS hints (#663).
 *
 * DXR_ANDROID_PRESENT_TS  — throttled (every 120 frames) "OOP_PRESENT_TS" line that
 *   splits the per-session present loop into acquire / record(+weave) / submit /
 *   gpu_wait / present, so the app's "end" phase can be attributed to IPC vs weave
 *   vs present without guessing. Default on; the log is throttled so it's not
 *   per-frame log bloat.
 * DXR_ANDROID_ADPF        — install an Android Dynamic Performance Framework hint
 *   session on the render thread so the scheduler keeps big cores unparked (the
 *   ~13 ms "wait" DVFS core-parking stall #646 documents). Default on; set 0 to
 *   revert, mirroring #646's DXR_ANDROID_VSYNC_PACING.
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_present_ts, "DXR_ANDROID_PRESENT_TS", true)
DEBUG_GET_ONCE_BOOL_OPTION(android_adpf, "DXR_ANDROID_ADPF", true)
/*
 * DXR_ANDROID_PIPELINE_WEAVE — pipeline the per-session weave by ONE frame (#663).
 * The OOP present loop blocks the render thread on a synchronous vkWaitForFences
 * for the weave's GPU completion before presenting (the cross-device read-completion
 * guard at the end of render_session_to_own_target). On the NP02J that wait is the
 * dominant ~13 ms cost and, being on the critical path every frame, leaves the GPU
 * idle between bursts → it DVFS-downclocks → the weave runs slow → ~34 fps.
 *
 * When on (default), the wait is DEFERRED to the top of the next frame via the
 * existing fenced_buffer machinery: frame N presents immediately (GPU-ordered by the
 * render_complete semaphore) and frame N's weave overlaps the compositor's pacing
 * wait_frame sleep, so the GPU stays fed and clocked. Correctness is preserved — the
 * next frame's command buffer (which reuses the single atlas/intermediate images and
 * re-reads the app's shared images) is only recorded AFTER the deferred wait confirms
 * the previous frame's GPU work finished, so no read/write race is introduced; the
 * pipeline depth stays at exactly 1. Set debug.xrt.DXR_ANDROID_PIPELINE_WEAVE=0 to
 * restore the synchronous wait.
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_pipeline_weave, "DXR_ANDROID_PIPELINE_WEAVE", true)
/*
 * DXR_ANDROID_OOP_PREDICTED_SCANOUT — #206 on the per-session (IPC client) route.
 * The in-process Vulkan compositor hands the display processor the MEASURED
 * weave->scanout residual before every weave (set_predicted_scanout), so the
 * vendor eye predictor aims at the frame's real scan-out. This route never did:
 * an IPC client's weave was predicted across the vendor's fixed default (40 ms on
 * a Leia device) whatever the queue really took. When on (default), the residual
 * is measured here the same way (VK_GOOGLE_display_timing's actualPresentTime of a
 * past present minus the weave start stamped for it) and published per weave;
 * 0 = unknown (no display timing, or nothing measured in the last second) keeps
 * the DP's own default. Set debug.xrt.DXR_ANDROID_OOP_PREDICTED_SCANOUT=0 to
 * restore the previous behaviour (nothing published).
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_oop_predicted_scanout, "DXR_ANDROID_OOP_PREDICTED_SCANOUT", true)
/*
 * DXR_ANDROID_OOP_REPAINT — re-weave an IPC client's last frame on every display
 * tick it does not deliver a new one (the per-session route's #868).
 *
 * This route wove only when the client delivered a frame: the delivered slot was
 * retired right after its one render, so a client slower than the panel (the
 * camera app renders 50-57 fps at 60 Hz; 44 fps with its rear pair open) left
 * every missed vblank showing a weave made for eyes one or two periods old.
 * When on (default) the delivered frame stays until the next one replaces it
 * (the shared-surface path's and the native compositors' model) and is woven
 * again with a fresh eye pose and a fresh horizon. Only for a frame whose
 * swapchains all have at least two images: the client then renders its next
 * frame into another image than the one being read. An invisible or ended
 * session still drops its frame (transfer_layers_locked).
 * Set debug.xrt.DXR_ANDROID_OOP_REPAINT=0 for the previous behaviour.
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_oop_repaint, "DXR_ANDROID_OOP_REPAINT", true)
/*
 * DXR_ANDROID_OOP_TIMING_TRACE — one WARN every 5 s with the per-session route's
 * timing: weaves, new frames and repaints, the weave->scanout residual, the time
 * from a client's layer_commit to the weave of that frame, and the present
 * margin display timing reports. Default off (a measurement aid).
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_oop_timing_trace, "DXR_ANDROID_OOP_TIMING_TRACE", false)
/*
 * DXR_ANDROID_OOP_SCANOUT_GRID — what the per-session route publishes as the
 * weave's scan-out: the vsync THIS present will get, on the panel's vsync grid
 * (comp_target_swapchain_predict_scanout_ns), instead of "now + the residual
 * last measured". The measured residual belongs to a present two or three
 * frames back whose weave started at another phase of the refresh period, so
 * consecutive targets came out 8-25 ms apart on a 60 Hz panel (the vendor
 * predictor reads the refresh rate off that spacing and saw 60 / 90 / 120 Hz).
 * On the grid two targets are a whole number of periods apart, never less than
 * one. Set debug.xrt.DXR_ANDROID_OOP_SCANOUT_GRID=0 for the previous rule.
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_oop_scanout_grid, "DXR_ANDROID_OOP_SCANOUT_GRID", true)
/*
 * DXR_ANDROID_OOP_PHASE_LOCK — lock the service loop to the panel's vsync.
 *
 * The loop's pacer free-runs at the nominal rate (60.00 Hz) against the panel's
 * real one (59.84 Hz on an NP02J), so the loop's phase in the refresh period
 * slides through a whole period every ~6 s: the weave->scanout time breathes
 * 16 -> 33 ms as a sawtooth, and once per cycle a present misses its vsync.
 * When on, and while a per-session target reports display timing, the loop
 * wakes on the panel's own grid (the newest actualPresentTime plus whole
 * refresh periods) at a phase steered so that presentMargin (how long a woven
 * frame waited for its composition) sits at DXR_ANDROID_OOP_PHASE_LOCK_MARGIN_MS:
 * a constant, short weave->scanout time. The predicted display time handed to
 * the clients moves with the wake, so their frames keep the same lead on it.
 * It changes the pacing of EVERY IPC client on Android, hence the switch:
 * debug.xrt.DXR_ANDROID_OOP_PHASE_LOCK=0 restores the free-running loop.
 *
 * A locked loop gives the system compositor a frame on every vsync, so a
 * display pipeline that fell one frame behind stays behind (40.5 ms
 * weave->scanout where 23.8 ms is expected on the NP02J): the loop drains it
 * on purpose, see android_oop_drain_tick.
 */
DEBUG_GET_ONCE_BOOL_OPTION(android_oop_phase_lock, "DXR_ANDROID_OOP_PHASE_LOCK", true)
DEBUG_GET_ONCE_FLOAT_OPTION(android_oop_phase_lock_margin_ms, "DXR_ANDROID_OOP_PHASE_LOCK_MARGIN_MS", 4.0f)

/*
 * The panel grid as the last per-session target saw it this tick, for the
 * loop's phase lock. Written by render_session_to_own_target and read by the
 * main loop: both run on the multi-client thread.
 */
static struct
{
	uint64_t anchor_ns, period_ns, at_ns;
	int64_t margin_ns;
	uint64_t margin_seq;
	// The loop's state.
	bool locked;
	int64_t phase_ns;         //!< wake = anchor + k * period + phase
	uint64_t margin_seq_seen; //!< the margin sample the phase last moved for
	uint64_t wakes;           //!< wakes placed on the grid (trace)
	int64_t shift_sum_ns;     //!< how far they were moved from the pacer's (trace)
	// Draining the display's present queue (android_oop_drain_tick).
	uint32_t drain_holdoff;  //!< ticks until the next drain may happen
	uint64_t drain_floor_ns; //!< the measured weave->scanout floor when the last drain was tried
	int drain_tried;         //!< a drain waits for its check: 1 = backlog rule, 2 = late rule
	uint64_t drain_ref_ns;   //!< the shortest floor this swapchain showed, 0 = none yet
	uint32_t drain_late_run; //!< consecutive ticks measured a period late
	uint32_t drain_fails;    //!< drains in a row that changed nothing
	uint64_t drains;         //!< ticks skipped (trace)
} g_oop_grid;

/*!
 * With the loop locked to the panel's rate, a display pipeline that is one
 * frame deep stays one frame deep: every later weave reaches the glass a whole
 * period later than it could (40 ms instead of 23 on the NP02J).
 *
 * Where the frame waits (measured on the NP02J, Android 13): not in this
 * swapchain. The system compositor latches each buffer at the usual time and
 * finishes its composition on time, and the display shows that composition
 * one refresh late ("late present, on-time finish", late by exactly one
 * period, for every frame). It starts with one late composition, typically
 * while the app's own window is still drawing, and it lasts for as long as the
 * system compositor has something to compose on EVERY vsync, which is what a
 * loop locked to the panel gives it. The free-running loop lost one vsync
 * every ~6 s (59.84 Hz against 60.00) and so recovered by itself.
 *
 * It ends on the first vsync with nothing to compose, so it is drained on
 * purpose: true = do not weave or present on this tick (the panel repeats one
 * frame, the delivered frame stays for the next tick). A drained tick only
 * helps when no OTHER layer updates on that vsync, which this process cannot
 * know: each drain is checked 12 ticks later by the weave -> scanout time
 * before and after it, and one that changed nothing is tried again: three
 * times at once, then after twice as many ticks each time (40, 80, ... 600).
 *
 * Signs of a pipeline a frame deep: three weaves in a row predicted behind a
 * queue that display timing showed to be deep
 * (comp_target_swapchain_get_present_backlog), or three ticks in a row measured
 * 5/8 of a period or more above the shortest floor this swapchain showed, or,
 * for a swapchain that never showed a shorter one (a session that starts
 * behind a pipeline already a frame deep: an app coming back to the front),
 * 1.75 periods or more. The last one is an inference: a weave that really
 * costs that much looks the same, and then costs one repeated frame every
 * 600 ticks, for as long as it lasts.
 */
static bool
android_oop_drain_tick(struct comp_target *ct)
{
	if (!g_oop_grid.locked) {
		return false;
	}
	uint64_t floor_ns = 0, raw_ns = 0, period_ns = 0;
	const uint32_t run = comp_target_swapchain_get_present_backlog(ct, &floor_ns, &raw_ns, &period_ns);

	// The shortest floor of this swapchain. It follows a floor that rises a
	// little (a heavier weave) and never one that rose by most of a period.
	if (floor_ns == 0) {
		g_oop_grid.drain_ref_ns = 0; // a new swapchain
	} else if (g_oop_grid.drain_ref_ns == 0 || floor_ns < g_oop_grid.drain_ref_ns) {
		g_oop_grid.drain_ref_ns = floor_ns;
	} else if (floor_ns < g_oop_grid.drain_ref_ns + period_ns / 2) {
		g_oop_grid.drain_ref_ns += (floor_ns - g_oop_grid.drain_ref_ns) / 16;
	}

	if (g_oop_grid.drain_holdoff > 0) {
		if (--g_oop_grid.drain_holdoff == 0 && g_oop_grid.drain_tried != 0) {
			// Did that tick take a frame out of the pipeline? The measured
			// time is then half a period or more shorter than before it.
			const bool no_help = raw_ns + period_ns / 2 > g_oop_grid.drain_floor_ns;
			g_oop_grid.drain_tried = 0;
			if (no_help) {
				// Keep the scan-out predictions right while it lasts.
				comp_target_swapchain_accept_floor(ct);
				g_oop_grid.drain_fails++;
				// The first three again at once (a window that is still
				// drawing, an animation), then after 40, 80, ... 600 ticks.
				const uint32_t n = g_oop_grid.drain_fails;
				const uint32_t wait = n <= 3 ? 1 : 20u << (n - 3 < 5 ? n - 3 : 5);
				g_oop_grid.drain_holdoff = wait < 600 ? wait : 600;
				if (g_oop_grid.drain_fails == 1) {
					U_LOG_W(
					    "#206: phase lock: a skipped tick did not shorten weave->scanout "
					    "(%.1f ms before, %.1f ms after; shortest seen %.1f ms): another "
					    "layer was composed on that vsync, or it is the weave's own cost. "
					    "Trying again, less often each time",
					    (double)g_oop_grid.drain_floor_ns / 1e6, (double)raw_ns / 1e6,
					    (double)g_oop_grid.drain_ref_ns / 1e6);
				}
			} else {
				if (g_oop_grid.drain_fails > 0) {
					U_LOG_W(
					    "#206: phase lock: weave->scanout is back to %.1f ms (%.1f ms "
					    "before) after %u skipped tick(s) that changed nothing",
					    (double)raw_ns / 1e6, (double)g_oop_grid.drain_floor_ns / 1e6,
					    g_oop_grid.drain_fails);
				}
				g_oop_grid.drain_fails = 0;
			}
		}
		return false;
	}
	if (period_ns == 0 || raw_ns == 0) {
		return false;
	}
	const bool late_seen = g_oop_grid.drain_ref_ns != 0 && raw_ns >= g_oop_grid.drain_ref_ns + period_ns * 5 / 8;
	const bool late_guess = raw_ns >= period_ns + period_ns * 3 / 4;
	g_oop_grid.drain_late_run = (late_seen || late_guess) ? g_oop_grid.drain_late_run + 1 : 0;
	const bool by_run = run >= 3;
	const bool by_late = g_oop_grid.drain_late_run >= 3;
	if (!by_run && !by_late) {
		return false;
	}
	g_oop_grid.drain_holdoff = 12;
	g_oop_grid.drain_tried = by_run ? 1 : 2;
	g_oop_grid.drain_floor_ns = raw_ns;
	g_oop_grid.drain_late_run = 0;
	g_oop_grid.drains++;
	return true;
}

/*!
 * Phase lock (DXR_ANDROID_OOP_PHASE_LOCK): move this tick's wake-up onto the
 * panel's vsync grid, and the predicted display time with it. No-op without a
 * grid younger than 250 ms (no per-session target presenting: the pacer's own
 * times stand, and the next lock starts from the phase the loop then has).
 */
static void
android_oop_phase_lock(int64_t now_ns, int64_t *inout_wake_up_time_ns, int64_t *inout_predicted_display_time_ns)
{
	if (!debug_get_bool_option_android_oop_phase_lock() || g_oop_grid.period_ns == 0 ||
	    (uint64_t)now_ns - g_oop_grid.at_ns > 250ULL * U_TIME_1MS_IN_NS) {
		if (g_oop_grid.locked) {
			g_oop_grid.locked = false;
			U_LOG_W("#206: service loop phase lock released (no per-session target reports display timing)");
		}
		return;
	}
	const int64_t period = (int64_t)g_oop_grid.period_ns;
	const int64_t anchor = (int64_t)g_oop_grid.anchor_ns;
	if (!g_oop_grid.locked) {
		// Start from the phase the free-running wake has now: no jump.
		int64_t ph = (*inout_wake_up_time_ns - anchor) % period;
		g_oop_grid.phase_ns = ph < 0 ? ph + period : ph;
		g_oop_grid.margin_seq_seen = g_oop_grid.margin_seq;
		g_oop_grid.locked = true;
		g_oop_grid.drain_holdoff = 20;
		g_oop_grid.drain_tried = 0;
		g_oop_grid.drain_ref_ns = 0;
		g_oop_grid.drain_late_run = 0;
		g_oop_grid.drain_fails = 0;
		U_LOG_W(
		    "#206: service loop phase-locked to the panel: refresh period %.3f ms (%.2f Hz), wake phase %.2f "
		    "ms "
		    "after a vsync, present margin target %.1f ms (debug.xrt.DXR_ANDROID_OOP_PHASE_LOCK=0 turns it "
		    "off)",
		    (double)period / 1e6, 1e9 / (double)period, (double)g_oop_grid.phase_ns / 1e6,
		    (double)debug_get_float_option_android_oop_phase_lock_margin_ms());
	} else if (g_oop_grid.margin_seq != g_oop_grid.margin_seq_seen) {
		// A woven frame that waited longer for its composition than wanted
		// could have started that much later, and the other way round. A
		// tenth of the error per sample, 0.3 ms at most: the samples are two
		// or three frames old.
		g_oop_grid.margin_seq_seen = g_oop_grid.margin_seq;
		const int64_t want = (int64_t)(debug_get_float_option_android_oop_phase_lock_margin_ms() * 1e6f);
		int64_t step = (g_oop_grid.margin_ns - want) / 10;
		const int64_t lim = 300 * 1000;
		step = step > lim ? lim : step < -lim ? -lim : step;
		int64_t ph = (g_oop_grid.phase_ns + step) % period;
		g_oop_grid.phase_ns = ph < 0 ? ph + period : ph;
	}
	// The first grid wake that is not in the past.
	const int64_t base = anchor + g_oop_grid.phase_ns;
	int64_t k = (now_ns - base) / period;
	int64_t wake = base + k * period;
	while (wake < now_ns) {
		wake += period;
	}
	const int64_t shift = wake - *inout_wake_up_time_ns;
	*inout_wake_up_time_ns = wake;
	*inout_predicted_display_time_ns += shift;
	g_oop_grid.wakes++;
	g_oop_grid.shift_sum_ns += shift;
}
#endif



/*
 *
 * Render thread.
 *
 */

static void
do_projection_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	struct xrt_device *xdev = layer->xdev;

	// Cast away
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	// Do not need to copy the reference, but should verify the pointers for consistency
	for (uint32_t j = 0; j < data->view_count; j++) {
		if (layer->xscs[j] == NULL) {
			U_LOG_E("Invalid swap chain for projection layer #%u!", i);
			return;
		}
	}

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for projection layer #%u!", i);
		return;
	}

	xrt_comp_layer_projection(xc, xdev, layer->xscs, data);
}

static void
do_projection_layer_depth(struct xrt_compositor *xc,
                          struct multi_compositor *mc,
                          struct multi_layer_entry *layer,
                          uint32_t i)
{
	struct xrt_device *xdev = layer->xdev;

	struct xrt_swapchain *xsc[XRT_MAX_VIEWS];
	struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS];
	// Cast away
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	for (uint32_t j = 0; j < data->view_count; j++) {
		xsc[j] = layer->xscs[j];
		d_xsc[j] = layer->xscs[j + data->view_count];

		if (xsc[j] == NULL || d_xsc[j] == NULL) {
			U_LOG_E("Invalid swap chain for projection layer #%u!", i);
			return;
		}
	}

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for projection layer #%u!", i);
		return;
	}


	xrt_comp_layer_projection_depth(xc, xdev, xsc, d_xsc, data);
}

static void
do_zone_3d_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	// XR_DXR_display_zones P5: the target compositor may not consume zone
	// layers (e.g. the null compositor) — drop with a one-shot WARN,
	// never an error (layers are advisory compositing).
	if (xc->layer_zone_3d == NULL) {
		static bool warned = false;
		if (!warned) {
			warned = true;
			U_LOG_W("Zone-3D layers are not consumed by the target compositor — "
			        "dropping (one-time warning)");
		}
		return;
	}

	struct xrt_device *xdev = layer->xdev;

	// Cast away
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	// Do not need to copy the reference, but should verify the pointers for consistency
	for (uint32_t j = 0; j < data->view_count; j++) {
		if (layer->xscs[j] == NULL) {
			U_LOG_E("Invalid swap chain for zone-3D layer #%u!", i);
			return;
		}
	}

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for zone-3D layer #%u!", i);
		return;
	}

	xrt_comp_layer_zone_3d(xc, xdev, layer->xscs, data);
}

static bool
do_single(struct xrt_compositor *xc,
          struct multi_compositor *mc,
          struct multi_layer_entry *layer,
          uint32_t i,
          const char *name,
          struct xrt_device **out_xdev,
          struct xrt_swapchain **out_xcs,
          struct xrt_layer_data **out_data)
{
	struct xrt_device *xdev = layer->xdev;
	struct xrt_swapchain *xcs = layer->xscs[0];

	if (xcs == NULL) {
		U_LOG_E("Invalid swapchain for layer #%u '%s'!", i, name);
		return false;
	}

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for layer #%u '%s'!", i, name);
		return false;
	}

	// Cast away
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	*out_xdev = xdev;
	*out_xcs = xcs;
	*out_data = data;

	return true;
}

static void
do_quad_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	struct xrt_device *xdev = NULL;
	struct xrt_swapchain *xcs = NULL;
	struct xrt_layer_data *data = NULL;

	if (!do_single(xc, mc, layer, i, "quad", &xdev, &xcs, &data)) {
		return;
	}

	xrt_comp_layer_quad(xc, xdev, xcs, data);
}

static void
do_cube_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	struct xrt_device *xdev = NULL;
	struct xrt_swapchain *xcs = NULL;
	struct xrt_layer_data *data = NULL;

	if (!do_single(xc, mc, layer, i, "cube", &xdev, &xcs, &data)) {
		return;
	}

	xrt_comp_layer_cube(xc, xdev, xcs, data);
}

static void
do_cylinder_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	struct xrt_device *xdev = NULL;
	struct xrt_swapchain *xcs = NULL;
	struct xrt_layer_data *data = NULL;

	if (!do_single(xc, mc, layer, i, "cylinder", &xdev, &xcs, &data)) {
		return;
	}

	xrt_comp_layer_cylinder(xc, xdev, xcs, data);
}

static void
do_equirect1_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	struct xrt_device *xdev = NULL;
	struct xrt_swapchain *xcs = NULL;
	struct xrt_layer_data *data = NULL;

	if (!do_single(xc, mc, layer, i, "equirect1", &xdev, &xcs, &data)) {
		return;
	}

	xrt_comp_layer_equirect1(xc, xdev, xcs, data);
}

static void
do_equirect2_layer(struct xrt_compositor *xc, struct multi_compositor *mc, struct multi_layer_entry *layer, uint32_t i)
{
	struct xrt_device *xdev = NULL;
	struct xrt_swapchain *xcs = NULL;
	struct xrt_layer_data *data = NULL;

	if (!do_single(xc, mc, layer, i, "equirect2", &xdev, &xcs, &data)) {
		return;
	}

	xrt_comp_layer_equirect2(xc, xdev, xcs, data);
}

/*!
 * Passthrough layer (#1547). No swapchain — do_single() cannot be used, it
 * rejects a NULL xscs[0]. Forwarded so the target compositor sees the same
 * layer stream a native compositor would; every native compositor accepts it
 * and draws nothing. xrt_comp_layer_passthrough() guards a NULL slot (#1544),
 * so a target without one fails the layer rather than the process.
 */
static void
do_passthrough_layer(struct xrt_compositor *xc,
                     struct multi_compositor *mc,
                     struct multi_layer_entry *layer,
                     uint32_t i)
{
	struct xrt_device *xdev = layer->xdev;

	if (xdev == NULL) {
		U_LOG_E("Invalid xdev for passthrough layer #%u!", i);
		return;
	}

	// Cast away
	struct xrt_layer_data *data = (struct xrt_layer_data *)&layer->data;

	xrt_comp_layer_passthrough(xc, xdev, data);
}

static int
overlay_sort_func(const void *a, const void *b)
{
	struct multi_compositor *mc_a = *(struct multi_compositor **)a;
	struct multi_compositor *mc_b = *(struct multi_compositor **)b;

	if (mc_a->state.z_order < mc_b->state.z_order) {
		return -1;
	}

	if (mc_a->state.z_order > mc_b->state.z_order) {
		return 1;
	}

	return 0;
}

static enum xrt_blend_mode
find_active_blend_mode(struct multi_compositor **overlay_sorted_clients, size_t size)
{
	if (overlay_sorted_clients == NULL)
		return XRT_BLEND_MODE_OPAQUE;

	const struct multi_compositor *first_visible = NULL;
	for (size_t k = 0; k < size; ++k) {
		const struct multi_compositor *mc = overlay_sorted_clients[k];
		assert(mc != NULL);

		// if a focused client is found just return, "first_visible" has lower priority and can be ignored.
		if (mc->state.focused) {
			assert(mc->state.visible);
			return mc->delivered.data.env_blend_mode;
		}

		if (first_visible == NULL && mc->state.visible) {
			first_visible = mc;
		}
	}
	if (first_visible != NULL)
		return first_visible->delivered.data.env_blend_mode;
	return XRT_BLEND_MODE_OPAQUE;
}


/*
 *
 * Per-session rendering (Phase 4)
 *
 */

/*!
 * Extract VkImageView and dimensions from a multi_layer_entry for a specific view.
 * Similar to getLayerInfo() in comp_renderer.c but adapted for multi_layer_entry.
 *
 * @param layer The layer entry to extract from
 * @param view_index 0 for left eye, 1 for right eye
 * @param[out] out_width Image width
 * @param[out] out_height Image height
 * @param[out] out_format Image format
 * @param[out] out_image_view The VkImageView for rendering
 * @return true if extraction successful
 */
// Legacy per-session helper (see the #ifndef block below) — guarded out on macOS,
// which composites every client into the one shared surface instead.
#ifdef COMP_MULTI_PER_SESSION_TARGET
/*!
 * Composite LOCAL_2D layers (XR_DXR_local_3d_zone, e.g. the avatar speech
 * bubble, #568) into the final per-session target, post-weave, by scale-blitting
 * each layer image into its destination rect. The target's 2D regions (outside
 * any 3D zone) were cleared transparent by the DP, and the layer carries its own
 * alpha, so the blit drops the panel in with transparent margins → the live
 * screen shows through. Recorded into @p cmd after process_atlas; the target
 * enters and leaves in COLOR_ATTACHMENT_OPTIMAL so the existing post-weave →
 * PRESENT barrier is unaffected.
 *
 * Layers blit in submission order (alpha-replace, not alpha-over): correct for a
 * single bubble or non-overlapping 2D layers; overlapping layers would need a
 * blend pass (deferred — not required by the avatar, which composites its panel
 * and text into one layer).
 *
 * @return true if at least one LOCAL_2D layer was blitted.
 */
static bool
composite_local_2d_layers(struct multi_compositor *mc,
                          struct vk_bundle *vk,
                          VkCommandBuffer cmd,
                          VkImage target_image,
                          uint32_t fb_width,
                          uint32_t fb_height)
{
	bool any = false;
	for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
		struct multi_layer_entry *layer = &mc->delivered.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		const struct xrt_layer_local_2d_data *l2d = &layer->data.local_2d;
		struct xrt_swapchain *xsc = layer->xscs[0];
		if (xsc == NULL) {
			continue;
		}
		struct comp_swapchain *sc = comp_swapchain(xsc);
		uint32_t img_idx = l2d->sub.image_index;
		VkImage src_image = sc->vkic.images[img_idx].handle;
		if (src_image == VK_NULL_HANDLE) {
			continue;
		}

		// Source sub-rect within the layer image; honor flip_y by swapping
		// the src Y bounds (same convention as the atlas blit above).
		int src_x0 = l2d->sub.rect.offset.w;
		int src_y0 = l2d->sub.rect.offset.h;
		int src_w = l2d->sub.rect.extent.w;
		int src_h = l2d->sub.rect.extent.h;
		int src_top = layer->data.flip_y ? (src_y0 + src_h) : src_y0;
		int src_bot = layer->data.flip_y ? src_y0 : (src_y0 + src_h);

		// Destination rect — window/canvas px (== panel px on Android OOP),
		// clamped to the target.
		int dx0 = l2d->rect.offset.w, dy0 = l2d->rect.offset.h;
		int dx1 = dx0 + l2d->rect.extent.w, dy1 = dy0 + l2d->rect.extent.h;
		if (dx0 < 0) dx0 = 0;
		if (dy0 < 0) dy0 = 0;
		if (dx1 > (int)fb_width) dx1 = (int)fb_width;
		if (dy1 > (int)fb_height) dy1 = (int)fb_height;
		if (dx1 <= dx0 || dy1 <= dy0) {
			continue;
		}

		uint32_t arr = l2d->sub.array_index;

		// target COLOR_ATTACHMENT → TRANSFER_DST; src GENERAL → TRANSFER_SRC
		// (overlay/shared images are kept in GENERAL, matching the window-space path).
		VkImageMemoryBarrier pre[2] = {
		    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		     .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		     .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		     .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		     .image = target_image,
		     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
		    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		     .srcAccessMask = 0,
		     .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		     .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
		     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		     .image = src_image,
		     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arr, 1}},
		};
		vk->vkCmdPipelineBarrier(cmd,
		                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre);

		VkImageBlit blit = {
		    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, arr, 1},
		    .srcOffsets = {{src_x0, src_top, 0}, {src_x0 + src_w, src_bot, 1}},
		    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .dstOffsets = {{dx0, dy0, 0}, {dx1, dy1, 1}},
		};
		vk->vkCmdBlitImage(cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target_image,
		                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

		// restore: target → COLOR_ATTACHMENT, src → GENERAL
		VkImageMemoryBarrier post[2] = {
		    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		     .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		     .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		     .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		     .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		     .image = target_image,
		     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
		    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		     .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		     .dstAccessMask = 0,
		     .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		     .newLayout = VK_IMAGE_LAYOUT_GENERAL,
		     .image = src_image,
		     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arr, 1}},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 2, post);
		any = true;
	}
	return any;
}
#endif // COMP_MULTI_PER_SESSION_TARGET

static bool
get_session_layer_view(struct multi_layer_entry *layer,
                       int view_index,
                       int *out_width,
                       int *out_height,
                       VkFormat *out_format,
                       VkImageView *out_image_view,
                       VkImage *out_image,
                       uint32_t *out_array_index)
{
	const struct xrt_layer_data *layer_data = &layer->data;

	// Projection layers for SR weaving, plus zone-3D layers (XR_DXR_display_zones,
	// #568): xrt_layer_zone_3d_data embeds xrt_layer_projection_data as its first
	// member, and data.proj / data.zone_3d.proj alias the union's first member —
	// so the per-view proj/sub reads below are byte-identical for ZONE_3D.
	if (layer_data->type != XRT_LAYER_PROJECTION && layer_data->type != XRT_LAYER_PROJECTION_DEPTH &&
	    layer_data->type != XRT_LAYER_ZONE_3D) {
		return false;
	}

	// Get the swapchain for this view (xscs[] is indexed by view index)
	struct xrt_swapchain *xsc = layer->xscs[view_index];
	if (xsc == NULL) {
		return false;
	}

	// Cast to comp_swapchain to access Vulkan resources
	struct comp_swapchain *sc = comp_swapchain(xsc);

	// Get the projection view data
	const struct xrt_layer_projection_view_data *vd = &layer_data->proj.v[view_index];
	const uint32_t array_index = vd->sub.array_index;
	const struct comp_swapchain_image *image = &sc->images[vd->sub.image_index];

	// Extract dimensions
	*out_width = vd->sub.rect.extent.w;
	*out_height = vd->sub.rect.extent.h;
	*out_format = (VkFormat)sc->vkic.info.format;
	*out_image_view = get_image_view(image, layer_data->flags, array_index);
	*out_image = sc->vkic.images[vd->sub.image_index].handle;
	*out_array_index = array_index;

	return (*out_image_view != VK_NULL_HANDLE);
}

/*
 *
 * #1007 bounded waits.
 *
 */

VkResult
multi_wait_fences_bounded(
    struct vk_bundle *vk, uint32_t count, const VkFence *fences, int64_t budget_ns, const char *what)
{
	if (vk == NULL || count == 0 || fences == NULL) {
		return VK_SUCCESS;
	}

	const int64_t start_ns = os_monotonic_get_ns();
	for (;;) {
		const int64_t waited_ns = os_monotonic_get_ns() - start_ns;
		int64_t slice_ns = budget_ns - waited_ns;
		if (slice_ns > MULTI_FENCE_TIMEOUT_NS) {
			slice_ns = MULTI_FENCE_TIMEOUT_NS;
		}
		if (slice_ns < 0) {
			slice_ns = 0;
		}

		VkResult ret = vk->vkWaitForFences(vk->device, count, fences, VK_TRUE, (uint64_t)slice_ns);
		if (ret != VK_TIMEOUT) {
			return ret;
		}
		if (slice_ns == 0 || os_monotonic_get_ns() - start_ns >= budget_ns) {
			return VK_TIMEOUT;
		}
		U_LOG_W("multi[#1007]: %s: GPU fence wait > %.0f ms, retrying (budget %.0f ms)", what,
		        (double)(os_monotonic_get_ns() - start_ns) / 1e6, (double)budget_ns / 1e6);
	}
}

/*!
 * #1007: a bounded stand-in for vkQueueWaitIdle/vkDeviceWaitIdle on the main
 * queue. An empty submit with a fence signals once every batch submitted to the
 * queue before it has completed, so waiting on that fence (bounded) drains the
 * queue without an unbounded device-wide barrier.
 */
static VkResult
multi_drain_main_queue_bounded(struct vk_bundle *vk, int64_t budget_ns, const char *what)
{
	VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkFence fence = VK_NULL_HANDLE;
	VkResult ret = vk->vkCreateFence(vk->device, &fence_info, NULL, &fence);
	if (ret != VK_SUCCESS) {
		return ret;
	}

	vk_queue_lock(vk->main_queue);
	ret = vk->vkQueueSubmit(vk->main_queue->queue, 0, NULL, fence);
	vk_queue_unlock(vk->main_queue);

	if (ret == VK_SUCCESS) {
		ret = multi_wait_fences_bounded(vk, 1, &fence, budget_ns, what);
	}

	if (ret == VK_TIMEOUT) {
		// Still pending: destroying a fence a queue will still signal is
		// invalid usage. Leak it (one handle per expired drain, which only
		// happens on a wedged queue).
		U_LOG_E("multi[#1007]: %s: queue drain did not finish in %.0f ms — leaking its fence", what,
		        (double)budget_ns / 1e6);
	} else {
		vk->vkDestroyFence(vk->device, fence, NULL);
	}
	return ret;
}

// The per-session compositor helpers below (composite-into-atlas, swapchain
// recreate, HUD, workspace chrome/overlay/cursor, and render_session_to_own_target)
// implement the legacy one-NSWindow-per-client path. macOS now composites every
// client into ONE shared full-screen surface (see render_shared_surface_locked),
// so this whole path is compiled only for the non-macOS OOP service (Android,
// and Windows where it is unused in favor of the D3D11 monolith). Guarding it out
// on macOS keeps the macOS binary free of the dead legacy path.
#ifdef COMP_MULTI_PER_SESSION_TARGET
/*!
 * Initialize intermediate composite resources for pre-display-processing layer compositing.
 * Creates a tiled atlas image, per-eye views, render pass, framebuffers,
 * pipeline, and descriptor resources.
 *
 * @param mc    The multi_compositor with per-session rendering already initialized
 * @param vk    The Vulkan bundle
 * @param width Single eye width
 * @param height Eye height
 * @param format Image format (should match swapchain format)
 * @return true on success
 */
static bool
init_composite_resources(struct multi_compositor *mc, struct vk_bundle *vk, uint32_t width, uint32_t height, VkFormat format)
{
	VkResult ret;

	if (mc->session_render.composite_initialized) {
		return true;
	}

	mc->session_render.composite_width = width;
	mc->session_render.composite_height = height;

	U_LOG_W("[composite] Initializing composite resources: %ux%u per eye, format=%d", width, height, format);

	// Create per-eye composite images (separate images for clean display processor input)
	// TRANSFER_SRC needed for potential vkCmdBlitImage operations.
	VkExtent2D eye_extent = {.width = width, .height = height};
	VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	                          VK_IMAGE_USAGE_SAMPLED_BIT |
	                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

	VkImageSubresourceRange eye_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = 1,
	    .baseArrayLayer = 0,
	    .layerCount = 1,
	};

	for (int eye = 0; eye < 2; eye++) {
		ret = vk_create_image_simple(vk, eye_extent, format, usage,
		                             &mc->session_render.composite_memories[eye],
		                             &mc->session_render.composite_images[eye]);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to create composite image %d: %d", eye, ret);
			goto err_images;
		}

		ret = vk_create_view(vk, mc->session_render.composite_images[eye],
		                     VK_IMAGE_VIEW_TYPE_2D, format, eye_range,
		                     &mc->session_render.composite_eye_views[eye]);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to create eye view %d: %d", eye, ret);
			goto err_images;
		}
	}

	// Create pre-blit local copies of shared projection images (Intel CCS workaround).
	// vkCmdBlitImage works for cross-device shared images on Intel Iris Xe; fragment
	// shader sampling does not. We blit shared images into these local copies, then
	// sample the local copies in the compositing render pass.
	{
		VkImageUsageFlags preblit_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

		for (int eye = 0; eye < 2; eye++) {
			ret = vk_create_image_simple(vk, eye_extent, format, preblit_usage,
			                             &mc->session_render.preblit_memories[eye],
			                             &mc->session_render.preblit_images[eye]);
			if (ret != VK_SUCCESS) {
				U_LOG_E("[composite] Failed to create preblit image %d: %d", eye, ret);
				goto err_images;
			}

			ret = vk_create_view(vk, mc->session_render.preblit_images[eye],
			                     VK_IMAGE_VIEW_TYPE_2D, format, eye_range,
			                     &mc->session_render.preblit_views[eye]);
			if (ret != VK_SUCCESS) {
				U_LOG_E("[composite] Failed to create preblit view %d: %d", eye, ret);
				goto err_images;
			}
		}
	}

	// Create render pass with LOAD_OP_CLEAR - projection layer is drawn first as fullscreen quad
	VkAttachmentDescription attachment = {
	    .format = format,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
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
	    .pAttachments = &attachment,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	};

	ret = vk->vkCreateRenderPass(vk->device, &rp_info, NULL,
	                             &mc->session_render.composite_render_pass);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[composite] Failed to create render pass: %d", ret);
		goto err_images;
	}

	// Create framebuffers - one per eye, each using its own image view
	for (int eye = 0; eye < 2; eye++) {
		VkImageView attachments[1] = {mc->session_render.composite_eye_views[eye]};
		VkFramebufferCreateInfo fb_info = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = mc->session_render.composite_render_pass,
		    .attachmentCount = 1,
		    .pAttachments = attachments,
		    .width = width,
		    .height = height,
		    .layers = 1,
		};
		ret = vk->vkCreateFramebuffer(vk->device, &fb_info, NULL,
		                              &mc->session_render.composite_framebuffers[eye]);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to create framebuffer %d: %d", eye, ret);
			goto err_framebuffers;
		}
	}

	// Create descriptor set layout (UBO + combined image sampler, same as render_resources)
	VkDescriptorSetLayoutBinding bindings[2] = {
	    {
	        .binding = 0, // UBO
	        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
	    },
	    {
	        .binding = 1, // Combined image sampler
	        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	        .descriptorCount = 1,
	        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
	    },
	};

	VkDescriptorSetLayoutCreateInfo dsl_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = 2,
	    .pBindings = bindings,
	};

	ret = vk->vkCreateDescriptorSetLayout(vk->device, &dsl_info, NULL,
	                                      &mc->session_render.composite_desc_layout);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[composite] Failed to create descriptor set layout: %d", ret);
		goto err_framebuffers;
	}

	// Create pipeline layout
	ret = vk_create_pipeline_layout(vk, mc->session_render.composite_desc_layout,
	                                &mc->session_render.composite_pipe_layout);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[composite] Failed to create pipeline layout: %d", ret);
		goto err_desc_layout;
	}

	// Load per-session shaders on demand (avoids invalid comp_compositor cast)
	if (!mc->session_render.shaders_loaded) {
		if (!render_shaders_load(&mc->session_render.shaders, vk)) {
			U_LOG_E("[composite] Failed to load shaders");
			goto err_pipe_layout;
		}
		mc->session_render.shaders_loaded = true;
	}

	// Create per-session pipeline cache on demand
	if (mc->session_render.pipeline_cache == VK_NULL_HANDLE) {
		ret = vk_create_pipeline_cache(vk, &mc->session_render.pipeline_cache);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to create pipeline cache: %d", ret);
			goto err_pipe_layout;
		}
	}

	// Build a pipeline compatible with our render pass
	// Triangle strip, no vertex input, dynamic viewport/scissor, alpha blending
	VkPipelineInputAssemblyStateCreateInfo ia = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
	    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
	};

	VkPipelineVertexInputStateCreateInfo vi = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};

	VkPipelineViewportStateCreateInfo vp = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	    .viewportCount = 1,
	    .scissorCount = 1,
	};

	VkPipelineRasterizationStateCreateInfo rs = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
	    .polygonMode = VK_POLYGON_MODE_FILL,
	    .cullMode = VK_CULL_MODE_NONE, // 2D compositing — no culling (shader Y-flip reverses winding)
	    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
	    .lineWidth = 1.0f,
	};

	VkPipelineMultisampleStateCreateInfo ms = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};

	// Porter-Duff "over" for both color and alpha so dst.a is preserved
	// through layered composition (see issue #225). The previous
	// (srcA=ONE_MINUS_SRC_ALPHA, dstA=ONE) was quadratic in src.a and
	// clobbered opaque destinations when a semi-transparent layer landed
	// on top — breaking compose-under-bg downstream.
	VkPipelineColorBlendAttachmentState blend_att = {
	    .blendEnable = VK_TRUE,
	    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
	                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
	    .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
	    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
	    .colorBlendOp = VK_BLEND_OP_ADD,
	    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
	    .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
	    .alphaBlendOp = VK_BLEND_OP_ADD,
	};

	VkPipelineColorBlendStateCreateInfo cb = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &blend_att,
	};

	VkPipelineDepthStencilStateCreateInfo ds = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
	};

	VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dyn = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
	    .dynamicStateCount = 2,
	    .pDynamicStates = dyn_states,
	};

	VkPipelineShaderStageCreateInfo stages[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	        .stage = VK_SHADER_STAGE_VERTEX_BIT,
	        .module = mc->session_render.shaders.layer_quad_vert,
	        .pName = "main",
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	        .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
	        .module = mc->session_render.shaders.layer_shared_frag,
	        .pName = "main",
	    },
	};

	VkGraphicsPipelineCreateInfo pipe_info = {
	    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
	    .stageCount = 2,
	    .pStages = stages,
	    .pVertexInputState = &vi,
	    .pInputAssemblyState = &ia,
	    .pViewportState = &vp,
	    .pRasterizationState = &rs,
	    .pMultisampleState = &ms,
	    .pDepthStencilState = &ds,
	    .pColorBlendState = &cb,
	    .pDynamicState = &dyn,
	    .layout = mc->session_render.composite_pipe_layout,
	    .renderPass = mc->session_render.composite_render_pass,
	    .subpass = 0,
	};

	ret = vk->vkCreateGraphicsPipelines(vk->device, mc->session_render.pipeline_cache, 1,
	                                    &pipe_info, NULL,
	                                    &mc->session_render.composite_pipeline);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[composite] Failed to create composite pipeline: %d", ret);
		goto err_pipe_layout;
	}

	// Create sampler
	ret = vk_create_sampler(vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
	                        &mc->session_render.composite_sampler);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[composite] Failed to create sampler: %d", ret);
		goto err_pipeline;
	}

	// Create descriptor pool (enough for XRT_MAX_LAYERS descriptors)
	struct vk_descriptor_pool_info pool_info = {
	    .uniform_per_descriptor_count = 1,
	    .sampler_per_descriptor_count = 1,
	    .descriptor_count = XRT_MAX_LAYERS,
	    .freeable = false,
	};
	ret = vk_create_descriptor_pool(vk, &pool_info,
	                                &mc->session_render.composite_desc_pool);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[composite] Failed to create descriptor pool: %d", ret);
		goto err_sampler;
	}

	// Pre-allocate descriptor sets
	for (uint32_t i = 0; i < XRT_MAX_LAYERS; i++) {
		ret = vk_create_descriptor_set(vk, mc->session_render.composite_desc_pool,
		                               mc->session_render.composite_desc_layout,
		                               &mc->session_render.composite_desc_sets[i]);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to create descriptor set %u: %d", i, ret);
			goto err_desc_pool;
		}
	}

	// Create persistent UBO buffer for window-space layer data
	// Size: per-eye quad UBO (post_transform + mvp = 80 bytes) × 2 eyes × XRT_MAX_LAYERS
	VkDeviceSize ubo_size = sizeof(struct xrt_normalized_rect) + sizeof(struct xrt_matrix_4x4);
	VkDeviceSize total_ubo_size = ubo_size * 2 * XRT_MAX_LAYERS;
	{
		VkBufferCreateInfo buf_ci = {
		    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		    .size = total_ubo_size,
		    .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
		};
		ret = vk->vkCreateBuffer(vk->device, &buf_ci, NULL, &mc->session_render.composite_ubo_buffer);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to create UBO buffer: %d", ret);
			goto err_desc_pool;
		}

		VkMemoryRequirements mem_reqs;
		vk->vkGetBufferMemoryRequirements(vk->device, mc->session_render.composite_ubo_buffer, &mem_reqs);

		VkPhysicalDeviceMemoryProperties mem_props;
		vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mem_props);
		uint32_t mem_type = 0;
		VkMemoryPropertyFlags desired = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
		                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		for (uint32_t mi = 0; mi < mem_props.memoryTypeCount; mi++) {
			if ((mem_reqs.memoryTypeBits & (1u << mi)) &&
			    (mem_props.memoryTypes[mi].propertyFlags & desired) == desired) {
				mem_type = mi;
				break;
			}
		}

		VkMemoryAllocateInfo alloc_ci = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		    .allocationSize = mem_reqs.size,
		    .memoryTypeIndex = mem_type,
		};
		ret = vk->vkAllocateMemory(vk->device, &alloc_ci, NULL, &mc->session_render.composite_ubo_memory);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to allocate UBO memory: %d", ret);
			vk->vkDestroyBuffer(vk->device, mc->session_render.composite_ubo_buffer, NULL);
			mc->session_render.composite_ubo_buffer = VK_NULL_HANDLE;
			goto err_desc_pool;
		}

		vk->vkBindBufferMemory(vk->device, mc->session_render.composite_ubo_buffer,
		                       mc->session_render.composite_ubo_memory, 0);

		ret = vk->vkMapMemory(vk->device, mc->session_render.composite_ubo_memory,
		                      0, total_ubo_size, 0, &mc->session_render.composite_ubo_mapped);
		if (ret != VK_SUCCESS) {
			U_LOG_E("[composite] Failed to map UBO memory: %d", ret);
			vk->vkDestroyBuffer(vk->device, mc->session_render.composite_ubo_buffer, NULL);
			vk->vkFreeMemory(vk->device, mc->session_render.composite_ubo_memory, NULL);
			mc->session_render.composite_ubo_buffer = VK_NULL_HANDLE;
			mc->session_render.composite_ubo_memory = VK_NULL_HANDLE;
			goto err_desc_pool;
		}
	}

	mc->session_render.composite_initialized = true;
	U_LOG_W("[composite] Composite resources initialized: %ux%u per eye", width, height);
	return true;

	// Error cleanup (reverse order)
err_desc_pool:
	vk->vkDestroyDescriptorPool(vk->device, mc->session_render.composite_desc_pool, NULL);
	mc->session_render.composite_desc_pool = VK_NULL_HANDLE;
err_sampler:
	vk->vkDestroySampler(vk->device, mc->session_render.composite_sampler, NULL);
	mc->session_render.composite_sampler = VK_NULL_HANDLE;
err_pipeline:
	vk->vkDestroyPipeline(vk->device, mc->session_render.composite_pipeline, NULL);
	mc->session_render.composite_pipeline = VK_NULL_HANDLE;
err_pipe_layout:
	vk->vkDestroyPipelineLayout(vk->device, mc->session_render.composite_pipe_layout, NULL);
	mc->session_render.composite_pipe_layout = VK_NULL_HANDLE;
err_desc_layout:
	vk->vkDestroyDescriptorSetLayout(vk->device, mc->session_render.composite_desc_layout, NULL);
	mc->session_render.composite_desc_layout = VK_NULL_HANDLE;
err_framebuffers:
	for (int i = 0; i < 2; i++) {
		if (mc->session_render.composite_framebuffers[i] != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, mc->session_render.composite_framebuffers[i], NULL);
			mc->session_render.composite_framebuffers[i] = VK_NULL_HANDLE;
		}
	}
	vk->vkDestroyRenderPass(vk->device, mc->session_render.composite_render_pass, NULL);
	mc->session_render.composite_render_pass = VK_NULL_HANDLE;
err_images:
	for (int i = 0; i < 2; i++) {
		if (mc->session_render.preblit_views[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, mc->session_render.preblit_views[i], NULL);
			mc->session_render.preblit_views[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.preblit_images[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImage(vk->device, mc->session_render.preblit_images[i], NULL);
			mc->session_render.preblit_images[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.preblit_memories[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, mc->session_render.preblit_memories[i], NULL);
			mc->session_render.preblit_memories[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.composite_eye_views[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, mc->session_render.composite_eye_views[i], NULL);
			mc->session_render.composite_eye_views[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.composite_images[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImage(vk->device, mc->session_render.composite_images[i], NULL);
			mc->session_render.composite_images[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.composite_memories[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, mc->session_render.composite_memories[i], NULL);
			mc->session_render.composite_memories[i] = VK_NULL_HANDLE;
		}
	}
	return false;
}

/*!
 * Destroy intermediate composite resources.
 */
static void
fini_composite_resources(struct multi_compositor *mc, struct vk_bundle *vk)
{
	if (!mc->session_render.composite_initialized) {
		return;
	}

	// Destroy UBO buffer and memory
	if (mc->session_render.composite_ubo_buffer != VK_NULL_HANDLE) {
		vk->vkDestroyBuffer(vk->device, mc->session_render.composite_ubo_buffer, NULL);
		mc->session_render.composite_ubo_buffer = VK_NULL_HANDLE;
	}
	if (mc->session_render.composite_ubo_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, mc->session_render.composite_ubo_memory, NULL);
		mc->session_render.composite_ubo_memory = VK_NULL_HANDLE;
	}
	mc->session_render.composite_ubo_mapped = NULL;

	vk->vkDestroyDescriptorPool(vk->device, mc->session_render.composite_desc_pool, NULL);
	mc->session_render.composite_desc_pool = VK_NULL_HANDLE;

	vk->vkDestroySampler(vk->device, mc->session_render.composite_sampler, NULL);
	mc->session_render.composite_sampler = VK_NULL_HANDLE;

	vk->vkDestroyPipeline(vk->device, mc->session_render.composite_pipeline, NULL);
	mc->session_render.composite_pipeline = VK_NULL_HANDLE;

	vk->vkDestroyPipelineLayout(vk->device, mc->session_render.composite_pipe_layout, NULL);
	mc->session_render.composite_pipe_layout = VK_NULL_HANDLE;

	vk->vkDestroyDescriptorSetLayout(vk->device, mc->session_render.composite_desc_layout, NULL);
	mc->session_render.composite_desc_layout = VK_NULL_HANDLE;

	for (int i = 0; i < 2; i++) {
		if (mc->session_render.composite_framebuffers[i] != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, mc->session_render.composite_framebuffers[i], NULL);
			mc->session_render.composite_framebuffers[i] = VK_NULL_HANDLE;
		}
	}

	vk->vkDestroyRenderPass(vk->device, mc->session_render.composite_render_pass, NULL);
	mc->session_render.composite_render_pass = VK_NULL_HANDLE;

	for (int i = 0; i < 2; i++) {
		if (mc->session_render.preblit_views[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, mc->session_render.preblit_views[i], NULL);
			mc->session_render.preblit_views[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.preblit_images[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImage(vk->device, mc->session_render.preblit_images[i], NULL);
			mc->session_render.preblit_images[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.preblit_memories[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, mc->session_render.preblit_memories[i], NULL);
			mc->session_render.preblit_memories[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.composite_eye_views[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, mc->session_render.composite_eye_views[i], NULL);
			mc->session_render.composite_eye_views[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.composite_images[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImage(vk->device, mc->session_render.composite_images[i], NULL);
			mc->session_render.composite_images[i] = VK_NULL_HANDLE;
		}
		if (mc->session_render.composite_memories[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, mc->session_render.composite_memories[i], NULL);
			mc->session_render.composite_memories[i] = VK_NULL_HANDLE;
		}
	}

	// Destroy per-session shaders and pipeline cache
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

/*!
 * Check if any window-space layers exist in the delivered frame.
 */
static bool
has_window_space_layers(struct multi_compositor *mc)
{
	for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
		if (mc->delivered.layers[i].data.type == XRT_LAYER_WINDOW_SPACE) {
			return true;
		}
	}
	return false;
}

/*!
 * Composite all layers (projection + window-space) into the intermediate atlas
 * targets before display processing. This is the pre-display-processing compositing step.
 *
 * Intel CCS workaround (Intel Iris Xe / Gen12 iGPU):
 * On Intel, fragment shader sampling of cross-device shared images produces a
 * black right eye due to CCS (Color Control Surface) metadata not being resolved.
 * Fix: pre-blit shared projection images into compositor-owned local copies via
 * vkCmdBlitImage (which works on Intel), then sample the local copies in the
 * compositing render pass. This avoids shader reads of cross-device images entirely.
 * Cost: 2 extra same-size blits per frame (~microseconds on modern GPUs).
 * On NVIDIA this is a harmless no-op — NVIDIA does not use CCS compression.
 *
 * @param mc  The multi_compositor
 * @param vk  The Vulkan bundle
 * @param cmd The command buffer to record into
 * @param out_left_view  Output: left eye view of composited result
 * @param out_right_view Output: right eye view of composited result
 * @return true if compositing was performed
 */
static bool
composite_layers_to_intermediate(struct multi_compositor *mc,
                                 struct vk_bundle *vk,
                                 VkCommandBuffer cmd,
                                 VkImageView *out_left_view,
                                 VkImageView *out_right_view)
{
	// Find the projection (or zone-3D) layer first. Zone-3D carries an
	// embedded projection (XR_DXR_display_zones, #568) and composites the
	// same way; only the window-space layer path reaches here today.
	struct multi_layer_entry *proj_layer = NULL;
	for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
		enum xrt_layer_type type = mc->delivered.layers[i].data.type;
		if (type == XRT_LAYER_PROJECTION || type == XRT_LAYER_PROJECTION_DEPTH ||
		    type == XRT_LAYER_ZONE_3D) {
			proj_layer = &mc->delivered.layers[i];
			break;
		}
	}

	if (proj_layer == NULL) {
		U_LOG_W("[composite] No projection layer found");
		return false;
	}

	// Get projection layer image info
	int imgW = 0, imgH = 0;
	VkFormat imgFmt = VK_FORMAT_UNDEFINED;
	VkImageView leftProjView = VK_NULL_HANDLE, rightProjView = VK_NULL_HANDLE;
	VkImage leftProjImage = VK_NULL_HANDLE, rightProjImage = VK_NULL_HANDLE;
	uint32_t leftProjArray = 0, rightProjArray = 0;

	if (!get_session_layer_view(proj_layer, 0, &imgW, &imgH, &imgFmt, &leftProjView, &leftProjImage,
	                            &leftProjArray)) {
		U_LOG_W("[composite] Could not extract left projection view");
		return false;
	}

	// Mono mode (viewCount=1): duplicate left view for right eye so the
	// compositing pipeline can run unchanged.  The right composite output
	// is identical to the left and is simply discarded by the caller.
	bool mono_composite = (proj_layer->data.view_count < 2);
	if (mono_composite) {
		rightProjView = leftProjView;
		rightProjImage = leftProjImage;
		rightProjArray = leftProjArray;
	} else if (!get_session_layer_view(proj_layer, 1, &imgW, &imgH, &imgFmt, &rightProjView,
	                                    &rightProjImage, &rightProjArray)) {
		U_LOG_W("[composite] Could not extract right projection view");
		return false;
	}

	// Recreate composite resources if projection size changed (window resize)
	if (mc->session_render.composite_initialized &&
	    ((uint32_t)imgW != mc->session_render.composite_width ||
	     (uint32_t)imgH != mc->session_render.composite_height)) {
		U_LOG_W("[composite] Projection size changed %ux%u -> %ux%u, recreating",
		        mc->session_render.composite_width, mc->session_render.composite_height,
		        (uint32_t)imgW, (uint32_t)imgH);
		fini_composite_resources(mc, vk);
	}

	// Lazily init composite resources if needed
	if (!mc->session_render.composite_initialized) {
		if (!init_composite_resources(mc, vk, (uint32_t)imgW, (uint32_t)imgH, imgFmt)) {
			return false;
		}
	}

	uint32_t cw = mc->session_render.composite_width;
	uint32_t ch = mc->session_render.composite_height;

	// Step 1: Transition both composite images UNDEFINED → COLOR_ATTACHMENT
	// (compositor-owned images, safe to transition; LOAD_OP_CLEAR will initialize them)
	VkImageMemoryBarrier barriers_to_attach[2];
	for (int eye = 0; eye < 2; eye++) {
		barriers_to_attach[eye] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .image = mc->session_render.composite_images[eye],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
	}
	vk->vkCmdPipelineBarrier(cmd,
	                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         0, 0, NULL, 0, NULL, 2, barriers_to_attach);

	// Pre-blit shared projection images into compositor-owned local copies (Intel CCS workaround).
	// On Intel Iris Xe (Gen12), fragment shader sampling of cross-device shared images produces
	// a black right eye due to CCS (Color Control Surface) metadata not being resolved for shader
	// reads. vkCmdBlitImage (transfer read) works correctly on Intel, so we blit shared images
	// into local preblit copies, then sample those in the compositing render pass.
	// On NVIDIA this is a harmless extra copy (~microseconds for same-size same-format blit).

	{
		VkImage shared_imgs[2] = {leftProjImage, rightProjImage};
		uint32_t shared_layers[2] = {leftProjArray, rightProjArray};
		bool same_source = (shared_imgs[0] == shared_imgs[1] &&
		                    shared_layers[0] == shared_layers[1]);

		// Per-eye source offsets for single-swapchain SBS apps.
		// Mono mode: right eye duplicates left eye offsets.
		int src_off_x[2], src_off_y[2];
		src_off_x[0] = proj_layer->data.proj.v[0].sub.rect.offset.w;
		src_off_y[0] = proj_layer->data.proj.v[0].sub.rect.offset.h;
		src_off_x[1] = mono_composite ? src_off_x[0] : proj_layer->data.proj.v[1].sub.rect.offset.w;
		src_off_y[1] = mono_composite ? src_off_y[0] : proj_layer->data.proj.v[1].sub.rect.offset.h;

		// Pre-barriers: shared images GENERAL->TRANSFER_SRC, preblit UNDEFINED->TRANSFER_DST
		// Deduplicate source barrier when both eyes share the same image.
		VkImageMemoryBarrier pre[4];
		uint32_t pre_count = 0;
		pre[pre_count++] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		    .image = shared_imgs[0],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, shared_layers[0], 1},
		};
		if (!same_source) {
			pre[pre_count++] = (VkImageMemoryBarrier){
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = 0,
			    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
			    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
			    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			    .image = shared_imgs[1],
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, shared_layers[1], 1},
			};
		}
		pre[pre_count++] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .image = mc->session_render.preblit_images[0],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		pre[pre_count++] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .image = mc->session_render.preblit_images[1],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
		                         pre_count, pre);

		// Blit shared images into preblit copies with per-eye source offsets
		for (int eye = 0; eye < 2; eye++) {
			VkImageBlit region = {
			    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, shared_layers[eye], 1},
			    .srcOffsets = {{src_off_x[eye], src_off_y[eye], 0},
			                  {src_off_x[eye] + (int32_t)cw, src_off_y[eye] + (int32_t)ch, 1}},
			    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
			    .dstOffsets = {{0, 0, 0}, {(int32_t)cw, (int32_t)ch, 1}},
			};
			vk->vkCmdBlitImage(cmd, shared_imgs[eye], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			                   mc->session_render.preblit_images[eye],
			                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
			                   VK_FILTER_NEAREST);
		}

		// Post-barriers: shared images TRANSFER_SRC->GENERAL (restore for next frame),
		// preblit TRANSFER_DST->SHADER_READ_ONLY (ready for sampling in render pass)
		// Deduplicate source barrier when both eyes share the same image.
		VkImageMemoryBarrier post[4];
		uint32_t post_count = 0;
		post[post_count++] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		    .dstAccessMask = 0,
		    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
		    .image = shared_imgs[0],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, shared_layers[0], 1},
		};
		if (!same_source) {
			post[post_count++] = (VkImageMemoryBarrier){
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
			    .dstAccessMask = 0,
			    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
			    .image = shared_imgs[1],
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, shared_layers[1], 1},
			};
		}
		post[post_count++] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .image = mc->session_render.preblit_images[0],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		post[post_count++] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .image = mc->session_render.preblit_images[1],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
		                         0, 0, NULL, 0, NULL, post_count, post);
	}

	// UBO stride for sub-allocation from the persistent UBO buffer
	VkDeviceSize ubo_stride = sizeof(struct xrt_normalized_rect) + sizeof(struct xrt_matrix_4x4);

	// Projection layer image views: use preblit copies (compositor-owned, safe for shader sampling)
	VkImageView proj_views[2] = {
	    mc->session_render.preblit_views[0],
	    mc->session_render.preblit_views[1],
	};

	// Step 2: For each eye — begin render pass, draw projection quad, draw overlays, end render pass.
	// Preblit copies are in SHADER_READ_ONLY_OPTIMAL (transitioned above).
	//
	// Descriptor set allocation: ds[0]=eye0 projection, ds[1]=eye1 projection,
	// ds[2..N]=overlay draws (unique per eye×overlay to avoid aliasing, since
	// vkUpdateDescriptorSets is immediate and GPU reads final host state).
	uint32_t ws_desc_index = 2; // overlays start after both projection descriptor sets
	for (int eye = 0; eye < 2; eye++) {
		// --- Projection layer: fullscreen opaque quad (descriptor set 0) ---
		{
			// Fullscreen MVP: scale the [-0.5, 0.5] unit quad to [-1, 1] NDC
			struct xrt_matrix_4x4 mvp;
			// clang-format off
			mvp.v[0]  = 2.0f; mvp.v[1]  = 0.0f; mvp.v[2]  = 0.0f; mvp.v[3]  = 0.0f;
			mvp.v[4]  = 0.0f; mvp.v[5]  = -2.0f; mvp.v[6]  = 0.0f; mvp.v[7]  = 0.0f;
			mvp.v[8]  = 0.0f; mvp.v[9]  = 0.0f; mvp.v[10] = 1.0f; mvp.v[11] = 0.0f;
			mvp.v[12] = 0.0f; mvp.v[13] = 0.0f; mvp.v[14] = 0.5f; mvp.v[15] = 1.0f;
			// clang-format on

			struct
			{
				struct xrt_normalized_rect post_transform;
				struct xrt_matrix_4x4 mvp;
			} ubo_data;

			// UV post_transform: identity {0,0,1,1} because the preblit
			// images already contain the correctly cropped per-eye content.
			// The original norm_rect maps into the full SBS swapchain UV
			// space, but the preblit step (above) extracted each eye's
			// sub-region into a full-extent local image. Using norm_rect
			// here would double-crop (e.g. sampling only UVs [0,0.5] of
			// an already-cropped 960px image → showing only 480px).
			ubo_data.post_transform.x = 0.0f;
			ubo_data.post_transform.y = 0.0f;
			ubo_data.post_transform.w = 1.0f;
			ubo_data.post_transform.h = 1.0f;
			if (proj_layer->data.flip_y) {
				// GL textures are Y-flipped: remap UV y from [0,1]→[1,0]
				// to flip the preblit content. Same pattern as overlay layers.
				ubo_data.post_transform.y += ubo_data.post_transform.h;
				ubo_data.post_transform.h = -ubo_data.post_transform.h;
			}
			ubo_data.mvp = mvp;

			// Write UBO data — projection uses first slot per eye
			uint32_t ubo_index = eye;
			VkDeviceSize ubo_offset = ubo_index * ubo_stride;
			memcpy((uint8_t *)mc->session_render.composite_ubo_mapped + ubo_offset,
			       &ubo_data, sizeof(ubo_data));

			// Update descriptor set for this eye with projection image
			VkDescriptorSet ds_set = mc->session_render.composite_desc_sets[eye];

			VkDescriptorBufferInfo buf_desc = {
			    .buffer = mc->session_render.composite_ubo_buffer,
			    .offset = ubo_offset,
			    .range = sizeof(ubo_data),
			};

			VkDescriptorImageInfo img_desc = {
			    .sampler = mc->session_render.composite_sampler,
			    .imageView = proj_views[eye],
			    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			};

			VkWriteDescriptorSet writes[2] = {
			    {
			        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			        .dstSet = ds_set,
			        .dstBinding = 0,
			        .descriptorCount = 1,
			        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			        .pBufferInfo = &buf_desc,
			    },
			    {
			        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			        .dstSet = ds_set,
			        .dstBinding = 1,
			        .descriptorCount = 1,
			        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			        .pImageInfo = &img_desc,
			    },
			};
			vk->vkUpdateDescriptorSets(vk->device, 2, writes, 0, NULL);
		}

		// Begin render pass (LOAD_OP_CLEAR clears to transparent black)
		VkClearValue clear_value = {.color = {{0.0f, 0.0f, 0.0f, 0.0f}}};
		VkRenderPassBeginInfo rp_begin = {
		    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		    .renderPass = mc->session_render.composite_render_pass,
		    .framebuffer = mc->session_render.composite_framebuffers[eye],
		    .renderArea = {
		        .offset = {0, 0},
		        .extent = {cw, ch},
		    },
		    .clearValueCount = 1,
		    .pClearValues = &clear_value,
		};
		vk->vkCmdBeginRenderPass(cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

		// Set viewport and scissor
		VkViewport eye_viewport = {
		    .x = 0.0f,
		    .y = 0.0f,
		    .width = (float)cw,
		    .height = (float)ch,
		    .minDepth = 0.0f,
		    .maxDepth = 1.0f,
		};
		vk->vkCmdSetViewport(cmd, 0, 1, &eye_viewport);

		VkRect2D scissor = {
		    .offset = {0, 0},
		    .extent = {cw, ch},
		};
		vk->vkCmdSetScissor(cmd, 0, 1, &scissor);

		// Draw projection as fullscreen opaque quad
		VkDescriptorSet proj_ds = mc->session_render.composite_desc_sets[eye];
		vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		                      mc->session_render.composite_pipeline);
		vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		                            mc->session_render.composite_pipe_layout,
		                            0, 1, &proj_ds, 0, NULL);
		vk->vkCmdDraw(cmd, 4, 1, 0, 0);

		// --- Overlay layers: alpha-blended quads (descriptor sets 2+) ---
		for (uint32_t li = 0; li < mc->delivered.layer_count; li++) {
			struct multi_layer_entry *layer = &mc->delivered.layers[li];
			if (layer->data.type != XRT_LAYER_WINDOW_SPACE) {
				continue;
			}
			if (ws_desc_index >= XRT_MAX_LAYERS) {
				break;
			}

			const struct xrt_layer_window_space_data *ws = &layer->data.window_space;
			struct xrt_swapchain *xsc = layer->xscs[0];
			if (xsc == NULL) {
				continue;
			}

			struct comp_swapchain *sc = comp_swapchain(xsc);
			uint32_t img_idx = ws->sub.image_index;
			const struct comp_swapchain_image *ws_image = &sc->images[img_idx];
			VkImageView ws_view = get_image_view(ws_image, layer->data.flags, ws->sub.array_index);
			if (ws_view == VK_NULL_HANDLE) {
				continue;
			}

			// Compute per-eye disparity offset
			float half_disp = ws->disparity / 2.0f;
			float eye_shift = (eye == 0) ? -half_disp : half_disp;

			// Window-space fractional coords → Vulkan NDC [-1, 1]
			// Vulkan NDC: Y=-1 is top, Y=+1 is bottom.
			// Shader flips Y (pos.y = -pos.y), so ndc_sy must be negative
			// to map shader top (+0.5) to Vulkan top (NDC -1).
			float frac_cx = ws->x + ws->width / 2.0f + eye_shift;
			float frac_cy = ws->y + ws->height / 2.0f;
			float ndc_cx = frac_cx * 2.0f - 1.0f;
			float ndc_cy = frac_cy * 2.0f - 1.0f;
			float ndc_sx = ws->width * 2.0f;
			float ndc_sy = -(ws->height * 2.0f);

			// Build orthographic MVP (quad vert shader uses [-0.5, 0.5] unit quad)
			struct xrt_matrix_4x4 mvp;
			// clang-format off
			mvp.v[0]  = ndc_sx; mvp.v[1]  = 0.0f;   mvp.v[2]  = 0.0f; mvp.v[3]  = 0.0f;
			mvp.v[4]  = 0.0f;   mvp.v[5]  = ndc_sy;  mvp.v[6]  = 0.0f; mvp.v[7]  = 0.0f;
			mvp.v[8]  = 0.0f;   mvp.v[9]  = 0.0f;   mvp.v[10] = 1.0f; mvp.v[11] = 0.0f;
			mvp.v[12] = ndc_cx; mvp.v[13] = ndc_cy;  mvp.v[14] = 0.5f; mvp.v[15] = 1.0f;
			// clang-format on

			struct
			{
				struct xrt_normalized_rect post_transform;
				struct xrt_matrix_4x4 mvp;
			} ubo_data;

			ubo_data.post_transform.x = ws->sub.norm_rect.x;
			ubo_data.post_transform.y = ws->sub.norm_rect.y;
			ubo_data.post_transform.w = ws->sub.norm_rect.w;
			ubo_data.post_transform.h = ws->sub.norm_rect.h;

			if (layer->data.flip_y) {
				ubo_data.post_transform.y += ubo_data.post_transform.h;
				ubo_data.post_transform.h = -ubo_data.post_transform.h;
			}

			ubo_data.mvp = mvp;

			// Write UBO data — each draw has a unique UBO slot matching its descriptor set index
			uint32_t ubo_index = ws_desc_index;
			VkDeviceSize ubo_offset = ubo_index * ubo_stride;
			memcpy((uint8_t *)mc->session_render.composite_ubo_mapped + ubo_offset,
			       &ubo_data, sizeof(ubo_data));

			// Update descriptor set
			VkDescriptorSet ds_set = mc->session_render.composite_desc_sets[ws_desc_index];

			VkDescriptorBufferInfo buf_desc = {
			    .buffer = mc->session_render.composite_ubo_buffer,
			    .offset = ubo_offset,
			    .range = sizeof(ubo_data),
			};

			VkDescriptorImageInfo img_desc = {
			    .sampler = mc->session_render.composite_sampler,
			    .imageView = ws_view,
			    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, // Overlay shared images stay in GENERAL
			};

			VkWriteDescriptorSet writes[2] = {
			    {
			        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			        .dstSet = ds_set,
			        .dstBinding = 0,
			        .descriptorCount = 1,
			        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			        .pBufferInfo = &buf_desc,
			    },
			    {
			        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			        .dstSet = ds_set,
			        .dstBinding = 1,
			        .descriptorCount = 1,
			        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			        .pImageInfo = &img_desc,
			    },
			};
			vk->vkUpdateDescriptorSets(vk->device, 2, writes, 0, NULL);

			// Draw overlay quad (pipeline already bound)
			vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			                            mc->session_render.composite_pipe_layout,
			                            0, 1, &ds_set, 0, NULL);
			vk->vkCmdDraw(cmd, 4, 1, 0, 0);

			ws_desc_index++;
		}

		vk->vkCmdEndRenderPass(cmd);
	}

	// Step 3: Transition both composite images to SHADER_READ_ONLY for weaver input
	VkImageMemoryBarrier barriers_to_read[2];
	for (int eye = 0; eye < 2; eye++) {
		barriers_to_read[eye] = (VkImageMemoryBarrier){
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .image = mc->session_render.composite_images[eye],
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
	}
	vk->vkCmdPipelineBarrier(cmd,
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	                         0, 0, NULL, 0, NULL, 2, barriers_to_read);

	// Output the per-eye views
	*out_left_view = mc->session_render.composite_eye_views[0];
	*out_right_view = mc->session_render.composite_eye_views[1];

	return true;
}

/*!
 * Recreate the per-session swapchain after a window resize.
 * Waits for all GPU work, recreates swapchain images, destroys old framebuffers,
 * creates new framebuffers, and reallocates command buffers/fences if image count changed.
 *
 * @param mc The multi_compositor with per-session rendering
 * @param vk The Vulkan bundle
 */
static bool
recreate_session_swapchain(struct multi_compositor *mc, struct vk_bundle *vk)
{
	struct comp_target *ct = mc->session_render.target;
	if (ct == NULL) {
		return false;
	}

	U_LOG_W("[per-session] Recreating swapchain (window resized)...");

	// 1. Wait for ALL pending GPU work to complete — bounded (#1007). Every
	// per-buffer fence (they are created signalled, so idle ones return at
	// once) in ONE wait-all; on expiry, leave the old swapchain untouched,
	// keep the recreate flagged and skip this frame — never park the main
	// loop (and with it every other client) on one client's GPU work.
	uint32_t live = 0;
	VkFence wait_set[16];
	for (uint32_t i = 0; i < mc->session_render.buffer_count && live < ARRAY_SIZE(wait_set); i++) {
		if (mc->session_render.fences[i] != VK_NULL_HANDLE) {
			wait_set[live++] = mc->session_render.fences[i];
		}
	}
	VkResult wret =
	    multi_wait_fences_bounded(vk, live, wait_set, MULTI_FENCE_DEADLINE_NS, "per-session recreate (fences)");
	if (wret == VK_TIMEOUT) {
		U_LOG_W("[per-session] recreate deferred: GPU work still in flight after %d ms (#1007)",
		        (int)(MULTI_FENCE_DEADLINE_NS / U_TIME_1MS_IN_NS));
		mc->session_render.swapchain_needs_recreate = true;
		return false;
	}
	mc->session_render.fenced_buffer = -1;

	// Fences only cover render work; a present (vkQueuePresentKHR) can still be in
	// flight holding a BufferQueue slot. Drain the queue so destroying the old
	// swapchain releases every buffer back to the queue — otherwise the new
	// swapchain's first vkAcquireNextImageKHR can block forever on Android
	// (#510). Was vkDeviceWaitIdle; now a bounded fence on an empty submit to
	// the same queue (#1007) — the presents went to the main queue, so the
	// fence orders after them.
	wret = multi_drain_main_queue_bounded(vk, MULTI_FENCE_DEADLINE_NS, "per-session recreate (queue)");
	if (wret == VK_TIMEOUT) {
		mc->session_render.swapchain_needs_recreate = true;
		return false;
	}

	uint32_t old_image_count = mc->session_render.buffer_count;

	// 2. Recreate swapchain images (queries new surface extent internally).
	// Request the SAME format the target already settled on at init
	// (ct->format) rather than a hardcoded one: the per-session render pass +
	// framebuffers were built for that format, and a resize/rotation must not
	// change it. Hardcoding VK_FORMAT_B8G8R8A8_SRGB broke live rotation on
	// Android (#510) — that surface only exposes R8G8B8A8_*, so the init's
	// 4-format fallback (null_compositor.c) picks R8G8B8A8_UNORM, but the
	// recreate then failed find_surface_format → VK_ERROR_INITIALIZATION_FAILED
	// → every acquire failed → compositor froze on the last frame. Fall back to
	// the init's preferred only if the target has no format yet (never on the
	// recreate path, but keeps the request well-formed).
	VkFormat keep_format = (ct->format != VK_FORMAT_UNDEFINED) ? ct->format : VK_FORMAT_B8G8R8A8_SRGB;
	struct comp_target_create_images_info info = {
	    .image_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	    .format_count = 1,
	    .formats = {keep_format},
	    .extent = {ct->width, ct->height}, // Will be overridden by surface caps
	    .color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
	    .present_mode = VK_PRESENT_MODE_FIFO_KHR,
	};
	comp_target_create_images(ct, &info);

	if (!comp_target_has_images(ct)) {
		U_LOG_E("[per-session] Failed to recreate swapchain images");
		mc->session_render.swapchain_needs_recreate = false;
		return false;
	}

	uint32_t new_image_count = ct->image_count;

	// 3. Destroy old framebuffers
	if (mc->session_render.framebuffers != NULL) {
		for (uint32_t i = 0; i < old_image_count; i++) {
			if (mc->session_render.framebuffers[i] != VK_NULL_HANDLE) {
				vk->vkDestroyFramebuffer(vk->device, mc->session_render.framebuffers[i], NULL);
			}
		}
	}

	// 4. Handle image_count change - reallocate arrays if needed
	if (new_image_count != old_image_count) {
		U_LOG_W("[per-session] Image count changed: %u -> %u", old_image_count, new_image_count);

		// Free old command buffers from the pool
		vk->vkFreeCommandBuffers(vk->device, mc->session_render.cmd_pool,
		                         old_image_count, mc->session_render.cmd_buffers);

		// Destroy old fences
		for (uint32_t i = 0; i < old_image_count; i++) {
			if (mc->session_render.fences[i] != VK_NULL_HANDLE) {
				vk->vkDestroyFence(vk->device, mc->session_render.fences[i], NULL);
			}
		}

		// Reallocate arrays
		free(mc->session_render.cmd_buffers);
		free(mc->session_render.fences);
		free(mc->session_render.framebuffers);

		mc->session_render.cmd_buffers = U_TYPED_ARRAY_CALLOC(VkCommandBuffer, new_image_count);
		mc->session_render.fences = U_TYPED_ARRAY_CALLOC(VkFence, new_image_count);
		mc->session_render.framebuffers = U_TYPED_ARRAY_CALLOC(VkFramebuffer, new_image_count);

		if (!mc->session_render.cmd_buffers || !mc->session_render.fences || !mc->session_render.framebuffers) {
			U_LOG_E("[per-session] Failed to allocate new arrays after resize");
			mc->session_render.swapchain_needs_recreate = false;
			return false;
		}

		// Allocate new command buffers
		VkCommandBufferAllocateInfo cb_alloc = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .commandPool = mc->session_render.cmd_pool,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = new_image_count,
		};
		VkResult vk_ret = vk->vkAllocateCommandBuffers(vk->device, &cb_alloc, mc->session_render.cmd_buffers);
		if (vk_ret != VK_SUCCESS) {
			U_LOG_E("[per-session] Failed to allocate new command buffers: %s", vk_result_string(vk_ret));
			mc->session_render.swapchain_needs_recreate = false;
			return false;
		}

		// Create new fences (signaled)
		VkFenceCreateInfo fence_info = {
		    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
		    .flags = VK_FENCE_CREATE_SIGNALED_BIT,
		};
		for (uint32_t i = 0; i < new_image_count; i++) {
			vk_ret = vk->vkCreateFence(vk->device, &fence_info, NULL, &mc->session_render.fences[i]);
			if (vk_ret != VK_SUCCESS) {
				U_LOG_E("[per-session] Failed to create fence %u: %s", i, vk_result_string(vk_ret));
			}
		}
	} else {
		// Same image count - just reallocate framebuffer array for new images
		free(mc->session_render.framebuffers);
		mc->session_render.framebuffers = U_TYPED_ARRAY_CALLOC(VkFramebuffer, new_image_count);
	}

	// 5. Create new framebuffers bound to new swapchain images
	if (mc->session_render.framebuffers != NULL && mc->session_render.render_pass != VK_NULL_HANDLE) {
		for (uint32_t i = 0; i < new_image_count; i++) {
			VkFramebufferCreateInfo fb_info = {
			    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			    .renderPass = mc->session_render.render_pass,
			    .attachmentCount = 1,
			    .pAttachments = &ct->images[i].view,
			    .width = ct->width,
			    .height = ct->height,
			    .layers = 1,
			};
			VkResult vk_ret = vk->vkCreateFramebuffer(vk->device, &fb_info, NULL,
			                                           &mc->session_render.framebuffers[i]);
			if (vk_ret != VK_SUCCESS) {
				U_LOG_E("[per-session] Failed to create framebuffer %u: %s", i, vk_result_string(vk_ret));
				mc->session_render.framebuffers[i] = VK_NULL_HANDLE;
			}
		}
	}

	// 6. Update state
	mc->session_render.buffer_count = new_image_count;
	mc->session_render.fenced_buffer = -1;
	mc->session_render.swapchain_needs_recreate = false;

	U_LOG_W("[per-session] Swapchain recreated: %ux%u, %u images", ct->width, ct->height, new_image_count);
	return true;
}


/*!
 * Ensure the atlas intermediate image exists for display processors
 * that prefer packed atlas input. Creates a single image at
 * (tile_columns * per_eye_width x tile_rows * height) so all views can be
 * blitted into a tiled atlas before passing to the display processor.
 * Reuses the flip_sbs_* fields in session_render.
 * Recreates if size or format changed.
 */
static bool
ensure_session_atlas_image(struct multi_compositor *mc, struct vk_bundle *vk, int per_eye_width, int height,
                         uint32_t tile_columns, uint32_t tile_rows, VkFormat format)
{
	// Cache on the ATLAS dimensions, not the per-tile dims: different grids can
	// share a per-tile size but need a different atlas (e.g. Anaglyph 2x1 →
	// 2*W x H vs Cropped SBS 1x2 → W x 2*H, both per-tile WxH). Keying on per-tile
	// W/H alone kept the stale atlas across such a mode switch → mistiled output
	// after cycling V (#48).
	uint32_t atlas_width = tile_columns * (uint32_t)per_eye_width;
	uint32_t atlas_height = tile_rows * (uint32_t)height;
	if (mc->session_render.flip_initialized && mc->session_render.flip_width == (int)atlas_width &&
	    mc->session_render.flip_height == (int)atlas_height && mc->session_render.flip_format == format) {
		return true;
	}

	// Destroy old if resizing
	if (mc->session_render.flip_initialized) {
		if (mc->session_render.flip_sbs_view != VK_NULL_HANDLE)
			vk->vkDestroyImageView(vk->device, mc->session_render.flip_sbs_view, NULL);
		if (mc->session_render.flip_sbs_image != VK_NULL_HANDLE)
			vk->vkDestroyImage(vk->device, mc->session_render.flip_sbs_image, NULL);
		if (mc->session_render.flip_sbs_memory != VK_NULL_HANDLE)
			vk->vkFreeMemory(vk->device, mc->session_render.flip_sbs_memory, NULL);
		mc->session_render.flip_initialized = false;
	}

	VkExtent2D extent = {atlas_width, atlas_height};
	VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};

	VkResult ret = vk_create_image_simple(vk, extent, format, usage,
	                                      &mc->session_render.flip_sbs_memory,
	                                      &mc->session_render.flip_sbs_image);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to create atlas image: %s", vk_result_string(ret));
		return false;
	}

	ret = vk_create_view(vk, mc->session_render.flip_sbs_image, VK_IMAGE_VIEW_TYPE_2D, format, range,
	                     &mc->session_render.flip_sbs_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to create atlas view: %s", vk_result_string(ret));
		return false;
	}

	mc->session_render.flip_width = (int)atlas_width;
	mc->session_render.flip_height = (int)atlas_height;
	mc->session_render.flip_format = format;
	mc->session_render.flip_initialized = true;

	U_LOG_W("[per-session] Created atlas image: %ux%u (per-eye %dx%d, tiles %ux%u) format=%d",
	        atlas_width, atlas_height, per_eye_width, height, tile_columns, tile_rows, format);
	return true;
}

/*!
 * Initialize Vulkan GPU resources for the HUD overlay (image + staging buffer).
 * Called lazily on first HUD render.
 */
static bool
session_render_hud_init_gpu(struct multi_compositor *mc, struct vk_bundle *vk)
{
	if (mc->session_render.hud_gpu_initialized) {
		return true;
	}

	uint32_t hud_w = u_hud_get_width(mc->session_render.hud);
	uint32_t hud_h = u_hud_get_height(mc->session_render.hud);
	uint32_t pixel_size = hud_w * hud_h * 4;
	VkResult ret;

	// Create HUD image (TRANSFER_DST for upload, SAMPLED for blend pipeline)
	VkImageCreateInfo image_info = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_R8G8B8A8_UNORM,
	    .extent = {hud_w, hud_h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	ret = vk->vkCreateImage(vk->device, &image_info, NULL, &mc->session_render.hud_image);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[HUD] Failed to create image: %s", vk_result_string(ret));
		return false;
	}

	// Allocate image memory
	VkMemoryRequirements mem_reqs;
	vk->vkGetImageMemoryRequirements(vk->device, mc->session_render.hud_image, &mem_reqs);

	VkMemoryAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = mem_reqs.size,
	};
	if (!vk_get_memory_type(vk, mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
	                        &alloc_info.memoryTypeIndex)) {
		U_LOG_E("[HUD] Failed to find device-local memory type");
		vk->vkDestroyImage(vk->device, mc->session_render.hud_image, NULL);
		mc->session_render.hud_image = VK_NULL_HANDLE;
		return false;
	}

	ret = vk->vkAllocateMemory(vk->device, &alloc_info, NULL, &mc->session_render.hud_memory);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[HUD] Failed to allocate image memory");
		vk->vkDestroyImage(vk->device, mc->session_render.hud_image, NULL);
		mc->session_render.hud_image = VK_NULL_HANDLE;
		return false;
	}
	vk->vkBindImageMemory(vk->device, mc->session_render.hud_image, mc->session_render.hud_memory, 0);

	// Create staging buffer
	VkBufferCreateInfo buf_info = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = pixel_size,
	    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
	};
	ret = vk->vkCreateBuffer(vk->device, &buf_info, NULL, &mc->session_render.hud_staging_buffer);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[HUD] Failed to create staging buffer");
		return false;
	}

	VkMemoryRequirements buf_reqs;
	vk->vkGetBufferMemoryRequirements(vk->device, mc->session_render.hud_staging_buffer, &buf_reqs);

	VkMemoryAllocateInfo buf_alloc = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = buf_reqs.size,
	};
	if (!vk_get_memory_type(vk, buf_reqs.memoryTypeBits,
	                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	                        &buf_alloc.memoryTypeIndex)) {
		U_LOG_E("[HUD] Failed to find host-visible memory type");
		return false;
	}

	ret = vk->vkAllocateMemory(vk->device, &buf_alloc, NULL, &mc->session_render.hud_staging_memory);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[HUD] Failed to allocate staging memory");
		return false;
	}
	vk->vkBindBufferMemory(vk->device, mc->session_render.hud_staging_buffer,
	                       mc->session_render.hud_staging_memory, 0);

	// Persistently map staging buffer
	ret = vk->vkMapMemory(vk->device, mc->session_render.hud_staging_memory, 0, pixel_size, 0,
	                      &mc->session_render.hud_staging_mapped);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[HUD] Failed to map staging buffer");
		return false;
	}

	// Init alpha-blend pipeline for semi-transparent HUD overlay (image is
	// passed per-draw now so the helper can be reused with rotating swapchain
	// images and per-layer destination rects).
	if (!vk_hud_blend_init(&mc->session_render.hud_blend, vk, mc->session_render.target->format)) {
		U_LOG_E("[HUD] Failed to init alpha-blend pipeline");
		return false;
	}

	mc->session_render.hud_gpu_initialized = true;
	U_LOG_W("[HUD] Vulkan GPU resources initialized (%ux%u)", hud_w, hud_h);
	return true;
}

/*!
 * Alpha-blend HUD overlay onto swapchain image (post-weave).
 * Transitions: PRESENT_SRC -> COLOR_ATTACHMENT -> PRESENT_SRC
 */
static void
session_render_hud_overlay(struct multi_compositor *mc,
                           struct vk_bundle *vk,
                           VkCommandBuffer cmd,
                           VkImage swapchain_image,
                           VkImageView swapchain_view,
                           uint32_t fb_width,
                           uint32_t fb_height)
{
	if (mc->session_render.hud == NULL || !u_hud_is_visible()) {
		return;
	}

	// Compute FPS
	uint64_t now_ns = os_monotonic_get_ns();
	if (mc->session_render.hud_last_frame_time_ns != 0) {
		float dt_ms = (float)(now_ns - mc->session_render.hud_last_frame_time_ns) / 1e6f;
		mc->session_render.hud_smoothed_frame_time_ms =
		    mc->session_render.hud_smoothed_frame_time_ms * 0.9f + dt_ms * 0.1f;
	}
	mc->session_render.hud_last_frame_time_ns = now_ns;

	float fps = 0.0f;
	if (mc->session_render.hud_smoothed_frame_time_ms > 0.0f) {
		fps = 1000.0f / mc->session_render.hud_smoothed_frame_time_ms;
	}

	// Get eye positions and display dims via display processor vtable
	struct xrt_eye_positions eye_pos = {0};
	float disp_w_mm = 0.0f, disp_h_mm = 0.0f;
	float nom_x = 0.0f, nom_y = 0.0f, nom_z = 600.0f;

	if (mc->session_render.display_processor != NULL) {
		if (xrt_display_processor_get_predicted_eye_positions(
		        mc->session_render.display_processor, &eye_pos) && eye_pos.valid) {
			// eye_pos populated with N-view positions
		}

		float dim_w = 0.0f, dim_h = 0.0f;
		if (xrt_display_processor_get_display_dimensions(
		        mc->session_render.display_processor, &dim_w, &dim_h)) {
			disp_w_mm = dim_w * 1000.0f;
			disp_h_mm = dim_h * 1000.0f;
		}
	}

	// Get head device for device name and forward vector
	struct xrt_device *xdev = (mc->xsysd != NULL) ? mc->xsysd->static_roles.head : NULL;

	// Fallback: display info from xrt_system_compositor_info (populated at init)
	float zoom_scale = 0.0f;
	if (disp_w_mm == 0.0f && disp_h_mm == 0.0f) {
		const struct xrt_system_compositor_info *info = &mc->msc->base.info;
		if (info->display_width_m > 0.0f) {
			disp_w_mm = info->display_width_m * 1000.0f;
			disp_h_mm = info->display_height_m * 1000.0f;
			nom_y = info->nominal_viewer_y_m * 1000.0f;
			nom_z = info->nominal_viewer_z_m * 1000.0f;
		}
	}

	// Get render dimensions from last delivered layer
	uint32_t render_w = 0, render_h = 0;
	for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
		enum xrt_layer_type type = mc->delivered.layers[i].data.type;
		if (type == XRT_LAYER_PROJECTION || type == XRT_LAYER_PROJECTION_DEPTH) {
			render_w = mc->delivered.layers[i].data.proj.v[0].sub.rect.extent.w;
			render_h = mc->delivered.layers[i].data.proj.v[0].sub.rect.extent.h;
			break;
		}
	}

	// Virtual display position + forward vector from qwerty device pose.
	float vdisp_x = 0.0f, vdisp_y = 0.0f, vdisp_z = 0.0f;
	float fwd_x = 0.0f, fwd_y = 0.0f, fwd_z = -1.0f;
#ifdef XRT_BUILD_DRIVER_QWERTY
	if (mc->xsysd != NULL) {
		struct xrt_pose qwerty_pose;
		if (qwerty_get_hmd_pose(mc->xsysd->xdevs, mc->xsysd->xdev_count, &qwerty_pose)) {
			vdisp_x = qwerty_pose.position.x;
			vdisp_y = qwerty_pose.position.y;
			vdisp_z = qwerty_pose.position.z;
			struct xrt_vec3 fwd_in = {0, 0, -1};
			struct xrt_vec3 fwd_out;
			math_quat_rotate_vec3(&qwerty_pose.orientation, &fwd_in, &fwd_out);
			fwd_x = fwd_out.x;
			fwd_y = fwd_out.y;
			fwd_z = fwd_out.z;
		}
	}
#endif

	// Device name includes mode suffix (set by device's set_property handler)
	const char *device_name = (xdev != NULL) ? xdev->str : NULL;

	struct u_hud_data data = {0};
	data.device_name = device_name;
	data.fps = fps;
	data.frame_time_ms = mc->session_render.hud_smoothed_frame_time_ms;
	data.mode_3d = mc->hardware_display_3d;
	if (xdev != NULL && xdev->hmd != NULL) {
		uint32_t idx = xdev->hmd->active_rendering_mode_index;
		if (idx < xdev->rendering_mode_count) {
			data.rendering_mode_name = xdev->rendering_modes[idx].mode_name;
		}
	}
	data.render_width = render_w;
	data.render_height = render_h;
	if (xdev != NULL && xdev->rendering_mode_count > 0) {
		u_tiling_compute_system_atlas(xdev->rendering_modes, u_device_rendering_modes_envelope_count(xdev),
		                              &data.swapchain_width, &data.swapchain_height);
	}
	data.window_width = fb_width;
	data.window_height = fb_height;
	data.display_width_mm = disp_w_mm;
	data.display_height_mm = disp_h_mm;
	data.nominal_x = nom_x;
	data.nominal_y = nom_y;
	data.nominal_z = nom_z;
	if (!eye_pos.valid) {
		// Fallback: nominal stereo (in mm)
		eye_pos.count = 2;
		eye_pos.eyes[0] = (struct xrt_eye_position){-0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
		eye_pos.eyes[1] = (struct xrt_eye_position){ 0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
	}
	data.eye_count = eye_pos.count;
	for (uint32_t e = 0; e < eye_pos.count && e < 8; e++) {
		data.eyes[e].x = eye_pos.eyes[e].x * 1000.0f;
		data.eyes[e].y = eye_pos.eyes[e].y * 1000.0f;
		data.eyes[e].z = eye_pos.eyes[e].z * 1000.0f;
	}
	data.eye_tracking_active = eye_pos.is_tracking;

	data.zoom_scale = zoom_scale;
	data.vdisp_x = vdisp_x;
	data.vdisp_y = vdisp_y;
	data.vdisp_z = vdisp_z;
	data.forward_x = fwd_x;
	data.forward_y = fwd_y;
	data.forward_z = fwd_z;

#ifdef XRT_BUILD_DRIVER_QWERTY
	if (mc->xsysd != NULL) {
		struct qwerty_view_state ss;
		if (qwerty_get_view_state(mc->xsysd->xdevs, mc->xsysd->xdev_count, &ss)) {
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

	bool dirty = u_hud_update(mc->session_render.hud, &data);

	// Lazy-init GPU resources
	if (!session_render_hud_init_gpu(mc, vk)) {
		return;
	}

	uint32_t hud_w = u_hud_get_width(mc->session_render.hud);
	uint32_t hud_h = u_hud_get_height(mc->session_render.hud);

	// Upload pixels to staging buffer if changed
	if (dirty) {
		memcpy(mc->session_render.hud_staging_mapped,
		       u_hud_get_pixels(mc->session_render.hud),
		       hud_w * hud_h * 4);
	}

	// Transition HUD image: UNDEFINED -> TRANSFER_DST (for copy from staging)
	VkImageMemoryBarrier hud_to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .image = mc->session_render.hud_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &hud_to_dst);

	// Copy staging buffer -> HUD image
	VkBufferImageCopy copy_region = {
	    .bufferOffset = 0,
	    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .imageExtent = {hud_w, hud_h, 1},
	};
	vk->vkCmdCopyBufferToImage(cmd, mc->session_render.hud_staging_buffer,
	                           mc->session_render.hud_image,
	                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                           1, &copy_region);

	// Transition HUD image: TRANSFER_DST -> SHADER_READ_ONLY (for sampling in blend pipeline)
	VkImageMemoryBarrier hud_to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = mc->session_render.hud_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &hud_to_src);

	// Alpha-blend HUD onto swapchain (PRESENT_SRC -> COLOR_ATTACHMENT -> PRESENT_SRC)
	static bool mono_hud_blend_logged = false;
	if (!mc->hardware_display_3d && !mono_hud_blend_logged) {
		U_LOG_W("[HUD] Mono (2D) mode: blend draw fb=%ux%u hud=%ux%u init=%d",
		        fb_width, fb_height, hud_w, hud_h,
		        mc->session_render.hud_blend.initialized);
		mono_hud_blend_logged = true;
	}
	// Bottom-left placement with a 10px margin (matches the previous behavior
	// when destination rect was hardcoded inside vk_hud_blend_draw).
	int32_t hud_dst_x = 10;
	int32_t hud_dst_y = (fb_height > hud_h + 10u) ? (int32_t)(fb_height - hud_h - 10u) : 0;
	vk_hud_blend_draw(&mc->session_render.hud_blend, vk, cmd, swapchain_view, swapchain_image, fb_width,
	                   fb_height, mc->session_render.hud_image, hud_w, hud_h,
	                   hud_dst_x, hud_dst_y, hud_w, hud_h);
}

/*!
 * Lazy-init the shared workspace alpha-blend pipeline. Chrome, overlay and
 * cursor all blend RGBA over the same target format, so they reuse one
 * @ref vk_hud_blend instance (the field is named chrome_blend for historical
 * reasons; it backs all three). (#48)
 *
 * #1795: deliberately NOT made format-honest. The workspace registry these
 * layers come from is only filled on macOS (ipc_server_handler.c registers
 * chrome / cursor / overlays under XRT_OS_MACOS alone), and this per-session
 * path is compiled out on macOS, so no controller surface reaches it today.
 * The format-honest decoration blend lives on the macOS shared surface
 * (shared_resolve_deco_target).
 */
static bool
ensure_workspace_blend(struct multi_compositor *mc, struct vk_bundle *vk)
{
	if (mc->session_render.chrome_blend_initialized) {
		return true;
	}
	if (!vk_hud_blend_init(&mc->session_render.chrome_blend, vk, mc->session_render.target->format)) {
		U_LOG_E("[workspace] Failed to init alpha-blend pipeline");
		return false;
	}
	mc->session_render.chrome_blend_initialized = true;
	U_LOG_W("[workspace] Chrome/overlay/cursor blend pipeline initialized");
	return true;
}

/*!
 * Alpha-blend one controller-submitted workspace layer (chrome / overlay /
 * cursor) at an axis-aligned destination rect, post-weave (#48). Mirrors the HUD
 * path: the shared cross-process source image goes GENERAL → SHADER_READ_ONLY →
 * GENERAL (images rest in GENERAL between uses, see @ref composite_local_2d_layers);
 * the target is taken/left in PRESENT_SRC by @ref vk_hud_blend_draw.
 */
static void
workspace_blend_layer(struct multi_compositor *mc,
                      struct vk_bundle *vk,
                      VkCommandBuffer cmd,
                      VkImage swapchain_image,
                      VkImageView swapchain_view,
                      uint32_t fb_width,
                      uint32_t fb_height,
                      VkImage src_image,
                      uint32_t src_w,
                      uint32_t src_h,
                      int32_t dst_x,
                      int32_t dst_y,
                      uint32_t dst_w,
                      uint32_t dst_h)
{
	if (src_image == VK_NULL_HANDLE || dst_w == 0 || dst_h == 0) {
		return;
	}

	VkImageMemoryBarrier to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = src_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &to_src);

	vk_hud_blend_draw(&mc->session_render.chrome_blend, vk, cmd, swapchain_view, swapchain_image, fb_width,
	                   fb_height, src_image, src_w, src_h, dst_x, dst_y, dst_w, dst_h);

	VkImageMemoryBarrier to_general = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .image = src_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &to_general);
}
#endif // COMP_MULTI_PER_SESSION_TARGET

//! Display dims (meters) for this session, DP-first with system-info fallback
//! (matches the HUD). Returns false if neither yields valid dims.
static bool
session_display_dims_m(struct multi_compositor *mc, float *out_w_m, float *out_h_m)
{
	float w = 0.0f, h = 0.0f;
	if (mc->session_render.display_processor != NULL) {
		(void)xrt_display_processor_get_display_dimensions(mc->session_render.display_processor, &w, &h);
	}
	if (w <= 0.0f || h <= 0.0f) {
		const struct xrt_system_compositor_info *info = &mc->msc->base.info;
		w = info->display_width_m;
		h = info->display_height_m;
	}
	if (w <= 0.0f || h <= 0.0f) {
		return false;
	}
	*out_w_m = w;
	*out_h_m = h;
	return true;
}

#ifdef XRT_BUILD_DRIVER_QWERTY
/*!
 * One path for the runtime's mode keys (ADR-065): V (@p toggle) and '0' / '1'
 * (@p selected). A digit does exactly what V does for the same target: the
 * active-index write, OUTPUT_MODE for a driver that implements it, and the
 * hardware 2D/3D request a driver that does NOT implement OUTPUT_MODE needs to
 * switch at all (before, a digit only set OUTPUT_MODE). No fill limit on this
 * path (as for V here before). @p set_hw_flag: also record the hardware state
 * in mc->hardware_display_3d (the per-session render path).
 *
 * @p toggle_sets_output_mode: whether V also passes the index to the driver as
 * OUTPUT_MODE. False on the shared transfer path: that runs under
 * list_and_timing_lock (and render_lock), and xrt_device_set_property goes
 * through the rendering-mode remap's own lock into arbitrary driver code, so
 * V there keeps its previous behaviour (index write + hardware request, no
 * OUTPUT_MODE). Digits set OUTPUT_MODE on both paths, as they did before.
 */
static void
multi_apply_mode_key(struct multi_compositor *mc,
                     bool toggle,
                     int selected,
                     bool qwerty_force_2d,
                     bool set_hw_flag,
                     bool toggle_sets_output_mode)
{
	struct xrt_device *head = mc->xsysd->static_roles.head;
	const bool have_table = head != NULL && head->hmd != NULL;
	const struct u_rendering_mode_key_decision d = u_rendering_modes_decide_key(
	    have_table ? head->rendering_modes : NULL, have_table ? head->rendering_mode_count : 0,
	    have_table ? head->hmd->active_rendering_mode_index : 0, toggle, (int32_t)selected, qwerty_force_2d, 0);
	if (d.action == U_RENDERING_MODE_KEY_APPLY || d.action == U_RENDERING_MODE_KEY_HARDWARE_ONLY) {
		// ADR-067 R3: the user's own choice. It holds a weave session's window
		// objects flat until the user's next key ends it
		// (comp_multi_weave_linux.c, weave_window_pre_submit).
		if (mc->msc->user_display_2d != (d.want_3d ? 0 : 1)) {
			U_LOG_W("weave(v27): the user's 2D/3D key chose %s; window objects are %s",
			        d.want_3d ? "3D" : "2D",
			        d.want_3d ? "woven again from their next submit" : "held flat (FLAT_DISPLAY_2D)");
		}
		mc->msc->user_display_2d = d.want_3d ? 0 : 1;
	}
	switch (d.action) {
	case U_RENDERING_MODE_KEY_APPLY:
		head->hmd->active_rendering_mode_index = d.target;
		if (!toggle || toggle_sets_output_mode) {
			xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)d.target);
		}
		if (set_hw_flag) {
			mc->hardware_display_3d = d.want_3d;
		}
		multi_compositor_request_display_mode(mc, d.want_3d);
		break;
	case U_RENDERING_MODE_KEY_HARDWARE_ONLY: multi_compositor_request_display_mode(mc, d.want_3d); break;
	case U_RENDERING_MODE_KEY_REFUSED: // fill limit 0: never refused here
	case U_RENDERING_MODE_KEY_NOTHING:
	default: break;
	}
}
#endif

#ifdef COMP_MULTI_PER_SESSION_TARGET
/*!
 * Physical size, in meters, of THIS client's window surface (Tier-2, #59). The
 * display's pixel density is uniform, so window_meters = window_px ÷ display
 * px-per-meter. The Tier-1 workspace composites used the full display meters with
 * the window's framebuffer px, which over-sized chrome/overlays/cursor once a
 * window tiled to a sub-rect (px_per_m came out as window_px ÷ display_m instead
 * of the true display density). Falls back to the full display dims when px info
 * is missing (a full-display Tier-1 window then reads identical to before).
 */
static bool
session_window_dims_m(struct multi_compositor *mc, uint32_t fb_w, uint32_t fb_h, float *out_w_m, float *out_h_m)
{
	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	if (!session_display_dims_m(mc, &disp_w_m, &disp_h_m)) {
		return false;
	}
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	uint32_t disp_px_w = info->display_pixel_width;
	uint32_t disp_px_h = info->display_pixel_height;
	if (disp_px_w == 0 || disp_px_h == 0 || fb_w == 0 || fb_h == 0) {
		*out_w_m = disp_w_m;
		*out_h_m = disp_h_m;
		return true;
	}
	float px_per_m_x = (float)disp_px_w / disp_w_m;
	float px_per_m_y = (float)disp_px_h / disp_h_m;
	*out_w_m = (float)fb_w / px_per_m_x;
	*out_h_m = (float)fb_h / px_per_m_y;
	return true;
}
#endif // COMP_MULTI_PER_SESSION_TARGET

/*!
 * Public window-dims query for the workspace IPC layer (macOS get_window_pose).
 *
 * In the macOS OOP single-app model the content client fills the display, so
 * its "window" IS the display — and the chrome composite
 * (@ref session_render_chrome_overlay) places chrome against the same display
 * dims. Returning those dims here keeps the controller's pill sizing
 * (win_w * fraction) consistent with where the runtime composites it. The pose
 * is identity at the origin (the composite ignores per-client window pose in
 * the single-app model; true multi-window placement is Tier-2, #59).
 */
bool
comp_multi_workspace_get_client_window_dims(struct xrt_compositor *xc,
                                            struct xrt_pose *out_pose,
                                            float *out_w_m,
                                            float *out_h_m)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL) {
		return false;
	}
	// Tier-2 (#59): if the controller has placed this client, echo the stored
	// pose + window meters so its chrome sizing and hit-testing match the actual
	// tiled NSWindow. Until then, fall back to the Tier-1 full-display window.
	if (comp_multi_workspace_load_window_pose(xc, out_pose, out_w_m, out_h_m)) {
		return true;
	}
	if (out_pose != NULL) {
		struct xrt_pose ident = XRT_POSE_IDENTITY;
		*out_pose = ident;
	}
	return session_display_dims_m(mc, out_w_m, out_h_m);
}

/*!
 * Tier-2 window placement (#59): reposition + resize this client's NSWindow to a
 * display sub-rect. See the header for the contract. Lives here (not
 * comp_multi_workspace.c) because it needs session_render + the macOS comp_target.
 */
#ifdef COMP_MULTI_SHARED_SURFACE
/*!
 * The panel in its CURRENT orientation, in pixels and metres, for the shared
 * surface's pose->pixel mapping and atlas tiles (#1006).
 *
 * `xrt_system_compositor_info` carries the panel in the vendor's NATURAL
 * orientation (CNSDK: 2560x1600 / 0.260x0.163 m on an NP02J). On macOS and
 * desktop Linux that is what the service window shows. On Android the overlay's
 * target is the controller's surface, which follows device rotation — on the
 * portrait-native NP02J it is 1600x2560 held portrait — so swap both pairs
 * whenever the held orientation (published by the window-geometry feed,
 * android_globals_get_display_landscape) disagrees with the natural one.
 */
static void
shared_panel_dims(
    const struct multi_system_compositor *msc, int32_t *out_px_w, int32_t *out_px_h, float *out_m_w, float *out_m_h)
{
	const struct xrt_system_compositor_info *info = &msc->base.info;
	int32_t px_w = (int32_t)info->display_pixel_width;
	int32_t px_h = (int32_t)info->display_pixel_height;
	float m_w = info->display_width_m;
	float m_h = info->display_height_m;
#ifdef XRT_OS_ANDROID
	bool landscape = false;
	if (px_w > 0 && px_h > 0 && android_globals_get_display_landscape(&landscape) && landscape != (px_w >= px_h)) {
		int32_t t = px_w;
		px_w = px_h;
		px_h = t;
		float tm = m_w;
		m_w = m_h;
		m_h = tm;
	}
#endif
	*out_px_w = px_w;
	*out_px_h = px_h;
	*out_m_w = m_w;
	*out_m_h = m_h;
}
#endif // COMP_MULTI_SHARED_SURFACE

bool
comp_multi_workspace_set_client_window_pose(struct xrt_compositor *xc,
                                            const struct xrt_pose *pose,
                                            float width_m,
                                            float height_m)
{
#ifdef COMP_MULTI_SHARED_SURFACE
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || pose == NULL) {
		return false;
	}
	// In the shared-surface model (#59) there is no per-client NSWindow; the stored
	// px-rect drives WHERE this client composites into the combined atlas. The
	// shared surface is the only macOS path now, so there is never a per-client
	// target — store the pose below without any NSWindow reposition.

	// Clamp to a sane minimum so a degenerate pose can't make a zero-size window.
	if (width_m < 0.02f) {
		width_m = 0.02f;
	}
	if (height_m < 0.02f) {
		height_m = 0.02f;
	}

	// Display geometry from the system compositor info (same fallback the D3D11
	// service's slot_pose_to_pixel_rect uses).
	// The panel in its current orientation (#1006: an Android overlay follows
	// device rotation; macOS / Linux get info's values unchanged).
	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	int32_t disp_px_w = 0, disp_px_h = 0;
	shared_panel_dims(mc->msc, &disp_px_w, &disp_px_h, &disp_w_m, &disp_h_m);
	if (disp_w_m <= 0.0f || disp_h_m <= 0.0f || disp_px_w <= 0 || disp_px_h <= 0) {
		disp_px_w = 3024;
		disp_px_h = 1964;
		disp_w_m = 0.301f;
		disp_h_m = 0.196f;
	}

	float px_per_m_x = (float)disp_px_w / disp_w_m;
	float px_per_m_y = (float)disp_px_h / disp_h_m;

	float w_px_f = width_m * px_per_m_x;
	float h_px_f = height_m * px_per_m_y;

	// Honor the controller's requested WIDTH and HEIGHT verbatim. Window sizing and
	// aspect policy are the workspace controller's look-and-feel job, not the
	// runtime's (which only provides the infra). The shell sizes windows to fill
	// most of the display (a 1×2 grid cell is ~0.81×display-height tall); the old
	// code instead forced height = width / display_aspect, which HALVED that and
	// made vertical resize a no-op (the requested height was discarded). Width is
	// still taken as-requested, so the chrome texture (sized to the window width)
	// is never squished — only the bogus height override is gone.
	int32_t w_px = (int32_t)(w_px_f + 0.5f);
	int32_t h_px = (int32_t)(h_px_f + 0.5f);
	// Keep the window centered on the controller's requested center (top-left-origin
	// display pixels; matches slot_pose_to_pixel_rect, +y up).
	float center_px_x = (float)disp_px_w * 0.5f + pose->position.x * px_per_m_x;
	float center_px_y = (float)disp_px_h * 0.5f - pose->position.y * px_per_m_y;
	int32_t x_px = (int32_t)(center_px_x - (float)w_px * 0.5f + 0.5f);
	int32_t y_px = (int32_t)(center_px_y - (float)h_px * 0.5f + 0.5f);

	// Store the CLAMPED dims (meters derived back from the clamped px) so the
	// controller's chrome sizing + hit-test match the actual window.
	float clamped_w_m = (float)w_px / px_per_m_x;
	float clamped_h_m = (float)h_px / px_per_m_y;
	comp_multi_workspace_store_window_pose(xc, pose, clamped_w_m, clamped_h_m, x_px, y_px, w_px, h_px);

	// In the shared-surface model the stored px-rect alone drives where this client
	// composites into the combined atlas — there is no per-client NSWindow to
	// reposition/resize, so no deferred-resize bookkeeping is needed here.
	return true;
#else
	(void)xc;
	(void)pose;
	(void)width_m;
	(void)height_m;
	return false;
#endif
}

/*!
 * Ask a managed content client to exit (#59). Mirrors the macOS window-close path
 * in multi_compositor_wait_frame: push XRT_SESSION_EVENT_EXIT_REQUEST to the
 * client's per-session compositor so its xrPollEvent transitions to EXITING and
 * the app leaves its loop cleanly.
 */
bool
comp_multi_workspace_request_client_exit(struct xrt_compositor *target_xc)
{
	struct multi_compositor *mc = multi_compositor(target_xc);
	if (mc == NULL) {
		return false;
	}
	union xrt_session_event xse = XRT_STRUCT_INIT;
	xse.type = XRT_SESSION_EVENT_EXIT_REQUEST;
	xrt_result_t r = multi_compositor_push_event(mc, &xse);
	U_LOG_W("[#59] request_client_exit → push EXIT_REQUEST (ret=%d)", (int)r);
	return r == XRT_SUCCESS;
}

#ifdef COMP_MULTI_PER_SESSION_TARGET
/*!
 * Composite the workspace controller's chrome (e.g. a title pill) over this
 * client's woven content, post-weave, as a flat alpha-blended 2D overlay (#48).
 * The chrome swapchain is registered by the controller through the workspace IPC
 * handlers and looked up by this client's compositor pointer (== ics->xc). v1 is
 * axis-aligned and zero-disparity (flat at the screen plane); per-eye /
 * perspective chrome is the deferred Tier-2 work the D3D11 monolith does.
 */
static void
session_render_chrome_overlay(struct multi_compositor *mc,
                              struct vk_bundle *vk,
                              VkCommandBuffer cmd,
                              VkImage swapchain_image,
                              VkImageView swapchain_view,
                              uint32_t fb_width,
                              uint32_t fb_height)
{
	struct xrt_swapchain *chrome_xsc = NULL;
	struct comp_multi_chrome_layout layout;
	if (!comp_multi_workspace_chrome_get(&mc->base.base, &chrome_xsc, &layout)) {
		return; // No chrome for this client — the common case.
	}

	struct comp_swapchain *sc = comp_swapchain(chrome_xsc);
	if (sc == NULL || sc->vkic.image_count == 0) {
		return;
	}
	// Single-image chrome contract (matches the D3D11 service, samples images[0]).
	VkImage chrome_image = sc->vkic.images[0].handle;
	uint32_t chrome_w = sc->vkic.info.width;
	uint32_t chrome_h = sc->vkic.info.height;
	if (chrome_image == VK_NULL_HANDLE || chrome_w == 0 || chrome_h == 0) {
		return;
	}

	if (!ensure_workspace_blend(mc, vk)) {
		return;
	}

	// Window-relative dims (#59): chrome is sized/positioned in window-local meters,
	// so use THIS window's physical size (derived from its framebuffer px), not the
	// full display. For a full-display Tier-1 window these are identical.
	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	if (!session_window_dims_m(mc, fb_width, fb_height, &disp_w_m, &disp_h_m)) {
		return;
	}
	float px_per_m_x = (float)fb_width / disp_w_m;
	float px_per_m_y = (float)fb_height / disp_h_m;

	// Chrome extent in meters (fraction-of-window width if the controller asked).
	float chrome_w_m =
	    (layout.width_as_fraction_of_window > 0.0f) ? disp_w_m * layout.width_as_fraction_of_window : layout.size_w_m;
	float chrome_h_m = layout.size_h_m;
	if (chrome_w_m <= 0.0f || chrome_h_m <= 0.0f) {
		return;
	}

	// Center in window-local meters. Top-edge anchor: pose.y is an offset from
	// the window's top edge (matches the D3D11 service convention).
	float cx_m = layout.pose_in_client.position.x;
	float cy_m = layout.anchor_to_window_top_edge ? (disp_h_m * 0.5f + layout.pose_in_client.position.y)
	                                               : layout.pose_in_client.position.y;

	// Window-local meters → target pixels (origin at center; +y up → -y down).
	float w_px = chrome_w_m * px_per_m_x;
	float h_px = chrome_h_m * px_per_m_y;
	int32_t dst_x = (int32_t)((float)fb_width * 0.5f + cx_m * px_per_m_x - w_px * 0.5f);
	int32_t dst_y = (int32_t)((float)fb_height * 0.5f - cy_m * px_per_m_y - h_px * 0.5f);

	workspace_blend_layer(mc, vk, cmd, swapchain_image, swapchain_view, fb_width, fb_height, chrome_image,
	                      chrome_w, chrome_h, dst_x, dst_y, (uint32_t)(w_px + 0.5f), (uint32_t)(h_px + 0.5f));
}

/*!
 * Composite the session-global controller overlays (taskbar / toast / launcher)
 * at z = 0 — zero disparity, docked at a normalized display anchor (#48). z=0 is
 * the overlay's design depth, so this is fully correct (not a v1 approximation).
 * stereo_sbs overlays draw their full source in v1 (no per-eye half-sampling).
 */
static void
session_render_workspace_overlays(struct multi_compositor *mc,
                                  struct vk_bundle *vk,
                                  VkCommandBuffer cmd,
                                  VkImage swapchain_image,
                                  VkImageView swapchain_view,
                                  uint32_t fb_width,
                                  uint32_t fb_height)
{
	struct comp_multi_overlay_state states[COMP_MULTI_WORKSPACE_MAX_OVERLAYS];
	struct xrt_swapchain *xscs[COMP_MULTI_WORKSPACE_MAX_OVERLAYS];
	uint32_t n = comp_multi_workspace_copy_overlays(states, xscs, COMP_MULTI_WORKSPACE_MAX_OVERLAYS);
	if (n == 0) {
		return;
	}

	// Window-relative dims (#59) so overlay sizes use the true display density even
	// when this window is a tiled sub-rect; docked at the window's normalized anchor.
	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	if (!session_window_dims_m(mc, fb_width, fb_height, &disp_w_m, &disp_h_m) || !ensure_workspace_blend(mc, vk)) {
		return;
	}
	float px_per_m_x = (float)fb_width / disp_w_m;
	float px_per_m_y = (float)fb_height / disp_h_m;

	for (uint32_t i = 0; i < n; i++) {
		struct comp_swapchain *sc = comp_swapchain(xscs[i]);
		if (sc == NULL || sc->vkic.image_count == 0) {
			continue;
		}
		VkImage img = sc->vkic.images[0].handle;
		uint32_t sw = sc->vkic.info.width, sh = sc->vkic.info.height;
		if (img == VK_NULL_HANDLE || sw == 0 || sh == 0) {
			continue;
		}
		float ow_px = states[i].size_w_m * px_per_m_x;
		float oh_px = states[i].size_h_m * px_per_m_y;
		if (ow_px < 1.0f || oh_px < 1.0f) {
			continue;
		}
		// Dock: the overlay's pivot UV lands on the normalized display anchor
		// (anchor/pivot are top-left-origin normalized, matching pixel space).
		int32_t dst_x = (int32_t)(states[i].anchor_x * (float)fb_width - states[i].pivot_x * ow_px);
		int32_t dst_y = (int32_t)(states[i].anchor_y * (float)fb_height - states[i].pivot_y * oh_px);
		workspace_blend_layer(mc, vk, cmd, swapchain_image, swapchain_view, fb_width, fb_height, img, sw, sh,
		                      dst_x, dst_y, (uint32_t)(ow_px + 0.5f), (uint32_t)(oh_px + 0.5f));
	}
}

/*!
 * Composite the session-global cursor sprite, topmost, at the tracked pointer
 * position (#48). v1 is flat at the screen plane (zero disparity); the hit-depth
 * disparity + over-window dim are the deferred Tier-2 work (the depth state is
 * stored but not yet applied). The AppKit pump feeds the pointer position in
 * target pixels via comp_multi_workspace_set_pointer_px.
 */
static void
session_render_workspace_cursor(struct multi_compositor *mc,
                                struct vk_bundle *vk,
                                VkCommandBuffer cmd,
                                VkImage swapchain_image,
                                VkImageView swapchain_view,
                                uint32_t fb_width,
                                uint32_t fb_height)
{
	struct xrt_swapchain *cur_xsc = NULL;
	struct comp_multi_cursor_state cur;
	if (!comp_multi_workspace_get_cursor(&cur_xsc, &cur)) {
		return;
	}

	struct comp_swapchain *sc = comp_swapchain(cur_xsc);
	if (sc == NULL || sc->vkic.image_count == 0) {
		return;
	}
	VkImage img = sc->vkic.images[0].handle;
	uint32_t sw = sc->vkic.info.width, sh = sc->vkic.info.height;
	if (img == VK_NULL_HANDLE || sw == 0 || sh == 0) {
		return;
	}

	float disp_w_m = 0.0f, disp_h_m = 0.0f;
	if (!session_window_dims_m(mc, fb_width, fb_height, &disp_w_m, &disp_h_m) || !ensure_workspace_blend(mc, vk)) {
		return;
	}
	float px_per_m_x = (float)fb_width / disp_w_m;
	float size_px = cur.size_meters * px_per_m_x; // square sprite
	if (size_px < 1.0f) {
		return;
	}

	int32_t px = 0, py = 0;
	comp_multi_workspace_get_pointer_px(&px, &py);
	// The pointer is in GLOBAL display px; this window's surface is a sub-rect at
	// (win_x,win_y) px (#59). Convert to window-local px. No stored rect (Tier-1
	// full-display) → offset 0, identical to before.
	int32_t win_x = 0, win_y = 0;
	(void)comp_multi_workspace_load_window_px_rect(&mc->base.base, &win_x, &win_y, NULL, NULL);
	px -= win_x;
	py -= win_y;
	// CLIP: only the window the pointer is actually over draws the sprite. Without
	// this every tiled window blits a sprite at its own offset (the blend clamps to
	// the framebuffer), so each window shows a stray "ghost" cursor — and with the
	// OS cursor hidden the user ends up aiming at a ghost in the wrong window (#59).
	if (px < 0 || py < 0 || px >= (int32_t)fb_width || py >= (int32_t)fb_height) {
		return;
	}
	// Hotspot: the sprite's hot point sits at the pointer.
	int32_t dst_x = px - (int32_t)(cur.hot_x * size_px);
	int32_t dst_y = py - (int32_t)(cur.hot_y * size_px);
	workspace_blend_layer(mc, vk, cmd, swapchain_image, swapchain_view, fb_width, fb_height, img, sw, sh, dst_x,
	                      dst_y, (uint32_t)(size_px + 0.5f), (uint32_t)(size_px + 0.5f));
}

/*!
 * Feed the DP this session's window rect on the panel (ADR-036 D6, #1033).
 *
 * A compositor instance weaves into ONE window, so the interlacing phase has to
 * be referenced to that window's on-panel origin. On Android the client samples
 * `View.getLocationOnScreen()` from a Choreographer callback and pushes it over
 * `IMonado.updateWindowRect` (a pure window MOVE raises no resize and
 * SurfaceFlinger repositions the layer with the OLD buffer, so nothing else in
 * the pipeline can see it). We cache it on `session_render` — the per-window
 * Kooima rebase (#1034) consumes the same value — and forward it to the DP.
 *
 * No-op until the first rect arrives, and on any DP without the (ADR-020)
 * `set_window_screen_rect` slot: the DP then weaves display-scoped, exactly
 * today's behaviour.
 */
static void
update_window_screen_rect(struct multi_compositor *mc)
{
#ifdef XRT_OS_ANDROID
	int32_t x = 0, y = 0, display_id = -1;
	uint32_t w = 0, h = 0, disp_w = 0, disp_h = 0;
	uint64_t generation = 0;
	if (!android_globals_get_window_screen_rect(&x, &y, &w, &h, &display_id, &disp_w, &disp_h, &generation)) {
		return; // client hasn't reported yet — stay display-scoped
	}
	const bool changed = generation != mc->session_render.window_rect_generation;
	mc->session_render.window_screen_x = x;
	mc->session_render.window_screen_y = y;
	mc->session_render.window_screen_w = w;
	mc->session_render.window_screen_h = h;
	mc->session_render.window_screen_display_id = display_id;
	mc->session_render.window_screen_disp_w = disp_w;
	mc->session_render.window_screen_disp_h = disp_h;
	mc->session_render.window_rect_generation = generation;
	if (changed) {
		// Lifecycle event (a window moved/resized), never per frame.
		U_LOG_W("WINDOW_RECT: session window %d,%d %ux%u display %d panel %ux%u (#1033/#1034)", x, y, w, h,
		        display_id, disp_w, disp_h);
	}
	// Sticky on the DP side, but re-assert every frame: it is a handful of
	// integers, the DP dedupes, and a DP recreated mid-session then never
	// misses the origin. (The cache above is filled even with no DP — the
	// per-window Kooima rebase of #1034 reads it independently.)
	if (mc->session_render.display_processor == NULL) {
		return;
	}
	xrt_display_processor_vk_set_window_screen_rect(
	    (struct xrt_display_processor_vk *)mc->session_render.display_processor, x, y, w, h, display_id);
#else
	(void)mc;
#endif
}

/*!
 * Render a single per-session client to its own comp_target using display processing.
 *
 * @param mc The multi_compositor with per-session rendering
 * @param vk The Vulkan bundle
 * @param display_time_ns The display timestamp
 * @param force_black When true the client is workspace-minimized (#61): skip all
 *        content/view/atlas work and present a black desktop canvas, keeping only
 *        the session-global overlays/cursor (taskbar) at the submit_and_present pass.
 */
static void
render_session_to_own_target(struct multi_compositor *mc,
                             struct vk_bundle *vk,
                             int64_t display_time_ns,
                             bool force_black)
{
	struct comp_target *ct = mc->session_render.target;

	if (ct == NULL) {
		U_LOG_E("[per-session] Per-session target not initialized");
		return;
	}

#ifdef XRT_OS_ANDROID
	// Per-stage present-loop timestamps (#663). Captured every frame (cheap),
	// reduced into a throttled OOP_PRESENT_TS log at the present stage so the
	// app's "end" phase can be split into acquire / record(+weave) / submit /
	// gpu_wait / present. Only the normal (non-early-return) path logs — error
	// /skip returns don't pollute the steady-state numbers.
	int64_t ts_entry = os_monotonic_get_ns();
	int64_t ts_acq0 = 0, ts_acq1 = 0, ts_submit0 = 0, ts_submit1 = 0, ts_gpu1 = 0;
#endif

	// Recreate swapchain if flagged (from previous frame's VK_SUBOPTIMAL_KHR)
#ifdef XRT_OS_WINDOWS
	if (mc->session_render.swapchain_needs_recreate &&
	    mc->session_render.owns_window && mc->session_render.own_window != NULL &&
	    comp_d3d11_window_is_in_size_move(mc->session_render.own_window)) {
		// Defer recreation until drag ends — avoids stutter from texture reallocation
	} else
#endif
	if (mc->session_render.swapchain_needs_recreate) {
		// Never recreate against a torn-down target (Android surface loss,
		// #528): create_images on a VK_NULL_HANDLE surface is invalid usage.
		// The acquire-time surface sync rebuilds the target when a new
		// surface arrives.
		if (!comp_target_check_ready(ct)) {
			mc->session_render.swapchain_needs_recreate = false;
			return;
		}
		if (!recreate_session_swapchain(mc, vk)) {
			// Deferred (GPU work still in flight, #1007) or failed: skip
			// this frame; the flag says whether to try again next frame.
			return;
		}
		// Re-read ct since create_images updates it in place
		ct = mc->session_render.target;
	}

	// Workspace-minimized client (#61): skip all content/view/atlas work and jump
	// straight to acquiring + clearing the target to black. The overlays/cursor are
	// composited at submit_and_present so the taskbar remains visible.
	if (force_black) {
		goto black_canvas;
	}

	// Must have at least one layer
	if (mc->delivered.layer_count == 0) {
		U_LOG_W("[per-session] No layers delivered, skipping");
		return;
	}

	// Get the first projection (or zone-3D) layer. A zone-3D layer
	// (XR_DXR_display_zones, #568) carries an embedded projection plus a
	// placement rect; it renders exactly like a projection here, then the
	// rect is handed to the DP as the canvas sub-rect (see process_atlas below).
	struct multi_layer_entry *layer = NULL;
	for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
		enum xrt_layer_type type = mc->delivered.layers[i].data.type;
		if (type == XRT_LAYER_PROJECTION || type == XRT_LAYER_PROJECTION_DEPTH ||
		    type == XRT_LAYER_ZONE_3D) {
			layer = &mc->delivered.layers[i];
			break;
		}
	}

	// One-shot WARN (per layer-type change) naming what the per-session path
	// selected and, for a zone (XR_DXR_display_zones / #568), its placement
	// rect — a lifecycle breadcrumb at the same level as the atlas/DP WARNs
	// below, so zone-on-OOP framing is greppable without the INFO hot path.
	{
		static enum xrt_layer_type last_logged = (enum xrt_layer_type)-1;
		if (layer != NULL && layer->data.type != last_logged) {
			last_logged = layer->data.type;
			if (layer->data.type == XRT_LAYER_ZONE_3D) {
				const struct xrt_rect *zr = &layer->data.zone_3d.rect;
				U_LOG_W("[per-session] #568 render layer = ZONE_3D id=%u rect=%d,%d %dx%d",
				        layer->data.zone_3d.zone_id, zr->offset.w, zr->offset.h,
				        zr->extent.w, zr->extent.h);
			} else {
				U_LOG_W("[per-session] #568 render layer = type %d (not a zone)",
				        (int)layer->data.type);
			}
		}
	}

	if (layer == NULL) {
		U_LOG_W("[per-session] No projection layer found, skipping");
		return;
	}

	// HARDWARE 2D/3D (the weave-state) is set by multi_compositor_request_display_mode
	// — the app's xrRequestDisplayRenderingModeDXR, which now crosses IPC out-of-process
	// (#533). It is DECOUPLED from the per-frame CONTENT (how many tiles the app
	// submitted): content drives the atlas, mc->hardware_display_3d drives the DP weave.
	// In-process the device's active rendering mode is the same authority, so sync from
	// it when the head device is available (no-op out-of-process: head is NULL there, so
	// the request-set value stands).
	struct xrt_device *xdev_head = (mc->xsysd != NULL) ? mc->xsysd->static_roles.head : NULL;
	if (xdev_head != NULL && xdev_head->hmd != NULL) {
		uint32_t idx = xdev_head->hmd->active_rendering_mode_index;
		if (idx < xdev_head->rendering_mode_count) {
			mc->hardware_display_3d = xdev_head->rendering_modes[idx].hardware_display_3d;
		}
	}

	// Runtime-side 2D/3D toggle from qwerty V key
#ifdef XRT_BUILD_DRIVER_QWERTY
	if (mc->xsysd != NULL) {
		// ADR-065: V toggles 2D <-> 3D, '0' / '1' select; one path for both.
		bool force_2d = false;
		if (qwerty_check_display_mode_toggle(mc->xsysd->xdevs, mc->xsysd->xdev_count, &force_2d)) {
			multi_apply_mode_key(mc, true, -1, force_2d, true, true);
		}

		// Rendering mode change from the qwerty 0/1 keys (disabled for legacy apps).
		//
		// #1499: this gate is DEAD in the server. legacy_app_tile_scaling has no
		// IPC carrier - it is computed in oxr_system_fill_in() inside the CLIENT
		// process and never crosses to the service - so the server's copy of it is
		// always false here and the keys always work. That is deliberate, not an
		// oversight to "fix": in service mode the PANEL LEASE owns the
		// display-global mode (ADR-035 D2), so the runtime's own operator input is
		// a lease-holder action, not a client request. A client that cannot fill
		// the mode the lease moved to is TOLD (the #1499 observation WARN in
		// oxr_session.c's XRT_SESSION_EVENT_RENDERING_MODE_CHANGE arm) and never
		// silently clamped; it is not given a veto over the other clients' display.
		if (!mc->msc->base.info.legacy_app_tile_scaling) {
			int render_mode = -1;
			if (qwerty_check_rendering_mode_change(mc->xsysd->xdevs, mc->xsysd->xdev_count, &render_mode)) {
				multi_apply_mode_key(mc, false, render_mode, false, true, true);
			}
		}
	}
#endif

	// CONTENT: the atlas recipe is the active MODE's (ADR-028, #553) — the
	// submission clamps DOWN to it, mirroring the in-process compositors
	// (comp_d3d11_renderer_compute_effective_layout). In-process the head
	// device is the mode authority, so sync the grid from it here (after the
	// qwerty block, to pick up same-frame V/1-2-3 changes); out-of-process
	// head is NULL and the mode arrives via compositor_request_rendering_mode
	// over IPC. Orthogonal to mc->hardware_display_3d (the DP weave-state).
	if (xdev_head != NULL && xdev_head->hmd != NULL) {
		uint32_t idx = xdev_head->hmd->active_rendering_mode_index;
		if (idx < xdev_head->rendering_mode_count) {
			multi_compositor_set_rendering_mode(mc, idx,
			                                    xdev_head->rendering_modes[idx].tile_columns,
			                                    xdev_head->rendering_modes[idx].tile_rows);
		}
	}

	uint32_t submitted_views = layer->data.view_count;
	if (submitted_views < 1)
		submitted_views = 1;
	if (submitted_views > XRT_MAX_VIEWS)
		submitted_views = XRT_MAX_VIEWS;

	// Fallback (no mode has arrived yet): the legacy submission-derived strip.
	uint32_t mode_cols = mc->active_mode_valid ? mc->mode_tile_columns : submitted_views;
	uint32_t mode_rows = mc->active_mode_valid ? mc->mode_tile_rows : 1;
	uint32_t mode_tiles = mode_cols * mode_rows;

	// Clamp: always-stereo apps submit the xrLocateViews max view count even
	// in mono modes — without the clamp that builds an oversized atlas (the
	// recurring left-shift bug class ADR-028 documents). The min() also kills
	// the old 2D⇄3D transition hazard: during the one-frame skew between the
	// mode flip and the content adapting, the atlas never exceeds what was
	// actually submitted.
	uint32_t view_count = submitted_views < mode_tiles ? submitted_views : mode_tiles;

	// Mono → one tile spanning the full content region; otherwise the MODE
	// grid (an under-submitting app paints the first view_count tiles).
	uint32_t tile_columns = (view_count == 1) ? 1 : mode_cols;
	uint32_t tile_rows = (view_count == 1) ? 1 : mode_rows;

	int imageWidth = 0, imageHeight = 0;
	VkFormat imageFormat = VK_FORMAT_UNDEFINED;
	VkImageView viewImageViews[XRT_MAX_VIEWS];
	VkImage viewImages[XRT_MAX_VIEWS];
	uint32_t viewArrayIndices[XRT_MAX_VIEWS];
	int viewOffsetX[XRT_MAX_VIEWS], viewOffsetY[XRT_MAX_VIEWS];

	bool views_ok = true;
	for (uint32_t v = 0; v < view_count; v++) {
		viewImageViews[v] = VK_NULL_HANDLE;
		viewImages[v] = VK_NULL_HANDLE;
		viewArrayIndices[v] = 0;
		if (!get_session_layer_view(layer, v, &imageWidth, &imageHeight, &imageFormat,
		                            &viewImageViews[v], &viewImages[v], &viewArrayIndices[v])) {
			views_ok = false;
		}
		viewOffsetX[v] = layer->data.proj.v[v].sub.rect.offset.w;
		viewOffsetY[v] = layer->data.proj.v[v].sub.rect.offset.h;
	}

	if (!views_ok) {
		U_LOG_W("[per-session] Could not extract views for per-session rendering (3d=%d, count=%u)",
		        mc->hardware_display_3d, view_count);
		return;
	}

#ifdef XRT_OS_WINDOWS
	// During drag of self-owned window, synchronize with WM_PAINT cycle.
	if (mc->session_render.owns_window && mc->session_render.own_window != NULL &&
	    comp_d3d11_window_is_in_size_move(mc->session_render.own_window)) {
		comp_d3d11_window_wait_for_paint(mc->session_render.own_window);
	}
#endif

black_canvas:; // force_black (minimized) jumps here, skipping all content/view setup

	// Wait for the previous frame's fence (deferred wait, #663) — BOUNDED, with a
	// per-client stall deadline (#1007). Placed after the black_canvas label so the
	// minimized path, which also records into a per-buffer command buffer, honours
	// it too (it used to jump straight past the wait).
	//
	//  - Healthy client: wait up to MULTI_FENCE_DEADLINE_NS in 100 ms slices.
	//  - Deadline expired: mark the client STALLED, keep the fence pending (its
	//    command buffer / atlas are still GPU-owned) and skip this frame — the
	//    panel keeps the last presented image (#922 stale-frame reuse).
	//  - While stalled: POLL only (zero budget), so one dead device or hung DP
	//    costs the other clients nothing per frame; un-stall when it lands.
	if (mc->session_render.fenced_buffer >= 0) {
		const int64_t budget_ns = mc->session_render.gpu_stalled ? 0 : MULTI_FENCE_DEADLINE_NS;
		VkResult fence_ret =
		    multi_wait_fences_bounded(vk, 1, &mc->session_render.fences[mc->session_render.fenced_buffer],
		                              budget_ns, "per-session previous frame");
		if (fence_ret == VK_TIMEOUT) {
			if (!mc->session_render.gpu_stalled) {
				mc->session_render.gpu_stalled = true;
				mc->session_render.gpu_stalled_since_ns = os_monotonic_get_ns();
				U_LOG_W(
				    "[per-session] client %p STALLED: GPU work not done after %d ms - skipping its "
				    "frames until it lands (#1007)",
				    (void *)mc, (int)(MULTI_FENCE_DEADLINE_NS / U_TIME_1MS_IN_NS));
			}
			return;
		}
		if (mc->session_render.gpu_stalled) {
			mc->session_render.gpu_stalled = false;
			U_LOG_W("[per-session] client %p recovered after %.1f s stalled (#1007)", (void *)mc,
			        (double)(os_monotonic_get_ns() - mc->session_render.gpu_stalled_since_ns) / 1e9);
		}
		if (fence_ret != VK_SUCCESS) {
			U_LOG_E("[per-session] Failed to wait for fence: %s", vk_result_string(fence_ret));
		}
		mc->session_render.fenced_buffer = -1;
	}

	// Establish frame pacing so the per-session comp_target_swapchain has a
	// valid current_frame_id before acquire/present. render_session_to_own_target
	// is the only consumer of this target, so it must drive pacing itself —
	// without this, comp_target_swapchain_present asserts current_frame_id > 0.
	// (#510: first path to actually exercise comp_window_android present.)
	{
#ifdef XRT_OS_ANDROID
		// Feed the target's pacer the AChoreographer vsync timing before
		// predicting (closed-loop pacing, #510). In-process compositors call
		// update_timings every frame; this OOP per-session path omitted it, so
		// the real vblank never reached the fake pacer and its present phase
		// drifted → 30 Hz lock. Android-only: it exists solely to drive the
		// Choreographer vblank feed; Windows/macOS self-owned-window targets
		// have no such source and never called this here before.
		comp_target_update_timings(ct);
#endif

		int64_t frame_id = -1;
		int64_t wake_up_ns = 0, desired_present_ns = 0, present_slop_ns = 0, predicted_display_ns = 0;
		comp_target_calc_frame_pacing(ct, &frame_id, &wake_up_ns, &desired_present_ns, &present_slop_ns,
		                              &predicted_display_ns);
		int64_t now_ns = os_monotonic_get_ns();
		comp_target_mark_wake_up(ct, frame_id, now_ns);
		comp_target_mark_begin(ct, frame_id, now_ns);
	}

#ifdef XRT_OS_ANDROID
	// Phase lock: a backed-up present queue is drained by one tick without a
	// present (android_oop_drain_tick).
	if (android_oop_drain_tick(ct)) {
		return;
	}
#endif

	// Acquire the next swapchain image from the per-session target
	uint32_t buffer_index = 0;
#ifdef XRT_OS_ANDROID
	ts_acq0 = os_monotonic_get_ns();
#endif
	// #1007: never park the main loop in vkAcquireNextImageKHR on one client's
	// stuck consumer; VK_TIMEOUT / VK_NOT_READY below skip the frame.
	ct->acquire_timeout_ns = MULTI_ACQUIRE_TIMEOUT_NS;
	VkResult ret = comp_target_acquire(ct, &buffer_index);
	if (ret == VK_TIMEOUT || ret == VK_NOT_READY) {
		static uint32_t acquire_timeouts = 0;
		if ((acquire_timeouts++ % 60) == 0) {
			U_LOG_W("[per-session] acquire timed out (%d ms) - skipping frame (#1007, x%u)",
			        (int)(MULTI_ACQUIRE_TIMEOUT_NS / U_TIME_1MS_IN_NS), acquire_timeouts);
		}
		return;
	}
	if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
		U_LOG_W("[per-session] Swapchain out of date, recreating now");
		if (!recreate_session_swapchain(mc, vk)) {
			return; // deferred (#1007) or failed; flag set as needed
		}
		ct = mc->session_render.target;
		mc->session_render.swapchain_needs_recreate = false;

		// Retry acquire after recreation.
		// Accept VK_SUBOPTIMAL_KHR — the image IS acquired, it's just not
		// optimal (e.g. overlay window still resizing asynchronously).
		ret = comp_target_acquire(ct, &buffer_index);
		if (ret == VK_ERROR_SURFACE_LOST_KHR || ret == VK_ERROR_OUT_OF_DATE_KHR) {
			// Surface gone / still settling (Android background, #528):
			// skip this frame quietly, the target logs the transition.
			return;
		}
		if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
			U_LOG_E("[per-session] Failed to acquire after swapchain recreation: %s",
			        vk_result_string(ret));
			return;
		}
	} else if (ret == VK_ERROR_SURFACE_LOST_KHR) {
		// No live output surface (Android client backgrounded, #528): skip
		// quietly. The delivered frame is still retired by the caller, so
		// client frame pacing keeps flowing and xrWaitFrame never stalls.
		return;
	} else if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
		U_LOG_E("[per-session] Failed to acquire per-session target image: %s", vk_result_string(ret));
		return;
	}

	// Validate buffer_index is in range
	if (buffer_index >= mc->session_render.buffer_count) {
		U_LOG_E("[per-session] buffer_index %u out of range (max %u)", buffer_index, mc->session_render.buffer_count);
		return;
	}

#ifdef XRT_OS_ANDROID
	ts_acq1 = os_monotonic_get_ns(); // acquire done; command-buffer recording starts
#endif

	// Reset fence for current buffer
	ret = vk->vkResetFences(vk->device, 1, &mc->session_render.fences[buffer_index]);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to reset fence: %s", vk_result_string(ret));
		return;
	}

	// Get target framebuffer info
	uint32_t framebufferWidth = ct->width;
	uint32_t framebufferHeight = ct->height;
	VkFormat framebufferFormat = ct->format;

	// Set up viewport (fullscreen)
	VkRect2D viewport = {0};
	viewport.offset.x = 0;
	viewport.offset.y = 0;
	viewport.extent.width = framebufferWidth;
	viewport.extent.height = framebufferHeight;

	// Use pre-allocated command buffer for this swapchain image
	VkCommandBuffer cmd = mc->session_render.cmd_buffers[buffer_index];
	ret = vk->vkResetCommandBuffer(cmd, 0);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to reset command buffer: %s", vk_result_string(ret));
		return;
	}

	// Begin command buffer
	VkCommandBufferBeginInfo begin_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};

	ret = vk->vkBeginCommandBuffer(cmd, &begin_info);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to begin command buffer: %s", vk_result_string(ret));
		return;
	}

	// Workspace-minimized desktop canvas (#61): clear the swapchain image to black,
	// leave it in PRESENT_SRC_KHR (the layout submit_and_present's overlay composite
	// and present expect), then composite only the session-global overlays/cursor.
	if (force_black) {
		VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		VkImageMemoryBarrier to_dst = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .image = ct->images[buffer_index].handle,
		    .subresourceRange = range,
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         0, 0, NULL, 0, NULL, 1, &to_dst);

		VkClearColorValue black = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}};
		vk->vkCmdClearColorImage(cmd, ct->images[buffer_index].handle,
		                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);

		VkImageMemoryBarrier to_present = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .dstAccessMask = 0,
		    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		    .image = ct->images[buffer_index].handle,
		    .subresourceRange = range,
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1,
		                         &to_present);
		goto submit_and_present;
	}

	// #533: 2D is no longer a special-cased mono blit. Both 2D and 3D flow through
	// the unified atlas → display-processor path below. The app submits the active
	// mode's tiles (1 for 2D, 2 for 3D) with per-view imageRects; the runtime packs
	// them into a matching atlas (view_count×1) and hands it to the DP, which weaves
	// (hardware 3D) or shows the single tile flat (hardware 2D, mode_3d=false). The
	// window-space HUD is composited in the atlas path too (composite_layers_to_-
	// intermediate below), so it survives the unification. Content (tile count) and
	// hardware (mode_3d) are now fully decoupled — the old mono-blit branch is gone.

	// Unified display-processor path

	// Get the framebuffer for the current swapchain image
	VkFramebuffer framebuffer = VK_NULL_HANDLE;
	if (mc->session_render.framebuffers != NULL) {
		framebuffer = mc->session_render.framebuffers[buffer_index];
	}

	// Display processor path: blit source sub-regions into a tiled atlas,
	// then pass to the display processor for final output.
	// All display processors now accept atlas input with explicit tile params.
	if (mc->session_render.display_processor != NULL) {
		static bool dp_logged = false;
		if (!dp_logged) {
			U_LOG_W("[per-session] Vulkan display processor: input=%dx%d fmt=%d, fb=%ux%u fmt=%d",
			        imageWidth, imageHeight, imageFormat,
			        framebufferWidth, framebufferHeight, framebufferFormat);
			dp_logged = true;
		}

		// ================================================================
		// ATLAS INPUT PATH: blit eyes into tiled atlas image, then weave
		// with explicit pre/post layout barriers on the target image.
		// Tile layout comes from the active rendering mode (default 2x1
		// for stereo).
		// ================================================================
		{
			// The atlas grid (tile_columns × tile_rows) is the MODE's, clamped
			// to the submission — computed above (ADR-028, #553).

			// Determine blit sources — either composited overlay images or
			// direct swapchain sub-regions.
			VkImage blit_sources[XRT_MAX_VIEWS];
			uint32_t blit_arrays[XRT_MAX_VIEWS];
			int blit_off_x[XRT_MAX_VIEWS], blit_off_y[XRT_MAX_VIEWS];
			int blit_eye_w = imageWidth, blit_eye_h = imageHeight;
			bool blit_flip_y = layer->data.flip_y;
			VkImageLayout blit_src_old_layout = VK_IMAGE_LAYOUT_GENERAL;

			for (uint32_t v = 0; v < view_count; v++) {
				blit_sources[v] = viewImages[v];
				blit_arrays[v] = viewArrayIndices[v];
				blit_off_x[v] = viewOffsetX[v];
				blit_off_y[v] = viewOffsetY[v];
			}

			if (has_window_space_layers(mc)) {
				VkImageView comp_left = VK_NULL_HANDLE, comp_right = VK_NULL_HANDLE;
				if (composite_layers_to_intermediate(mc, vk, cmd, &comp_left, &comp_right)) {
					// Composite path currently supports 2 views
					uint32_t comp_count = view_count < 2 ? view_count : 2;
					for (uint32_t v = 0; v < comp_count; v++) {
						blit_sources[v] = mc->session_render.composite_images[v];
						blit_arrays[v] = 0;
						blit_off_x[v] = 0;
						blit_off_y[v] = 0;
					}
					blit_eye_w = (int)mc->session_render.composite_width;
					blit_eye_h = (int)mc->session_render.composite_height;
					blit_flip_y = false;
					blit_src_old_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				}
			}

			// Ensure atlas intermediate image exists (tile_columns*eye_w x tile_rows*eye_h)
			if (!ensure_session_atlas_image(mc, vk, blit_eye_w, blit_eye_h,
			                              tile_columns, tile_rows, imageFormat)) {
				U_LOG_E("[per-session] Failed to ensure atlas image");
				goto submit_and_present;
			}

			// Collect unique source images for barriers
			VkImage unique_sources[XRT_MAX_VIEWS];
			uint32_t unique_arrays[XRT_MAX_VIEWS];
			uint32_t unique_count = 0;
			for (uint32_t v = 0; v < view_count; v++) {
				bool found = false;
				for (uint32_t u = 0; u < unique_count; u++) {
					if (unique_sources[u] == blit_sources[v] &&
					    unique_arrays[u] == blit_arrays[v]) {
						found = true;
						break;
					}
				}
				if (!found) {
					unique_sources[unique_count] = blit_sources[v];
					unique_arrays[unique_count] = blit_arrays[v];
					unique_count++;
				}
			}

			// Pre-barriers: unique sources → TRANSFER_SRC, atlas → TRANSFER_DST
			VkImageMemoryBarrier pre_barriers[XRT_MAX_VIEWS + 1];
			uint32_t pre_count = 0;
			for (uint32_t u = 0; u < unique_count; u++) {
				pre_barriers[pre_count++] = (VkImageMemoryBarrier){
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = 0,
				    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
				    .oldLayout = blit_src_old_layout,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				    .image = unique_sources[u],
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, unique_arrays[u], 1},
				};
			}
			pre_barriers[pre_count++] = (VkImageMemoryBarrier){
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = 0,
			    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			    .image = mc->session_render.flip_sbs_image,
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
			};
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
			                         pre_count, pre_barriers);

			// Clear the atlas when the submission doesn't cover every tile (#48):
			// on a mode switch the grid can grow (e.g. → Quad 2x2) a frame before
			// the app catches up and submits all N views, leaving the surplus tiles
			// UNDEFINED → a one-frame magenta flash. Clear to opaque black so the
			// uncovered tiles are benign until the app fills them. Skipped in the
			// common fully-covered case to avoid a per-frame clear.
			if (view_count < tile_columns * tile_rows) {
				VkClearColorValue clear = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}};
				VkImageSubresourceRange clear_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				vk->vkCmdClearColorImage(cmd, mc->session_render.flip_sbs_image,
				                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &clear_range);
				// Order the clear before the per-tile blits (both TRANSFER writes to
				// the same image, overlapping regions).
				VkImageMemoryBarrier clear_barrier = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				    .image = mc->session_render.flip_sbs_image,
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &clear_barrier);
			}

			// Blit each view into its tile position in the atlas
			for (uint32_t v = 0; v < view_count; v++) {
				uint32_t tile_x, tile_y;
				u_tiling_view_origin(v, tile_columns, (uint32_t)blit_eye_w, (uint32_t)blit_eye_h,
				                     &tile_x, &tile_y);
				int src_top = blit_off_y[v] + (blit_flip_y ? blit_eye_h : 0);
				int src_bot = blit_off_y[v] + (blit_flip_y ? 0 : blit_eye_h);
				VkImageBlit blit = {
				    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, blit_arrays[v], 1},
				    .srcOffsets = {{blit_off_x[v], src_top, 0},
				                   {blit_off_x[v] + blit_eye_w, src_bot, 1}},
				    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
				    .dstOffsets = {{(int32_t)tile_x, (int32_t)tile_y, 0},
				                   {(int32_t)(tile_x + blit_eye_w), (int32_t)(tile_y + blit_eye_h), 1}},
				};
				vk->vkCmdBlitImage(cmd, blit_sources[v], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				                   mc->session_render.flip_sbs_image,
				                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				                   1, &blit, VK_FILTER_NEAREST);
			}

			// Post-barriers: unique sources → original layout, atlas → SHADER_READ_ONLY
			VkImageMemoryBarrier post_barriers[XRT_MAX_VIEWS + 1];
			uint32_t post_count = 0;
			for (uint32_t u = 0; u < unique_count; u++) {
				post_barriers[post_count++] = (VkImageMemoryBarrier){
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
				    .dstAccessMask = 0,
				    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				    .newLayout = blit_src_old_layout,
				    .image = unique_sources[u],
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, unique_arrays[u], 1},
				};
			}
			post_barriers[post_count++] = (VkImageMemoryBarrier){
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
			    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			    .image = mc->session_render.flip_sbs_image,
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
			};
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
			                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL,
			                         post_count, post_barriers);

			// Pre-weave barrier: target → COLOR_ATTACHMENT_OPTIMAL
			VkImageMemoryBarrier pre_weave = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = 0,
			    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			    .image = ct->images[buffer_index].handle,
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
			};
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			                         0, 0, NULL, 0, NULL, 1, &pre_weave);

			// Per-window weave phase (ADR-036 D6, #1033): tell the DP where
			// this session's window physically sits on the panel, so the
			// vendor weaver references the interlace phase to the window's
			// origin instead of assuming the panel's top-left. Without it a
			// side-by-side satellite pair weaves the right-hand window at the
			// left-hand phase and its 3D collapses. ADR-033 is unchanged —
			// this reports geometry; the weaver still owns all phase.
			update_window_screen_rect(mc);

			// Canvas sub-rect: a zone-3D layer (XR_DXR_display_zones, #568)
			// confines its woven output to a placement rect (e.g. the avatar's
			// bottom-75% tiger zone); the DP weaves into that band and clears
			// outside it transparent. A plain projection layer passes 0,0,0,0
			// → the DP fills the full target (unchanged for every other app).
			//
			// Computed here rather than at the process_atlas call below because
			// the compose-under backdrop has to be cut to the SAME rect (#174).
			int32_t canvas_x = 0, canvas_y = 0;
			uint32_t canvas_w = 0, canvas_h = 0;
			if (layer->data.type == XRT_LAYER_ZONE_3D) {
				const struct xrt_rect *zr = &layer->data.zone_3d.rect;
				canvas_x = zr->offset.w;
				canvas_y = zr->offset.h;
				canvas_w = (uint32_t)zr->extent.w;
				canvas_h = (uint32_t)zr->extent.h;
			}

#ifdef XRT_OS_ANDROID
			// #1073 T0 — compose-under background (base DP vtable slot 16).
			//
			// The weave picks a view per SUBPIXEL; RGBA carries one alpha per
			// PIXEL. On the avatar's silhouette and in the parallax
			// de-occlusion band no single alpha is correct, which is why the
			// post-weave gate leaves a chromatic fringe there no matter how it
			// is tuned. Windows and Linux resolve it before that collapse, by
			// compositing a background under each view and weaving an opaque
			// result. `set_background_2d` is the transport for exactly that —
			// implemented on D3D11/D3D12/GL/Metal/Linux-VK and, until now,
			// never called from comp_multi_* at all, i.e. never on Android.
			//
			// T0's producer is the runtime itself (a static colour/gradient):
			// no capture, no permissions, and enough for the band, which is
			// thin. T1 (MediaProjection) and T2 (vendor-privileged
			// captureDisplay) fill this same seam later.
			//
			// Cleared explicitly when off, so a session that stops being
			// transparent can never leave a stale view bound in the DP.
			if (mc->session_render.dp_transparent && comp_bg2d_enabled()) {
				// Where the backdrop must be cut from, in panel pixels. T2
				// sends a whole-panel capture while slot 16 promises the DP a
				// backdrop already in the region it will map onto, so the
				// receiver crops to this rect (#174); T0 draws its own
				// canvas-space backdrop and is unaffected.
				//
				// Derived by comp_bg2d_backdrop_source_rect() from the SAME
				// canvas rect handed to process_atlas below — one shared
				// mapping for both compositor paths, because deriving it
				// separately is how the in-process path came to stretch the
				// backdrop by target_h/canvas_h (#1101).
				//
				// The canvas rect is in TARGET pixels, and on Android OOP the
				// target IS the panel — which is also the fallback when no
				// window rect has been reported. That is not a corner case: in
				// overlay mode the surface belongs to the SERVICE, so the client
				// never calls updateWindowRect at all, and the weave likewise
				// treats the canvas offset as a panel coordinate (see the
				// screen-pos in HW_DBG_CNSDK). A reported rect wins, so a real
				// windowed session still offsets correctly.
				const uint32_t panel_w = mc->session_render.window_screen_disp_w != 0
				                             ? mc->session_render.window_screen_disp_w
				                             : framebufferWidth;
				const uint32_t panel_h = mc->session_render.window_screen_disp_h != 0
				                             ? mc->session_render.window_screen_disp_h
				                             : framebufferHeight;
				const uint32_t win_w = mc->session_render.window_screen_w != 0
				                           ? mc->session_render.window_screen_w
				                           : framebufferWidth;
				const uint32_t win_h = mc->session_render.window_screen_h != 0
				                           ? mc->session_render.window_screen_h
				                           : framebufferHeight;
				const struct xrt_rect window_on_panel = {
				    .offset = {.w = mc->session_render.window_screen_x,
				               .h = mc->session_render.window_screen_y},
				    .extent = {.w = (int)win_w, .h = (int)win_h},
				};
				const struct xrt_rect dp_canvas = {
				    .offset = {.w = canvas_x, .h = canvas_y},
				    .extent = {.w = (int)canvas_w, .h = (int)canvas_h},
				};
				struct xrt_rect canvas_on_panel = {0};
				VkImageView bg_view = VK_NULL_HANDLE;
				uint32_t bg_w = 0, bg_h = 0;
				if (comp_bg2d_backdrop_source_rect(&window_on_panel, &dp_canvas, &canvas_on_panel)) {
					bg_view =
					    comp_bg2d_ensure(&mc->session_render.bg2d, vk, mc->session_render.cmd_pool,
					                     &canvas_on_panel, panel_w, panel_h, &bg_w, &bg_h);
				}
				xrt_display_processor_set_background_2d(mc->session_render.display_processor,
				                                        bg_view, bg_w, bg_h);
			} else {
				xrt_display_processor_set_background_2d(mc->session_render.display_processor,
				                                        VK_NULL_HANDLE, 0, 0);
			}
#endif

			// Hand the DP the target swapchain image view BEFORE process_atlas.
			// A self-submitting DP (Leia CNSDK) builds its own destination
			// framebuffer and needs this view; without it get_or_create_weave_fb
			// bails ("no target view from compositor") and the weave is skipped
			// every frame → black. The in-process compositor already does this
			// (comp_vk_native_compositor.c); the OOP per-session path was missing
			// it — which is why in-process Leia 3D works but OOP was black. (#510 M2)
			xrt_display_processor_set_target_color_view(mc->session_render.display_processor,
			                                            ct->images[buffer_index].view);

#ifdef XRT_OS_ANDROID
			// #206 (per-session route): the measured weave->scanout residual,
			// per weave, exactly as the in-process route publishes it. The
			// weave start is stamped for this frame's presentID; the residual
			// comes back with a later frame's display timing. Unsmoothed; 0
			// (nothing measured within the last second) = the DP's default.
			if (debug_get_bool_option_android_oop_predicted_scanout()) {
				const uint64_t weave_start_ns = (uint64_t)os_monotonic_get_ns();
				// The vsync this present gets, on the panel's grid
				// (DXR_ANDROID_OOP_SCANOUT_GRID); without a grid yet, or with
				// the switch off, the residual last measured.
				static uint64_t prev_target_ns = 0;
				static uint64_t win_tgt_n = 0, win_tgt_same = 0, win_tgt_short = 0, win_tgt_skip = 0;
				uint64_t horizon_ns = 0;
				bool on_grid = false;
				if (debug_get_bool_option_android_oop_scanout_grid()) {
					const uint64_t target_ns = comp_target_swapchain_predict_scanout_ns(
					    ct, weave_start_ns, 1000ULL * U_TIME_1MS_IN_NS);
					if (target_ns > weave_start_ns) {
						horizon_ns = target_ns - weave_start_ns;
						on_grid = true;
						uint64_t a = 0, period = 0, mseq = 0;
						int64_t margin = 0;
						if (prev_target_ns != 0 &&
						    comp_target_swapchain_get_vsync_grid(ct, weave_start_ns,
						                                         1000ULL * U_TIME_1MS_IN_NS, &a, &period,
						                                         &margin, &mseq)) {
							const int64_t d = (int64_t)target_ns - (int64_t)prev_target_ns;
							win_tgt_n++;
							if (d < (int64_t)(period / 4) && d > -(int64_t)(period / 4)) {
								win_tgt_same++;
							} else if (d < (int64_t)(period - period / 8)) {
								win_tgt_short++;
							} else if (d > (int64_t)(period + period / 2)) {
								win_tgt_skip++;
							}
						}
						prev_target_ns = target_ns;
					}
				} else {
					comp_target_swapchain_mark_weave_start(ct, weave_start_ns);
				}
				if (!on_grid) {
					prev_target_ns = 0;
					horizon_ns = comp_target_swapchain_get_weave_to_scanout_ns(
					    ct, weave_start_ns, 1000ULL * U_TIME_1MS_IN_NS);
				}
				{
					// For the loop's phase lock (DXR_ANDROID_OOP_PHASE_LOCK).
					uint64_t a = 0, period = 0, mseq = 0;
					int64_t margin = 0;
					if (comp_target_swapchain_get_vsync_grid(ct, weave_start_ns, 250ULL * U_TIME_1MS_IN_NS,
					                                         &a, &period, &margin, &mseq)) {
						g_oop_grid.anchor_ns = a;
						g_oop_grid.period_ns = period;
						g_oop_grid.margin_ns = margin;
						g_oop_grid.margin_seq = mseq;
						g_oop_grid.at_ns = weave_start_ns;
					}
				}
				xrt_display_processor_vk_set_predicted_scanout(
				    (struct xrt_display_processor_vk *)mc->session_render.display_processor, horizon_ns);

				// One WARN when the first horizon goes out, then a 5 s summary
				// (never per frame): INFO, or WARN with the timing trace on.
				static bool first_logged = false;
				static uint64_t last_log_ns = 0, win_n = 0, win_sum = 0, win_min = UINT64_MAX, win_max = 0;
				static uint64_t win_unknown = 0;
				static uint64_t win_new = 0, win_repaint = 0;
				static int64_t win_c2w_sum = 0, win_c2w_min = INT64_MAX, win_c2w_max = 0;
				static int64_t win_margin_sum = 0, win_margin_min = INT64_MAX, win_margin_max = 0;
				static uint64_t win_margin_n = 0;
				if (mc->delivered.render_count == 0) {
					win_new++;
					if (mc->delivered.commit_ns != 0) {
						const int64_t c2w = (int64_t)weave_start_ns - mc->delivered.commit_ns;
						win_c2w_sum += c2w;
						win_c2w_min = c2w < win_c2w_min ? c2w : win_c2w_min;
						win_c2w_max = c2w > win_c2w_max ? c2w : win_c2w_max;
					}
				} else {
					win_repaint++;
				}
				{
					const int64_t m = comp_target_swapchain_get_last_present_margin_ns(ct);
					if (m >= 0) {
						win_margin_n++;
						win_margin_sum += m;
						win_margin_min = m < win_margin_min ? m : win_margin_min;
						win_margin_max = m > win_margin_max ? m : win_margin_max;
					}
				}
				if (horizon_ns != 0) {
					win_n++;
					win_sum += horizon_ns;
					win_min = horizon_ns < win_min ? horizon_ns : win_min;
					win_max = horizon_ns > win_max ? horizon_ns : win_max;
					if (!first_logged) {
						first_logged = true;
						U_LOG_W("#206: per-session (IPC client) route — first measured "
						        "weave->scanout residual %.1f ms published to the display "
						        "processor (debug.xrt.DXR_ANDROID_OOP_PREDICTED_SCANOUT=0 turns "
						        "it off)",
						        (double)horizon_ns / 1e6);
					}
				} else {
					win_unknown++;
				}
				if (weave_start_ns - last_log_ns > 5ULL * U_TIME_1S_IN_NS) {
					if (last_log_ns != 0) {
						char line[900];
						uint64_t ck_exact = 0, ck_late = 0, ck_early = 0;
						static uint64_t ck_prev[3] = {0, 0, 0};
						comp_target_swapchain_get_scanout_check(ct, &ck_exact, &ck_late, &ck_early);
						if (ck_exact + ck_late + ck_early < ck_prev[0] + ck_prev[1] + ck_prev[2]) {
							ck_prev[0] = ck_prev[1] = ck_prev[2] = 0; // a new swapchain counts from zero
						}
						const int n = snprintf(line, sizeof(line),
						         "#206: per-session route over 5 s — %" PRIu64 " weaves (%" PRIu64
						         " new frames, %" PRIu64 " repaints); weave->scanout residual mean %.1f "
						         "min %.1f max %.1f ms (%" PRIu64 " weave(s) with none); layer_commit -> "
						         "weave of that frame mean %.1f min %.1f max %.1f ms; present margin "
						         "mean %.1f min %.1f max %.1f ms (n %" PRIu64 ")",
						         win_new + win_repaint, win_new, win_repaint,
						         win_n ? (double)win_sum / (double)win_n / 1e6 : 0.0,
						         win_n ? (double)win_min / 1e6 : 0.0, (double)win_max / 1e6, win_unknown,
						         win_new ? (double)win_c2w_sum / (double)win_new / 1e6 : 0.0,
						         win_new ? (double)win_c2w_min / 1e6 : 0.0, (double)win_c2w_max / 1e6,
						         win_margin_n ? (double)win_margin_sum / (double)win_margin_n / 1e6 : 0.0,
						         win_margin_n ? (double)win_margin_min / 1e6 : 0.0,
						         (double)win_margin_max / 1e6, win_margin_n);
						if (n > 0 && (size_t)n < sizeof(line)) {
							snprintf(line + n, sizeof(line) - (size_t)n,
							         "; scan-out target %s: %" PRIu64 " consecutive pair(s), %" PRIu64
							         " less than a period apart, %" PRIu64 " on the same vsync, %" PRIu64
							         " more than a period apart; checked against display timing: %" PRIu64
							         " on the predicted vsync, %" PRIu64 " later, %" PRIu64
							         " earlier; loop %s, %" PRIu64 " wake(s) on the panel grid (mean shift %.2f "
							         "ms, phase %.2f ms after a vsync), %" PRIu64 " tick(s) skipped to drain the "
							         "present queue",
							         debug_get_bool_option_android_oop_scanout_grid()
							             ? "on the vsync grid"
							             : "= now + last residual",
							         win_tgt_n, win_tgt_short, win_tgt_same, win_tgt_skip,
							         ck_exact - ck_prev[0], ck_late - ck_prev[1], ck_early - ck_prev[2],
							         g_oop_grid.locked ? "phase-locked" : "free-running", g_oop_grid.wakes,
							         g_oop_grid.wakes
							             ? (double)g_oop_grid.shift_sum_ns / (double)g_oop_grid.wakes / 1e6
							             : 0.0,
							         (double)g_oop_grid.phase_ns / 1e6, g_oop_grid.drains);
						}
						ck_prev[0] = ck_exact;
						ck_prev[1] = ck_late;
						ck_prev[2] = ck_early;
						win_tgt_n = win_tgt_same = win_tgt_short = win_tgt_skip = 0;
						g_oop_grid.wakes = 0;
						g_oop_grid.shift_sum_ns = 0;
						g_oop_grid.drains = 0;
						if (debug_get_bool_option_android_oop_timing_trace()) {
							U_LOG_W("%s", line);
						} else {
							U_LOG_I("%s", line);
						}
					}
					last_log_ns = weave_start_ns;
					win_n = win_sum = win_max = win_unknown = 0;
					win_min = UINT64_MAX;
					win_new = win_repaint = win_margin_n = 0;
					win_c2w_sum = win_c2w_max = win_margin_sum = win_margin_max = 0;
					win_c2w_min = win_margin_min = INT64_MAX;
				}
			}
#endif

			// Call display processor with atlas input
			xrt_display_processor_process_atlas(
			    mc->session_render.display_processor, cmd,
			    (VkImage_XDP)mc->session_render.flip_sbs_image, // atlas image (for copy/blit)
			    mc->session_render.flip_sbs_view,  // atlas view (tiled views)
			    (uint32_t)blit_eye_w,              // per-view width
			    (uint32_t)blit_eye_h,              // per-view height
			    tile_columns,                       // tile layout columns
			    tile_rows,                          // tile layout rows
			    (VkFormat_XDP)imageFormat,
			    framebuffer,
			    (VkImage_XDP)ct->images[buffer_index].handle,
			    framebufferWidth, framebufferHeight,
			    (VkFormat_XDP)framebufferFormat,
			    canvas_x, canvas_y, canvas_w, canvas_h);

			// Composite LOCAL_2D layers (e.g. the avatar speech bubble in the
			// top-25% 2D band, #568) into the woven target. Post-weave so they
			// land in the 2D regions the DP left transparent; the target stays
			// in COLOR_ATTACHMENT for the post-weave barrier below.
			composite_local_2d_layers(mc, vk, cmd, ct->images[buffer_index].handle,
			                          framebufferWidth, framebufferHeight);

			// Post-weave barrier: target → PRESENT_SRC_KHR (for HUD overlay + present)
			VkImageMemoryBarrier post_weave = {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			    .dstAccessMask = 0,
			    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			    .image = ct->images[buffer_index].handle,
			    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
			};
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			                         0, 0, NULL, 0, NULL, 1, &post_weave);

			goto submit_and_present;
		}

	}

submit_and_present:
	// HUD overlay (post-weave, always readable).
	// Render for all per-session windows (self-owned and app-provided),
	// matching the D3D11 compositor which renders HUD for all sessions.
	// A minimized client (#61) shows neither the app HUD nor its own title pill
	// over the black desktop canvas — only the session-global overlays/cursor.
	if (!force_black) {
		session_render_hud_overlay(mc, vk, cmd, ct->images[buffer_index].handle,
		                           ct->images[buffer_index].view,
		                           framebufferWidth, framebufferHeight);

		// Workspace chrome (per-client title pill), composited post-weave over the
		// HUD, flat (#48). A no-op when no chrome is registered for this client.
		session_render_chrome_overlay(mc, vk, cmd, ct->images[buffer_index].handle,
		                              ct->images[buffer_index].view,
		                              framebufferWidth, framebufferHeight);
	}

	// Session-global overlays (taskbar/launcher z=0) and the cursor (topmost) —
	// these stay visible even for a minimized client so the taskbar persists.
	session_render_workspace_overlays(mc, vk, cmd, ct->images[buffer_index].handle,
	                                  ct->images[buffer_index].view,
	                                  framebufferWidth, framebufferHeight);
	session_render_workspace_cursor(mc, vk, cmd, ct->images[buffer_index].handle,
	                                ct->images[buffer_index].view,
	                                framebufferWidth, framebufferHeight);

	// End command buffer
	ret = vk->vkEndCommandBuffer(cmd);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to end command buffer: %s", vk_result_string(ret));
		return;
	}

	// Submit command buffer with fence for async completion.
	// Wait on present_complete (signaled by vkAcquireNextImageKHR) before writing
	// to the swapchain image, and signal render_complete for comp_target_present.
	VkSemaphore wait_sem = ct->semaphores.present_complete;
	VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSemaphore signal_sem = ct->semaphores.render_complete;
	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = (wait_sem != VK_NULL_HANDLE) ? 1 : 0,
	    .pWaitSemaphores = (wait_sem != VK_NULL_HANDLE) ? &wait_sem : NULL,
	    .pWaitDstStageMask = (wait_sem != VK_NULL_HANDLE) ? &wait_stage : NULL,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	    .signalSemaphoreCount = (signal_sem != VK_NULL_HANDLE) ? 1 : 0,
	    .pSignalSemaphores = (signal_sem != VK_NULL_HANDLE) ? &signal_sem : NULL,
	};

#ifdef XRT_OS_ANDROID
	ts_submit0 = os_monotonic_get_ns(); // record (per-tile blit + weave + overlays) done
#endif
	// VkQueue is externally synchronized, and it is no longer this thread's alone:
	// an XR_DXR_weave present-owner submits its synchronous weave on the same queue
	// from its IPC handler thread (#1036). comp_target_present already takes this
	// lock internally (comp_target_swapchain.c); the submit had been missing it.
	vk_queue_lock(vk->main_queue);
	ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit_info, mc->session_render.fences[buffer_index]);
	vk_queue_unlock(vk->main_queue);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to submit per-session render: %s", vk_result_string(ret));
		return;
	}
#ifdef XRT_OS_ANDROID
	ts_submit1 = os_monotonic_get_ns(); // submit returned; GPU wait starts
#endif

	// CRITICAL: the compositor's GPU read of the app's shared images (and reuse of
	// the single atlas/intermediate images) must complete before the next frame
	// overwrites them. With cross-device external memory sharing (null compositor +
	// VK app) there is no GPU-level sync between Device A (compositor) and Device B
	// (app): a still-in-flight read when the app starts writing the same images
	// causes VK_ERROR_DEVICE_LOST on Intel. GL apps don't hit this (implicit sync).
	//
	// Two ways to provide that guarantee:
	//  - Synchronous (default off Android / all other platforms): block here on the
	//    fence, so the read is done before this function returns.
	//  - Deferred-by-one-frame (#663, Android default): present now (GPU-ordered by
	//    the render_complete semaphore) and wait for THIS fence at the TOP of the
	//    next frame, before that frame records/submits any work that reuses the
	//    images. Either way the previous frame's GPU read is guaranteed complete
	//    before reuse; the deferred form just lets the weave overlap the pacing
	//    sleep so the GPU stays clocked (see DXR_ANDROID_PIPELINE_WEAVE). Pipeline
	//    depth is exactly 1, so no extra image buffering is required.
	bool defer_fence_wait = false;
#ifdef XRT_OS_ANDROID
	defer_fence_wait = debug_get_bool_option_android_pipeline_weave();
#endif

	if (defer_fence_wait) {
		// Hand the fence to the next frame's top-of-loop deferred wait.
		mc->session_render.fenced_buffer = (int32_t)buffer_index;
	} else {
		// Bounded (#1007). On expiry, hand the fence to the next frame's
		// top-of-loop wait (exactly the deferred-by-one form above), which
		// applies the per-client stall deadline; present still goes ahead -
		// it is GPU-ordered by render_complete.
		ret = multi_wait_fences_bounded(vk, 1, &mc->session_render.fences[buffer_index],
		                                MULTI_FENCE_DEADLINE_NS, "per-session render");
		if (ret == VK_TIMEOUT) {
			mc->session_render.fenced_buffer = (int32_t)buffer_index;
		} else {
			if (ret != VK_SUCCESS) {
				U_LOG_E("[per-session] Failed to wait for render fence: %s", vk_result_string(ret));
			}
			mc->session_render.fenced_buffer = -1; // Fence already waited
		}
	}

#ifdef XRT_OS_ANDROID
	// With pipelining this marks "submitted + presented" (the GPU weave finishes
	// asynchronously and is awaited at the next frame's top); without it, the GPU
	// weave is already complete here. Either way it bounds the synchronous portion.
	ts_gpu1 = os_monotonic_get_ns();
#endif

	// Present the image (GPU work is complete, semaphore already signaled)
	ret = comp_target_present(ct, vk->main_queue->queue, buffer_index, 0, display_time_ns, 0);
	if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
		U_LOG_W("[per-session] Present returned OUT_OF_DATE, flagging for recreation");
		mc->session_render.swapchain_needs_recreate = true;
	} else if (ret == VK_ERROR_SURFACE_LOST_KHR) {
		// Surface died mid-frame (Android background, #528). Do NOT flag a
		// recreate — the swapchain can't be rebuilt on a dead surface; the
		// next acquire's surface sync tears the target down and pauses
		// presents until the client passes a replacement surface.
		U_LOG_W("[per-session] Present returned SURFACE_LOST, waiting for a new surface");
	} else if (ret == VK_SUBOPTIMAL_KHR) {
		// Presentation succeeded — swapchain size differs from surface but content is shown.
	} else if (ret != VK_SUCCESS) {
		U_LOG_E("[per-session] Failed to present per-session target: %s", vk_result_string(ret));
	}

#ifdef XRT_OS_ANDROID
	// Throttled per-stage split of the present loop (#663). One line every 120
	// frames (never per-frame — see CLAUDE.md debug-logging rules). Lets the app's
	// ~12–18 ms "end" phase be attributed: acquire (FIFO/double-buffer stall) vs
	// record(+weave CPU) vs gpu_wait (synchronous weave GPU) vs present.
	if (debug_get_bool_option_android_present_ts()) {
		static uint32_t ts_frame_count = 0;
		if ((ts_frame_count++ % 120) == 0 && ts_acq0 != 0 && ts_gpu1 != 0) {
			int64_t t_acquire = ts_acq1 - ts_acq0;
			int64_t t_record = ts_submit0 - ts_acq1;
			int64_t t_submit = ts_submit1 - ts_submit0;
			int64_t t_gpu_wait = ts_gpu1 - ts_submit1;
			int64_t t_present = os_monotonic_get_ns() - ts_gpu1;
			int64_t t_total = os_monotonic_get_ns() - ts_entry;
			U_LOG_W("OOP_PRESENT_TS frame %u | acquire %.2f + record %.2f + submit %.2f + "
			        "gpu_wait %.2f + present %.2f = total %.2f ms",
			        ts_frame_count - 1, t_acquire / 1e6, t_record / 1e6, t_submit / 1e6,
			        t_gpu_wait / 1e6, t_present / 1e6, t_total / 1e6);
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	// Signal WM_PAINT handler that frame is done
	if (mc->session_render.owns_window && mc->session_render.own_window != NULL) {
		comp_d3d11_window_signal_paint_done(mc->session_render.own_window);
	}
#endif

}
#endif // COMP_MULTI_PER_SESSION_TARGET

#ifdef COMP_MULTI_SHARED_SURFACE
/*
 * ============================================================================
 * Shared spatial surface (#59) — the macOS analogue of the Windows D3D11
 * monolith (comp_d3d11_service.cpp::multi_compositor_render).
 *
 * Instead of one NSWindow per client, the service owns ONE full-screen window
 * and composites every client app into ONE combined stereo atlas at its 3D
 * pose, then performs ONE display-processor weave and ONE present. M1: flat
 * (window at panel depth, each client's internal stereo preserved). M2 adds
 * per-eye parallax; M3 adds chrome/cursor/overlays floating above each window.
 * ============================================================================
 */

/*!
 * #1006 / R2: may the shared DP exist right now? Always on macOS / desktop
 * Linux. On Android the vendor SDK may allow only ONE core per process (risk R2
 * of the overlay plan), so the shared DP is created only once no per-session DP
 * is alive in THIS process — a satellite's DP is in another process and does not
 * count. A paused per-session DP still counts: it is cached, not released, until
 * its client goes (leia-plugin#39).
 */
static bool
shared_dp_allowed(struct multi_system_compositor *msc)
{
#ifdef COMP_MULTI_PER_SESSION_TARGET
	uint32_t alive = 0;
	for (size_t k = 0; k < ARRAY_SIZE(msc->render_set); k++) {
		struct multi_compositor *mc = msc->render_set[k];
		if (mc != NULL && mc->session_render.display_processor != NULL) {
			alive++;
		}
	}
	if (alive > 0) {
		if (!msc->shared_dp_deferred_logged) {
			msc->shared_dp_deferred_logged = true;
			U_LOG_W(
			    "[#1006] shared display processor DEFERRED: %u per-session DP(s) still alive in this "
			    "process (R2: one vendor core per process) - compositing unwoven until they go",
			    alive);
		}
		return false;
	}
	msc->shared_dp_deferred_logged = false;
#else
	(void)msc;
#endif
	return true;
}

/*!
 * Create the one shared display processor if it does not exist yet and is
 * allowed to (@ref shared_dp_allowed). Needs the shared command pool and target
 * (for the format). Idempotent; cheap when the DP exists.
 */
static void
shared_ensure_dp(struct multi_system_compositor *msc, struct vk_bundle *vk)
{
	if (msc->shared_dp != NULL || msc->shared_target == NULL || msc->shared_cmd_pool == VK_NULL_HANDLE) {
		return;
	}
	xrt_dp_factory_vk_fn_t factory = (xrt_dp_factory_vk_fn_t)msc->base.info.dp_factory_vk;
	if (factory == NULL || !shared_dp_allowed(msc)) {
		return;
	}
	xrt_result_t dp_ret = multi_dp_factory_create(factory,                                 //
	                                              vk,                                      // vk_bundle
	                                              (void *)(uintptr_t)msc->shared_cmd_pool, // cmd_pool
	                                              NULL, // window_handle (service-owned)
	                                              (int32_t)msc->shared_target->format, // target_format
	                                              &msc->shared_dp);
	if (dp_ret != XRT_SUCCESS) {
		U_LOG_W("[#59] shared DP factory failed: %d (no weave)", dp_ret);
		msc->shared_dp = NULL;
	} else {
		msc->shared_dp_visibility = MULTI_DP_VIS_UNKNOWN;
		U_LOG_W("[#59] created shared display processor");
	}
}

#ifdef COMP_MULTI_PER_SESSION_TARGET
/*!
 * #1006 Android overlay deactivate: release the shared TARGET (the swapchain on
 * the controller's surface) and everything sized to it, so a per-session target
 * may claim the process-global window again without
 * VK_ERROR_NATIVE_WINDOW_IN_USE_KHR. Keeps the DP (paused by the convergence
 * pass, never destroyed — leia-plugin#39), the command pool it borrows and the
 * atlas. The next activate rebuilds the target lazily.
 */
static void
shared_target_release(struct multi_system_compositor *msc, struct vk_bundle *vk)
{
	if (!msc->shared_surface_initialized && msc->shared_target == NULL) {
		return;
	}
	if (vk != NULL &&
	    multi_drain_main_queue_bounded(vk, MULTI_FENCE_DEADLINE_NS, "shared_target_release") == VK_TIMEOUT) {
		U_LOG_E("[#1006] shared target release: GPU still busy - leaking its per-image objects");
		vk = NULL;
	}
	if (vk != NULL && msc->shared_fences != NULL) {
		for (uint32_t i = 0; i < msc->shared_buffer_count; i++) {
			if (msc->shared_fences[i] != VK_NULL_HANDLE) {
				vk->vkDestroyFence(vk->device, msc->shared_fences[i], NULL);
			}
		}
	}
	free(msc->shared_fences);
	msc->shared_fences = NULL;
	if (vk != NULL && msc->shared_cmd_buffers != NULL && msc->shared_cmd_pool != VK_NULL_HANDLE &&
	    msc->shared_buffer_count > 0) {
		vk->vkFreeCommandBuffers(vk->device, msc->shared_cmd_pool, msc->shared_buffer_count,
		                         msc->shared_cmd_buffers);
	}
	free(msc->shared_cmd_buffers);
	msc->shared_cmd_buffers = NULL;
	if (vk != NULL && msc->shared_framebuffers != NULL) {
		for (uint32_t i = 0; i < msc->shared_buffer_count; i++) {
			if (msc->shared_framebuffers[i] != VK_NULL_HANDLE) {
				vk->vkDestroyFramebuffer(vk->device, msc->shared_framebuffers[i], NULL);
			}
		}
	}
	free(msc->shared_framebuffers);
	msc->shared_framebuffers = NULL;
	if (vk != NULL && msc->shared_render_pass != VK_NULL_HANDLE) {
		vk->vkDestroyRenderPass(vk->device, msc->shared_render_pass, NULL);
		msc->shared_render_pass = VK_NULL_HANDLE;
	}
	msc->shared_buffer_count = 0;
	msc->shared_fenced_buffer = -1;
	msc->shared_gpu_stalled = false;
	if (msc->shared_target != NULL && msc->target_service != NULL) {
		comp_target_service_destroy(msc->target_service, &msc->shared_target);
	}
	msc->shared_surface_initialized = false;
	msc->shared_window_visible = false;
	U_LOG_W("[#1006] shared target released (overlay off); shared DP kept, paused");
}
#endif

/*!
 * Lazily create the one shared full-screen target, its render rings, and the
 * one display processor. Mirrors multi_compositor_init_session_render but the
 * resources live on the multi_system_compositor (not a client).
 */
static bool
shared_surface_init(struct multi_system_compositor *msc, struct vk_bundle *vk)
{
	if (msc->shared_surface_initialized) {
		return true;
	}
	if (msc->target_service == NULL) {
		U_LOG_E("[#59] no target service for shared surface");
		return false;
	}
	// A failed window create (no X server / display) is retried with a back-off
	// instead of every compositor frame, which flooded the log at panel rate.
	if (msc->shared_init_retry_ns != 0 && os_monotonic_get_ns() < msc->shared_init_retry_ns) {
		return false;
	}

	// macOS: the service creates + owns the full-screen NSWindow; the handle arg
	// is ignored (null_target_service_create_from_window_macos). Desktop Linux
	// (#710): the service owns an X11 window too, and the handle slot carries
	// the panel placement (null_target_service_create_from_window_linux) — the
	// panel origin lives on THIS info, filled from the plug-in after the null
	// compositor was created.
	void *window_arg = NULL;
#if defined(XRT_HAVE_COMP_LINUX_WINDOW)
	struct comp_window_linux_placement place = {
	    .screen_left = msc->base.info.display_screen_left,
	    .screen_top = msc->base.info.display_screen_top,
	    .width = msc->base.info.display_pixel_width,
	    .height = msc->base.info.display_pixel_height,
	};
	window_arg = &place;
#endif
	xrt_result_t ret = comp_target_service_create(msc->target_service, window_arg, &msc->shared_target);
	if (ret != XRT_SUCCESS || msc->shared_target == NULL) {
		U_LOG_E("[#59] failed to create shared full-screen target: %d (retrying in 5 s)", ret);
		msc->shared_init_retry_ns = os_monotonic_get_ns() + (int64_t)5 * U_TIME_1S_IN_NS;
		return false;
	}
	msc->shared_init_retry_ns = 0;
	struct comp_target *ct = msc->shared_target;
	U_LOG_W("[#59] created shared full-screen target %ux%u fmt=%d (%u images)", ct->width, ct->height,
	        ct->format, ct->image_count);

	uint32_t image_count = ct->image_count;

	// Command pool + per-image command buffers + fences (signaled). The pool is
	// lent to the DP (vk_cmd_pool), so it lives as long as the DP: an Android
	// overlay deactivate releases the target but keeps the pool (#1006).
	VkResult vr;
	if (msc->shared_cmd_pool == VK_NULL_HANDLE) {
		VkCommandPoolCreateInfo pool_info = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		    .queueFamilyIndex = vk->main_queue->family_index,
		    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		};
		vr = vk->vkCreateCommandPool(vk->device, &pool_info, NULL, &msc->shared_cmd_pool);
		if (vr != VK_SUCCESS) {
			U_LOG_E("[#59] failed to create shared command pool: %d", vr);
			return false;
		}
	}

	msc->shared_cmd_buffers = U_TYPED_ARRAY_CALLOC(VkCommandBuffer, image_count);
	msc->shared_fences = U_TYPED_ARRAY_CALLOC(VkFence, image_count);
	if (msc->shared_cmd_buffers == NULL || msc->shared_fences == NULL) {
		U_LOG_E("[#59] failed to allocate shared cmd/fence arrays");
		return false;
	}

	VkCommandBufferAllocateInfo cb_alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = msc->shared_cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = image_count,
	};
	vr = vk->vkAllocateCommandBuffers(vk->device, &cb_alloc_info, msc->shared_cmd_buffers);
	if (vr != VK_SUCCESS) {
		U_LOG_E("[#59] failed to allocate shared command buffers: %d", vr);
		return false;
	}

	VkFenceCreateInfo fence_info = {
	    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
	    .flags = VK_FENCE_CREATE_SIGNALED_BIT,
	};
	for (uint32_t i = 0; i < image_count; i++) {
		vr = vk->vkCreateFence(vk->device, &fence_info, NULL, &msc->shared_fences[i]);
		if (vr != VK_SUCCESS) {
			U_LOG_E("[#59] failed to create shared fence %u: %d", i, vr);
			return false;
		}
	}
	msc->shared_buffer_count = image_count;
	msc->shared_fenced_buffer = -1;

	// Render pass (single color attachment) + framebuffers — used by a
	// self-submitting DP that targets the swapchain image (matches per-session).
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
	vr = vk->vkCreateRenderPass(vk->device, &rp_info, NULL, &msc->shared_render_pass);
	if (vr == VK_SUCCESS) {
		msc->shared_framebuffers = U_TYPED_ARRAY_CALLOC(VkFramebuffer, image_count);
		if (msc->shared_framebuffers != NULL) {
			for (uint32_t i = 0; i < image_count; i++) {
				VkFramebufferCreateInfo fb_info = {
				    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
				    .renderPass = msc->shared_render_pass,
				    .attachmentCount = 1,
				    .pAttachments = &ct->images[i].view,
				    .width = ct->width,
				    .height = ct->height,
				    .layers = 1,
				};
				if (vk->vkCreateFramebuffer(vk->device, &fb_info, NULL,
				                            &msc->shared_framebuffers[i]) != VK_SUCCESS) {
					msc->shared_framebuffers[i] = VK_NULL_HANDLE;
				}
			}
		}
	}

	// The one display processor that weaves the combined atlas. Kept across
	// an Android overlay deactivate/reactivate (paused, never destroyed — CNSDK
	// release can hang, leia-plugin#39), so only create it once.
	shared_ensure_dp(msc, vk);

	msc->shared_surface_initialized = true;
	U_LOG_W("[#59] shared surface initialized");
	return true;
}

/*!
 * Tear down everything shared_surface_init / shared_ensure_atlas /
 * shared_ensure_chrome_blend created. Called from system_compositor_destroy once
 * the render thread has stopped, while the Vulkan device (owned by the native
 * compositor) and the target service are both still alive. Mirrors the per-session
 * fini ordering in multi_compositor_destroy. Idempotent: every handle is checked
 * and cleared so a second call is a no-op.
 */
static void
shared_surface_fini(struct multi_system_compositor *msc)
{
	struct vk_bundle *vk = (msc->target_service != NULL) ? comp_target_service_get_vk(msc->target_service) : NULL;

	// The render thread is stopped, but the last present's GPU work may still be
	// in flight; wait before destroying anything it could reference. Bounded
	// (#1007, was vkDeviceWaitIdle): drain the main queue, which is where every
	// shared-surface submit and present went. If it does not drain, LEAK the
	// Vulkan objects (vk = NULL skips every destroy below) rather than free
	// memory a wedged GPU may still touch.
	if (vk != NULL) {
		if (multi_drain_main_queue_bounded(vk, MULTI_FENCE_DEADLINE_NS, "shared_surface_fini") == VK_TIMEOUT) {
			U_LOG_E(
			    "[#59] shared_surface_fini: GPU still busy - leaking shared-surface Vulkan objects "
			    "(#1007)");
			vk = NULL;
		}
	}

	// Display processor first (owns any vendor SDK handles); NULLs the pointer.
	if (msc->shared_dp != NULL) {
		xrt_display_processor_destroy(&msc->shared_dp);
	}

	// M3 decorations: the atlas-wide framebuffer references the blend's render
	// pass, so destroy the framebuffer before the blend pipeline.
	if (vk != NULL && msc->shared_atlas_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, msc->shared_atlas_fb, NULL);
		msc->shared_atlas_fb = VK_NULL_HANDLE;
		msc->shared_atlas_fb_view = VK_NULL_HANDLE;
	}
	if (vk != NULL && msc->shared_chrome_blend_initialized) {
		vk_hud_blend_fini(&msc->shared_chrome_blend, vk);
		msc->shared_chrome_blend_initialized = false;
	}
	// #1795 honest-decoration target: same order (framebuffer before pipelines).
	if (vk != NULL && msc->shared_atlas_deco_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, msc->shared_atlas_deco_fb, NULL);
		msc->shared_atlas_deco_fb = VK_NULL_HANDLE;
		msc->shared_atlas_deco_fb_view = VK_NULL_HANDLE;
	}
	if (vk != NULL && msc->shared_deco_blend_initialized) {
		vk_hud_blend_fini(&msc->shared_deco_blend, vk);
		msc->shared_deco_blend_initialized = false;
	}
	if (vk != NULL && msc->shared_deco_content_blend_initialized) {
		comp_multi_content_blend_fini(&msc->shared_deco_content_blend, vk);
		msc->shared_deco_content_blend_initialized = false;
	}
	// Task 9 content composite: owns its own render pass + pipeline (no fb).
	if (vk != NULL && msc->shared_content_blend_initialized) {
		comp_multi_content_blend_fini(&msc->shared_content_blend, vk);
		msc->shared_content_blend_initialized = false;
	}

	// The one combined stereo atlas (view + image + memory).
	if (vk != NULL && msc->shared_atlas_initialized) {
		if (msc->shared_atlas_deco_view != VK_NULL_HANDLE)
			vk->vkDestroyImageView(vk->device, msc->shared_atlas_deco_view, NULL);
		msc->shared_atlas_deco_view = VK_NULL_HANDLE;
		msc->shared_atlas_deco_format = VK_FORMAT_UNDEFINED;
		if (msc->shared_atlas_view != VK_NULL_HANDLE)
			vk->vkDestroyImageView(vk->device, msc->shared_atlas_view, NULL);
		if (msc->shared_atlas_image != VK_NULL_HANDLE)
			vk->vkDestroyImage(vk->device, msc->shared_atlas_image, NULL);
		if (msc->shared_atlas_memory != VK_NULL_HANDLE)
			vk->vkFreeMemory(vk->device, msc->shared_atlas_memory, NULL);
		msc->shared_atlas_view = VK_NULL_HANDLE;
		msc->shared_atlas_image = VK_NULL_HANDLE;
		msc->shared_atlas_memory = VK_NULL_HANDLE;
		msc->shared_atlas_initialized = false;
	}

	// Per-image render rings: fences, framebuffers, render pass, command pool.
	if (vk != NULL && msc->shared_fences != NULL) {
		for (uint32_t i = 0; i < msc->shared_buffer_count; i++) {
			if (msc->shared_fences[i] != VK_NULL_HANDLE)
				vk->vkDestroyFence(vk->device, msc->shared_fences[i], NULL);
		}
	}
	free(msc->shared_fences);
	msc->shared_fences = NULL;

	// Command buffers are freed when the pool is destroyed below; just drop the array.
	free(msc->shared_cmd_buffers);
	msc->shared_cmd_buffers = NULL;

	if (vk != NULL && msc->shared_framebuffers != NULL) {
		for (uint32_t i = 0; i < msc->shared_buffer_count; i++) {
			if (msc->shared_framebuffers[i] != VK_NULL_HANDLE)
				vk->vkDestroyFramebuffer(vk->device, msc->shared_framebuffers[i], NULL);
		}
	}
	free(msc->shared_framebuffers);
	msc->shared_framebuffers = NULL;

	if (vk != NULL && msc->shared_render_pass != VK_NULL_HANDLE) {
		vk->vkDestroyRenderPass(vk->device, msc->shared_render_pass, NULL);
		msc->shared_render_pass = VK_NULL_HANDLE;
	}
	if (vk != NULL && msc->shared_cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, msc->shared_cmd_pool, NULL);
		msc->shared_cmd_pool = VK_NULL_HANDLE;
	}
	msc->shared_buffer_count = 0;
	msc->shared_fenced_buffer = -1;

	// The one full-screen NSWindow target (created + owned via the target service).
	if (msc->shared_target != NULL && msc->target_service != NULL) {
		comp_target_service_destroy(msc->target_service, &msc->shared_target);
	}

	msc->shared_surface_initialized = false;
}

//! #1795: the `_SRGB` sibling of an 8-bit colour format (itself if already
//! `_SRGB`), VK_FORMAT_UNDEFINED if it has none.
static VkFormat
shared_srgb_sibling(VkFormat f)
{
	switch (f) {
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
	default: return VK_FORMAT_UNDEFINED;
	}
}

static inline bool
shared_format_is_srgb(VkFormat f)
{
	return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB;
}

/*!
 * #1795: the `_SRGB` view format the decoration pass should render the atlas
 * through, or VK_FORMAT_UNDEFINED when the atlas needs no separate view (it is
 * `_SRGB` already) or must stay legacy (the ADR-044 hatch, an earlier failure,
 * a format with no `_SRGB` sibling, or a sibling that cannot be a blended
 * colour attachment on this device).
 */
static VkFormat
shared_honest_deco_format(struct multi_system_compositor *msc, struct vk_bundle *vk, VkFormat atlas_fmt)
{
	if (u_color_legacy_unorm_encoded() || msc->shared_deco_honest_failed || shared_format_is_srgb(atlas_fmt)) {
		return VK_FORMAT_UNDEFINED;
	}
	VkFormat srgb = shared_srgb_sibling(atlas_fmt);
	if (srgb == VK_FORMAT_UNDEFINED) {
		return VK_FORMAT_UNDEFINED;
	}
	VkFormatProperties props = {0};
	vk->vkGetPhysicalDeviceFormatProperties(vk->physical_device, srgb, &props);
	const VkFormatFeatureFlags need =
	    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
	if ((props.optimalTilingFeatures & need) != need) {
		return VK_FORMAT_UNDEFINED;
	}
	return srgb;
}

/*!
 * #1795: create the atlas image in @p format, MUTABLE_FORMAT with
 * {@p format, @p srgb} as its view-format list, so an `_SRGB` view of the
 * encoded atlas is legal. Cleans up after itself on failure.
 */
static VkResult
shared_create_mutable_atlas(struct vk_bundle *vk,
                            VkExtent2D extent,
                            VkFormat format,
                            VkFormat srgb,
                            VkImageUsageFlags usage,
                            VkDeviceMemory *out_mem,
                            VkImage *out_image)
{
	VkFormat view_formats[2] = {format, srgb};
	VkImageFormatListCreateInfoKHR fmt_list = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR,
	    .viewFormatCount = 2,
	    .pViewFormats = view_formats,
	};
	VkImageCreateInfo ici = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    // The list is an optimisation hint; MUTABLE_FORMAT alone makes the view legal.
	    .pNext = vk->has_KHR_image_format_list ? &fmt_list : NULL,
	    .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = format,
	    .extent = {extent.width, extent.height, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = usage,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkImage image = VK_NULL_HANDLE;
	VkResult ret = vk->vkCreateImage(vk->device, &ici, NULL, &image);
	if (ret != VK_SUCCESS) {
		return ret;
	}
	VkMemoryRequirements reqs = {0};
	vk->vkGetImageMemoryRequirements(vk->device, image, &reqs);
	VkDeviceMemory mem = VK_NULL_HANDLE;
	ret = vk_alloc_and_bind_image_memory(vk, image, &reqs, NULL, __func__, &mem);
	if (ret != VK_SUCCESS) {
		vk->vkDestroyImage(vk->device, image, NULL);
		return ret;
	}
	*out_mem = mem;
	*out_image = image;
	return VK_SUCCESS;
}

/*!
 * Ensure the one combined stereo atlas exists at (tile_columns*eye_w) × eye_h.
 */
static bool
shared_ensure_atlas(struct multi_system_compositor *msc,
                    struct vk_bundle *vk,
                    int eye_w,
                    int eye_h,
                    uint32_t tile_columns,
                    VkFormat format)
{
	int atlas_w = (int)tile_columns * eye_w;
	int atlas_h = eye_h;
	if (msc->shared_atlas_initialized && msc->shared_atlas_w == atlas_w && msc->shared_atlas_h == atlas_h &&
	    msc->shared_atlas_format == format) {
		return true;
	}
	if (msc->shared_atlas_initialized) {
		// The atlas framebuffers are rebuilt lazily, keyed on the view HANDLE —
		// but a freshly created view can come back with the very handle value
		// of the one destroyed below, and then the key matches and the old
		// framebuffer (old extent, destroyed attachment) is reused: garbage
		// on screen. Only reachable when the atlas is RESIZED, which the macOS
		// / Linux fixed window never does and an Android overlay does on
		// rotation (#1006). So drop both framebuffers explicitly here.
		if (msc->shared_atlas_fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, msc->shared_atlas_fb, NULL);
			msc->shared_atlas_fb = VK_NULL_HANDLE;
		}
		msc->shared_atlas_fb_view = VK_NULL_HANDLE;
		if (msc->shared_atlas_deco_fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, msc->shared_atlas_deco_fb, NULL);
			msc->shared_atlas_deco_fb = VK_NULL_HANDLE;
		}
		msc->shared_atlas_deco_fb_view = VK_NULL_HANDLE;
		// The #1795 deco framebuffer is rebuilt lazily, keyed on the deco view
		// (the same pattern as shared_atlas_fb).
		if (msc->shared_atlas_deco_view != VK_NULL_HANDLE)
			vk->vkDestroyImageView(vk->device, msc->shared_atlas_deco_view, NULL);
		msc->shared_atlas_deco_view = VK_NULL_HANDLE;
		msc->shared_atlas_deco_format = VK_FORMAT_UNDEFINED;
		if (msc->shared_atlas_view != VK_NULL_HANDLE)
			vk->vkDestroyImageView(vk->device, msc->shared_atlas_view, NULL);
		if (msc->shared_atlas_image != VK_NULL_HANDLE)
			vk->vkDestroyImage(vk->device, msc->shared_atlas_image, NULL);
		if (msc->shared_atlas_memory != VK_NULL_HANDLE)
			vk->vkFreeMemory(vk->device, msc->shared_atlas_memory, NULL);
		msc->shared_atlas_initialized = false;
	}

	VkExtent2D extent = {(uint32_t)atlas_w, (uint32_t)atlas_h};
	// COLOR_ATTACHMENT: the content and decoration passes render into the atlas
	// through a framebuffer, which the usage never declared.
	VkImageUsageFlags usage =
	    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

	// #1795: an encoded (non-`_SRGB`) atlas is created MUTABLE with its `_SRGB`
	// sibling so the decoration pass can blend in linear through that view.
	VkFormat deco_fmt = shared_honest_deco_format(msc, vk, format);
	VkResult ret = VK_ERROR_INITIALIZATION_FAILED;
	if (deco_fmt != VK_FORMAT_UNDEFINED) {
		ret = shared_create_mutable_atlas(vk, extent, format, deco_fmt, usage, &msc->shared_atlas_memory,
		                                  &msc->shared_atlas_image);
		if (ret != VK_SUCCESS) {
			U_LOG_W("[#59] #1795: mutable atlas failed (%s); decorations stay legacy (encoded-space blend)",
			        vk_result_string(ret));
			msc->shared_deco_honest_failed = true;
			deco_fmt = VK_FORMAT_UNDEFINED;
		}
	}
	if (ret != VK_SUCCESS) {
		ret = vk_create_image_simple(vk, extent, format, usage, &msc->shared_atlas_memory,
		                             &msc->shared_atlas_image);
	}
	if (ret != VK_SUCCESS) {
		U_LOG_E("[#59] failed to create combined atlas: %s", vk_result_string(ret));
		return false;
	}
	VkImageSubresourceRange range = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
	ret = vk_create_view(vk, msc->shared_atlas_image, VK_IMAGE_VIEW_TYPE_2D, format, range, &msc->shared_atlas_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[#59] failed to create combined atlas view: %s", vk_result_string(ret));
		return false;
	}
	if (deco_fmt != VK_FORMAT_UNDEFINED) {
		ret = vk_create_view(vk, msc->shared_atlas_image, VK_IMAGE_VIEW_TYPE_2D, deco_fmt, range,
		                     &msc->shared_atlas_deco_view);
		if (ret != VK_SUCCESS) {
			U_LOG_W("[#59] #1795: `_SRGB` atlas view failed (%s); decorations stay legacy",
			        vk_result_string(ret));
			msc->shared_atlas_deco_view = VK_NULL_HANDLE;
			msc->shared_deco_honest_failed = true;
			deco_fmt = VK_FORMAT_UNDEFINED;
		}
	}
	msc->shared_atlas_deco_format = deco_fmt;
	msc->shared_atlas_w = atlas_w;
	msc->shared_atlas_h = atlas_h;
	msc->shared_eye_w = eye_w;
	msc->shared_eye_h = eye_h;
	msc->shared_atlas_format = format;
	msc->shared_atlas_initialized = true;
	U_LOG_W("[#59] combined atlas %dx%d (per-eye %dx%d, %u tiles) fmt=%d", atlas_w, atlas_h, eye_w, eye_h,
	        tile_columns, format);
	return true;
}

//! One client's resolved placement + content for the combined-atlas pass.
struct shared_client_render
{
	struct multi_compositor *mc;
	struct multi_layer_entry *layer;
	uint32_t view_count;
	int slot; // stable tie-break (msc->clients index) so equal-z order is deterministic
	bool placed;                     // true if the controller has set a window pose
	float pose_x, pose_y, pose_z;    // window center in meters (display-center origin, +y up, +z toward viewer)
	struct xrt_quat pose_q;          // window orientation (shell rotate gesture: yaw+pitch); identity = axis-aligned
	bool rotated;                    // true if pose_q is non-identity → project as a tilted quad (Task 10)
	float win_w_m, win_h_m;          // window size in meters (aspect-clamped)
	int win_x, win_y, win_w, win_h;  // M1 / unplaced fallback: top-left display px
};

/*!
 * Project a window's center pose (meters, display-center origin) through one eye
 * onto the display plane (Z=0), returning a top-left display-px rect. M2 port of
 * the D3D11 slot_pose_to_pixel_rect_for_eye: a window at z>0 (toward the viewer)
 * scales up and parallax-shifts per eye so it floats in front of the panel; z=0
 * gives both eyes the same rect (window on the panel). px_per_m_{x,y} convert
 * meters→display px; disp_px_{w,h} are the per-eye display dims.
 */
static void
shared_project_rect_for_eye(float pose_x,
                            float pose_y,
                            float pose_z,
                            float win_w_m,
                            float win_h_m,
                            float eye_x,
                            float eye_y,
                            float eye_z,
                            int disp_px_w,
                            int disp_px_h,
                            float px_per_m_x,
                            float px_per_m_y,
                            int *out_x,
                            int *out_y,
                            int *out_w,
                            int *out_h)
{
	float wx = pose_x, wy = pose_y, w_m = win_w_m, h_m = win_h_m;
	if (fabsf(pose_z) > 0.0001f && eye_z > 0.01f) {
		float denom = eye_z - pose_z;
		if (fabsf(denom) < 0.001f) {
			denom = (denom >= 0.0f) ? 0.001f : -0.001f;
		}
		float scale = eye_z / denom;
		wx = eye_x + scale * (pose_x - eye_x);
		wy = eye_y + scale * (pose_y - eye_y);
		w_m *= scale;
		h_m *= scale;
	}
	int w_px = (int)(w_m * px_per_m_x + 0.5f);
	int h_px = (int)(h_m * px_per_m_y + 0.5f);
	float center_px_x = (float)disp_px_w * 0.5f + wx * px_per_m_x;
	float center_px_y = (float)disp_px_h * 0.5f - wy * px_per_m_y; // +y up → -y down
	*out_x = (int)(center_px_x - (float)w_px * 0.5f + 0.5f);
	*out_y = (int)(center_px_y - (float)h_px * 0.5f + 0.5f);
	*out_w = w_px;
	*out_h = h_px;
}

//! True when @p q is (approximately) the identity quaternion — the axis-aligned
//! fast path applies. Same 1e-4 tolerance as the D3D11 service's quat_is_identity.
static inline bool
shared_quat_is_identity(const struct xrt_quat *q)
{
	return fabsf(q->x) < 0.0001f && fabsf(q->y) < 0.0001f && fabsf(q->z) < 0.0001f &&
	       fabsf(q->w - 1.0f) < 0.0001f;
}

/*!
 * Project one 3D world point through @p eye onto the panel plane (Z=0), returning
 * display pixel coords. Mirror of the D3D11 service project_point_for_eye.
 */
static inline void
shared_project_point_for_eye(float px,
                             float py,
                             float pz,
                             float eye_x,
                             float eye_y,
                             float eye_z,
                             float disp_px_w,
                             float disp_px_h,
                             float px_per_m_x,
                             float px_per_m_y,
                             float *out_px_x,
                             float *out_px_y)
{
	if (fabsf(pz) > 0.0001f && eye_z > 0.01f) {
		float denom = eye_z - pz;
		if (fabsf(denom) < 0.001f) {
			denom = (denom >= 0.0f) ? 0.001f : -0.001f;
		}
		float scale = eye_z / denom;
		px = eye_x + scale * (px - eye_x);
		py = eye_y + scale * (py - eye_y);
	}
	*out_px_x = disp_px_w * 0.5f + px * px_per_m_x;
	*out_px_y = disp_px_h * 0.5f - py * px_per_m_y; // +y up → -y down
}

/*!
 * Project the 4 corners of a rotated window (orientation @p q about its center
 * pose, size win_w_m × win_h_m) through @p eye onto the panel, and emit them as
 * clip-space NDC (against the FULL atlas) + per-corner W for perspective-correct
 * interpolation. Corner order TL, BL, TR, BR matches the quad shader's win-local
 * UV LUT. @p tile_x0 offsets the eye tile within the combined atlas (col 0 = left,
 * col 1 = right). Faithful port of the D3D11 compute_projected_quad_corners.
 *
 * The window-local corners are rotated by @p q, translated to the window center,
 * projected per-eye, converted from atlas px → NDC. W = (eye_z - corner_world_z)
 * so a tilted window foreshortens correctly. out_corners is laid out as the quad
 * push-constant's corners[4][4] = {ndc.x, ndc.y, depth_ndc(0), W}.
 */
static void
shared_project_quad_for_eye(float pose_x,
                            float pose_y,
                            float pose_z,
                            const struct xrt_quat *q,
                            float win_w_m,
                            float win_h_m,
                            float eye_x,
                            float eye_y,
                            float eye_z,
                            int tile_x0,
                            int disp_px_w,
                            int disp_px_h,
                            int atlas_w,
                            int atlas_h,
                            float px_per_m_x,
                            float px_per_m_y,
                            float out_corners[4][4])
{
	float hw = win_w_m * 0.5f;
	float hh = win_h_m * 0.5f;
	// Window-local corners: TL, BL, TR, BR (matches quad.vert win_uv LUT).
	struct xrt_vec3 local[4] = {
	    {-hw, +hh, 0.0f}, // TL
	    {-hw, -hh, 0.0f}, // BL
	    {+hw, +hh, 0.0f}, // TR
	    {+hw, -hh, 0.0f}, // BR
	};
	for (int i = 0; i < 4; i++) {
		struct xrt_vec3 world;
		math_quat_rotate_vec3(q, &local[i], &world);
		world.x += pose_x;
		world.y += pose_y;
		world.z += pose_z;

		float w = eye_z - world.z; // perspective W (>0 in front of the eye)
		if (w < 0.01f) {
			w = 0.01f;
		}

		float dpx = 0.0f, dpy = 0.0f;
		shared_project_point_for_eye(world.x, world.y, world.z, eye_x, eye_y, eye_z, (float)disp_px_w,
		                             (float)disp_px_h, px_per_m_x, px_per_m_y, &dpx, &dpy);
		// Atlas px (eye tile) → NDC against the full atlas. Vulkan NDC y=-1 is the
		// viewport top, and dpy grows downward, so no extra y-flip is needed.
		float atlas_px_x = (float)tile_x0 + dpx;
		float atlas_px_y = dpy;
		out_corners[i][0] = atlas_px_x / (float)atlas_w * 2.0f - 1.0f;
		out_corners[i][1] = atlas_px_y / (float)atlas_h * 2.0f - 1.0f;
		out_corners[i][2] = 0.0f; // depth_ndc (no hardware depth test here)
		out_corners[i][3] = w;
	}
}

//! Painter's order: far (larger z) first so nearer windows overwrite. Equal z
//! tie-breaks on the stable client slot — otherwise qsort can swap two
//! overlapping same-z windows frame to frame, which reads as a blink.
static int
shared_client_sort(const void *a, const void *b)
{
	const struct shared_client_render *ca = a;
	const struct shared_client_render *cb = b;
	if (ca->pose_z > cb->pose_z)
		return -1;
	if (ca->pose_z < cb->pose_z)
		return 1;
	return (ca->slot < cb->slot) ? -1 : (ca->slot > cb->slot) ? 1 : 0;
}

//! Chrome depth offset (meters, toward the viewer) relative to its window. 0 =
//! coplanar with the window: the pill carries exactly the window's depth (no
//! extra disparity of its own), so its detailed text/buttons don't fringe in
//! front of the flat pill background. A small positive value would float it
//! slightly ahead, but that reads as odd anaglyph fringing on the chrome detail.
#define SHARED_CHROME_DEPTH_BIAS_M 0.0f

/*!
 * Ensure the M3 chrome/overlay/cursor blend pipeline and the atlas-wide
 * framebuffer exist (the framebuffer is rebuilt when the atlas view changes).
 */
static bool
shared_ensure_chrome_blend(struct multi_system_compositor *msc, struct vk_bundle *vk)
{
	if (!msc->shared_chrome_blend_initialized) {
		if (!vk_hud_blend_init(&msc->shared_chrome_blend, vk, msc->shared_atlas_format)) {
			U_LOG_E("[#59] failed to init shared chrome blend");
			return false;
		}
		msc->shared_chrome_blend_initialized = true;
	}
	if (msc->shared_atlas_fb == VK_NULL_HANDLE || msc->shared_atlas_fb_view != msc->shared_atlas_view) {
		if (msc->shared_atlas_fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, msc->shared_atlas_fb, NULL);
			msc->shared_atlas_fb = VK_NULL_HANDLE;
		}
		VkFramebufferCreateInfo fb_info = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = msc->shared_chrome_blend.render_pass,
		    .attachmentCount = 1,
		    .pAttachments = &msc->shared_atlas_view,
		    .width = (uint32_t)msc->shared_atlas_w,
		    .height = (uint32_t)msc->shared_atlas_h,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_info, NULL, &msc->shared_atlas_fb) != VK_SUCCESS) {
			U_LOG_E("[#59] failed to create atlas framebuffer");
			return false;
		}
		msc->shared_atlas_fb_view = msc->shared_atlas_view;
	}
	return true;
}

/*!
 * Ensure the rounded-corner content-composite pipeline (Task 9) and the
 * atlas-wide framebuffer it renders into are ready. Reuses shared_ensure_chrome_blend
 * to (re)build msc->shared_atlas_fb — the content pipeline's render pass is
 * render-pass-compatible with the chrome blend's (same single color attachment,
 * format, samples), so the same framebuffer serves both.
 */
static bool
shared_ensure_content_blend(struct multi_system_compositor *msc, struct vk_bundle *vk)
{
	if (!shared_ensure_chrome_blend(msc, vk)) {
		return false;
	}
	if (!msc->shared_content_blend_initialized) {
		if (!comp_multi_content_blend_init(&msc->shared_content_blend, vk, msc->shared_atlas_format)) {
			U_LOG_E("[#59] failed to init shared content blend");
			return false;
		}
		msc->shared_content_blend_initialized = true;
	}
	return true;
}

/*!
 * Where this frame's decorations (chrome / overlays / cursor) are drawn, and
 * how their sources are read (#1795, ADR-044 §1).
 */
struct shared_deco_target
{
	struct vk_hud_blend *blend;               //!< Flat (axis-aligned) decorations.
	struct comp_multi_content_blend *content; //!< Quad / stereo-SBS decorations.
	VkFramebuffer fb;                         //!< Shared by both pipelines (render-pass compatible).
	//! Sources are sampled as their DECLARED format and blended in linear
	//! light into an `_SRGB` attachment. False = legacy: the flat path reads
	//! raw bytes through R8G8B8A8_UNORM and blends in the atlas's encoded space.
	bool honest;
};

//! #1795: one-time WARN naming the regime the decorations run under.
static void
shared_deco_log_once(struct multi_system_compositor *msc, const char *regime)
{
	if (msc->shared_deco_logged) {
		return;
	}
	msc->shared_deco_logged = true;
	U_LOG_W("[#59] #1795 workspace decorations: %s (atlas fmt=%d, deco view fmt=%d)", regime,
	        msc->shared_atlas_format, msc->shared_atlas_deco_format);
}

/*!
 * #1795: resolve the decoration target. Always succeeds when the legacy target
 * (shared_chrome_blend over shared_atlas_fb) can be built; the honest target is
 * used when the hatch is off and everything it needs exists. A failure while
 * building the honest target is sticky and falls back to legacy for good, so
 * there is one WARN, not one per frame.
 */
static bool
shared_resolve_deco_target(struct multi_system_compositor *msc, struct vk_bundle *vk, struct shared_deco_target *out)
{
	if (!shared_ensure_chrome_blend(msc, vk)) {
		return false;
	}
	out->blend = &msc->shared_chrome_blend;
	// The quad pipeline is optional, as before: without it only quad / SBS
	// decorations are skipped.
	out->content = shared_ensure_content_blend(msc, vk) ? &msc->shared_content_blend : NULL;
	out->fb = msc->shared_atlas_fb;
	out->honest = false;

	if (u_color_legacy_unorm_encoded()) {
		shared_deco_log_once(msc, "LEGACY (DXR_COLOR_LEGACY_UNORM_ENCODED=1): encoded-space blend");
		return true;
	}
	if (shared_format_is_srgb(msc->shared_atlas_format)) {
		// The atlas attachment encodes on write already: sampling honestly is all.
		shared_deco_log_once(msc, "format-honest (atlas is _SRGB)");
		out->honest = true;
		return true;
	}
	if (msc->shared_deco_honest_failed || msc->shared_atlas_deco_view == VK_NULL_HANDLE) {
		shared_deco_log_once(msc, "LEGACY (no _SRGB view of the atlas): encoded-space blend");
		return true;
	}

	VkFormat deco_fmt = msc->shared_atlas_deco_format;
	if (!msc->shared_deco_blend_initialized) {
		if (!vk_hud_blend_init(&msc->shared_deco_blend, vk, deco_fmt)) {
			U_LOG_W("[#59] #1795: _SRGB decoration blend init failed; decorations stay legacy");
			msc->shared_deco_honest_failed = true;
			return true;
		}
		msc->shared_deco_blend_initialized = true;
	}
	if (!msc->shared_deco_content_blend_initialized) {
		if (!comp_multi_content_blend_init(&msc->shared_deco_content_blend, vk, deco_fmt)) {
			U_LOG_W("[#59] #1795: _SRGB decoration quad blend init failed; decorations stay legacy");
			msc->shared_deco_honest_failed = true;
			return true;
		}
		msc->shared_deco_content_blend_initialized = true;
	}
	if (msc->shared_atlas_deco_fb == VK_NULL_HANDLE ||
	    msc->shared_atlas_deco_fb_view != msc->shared_atlas_deco_view) {
		if (msc->shared_atlas_deco_fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, msc->shared_atlas_deco_fb, NULL);
			msc->shared_atlas_deco_fb = VK_NULL_HANDLE;
		}
		VkFramebufferCreateInfo fb_info = {
		    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		    .renderPass = msc->shared_deco_blend.render_pass,
		    .attachmentCount = 1,
		    .pAttachments = &msc->shared_atlas_deco_view,
		    .width = (uint32_t)msc->shared_atlas_w,
		    .height = (uint32_t)msc->shared_atlas_h,
		    .layers = 1,
		};
		if (vk->vkCreateFramebuffer(vk->device, &fb_info, NULL, &msc->shared_atlas_deco_fb) != VK_SUCCESS) {
			U_LOG_W("[#59] #1795: _SRGB decoration framebuffer failed; decorations stay legacy");
			msc->shared_atlas_deco_fb = VK_NULL_HANDLE;
			msc->shared_deco_honest_failed = true;
			return true;
		}
		msc->shared_atlas_deco_fb_view = msc->shared_atlas_deco_view;
	}

	shared_deco_log_once(msc, "format-honest (sources as declared, linear blend through an _SRGB atlas view)");
	out->blend = &msc->shared_deco_blend;
	out->content = &msc->shared_deco_content_blend;
	out->fb = msc->shared_atlas_deco_fb;
	out->honest = true;
	return true;
}

/*!
 * Alpha-blend one decoration source image into the combined atlas (atlas must be
 * COLOR_ATTACHMENT_OPTIMAL on entry/exit). The dst rect is clamped to [clip_x0,
 * clip_x1) × [clip_y0, clip_y1) — the eye's tile — so a decoration can't bleed
 * into the other eye or off the atlas. The cross-process source rests in GENERAL.
 * @p src_fmt is the source swapchain's declared format; it is read as that
 * format when @p t is honest (#1795) and ignored on the legacy target.
 */
static void
shared_blend_into_atlas(struct multi_system_compositor *msc,
                        struct vk_bundle *vk,
                        VkCommandBuffer cmd,
                        const struct shared_deco_target *t,
                        VkImage src_image,
                        VkFormat src_fmt,
                        int dst_x,
                        int dst_y,
                        int dst_w,
                        int dst_h,
                        int clip_x0,
                        int clip_x1,
                        int clip_y0,
                        int clip_y1)
{
	if (src_image == VK_NULL_HANDLE || dst_w <= 0 || dst_h <= 0) {
		return;
	}
	// Clamp the dst rect to the clip (eye tile). vk_hud_blend maps the full source
	// across the dst rect, so clamping squishes a decoration that overhangs the
	// tile edge — acceptable; chrome/overlays normally sit well inside the tile.
	int x0 = dst_x < clip_x0 ? clip_x0 : dst_x;
	int y0 = dst_y < clip_y0 ? clip_y0 : dst_y;
	int x1 = dst_x + dst_w > clip_x1 ? clip_x1 : dst_x + dst_w;
	int y1 = dst_y + dst_h > clip_y1 ? clip_y1 : dst_y + dst_h;
	if (x1 - x0 < 1 || y1 - y0 < 1) {
		return;
	}

	VkImageMemoryBarrier to_src = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = src_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &to_src);

	// #1795: VK_FORMAT_UNDEFINED keeps vk_hud_blend's legacy R8G8B8A8_UNORM view.
	// The declared format is always a legal view (the image's own format).
	vk_hud_blend_draw_no_layout_fmt(t->blend, vk, cmd, t->fb, (uint32_t)msc->shared_atlas_w,
	                                (uint32_t)msc->shared_atlas_h, src_image,
	                                t->honest ? src_fmt : VK_FORMAT_UNDEFINED, x0, y0, (uint32_t)(x1 - x0),
	                                (uint32_t)(y1 - y0), false);

	VkImageMemoryBarrier to_general = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .image = src_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &to_general);
}

/*!
 * M3: composite the workspace decorations into the combined atlas, per eye,
 * BEFORE the weave so they carry 3D depth. Chrome floats above each window (its
 * window pose + a depth bias, projected per eye); session-global overlays
 * (taskbar/launcher) and the cursor are flat at the panel (z = 0, identical both
 * eyes). The atlas must be COLOR_ATTACHMENT_OPTIMAL on entry/exit.
 */
static void
shared_composite_decorations(struct multi_system_compositor *msc,
                             struct vk_bundle *vk,
                             VkCommandBuffer cmd,
                             const struct shared_client_render *order,
                             uint32_t order_count,
                             const struct xrt_eye_positions *eye_pos,
                             int eye_w,
                             int eye_h,
                             float px_per_m_x,
                             float px_per_m_y,
                             uint32_t tile_columns)
{
	// #1795: legacy or format-honest target, resolved once per frame so every
	// decoration blends in the same space.
	struct shared_deco_target t;
	if (!shared_resolve_deco_target(msc, vk, &t)) {
		return;
	}

	// Per-client chrome (the title pill), floating above its window in 3D.
	for (uint32_t c = 0; c < order_count; c++) {
		const struct shared_client_render *e = &order[c];
		if (!e->placed) {
			continue;
		}
		struct xrt_swapchain *chrome_xsc = NULL;
		struct comp_multi_chrome_layout layout;
		if (!comp_multi_workspace_chrome_get(&e->mc->base.base, &chrome_xsc, &layout)) {
			continue;
		}
		struct comp_swapchain *sc = comp_swapchain(chrome_xsc);
		if (sc == NULL || sc->vkic.image_count == 0) {
			continue;
		}
		VkImage chrome_img = sc->vkic.images[0].handle;
		if (chrome_img == VK_NULL_HANDLE) {
			continue;
		}

		// Chrome extent + center in WORLD meters (window pose + window-local offset).
		float chrome_w_m = (layout.width_as_fraction_of_window > 0.0f)
		                       ? e->win_w_m * layout.width_as_fraction_of_window
		                       : layout.size_w_m;
		float chrome_h_m = layout.size_h_m;
		if (chrome_w_m <= 0.0f || chrome_h_m <= 0.0f) {
			continue;
		}
		// Chrome center in WINDOW-LOCAL meters (the pill floats above the window's
		// top edge, in the window's own frame). For a rotated window the chrome
		// follows the orientation: rotate this local offset by the window quat and
		// project the pill as a tilted quad (Task 10); for an axis-aligned window
		// the local offset is already world-relative (identity rotation).
		float clx = layout.pose_in_client.position.x;
		float cly = layout.anchor_to_window_top_edge
		                ? (e->win_h_m * 0.5f + layout.pose_in_client.position.y)
		                : layout.pose_in_client.position.y;
		float clz = layout.pose_in_client.position.z + SHARED_CHROME_DEPTH_BIAS_M;

		if (e->rotated) {
			// Rotate the window-local chrome offset into world, keep the window
			// orientation for the pill plane (coplanar with the window).
			struct xrt_vec3 loff = {clx, cly, clz};
			struct xrt_vec3 woff;
			math_quat_rotate_vec3(&e->pose_q, &loff, &woff);
			float ccx = e->pose_x + woff.x;
			float ccy = e->pose_y + woff.y;
			float ccz = e->pose_z + woff.z;

			// One render pass over both eyes (barriers must wrap, not nest, the pass).
			if (t.content != NULL) {
				VkImageMemoryBarrier to_read = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = 0,
				    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
				    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .image = chrome_img,
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0,
				                         NULL, 1, &to_read);
				comp_multi_content_blend_begin(t.content, vk, cmd, t.fb, (uint32_t)msc->shared_atlas_w,
				                               (uint32_t)msc->shared_atlas_h);
				for (uint32_t eye = 0; eye < tile_columns; eye++) {
					uint32_t ei = (eye < eye_pos->count) ? eye : (eye_pos->count - 1);
					int tile_x0 = (int)eye * eye_w;
					float corners[4][4];
					shared_project_quad_for_eye(ccx, ccy, ccz, &e->pose_q, chrome_w_m, chrome_h_m,
					                            eye_pos->eyes[ei].x, eye_pos->eyes[ei].y,
					                            eye_pos->eyes[ei].z, tile_x0, eye_w, eye_h,
					                            (int)msc->shared_atlas_w, (int)msc->shared_atlas_h,
					                            px_per_m_x, px_per_m_y, corners);
					// Chrome pill: the shell texture carries the capsule shape in
					// alpha, so no runtime rounding/feather (use_src_alpha = 1).
					struct comp_multi_content_pc_quad pcq = {
					    .src_uv_off = {0.0f, 0.0f},
					    .src_uv_scale = {1.0f, 1.0f},
					    .corner_radius = 0.0f,
					    .corner_aspect = 0.0f,
					    .edge_feather = 0.0f,
					    .use_src_alpha = 1.0f,
					};
					memcpy(pcq.corners, corners, sizeof(corners));
					comp_multi_content_blend_draw_quad(t.content, vk, cmd,
					                                   chrome_img, 0, sc->vkic.info.format,
					                                   VK_NULL_HANDLE, VK_FORMAT_UNDEFINED, &pcq,
					                                   tile_x0, 0, (uint32_t)eye_w, (uint32_t)eye_h,
					                                   (uint32_t)msc->shared_atlas_w,
					                                   (uint32_t)msc->shared_atlas_h);
				}
				comp_multi_content_blend_end(t.content, vk, cmd);
				VkImageMemoryBarrier to_general = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .dstAccessMask = 0,
				    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
				    .image = chrome_img,
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL,
				                         1, &to_general);
			}
			continue;
		}

		float cx_world = e->pose_x + clx;
		float cy_world = e->pose_y + cly;
		float cz_world = e->pose_z + clz;

		for (uint32_t eye = 0; eye < tile_columns; eye++) {
			uint32_t ei = (eye < eye_pos->count) ? eye : (eye_pos->count - 1);
			int rx, ry, rw, rh;
			shared_project_rect_for_eye(cx_world, cy_world, cz_world, chrome_w_m, chrome_h_m,
			                            eye_pos->eyes[ei].x, eye_pos->eyes[ei].y, eye_pos->eyes[ei].z,
			                            eye_w, eye_h, px_per_m_x, px_per_m_y, &rx, &ry, &rw, &rh);
			int tile_x0 = (int)eye * eye_w;
			shared_blend_into_atlas(msc, vk, cmd, &t, chrome_img, (VkFormat)sc->vkic.info.format,
			                        tile_x0 + rx, ry, rw, rh, tile_x0, tile_x0 + eye_w, 0, eye_h);
		}
	}

	// Per-client window-space HUD layers (XR_EXT_window_space_layer) are NOT a
	// separate decoration pass anymore: they are baked INTO the content draw in
	// render_shared_surface_locked (binding 1 of comp_multi_content_blend), so the
	// HUD shares the window's rounded-corner clip, focus glow (OVER the HUD) and
	// rotation for free — the Windows D3D11 model (d3d11_service_shaders.h:854-914).

	// Session-global overlays (taskbar/launcher), flat at z = 0 in both eye tiles.
	{
		struct comp_multi_overlay_state states[COMP_MULTI_WORKSPACE_MAX_OVERLAYS];
		struct xrt_swapchain *xscs[COMP_MULTI_WORKSPACE_MAX_OVERLAYS];
		uint32_t n = comp_multi_workspace_copy_overlays(states, xscs, COMP_MULTI_WORKSPACE_MAX_OVERLAYS);
		for (uint32_t i = 0; i < n; i++) {
			struct comp_swapchain *sc = comp_swapchain(xscs[i]);
			if (sc == NULL || sc->vkic.image_count == 0) {
				continue;
			}
			VkImage img = sc->vkic.images[0].handle;
			if (img == VK_NULL_HANDLE) {
				continue;
			}
			int ow = (int)(states[i].size_w_m * px_per_m_x + 0.5f);
			int oh = (int)(states[i].size_h_m * px_per_m_y + 0.5f);
			if (ow < 1 || oh < 1) {
				continue;
			}
			int base_x = (int)(states[i].anchor_x * (float)eye_w - states[i].pivot_x * (float)ow);
			int base_y = (int)(states[i].anchor_y * (float)eye_h - states[i].pivot_y * (float)oh);

			if (states[i].stereo_sbs) {
				// Side-by-side stereo overlay (e.g. the 3D launcher band): the
				// source image is two halves — left half = left-eye content,
				// right half = right-eye content — each stretched to the full
				// overlay footprint per eye. The placement rect is identical in
				// both eye tiles (flat at z = 0); only the SAMPLED source half
				// differs, so 3D pop comes from the controller's per-eye content,
				// not geometric disparity of the band itself. The mono
				// shared_blend_into_atlas path can't sub-sample the source, so
				// route through the quad content-blend pipeline (it carries
				// src_uv + use_src_alpha) as a flat (W = 1) axis-aligned quad —
				// the chrome-pill treatment, minus the tilt. Mirror of the D3D11
				// service stereo_sbs src-rect split (comp_d3d11_service.cpp).
				if (t.content == NULL) {
					continue;
				}
				VkImageMemoryBarrier ov_to_read = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = 0,
				    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
				    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .image = img,
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &ov_to_read);
				comp_multi_content_blend_begin(t.content, vk, cmd, t.fb, (uint32_t)msc->shared_atlas_w,
				                               (uint32_t)msc->shared_atlas_h);
				for (uint32_t eye = 0; eye < tile_columns; eye++) {
					int tile_x0 = (int)eye * eye_w;
					// Flat axis-aligned quad over the (clipped) overlay rect, in
					// atlas px → NDC against the full atlas. W = 1 (no perspective),
					// depth = 0. Corner order TL, BL, TR, BR matches the quad
					// shader's win-local UV LUT (see shared_project_quad_for_eye).
					float lx = (float)(tile_x0 + base_x);
					float rx = lx + (float)ow;
					float ty = (float)base_y;
					float by = ty + (float)oh;
					float aw = (float)msc->shared_atlas_w;
					float ah = (float)msc->shared_atlas_h;
#define NDX(px) ((px) / aw * 2.0f - 1.0f)
#define NDY(px) ((px) / ah * 2.0f - 1.0f)
					struct comp_multi_content_pc_quad pcq = {
					    .corners =
					        {
					            {NDX(lx), NDY(ty), 0.0f, 1.0f}, // TL
					            {NDX(lx), NDY(by), 0.0f, 1.0f}, // BL
					            {NDX(rx), NDY(ty), 0.0f, 1.0f}, // TR
					            {NDX(rx), NDY(by), 0.0f, 1.0f}, // BR
					        },
					    // Sample the matching half: eye 0 → left [0,0.5], eye 1 →
					    // right [0.5,1]. The controller normalizes sbs-rl/tb/bt to
					    // canonical left-half=left-eye, so the runtime is always lr.
					    .src_uv_off = {(float)eye * 0.5f, 0.0f},
					    .src_uv_scale = {0.5f, 1.0f},
					    .corner_radius = 0.0f,
					    .corner_aspect = 0.0f,
					    .edge_feather = 0.0f,
					    .use_src_alpha = 1.0f, // overlays are alpha sprites (scrim/tiles)
					    .glow_color = {0.0f, 0.0f, 0.0f, 0.0f},
					    .glow_intensity = 0.0f,
					};
#undef NDX
#undef NDY
					comp_multi_content_blend_draw_quad(t.content, vk, cmd, img, 0,
					                                   sc->vkic.info.format, VK_NULL_HANDLE,
					                                   VK_FORMAT_UNDEFINED, &pcq, tile_x0, 0,
					                                   (uint32_t)eye_w, (uint32_t)eye_h,
					                                   (uint32_t)msc->shared_atlas_w,
					                                   (uint32_t)msc->shared_atlas_h);
				}
				comp_multi_content_blend_end(t.content, vk, cmd);
				VkImageMemoryBarrier ov_to_general = {
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .dstAccessMask = 0,
				    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
				    .image = img,
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
				};
				vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1,
				                         &ov_to_general);
				continue;
			}

			for (uint32_t eye = 0; eye < tile_columns; eye++) {
				int tile_x0 = (int)eye * eye_w;
				shared_blend_into_atlas(msc, vk, cmd, &t, img, (VkFormat)sc->vkic.info.format,
				                        tile_x0 + base_x, base_y, ow, oh, tile_x0, tile_x0 + eye_w, 0,
				                        eye_h);
			}
		}
	}

	// Session-global cursor, topmost, at the tracked pointer (flat, z = 0).
	{
		struct xrt_swapchain *cur_xsc = NULL;
		struct comp_multi_cursor_state cur;
		if (comp_multi_workspace_get_cursor(&cur_xsc, &cur)) {
			struct comp_swapchain *sc = comp_swapchain(cur_xsc);
			if (sc != NULL && sc->vkic.image_count > 0) {
				VkImage img = sc->vkic.images[0].handle;
				int size_px = (int)(cur.size_meters * px_per_m_x + 0.5f);
				int32_t pxg = 0, pyg = 0;
				comp_multi_workspace_get_pointer_px(&pxg, &pyg);
				if (img != VK_NULL_HANDLE && size_px >= 1 && pxg >= 0 && pxg < eye_w && pyg >= 0 &&
				    pyg < eye_h) {
					int dx = pxg - (int)(cur.hot_x * (float)size_px);
					int dy = pyg - (int)(cur.hot_y * (float)size_px);
					for (uint32_t eye = 0; eye < tile_columns; eye++) {
						int tile_x0 = (int)eye * eye_w;
						shared_blend_into_atlas(msc, vk, cmd, &t, img,
						                        (VkFormat)sc->vkic.info.format, tile_x0 + dx, dy,
						                        size_px, size_px, tile_x0, tile_x0 + eye_w, 0, eye_h);
					}
				}
			}
		}
	}
}

/*!
 * Find a client's first XR_EXT_window_space_layer HUD source — the layer the
 * macOS shared surface composites into binding 1 of the content shader (so the
 * HUD shares the window's rounded-corner clip, focus glow and rotation, the
 * Windows D3D11 model). Returns the VkImage (VK_NULL_HANDLE if the client has no
 * usable window-space layer this frame) and fills @p out_fmt / @p out_ws /
 * @p out_flip. The HUD is always a 2D, layer-0 image.
 */
static VkImage
shared_find_client_hud(const struct shared_client_render *e,
                       VkFormat *out_fmt,
                       const struct xrt_layer_window_space_data **out_ws,
                       bool *out_flip,
                       float *out_premul)
{
	*out_fmt = VK_FORMAT_UNDEFINED;
	*out_ws = NULL;
	*out_flip = false;
	*out_premul = 0.0f;
	struct multi_compositor *mc = e->mc;
	for (uint32_t li = 0; li < mc->delivered.layer_count; li++) {
		const struct multi_layer_entry *wl = &mc->delivered.layers[li];
		if (wl->data.type != XRT_LAYER_WINDOW_SPACE) {
			continue;
		}
		struct xrt_swapchain *wxsc = wl->xscs[0];
		struct comp_swapchain *wsc = (wxsc != NULL) ? comp_swapchain(wxsc) : NULL;
		const struct xrt_layer_window_space_data *ws = &wl->data.window_space;
		if (wsc == NULL || ws->sub.image_index >= wsc->vkic.image_count) {
			return VK_NULL_HANDLE;
		}
		VkImage wim = wsc->vkic.images[ws->sub.image_index].handle;
		if (wim == VK_NULL_HANDLE) {
			return VK_NULL_HANDLE;
		}
		*out_fmt = wsc->vkic.info.format;
		*out_ws = ws;
		*out_flip = wl->data.flip_y;
		// Premultiplied unless the app asked for BLEND_TEXTURE_SOURCE_ALPHA_BIT
		// (straight alpha) — same convention as the D3D11 service (comp_d3d11_
		// service.cpp:6921). The cube HUD sets that bit, so premul = 0 (straight).
		*out_premul = (wl->data.flags & XRT_LAYER_COMPOSITION_BLEND_TEXTURE_SOURCE_ALPHA_BIT) == 0 ? 1.0f
		                                                                                            : 0.0f;
		return wim;
	}
	return VK_NULL_HANDLE;
}

/*!
 * Composite every active client into the one combined atlas, weave once, present
 * once. The macOS shared-surface analogue of render_per_session_clients_locked.
 */
//! Show / hide the one service-owned surface window (#61) — the only
//! platform-specific call the shared surface makes.
static void
shared_set_window_visible(struct comp_target *ct, bool visible)
{
#if defined(XRT_OS_MACOS)
	comp_window_macos_set_visible(ct, visible);
#elif defined(XRT_HAVE_COMP_LINUX_WINDOW)
	comp_window_linux_set_visible(ct, visible);
#else
	(void)ct;
	(void)visible;
#endif
}

/*!
 * Desktop Linux: hide the X pointer while the controller's cursor sprite is
 * composited (it would double up), restore it otherwise — a bare IPC client with
 * no controller keeps the OS pointer. macOS hides its pointer for the whole
 * lifetime of the shown surface instead (comp_window_macos).
 */
static void
shared_sync_os_cursor(struct multi_system_compositor *msc)
{
#if defined(XRT_HAVE_COMP_LINUX_WINDOW)
	struct xrt_swapchain *cursor_xsc = NULL;
	struct comp_multi_cursor_state cursor = {0};
	bool sprite = comp_multi_workspace_get_cursor(&cursor_xsc, &cursor) && cursor.visible && cursor_xsc != NULL;
	comp_window_linux_set_cursor_hidden(msc->shared_target, sprite);
#else
	(void)msc;
#endif
}

/*!
 * D-5 (#967): the shared-DP hardware 2D/3D channel. The ONE display processor
 * owns the panel's lens, so it follows ONE client's wish: the focused workspace
 * client when it is on the surface, else a lone client; with several unfocused
 * clients the lens keeps its state. The wish is mc->hardware_display_3d, set
 * by multi_compositor_request_display_mode from the IPC thread; applying it
 * here, on the render thread under render_lock (#1005), keeps every DP call on
 * the thread that weaves. Once the DP accepts a change the owner is told
 * (XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE carries the REQUESTED state,
 * #961). A DP without the slot is mode-neutral and counts as accepted.
 */
static void
shared_converge_display_mode_locked(struct multi_system_compositor *msc,
                                    const struct shared_client_render *order,
                                    uint32_t order_count)
{
	if (msc->shared_dp == NULL || order_count == 0) {
		return;
	}
	// The workspace controller is the display-mode authority while it is
	// active (#967 D-5): its request, when it made one, decides; every
	// composited client hears the result.
	const int controller_wish = msc->shared_hw_3d_controller_wish;
	if (controller_wish >= 0) {
		const bool want_3d = controller_wish == 1;
		if (msc->shared_hw_3d_applied == controller_wish) {
			return;
		}
		struct xrt_display_processor *dp = msc->shared_dp;
		const bool has_slot = XRT_DP_HAS_SLOT(dp, request_display_mode) && dp->request_display_mode != NULL;
		const bool accepted = has_slot ? xrt_display_processor_request_display_mode(dp, want_3d) : true;
		msc->shared_hw_3d_applied = controller_wish;
		U_LOG_W("[#967 D-5] shared surface hardware -> %s on the workspace controller's request (%s)",
		        want_3d ? "3D" : "2D",
		        !has_slot ? "mode-neutral DP" : (accepted ? "request_display_mode accepted" : "REJECTED"));
		if (!accepted) {
			return;
		}
		union xrt_session_event xse = {0};
		xse.hardware_display_state_change.type = XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE;
		xse.hardware_display_state_change.hardware_display_3d = want_3d;
		for (uint32_t i = 0; i < order_count; i++) {
			order[i].mc->hardware_display_3d = want_3d;
			(void)multi_compositor_push_event(order[i].mc, &xse);
		}
		return;
	}

	struct multi_compositor *owner = NULL;
	struct xrt_compositor *focused = comp_multi_workspace_get_focused_client();
	for (uint32_t i = 0; i < order_count; i++) {
		if (&order[i].mc->base.base == focused) {
			owner = order[i].mc;
			break;
		}
	}
	if (owner == NULL && order_count == 1) {
		owner = order[0].mc;
	}
	if (owner == NULL) {
		return;
	}
	const bool want_3d = owner->hardware_display_3d;
	if (msc->shared_hw_3d_applied == (want_3d ? 1 : 0)) {
		return;
	}
	struct xrt_display_processor *dp = msc->shared_dp;
	const bool has_slot = XRT_DP_HAS_SLOT(dp, request_display_mode) && dp->request_display_mode != NULL;
	const bool accepted = has_slot ? xrt_display_processor_request_display_mode(dp, want_3d) : true;
	if (!accepted) {
		// Retried next frame only if the wish changes again (no per-frame spam).
		U_LOG_W("[#967 D-5] shared display processor REJECTED hardware %s — panel state unchanged",
		        want_3d ? "3D" : "2D");
		msc->shared_hw_3d_applied = want_3d ? 1 : 0;
		return;
	}
	const bool first = msc->shared_hw_3d_applied < 0;
	msc->shared_hw_3d_applied = want_3d ? 1 : 0;
	U_LOG_W("[#967 D-5] shared surface hardware -> %s (%s)", want_3d ? "3D" : "2D",
	        has_slot ? "request_display_mode accepted" : "mode-neutral DP");
	if (first && want_3d) {
		return; // the DP's own default; nothing changed for the session to hear
	}
	union xrt_session_event xse = {0};
	xse.hardware_display_state_change.type = XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE;
	xse.hardware_display_state_change.hardware_display_3d = want_3d;
	if (multi_compositor_push_event(owner, &xse) != XRT_SUCCESS) {
		U_LOG_W("[#967 D-5] could not push the hardware-state event to the lens owner");
	}
}

//! How long the shared surface holds back a client the workspace controller has
//! not placed yet, before falling back to the full-panel rect.
#define SHARED_UNPLACED_GRACE_NS (1000LL * 1000LL * 1000LL)

static void
render_shared_surface_locked(struct multi_system_compositor *msc, int64_t display_time_ns)
{
	COMP_TRACE_MARKER();

	struct vk_bundle *vk = comp_target_service_get_vk(msc->target_service);
	if (vk == NULL) {
		return;
	}

	// Collect the clients to composite this frame (active, visible, with content).
	struct shared_client_render order[MULTI_MAX_CLIENTS];
	uint32_t order_count = 0;
	// #1005: the frame's snapshot, not msc->clients (list_and_timing_lock is
	// not held here; render_lock is).
	for (size_t k = 0; k < ARRAY_SIZE(msc->render_set); k++) {
		struct multi_compositor *mc = msc->render_set[k];
		if (mc == NULL) {
			continue;
		}
		// A minimized client (#61) contributes nothing to the surface; the
		// taskbar/overlays draw at the combined pass below regardless.
		if (comp_multi_workspace_is_window_hidden(&mc->base.base)) {
			continue;
		}
		if (!mc->delivered.active || mc->delivered.layer_count == 0) {
			continue;
		}
		struct multi_layer_entry *layer = NULL;
		for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
			enum xrt_layer_type t = mc->delivered.layers[i].data.type;
			if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH || t == XRT_LAYER_ZONE_3D) {
				layer = &mc->delivered.layers[i];
				break;
			}
		}
		if (layer == NULL) {
			continue;
		}

		// Placement: the controller's window pose in meters (set_window_pose)
		// drives per-eye projection (M2). Fall back to the full display px-rect
		// for an unplaced lone app (M1 behavior, flat at the panel).
		struct xrt_pose pose = XRT_POSE_IDENTITY;
		float wm = 0.0f, hm = 0.0f;
		const bool placed =
		    comp_multi_workspace_load_window_pose(&mc->base.base, &pose, &wm, &hm) && wm > 0.0f && hm > 0.0f;

		// Under a workspace controller, a client's first frames can land before
		// the controller's first set_window_pose; drawn at the M1 full-panel
		// fallback they flash full screen, then snap into the tile (#2022
		// follow-up). Hold such a client back until it is placed, bounded so a
		// controller that never places a client still lets it show.
		if (msc->workspace_active && !placed) {
			const int64_t now_ns = os_monotonic_get_ns();
			if (mc->ws_unplaced_since_ns == 0) {
				mc->ws_unplaced_since_ns = now_ns;
			}
			if (now_ns - mc->ws_unplaced_since_ns < SHARED_UNPLACED_GRACE_NS) {
				continue;
			}
		}

		struct shared_client_render *e = &order[order_count++];
		e->mc = mc;
		e->layer = layer;
		e->slot = (int)k;
		uint32_t vc = layer->data.view_count;
		if (vc < 1)
			vc = 1;
		if (vc > XRT_MAX_VIEWS)
			vc = XRT_MAX_VIEWS;
		e->view_count = vc;

		if (placed) {
			e->placed = true;
			e->pose_x = pose.position.x;
			e->pose_y = pose.position.y;
			e->pose_z = pose.position.z;
			e->pose_q = pose.orientation;
			e->rotated = !shared_quat_is_identity(&pose.orientation);
			e->win_w_m = wm;
			e->win_h_m = hm;
		} else {
			e->placed = false;
			e->pose_x = e->pose_y = e->pose_z = 0.0f;
			e->pose_q = (struct xrt_quat){0.0f, 0.0f, 0.0f, 1.0f};
			e->rotated = false;
		}
		int wx = 0, wy = 0, ww = 0, wh = 0;
		if (!comp_multi_workspace_load_window_px_rect(&mc->base.base, &wx, &wy, &ww, &wh) || ww <= 0 ||
		    wh <= 0) {
			wx = 0;
			wy = 0;
			float unused_w_m = 0.0f, unused_h_m = 0.0f;
			int32_t pw = 0, ph = 0;
			shared_panel_dims(msc, &pw, &ph, &unused_w_m, &unused_h_m);
			ww = pw;
			wh = ph;
		}
		e->win_x = wx;
		e->win_y = wy;
		e->win_w = ww;
		e->win_h = wh;
	}

	// Lazy-init the shared window/DP once a client is present. Avoids creating a
	// full-screen window with nothing to show. #61: a connected workspace
	// controller (the shell) submits no content yet still wants the surface up —
	// an empty spatial desktop must show its backdrop + splash + launcher band. So
	// also init when a workspace controller is active, not only when a content
	// client is rendering.
	// Show the full-screen surface only while a workspace controller or content
	// client is present; hide it (and skip rendering the empty backdrop) when the
	// controller goes away so the macOS desktop returns. The service stays running
	// as a daemon — the toggle hotkey respawns the controller, which re-shows the surface.
	// Without this, toggling the shell off left the borderless full-screen window
	// up showing its last (empty) frame as a black screen with no way to escape.
	bool should_show = (order_count > 0) || msc->workspace_active;
	if (!should_show && !msc->shared_surface_initialized) {
		return; // nothing to show yet, never initialized
	}
#ifdef COMP_MULTI_PER_SESSION_TARGET
	// Android overlay (#1006): the target wraps the controller's surface from
	// android_globals; don't try to build it while that surface is gone (the
	// controller is backgrounded) — the convergence pass tracks validity.
	if (!msc->shared_surface_initialized && msc->android_window_valid_state != 1) {
		return;
	}
#endif
	if (!shared_surface_init(msc, vk)) {
		return;
	}
	// A DP held back at init (Android R2, #1006) is retried every frame, so it
	// appears as soon as the last per-session DP in this process is gone.
	shared_ensure_dp(msc, vk);
	if (should_show != msc->shared_window_visible) {
		shared_set_window_visible(msc->shared_target, should_show);
		msc->shared_window_visible = should_show;
		U_LOG_W("[#61] shared surface window %s (controller %s, %u client(s))",
		        should_show ? "shown" : "hidden", msc->workspace_active ? "active" : "gone", order_count);
	}
	if (!should_show) {
		return; // idle: window hidden, desktop visible — don't render the backdrop
	}
	shared_sync_os_cursor(msc);

	shared_converge_display_mode_locked(msc, order, order_count);

	// Painter's sort (far first).
	if (order_count > 1) {
		qsort(order, order_count, sizeof(order[0]), shared_client_sort);
	}

	struct comp_target *ct = msc->shared_target;

	// Per-eye tile = the display; combined atlas = 2 tiles (stereo) side by side.
	int32_t panel_px_w = 0, panel_px_h = 0;
	float panel_m_w = 0.0f, panel_m_h = 0.0f;
	shared_panel_dims(msc, &panel_px_w, &panel_px_h, &panel_m_w, &panel_m_h);
	int eye_w = (int)panel_px_w;
	int eye_h = (int)panel_px_h;
	if (eye_w <= 0 || eye_h <= 0) {
		eye_w = (int)ct->width;
		eye_h = (int)ct->height;
	}
	const uint32_t tile_columns = 2; // M1: always stereo
	const uint32_t tile_rows = 1;

	// Atlas format: a SINGLE stable format (the target's) so the atlas is created
	// once, never per-frame. Clients can submit different swapchain formats (two
	// identical cubes can land on SRGB vs UNORM); vkCmdBlitImage converts each into
	// the atlas. Keying recreation on a per-client format made the atlas thrash
	// (rebuild every frame → full-screen blink) because the painter order — and
	// thus which client is order[0] — alternates frame to frame.
	VkFormat atlas_format = ct->format;
	if (!shared_ensure_atlas(msc, vk, eye_w, eye_h, tile_columns, atlas_format)) {
		return;
	}

	// Per-eye parallax inputs (M2): the predicted eye positions from the one
	// display processor, with a nominal 64 mm IPD @ display nominal-z fallback
	// when no eye tracker has lock (sim has none). px-per-meter converts the
	// projected window meters into display px.
	struct xrt_eye_positions eye_pos = {0};
	if (msc->shared_dp != NULL) {
		(void)xrt_display_processor_get_predicted_eye_positions(msc->shared_dp, &eye_pos);
	}
	// FRAME_TICK viewer (the DP's own eyes, before the nominal fallback below):
	// same rule as the Windows service — held across a short dropout, invalid
	// after ~30 frames so the controller sees "tracking lost", not a frozen eye.
	if (eye_pos.valid && eye_pos.count >= 2) {
		msc->shared_tick_viewer[0] = 0.5f * (eye_pos.eyes[0].x + eye_pos.eyes[1].x);
		msc->shared_tick_viewer[1] = 0.5f * (eye_pos.eyes[0].y + eye_pos.eyes[1].y);
		msc->shared_tick_viewer[2] = 0.5f * (eye_pos.eyes[0].z + eye_pos.eyes[1].z);
		msc->shared_tick_viewer_valid = true;
		msc->shared_tick_viewer_fail_count = 0;
	} else if (msc->shared_tick_viewer_valid && ++msc->shared_tick_viewer_fail_count >= 30) {
		msc->shared_tick_viewer_valid = false;
	}
	if (!eye_pos.valid || eye_pos.count < 2) {
		float nom_y = (msc->base.info.nominal_viewer_y_m != 0.0f) ? msc->base.info.nominal_viewer_y_m : 0.0f;
		float nom_z = (msc->base.info.nominal_viewer_z_m > 0.0f) ? msc->base.info.nominal_viewer_z_m : 0.6f;
		eye_pos.eyes[0] = (struct xrt_eye_position){-0.032f, nom_y, nom_z};
		eye_pos.eyes[1] = (struct xrt_eye_position){0.032f, nom_y, nom_z};
		eye_pos.count = 2;
		eye_pos.valid = true;
	}
	float disp_w_m = panel_m_w;
	float disp_h_m = panel_m_h;
	if (disp_w_m <= 0.0f || disp_h_m <= 0.0f) {
		disp_w_m = 0.301f;
		disp_h_m = 0.196f;
	}
	float px_per_m_x = (float)eye_w / disp_w_m;
	float px_per_m_y = (float)eye_h / disp_h_m;

	// Wait for the previous frame's fence on whatever buffer we'll reuse —
	// bounded, with the same stall deadline as the per-session path (#1007): on
	// expiry skip the frame (the panel keeps the last image) and only poll until
	// the fence lands.
	if (msc->shared_fenced_buffer >= 0) {
		const int64_t budget_ns = msc->shared_gpu_stalled ? 0 : MULTI_FENCE_DEADLINE_NS;
		VkResult fret = multi_wait_fences_bounded(vk, 1, &msc->shared_fences[msc->shared_fenced_buffer],
		                                          budget_ns, "shared previous frame");
		if (fret == VK_TIMEOUT) {
			if (!msc->shared_gpu_stalled) {
				msc->shared_gpu_stalled = true;
				msc->shared_gpu_stalled_since_ns = os_monotonic_get_ns();
				U_LOG_W(
				    "[#59] shared surface STALLED: GPU work not done after %d ms - skipping frames "
				    "(#1007)",
				    (int)(MULTI_FENCE_DEADLINE_NS / U_TIME_1MS_IN_NS));
			}
			return;
		}
		if (msc->shared_gpu_stalled) {
			msc->shared_gpu_stalled = false;
			U_LOG_W("[#59] shared surface recovered after %.1f s stalled (#1007)",
			        (double)(os_monotonic_get_ns() - msc->shared_gpu_stalled_since_ns) / 1e9);
		}
		msc->shared_fenced_buffer = -1;
	}

	// Frame pacing (the shared target is the only consumer; it must drive pacing).
	{
		int64_t frame_id = -1, wake = 0, desired = 0, slop = 0, predicted = 0;
		comp_target_calc_frame_pacing(ct, &frame_id, &wake, &desired, &slop, &predicted);
		int64_t now_ns = os_monotonic_get_ns();
		comp_target_mark_wake_up(ct, frame_id, now_ns);
		comp_target_mark_begin(ct, frame_id, now_ns);
	}

	uint32_t buffer_index = 0;
	ct->acquire_timeout_ns = MULTI_ACQUIRE_TIMEOUT_NS; // #1007
	VkResult ret = comp_target_acquire(ct, &buffer_index);
	if (ret == VK_TIMEOUT || ret == VK_NOT_READY) {
		static uint32_t shared_acquire_timeouts = 0;
		if ((shared_acquire_timeouts++ % 60) == 0) {
			U_LOG_W("[#59] shared acquire timed out - skipping frame (#1007, x%u)",
			        shared_acquire_timeouts);
		}
		return;
	}
	if (ret == VK_ERROR_OUT_OF_DATE_KHR || ret == VK_ERROR_SURFACE_LOST_KHR) {
		// Edge-logged, not per frame: a surface that is gone stays gone for
		// as long as the controller is backgrounded (#1006 device test).
		static VkResult last_skip = VK_SUCCESS;
		if (ret != last_skip) {
			U_LOG_W("[#59] shared acquire %s, skipping frames until it changes", vk_result_string(ret));
			last_skip = ret;
		}
#ifdef COMP_MULTI_PER_SESSION_TARGET
		// Android overlay (#1006): the controller's surface is reborn on every
		// background/resume, and the swapchain target asks its caller to
		// rebuild (OUT_OF_DATE). The shared ring has no in-place recreate, so
		// release the target and let the next frame rebuild it — and the
		// framebuffers sized to it — against the surface that is live now.
		if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
			last_skip = VK_SUCCESS;
			shared_target_release(msc, vk);
		}
#endif
		return;
	}
	if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
		U_LOG_E("[#59] shared acquire failed: %s", vk_result_string(ret));
		return;
	}
	if (buffer_index >= msc->shared_buffer_count) {
		U_LOG_E("[#59] shared buffer_index %u out of range", buffer_index);
		return;
	}

	vk->vkResetFences(vk->device, 1, &msc->shared_fences[buffer_index]);

	uint32_t fb_w = ct->width, fb_h = ct->height;
	VkFormat fb_fmt = ct->format;
	VkFramebuffer framebuffer =
	    (msc->shared_framebuffers != NULL) ? msc->shared_framebuffers[buffer_index] : VK_NULL_HANDLE;

	VkCommandBuffer cmd = msc->shared_cmd_buffers[buffer_index];
	vk->vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo begin_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vk->vkBeginCommandBuffer(cmd, &begin_info) != VK_SUCCESS) {
		return;
	}

	VkImageSubresourceRange atlas_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

	// Atlas → TRANSFER_DST, then clear to the spatial-desktop backdrop (#1a1a1a).
	VkImageMemoryBarrier atlas_to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .image = msc->shared_atlas_image,
	    .subresourceRange = atlas_range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &atlas_to_dst);

	VkClearColorValue backdrop = {.float32 = {0.1f, 0.1f, 0.1f, 1.0f}};
	vk->vkCmdClearColorImage(cmd, msc->shared_atlas_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &backdrop, 1,
	                         &atlas_range);
	// Atlas → COLOR_ATTACHMENT for the content + decoration passes (the backdrop
	// clear above was the atlas's only TRANSFER write). Content composites with a
	// rounded-rect + edge-feather shader (Task 9) instead of a hard vkCmdBlitImage,
	// so each window's corners match the shell's rounded focus ring and its edges
	// feather into the backdrop. The decorations (chrome/overlays/cursor) follow in
	// the same COLOR_ATTACHMENT layout.
	VkImageMemoryBarrier atlas_to_color = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .image = msc->shared_atlas_image,
	    .subresourceRange = atlas_range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
	                         0, NULL, 0, NULL, 1, &atlas_to_color);

	// Composite each client's content into its window rect, per eye, with rounded
	// corners + feathered edges. ONE render pass over the whole atlas so overlapping
	// windows blend in painter (far→near, already-sorted) submission order; every
	// content source image must therefore be SHADER_READ before the pass begins.
	//
	// ADR-044 §1: the content pass draws into the same target as the decorations
	// (#1795). Sources are sampled as their DECLARED format, so the target must
	// encode on write: through the atlas's `_SRGB` view (or an `_SRGB` atlas).
	// Rendering into the encoded atlas through its UNORM view stored the decoded
	// (linear) values of an `_SRGB` client raw, one decode too dark. Under the
	// legacy hatch the target is the UNORM atlas view, as before.
	struct shared_deco_target content_target = {0};
	if (shared_resolve_deco_target(msc, vk, &content_target) && content_target.content != NULL) {
		struct comp_multi_content_blend *content_blend = content_target.content;
		// Corner radius matches the shell focus ring (fh*0.045) so the content
		// corners are concentric with it; feather is ~2 px of the window height,
		// capped at the radius (Windows caps so feather_band = feather/ry ≤ 1).
		const float CONTENT_CORNER_RADIUS_FRAC = 0.045f;
		const float CONTENT_FEATHER_PX = 2.0f;

		// Collect the unique (image, array-layer) content sources across all
		// clients and transition them GENERAL → SHADER_READ in one batch (barriers
		// can't sit inside the render pass).
		VkImage uniq[COMP_MULTI_CONTENT_BLEND_MAX_IMAGES];
		uint32_t uniq_arr[COMP_MULTI_CONTENT_BLEND_MAX_IMAGES];
		uint32_t uniq_n = 0;
		for (uint32_t c = 0; c < order_count; c++) {
			struct shared_client_render *e = &order[c];
			for (uint32_t v = 0; v < e->view_count; v++) {
				int tw = 0, th = 0;
				VkFormat fmt = VK_FORMAT_UNDEFINED;
				VkImageView iv = VK_NULL_HANDLE;
				VkImage im = VK_NULL_HANDLE;
				uint32_t ai = 0;
				if (!get_session_layer_view(e->layer, v, &tw, &th, &fmt, &iv, &im, &ai)) {
					continue;
				}
				bool found = false;
				for (uint32_t u = 0; u < uniq_n; u++) {
					if (uniq[u] == im && uniq_arr[u] == ai) {
						found = true;
						break;
					}
				}
				if (!found && uniq_n < COMP_MULTI_CONTENT_BLEND_MAX_IMAGES) {
					uniq[uniq_n] = im;
					uniq_arr[uniq_n] = ai;
					uniq_n++;
				}
			}
			// The client's window-space HUD image (binding 1) is sampled in the
			// same render pass, so it needs the same GENERAL → SHADER_READ
			// transition; collect it (array-layer 0) alongside the content.
			VkFormat hud_fmt = VK_FORMAT_UNDEFINED;
			const struct xrt_layer_window_space_data *hud_ws = NULL;
			bool hud_flip = false;
			float hud_premul = 0.0f;
			VkImage hud_im = shared_find_client_hud(e, &hud_fmt, &hud_ws, &hud_flip, &hud_premul);
			if (hud_im != VK_NULL_HANDLE) {
				bool found = false;
				for (uint32_t u = 0; u < uniq_n; u++) {
					if (uniq[u] == hud_im && uniq_arr[u] == 0) {
						found = true;
						break;
					}
				}
				if (!found && uniq_n < COMP_MULTI_CONTENT_BLEND_MAX_IMAGES) {
					uniq[uniq_n] = hud_im;
					uniq_arr[uniq_n] = 0;
					uniq_n++;
				}
			}
		}
		if (uniq_n > 0) {
			VkImageMemoryBarrier pre[COMP_MULTI_CONTENT_BLEND_MAX_IMAGES];
			for (uint32_t u = 0; u < uniq_n; u++) {
				pre[u] = (VkImageMemoryBarrier){
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = 0,
				    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
				    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .image = uniq[u],
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, uniq_arr[u], 1},
				};
			}
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL,
			                         uniq_n, pre);
		}

		comp_multi_content_blend_begin(content_blend, vk, cmd, content_target.fb, (uint32_t)msc->shared_atlas_w,
		                               (uint32_t)msc->shared_atlas_h);
		// Per client (far→near), per eye: project the window rect, clip it to the
		// eye tile, remap the source sub-rect, and draw with rounded-rect coverage.
		// M2: a placed window projects its center pose through each eye onto the
		// panel (Z=0), so z>0 windows float toward the viewer; an unplaced lone app
		// uses the flat full-display px-rect (M1). The client's own views supply
		// its internal stereo.
		for (uint32_t c = 0; c < order_count; c++) {
			struct shared_client_render *e = &order[c];
			bool flip_y = e->layer->data.flip_y;
			float corner_aspect = (e->win_h_m > 0.0f) ? (e->win_w_m / e->win_h_m) : 1.0f;
			float win_h_px = (float)(e->win_h > 0 ? e->win_h : eye_h);
			float edge_feather = CONTENT_FEATHER_PX / win_h_px;
			if (edge_feather > CONTENT_CORNER_RADIUS_FRAC) {
				edge_feather = CONTENT_CORNER_RADIUS_FRAC;
			}

			// Focus tint (#59 Task 10, Windows parity): when the controller's pushed
			// style enables a glow (it toggles intensity by focus), fade the content
			// toward the glow color across the feather band. Widen the feather to the
			// style's band so the highlight reads as a soft glow rather than a 2 px
			// line — capped at the corner radius (Windows caps feather/ry ≤ 1). The
			// tint follows the window's tilt for free because it rides the content
			// quad (axis-aligned or projected). Replaces the old shell overlay ring.
			float glow_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
			float glow_intensity = 0.0f;
			// Tint only the FOCUSED client (the controller pushes a glow style for
			// every windowed client; the runtime gates on focus, like D3D11).
			if (comp_multi_workspace_is_focused(&e->mc->base.base)) {
				struct comp_multi_client_style st;
				if (comp_multi_workspace_get_client_style(&e->mc->base.base, &st) &&
				    st.focus_glow_intensity > 0.0f) {
					glow_intensity = st.focus_glow_intensity;
					glow_color[0] = st.focus_glow_color[0];
					glow_color[1] = st.focus_glow_color[1];
					glow_color[2] = st.focus_glow_color[2];
					glow_color[3] = st.focus_glow_color[3];
					// The style colour is display-referred. An encoding target
					// would encode it again, so hand the shader its linear value
					// (a constant, like a clear colour; ADR-044 §2).
					if (content_target.honest) {
						for (int k = 0; k < 3; k++) {
							glow_color[k] = u_color_srgb_decode(glow_color[k]);
						}
					}
					if (st.edge_feather_meters > 0.0f && e->win_h_m > 0.0f) {
						float sf = st.edge_feather_meters / e->win_h_m;
						if (sf > edge_feather) {
							edge_feather = sf;
						}
						if (edge_feather > CONTENT_CORNER_RADIUS_FRAC) {
							edge_feather = CONTENT_CORNER_RADIUS_FRAC;
						}
					}
				}
			}

			// First window-space HUD layer for this client — composited INTO the
			// content draw (binding 1) so it shares the window's rounded-corner
			// clip, the focus glow (applied OVER it) and rotation. Mirrors the
			// D3D11 monolith HUD compose (d3d11_service_shaders.h:854-914,
			// comp_d3d11_service.cpp ~7318): hud_dst_rect lives in window-local
			// [0,1] UV — the shader's uv01 (axis) / v_win_uv (quad) domain.
			VkFormat hud_fmt = VK_FORMAT_UNDEFINED;
			const struct xrt_layer_window_space_data *hud_ws = NULL;
			bool hud_flip = false;
			float hud_premul = 0.0f;
			VkImage hud_img = shared_find_client_hud(e, &hud_fmt, &hud_ws, &hud_flip, &hud_premul);
			// Source sub-rect → normalized UV (flip baked into signed height).
			float hud_src_u = hud_ws ? hud_ws->sub.norm_rect.x : 0.0f;
			float hud_src_v = hud_ws ? (hud_flip ? hud_ws->sub.norm_rect.y + hud_ws->sub.norm_rect.h
			                                     : hud_ws->sub.norm_rect.y)
			                         : 0.0f;
			float hud_src_w = hud_ws ? hud_ws->sub.norm_rect.w : 0.0f;
			float hud_src_h = hud_ws ? (hud_flip ? -hud_ws->sub.norm_rect.h : hud_ws->sub.norm_rect.h) : 0.0f;
			// Fill the HUD push-constant fields of a content PC (axis or quad —
			// same field names). Per-eye disparity shifts the HUD in window-local
			// UV (3D only): eye 0 → -disparity/2, eye 1 → +disparity/2.
#define SHARED_SET_HUD_PC(PCV)                                                                                       \
	do {                                                                                                       \
		if (hud_ws != NULL) {                                                                               \
			float es = (tile_columns > 1) ? ((eye == 0) ? -hud_ws->disparity * 0.5f                     \
			                                            : hud_ws->disparity * 0.5f)                      \
			                              : 0.0f;                                                          \
			(PCV).hud_dst_rect[0] = hud_ws->x + es;                                                     \
			(PCV).hud_dst_rect[1] = hud_ws->y;                                                          \
			(PCV).hud_dst_rect[2] = hud_ws->width;                                                      \
			(PCV).hud_dst_rect[3] = hud_ws->height;                                                     \
			(PCV).hud_src_rect[0] = hud_src_u;                                                          \
			(PCV).hud_src_rect[1] = hud_src_v;                                                          \
			(PCV).hud_src_rect[2] = hud_src_w;                                                          \
			(PCV).hud_src_rect[3] = hud_src_h;                                                          \
			(PCV).hud_present = 1.0f;                                                                   \
			(PCV).hud_premul = hud_premul;                                                              \
		}                                                                                                  \
	} while (0)

			for (uint32_t eye = 0; eye < tile_columns; eye++) {
				uint32_t v = (eye < e->view_count) ? eye : (e->view_count - 1);
				int tw = 0, th = 0;
				VkFormat fmt = VK_FORMAT_UNDEFINED;
				VkImageView iv = VK_NULL_HANDLE;
				VkImage im = VK_NULL_HANDLE;
				uint32_t ai = 0;
				if (!get_session_layer_view(e->layer, v, &tw, &th, &fmt, &iv, &im, &ai)) {
					continue;
				}
				int sx = e->layer->data.proj.v[v].sub.rect.offset.w;
				int sy = e->layer->data.proj.v[v].sub.rect.offset.h;
				// Full source image dims for UV normalization (the sub-rect is a
				// tile within the worst-case swapchain image).
				struct comp_swapchain *sc = comp_swapchain(e->layer->xscs[v]);
				float img_w = (float)sc->vkic.info.width;
				float img_h = (float)sc->vkic.info.height;
				if (img_w <= 0.0f || img_h <= 0.0f) {
					continue;
				}

				int tile_x0_e = (int)eye * eye_w;

				// Rotated window (Task 10): project the tilted window-local corners
				// per eye into a perspective quad (mirrors the D3D11 quad_mode path).
				// The whole window maps to win-local UV [0,1], so the rounded-corner
				// SDF stays at the window's real corners under tilt. The eye-tile
				// scissor confines the quad; no proportional source remap is needed
				// (the source sub-rect spans the full window). Only for placed
				// windows — an unplaced lone app is axis-aligned by definition.
				if (e->rotated && e->placed) {
					uint32_t ei = (eye < eye_pos.count) ? eye : (eye_pos.count - 1);
					float corners[4][4];
					shared_project_quad_for_eye(e->pose_x, e->pose_y, e->pose_z, &e->pose_q,
					                            e->win_w_m, e->win_h_m, eye_pos.eyes[ei].x,
					                            eye_pos.eyes[ei].y, eye_pos.eyes[ei].z, tile_x0_e,
					                            eye_w, eye_h, (int)msc->shared_atlas_w,
					                            (int)msc->shared_atlas_h, px_per_m_x, px_per_m_y,
					                            corners);
					// Source sub-rect → normalized UV with flip baked into scale.y.
					float so_y = (float)(flip_y ? sy + th : sy);
					float ss_y = (float)(flip_y ? -th : th);
					struct comp_multi_content_pc_quad pcq = {
					    .src_uv_off = {(float)sx / img_w, so_y / img_h},
					    .src_uv_scale = {(float)tw / img_w, ss_y / img_h},
					    .corner_radius = CONTENT_CORNER_RADIUS_FRAC,
					    .corner_aspect = corner_aspect,
					    .edge_feather = edge_feather,
					    .use_src_alpha = 0.0f, // content is opaque; coverage only
					    .glow_color = {glow_color[0], glow_color[1], glow_color[2], glow_color[3]},
					    .glow_intensity = glow_intensity,
					};
					memcpy(pcq.corners, corners, sizeof(corners));
					SHARED_SET_HUD_PC(pcq);
					comp_multi_content_blend_draw_quad(
					    content_blend, vk, cmd, im, ai, fmt, hud_img, hud_fmt, &pcq, tile_x0_e, 0,
					    (uint32_t)eye_w, (uint32_t)eye_h, (uint32_t)msc->shared_atlas_w,
					    (uint32_t)msc->shared_atlas_h);
					continue;
				}

				int rx = e->win_x, ry = e->win_y, rw = e->win_w, rh = e->win_h;
				if (e->placed) {
					uint32_t ei = (eye < eye_pos.count) ? eye : (eye_pos.count - 1);
					shared_project_rect_for_eye(e->pose_x, e->pose_y, e->pose_z, e->win_w_m,
					                            e->win_h_m, eye_pos.eyes[ei].x,
					                            eye_pos.eyes[ei].y, eye_pos.eyes[ei].z, eye_w,
					                            eye_h, px_per_m_x, px_per_m_y, &rx, &ry, &rw, &rh);
				}
				if (rw <= 0 || rh <= 0) {
					continue;
				}
				int tile_x0 = (int)eye * eye_w;
				float fdx0 = (float)(tile_x0 + rx);
				float fdy0 = (float)ry;
				float fdx1 = fdx0 + (float)rw;
				float fdy1 = fdy0 + (float)rh;
				// Source span (flip_y maps top↔bottom → negative src_uv_scale.y).
				float fsx0 = (float)sx;
				float fsx1 = (float)(sx + tw);
				float fsy0 = (float)(sy + (flip_y ? th : 0));
				float fsy1 = (float)(sy + (flip_y ? 0 : th));
				// Clip the destination to the tile bounds; a projected/edge window
				// can overflow its tile or the atlas. Map the clip back into the
				// source proportionally; the window-local UV domain (ux/uy) keeps the
				// rounded corners at the window's real corners even when clipped.
				float cdx0 = fmaxf(fdx0, (float)tile_x0);
				float cdx1 = fminf(fdx1, (float)(tile_x0 + eye_w));
				float cdy0 = fmaxf(fdy0, 0.0f);
				float cdy1 = fminf(fdy1, (float)eye_h);
				if (cdx1 - cdx0 < 1.0f || cdy1 - cdy0 < 1.0f) {
					continue;
				}
				float ux0 = (cdx0 - fdx0) / (fdx1 - fdx0), ux1 = (cdx1 - fdx0) / (fdx1 - fdx0);
				float uy0 = (cdy0 - fdy0) / (fdy1 - fdy0), uy1 = (cdy1 - fdy0) / (fdy1 - fdy0);
				float nsx0 = fsx0 + ux0 * (fsx1 - fsx0);
				float nsx1 = fsx0 + ux1 * (fsx1 - fsx0);
				float nsy0 = fsy0 + uy0 * (fsy1 - fsy0);
				float nsy1 = fsy0 + uy1 * (fsy1 - fsy0);

				struct comp_multi_content_pc pc = {
				    .src_uv_off = {nsx0 / img_w, nsy0 / img_h},
				    .src_uv_scale = {(nsx1 - nsx0) / img_w, (nsy1 - nsy0) / img_h},
				    .win_uv_off = {ux0, uy0},
				    .win_uv_scale = {ux1 - ux0, uy1 - uy0},
				    .corner_radius = CONTENT_CORNER_RADIUS_FRAC,
				    .corner_aspect = corner_aspect,
				    .edge_feather = edge_feather,
				    .glow_intensity = glow_intensity,
				    .glow_color = {glow_color[0], glow_color[1], glow_color[2], glow_color[3]},
				};
				SHARED_SET_HUD_PC(pc);
				comp_multi_content_blend_draw(content_blend, vk, cmd, im, ai, fmt, hud_img, hud_fmt,
				                              &pc, (int32_t)cdx0, (int32_t)cdy0,
				                              (uint32_t)(cdx1 - cdx0), (uint32_t)(cdy1 - cdy0));
			}
#undef SHARED_SET_HUD_PC
		}
		comp_multi_content_blend_end(content_blend, vk, cmd);

		// Restore the cross-process sources to GENERAL (their rest layout).
		if (uniq_n > 0) {
			VkImageMemoryBarrier post[COMP_MULTI_CONTENT_BLEND_MAX_IMAGES];
			for (uint32_t u = 0; u < uniq_n; u++) {
				post[u] = (VkImageMemoryBarrier){
				    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
				    .dstAccessMask = 0,
				    .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
				    .image = uniq[u],
				    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, uniq_arr[u], 1},
				};
			}
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL,
			                         uniq_n, post);
		}
	}

	// Make content's color-attachment writes visible to the decoration render pass
	// (both render into the atlas as a color attachment, in separate render passes).
	VkImageMemoryBarrier atlas_content_to_deco = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .image = msc->shared_atlas_image,
	    .subresourceRange = atlas_range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1,
	                         &atlas_content_to_deco);

	shared_composite_decorations(msc, vk, cmd, order, order_count, &eye_pos, eye_w, eye_h, px_per_m_x, px_per_m_y,
	                             tile_columns);

	// Atlas → SHADER_READ for the weave.
	VkImageMemoryBarrier atlas_to_read = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = msc->shared_atlas_image,
	    .subresourceRange = atlas_range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &atlas_to_read);

	// Target → COLOR_ATTACHMENT for the weave.
	VkImageMemoryBarrier pre_weave = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .image = ct->images[buffer_index].handle,
	    .subresourceRange = atlas_range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         0, 0, NULL, 0, NULL, 1, &pre_weave);

	if (msc->shared_dp != NULL) {
		xrt_display_processor_set_target_color_view(msc->shared_dp, ct->images[buffer_index].view);
		xrt_display_processor_process_atlas(msc->shared_dp, cmd,
		                                    (VkImage_XDP)msc->shared_atlas_image, msc->shared_atlas_view,
		                                    (uint32_t)eye_w, (uint32_t)eye_h, tile_columns, tile_rows,
		                                    (VkFormat_XDP)atlas_format, framebuffer,
		                                    (VkImage_XDP)ct->images[buffer_index].handle, fb_w, fb_h,
		                                    (VkFormat_XDP)fb_fmt, 0, 0, 0, 0);
	}

	// Target → PRESENT_SRC.
	VkImageMemoryBarrier post_weave = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = 0,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	    .image = ct->images[buffer_index].handle,
	    .subresourceRange = atlas_range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &post_weave);

	if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
		return;
	}

	VkSemaphore wait_sem = ct->semaphores.present_complete;
	VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSemaphore signal_sem = ct->semaphores.render_complete;
	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = (wait_sem != VK_NULL_HANDLE) ? 1 : 0,
	    .pWaitSemaphores = (wait_sem != VK_NULL_HANDLE) ? &wait_sem : NULL,
	    .pWaitDstStageMask = (wait_sem != VK_NULL_HANDLE) ? &wait_stage : NULL,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	    .signalSemaphoreCount = (signal_sem != VK_NULL_HANDLE) ? 1 : 0,
	    .pSignalSemaphores = (signal_sem != VK_NULL_HANDLE) ? &signal_sem : NULL,
	};
	// Same external-synchronization rule as the per-session path above (#1036).
	vk_queue_lock(vk->main_queue);
	ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit_info, msc->shared_fences[buffer_index]);
	vk_queue_unlock(vk->main_queue);
	if (ret != VK_SUCCESS) {
		U_LOG_E("[#59] shared submit failed: %s", vk_result_string(ret));
		return;
	}

	// Cross-device shared memory has no GPU-level sync between app and compositor
	// devices (same rationale as the per-session path) — wait before present.
	// Bounded (#1007): on expiry hand the fence to the next frame's top-of-loop
	// wait (which applies the stall deadline); present is GPU-ordered anyway.
	if (multi_wait_fences_bounded(vk, 1, &msc->shared_fences[buffer_index], MULTI_FENCE_DEADLINE_NS,
	                              "shared render") == VK_TIMEOUT) {
		msc->shared_fenced_buffer = (int)buffer_index;
	} else {
		msc->shared_fenced_buffer = -1;
	}

	ret = comp_target_present(ct, vk->main_queue->queue, buffer_index, 0, display_time_ns, 0);

	// One FRAME_TICK per rendered frame for the controller (coalesced by the
	// IPC queue): it paces its per-frame work on these and casts its hit-test
	// ray from the tracked viewer they carry.
	if (msc->workspace_active) {
		struct comp_multi_frame_tick tick = {
		    .timestamp_ns = (uint64_t)os_monotonic_get_ns(),
		    .viewer_x = msc->shared_tick_viewer[0],
		    .viewer_y = msc->shared_tick_viewer[1],
		    .viewer_z = msc->shared_tick_viewer[2],
		    .viewer_valid = msc->shared_tick_viewer_valid,
		};
		comp_multi_workspace_get_pointer_px(&tick.cursor_x, &tick.cursor_y);
		comp_multi_workspace_emit_frame_tick(&tick);
	}

	if (ret == VK_ERROR_OUT_OF_DATE_KHR || ret == VK_ERROR_SURFACE_LOST_KHR) {
		U_LOG_W("[#59] shared present %s", vk_result_string(ret));
	} else if (ret != VK_SUCCESS && ret != VK_SUBOPTIMAL_KHR) {
		U_LOG_E("[#59] shared present failed: %s", vk_result_string(ret));
	}

	// NOTE: do NOT retire the delivered frames here. Unlike the per-session path
	// (where each client owns a swapchain that persists its last present), the
	// shared surface rebuilds ONE atlas every compositor frame. Retiring would
	// clear `delivered`, so any client that did not submit a brand-new frame this
	// tick would fall back to backdrop → a per-window blink. Leaving `delivered`
	// sticky (the native compositor's model — it is overwritten on the next
	// delivery) means every placed client always has content to composite; a
	// frozen/slow client simply re-shows its last frame, exactly like a real
	// desktop window.
}
#endif // COMP_MULTI_SHARED_SURFACE

#ifdef COMP_MULTI_PER_SESSION_TARGET
/*!
 * Render all per-session clients to their own targets.
 * Called after xrt_comp_layer_commit() for sessions with external window handles.
 * macOS uses render_shared_surface_locked instead (one shared full-screen surface).
 *
 * @param msc The multi system compositor
 * @param display_time_ns The predicted display time
 */
static void
render_per_session_clients_locked(struct multi_system_compositor *msc, int64_t display_time_ns)
{
	COMP_TRACE_MARKER();

	struct vk_bundle *vk = comp_target_service_get_vk(msc->target_service);
	if (vk == NULL) {
		U_LOG_E("[per-session] No Vulkan bundle available from target service");
		return;
	}

	// #1005: render_lock held, list_and_timing_lock NOT held. Iterate the
	// frame's snapshot (render_set), never msc->clients directly, and only
	// RECORD retires — the main loop applies them under the lock.
	for (size_t k = 0; k < ARRAY_SIZE(msc->render_set); k++) {
		struct multi_compositor *mc = msc->render_set[k];

		if (mc == NULL || !mc->session_render.initialized) {
			continue;
		}

#ifdef XRT_OS_MACOS
		// Tier-2 deferred window placement (#59): apply a pending set_window_pose
		// once its size has settled (no newer pose for ~150 ms). Coalesces a layout
		// glide's per-frame poses into a single NSWindow resize + swapchain
		// recreate; recreating on every glide frame churns MoltenVK and tears down
		// every session a few seconds later. The reposition/resize + drawableSize
		// happen on the main thread inside comp_window_macos_set_window_rect; the
		// recreate flag drives the next acquire to rebuild at the new surface size.
		if (mc->session_render.resize_pending) {
			uint64_t now_ns = os_monotonic_get_ns();
			const uint64_t settle_ns = (uint64_t)150 * 1000 * 1000; // 150 ms
			if (now_ns - mc->session_render.resize_request_ns >= settle_ns) {
				comp_window_macos_set_window_rect(
				    mc->session_render.target, mc->session_render.resize_x,
				    mc->session_render.resize_y, mc->session_render.resize_w,
				    mc->session_render.resize_h);
				mc->session_render.swapchain_needs_recreate = true;
				mc->session_render.resize_pending = false;
				U_LOG_W("[#59] applied settled window rect (%d,%d %dx%d)",
				        mc->session_render.resize_x, mc->session_render.resize_y,
				        mc->session_render.resize_w, mc->session_render.resize_h);
			}
		}
#endif

		// A workspace-minimized client (#61) renders a black desktop canvas plus
		// the session-global overlays/cursor — NOT its content — so the taskbar
		// stays visible while minimized. The client app doesn't know it's
		// minimized, so it keeps submitting frames; force the black canvas
		// regardless of delivered state. A non-hidden client with no delivered
		// frame is skipped as before.
		bool hidden = comp_multi_workspace_is_window_hidden(&mc->base.base);
		if (!hidden && (!mc->delivered.active || mc->delivered.layer_count == 0)) {
			continue;
		}

#ifdef XRT_OS_WINDOWS
		// Skip rendering if self-owned window was closed
		if (mc->session_render.owns_window && mc->session_render.own_window != NULL &&
		    !comp_d3d11_window_is_valid(mc->session_render.own_window)) {
			U_LOG_W("[per-session] Client %zu: skipping (window closed)", k);
			msc->render_retire[k] = true;
			continue;
		}
#endif
#ifdef XRT_OS_MACOS
		// Skip rendering if macOS window was closed
		{
			extern bool oxr_macos_window_closed(void);
			if (oxr_macos_window_closed()) {
				msc->render_retire[k] = true;
				continue;
			}
		}
#endif

		// Render this session to its own target (black canvas + overlays if hidden)
		render_session_to_own_target(mc, vk, display_time_ns, hidden);
		mc->delivered.render_count++;

		// Retire the delivered frame for this session (applied by the main
		// loop under list_and_timing_lock, #1005).
		msc->render_retire[k] = true;
#ifdef XRT_OS_ANDROID
		// Repaint (DXR_ANDROID_OOP_REPAINT): keep the frame for the next tick
		// unless a new one replaces it, so every vblank gets a weave for the
		// eyes of that vblank. Not for a hidden client, and only when every
		// swapchain of the frame has another image for the client to render.
		if (!hidden && debug_get_bool_option_android_oop_repaint() && mc->delivered.active) {
			bool rereadable = mc->delivered.layer_count > 0;
			for (uint32_t li = 0; li < mc->delivered.layer_count && rereadable; li++) {
				for (size_t si = 0; si < ARRAY_SIZE(mc->delivered.layers[li].xscs); si++) {
					const struct xrt_swapchain *xsc = mc->delivered.layers[li].xscs[si];
					if (xsc != NULL && xsc->image_count < 2) {
						rereadable = false;
						break;
					}
				}
			}
			if (rereadable) {
				msc->render_retire[k] = false;
			}
		}
#endif
	}
}
#endif // COMP_MULTI_PER_SESSION_TARGET



static void
transfer_layers_locked(struct multi_system_compositor *msc, int64_t display_time_ns, int64_t system_frame_id)
{
	COMP_TRACE_MARKER();

	struct xrt_compositor *xc = &msc->xcn->base;

	struct multi_compositor *array[MULTI_MAX_CLIENTS] = {0};

	// To mark latching.
	int64_t now_ns = os_monotonic_get_ns();

	size_t count = 0;
	for (size_t k = 0; k < ARRAY_SIZE(array); k++) {
		struct multi_compositor *mc = msc->clients[k];

		// Array can be empty
		if (mc == NULL) {
			continue;
		}

		// Lazily initialize per-session render resources if session has external HWND or readback
		// This creates the per-session comp_target and display processor for multi-app support
		// Skip re-init if window close is in progress (avoids VK_ERROR_SURFACE_LOST_KHR on dead HWND).
		// Also require an ACTIVE session: end_session tears the target down on purpose
		// (xrEndSession when the app backgrounds behind a picker, #528) — re-initializing
		// here while it is still tearing down races vkCreateAndroidSurfaceKHR against the
		// old swapchain's BufferQueue connection (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR storm)
		// and pointlessly rebuilds a target no layers will reach. begin_session flips
		// session_active back on and the next pass re-inits from the then-current surface.
		// Shared spatial surface (#59): every client composites into ONE
		// service-owned full-screen window, so the per-client NSWindow/target/DP
		// is never created. The shared surface reads each client's delivered
		// frames directly (deliver_any_frames below still runs). On macOS /
		// desktop Linux this is always the case; on Android only while the
		// workspace overlay is active (#1006) — otherwise per-session as before.
		bool skip_session_render_init = multi_shared_surface_active(msc);
#ifdef XRT_OS_ANDROID
		// No live output surface in this process: creating the per-session
		// target cannot succeed (init_post_vulkan has no window), and retrying
		// it every frame floods the log — seen when a workspace overlay ends
		// before the main-service client's own surface is back (#1006). The
		// convergence pass that just ran tracks validity; retry once it is live.
		if (msc->android_window_valid_state != 1) {
			skip_session_render_init = true;
		}
#endif
		if (!skip_session_render_init && mc->state.session_active && multi_compositor_has_session_render(mc) &&
		    !mc->session_render.initialized && !mc->session_render.window_close_exit_sent &&
		    os_monotonic_get_ns() >= mc->session_render.init_retry_after_ns) {
			if (!multi_compositor_init_session_render(mc)) {
				// Back off instead of retrying every frame (#1006): e.g. two
				// main-service clients after a workspace overlay ends share the
				// process-global window, and the second one's target creation
				// fails until the first lets go — at panel rate that was a log
				// flood and wasted work.
				uint32_t n =
				    mc->session_render.init_fail_count < 3 ? mc->session_render.init_fail_count : 3;
				mc->session_render.init_fail_count++;
				mc->session_render.init_retry_after_ns =
				    os_monotonic_get_ns() + ((int64_t)1 << n) * U_TIME_1S_IN_NS; // 1, 2, 4, 8 s
			} else {
				mc->session_render.init_fail_count = 0;
			}
		}

		// Even if it's not shown, make sure that frames are delivered.
		multi_compositor_deliver_any_frames(mc, display_time_ns);

		// None of the data in this slot is valid, don't check access it.
		if (!mc->delivered.active) {
			continue;
		}

		// The client isn't visible, do not submit it's layers.
		if (!mc->state.visible) {
			// Need to drop delivered frame as it shouldn't be reused.
			multi_compositor_retire_delivered_locked(mc, now_ns);
			continue;
		}

		// Just in case.
		if (!mc->state.session_active) {
			U_LOG_W("Session is visible but not active.");

			// Need to drop delivered frame as it shouldn't be reused.
			multi_compositor_retire_delivered_locked(mc, now_ns);
			continue;
		}

		// The list_and_timing_lock is held when callign this function.
		multi_compositor_latch_frame_locked(mc, now_ns, system_frame_id);

		array[count++] = msc->clients[k];
	}

	// Sort the stack array
	qsort(array, count, sizeof(struct multi_compositor *), overlay_sort_func);

	// find first (ordered by bottom to top) active client to retrieve xrt_layer_frame_data
	const enum xrt_blend_mode blend_mode = find_active_blend_mode(array, count);

	const struct xrt_layer_frame_data data = {
	    .frame_id = system_frame_id,
	    .display_time_ns = display_time_ns,
	    .env_blend_mode = blend_mode,
	};
	xrt_comp_layer_begin(xc, &data);

	// Runtime-side 2D/3D toggle from qwerty V key for shared compositor path.
	// Per-session clients handle this in render_session_to_own_target().
#ifdef XRT_BUILD_DRIVER_QWERTY
	for (size_t k = 0; k < count; k++) {
		struct multi_compositor *mc = array[k];
		if (mc->session_render.initialized) {
			continue; // skip per-session clients
		}
		if (mc->xsysd != NULL) {
			// ADR-065: V toggles 2D <-> 3D, '0' / '1' select; one path for both.
			bool force_2d = false;
			if (qwerty_check_display_mode_toggle(mc->xsysd->xdevs, mc->xsysd->xdev_count, &force_2d)) {
				multi_apply_mode_key(mc, true, -1, force_2d, false, false);
			}

			// Rendering mode change from the qwerty 0/1 keys (disabled for legacy apps).
			//
			// #1499: this gate is DEAD in the server. legacy_app_tile_scaling has no
			// IPC carrier - it is computed in oxr_system_fill_in() inside the CLIENT
			// process and never crosses to the service - so the server's copy of it is
			// always false here and the keys always work. That is deliberate, not an
			// oversight to "fix": in service mode the PANEL LEASE owns the
			// display-global mode (ADR-035 D2), so the runtime's own operator input is
			// a lease-holder action, not a client request. A client that cannot fill
			// the mode the lease moved to is TOLD (the #1499 observation WARN in
			// oxr_session.c's XRT_SESSION_EVENT_RENDERING_MODE_CHANGE arm) and never
			// silently clamped; it is not given a veto over the other clients' display.
			if (!mc->msc->base.info.legacy_app_tile_scaling) {
				int render_mode = -1;
				if (qwerty_check_rendering_mode_change(mc->xsysd->xdevs, mc->xsysd->xdev_count,
				                                       &render_mode)) {
					multi_apply_mode_key(mc, false, render_mode, false, false, false);
				}
			}

			break; // one check per frame is enough
		}
	}
#endif

	// Note: qwerty input forwarding to main compositor removed (comp_main no longer exists).
	// Per-session windows handle their own input forwarding.

	// Copy all active layers (skip sessions with per-session rendering - Phase 4).
	for (size_t k = 0; k < count; k++) {
		struct multi_compositor *mc = array[k];
		assert(mc != NULL);

		// Skip sessions with per-session rendering - they render separately to their own targets
		if (mc->session_render.initialized) {
			continue;
		}

		// Sync hardware_display_3d for shared clients
		struct xrt_device *shared_head = (mc->xsysd != NULL) ? mc->xsysd->static_roles.head : NULL;
		if (shared_head != NULL && shared_head->hmd != NULL) {
			uint32_t idx = shared_head->hmd->active_rendering_mode_index;
			if (idx < shared_head->rendering_mode_count) {
				mc->hardware_display_3d = shared_head->rendering_modes[idx].hardware_display_3d;
			}
		}

		for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
			struct multi_layer_entry *layer = &mc->delivered.layers[i];

			// When 2D mode is active, override projection layers to mono (view_count=1)
			// so the main compositor's dispatch_graphics() uses full-width viewport
			// and skips weaving.
#ifdef XRT_BUILD_DRIVER_QWERTY
			bool override_mono = !mc->hardware_display_3d &&
			                     (layer->data.type == XRT_LAYER_PROJECTION ||
			                      layer->data.type == XRT_LAYER_PROJECTION_DEPTH) &&
			                     layer->data.view_count > 1;
			if (override_mono) {
				struct multi_layer_entry mono_layer = *layer;
				mono_layer.data.view_count = 1;
				switch (layer->data.type) {
				case XRT_LAYER_PROJECTION:
					do_projection_layer(xc, mc, &mono_layer, i);
					break;
				case XRT_LAYER_PROJECTION_DEPTH:
					do_projection_layer_depth(xc, mc, &mono_layer, i);
					break;
				default: break;
				}
				continue;
			}
#endif

			switch (layer->data.type) {
			case XRT_LAYER_PROJECTION: do_projection_layer(xc, mc, layer, i); break;
			case XRT_LAYER_PROJECTION_DEPTH: do_projection_layer_depth(xc, mc, layer, i); break;
			case XRT_LAYER_QUAD: do_quad_layer(xc, mc, layer, i); break;
			case XRT_LAYER_CUBE: do_cube_layer(xc, mc, layer, i); break;
			case XRT_LAYER_CYLINDER: do_cylinder_layer(xc, mc, layer, i); break;
			case XRT_LAYER_EQUIRECT1: do_equirect1_layer(xc, mc, layer, i); break;
			case XRT_LAYER_EQUIRECT2: do_equirect2_layer(xc, mc, layer, i); break;
			case XRT_LAYER_PASSTHROUGH: do_passthrough_layer(xc, mc, layer, i); break;
			case XRT_LAYER_ZONE_3D: do_zone_3d_layer(xc, mc, layer, i); break;
			case XRT_LAYER_LOCAL_2D:
				// 2D overlay consumed only by the per-session render path
				// (blit into the target's 2D region, #568); the shared/
				// downstream path has no consumer — drop quietly.
				break;
#ifdef COMP_MULTI_SHARED_SURFACE
			case XRT_LAYER_WINDOW_SPACE:
				// Window-space HUD: composited INTO the macOS shared-surface
				// content draw (binding 1 of comp_multi_content_blend, in
				// render_shared_surface_locked), not in this per-layer transfer.
				// Drop quietly here so it doesn't spam the log per-frame. Windows
				// handles it inline in the D3D11 monolith; other platforms still
				// fall to the default below (unchanged).
				break;
#endif
			default: U_LOG_E("Unhandled layer type '%i'!", layer->data.type); break;
			}
		}
	}
}

static void
broadcast_timings_to_clients(struct multi_system_compositor *msc, int64_t predicted_display_time_ns)
{
	COMP_TRACE_MARKER();

	os_mutex_lock(&msc->list_and_timing_lock);

	for (size_t i = 0; i < ARRAY_SIZE(msc->clients); i++) {
		struct multi_compositor *mc = msc->clients[i];
		if (mc == NULL) {
			continue;
		}

		os_mutex_lock(&mc->slot_lock);
		mc->slot_next_frame_display = predicted_display_time_ns;
		os_mutex_unlock(&mc->slot_lock);
	}

	os_mutex_unlock(&msc->list_and_timing_lock);
}

static void
broadcast_timings_to_pacers(struct multi_system_compositor *msc,
                            int64_t predicted_display_time_ns,
                            int64_t predicted_display_period_ns,
                            int64_t diff_ns)
{
	COMP_TRACE_MARKER();

	os_mutex_lock(&msc->list_and_timing_lock);

	for (size_t i = 0; i < ARRAY_SIZE(msc->clients); i++) {
		struct multi_compositor *mc = msc->clients[i];
		if (mc == NULL) {
			continue;
		}

		u_pa_info(                       //
		    mc->upa,                     //
		    predicted_display_time_ns,   //
		    predicted_display_period_ns, //
		    diff_ns);                    //

		os_mutex_lock(&mc->slot_lock);
		mc->slot_next_frame_display = predicted_display_time_ns;
		os_mutex_unlock(&mc->slot_lock);
	}

	msc->last_timings.predicted_display_time_ns = predicted_display_time_ns;
	msc->last_timings.predicted_display_period_ns = predicted_display_period_ns;
	msc->last_timings.diff_ns = diff_ns;

	os_mutex_unlock(&msc->list_and_timing_lock);
}

static void
wait_frame(struct os_precise_sleeper *sleeper, struct xrt_compositor *xc, int64_t frame_id, int64_t wake_up_time_ns)
{
	COMP_TRACE_MARKER();

	// Wait until the given wake up time.
	u_wait_until(sleeper, wake_up_time_ns);

	int64_t now_ns = os_monotonic_get_ns();

	// Signal that we woke up.
	xrt_comp_mark_frame(xc, frame_id, XRT_COMPOSITOR_FRAME_POINT_WOKE, now_ns);
}

static void
update_session_state_locked(struct multi_system_compositor *msc)
{
	struct xrt_compositor *xc = &msc->xcn->base;

	//! @todo Make this not be hardcoded.
	const struct xrt_begin_session_info begin_session_info = {
	    .view_type = XRT_VIEW_TYPE_STEREO,
	    .ext_hand_tracking_enabled = false,
	    .ext_hand_tracking_data_source_enabled = false,
	    .ext_eye_gaze_interaction_enabled = false,
	    .ext_hand_interaction_enabled = false,
	    .htc_facial_tracking_enabled = false,
	    .fb_body_tracking_enabled = false,
	    .fb_face_tracking2_enabled = false,
	    .meta_body_tracking_full_body_enabled = false,
	    .meta_body_tracking_calibration_enabled = false,
	};

	// #61: on macOS the shared spatial surface must keep rendering (empty backdrop
	// + DXR splash + launcher band) while a workspace CONTROLLER (the shell) is
	// connected, even with no active content app session — otherwise the render
	// thread sleeps and no window ever appears. A controller never xrBeginSession's
	// so it doesn't bump active_count; the activate handler sets workspace_active
	// (and wakes this thread). macOS-only: elsewhere effective_active ==
	// active_count, so the state machine is unchanged.
	uint64_t effective_active = msc->sessions.active_count;
#ifdef COMP_MULTI_SHARED_SURFACE
	if (msc->workspace_active) {
		effective_active = 1;
	}
#endif

	switch (msc->sessions.state) {
	case MULTI_SYSTEM_STATE_INIT_WARM_START:
		// Produce at least one frame on init.
		msc->sessions.state = MULTI_SYSTEM_STATE_STOPPING;
		xrt_comp_begin_session(xc, &begin_session_info);
		U_LOG_I("Doing warm start, %u active app session(s).", (uint32_t)msc->sessions.active_count);
		break;

	case MULTI_SYSTEM_STATE_STOPPED:
		if (effective_active == 0) {
			break;
		}

		msc->sessions.state = MULTI_SYSTEM_STATE_RUNNING;
		xrt_comp_begin_session(xc, &begin_session_info);
		U_LOG_I("Started native session, %u active app session(s).", (uint32_t)msc->sessions.active_count);
		break;

	case MULTI_SYSTEM_STATE_RUNNING:
		if (effective_active > 0) {
			break;
		}

		msc->sessions.state = MULTI_SYSTEM_STATE_STOPPING;
		U_LOG_D("Stopping native session, %u active app session(s).", (uint32_t)msc->sessions.active_count);
		break;

	case MULTI_SYSTEM_STATE_STOPPING:
		// Just in case
		if (effective_active > 0) {
			msc->sessions.state = MULTI_SYSTEM_STATE_RUNNING;
			U_LOG_D("Restarting native session, %u active app session(s).",
			        (uint32_t)msc->sessions.active_count);
			break;
		}

		msc->sessions.state = MULTI_SYSTEM_STATE_STOPPED;
		xrt_comp_end_session(xc);
		U_LOG_I("Stopped native session, %u active app session(s).", (uint32_t)msc->sessions.active_count);
		break;

	case MULTI_SYSTEM_STATE_INVALID:
	default:
		U_LOG_E("Got invalid state %u", msc->sessions.state);
		msc->sessions.state = MULTI_SYSTEM_STATE_STOPPING;
		assert(false);
	}
}

#ifdef XRT_OS_ANDROID
/*!
 * #563/#1039: converge every client's display processor onto the visibility of
 * its output window, once per frame.
 *
 * ## The call chain that produces the hidden edge
 *
 * ```
 * MonadoView.surfaceDestroyed              (app process, UI thread)
 *   -> Client.clearAppSurface              (synchronous binder, by design)
 *   -> MonadoImpl.clearAppSurface
 *   -> nativeClearAppSurface -> android_globals_clear_window   (generation++, valid=false)
 *   -> HERE
 * ```
 *
 * The counterpart edge is `Client.passAppSurface` -> `android_globals_store_window`.
 * `multi_compositor_{begin,end}_session` drive the same per-client state from the
 * session side, and the cached-DP re-adopt in `init_session_render` re-pushes it
 * (#1046).
 *
 * ## Why surface validity and NOT Activity onPause
 *
 * In multi-window only ONE Activity is top-resumed while BOTH windows are on
 * screen and weaving, so Activity lifecycle is the wrong signal — and the
 * runtime deliberately forwards none of it. Surface validity is the right one:
 * a visible-but-unfocused window keeps its surface (and keeps weaving), and a
 * multi-window relayout genuinely destroys and recreates the SurfaceView
 * surface, so the pause it produces is legitimate.
 *
 * ## What the DP is being told
 *
 * `on_pause` = "this session's window is not visible: stop weaving and RELEASE
 * your lens preference". It is NOT "force the panel to 2D" — the switchable
 * lens is display-global, so a window that flattened it on its own way out
 * would flatten it under a sibling that is still weaving. The vendor arbiter
 * ORs the per-window votes (on Android, the binder bind-refcount over the
 * multi-client backlight service), so "last one out turns the light off" —
 * i.e. #563 — falls out for free. Full contract in `xrt_display_processor.h`.
 *
 * ## Convergent, not edge-latched
 *
 * The decision is per client and lives in `session_render.dp_visibility`, so a
 * client whose per-session render came up AFTER the surface was lost still gets
 * its pause instead of silently holding a lens vote forever. The global
 * `android_window_valid_state` now only throttles the system-level log line.
 *
 * This pass is also the SINGLE WRITER of that state — begin_session /
 * end_session / init_session_render only move its inputs. They run on IPC
 * handler threads with `list_and_timing_lock` dropped, and a vendor on_pause is
 * a binder round-trip of tens of milliseconds, so letting them push directly
 * raced this pass: a session-end pause landed AFTER a surface-state resume had
 * recorded VISIBLE, leaving the DP released while the runtime believed it was
 * asserted — and with no edge left, nothing corrected it (seen on an NP02J).
 *
 * Known gap: a window that is fully OCCLUDED but whose surface still exists
 * produces no edge at all — SurfaceFlinger does not throttle occluded layers
 * (roadmap §6b), so there is no signal to key on. Such a window keeps weaving
 * and keeps its vote. Acceptable while N is small; revisit with #1038.
 */
static void
android_window_transition_locked(struct multi_system_compositor *msc)
{
	struct _ANativeWindow *window = NULL;
	uint64_t generation = 0;
	bool valid = false;
	android_globals_get_window_state(&window, &generation, &valid);

	const bool visible = valid && window != NULL;
	const int state = visible ? 1 : 0;

	if (state != msc->android_window_valid_state) {
		msc->android_window_valid_state = state;
		U_LOG_W("multi[#1039]: output surface %s (generation %llu)", visible ? "published" : "lost",
		        (unsigned long long)generation);
	}

	// Push to every client every frame; the per-client helper is a compare
	// and returns immediately unless THIS client's state actually changed,
	// so there is no per-frame logging and no repeated vtable call.
	//
	// A session's window is visible when the service has a live output
	// surface AND that session is running: end_session takes the window
	// away just as surely as surfaceDestroyed does, and folding both into
	// one convergent decision here is what keeps this the SINGLE writer.
	// #1278 weave-idle lens release: a live session that STOPS weaving (a
	// backgrounded 3D tab, a page that navigated to 2D content while the
	// session lingers, the satellite's scaled-refusal states) held its lens
	// vote forever — 3D lens over 2D content until teardown. Fold "the weave
	// has been idle" into the same convergent visibility decision: idle >
	// threshold reads as not-visible for lens purposes (on_pause releases the
	// binder vote), and the next successful submit flips it back (on_resume +
	// the per-weave re-assert). debug.dxr.weave_idle_release_ms tunes the
	// threshold; 0 disables. Prop re-read every ~4 s at 60 Hz.
	int64_t idle_thresh_ns = 2000 * 1000000LL;
	{
		static int64_t cached_ns = 2000 * 1000000LL;
		static int refresh = 0;
		if ((refresh++ & 0xFF) == 0) {
			char v[92] = {0};
			if (__system_property_get("debug.dxr.weave_idle_release_ms", v) > 0 && v[0] != '\0') {
				cached_ns = (int64_t)atoll(v) * 1000000LL;
			}
		}
		idle_thresh_ns = cached_ns;
	}
	const int64_t now_ns = os_monotonic_get_ns();

	for (size_t k = 0; k < ARRAY_SIZE(msc->clients); k++) {
		struct multi_compositor *mc = msc->clients[k];
		if (mc == NULL) {
			continue;
		}
		const bool active = mc->state.session_active;
		// #1387 defect 2: a client can be on the satellite WITHOUT a weave
		// engine — an APP-class (demo) session the satellite presents for
		// (#1377) never runs comp_multi_weave_submit, so engine_initialized
		// stays false for it. "Has something of ours been left painted on the
		// panel-global overlay" is the condition the stale-frame guard is
		// about, so it belongs in the idle test too. Read unlocked, like
		// last_submit_ns above and for the same reason (a plain bool, re-tested
		// under the weave mutex before anything acts on it). No behaviour
		// change today: nothing but the weave submit path presents on the
		// satellite, so sat_presented implies engine_initialized.
		const bool sat_painted = mc->weave.sat_presented;
		bool weave_idle = false;
		if (idle_thresh_ns > 0 && (mc->weave.engine_initialized || sat_painted) &&
		    mc->weave.last_submit_ns != 0 && (now_ns - mc->weave.last_submit_ns) > idle_thresh_ns) {
			weave_idle = true;
		}
		// #1278: the weave DP's lens vote is re-bound per WEAVE (not per the
		// session-render visibility state, which a pure present-owner may
		// never enter), so the idle release must hit the weave's own DP
		// directly — an edge here, cleared by the next submit. The weave
		// mutex guards mc->weave.dp against fini; the submit path never
		// takes list_and_timing_lock inside it, so the order is safe.
		//
		// TRYLOCK, never block: comp_multi_weave_fini() holds this mutex for
		// the whole weave-DP destroy — seconds when the vendor's core release
		// is slow — and that is exactly when a
		// paused client crosses the idle threshold. Blocking here parked the
		// IPC mainloop (holding render_lock + list_and_timing_lock) behind
		// fini; fini then unlocked and DESTROYED the mutex under the waiter,
		// which never woke, and the client's own destroy blocked on
		// render_lock forever: xrDestroySession never returned and the app
		// froze on resume (an emulator's pause -> resume, ~half the runs). A busy
		// mutex means the client is mid-submit or mid-teardown; this pass is
		// convergent, so the next tick (50 ms) retries. fini also clears
		// mutex_initialized under list_and_timing_lock before destroying the
		// mutex, so the check below can never see a destroyed one.
		if (weave_idle && !mc->weave.idle_released && mc->weave.mutex_initialized &&
		    os_mutex_trylock(&mc->weave.mutex) == 0) {
			// #1387 defect 2: TWO independent things happen on this edge and
			// they had been fused under one `dp != NULL` guard.
			//
			//  - the LENS vote release is the weave DP's, so it is correctly
			//    keyed on mc->weave.dp (a present-owner-only field);
			//  - the OVERLAY clear is about the panel-global surface and must
			//    fire for ANY client that painted it. An APP-class session on
			//    the satellite (#1377) has no weave.dp — its lens vote rides
			//    the session-render visibility path below instead — so under
			//    the old guard its last frame would have stayed frozen on the
			//    overlay forever, over whoever now owns the screen. That is the
			//    exact 91f071770 bug the clear was added for, re-entering
			//    through the door the guard left open.
			const bool has_weave_dp = mc->weave.dp != NULL;
			const bool sat_live = comp_multi_weave_android_satellite_presented(mc);
			if (!mc->weave.idle_released && (has_weave_dp || sat_live)) {
				mc->weave.idle_released = true;
				if (has_weave_dp) {
					xrt_display_processor_on_pause(mc->weave.dp);
				}
				// #1277 P2: wipe the satellite overlay — an idle client's
				// last woven frame otherwise stays frozen on screen,
				// painted over whatever now owns the panel.
				comp_multi_weave_android_satellite_clear(mc);
				U_LOG_W("weave(#1278): idle %.1fs — %s%s",
				        (double)(now_ns - mc->weave.last_submit_ns) / 1e9,
				        has_weave_dp ? "lens vote RELEASED (next weave re-asserts)"
				                     : "no weave DP (APP-class client)",
				        sat_live ? ", satellite overlay CLEARED" : "");
			}
			os_mutex_unlock(&mc->weave.mutex);
		}
		// #1006: in workspace overlay mode no per-session window is on screen —
		// the controller's surface is, composited through the ONE shared DP — so
		// every per-session DP in this process releases its lens vote (ADR-036
		// D7) and re-asserts when the overlay ends.
		const bool overlay = multi_shared_surface_active(msc);
		multi_compositor_set_window_visible_locked(
		    mc, visible && active && !weave_idle && !overlay,
		    overlay ? "workspace overlay active (#1006)"
		            : (!visible
		                   ? "surface lost"
		                   : (!active ? "session not active"
		                              : (weave_idle ? "weave idle (#1278)" : "surface live, session active"))));
	}

	// #1006: the shared DP's lens vote follows "overlay applied AND the
	// controller's surface is live" — the same convergent, edge-triggered rule
	// as the per-session DPs above. Deactivate therefore PAUSES it (never
	// destroys it, leia-plugin#39); a reactivate resumes it.
	if (msc->shared_dp != NULL) {
		const bool want_visible = multi_shared_surface_active(msc) && visible;
		const int want = want_visible ? MULTI_DP_VIS_VISIBLE : MULTI_DP_VIS_HIDDEN;
		if (msc->shared_dp_visibility != want) {
			msc->shared_dp_visibility = want;
			if (want_visible) {
				U_LOG_W(
				    "[#1006] shared DP: overlay on + surface live - resuming, re-asserting its lens "
				    "preference");
				xrt_display_processor_on_resume(msc->shared_dp);
			} else {
				U_LOG_W("[#1006] shared DP: %s - pausing, releasing its lens preference",
				        multi_shared_surface_active(msc) ? "controller surface lost" : "overlay off");
				xrt_display_processor_on_pause(msc->shared_dp);
			}
		}
	}
}

/*!
 * #1006 (ADR-036 D4): apply the requested Android workspace-overlay mode
 * (`workspace_active`, set by the IPC activate/deactivate/controller-loss arms)
 * on the RENDER THREAD, at the top of a frame, before the layer transfer — so
 * one frame never mixes the two shapes. Called with render_lock held and
 * list_and_timing_lock NOT held.
 *
 * - ON: frames go through render_shared_surface_locked; the shared target (the
 *   controller's own surface, published to android_globals) and the shared DP
 *   are created lazily there. The convergence pass that follows releases every
 *   per-session DP's lens vote in this same frame.
 * - OFF: release the shared target (so a per-session target can claim the
 *   process-global window again) but keep the shared DP, paused by the
 *   convergence pass; per-session rendering resumes.
 */
static void
android_overlay_transition(struct multi_system_compositor *msc)
{
	const bool want = msc->workspace_active; // plain bool, written under oth by the IPC arms
	if (want == msc->shared_mode_active) {
		return;
	}

	if (want) {
		uint32_t live_targets = 0;
		os_mutex_lock(&msc->list_and_timing_lock);
		for (size_t k = 0; k < ARRAY_SIZE(msc->clients); k++) {
			struct multi_compositor *mc = msc->clients[k];
			if (mc != NULL && mc->session_render.initialized && mc->session_render.target != NULL) {
				live_targets++;
			}
		}
		os_mutex_unlock(&msc->list_and_timing_lock);
		msc->shared_mode_active = true;
		U_LOG_W(
		    "[#1006] workspace overlay ON: every main-service client composites into the controller's "
		    "surface through ONE display processor; per-session DPs release their lens votes%s",
		    live_targets > 0 ? " (WARNING: a per-session target still holds the window)" : "");
	} else {
		msc->shared_mode_active = false;
		shared_target_release(msc, comp_target_service_get_vk(msc->target_service));
		U_LOG_W("[#1006] workspace overlay OFF: per-session rendering resumes");
	}
}

/*!
 * #1278: external tick for the convergent visibility pass. The multi main
 * loop only runs while a composited session is active — a PURE present-owner
 * weave client (the browser) leaves it parked, so the per-frame pass above
 * never ran for exactly the client the weave-idle release exists for. The IPC
 * server's 20 Hz mainloop calls this instead; the pass is convergent and
 * idempotent, so being driven from both contexts is safe.
 */
void
multi_system_compositor_android_visibility_tick(struct xrt_system_compositor *xsysc)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);
	if (msc == NULL) {
		return;
	}
	// #1005: the pass calls DP on_pause/on_resume, which must not overlap the
	// render thread's process_atlas on the same DP — that is render_lock's
	// job now that the frame no longer runs under list_and_timing_lock. If a
	// frame is in flight the main loop runs this very pass itself, so a busy
	// render_lock means "already covered": skip rather than block the IPC
	// mainloop behind a frame.
	if (os_mutex_trylock(&msc->render_lock) != 0) {
		return;
	}
	os_mutex_lock(&msc->list_and_timing_lock);
	android_window_transition_locked(msc);
	os_mutex_unlock(&msc->list_and_timing_lock);
	os_mutex_unlock(&msc->render_lock);
}
#endif // XRT_OS_ANDROID

static int
multi_main_loop(struct multi_system_compositor *msc)
{
	U_TRACE_SET_THREAD_NAME("Multi Client Module");
	os_thread_helper_name(&msc->oth, "Multi Client Module");

#ifdef XRT_OS_LINUX
	// Try to raise priority of this thread.
	u_linux_try_to_set_realtime_priority_on_thread(U_LOGGING_INFO, "Multi Client Module");
#endif

	struct xrt_compositor *xc = &msc->xcn->base;

	// For wait frame.
	struct os_precise_sleeper sleeper = {0};
	os_precise_sleeper_init(&sleeper);

#ifdef XRT_OS_ANDROID
	// ADPF hint session on THIS render thread (#663). This is the single thread that
	// does predict → wait → transfer → render → weave → present per frame, so it is
	// the correct DVFS target: reporting its actual work duration each frame keeps
	// the big cores unparked under a steady touch-free workload (the ~13 ms "wait"
	// stall). NULL-safe if ADPF is unavailable (device API < 33), and gated behind
	// debug.xrt.DXR_ANDROID_ADPF (default on) so it's revertible like #646's pacing.
	struct android_perf_hint_session *perf_hint = NULL;
	if (debug_get_bool_option_android_adpf()) {
		// Initial target = 60 Hz; refined per-frame from predicted_display_period_ns.
		perf_hint = android_perf_hint_session_create((int32_t)gettid(), 16666666);
	}
#endif

	// Protect the thread state and the sessions state.
	os_thread_helper_lock(&msc->oth);

	while (os_thread_helper_is_running_locked(&msc->oth)) {

		// Updates msc->sessions.active depending on active client sessions.
		update_session_state_locked(msc);

		if (msc->sessions.state == MULTI_SYSTEM_STATE_STOPPED) {
			// Sleep and wait to be signaled.
			os_thread_helper_wait_locked(&msc->oth);

			// Loop back to running and session check.
			continue;
		}

		// Unlock the thread after the checks has been done.
		os_thread_helper_unlock(&msc->oth);

		int64_t frame_id = -1;
		int64_t wake_up_time_ns = 0;
		int64_t predicted_gpu_time_ns = 0;
		int64_t predicted_display_time_ns = 0;
		int64_t predicted_display_period_ns = 0;

		// Get the information for the next frame.
		xrt_comp_predict_frame(            //
		    xc,                            //
		    &frame_id,                     //
		    &wake_up_time_ns,              //
		    &predicted_gpu_time_ns,        //
		    &predicted_display_time_ns,    //
		    &predicted_display_period_ns); //

#ifdef XRT_OS_ANDROID
		// Phase lock to the panel (DXR_ANDROID_OOP_PHASE_LOCK): the wake and
		// the display time move together onto the vsync grid.
		android_oop_phase_lock(os_monotonic_get_ns(), &wake_up_time_ns, &predicted_display_time_ns);
#endif

		// Do this as soon as we have the new display time.
		broadcast_timings_to_clients(msc, predicted_display_time_ns);

		// Now we can wait.
		wait_frame(&sleeper, xc, frame_id, wake_up_time_ns);

		int64_t now_ns = os_monotonic_get_ns();
		int64_t diff_ns = predicted_display_time_ns - now_ns;

#ifdef XRT_OS_ANDROID
		// ADPF: the real per-frame work starts now (after the pacer wait). Track the
		// scheduler's target to the predicted display period so the hint stays valid
		// across refresh-rate changes.
		int64_t adpf_work_start_ns = now_ns;
		android_perf_hint_session_update_target(perf_hint, predicted_display_period_ns);
#endif

		// Now we know the diff, broadcast to pacers.
		broadcast_timings_to_pacers(msc, predicted_display_time_ns, predicted_display_period_ns, diff_ns);

		xrt_comp_begin_frame(xc, frame_id);

		// #1005: render_lock covers this whole frame (transfer, commit, render,
		// DP, present) so no client can be unlisted/destroyed and no session
		// render torn down while the frame uses it. list_and_timing_lock is
		// only held for the short bookkeeping sections below, so client
		// create/destroy, pacing calls and the wait threads no longer wait for
		// GPU work or present. Order: render_lock -> list_and_timing_lock.
		os_mutex_lock(&msc->render_lock);

#if defined(COMP_MULTI_SHARED_SURFACE) && defined(COMP_MULTI_PER_SESSION_TARGET)
		// #1006: the overlay mode flips here, before the transfer decides
		// whether any client gets a per-session target this frame.
		android_overlay_transition(msc);
#endif

		// Make sure that the clients doesn't go away while we transfer layers.
		os_mutex_lock(&msc->list_and_timing_lock);
#ifdef XRT_OS_ANDROID
		android_window_transition_locked(msc);
#endif
		transfer_layers_locked(msc, predicted_display_time_ns, frame_id);
		// Snapshot the render set (#1005). Entries stay valid until we drop
		// render_lock: destroy unlists only under render_lock.
		for (size_t k = 0; k < ARRAY_SIZE(msc->clients); k++) {
			msc->render_set[k] = msc->clients[k];
			msc->render_retire[k] = false;
		}
		os_mutex_unlock(&msc->list_and_timing_lock);

		xrt_comp_layer_commit(xc, XRT_GRAPHICS_SYNC_HANDLE_INVALID);

		// Render per-session clients to their own targets (Phase 4)
		// These sessions were skipped in transfer_layers_locked and render
		// separately. render_lock only — list_and_timing_lock is NOT held (#1005).
#ifdef COMP_MULTI_SHARED_SURFACE
		// Shared spatial surface (#59): composite every client into ONE
		// full-screen window + combined atlas → one weave → one present. The
		// only path on macOS / desktop Linux; Android's workspace overlay mode
		// (#1006) while a verified controller has it active.
		if (multi_shared_surface_active(msc)) {
			render_shared_surface_locked(msc, predicted_display_time_ns);
		} else
#endif
		{
#ifdef COMP_MULTI_PER_SESSION_TARGET
			render_per_session_clients_locked(msc, predicted_display_time_ns);
#endif
		}

		// Apply the retires the render recorded: they touch each client's
		// pacer, which list_and_timing_lock guards (#1005).
		os_mutex_lock(&msc->list_and_timing_lock);
		for (size_t k = 0; k < ARRAY_SIZE(msc->render_set); k++) {
			if (msc->render_retire[k] && msc->render_set[k] != NULL) {
				multi_compositor_retire_delivered_locked(msc->render_set[k], os_monotonic_get_ns());
			}
			msc->render_set[k] = NULL;
			msc->render_retire[k] = false;
		}
		os_mutex_unlock(&msc->list_and_timing_lock);

		os_mutex_unlock(&msc->render_lock);

#ifdef XRT_OS_ANDROID
		// ADPF: close the loop — report how long this frame's work actually took
		// (wait-return → present complete) so the scheduler can size the clocks.
		android_perf_hint_session_report_actual(perf_hint, os_monotonic_get_ns() - adpf_work_start_ns);
#endif

		// Re-lock the thread for check in while statement.
		os_thread_helper_lock(&msc->oth);
	}

	// Clean up the sessions state.
	switch (msc->sessions.state) {
	case MULTI_SYSTEM_STATE_RUNNING:
	case MULTI_SYSTEM_STATE_STOPPING:
		U_LOG_I("Stopped native session, shutting down.");
		xrt_comp_end_session(xc);
		break;
	case MULTI_SYSTEM_STATE_STOPPED: break;
	default: assert(false);
	}

	os_thread_helper_unlock(&msc->oth);

	os_precise_sleeper_deinit(&sleeper);

#ifdef XRT_OS_ANDROID
	android_perf_hint_session_destroy(perf_hint);
#endif

	return 0;
}

static void *
thread_func(void *ptr)
{
	struct multi_system_compositor *msc = (struct multi_system_compositor *)ptr;
	int ret = multi_main_loop(msc);
	msc->render_thread_done = true; // #1815
	return (void *)(intptr_t)ret;
}


/*
 *
 * System multi compositor functions.
 *
 */

static xrt_result_t
system_compositor_set_state(struct xrt_system_compositor *xsc, struct xrt_compositor *xc, bool visible, bool focused)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	struct multi_compositor *mc = multi_compositor(xc);
	(void)msc;

	//! @todo Locking?
	if (mc->state.visible != visible || mc->state.focused != focused) {
		mc->state.visible = visible;
		mc->state.focused = focused;

		union xrt_session_event xse = XRT_STRUCT_INIT;
		xse.type = XRT_SESSION_EVENT_STATE_CHANGE;
		xse.state.visible = visible;
		xse.state.focused = focused;

		return multi_compositor_push_event(mc, &xse);
	}

	return XRT_SUCCESS;
}

static xrt_result_t
system_compositor_set_z_order(struct xrt_system_compositor *xsc, struct xrt_compositor *xc, int64_t z_order)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	struct multi_compositor *mc = multi_compositor(xc);
	(void)msc;

	//! @todo Locking?
	mc->state.z_order = z_order;

	return XRT_SUCCESS;
}

static xrt_result_t
system_compositor_set_main_app_visibility(struct xrt_system_compositor *xsc, struct xrt_compositor *xc, bool visible)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	struct multi_compositor *mc = multi_compositor(xc);
	(void)msc;

	union xrt_session_event xse = XRT_STRUCT_INIT;
	xse.type = XRT_SESSION_EVENT_OVERLAY_CHANGE;
	xse.overlay.visible = visible;

	return multi_compositor_push_event(mc, &xse);
}

static xrt_result_t
system_compositor_notify_loss_pending(struct xrt_system_compositor *xsc,
                                      struct xrt_compositor *xc,
                                      int64_t loss_time_ns)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	struct multi_compositor *mc = multi_compositor(xc);
	(void)msc;

	union xrt_session_event xse = XRT_STRUCT_INIT;
	xse.type = XRT_SESSION_EVENT_LOSS_PENDING;
	xse.loss_pending.loss_time_ns = loss_time_ns;

	return multi_compositor_push_event(mc, &xse);
}

static xrt_result_t
system_compositor_notify_lost(struct xrt_system_compositor *xsc, struct xrt_compositor *xc)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	struct multi_compositor *mc = multi_compositor(xc);
	(void)msc;

	union xrt_session_event xse = XRT_STRUCT_INIT;
	xse.type = XRT_SESSION_EVENT_LOST;

	return multi_compositor_push_event(mc, &xse);
}

static xrt_result_t
system_compositor_notify_display_refresh_changed(struct xrt_system_compositor *xsc,
                                                 struct xrt_compositor *xc,
                                                 float from_display_refresh_rate_hz,
                                                 float to_display_refresh_rate_hz)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	struct multi_compositor *mc = multi_compositor(xc);
	(void)msc;

	union xrt_session_event xse = XRT_STRUCT_INIT;
	xse.type = XRT_SESSION_EVENT_DISPLAY_REFRESH_RATE_CHANGE;
	xse.display.from_display_refresh_rate_hz = from_display_refresh_rate_hz;
	xse.display.to_display_refresh_rate_hz = to_display_refresh_rate_hz;

	return multi_compositor_push_event(mc, &xse);
}


/*
 *
 * System compositor functions.
 *
 */

static xrt_result_t
system_compositor_create_native_compositor(struct xrt_system_compositor *xsc,
                                           const struct xrt_session_info *xsi,
                                           struct xrt_session_event_sink *xses,
                                           struct xrt_compositor_native **out_xcn)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);

	return multi_compositor_create(msc, xsi, xses, out_xcn);
}

static void
system_compositor_destroy(struct xrt_system_compositor *xsc)
{
	struct multi_system_compositor *msc = multi_system_compositor(xsc);

#ifdef XRT_OS_MACOS
	/*
	 * #1815: the render thread dispatch_sync()s window work onto the main
	 * queue (comp_window_macos), so a main-thread join (os_thread_helper_destroy
	 * below) deadlocks whenever a frame is in flight: the service hung on
	 * SIGTERM in teardown_all. Stop it here and keep the main run loop turning
	 * until it has exited, then join. Bounded, so a wedged frame cannot hang
	 * the exit forever.
	 */
	if (pthread_main_np() != 0) {
		os_thread_helper_lock(&msc->oth);
		bool was_running = msc->oth.running;
		msc->oth.running = false;
		os_thread_helper_signal_locked(&msc->oth);
		os_thread_helper_unlock(&msc->oth);
		if (was_running) {
			const int64_t deadline = os_monotonic_get_ns() + (int64_t)5 * U_TIME_1S_IN_NS;
			while (!msc->render_thread_done && os_monotonic_get_ns() < deadline) {
				CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
			}
			if (msc->render_thread_done) {
				pthread_join(msc->oth.thread, NULL);
			} else {
				U_LOG_W("#1815: render thread still busy at destroy; not joined");
			}
		}
	}
#endif

	// Destroy the render thread first, destroy also stops the thread.
	os_thread_helper_destroy(&msc->oth);

#ifdef COMP_MULTI_SHARED_SURFACE
	// Free the shared spatial surface resources (#59) now that the render thread
	// is stopped but BEFORE the native compositor (which owns the Vulkan device)
	// and the target service go away.
	shared_surface_fini(msc);
#endif

	u_paf_destroy(&msc->upaf);

	xrt_comp_native_destroy(&msc->xcn);

	os_mutex_destroy(&msc->list_and_timing_lock);
	os_mutex_destroy(&msc->render_lock);

#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)
	// #2218 item 6: every client (and so every weave engine) is gone.
	if (msc->weave_screens.mutex_initialized) {
		os_mutex_destroy(&msc->weave_screens.mutex);
		msc->weave_screens.mutex_initialized = false;
	}
	free(msc->weave_screens.list);
	free(msc->weave_screens.info);
#endif

	free(msc);
}


/*
 *
 * 'Exported' functions.
 *
 */

void
multi_system_compositor_update_session_status(struct multi_system_compositor *msc, bool active)
{
	os_thread_helper_lock(&msc->oth);

	if (active) {
		assert(msc->sessions.active_count < UINT32_MAX);
		msc->sessions.active_count++;

		// If the thread is sleeping wake it up.
		os_thread_helper_signal_locked(&msc->oth);
	} else {
		assert(msc->sessions.active_count > 0);
		msc->sessions.active_count--;
	}

	os_thread_helper_unlock(&msc->oth);
}

#ifdef COMP_MULTI_SHARED_SURFACE
void
comp_multi_system_set_workspace_active(struct xrt_system_compositor *xsc, bool active)
{
	if (xsc == NULL) {
		return;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	os_thread_helper_lock(&msc->oth);
	msc->workspace_active = active;
	if (!active) {
		msc->shared_hw_3d_controller_wish = -1; // #967 D-5: authority returns to the clients
	}
	// Wake the render thread so it (re)starts the shared-surface session even with
	// no active content app (#61: empty spatial desktop + DXR splash + launcher).
	os_thread_helper_signal_locked(&msc->oth);
	os_thread_helper_unlock(&msc->oth);
}

bool
comp_multi_system_request_workspace_display_mode(struct xrt_system_compositor *xsc, bool hardware_3d)
{
	if (xsc == NULL) {
		return false;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsc);
	msc->shared_hw_3d_controller_wish = hardware_3d ? 1 : 0;
	U_LOG_W("[#967 D-5] workspace controller requests hardware %s for the shared display processor",
	        hardware_3d ? "3D" : "2D");
	return true;
}
#endif

xrt_result_t
comp_multi_create_system_compositor(struct xrt_compositor_native *xcn,
                                    struct u_pacing_app_factory *upaf,
                                    const struct xrt_system_compositor_info *xsci,
                                    bool do_warm_start,
                                    struct comp_target_service *target_service,
                                    struct xrt_system_compositor **out_xsysc)
{
	struct multi_system_compositor *msc = U_TYPED_CALLOC(struct multi_system_compositor);
#ifdef XRT_OS_ANDROID
	msc->android_window_valid_state = -1; /* #563: unknown until first loop tick */
#endif
	msc->base.create_native_compositor = system_compositor_create_native_compositor;
	msc->base.destroy = system_compositor_destroy;
	msc->xmcc.set_state = system_compositor_set_state;
	msc->xmcc.set_z_order = system_compositor_set_z_order;
	msc->xmcc.set_main_app_visibility = system_compositor_set_main_app_visibility;
	msc->xmcc.notify_loss_pending = system_compositor_notify_loss_pending;
	msc->xmcc.notify_lost = system_compositor_notify_lost;
	msc->xmcc.notify_display_refresh_changed = system_compositor_notify_display_refresh_changed;
	msc->base.xmcc = &msc->xmcc;
	msc->base.info = *xsci;
	msc->upaf = upaf;
	msc->xcn = xcn;

	// Store the target service for per-session rendering (Phase 3)
	msc->target_service = target_service;

#ifdef COMP_MULTI_SHARED_SURFACE
	// Shared spatial surface (#59) is the only macOS service render path: every
	// client app composites into ONE full-screen window as a 3D spatial window
	// (the macOS analogue of the Windows D3D11 monolith), instead of one NSWindow
	// per app. The legacy per-NSWindow path has been removed.
	msc->shared_fenced_buffer = -1;
	msc->shared_hw_3d_applied = -1;
	msc->shared_hw_3d_controller_wish = -1;
	U_LOG_W("[#59] shared spatial surface (single full-screen window)");
#endif

	msc->sessions.active_count = 0;
	msc->sessions.state = do_warm_start ? MULTI_SYSTEM_STATE_INIT_WARM_START : MULTI_SYSTEM_STATE_STOPPED;

	os_mutex_init(&msc->list_and_timing_lock);
	os_mutex_init(&msc->render_lock);
#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)
	msc->weave_screens.mutex_initialized = os_mutex_init(&msc->weave_screens.mutex) == 0;
#endif

	//! @todo Make the clients not go from IDLE to READY before we have completed a first frame.
	// Make sure there is at least some sort of valid frame data here.
	msc->last_timings.predicted_display_time_ns = os_monotonic_get_ns();   // As good as any time.
	msc->last_timings.predicted_display_period_ns = U_TIME_1MS_IN_NS * 16; // Just a wild guess.
	msc->last_timings.diff_ns = U_TIME_1MS_IN_NS * 5;                      // Make sure it's not zero at least.

	int ret = os_thread_helper_init(&msc->oth);
	if (ret < 0) {
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}

	os_thread_helper_start(&msc->oth, thread_func, msc);

	*out_xsysc = &msc->base;

	return XRT_SUCCESS;
}

struct vk_bundle *
comp_multi_system_get_vk(struct xrt_system_compositor *xsysc)
{
	// Only a multi system compositor is a multi_system_compositor. Identified
	// by create_native_compositor, NOT destroy: target_instance hooks destroy
	// (display hotplug, t_syscomp_destroy_hook) on the service's instance.
	if (xsysc == NULL || xsysc->create_native_compositor != system_compositor_create_native_compositor) {
		return NULL;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);
	return comp_target_service_get_vk(msc->target_service);
}

#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)
void
comp_multi_system_set_screens(struct xrt_system_compositor *xsysc, const struct xrt_screen_list *list)
{
	if (xsysc == NULL || list == NULL ||
	    xsysc->create_native_compositor != system_compositor_create_native_compositor) {
		return;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);
	if (!msc->weave_screens.mutex_initialized) {
		return;
	}
	os_mutex_lock(&msc->weave_screens.mutex);
	if (msc->weave_screens.list == NULL) {
		msc->weave_screens.list = U_TYPED_CALLOC(struct xrt_screen_list);
		msc->weave_screens.info = U_TYPED_CALLOC(struct xrt_system_compositor_info);
	}
	if (msc->weave_screens.list == NULL || msc->weave_screens.info == NULL) {
		free(msc->weave_screens.list);
		free(msc->weave_screens.info);
		msc->weave_screens.list = NULL;
		msc->weave_screens.info = NULL;
		os_mutex_unlock(&msc->weave_screens.mutex);
		return;
	}
	// Bump only on a real change: the fallback timer re-probes every 10 s
	// while the fallback plug-in is active, and a bump rebuilds every live
	// engine's segment DPs.
	// A refined EDID physical size alone (macOS, #2097) is kept but is not a
	// new table: no generation bump, so no engine rebuilds a vendor weaver.
	const bool first = msc->weave_screens.generation == 0;
	const enum comp_weave_screens_change diff = comp_weave_screens_compare(msc->weave_screens.list, list);
	const bool changed =
	    first || (diff != COMP_WEAVE_SCREENS_SAME && diff != COMP_WEAVE_SCREENS_PHYSICAL_SIZE) ||
	    comp_weave_screens_registry_changed(&msc->weave_screens.info->dp_registry, &xsysc->info.dp_registry);
	if (changed || diff == COMP_WEAVE_SCREENS_PHYSICAL_SIZE) {
		*msc->weave_screens.list = *list;
		*msc->weave_screens.info = xsysc->info;
	}
	if (changed) {
		msc->weave_screens.generation++;
	}
	const uint64_t gen = msc->weave_screens.generation;
	os_mutex_unlock(&msc->weave_screens.mutex);
	if (changed) {
		// Lifecycle (start-up, a hotplug, a re-claim) — never per frame.
		uint32_t with_vk = 0;
		for (uint32_t e = 0; e < xsysc->info.dp_registry.entry_count && e < XRT_DP_REGISTRY_MAX_ENTRIES; e++) {
			if (xsysc->info.dp_registry.entries[e].dp_factory_vk != NULL) {
				with_vk++;
			}
		}
		U_LOG_W(
		    "weave(#2218): screen table generation %llu — %u screen(s), %u with a Vulkan DP factory; "
		    "XR_DXR_weave present-owner windows are woven %s",
		    (unsigned long long)gen, list->count, with_vk,
		    list->count >= 2 ? "by the DP of each screen they cover"
		                     : "by the one DP (single screen: per-screen weaving off)");
	}
}

uint64_t
multi_system_weave_screens_snapshot(struct multi_system_compositor *msc,
                                    uint64_t have_generation,
                                    struct xrt_screen_list *out_list,
                                    struct xrt_system_compositor_info *out_info)
{
	if (msc == NULL || !msc->weave_screens.mutex_initialized) {
		return 0;
	}
	os_mutex_lock(&msc->weave_screens.mutex);
	const uint64_t gen = msc->weave_screens.generation;
	if (gen != 0 && gen != have_generation && msc->weave_screens.list != NULL && out_list != NULL &&
	    out_info != NULL) {
		*out_list = *msc->weave_screens.list;
		*out_info = *msc->weave_screens.info;
	}
	os_mutex_unlock(&msc->weave_screens.mutex);
	return gen;
}
#endif // XRT_OS_LINUX_DESKTOP || XRT_OS_MACOS

bool
multi_system_any_display_processor(struct xrt_system_compositor *xsysc)
{
	if (xsysc == NULL) {
		return false;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);
	bool any = false;
	os_mutex_lock(&msc->list_and_timing_lock);
	for (size_t k = 0; k < ARRAY_SIZE(msc->clients) && !any; k++) {
		struct multi_compositor *mc = msc->clients[k];
		any = mc != NULL && mc->session_render.initialized && mc->session_render.display_processor != NULL;
	}
	os_mutex_unlock(&msc->list_and_timing_lock);
	return any;
}

bool
multi_system_request_display_mode_any(struct xrt_system_compositor *xsysc, bool enable_3d)
{
	if (xsysc == NULL) {
		return false;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);
	bool any = false;
	// #1005: the DP calls below must not overlap a frame's process_atlas.
	os_mutex_lock(&msc->render_lock);
	os_mutex_lock(&msc->list_and_timing_lock);
	for (size_t k = 0; k < ARRAY_SIZE(msc->clients); k++) {
		struct multi_compositor *mc = msc->clients[k];
		if (mc == NULL) {
			continue;
		}
		struct xrt_display_processor *dp = mc->session_render.display_processor;
		U_LOG_W("HW3D_DBG multi_system client[%zu] session_render init=%d dp=%p", k,
		        (int)mc->session_render.initialized, (void *)dp);
		if (!mc->session_render.initialized || dp == NULL) {
			// Not initialised yet but WILL render (it has a window/surface):
			// record the wish; init_session_render applies it once the DP exists.
			if (multi_compositor_has_session_render(mc)) {
				mc->hardware_display_3d = enable_3d;
				any = true;
			}
			continue;
		}
		mc->hardware_display_3d = enable_3d;
		if (xrt_display_processor_request_display_mode(dp, enable_3d)) {
			any = true;
		}
	}
	os_mutex_unlock(&msc->list_and_timing_lock);
	os_mutex_unlock(&msc->render_lock);
	return any;
}


/*
 *
 * Display status reads (ADR-051 D3) — desktop-Linux service.
 *
 */

#if defined(COMP_MULTI_SHARED_SURFACE) && defined(XRT_OS_LINUX_DESKTOP)

//! @p xsysc is a comp_multi system compositor (not the D3D11 service, not a test double).
static bool
status_is_multi_system(const struct xrt_system_compositor *xsysc)
{
	// create_native_compositor, not destroy: target_instance may wrap destroy
	// (the display hotplug sweep's t_syscomp_destroy_hook).
	return xsysc != NULL && xsysc->create_native_compositor == system_compositor_create_native_compositor;
}

//! A desktop-absolute window rect into window metrics against @p info's panel.
static void
status_fill_window_metrics(const struct xrt_system_compositor_info *info,
                           int32_t win_x,
                           int32_t win_y,
                           uint32_t win_w,
                           uint32_t win_h,
                           struct xrt_window_metrics *out)
{
	U_ZERO(out);
	if (win_w == 0 || win_h == 0) {
		return;
	}
	out->window_pixel_width = win_w;
	out->window_pixel_height = win_h;
	out->window_screen_left = win_x;
	out->window_screen_top = win_y;
	out->window_orientation = (struct xrt_quat){0.0f, 0.0f, 0.0f, 1.0f};
	out->display_pixel_width = info->display_pixel_width;
	out->display_pixel_height = info->display_pixel_height;
	out->display_width_m = info->display_width_m;
	out->display_height_m = info->display_height_m;
	out->display_screen_left = info->display_screen_left;
	out->display_screen_top = info->display_screen_top;
	// Square-pixel pitch from the native dims; unknown size = pixels only (as
	// multi_compositor_get_window_metrics' weave branch reports it).
	if (info->display_pixel_width > 0 && info->display_width_m > 0.0f && info->display_pixel_height > 0) {
		const float pitch = info->display_width_m / (float)info->display_pixel_width;
		const float cx = (float)(win_x - info->display_screen_left) + (float)win_w * 0.5f;
		const float cy = (float)(win_y - info->display_screen_top) + (float)win_h * 0.5f;
		out->window_width_m = (float)win_w * pitch;
		out->window_height_m = (float)win_h * pitch;
		out->window_center_offset_x_m = (cx - (float)info->display_pixel_width * 0.5f) * pitch;
		out->window_center_offset_y_m = -((cy - (float)info->display_pixel_height * 0.5f) * pitch);
	}
	out->valid = true;
}

bool
multi_compositor_status_get_client(struct xrt_system_compositor *xsysc,
                                   const struct xrt_compositor *xc,
                                   struct multi_compositor_status_client *out)
{
	U_ZERO(out);
	if (!status_is_multi_system(xsysc) || xc == NULL) {
		return false;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);

	bool found = false;
	bool weave_geom = false;
	int32_t wx = 0, wy = 0;
	uint32_t ww = 0, wh = 0;
	bool shared_dp = false;
	bool shared_3d = false;

	// Plain fields only, under list_and_timing_lock (the lock the render
	// thread holds while it latches `delivered` and composites): the client
	// cannot leave clients[] while we look at it.
	os_mutex_lock(&msc->list_and_timing_lock);
	for (size_t k = 0; k < ARRAY_SIZE(msc->clients); k++) {
		struct multi_compositor *mc = msc->clients[k];
		if (mc == NULL || &mc->base.base != xc) {
			continue;
		}
		found = true;

		// Its delivered projection layer, the same pick render_shared_surface_locked makes.
		if (mc->delivered.active) {
			for (uint32_t i = 0; i < mc->delivered.layer_count; i++) {
				const enum xrt_layer_type t = mc->delivered.layers[i].data.type;
				if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH ||
				    t == XRT_LAYER_ZONE_3D) {
					out->view_count = mc->delivered.layers[i].data.view_count;
					break;
				}
			}
		}

		// XR_DXR_weave present-owner state: written under weave.mutex by the
		// client's submits; read here unlocked, the same torn-read trade
		// multi_compositor_get_window_metrics makes (a stale rect for one read).
		out->weave_owner =
		    MULTI_WEAVE(mc)->window_bound || MULTI_WEAVE(mc)->dp != NULL || MULTI_WEAVE(mc)->have_geometry;
		if (out->weave_owner) {
			out->has_dp = MULTI_WEAVE(mc)->dp != NULL;
			out->woven = out->has_dp && MULTI_WEAVE(mc)->woven_serial > 0 &&
			             !MULTI_WEAVE(mc)->hw_2d_confirmed && !MULTI_WEAVE(mc)->mono_active;
			if (MULTI_WEAVE(mc)->have_geometry && MULTI_WEAVE(mc)->win_w > 0 &&
			    MULTI_WEAVE(mc)->win_h > 0) {
				weave_geom = true;
				wx = MULTI_WEAVE(mc)->win_x;
				wy = MULTI_WEAVE(mc)->win_y;
				ww = MULTI_WEAVE(mc)->win_w;
				wh = MULTI_WEAVE(mc)->win_h;
			}
		}
		break;
	}
	shared_dp = msc->shared_dp != NULL;
	shared_3d = msc->shared_hw_3d_applied == 1;
	os_mutex_unlock(&msc->list_and_timing_lock);

	if (!found) {
		return false;
	}

	const struct xrt_system_compositor_info *info = &msc->base.info;
	if (out->weave_owner) {
		if (weave_geom) {
			status_fill_window_metrics(info, wx, wy, ww, wh, &out->window);
		}
		return true;
	}

	// A shared-surface client. Placement and minimized state come from the
	// workspace registry (pointer-keyed, its own leaf lock; read after the
	// list lock is released, never nested).
	struct xrt_compositor *key = (struct xrt_compositor *)xc;
	out->shared_surface = true;
	out->in_composite = out->view_count > 0 && !comp_multi_workspace_is_window_hidden(key);
	out->has_dp = out->in_composite && shared_dp;
	out->woven = out->has_dp && shared_3d;
	if (out->in_composite) {
		// The rect render_shared_surface_locked composites the client at:
		// its placed px rect on the panel, else the whole panel.
		int32_t px = 0, py = 0, pw = 0, ph = 0;
		if (!comp_multi_workspace_load_window_px_rect(key, &px, &py, &pw, &ph) || pw <= 0 || ph <= 0) {
			px = 0;
			py = 0;
			pw = (int32_t)info->display_pixel_width;
			ph = (int32_t)info->display_pixel_height;
		}
		if (pw > 0 && ph > 0) {
			status_fill_window_metrics(info, info->display_screen_left + px, info->display_screen_top + py,
			                           (uint32_t)pw, (uint32_t)ph, &out->window);
		}
	}
	return true;
}

bool
multi_compositor_status_get_shared_dp(struct xrt_system_compositor *xsysc,
                                      struct multi_compositor_status_shared_dp *out)
{
	U_ZERO(out);
	if (!status_is_multi_system(xsysc)) {
		return false;
	}
	struct multi_system_compositor *msc = multi_system_compositor(xsysc);

	os_mutex_lock(&msc->list_and_timing_lock);
	struct xrt_display_processor *dp = msc->shared_dp;
	out->hardware_3d = msc->shared_hw_3d_applied == 1;
	os_mutex_unlock(&msc->list_and_timing_lock);

	const struct xrt_system_compositor_info *info = &msc->base.info;
	out->panel_left = info->display_screen_left;
	out->panel_top = info->display_screen_top;
	out->panel_width = info->display_pixel_width;
	out->panel_height = info->display_pixel_height;

	if (dp == NULL) {
		return true;
	}
	out->present = true;

	// Passive vendor reads, outside every compositor lock. shared_dp lives
	// until the system compositor is destroyed.
	struct xrt_eye_positions eyes = {0};
	out->eyes_answered = xrt_display_processor_get_predicted_eye_positions(dp, &eyes);
	out->is_tracking = out->eyes_answered && eyes.valid && eyes.is_tracking;
	// shared_dp comes from the Vulkan DP factory (dp_factory_vk): its vtable
	// is the VK variant, whose struct_size gates the appended slot.
	uint32_t state = 0;
	if (xrt_display_processor_vk_get_backend_state((struct xrt_display_processor_vk *)dp, &state)) {
		out->backend_known = true;
		out->backend_state = state;
	}
	return true;
}

#endif // COMP_MULTI_SHARED_SURFACE && XRT_OS_LINUX_DESKTOP
