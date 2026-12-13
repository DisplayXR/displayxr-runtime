// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Follow navigation (XR_DXR_view_rig spec 6, ADR-034 Amendment 9): the
 *        composition `P' = P o S_k(L)`, `L = inv(rig_initial) o rig(t)`.
 *
 * Pins the one helper the in-process locate and both service paths call:
 *  - identity travel (nothing to follow, or after a recenter) returns P bit for bit;
 *  - a yaw-only travel turns the rig about its OWN origin (a display rig: the
 *    glass centre), not about the world origin;
 *  - a forward step moves along the rig's OWN forward;
 *  - translation is scaled by k for each descriptor type, rotation is not;
 *  - the result does not depend on the locate space: B o (P o L) == (B o P) o L.
 */

#include "math/m_api.h"
#include "math/m_view_rig_follow.h"

#include "catch_amalgamated.hpp"

#include <cmath>
#include <cstring>

namespace {

constexpr float kTol = 1e-5f;

struct xrt_pose
pose_yaw_at(float radians, float x, float y, float z)
{
	struct xrt_pose p = XRT_POSE_IDENTITY;
	struct xrt_vec3 up = {0.f, 1.f, 0.f};
	math_quat_from_angle_vector(radians, &up, &p.orientation);
	p.position = {x, y, z};
	return p;
}

void
check_pose_eq(const struct xrt_pose &got, const struct xrt_pose &want)
{
	CHECK(got.position.x == Catch::Approx(want.position.x).margin(kTol));
	CHECK(got.position.y == Catch::Approx(want.position.y).margin(kTol));
	CHECK(got.position.z == Catch::Approx(want.position.z).margin(kTol));
	float dot = got.orientation.x * want.orientation.x + got.orientation.y * want.orientation.y +
	            got.orientation.z * want.orientation.z + got.orientation.w * want.orientation.w;
	float s = dot < 0.f ? -1.f : 1.f;
	CHECK(got.orientation.x == Catch::Approx(s * want.orientation.x).margin(kTol));
	CHECK(got.orientation.y == Catch::Approx(s * want.orientation.y).margin(kTol));
	CHECK(got.orientation.z == Catch::Approx(s * want.orientation.z).margin(kTol));
	CHECK(got.orientation.w == Catch::Approx(s * want.orientation.w).margin(kTol));
}

struct xrt_pose
follow(const struct xrt_pose &P, const struct xrt_pose &rig_initial, const struct xrt_pose &rig, float k)
{
	struct xrt_pose L, S, out;
	m_view_rig_follow_travel(&rig_initial, &rig, &L);
	m_view_rig_follow_scale(&L, k, &S);
	m_view_rig_follow_apply(&P, &S, &out);
	return out;
}

} // namespace

TEST_CASE("view_rig_follow: identity travel returns the declared pose bit for bit")
{
	// An awkward pose: values whose arithmetic would round.
	const struct xrt_pose P = pose_yaw_at(0.3141f, 0.1234567f, -7.654321f, 3.3333333f);
	const struct xrt_pose I = XRT_POSE_IDENTITY;

	struct xrt_pose out;
	m_view_rig_follow_apply(&P, &I, &out);
	CHECK(memcmp(&out, &P, sizeof(P)) == 0);

	// rig(t) == rig_initial (no navigation, or right after a recenter), any k.
	const struct xrt_pose home = {{0.f, 0.f, 0.f, 1.f}, {0.f, 1.6f, 0.f}};
	struct xrt_pose L;
	m_view_rig_follow_travel(&home, &home, &L);
	CHECK(m_view_rig_follow_is_identity(&L));
	const struct xrt_pose got = follow(P, home, home, 37.f);
	CHECK(memcmp(&got, &P, sizeof(P)) == 0);
}

TEST_CASE("view_rig_follow: a yaw turns the rig about its own origin")
{
	const struct xrt_pose home = pose_yaw_at(0.f, 0.f, 1.6f, 0.f);
	const struct xrt_pose rig = pose_yaw_at(0.7f, 0.f, 1.6f, 0.f); // turned in place
	const struct xrt_pose P = pose_yaw_at(0.f, 5.f, 2.f, -3.f);    // far from the world origin

	// Position stays at P's own origin; only the orientation turns.
	check_pose_eq(follow(P, home, rig, 1.f), pose_yaw_at(0.7f, 5.f, 2.f, -3.f));
	// Rotation is not scaled by k.
	check_pose_eq(follow(P, home, rig, 10.f), pose_yaw_at(0.7f, 5.f, 2.f, -3.f));

	// A rotated home: L is in the rig's own starting frame, so only the
	// rig's turn RELATIVE to home reaches P.
	const struct xrt_pose home2 = pose_yaw_at(1.0f, 4.f, 0.f, 4.f);
	const struct xrt_pose rig2 = pose_yaw_at(1.25f, 4.f, 0.f, 4.f);
	check_pose_eq(follow(P, home2, rig2, 1.f), pose_yaw_at(0.25f, 5.f, 2.f, -3.f));
}

