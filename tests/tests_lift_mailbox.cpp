// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_lift (ADR-042): the per-stream mailbox / output-ring state
 *         machine the D3D11 service's lift thread runs on.
 *
 * What must hold, because the weave and IPC threads are built on it:
 *
 *  - the PRODUCER never waits: with one frame converting there is always a
 *    writable input slot;
 *  - LATEST WINS: a pending frame superseded before the worker takes it is
 *    dropped and counted, never queued behind the newer one;
 *  - frame ids are per-stream, monotonic from 1, and an aborted snapshot
 *    consumes none;
 *  - the worker never writes the LATEST result nor a PINNED slot (a consumer is
 *    mid-copy), and waits (begin_output false) rather than breaking that;
 *  - a "newer-than" acquire returns each result at most once; the weave's
 *    plain pin always sees the latest;
 *  - sourceTime is echoed verbatim and latency is submit → publish.
 */

#include "catch_amalgamated.hpp"

#include "util/u_lift_mailbox.h"

#include "sim_conv_fake_ply.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {

//! Submit one frame end to end on the producer side; returns its frame id.
uint64_t
submit(u_lift_mailbox &mb, int64_t source_time, uint64_t now_ns)
{
	int32_t slot = -1;
	REQUIRE(u_lift_mailbox_begin_submit(&mb, &slot));
	return u_lift_mailbox_commit_submit(&mb, slot, source_time, now_ns, 640, 360);
}

//! Worker: convert whatever is pending into an output slot at @p done_ns.
bool
convert(u_lift_mailbox &mb, uint64_t start_ns, uint64_t done_ns, u_lift_frame_meta *out = nullptr)
{
	int32_t in = -1;
	u_lift_frame_meta meta = {};
	if (!u_lift_mailbox_take_pending(&mb, start_ns, &in, &meta)) {
		return false;
	}
	int32_t o = -1;
	REQUIRE(u_lift_mailbox_begin_output(&mb, &o));
	u_lift_mailbox_finish_input(&mb, in);
	u_lift_mailbox_publish_output(&mb, o, &meta, done_ns);
	if (out != nullptr) {
		*out = meta;
	}
	return true;
}

} // namespace

TEST_CASE("lift mailbox: frame ids start at 1 and are monotonic", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	CHECK_FALSE(u_lift_mailbox_has_pending(&mb));
	CHECK_FALSE(u_lift_mailbox_has_result(&mb));
	CHECK(submit(mb, 100, 1000) == 1);
	CHECK(submit(mb, 200, 2000) == 2);
	CHECK(submit(mb, 300, 3000) == 3);
	CHECK(mb.submitted == 3);
}

TEST_CASE("lift mailbox: latest wins — an unconverted frame is dropped, not queued", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	submit(mb, 10, 1000);
	submit(mb, 20, 2000);
	submit(mb, 30, 3000);
	CHECK(mb.dropped == 2);

	int32_t in = -1;
	u_lift_frame_meta meta = {};
	REQUIRE(u_lift_mailbox_take_pending(&mb, 3500, &in, &meta));
	CHECK(meta.frame_id == 3);
	CHECK(meta.source_time == 30);
	CHECK(meta.convert_start_ns == 3500);
	// Nothing older is left behind.
	CHECK_FALSE(u_lift_mailbox_has_pending(&mb));
}

TEST_CASE("lift mailbox: the producer never blocks while a frame converts", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	submit(mb, 1, 100);
	int32_t in = -1;
	REQUIRE(u_lift_mailbox_take_pending(&mb, 150, &in, nullptr));

	// Many submits while one frame is converting: each one gets a slot, the
	// converting slot is never handed out, and only the newest stays pending.
	for (int i = 0; i < 10; i++) {
		int32_t s = -1;
		REQUIRE(u_lift_mailbox_begin_submit(&mb, &s));
		CHECK(s != in);
		u_lift_mailbox_commit_submit(&mb, s, 2 + i, 200 + i, 1, 1);
	}
	CHECK(mb.dropped == 9);
	u_lift_mailbox_finish_input(&mb, in);

	u_lift_frame_meta meta = {};
	REQUIRE(u_lift_mailbox_take_pending(&mb, 500, &in, &meta));
	CHECK(meta.frame_id == 11);
	CHECK(meta.source_time == 11);
}

TEST_CASE("lift mailbox: an aborted snapshot consumes no frame id", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	int32_t s = -1;
	REQUIRE(u_lift_mailbox_begin_submit(&mb, &s));
	u_lift_mailbox_abort_submit(&mb, s);
	CHECK_FALSE(u_lift_mailbox_has_pending(&mb));
	CHECK(submit(mb, 5, 50) == 1);
}

TEST_CASE("lift mailbox: overwriting the pending slot counts one drop", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	submit(mb, 1, 10); // pending in one slot
	int32_t conv = -1;
	REQUIRE(u_lift_mailbox_take_pending(&mb, 11, &conv, nullptr)); // converting
	submit(mb, 2, 20);                                             // pending in the other
	CHECK(mb.dropped == 0);

	// Both slots are busy (converting + pending): the next begin must take the
	// PENDING one, counting its frame as dropped.
	int32_t s = -1;
	REQUIRE(u_lift_mailbox_begin_submit(&mb, &s));
	CHECK(s != conv);
	CHECK(mb.dropped == 1);
	CHECK(u_lift_mailbox_commit_submit(&mb, s, 3, 30, 1, 1) == 3);
}

