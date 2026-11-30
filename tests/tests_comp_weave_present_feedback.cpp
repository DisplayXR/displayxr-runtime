// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the present-owner #206 residual from caller present
 *         feedback (XR_DXR_weave spec v21).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_weave_present_feedback.h"

#include <cmath>
#include <cstring>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P90 = 11111111ULL;
static constexpr uint64_t P60 = 16666666ULL;
static constexpr uint64_t T0 = 1000ULL * MS; // nothing here starts at time 0

namespace {

struct Sim
{
	comp_weave_pf pf = {};
	uint64_t fence = 0;
	uint64_t now = T0;

	//! One submit: weave starts now, returns the new fenceValue.
	uint64_t
	submit(uint64_t period)
	{
		now += period;
		fence++;
		comp_weave_pf_record(&pf, fence, now);
		return fence;
	}

	//! Report frame @p f (woven at @p start) as presented @p residual later.
	comp_weave_pf_verdict
	report(uint64_t f, uint64_t start, uint64_t residual)
	{
		return comp_weave_pf_report(&pf, f, (int64_t)(start + residual), now);
	}

	//! Submit + report the same frame at once (the residual is what matters).
	comp_weave_pf_verdict
	frame(uint64_t period, uint64_t residual)
	{
		const uint64_t f = submit(period);
		return report(f, now, residual);
	}
};

} // namespace

TEST_CASE("weave present feedback: unknown until a report is accepted")
{
	Sim s;
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);
	s.submit(P90);
	s.submit(P90);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);
	CHECK(comp_weave_pf_predict(nullptr, s.now) == 0);
}

TEST_CASE("weave present feedback: steady state predicts the residual")
{
	Sim s;
	for (int i = 0; i < 200; i++) {
		// +-0.2 ms of jitter around 33 ms.
		const uint64_t r = 33 * MS + (uint64_t)((i * 7) % 5) * (MS / 10) - 2 * (MS / 10);
		REQUIRE(s.frame(P90, r) == COMP_WEAVE_PF_ACCEPTED);
	}
	const uint64_t p = comp_weave_pf_predict(&s.pf, s.now);
	CHECK(p >= 33 * MS - MS / 5);
	CHECK(p <= 33 * MS + MS / 5);
	CHECK(s.pf.accepted_total == 200);
	CHECK(s.pf.rejected_total == 0);
}

TEST_CASE("weave present feedback: nothing is published before the minimum report count")
{
	Sim s;
	// The first frame after the tile appears is slow (seen on device: 155 ms).
	REQUIRE(s.frame(P90, 155 * MS) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);
	for (int i = 1; i < COMP_WEAVE_PF_MIN_REPORTS - 1; i++) {
		REQUIRE(s.frame(P90, 33 * MS) == COMP_WEAVE_PF_ACCEPTED);
		CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);
	}
	// The report that reaches the minimum publishes, and the slow first frame
	// is outvoted by the median.
	REQUIRE(s.frame(P90, 33 * MS) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 33 * MS);
}

TEST_CASE("weave present feedback: a step change is followed within the window")
{
	Sim s;
	for (int i = 0; i < 50; i++) {
		s.frame(P90, 33 * MS);
	}
	REQUIRE(comp_weave_pf_predict(&s.pf, s.now) == 33 * MS);

	// 90 Hz -> 60 Hz: the residual steps to 61 ms.
	int frames_to_follow = 0;
	for (int i = 1; i <= COMP_WEAVE_PF_MEDIAN; i++) {
		s.frame(P60, 61 * MS);
		if (frames_to_follow == 0 && comp_weave_pf_predict(&s.pf, s.now) == 61 * MS) {
			frames_to_follow = i;
		}
	}
	CHECK(frames_to_follow > 1); // one sample alone must not move it
	CHECK(frames_to_follow <= COMP_WEAVE_PF_MEDIAN);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 61 * MS);

	// ... and back.
	for (int i = 0; i < COMP_WEAVE_PF_MEDIAN; i++) {
		s.frame(P90, 33 * MS);
	}
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 33 * MS);
}

