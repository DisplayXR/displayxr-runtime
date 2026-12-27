// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118 — which device an app window's presenter lives on in the D3D11 service.
 * @ingroup tests
 *
 * A move destroys and rebuilds a swapchain and a weaver, and a wrong answer
 * either costs two adapter crossings per frame or puts the weave on a device
 * the screen is not on. The dwell itself is pinned in tests_comp_hub_follow;
 * here: who may leave the split at all, where a presenter starts, both
 * directions of the move, and the failure latch.
 */

#include "comp_service_placement.h"

#include "catch_amalgamated.hpp"

static const uint64_t MS = 1000ull * 1000ull;
static const uint64_t RENDER = 0x0000000100002222ull;
static const uint64_t OUTPUT = 0x0000000100001111ull;
static const uint64_t THIRD = 0x0000000100003333ull;

static struct comp_service_placement_inputs
inputs(uint64_t home)
{
	struct comp_service_placement_inputs in = {};
	in.split_available = true;
	in.app_window = true;
	in.enabled = true;
	in.render_luid = RENDER;
	in.output_luid = OUTPUT;
	in.home_luid = home;
	return in;
}

static bool
never_moves(struct comp_service_placement *p, uint64_t home)
{
	for (uint64_t t = 0; t <= 3000; t += 100) {
		if (comp_service_placement_update(p, home, false, t * MS) != COMP_SERVICE_PLACEMENT_STAY) {
			return false;
		}
	}
	return true;
}

TEST_CASE("#3118 service placement: where a presenter starts")
{
	struct comp_service_placement p;
	struct comp_service_placement_inputs in = inputs(RENDER);

	SECTION("a window on the render adapter's screen starts on the render device")
	{
		CHECK(comp_service_placement_init(&p, &in));
		CHECK(p.on_render);
		CHECK(never_moves(&p, RENDER));
	}
	SECTION("on the head panel, on an unknown screen or on a third adapter it starts on the split")
	{
		for (uint64_t home : {OUTPUT, (uint64_t)0, THIRD}) {
			in = inputs(home);
			CHECK_FALSE(comp_service_placement_init(&p, &in));
			CHECK(p.armed);
		}
	}
}

TEST_CASE("#3118 service placement: who never leaves the process-wide placement")
{
	struct comp_service_placement p;
	struct comp_service_placement_inputs in = inputs(RENDER);

	SECTION("one-adapter machine")
	{
		in.split_available = false;
	}
	SECTION("not an app window")
	{
		in.app_window = false;
	}
	SECTION("switched off")
	{
		in.enabled = false;
	}
	SECTION("render adapter unknown")
	{
		in.render_luid = 0;
	}
	SECTION("output adapter unknown")
	{
		in.output_luid = 0;
	}
	SECTION("both devices on one adapter")
	{
		in.output_luid = RENDER;
	}

	CHECK_FALSE(comp_service_placement_init(&p, &in));
	CHECK_FALSE(p.armed);
	CHECK(never_moves(&p, RENDER));
	comp_service_placement_done(&p, COMP_SERVICE_PLACEMENT_TO_RENDER, true);
	CHECK_FALSE(p.on_render);
}

TEST_CASE("#3118 service placement: an all-zero placement is inert")
{
	struct comp_service_placement p = {};
	CHECK(never_moves(&p, RENDER));
}

TEST_CASE("#3118 service placement: the presenter follows its window both ways")
{
	struct comp_service_placement p;
	struct comp_service_placement_inputs in = inputs(OUTPUT);
	REQUIRE_FALSE(comp_service_placement_init(&p, &in));

	CHECK(comp_service_placement_update(&p, RENDER, false, 1000 * MS) == COMP_SERVICE_PLACEMENT_STAY);
	CHECK(comp_service_placement_update(&p, RENDER, false, 1400 * MS) == COMP_SERVICE_PLACEMENT_STAY);
	CHECK(comp_service_placement_update(&p, RENDER, false, 1500 * MS) == COMP_SERVICE_PLACEMENT_TO_RENDER);
	// Held until the owner has made the move.
	CHECK(comp_service_placement_update(&p, RENDER, false, 1600 * MS) == COMP_SERVICE_PLACEMENT_TO_RENDER);
	CHECK_FALSE(p.on_render);
	comp_service_placement_done(&p, COMP_SERVICE_PLACEMENT_TO_RENDER, true);
	CHECK(p.on_render);
	CHECK(never_moves(&p, RENDER));

	CHECK(comp_service_placement_update(&p, OUTPUT, false, 5000 * MS) == COMP_SERVICE_PLACEMENT_STAY);
	CHECK(comp_service_placement_update(&p, OUTPUT, false, 5500 * MS) == COMP_SERVICE_PLACEMENT_TO_OUTPUT);
	comp_service_placement_done(&p, COMP_SERVICE_PLACEMENT_TO_OUTPUT, true);
	CHECK_FALSE(p.on_render);
}

