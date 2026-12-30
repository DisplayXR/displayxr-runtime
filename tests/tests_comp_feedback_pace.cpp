// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for feedback pacing's wait / slip logic (#2068).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_feedback_pace.h"

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t S = 1000ULL * MS;
static constexpr uint64_t P60 = 16666666ULL;

//! Run one window of waits with @p slips of them timing out.
static comp_fb_pace_event
window(comp_fb_pace &p, int slips, uint64_t &now)
{
	comp_fb_pace_event last = COMP_FB_PACE_NONE;
	for (int i = 0; i < COMP_FB_PACE_WINDOW; i++) {
		now += P60;
		const bool ok = i >= slips;
		const comp_fb_pace_event e = comp_fb_pace_on_wait(&p, ok, ok ? 4 * MS : 25 * MS, now);
		if (e != COMP_FB_PACE_NONE) {
			last = e;
		}
	}
	return last;
}

TEST_CASE("fb pace: latency 1 waits on the newest commit, deeper waits further back")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, true);
	CHECK(comp_fb_pace_wait_target(&p, 0) == 0); // nothing committed yet
	CHECK(comp_fb_pace_wait_target(&p, 10) == 10);
	comp_fb_pace_init(&p, 2, true);
	CHECK(comp_fb_pace_wait_target(&p, 10) == 9);
	CHECK(comp_fb_pace_wait_target(&p, 1) == 0);
}

TEST_CASE("fb pace: the knob is clamped to 1..4")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 0, true);
	CHECK(p.depth == 1);
	comp_fb_pace_init(&p, 9, true);
	CHECK(p.depth == COMP_FB_PACE_MAX_DEPTH);
}

TEST_CASE("fb pace: timeout is 1.5 periods, 25 ms before the period is known")
{
	CHECK(comp_fb_pace_timeout_ns(P60) == P60 + P60 / 2);
	CHECK(comp_fb_pace_timeout_ns(0) == 25 * MS);
}

TEST_CASE("fb pace: feedback that never arrives turns pacing off after three slips")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, true);
	uint64_t now = 10 * S;
	CHECK(comp_fb_pace_on_wait(&p, false, 25 * MS, now) == COMP_FB_PACE_NONE);
	CHECK(comp_fb_pace_on_wait(&p, false, 25 * MS, now) == COMP_FB_PACE_NONE);
	CHECK(comp_fb_pace_on_wait(&p, false, 25 * MS, now) == COMP_FB_PACE_OFF);
	CHECK(p.off);
	CHECK(comp_fb_pace_wait_target(&p, 10) == 0);

	SECTION("once a wait has succeeded, slips in a row are occlusion, not absence")
	{
		comp_fb_pace q;
		comp_fb_pace_init(&q, 1, true);
		comp_fb_pace_on_wait(&q, true, 4 * MS, now);
		for (int i = 0; i < 10; i++) {
			CHECK(comp_fb_pace_on_wait(&q, false, 25 * MS, now) != COMP_FB_PACE_OFF);
		}
		CHECK_FALSE(q.off);
	}
}

TEST_CASE("fb pace: an ~8% slip window escalates once, capped at base + 1")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, true);
	uint64_t now = 10 * S;
	window(p, 0, now); // establish ever_ok
	CHECK(window(p, COMP_FB_PACE_SLIP_LIMIT - 1, now) == COMP_FB_PACE_NONE);
	CHECK(p.depth == 1);
	CHECK(window(p, COMP_FB_PACE_SLIP_LIMIT, now) == COMP_FB_PACE_DEEPER);
	CHECK(p.depth == 2);
	CHECK(window(p, 40, now) == COMP_FB_PACE_AT_CAP); // the cap
	CHECK(p.depth == 2);
}

