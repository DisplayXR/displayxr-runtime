// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-session, locked present-report state for a client-presents
 *         texture session (XR_DXR_win32_window_binding v10).
 * @ingroup comp_util
 */

#include "util/comp_texture_present_report_session.h"

#include "os/os_threading.h"
#include "os/os_time.h"
#include "util/u_logging.h"
#include "util/u_misc.h"
#include "util/u_time.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

//! Period of the summary lines (the service route's #206 cadence).
#define COMP_TPR_LOG_PERIOD_NS (5ULL * U_TIME_1S_IN_NS)

struct comp_tpr_session
{
	struct os_mutex lock;
	struct comp_tpr t;
	char tier[24];
	enum comp_tpr_mode env_mode;
	bool ever_published;
	bool logged_first;
	bool logged_reject;
	bool logged_grid;
	uint64_t last_log_ns;
};

//! DXR_TEXTURE_PRESENT_REPORT=0: the reports are ignored and every tier does what it did before.
static bool
comp_tpr_enabled(void)
{
	static int s_enabled = -1;
	if (s_enabled < 0) {
		const char *e = getenv("DXR_TEXTURE_PRESENT_REPORT");
		s_enabled = (e != NULL && e[0] == '0') ? 0 : 1;
		if (s_enabled == 0) {
			U_LOG_W(
			    "#206: texture present report OFF (DXR_TEXTURE_PRESENT_REPORT=0) - shared-texture "
			    "sessions hand the display processor no measured horizon, as before");
		}
	}
	return s_enabled == 1;
}

//! The service route's switches: grid unless DXR_WEAVE_PF_QUEUE=1 (queue) or DXR_WEAVE_PF_GRID=0 (median).
static enum comp_tpr_mode
comp_tpr_env_mode(void)
{
	const char *q = getenv("DXR_WEAVE_PF_QUEUE");
	const char *g = getenv("DXR_WEAVE_PF_GRID");
	return (q != NULL && q[0] == '1') ? COMP_TPR_MODE_QUEUE
	                                  : ((g != NULL && g[0] == '0') ? COMP_TPR_MODE_MEDIAN : COMP_TPR_MODE_GRID);
}

static const char *
comp_tpr_mode_str(enum comp_tpr_mode m)
{
	return m == COMP_TPR_MODE_QUEUE ? "queue" : (m == COMP_TPR_MODE_GRID ? "grid" : "median");
}

static const char *
comp_tpr_kind_str(uint32_t kind)
{
	switch (kind) {
	case COMP_TPR_KIND_VSYNC_LATCHED: return "VSYNC_LATCHED";
	case COMP_TPR_KIND_SWAP_RETURNED: return "SWAP_RETURNED";
	case COMP_TPR_KIND_DRAW_ISSUED: return "DRAW_ISSUED";
	default: return "none";
	}
}

struct comp_tpr_session *
comp_tpr_session_create(const char *tier)
{
	if (!comp_tpr_enabled()) {
		return NULL;
	}
	struct comp_tpr_session *s = U_TYPED_CALLOC(struct comp_tpr_session);
	if (s == NULL) {
		return NULL;
	}
	if (os_mutex_init(&s->lock) != 0) {
		free(s);
		return NULL;
	}
	snprintf(s->tier, sizeof(s->tier), "%s", tier != NULL ? tier : "texture");
	s->env_mode = comp_tpr_env_mode();
	return s;
}

void
comp_tpr_session_destroy(struct comp_tpr_session **s_ptr)
{
	if (s_ptr == NULL || *s_ptr == NULL) {
		return;
	}
	struct comp_tpr_session *s = *s_ptr;
	*s_ptr = NULL;
	os_mutex_destroy(&s->lock);
	free(s);
}

