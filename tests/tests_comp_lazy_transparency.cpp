// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Lazy transparency: the debounce policy and the DP slot's back-compat
 *         gate.
 *
 * Two things would break silently and are pinned here:
 *
 * 1. **The debounce.** Active on the FIRST transparent frame (reacting late
 *    costs a frame whose transparent background weaves opaque), idle only
 *    after a full run of opaque frames (restarting a desktop capture is a
 *    D-Bus session plus a PipeWire stream, so a toggle or a flickering pixel
 *    must not thrash it). A single transparent frame inside an opaque run
 *    restarts the count.
 * 2. **An older plug-in is never told anything.** Its `base.struct_size` ends
 *    before `set_transparency_active`; the bytes past it belong to the
 *    plug-in. The runtime must read "unsupported" and leave transparency
 *    active for the whole session, which is exactly the pre-slot behaviour.
 */

#include "catch_amalgamated.hpp"

#include "xrt/xrt_display_processor_vk.h"
#include "util/comp_lazy_transparency.h"

#include <cstring>

namespace {

int g_calls = 0;
bool g_last_active = true;

void
fake_set_active(struct xrt_display_processor_vk *xdp, bool active)
{
	(void)xdp;
	g_calls++;
	g_last_active = active;
}

struct xrt_display_processor_vk
make_dp(uint32_t struct_size, bool with_fn)
{
	struct xrt_display_processor_vk dp;
	std::memset(&dp, 0, sizeof(dp));
	dp.base.struct_size = struct_size;
	dp.set_transparency_active = with_fn ? fake_set_active : nullptr;
	return dp;
}

constexpr uint32_t
size_without_slot()
{
	return (uint32_t)offsetof(struct xrt_display_processor_vk, set_transparency_active);
}

} // namespace

TEST_CASE("lazy_transparency: the slot is appended, not inserted")
{
	CHECK(size_without_slot() == sizeof(struct xrt_display_processor) + 14 * sizeof(void *));
	// Later appends (set_overlay_2d, ADR-027 Amendment) follow it directly.
	CHECK(offsetof(struct xrt_display_processor_vk, set_overlay_2d) ==
	      sizeof(struct xrt_display_processor) + 15 * sizeof(void *));
}

TEST_CASE("lazy_transparency: an older plug-in is unsupported and never called")
{
	g_calls = 0;
	// The memory behind struct_size holds a real function pointer; a runtime
	// that checked only for NULL would call into it.
	struct xrt_display_processor_vk dp = make_dp(size_without_slot(), /*with_fn=*/true);
	CHECK_FALSE(xrt_display_processor_vk_supports_transparency_active(&dp));
	CHECK_FALSE(xrt_display_processor_vk_set_transparency_active(&dp, false));
	CHECK(g_calls == 0);
}

TEST_CASE("lazy_transparency: a NULL slot or NULL DP is unsupported")
{
	g_calls = 0;
	struct xrt_display_processor_vk dp = make_dp(sizeof(struct xrt_display_processor_vk), /*with_fn=*/false);
	CHECK_FALSE(xrt_display_processor_vk_supports_transparency_active(&dp));
	CHECK_FALSE(xrt_display_processor_vk_set_transparency_active(&dp, true));
	CHECK_FALSE(xrt_display_processor_vk_supports_transparency_active(nullptr));
	CHECK(g_calls == 0);
}

TEST_CASE("lazy_transparency: a current plug-in is called with the state")
{
	g_calls = 0;
	struct xrt_display_processor_vk dp = make_dp(sizeof(struct xrt_display_processor_vk), /*with_fn=*/true);
	CHECK(xrt_display_processor_vk_supports_transparency_active(&dp));
	CHECK(xrt_display_processor_vk_set_transparency_active(&dp, false));
	CHECK(g_calls == 1);
	CHECK(g_last_active == false);
	CHECK(xrt_display_processor_vk_set_transparency_active(&dp, true));
	CHECK(g_calls == 2);
	CHECK(g_last_active == true);
}

TEST_CASE("lazy_transparency: disengaged policy never transitions")
{
	struct comp_lazy_transparency s = {};
	CHECK(comp_lazy_transparency_update(&s, true) == COMP_LAZY_TRANSPARENCY_NONE);
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
}

