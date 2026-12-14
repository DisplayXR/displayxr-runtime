// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043) R1: the platform-neutral pieces the
 *         service's camera manager is built from, pinned host-side.
 *
 *  - the per-stream latest-wins ring: a pinned slot is never written, the
 *    writer always finds a free slot, NOT READY until something newer lands,
 *    skipped frames are counted, suspension clears the pin;
 *  - the decimator: exact ratios (30 -> 15, 30 -> 20), no burst after a pause;
 *    its non-advancing "would accept" agrees with accept frame for frame and
 *    changes nothing;
 *  - the rectify plan: the demand gate and the direct-into-slot eligibility;
 *  - plane layout + format conversion round trips;
 *  - the persistent id: stable, per consumer, never the raw identity;
 *  - the sim_display FAKE scene: the disparity probe measures exactly the
 *    disparities the scene was built with, and the frame counter differs
 *    between frames;
 *  - the plug-in iface: the camera slots are appended after the ADR-042 lift
 *    slot and the ADR-045 platform-state slot (ADR-020 append-only), and end
 *    the struct.
 */

#include "catch_amalgamated.hpp"

#include "util/u_stereo_camera.h"
#include "xrt/xrt_plugin.h"
#include "xrt/xrt_stereo_camera.h"

#include "sim_display_stereo_camera_pattern.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <set>
#include <vector>

TEST_CASE("stereo camera ring: latest-wins with one pin", "[stereo_camera]")
{
	u_stereo_camera_ring r;
	u_stereo_camera_ring_init(&r);

	int32_t slot = -1;
	uint64_t seq = 0;
	CHECK_FALSE(u_stereo_camera_ring_acquire(&r, &slot, &seq)); // nothing yet

	int32_t w1 = u_stereo_camera_ring_begin_write(&r);
	REQUIRE(w1 >= 0);
	u_stereo_camera_ring_publish(&r, w1, 1);
	REQUIRE(u_stereo_camera_ring_acquire(&r, &slot, &seq));
	CHECK(slot == w1);
	CHECK(seq == 1);
	CHECK_FALSE(u_stereo_camera_ring_acquire(&r, &slot, &seq)); // not newer

	// Many publishes while the consumer holds its pin: the writer must never
	// be handed the pinned slot, and every unacquired frame counts as skipped.
	for (uint64_t s = 2; s < 50; s++) {
		int32_t w = u_stereo_camera_ring_begin_write(&r);
		REQUIRE(w >= 0);
		REQUIRE(w != r.pinned);
		REQUIRE(w != r.latest);
		u_stereo_camera_ring_publish(&r, w, s);
	}
	CHECK(r.skipped == 47); // 2..48 superseded, 49 is the latest
	REQUIRE(u_stereo_camera_ring_acquire(&r, &slot, &seq));
	CHECK(seq == 49);
	CHECK(r.acquired == 2);

	// Suspension: pin dropped, latest forgotten, next publish is not a skip.
	u_stereo_camera_ring_clear(&r);
	CHECK(r.pinned == -1);
	CHECK_FALSE(u_stereo_camera_ring_acquire(&r, &slot, &seq));
	int32_t w = u_stereo_camera_ring_begin_write(&r);
	u_stereo_camera_ring_publish(&r, w, 50);
	CHECK(r.skipped == 47);
	REQUIRE(u_stereo_camera_ring_acquire(&r, &slot, &seq));
	CHECK(seq == 50);
}

TEST_CASE("stereo camera ring: a pinned slot stays byte-stable", "[stereo_camera]")
{
	// Simulate the payload: each slot holds the sequence last written into it.
	u_stereo_camera_ring r;
	u_stereo_camera_ring_init(&r);
	uint64_t payload[U_STEREO_CAMERA_RING_SLOTS] = {0, 0, 0};
	int32_t slot = -1;
	uint64_t seq = 0, held = 0;
	int32_t held_slot = -1;
	for (uint64_t s = 1; s <= 1000; s++) {
		int32_t w = u_stereo_camera_ring_begin_write(&r);
		payload[w] = s;
		u_stereo_camera_ring_publish(&r, w, s);
		if (held_slot >= 0) {
			REQUIRE(payload[held_slot] == held); // never overwritten under the pin
		}
		if (s % 7 == 0 && u_stereo_camera_ring_acquire(&r, &slot, &seq)) {
			REQUIRE(payload[slot] == seq);
			held = seq;
			held_slot = slot;
		}
	}
}

TEST_CASE("stereo camera decimator", "[stereo_camera]")
{
	const int64_t p30 = 33333333;
	auto count = [&](float max_rate, int frames, int64_t pause_at = -1) {
		u_stereo_camera_decimator d;
		u_stereo_camera_decimator_init(&d, max_rate, 30.0f);
		int n = 0;
		int64_t t = 1000000000;
		for (int i = 0; i < frames; i++) {
			if (i == pause_at) {
				t += 2000000000; // a 2 s gap (suspended source)
			}
			n += u_stereo_camera_decimator_accept(&d, t) ? 1 : 0;
			t += p30;
		}
		return n;
	};
	CHECK(count(0.0f, 300) == 300);
	CHECK(count(30.0f, 300) == 300);
	CHECK(count(60.0f, 300) == 300); // never interpolates up
	CHECK(count(15.0f, 300) == 150);
	CHECK(count(20.0f, 300) == 200);
	CHECK(count(10.0f, 300) == 100);
	// After a pause the gate re-anchors: no burst of "missed" frames.
	int with_pause = count(15.0f, 300, 150);
	CHECK(with_pause >= 150);
	CHECK(with_pause <= 151);
}

