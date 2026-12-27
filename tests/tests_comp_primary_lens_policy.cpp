// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief The D3D11 service with the presenter's window on another 3D screen:
 *        the primary screen's lens, and the screen that weaves (#3134).
 *
 * pipeline_primary_lens_tick() and pipeline_segments_weave() in
 * comp_d3d11_service.cpp ask these two functions; this suite compiles the same
 * header. The per-screen weave itself needs two panels: a hardware check.
 */

#include "catch_amalgamated.hpp"

#include "util/comp_segments.h"

#include "comp_primary_lens_policy.h"

namespace {

constexpr uint64_t HEAD = 0x11;
constexpr uint64_t SECOND = 0x22;

//! A 1000 px wide window with @p on_head px on the primary, the rest on SECOND.
xrt_segment_metrics
window(int on_head)
{
	xrt_segment_metrics m = {};
	auto add = [&](uint64_t id, bool primary, int x, int w) {
		if (w <= 0) {
			return;
		}
		xrt_segment_metric &s = m.seg[m.count++];
		s.screen_id = id;
		s.is_primary = primary;
		s.window_rect.offset.w = x;
		s.window_rect.extent.w = w;
		s.window_rect.extent.h = 500;
	};
	add(HEAD, true, 0, on_head);
	add(SECOND, false, on_head, 1000 - on_head);
	return m;
}

} // namespace

TEST_CASE("primary_lens: 2D only for a segmented app window that left the primary")
{
	comp_primary_lens_state s = {};
	CHECK_FALSE(comp_primary_lens_must_stay_2d(nullptr));
	CHECK_FALSE(comp_primary_lens_must_stay_2d(&s)); // no presenter

	s.shows_app_window = true;
	s.has_segments = true;
	s.primary_covered = false;
	CHECK(comp_primary_lens_must_stay_2d(&s));

	s.primary_covered = true; // back, or straddling
	CHECK_FALSE(comp_primary_lens_must_stay_2d(&s));

	s.primary_covered = false;
	s.has_segments = false; // nothing else can weave it: keep the shipped behaviour
	CHECK_FALSE(comp_primary_lens_must_stay_2d(&s));

	s.has_segments = true;
	s.shows_app_window = false; // the service window, a present-owner, nobody
	CHECK_FALSE(comp_primary_lens_must_stay_2d(&s));
}

TEST_CASE("primary_lens: the margin is the segment manager's hand-off margin")
{
	CHECK(COMP_PRIMARY_LENS_MARGIN_PCT == COMP_SEGMENTS_DEFAULT_HANDOFF_MARGIN_PCT);
}

TEST_CASE("primary_lens: weave screen of a window on one screen")
{
	const xrt_segment_metrics none = {};
	CHECK(comp_primary_lens_weave_screen(nullptr, SECOND) == 0);
	CHECK(comp_primary_lens_weave_screen(&none, 0) == 0);
	CHECK(comp_primary_lens_weave_screen(&none, SECOND) == 0); // back on the primary

	const xrt_segment_metrics second = window(0);
	CHECK(comp_primary_lens_weave_screen(&second, 0) == SECOND);
	CHECK(comp_primary_lens_weave_screen(&second, SECOND) == SECOND);
}

TEST_CASE("primary_lens: weave screen holds inside the margin while straddling")
{
	const xrt_segment_metrics at_45 = window(450); // 55 % on SECOND: a 10 % lead
	CHECK(comp_primary_lens_weave_screen(&at_45, 0) == 0);
	CHECK(comp_primary_lens_weave_screen(&at_45, SECOND) == SECOND);

	const xrt_segment_metrics at_40 = window(400); // a 20 % lead: due
	CHECK(comp_primary_lens_weave_screen(&at_40, 0) == SECOND);

	const xrt_segment_metrics at_60 = window(600); // and back
	CHECK(comp_primary_lens_weave_screen(&at_60, SECOND) == 0);
	const xrt_segment_metrics at_55 = window(550);
	CHECK(comp_primary_lens_weave_screen(&at_55, SECOND) == SECOND);
}

TEST_CASE("primary_lens: a screen that is gone from the table loses the window at once")
{
	const xrt_segment_metrics second = window(0);
	CHECK(comp_primary_lens_weave_screen(&second, 0x33) == SECOND);
}
