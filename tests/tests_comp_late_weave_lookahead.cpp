// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the #867 xrWaitFrame lookahead and its desktop-Linux
 *         weave->scanout window (util/comp_late_weave_lookahead.h).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_late_weave_lookahead.h"

#include <cstdint>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P60 = 16666667ULL;

TEST_CASE("late weave lookahead: unmeasured halves keep the caller's fallback")
{
	late_weave_r_window w = {};
	CHECK(late_weave_r_window_median(&w) == 0);
	CHECK(late_weave_lookahead_from_window_ns(5.0 * MS, &w, (double)P60) == 0);

	late_weave_r_window_add(&w, 55 * MS);
	late_weave_r_window_add(&w, 54 * MS);
	// Two samples are not a measurement yet.
	CHECK(late_weave_r_window_median(&w) == 0);
	late_weave_r_window_add(&w, 56 * MS);
	CHECK(late_weave_r_window_median(&w) == 55 * MS);

	// No app half, no period: still unmeasured.
	CHECK(late_weave_lookahead_from_window_ns(0.0, &w, (double)P60) == 0);
	CHECK(late_weave_lookahead_from_window_ns(5.0 * MS, &w, 0.0) == 0);
	CHECK(late_weave_lookahead_from_window_ns(5.0 * MS, nullptr, (double)P60) == 0);
	// A zero sample is not a measurement.
	late_weave_r_window_add(&w, 0);
	CHECK(w.count == 3);
}

TEST_CASE("late weave lookahead: the composited-desktop case is wait->weave plus the measured interval")
{
	// An enable1 app on a 60 Hz composited desktop, FIFO, nothing pacing it:
	// xrWaitFrame -> weave start 6 ms, weave start -> first pixel ~55 ms.
	late_weave_r_window w = {};
	const uint64_t samples[] = {55 * MS, 54 * MS, 56 * MS, 53 * MS, 55 * MS, 54 * MS, 57 * MS};
	for (uint64_t r : samples) {
		late_weave_r_window_add(&w, r);
	}
	const uint64_t la = late_weave_lookahead_from_window_ns(6.0 * MS, &w, (double)P60);
	CHECK(la == 6 * MS + 55 * MS);
	// The constant it replaces was 20+ ms short.
	CHECK(la > 2 * P60 + 20 * MS);
}

TEST_CASE("late weave lookahead: one late commit does not move the median")
{
	late_weave_r_window w = {};
	for (int i = 0; i < 8; i++) {
		late_weave_r_window_add(&w, 54 * MS + (uint64_t)(i % 3) * MS);
	}
	const uint64_t before = late_weave_r_window_median(&w);
	late_weave_r_window_add(&w, 112 * MS); // one frame a whole period+ late
	CHECK(late_weave_r_window_median(&w) == before);
}

TEST_CASE("late weave lookahead: the window follows a queue-depth change within a few frames")
{
	late_weave_r_window w = {};
	for (int i = 0; i < LATE_WEAVE_R_WINDOW; i++) {
		late_weave_r_window_add(&w, 55 * MS);
	}
	// The queue drains: every frame now lights one period sooner.
	int frames = 0;
	while (late_weave_r_window_median(&w) != 38 * MS) {
		late_weave_r_window_add(&w, 38 * MS);
		frames++;
		REQUIRE(frames <= LATE_WEAVE_R_WINDOW);
	}
	CHECK(frames == LATE_WEAVE_R_WINDOW / 2 + 1);
	// And the old values are gone once the ring has turned over.
	for (int i = 0; i < LATE_WEAVE_R_WINDOW; i++) {
		late_weave_r_window_add(&w, 38 * MS);
	}
	for (uint32_t i = 0; i < w.count; i++) {
		CHECK(w.v[i] == 38 * MS);
	}
	late_weave_r_window_reset(&w);
	CHECK(late_weave_r_window_median(&w) == 0);
}

TEST_CASE("late weave lookahead: clamped to [1, 8] periods")
{
	late_weave_r_window w = {};
	for (int i = 0; i < 3; i++) {
		late_weave_r_window_add(&w, 1 * MS);
	}
	CHECK(late_weave_lookahead_from_window_ns(1.0 * MS, &w, (double)P60) == P60);
	late_weave_r_window_reset(&w);
	for (int i = 0; i < 3; i++) {
		late_weave_r_window_add(&w, 190 * MS);
	}
	CHECK(late_weave_lookahead_from_window_ns(10.0 * MS, &w, (double)P60) == 8 * P60);
}

