// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_lift viewpoint policy (ADR-048): rebase, rig factors, axis
 *         mask, clamp and the per-stream recenter filter.
 *
 * What must hold:
 *  - the defaults keep v1's X-only look-around for the first second;
 *  - ipd / parallax follow the display-rig steps 1a / 1b;
 *  - masked axes are pinned (y = 0, z = nominal) and the clamp bounds x / y;
 *  - EASE_BACK: nothing moves before the hold; after it the camera returns
 *    to the scene camera origin with the time constant, independent of the
 *    frame rate, and new head motion gives temporary look-around;
 *  - a reset (stream create / tracking loss) forgets the filter.
 */

#include "catch_amalgamated.hpp"

#include "util/u_lift_viewpoint.h"

#include <cmath>

namespace {

constexpr uint64_t kMs = 1000ull * 1000ull;
constexpr float kNz = 0.6f;

//! A symmetric eye pair around midpoint (x, y, z), 64 mm apart.
void
pair(float x, float y, float z, float out[6])
{
	out[0] = x - 0.032f;
	out[1] = y;
	out[2] = z;
	out[3] = x + 0.032f;
	out[4] = y;
	out[5] = z;
}

//! Run the policy at a fixed midpoint for @p seconds at @p hz; returns the last rendered midpoint x.
float
run(const u_lift_view_control &vc, u_lift_recenter &r, float x, float seconds, float hz, uint64_t &t)
{
	float in[6], out[6], mid[3] = {};
	pair(x, 0.0f, kNz, in);
	const int steps = (int)std::lround(seconds * hz);
	const uint64_t dt = (uint64_t)(1e9 / hz);
	for (int i = 0; i < steps; i++) {
		t += dt;
		u_lift_viewpoint_apply(&vc, &r, kNz, t, in, 2, out, nullptr, mid);
	}
	return mid[0];
}

} // namespace

TEST_CASE("lift viewpoint: rebase subtracts the rect centre", "[lift_viewpoint]")
{
	float p[6] = {0.10f, 0.02f, 0.6f, 0.164f, 0.02f, 0.6f};
	const float centre[3] = {0.10f, 0.02f, 0.0f};
	u_lift_viewpoint_rebase(p, 2, centre);
	CHECK(p[0] == Catch::Approx(0.0f).margin(1e-6));
	CHECK(p[3] == Catch::Approx(0.064f));
	CHECK(p[1] == Catch::Approx(0.0f).margin(1e-6));
	CHECK(p[2] == Catch::Approx(0.6f));
}

TEST_CASE("lift viewpoint: a letterbox crop's active area is the rect", "[lift_viewpoint]")
{
	// Pillarbox: 3:2 (columns 150..1770 of 1920) in a 0.344 x 0.1935 m rect.
	float c[3] = {0.01f, -0.02f, 0.0f};
	float w = 0.344f, h = 0.1935f;
	const float pillar[4] = {150.0f / 1920.0f, 0.0f, 1770.0f / 1920.0f, 1.0f};
	u_lift_rect_active(c, &w, &h, pillar);
	CHECK(w == Catch::Approx(0.344f * 1620.0f / 1920.0f));
	CHECK(h == Catch::Approx(0.1935f));
	CHECK(c[0] == Catch::Approx(0.01f)); // centred crop: the centre stays
	CHECK(c[1] == Catch::Approx(-0.02f));
	CHECK(w / h == Catch::Approx(1.5f).epsilon(0.01));

	// Only the top cut: the picture's centre is below the rect's (+y is up).
	float c2[3] = {0.0f, 0.0f, 0.0f};
	float w2 = 0.3f, h2 = 0.2f;
	const float top[4] = {0.0f, 0.2f, 1.0f, 1.0f};
	u_lift_rect_active(c2, &w2, &h2, top);
	CHECK(h2 == Catch::Approx(0.16f));
	CHECK(c2[1] == Catch::Approx(-0.02f));
	CHECK(c2[0] == Catch::Approx(0.0f).margin(1e-7));

	// Only the left cut: the centre moves right.
	float c3[3] = {0.0f, 0.0f, 0.0f};
	float w3 = 0.3f, h3 = 0.2f;
	const float left[4] = {0.25f, 0.0f, 1.0f, 1.0f};
	u_lift_rect_active(c3, &w3, &h3, left);
	CHECK(w3 == Catch::Approx(0.225f));
	CHECK(c3[0] == Catch::Approx(0.0375f));

	// The whole frame (all 0), an empty area and a bad value change nothing.
	const float whole[4] = {0.0f, 0.0f, 0.0f, 0.0f};
	const float empty[4] = {0.5f, 0.0f, 0.5f, 1.0f};
	const float bad[4] = {-0.1f, 0.0f, 1.0f, 1.0f};
	for (const float *a : {whole, empty, bad}) {
		float cc[3] = {0.01f, 0.02f, 0.0f};
		float ww = 0.3f, hh = 0.2f;
		u_lift_rect_active(cc, &ww, &hh, a);
		CHECK(ww == 0.3f);
		CHECK(hh == 0.2f);
		CHECK(cc[0] == 0.01f);
		CHECK(cc[1] == 0.02f);
	}
}

