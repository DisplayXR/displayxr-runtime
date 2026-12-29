// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the adaptive wake delay's rule.
 */

#include "catch_amalgamated.hpp"

#include "util/comp_wake_pace.h"

#include <algorithm>
#include <functional>

namespace {

constexpr uint64_t US = 1000;
constexpr uint64_t MS = 1000 * US;
constexpr uint64_t PERIOD = 16667 * US;

/*!
 * One app on one weave-paced chain. The weave starts at a tick; the app is woken
 * right after the present, plus the delay; its frame is ready @ref cost_ns after
 * the wake. A frame that is not ready at its tick weaves at the next one.
 */
struct app_sim
{
	comp_wake_pace p{};
	uint64_t period = PERIOD;
	uint64_t cost_ns = 2 * MS;
	uint64_t weave_cost_ns = 1 * MS;
	uint64_t now = 1000 * MS;
	int64_t id = 0;
	bool locates = true;
	bool app_paced = false;
	bool timed = true;
	uint32_t weaves = 0;
	uint64_t first_tick = 0, last_tick = 0;
	//! Changes one frame's evidence.
	std::function<void(comp_wake_pace_weave &)> edit;
	comp_wake_pace_result r{};

	explicit app_sim(uint64_t max_ns = 0)
	{
		comp_wake_pace_init(&p, max_ns);
	}

	comp_wake_pace_result
	frame()
	{
		r = comp_wake_pace_decide(&p, now, app_paced);
		now += r.delay_ns;
		comp_wake_pace_woke(&p, ++id, now);
		if (locates) {
			comp_wake_pace_locate(&p);
		}

		const uint64_t arrival = now + cost_ns;
		const uint64_t tick = (arrival / period + 1) * period;
		comp_wake_pace_weave w{};
		w.woven = w.presented = true;
		w.ready_ns = w.arrive_ns = arrival;
		w.weave_ns = tick;
		w.blocked_ns = tick - arrival;
		w.period_ns = period;
		w.queue_depth = 1;
		if (edit) {
			edit(w);
		}
		comp_wake_pace_commit(&p, id, timed ? &w : nullptr);

		weaves++;
		first_tick = first_tick == 0 ? tick : first_tick;
		last_tick = tick;
		now = tick + weave_cost_ns;
		return r;
	}

	void
	frames(uint32_t n)
	{
		for (uint32_t i = 0; i < n; i++) {
			frame();
		}
	}

	//! One frame with the evidence changed by @p e, and the decision after it.
	comp_wake_pace_result
	frame_with(std::function<void(comp_wake_pace_weave &)> e)
	{
		edit = std::move(e);
		frame();
		edit = nullptr;
		return frame();
	}

	uint32_t
	skipped_ticks() const
	{
		return (uint32_t)((last_tick - first_tick) / period) + 1 - weaves;
	}
};

//! Past the warmup and the growth.
constexpr uint32_t SETTLED = COMP_WAKE_PACE_SAMPLES + 100;

} // namespace

TEST_CASE("wake_pace_light_app_reaches_the_cap", "[wake_pace]")
{
	app_sim a;
	uint64_t prev = 0;
	uint32_t engaged = 0;
	for (uint32_t i = 0; i < 600; i++) {
		const auto r = a.frame();
		CHECK(r.delay_ns <= prev + COMP_WAKE_PACE_STEP_NS);
		CHECK(r.event != COMP_WAKE_PACE_EVENT_BACKOFF);
		engaged += r.event == COMP_WAKE_PACE_EVENT_ENGAGED ? 1 : 0;
		prev = r.delay_ns;
	}
	CHECK(engaged == 1);
	CHECK(a.p.delay_ns == PERIOD / 2);
	CHECK(a.skipped_ticks() == 0);
	CHECK(a.p.backoffs == 0);
}

