// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the client-presents texture session's present report
 *         (XR_DXR_win32_window_binding v10): the sample-time join, the
 *         rejections and the kind -> predictor choice.
 */

#include "catch_amalgamated.hpp"

#include "util/comp_texture_present_report.h"
#include "util/comp_texture_present_report_session.h"

#include <cstdint>
#include <cstring>
#include <memory>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P60 = 16666666ULL;
static constexpr uint64_t T0 = 1000ULL * MS; // nothing here starts at time 0

namespace {

struct Sim
{
	std::unique_ptr<comp_tpr> t{new comp_tpr()};
	uint64_t now = T0;

	Sim()
	{
		comp_tpr_reset(t.get());
	}

	//! One weave: starts at now, done @p work later; returns its id.
	uint64_t
	weave(uint64_t work = 2 * MS, comp_tpr_mode mode = COMP_TPR_MODE_GRID)
	{
		(void)comp_tpr_begin_weave(t.get(), now, mode);
		return comp_tpr_end_weave(t.get(), now + work);
	}

	const comp_tpr_weave &
	w(uint64_t id) const
	{
		return t->ring[id % COMP_TPR_RING];
	}

	comp_tpr_verdict
	report(int64_t sample, int64_t present, uint32_t kind = COMP_TPR_KIND_VSYNC_LATCHED, uint64_t *out = nullptr)
	{
		const comp_tpr_entry e = {sample, present, kind};
		return comp_tpr_report_one(t.get(), &e, now, out);
	}
};

} // namespace

TEST_CASE("texture present report: the join takes the newest weave done at or before the sample")
{
	Sim s;
	const uint64_t a = s.weave();
	s.now += P60;
	const uint64_t b = s.weave();
	s.now += P60;
	const uint64_t c = s.weave();

	uint64_t got = 0;
	// Between b's done time and c's: b.
	const int64_t sample = (int64_t)(s.w(b).done_ns + 3 * MS);
	REQUIRE((uint64_t)sample < s.w(c).done_ns);
	CHECK(s.report(sample, sample + (int64_t)(20 * MS), COMP_TPR_KIND_VSYNC_LATCHED, &got) == COMP_TPR_ACCEPTED);
	CHECK(got == b);

	// Exactly a's done time (lastWovenTimeNs passed back): a, not a later one.
	CHECK(s.report((int64_t)s.w(a).done_ns, (int64_t)(s.w(a).done_ns + 30 * MS), COMP_TPR_KIND_VSYNC_LATCHED,
	               &got) == COMP_TPR_ACCEPTED);
	CHECK(got == a);

	// After every weave: the newest.
	CHECK(s.report((int64_t)(s.w(c).done_ns + 5 * MS), (int64_t)(s.w(c).done_ns + 25 * MS),
	               COMP_TPR_KIND_VSYNC_LATCHED, &got) == COMP_TPR_ACCEPTED);
	CHECK(got == c);
}

TEST_CASE("texture present report: lastWovenTimeNs resolves to exactly that weave")
{
	Sim s;
	// Two weaves done at the same instant: the second is moved one ns later,
	// so a passed-back value still names one weave.
	(void)comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
	const uint64_t a = comp_tpr_end_weave(s.t.get(), s.now + MS);
	const uint64_t a_done = comp_tpr_last_woven_ns(s.t.get());
	(void)comp_tpr_begin_weave(s.t.get(), s.now + MS / 2, COMP_TPR_MODE_GRID);
	const uint64_t b = comp_tpr_end_weave(s.t.get(), s.now + MS);
	const uint64_t b_done = comp_tpr_last_woven_ns(s.t.get());
	CHECK(b_done == a_done + 1);

	uint64_t got = 0;
	CHECK(s.report((int64_t)a_done, (int64_t)(a_done + 20 * MS), COMP_TPR_KIND_VSYNC_LATCHED, &got) ==
	      COMP_TPR_ACCEPTED);
	CHECK(got == a);
	CHECK(s.report((int64_t)b_done, (int64_t)(b_done + 20 * MS), COMP_TPR_KIND_VSYNC_LATCHED, &got) ==
	      COMP_TPR_ACCEPTED);
	CHECK(got == b);
}