TEST_CASE("weave present feedback: an isolated late frame does not move the median")
{
	Sim s;
	for (int i = 0; i < 20; i++) {
		s.frame(P90, 33 * MS);
	}
	REQUIRE(s.frame(P90, 77 * MS) == COMP_WEAVE_PF_ACCEPTED); // plausible, just late
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 33 * MS);
}

TEST_CASE("weave present feedback: implausible residuals are rejected")
{
	Sim s;
	for (int i = 0; i < 20; i++) {
		s.frame(P90, 33 * MS);
	}
	const uint64_t accepted = s.pf.accepted_total;

	// Presented before / exactly when the weave started.
	uint64_t f = s.submit(P90);
	CHECK(comp_weave_pf_report(&s.pf, f, (int64_t)(s.now - MS), s.now) == COMP_WEAVE_PF_REJECTED_RANGE);
	f = s.submit(P90);
	CHECK(comp_weave_pf_report(&s.pf, f, (int64_t)s.now, s.now) == COMP_WEAVE_PF_REJECTED_RANGE);
	// Non-positive timestamps.
	f = s.submit(P90);
	CHECK(comp_weave_pf_report(&s.pf, f, 0, s.now) == COMP_WEAVE_PF_REJECTED_RANGE);
	f = s.submit(P90);
	CHECK(comp_weave_pf_report(&s.pf, f, -5, s.now) == COMP_WEAVE_PF_REJECTED_RANGE);
	// Above the ceiling; exactly on it is still a measurement.
	CHECK(s.frame(P90, COMP_WEAVE_PF_MAX_RESIDUAL_NS + 1) == COMP_WEAVE_PF_REJECTED_RANGE);
	CHECK(s.frame(P90, COMP_WEAVE_PF_MAX_RESIDUAL_NS) == COMP_WEAVE_PF_ACCEPTED);

	CHECK(s.pf.accepted_total == accepted + 1);
	CHECK(s.pf.rejected_total == 5);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 33 * MS);
}

TEST_CASE("weave present feedback: unknown fenceValues are rejected")
{
	Sim s;
	// Nothing recorded at all.
	CHECK(comp_weave_pf_report(&s.pf, 7, (int64_t)(s.now + 33 * MS), s.now) == COMP_WEAVE_PF_REJECTED_UNKNOWN);
	// 0 is never a returned fenceValue.
	CHECK(comp_weave_pf_report(&s.pf, 0, (int64_t)(s.now + 33 * MS), s.now) == COMP_WEAVE_PF_REJECTED_UNKNOWN);

	const uint64_t f = s.submit(P90);
	const uint64_t start = s.now;
	// A value from the future, and one that shares f's slot but is not f.
	CHECK(s.report(f + 1, start, 33 * MS) == COMP_WEAVE_PF_REJECTED_UNKNOWN);
	CHECK(s.report(f + COMP_WEAVE_PF_RING, start, 33 * MS) == COMP_WEAVE_PF_REJECTED_UNKNOWN);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);

	// The real one is still there; a repeat of it is not.
	CHECK(s.report(f, start, 33 * MS) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(s.report(f, start, 33 * MS) == COMP_WEAVE_PF_REJECTED_UNKNOWN);
	CHECK(s.pf.accepted_total == 1);
	CHECK(s.pf.rejected_total == 5);

	// A NULL filter and unrecordable inputs are harmless.
	CHECK(comp_weave_pf_report(nullptr, f, 1, s.now) == COMP_WEAVE_PF_REJECTED_UNKNOWN);
	comp_weave_pf_record(nullptr, 1, 1);
	comp_weave_pf_record(&s.pf, 0, s.now);
	comp_weave_pf_record(&s.pf, 99, 0);
	CHECK(s.report(99, s.now, 33 * MS) == COMP_WEAVE_PF_REJECTED_UNKNOWN);
}

