// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The output-device split's activation decision (#918).
 * @ingroup comp_xbridge
 */

#include "comp_split_gate.h"

#include "util/u_setting.h"

#include <stdlib.h>
#include <string.h>

bool
comp_split_luid_equal(struct comp_split_luid a, struct comp_split_luid b)
{
	return a.low == b.low && a.high == b.high;
}

bool
comp_split_gate_parse_requested(const char *value)
{
	/*
	 * #918 Phase 3: DEFAULT ALLOWED. Unset — the overwhelmingly common case —
	 * means "apply ADR-037 §1", so only an explicit false spelling kills the
	 * split. `=1` and every other non-false value stay allowed, which is what
	 * keeps the Phase-1/2 scripts, the t918* harnesses and the shipped docs
	 * working unchanged.
	 *
	 * Leading-character test, deliberately NOT `debug_string_to_bool`: see the
	 * non-unification note in comp_split_gate.h.
	 */
	if (value == NULL || value[0] == '\0') {
		return true;
	}
	if (value[0] == '0' || value[0] == 'f' || value[0] == 'F' || value[0] == 'n' || value[0] == 'N') {
		return false;
	}
	// "off" / "OFF" — the one false spelling whose leading character ('o')
	// collides with a true one ("on"), so it is matched whole.
	if (strcmp(value, "off") == 0 || strcmp(value, "OFF") == 0 || strcmp(value, "Off") == 0) {
		return false;
	}
	return true;
}

bool
comp_split_gate_env_requested(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		// #1252: resolved through the settings chain (env > per-user >
		// machine), but still handed to THIS file's parser — the leading-
		// character test below is deliberately not debug_string_to_bool, and
		// centralising the parse would silently change what "off" means here.
		char buf[64];
		const char *v = u_setting_get_raw("DXR_WEAVE_ON_SCANOUT", buf, sizeof(buf), NULL);
		enabled = comp_split_gate_parse_requested(v) ? 1 : 0;
	}
	return enabled == 1;
}

enum comp_split_gate_setting_policy
comp_split_gate_parse_setting_policy(const char *value)
{
	if (value == NULL || value[0] == '\0') {
		return COMP_SPLIT_GATE_SETTING_DEFAULT;
	}
	return comp_split_gate_parse_requested(value) ? COMP_SPLIT_GATE_SETTING_FORCED
	                                              : COMP_SPLIT_GATE_SETTING_DISABLED;
}

enum comp_split_gate_setting_policy
comp_split_gate_setting_policy(const char *name)
{
	char buf[64];
	const char *v = u_setting_get_raw(name, buf, sizeof(buf), NULL);
	return comp_split_gate_parse_setting_policy(v);
}

bool
comp_split_gate_env_same_adapter(void)
{
	static int on = -1;
	if (on < 0) {
		/*
		 * ADR-039 Phase A: DEFAULT ON — the kill switch is `=0`.
		 *
		 * Flipped on the complete acceptance record (#1264, 2026-08-29):
		 * keyed-mutex smoke clean, partition D=3 exact on both bring-up
		 * apps, the 68-window >=5-minute leg flat through 3+ of the
		 * ~105 s events, and the eyeball on the configuration that
		 * opened #1257. The VK tier's partition support keys on the
		 * split being active (comp_vk_native_compositor.c), so this
		 * default and that gate flip together by construction.
		 */
		const char *e = getenv("DXR_SPLIT_SAME_ADAPTER");
		on = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	return on == 1;
}

bool
comp_split_gate_env_same_adapter_explicit(void)
{
	static int set = -1;
	if (set < 0) {
		// #1571: presence, not value. The software-scanout decline below is a
		// change of DEFAULT only — an operator who typed the variable gets
		// what they typed, in both directions.
		const char *e = getenv("DXR_SPLIT_SAME_ADAPTER");
		set = (e != NULL && e[0] != '\0') ? 1 : 0;
	}
	return set == 1;
}

bool
comp_split_gate_env_test_fail_stage_a(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("DXR_TEST_SPLIT_FAIL_STAGEA");
		on = (e != NULL && e[0] == '1') ? 1 : 0;
	}
	return on == 1;
}

enum comp_split_ingress_policy
comp_split_gate_env_ingress_policy(void)
{
	const char *e = getenv("DXR_SPLIT_INGRESS");
	if (e != NULL && strcmp(e, "staged") == 0) {
		return COMP_SPLIT_INGRESS_POLICY_STAGED;
	}
	return COMP_SPLIT_INGRESS_POLICY_ADAPTIVE;
}

