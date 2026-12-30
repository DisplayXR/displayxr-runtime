// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067), desktop-Linux engine: whose display
 *         processor answers a locate for a window object
 *         (comp_multi_weave_eye_pick.h over comp_weave_eye_cross_pick).
 */

#include "catch_amalgamated.hpp"

#include "multi/comp_multi_weave_eye_pick.h"

#include <vector>

namespace {

//! One window object that has submitted.
struct comp_multi_weave_eye_fact
fact(uint64_t order, uint64_t handle, bool own, bool woven)
{
	struct comp_multi_weave_eye_fact f = {};
	f.order = order;
	f.handle = handle;
	f.own = own;
	f.woven = woven;
	return f;
}

const uint64_t kWinA = 0x1000; // the OS window both sessions name
const uint64_t kWinB = 0x2000;

} // namespace

TEST_CASE("eye pick: a session that only locates reads the viewer from the session that weaves the same window")
{
	// The asker's own window objects never submit, so they are not in the
	// list at all. The other session weaves window A and window B.
	struct comp_multi_weave_eye_fact f[2] = {
	    fact(3, kWinB, false, true),
	    fact(5, kWinA, false, true),
	};
	struct comp_multi_weave_eye_answer a = comp_multi_weave_eye_pick(f, 2, kWinA, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(a.index == 1);
	REQUIRE(a.order == 5);
	// For window B the other one.
	a = comp_multi_weave_eye_pick(f, 2, kWinB, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(a.order == 3);
}

TEST_CASE("eye pick: nobody weaves this window, a woven window on the screen answers: one screen, one viewer")
{
	// Window A's weave is hidden; window B is woven.
	struct comp_multi_weave_eye_fact f[2] = {
	    fact(3, kWinB, false, true),
	    fact(5, kWinA, false, false),
	};
	struct comp_multi_weave_eye_answer a = comp_multi_weave_eye_pick(f, 2, kWinA, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(a.order == 3);
	// A window created without a handle is never "the same window".
	struct comp_multi_weave_eye_fact g[1] = {fact(7, 0, false, true)};
	a = comp_multi_weave_eye_pick(g, 1, 0, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(a.order == 7);
}

TEST_CASE("eye pick: a woven window of the asking session keeps the rule from before")
{
	struct comp_multi_weave_eye_fact f[3] = {
	    fact(1, kWinA, false, true), // another session weaves the same window, older
	    fact(2, kWinB, true, true),  // but the asker weaves one itself
	    fact(4, kWinA, true, false), // the asked window, flat
	};
	const struct comp_multi_weave_eye_answer a = comp_multi_weave_eye_pick(f, 3, kWinA, 1);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_OWN);
	REQUIRE(a.index == -1);
	REQUIRE(a.order == 0);
}

TEST_CASE("eye pick: nobody woven is nobody, whatever exists")
{
	struct comp_multi_weave_eye_fact f[3] = {
	    fact(1, kWinA, false, false), // hidden, held in 2D, off the screen, empty, not ready
	    fact(2, kWinA, true, false),
	    fact(3, kWinB, false, false),
	};
	struct comp_multi_weave_eye_answer a = comp_multi_weave_eye_pick(f, 3, kWinA, 1);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_NOBODY);
	REQUIRE(a.index == -1);
	REQUIRE(a.order == 0);
	// No window object has submitted at all.
	a = comp_multi_weave_eye_pick(nullptr, 0, kWinA, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_NOBODY);
	// A cleared entry (order 0) is not a window.
	struct comp_multi_weave_eye_fact z[1] = {fact(0, kWinA, false, true)};
	REQUIRE(comp_multi_weave_eye_pick(z, 1, kWinA, 0).from == COMP_WEAVE_EYE_FROM_NOBODY);
}

TEST_CASE("eye pick: two sessions that weave the same window do not take turns")
{
	struct comp_multi_weave_eye_fact f[2] = {
	    fact(8, kWinA, false, true),
	    fact(6, kWinA, false, true),
	};
	// Nobody answered yet: the older one.
	struct comp_multi_weave_eye_answer a = comp_multi_weave_eye_pick(f, 2, kWinA, 0);
	REQUIRE(a.order == 6);
	// The younger answered last time: it keeps answering while it is woven...
	a = comp_multi_weave_eye_pick(f, 2, kWinA, 8);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(a.order == 8);
	// ...and the answer moves when it stops.
	f[0].woven = false;
	a = comp_multi_weave_eye_pick(f, 2, kWinA, 8);
	REQUIRE(a.order == 6);
	// The one that answered last time is gone from the list (destroyed).
	a = comp_multi_weave_eye_pick(&f[1], 1, kWinA, 8);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(a.order == 6);
	// The same window beats a longer-standing answer from elsewhere on the screen.
	struct comp_multi_weave_eye_fact g[2] = {
	    fact(2, kWinB, false, true),
	    fact(9, kWinA, false, true),
	};
	a = comp_multi_weave_eye_pick(g, 2, kWinA, 2);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW);
	REQUIRE(a.order == 9);
}

TEST_CASE("eye pick: more facts than the list holds are cut, never read past")
{
	std::vector<struct comp_multi_weave_eye_fact> f;
	for (uint32_t i = 0; i < COMP_MULTI_WEAVE_EYE_MAX_FACTS + 8; i++) {
		f.push_back(fact(100 + i, kWinB, false, false));
	}
	f.back().woven = true; // beyond the cut
	struct comp_multi_weave_eye_answer a = comp_multi_weave_eye_pick(f.data(), (uint32_t)f.size(), kWinA, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_NOBODY);
	f[COMP_MULTI_WEAVE_EYE_MAX_FACTS - 1].woven = true; // the last one inside
	a = comp_multi_weave_eye_pick(f.data(), (uint32_t)f.size(), kWinA, 0);
	REQUIRE(a.from == COMP_WEAVE_EYE_FROM_SCREEN);
	REQUIRE(a.index == COMP_MULTI_WEAVE_EYE_MAX_FACTS - 1);
}
