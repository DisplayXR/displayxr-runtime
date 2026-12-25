// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the present-owner #206 residual from caller present
 *         feedback (XR_DXR_weave spec v21).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_weave_present_feedback.h"
#include "util/comp_weave_next_display.h"
#include "weave_pf_replay.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

namespace {

//! Spacings of whole refreshes of @p p, with @p jitter_ns of scatter (deterministic).
std::vector<uint64_t>
spacings(uint64_t p, const std::vector<int> &refreshes, uint64_t jitter_ns, uint64_t seed)
{
	std::vector<uint64_t> d;
	for (int k : refreshes) {
		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		const int64_t j =
		    jitter_ns != 0 ? (int64_t)((seed >> 33) % (2 * jitter_ns + 1)) - (int64_t)jitter_ns : 0;
		d.push_back((uint64_t)((int64_t)(k * p) + j));
	}
	return d;
}

} // namespace

TEST_CASE("weave present feedback grid: a presenter below the panel rate, from the spacings alone")
{
	// About 25 frames/s on a 59.94 Hz panel: spacings of 2 and 3 refreshes,
	// mostly 2, the odd 1 and 4.
	const uint64_t p = 16683333ULL;
	const std::vector<uint64_t> d = spacings(p, {2, 3, 2, 2, 3, 2, 1, 3, 2, 3, 2, 2, 3, 4, 2, 3}, 0, 1);
	const uint32_t n = (uint32_t)d.size();
	// The estimate alone reads the commonest multiple: 2 refreshes.
	CHECK(comp_weave_pf_estimate_period(d.data(), n) == 2 * p);
	// The 3s fit no multiple of that, and all fit p: the finer grid.
	comp_weave_pf_period_est est;
	const uint64_t f = comp_weave_pf_estimate_period_ex(d.data(), n, 0, 0, 0, &est);
	CHECK(f == p);
	CHECK(est.k == 2);
	CHECK_FALSE(est.by_panel);
	CHECK(est.measured_ns == 2 * p);
	// With the panel's nominal period the same (the finer grid already found it).
	CHECK(comp_weave_pf_estimate_period_ex(d.data(), n, 0, P60, 0, &est) == p);

	// Only two refreshes, every time (30 frames/s): nothing in the spacings
	// tells it from a 30 Hz panel. Without a panel period it reads as 30 Hz,
	// which still predicts these presents; with one it is divided down.
	const std::vector<uint64_t> h = spacings(p, std::vector<int>(16, 2), 0, 1);
	CHECK(comp_weave_pf_estimate_period_ex(h.data(), 16, 0, 0, 0, &est) == 2 * p);
	CHECK(est.k == 0);
	CHECK(comp_weave_pf_estimate_period_ex(h.data(), 16, 0, P60, 0, &est) == p);
	CHECK(est.k == 2);
	CHECK(est.by_panel);
	CHECK(est.measured_ns == 2 * p); // the measured value is divided, not the nominal one used
	// Three refreshes (20 frames/s): 50 ms, above any refresh the grid takes.
	const std::vector<uint64_t> t = spacings(p, std::vector<int>(16, 3), 0, 1);
	CHECK(comp_weave_pf_estimate_period_ex(t.data(), 16, 0, P60, 0, &est) == p);
	CHECK(est.k == 3);
}

TEST_CASE("weave present feedback grid: the panel's period divides only a multiple of itself")
{
	comp_weave_pf_period_est est;
	const uint64_t P30 = 2 * P60 + 1, P120 = P60 / 2;
	// A true 30 Hz panel, said to be 30 Hz: 1-3 refreshes, 1.5 ms jitter. Unchanged.
	const std::vector<int> mix = {1, 1, 2, 1, 1, 3, 1, 1, 2, 1, 1, 1, 2, 1, 1, 1};
	const std::vector<uint64_t> d30 = spacings(P30, mix, 1500 * 1000, 7);
	const uint64_t e30 = comp_weave_pf_estimate_period(d30.data(), 16);
	CHECK(comp_weave_pf_estimate_period_ex(d30.data(), 16, 0, P30, 0, &est) == e30);
	CHECK(est.k == 0);
	CHECK(e30 > P30 - MS);
	CHECK(e30 < P30 + MS);
	// The same without a panel period: no finer grid is invented.
	CHECK(comp_weave_pf_estimate_period_ex(d30.data(), 16, 0, 0, 0, &est) == e30);
	CHECK(est.k == 0);
	// A panel at 120 Hz while the owner still says 60 Hz: the measurement wins.
	const std::vector<uint64_t> d120 = spacings(P120, mix, 0, 7);
	CHECK(comp_weave_pf_estimate_period_ex(d120.data(), 16, 0, P60, 0, &est) == P120);
	CHECK(est.k == 0);
	// 60 frames/s on the 60 Hz panel it is said to be: unchanged.
	const std::vector<uint64_t> d60 = spacings(P60, mix, 200 * 1000, 7);
	const uint64_t e60 = comp_weave_pf_estimate_period(d60.data(), 16);
	CHECK(comp_weave_pf_estimate_period_ex(d60.data(), 16, 0, P60, 0, &est) == e60);
	CHECK(est.k == 0);
	// 90 Hz under a 60 Hz hint: no multiple, unchanged.
	const std::vector<uint64_t> d90 = spacings(P90, std::vector<int>(16, 2), 0, 7);
	CHECK(comp_weave_pf_estimate_period_ex(d90.data(), 16, 0, P60, 0, &est) == 2 * P90);
	CHECK(est.k == 0);
	// 120 Hz at 4 and 5 refreshes under a stale 60 Hz hint: 33.3 ms is 2 x the
	// hint, but the 41.7s are no multiple of it, so the hint is not trusted.
	const std::vector<uint64_t> d45 = spacings(P120, {4, 4, 5, 4, 4, 4, 5, 4, 4, 4, 4, 5, 4, 4, 4, 4}, 0, 7);
	CHECK(comp_weave_pf_estimate_period_ex(d45.data(), 16, 0, P60, 0, &est) == 4 * P120);
	CHECK(est.k == 0);
	// The limit: a real 30 Hz panel under a stale 60 Hz hint, every spacing a
	// multiple of both, is read as a caller at 30 frames/s on 60 Hz.
	const std::vector<uint64_t> s30 = spacings(P30, std::vector<int>(16, 1), 0, 7);
	CHECK(comp_weave_pf_estimate_period_ex(s30.data(), 16, 0, P60, 0, &est) == P30 / 2);
	CHECK(est.k == 2);
}

TEST_CASE("weave present feedback grid: no finer grid out of jitter on a 30 Hz panel")
{
	// Every spacing a whole number (1..4) of 33.3 ms with up to +-4 ms of
	// scatter, 2000 windows: never a period finer than the panel's. (The rule
	// does fire, correctly, where the estimate alone read 66.7 ms off a lower
	// quartile of two refreshes: the 1s and 3s are odd multiples of half that.)
	const uint64_t P30 = 2 * P60;
	uint64_t seed = 99;
	uint32_t finer = 0, fixed = 0;
	for (int w = 0; w < 2000; w++) {
		std::vector<int> k(16);
		for (int &x : k) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			x = 1 + (int)((seed >> 40) % 4);
		}
		const std::vector<uint64_t> d = spacings(P30, k, 4 * MS, seed);
		comp_weave_pf_period_est est;
		const uint64_t p = comp_weave_pf_estimate_period_ex(d.data(), 16, 0, 0, 0, &est);
		finer += est.k != 0 && p < P30 * 7 / 8 ? 1u : 0u; // the rule went below the panel
		fixed += est.k != 0 && p > P30 - 2 * MS && p < P30 + 2 * MS ? 1u : 0u;
	}
	CHECK(finer == 0);
	INFO("windows the rule corrected to 33.3 ms: " << fixed);
	// One or two spacings at odd multiples of half the period (a pause of 3.5
	// refreshes) are not a finer grid either.
	std::vector<uint64_t> d = spacings(P30, std::vector<int>(16, 1), 0, 1);
	d[3] = 7 * P60;
	d[9] = 7 * P60;
	comp_weave_pf_period_est est;
	CHECK(comp_weave_pf_estimate_period_ex(d.data(), 16, 0, 0, 0, &est) == P30);
	CHECK(est.k == 0);
	// A window across a 90 -> 60 Hz mode change: 11.1 ms, then 16.7 ms, the
	// multiset of 2 and 3 refreshes of 5.6 ms, but in one block each.
	std::vector<uint64_t> m(16, P60);
	for (int i = 10; i < 16; i++) {
		m[i] = P90;
	}
	const uint64_t pm = comp_weave_pf_estimate_period_ex(m.data(), 16, 0, 0, 0, &est);
	CHECK(est.k == 0);
	CHECK(pm == comp_weave_pf_estimate_period(m.data(), 16));
}