TEST_CASE("lazy_transparency: an opaque session never goes active")
{
	struct comp_lazy_transparency s = {};
	comp_lazy_transparency_engage(&s, 0);
	CHECK(s.idle_after == COMP_LAZY_TRANSPARENCY_IDLE_FRAMES);
	CHECK_FALSE(s.active);
	for (int i = 0; i < 1000; i++) {
		REQUIRE(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
	}
	CHECK_FALSE(s.active);
}

TEST_CASE("lazy_transparency: first transparent frame activates; idle after exactly N opaque")
{
	struct comp_lazy_transparency s = {};
	comp_lazy_transparency_engage(&s, 60);

	CHECK(comp_lazy_transparency_update(&s, true) == COMP_LAZY_TRANSPARENCY_TO_ACTIVE);
	CHECK(comp_lazy_transparency_update(&s, true) == COMP_LAZY_TRANSPARENCY_NONE); // no re-send

	for (int i = 0; i < 59; i++) {
		REQUIRE(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
	}
	CHECK(s.active);
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_TO_IDLE);
	CHECK_FALSE(s.active);
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
}

TEST_CASE("lazy_transparency: a transparent frame inside an opaque run restarts the count")
{
	struct comp_lazy_transparency s = {};
	comp_lazy_transparency_engage(&s, 60);
	CHECK(comp_lazy_transparency_update(&s, true) == COMP_LAZY_TRANSPARENCY_TO_ACTIVE);

	for (int i = 0; i < 50; i++) {
		REQUIRE(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
	}
	CHECK(comp_lazy_transparency_update(&s, true) == COMP_LAZY_TRANSPARENCY_NONE); // still active
	for (int i = 0; i < 59; i++) {
		REQUIRE(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
	}
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_TO_IDLE);
}

TEST_CASE("lazy_transparency: rapid toggling costs one transition per state change, not per frame")
{
	struct comp_lazy_transparency s = {};
	comp_lazy_transparency_engage(&s, 60);
	int to_active = 0, to_idle = 0;
	// A user flipping a transparency toggle every 10 frames for 10 s.
	for (int f = 0; f < 600; f++) {
		const bool transparent = ((f / 10) % 2) == 0;
		switch (comp_lazy_transparency_update(&s, transparent)) {
		case COMP_LAZY_TRANSPARENCY_TO_ACTIVE: to_active++; break;
		case COMP_LAZY_TRANSPARENCY_TO_IDLE: to_idle++; break;
		default: break;
		}
	}
	CHECK(to_active == 1);
	CHECK(to_idle == 0);
}

/*
 * The present chain (the lazy present chain policy). Starts composed; opaque
 * content moves it to the opaque chain only after a full dwell; content with
 * alpha moves it back on the first frame (on a repaint too); a failed switch
 * to opaque latches, a failed switch back is retried at a low rate.
 */

namespace {

//! Feed @p n frames, applying every requested switch as @p result; returns the
//! number of switches asked for.
int
feed(struct comp_lazy_present_chain &s, bool opaque, int n, enum comp_lazy_present_chain_result result)
{
	int asked = 0;
	for (int i = 0; i < n; i++) {
		const enum comp_lazy_present_chain_action a = comp_lazy_present_chain_update(&s, opaque);
		if (a != COMP_LAZY_PRESENT_CHAIN_STAY) {
			asked++;
			comp_lazy_present_chain_done(&s, a, result);
		}
	}
	return asked;
}

} // namespace

TEST_CASE("lazy_present_chain: disengaged policy never switches")
{
	struct comp_lazy_present_chain s = {};
	CHECK(feed(s, true, 1000, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(feed(s, false, 10, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
}

TEST_CASE("lazy_present_chain: starts composed; opaque only after exactly the dwell")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 0);
	CHECK(s.dwell == COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES);
	CHECK(s.composed);

	for (uint32_t i = 0; i + 1 < s.dwell; i++) {
		REQUIRE(comp_lazy_present_chain_update(&s, true) == COMP_LAZY_PRESENT_CHAIN_STAY);
	}
	const enum comp_lazy_present_chain_action a = comp_lazy_present_chain_update(&s, true);
	CHECK(a == COMP_LAZY_PRESENT_CHAIN_TO_OPAQUE);
	CHECK(s.composed); // nothing changes until the caller reports
	comp_lazy_present_chain_done(&s, a, COMP_LAZY_PRESENT_CHAIN_SWITCHED);
	CHECK_FALSE(s.composed);
	CHECK(feed(s, true, 1000, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
}

TEST_CASE("lazy_present_chain: see-through from the first frame never leaves the composed chain")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, false, 1000, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(s.composed);
}

TEST_CASE("lazy_present_chain: one transparent frame restarts the dwell")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 119, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(feed(s, true, 119, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(s.composed);
	CHECK(feed(s, true, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK_FALSE(s.composed);
}

TEST_CASE("lazy_present_chain: back to composed on the first transparent frame")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK_FALSE(s.composed);
	const enum comp_lazy_present_chain_action a = comp_lazy_present_chain_update(&s, false);
	CHECK(a == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	comp_lazy_present_chain_done(&s, a, COMP_LAZY_PRESENT_CHAIN_SWITCHED);
	CHECK(s.composed);
	// And the next opaque stretch needs a whole dwell again.
	CHECK(feed(s, true, 119, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(feed(s, true, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
}

TEST_CASE("lazy_present_chain: a deferred switch is asked for again on the next frame")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_DEFERRED) == 1);
	CHECK(s.composed);
	CHECK(feed(s, true, 3, COMP_LAZY_PRESENT_CHAIN_DEFERRED) == 3);
	CHECK(s.composed);
	// Content turning transparent while deferred cancels the request.
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_DEFERRED) == 0);
	CHECK(feed(s, true, 119, COMP_LAZY_PRESENT_CHAIN_DEFERRED) == 0);
	CHECK(feed(s, true, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK_FALSE(s.composed);

	// Deferred on the way back: still composed-wanted every frame.
	CHECK(feed(s, false, 2, COMP_LAZY_PRESENT_CHAIN_DEFERRED) == 2);
	CHECK_FALSE(s.composed);
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK(s.composed);
}

TEST_CASE("lazy_present_chain: a failed switch to opaque latches on the composed chain")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_FAILED) == 1);
	CHECK(s.failed);
	CHECK(s.composed);
	CHECK(feed(s, true, 1000, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(feed(s, false, 10, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(s.composed);
}

TEST_CASE("lazy_present_chain: a failed switch back is retried at a low rate, never given up")
{
	const uint32_t R = COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES;
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_FAILED) == 1);
	CHECK_FALSE(s.failed); // no give-up latch on the opaque chain
	CHECK_FALSE(s.composed);
	CHECK(s.composed_failures == 1);

	// Exactly one attempt per retry interval while it keeps failing.
	CHECK(feed(s, false, (int)R, COMP_LAZY_PRESENT_CHAIN_FAILED) == 0);
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_FAILED) == 1);
	CHECK(s.composed_failures == 2);
	CHECK(feed(s, false, (int)(10 * (R + 1)), COMP_LAZY_PRESENT_CHAIN_FAILED) == 10);
	CHECK(s.composed_failures == 12);
	CHECK_FALSE(s.composed);

	// A retry that succeeds lands composed and clears the failure count.
	CHECK(feed(s, false, (int)R, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0);
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK(s.composed);
	CHECK(s.composed_failures == 0);
	CHECK(s.retry_wait == 0);
}

TEST_CASE("lazy_present_chain: opaque frames count down the retry interval too")
{
	const uint32_t R = COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES;
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_FAILED) == 1);
	CHECK(feed(s, true, (int)R, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 0); // opaque: stays, interval runs
	CHECK(feed(s, false, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK(s.composed);
}

TEST_CASE("lazy_present_chain: a repaint only ever asks to return to the composed chain")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	// Composed: a repaint never advances the dwell nor asks for opaque.
	for (int i = 0; i < 1000; i++) {
		REQUIRE(comp_lazy_present_chain_repaint(&s, true) == COMP_LAZY_PRESENT_CHAIN_STAY);
	}
	CHECK(s.opaque_run == 0);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	CHECK_FALSE(s.composed);
	// Opaque chain, opaque content: stay.
	CHECK(comp_lazy_present_chain_repaint(&s, true) == COMP_LAZY_PRESENT_CHAIN_STAY);
	// Opaque chain, content with alpha (the app stopped after the frame that
	// turned the DP active): the repaint switches.
	const enum comp_lazy_present_chain_action a = comp_lazy_present_chain_repaint(&s, false);
	CHECK(a == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	comp_lazy_present_chain_done(&s, a, COMP_LAZY_PRESENT_CHAIN_SWITCHED);
	CHECK(s.composed);
}

TEST_CASE("lazy_present_chain: a deferred or failed switch back is retried on repaints")
{
	const uint32_t R = COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES;
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_SWITCHED) == 1);
	// The app frame asks, the chain is busy, and the app stops submitting.
	enum comp_lazy_present_chain_action a = comp_lazy_present_chain_update(&s, false);
	REQUIRE(a == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	comp_lazy_present_chain_done(&s, a, COMP_LAZY_PRESENT_CHAIN_DEFERRED);
	// The very next repaint asks again; it fails.
	a = comp_lazy_present_chain_repaint(&s, false);
	REQUIRE(a == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	comp_lazy_present_chain_done(&s, a, COMP_LAZY_PRESENT_CHAIN_FAILED);
	CHECK(s.composed_failures == 1);
	// Repaints wait out the interval, then retry.
	for (uint32_t i = 0; i < R; i++) {
		REQUIRE(comp_lazy_present_chain_repaint(&s, false) == COMP_LAZY_PRESENT_CHAIN_STAY);
	}
	a = comp_lazy_present_chain_repaint(&s, false);
	REQUIRE(a == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	comp_lazy_present_chain_done(&s, a, COMP_LAZY_PRESENT_CHAIN_SWITCHED);
	CHECK(s.composed);
	CHECK(s.composed_failures == 0);
}

TEST_CASE("lazy_present_chain: a repaint does nothing after the give-up latch or when disengaged")
{
	struct comp_lazy_present_chain s = {};
	CHECK(comp_lazy_present_chain_repaint(&s, false) == COMP_LAZY_PRESENT_CHAIN_STAY);
	comp_lazy_present_chain_engage(&s, 120);
	CHECK(feed(s, true, 120, COMP_LAZY_PRESENT_CHAIN_FAILED) == 1);
	CHECK(s.failed);
	CHECK(comp_lazy_present_chain_repaint(&s, false) == COMP_LAZY_PRESENT_CHAIN_STAY);
	CHECK(comp_lazy_present_chain_repaint(&s, true) == COMP_LAZY_PRESENT_CHAIN_STAY);
}

TEST_CASE("lazy_present_chain: toggling every 10 frames switches once per real change at most")
{
	struct comp_lazy_present_chain s = {};
	comp_lazy_present_chain_engage(&s, 120);
	int switches = 0;
	for (int f = 0; f < 600; f++) {
		switches += feed(s, ((f / 10) % 2) == 0, 1, COMP_LAZY_PRESENT_CHAIN_SWITCHED);
	}
	CHECK(switches == 0);
	CHECK(s.composed);
}

TEST_CASE("lazy_present_chain retire: presents needed follow the new chain's waitable depth")
{
	// Waitable at depth L: present L+1 waits for present 1's pickup; never fewer than 2.
	CHECK(comp_lazy_present_chain_retire_presents(true, 0) == 2);
	CHECK(comp_lazy_present_chain_retire_presents(true, 1) == 2);
	CHECK(comp_lazy_present_chain_retire_presents(true, 2) == 3);
	CHECK(comp_lazy_present_chain_retire_presents(true, 3) == 4);
	// No waitable, two buffers: present 3 reuses present 1's buffer.
	CHECK(comp_lazy_present_chain_retire_presents(false, 1) == 3);
	CHECK(comp_lazy_present_chain_retire_presents(false, 3) == 3);
}

TEST_CASE("lazy_present_chain retire: never before the new chain has presented")
{
	const uint64_t p = 16666667ull;
	CHECK_FALSE(comp_lazy_present_chain_retire_ready(0, 2, false, 10 * p, p));
	// Not even with a (bogus) displayed flag.
	CHECK_FALSE(comp_lazy_present_chain_retire_ready(0, 2, true, 10 * p, p));
}

TEST_CASE("lazy_present_chain retire: frame statistics proof retires at once")
{
	const uint64_t p = 16666667ull;
	CHECK(comp_lazy_present_chain_retire_ready(1, 2, true, 0, p));
	CHECK(comp_lazy_present_chain_retire_ready(1, 4, true, 0, 0));
}

TEST_CASE("lazy_present_chain retire: without proof, the count AND two periods are both needed")
{
	const uint64_t p = 16666667ull;
	// Count reached, too soon (a repaint burst right after the first present).
	CHECK_FALSE(comp_lazy_present_chain_retire_ready(2, 2, false, p, p));
	CHECK_FALSE(comp_lazy_present_chain_retire_ready(5, 2, false, 2 * p - 1, p));
	// Time passed, count not reached (app stalls between presents).
	CHECK_FALSE(comp_lazy_present_chain_retire_ready(1, 2, false, 100 * p, p));
	// Both.
	CHECK(comp_lazy_present_chain_retire_ready(2, 2, false, 2 * p, p));
	CHECK(comp_lazy_present_chain_retire_ready(3, 3, false, 3 * p, p));
	// The 120 Hz period shortens the floor.
	const uint64_t p120 = 8333333ull;
	CHECK(comp_lazy_present_chain_retire_ready(2, 2, false, 2 * p120, p120));
}

TEST_CASE("lazy_present_chain retire: unknown period assumes 60 Hz")
{
	CHECK_FALSE(comp_lazy_present_chain_retire_ready(2, 2, false, 33000000ull, 0));
	CHECK(comp_lazy_present_chain_retire_ready(2, 2, false, 33400000ull, 0));
}

TEST_CASE("lazy_present_chain retire: a paced 60 Hz switch retires on the second or third present")
{
	// Presents one period apart, depth 1 waitable: the old chain goes at the
	// first present that is both the 2nd and >= 2 periods after the 1st.
	const uint64_t p = 16666667ull;
	const uint32_t needed = comp_lazy_present_chain_retire_presents(true, 1);
	uint32_t retired_at = 0;
	for (uint32_t n = 1; n <= 10 && retired_at == 0; n++) {
		if (comp_lazy_present_chain_retire_ready(n, needed, false, (uint64_t)(n - 1) * p, p)) {
			retired_at = n;
		}
	}
	CHECK(retired_at == 3);
}

/*
 *
 * #3118: every DP that weaves the window follows the one verdict — the
 * session DP and each per-screen segment DP (ADR-047). The latch below is what
 * the D3D11 segment manager keeps per DP.
 *
 */

TEST_CASE("lazy_transparency engage_as: starts in the state it is given")
{
	struct comp_lazy_transparency s = {};
	comp_lazy_transparency_engage_as(&s, 3, true);
	CHECK(s.engaged);
	CHECK(s.active);
	CHECK(s.idle_after == 3);
	// ACTIVE: opaque frames count down to IDLE as usual.
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_NONE);
	CHECK(comp_lazy_transparency_update(&s, false) == COMP_LAZY_TRANSPARENCY_TO_IDLE);

	struct comp_lazy_transparency t = {};
	comp_lazy_transparency_engage_as(&t, 0, false);
	CHECK_FALSE(t.active);
	CHECK(t.idle_after == COMP_LAZY_TRANSPARENCY_IDLE_FRAMES);
	CHECK(comp_lazy_transparency_update(&t, true) == COMP_LAZY_TRANSPARENCY_TO_ACTIVE);
}

TEST_CASE("lazy_transparency dp latch: a new DP is brought to the verdict before its first weave")
{
	// IDLE verdict, DP just installed (sent = 0, active by contract): send false.
	int sent = 0;
	bool active = true;
	REQUIRE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_VERDICT_IDLE, &active));
	CHECK_FALSE(active);
	CHECK(sent == (int)COMP_LAZY_TRANSPARENCY_VERDICT_IDLE);

	// ACTIVE verdict on a fresh DP: told explicitly too (once).
	int sent2 = 0;
	bool active2 = false;
	REQUIRE(comp_lazy_transparency_dp_latch(&sent2, COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE, &active2));
	CHECK(active2);
}

TEST_CASE("lazy_transparency dp latch: sends only on a change")
{
	int sent = 0;
	bool active = true;
	int sends = 0;
	const enum comp_lazy_transparency_verdict seq[] = {
	    COMP_LAZY_TRANSPARENCY_VERDICT_IDLE,   COMP_LAZY_TRANSPARENCY_VERDICT_IDLE,
	    COMP_LAZY_TRANSPARENCY_VERDICT_IDLE,   COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE,
	    COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE, COMP_LAZY_TRANSPARENCY_VERDICT_IDLE,
	};
	const bool expect_send[] = {true, false, false, true, false, true};
	const bool expect_active[] = {false, false, false, true, true, false};
	for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		const bool send = comp_lazy_transparency_dp_latch(&sent, seq[i], &active);
		CHECK(send == expect_send[i]);
		if (send) {
			sends++;
			CHECK(active == expect_active[i]);
		}
	}
	CHECK(sends == 3);
}

TEST_CASE("lazy_transparency dp latch: a DP replaced mid-session is told again")
{
	int sent = 0;
	bool active = true;
	REQUIRE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_VERDICT_IDLE, &active));
	CHECK_FALSE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_VERDICT_IDLE, &active));
	// The manager installs another DP in the slot (hand-off, re-home, re-create): latch reset.
	sent = 0;
	active = true;
	REQUIRE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_VERDICT_IDLE, &active));
	CHECK_FALSE(active);
}