TEST_CASE("lift mailbox: results, newer-than acquire, sourceTime echo, latency", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	int32_t slot = -1;
	CHECK_FALSE(u_lift_mailbox_pin_latest(&mb, true, &slot, nullptr));
	CHECK_FALSE(u_lift_mailbox_pin_latest(&mb, false, &slot, nullptr));

	submit(mb, 777, 1000);
	REQUIRE(convert(mb, 1100, 1000 + 25));

	u_lift_frame_meta m = {};
	REQUIRE(u_lift_mailbox_pin_latest(&mb, true, &slot, &m));
	CHECK(m.frame_id == 1);
	CHECK(m.source_time == 777);
	CHECK(m.done_ns - m.submit_ns == 25);
	CHECK(mb.lat_last_ns == 25);
	u_lift_mailbox_unpin(&mb, slot);

	// Same result again: a newer-than acquire says NOT READY...
	CHECK_FALSE(u_lift_mailbox_pin_latest(&mb, true, &slot, nullptr));
	// ...the weave's plain pin still gets it.
	REQUIRE(u_lift_mailbox_pin_latest(&mb, false, &slot, &m));
	CHECK(m.frame_id == 1);
	u_lift_mailbox_unpin(&mb, slot);

	submit(mb, 888, 2000);
	REQUIRE(convert(mb, 2010, 2000 + 45));
	REQUIRE(u_lift_mailbox_pin_latest(&mb, true, &slot, &m));
	CHECK(m.frame_id == 2);
	CHECK(m.source_time == 888);
	u_lift_mailbox_unpin(&mb, slot);

	CHECK(mb.converted == 2);
	CHECK(mb.lat_min_ns == 25);
	CHECK(mb.lat_max_ns == 45);
	CHECK(mb.lat_ema_ns > 25);
	CHECK(mb.lat_ema_ns < 45);
}

TEST_CASE("lift mailbox: the worker never overwrites the latest or a pinned slot", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);

	submit(mb, 1, 10);
	REQUIRE(convert(mb, 11, 12)); // result A = latest
	int32_t a = mb.latest;

	// A consumer pins A (the weave is copying it).
	int32_t pinned = -1;
	REQUIRE(u_lift_mailbox_pin_latest(&mb, false, &pinned, nullptr));
	CHECK(pinned == a);

	static_assert(U_LIFT_RING_SIZE == 3, "this test walks a three-slot ring");

	// Worker publishes B into a free slot — allowed.
	submit(mb, 2, 20);
	REQUIRE(convert(mb, 21, 22));
	int32_t b = mb.latest;
	CHECK(b != a);

	// The weave still holds A when the next result is ready (the case that cost
	// ~13 ms a frame with two slots): the third slot takes it, no wait.
	submit(mb, 3, 30);
	REQUIRE(convert(mb, 31, 32));
	int32_t c = mb.latest;
	CHECK(c != a);
	CHECK(c != b);

	// A consumer pins C too: the latest (C) and A are off limits, B is writable.
	int32_t pinned_c = -1;
	REQUIRE(u_lift_mailbox_pin_latest(&mb, false, &pinned_c, nullptr));
	CHECK(pinned_c == c);
	int32_t o = -1;
	REQUIRE(u_lift_mailbox_begin_output(&mb, &o));
	CHECK(o == b);
	u_lift_mailbox_abort_output(&mb, o);

	// Every non-latest slot pinned → must wait.
	int32_t pinned_b = -1;
	submit(mb, 4, 40);
	REQUIRE(convert(mb, 41, 42)); // into B: B latest, A and C pinned
	REQUIRE(u_lift_mailbox_pin_latest(&mb, false, &pinned_b, nullptr));
	CHECK(pinned_b == b);
	CHECK_FALSE(u_lift_mailbox_begin_output(&mb, &o));

	// Unpin A → A becomes writable, the latest (B) stays untouched.
	u_lift_mailbox_unpin(&mb, pinned);
	REQUIRE(u_lift_mailbox_begin_output(&mb, &o));
	CHECK(o == a);
	// ...and while A is being written, a consumer still reads B.
	int32_t r = -1;
	u_lift_frame_meta m = {};
	REQUIRE(u_lift_mailbox_pin_latest(&mb, false, &r, &m));
	CHECK(r == b);
	CHECK(m.frame_id == 4);
	u_lift_mailbox_unpin(&mb, r);
	u_lift_mailbox_unpin(&mb, pinned_b);
	u_lift_mailbox_unpin(&mb, pinned_c);
}

TEST_CASE("lift mailbox: an abandoned conversion leaves the previous result in place", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	submit(mb, 1, 10);
	REQUIRE(convert(mb, 11, 12));
	int32_t first = mb.latest;

	submit(mb, 2, 20);
	int32_t in = -1;
	REQUIRE(u_lift_mailbox_take_pending(&mb, 21, &in, nullptr));
	int32_t o = -1;
	REQUIRE(u_lift_mailbox_begin_output(&mb, &o));
	u_lift_mailbox_finish_input(&mb, in);
	u_lift_mailbox_abort_output(&mb, o);

	CHECK(mb.failed == 1);
	CHECK(mb.latest == first);
	CHECK(u_lift_mailbox_has_result(&mb));
	int32_t r = -1;
	u_lift_frame_meta m = {};
	REQUIRE(u_lift_mailbox_pin_latest(&mb, false, &r, &m));
	CHECK(m.frame_id == 1);
	u_lift_mailbox_unpin(&mb, r);
}

TEST_CASE("lift mailbox: out-of-range slots from the wire are inert", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	CHECK(u_lift_mailbox_commit_submit(&mb, 7, 0, 0, 1, 1) == 0);
	CHECK(u_lift_mailbox_commit_submit(&mb, -1, 0, 0, 1, 1) == 0);
	u_lift_mailbox_abort_submit(&mb, 99);
	u_lift_mailbox_finish_input(&mb, -3);
	u_lift_mailbox_unpin(&mb, 5);
	u_lift_frame_meta meta = {};
	u_lift_mailbox_publish_output(&mb, 9, &meta, 0);
	u_lift_mailbox_abort_output(&mb, 9);
	CHECK(mb.submitted == 0);
	CHECK(mb.latest == -1);
	// Committing a slot that was never begun is refused too.
	CHECK(u_lift_mailbox_commit_submit(&mb, 0, 0, 0, 1, 1) == 0);
}

