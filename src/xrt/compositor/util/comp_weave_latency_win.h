// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Weave-latency measurement harness for DXGI-presenting compositors
 *         (Windows-only, header-only, env-gated; zero cost when off).
 *
 * DXR_WEAVE_LATENCY_CSV=<prefix> enables per-frame CSV logs correlating the
 * QPC timestamp taken immediately before process_atlas (T_weave — the moment
 * the weaver pulls its internal eye prediction) with the DXGI-reported
 * scanout time of the same frame. The residual R = SyncQPCTime(frame) −
 * T_weave is the latency the eye predictor has to cover; the late-weave work
 * exists to shrink it. Row kinds, joined offline (dxr-perf-study parser):
 *   H,qpc_freq                                            (once per file)
 *   F,seq,qpc_weave,qpc_present_ret,present_count         (one per weave+present)
 *   S,present_count,present_refresh,sync_refresh,sync_qpc,qpc_now
 * Each call site owns one instance and writes <prefix>.<site>.csv. The VK
 * native compositor has its own present_wait-based twin (same row format).
 *
 * @ingroup comp_util
 */

#pragma once

#ifdef _WIN32

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <windows.h>
#include <dxgi.h>
#include <dxgi1_3.h> // #2564: IDXGISwapChainMedia (late_weave_stage2_gate)

#include "comp_late_weave_lookahead.h"
#include "util/u_app_partition.h" // #1339: u_app_partition_divisor()

struct weave_latency_log
{
	FILE *f = nullptr;
	/*!
	 * CSV state (the CSV only; R-tracking is always on).
	 *
	 * ZERO MUST MEAN "UNPROBED" (#1128). Instances of this type live inside
	 * C-style structs that are `std::memset(0)` on init — the per-client
	 * `d3d11_client_render_resources` and the multi-compositor — which wipes
	 * any non-zero default member initializer. A `-1 = unprobed` sentinel
	 * therefore silently became `probed, disabled` for every service-side
	 * ledger, and `DXR_WEAVE_LATENCY_CSV` produced no rows for the workspace
	 * or app-HWND presenters no matter how it was set. Keeping the unprobed
	 * state at 0 makes the type correct under memset by construction rather
	 * than by remembering to re-arm it at each site.
	 */
	enum csv_state
	{
		CSV_UNPROBED = 0,
		CSV_OFF = 1,
		CSV_ON = 2,
	};
	int enabled = CSV_UNPROBED;

	/*!
	 * #206 horizon jitter probe — DXR_DP_FORWARD_HORIZON_TRACE=1.
	 *
	 * predict_weave_to_scanout_ns() returns the distance to the FIRST VBLANK
	 * AFTER `now + headroom`, so it is a STEP function of the headroom: as
	 * last frame's submit->present cost drifts across a vblank boundary the
	 * answer jumps a whole refresh period, with no hysteresis, smoothing or
	 * deadband (the engage WARN says as much). The DP hands that number to the
	 * vendor eye predictor, so a period-sized jump asks it to extrapolate the
	 * eyes ~16.7 ms further on one weave than the last. The HYPOTHESIS was
	 * that this shows up as an interlace-phase step on lateral head motion;
	 * it was tested against the #1339 lateral shiver (DXR_DP_FORWARD_HORIZON=0
	 * verified engaged) and is NOT its cause. The flip itself is real and
	 * app-dependent, so it is reported as a defect in its own right.
	 *
	 * A trivial app never shows it (small, steady headroom sits well inside
	 * one slot); an app with large or variable headroom straddles the boundary.
	 * That asymmetry is measurable, and nothing in the tree measured it, so the
	 * mechanism could only be argued. This counts the jumps.
	 *
	 * Zero-safe like the CSV state above, and for the same reason (#1128):
	 * these live in memset(0) C structs, so 0 MUST mean "unprobed".
	 */
	enum hz_state
	{
		HZ_UNPROBED = 0,
		HZ_OFF = 1,
		HZ_ON = 2,
	};
	int hz_trace = HZ_UNPROBED;
	uint64_t hz_win_start_ns = 0; // 0 = window not started
	uint64_t hz_last_ns = 0;
	uint64_t hz_min_ns = 0;
	uint64_t hz_max_ns = 0;
	uint64_t hz_sum_ns = 0;
	uint32_t hz_n = 0;
	uint32_t hz_jumps = 0; // consecutive-weave deltas >= half a refresh period
	//! #1432 closed loop: predicted horizon vs the vblank the frame really
	//! hit. A |error| >= half a period is a WRONG SLOT CALL — the flip the
	//! predictor made (or failed to make) did not match reality. Flips that
	//! match reality are correct and must not be smoothed away.
	//! Resolved from after_present, one to a few presents after the
	//! prediction, so a window's `resolved` lags its `n` by the resolve
	//! depth — read the two as neighbours, not as a ratio. (The coverage
	//! gate below does divide its own pair, but over an epoch of 1024 armed
	//! the <= 8-deep resolve lag is noise: a 100%-join chain reads ~1016/1024.)
	uint32_t hz_resolved = 0;
	uint32_t hz_wrong_slot = 0;
	uint64_t hz_abs_err_sum_ns = 0;
	int64_t hz_err_sum_ns = 0;    // signed, to see a systematic bias
	int hz_depth = 0;             // queue depth of the chain (po_set_depth; 0 = not told)
	uint32_t hz_depth_changes = 0;
	//! Join coverage + present gap (Arc-box leg, 2026-09-11): how many horizons
	//! were ARMED in the window vs how many RESOLVED, and the distance between
	//! GetLastPresentCount and stats.PresentCount at each sample. A window that
	//! resolves nothing used to print as a flawless one (residual = the empty
	//! histogram's mode, wrong-slot 0, |err| 0.00); it now prints NO JOIN.
	uint32_t hz_gap_min = 0;
	uint32_t hz_gap_max = 0;
	uint64_t hz_gap_sum = 0;
	uint32_t hz_gap_n = 0;
	uint64_t hz_sync_lag_sum = 0; // sum of (SyncRefreshCount - PresentRefreshCount)
	//! #1339 (Arc box, 2026-09-14): repaints are the dose of the lateral
	//! shiver and the d3d11 fill arm its locus. Both weave kinds are handed a
	//! horizon from the same grid; if their REALISED latencies differ (an app
	//! frame queued behind others, a repaint issued into a quiet queue and
	//! flipping next vblank) the eye predictor's error alternates at the
	//! repaint rate. These split the window's armed/resolved/error by kind so
	//! that difference is a number in the row, not a hypothesis.
	uint32_t hz_rp_n = 0;             // horizons armed for repaints
	uint32_t hz_rp_resolved = 0;      // of which resolved
	uint32_t hz_rp_refused = 0;       // #1339 repaint ticks refused at the frame-latency cap
	uint64_t hz_rp_abs_err_sum_ns = 0;
	int64_t hz_rp_err_sum_ns = 0;
	//! Histogram of round(err / period), k in [-2, +4] (clamped): the MODE is
	//! the pipeline's constant offset (a composed chain adds a whole DWM
	//! frame the forward horizon does not model); a WRONG SLOT is a sample
	//! that lands in any other bucket. Measured against zero, a constant
	//! +1 period read as 100% wrong — which is not what "wrong" means.
	uint32_t hz_k_hist[7] = {0, 0, 0, 0, 0, 0, 0};

	/*!
	 * #1435 closed loop — the pipeline's whole-period offset, LEARNED.
	 *
	 * The grid snap below predicts the first vblank a weave can reach. On an
	 * opaque flip chain at queue depth 1 that IS the flip (measured: +0
	 * periods, 0.00 ms error, 300/302 frames). But the frame DXGI reports as
	 * flipped sits whole periods later on a DComp (transparent) chain (+1 at
	 * depth 1 AND at depth 2 — the composition frame) and on an opaque chain
	 * once the governor backs off to depth 2 (+1 — the queued frame); the two
	 * terms were measured NOT to simply add. Rather than model chain type x
	 * governor depth x DWM state, learn the integer from the realised
	 * outcomes the ring already resolves: residual k = round((realised -
	 * handed) / period) over the last 32 resolved weaves; when a non-zero k
	 * is the mode of >= 24 of them, fold it into `po_applied`. The per-weave
	 * grid snap stays raw — this corrects a CONSTANT that changes on rare
	 * state transitions, which is what a mode with hysteresis is for (the
	 * levers doc's anti-pattern is smoothing a per-frame quantity).
	 *
	 * Zero-safe: applied 0 = today's behaviour until the first lock (~0.5 s
	 * at 60 weaves/s). DXR_DP_FORWARD_HORIZON_LOOP=0 pins applied at 0.
	 */
	enum po_state
	{
		PO_UNPROBED = 0,
		PO_OFF = 1,
		PO_ON = 2,
	};
	int po_enabled = PO_UNPROBED;
	int po_applied = 0;   // learned whole periods on top of po_mode; the total handed stays in [0, cap]
	int8_t po_win[32] = {0};
	uint32_t po_win_n = 0;
	uint32_t po_win_head = 0;
	uint32_t po_changes = 0;
	uint64_t po_last_log_ns = 0;
	bool po_clamp_logged = false;
	/*!
	 * Join-coverage gate (Arc-box legs, 2026-09-11). The loop's window is 32
	 * OBSERVATIONS, and an observation exists only when the join resolves.
	 * On an arm the join cannot reach (present counter 10-15 behind the
	 * 8-entry ring), the only frames that ever resolve are the ones whose
	 * queue momentarily dipped inside the ring — a sub-population the
	 * instrument selected, not a sample of the pipeline. Learning from it
	 * latched +3 (a 66 ms horizon) in 3 of 5 legs there.
	 *
	 * A first version judged each 32-observation epoch on its own and reset
	 * after every verdict, so a BURST — 32 resolves inside 64 armed weaves —
	 * re-qualified the loop while the arm's true coverage was 0-9% (measured:
	 * `applied` left +0 in 5 of 8 legs, once +0 -> +3 in 1.7 s, 68 s after the
	 * gate's own WARN had said "0 of 1024 armed"). So now:
	 *  - a verdict closes every PO_EPOCH_ARMED armed horizons (~17 s at 60/s)
	 *    and NEVER on an observation count. Round 4 (Arc box, v2.16.27, 25
	 *    legs): with a verdict also closing at 32 observations, a bad verdict
	 *    needed ~17 s of evidence but a covered one closed in ~0.6 s on that
	 *    arm (32 of ~39 armed), so one 5 s burst minted five covered verdicts
	 *    in a row and the loop latched +3 in 5 of 10 legs. Replayed against
	 *    all 25 legs: at 1024 armed per verdict no avatar epoch on that arm
	 *    reaches 50% (best 36%) while every cube epoch covers at 99.7-100%;
	 *    at 512 two of 169 leaked. Same denominator, same evidence, both
	 *    sides. Cost: a healthy chain's first verdict, and so its first
	 *    decision, moves from ~0.5 s to ~17 s after the loop arms;
	 *  - a verdict under 50% counts as BAD and by itself blocks the next
	 *    window; two consecutive bad verdicts REFUSE (sticky): the loop
	 *    unlearns to +0 in one step (the pre-#1437 feed is the honest value
	 *    for an arm the join cannot see, and handing 2-3 known-wrong values
	 *    on the way down would be worse) and drops its window;
	 *  - recovery needs three consecutive covered verdicts (>= 96
	 *    observations at >= 50%);
	 *  - the hysteresis is in TIME, not in threshold: an edge (refuse or
	 *    recover) also needs PO_EDGE_DWELL_NS since the opposite edge, so
	 *    the value handed to the DP steps on a gate edge at most once per
	 *    dwell. Verdicts are cheap (a bad one closes in ~1 s at 60/s), so
	 *    a count-only rule let a chain alternating strong/bad verdicts cycle
	 *    every ~5 s; a second threshold for recovery instead left a steady
	 *    50-66% chain refused for the life of the struct — on the service
	 *    multi-compositor that is the logon session;
	 *  - a covered verdict authorises the NEXT epoch (`po_coverage_ok` is the
	 *    last verdict, latched forward), and a step needs PO_EPOCH_ARMED armed
	 *    horizons SINCE THE LAST STEP (`po_last_change_armed`): an arm that
	 *    degrades right after a covered verdict can deliver hundreds of
	 *    resolves inside 1024 armed, a dozen full windows, and without a bound
	 *    would climb to the cap in one epoch and hold it ~17 s.
	 *    The bound is measured from the STEP, not from the epoch boundary.
	 *    A per-epoch flag was tried first and leaked exactly at the boundary
	 *    (Arc box, 2026-09-15): an epoch whose budget went unused lets a step
	 *    land just before its close, and the next epoch grants a fresh budget
	 *    milliseconds later — measured `+1 -> +2` then `+2 -> +1` **416 armed
	 *    apart** (6.95 s), change numbers #2/#3 consecutive so nothing was
	 *    throttled. It showed up as a direction asymmetry because it is one:
	 *    a climb fires LATE in its epoch (the residual needs time to re-read
	 *    the same sign), and the correction it provokes is ready immediately
	 *    (strong `-1 in 32/32` within one window refill, ~0.5 s), so the
	 *    step-back was always the one waiting at the boundary. Every up-step
	 *    in that leg took a full epoch or more; every step-back closed early;
	 *  - refuse / recover each log once per edge; the gate state is reset
	 *    with the chain (`po_gate_reset()` from close() and from the
	 *    in-process target destroy), never carried into the next chain.
	 * A healthy chain (join 66-100%) covers every epoch and is never refused;
	 * its first decision waits for its first epoch (~17 s at 60/s), and each
	 * later step for PO_EPOCH_ARMED more armed horizons AFTER THE PREVIOUS
	 * STEP — not for the next epoch boundary, which is the bug above.
	 * `po_applied` is deliberately NOT reset with the gate on teardown, so a
	 * chain recreated in-process keeps the last chain's offset for that first
	 * epoch.
	 */
	static constexpr uint64_t PO_EDGE_DWELL_NS = 30ull * 1000ull * 1000ull * 1000ull;
	//! Armed horizons per coverage verdict — AND the minimum armed gap between
	//! two applied steps. Two roles, deliberately one number: retuning it for
	//! one silently moves the other.
	static constexpr uint32_t PO_EPOCH_ARMED = 1024;
	uint32_t po_cov_armed = 0;     // horizons armed since the last coverage verdict
	uint32_t po_cov_resolved = 0;  // observations since the last coverage verdict
	//! Monotone armed-horizon clock and the reading at the last applied step.
	//! The step rate limit is (po_armed_total - po_last_change_armed), so it
	//! cannot be reset by an epoch boundary falling between two steps.
	uint64_t po_armed_total = 0;
	uint64_t po_last_change_armed = 0;
	bool po_coverage_ok = false;   // did the last closed epoch cover (>= 50%)? latched forward
	bool po_refused = false;       // sticky: two consecutive verdicts came in under 50%
	uint32_t po_bad_verdicts = 0;  // consecutive verdicts under 50% (refusal needs 2)
	uint32_t po_good_verdicts = 0; // consecutive verdicts at >= 50% (recovery needs 3)
	uint64_t po_edge_ns = 0;       // last refuse/recover edge (0 = none yet); dwell anchor