TEST_CASE("fb pace: return probe needs three clean windows and the dwell")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, true);
	uint64_t now = 10 * S;
	window(p, 0, now);
	REQUIRE(window(p, 20, now) == COMP_FB_PACE_DEEPER);
	// Three clean windows are ~6 s: inside the 30 s dwell, no probe yet.
	for (int i = 0; i < 3; i++) {
		CHECK(window(p, 0, now) == COMP_FB_PACE_NONE);
	}
	CHECK(p.depth == 2);
	now += 30 * S;
	CHECK(window(p, 0, now) == COMP_FB_PACE_SHALLOWER);
	CHECK(p.depth == 1);

	SECTION("a probe that fails soon after doubles the dwell")
	{
		CHECK(window(p, 20, now) == COMP_FB_PACE_DEEPER);
		CHECK(p.dwell_ns == 2 * COMP_FB_PACE_DWELL_NS);
	}
}

TEST_CASE("fb pace: DXR_LATE_WEAVE_AUTOBACKOFF=0 holds the latency")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, false);
	uint64_t now = 10 * S;
	window(p, 0, now);
	CHECK(window(p, 60, now) == COMP_FB_PACE_NONE);
	CHECK(p.depth == 1);
}

TEST_CASE("fb pace: trace totals are taken and reset")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, true);
	comp_fb_pace_on_wait(&p, true, 4 * MS, 1 * S);
	comp_fb_pace_on_wait(&p, false, 25 * MS, 1 * S);
	uint64_t w = 0, s = 0, sum = 0;
	comp_fb_pace_take_stats(&p, &w, &s, &sum);
	CHECK(w == 2);
	CHECK(s == 1);
	CHECK(sum == 29 * MS);
	comp_fb_pace_take_stats(&p, &w, &s, &sum);
	CHECK(w == 0);
}

TEST_CASE("fb pace: a vsync-doubled paced frame is judged at 1.55 periods")
{
	CHECK_FALSE(comp_fb_pace_interval_doubled(P60, P60));
	CHECK_FALSE(comp_fb_pace_interval_doubled(25 * MS, P60)); // 1.5 periods: jitter, not doubled
	CHECK(comp_fb_pace_interval_doubled(2 * P60, P60));
	CHECK_FALSE(comp_fb_pace_interval_doubled(0, P60));
	CHECK_FALSE(comp_fb_pace_interval_doubled(2 * P60, 0));
	CHECK_FALSE(comp_fb_pace_interval_doubled(300 * MS, P60)); // a stall is not judged
}

namespace {

//! Feedback pacing as the vk_native target runs it, with a presented-frame
//! counter standing in for the window system's.
struct Pacer
{
	comp_fb_pace p = {};
	uint64_t now = 10 * S;
	uint64_t presented = 0;

	Pacer()
	{
		comp_fb_pace_init_feedback(&p, 1, true, now);
	}

	//! Let the start-up settle pass.
	void
	settle_out()
	{
		now += COMP_FB_PACE_SETTLE_NS + 1;
	}

	//! One paced frame: feedback in time or not, and the frame interval.
	comp_fb_pace_event
	frame(bool ok, uint64_t interval)
	{
		now += interval;
		if (ok) {
			presented++;
		}
		return comp_fb_pace_on_frame(&p, ok, interval, P60, ok ? 1 * MS : comp_fb_pace_timeout_ns(P60), now,
		                             presented);
	}

	//! One window; every @p every_nth frame doubled (0 = none). Returns the last event.
	comp_fb_pace_event
	window(int every_nth)
	{
		comp_fb_pace_event last = COMP_FB_PACE_NONE;
		for (int i = 0; i < COMP_FB_PACE_WINDOW; i++) {
			const bool doubled = every_nth != 0 && i % every_nth == 0;
			const comp_fb_pace_event e = frame(true, doubled ? 2 * P60 : P60);
			if (e != COMP_FB_PACE_NONE) {
				last = e;
			}
		}
		return last;
	}
};

} // namespace