/*
 *
 * Cross-stream scheduling (XrLiftPriorityDXR).
 *
 */

namespace {

std::vector<uint64_t>
plan(u_lift_sched &s, const std::vector<u_lift_sched_entry> &e)
{
	uint64_t out[32] = {};
	uint32_t n = u_lift_sched_plan(&s, e.data(), (uint32_t)e.size(), out, 32);
	return std::vector<uint64_t>(out, out + n);
}

} // namespace

TEST_CASE("lift sched: HIGH every round, NORMAL round-robin one per round", "[lift][sched]")
{
	u_lift_sched s;
	u_lift_sched_init(&s);
	// A call: the active speaker HIGH, three other tiles NORMAL.
	std::vector<u_lift_sched_entry> e = {
	    {1, U_LIFT_PRIORITY_NORMAL, true},
	    {2, U_LIFT_PRIORITY_HIGH, true},
	    {3, U_LIFT_PRIORITY_NORMAL, true},
	    {4, U_LIFT_PRIORITY_NORMAL, true},
	};
	CHECK(plan(s, e) == std::vector<uint64_t>{2, 1});
	CHECK(plan(s, e) == std::vector<uint64_t>{2, 3});
	CHECK(plan(s, e) == std::vector<uint64_t>{2, 4});
	CHECK(plan(s, e) == std::vector<uint64_t>{2, 1}); // wraps
}

TEST_CASE("lift sched: only streams with a new frame are planned", "[lift][sched]")
{
	u_lift_sched s;
	u_lift_sched_init(&s);
	std::vector<u_lift_sched_entry> e = {
	    {1, U_LIFT_PRIORITY_HIGH, false},
	    {2, U_LIFT_PRIORITY_NORMAL, false},
	    {3, U_LIFT_PRIORITY_NORMAL, true},
	};
	CHECK(plan(s, e) == std::vector<uint64_t>{3});
	e[2].pending = false;
	CHECK(plan(s, e).empty());
	CHECK(s.round == 1); // an idle service does not advance rounds
}

TEST_CASE("lift sched: LOW every 4th round, PAUSED never", "[lift][sched]")
{
	u_lift_sched s;
	u_lift_sched_init(&s);
	std::vector<u_lift_sched_entry> e = {
	    {1, U_LIFT_PRIORITY_NORMAL, true},
	    {2, U_LIFT_PRIORITY_LOW, true},
	    {3, U_LIFT_PRIORITY_PAUSED, true},
	};
	int low_hits = 0;
	for (int r = 0; r < 16; r++) {
		auto p = plan(s, e);
		for (uint64_t id : p) {
			CHECK(id != 3);
			low_hits += id == 2 ? 1 : 0;
		}
		CHECK(std::find(p.begin(), p.end(), 1) != p.end()); // NORMAL every round
	}
	CHECK(low_hits == 16 / U_LIFT_LOW_EVERY_N);

	// Only a PAUSED stream pending: nothing, and no round consumed.
	std::vector<u_lift_sched_entry> paused = {{3, U_LIFT_PRIORITY_PAUSED, true}};
	uint64_t before = s.round;
	CHECK(plan(s, paused).empty());
	CHECK(s.round == before);
}

TEST_CASE("lift mailbox: effective rate from publish intervals", "[lift]")
{
	u_lift_mailbox mb;
	u_lift_mailbox_init(&mb);
	CHECK(u_lift_mailbox_rate_hz(&mb) == 0.0f);
	uint64_t t = 1000;
	for (int i = 0; i < 20; i++) {
		submit(mb, i, t);
		REQUIRE(convert(mb, t + 1, t + 2));
		t += 40 * 1000 * 1000; // 25 Hz
	}
	CHECK(u_lift_mailbox_rate_hz(&mb) == Catch::Approx(25.0f).epsilon(0.01));
}

TEST_CASE("sim fake lift: the splat PLY is a valid two-layer 3DGS binary PLY", "[lift][ply]")
{
	const uint32_t w = 64, h = 48;
	std::vector<uint8_t> rgba(w * h * 4, 0);
	for (uint32_t i = 0; i < w * h; i++) {
		rgba[i * 4 + 0] = 255; // red photo
		rgba[i * 4 + 3] = 255;
	}
	size_t need = sim_fake_ply_write(nullptr, 0, rgba.data(), w, h, w * 4);
	REQUIRE(need > 0);
	std::vector<uint8_t> ply(need);
	CHECK(sim_fake_ply_write(ply.data(), ply.size() - 1, rgba.data(), w, h, w * 4) == need); // too small: nothing
	CHECK(sim_fake_ply_write(ply.data(), ply.size(), rgba.data(), w, h, w * 4) == need);

	std::string text(reinterpret_cast<const char *>(ply.data()), std::min<size_t>(ply.size(), 1024));
	REQUIRE(text.rfind("ply\nformat binary_little_endian 1.0\n", 0) == 0);
	CHECK(text.find("element vertex " + std::to_string(SIM_FAKE_PLY_SPLATS) + "\n") != std::string::npos);
	for (const char *prop : {"property float f_dc_0\n", "property float opacity\n", "property float rot_3\n"}) {
		CHECK(text.find(prop) != std::string::npos);
	}
	size_t hdr_end = text.find("end_header\n");
	REQUIRE(hdr_end != std::string::npos);
	hdr_end += strlen("end_header\n");
	CHECK(ply.size() - hdr_end == (size_t)SIM_FAKE_PLY_SPLATS * SIM_FAKE_PLY_FLOATS_PER_SPLAT * 4);
	CHECK(SIM_FAKE_PLY_SPLATS >= 200); // "a few hundred splats"

	// First splat: front layer (z = 0), red dominant in its SH DC term.
	float f[SIM_FAKE_PLY_FLOATS_PER_SPLAT];
	memcpy(f, ply.data() + hdr_end, sizeof(f));
	CHECK(f[2] == 0.0f);
	CHECK(f[6] > f[7]);
	CHECK(f[6] > f[8]);
	// Last splat: back layer, behind the front one.
	memcpy(f, ply.data() + ply.size() - sizeof(f), sizeof(f));
	CHECK(f[2] > 0.0f);
}

