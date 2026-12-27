// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the after-the-wait slot pick and its judder guard (#2337).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_late_pick.h"

#include <functional>

/*!
 * The hub's app-frame loop on a cross-adapter PC, reduced to sequence numbers:
 * frame N is submitted, the pre-wait pick finds N-1, and by the end of the wait
 * N has landed or not. A copy that missed its own wait has landed by the next
 * frame's pre-wait pick.
 */
struct hub_sim
{
	comp_late_pick l{};
	uint64_t seq = 0;
	uint64_t shown = 0;
	uint32_t uneven = 0; //!< frames that did not advance the shown sequence by exactly one
	uint32_t fresh = 0;  //!< frames that showed their own content

	hub_sim()
	{
		comp_late_pick_init(&l);
	}

	comp_late_pick_event
	frame(bool lands)
	{
		seq++;
		comp_late_pick_frame f{};
		f.frame_seq = seq;
		f.submitted_seq = seq;
		f.pre_seq = seq - 1;
		f.late_seq = lands ? seq : 0;
		comp_late_pick_event ev = COMP_LATE_PICK_EVENT_NONE;
		const uint64_t now = comp_late_pick_step(&l, &f, &ev) ? f.late_seq : f.pre_seq;
		REQUIRE(now >= shown); // never backwards
		if (seq > 2 && now != shown + 1) {
			uneven++;
		}
		fresh += now == seq ? 1 : 0;
		shown = now;
		return ev;
	}

	void
	run(uint32_t n, const std::function<bool(uint32_t)> &lands)
	{
		for (uint32_t i = 0; i < n; i++) {
			(void)frame(lands(i));
		}
	}
};

TEST_CASE("late pick: a copy that always lands is shown one frame fresher, for one skipped frame")
{
	hub_sim s;
	s.run(COMP_LATE_PICK_RUN_FIRST - 1, [](uint32_t) { return true; });
	CHECK_FALSE(s.l.engaged);
	CHECK(s.fresh == 0);
	CHECK(s.frame(true) == COMP_LATE_PICK_EVENT_ENGAGED);
	CHECK(s.shown == s.seq);
	s.run(5000, [](uint32_t) { return true; });
	CHECK(s.shown == s.seq);
	CHECK(s.uneven == 1); // the engage itself
	CHECK(s.l.disengages == 0);
}

TEST_CASE("late pick: a copy that never lands leaves the pre-wait pick alone")
{
	hub_sim s;
	s.run(5000, [](uint32_t) { return false; });
	CHECK(s.l.engages == 0);
	CHECK(s.uneven == 0);
	CHECK(s.shown == s.seq - 1);
}

TEST_CASE("late pick: landing on alternate frames never engages")
{
	hub_sim s;
	s.run(5000, [](uint32_t i) { return (i & 1) != 0; });
	CHECK(s.l.engages == 0);
	CHECK(s.uneven == 0);
}

TEST_CASE("late pick: a miss repeats one frame, and only one")
{
	hub_sim s;
	s.run(COMP_LATE_PICK_RUN_FIRST + 100, [](uint32_t) { return true; });
	const uint32_t before = s.uneven;
	const uint64_t shown = s.shown;
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_DISENGAGED);
	CHECK(s.shown == shown); // the repeat
	CHECK(s.uneven == before + 1);
	// Steady one-frame age from here, although every copy lands again.
	s.run(COMP_LATE_PICK_RUN_RETRY - 1, [](uint32_t) { return true; });
	CHECK(s.uneven == before + 1);
	CHECK(s.shown == s.seq - 1);
	CHECK(s.frame(true) == COMP_LATE_PICK_EVENT_ENGAGED);
	CHECK(s.uneven == before + 2);
}

TEST_CASE("late pick: a pick that keeps failing backs off, an isolated miss does not")
{
	hub_sim s;
	auto until_engaged = [&s]() {
		uint32_t n = 0;
		while (!s.l.engaged) {
			REQUIRE(++n <= COMP_LATE_PICK_RUN_MAX);
			(void)s.frame(true);
		}
		return n;
	};
	CHECK(until_engaged() == COMP_LATE_PICK_RUN_FIRST);
	uint32_t want = COMP_LATE_PICK_RUN_RETRY;
	for (int i = 0; i < 10; i++) {
		(void)s.frame(false);
		CHECK(until_engaged() == want);
		want = want * 2 > COMP_LATE_PICK_RUN_MAX ? COMP_LATE_PICK_RUN_MAX : want * 2;
	}
	CHECK(want == COMP_LATE_PICK_RUN_MAX);

	// A long good stay forgives the history.
	s.run(COMP_LATE_PICK_STAY_GOOD, [](uint32_t) { return true; });
	(void)s.frame(false);
	CHECK(until_engaged() == COMP_LATE_PICK_RUN_RETRY);
}

TEST_CASE("late pick: a copy at the edge of the wait does not judder")
{
	// Pseudo-random misses; without the guard each one would repeat a frame
	// and skip the next.
	for (const uint32_t miss_pct : {3u, 10u, 50u}) {
		hub_sim s;
		uint32_t rng = 12345;
		uint32_t misses = 0;
		s.run(36000, [&](uint32_t) { // 10 min at 60 Hz
			rng = rng * 1664525u + 1013904223u;
			const bool lands = (rng >> 16) % 100 >= miss_pct;
			misses += lands ? 0 : 1;
			return lands;
		});
		CAPTURE(miss_pct, misses, s.uneven);
		CHECK(misses > 500);
		CHECK(s.uneven <= 30);
	}
}

TEST_CASE("late pick: frames that say nothing change nothing")
{
	comp_late_pick l;
	comp_late_pick_init(&l);

	// Not bridged: the newest copy is an older frame's.
	comp_late_pick_frame f{};
	f.frame_seq = 10;
	f.submitted_seq = 9;
	f.pre_seq = 9;
	CHECK(comp_late_pick_judge(&l, &f) == COMP_LATE_PICK_NO_EVIDENCE);

	// Taken in flight on a layout change: weavable, but not proof of a landing.
	f.submitted_seq = 10;
	f.pre_seq = 10;
	f.pre_in_flight = true;
	CHECK(comp_late_pick_judge(&l, &f) == COMP_LATE_PICK_NO_EVIDENCE);

	// Landed before the pre-wait pick: fresh already, a hit with nothing to swap.
	f.pre_in_flight = false;
	CHECK(comp_late_pick_judge(&l, &f) == COMP_LATE_PICK_HIT);
	CHECK_FALSE(comp_late_pick_step(&l, &f, nullptr));
	CHECK(l.run == 1);

	// The same frame again (a weave with no new submit) is not judged twice.
	CHECK_FALSE(comp_late_pick_step(&l, &f, nullptr));
	CHECK(l.run == 1);

	// Nothing handed over yet.
	f = {};
	CHECK(comp_late_pick_judge(&l, &f) == COMP_LATE_PICK_NO_EVIDENCE);
}

TEST_CASE("late pick: engaged, it never swaps to a slot that is not newer")
{
	comp_late_pick l;
	comp_late_pick_init(&l);
	l.engaged = true;

	comp_late_pick_frame f{};
	f.frame_seq = f.submitted_seq = f.pre_seq = 50;
	CHECK_FALSE(comp_late_pick_step(&l, &f, nullptr));

	// The frame itself was not bridged, but a newer one than the pre-wait pick landed.
	f.frame_seq = 52;
	f.submitted_seq = 51;
	f.pre_seq = 50;
	f.late_seq = 51;
	CHECK(comp_late_pick_step(&l, &f, nullptr));
	CHECK(l.engaged);
}
