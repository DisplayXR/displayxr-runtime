// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Follow navigation (XR_DXR_view_rig spec 6, ADR-034 Amendment 9):
 *         compose the runtime's travelled rig onto a declared view-rig pose.
 *
 * The rig composer's output `rig(t)` and its home `rig_initial` give the
 * travelled rig `L(t) = inv(rig_initial) o rig(t)`: how far the rig moved and
 * turned since home, in the rig's own starting frame. A following descriptor's
 * pose `P` becomes `P' = P o S_k(L)`: L acts in the descriptor's OWN frame (a
 * turn turns the plane or camera about its own origin, a forward step moves it
 * along its own forward), and `S_k` scales L's translation from metres into the
 * app's units by the rig's own length scale `k` (rotation is not scaled).
 * Because L is on the right, the result does not depend on the locate space.
 *
 * ONE implementation for the in-process path (oxr_session.c) and both service
 * paths (ipc_server_handler.c); pinned by tests_view_rig_follow.
 *
 * @ingroup aux_math
 */

#pragma once

#include "xrt/xrt_defines.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * The travelled rig `L = inv(rig_initial) o rig`. Both poses must be in the
 * same frame (any frame: a common base cancels).
 */
void
m_view_rig_follow_travel(const struct xrt_pose *rig_initial, const struct xrt_pose *rig, struct xrt_pose *out_travel);

/*!
 * `S_k(L)`: @p travel with its translation multiplied by @p k and its rotation
 * kept. A non-finite or non-positive @p k is treated as 1.
 */
void
m_view_rig_follow_scale(const struct xrt_pose *travel, float k, struct xrt_pose *out_scaled);

/*!
 * `P' = P o scaled`. @p scaled is the already-scaled travel (see
 * @ref m_view_rig_follow_scale). An exact identity @p scaled returns @p pose bit
 * for bit (no arithmetic), which is what keeps "nothing to follow" identical to
 * not following.
 */
void
m_view_rig_follow_apply(const struct xrt_pose *pose, const struct xrt_pose *scaled, struct xrt_pose *out_pose);

/*!
 * The display rig's length scale: `virtual_display_height / canvas_height_m`
 * (the glass scale, m2v). 1 when either is not positive.
 */
float
m_view_rig_follow_k_display(float virtual_display_height, float canvas_height_m);

/*!
 * The display rig's length scale for one SEGMENT of a window that spans
 * screens (ADR-047 M3): the per-segment views size the segment with
 * `virtual_display_height * vdh_scale` (vdh_scale = the segment's share of the
 * window's height), so its glass scale is
 * `virtual_display_height * vdh_scale / canvas_height_m` - the window's m2v,
 * the SAME for every segment, which keeps the travel continuous across a seam.
 * A non-positive @p vdh_scale means "not a segment" and gives exactly
 * @ref m_view_rig_follow_k_display.
 */
float
m_view_rig_follow_k_display_segment(float virtual_display_height, float vdh_scale, float canvas_height_m);

/*!
 * The camera rig's length scale: `metersToVirtual`, 0 (or not positive) = 1.
 */
float
m_view_rig_follow_k_camera(float m2v);

//! Is @p pose exactly the identity (bitwise-equal values)?
bool
m_view_rig_follow_is_identity(const struct xrt_pose *pose);

#ifdef __cplusplus
}
#endif
