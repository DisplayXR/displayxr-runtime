// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Pin which part of a woven window counts as seen, per screen, and the
 *         one mask per screen built from it (u_weave_desktop.h, ADR-067 R4):
 *         covered areas, the dwell, own popups, windows on two screens, screens
 *         that come and go, the verdict a submit reads, and the one writer.
 */

#include "catch_amalgamated.hpp"

#include "util/u_weave_desktop.h"

#include <cstring>
#include <vector>

namespace {

const uint64_t DWELL = U_WINDOW_VISIBILITY_HIDE_DWELL_NS;
const uint64_t MS = 1000ull * 1000ull;
const uint64_t SCREEN_A = 0xA, SCREEN_B = 0xB;

struct u_wv_rect
rc(int32_t l, int32_t t, int32_t r, int32_t b)
{
	struct u_wv_rect x = {l, t, r, b};
	return x;
}

//! A desktop, the stack it is judged against, and the clock.
struct Desk
{
	struct u_weave_desktop *wd = u_wd_create(0);
	std::vector<struct u_wd_stack_entry> stack; //!< topmost first
	uint64_t now = 1000 * MS;
	bool hold = false;
	bool stack_known = true;

	~Desk()
	{
		u_wd_destroy(&wd);
	}

	//! Screen A at the origin, 200 x 100. With @p two, screen B to its right.
	void
	screens(bool two = false, bool b_weaves = true)
	{
		struct u_wd_screen_in in[2] = {};
		in[0].id = SCREEN_A;
		in[0].rect = rc(0, 0, 200, 100);
		in[0].weaves = true;
		in[1].id = SCREEN_B;
		in[1].rect = rc(200, 0, 400, 100);
		in[1].weaves = b_weaves;
		u_wd_set_screens(wd, in, two ? 2 : 1);
	}

	//! A woven window whose whole client area is one 3D area.
	void
	window(uint64_t owner, struct u_wv_rect client, uint64_t carry = SCREEN_A)
	{
		REQUIRE(u_wd_window_add(wd, owner, owner));
		place(owner, client);
		struct u_wd_declared d = {};
		d.woven = true;
		d.area_count = 1;
		d.areas[0] = {0, 0, client.right - client.left, client.bottom - client.top};
		d.carry_screen = carry;
		u_wd_window_declare(wd, owner, &d, nullptr);
	}

	void
	place(uint64_t owner, struct u_wv_rect client, bool shown = true, bool minimized = false)
	{
		struct u_wd_window_facts f = {};
		f.exists = true;
		f.shown = shown;
		f.minimized = minimized;
		f.root = owner;
		f.client = client;
		u_wd_window_set_facts(wd, owner, &f);
		for (auto &e : stack) {
			if (e.id == owner) {
				e.bounds = client;
				return;
			}
		}
		stack.push_back({owner, owner, client, true}); // new windows start at the bottom
	}

	//! Put a window on top of the stack. @p owner_root 0: nobody owns it.
	void
	on_top(uint64_t id, struct u_wv_rect bounds, bool occludes = true, uint64_t owner_root = 0)
	{
		for (size_t i = 0; i < stack.size(); i++) {
			if (stack[i].id == id) {
				stack.erase(stack.begin() + (long)i);
				break;
			}
		}
		stack.insert(stack.begin(), {id, owner_root != 0 ? owner_root : id, bounds, occludes});
	}

	bool
	step(uint64_t advance_ms = 0)
	{
		now += advance_ms * MS;
		return u_wd_step(wd, stack.data(), stack.size(), stack_known, hold, now, DWELL);
	}

	const struct u_wsm_screen &
	mask(uint64_t screen)
	{
		struct u_wd_screen *s = u_wd_screen_find(wd, screen);
		REQUIRE(s != nullptr);
		return s->mask;
	}

	//! Is pixel (@p x, @p y) of @p screen (screen px) a 3D cell?
	bool
	on(uint64_t screen, uint32_t x, uint32_t y)
	{
		const struct u_wsm_screen &m = mask(screen);
		REQUIRE(x < m.mask_w);
		REQUIRE(y < m.mask_h);
		return m.mask[(size_t)y * m.mask_w + x] == 255;
	}

	uint32_t
	set_cells(uint64_t screen)
	{
		const struct u_wsm_screen &m = mask(screen);
		uint32_t n = 0;
		for (size_t i = 0; i < (size_t)m.mask_w * m.mask_h; i++) {
			n += m.mask[i] == 255;
		}
		return n;
	}
};

} // namespace