void
comp_split_gate_evaluate(const struct comp_split_gate_inputs *inputs, struct comp_split_gate_result *out_result)
{
	memset(out_result, 0, sizeof(*out_result));
	out_result->reason = COMP_SPLIT_REASON_HANDLED;
	out_result->short_reason = COMP_SPLIT_REASON_KILLED_BY_ENV;
	out_result->ingress = comp_split_gate_env_ingress_policy();

	if (inputs == NULL || !inputs->requested) {
		// The kill switch. Since Phase 3 this is the only way to reach here, so
		// the short reason names the env rather than "nobody asked".
		return;
	}
	out_result->requested = true;

	// The caller's own list, first: an ineligible session need never resolve an
	// adapter, which is why this is an input rather than something the gate asks
	// for after the fact.
	if (inputs->ineligible_reason != NULL) {
		out_result->reason = inputs->ineligible_reason;
		out_result->short_reason = inputs->ineligible_reason;
		return;
	}

	if (!inputs->scanout_resolved) {
		out_result->reason = COMP_SPLIT_REASON_SCANOUT_UNRESOLVABLE;
		out_result->short_reason = COMP_SPLIT_REASON_SCANOUT_UNRESOLVABLE;
		return;
	}

	if (comp_split_luid_equal(inputs->render_luid, inputs->scanout_luid)) {
		out_result->same_adapter = true;
		if (!inputs->allow_same_adapter) {
			// Not a failure: on a MUX'd / single-GPU box — or under a forced
			// scanout-adapter selection — the weave is already local, so the
			// CROSS-ADAPTER purpose of the split has nothing to do. The
			// caller says so in its own words; nothing here should follow it
			// with a fallback WARN. (ADR-039 makes this branch a per-tier
			// policy rather than a law: see allow_same_adapter.)
			out_result->reason = COMP_SPLIT_REASON_HANDLED;
			out_result->short_reason = COMP_SPLIT_REASON_SAME_ADAPTER;
			return;
		}
		/*
		 * #1571: ...unless the one adapter is a SOFTWARE rasterizer (WARP /
		 * Microsoft Basic Render Driver) or a remote adapter. ADR-039's
		 * argument for engaging same-adapter is the decoupled FILL ENGINE;
		 * a software adapter has no engine to decouple, so the split costs
		 * a second device, two D3D12 copy queues and a 3-deep egress ring
		 * on the same cores and buys nothing. Measured: 12-25 s
		 * producer-link stalls on the first frame of a session on a 2-vCPU
		 * hosted runner (#1571). A REAL GPU never reaches this branch.
		 *
		 * DEFAULT only — an explicit DXR_SPLIT_SAME_ADAPTER (either value)
		 * still wins, so the split arm stays reachable on WARP on purpose.
		 * `same_adapter` stays true and the reason stays HANDLED: like the
		 * decline above this is not a failure, and the caller says it in
		 * its own words rather than being followed by a fallback WARN.
		 */
		if (inputs->scanout_software && !comp_split_gate_env_same_adapter_explicit()) {
			out_result->reason = COMP_SPLIT_REASON_HANDLED;
			out_result->short_reason = COMP_SPLIT_REASON_SOFTWARE_SCANOUT;
			return;
		}
		// ADR-039: engage. The split's load-bearing property is the
		// decoupled fill engine, not the copy it was built to remove; the
		// "bridge" ingress becomes a same-adapter shared-texture open
		// (strictly cheaper — no PCIe hop) and everything downstream is
		// the byte-identical hybrid arm.
	}

	out_result->out_adapter_luid = inputs->scanout_luid;
	out_result->split_active = true;
	out_result->reason = NULL;
	out_result->short_reason = NULL;
}

bool
comp_split_gate_env_follow_screen(void)
{
	static int on = -1;
	if (on < 0) {
		// Same parser as DXR_WEAVE_ON_SCANOUT, so "off" means off here too.
		char buf[64];
		const char *v = u_setting_get_raw("DXR_WEAVE_FOLLOW_SCREEN", buf, sizeof(buf), NULL);
		on = comp_split_gate_parse_requested(v) ? 1 : 0;
	}
	return on == 1;
}

void
comp_placement_evaluate(const struct comp_placement_inputs *in, struct comp_placement_result *out)
{
	memset(out, 0, sizeof(*out));
	out->verdict = COMP_PLACEMENT_KEEP;
	out->reason = COMP_SPLIT_REASON_KILLED_BY_ENV;

	if (in == NULL || !in->follow || !in->split_requested) {
		// Either kill switch: the placement decided at create stands.
		return;
	}
	if (!in->adapters_distinct) {
		out->reason = COMP_SPLIT_REASON_SAME_ADAPTER;
		return;
	}
	if (in->majority_luid == 0 || in->current_out_luid == 0) {
		// Unknown means today (rule 6).
		out->reason = COMP_SPLIT_REASON_SCANOUT_UNRESOLVABLE;
		return;
	}
	if (in->render_luid == 0) {
		out->reason = COMP_SPLIT_REASON_RENDER_UNRESOLVABLE;
		return;
	}
	if (in->majority_luid == in->current_out_luid) {
		out->reason = COMP_SPLIT_REASON_HANDLED;
		return;
	}
	if (in->min_interval_ns != 0 && in->last_change_ns != 0 && in->now_ns >= in->last_change_ns &&
	    in->now_ns - in->last_change_ns < in->min_interval_ns) {
		out->reason = COMP_PLACEMENT_REASON_PINNED;
		out->deferred = true;
		return;
	}
	out->target_luid = in->majority_luid;
	if (in->majority_luid == in->render_luid) {
		out->verdict = COMP_PLACEMENT_MOVE_TO_RENDER;
		out->reason = COMP_PLACEMENT_REASON_WINDOW_SCREEN_IS_RENDER;
	} else {
		out->verdict = COMP_PLACEMENT_MOVE_TO_ADAPTER;
		out->reason = COMP_PLACEMENT_REASON_WINDOW_SCREEN_ADAPTER;
	}
}