//! Under the lock. The #206 summary lines, worded as the service route's.
static void
comp_tpr_log_summary(struct comp_tpr_session *s, uint64_t now_ns)
{
	struct comp_tpr *t = &s->t;
	const enum comp_tpr_mode mode = comp_tpr_predictor_for_kind(t->kind, s->env_mode);
	const struct comp_weave_pf_stats st = comp_weave_pf_take_stats(&t->pf, now_ns);
	const struct comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&t->pf);
	(void)comp_weave_pf_take_scores(&t->pf);
	uint64_t rej = 0;
	for (uint32_t i = 1; i < COMP_TPR_VERDICTS; i++) {
		rej += t->win_rejected[i];
	}
	if (st.accepted == 0 && rej == 0) {
		return;
	}
	U_LOG_I("#206: [texture-target %s] weave->scanout residual over 5 s (present report, %s) - n=%" PRIu64
	        " median %.2f ms, min %.2f ms, max %.2f ms, rejected %" PRIu64,
	        s->tier, comp_tpr_kind_str(t->kind), st.accepted, st.median_ns / 1e6, st.min_ns / 1e6, st.max_ns / 1e6,
	        rej);
	const uint64_t stated = g.exact + g.late + g.early;
	const double sp = stated != 0 ? 100.0 / (double)stated : 0.0;
	U_LOG_I("#206: [texture-target %s] published (%s) stated minus actual scan-out of %" PRIu64
	        " reported weaves (unstated %" PRIu64
	        "): exact %.0f%% late %.0f%% early %.0f%%, median %+.2f ms, "
	        "|err| p50 %.2f p95 %.2f max %.2f ms; period %.3f ms, deadline %.2f ms; published grid %" PRIu64
	        " / median %" PRIu64 " / queue %" PRIu64 " / none %" PRIu64,
	        s->tier, comp_tpr_mode_str(mode), stated, g.unstated, g.exact * sp, g.late * sp, g.early * sp,
	        g.err_median_ms, g.abs_err_p50_ms, g.abs_err_p95_ms, g.abs_err_max_ms, g.period_ns / 1e6,
	        g.deadline_ns / 1e6, g.published[COMP_WEAVE_PF_SOURCE_GRID], g.published[COMP_WEAVE_PF_SOURCE_MEDIAN],
	        g.published[COMP_WEAVE_PF_SOURCE_QUEUE], g.published[COMP_WEAVE_PF_SOURCE_NONE]);
	if (rej != 0) {
		U_LOG_I("#206: [texture-target %s] present report entries rejected over 5 s: %" PRIu64
		        " (bad time/kind %" PRIu64 ", present before sample %" PRIu64 ", no weave at sample %" PRIu64
		        ", duplicate %" PRIu64 ", latency > 200 ms %" PRIu64 "; kind restarts %" PRIu64 ")",
		        s->tier, rej, t->win_rejected[COMP_TPR_REJECTED_BAD],
		        t->win_rejected[COMP_TPR_REJECTED_PRESENT_BEFORE_SAMPLE],
		        t->win_rejected[COMP_TPR_REJECTED_NO_WEAVE], t->win_rejected[COMP_TPR_REJECTED_DUPLICATE],
		        t->win_rejected[COMP_TPR_REJECTED_LATENCY], t->kind_resets);
	}
	memset(t->win_rejected, 0, sizeof(t->win_rejected));
}

bool
comp_tpr_session_begin_weave(struct comp_tpr_session *s, uint64_t *out_residual_ns, uint64_t *out_horizon_ns)
{
	if (out_residual_ns != NULL) {
		*out_residual_ns = 0;
	}
	if (out_horizon_ns != NULL) {
		*out_horizon_ns = 0;
	}
	if (s == NULL) {
		return false;
	}
	const uint64_t now_ns = (uint64_t)os_monotonic_get_ns();
	os_mutex_lock(&s->lock);
	const struct comp_tpr_publish p = comp_tpr_begin_weave(&s->t, now_ns, s->env_mode);
	if (p.horizon_ns != 0) {
		s->ever_published = true;
	}
	if (p.source == COMP_WEAVE_PF_SOURCE_GRID && !s->logged_grid) {
		s->logged_grid = true;
		U_LOG_W(
		    "#206: [texture-target %s] present report - horizon now on the panel's vsync grid: period "
		    "%.3f ms, deadline offset %.2f ms, this weave's target %.2f ms out",
		    s->tier, s->t.pf.grid.period_ns / 1e6, s->t.pf.deadline_ns / 1e6, p.horizon_ns / 1e6);
	}
	if (now_ns - s->last_log_ns > COMP_TPR_LOG_PERIOD_NS) {
		s->last_log_ns = now_ns;
		comp_tpr_log_summary(s, now_ns);
	}
	const bool call = s->ever_published;
	os_mutex_unlock(&s->lock);
	if (out_residual_ns != NULL) {
		*out_residual_ns = p.residual_ns;
	}
	if (out_horizon_ns != NULL) {
		*out_horizon_ns = p.horizon_ns;
	}
	return call;
}

