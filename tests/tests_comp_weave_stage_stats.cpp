// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the Android weave route's per-stage timing window,
 *         its 5 s throttle and the handler thread's nice ladder.
 */

#include "catch_amalgamated.hpp"

#include "util/comp_weave_stage_stats.h"

#include <cstring>
#include <memory>
#include <vector>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t S = 1000ULL * MS;

namespace {

std::unique_ptr<comp_weave_stage_stats>
fresh()
{
	auto st = std::make_unique<comp_weave_stage_stats>();
	std::memset(st.get(), 0, sizeof(*st));
	return st;
}

} // namespace

TEST_CASE("nearest-rank percentiles", "[comp_weave_stage_stats]")
{
	const uint32_t one[] = {7};
	CHECK(comp_weave_stage_nearest_rank(one, 1, 50) == 7);
	CHECK(comp_weave_stage_nearest_rank(one, 1, 95) == 7);
	CHECK(comp_weave_stage_nearest_rank(one, 0, 50) == 0);

	std::vector<uint32_t> v(100);
	for (uint32_t i = 0; i < 100; i++) {
		v[i] = i + 1; // 1..100
	}
	CHECK(comp_weave_stage_nearest_rank(v.data(), 100, 50) == 50);
	CHECK(comp_weave_stage_nearest_rank(v.data(), 100, 95) == 95);
	CHECK(comp_weave_stage_nearest_rank(v.data(), 100, 100) == 100);

	// Two samples: p50 is the lower, p95 the upper.
	const uint32_t two[] = {3, 9};
	CHECK(comp_weave_stage_nearest_rank(two, 2, 50) == 3);
	CHECK(comp_weave_stage_nearest_rank(two, 2, 95) == 9);
}

TEST_CASE("window summary sorts unsorted samples and resets", "[comp_weave_stage_stats]")
{
	auto st = fresh();
	comp_weave_stage_open(st.get(), 10 * S);
	// 20 weaves: DP times 20, 19, ..., 1 ms (descending, so sorting matters).
	for (uint32_t i = 0; i < 20; i++) {
		comp_weave_stage_add(st.get(), COMP_WEAVE_STAGE_DP, (20 - i) * MS);
		comp_weave_stage_add(st.get(), COMP_WEAVE_STAGE_TOTAL, 2 * MS);
		comp_weave_stage_note_ipc(st.get(), COMP_WEAVE_IPC_SUBMIT);
		comp_weave_stage_note_ipc(st.get(), COMP_WEAVE_IPC_ACQUIRE_FENCE);
		if (i % 2 == 0) {
			comp_weave_stage_note_ipc(st.get(), COMP_WEAVE_IPC_PRESENT_FEEDBACK);
		}
		st->weaves++;
	}
	st->refused = 3;

	comp_weave_stage_summary sum;
	comp_weave_stage_take(st.get(), 15 * S, &sum);
	CHECK(sum.stage[COMP_WEAVE_STAGE_DP].n == 20);
	CHECK(sum.stage[COMP_WEAVE_STAGE_DP].p50_ns == 10 * MS);
	CHECK(sum.stage[COMP_WEAVE_STAGE_DP].p95_ns == 19 * MS);
	CHECK(sum.stage[COMP_WEAVE_STAGE_DP].max_ns == 20 * MS);
	CHECK(sum.stage[COMP_WEAVE_STAGE_TOTAL].p95_ns == 2 * MS);
	CHECK(sum.stage[COMP_WEAVE_STAGE_GAP].n == 0); // never sampled: zeros
	CHECK(sum.stage[COMP_WEAVE_STAGE_GAP].max_ns == 0);
	CHECK(sum.weaves == 20);
	CHECK(sum.refused == 3);
	CHECK(sum.ipc[COMP_WEAVE_IPC_PRESENT_FEEDBACK] == 10);
	CHECK(sum.ipc_per_weave == Catch::Approx(2.5));
	CHECK(sum.window_ns == 5 * S);

	// The next window starts empty, at the take.
	CHECK(st->window_start_ns == 15 * S);
	CHECK(st->n[COMP_WEAVE_STAGE_DP] == 0);
	CHECK(st->weaves == 0);
	CHECK(st->refused == 0);
	CHECK(st->ipc[COMP_WEAVE_IPC_SUBMIT] == 0);
	comp_weave_stage_take(st.get(), 20 * S, &sum);
	CHECK(sum.stage[COMP_WEAVE_STAGE_DP].n == 0);
	CHECK(sum.ipc_per_weave == 0.0);
}