TEST_CASE("stereo camera decimator: would_accept is accept without the side effect", "[stereo_camera]")
{
	// Every rate the accept tests use, on 30 and 60 Hz sources, with +-3 ms
	// jitter and a pause: the prediction made BEFORE rectifying must be the
	// answer accept gives right after, and asking must change nothing.
	const float sources[] = {30.0f, 60.0f};
	const float rates[] = {0.0f, 10.0f, 15.0f, 20.0f, 24.0f, 30.0f, 45.0f, 60.0f, 90.0f};
	for (float src : sources) {
		const int64_t period = (int64_t)(1e9 / (double)src);
		for (float rate : rates) {
			u_stereo_camera_decimator d;
			u_stereo_camera_decimator_init(&d, rate, src);
			int64_t t = 1000000000;
			int accepted = 0;
			for (int i = 0; i < 600; i++) {
				if (i == 300) {
					t += 2000000000; // a 2 s gap (suspended source)
				}
				const int64_t jitter = (int64_t)((i * 7919) % 7 - 3) * 1000000;
				const int64_t ts = t + jitter;
				const u_stereo_camera_decimator before = d;
				const bool would = u_stereo_camera_decimator_would_accept(&d, ts);
				CHECK(u_stereo_camera_decimator_would_accept(&d, ts) == would); // asking twice
				CHECK(std::memcmp(&before, &d, sizeof(d)) == 0);                // changed nothing
				const bool acc = u_stereo_camera_decimator_accept(&d, ts);
				REQUIRE(acc == would);
				accepted += acc ? 1 : 0;
				t += period;
			}
			if (rate <= 0.0f || rate >= src) {
				CHECK(accepted == 600);
			} else {
				// About rate/src of the frames (the pause may re-anchor one).
				const double expect = 600.0 * rate / src;
				CHECK(std::fabs(accepted - expect) <= 3.0);
			}
		}
	}
}

TEST_CASE("stereo camera rectify plan: demand gate + direct-into-slot", "[stereo_camera]")
{
	const uint32_t NV12 = 2, GRAY8 = 1;
	const uint32_t W = 2560, H = 720;
	u_stereo_camera_rectify_plan p;
	auto want = [](bool due, uint32_t fmt, uint32_t w, uint32_t h) {
		u_stereo_camera_rectify_want x = {};
		x.due = due;
		x.format = fmt;
		x.width = w;
		x.height = h;
		return x;
	};

	SECTION("no RECTIFIED stream: never rectify")
	{
		u_stereo_camera_rectify_plan_make(nullptr, 0, NV12, W, H, true, true, &p);
		CHECK_FALSE(p.rectify);
		CHECK(p.direct == -1);
		u_stereo_camera_rectify_plan_make(nullptr, 0, NV12, W, H, false, true, &p);
		CHECK_FALSE(p.rectify);
	}
	SECTION("one stream, not due: the gate skips, the old rule still rectifies")
	{
		u_stereo_camera_rectify_want w[1] = {want(false, NV12, W, H)};
		u_stereo_camera_rectify_plan_make(w, 1, NV12, W, H, true, true, &p);
		CHECK_FALSE(p.rectify);
		CHECK(p.due_count == 0);
		CHECK(p.direct == -1);
		u_stereo_camera_rectify_plan_make(w, 1, NV12, W, H, false, true, &p);
		CHECK(p.rectify); // gate off = every frame, as before
		CHECK(p.direct == -1);
	}
	SECTION("one due stream of the rectifier's format and size: direct")
	{
		u_stereo_camera_rectify_want w[1] = {want(true, NV12, W, H)};
		u_stereo_camera_rectify_plan_make(w, 1, NV12, W, H, true, true, &p);
		CHECK(p.rectify);
		CHECK(p.direct == 0);
		u_stereo_camera_rectify_plan_make(w, 1, NV12, W, H, false, true, &p);
		CHECK(p.direct == 0); // direct does not need the gate
		u_stereo_camera_rectify_plan_make(w, 1, NV12, W, H, true, false, &p);
		CHECK(p.rectify);
		CHECK(p.direct == -1); // direct switched off
	}
	SECTION("a scaled stream or another format keeps the copy")
	{
		u_stereo_camera_rectify_want a[1] = {want(true, NV12, 1280, 360)};
		u_stereo_camera_rectify_plan_make(a, 1, NV12, W, H, true, true, &p);
		CHECK(p.rectify);
		CHECK(p.direct == -1);
		u_stereo_camera_rectify_want b[1] = {want(true, GRAY8, W, H)};
		u_stereo_camera_rectify_plan_make(b, 1, NV12, W, H, true, true, &p);
		CHECK(p.rectify);
		CHECK(p.direct == -1);
	}
	SECTION("two due streams keep the copy; one due among several is direct")
	{
		u_stereo_camera_rectify_want two[2] = {want(true, NV12, W, H), want(true, NV12, W, H)};
		u_stereo_camera_rectify_plan_make(two, 2, NV12, W, H, true, true, &p);
		CHECK(p.rectify);
		CHECK(p.due_count == 2);
		CHECK(p.direct == -1);
		u_stereo_camera_rectify_want one[3] = {want(false, NV12, W, H), want(true, NV12, W, H),
		                                       want(false, GRAY8, 1280, 360)};
		u_stereo_camera_rectify_plan_make(one, 3, NV12, W, H, true, true, &p);
		CHECK(p.rectify);
		CHECK(p.due_count == 1);
		CHECK(p.direct == 1);
	}
	SECTION("a 30 Hz consumer on a 60 Hz source rectifies half the frames")
	{
		u_stereo_camera_decimator d;
		u_stereo_camera_decimator_init(&d, 30.0f, 60.0f);
		int rectified = 0;
		int64_t t = 1000000000;
		for (int i = 0; i < 600; i++, t += 16666667) {
			u_stereo_camera_rectify_want w[1] = {
			    want(u_stereo_camera_decimator_would_accept(&d, t), NV12, W, H)};
			u_stereo_camera_rectify_plan_make(w, 1, NV12, W, H, true, true, &p);
			rectified += p.rectify ? 1 : 0;
			const bool acc = u_stereo_camera_decimator_accept(&d, t);
			CHECK(acc == p.rectify); // every rectified frame is taken, none is wasted
		}
		CHECK(rectified == 300);
	}
}