TEST_CASE("weave desktop: a region is the target minus what covers it")
{
	const struct u_wv_rect target = rc(0, 0, 100, 100);
	struct u_wd_region r;

	REQUIRE(u_wd_region_compute(&target, nullptr, 0, &r));
	REQUIRE(r.count == 1);
	REQUIRE(u_wd_region_area(&r) == 100 * 100);

	// The right half is covered.
	const struct u_wv_rect half = rc(50, -10, 300, 300);
	REQUIRE(u_wd_region_compute(&target, &half, 1, &r));
	REQUIRE(u_wd_region_area(&r) == 50 * 100);
	REQUIRE_FALSE(r.whole);

	// A hole in the middle leaves four pieces whose areas add up.
	const struct u_wv_rect hole = rc(40, 40, 60, 60);
	REQUIRE(u_wd_region_compute(&target, &hole, 1, &r));
	REQUIRE(r.count == 4);
	REQUIRE(u_wd_region_area(&r) == 100 * 100 - 20 * 20);

	// Covered completely: empty, and not "whole".
	const struct u_wv_rect all = rc(-1, -1, 101, 101);
	REQUIRE(u_wd_region_compute(&target, &all, 1, &r));
	REQUIRE(r.count == 0);
	REQUIRE_FALSE(r.whole);

	// Too many pieces to keep: the whole target, the side that stays 3D.
	std::vector<struct u_wv_rect> dots;
	for (int32_t i = 0; i < 40; i++) {
		dots.push_back(rc(2 * i + 1, 2 * i + 1, 2 * i + 2, 2 * i + 2));
	}
	REQUIRE_FALSE(u_wd_region_compute(&target, dots.data(), dots.size(), &r));
	REQUIRE(r.whole);
	REQUIRE(r.count == 1);
	REQUIRE(u_wd_region_area(&r) == 100 * 100);
}

TEST_CASE("weave desktop: a region grows at once and shrinks after the dwell")
{
	const struct u_wv_rect whole = rc(0, 0, 100, 100);
	struct u_wd_region full, left;
	u_wd_region_compute(&whole, nullptr, 0, &full);
	const struct u_wv_rect cover = rc(50, 0, 100, 100);
	u_wd_region_compute(&whole, &cover, 1, &left);

	struct u_wd_region_debounce d = {};
	REQUIRE(u_wd_region_debounce_step(&d, &full, false, false, 0, DWELL, &whole));
	// Shrinks: nothing changes until the dwell has passed.
	REQUIRE_FALSE(u_wd_region_debounce_step(&d, &left, false, false, 10 * MS, DWELL, &whole));
	REQUIRE(u_wd_region_area(&d.pub) == 100 * 100);
	REQUIRE_FALSE(u_wd_region_debounce_step(&d, &left, false, false, 10 * MS + DWELL - 1, DWELL, &whole));
	REQUIRE(u_wd_region_debounce_step(&d, &left, false, false, 10 * MS + DWELL, DWELL, &whole));
	REQUIRE(u_wd_region_area(&d.pub) == 50 * 100);
	// Grows: at once.
	REQUIRE(u_wd_region_debounce_step(&d, &full, false, false, 10 * MS + DWELL + 1, DWELL, &whole));
	REQUIRE(u_wd_region_area(&d.pub) == 100 * 100);

	// While a window is being moved the dwell does not run.
	REQUIRE_FALSE(u_wd_region_debounce_step(&d, &left, false, true, 20000 * MS, DWELL, &whole));
	REQUIRE_FALSE(u_wd_region_debounce_step(&d, &left, false, true, 20000 * MS + 5 * DWELL, DWELL, &whole));
	REQUIRE(u_wd_region_area(&d.pub) == 100 * 100);
	// It starts when the move ends.
	REQUIRE_FALSE(u_wd_region_debounce_step(&d, &left, false, false, 20000 * MS + 5 * DWELL + 1, DWELL, &whole));
	REQUIRE(u_wd_region_debounce_step(&d, &left, false, false, 20000 * MS + 6 * DWELL + 1, DWELL, &whole));

	// What appears while a loss waits out the dwell is added at once: the
	// cover slides from the right half to the left half.
	struct u_wd_region right;
	const struct u_wv_rect cover_left = rc(0, 0, 50, 100);
	u_wd_region_compute(&whole, &cover_left, 1, &right);
	struct u_wd_region_debounce e = {};
	REQUIRE(u_wd_region_debounce_step(&e, &left, false, false, 0, DWELL, &whole));
	REQUIRE(u_wd_region_debounce_step(&e, &right, false, false, 10 * MS, DWELL, &whole));
	REQUIRE(u_wd_region_area(&e.pub) == 100 * 100); // the old half is still held, the new one is in
	REQUIRE(u_wd_region_debounce_step(&e, &right, false, false, 10 * MS + DWELL, DWELL, &whole));
	REQUIRE(u_wd_region_area(&e.pub) == 50 * 100);
	REQUIRE(u_wd_region_equal(&e.pub, &right));

	// Immediate (minimised): at once.
	struct u_wd_region none = {};
	REQUIRE(u_wd_region_debounce_step(&d, &none, true, false, 30000 * MS, DWELL, &whole));
	REQUIRE(d.pub.count == 0);
}

