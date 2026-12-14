// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Conversion-provider diagnostics (ADR-053, #2006): the status
 *        snapshot's conversion rows, their DIAG reply size, the `conversion`
 *        generation, the CONV_* warnings, the `conv list --json` schema, and
 *        the headless pass + selftest exit-13 path on stub providers.
 *
 * Host-only, no GPU, no registry: stub DLLs are handed to the headless pass
 * by path (tests_conv_snapshot_stub.c), like tests_conversion_loader.
 */

#include "target_component_loader.h"
#include "target_conv_status.h"
#include "target_conversion_plugin_loader.h"
#include "target_plugin_loader.h"
#include "target_status_snapshot.h"

#include "conversion/conv_readiness.h"
#include "conversion/conv_registry.h"

#include "util/u_status_snapshot.h"
#include "xrt/xrt_conversion_plugin.h"
#include "xrt/xrt_display_status.h"

#ifdef TESTS_HAVE_CLI_QUERY
#include "cli_query.h"
#endif

#include "catch_amalgamated.hpp"

#include <cjson/cJSON.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

void
set_env(const char *name, const char *value)
{
#ifdef _WIN32
	_putenv_s(name, value != nullptr ? value : "");
#else
	if (value != nullptr) {
		setenv(name, value, 1);
	} else {
		unsetenv(name);
	}
#endif
}

void
cpy(char *dst, size_t cap, const char *s)
{
	std::snprintf(dst, cap, "%s", s);
}

xrt_status_conv_provider
provider(const char *id)
{
	xrt_status_conv_provider p;
	std::memset(&p, 0, sizeof(p));
	cpy(p.id, sizeof(p.id), id);
	cpy(p.name, sizeof(p.name), id);
	cpy(p.load, sizeof(p.load), "NEGOTIATED");
	p.abi = 1;
	p.probe_order = 100;
	p.enabled = true;
	p.described = true;
	p.cap_count = 1;
	p.licence_class = XRT_CONV_LICENCE_PERMISSIVE;
	return p;
}

xrt_status_conv_task
task(uint32_t prov, uint32_t t, const char *name, uint32_t state, bool selected, uint32_t order)
{
	xrt_status_conv_task r;
	std::memset(&r, 0, sizeof(r));
	r.provider = prov;
	r.task = t;
	cpy(r.task_name, sizeof(r.task_name), name);
	r.cap_id = 1;
	r.state = state;
	cpy(r.state_name, sizeof(r.state_name), "READY");
	cpy(r.reason_name, sizeof(r.reason_name), "none");
	r.selected = selected;
	r.order = order;
	cpy(r.verdict, sizeof(r.verdict), selected ? "selected" : "behind");
	r.lanes = XRT_CONV_LANE_STREAM;
	r.licence_class = XRT_CONV_LICENCE_PERMISSIVE;
	return r;
}

//! A healthy service snapshot with one provider serving depth-video.
std::unique_ptr<xrt_status_snapshot>
healthy()
{
	auto s = std::make_unique<xrt_status_snapshot>();
	std::memset(s.get(), 0, sizeof(*s));
	s->schema = XRT_STATUS_SCHEMA;
	s->source = XRT_STATUS_SOURCE_SERVICE;
	s->generation = {3, 7, 11};
	s->conv_provider_count = 1;
	s->conv_providers[0] = provider("sim-conversion");
	s->conv_task_count = 1;
	s->conv_tasks[0] = task(0, XRT_CONV_TASK_DEPTH_VIDEO, "depth-video", XRT_CONV_STATE_READY, true, 0);
	return s;
}

bool
has_warning(const xrt_status_snapshot &s, const char *code)
{
	for (uint32_t i = 0; i < s.warning_count; i++) {
		if (std::strcmp(s.warnings[i].code, code) == 0) {
			return true;
		}
	}
	return false;
}

const xrt_status_warning *
find_warning(const xrt_status_snapshot &s, const char *code)
{
	for (uint32_t i = 0; i < s.warning_count; i++) {
		if (std::strcmp(s.warnings[i].code, code) == 0) {
			return &s.warnings[i];
		}
	}
	return nullptr;
}

} // namespace


/*
 *
 * Wire: one row per DIAG reply, under 1 KB.
 *
 */

TEST_CASE("conv snapshot: each row reply fits the 1 KB DIAG limit", "[conv_snapshot]")
{
	// What a system_get_conv_*_row reply carries: result code + row + generation.
	struct provider_reply
	{
		int32_t result;
		xrt_status_conv_provider row;
		xrt_status_generation generation;
	};
	struct task_reply
	{
		int32_t result;
		xrt_status_conv_task row;
		xrt_status_generation generation;
	};
	STATIC_REQUIRE(sizeof(provider_reply) <= XRT_STATUS_CONV_ROW_REPLY_MAX);
	STATIC_REQUIRE(sizeof(task_reply) <= XRT_STATUS_CONV_ROW_REPLY_MAX);
	STATIC_REQUIRE(XRT_STATUS_CONV_ROW_REPLY_MAX == 1024);
	// The roadmap's caps (§6.1): <= 8 providers, <= 32 task rows.
	STATIC_REQUIRE(XRT_STATUS_MAX_CONV_PROVIDERS == 8);
	STATIC_REQUIRE(XRT_STATUS_MAX_CONV_TASKS == 32);
	// The head does NOT carry the rows (it would grow by ~20 KB): counts only.
	STATIC_REQUIRE(sizeof(xrt_status_head) + sizeof(xrt_status_conv_provider) < sizeof(xrt_status_snapshot));
	INFO("provider row " << sizeof(xrt_status_conv_provider) << " B, task row " << sizeof(xrt_status_conv_task)
	                     << " B");
	CHECK(sizeof(provider_reply) <= 1024);
}

TEST_CASE("conv snapshot: the head carries the row counts, and round-trips them", "[conv_snapshot]")
{
	auto s = healthy();
	xrt_status_head head;
	u_status_snapshot_get_head(s.get(), &head);
	CHECK(head.conv_provider_count == 1);
	CHECK(head.conv_task_count == 1);
	CHECK(head.generation.conversion == 11);

	auto back = std::make_unique<xrt_status_snapshot>();
	u_status_snapshot_set_head(back.get(), &head);
	CHECK(back->conv_provider_count == 1);
	CHECK(back->conv_task_count == 1);
	CHECK(back->conv_providers[0].id[0] == '\0'); // rows come separately, by index

	// Clamped, never trusted.
	head.conv_provider_count = 1000;
	head.conv_task_count = 1000;
	u_status_snapshot_set_head(back.get(), &head);
	CHECK(back->conv_provider_count == XRT_STATUS_MAX_CONV_PROVIDERS);
	CHECK(back->conv_task_count == XRT_STATUS_MAX_CONV_TASKS);
}

TEST_CASE("conv snapshot: a readiness transition moves the generation", "[conv_snapshot]")
{
	xrt_status_generation a = {3, 7, 11};
	xrt_status_generation b = a;
	CHECK(u_status_generation_equal(&a, &b));
	b.conversion++; // the core bumps it on every readiness transition
	CHECK_FALSE(u_status_generation_equal(&a, &b));
	b = a;
	b.status++;
	CHECK_FALSE(u_status_generation_equal(&a, &b));
}

namespace {
struct ActivityCall
{
	std::string provider;
	uint32_t cap_id;
	bool composed;
};

//! A scripted target_conv_activity_fn: "fake" cap 1 has 2 streams + 1 job, its composed row 3 streams.
void
fake_activity(void *ud, const char *provider_id, uint32_t cap_id, bool composed, uint32_t *streams, uint32_t *jobs)
{
	auto *calls = static_cast<std::vector<ActivityCall> *>(ud);
	calls->push_back({provider_id, cap_id, composed});
	*streams = 0;
	*jobs = 0;
	if (std::strcmp(provider_id, "fake") == 0 && cap_id == 1) {
		*streams = composed ? 3u : 2u;
		*jobs = composed ? 0u : 1u;
	}
}
} // namespace