void
comp_tpr_session_end_weave(struct comp_tpr_session *s)
{
	if (s == NULL) {
		return;
	}
	const uint64_t now_ns = (uint64_t)os_monotonic_get_ns();
	os_mutex_lock(&s->lock);
	(void)comp_tpr_end_weave(&s->t, now_ns);
	os_mutex_unlock(&s->lock);
}

void
comp_tpr_session_report(struct comp_tpr_session *s, const struct comp_tpr_entry *entries, uint32_t count)
{
	if (s == NULL || entries == NULL || count == 0) {
		return;
	}
	if (count > COMP_TPR_MAX_ENTRIES) {
		count = COMP_TPR_MAX_ENTRIES;
	}
	const uint64_t now_ns = (uint64_t)os_monotonic_get_ns();
	os_mutex_lock(&s->lock);
	for (uint32_t i = 0; i < count; i++) {
		uint64_t weave = 0;
		const enum comp_tpr_verdict v = comp_tpr_report_one(&s->t, &entries[i], now_ns, &weave);
		if (v == COMP_TPR_ACCEPTED && !s->logged_first) {
			s->logged_first = true;
			const struct comp_tpr_weave *w = &s->t.ring[weave % COMP_TPR_RING];
			U_LOG_W(
			    "#206: [texture-target %s] present report - first entry accepted (kind %s): weave->present "
			    "%.2f ms; the display processor's horizon follows the app's present times once %d are in "
			    "(published predictor: %s; DXR_TEXTURE_PRESENT_REPORT=0 ignores them)",
			    s->tier, comp_tpr_kind_str(entries[i].kind),
			    ((uint64_t)entries[i].present_ns - w->start_ns) / 1e6, COMP_WEAVE_PF_MIN_REPORTS,
			    comp_tpr_mode_str(comp_tpr_predictor_for_kind(entries[i].kind, s->env_mode)));
		} else if (v != COMP_TPR_ACCEPTED && !s->logged_reject) {
			s->logged_reject = true;
			U_LOG_W(
			    "#206: [texture-target %s] present report - first entry REJECTED (verdict %d: 1 bad "
			    "time/kind, 2 present before sample, 3 no weave done at the sample time, 4 duplicate, 5 "
			    "latency > 200 ms); sample %" PRId64 " present %" PRId64
			    " kind %u, newest weave done at "
			    "%" PRIu64 ". Counted in the 5 s summary from here on",
			    s->tier, (int)v, entries[i].sample_ns, entries[i].present_ns, entries[i].kind,
			    s->t.last_done_ns);
		}
	}
	os_mutex_unlock(&s->lock);
}

uint64_t
comp_tpr_session_last_woven_ns(struct comp_tpr_session *s)
{
	if (s == NULL) {
		return 0;
	}
	os_mutex_lock(&s->lock);
	const uint64_t v = comp_tpr_last_woven_ns(&s->t);
	os_mutex_unlock(&s->lock);
	return v;
}

void
comp_tpr_session_mark_wait_frame(struct comp_tpr_session *s)
{
	if (s == NULL) {
		return;
	}
	const uint64_t now_ns = (uint64_t)os_monotonic_get_ns();
	os_mutex_lock(&s->lock);
	comp_tpr_mark_wait_frame(&s->t, now_ns);
	os_mutex_unlock(&s->lock);
}

uint64_t
comp_tpr_session_lookahead_ns(struct comp_tpr_session *s, uint64_t period_ns)
{
	if (s == NULL) {
		return 0;
	}
	const uint64_t now_ns = (uint64_t)os_monotonic_get_ns();
	os_mutex_lock(&s->lock);
	const uint64_t v = comp_tpr_lookahead_ns(&s->t, now_ns, period_ns);
	os_mutex_unlock(&s->lock);
	return v;
}