TEST_CASE("weave desktop: two windows side by side give exactly their 3D areas")
{
	Desk d;
	d.screens();
	d.window(1, rc(10, 10, 60, 60));
	d.window(2, rc(100, 20, 180, 90));
	REQUIRE(d.step());

	REQUIRE(d.set_cells(SCREEN_A) == 50 * 50 + 80 * 70);
	REQUIRE(d.on(SCREEN_A, 10, 10));
	REQUIRE(d.on(SCREEN_A, 59, 59));
	REQUIRE_FALSE(d.on(SCREEN_A, 60, 59));
	REQUIRE(d.on(SCREEN_A, 100, 20));
	REQUIRE_FALSE(d.on(SCREEN_A, 99, 20));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(u_wd_window_verdict(d.wd, 2) == U_WD_VISIBLE);
	REQUIRE(u_wd_window_contributes(d.wd, 1, SCREEN_A));
	REQUIRE(u_wd_window_contributes(d.wd, 2, SCREEN_A));

	// Nothing changed: the generation and the mask's sequence stand still.
	const uint64_t gen = d.wd->generation, seq = d.mask(SCREEN_A).seq;
	REQUIRE_FALSE(d.step(16));
	REQUIRE(d.wd->generation == gen);
	REQUIRE(d.mask(SCREEN_A).seq == seq);

	// A third window with no 3D area on top (a text window that has focus):
	// it covers nothing of theirs, the mask does not move.
	d.on_top(77, rc(0, 70, 90, 100));
	REQUIRE_FALSE(d.step(16));
	REQUIRE(d.mask(SCREEN_A).seq == seq);
}

TEST_CASE("weave desktop: a covered part leaves the mask after the dwell and comes back at once")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 100, 100));
	d.window(2, rc(100, 0, 200, 100));
	d.step();
	REQUIRE(d.set_cells(SCREEN_A) == 200 * 100);

	// A 2D window of another application over the right half of window 1.
	d.on_top(50, rc(50, 0, 100, 100));
	REQUIRE_FALSE(d.step(10));
	REQUIRE(d.on(SCREEN_A, 75, 50)); // still 3D: the dwell
	REQUIRE(u_wd_deadline(d.wd, DWELL) == d.now + DWELL);
	REQUIRE(d.step(1500));
	REQUIRE_FALSE(d.on(SCREEN_A, 75, 50));
	REQUIRE(d.on(SCREEN_A, 25, 50));
	REQUIRE(d.on(SCREEN_A, 150, 50)); // window 2 is not touched
	REQUIRE(d.set_cells(SCREEN_A) == 50 * 100 + 100 * 100);
	// Partly covered is still woven.
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(u_wd_deadline(d.wd, DWELL) == 0);

	// The cover goes: back at once.
	d.stack.erase(d.stack.begin());
	REQUIRE(d.step(10));
	REQUIRE(d.set_cells(SCREEN_A) == 200 * 100);
}

TEST_CASE("weave desktop: a fully covered window is HIDDEN after the dwell, never during a move")
{
	Desk d;
	d.screens();
	d.window(1, rc(20, 20, 80, 80));
	d.window(2, rc(100, 0, 200, 100));
	d.step();

	// Window 2, a window object of the same session, is dragged over window 1.
	d.hold = true;
	d.place(2, rc(10, 10, 110, 110));
	d.on_top(2, rc(10, 10, 110, 110));
	d.step(10);
	d.step(5000);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE); // held while it moves
	REQUIRE(u_wd_window_contributes(d.wd, 1, SCREEN_A));

	d.hold = false;
	d.step(10);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.step(1500));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_HIDDEN);
	REQUIRE_FALSE(u_wd_window_contributes(d.wd, 1, SCREEN_A));
	REQUIRE(u_wd_window_verdict(d.wd, 2) == U_WD_VISIBLE);
	// The mask is window 2's area alone (the part on the screen).
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 90);

	// Window 2 moves away: window 1 is seen, and in the mask, at once.
	d.place(2, rc(100, 0, 200, 100));
	REQUIRE(d.step(10));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.on(SCREEN_A, 50, 50));
}

TEST_CASE("weave desktop: a sliver left uncovered does not keep a window woven")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 200, 100));
	d.step();
	// All but a 1 px column: 100 px of 20000, under both floors.
	d.on_top(50, rc(1, 0, 200, 100));
	d.step(10);
	d.step(1500);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_HIDDEN);
	REQUIRE(d.set_cells(SCREEN_A) == 0);
}

