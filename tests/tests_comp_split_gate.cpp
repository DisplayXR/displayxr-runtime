// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #918 Phase 3 — the output-device split's activation decision.
 * @ingroup tests
 *
 * Phase 3 flipped `DXR_WEAVE_ON_SCANOUT` from an opt-in to a kill switch, which
 * is the kind of change that is invisible until a user reports it. A default is
 * exactly the sort of thing that gets "tidied" back by a later refactor, so it
 * is pinned here rather than left to a hardware session to notice.
 *
 * `comp_split_gate_env_requested()` latches for process lifetime and so can only
 * ever be tested for ONE value; the unlatched
 * @ref comp_split_gate_parse_requested is what these exercise. None of this
 * needs a GPU — the gate deliberately owns no graphics types.
 */

#include "comp_split_gate.h"

#include "catch_amalgamated.hpp"

#include <stdlib.h>
#include <string.h>

static struct comp_split_luid
luid(uint32_t low, int32_t high)
{
	struct comp_split_luid l = {low, high};
	return l;
}

TEST_CASE("#918 Phase 3: the split is REQUESTED by default")
{
	SECTION("unset means allowed — the whole point of Phase 3")
	{
		CHECK(comp_split_gate_parse_requested(nullptr));
		CHECK(comp_split_gate_parse_requested(""));
	}

	SECTION("the documented false spellings kill it")
	{
		CHECK_FALSE(comp_split_gate_parse_requested("0"));
		CHECK_FALSE(comp_split_gate_parse_requested("f"));
		CHECK_FALSE(comp_split_gate_parse_requested("false"));
		CHECK_FALSE(comp_split_gate_parse_requested("FALSE"));
		CHECK_FALSE(comp_split_gate_parse_requested("n"));
		CHECK_FALSE(comp_split_gate_parse_requested("no"));
		CHECK_FALSE(comp_split_gate_parse_requested("NO"));
		CHECK_FALSE(comp_split_gate_parse_requested("off"));
		CHECK_FALSE(comp_split_gate_parse_requested("OFF"));
	}

	SECTION("=1 still means allowed, so no shipped script or doc changed meaning")
	{
		CHECK(comp_split_gate_parse_requested("1"));
		CHECK(comp_split_gate_parse_requested("true"));
		CHECK(comp_split_gate_parse_requested("yes"));
		CHECK(comp_split_gate_parse_requested("on"));
	}

	SECTION("'on' and 'off' share a leading character, so 'off' is matched whole")
	{
		// The bug this guards: a bare leading-character test reads 'o' and has
		// to pick one, and picking wrong turns the kill switch into a no-op.
		CHECK(comp_split_gate_parse_requested("on"));
		CHECK_FALSE(comp_split_gate_parse_requested("off"));
	}
}

TEST_CASE("#918: the gate always names a short reason when the split is off")
{
	struct comp_split_gate_inputs in = {};
	struct comp_split_gate_result out = {};

	SECTION("killed by env")
	{
		in.requested = false;
		comp_split_gate_evaluate(&in, &out);
		CHECK_FALSE(out.split_active);
		REQUIRE(out.short_reason != nullptr);
		CHECK(strcmp(out.short_reason, COMP_SPLIT_REASON_KILLED_BY_ENV) == 0);
	}

	SECTION("the caller's own eligibility verdict passes straight through")
	{
		in.requested = true;
		in.ineligible_reason = COMP_SPLIT_REASON_NO_HWND;
		comp_split_gate_evaluate(&in, &out);
		CHECK_FALSE(out.split_active);
		REQUIRE(out.short_reason != nullptr);
		CHECK(strcmp(out.short_reason, COMP_SPLIT_REASON_NO_HWND) == 0);
	}

	SECTION("an unresolvable scanout adapter is not silently a no-op")
	{
		in.requested = true;
		in.scanout_resolved = false;
		comp_split_gate_evaluate(&in, &out);
		CHECK_FALSE(out.split_active);
		REQUIRE(out.short_reason != nullptr);
		CHECK(strcmp(out.short_reason, COMP_SPLIT_REASON_SCANOUT_UNRESOLVABLE) == 0);
	}

	SECTION("same adapter is a no-op, and STILL reports a reason")
	{
		// The regression this pins: `reason` is deliberately "" here (there is
		// nothing for a human to read), and before Phase 3 that emptiness was
		// also the log's answer.
		in.requested = true;
		in.scanout_resolved = true;
		in.render_luid = luid(0x1234, 0);
		in.scanout_luid = luid(0x1234, 0);
		comp_split_gate_evaluate(&in, &out);
		CHECK_FALSE(out.split_active);
		CHECK(out.same_adapter);
		REQUIRE(out.reason != nullptr);
		CHECK(strcmp(out.reason, COMP_SPLIT_REASON_HANDLED) == 0);
		REQUIRE(out.short_reason != nullptr);
		CHECK(strcmp(out.short_reason, COMP_SPLIT_REASON_SAME_ADAPTER) == 0);
	}
}

