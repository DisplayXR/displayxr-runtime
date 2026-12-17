// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the published present-feedback prediction and the
 *         display times handed back with it (util/comp_weave_pf_publish.h),
 *         as the desktop-Linux weave engine runs them (XR_DXR_weave v24).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_weave_pf_publish.h"

#include <deque>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P60 = 16666666ULL;
static constexpr uint64_t T0 = 1000ULL * MS;

namespace {

/*!
 * The engine's sequence (comp_multi_weave_linux.c weave_pf_publish /
 * weave_pf_record / comp_multi_weave_linux_present_feedback) on a simulated
 * panel: a weave started at s is shown at the first vsync at or after
 * s + deadline, and the caller reports it @ref lag submits later, as a browser
 * does once its presentation feedback arrives.
 */
struct Route
{
	comp_weave_pf pf = {};
	comp_weave_ndt ndt = {};
	comp_weave_pf_mode mode = COMP_WEAVE_PF_MODE_GRID;
	bool seen = false;
	uint64_t fence = 0;
	uint64_t period = P60;
	uint64_t v0 = T0 + 3 * MS; // a vsync
	uint64_t deadline = 20 * MS;
	uint32_t lag = 2;

	struct Pending
	{
		uint64_t fence, shown;
	};
	std::deque<Pending> unreported;

	struct Out
	{
		uint64_t horizon;
		comp_weave_pf_source source;
		comp_weave_pf_display display;
		uint64_t shown; //!< the vsync the weave really hit
	};

	uint64_t
	vsync_at_or_after(uint64_t t) const
	{
		if (t <= v0) {
			return v0;
		}
		return v0 + ((t - v0 + period - 1) / period) * period;
	}

	//! One submit that weaves at @p start.
	Out
	submit(uint64_t start)
	{
		// The reports that have come back by now ride ahead of the submit.
		while (unreported.size() > lag) {
			const Pending p = unreported.front();
			unreported.pop_front();
			seen = true;
			(void)comp_weave_pf_report(&pf, p.fence, (int64_t)p.shown, start);
		}
		const bool joins = comp_weave_pf_begin_submit(&pf, false);
		comp_weave_ndt_note_frame(&ndt, start);
		Out o = {0, COMP_WEAVE_PF_SOURCE_NONE, {false, 0, 0, 0}, 0};
		comp_weave_pf_statement all = {};
		uint64_t stated = 0;
		if (seen) {
			all = comp_weave_pf_state_all(&pf, start, start, joins, 200 * MS);
			const uint64_t g = comp_weave_pf_predict_grid(&pf, start, start);
			o.horizon = comp_weave_pf_pick(&all, g != 0 && g <= 200 * MS, start, mode, &o.source);
			comp_weave_pf_note_publish(&pf, o.source);
			stated = o.horizon != 0 ? start + o.horizon : 0;
			o.display = comp_weave_pf_display_for(&pf, o.source, start, o.horizon, &ndt, 0);
		}
		comp_weave_pf_record_weave(&pf, ++fence, start, stated, seen ? &all : nullptr, joins);
		o.shown = vsync_at_or_after(start + deadline);
		unreported.push_back({fence, o.shown});
		return o;
	}
};

} // namespace

TEST_CASE("weave pf publish: the knobs pick the mode")
{
	CHECK(comp_weave_pf_mode_from_env(nullptr, nullptr) == COMP_WEAVE_PF_MODE_GRID);
	CHECK(comp_weave_pf_mode_from_env("0", nullptr) == COMP_WEAVE_PF_MODE_GRID);
	CHECK(comp_weave_pf_mode_from_env("1", nullptr) == COMP_WEAVE_PF_MODE_QUEUE);
	CHECK(comp_weave_pf_mode_from_env(nullptr, "0") == COMP_WEAVE_PF_MODE_MEDIAN);
	CHECK(comp_weave_pf_mode_from_env(nullptr, "1") == COMP_WEAVE_PF_MODE_GRID);
	CHECK(comp_weave_pf_mode_from_env("1", "0") == COMP_WEAVE_PF_MODE_QUEUE); // queue wins, as on Windows
	CHECK(comp_weave_pf_mode_from_env("", "") == COMP_WEAVE_PF_MODE_GRID);
}