TEST_CASE("stereo camera decimator takes every n-th frame of a whole-multiple source", "[stereo_camera]")
{
	// A 59.0 fps source (the tablet's rear pair in its binned mode) into a 30 fps
	// stream: the steps between delivered frames, in source frames. On the
	// consumer's own 33.3 ms grid this gave a 1-frame step every ~24 frames.
	const int64_t p59 = 16949152;
	auto steps = [&](float max_rate, float advertised, int frames, int skip_every, int64_t jitter_ns) {
		u_stereo_camera_decimator d;
		u_stereo_camera_decimator_init(&d, max_rate, advertised);
		std::vector<int> out;
		int last = -1;
		for (int i = 0; i < frames; i++) {
			if (skip_every > 0 && i % skip_every == skip_every - 1) {
				continue; // the camera thread never saw this frame
			}
			const int64_t t = 1000000000 + (int64_t)i * p59 + ((i * 7919) % 3 - 1) * jitter_ns;
			if (u_stereo_camera_decimator_accept(&d, t)) {
				if (last >= 0) {
					out.push_back(i - last);
				}
				last = i;
			}
		}
		return out;
	};
	// Rate known, and unknown (learned from the first two stamps).
	for (float adv : {59.0f, 0.0f}) {
		const std::vector<int> s = steps(30.0f, adv, 600, 0, 0);
		REQUIRE(s.size() >= 295);
		for (size_t i = 2; i < s.size(); i++) {
			CHECK(s[i] == 2);
		}
	}
	// 1 ms of stamp jitter changes nothing.
	for (int v : steps(30.0f, 59.0f, 600, 0, 1000000)) {
		CHECK(v == 2);
	}
	// A wrong advert (45 claimed, 59 delivered): the stamps correct it within a few frames.
	{
		const std::vector<int> s = steps(30.0f, 45.0f, 600, 0, 0);
		for (size_t i = 4; i < s.size(); i++) {
			CHECK(s[i] == 2);
		}
	}
	// A skipped source frame costs one longer step, never a 1-frame one after it.
	{
		const std::vector<int> s = steps(30.0f, 59.0f, 600, 25, 0);
		int longer = 0;
		for (int v : s) {
			CHECK(v >= 2);
			CHECK(v <= 3);
			longer += v == 3 ? 1 : 0;
		}
		CHECK(longer >= 1);
	}
	// Odd steps at the start (a capture that restarts twice before it settles,
	// as a lens-phase lock does) must not leave the gate on the wrong rule.
	{
		u_stereo_camera_decimator d;
		u_stereo_camera_decimator_init(&d, 30.0f, 0.0f);
		int64_t t = 1000000000;
		for (int64_t odd :
		     {9000000LL, 16949152LL, 400000000LL, 3000000LL, 16949152LL, 650000000LL, 11000000LL}) {
			u_stereo_camera_decimator_accept(&d, t);
			t += odd;
		}
		int last = -1, bad = 0;
		for (int i = 0; i < 300; i++, t += p59) {
			if (u_stereo_camera_decimator_accept(&d, t)) {
				bad += (last >= 0 && i > 12 && i - last != 2) ? 1 : 0;
				last = i;
			}
		}
		CHECK(bad == 0);
	}
	// 60 into 20 (n = 3) and 59 into 15 (n = 4, 1.7 % off): still whole.
	for (int v : steps(20.0f, 59.0f, 600, 0, 0)) {
		CHECK(v == 3);
	}
	for (int v : steps(15.0f, 59.0f, 600, 0, 0)) {
		CHECK(v == 4);
	}
	// 59 into 24 (2.46): not a whole multiple, the grid decides (2 and 3 mixed, 24 a second).
	{
		const std::vector<int> s = steps(24.0f, 59.0f, 590, 0, 0);
		CHECK(s.size() >= 238);
		CHECK(s.size() <= 241);
	}
}

TEST_CASE("stereo camera rate meter measures, never trusts the advert", "[stereo_camera]")
{
	u_stereo_camera_rate_meter m = {};
	CHECK(m.rate == 0.0f); // unknown until a window completes
	// A 60 Hz source with +-2 ms arrival jitter (the SR tracker's shape).
	int64_t t = 1000000000;
	int completed = 0;
	for (int i = 0; i <= U_STEREO_CAMERA_RATE_WINDOW; i++) {
		int64_t jitter = (i % 2 == 0 ? 1 : -1) * 2000000;
		completed +=
		    u_stereo_camera_rate_meter_push(&m, t + (i == 0 || i == U_STEREO_CAMERA_RATE_WINDOW ? 0 : jitter))
		        ? 1
		        : 0;
		t += 16666667;
	}
	CHECK(completed == 1);
	CHECK(m.rate == Catch::Approx(60.0f).margin(0.05f));

	// A suspension gap restarts the window instead of dragging the rate down.
	u_stereo_camera_rate_meter g = {};
	t = 1000000000;
	for (int i = 0; i < 30; i++, t += 33333333) {
		u_stereo_camera_rate_meter_push(&g, t);
	}
	t += 3000000000ll;
	bool done = false;
	for (int i = 0; i <= U_STEREO_CAMERA_RATE_WINDOW; i++, t += 33333333) {
		done = u_stereo_camera_rate_meter_push(&g, t) || done;
	}
	CHECK(done);
	CHECK(g.rate == Catch::Approx(30.0f).margin(0.05f));

	// Restart (source re-opened) keeps the last measurement.
	u_stereo_camera_rate_meter_restart(&g);
	CHECK(g.rate == Catch::Approx(30.0f).margin(0.05f));
}