TEST_CASE("late weave lookahead: a steady pipeline is scored at zero error, a depth change is caught")
{
	// Frame k: xrWaitFrame returns at T_k, the weave starts ema later, the
	// frame lights R later. The display time handed out is T_k + lookahead;
	// the score is lit - promised.
	const uint64_t ema = 6 * MS;
	late_weave_r_window w = {};
	late_weave_display_err e = {};
	uint64_t t = 1000 * MS;
	uint64_t r = 55 * MS;
	int scored = 0;
	for (int k = 0; k < 60; k++, t += P60) {
		if (k == 30) {
			r = 38 * MS; // one frame fewer queued from here on
		}
		const uint64_t la = late_weave_lookahead_from_window_ns((double)ema, &w, (double)P60);
		const uint64_t promised = la != 0 ? t + la : t + 2 * P60;
		const uint64_t lit = t + ema + r;
		if (la != 0) {
			late_weave_display_err_add(&e, (int64_t)lit - (int64_t)promised, P60);
			scored++;
		}
		// The present time comes back before the next xrWaitFrame (the
		// feedback lags a few frames in reality; the median absorbs that too).
		late_weave_r_window_add(&w, r);
	}
	const late_weave_display_err got = late_weave_display_err_take(&e);
	CHECK(got.n == (uint32_t)scored);
	// Only the frames between the change and the median catching up are off,
	// and they are off by the change itself (lit sooner than promised).
	CHECK(got.min_ns == -17 * (int64_t)MS);
	CHECK(got.max_ns == 0);
	CHECK(got.n - got.within_half_period == LATE_WEAVE_R_WINDOW / 2 + 1);
	// take() cleared it.
	const late_weave_display_err empty = late_weave_display_err_take(&e);
	CHECK(empty.n == 0);
	CHECK(empty.sum_abs_ns == 0);
}

TEST_CASE("late weave lookahead: display-time error accumulator")
{
	late_weave_display_err e = {};
	late_weave_display_err_add(&e, 2 * (int64_t)MS, P60);
	late_weave_display_err_add(&e, -4 * (int64_t)MS, P60);
	late_weave_display_err_add(&e, 17 * (int64_t)MS, P60); // the wrong vsync
	CHECK(e.n == 3);
	CHECK(e.sum_ns == 15 * (int64_t)MS);
	CHECK(e.sum_abs_ns == 23 * MS);
	CHECK(e.min_ns == -4 * (int64_t)MS);
	CHECK(e.max_ns == 17 * (int64_t)MS);
	CHECK(e.within_half_period == 2);
	late_weave_display_err_add(nullptr, 1, P60); // no crash
}

TEST_CASE("late weave lookahead: the split point does not change the answer, only the stamp must match")
{
	// One steady frame: xrWaitFrame at 0, app render 4 ms, pacing wait 9 ms,
	// acquire 2 ms, first pixel 31 ms after xrWaitFrame. Wherever the frame
	// is split (before the pacing wait, after it, after the acquire), the two
	// halves add up to the same wait -> first pixel, provided both halves use
	// the SAME stamp.
	const uint64_t lit = 31 * MS;
	const uint64_t splits[] = {4 * MS, 13 * MS, 15 * MS};
	for (uint64_t split : splits) {
		late_weave_r_window w = {};
		for (int i = 0; i < LATE_WEAVE_R_WINDOW; i++) {
			late_weave_r_window_add(&w, lit - split);
		}
		CHECK(late_weave_lookahead_from_window_ns((double)split, &w, (double)P60) == lit);
	}
	// Mixing stamps (app half to the pre-acquire stamp, interval from the
	// post-acquire one) loses the acquire: that is the bug the shared stamp avoids.
	late_weave_r_window w = {};
	for (int i = 0; i < LATE_WEAVE_R_WINDOW; i++) {
		late_weave_r_window_add(&w, lit - 15 * MS);
	}
	CHECK(late_weave_lookahead_from_window_ns(13.0 * MS, &w, (double)P60) == lit - 2 * MS);
}