	//! Coverage verdict every PO_EPOCH_ARMED armed horizons, from predict —
	//! never from an observation count (see the design block above).
	void
	po_epoch_close()
	{
		if (po_cov_armed < PO_EPOCH_ARMED) {
			return;
		}
		const bool covered = po_cov_resolved * 2 >= po_cov_armed;
		// An edge needs its verdict count AND the dwell since the opposite
		// edge. The counters keep running while the dwell holds, so the edge
		// fires on the first verdict after it expires if the evidence stands.
		const uint64_t now_ns = os_monotonic_get_ns();
		const bool dwelt = po_edge_ns == 0 || now_ns - po_edge_ns >= PO_EDGE_DWELL_NS;
		if (covered) {
			po_bad_verdicts = 0;
			po_good_verdicts++;
			if (po_refused && po_good_verdicts >= 3 && dwelt) {
				po_refused = false;
				po_edge_ns = now_ns;
				U_LOG_W("#1435 forward horizon: join recovered (3 consecutive covered verdicts; last %u of %u "
				        "armed) — the offset loop may learn again (offset is +0 until it does)",
				        po_cov_resolved, po_cov_armed);
			}
		} else {
			po_good_verdicts = 0;
			po_bad_verdicts++;
			if (!po_refused && po_bad_verdicts >= 2 && dwelt) {
				po_refused = true;
				po_edge_ns = now_ns;
				U_LOG_W("#1435 forward horizon: join covers %u of %u armed weaves (%.0f%%), second verdict in a "
				        "row under 50%% — the offset loop will not learn from this arm%s (present-count "
				        "statistics do not reach the ring here; needs 3 consecutive covered verdicts to resume)",
				        po_cov_resolved, po_cov_armed,
				        100.0 * (double)po_cov_resolved / (double)(po_cov_armed ? po_cov_armed : 1),
				        po_applied != 0 ? ", unlearning to +0" : " (stays at +0)");
			}
			if (po_refused) {
				// Unlearn: whatever was learned came from frames the join
				// happened to see, not from the pipeline. Honest value = 0.
				// Not counted as a numbered change; the WARN above is it.
				po_applied = 0;
				q_start = 0; // same for the owner's start value
				po_forget_states();
				po_clamp_logged = false; // unlearned off the cap: a re-climb may log again
			}
			po_win_n = 0; // burst observations must not linger into a later allowed window
		}
		po_coverage_ok = covered && !po_refused;
		po_cov_resolved = 0;
		po_cov_armed = 0;
	}

	void
	po_observe(int k, uint64_t period_ns)
	{
		if (po_enabled != PO_ON || period_ns == 0) {
			return;
		}
		if (k < -2) {
			k = -2;
		}
		if (k > 4) {
			k = 4;
		}
		po_win[po_win_head] = (int8_t)k;
		po_win_head = (po_win_head + 1) % 32;
		// Coverage bookkeeping only: the verdict closes on the ARMED count,
		// in predict_weave_to_scanout_ns. See po_epoch_close.
		po_cov_resolved++;
		po_state_obs++;
		if (po_win_n < 32) {
			po_win_n++;
			return; // decide only on a full window
		}
		if (po_last_change_armed > po_armed_total) {
			// Unreachable today (both are written together, and every reset
			// zeroes the pair), but the subtraction below is unsigned: one
			// torn reset would read ~2^64 and disable the rate limit for the
			// life of the struct. One line to make that impossible.
			po_last_change_armed = po_armed_total;
		}
		uint32_t hist[7] = {0, 0, 0, 0, 0, 0, 0};
		for (uint32_t i = 0; i < 32; i++) {
			hist[po_win[i] + 2]++;
		}
		int mode_i = 0;
		for (int i = 1; i < 7; i++) {
			if (hist[i] > hist[mode_i]) {
				mode_i = i;
			}
		}
		const int m = mode_i - 2;
		if (hist[mode_i] < 24) {
			return; // not yet a clear majority
		}
		if (m == 0) {
			// Locked. Seen long enough, this is the offset of this state.
			if (po_state_obs >= PO_VERIFY_OBS && !po_refused) {
				*po_state_slot() = {true, (int8_t)po_applied};
				po_recheck = false;
			}
			return;
		}
		if (!po_coverage_ok ||
		    (po_armed_total - po_last_change_armed < PO_EPOCH_ARMED && !po_recheck)) {
			return; // no cover for this arm, or the last step is too recent
		}
		/*
		 * One period per change. The mode's SIGN is evidence; its
		 * magnitude is not a safe step. Measured on the avatar eyeball A/B
		 * (2026-09-10): a governor backoff mid-run deepened the queue for a
		 * few dozen frames, the residual read +2 in 24/32, and the loop
		 * jumped +1 -> +3 in one change — 56-75 ms handed, the DP's 60 ms
		 * clamp engaged, 39% wrong-slot for the window, on a pipeline that
		 * settled back to +1 moments later. Stepping by one and re-measuring
		 * (the window resets on every change, ~0.5 s) bounds the overshoot
		 * to a single period and costs nothing on a genuine +2 (two steps,
		 * ~1 s).
		 */
		const int step = (m > 0) ? 1 : -1;
		int next = po_applied + step;
		/*
		 * Floor 0: the grid snap is the FIRST vblank after now + headroom,
		 * so a realised flip before it can only mean headroom over-
		 * prediction — not a pipeline offset — and applying -1 would hand
		 * the DP a bimodal value (offset on long snaps, un-offset on short
		 * ones: the boundary flip this work exists to remove).
		 *
		 * Ceiling: the handed horizon is at most (k + 2) periods; keep it
		 * under ~55 ms so a vendor clamp (the Leia path pins at 60 ms,
		 * silently) never flattens it into a constant the loop cannot see
		 * — it scores what the runtime handed, not what the DP used.
		 * 55 ms / 16.7 ms → +3 at 60 Hz; +4 is the hard cap (governor depth).
		 */
		int cap = (int)(55000000ULL / period_ns);
		if (cap > 4) {
			cap = 4;
		}
		// Both bounds are on the TOTAL handed (known terms + learned offset).
		const int known = po_known();
		if (next + known < 0) {
			next = -known;
		}
		if (next + known > cap) {
			next = cap - known;
		}
		if (next == po_applied) {
			// Clamped. Drop the window rather than re-fire every frame, and
			// say so ONCE — a pipeline beyond the cap converges to a knowingly
			// short horizon with no other witness when the trace is off.
			if (!po_clamp_logged) {
				po_clamp_logged = true;
				U_LOG_W("#1435 forward horizon: pipeline offset clamped at %+d periods (residual mode %+d "
				        "persists; cap %+d for a %.2f ms period) — the horizon handed to the DP is knowingly "
				        "short by that residual",
				        po_applied, m, cap, (double)period_ns / 1e6);
			}
			po_win_n = 0;
			return;
		}
		const uint64_t now_ns = os_monotonic_get_ns();
		if (now_ns - po_last_log_ns > 5000000000ULL) {
			// Lifecycle-level: a pipeline state change, once per lock, throttled.
			U_LOG_W("#1435 forward horizon: pipeline offset %+d -> %+d periods (residual mode %+d in %u/32 "
			        "resolved weaves; change #%u — gaps in the numbering are throttled changes)",
			        po_applied, next, m, hist[mode_i], po_changes + 1);
			po_last_log_ns = now_ns;
		}
		po_applied = next;
		po_changes++;
		po_last_change_armed = po_armed_total;
		po_recheck = false;
		po_state_obs = 0;
		po_win_n = 0; // re-measure against the new value
		if (next < cap) {
			po_clamp_logged = false; // left the cap: a later re-climb to it may log again
		}
	}

	//! #1456: the coverage verdict is a property of the CHAIN, not the
	//! process. Called from close() (service, per-client log) and from the
	//! d3d11/d3d12 target destroy (the file-scope in-process logs survive a
	//! session teardown and are reused by the next chain in the process), so
	//! a refusal never follows a torn-down chain into the next one.
	/*!
	 * The scan-out (QPC) of a weave that would start at @p weave_qpc: the same
	 * grid snap and learned offset as predict_weave_to_scanout_ns(), for a
	 * start time that is not now, and with no effect on the horizon ledger.
	 * It is what a frame loop needs to tell an app when the frame it is about
	 * to render will be shown. 0 = no grid yet, or a start time the grid does
	 * not cover (before the last vblank seen, or more than a second after).
	 *
	 * May be called from a thread other than the one that feeds the log: it
	 * reads a handful of scalars the feeding thread rewrites once per present,
	 * each one valid by itself.
	 */
	uint64_t
	scanout_qpc_for_weave_at(uint64_t weave_qpc) const
	{
		const uint64_t sync = last_sync_qpc;
		const uint64_t per = refresh_period_qpc;
		if (sync == 0 || per == 0 || weave_qpc <= sync) {
			return 0;
		}
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		if (weave_qpc - sync > (uint64_t)f.QuadPart) {
			return 0;
		}
		uint64_t head = headroom_qpc != 0 ? headroom_qpc : headroom_repaint_qpc;
		const uint64_t head_min = (uint64_t)f.QuadPart / 1000; // 1 ms
		if (head < head_min) {
			head = head_min;
		}
		if (head > per) {
			head = per;
		}
		const uint64_t ready = weave_qpc + head;
		uint64_t target = sync + ((ready - sync) / per + 1) * per;
		const int po = po_total();
		if (po > 0) {
			target += (uint64_t)po * per;
		}
		const uint64_t qb = q_bound_qpc();
		if (qb > target) {
			target = qb;
		}
		return target;
	}

