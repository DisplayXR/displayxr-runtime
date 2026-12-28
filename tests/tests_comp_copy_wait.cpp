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

//! App frames @p dt apart.
static void
frames(comp_copy_wait &w, uint32_t n, uint64_t dt = P60)
{
	for (uint32_t i = 0; i < n; i++) {
		comp_copy_wait_frame(&w, w.last_ns + dt, P60);
	}
}

//! A wait policy that has seen an app hold 60 Hz without slips.
static comp_copy_wait
settled(uint32_t cap_us = 2000)
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, cap_us);
	w.last_ns = 1;
	frames(w, 100);
	for (int i = 0; i < 100; i++) {
		comp_copy_wait_shown_other(&w, false);
	}
	return w;
}

struct lcg
{
	uint32_t s = 12345;
	bool
	hit(uint32_t per_mille)
	{
		s = s * 1664525u + 1013904223u;
		return (s >> 12) % 1000 < per_mille;
	}
};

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
	comp_copy_wait w = settled();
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

	w = settled(0);
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_OFF);
}

TEST_CASE("copy wait: a copy that is always too late is waited for less and less")
{
	comp_copy_wait w = settled();
	uint32_t waits = 0;
	for (uint32_t i = 0; i < 36000; i++) {
		frames(w, 1);
		comp_copy_wait_verdict v;
		if (comp_copy_wait_budget(&w, 10 * MS, P60, &v) > 0) {
			waits++;
			comp_copy_wait_done(&w, false, 2 * MS);
		}
	}
	CHECK(waits < 50); // of 36000 frames
	CHECK(w.expiry_hold == COMP_COPY_WAIT_EXPIRY_MAX);

	// One that pays off makes the next expiry cheap again.
	comp_copy_wait_done(&w, true, MS);
	frames(w, COMP_COPY_WAIT_EXPIRY_MAX);
	comp_copy_wait_done(&w, false, 2 * MS);
	frames(w, COMP_COPY_WAIT_EXPIRY_FIRST - 1);
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_HELD);
	frames(w, 1);
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO);
}

TEST_CASE("copy wait: slips no more frequent than the baseline never stop it")
{
	for (const uint32_t base : {0u, 50u, 600u}) { // per mille
		comp_copy_wait w;
		comp_copy_wait_init(&w, 2000);
		lcg r;
		uint32_t stops = 0;
		for (int i = 0; i < 100000; i++) {
			if (i % 10 == 9) {
				stops += comp_copy_wait_shown(&w, r.hit(base)) ? 1 : 0;
				w.stopped = false;
			} else {
				comp_copy_wait_shown_other(&w, r.hit(base));
			}
		}
		CAPTURE(base, stops);
		CHECK(stops == 0);
	}
}

TEST_CASE("copy wait: slips well above the baseline stop it")
{
	struct
	{
		uint32_t base, waited; // per mille
		uint32_t within;       // waits
	} const cases[] = {{0, 300, 64}, {50, 400, 64}, {600, 1000, 64}};
	for (const auto &c : cases) {
		comp_copy_wait w;
		comp_copy_wait_init(&w, 2000);
		lcg r;
		for (int i = 0; i < 500; i++) {
			comp_copy_wait_shown_other(&w, r.hit(c.base));
		}
		uint32_t n = 0;
		bool stopped = false;
		while (!stopped && n < 1000) {
			n++;
			stopped = comp_copy_wait_shown(&w, r.hit(c.waited));
			for (int i = 0; i < 9; i++) {
				comp_copy_wait_shown_other(&w, r.hit(c.base));
			}
		}
		CAPTURE(c.base, c.waited, n);
		CHECK(stopped);
		CHECK(n >= COMP_COPY_WAIT_JUDGE_MIN);
		CHECK(n <= c.within);
	}
}

TEST_CASE("copy wait: an app at 48 of 60 fps is not stopped by its own late flips")
{
	// The measured case: 63 % of the frames that did not wait slipped, 6 of 32 that did.
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	lcg r;
	for (int i = 0; i < 1445; i++) {
		comp_copy_wait_shown_other(&w, r.hit(632));
		if (i % 45 == 44) {
			CHECK_FALSE(comp_copy_wait_shown(&w, (i / 45) % 5 == 0));
		}
	}
}

TEST_CASE("copy wait: a wait is held against the baseline of its own time")
{
	// The app is slow and slips a lot, waits included; then it recovers. The old
	// waits must not be judged by the new, clean baseline.
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	lcg r;
	for (int i = 0; i < 600; i++) {
		comp_copy_wait_shown_other(&w, r.hit(600));
		if (i % 20 == 19) {
			CHECK_FALSE(comp_copy_wait_shown(&w, r.hit(600)));
		}
	}
	for (int i = 0; i < 1000; i++) {
		comp_copy_wait_shown_other(&w, false);
	}
	CHECK(w.base < 65536 / 50);
	CHECK_FALSE(comp_copy_wait_shown(&w, false));
	CHECK_FALSE(comp_copy_wait_shown(&w, true));
}