TEST_CASE("fb pace: latency 1 that costs presents with no timeout escalates on a SUSTAINED rate")
{
	// The windowed case that kept pacing opt-in: every wait returns in time,
	// but ~10% of the paced frames take two vblanks.
	Pacer x;
	x.settle_out();
	CHECK(x.window(10) == COMP_FB_PACE_NONE); // one bad window is not a rate
	CHECK(comp_fb_pace_effective(&x.p) == 1);
	CHECK(x.window(10) == COMP_FB_PACE_DEEPER);
	CHECK(comp_fb_pace_effective(&x.p) == 2);
	CHECK_FALSE(x.p.off);
	CHECK(comp_fb_pace_blocking(&x.p));
	// One bad window between clean ones never escalates.
	Pacer y;
	y.settle_out();
	for (int w = 0; w < 6; w++) {
		CHECK(y.window(w % 2 == 0 ? 10 : 0) == COMP_FB_PACE_NONE);
	}
	CHECK(comp_fb_pace_effective(&y.p) == 1);
}

TEST_CASE("fb pace: a full-rate paced session stays at latency 1")
{
	Pacer x;
	x.settle_out();
	for (int w = 0; w < 4; w++) {
		CHECK(x.window(COMP_FB_PACE_WINDOW) == COMP_FB_PACE_NONE); // one doubled frame per window
	}
	CHECK(comp_fb_pace_effective(&x.p) == 1);
}

TEST_CASE("fb pace: the full-screen toggle transient costs no step (hardware replay)")
{
	// The run that escalated for good: pacing starts, the app toggles full
	// screen ~1.5 s later (NOT_1TO1 -> cleared, a swapchain rebuild), the
	// desktop holds three commits past the bound, and the queue that built up
	// drains over the next frames as vsync-doubled intervals.
	Pacer x;
	x.settle_out();
	for (int i = 0; i < 30; i++) {
		x.frame(true, P60);
	}
	comp_fb_pace_settle(&x.p, x.now);          // NOT_1TO1 / geometry change
	comp_fb_pace_surface_changed(&x.p, x.now); // the swapchain rebuild
	for (int i = 0; i < 3; i++) {
		CHECK(x.frame(false, comp_fb_pace_timeout_ns(P60)) == COMP_FB_PACE_NONE);
	}
	for (int i = 0; i < 15; i++) {
		CHECK(x.frame(true, 2 * P60) == COMP_FB_PACE_NONE);
	}
	CHECK(comp_fb_pace_blocking(&x.p)); // not suspended by it
	for (int w = 0; w < 3; w++) {
		CHECK(x.window(0) == COMP_FB_PACE_NONE);
	}
	CHECK(comp_fb_pace_effective(&x.p) == 1);
	// The same burst WITHOUT a settle (a change nobody reported) still costs no
	// step: it is one slipping window, and escalation needs two.
	Pacer y;
	y.settle_out();
	for (int i = 0; i < 30; i++) {
		y.frame(true, P60);
	}
	for (int i = 0; i < 3; i++) {
		y.frame(false, comp_fb_pace_timeout_ns(P60));
	}
	REQUIRE_FALSE(comp_fb_pace_blocking(&y.p));
	CHECK(comp_fb_pace_try_resume(&y.p, y.presented + COMP_FB_PACE_RESUME_PRESENTS, y.now));
	y.presented += COMP_FB_PACE_RESUME_PRESENTS;
	y.settle_out();
	for (int w = 0; w < 3; w++) {
		CHECK(y.window(0) == COMP_FB_PACE_NONE);
	}
	CHECK(comp_fb_pace_effective(&y.p) == 1);
}

