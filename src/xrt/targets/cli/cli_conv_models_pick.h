// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `conv models fetch`: which licences to announce, and what
 *         `--model auto` names.
 *
 * Licences. A pack whose buildable models share one upstream checkpoint lists
 * that checkpoint's licence once per model's `local_build` block, so the
 * "Accepting licence" block was printed once per block: three times for a
 * three-model pack. It is announced once per licence id per run.
 *
 * `--model auto`. The model a provider loads for a task is the provider's own
 * choice (the open provider's MODEL=auto weighs its backend, memory and what is
 * in the store); the runtime only sees the answer, as the `model_id` of the
 * provider's capability row in the conversion status (`conv status`). So auto
 * reads that row, never a heuristic of its own: per task, the capability rows
 * of the pack's provider whose model is one of the pack's, the selected row
 * first, then in selection order. One model per task.
 *
 * Pure, header-only (C++), unit-tested in `tests/tests_cli_conv_models_pick.cpp`.
 */

#pragma once

#include "conversion/conv_model_store.h"
#include "xrt/xrt_display_status.h"

#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

/*!
 * The licences of @p pack named by @p accept that this run has not announced
 * yet, each once, in pack order. @p announced is updated (pass the same set
 * for every pack a run touches).
 */
static inline std::vector<const conv_pack_source_license *>
cli_conv_licences_to_announce(const conv_pack *pack,
                              const std::vector<std::string> &accept,
                              std::set<std::string> &announced)
{
	std::vector<const conv_pack_source_license *> out;
	for (uint32_t b = 0; b < pack->build_count; b++) {
		for (uint32_t k = 0; k < pack->builds[b].source_count; k++) {
			const conv_pack_source_license &l = pack->builds[b].sources[k].license;
			if (l.id[0] == '\0' || announced.count(l.id) != 0) {
				continue;
			}
			bool asked = false;
			for (const std::string &a : accept) {
				asked = asked || a == l.id;
			}
			if (asked) {
				announced.insert(l.id);
				out.push_back(&l);
			}
		}
	}
	return out;
}

//! The literal `--model` value that asks for the machine's own pick.
#define CLI_CONV_MODEL_AUTO "auto"

struct cli_conv_auto_pick
{
	std::string task;     //!< "splats-mono", ...
	std::string model;    //!< a model name of the pack
	std::string provider; //!< the provider whose capability names it
	bool selected;        //!< that capability is the task's selection right now
};

/*!
 * `--model auto` for @p pack against the conversion status rows: one pick per
 * task. Empty when no capability of the pack's provider names one of its
 * models (the provider is not installed, does not see this pack, or declined).
 */
static inline std::vector<cli_conv_auto_pick>
cli_conv_models_auto(const conv_pack *pack,
                     const struct xrt_status_conv_task *rows,
                     uint32_t row_count,
                     const struct xrt_status_conv_provider *providers,
                     uint32_t provider_count)
{
	std::vector<cli_conv_auto_pick> out;
	std::vector<const struct xrt_status_conv_task *> best; // parallel to out
	for (uint32_t i = 0; i < row_count; i++) {
		const struct xrt_status_conv_task &t = rows[i];
		const char *pid = t.provider < provider_count ? providers[t.provider].id : "";
		if (pack->provider[0] != '\0' && strcmp(pid, pack->provider) != 0) {
			continue;
		}
		bool in_pack = false;
		for (uint32_t m = 0; m < pack->model_count && !in_pack; m++) {
			in_pack = t.model_id[0] != '\0' && strcmp(pack->models[m].name, t.model_id) == 0;
		}
		if (!in_pack) {
			continue;
		}
		size_t k = 0;
		while (k < out.size() && out[k].task != t.task_name) {
			k++;
		}
		if (k == out.size()) {
			out.push_back({t.task_name, t.model_id, pid, t.selected});
			best.push_back(&t);
			continue;
		}
		// The selected row wins; else the earlier one in selection order.
		const struct xrt_status_conv_task *b = best[k];
		const bool better = (t.selected && !b->selected) || (t.selected == b->selected && t.order < b->order);
		if (better) {
			out[k] = {t.task_name, t.model_id, pid, t.selected};
			best[k] = &t;
		}
	}
	return out;
}