TEST_CASE("wake_pace_delay_is_the_idle_time_less_the_margin", "[wake_pace]")
{
	app_sim a;
	a.cost_ns = 9 * MS;
	a.frames(600);
	// Woken 1 ms after a tick: 15.667 ms to the next, less 9 ms cost, less 3 ms.
	CHECK(a.p.delay_ns == PERIOD - 1 * MS - 9 * MS - COMP_WAKE_PACE_MARGIN_NS);
	CHECK(a.skipped_ticks() == 0);
	CHECK(a.p.backoffs == 0);
}

TEST_CASE("wake_pace_no_idle_time_no_delay", "[wake_pace]")
{
	app_sim a;
	a.cost_ns = 13 * MS;
	a.frames(600);
	CHECK(a.p.delay_ns == 0);
	CHECK(a.r.why == COMP_WAKE_PACE_NO_IDLE);
	CHECK(a.p.backoffs == 0);
}

TEST_CASE("wake_pace_margin_follows_the_spread", "[wake_pace]")
{
	app_sim a;
	uint32_t i = 0;
	for (; i < 1000; i++) {
		a.cost_ns = i % 8 == 0 ? 8 * MS : 3 * MS;
		a.frame();
	}
	// p50 = 3 ms, p95 = 8 ms: the margin is 5 ms.
	CHECK(a.p.p50_ns == 3 * MS);
	CHECK(a.p.p95_ns == 8 * MS);
	CHECK(a.p.delay_ns == PERIOD - 1 * MS - 8 * MS - 5 * MS);
	CHECK(a.skipped_ticks() == 0);
}

TEST_CASE("wake_pace_max_caps_the_delay", "[wake_pace]")
{
	app_sim a(4 * MS);
	a.frames(SETTLED);
	CHECK(a.p.delay_ns == 4 * MS);
}

TEST_CASE("wake_pace_shrinks_at_once", "[wake_pace]")
{
	app_sim a;
	a.frames(SETTLED);
	REQUIRE(a.p.delay_ns == PERIOD / 2);
	// Four slow frames in 64 are the p95. None of them misses its tick.
	a.cost_ns = 5 * MS;
	a.frames(5);
	CHECK(a.p.delay_ns < PERIOD / 2);
	CHECK(a.p.delay_ns == PERIOD - 1 * MS - 5 * MS - COMP_WAKE_PACE_MARGIN_NS);
	CHECK(a.p.backoffs == 0);
}

TEST_CASE("wake_pace_every_miss_backs_off", "[wake_pace]")
{
	using W = comp_wake_pace_weave;
	const struct
	{
		comp_wake_pace_why why;
		std::function<void(W &)> edit;
	} cases[] = {
	    {COMP_WAKE_PACE_MISS_UNPRESENTED, [](W &w) { w.presented = false; }},
	    {COMP_WAKE_PACE_MISS_UNPRESENTED, [](W &w) { w.woven = w.presented = false; }},
	    {COMP_WAKE_PACE_MISS_NOT_LANDED, [](W &w) { w.pick = COMP_WAKE_PACE_PICK_NOT_LANDED; }},
	    {COMP_WAKE_PACE_MISS_HELD, [](W &w) { w.pick = COMP_WAKE_PACE_PICK_HELD; }},
	    {COMP_WAKE_PACE_MISS_LATE, [](W &w) { w.ready_ns = w.weave_ns + 1; }},
	    {COMP_WAKE_PACE_MISS_LATE, [](W &w) { w.ready_ns = 0; }},
	    {COMP_WAKE_PACE_MISS_SLIPPED, [](W &w) { w.weave_ns += PERIOD * 6 / 10; }},
	    {COMP_WAKE_PACE_MISS_WRONG_SLOT, [](W &w) { w.slot_late = true; }},
	};
	for (const auto &c : cases) {
		app_sim a;
		a.frames(SETTLED);
		REQUIRE(a.p.delay_ns > 0);
		const auto r = a.frame_with(c.edit);
		INFO(comp_wake_pace_why_str(c.why));
		CHECK(r.event == COMP_WAKE_PACE_EVENT_BACKOFF);
		CHECK(r.why == c.why);
		CHECK(r.delay_ns == 0);
		CHECK(a.p.hold == COMP_WAKE_PACE_HOLD_FIRST);
		CHECK(a.p.backoffs == 1);
	}
}