TEST_CASE("spec v8: SBS downscale keeps each eye to its own half, in every format", "[stereo_camera][v8]")
{
	// 2 x 64 x 48 -> 2 x 32 x 24 (and a non-integer 2 x 40 x 30). Left half a
	// horizontal ramp, right half a constant: the seam must not bleed.
	const uint32_t W = 128, H = 48;
	for (uint32_t format : {1u, 2u, 3u}) {
		u_stereo_camera_planes sl;
		REQUIRE(u_stereo_camera_layout(format, W, H, &sl));
		std::vector<uint8_t> src((size_t)sl.size, 0);
		for (uint32_t y = 0; y < H; y++) {
			for (uint32_t x = 0; x < W; x++) {
				const uint8_t v = x < W / 2 ? (uint8_t)(x * 2) : (uint8_t)240;
				if (format == 3) {
					uint8_t *p =
					    src.data() + sl.offset[0] + (size_t)y * sl.pitch[0] + 4 * (size_t)x;
					p[0] = p[1] = p[2] = v;
					p[3] = 255;
				} else {
					src[sl.offset[0] + (size_t)y * sl.pitch[0] + x] = v;
				}
			}
		}
		if (format == 2) { // chroma: left eye U=V=100, right eye U=V=200
			for (uint32_t y = 0; y < H / 2; y++) {
				for (uint32_t x = 0; x < W; x++) {
					src[sl.offset[1] + (size_t)y * sl.pitch[1] + x] = x < W / 2 ? 100 : 200;
				}
			}
		}
		const uint8_t *planes[2] = {src.data() + sl.offset[0],
		                            sl.plane_count > 1 ? src.data() + sl.offset[1] : nullptr};
		const uint32_t pitches[2] = {sl.pitch[0], sl.plane_count > 1 ? sl.pitch[1] : 0};
		for (uint32_t dw : {64u, 80u}) {
			const uint32_t dh = dw * H / W;
			u_stereo_camera_planes dl;
			REQUIRE(u_stereo_camera_layout(format, dw, dh, &dl));
			std::vector<uint8_t> dst((size_t)dl.size, 0);
			REQUIRE(u_stereo_camera_scale(format, planes, pitches, W, H, dst.data(), &dl, dw, dh));
			const size_t bpp = format == 3 ? 4 : 1;
			for (uint32_t y = 0; y < dh; y++) {
				const uint8_t *row = dst.data() + dl.offset[0] + (size_t)y * dl.pitch[0];
				CHECK(row[(size_t)(dw / 2 - 1) * bpp] <
				      140); // last left column: the ramp's end, never 240
				CHECK(row[(size_t)(dw / 2) * bpp] == 240); // first right column: untouched by the ramp
				CHECK(row[(size_t)(dw - 1) * bpp] == 240);
				CHECK(row[0] < 8);
			}
			if (format == 2) {
				const uint8_t *uv = dst.data() + dl.offset[1];
				CHECK(uv[dw / 2 - 2] == 100);
				CHECK(uv[dw / 2 - 1] == 100);
				CHECK(uv[dw / 2] == 200);
			}
		}
	}
	// Bad arguments.
	u_stereo_camera_planes dl;
	REQUIRE(u_stereo_camera_layout(1, 64, 24, &dl));
	std::vector<uint8_t> dst((size_t)dl.size);
	const uint8_t *none[2] = {nullptr, nullptr};
	const uint32_t p0[2] = {0, 0};
	CHECK_FALSE(u_stereo_camera_scale(1, none, p0, 128, 48, dst.data(), &dl, 64, 24));
	CHECK_FALSE(u_stereo_camera_scale(9, none, p0, 128, 48, dst.data(), &dl, 64, 24));

	// Intrinsics rescale, pixel-centre aware: a (w-1)/2 centre stays the centre.
	double k[4];
	u_stereo_camera_scale_intrinsics(200.0, 200.0, 159.5, 119.5, 320, 240, 1280, 960, k);
	CHECK(k[0] == Catch::Approx(800.0));
	CHECK(k[2] == Catch::Approx(639.5));
	CHECK(k[3] == Catch::Approx(479.5));

	// Spec v8 §5.5: a mode of another vertical extent (the tablet: 16:9 default
	// 1280x720 cut from a 4:3 1280x960 sensor) keeps the principal point's offset
	// from the centre, scaled by the width.
	u_stereo_camera_mode_intrinsics(1000.0, 1000.0, 639.5, 359.5 + 7.0, 1280, 720, 1280, 960, k);
	CHECK(k[0] == Catch::Approx(1000.0));
	CHECK(k[3] == Catch::Approx(479.5 + 7.0));
	u_stereo_camera_mode_intrinsics(1000.0, 1000.0, 639.5, 359.5 + 7.0, 1280, 720, 2560, 1920, k);
	CHECK(k[0] == Catch::Approx(2000.0));
	CHECK(k[2] == Catch::Approx(1279.5));
	CHECK(k[3] == Catch::Approx(959.5 + 14.0));
	// Centred rows: never letterbox, never stretch.
	uint32_t y0 = 0, rows = 0;
	REQUIRE(u_stereo_camera_fit_rows(1280, 960, 1280, 720, &y0, &rows));
	CHECK(y0 == 120);
	CHECK(rows == 720);
	REQUIRE(u_stereo_camera_fit_rows(1920, 1440, 1280, 720, &y0, &rows));
	CHECK(y0 == 180);
	CHECK(rows == 1080);
	REQUIRE(u_stereo_camera_fit_rows(640, 480, 640, 480, &y0, &rows));
	CHECK(y0 == 0);
	CHECK(rows == 480);
	CHECK_FALSE(u_stereo_camera_fit_rows(1280, 720, 640, 480, &y0, &rows)); // 16:9 cannot serve 4:3
	CHECK_FALSE(u_stereo_camera_fit_rows(640, 480, 1280, 960, &y0, &rows)); // never upscale
}

TEST_CASE("stereo camera layout", "[stereo_camera]")
{
	u_stereo_camera_planes l;
	REQUIRE(u_stereo_camera_layout(1, 1280, 480, &l));
	CHECK(l.plane_count == 1);
	CHECK(l.pitch[0] == 1280);
	CHECK(l.size == 1280ull * 480);
	REQUIRE(u_stereo_camera_layout(2, 1280, 480, &l));
	CHECK(l.plane_count == 2);
	CHECK(l.offset[1] == 1280ull * 480);
	CHECK(l.size == 1280ull * 480 * 3 / 2);
	REQUIRE(u_stereo_camera_layout(3, 1000, 10, &l));
	CHECK(l.pitch[0] == 4032);                             // 4000 rounded up to 64
	CHECK_FALSE(u_stereo_camera_layout(2, 1281, 480, &l)); // odd NV12
	CHECK_FALSE(u_stereo_camera_layout(9, 64, 64, &l));
}