TEST_CASE("weave present feedback: the ring wraps")
{
	Sim s;
	// A frame whose report never came, then enough submits to overwrite it.
	const uint64_t lost = s.submit(P90);
	const uint64_t lost_start = s.now;
	for (int i = 0; i < COMP_WEAVE_PF_RING - 1; i++) {
		s.submit(P90);
	}
	// Still in the ring: exactly RING submits are remembered.
	const uint64_t oldest_kept = lost;
	CHECK(s.report(oldest_kept, lost_start, 33 * MS) == COMP_WEAVE_PF_ACCEPTED);

	const uint64_t lost2 = s.submit(P90);
	const uint64_t lost2_start = s.now;
	for (int i = 0; i < COMP_WEAVE_PF_RING; i++) {
		s.submit(P90);
	}
	CHECK(s.report(lost2, lost2_start, 33 * MS) == COMP_WEAVE_PF_REJECTED_UNKNOWN);

	// Many wraps, each frame reported 3 submits late: all resolve.
	uint64_t starts[4] = {0, 0, 0, 0};
	uint64_t fences[4] = {0, 0, 0, 0};
	uint64_t ok = 0;
	for (int i = 0; i < 1000; i++) {
		const uint64_t f = s.submit(P90);
		if (i >= 3) {
			const int k = (i - 3) % 4;
			ok += s.report(fences[k], starts[k], 33 * MS) == COMP_WEAVE_PF_ACCEPTED ? 1 : 0;
		}
		fences[i % 4] = f;
		starts[i % 4] = s.now;
	}
	CHECK(ok == 997);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 33 * MS);
}

TEST_CASE("weave present feedback: stale feedback reads unknown, then restarts")
{
	Sim s;
	for (int i = 0; i < 20; i++) {
		s.frame(P90, 33 * MS);
	}
	const uint64_t last = s.now;
	CHECK(comp_weave_pf_predict(&s.pf, last + COMP_WEAVE_PF_STALE_NS) == 33 * MS);
	CHECK(comp_weave_pf_predict(&s.pf, last + COMP_WEAVE_PF_STALE_NS + 1) == 0);

	// Submits continue without reports: still unknown.
	for (int i = 0; i < 120; i++) {
		s.submit(P60);
	}
	REQUIRE(s.now - last > COMP_WEAVE_PF_STALE_NS);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);

	// Reports resume at another rate: the old window does not outvote them, and
	// the reset window needs the minimum count again before it publishes.
	for (int i = 1; i < COMP_WEAVE_PF_MIN_REPORTS; i++) {
		REQUIRE(s.frame(P60, 61 * MS) == COMP_WEAVE_PF_ACCEPTED);
		CHECK(comp_weave_pf_predict(&s.pf, s.now) == 0);
	}
	REQUIRE(s.frame(P60, 61 * MS) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 61 * MS);
}

TEST_CASE("weave present feedback: reports arriving out of order")
{
	Sim s;
	uint64_t fences[8];
	uint64_t starts[8];
	for (int i = 0; i < 8; i++) {
		fences[i] = s.submit(P90);
		starts[i] = s.now;
	}
	// Each frame has its own residual; delivered newest-first, in two batches.
	static const int order[8] = {3, 1, 2, 0, 7, 5, 6, 4};
	for (int i = 0; i < 8; i++) {
		const int k = order[i];
		const uint64_t r = (30 + (uint64_t)k) * MS; // 30..37 ms
		REQUIRE(s.report(fences[k], starts[k], r) == COMP_WEAVE_PF_ACCEPTED);
	}
	// Each resolved against ITS OWN weave start: median of 30..37 (upper middle).
	CHECK(comp_weave_pf_predict(&s.pf, s.now) == 34 * MS);
	CHECK(s.pf.accepted_total == 8);
	CHECK(s.pf.rejected_total == 0);
}

