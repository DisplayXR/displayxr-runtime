// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the forward scan-out time of a route that presents its
 *         own weaves (util/comp_scanout_forecast.h, #3197).
 */

#include "catch_amalgamated.hpp"

#include "util/comp_scanout_forecast.h"

#include <algorithm>
#include <cstdlib>
#include <deque>

static constexpr uint64_t MS = 1000ULL * 1000ULL;
static constexpr uint64_t P60 = 16666667ULL;
static constexpr uint64_t P90 = 11111111ULL;
static constexpr uint64_t T0 = 1000ULL * MS;
static constexpr uint64_t MAX_HORIZON = 200ULL * MS;

namespace {

/*!
 * The in-process route on a simulated FIFO panel, wired the way
 * comp_vk_native_target.cpp does it: a present is shown at the first vsync at or
 * after weave start + work, never on the vsync of the present before it, and
 * its timing record comes back only once @ref lag newer presents exist.
 */
struct Route
{
	comp_scanout_forecast f = {};
	bool use_forecast = true;
	uint64_t period = P60;
	uint64_t vsync0 = T0 + 3 * MS;
	uint64_t work = 14 * MS;
	//! Not a multiple of the 3-frame pattern 45 fps makes on 60 Hz: there the last
	//! delay would be the right one by accident.
	size_t lag = 4;

	uint32_t next_id = 0;
	uint64_t last_shown = 0;
	uint64_t residual = 0; //!< the last measured one, as the target keeps it

	struct Record
	{
		uint32_t id;
		uint64_t start, shown;
	};
	std::deque<Record> unread;

	comp_scanout_weave
	weave(uint64_t start)
	{
		comp_scanout_weave w;
		(void)comp_scanout_forecast_state(&f, start, residual, MAX_HORIZON, use_forecast, &w);
		return w;
	}

	//! When the panel shows a frame woven at @p start and queued now.
	uint64_t
	queue(uint64_t start)
	{
		const uint64_t ready = start + work;
		uint64_t v = vsync0;
		if (ready > v) {
			v += ((ready - v + period - 1) / period) * period;
		}
		if (last_shown != 0 && v < last_shown + period) {
			v = last_shown + period;
		}
		last_shown = v;
		return v;
	}

	void
	read_records(uint64_t now, size_t keep)
	{
		comp_weave_pf_set_panel_period(&f.pf, period);
		while (unread.size() > keep) {
			const Record r = unread.front();
			unread.pop_front();
			CHECK(comp_scanout_forecast_shown(&f, r.id, r.shown, std::max(now, r.shown)));
			residual = r.shown - r.start;
		}
	}

	//! Present a weave; returns when it is shown.
	uint64_t
	present(const comp_scanout_weave &w)
	{
		const uint64_t shown = queue(w.start_ns);
		const uint32_t id = ++next_id;
		comp_scanout_forecast_present(&f, id, &w, w.start_ns);
		unread.push_back({id, w.start_ns, shown});
		read_records(w.start_ns, lag);
		return shown;
	}

	//! A dropped frame's image, handed back: takes a vsync, carries no id.
	void
	present_uncounted(uint64_t start)
	{
		(void)queue(start);
		comp_scanout_forecast_present(&f, 0, nullptr, start);
	}

	//! Another refresh rate, from the next vsync on.
	void
	change_rate(uint64_t p)
	{
		vsync0 = last_shown + p;
		period = p;
		comp_scanout_forecast_reset(&f);
		unread.clear(); // the ids of before the reset are not known any more
	}
};

bool
near(uint64_t a, uint64_t b)
{
	return (a > b ? a - b : b - a) < MS;
}

double
share(uint64_t n, uint64_t of)
{
	return of != 0 ? (double)n / (double)of : 0.0;
}

} // namespace

TEST_CASE("scanout forecast: 45 fps on 60 Hz, where the last delay is wrong for the next weave", "[scanout_forecast]")
{
	Route r;
	const bool on = GENERATE(true, false);
	r.use_forecast = on;
	const uint64_t frame = P60 * 4 / 3; // 45 fps
	uint64_t t = T0;

	for (int i = 0; i < 60; i++, t += frame) {
		(void)r.present(r.weave(t));
	}
	(void)comp_scanout_forecast_take_stats(&r.f);

	uint32_t delay_changes = 0;
	uint64_t before = 0;
	for (int i = 0; i < 300; i++, t += frame) {
		const uint64_t delay = r.present(r.weave(t)) - t;
		delay_changes += before != 0 && !near(delay, before) ? 1 : 0;
		before = delay;
	}
	REQUIRE(delay_changes > 200); // the sequence really alternates

	const comp_scanout_stats st = comp_scanout_forecast_take_stats(&r.f);
	CHECK(st.scored == 300);
	CHECK(st.forecast_scored == st.scored);
	CHECK(near(st.period_ns, P60));
	CHECK(share(st.fresh.exact, st.scored) > 0.97);
	CHECK(share(st.last.exact, st.scored) < 0.75);
	CHECK(st.last.exact + st.last.late + st.last.early == st.scored);
	CHECK(st.fresh.exact + st.fresh.late + st.fresh.early == st.scored);
	// Both are scored whichever is published.
	CHECK(st.published[COMP_SCANOUT_RULE_FORECAST] == (on ? 300 : 0));
	CHECK(st.published[COMP_SCANOUT_RULE_LAST] == (on ? 0 : 300));
	CHECK(st.published[COMP_SCANOUT_RULE_NONE] == 0);
}

TEST_CASE("scanout forecast: the switch gives back the measured residual unchanged", "[scanout_forecast]")
{
	Route r;
	uint64_t t = T0;
	for (int i = 0; i < 60; i++, t += P60 * 4 / 3) {
		(void)r.present(r.weave(t));
	}
	comp_scanout_weave w;
	CHECK(comp_scanout_forecast_state(&r.f, t, 33 * MS, MAX_HORIZON, false, &w) == 33 * MS);
	CHECK(w.published == COMP_SCANOUT_RULE_LAST);
	CHECK(w.forecast_ns != 0); // still stated, for the score

	// Above the bound: returned as it is (the caller refuses and logs it), not scored.
	CHECK(comp_scanout_forecast_state(&r.f, t, 201 * MS, MAX_HORIZON, false, &w) == 201 * MS);
	CHECK(w.published == COMP_SCANOUT_RULE_NONE);
	CHECK(w.last_ns == 0);

	const uint64_t h = comp_scanout_forecast_state(&r.f, t, 33 * MS, MAX_HORIZON, true, &w);
	CHECK(w.published == COMP_SCANOUT_RULE_FORECAST);
	CHECK(t + h == w.forecast_ns);
}

TEST_CASE("scanout forecast: a new refresh rate falls back, then follows", "[scanout_forecast]")
{
	Route r;
	uint64_t t = T0;
	for (int i = 0; i < 100; i++, t += P60 * 4 / 3) {
		(void)r.present(r.weave(t));
	}
	REQUIRE(r.weave(t).forecast_ns != 0);

	// A record of a present from before the reset must not be taken for a new one.
	const uint32_t old_id = r.unread.front().id;
	const uint64_t old_shown = r.unread.front().shown;
	r.change_rate(P90);
	CHECK_FALSE(comp_scanout_forecast_shown(&r.f, old_id, old_shown, t));

	const comp_scanout_weave first = r.weave(t);
	CHECK(first.forecast_ns == 0);
	CHECK(first.published == COMP_SCANOUT_RULE_LAST);
	CHECK(first.last_ns == t + r.residual);

	const uint64_t frame = P90 * 5 / 4; // 72 fps on 90 Hz
	int without = 0;
	for (int i = 0; i < 40; i++, t += frame) {
		const comp_scanout_weave w = r.weave(t);
		without += w.forecast_ns == 0 ? 1 : 0;
		(void)r.present(w);
	}
	CHECK(without >= (int)r.lag);
	CHECK(without < 25);
	(void)comp_scanout_forecast_take_stats(&r.f);
	for (int i = 0; i < 300; i++, t += frame) {
		(void)r.present(r.weave(t));
	}
	const comp_scanout_stats st = comp_scanout_forecast_take_stats(&r.f);
	CHECK(near(st.period_ns, P90));
	CHECK(share(st.fresh.exact, st.scored) > 0.95);
}

TEST_CASE("scanout forecast: no forecast from before a pause", "[scanout_forecast]")
{
	Route r;
	uint64_t t = T0;
	for (int i = 0; i < 100; i++, t += P60) {
		(void)r.present(r.weave(t));
	}
	REQUIRE(r.weave(t).forecast_ns != 0);
	t += 700 * MS; // the grid's anchor is too old, the swapchain is the same one
	const comp_scanout_weave w = r.weave(t);
	CHECK(w.forecast_ns == 0);
	CHECK(w.published == COMP_SCANOUT_RULE_LAST);

	comp_scanout_forecast empty = {};
	comp_scanout_weave none;
	CHECK(comp_scanout_forecast_state(&empty, t, 0, MAX_HORIZON, true, &none) == 0);
	CHECK(none.published == COMP_SCANOUT_RULE_NONE);
}

TEST_CASE("scanout forecast: skipped and dropped presents do not shift the join", "[scanout_forecast]")
{
	Route r;
	const uint64_t frame = P60 * 4 / 3;
	uint64_t t = T0;
	for (int i = 0; i < 60; i++, t += frame) {
		(void)r.present(r.weave(t));
	}
	(void)comp_scanout_forecast_take_stats(&r.f);

	for (int i = 0; i < 400; i++, t += frame) {
		if (i % 20 == 5) {
			(void)r.weave(t); // woven, never presented (a superseded fill)
			continue;
		}
		if (i % 20 == 15) {
			(void)r.weave(t); // dropped by the DP: only its image is presented
			r.present_uncounted(t);
			continue;
		}
		if (i % 20 == 18) {
			// The present failed: an id was spent and nothing was queued.
			(void)r.weave(t);
			r.next_id++;
			continue;
		}
		const comp_scanout_weave w = r.weave(t);
		const uint64_t shown = r.present(w);
		// Each record must meet its own weave: the newest accepted residual is
		// that weave's, whatever was dropped before it.
		const Route::Record next = r.unread.front();
		comp_scanout_forecast probe = r.f;
		REQUIRE(comp_scanout_forecast_shown(&probe, next.id, next.shown, shown));
		const uint32_t newest = (probe.pf.recent_next + COMP_WEAVE_PF_MEDIAN - 1) % COMP_WEAVE_PF_MEDIAN;
		REQUIRE(probe.pf.recent_ns[newest] == next.shown - next.start);
	}
	const comp_scanout_stats st = comp_scanout_forecast_take_stats(&r.f);
	CHECK(st.scored == 340);
	CHECK(share(st.fresh.exact, st.scored) > 0.95);
	CHECK(st.fresh.exact > st.last.exact);

	// An uncounted present is a frame to wait behind: the next weave is stated
	// one refresh later than without it.
	comp_scanout_forecast a = r.f;
	comp_scanout_weave w;
	const uint64_t now = r.last_shown - r.work;
	(void)comp_scanout_forecast_state(&a, now, 0, MAX_HORIZON, true, &w);
	const uint64_t without = w.forecast_ns;
	comp_scanout_forecast_present(&a, 0, nullptr, now);
	(void)comp_scanout_forecast_state(&a, now, 0, MAX_HORIZON, true, &w);
	CHECK(near(w.forecast_ns, without + P60));
}

TEST_CASE("scanout forecast: a frame dropped by the platform is not a measurement", "[scanout_forecast]")
{
	Route r;
	uint64_t t = T0;
	for (int i = 0; i < 60; i++, t += P60) {
		(void)r.present(r.weave(t));
	}
	const comp_scanout_weave w = r.weave(t);
	const uint32_t id = ++r.next_id;
	comp_scanout_forecast_present(&r.f, id, &w, t);
	const uint64_t scored = r.f.win.scored;
	CHECK_FALSE(comp_scanout_forecast_shown(&r.f, id, UINT64_MAX, t));
	CHECK_FALSE(comp_scanout_forecast_shown(&r.f, id, t + 30 * MS, t)); // one record per present
	CHECK(r.f.win.scored == scored);
}

TEST_CASE("scanout forecast: app frames and fills share one queue", "[scanout_forecast]")
{
	// 30 fps app, a fill between two app frames: 60 presents per second. The
	// fill weaves, waits for its GPU work without the lock, and is presented
	// after an app frame that wove later. Each keeps its own weave.
	Route r;
	uint64_t t = T0;
	for (int i = 0; i < 200; i++, t += 2 * P60) {
		(void)r.present(r.weave(t));
		(void)r.present(r.weave(t + P60 + 2 * MS));
	}
	const comp_scanout_stats st = comp_scanout_forecast_take_stats(&r.f);
	CHECK(share(st.fresh.exact, st.scored) > 0.95);

	const comp_scanout_weave fill = r.weave(t);
	const comp_scanout_weave app = r.weave(t + 4 * MS);
	(void)r.present(app);
	(void)r.present(fill);
	const Route::Record fill_rec = r.unread.back();
	const Route::Record app_rec = r.unread[r.unread.size() - 2];
	CHECK(fill_rec.start == t);
	r.read_records(t + 4 * MS, 0);
	const uint32_t n = r.f.pf.recent_next + COMP_WEAVE_PF_MEDIAN;
	CHECK(r.f.pf.recent_ns[(n - 1) % COMP_WEAVE_PF_MEDIAN] == fill_rec.shown - t);
	CHECK(r.f.pf.recent_ns[(n - 2) % COMP_WEAVE_PF_MEDIAN] == app_rec.shown - (t + 4 * MS));
}
