// Copyright 2026, DisplayXR contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The `[weave_mask]` diagnostic line (ADR-067 R4): what it says a
 *         mask holds, and how often it may be written.
 */

#include "catch_amalgamated.hpp"

#include "comp_weave_mask_log.h"

#include <string>
#include <vector>

namespace {

struct Mask
{
	uint32_t w, h;
	std::vector<uint8_t> m;
	Mask(uint32_t w_, uint32_t h_) : w(w_), h(h_), m((size_t)w_ * h_, 0) {}
	void
	fill(uint32_t x, uint32_t y, uint32_t rw, uint32_t rh, uint8_t v = 255)
	{
		for (uint32_t j = y; j < y + rh; j++) {
			for (uint32_t i = x; i < x + rw; i++) {
				m[(size_t)j * w + i] = v;
			}
		}
	}
};

struct Win
{
	uint64_t id;
	int32_t x, y;
	uint32_t w, h;
};

std::string
line(const Mask &k,
     uint32_t cell,
     int32_t sx,
     int32_t sy,
     uint32_t sw,
     uint32_t sh,
     uint64_t seq,
     uint64_t writer,
     const std::vector<Win> &wins = {})
{
	std::vector<struct comp_weave_mask_log_win> lw;
	for (const Win &w : wins) {
		lw.push_back({w.id, w.x, w.y, w.w, w.h});
	}
	std::vector<uint8_t> scratch(k.m.size());
	struct comp_weave_mask_log_in in = {};
	in.mask = k.m.data();
	in.mask_w = k.w;
	in.mask_h = k.h;
	in.cell = cell;
	in.screen_x = sx;
	in.screen_y = sy;
	in.screen_w = sw;
	in.screen_h = sh;
	in.seq = seq;
	in.writer = writer;
	in.wins = lw.data();
	in.win_count = (uint32_t)lw.size();
	in.scratch = scratch.data();
	static struct comp_weave_mask_log_rects work;
	char buf[COMP_WEAVE_MASK_LOG_LINE];
	comp_weave_mask_log_format(buf, sizeof(buf), &in, &work);
	return buf;
}

} // namespace

TEST_CASE("weave mask log: two windows, a 2D area and a gap, in screen pixels, each rect with its window")
{
	// A 400x200 px screen at -400,50, cells of 10 px.
	Mask k(40, 20);
	k.fill(0, 0, 10, 20);   // window 0xA: x -400..-300, the whole height
	k.fill(20, 5, 20, 10);  // window 0xB: x -200..0, y 100..200
	k.fill(25, 5, 5, 2, 0); // a 2D strip in window 0xB
	const std::vector<Win> wins = {{0xA, -400, 50, 100, 200}, {0xB, -200, 100, 200, 100}};
	REQUIRE(line(k, 10, -400, 50, 400, 200, 7, 0xA, wins) ==
	        "[weave_mask] seq=7 screen=-400,50,400,200 cell=10 "
	        "3d=-400,50,100,200@0xa;-200,100,50,20@0xb;-100,100,100,20@0xb;-200,120,200,80@0xb "
	        "flat=-300,50,300,50;-300,100,100,100;-150,100,50,20;-300,200,300,50 writer=0xa");
}

TEST_CASE("weave mask log: two equal windows side by side are two rects, a missing one shows")
{
	// Two 200x200 windows that touch at x = 200, both all 3D: one run of cells
	// per row, yet the line names each window's part.
	Mask k(40, 20);
	k.fill(0, 0, 40, 20);
	const std::vector<Win> wins = {{0x11, 0, 0, 200, 200}, {0x22, 200, 0, 200, 200}};
	REQUIRE(line(k, 10, 0, 0, 400, 200, 2, 0x11, wins) ==
	        "[weave_mask] seq=2 screen=0,0,400,200 cell=10 3d=0,0,200,200@0x11;200,0,200,200@0x22 flat=- "
	        "writer=0x11");
	// The second window's area is missing from the mask: no rect carries its name.
	Mask m(40, 20);
	m.fill(0, 0, 20, 20);
	const std::string s = line(m, 10, 0, 0, 400, 200, 3, 0x11, wins);
	REQUIRE(s == "[weave_mask] seq=3 screen=0,0,400,200 cell=10 3d=0,0,200,200@0x11 flat=- writer=0x11");
	REQUIRE(s.find("@0x22") == std::string::npos);
	// 3D cells in no woven window's client area are named as such.
	const std::string t = line(k, 10, 0, 0, 400, 200, 4, 0x11, {{0x11, 0, 0, 200, 200}});
	REQUIRE(t ==
	        "[weave_mask] seq=4 screen=0,0,400,200 cell=10 3d=0,0,200,200@0x11;200,0,200,200@none flat=- "
	        "writer=0x11");
	// A window whose edge is inside a cell takes the whole cell; one off the screen takes none.
	const std::string u = line(m, 10, 0, 0, 400, 200, 5, 0, {{0x33, 5, 5, 190, 190}, {0x44, 900, 0, 100, 100}});
	REQUIRE(u == "[weave_mask] seq=5 screen=0,0,400,200 cell=10 3d=0,0,200,200@0x33 flat=- writer=none");
}