	/*!
	 * #2337: how much later than now an app weave could start and still make
	 * the first vblank it can make now: that vblank, minus the measured
	 * mark-to-present-return cost, minus now. -1 = no trusted grid. CPU side
	 * only: the weave's own GPU time after the present is not in it. No effect
	 * on the horizon ledger.
	 */
	int64_t
	app_weave_slack_ns() const
	{
		const uint64_t sync = last_sync_qpc;
		const uint64_t per = refresh_period_qpc;
		LARGE_INTEGER f, now;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&now);
		const uint64_t nowq = (uint64_t)now.QuadPart;
		if (sync == 0 || per == 0 || headroom_qpc == 0 || nowq <= sync ||
		    nowq - sync > (uint64_t)f.QuadPart / 2) {
			return -1;
		}
		const uint64_t head = headroom_qpc > per ? per : headroom_qpc;
		const uint64_t ready = nowq + head;
		const uint64_t vblank = sync + ((ready - sync) / per + 1) * per;
		return (int64_t)((double)(vblank - ready) * 1e9 / (double)f.QuadPart);
	}

	/*!
	 * Whole periods the chain's PRESENTATION MODE adds between the vblank the
	 * grid snap names and the one the frame is really shown at: 1 while DWM
	 * composes the chain, 0 while it scans out directly (OVERLAY / independent
	 * flip). Known, not learned: read from the chain after every present
	 * (note_chain_mode), so the horizon follows the window when the mode
	 * changes (full screen <-> windowed, a chain switch, something drawn over
	 * the window).
	 *
	 * Without it the offset loop had to learn this period like any other, and
	 * its first decision waits for its first coverage verdict (PO_EPOCH_ARMED
	 * armed horizons, ~17 s at 60/s): measured on a composed chain
	 * (2026-12-22, in-process hub, 4K 60 Hz), the flip came 33.2 ms after the
	 * weave while the horizon handed was 16.5 ms, on every frame until the
	 * loop stepped.
	 *
	 * The horizon has its OWN reading of the mode and does not use the verdict
	 * of late_weave_stage2_gate. That verdict is made for a wait that must
	 * never run on a composed chain: one composed reading decides it at once,
	 * and the way back takes up to 1 s (its rate limit) plus 30 direct
	 * readings. An opaque chain that is composed for its first frames was
	 * therefore called composed for 1.5 s (measured 2026-12-28, every run),
	 * and a horizon that followed it was a period too long for most of them.
	 * Here a mode counts after HM_CONFIRM shown presents in a row said so, the
	 * same in both directions: a shorter run never moves the horizon.
	 *
	 * The loop still runs on top and scores what was handed, so it learns only
	 * what is left. It may also take this term back (`po_applied` below 0,
	 * never a total below 0) on a system where a composed chain does not cost
	 * the period. DXR_DP_FORWARD_HORIZON_COMPOSED=0 turns the term off.
	 */
	int po_mode = 0;
	bool po_mode_logged = false;
	enum hm_mode_value // zero must read "unknown": the service zero-fills this struct
	{
		HM_UNKNOWN = 0,
		HM_DIRECT = 1,
		HM_COMPOSED = 2,
	};
	int hm_mode = HM_UNKNOWN;      // confirmed
	int hm_candidate = HM_UNKNOWN; // what the newest readings say
	uint32_t hm_run = 0;           // how many in a row
	uint32_t hm_last_pc = 0;       // PresentCount of the newest reading
	static constexpr uint32_t HM_CONFIRM = 4;
	uint32_t hz_rd_direct = 0;   // trace: raw readings in the window
	uint32_t hz_rd_composed = 0; // trace: raw readings in the window

	//! False only under DXR_DP_FORWARD_HORIZON_COMPOSED=0.
	static bool
	po_mode_term_enabled()
	{
		static int enabled = -1;
		if (enabled < 0) {
			const char *e = getenv("DXR_DP_FORWARD_HORIZON_COMPOSED");
			enabled = (e != nullptr && e[0] == '0') ? 0 : 1;
		}
		return enabled != 0;
	}

	/*!
	 * The learned offset belongs to an OPERATING STATE of the chain: its
	 * presentation mode and its queue depth (the governor's level). The loop
	 * takes one step per PO_EPOCH_ARMED armed horizons, so an offset learned
	 * for one state used to be handed for up to ~17 s in the next one. Measured
	 * 2026-12-28 on a composed chain: the governor went 1 -> 2, the loop
	 * learned the queued frame (+1, right at depth 2), the governor came back
	 * to 1 and every weave was handed 16.7 ms too much for 7 s.
	 *
	 * So on a change of state:
	 *  - the offset VERIFIED in the state that is entered comes back at once
	 *    (verified = residual 0 in >= 24 of 32 resolved weaves, at least
	 *    PO_VERIFY_OBS of them since the state was entered or last stepped);
	 *  - a state never verified keeps the offset on a depth change, and starts
	 *    from the known terms alone on a mode change: the offset was learned
	 *    next to another mode term and may stand for the same period;
	 *  - either way the loop may take ONE step without waiting for the epoch
	 *    distance to the last one, to correct that start value. All its other
	 *    rules hold (coverage, a full window, a clear majority), so a state
	 *    change buys one period at most.
	 * Off, like the mode term, under DXR_DP_FORWARD_HORIZON_COMPOSED=0.
	 */
	struct po_state_memory
	{
		bool known;
		int8_t offset;
	};
	static constexpr int PO_DEPTHS = 4;
	static constexpr uint32_t PO_VERIFY_OBS = 64;
	po_state_memory po_verified[2][PO_DEPTHS] = {}; // [mode][depth - 1]
	int po_depth = 0;          // queue depth of the chain, 0 = not told
	uint32_t po_state_obs = 0; // resolved weaves since the state was entered or stepped
	bool po_recheck = false;   // one step may ignore the epoch distance

	po_state_memory *
	po_state_slot()
	{
		const int d = po_depth < 1 ? 1 : (po_depth > PO_DEPTHS ? PO_DEPTHS : po_depth);
		return &po_verified[po_mode != 0 ? 1 : 0][d - 1];
	}

	void
	po_enter_state(int mode, int depth)
	{
		const bool mode_changed = mode != po_mode;
		po_mode = mode;
		po_depth = depth;
		po_win_n = 0; // residuals scored in the other state say nothing here
		if (!po_mode_term_enabled()) {
			return;
		}
		const po_state_memory *slot = po_state_slot();
		if (slot->known) {
			po_applied = slot->offset;
		} else if (mode_changed) {
			po_applied = 0;
		}
		po_state_obs = 0;
		po_recheck = true;
		po_clamp_logged = false;
	}

	void
	po_forget_states()
	{
		memset(po_verified, 0, sizeof(po_verified));
		po_state_obs = 0;
		po_recheck = false;
	}

	//! The queue depth the chain runs at from this weave on (the governor's
	//! level, or the owner's fixed frame latency). Call before the horizon.
	void
	po_set_depth(int depth)
	{
		if (depth <= 0) {
			return;
		}
		if (hz_depth != 0 && depth != hz_depth) {
			hz_depth_changes++;
		}
		hz_depth = depth;
		if (po_depth == 0) {
			po_depth = depth; // told for the first time: not a change
		} else if (depth != po_depth) {
			po_enter_state(po_mode, depth);
		}
	}

	void
	po_set_mode_periods(int periods)
	{
		if (!po_mode_term_enabled()) {
			periods = 0;
		}
		periods = periods > 0 ? 1 : 0;
		if (periods == po_mode) {
			return;
		}
		po_enter_state(periods, po_depth);
		if (!po_mode_logged) {
			po_mode_logged = true;
			U_LOG_W("#1435 forward horizon: presentation-mode term %+d period(s) (the chain is %s; known "
			        "from the chain, not learned; follows mode changes, logged once per chain; "
			        "DXR_DP_FORWARD_HORIZON_COMPOSED=0 turns it off)",
			        po_mode, po_mode != 0 ? "composed by DWM" : "scanned out directly");
		}
	}

	//! One raw reading: present @p present_count was shown in this mode.
	void
	note_mode_reading(bool direct, uint32_t present_count)
	{
		if (present_count == 0 || present_count == hm_last_pc) {
			return; // nothing shown since the last reading: no news
		}
		hm_last_pc = present_count;
		if (direct) {
			hz_rd_direct++;
		} else {
			hz_rd_composed++;
		}
		const int mode = direct ? HM_DIRECT : HM_COMPOSED;
		if (mode != hm_candidate) {
			hm_candidate = mode;
			hm_run = 0;
		}
		if (hm_run < HM_CONFIRM) {
			hm_run++;
		}
		if (hm_run < HM_CONFIRM || mode == hm_mode) {
			return;
		}
		hm_mode = mode;
		po_set_mode_periods(mode == HM_COMPOSED ? 1 : 0);
	}

	/*!
	 * Read the presentation mode of @p sc, the chain this log describes, into
	 * the known terms. Call after each successful Present, next to
	 * after_present and under the same lock. Swap chain calls only
	 * (QueryInterface, GetFrameStatisticsMedia), nothing on a device context.
	 * A chain that cannot answer (a D3D12 chain has no IDXGISwapChainMedia)
	 * stays "unknown": no mode term, no queue bound.
	 */
	void
	note_chain_mode(IDXGISwapChain *sc, bool vsynced)
	{
		if (sc == nullptr || (!po_mode_term_enabled() && !q_enabled())) {
			return;
		}
		IDXGISwapChainMedia *media = nullptr;
		if (SUCCEEDED(
		        sc->QueryInterface(__uuidof(IDXGISwapChainMedia), reinterpret_cast<void **>(&media)))) {
			DXGI_FRAME_STATISTICS_MEDIA st = {};
			if (SUCCEEDED(media->GetFrameStatisticsMedia(&st))) {
				note_mode_reading(st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_OVERLAY ||
				                      st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_NONE,
				                  st.PresentCount);
			}
			media->Release();
		}
		q_set_direct(hm_mode == HM_DIRECT && vsynced);
	}

	/*!
	 * The present QUEUE as a known bound. Frame statistics say present
	 * `last_sync_pc` was shown at vblank `last_sync_qpc`; this weave's frame
	 * will be present `issued_pc + 1`. On a chain that scans out directly at
	 * sync interval >= 1 no present is dropped and each takes its own vblank,
	 * so this frame cannot be shown before
	 *
	 *     last_sync_qpc + (issued_pc + 1 - last_sync_pc) periods
	 *
	 * whatever the age of the statistics (old statistics only weaken the
	 * bound). The horizon is the later of that and the grid snap with its
	 * offsets, so a frame queued behind another one is aimed at its own vblank
	 * on the weave that queues it, instead of after the offset loop has
	 * learned the depth (9 s late when the governor went 1 -> 2 in the
	 * 2026-12-22 run; replayed against that recording the bound names the
	 * realised vblank on 840 of 840 weaves, the grid snap alone on none).
	 *
	 * Used only while all of this holds:
	 *  - the chain is known to scan out directly (a composed chain drops
	 *    presents DWM did not pick up, so the count is no bound there: the
	 *    replay over-predicted 12% of composed weaves);
	 *  - the last present was vsynced;
	 *  - the count gap has been 1..4 for 30 weaves in a row. An arm whose
	 *    present counter runs 10-14 ahead of the statistics (the Arc-box legs
	 *    the coverage gate above was built for) never qualifies, and a
	 *    momentary dip into range there cannot move the horizon.
	 * Once qualified, a weave whose gap is out of range (a resize, a focus
	 * change) goes without the bound and the next one has it again; 30 such
	 * weaves in a row take the qualification away.
	 * DXR_DP_FORWARD_HORIZON_QUEUE=0 turns it off.
	 *
	 * Until the bound can speak, `q_start` stands in for it: the periods a
	 * queue the owner keeps full holds a frame (its frame latency minus one),
	 * told with the chain (follow_chain). Measured on the service's app-window
	 * chain at frame latency 2 (2026-12-11): the flip came two periods after
	 * the weave on 3709 of 3807 presents, from the first ones on. It never adds
	 * to the mode term, the later of the two counts: a composed chain was
	 * measured one period late at depth 1 and at depth 2 (see the loop's
	 * comment above). The loop can take it back, and a refusal drops it.
	 */
	uint32_t issued_pc = 0;    // GetLastPresentCount after the newest present
	uint32_t last_sync_pc = 0; // stats.PresentCount paired with last_sync_qpc
	int q_direct = 0;          // 1 while the chain is known to scan out directly, vsynced
	uint32_t q_streak = 0;     // weaves in a row with a plausible gap; Q_STREAK_MIN = qualified
	uint32_t q_bad = 0;        // qualified: weaves in a row without one
	int q_start = 0;           // owner's known queue periods, used while the bound is silent
	uint64_t chain_gen = 0;    // the chain these terms describe (follow_chain), 0 = not named
	bool q_logged = false;
	static constexpr uint32_t Q_GAP_MAX = 4;
	static constexpr uint32_t Q_STREAK_MIN = 30;

	static bool
	q_enabled()
	{
		static int enabled = -1;
		if (enabled < 0) {
			const char *e = getenv("DXR_DP_FORWARD_HORIZON_QUEUE");
			enabled = (e != nullptr && e[0] == '0') ? 0 : 1;
		}
		return enabled == 1;
	}

	//! Tell the queue bound what the chain is doing (note_chain_mode).
	void
	q_set_direct(bool direct_and_vsynced)
	{
		const int d = (direct_and_vsynced && q_enabled()) ? 1 : 0;
		if (d != q_direct) {
			q_direct = d;
			q_streak = 0;
			q_bad = 0;
		}
	}

	//! The gap for the NEXT present, or 0 when it is not usable.
	uint32_t
	q_gap() const
	{
		const uint32_t issued = issued_pc, shown = last_sync_pc;
		if (q_direct != 1 || issued == 0 || shown == 0 || issued + 1 <= shown) {
			return 0;
		}
		const uint32_t gap = issued + 1 - shown;
		return gap <= Q_GAP_MAX ? gap : 0;
	}

	//! Once per weave, before the bound is used: does the gap qualify it?
	void
	q_note_gap()
	{
		if (q_gap() != 0) {
			q_bad = 0;
			if (q_streak < Q_STREAK_MIN) {
				q_streak++;
			}
		} else if (q_streak < Q_STREAK_MIN || ++q_bad >= Q_STREAK_MIN) {
			q_streak = 0;
			q_bad = 0;
		}
	}

	//! Earliest vblank (QPC) this weave's frame can be shown at, or 0 = no bound.
	uint64_t
	q_bound_qpc() const
	{
		const uint32_t gap = q_gap();
		if (gap == 0 || q_streak < Q_STREAK_MIN || last_sync_qpc == 0 || refresh_period_qpc == 0) {
			return 0;
		}
		return last_sync_qpc + (uint64_t)gap * refresh_period_qpc;
	}

	//! Whole periods known without learning: the later of the mode term and,
	//! while the queue bound has nothing to say, the owner's queue depth.
	int
	po_known() const
	{
		const int q = (q_start > 0 && q_bound_qpc() == 0) ? q_start : 0;
		return q > po_mode ? q : po_mode;
	}

	/*!
	 * Whole periods added to the grid snap: the known ones plus the learned
	 * offset. Capped like the offset itself: a chain that becomes composed can
	 * lift the sum over the cap until the loop has stepped down.
	 */
	int
	po_total() const
	{
		const int t = po_known() + (po_enabled == PO_ON ? po_applied : 0);
		return t < 0 ? 0 : (t > 4 ? 4 : t);
	}

	/*!
	 * This log is about to describe ANOTHER chain (a lazy present chain switch,
	 * an app window's chain re-created for its new screen, a new session).
	 * Everything the known terms hold was read from the old one: its
	 * presentation mode, whether it scans out directly, its queue depth and its
	 * present counts, which start again on the new chain. Back to "unknown"
	 * (no term, no bound) until the new chain has answered. What the loop had
	 * learned on top of the old chain's terms goes with them.
	 */
	void
	chain_terms_reset()
	{
		po_mode = 0;
		po_mode_logged = false;
		hm_mode = HM_UNKNOWN;
		hm_candidate = HM_UNKNOWN;
		hm_run = 0;
		hm_last_pc = 0;
		if (po_mode_term_enabled()) {
			po_applied = 0;
		}
		po_depth = 0;
		po_forget_states();
		po_win_n = 0;
		issued_pc = 0;
		last_sync_pc = 0;
		q_direct = 0;
		q_streak = 0;
		q_bad = 0;
		q_start = 0;
		q_logged = false;
		chain_gen = 0;
	}

	/*!
	 * The weave at hand is on chain @p gen, which holds a frame @p queue_periods
	 * past the first vblank it could reach (0 = not known; see q_start). For an
	 * owner with several chains or chains it replaces: the generation is the
	 * one the owner gave the chain (never 0, never the same twice), not the
	 * chain's address, which DXGI hands out again. A new generation starts from
	 * "unknown". Call before the horizon of the weave is read, so that the first
	 * weave on a new chain is not handed the old one's terms.
	 */
	void
	follow_chain(uint64_t gen, int queue_periods)
	{
		if (gen != 0 && gen == chain_gen) {
			return;
		}
		chain_terms_reset();
		chain_gen = gen;
		if (po_mode_term_enabled() && queue_periods > 0) {
			q_start = queue_periods > 4 ? 4 : queue_periods;
		}
	}

	/*!
	 * Start the offset at a value the chain's owner already knows, instead of
	 * handing a horizon that is short by it until the first coverage verdict
	 * (PO_EPOCH_ARMED armed horizons, ~17 s at 60/s). Measured on the service's
	 * app-window chain at max frame latency 2 (2026-12-11, 40 s cube take):
	 * the flip came two periods after the weave on 3709 of 3807 presents, the
	 * horizon handed was one period for the first 17 s (short by 16.7 ms on
	 * 882 of the first 890 weaves) and exact once the loop had stepped to +1.
	 *
	 * Only a start value: it applies while nothing has been learned (no step
	 * taken, offset still 0), and the loop corrects it in either direction
	 * under the same coverage rules as any other step. A refusal still
	 * unlearns to +0.
	 *
	 * Used only under DXR_DP_FORWARD_HORIZON_COMPOSED=0. Otherwise the same
	 * value is a known term of the chain (q_start), which gives way to the
	 * chain's own queue count as soon as there is one.
	 */
	void
	po_seed(int periods)
	{
		if (po_changes != 0 || po_applied != 0 || periods <= 0) {
			return;
		}
		po_applied = periods > 4 ? 4 : periods;
		po_win_n = 0;
	}

	/*!
	 * #3118: the chain was remade with a queue @p periods deeper (negative:
	 * shallower). Each queued frame holds a flip one period, so the offset
	 * moves by the difference, seeded or learned; whatever else was learned
	 * (a composition frame) stays. The loop corrects it from there.
	 *
	 * Only under DXR_DP_FORWARD_HORIZON_COMPOSED=0, like po_seed(): otherwise
	 * the new chain's queue is a known term (follow_chain) and nothing learned
	 * on the old chain is left to move.
	 */
	void
	po_shift(int periods)
	{
		if (po_mode_term_enabled()) {
			return;
		}
		const int next = po_applied + periods;
		po_applied = next < 0 ? 0 : (next > 4 ? 4 : next);
		po_win_n = 0;
	}

	/*!
	 * #3118: the window's chain moved to another OUTPUT (the hub re-homed to
	 * the adapter of the window's new screen). The vblank grid, the realised
	 * residual and the present-count ring all describe the old output's
	 * vblanks, and SyncRefreshCount is per output, so the next statistics
	 * must start a new grid rather than difference against the old one.
	 * Re-learned from the new chain's first statistics.
	 */
	void
	grid_forget()
	{
		po_gate_reset();
		chain_terms_reset();
		ring_count = 0;
		ring_head = 0;
		measured_r_ns = 0;
		measured_r_qpc = 0;
		last_sync_qpc = 0;
		last_sync_refresh = 0;
		refresh_period_qpc = 0;
		headroom_qpc = 0;
		headroom_repaint_qpc = 0;
		pending_horizon_ns = 0;
		pending_horizon_base_qpc = 0;
	}

	void
	po_gate_reset()
	{
		po_refused = false;
		po_bad_verdicts = 0;
		po_good_verdicts = 0;
		po_cov_armed = 0;
		po_cov_resolved = 0;
		po_armed_total = 0;
		po_last_change_armed = 0;
		po_coverage_ok = false;
		po_edge_ns = 0;
	}

	uint64_t seq = 0;
	uint64_t qpc_weave = 0; // armed by mark_weave, consumed by after_present
	uint64_t qpc_freq = 0;

	// Always-on weave→scanout tracking for the DP timing feedback loop
	// (set_frame_timing): small ring correlating each present's
	// PresentCount with its weave-record QPC; resolved against
	// GetFrameStatistics once per frame in after_present.
	struct pending
	{
		UINT present_count;
		uint64_t qpc;
		//! #867: what xrWaitFrame promised this frame's photon time would
		//! be (os_monotonic ns — QPC-derived, so directly comparable to
		//! the scanout below). 0 = the caller did not supply one.
		uint64_t predicted_ns;
		bool repaint; //!< #868: this weave had no app frame behind it
		//! #1432: the forward horizon handed to the DP for this weave and the
		//! QPC it was measured from, so the realised scanout can be checked
		//! against it. 0 = no horizon was computed for this weave.
		uint64_t horizon_ns;
		uint64_t horizon_base_qpc;
		//! #2337: the vblank an app weave was on course for at the end of its
		//! weave wait (0 = unknown or already checked), and whether it then
		//! waited for its copy.
		uint64_t vblank_qpc;
		bool copy_waited;
	};
	uint64_t pending_vblank_qpc = 0; // #2337: armed by arm_vblank_check, consumed by after_present
	bool pending_copy_waited = false;
	//! #2337: checked app frames since the last take: did they flip on that vblank?
	uint32_t vb_waited = 0, vb_waited_late = 0, vb_other = 0, vb_other_late = 0;

	//! #2337: note the vblank a weave that starts now would make.
	void
	arm_vblank_check()
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		pending_vblank_qpc = scanout_qpc_for_weave_at((uint64_t)now.QuadPart);
		pending_copy_waited = false;
	}

	//! #2337: @p flip_qpc is when present @p present_count really flipped.
	void
	check_vblank(UINT present_count, uint64_t flip_qpc)
	{
		for (int i = 0; i < ring_count; i++) {
			pending &e = ring[(ring_head - 1 - i + 16) % 8];
			if (e.vblank_qpc == 0 || e.present_count != present_count) {
				continue;
			}
			const bool late = flip_qpc > e.vblank_qpc + refresh_period_qpc / 2;
			if (e.copy_waited) {
				vb_waited++;
				vb_waited_late += late ? 1 : 0;
			} else {
				vb_other++;
				vb_other_late += late ? 1 : 0;
			}
			e.vblank_qpc = 0;
			return;
		}
	}
	uint64_t pending_predicted_ns = 0; // armed by mark_weave, consumed by after_present
	bool pending_repaint = false;      // #868: this weave re-wove an unchanged atlas
	uint64_t pending_horizon_ns = 0;   // #1432: armed by predict_weave_to_scanout_ns
	uint64_t pending_horizon_base_qpc = 0;
	//! #1051: last SyncQPCTime emitted as an S row, so stale-mixed stats can
	//! be suppressed from the CSV (see the S-row write in after_present).
	uint64_t last_s_sync_qpc = 0;
	pending ring[8] = {};
	int ring_head = 0;
	int ring_count = 0;
	uint64_t measured_r_ns = 0; // last completed frame's weave→scanout; 0 = unknown
	//! QPC of the last measured_r_ns update. The Arc-box leg (Suki, 2026-09-11)
	//! found an arm where GetLastPresentCount runs 10-14 presents ahead of
	//! stats.PresentCount, so the 8-entry ring never joins and measured_r_ns
	//! is never refreshed — yet the DP was still handed the last value every
	//! frame and treated it as fresh for the whole session. The getter now
	//! reports 0 (unknown) once the value is older than 250 ms.
	uint64_t measured_r_qpc = 0;

	/*
	 * #206 forward horizon — the vblank GRID, captured always-on from DXGI
	 * frame statistics (not the CSV-gated last_s_sync_qpc above). The
	 * retrospective measured_r_ns is an estimator of a quantity that is
	 * not constant under variable cadence; these fields let the runtime
	 * compute THIS weave's present-to-photon time forward instead:
	 * vblanks sit on last_sync_qpc + k * refresh_period_qpc, and the
	 * period is measured from the statistics themselves (SyncQPCTime
	 * deltas over SyncRefreshCount deltas), so the grid is vsync-LOCKED —
	 * the #1257 partition v3 post-mortem is exactly what happens to a
	 * grid built from the monotonic clock times a nominal rate instead.
	 */
	uint64_t last_sync_qpc = 0;      // newest vblank timestamp seen; monotone
	uint64_t last_sync_refresh = 0;  // SyncRefreshCount at that vblank
	uint64_t refresh_period_qpc = 0; // TRUE measured vblank period; 0 = unknown
	/*!
	 * Last frame's mark→present-return cost, kept per weave POPULATION
	 * (#1432). An app weave sits behind the frame-latency waitable at the
	 * governor's depth; a repaint never waits on it and is paced to one
	 * panel period — the same two populations #868 already keeps apart for
	 * `measured_r_ns`, for the same reason. Feeding both into one value
	 * made the forward horizon's headroom alternate between them, and when
	 * the two sit either side of a vblank boundary the horizon flipped by a
	 * whole refresh period on alternate weaves (the #1431 trace: 0 flips/s
	 * on a trivial app that never repaints, up to 8.6/s on a heavy one).
	 */
	uint64_t headroom_qpc = 0;         // app weaves
	uint64_t headroom_repaint_qpc = 0; // repaint weaves (#868 population)

	uint64_t
	freq()
	{
		if (qpc_freq == 0) {
			LARGE_INTEGER f2;
			QueryPerformanceFrequency(&f2);
			qpc_freq = (uint64_t)f2.QuadPart;
		}
		return qpc_freq;
	}

	/*!
	 * DP-HANDOFF accessor: measured_r_ns for the DP's set_frame_timing loop,
	 * or 0 (= unknown) when the join has not refreshed it for 250 ms — the
	 * plug-in treats any non-zero value it is handed as fresh, so a stale one
	 * has to be withheld here. 250 ms matches the plug-in's own window.
	 *
	 * Deliberately NOT used by the two runtime-internal readers of
	 * measured_r_ns (the repaint late-weave pacer's `period - R` and
	 * `predicted_lookahead_ns`): those already treat 0 as "keep the
	 * fallback", and gating the repaint pacer on freshness would turn the
	 * app-idle stretches — where repaints are the only weaves — into
	 * "weave now". Do not "complete" this change there.
	 */
	uint64_t
	measured_weave_ns_fresh()
	{
		if (measured_r_ns == 0 || measured_r_qpc == 0) {
			return 0;
		}
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		const uint64_t age = (uint64_t)now.QuadPart - measured_r_qpc;
		return (age > freq() / 4) ? 0 : measured_r_ns;
	}

	bool
	on(const char *site)
	{
		if (enabled == CSV_UNPROBED) {
			const char *prefix = getenv("DXR_WEAVE_LATENCY_CSV");
			enabled = CSV_OFF;
			if (prefix != nullptr && prefix[0] != '\0') {
				char path[MAX_PATH];
				snprintf(path, sizeof(path), "%s.%s.csv", prefix, site);
				f = fopen(path, "a");
				if (f != nullptr) {
					fprintf(f, "H,%lld\n", (long long)freq());
					enabled = CSV_ON;
				}
			}
		}
		return enabled == CSV_ON;
	}

	//! @p predicted_display_time_ns is the value xrWaitFrame handed the app
	//! for this frame (0 if unknown); it is differenced against the frame's
	//! true scanout in after_present to expose prediction error (#867).
	void
	mark_weave(const char *site, uint64_t predicted_display_time_ns = 0, bool repaint = false)
	{
		(void)on(site);
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		qpc_weave = (uint64_t)now.QuadPart;
		pending_predicted_ns = predicted_display_time_ns;
		pending_repaint = repaint;
	}

	void
	after_present(const char *site, IDXGISwapChain *sc, struct late_weave_governor *gov = nullptr);

	/*!
	 * #206: forward-predict the weave→scanout time of a weave RECORDED NOW,
	 * from the vsync-locked vblank grid. Returns ns, or 0 when no trusted
	 * grid exists (no statistics yet, statistics stalled >500 ms, or the
	 * period unmeasured) — callers hand 0 to the DP as "unknown" and the
	 * plug-in falls back to its retrospective heuristic.
	 *
	 * The prediction is the first vblank after now + headroom, where the
	 * headroom is the measured cost of getting a weave from its record
	 * mark through submit and present into the queue (the last value from
	 * THIS weave's population — app or repaint, #1432 — clamped to
	 * [1 ms, one refresh]). A stale-but-on-grid SyncQPCTime is
	 * harmless: it only shifts the base by whole periods, and the period
	 * itself is measured, not nominal, so the grid does not drift.
	 */
	uint64_t
	predict_weave_to_scanout_ns()
	{
		// #1432: no horizon on record until one is computed below, so a
		// weave that returns 0 (kill switch, no grid) resolves to nothing.
		pending_horizon_ns = 0;
		pending_horizon_base_qpc = 0;
		// Kill switch: DXR_DP_FORWARD_HORIZON=0 returns "unknown" everywhere,
		// so the plug-in falls back to its retrospective heuristic — the
		// pre-#206 behavior, byte for byte.
		static int fh_enabled = -1;
		if (fh_enabled < 0) {
			const char *e = getenv("DXR_DP_FORWARD_HORIZON");
			fh_enabled = (e != nullptr && e[0] == '0') ? 0 : 1;
		}
		if (fh_enabled == 0) {
			return 0;
		}
		if (po_enabled == PO_UNPROBED) {
			const char *e = getenv("DXR_DP_FORWARD_HORIZON_LOOP");
			po_enabled = (e != nullptr && e[0] == '0') ? PO_OFF : PO_ON;
		}
		if (last_sync_qpc == 0 || refresh_period_qpc == 0) {
			return 0;
		}
		const uint64_t f2 = freq();
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		const uint64_t nowq = (uint64_t)now.QuadPart;
		if (nowq <= last_sync_qpc) {
			return 0; // clock weirdness — refuse rather than guess
		}
		if (nowq - last_sync_qpc > f2 / 2) {
			return 0; // statistics stalled >500 ms — grid not trusted
		}
		// #1432: headroom from THIS weave's population; fall back to the
		// other one only while ours has never been measured.
		uint64_t head = pending_repaint ? headroom_repaint_qpc : headroom_qpc;
		if (head == 0) {
			head = pending_repaint ? headroom_qpc : headroom_repaint_qpc;
		}
		const uint64_t head_min = f2 / 1000; // 1 ms
		if (head < head_min) {
			head = head_min;
		}
		if (head > refresh_period_qpc) {
			head = refresh_period_qpc;
		}
		const uint64_t ready = nowq + head;
		// First vblank strictly after `ready`.
		const uint64_t target =
		    last_sync_qpc + ((ready - last_sync_qpc) / refresh_period_qpc + 1) * refresh_period_qpc;
		uint64_t horizon_ns = (uint64_t)((double)(target - nowq) * 1000000000.0 / (double)f2);
		q_note_gap();
		const uint64_t period_ns = (uint64_t)((double)refresh_period_qpc * 1000000000.0 / (double)f2);
		// #1435: the learned whole-period pipeline offset (0 until locked).
		// ... on top of the known ones (po_known: presentation mode, queue depth).
		if (po_total() != 0) {
			horizon_ns += (uint64_t)po_total() * period_ns;
		}
		// ... and never before the vblank the present queue leaves for this frame.
		const uint64_t qb = q_bound_qpc();
		if (qb > nowq) {
			const uint64_t q_ns = (uint64_t)((double)(qb - nowq) * 1000000000.0 / (double)f2);
			if (q_ns > horizon_ns + period_ns / 2) {
				horizon_ns = q_ns;
				if (!q_logged) {
					q_logged = true;
					U_LOG_W("#206 forward horizon: present-queue bound in use (this frame is present %u, "
					        "present %u was shown at the last vblank read: %.1f ms; known from the "
					        "counters, not learned; logged once per chain; "
					        "DXR_DP_FORWARD_HORIZON_QUEUE=0 turns it off)",
					        issued_pc + 1, last_sync_pc, (double)q_ns / 1e6);
				}
			}
		}
		note_horizon(horizon_ns, period_ns);
		// #1432: remember what we told the DP, so after_present can check it
		// against the vblank this weave really lands on.
		pending_horizon_ns = horizon_ns;
		pending_horizon_base_qpc = nowq;
		if (po_enabled == PO_ON) {
			po_cov_armed++;
			po_armed_total++;
			po_epoch_close();
		}
		return horizon_ns;
	}

	/*!
	 * #1432: one resolved weave — the realised weave→scanout of a frame
	 * against the forward horizon it was handed. Aggregated into the
	 * DXR_DP_FORWARD_HORIZON_TRACE row; no-op when the trace is off.
	 */
	void
	note_horizon_outcome(int64_t err_ns, uint64_t period_ns, uint32_t sync_lag_refreshes, bool repaint)
	{
		if (hz_trace != HZ_ON || period_ns == 0) {
			return;
		}
		const uint64_t a = (uint64_t)(err_ns < 0 ? -err_ns : err_ns);
		hz_resolved++;
		hz_abs_err_sum_ns += a;
		hz_err_sum_ns += err_ns;
		if (repaint) {
			hz_rp_resolved++;
			hz_rp_abs_err_sum_ns += a;
			hz_rp_err_sum_ns += err_ns;
		}
		hz_sync_lag_sum += sync_lag_refreshes;
		// Nearest whole period, clamped into the histogram.
		const double kf = (double)err_ns / (double)period_ns;
		int k = (int)(kf >= 0.0 ? kf + 0.5 : kf - 0.5);
		if (k < -2) {
			k = -2;
		}
		if (k > 4) {
			k = 4;
		}
		hz_k_hist[k + 2]++;
	}

	//! #1339: a repaint tick the queue cap refused (comp_d3d11_target_repaint_admit).
	void
	note_repaint_refused()
	{
		if (hz_trace == HZ_ON) {
			hz_rp_refused++;
		}
	}

	/*!
	 * One throttled row per ~5 s, only under DXR_DP_FORWARD_HORIZON_TRACE=1.
	 * Never per-frame: this is on the weave path (see the logging convention
	 * in docs/reference/debug-logging.md).
	 */
	void
	note_horizon(uint64_t horizon_ns, uint64_t period_ns)
	{
		if (hz_trace == HZ_UNPROBED) {
			const char *e = getenv("DXR_DP_FORWARD_HORIZON_TRACE");
			hz_trace = (e != nullptr && e[0] != '0') ? HZ_ON : HZ_OFF;
		}
		if (hz_trace != HZ_ON || period_ns == 0) {
			return;
		}

		const uint64_t now_ns = os_monotonic_get_ns();
		if (hz_win_start_ns == 0) {
			hz_win_start_ns = now_ns;
		}
		if (pending_repaint) {
			hz_rp_n++; // armed for a repaint (mark_weave ran before predict)
		}

		// A jump of half a period or more cannot be drift — the grid quantises
		// to whole periods, so this counts boundary flips and nothing else.
		if (hz_n > 0) {
			const uint64_t d = (horizon_ns > hz_last_ns) ? (horizon_ns - hz_last_ns)
			                                             : (hz_last_ns - horizon_ns);
			if (d >= period_ns / 2) {
				hz_jumps++;
			}
		}
		hz_last_ns = horizon_ns;
		if (hz_n == 0 || horizon_ns < hz_min_ns) {
			hz_min_ns = horizon_ns;
		}
		if (horizon_ns > hz_max_ns) {
			hz_max_ns = horizon_ns;
		}
		hz_sum_ns += horizon_ns;
		hz_n++;

		if (now_ns - hz_win_start_ns < 5000000000ULL) {
			return;
		}
		const double secs = (double)(now_ns - hz_win_start_ns) / 1e9;
		// Mode of the offset histogram = the pipeline's constant; everything
		// else is a wrong slot call.
		int mode_i = 0;
		for (int i = 1; i < 7; i++) {
			if (hz_k_hist[i] > hz_k_hist[mode_i]) {
				mode_i = i;
			}
		}
		hz_wrong_slot = hz_resolved - hz_k_hist[mode_i];
		// Present gap: "n/a" when GetFrameStatistics never succeeded in the
		// window — 0..0 would read as "the ring should have joined", the
		// empty-default trap this row exists to remove.
		char gap[48];
		if (hz_gap_n == 0) {
			snprintf(gap, sizeof(gap), "n/a (no statistics)");
		} else {
			snprintf(gap, sizeof(gap), "%u..%u (mean %.1f)", hz_gap_min, hz_gap_max,
			         (double)hz_gap_sum / (double)hz_gap_n);
		}
		if (hz_resolved == 0) {
			// Nothing joined: the derived fields have no value, and printing
			// their empty defaults read as a perfect window (Arc-box leg).
			U_LOG_W("#206 horizon trace: n=%u  min %.2f  mean %.2f  max %.2f ms  "
			        "spread %.2f ms (%.2f periods)  boundary flips %u (%.1f/s)  "
			        "| NO JOIN (armed %u = app %u + repaint %u, refused %u, resolved 0)  applied %+d  "
			        "refused %d (bad %u, good %u)  present gap %s  | depth %d (%u changes)  "
			        "| mode readings direct %u composed %u  queue start %+d",
			        hz_n, (double)hz_min_ns / 1e6, (double)hz_sum_ns / (double)hz_n / 1e6,
			        (double)hz_max_ns / 1e6, (double)(hz_max_ns - hz_min_ns) / 1e6,
			        (double)(hz_max_ns - hz_min_ns) / (double)period_ns, hz_jumps, (double)hz_jumps / secs, hz_n,
			        hz_n - hz_rp_n, hz_rp_n, hz_rp_refused, po_applied, (int)po_refused, po_bad_verdicts,
			        po_good_verdicts, gap,
			        hz_depth, hz_depth_changes, hz_rd_direct, hz_rd_composed, q_start);
		} else {
			// #1339: the same numbers split by weave kind (app = total - repaint).
			const uint32_t app_res = hz_resolved - hz_rp_resolved;
			const uint32_t app_n = hz_n - hz_rp_n;
			const double app_abs =
			    app_res ? (double)(hz_abs_err_sum_ns - hz_rp_abs_err_sum_ns) / (double)app_res / 1e6 : 0.0;
			const double app_bias =
			    app_res ? (double)(hz_err_sum_ns - hz_rp_err_sum_ns) / (double)app_res / 1e6 : 0.0;
			const double rp_abs = hz_rp_resolved ? (double)hz_rp_abs_err_sum_ns / (double)hz_rp_resolved / 1e6 : 0.0;
			const double rp_bias = hz_rp_resolved ? (double)hz_rp_err_sum_ns / (double)hz_rp_resolved / 1e6 : 0.0;
			U_LOG_W(
			    "#206 horizon trace: n=%u  min %.2f  mean %.2f  max %.2f ms  "
			    "spread %.2f ms (%.2f periods)  boundary flips %u (%.1f/s)  "
			    "| join %u/%u (%.0f%%)  residual %+d periods  applied %+d (mode term %+d)  refused %d (bad %u, good %u)  "
			    "wrong-slot %u (%.1f%%)  mean |err| %.2f ms  bias %+.2f ms  sync-flip lag %.2f refr  "
			    "| by kind: app %u/%u |err| %.2f bias %+.2f ms  repaint %u/%u |err| %.2f bias %+.2f ms  "
			    "(refused %u)  "
			    "| present gap %s  | depth %d (%u changes)  "
			    "| mode readings direct %u composed %u  queue start %+d",
			    hz_n, (double)hz_min_ns / 1e6, (double)hz_sum_ns / (double)hz_n / 1e6, (double)hz_max_ns / 1e6,
			    (double)(hz_max_ns - hz_min_ns) / 1e6, (double)(hz_max_ns - hz_min_ns) / (double)period_ns,
			    hz_jumps, (double)hz_jumps / secs, hz_resolved, hz_n, 100.0 * (double)hz_resolved / (double)hz_n,
			    mode_i - 2, po_applied, po_mode, (int)po_refused, po_bad_verdicts, po_good_verdicts, hz_wrong_slot,
			    100.0 * (double)hz_wrong_slot / (double)hz_resolved,
			    (double)hz_abs_err_sum_ns / (double)hz_resolved / 1e6, (double)hz_err_sum_ns / (double)hz_resolved / 1e6,
			    (double)hz_sync_lag_sum / (double)hz_resolved, app_res, app_n, app_abs, app_bias, hz_rp_resolved,
			    hz_rp_n, rp_abs, rp_bias, hz_rp_refused, gap, hz_depth, hz_depth_changes,
			    hz_rd_direct, hz_rd_composed, q_start);
		}
		hz_depth_changes = 0;
		hz_rd_direct = 0;
		hz_rd_composed = 0;
		hz_gap_min = 0;
		hz_gap_max = 0;
		hz_gap_sum = 0;
		hz_gap_n = 0;

		hz_win_start_ns = now_ns;
		hz_min_ns = 0;
		hz_max_ns = 0;
		hz_sum_ns = 0;
		hz_n = 0;
		hz_jumps = 0;
		hz_resolved = 0;
		hz_wrong_slot = 0;
		hz_abs_err_sum_ns = 0;
		hz_err_sum_ns = 0;
		hz_sync_lag_sum = 0;
		hz_rp_n = 0;
		hz_rp_resolved = 0;
		hz_rp_refused = 0;
		hz_rp_abs_err_sum_ns = 0;
		hz_rp_err_sum_ns = 0;
		for (int i = 0; i < 7; i++) {
			hz_k_hist[i] = 0;
		}
	}

	/*!
	 * Close the CSV, if one was opened, and re-arm the probe.
	 *
	 * A file-scope log lives for the process and never needed this. #918 PR 6
	 * gave the service one log PER PRESENTER CHAIN, and a chain belongs to a
	 * client — so with `DXR_WEAVE_LATENCY_CSV` set, a session that connects and
	 * disconnects clients would leak one `FILE *` per client without it.
	 */
	void
	close()
	{
		if (f != nullptr) {
			fclose(f);
			f = nullptr;
		}
		enabled = CSV_UNPROBED;
		po_gate_reset();
	}
};