TEST_CASE("stereo camera format conversion", "[stereo_camera]")
{
	const uint32_t W = 64, H = 8;
	std::vector<uint8_t> gray(W * H);
	for (uint32_t i = 0; i < W * H; i++) {
		gray[i] = (uint8_t)(i * 7);
	}
	const uint8_t *src[2] = {gray.data(), nullptr};
	const uint32_t sp[2] = {W, 0};

	SECTION("gray -> nv12 keeps luma, neutral chroma")
	{
		u_stereo_camera_planes l;
		REQUIRE(u_stereo_camera_layout(2, W, H, &l));
		std::vector<uint8_t> out(l.size);
		REQUIRE(u_stereo_camera_convert(1, src, sp, 2, out.data(), &l, W, H));
		CHECK(std::memcmp(out.data(), gray.data(), W) == 0);
		for (uint64_t i = l.offset[1]; i < l.size; i++) {
			REQUIRE(out[i] == 128);
		}
		// and back to gray
		u_stereo_camera_planes g;
		REQUIRE(u_stereo_camera_layout(1, W, H, &g));
		std::vector<uint8_t> back(g.size);
		const uint8_t *nsrc[2] = {out.data(), out.data() + l.offset[1]};
		REQUIRE(u_stereo_camera_convert(2, nsrc, l.pitch, 1, back.data(), &g, W, H));
		CHECK(std::memcmp(back.data(), gray.data(), W * H) == 0);
	}
	SECTION("gray -> bgra -> gray is lossless")
	{
		u_stereo_camera_planes b;
		REQUIRE(u_stereo_camera_layout(3, W, H, &b));
		std::vector<uint8_t> bgra(b.size);
		REQUIRE(u_stereo_camera_convert(1, src, sp, 3, bgra.data(), &b, W, H));
		CHECK(bgra[3] == 255);
		u_stereo_camera_planes g;
		REQUIRE(u_stereo_camera_layout(1, W, H, &g));
		std::vector<uint8_t> back(g.size);
		const uint8_t *bsrc[2] = {bgra.data(), nullptr};
		REQUIRE(u_stereo_camera_convert(3, bsrc, b.pitch, 1, back.data(), &g, W, H));
		CHECK(std::memcmp(back.data(), gray.data(), W * H) == 0);
	}
	SECTION("bgra -> nv12 -> bgra stays within video-range rounding")
	{
		u_stereo_camera_planes b;
		REQUIRE(u_stereo_camera_layout(3, W, H, &b));
		std::vector<uint8_t> bgra(b.size, 0);
		for (uint32_t y = 0; y < H; y++) {
			for (uint32_t x = 0; x < W; x++) {
				uint8_t *p = &bgra[y * b.pitch[0] + 4 * x];
				p[0] = 60; // uniform colour: chroma subsampling is exact
				p[1] = 120;
				p[2] = 200;
				p[3] = 255;
			}
		}
		u_stereo_camera_planes n;
		REQUIRE(u_stereo_camera_layout(2, W, H, &n));
		std::vector<uint8_t> nv(n.size);
		const uint8_t *bs[2] = {bgra.data(), nullptr};
		REQUIRE(u_stereo_camera_convert(3, bs, b.pitch, 2, nv.data(), &n, W, H));
		std::vector<uint8_t> rt(b.size);
		const uint8_t *ns[2] = {nv.data(), nv.data() + n.offset[1]};
		REQUIRE(u_stereo_camera_convert(2, ns, n.pitch, 3, rt.data(), &b, W, H));
		for (int c = 0; c < 3; c++) {
			int d = (int)rt[c] - (int)bgra[c];
			CHECK(d >= -3);
			CHECK(d <= 3);
		}
	}
	CHECK_FALSE(u_stereo_camera_convert(1, src, sp, 7, gray.data(), nullptr, W, H));
}

TEST_CASE("stereo camera persistent id", "[stereo_camera]")
{
	char a[64], b[64], c[64];
	u_stereo_camera_persistent_id("SERIAL-123", "C:/apps/chrome.exe", a);
	u_stereo_camera_persistent_id("SERIAL-123", "C:/apps/chrome.exe", b);
	u_stereo_camera_persistent_id("SERIAL-123", "C:/apps/other.exe", c);
	CHECK(std::strcmp(a, b) == 0);
	CHECK(std::strcmp(a, c) != 0);
	CHECK(std::strncmp(a, "dxrcam-", 7) == 0);
	CHECK(std::strlen(a) == 7 + 32);
	CHECK(std::strstr(a, "SERIAL") == nullptr);
}

TEST_CASE("sim_display fake scene has the disparities it was built with", "[stereo_camera]")
{
	sim_stereo_camera_scene s;
	// 640 px per eye, 68 deg HFOV, 50 mm, 2.0 m / 0.6 m — the fake's defaults.
	const double fx = 320.0 / std::tan(34.0 * 3.14159265358979323846 / 180.0);
	sim_stereo_camera_scene_init(&s, 640, 480, fx, 50.0, 2.0, 0.6);
	CHECK(s.bg_disparity == 12);
	CHECK(s.bar_disparity == 40);

	const uint32_t pitch = 1280;
	std::vector<uint8_t> f1(pitch * 480), f2(pitch * 480);
	sim_stereo_camera_render_gray(&s, 1, f1.data(), pitch);
	sim_stereo_camera_render_gray(&s, 2, f2.data(), pitch);
	CHECK(std::memcmp(f1.data(), f2.data(), f1.size()) != 0); // the counter moved

	float d = 0.0f;
	// Inside the bar (left-eye coordinates).
	REQUIRE(u_stereo_camera_estimate_disparity(f1.data(), pitch, 640, 480, 272, 200, 64, 64, 64, &d));
	CHECK(d == Catch::Approx(40.0f).margin(0.5f));
	// Background, right of the bar, below the counter.
	REQUIRE(u_stereo_camera_estimate_disparity(f1.data(), pitch, 640, 480, 480, 300, 64, 64, 64, &d));
	CHECK(d == Catch::Approx(12.0f).margin(0.5f));
	// Out-of-range region is refused.
	CHECK_FALSE(u_stereo_camera_estimate_disparity(f1.data(), pitch, 640, 480, 600, 0, 64, 64, 64, &d));
}

