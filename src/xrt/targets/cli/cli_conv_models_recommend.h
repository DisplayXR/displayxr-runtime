// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which of a pack's locally built models suits this PC, for
 *         `conv models list` and the Dashboard's "Recommended for this PC".
 *
 * A hint for a choice the user makes before anything is built, never a rule for
 * what runs: the provider stays the authority on that. Its answer (`conv
 * status`, `--model auto`) cannot serve here, because it depends on what is
 * already in the store: the open provider takes its graphics-card model only
 * once that model is built, so on a PC with nothing built it names another one.
 *
 * The pack says which models exist, which is its low / medium / high default
 * per task, and what each variant runs on (`ep`). The memory limits below are
 * the one thing it does not say: they mirror the open provider's ranking
 * (displayxr-conversion-open `src/oc_rank.h`, the OC_*_MIN_*_MB values). Change
 * them together.
 *
 * Only a name from the pack's `defaults` is ever returned. A PC that cannot be
 * classified (not Windows, memory or graphics adapters unreadable, an Intel GPU
 * whose name does not tell its generation) gets no recommendation at all.
 *
 * Pure, header-only (C++), unit-tested in `tests/tests_cli_conv_models_recommend.cpp`.
 */

#pragma once

#include "conversion/conv_model_store.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

//! Below this much system memory only the pack's low model is used (OC_FULL_MODEL_MIN_RAM_MB).
static const uint64_t CLI_CONV_REC_MIN_RAM_MB = 15 * 1024;
//! Graphics memory the medium model needs on DirectML (OC_FP16_MODEL_MIN_VRAM_MB).
static const uint64_t CLI_CONV_REC_MEDIUM_MIN_VRAM_MB = 6 * 1024;
//! Graphics memory the high model needs on DirectML (OC_FULL_MODEL_MIN_VRAM_MB).
static const uint64_t CLI_CONV_REC_HIGH_MIN_VRAM_MB = 9 * 1024;
//! An adapter with less memory of its own is not a graphics card (OC_DISCRETE_MIN_VRAM_MB).
static const uint64_t CLI_CONV_REC_DISCRETE_MIN_VRAM_MB = 2048;

//! One graphics adapter, as the OS lists it.
struct cli_conv_gpu
{
	std::string name;
	uint32_t vendor_id;
	uint64_t dedicated_mb;
	bool software;
};

struct cli_conv_machine
{
	bool windows; //!< the limits above are the Windows ranking; elsewhere: no recommendation
	bool ram_known;
	uint64_t ram_mb;
	bool gpus_known; //!< the adapters were enumerated (the list may still be empty)
	std::vector<cli_conv_gpu> gpus;
};

struct cli_conv_recommendation
{
	std::string task;
	std::string model; //!< the one recommended model
	//! Model name -> one plain line: why it is recommended, or what is different about another one.
	std::vector<std::pair<std::string, std::string>> notes;
};

//! Does any variant of @p m run on execution provider @p ep ("dml", "openvino", "cpu")?
static inline bool
cli_conv_model_has_ep(const conv_pack_model *m, const char *ep)
{
	for (uint32_t v = 0; v < m->variant_count; v++) {
		const std::string list = std::string(",") + m->variants[v].ep + ",";
		if (list.find(std::string(",") + ep + ",") != std::string::npos) {
			return true;
		}
	}
	return false;
}

//! What an adapter name says about an Intel GPU for the larger models.
enum cli_conv_intel
{
	CLI_CONV_INTEL_NONE, //!< no Intel GPU, or one that is too slow
	CLI_CONV_INTEL_UNSURE,
	CLI_CONV_INTEL_OK,
};

static inline cli_conv_intel
cli_conv_intel_class(const std::vector<cli_conv_gpu> &gpus)
{
	cli_conv_intel best = CLI_CONV_INTEL_NONE;
	for (const cli_conv_gpu &g : gpus) {
		if (g.software || g.vendor_id != 0x8086u) {
			continue;
		}
		if (g.name.find("UHD") != std::string::npos || g.name.find("HD Graphics") != std::string::npos) {
			continue;
		}
		if (g.name.find("Arc") != std::string::npos || g.name.find("Iris Xe") != std::string::npos ||
		    g.name.find("Iris(R) Xe") != std::string::npos) {
			return CLI_CONV_INTEL_OK;
		}
		best = CLI_CONV_INTEL_UNSURE;
	}
	return best;
}

/*!
 * The recommendation per task of @p pack whose `defaults` offer a choice between
 * buildable models. Empty when there is none to make on @p mc.
 */