TEST_CASE("lift viewpoint: sanitize fills defaults", "[lift_viewpoint]")
{
	u_lift_view_control vc = {};
	vc.ipd_factor = 2.0f;
	vc.parallax_factor = -1.0f;
	vc.axis_mode = 0;
	vc.max_offset_m = -3.0f;
	vc.recenter_mode = 9;
	vc.hold_s = -1.0f;
	vc.tau_s = 0.0f;
	u_lift_view_control_sanitize(&vc);
	CHECK(vc.ipd_factor == 1.0f);
	CHECK(vc.parallax_factor == 0.0f);
	CHECK(vc.axis_mode == U_LIFT_AXIS_X);
	CHECK(vc.max_offset_m == 0.0f);
	CHECK(vc.recenter_mode == U_LIFT_RECENTER_EASE_BACK);
	CHECK(vc.hold_s == U_LIFT_RECENTER_HOLD_DEFAULT_S);
	CHECK(vc.tau_s == U_LIFT_RECENTER_TAU_DEFAULT_S);
}

TEST_CASE("lift viewpoint: DXR_LIFT_RECENTER values", "[lift_viewpoint]")
{
	bool ignored = true;
	CHECK_FALSE(u_lift_recenter_env_forces_off(nullptr, &ignored)); // unset
	CHECK_FALSE(ignored);
	for (const char *v : {"0", "off", "OFF"}) {
		ignored = true;
		CHECK(u_lift_recenter_env_forces_off(v, &ignored));
		CHECK_FALSE(ignored);
	}
	for (const char *v : {"", "1", "on", "Off", "off "}) { // "off ": cmd's `set X=off && ...`
		ignored = false;
		CHECK_FALSE(u_lift_recenter_env_forces_off(v, &ignored));
		CHECK(ignored);
	}
	CHECK(u_lift_recenter_env_forces_off("off", nullptr));
}

TEST_CASE("lift viewpoint: ipd and parallax factors (rig steps 1a / 1b)", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	vc.recenter_mode = U_LIFT_RECENTER_OFF;
	vc.axis_mode = U_LIFT_AXIS_XYZ;
	vc.ipd_factor = 0.5f;
	vc.parallax_factor = 0.5f;
	float in[6], out[6], base = 0.0f, mid[3];
	pair(0.10f, 0.04f, 0.8f, in);
	u_lift_viewpoint_apply(&vc, nullptr, kNz, 0, in, 2, out, &base, mid);
	CHECK(base == Catch::Approx(0.032f));
	CHECK(mid[0] == Catch::Approx(0.05f));
	CHECK(mid[1] == Catch::Approx(0.02f));
	CHECK(mid[2] == Catch::Approx(kNz + 0.5f * (0.8f - kNz)));
	CHECK(out[0] == Catch::Approx(0.05f - 0.016f));
	CHECK(out[3] == Catch::Approx(0.05f + 0.016f));

	vc.ipd_factor = 0.0f; // mono
	u_lift_viewpoint_apply(&vc, nullptr, kNz, 0, in, 2, out, &base, mid);
	CHECK(base == Catch::Approx(0.0f).margin(1e-6));
	CHECK(out[0] == Catch::Approx(out[3]));
}