TEST_CASE("wake_pace_hold_doubles_and_is_forgiven", "[wake_pace]")
{
	app_sim a;
	a.frames(SETTLED);
	for (uint32_t want : {120u, 240u, 480u, 960u, 960u}) {
		a.frames(10); // past COMP_WAKE_PACE_BLAME_NS
		const auto r = a.frame_with([](comp_wake_pace_weave &w) { w.slot_late = true; });
		REQUIRE(r.event == COMP_WAKE_PACE_EVENT_BACKOFF);
		uint32_t held = 1;
		while (a.frame().delay_ns == 0) {
			held++;
			REQUIRE(held < 2000);
		}
		CHECK(held == want);
	}
	CHECK(a.p.backoffs == 5);
	a.frames(COMP_WAKE_PACE_FORGIVE);
	(void)a.frame_with([](comp_wake_pace_weave &w) { w.slot_late = true; });
	CHECK(a.p.hold == COMP_WAKE_PACE_HOLD_FIRST);
}

TEST_CASE("wake_pace_a_miss_without_a_delay_is_not_a_backoff", "[wake_pace]")
{
	app_sim a;
	a.frames(10);
	const auto r = a.frame_with([](comp_wake_pace_weave &w) { w.slot_late = true; });
	CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
	CHECK(a.p.backoffs == 0);
	CHECK(a.p.hold == COMP_WAKE_PACE_HOLD_FIRST);
	CHECK(a.p.hold_len == COMP_WAKE_PACE_HOLD_FIRST);
}

TEST_CASE("wake_pace_a_miss_with_a_negligible_delay_is_not_a_backoff", "[wake_pace]")
{
	app_sim a(330 * US);
	a.frames(SETTLED);
	REQUIRE(a.p.delay_ns == 330 * US);
	for (uint32_t i = 0; i < 3; i++) {
		// One hitch: this weave 1.6 periods after the last.
		const auto r = a.frame_with([](comp_wake_pace_weave &w) { w.weave_ns += PERIOD * 6 / 10; });
		CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
		CHECK(r.delay_ns == 0);
		CHECK(a.p.last_miss == COMP_WAKE_PACE_MISS_SLIPPED);
		CHECK(a.p.hold == COMP_WAKE_PACE_HOLD_FIRST);
		CHECK(a.p.hold_len == COMP_WAKE_PACE_HOLD_FIRST);
		CHECK(a.p.backoffs == 0);
		a.frames(COMP_WAKE_PACE_HOLD_FIRST + 10);
		REQUIRE(a.p.delay_ns == 330 * US);
	}
}

TEST_CASE("wake_pace_the_cost_does_not_hold_the_delay", "[wake_pace]")
{
	app_sim a;
	a.cost_ns = 5 * MS;
	a.frames(COMP_WAKE_PACE_SAMPLES);
	REQUIRE(a.p.delay_ns == 0);
	REQUIRE(a.p.p95_ns == 5 * MS);
	for (uint32_t i = 0; i < 600; i++) {
		a.frame();
		REQUIRE(a.p.p50_ns == 5 * MS);
		REQUIRE(a.p.p95_ns == 5 * MS);
	}
	CHECK(a.p.delay_ns == PERIOD - 1 * MS - 5 * MS - COMP_WAKE_PACE_MARGIN_NS);
	// The idle time left is the margin, and every weave is on its predicted tick.
	CHECK(comp_wake_pace_ring_pct(&a.p.slack, 50) == (int64_t)COMP_WAKE_PACE_MARGIN_NS);
	CHECK(comp_wake_pace_ring_pct(&a.p.slack, 5) == (int64_t)COMP_WAKE_PACE_MARGIN_NS);
	CHECK(a.p.tick_err.n == COMP_WAKE_PACE_SAMPLES);
	CHECK(comp_wake_pace_ring_pct(&a.p.tick_err, 95) == 0);
}