TEST_CASE("texture present report: rejections are counted, never fatal")
{
	Sim s;
	// Before any weave.
	CHECK(s.report((int64_t)s.now, (int64_t)(s.now + 20 * MS)) == COMP_TPR_REJECTED_NO_WEAVE);

	const uint64_t a = s.weave();
	const int64_t done = (int64_t)s.w(a).done_ns;

	// A sample before the first weave was done.
	CHECK(s.report(done - 1, done + (int64_t)(20 * MS)) == COMP_TPR_REJECTED_NO_WEAVE);
	// Present before sample.
	CHECK(s.report(done + (int64_t)MS, done) == COMP_TPR_REJECTED_PRESENT_BEFORE_SAMPLE);
	// Bad times / kind.
	CHECK(s.report(0, done) == COMP_TPR_REJECTED_BAD);
	CHECK(s.report(done, -5) == COMP_TPR_REJECTED_BAD);
	CHECK(s.report(done, done + (int64_t)(20 * MS), 0) == COMP_TPR_REJECTED_BAD);
	CHECK(s.report(done, done + (int64_t)(20 * MS), 7) == COMP_TPR_REJECTED_BAD);
	// Absurd latency: more than 200 ms after the weave started.
	CHECK(s.report(done, (int64_t)(s.w(a).start_ns + 201 * MS)) == COMP_TPR_REJECTED_LATENCY);
	// The weave is still unreported, so a sane report of it is accepted...
	CHECK(s.report(done, done + (int64_t)(20 * MS)) == COMP_TPR_ACCEPTED);
	// ...once: a second sample of the same weave (the app copied twice) is a duplicate.
	CHECK(s.report(done + (int64_t)(5 * MS), done + (int64_t)(30 * MS)) == COMP_TPR_REJECTED_DUPLICATE);

	CHECK(s.t->accepted == 1);
	CHECK(s.t->rejected[COMP_TPR_REJECTED_NO_WEAVE] == 2);
	CHECK(s.t->rejected[COMP_TPR_REJECTED_PRESENT_BEFORE_SAMPLE] == 1);
	CHECK(s.t->rejected[COMP_TPR_REJECTED_BAD] == 4);
	CHECK(s.t->rejected[COMP_TPR_REJECTED_LATENCY] == 1);
	CHECK(s.t->rejected[COMP_TPR_REJECTED_DUPLICATE] == 1);
}

TEST_CASE("texture present report: a sample older than the ring finds no weave")
{
	Sim s;
	const uint64_t first = s.weave();
	const int64_t first_done = (int64_t)s.w(first).done_ns;
	for (int i = 0; i < COMP_TPR_RING + 4; i++) {
		s.now += P60;
		s.weave();
	}
	CHECK(s.report(first_done, first_done + (int64_t)(20 * MS)) == COMP_TPR_REJECTED_NO_WEAVE);
}

TEST_CASE("texture present report: kind -> predictor choice")
{
	CHECK(comp_tpr_predictor_for_kind(COMP_TPR_KIND_VSYNC_LATCHED, COMP_TPR_MODE_GRID) == COMP_TPR_MODE_GRID);
	CHECK(comp_tpr_predictor_for_kind(COMP_TPR_KIND_VSYNC_LATCHED, COMP_TPR_MODE_QUEUE) == COMP_TPR_MODE_QUEUE);
	CHECK(comp_tpr_predictor_for_kind(COMP_TPR_KIND_VSYNC_LATCHED, COMP_TPR_MODE_MEDIAN) == COMP_TPR_MODE_MEDIAN);
	// Not on the vsync grid: never the grid or the queue, whatever the env says.
	for (comp_tpr_mode m : {COMP_TPR_MODE_GRID, COMP_TPR_MODE_QUEUE, COMP_TPR_MODE_MEDIAN}) {
		CHECK(comp_tpr_predictor_for_kind(COMP_TPR_KIND_SWAP_RETURNED, m) == COMP_TPR_MODE_MEDIAN);
		CHECK(comp_tpr_predictor_for_kind(COMP_TPR_KIND_DRAW_ISSUED, m) == COMP_TPR_MODE_MEDIAN);
		CHECK(comp_tpr_predictor_for_kind(COMP_TPR_KIND_NONE, m) == COMP_TPR_MODE_MEDIAN);
	}
}

