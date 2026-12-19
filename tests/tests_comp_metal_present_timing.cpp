// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the Metal compositor's present feedback arithmetic
 *         (#206 on macOS): host time -> monotonic, the screen's refresh rate,
 *         and the predictor fed the way comp_metal_compositor.m feeds it.
 */

#include "catch_amalgamated.hpp"

#include "metal/comp_metal_present_timing.h"
#include "util/comp_weave_present_feedback.h"

#include <cmath>
#include <cstdint>
#include <limits>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t S = 1000ULL * MS;

TEST_CASE("metal present timing: host time maps through one simultaneous sample")
{
	// The monotonic clock counts sleep, mach time does not: the epochs differ
	// by hours. Only the distance between the present and the sample matters.
	const double host_now = 5000.25;           // s since boot, minus sleep
	const uint64_t mono_now = 9000ULL * S + 7; // ns, sleep included
	CHECK(comp_metal_host_to_monotonic_ns(host_now - 0.004, host_now, mono_now) == mono_now - 4 * MS);
	CHECK(comp_metal_host_to_monotonic_ns(host_now, host_now, mono_now) == mono_now);
	// A present stamped just after the sample (handler raced the read).
	CHECK(comp_metal_host_to_monotonic_ns(host_now + 0.0005, host_now, mono_now) == mono_now + MS / 2);
}

TEST_CASE("metal present timing: sub-microsecond rounding stays within a nanosecond")
{
	const double host_now = 123456.0;
	const uint64_t mono_now = 777ULL * S;
	const double age = 0.016666666; // one 60 Hz period
	const uint64_t got = comp_metal_host_to_monotonic_ns(host_now - age, host_now, mono_now);
	const uint64_t want = mono_now - 16666666ULL;
	// The subtraction happens in double at ~1e5 s magnitude: ~1e-11 s of
	// representation error, far below a nanosecond of the ~ms age.
	CHECK((got > want ? got - want : want - got) <= 2);
}

TEST_CASE("metal present timing: nothing to convert")
{
	const uint64_t mono = 100ULL * S;
	CHECK(comp_metal_host_to_monotonic_ns(0.0, 10.0, mono) == 0);  // never shown
	CHECK(comp_metal_host_to_monotonic_ns(-1.0, 10.0, mono) == 0); // bogus
	CHECK(comp_metal_host_to_monotonic_ns(std::nan(""), 10.0, mono) == 0);
	CHECK(comp_metal_host_to_monotonic_ns(5.0, std::nan(""), mono) == 0);
	CHECK(comp_metal_host_to_monotonic_ns(5.0, 0.0, mono) == 0);
	CHECK(comp_metal_host_to_monotonic_ns(5.0, 10.0, 0) == 0);
	// Older than a second (or a second in the future): not this frame's.
	CHECK(comp_metal_host_to_monotonic_ns(8.5, 10.0, mono) == 0);
	CHECK(comp_metal_host_to_monotonic_ns(11.5, 10.0, mono) == 0);
	CHECK(comp_metal_host_to_monotonic_ns(std::numeric_limits<double>::infinity(), 10.0, mono) == 0);
	// The result would not be a positive time.
	CHECK(comp_metal_host_to_monotonic_ns(9.5, 10.0, 400 * MS) == 0);
}

TEST_CASE("metal present timing: refresh rate pick")
{
	CHECK(comp_metal_pick_refresh_hz(59.94, 60.0) == Catch::Approx(59.94)); // the mode's rate wins
	CHECK(comp_metal_pick_refresh_hz(0.0, 120.0) == Catch::Approx(120.0));  // built-in panel: mode says 0
	CHECK(comp_metal_pick_refresh_hz(0.0, 0.0) == Catch::Approx(60.0));     // nothing known
	CHECK(comp_metal_pick_refresh_hz(1000.0, 0.0) == Catch::Approx(60.0));  // a bad read is not a rate
	CHECK(comp_metal_pick_refresh_hz(-5.0, 75.0) == Catch::Approx(75.0));
	CHECK(comp_metal_pick_refresh_hz(std::nan(""), std::nan("")) == Catch::Approx(60.0));
	CHECK(comp_metal_pick_refresh_hz(24.0, 0.0) == Catch::Approx(24.0));
}

/*
 * The predictor fed exactly as the compositor feeds it: weave starts stamped
 * on the monotonic clock, present times read on the host clock (another epoch)
 * and converted in a handler that runs a few ms after each present. Every
 * frame lands on the second vsync after its weave: the horizon handed to the
 * DP must be that vsync, in monotonic time.
 */
TEST_CASE("metal present timing: predictor horizon from host-clock presents")
{
	const uint64_t P = 16666667ULL; // 60 Hz
	const uint64_t mono_epoch = 50000ULL * S;
	const double host_epoch = 1234.5; // host time at mono_epoch
	auto host_of = [&](uint64_t mono) { return host_epoch + (double)(mono - mono_epoch) / 1e9; };

	comp_weave_pf pf;
	comp_weave_pf_reset(&pf);
	uint64_t seq = 0;
	const uint64_t phase = 3 * MS; // weave starts 3 ms after a vsync
	uint64_t last_horizon = 0;
	for (int i = 0; i < 120; i++) {
		const uint64_t vsync = mono_epoch + (uint64_t)i * P;
		const uint64_t start = vsync + phase;
		const comp_weave_pf_statement all = comp_weave_pf_state_all(&pf, start, start, false, 200 * MS);
		const uint64_t stated = all.scanout_ns[COMP_WEAVE_PF_GRID];
		last_horizon = stated > start ? stated - start : 0;
		seq++;
		comp_weave_pf_record_weave(&pf, seq, start, stated, &all, false);

		// Presented on the second vsync after the weave start; the handler
		// runs 2.5 ms later and samples both clocks.
		const uint64_t present_mono = vsync + 2 * P;
		const uint64_t handler_mono = present_mono + 2500 * 1000;
		const uint64_t present_ns =
		    comp_metal_host_to_monotonic_ns(host_of(present_mono), host_of(handler_mono), handler_mono);
		REQUIRE(present_ns != 0);
		const uint64_t err = present_ns > present_mono ? present_ns - present_mono : present_mono - present_ns;
		REQUIRE(err <= 1000); // well under a microsecond in practice
		// Reports arrive after later weaves were recorded: report a frame two back.
		if (seq > 2) {
			const uint64_t f = seq - 2;
			const uint64_t fv = mono_epoch + (f - 1) * P;
			const uint64_t pm = fv + 2 * P;
			const uint64_t hm = pm + 2500 * 1000;
			CHECK(comp_weave_pf_report(
			          &pf, f, (int64_t)comp_metal_host_to_monotonic_ns(host_of(pm), host_of(hm), hm), hm) ==
			      COMP_WEAVE_PF_ACCEPTED);
		}
	}
	// Two periods minus the 3 ms phase: the vsync this weave will make.
	const uint64_t want = 2 * P - phase;
	CHECK(last_horizon + 2000 >= want);
	CHECK(last_horizon <= want + 2000);
	CHECK(pf.grid.period_ns + 1000 >= P);
	CHECK(pf.grid.period_ns <= P + 1000);
}