TEST_CASE("wake_pace_a_frame_the_pick_wove_is_no_miss", "[wake_pace]")
{
	using W = comp_wake_pace_weave;
	app_sim a;
	a.frames(SETTLED);
	REQUIRE(a.p.delay_ns > 0);

	// Landed 1.5 ms into the pick's own wait after the tick.
	auto r = a.frame_with([](W &w) {
		w.pick = COMP_WAKE_PACE_PICK_WOVEN;
		w.ready_ns = w.weave_ns + 1500 * US;
	});
	CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
	CHECK(r.delay_ns > 0);
	CHECK(comp_wake_pace_ring_pct(&a.p.slack, 1) == -(int64_t)(1500 * US));

	// Its landing was not timed: no verdict from that, and no cost.
	const uint64_t p95 = a.p.p95_ns;
	r = a.frame_with([](W &w) {
		w.pick = COMP_WAKE_PACE_PICK_WOVEN;
		w.ready_ns = 0;
	});
	CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
	CHECK(a.p.p95_ns == p95);

	// The glass still decides.
	a.frames(SETTLED);
	r = a.frame_with([](W &w) {
		w.pick = COMP_WAKE_PACE_PICK_WOVEN;
		w.slot_late = true;
	});
	CHECK(r.event == COMP_WAKE_PACE_EVENT_BACKOFF);
	CHECK(r.why == COMP_WAKE_PACE_MISS_WRONG_SLOT);
}

TEST_CASE("wake_pace_a_wait_that_did_not_block_is_no_miss", "[wake_pace]")
{
	using W = comp_wake_pace_weave;
	// Through at once: 3 ms after its tick (the frame came late), or 3 ms before
	// it (the token was there already).
	for (int64_t off : {(int64_t)(3 * MS), -(int64_t)(3 * MS)}) {
		app_sim a;
		a.frames(SETTLED);
		REQUIRE(a.p.delay_ns == PERIOD / 2);
		const uint64_t want_tick = a.last_tick + PERIOD;
		a.edit = [off](W &w) {
			w.weave_ns = (uint64_t)((int64_t)w.weave_ns + off);
			w.arrive_ns = w.ready_ns = w.weave_ns;
			w.blocked_ns = 0;
		};
		a.frame();
		a.edit = nullptr;
		a.now += off > 0 ? (uint64_t)off : 0;
		CHECK(a.p.miss == COMP_WAKE_PACE_OK);
		CHECK(a.p.tick_ns == want_tick); // counted on the grid
		const auto r = a.frame();
		CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
		CHECK(r.delay_ns > 0);
		CHECK(a.p.hold == 0);
		CHECK(a.p.backoffs == 0);
	}

	// But a grid nothing confirms any more is given up.
	app_sim a;
	a.frames(SETTLED);
	a.edit = [](W &w) { w.blocked_ns = 0; };
	a.frames(COMP_WAKE_PACE_UNBLOCKED_MAX + 2);
	CHECK(a.r.delay_ns == 0);
	CHECK(a.r.why == COMP_WAKE_PACE_NO_TICK);
	CHECK(a.p.backoffs == 0);
}

TEST_CASE("wake_pace_a_refresh_lost_without_the_delay_too", "[wake_pace]")
{
	using W = comp_wake_pace_weave;
	app_sim a;
	a.frames(SETTLED);
	REQUIRE(a.p.delay_ns == PERIOD / 2);
	const uint64_t tick = a.last_tick + PERIOD;

	// 9 ms late, 8.3 ms of it at most the delay's.
	auto r = a.frame_with([tick](W &w) {
		w.arrive_ns = w.ready_ns = tick + 9 * MS;
		w.weave_ns = tick + PERIOD;
	});
	CHECK(a.p.last_miss == COMP_WAKE_PACE_MISS_SLIPPED);
	CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
	CHECK(r.delay_ns == 0);
	CHECK(a.p.backoffs == 0);

	// 4 ms late: the delay did it.
	app_sim b;
	b.frames(SETTLED);
	const uint64_t tick_b = b.last_tick + PERIOD;
	r = b.frame_with([tick_b](W &w) {
		w.arrive_ns = w.ready_ns = tick_b + 4 * MS;
		w.weave_ns = tick_b + PERIOD;
	});
	CHECK(r.event == COMP_WAKE_PACE_EVENT_BACKOFF);
	CHECK(r.why == COMP_WAKE_PACE_MISS_SLIPPED);
	CHECK(b.p.miss_delay_ns == PERIOD / 2);
}