TEST_CASE("plug-in iface: camera slots are appended after lift and platform-state (ADR-020)", "[stereo_camera]")
{
	// ADR-020 append-only: the camera block comes AFTER every slot that was on
	// main before it — lift's factory (ADR-042) and then the platform-state
	// probe (ADR-045), which is the last pre-camera member. Pin both so a
	// reorder (or a slot squeezed in between) fails here, not on a vendor box.
	static_assert(sizeof(((xrt_plugin_iface *)0)->get_platform_state) == sizeof(void *), "one slot");
	static_assert(sizeof(((xrt_plugin_iface *)0)->create_dp_d3d11_lift) == sizeof(void *), "one slot");
	const size_t lift_end =
	    offsetof(xrt_plugin_iface, create_dp_d3d11_lift) + sizeof(((xrt_plugin_iface *)0)->create_dp_d3d11_lift);
	const size_t platform_state_end =
	    offsetof(xrt_plugin_iface, get_platform_state) + sizeof(((xrt_plugin_iface *)0)->get_platform_state);
	// lift sits right after the #1243 vk fingerprint, platform-state right
	// after lift, and the camera block right after platform-state.
	CHECK(offsetof(xrt_plugin_iface, create_dp_d3d11_lift) ==
	      offsetof(xrt_plugin_iface, vk_bundle_fn_table_offset) + sizeof(uint32_t));
	CHECK(offsetof(xrt_plugin_iface, get_platform_state) == lift_end);
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_enumerate) == platform_state_end);
	// Multi-screen M1 appended get_display_info_for_monitor right after the
	// camera block, M2 create_dp_vk_for_screen right after that, and M6
	// (Windows) create_dp_d3d11_for_screen right after that, the macOS
	// segments create_dp_metal_for_screen right after that, then M6 D3D12
	// create_dp_d3d12_for_screen right after that, then the ADR-051 dashboard
	// get_screen_status right after that, then M6 OpenGL
	// create_dp_gl_for_screen right after that, then the ADR-054 N3c
	// describe_settings right after that, then ADR-043 Amendment 5
	// get_claimed_cameras right after that; it now ends the struct.
	CHECK(offsetof(xrt_plugin_iface, get_display_info_for_monitor) ==
	      offsetof(xrt_plugin_iface, stereo_camera_close) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, create_dp_vk_for_screen) ==
	      offsetof(xrt_plugin_iface, get_display_info_for_monitor) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, create_dp_d3d11_for_screen) ==
	      offsetof(xrt_plugin_iface, create_dp_vk_for_screen) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, create_dp_metal_for_screen) ==
	      offsetof(xrt_plugin_iface, create_dp_d3d11_for_screen) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, create_dp_d3d12_for_screen) ==
	      offsetof(xrt_plugin_iface, create_dp_metal_for_screen) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, get_screen_status) ==
	      offsetof(xrt_plugin_iface, create_dp_d3d12_for_screen) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, create_dp_gl_for_screen) ==
	      offsetof(xrt_plugin_iface, get_screen_status) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, describe_settings) ==
	      offsetof(xrt_plugin_iface, create_dp_gl_for_screen) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, get_claimed_cameras) ==
	      offsetof(xrt_plugin_iface, describe_settings) + sizeof(void *));
	// ADR-054 N6 Part 2 appended get_viewer_policy after it.
	CHECK(offsetof(xrt_plugin_iface, get_viewer_policy) ==
	      offsetof(xrt_plugin_iface, get_claimed_cameras) + sizeof(void *));
	// ADR-054 N5 appended get_license_state then activate (the new last slots).
	CHECK(offsetof(xrt_plugin_iface, get_license_state) ==
	      offsetof(xrt_plugin_iface, get_viewer_policy) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, activate) == offsetof(xrt_plugin_iface, get_license_state) + sizeof(void *));
	// ADR-054 Amendment 3 appended get_setting_status after activate (the new last slot).
	CHECK(offsetof(xrt_plugin_iface, get_setting_status) == offsetof(xrt_plugin_iface, activate) + sizeof(void *));
	// ADR-047 Amendment 10 appended get_rendering_modes_for_monitor after it.
	CHECK(offsetof(xrt_plugin_iface, get_rendering_modes_for_monitor) ==
	      offsetof(xrt_plugin_iface, get_setting_status) + sizeof(void *));
	// XR_DXR_stereo_camera v8 (§9b) appended its eight slots after get_rendering_modes_for_monitor, in this order;
	// stereo_camera_release_still is the last of them.
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_enumerate_modes) ==
	      offsetof(xrt_plugin_iface, get_rendering_modes_for_monitor) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_set_mode) ==
	      offsetof(xrt_plugin_iface, stereo_camera_enumerate_modes) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_get_control_caps) ==
	      offsetof(xrt_plugin_iface, stereo_camera_set_mode) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_set_controls) ==
	      offsetof(xrt_plugin_iface, stereo_camera_get_control_caps) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_get_capture_result) ==
	      offsetof(xrt_plugin_iface, stereo_camera_set_controls) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_request_still) ==
	      offsetof(xrt_plugin_iface, stereo_camera_get_capture_result) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_poll_still) ==
	      offsetof(xrt_plugin_iface, stereo_camera_request_still) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_release_still) ==
	      offsetof(xrt_plugin_iface, stereo_camera_poll_still) + sizeof(void *));
	// The calibration generation slot follows the v8 set.
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_get_calibration_generation) ==
	      offsetof(xrt_plugin_iface, stereo_camera_release_still) + sizeof(void *));
	// v9 GPU frames (spec §9c): four slots after it, in this order; release_gpu_frame is the new last slot.
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_get_gpu_caps) ==
	      offsetof(xrt_plugin_iface, stereo_camera_get_calibration_generation) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_set_delivery) ==
	      offsetof(xrt_plugin_iface, stereo_camera_get_gpu_caps) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_take_gpu_frame) ==
	      offsetof(xrt_plugin_iface, stereo_camera_set_delivery) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_release_gpu_frame) ==
	      offsetof(xrt_plugin_iface, stereo_camera_take_gpu_frame) + sizeof(void *));
	// Per-frame motion (inter-eye capture gap + rotation): one slot after the v9 set, the new last slot.
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_get_frame_motion) ==
	      offsetof(xrt_plugin_iface, stereo_camera_release_gpu_frame) + sizeof(void *));
	CHECK(offsetof(xrt_plugin_iface, stereo_camera_get_frame_motion) + sizeof(void *) == sizeof(xrt_plugin_iface));
	{
		// A plug-in built against the v9 set (struct_size ends at release_gpu_frame) has no motion slot.
		xrt_plugin_iface older{};
		older.stereo_camera_get_frame_motion = [](xrt_plugin_stereo_camera *,
		                                          xrt_plugin_stereo_camera_frame_motion *) -> xrt_result_t {
			return XRT_SUCCESS;
		};
		older.struct_size =
		    (uint32_t)(offsetof(xrt_plugin_iface, stereo_camera_release_gpu_frame) + sizeof(void *));
		CHECK_FALSE(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_get_frame_motion));
		older.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
		CHECK(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_get_frame_motion));
	}
	// The motion struct: fixed-width members, one layout on every target.
	CHECK(sizeof(xrt_plugin_stereo_camera_frame_motion) == 48);
	CHECK(offsetof(xrt_plugin_stereo_camera_frame_motion, gap_ns) == 8);
	CHECK(offsetof(xrt_plugin_stereo_camera_frame_motion, gap_sigma_ns) == 16);
	CHECK(offsetof(xrt_plugin_stereo_camera_frame_motion, late_eye) == 24);
	CHECK(offsetof(xrt_plugin_stereo_camera_frame_motion, late_eye_rotation) == 28);
	{
		// A plug-in built against the v8 set alone (struct_size ends at release_still) has no generation slot.
		xrt_plugin_iface older{};
		older.stereo_camera_get_calibration_generation = [](xrt_plugin_instance *, uint32_t) -> uint32_t {
			return 1;
		};
		older.struct_size =
		    (uint32_t)(offsetof(xrt_plugin_iface, stereo_camera_release_still) + sizeof(void *));
		CHECK_FALSE(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_get_calibration_generation));
		older.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
		CHECK(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_get_calibration_generation));
	}
	{
		// A plug-in built before v8 (struct_size ends at get_rendering_modes_for_monitor) has none of them.
		xrt_plugin_iface older{};
		older.stereo_camera_set_mode = [](xrt_plugin_stereo_camera *, uint32_t) -> xrt_result_t {
			return XRT_SUCCESS;
		};
		older.struct_size =
		    (uint32_t)(offsetof(xrt_plugin_iface, get_rendering_modes_for_monitor) + sizeof(void *));
		CHECK_FALSE(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_set_mode));
		older.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
		CHECK(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_set_mode));
		CHECK_FALSE(XRT_PLUGIN_IFACE_SLOT_PRESENT(&older, stereo_camera_poll_still));
	}
	{
		// An older plug-in (struct_size ends before the slot) declares nothing.
		xrt_plugin_iface older{};
		older.get_claimed_cameras = [](xrt_plugin_instance *, uint32_t,
		                               char (*)[XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX]) -> uint32_t { return 1; };
		older.struct_size = (uint32_t)offsetof(xrt_plugin_iface, get_claimed_cameras);
		CHECK_FALSE(xrt_plugin_iface_has_claimed_cameras(&older));
		older.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
		CHECK(xrt_plugin_iface_has_claimed_cameras(&older));
		CHECK_FALSE(xrt_plugin_iface_has_claimed_cameras(nullptr));
	}

	xrt_plugin_iface iface{};
	iface.struct_size = (uint32_t)offsetof(xrt_plugin_iface, stereo_camera_enumerate);
	CHECK_FALSE(xrt_plugin_iface_has_stereo_camera(&iface)); // an older plug-in
	CHECK_FALSE(xrt_plugin_iface_has_stereo_camera(nullptr));
}