/*!
 * Late-weave latency governor (#850).
 *
 * maxFrameLatency=1 removes all CPU/GPU frame overlap. That is the point on a
 * pipeline with headroom (R collapses to one refresh) — but on a pipeline that
 * cannot make rate it serializes the whole frame: measured −63% fps for ~4 ms
 * of R p50 on a saturated app, with no p95 win. Two escapes:
 *
 *  - DXR_LATE_WEAVE_MAX_LATENCY=N (1..LATE_WEAVE_MAX_DEPTH, default 1) forces
 *    a fixed queue depth. N>1 restores N−1 frames of overlap at the cost of
 *    (N−1) refresh intervals of extra weave-time eye-prediction horizon.
 *  - Saturation auto-backoff (default ON; DXR_LATE_WEAVE_AUTOBACKOFF=0
 *    disables; only active at the default depth 1): when the paced frame
 *    interval persistently exceeds what the current depth can absorb, the
 *    governor jumps straight to the depth the pipeline actually needs. Once
 *    it holds rate again it steps back down one level at a time — with a
 *    dwell that doubles on every failed probe, so a persistently saturated
 *    app converges instead of oscillating.
 *
 * Refresh-rate scaling (the reason the depth is computed, not fixed): the
 * frames of queue needed to keep a pipeline full is ceil(render_interval /
 * display_period), which grows as the panel gets faster. A 16 ms app needs
 * 1 frame at 60 Hz, ~3 at 165 Hz, ~4 at 240 Hz. A fixed 1→2 backoff is a
 * 60 Hz-shaped rule and leaves a high-refresh panel starved.
 *
 * The caller owns applying transitions (SetMaximumFrameLatency + one-shot
 * WARN — silent backoff would make gate numbers non-reproducible) and relaxes
 * its scanout pacer by (effective−1) presents.
 */