TEST_CASE("lazy_transparency dp latch: unmanaged sends nothing, but never leaves a DP idle")
{
	// A caller that runs no lazy transparency (zero-init frame): today's behaviour.
	int sent = 0;
	bool active = false;
	for (int i = 0; i < 5; i++) {
		CHECK_FALSE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_UNMANAGED, &active));
	}
	CHECK(sent == 0);
	CHECK((int)COMP_LAZY_TRANSPARENCY_UNMANAGED == 0);

	// A DP last told IDLE, then nobody judges the content any more: back to ACTIVE, once.
	REQUIRE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_VERDICT_IDLE, &active));
	CHECK_FALSE(active);
	REQUIRE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_UNMANAGED, &active));
	CHECK(active);
	CHECK_FALSE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_UNMANAGED, &active));
	// Managed again: an ACTIVE verdict is already what it was told.
	CHECK_FALSE(comp_lazy_transparency_dp_latch(&sent, COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE, &active));
}

TEST_CASE("lazy_present_chain carry_opaque: a re-created chain confirms in a few frames")
{
	struct comp_lazy_present_chain c = {};
	comp_lazy_present_chain_engage(&c, 0);
	comp_lazy_present_chain_carry_opaque(&c, 0);
	uint32_t n = 0;
	enum comp_lazy_present_chain_action a = COMP_LAZY_PRESENT_CHAIN_STAY;
	while (a == COMP_LAZY_PRESENT_CHAIN_STAY && n < 1000) {
		a = comp_lazy_present_chain_update(&c, true);
		n++;
	}
	CHECK(a == COMP_LAZY_PRESENT_CHAIN_TO_OPAQUE);
	CHECK(n == COMP_LAZY_PRESENT_CHAIN_CARRY_FRAMES);
}