TEST_CASE("conv snapshot: streams / jobs columns come from the live core per task row (#2029)", "[conv_snapshot]")
{
	auto st = std::make_unique<target_conv_status>();
	std::memset(st.get(), 0, sizeof(*st));
	st->provider_count = 2;
	st->providers[0] = provider("other");
	st->providers[1] = provider("fake");
	st->task_count = 4;
	st->tasks[0] = task(1, XRT_CONV_TASK_DEPTH_VIDEO, "depth-video", XRT_CONV_STATE_READY, true, 0);
	st->tasks[1] = task(1, XRT_CONV_TASK_VIEWS_MONO, "views-mono", XRT_CONV_STATE_READY, true, 0);
	st->tasks[1].composed = true;
	st->tasks[2] = task(0, XRT_CONV_TASK_DEPTH_VIDEO, "depth-video", XRT_CONV_STATE_READY, false, 1);
	// A row whose provider fell off the provider table: never asked, reads 0.
	st->tasks[3] =
	    task(XRT_STATUS_CONV_NO_PROVIDER, XRT_CONV_TASK_DEPTH_MONO, "depth-mono", XRT_CONV_STATE_READY, false, 0);
	st->tasks[3].streams = 9; // stale values are cleared

	std::vector<ActivityCall> calls;
	target_conv_status_fill_activity(st.get(), fake_activity, &calls);
	REQUIRE(calls.size() == 3);
	CHECK(calls[0].provider == "fake");
	CHECK_FALSE(calls[0].composed);
	CHECK(calls[1].composed);
	CHECK(calls[2].provider == "other");
	CHECK(st->tasks[0].streams == 2);
	CHECK(st->tasks[0].jobs_queued == 1);
	CHECK(st->tasks[1].streams == 3);
	CHECK(st->tasks[1].jobs_queued == 0);
	CHECK(st->tasks[2].streams == 0);
	CHECK(st->tasks[3].streams == 0);

	// The columns reach the snapshot (and so `conv status` / the dashboard).
	auto snap = std::make_unique<xrt_status_snapshot>();
	std::memset(snap.get(), 0, sizeof(*snap));
	target_conv_status_to_snapshot(st.get(), snap.get());
	CHECK(snap->conv_tasks[0].streams == 2);
	CHECK(snap->conv_tasks[0].jobs_queued == 1);

	// No callback (the headless pass): untouched, no crash.
	target_conv_status_fill_activity(st.get(), nullptr, nullptr);
	CHECK(st->tasks[0].streams == 2);
}

namespace {

//! One described capability row for @p provider, as a describe would leave it.
void
add_live_row(conv_registry &reg, uint32_t provider, uint32_t cap_id, uint32_t task_id)
{
	conv_cap_row &row = reg.rows[reg.row_count++];
	std::memset(&row, 0, sizeof(row));
	row.provider = provider;
	row.cap.struct_size = sizeof(row.cap);
	row.cap.cap_id = cap_id;
	row.cap.task = task_id;
	row.cap.lanes = XRT_CONV_LANE_STREAM;
	row.cap.input_kinds = XRT_CONV_INPUT_MONO;
	row.cap.outputs = XRT_CONV_OUT_DEPTH;
	row.cap.licence_class = XRT_CONV_LICENCE_PERMISSIVE;
	row.cap.depth_kind = XRT_CONV_DEPTH_AFFINE_INVERSE;
	conv_readiness_init(&row.rd);
	conv_readiness_event e{};
	e.type = CONV_EV_DESCRIBED;
	e.now_ns = 1;
	conv_readiness_apply(&row.rd, &e);
	reg.providers[provider].described = true;
}

std::string
bound(const target_conv_status &st, uint32_t task_id)
{
	const char *id = target_conv_status_bound_provider(&st, task_id, 0, nullptr, nullptr, 0);
	return id != nullptr ? id : "";
}

} // namespace

TEST_CASE("conv snapshot: the live rows follow a rebound and a removed registration (spec 3.8.1)", "[conv_snapshot]")
{
	// The service's live path (target_conv_status_from_registry): the running
	// core's registry plus the loader rows the service holds.
	auto reg = std::make_unique<conv_registry>();
	conv_registry_init(reg.get());
	conv_provider_desc da{};
	da.id = "acme-conversion";
	da.probe_order = 50;
	da.hosting = CONV_HOSTING_SATELLITE;
	da.enabled = true;
	da.binary_path = "/opt/old/acme-conversion.so";
	conv_provider_desc dopen{};
	dopen.id = "open-conversion";
	dopen.probe_order = 200;
	dopen.hosting = CONV_HOSTING_SATELLITE;
	dopen.enabled = true;
	dopen.binary_path = "/opt/open/open-conversion.so";
	REQUIRE(conv_registry_add(reg.get(), &da) == 0);
	REQUIRE(conv_registry_add(reg.get(), &dopen) == 1);
	add_live_row(*reg, 0, 1, XRT_CONV_TASK_DEPTH_MONO);
	add_live_row(*reg, 1, 1, XRT_CONV_TASK_DEPTH_MONO);

	std::vector<xrt_conversion_plugin_entry> entries(2);
	std::memset(entries.data(), 0, sizeof(entries[0]) * entries.size());
	cpy(entries[0].id, sizeof(entries[0].id), "acme-conversion");
	cpy(entries[0].version, sizeof(entries[0].version), "0.0.9");
	cpy(entries[0].binary_path, sizeof(entries[0].binary_path), "/opt/old/acme-conversion.so");
	cpy(entries[1].id, sizeof(entries[1].id), "open-conversion");
	cpy(entries[1].version, sizeof(entries[1].version), "1.0.0");
	cpy(entries[1].binary_path, sizeof(entries[1].binary_path), "/opt/open/open-conversion.so");

	auto st = std::make_unique<target_conv_status>();
	target_conv_status_from_registry(reg.get(), entries.data(), 2, nullptr, st.get());
	REQUIRE(st->provider_count == 2);
	CHECK(std::string(st->providers[0].binary) == "/opt/old/acme-conversion.so");
	CHECK(bound(*st, XRT_CONV_TASK_DEPTH_MONO) == "acme-conversion");

	// An installer takes the row over at a new path: the service re-reads the
	// whole row and rebinds the core's registry. Version AND binary move
	// together (the bug: only the version did, so the reader classified the
	// provenance of a file that no longer existed).
	cpy(entries[0].version, sizeof(entries[0].version), "0.1.0");
	cpy(entries[0].binary_path, sizeof(entries[0].binary_path), "/opt/new/AcmeConversion/acme-conversion.so");
	conv_provider_desc nd = da;
	nd.binary_path = entries[0].binary_path;
	nd.binary_size = 10;
	nd.binary_mtime = 20;
	REQUIRE(conv_registry_rebind(reg.get(), 0, &nd));
	target_conv_status_from_registry(reg.get(), entries.data(), 2, nullptr, st.get());
	REQUIRE(st->provider_count == 2);
	CHECK(std::string(st->providers[0].id) == "acme-conversion");
	CHECK(std::string(st->providers[0].version) == "0.1.0");
	CHECK(std::string(st->providers[0].binary) == "/opt/new/AcmeConversion/acme-conversion.so");
	CHECK(st->providers[0].enabled);
	CHECK(bound(*st, XRT_CONV_TASK_DEPTH_MONO) == "acme-conversion");

	// The provider is uninstalled: its row is gone. The core keeps the slot,
	// the snapshot reads as if it had never been installed, and the next
	// provider serves.
	conv_registry_set_registered(reg.get(), 0, false);
	target_conv_status_from_registry(reg.get(), entries.data(), 2, nullptr, st.get());
	REQUIRE(st->provider_count == 1);
	CHECK(std::string(st->providers[0].id) == "open-conversion");
	CHECK(st->registered == 1);
	for (uint32_t i = 0; i < st->task_count; i++) {
		CAPTURE(i);
		REQUIRE(st->tasks[i].provider < st->provider_count);
		CHECK(std::string(st->providers[st->tasks[i].provider].id) == "open-conversion");
	}
	CHECK(bound(*st, XRT_CONV_TASK_DEPTH_MONO) == "open-conversion");
	char why[160] = {0};
	CHECK(target_conv_status_bound_provider(st.get(), XRT_CONV_TASK_DEPTH_MONO, 0, "acme-conversion", why,
	                                        sizeof(why)) == nullptr);
	CHECK(std::string(why).find("not a registered provider") != std::string::npos);

	// Reinstalled: listed and selected again.
	conv_registry_set_registered(reg.get(), 0, true);
	reg->providers[0].enabled = true;
	add_live_row(*reg, 0, 1, XRT_CONV_TASK_DEPTH_MONO);
	target_conv_status_from_registry(reg.get(), entries.data(), 2, nullptr, st.get());
	REQUIRE(st->provider_count == 2);
	CHECK(bound(*st, XRT_CONV_TASK_DEPTH_MONO) == "acme-conversion");
}

namespace {
//! A satellite host that only answers conv_host_ops::get_load_failure.
struct load_failure_host
{
	conv_host base{};
	conv_host_ops ops{};
	int32_t code = 0;
};

int32_t
load_failure_of(conv_host *h)
{
	return reinterpret_cast<load_failure_host *>(h)->code;
}
} // namespace

