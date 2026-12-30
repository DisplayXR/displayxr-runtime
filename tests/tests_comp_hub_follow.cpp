// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118 — the D3D11 hub follows the window's screen: the decision.
 * @ingroup tests
 *
 * The hub moves to the adapter that scans out the screen holding most of the
 * window. A move rebuilds a device, a weaver and a swapchain, so WHEN it moves
 * is the part worth pinning: never on a tie, never mid-drag, never before the
 * new screen has held for the dwell, never twice toward an adapter it already
 * failed on, and not at all when the switch is off. All of it is pure (no
 * Win32, no GPU), which is why it was split out of the hub.
 */

#include "comp_hub_follow.h"
#include "d3d/d3d_scanout_home.h"

#include "catch_amalgamated.hpp"

static const uint64_t MS = 1000ull * 1000ull;
static const uint64_t IGPU = 0x0000000100001111ull;
static const uint64_t DGPU = 0x0000000100002222ull;
static const uint64_t THIRD = 0x0000000100003333ull;

static struct d3d_scanout_rect
rect(int32_t l, int32_t t, int32_t r, int32_t b)
{
	struct d3d_scanout_rect x = {l, t, r, b};
	return x;
}

TEST_CASE("#3118: the window's home screen — majority, and a tie goes to the head panel")
{
	// Head panel at x 0..3840, a second screen to its right at 3840..7680.
	const struct d3d_scanout_rect head = rect(0, 0, 3840, 2160);
	const struct d3d_scanout_rect second = rect(3840, 0, 7680, 2160);

	SECTION("wholly on the second screen")
	{
		const struct d3d_scanout_rect win = rect(4000, 100, 5000, 900);
		CHECK(d3d_scanout_home_majority_wins(&win, &second, &head));
	}
	SECTION("most of it on the second screen")
	{
		const struct d3d_scanout_rect win = rect(3640, 100, 4840, 900); // 200 px head, 1000 px second
		CHECK(d3d_scanout_home_majority_wins(&win, &second, &head));
	}
	SECTION("most of it on the head panel")
	{
		const struct d3d_scanout_rect win = rect(2840, 100, 4040, 900);
		CHECK_FALSE(d3d_scanout_home_majority_wins(&win, &second, &head));
	}
	SECTION("an exact straddle stays on the head panel")
	{
		const struct d3d_scanout_rect win = rect(3340, 100, 4340, 900); // 500 / 500
		CHECK_FALSE(d3d_scanout_home_majority_wins(&win, &second, &head));
	}
	SECTION("overlap arithmetic")
	{
		const struct d3d_scanout_rect a = rect(0, 0, 10, 10);
		const struct d3d_scanout_rect b = rect(5, 5, 20, 20);
		const struct d3d_scanout_rect c = rect(10, 0, 20, 10); // touching edge, no area
		CHECK(d3d_scanout_rect_overlap(&a, &b) == 25);
		CHECK(d3d_scanout_rect_overlap(&a, &c) == 0);
	}
}

TEST_CASE("#3118: the re-home flag rises only after the dwell")
{
	struct comp_hub_follow f;
	comp_hub_follow_init(&f, IGPU, 0);
	REQUIRE(f.hold_ns == COMP_HUB_FOLLOW_DEFAULT_HOLD_NS);

	SECTION("on the hub's own adapter nothing happens")
	{
		for (uint64_t t = 0; t < 2000; t += 100) {
			CHECK(comp_hub_follow_update(&f, IGPU, false, t * MS) == 0);
		}
	}
	SECTION("a new adapter must hold for 500 ms")
	{
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1000 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1400 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1500 * MS) == DGPU);
		// The flag holds until the tier consumes it.
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1600 * MS) == DGPU);
		comp_hub_follow_done(&f, DGPU, true, DGPU);
		CHECK(f.home_luid == DGPU);
		CHECK(f.wanted_luid == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1700 * MS) == 0);
	}
	SECTION("unknown observations neither start nor finish a dwell")
	{
		CHECK(comp_hub_follow_update(&f, DGPU, false, 0) == 0);
		CHECK(comp_hub_follow_update(&f, 0, false, 300 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 600 * MS) == 0); // restarted at 600
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1000 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 1100 * MS) == DGPU);
	}
	SECTION("a custom hold")
	{
		comp_hub_follow_init(&f, IGPU, 50 * MS);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 0) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 50 * MS) == DGPU);
	}
}

