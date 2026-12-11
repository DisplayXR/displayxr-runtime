// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli conv models fetch` (cli_conv_models_pick.h): a licence
 *         shared by several builds is announced once per run, and
 *         `--model auto` names what the provider's capability row says it loads.
 */

#include "catch_amalgamated.hpp"

#include "cli_conv_models_pick.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace {

//! A pack shaped like the SHARP one: three buildable models, one checkpoint licence.
std::unique_ptr<conv_pack>
shared_licence_pack()
{
	std::unique_ptr<conv_pack> p(new conv_pack());
	std::memset(p.get(), 0, sizeof(*p));
	std::snprintf(p->pack, sizeof(p->pack), "%s", "dxr-test-sharp");
	std::snprintf(p->provider, sizeof(p->provider), "%s", "open-conversion");
	const char *names[] = {"m-int4", "m-full", "m-fp16"};
	for (uint32_t i = 0; i < 3; i++) {
		conv_pack_model &m = p->models[p->model_count++];
		std::snprintf(m.name, sizeof(m.name), "%s", names[i]);
		std::snprintf(m.task, sizeof(m.task), "%s", "splats-mono");
		conv_pack_build &b = p->builds[p->build_count++];
		b.model = i;
		b.source_count = 1;
		std::snprintf(b.sources[0].license.id, sizeof(b.sources[0].license.id), "%s", "upstream-licence");
		std::snprintf(b.sources[0].license.name, sizeof(b.sources[0].license.name), "%s", "Upstream licence");
	}
	return p;
}

struct rows
{
	std::vector<xrt_status_conv_provider> providers;
	std::vector<xrt_status_conv_task> tasks;

	uint32_t
	provider(const char *id)
	{
		xrt_status_conv_provider p;
		std::memset(&p, 0, sizeof(p));
		std::snprintf(p.id, sizeof(p.id), "%s", id);
		providers.push_back(p);
		return (uint32_t)providers.size() - 1;
	}

	void
	row(uint32_t provider, const char *task, const char *model, bool selected, uint32_t order)
	{
		xrt_status_conv_task t;
		std::memset(&t, 0, sizeof(t));
		t.provider = provider;
		std::snprintf(t.task_name, sizeof(t.task_name), "%s", task);
		std::snprintf(t.model_id, sizeof(t.model_id), "%s", model);
		t.selected = selected;
		t.order = order;
		tasks.push_back(t);
	}

	std::vector<cli_conv_auto_pick>
	pick(const conv_pack *p) const
	{
		return cli_conv_models_auto(p, tasks.data(), (uint32_t)tasks.size(), providers.data(),
		                            (uint32_t)providers.size());
	}
};

} // namespace

TEST_CASE("cli_conv_licences: a licence shared by three builds is announced once")
{
	auto p = shared_licence_pack();
	std::set<std::string> announced;
	auto first = cli_conv_licences_to_announce(p.get(), {"upstream-licence"}, announced);
	REQUIRE(first.size() == 1);
	CHECK(std::string(first[0]->id) == "upstream-licence");
	// The same flag twice: still once.
	announced.clear();
	CHECK(cli_conv_licences_to_announce(p.get(), {"upstream-licence", "upstream-licence"}, announced).size() == 1);
	// A second call in the same run (another pack, the same licence): nothing more.
	CHECK(cli_conv_licences_to_announce(p.get(), {"upstream-licence"}, announced).empty());
}

TEST_CASE("cli_conv_licences: only what --accept-license names, each distinct id once")
{
	auto p = shared_licence_pack();
	std::snprintf(p->builds[2].sources[0].license.id, sizeof(p->builds[2].sources[0].license.id), "%s", "other");
	std::set<std::string> announced;
	CHECK(cli_conv_licences_to_announce(p.get(), {"not-in-pack"}, announced).empty());
	auto both = cli_conv_licences_to_announce(p.get(), {"other", "upstream-licence"}, announced);
	REQUIRE(both.size() == 2);
	CHECK(std::string(both[0]->id) == "upstream-licence"); // pack order, not flag order
	CHECK(std::string(both[1]->id) == "other");
}

TEST_CASE("cli_conv_models_auto: the provider's capability row names the model")
{
	auto p = shared_licence_pack();
	rows r;
	const uint32_t open = r.provider("open-conversion");
	const uint32_t other = r.provider("leia-conversion");
	r.row(other, "splats-mono", "m-full", true, 0); // another provider's row never counts
	r.row(open, "splats-mono", "m-int4", false, 1);
	auto k = r.pick(p.get());
	REQUIRE(k.size() == 1);
	CHECK(k[0].model == "m-int4");
	CHECK(k[0].task == "splats-mono");
	CHECK(k[0].provider == "open-conversion");
	CHECK_FALSE(k[0].selected);
}

TEST_CASE("cli_conv_models_auto: the selected row wins, then selection order")
{
	auto p = shared_licence_pack();
	rows r;
	const uint32_t open = r.provider("open-conversion");
	r.row(open, "splats-mono", "m-int4", false, 2);
	r.row(open, "splats-mono", "m-full", false, 1);
	CHECK(r.pick(p.get())[0].model == "m-full");
	r.row(open, "splats-mono", "m-fp16", true, 3);
	auto k = r.pick(p.get());
	REQUIRE(k.size() == 1);
	CHECK(k[0].model == "m-fp16");
	CHECK(k[0].selected);
}

TEST_CASE("cli_conv_models_auto: one pick per task; nothing when no row names a pack model")
{
	auto p = shared_licence_pack();
	std::snprintf(p->models[1].task, sizeof(p->models[1].task), "%s", "depth-mono");
	rows r;
	const uint32_t open = r.provider("open-conversion");
	CHECK(r.pick(p.get()).empty());                       // no rows at all
	r.row(open, "splats-mono", "not-this-pack", true, 0); // a model of another pack
	r.row(open, "depth-mono", "", true, 0);               // a row that names no model
	CHECK(r.pick(p.get()).empty());
	r.row(open, "splats-mono", "m-int4", false, 1);
	r.row(open, "depth-mono", "m-full", true, 0);
	auto k = r.pick(p.get());
	REQUIRE(k.size() == 2);
	CHECK(k[0].task == "splats-mono");
	CHECK(k[0].model == "m-int4");
	CHECK(k[1].task == "depth-mono");
	CHECK(k[1].model == "m-full");
}
