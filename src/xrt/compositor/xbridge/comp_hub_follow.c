// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118: the D3D11 hub follows the window's screen — the re-home decision.
 * @ingroup comp_xbridge
 */

#include "comp_hub_follow.h"
#include "comp_split_gate.h"

#include <string.h>

bool
comp_hub_follow_parse_enabled(const char *value)
{
	// Default ON; the split gate's own false spellings turn it off, so the
	// same words mean the same thing on every hub switch.
	return comp_split_gate_parse_setting_policy(value) != COMP_SPLIT_GATE_SETTING_DISABLED;
}

bool
comp_hub_follow_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		on = comp_split_gate_setting_policy(COMP_HUB_FOLLOW_SETTING) != COMP_SPLIT_GATE_SETTING_DISABLED ? 1 : 0;
	}
	return on == 1;
}

void
comp_hub_follow_init(struct comp_hub_follow *f, uint64_t home_luid, uint64_t hold_ns)
{
	memset(f, 0, sizeof(*f));
	f->hold_ns = hold_ns != 0 ? hold_ns : COMP_HUB_FOLLOW_DEFAULT_HOLD_NS;
	f->home_luid = home_luid;
}

bool
comp_hub_follow_is_latched(const struct comp_hub_follow *f, uint64_t luid)
{
	for (uint32_t i = 0; i < f->latched_count && i < COMP_HUB_FOLLOW_MAX_LATCHED; i++) {
		if (f->latched[i] == luid) {
			return true;
		}
	}
	return false;
}

void
comp_hub_follow_cancel(struct comp_hub_follow *f)
{
	f->candidate_luid = 0;
	f->candidate_since_ns = 0;
	f->wanted_luid = 0;
}

uint64_t
comp_hub_follow_update(struct comp_hub_follow *f, uint64_t observed_luid, bool interactive, uint64_t now_ns)
{
	if (observed_luid == 0 || observed_luid == f->home_luid || comp_hub_follow_is_latched(f, observed_luid)) {
		// Unknown, back home, or a target this session already failed on.
		comp_hub_follow_cancel(f);
		return 0;
	}
	if (f->wanted_luid != 0 && f->wanted_luid == observed_luid) {
		return f->wanted_luid; // raised, not yet consumed by the tier
	}
	if (observed_luid != f->candidate_luid) {
		f->candidate_luid = observed_luid;
		f->candidate_since_ns = now_ns;
		f->wanted_luid = 0;
		return 0;
	}
	if (interactive) {
		// Mid-drag: the dwell counts from the end of the move/size loop.
		f->candidate_since_ns = now_ns;
		return 0;
	}
	if (now_ns >= f->candidate_since_ns && now_ns - f->candidate_since_ns >= f->hold_ns) {
		f->wanted_luid = observed_luid;
		return observed_luid;
	}
	return 0;
}

void
comp_hub_follow_done(struct comp_hub_follow *f, uint64_t target_luid, bool reached, uint64_t home_luid)
{
	if (!reached && target_luid != 0 && !comp_hub_follow_is_latched(f, target_luid) &&
	    f->latched_count < COMP_HUB_FOLLOW_MAX_LATCHED) {
		f->latched[f->latched_count++] = target_luid;
	}
	f->home_luid = home_luid;
	comp_hub_follow_cancel(f);
}