TEST_CASE("wake_pace_time_behind_the_hub_is_not_cost", "[wake_pace]")
{
	// The app needs 1 ms of CPU, then 1 ms of GPU, which starts only once the
	// GPU is done with the last weave, 5 ms after its tick.
	app_sim a;
	a.cost_ns = 2 * MS;
	uint64_t last_tick = 0;
	a.edit = [&](comp_wake_pace_weave &w) {
		w.pick = COMP_WAKE_PACE_PICK_WOVEN;
		w.arrive_ns = w.ready_ns - 1 * MS;
		w.busy_ns = last_tick != 0 ? last_tick + 5 * MS : 0;
		w.ready_ns = std::max(w.arrive_ns, w.busy_ns) + 1 * MS;
		w.blocked_ns = w.weave_ns - w.arrive_ns;
		last_tick = w.weave_ns;
	};
	a.frames(COMP_WAKE_PACE_SAMPLES);
	REQUIRE(a.p.delay_ns == 0);
	CHECK(comp_wake_pace_ring_pct(&a.p.behind, 50) == (int64_t)(3 * MS));
	for (uint32_t i = 0; i < 200; i++) {
		a.frame();
		REQUIRE(a.p.p50_ns == 2 * MS);
		REQUIRE(a.p.p95_ns == 2 * MS);
	}
	CHECK(a.p.delay_ns == PERIOD / 2);
	CHECK(comp_wake_pace_ring_pct(&a.p.behind, 50) == 0);
	CHECK(a.p.backoffs == 0);

	// Ready before that weave was over: it did not wait for it.
	a.edit = [](comp_wake_pace_weave &w) { w.busy_ns = w.ready_ns + 1 * MS; };
	a.frames(COMP_WAKE_PACE_SAMPLES);
	CHECK(a.p.p50_ns == 2 * MS);
}

TEST_CASE("wake_pace_refusals", "[wake_pace]")
{
	using W = comp_wake_pace_weave;
	const struct
	{
		comp_wake_pace_why why;
		std::function<void(app_sim &)> setup;
	} cases[] = {
	    {COMP_WAKE_PACE_NO_PACER, [](app_sim &a) { a.timed = false; }},
	    {COMP_WAKE_PACE_NOT_LOCATED, [](app_sim &a) { a.locates = false; }},
	    {COMP_WAKE_PACE_APP_PACED, [](app_sim &a) { a.app_paced = true; }},
	    {COMP_WAKE_PACE_QUEUE_DEPTH, [](app_sim &a) { a.edit = [](W &w) { w.queue_depth = 2; }; }},
	    {COMP_WAKE_PACE_REPAINTS,
	     [](app_sim &a) { a.edit = [](W &w) { w.last_repaint_ns = w.weave_ns - 5 * PERIOD; }; }},
	    {COMP_WAKE_PACE_UNSETTLED, [](app_sim &a) { a.edit = [](W &w) { w.unsettled = true; }; }},
	    {COMP_WAKE_PACE_UNSETTLED,
	     [](app_sim &a) { a.edit = [](W &w) { w.pick = COMP_WAKE_PACE_PICK_UNSETTLED; }; }},
	    {COMP_WAKE_PACE_NO_TICK, [](app_sim &a) { a.edit = [](W &w) { w.period_ns = 0; }; }},
	};
	for (const auto &c : cases) {
		INFO(comp_wake_pace_why_str(c.why));

		// From the start: never a delay, said once.
		app_sim never;
		c.setup(never);
		uint32_t told = 0;
		for (uint32_t i = 0; i < 2000; i++) {
			const auto r = never.frame();
			REQUIRE(r.delay_ns == 0);
			told += r.event == COMP_WAKE_PACE_EVENT_REFUSED ? 1 : 0;
		}
		CHECK(never.r.why == c.why);
		CHECK(told == 1);
		CHECK(never.p.backoffs == 0);

		// While engaged: 0 at the next wake, and no penalty.
		app_sim later;
		later.frames(SETTLED);
		REQUIRE(later.p.delay_ns > 0);
		c.setup(later);
		later.frames(2);
		CHECK(later.r.delay_ns == 0);
		CHECK(later.r.why == c.why);
		CHECK(later.p.backoffs == 0);
		CHECK(later.p.hold == 0);
	}
}