TEST_CASE("lazy_present_chain carry_opaque: see-through content falls back to the full dwell")
{
	struct comp_lazy_present_chain c = {};
	comp_lazy_present_chain_engage(&c, 0);
	comp_lazy_present_chain_carry_opaque(&c, 4);
	CHECK(comp_lazy_present_chain_update(&c, true) == COMP_LAZY_PRESENT_CHAIN_STAY);
	// The new probe sees alpha: the count restarts from zero.
	CHECK(comp_lazy_present_chain_update(&c, false) == COMP_LAZY_PRESENT_CHAIN_STAY);
	uint32_t n = 0;
	enum comp_lazy_present_chain_action a = COMP_LAZY_PRESENT_CHAIN_STAY;
	while (a == COMP_LAZY_PRESENT_CHAIN_STAY && n < 1000) {
		a = comp_lazy_present_chain_update(&c, true);
		n++;
	}
	CHECK(n == COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES);
}

TEST_CASE("lazy_present_chain carry_opaque: no-op off the composed chain, clamped to the dwell")
{
	struct comp_lazy_present_chain off = {};
	comp_lazy_present_chain_carry_opaque(&off, 4); // not engaged
	CHECK(off.opaque_run == 0);

	struct comp_lazy_present_chain c = {};
	comp_lazy_present_chain_engage(&c, 10);
	comp_lazy_present_chain_carry_opaque(&c, 50); // longer than the dwell: the dwell
	CHECK(c.opaque_run == 0);

	struct comp_lazy_present_chain f = {};
	comp_lazy_present_chain_engage(&f, 0);
	comp_lazy_present_chain_done(&f, COMP_LAZY_PRESENT_CHAIN_TO_OPAQUE, COMP_LAZY_PRESENT_CHAIN_FAILED);
	comp_lazy_present_chain_carry_opaque(&f, 4); // latched composed
	CHECK(f.opaque_run == 0);
	CHECK(comp_lazy_present_chain_update(&f, true) == COMP_LAZY_PRESENT_CHAIN_STAY);
}

