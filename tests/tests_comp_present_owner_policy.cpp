// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Which clients of the D3D11 service are weave present-owners, whose
 *        windows the service must leave alone (#3100, #1323).
 *
 * WHAT IS PINNED
 * --------------
 * The re-park of stray windows, the park on a focus change, the enroller and the
 * activate sweep in comp_d3d11_service.cpp all ask comp_client_is_present_owner()
 * through client_is_present_owner(). This suite compiles the same header.
 *
 * That the four sites run in the gap between "client created" and "window bound"
 * needs a service, a controller and a browser; it is a hardware check, not a ctest.
 */

#include "catch_amalgamated.hpp"

#include "comp_present_owner_policy.h"

TEST_CASE("#3100: a declared present-owner counts before it binds its window")
{
	CHECK(comp_client_is_present_owner(true, false));
}

TEST_CASE("a present-owner stays one after the bind")
{
	CHECK(comp_client_is_present_owner(true, true));
}

TEST_CASE("a bound weave window counts without the class")
{
	CHECK(comp_client_is_present_owner(false, true));
}

TEST_CASE("an ordinary client is not a present-owner, so its window is still parked")
{
	CHECK_FALSE(comp_client_is_present_owner(false, false));
}