//! Queue-depth ceiling: covers a 16 ms frame on a 240 Hz panel (ceil(16/4.17)).
#define LATE_WEAVE_MAX_DEPTH 4

/*!
 * #2564: frame-latency tokens a waitable chain holds beyond its current depth.
 *
 * Raising SetMaximumFrameLatency hands the waitable semaphore the extra
 * tokens; LOWERING it takes none back. Left alone, every governor decrease
 * leaves a permanent surplus: the stage-1 wait returns a frame early forever,
 * the presenter runs a frame ahead and Present() blocks a whole refresh
 * instead of the waitable, so the weave samples the eye a frame early.
 * Measured on the D3D11 tier: mark->present-return 1.7 -> 15.6 ms,
 * permanently, after one 2 -> 1 decrease. Route every SetMaximumFrameLatency
 * through @ref apply and call @ref pay before each blocking stage-1 wait.
 * One per chain; the owner serialises the calls (all sites are one thread).
 */
struct late_weave_token_ledger
{
	int applied = 0;   //!< max latency last applied (0 = none yet)
	uint32_t debt = 0; //!< surplus tokens still to take back
	bool logged = false;

	void
	reset()
	{
		applied = 0;
		debt = 0;
	}

	//! Apply @p lat to the chain and account the semaphore change.
	void
	apply(IDXGISwapChain2 *sc2, int lat)
	{
		sc2->SetMaximumFrameLatency((UINT)lat);
		if (applied > 0 && lat < applied) {
			debt += (uint32_t)(applied - lat);
		} else if (applied > 0 && lat > applied) {
			// A raise is paid in tokens by DXGI, which offsets anything owed.
			const uint32_t up = (uint32_t)(lat - applied);
			debt = (debt > up) ? debt - up : 0;
		}
		applied = lat;
	}

	/*!
	 * Take back owed tokens without blocking: a token only appears as a
	 * present retires, so the debt is settled over the next few frames,
	 * never by a stall. Returns how many were taken.
	 */
	uint32_t
	pay(HANDLE waitable, const char *site)
	{
		uint32_t paid = 0;
		while (debt > 0 && waitable != nullptr && WaitForSingleObjectEx(waitable, 0, FALSE) == WAIT_OBJECT_0) {
			debt--;
			paid++;
		}
		if (paid > 0 && !logged) {
			logged = true;
			U_LOG_W("Late-weave (%s): drained %u surplus waitable token(s) left by a governor depth "
			        "decrease (#2564; logged once)",
			        site, paid);
		}
		return paid;
	}
};

/*!
 * #2564: may the stage-2 scanout wait run on this chain right now?
 *
 * Stage 2 waits until the previous present is ON THE GLASS, then lets the
 * next frame weave. That only works when the chain scans out directly (DXGI
 * presentation mode OVERLAY / independent flip): the present then makes the
 * next vblank. When DWM composes the chain (any ordinary window), DWM picks
 * presents up AT the vblank, so a present made just after scanout always
 * misses it and lands two vblanks out. Measured on the 8K Leia box
 * (cube_handle_d3d11_win, windowed): depth 1 with stage 2 ran at exactly
 * 30 fps, the governor backed off to 2 and stuttered on every return probe,
 * and resize drags timed stage 2 out; each change moved weave->scanout by a
 * whole refresh, and the eye predictor aimed a refresh off until it
 * re-learnt: the visible 3D stutter. With stage 2 off on that chain depth 1
 * held 60 fps at a constant 33 ms weave->scanout, through drags.
 *
 * ON only once GetFrameStatisticsMedia reports direct scanout for 30
 * consecutive frames with PresentCount advancing (the very first reading,
 * before any composed present, came back "independent flip"); one COMPOSED
 * (or COMPOSITION_FAILURE) reading turns it OFF at once; OFF while unknown.
 * Probed every frame until settled, then once a second (the mode follows the
 * window). DXR_LATE_WEAVE_SCANOUT_WAIT=0 forces it off, =1 on.
 */
struct late_weave_stage2_gate
{
	int composed = -1; //!< -1 unknown, 0 direct scanout, 1 composed by DWM
	uint64_t probe_qpc = 0;
	uint32_t direct_streak = 0;
	UINT last_pc = 0;
	uint32_t unknown_probes = 0; //!< probes with no usable answer (diagnostic)
	bool unknown_logged = false;

	void
	reset()
	{
		unknown_probes = 0;
		composed = -1;
		probe_qpc = 0;
		direct_streak = 0;
		last_pc = 0;
	}

	static int
	override_mode()
	{
		static int mode = -1; // 0 force off, 1 force on, 2 auto
		if (mode < 0) {
			const char *e = getenv("DXR_LATE_WEAVE_SCANOUT_WAIT");
			mode = (e != nullptr && e[0] == '0') ? 0 : (e != nullptr && e[0] == '1') ? 1 : 2;
			if (mode != 2) {
				U_LOG_W("Late-weave: stage-2 scanout wait forced %s (DXR_LATE_WEAVE_SCANOUT_WAIT)",
				        mode == 1 ? "ON" : "OFF");
			}
		}
		return mode;
	}