/*
 * The window's content is the atlas AND the 2D plane composited over it. The
 * cases below drive the two policies as the hub does: read the plane's verdict,
 * decide the chain, then probe the plane if it changed.
 */

namespace {

struct Window
{
	struct comp_lazy_present_chain chain = {};
	struct comp_lazy_plane plane = {};
	int probes = 0;
	bool in_flight = false; //!< a probe is recorded, its verdict not read
	bool in_flight_see_through = false;

	Window()
	{
		comp_lazy_present_chain_engage(&chain, 10);
	}

	//! One woven frame; returns the switch it made. @p seq 0 = no 2D plane.
	enum comp_lazy_present_chain_action
	frame(bool atlas_opaque, uint64_t seq, bool plane_see_through, bool repaint = false)
	{
		if (in_flight) {
			in_flight = false;
			comp_lazy_plane_result(&plane, in_flight_see_through);
		}
		const bool opaque = comp_lazy_present_chain_content_opaque(atlas_opaque, seq != 0, &plane);
		const enum comp_lazy_present_chain_action a = repaint ? comp_lazy_present_chain_repaint(&chain, opaque)
		                                                      : comp_lazy_present_chain_update(&chain, opaque);
		comp_lazy_present_chain_done(&chain, a, COMP_LAZY_PRESENT_CHAIN_SWITCHED);
		const struct comp_lazy_plane_key key = {seq, 1, 1, 640, 480};
		if (seq != 0 && comp_lazy_plane_probe_due(&plane, &key)) {
			comp_lazy_plane_probe_recorded(&plane, &key);
			probes++;
			in_flight = true;
			in_flight_see_through = plane_see_through;
		}
		return a;
	}

