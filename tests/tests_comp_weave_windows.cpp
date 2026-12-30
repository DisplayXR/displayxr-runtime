// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Several weave windows on one session (XR_DXR_weave v27, ADR-067): the
 *        window table, what a submit for a window does, the geometry
 *        generation, and the session's one list of areas for its mask.
 *
 * comp_d3d11_service.cpp asks the functions below; this suite compiles the same
 * header.
 */

#include "catch_amalgamated.hpp"

#include "comp_weave_windows.h"

#include <string>

#include <vector>

namespace {

xrt_rect
rc(int32_t x, int32_t y, int32_t w, int32_t h)
{
	xrt_rect r = {};
	r.offset.w = x;
	r.offset.h = y;
	r.extent.w = w;
	r.extent.h = h;
	return r;
}

bool
same(const xrt_rect &a, const xrt_rect &b)
{
	return a.offset.w == b.offset.w && a.offset.h == b.offset.h && a.extent.w == b.extent.w &&
	       a.extent.h == b.extent.h;
}

comp_weave_window_facts
visible_ready()
{
	comp_weave_window_facts f = {};
	f.dp = COMP_WEAVE_WINDOW_DP_READY;
	return f;
}

comp_weave_window_area
area(int32_t x, int32_t y, uint32_t w, uint32_t h, const std::vector<xrt_rect> &rects)
{
	comp_weave_window_area a = {};
	a.contributes = true;
	a.x = x;
	a.y = y;
	a.w = w;
	a.h = h;
	a.rects = rects.data();
	a.rect_count = (uint32_t)rects.size();
	return a;
}

} // namespace

TEST_CASE("weave windows: a session without window objects stays on the implicit window")
{
	comp_weave_window_table t;
	comp_weave_window_table_init(&t);
	CHECK_FALSE(comp_weave_window_table_uses_objects(&t));
	CHECK(t.current == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK(t.lead == COMP_WEAVE_WINDOW_IMPLICIT);
	// No id names the implicit window, and none can be selected.
	CHECK(comp_weave_window_table_find(&t, 0) == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK_FALSE(comp_weave_window_table_select(&t, 0));
	CHECK_FALSE(comp_weave_window_table_select(&t, 1));
	CHECK(comp_weave_window_table_destroy(&t, 1) == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK(t.current == COMP_WEAVE_WINDOW_IMPLICIT);
}

TEST_CASE("weave windows: create, select and destroy")
{
	comp_weave_window_table t;
	comp_weave_window_table_init(&t);

	uint32_t slot_a = 0, id_a = 0, slot_b = 0, id_b = 0;
	REQUIRE(comp_weave_window_table_create(&t, &slot_a, &id_a) == XRT_SUCCESS);
	REQUIRE(comp_weave_window_table_create(&t, &slot_b, &id_b) == XRT_SUCCESS);
	CHECK(id_a != 0);
	CHECK(id_b != 0);
	CHECK(id_a != id_b);
	CHECK(slot_a != COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK(slot_b != COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK(slot_a != slot_b);
	CHECK(comp_weave_window_table_uses_objects(&t));
	CHECK(comp_weave_window_table_find(&t, id_a) == slot_a);
	CHECK(comp_weave_window_table_find(&t, id_b) == slot_b);

	// Creating a window does not make it current: the caller selects.
	CHECK(t.current == COMP_WEAVE_WINDOW_IMPLICIT);
	REQUIRE(comp_weave_window_table_select(&t, id_b));
	CHECK(t.current == slot_b);
	// A foreign id changes nothing.
	CHECK_FALSE(comp_weave_window_table_select(&t, id_b + 100));
	CHECK(t.current == slot_b);

	// Destroying another window leaves the current one alone.
	CHECK(comp_weave_window_table_destroy(&t, id_a) == slot_a);
	CHECK(t.current == slot_b);
	CHECK(comp_weave_window_table_find(&t, id_a) == COMP_WEAVE_WINDOW_IMPLICIT);
	// A second destroy of the same id finds nothing and counts nothing.
	CHECK(comp_weave_window_table_destroy(&t, id_a) == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK(t.live == 1);

	// Destroying the current window falls back to the implicit slot.
	CHECK(comp_weave_window_table_destroy(&t, id_b) == slot_b);
	CHECK(t.current == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK_FALSE(comp_weave_window_table_uses_objects(&t));
	CHECK_FALSE(comp_weave_window_table_select(&t, id_b));
}

TEST_CASE("weave windows: every window closed is not the same as never having had one")
{
	comp_weave_window_table t;
	comp_weave_window_table_init(&t);
	CHECK_FALSE(comp_weave_window_table_all_closed(&t));

	uint32_t slot = 0, a = 0, b = 0;
	REQUIRE(comp_weave_window_table_create(&t, &slot, &a) == XRT_SUCCESS);
	REQUIRE(comp_weave_window_table_create(&t, &slot, &b) == XRT_SUCCESS);
	CHECK_FALSE(comp_weave_window_table_all_closed(&t));
	(void)comp_weave_window_table_destroy(&t, a);
	CHECK_FALSE(comp_weave_window_table_all_closed(&t));
	(void)comp_weave_window_table_destroy(&t, b);
	CHECK(comp_weave_window_table_all_closed(&t));

	REQUIRE(comp_weave_window_table_create(&t, &slot, &a) == XRT_SUCCESS);
	CHECK_FALSE(comp_weave_window_table_all_closed(&t));
}

TEST_CASE("weave windows: the limit, and ids are never reused")
{
	comp_weave_window_table t;
	comp_weave_window_table_init(&t);

	std::vector<uint32_t> ids;
	for (uint32_t i = 0; i < XRT_WEAVE_MAX_WINDOWS; i++) {
		uint32_t slot = 0, id = 0;
		REQUIRE(comp_weave_window_table_create(&t, &slot, &id) == XRT_SUCCESS);
		for (uint32_t seen : ids) {
			CHECK(seen != id);
		}
		ids.push_back(id);
	}
	uint32_t slot = 77, id = 77;
	CHECK(comp_weave_window_table_create(&t, &slot, &id) == XRT_ERROR_WEAVE_WINDOW_LIMIT);
	CHECK(slot == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK(id == 0);
	// The refusal touched nothing: every window is still there.
	for (uint32_t seen : ids) {
		CHECK(comp_weave_window_table_find(&t, seen) != COMP_WEAVE_WINDOW_IMPLICIT);
	}

	// One closes, the ninth is tried again and gets a NEW id in the freed slot.
	const uint32_t freed = comp_weave_window_table_destroy(&t, ids[3]);
	REQUIRE(freed != COMP_WEAVE_WINDOW_IMPLICIT);
	REQUIRE(comp_weave_window_table_create(&t, &slot, &id) == XRT_SUCCESS);
	CHECK(slot == freed);
	for (uint32_t seen : ids) {
		CHECK(seen != id);
	}
	// The old id is dead for good: it does not name the slot's new window.
	CHECK(comp_weave_window_table_find(&t, ids[3]) == COMP_WEAVE_WINDOW_IMPLICIT);
	CHECK_FALSE(comp_weave_window_table_select(&t, ids[3]));
}

TEST_CASE("weave windows: the ids run out instead of wrapping")
{
	comp_weave_window_table t;
	comp_weave_window_table_init(&t);
	t.last_id = UINT32_MAX - 1;
	uint32_t slot = 0, id = 0;
	REQUIRE(comp_weave_window_table_create(&t, &slot, &id) == XRT_SUCCESS);
	CHECK(id == UINT32_MAX);
	CHECK(comp_weave_window_table_create(&t, &slot, &id) == XRT_ERROR_WEAVE_WINDOW_LIMIT);
	CHECK(id == 0);
}

TEST_CASE("weave windows: the oldest live window leads")
{
	comp_weave_window_table t;
	comp_weave_window_table_init(&t);
	uint32_t s1 = 0, i1 = 0, s2 = 0, i2 = 0, s3 = 0, i3 = 0;
	REQUIRE(comp_weave_window_table_create(&t, &s1, &i1) == XRT_SUCCESS);
	CHECK(t.lead == s1);
	REQUIRE(comp_weave_window_table_create(&t, &s2, &i2) == XRT_SUCCESS);
	REQUIRE(comp_weave_window_table_create(&t, &s3, &i3) == XRT_SUCCESS);
	CHECK(t.lead == s1);
	// Selecting a window does not move the lens.
	REQUIRE(comp_weave_window_table_select(&t, i3));
	CHECK(t.lead == s1);

	// The first window closes: the next oldest leads, not the newest and not
	// the slot order (a new window reuses slot s1 and is the youngest).
	comp_weave_window_table_destroy(&t, i1);
	CHECK(t.lead == s2);
	uint32_t s4 = 0, i4 = 0;
	REQUIRE(comp_weave_window_table_create(&t, &s4, &i4) == XRT_SUCCESS);
	CHECK(s4 == s1);
	CHECK(t.lead == s2);
	comp_weave_window_table_destroy(&t, i2);
	CHECK(t.lead == s3);
	comp_weave_window_table_destroy(&t, i3);
	CHECK(t.lead == s4);
	comp_weave_window_table_destroy(&t, i4);
	CHECK(t.lead == COMP_WEAVE_WINDOW_IMPLICIT);
}

TEST_CASE("weave windows: what a submit does")
{
	SECTION("a visible window with a display processor is woven and is in the mask")
	{
		comp_weave_window_facts f = visible_ready();
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_WOVEN);
		CHECK(v.contributes);
		CHECK_FALSE(v.start_dp);
	}
	SECTION("no display processor yet: flat, and one is started exactly once")
	{
		comp_weave_window_facts f = visible_ready();
		f.dp = COMP_WEAVE_WINDOW_DP_NONE;
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY);
		CHECK(v.start_dp);
		CHECK_FALSE(v.contributes);

		f.dp = COMP_WEAVE_WINDOW_DP_STARTING;
		v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY);
		CHECK_FALSE(v.start_dp);
		CHECK_FALSE(v.contributes);

		// A bring-up that ended with nothing is not repeated at once.
		f.dp = COMP_WEAVE_WINDOW_DP_NONE;
		f.dp_backoff = true;
		v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY);
		CHECK_FALSE(v.start_dp);
		// The wait is about starting only: a display processor that is there weaves.
		f.dp = COMP_WEAVE_WINDOW_DP_READY;
		v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_WOVEN);
		CHECK(v.contributes);
	}
	SECTION("a refused display processor: no screen now, asked again only after the wait")
	{
		comp_weave_window_facts f = visible_ready();
		f.dp = COMP_WEAVE_WINDOW_DP_REFUSED;
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN);
		CHECK_FALSE(v.start_dp);
		CHECK_FALSE(v.contributes);

		// The short back-off of a bring-up without a result does not apply to it.
		f.dp_backoff = false;
		CHECK_FALSE(comp_weave_window_decide(&f).start_dp);

		f.dp_refused_retry = true;
		v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN); // still the truth until one is there
		CHECK(v.start_dp);
		CHECK_FALSE(v.contributes);

		// The retry is about a refusal only, and never for a window that would not be woven.
		f.dp = COMP_WEAVE_WINDOW_DP_STARTING;
		CHECK_FALSE(comp_weave_window_decide(&f).start_dp);
		f.dp = COMP_WEAVE_WINDOW_DP_REFUSED;
		f.hidden = true;
		CHECK_FALSE(comp_weave_window_decide(&f).start_dp);
		f.hidden = false;
		f.display_2d = true;
		CHECK_FALSE(comp_weave_window_decide(&f).start_dp);

		// 2, 4, 8, 16 s, then 30 s each time.
		const int64_t s = 1000LL * 1000LL * 1000LL;
		CHECK(comp_weave_window_refused_wait_ns(0) == 2 * s);
		CHECK(comp_weave_window_refused_wait_ns(1) == 2 * s);
		CHECK(comp_weave_window_refused_wait_ns(2) == 4 * s);
		CHECK(comp_weave_window_refused_wait_ns(3) == 8 * s);
		CHECK(comp_weave_window_refused_wait_ns(4) == 16 * s);
		CHECK(comp_weave_window_refused_wait_ns(5) == 30 * s);
		CHECK(comp_weave_window_refused_wait_ns(1000) == 30 * s);
		CHECK(comp_weave_window_refused_wait_ns(UINT32_MAX) == 30 * s);
	}
	SECTION("a window on no woven screen")
	{
		comp_weave_window_facts f = visible_ready();
		f.no_screen = true;
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN);
		CHECK_FALSE(v.contributes);
		f.dp = COMP_WEAVE_WINDOW_DP_NONE;
		CHECK_FALSE(comp_weave_window_decide(&f).start_dp);
	}
	SECTION("a hidden window is flat and costs nothing")
	{
		comp_weave_window_facts f = visible_ready();
		f.hidden = true;
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN);
		CHECK_FALSE(v.contributes);
		f.dp = COMP_WEAVE_WINDOW_DP_NONE;
		v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN);
		CHECK_FALSE(v.start_dp);
	}
	SECTION("a submit without a 3D area: no display processor, nothing in the mask")
	{
		comp_weave_window_facts f = visible_ready();
		f.empty = true;
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY);
		CHECK_FALSE(v.contributes);
		f.dp = COMP_WEAVE_WINDOW_DP_NONE;
		v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY);
		CHECK_FALSE(v.start_dp);
		// An empty submit of a hidden window reports EMPTY (the contract of
		// weave_window_submit_empty: EMPTY or GONE).
		f.hidden = true;
		CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY);
	}
	SECTION("a destroyed OS window outranks everything")
	{
		comp_weave_window_facts f = visible_ready();
		f.gone = true;
		CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_GONE);
		f.empty = true;
		f.hidden = true;
		f.no_screen = true;
		f.dp = COMP_WEAVE_WINDOW_DP_NONE;
		comp_weave_window_verdict v = comp_weave_window_decide(&f);
		CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_GONE);
		CHECK_FALSE(v.start_dp);
		CHECK_FALSE(v.contributes);
	}
}