TEST_CASE("weave desktop: what does not hide, and the window's own popups, cover nothing")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 100, 100));
	d.step();
	const uint64_t seq = d.mask(SCREEN_A).seq;

	// Click-through, cloaked, layered and maybe transparent: the platform says
	// "does not occlude".
	d.on_top(60, rc(0, 0, 100, 100), /*occludes*/ false);
	// The window's own menu (it owns it): the caller declares it as a 2D area.
	d.on_top(61, rc(0, 0, 100, 100), true, /*owner_root*/ 1);
	d.step(10);
	d.step(2000);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.mask(SCREEN_A).seq == seq);
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 100);

	// A menu that ANOTHER window owns covers like any window.
	d.on_top(62, rc(0, 0, 100, 50), true, /*owner_root*/ 999);
	d.step(10);
	d.step(1500);
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 50);

	// A window BELOW it covers nothing.
	Desk e;
	e.screens();
	e.window(1, rc(0, 0, 100, 100));
	e.stack.push_back({70, 70, rc(0, 0, 200, 100), true});
	e.step();
	e.step(2000);
	REQUIRE(e.set_cells(SCREEN_A) == 100 * 100);
}

TEST_CASE("weave desktop: the stack unknown or the window not in it means uncovered")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 100, 100));
	d.on_top(50, rc(0, 0, 200, 100));
	d.stack_known = false;
	d.step();
	d.step(2000);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 100);

	// Known, but the window's own entry is missing (it raced the snapshot).
	d.stack_known = true;
	d.stack.erase(d.stack.begin() + 1);
	d.step(10);
	d.step(2000);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
}

TEST_CASE("weave desktop: minimised and not shown are HIDDEN at once; gone is in no mask")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 100, 100));
	d.step();
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 100);

	d.place(1, rc(0, 0, 100, 100), /*shown*/ true, /*minimized*/ true);
	REQUIRE(d.step(1));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_HIDDEN);
	REQUIRE(d.set_cells(SCREEN_A) == 0);

	d.place(1, rc(0, 0, 100, 100));
	REQUIRE(d.step(1));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 100);

	d.place(1, rc(0, 0, 100, 100), /*shown*/ false);
	REQUIRE(d.step(1));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_HIDDEN);

	struct u_wd_window_facts gone = {};
	u_wd_window_set_facts(d.wd, 1, &gone);
	d.step(1);
	REQUIRE(d.set_cells(SCREEN_A) == 0);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_UNKNOWN);
}

TEST_CASE("weave desktop: one mask per screen, a window on two screens is in both")
{
	Desk d;
	d.screens(/*two*/ true);
	d.window(1, rc(150, 0, 250, 100)); // 50 px on A, 50 px on B
	d.window(2, rc(300, 0, 400, 100), SCREEN_B);
	d.step();

	REQUIRE(d.set_cells(SCREEN_A) == 50 * 100);
	REQUIRE(d.on(SCREEN_A, 150, 0));
	REQUIRE_FALSE(d.on(SCREEN_A, 149, 0));
	// Screen B's mask is in B's own pixels.
	REQUIRE(d.set_cells(SCREEN_B) == 50 * 100 + 100 * 100);
	REQUIRE(d.on(SCREEN_B, 0, 0));
	REQUIRE_FALSE(d.on(SCREEN_B, 50, 0));
	REQUIRE(d.on(SCREEN_B, 100, 0));

	// Covered on A only: still woven, gone from A's mask, whole on B's.
	d.on_top(50, rc(0, 0, 200, 100));
	d.step(10);
	d.step(1500);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.set_cells(SCREEN_A) == 0);
	REQUIRE(d.set_cells(SCREEN_B) == 50 * 100 + 100 * 100);
	REQUIRE_FALSE(u_wd_window_contributes(d.wd, 1, SCREEN_A));
	REQUIRE(u_wd_window_contributes(d.wd, 1, SCREEN_B));
}

TEST_CASE("weave desktop: a screen that does not weave gives NO_SCREEN and no mask entry")
{
	Desk d;
	d.screens(/*two*/ true, /*b_weaves*/ false);
	d.window(1, rc(250, 0, 350, 100)); // wholly on B
	d.window(2, rc(150, 0, 250, 100)); // half on A
	d.step();
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_NO_SCREEN);
	REQUIRE(u_wd_window_verdict(d.wd, 2) == U_WD_VISIBLE);
	REQUIRE(d.set_cells(SCREEN_B) == 0);
	REQUIRE(d.set_cells(SCREEN_A) == 50 * 100);

	// Off every screen.
	d.place(2, rc(5000, 5000, 5100, 5100));
	REQUIRE(d.step(1));
	REQUIRE(u_wd_window_verdict(d.wd, 2) == U_WD_NO_SCREEN);
	REQUIRE(d.set_cells(SCREEN_A) == 0);

	// Window 1 moves to the screen that weaves: at once.
	d.place(1, rc(0, 0, 100, 100));
	REQUIRE(d.step(1));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 100);

	// A window covered on the weaving screen and seen only on the other one
	// has nothing to weave: HIDDEN.
	d.place(1, rc(150, 0, 250, 100));
	d.on_top(50, rc(0, 0, 200, 100));
	d.step(10);
	d.step(1500);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_HIDDEN);
}

