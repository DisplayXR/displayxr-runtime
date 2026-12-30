// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief When the D3D11 service's render thread replays a display mode request
 *        that was denied NOT_FOCUSED.
 *
 * WHAT IS PINNED
 * --------------
 * pipeline_replay_denied_request() in comp_d3d11_service.cpp asks
 * comp_mode_denied_request_replay() on every render tick, for the client in the
 * focused slot. This suite compiles the same header.
 *
 * That a browser's first hardware 3D request arrives between the render
 * thread's focus decision and the IPC layer's copy of it needs a service, a
 * browser and a panel; it is a hardware check, not a ctest.
 */

#include "catch_amalgamated.hpp"

#include "comp_mode_request_policy.h"

TEST_CASE("a request denied while the slot table already names the client is replayed")
{
	// The measured case: focus decided, hardware 3D asked 2 ms later, denied.
	CHECK(comp_mode_denied_request_replay(true, false, true, -1, 1));
	// A content mode alone, and a hardware 2D, are wishes too.
	CHECK(comp_mode_denied_request_replay(true, false, true, 1, -1));
	CHECK(comp_mode_denied_request_replay(true, false, true, -1, 0));
	CHECK(comp_mode_denied_request_replay(true, false, true, 1, 1));
}

TEST_CASE("nothing is replayed without a denial")
{
	CHECK_FALSE(comp_mode_denied_request_replay(false, false, true, -1, 1));
	CHECK_FALSE(comp_mode_denied_request_replay(false, false, true, 1, 1));
}

TEST_CASE("a client that does not hold the panel waits for the focus re-arm")
{
	CHECK_FALSE(comp_mode_denied_request_replay(true, false, false, -1, 1));
	// ...and keeps its flag until then.
	CHECK_FALSE(comp_mode_denied_request_forget(true, false, false, -1, 1));
	CHECK_FALSE(comp_mode_denied_request_forget(true, false, false, -1, -1));
}

TEST_CASE("under a workspace controller the render thread replays nothing")
{
	CHECK_FALSE(comp_mode_denied_request_replay(true, true, true, -1, 1));
	CHECK_FALSE(comp_mode_denied_request_forget(true, true, true, -1, -1));
}

TEST_CASE("a denial with no wish left is forgotten, not replayed")
{
	CHECK_FALSE(comp_mode_denied_request_replay(true, false, true, -1, -1));
	CHECK(comp_mode_denied_request_forget(true, false, true, -1, -1));
	// A wish stands: replayed, so not forgotten here.
	CHECK_FALSE(comp_mode_denied_request_forget(true, false, true, -1, 1));
	CHECK_FALSE(comp_mode_denied_request_forget(false, false, true, -1, -1));
}