TEST_CASE("#3118 service placement: what does not move a presenter")
{
	struct comp_service_placement p;
	struct comp_service_placement_inputs in = inputs(RENDER);
	REQUIRE(comp_service_placement_init(&p, &in));

	SECTION("minimized or on no screen")
	{
		CHECK(never_moves(&p, 0));
	}
	SECTION("a third adapter's screen")
	{
		CHECK(never_moves(&p, THIRD));
	}
	SECTION("a drag: the dwell counts from its end")
	{
		for (uint64_t t = 0; t <= 2000; t += 100) {
			CHECK(comp_service_placement_update(&p, OUTPUT, true, t * MS) == COMP_SERVICE_PLACEMENT_STAY);
		}
		CHECK(comp_service_placement_update(&p, OUTPUT, false, 2400 * MS) == COMP_SERVICE_PLACEMENT_STAY);
		CHECK(comp_service_placement_update(&p, OUTPUT, false, 2500 * MS) == COMP_SERVICE_PLACEMENT_TO_OUTPUT);
	}
	SECTION("a cancel restarts the dwell")
	{
		CHECK(comp_service_placement_update(&p, OUTPUT, false, 0) == COMP_SERVICE_PLACEMENT_STAY);
		comp_service_placement_cancel(&p);
		CHECK(comp_service_placement_update(&p, OUTPUT, false, 900 * MS) == COMP_SERVICE_PLACEMENT_STAY);
		CHECK(comp_service_placement_update(&p, OUTPUT, false, 1400 * MS) == COMP_SERVICE_PLACEMENT_TO_OUTPUT);
	}
}

TEST_CASE("#3118 service placement: a failed move is not tried again")
{
	struct comp_service_placement p;

	SECTION("at create: the chain could not be made on the render device")
	{
		struct comp_service_placement_inputs in = inputs(RENDER);
		REQUIRE(comp_service_placement_init(&p, &in));
		comp_service_placement_done(&p, COMP_SERVICE_PLACEMENT_TO_RENDER, false);
		CHECK_FALSE(p.on_render);
		CHECK(never_moves(&p, RENDER));
	}
	SECTION("toward the render device")
	{
		struct comp_service_placement_inputs in = inputs(OUTPUT);
		REQUIRE_FALSE(comp_service_placement_init(&p, &in));
		comp_service_placement_done(&p, COMP_SERVICE_PLACEMENT_TO_RENDER, false);
		CHECK_FALSE(p.on_render);
		CHECK(never_moves(&p, RENDER));
	}
	SECTION("back toward the output device")
	{
		struct comp_service_placement_inputs in = inputs(RENDER);
		REQUIRE(comp_service_placement_init(&p, &in));
		comp_service_placement_done(&p, COMP_SERVICE_PLACEMENT_TO_OUTPUT, false);
		CHECK(p.on_render);
		CHECK(never_moves(&p, OUTPUT));
	}
}

TEST_CASE("#3118 service placement: the chain's depth follows its device")
{
	CHECK(comp_service_app_chain_depth(/*split*/ true, nullptr) == 2);
	CHECK(comp_service_app_chain_depth(/*split*/ false, nullptr) == 1);
	CHECK(comp_service_app_chain_depth(true, "") == 2);
	CHECK(comp_service_app_chain_depth(false, "") == 1);
	// DXR_APP_HWND_LATENCY wins on both, clamped to 1..3.
	for (bool split : {false, true}) {
		CHECK(comp_service_app_chain_depth(split, "1") == 1);
		CHECK(comp_service_app_chain_depth(split, "2") == 2);
		CHECK(comp_service_app_chain_depth(split, "0") == 1);
		CHECK(comp_service_app_chain_depth(split, "9") == 3);
	}
}