TEST_CASE("weave mask log: no 3D cell, no mask, no writer")
{
	Mask k(8, 4);
	REQUIRE(line(k, 16, 0, 0, 128, 64, 3, 0) ==
	        "[weave_mask] seq=3 screen=0,0,128,64 cell=16 3d=- flat=- writer=none");
	struct comp_weave_mask_log_in in = {};
	in.cell = 1;
	in.seq = 9;
	static struct comp_weave_mask_log_rects work;
	char buf[COMP_WEAVE_MASK_LOG_LINE];
	comp_weave_mask_log_format(buf, sizeof(buf), &in, &work);
	REQUIRE(std::string(buf) == "[weave_mask] seq=9 screen=0,0,0,0 cell=1 3d=- flat=- writer=none");
}

TEST_CASE("weave mask log: the last cell is cut at the screen's edge")
{
	// 100x45 px in cells of 16: 7x3 cells, the last column 4 px, the last row 13 px.
	Mask k(7, 3);
	k.fill(0, 0, 7, 3);
	REQUIRE(line(k, 16, 0, 0, 100, 45, 1, 1, {{1, 0, 0, 100, 45}}) ==
	        "[weave_mask] seq=1 screen=0,0,100,45 cell=16 3d=0,0,100,45@0x1 flat=- writer=0x1");
}

TEST_CASE("weave mask log: more rects than a line holds are counted, not hidden")
{
	// 15 separate columns in one window: 4 are listed, 11 counted. The gaps: 14, 12 listed.
	Mask k(30, 2);
	for (uint32_t i = 0; i < 15; i++) {
		k.fill(i * 2, 0, 1, 2);
	}
	const std::string s = line(k, 1, 0, 0, 30, 2, 1, 1, {{1, 0, 0, 30, 2}});
	REQUIRE(s.find("3d=0,0,1,2@0x1;2,0,1,2@0x1;4,0,1,2@0x1;6,0,1,2@0x1;+11@0x1 flat=1,0,1,2;") !=
	        std::string::npos);
	REQUIRE(s.find(";23,0,1,2;+2 writer=0x1") != std::string::npos);

	// A checkerboard has more rects than the reader follows: it says so.
	Mask c(32, 16);
	for (uint32_t y = 0; y < 16; y++) {
		for (uint32_t x = y % 2; x < 32; x += 2) {
			c.fill(x, y, 1, 1);
		}
	}
	const std::string t = line(c, 1, 0, 0, 32, 16, 1, 1, {{1, 0, 0, 32, 16}});
	REQUIRE(t.find(";+many@0x1 flat=") != std::string::npos);
	REQUIRE(t.find(";+many writer=0x1") != std::string::npos);

	// Sixteen windows with four ragged rects each and a full flat list: the line still ends whole.
	Mask big(256, 144);
	std::vector<Win> wins;
	for (uint32_t i = 0; i < 16; i++) {
		const uint32_t x = (i % 8) * 32, y = (i / 8) * 72;
		for (uint32_t r = 0; r < 6; r++) {
			big.fill(x + r, y + r * 8, 20, 6);
		}
		wins.push_back(
		    {0xfffffff0ull + i, (int32_t)(x * 15) - 100000, (int32_t)(y * 15) - 100000, 30 * 15, 70 * 15});
	}
	const std::string v =
	    line(big, 15, -100000, -100000, 3840, 2160, 18446744073709551615ull, 0xffffffffffffull, wins);
	REQUIRE(v.size() < COMP_WEAVE_MASK_LOG_LINE - 1);
	REQUIRE(v.rfind(" writer=0xffffffffffff") == v.size() - 22);
	REQUIRE(v.find("@0xfffffffb;") != std::string::npos); // the twelfth window
	REQUIRE(v.find("@0xfffffffc") == std::string::npos);  // the thirteenth is not named
	REQUIRE(v.find("@more") != std::string::npos);        // and its cells say so
	REQUIRE(v.find("@none") == std::string::npos);
}

TEST_CASE("weave mask log: at most four lines per second")
{
	const int64_t ms = 1000 * 1000;
	REQUIRE(comp_weave_mask_log_due(0, 5 * ms)); // never written: at once
	REQUIRE_FALSE(comp_weave_mask_log_due(1000 * ms, 1000 * ms));
	REQUIRE_FALSE(comp_weave_mask_log_due(1000 * ms, 1249 * ms));
	REQUIRE(comp_weave_mask_log_due(1000 * ms, 1250 * ms));
	REQUIRE(comp_weave_mask_log_due(1000 * ms, 9000 * ms));
	// A drag that changes the mask every 10 ms for a second writes 4 or 5 lines.
	int64_t last = 0;
	int lines = 0;
	for (int64_t t = 1000 * ms; t < 2000 * ms; t += 10 * ms) {
		if (comp_weave_mask_log_due(last, t)) {
			last = t;
			lines++;
		}
	}
	REQUIRE(lines == 4);
}