namespace {

/*!
 * The app samples every other weave at 30/s and its frame lands on a 60 Hz
 * vsync grid; @p kind says what it reports. Returns the last publish.
 */
comp_tpr_publish
run_half_rate(Sim &s, uint32_t kind, int frames, uint64_t vsync_phase = 3 * MS)
{
	comp_tpr_publish p = {};
	const uint64_t grid0 = T0 + vsync_phase;
	for (int i = 0; i < frames; i++) {
		s.now = T0 + (uint64_t)i * P60;
		p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
		const uint64_t id = comp_tpr_end_weave(s.t.get(), s.now + 2 * MS);
		if (i % 2 == 1) {
			const uint64_t done = s.w(id).done_ns;
			const uint64_t sample = done + MS;
			// Two vsyncs after the sample, on the grid (VSYNC) or 1.7 ms off it (SWAP).
			uint64_t k = (sample - grid0) / P60 + 2;
			uint64_t present = grid0 + k * P60;
			if (kind != COMP_TPR_KIND_VSYNC_LATCHED) {
				present += 1700 * 1000;
			}
			REQUIRE(s.report((int64_t)sample, (int64_t)present, kind) == COMP_TPR_ACCEPTED);
		}
	}
	return p;
}

} // namespace

TEST_CASE("texture present report: nothing is published before enough reports")
{
	Sim s;
	comp_tpr_publish p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
	CHECK(p.horizon_ns == 0);
	CHECK(p.residual_ns == 0);
	CHECK(p.source == COMP_WEAVE_PF_SOURCE_NONE);
	// Two accepted reports: still below COMP_WEAVE_PF_MIN_REPORTS.
	p = run_half_rate(s, COMP_TPR_KIND_VSYNC_LATCHED, 4);
	CHECK(s.t->accepted == 2);
	s.now += P60;
	p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
	CHECK(p.horizon_ns == 0);
}

TEST_CASE("texture present report: VSYNC_LATCHED publishes the grid, SWAP_RETURNED the median")
{
	SECTION("vsync")
	{
		Sim s;
		run_half_rate(s, COMP_TPR_KIND_VSYNC_LATCHED, 120);
		s.now += P60;
		const comp_tpr_publish p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
		CHECK(p.source == COMP_WEAVE_PF_SOURCE_GRID);
		CHECK(p.horizon_ns > 0);
		CHECK(p.horizon_ns < 100 * MS);
		CHECK(p.residual_ns > 0);
	}
	SECTION("swap")
	{
		Sim s;
		run_half_rate(s, COMP_TPR_KIND_SWAP_RETURNED, 120);
		s.now += P60;
		const comp_tpr_publish p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
		CHECK(p.source == COMP_WEAVE_PF_SOURCE_MEDIAN);
		CHECK(p.horizon_ns == p.residual_ns);
		CHECK(p.horizon_ns > 0);
	}
	SECTION("draw issued, even with the queue asked for")
	{
		Sim s;
		run_half_rate(s, COMP_TPR_KIND_DRAW_ISSUED, 120);
		s.now += P60;
		const comp_tpr_publish p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_QUEUE);
		CHECK(p.source == COMP_WEAVE_PF_SOURCE_MEDIAN);
	}
}