namespace {

//! A caller presenting every @ref interval (+- @ref spread) onto a panel, every
//! weave stated by all three predictors and scored, reports back at once.
struct SubRate
{
	comp_weave_pf pf = {};
	uint64_t period;   //!< the panel's true period
	uint64_t hint;     //!< what the owner says it is, 0 = unknown
	uint64_t interval; //!< the caller's frame interval
	uint64_t spread;   //!< +- uniform on each interval
	uint64_t deadline = 9 * MS;
	uint64_t v0 = T0 + 3 * MS;
	uint64_t fence = 0;
	uint64_t start = T0 + 20 * MS;
	uint64_t rng = 4242;

	SubRate(uint64_t p, uint64_t h, uint64_t i, uint64_t s) : period(p), hint(h), interval(i), spread(s) {}

	uint64_t
	vsync_at_or_after(uint64_t t) const
	{
		return t <= v0 ? v0 : v0 + ((t - v0 + period - 1) / period) * period;
	}

	void
	run(uint32_t n)
	{
		for (uint32_t i = 0; i < n; i++) {
			rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
			start += interval - spread + (spread != 0 ? (rng >> 33) % (2 * spread + 1) : 0);
			comp_weave_pf_set_panel_period(&pf, hint);
			const comp_weave_pf_statement all = comp_weave_pf_state_all(&pf, start, start, false, 200 * MS);
			fence++;
			comp_weave_pf_record_weave(&pf, fence, start, all.scanout_ns[COMP_WEAVE_PF_GRID], &all, false);
			const uint64_t actual = vsync_at_or_after(start + deadline);
			comp_weave_pf_report(&pf, fence, (int64_t)actual, actual + 2 * MS);
		}
	}
};

} // namespace

TEST_CASE("weave present feedback grid: 25 frames/s on 60 Hz is predicted on the panel's grid")
{
	const uint64_t p = 16683333ULL; // 59.94 Hz, the owner says 60
	for (const uint64_t hint : {P60, (uint64_t)0}) {
		INFO((hint != 0 ? "panel period known" : "no panel period"));
		SubRate s(p, hint, 40 * MS, 6 * MS);
		s.run(100);
		(void)comp_weave_pf_take_grid_stats(&s.pf);
		(void)comp_weave_pf_take_scores(&s.pf);
		char note[256];
		CHECK(comp_weave_pf_take_period_note(&s.pf, note, sizeof(note)));
		CHECK_FALSE(comp_weave_pf_take_period_note(&s.pf, note, sizeof(note))); // once
		INFO(note);
		s.run(400);
		// The measured clock, divided: neither the multiple nor the nominal 60 Hz.
		CHECK(s.pf.grid.period_ns > p - 20 * 1000);
		CHECK(s.pf.grid.period_ns < p + 20 * 1000);
		CHECK(s.pf.queue.period_ns == s.pf.grid.period_ns);
		CHECK(s.pf.grid.period_changes <= 1); // divided once, and it stays divided
		const comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&s.pf);
		const comp_weave_pf_scores sc = comp_weave_pf_take_scores(&s.pf);
		INFO("grid exact " << g.exact << " late " << g.late << " early " << g.early << ", |err| p95 "
		                   << g.abs_err_p95_ms << " ms, period " << g.period_ns);
		CHECK(g.exact + g.late + g.early == 400);
		CHECK(g.exact >= 392); // 98 %
		CHECK(g.abs_err_p95_ms < 1.0);
		// Scored against the true period: a stated time a refresh off is a miss.
		CHECK(sc.frames >= 390);
		CHECK(sc.by[COMP_WEAVE_PF_GRID].exact >= sc.frames * 98 / 100);
		CHECK(sc.by[COMP_WEAVE_PF_QUEUE].exact >= sc.frames * 98 / 100);
	}
}

