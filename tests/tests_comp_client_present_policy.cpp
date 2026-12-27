// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief A client-presents session whose window changes size: when it asks for
 *        a new output ring, and which ring each fence value is read from (#3134).
 */

#include "catch_amalgamated.hpp"

#include "comp_client_present_policy.h"

TEST_CASE("client_present: asks only for a real, settled-enough size change")
{
	const int64_t now = 5'000'000'000LL;
	CHECK_FALSE(comp_client_present_should_follow(1280, 720, 1280, 720, false, now, 0));
	CHECK(comp_client_present_should_follow(1920, 1082, 1280, 720, false, now, 0)); // a DPI change on a move
	CHECK(comp_client_present_should_follow(1280, 721, 1280, 720, false, now, 0));
	CHECK(comp_client_present_should_follow(640, 360, 1280, 720, false, now, 0)); // smaller too

	// Holding no live ring (0x0) always asks, also at the old size.
	CHECK(comp_client_present_should_follow(1280, 720, 0, 0, false, now, 0));

	CHECK_FALSE(comp_client_present_should_follow(0, 0, 1280, 720, false, now, 0)); // minimised
	CHECK_FALSE(comp_client_present_should_follow(1920, 0, 1280, 720, false, now, 0));
	CHECK_FALSE(comp_client_present_should_follow(1920, 1082, 1280, 720, true, now, 0)); // one in flight
	CHECK_FALSE(comp_client_present_should_follow(1920, 1082, 1280, 720, false, now, now + 1));
	CHECK(comp_client_present_should_follow(1920, 1082, 1280, 720, false, now, now));
}

TEST_CASE("client_present: a fence value is read from the ring it was woven into")
{
	// No new ring.
	CHECK(comp_client_present_pick(7, 7, 0, 0) == COMP_CLIENT_PRESENT_NOTHING_NEW);
	CHECK(comp_client_present_pick(8, 7, 0, 0) == COMP_CLIENT_PRESENT_CURRENT);

	// Values up to 9 are in the old ring, 10 onwards in the new one.
	CHECK(comp_client_present_pick(9, 8, 10, 10) == COMP_CLIENT_PRESENT_CURRENT);
	CHECK(comp_client_present_pick(9, 9, 10, 10) == COMP_CLIENT_PRESENT_NOTHING_NEW); // old picture stays
	CHECK(comp_client_present_pick(10, 9, 10, 10) == COMP_CLIENT_PRESENT_PENDING);
	CHECK(comp_client_present_pick(12, 9, 10, 10) == COMP_CLIENT_PRESENT_PENDING); // frames were skipped

	// The new ring could not be opened: from 10 on the old ring holds old frames.
	CHECK(comp_client_present_pick(9, 8, 10, 0) == COMP_CLIENT_PRESENT_CURRENT);
	CHECK(comp_client_present_pick(11, 9, 10, 0) == COMP_CLIENT_PRESENT_NOTHING_NEW);
	// Another one from 20 on: 10 to 19 are in neither ring the client holds.
	CHECK(comp_client_present_pick(19, 9, 10, 20) == COMP_CLIENT_PRESENT_NOTHING_NEW);
	CHECK(comp_client_present_pick(20, 9, 10, 20) == COMP_CLIENT_PRESENT_PENDING);
}

TEST_CASE("client_present: a resize drag, frame by frame")
{
	// The service weaves value v in commit v; the client sees it one commit later.
	uint32_t ring_w = 1000; // the ring the client presents from
	uint32_t pending_w = 0; // 0 = none
	uint64_t pending_first = 0;
	uint64_t presented = 0;
	int64_t not_before = 0;
	uint32_t service_w = 1000;
	uint32_t woven_w[200] = {};

	for (uint64_t v = 1; v < 120; v++) {
		const int64_t now = (int64_t)v * 16'666'667LL;
		const uint32_t window_w = v < 60 ? 1000 + (uint32_t)v * 4 : 1236; // dragged, then released
		if (comp_client_present_should_follow(window_w, 720, pending_w != 0 ? pending_w : ring_w, 720,
		                                      pending_w != 0, now, not_before)) {
			service_w = window_w;
			pending_w = window_w;
			pending_first = v;
			not_before = now + COMP_CLIENT_PRESENT_FOLLOW_INTERVAL_NS;
		}
		woven_w[v] = service_w;
		const uint64_t completed = v - 1;
		switch (comp_client_present_pick(completed, presented, pending_first, pending_first)) {
		case COMP_CLIENT_PRESENT_NOTHING_NEW: continue;
		case COMP_CLIENT_PRESENT_PENDING:
			ring_w = pending_w;
			pending_w = 0;
			pending_first = 0;
			break;
		case COMP_CLIENT_PRESENT_CURRENT: break;
		}
		presented = completed;
		REQUIRE(ring_w == woven_w[completed]); // never a slice of the other ring
	}
	CHECK(ring_w == 1236); // the final size always lands
	CHECK(presented == 118);
}