TEST_CASE("lift snapshot cap: long edge capped, aspect kept, dims even", "[lift][cap]")
{
	uint32_t w = 0, h = 0;

	// The measured case: a fullscreen player on an 8K panel.
	CHECK(u_lift_cap_dims(7680, 4319, 1920, &w, &h));
	CHECK(w == 1920);
	CHECK(h == 1080);

	// Portrait: the long edge is the height.
	CHECK(u_lift_cap_dims(2160, 3840, 1920, &w, &h));
	CHECK(w == 1080);
	CHECK(h == 1920);

	// Square, and an odd cap rounds DOWN to even (never exceeds the cap).
	CHECK(u_lift_cap_dims(4000, 4000, 1921, &w, &h));
	CHECK(w == 1920);
	CHECK(h == 1920);

	// Extreme aspect: the short edge never drops below 2.
	CHECK(u_lift_cap_dims(8000, 1, 1920, &w, &h));
	CHECK(w == 1920);
	CHECK(h == 2);

	// Already fits, exactly at the cap, and cap 0: unchanged, not "capped".
	CHECK_FALSE(u_lift_cap_dims(1280, 721, 1920, &w, &h));
	CHECK(w == 1280);
	CHECK(h == 721);
	CHECK_FALSE(u_lift_cap_dims(1920, 1080, 1920, &w, &h));
	CHECK(w == 1920);
	CHECK(h == 1080);
	CHECK_FALSE(u_lift_cap_dims(7680, 4319, 0, &w, &h));
	CHECK(w == 7680);
	CHECK(h == 4319);

	// Every result is even and inside the cap, aspect within one even step.
	for (uint32_t sw = 1921; sw < 8000; sw += 377) {
		for (uint32_t sh = 3; sh < 5000; sh += 211) {
			REQUIRE(u_lift_cap_dims(sw, sh, 1920, &w, &h) == ((sw > sh ? sw : sh) > 1920));
			if ((sw > sh ? sw : sh) <= 1920) {
				continue;
			}
			CHECK(w % 2 == 0);
			CHECK(h % 2 == 0);
			CHECK((w > h ? w : h) == 1920);
			const double want = (double)(sw < sh ? sw : sh) * 1920.0 / (double)(sw > sh ? sw : sh);
			const double got = (double)(w < h ? w : h);
			CHECK(((got - want <= 1.0 && want - got <= 1.0) || got == 2.0));
		}
	}
}

TEST_CASE("lift snapshot cap: DXR_LIFT_MAX_INPUT_EDGE parsing", "[lift][cap]")
{
	CHECK(u_lift_max_input_edge_parse(nullptr) == U_LIFT_MAX_INPUT_EDGE_DEFAULT);
	CHECK(u_lift_max_input_edge_parse("") == U_LIFT_MAX_INPUT_EDGE_DEFAULT);
	CHECK(u_lift_max_input_edge_parse("abc") == U_LIFT_MAX_INPUT_EDGE_DEFAULT);
	CHECK(u_lift_max_input_edge_parse("-5") == U_LIFT_MAX_INPUT_EDGE_DEFAULT);
	CHECK(u_lift_max_input_edge_parse("0") == 0);
	CHECK(u_lift_max_input_edge_parse("1") == U_LIFT_MAX_INPUT_EDGE_MIN);
	CHECK(u_lift_max_input_edge_parse("255") == U_LIFT_MAX_INPUT_EDGE_MIN);
	CHECK(u_lift_max_input_edge_parse("256") == 256);
	CHECK(u_lift_max_input_edge_parse("3840") == 3840);
	CHECK(u_lift_max_input_edge_parse("99999999999") == 0xffffu);
}

// A row profile of @p nr buckets for an @p h-row rect whose picture spans
// rows [pic0, pic1): picture buckets read 0.9, bar buckets 0 (or @p sub in the
// subtitle band [sub0, sub1) of the bottom bar).
static std::vector<float>
lb_rows(uint32_t h, uint32_t nr, uint32_t pic0, uint32_t pic1, float sub = 0.0f, uint32_t sub0 = 0, uint32_t sub1 = 0)
{
	std::vector<float> p(nr, 0.0f);
	for (uint32_t i = 0; i < nr; i++) {
		const uint32_t a0 = (uint32_t)((uint64_t)i * h / nr);
		const uint32_t a1 = (uint32_t)((uint64_t)(i + 1) * h / nr); // exclusive
		if (a1 > pic0 && a0 < pic1) {
			p[i] = 0.9f;
		} else if (a1 > sub0 && a0 < sub1) {
			p[i] = sub;
		}
	}
	return p;
}