	bool
	allowed(IDXGISwapChain *sc, const char *site)
	{
		const int ov = override_mode();
		if (ov != 2) {
			return ov == 1;
		}
		if (sc == nullptr) {
			return false;
		}
		LARGE_INTEGER now_li, f_li;
		QueryPerformanceCounter(&now_li);
		QueryPerformanceFrequency(&f_li);
		const uint64_t now = (uint64_t)now_li.QuadPart;
		const bool settling = composed < 0 || (direct_streak > 0 && composed != 0);
		if (!settling && probe_qpc != 0 && now - probe_qpc < (uint64_t)f_li.QuadPart) {
			return composed == 0;
		}
		probe_qpc = now;
		IDXGISwapChainMedia *media = nullptr;
		const HRESULT qhr = sc->QueryInterface(__uuidof(IDXGISwapChainMedia), reinterpret_cast<void **>(&media));
		if (FAILED(qhr)) {
			if (composed < 0 && ++unknown_probes == 300 && !unknown_logged) {
				unknown_logged = true;
				U_LOG_W("Late-weave (%s): chain has no IDXGISwapChainMedia (hr=0x%08x), presentation mode "
				        "unknown -- stage-2 scanout wait stays OFF (#2564; DXR_LATE_WEAVE_SCANOUT_WAIT=1 "
				        "forces it)",
				        site, (unsigned)qhr);
			}
			return composed == 0;
		}
		DXGI_FRAME_STATISTICS_MEDIA st = {};
		const HRESULT mhr = media->GetFrameStatisticsMedia(&st);
		if (composed < 0 && (FAILED(mhr) || st.PresentCount == 0) && ++unknown_probes == 300 &&
		    !unknown_logged) {
			unknown_logged = true;
			U_LOG_W("Late-weave (%s): presentation mode still unknown after %u frames "
			        "(GetFrameStatisticsMedia hr=0x%08x PresentCount=%u) -- stage-2 scanout wait stays OFF "
			        "(#2564; DXR_LATE_WEAVE_SCANOUT_WAIT=1 forces it)",
			        site, unknown_probes, (unsigned)mhr, st.PresentCount);
		}
		if (SUCCEEDED(mhr) && st.PresentCount != 0) {
			const bool direct = st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_OVERLAY ||
			                    st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_NONE;
			int verdict = composed;
			if (!direct) {
				direct_streak = 0;
				verdict = 1;
			} else if (st.PresentCount != last_pc && ++direct_streak >= 30) {
				verdict = 0;
			}
			last_pc = st.PresentCount;
			if (verdict >= 0 && verdict != composed) {
				U_LOG_W("Late-weave (%s): chain presentation mode %s -> stage-2 scanout wait %s (#2564)", site,
				        verdict == 1 ? "COMPOSED (DWM)"
				                     : (st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_OVERLAY
				                            ? "OVERLAY"
				                            : "independent flip"),
				        verdict == 1 ? "OFF" : "ON");
				composed = verdict;
			}
		}
		media->Release();
		return composed == 0;
	}
};

struct late_weave_governor
{
	int base = -1;         // DXR_LATE_WEAVE_MAX_LATENCY, probed once (1..MAX)
	int auto_backoff = -1; // DXR_LATE_WEAVE_AUTOBACKOFF, default 1
	//! #1339: last repaint present (QPC), stamped by the target's repaint mark.
	//! While repaints are flowing the governor holds the initialised depth and
	//! walks any escalation back: the extra queue levels a saturated app earns
	//! are exactly what repaints then fill, and on an arm the join cannot see
	//! that is latency the eye predictor never learns. Measured (fill arm,
	//! forced repaints): the queue cap held at depth 1-2 (~200 refusals per
	//! 5 s, gap ~3.5) until the app's interval under repaint load read as
	//! saturation, the governor went to 3, and the queue ran 3 deep again.
	uint64_t last_repaint_qpc = 0;
	int repaint_hold = -1; // DXR_LATE_WEAVE_REPAINT_HOLD, default 1
	bool repaint_hold_logged = false;

	void
	note_repaint(uint64_t now_qpc)
	{
		last_repaint_qpc = now_qpc;
	}
	int effective = 1;
	bool paced_logged = false; // #1339 one-shot

	// Saturation signal: EMA of weave-mark→weave-mark wall time, judged
	// against the display period derived from DXGI frame statistics.
	uint64_t last_mark_qpc = 0;
	double interval_ema_ns = 0.0;
	//! #867: wait_frame-return → weave span (app render + pacer wait). This
	//! is the app-side half of the lookahead, measured rather than inferred
	//! from the frame interval — the interval also contains post-weave work,
	//! and using it whole over-predicted by ~9 ms on a saturated app.
	uint64_t wait_frame_qpc = 0;
	double wait_to_weave_ema_ns = 0.0;
	double period_ns = 0.0;
	uint64_t last_sync_qpc = 0;
	UINT last_sync_refresh = 0;

	int over_frames = 0;
	int calm_frames = 0;
	// Slip-rate signal: the cost EMA only sees serialized frame cost, but a
	// pipeline can drop frames purely from GPU-completion jitter (shared-queue
	// iGPU: the weave lands behind the app's own render and misses DWM
	// pickup) while the EMA sits far under the starvation threshold —
	// measured: 11% of frames at 2 vsyncs with EMA 18.5 ms vs a 43 ms
	// threshold. A vsync-doubled frame is dt > ~1.55x period; escalate when
	// they exceed ~8% of a 120-mark window. An extra banked token is
	// latency-free at a met frame rate (presents are still picked up at the
	// next tick) — it only absorbs the jitter.
	int slip_marks = 0;
	int slip_count = 0;
	//! #2402: the first 120-mark window after the chain comes up is start-up
	//! (first weave, DP bind, hub stage A) and routinely holds the ~10 slipped
	//! marks the rule needs, so it escalated 3 of 33 otherwise identical
	//! runs to depth 2 for a whole probe dwell. Judge from the second window.
	bool slip_warmup = true;
	// Adaptive tick-align (the composed-chain freshness stage): aligning the
	// weave to the compositor tick buys a constant prediction phase, but it
	// also serializes each frame's whole GPU chain into exactly one period —
	// on a contended iGPU that alone dropped ~7-8% of frames at EVERY depth
	// (depth absorbs cost jitter, not the align's hard deadline). A dropped
	// frame holds a STALE weave on glass for a whole extra period — the
	// exact artifact late-weave exists to prevent — so when escalation has
	// run out (slip-heavy window at MAX depth) the align yields for a dwell
	// instead. Healthy machines keep the constant phase permanently.
	// Hold dwell doubles when a hold re-triggers shortly after expiring
	// (chronic contention converges to align-off ≈ free-run throughput;
	// transient contention recovers the constant phase after one dwell).
	uint64_t align_hold_until_qpc = 0;
	uint64_t align_hold_clear_qpc = 0;
	uint64_t align_hold_ns = 10ull * 1000000000ull; // 10 s, x2 on re-trigger, cap 5 min
	uint64_t backoff_qpc = 0;
	uint64_t last_probe_qpc = 0;
	uint64_t probe_dwell_ns = 30ull * 1000000000ull; // ×2 per failed probe, cap 5 min

	/*!
	 * #1432 follow-up — depth flapping made observable, and capped.
	 *
	 * The targets log the FIRST backoff and the FIRST return only, so a
	 * "cleared, probing return -> max latency 3" line (seen on the avatar)
	 * means depth had silently climbed to 4 first. Every change is now
	 * logged here, throttled to one WARN per 2 s with a suppressed count,
	 * and counted for the horizon trace row.
	 *
	 * The flap itself: slip-rate escalation adds a level per 120-mark window
	 * with >= 8% vsync-doubled frames, up to MAX, with no reference to what
	 * the frame cost needs; the return probe steps down after 300 calm frames
	 * once the probe dwell has passed; on a GPU-bound app at ~47 fps the two
	 * fight — up one per 2 s, down one per 5 s, dwell doubling to 5 min —
	 * and every step moves the pipeline offset the eye predictor is
	 * extrapolating over by a whole period. Measured on the 3DLuma avatar on
	 * the iGPU: `applied` swinging +1/+2/+3 within one 60 s leg.
	 *
	 * Policy (DXR_LATE_WEAVE_SLIP_CAP=0 restores the old behaviour for A/B):
	 *  - slip escalation is capped at needed_depth() + 1 — the one extra
	 *    banked token the field comment above credits it with; beyond that
	 *    the align yields, as it already does at MAX;
	 *  - the return probe needs THREE consecutive clean slip windows (6 s at
	 *    60 marks/s), not one — slip is bursty on a ~50 fps app, and a probe
	 *    fired on a single clean window re-escalated within 2-20 s in every
	 *    measured leg;
	 *  - a slip escalation within TWO dwells of a return probe is a FAILED
	 *    probe and doubles the probe dwell (30 -> 60 -> 120 -> 300 s). The
	 *    starvation path has the same rule at 5 s; the slip path's window
	 *    scales with the dwell because the measured cycle re-escalated
	 *    ~55 s after each probe (one dwell + 300 calm frames) — a fixed
	 *    30 s never caught it and the cycle ran forever (#1443). The dwell
	 *    never decays, so a genuinely new load arriving inside the window
	 *    is also counted as a failure; accepted.
	 *
	 * Two things the cap must NOT do (review of #1441): surrender the
	 * composed-chain tick-align — that yield is keyed on LATE_WEAVE_MAX_DEPTH,
	 * not on the cap, so a need-capped depth keeps its constant phase; and
	 * pin the depth — a probe is still allowed when the depth exceeds what
	 * the frame cost needs, even if the slip rate never goes quiet, so the
	 * dwell doubling (not a ratchet) is what converges a chronic slipper.
	 */
	int slip_cap_enabled = -1;      // DXR_LATE_WEAVE_SLIP_CAP, default 1
	//! DXR_LATE_WEAVE_SLIP_ESCALATION, default 1; 0 = jitter slips buy no queue
	//! level. Measured on the Leia panel (mirror takes, 2026-12-11): a few slow
	//! frames at the start of a take put the chain at depth 2 for 60 s; the lens was
	//! unharmed (the horizon followed) but every xrLocateViews then asked the eye
	//! predictor for 48 ms ahead and not 32. Off costs frame rate in an app that
	//! truly misses frames, so it stays opt-in until that was judged by eye. The
	//! starvation path (an app whose frame cost needs the depth) is the same in both.
	int slip_escalation = -1;
	int clean_windows = 0;          // consecutive slip windows below the threshold
	uint32_t depth_changes = 0;
	uint32_t depth_changes_suppressed = 0;
	uint64_t depth_log_qpc = 0;

	void
	log_change(uint64_t now, uint64_t freq_hz, int from, const char *reason)
	{
		depth_changes++;
		if (depth_log_qpc != 0 && (double)(now - depth_log_qpc) < 2.0 * (double)freq_hz) {
			depth_changes_suppressed++;
			return;
		}
		U_LOG_W("Late-weave governor: depth %d -> %d (%s; interval %.1f ms, period %.1f ms, need %d, "
		        "probe dwell %llu s; change #%u, %u suppressed since last line)",
		        from, effective, reason, interval_ema_ns / 1e6, period_ns / 1e6, needed_depth(),
		        (unsigned long long)(probe_dwell_ns / 1000000000ull), depth_changes, depth_changes_suppressed);
		depth_changes_suppressed = 0;
		depth_log_qpc = now;
	}

	int
	base_latency()
	{
		if (base < 0) {
			const char *e = getenv("DXR_LATE_WEAVE_MAX_LATENCY");
			int v = (e != nullptr && e[0] != '\0') ? atoi(e) : 1;
			base = v < 1 ? 1 : (v > LATE_WEAVE_MAX_DEPTH ? LATE_WEAVE_MAX_DEPTH : v);
			const char *a = getenv("DXR_LATE_WEAVE_AUTOBACKOFF");
			auto_backoff = (a != nullptr && a[0] == '0') ? 0 : 1;
			const char *sc = getenv("DXR_LATE_WEAVE_SLIP_CAP");
			slip_cap_enabled = (sc != nullptr && sc[0] == '0') ? 0 : 1;
			const char *se = getenv("DXR_LATE_WEAVE_SLIP_ESCALATION");
			slip_escalation = (se != nullptr && se[0] == '0') ? 0 : 1;
			effective = base;
		}
		return base;
	}

	//! #3118: the chain moved to another output; its SyncRefreshCount is
	//! not this one's. The period keeps adapting from the new statistics.
	void
	grid_forget()
	{
		last_sync_qpc = 0;
		last_sync_refresh = 0;
	}

	void
	on_stats(const DXGI_FRAME_STATISTICS &stats, uint64_t freq_hz)
	{
		const uint64_t sync_qpc = (uint64_t)stats.SyncQPCTime.QuadPart;
		if (last_sync_qpc != 0 && sync_qpc > last_sync_qpc &&
		    stats.SyncRefreshCount > last_sync_refresh) {
			const double per = (double)(sync_qpc - last_sync_qpc) * 1000000000.0 /
			                   (double)freq_hz /
			                   (double)(stats.SyncRefreshCount - last_sync_refresh);
			// 1000 Hz .. 10 Hz sanity window. The old 4 ms floor sat
			// right on a 240 Hz panel's period (4.17 ms), so any jitter
			// rejected every sample, left period_ns at 0 and silently
			// disabled the governor on exactly the displays that need it.
			if (per > 1e6 && per < 1e8) {
				period_ns = (period_ns == 0.0) ? per : period_ns * 0.9 + per * 0.1;
			}
		}
		last_sync_qpc = sync_qpc;
		last_sync_refresh = stats.SyncRefreshCount;
	}

	//! Headroom a level of queue is credited with. A depth of N absorbs N
	//! periods of work, and we only add a level once the frame overruns that
	//! by 30% — the same margin at every level, so deeper queues need
	//! proportionally more overrun to justify the refresh of extra latency
	//! they cost. Measured on a saturated Unity app at 60 Hz: forcing the
	//! extra level a plain ceil() asked for bought +3 fps and cost +14 ms of
	//! R p95, which is the wrong trade on a 3D display. The governor exists
	//! to escape pathological serialization, not to chase peak fps.
	static constexpr double kLevelHeadroom = 1.30;

	//! #867: app-visible wait_frame→scanout lookahead from this governor's
	//! measured frame interval plus the caller's measured weave→scanout
	//! residual. 0 when unmeasured (caller keeps its fallback).
	uint64_t
	predicted_lookahead_ns(uint64_t measured_r_ns) const
	{
		return late_weave_lookahead_ns(wait_to_weave_ema_ns, measured_r_ns, period_ns);
	}