TEST_CASE("weave pf publish: the pick follows each slot and its fallbacks")
{
	comp_weave_pf_source src = COMP_WEAVE_PF_SOURCE_GRID;
	CHECK(comp_weave_pf_pick(nullptr, false, T0, COMP_WEAVE_PF_MODE_GRID, &src) == 0);
	CHECK(src == COMP_WEAVE_PF_SOURCE_NONE);

	comp_weave_pf_statement st = {};
	// Nothing stated: nothing published.
	CHECK(comp_weave_pf_pick(&st, false, T0, COMP_WEAVE_PF_MODE_GRID, &src) == 0);
	CHECK(src == COMP_WEAVE_PF_SOURCE_NONE);

	// Only the median (state_all copies it into the later slots).
	st.scanout_ns[COMP_WEAVE_PF_MEDIAN_ONLY] = T0 + 30 * MS;
	st.scanout_ns[COMP_WEAVE_PF_GRID] = T0 + 30 * MS;
	st.scanout_ns[COMP_WEAVE_PF_QUEUE] = T0 + 30 * MS;
	CHECK(comp_weave_pf_pick(&st, false, T0, COMP_WEAVE_PF_MODE_GRID, &src) == 30 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_MEDIAN);
	CHECK(comp_weave_pf_pick(&st, false, T0, COMP_WEAVE_PF_MODE_QUEUE, &src) == 30 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_MEDIAN);
	// The grid stated the same instant as the median: it is still the grid's.
	CHECK(comp_weave_pf_pick(&st, true, T0, COMP_WEAVE_PF_MODE_GRID, &src) == 30 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_GRID);

	// The grid differs from the median.
	st.scanout_ns[COMP_WEAVE_PF_GRID] = T0 + 33 * MS;
	st.scanout_ns[COMP_WEAVE_PF_QUEUE] = T0 + 33 * MS;
	CHECK(comp_weave_pf_pick(&st, true, T0, COMP_WEAVE_PF_MODE_GRID, &src) == 33 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_GRID);
	CHECK(comp_weave_pf_pick(&st, true, T0, COMP_WEAVE_PF_MODE_MEDIAN, &src) == 30 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_MEDIAN);

	// The queue's own target.
	st.scanout_ns[COMP_WEAVE_PF_QUEUE] = T0 + 50 * MS;
	st.queue_used = true;
	CHECK(comp_weave_pf_pick(&st, true, T0, COMP_WEAVE_PF_MODE_QUEUE, &src) == 50 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_QUEUE);
	CHECK(comp_weave_pf_pick(&st, true, T0, COMP_WEAVE_PF_MODE_GRID, &src) == 33 * MS);
	CHECK(src == COMP_WEAVE_PF_SOURCE_GRID);

	// A scan-out at or before the weave start is never published.
	CHECK(comp_weave_pf_pick(&st, true, T0 + 50 * MS, COMP_WEAVE_PF_MODE_QUEUE, &src) == 0);
	CHECK(src == COMP_WEAVE_PF_SOURCE_NONE);
}

TEST_CASE("weave pf publish: display times only for a published horizon")
{
	comp_weave_pf pf = {};
	comp_weave_ndt ndt = {};
	comp_weave_pf_display d = comp_weave_pf_display_for(&pf, COMP_WEAVE_PF_SOURCE_NONE, T0, 30 * MS, &ndt, P60);
	CHECK_FALSE(d.valid);
	d = comp_weave_pf_display_for(&pf, COMP_WEAVE_PF_SOURCE_MEDIAN, T0, 0, &ndt, P60);
	CHECK_FALSE(d.valid);
	d = comp_weave_pf_display_for(nullptr, COMP_WEAVE_PF_SOURCE_MEDIAN, T0, 30 * MS, &ndt, P60);
	CHECK_FALSE(d.valid);
	CHECK(d.display_ns == 0);

	// The median before the grid has a period: the fallback period is used.
	d = comp_weave_pf_display_for(&pf, COMP_WEAVE_PF_SOURCE_MEDIAN, T0, 30 * MS, &ndt, P60);
	REQUIRE(d.valid);
	CHECK(d.display_ns == T0 + 30 * MS);
	CHECK(d.refresh_period_ns == P60);
	CHECK(d.next_display_ns == T0 + 30 * MS + P60); // no interval yet: one period
	// No period at all, and no interval: the next is this one.
	d = comp_weave_pf_display_for(&pf, COMP_WEAVE_PF_SOURCE_MEDIAN, T0, 30 * MS, &ndt, 0);
	CHECK(d.next_display_ns == d.display_ns);
	CHECK(d.refresh_period_ns == 0);

	// The grid's own period wins over the fallback.
	pf.grid.period_ns = P60;
	comp_weave_ndt_note_frame(&ndt, T0);
	comp_weave_ndt_note_frame(&ndt, T0 + 2 * P60); // a 30 fps caller
	d = comp_weave_pf_display_for(&pf, COMP_WEAVE_PF_SOURCE_GRID, T0, 30 * MS, &ndt, 11111111ULL);
	CHECK(d.refresh_period_ns == P60);
	CHECK(d.next_display_ns == T0 + 30 * MS + 2 * P60);
}

