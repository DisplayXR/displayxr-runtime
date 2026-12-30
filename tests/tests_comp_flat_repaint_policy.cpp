// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief When the D3D11 service repaints an app window that does not hold the
 *        panel, under the output-device split (#3200).
 *
 * pipeline_flat_present_split() and svc_flat_split_maintain() in
 * comp_d3d11_service.cpp ask comp_flat_repaint_decide() and
 * comp_flat_stream_decide(); this suite compiles the same header.
 */

#include "catch_amalgamated.hpp"

#include "comp_flat_repaint_policy.h"

namespace {

constexpr int64_t MS = 1000000LL;
constexpr int64_t NOW = 100000 * MS;

//! A window whose frame 5 is on screen and whose client painted nothing since.
comp_flat_repaint_state
settled()
{
	comp_flat_repaint_state s = {};
	s.fits = true;
	s.paint_seq = 40;
	s.submitted_paint_seq = 40;
	s.first_seq = 1;
	s.submitted_seq = 5;
	s.landed_seq = 5;
	s.presented_seq = 5;
	s.last_submit_ns = NOW - 100 * MS;
	return s;
}

comp_flat_stream_state
running()
{
	comp_flat_stream_state s = {};
	s.have = true;
	s.fits = true;
	s.wanted_ns = NOW - 5 * MS;
	return s;
}

} // namespace

TEST_CASE("flat repaint: a window that never held the panel gets its picture", "[flat_repaint]")
{
	comp_flat_repaint_state s = {};
	s.fits = true;
	s.paint_seq = 1;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);

	// Even when the paint counts agree by chance.
	s.paint_seq = 0;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);

	s.first_seq = s.submitted_seq = 1;
	s.last_submit_ns = NOW;
	REQUIRE(comp_flat_repaint_decide(&s, NOW + 8 * MS) == COMP_FLAT_REPAINT_NONE);
	s.landed_seq = 1;
	REQUIRE(comp_flat_repaint_decide(&s, NOW + 16 * MS) == COMP_FLAT_REPAINT_PRESENT);
	s.presented_seq = 1;
	REQUIRE(comp_flat_repaint_decide(&s, NOW + 24 * MS) == COMP_FLAT_REPAINT_NONE);
}

TEST_CASE("flat repaint: only new content is sent, at a bounded rate", "[flat_repaint]")
{
	comp_flat_repaint_state s = settled();
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_NONE);

	s.paint_seq++;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);

	s.last_submit_ns = NOW - COMP_FLAT_REPAINT_INTERVAL_NS + 1;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_NONE);
	s.last_submit_ns = NOW - COMP_FLAT_REPAINT_INTERVAL_NS;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);

	// The paint counter wraps.
	s.submitted_paint_seq = UINT32_MAX;
	s.paint_seq = 0;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);
}

TEST_CASE("flat repaint: a woven or older picture is never shown after losing the panel", "[flat_repaint]")
{
	// It lost the panel: the woven frame must go, with or without new content,
	// and frame 5, sent before it had the panel, is out of date.
	comp_flat_repaint_state s = settled();
	s.first_seq = 0;
	s.presented_seq = 0;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);

	s.first_seq = s.submitted_seq = 6;
	s.last_submit_ns = NOW;
	REQUIRE(comp_flat_repaint_decide(&s, NOW + 40 * MS) == COMP_FLAT_REPAINT_NONE);
	s.landed_seq = 6;
	REQUIRE(comp_flat_repaint_decide(&s, NOW + 40 * MS) == COMP_FLAT_REPAINT_PRESENT);
}

TEST_CASE("flat repaint: one submit in flight, and a lost one is sent again", "[flat_repaint]")
{
	comp_flat_repaint_state s = settled();
	s.submitted_seq = 6;
	s.paint_seq = 50;
	s.last_submit_ns = NOW - COMP_FLAT_REPAINT_LOST_NS + 1;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_NONE);

	s.last_submit_ns = NOW - COMP_FLAT_REPAINT_LOST_NS;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);

	// Also when the client painted nothing after it: the picture is still owed.
	s.submitted_paint_seq = s.paint_seq;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);
}

TEST_CASE("flat repaint: a landed frame is presented before the next is sent", "[flat_repaint]")
{
	comp_flat_repaint_state s = settled();
	s.submitted_seq = s.landed_seq = 6;
	s.paint_seq = 90;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_PRESENT);
	// Also while a larger stream is being made.
	s.fits = false;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_PRESENT);
}

TEST_CASE("flat repaint: a new back buffer is painted again without new content", "[flat_repaint]")
{
	comp_flat_repaint_state s = settled();
	s.target_changed = true;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_PRESENT);
	// Nothing to paint it with yet.
	s.first_seq = 0;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_SUBMIT);
}

TEST_CASE("flat repaint: a hidden window and one that does not fit do nothing", "[flat_repaint]")
{
	comp_flat_repaint_state s = settled();
	s.paint_seq++;
	s.fits = false;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_NONE);

	s = settled();
	s.paint_seq++;
	s.landed_seq = s.submitted_seq = 6;
	s.target_changed = true;
	s.hidden = true;
	REQUIRE(comp_flat_repaint_decide(&s, NOW) == COMP_FLAT_REPAINT_NONE);
}

TEST_CASE("flat stream: made for a visible window that is asked for", "[flat_repaint]")
{
	comp_flat_stream_state s = {};
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);

	s.wanted_ns = NOW - MS;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_BUILD);
	// Asked for after this commit took its time.
	s.wanted_ns = NOW + MS;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_BUILD);

	s.build_not_before_ns = NOW + 1;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);
	s.build_not_before_ns = NOW;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_BUILD);

	s.hidden_since_ns = NOW - 1;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);
	s.hidden_since_ns = NOW - 2 * COMP_FLAT_STREAM_HIDDEN_NS;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);
}

TEST_CASE("flat stream: replaced when it is too small, dropped when it is not needed", "[flat_repaint]")
{
	comp_flat_stream_state s = running();
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);

	s.fits = false;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_BUILD);

	s = running();
	s.wanted_ns = NOW - COMP_FLAT_STREAM_UNWANTED_NS + 1;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);
	s.wanted_ns = NOW - COMP_FLAT_STREAM_UNWANTED_NS;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_DROP);

	s = running();
	s.hidden_since_ns = NOW - COMP_FLAT_STREAM_HIDDEN_NS + 1;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_KEEP);
	s.hidden_since_ns = NOW - COMP_FLAT_STREAM_HIDDEN_NS;
	REQUIRE(comp_flat_stream_decide(&s, NOW) == COMP_FLAT_STREAM_DROP);
}