TEST_CASE("lift viewpoint: axis mask and clamp", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	vc.recenter_mode = U_LIFT_RECENTER_OFF;
	float in[6], out[6], mid[3];
	pair(0.30f, 0.05f, 0.9f, in);

	vc.axis_mode = U_LIFT_AXIS_X;
	u_lift_viewpoint_apply(&vc, nullptr, kNz, 0, in, 2, out, nullptr, mid);
	CHECK(mid[0] == Catch::Approx(0.30f));
	CHECK(mid[1] == 0.0f);
	CHECK(mid[2] == Catch::Approx(kNz));

	vc.axis_mode = U_LIFT_AXIS_XY;
	u_lift_viewpoint_apply(&vc, nullptr, kNz, 0, in, 2, out, nullptr, mid);
	CHECK(mid[1] == Catch::Approx(0.05f));
	CHECK(mid[2] == Catch::Approx(kNz));

	vc.axis_mode = U_LIFT_AXIS_XYZ;
	u_lift_viewpoint_apply(&vc, nullptr, kNz, 0, in, 2, out, nullptr, mid);
	CHECK(mid[2] == Catch::Approx(0.9f));

	vc.max_offset_m = 0.1f;
	u_lift_viewpoint_apply(&vc, nullptr, kNz, 0, in, 2, out, nullptr, mid);
	CHECK(mid[0] == Catch::Approx(0.1f));
	CHECK(mid[1] == Catch::Approx(0.05f));
	// The eye separation survives the clamp.
	CHECK(out[3] - out[0] == Catch::Approx(0.064f));
}

TEST_CASE("lift viewpoint: EASE_BACK holds, then returns to the origin with tau", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc); // hold 1 s, tau 2 s
	u_lift_recenter r = {};
	uint64_t t = 1000 * kMs;

	// Before the hold: the full offset (v1 look-around).
	float x = run(vc, r, 0.10f, 0.9f, 60.0f, t);
	CHECK(x == Catch::Approx(0.10f));

	// Past the hold by one time constant: ~e^-1 of the offset left.
	run(vc, r, 0.10f, 0.1f, 60.0f, t);
	x = run(vc, r, 0.10f, 2.0f, 60.0f, t);
	CHECK(x == Catch::Approx(0.10f * std::exp(-1.0f)).margin(0.004f));

	// Long after: settled straight-on.
	x = run(vc, r, 0.10f, 20.0f, 60.0f, t);
	CHECK(std::fabs(x) < 0.002f);

	// A new head movement looks around immediately, relative to the new reference.
	x = run(vc, r, 0.15f, 1.0f / 60.0f, 60.0f, t);
	CHECK(x == Catch::Approx(0.05f).margin(0.003f));
}

TEST_CASE("lift viewpoint: the filter is frame-rate independent", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	u_lift_recenter a = {}, b = {};
	uint64_t ta = 0, tb = 0;
	float xa = run(vc, a, 0.10f, 3.0f, 30.0f, ta);
	float xb = run(vc, b, 0.10f, 3.0f, 120.0f, tb);
	CHECK(xa == Catch::Approx(xb).margin(0.003f));
}

TEST_CASE("lift viewpoint: a small offset never starts the hold", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	u_lift_recenter r = {};
	uint64_t t = 0;
	float x = run(vc, r, 0.003f, 10.0f, 60.0f, t);
	CHECK(x == Catch::Approx(0.003f));
}

TEST_CASE("lift viewpoint: EASE_BACK after a return to centre gives look-around again", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	u_lift_recenter r = {};
	uint64_t t = 0;
	// Settle off-axis: the camera returns to the origin.
	float x = run(vc, r, 0.10f, 20.0f, 60.0f, t);
	CHECK(std::fabs(x) < 0.002f);
	// Walk back to the rect axis: that motion is temporary look-around the other way...
	x = run(vc, r, 0.0f, 1.0f / 60.0f, 60.0f, t);
	CHECK(x == Catch::Approx(-0.10f).margin(0.003f));
	// ...which eases back to the origin too.
	x = run(vc, r, 0.0f, 20.0f, 60.0f, t);
	CHECK(std::fabs(x) < 0.002f);
}

TEST_CASE("lift viewpoint: reset forgets the reference", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	u_lift_recenter r = {};
	uint64_t t = 0;
	run(vc, r, 0.10f, 20.0f, 60.0f, t);
	u_lift_recenter_reset(&r);
	float x = run(vc, r, 0.10f, 1.0f / 60.0f, 60.0f, t);
	CHECK(x == Catch::Approx(0.10f));
}

TEST_CASE("lift viewpoint: OFF is the plain rect-relative offset", "[lift_viewpoint]")
{
	u_lift_view_control vc;
	u_lift_view_control_default(&vc);
	vc.recenter_mode = U_LIFT_RECENTER_OFF;
	u_lift_recenter r = {};
	uint64_t t = 0;
	float x = run(vc, r, 0.10f, 20.0f, 60.0f, t);
	CHECK(x == Catch::Approx(0.10f));
}
