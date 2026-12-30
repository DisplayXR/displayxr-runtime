// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Feedback pacing: the present_wait latency-1 behaviour for apps
 *         without present_wait, paced on the window system's presentation
 *         feedback (#2068, desktop Linux).
 * @ingroup comp_util
 *
 * ## Why
 *
 * Measured on GNOME/Wayland, same compositor, same panel: an enable2 app paced
 * by `VK_KHR_present_wait` at latency 1 sees a weave->scanout residual of 0.90
 * refresh periods; an unpaced enable1 app sees 2.5-3.1. Both present through
 * the same runtime FIFO swapchain onto the app's wl_surface, so the difference
 * is frames in flight: an unpaced FIFO producer runs ahead until acquire
 * blocks, and every commit waits behind the queue. enable1 apps usually do not
 * chain presentId/presentWait, so present_wait cannot pace them — but the
 * runtime already receives `wp_presentation.presented` for every commit. This
 * paces on that: before weaving frame N, wait (bounded) until the feedback
 * for commit N-latency has arrived.
 *
 * ## Policy — the Windows governor's slip rules (comp_weave_latency_win.h)
 *
 * - A wait that times out (> 1.5 periods) is a SLIP: the frame weaves anyway.
 * - Judged per @ref COMP_FB_PACE_WINDOW waits: >= @ref COMP_FB_PACE_SLIP_LIMIT
 *   slips (~8%) escalates one latency level, capped at base + 1 (the "one
 *   banked token" cap of DXR_LATE_WEAVE_SLIP_CAP).
 * - Above base, THREE consecutive clean windows and a dwell (30 s) allow a
 *   return probe one level down. A re-escalation within two dwells of a probe
 *   is a failed probe and doubles the dwell (30 -> 60 -> 120 -> 300 s).
 * - DXR_LATE_WEAVE_AUTOBACKOFF=0 holds the latency at base.
 * - @ref comp_fb_pace::banked (default 1) is how many levels slip escalation
 *   may add above max(base, floor); the #2119 present_wait tier sets 0.
 * - An optional measured FLOOR (#2119, @ref comp_fb_pace_set_floor) sits
 *   under the slip machine: the effective latency is max(depth, floor), slip
 *   escalation is capped at max(base, floor) + 1 and starts from the effective
 *   latency, and a floor that falls counts as a return probe for the
 *   failed-probe rule. The present_wait tier sets it from the measured
 *   commit-to-glass lag (comp_late_weave_depth.h); the feedback-pacing path
 *   leaves it at 0, which is the pre-#2119 behaviour exactly.
 * - Never resolved: three slips in a row before any wait has ever succeeded
 *   (no feedback is arriving at all) turns pacing off for the session — the
 *   present_wait tier's 3-timeouts rule.
 *
 * Pure logic, no clocks or window-system types: unit-tested on the host
 * (tests/tests_comp_feedback_pace.cpp).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COMP_FB_PACE_WINDOW 120
#define COMP_FB_PACE_SLIP_LIMIT 10
#define COMP_FB_PACE_CLEAN_WINDOWS 3
#define COMP_FB_PACE_MAX_DEPTH 4
#define COMP_FB_PACE_DWELL_NS (30ULL * 1000ULL * 1000ULL * 1000ULL)
#define COMP_FB_PACE_DWELL_MAX_NS (300ULL * 1000ULL * 1000ULL * 1000ULL)
#define COMP_FB_PACE_NEVER_RESOLVED 3
//! Timeouts in a row, after feedback HAS arrived, that suspend blocking.
#define COMP_FB_PACE_STALLED 3
//! A paced frame interval above this many periods is a vsync-doubled frame.
#define COMP_FB_PACE_DOUBLED_PERIODS 1.55
//! After a surface change (swapchain rebuild, resize, 1:1 change, resume) or
//! pacing start, nothing is judged for this long: the desktop is reconfiguring.
#define COMP_FB_PACE_SETTLE_NS (1000ULL * 1000ULL * 1000ULL)
//! Presented frames since a suspension that prove the surface is shown again.
#define COMP_FB_PACE_RESUME_PRESENTS 2
//! Feedback pacing's first return-probe dwell (the slip machine's is 30 s).
#define COMP_FB_PACE_FB_DWELL_NS (5ULL * 1000ULL * 1000ULL * 1000ULL)

enum comp_fb_pace_event
{
	COMP_FB_PACE_NONE = 0,
	//! Slip-rate escalation: one level deeper.
	COMP_FB_PACE_DEEPER,
	//! Return probe: one level shallower.
	COMP_FB_PACE_SHALLOWER,
	//! No feedback ever arrived: pacing off for the session.
	COMP_FB_PACE_OFF,
	//! A slipping window at the escalation cap: nothing changed (#2119 logs it).
	COMP_FB_PACE_AT_CAP,
};

struct comp_fb_pace
{
	int base;  //!< configured latency (DXR_LATE_WEAVE_LINUX_PACE_MAX_LATENCY)
	int depth; //!< slip-machine latency (effective = max(depth, floor))
	int floor; //!< measured floor, 0 = none (#2119)
	bool autobackoff;
	//! Levels slip escalation may bank above max(base, floor): 1 (default,
	//! the Windows "one banked token") or 0 (#2119 present_wait tier: a level
	//! above the measured floor bought no frames on a GPU-jitter slipper at
	//! 58 fps and cost a full period of weave->scanout residual).
	int banked;
	bool off;
	bool ever_ok;
	uint32_t slips_in_row;
	//! Feedback timeouts in a row (any time, unlike slips_in_row): at
	//! @ref COMP_FB_PACE_STALLED after feedback has arrived once, the caller
	//! stops blocking until feedback arrives again (@ref comp_fb_pace_blocking).
	uint32_t timeouts_in_row;
	//! Suspended (@ref comp_fb_pace_blocking false) and the presented-frame
	//! total when it happened; resumes on @ref COMP_FB_PACE_RESUME_PRESENTS more.
	bool suspended;
	uint64_t suspend_presented;
	//! Nothing is judged before this (@ref comp_fb_pace_settle). 0 = no settle.
	uint64_t settle_until_ns;
	//! Consecutive slipping windows needed to escalate: 1 (default, the slip
	//! machine as the present_wait tier uses it) or 2 (feedback pacing: a
	//! sustained rate, not one bad window).
	uint32_t escalate_windows;
	uint32_t slipping_windows;

	uint32_t win_waits;
	uint32_t win_slips;
	uint32_t clean_windows;
	uint64_t dwell_ns;
	uint64_t last_change_ns;
	uint64_t last_probe_ns;

	//! Totals since the last stats read — for the 5 s trace line.
	uint64_t waits;
	uint64_t slips;
	uint64_t wait_ns_sum;
};

static inline void
comp_fb_pace_init(struct comp_fb_pace *p, int base, bool autobackoff)
{
	if (p == NULL) {
		return;
	}
	struct comp_fb_pace z = {0};
	*p = z;
	p->base = base < 1 ? 1 : (base > COMP_FB_PACE_MAX_DEPTH ? COMP_FB_PACE_MAX_DEPTH : base);
	p->depth = p->base;
	p->autobackoff = autobackoff;
	p->banked = 1;
	p->dwell_ns = COMP_FB_PACE_DWELL_NS;
	p->escalate_windows = 1;
}

//! The latency actually paced at: max(depth, floor).
static inline int
comp_fb_pace_effective(const struct comp_fb_pace *p)
{
	if (p == NULL) {
		return 1;
	}
	return p->floor > p->depth ? p->floor : p->depth;
}

/*!
 * Set the measured floor (#2119), clamped to 0..MAX. A floor that lowers the
 * effective latency is a return probe: a slip escalation within two dwells of
 * it doubles the dwell, as for the slip machine's own probes.
 *
 * @return true when the effective latency changed.
 */
static inline bool
comp_fb_pace_set_floor(struct comp_fb_pace *p, int floor, uint64_t now_ns)
{
	if (p == NULL) {
		return false;
	}
	floor = floor < 0 ? 0 : (floor > COMP_FB_PACE_MAX_DEPTH ? COMP_FB_PACE_MAX_DEPTH : floor);
	const int before = comp_fb_pace_effective(p);
	p->floor = floor;
	// A slip level at or under the floor buys nothing; let it be re-earned
	// relative to the floor instead of resurfacing if the floor later falls.
	if (floor >= p->depth) {
		p->depth = p->base;
	}
	const int after = comp_fb_pace_effective(p);
	if (after < before) {
		p->last_change_ns = now_ns;
		p->last_probe_ns = now_ns;
	}
	return after != before;
}

/*!
 * The commit to wait for before weaving, given the newest commit issued, or 0
 * for "nothing to wait for yet".
 */
static inline uint64_t
comp_fb_pace_wait_target(const struct comp_fb_pace *p, uint64_t last_commit_seq)
{
	if (p == NULL || p->off || last_commit_seq == 0) {
		return 0;
	}
	const uint64_t relax = (uint64_t)(comp_fb_pace_effective(p) - 1);
	return last_commit_seq > relax ? last_commit_seq - relax : 0;
}

/*!
 * Bounded wait for one pacing decision: 1.5 periods (a missed vblank plus
 * margin), or 25 ms when the period is not known yet.
 */
static inline uint64_t
comp_fb_pace_timeout_ns(uint64_t period_ns)
{
	return period_ns != 0 ? period_ns + period_ns / 2 : 25ULL * 1000ULL * 1000ULL;
}

/*!
 * Feed the outcome of one wait.
 *
 * @param ok      the feedback arrived inside the timeout.
 * @param wait_ns how long the wait blocked.
 * @param now_ns  monotonic now, for the dwell rules.
 */
static inline enum comp_fb_pace_event
comp_fb_pace_on_wait(struct comp_fb_pace *p, bool ok, uint64_t wait_ns, uint64_t now_ns)
{
	if (p == NULL || p->off) {
		return COMP_FB_PACE_NONE;
	}
	p->waits++;
	p->wait_ns_sum += wait_ns;
	if (ok) {
		p->ever_ok = true;
		p->slips_in_row = 0;
	} else {
		p->slips++;
		p->win_slips++;
		if (!p->ever_ok && ++p->slips_in_row >= COMP_FB_PACE_NEVER_RESOLVED) {
			p->off = true;
			return COMP_FB_PACE_OFF;
		}
	}

	if (++p->win_waits < COMP_FB_PACE_WINDOW) {
		return COMP_FB_PACE_NONE;
	}
	const bool slipping = p->win_slips >= COMP_FB_PACE_SLIP_LIMIT;
	p->win_waits = 0;
	p->win_slips = 0;
	p->clean_windows = slipping ? 0 : p->clean_windows + 1;
	p->slipping_windows = slipping ? p->slipping_windows + 1 : 0;
	if (!p->autobackoff) {
		return COMP_FB_PACE_NONE;
	}

	if (slipping && p->slipping_windows < (p->escalate_windows != 0 ? p->escalate_windows : 1)) {
		return COMP_FB_PACE_NONE; // one bad window is not yet a rate
	}
	if (slipping) {
		p->slipping_windows = 0;
		const int top = p->floor > p->base ? p->floor : p->base;
		const int cap = top + p->banked > COMP_FB_PACE_MAX_DEPTH ? COMP_FB_PACE_MAX_DEPTH : top + p->banked;
		const int eff = comp_fb_pace_effective(p);
		if (eff >= cap) {
			return COMP_FB_PACE_AT_CAP;
		}
		// Re-escalating soon after a probe: the probe failed.
		if (p->last_probe_ns != 0 && now_ns - p->last_probe_ns < 2 * p->dwell_ns) {
			p->dwell_ns = p->dwell_ns * 2 > COMP_FB_PACE_DWELL_MAX_NS ? COMP_FB_PACE_DWELL_MAX_NS
			                                                          : p->dwell_ns * 2;
		}
		// From the effective latency: a level under the floor buys nothing.
		p->depth = eff + 1;
		p->last_change_ns = now_ns;
		return COMP_FB_PACE_DEEPER;
	}

	if (p->depth > p->base && p->depth > p->floor && p->clean_windows >= COMP_FB_PACE_CLEAN_WINDOWS &&
	    now_ns - p->last_change_ns >= p->dwell_ns) {
		p->depth--;
		p->clean_windows = 0;
		p->last_change_ns = now_ns;
		p->last_probe_ns = now_ns;
		return COMP_FB_PACE_SHALLOWER;
	}
	return COMP_FB_PACE_NONE;
}

/*!
 * Is a paced frame interval a vsync-doubled frame? The present_wait tier's
 * slip test (comp_lw_lag_is_slip): over 1.55 periods. A 0 interval or period,
 * or an interval of 250 ms or more (a stall, a hidden window), is not judged.
 */
static inline bool
comp_fb_pace_interval_doubled(uint64_t interval_ns, uint64_t period_ns)
{
	if (period_ns == 0 || interval_ns == 0 || interval_ns >= 250ULL * 1000ULL * 1000ULL) {
		return false;
	}
	return (double)interval_ns > (double)period_ns * COMP_FB_PACE_DOUBLED_PERIODS;
}

/*!
 * Feedback pacing's configuration of the slip machine: escalate only on a slip
 * rate sustained over two windows, and probe back down after a 5 s dwell
 * (doubling to 300 s on a failed probe), so a start-up or mode-change
 * transient never costs a permanent step while a session that really slips at
 * latency 1 does not oscillate. Pacing starts with a settle.
 */
static inline void
comp_fb_pace_init_feedback(struct comp_fb_pace *p, int base, bool autobackoff, uint64_t now_ns)
{
	if (p == NULL) {
		return;
	}
	comp_fb_pace_init(p, base, autobackoff);
	p->escalate_windows = 2;
	p->dwell_ns = COMP_FB_PACE_FB_DWELL_NS;
	p->settle_until_ns = now_ns + COMP_FB_PACE_SETTLE_NS;
}

/*!
 * Start a settle: for @ref COMP_FB_PACE_SETTLE_NS nothing is judged, and the
 * window under way is discarded (it straddles the change). The pacer keeps
 * waiting, bounded, as usual.
 */
static inline void
comp_fb_pace_settle(struct comp_fb_pace *p, uint64_t now_ns)
{
	if (p == NULL) {
		return;
	}
	p->settle_until_ns = now_ns + COMP_FB_PACE_SETTLE_NS;
	p->win_waits = 0;
	p->win_slips = 0;
	p->slipping_windows = 0;
	p->timeouts_in_row = 0;
}

/*!
 * The surface changed under the pacer (a swapchain rebuild, a resize, a 1:1
 * change): what it learned described the old one. Back to the base latency,
 * not suspended, and a settle. Kept: whether feedback ever arrived, OFF, and
 * the probe back-off (a session that slips at latency 1 is not let to
 * oscillate by resizing).
 */
static inline void
comp_fb_pace_surface_changed(struct comp_fb_pace *p, uint64_t now_ns)
{
	if (p == NULL) {
		return;
	}
	p->depth = p->base;
	p->clean_windows = 0;
	p->suspended = false;
	p->slips_in_row = 0;
	comp_fb_pace_settle(p, now_ns);
}

//! Inside a settle: nothing is judged.
static inline bool
comp_fb_pace_settling(const struct comp_fb_pace *p, uint64_t now_ns)
{
	return p != NULL && p->settle_until_ns != 0 && now_ns < p->settle_until_ns;
}

/*!
 * Feed one paced frame: whether the feedback arrived in time, and the interval
 * since the previous paced frame (0 = not judged, e.g. a repaint).
 *
 * A frame is clean only when the feedback arrived AND the interval was not
 * vsync-doubled. The second test is what a timeout alone cannot see: a paced
 * frame whose wait returned in time can still have cost a vblank (measured on
 * a windowed 60 Hz session: latency 1 lost ~8% of presents with 0 timeouts).
 * Feedback that arrived counts as "resolved" for the never-resolved rule even
 * when the frame was doubled. Inside a settle nothing is counted.
 *
 * @p presented_total is the window system's running count of presented frames
 * for this surface; @ref COMP_FB_PACE_STALLED timeouts in a row after feedback
 * had arrived suspend blocking, and the count is where resuming is judged from.
 */
static inline enum comp_fb_pace_event
comp_fb_pace_on_frame(struct comp_fb_pace *p,
                      bool feedback_ok,
                      uint64_t interval_ns,
                      uint64_t period_ns,
                      uint64_t wait_ns,
                      uint64_t now_ns,
                      uint64_t presented_total)
{
	if (p == NULL || p->off) {
		return COMP_FB_PACE_NONE;
	}
	if (feedback_ok) {
		p->ever_ok = true;
	}
	if (comp_fb_pace_settling(p, now_ns)) {
		return COMP_FB_PACE_NONE;
	}
	p->timeouts_in_row = feedback_ok ? 0 : p->timeouts_in_row + 1;
	if (p->ever_ok && p->timeouts_in_row >= COMP_FB_PACE_STALLED && !p->suspended) {
		p->suspended = true;
		p->suspend_presented = presented_total;
	}
	const bool doubled = comp_fb_pace_interval_doubled(interval_ns, period_ns);
	return comp_fb_pace_on_wait(p, feedback_ok && !doubled, wait_ns, now_ns);
}

/*!
 * Should the next pacing decision block (up to the timeout)? False while
 * suspended: the surface stopped being presented (hidden, minimised, on no
 * output), and blocking 1.5 periods per frame would only slow a window nobody
 * sees.
 */
static inline bool
comp_fb_pace_blocking(const struct comp_fb_pace *p)
{
	return p != NULL && !p->off && !p->suspended;
}

/*!
 * While suspended, call before each frame with the surface's running count of
 * presented frames. Resumes once @ref COMP_FB_PACE_RESUME_PRESENTS frames were
 * presented since the suspension, at the latency it was suspended at, with a
 * settle (the queue that filled while unpaced drains first).
 *
 * Judged on ANY presented frame, not on the newest commit: unpaced, the FIFO
 * queue fills, so the newest commit is never on glass when the next frame
 * looks, and a resume keyed on it never happens.
 *
 * @return true when it resumed.
 */
static inline bool
comp_fb_pace_try_resume(struct comp_fb_pace *p, uint64_t presented_total, uint64_t now_ns)
{
	if (p == NULL || p->off || !p->suspended) {
		return false;
	}
	if (presented_total < p->suspend_presented) {
		p->suspend_presented = presented_total; // the count restarted
		return false;
	}
	if (presented_total - p->suspend_presented < COMP_FB_PACE_RESUME_PRESENTS) {
		return false;
	}
	p->suspended = false;
	comp_fb_pace_settle(p, now_ns);
	return true;
}

//! Take and reset the trace totals.
static inline void
comp_fb_pace_take_stats(struct comp_fb_pace *p, uint64_t *waits, uint64_t *slips, uint64_t *wait_ns_sum)
{
	*waits = p->waits;
	*slips = p->slips;
	*wait_ns_sum = p->wait_ns_sum;
	p->waits = 0;
	p->slips = 0;
	p->wait_ns_sum = 0;
}

#ifdef __cplusplus
}
#endif