TEST_CASE("lift letterbox: 2.39:1 in 16:9 settles, then crops", "[lift][letterbox]")
{
	// 1920x1080 rect, 1920x803 picture centred: bars of 138 / 139 rows.
	const uint32_t w = 1920, h = 1080, nr = 512;
	const std::vector<float> rows = lb_rows(h, nr, 138, 941);
	const std::vector<float> cols(512, 0.9f);
	u_lift_letterbox lb = {};

	for (uint32_t f = 1; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		REQUIRE_FALSE(u_lift_letterbox_update(&lb, w, h, rows.data(), nr, cols.data(), 512));
		REQUIRE_FALSE(u_lift_crop_active(&lb.committed));
	}
	CHECK(u_lift_letterbox_update(&lb, w, h, rows.data(), nr, cols.data(), 512));
	CHECK(u_lift_crop_active(&lb.committed));
	// Never into the picture, within a bucket (~2 px) + even rounding of the bar.
	CHECK(lb.committed.top <= 138);
	CHECK(lb.committed.top >= 132);
	CHECK(lb.committed.bottom <= 139);
	CHECK(lb.committed.bottom >= 132);
	CHECK(lb.committed.left == 0);
	CHECK(lb.committed.right == 0);
}

TEST_CASE("lift letterbox: subtitles in the bar stay in the bar", "[lift][letterbox]")
{
	const uint32_t w = 1920, h = 1080, nr = 512;
	// Subtitle text in the bottom bar: ~15% of each of those rows is non-black.
	const std::vector<float> rows = lb_rows(h, nr, 138, 941, 0.15f, 980, 1040);
	const std::vector<float> cols(512, 0.9f);
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, rows.data(), nr, cols.data(), 512);
	}
	CHECK(lb.committed.bottom >= 132); // the bar runs to the picture, subtitles inside it

	// DENSE subtitles (big text, ~40% of each row lit) end the bottom bar at the
	// picture threshold; the symmetry rule extends it to match the top bar.
	const std::vector<float> dense = lb_rows(h, nr, 138, 941, 0.4f, 980, 1040);
	u_lift_letterbox lb2 = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb2, w, h, dense.data(), nr, cols.data(), 512);
	}
	CHECK(lb2.committed.bottom >= 132);
	CHECK(lb2.committed.top >= 132);

	// But a genuinely asymmetric frame (picture reaching the bottom edge's
	// neighbourhood, dense) is not extended: 0.9 rows are picture, not text.
	const std::vector<float> asym = lb_rows(h, nr, 138, 1040);
	u_lift_letterbox lb3 = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb3, w, h, asym.data(), nr, cols.data(), 512);
	}
	CHECK(lb3.committed.bottom <= 40);
}

TEST_CASE("lift letterbox: picture in a bar un-crops at once; black frames change nothing", "[lift][letterbox]")
{
	const uint32_t w = 1920, h = 1080, nr = 512;
	const std::vector<float> film = lb_rows(h, nr, 138, 941);
	const std::vector<float> full(nr, 0.9f);
	const std::vector<float> black(nr, 0.0f);
	const std::vector<float> cols(512, 0.9f);
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, film.data(), nr, cols.data(), 512);
	}
	REQUIRE(u_lift_crop_active(&lb.committed));
	const u_lift_crop before = lb.committed;

	// A cut to black: no content, no change (neither shrink nor grow).
	for (int f = 0; f < 200; f++) {
		CHECK_FALSE(u_lift_letterbox_update(&lb, w, h, black.data(), nr, cols.data(), 512));
	}
	CHECK(lb.committed.top == before.top);
	CHECK(lb.committed.bottom == before.bottom);

	// A few frames of picture in the bars (a caption burst, a flash): the crop holds.
	for (uint32_t f = 1; f < U_LIFT_LETTERBOX_SHRINK_FRAMES; f++) {
		CHECK_FALSE(u_lift_letterbox_update(&lb, w, h, full.data(), nr, cols.data(), 512));
	}
	(void)u_lift_letterbox_update(&lb, w, h, film.data(), nr, cols.data(), 512);
	CHECK(lb.committed.top == before.top);
	CHECK(lb.committed.bottom == before.bottom);

	// Full-frame picture that persists (a 16:9 ad): released after SHRINK_FRAMES.
	for (uint32_t f = 1; f < U_LIFT_LETTERBOX_SHRINK_FRAMES; f++) {
		CHECK_FALSE(u_lift_letterbox_update(&lb, w, h, full.data(), nr, cols.data(), 512));
	}
	CHECK(u_lift_letterbox_update(&lb, w, h, full.data(), nr, cols.data(), 512));
	CHECK_FALSE(u_lift_crop_active(&lb.committed));

	// A mostly-dark frame with a thin bright strip is not a letterbox.
	const std::vector<float> strip = lb_rows(h, nr, 500, 560);
	for (uint32_t f = 0; f < 2 * U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		CHECK_FALSE(u_lift_letterbox_update(&lb, w, h, strip.data(), nr, cols.data(), 512));
	}
	CHECK_FALSE(u_lift_crop_active(&lb.committed));
}

TEST_CASE("lift letterbox: a rect resize resets; pillarbox crops columns", "[lift][letterbox]")
{
	const uint32_t nr = 512;
	u_lift_letterbox lb = {};
	// 4:3 content pillarboxed in 1920x1080: columns [240, 1680) are picture.
	const std::vector<float> rows(nr, 0.9f);
	const std::vector<float> cols = lb_rows(1920, 512, 240, 1680);
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, 1920, 1080, rows.data(), nr, cols.data(), 512);
	}
	CHECK(lb.committed.left <= 240);
	CHECK(lb.committed.left >= 230);
	CHECK(lb.committed.right <= 240);
	CHECK(lb.committed.right >= 230);
	CHECK(lb.committed.top == 0);

	// Fullscreen: new dims, crop dropped until the new bars settle.
	CHECK(u_lift_letterbox_update(&lb, 7680, 4320, rows.data(), nr, cols.data(), 512));
	CHECK_FALSE(u_lift_crop_active(&lb.committed));
}