static xrt_result_t
fake_get_screen_status(xrt_plugin_instance *, uint64_t, xrt_plugin_screen_status *)
{
	return XRT_SUCCESS;
}

static xrt_result_t
fake_create_dp_gl_for_screen(xrt_plugin_instance *, void *, const xrt_screen_binding *, xrt_display_processor_gl **)
{
	return XRT_SUCCESS;
}

TEST_CASE("plug-in iface: v9 GPU-frame slots come as a set, struct_size-gated (spec §9c)", "[stereo_camera]")
{
#ifndef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES
#error "XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES must be defined with the v9 slots"
#endif
	// The frame descriptor and the caps are ABI: fixed-width members, one layout on every 64-bit target.
	if (sizeof(void *) == 8) {
		CHECK(sizeof(xrt_plugin_stereo_camera_gpu_caps) == 16);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_caps, max_frames_out) == 8);
		CHECK(sizeof(xrt_plugin_stereo_camera_gpu_frame) == 112);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, flags) == 4);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, buffer) == 8);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, buffer_id) == 24);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, buffer_set) == 40);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, eye_rect) == 48);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, eye_rotation) == 80);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, acquire_fence) == 84);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, ycbcr_model) == 92);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, ycbcr_range) == 96);
		CHECK(offsetof(xrt_plugin_stereo_camera_gpu_frame, token) == 104);
	}
	// The values the runtime forwards unchanged equal the public enums.
	CHECK((uint32_t)XRT_PLUGIN_STEREO_CAMERA_DELIVERY_CPU == 0u);
	CHECK((uint32_t)XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU == 1u);
	CHECK((uint32_t)XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR != (uint32_t)XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8);
	CHECK((uint32_t)XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR != (uint32_t)XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12);
	CHECK((uint32_t)XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR != (uint32_t)XRT_PLUGIN_STEREO_CAMERA_FORMAT_BGRA8);

	xrt_plugin_iface iface{};
	iface.stereo_camera_get_gpu_caps = [](xrt_plugin_instance *, uint32_t,
	                                      xrt_plugin_stereo_camera_gpu_caps *) -> xrt_result_t {
		return XRT_SUCCESS;
	};
	iface.stereo_camera_set_delivery = [](xrt_plugin_stereo_camera *, uint32_t, uint32_t) -> xrt_result_t {
		return XRT_SUCCESS;
	};
	iface.stereo_camera_take_gpu_frame = [](xrt_plugin_stereo_camera *,
	                                        xrt_plugin_stereo_camera_gpu_frame *) -> xrt_result_t {
		return XRT_SUCCESS;
	};
	iface.stereo_camera_release_gpu_frame = [](xrt_plugin_stereo_camera *, uint64_t) {};
	iface.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
	CHECK(xrt_plugin_iface_has_stereo_camera_gpu_frames(&iface));

	// A plug-in built before v9 (struct_size ends at the calibration generation slot) has none of them.
	iface.struct_size =
	    (uint32_t)(offsetof(xrt_plugin_iface, stereo_camera_get_calibration_generation) + sizeof(void *));
	CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(&iface));
	// A struct_size that stops one slot short of the set is not the set.
	iface.struct_size = (uint32_t)offsetof(xrt_plugin_iface, stereo_camera_release_gpu_frame);
	CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(&iface));
	// Each slot is required.
	iface.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
	{
		xrt_plugin_iface c = iface;
		c.stereo_camera_get_gpu_caps = nullptr;
		CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(&c));
	}
	{
		xrt_plugin_iface c = iface;
		c.stereo_camera_set_delivery = nullptr;
		CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(&c));
	}
	{
		xrt_plugin_iface c = iface;
		c.stereo_camera_take_gpu_frame = nullptr;
		CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(&c));
	}
	{
		xrt_plugin_iface c = iface;
		c.stereo_camera_release_gpu_frame = nullptr;
		CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(&c));
	}
	CHECK_FALSE(xrt_plugin_iface_has_stereo_camera_gpu_frames(nullptr));
}

