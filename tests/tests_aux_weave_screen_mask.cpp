// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Pin the screen's 3D-area mask for several woven windows
 *         (u_weave_screen_mask.h, ADR-067 §6.3): union, clip by what can be
 *         seen, the content generation, the one writer per screen, and the
 *         implicit-window-or-window-objects rule.
 */

#include "catch_amalgamated.hpp"

#include "util/u_weave_screen_mask.h"
#include "util/u_weave_window_gate.h"
#include "util/u_weave_window_metrics.h"

#include <cstring>
#include <vector>

namespace {

struct u_wsm_window
window_with_area(int32_t x, int32_t y, int32_t w, int32_t h)
{
	struct u_wsm_window win = {};
	win.area_count = 1;
	win.areas[0] = {x, y, w, h};
	return win;
}

uint32_t
count_set(const uint8_t *mask, uint32_t n)
{
	uint32_t c = 0;
	for (uint32_t i = 0; i < n; i++) {
		REQUIRE((mask[i] == 0 || mask[i] == 255));
		c += mask[i] == 255;
	}
	return c;
}

uint8_t
at(const std::vector<uint8_t> &mask, uint32_t mask_w, uint32_t x, uint32_t y)
{
	return mask[(size_t)y * mask_w + x];
}

} // namespace

TEST_CASE("screen mask: dims round the screen up to whole cells")
{
	uint32_t w = 0, h = 0;
	REQUIRE(u_wsm_mask_dims(3840, 2160, 4, &w, &h));
	REQUIRE(w == 960);
	REQUIRE(h == 540);
	REQUIRE(u_wsm_mask_dims(1001, 7, 4, &w, &h));
	REQUIRE(w == 251);
	REQUIRE(h == 2);
	REQUIRE_FALSE(u_wsm_mask_dims(0, 10, 4, &w, &h));
	REQUIRE_FALSE(u_wsm_mask_dims(10, 10, 0, &w, &h));
}

TEST_CASE("screen mask: one window, exact at div 1, clipped by the screen")
{
	const uint32_t W = 64, H = 32;
	std::vector<uint8_t> out(W * H), tmp(W * H);
	// Hangs off the right and bottom edges: only the part on the screen counts.
	struct u_wsm_window win = window_with_area(60, 30, 100, 100);
	REQUIRE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == 4 * 2);
	REQUIRE(at(out, W, 60, 30) == 255);
	REQUIRE(at(out, W, 59, 30) == 0);
	REQUIRE(at(out, W, 63, 31) == 255);

	// Wholly off the screen (a window on another monitor): nothing.
	win = window_with_area(-500, 0, 100, 100);
	REQUIRE_FALSE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == 0);

	// A rect whose x + w would wrap a 32-bit sum is clipped, not wrapped.
	win = window_with_area(INT32_MAX - 2, 0, INT32_MAX, 10);
	REQUIRE_FALSE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	win = window_with_area(-10, -10, INT32_MAX, INT32_MAX);
	REQUIRE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == W * H);
}

TEST_CASE("screen mask: 2D areas are cut out of a window's 3D areas")
{
	const uint32_t W = 40, H = 20;
	std::vector<uint8_t> out(W * H), tmp(W * H);
	struct u_wsm_window win = window_with_area(0, 0, 40, 20);
	win.flat_count = 1;
	win.flat[0] = {10, 5, 20, 10};
	REQUIRE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == 40 * 20 - 20 * 10);
	REQUIRE(at(out, W, 10, 5) == 0);
	REQUIRE(at(out, W, 29, 14) == 0);
	REQUIRE(at(out, W, 9, 5) == 255);
	REQUIRE(at(out, W, 30, 14) == 255);

	// A 2D area that covers every 3D area leaves nothing.
	win.flat[0] = {-5, -5, 100, 100};
	REQUIRE_FALSE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
}

TEST_CASE("screen mask: rounding never loses a 3D area")
{
	// 16x8 px screen, 4 px cells -> 4x2 cells.
	const uint32_t W = 16, H = 8, D = 4;
	std::vector<uint8_t> out(4 * 2), tmp(4 * 2);
	// One pixel of 3D in cell (1,0): the cell is 3D.
	struct u_wsm_window win = window_with_area(5, 1, 1, 1);
	REQUIRE(u_wsm_raster_window(&win, W, H, D, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), 8) == 1);
	REQUIRE(at(out, 4, 1, 0) == 255);

	// A 2D area clears only the cells it covers completely: px 2..9 covers
	// cell 1 (4..7) completely, cells 0 and 2 partly.
	win = window_with_area(0, 0, 16, 4);
	win.flat_count = 1;
	win.flat[0] = {2, 0, 8, 4};
	REQUIRE(u_wsm_raster_window(&win, W, H, D, out.data(), tmp.data()));
	REQUIRE(at(out, 4, 0, 0) == 255);
	REQUIRE(at(out, 4, 1, 0) == 0);
	REQUIRE(at(out, 4, 2, 0) == 255);
	REQUIRE(at(out, 4, 3, 0) == 255);

	// A visible sliver keeps the cell it touches.
	win = window_with_area(0, 0, 16, 8);
	win.visible_known = true;
	win.visible_count = 1;
	win.visible[0] = {11, 6, 1, 1};
	REQUIRE(u_wsm_raster_window(&win, W, H, D, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), 8) == 1);
	REQUIRE(at(out, 4, 2, 1) == 255);
}