TEST_CASE("conv snapshot: the live row of a satellite whose probe declined reads PROBE_DECLINED (#2798)",
          "[conv_snapshot]")
{
	// The service never loads a satellite-hosted provider, so its loader row
	// stays NOT_LOADED ("hosted in displayxr-conversion-host") whatever the
	// host process did. A host that exited 16 (its probe declined) used to
	// read exactly like one that was never started.
	auto reg = std::make_unique<conv_registry>();
	conv_registry_init(reg.get());
	load_failure_host sim;
	sim.base.ops = &sim.ops;
	sim.ops.get_load_failure = load_failure_of;
	conv_provider_desc dsim{};
	dsim.id = "sim-conversion";
	dsim.probe_order = 900;
	dsim.hosting = CONV_HOSTING_SATELLITE;
	dsim.enabled = true;
	dsim.binary_path = "/opt/sim/sim-conversion.so";
	dsim.host = &sim.base;
	REQUIRE(conv_registry_add(reg.get(), &dsim) == 0);

	std::vector<xrt_conversion_plugin_entry> entries(1);
	std::memset(entries.data(), 0, sizeof(entries[0]));
	cpy(entries[0].id, sizeof(entries[0].id), "sim-conversion");
	cpy(entries[0].version, sizeof(entries[0].version), "1.0.0");
	cpy(entries[0].binary_path, sizeof(entries[0].binary_path), "/opt/sim/sim-conversion.so");
	cpy(entries[0].reason, sizeof(entries[0].reason), "hosted in displayxr-conversion-host");
	entries[0].enabled = true;
	entries[0].status = XRT_CONV_LOAD_NOT_LOADED;

	auto st = std::make_unique<target_conv_status>();

	// Not started yet (or starting): as before.
	target_conv_status_from_registry(reg.get(), entries.data(), 1, nullptr, st.get());
	REQUIRE(st->provider_count == 1);
	CHECK(std::string(st->providers[0].load) == "NOT_LOADED");
	CHECK(std::string(st->providers[0].hint) == "hosted in displayxr-conversion-host");

	// Its host exited 16 before it was up: the headless pass's word, and the
	// same kind of hint ("probe returned -17").
	sim.code = 16;
	target_conv_status_from_registry(reg.get(), entries.data(), 1, nullptr, st.get());
	REQUIRE(st->provider_count == 1);
	const xrt_status_conv_provider &row = st->providers[0];
	CHECK(std::string(row.load) == "PROBE_DECLINED");
	CHECK(std::string(row.hint).rfind("probe returned -17", 0) == 0);
	CHECK(row.hosting == XRT_STATUS_CONV_HOSTING_SATELLITE);
	CHECK(row.enabled);
	CHECK_FALSE(row.described);
	CHECK(row.cap_count == 0u);
	CHECK(st->task_count == 0u); // nothing to select

	// The snapshot the service serves (and `conv list --json` prints) carries the same word.
	auto snap = std::make_unique<xrt_status_snapshot>();
	std::memset(snap.get(), 0, sizeof(*snap));
	target_conv_status_to_snapshot(st.get(), snap.get());
	REQUIRE(snap->conv_provider_count == 1u);
	CHECK(std::string(snap->conv_providers[0].load) == "PROBE_DECLINED");

	// Other terminal host exits keep their current reading (the row is not
	// re-labelled): 10 = ABI reject, 11 = negotiate / describe failed, ...
	for (int32_t code : {10, 11, 13, 14}) {
		CAPTURE(code);
		sim.code = code;
		target_conv_status_from_registry(reg.get(), entries.data(), 1, nullptr, st.get());
		REQUIRE(st->provider_count == 1);
		CHECK(std::string(st->providers[0].load) == "NOT_LOADED");
		CHECK(std::string(st->providers[0].hint) == "hosted in displayxr-conversion-host");
	}

	// Retried and up (or rebound to another binary): the host reports 0 again.
	sim.code = 0;
	target_conv_status_from_registry(reg.get(), entries.data(), 1, nullptr, st.get());
	CHECK(std::string(st->providers[0].load) == "NOT_LOADED");

	// A host without the op (in-service): the helper answers 0.
	sim.ops.get_load_failure = nullptr;
	sim.code = 16;
	CHECK(conv_host_get_load_failure(&sim.base) == 0);
	CHECK(conv_host_get_load_failure(nullptr) == 0);
}


/*
 *
 * Warnings.
 *
 */

TEST_CASE("conv snapshot: a healthy table raises no CONV_* warning", "[conv_snapshot][warnings]")
{
	auto s = healthy();
	u_status_warnings_derive(s.get());
	for (uint32_t i = 0; i < s->warning_count; i++) {
		CHECK(std::strncmp(s->warnings[i].code, "CONV_", 5) != 0);
	}
}

TEST_CASE("conv snapshot: CONV_CRASH_LOOP on FAILED(crash_loop)", "[conv_snapshot][warnings]")
{
	auto s = healthy();
	s->conv_tasks[0].state = XRT_CONV_STATE_FAILED;
	s->conv_tasks[0].reason = XRT_CONV_FAIL_CRASH_LOOP;
	s->conv_tasks[0].selected = false;
	u_status_warnings_derive(s.get());
	const xrt_status_warning *w = find_warning(*s, U_STATUS_W_CONV_CRASH_LOOP);
	REQUIRE(w != nullptr);
	CHECK(w->level == XRT_STATUS_LEVEL_CRITICAL);
	CHECK(std::string(w->text).find("sim-conversion") != std::string::npos);

	// Any other FAILED reason is not a crash loop.
	s->conv_tasks[0].reason = XRT_CONV_FAIL_MODEL;
	u_status_warnings_derive(s.get());
	CHECK_FALSE(has_warning(*s, U_STATUS_W_CONV_CRASH_LOOP));
}

TEST_CASE("conv snapshot: CONV_RESEARCH_MODEL_ENABLED only for a non-exempt selected row", "[conv_snapshot][warnings]")
{
	auto s = healthy();
	s->conv_tasks[0].licence_class = XRT_CONV_LICENCE_RESEARCH_ONLY;
	u_status_warnings_derive(s.get());
	const xrt_status_warning *w = find_warning(*s, U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED);
	REQUIRE(w != nullptr);
	CHECK(w->level == XRT_STATUS_LEVEL_WARN);

	// AllowResearchOnly off: the text does not claim it is on.
	CHECK(std::string(w->text).find("AllowResearchOnly") == std::string::npos);
	CHECK(std::string(w->text).find("research-only") != std::string::npos);
	// On: the text says so.
	s->conv_providers[0].research_opt_in = true;
	u_status_warnings_derive(s.get());
	w = find_warning(*s, U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED);
	REQUIRE(w != nullptr);
	CHECK(std::string(w->text).find("AllowResearchOnly is on") != std::string::npos);

	// UNKNOWN with AllowResearchOnly off is a row nothing settled yet (a clean
	// install's headless `conv list`): no warning, and no false "is on" claim.
	s->conv_providers[0].research_opt_in = false;
	s->conv_tasks[0].licence_class = XRT_CONV_LICENCE_UNKNOWN;
	u_status_warnings_derive(s.get());
	CHECK_FALSE(has_warning(*s, U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED));
	// UNKNOWN with it on: selection really let an undeclared licence through.
	s->conv_providers[0].research_opt_in = true;
	u_status_warnings_derive(s.get());
	w = find_warning(*s, U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED);
	REQUIRE(w != nullptr);
	CHECK(std::string(w->text).find("licence-undeclared") != std::string::npos);
	CHECK(std::string(w->text).find("AllowResearchOnly is on") != std::string::npos);
	// ... except for the grandfathered dp-lift adapter.
	s->conv_providers[0].licence_exempt = true;
	u_status_warnings_derive(s.get());
	CHECK_FALSE(has_warning(*s, U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED));
	// Not selected: nothing serves with it.
	s->conv_providers[0].licence_exempt = false;
	s->conv_tasks[0].selected = false;
	s->conv_tasks[0].order = XRT_STATUS_CONV_NOT_ORDERED;
	u_status_warnings_derive(s.get());
	CHECK_FALSE(has_warning(*s, U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED));
}

TEST_CASE("conv snapshot: CONV_TASK_UNSERVED when ordered candidates all fell through", "[conv_snapshot][warnings]")
{
	auto s = healthy();
	s->conv_task_count = 2;
	s->conv_tasks[0] = task(0, XRT_CONV_TASK_VIEWS_MONO, "views-mono", XRT_CONV_STATE_FAILED, false, 0);
	s->conv_tasks[1] = task(0, XRT_CONV_TASK_VIEWS_MONO, "views-mono", XRT_CONV_STATE_ABSENT, false, 1);
	u_status_warnings_derive(s.get());
	const xrt_status_warning *w = find_warning(*s, U_STATUS_W_CONV_TASK_UNSERVED);
	REQUIRE(w != nullptr);
	CHECK(std::string(w->text).find("views-mono") != std::string::npos);

	// Every row dropped by the filter (e.g. a disabled provider): deliberate, no warning.
	s->conv_tasks[0].order = XRT_STATUS_CONV_NOT_ORDERED;
	s->conv_tasks[1].order = XRT_STATUS_CONV_NOT_ORDERED;
	u_status_warnings_derive(s.get());
	CHECK_FALSE(has_warning(*s, U_STATUS_W_CONV_TASK_UNSERVED));

	// A selected row serves it.
	s->conv_tasks[1].order = 0;
	s->conv_tasks[1].selected = true;
	u_status_warnings_derive(s.get());
	CHECK_FALSE(has_warning(*s, U_STATUS_W_CONV_TASK_UNSERVED));
}

