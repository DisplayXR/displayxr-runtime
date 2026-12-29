// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief The D3D11 service checks the panel lease again when it applies a queued
 *        2D / 3D request, and merges only with the newest one (browser-pvt#473).
 *
 * service_ws_cmd_apply() and service_ws_cmd_push() in comp_d3d11_service.cpp ask
 * the two functions below; this suite compiles the same header. The small queue
 * here follows the same push and drain order.
 */

#include "catch_amalgamated.hpp"

#include "comp_mode_lease_policy.h"

#include <vector>

namespace {

constexpr uint32_t KEEP_MODE = UINT32_MAX;

comp_mode_lease_state
lease_state(bool want_3d)
{
	comp_mode_lease_state s = {};
	s.lease_required = true;
	s.requester_alive = true;
	s.want_3d = want_3d;
	return s;
}

//! The panel, its holder and the queue between them.
struct panel
{
	std::vector<comp_mode_transition_key> queue;
	const void *holder = nullptr;
	const void *gone = nullptr;
	bool survivor_wants_3d = false;
	bool is_3d = true;
	int applied_2d = 0;

	void
	push(const void *who, bool want_3d, bool lease_required)
	{
		const comp_mode_transition_key next = {who, KEEP_MODE, want_3d, false, lease_required};
		if (!queue.empty()) {
			const comp_mode_merge m = comp_mode_transition_merge(&queue.back(), &next);
			if (m == COMP_MODE_MERGE_KEEP_UNCONDITIONAL) {
				queue.back().lease_required = false;
			}
			if (m != COMP_MODE_MERGE_NONE) {
				return;
			}
		}
		queue.push_back(next);
	}

	void
	drain()
	{
		for (const auto &q : queue) {
			comp_mode_lease_state s = lease_state(q.want_3d);
			s.lease_required = q.lease_required;
			s.have_holder = holder != nullptr;
			s.requester_is_holder = holder != nullptr && holder == q.requester;
			s.requester_alive = q.requester != gone;
			s.survivor_wants_3d = survivor_wants_3d;
			if (comp_mode_lease_check(&s) != COMP_MODE_LEASE_APPLY) {
				continue;
			}
			is_3d = q.want_3d;
			applied_2d += q.want_3d ? 0 : 1;
		}
		queue.clear();
	}
};

const int A = 0, B = 0;

} // namespace

TEST_CASE("mode lease: the holder's own request is applied", "[mode_lease]")
{
	for (bool want_3d : {false, true}) {
		comp_mode_lease_state s = lease_state(want_3d);
		s.have_holder = true;
		s.requester_is_holder = true;
		CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_APPLY);
	}
}

TEST_CASE("mode lease: a request whose lease moved is dropped", "[mode_lease]")
{
	for (bool want_3d : {false, true}) {
		for (bool alive : {false, true}) {
			comp_mode_lease_state s = lease_state(want_3d);
			s.have_holder = true;
			s.requester_alive = alive;
			CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_DROP_MOVED);
		}
	}
}

TEST_CASE("mode lease: a workspace controller owns the mode", "[mode_lease]")
{
	comp_mode_lease_state s = lease_state(false);
	s.workspace_mode = true;
	s.have_holder = true;
	s.requester_is_holder = true;
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_DROP_WORKSPACE);
}

TEST_CASE("mode lease: the runtime's own transitions never need it", "[mode_lease]")
{
	comp_mode_lease_state s = {};
	s.workspace_mode = true;
	s.have_holder = true;
	s.survivor_wants_3d = true;
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_APPLY);
}

TEST_CASE("mode lease: with nobody on the panel a live client's 2D still lands", "[mode_lease]")
{
	comp_mode_lease_state s = lease_state(false);
	s.survivor_wants_3d = true; // only read for a client that is gone
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_APPLY);
}

TEST_CASE("mode lease: a client that is gone", "[mode_lease]")
{
	comp_mode_lease_state s = lease_state(false);
	s.requester_alive = false;
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_APPLY); // the last client's 2D

	s.survivor_wants_3d = true;
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_DROP_REQUESTER_GONE);

	s.have_holder = true; // already leaving, its slot not given up yet
	s.requester_is_holder = true;
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_DROP_REQUESTER_GONE);

	s = lease_state(true); // nobody would take a dead client's 3D back
	s.requester_alive = false;
	CHECK(comp_mode_lease_check(&s) == COMP_MODE_LEASE_DROP_REQUESTER_GONE);
}

TEST_CASE("mode lease: closing the window in 3D gives no 2D under the next one", "[mode_lease]")
{
	panel p;
	p.push(&A, false, true); // A's last 2D
	p.gone = &A;             // A closes; the unregister pass drains with no holder
	p.survivor_wants_3d = true;
	p.drain();
	p.holder = &B; // B takes the panel and its wish is re-armed
	p.push(&B, true, false);
	p.drain();
	CHECK(p.is_3d);
	CHECK(p.applied_2d == 0);
}

TEST_CASE("mode lease: a late 2D behind the new holder's 3D does not stay", "[mode_lease]")
{
	panel p;
	p.holder = &B;
	p.push(&B, true, false);
	p.push(&A, false, true); // A's focus state lags the slot table
	p.drain();
	CHECK(p.is_3d);
}

TEST_CASE("mode lease: the failsafe's 2D survives a merge with a dropped request", "[mode_lease]")
{
	panel p;
	p.holder = &B;
	p.push(&A, false, true);
	p.push(&A, false, false); // the teardown failsafe
	CHECK(p.queue.size() == 1);
	p.drain();
	CHECK_FALSE(p.is_3d);
}

TEST_CASE("mode lease: the last request queued is the last one applied", "[mode_lease]")
{
	panel p;
	p.push(&B, true, false);
	p.push(&B, false, false);
	p.push(&B, true, false); // must not merge into the first
	CHECK(p.queue.size() == 3);
	p.drain();
	CHECK(p.is_3d);

	p.push(&A, true, true);
	p.push(&A, true, true);
	CHECK(p.queue.size() == 1);
	p.push(&B, true, true); // another client's request stands on its own lease
	CHECK(p.queue.size() == 2);
}