TEST_CASE("weave present feedback: the summary window")
{
	Sim s;
	comp_weave_pf_stats st = comp_weave_pf_take_stats(&s.pf, s.now);
	CHECK(st.accepted == 0);
	CHECK(st.min_ns == 0);
	CHECK(st.median_ns == 0);

	s.frame(P90, 32 * MS);
	s.frame(P90, 33 * MS);
	s.frame(P90, 35 * MS);
	s.frame(P90, 600 * MS); // rejected
	st = comp_weave_pf_take_stats(&s.pf, s.now);
	CHECK(st.accepted == 3);
	CHECK(st.rejected == 1);
	CHECK(st.min_ns == 32 * MS);
	CHECK(st.max_ns == 35 * MS);
	CHECK(st.median_ns == 33 * MS);

	// Taking clears the window, not the filter.
	st = comp_weave_pf_take_stats(&s.pf, s.now);
	CHECK(st.accepted == 0);
	CHECK(st.rejected == 0);
	CHECK(st.median_ns == 33 * MS);
	CHECK(comp_weave_pf_take_stats(nullptr, s.now).accepted == 0);
}

/*
 * The vsync grid (per-weave target).
 */

namespace {

//! A panel at @ref period with vsyncs at v0 + k * period, and a caller whose
//! weave reaches the glass on the first vsync at or after start + deadline.
struct Panel
{
	comp_weave_pf pf = {};
	uint64_t period;
	uint64_t deadline;
	uint64_t v0 = T0 + 3 * MS;
	uint64_t fence = 0;
	uint64_t rng = 12345;

	Panel(uint64_t p, uint64_t d) : period(p), deadline(d) {}

	uint64_t
	vsync_at_or_after(uint64_t t) const
	{
		return t <= v0 ? v0 : v0 + ((t - v0 + period - 1) / period) * period;
	}

	//! A weave phase that wanders over the whole period (deterministic).
	uint64_t
	jitter()
	{
		rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
		return (rng >> 33) % period;
	}

	struct Result
	{
		uint64_t stated; //!< absolute, 0 = none
		uint64_t actual;
	};

	//! One weave starting at @p start: publish (grid or median), record, present, report.
	Result
	weave(uint64_t start, bool grid)
	{
		uint64_t h = grid ? comp_weave_pf_predict_grid(&pf, start, start) : 0;
		if (h == 0) {
			h = comp_weave_pf_predict(&pf, start);
		}
		const uint64_t stated = h != 0 ? start + h : 0;
		fence++;
		comp_weave_pf_record_stated(&pf, fence, start, stated);
		const uint64_t actual = vsync_at_or_after(start + deadline);
		comp_weave_pf_report(&pf, fence, (int64_t)actual, actual + 2 * MS);
		return {stated, actual};
	}

	//! @p n weaves, one per period, at a wandering phase.
	void
	run(uint32_t n, bool grid, uint64_t *start)
	{
		for (uint32_t i = 0; i < n; i++) {
			*start += period;
			weave(*start - period / 2 + jitter() / 2, grid);
		}
	}
};

} // namespace

TEST_CASE("vblank grid: steps_to is the per-session route's formula")
{
	// The inline formula comp_target_swapchain_predict_scanout_ns had before it
	// moved here, with its half-millisecond tolerance.
	const uint64_t tol = MS / 2;
	auto old = [&](uint64_t anchor, uint64_t period, uint64_t earliest) -> uint64_t {
		uint64_t k = 0;
		if (earliest > anchor + tol) {
			k = (earliest - anchor - tol + period - 1) / period;
		}
		return k;
	};
	const uint64_t a = T0;
	for (uint64_t e = a - 5 * MS; e < a + 80 * MS; e += 137 * 1000) {
		CHECK(comp_vblank_grid_steps_to(a, P60, e, tol) == old(a, P60, e));
	}
	CHECK(comp_vblank_grid_steps_to(a, 0, a + 50 * MS, tol) == 0);
	// A hair (< tol) past a vsync is still that vsync.
	CHECK(comp_vblank_grid_steps_to(a, P60, a + P60 + MS / 4, tol) == 1);
	CHECK(comp_vblank_grid_steps_to(a, P60, a + P60 + MS, tol) == 2);

	comp_vblank_grid g = {};
	CHECK(comp_vblank_grid_first_at_or_after(&g, a, a + MS, tol) == 0); // untrusted
	REQUIRE(comp_vblank_grid_set_period(&g, P60));
	REQUIRE(comp_vblank_grid_observe(&g, a));
	CHECK(comp_vblank_grid_first_at_or_after(&g, a + MS, a + 20 * MS, tol) == a + 2 * P60);
	CHECK(comp_vblank_grid_first_at_or_after(&g, a + 600 * MS, a + 620 * MS, tol) == 0); // stale
}