TEST_CASE("wake_pace_below_refresh", "[wake_pace]")
{
	app_sim a;
	a.cost_ns = 20 * MS; // every second tick
	a.frames(1000);
	CHECK(a.p.delay_ns == 0);
	CHECK(a.r.why == COMP_WAKE_PACE_BELOW_REFRESH);
	CHECK(a.p.backoffs == 0);
}

TEST_CASE("wake_pace_two_frames_in_flight", "[wake_pace]")
{
	app_sim a;
	a.frames(SETTLED);
	REQUIRE(a.p.delay_ns > 0);
	// Woken for two frames before the first one ends.
	comp_wake_pace_woke(&a.p, 1000, a.now);
	comp_wake_pace_locate(&a.p);
	const auto r = comp_wake_pace_decide(&a.p, a.now, false);
	CHECK(r.delay_ns == 0);
	CHECK(r.why == COMP_WAKE_PACE_IN_FLIGHT);
	CHECK(r.event == COMP_WAKE_PACE_EVENT_NONE);
}

TEST_CASE("wake_pace_a_locate_before_the_wake_does_not_count", "[wake_pace]")
{
	comp_wake_pace p;
	comp_wake_pace_init(&p, 0);
	comp_wake_pace_locate(&p);
	comp_wake_pace_woke(&p, 1, 1000);
	comp_wake_pace_commit(&p, 1, nullptr);
	CHECK_FALSE(p.ended_located);

	comp_wake_pace_woke(&p, 2, 2000);
	comp_wake_pace_locate(&p);
	comp_wake_pace_commit(&p, 2, nullptr);
	CHECK(p.ended_located);
}

TEST_CASE("wake_pace_a_stale_tick_is_no_tick", "[wake_pace]")
{
	app_sim a;
	a.frames(SETTLED);
	a.now += 3 * PERIOD; // the app paused outside the frame loop
	const auto r = a.frame();
	CHECK(r.delay_ns == 0);
	CHECK(r.why == COMP_WAKE_PACE_NO_TICK);
}

TEST_CASE("wake_pace_an_app_that_gets_slower_stops_missing", "[wake_pace]")
{
	app_sim a;
	a.frames(SETTLED);
	REQUIRE(a.p.delay_ns == PERIOD / 2);
	a.cost_ns = 11 * MS; // fits the period, not with the delay
	a.frames(1000);
	CHECK(a.p.backoffs == 1);
	CHECK(a.skipped_ticks() == 1);
	CHECK(a.p.delay_ns == PERIOD - 1 * MS - 11 * MS - COMP_WAKE_PACE_MARGIN_NS);
}