TEST_CASE("weave desktop: screens that come and go")
{
	Desk d;
	d.screens(/*two*/ true);
	d.window(1, rc(250, 0, 350, 100), SCREEN_B);
	d.step();
	REQUIRE(d.set_cells(SCREEN_B) == 100 * 100);
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_B) == 1);

	// Screen B is unplugged: its mask is gone, the window is on no screen.
	d.screens(/*two*/ false);
	REQUIRE(u_wd_screen_find(d.wd, SCREEN_B) == nullptr);
	d.step(1);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_NO_SCREEN);

	// Plugged in again: the window is back in a fresh mask.
	d.screens(/*two*/ true);
	REQUIRE(d.step(1));
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE);
	REQUIRE(d.set_cells(SCREEN_B) == 100 * 100);

	// The same screen with another size: the mask follows, its sequence moves.
	const uint64_t seq = d.mask(SCREEN_A).seq;
	struct u_wd_screen_in in[2] = {};
	in[0].id = SCREEN_A;
	in[0].rect = rc(0, 0, 100, 50);
	in[0].weaves = true;
	in[1].id = SCREEN_B;
	in[1].rect = rc(200, 0, 400, 100);
	in[1].weaves = true;
	REQUIRE(u_wd_set_screens(d.wd, in, 2));
	REQUIRE(d.mask(SCREEN_A).mask_w == 100);
	REQUIRE(d.mask(SCREEN_A).seq != seq);
	REQUIRE_FALSE(u_wd_set_screens(d.wd, in, 2)); // the same again: no change
}

TEST_CASE("weave desktop: one writer per screen, the oldest window whose display processor is there")
{
	Desk d;
	d.screens(/*two*/ true);
	d.window(5, rc(0, 0, 50, 50), /*carry*/ 0); // no display processor yet
	d.window(7, rc(50, 0, 100, 50));
	d.window(9, rc(100, 0, 150, 50));
	d.step();
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_A) == 7);
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_B) == 0);

	// An older window that becomes able does not take the role away.
	struct u_wd_declared decl = {};
	decl.woven = true;
	decl.area_count = 1;
	decl.areas[0] = {0, 0, 50, 50};
	decl.carry_screen = SCREEN_A;
	REQUIRE(u_wd_window_declare(d.wd, 5, &decl, nullptr));
	d.step(1);
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_A) == 7);

	// The carrier leaves the screen: the oldest one left takes over, and the
	// generation says so although window 7's areas were replaced by nothing.
	const uint64_t gen = d.wd->generation;
	d.place(7, rc(250, 0, 300, 50));
	REQUIRE(d.step(1));
	REQUIRE(d.wd->generation != gen);
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_A) == 5);
	// On B it cannot carry: its display processor weaves A.
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_B) == 0);
	REQUIRE(u_wd_window_contributes(d.wd, 7, SCREEN_B));

	// Removed: out of every mask before the call returns.
	u_wd_window_remove(d.wd, 5);
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_A) == 9);
	REQUIRE_FALSE(d.on(SCREEN_A, 10, 10));
}

TEST_CASE("weave desktop: 2D areas are the window's own, sticky ones are in desktop pixels")
{
	Desk d;
	d.screens(/*two*/ true);
	d.window(1, rc(0, 0, 100, 100));
	d.window(2, rc(100, 0, 200, 100));

	struct u_wd_declared decl = {};
	decl.woven = true;
	decl.carry_screen = SCREEN_A;
	decl.area_count = 1;
	decl.areas[0] = {-20, 0, 300, 100}; // larger than the window: clipped to it
	decl.flat_count = 1;
	decl.flat[0] = {0, 0, 100, 10}; // a strip at the top, window px
	decl.sticky_count = 1;
	decl.sticky[0] = rc(50, 50, 150, 100); // desktop px, reaches into window 2
	u_wd_window_declare(d.wd, 1, &decl, nullptr);
	d.step();

	REQUIRE_FALSE(d.on(SCREEN_A, 50, 5)); // the strip
	REQUIRE(d.on(SCREEN_A, 50, 20));
	REQUIRE_FALSE(d.on(SCREEN_A, 75, 75)); // the sticky area, in window 1
	REQUIRE(d.on(SCREEN_A, 125, 75));      // window 2 keeps its 3D there
	REQUIRE(d.on(SCREEN_A, 125, 5));
	REQUIRE(d.set_cells(SCREEN_A) == (100 * 100 - 100 * 10 - 50 * 50) + 100 * 100);

	// The same away from the desktop's origin: the strip is in window pixels,
	// the sticky area in desktop pixels.
	Desk e;
	e.screens();
	e.window(1, rc(20, 10, 120, 90));
	struct u_wd_declared de = {};
	de.woven = true;
	de.carry_screen = SCREEN_A;
	de.area_count = 1;
	de.areas[0] = {0, 0, 100, 80};
	de.flat_count = 1;
	de.flat[0] = {0, 0, 100, 10};
	de.sticky_count = 1;
	de.sticky[0] = rc(100, 50, 200, 100);
	u_wd_window_declare(e.wd, 1, &de, nullptr);
	e.step();
	REQUIRE_FALSE(e.on(SCREEN_A, 30, 15)); // the strip: rows 10..19 of the screen
	REQUIRE(e.on(SCREEN_A, 30, 20));
	REQUIRE_FALSE(e.on(SCREEN_A, 110, 60)); // the sticky area
	REQUIRE(e.on(SCREEN_A, 99, 60));
	REQUIRE(e.on(SCREEN_A, 110, 49));
	REQUIRE(e.set_cells(SCREEN_A) == 100 * 80 - 100 * 10 - 20 * 40);

	// A window that is not woven (flat for any reason) is in no mask.
	decl.woven = false;
	REQUIRE(u_wd_window_declare(d.wd, 1, &decl, nullptr));
	d.step(1);
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 100);
	REQUIRE(u_wd_window_verdict(d.wd, 1) == U_WD_VISIBLE); // it can be seen; it just declares nothing
}