TEST_CASE("fb pace: suspend, then resume at the previous latency when frames are presented again")
{
	Pacer x;
	x.settle_out();
	// Run at latency 2 (a windowed session that earned it).
	x.window(10);
	x.window(10);
	REQUIRE(comp_fb_pace_effective(&x.p) == 2);
	// Hidden: three waits run to the bound.
	for (int i = 0; i < COMP_FB_PACE_STALLED; i++) {
		REQUIRE(comp_fb_pace_blocking(&x.p));
		x.frame(false, comp_fb_pace_timeout_ns(P60));
	}
	CHECK_FALSE(comp_fb_pace_blocking(&x.p));
	CHECK_FALSE(x.p.off);
	// Unpaced while suspended: our newest commit is never on glass when the
	// next frame looks (the queue filled), so nothing keyed on it would ever
	// resume. One presented frame is not enough...
	CHECK_FALSE(comp_fb_pace_try_resume(&x.p, x.presented + 1, x.now));
	CHECK_FALSE(comp_fb_pace_blocking(&x.p));
	// ...two are: paced again, at latency 2, with a settle.
	CHECK(comp_fb_pace_try_resume(&x.p, x.presented + 2, x.now));
	x.presented += 2;
	CHECK(comp_fb_pace_blocking(&x.p));
	CHECK(comp_fb_pace_effective(&x.p) == 2);
	CHECK(comp_fb_pace_settling(&x.p, x.now));
	// The drain right after the resume is not counted.
	for (int i = 0; i < 20; i++) {
		CHECK(x.frame(true, 2 * P60) == COMP_FB_PACE_NONE);
	}
	CHECK(comp_fb_pace_effective(&x.p) == 2);
	// A counter that restarted does not strand it.
	Pacer y;
	y.settle_out();
	y.presented = 100;
	y.frame(true, P60);
	for (int i = 0; i < COMP_FB_PACE_STALLED; i++) {
		y.frame(false, comp_fb_pace_timeout_ns(P60));
	}
	REQUIRE_FALSE(comp_fb_pace_blocking(&y.p));
	CHECK_FALSE(comp_fb_pace_try_resume(&y.p, 0, y.now));
	CHECK(comp_fb_pace_try_resume(&y.p, 2, y.now));
}

TEST_CASE("fb pace: latency 2 probes back to 1 after a clean stretch, with back-off")
{
	Pacer x;
	x.settle_out();
	x.window(10);
	x.window(10);
	REQUIRE(comp_fb_pace_effective(&x.p) == 2);
	// Clean at 2: three clean windows and the 5 s dwell -> probe to 1.
	comp_fb_pace_event e = COMP_FB_PACE_NONE;
	int windows = 0;
	while (e != COMP_FB_PACE_SHALLOWER) {
		e = x.window(0);
		REQUIRE(++windows <= 6);
	}
	CHECK(comp_fb_pace_effective(&x.p) == 1);
	CHECK(x.p.dwell_ns == COMP_FB_PACE_FB_DWELL_NS);
	// The probe fails (the session really slips at 1): back to 2, dwell doubled.
	x.window(10);
	CHECK(x.window(10) == COMP_FB_PACE_DEEPER);
	CHECK(comp_fb_pace_effective(&x.p) == 2);
	CHECK(x.p.dwell_ns == 2 * COMP_FB_PACE_FB_DWELL_NS);
}

TEST_CASE("fb pace: a swapchain rebuild resets to the base latency and settles")
{
	Pacer x;
	x.settle_out();
	x.window(10);
	x.window(10);
	REQUIRE(comp_fb_pace_effective(&x.p) == 2);
	comp_fb_pace_surface_changed(&x.p, x.now);
	CHECK(comp_fb_pace_effective(&x.p) == 1);
	CHECK(comp_fb_pace_settling(&x.p, x.now));
	CHECK(comp_fb_pace_blocking(&x.p));
}

TEST_CASE("fb pace: doubled frames with arriving feedback never count as 'never resolved'")
{
	comp_fb_pace p;
	comp_fb_pace_init(&p, 1, true);
	uint64_t now = 10 * S;
	for (int i = 0; i < 5; i++) {
		now += 2 * P60;
		CHECK(comp_fb_pace_on_frame(&p, true, 2 * P60, P60, 1 * MS, now, (uint64_t)i) != COMP_FB_PACE_OFF);
	}
	CHECK_FALSE(p.off);
	CHECK(p.ever_ok);
	// Feedback that never arrives at all: off after three, as before.
	comp_fb_pace q;
	comp_fb_pace_init(&q, 1, true);
	comp_fb_pace_on_frame(&q, false, 0, P60, 25 * MS, now, 0);
	comp_fb_pace_on_frame(&q, false, 0, P60, 25 * MS, now, 0);
	CHECK(comp_fb_pace_on_frame(&q, false, 0, P60, 25 * MS, now, 0) == COMP_FB_PACE_OFF);
	CHECK_FALSE(comp_fb_pace_blocking(&q));
}