static inline std::vector<cli_conv_recommendation>
cli_conv_models_recommend(const conv_pack *pack, const cli_conv_machine &mc)
{
	std::vector<cli_conv_recommendation> out;
	if (!mc.windows || !mc.ram_known || !mc.gpus_known) {
		return out;
	}
	// The graphics card: not Intel, not software, with memory of its own; the largest one.
	const cli_conv_gpu *card = nullptr;
	for (const cli_conv_gpu &g : mc.gpus) {
		if (!g.software && g.vendor_id != 0x8086u && g.vendor_id != 0x1414u &&
		    g.dedicated_mb >= CLI_CONV_REC_DISCRETE_MIN_VRAM_MB &&
		    (card == nullptr || g.dedicated_mb > card->dedicated_mb)) {
			card = &g;
		}
	}
	const cli_conv_intel intel = cli_conv_intel_class(mc.gpus);
	const bool enough_ram = mc.ram_mb >= CLI_CONV_REC_MIN_RAM_MB;

	for (uint32_t d = 0; d < pack->default_count; d++) {
		const conv_pack_default &def = pack->defaults[d];
		const auto buildable = [pack](const char *name) -> const conv_pack_model * {
			const conv_pack_model *m = name[0] != '\0' ? conv_pack_find_model(pack, name) : nullptr;
			return m != nullptr && m->buildable ? m : nullptr;
		};
		const conv_pack_model *low = buildable(def.low);
		const conv_pack_model *medium = buildable(def.medium);
		const conv_pack_model *high = buildable(def.high);
		if (low == nullptr || ((medium == nullptr || medium == low) && (high == nullptr || high == low))) {
			continue; // nothing to choose between
		}
		const auto on_card = [&](const conv_pack_model *m, uint64_t min_mb) {
			return m != nullptr && m != low && enough_ram && card != nullptr &&
			       card->dedicated_mb >= min_mb && cli_conv_model_has_ep(m, "dml");
		};
		const bool medium_on_card = on_card(medium, CLI_CONV_REC_MEDIUM_MIN_VRAM_MB);
		const bool high_on_card = on_card(high, CLI_CONV_REC_HIGH_MIN_VRAM_MB);
		const bool high_on_intel =
		    high != nullptr && high != low && enough_ram && cli_conv_model_has_ep(high, "openvino");

		const conv_pack_model *pick = low;
		std::string why;
		if (!enough_ram) {
			why = "Runs on the processor: the larger models need 16 GB of memory";
		} else if (medium_on_card || high_on_card) {
			pick = medium_on_card ? medium : high;
			why = card->vendor_id == 0x10deu   ? "Runs on your NVIDIA graphics card"
			      : card->vendor_id == 0x1002u ? "Runs on your AMD graphics card"
			                                   : "Runs on your graphics card";
		} else if (high_on_intel && intel == CLI_CONV_INTEL_OK) {
			pick = high;
			why = "Runs on your Intel graphics";
		} else if (high_on_intel && intel == CLI_CONV_INTEL_UNSURE) {
			continue; // the name does not say whether it is fast enough: no recommendation
		} else if (card != nullptr) {
			why = "Runs on the processor: the larger models need a graphics card with more memory";
		} else {
			why = "Runs on the processor: this PC has no graphics card the larger models can use";
		}

		cli_conv_recommendation r;
		r.task = def.task;
		r.model = pick->name;
		r.notes.emplace_back(pick->name, why);
		for (const conv_pack_model *m : {low, medium, high}) {
			bool done = m == nullptr;
			for (const auto &n : r.notes) {
				done = done || n.first == m->name;
			}
			if (done) {
				continue;
			}
			const char *note;
			if (m != low && !enough_ram) {
				note = "Needs 16 GB of memory";
			} else if (m == high && high_on_card) {
				note = "Uses more graphics memory";
			} else if (pick == high && m == low && cli_conv_model_has_ep(m, "openvino") && !high_on_card) {
				note = "Smaller and less precise";
			} else if (!cli_conv_model_has_ep(m, "cpu") && !cli_conv_model_has_ep(m, "openvino")) {
				note = card != nullptr ? "Not used on this PC: needs a graphics card with more memory"
				                       : "Not used on this PC: needs an NVIDIA or AMD graphics card";
			} else if (intel != CLI_CONV_INTEL_NONE) {
				note = "Slower on this PC";
			} else {
				note = "Slower: runs on the processor";
			}
			r.notes.emplace_back(m->name, note);
		}
		out.push_back(r);
	}
	return out;
}

//! The note for @p model, or NULL when @p recs says nothing about it. @p recommended: it is the pick.
static inline const char *
cli_conv_recommend_note(const std::vector<cli_conv_recommendation> &recs, const char *model, bool *recommended)
{
	*recommended = false;
	for (const cli_conv_recommendation &r : recs) {
		for (const auto &n : r.notes) {
			if (n.first == model) {
				*recommended = r.model == model;
				return n.second.c_str();
			}
		}
	}
	return nullptr;
}
