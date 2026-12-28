// Copyright 2024-2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  D3D11 DXGI swapchain target for display output.
 * @author David Fattal
 * @ingroup comp_d3d11
 */

#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_results.h"

#include <stdint.h>
#include <stdbool.h>

// Forward declarations (C++ structs)
struct comp_d3d11_target;
struct comp_d3d11_compositor;
struct comp_wake_pace_weave;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Create a D3D11 output target (DXGI swapchain).
 *
 * The device/context/factory the target presents on are passed explicitly — the
 * target does NOT own them (no AddRef/Release), it only borrows them for the
 * lifetime of the caller-owned swapchain.
 *
 * @param c The D3D11 compositor.
 * @param hwnd The window handle to present to.
 * @param device The ID3D11Device* the swapchain and its RTV are created on.
 * @param context The ID3D11DeviceContext* used to bind/clear the back buffer.
 * @param dxgi_factory The IDXGIFactory4* the swapchain is created from.
 * @param width Preferred width.
 * @param height Preferred height.
 * @param transparent When true (and hwnd != NULL), use BitBlt swap effect so DWM
 *                    consults WS_EX_LAYERED + LWA_COLORKEY on the bound HWND.
 *                    Otherwise use flip-model + ALPHA_MODE_IGNORE (#163 default).
 * @param out_target Pointer to receive the created target.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_target_create(struct comp_d3d11_compositor *c,
                         void *hwnd,
                         void *device,
                         void *context,
                         void *dxgi_factory,
                         uint32_t width,
                         uint32_t height,
                         bool transparent,
                         struct comp_d3d11_target **out_target);

/*!
 * Destroy a D3D11 output target.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_target_destroy(struct comp_d3d11_target **target_ptr);

/*!
 * Acquire the next image for rendering.
 *
 * @param target The target.
 * @param out_index Index of the acquired image.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_target_acquire(struct comp_d3d11_target *target, uint32_t *out_index);

/*!
 * Present the rendered image.
 *
 * @param target The target.
 * @param sync_interval VSync interval (1 for VSync, 0 for immediate).
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_target_present(struct comp_d3d11_target *target, uint32_t sync_interval);

/*!
 * Late-weave pacing + weave-latency harness mark. Call immediately before the
 * DP weave on the window path: paces on the previous present's actual scanout
 * when DXR_LATE_WEAVE=1, and timestamps T_weave when DXR_WEAVE_LATENCY_CSV is
 * set. No-op otherwise. @p mode_3d feeds the DXR_FRAME_WITNESS counters (was
 * this a 3D weave or a 2D blit).
 */
void
comp_d3d11_target_weave_mark(struct comp_d3d11_target *target, uint64_t predicted_display_time_ns, bool mode_3d);

/*!
 * #2337: the two halves of @ref comp_d3d11_target_weave_mark, for a caller that
 * settles WHICH frame it weaves (and so the predicted display time) only after
 * the wait. Always call both, in this order, with no early-out in between.
 *
 * @return false when the frame-latency wait timed out; hand it to the stamp.
 */
bool
comp_d3d11_target_weave_wait(struct comp_d3d11_target *target, bool mode_3d);

void
comp_d3d11_target_weave_stamp(struct comp_d3d11_target *target, uint64_t predicted_display_time_ns, bool wait_ok);

/*!
 * #868: pace a repaint to the panel. Runs WITHOUT the compositor lock, and never
 * waits on the frame-latency waitable (a semaphore — see the implementation).
 */
void
comp_d3d11_target_repaint_pace(struct comp_d3d11_target *target);

/*!
 * #2342 P2c: @ref comp_d3d11_target_repaint_pace for a caller that cannot keep
 * the TARGET alive across the unlocked wait (the D3D11 hub: a mid-session retire
 * destroys its target under the compositor lock while the repaint thread paces
 * without it). Call @ref comp_d3d11_target_repaint_pace_hold UNDER the
 * compositor lock — it AddRefs the swapchain the pacer reads and returns it
 * (NULL = nothing to pace on) — then @ref comp_d3d11_target_repaint_pace_held
 * WITHOUT the lock, which paces exactly as comp_d3d11_target_repaint_pace and
 * releases the hold. The rest of the pacer's state is file-scope (one target
 * per process on this path), so it outlives the target.
 */
void *
comp_d3d11_target_repaint_pace_hold(struct comp_d3d11_target *target);

void
comp_d3d11_target_repaint_pace_held(void *hold);

/*!
 * #1339: may a repaint present NOW without deepening the present queue?
 *
 * Takes one frame-latency token non-blockingly (timeout 0). A repaint is a
 * fill for a vblank the app missed; one that queues BEHIND a pending present
 * is not a fill, it is latency — and on an arm where the join cannot see the
 * pipeline (#1435 refused) that latency is invisible to the eye predictor.
 * Measured on the reference box (fill arm, forced repaints): the flip queue
 * ran 4-5 deep and every weave landed 3 periods after the horizon it was
 * handed, at max frame latency 1 — the cap only binds presenters that wait
 * on it, and repaints never did. Returns false = skip this tick (the token
 * stays with the app). A token taken here is kept until the repaint presents
 * (settled in @ref comp_d3d11_target_present on the repaint thread), and a
 * repaint that bails after admission, or whose present is dropped, keeps it
 * for the next tick — or, if the loop disarms for good, abandons it: the app
 * reclaims it at its next wait (one 100 ms timeout, then the chain re-syncs). Applies to DXR_WEAVE_REPAINT_FORCE=1 too: the probe now
 * fills every FREE slot rather than every refresh (DXR_WEAVE_REPAINT_QUEUE_CAP=0
 * restores the old fill-the-queue behaviour). Call it UNDER the compositor
 * lock: the app frame path waits on the same waitable while holding that lock,
 * and a token taken outside it can be the one the app is about to block on.
 * Runs on the repaint thread only.
 */
bool
comp_d3d11_target_repaint_admit(struct comp_d3d11_target *target);

/*!
 * #1339 instrumentation: the longest the APP has blocked on the frame-latency
 * waitable inside @ref comp_d3d11_target_weave_mark since the last reset.
 *
 * That wait happens on the app thread WITH the compositor lock held, so it is
 * one of the two candidate reasons an app commit can overrun a whole
 * partition stride and forfeit a grid slot. Read by the repaint loop for the
 * DXR_WEAVE_REPAINT_TRACE row; diagnostics only, never a control input.
 */
uint64_t
comp_d3d11_target_app_wait_take_max_ns(void);

/*!
 * #1339: clear the peak above (and its last-sample companion) so the trace
 * row reports a PER-WINDOW maximum. Called once per trace window.
 */
void
comp_d3d11_target_app_wait_reset(void);

/*!
 * #1482 instrumentation: the longest STAGE 2 of @ref comp_d3d11_target_weave_mark
 * since the last read — the composed chain's compositor-clock align or the
 * opaque chain's scanout wait, whichever ran.
 *
 * Stage 1 (the frame-latency wait) is the peak above; this is the other half of
 * the same span under the compositor lock, and the scanout wait is bounded at
 * three panel periods — a whole partition stride at D=3 — so it can forfeit a
 * slot on its own. Same destructive read; diagnostics only.
 */
uint64_t
comp_d3d11_target_app_stage2_take_max_ns(void);

/*!
 * @name #1482 stage-1 tallies for the trace row's `drain=` / `to=` / `inst=`.
 *
 * Destructive reads, like the peaks above: each returns the count since the
 * last call and zeroes it.
 *
 *  - drained: frame-latency tokens the #868 surplus drain removed. Always 0
 *    while @ref comp_d3d11_target_set_app_paced is true, because the drain does
 *    not run there.
 *  - wait_timeouts: stage-1 waits that ran to the full 100 ms bound — the #1482
 *    signature, where the drain deleted the very token the app then waited for.
 *  - wait_instant: stage-1 waits that returned inside 2 ms on an already-banked
 *    token — the #868 signature the drain exists to suppress.
 * @{
 */
uint32_t
comp_d3d11_target_app_take_drained(void);

uint32_t
comp_d3d11_target_app_take_wait_timeouts(void);

uint32_t
comp_d3d11_target_app_take_wait_instant(void);
/*! @} */

/*!
 * #868: repaint counterpart of @ref comp_d3d11_target_weave_mark — stamps
 * T_weave only, staying out of the saturation governor and the #867 ledger.
 */
void
comp_d3d11_target_weave_mark_repaint(struct comp_d3d11_target *target, bool mode_3d);

/*!
 * Note that xrWaitFrame just returned, so the span to this frame's weave can
 * be measured (#867).
 */
void
comp_d3d11_target_mark_wait_frame(struct comp_d3d11_target *target);

/*!
 * App-visible wait_frame->scanout lookahead in ns from measured frame cost +
 * measured weave->scanout residual (#867). 0 when unmeasured, in which case
 * the caller keeps its own estimate.
 */
uint64_t
comp_d3d11_target_get_predicted_lookahead_ns(struct comp_d3d11_target *target);

/*!
 * Seed the late-weave governor's panel period from the compositor's queried
 * refresh rate, so saturation is judged correctly before DXGI frame
 * statistics have produced their first period sample. No-op once measured.
 */
void
comp_d3d11_target_set_display_period(struct comp_d3d11_target *target, uint64_t period_ns);

/*!
 * #3118: the chain now presents on a screen at another rate. Unlike
 * @ref comp_d3d11_target_set_display_period (a seed, taken only while nothing
 * is known), this replaces the period at once; the frame statistics keep
 * refining it from there. 0 is ignored.
 */
void
comp_d3d11_target_reseed_display_period(struct comp_d3d11_target *target, uint64_t period_ns);

/*!
 * #1482: tell the target whether a #1257 partition grid is pacing the app's
 * frame releases. Pushed by the compositor at its `u_app_partition_throttle`
 * call and keyed on that compositor's OWN grid (`next_release_ns != 0`), which
 * is how every other partition decision on this path is keyed.
 *
 * While true, @ref comp_d3d11_target_weave_mark skips the #868 surplus-token
 * drain: the grid is the pacer, so an instant stage-1 return is exactly what
 * the app's slot wants — and the drain, which cannot tell the app's own credit
 * from a repaint's surplus, would otherwise delete the token the app is about
 * to block on while it holds the compositor lock.
 */
void
comp_d3d11_target_set_app_paced(struct comp_d3d11_target *target, bool paced);

/*!
 * The display refresh period this target is pacing against, or 0 if it has not
 * been established yet (the DP contract's "unknown").
 */
uint64_t
comp_d3d11_target_get_display_period_ns(struct comp_d3d11_target *target);

/*!
 * Measured weave→scanout residual of the last completed frame in ns (0 =
 * unknown), from DXGI frame statistics. Feeds the DP's set_frame_timing
 * control loop.
 */
uint64_t
comp_d3d11_target_get_measured_weave_ns(struct comp_d3d11_target *target);

/*!
 * #2337: how much later than now an app weave could start and still make the
 * vblank it can make now, in ns; -1 = no trusted vblank grid. Read right after
 * @ref comp_d3d11_target_weave_wait. The weave's GPU time is not in it.
 */
int64_t
comp_d3d11_target_get_weave_slack_ns(struct comp_d3d11_target *target);

/*!
 * #2337: at the end of an app frame's weave wait, note the vblank its weave is
 * on course for. The present statistics check it a few frames later.
 */
void
comp_d3d11_target_arm_vblank_check(struct comp_d3d11_target *target);

//! #2337: the frame just armed waited for its copy after that.
void
comp_d3d11_target_tag_copy_wait(struct comp_d3d11_target *target);

//! #2337: app frames whose flip was checked, by whether they waited for their copy.
struct comp_d3d11_target_vblank_checks
{
	uint32_t waited, waited_late, other, other_late;
};

//! #2337: the checks since the last call.
void
comp_d3d11_target_take_vblank_checks(struct comp_d3d11_target *target, struct comp_d3d11_target_vblank_checks *out);

/*!
 * #2564 / #2337: true while the target was resized less than half a second ago,
 * when neither the frame cadence nor a late copy says anything about load.
 */
bool
comp_d3d11_target_in_resize_hold(struct comp_d3d11_target *target);

/*!
 * The app frame that just ended, for its session's wake delay
 * (util/comp_wake_pace.h). Once per app frame, compositor lock held. The ready
 * time is the arrival at the weave wait; a caller that has a fence for the
 * frame's pixels replaces it.
 */
void
comp_d3d11_target_take_wake_weave(struct comp_d3d11_target *target, struct comp_wake_pace_weave *out);

/*!
 * #206: FORWARD-computed weave→scanout for a weave recorded now, from the
 * vsync-locked vblank grid (0 = no trusted grid — DP falls back to the
 * retrospective heuristic). Feeds the DP's set_predicted_scanout slot.
 */
uint64_t
comp_d3d11_target_predict_weave_to_scanout_ns(struct comp_d3d11_target *target);

/*!
 * Get target dimensions.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_target_get_dimensions(struct comp_d3d11_target *target,
                                 uint32_t *out_width,
                                 uint32_t *out_height);

/*!
 * Re-bind the target's render target view and viewport (without clearing).
 *
 * Call this after operations that change the bound RTV (e.g. renderer draw)
 * and before the display processor writes to the target.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_target_bind(struct comp_d3d11_target *target);

/*!
 * Get the back buffer texture (ID3D11Texture2D*) for direct pixel copy.
 *
 * @ingroup comp_d3d11
 */
void *
comp_d3d11_target_get_back_buffer(struct comp_d3d11_target *target);

/*!
 * Get the back buffer's render target view (ID3D11RenderTargetView*) — the
 * view @ref comp_d3d11_target_bind binds. Multi-screen M6: the segment path
 * clears it and re-binds it between segment DPs.
 *
 * @ingroup comp_d3d11
 */
void *
comp_d3d11_target_get_rtv(struct comp_d3d11_target *target);

/*!
 * Resize the target swapchain.
 *
 * @param target The target.
 * @param width New width.
 * @param height New height.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_d3d11
 */
xrt_result_t
comp_d3d11_target_resize(struct comp_d3d11_target *target,
                         uint32_t width,
                         uint32_t height);

/*!
 * Has the device this target presents on been removed or reset?
 *
 * Latched (never clears) the first time Present or ResizeBuffers fails with
 * DXGI_ERROR_DEVICE_REMOVED / DEVICE_RESET / DEVICE_HUNG, or with any error
 * while ID3D11Device::GetDeviceRemovedReason reports a removal. The latch is
 * logged once with the removal reason. From then on the target makes no
 * further calls into the dead device: acquire, present and resize fail fast,
 * and acquire paces the app thread to about one display period so a frame
 * loop over a dead chain cannot spin. Recovery means a new session — this
 * target is never recreated in place.
 *
 * NULL-safe (returns false).
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_target_is_device_lost(struct comp_d3d11_target *target);

/*!
 * #2603: make this target's Present on a dedicated worker thread, with the
 * caller waiting for it at most @p default_ms (0 = no worker). A set
 * `DXR_PRESENT_WEDGE_MS` overrides the default either way (0 = off, N = on
 * with N ms). Healthy, the caller blocks exactly as long as the
 * Present takes, as before. A Present that does not return within the bound
 * latches the target LOST (see @ref comp_d3d11_target_is_device_lost) and
 * WEDGED (@ref comp_d3d11_target_is_present_wedged), and the caller returns.
 *
 * For a chain whose Present can block forever inside the driver after a GPU
 * reset (the hub's scanout chain on a two-GPU box). Call once, after create,
 * before the first present. NULL-safe.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_target_set_present_bound(struct comp_d3d11_target *target, uint32_t default_ms);

/*!
 * #2603: a Present on this target never returned (see
 * @ref comp_d3d11_target_set_present_bound). The device and context it
 * presented on are still in use by the abandoned worker: the owner must not
 * call into them again, including at teardown — leak them instead.
 * Implies @ref comp_d3d11_target_is_device_lost. NULL-safe (returns false).
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_target_is_present_wedged(struct comp_d3d11_target *target);

/*!
 * #2635: must no repaint present on this target, for the rest of the session?
 *
 * Latched when an app-thread present finds the app calling us from inside a
 * third-party Present hook that also intercepts this chain's Present (the
 * hook's module is both the owner of our Present entry and on the app's
 * stack). The hook holds its own lock across the app's Present, so a repaint
 * presented from another thread while the compositor lock is held deadlocks:
 * the app waits for the compositor lock, the repaint for the hook's. App
 * frames are unaffected. `DXR_REPAINT_UNDER_PRESENT_HOOK=1` overrides (A/B).
 * @ref comp_d3d11_target_repaint_admit already refuses on it; callers that
 * skip admission (an engaged #1257 partition) must test this themselves.
 * NULL-safe (returns false).
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_target_repaint_forbidden(struct comp_d3d11_target *target);

/*!
 * Lazy present chain: is the target presenting on the composed chain (DComp +
 * PREMULTIPLIED)? False for the opaque HWND flip chain. NULL-safe (false).
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_target_is_composed(struct comp_d3d11_target *target);

//! Outcome of @ref comp_d3d11_target_set_composed.
enum comp_d3d11_target_chain_result
{
	//! The target presents on the requested chain (also: it already did).
	COMP_D3D11_TARGET_CHAIN_SWITCHED = 0,
	//! A repaint is pacing on the current chain outside the lock, the chain
	//! the previous switch replaced is still on screen (it retires a few
	//! presents after that switch), or the opaque chain's child window is
	//! still being created; the current chain was not touched. Ask again on
	//! the next frame.
	COMP_D3D11_TARGET_CHAIN_BUSY,
	//! Not switched: the current chain was never released and is kept. A
	//! failed switch to the opaque chain is final for this target; a failed
	//! switch to the composed chain may be asked for again.
	COMP_D3D11_TARGET_CHAIN_FAILED,
};

/*!
 * Lazy present chain: move the target to the composed chain (@p composed) or
 * the opaque HWND flip chain, over the same HWND and device, keeping its size,
 * its #2603 present worker and its watchdog. Make before break: the new chain
 * is built while the old one stays on screen; the next presents go to the new
 * chain, and the old one is retired from inside a later
 * @ref comp_d3d11_target_present once the new chain's first frame is on
 * screen (one WARN: "old ... chain retired after N presents / X ms"), or at a
 * resize or destroy before that. From the switch on, everything keyed to a
 * chain belongs to the new one (back buffer, RTV, frame-latency waitable,
 * token ledger, weave-latency ring); the late-weave governor restarts at its
 * base depth. The old chain takes no further present, wait or statistics call.
 *
 * The opaque chain is bound to a disabled child window over the app window's
 * client area, created for it (on its own thread, so the first requests return
 * BUSY) and destroyed when it is retired. Bound to the app's window itself, its
 * last frame would stay there after its release and show through the composed
 * chain's transparent pixels until the window is gone (#3129). For the same
 * reason only a target created on the composed chain can switch.
 *
 * Same exclusion as @ref comp_d3d11_target_resize: the caller holds the
 * compositor lock every Present on this target runs under, before the
 * frame's acquire and weave mark (an app frame, or a repaint returning to the
 * composed chain: neither holds a frame-latency token there). Waits up to
 * 50 ms for a repaint pacing on the old chain outside that lock, else returns
 * BUSY.
 *
 * A failed build leaves the current chain as it was (it was never released).
 * Kept COMPOSED, it latches: no further switch is attempted (WARN once). Kept
 * OPAQUE, it does not latch, so the caller can retry the composed chain at a
 * low rate (INFO per failure; the caller warns). The caller logs a switch.
 *
 * @ingroup comp_d3d11
 */
enum comp_d3d11_target_chain_result
comp_d3d11_target_set_composed(struct comp_d3d11_target *target, bool composed);

/*!
 * #3118 (hub re-home): wait, up to @p max_wait_ms, for every repaint pacing
 * on a chain outside the compositor lock (comp_d3d11_target_repaint_pace_hold)
 * to let go of it. The hold keeps a reference on its swapchain, and a
 * flip-model chain alive on a window refuses the next chain on that window.
 * Call with the compositor lock held (no new hold can start).
 *
 * @return true when no hold is outstanding; false = busy, try next frame.
 *
 * @ingroup comp_d3d11
 */
bool
comp_d3d11_target_wait_pace_holds(uint32_t max_wait_ms);

/*!
 * #3118 (hub re-home): forget the weave-latency state that describes the OLD
 * output's vblanks (the forward-horizon grid, the realised residual, the
 * present-count ring, the governor's sync sample). Process-wide, like the
 * state itself; call after the old target is destroyed and before the new
 * one presents. The new chain's statistics re-learn it.
 *
 * @ingroup comp_d3d11
 */
void
comp_d3d11_target_forget_output_grid(void);

#ifdef __cplusplus
}
#endif