TEST_CASE("weave present feedback grid: the period from present spacings")
{
	// 1 and 2 periods (a skipped vsync) at 59.84 Hz.
	const uint64_t p = 16711229ULL;
	uint64_t d[COMP_WEAVE_PF_DELTAS];
	for (uint32_t i = 0; i < COMP_WEAVE_PF_DELTAS; i++) {
		d[i] = (i % 5 == 3) ? 2 * p : p;
	}
	CHECK(comp_weave_pf_estimate_period(d, COMP_WEAVE_PF_DELTAS) == p);
	CHECK(comp_weave_pf_estimate_period(d, COMP_WEAVE_PF_PERIOD_MIN_DELTAS - 1) == 0);
	// Mostly spacings that agree on nothing: refused.
	const uint64_t junk[8] = {10 * MS, 13 * MS, 17 * MS, 23 * MS, 29 * MS, 37 * MS, 41 * MS, 7 * MS};
	CHECK(comp_weave_pf_estimate_period(junk, 8) == 0);
}

TEST_CASE("weave present feedback grid: the deadline offset is the middle of the shared range")
{
	// Residuals of a 22 ms deadline at many phases of a 16.67 ms period: every
	// interval (r - P, r] holds the deadline, and their common range is
	// (38 - P, 22.1]. The estimate is its middle.
	uint64_t r[8] = {22 * MS + 100000, 30 * MS, 38 * MS, 25 * MS, 35 * MS, 23 * MS, 33 * MS, 28 * MS};
	const uint64_t lo = 38 * MS - P60, hi = 22 * MS + 100000;
	CHECK(comp_weave_pf_learn_deadline(r, 8, P60) == lo + (hi - lo) / 2);
	// One frame a whole period late is outvoted; the range is then (35 - P, 22.1].
	r[2] = 22 * MS + P60 + 3 * MS;
	const uint64_t lo2 = 35 * MS - P60;
	CHECK(comp_weave_pf_learn_deadline(r, 8, P60) == lo2 + (hi - lo2) / 2);
	// Phase-locked: every residual the same, so the range is a whole period and
	// the estimate sits half a period under it (margin for jitter both ways).
	uint64_t same[6] = {30 * MS, 30 * MS, 30 * MS, 30 * MS, 30 * MS, 30 * MS};
	CHECK(comp_weave_pf_learn_deadline(same, 6, P60) == 30 * MS - P60 / 2);
	// Never below 0: a present never precedes its weave.
	uint64_t small[3] = {3 * MS, 4 * MS, 5 * MS};
	CHECK(comp_weave_pf_learn_deadline(small, 3, P60) == 3 * MS / 2);
	CHECK(comp_weave_pf_learn_deadline(r, 8, 0) == 0);
	CHECK(comp_weave_pf_learn_deadline(r, 0, P60) == 0);
}

namespace {

//! The review's scenario harness: weave phase (fixed, drifting or straddling a
//! deadline), Gaussian start jitter, reports arriving @ref lag frames late, and
//! a random fraction of presents a whole period late.
struct Scenario
{
	double phase_ms, sigma_ms, deadline_ms, miss, drift_ms; // drift per frame, signed
	int lag;
};

uint64_t g_rng = 88172645463325252ULL;
double
urand()
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (double)(g_rng >> 11) / 9007199254740992.0;
}
double
gauss()
{
	const double u = urand() + 1e-12, v = urand();
	return std::sqrt(-2 * std::log(u)) * std::cos(6.283185307 * v);
}

