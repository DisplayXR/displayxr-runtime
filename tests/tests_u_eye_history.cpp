// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The trunk's eye-pair ring sampled at a target time (ADR-054 §4.1 /
 *         N6 Part 1, #2144).
 *
 * Pins the sampling rules every eye consumer now relies on when a display
 * processor cannot answer a target time itself: exact hits, per-eye linear
 * interpolation, bounded extrapolation on the last velocity, the stale answer
 * (last known, is_tracking=false, valid kept), a tracking-lost edge that is
 * never interpolated away, and a view-count change that takes the newer
 * sample. Plus the ring mechanics: order, replacement, wrap, clear.
 *
 * Then the fitted prediction (u_eye_history_get_fit): its rules by hand, and
 * its error against the two-sample one on synthetic motion with a known truth.
 * `tests_u_eye_history "[report]"` prints that whole comparison, the cases
 * where the fit is worse included.
 */

#include "catch_amalgamated.hpp"

#include "util/u_eye_history.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace {

constexpr int64_t kMs = 1000ll * 1000ll;

//! A stereo pair centred at x, both eyes at (x ± 0.032, y, z).
xrt_eye_positions
pair(float x, float y, float z, bool tracking = true, int64_t ts = 0)
{
	xrt_eye_positions e = {};
	e.count = 2;
	e.eyes[0] = {x - 0.032f, y, z};
	e.eyes[1] = {x + 0.032f, y, z};
	e.valid = true;
	e.is_tracking = tracking;
	e.timestamp_ns = ts;
	return e;
}

//! A 2x2 quad (the sim_display layout: the pair 32 mm below and above).
xrt_eye_positions
quad(float x, float y, float z)
{
	xrt_eye_positions e = pair(x, y, z);
	e.count = 4;
	e.eyes[0] = {x - 0.032f, y - 0.032f, z};
	e.eyes[1] = {x + 0.032f, y - 0.032f, z};
	e.eyes[2] = {x - 0.032f, y + 0.032f, z};
	e.eyes[3] = {x + 0.032f, y + 0.032f, z};
	return e;
}

struct Ring
{
	u_eye_history h;
	Ring()
	{
		u_eye_history_init(&h);
	}
	~Ring()
	{
		u_eye_history_destroy(&h);
	}
};

} // namespace

TEST_CASE("u_eye_history: empty ring reports EMPTY and leaves out untouched")
{
	Ring r;
	xrt_eye_positions out = pair(9.f, 9.f, 9.f);
	CHECK(u_eye_history_get(&r.h, 1000 * kMs, &out) == U_EYE_HISTORY_RESULT_EMPTY);
	CHECK(out.eyes[0].x == Catch::Approx(9.f - 0.032f));
	CHECK(u_eye_history_get_size(&r.h) == 0);
	CHECK_FALSE(u_eye_history_get_latest(&r.h, nullptr, nullptr));
}

TEST_CASE("u_eye_history: only valid, time-ordered samples are kept")
{
	Ring r;
	xrt_eye_positions invalid = pair(0.f, 0.1f, 0.6f);
	invalid.valid = false;
	CHECK_FALSE(u_eye_history_push(&r.h, &invalid, 100 * kMs));
	CHECK(u_eye_history_get_size(&r.h) == 0);

	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	CHECK(u_eye_history_push(&r.h, &a, 100 * kMs));
	// Older than the latest: rejected.
	CHECK_FALSE(u_eye_history_push(&r.h, &a, 90 * kMs));
	CHECK(u_eye_history_get_size(&r.h) == 1);
	// Same instant: replaces.
	xrt_eye_positions b = pair(0.05f, 0.1f, 0.6f);
	CHECK(u_eye_history_push(&r.h, &b, 100 * kMs));
	CHECK(u_eye_history_get_size(&r.h) == 1);
	int64_t ts = 0;
	xrt_eye_positions latest = {};
	REQUIRE(u_eye_history_get_latest(&r.h, &ts, &latest));
	CHECK(ts == 100 * kMs);
	CHECK(latest.eyes[0].x == Catch::Approx(0.05f - 0.032f));
}

TEST_CASE("u_eye_history: exact hit returns the sample as is")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = pair(0.1f, 0.1f, 0.6f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 116 * kMs);

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, 100 * kMs, &out) == U_EYE_HISTORY_RESULT_EXACT);
	CHECK(out.eyes[1].x == Catch::Approx(0.032f));
	CHECK(out.timestamp_ns == 100 * kMs);
	CHECK(out.valid);
	CHECK(out.is_tracking);

	CHECK(u_eye_history_get(&r.h, 116 * kMs, &out) == U_EYE_HISTORY_RESULT_EXACT);
	CHECK(out.eyes[1].x == Catch::Approx(0.132f));
	CHECK(out.timestamp_ns == 116 * kMs);
}