TEST_CASE("copy wait: without a baseline nothing is judged")
{
	comp_copy_wait w;
	comp_copy_wait_init(&w, 2000);
	for (int i = 0; i < 1000; i++) {
		REQUIRE_FALSE(comp_copy_wait_shown(&w, true));
	}
	CHECK(w.judged == 0);
}

TEST_CASE("copy wait: each stop is longer, and a long good stretch forgives")
{
	comp_copy_wait w = settled();
	auto slip_until_stop = [&w]() {
		int n = 0;
		while (!comp_copy_wait_shown(&w, true)) {
			REQUIRE(++n < COMP_COPY_WAIT_WINDOW);
		}
	};
	for (uint32_t want = COMP_COPY_WAIT_SLIP_FIRST; want <= COMP_COPY_WAIT_SLIP_MAX; want *= 2) {
		budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO);
		slip_until_stop();
		// Late news from before the stop neither extends nor re-triggers it.
		CHECK_FALSE(comp_copy_wait_shown(&w, true));
		frames(w, want - 1);
		budget(w, 10 * MS, P60, COMP_COPY_WAIT_HELD);
		frames(w, 1);
		budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO);
	}
	CHECK(w.slip_hold == COMP_COPY_WAIT_SLIP_MAX);
	for (int i = 0; i < COMP_COPY_WAIT_FORGIVE; i++) {
		CHECK_FALSE(comp_copy_wait_shown(&w, false));
	}
	CHECK(w.slip_hold == COMP_COPY_WAIT_SLIP_FIRST);
}

TEST_CASE("copy wait: an expiry does not shorten a stop")
{
	comp_copy_wait w = settled();
	while (!comp_copy_wait_shown(&w, true)) {
	}
	comp_copy_wait_done(&w, false, 2 * MS);
	CHECK(w.hold == COMP_COPY_WAIT_SLIP_FIRST);
}

TEST_CASE("copy wait: an app below the refresh rate loses at most 1 % of its time")
{
	// Every copy is 0.8 ms late, and every wait lengthens the app's frame.
	for (const uint64_t work : {20800000ull, 33333333ull, 17900000ull}) {
		comp_copy_wait w;
		comp_copy_wait_init(&w, 2000);
		w.last_ns = 1;
		uint64_t waited = 0, extra = 0;
		for (int i = 0; i < 20000; i++) {
			frames(w, 1, work + extra);
			comp_copy_wait_verdict v;
			const uint64_t b = comp_copy_wait_budget(&w, 10 * MS, P60, &v);
			extra = b < 800000 ? b : 800000;
			if (b > 0) {
				comp_copy_wait_done(&w, b >= 800000, extra);
			}
			waited += extra;
		}
		CAPTURE(work, waited, w.last_ns);
		CHECK(waited > w.last_ns / 200); // and it does use it
		CHECK(waited <= w.last_ns / 100);
	}
}

TEST_CASE("copy wait: an app at the refresh rate is not limited, one pushed below it is")
{
	comp_copy_wait w = settled();
	for (int i = 0; i < 1000; i++) {
		frames(w, 1);
		REQUIRE(budget(w, 10 * MS, P60, COMP_COPY_WAIT_GO) == 2 * MS);
		comp_copy_wait_done(&w, true, 2 * MS);
	}
	CHECK(w.credit_ns < COMP_COPY_WAIT_MIN_NS);
	frames(w, 200, P60 + 2 * MS); // the waits now add to every frame
	w.credit_ns = 0;
	budget(w, 10 * MS, P60, COMP_COPY_WAIT_NO_CREDIT);

	// A pause is not a pace.
	comp_copy_wait p = settled();
	frames(p, 1, 1000 * MS);
	CHECK(comp_copy_wait_holds_rate(&p, P60));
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
	n.verdict = COMP_COPY_WAIT_NO_CREDIT;
	comp_copy_wait_stats_note(&st, &n);
	n.verdict = COMP_COPY_WAIT_OFF;
	comp_copy_wait_stats_note(&st, &n);
	CHECK(st.rescued == 1);
	CHECK(st.rescue_hist[2] == 1);
	CHECK(st.expired == 1);
	CHECK(st.held == 1);
	CHECK(st.no_room == 1);
	CHECK(st.no_credit == 1);
	CHECK(st.off == 1);

	CHECK(comp_copy_wait_bucket(0) == 0);
	CHECK(comp_copy_wait_bucket(250 * 1000) == 1);
	CHECK(comp_copy_wait_bucket(500 * 1000) == 2);
	CHECK(comp_copy_wait_bucket(MS) == 3);
	CHECK(comp_copy_wait_bucket(2 * MS) == 4);
}