TEST_CASE("view_rig_follow: translation moves along the rig's own axes, scaled by k")
{
	const struct xrt_pose home = pose_yaw_at(0.f, 0.f, 1.6f, 0.f);
	// The rig stepped 1 m forward (-Z) from home.
	const struct xrt_pose rig = pose_yaw_at(0.f, 0.f, 1.6f, -1.f);

	// P turned 90 degrees left: its own forward is world -X.
	const float a = 1.57079633f; // 90 degrees (no M_PI_2: MSVC needs _USE_MATH_DEFINES)
	const struct xrt_pose P = pose_yaw_at(a, 1.f, 0.f, 0.f);

	SECTION("display rig: k = virtualDisplayHeight / canvas height")
	{
		const float k = m_view_rig_follow_k_display(2.0f, 0.2f); // 10 app units per metre
		CHECK(k == Catch::Approx(10.f));
		check_pose_eq(follow(P, home, rig, k), pose_yaw_at(a, 1.f - 10.f, 0.f, 0.f));
	}

	SECTION("camera rig: k = metersToVirtual (0 = 1)")
	{
		CHECK(m_view_rig_follow_k_camera(0.f) == 1.f);
		CHECK(m_view_rig_follow_k_camera(-3.f) == 1.f);
		const float k = m_view_rig_follow_k_camera(2.5f);
		check_pose_eq(follow(P, home, rig, k), pose_yaw_at(a, 1.f - 2.5f, 0.f, 0.f));
	}

	SECTION("a degenerate k is 1")
	{
		CHECK(m_view_rig_follow_k_display(0.f, 0.2f) == 1.f);
		CHECK(m_view_rig_follow_k_display(2.f, 0.f) == 1.f);
		check_pose_eq(follow(P, home, rig, NAN), pose_yaw_at(a, 0.f, 0.f, 0.f));
		check_pose_eq(follow(P, home, rig, 0.f), pose_yaw_at(a, 0.f, 0.f, 0.f));
	}
}

TEST_CASE("view_rig_follow: the result does not depend on the locate space")
{
	const struct xrt_pose home = pose_yaw_at(0.2f, 0.3f, 1.6f, 0.1f);
	const struct xrt_pose rig = pose_yaw_at(-0.4f, 1.3f, 1.2f, -0.9f);
	const struct xrt_pose P = pose_yaw_at(0.9f, -2.f, 0.5f, 1.f);
	const struct xrt_pose B = pose_yaw_at(-1.1f, 7.f, -3.f, 2.f); // a change of base
	const float k = 3.f;

	// B o (P o S) ...
	const struct xrt_pose in_a = follow(P, home, rig, k);
	struct xrt_pose lhs;
	math_pose_transform(&B, &in_a, &lhs);

	// ... == (B o P) o S
	struct xrt_pose BP;
	math_pose_transform(&B, &P, &BP);
	const struct xrt_pose rhs = follow(BP, home, rig, k);

	check_pose_eq(lhs, rhs);
}

TEST_CASE("view_rig_follow: a segmented window follows with the window's m2v on every segment")
{
	// A window 0.6 m tall split into two stacked segments of unequal height
	// (0.2 m + 0.4 m). The per-segment views size each segment with
	// virtualDisplayHeight * vdh_scale (vdh_scale = h_seg / window_h), so the
	// follow must use the same product: every segment's k is the window's m2v.
	const float vdh = 3.0f;
	const float window_h = 0.6f;
	const float h_a = 0.2f, h_b = 0.4f;
	const float k_window = m_view_rig_follow_k_display(vdh, window_h); // 5 app units per metre
	const float k_a = m_view_rig_follow_k_display_segment(vdh, h_a / window_h, h_a);
	const float k_b = m_view_rig_follow_k_display_segment(vdh, h_b / window_h, h_b);
	CHECK(k_a == Catch::Approx(k_window));
	CHECK(k_b == Catch::Approx(k_window));

	// Not a segment (vdh_scale <= 0): exactly the whole-canvas k, bit for bit.
	const float k_plain = m_view_rig_follow_k_display(vdh, 0.37f);
	const float k_seg0 = m_view_rig_follow_k_display_segment(vdh, 0.f, 0.37f);
	const float k_segn = m_view_rig_follow_k_display_segment(vdh, -1.f, 0.37f);
	CHECK(memcmp(&k_plain, &k_seg0, sizeof(float)) == 0);
	CHECK(memcmp(&k_plain, &k_segn, sizeof(float)) == 0);

	// Seam continuity: the point on the seam, framed from either segment
	// (each segment's canvas sits m2v x its offset from the window centre,
	// on the FOLLOWED window pose), lands on the same rig-space point.
	const struct xrt_pose home = pose_yaw_at(0.f, 0.f, 1.6f, 0.f);
	const struct xrt_pose rig = pose_yaw_at(0.4f, 0.3f, 1.6f, -0.8f); // turned and moved
	const struct xrt_pose P = pose_yaw_at(0.2f, 1.f, 0.5f, -2.f);
	const float m2v = vdh / window_h;
	const float seam_y_m = 0.1f; // window-local, metres from the window centre

	auto seam_point = [&](float k) {
		const struct xrt_pose Pf = follow(P, home, rig, k);
		const struct xrt_vec3 local = {0.f, seam_y_m * m2v, 0.f};
		struct xrt_vec3 out;
		math_pose_transform_point(&Pf, &local, &out);
		return out;
	};
	const struct xrt_vec3 from_a = seam_point(k_a);
	const struct xrt_vec3 from_b = seam_point(k_b);
	CHECK(from_a.x == Catch::Approx(from_b.x).margin(kTol));
	CHECK(from_a.y == Catch::Approx(from_b.y).margin(kTol));
	CHECK(from_a.z == Catch::Approx(from_b.z).margin(kTol));

	// The full virtualDisplayHeight over the segment's height would magnify
	// the travel per segment and tear the seam apart.
	const struct xrt_vec3 torn_a = seam_point(m_view_rig_follow_k_display(vdh, h_a));
	const struct xrt_vec3 torn_b = seam_point(m_view_rig_follow_k_display(vdh, h_b));
	const float dx = torn_a.x - torn_b.x, dz = torn_a.z - torn_b.z;
	CHECK(std::sqrt(dx * dx + dz * dz) > 0.5f);
}
