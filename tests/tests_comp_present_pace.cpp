// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Frame-latency slots of the D3D11 service belong to a chain
 *         generation, not to a swap chain address.
 * @ingroup tests
 *
 * The render thread waits on a chain's waitable without the render mutex, so a
 * client can release and re-create the chain meanwhile, and the new chain may
 * get the old one's address. A present on a slot the new chain never gave keeps
 * its queue one frame deeper for good. The model chain below counts slots the
 * way DXGI's waitable does, so the cases check that count, not only the answers.
 */

#include "comp_present_pace.h"

#include "catch_amalgamated.hpp"

//! A chain as the pacer sees it: an address, a generation and free slots (depth 1).
struct model_chain
{
	const void *address;
	uint64_t gen;
	int slots = 1;

	bool
	wait()
	{
		if (slots == 0) {
			return false;
		}
		slots--;
		return true;
	}

	//! A present retires and its slot comes back.
	void
	present_and_retire()
	{
		slots++;
	}
};

//! What the service's present site does: the token first, then its own probe.
static bool
present(struct comp_present_pace *p, model_chain *c)
{
	if (!comp_present_pace_spend(p, c->gen) && !c->wait()) {
		return false;
	}
	c->present_and_retire();
	return true;
}

static const int ADDRESS = 0;

TEST_CASE("present pace: a slot is spent once, on the chain it was won on")
{
	struct comp_present_pace p = {};
	model_chain a = {&ADDRESS, 1};

	CHECK(comp_present_pace_wait_begin(&p) == 0); // nothing published
	comp_present_pace_publish(&p, a.gen);
	const uint64_t gen = comp_present_pace_wait_begin(&p);
	REQUIRE(gen == a.gen);
	CHECK(comp_present_pace_wait_end(&p, gen, a.wait()) == COMP_PRESENT_PACE_STORED);
	CHECK_FALSE(comp_present_pace_spend(&p, 0)); // a chain without a generation never matches
	CHECK_FALSE(comp_present_pace_spend(&p, 2));
	CHECK(present(&p, &a));
	CHECK(a.slots == 1);
	CHECK_FALSE(comp_present_pace_spend(&p, a.gen));
}

TEST_CASE("present pace: a timeout keeps an unspent token")
{
	struct comp_present_pace p = {};
	comp_present_pace_publish(&p, 1);
	CHECK(comp_present_pace_wait_end(&p, comp_present_pace_wait_begin(&p), true) == COMP_PRESENT_PACE_STORED);
	CHECK(comp_present_pace_wait_end(&p, comp_present_pace_wait_begin(&p), false) == COMP_PRESENT_PACE_TIMEOUT);
	CHECK(comp_present_pace_spend(&p, 1));
}

TEST_CASE("present pace: chain re-created at the same address")
{
	struct comp_present_pace p = {};
	model_chain old_chain = {&ADDRESS, 7};
	model_chain new_chain = {&ADDRESS, 8};
	REQUIRE(old_chain.address == new_chain.address);
	comp_present_pace_publish(&p, old_chain.gen);

	SECTION("the token was stored before the release")
	{
		const uint64_t gen = comp_present_pace_wait_begin(&p);
		CHECK(comp_present_pace_wait_end(&p, gen, old_chain.wait()) == COMP_PRESENT_PACE_STORED);
		comp_present_pace_release(&p, old_chain.gen);
	}
	SECTION("the wait was parked across the release")
	{
		const uint64_t gen = comp_present_pace_wait_begin(&p);
		comp_present_pace_release(&p, old_chain.gen);
		CHECK(comp_present_pace_wait_end(&p, gen, old_chain.wait()) == COMP_PRESENT_PACE_REFUSED);
	}
	SECTION("the wait was parked across the release and the new chain's publish")
	{
		const uint64_t gen = comp_present_pace_wait_begin(&p);
		comp_present_pace_release(&p, old_chain.gen);
		comp_present_pace_publish(&p, new_chain.gen);
		CHECK(comp_present_pace_wait_end(&p, gen, old_chain.wait()) == COMP_PRESENT_PACE_REFUSED);
		CHECK(p.target == new_chain.gen);
	}
	SECTION("a token that slipped past the release still never matches")
	{
		p.token = old_chain.gen;
	}

	CHECK_FALSE(comp_present_pace_spend(&p, new_chain.gen));
	// The new chain presents on its own slot, and its depth stays 1.
	CHECK(present(&p, &new_chain));
	CHECK(new_chain.slots == 1);
}

TEST_CASE("present pace: releasing another chain changes nothing")
{
	struct comp_present_pace p = {};
	comp_present_pace_publish(&p, 1);
	const uint64_t gen = comp_present_pace_wait_begin(&p);
	comp_present_pace_release(&p, 2);
	comp_present_pace_release(&p, 0);
	CHECK(comp_present_pace_wait_end(&p, gen, true) == COMP_PRESENT_PACE_STORED);
	CHECK(comp_present_pace_spend(&p, 1));
}

TEST_CASE("present pace: a focus change hands the slot back to its chain")
{
	struct comp_present_pace p = {};
	comp_present_pace_publish(&p, 1);
	const uint64_t gen = comp_present_pace_wait_begin(&p);

	// Focus moves to chain 2 during the wait: chain 1 is alive, its slot counts.
	comp_present_pace_publish(&p, 2);
	CHECK(comp_present_pace_wait_end(&p, gen, true) == COMP_PRESENT_PACE_STORED);
	CHECK_FALSE(comp_present_pace_spend(&p, 2));
	CHECK(comp_present_pace_take_foreign(&p) == 1);
	CHECK(comp_present_pace_take_foreign(&p) == 0);

	// The token of the chain paced on now is not foreign.
	CHECK(comp_present_pace_wait_end(&p, comp_present_pace_wait_begin(&p), true) == COMP_PRESENT_PACE_STORED);
	CHECK(comp_present_pace_take_foreign(&p) == 0);
	CHECK(comp_present_pace_spend(&p, 2));
}