TEST_CASE("weave desktop: a 3D area larger than its window is clipped to the window")
{
	Desk d;
	d.screens();
	d.window(1, rc(50, 10, 150, 60));
	struct u_wd_declared decl = {};
	decl.woven = true;
	decl.carry_screen = SCREEN_A;
	decl.area_count = 1;
	decl.areas[0] = {-500, -500, 5000, 5000};
	u_wd_window_declare(d.wd, 1, &decl, nullptr);
	d.step();
	REQUIRE(d.set_cells(SCREEN_A) == 100 * 50);
	REQUIRE(d.on(SCREEN_A, 50, 10));
	REQUIRE_FALSE(d.on(SCREEN_A, 49, 10));
	REQUIRE_FALSE(d.on(SCREEN_A, 150, 10));
	REQUIRE_FALSE(d.on(SCREEN_A, 50, 60));
	REQUIRE_FALSE(d.on(SCREEN_A, 50, 9));
}

TEST_CASE("weave desktop: a change of the writer or of a verdict alone is reported")
{
	Desk d;
	d.screens();
	d.window(5, rc(0, 0, 50, 50));
	d.window(7, rc(50, 0, 100, 50));
	d.step();
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_A) == 5);

	// Window 5's display processor is about to go: same areas, it just cannot
	// carry. The mask does not change, the writer does, and that is a change.
	const uint64_t seq = d.mask(SCREEN_A).seq;
	uint64_t gen = d.wd->generation;
	struct u_wd_declared decl = d.wd->windows[0].decl;
	decl.carry_screen = 0;
	REQUIRE(u_wd_window_declare(d.wd, 5, &decl, nullptr));
	REQUIRE(d.step(1));
	REQUIRE(d.mask(SCREEN_A).seq == seq);
	REQUIRE(d.wd->generation != gen);
	REQUIRE(u_wd_screen_carrier(d.wd, SCREEN_A) == 7);

	// A window that declares nothing is minimised: no mask changes, its verdict does.
	decl.woven = false;
	u_wd_window_declare(d.wd, 5, &decl, nullptr);
	d.step(1);
	const uint64_t seq2 = d.mask(SCREEN_A).seq;
	gen = d.wd->generation;
	d.place(5, rc(0, 0, 50, 50), /*shown*/ true, /*minimized*/ true);
	REQUIRE(d.step(1));
	REQUIRE(d.mask(SCREEN_A).seq == seq2);
	REQUIRE(d.wd->generation != gen);
	REQUIRE(u_wd_window_verdict(d.wd, 5) == U_WD_HIDDEN);
}

TEST_CASE("weave desktop: a dragged window's areas follow its submits without a new stack")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 50, 50));
	d.step();
	REQUIRE(d.on(SCREEN_A, 10, 10));

	struct u_wd_declared decl = d.wd->windows[0].decl;
	const struct u_wv_rect moved = rc(100, 40, 150, 90);
	// The same declaration at the same place: nothing to do.
	const struct u_wv_rect same = rc(0, 0, 50, 50);
	REQUIRE_FALSE(u_wd_window_declare(d.wd, 1, &decl, &same));
	REQUIRE(u_wd_window_declare(d.wd, 1, &decl, &moved));
	d.hold = true;
	REQUIRE(d.step(1)); // the stack was not read again
	REQUIRE_FALSE(d.on(SCREEN_A, 10, 10));
	REQUIRE(d.on(SCREEN_A, 100, 40));
	REQUIRE(d.set_cells(SCREEN_A) == 50 * 50);
}