TEST_CASE("weave windows: a display held in 2D wins over the declared areas")
{
	struct comp_weave_window_facts f = {};
	f.dp = COMP_WEAVE_WINDOW_DP_READY;
	struct comp_weave_window_verdict v = comp_weave_window_decide(&f);
	REQUIRE(v.state == XRT_WEAVE_WINDOW_STATE_WOVEN);
	REQUIRE(v.contributes);

	// Held in 2D: flat, out of the mask, and not HIDDEN (the window is visible).
	f.display_2d = true;
	v = comp_weave_window_decide(&f);
	CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	CHECK(v.state != XRT_WEAVE_WINDOW_STATE_WOVEN);
	CHECK(v.state != XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN);
	CHECK_FALSE(v.contributes);
	CHECK_FALSE(v.start_dp);

	// No display processor is started for a window that will not be woven.
	f.dp = COMP_WEAVE_WINDOW_DP_NONE;
	v = comp_weave_window_decide(&f);
	CHECK(v.state == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	CHECK_FALSE(v.start_dp);
	f.dp = COMP_WEAVE_WINDOW_DP_REFUSED;
	CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);

	// The window's own reasons still come first.
	f.dp = COMP_WEAVE_WINDOW_DP_READY;
	f.no_screen = true;
	CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN);
	f.hidden = true;
	CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN);
	f.empty = true;
	CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY);
	f.gone = true;
	CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_GONE);

	// The hold ends: the very next submit is woven again, nothing to re-declare.
	struct comp_weave_window_facts g = {};
	g.dp = COMP_WEAVE_WINDOW_DP_READY;
	g.display_2d = true;
	REQUIRE_FALSE(comp_weave_window_decide(&g).contributes);
	g.display_2d = false;
	v = comp_weave_window_decide(&g);
	CHECK(v.state == XRT_WEAVE_WINDOW_STATE_WOVEN);
	CHECK(v.contributes);

	// ...and the caller is told nothing else changed: the window stood still
	// through the hold, so its geometry generation is the one from before.
	struct comp_weave_window_geometry geo = {};
	const uint64_t before = comp_weave_window_geometry_note(&geo, 10, 20, 800, 600, 1);
	for (int frame = 0; frame < 5; frame++) { // submits during the hold
		CHECK(comp_weave_window_geometry_note(&geo, 10, 20, 800, 600, 1) == before);
	}
	CHECK(comp_weave_window_geometry_note(&geo, 10, 20, 800, 600, 1) == before); // the first one after it
	CHECK((int)XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D == 8);
	CHECK(XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D != XRT_WEAVE_WINDOW_STATE_FLAT_BUDGET);
}

TEST_CASE("weave windows: every way the display is held in 2D, and none by default")
{
	// Nobody chose anything: a display that just starts in 2D is not held.
	CHECK_FALSE(comp_weave_display_held_2d(false, false, false, false));
	CHECK_FALSE(comp_weave_display_held_2d(false, false, false, true));
	// A hardware-2D request applied for the client.
	CHECK(comp_weave_display_held_2d(true, false, false, false));
	// The user's 2D/3D key.
	CHECK(comp_weave_display_held_2d(false, true, false, false));
	CHECK(comp_weave_display_held_2d(false, true, true, true)); // also over a foreground override
	// A workspace controller owns the mode, unless the client holds its foreground override.
	CHECK(comp_weave_display_held_2d(false, false, true, false));
	CHECK_FALSE(comp_weave_display_held_2d(false, false, true, true));

	// Each of them makes the window flat, and its end makes it woven again.
	const bool held[] = {comp_weave_display_held_2d(true, false, false, false),
	                     comp_weave_display_held_2d(false, true, false, false),
	                     comp_weave_display_held_2d(false, false, true, false)};
	for (bool h : held) {
		struct comp_weave_window_facts f = {};
		f.dp = COMP_WEAVE_WINDOW_DP_READY;
		f.display_2d = h;
		CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
		f.display_2d = comp_weave_display_held_2d(false, false, false, false);
		CHECK(comp_weave_window_decide(&f).state == XRT_WEAVE_WINDOW_STATE_WOVEN);
	}
}