	//! Call when xrWaitFrame returns, so the span to this frame's weave can
	//! be measured.
	void
	on_wait_frame()
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		wait_frame_qpc = (uint64_t)now.QuadPart;
	}

	//! Frames of queue this pipeline needs at the current panel period —
	//! the smallest N whose absorbed budget (N × period × headroom) covers
	//! the frame. Clamped; 0 when unknown.
	int
	needed_depth() const
	{
		if (period_ns <= 0.0 || interval_ema_ns <= 0.0) {
			return 0;
		}
		const double budget = period_ns * kLevelHeadroom;
		int n = (int)((interval_ema_ns + budget - 1.0) / budget);
		if (n < 1) {
			n = 1;
		}
		return n > LATE_WEAVE_MAX_DEPTH ? LATE_WEAVE_MAX_DEPTH : n;
	}

	//! Call once per paced frame (end of the weave-mark pacer). Returns +1 when
	//! the depth rose, −1 when it fell, 0 otherwise; the caller applies
	//! SetMaximumFrameLatency and reads `effective`.
	/*!
	 * The waitable wait TIMED OUT (DWM stopped picking up presents —
	 * occluded/minimized window, not saturation). A ~100 ms timeout sits
	 * BELOW the 250 ms pause threshold in on_mark, so without this the EMA
	 * reads occlusion as a saturated pipeline, backs off to max depth, and
	 * probe-dwell doubling pins it there for minutes after restore. Treat
	 * it exactly like the pause: reset the signal, contribute nothing.
	 */
	/*!
	 * #2564: the window is being resized. A resize drag runs the app inside
	 * the window manager's modal size loop: frames arrive in bursts with
	 * 40-130 ms gaps, under the 250 ms pause rule in on_mark, so they read
	 * as saturation and vsync slips. Measured on cube_handle_d3d11_win: one
	 * drag escalated 2 -> 3 (slip-rate), the return probe then "failed" and
	 * doubled the dwell 30 -> 300 s, and the session sat at depth 3 (weave to
	 * scanout 31 -> 48 ms) for minutes after the drag ended. The 3D stuttered
	 * for as long as it stayed there.
	 *
	 * None of that is pipeline load, so hold: reset the signal now and
	 * contribute nothing to it (no escalation, no probe, no dwell change)
	 * until @ref kResizeHoldNs after the LAST resize. Call on every swapchain
	 * resize; a drag renews the hold on each step.
	 */
	static constexpr double kResizeHoldNs = 500e6;
	uint64_t resize_hold_until_qpc = 0;
	bool resize_hold_logged = false;

	//! #2564: is a resize hold in force right now? The target also skips its
	//! stage-2 scanout wait while it is: ResizeBuffers makes the chain's
	//! frame statistics disjoint, so that wait can only run to its bound.
	bool
	in_resize_hold() const
	{
		if (resize_hold_until_qpc == 0) {
			return false;
		}
		LARGE_INTEGER now_li;
		QueryPerformanceCounter(&now_li);
		return (uint64_t)now_li.QuadPart < resize_hold_until_qpc;
	}

	void
	on_resize(uint64_t freq_hz)
	{
		LARGE_INTEGER now_li;
		QueryPerformanceCounter(&now_li);
		resize_hold_until_qpc =
		    (uint64_t)now_li.QuadPart + (uint64_t)(kResizeHoldNs * (double)freq_hz / 1e9);
		on_wait_timeout();
		if (!resize_hold_logged) {
			resize_hold_logged = true;
			U_LOG_W("Late-weave governor: window resize -- depth %d held while resizing and %.0f ms "
			        "after; a drag's frame cadence is not a saturation signal (#2564; logged once)",
			        effective, kResizeHoldNs / 1e6);
		}
	}

	void
	on_wait_timeout()
	{
		last_mark_qpc = 0;
		interval_ema_ns = 0.0;
		over_frames = 0;
		calm_frames = 0;
		slip_marks = 0;
		slip_count = 0;
		clean_windows = 0;
	}

	//! May the composed-chain tick-align run this frame? (See
	//! align_hold_until_qpc — false while yielded after slip-heavy windows
	//! at MAX depth.)
	bool
	align_ok()
	{
		if (align_hold_until_qpc == 0) {
			return true;
		}
		LARGE_INTEGER now_li;
		QueryPerformanceCounter(&now_li);
		if ((uint64_t)now_li.QuadPart >= align_hold_until_qpc) {
			align_hold_clear_qpc = align_hold_until_qpc;
			align_hold_until_qpc = 0;
			return true;
		}
		return false;
	}

	int
	on_mark(uint64_t freq_hz)
	{
		(void)base_latency();
		LARGE_INTEGER now_li;
		QueryPerformanceCounter(&now_li);
		const uint64_t now = (uint64_t)now_li.QuadPart;

		// #2564: inside a resize hold the cadence says nothing about load.
		if (resize_hold_until_qpc != 0) {
			if (now < resize_hold_until_qpc) {
				on_wait_timeout();
				wait_frame_qpc = 0;
				return 0;
			}
			resize_hold_until_qpc = 0;
		}

		double dt_ns = 0.0;
		if (last_mark_qpc != 0 && now > last_mark_qpc) {
			dt_ns = (double)(now - last_mark_qpc) * 1000000000.0 / (double)freq_hz;
			// A pause (drag modal loop, occlusion, debugger) is not
			// saturation — reset the signal instead of poisoning it.
			if (dt_ns > 250e6) {
				interval_ema_ns = 0.0;
				over_frames = 0;
				calm_frames = 0;
				slip_marks = 0;
				slip_count = 0;
				clean_windows = 0;
				dt_ns = 0.0;
			}
		}
		// #867: wait_frame → weave, the app-side span of the lookahead.
		if (wait_frame_qpc != 0 && now > wait_frame_qpc) {
			const double phi_ns =
			    (double)(now - wait_frame_qpc) * 1000000000.0 / (double)freq_hz;
			if (phi_ns < 250e6) {
				wait_to_weave_ema_ns = (wait_to_weave_ema_ns == 0.0)
				                           ? phi_ns
				                           : wait_to_weave_ema_ns * 0.9 + phi_ns * 0.1;
			}
			wait_frame_qpc = 0;
		}
		last_mark_qpc = now;
		if (dt_ns > 0.0) {
			interval_ema_ns =
			    (interval_ema_ns == 0.0) ? dt_ns : interval_ema_ns * 0.9 + dt_ns * 0.1;
		}

		/*
		 * #1339: a PACED app is not a saturated one. Under DXR_APP_FRAME_DIVISOR=D
		 * the runtime itself holds the app to every Dth vblank, so the app-mark
		 * interval this governor measures reads ~D periods BY DESIGN -- and the
		 * saturation test below cannot tell that from a pipeline that cannot make
		 * rate. Measured: at D=3 it escalated to max latency 3 within 4 s on every
		 * run, putting three refreshes between every weave (repaints included) and
		 * the glass; a blind eyeball preferred depth 1 twice ("very good" vs "not
		 * as good"), with the fill unchanged. Under the partition the pipeline that
		 * reaches the panel is the weave loop, which is at display rate; extra
		 * queue depth there buys no throughput and costs only motion-to-photon.
		 * Hold the initialised depth (base, normally 1) for the app's life.
		 * #1442: `paced` is the partition's OUTCOME (engaged vs refused), not
		 * the env var. There is still no unwind path: every tier that has a
		 * governor gates the partition create-once (split_active / reroute /
		 * split set at compositor create), so the outcome cannot flip mid-life
		 * on those tiers; if a dynamically-gated tier ever grows a governor,
		 * an ENGAGED->REFUSED flip would leave `effective` wherever it stood.
		 * An explicit DXR_LATE_WEAVE_MAX_LATENCY still wins (base != 1 above).
		 *
		 * SCOPE: this bites IN-PROCESS only. u_app_partition_divisor() is a
		 * process-local getenv, and the partition is not wired into the IPC path
		 * (u_app_partition.h: "deliberately NOT wired into the IPC/service path
		 * yet"), so in the service's copy of this governor `paced` reads the
		 * SERVICE's env, never a client's -- a no-op there, not a hold. The
		 * service-side behaviour arrives when the divisor becomes a per-client
		 * property sampled at weave-present (step 2 of #1339). Foot-gun: setting
		 * DXR_APP_FRAME_DIVISOR in the service's own environment would pin the
		 * workspace governor to depth 1 for EVERY client.
		 */
		/* #1442: the OUTCOME, not the env var — on a tier where the partition
		 * refused there is no grid and the app is not paced; holding the depth
		 * there disabled the governor with a WARN saying the opposite. */
		const bool paced = u_app_partition_state() == U_APP_PARTITION_ENGAGED;
		/* Only claim the hold when the partition is the REASON for it. With an
		 * explicit DXR_LATE_WEAVE_MAX_LATENCY (base != 1) or AUTOBACKOFF=0 the
		 * governor is off regardless, and attributing that depth to the partition
		 * makes the WARN a lying witness for the one A/B this code invites
		 * (pin 3 with the env var vs. the held 1). Reported by leaiss on #1342. */
		if (paced && base == 1 && auto_backoff == 1 && !paced_logged) {
			paced_logged = true;
			U_LOG_W("Late-weave: app is PACED by the frame partition (divisor %u) -- "
			        "governor held at max latency %d; the app-mark interval is not a "
			        "saturation signal here (#1339)",
			        u_app_partition_divisor(), effective);
		}
		if (paced || base != 1 || auto_backoff != 1 || period_ns <= 0.0 || interval_ema_ns <= 0.0) {
			return 0;
		}
		// #1339: repaints flowing (one in the last second) -> hold at base
		// and walk any escalation back one level per mark. The repaint loop
		// only runs when the app misses vblanks, so this cannot starve a
		// pipeline that is making rate; a saturated app that ALSO repaints
		// gets latency-first, which is the blind-eyeball verdict on #1339
		// (depth 1 "very good" vs escalated "not as good", fill unchanged).
		if (repaint_hold < 0) {
			const char *e = getenv("DXR_LATE_WEAVE_REPAINT_HOLD");
			repaint_hold = (e != nullptr && e[0] == '0') ? 0 : 1;
		}
		const bool repainting = repaint_hold == 1 && last_repaint_qpc != 0 && now > last_repaint_qpc &&
		                        (double)(now - last_repaint_qpc) < 1.0 * (double)freq_hz;
		if (repainting) {
			if (!repaint_hold_logged) {
				repaint_hold_logged = true;
				U_LOG_W("Late-weave: repaints are flowing -- governor holds max latency %d; the queue "
				        "levels a saturated app earns are what repaints fill, and that depth is latency "
				        "the eye predictor cannot see on a blind arm (#1339; "
				        "DXR_LATE_WEAVE_REPAINT_HOLD=0 disables)",
				        base);
			}
			if (effective > base) {
				const int from = effective;
				effective--;
				over_frames = 0;
				calm_frames = 0;
				backoff_qpc = now;
				log_change(now, freq_hz, from, "repaints flowing (#1339)");
				return -1;
			}
			return 0;
		}

		// Slip-rate escalation (see the field comment): jitter-dropped
		// frames the cost EMA cannot see. Judged per 120-mark window so a
		// single hiccup never escalates.
		if (dt_ns > 0.0) {
			slip_marks++;
			if (dt_ns > period_ns * 1.55) {
				slip_count++;
			}
			if (slip_marks >= 120) {
				// #2402: the start-up window is judged as neither — not an
				// escalation, not a clean window for the return probe.
				const bool judged = !slip_warmup;
				const bool slipping = judged && slip_escalation == 1 && slip_count >= 10; // ~8%
				slip_warmup = false;
				slip_marks = 0;
				slip_count = 0;
				if (judged) {
					clean_windows = slipping ? 0 : clean_windows + 1;
				}
				if (slipping) {
					// Cap: one banked token above what the frame cost needs.
					int cap = LATE_WEAVE_MAX_DEPTH;
					if (slip_cap_enabled == 1) {
						const int need = needed_depth();
						cap = (need > 0 ? need : 1) + 1;
						if (cap > LATE_WEAVE_MAX_DEPTH) {
							cap = LATE_WEAVE_MAX_DEPTH;
						}
					}
					if (effective < cap) {
						// Re-escalating after a return probe = the probe
						// failed -> double the next dwell (the starvation
						// path below has always done this, at 5 s). Window =
						// two dwells: measured, the 2<->3 cycle re-escalated
						// ~55 s after each probe (dwell 30 s + 300 calm
						// frames), which a 30 s window never caught, so the
						// dwell never grew and the cycle ran forever (#1443).
						if (slip_cap_enabled == 1 && last_probe_qpc != 0 &&
						    (double)(now - last_probe_qpc) <
						        2.0 * ((double)probe_dwell_ns / 1e9) * (double)freq_hz) {
							probe_dwell_ns = probe_dwell_ns >= 150ull * 1000000000ull
							                     ? 300ull * 1000000000ull
							                     : probe_dwell_ns * 2;
						}
						const int from = effective;
						effective++;
						over_frames = 0;
						calm_frames = 0;
						backoff_qpc = now;
						log_change(now, freq_hz, from, "slip-rate escalation");
						return +1;
					}
					if (effective < LATE_WEAVE_MAX_DEPTH) {
						// Need-capped, not exhausted: keep the tick-align's
						// constant phase (review of #1441 — at the cap this
						// would otherwise ratchet the align off for 5 min).
						return 0;
					}
					// Depth is exhausted — the align's hard deadline
					// is the residual cost; yield it (see field
					// comment). Re-trigger within 60 s of the last
					// expiry = chronic — double the dwell.
					if (align_hold_clear_qpc != 0 &&
					    (double)(now - align_hold_clear_qpc) <
					        60.0 * (double)freq_hz) {
						align_hold_ns =
						    align_hold_ns >= 150ull * 1000000000ull
						        ? 300ull * 1000000000ull
						        : align_hold_ns * 2;
					} else {
						align_hold_ns = 10ull * 1000000000ull;
					}
					align_hold_until_qpc =
					    now + (uint64_t)((double)align_hold_ns / 1e9 *
					                     (double)freq_hz);
				}
			}
		}

		// Starved once the frame overruns what the CURRENT depth absorbs.
		// At depth 1 this is exactly the original >1.30×period rule.
		const bool starved = interval_ema_ns > period_ns * (double)effective * kLevelHeadroom;
		// Over-provisioned once the frame fits inside one fewer level, with a
		// little extra margin so the two tests can't chatter against
		// each other at the boundary.
		const bool roomy = effective > 1 && interval_ema_ns <
		                                        period_ns * (double)(effective - 1) * kLevelHeadroom * 0.95;

		if (starved && effective < LATE_WEAVE_MAX_DEPTH) {
			calm_frames = 0;
			over_frames++;
			if (over_frames >= 30) {
				// Backoff shortly after a return probe = the probe
				// failed → double the next dwell.
				if (last_probe_qpc != 0 &&
				    (double)(now - last_probe_qpc) * 1e9 / (double)freq_hz < 5e9) {
					probe_dwell_ns = probe_dwell_ns >= 150ull * 1000000000ull
					                     ? 300ull * 1000000000ull
					                     : probe_dwell_ns * 2;
				}
				// Jump straight to what the pipeline needs — on a fast
				// panel a heavy frame can want 3-4 levels at once, and
				// crawling up one per 30 frames would stall for seconds.
				const int want = needed_depth();
				const int from = effective;
				effective = (want > effective) ? want : effective + 1;
				over_frames = 0;
				backoff_qpc = now;
				log_change(now, freq_hz, from, "starvation backoff");
				return +1;
			}
		} else if (roomy) {
			over_frames = 0;
			calm_frames++;
			const double since_backoff_ns =
			    (double)(now - backoff_qpc) * 1e9 / (double)freq_hz;
			// Do not probe down into a pipeline the last slip window
			// showed still slipping — that probe fails by construction.
			// ...unless the depth already exceeds what the frame cost needs:
			// then the probe is the only way down and the dwell doubling,
			// not a ratchet, is what converges a chronic slipper.
			const bool slip_quiet =
			    (slip_cap_enabled != 1) || clean_windows >= 3 || effective > needed_depth();
			if (calm_frames >= 300 && since_backoff_ns > (double)probe_dwell_ns && slip_quiet) {
				// Step down one level at a time: the probe is what
				// re-tests the pipeline, so it must be gentle.
				const int from = effective;
				effective--;
				calm_frames = 0;
				last_probe_qpc = now;
				log_change(now, freq_hz, from, "return probe");
				return -1;
			}
		} else {
			over_frames = 0;
			calm_frames = 0;
		}
		return 0;
	}
};

