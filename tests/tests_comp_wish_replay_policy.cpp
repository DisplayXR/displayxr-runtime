// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief When the D3D11 service sends a weave client's standing 3D wish mask
 *        again, so that a flat page really turns the panel 2D (#3105).
 *
 * service_wish_replay_tick() in comp_d3d11_service.cpp asks
 * comp_wish_replay_take() on every render tick; this suite compiles the same
 * header. The display processor below reads a mask back the way a real one may:
 * a publish starts the copy, a later publish picks the result up.
 */

#include "catch_amalgamated.hpp"

#include "comp_wish_replay_policy.h"

namespace {

constexpr int64_t MS = 1000000LL;

//! A display processor with a non-blocking readback.
struct async_dp
{
	bool pending = false;
	uint64_t pending_seq = 0;
	bool pending_3d = false;
	uint64_t seen_seq = 0;
	bool panel_3d = false;
	int publishes = 0;

	void
	publish(uint64_t seq, bool any_3d)
	{
		publishes++;
		if (seq == seen_seq) {
			return;
		}
		if (!pending) {
			pending = true;
			pending_seq = seq;
			pending_3d = any_3d;
			return;
		}
		// Finishes the generation it copied, which may be an older one.
		pending = false;
		seen_seq = pending_seq;
		panel_3d = pending_3d;
	}
};

struct service
{
	async_dp dp;
	comp_wish_replay replay{};
	bool standing = false;
	uint64_t seq = 0;
	bool any_3d = false;
	int64_t now = 1000 * MS;

	void
	client_publish(bool new_mask, bool wants_3d)
	{
		if (new_mask) {
			seq++;
			any_3d = wants_3d;
		}
		dp.publish(seq, any_3d);
		standing = true;
		comp_wish_replay_arm(&replay, now);
	}

	void
	run_ms(int64_t ms, int64_t tick_ms)
	{
		for (int64_t t = 0; t < ms; t += tick_ms) {
			now += tick_ms * MS;
			if (comp_wish_replay_take(&replay, standing, now)) {
				dp.publish(seq, any_3d);
			}
		}
	}
};

} // namespace

TEST_CASE("wish replay: a page that stopped weaving turns the panel 2D (#3105)", "[comp][wish_replay]")
{
	service s;
	s.client_publish(true, true);
	s.client_publish(false, true);
	REQUIRE(s.dp.panel_3d);

	// The page went flat: one publish of an empty mask, then silence.
	s.client_publish(true, false);
	CHECK(s.dp.panel_3d); // not yet: only the copy was started
	s.run_ms(500, 16);
	CHECK_FALSE(s.dp.panel_3d);
}

TEST_CASE("wish replay: an older mask still in flight is finished first", "[comp][wish_replay]")
{
	service s;
	s.client_publish(true, true);
	s.client_publish(false, true);
	s.client_publish(true, true); // starts a copy of this 3D generation
	s.client_publish(true, false);
	CHECK(s.dp.panel_3d);
	s.run_ms(500, 16);
	CHECK_FALSE(s.dp.panel_3d);
}

TEST_CASE("wish replay: a slow render thread still gets there", "[comp][wish_replay]")
{
	service s;
	s.client_publish(true, true);
	s.client_publish(false, true);
	s.client_publish(true, false);
	s.run_ms(1000, 110);
	CHECK_FALSE(s.dp.panel_3d);
}

TEST_CASE("wish replay: nothing is sent while the client weaves", "[comp][wish_replay]")
{
	service s;
	s.client_publish(true, true);
	for (int i = 0; i < 120; i++) {
		s.run_ms(16, 8);
		s.client_publish(false, true);
	}
	CHECK(s.dp.publishes == 121);
}

TEST_CASE("wish replay: it ends", "[comp][wish_replay]")
{
	service s;
	s.client_publish(true, false);
	s.run_ms(60000, 16);
	CHECK(s.dp.publishes == 1 + COMP_WISH_REPLAY_COUNT);
}

TEST_CASE("wish replay: a withdrawn wish is never sent again", "[comp][wish_replay]")
{
	service s;
	s.client_publish(true, true);
	s.standing = false;
	s.run_ms(500, 16);
	CHECK(s.dp.publishes == 1);

	// Not even when another path publishes a mask later.
	s.standing = true;
	s.run_ms(500, 16);
	CHECK(s.dp.publishes == 1);
}

TEST_CASE("wish replay: a refused replay stops the rest", "[comp][wish_replay]")
{
	comp_wish_replay r{};
	comp_wish_replay_arm(&r, 0);
	REQUIRE(comp_wish_replay_take(&r, true, 100 * MS));
	comp_wish_replay_disarm(&r);
	CHECK_FALSE(comp_wish_replay_take(&r, true, 200 * MS));
}

TEST_CASE("wish replay: nothing before the first publish", "[comp][wish_replay]")
{
	comp_wish_replay r{};
	CHECK_FALSE(comp_wish_replay_take(&r, true, 5000 * MS));
}