TEST_CASE("weave windows: the first 3D area turns the lens on, the last one leaving turns it off")
{
	// The lens follows comp_weave_union::any: the one writer publishes while it
	// is true and withdraws when it is false.
	const struct xrt_rect area = {{0, 0}, {100, 100}};
	struct comp_weave_window_area w[3] = {};
	for (int i = 0; i < 3; i++) {
		w[i].x = 200 * i;
		w[i].w = 100;
		w[i].h = 100;
		w[i].rects = &area;
		w[i].rect_count = 1;
	}
	static struct comp_weave_union u;
	comp_weave_windows_union(w, 3, &u);
	CHECK_FALSE(u.any); // nobody woven yet

	w[1].contributes = true; // the first
	comp_weave_windows_union(w, 3, &u);
	CHECK(u.any);
	w[0].contributes = true;
	w[2].contributes = true;
	comp_weave_windows_union(w, 3, &u);
	CHECK(u.any);
	w[1].contributes = false; // one leaves: still on
	w[0].contributes = false;
	comp_weave_windows_union(w, 3, &u);
	CHECK(u.any);
	w[2].contributes = false; // the last one leaves
	comp_weave_windows_union(w, 3, &u);
	CHECK_FALSE(u.any);

	// A woven window without a 3D area does not hold the lens on.
	w[0].contributes = true;
	w[0].rect_count = 0;
	comp_weave_windows_union(w, 3, &u);
	CHECK_FALSE(u.any);
}

TEST_CASE("weave windows: the geometry generation")
{
	comp_weave_window_geometry g = {};
	const uint64_t g1 = comp_weave_window_geometry_note(&g, 10, 20, 640, 480, 0);
	CHECK(g1 != 0);
	// Nothing moved: nothing changes, however often it is noted.
	CHECK(comp_weave_window_geometry_note(&g, 10, 20, 640, 480, 0) == g1);
	CHECK(comp_weave_window_geometry_note(&g, 10, 20, 640, 480, 0) == g1);
	const uint64_t g2 = comp_weave_window_geometry_note(&g, 11, 20, 640, 480, 0);
	CHECK(g2 != g1);
	const uint64_t g3 = comp_weave_window_geometry_note(&g, 11, 21, 640, 480, 0);
	CHECK(g3 != g2);
	const uint64_t g4 = comp_weave_window_geometry_note(&g, 11, 21, 641, 480, 0);
	CHECK(g4 != g3);
	const uint64_t g5 = comp_weave_window_geometry_note(&g, 11, 21, 641, 481, 0);
	CHECK(g5 != g4);
	const uint64_t g6 = comp_weave_window_geometry_note(&g, 11, 21, 641, 481, 1);
	CHECK(g6 != g5);
	// Back where it was is a move too.
	CHECK(comp_weave_window_geometry_note(&g, 10, 20, 640, 480, 0) != g6);
}

TEST_CASE("weave windows: one window's union is that window")
{
	std::vector<xrt_rect> rects = {rc(100, 50, 300, 200)};
	std::vector<xrt_rect> flat = {rc(120, 60, 40, 30)};
	comp_weave_window_area a = area(1000, 500, 800, 600, rects);
	a.flat = flat.data();
	a.flat_count = 1;

	comp_weave_union u;
	comp_weave_windows_union(&a, 1, &u);
	REQUIRE(u.any);
	CHECK(u.x == 1000);
	CHECK(u.y == 500);
	CHECK(u.w == 800);
	CHECK(u.h == 600);
	REQUIRE(u.rect_count == 1);
	CHECK(same(u.rects[0], rects[0]));
	REQUIRE(u.flat_count == 1);
	CHECK(same(u.flat[0], flat[0]));
	CHECK(u.key != 0);
}

TEST_CASE("weave windows: the union of two windows")
{
	std::vector<xrt_rect> ra = {rc(0, 0, 400, 300)};
	std::vector<xrt_rect> rb = {rc(10, 20, 100, 100)};
	comp_weave_window_area areas[2] = {area(100, 100, 400, 300, ra), area(600, 200, 300, 300, rb)};

	comp_weave_union u;
	comp_weave_windows_union(areas, 2, &u);
	REQUIRE(u.any);
	CHECK(u.x == 100);
	CHECK(u.y == 100);
	CHECK(u.w == 800); // 100 .. 900
	CHECK(u.h == 400); // 100 .. 500
	REQUIRE(u.rect_count == 2);
	CHECK(same(u.rects[0], rc(0, 0, 400, 300)));
	CHECK(same(u.rects[1], rc(510, 120, 100, 100)));

	SECTION("a window that is not woven is not in the mask and does not widen it")
	{
		areas[1].contributes = false;
		comp_weave_union v;
		comp_weave_windows_union(areas, 2, &v);
		REQUIRE(v.any);
		CHECK(v.w == 400);
		CHECK(v.h == 300);
		CHECK(v.rect_count == 1);
		CHECK(v.key != u.key);
	}
	SECTION("no window with a 3D area: nothing to publish")
	{
		areas[0].contributes = false;
		areas[1].contributes = false;
		comp_weave_union v;
		comp_weave_windows_union(areas, 2, &v);
		CHECK_FALSE(v.any);
		CHECK(v.rect_count == 0);
	}
	SECTION("a window whose 3D rects fall outside it counts as having none")
	{
		rb[0] = rc(5000, 5000, 10, 10);
		areas[1].rects = rb.data();
		comp_weave_union v;
		comp_weave_windows_union(areas, 2, &v);
		REQUIRE(v.any);
		CHECK(v.w == 400);
		CHECK(v.rect_count == 1);
	}
	SECTION("a moved window changes the key, an unchanged set does not")
	{
		comp_weave_union same_again;
		comp_weave_windows_union(areas, 2, &same_again);
		CHECK(same_again.key == u.key);
		areas[1].x += 1;
		comp_weave_union moved;
		comp_weave_windows_union(areas, 2, &moved);
		CHECK(moved.key != u.key);
		// All of them moved together: the rects are where they were inside
		// the box, but the box is somewhere else on the screen.
		areas[0].x += 1;
		comp_weave_union both;
		comp_weave_windows_union(areas, 2, &both);
		CHECK(both.rect_count == u.rect_count);
		CHECK(same(both.rects[1], u.rects[1]));
		CHECK(both.key != u.key);
	}
}

TEST_CASE("weave windows: a 2D area stays inside the window it was declared for")
{
	// Window A on the left, B on the right, side by side.
	std::vector<xrt_rect> ra = {rc(0, 0, 400, 300)};
	std::vector<xrt_rect> rb = {rc(0, 0, 400, 300)};
	comp_weave_window_area areas[2] = {area(0, 0, 400, 300, ra), area(400, 0, 400, 300, rb)};

	// A's per-submit 2D rect runs past its right edge; A's sticky one, in
	// desktop px, lies half over B.
	std::vector<xrt_rect> a_flat = {rc(300, 0, 500, 50)};
	std::vector<xrt_rect> a_sticky = {rc(350, 100, 200, 100)};
	areas[0].flat = a_flat.data();
	areas[0].flat_count = 1;
	areas[0].screen_flat = a_sticky.data();
	areas[0].screen_flat_count = 1;

	comp_weave_union u;
	comp_weave_windows_union(areas, 2, &u);
	REQUIRE(u.any);
	CHECK(u.w == 800);
	REQUIRE(u.flat_count == 2);
	CHECK(same(u.flat[0], rc(300, 0, 100, 50)));  // cut at A's edge, x = 400
	CHECK(same(u.flat[1], rc(350, 100, 50, 100))); // cut at A's edge
	for (uint32_t i = 0; i < u.flat_count; i++) {
		CHECK(u.flat[i].offset.w + u.flat[i].extent.w <= 400);
	}

	SECTION("a sticky rect is in desktop px, a per-submit rect in the window's")
	{
		// B at desktop x 400: the same numbers mean different places.
		std::vector<xrt_rect> b_flat = {rc(10, 10, 20, 20)};
		std::vector<xrt_rect> b_sticky = {rc(410, 110, 20, 20)};
		areas[0].flat_count = 0;
		areas[0].screen_flat_count = 0;
		areas[1].flat = b_flat.data();
		areas[1].flat_count = 1;
		areas[1].screen_flat = b_sticky.data();
		areas[1].screen_flat_count = 1;
		comp_weave_union v;
		comp_weave_windows_union(areas, 2, &v);
		REQUIRE(v.flat_count == 2);
		CHECK(same(v.flat[0], rc(410, 10, 20, 20)));
		CHECK(same(v.flat[1], rc(410, 110, 20, 20)));
	}
	SECTION("a 2D area changes the key")
	{
		areas[0].flat_count = 0;
		comp_weave_union v;
		comp_weave_windows_union(areas, 2, &v);
		CHECK(v.key != u.key);
	}
}