//! Wrong-vsync percentage of stated weaves after a 200-frame warm-up.
double
wrong_pct(const Scenario &c, bool grid)
{
	g_rng = 88172645463325252ULL; // both arms see the same draws
	static comp_weave_pf pf;
	memset(&pf, 0, sizeof(pf));
	const uint64_t P = 16711229ULL, v0 = 1000000ULL * MS;
	constexpr int N = 4000;
	static uint64_t act[N];
	uint64_t ok = 0, bad = 0;
	const double pms = P / 1e6;
	for (int i = 0; i < N; i++) {
		if (i - c.lag >= 0) {
			const int f = i - c.lag;
			comp_weave_pf_report(&pf, (uint64_t)f + 1, (int64_t)act[f], v0 + (uint64_t)i * P);
		}
		double ph = c.phase_ms + std::fmod(i * c.drift_ms, pms);
		if (ph < 0) {
			ph += pms;
		}
		const int64_t s = (int64_t)(v0 + (uint64_t)i * P) + (int64_t)((ph + c.sigma_ms * gauss()) * 1e6);
		uint64_t h = grid ? comp_weave_pf_predict_grid(&pf, (uint64_t)s, (uint64_t)s) : 0;
		if (h == 0) {
			h = comp_weave_pf_predict(&pf, (uint64_t)s);
		}
		const uint64_t t = (uint64_t)s + (uint64_t)(c.deadline_ms * 1e6);
		uint64_t a = v0 + ((t - v0 + P - 1) / P) * P;
		if (urand() < c.miss) {
			a += P;
		}
		act[i] = a;
		comp_weave_pf_record_stated(&pf, (uint64_t)i + 1, (uint64_t)s, h != 0 ? (uint64_t)s + h : 0);
		if (i < 200 || h == 0) {
			continue;
		}
		const int64_t e = (int64_t)((uint64_t)s + h) - (int64_t)a;
		if (e < (int64_t)P / 2 && e > -(int64_t)P / 2) {
			ok++;
		} else {
			bad++;
		}
	}
	return 100.0 * (double)bad / (double)(ok + bad);
}

} // namespace

TEST_CASE("weave present feedback grid: never worse than the median, in every scenario")
{
	// The bar is the median arm on the same draws. Random whole-period misses
	// are unpredictable by either, so they get half a point of slack.
	struct Named
	{
		const char *name;
		Scenario c;
		double grid_max; // absolute ceiling for the grid arm, %
	};
	const Named cases[] = {
	    {"phase-locked, 0.3 ms jitter", {2, 0.3, 6, 0, 0, 3}, 0.5},
	    {"phase-locked, 2 ms jitter", {2, 2.0, 6, 0, 0, 3}, 0.5},
	    {"phase-locked, 22 ms deadline, 1 ms jitter", {2, 1.0, 22, 0, 0, 3}, 0.5},
	    {"phase-locked, 5% missed frames", {2, 1.0, 22, 0.05, 0, 3}, 7},
	    {"straddling a vsync", {4.5, 1.0, 12.2, 0, 0, 3}, 4},
	    {"straddling, 5% missed frames", {4.5, 1.0, 12.2, 0.05, 0, 3}, 10},
	    {"drift later +0.045 ms/frame, lag 4", {0, 0.2, 22, 0, 0.045, 4}, 2},
	    {"drift later +0.15 ms/frame, lag 4", {0, 0.2, 22, 0, 0.15, 4}, 5},
	    {"drift later +0.25 ms/frame, lag 2", {0, 0.2, 22, 0, 0.25, 2}, 5},
	    {"drift later +0.25 ms/frame, lag 4", {0, 0.2, 22, 0, 0.25, 4}, 8},
	    {"drift earlier -0.15 ms/frame, lag 4", {0, 0.2, 22, 0, -0.15, 4}, 5},
	    {"drift +0.37 ms/frame, 5% missed, lag 3", {0, 0.3, 22, 0.05, 0.37, 3}, 15},
	};
	for (const Named &n : cases) {
		const double m = wrong_pct(n.c, false);
		const double g = wrong_pct(n.c, true);
		INFO(n.name << ": wrong vsync, median " << m << "% grid " << g << "%");
		CHECK(g <= m + 0.5);
		CHECK(g <= n.grid_max);
	}
}

