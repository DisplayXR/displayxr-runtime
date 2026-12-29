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