/*
 * Covers BOTH Windows tiers by construction: the gate owns no graphics types
 * and the D3D11 and D3D12 compositors feed it the identical
 * `scanout_software` input from the identical `d3d_adapter_is_software_or_remote`
 * predicate, so there is nothing tier-shaped left to parameterise here.
 */
TEST_CASE("#1571: a SOFTWARE scanout adapter declines the ADR-039 same-adapter engage")
{
	// The env is latched per process and is the manual override in both
	// directions, so these sections only mean anything with it unset — which
	// is how ctest runs. Skip rather than assert a value the operator chose.
	if (getenv("DXR_SPLIT_SAME_ADAPTER") != nullptr) {
		SUCCEED("DXR_SPLIT_SAME_ADAPTER is set — the override, not the default, is under test");
		return;
	}

	struct comp_split_gate_inputs in = {};
	struct comp_split_gate_result out = {};
	in.requested = true;
	in.scanout_resolved = true;
	in.allow_same_adapter = true; // the accepted ADR-039 default

	SECTION("same adapter + real GPU still ENGAGES — a real GPU is unaffected")
	{
		in.render_luid = luid(0x1234, 0);
		in.scanout_luid = luid(0x1234, 0);
		in.scanout_software = false;
		comp_split_gate_evaluate(&in, &out);
		CHECK(out.split_active);
		CHECK(out.same_adapter);
	}

	SECTION("same adapter + software rasterizer DECLINES, and names why")
	{
		in.render_luid = luid(0x1234, 0);
		in.scanout_luid = luid(0x1234, 0);
		in.scanout_software = true;
		comp_split_gate_evaluate(&in, &out);
		CHECK_FALSE(out.split_active);
		CHECK(out.same_adapter);
		// Not a failure: the caller logs its own line, so no fallback WARN.
		REQUIRE(out.reason != nullptr);
		CHECK(strcmp(out.reason, COMP_SPLIT_REASON_HANDLED) == 0);
		REQUIRE(out.short_reason != nullptr);
		CHECK(strcmp(out.short_reason, COMP_SPLIT_REASON_SOFTWARE_SCANOUT) == 0);
	}

	SECTION("a CROSS-adapter box is untouched by the software flag")
	{
		// The flag is only ever read on the same-adapter branch: when the
		// panel is on another adapter the split's original purpose — moving
		// the copy — still holds, whatever that adapter is.
		in.render_luid = luid(0x1234, 0);
		in.scanout_luid = luid(0x5678, 0);
		in.scanout_software = true;
		comp_split_gate_evaluate(&in, &out);
		CHECK(out.split_active);
		CHECK_FALSE(out.same_adapter);
	}
}

TEST_CASE("#918: differing adapters engage the split, with nothing left to report")
{
	struct comp_split_gate_inputs in = {};
	struct comp_split_gate_result out = {};

	in.requested = true;
	in.scanout_resolved = true;
	in.render_luid = luid(0x1234, 0);
	in.scanout_luid = luid(0x5678, 0);
	comp_split_gate_evaluate(&in, &out);

	CHECK(out.split_active);
	CHECK_FALSE(out.same_adapter);
	CHECK(out.reason == nullptr);
	CHECK(out.short_reason == nullptr);
	// The output half belongs on the SCANOUT adapter — the one sentence of
	// ADR-037 §1 the gate is responsible for.
	CHECK(comp_split_luid_equal(out.out_adapter_luid, in.scanout_luid));
}

TEST_CASE("#918: a NULL input block is the kill switch, not a crash")
{
	struct comp_split_gate_result out = {};
	comp_split_gate_evaluate(nullptr, &out);
	CHECK_FALSE(out.split_active);
	REQUIRE(out.short_reason != nullptr);
	CHECK(strcmp(out.short_reason, COMP_SPLIT_REASON_KILLED_BY_ENV) == 0);
}

TEST_CASE("#2375: the tri-state setting policy shared by DXR_HUB and the D3D12 hybrid reroute")
{
	CHECK(comp_split_gate_parse_setting_policy(nullptr) == COMP_SPLIT_GATE_SETTING_DEFAULT);
	CHECK(comp_split_gate_parse_setting_policy("") == COMP_SPLIT_GATE_SETTING_DEFAULT);
	for (const char *v : {"0", "f", "false", "n", "no", "off", "OFF"}) {
		INFO(v);
		CHECK(comp_split_gate_parse_setting_policy(v) == COMP_SPLIT_GATE_SETTING_DISABLED);
	}
	// FORCED is any non-false value, not just "1".
	for (const char *v : {"1", "on", "true", "yes", "2"}) {
		INFO(v);
		CHECK(comp_split_gate_parse_setting_policy(v) == COMP_SPLIT_GATE_SETTING_FORCED);
	}
}

/*
 * ADR-047 Amendment 11: the output adapter follows the window's screen.
 */