TEST_CASE("screen mask: a 2D area reaching the screen edge clears the cut edge cell")
{
	// 10 px wide at 4 px cells: the last cell is 2 px wide (px 8, 9).
	const uint32_t W = 10, H = 4, D = 4;
	std::vector<uint8_t> out(3), tmp(3);
	struct u_wsm_window win = window_with_area(0, 0, 10, 4);
	win.flat_count = 1;
	win.flat[0] = {4, 0, 6, 4};
	REQUIRE(u_wsm_raster_window(&win, W, H, D, out.data(), tmp.data()));
	REQUIRE(out[0] == 255);
	REQUIRE(out[1] == 0);
	REQUIRE(out[2] == 0);
}

TEST_CASE("screen mask: a window is clipped by what can be seen of it")
{
	const uint32_t W = 100, H = 50;
	std::vector<uint8_t> out(W * H), tmp(W * H);
	struct u_wsm_window win = window_with_area(10, 10, 60, 30);

	// Not known (no desktop-shell source, or an old one): wholly visible.
	win.visible_known = false;
	REQUIRE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == 60 * 30);

	// Known: the right half is under another window (also one of the same app).
	win.visible_known = true;
	win.visible_count = 1;
	win.visible[0] = {0, 0, 40, 50};
	REQUIRE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == 30 * 30);
	REQUIRE(at(out, W, 39, 10) == 255);
	REQUIRE(at(out, W, 40, 10) == 0);

	// Known and nothing visible (covered, minimised): no area at all.
	win.visible_count = 0;
	REQUIRE_FALSE(u_wsm_raster_window(&win, W, H, 1, out.data(), tmp.data()));
	REQUIRE(count_set(out.data(), W * H) == 0);
}

TEST_CASE("screen mask: the union of several windows, each clipped by its own visible parts")
{
	const uint32_t W = 100, H = 50;
	std::vector<uint8_t> mask(W * H), a(W * H), b(W * H);
	// Two windows of one app side by side, and a third one fully covered.
	struct u_wsm_window left = window_with_area(0, 0, 30, 50);
	struct u_wsm_window right = window_with_area(60, 0, 30, 50);
	struct u_wsm_window covered = window_with_area(30, 0, 30, 50);
	covered.visible_known = true;
	covered.visible_count = 0;
	// The right one is half under the covered one's occluder.
	right.visible_known = true;
	right.visible_count = 1;
	right.visible[0] = {75, 0, 25, 50};

	const struct u_wsm_window *wins[3] = {&left, &right, &covered};
	bool contributes[3] = {};
	REQUIRE(u_wsm_raster(wins, 3, W, H, 1, mask.data(), a.data(), b.data(), contributes));
	REQUIRE(contributes[0]);
	REQUIRE(contributes[1]);
	REQUIRE_FALSE(contributes[2]);
	REQUIRE(count_set(mask.data(), W * H) == 30 * 50 + 15 * 50);
	REQUIRE(at(mask, W, 0, 0) == 255);
	REQUIRE(at(mask, W, 45, 20) == 0); // the covered window's area
	REQUIRE(at(mask, W, 74, 20) == 0);
	REQUIRE(at(mask, W, 75, 20) == 255);

	// One window's 2D area does not cut another window's 3D area.
	struct u_wsm_window under = window_with_area(0, 0, 100, 50);
	struct u_wsm_window over = window_with_area(10, 10, 20, 20);
	over.flat_count = 1;
	over.flat[0] = {10, 10, 20, 20};
	const struct u_wsm_window *two[2] = {&under, &over};
	REQUIRE(u_wsm_raster(two, 2, W, H, 1, mask.data(), a.data(), b.data(), nullptr));
	REQUIRE(count_set(mask.data(), W * H) == W * H);

	// No window at all: an all-zero mask.
	REQUIRE_FALSE(u_wsm_raster(nullptr, 0, W, H, 1, mask.data(), a.data(), b.data(), nullptr));
	REQUIRE(count_set(mask.data(), W * H) == 0);
}