TEST_CASE("weave pf publish: the Linux route hands back the vsync each weave hits")
{
	Route r;
	uint64_t t = T0 + 5 * MS;
	// Nothing reported yet: nothing published, nothing handed back.
	for (int i = 0; i < 2; i++) {
		const Route::Out o = r.submit(t);
		CHECK(o.horizon == 0);
		CHECK_FALSE(o.display.valid);
		t += P60;
	}
	// Warm up: the reports teach the grid.
	for (int i = 0; i < 60; i++) {
		r.submit(t);
		t += P60;
	}
	REQUIRE(r.pf.grid.period_ns == P60);
	int exact = 0;
	for (int i = 0; i < 120; i++) {
		// +-1 ms of start jitter, as a browser's frame loop has.
		const uint64_t s = t + (uint64_t)((i * 7) % 3) * MS - MS;
		const Route::Out o = r.submit(s);
		REQUIRE(o.display.valid);
		CHECK(o.source == COMP_WEAVE_PF_SOURCE_GRID);
		CHECK(o.display.display_ns == s + o.horizon);
		CHECK(o.display.refresh_period_ns == P60);
		CHECK(o.display.next_display_ns == o.display.display_ns + P60); // a 60 fps caller
		if (o.display.display_ns == o.shown) {
			exact++;
		}
		t += P60;
	}
	CHECK(exact >= 114); // >= 95 %
}

TEST_CASE("weave pf publish: a 30 fps caller's next display is two refreshes on")
{
	Route r;
	uint64_t t = T0 + 5 * MS;
	for (int i = 0; i < 60; i++) {
		r.submit(t);
		t += 2 * P60;
	}
	const Route::Out o = r.submit(t);
	REQUIRE(o.display.valid);
	CHECK(o.display.display_ns == o.shown);
	CHECK(o.display.next_display_ns == o.display.display_ns + 2 * P60);
}

TEST_CASE("weave pf publish: the median mode hands back the median residual")
{
	Route r;
	r.mode = COMP_WEAVE_PF_MODE_MEDIAN;
	uint64_t t = T0 + 5 * MS;
	for (int i = 0; i < 60; i++) {
		r.submit(t);
		t += P60;
	}
	const Route::Out o = r.submit(t);
	REQUIRE(o.display.valid);
	CHECK(o.source == COMP_WEAVE_PF_SOURCE_MEDIAN);
	CHECK(o.horizon == comp_weave_pf_predict(&r.pf, t));
	CHECK(o.display.display_ns == t + o.horizon);
}

TEST_CASE("weave pf publish: reports that stop make the route unknown again")
{
	Route r;
	uint64_t t = T0 + 5 * MS;
	for (int i = 0; i < 60; i++) {
		r.submit(t);
		t += P60;
	}
	REQUIRE(r.submit(t).display.valid);
	// The caller stops reporting (hidden tab, a compositor without feedback).
	r.lag = 1000;
	t += 2 * 1000 * MS;
	const Route::Out o = r.submit(t);
	CHECK(o.horizon == 0);
	CHECK(o.source == COMP_WEAVE_PF_SOURCE_NONE);
	CHECK_FALSE(o.display.valid);
}
