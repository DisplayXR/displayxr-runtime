// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  One session's adaptive wake delay: comp_wake_pace.h with its knobs, lock, sleep and log lines.
 * @ingroup comp_util
 *
 * Opt-in: `DXR_WAKE_DELAY=1`. Off, every call below returns at once and the
 * feature costs a test of one flag. `DXR_WAKE_DELAY_MAX_US` caps the delay
 * further than half a refresh period does.
 *
 * A native compositor calls @ref comp_wake_session_wait as the last thing in
 * `wait_frame`, after the display time was promised and with no compositor lock
 * held. The promise does not move: it is `wait_frame`'s own time plus the
 * measured wait_frame -> weave span (#867), and that span is measured from
 * before the sleep.
 *
 * In the service the app sleeps in its own process. There `predict_frame` calls
 * @ref comp_wake_session_decide and returns the delay as part of the wake time,
 * and `mark_frame` calls @ref comp_wake_session_woke.
 */

#pragma once

#include "comp_wake_pace.h"

#include "os/os_threading.h"
#include "os/os_time.h"
#include "util/u_logging.h"

#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COMP_WAKE_SESSION_BACKOFF_LOGS 8

struct comp_wake_session
{
	bool on;
	const char *tier;
	//! `wait_frame`, `layer_commit` and `xrLocateViews` may be three threads. A leaf lock.
	struct os_mutex mutex;
	struct os_precise_sleeper sleeper;
	struct comp_wake_pace pace;
	//! @name The wake asked for by the last @ref comp_wake_session_decide.
	//! @{
	int64_t planned_id;
	uint64_t planned_ns;
	//! @}
};

static inline bool
comp_wake_delay_enabled(void)
{
	const char *e = getenv("DXR_WAKE_DELAY");
	return e != NULL && e[0] == '1';
}

static inline void
comp_wake_session_init(struct comp_wake_session *ws, const char *tier)
{
	ws->on = comp_wake_delay_enabled();
	ws->tier = tier;
	if (!ws->on) {
		return;
	}
	const char *e = getenv("DXR_WAKE_DELAY_MAX_US");
	const long max_us = e != NULL ? strtol(e, NULL, 10) : 0;
	os_mutex_init(&ws->mutex);
	os_precise_sleeper_init(&ws->sleeper);
	comp_wake_pace_init(&ws->pace, max_us > 0 ? (uint64_t)max_us * 1000 : 0);
	ws->planned_id = 0;
	ws->planned_ns = 0;
}

static inline void
comp_wake_session_fini(struct comp_wake_session *ws)
{
	if (!ws->on) {
		return;
	}
	ws->on = false;
	os_precise_sleeper_deinit(&ws->sleeper);
	os_mutex_destroy(&ws->mutex);
}

//! The app asked for the viewer's eyes (`xrLocateViews`).
static inline void
comp_wake_session_locate(struct comp_wake_session *ws)
{
	if (!ws->on) {
		return;
	}
	os_mutex_lock(&ws->mutex);
	comp_wake_pace_locate(&ws->pace);
	os_mutex_unlock(&ws->mutex);
}

//! What the `[RENDER]` line says about the wake delay.
struct comp_wake_pace_diag
{
	uint32_t delay_us, cost_p50_us, cost_p95_us, backoffs;
	//! From the frame being ready to the end of its weave wait; negative = ready after it.
	int32_t slack_p50_us, slack_p05_us;
	uint32_t hub_wait_p50_us; //!< time behind the hub's previous weave, not in the cost
	uint32_t tick_err_p95_us; //!< how far weaves are from the tick the delay aims before
};

#define COMP_WAKE_PACE_DIAG_FMT                                                                                        \
	"wake_delay_us=%u wake_cost_p50_us=%u wake_cost_p95_us=%u wake_slack_p50_us=%d wake_slack_p05_us=%d "          \
	"wake_hub_wait_p50_us=%u wake_tick_err_p95_us=%u wake_backoffs=%u"
#define COMP_WAKE_PACE_DIAG_ARGS(d)                                                                                    \
	(d).delay_us, (d).cost_p50_us, (d).cost_p95_us, (d).slack_p50_us, (d).slack_p05_us, (d).hub_wait_p50_us,       \
	    (d).tick_err_p95_us, (d).backoffs

//! A frame ended; @p w as in @ref comp_wake_pace_commit.
static inline struct comp_wake_pace_diag
comp_wake_session_commit(struct comp_wake_session *ws, int64_t frame_id, const struct comp_wake_pace_weave *w)
{
	struct comp_wake_pace_diag d = {0, 0, 0, 0, 0, 0, 0, 0};
	if (!ws->on) {
		return d;
	}
	os_mutex_lock(&ws->mutex);
	comp_wake_pace_commit(&ws->pace, frame_id, w);
	d.delay_us = (uint32_t)(ws->pace.delay_ns / 1000);
	d.cost_p50_us = (uint32_t)(ws->pace.p50_ns / 1000);
	d.cost_p95_us = (uint32_t)(ws->pace.p95_ns / 1000);
	d.slack_p50_us = (int32_t)(comp_wake_pace_ring_pct(&ws->pace.slack, 50) / 1000);
	d.slack_p05_us = (int32_t)(comp_wake_pace_ring_pct(&ws->pace.slack, 5) / 1000);
	d.hub_wait_p50_us = (uint32_t)(comp_wake_pace_ring_pct(&ws->pace.behind, 50) / 1000);
	d.tick_err_p95_us = (uint32_t)(comp_wake_pace_ring_pct(&ws->pace.tick_err, 95) / 1000);
	d.backoffs = ws->pace.backoffs;
	os_mutex_unlock(&ws->mutex);
	return d;
}

//! What @ref comp_wake_session_decide says about the frame to come.
struct comp_wake_session_plan
{
	uint64_t delay_ns;
	uint64_t cost_p50_ns; //!< wake to ready, usually; 0 = not measured yet
	bool in_step;         //!< no other frame of the app is still under way
};

//! Decide and log the wake delay of @p frame_id at @p now_ns, without sleeping.
static inline struct comp_wake_session_plan
comp_wake_session_decide(struct comp_wake_session *ws, int64_t frame_id, uint64_t now_ns, bool app_paced)
{
	struct comp_wake_session_plan plan = {0, 0, false};
	if (!ws->on) {
		return plan;
	}
	os_mutex_lock(&ws->mutex);
	const struct comp_wake_pace_result r = comp_wake_pace_decide(&ws->pace, now_ns, app_paced);
	ws->planned_id = frame_id;
	ws->planned_ns = now_ns + r.delay_ns;
	plan.delay_ns = r.delay_ns;
	plan.cost_p50_ns = ws->pace.p50_ns;
	plan.in_step = ws->pace.waited_id == ws->pace.ended_id;
	const double p50_ms = (double)ws->pace.p50_ns / 1e6;
	const double p95_ms = (double)ws->pace.p95_ns / 1e6;
	const uint32_t backoffs = ws->pace.backoffs;
	const uint32_t hold = ws->pace.hold;
	const enum comp_wake_pace_why last_miss = ws->pace.last_miss;
	const double miss_delay_ms = (double)ws->pace.miss_delay_ns / 1e6;
	const double miss_blocked_ms = (double)ws->pace.miss_blocked_ns / 1e6;
	const double miss_interval_ms = (double)ws->pace.miss_interval_ns / 1e6;
	const double miss_slack_ms = (double)ws->pace.miss_slack_ns / 1e6;
	os_mutex_unlock(&ws->mutex);

	switch (r.event) {
	case COMP_WAKE_PACE_EVENT_ENGAGED:
		U_LOG_W(
		    "Wake delay (%s): engaged, growing towards %.2f ms (frame cost p50 %.2f ms, p95 %.2f ms; logged "
		    "once)",
		    ws->tier, (double)r.target_ns / 1e6, p50_ms, p95_ms);
		break;
	case COMP_WAKE_PACE_EVENT_BACKOFF:
		if (backoffs <= COMP_WAKE_SESSION_BACKOFF_LOGS) {
			U_LOG_W(
			    "Wake delay (%s): back to 0 for %u frames: %s (delay %.2f ms, %.2f ms since the last tick, "
			    "weave wait %.2f ms, ready %.2f ms before its end; back-off %u, the first %u are logged)",
			    ws->tier, hold, comp_wake_pace_why_str(r.why), miss_delay_ms, miss_interval_ms,
			    miss_blocked_ms, miss_slack_ms, backoffs, COMP_WAKE_SESSION_BACKOFF_LOGS);
		}
		break;
	case COMP_WAKE_PACE_EVENT_REFUSED:
		U_LOG_W("Wake delay (%s): not used so far: %s (last miss: %s; frame cost p95 %.2f ms; logged once)",
		        ws->tier, comp_wake_pace_why_str(r.why), comp_wake_pace_why_str(last_miss), p95_ms);
		break;
	case COMP_WAKE_PACE_EVENT_NONE: break;
	}
	return plan;
}

/*!
 * The app sleeps elsewhere and was woken for @p frame_id at @p now_ns. A wake
 * later than the one asked for is part of what a frame costs: the delay has to
 * leave room for it.
 */
static inline void
comp_wake_session_woke(struct comp_wake_session *ws, int64_t frame_id, uint64_t now_ns)
{
	if (!ws->on) {
		return;
	}
	os_mutex_lock(&ws->mutex);
	const bool late = ws->planned_id == frame_id && now_ns > ws->planned_ns;
	comp_wake_pace_woke(&ws->pace, frame_id, late ? ws->planned_ns : now_ns);
	os_mutex_unlock(&ws->mutex);
}

//! Sleep the wake delay of @p frame_id, if any. Hold no lock.
static inline void
comp_wake_session_wait(struct comp_wake_session *ws, int64_t frame_id, bool app_paced)
{
	if (!ws->on) {
		return;
	}
	const struct comp_wake_session_plan plan =
	    comp_wake_session_decide(ws, frame_id, os_monotonic_get_ns(), app_paced);
	if (plan.delay_ns > 0) {
		os_precise_sleeper_nanosleep(&ws->sleeper, (int32_t)plan.delay_ns);
	}

	os_mutex_lock(&ws->mutex);
	comp_wake_pace_woke(&ws->pace, frame_id, os_monotonic_get_ns());
	os_mutex_unlock(&ws->mutex);
}

#ifdef __cplusplus
}
#endif