TEST_CASE("lift letterbox: DXR_LIFT_LETTERBOX parse", "[lift][letterbox]")
{
	CHECK(u_lift_letterbox_parse(nullptr));
	CHECK(u_lift_letterbox_parse(""));
	CHECK(u_lift_letterbox_parse("1"));
	CHECK_FALSE(u_lift_letterbox_parse("0"));
}

TEST_CASE("lift letterbox: dark picture edges never grow a bar", "[lift][letterbox]")
{
	// A dark scene: the outer columns are dim picture (8% lit), not black bars.
	const uint32_t nr = 512;
	const std::vector<float> rows(nr, 0.9f);
	std::vector<float> cols(512, 0.9f);
	for (uint32_t i = 0; i < 140; i++) {
		cols[i] = 0.08f;
		cols[511 - i] = 0.08f;
	}
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < 3 * U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		CHECK_FALSE(u_lift_letterbox_update(&lb, 2562, 1440, rows.data(), nr, cols.data(), 512));
	}
	CHECK_FALSE(u_lift_crop_active(&lb.committed));
}

TEST_CASE("lift letterbox: a dark side is not a bar (bars are centred, end at a hard edge)", "[lift][letterbox]")
{
	// YouTube in a 2573x1447 window: a 2.2:1 film with bars of 139 rows top and
	// bottom, and a night scene whose left 970 columns are black: the left side
	// is picture, not a pillarbox bar (the right one has none).
	const uint32_t w = 2573, h = 1447, nr = 512, nc = 512;
	const std::vector<float> rows = lb_rows(h, nr, 139, h - 139);
	const std::vector<float> one_side = lb_rows(w, nc, 970, w);
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < 3 * U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, rows.data(), nr, one_side.data(), nc);
	}
	CHECK(lb.committed.top >= 132); // the real bars still crop
	CHECK(lb.committed.bottom >= 132);
	CHECK(lb.committed.left == 0);
	CHECK(lb.committed.right == 0);

	// Both sides dark, but fading into the picture (no hard edge): not bars either.
	std::vector<float> ramp(nc, 0.9f);
	for (uint32_t i = 0; i < 140; i++) {
		const float v = i < 100 ? 0.0f : 0.04f + 0.004f * (float)(i - 100); // ..0.2 at the picture
		ramp[i] = v;
		ramp[nc - 1 - i] = v;
	}
	u_lift_letterbox lb2 = {};
	for (uint32_t f = 0; f < 3 * U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb2, w, h, rows.data(), nr, ramp.data(), nc);
	}
	CHECK(lb2.committed.left == 0);
	CHECK(lb2.committed.right == 0);

	// Bars a little uneven (YouTube: 139 above, 112 below) are still bars, both cropped.
	const std::vector<float> uneven = lb_rows(h, nr, 139, h - 112);
	const std::vector<float> cols(nc, 0.9f);
	u_lift_letterbox lb3 = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb3, w, h, uneven.data(), nr, cols.data(), nc);
	}
	CHECK(lb3.committed.top >= 100);
	CHECK(lb3.committed.bottom >= 100);
}

TEST_CASE("lift letterbox: flickering captions keep the bottom bar", "[lift][letterbox]")
{
	// YouTube-style: top bar 184 of 1440, captions come and go in the bottom bar
	// (dense, but always with a black gap above them).
	const uint32_t w = 2562, h = 1440, nr = 512;
	const std::vector<float> plain = lb_rows(h, nr, 184, 1254);
	const std::vector<float> caption = lb_rows(h, nr, 184, 1254, 0.7f, 1300, 1400);
	const std::vector<float> cols(512, 0.9f);
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, plain.data(), nr, cols.data(), 512);
	}
	REQUIRE(lb.committed.bottom >= 176);
	const u_lift_crop before = lb.committed;
	for (int f = 0; f < 300; f++) {
		const std::vector<float> &p = (f / 20) % 2 ? caption : plain;
		(void)u_lift_letterbox_update(&lb, w, h, p.data(), nr, cols.data(), 512);
		REQUIRE(lb.committed.bottom == before.bottom);
		REQUIRE(lb.committed.top == before.top);
	}
}

TEST_CASE("lift letterbox: no creep by a few pixels once cropped", "[lift][letterbox]")
{
	// Measured on the panel: bars settling at 250, then 254, then 256 — each a
	// re-crop. Once cropped, only a growth beyond the deadband re-crops.
	const uint32_t w = 2561, h = 1440, nr = 512;
	const std::vector<float> cols(512, 0.9f);
	u_lift_letterbox lb = {};
	const std::vector<float> a = lb_rows(h, nr, 252, 1188);
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, a.data(), nr, cols.data(), 512);
	}
	REQUIRE(u_lift_crop_active(&lb.committed));
	const u_lift_crop first = lb.committed;
	// Bars 4 px thicker: within the deadband, no re-crop.
	const std::vector<float> b = lb_rows(h, nr, 256, 1184);
	for (uint32_t f = 0; f < 3 * U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		CHECK_FALSE(u_lift_letterbox_update(&lb, w, h, b.data(), nr, cols.data(), 512));
	}
	CHECK(lb.committed.top == first.top);
	// Bars 40 px thicker (a genuinely wider aspect): re-crops after settling.
	const std::vector<float> c = lb_rows(h, nr, 292, 1148);
	bool grew = false;
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		grew = u_lift_letterbox_update(&lb, w, h, c.data(), nr, cols.data(), 512) || grew;
	}
	CHECK(grew);
	CHECK(lb.committed.top > first.top + 16);
}