TEST_CASE("weave windows: the union never overruns its lists")
{
	std::vector<xrt_rect> many(200, rc(1, 1, 10, 10));
	std::vector<comp_weave_window_area> areas;
	for (uint32_t i = 0; i < XRT_WEAVE_MAX_WINDOWS; i++) {
		comp_weave_window_area a = area((int32_t)i * 100, 0, 100, 100, many);
		a.flat = many.data();
		a.flat_count = (uint32_t)many.size();
		a.screen_flat = many.data();
		a.screen_flat_count = (uint32_t)many.size();
		areas.push_back(a);
	}
	comp_weave_union u;
	comp_weave_windows_union(areas.data(), (uint32_t)areas.size(), &u);
	REQUIRE(u.any);
	CHECK(u.rect_count == COMP_WEAVE_UNION_MAX_RECTS);
	CHECK(u.flat_count <= COMP_WEAVE_UNION_MAX_FLAT);
	// Every window got its share of 3D rects: none was crowded out.
	for (uint32_t i = 0; i < XRT_WEAVE_MAX_WINDOWS; i++) {
		CHECK(u.rects[i * COMP_WEAVE_UNION_RECTS_PER_WINDOW].offset.w == (int32_t)i * 100 + 1);
	}
}

namespace {

struct FrameWin
{
	struct comp_weave_window_frame f = {};
	struct xrt_rect out[COMP_WEAVE_UNION_RECTS_PER_WINDOW];
	uint32_t n = 0;
	struct xrt_rect flat[COMP_WEAVE_FRAME_FLAT];
	uint32_t nf = 0;
	bool fresh = true;

	void
	submit(bool first, const std::vector<struct xrt_rect> &r, const std::vector<struct xrt_rect> &fl = {})
	{
		comp_weave_window_frame_note(&f, fresh, first, r.data(), (uint32_t)r.size(), fl.data(),
		                             (uint32_t)fl.size(), out, &n, flat, &nf);
		fresh = false;
	}
	//! A frame of @p tiles, split into submits of at most @p per.
	void
	frame(const std::vector<struct xrt_rect> &tiles, size_t per = 32)
	{
		for (size_t at = 0; at < tiles.size() || at == 0; at += per) {
			const size_t e = at + per < tiles.size() ? at + per : tiles.size();
			submit(at == 0, std::vector<struct xrt_rect>(tiles.begin() + at, tiles.begin() + e));
		}
	}
	bool
	covers(int x, int y) const
	{
		for (uint32_t i = 0; i < n; i++) {
			if (x >= out[i].offset.w && x < out[i].offset.w + out[i].extent.w && y >= out[i].offset.h &&
			    y < out[i].offset.h + out[i].extent.h) {
				return true;
			}
		}
		return false;
	}
	bool
	covers_all(const std::vector<struct xrt_rect> &tiles) const
	{
		for (const struct xrt_rect &t : tiles) {
			if (!covers(t.offset.w, t.offset.h) ||
			    !covers(t.offset.w + t.extent.w - 1, t.offset.h + t.extent.h - 1) ||
			    !covers(t.offset.w + t.extent.w / 2, t.offset.h + t.extent.h / 2)) {
				return false;
			}
		}
		return true;
	}
};

struct xrt_rect
tile(int x, int y, int w, int h)
{
	struct xrt_rect r = {};
	r.offset.w = x;
	r.offset.h = y;
	r.extent.w = w;
	r.extent.h = h;
	return r;
}

//! @p count tiles of 100x60 in rows of ten, 120 apart, 80 down.
std::vector<struct xrt_rect>
grid(int count)
{
	std::vector<struct xrt_rect> v;
	for (int i = 0; i < count; i++) {
		v.push_back(tile((i % 10) * 120, (i / 10) * 80, 100, 60));
	}
	return v;
}

} // namespace

TEST_CASE("weave window frame: below the limit the areas are the submit's, as given")
{
	FrameWin w;
	const std::vector<struct xrt_rect> t = grid(10);
	w.frame(t);
	REQUIRE(w.n == 10);
	REQUIRE(memcmp(w.out, t.data(), sizeof(t[0]) * 10) == 0);
	w.frame(t); // the next frame, the same
	REQUIRE(w.n == 10);
	REQUIRE(memcmp(w.out, t.data(), sizeof(t[0]) * 10) == 0);
	// 32 in one submit: still nothing merged.
	FrameWin x;
	const std::vector<struct xrt_rect> t32 = grid(32);
	x.frame(t32);
	x.frame(t32);
	REQUIRE(x.n == 32);
	REQUIRE(memcmp(x.out, t32.data(), sizeof(t32[0]) * 32) == 0);
}

TEST_CASE("weave window frame: a frame split over submits keeps every 3D tile")
{
	for (int count : {33, 80}) {
		CAPTURE(count);
		const std::vector<struct xrt_rect> t = grid(count);
		FrameWin w;
		w.frame(t);
		REQUIRE(w.n <= COMP_WEAVE_UNION_RECTS_PER_WINDOW);
		REQUIRE(w.covers_all(t));
		// The first tile is declared by the first submit only, the last by the last.
		REQUIRE(w.covers(50, 30));
		REQUIRE(w.covers(t.back().offset.w + 50, t.back().offset.h + 30));
		// Right of the grid and below it nothing became 3D.
		REQUIRE_FALSE(w.covers(1300, 30));
		REQUIRE_FALSE(w.covers(50, ((count + 9) / 10) * 80 + 40));

		// The frames after: after every submit the list is the same, rect for
		// rect, so nothing is redrawn while the page stands still.
		w.frame(t);
		const std::vector<struct xrt_rect> settled(w.out, w.out + w.n);
		for (int k = 0; k < 3; k++) {
			for (size_t at = 0; at < t.size(); at += 32) {
				const size_t e = at + 32 < t.size() ? at + 32 : t.size();
				w.submit(at == 0, std::vector<struct xrt_rect>(t.begin() + at, t.begin() + e));
				REQUIRE(w.n == settled.size());
				REQUIRE(memcmp(w.out, settled.data(), sizeof(settled[0]) * settled.size()) == 0);
				REQUIRE(w.covers_all(t));
			}
		}
	}
}

TEST_CASE("weave window frame: an area that goes away is out with the frame after, a new one is in at once")
{
	FrameWin w;
	std::vector<struct xrt_rect> t = grid(40);
	w.frame(t);
	w.frame(t);
	// The last row goes away and a tile far off appears, in the second submit.
	std::vector<struct xrt_rect> u(t.begin(), t.begin() + 30);
	u.push_back(tile(3000, 3000, 50, 50));
	w.submit(true, std::vector<struct xrt_rect>(u.begin(), u.begin() + 16));
	REQUIRE_FALSE(w.covers(3010, 3010));
	REQUIRE(w.covers(50, 3 * 80 + 30)); // the old row is still held: the frame is not over
	w.submit(false, std::vector<struct xrt_rect>(u.begin() + 16, u.end()));
	REQUIRE(w.covers(3010, 3010));
	REQUIRE(w.covers(50, 3 * 80 + 30));
	w.frame(u, 16);
	REQUIRE(w.covers(3010, 3010));
	REQUIRE_FALSE(w.covers(50, 3 * 80 + 30));
	REQUIRE(w.covers_all(u));

	// A window that was not woven in between starts over: nothing old comes back.
	w.fresh = true;
	w.submit(false, {tile(10, 10, 20, 20)});
	REQUIRE(w.n == 1);
	REQUIRE_FALSE(w.covers(3010, 3010));
}

TEST_CASE("weave window frame: 2D areas gather the same way and still win over merged 3D areas")
{
	FrameWin w;
	const std::vector<struct xrt_rect> t = grid(80);
	// A 2D strip across the second row of tiles, sent with the first submit
	// only, and 20 small ones with the second: more than the list holds.
	std::vector<struct xrt_rect> fl2;
	for (int i = 0; i < 20; i++) {
		fl2.push_back(tile(i * 50, 500, 30, 10));
	}
	for (int k = 0; k < 2; k++) {
		w.submit(true, std::vector<struct xrt_rect>(t.begin(), t.begin() + 32), {tile(0, 90, 1200, 20)});
		w.submit(false, std::vector<struct xrt_rect>(t.begin() + 32, t.begin() + 64), fl2);
		w.submit(false, std::vector<struct xrt_rect>(t.begin() + 64, t.end()));
	}
	REQUIRE(w.covers_all(t));
	REQUIRE(w.nf <= COMP_WEAVE_FRAME_FLAT);
	auto flat_covers = [&](int x, int y) {
		for (uint32_t i = 0; i < w.nf; i++) {
			if (x >= w.flat[i].offset.w && x < w.flat[i].offset.w + w.flat[i].extent.w &&
			    y >= w.flat[i].offset.h && y < w.flat[i].offset.h + w.flat[i].extent.h) {
				return true;
			}
		}
		return false;
	};
	// The strip is whole, although the 3D tiles around it were merged over it.
	for (int x = 0; x < 1200; x += 7) {
		REQUIRE(flat_covers(x, 90));
		REQUIRE(flat_covers(x, 109));
	}
	REQUIRE(w.covers(50, 100)); // 3D says yes here, 2D says no: the mask is 3D minus 2D
	for (const struct xrt_rect &r : fl2) {
		REQUIRE(flat_covers(r.offset.w, r.offset.h));
		REQUIRE(flat_covers(r.offset.w + 29, r.offset.h + 9));
	}
	REQUIRE_FALSE(flat_covers(50, 30)); // a tile away from every 2D area stays 3D
	REQUIRE_FALSE(flat_covers(50, 300));
}

