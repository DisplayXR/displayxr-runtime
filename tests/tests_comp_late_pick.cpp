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
	uint64_t transition = 0;
	bool resizing = false;
	comp_late_pick_stats st{};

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
		f.transition_seq = transition;
		f.resizing = resizing;
		const comp_late_pick_result r = comp_late_pick_step(&l, &f);
		comp_late_pick_stats_look(&st, &f, &r);
		const uint64_t now = r.use_late ? f.late_seq : f.pre_seq;
		REQUIRE(now >= shown); // never backwards
		if (seq > 2 && now != shown + 1) {
			uneven++;
		}
		fresh += now == seq ? 1 : 0;
		shown = now;
		return r.event;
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
	CHECK(s.st.fallbacks == 0);
}

TEST_CASE("late pick: a copy that never lands leaves the pre-wait pick alone")
{
	hub_sim s;
	s.run(5000, [](uint32_t) { return false; });
	CHECK(s.st.engages == 0);
	CHECK(s.uneven == 0);
	CHECK(s.shown == s.seq - 1);
}

TEST_CASE("late pick: landing on alternate frames never engages")
{
	hub_sim s;
	s.run(5000, [](uint32_t i) { return (i & 1) != 0; });
	CHECK(s.st.engages == 0);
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

	// A long good stay forgives the history, and its first miss.
	s.run(COMP_LATE_PICK_STAY_GOOD, [](uint32_t) { return true; });
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_TOLERATED);
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_DISENGAGED);
	CHECK(until_engaged() == COMP_LATE_PICK_RUN_RETRY);
}

TEST_CASE("late pick: an isolated miss costs one repeat and one skip, and no hold")
{
	hub_sim s;
	s.run(COMP_LATE_PICK_RUN_FIRST + COMP_LATE_PICK_STAY_GOOD, [](uint32_t) { return true; });
	const uint32_t before = s.uneven;
	const uint64_t shown = s.shown;
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_TOLERATED);
	CHECK(s.shown == shown);
	(void)s.frame(true);
	CHECK(s.shown == s.seq); // the newest of two candidates
	s.run(COMP_LATE_PICK_STAY_GOOD - 2, [](uint32_t) { return true; });
	CHECK(s.uneven == before + 2);
	// One hit short of the next long stay: this one is not isolated.
	CHECK(s.l.stay == COMP_LATE_PICK_STAY_GOOD - 1);
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_DISENGAGED);
}

TEST_CASE("late pick: rare misses keep nearly every frame fresh")
{
	hub_sim s;
	s.run(36000, [](uint32_t i) { return i % 1000 != 999; });
	CHECK(s.st.misses == 36);
	CHECK(s.st.fallbacks == 0);
	CHECK(s.uneven <= 1 + 2 * 36);
	CHECK(s.fresh > 35900);
}

TEST_CASE("late pick: a resize pauses the guard, whatever its state")
{
	hub_sim s;
	// Disengaged: the run resumes where it stopped.
	s.run(10, [](uint32_t) { return true; });
	s.transition = s.seq + 1;
	s.run(COMP_LATE_PICK_SETTLE, [](uint32_t) { return false; });
	CHECK(s.l.run == 10);
	CHECK(s.st.paused == COMP_LATE_PICK_SETTLE);
	s.run(COMP_LATE_PICK_RUN_FIRST - 11, [](uint32_t) { return true; });
	CHECK_FALSE(s.l.engaged);
	CHECK(s.frame(true) == COMP_LATE_PICK_EVENT_ENGAGED);

	// Engaged, resized every 3 s for 10 min with half of the copies late meanwhile.
	for (int i = 0; i < 200; i++) {
		s.transition = s.seq + 1;
		s.run(COMP_LATE_PICK_SETTLE, [](uint32_t k) { return (k & 1) != 0; });
		CHECK(s.l.engaged);
		s.run(180 - COMP_LATE_PICK_SETTLE, [](uint32_t) { return true; });
	}
	CHECK(s.st.misses == 0);
	CHECK(s.st.fallbacks == 0);
	CHECK(s.fresh > 200 * 160);

	// The target's own resize hold does the same without a new layout.
	s.resizing = true;
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_NONE);
	CHECK(s.l.engaged);
}