namespace {

//! The D3D11 reduction shader (k_lb_ps), transcribed: one bucket's value read
//! straight from the whole image (R G B A, @p stride texels per row).
float
lb_shader_bucket(
    const std::vector<uint8_t> &img, uint32_t stride, uint32_t w, uint32_t h, bool rows, uint32_t i, uint32_t n)
{
	auto line_frac = [&](float a, float span) {
		float cnt = 0.0f;
		for (int k = 0; k < 96; k++) {
			const float b = std::floor((k + 0.5f) * span / 96.0f);
			const uint32_t x = rows ? (uint32_t)b : (uint32_t)a;
			const uint32_t y = rows ? (uint32_t)a : (uint32_t)b;
			const uint8_t *p = &img[((size_t)y * stride + x) * 4];
			const float l = 0.2126f * p[0] / 255.0f + 0.7152f * p[1] / 255.0f + 0.0722f * p[2] / 255.0f;
			cnt += l > 0.07f ? 1.0f : 0.0f;
		}
		return cnt / 96.0f;
	};
	const float len = rows ? (float)h : (float)w;
	const float span = rows ? (float)w : (float)h;
	const float a0 = std::floor(i * len / n);
	const float a1 = std::max(a0, std::floor((i + 1) * len / n) - 1.0f);
	const float am = std::floor((a0 + a1) * 0.5f);
	return std::max(line_frac(a0, span), std::max(line_frac(am, span), line_frac(a1, span)));
}

//! The sampled lines of a w x h RGBA image, as a copy-only service reads them back.
void
lb_extract_lines(
    const std::vector<uint8_t> &img, uint32_t w, uint32_t h, std::vector<uint8_t> &cols, std::vector<uint8_t> &rows)
{
	const uint32_t n = U_LIFT_LETTERBOX_LINE_SAMPLES;
	cols.assign((size_t)n * h * 4, 0);
	rows.assign((size_t)n * w * 4, 0);
	for (uint32_t k = 0; k < n; k++) {
		const uint32_t x = u_lift_letterbox_sample_pos(k, w);
		for (uint32_t y = 0; y < h; y++) {
			memcpy(&cols[((size_t)k * h + y) * 4], &img[((size_t)y * w + x) * 4], 4);
		}
		const uint32_t y = u_lift_letterbox_sample_pos(k, h);
		memcpy(&rows[(size_t)k * w * 4], &img[(size_t)y * w * 4], (size_t)w * 4);
	}
}

} // namespace

TEST_CASE("lift letterbox: the line-sample profile equals the D3D11 reduction", "[lift][letterbox]")
{
	// 2.39:1 film in a 1280x720 player: bars top/bottom, a caption in the bottom
	// bar, a pillar of dark picture at the left edge.
	const uint32_t w = 1280, h = 720;
	std::vector<uint8_t> img((size_t)w * h * 4, 0);
	const uint32_t top = 92, bottom = 92;
	for (uint32_t y = top; y < h - bottom; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint8_t *p = &img[((size_t)y * w + x) * 4];
			const uint8_t v = x < 40 ? 10 : (uint8_t)(60 + (x * 7 + y * 3) % 190);
			p[0] = v;
			p[1] = (uint8_t)(v / 2 + 30);
			p[2] = (uint8_t)(255 - v);
			p[3] = 255;
		}
	}
	for (uint32_t y = h - 60; y < h - 40; y++) { // the caption
		for (uint32_t x = 500; x < 780; x += 3) {
			uint8_t *p = &img[((size_t)y * w + x) * 4];
			p[0] = p[1] = p[2] = 240;
			p[3] = 255;
		}
	}
	std::vector<uint8_t> cl, rl;
	lb_extract_lines(img, w, h, cl, rl);
	std::vector<float> rows(U_LIFT_LETTERBOX_BINS_MAX), cols(U_LIFT_LETTERBOX_BINS_MAX);
	uint32_t nr = 0, nc = 0;
	u_lift_letterbox_profile_from_lines(cl.data(), rl.data(), w, h, false, rows.data(), &nr, cols.data(), &nc);
	REQUIRE(nr == h);
	REQUIRE(nc == w);
	for (uint32_t i = 0; i < nr; i++) {
		CHECK(rows[i] == lb_shader_bucket(img, w, w, h, true, i, nr));
	}
	for (uint32_t i = 0; i < nc; i++) {
		CHECK(cols[i] == lb_shader_bucket(img, w, w, h, false, i, nc));
	}
	CHECK(rows[0] == 0.0f);
	CHECK(rows[top] > U_LIFT_LETTERBOX_PICTURE_FRAC);

	// The same pixels as B G R A give the same profile when flagged.
	std::vector<uint8_t> bgra = img;
	for (size_t i = 0; i < bgra.size(); i += 4) {
		std::swap(bgra[i], bgra[i + 2]);
	}
	std::vector<uint8_t> cl2, rl2;
	lb_extract_lines(bgra, w, h, cl2, rl2);
	std::vector<float> rows2(U_LIFT_LETTERBOX_BINS_MAX), cols2(U_LIFT_LETTERBOX_BINS_MAX);
	u_lift_letterbox_profile_from_lines(cl2.data(), rl2.data(), w, h, true, rows2.data(), &nr, cols2.data(), &nc);
	CHECK(std::equal(rows.begin(), rows.begin() + nr, rows2.begin()));
	CHECK(std::equal(cols.begin(), cols.begin() + nc, cols2.begin()));

	// Fed to the crop state machine it settles on the film's bars.
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, rows.data(), nr, cols.data(), nc);
	}
	CHECK(lb.committed.top == top);
	CHECK(lb.committed.bottom == bottom);
	CHECK(lb.committed.left == 0);
	CHECK(lb.committed.right == 0);

	// Sample positions: floor((k + 0.5) * span / 96).
	CHECK(u_lift_letterbox_sample_pos(0, 96) == 0);
	CHECK(u_lift_letterbox_sample_pos(95, 96) == 95);
	CHECK(u_lift_letterbox_sample_pos(0, 1920) == 10);
	CHECK(u_lift_letterbox_sample_pos(95, 1920) == 1910);
}


