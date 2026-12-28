// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the bounded wait for a late cross-adapter copy (#2337).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_copy_wait.h"

static constexpr uint64_t MS = 1000 * 1000;
static constexpr uint64_t P60 = 16666667;

static uint64_t
budget(const comp_copy_wait &w, int64_t slack, uint64_t period, comp_copy_wait_verdict want)
{
	comp_copy_wait_verdict v;
	const uint64_t b = comp_copy_wait_budget(&w, slack, period, &v);
	CHECK(v == want);
	CHECK((b > 0) == (v == COMP_COPY_WAIT_GO));
	return b;
}

static void
frames(comp_copy_wait &w, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		comp_copy_wait_frame(&w);
	}
}

TEST_CASE("copy wait: the cap from the environment")
{
	CHECK(comp_copy_wait_parse_cap_us(nullptr) == 2000);
	CHECK(comp_copy_wait_parse_cap_us("") == 2000);
	CHECK(comp_copy_wait_parse_cap_us("0") == 0);
	CHECK(comp_copy_wait_parse_cap_us("750") == 750);
	CHECK(comp_copy_wait_parse_cap_us("-1") == 2000);
	CHECK(comp_copy_wait_parse_cap_us("2ms") == 2000);
	CHECK(comp_copy_wait_parse_cap_us("99999999999999999999") == COMP_COPY_WAIT_CAP_US_MAX);
}

TEST_CASE("copy wait: the budget never exceeds the cap or the slack minus its margin")
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	CHECK(comp_copy_wait_margin_ns(P60) == P60 / 4);
	CHECK(comp_copy_wait_margin_ns(P60 / 4) == 2 * MS); // 240 Hz: the floor

	CHECK(budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO) == 2 * MS);
	CHECK(budget(w, 5 * MS, P60, COMP_COPY_WAIT_GO) == 5 * MS - P60 / 4);
	budget(w, P60 / 4, P60, COMP_COPY_WAIT_NO_ROOM);
	budget(w, 0, P60, COMP_COPY_WAIT_NO_ROOM);
	budget(w, -1, P60, COMP_COPY_WAIT_NO_ROOM);
	budget(w, 10 * MS, 0, COMP_COPY_WAIT_NO_ROOM);

	for (int64_t slack = -1; slack < (int64_t)(20 * MS); slack += 50000) {
		comp_copy_wait_verdict v;
		const uint64_t b = comp_copy_wait_budget(&w, slack, P60, &v);
		REQUIRE(b <= 2 * MS);
		REQUIRE((b == 0 || b + P60 / 4 <= (uint64_t)slack));
	}

	comp_copy_wait_init(&w, 0);
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_OFF);
}

TEST_CASE("copy wait: a copy that is always too late is waited for less and less")
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	uint32_t waits = 0;
	for (uint32_t i = 0; i < 36000; i++) {
		comp_copy_wait_frame(&w);
		comp_copy_wait_verdict v;
		if (comp_copy_wait_budget(&w, 10 * MS, P60, &v) > 0) {
			waits++;
			comp_copy_wait_done(&w, false);
		}
	}
	CHECK(waits < 50); // of 36000 frames
	CHECK(w.expiry_hold == COMP_COPY_WAIT_EXPIRY_MAX);

	// One that pays off makes the next expiry cheap again.
	comp_copy_wait_done(&w, true);
	frames(w, COMP_COPY_WAIT_EXPIRY_MAX);
	comp_copy_wait_done(&w, false);
	frames(w, COMP_COPY_WAIT_EXPIRY_FIRST - 1);
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_HELD);
	frames(w, 1);
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO);
}

TEST_CASE("copy wait: missed vblanks stop it, and longer each time")
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	for (uint32_t want = COMP_COPY_WAIT_SLIP_FIRST; want <= COMP_COPY_WAIT_SLIP_MAX; want *= 2) {
		for (int i = 0; i < COMP_COPY_WAIT_SLIPS - 1; i++) {
			CHECK_FALSE(comp_copy_wait_shown(&w, true));
		}
		budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO);
		CHECK(comp_copy_wait_shown(&w, true));
		// Late news from before the stop neither extends nor re-triggers it.
		CHECK_FALSE(comp_copy_wait_shown(&w, true));
		frames(w, want - 1);
		budget(w, 10 * MS, P60, COMP_COPY_WAIT_HELD);
		frames(w, 1);
		budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO);
	}
	CHECK(w.slip_hold == COMP_COPY_WAIT_SLIP_MAX);

	// A long clean stretch forgives.
	for (int i = 0; i < COMP_COPY_WAIT_FORGIVE; i++) {
		CHECK_FALSE(comp_copy_wait_shown(&w, false));
	}
	CHECK(w.slip_hold == COMP_COPY_WAIT_SLIP_FIRST);
}

TEST_CASE("copy wait: rare missed vblanks do not stop it")
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	for (int i = 0; i < 5000; i++) {
		REQUIRE_FALSE(comp_copy_wait_shown(&w, i % 12 == 0)); // 3 in any 32
	}
}

TEST_CASE("copy wait: an expiry does not shorten a stop")
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	for (int i = 0; i < COMP_COPY_WAIT_SLIPS; i++) {
		(void)comp_copy_wait_shown(&w, true);
	}
	comp_copy_wait_done(&w, false);
	CHECK(w.hold == COMP_COPY_WAIT_SLIP_FIRST);
}

TEST_CASE("copy wait: every missing copy is counted once")
{
	comp_copy_wait_stats st{};
	comp_copy_wait_note n{};
	comp_copy_wait_stats_note(&st, &n); // nothing missing
	n.missing = true;
	n.waited_ns = 600 * 1000;
	n.rescued = true;
	comp_copy_wait_stats_note(&st, &n);
	n.rescued = false;
	comp_copy_wait_stats_note(&st, &n);
	n.verdict = COMP_COPY_WAIT_HELD;
	comp_copy_wait_stats_note(&st, &n);
	n.verdict = COMP_COPY_WAIT_NO_ROOM;
	comp_copy_wait_stats_note(&st, &n);
	n.verdict = COMP_COPY_WAIT_OFF;
	comp_copy_wait_stats_note(&st, &n);
	CHECK(st.rescued == 1);
	CHECK(st.rescue_hist[2] == 1);
	CHECK(st.expired == 1);
	CHECK(st.held == 1);
	CHECK(st.no_room == 1);
	CHECK(st.off == 1);

	CHECK(comp_copy_wait_bucket(0) == 0);
	CHECK(comp_copy_wait_bucket(250 * 1000) == 1);
	CHECK(comp_copy_wait_bucket(500 * 1000) == 2);
	CHECK(comp_copy_wait_bucket(MS) == 3);
	CHECK(comp_copy_wait_bucket(2 * MS) == 4);
}