	void
	run(int n, bool atlas_opaque, uint64_t seq, bool plane_see_through)
	{
		for (int i = 0; i < n; i++) {
			frame(atlas_opaque, seq, plane_see_through);
		}
	}
};

} // namespace

TEST_CASE("lazy_present_chain plane: opaque atlas with a see-through plane stays composed")
{
	Window w;
	w.run(1000, true, 7, true);
	CHECK(w.chain.composed);
	CHECK(w.probes == 1); // an unchanged plane is probed once
}

TEST_CASE("lazy_present_chain plane: opaque atlas with an opaque plane goes opaque")
{
	Window w;
	// One frame waits for the first verdict, then the normal dwell.
	w.run(10, true, 7, false);
	CHECK(w.chain.composed);
	CHECK(w.frame(true, 7, false) == COMP_LAZY_PRESENT_CHAIN_TO_OPAQUE);
	CHECK(w.probes == 1);
}

TEST_CASE("lazy_present_chain plane: the atlas still decides on its own")
{
	Window w;
	w.run(100, false, 7, false);
	CHECK(w.chain.composed);
	w.run(100, false, 0, false);
	CHECK(w.chain.composed);
}

TEST_CASE("lazy_present_chain plane: no verdict yet stays composed")
{
	struct comp_lazy_plane p = {};
	CHECK_FALSE(comp_lazy_present_chain_content_opaque(true, true, &p));
	CHECK(comp_lazy_present_chain_content_opaque(true, false, &p)); // no plane to judge
	struct comp_lazy_present_chain c = {};
	comp_lazy_present_chain_engage(&c, 10);
	CHECK(feed(c, comp_lazy_present_chain_content_opaque(true, true, &p), 1000, COMP_LAZY_PRESENT_CHAIN_SWITCHED) ==
	      0);
	CHECK(c.composed);
}