TEST_CASE("plug-in iface: create_dp_gl_for_screen is struct_size-gated (multi-screen M6, GL)", "[stereo_camera]")
{
	xrt_plugin_iface iface{};
	iface.create_dp_gl_for_screen = fake_create_dp_gl_for_screen;
	// A plug-in built before the slot: its struct ends at get_screen_status.
	iface.struct_size = (uint32_t)offsetof(xrt_plugin_iface, create_dp_gl_for_screen);
	CHECK_FALSE(xrt_plugin_iface_has_create_dp_gl_for_screen(&iface));
	iface.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
	CHECK(xrt_plugin_iface_has_create_dp_gl_for_screen(&iface));
	iface.create_dp_gl_for_screen = nullptr; // full size, slot left NULL = flat 2D on other screens
	CHECK_FALSE(xrt_plugin_iface_has_create_dp_gl_for_screen(&iface));
	CHECK_FALSE(xrt_plugin_iface_has_create_dp_gl_for_screen(nullptr));
}

static int g_gl_origin_calls = 0;
static int32_t g_gl_origin_x = 0, g_gl_origin_y = 0;

static void
fake_gl_set_present_origin(xrt_display_processor_gl *, int32_t x, int32_t y)
{
	g_gl_origin_calls++;
	g_gl_origin_x = x;
	g_gl_origin_y = y;
}

TEST_CASE("GL DP: set_present_origin is the appended last slot, struct_size-gated (multi-screen M6)", "[stereo_camera]")
{
	// Appended after get_background_preview (ADR-020); it ended the vtable
	// until N6 Part 1 (#2144) appended get_eye_positions_at after it, then
	// #2405 snap_window_rect after that.
	STATIC_REQUIRE(offsetof(xrt_display_processor_gl, set_present_origin) ==
	               offsetof(xrt_display_processor_gl, get_background_preview) + sizeof(void *));
	STATIC_REQUIRE(offsetof(xrt_display_processor_gl, get_eye_positions_at) ==
	               offsetof(xrt_display_processor_gl, set_present_origin) + sizeof(void *));
	STATIC_REQUIRE(offsetof(xrt_display_processor_gl, get_eye_positions_at) + sizeof(void *) ==
	               offsetof(xrt_display_processor_gl, snap_window_rect));
	// ADR-047 Amendment 10 appended set_output_entry after it (the new last slot).
	STATIC_REQUIRE(offsetof(xrt_display_processor_gl, snap_window_rect) + sizeof(void *) ==
	               offsetof(xrt_display_processor_gl, set_output_entry));
	STATIC_REQUIRE(offsetof(xrt_display_processor_gl, set_output_entry) + sizeof(void *) ==
	               sizeof(xrt_display_processor_gl));

	xrt_display_processor_gl dp{};
	dp.set_present_origin = fake_gl_set_present_origin;
	g_gl_origin_calls = 0;
	// A DP built against an older header: the helper must not read the slot.
	dp.struct_size = (uint32_t)offsetof(xrt_display_processor_gl, set_present_origin);
	xrt_display_processor_gl_set_present_origin(&dp, 10, 20);
	CHECK(g_gl_origin_calls == 0);
	dp.struct_size = (uint32_t)sizeof(xrt_display_processor_gl);
	xrt_display_processor_gl_set_present_origin(&dp, -1920, 40);
	CHECK(g_gl_origin_calls == 1);
	CHECK(g_gl_origin_x == -1920);
	CHECK(g_gl_origin_y == 40);
	// No scanout caps answered: the conservative reading, "needs 1:1".
	CHECK_FALSE(xrt_display_processor_gl_tolerates_resample(&dp));
}

TEST_CASE("plug-in iface: get_screen_status is struct_size-gated (ADR-051 D2)", "[stereo_camera]")
{
	xrt_plugin_iface iface{};
	iface.get_screen_status = fake_get_screen_status;
	// A plug-in built before the slot: its struct ends at create_dp_d3d12_for_screen.
	iface.struct_size = (uint32_t)offsetof(xrt_plugin_iface, get_screen_status);
	CHECK_FALSE(xrt_plugin_iface_has_get_screen_status(&iface));
	iface.struct_size = (uint32_t)sizeof(xrt_plugin_iface);
	CHECK(xrt_plugin_iface_has_get_screen_status(&iface));
	iface.get_screen_status = nullptr; // full size, slot left NULL = no vendor status
	CHECK_FALSE(xrt_plugin_iface_has_get_screen_status(&iface));
	CHECK_FALSE(xrt_plugin_iface_has_get_screen_status(nullptr));
	// The status cell's own size is ABI the vendor builds against.
	STATIC_REQUIRE(sizeof(xrt_plugin_screen_status) == 1288);
	STATIC_REQUIRE(offsetof(xrt_plugin_screen_status, warnings) == 96);
	STATIC_REQUIRE(sizeof(xrt_plugin_screen_warning) == 129);
}

TEST_CASE("stereo camera value types agree with the plug-in encodings", "[stereo_camera]")
{
	STATIC_REQUIRE((int)XRT_STEREO_CAMERA_FORMAT_GRAY8 == (int)XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8);
	STATIC_REQUIRE((int)XRT_STEREO_CAMERA_FORMAT_NV12 == (int)XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12);
	STATIC_REQUIRE((int)XRT_STEREO_CAMERA_FORMAT_BGRA8 == (int)XRT_PLUGIN_STEREO_CAMERA_FORMAT_BGRA8);
	STATIC_REQUIRE(XRT_STEREO_CAMERA_RING_SLOTS == U_STEREO_CAMERA_RING_SLOTS);
}
