// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118: which device an app window's presenter lives on in the D3D11 service.
 * @ingroup comp_xbridge
 */

#include "comp_service_placement.h"

#include <stdlib.h>
#include <string.h>

bool
comp_service_placement_init(struct comp_service_placement *p, const struct comp_service_placement_inputs *in)
{
	memset(p, 0, sizeof(*p));
	if (!in->split_available || !in->app_window || !in->enabled || in->render_luid == 0 || in->output_luid == 0 ||
	    in->render_luid == in->output_luid) {
		return false;
	}
	p->armed = true;
	p->render_luid = in->render_luid;
	p->output_luid = in->output_luid;
	p->on_render = in->home_luid == in->render_luid;
	comp_hub_follow_init(&p->follow, p->on_render ? p->render_luid : p->output_luid, 0);
	return p->on_render;
}

enum comp_service_placement_move
comp_service_placement_update(struct comp_service_placement *p, uint64_t home_luid, bool interactive, uint64_t now_ns)
{
	if (!p->armed) {
		return COMP_SERVICE_PLACEMENT_STAY;
	}
	if (home_luid != p->render_luid && home_luid != p->output_luid) {
		home_luid = 0; // no device of ours scans that screen out: no reason to move
	}
	if (comp_hub_follow_update(&p->follow, home_luid, interactive, now_ns) == 0) {
		return COMP_SERVICE_PLACEMENT_STAY;
	}
	return p->on_render ? COMP_SERVICE_PLACEMENT_TO_OUTPUT : COMP_SERVICE_PLACEMENT_TO_RENDER;
}

void
comp_service_placement_cancel(struct comp_service_placement *p)
{
	comp_hub_follow_cancel(&p->follow);
}

void
comp_service_placement_done(struct comp_service_placement *p, enum comp_service_placement_move move, bool reached)
{
	if (!p->armed || move == COMP_SERVICE_PLACEMENT_STAY) {
		return;
	}
	const bool to_render = move == COMP_SERVICE_PLACEMENT_TO_RENDER;
	p->on_render = to_render == reached;
	comp_hub_follow_done(&p->follow, to_render ? p->render_luid : p->output_luid, reached,
	                     p->on_render ? p->render_luid : p->output_luid);
}

uint32_t
comp_service_app_chain_depth(bool split, const char *override_value)
{
	if (override_value == NULL || override_value[0] == '\0') {
		return split ? 2u : 1u;
	}
	const int v = atoi(override_value);
	return v < 1 ? 1u : (v > 3 ? 3u : (uint32_t)v);
}