TEST_CASE("weave present feedback grid: the panel's period changes nothing when it is the measured one")
{
	// (b) a true 30 Hz panel said to be 30 Hz, a caller at about 22 frames/s.
	SubRate b(2 * P60, 2 * P60, 45 * MS, 6 * MS);
	b.run(300);
	CHECK(b.pf.grid.period_ns == comp_weave_pf_estimate_period(b.pf.deltas_ns, b.pf.delta_count));
	CHECK(b.pf.div_k == 0);
	// (c) said to be 60 Hz, really 120 Hz, a caller on every vsync with skips.
	SubRate c(P60 / 2, P60, P60 / 2, 2 * MS);
	c.run(300);
	CHECK(c.pf.grid.period_ns == P60 / 2);
	CHECK(c.pf.div_k == 0);
	// (d) 60 Hz said to be 60 Hz, a caller at 60 frames/s.
	SubRate d(P60, P60, P60, MS);
	d.run(300);
	CHECK(d.pf.grid.period_ns == P60);
	CHECK(d.pf.div_k == 0);
	char note[256];
	CHECK_FALSE(comp_weave_pf_take_period_note(&b.pf, note, sizeof(note)));
	CHECK_FALSE(comp_weave_pf_take_period_note(&c.pf, note, sizeof(note)));
	CHECK_FALSE(comp_weave_pf_take_period_note(&d.pf, note, sizeof(note)));
	(void)comp_weave_pf_take_grid_stats(&d.pf);
	d.run(200);
	CHECK(comp_weave_pf_take_grid_stats(&d.pf).exact >= 196);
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

/*
 * The present queue (queue-aware target).
 */

namespace {

constexpr double PMS = 16.707; // the refresh period of the cases below, ms

struct QFrame
{
	double start_ms;       //!< weave start
	double cost_ms = 11;   //!< weave start -> ready to be latched, nothing queued
	bool left_out = false; //!< woven, never presented (the caller dropped the swap)
	bool lost = false;     //!< presented, the report never arrives
	bool joins = false;    //!< same presented frame as the submit before
};

struct QResult
{
	comp_weave_pf_scores s;
	std::vector<std::string> trace;

	double
	exact(int k) const
	{
		return 100.0 * (double)s.by[k].exact / (double)s.frames;
	}
};

/*!
 * The caller's present queue: a frame lands on the first vsync at or after it is
 * ready AND after the frame before it landed. Its report reaches the runtime
 * with the first weave that starts @p report_ms after the landing (2 to 4 weaves
 * after its own).
 */
QResult
run_queue(const std::vector<QFrame> &frames, const std::vector<double> &vsyncs, double report_ms = 22)
{
	static comp_weave_pf pf;
	static comp_weave_pf_trace tr;
	comp_weave_pf_reset(&pf);
	comp_weave_pf_trace_reset(&tr);
	struct Report
	{
		double at_ms;
		uint64_t fence;
		uint64_t landed_ns;
	};
	std::vector<Report> reports;
	size_t next_report = 0, v = 0;
	QResult out = {};
	// Whole microseconds: what a trace line holds.
	auto ns = [](double ms) { return 1000000ULL * MS + (uint64_t)(ms * 1e3) * 1000; };
	double last_ms = -1;
	for (size_t i = 0; i < frames.size(); i++) {
		const QFrame &f = frames[i];
		const uint64_t fence = i + 1, s = ns(f.start_ms);
		for (; next_report < reports.size() && reports[next_report].at_ms <= f.start_ms; next_report++) {
			const Report &r = reports[next_report];
			if (comp_weave_pf_report(&pf, r.fence, (int64_t)r.landed_ns, s) == COMP_WEAVE_PF_ACCEPTED) {
				comp_weave_pf_trace_report(&tr, r.fence, r.landed_ns);
			}
		}
		const bool joins = comp_weave_pf_begin_submit(&pf, !f.joins);
		const comp_weave_pf_statement st = comp_weave_pf_state_all(&pf, s, s, joins, 200 * MS);
		comp_weave_pf_record_weave(&pf, fence, s, st.scanout_ns[COMP_WEAVE_PF_GRID], &st, joins);
		comp_weave_pf_trace_weave(&tr, fence, s, &st, joins);
		char line[COMP_WEAVE_PF_TRACE_LINE];
		if (comp_weave_pf_trace_take_line(&tr, line)) {
			out.trace.push_back(line);
		}
		if (f.left_out || (i + 1 < frames.size() && frames[i + 1].joins)) {
			continue;
		}
		while (v < vsyncs.size() && (vsyncs[v] < f.start_ms + f.cost_ms || vsyncs[v] <= last_ms)) {
			v++;
		}
		REQUIRE(v < vsyncs.size());
		last_ms = vsyncs[v];
		if (!f.lost) {
			reports.push_back({last_ms + report_ms, fence, ns(last_ms)});
		}
	}
	out.s = comp_weave_pf_take_scores(&pf);
	return out;
}

std::vector<double>
steady_vsyncs(size_t frames)
{
	std::vector<double> v;
	for (double t = 3; t < (double)frames * 2.2 * PMS; t += PMS) {
		v.push_back(t);
	}
	return v;
}

//! One weave per @p every vsyncs, 3 ms after one, with a little jitter.
std::vector<QFrame>
steady_frames(size_t n, double every = 1, double phase_ms = 6, double sigma_ms = 0.5)
{
	std::vector<QFrame> f(n);
	for (size_t i = 0; i < n; i++) {
		f[i].start_ms = (double)i * every * PMS + phase_ms + sigma_ms * gauss();
	}
	return f;
}

//! A slow frame makes the queue one deeper, @p deep frames later a swap left out
//! makes it one shallower for @p shallow frames. Landings switch between the 2nd
//! and the 3rd vsync in runs of those lengths.
std::vector<QFrame>
switching_frames(size_t n, size_t deep, size_t shallow)
{
	// 5 ms after a vsync, 13 ms of work: the next vsync but one when unqueued.
	std::vector<QFrame> f = steady_frames(n, 1, 8);
	for (QFrame &x : f) {
		x.cost_ms = 13;
	}
	for (size_t t = 60; t + deep + shallow < n; t += deep + shallow) {
		f[t].cost_ms += PMS;
		f[t + deep].left_out = true;
	}
	return f;
}

struct QCase
{
	std::string name;
	QResult r;
	double queue_min; //!< floor for the queue predictor, %
	double slack;     //!< how far below the grid it may be, points
};

std::vector<QCase>
queue_cases()
{
	constexpr size_t N = 6000;
	g_rng = 88172645463325252ULL;
	const std::vector<double> vs = steady_vsyncs(N);
	std::vector<QCase> c;
	auto add = [&](const std::string &name, const std::vector<QFrame> &f, double queue_min, double slack = 0.2) {
		c.push_back({name, run_queue(f, vs), queue_min, slack});
	};

	add("steady, nothing queued", steady_frames(N), 99.9);
	{
		std::vector<QFrame> f = steady_frames(N);
		f[0].cost_ms += 2 * PMS;
		add("steady, 2 queued", f, 99.9);
	}
	{
		// One queued, weaves starting 2.5 ms before and after a vsync in turn:
		// the landing alternates between the 2nd and the 3rd vsync after the
		// start, but the queue does not change.
		std::vector<QFrame> f = steady_frames(N, 1, 3, 0.3);
		for (size_t i = 0; i < N; i++) {
			f[i].start_ms += (i & 1) != 0 ? 2.5 : -2.5;
		}
		f[0].cost_ms += PMS;
		add("2nd/3rd vsync every other frame, by weave start", f, 99.9);
	}
	const struct
	{
		size_t run;
		double queue_min, slack;
	} runs[] = {{1, 96, 1},  {2, 60, 1},  {3, 50, 4},  {4, 45, 4},  {5, 30, 5},   {6, 40, 5},    {8, 40, 5},
	            {12, 60, 0}, {16, 70, 0}, {32, 85, 0}, {64, 92, 0}, {150, 97, 0}, {300, 98.5, 0}};
	for (const auto &r : runs) {
		add("2nd/3rd vsync, runs of " + std::to_string(r.run), switching_frames(N, r.run, r.run), r.queue_min,
		    r.slack);
	}
	// What the device showed: the old rule's misses come only with left-out swaps.
	add("1 left-out swap per 300 weaves, 33 deep", switching_frames(N, 33, 267), 97);
	add("2 left-out swaps per 300 weaves", switching_frames(N, 38, 112), 94);
	add("4 left-out swaps per 300 weaves", switching_frames(N, 41, 34), 87);
	{
		std::vector<QFrame> f = switching_frames(N, 41, 34);
		for (size_t i = 0; i < N; i++) {
			f[i].start_ms += 2 * gauss() + 3 * std::sin((double)i / 50);
		}
		add("the same, weave start wandering +-5 ms", f, 85);
	}
	{
		std::vector<QFrame> f = steady_frames(N);
		f[0].cost_ms += 5 * PMS;
		for (size_t i = 1500; i < N; i += 1500) {
			f[i].left_out = true;
		}
		add("a left-out swap now and then, deep queue", f, 99.5);
	}
	{
		std::vector<QFrame> f = steady_frames(N);
		for (size_t i = 100; i < N; i += 60) {
			f[i].start_ms += PMS * 0.9;
		}
		add("a weave that starts late, every 60", f, 99);
	}
	{
		std::vector<QFrame> f = steady_frames(N / 2, 2);
		for (QFrame &x : f) {
			x.cost_ms += urand() < 0.05 ? PMS : 0;
		}
		add("30 fps on 60 Hz, 5% slow frames", f, 92);
	}
	add("30 fps on 60 Hz", steady_frames(N / 2, 2), 99.9);
	// A little slower than the panel: nothing queues, and every weave start comes
	// near the edge between two vsyncs sooner or later. The work after a weave varies.
	for (double step_ms : {0.0, 2.0}) {
		std::vector<QFrame> f = steady_frames(N, 1.135, 6, 1);
		for (size_t i = 0; i < N; i++) {
			f[i].cost_ms = 17 + 0.8 * gauss() + ((i / 600) % 2 != 0 ? step_ms : 0);
		}
		add(step_ms == 0 ? "53 fps on 60 Hz, uneven work" : "the same, work 2 ms longer half the time", f,
		    step_ms == 0 ? 95.7 : 94.5);
	}
	{
		std::vector<QFrame> f;
		double t = 6;
		for (size_t i = 0; i < N; i++) {
			f.push_back({t + 0.5 * gauss()});
			t += (i / 120) % 2 != 0 ? 2 * PMS : PMS;
		}
		add("60 <-> 30 fps every 120 weaves", f, 98);
	}
	auto mode_change = [&](const char *name, double other_ms, size_t every, double queue_min) {
		std::vector<QFrame> f;
		std::vector<double> v;
		double t = 3;
		for (size_t i = 0; i < N + 50; i++) {
			v.push_back(t);
			if (i < N) {
				f.push_back({t + 4 + 0.5 * gauss()});
			}
			t += (i / every) % 2 != 0 ? other_ms : PMS;
		}
		c.push_back({name, run_queue(f, v), queue_min, 0.2});
	};
	mode_change("60 -> 90 Hz, once", 11.111, N / 2, 99.7);
	mode_change("60 <-> 90 Hz every 200 weaves", 11.111, 200, 97);
	mode_change("60 <-> 120 Hz every 200 weaves", 8.3535, 200, 93);
	for (double loss : {0.1, 0.3, 0.6}) {
		const std::string pct = std::to_string((int)(loss * 100)) + "% of the reports lost";
		std::vector<QFrame> f = steady_frames(N);
		for (QFrame &x : f) {
			x.lost = urand() < loss;
		}
		add("steady, " + pct, f, 99.5);
		f = switching_frames(N, 40, 40);
		for (QFrame &x : f) {
			x.lost = urand() < loss;
		}
		add("runs of 40, " + pct, f, 90 - 10 * loss);
	}
	{
		std::vector<QFrame> f = switching_frames(N, 40, 40);
		for (size_t i = 0; i < N; i++) {
			f[i].lost = i % 100 < 25;
		}
		add("runs of 40, 25 reports in a row lost", f, 80);
	}
	{
		std::vector<QFrame> f;
		for (const QFrame &x : switching_frames(N / 2, 40, 40)) {
			f.push_back(x);
			QFrame second = x;
			second.start_ms += 2;
			second.joins = true;
			f.push_back(second);
		}
		add("two submits per frame, runs of 40", f, 88);
	}
	return c;
}

} // namespace

TEST_CASE("weave present feedback queue: against the grid, in every scenario")
{
	for (const QCase &c : queue_cases()) {
		const double g = c.r.exact(COMP_WEAVE_PF_GRID), q = c.r.exact(COMP_WEAVE_PF_QUEUE);
		INFO(c.name << ": exact, grid " << g << "% queue " << q << "%");
		CHECK(c.r.s.frames > 2000);
		CHECK(q >= g - c.slack);
		CHECK(q >= c.queue_min);
	}
}

// The table of the pull request: run with "[table]".
TEST_CASE("weave present feedback queue: the table", "[.][table]")
{
	printf("| case | median | grid | queue | queue late / early | held back |\n|---|---|---|---|---|---|\n");
	for (const QCase &c : queue_cases()) {
		const comp_weave_pf_score &q = c.r.s.by[COMP_WEAVE_PF_QUEUE];
		printf("| %s | %.1f | %.1f | %.1f | %.1f / %.1f | %llu |\n", c.name.c_str(),
		       c.r.exact(COMP_WEAVE_PF_MEDIAN_ONLY), c.r.exact(COMP_WEAVE_PF_GRID),
		       c.r.exact(COMP_WEAVE_PF_QUEUE), 100.0 * (double)q.late / (double)c.r.s.frames,
		       100.0 * (double)q.early / (double)c.r.s.frames, (unsigned long long)c.r.s.held_back);
	}
}

TEST_CASE("weave present feedback queue: the deadline of an unqueued frame")
{
	const uint64_t r[4] = {40 * MS, 38 * MS, 42 * MS, 39 * MS};
	const bool none[4] = {false, false, false, false};
	// Every frame may have waited: anything up to the shortest is possible.
	CHECK(comp_weave_pf_learn_free_deadline(r, none, 4, P60) == 19 * MS);
	// One waited for nobody: the range gets a lower end.
	const bool one[4] = {false, true, false, false};
	CHECK(comp_weave_pf_learn_free_deadline(r, one, 4, P60) == 38 * MS - P60 / 2);
	// A slow frame waited for nobody either; it contradicts the others and is outvoted.
	const uint64_t slow[4] = {20 * MS, 21 * MS, 45 * MS, 22 * MS};
	const bool third[4] = {false, false, true, false};
	CHECK(comp_weave_pf_learn_free_deadline(slow, third, 4, P60) == 10 * MS);
	// All of them: the grid's rule.
	const bool all[4] = {true, true, true, true};
	CHECK(comp_weave_pf_learn_free_deadline(r, all, 4, P60) == comp_weave_pf_learn_deadline(r, 4, P60));
	// Equal support: the wider range wins, in either order.
	const uint64_t tie[2] = {10 * MS, 60 * MS};
	const uint64_t eit[2] = {60 * MS, 10 * MS};
	const bool both[2] = {true, true};
	CHECK(comp_weave_pf_learn_free_deadline(tie, both, 2, P60) == 60 * MS - P60 / 2);
	CHECK(comp_weave_pf_learn_free_deadline(eit, both, 2, P60) == 60 * MS - P60 / 2);
	// Equal residuals each count.
	const uint64_t twice[5] = {60 * MS, 60 * MS, 20 * MS, 20 * MS, 20 * MS};
	const bool five[5] = {true, true, true, true, true};
	CHECK(comp_weave_pf_learn_free_deadline(twice, five, 5, P60) == 20 * MS - P60 / 2);
	// r - P itself is out of the range: that start would have made the vsync before.
	const uint64_t edge[2] = {10 * MS, 10 * MS + P60};
	CHECK(comp_weave_pf_learn_free_deadline(edge, both, 2, P60) == 10 * MS + (P60 + 1) / 2);
	const uint64_t tiny = 1;
	CHECK(comp_weave_pf_learn_free_deadline(&tiny, none, 1, P60) == 1); // 0 would read "none"
	CHECK(comp_weave_pf_learn_free_deadline(r, none, 0, P60) == 0);
	CHECK(comp_weave_pf_learn_free_deadline(r, none, 4, 0) == 0);
	CHECK(comp_weave_pf_learn_free_deadline(nullptr, none, 4, P60) == 0);
	CHECK(comp_weave_pf_learn_free_deadline(r, nullptr, 4, P60) == 0);
}

namespace {

//! Drives comp_weave_pf one frame at a time with chosen landings.
struct Queue
{
	comp_weave_pf pf = {};
	uint64_t fence = 500; // the first one need not be 1
	uint64_t start = T0;
	uint64_t landed = T0 + 20 * MS;

	//! Record a weave at @ref start + @p step, not reported.
	uint64_t
	weave(uint64_t step, bool joins = false)
	{
		start += step;
		comp_weave_pf_record_weave(&pf, ++fence, start, 0, nullptr, joins);
		return fence;
	}

	//! One frame per @p step, each landing @p step after the last, reported at once.
	void
	steady(int n, uint64_t step)
	{
		for (int i = 0; i < n; i++) {
			weave(step);
			landed += step;
			REQUIRE(comp_weave_pf_report(&pf, fence, (int64_t)landed, start) == COMP_WEAVE_PF_ACCEPTED);
		}
	}

	//! The vsync the next weave is stated to hit, in periods after the last landing.
	double
	ahead(uint64_t step, bool joins = false)
	{
		const uint64_t s = start + step;
		const uint64_t h = comp_weave_pf_predict_queue(&pf, s, s, joins);
		return h == 0 ? -1 : (double)(int64_t)(s + h - landed) / (double)pf.queue.period_ns;
	}
};

} // namespace

TEST_CASE("weave present feedback queue: the replay starts at the newest reported frame")
{
	Queue q;
	q.steady(40, P60);
	REQUIRE(q.pf.queue.period_ns == P60);
	CHECK(q.ahead(P60) == 1);
	// Two frames woven and not reported: the next one is third in line.
	q.weave(P60);
	q.weave(P60);
	CHECK(q.ahead(P60) == 3);
	// A second submit for the same frame takes no vsync of its own.
	CHECK(q.ahead(MS, true) == 2);
	q.weave(MS, true);
	CHECK(q.ahead(P60 - MS) == 3);
	// The first of them landed one vsync late: everything behind it moves at once.
	q.landed += 2 * P60;
	REQUIRE(comp_weave_pf_report(&q.pf, q.fence - 2, (int64_t)q.landed, q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(q.ahead(P60 - MS) == 2);
	// A report for an older frame than that changes nothing.
	CHECK(q.pf.queue.fence_value == q.fence - 2);
	// The second (its first submit) never is reported, a later frame is.
	q.landed += P60;
	REQUIRE(comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(q.ahead(P60 - MS) == 1);
	// A weave after a pause hits the vsync its own start allows, not its turn.
	CHECK(q.ahead(5 * P60) ==
	      std::ceil((double)(q.start + 5 * P60 + q.pf.queue.deadline_ns - q.landed) / (double)P60));
	CHECK(q.ahead(5 * P60) >= 4);
}

TEST_CASE("weave present feedback queue: reports out of order keep the newest landing")
{
	Queue q;
	q.steady(40, P60);
	const uint64_t a = q.weave(P60), b = q.weave(P60);
	REQUIRE(comp_weave_pf_report(&q.pf, b, (int64_t)(q.landed + 2 * P60), q.start) == COMP_WEAVE_PF_ACCEPTED);
	REQUIRE(comp_weave_pf_report(&q.pf, a, (int64_t)(q.landed + P60), q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(q.pf.queue.fence_value == b);
	CHECK(q.pf.queue.landed_ns == q.landed + 2 * P60);
	// The late one is not "waited for nobody".
	CHECK_FALSE(q.pf.queue.r_free[(q.pf.queue.r_next + COMP_WEAVE_PF_FREE_DEADLINE_WINDOW - 1) %
	                              COMP_WEAVE_PF_FREE_DEADLINE_WINDOW]);
	// Times that contradict the order of the frames move nothing either.
	const uint64_t c = q.weave(P60), d = q.weave(P60), e = q.weave(P60);
	REQUIRE(comp_weave_pf_report(&q.pf, d, (int64_t)(q.landed + 4 * P60), q.start) == COMP_WEAVE_PF_ACCEPTED);
	REQUIRE(comp_weave_pf_report(&q.pf, c, (int64_t)(q.landed + 5 * P60), q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(q.pf.queue.fence_value == d);
	CHECK(q.pf.queue.landed_ns == q.landed + 4 * P60);
	REQUIRE(comp_weave_pf_report(&q.pf, e, (int64_t)(q.landed + 4 * P60), q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(q.pf.queue.fence_value == d);
}

TEST_CASE("weave present feedback queue: which frames waited for nobody")
{
	auto newest_free = [](const Queue &q) {
		return q.pf.queue.r_free[(q.pf.queue.r_next + COMP_WEAVE_PF_FREE_DEADLINE_WINDOW - 1) %
		                         COMP_WEAVE_PF_FREE_DEADLINE_WINDOW];
	};
	Queue q;
	q.steady(40, P60);
	CHECK_FALSE(newest_free(q));
	// A present time a little late is not an empty vsync.
	q.weave(P60);
	comp_weave_pf_report(&q.pf, q.fence, (int64_t)(q.landed + P60 + MS), q.start);
	q.landed += P60;
	CHECK_FALSE(newest_free(q));
	// An empty vsync before it.
	q.weave(2 * P60);
	q.landed += 2 * P60;
	comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start);
	CHECK(newest_free(q));
	// A frame in between is not reported: it may have had that vsync.
	q.weave(P60);
	q.weave(P60);
	q.landed += 2 * P60;
	comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start);
	CHECK_FALSE(newest_free(q));
	// Unless that was another submit of the same frame.
	q.weave(2 * P60 - MS);
	q.weave(MS, true);
	q.landed += 2 * P60;
	comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start);
	CHECK(newest_free(q));
}

TEST_CASE("weave present feedback queue: the unqueued deadline outlives a long queued stretch")
{
	Queue q;
	q.steady(40, P60);
	// One frame that waited for nobody, then only frames that may have waited.
	q.weave(2 * P60);
	q.landed += 2 * P60;
	REQUIRE(comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start) == COMP_WEAVE_PF_ACCEPTED);
	const uint64_t r = q.landed - q.start;
	const uint64_t known = r - P60 + (P60 + 1) / 2, unknown = (r + 1) / 2;
	CHECK(q.pf.queue.deadline_ns == known);
	q.steady(COMP_WEAVE_PF_FREE_DEADLINE_WINDOW - 1, P60);
	CHECK(q.pf.queue.deadline_ns == known);
	q.steady(1, P60);
	CHECK(q.pf.queue.deadline_ns == unknown);
}

TEST_CASE("weave present feedback queue: unknown when there is nothing to start from")
{
	Queue q;
	CHECK(q.ahead(P60) == -1);
	q.steady(COMP_WEAVE_PF_PERIOD_MIN_DELTAS, P60); // one spacing short of a period
	CHECK(q.ahead(P60) == -1);
	q.steady(40, P60);
	CHECK(q.ahead(P60) == 1);
	// The newest landing is too old to count periods from.
	CHECK(q.ahead(COMP_VBLANK_GRID_STALE_NS - 10 * MS) > 0);
	CHECK(q.ahead(COMP_VBLANK_GRID_STALE_NS + 30 * MS) == -1);
	// More unreported submits than the ring remembers.
	for (uint32_t i = 0; i < COMP_WEAVE_PF_RING - 1; i++) {
		q.weave(MS, true);
	}
	CHECK(q.ahead(MS, true) != -1);
	q.weave(MS, true);
	CHECK(q.ahead(MS, true) == -1);

	// A silence drops everything learned.
	q.start += 2 * COMP_WEAVE_PF_STALE_NS;
	q.weave(P60);
	q.landed = q.start + 20 * MS;
	REQUIRE(comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(q.pf.queue.r_count == 1);
	CHECK_FALSE(q.pf.queue.r_free[0]); // nothing before it to measure from
	CHECK(q.pf.queue.fence_value == q.fence);
	// As for the median: nothing is stated before the third report.
	q.steady(1, P60);
	CHECK(q.ahead(P60) == -1);
	q.steady(1, P60);
	CHECK(q.ahead(P60) == 1);
}

TEST_CASE("weave present feedback queue: the period follows the panel at once")
{
	// Half rate for longer than the window: reads as a slower panel...
	Queue q;
	q.steady(40, 2 * P60);
	REQUIRE(q.pf.queue.period_ns == 2 * P60);
	// ...until one spacing shows presents can be closer than that.
	q.steady(1, P60);
	CHECK(q.pf.queue.period_ns == P60);
	CHECK(q.pf.grid.period_ns == 2 * P60); // the grid's estimate still has to come round
	q.steady(1, 2 * P60);
	CHECK(q.pf.queue.period_ns == P60); // and the stale estimate does not undo it
	q.steady(40, P60);
	// Half rate again: the shorter period stays until no spacing in the window shows it.
	q.steady(COMP_WEAVE_PF_DELTAS - 1, 2 * P60);
	CHECK(q.pf.queue.period_ns == P60);
	q.steady(1, 2 * P60);
	CHECK(q.pf.queue.period_ns == 2 * P60);

	// Another refresh rate: two equal spacings that fit no multiple.
	Queue m;
	m.steady(40, P60);
	m.steady(1, P90);
	CHECK(m.pf.queue.period_ns == P60);
	m.steady(1, P90);
	CHECK(m.pf.queue.period_ns == P90);
	CHECK(m.pf.queue.r_count == 1); // residuals of the old rate are gone
	m.steady(40, P90);
	m.steady(2, P60);
	CHECK(m.pf.queue.period_ns == P60);
	m.steady(1, P60);
	CHECK(m.pf.queue.period_ns == P60); // the grid's window is still at 90 Hz

	// Two odd spacings that do not agree, or with a normal one between them, are noise.
	Queue n;
	n.steady(40, P60);
	n.steady(1, P90);
	n.steady(1, P90 + 2 * MS);
	CHECK(n.pf.queue.period_ns == P60);
	n.steady(1, P60);
	n.steady(1, P90);
	n.steady(1, P60);
	n.steady(1, P90);
	CHECK(n.pf.queue.period_ns == P60);
	// Nor is a spacing near no fraction of the period, or below any refresh.
	n.steady(1, 9800 * 1000);
	CHECK(n.pf.queue.period_ns == P60);
	n.steady(2, MS);
	CHECK(n.pf.queue.period_ns == P60);
	// Nor is a pause of some refreshes and a half, twice, a refresh rate.
	Queue w;
	w.steady(40, P60);
	w.steady(2, 3 * P60 + P60 / 2);
	CHECK(w.pf.queue.period_ns == P60);
}

TEST_CASE("weave present feedback queue: which submits share a frame")
{
	static comp_weave_pf pf;
	comp_weave_pf_reset(&pf);
	auto submit = [&](uint64_t fence, bool first) {
		const bool joins = comp_weave_pf_begin_submit(&pf, first);
		if (fence != 0) { // 0: the submit failed, nothing is recorded
			comp_weave_pf_record_weave(&pf, fence, T0 + fence * MS, 0, nullptr, joins);
		}
		return joins;
	};
	// A caller that never marks a first submit: every submit is a frame.
	CHECK_FALSE(submit(1, false));
	CHECK_FALSE(submit(2, false));
	CHECK_FALSE(submit(3, true));
	CHECK(submit(4, false));
	CHECK(pf.ring[4].joins_previous);
	CHECK(submit(5, false));
	CHECK_FALSE(submit(6, true));
	// The first submit of a frame failed: the second one stands for it.
	CHECK_FALSE(submit(0, true));
	CHECK_FALSE(submit(7, false));
	CHECK(submit(8, false));
	// The ring slot is reused: nothing of the old submit stays.
	pf.ring[8].all.scanout_ns[0] = 1;
	comp_weave_pf_record(&pf, 8 + COMP_WEAVE_PF_RING, T0 + 100 * MS);
	CHECK_FALSE(pf.ring[8].joins_previous);
	CHECK(pf.ring[8].all.scanout_ns[0] == 0);
}

TEST_CASE("weave present feedback queue: held back while the grid is doing better")
{
	static comp_weave_pf pf;
	comp_weave_pf_reset(&pf);
	CHECK_FALSE(comp_weave_pf_queue_held_back(&pf));
	pf.queue.grid_hits = 1u;
	CHECK_FALSE(comp_weave_pf_queue_held_back(&pf)); // one frame is no evidence
	pf.queue.grid_hits = 0x80000001u;
	CHECK(comp_weave_pf_queue_held_back(&pf));
	pf.queue.hits = 2u;
	CHECK_FALSE(comp_weave_pf_queue_held_back(&pf));

	Queue q;
	q.steady(40, P60);
	const uint64_t s = q.start + P60;
	comp_weave_pf_statement st = comp_weave_pf_state_all(&q.pf, s, s, false, 200 * MS);
	CHECK(st.queue_used);
	CHECK(st.scanout_ns[COMP_WEAVE_PF_QUEUE] == st.queue_raw_ns);
	CHECK(st.queue_raw_ns == q.landed + P60);
	CHECK(st.scanout_ns[COMP_WEAVE_PF_MEDIAN_ONLY] == s + comp_weave_pf_predict(&q.pf, s));
	CHECK(st.scanout_ns[COMP_WEAVE_PF_GRID] == s + comp_weave_pf_predict_grid(&q.pf, s, s));
	CHECK(st.grid_used); // the grid's own time, whether or not it equals the median's

	// Held back: it states what the grid states, and the weave is counted.
	q.weave(P60);
	q.weave(P60);
	q.pf.queue.grid_hits = 0xffu;
	const uint64_t s2 = q.start + MS; // early, so the replay and the grid differ
	st = comp_weave_pf_state_all(&q.pf, s2, s2, false, 200 * MS);
	CHECK_FALSE(st.queue_used);
	CHECK(st.queue_raw_ns == q.landed + 3 * P60);
	CHECK(st.scanout_ns[COMP_WEAVE_PF_QUEUE] == st.scanout_ns[COMP_WEAVE_PF_GRID]);
	CHECK(st.scanout_ns[COMP_WEAVE_PF_QUEUE] != st.queue_raw_ns);
	(void)comp_weave_pf_take_scores(&q.pf);
	comp_weave_pf_record_weave(&q.pf, ++q.fence, s2, 0, &st, false);
	CHECK(comp_weave_pf_take_scores(&q.pf).held_back == 1);
	CHECK(comp_weave_pf_take_scores(&q.pf).held_back == 0);
	// Published, or nothing to hold back: not counted.
	st.queue_used = true;
	comp_weave_pf_record_weave(&q.pf, ++q.fence, s2, 0, &st, false);
	const comp_weave_pf_statement nothing = {};
	comp_weave_pf_record_weave(&q.pf, ++q.fence, s2, 0, &nothing, false);
	CHECK(comp_weave_pf_take_scores(&q.pf).held_back == 0);

	// Above the bound nothing is stated, and that is not "held back by the grid".
	q.pf.queue.grid_hits = 0;
	st = comp_weave_pf_state_all(&q.pf, s2, s2, false, MS);
	CHECK_FALSE(st.queue_used);
	for (uint64_t t : st.scanout_ns) {
		CHECK(t == 0);
	}
}

TEST_CASE("weave present feedback: grid_used says whether the grid stated its own time")
{
	static comp_weave_pf pf;
	comp_weave_pf_reset(&pf);
	const uint64_t s = 1000 * MS;
	comp_weave_pf_statement st = comp_weave_pf_state_all(&pf, s, s, false, 200 * MS);
	CHECK_FALSE(st.grid_used); // no reports, no grid

	Queue q;
	q.steady(40, P60);
	const uint64_t s2 = q.start + P60;
	st = comp_weave_pf_state_all(&q.pf, s2, s2, false, 200 * MS);
	CHECK(st.grid_used);
	st = comp_weave_pf_state_all(&q.pf, s2, s2, false, 1); // every horizon out of bounds
	CHECK_FALSE(st.grid_used);
}

TEST_CASE("weave present feedback: every predictor is scored on the same frames")
{
	Queue q;
	q.steady(40, P60);
	(void)comp_weave_pf_take_scores(&q.pf);
	auto frame = [&](int64_t median_off, int64_t grid_off, int64_t queue_off, bool unknown = false) {
		q.start += P60;
		q.landed += P60;
		comp_weave_pf_statement st = {};
		st.scanout_ns[COMP_WEAVE_PF_MEDIAN_ONLY] = unknown ? 0 : q.landed + (uint64_t)median_off;
		st.scanout_ns[COMP_WEAVE_PF_GRID] = q.landed + (uint64_t)grid_off;
		st.scanout_ns[COMP_WEAVE_PF_QUEUE] = st.queue_raw_ns = q.landed + (uint64_t)queue_off;
		st.queue_used = true;
		comp_weave_pf_record_weave(&q.pf, ++q.fence, q.start, 0, &st, false);
		REQUIRE(comp_weave_pf_report(&q.pf, q.fence, (int64_t)q.landed, q.start) == COMP_WEAVE_PF_ACCEPTED);
	};
	const int64_t p = (int64_t)P60;
	frame(p, -p, 0);
	CHECK(q.pf.queue.hits == 1u);
	CHECK(q.pf.queue.grid_hits == 0u);
	frame(-p, 0, p);
	CHECK(q.pf.queue.hits == 2u);
	CHECK(q.pf.queue.grid_hits == 1u);
	frame(p / 2 - 1000, -p / 2 + 1000, 0); // within half a period is exact
	frame(0, 0, 0, true);                  // one of them had nothing: not counted
	const comp_weave_pf_scores s = comp_weave_pf_take_scores(&q.pf);
	CHECK(s.frames == 3);
	CHECK(s.by[COMP_WEAVE_PF_MEDIAN_ONLY].early == 1); // landed before the stated vsync
	CHECK(s.by[COMP_WEAVE_PF_MEDIAN_ONLY].late == 1);
	CHECK(s.by[COMP_WEAVE_PF_MEDIAN_ONLY].exact == 1);
	CHECK(s.by[COMP_WEAVE_PF_GRID].late == 1);
	CHECK(s.by[COMP_WEAVE_PF_GRID].exact == 2);
	CHECK(s.by[COMP_WEAVE_PF_QUEUE].early == 1);
	CHECK(s.by[COMP_WEAVE_PF_QUEUE].exact == 2);
	CHECK(comp_weave_pf_take_scores(&q.pf).frames == 0);
}

/*
 * The per-weave trace and its replay.
 */

TEST_CASE("weave present feedback trace: a replay of the lines states what the run stated")
{
	g_rng = 88172645463325252ULL;
	std::vector<QFrame> f = switching_frames(3000, 41, 34);
	for (QFrame &x : f) {
		x.lost = urand() < 0.02;
	}
	const QResult r = run_queue(f, steady_vsyncs(3000));
	REQUIRE(r.trace.size() == (3000 - COMP_WEAVE_PF_TRACE_WAIT) / COMP_WEAVE_PF_TRACE_BATCH);
	std::vector<weave_pf_replay::Row> rows;
	for (const std::string &line : r.trace) {
		CHECK(line.size() < 1500);
		REQUIRE(weave_pf_replay::parse_line("12-15 03:35:38 I runtime: #206: " + line, rows));
	}
	REQUIRE(rows.size() == r.trace.size() * COMP_WEAVE_PF_TRACE_BATCH);
	for (size_t i = 0; i < rows.size(); i++) {
		REQUIRE(rows[i].fence == i + 1);
		REQUIRE((rows[i].landed_ns == 0) == (f[i].left_out || f[i].lost));
	}
	const weave_pf_replay::Result res = weave_pf_replay::replay(rows);
	CHECK(res.same == res.compared);
	CHECK(res.compared == rows.size() - 64);
	CHECK(res.recorded.frames == res.replayed.frames);
	for (int k = 0; k < COMP_WEAVE_PF_PREDICTORS; k++) {
		CHECK(res.recorded.by[k].exact == res.replayed.by[k].exact);
		CHECK(res.recorded.by[k].late == res.replayed.by[k].late);
	}
	CHECK(res.replayed.by[COMP_WEAVE_PF_QUEUE].exact > res.replayed.by[COMP_WEAVE_PF_GRID].exact);
}

TEST_CASE("weave present feedback trace: batches, flags and bounds")
{
	static comp_weave_pf_trace t;
	comp_weave_pf_trace_reset(&t);
	char line[COMP_WEAVE_PF_TRACE_LINE];
	comp_weave_pf_statement st = {};
	// The largest numbers a row can hold still fit one line.
	for (uint64_t &x : st.scanout_ns) {
		x = 200 * MS;
	}
	const uint64_t first = 1000000007ULL;
	const uint32_t need = COMP_WEAVE_PF_TRACE_BATCH + COMP_WEAVE_PF_TRACE_WAIT;
	const uint64_t hour = 3600ULL * 1000 * MS;
	for (uint32_t i = 0; i < need; i++) {
		CHECK_FALSE(comp_weave_pf_trace_take_line(&t, line));
		const uint64_t start = T0 + i * hour;
		comp_weave_pf_statement at = st;
		for (uint64_t &x : at.scanout_ns) {
			x += start;
		}
		at.queue_raw_ns = start + 1;
		at.queue_used = i == 2;
		comp_weave_pf_trace_weave(&t, first + i, start, &at, i % 2 != 0);
		if (i >= 3) {
			comp_weave_pf_trace_report(&t, first + i - 3, start - 3 * hour + 499 * MS);
		}
	}
	// Not in the trace, but in the slot of a row that is: ignored.
	comp_weave_pf_trace_report(&t, first + 5 - COMP_WEAVE_PF_TRACE_ROWS, T0);
	REQUIRE(comp_weave_pf_trace_take_line(&t, line));
	CHECK_FALSE(comp_weave_pf_trace_take_line(&t, line + 0));
	std::vector<weave_pf_replay::Row> rows;
	REQUIRE(weave_pf_replay::parse_line(line, rows));
	REQUIRE(rows.size() == COMP_WEAVE_PF_TRACE_BATCH);
	for (uint32_t i = 0; i < rows.size(); i++) {
		CHECK(rows[i].fence == first + i);
		CHECK(rows[i].start_ns == T0 + i * hour);
		CHECK(rows[i].landed_ns == rows[i].start_ns + 499 * MS);
		CHECK(rows[i].lag == 3);
		CHECK(rows[i].stated_ns[COMP_WEAVE_PF_QUEUE] == rows[i].start_ns + 200 * MS);
		CHECK(rows[i].joins == (i % 2 != 0));
		CHECK(rows[i].held_back == (i != 2));
	}
	// The next batch goes on where this one ended.
	CHECK(t.first == first + COMP_WEAVE_PF_TRACE_BATCH);

	// A jump in the fence values starts over: rows are consecutive.
	comp_weave_pf_trace_weave(&t, first + 500, T0, &st, false);
	CHECK(t.first == first + 500);
	CHECK_FALSE(comp_weave_pf_trace_take_line(&t, line));
	// Damaged lines are refused.
	rows.clear();
	CHECK_FALSE(weave_pf_replay::parse_line(std::string(line).substr(0, 200), rows));
	CHECK_FALSE(weave_pf_replay::parse_line("something else", rows));
}

/*
 *
 * XR_DXR_weave v23: the next submit's display time (comp_weave_next_display.h).
 *
 */

TEST_CASE("weave next display time: refreshes per frame rounds to whole periods, at least 1")
{
	// Unknown interval or period: one refresh.
	CHECK(comp_weave_ndt_refreshes_per_frame(0, P60) == 1);
	CHECK(comp_weave_ndt_refreshes_per_frame(P60, 0) == 1);
	// At the panel rate, with jitter either side.
	CHECK(comp_weave_ndt_refreshes_per_frame(P60, P60) == 1);
	CHECK(comp_weave_ndt_refreshes_per_frame(P60 - 3 * MS, P60) == 1);
	CHECK(comp_weave_ndt_refreshes_per_frame(P60 + 5 * MS, P60) == 1);
	// Faster than the panel is still one refresh.
	CHECK(comp_weave_ndt_refreshes_per_frame(4 * MS, P60) == 1);
	// Half rate (30 fps on 60 Hz), a third, and the rounding edge.
	CHECK(comp_weave_ndt_refreshes_per_frame(2 * P60, P60) == 2);
	CHECK(comp_weave_ndt_refreshes_per_frame(2 * P60 + 4 * MS, P60) == 2);
	CHECK(comp_weave_ndt_refreshes_per_frame(3 * P60, P60) == 3);
	CHECK(comp_weave_ndt_refreshes_per_frame(P60 + P60 / 2 + 1, P60) == 2);
	CHECK(comp_weave_ndt_refreshes_per_frame(P60 + P60 / 2 - 1, P60) == 1);
	// 60 fps content on a 120 Hz panel: two periods.
	CHECK(comp_weave_ndt_refreshes_per_frame(P60, P60 / 2) == 2);
	// 45 fps content on a 90 Hz panel: two periods.
	CHECK(comp_weave_ndt_refreshes_per_frame(2 * P90 + MS, P90) == 2);
}

TEST_CASE("weave next display time: next = display + period x k")
{
	const uint64_t d = T0 + 40 * MS;
	CHECK(comp_weave_ndt_next_display(0, P60, P60) == 0);               // no display time, nothing
	CHECK(comp_weave_ndt_next_display(d, P60, 0) == d + P60);           // no interval yet: one period
	CHECK(comp_weave_ndt_next_display(d, P60, P60 + MS) == d + P60);    // panel rate
	CHECK(comp_weave_ndt_next_display(d, P60, 2 * P60) == d + 2 * P60); // half rate
	CHECK(comp_weave_ndt_next_display(d, 0, 20 * MS) == d + 20 * MS);   // no period: the interval
	CHECK(comp_weave_ndt_next_display(d, 0, 0) == d);                   // neither
}

TEST_CASE("weave next display time: the median frame interval")
{
	comp_weave_ndt n;
	comp_weave_ndt_reset(&n);
	CHECK(comp_weave_ndt_median_interval(&n) == 0);

	// The first frame gives no interval.
	uint64_t t = T0;
	comp_weave_ndt_note_frame(&n, t);
	CHECK(comp_weave_ndt_median_interval(&n) == 0);

	// A steady 60 fps caller, one 3-period hitch: the median ignores it.
	for (int i = 0; i < 10; i++) {
		t += (i == 4) ? 3 * P60 : P60;
		comp_weave_ndt_note_frame(&n, t);
	}
	CHECK(comp_weave_ndt_median_interval(&n) == P60);
	CHECK(comp_weave_ndt_refreshes_per_frame(comp_weave_ndt_median_interval(&n), P60) == 1);

	// A pause is not a rate: dropped, and the next interval counts from it.
	t += 2000 * MS;
	comp_weave_ndt_note_frame(&n, t);
	CHECK(n.count == 10);
	CHECK(comp_weave_ndt_median_interval(&n) == P60);

	// The caller drops to half rate: once the window is mostly on the new
	// rate, k follows.
	for (int i = 0; i < COMP_WEAVE_NDT_WINDOW; i++) {
		t += 2 * P60;
		comp_weave_ndt_note_frame(&n, t);
	}
	CHECK(n.count == COMP_WEAVE_NDT_WINDOW);
	CHECK(comp_weave_ndt_median_interval(&n) == 2 * P60);
	CHECK(comp_weave_ndt_refreshes_per_frame(comp_weave_ndt_median_interval(&n), P60) == 2);

	// Times that do not move forward are ignored; 0 is not a time.
	const uint32_t before = n.count;
	comp_weave_ndt_note_frame(&n, t);
	comp_weave_ndt_note_frame(&n, 0);
	CHECK(n.count == before);
}

TEST_CASE("weave next display time: an even window takes the mean of the middle two")
{
	comp_weave_ndt n;
	comp_weave_ndt_reset(&n);
	uint64_t t = T0;
	comp_weave_ndt_note_frame(&n, t);
	t += 10 * MS;
	comp_weave_ndt_note_frame(&n, t);
	t += 20 * MS;
	comp_weave_ndt_note_frame(&n, t);
	CHECK(comp_weave_ndt_median_interval(&n) == 15 * MS);
}

TEST_CASE("weave present feedback: the published period follows the source")
{
	comp_weave_pf pf = {};
	CHECK(comp_weave_pf_published_period(&pf, COMP_WEAVE_PF_SOURCE_GRID) == 0);
	pf.grid.period_ns = P60;
	CHECK(comp_weave_pf_published_period(&pf, COMP_WEAVE_PF_SOURCE_GRID) == P60);
	CHECK(comp_weave_pf_published_period(&pf, COMP_WEAVE_PF_SOURCE_MEDIAN) == P60);
	// The queue's own period wins for the queue, else the grid's.
	CHECK(comp_weave_pf_published_period(&pf, COMP_WEAVE_PF_SOURCE_QUEUE) == P60);
	pf.queue.period_ns = P90;
	CHECK(comp_weave_pf_published_period(&pf, COMP_WEAVE_PF_SOURCE_QUEUE) == P90);
	CHECK(comp_weave_pf_published_period(&pf, COMP_WEAVE_PF_SOURCE_GRID) == P60);
	CHECK(comp_weave_pf_published_period(nullptr, COMP_WEAVE_PF_SOURCE_GRID) == 0);
}

/*
 * XR_DXR_weave v25: what the reported times are.
 */

TEST_CASE("weave present kind: absent is VSYNC_LATCHED, and VSYNC_LATCHED keeps the configured predictor")
{
	CHECK(comp_weave_pf_kind_or_default(COMP_WEAVE_PF_KIND_NONE) == COMP_WEAVE_PF_KIND_VSYNC_LATCHED);
	CHECK(comp_weave_pf_kind_or_default(COMP_WEAVE_PF_KIND_SWAP_RETURNED) == COMP_WEAVE_PF_KIND_SWAP_RETURNED);
	CHECK_FALSE(comp_weave_pf_kind_valid(0));
	CHECK(comp_weave_pf_kind_valid(1));
	CHECK(comp_weave_pf_kind_valid(3));
	CHECK_FALSE(comp_weave_pf_kind_valid(4));
	const uint32_t absent = comp_weave_pf_kind_or_default(0);
	for (comp_weave_pf_predictor p : {COMP_WEAVE_PF_MEDIAN_ONLY, COMP_WEAVE_PF_GRID, COMP_WEAVE_PF_QUEUE}) {
		CHECK(comp_weave_pf_predictor_for_kind(absent, p) == p);
		CHECK(comp_weave_pf_predictor_for_kind(COMP_WEAVE_PF_KIND_SWAP_RETURNED, p) ==
		      COMP_WEAVE_PF_MEDIAN_ONLY);
		CHECK(comp_weave_pf_predictor_for_kind(COMP_WEAVE_PF_KIND_DRAW_ISSUED, p) == COMP_WEAVE_PF_MEDIAN_ONLY);
	}

	// What the routes published before v25, for an absent kind: the grid, named as such.
	Queue q;
	q.steady(40, P60);
	const uint64_t s = q.start + P60;
	const comp_weave_pf_statement st = comp_weave_pf_state_all(&q.pf, s, s, false, 200 * MS);
	REQUIRE(st.grid_used);
	uint64_t h = 0;
	CHECK(comp_weave_pf_pick(&st, comp_weave_pf_predictor_for_kind(absent, COMP_WEAVE_PF_GRID), s, &h) ==
	      COMP_WEAVE_PF_SOURCE_GRID);
	CHECK(h == st.scanout_ns[COMP_WEAVE_PF_GRID] - s);
	CHECK(comp_weave_pf_published_period_for_kind(&q.pf, COMP_WEAVE_PF_SOURCE_GRID, absent) == P60);
}

TEST_CASE("weave present kind: a kind that is not vsync-latched publishes the median even when a grid locks")
{
	// Present-returned times of immediate flips: one weave per 60 Hz period,
	// each "presented" 20..28 ms later, nowhere near a vsync grid.
	g_rng = 2463534242ULL;
	comp_weave_pf pf = {};
	uint64_t start = T0;
	uint64_t fence = 0;
	for (int i = 0; i < 200; i++) {
		start += P60;
		comp_weave_pf_record_weave(&pf, ++fence, start, 0, nullptr, false);
		const uint64_t r = 20 * MS + (uint64_t)(urand() * 8e6);
		REQUIRE(comp_weave_pf_report(&pf, fence, (int64_t)(start + r), start) == COMP_WEAVE_PF_ACCEPTED);
	}
	const uint64_t s = start + P60;
	const comp_weave_pf_statement st = comp_weave_pf_state_all(&pf, s, s, false, 200 * MS);
	REQUIRE(pf.grid.period_ns != 0); // the grid half did lock a period on these times...
	REQUIRE(st.grid_used);
	const uint64_t median = comp_weave_pf_predict(&pf, s);
	REQUIRE(median != 0);
	for (uint32_t kind : {(uint32_t)COMP_WEAVE_PF_KIND_SWAP_RETURNED, (uint32_t)COMP_WEAVE_PF_KIND_DRAW_ISSUED}) {
		for (comp_weave_pf_predictor env : {COMP_WEAVE_PF_GRID, COMP_WEAVE_PF_QUEUE}) {
			uint64_t h = 0;
			// ...and it is never what is published for them.
			CHECK(comp_weave_pf_pick(&st, comp_weave_pf_predictor_for_kind(kind, env), s, &h) ==
			      COMP_WEAVE_PF_SOURCE_MEDIAN);
			CHECK(h == median);
		}
		CHECK(comp_weave_pf_published_period_for_kind(&pf, COMP_WEAVE_PF_SOURCE_MEDIAN, kind) == 0);
	}
	// The other predictors are still stated, so they are still scored.
	CHECK(st.scanout_ns[COMP_WEAVE_PF_GRID] != 0);
	CHECK(st.scanout_ns[COMP_WEAVE_PF_QUEUE] != 0);
}

TEST_CASE("weave present kind: a kind change restarts the estimate, pending weaves still resolve")
{
	Queue q;
	q.steady(40, P60);
	REQUIRE(comp_weave_pf_predict(&q.pf, q.start) != 0);
	REQUIRE(q.pf.grid.period_ns == P60);
	const uint64_t reported = q.fence;
	const uint64_t a = q.weave(P60); // woven, not reported yet
	const uint64_t a_start = q.start;
	const uint64_t b = q.weave(P60);
	const uint64_t b_start = q.start;
	const uint64_t accepted = q.pf.accepted_total;

	comp_weave_pf_restart(&q.pf);
	// Everything learned is gone: unknown again, no grid, no queue anchor.
	CHECK(comp_weave_pf_predict(&q.pf, q.start) == 0);
	CHECK(q.pf.grid.period_ns == 0);
	CHECK(q.pf.deadline_ns == 0);
	CHECK(q.pf.queue.fence_value == 0);
	CHECK(q.pf.last_fence_value == b);
	CHECK(q.pf.accepted_total == accepted); // lifetime
	// What the old estimate stated is not scored against the new one.
	CHECK(q.pf.ring[a % COMP_WEAVE_PF_RING].stated_ns == 0);

	// A frame reported before the restart stays reported; the pending ones resolve.
	CHECK(comp_weave_pf_report(&q.pf, reported, (int64_t)(q.start + 20 * MS), q.start) ==
	      COMP_WEAVE_PF_REJECTED_UNKNOWN);
	CHECK(comp_weave_pf_report(&q.pf, a, (int64_t)(a_start + 25 * MS), q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(comp_weave_pf_report(&q.pf, b, (int64_t)(b_start + 25 * MS), q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(comp_weave_pf_predict(&q.pf, q.start) == 0); // two of the minimum three
	const uint64_t c = q.weave(P60);
	CHECK(comp_weave_pf_report(&q.pf, c, (int64_t)(q.start + 25 * MS), q.start) == COMP_WEAVE_PF_ACCEPTED);
	CHECK(comp_weave_pf_predict(&q.pf, q.start) == 25 * MS);
}
