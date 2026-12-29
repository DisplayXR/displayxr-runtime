// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for releasing a client's commit on the weave's tick.
 */

#include "catch_amalgamated.hpp"

#include "util/comp_commit_anchor.h"

namespace {

constexpr uint64_t US = 1000;
constexpr uint64_t MS = 1000 * US;
constexpr uint64_t PERIOD = 16667 * US;

//! A weave thread that ticks every period, and one client that costs @ref cost_ns per frame.
struct client_sim
{
	comp_commit_anchor a{};
	uint64_t tick_at = 1000 * MS;
	uint64_t now = 1003 * MS; // some phase that is not the tick's
	uint64_t cost_ns = 2 * MS;

	void
	run_ticks_until(uint64_t t)
	{
		for (; tick_at <= t; tick_at += PERIOD) {
			comp_commit_anchor_tick(&a, tick_at);
		}
	}

	comp_commit_anchor_verdict
	frame()
	{
		now += cost_ns;
		run_ticks_until(now);
		const auto v = comp_commit_anchor_arrive(&a, now, PERIOD);
		if (v == COMP_COMMIT_ANCHOR_WAIT || v == COMP_COMMIT_ANCHOR_JOIN) {
			REQUIRE(!comp_commit_anchor_ticked(&a));
			now = tick_at;
			run_ticks_until(now);
			REQUIRE(comp_commit_anchor_release(&a));
		}
		return v;
	}
};

} // namespace

TEST_CASE("commit_anchor_a_light_client_is_released_on_every_tick", "[commit_anchor]")
{
	client_sim c;
	CHECK(c.frame() == COMP_COMMIT_ANCHOR_JOIN);
	const uint64_t first = c.a.ticks;
	for (uint32_t i = 1; i <= 100; i++) {
		REQUIRE(c.frame() == COMP_COMMIT_ANCHOR_WAIT);
		REQUIRE(c.now == c.a.tick_ns); // whatever phase it started at
		REQUIRE(c.a.ticks == first + i);
	}
}

TEST_CASE("commit_anchor_one_late_frame_is_not_held_and_the_next_is_in_step", "[commit_anchor]")
{
	client_sim c;
	c.frame();
	c.frame();
	c.cost_ns = PERIOD + 1 * MS;
	const uint64_t before = c.now;
	CHECK(c.frame() == COMP_COMMIT_ANCHOR_LATE);
	CHECK(c.now == before + c.cost_ns); // not held
	c.cost_ns = 2 * MS;
	CHECK(c.frame() == COMP_COMMIT_ANCHOR_WAIT);
	CHECK(c.now == c.a.tick_ns);
}

TEST_CASE("commit_anchor_a_client_slower_than_the_panel_keeps_its_rate", "[commit_anchor]")
{
	client_sim c;
	c.frame();
	c.cost_ns = PERIOD + 2 * MS;
	const uint64_t start = c.now;
	for (uint32_t i = 0; i < 100; i++) {
		c.frame();
	}
	// Held now and then, where its frame lands just before a tick; never to half rate.
	CHECK(c.now - start < 100 * (c.cost_ns + 2 * MS));
}

TEST_CASE("commit_anchor_without_ticks_it_steps_aside", "[commit_anchor]")
{
	comp_commit_anchor a{};
	CHECK(comp_commit_anchor_arrive(&a, 5 * MS, PERIOD) == COMP_COMMIT_ANCHOR_IDLE); // never woven

	comp_commit_anchor_tick(&a, 100 * MS);
	CHECK(comp_commit_anchor_arrive(&a, 101 * MS, 0) == COMP_COMMIT_ANCHOR_IDLE); // no period
	CHECK(comp_commit_anchor_arrive(&a, 101 * MS, PERIOD) == COMP_COMMIT_ANCHOR_JOIN);

	// The window was hidden or lost the panel during the wait.
	CHECK(!comp_commit_anchor_release(&a));
	CHECK(comp_commit_anchor_arrive(&a, 200 * MS, PERIOD) == COMP_COMMIT_ANCHOR_IDLE);

	// Woven again: the ticks it missed meanwhile are not held against it.
	comp_commit_anchor_tick(&a, 300 * MS);
	CHECK(comp_commit_anchor_arrive(&a, 301 * MS, PERIOD) == COMP_COMMIT_ANCHOR_JOIN);
	comp_commit_anchor_tick(&a, 316 * MS);
	CHECK(comp_commit_anchor_release(&a));

	// Paced some other way in between.
	comp_commit_anchor_leave(&a);
	comp_commit_anchor_tick(&a, 333 * MS);
	CHECK(comp_commit_anchor_arrive(&a, 334 * MS, PERIOD) == COMP_COMMIT_ANCHOR_JOIN);
}

TEST_CASE("commit_anchor_the_lag_follows_a_change_that_lasts", "[commit_anchor]")
{
	comp_commit_anchor a{};
	for (uint32_t i = 0; i < COMP_COMMIT_ANCHOR_LAG_RUN; i++) {
		CHECK(a.lag == 0);
		comp_commit_anchor_weave(&a, 0, 1);
	}
	CHECK(a.lag == 1);
	// One late copy now and then does not move it.
	for (uint32_t i = 0; i < 50; i++) {
		comp_commit_anchor_weave(&a, 0, i % 4 == 0 ? 2 : 1);
	}
	CHECK(a.lag == 1);
}

TEST_CASE("commit_anchor_it_knows_the_weave_that_will_show_a_frame", "[commit_anchor]")
{
	comp_commit_anchor a{};
	comp_commit_anchor_tick(&a, 100 * MS);
	comp_commit_anchor_weave(&a, 101 * MS, 0);
	CHECK(comp_commit_anchor_weave_for(&a, 105 * MS, PERIOD) == 0); // not in step yet

	comp_commit_anchor_arrive(&a, 102 * MS, PERIOD);
	comp_commit_anchor_tick(&a, 100 * MS + PERIOD);
	REQUIRE(comp_commit_anchor_release(&a));
	const uint64_t tick = a.tick_ns;

	// Ready before the next tick, at it, and after it.
	CHECK(comp_commit_anchor_weave_for(&a, tick + 5 * MS, PERIOD) == tick + PERIOD + 1 * MS);
	CHECK(comp_commit_anchor_weave_for(&a, tick + PERIOD, PERIOD) == tick + PERIOD + 1 * MS);
	CHECK(comp_commit_anchor_weave_for(&a, tick + PERIOD + 1, PERIOD) == tick + 2 * PERIOD + 1 * MS);
	CHECK(comp_commit_anchor_weave_for(&a, tick, PERIOD) == tick + PERIOD + 1 * MS);

	a.lag = 1; // woven a tick after it was taken
	CHECK(comp_commit_anchor_weave_for(&a, tick + 5 * MS, PERIOD) == tick + 2 * PERIOD + 1 * MS);

	// The ticks stopped long ago.
	CHECK(comp_commit_anchor_weave_for(&a, tick + 20 * PERIOD, PERIOD) == 0);
}