TEST_CASE("weave windows union: two windows of one size that declare the same numbers are both in")
{
	// One full-window tile each, window-relative: the numbers are identical.
	const struct xrt_rect full = tile(0, 0, 1890, 2050);
	struct comp_weave_window_area a[2] = {};
	for (int i = 0; i < 2; i++) {
		a[i].contributes = true;
		a[i].x = i == 0 ? 15 : 1935;
		a[i].y = 7;
		a[i].w = 1890;
		a[i].h = 2050;
		a[i].rects = &full;
		a[i].rect_count = 1;
	}
	static struct comp_weave_union one, both, again;
	comp_weave_windows_union(a, 1, &one);
	comp_weave_windows_union(a, 2, &both);
	REQUIRE(one.rect_count == 1);
	REQUIRE(both.rect_count == 2);
	REQUIRE(both.x == 15);
	REQUIRE(both.w == 1935 + 1890 - 15);
	REQUIRE(both.rects[0].offset.w == 0);
	REQUIRE(both.rects[1].offset.w == 1920);
	REQUIRE(both.rects[1].extent.w == 1890);
	REQUIRE(both.key != one.key); // the second window joining is a change: the mask is drawn again
	// The second window alone is not the first alone either.
	comp_weave_windows_union(&a[1], 1, &again);
	REQUIRE(again.key != one.key);
	REQUIRE(again.x == 1935);
}

/*
 *
 * ADR-067: every woven window has a tracked viewer.
 *
 */

namespace {
const int64_t MS = 1000LL * 1000LL;
const int64_t FRAME = 16 * MS;
const int64_t HOLD = 3000 * MS; // the service passes its idle time; not the default, on purpose
} // namespace

TEST_CASE("weave window tracking: asked once at the first woven submit, never per frame")
{
	struct comp_weave_window_tracking t = {};
	REQUIRE(comp_weave_window_tracking_idle(&t, 5 * MS, HOLD, true) == 0); // nothing requested: nothing to end
	REQUIRE(comp_weave_window_tracking_next_ns(&t, HOLD) == 0);
	int64_t now = 1000 * MS;
	REQUIRE(comp_weave_window_tracking_woven(&t, now, true) == COMP_WEAVE_TRACKING_ASK);
	REQUIRE(comp_weave_window_tracking_requested(&t));
	for (int i = 0; i < 600; i++) {
		now += FRAME;
		REQUIRE(comp_weave_window_tracking_woven(&t, now, true) == 0);
		REQUIRE(comp_weave_window_tracking_idle(&t, now + FRAME / 2, HOLD, false) == 0);
	}
	REQUIRE(comp_weave_window_tracking_requested(&t));
	REQUIRE(comp_weave_window_tracking_next_ns(&t, HOLD) == now + HOLD);
}

TEST_CASE("weave window tracking: a window that does not write the mask is asked like the one that does")
{
	// The decision takes no mask, writer or lens input at all: two windows
	// with the same submits get the same requests, whichever carries.
	struct comp_weave_window_tracking writer = {}, other = {};
	REQUIRE(comp_weave_window_tracking_woven(&writer, 10 * MS, true) ==
	        comp_weave_window_tracking_woven(&other, 10 * MS, true));
	REQUIRE(comp_weave_window_tracking_requested(&other));
	// A hand-over is no event here: nothing is sent to either.
	REQUIRE(comp_weave_window_tracking_woven(&writer, 26 * MS, true) == 0);
	REQUIRE(comp_weave_window_tracking_woven(&other, 26 * MS, true) == 0);
}

TEST_CASE("weave window tracking: a short interruption sends nothing, a long one ends the request once")
{
	struct comp_weave_window_tracking t = {};
	int64_t now = 100 * MS;
	(void)comp_weave_window_tracking_woven(&t, now, true);
	// Not woven for just under the hold time: hidden for a moment, a navigation, a resize.
	REQUIRE(comp_weave_window_tracking_idle(&t, now + HOLD - 1, HOLD, false) == 0);
	REQUIRE(comp_weave_window_tracking_requested(&t));
	// Woven again: no second request, and the hold starts over.
	now += HOLD - 1;
	REQUIRE(comp_weave_window_tracking_woven(&t, now, true) == 0);
	REQUIRE(comp_weave_window_tracking_idle(&t, now + HOLD - 1, HOLD, false) == 0);
	// Covered, hidden, empty or flat for the hold time: ended, with the one read.
	REQUIRE(comp_weave_window_tracking_idle(&t, now + HOLD, HOLD, false) ==
	        (COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ));
	REQUIRE_FALSE(comp_weave_window_tracking_requested(&t));
	// Only once.
	REQUIRE(comp_weave_window_tracking_idle(&t, now + 10 * HOLD, HOLD, false) == 0);
	REQUIRE(comp_weave_window_tracking_idle(&t, now + 10 * HOLD, HOLD, true) == 0);
	REQUIRE(comp_weave_window_tracking_next_ns(&t, HOLD) == 0);
	// And woven again later: asked again.
	REQUIRE(comp_weave_window_tracking_woven(&t, now + 20 * HOLD, true) == COMP_WEAVE_TRACKING_ASK);
}

TEST_CASE("weave window tracking: a window or display processor that goes away ends the request at once")
{
	struct comp_weave_window_tracking t = {};
	(void)comp_weave_window_tracking_woven(&t, 100 * MS, true);
	REQUIRE(comp_weave_window_tracking_idle(&t, 100 * MS + FRAME, HOLD, true) ==
	        (COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ));
	REQUIRE_FALSE(comp_weave_window_tracking_requested(&t));
}

TEST_CASE("weave window tracking: a submit that hands no eyes back still has them read")
{
	struct comp_weave_window_tracking t = {};
	int64_t now = 100 * MS;
	// The request is applied at an eye read: the first one comes with it.
	REQUIRE(comp_weave_window_tracking_woven(&t, now, false) ==
	        (COMP_WEAVE_TRACKING_ASK | COMP_WEAVE_TRACKING_READ));
	int reads = 0;
	const int64_t end = now + 10 * COMP_WEAVE_TRACKING_READ_NS;
	int64_t last = now;
	while (now < end) {
		now += FRAME;
		const uint32_t acts = comp_weave_window_tracking_woven(&t, now, false);
		REQUIRE((acts & COMP_WEAVE_TRACKING_ASK) == 0);
		if ((acts & COMP_WEAVE_TRACKING_READ) != 0) {
			reads++;
			REQUIRE(now - last >= COMP_WEAVE_TRACKING_READ_NS); // not per frame
			REQUIRE(now - last < COMP_WEAVE_TRACKING_READ_NS + FRAME);
			last = now;
		}
	}
	REQUIRE(reads >= 9);
	// A submit that reads by itself needs none from us.
	struct comp_weave_window_tracking u = {};
	REQUIRE(comp_weave_window_tracking_woven(&u, 100 * MS, true) == COMP_WEAVE_TRACKING_ASK);
	REQUIRE(comp_weave_window_tracking_woven(&u, 100 * MS + 4 * COMP_WEAVE_TRACKING_READ_NS, true) == 0);
}