TEST_CASE("conv snapshot: CONV_CPU_STAGING is info", "[conv_snapshot][warnings]")
{
	auto s = healthy();
	s->conv_tasks[0].cpu_staging = true;
	u_status_warnings_derive(s.get());
	const xrt_status_warning *w = find_warning(*s, U_STATUS_W_CONV_CPU_STAGING);
	REQUIRE(w != nullptr);
	CHECK(w->level == XRT_STATUS_LEVEL_INFO);
}


/*
 *
 * JSON: the snapshot keys and the `conv list --json` document.
 *
 */

TEST_CASE("conv snapshot: status JSON adds conv_providers / conv_tasks, schema stays 1", "[conv_snapshot][json]")
{
	auto s = healthy();
	u_status_warnings_derive(s.get());
	cJSON *root = u_status_snapshot_to_cjson(s.get());
	REQUIRE(root != nullptr);
	CHECK(cJSON_GetObjectItem(root, "schema")->valuedouble == 1.0);
	cJSON *gen = cJSON_GetObjectItem(root, "generation");
	REQUIRE(gen != nullptr);
	CHECK(cJSON_GetObjectItem(gen, "conversion")->valuedouble == 11.0);
	CHECK(cJSON_GetObjectItem(gen, "topology") != nullptr); // existing keys untouched
	cJSON *cp = cJSON_GetObjectItem(root, "conv_providers");
	REQUIRE(cJSON_IsArray(cp));
	CHECK(cJSON_GetArraySize(cp) == 1);
	cJSON *ct = cJSON_GetObjectItem(root, "conv_tasks");
	REQUIRE(cJSON_IsArray(ct));
	CHECK(cJSON_GetArraySize(ct) == 1);
	cJSON_Delete(root);
}

TEST_CASE("conv snapshot: `conv list --json` schema", "[conv_snapshot][json]")
{
	auto s = healthy();
	s->conv_tasks[0].licence_class = XRT_CONV_LICENCE_RESEARCH_ONLY;
	u_status_warnings_derive(s.get());
	cJSON *root = u_status_conv_to_cjson(s.get());
	REQUIRE(root != nullptr);

	for (const char *k : {"schema", "source", "generation", "providers", "tasks", "warnings"}) {
		INFO(k);
		CHECK(cJSON_GetObjectItem(root, k) != nullptr);
	}
	CHECK(std::string(cJSON_GetObjectItem(root, "source")->valuestring) == "service");

	cJSON *p = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "providers"), 0);
	REQUIRE(p != nullptr);
	for (const char *k : {"id", "name", "vendor", "version", "load", "binary", "abi", "probe_order", "hosting",
	                      "status", "hint", "enabled", "fallback", "hidden", "licence_exempt", "research_opt_in",
	                      "described", "host_pid", "restarts", "last_exit_code", "adapter_luid", "backend",
	                      "vram_used_mb", "licence_class", "licence_spdx", "cap_count", "bad_descriptors",
	                      "descriptor_error"}) {
		INFO(k);
		CHECK(cJSON_GetObjectItem(p, k) != nullptr);
	}
	CHECK(std::string(cJSON_GetObjectItem(p, "hosting")->valuestring) == "in_service");
	CHECK(std::string(cJSON_GetObjectItem(p, "licence_class")->valuestring) == "PERMISSIVE");

	cJSON *t = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "tasks"), 0);
	REQUIRE(t != nullptr);
	for (const char *k : {"provider_index", "provider", "task", "cap_id", "composed", "state", "reason", "progress",
	                      "selected", "order", "verdict", "stream", "job", "min_views", "max_views",
	                      "licence_class", "backend", "model_id", "typical_latency_ms", "streams", "jobs_queued",
	                      "cpu_staging"}) {
		INFO(k);
		CHECK(cJSON_GetObjectItem(t, k) != nullptr);
	}
	CHECK(std::string(cJSON_GetObjectItem(t, "provider")->valuestring) == "sim-conversion");
	CHECK(std::string(cJSON_GetObjectItem(t, "task")->valuestring) == "depth-video");
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(t, "selected")));

	// Only CONV_* warnings travel in this document.
	cJSON *w = cJSON_GetObjectItem(root, "warnings");
	REQUIRE(cJSON_GetArraySize(w) == 1);
	CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(w, 0), "code")->valuestring) ==
	      U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED);
	cJSON_Delete(root);
}

TEST_CASE("conv snapshot: text shows the CONVERSION section only when there are rows", "[conv_snapshot][text]")
{
	auto s = healthy();
	std::string t(u_status_snapshot_format_text(s.get(), nullptr, 0) + 1, '\0');
	u_status_snapshot_format_text(s.get(), &t[0], t.size());
	CHECK(t.find("CONVERSION  1 provider") != std::string::npos);
	CHECK(t.find("depth-video") != std::string::npos);

	s->conv_provider_count = 0;
	s->conv_task_count = 0;
	std::string e(u_status_snapshot_format_text(s.get(), nullptr, 0) + 1, '\0');
	u_status_snapshot_format_text(s.get(), &e[0], e.size());
	CHECK(e.find("CONVERSION") == std::string::npos);
}


/*
 *
 * The headless pass on stub providers.
 *
 */

TEST_CASE("conv headless: policy subkeys are never providers", "[conv_snapshot][headless]")
{
	CHECK(target_conv_is_policy_subkey("Policy"));
	CHECK(target_conv_is_policy_subkey("PreferredProvider"));
	CHECK(target_conv_is_policy_subkey("Prewarm"));
	CHECK(target_conv_is_policy_subkey("LicenceAccepted"));
	CHECK_FALSE(target_conv_is_policy_subkey("sim-conversion"));
	CHECK_FALSE(target_conv_is_policy_subkey(nullptr));
}

TEST_CASE("conv headless: no provider is a PASS with zero rows", "[conv_snapshot][headless]")
{
	auto st = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(nullptr, 0, nullptr, nullptr, st.get());
	CHECK(st->provider_count == 0);
	CHECK(st->task_count == 0);
	CHECK(st->bad_descriptors == 0);
	CHECK_FALSE(st->dp_lift_declared);
}

#if defined(CONV_SNAP_STUB_GOOD) && defined(CONV_SNAP_STUB_MALFORMED) && defined(CONV_SNAP_STUB_BAD_STATE)

namespace {

xrt_conversion_plugin_entry
stub_entry(const char *id, const char *path, uint32_t order)
{
	xrt_conversion_plugin_entry e;
	std::memset(&e, 0, sizeof(e));
	cpy(e.id, sizeof(e.id), id);
	cpy(e.display_name, sizeof(e.display_name), id);
	cpy(e.binary_path, sizeof(e.binary_path), path);
	cpy(e.source, sizeof(e.source), "test");
	e.probe_order = order;
	e.enabled = true;
	e.status = XRT_CONV_LOAD_NOT_LOADED;
	return e;
}

} // namespace

TEST_CASE("conv headless: a well-formed provider describes, selects, and never warms", "[conv_snapshot][headless]")
{
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", "1"); // stubs live in the build tree (#952 guard)
	target_component_trust_set_enforce_override(0); // unsigned build-tree stubs (ADR-054 N4b PR B)
	xrt_conversion_plugin_entry e[1] = {stub_entry("stub-good", CONV_SNAP_STUB_GOOD, 250)};
	auto st = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(e, 1, nullptr, nullptr, st.get());
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", nullptr);
	target_component_trust_set_enforce_override(-1);

	CHECK(st->registered == 1);
	CHECK(st->negotiated == 1);
	CHECK(st->bad_descriptors == 0);
	REQUIRE(st->provider_count == 1);
	const xrt_status_conv_provider &p = st->providers[0];
	CHECK(std::string(p.id) == "stub-good");
	CHECK(std::string(p.load) == "NEGOTIATED");
	CHECK(p.abi == XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT);
	CHECK(p.cap_count == 2);
	CHECK(p.described);
	CHECK(std::string(p.licence_spdx) == "MIT");

	// depth-video (direct) + views-mono (direct) + views-mono (composed from depth-video).
	bool depth_sel = false, views_direct_sel = false, views_composed_behind = false;
	for (uint32_t i = 0; i < st->task_count; i++) {
		const xrt_status_conv_task &t = st->tasks[i];
		CHECK(t.provider == 0);
		CHECK(t.state == XRT_CONV_STATE_INSTALLED); // the provider's own answer; nothing warmed
		if (t.task == XRT_CONV_TASK_DEPTH_VIDEO && t.selected) {
			depth_sel = true;
		}
		if (t.task == XRT_CONV_TASK_VIEWS_MONO && !t.composed && t.selected) {
			views_direct_sel = true;
			CHECK(t.order == 0);
		}
		if (t.task == XRT_CONV_TASK_VIEWS_MONO && t.composed && !t.selected) {
			views_composed_behind = true;
			CHECK(std::string(t.verdict) == "behind");
		}
	}
	CHECK(depth_sel);
	CHECK(views_direct_sel);
	CHECK(views_composed_behind); // a direct capability before a composed pipeline

	// The binary was unloaded again.
	CHECK(e[0].module == nullptr);
}

