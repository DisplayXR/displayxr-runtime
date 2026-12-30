// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief When the D3D11 service's shared panel display processor stops asking
 *        for 3D over a flat weave present-owner (#3105).
 *
 * pipeline_panel_vote_tick() in comp_d3d11_service.cpp asks
 * comp_panel_vote_must_yield() on every render tick; this suite compiles the
 * same header.
 */

#include "catch_amalgamated.hpp"

#include "comp_panel_vote_policy.h"

#include <vector>

namespace {

constexpr int64_t MS = 1000000LL;
constexpr int64_t NOW = 100000 * MS;

xrt_rect
rect(int x, int y, int w, int h)
{
	xrt_rect r = {};
	r.offset.w = x;
	r.offset.h = y;
	r.extent.w = w;
	r.extent.h = h;
	return r;
}

bool
flat(const std::vector<xrt_rect> &on, const std::vector<xrt_rect> &off)
{
	return comp_panel_vote_wish_is_flat(on.data(), (uint32_t)on.size(), off.data(), (uint32_t)off.size());
}

//! A present-owner weaving 3D right now.
comp_panel_vote_state
weaving_3d()
{
	comp_panel_vote_state s = {};
	s.has_own_dp = true;
	s.own_dp_takes_wish = true;
	s.wish_standing = true;
	s.wish_flat = false;
	s.last_submit_ns = NOW - 10 * MS;
	return s;
}

//! The lens as a vendor may drive it: on while any live DP asks for 3D.
bool
lens_on(const comp_panel_vote_state &s, bool own_dp_asks_3d, bool session_3d)
{
	const bool panel_asks_3d = session_3d && !comp_panel_vote_must_yield(&s, NOW);
	return own_dp_asks_3d || panel_asks_3d;
}

} // namespace

TEST_CASE("comp_panel_vote: a flat page is not held in 3D by the panel request", "[comp_panel_vote]")
{
	comp_panel_vote_state s = weaving_3d();
	CHECK(lens_on(s, true, true));

	// The page went flat: the wish still stands, but it is empty.
	s.wish_flat = true;
	CHECK_FALSE(lens_on(s, false, true));

	// The next 3D page.
	s.wish_flat = false;
	CHECK(lens_on(s, true, true));
}

TEST_CASE("comp_panel_vote: a 3D page keeps the panel request, however long it is quiet", "[comp_panel_vote]")
{
	comp_panel_vote_state s = weaving_3d();
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));
	s.last_submit_ns = NOW - 60000 * MS;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));
}

TEST_CASE("comp_panel_vote: back in front of a workspace while the page is flat", "[comp_panel_vote]")
{
	// The wish was withdrawn with the override and nothing is submitted.
	comp_panel_vote_state s = weaving_3d();
	s.wish_standing = false;
	s.last_submit_ns = NOW - COMP_PANEL_VOTE_QUIET_NS;
	CHECK(comp_panel_vote_must_yield(&s, NOW));

	// Still submitting: its wish is about to be published.
	s.last_submit_ns = NOW - COMP_PANEL_VOTE_QUIET_NS + 1;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));

	// An old verdict does not count once the wish is gone.
	s.wish_flat = true;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));

	// Never wove: nothing is known about it.
	s.last_submit_ns = 0;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));
}

TEST_CASE("comp_panel_vote: only for a client that switches the lens itself", "[comp_panel_vote]")
{
	CHECK_FALSE(comp_panel_vote_must_yield(nullptr, NOW));

	comp_panel_vote_state none = {};
	CHECK_FALSE(comp_panel_vote_must_yield(&none, NOW));

	for (bool standing : {true, false}) {
		comp_panel_vote_state s = weaving_3d();
		s.wish_standing = standing;
		s.wish_flat = true;
		s.last_submit_ns = NOW - 10000 * MS;
		REQUIRE(comp_panel_vote_must_yield(&s, NOW));

		// It weaves on the panel display processor.
		s.has_own_dp = false;
		CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));

		// Its own takes no wish: the panel request is its only way to 3D.
		s.has_own_dp = true;
		s.own_dp_takes_wish = false;
		CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));
	}
}

TEST_CASE("comp_panel_vote: a window's own display processor goes before the panel's", "[comp_panel_vote]")
{
	// A flat page of a session with window objects: the wish was withdrawn, the
	// panel request is held.
	comp_panel_vote_state s = weaving_3d();
	s.window_objects = true;
	s.wish_standing = false;
	s.last_submit_ns = NOW - 5000 * MS;
	REQUIRE(comp_panel_vote_must_yield(&s, NOW));

	// Weave-idle gives the window's display processor back first: no blink.
	s.has_own_dp = false;
	s.own_dp_takes_wish = false;
	CHECK(comp_panel_vote_must_yield(&s, NOW));

	// It weaves again and the next display processor is being made.
	s.last_submit_ns = NOW - 10 * MS;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));

	// A wish of another window stands.
	s.last_submit_ns = NOW - 5000 * MS;
	s.wish_standing = true;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));

	// Never wove.
	s.wish_standing = false;
	s.last_submit_ns = 0;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));

	// Without window objects it weaves on the panel's: its request stays.
	s.last_submit_ns = NOW - 5000 * MS;
	s.window_objects = false;
	CHECK_FALSE(comp_panel_vote_must_yield(&s, NOW));
}

TEST_CASE("comp_panel_vote: a wish is flat only when it certainly is", "[comp_panel_vote]")
{
	const xrt_rect window = rect(0, 0, 3840, 2064);
	const xrt_rect tile = rect(100, 200, 640, 480);

	CHECK(flat({tile}, {window}));
	CHECK(flat({tile}, {tile}));
	CHECK(flat({tile, rect(900, 200, 640, 480)}, {rect(0, 0, 10, 10), window}));

	CHECK_FALSE(flat({tile}, {}));
	CHECK_FALSE(flat({tile}, {rect(2000, 1500, 100, 100)}));
	// One of two tiles is still 3D.
	CHECK_FALSE(flat({tile, rect(900, 200, 640, 480)}, {tile}));
	// Partly covered, one pixel short on each side.
	CHECK_FALSE(flat({tile}, {rect(101, 200, 639, 480)}));
	CHECK_FALSE(flat({tile}, {rect(100, 201, 640, 479)}));
	CHECK_FALSE(flat({tile}, {rect(100, 200, 639, 480)}));
	CHECK_FALSE(flat({tile}, {rect(100, 200, 640, 479)}));
	// Covered only by two together: not known, so the panel request stays.
	CHECK_FALSE(flat({tile}, {rect(100, 200, 320, 480), rect(420, 200, 320, 480)}));
	// An empty 3D rect asks for nothing.
	CHECK(flat({rect(100, 200, 0, 480), rect(100, 200, 640, 0)}, {}));
}