TEST_CASE("weave window tracking: the line is written on change only")
{
	struct comp_weave_window_tracking t = {};
	int64_t now = 100 * MS;
	(void)comp_weave_window_tracking_woven(&t, now, true);
	// Verbose: request and eye state.
	REQUIRE(comp_weave_window_tracking_log_due(&t, false, false, now, true));
	REQUIRE_FALSE(comp_weave_window_tracking_log_due(&t, false, false, now + FRAME, true));
	// Eyes without a tracked viewer are another state than no eyes.
	struct comp_weave_window_tracking v = t;
	REQUIRE(comp_weave_window_tracking_log_due(&v, true, false, now + COMP_WEAVE_TRACKING_LOG_MIN_NS, true));
	// The eyes change inside the minimum distance: held back, then written.
	REQUIRE_FALSE(comp_weave_window_tracking_log_due(&t, true, true, now + FRAME, true));
	REQUIRE(comp_weave_window_tracking_log_due(&t, true, true, now + COMP_WEAVE_TRACKING_LOG_MIN_NS, true));
	now += COMP_WEAVE_TRACKING_LOG_MIN_NS;
	REQUIRE_FALSE(comp_weave_window_tracking_log_due(&t, true, true, now + 10 * FRAME, true));
	// valid without a tracked viewer is another state than tracked.
	REQUIRE(comp_weave_window_tracking_log_due(&t, true, false, now + COMP_WEAVE_TRACKING_LOG_MIN_NS, true));
	// The end of the request is written at once, whatever the distance.
	(void)comp_weave_window_tracking_idle(&t, now + COMP_WEAVE_TRACKING_LOG_MIN_NS + 1, HOLD, true);
	REQUIRE(comp_weave_window_tracking_log_due(&t, true, false, now + COMP_WEAVE_TRACKING_LOG_MIN_NS + 1, true));

	// Not verbose: the request only, the eye state changes nothing.
	struct comp_weave_window_tracking q = {};
	(void)comp_weave_window_tracking_woven(&q, 100 * MS, true);
	REQUIRE(comp_weave_window_tracking_log_due(&q, false, false, 100 * MS, false));
	REQUIRE_FALSE(comp_weave_window_tracking_log_due(&q, true, true, 5000 * MS, false));
	REQUIRE_FALSE(comp_weave_window_tracking_log_due(&q, true, false, 9000 * MS, false));
	(void)comp_weave_window_tracking_idle(&q, 9000 * MS, HOLD, true);
	REQUIRE(comp_weave_window_tracking_log_due(&q, true, false, 9000 * MS, false));
}

TEST_CASE("weave window tracking: the camera rests on every way a window stops being woven")
{
	const int64_t t0 = 100 * MS;
	const uint32_t off = COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ;
	// Minimised, fully covered, held in 2D, empty, or a caller that went
	// silent: all of them are "no woven submit", and end after the idle time.
	{
		struct comp_weave_window_tracking t = {};
		(void)comp_weave_window_tracking_woven(&t, t0, true);
		REQUIRE(comp_weave_window_tracking_next_ns(&t, HOLD) == t0 + HOLD); // somebody looks again then
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + HOLD - 1, HOLD, false) == 0);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + HOLD, HOLD, false) == off);
		REQUIRE_FALSE(comp_weave_window_tracking_requested(&t));
	}
	// The idle time is the caller's: a longer one waits longer.
	{
		struct comp_weave_window_tracking t = {};
		(void)comp_weave_window_tracking_woven(&t, t0, true);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + HOLD, 2 * HOLD, false) == 0);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + 2 * HOLD, 2 * HOLD, false) == off);
	}
	// Closed, its display processor given back, its client crashed or
	// disconnected: at once, and with the read, before anything is destroyed.
	{
		struct comp_weave_window_tracking t = {};
		(void)comp_weave_window_tracking_woven(&t, t0, true);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0, HOLD, true) == off);
		REQUIRE_FALSE(comp_weave_window_tracking_requested(&t));
		REQUIRE(comp_weave_window_tracking_idle(&t, t0, HOLD, true) == 0); // told once
	}
	// "Keep the camera on between 3D pages" (idle time 0): not by time, but
	// still when the window or its display processor goes.
	{
		struct comp_weave_window_tracking t = {};
		(void)comp_weave_window_tracking_woven(&t, t0, true);
		REQUIRE(comp_weave_window_tracking_next_ns(&t, 0) == 0);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + 1000 * HOLD, 0, false) == 0);
		REQUIRE(comp_weave_window_tracking_requested(&t));
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + 1000 * HOLD, 0, true) == off);
	}
	// No path leaves a request standing: whatever happened before, "for good" ends in "not requested".
	for (uint32_t reasons = 0; reasons < 4; reasons++) {
		struct comp_weave_window_tracking t = {};
		t.reasons = reasons;
		t.woven_ns = t0;
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + 1, HOLD, true) == (reasons != 0 ? off : 0u));
		REQUIRE_FALSE(comp_weave_window_tracking_requested(&t));
	}
}

TEST_CASE("weave window tracking: the request is the OR of its reasons")
{
	const int64_t t0 = 100 * MS;
	const uint32_t off = COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ;
	const uint32_t SHARE = COMP_WEAVE_TRACKING_REASON_SHARE;
	// A share ends while the window still weaves: nothing is sent.
	{
		struct comp_weave_window_tracking t = {};
		REQUIRE(comp_weave_window_tracking_woven(&t, t0, true) == COMP_WEAVE_TRACKING_ASK);
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, true, t0) == 0); // already asked
		REQUIRE(std::string(comp_weave_window_tracking_reason_str(t.reasons)) == "woven+share");
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, false, t0 + FRAME) == 0);
		REQUIRE(comp_weave_window_tracking_requested(&t));
		REQUIRE(std::string(comp_weave_window_tracking_reason_str(t.reasons)) == "woven");
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + HOLD, HOLD, false) == off);
	}
	// The window stops weaving while a share goes on: nothing is sent, and
	// the window weaving again asks nothing twice.
	{
		struct comp_weave_window_tracking t = {};
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, true, t0) == COMP_WEAVE_TRACKING_ASK);
		REQUIRE(comp_weave_window_tracking_woven(&t, t0, true) == 0);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + HOLD, HOLD, false) == 0);
		REQUIRE(comp_weave_window_tracking_requested(&t));
		REQUIRE(std::string(comp_weave_window_tracking_reason_str(t.reasons)) == "share");
		REQUIRE(comp_weave_window_tracking_next_ns(&t, HOLD) == 0); // no time ends a share
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + 100 * HOLD, HOLD, false) == 0);
		REQUIRE(comp_weave_window_tracking_woven(&t, t0 + 101 * HOLD, true) == 0);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0 + 102 * HOLD, HOLD, false) == 0);
		// The share ends last: now it is taken back.
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, false, t0 + 103 * HOLD) == off);
		REQUIRE(std::string(comp_weave_window_tracking_reason_str(t.reasons)) == "none");
	}
	// Starting or ending a reason twice sends nothing twice.
	{
		struct comp_weave_window_tracking t = {};
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, false, t0) == 0);
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, true, t0) == COMP_WEAVE_TRACKING_ASK);
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, true, t0) == 0);
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, false, t0) == off);
		REQUIRE(comp_weave_window_tracking_reason(&t, SHARE, false, t0) == 0);
	}
	// A display processor that goes away ends both.
	{
		struct comp_weave_window_tracking t = {};
		(void)comp_weave_window_tracking_woven(&t, t0, true);
		(void)comp_weave_window_tracking_reason(&t, SHARE, true, t0);
		REQUIRE(comp_weave_window_tracking_idle(&t, t0, HOLD, true) == off);
		REQUIRE(t.reasons == 0);
	}
	// A change of the reasons is a line, also when the request itself stands.
	{
		struct comp_weave_window_tracking t = {};
		(void)comp_weave_window_tracking_woven(&t, t0, true);
		REQUIRE(comp_weave_window_tracking_log_due(&t, true, true, t0, false));
		(void)comp_weave_window_tracking_reason(&t, SHARE, true, t0 + 1);
		REQUIRE(comp_weave_window_tracking_log_due(&t, true, true, t0 + 1, false));
		REQUIRE_FALSE(comp_weave_window_tracking_log_due(&t, true, true, t0 + 2, false));
	}
}

/*
 *
 * ADR-067: whose display processor answers for the session's viewer.
 *
 */

namespace {
struct lead_fixture
{
	struct comp_weave_eye_lead_slot s[8] = {}; // five are the table, the rest is beyond it
	uint32_t lead = 0;
	void
	add(uint32_t i, uint64_t born, bool ready, bool woven)
	{
		s[i].live = true;
		s[i].born = born;
		s[i].dp_ready = ready;
		s[i].woven = woven;
	}
	uint32_t
	pick(uint32_t fallback)
	{
		lead = comp_weave_eye_lead_pick(s, 5, lead, fallback);
		return lead;
	}
};
} // namespace

TEST_CASE("weave eye lead: the oldest window that is woven now and has a display processor")
{
	lead_fixture f;
	f.add(1, 10, true, false); // the oldest, covered: today's lead
	f.add(2, 20, true, true);
	f.add(3, 30, true, true);
	REQUIRE(f.pick(1) == 2);
	// A woven window whose display processor is not there yet cannot answer.
	lead_fixture g;
	g.add(1, 10, false, true);
	g.add(2, 20, true, true);
	REQUIRE(g.pick(1) == 2);
	// Creation order decides, not the slot number.
	lead_fixture h;
	h.add(1, 30, true, true);
	h.add(3, 10, true, true);
	REQUIRE(h.pick(1) == 3);
	// A free slot is nobody, whatever was left in it.
	lead_fixture k;
	k.s[1].dp_ready = true;
	k.s[1].woven = true;
	k.add(2, 20, true, true);
	REQUIRE(k.pick(2) == 2);
	k.s[2].woven = false;
	REQUIRE(k.pick(4) == 4);
}