TEST_CASE("conv headless: a malformed descriptor is counted (selftest exit 13)", "[conv_snapshot][headless][selftest]")
{
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", "1");
	target_component_trust_set_enforce_override(0); // unsigned build-tree stubs (ADR-054 N4b PR B)
	xrt_conversion_plugin_entry e[2] = {stub_entry("stub-good", CONV_SNAP_STUB_GOOD, 100),
	                                    stub_entry("stub-malformed", CONV_SNAP_STUB_MALFORMED, 200)};
	auto st = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(e, 2, nullptr, nullptr, st.get());
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", nullptr);
	target_component_trust_set_enforce_override(-1);

	CHECK(st->negotiated == 2);
	CHECK(st->bad_descriptors == 1);
	CHECK(std::string(st->bad_note).find("stub-malformed") != std::string::npos);
	CHECK(std::string(st->bad_note).find("EXPLICIT_VIEWPOINTS") != std::string::npos);
	REQUIRE(st->provider_count == 2);
	CHECK(st->providers[1].bad_descriptors == 1);
	CHECK(st->providers[1].cap_count == 0); // the malformed row was dropped

#ifdef TESTS_HAVE_CLI_QUERY
	// The selftest verdict: PASS -> CLI_SELFTEST_BAD_CONVERSION (exit 13).
	STATIC_REQUIRE(CLI_SELFTEST_BAD_CONVERSION == 13);
	auto r = std::make_unique<cli_query_result>();
	std::memset(r.get(), 0, sizeof(*r));
	r->result_code = CLI_SELFTEST_PASS;
	cli_query_apply_conversion(r.get(), st.get());
	CHECK(r->result_code == CLI_SELFTEST_BAD_CONVERSION);
	CHECK((int)r->result_code == 13);
	CHECK(std::string(r->conv_note).find("MALFORMED") != std::string::npos);

	// An earlier failure keeps its own code.
	r->result_code = CLI_SELFTEST_BAD_INFO;
	cli_query_apply_conversion(r.get(), st.get());
	CHECK(r->result_code == CLI_SELFTEST_BAD_INFO);

	// The JSON carries the check and the object CI reads.
	r->result_code = CLI_SELFTEST_PASS;
	cli_query_apply_conversion(r.get(), st.get());
	cJSON *root = cli_query_selftest_to_cjson(r.get());
	cJSON *obj = cJSON_GetObjectItem(root, "conversion_providers");
	REQUIRE(obj != nullptr);
	CHECK(cJSON_GetObjectItem(obj, "count")->valuedouble == 2.0);
	CHECK(cJSON_GetObjectItem(obj, "bad_descriptors")->valuedouble == 1.0);
	bool found = false;
	cJSON *checks = cJSON_GetObjectItem(root, "checks");
	for (int i = 0; i < cJSON_GetArraySize(checks); i++) {
		cJSON *c = cJSON_GetArrayItem(checks, i);
		if (std::string(cJSON_GetObjectItem(c, "name")->valuestring) == "conversion_providers") {
			found = true;
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(c, "ok")));
		}
	}
	CHECK(found);
	CHECK(cJSON_GetObjectItem(root, "result_code")->valuedouble == 13.0);
	cJSON_Delete(root);

	// Absence never fails.
	auto none = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(nullptr, 0, nullptr, nullptr, none.get());
	r->result_code = CLI_SELFTEST_PASS;
	cli_query_apply_conversion(r.get(), none.get());
	CHECK(r->result_code == CLI_SELFTEST_PASS);
#endif
}

TEST_CASE("conv headless: an out-of-range get_state is malformed too", "[conv_snapshot][headless][selftest]")
{
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", "1");
	target_component_trust_set_enforce_override(0); // unsigned build-tree stubs (ADR-054 N4b PR B)
	xrt_conversion_plugin_entry e[1] = {stub_entry("stub-bad-state", CONV_SNAP_STUB_BAD_STATE, 100)};
	auto st = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(e, 1, nullptr, nullptr, st.get());
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", nullptr);
	target_component_trust_set_enforce_override(-1);
	CHECK(st->bad_descriptors == 1);
	CHECK(std::string(st->bad_note).find("out of range") != std::string::npos);
}

TEST_CASE("conv headless: a per-user Enabled = 0 override disables without loading", "[conv_snapshot][headless]")
{
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", "1");
	target_component_trust_set_enforce_override(0); // unsigned build-tree stubs (ADR-054 N4b PR B)
	xrt_conversion_plugin_entry e[1] = {stub_entry("stub-good", CONV_SNAP_STUB_GOOD, 100)};
	auto pol = std::make_unique<target_conv_policy>();
	std::memset(pol.get(), 0, sizeof(*pol));
	pol->override_count = 1;
	cpy(pol->overrides[0].id, sizeof(pol->overrides[0].id), "stub-good");
	pol->overrides[0].enabled = false;
	auto st = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(e, 1, nullptr, pol.get(), st.get());
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", nullptr);
	target_component_trust_set_enforce_override(-1);
	CHECK(st->negotiated == 0);
	REQUIRE(st->provider_count == 1);
	CHECK_FALSE(st->providers[0].enabled);
	CHECK(std::string(st->providers[0].load) == "DISABLED");

	// Policy\Lock ignores the per-user override.
	pol->policy_lock = true;
	xrt_conversion_plugin_entry e2[1] = {stub_entry("stub-good", CONV_SNAP_STUB_GOOD, 100)};
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", "1");
	target_component_trust_set_enforce_override(0); // unsigned build-tree stubs (ADR-054 N4b PR B)
	target_conv_status_build_from_entries(e2, 1, nullptr, pol.get(), st.get());
	set_env("DXR_ALLOW_DEV_PLUGIN_PATHS", nullptr);
	target_component_trust_set_enforce_override(-1);
	CHECK(st->negotiated == 1);
	CHECK(st->providers[0].enabled);
}

#endif

#if defined(CONV_SNAP_SIM_STATIC)
// The shipped sim provider, linked in (sim_conversion_static) -- its DLL needs
// the runtime's own DLLs next to it, which only _package provides.
extern "C" xrt_result_t
xrtConversionPluginNegotiate(uint32_t runtime_api_version,
                             const struct xrt_conversion_plugin_host_iface *host,
                             struct xrt_conversion_plugin_iface **out_iface,
                             uint32_t *out_plugin_api_version);

namespace {
//! A pre-negotiated sim entry, through the headless host (as the loader would).
xrt_conversion_plugin_entry
sim_entry()
{
	xrt_conversion_plugin_entry e;
	std::memset(&e, 0, sizeof(e));
	cpy(e.id, sizeof(e.id), "sim-conversion");
	cpy(e.display_name, sizeof(e.display_name), "DisplayXR Sim Conversion");
	e.probe_order = 250;
	e.enabled = true;
	REQUIRE(target_conversion_plugin_negotiate_with(&e, xrtConversionPluginNegotiate,
	                                                target_conv_status_headless_host()));
	return e;
}
} // namespace

TEST_CASE("conv headless: the shipped sim provider describes cleanly (the CI selftest gate)", "[conv_snapshot][headless]")
{
	// What CI's `selftest --json` sees once sim-conversion is registered with
	// Settings ENABLE = 1: a negotiated provider whose every descriptor passes
	// validation. A failure here is a CI exit 13 waiting to happen.
	set_env("DXR_CONV_SIM_CONVERSION_ENABLE", "1"); // the headless host's env override
	xrt_conversion_plugin_entry e = sim_entry();
	auto st = std::make_unique<target_conv_status>();
	target_conv_status_build_from_entries(&e, 1, nullptr, nullptr, st.get());
	set_env("DXR_CONV_SIM_CONVERSION_ENABLE", nullptr);

	INFO("bad_note: " << st->bad_note);
	CHECK(st->negotiated == 1);
	CHECK(st->bad_descriptors == 0);
	REQUIRE(st->provider_count == 1);
	CHECK(std::string(st->providers[0].load) == "NEGOTIATED");
	CHECK(st->providers[0].fallback);
	CHECK(st->providers[0].cap_count > 0);
	CHECK(st->task_count > 0);

	// The registry Settings value reaches it too (CI registers ENABLE that way).
	xrt_conversion_plugin_entry e2 = sim_entry();
	e2.setting_count = 1;
	cpy(e2.settings[0].key, sizeof(e2.settings[0].key), "ENABLE");
	cpy(e2.settings[0].value, sizeof(e2.settings[0].value), "1");
	target_conv_status_build_from_entries(&e2, 1, nullptr, nullptr, st.get());
	CHECK(st->bad_descriptors == 0);
	REQUIRE(st->provider_count == 1);
	CHECK(st->providers[0].cap_count > 0);

	// Without ENABLE the provider declines its probe cleanly: listed, never failed.
	xrt_conversion_plugin_entry e3 = sim_entry();
	target_conv_status_build_from_entries(&e3, 1, nullptr, nullptr, st.get());
	CHECK(st->bad_descriptors == 0);
	REQUIRE(st->provider_count == 1);
	CHECK(std::string(st->providers[0].load) == "PROBE_DECLINED");
	CHECK(st->providers[0].cap_count == 0);
}

