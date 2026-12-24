// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Who may publish a per-region 3D wish from the weave path in the D3D11
 *        service, and when a published one is taken back (#3100).
 *
 * WHAT IS PINNED
 * --------------
 * service_weave_publish_wish() in comp_d3d11_service.cpp asks
 * comp_override_wish_may_publish() on every weave submit, and
 * service_override_wish_reconcile() asks comp_override_wish_must_withdraw()
 * on every render tick while a workspace controller is attached. This suite
 * compiles the same header; there is no second copy of the rule.
 *
 * The bug: with a controller attached, the publish was refused for every
 * client, the one holding the foreground override included. Its own display
 * processor then never got a 3D request. The cases marked "#3100" fail against
 * that old rule (`workspace_mode` alone refuses).
 *
 * The end-to-end shape (a workspace controller, a weave present-owner in the
 * foreground, a tracked panel) needs hardware; it is a tester check.
 */

#include "catch_amalgamated.hpp"

#include "comp_override_wish_policy.h"

namespace {

//! One weave client across render ticks and submits, as the service tracks it.
struct client
{
	bool wish_standing = false;
	int publishes = 0;
	int withdrawals = 0;

	//! One weave submit (service_weave_publish_wish).
	bool
	submit(bool workspace, bool holds_override, bool focused, bool have_dp = true, bool dp_is_own = true)
	{
		comp_override_wish_state s{};
		s.workspace_mode = workspace;
		s.holds_override = holds_override;
		s.focused = focused;
		s.have_dp = have_dp;
		s.dp_is_own = dp_is_own;
		if (!comp_override_wish_may_publish(&s)) {
			return false;
		}
		wish_standing = true;
		publishes++;
		return true;
	}

	//! One render tick (service_override_wish_reconcile).
	bool
	tick(bool workspace, bool holds_override)
	{
		if (!comp_override_wish_must_withdraw(wish_standing, workspace, holds_override)) {
			return false;
		}
		wish_standing = false;
		withdrawals++;
		return true;
	}
};

} // namespace

TEST_CASE("override_wish: no controller — the focused client publishes, as before")
{
	client c;
	CHECK(c.submit(/*workspace*/ false, /*override*/ false, /*focused*/ true));
	CHECK_FALSE(c.submit(false, false, /*focused*/ false));
	// holds_override means nothing without a controller.
	CHECK_FALSE(c.submit(false, /*override*/ true, /*focused*/ false));
	// The panel display processor is a valid target without a controller.
	CHECK(c.submit(false, false, true, /*have_dp*/ true, /*dp_is_own*/ false));
}

TEST_CASE("override_wish: no display processor — never")
{
	client c;
	CHECK_FALSE(c.submit(false, false, true, /*have_dp*/ false, false));
	CHECK_FALSE(c.submit(true, true, true, /*have_dp*/ false, false));
	CHECK_FALSE(comp_override_wish_may_publish(nullptr));
}

TEST_CASE("override_wish: #3100 the override client publishes under a controller")
{
	client c;
	CHECK(c.submit(/*workspace*/ true, /*override*/ true, /*focused*/ false));
	CHECK(c.wish_standing);
}

TEST_CASE("override_wish: every other client stays blocked under a controller")
{
	client c;
	// Focus is the default policy's word; under a controller it grants nothing.
	CHECK_FALSE(c.submit(/*workspace*/ true, /*override*/ false, /*focused*/ true));
	CHECK_FALSE(c.submit(true, false, false));
	CHECK_FALSE(c.wish_standing);
}

TEST_CASE("override_wish: under a controller only the client's own display processor")
{
	client c;
	// The shared panel display processor is the controller's.
	CHECK_FALSE(c.submit(/*workspace*/ true, /*override*/ true, false, /*have_dp*/ true, /*dp_is_own*/ false));
	CHECK_FALSE(c.wish_standing);
}

TEST_CASE("override_wish: #3100 withdrawn when the override ends")
{
	client c;
	REQUIRE(c.submit(true, true, false));
	// Still in front: nothing to take back, tick after tick.
	CHECK_FALSE(c.tick(/*workspace*/ true, /*override*/ true));
	CHECK_FALSE(c.tick(true, true));
	// The workspace is in front again.
	CHECK(c.tick(true, /*override*/ false));
	CHECK_FALSE(c.wish_standing);
	// Once, not per tick.
	CHECK_FALSE(c.tick(true, false));
	CHECK(c.withdrawals == 1);
}

TEST_CASE("override_wish: #3100 withdrawn when the override moves to another client")
{
	client a, b;
	REQUIRE(a.submit(true, true, false));
	// The override moves from a to b.
	CHECK(a.tick(true, /*override*/ false));
	CHECK(b.submit(true, /*override*/ true, false));
	CHECK_FALSE(b.tick(true, true));
	// a may not publish again while b holds it.
	CHECK_FALSE(a.submit(true, false, false));
	CHECK(a.withdrawals == 1);
	CHECK(b.withdrawals == 0);
}

TEST_CASE("override_wish: #3100 Alt+Tab back and forth — one publish edge and one withdrawal per round")
{
	client c;
	for (int round = 0; round < 4; round++) {
		REQUIRE(c.submit(true, true, false));
		CHECK_FALSE(c.tick(true, true));
		CHECK(c.tick(true, false));
		CHECK_FALSE(c.submit(true, false, false));
		CHECK_FALSE(c.tick(true, false));
	}
	CHECK(c.withdrawals == 4);
	CHECK_FALSE(c.wish_standing);
}

TEST_CASE("override_wish: a controller starts over a standing wish — withdrawn")
{
	client c;
	// Published under the default policy, then a controller attaches and the
	// client is not in front.
	REQUIRE(c.submit(/*workspace*/ false, false, /*focused*/ true));
	CHECK(c.tick(/*workspace*/ true, /*override*/ false));
	CHECK_FALSE(c.wish_standing);
}

TEST_CASE("override_wish: a controller starts and the client is in front — kept")
{
	client c;
	REQUIRE(c.submit(false, false, true));
	CHECK_FALSE(c.tick(/*workspace*/ true, /*override*/ true));
	CHECK(c.wish_standing);
}

TEST_CASE("override_wish: the controller leaves mid-override — the default policy is untouched")
{
	client c;
	REQUIRE(c.submit(true, true, false));
	// No controller: this rule never withdraws, whoever is focused.
	CHECK_FALSE(c.tick(/*workspace*/ false, /*override*/ false));
	CHECK_FALSE(c.tick(false, true));
	CHECK(c.wish_standing);
	CHECK(c.withdrawals == 0);
}

TEST_CASE("override_wish: nothing standing — nothing to withdraw")
{
	CHECK_FALSE(comp_override_wish_must_withdraw(false, true, false));
	CHECK_FALSE(comp_override_wish_must_withdraw(false, true, true));
	CHECK_FALSE(comp_override_wish_must_withdraw(false, false, false));
}

TEST_CASE("override_wish: a display processor without a per-region wish is asked whole, once per override")
{
	comp_override_wish_state s{};
	s.workspace_mode = true;
	s.holds_override = true;
	s.have_dp = true;
	s.dp_is_own = true;
	bool asked = false;
	int asks = 0;
	for (int round = 0; round < 3; round++) {
		for (int submit = 0; submit < 5; submit++) {
			if (comp_override_wish_must_ask_whole_panel(&s, asked)) {
				asked = true;
				asks++;
			}
			CHECK_FALSE(comp_override_wish_must_withdraw(asked, true, true));
		}
		// The workspace is in front again: this request is taken back too,
		// although no mask was ever published.
		CHECK(comp_override_wish_must_withdraw(asked, true, false));
		asked = false;
	}
	CHECK(asks == 3);
}

TEST_CASE("override_wish: whole-panel ask is for the override client on its own display processor only")
{
	comp_override_wish_state s{};
	s.workspace_mode = true;
	s.holds_override = true;
	s.have_dp = true;
	s.dp_is_own = false; // the shared panel one is the controller's
	CHECK_FALSE(comp_override_wish_must_ask_whole_panel(&s, false));
	s.dp_is_own = true;
	s.holds_override = false;
	s.focused = true;
	CHECK_FALSE(comp_override_wish_must_ask_whole_panel(&s, false));
	// Without a controller weave_force_3d_if_needed does it.
	s.workspace_mode = false;
	CHECK_FALSE(comp_override_wish_must_ask_whole_panel(&s, false));
	CHECK_FALSE(comp_override_wish_must_ask_whole_panel(nullptr, false));
}