static struct comp_placement_inputs
placement_base(void)
{
	struct comp_placement_inputs in = {};
	in.follow = true;
	in.split_requested = true;
	in.adapters_distinct = true;
	in.render_luid = 0x12f97; // discrete
	in.current_out_luid = 0x123b7; // integrated: split engaged for the panel
	in.majority_luid = 0x123b7;
	return in;
}

TEST_CASE("ADR-047 A11: a window on the screen its output adapter scans out stays put")
{
	struct comp_placement_inputs in = placement_base();
	struct comp_placement_result out = {};
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_KEEP);
	CHECK(out.target_luid == 0);
	CHECK_FALSE(out.deferred);
	REQUIRE(out.reason != nullptr);
}

TEST_CASE("ADR-047 A11: a window moved to a screen on the render adapter moves home")
{
	struct comp_placement_inputs in = placement_base();
	in.majority_luid = in.render_luid;
	struct comp_placement_result out = {};
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_MOVE_TO_RENDER);
	CHECK(out.target_luid == in.render_luid);
	CHECK(strcmp(out.reason, COMP_PLACEMENT_REASON_WINDOW_SCREEN_IS_RENDER) == 0);
}

TEST_CASE("ADR-047 A11: a window moved to a screen on another adapter asks for that adapter")
{
	struct comp_placement_inputs in = placement_base();
	// Not split (output side on the render adapter), window now on the integrated screen.
	in.current_out_luid = in.render_luid;
	in.majority_luid = 0x123b7;
	struct comp_placement_result out = {};
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_MOVE_TO_ADAPTER);
	CHECK(out.target_luid == 0x123b7);
	CHECK(strcmp(out.reason, COMP_PLACEMENT_REASON_WINDOW_SCREEN_ADAPTER) == 0);

	// A third adapter is neither the render adapter nor the current one.
	in.current_out_luid = 0x123b7;
	in.majority_luid = 0x55555;
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_MOVE_TO_ADAPTER);
	CHECK(out.target_luid == 0x55555);
}

TEST_CASE("ADR-047 A11: everything that means 'as before' answers KEEP")
{
	struct comp_placement_result out = {};

	comp_placement_evaluate(nullptr, &out);
	CHECK(out.verdict == COMP_PLACEMENT_KEEP);
	REQUIRE(out.reason != nullptr);

	SECTION("DXR_WEAVE_FOLLOW_SCREEN=0")
	{
		struct comp_placement_inputs in = placement_base();
		in.majority_luid = in.render_luid;
		in.follow = false;
		comp_placement_evaluate(&in, &out);
		CHECK(out.verdict == COMP_PLACEMENT_KEEP);
		CHECK(strcmp(out.reason, COMP_SPLIT_REASON_KILLED_BY_ENV) == 0);
	}
	SECTION("DXR_WEAVE_ON_SCANOUT=0 stays an override")
	{
		struct comp_placement_inputs in = placement_base();
		in.current_out_luid = in.render_luid;
		in.split_requested = false;
		comp_placement_evaluate(&in, &out);
		CHECK(out.verdict == COMP_PLACEMENT_KEEP);
	}
	SECTION("one scanout adapter on the desktop")
	{
		struct comp_placement_inputs in = placement_base();
		in.majority_luid = in.render_luid;
		in.adapters_distinct = false;
		comp_placement_evaluate(&in, &out);
		CHECK(out.verdict == COMP_PLACEMENT_KEEP);
		CHECK(strcmp(out.reason, COMP_SPLIT_REASON_SAME_ADAPTER) == 0);
	}
	SECTION("an unknown screen adapter, output adapter or render adapter")
	{
		struct comp_placement_inputs in = placement_base();
		in.majority_luid = 0;
		comp_placement_evaluate(&in, &out);
		CHECK(out.verdict == COMP_PLACEMENT_KEEP);

		in = placement_base();
		in.majority_luid = in.render_luid;
		in.current_out_luid = 0;
		comp_placement_evaluate(&in, &out);
		CHECK(out.verdict == COMP_PLACEMENT_KEEP);

		in = placement_base();
		in.majority_luid = in.render_luid;
		in.render_luid = 0;
		comp_placement_evaluate(&in, &out);
		CHECK(out.verdict == COMP_PLACEMENT_KEEP);
	}
}

TEST_CASE("ADR-047 A11: the minimum interval defers a second move, it does not drop it")
{
	struct comp_placement_inputs in = placement_base();
	in.majority_luid = in.render_luid;
	in.min_interval_ns = 2000000000ull;
	in.last_change_ns = 10000000000ull;
	in.now_ns = in.last_change_ns + 500000000ull;
	struct comp_placement_result out = {};
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_KEEP);
	CHECK(out.deferred);

	in.now_ns = in.last_change_ns + in.min_interval_ns;
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_MOVE_TO_RENDER);
	CHECK_FALSE(out.deferred);

	// Never changed before: no interval to wait out.
	in.last_change_ns = 0;
	in.now_ns = 1;
	comp_placement_evaluate(&in, &out);
	CHECK(out.verdict == COMP_PLACEMENT_MOVE_TO_RENDER);
}