TEST_CASE("weave eye lead: no window woven, and no window objects, is the rule from before")
{
	lead_fixture f;
	REQUIRE(f.pick(0) == 0); // no window objects: the implicit window, as with the switch off
	f.add(1, 10, true, false);
	f.add(2, 20, true, false);
	REQUIRE(f.pick(1) == 1); // none woven: whatever stood for the session before
	REQUIRE(f.pick(2) == 2);
	// The implicit window is never picked for being "woven".
	f.s[0].live = true;
	f.s[0].dp_ready = true;
	f.s[0].woven = true;
	REQUIRE(f.pick(2) == 2);
	f.lead = 0;
	REQUIRE(f.pick(2) == 2);
}

TEST_CASE("weave eye lead: stays while its window is woven, no back and forth")
{
	lead_fixture f;
	f.add(1, 10, true, true);
	f.add(2, 20, true, true);
	REQUIRE(f.pick(1) == 1);
	// The older one is covered: the lead moves to the one that is woven.
	f.s[1].woven = false;
	REQUIRE(f.pick(1) == 2);
	// The older one comes back: the lead stays where it is.
	f.s[1].woven = true;
	REQUIRE(f.pick(1) == 2);
	// Covered and uncovered in turn, the other never: never a move.
	for (int i = 0; i < 20; i++) {
		f.s[1].woven = (i % 2) == 0;
		REQUIRE(f.pick(1) == 2);
	}
	// Only when the lead's own window stops being woven.
	f.s[1].woven = true;
	f.s[2].woven = false;
	REQUIRE(f.pick(1) == 1);
	// Its display processor given back, or the window closed: the same.
	f.s[2].woven = true;
	f.s[1].dp_ready = false;
	REQUIRE(f.pick(1) == 2);
	f.s[1].dp_ready = true;
	f.s[2].live = false;
	REQUIRE(f.pick(1) == 1);
	// A stale slot number from outside the table is not trusted.
	f.add(7, 1, true, true);
	f.lead = 7;
	REQUIRE(f.pick(1) == 1);
}

TEST_CASE("weave eye lead: a locate for a window that is not woven is answered by a woven one")
{
	// own_ready, own_woven, lead_is_other, lead_ready, lead_woven
	REQUIRE(comp_weave_eye_window_uses_own(true, true, true, true, true));         // woven: its own
	REQUIRE(comp_weave_eye_window_uses_own(true, true, false, true, true));        // it is the lead
	REQUIRE_FALSE(comp_weave_eye_window_uses_own(true, false, true, true, true));  // covered: not "lost"
	REQUIRE(comp_weave_eye_window_uses_own(true, false, true, true, false));       // nobody woven: as before
	REQUIRE(comp_weave_eye_window_uses_own(true, false, true, false, true));       // the lead cannot answer
	REQUIRE(comp_weave_eye_window_uses_own(true, false, false, true, true));       // the "lead" is itself
	REQUIRE_FALSE(comp_weave_eye_window_uses_own(false, false, true, true, true)); // no own: as before
	REQUIRE_FALSE(comp_weave_eye_window_uses_own(false, true, false, false, false));
}

namespace {
//! One window object of some session, as the service lists it for comp_weave_eye_cross_pick.
struct comp_weave_eye_cand
cross_cand(bool own, bool same_window, bool ready, bool woven, uint64_t born)
{
	struct comp_weave_eye_cand c = {};
	c.live = true;
	c.own = own;
	c.same_window = same_window;
	c.session_screen = true;
	c.dp_ready = ready;
	c.woven = woven;
	c.born = born;
	return c;
}
const bool OWN = true, OTHER = false, SAME = true, ELSEWHERE = false;
} // namespace

TEST_CASE("weave eye cross: a session that only locates is answered by the session that weaves the window")
{
	// The browser: the locating session's own object has no display processor,
	// the weaving session has objects for the same two OS windows.
	struct comp_weave_eye_cand c[] = {
	    cross_cand(OTHER, ELSEWHERE, true, true, 10), // the weaver's other window, older
	    cross_cand(OTHER, SAME, true, true, 20),      // the weaver's object for this window
	};
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 2, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(r.index == 1); // the same window before an older one elsewhere
	// A session-wide ask has no window: the oldest woven one on the screen.
	c[1].same_window = false;
	r = comp_weave_eye_cross_pick(c, 2, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(r.index == 0);
}

TEST_CASE("weave eye cross: the window is not woven, another one on the screen is")
{
	struct comp_weave_eye_cand c[] = {
	    cross_cand(OTHER, SAME, true, false, 10),     // this window: covered
	    cross_cand(OTHER, ELSEWHERE, true, true, 30), // woven
	    cross_cand(OTHER, ELSEWHERE, true, true, 20), // woven, older
	};
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 3, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(r.index == 2);
	// One on another screen does not answer for this one.
	c[2].session_screen = false;
	r = comp_weave_eye_cross_pick(c, 3, -1);
	REQUIRE(r.index == 1);
	c[1].session_screen = false;
	r = comp_weave_eye_cross_pick(c, 3, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(r.index == -1);
}

TEST_CASE("weave eye cross: a weaving window that is idle, destroyed, or whose session is gone does not answer")
{
	struct comp_weave_eye_cand c[] = {
	    cross_cand(OTHER, SAME, true, true, 10),
	    cross_cand(OTHER, ELSEWHERE, true, true, 20),
	};
	// Idle: its tracking request was taken back.
	c[0].woven = false;
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 2, 0);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(r.index == 1);
	// Its display processor given back, or not there yet.
	c[0].woven = true;
	c[0].dp_ready = false;
	REQUIRE(comp_weave_eye_cross_pick(c, 2, 0).index == 1);
	// Destroyed (the slot is free, whatever was left in it).
	c[0].dp_ready = true;
	c[0].live = false;
	REQUIRE(comp_weave_eye_cross_pick(c, 2, 0).index == 1);
	// The other one too: nobody, the rule from before (the nominal viewer).
	c[1].woven = false;
	r = comp_weave_eye_cross_pick(c, 2, 1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(r.index == -1);
	// The weaving session is gone: the service lists none of its windows.
	r = comp_weave_eye_cross_pick(c, 0, 1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
}

TEST_CASE("weave eye cross: two weaving sessions do not take turns")
{
	struct comp_weave_eye_cand c[] = {
	    cross_cand(OTHER, SAME, true, true, 20), // session A's object for this window
	    cross_cand(OTHER, SAME, true, true, 10), // session B's, older
	    cross_cand(OTHER, ELSEWHERE, true, true, 5),
	};
	int32_t cur = comp_weave_eye_cross_pick(c, 3, -1).index;
	REQUIRE(cur == 1); // the older
	// A is the one that answered: it stays, whatever B does.
	cur = 0;
	for (int i = 0; i < 20; i++) {
		c[1].woven = (i % 2) == 0;
		cur = comp_weave_eye_cross_pick(c, 3, cur).index;
		REQUIRE(cur == 0);
	}
	// It moves only when its own window stops being woven, and not back.
	c[1].woven = true;
	c[0].woven = false;
	cur = comp_weave_eye_cross_pick(c, 3, cur).index;
	REQUIRE(cur == 1);
	c[0].woven = true;
	REQUIRE(comp_weave_eye_cross_pick(c, 3, cur).index == 1);
	// One elsewhere that answered before does not keep a same-window one out.
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 3, 2);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(r.index == 1);
	// Among those elsewhere it is the same rule.
	c[0].same_window = false;
	c[1].same_window = false;
	REQUIRE(comp_weave_eye_cross_pick(c, 3, -1).index == 2);
	REQUIRE(comp_weave_eye_cross_pick(c, 3, 0).index == 0);
	// A stale index from outside the list is not trusted.
	REQUIRE(comp_weave_eye_cross_pick(c, 3, 7).index == 2);
	// Equal age: the first in the list.
	c[0].born = c[1].born = c[2].born = 1;
	REQUIRE(comp_weave_eye_cross_pick(c, 3, -1).index == 0);
}

TEST_CASE("weave eye cross: a woven window of the asking session comes first")
{
	struct comp_weave_eye_cand c[] = {
	    cross_cand(OTHER, SAME, true, true, 10),
	    cross_cand(OWN, ELSEWHERE, true, true, 99),
	};
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 2, 0);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_OWN); // its own table decides, as before
	REQUIRE(r.index == -1);
	// Its own window not woven (or without a display processor): the other session's.
	c[1].woven = false;
	r = comp_weave_eye_cross_pick(c, 2, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(r.index == 0);
	c[1].woven = true;
	c[1].dp_ready = false;
	REQUIRE(comp_weave_eye_cross_pick(c, 2, -1).from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
}

TEST_CASE("weave eye cross: no window objects anywhere is the rule from before")
{
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(nullptr, 0, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(r.index == -1);
	r = comp_weave_eye_cross_pick(nullptr, 0, 3);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	// Window objects that nobody weaves: the same.
	struct comp_weave_eye_cand c[] = {
	    cross_cand(OTHER, SAME, false, false, 10),
	    cross_cand(OWN, ELSEWHERE, false, false, 20),
	};
	r = comp_weave_eye_cross_pick(c, 2, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(r.index == -1);
}

/*
 *
 * ADR-067: why a window object is not created.
 *
 */

TEST_CASE("weave window create: only the session's own state can refuse")
{
	// switched_on, pipeline, is_window, implicit_bound, duplicate, live
	REQUIRE(comp_weave_window_create_refusal(true, true, true, false, false, 0) == COMP_WEAVE_CREATE_OK);
	// A session that reconnects starts empty: nothing to wait for. (What another
	// session holds is no input at all.)
	REQUIRE(comp_weave_window_create_refusal(true, true, true, false, false, XRT_WEAVE_MAX_WINDOWS - 1) ==
	        COMP_WEAVE_CREATE_OK);
	REQUIRE(comp_weave_window_create_refusal(false, true, true, false, false, 0) == COMP_WEAVE_CREATE_SWITCHED_OFF);
	REQUIRE(comp_weave_window_create_refusal(true, false, true, false, false, 0) == COMP_WEAVE_CREATE_NO_PIPELINE);
	REQUIRE(comp_weave_window_create_refusal(true, true, false, false, false, 0) == COMP_WEAVE_CREATE_NOT_A_WINDOW);
	REQUIRE(comp_weave_window_create_refusal(true, true, true, true, false, 0) == COMP_WEAVE_CREATE_IMPLICIT_BOUND);
	REQUIRE(comp_weave_window_create_refusal(true, true, true, false, true, 1) == COMP_WEAVE_CREATE_DUPLICATE);
	REQUIRE(comp_weave_window_create_refusal(true, true, true, false, false, XRT_WEAVE_MAX_WINDOWS) ==
	        COMP_WEAVE_CREATE_LIMIT);
	// The first reason in the order is the one named.
	REQUIRE(comp_weave_window_create_refusal(false, false, false, true, true, 99) ==
	        COMP_WEAVE_CREATE_SWITCHED_OFF);
	REQUIRE(comp_weave_window_create_refusal(true, true, false, true, true, 99) == COMP_WEAVE_CREATE_NOT_A_WINDOW);
	REQUIRE(comp_weave_window_create_refusal(true, true, true, true, true, 99) == COMP_WEAVE_CREATE_IMPLICIT_BOUND);
	REQUIRE(comp_weave_window_create_refusal(true, true, true, false, true, 99) == COMP_WEAVE_CREATE_DUPLICATE);
	// The table agrees on the limit.
	struct comp_weave_window_table t;
	comp_weave_window_table_init(&t);
	uint32_t slot = 0, id = 0;
	for (uint32_t i = 0; i < XRT_WEAVE_MAX_WINDOWS; i++) {
		REQUIRE(comp_weave_window_create_refusal(true, true, true, false, false, t.live) ==
		        COMP_WEAVE_CREATE_OK);
		REQUIRE(comp_weave_window_table_create(&t, &slot, &id) == XRT_SUCCESS);
	}
	REQUIRE(comp_weave_window_create_refusal(true, true, true, false, false, t.live) == COMP_WEAVE_CREATE_LIMIT);
	REQUIRE(comp_weave_window_table_create(&t, &slot, &id) == XRT_ERROR_WEAVE_WINDOW_LIMIT);
	// Every reason has a text of its own.
	for (int a = 1; a < COMP_WEAVE_CREATE_REASONS; a++) {
		REQUIRE(std::string(comp_weave_create_refusal_str((enum comp_weave_create_refusal)a)) != "unknown");
		for (int b = a + 1; b < COMP_WEAVE_CREATE_REASONS; b++) {
			REQUIRE(std::string(comp_weave_create_refusal_str((enum comp_weave_create_refusal)a)) !=
			        comp_weave_create_refusal_str((enum comp_weave_create_refusal)b));
		}
	}
}

TEST_CASE("weave window create: a refusal is logged once per session and reason")
{
	uint32_t seen = 0;
	REQUIRE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_IMPLICIT_BOUND));
	for (int i = 0; i < 100; i++) { // a caller that tries again
		REQUIRE_FALSE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_IMPLICIT_BOUND));
	}
	REQUIRE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_LIMIT)); // another reason
	REQUIRE_FALSE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_LIMIT));
	REQUIRE_FALSE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_IMPLICIT_BOUND));
	// Another session has its own.
	uint32_t other = 0;
	REQUIRE(comp_weave_create_refusal_log_due(&other, COMP_WEAVE_CREATE_IMPLICIT_BOUND));
	// A create that worked is never a line, and what is refused after it is news.
	REQUIRE_FALSE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_OK));
	REQUIRE(comp_weave_create_refusal_log_due(&seen, COMP_WEAVE_CREATE_LIMIT));
}

