// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the late-weave governor's hub-fill coverage verdict
 *         (DXR_HUB_FILL, comp_fill_coverage.h).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_fill_coverage.h"

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P60 = 16666666ULL;
static constexpr uint64_t T0 = 1000 * MS;

//! Feed presents over [from, to): an app present every @p app_every refreshes,
//! a fill on every other refresh when @p fill.
static uint64_t
feed(struct comp_fill_coverage *c, uint64_t from, uint64_t to, uint32_t app_every, bool fill)
{
	uint64_t t = from;
	uint32_t i = 0;
	for (; t < to; t += P60, i++) {
		if (app_every != 0 && i % app_every == 0) {
			comp_fill_coverage_note(c, t, false, P60);
		} else if (fill) {
			comp_fill_coverage_note(c, t, true, P60);
		}
	}
	return t;
}

TEST_CASE("fill_coverage: window verdict", "[weave][hub_fill]")
{
	const uint64_t w = COMP_FILL_COVERAGE_WINDOW_NS;
	const uint32_t refreshes = (uint32_t)(w / P60); // 30
	// Every refresh covered, a third by the app.
	CHECK(comp_fill_coverage_window_healthy(refreshes / 3, refreshes - refreshes / 3, w, P60));
	// Exactly 90 %.
	CHECK(comp_fill_coverage_window_healthy(10, 17, w, P60));
	// Below 90 %.
	CHECK_FALSE(comp_fill_coverage_window_healthy(10, 16, w, P60));
	// No fill at all: an app at panel rate is not "filled" — the ordinary rules apply.
	CHECK_FALSE(comp_fill_coverage_window_healthy(refreshes, 0, w, P60));
	// Degenerate inputs.
	CHECK_FALSE(comp_fill_coverage_window_healthy(10, 20, w, 0));
	CHECK_FALSE(comp_fill_coverage_window_healthy(10, 20, 0, P60));
}

TEST_CASE("fill_coverage: a slow app filled to panel rate is healthy", "[weave][hub_fill]")
{
	struct comp_fill_coverage c = {};
	// 20 fps app on 60 Hz, fills on the two refreshes in between.
	uint64_t t = feed(&c, T0, T0 + 2 * COMP_FILL_COVERAGE_WINDOW_NS, 3, true);
	CHECK(comp_fill_coverage_healthy(&c, t));
	CHECK(c.last_fill > 0);
	CHECK(c.last_app > 0);
}

TEST_CASE("fill_coverage: a slow app with fills refused is not healthy", "[weave][hub_fill]")
{
	struct comp_fill_coverage c = {};
	// 20 fps app, no fills: one refresh in three covered.
	uint64_t t = feed(&c, T0, T0 + 2 * COMP_FILL_COVERAGE_WINDOW_NS, 3, false);
	CHECK_FALSE(comp_fill_coverage_healthy(&c, t));
}

TEST_CASE("fill_coverage: the verdict goes stale when presents stop", "[weave][hub_fill]")
{
	struct comp_fill_coverage c = {};
	uint64_t t = feed(&c, T0, T0 + 2 * COMP_FILL_COVERAGE_WINDOW_NS, 3, true);
	REQUIRE(comp_fill_coverage_healthy(&c, t));
	CHECK(comp_fill_coverage_healthy(&c, c.verdict_ns + 2 * COMP_FILL_COVERAGE_WINDOW_NS - 1));
	CHECK_FALSE(comp_fill_coverage_healthy(&c, c.verdict_ns + 2 * COMP_FILL_COVERAGE_WINDOW_NS));
}

TEST_CASE("fill_coverage: a gap inside a window is no verdict", "[weave][hub_fill]")
{
	struct comp_fill_coverage c = {};
	uint64_t t = feed(&c, T0, T0 + 2 * COMP_FILL_COVERAGE_WINDOW_NS, 3, true);
	REQUIRE(comp_fill_coverage_healthy(&c, t));
	// One present after a 3-window pause: the window it closes is not judged.
	const uint64_t late = t + 3 * COMP_FILL_COVERAGE_WINDOW_NS;
	comp_fill_coverage_note(&c, late, false, P60);
	CHECK_FALSE(comp_fill_coverage_healthy(&c, late));
}

TEST_CASE("fill_coverage: recovers once fills flow again", "[weave][hub_fill]")
{
	struct comp_fill_coverage c = {};
	uint64_t t = feed(&c, T0, T0 + 2 * COMP_FILL_COVERAGE_WINDOW_NS, 3, false);
	REQUIRE_FALSE(comp_fill_coverage_healthy(&c, t));
	t = feed(&c, t, t + 2 * COMP_FILL_COVERAGE_WINDOW_NS + P60, 3, true);
	CHECK(comp_fill_coverage_healthy(&c, t));
}