TEST_CASE("lazy_present_chain plane: turning see-through returns to composed on the verdict's frame")
{
	Window w;
	w.run(50, true, 7, false);
	REQUIRE_FALSE(w.chain.composed);

	SECTION("on an app frame")
	{
		w.frame(true, 8, true); // probed on the frame it changed
		CHECK(w.probes == 2);
		CHECK(w.frame(true, 8, true) == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	}
	SECTION("on a repaint, when the app stopped submitting")
	{
		w.frame(true, 8, true);
		CHECK(w.frame(true, 8, true, true) == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	}
	SECTION("opaque again, or gone: the opaque chain after a full dwell")
	{
		w.run(20, true, 8, true);
		REQUIRE(w.chain.composed);
		const uint64_t next = GENERATE(uint64_t(0), uint64_t(9));
		w.run(9, true, next, false);
		CHECK(w.chain.composed);
		w.run(3, true, next, false);
		CHECK_FALSE(w.chain.composed);
	}
}

TEST_CASE("lazy_present_chain plane: a plane first seen on the opaque chain goes composed until judged")
{
	Window w;
	w.run(50, true, 0, false);
	REQUIRE_FALSE(w.chain.composed);
	CHECK(w.frame(true, 7, false) == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
	w.run(20, true, 7, false);
	CHECK_FALSE(w.chain.composed);
	// It comes and goes, still opaque: no more switches.
	for (uint64_t i = 0; i < 100; i++) {
		CHECK(w.frame(true, i % 10 < 5 ? 0 : 100 + i, false) == COMP_LAZY_PRESENT_CHAIN_STAY);
	}
}

TEST_CASE("lazy_plane: an opaque plane that changes every frame is probed at the interval, and its last change too")
{
	// It turns see-through on its last change, at any phase of the interval.
	for (int frames = 100; frames < 100 + (int)COMP_LAZY_PLANE_PROBE_INTERVAL; frames++) {
		Window w;
		uint64_t seq = 1;
		for (int i = 0; i < frames; i++) {
			w.frame(true, seq++, false);
		}
		CHECK_FALSE(w.chain.composed);
		CHECK(w.probes <= frames / (int)COMP_LAZY_PLANE_PROBE_INTERVAL + 2);
		w.run((int)COMP_LAZY_PLANE_PROBE_INTERVAL + 1, true, seq, true);
		CHECK(w.chain.composed);
	}
}

TEST_CASE("lazy_plane: every input of the verdict asks for a new probe")
{
	const struct comp_lazy_plane_key k = {1, 2, 1, 640, 480};
	struct comp_lazy_plane p = {};
	CHECK(comp_lazy_plane_probe_due(&p, &k));
	CHECK(comp_lazy_plane_probe_due(&p, &k)); // not recorded: asked for again
	comp_lazy_plane_probe_recorded(&p, &k);
	CHECK_FALSE(comp_lazy_plane_probe_due(&p, &k));

	struct comp_lazy_plane_key n = k;
	SECTION("plane")
	{
		n.plane_seq++;
	}
	SECTION("mask")
	{
		n.mask_seq++;
	}
	SECTION("mask kind")
	{
		n.mask_kind++;
	}
	SECTION("width")
	{
		n.region_w++;
	}
	SECTION("height")
	{
		n.region_h++;
	}
	CHECK((n.plane_seq != k.plane_seq || n.mask_seq != k.mask_seq || n.mask_kind != k.mask_kind ||
	       n.region_w != k.region_w || n.region_h != k.region_h));
	CHECK(comp_lazy_plane_probe_due(&p, &n));
}

TEST_CASE("lazy_plane: a re-created probe keeps the verdict and probes again at once")
{
	const struct comp_lazy_plane_key k = {1, 2, 1, 640, 480};
	struct comp_lazy_plane p = {};
	comp_lazy_plane_probe_recorded(&p, &k);
	comp_lazy_plane_result(&p, false);
	comp_lazy_plane_reprobe(&p);
	CHECK(comp_lazy_present_chain_content_opaque(true, true, &p));
	CHECK(comp_lazy_plane_probe_due(&p, &k));
}