TEST_CASE("weave present feedback grid: per-weave targets hit the vsync the median misses")
{
	const uint64_t p = 16711229ULL; // 59.84 Hz
	Panel med(p, 22 * MS);
	Panel grd(p, 22 * MS);
	uint64_t s1 = T0 + 20 * MS, s2 = s1;
	med.run(60, false, &s1); // warm up both the same way
	grd.run(60, true, &s2);
	(void)comp_weave_pf_take_grid_stats(&med.pf);
	(void)comp_weave_pf_take_grid_stats(&grd.pf);
	REQUIRE(grd.pf.grid.period_ns == p);

	med.run(300, false, &s1);
	grd.run(300, true, &s2);
	const comp_weave_pf_grid_stats m = comp_weave_pf_take_grid_stats(&med.pf);
	const comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&grd.pf);
	INFO("median exact " << m.exact << " late " << m.late << " early " << m.early);
	INFO("grid exact " << g.exact << " late " << g.late << " early " << g.early);
	CHECK(g.exact + g.late + g.early == 300);
	CHECK(g.published[COMP_WEAVE_PF_SOURCE_GRID] == 0); // the harness does not count; the route does
	CHECK(g.exact >= 285);                              // >= 95%: the wandering phase is followed
	CHECK(m.exact < g.exact);                           // one number for every weave is not
	CHECK(g.abs_err_p50_ms < 1.0);
	CHECK(g.landed[1] + g.landed[2] == 300); // a 22 ms deadline lands on the 2nd or 3rd vsync
	// Targets are on the panel's grid.
	const Panel::Result r = grd.weave(s2 + p, true);
	CHECK((r.stated - grd.v0) % p == 0);
	CHECK(r.stated == r.actual);
}

TEST_CASE("weave present feedback grid: unknown until the grid exists, then follows a mode change")
{
	Panel s(P60, 20 * MS);
	uint64_t t = T0 + 20 * MS;
	// Nothing reported yet: no grid horizon.
	CHECK(comp_weave_pf_predict_grid(&s.pf, t, t) == 0);
	s.run(4, true, &t); // fewer spacings than the period needs
	CHECK(comp_weave_pf_predict_grid(&s.pf, t + P60, t + P60) == 0);
	s.run(20, true, &t);
	CHECK(comp_weave_pf_predict_grid(&s.pf, t + P60, t + P60) != 0);

	// The platform switches the panel to 90 Hz.
	s.v0 = s.vsync_at_or_after(t + 5 * MS);
	s.period = P90;
	s.run(40, true, &t);
	CHECK(s.pf.grid.period_ns == P90);
	CHECK(s.pf.grid.period_changes == 1);
	(void)comp_weave_pf_take_grid_stats(&s.pf);
	s.run(100, true, &t);
	const comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&s.pf);
	CHECK(g.exact >= 92);
}

TEST_CASE("weave present feedback grid: a silence drops the learned grid inputs")
{
	Panel s(P60, 22 * MS);
	uint64_t t = T0 + 20 * MS;
	s.run(40, true, &t);
	REQUIRE(s.pf.deadline_ns != 0);
	t += 2000 * MS; // > COMP_WEAVE_PF_STALE_NS
	CHECK(comp_weave_pf_predict_grid(&s.pf, t, t) == 0);
	s.run(1, true, &t);
	CHECK(s.pf.recent_r_count == 1);
	CHECK(s.pf.delta_count == 0); // the spacing across the silence is not a period
}