TEST_CASE("screen mask: the generation follows the content, not the reports")
{
	struct u_wsm_screen s = {};
	REQUIRE(u_wsm_screen_set_size(&s, 200, 100, 2));
	REQUIRE(s.mask_w == 100);
	REQUIRE(s.mask_h == 50);
	const uint64_t seq0 = s.seq;
	REQUIRE(seq0 != 0);
	REQUIRE_FALSE(s.any);

	struct u_wsm_window a = window_with_area(0, 0, 50, 50);
	REQUIRE(u_wsm_screen_set(&s, 1, &a, true, 100));
	const uint64_t seq1 = s.seq;
	const uint64_t hash1 = s.hash;
	REQUIRE(seq1 != seq0);
	REQUIRE(s.any);
	REQUIRE(u_wsm_screen_contributes(&s, 1));

	// The same report again (every frame of a still window): nothing moves.
	for (int i = 0; i < 10; i++) {
		REQUIRE(u_wsm_screen_set(&s, 1, &a, true, 200 + i));
	}
	REQUIRE(s.seq == seq1);
	REQUIRE(s.hash == hash1);

	// A second window inside the first one's area: reported, but same bytes.
	struct u_wsm_window inside = window_with_area(10, 10, 20, 20);
	REQUIRE(u_wsm_screen_set(&s, 2, &inside, true, 300));
	REQUIRE(s.seq == seq1);
	REQUIRE(u_wsm_screen_contributes(&s, 2));

	// It moves out: the content changes, so does the generation.
	inside = window_with_area(100, 10, 20, 20);
	REQUIRE(u_wsm_screen_set(&s, 2, &inside, true, 400));
	REQUIRE(s.seq != seq1);
	const uint64_t seq2 = s.seq;

	// It goes away: back to the first content, a new generation, the old hash.
	u_wsm_screen_remove(&s, 2);
	REQUIRE(s.seq != seq2);
	REQUIRE(s.hash == hash1);

	// The last window reports no area (its submit of none): an empty mask.
	struct u_wsm_window none = {};
	REQUIRE(u_wsm_screen_set(&s, 1, &none, true, 500));
	REQUIRE_FALSE(s.any);
	REQUIRE_FALSE(u_wsm_screen_contributes(&s, 1));

	// Another screen size is another mask.
	const uint64_t seq3 = s.seq;
	REQUIRE(u_wsm_screen_set_size(&s, 400, 100, 2));
	REQUIRE(s.seq != seq3);
	REQUIRE(s.mask_w == 200);
	// The same size again changes nothing.
	const uint64_t seq4 = s.seq;
	REQUIRE(u_wsm_screen_set_size(&s, 400, 100, 2));
	REQUIRE(s.seq == seq4);

	u_wsm_screen_fini(&s);
	REQUIRE(s.mask == nullptr);
}

TEST_CASE("screen mask: one writer per screen, the oldest window that can carry")
{
	struct u_wsm_screen s = {};
	REQUIRE(u_wsm_screen_set_size(&s, 100, 100, 1));
	const int64_t forever = INT64_MAX;
	REQUIRE(u_wsm_screen_elect(&s, 0, forever) == 0);

	struct u_wsm_window a = window_with_area(0, 0, 10, 10);
	// Window 5 cannot carry (its display processor takes no mask).
	REQUIRE(u_wsm_screen_set(&s, 5, &a, false, 0));
	REQUIRE(u_wsm_screen_elect(&s, 0, forever) == 0);
	REQUIRE(u_wsm_screen_set(&s, 9, &a, true, 0));
	REQUIRE(u_wsm_screen_elect(&s, 0, forever) == 9);
	// An older one appears later: the writer does not change while it lives.
	REQUIRE(u_wsm_screen_set(&s, 7, &a, true, 0));
	REQUIRE(u_wsm_screen_elect(&s, 0, forever) == 9);
	// It goes: the oldest that can carry takes over.
	REQUIRE(u_wsm_screen_set(&s, 8, &a, true, 0));
	u_wsm_screen_remove(&s, 9);
	REQUIRE(u_wsm_screen_elect(&s, 0, forever) == 7);
	// With a staleness bound, a writer that stopped reporting hands over.
	REQUIRE(u_wsm_screen_set(&s, 8, &a, true, 1000));
	REQUIRE(u_wsm_screen_elect(&s, 1000, 500) == 8);
	u_wsm_screen_remove(&s, 8);
	u_wsm_screen_remove(&s, 7);
	REQUIRE(u_wsm_screen_elect(&s, 1000, forever) == 0);

	// The table is bounded; a window it cannot hold is refused, not dropped silently.
	for (uint64_t o = 100; o < 100 + U_WSM_MAX_ENTRIES - 1; o++) {
		REQUIRE(u_wsm_screen_set(&s, o, &a, true, 0));
	}
	REQUIRE_FALSE(u_wsm_screen_set(&s, 9999, &a, true, 0));
	REQUIRE_FALSE(u_wsm_screen_set(&s, 0, &a, true, 0));
	u_wsm_screen_fini(&s);
}

