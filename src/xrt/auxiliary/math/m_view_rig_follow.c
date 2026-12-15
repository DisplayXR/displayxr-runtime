// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Follow navigation (XR_DXR_view_rig spec 6): see m_view_rig_follow.h.
 * @ingroup aux_math
 */

#include "math/m_view_rig_follow.h"

#include "math/m_api.h"

#include <math.h>

void
m_view_rig_follow_travel(const struct xrt_pose *rig_initial, const struct xrt_pose *rig, struct xrt_pose *out_travel)
{
	struct xrt_pose inv_initial;
	math_pose_invert(rig_initial, &inv_initial);
	math_pose_transform(&inv_initial, rig, out_travel);
}

void
m_view_rig_follow_scale(const struct xrt_pose *travel, float k, struct xrt_pose *out_scaled)
{
	if (!(k > 0.0f) || !isfinite(k)) {
		k = 1.0f;
	}
	out_scaled->orientation = travel->orientation;
	out_scaled->position.x = travel->position.x * k;
	out_scaled->position.y = travel->position.y * k;
	out_scaled->position.z = travel->position.z * k;
}

bool
m_view_rig_follow_is_identity(const struct xrt_pose *pose)
{
	return pose->position.x == 0.0f && pose->position.y == 0.0f && pose->position.z == 0.0f &&
	       pose->orientation.x == 0.0f && pose->orientation.y == 0.0f && pose->orientation.z == 0.0f &&
	       pose->orientation.w == 1.0f;
}

void
m_view_rig_follow_apply(const struct xrt_pose *pose, const struct xrt_pose *scaled, struct xrt_pose *out_pose)
{
	if (m_view_rig_follow_is_identity(scaled)) {
		*out_pose = *pose;
		return;
	}
	struct xrt_pose result;
	math_pose_transform(pose, scaled, &result);
	*out_pose = result;
}

float
m_view_rig_follow_k_display(float virtual_display_height, float canvas_height_m)
{
	if (!(virtual_display_height > 0.0f) || !(canvas_height_m > 0.0f)) {
		return 1.0f;
	}
	return virtual_display_height / canvas_height_m;
}

float
m_view_rig_follow_k_display_segment(float virtual_display_height, float vdh_scale, float canvas_height_m)
{
	// The same product the per-segment views take (oxr_session.c, the
	// display3d tunables), so the follow and the views share one m2v.
	const float vdh = vdh_scale > 0.0f ? virtual_display_height * vdh_scale : virtual_display_height;
	return m_view_rig_follow_k_display(vdh, canvas_height_m);
}

float
m_view_rig_follow_k_camera(float m2v)
{
	return m2v > 0.0f ? m2v : 1.0f;
}