TEST_CASE("texture present report: stale reports publish 0 again")
{
	Sim s;
	run_half_rate(s, COMP_TPR_KIND_VSYNC_LATCHED, 60);
	s.now += P60;
	REQUIRE(comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID).horizon_ns != 0);
	s.now += COMP_WEAVE_PF_STALE_NS + MS;
	const comp_tpr_publish p = comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
	CHECK(p.horizon_ns == 0);
	CHECK(p.residual_ns == 0);
	CHECK(comp_tpr_lookahead_ns(s.t.get(), s.now, P60) == 0);
}

TEST_CASE("texture present report: a kind change starts the predictor over, pending weaves still resolve")
{
	Sim s;
	run_half_rate(s, COMP_TPR_KIND_VSYNC_LATCHED, 60);
	s.now += P60;
	const uint64_t pending = s.weave();
	const uint64_t done = s.w(pending).done_ns;
	CHECK(s.report((int64_t)(done + MS), (int64_t)(done + 30 * MS), COMP_TPR_KIND_SWAP_RETURNED) ==
	      COMP_TPR_ACCEPTED);
	CHECK(s.t->kind == COMP_TPR_KIND_SWAP_RETURNED);
	CHECK(s.t->kind_resets == 1);
	// One report since the restart: below the minimum, so unknown again.
	s.now += P60;
	CHECK(comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID).horizon_ns == 0);
}

TEST_CASE("texture present report: the xrWaitFrame lookahead is wait->weave plus the residual")
{
	Sim s;
	run_half_rate(s, COMP_TPR_KIND_VSYNC_LATCHED, 60);
	// Wait returns 4 ms before each weave.
	for (int i = 0; i < 40; i++) {
		s.now += P60;
		comp_tpr_mark_wait_frame(s.t.get(), s.now - 4 * MS);
		(void)comp_tpr_begin_weave(s.t.get(), s.now, COMP_TPR_MODE_GRID);
		(void)comp_tpr_end_weave(s.t.get(), s.now + 2 * MS);
	}
	const uint64_t r = comp_weave_pf_predict(&s.t->pf, s.now);
	REQUIRE(r != 0);
	const uint64_t la = comp_tpr_lookahead_ns(s.t.get(), s.now, P60);
	CHECK(la + 1000 >= r + 4 * MS);
	CHECK(la <= r + 4 * MS + 1000);
}

TEST_CASE("texture present report: the session layer accepts NULL as 'off'")
{
	uint64_t r = 1, h = 1;
	CHECK_FALSE(comp_tpr_session_begin_weave(nullptr, &r, &h));
	CHECK(r == 0);
	CHECK(h == 0);
	comp_tpr_session_end_weave(nullptr);
	comp_tpr_entry e = {1, 2, COMP_TPR_KIND_VSYNC_LATCHED};
	comp_tpr_session_report(nullptr, &e, 1);
	CHECK(comp_tpr_session_last_woven_ns(nullptr) == 0);
	CHECK(comp_tpr_session_lookahead_ns(nullptr, P60) == 0);
}

TEST_CASE("texture present report: the session layer round trip")
{
	comp_tpr_session *s = comp_tpr_session_create("test");
	REQUIRE(s != nullptr);
	uint64_t r = 1, h = 1;
	CHECK_FALSE(comp_tpr_session_begin_weave(s, &r, &h)); // nothing published yet
	CHECK(h == 0);
	comp_tpr_session_end_weave(s);
	const uint64_t done = comp_tpr_session_last_woven_ns(s);
	CHECK(done != 0);
	// Over-long batches are clipped, garbage is ignored, nothing crashes.
	comp_tpr_entry e[12] = {};
	e[0] = {(int64_t)done, (int64_t)(done + 20 * MS), COMP_TPR_KIND_VSYNC_LATCHED};
	comp_tpr_session_report(s, e, 12);
	comp_tpr_session_destroy(&s);
	CHECK(s == nullptr);
}