/*
 * The one-shot crop (u_lift_letterbox_measure_still): an Explore of a paused
 * video sends ONE frame; its bars come off by the same policy a live stream
 * settles on, so the splats are made from the picture only.
 */
namespace {
//! A w x h RGBA frame: black, with a lit picture in [x0, x1) x [y0, y1).
std::vector<uint8_t>
still_frame(uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	std::vector<uint8_t> px((size_t)w * h * 4u, 0);
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint8_t *p = &px[((size_t)y * w + x) * 4u];
			p[3] = 255;
			if (x >= x0 && x < x1 && y >= y0 && y < y1) {
				p[0] = (uint8_t)(80 + (x * 7) % 120); // a textured picture, never black
				p[1] = (uint8_t)(90 + (y * 5) % 110);
				p[2] = 120;
			}
		}
	}
	return px;
}
} // namespace

TEST_CASE("lift letterbox: one still frame is cropped to its picture", "[lift][letterbox]")
{
	u_lift_crop c = {};
	SECTION("pillarbox: 4:3 in 16:9 (the YouTube frame on the win box)")
	{
		// 1920x1080 with a 1440x1080 picture centred: bars of 240 columns each side.
		const std::vector<uint8_t> px = still_frame(1920, 1080, 240, 0, 1680, 1080);
		REQUIRE(u_lift_letterbox_measure_still(px.data(), 1920, 1080, 1920 * 4, false, &c));
		CHECK(c.left == 240);
		CHECK(c.right == 240);
		CHECK(c.top == 0);
		CHECK(c.bottom == 0);
	}
	SECTION("letterbox: 2.39:1 in 16:9")
	{
		const std::vector<uint8_t> px = still_frame(1920, 1080, 0, 138, 1920, 941);
		REQUIRE(u_lift_letterbox_measure_still(px.data(), 1920, 1080, 1920 * 4, false, &c));
		CHECK(c.top == 138);
		CHECK(c.bottom == 1080 - 941);
		CHECK(c.left == 0);
		CHECK(c.right == 0);
	}
	SECTION("a full-frame picture crops nothing")
	{
		const std::vector<uint8_t> px = still_frame(1280, 720, 0, 0, 1280, 720);
		CHECK_FALSE(u_lift_letterbox_measure_still(px.data(), 1280, 720, 1280 * 4, false, &c));
		CHECK_FALSE(u_lift_crop_active(&c));
	}
	SECTION("a black frame crops nothing (a fade is not a letterbox)")
	{
		const std::vector<uint8_t> px = still_frame(1280, 720, 0, 0, 0, 0);
		CHECK_FALSE(u_lift_letterbox_measure_still(px.data(), 1280, 720, 1280 * 4, false, &c));
		CHECK_FALSE(u_lift_crop_active(&c));
	}
	SECTION("a padded row stride is honoured")
	{
		const uint32_t w = 640, h = 360, stride = (w + 32) * 4;
		const std::vector<uint8_t> tight = still_frame(w, h, 80, 0, 560, h);
		std::vector<uint8_t> padded((size_t)stride * h, 0xEE); // lit padding must be ignored
		for (uint32_t y = 0; y < h; y++) {
			memcpy(&padded[(size_t)y * stride], &tight[(size_t)y * w * 4], (size_t)w * 4);
		}
		REQUIRE(u_lift_letterbox_measure_still(padded.data(), w, h, stride, false, &c));
		CHECK(c.left == 80);
		CHECK(c.right == 80);
	}
}

TEST_CASE("lift letterbox: real bars hold in a dark, subtitled scene", "[lift][letterbox]")
{
	// Settled on real bars of 66 buckets at both ends (139 / 140 rows of 1080).
	const uint32_t w = 1920, h = 1080, nr = 512;
	const uint32_t bar = 66;
	std::vector<float> film(nr, 0.9f);
	for (uint32_t i = 0; i < bar; i++) {
		film[i] = 0.0f;
		film[nr - 1 - i] = 0.0f;
	}
	const std::vector<float> cols(512, 0.9f);
	u_lift_letterbox lb = {};
	for (uint32_t f = 0; f < U_LIFT_LETTERBOX_SETTLE_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, film.data(), nr, cols.data(), 512);
	}
	REQUIRE(lb.committed.top >= 132);
	REQUIRE(lb.committed.bottom >= 132);

	// A dark scene: the picture next to the bars is dim (0.15) up to bucket 120
	// from the top and 160 from the bottom, and dense subtitles (0.4) fill buckets
	// 30..50 from the bottom, inside the bottom bar. The symmetry rule mirrors the
	// top bar to the bottom; with no hard edge there in the dark picture, the bars
	// must not be released (the crop would drop, then come back on bright frames).
	std::vector<float> dark = film;
	for (uint32_t i = bar; i < 120; i++) {
		dark[i] = 0.15f;
	}
	for (uint32_t i = bar; i < 160; i++) {
		dark[nr - 1 - i] = 0.15f;
	}
	for (uint32_t i = 30; i < 50; i++) {
		dark[nr - 1 - i] = 0.4f;
	}
	for (uint32_t f = 0; f < 4 * U_LIFT_LETTERBOX_SHRINK_FRAMES; f++) {
		(void)u_lift_letterbox_update(&lb, w, h, dark.data(), nr, cols.data(), 512);
	}
	CHECK(lb.committed.top >= 132);
	CHECK(lb.committed.bottom >= 132);
}