TEST_CASE("weave desktop: mask cells larger than a pixel keep every 3D area")
{
	REQUIRE(u_wd_screen_div(3840, 2160, 256) == 15);
	REQUIRE(u_wd_screen_div(2160, 3840, 256) == 15);
	REQUIRE(u_wd_screen_div(256, 100, 256) == 1);
	REQUIRE(u_wd_screen_div(257, 100, 256) == 2);
	REQUIRE(u_wd_screen_div(1920, 1080, 0) == 1);
	struct u_weave_desktop *wd = u_wd_create(240);
	struct u_wd_screen_in in = {};
	in.id = SCREEN_A;
	in.rect = rc(0, 0, 1920, 1080);
	in.weaves = true;
	u_wd_set_screens(wd, &in, 1);
	struct u_wd_screen *s = u_wd_screen_find(wd, SCREEN_A);
	REQUIRE(s->mask.mask_w == 240);
	REQUIRE(s->mask.mask_h == 135);

	REQUIRE(u_wd_window_add(wd, 1, 1));
	struct u_wd_window_facts f = {};
	f.exists = f.shown = true;
	f.root = 1;
	f.client = rc(3, 3, 13, 13);
	u_wd_window_set_facts(wd, 1, &f);
	struct u_wd_declared decl = {};
	decl.woven = true;
	decl.area_count = 1;
	decl.areas[0] = {0, 0, 10, 10};
	u_wd_window_declare(wd, 1, &decl, nullptr);
	REQUIRE(u_wd_step(wd, nullptr, 0, false, false, 1, DWELL));
	// 3..13 px touches cells 0 and 1 on both axes.
	REQUIRE(s->mask.mask[0] == 255);
	REQUIRE(s->mask.mask[1] == 255);
	REQUIRE(s->mask.mask[2] == 0);
	REQUIRE(s->mask.mask[240 + 1] == 255);
	u_wd_destroy(&wd);
}

static bool
flat_covers(const struct u_wsm_rect *list, uint32_t n, int x, int y)
{
	for (uint32_t i = 0; i < n; i++) {
		if (x >= list[i].x && x < list[i].x + list[i].w && y >= list[i].y && y < list[i].y + list[i].h) {
			return true;
		}
	}
	return false;
}

TEST_CASE("weave desktop: 2D rects over the list's limit are merged, never dropped")
{
	// Below and at the limit: the rects as given, in order. Empty ones are not rects.
	struct u_wsm_rect list[4];
	uint32_t n = 0;
	const struct u_wsm_rect in[3] = {{0, 0, 10, 10}, {50, 0, 10, 10}, {0, 50, 10, 10}};
	const struct u_wsm_rect empty = {5, 5, 0, 7};
	for (const struct u_wsm_rect &r : in) {
		u_wd_flat_add(list, &n, 4, &r);
		u_wd_flat_add(list, &n, 4, &empty);
	}
	REQUIRE(n == 3);
	REQUIRE(memcmp(list, in, sizeof(in)) == 0);
	const struct u_wsm_rect fourth = {90, 90, 10, 10};
	u_wd_flat_add(list, &n, 4, &fourth);
	REQUIRE(n == 4);
	REQUIRE(memcmp(list, in, sizeof(in)) == 0);
	REQUIRE(memcmp(&list[3], &fourth, sizeof(fourth)) == 0);

	// Over it: the new rect is right of the second one. Those two become one
	// box; nothing else grows.
	const struct u_wsm_rect fifth = {62, 0, 10, 10};
	u_wd_flat_add(list, &n, 4, &fifth);
	REQUIRE(n == 4);
	for (int y = 0; y < 100; y++) {
		for (int x = 0; x < 100; x++) {
			const bool declared =
			    flat_covers(in, 3, x, y) || flat_covers(&fourth, 1, x, y) || flat_covers(&fifth, 1, x, y);
			const bool gap = x >= 60 && x < 62 && y < 10; // the 2 px between the merged two
			REQUIRE(flat_covers(list, n, x, y) == (declared || gap));
		}
	}

	// The pair merged may be two that were already in the list.
	const struct u_wsm_rect near_first = {0, 11, 10, 10};
	u_wd_flat_add(list, &n, 4, &near_first);
	const struct u_wsm_rect far = {200, 200, 5, 5};
	u_wd_flat_add(list, &n, 4, &far);
	REQUIRE(n == 4);
	REQUIRE(flat_covers(list, n, 202, 202));
	REQUIRE(flat_covers(list, n, 5, 15));
	REQUIRE(flat_covers(list, n, 95, 95));
	REQUIRE(flat_covers(list, n, 5, 55));
	REQUIRE(flat_covers(list, n, 70, 5));
	REQUIRE_FALSE(flat_covers(list, n, 150, 150)); // still 3D between the groups

	// Many more than the limit, any order: every declared pixel stays covered.
	struct u_wsm_rect many[40];
	n = 0;
	for (int i = 0; i < 40; i++) {
		many[i] = {(i * 37) % 300, (i * 91) % 200, 3 + i % 7, 2 + i % 5};
		u_wd_flat_add(list, &n, 4, &many[i]);
		REQUIRE(n <= 4);
	}
	for (int i = 0; i < 40; i++) {
		REQUIRE(flat_covers(list, n, many[i].x, many[i].y));
		REQUIRE(flat_covers(list, n, many[i].x + many[i].w - 1, many[i].y + many[i].h - 1));
	}
}