TEST_CASE("conv headless: an unlicensed provider reads UNLICENSED on every row and is never selected (ADR-054 N5)",
          "[conv_snapshot][headless][license]")
{
	auto st = std::make_unique<target_conv_status>();
	auto run = [&](const char *license_sim, const char *license_key) {
		set_env("DXR_CONV_SIM_CONVERSION_ENABLE", "1");
		set_env("DXR_CONV_SIM_CONVERSION_LICENSE_SIM", license_sim);
		set_env("DXR_CONV_SIM_CONVERSION_LICENSE_KEY", license_key);
		xrt_conversion_plugin_entry e = sim_entry();
		target_conv_status_build_from_entries(&e, 1, nullptr, nullptr, st.get());
		set_env("DXR_CONV_SIM_CONVERSION_ENABLE", nullptr);
		set_env("DXR_CONV_SIM_CONVERSION_LICENSE_SIM", nullptr);
		set_env("DXR_CONV_SIM_CONVERSION_LICENSE_KEY", nullptr);
		REQUIRE(st->provider_count == 1);
		REQUIRE(st->task_count > 0);
	};
	auto selected = [&] {
		uint32_t n = 0;
		for (uint32_t i = 0; i < st->task_count; i++) {
			n += st->tasks[i].selected ? 1u : 0u;
		}
		return n;
	};

	// Nothing scripted (every existing provider): no licence to report, selection as before.
	run(nullptr, nullptr);
	CHECK(st->providers[0].licence.state == XRT_COMPONENT_LICENSE_NOT_APPLICABLE);
	const uint32_t baseline = selected();
	CHECK(baseline > 0);

	// Unlicensed: the row says so, every capability reads UNLICENSED, none is selected.
	run("unlicensed", nullptr);
	CHECK(st->providers[0].licence.state == XRT_COMPONENT_LICENSE_UNLICENSED);
	CHECK(st->bad_descriptors == 0); // a state, not a malformed provider
	for (uint32_t i = 0; i < st->task_count; i++) {
		INFO("task " << st->tasks[i].task_name);
		if (st->tasks[i].composed) {
			continue; // a composed row has the reference stage's state of its own
		}
		CHECK(st->tasks[i].state == XRT_CONV_STATE_UNLICENSED);
		CHECK_FALSE(st->tasks[i].selected);
	}
	CHECK(selected() == 0);

	// Expired blocks the same way, and carries when it ended.
	run("expired", nullptr);
	CHECK(st->providers[0].licence.state == XRT_COMPONENT_LICENSE_EXPIRED);
	CHECK(st->providers[0].licence.expiry_unix_s == 946684800ll);
	CHECK(selected() == 0);

	// A trial serves, and says until when.
	run("trial", nullptr);
	CHECK(st->providers[0].licence.state == XRT_COMPONENT_LICENSE_TRIAL);
	CHECK(st->providers[0].licence.source == XRT_COMPONENT_LICENSE_SOURCE_TRIAL);
	CHECK(st->providers[0].licence.expiry_unix_s == 4102444800ll);
	CHECK(selected() == baseline);

	// The licence key (a `secret` setting) turns unlicensed into licensed by key.
	run("unlicensed", "DXR-SIM-TEST-KEY");
	CHECK(st->providers[0].licence.state == XRT_COMPONENT_LICENSE_LICENSED);
	CHECK(st->providers[0].licence.source == XRT_COMPONENT_LICENSE_SOURCE_KEY);
	CHECK(selected() == baseline);

	// The feed's row carries the compact licence object.
	auto snap = std::make_unique<xrt_status_snapshot>();
	std::memset(snap.get(), 0, sizeof(*snap));
	run("unlicensed", nullptr);
	target_conv_status_to_snapshot(st.get(), snap.get());
	cJSON *row = u_status_conv_provider_to_cjson(&snap->conv_providers[0]);
	char *text = cJSON_PrintUnformatted(row);
	const std::string json = text != nullptr ? text : "";
	cJSON_free(text);
	cJSON_Delete(row);
	CHECK(json.find(R"("licence":{"state":"unlicensed","source":null,"expires_unix":null})") != std::string::npos);
	CHECK(json.find("DXR-SIM-TEST-KEY") == std::string::npos);
}
#endif

TEST_CASE("conv headless: DXR_CONV=0 (alias DXR_LIFT=0) means no conversion service (#2029)",
          "[conv_snapshot][selftest]")
{
	set_env("DXR_CONV", nullptr);
	set_env("DXR_LIFT", nullptr);
	CHECK(target_conv_kill_switch() == nullptr);
	set_env("DXR_CONV", "1"); // only "0" engages it
	CHECK(target_conv_kill_switch() == nullptr);

	set_env("DXR_LIFT", "0");
	REQUIRE(target_conv_kill_switch() != nullptr);
	CHECK(std::string(target_conv_kill_switch()) == "DXR_LIFT");
	set_env("DXR_CONV", "0");
	CHECK(std::string(target_conv_kill_switch()) == "DXR_CONV"); // the spec name wins

	// The headless pass enumerates and loads nothing: zero rows, the switch named.
	auto st = std::make_unique<target_conv_status>();
	std::memset(st.get(), 0xAB, sizeof(*st));
	target_conv_status_build_headless(nullptr, st.get());
	CHECK(st->provider_count == 0);
	CHECK(st->task_count == 0);
	CHECK(st->registered == 0);
	CHECK(st->bad_descriptors == 0);
	CHECK(std::string(st->kill_switch) == "DXR_CONV");
	set_env("DXR_CONV", nullptr);
	set_env("DXR_LIFT", nullptr);
	CHECK(target_conv_kill_switch() == nullptr);

#ifdef TESTS_HAVE_CLI_QUERY
	// The selftest check passes and says why (and where the service reads it).
	auto r = std::make_unique<cli_query_result>();
	std::memset(r.get(), 0, sizeof(*r));
	r->result_code = CLI_SELFTEST_PASS;
	cli_query_apply_conversion(r.get(), st.get());
	CHECK(r->result_code == CLI_SELFTEST_PASS);
	CHECK(std::string(r->conv_note).find("DXR_CONV=0") != std::string::npos);
	CHECK(std::string(r->conv_note).find("service") != std::string::npos);
	cJSON *root = cli_query_selftest_to_cjson(r.get());
	cJSON *obj = cJSON_GetObjectItem(root, "conversion_providers");
	REQUIRE(obj != nullptr);
	CHECK(std::string(cJSON_GetObjectItem(obj, "kill_switch")->valuestring) == "DXR_CONV");
	CHECK(cJSON_GetObjectItem(obj, "count")->valuedouble == 0.0);
	cJSON_Delete(root);
#endif
}

TEST_CASE("conv policy: the per-user Enabled override applies to an enumerated entry (#2029)", "[conv_snapshot]")
{
	auto pol = std::make_unique<target_conv_policy>();
	std::memset(pol.get(), 0, sizeof(*pol));
	pol->override_count = 2;
	cpy(pol->overrides[0].id, sizeof(pol->overrides[0].id), "off-for-me");
	pol->overrides[0].enabled = false;
	cpy(pol->overrides[1].id, sizeof(pol->overrides[1].id), "on-for-me");
	pol->overrides[1].enabled = true;

	auto entry = [](const char *id, bool enabled, uint32_t status) {
		xrt_conversion_plugin_entry e;
		std::memset(&e, 0, sizeof(e));
		cpy(e.id, sizeof(e.id), id);
		e.enabled = enabled;
		e.status = status;
		if (!enabled) {
			e.flags |= XRT_CONV_ENTRY_FLAG_DISABLED;
		}
		return e;
	};

	// HKCU Enabled = 0 over an HKLM-enabled row: never loaded.
	xrt_conversion_plugin_entry a = entry("off-for-me", true, XRT_CONV_LOAD_NOT_LOADED);
	CHECK_FALSE(target_conv_policy_apply_override(pol.get(), &a));
	CHECK(a.status == XRT_CONV_LOAD_DISABLED);
	// ... and over one already loaded (a live change): just not enabled.
	xrt_conversion_plugin_entry a2 = entry("off-for-me", true, XRT_CONV_LOAD_NEGOTIATED);
	CHECK_FALSE(target_conv_policy_apply_override(pol.get(), &a2));
	CHECK(a2.status == XRT_CONV_LOAD_NEGOTIATED);

	// HKCU Enabled = 1 over HKLM Enabled = 0: loadable again.
	xrt_conversion_plugin_entry b = entry("on-for-me", false, XRT_CONV_LOAD_DISABLED);
	CHECK(target_conv_policy_apply_override(pol.get(), &b));
	CHECK(b.status == XRT_CONV_LOAD_NOT_LOADED);
	CHECK((b.flags & XRT_CONV_ENTRY_FLAG_DISABLED) == 0u);

	// No override: untouched.
	xrt_conversion_plugin_entry c = entry("someone-else", false, XRT_CONV_LOAD_DISABLED);
	CHECK_FALSE(target_conv_policy_apply_override(pol.get(), &c));
	CHECK(c.status == XRT_CONV_LOAD_DISABLED);
	CHECK_FALSE(target_conv_policy_apply_override(nullptr, &c));

	// A built-in provider (dp-lift): the override, else the default.
	CHECK_FALSE(target_conv_policy_enabled(pol.get(), "off-for-me", true));
	CHECK(target_conv_policy_enabled(pol.get(), "on-for-me", false));
	CHECK(target_conv_policy_enabled(pol.get(), "dp-lift", true));
	CHECK(target_conv_policy_enabled(nullptr, "dp-lift", true));

	// Policy\Lock: HKLM wins, the per-user override is ignored.
	pol->policy_lock = true;
	xrt_conversion_plugin_entry d = entry("off-for-me", true, XRT_CONV_LOAD_NOT_LOADED);
	CHECK(target_conv_policy_apply_override(pol.get(), &d));
	CHECK(d.status == XRT_CONV_LOAD_NOT_LOADED);
	CHECK(target_conv_policy_enabled(pol.get(), "off-for-me", true));
}