TEST_CASE("late pick: a pause ends, so an app that always resizes is still guarded")
{
	hub_sim s;
	s.run(COMP_LATE_PICK_RUN_FIRST, [](uint32_t) { return true; });
	REQUIRE(s.l.engaged);
	s.resizing = true;
	s.run(COMP_LATE_PICK_PAUSE_MAX, [](uint32_t) { return true; });
	CHECK(s.st.paused == COMP_LATE_PICK_PAUSE_MAX);
	CHECK(s.frame(false) == COMP_LATE_PICK_EVENT_DISENGAGED);
	s.run(5000, [](uint32_t i) { return (i & 1) != 0; });
	CHECK(s.st.engages == 1);

	// Settled once, the next resize pauses again.
	s.resizing = false;
	(void)s.frame(true);
	s.resizing = true;
	const uint64_t paused = s.st.paused;
	(void)s.frame(true);
	CHECK(s.st.paused == paused + 1);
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
	CHECK(comp_late_pick_step(&l, &f).evidence == COMP_LATE_PICK_NO_EVIDENCE);

	// Taken in flight on a layout change: weavable, but not proof of a landing.
	f.submitted_seq = 10;
	f.pre_seq = 10;
	f.pre_in_flight = true;
	CHECK(comp_late_pick_step(&l, &f).evidence == COMP_LATE_PICK_PAUSED);
	CHECK(l.run == 0);

	// Landed before the pre-wait pick: fresh already, a hit with nothing to swap.
	f.frame_seq = f.submitted_seq = f.pre_seq = 11;
	f.pre_in_flight = false;
	comp_late_pick_result r = comp_late_pick_step(&l, &f);
	CHECK(r.evidence == COMP_LATE_PICK_HIT);
	CHECK_FALSE(r.use_late);
	CHECK(l.run == 1);

	// The same frame again (a weave with no new submit) is not judged twice.
	CHECK(comp_late_pick_step(&l, &f).evidence == COMP_LATE_PICK_NO_EVIDENCE);
	CHECK(l.run == 1);

	// Nothing handed over yet.
	f = {};
	CHECK(comp_late_pick_step(&l, &f).evidence == COMP_LATE_PICK_NO_EVIDENCE);
}

TEST_CASE("late pick: engaged, it never swaps to a slot that is not newer")
{
	comp_late_pick l;
	comp_late_pick_init(&l);
	l.engaged = true;

	comp_late_pick_frame f{};
	f.frame_seq = f.submitted_seq = f.pre_seq = 50;
	CHECK_FALSE(comp_late_pick_step(&l, &f).use_late);

	// The frame itself was not bridged, but a newer one than the pre-wait pick landed.
	f.frame_seq = 52;
	f.submitted_seq = 51;
	f.pre_seq = 50;
	f.late_seq = 51;
	CHECK(comp_late_pick_step(&l, &f).use_late);
	CHECK(l.engaged);
}

TEST_CASE("late pick: the lateness and slack buckets")
{
	const uint64_t ms = 1000 * 1000;
	CHECK(comp_late_pick_bucket(0) == 0);
	CHECK(comp_late_pick_bucket(ms - 1) == 0);
	CHECK(comp_late_pick_bucket(ms) == 1);
	CHECK(comp_late_pick_bucket(2 * ms) == 2);
	CHECK(comp_late_pick_bucket(4 * ms) == 3);
	CHECK(comp_late_pick_bucket(8 * ms) == 4);
	CHECK(comp_late_pick_bucket(1000 * ms) == 4);

	comp_late_pick_stats st{};
	comp_late_pick_stats_slack(&st, -1);
	comp_late_pick_stats_slack(&st, 0);
	CHECK(st.slack_unknown == 1);
	CHECK(st.slack_hist[0] == 1);

	comp_late_pick_stats_landed(&st, ms, 3 * ms); // a short wait would have caught it
	CHECK(st.rescuable == 1);
	comp_late_pick_stats_landed(&st, ms, ms / 2);     // landed after the weave had to start
	comp_late_pick_stats_landed(&st, 3 * ms, 9 * ms); // over the wait's cap
	comp_late_pick_stats_landed(&st, ms, -1);         // slack unknown
	CHECK(st.rescuable == 1);
	CHECK(st.late_hist[1] == 3);
	CHECK(st.late_hist[2] == 1);
}

TEST_CASE("late pick: every look is counted once")
{
	hub_sim s;
	s.run(3000, [](uint32_t i) { return i % 50 != 0; });
	CHECK(s.st.repicked + s.st.held + s.st.early + s.st.not_landed == 3000);
	CHECK(s.st.repicked == s.fresh);
	CHECK(s.st.not_landed == 60);
}

TEST_CASE("late pick: only a judged frame without its copy is worth a wait")
{
	comp_late_pick l;
	comp_late_pick_init(&l);
	comp_late_pick_frame f{};
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &f));
	f.frame_seq = f.submitted_seq = 100;
	f.pre_seq = 99;
	CHECK(comp_late_pick_copy_missing(&l, &f));

	comp_late_pick_frame g = f;
	g.submitted_seq = 99; // not bridged
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &g));
	g = f;
	g.resizing = true;
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &g));
	g = f;
	g.transition_seq = 90;
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &g));
	g = f;
	g.pre_seq = 100;
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &g));
	g = f;
	g.late_seq = 100;
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &g));

	// What the wait turns into a hit is a hit; and it is not waited for twice.
	CHECK(comp_late_pick_step(&l, &g).evidence == COMP_LATE_PICK_HIT);
	CHECK_FALSE(comp_late_pick_copy_missing(&l, &f));
}
