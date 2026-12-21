// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the present-paced fill rule (DXR_HUB_FILL,
 *         u_repaint_present_paced_open).
 */

#include "catch_amalgamated.hpp"

#include "util/u_repaint_gate.h"

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P60 = 16666666ULL;
static constexpr uint64_t T0 = 1000 * MS;

TEST_CASE("present_paced: closed before anything was presented", "[repaint][hub_fill]")
{
	CHECK_FALSE(u_repaint_present_paced_open(T0, P60, 0, 0));
	CHECK_FALSE(u_repaint_present_paced_open(T0, P60, 0, T0 - 100 * MS));
}

TEST_CASE("present_paced: closed with no period", "[repaint][hub_fill]")
{
	CHECK_FALSE(u_repaint_present_paced_open(T0 + 100 * MS, 0, T0, T0));
}

TEST_CASE("present_paced: half a period after the last present ends", "[repaint][hub_fill]")
{
	// Weave started 2 ms before its present ended; spacing is satisfied late,
	// so the half-period rule is the one under test.
	const uint64_t start = T0 - 20 * MS;
	CHECK_FALSE(u_repaint_present_paced_open(T0 + P60 / 2 - 1, P60, T0, start));
	CHECK(u_repaint_present_paced_open(T0 + P60 / 2, P60, T0, start));
}

TEST_CASE("present_paced: at most one weave per refresh (0.9 P start to start)", "[repaint][hub_fill]")
{
	const uint64_t start = T0;
	const uint64_t end = T0 + 2 * MS; // present ended 2 ms after the weave started
	const uint64_t spacing = (P60 * 9) / 10;
	CHECK_FALSE(u_repaint_present_paced_open(start + spacing - 1, P60, end, start));
	CHECK(u_repaint_present_paced_open(start + spacing, P60, end, start));
}

TEST_CASE("present_paced: a slow app's frame keeps the fill out of its refresh", "[repaint][hub_fill]")
{
	// A 40 ms app: app weave at T0, present ends at T0 + 3 ms. The fill opens
	// at T0 + 0.9 P (spacing dominates the half-period rule), never earlier.
	const uint64_t app_start = T0, app_end = T0 + 3 * MS;
	CHECK_FALSE(u_repaint_present_paced_open(T0 + 10 * MS, P60, app_end, app_start));
	CHECK(u_repaint_present_paced_open(T0 + 15 * MS, P60, app_end, app_start));
	// A fill at T0 + 25 ms (ended at T0 + 28 ms): the next one waits 0.9 P from
	// its START, so not before T0 + 40 ms.
	const uint64_t f_start = T0 + 25 * MS, f_end = T0 + 28 * MS;
	CHECK_FALSE(u_repaint_present_paced_open(T0 + 39 * MS, P60, f_end, f_start));
	CHECK(u_repaint_present_paced_open(T0 + 40 * MS, P60, f_end, f_start));
}

TEST_CASE("present_paced: a stamp from the future means a weave is in progress", "[repaint][hub_fill]")
{
	// Another thread stamped a weave start after this caller read its clock.
	CHECK_FALSE(u_repaint_present_paced_open(T0, P60, T0 - 30 * MS, T0 + 1));
	// Same for a present end later than now.
	CHECK_FALSE(u_repaint_present_paced_open(T0, P60, T0 + 1, T0 - 30 * MS));
}

TEST_CASE("present_paced: no weave stamp yet only needs the half period", "[repaint][hub_fill]")
{
	CHECK(u_repaint_present_paced_open(T0 + P60 / 2, P60, T0, 0));
}

TEST_CASE("present_paced: the reason matches the rule that closed it", "[repaint][hub_fill]")
{
	const uint64_t end = T0, start = T0 - 2 * MS;
	CHECK(u_repaint_present_paced_why(T0, 0, end, start) == U_REPAINT_PACED_NOTHING);
	CHECK(u_repaint_present_paced_why(T0, P60, 0, 0) == U_REPAINT_PACED_NOTHING);
	CHECK(u_repaint_present_paced_why(T0 - 1, P60, end, start) == U_REPAINT_PACED_IN_PROGRESS);
	CHECK(u_repaint_present_paced_why(T0 + 1 * MS, P60, end, T0 + 2 * MS) == U_REPAINT_PACED_IN_PROGRESS);
	CHECK(u_repaint_present_paced_why(T0 + 1 * MS, P60, end, start) == U_REPAINT_PACED_PRESENT);
	// Half a period after the present but under 0.9 P after a late weave start.
	CHECK(u_repaint_present_paced_why(T0 + P60 / 2, P60, end, T0) == U_REPAINT_PACED_SPACING);
	CHECK(u_repaint_present_paced_why(T0 + P60, P60, end, start) == U_REPAINT_PACED_OPEN);
}

TEST_CASE("present_paced: open() is why() == OPEN", "[repaint][hub_fill]")
{
	for (uint64_t now = T0 - 5 * MS; now < T0 + 40 * MS; now += MS / 2) {
		const bool a = u_repaint_present_paced_open(now, P60, T0, T0 - 3 * MS);
		const bool b = u_repaint_present_paced_why(now, P60, T0, T0 - 3 * MS) == U_REPAINT_PACED_OPEN;
		CHECK(a == b);
	}
}