TEST_CASE("a full window drops, never overflows", "[comp_weave_stage_stats]")
{
	auto st = fresh();
	comp_weave_stage_open(st.get(), S);
	for (uint32_t i = 0; i < COMP_WEAVE_STAGE_CAP + 10; i++) {
		comp_weave_stage_add(st.get(), COMP_WEAVE_STAGE_GAP, MS);
	}
	CHECK(st->n[COMP_WEAVE_STAGE_GAP] == COMP_WEAVE_STAGE_CAP);
	CHECK(st->dropped == 10);
	// An out-of-range stage is ignored.
	comp_weave_stage_add(st.get(), COMP_WEAVE_STAGE_COUNT, MS);
	comp_weave_stage_note_ipc(st.get(), COMP_WEAVE_IPC_COUNT);
	CHECK(st->dropped == 10);
}

TEST_CASE("samples saturate at 32 bits", "[comp_weave_stage_stats]")
{
	auto st = fresh();
	comp_weave_stage_open(st.get(), S);
	comp_weave_stage_add(st.get(), COMP_WEAVE_STAGE_GAP, 100 * S); // an idle minute and more
	comp_weave_stage_summary sum;
	comp_weave_stage_take(st.get(), 2 * S, &sum);
	CHECK(sum.stage[COMP_WEAVE_STAGE_GAP].max_ns == UINT32_MAX);
}

TEST_CASE("5 s throttle", "[comp_weave_stage_stats]")
{
	auto st = fresh();
	const uint64_t period = 5 * S;
	CHECK_FALSE(comp_weave_stage_due(st.get(), 100 * S, period)); // no window open
	comp_weave_stage_open(st.get(), 100 * S);
	comp_weave_stage_open(st.get(), 101 * S); // already open: unchanged
	CHECK(st->window_start_ns == 100 * S);
	CHECK_FALSE(comp_weave_stage_due(st.get(), 104 * S, period));
	CHECK(comp_weave_stage_due(st.get(), 105 * S, period));
	CHECK_FALSE(comp_weave_stage_due(st.get(), 99 * S, period)); // clock before the window
	comp_weave_stage_summary sum;
	comp_weave_stage_take(st.get(), 105 * S, &sum);
	CHECK_FALSE(comp_weave_stage_due(st.get(), 109 * S, period));
	CHECK(comp_weave_stage_due(st.get(), 110 * S, period));
}

namespace {

struct NiceSim
{
	int floor_allowed; //!< the lowest nice the kernel accepts
	std::vector<int> tried;
};

bool
sim_try(int value, void *user)
{
	auto *s = static_cast<NiceSim *>(user);
	s->tried.push_back(value);
	return value >= s->floor_allowed;
}

} // namespace

TEST_CASE("nice ladder", "[comp_weave_stage_stats]")
{
	SECTION("-8 permitted: one try")
	{
		NiceSim s{-20, {}};
		CHECK(comp_weave_apply_nice_ladder(0, sim_try, &s) == -8);
		CHECK(s.tried == std::vector<int>{-8});
	}
	SECTION("only down to -4: falls back rung by rung")
	{
		NiceSim s{-4, {}};
		CHECK(comp_weave_apply_nice_ladder(0, sim_try, &s) == -4);
		CHECK(s.tried == std::vector<int>{-8, -6, -4});
	}
	SECTION("nothing negative permitted: keeps the current value")
	{
		NiceSim s{0, {}};
		CHECK(comp_weave_apply_nice_ladder(0, sim_try, &s) == 0);
		CHECK(s.tried.size() == 5);
	}
	SECTION("already better: nothing tried")
	{
		NiceSim s{-20, {}};
		CHECK(comp_weave_apply_nice_ladder(-10, sim_try, &s) == -10);
		CHECK(s.tried.empty());
	}
	SECTION("already at -4: only better rungs are tried")
	{
		NiceSim s{0, {}};
		CHECK(comp_weave_apply_nice_ladder(-4, sim_try, &s) == -4);
		CHECK(s.tried == std::vector<int>{-8, -6});
	}
}