TEST_CASE("wake_pace_stamp", "[wake_pace]")
{
	comp_wake_pace_stamp s{};
	comp_wake_pace_weave w{};

	// A repaint's present between two app frames counts for neither.
	comp_wake_pace_stamp_repaint(&s, 50);
	comp_wake_pace_stamp_present(&s);
	comp_wake_pace_stamp_take(&s, &w);
	CHECK_FALSE(w.woven);
	CHECK_FALSE(w.presented);
	CHECK(w.last_repaint_ns == 50);

	comp_wake_pace_stamp_begin(&s, 100);
	comp_wake_pace_stamp_end(&s, 400);
	comp_wake_pace_stamp_present(&s);
	comp_wake_pace_stamp_take(&s, &w);
	CHECK(w.woven);
	CHECK(w.presented);
	CHECK(w.ready_ns == 100);
	CHECK(w.weave_ns == 400);
	CHECK(w.blocked_ns == 300);

	// The next frame never reached its weave wait.
	comp_wake_pace_stamp_take(&s, &w);
	CHECK_FALSE(w.woven);
	CHECK_FALSE(w.presented);
}

TEST_CASE("wake_pace_pick_from_the_late_pick", "[wake_pace]")
{
	comp_late_pick_frame f{};
	comp_late_pick_result r{};
	f.frame_seq = f.submitted_seq = 1000;
	f.pre_seq = 999;

	f.late_seq = 1000;
	r.use_late = true;
	r.evidence = COMP_LATE_PICK_HIT;
	CHECK(comp_wake_pace_pick_from(&f, &r) == COMP_WAKE_PACE_PICK_WOVEN);

	// Landed before the wait already.
	f.pre_seq = 1000;
	f.late_seq = 0;
	r.use_late = false;
	CHECK(comp_wake_pace_pick_from(&f, &r) == COMP_WAKE_PACE_PICK_WOVEN);
	f.pre_seq = 999;
	f.late_seq = 1000;

	r.use_late = false;
	CHECK(comp_wake_pace_pick_from(&f, &r) == COMP_WAKE_PACE_PICK_HELD);

	f.late_seq = 0;
	r.evidence = COMP_LATE_PICK_MISS;
	CHECK(comp_wake_pace_pick_from(&f, &r) == COMP_WAKE_PACE_PICK_NOT_LANDED);

	r.evidence = COMP_LATE_PICK_NO_EVIDENCE;
	f.submitted_seq = 999; // the bridge did not take the frame
	CHECK(comp_wake_pace_pick_from(&f, &r) == COMP_WAKE_PACE_PICK_NOT_LANDED);

	f.submitted_seq = 1000;
	f.resizing = true;
	CHECK(comp_wake_pace_pick_from(&f, &r) == COMP_WAKE_PACE_PICK_UNSETTLED);
}


/*
 *
 * A weave on a thread of its own: its tick is known for every frame.
 *
 */

namespace {

/*!
 * As @ref app_sim, but the weave ticks whether the frame is there or not, and a
 * frame that missed its tick is reported with that tick and not held.
 */
struct service_sim
{
	comp_wake_pace p{};
	uint64_t cost_ns = 2 * MS;
	uint64_t now = 1000 * PERIOD + 200 * US;
	uint64_t last_tick = 1000 * PERIOD; //!< of the last frame
	uint64_t tick_late_ns = 0;          //!< how late the thread notes the next one
	uint32_t skip = 0;                  //!< ticks it misses before that
	int64_t id = 0;
	uint32_t late = 0;
	comp_wake_pace_result r{};

	service_sim()
	{
		comp_wake_pace_init(&p, 0);
	}

	comp_wake_pace_result
	frame()
	{
		r = comp_wake_pace_decide(&p, now, false);
		now += r.delay_ns;
		comp_wake_pace_woke(&p, ++id, now);
		comp_wake_pace_locate(&p);
		now += cost_ns;

		const uint64_t due = last_tick + PERIOD * (1 + skip);
		comp_wake_pace_weave w{};
		w.woven = w.presented = w.tick_known = true;
		w.ready_ns = w.arrive_ns = now;
		w.period_ns = PERIOD;
		w.queue_depth = 1;
		if (now <= due + tick_late_ns) {
			w.weave_ns = due + tick_late_ns;
			w.blocked_ns = w.weave_ns - now;
			now = w.weave_ns + 200 * US;
			last_tick = due;
		} else {
			w.weave_ns = now / PERIOD * PERIOD;
			last_tick = w.weave_ns;
			late++;
		}
		comp_wake_pace_commit(&p, id, &w);
		return r;
	}