TEST_CASE("window gate: the display held in 2D by the user or a controller, never by a read-back")
{
	// The hold is the runtime's own policy: the user's key or a controller's 2D.
	REQUIRE_FALSE(u_weave_display_held_2d(false, -1));
	REQUIRE(u_weave_display_held_2d(true, -1));
	REQUIRE(u_weave_display_held_2d(false, 0));
	REQUIRE_FALSE(u_weave_display_held_2d(false, 1));
	REQUIRE(u_weave_display_held_2d(true, 1)); // the user's 2D key under a controller's 3D

	// The more lasting reason wins: no screen, hidden, held in 2D, not ready.
	REQUIRE(u_weave_window_gate(false, false, false, false) == XRT_WEAVE_WINDOW_STATE_NONE);
	REQUIRE(u_weave_window_gate(false, false, true, false) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	REQUIRE(u_weave_window_gate(false, false, true, true) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	REQUIRE(u_weave_window_gate(false, true, true, false) == XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN);
	REQUIRE(u_weave_window_gate(true, true, true, true) == XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN);
	REQUIRE(u_weave_window_gate(false, false, false, true) == XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY);
	REQUIRE((int)XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D == 8);
}

TEST_CASE("window gate: 2D chosen takes the window's areas out of the mask; released puts them back")
{
	// What weave_window_pre_submit / _post_submit do with the screen's mask,
	// replayed with the same calls: a held window reports nothing, a woven one
	// its areas.
	struct u_wsm_screen s = {};
	REQUIRE(u_wsm_screen_set_size(&s, 200, 100, 2));
	const int64_t forever = INT64_MAX;
	const struct u_wsm_window none = {};
	struct u_wsm_window a = window_with_area(0, 0, 60, 40);
	struct u_wsm_window b = window_with_area(100, 0, 40, 40);

	auto submit = [&](uint64_t owner, const struct u_wsm_window *areas, bool user_2d, int controller,
	                  int64_t t) -> enum xrt_weave_window_state_kind {
		const enum xrt_weave_window_state_kind g =
		    u_weave_window_gate(false, false, u_weave_display_held_2d(user_2d, controller), false);
		if (g != XRT_WEAVE_WINDOW_STATE_NONE) {
			REQUIRE(u_wsm_screen_set(&s, owner, &none, true, t)); // pre_submit: out of the mask
			(void)u_wsm_screen_elect(&s, t, forever);
			return g;
		}
		REQUIRE(u_wsm_screen_set(&s, owner, areas, true, t)); // post_submit: the areas
		(void)u_wsm_screen_elect(&s, t, forever);
		return XRT_WEAVE_WINDOW_STATE_WOVEN;
	};

	// Two windows woven: both in the mask.
	REQUIRE(submit(1, &a, false, -1, 10) == XRT_WEAVE_WINDOW_STATE_WOVEN);
	REQUIRE(submit(2, &b, false, -1, 10) == XRT_WEAVE_WINDOW_STATE_WOVEN);
	const uint64_t hash_woven = s.hash;
	REQUIRE(s.any);
	REQUIRE(u_wsm_screen_contributes(&s, 1));
	REQUIRE(u_wsm_screen_contributes(&s, 2));

	// The user picks 2D: each window's next submit is state 8, its areas leave.
	REQUIRE(submit(1, &a, true, -1, 20) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	REQUIRE_FALSE(u_wsm_screen_contributes(&s, 1));
	REQUIRE(s.any); // window 2 has not submitted since
	REQUIRE(submit(2, &b, true, -1, 20) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	REQUIRE_FALSE(s.any); // nothing 3D on the screen: the mask is cleared
	REQUIRE(submit(1, &a, true, -1, 30) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D); // it keeps submitting

	// The user picks 3D again: the next submit is WOVEN, the areas are back.
	REQUIRE(submit(1, &a, false, -1, 40) == XRT_WEAVE_WINDOW_STATE_WOVEN);
	REQUIRE(u_wsm_screen_contributes(&s, 1));
	REQUIRE(submit(2, &b, false, -1, 40) == XRT_WEAVE_WINDOW_STATE_WOVEN);
	REQUIRE(s.hash == hash_woven);

	// A workspace controller's 2D holds the same way, and its 3D (or leaving) ends it.
	REQUIRE(submit(1, &a, false, 0, 50) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	REQUIRE_FALSE(u_wsm_screen_contributes(&s, 1));
	REQUIRE(submit(1, &a, false, 1, 60) == XRT_WEAVE_WINDOW_STATE_WOVEN);
	REQUIRE(submit(1, &a, false, 0, 70) == XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D);
	REQUIRE(submit(1, &a, false, -1, 80) == XRT_WEAVE_WINDOW_STATE_WOVEN);
	REQUIRE(s.hash == hash_woven);
	u_wsm_screen_fini(&s);
}

TEST_CASE("mask sync: the carrier publishes every generation, an empty one too; a clear is only for a former carrier")
{
	using F = struct u_wsm_sync_facts;
	// The carrier, nothing published yet, a mask with a 3D area: publish.
	F f = {true, true, true, 1, false, 0, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_PUBLISH);
	// A screen that starts with zero 3D areas: the carrier publishes the EMPTY mask.
	f = {true, true, false, 1, false, 0, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_PUBLISH_EMPTY);
	// Up to date: nothing, empty or not.
	f = {true, true, false, 3, true, 3, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_NOTHING);
	f = {true, true, true, 3, true, 3, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_NOTHING);
	// The last 3D area went (a new generation): publish empty, never clear.
	f = {true, true, false, 4, true, 3, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_PUBLISH_EMPTY);
	// Not the carrier: holds nothing -> nothing; holds a mask -> clear, but
	// only once the carrier holds one (make before break).
	f = {false, true, true, 4, false, 0, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_NOTHING);
	f = {false, true, true, 4, true, 3, false};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_NOTHING);
	f = {false, true, true, 4, true, 3, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_CLEAR);
	f = {false, true, false, 4, true, 3, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_CLEAR);
	// No screen: whoever holds a mask clears.
	f = {true, false, false, 4, true, 3, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_CLEAR);
	f = {true, false, false, 4, false, 0, true};
	REQUIRE(u_wsm_sync_decide(&f) == U_WSM_SYNC_NOTHING);
}

TEST_CASE("mask sync: replay of two windows, empty start, last area gone, carrier change")
{
	// Two display-processor instances that take a mask, driven the way
	// weave_mask_report drives them: the carrier first, then the others.
	struct inst
	{
		uint64_t owner;
		bool published;
		uint64_t published_seq;
		bool held_empty;
		int publishes, empty_publishes, clears;
	};
	struct u_wsm_screen s = {};
	REQUIRE(u_wsm_screen_set_size(&s, 200, 100, 2));
	const int64_t forever = INT64_MAX;
	const struct u_wsm_window none = {};
	struct u_wsm_window a = window_with_area(0, 0, 60, 40);
	inst i1 = {1, false, 0, false, 0, 0, 0};
	inst i2 = {2, false, 0, false, 0, 0, 0};
	std::vector<inst *> all = {&i1, &i2};
	std::vector<int> lens_holders; // after each sync pass: how many instances hold a mask

	auto holds = [&](uint64_t owner) {
		for (inst *i : all) {
			if (i->owner == owner) {
				return i->published;
			}
		}
		return true; // no such instance: nobody to wait for
	};
	auto sync_one = [&](inst *i) {
		const bool is_carrier = s.carrier == i->owner;
		const struct u_wsm_sync_facts f = {is_carrier,
		                                   s.mask != nullptr,
		                                   s.any,
		                                   s.seq,
		                                   i->published,
		                                   i->published_seq,
		                                   is_carrier || s.carrier == 0 || holds(s.carrier)};
		switch (u_wsm_sync_decide(&f)) {
		case U_WSM_SYNC_PUBLISH:
			i->published = true;
			i->published_seq = s.seq;
			i->held_empty = false;
			i->publishes++;
			break;
		case U_WSM_SYNC_PUBLISH_EMPTY:
			// What is uploaded is the screen's own bytes: all zero.
			REQUIRE(count_set(s.mask, s.mask_w * s.mask_h) == 0);
			i->published = true;
			i->published_seq = s.seq;
			i->held_empty = true;
			i->empty_publishes++;
			break;
		case U_WSM_SYNC_CLEAR:
			i->published = false;
			i->published_seq = 0;
			i->clears++;
			break;
		case U_WSM_SYNC_NOTHING: break;
		}
		int n = 0;
		for (inst *j : all) {
			n += j->published ? 1 : 0;
		}
		lens_holders.push_back(n);
	};
	auto sync_all = [&]() {
		for (int pass = 0; pass < 2; pass++) {
			for (inst *i : all) {
				if ((s.carrier == i->owner) == (pass == 0)) {
					sync_one(i);
				}
			}
		}
	};
	auto report = [&](uint64_t owner, const struct u_wsm_window *w, int64_t t) {
		REQUIRE(u_wsm_screen_set(&s, owner, w, true, t));
		(void)u_wsm_screen_elect(&s, t, forever);
		sync_all();
	};

	// Both windows start with nothing declared: the carrier (the oldest)
	// publishes the EMPTY mask; nobody clears.
	report(1, &none, 10);
	report(2, &none, 10);
	REQUIRE(s.carrier == 1);
	REQUIRE_FALSE(s.any);
	REQUIRE(i1.published);
	REQUIRE(i1.held_empty);
	REQUIRE(i1.empty_publishes == 1);
	REQUIRE(i2.published == false);
	REQUIRE(i1.clears + i2.clears == 0);

	// Window 2 declares a 3D area: the carrier publishes it.
	report(2, &a, 20);
	REQUIRE(s.any);
	REQUIRE(i1.publishes == 1);
	REQUIRE_FALSE(i1.held_empty);
	const uint64_t seq_3d = s.seq;

	// Its last area goes: a NEW generation, published empty, not a clear.
	report(2, &none, 30);
	REQUIRE_FALSE(s.any);
	REQUIRE(s.seq != seq_3d);
	REQUIRE(i1.held_empty);
	REQUIRE(i1.empty_publishes == 2);
	REQUIRE(i1.published_seq == s.seq);
	REQUIRE(i1.clears == 0);

	// The same report again: same generation, nothing sent.
	const int calls = i1.publishes + i1.empty_publishes;
	report(2, &none, 40);
	REQUIRE(i1.publishes + i1.empty_publishes == calls);

	// The carrier leaves while window 2 has a 3D area: window 2's instance
	// publishes first, then window 1's clears (teardown), never zero holders.
	report(2, &a, 50);
	lens_holders.clear();
	u_wsm_screen_remove(&s, 1);
	REQUIRE(u_wsm_screen_elect(&s, 60, forever) == 2);
	sync_all(); // window 1 is not the carrier any more
	REQUIRE(i2.published);
	REQUIRE(i2.publishes == 1);
	REQUIRE_FALSE(i1.published);
	REQUIRE(i1.clears == 1);
	for (int n : lens_holders) {
		REQUIRE(n >= 1);
	}

	// A former carrier whose successor has not taken the mask yet holds on.
	struct u_wsm_screen s2 = {};
	REQUIRE(u_wsm_screen_set_size(&s2, 200, 100, 2));
	REQUIRE(u_wsm_screen_set(&s2, 5, &a, true, 0));
	REQUIRE(u_wsm_screen_set(&s2, 6, &a, true, 0));
	REQUIRE(u_wsm_screen_elect(&s2, 0, forever) == 5);
	u_wsm_screen_remove(&s2, 5);
	REQUIRE(u_wsm_screen_elect(&s2, 0, forever) == 6);
	const struct u_wsm_sync_facts old_carrier = {false, true, s2.any, s2.seq, true, 1, false};
	REQUIRE(u_wsm_sync_decide(&old_carrier) == U_WSM_SYNC_NOTHING);
	u_wsm_screen_fini(&s2);
	u_wsm_screen_fini(&s);
}

TEST_CASE("hardware state: a lens change is told only when two reads 250 ms apart agree")
{
	const int64_t ms = 1000 * 1000;
	const int64_t q = U_WEAVE_HW_CONFIRM_NS;
	REQUIRE(q == 250 * ms);

	// What weave_mask_report does with each read: told = the session's state.
	uint8_t told = 0; // nothing told yet: assumed 3D
	uint8_t pending = 0;
	int64_t pending_ns = 0;
	int events = 0;
	auto read = [&](bool is_3d, int64_t t) {
		if (u_weave_hw_confirm(told, &pending, &pending_ns, is_3d, t, q)) {
			told = is_3d ? 2 : 1;
			events++;
		}
	};

	// Bring-up: the lens reads off, then on (the weaver brought it up): no event.
	read(false, 0);
	read(true, 280 * ms);
	REQUIRE(events == 0);
	REQUIRE(told == 0);
	read(true, 560 * ms);
	REQUIRE(events == 0);

	// A panel that really is 2D: off then off, 250 ms apart = one event.
	told = 0;
	pending = 0;
	events = 0;
	read(false, 0);
	REQUIRE(events == 0);
	read(false, 251 * ms);
	REQUIRE(events == 1);
	REQUIRE(told == 1);
	read(false, 502 * ms); // stays 2D: nothing more
	REQUIRE(events == 1);

	// A second read of the same candidate too soon (a read on a mask change)
	// does not count; the next one 250 ms after the first does.
	read(true, 600 * ms);
	read(true, 700 * ms);
	REQUIRE(events == 1);
	read(true, 851 * ms);
	REQUIRE(events == 2);
	REQUIRE(told == 2);

	// A later real change = one event, and a flicker in between is never told.
	read(false, 2000 * ms);
	read(true, 2251 * ms); // flicker back: the candidate is dropped
	read(false, 2502 * ms);
	REQUIRE(events == 2);
	read(false, 2753 * ms);
	REQUIRE(events == 3);
	REQUIRE(told == 1);
	read(false, 3004 * ms);
	REQUIRE(events == 3);
}

TEST_CASE("hardware state: a resting window's change is confirmed without another submit (#3194)")
{
	const int64_t ms = 1000 * 1000;
	const int64_t q = U_WEAVE_HW_CONFIRM_NS;
	const int64_t follow = U_WEAVE_HW_FOLLOW_NS;
	REQUIRE(follow >= 4 * q);

	// Never read: nothing due (the first read comes with a submit).
	REQUIRE(u_weave_hw_followup_due(0, 0, 0, 0, q) == 0);
	// Read long ago, nothing pending, no follow window: nothing due.
	REQUIRE(u_weave_hw_followup_due(0, 0, 100 * ms, 0, q) == 0);
	// A pending candidate is always followed: no sooner than 250 ms after it
	// was first read, and 250 ms after the last read.
	REQUIRE(u_weave_hw_followup_due(1, 100 * ms, 100 * ms, 0, q) == 350 * ms);
	REQUIRE(u_weave_hw_followup_due(1, 100 * ms, 200 * ms, 0, q) == 450 * ms);
	REQUIRE(u_weave_hw_followup_due(1, 300 * ms, 200 * ms, 0, q) == 550 * ms);
	// Nothing pending but inside the follow window: the next read 250 ms on;
	// past its end, none.
	REQUIRE(u_weave_hw_followup_due(0, 0, 100 * ms, 2100 * ms, q) == 350 * ms);
	REQUIRE(u_weave_hw_followup_due(0, 0, 2000 * ms, 2100 * ms, q) == 0);

	// The engine, as weave_windows_hw_read_locked + the follow thread drive it.
	uint8_t told = 0; // assumed 3D
	uint8_t pending = 0;
	int64_t pending_ns = 0;
	int64_t read_ns = 0;
	int64_t follow_until = 0;
	int events = 0;
	int64_t told_at = 0;
	bool lens_3d = true;
	auto read = [&](int64_t t, bool mask_changed) {
		if (mask_changed) {
			follow_until = t + follow;
		}
		read_ns = t;
		if (u_weave_hw_confirm(told, &pending, &pending_ns, lens_3d, t, q)) {
			told = lens_3d ? 2 : 1;
			told_at = t;
			events++;
		}
	};
	// Run the follow thread until @p end: every read that comes due is taken.
	auto rest_until = [&](int64_t end) {
		for (;;) {
			const int64_t due = u_weave_hw_followup_due(pending, pending_ns, read_ns, follow_until, q);
			if (due == 0 || due > end) {
				return;
			}
			read(due, false);
		}
	};

	// 3D page up and confirmed 3D: nothing to tell, nothing pending.
	read(0, true);
	rest_until(5000 * ms);
	REQUIRE(events == 0);
	REQUIRE(u_weave_hw_followup_due(pending, pending_ns, read_ns, follow_until, q) == 0);

	// The page goes 2D: one empty submit (the mask's "any" changes), then the
	// client rests. The lens still reads 3D at that submit and switches 150 ms
	// later. Without the follow thread no further read would ever come.
	read(10000 * ms, true);
	REQUIRE(events == 0);
	REQUIRE(pending == 0);
	lens_3d = false; // the display processor switched the lens
	rest_until(10000 * ms + 2000 * ms);
	REQUIRE(events == 1);
	REQUIRE(told == 1);
	// Told at the second read that agreed, 250 ms after the first 2D read.
	REQUIRE(told_at == 10000 * ms + 2 * q);
	// And the reads stop at the end of the follow window.
	rest_until(20000 * ms);
	REQUIRE(read_ns <= 10000 * ms + follow);
	REQUIRE(u_weave_hw_followup_due(pending, pending_ns, read_ns, follow_until, q) == 0);

	// Back to 3D the same way: one submit, then rest.
	read(30000 * ms, true);
	lens_3d = true;
	rest_until(32000 * ms);
	REQUIRE(events == 2);
	REQUIRE(told == 2);

	// A flicker read that is dropped by the next read is never told.
	read(40000 * ms, true);
	lens_3d = false;
	read(40000 * ms + q, false); // candidate 2D
	lens_3d = true;
	rest_until(43000 * ms);
	REQUIRE(events == 2);
	REQUIRE(pending == 0);
}

TEST_CASE("weave session: its implicit window or window objects, never both")
{
	const auto none = U_WEAVE_SESSION_KIND_NONE;
	const auto implicit = U_WEAVE_SESSION_KIND_IMPLICIT;
	const auto objects = U_WEAVE_SESSION_KIND_OBJECTS;

	// The first call decides.
	REQUIRE(u_weave_session_kind_allows(none, implicit));
	REQUIRE(u_weave_session_kind_allows(none, objects));
	// The same kind goes on.
	REQUIRE(u_weave_session_kind_allows(implicit, implicit));
	REQUIRE(u_weave_session_kind_allows(objects, objects));
	// Mixing is refused, both ways.
	REQUIRE_FALSE(u_weave_session_kind_allows(implicit, objects));
	REQUIRE_FALSE(u_weave_session_kind_allows(objects, implicit));
	REQUIRE_FALSE(u_weave_session_kind_allows(none, none));

	// A call that names no window: the implicit window before any object...
	REQUIRE(u_weave_session_unnamed_call_allowed(none, false));
	REQUIRE(u_weave_session_unnamed_call_allowed(implicit, false));
	// ...the selected object in a window-object session...
	REQUIRE(u_weave_session_unnamed_call_allowed(objects, true));
	// ...and refused when such a session has none selected.
	REQUIRE_FALSE(u_weave_session_unnamed_call_allowed(objects, false));
}

TEST_CASE("window metrics: each window is placed against the session screen by itself")
{
	// A 2880x1800 screen, 0.3 m wide, at desktop (1920, 0).
	struct u_weave_window_metrics_in in = {};
	in.screen_left = 1920;
	in.screen_top = 0;
	in.screen_w = 2880;
	in.screen_h = 1800;
	in.screen_w_m = 0.3f;
	in.screen_h_m = 0.1875f;
	const float pitch = 0.3f / 2880.0f;
	struct xrt_window_metrics a, b;

	// Centred on the screen: no offset, its own size.
	in.win_x = 1920 + 1040;
	in.win_y = 600;
	in.win_w = 800;
	in.win_h = 600;
	u_weave_window_metrics(&in, &a);
	REQUIRE(a.valid);
	REQUIRE(a.window_pixel_width == 800);
	REQUIRE(a.window_center_offset_x_m == Catch::Approx(0.0f).margin(1e-6));
	REQUIRE(a.window_center_offset_y_m == Catch::Approx(0.0f).margin(1e-6));
	REQUIRE(a.window_width_m == Catch::Approx(800.0f * pitch));
	REQUIRE(a.display_screen_left == 1920);

	// Another window, top-left quarter: left of and ABOVE the centre (+y up).
	in.win_x = 1920;
	in.win_y = 0;
	in.win_w = 1440;
	in.win_h = 900;
	u_weave_window_metrics(&in, &b);
	REQUIRE(b.window_center_offset_x_m == Catch::Approx(-720.0f * pitch));
	REQUIRE(b.window_center_offset_y_m == Catch::Approx(450.0f * pitch));
	// The first window's answer did not depend on it.
	REQUIRE(a.window_pixel_width == 800);

	// A window on the monitor to the left of the session screen: still
	// expressed against the session screen, far off to the left.
	in.win_x = 100;
	in.win_y = 100;
	in.win_w = 800;
	in.win_h = 600;
	u_weave_window_metrics(&in, &b);
	REQUIRE(b.valid);
	REQUIRE(b.window_center_offset_x_m < -0.3f / 2.0f);

	// No size: not placed. No physical size: pixels only.
	in.win_w = 0;
	u_weave_window_metrics(&in, &b);
	REQUIRE_FALSE(b.valid);
	in.win_w = 800;
	in.screen_w_m = 0.0f;
	u_weave_window_metrics(&in, &b);
	REQUIRE(b.valid);
	REQUIRE(b.window_width_m == 0.0f);
	REQUIRE(b.window_pixel_height == 600);
}

TEST_CASE("an Android panel's held orientation: the platform decides, the rect only without it (#3190)")
{
	// A panel native in portrait, 1600x2560, held in landscape.
	const uint32_t nw = 1600, nh = 2560;

	SECTION("the platform's answer decides, also where the rect fits both ways")
	{
		// The left half of a landscape split screen.
		REQUIRE(u_weave_panel_is_turned(nw, nh, 2560, 1600, 0, 60, 1270, 1540));
		REQUIRE_FALSE(u_weave_panel_is_turned(nw, nh, 1600, 2560, 0, 60, 1270, 1540));
		// Against the rect too: it is the stale one while the panel turns.
		REQUIRE_FALSE(u_weave_panel_is_turned(nw, nh, 1600, 2560, 0, 60, 2560, 1540));
		// Only its orientation counts, not its size.
		REQUIRE(u_weave_panel_is_turned(nw, nh, 1920, 1200, 0, 0, 100, 100));
	}
	SECTION("without it the rect decides, its position included")
	{
		REQUIRE(u_weave_panel_is_turned(nw, nh, 0, 0, 0, 60, 2560, 1540));
		REQUIRE(u_weave_panel_is_turned(nw, nh, 0, 0, 1290, 60, 1270, 1540));
		REQUIRE_FALSE(u_weave_panel_is_turned(nw, nh, 0, 0, 0, 1310, 1600, 1250));
		// Fits both: the native one.
		REQUIRE_FALSE(u_weave_panel_is_turned(nw, nh, 0, 0, 0, 60, 1270, 1540));
	}
	SECTION("a panel of unknown size, or a square one, is never turned")
	{
		REQUIRE_FALSE(u_weave_panel_is_turned(0, 0, 2560, 1600, 0, 0, 100, 100));
		REQUIRE_FALSE(u_weave_panel_is_turned(1600, 1600, 2560, 1600, 0, 0, 100, 100));
	}
}

TEST_CASE("window metrics on a landscape panel below a status bar: half a bar low (#3190)")
{
	const float pitch = 0.163f / 1600.0f;
	struct u_weave_window_metrics_in in = {};
	in.screen_w = 2560;
	in.screen_h = 1600;
	in.screen_w_m = 2560.0f * pitch;
	in.screen_h_m = 1600.0f * pitch;
	struct xrt_window_metrics m;

	in.win_y = 60;
	in.win_w = 2560;
	in.win_h = 1540;
	u_weave_window_metrics(&in, &m);
	REQUIRE(m.window_center_offset_x_m == Catch::Approx(0.0f).margin(1e-6));
	REQUIRE(m.window_center_offset_y_m == Catch::Approx(-30.0f * pitch));

	// The right half of a split screen: a quarter of the panel to the right.
	in.win_x = 1290;
	in.win_w = 1270;
	u_weave_window_metrics(&in, &m);
	REQUIRE(m.window_center_offset_x_m == Catch::Approx(645.0f * pitch));
	REQUIRE(m.window_center_offset_y_m == Catch::Approx(-30.0f * pitch));
}