TEST_CASE("u_eye_history: between two samples the positions lerp per eye")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = pair(0.1f, 0.2f, 0.5f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	// A quarter of the way.
	CHECK(u_eye_history_get(&r.h, 105 * kMs, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK(out.count == 2);
	CHECK(out.eyes[0].x == Catch::Approx(0.025f - 0.032f));
	CHECK(out.eyes[0].y == Catch::Approx(0.125f));
	CHECK(out.eyes[0].z == Catch::Approx(0.575f));
	CHECK(out.eyes[1].x == Catch::Approx(0.025f + 0.032f));
	CHECK(out.timestamp_ns == 105 * kMs);
	CHECK(out.valid);
	CHECK(out.is_tracking);
	// Halfway.
	CHECK(u_eye_history_get(&r.h, 110 * kMs, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK(out.eyes[1].x == Catch::Approx(0.05f + 0.032f));
	CHECK(out.eyes[1].y == Catch::Approx(0.15f));
}

TEST_CASE("u_eye_history: a tracking-lost edge is never interpolated away")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f, /*tracking=*/true);
	xrt_eye_positions b = pair(0.1f, 0.1f, 0.6f, /*tracking=*/false);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, 101 * kMs, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK_FALSE(out.is_tracking); // the untracked side wins, even 1 ms in
	CHECK(out.valid);             // positions still valid (last known rule)
	CHECK(out.eyes[0].x == Catch::Approx(0.005f - 0.032f));

	// The other way round too.
	Ring r2;
	u_eye_history_push(&r2.h, &b, 100 * kMs);
	u_eye_history_push(&r2.h, &a, 120 * kMs);
	CHECK(u_eye_history_get(&r2.h, 119 * kMs, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK_FALSE(out.is_tracking);
}

TEST_CASE("u_eye_history: a view-count change between neighbours takes the newer sample")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = quad(0.1f, 0.1f, 0.6f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, 110 * kMs, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK(out.count == 4);
	CHECK(out.eyes[0].x == Catch::Approx(0.1f - 0.032f)); // the quad, unlerped
	CHECK(out.eyes[2].y == Catch::Approx(0.1f + 0.032f));
	CHECK(out.timestamp_ns == 110 * kMs);
	CHECK(out.is_tracking);
}

TEST_CASE("u_eye_history: past the latest the last velocity carries the pair forward")
{
	Ring r;
	// 0.1 m in 20 ms along x, -0.02 m along z.
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = pair(0.1f, 0.1f, 0.58f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, 130 * kMs, &out) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	CHECK(out.eyes[0].x == Catch::Approx(0.15f - 0.032f));
	CHECK(out.eyes[1].x == Catch::Approx(0.15f + 0.032f));
	CHECK(out.eyes[0].z == Catch::Approx(0.57f));
	CHECK(out.eyes[0].y == Catch::Approx(0.1f));
	CHECK(out.timestamp_ns == 130 * kMs);
	CHECK(out.valid);
	CHECK(out.is_tracking);
}

TEST_CASE("u_eye_history: extrapolation is capped at U_EYE_HISTORY_MAX_EXTRAPOLATE_NS and holds there")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = pair(0.1f, 0.1f, 0.6f); // 0.1 m / 20 ms = 5 m/s
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	// Exactly at the cap: +50 ms -> +0.25 m.
	CHECK(u_eye_history_get(&r.h, 170 * kMs, &out) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	CHECK(out.eyes[0].x == Catch::Approx(0.35f - 0.032f));
	CHECK(out.timestamp_ns == 170 * kMs);
	// Way past it (but under the max age): the SAME capped prediction, and the
	// timestamp says how far the answer really reaches.
	CHECK(u_eye_history_get(&r.h, 400 * kMs, &out) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	CHECK(out.eyes[0].x == Catch::Approx(0.35f - 0.032f));
	CHECK(out.timestamp_ns == 170 * kMs);
	CHECK(out.is_tracking);
}

TEST_CASE("u_eye_history: no usable velocity means the latest sample")
{
	xrt_eye_positions out = {};

	SECTION("single sample")
	{
		Ring r;
		xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
		u_eye_history_push(&r.h, &a, 100 * kMs);
		CHECK(u_eye_history_get(&r.h, 130 * kMs, &out) == U_EYE_HISTORY_RESULT_LATEST);
		CHECK(out.eyes[0].x == Catch::Approx(-0.032f));
		CHECK(out.timestamp_ns == 100 * kMs);
		CHECK(out.is_tracking);
	}
	SECTION("previous sample untracked (a frozen-to-live jump is not a velocity)")
	{
		Ring r;
		xrt_eye_positions a = pair(0.f, 0.1f, 0.6f, /*tracking=*/false);
		xrt_eye_positions b = pair(0.1f, 0.1f, 0.6f, /*tracking=*/true);
		u_eye_history_push(&r.h, &a, 100 * kMs);
		u_eye_history_push(&r.h, &b, 120 * kMs);
		CHECK(u_eye_history_get(&r.h, 130 * kMs, &out) == U_EYE_HISTORY_RESULT_LATEST);
		CHECK(out.eyes[0].x == Catch::Approx(0.1f - 0.032f));
		CHECK(out.is_tracking);
	}
	SECTION("count changed on the last two samples")
	{
		Ring r;
		xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
		xrt_eye_positions b = quad(0.1f, 0.1f, 0.6f);
		u_eye_history_push(&r.h, &a, 100 * kMs);
		u_eye_history_push(&r.h, &b, 120 * kMs);
		CHECK(u_eye_history_get(&r.h, 130 * kMs, &out) == U_EYE_HISTORY_RESULT_LATEST);
		CHECK(out.count == 4);
	}
}

TEST_CASE("u_eye_history: a stale ring answers last-known with is_tracking=false and valid kept")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = pair(0.1f, 0.1f, 0.6f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	// Just inside the max age: still an (capped) extrapolation.
	CHECK(u_eye_history_get(&r.h, 120 * kMs + U_EYE_HISTORY_MAX_AGE_NS, &out) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	// One ns past it: stale.
	CHECK(u_eye_history_get(&r.h, 120 * kMs + U_EYE_HISTORY_MAX_AGE_NS + 1, &out) == U_EYE_HISTORY_RESULT_STALE);
	CHECK(out.valid);
	CHECK_FALSE(out.is_tracking);
	CHECK(out.count == 2);
	CHECK(out.eyes[0].x == Catch::Approx(0.1f - 0.032f)); // last known, not extrapolated
	CHECK(out.timestamp_ns == 120 * kMs);                 // and it says how old it is
}

TEST_CASE("u_eye_history: a target before the oldest sample returns the oldest")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	xrt_eye_positions b = pair(0.1f, 0.1f, 0.6f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_push(&r.h, &b, 120 * kMs);

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, 50 * kMs, &out) == U_EYE_HISTORY_RESULT_BEFORE_OLDEST);
	CHECK(out.eyes[0].x == Catch::Approx(-0.032f));
	CHECK(out.timestamp_ns == 100 * kMs);
	CHECK(out.valid);
}

TEST_CASE("u_eye_history: the ring wraps, keeping the newest U_EYE_HISTORY_SIZE samples")
{
	Ring r;
	for (int i = 0; i < 3 * U_EYE_HISTORY_SIZE; i++) {
		xrt_eye_positions e = pair(0.001f * (float)i, 0.1f, 0.6f);
		CHECK(u_eye_history_push(&r.h, &e, (int64_t)i * kMs));
	}
	CHECK(u_eye_history_get_size(&r.h) == U_EYE_HISTORY_SIZE);
	const int last = 3 * U_EYE_HISTORY_SIZE - 1;
	const int oldest = last - (U_EYE_HISTORY_SIZE - 1);

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, (int64_t)last * kMs, &out) == U_EYE_HISTORY_RESULT_EXACT);
	CHECK(out.eyes[0].x == Catch::Approx(0.001f * (float)last - 0.032f));
	CHECK(u_eye_history_get(&r.h, (int64_t)oldest * kMs, &out) == U_EYE_HISTORY_RESULT_EXACT);
	CHECK(out.eyes[0].x == Catch::Approx(0.001f * (float)oldest - 0.032f));
	// Dropped samples are gone: before the oldest.
	CHECK(u_eye_history_get(&r.h, (int64_t)(oldest - 1) * kMs, &out) == U_EYE_HISTORY_RESULT_BEFORE_OLDEST);
	// And interpolation still lands in the right pair after the wrap.
	CHECK(u_eye_history_get(&r.h, (int64_t)oldest * kMs + kMs / 2, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK(out.eyes[0].x == Catch::Approx(0.001f * ((float)oldest + 0.5f) - 0.032f));
}

TEST_CASE("u_eye_history: clear empties the ring")
{
	Ring r;
	xrt_eye_positions a = pair(0.f, 0.1f, 0.6f);
	u_eye_history_push(&r.h, &a, 100 * kMs);
	u_eye_history_clear(&r.h);
	CHECK(u_eye_history_get_size(&r.h) == 0);
	xrt_eye_positions out = {};
	CHECK(u_eye_history_get(&r.h, 100 * kMs, &out) == U_EYE_HISTORY_RESULT_EMPTY);
	// Older timestamps are accepted again after a clear.
	CHECK(u_eye_history_push(&r.h, &a, 10 * kMs));
}

TEST_CASE("u_eye_history: result names")
{
	CHECK(std::string(u_eye_history_result_str(U_EYE_HISTORY_RESULT_STALE)) == "stale");
	CHECK(std::string(u_eye_history_result_str(U_EYE_HISTORY_RESULT_EXTRAPOLATED)) == "extrapolated");
}

TEST_CASE("u_eye_history: the clamped read never extrapolates past the newest sample")
{
	// The compositors read the ring only when a DP's target-time slot fails,
	// and its samples are already vendor-predicted: predicting them again
	// would double the horizon. So past the newest sample the clamped read
	// holds that sample (LATEST), where u_eye_history_get extrapolates.
	Ring r;
	const xrt_eye_positions a = pair(0.00f, 0.1f, 0.6f);
	const xrt_eye_positions b = pair(0.01f, 0.1f, 0.6f);
	REQUIRE(u_eye_history_push(&r.h, &a, 100 * kMs));
	REQUIRE(u_eye_history_push(&r.h, &b, 110 * kMs));

	xrt_eye_positions out = {};
	CHECK(u_eye_history_get_clamped(&r.h, 130 * kMs, &out) == U_EYE_HISTORY_RESULT_LATEST);
	CHECK(out.eyes[0].x == Catch::Approx(0.01f - 0.032f));
	CHECK(out.timestamp_ns == 110 * kMs);
	CHECK(out.is_tracking);
	CHECK(out.valid);

	// The extrapolating read moves on with the velocity (0.01 m / 10 ms).
	xrt_eye_positions ext = {};
	CHECK(u_eye_history_get(&r.h, 130 * kMs, &ext) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	CHECK(ext.eyes[0].x == Catch::Approx(0.03f - 0.032f).margin(1e-5f));

	// Between samples, interpolation is unchanged.
	CHECK(u_eye_history_get_clamped(&r.h, 105 * kMs, &out) == U_EYE_HISTORY_RESULT_INTERPOLATED);
	CHECK(out.eyes[0].x == Catch::Approx(0.005f - 0.032f).margin(1e-5f));

	// Stale is still stale: last known, not tracking.
	CHECK(u_eye_history_get_clamped(&r.h, 110 * kMs + U_EYE_HISTORY_MAX_AGE_NS + 1, &out) ==
	      U_EYE_HISTORY_RESULT_STALE);
	CHECK_FALSE(out.is_tracking);
	CHECK(out.valid);

	// Empty is empty.
	Ring e;
	CHECK(u_eye_history_get_clamped(&e.h, 1, &out) == U_EYE_HISTORY_RESULT_EMPTY);
}


/*
 *
 * The fitted prediction: its rules, by hand.
 *
 */

namespace {

//! The midpoint of a pair.
xrt_eye_position
mid(const xrt_eye_positions &e)
{
	return {(e.eyes[0].x + e.eyes[1].x) / 2, (e.eyes[0].y + e.eyes[1].y) / 2, (e.eyes[0].z + e.eyes[1].z) / 2};
}

bool
same(const xrt_eye_positions &a, const xrt_eye_positions &b)
{
	bool eq = a.count == b.count && a.valid == b.valid && a.is_tracking == b.is_tracking &&
	          a.timestamp_ns == b.timestamp_ns;
	for (uint32_t i = 0; eq && i < a.count; i++) {
		eq = a.eyes[i].x == b.eyes[i].x && a.eyes[i].y == b.eyes[i].y && a.eyes[i].z == b.eyes[i].z;
	}
	return eq;
}

//! The fit's midpoint @p lead_ms past the newest sample of @p r.
xrt_eye_position
fit_ahead(Ring &r, double lead_ms)
{
	int64_t ts = 0;
	REQUIRE(u_eye_history_get_latest(&r.h, &ts, nullptr));
	xrt_eye_positions out = {};
	u_eye_history_get_fit(&r.h, ts + (int64_t)(lead_ms * (double)kMs), &out);
	return mid(out);
}

} // namespace

TEST_CASE("u_eye_history fit: only targets past the newest sample differ from the other reads")
{
	Ring r;
	for (int i = 0; i < 8; i++) {
		xrt_eye_positions e = pair(0.002f * (float)(i * i), 0.1f, 0.6f - 0.001f * (float)i, i != 2);
		u_eye_history_push(&r.h, &e, 100 * kMs + i * 33 * kMs);
	}
	const int64_t newest = 100 * kMs + 7 * 33 * kMs;
	for (int64_t t = 50 * kMs; t <= newest; t += kMs / 2) {
		xrt_eye_positions a = {}, b = {}, c = {};
		const auto ra = u_eye_history_get(&r.h, t, &a);
		const auto rb = u_eye_history_get_fit(&r.h, t, &b);
		const auto rc = u_eye_history_get_clamped(&r.h, t, &c);
		REQUIRE(ra == rb);
		REQUIRE(ra == rc);
		REQUIRE(same(a, b));
		REQUIRE(same(a, c));
	}
	xrt_eye_positions a = {}, b = {};
	CHECK(u_eye_history_get(&r.h, newest + U_EYE_HISTORY_MAX_AGE_NS + 1, &a) == U_EYE_HISTORY_RESULT_STALE);
	CHECK(u_eye_history_get_fit(&r.h, newest + U_EYE_HISTORY_MAX_AGE_NS + 1, &b) == U_EYE_HISTORY_RESULT_STALE);
	CHECK(same(a, b));
	CHECK_FALSE(b.is_tracking);

	Ring e;
	CHECK(u_eye_history_get_fit(&e.h, 1, &b) == U_EYE_HISTORY_RESULT_EMPTY);
}

TEST_CASE("u_eye_history fit: steady motion is carried exactly, whatever the sample times")
{
	// The slope is over capture TIME: uneven stamps on a straight path still
	// give the true velocity. By sample index they would not.
	Ring r;
	const int64_t ts[] = {0, 21, 70, 95, 141, 160}; // ms
	auto x = [](double ms) { return 0.3 * ms * 1e-3; };
	auto z = [](double ms) { return 0.6 - 0.2 * ms * 1e-3; };
	for (int64_t t : ts) {
		xrt_eye_positions e = pair((float)x((double)t), 0.1f, (float)z((double)t));
		u_eye_history_push(&r.h, &e, 1000 * kMs + t * kMs);
	}
	for (double lead : {1.0, 10.0, 25.0, 40.0}) {
		const xrt_eye_position m = fit_ahead(r, lead);
		CHECK(m.x == Catch::Approx(x(160 + lead)).margin(1e-6));
		CHECK(m.y == Catch::Approx(0.1).margin(1e-6));
		CHECK(m.z == Catch::Approx(z(160 + lead)).margin(1e-6));
	}
	// The timestamp is the target while the motion is carried in full.
	xrt_eye_positions out = {};
	CHECK(u_eye_history_get_fit(&r.h, 1190 * kMs, &out) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	CHECK(out.timestamp_ns == 1190 * kMs);
	CHECK(out.is_tracking);
	CHECK(out.valid);
}

TEST_CASE("u_eye_history fit: continuous in the target time, from the newest sample to stale")
{
	Ring r;
	for (int i = 0; i < 6; i++) {
		xrt_eye_positions e = pair(0.02f * (float)i, 0.1f, 0.6f); // 0.6 m/s
		u_eye_history_push(&r.h, &e, 100 * kMs + i * 33 * kMs);
	}
	const int64_t newest = 100 * kMs + 5 * 33 * kMs;
	const float x0 = 0.1f;
	// 0.1 ms at 0.6 m/s is 0.06 mm; allow the fade its own slope, nothing more.
	const int64_t step = kMs / 10;
	float prev = x0, top = x0, prev_slope = 0.06e-3f;
	for (int64_t t = newest + step; t <= newest + U_EYE_HISTORY_MAX_AGE_NS + 2 * step; t += step) {
		xrt_eye_positions out = {};
		u_eye_history_get_fit(&r.h, t, &out);
		const float x = mid(out).x;
		REQUIRE(std::fabs(x - prev) < 0.07e-3f);
		// No corner either: the slope never changes abruptly (the old cap did, by all of it).
		REQUIRE(std::fabs((x - prev) - prev_slope) < 0.004e-3f);
		prev_slope = x - prev;
		prev = x;
		top = std::max(top, x);
	}
	CHECK(prev == Catch::Approx(x0).margin(1e-6));
	const float speed = 0.02f / 0.033f;
	CHECK(top - x0 > speed * 0.060f);
	CHECK(top - x0 < speed * 0.070f + 1e-6f);
}

TEST_CASE("u_eye_history fit: a head that just stopped or turned is not carried on")
{
	// The line still slopes the old way; the newest motion says otherwise.
	for (float back : {0.0f, 0.002f, 0.02f}) {
		Ring r;
		for (int i = 0; i < 6; i++) {
			xrt_eye_positions e = pair(0.01f * (float)i, 0.1f, 0.6f);
			u_eye_history_push(&r.h, &e, 100 * kMs + i * 33 * kMs);
		}
		CHECK(fit_ahead(r, 40).x > 0.05f + 0.01f);
		xrt_eye_positions e = pair(0.05f - back, 0.1f, 0.6f);
		u_eye_history_push(&r.h, &e, 100 * kMs + 6 * 33 * kMs);
		CHECK(fit_ahead(r, 40).x <= 0.05f - back + 1e-6f);
		if (back < 0.01f) { // the line has not turned yet: hold
			CHECK(fit_ahead(r, 40).x == Catch::Approx(0.05f - back).margin(1e-6));
		}
	}
}

TEST_CASE("u_eye_history fit: speed and distance limits")
{
	Ring r;
	for (int i = 0; i < 6; i++) {
		xrt_eye_positions e = pair(0.1f * (float)i, 0.1f, 0.6f - 0.05f * (float)i);
		u_eye_history_push(&r.h, &e, 100 * kMs + i * 20 * kMs); // 5.6 m/s
	}
	const xrt_eye_position at0 = fit_ahead(r, 0.0);
	auto dist = [&](double lead) {
		const xrt_eye_position m = fit_ahead(r, lead);
		return std::sqrt(std::pow(m.x - at0.x, 2) + std::pow(m.y - at0.y, 2) + std::pow(m.z - at0.z, 2));
	};
	CHECK(dist(10) == Catch::Approx(U_EYE_HISTORY_FIT_MAX_SPEED_M_S * 0.010).margin(1e-6));
	double most = 0;
	for (double l = 0; l < 500; l += 1) {
		most = std::max(most, dist(l));
	}
	CHECK(most == Catch::Approx(U_EYE_HISTORY_FIT_MAX_DISTANCE_M).margin(1e-6));
	// Limited, not redirected.
	const xrt_eye_position m = fit_ahead(r, 80);
	CHECK((m.z - at0.z) / (m.x - at0.x) == Catch::Approx(-0.5).margin(1e-3));
}

TEST_CASE("u_eye_history fit: the eye separation is the newest sample's, at every lead")
{
	// The two eyes jitter independently: predicted per eye, their separation
	// would jitter 2.5 times as much. Here it must not change at all.
	std::mt19937 gen(5);
	auto j = [&] { return ((float)(gen() % 2001) - 1000.0f) * 3e-6f; }; // +-3 mm
	Ring r;
	xrt_eye_positions e = {};
	for (int i = 0; i < 12; i++) {
		e = pair(0.004f * (float)i, 0.1f, 0.6f);
		for (int k = 0; k < 2; k++) {
			e.eyes[k].x += j();
			e.eyes[k].y += j();
			e.eyes[k].z += j();
		}
		u_eye_history_push(&r.h, &e, 100 * kMs + i * 33 * kMs);
	}
	for (int lead = 1; lead < 500; lead += 7) {
		xrt_eye_positions out = {};
		u_eye_history_get_fit(&r.h, 100 * kMs + 11 * 33 * kMs + lead * kMs, &out);
		CHECK(out.eyes[1].x - out.eyes[0].x == Catch::Approx(e.eyes[1].x - e.eyes[0].x).margin(2e-7));
		CHECK(out.eyes[1].y - out.eyes[0].y == Catch::Approx(e.eyes[1].y - e.eyes[0].y).margin(2e-7));
		CHECK(out.eyes[1].z - out.eyes[0].z == Catch::Approx(e.eyes[1].z - e.eyes[0].z).margin(2e-7));
	}

	// Any layout moves as one.
	Ring q;
	for (int i = 0; i < 5; i++) {
		xrt_eye_positions f = quad(0.01f * (float)i, 0.1f, 0.6f);
		u_eye_history_push(&q.h, &f, 100 * kMs + i * 33 * kMs);
	}
	xrt_eye_positions out = {};
	CHECK(u_eye_history_get_fit(&q.h, 262 * kMs, &out) == U_EYE_HISTORY_RESULT_EXTRAPOLATED);
	const xrt_eye_positions ref = quad(0.04f + 0.01f * 30.0f / 33.0f, 0.1f, 0.6f);
	REQUIRE(out.count == 4);
	for (int k = 0; k < 4; k++) {
		CHECK(out.eyes[k].x == Catch::Approx(ref.eyes[k].x).margin(1e-6));
		CHECK(out.eyes[k].y == Catch::Approx(ref.eyes[k].y).margin(1e-6));
	}
}

TEST_CASE("u_eye_history fit: the window restarts at a loss, a gap and a layout change")
{
	// Fast motion before the break, a still head after it: nothing of the
	// motion may leak into the prediction.
	auto after = [](int64_t break_ms, bool loss, bool layout) {
		Ring r;
		for (int i = 0; i < 6; i++) {
			xrt_eye_positions e =
			    layout ? quad(0.03f * (float)i, 0.1f, 0.6f) : pair(0.03f * (float)i, 0.1f, 0.6f);
			u_eye_history_push(&r.h, &e, i * 33 * kMs);
		}
		int64_t t = 5 * 33 * kMs;
		if (loss) {
			xrt_eye_positions e = pair(0.2f, 0.1f, 0.6f, false);
			u_eye_history_push(&r.h, &e, t + 10 * kMs);
		}
		t += break_ms * kMs;
		// One sample after the break: no motion known, the sample itself.
		xrt_eye_positions e = pair(-0.1f, 0.1f, 0.6f);
		u_eye_history_push(&r.h, &e, t);
		xrt_eye_positions out = {};
		CHECK(u_eye_history_get_fit(&r.h, t + 40 * kMs, &out) == U_EYE_HISTORY_RESULT_LATEST);
		CHECK(mid(out).x == Catch::Approx(-0.1f).margin(1e-7));
		CHECK(out.timestamp_ns == t);
		CHECK(out.is_tracking);
		// More: still.
		for (int i = 1; i < 3; i++) {
			u_eye_history_push(&r.h, &e, t + i * 33 * kMs);
			CHECK(fit_ahead(r, 40).x == Catch::Approx(-0.1f).margin(1e-7));
		}
	};
	after(33, true, false);
	after(151, false, false);
	after(33, false, true);

	// Just inside the gap limit it is one motion.
	Ring r;
	xrt_eye_positions a = pair(0.0f, 0.1f, 0.6f), b = pair(0.03f, 0.1f, 0.6f);
	u_eye_history_push(&r.h, &a, 0);
	u_eye_history_push(&r.h, &b, 150 * kMs);
	CHECK(fit_ahead(r, 30).x == Catch::Approx(0.03 + 0.5 * 0.2 * 0.030).margin(1e-6)); // two samples: half

	// Not tracking now: the last known position, never a prediction.
	xrt_eye_positions lost = pair(0.05f, 0.1f, 0.6f, false);
	u_eye_history_push(&r.h, &lost, 180 * kMs);
	xrt_eye_positions out = {};
	CHECK(u_eye_history_get_fit(&r.h, 200 * kMs, &out) == U_EYE_HISTORY_RESULT_LATEST);
	CHECK(mid(out).x == Catch::Approx(0.05f).margin(1e-7));
	CHECK_FALSE(out.is_tracking);
}

TEST_CASE("u_eye_history fit: the answer depends on the samples and the target only")
{
	// Two rings with the same samples, one asked thousands of times in between
	// and in a scrambled order, one asked once. And a third that only ever saw
	// the newest 16 (what a reader that attaches late finds on the pose page).
	std::mt19937 gen(9);
	auto n = [&] { return ((float)(gen() % 2001) - 1000.0f) * 2e-6f; };
	std::vector<std::pair<int64_t, xrt_eye_positions>> in;
	int64_t t = 0;
	for (int i = 0; i < 60; i++) {
		t += 8 * kMs + (int64_t)(gen() % 3000) * 1000;
		in.push_back({t, pair(0.05f * std::sin((float)i * 0.1f) + n(), 0.1f + n(), 0.6f + n())});
	}
	Ring asked, quiet, late;
	for (size_t i = 0; i < in.size(); i++) {
		u_eye_history_push(&asked.h, &in[i].second, in[i].first);
		for (int k = 0; k < 50; k++) {
			xrt_eye_positions x = {};
			u_eye_history_get_fit(&asked.h, (int64_t)(gen() % 700) * kMs, &x);
		}
		u_eye_history_push(&quiet.h, &in[i].second, in[i].first);
		if (i + 16 >= in.size()) {
			u_eye_history_push(&late.h, &in[i].second, in[i].first);
		}
	}
	for (int lead : {80, 5, 300, 41, 0, 160, 16}) {
		xrt_eye_positions a = {}, b = {}, c = {};
		u_eye_history_get_fit(&asked.h, t + lead * kMs, &a);
		u_eye_history_get_fit(&quiet.h, t + lead * kMs, &b);
		u_eye_history_get_fit(&late.h, t + lead * kMs, &c);
		CHECK(same(a, b));
		CHECK(same(a, c));
	}
}


/*
 *
 * The fitted prediction against the two-sample one, on motion with a known
 * truth. Millimetres.
 *
 */

namespace {

struct Motion
{
	const char *name;
	std::function<double(double)> x; //!< metres at t seconds
	std::function<bool(double)> tracked;
	std::function<double(double)> error; //!< what the tracker adds beyond noise
	//! Judge only targets for which this holds (NULL: all).
	std::function<bool(double)> judged;
};

double
ramp_stop(double t) // 0.3 m/s for 1 s, then still for 1 s, out and back
{
	const double p = std::fmod(t, 4.0);
	return p < 1 ? 0.3 * p : p < 2 ? 0.3 : p < 3 ? 0.3 * (3 - p) : 0.0;
}

std::vector<Motion>
motions()
{
	const double tau = 2 * 3.14159265358979323846;
	auto always = [](double) { return true; };
	auto none = [](double) { return 0.0; };
	auto sine = [tau](double a, double hz) { return [=](double t) { return a * std::sin(tau * hz * t); }; };
	auto phase = [](double t, double from, double to) {
		const double p = std::fmod(t, 2.0);
		return p >= from && p < to;
	};
	return {
	    {"still", [](double) { return 0.0; }, always, none, nullptr},
	    {"sine 0.25 Hz 100 mm", sine(0.10, 0.25), always, none, nullptr},
	    {"sine 0.5 Hz 80 mm", sine(0.08, 0.5), always, none, nullptr},
	    {"sine 1 Hz 50 mm", sine(0.05, 1), always, none, nullptr},
	    {"sine 2 Hz 20 mm", sine(0.02, 2), always, none, nullptr},
	    // The first 200 ms after a 0.3 m/s motion stops dead.
	    {"sudden stop", ramp_stop, always, none, [=](double t) { return phase(t, 1.0, 1.2); }},
	    // The first 200 ms after 0.3 m/s turns into -0.3 m/s.
	    {"reversal", [](double t) { return 0.3 * std::fabs(std::fmod(t, 2.0) - 1.0); }, always, none,
	     [=](double t) { return phase(t, 0.0, 0.2) || phase(t, 1.0, 1.2); }},
	    // 10 mm wrong for one frame in every 2 s; judged for the 300 ms around it.
	    {"one-frame outlier", [](double) { return 0.0; }, always, nullptr,
	     [=](double t) { return phase(t, 1.0, 1.3); }},
	    // A blink as a detector may report it: a 10 mm excursion over 250 ms.
	    {"blink excursion", [](double) { return 0.0; }, always,
	     [=](double t) {
		     const double p = std::fmod(t, 2.0) - 1.0;
		     return p > 0 && p < 0.25 ? 0.010 * std::sin(tau / 2 * p / 0.25) : 0.0;
	     },
	     [=](double t) { return phase(t, 1.0, 1.4); }},
	    // Not tracked for 0.4 s; back 80 mm away and moving. The first 200 ms.
	    {"loss and return",
	     [](double t) { return std::fmod(t, 2.0) < 1.2 ? 0.0 : 0.08 + 0.1 * (std::fmod(t, 2.0) - 1.2); },
	     [=](double t) { return !phase(t, 0.8, 1.2); }, none, [=](double t) { return phase(t, 1.25, 1.45); }},
	};
}

struct Score
{
	double hold = 0, two = 0, fit = 0;   //!< RMS error against the truth at the target
	double step_two = 0, step_fit = 0;   //!< RMS change of the answer for one target when a sample arrives
	double worst_two = 0, worst_fit = 0; //!< largest error
};

/*!
 * Samples at @p fps with +-10% timing jitter and Gaussian noise of @p sd,
 * asked for @p leads_ms past each newest sample. @p depth runs the same motion
 * on z instead of x. Own Gaussian: std::normal_distribution differs per library.
 */
Score
score(const Motion &m, double fps, double sd, const std::vector<int> &leads_ms, bool depth)
{
	std::mt19937 gen(42);
	auto uni = [&] { return ((double)gen() + 0.5) / 4294967296.0; };
	auto gauss = [&] {
		const double a = uni(); // two statements: the order of the draws must not depend on the compiler
		const double b = uni();
		return std::sqrt(-2 * std::log(a)) * std::cos(6.283185307179586 * b);
	};
	auto put = [&](double v, bool tracking) {
		return depth ? pair(0.f, 0.1f, (float)(0.6 + v), tracking) : pair((float)v, 0.1f, 0.6f, tracking);
	};
	auto get = [&](const xrt_eye_positions &e) { return depth ? (double)mid(e).z - 0.6 : (double)mid(e).x; };

	Ring r;
	Score s;
	size_t n = 0, steps = 0;
	int outlier_done = -1;
	for (int i = 0; i < (int)(40 * fps); i++) {
		const double t = ((double)i + 0.2 * (uni() - 0.5)) / fps + 0.05;
		double v = m.x(t) + sd * gauss();
		if (m.error) {
			v += m.error(t);
		} else if (std::fmod(t, 2.0) >= 1.0 && outlier_done != (int)(t / 2)) {
			outlier_done = (int)(t / 2);
			v += 0.010;
		}
		const int64_t ts = (int64_t)(t * 1e9);
		const xrt_eye_positions e = put(v, m.tracked(t));

		const int64_t next = ts + 40 * kMs;
		xrt_eye_positions b2 = {}, bf = {}, a2 = {}, af = {};
		const bool warm = i > 12;
		if (warm) {
			u_eye_history_get(&r.h, next, &b2);
			u_eye_history_get_fit(&r.h, next, &bf);
		}
		REQUIRE(u_eye_history_push(&r.h, &e, ts));
		if (!warm || !m.tracked(t)) {
			continue;
		}
		if (!m.judged || m.judged(t)) {
			u_eye_history_get(&r.h, next, &a2);
			u_eye_history_get_fit(&r.h, next, &af);
			s.step_two += std::pow(get(a2) - get(b2), 2);
			s.step_fit += std::pow(get(af) - get(bf), 2);
			steps++;
		}
		for (int lead : leads_ms) {
			const double at = t + lead * 1e-3;
			if (m.judged && !m.judged(at)) {
				continue;
			}
			xrt_eye_positions h = {}, two = {}, fit = {};
			u_eye_history_get_clamped(&r.h, ts + lead * kMs, &h);
			u_eye_history_get(&r.h, ts + lead * kMs, &two);
			u_eye_history_get_fit(&r.h, ts + lead * kMs, &fit);
			const double truth = m.x(at);
			s.hold += std::pow(get(h) - truth, 2);
			s.two += std::pow(get(two) - truth, 2);
			s.fit += std::pow(get(fit) - truth, 2);
			s.worst_two = std::max(s.worst_two, std::fabs(get(two) - truth));
			s.worst_fit = std::max(s.worst_fit, std::fabs(get(fit) - truth));
			n++;
		}
	}
	REQUIRE(n > 0);
	REQUIRE(steps > 0);
	for (double *v : {&s.hold, &s.two, &s.fit}) {
		*v = 1e3 * std::sqrt(*v / (double)n);
	}
	for (double *v : {&s.step_two, &s.step_fit}) {
		*v = 1e3 * std::sqrt(*v / (double)steps);
	}
	s.worst_two *= 1e3;
	s.worst_fit *= 1e3;
	return s;
}

const std::vector<int> kLeads = {0, 10, 20, 30, 40, 50, 60, 70, 80};
constexpr double kNoiseXy = 0.001; //!< metres
constexpr double kNoiseZ = 0.005;

const Motion &
motion(const char *name)
{
	static const std::vector<Motion> all = motions();
	for (const Motion &m : all) {
		if (std::strcmp(m.name, name) == 0) {
			return m;
		}
	}
	FAIL("no motion " << name);
	return all[0];
}

} // namespace

TEST_CASE("u_eye_history fit: steadier than two samples on a still or slow head")
{
	const struct
	{
		const char *motion;
		double x15, x30, x60, z15, z30, z60; //!< most the fit's error may be, as a share of the two-sample one
	} cases[] = {
	    {"still", 0.90, 0.70, 0.45, 0.80, 0.60, 0.35},
	    {"sine 0.25 Hz 100 mm", 0.90, 0.80, 0.55, 0.90, 0.65, 0.40},
	    {"sine 0.5 Hz 80 mm", 0.95, 0.90, 0.65, 0.95, 0.70, 0.45},
	    {"one-frame outlier", 0.90, 0.70, 0.40, 0.80, 0.55, 0.35},
	};
	for (const auto &c : cases) {
		const double lim[2][3] = {{c.x15, c.x30, c.x60}, {c.z15, c.z30, c.z60}};
		for (int depth = 0; depth < 2; depth++) {
			for (int f = 0; f < 3; f++) {
				const double fps = 15.0 * (1 << f);
				const Score s =
				    score(motion(c.motion), fps, depth ? kNoiseZ : kNoiseXy, kLeads, depth != 0);
				INFO(c.motion << (depth ? " z " : " x ") << fps << " fps: two-sample " << s.two
				              << " fit " << s.fit);
				CHECK(s.fit < lim[depth][f] * s.two);
				CHECK(s.step_fit < s.step_two); // and each new sample moves the answer less
				if (std::string(c.motion) != "one-frame outlier" && std::string(c.motion) != "still") {
					CHECK(s.fit < s.hold); // still better than not predicting
				}
			}
		}
	}
}

TEST_CASE("u_eye_history fit: the price on fast motion, stops and reversals is bounded")
{
	// Where a longer window loses to two samples. Not to be mistaken for a
	// gain: the limits only keep it from growing unnoticed.
	const struct
	{
		const char *motion;
		double x, z;
	} cases[] = {
	    {"sine 1 Hz 50 mm", 1.20, 1.10}, {"sine 2 Hz 20 mm", 1.30, 1.10}, {"sudden stop", 1.30, 1.05},
	    {"reversal", 1.25, 1.18},        {"blink excursion", 1.05, 1.0},  {"loss and return", 1.12, 1.0},
	};
	for (const auto &c : cases) {
		for (int depth = 0; depth < 2; depth++) {
			for (double fps : {15.0, 30.0, 60.0}) {
				const Score s =
				    score(motion(c.motion), fps, depth ? kNoiseZ : kNoiseXy, kLeads, depth != 0);
				INFO(c.motion << (depth ? " z " : " x ") << fps << " fps: two-sample " << s.two
				              << " fit " << s.fit);
				CHECK(s.fit < (depth ? c.z : c.x) * s.two);
			}
		}
	}
}

TEST_CASE("u_eye_history fit: one wrong sample is not blown up, in depth least of all")
{
	auto overshoot = [](bool depth, bool fit) {
		Ring r;
		double worst = 0;
		for (int i = 0; i < 20; i++) {
			const float d = i == 10 ? 0.010f : 0.0f;
			xrt_eye_positions e = depth ? pair(0.f, 0.1f, 0.6f + d) : pair(d, 0.1f, 0.6f);
			u_eye_history_push(&r.h, &e, i * 33 * kMs);
			for (int lead = 0; lead <= 80; lead++) {
				xrt_eye_positions o = {};
				(fit ? u_eye_history_get_fit : u_eye_history_get)(&r.h, (i * 33 + lead) * kMs, &o);
				worst = std::max(worst, std::fabs(depth ? (double)mid(o).z - 0.6 : (double)mid(o).x));
			}
		}
		return worst / 0.010;
	};
	CHECK(overshoot(false, false) > 2.4); // the two-sample velocity: 1 + 50 / 33
	CHECK(overshoot(true, false) > 2.4);
	CHECK(overshoot(false, true) < 1.75);
	CHECK(overshoot(true, true) < 1.5);
}

TEST_CASE("u_eye_history fit: old against new, every case", "[.][report]")
{
	for (bool depth : {false, true}) {
		std::printf(
		    "\n%s, noise %.0f mm, leads 0-80 ms: RMS error in mm (worst); step = change when a sample "
		    "arrives\n%-22s %4s %7s %15s %15s %7s %7s\n",
		    depth ? "z" : "x", 1e3 * (depth ? kNoiseZ : kNoiseXy), "case", "fps", "hold", "two-sample", "fit",
		    "step2", "stepF");
		for (const Motion &m : motions()) {
			for (double fps : {15.0, 30.0, 60.0}) {
				const Score s = score(m, fps, depth ? kNoiseZ : kNoiseXy, kLeads, depth);
				std::printf("%-22s %4.0f %7.1f %7.1f (%5.1f) %7.1f (%5.1f) %7.1f %7.1f%s\n", m.name,
				            fps, s.hold, s.two, s.worst_two, s.fit, s.worst_fit, s.step_two, s.step_fit,
				            s.fit > s.two * 1.02 ? "  WORSE" : "");
			}
		}
	}
	std::printf("\nx at 30 fps per lead: two-sample / fit RMS mm\n%-22s", "case");
	for (int l : kLeads) {
		std::printf(" %9d", l);
	}
	for (const Motion &m : motions()) {
		std::printf("\n%-22s", m.name);
		for (int l : kLeads) {
			const Score s = score(m, 30, kNoiseXy, {l}, false);
			std::printf(" %4.1f/%4.1f", s.two, s.fit);
		}
	}
	std::printf("\n");
}