/*!
 * Wait until the swap chain reports @p target_present has reached glass, or a
 * refresh-scaled deadline passes.
 *
 * The frame-latency waitable alone is not scanout: on composed presents it
 * releases at DWM *pickup*, 2-3 frames early. This poll closes that gap.
 *
 * Two things here are refresh-rate-shaped. The bound is 3 panel periods (not
 * a fixed iteration count), so an occluded window can never wedge us and a
 * fast panel is not given a 60 Hz-sized budget. And the idle step yields
 * rather than sleeps once the period is short: `Sleep(1)` can overshoot ~15 ms
 * without a raised timer resolution, which is under one refresh at 60 Hz but
 * 2.5 refreshes at 165 Hz — enough to miss the very frame we are pacing to.
 */
/*!
 * Result of one scanout-wait attempt, for the behavioral trust gate: a chain
 * whose GetFrameStatistics *fails* is cheap (we return immediately), but a
 * chain whose stats SUCCEED yet never advance would burn the full bound every
 * frame. Callers count consecutive TIMED_OUT results and stop calling after a
 * few — the stats are then declared unusable for this chain (composition
 * swapchains commonly behave this way; a one-shot probe cannot tell, since
 * DXGI also returns DISJOINT transiently on the first call after presenting).
 */
enum late_weave_scanout_result
{
	LATE_WEAVE_SCANOUT_REACHED,   //!< stats advanced to the target present
	LATE_WEAVE_SCANOUT_NO_STATS,  //!< GetFrameStatistics failed (free)
	LATE_WEAVE_SCANOUT_TIMED_OUT, //!< stats succeed but never advanced (paid full bound)
};

inline enum late_weave_scanout_result
late_weave_wait_scanout(IDXGISwapChain *sc, UINT target_present, double period_ns, uint64_t freq_hz)
{
	if (sc == nullptr || target_present == 0 || freq_hz == 0) {
		return LATE_WEAVE_SCANOUT_NO_STATS;
	}
	double bound_ns = (period_ns > 0.0) ? period_ns * 3.0 : 50e6;
	if (bound_ns < 5e6) {
		bound_ns = 5e6;
	} else if (bound_ns > 100e6) {
		bound_ns = 100e6;
	}
	LARGE_INTEGER start;
	QueryPerformanceCounter(&start);
	const uint64_t deadline =
	    (uint64_t)start.QuadPart + (uint64_t)(bound_ns * (double)freq_hz / 1000000000.0);

	for (;;) {
		DXGI_FRAME_STATISTICS stats = {};
		if (FAILED(sc->GetFrameStatistics(&stats))) {
			return LATE_WEAVE_SCANOUT_NO_STATS;
		}
		if (stats.PresentCount >= target_present) {
			return LATE_WEAVE_SCANOUT_REACHED;
		}
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		if ((uint64_t)now.QuadPart >= deadline) {
			return LATE_WEAVE_SCANOUT_TIMED_OUT;
		}
		if (period_ns > 0.0 && period_ns < 8e6) {
			SwitchToThread();
		} else {
			Sleep(1);
		}
	}
}

/*!
 * Composed-chain freshness stage (#833/live-path late-weave): a composition
 * swapchain's waitable releases at DWM *pickup* (~1 interval before scanout)
 * and its frame statistics are unreliable, so the scanout-proximate signal
 * there is DWM's own compositor clock. Waiting for the next tick right before
 * the weave records aligns the weave (and its eye prediction) to a constant
 * phase of the composition interval. Resolved dynamically — the export exists
 * on Win10 1809+; absence just degrades to waitable-only pacing.
 *
 * Returns true when it waited on the clock, false when unavailable.
 */
inline bool
late_weave_wait_compositor_clock(double period_ns)
{
	typedef HRESULT(WINAPI * pfn_wait_clock)(UINT, const HANDLE *, DWORD);
	static pfn_wait_clock s_fn = nullptr;
	static bool s_resolved = false;
	if (!s_resolved) {
		s_resolved = true;
		HMODULE m = GetModuleHandleW(L"dcomp.dll");
		if (m == nullptr) {
			m = LoadLibraryW(L"dcomp.dll");
		}
		if (m != nullptr) {
			s_fn = (pfn_wait_clock)GetProcAddress(m, "DCompositionWaitForCompositorClock");
		}
	}
	if (s_fn == nullptr) {
		return false;
	}
	// Bounded: a stopped compositor clock (occlusion) must not wedge the
	// render thread. 2 periods covers a missed tick; occluded windows hit
	// the timeout and the caller's occlusion guard handles the rest.
	DWORD timeout_ms = 34;
	if (period_ns > 0.0) {
		const double t = period_ns * 2.0 / 1e6;
		timeout_ms = (t < 4.0) ? 4 : (t > 100.0) ? 100 : (DWORD)t;
	}
	s_fn(0, nullptr, timeout_ms);
	return true;
}

inline void
weave_latency_log::after_present(const char *site, IDXGISwapChain *sc, struct late_weave_governor *gov)
{
		if (sc == nullptr) {
			return;
		}
		const bool csv = on(site);
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);

		UINT present_count = 0;
		sc->GetLastPresentCount(&present_count);
		issued_pc = present_count;

		if (qpc_weave != 0) {
			// #206: the mark→present-return cost of the frame just pushed —
			// the headroom the forward predictor adds before snapping to the
			// next vblank.
			if ((uint64_t)now.QuadPart > qpc_weave) {
				// #1432: into THIS weave's population only — see the
				// field comment; repaints and app weaves must not share.
				if (pending_repaint) {
					headroom_repaint_qpc = (uint64_t)now.QuadPart - qpc_weave;
				} else {
					headroom_qpc = (uint64_t)now.QuadPart - qpc_weave;
				}
			}
			// Track for the timing loop.
		        ring[ring_head] = {present_count,
		                           qpc_weave,
		                           pending_predicted_ns,
		                           pending_repaint,
		                           pending_horizon_ns,
		                           pending_horizon_base_qpc,
		                           pending_repaint ? 0 : pending_vblank_qpc,
		                           pending_copy_waited};
		        ring_head = (ring_head + 1) % 8;
			if (ring_count < 8) {
				ring_count++;
			}
			if (csv) {
				// #868: trailing field marks a repaint (re-weave of an
				// unchanged atlas) so the two present populations can be
				// counted apart. Older readers ignore the extra column.
				fprintf(f, "F,%llu,%llu,%llu,%u,%d\n", (unsigned long long)seq++,
				        (unsigned long long)qpc_weave, (unsigned long long)now.QuadPart,
				        present_count, pending_repaint ? 1 : 0);
			}
			qpc_weave = 0;
			pending_repaint = false;
			pending_horizon_ns = 0;
			pending_horizon_base_qpc = 0;
		        pending_vblank_qpc = 0;
		        pending_copy_waited = false;
	        }

		DXGI_FRAME_STATISTICS stats = {};
		if (SUCCEEDED(sc->GetFrameStatistics(&stats))) {
			if (gov != nullptr) {
				gov->on_stats(stats, freq());
			}
			// Present gap: how far the flipped counter trails the submitted one.
			// >= 8 for a whole window means the ring can never join (Arc arm: 10-14).
			if (present_count >= stats.PresentCount) {
				const uint32_t gap = present_count - stats.PresentCount;
				if (hz_gap_n == 0 || gap < hz_gap_min) {
					hz_gap_min = gap;
				}
				if (gap > hz_gap_max) {
					hz_gap_max = gap;
				}
				hz_gap_sum += gap;
				hz_gap_n++;
			}
			// #206: capture the vsync-locked vblank grid, always-on. The
			// period comes from the statistics themselves — SyncQPCTime
			// delta over SyncRefreshCount delta — so 59.94 vs 60.00 is
			// measured, not assumed. Monotone guard mirrors the #1051 CSV
			// rule: a repeated/stale sync sample must not move the grid.
			if ((uint64_t)stats.SyncQPCTime.QuadPart > last_sync_qpc) {
				const uint64_t sync = (uint64_t)stats.SyncQPCTime.QuadPart;
				const uint64_t refresh = (uint64_t)stats.SyncRefreshCount;
				if (last_sync_qpc != 0 && refresh > last_sync_refresh) {
					const uint64_t cand =
					    (sync - last_sync_qpc) / (refresh - last_sync_refresh);
					// Sanity: 1..50 ms per vblank (20-1000 Hz panels).
					const uint64_t f2 = freq();
					if (cand > f2 / 1000 && cand < f2 / 20) {
						refresh_period_qpc = cand;
					}
				}
				last_sync_qpc = sync;
				last_sync_refresh = refresh;
				last_sync_pc = stats.PresentCount;
			}
			// Resolve the newest ring entry whose present has flipped.
			for (int i = 0; i < ring_count; i++) {
				int idx = (ring_head - 1 - i + 16) % 8;
				if (ring[idx].present_count != 0 && ring[idx].present_count <= stats.PresentCount &&
				    (uint64_t)stats.SyncQPCTime.QuadPart > ring[idx].qpc) {
					/*
					 * #868: only an APP weave updates the residual the
					 * display processor is handed via set_frame_timing.
					 *
					 * A repaint's weave→scanout is a real measurement, but
					 * it belongs to a different population — repaints pace
					 * to one panel period while app frames sit at the
					 * governor's depth. Letting both feed one value makes
					 * it alternate; the vendor eye predictor then
					 * extrapolates to a different horizon on alternate
					 * frames, and an IDENTICAL atlas weaves to different
					 * interlace. That is the flicker.
					 *
					 * Measured on cube_handle_d3d11_win with forced
					 * repaints: adjacent repaints reproduced the app frame
					 * 23/1080 with repaints feeding this, and 909/960 with
					 * the residual held to app frames only.
					 *
					 * The same rule already governs the saturation EMA and
					 * the #867 prediction ledger — this was the one ledger
					 * repaints were still polluting.
					 */
					if (!ring[idx].repaint) {
						measured_r_ns =
						    (uint64_t)((double)((uint64_t)stats.SyncQPCTime.QuadPart -
						                        ring[idx].qpc) *
						               1000000000.0 / (double)freq());
						measured_r_qpc = (uint64_t)now.QuadPart;
					}
					// #867: xrWaitFrame's promise vs this frame's real
					// photon time. os_monotonic_get_ns() is QPC scaled
					// to ns on Windows, so the two share an origin and
					// the difference is the prediction error directly.
					if (csv && ring[idx].predicted_ns != 0) {
						const double scanout_ns =
						    (double)(uint64_t)stats.SyncQPCTime.QuadPart *
						    1000000000.0 / (double)freq();
						fprintf(f, "D,%llu,%llu,%lld,%lld\n",
						        (unsigned long long)seq,
						        (unsigned long long)ring[idx].present_count,
						        (long long)ring[idx].predicted_ns,
						        (long long)((int64_t)scanout_ns -
						                    (int64_t)ring[idx].predicted_ns));
					}
					break;
				}
			}
			/*
			 * #1432: predicted vs realised horizon — its OWN pass, not the
			 * loop above. That loop breaks on the newest entry whose weave
			 * precedes SyncQPCTime, which on the #1051 stale-sync configs is
			 * an OLDER present than stats.PresentCount; the exact entry we
			 * need would never be reached. And it re-selects the same entry
			 * on every repeated statistics sample, which is fine for the
			 * idempotent consumers above but would double-count here — so
			 * the entry is CONSUMED (horizon_ns = 0) once resolved.
			 *
			 * Exact PresentCount only: a skipped-ahead SyncQPCTime belongs
			 * to a later present and would read as a whole-period miss that
			 * never happened. Runs when the trace OR the #1435 loop is on
			 * (the loop is default-on, so in practice always): one scan of
			 * <= 8 ring entries per present.
			 *
			 * SyncQPCTime is the time of the LATEST vsync at sampling
			 * (SyncRefreshCount), NOT the vblank this present flipped on
			 * (PresentRefreshCount). Sampled after Present returns, the
			 * two are typically one refresh apart, so the raw difference
			 * over-reads the realised horizon by whole periods — the first
			 * live run showed 100% "wrong slot" at exactly +1 period.
			 * Walk SyncQPCTime back by the refresh-count gap to the flip.
			 */
		        // #2337: the same walk-back for the after-the-copy-wait check.
		        if (refresh_period_qpc != 0 && stats.SyncRefreshCount >= stats.PresentRefreshCount) {
			        const uint64_t back =
			            (uint64_t)(stats.SyncRefreshCount - stats.PresentRefreshCount) * refresh_period_qpc;
			        if ((uint64_t)stats.SyncQPCTime.QuadPart > back) {
				        check_vblank(stats.PresentCount, (uint64_t)stats.SyncQPCTime.QuadPart - back);
			        }
		        }
		        if ((hz_trace == HZ_ON || po_enabled == PO_ON) && refresh_period_qpc != 0 &&
			    stats.SyncRefreshCount >= stats.PresentRefreshCount) {
				const uint32_t lag = stats.SyncRefreshCount - stats.PresentRefreshCount;
				const uint64_t flip_qpc =
				    (uint64_t)stats.SyncQPCTime.QuadPart - (uint64_t)lag * refresh_period_qpc;
				for (int i = 0; i < ring_count; i++) {
					int idx = (ring_head - 1 - i + 16) % 8;
					if (ring[idx].horizon_ns != 0 && ring[idx].present_count == stats.PresentCount &&
					    flip_qpc > ring[idx].horizon_base_qpc) {
						const double k = 1000000000.0 / (double)freq();
						const int64_t realised_ns =
						    (int64_t)((double)(flip_qpc - ring[idx].horizon_base_qpc) * k);
						const int64_t err_ns = realised_ns - (int64_t)ring[idx].horizon_ns;
						const uint64_t period_ns = (uint64_t)((double)refresh_period_qpc * k);
						note_horizon_outcome(err_ns, period_ns, lag, ring[idx].repaint);
						// #1435: residual in whole periods, into the loop.
						const double kf = (double)err_ns / (double)period_ns;
						po_observe((int)(kf >= 0.0 ? kf + 0.5 : kf - 0.5), period_ns);
						ring[idx].horizon_ns = 0; // consumed
						break;
					}
				}
			}
			// #1051: on slow-app configs GetFrameStatistics can report an
			// ADVANCED PresentCount paired with a STALE SyncQPCTime (an
			// older flip's) — writing that raw joins offline as scanout
			// BEFORE weave, a physical impossibility (up to 97.8% of rows).
			// The internal consumer above is already guarded (sync_qpc >
			// ring[idx].qpc); gate only the CSV row the same way: a
			// strictly-increasing sync suppresses the repeated/stale
			// samples while every genuinely-resolved flip still emits once.
			if (csv && (uint64_t)stats.SyncQPCTime.QuadPart > last_s_sync_qpc) {
				last_s_sync_qpc = (uint64_t)stats.SyncQPCTime.QuadPart;
				fprintf(f, "S,%u,%u,%u,%llu,%llu\n", stats.PresentCount,
				        stats.PresentRefreshCount, stats.SyncRefreshCount,
				        (unsigned long long)stats.SyncQPCTime.QuadPart,
				        (unsigned long long)now.QuadPart);
			}
		}
		if (csv) {
			fflush(f);
		}
}

#endif // _WIN32
