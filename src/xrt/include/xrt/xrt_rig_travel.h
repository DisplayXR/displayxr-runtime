// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The travelled rig (ADR-034 Amendment 9, XR_DXR_view_rig spec 6): the
 *         runtime-internal interface the OpenXR layer — and, for IPC clients,
 *         the service's view computation — asks "how far has the rig moved
 *         since home, at time T".
 *
 * Implemented by the rig composer (`targets/common/target_rig_composer.c`),
 * which owns `rig(t)` (the fly camera, or a navigating input provider, with
 * alignment, continuity and recenter) and its home `rig_initial`. The answer is
 * `L(t) = inv(rig_initial) o rig(t)` (`math/m_view_rig_follow.h`).
 *
 * Hung off @ref xrt_system_devices::rig_travel. NULL = no rig in this process
 * (an IPC client: the service owns the rig and applies the follow; a system
 * with neither a fly camera nor a navigation device). A follower then follows
 * nothing.
 *
 * Runtime-internal: no plug-in ever sees this struct, so it is not ABI.
 *
 * @ingroup xrt_iface
 */

#pragma once

#include "xrt/xrt_defines.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xrt_rig_travel
{
	/*!
	 * The travelled rig at @p at_timestamp_ns (monotonic), in the rig's own
	 * starting frame. Thread-safe: called by the app thread and by one
	 * thread per IPC client.
	 *
	 * @return false when no rig answers (then @p out_travel is the identity).
	 */
	bool (*get_travel)(struct xrt_rig_travel *rt, int64_t at_timestamp_ns, struct xrt_pose *out_travel);
};

//! @ref xrt_rig_travel::get_travel, NULL-safe: a NULL @p rt answers false + the identity.
static inline bool
xrt_rig_travel_get(struct xrt_rig_travel *rt, int64_t at_timestamp_ns, struct xrt_pose *out_travel)
{
	if (rt == NULL || rt->get_travel == NULL) {
		// Field-wise, not a compound literal: this header is included from
		// C++ too, and MSVC rejects (struct T){...} there (C4576).
		out_travel->orientation.x = 0.0f;
		out_travel->orientation.y = 0.0f;
		out_travel->orientation.z = 0.0f;
		out_travel->orientation.w = 1.0f;
		out_travel->position.x = 0.0f;
		out_travel->position.y = 0.0f;
		out_travel->position.z = 0.0f;
		return false;
	}
	return rt->get_travel(rt, at_timestamp_ns, out_travel);
}

#ifdef __cplusplus
}
#endif