	void
	frames(uint32_t n)
	{
		for (uint32_t i = 0; i < n; i++) {
			frame();
		}
	}
};

} // namespace

TEST_CASE("wake_pace_known_tick_a_light_app_is_delayed_and_loses_no_refresh", "[wake_pace]")
{
	service_sim a;
	a.frames(SETTLED);
	CHECK(a.r.delay_ns == PERIOD / 2);
	CHECK(a.late == 0);

	// Suddenly heavier: that costs one refresh, once. Then the delay fits the new
	// cost with its margin and loses none.
	a.cost_ns = 9 * MS;
	a.frames(300);
	CHECK(a.late == 1);
	CHECK(a.p.backoffs == 1);
	CHECK(a.r.delay_ns > 3 * MS);
	CHECK(a.r.delay_ns + a.cost_ns + COMP_WAKE_PACE_MARGIN_NS <= PERIOD);
}

TEST_CASE("wake_pace_known_tick_counts_without_a_blocking_wait", "[wake_pace]")
{
	// Every frame is ready 1 ms before the tick: too short a wait to prove a tick.
	service_sim a;
	a.cost_ns = PERIOD - 1200 * US;
	a.frames(SETTLED);
	CHECK(a.late == 0);
	CHECK(a.p.tick_ns != 0);
	CHECK(a.r.why == COMP_WAKE_PACE_NO_IDLE);
}

TEST_CASE("wake_pace_known_tick_noted_late_does_not_move_the_aim", "[wake_pace]")
{
	service_sim a;
	a.frames(SETTLED);
	a.tick_late_ns = 4 * MS;
	a.frame();
	a.tick_late_ns = 0;
	CHECK(a.p.tick_ns <= a.last_tick + PERIOD / COMP_WAKE_PACE_TICK_DRIFT);
	a.frame();
	CHECK(a.p.tick_ns == a.last_tick);
	CHECK(a.p.backoffs == 0);
	CHECK(a.late == 0);

	// A grid that really moved is followed.
	a.tick_late_ns = 2 * MS;
	a.frames(20);
	CHECK(a.p.tick_ns == a.last_tick + a.tick_late_ns);
}

TEST_CASE("wake_pace_known_tick_a_hiccup_of_the_weave_is_no_miss", "[wake_pace]")
{
	service_sim a;
	a.frames(SETTLED);
	a.skip = 1;
	a.frame();
	a.skip = 0;
	a.frame();
	CHECK(a.p.backoffs == 0);
	CHECK(a.p.hold == 0);
	CHECK(a.r.delay_ns > 0);
}

TEST_CASE("wake_pace_known_tick_missed_because_of_the_delay_backs_off", "[wake_pace]")
{
	service_sim a;
	a.frames(SETTLED);
	const uint64_t delay = a.r.delay_ns;
	a.cost_ns = PERIOD - delay / 2; // in time, had it been woken at once
	a.frame();
	CHECK(a.late == 1);
	CHECK(a.p.miss == COMP_WAKE_PACE_MISS_LATE);
	a.cost_ns = 2 * MS;
	CHECK(a.frame().event == COMP_WAKE_PACE_EVENT_BACKOFF);
	CHECK(a.p.miss_slack_ns < 0);
	CHECK(a.r.delay_ns == 0);
}

TEST_CASE("wake_pace_known_tick_missed_anyway_is_excused", "[wake_pace]")
{
	service_sim a;
	a.frames(SETTLED);
	a.cost_ns = PERIOD + 3 * MS; // late without the delay as well
	a.frame();
	CHECK(a.late == 1);
	a.cost_ns = 2 * MS;
	a.frame();
	CHECK(a.p.backoffs == 0);
	CHECK(a.r.delay_ns == 0); // it still steps aside for a while
	CHECK(a.p.hold == COMP_WAKE_PACE_HOLD_FIRST);
	CHECK(a.p.hold_len == COMP_WAKE_PACE_HOLD_FIRST);
}