/*
 *
 * ADR-053 P4 (#2108): model-store pack rows (read from disk, never over IPC).
 *
 */

#include "util/u_sha256.h"

#include <filesystem>
#include <fstream>

TEST_CASE("conv snapshot: model-store pack rows from disk", "[conv_snapshot][json][store]")
{
	namespace fs = std::filesystem;
	const fs::path dir = fs::temp_directory_path() / ("dxr_snap_store_" + std::to_string((unsigned long long)rand()));
	fs::create_directories(dir / "src");
	std::string blob;
	for (int i = 0; i < 64; i++) {
		blob += "0123456789abcdef";
	}
	uint8_t d[32];
	u_sha256(blob.data(), blob.size(), d);
	char hex[65];
	for (int i = 0; i < 32; i++) {
		snprintf(hex + i * 2, 3, "%02x", d[i]);
	}
	{
		std::ofstream(dir / "sim.models.json")
		    << "{\"schema\":2,\"pack\":\"sim\",\"provider\":\"sim-conversion\",\"blobBaseUrl\":\"src\",\"models\":[{"
		       "\"name\":\"fake\",\"prefetch\":true,\"license\":{\"commercial\":true},\"variants\":[{\"files\":[{"
		       "\"sha256\":\""
		    << hex << "\",\"size\":1024}]}]}]}";
	}
	const std::string manifest = (dir / "sim.models.json").u8string();
	const std::string root = (dir / "Models").u8string();
	const char *packs[] = {manifest.c_str()};
	auto s = std::make_unique<xrt_status_snapshot>();
	s->schema = XRT_STATUS_SCHEMA;

	// Absent: nothing on disk.
	target_conv_store_fill_snapshot_with(s.get(), root.c_str(), "test", packs, 1);
	REQUIRE(s->conv_pack_count == 1);
	CHECK(std::string(s->conv_packs[0].pack) == "sim");
	CHECK(std::string(s->conv_packs[0].state) == "absent");
	CHECK(s->conv_packs[0].bytes_total == 1024);

	// Another process mid-download: a .part of 512 bytes.
	fs::create_directories(dir / "Models" / "blobs");
	std::ofstream(dir / "Models" / "blobs" / (std::string(hex) + ".4242-1.part"), std::ios::binary)
	    << std::string(512, 'x');
	target_conv_store_fill_snapshot_with(s.get(), root.c_str(), "test", packs, 1);
	CHECK(std::string(s->conv_packs[0].state) == "downloading");
	CHECK(s->conv_packs[0].download_done == 512);
	CHECK(s->conv_packs[0].download_total == 1024);

	cJSON *j = u_status_snapshot_to_cjson(s.get());
	REQUIRE(j != nullptr);
	cJSON *store = cJSON_GetObjectItem(j, "conv_model_store");
	REQUIRE(store != nullptr);
	CHECK(std::string(cJSON_GetObjectItem(store, "root")->valuestring) == root);
	cJSON *rows = cJSON_GetObjectItem(j, "conv_packs");
	REQUIRE(cJSON_IsArray(rows));
	REQUIRE(cJSON_GetArraySize(rows) == 1);
	cJSON *r0 = cJSON_GetArrayItem(rows, 0);
	CHECK(std::string(cJSON_GetObjectItem(r0, "state")->valuestring) == "downloading");
	CHECK(cJSON_GetObjectItem(r0, "progress")->valuedouble == Catch::Approx(0.5));
	CHECK(cJSON_GetObjectItem(j, "schema")->valuedouble == 1.0);
	cJSON_Delete(j);

	// The same keys in the `conv list --json` document.
	cJSON *c = u_status_conv_to_cjson(s.get());
	CHECK(cJSON_GetObjectItem(c, "conv_packs") != nullptr);
	cJSON_Delete(c);

	// A snapshot without a store root (an older CLI path) carries neither key.
	auto bare = std::make_unique<xrt_status_snapshot>();
	cJSON *b = u_status_snapshot_to_cjson(bare.get());
	CHECK(cJSON_GetObjectItem(b, "conv_packs") == nullptr);
	CHECK(cJSON_GetObjectItem(b, "conv_model_store") == nullptr);
	cJSON_Delete(b);

	std::error_code ec;
	fs::remove_all(dir, ec);
}

TEST_CASE("conv run --provider is strict: a named provider binds or the run is refused with the reason (#2178)",
          "[conv_snapshot][conv_run]")
{
	auto st = std::make_unique<target_conv_status>();
	std::memset(st.get(), 0, sizeof(*st));
	st->provider_count = 3;
	st->providers[0] = provider("vendor");
	st->providers[1] = provider("open");
	st->providers[2] = provider("broken");
	const uint32_t T = XRT_CONV_TASK_SPLATS_MONO;
	st->task_count = 3;
	st->tasks[0] = task(0, T, "splats-mono", XRT_CONV_STATE_READY, true, 0);
	st->tasks[1] = task(1, T, "splats-mono", XRT_CONV_STATE_READY, false, 1);
	st->tasks[2] = task(2, T, "splats-mono", XRT_CONV_STATE_FAILED, false, 2);
	cpy(st->tasks[2].state_name, sizeof(st->tasks[2].state_name), "FAILED");
	cpy(st->tasks[2].verdict, sizeof(st->tasks[2].verdict), "fell-through");
	for (uint32_t i = 0; i < 3; i++) {
		st->tasks[i].lanes = XRT_CONV_LANE_JOB;
	}
	char why[192];

	SECTION("no --provider: the runtime's selection")
	{
		const char *b =
		    target_conv_status_bound_provider(st.get(), T, XRT_CONV_LANE_JOB, nullptr, why, sizeof(why));
		REQUIRE(b != nullptr);
		CHECK(std::string(b) == "vendor");
	}
	SECTION("the named provider bound by the hint: accepted, also in the /model form")
	{
		st->tasks[0].selected = false;
		st->tasks[1].selected = true;
		st->hint_applied = true;
		const char *b =
		    target_conv_status_bound_provider(st.get(), T, XRT_CONV_LANE_JOB, "open", why, sizeof(why));
		REQUIRE(b != nullptr);
		CHECK(std::string(b) == "open");
		CHECK(target_conv_status_bound_provider(st.get(), T, XRT_CONV_LANE_JOB, "open/fake", why,
		                                        sizeof(why)) != nullptr);
	}
	SECTION("a terminal named provider: refused with its state, never the default")
	{
		st->hint_applied = false; // the hint fell through to "vendor" -- an app would accept that
		CHECK(target_conv_status_bound_provider(st.get(), T, XRT_CONV_LANE_JOB, "broken", why, sizeof(why)) ==
		      nullptr);
		CHECK(std::string(why).find("broken") != std::string::npos);
		CHECK(std::string(why).find("FAILED") != std::string::npos);
	}
	SECTION("an unknown named provider: refused")
	{
		CHECK(target_conv_status_bound_provider(st.get(), T, XRT_CONV_LANE_JOB, "nobody", why, sizeof(why)) ==
		      nullptr);
		CHECK(std::string(why).find("not a registered provider") != std::string::npos);
	}
	SECTION("a provider without the job lane: refused")
	{
		st->tasks[1].lanes = XRT_CONV_LANE_STREAM;
		CHECK(target_conv_status_bound_provider(st.get(), T, XRT_CONV_LANE_JOB, "open", why, sizeof(why)) ==
		      nullptr);
		CHECK(std::string(why).find("lane") != std::string::npos);
	}
}


/*
 *
 * POSIX AllowResearchOnly (spec §3.5) and the headless host's store answers
 * (`conv run`, spec §2.7 / §5.4).
 *
 */

