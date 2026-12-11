// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief The per-session hardware 2D/3D wish across a session end -> begin
 *        bounce (comp_multi_mode_wish.h).
 *
 * WHAT IS PINNED
 * --------------
 * multi_compositor_request_display_mode() and multi_compositor_init_session_render()
 * in comp_multi_compositor.c ask the same header, so there is no second copy of
 * the rule. The model below replays what a session's wish and its (cached)
 * display processor do through the sequence seen on a portrait-natural Android
 * phone: the app's session runs in 3D, a dialog pauses the app, xrEndSession asks
 * for 2D while the render path is up, xrBeginSession asks for 3D while it is
 * down, and the render worker rebuilds it with the cached DP.
 *
 * The end-to-end shape (the panel's lens really coming back on) needs a device;
 * it is a hardware check.
 */

#include "catch_amalgamated.hpp"

#include "comp_multi_mode_wish.h"

namespace {

//! One session's multi_compositor + its cached DP, as far as the mode goes.
struct session
{
	bool keep = true;       //!< DXR_MULTI_MODE_WISH_KEEP
	bool render_up = false; //!< session_render.initialized
	bool has_dp = false;    //!< session_render.display_processor != NULL
	bool wish_3d = true;    //!< mc->hardware_display_3d (initial value: 3D)
	bool dp_3d = true;      //!< what the DP was last told (a new DP starts 3D)

	void
	request(bool enable_3d)
	{
		if (!render_up) {
			if (comp_multi_mode_wish_record_while_down(keep)) {
				wish_3d = enable_3d;
			}
			return;
		}
		wish_3d = enable_3d;
		if (has_dp) {
			dp_3d = enable_3d;
		}
	}

	void
	init_render()
	{
		const bool reused = has_dp;
		if (!has_dp) {
			has_dp = true;
			dp_3d = true;
		}
		bool want = true;
		if (comp_multi_mode_wish_apply_at_init(reused, wish_3d, keep, &want)) {
			dp_3d = want;
		}
		render_up = true;
	}

	void
	end()
	{
		request(false);    // oxr_session_end: hardware 2D while the render path is up
		render_up = false; // multi_compositor_end_session; the DP stays cached (#528)
	}
};

} // namespace

TEST_CASE("comp_multi_mode_wish: begin -> end -> begin comes back in 3D")
{
	session s;
	s.request(true); // xrBeginSession: before the render worker built the path
	s.init_render();
	CHECK(s.dp_3d);

	s.end();
	CHECK_FALSE(s.dp_3d); // the panel goes flat behind a paused app: correct

	s.request(true); // xrBeginSession again: the path is still down
	CHECK(s.wish_3d);
	s.init_render(); // the cached DP is reused
	CHECK(s.dp_3d);
}

TEST_CASE("comp_multi_mode_wish: the kill switch restores the old rule (stuck in 2D)")
{
	session s;
	s.keep = false;
	s.request(true);
	s.init_render();
	s.end();
	s.request(true);
	s.init_render();
	CHECK_FALSE(s.wish_3d);
	CHECK_FALSE(s.dp_3d);
}

TEST_CASE("comp_multi_mode_wish: a 2D wish before the first render path is applied (#64)")
{
	for (const bool keep : {true, false}) {
		session s;
		s.keep = keep;
		s.wish_3d = false; // e.g. an idle splash asked for 2D at session begin
		s.init_render();   // a new DP starts in 3D and is told 2D, under either rule
		CHECK_FALSE(s.dp_3d);
	}
}

TEST_CASE("comp_multi_mode_wish: a new DP with a 3D wish is not told anything")
{
	bool want = false;
	CHECK_FALSE(comp_multi_mode_wish_apply_at_init(false, true, true, &want));
	CHECK(want);
	CHECK_FALSE(comp_multi_mode_wish_apply_at_init(false, true, false, &want));
}

TEST_CASE("comp_multi_mode_wish: a reused DP is told the standing wish either way")
{
	bool want = false;
	CHECK(comp_multi_mode_wish_apply_at_init(true, true, true, &want));
	CHECK(want);
	CHECK(comp_multi_mode_wish_apply_at_init(true, false, true, &want));
	CHECK_FALSE(want);
	// Old rule: only the 2D one.
	CHECK_FALSE(comp_multi_mode_wish_apply_at_init(true, true, false, &want));
	CHECK(comp_multi_mode_wish_apply_at_init(true, false, false, &want));
}

TEST_CASE("comp_multi_mode_wish: the app's own 2D request while the path is down is kept")
{
	session s;
	s.request(true);
	s.init_render();
	s.end();
	s.request(false); // the app chose 2D at begin (it is a 2D wish, not a stale one)
	s.init_render();
	CHECK_FALSE(s.dp_3d);
}