TEST_CASE("#3118: no re-home mid-drag, and no thrash on an edge drag")
{
	struct comp_hub_follow f;
	comp_hub_follow_init(&f, IGPU, 0);

	SECTION("the dwell counts from the end of the move/size loop")
	{
		CHECK(comp_hub_follow_update(&f, DGPU, true, 0) == 0);
		for (uint64_t t = 100; t <= 3000; t += 100) {
			CHECK(comp_hub_follow_update(&f, DGPU, true, t * MS) == 0);
		}
		CHECK(comp_hub_follow_update(&f, DGPU, false, 3100 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 3400 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, DGPU, false, 3500 * MS) == DGPU);
	}
	SECTION("a window hovering over the boundary never settles")
	{
		uint64_t t = 0;
		for (int i = 0; i < 40; i++, t += 200 * MS) {
			const uint64_t seen = (i % 2) == 0 ? DGPU : IGPU;
			CHECK(comp_hub_follow_update(&f, seen, false, t) == 0);
		}
		CHECK(f.wanted_luid == 0);
	}
	SECTION("dragged on to a third adapter: the dwell restarts")
	{
		CHECK(comp_hub_follow_update(&f, DGPU, false, 0) == 0);
		CHECK(comp_hub_follow_update(&f, THIRD, false, 400 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, THIRD, false, 800 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, THIRD, false, 900 * MS) == THIRD);
	}
	SECTION("dragged back home before the dwell: nothing moves")
	{
		CHECK(comp_hub_follow_update(&f, DGPU, false, 0) == 0);
		CHECK(comp_hub_follow_update(&f, IGPU, false, 300 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, IGPU, false, 2000 * MS) == 0);
		CHECK(f.candidate_luid == 0);
	}
}

TEST_CASE("#3118: a failed or refused re-home is latched for the session")
{
	struct comp_hub_follow f;
	comp_hub_follow_init(&f, IGPU, 0);
	CHECK(comp_hub_follow_update(&f, DGPU, false, 0) == 0);
	CHECK(comp_hub_follow_update(&f, DGPU, false, 500 * MS) == DGPU);
	comp_hub_follow_done(&f, DGPU, /*reached=*/false, IGPU);
	CHECK(comp_hub_follow_is_latched(&f, DGPU));
	CHECK(f.home_luid == IGPU);

	// No retry loop: the window stays there, the flag never rises again.
	for (uint64_t t = 600; t < 5000; t += 100) {
		CHECK(comp_hub_follow_update(&f, DGPU, false, t * MS) == 0);
	}
	// Another adapter is still followed.
	CHECK(comp_hub_follow_update(&f, THIRD, false, 6000 * MS) == 0);
	CHECK(comp_hub_follow_update(&f, THIRD, false, 6500 * MS) == THIRD);

	SECTION("the latch list is bounded and never duplicates")
	{
		comp_hub_follow_done(&f, DGPU, false, IGPU);
		CHECK(f.latched_count == 1);
		for (uint64_t i = 0; i < 10; i++) {
			comp_hub_follow_done(&f, 0x100 + i, false, IGPU);
		}
		CHECK(f.latched_count == COMP_HUB_FOLLOW_MAX_LATCHED);
	}
	SECTION("a reached re-home latches nothing and moves home back later")
	{
		comp_hub_follow_done(&f, THIRD, true, THIRD);
		CHECK_FALSE(comp_hub_follow_is_latched(&f, THIRD));
		CHECK(comp_hub_follow_update(&f, IGPU, false, 7000 * MS) == 0);
		CHECK(comp_hub_follow_update(&f, IGPU, false, 7500 * MS) == IGPU);
	}
	SECTION("cancel drops the flag without latching")
	{
		comp_hub_follow_cancel(&f);
		CHECK(f.wanted_luid == 0);
		CHECK_FALSE(comp_hub_follow_is_latched(&f, THIRD));
	}
}

TEST_CASE("#3118: the kill switch's spellings")
{
	CHECK(comp_hub_follow_parse_enabled(nullptr));
	CHECK(comp_hub_follow_parse_enabled(""));
	CHECK(comp_hub_follow_parse_enabled("1"));
	CHECK(comp_hub_follow_parse_enabled("on"));
	CHECK_FALSE(comp_hub_follow_parse_enabled("0"));
	CHECK_FALSE(comp_hub_follow_parse_enabled("off"));
	CHECK_FALSE(comp_hub_follow_parse_enabled("false"));
	CHECK_FALSE(comp_hub_follow_parse_enabled("no"));
}