TEST_CASE("weave desktop: a window with more 2D areas than a mask entry holds keeps them all 2D")
{
	Desk d;
	d.screens();
	d.window(1, rc(0, 0, 200, 100));
	struct u_wd_declared decl = {};
	decl.woven = true;
	decl.carry_screen = SCREEN_A;
	decl.area_count = 1;
	decl.areas[0] = {0, 0, 200, 100};
	// 24 per-submit rects in a row at the top, 16 latched ones in a row lower
	// down: 40 for a list of U_WSM_MAX_FLAT.
	for (int i = 0; i < 24; i++) {
		decl.flat[decl.flat_count++] = {i * 4, 2, 2, 3};
	}
	for (int i = 0; i < 16; i++) {
		decl.sticky[decl.sticky_count++] = rc(i * 4, 40, i * 4 + 2, 43);
	}
	REQUIRE(decl.flat_count + decl.sticky_count > U_WSM_MAX_FLAT);
	u_wd_window_declare(d.wd, 1, &decl, nullptr);
	d.step();
	for (int i = 0; i < 24; i++) {
		REQUIRE_FALSE(d.on(SCREEN_A, i * 4, 2));
		REQUIRE_FALSE(d.on(SCREEN_A, i * 4 + 1, 4));
	}
	for (int i = 0; i < 16; i++) {
		REQUIRE_FALSE(d.on(SCREEN_A, i * 4, 40));
		REQUIRE_FALSE(d.on(SCREEN_A, i * 4 + 1, 42));
	}
	// Away from them the window is 3D: between the two rows, right of them, below.
	REQUIRE(d.on(SCREEN_A, 10, 20));
	REQUIRE(d.on(SCREEN_A, 150, 3));
	REQUIRE(d.on(SCREEN_A, 150, 41));
	REQUIRE(d.on(SCREEN_A, 10, 80));
	// The merging cost little: only gaps of 2 px between neighbours went 2D.
	REQUIRE(d.set_cells(SCREEN_A) >= 200 * 100 - (24 + 16) * 4 * 3);

	// At the limit nothing is merged: the gaps between the rects stay 3D.
	decl.sticky_count = 0;
	u_wd_window_declare(d.wd, 1, &decl, nullptr);
	d.step(1);
	REQUIRE(d.set_cells(SCREEN_A) == 200 * 100 - 24 * 2 * 3);
	REQUIRE(d.on(SCREEN_A, 2, 3));
}

TEST_CASE("weave desktop: two windows of one size that declare the same numbers are both in the mask")
{
	Desk d;
	d.screens();
	// Side by side, one full-window tile each: window-relative, so identical.
	struct u_wd_declared decl = {};
	decl.woven = true;
	decl.carry_screen = SCREEN_A;
	decl.area_count = 1;
	decl.areas[0] = {0, 0, 90, 80};
	const struct u_wv_rect ca = rc(5, 10, 95, 90), cb = rc(105, 10, 195, 90);
	REQUIRE(u_wd_window_add(d.wd, 1, 1));
	d.place(1, ca);
	REQUIRE(u_wd_window_declare(d.wd, 1, &decl, nullptr));
	d.step();
	REQUIRE(d.set_cells(SCREEN_A) == 90 * 80);
	const uint64_t seq = d.mask(SCREEN_A).seq;

	REQUIRE(u_wd_window_add(d.wd, 2, 2));
	d.place(2, cb);
	// The same bytes as window 1 declared: still a change, for this window.
	REQUIRE(u_wd_window_declare(d.wd, 2, &decl, nullptr));
	REQUIRE(d.step(1));
	REQUIRE(d.mask(SCREEN_A).seq != seq);
	REQUIRE(d.set_cells(SCREEN_A) == 2 * 90 * 80);
	REQUIRE(d.on(SCREEN_A, 50, 50));
	REQUIRE(d.on(SCREEN_A, 150, 50));
	REQUIRE_FALSE(d.on(SCREEN_A, 100, 50)); // the gap between them
	// Declared again, unchanged: nothing to do, and both stay.
	REQUIRE_FALSE(u_wd_window_declare(d.wd, 1, &decl, nullptr));
	REQUIRE_FALSE(u_wd_window_declare(d.wd, 2, &decl, nullptr));
	d.step(1);
	REQUIRE(d.set_cells(SCREEN_A) == 2 * 90 * 80);
}