// Without window objects: the implicit window of a present-owner session
// answers through the same rule (comp_weave_eye_cand_implicit).

namespace {
const bool PRESENT_OWNER = true, NO_OBJECTS = false, NO_WORKSPACE = false, HAS_DP = true;
//! The asker is a present-owner itself (or has no session); an ordinary client is not.
const bool ASKER_PO = true, ASKER_ORDINARY = false;
} // namespace

TEST_CASE("weave eye cross: outside a workspace a present-owner's own implicit weave DP answers its locates")
{
	struct comp_weave_eye_cand c[] = {
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OWN, ELSEWHERE, ASKER_PO),
	};
	REQUIRE(comp_weave_eye_cross_pick(c, 1, -1).from == COMP_WEAVE_EYE_FROM_OWN);
	// Its own first, also while another session weaves too.
	struct comp_weave_eye_cand two[] = {
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OWN, ELSEWHERE, ASKER_PO),
	};
	REQUIRE(comp_weave_eye_cross_pick(two, 2, 0).from == COMP_WEAVE_EYE_FROM_OWN);
}

TEST_CASE("weave eye cross: the session that only locates is answered by the implicit window of the one that weaves")
{
	// The browser without window objects: the locating session has no display
	// processor of its own, the weaving session has one on its window.
	struct comp_weave_eye_cand c[] = {
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, false, OWN, ELSEWHERE, ASKER_PO),
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	};
	struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 2, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(r.index == 1);
	// A locate for a window object of the asker, bound to the OS window the other session weaves.
	c[1] = comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, SAME, ASKER_PO);
	r = comp_weave_eye_cross_pick(c, 2, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(r.index == 1);
}

TEST_CASE("weave eye cross: with no present-owner weaving, the rule from before answers")
{
	struct comp_weave_eye_cand c[] = {
	    // An ordinary client.
	    comp_weave_eye_cand_implicit(false, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	    // A present-owner that weaves on the shared panel DP, or is weave-idle released, or busy.
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, false, OTHER, ELSEWHERE, ASKER_PO),
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, false, OWN, ELSEWHERE, ASKER_PO),
	    // A session with window objects: they stand for it, not its implicit window.
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, true, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	    // Under a workspace controller the foreground override rule decides (#3100).
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, true, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, true, HAS_DP, OWN, ELSEWHERE, ASKER_PO),
	};
	const struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 6, -1);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(r.index == -1);
}

TEST_CASE("weave eye cross: two weaving present-owners do not take turns for a third session")
{
	struct comp_weave_eye_cand c[] = {
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO),
	};
	REQUIRE(comp_weave_eye_cross_pick(c, 2, -1).index == 0);
	REQUIRE(comp_weave_eye_cross_pick(c, 2, 1).index == 1); // stays with the one that answered
	c[1] = comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, false, OTHER, ELSEWHERE, ASKER_PO);
	REQUIRE(comp_weave_eye_cross_pick(c, 2, 1).index == 0); // it stopped weaving
}

TEST_CASE("weave eye cross: an ordinary client is not answered by a present-owner's implicit window")
{
	// An ordinary IPC client that the panel display processor weaves, next to a
	// browser that weaves its own window: the rule from before answers it.
	struct comp_weave_eye_cand c[] = {
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE,
	                                 ASKER_ORDINARY),
	    comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, SAME, ASKER_ORDINARY),
	};
	const struct comp_weave_eye_cross r = comp_weave_eye_cross_pick(c, 2, 0);
	REQUIRE(r.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(r.index == -1);
	// The same two for a present-owner asker, or a caller without a session.
	c[0] = comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OTHER, ELSEWHERE, ASKER_PO);
	REQUIRE(comp_weave_eye_cross_pick(c, 2, -1).from == COMP_WEAVE_EYE_FROM_SCREEN);
	// The asker's own implicit window does not depend on it.
	c[0] = comp_weave_eye_cand_implicit(PRESENT_OWNER, NO_OBJECTS, NO_WORKSPACE, HAS_DP, OWN, ELSEWHERE,
	                                    ASKER_ORDINARY);
	REQUIRE(comp_weave_eye_cross_pick(c, 2, -1).from == COMP_WEAVE_EYE_FROM_OWN);
}