TEST_CASE("conv policy: the POSIX AllowResearchOnly file is an opt-in on '1' only", "[conv_snapshot][policy]")
{
	CHECK(target_conv_research_file_parse("1", 1));
	CHECK(target_conv_research_file_parse("1\n", 2));
	CHECK_FALSE(target_conv_research_file_parse("0\n", 2));
	CHECK_FALSE(target_conv_research_file_parse("yes", 3));
	CHECK_FALSE(target_conv_research_file_parse("", 0));
	CHECK_FALSE(target_conv_research_file_parse(nullptr, 0));
}

#if !defined(_WIN32) && !defined(__ANDROID__)
TEST_CASE("conv policy: target_conv_policy_read honours the per-user file on POSIX", "[conv_snapshot][policy]")
{
	namespace fs = std::filesystem;
	const fs::path dir =
	    fs::temp_directory_path() / ("dxr_conv_policy_" + std::to_string((unsigned long long)rand()));
	fs::create_directories(dir);
	const char *old = getenv("XDG_DATA_HOME");
	const std::string saved = old != nullptr ? old : "";
	set_env("XDG_DATA_HOME", dir.u8string().c_str());
	// macOS has no XDG dir: without this the test wrote the user's own opt-in file.
	const char *old_home = getenv("HOME");
	const std::string saved_home = old_home != nullptr ? old_home : "";
	set_env("HOME", dir.u8string().c_str());

	target_conv_policy pol;
	target_conv_policy_read(&pol);
	CHECK_FALSE(pol.allow_research_only); // absent = off

	char path[1024];
	REQUIRE(target_conv_research_file_path(path, sizeof(path), true));
	CHECK(std::string(path).rfind(dir.u8string(), 0) == 0);
	CHECK(std::string(path).find(TARGET_CONV_RESEARCH_FILE) != std::string::npos);
	{
		std::ofstream(path) << "1\n";
	}
	target_conv_policy_read(&pol);
	CHECK(pol.allow_research_only);
	{
		std::ofstream(path) << "0\n";
	}
	target_conv_policy_read(&pol);
	CHECK_FALSE(pol.allow_research_only);

	set_env("XDG_DATA_HOME", old != nullptr ? saved.c_str() : nullptr);
	set_env("HOME", old_home != nullptr ? saved_home.c_str() : nullptr);
	std::error_code ec;
	fs::remove_all(dir, ec);
}
#endif

TEST_CASE("conv run: the headless host answers get_path and the model store like the satellite",
          "[conv_snapshot][conv_run][store]")
{
	namespace fs = std::filesystem;
	const fs::path dir =
	    fs::temp_directory_path() / ("dxr_conv_hstore_" + std::to_string((unsigned long long)rand()));
	fs::create_directories(dir / "Models" / "blobs");
	std::string blob;
	for (int i = 0; i < 64; i++) {
		blob += "0123456789abcdef";
	}
	uint8_t d[32];
	u_sha256(blob.data(), blob.size(), d);
	char hex[65];
	for (int i = 0; i < 32; i++) {
		snprintf(hex + i * 2, 3, "%02x", d[i]);
	}
	// One research-only model whose blob is already in the store (built locally).
	{
		std::ofstream(dir / "local.models.json")
		    << "{\"schema\":2,\"pack\":\"local\",\"provider\":\"local-prov\",\"models\":[{\"name\":\"m\","
		       "\"local_build\":{\"script\":\"export.py\"},\"license\":{\"commercial\":false},"
		       "\"variants\":[{\"files\":[{\"sha256\":\""
		    << hex << "\",\"size\":1024}]}]}]}";
		std::ofstream(dir / "Models" / "blobs" / hex, std::ios::binary) << blob;
		std::ofstream(dir / "Models" / "blobs" / (std::string(hex) + ".ok")) << hex << " 1024\n";
	}
	set_env("DXR_CONV_MODELS_ROOT", (dir / "Models").u8string().c_str());
	set_env("DXR_CONV_SCRATCH_ROOT", (dir / "scratch").u8string().c_str());

	auto e = std::make_unique<xrt_conversion_plugin_entry>();
	std::memset(e.get(), 0, sizeof(*e));
	cpy(e->id, sizeof(e->id), "local-prov");
	cpy(e->binary_path, sizeof(e->binary_path), (dir / "prov.so").u8string().c_str());
	e->pack_count = 1;
	cpy(e->packs[0], sizeof(e->packs[0]), "local.models.json"); // relative to the binary

	target_conv_policy pol;
	std::memset(&pol, 0, sizeof(pol));
	pol.allow_downloads = false;

	SECTION("paths: the provider's scratch dir (created) and the store root")
	{
		const xrt_conversion_plugin_host_iface *host = target_conv_store_headless_host(e.get(), &pol);
		REQUIRE(host != nullptr);
		char buf[1024];
		REQUIRE(host->get_path(XRT_CONV_PATH_SCRATCH, buf, sizeof(buf)));
		CHECK(fs::path(buf) == dir / "scratch" / "local-prov");
		CHECK(fs::is_directory(buf));
		REQUIRE(host->get_path(XRT_CONV_PATH_MODEL_STORE, buf, sizeof(buf)));
		CHECK(fs::path(buf) == dir / "Models");
		CHECK_FALSE(host->get_path(XRT_CONV_PATH_LOGS, buf, sizeof(buf))); // a CLI has no log file
		target_conv_store_headless_release();
	}
	SECTION("a research-only blob without the opt-in is ABSENT(policy)")
	{
		const xrt_conversion_plugin_host_iface *host = target_conv_store_headless_host(e.get(), &pol);
		xrt_conv_model_location loc{};
		loc.struct_size = sizeof(loc);
		CHECK_FALSE(host->model_request("local/m"));
		(void)host->model_resolve("local/m", &loc);
		CHECK(loc.state == XRT_CONV_STATE_ABSENT);
		CHECK(loc.failure_reason == XRT_CONV_FAIL_POLICY);
		target_conv_store_headless_release();
	}
	SECTION("with the opt-in, the present stamped blob is handed out (READY: verified on entry, no hash here)")
	{
		pol.allow_research_only = true;
		const xrt_conversion_plugin_host_iface *host = target_conv_store_headless_host(e.get(), &pol);
		xrt_conv_model_location loc{};
		loc.struct_size = sizeof(loc);
		REQUIRE(host->model_resolve("local/m", &loc));
		CHECK(loc.state == XRT_CONV_STATE_READY);
		REQUIRE(host->model_request("local/m")); // READY: nothing to queue
		CHECK(std::string(loc.path).find(hex) != std::string::npos);
		target_conv_store_headless_release();
	}
	set_env("DXR_CONV_MODELS_ROOT", nullptr);
	set_env("DXR_CONV_SCRATCH_ROOT", nullptr);
	std::error_code ec;
	fs::remove_all(dir, ec);
}

// The snapshot's global display-driver preference (`dp_preference`), read in the
// rendering process. The stores (HKCU/HKLM, the per-user file) belong to the
// machine, so only the environment tier is driven here: an exclusive pin
// outranks whatever the stores hold and reads as "env".
TEST_CASE("status: dp_preference reads an exclusive environment pin as env", "[conv_snapshot][dp_preference]")
{
	set_env("DXR_PLUGIN_EXCLUSIVE", "sim-display");
	xrt_status_dp_preference a;
	xrt_status_dp_preference b;
	std::memset(&a, 0xAB, sizeof(a));
	std::memset(&b, 0xCD, sizeof(b));
	target_status_dp_preference_read(&a);
	target_status_dp_preference_read(&b);
	CHECK(std::string(a.plugin_id) == "sim-display");
	CHECK(a.source == XRT_STATUS_PREF_SOURCE_ENV);
	// Two reads of the same state compare equal byte for byte (status --watch memcmps them).
	CHECK(std::memcmp(&a, &b, sizeof(a)) == 0);

	char id[64];
	xrt_status_pref_source src = XRT_STATUS_PREF_SOURCE_NONE;
	REQUIRE(target_plugin_get_global_preference(id, sizeof(id), &src));
	CHECK(std::string(id) == "sim-display");
	CHECK(src == XRT_STATUS_PREF_SOURCE_ENV);

	auto snap = std::make_unique<xrt_status_snapshot>();
	std::memset(snap.get(), 0, sizeof(*snap));
	target_status_snapshot_fill_dp_preference(snap.get());
	cJSON *root = u_status_snapshot_to_cjson(snap.get());
	const cJSON *p = cJSON_GetObjectItem(root, "dp_preference");
	REQUIRE(cJSON_IsObject(p));
	CHECK(std::string(cJSON_GetObjectItem(p, "plugin_id")->valuestring) == "sim-display");
	CHECK(std::string(cJSON_GetObjectItem(p, "source")->valuestring) == "env");
	cJSON_Delete(root);
	set_env("DXR_PLUGIN_EXCLUSIVE", nullptr);

	// Without the pin: whatever the machine's stores say, the pair is consistent.
	target_status_dp_preference_read(&a);
	CHECK((a.plugin_id[0] == '\0') == (a.source == XRT_STATUS_PREF_SOURCE_NONE));
}
