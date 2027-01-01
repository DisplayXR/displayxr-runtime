// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  ADR-053 P1a (#2001): the conversion core's runtime modules — host
 *         interface + in-service shim, stream lane, pipeline composer, job
 *         lane + staging, policy stages, conv_core.
 *
 * What must hold (roadmap conversion-providers.md §2.6–2.8, §3.1–3.2, §5.1–5.2;
 * discovery spec §2.3–2.5):
 *  - one call in flight per provider by default; LANES_CONCURRENT lets a job
 *    overlap converts, max_concurrent lets converts overlap, WARM_CONCURRENT
 *    lets a warm overlap converts; a serialised convert reports blocked_by_*;
 *  - lane isolation: a 3 s job costs a VIEWS_MONO stream ≤ 10 % throughput;
 *  - cancel: observed by the provider and reported within 100 ms;
 *  - provisional outputs while WARMING, refined (real) after READY;
 *  - rebinding on a terminal FAILED, signalled by `discontinuity` and
 *    FRAME_RESET on the new provider's first frame;
 *  - composition golden: a DEPTH provider + the (CPU fake) reference view
 *    synthesis serves VIEWS_MONO;
 *  - convergence handed over in DECODED units, round-tripping the app's [0,1];
 *  - the budget rule per depth kind (metric from range, affine from strength).
 */

#include "catch_amalgamated.hpp"

#include "conv_fake_provider.h"

#include "conversion/conv_core.h"
#include "conversion/conv_host_inproc.h"
#include "conversion/conv_pipeline.h"
#include "conversion/conv_readiness.h"
#include "conversion/conv_policy.h"
#include "conversion/conv_stage.h"

#include "os/os_time.h"

#include <atomic>
#include <string>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <algorithm>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t MS = 1000000ull;

bool
close_to(double a, double b, double eps)
{
	return std::fabs(a - b) <= eps;
}

uint64_t
now_ns()
{
	return os_monotonic_get_ns();
}

void
sleep_ms(uint32_t ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool
wait_until(const std::function<bool()> &pred, uint32_t timeout_ms)
{
	const uint64_t end = now_ns() + (uint64_t)timeout_ms * MS;
	while (now_ns() < end) {
		if (pred()) {
			return true;
		}
		sleep_ms(2);
	}
	return pred();
}

/*
 * CPU image allocation, view synthesis fake, event sink.
 */

uint32_t
bpp_of(uint32_t fmt)
{
	switch (fmt) {
	case XRT_CONV_FMT_R8_UNORM: return 1;
	case XRT_CONV_FMT_R16_FLOAT:
	case XRT_CONV_FMT_R16_UNORM: return 2;
	case XRT_CONV_FMT_RGBA16_FLOAT: return 8;
	default: return 4;
	}
}

std::atomic<uint64_t> g_import_key{1};
std::atomic<int> g_live_images{0};

bool
cpu_alloc(void *, const conv_image_request *req, xrt_conv_image *out)
{
	const uint32_t bpp = bpp_of(req->format);
	const uint64_t size = (uint64_t)req->width * req->height * bpp * (req->array_layers ? req->array_layers : 1);
	void *p = std::calloc(1, (size_t)size);
	if (p == nullptr) {
		return false;
	}
	std::memset(out, 0, sizeof(*out));
	out->memory_kind = XRT_CONV_MEM_CPU;
	out->cpu_ptr = p;
	out->byte_size = size;
	out->width = req->width;
	out->height = req->height;
	out->format = req->format;
	out->row_stride = req->width * bpp;
	out->import_key = g_import_key++;
	out->color_space = req->role == 0 ? XRT_CONV_CS_SRGB : XRT_CONV_CS_DATA;
	g_live_images++;
	return true;
}

void
cpu_free(void *, xrt_conv_image *img)
{
	std::free(img->cpu_ptr);
	img->cpu_ptr = nullptr;
	g_live_images--;
}

struct FakeViewsyn
{
	std::mutex m;
	int calls = 0;
	conv_viewsyn_request last{};
};

bool
fake_render(void *ud, const conv_viewsyn_request *r)
{
	auto *vs = static_cast<FakeViewsyn *>(ud);
	{
		std::lock_guard<std::mutex> lk(vs->m);
		vs->calls++;
		vs->last = *r;
	}
	// View i is filled with R = i, G = 0x55 (ROW layout: N side by side).
	const xrt_conv_image *t = r->target;
	if (t->memory_kind != XRT_CONV_MEM_CPU || r->view_count == 0) {
		return false;
	}
	auto *px = static_cast<uint8_t *>(t->cpu_ptr);
	const uint32_t vw = t->width / r->view_count;
	for (uint32_t y = 0; y < t->height; y++) {
		for (uint32_t x = 0; x < t->width; x++) {
			uint8_t *p = px + (size_t)y * t->row_stride + (size_t)x * 4;
			p[0] = (uint8_t)(x / vw);
			p[1] = 0x55;
			p[2] = 0;
			p[3] = 0xFF;
		}
	}
	return true;
}

struct Events
{
	std::mutex m;
	std::vector<xrt_conv_wire_event> evs;
};

void
on_event(void *ud, uint64_t, const xrt_conv_wire_event *ev)
{
	auto *e = static_cast<Events *>(ud);
	std::lock_guard<std::mutex> lk(e->m);
	e->evs.push_back(*ev);
}

struct Core
{
	conv_core *c = nullptr;
	FakeViewsyn vs;
	Events ev;

	explicit Core(bool with_viewsyn)
	{
		conv_core_config cfg{};
		cfg.alloc.alloc = cpu_alloc;
		cfg.alloc.free = cpu_free;
		if (with_viewsyn) {
			cfg.viewsyn.render = fake_render;
			cfg.viewsyn.ud = &vs;
		}
		cfg.on_event = on_event;
		cfg.event_ud = &ev;
		cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
		cfg.prewarm_task_mask = 1ull << 63; // nothing extra: only what a test creates warms
		cfg.rear_cap_m = -1.0f;
		cfg.tick_ms = 10;
		REQUIRE(conv_core_create(&cfg, &c) == XRT_SUCCESS);
	}
	~Core()
	{
		conv_core_destroy(&c);
	}

	int32_t
	add(conv_fake_provider &f, uint32_t probe_order)
	{
		conv_provider_desc d{};
		d.id = f.id;
		d.probe_order = probe_order;
		d.enabled = true;
		d.iface = &f.iface;
		d.inst = conv_fake_inst(&f);
		return conv_core_add_provider(c, &d);
	}

	bool
	saw_state(uint32_t task, uint32_t state)
	{
		std::lock_guard<std::mutex> lk(ev.m);
		for (const auto &e : ev.evs) {
			if (e.kind == XRT_CONV_WIRE_EVENT_TASK_STATE_CHANGED && e.task == task && e.state == state) {
				return true;
			}
		}
		return false;
	}
};

xrt_conv_wire_stream_desc
stream_desc(uint32_t task, uint32_t outputs, uint32_t views)
{
	xrt_conv_wire_stream_desc d{};
	d.struct_size = sizeof(d);
	d.family_version = XRT_CONV_WIRE_FAMILY_VERSION_CURRENT;
	d.task = task;
	d.outputs = outputs;
	d.view_count = views;
	d.views_layout = XRT_CONV_VIEWS_ROW;
	d.input_kind = XRT_CONV_INPUT_MONO;
	return d;
}

bool
submit(conv_core *c,
       uint64_t sid,
       uint32_t w = 64,
       uint32_t h = 32,
       uint32_t flags = 0,
       bool conv_set = false,
       float conv = 0.0f,
       const float *active = nullptr,
       float rect_w_m = 0.30f,
       float rect_h_m = 0.20f,
       float strength = 0.0f)
{
	conv_submit_layout lay{};
	lay.image_count = 1;
	lay.width[0] = w;
	lay.height[0] = h;
	lay.format[0] = XRT_CONV_FMT_RGBA8_UNORM;
	lay.color_space[0] = XRT_CONV_CS_SRGB;
	lay.role[0] = XRT_CONV_IMG_COLOR;
	conv_submit_slot slot{};
	if (conv_core_stream_begin_submit(c, sid, &lay, &slot) != XRT_SUCCESS) {
		return false;
	}
	std::memset(slot.images[0].cpu_ptr, 0x80, (size_t)slot.images[0].byte_size); // S0: the snapshot
	conv_frame_submit fr{};
	fr.source_time = (int64_t)now_ns();
	fr.frame_flags = flags;
	fr.rect_valid = true;
	fr.rect_w_m = rect_w_m;
	fr.rect_h_m = rect_h_m;
	if (active != nullptr) {
		std::memcpy(fr.active, active, sizeof(fr.active));
	}
	fr.convergence_set = conv_set;
	fr.convergence_rel01 = conv;
	fr.strength = strength;
	uint64_t fid = 0;
	return conv_core_stream_commit_submit(c, sid, slot.slot, &fr, &fid) == XRT_SUCCESS;
}

conv_stream_stats
stats(conv_core *c, uint64_t sid)
{
	conv_stream_stats s{};
	REQUIRE(conv_core_stream_get_stats(c, sid, &s) == XRT_SUCCESS);
	return s;
}

/*
 * Host-level helpers.
 */

struct AsyncCmd
{
	conv_host_cmd cmd{};
	std::atomic<bool> done{false};
	std::atomic<uint64_t> done_ns{0};
};

void
async_done(conv_host_cmd *cmd)
{
	auto *a = static_cast<AsyncCmd *>(cmd->user);
	a->done_ns = now_ns();
	a->done = true;
}

struct JobBits
{
	xrt_conv_job_in in{};
	xrt_conv_params params{};
	xrt_conv_job_control ctl{};
	xrt_conv_job_out out{};
	JobBits()
	{
		in.struct_size = sizeof(in);
		params.struct_size = sizeof(params);
		ctl.struct_size = sizeof(ctl);
		ctl.is_cancelled = [](void *) { return false; };
		out.struct_size = sizeof(out);
	}
};

struct ConvertBits
{
	xrt_conv_frame_in in{};
	xrt_conv_params params{};
	xrt_conv_frame_out out{};
	ConvertBits()
	{
		in.struct_size = sizeof(in);
		params.struct_size = sizeof(params);
		out.struct_size = sizeof(out);
	}
};

uint64_t
host_stream(conv_host *h, uint32_t cap_id)
{
	xrt_conv_stream_info info{};
	info.struct_size = sizeof(info);
	info.input_kind = XRT_CONV_INPUT_MONO;
	info.view_count = 2;
	conv_host_cmd cmd{};
	cmd.op = CONV_OP_STREAM_CREATE;
	cmd.cap_id = cap_id;
	cmd.stream_info = &info;
	REQUIRE(conv_host_call(h, &cmd) == XRT_SUCCESS);
	return cmd.stream;
}

xrt_result_t
host_convert(conv_host *h, uint32_t cap_id, uint64_t stream, uint32_t *out_blocked = nullptr)
{
	ConvertBits b;
	conv_host_cmd cmd{};
	cmd.op = CONV_OP_CONVERT;
	cmd.cap_id = cap_id;
	cmd.stream = stream;
	cmd.frame_in = &b.in;
	cmd.params = &b.params;
	cmd.frame_out = &b.out;
	const xrt_result_t r = conv_host_call(h, &cmd);
	if (out_blocked != nullptr) {
		*out_blocked = cmd.blocked;
	}
	return r;
}

} // namespace


/*
 *
 * Host: the threading contract.
 *
 */

TEST_CASE("host: one call in flight by default; LANES_CONCURRENT lets a job overlap converts", "[conv_lanes]")
{
	for (const bool lanes : {false, true}) {
		CAPTURE(lanes);
		conv_fake_provider f;
		conv_fake_init(&f, "fake");
		conv_fake_cap *sc =
		    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		sc->convert_ms = 10;
		conv_fake_cap *jc =
		    conv_fake_add_cap(&f, 2, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB,
		                      lanes ? XRT_CONV_CAP_LANES_CONCURRENT : 0);
		jc->job_ms = 300;

		conv_host *h = nullptr;
		REQUIRE(conv_host_inproc_create(f.id, &f.iface, conv_fake_inst(&f), &h) == XRT_SUCCESS);
		struct conv_host_heartbeat hb{};
		conv_host_get_heartbeat(h, &hb);
		CHECK(hb.exec_threads == (lanes ? 2u : 1u));
		const uint64_t s = host_stream(h, 1);

		AsyncCmd job;
		JobBits jb;
		job.cmd.op = CONV_OP_JOB;
		job.cmd.cap_id = 2;
		job.cmd.job_in = &jb.in;
		job.cmd.params = &jb.params;
		job.cmd.job_ctl = &jb.ctl;
		job.cmd.job_out = &jb.out;
		job.cmd.on_complete = async_done;
		job.cmd.user = &job;
		REQUIRE(conv_host_submit(h, &job.cmd) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return f.job_running; }, 1000));

		const uint64_t t0 = now_ns();
		uint32_t blocked = 0;
		REQUIRE(host_convert(h, 1, s, &blocked) == XRT_SUCCESS);
		const uint64_t dt = now_ns() - t0;
		if (lanes) {
			CHECK(dt < 150 * MS); // ran beside the job
			CHECK(blocked == 0u);
			CHECK_FALSE(job.done.load());
			CHECK(f.max_in_flight == 2u);
		} else {
			CHECK(job.done.load()); // waited for it
			CHECK((blocked & CONV_CMD_BLOCKED_BY_JOB) != 0u);
			CHECK(f.max_in_flight == 1u);
		}
		REQUIRE(wait_until([&] { return job.done.load(); }, 2000));
		conv_host_destroy(&h);
		CHECK(f.destroyed);
		conv_fake_fini(&f);
	}
}

TEST_CASE("host: max_concurrent lets converts overlap; WARM_CONCURRENT lets a warm overlap them", "[conv_lanes]")
{
	for (const uint32_t maxc : {1u, 2u}) {
		CAPTURE(maxc);
		conv_fake_provider f;
		conv_fake_init(&f, "fake");
		conv_fake_cap *c =
		    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->convert_ms = 100;
		c->cap.max_concurrent = maxc;
		conv_host *h = nullptr;
		REQUIRE(conv_host_inproc_create(f.id, &f.iface, conv_fake_inst(&f), &h) == XRT_SUCCESS);
		const uint64_t s = host_stream(h, 1);
		std::thread a([&] { host_convert(h, 1, s); });
		std::thread b([&] { host_convert(h, 1, s); });
		a.join();
		b.join();
		CHECK(f.max_in_flight == maxc);
		conv_host_destroy(&h);
		conv_fake_fini(&f);
	}
	for (const bool warm_conc : {false, true}) {
		CAPTURE(warm_conc);
		conv_fake_provider f;
		conv_fake_init(&f, "fake");
		conv_fake_cap *c =
		    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->convert_ms = 5;
		conv_fake_cap *w = conv_fake_add_cap(&f, 2, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM,
		                                     XRT_CONV_OUT_DEPTH, warm_conc ? XRT_CONV_CAP_WARM_CONCURRENT : 0);
		w->warm_ms = 300;
		conv_host *h = nullptr;
		REQUIRE(conv_host_inproc_create(f.id, &f.iface, conv_fake_inst(&f), &h) == XRT_SUCCESS);
		const uint64_t s = host_stream(h, 1);
		AsyncCmd warm;
		warm.cmd.op = CONV_OP_WARM;
		warm.cmd.cap_id = 2;
		warm.cmd.on_complete = async_done;
		warm.cmd.user = &warm;
		REQUIRE(conv_host_submit(h, &warm.cmd) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return f.warms == 1; }, 1000));
		uint32_t blocked = 0;
		REQUIRE(host_convert(h, 1, s, &blocked) == XRT_SUCCESS);
		CHECK(warm.done.load() == !warm_conc);
		CHECK(((blocked & CONV_CMD_BLOCKED_BY_WARM) != 0u) == !warm_conc);
		REQUIRE(wait_until([&] { return warm.done.load(); }, 2000));
		conv_host_destroy(&h);
		conv_fake_fini(&f);
	}
}

TEST_CASE("host: images are registered once per slot and looked up per frame", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	conv_host *h = nullptr;
	REQUIRE(conv_host_inproc_create(f.id, &f.iface, conv_fake_inst(&f), &h) == XRT_SUCCESS);
	xrt_conv_image img{};
	img.memory_kind = XRT_CONV_MEM_WIN32_NT_HANDLE;
	img.handle = 0x1234;
	img.import_key = 77;
	img.width = 640;
	uint32_t idx = 0;
	REQUIRE(conv_host_register_image(h, &img, &idx) == XRT_SUCCESS);
	xrt_conv_image got{};
	REQUIRE(conv_host_lookup_image(h, idx, &got));
	CHECK(got.handle == 0x1234u); // in-service: the service's handle, unchanged
	CHECK(got.import_key == 77u);
	conv_host_unregister_image(h, idx);
	CHECK_FALSE(conv_host_lookup_image(h, idx, &got));
	conv_host_destroy(&h);
	conv_fake_fini(&f);
}


/*
 *
 * Job lane.
 *
 */

TEST_CASE("job: cancel is observed by the provider and reported within 100 ms", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	f.cancel_poll_ms = 10;
	conv_fake_cap *jc =
	    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
	jc->job_ms = 5000;
	jc->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);

		uint8_t pixels[16 * 16 * 4] = {};
		conv_job_create_info ji{};
		ji.task = XRT_CONV_TASK_SPLATS_MONO;
		ji.image_count = 1;
		ji.images[0].memory_kind = XRT_CONV_MEM_CPU;
		ji.images[0].cpu_ptr = pixels;
		ji.images[0].width = ji.images[0].height = 16;
		ji.images[0].row_stride = 64;
		ji.images[0].format = XRT_CONV_FMT_RGBA8_UNORM;
		ji.params.struct_size = sizeof(ji.params);
		uint64_t j1 = 0, j2 = 0;
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &j1) == XRT_SUCCESS);
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &j2) == XRT_SUCCESS);

		conv_job_status st{};
		REQUIRE(wait_until(
		    [&] {
			    conv_core_job_status(core.c, j1, &st);
			    return st.status == CONV_JOB_RUNNING;
		    },
		    2000));
		// The queued one cancels at once.
		REQUIRE(conv_core_job_cancel(core.c, j2) == XRT_SUCCESS);
		conv_core_job_status(core.c, j2, &st);
		CHECK(st.status == CONV_JOB_CANCELLED);

		const uint64_t t0 = now_ns();
		REQUIRE(conv_core_job_cancel(core.c, j1) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] {
			    conv_core_job_status(core.c, j1, &st);
			    return st.status == CONV_JOB_CANCELLED;
		    },
		    1000));
		const uint64_t dt = now_ns() - t0;
		CHECK(dt <= 100 * MS);
		CHECK(f.job_cancel_seen_ns != 0u);
		CHECK(f.job_cancel_seen_ns - t0 <= 100 * MS);
		CHECK(f.jobs == 1u); // the cancelled queued job never reached the provider
	}
	conv_fake_fini(&f);
}

TEST_CASE("job: the splat result travels with the job; a refusal fails it as INPUT (ADR-057)", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *jc =
	    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
	jc->job_ms = 1;
	jc->job_bytes = 64;
	jc->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		uint8_t pixels[16 * 16 * 4] = {};
		conv_job_create_info ji{};
		ji.task = XRT_CONV_TASK_SPLATS_MONO;
		ji.image_count = 1;
		ji.images[0].memory_kind = XRT_CONV_MEM_CPU;
		ji.images[0].cpu_ptr = pixels;
		ji.images[0].width = ji.images[0].height = 16;
		ji.images[0].row_stride = 64;
		ji.images[0].format = XRT_CONV_FMT_RGBA8_UNORM;
		ji.params.struct_size = sizeof(ji.params);

		// The baseline is validated, never defaulted; a pair is rectified OR raw.
		uint64_t bad = 0;
		ji.params.stereo.baseline_m = -0.06f;
		CHECK(conv_core_job_submit(core.c, 1, &ji, &bad) == XRT_ERROR_INPUT_UNSUPPORTED);
		ji.params.stereo.baseline_m = 0.065f;
		ji.job_flags = XRT_CONV_JOB_PAIR_RECTIFIED | XRT_CONV_JOB_PAIR_RAW;
		CHECK(conv_core_job_submit(core.c, 1, &ji, &bad) == XRT_ERROR_INPUT_UNSUPPORTED);
		ji.job_flags = XRT_CONV_JOB_PAIR_RECTIFIED | XRT_CONV_JOB_FOCAL_GIVEN;

		uint64_t j = 0;
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &j) == XRT_SUCCESS);
		conv_job_status st{};
		REQUIRE(wait_until(
		    [&] {
			    conv_core_job_status(core.c, j, &st);
			    return st.status == CONV_JOB_SUCCEEDED || st.status == CONV_JOB_FAILED;
		    },
		    2000));
		CHECK(st.status == CONV_JOB_SUCCEEDED);
		CHECK(jc->job_flags_seen == (XRT_CONV_JOB_PAIR_RECTIFIED | XRT_CONV_JOB_FOCAL_GIVEN));
		xrt_conv_splat_result sr{};
		sr.struct_size = sizeof(sr);
		REQUIRE(conv_core_job_splat_result(core.c, j, &sr) == XRT_SUCCESS);
		CHECK(std::string(sr.build_provider) == "fake-build");
		CHECK(sr.host_kind == XRT_CONV_HOST_KIND_LOCAL);
		CHECK(sr.refusal_code == XRT_CONV_REFUSAL_NONE);
		// A smaller (older) caller gets exactly its extent.
		xrt_conv_splat_result small{};
		small.struct_size = 8;
		REQUIRE(conv_core_job_splat_result(core.c, j, &small) == XRT_SUCCESS);
		CHECK(small.struct_size == 8u);
		CHECK(small.build_provider[0] == 0);

		jc->job_refusal = XRT_CONV_REFUSAL_INPUT_TOO_LARGE;
		uint64_t j2 = 0;
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &j2) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] {
			    conv_core_job_status(core.c, j2, &st);
			    return st.status == CONV_JOB_SUCCEEDED || st.status == CONV_JOB_FAILED;
		    },
		    2000));
		CHECK(st.status == CONV_JOB_FAILED);
		CHECK(st.failure_reason == XRT_CONV_FAIL_INPUT);
		xrt_conv_splat_result sr2{};
		sr2.struct_size = sizeof(sr2);
		REQUIRE(conv_core_job_splat_result(core.c, j2, &sr2) == XRT_SUCCESS); // a failed job's facts too
		CHECK(sr2.refusal_code == XRT_CONV_REFUSAL_INPUT_TOO_LARGE);
		CHECK(std::string(sr2.refusal_reason) == "fake refusal");
		CHECK(conv_core_task_state(core.c, XRT_CONV_TASK_SPLATS_MONO) ==
		      XRT_CONV_STATE_READY); // the cap is fine
	}
	conv_fake_fini(&f);
}

TEST_CASE("job: per-connection queue limit; results are chunked with no 256 MiB latch", "[conv_lanes]")
{
	conv_stage st;
	conv_stage_init(&st, 0);
	REQUIRE(conv_stage_add_output(&st, XRT_CONV_OUT_SPLAT_BLOB, nullptr, nullptr) == 0);
	uint32_t n = 0;
	xrt_conv_blob_sink *s = conv_stage_sinks(&st, &n);
	REQUIRE(n == 1u);
	const uint64_t total = 3ull * CONV_STAGE_CHUNK_BYTES + 123;
	REQUIRE(s[0].begin(s[0].ctx, XRT_CONV_BLOB_SPZ, total));
	std::vector<uint8_t> src((size_t)total);
	for (size_t i = 0; i < src.size(); i++) {
		src[i] = (uint8_t)(i * 13u + 1u);
	}
	// Odd-sized writes straddle chunk boundaries.
	for (uint64_t off = 0; off < total;) {
		const uint64_t k = (std::min<uint64_t>)(777777, total - off);
		REQUIRE(s[0].write(s[0].ctx, src.data() + off, k));
		off += k;
	}
	CHECK(conv_stage_size(&st, 0) == total);
	CHECK(conv_stage_delivery(&st, 0) == XRT_CONV_WIRE_DELIVERY_SHM);
	std::vector<uint8_t> back(5000);
	const uint64_t at = CONV_STAGE_CHUNK_BYTES - 2500;
	REQUIRE(conv_stage_read(&st, 0, at, back.data(), back.size()) == back.size());
	CHECK(std::memcmp(back.data(), src.data() + at, back.size()) == 0);
	CHECK(conv_stage_read(&st, 0, total - 10, back.data(), back.size()) == 10u);
	conv_stage_fini(&st);

	// A caller-opened file receives the bytes; nothing is kept in memory.
	struct FileSink
	{
		uint64_t bytes = 0;
	} file;
	conv_stage_init(&st, 0);
	REQUIRE(conv_stage_add_output(
	            &st, XRT_CONV_OUT_SPLAT_BLOB,
	            [](void *ctx, const void *, uint64_t c) {
		            static_cast<FileSink *>(ctx)->bytes += c;
		            return true;
	            },
	            &file) == 0);
	s = conv_stage_sinks(&st, &n);
	REQUIRE(s[0].begin(s[0].ctx, XRT_CONV_BLOB_PLY_3DGS, 10));
	REQUIRE(s[0].write(s[0].ctx, src.data(), 10));
	CHECK(file.bytes == 10u);
	CHECK(conv_stage_delivery(&st, 0) == XRT_CONV_WIRE_DELIVERY_FILE);
	conv_stage_fini(&st);

	// An explicit in-memory limit refuses, never truncates silently.
	conv_stage_init(&st, 16);
	REQUIRE(conv_stage_add_output(&st, XRT_CONV_OUT_SPLAT_BLOB, nullptr, nullptr) == 0);
	s = conv_stage_sinks(&st, &n);
	REQUIRE(s[0].begin(s[0].ctx, XRT_CONV_BLOB_SPZ, 32));
	CHECK_FALSE(s[0].write(s[0].ctx, src.data(), 32));
	CHECK(conv_stage_delivery(&st, 0) == XRT_CONV_WIRE_DELIVERY_NONE);
	conv_stage_fini(&st);
}


/*
 *
 * Stream lane.
 *
 */

TEST_CASE("lane isolation: a 3 s job costs a VIEWS_MONO stream <= 10 % throughput", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *sc =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	sc->convert_ms = 4;
	sc->state = XRT_CONV_STATE_READY;
	conv_fake_cap *jc = conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB,
	                                      XRT_CONV_OUT_SPLAT_BLOB, XRT_CONV_CAP_LANES_CONCURRENT);
	jc->job_ms = 3000;
	jc->job_bytes = 3ull * 1024 * 1024 + 17;
	jc->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		CHECK((cr.desc_flags & XRT_CONV_WIRE_DESC_COMPOSED) == 0u);

		std::atomic<bool> run{true};
		std::thread producer([&] {
			while (run) {
				submit(core.c, cr.stream_id);
				sleep_ms(1);
			}
		});
		auto window = [&](uint32_t ms) {
			const uint64_t a = stats(core.c, cr.stream_id).converted;
			sleep_ms(ms);
			return stats(core.c, cr.stream_id).converted - a;
		};
		sleep_ms(300); // settle
		const uint64_t base = window(2000);

		uint8_t pixels[32 * 32 * 4] = {};
		conv_job_create_info ji{};
		ji.task = XRT_CONV_TASK_SPLATS_MONO;
		ji.image_count = 1;
		ji.images[0].memory_kind = XRT_CONV_MEM_CPU;
		ji.images[0].cpu_ptr = pixels;
		ji.images[0].width = ji.images[0].height = 32;
		ji.images[0].row_stride = 128;
		ji.images[0].format = XRT_CONV_FMT_RGBA8_UNORM;
		ji.params.struct_size = sizeof(ji.params);
		uint64_t job = 0;
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &job) == XRT_SUCCESS);
		conv_job_status js{};
		REQUIRE(wait_until(
		    [&] {
			    conv_core_job_status(core.c, job, &js);
			    return js.status == CONV_JOB_RUNNING;
		    },
		    1000));
		const uint64_t with_job = window(2000);
		conv_core_job_status(core.c, job, &js);
		CHECK(js.status == CONV_JOB_RUNNING); // the whole window overlapped the job
		run = false;
		producer.join();

		// Progress events are rate-limited (2 Hz, 5 % steps): the provider reports every 10 ms.
		uint32_t progress_events = 0;
		{
			std::lock_guard<std::mutex> lk(core.ev.m);
			for (const auto &e : core.ev.evs) {
				if (e.kind == XRT_CONV_WIRE_EVENT_JOB_STATE_CHANGED && e.job_id == job &&
				    e.state == CONV_JOB_RUNNING) {
					progress_events++;
				}
			}
		}
		CHECK(progress_events >= 2u);
		CHECK(progress_events <= 1u + 2u * 3u);

		INFO("baseline " << base << " conversions / 2 s, with the job " << with_job);
		CHECK(base > 50u);
		CHECK((double)with_job >= 0.9 * (double)base);
		CHECK(stats(core.c, cr.stream_id).blocked_by_job == 0u);

		// The job finishes; its 3 MiB result reads back in chunks.
		REQUIRE(wait_until(
		    [&] {
			    conv_core_job_status(core.c, job, &js);
			    return js.status == CONV_JOB_SUCCEEDED;
		    },
		    3000));
		xrt_conv_wire_job_result res{};
		REQUIRE(conv_core_job_result(core.c, job, 0, &res) == XRT_SUCCESS);
		CHECK(res.byte_size == jc->job_bytes);
		CHECK(res.delivery == XRT_CONV_WIRE_DELIVERY_SHM);
		CHECK(res.blob_format == XRT_CONV_BLOB_SPZ);
		std::vector<uint8_t> chunk(4096);
		uint64_t got = 0, total = 0;
		const uint64_t off = 1024 * 1024 - 100;
		REQUIRE(conv_core_job_read(core.c, job, 0, off, chunk.data(), chunk.size(), &got, &total) ==
		        XRT_SUCCESS);
		CHECK(got == chunk.size());
		CHECK(total == jc->job_bytes);
		for (uint64_t k = 0; k < got; k++) {
			if (chunk[(size_t)k] != (uint8_t)((off + k) * 7u + 3u)) {
				FAIL("job bytes differ at " << off + k);
			}
		}
	}
	conv_fake_fini(&f);
}

TEST_CASE("stream: provisional outputs while WARMING, real after READY", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 0);
	c->warm_ms = 400;
	c->convert_ms = 2;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		CHECK(conv_core_task_state(core.c, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_INSTALLED);
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_ACTIVATING);

		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		CHECK((cr.outputs & XRT_CONV_OUT_DEPTH) != 0u);
		conv_stream_stats s = stats(core.c, cr.stream_id);
		CHECK(s.provisional);
		CHECK((s.row_state == XRT_CONV_STATE_WARMING || s.row_state == XRT_CONV_STATE_INSTALLED));

		// Frames wait (latest-wins) while warming: nothing is published.
		for (int i = 0; i < 3; i++) {
			REQUIRE(submit(core.c, cr.stream_id));
		}
		sleep_ms(100);
		conv_result r{};
		CHECK(conv_core_stream_acquire(core.c, cr.stream_id, false, &r) == XRT_ERROR_NO_IMAGE_AVAILABLE);
		CHECK(stats(core.c, cr.stream_id).provisional);
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_ACTIVATING);

		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, false, &r) == XRT_SUCCESS; }, 3000));
		CHECK_FALSE(r.provisional);
		CHECK((r.written & XRT_CONV_OUT_VIEWS) != 0u);
		CHECK((r.written & XRT_CONV_OUT_DEPTH) != 0u);
		CHECK(r.depth_info.range_min > 0.0f); // S6 measured the per-frame range
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		s = stats(core.c, cr.stream_id);
		CHECK_FALSE(s.provisional);
		CHECK(s.row_state == XRT_CONV_STATE_READY);
		CHECK(s.dropped >= 2u); // latest-wins while waiting
		CHECK(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_WARMING));
		CHECK(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_READY));
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);

		// READY and lacking a required output: refused (never a re-selection).
		auto bad = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_CONFIDENCE, 2);
		xrt_conv_wire_stream_created cr2{};
		CHECK(conv_core_stream_create(core.c, 1, &bad, nullptr, &cr2) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		// G2: max_views enforced at create.
		auto many = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 9);
		CHECK(conv_core_stream_create(core.c, 1, &many, nullptr, &cr2) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("stream: observer-only depth reaches the service consumer, never the app (#2003, ADR-046 A1)", "[conv_lanes]")
{
	// A VIEWS_MONO stream whose app asked for VIEWS only, on a provider that
	// can also produce depth, with runtime auto-convergence on: the provider
	// is asked for the depth (observer-only), S8 never publishes it to the
	// app, and the service's own consumer (the lifted-rect depth cursor)
	// reads it through provider_written. The pre-core path pinned the
	// module's depth whenever one was produced; the core must too.
	struct Obs
	{
		int seen = 0;
	};
	static const conv_observer_ops ops = {
	    [](void *) {},
	    [](void *ctx, const xrt_conv_depth_info *, const conv_depth_samples *, const float *, uint64_t) {
		    static_cast<Obs *>(ctx)->seen++;
	    },
	    nullptr,
	    nullptr,
	};
	static Obs obs;
	obs.seen = 0;

	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 0);
	c->warm_ms = 0;
	c->convert_ms = 1;
	{
		conv_core_config cfg{};
		cfg.alloc.alloc = cpu_alloc;
		cfg.alloc.free = cpu_free;
		cfg.create_convergence_observer = [](void *ud, conv_observer *out) {
			out->ops = &ops;
			out->ctx = ud;
			return true;
		};
		cfg.observer_ud = &obs;
		cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
		cfg.prewarm_task_mask = 1ull << 63;
		cfg.rear_cap_m = -1.0f;
		cfg.tick_ms = 10;
		conv_core *core = nullptr;
		REQUIRE(conv_core_create(&cfg, &core) == XRT_SUCCESS);
		conv_provider_desc pd{};
		pd.id = f.id;
		pd.probe_order = 100;
		pd.enabled = true;
		pd.iface = &f.iface;
		pd.inst = conv_fake_inst(&f);
		REQUIRE(conv_core_add_provider(core, &pd) >= 0);

		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		conv_stream_options opts{};
		opts.auto_convergence = true;
		opts.eyes_dp = -1;
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core, 1, &d, &opts, &cr) == XRT_SUCCESS);
		CHECK(cr.outputs == XRT_CONV_OUT_VIEWS); // the app never gets the depth
		REQUIRE(wait_until(
		    [&] { return conv_core_task_state(core, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_READY; },
		    3000));
		REQUIRE(submit(core, cr.stream_id));
		conv_result r{};
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core, cr.stream_id, false, &r) == XRT_SUCCESS; }, 3000));
		CHECK(r.written == XRT_CONV_OUT_VIEWS);                 // S8 mask: app-facing
		CHECK((r.provider_written & XRT_CONV_OUT_VIEWS) != 0u); // a superset of written
		CHECK((r.provider_written & XRT_CONV_OUT_DEPTH) != 0u); // the service-side depth
		CHECK(r.depth.memory_kind == XRT_CONV_MEM_CPU);         // its target is live
		CHECK(r.depth_info.same_inference == 1u);
		CHECK(r.depth_info.range_min > 0.0f); // S6 ran on it
		CHECK(obs.seen >= 1);                 // and so did the observer
		conv_core_stream_release(core, cr.stream_id, r.ring_slot);

		// Without observers nothing asks the provider for the depth: the
		// service consumer sees none either (parity with the pre-core path).
		conv_stream_options plain{};
		plain.eyes_dp = -1;
		xrt_conv_wire_stream_created cr2{};
		REQUIRE(conv_core_stream_create(core, 1, &d, &plain, &cr2) == XRT_SUCCESS);
		REQUIRE(submit(core, cr2.stream_id));
		conv_result r2{};
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core, cr2.stream_id, false, &r2) == XRT_SUCCESS; }, 3000));
		CHECK(r2.written == XRT_CONV_OUT_VIEWS);
		CHECK((r2.provider_written & XRT_CONV_OUT_DEPTH) == 0u);
		conv_core_stream_release(core, cr2.stream_id, r2.ring_slot);

		REQUIRE(conv_core_stream_destroy(core, cr.stream_id) == XRT_SUCCESS);
		REQUIRE(conv_core_stream_destroy(core, cr2.stream_id) == XRT_SUCCESS);
		conv_core_destroy(&core);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("stream: a provider declaring AUTO_CONVERGENCE owns AUTO; no runtime observer runs", "[conv_lanes]")
{
	// One convergence owner per stream (ADR-053 Amendment 1). The observer
	// here is always valid, so any frame on which the runtime consulted it
	// would reach the provider as DECODED.
	struct Obs
	{
		std::atomic<int> created{0};
		std::atomic<int> seen{0};
	};
	static const conv_observer_ops ops = {
	    [](void *) {},
	    [](void *ctx, const xrt_conv_depth_info *, const conv_depth_samples *, const float *, uint64_t) {
		    static_cast<Obs *>(ctx)->seen++;
	    },
	    [](void *, uint64_t, float *out) -> bool {
		    *out = 0.3f;
		    return true;
	    },
	    nullptr,
	};
	static Obs obs;

	for (const bool owns : {true, false}) {
		CAPTURE(owns);
		obs.created = 0;
		obs.seen = 0;
		conv_fake_provider f;
		conv_fake_init(&f, owns ? "owns-auto" : "plain");
		conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
		                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH,
		                                     owns ? XRT_CONV_CAP_AUTO_CONVERGENCE : 0u);
		c->warm_ms = 0;
		c->convert_ms = 1;
		c->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
		{
			conv_core_config cfg{};
			cfg.alloc.alloc = cpu_alloc;
			cfg.alloc.free = cpu_free;
			cfg.create_convergence_observer = [](void *ud, conv_observer *out) {
				static_cast<Obs *>(ud)->created++;
				out->ops = &ops;
				out->ctx = ud;
				return true;
			};
			cfg.observer_ud = &obs;
			cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
			cfg.prewarm_task_mask = 1ull << 63;
			cfg.rear_cap_m = -1.0f;
			cfg.tick_ms = 10;
			conv_core *core = nullptr;
			REQUIRE(conv_core_create(&cfg, &core) == XRT_SUCCESS);
			conv_provider_desc pd{};
			pd.id = f.id;
			pd.probe_order = 100;
			pd.enabled = true;
			pd.iface = &f.iface;
			pd.inst = conv_fake_inst(&f);
			REQUIRE(conv_core_add_provider(core, &pd) >= 0);

			auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
			conv_stream_options opts{};
			opts.auto_convergence = true;
			opts.eyes_dp = -1;
			xrt_conv_wire_stream_created cr{};
			REQUIRE(conv_core_stream_create(core, 1, &d, &opts, &cr) == XRT_SUCCESS);
			REQUIRE(wait_until(
			    [&] {
				    return conv_core_task_state(core, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_READY;
			    },
			    3000));
			CHECK(obs.created.load() == (owns ? 0 : 1));

			auto one = [&](bool app_set, float rel) {
				// One frame at a time: wait for THIS submit's conversion (the
				// mailbox is latest-wins), so last_params is this frame's.
				const uint64_t before = stats(core, cr.stream_id).converted;
				REQUIRE(submit(core, cr.stream_id, 64, 32, 0, app_set, rel));
				REQUIRE(wait_until([&] { return stats(core, cr.stream_id).converted > before; }, 3000));
				conv_result r{};
				REQUIRE(wait_until(
				    [&] {
					    return conv_core_stream_acquire(core, cr.stream_id, false, &r) ==
					           XRT_SUCCESS;
				    },
				    3000));
				conv_core_stream_release(core, cr.stream_id, r.ring_slot);
				return f.last_params.convergence_mode;
			};
			// Frame 1 has no last range yet: AUTO either way.
			CHECK(one(false, 0.0f) == XRT_CONV_CONVERGENCE_AUTO);
			for (int i = 0; i < 4; i++) {
				CAPTURE(i);
				CHECK(one(false, 0.0f) ==
				      (owns ? XRT_CONV_CONVERGENCE_AUTO : XRT_CONV_CONVERGENCE_DECODED));
			}
			// The app's plane still wins over both owners.
			CHECK(one(true, 0.25f) == XRT_CONV_CONVERGENCE_DECODED);
			if (owns) {
				CHECK(obs.seen.load() == 0);
			} else {
				CHECK(obs.seen.load() >= 1);
			}

			REQUIRE(conv_core_stream_destroy(core, cr.stream_id) == XRT_SUCCESS);
			conv_core_destroy(&core);
		}
		CHECK(g_live_images.load() == 0);
		conv_fake_fini(&f);
	}
}

TEST_CASE("stream: metric depth hands an OWN_METRIC_BUDGET provider the app's strength (leia-conversion#66)",
          "[conv_lanes]")
{
	// The fake's METRIC depth is a 1..2 m ramp, shown on a 0.15 m rect: once
	// frame 1 has published that range, the budget rule's natural disparity
	// is over its cap, so its strength is 2.0. Before the fix every non-legacy
	// provider received that 2.0 (times the app's strength) in
	// params.strength; one that applies its own metric relief applied the
	// scene's range twice. A provider declaring OWN_METRIC_BUDGET receives the
	// app's strength as is.
	for (const bool own : {false, true}) {
		CAPTURE(own);
		conv_fake_provider f;
		conv_fake_init(&f, own ? "own-metric" : "plain");
		conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
		                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH,
		                                     own ? XRT_CONV_CAP_OWN_METRIC_BUDGET : 0u);
		c->warm_ms = 0;
		c->convert_ms = 1;
		c->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
		{
			conv_core_config cfg{};
			cfg.alloc.alloc = cpu_alloc;
			cfg.alloc.free = cpu_free;
			cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
			cfg.prewarm_task_mask = 1ull << 63;
			cfg.rear_cap_m = -1.0f;
			cfg.tick_ms = 10;
			conv_core *core = nullptr;
			REQUIRE(conv_core_create(&cfg, &core) == XRT_SUCCESS);
			conv_provider_desc pd{};
			pd.id = f.id;
			pd.probe_order = 100;
			pd.enabled = true;
			pd.iface = &f.iface;
			pd.inst = conv_fake_inst(&f);
			REQUIRE(conv_core_add_provider(core, &pd) >= 0);

			// Depth out too, so S6 measures the range (p05 / p95) of each result.
			auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 2);
			conv_stream_options opts{};
			opts.eyes_dp = -1;
			xrt_conv_wire_stream_created cr{};
			REQUIRE(conv_core_stream_create(core, 1, &d, &opts, &cr) == XRT_SUCCESS);
			REQUIRE(wait_until(
			    [&] {
				    return conv_core_task_state(core, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_READY;
			    },
			    3000));

			auto one = [&](float app_strength) {
				const uint64_t before = stats(core, cr.stream_id).converted;
				REQUIRE(submit(core, cr.stream_id, 64, 32, 0, false, 0.0f, nullptr, 0.15f, 0.10f,
				               app_strength));
				REQUIRE(wait_until([&] { return stats(core, cr.stream_id).converted > before; }, 3000));
				conv_result r{};
				REQUIRE(wait_until(
				    [&] {
					    return conv_core_stream_acquire(core, cr.stream_id, false, &r) ==
					           XRT_SUCCESS;
				    },
				    3000));
				conv_core_stream_release(core, cr.stream_id, r.ring_slot);
				return f.last_params.strength;
			};
			// Frame 1 has no range yet: the affine rule, the app's strength either way.
			CHECK(close_to(one(0.0f), 1.0, 1e-6));
			for (int i = 0; i < 3; i++) {
				CAPTURE(i);
				CHECK(close_to(one(0.0f), own ? 1.0 : 2.0, 1e-5));
				CHECK(close_to(one(0.5f), own ? 0.5 : 1.0, 1e-5));
			}

			REQUIRE(conv_core_stream_destroy(core, cr.stream_id) == XRT_SUCCESS);
			conv_core_destroy(&core);
		}
		CHECK(g_live_images.load() == 0);
		conv_fake_fini(&f);
	}
}

TEST_CASE("stream: rebinding on a terminal FAILED is signalled by discontinuity", "[conv_lanes]")
{
	conv_fake_provider fa, fb;
	conv_fake_init(&fa, "provider-a");
	conv_fake_init(&fb, "provider-b");
	for (conv_fake_provider *f : {&fa, &fb}) {
		conv_fake_cap *c =
		    conv_fake_add_cap(f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->state = XRT_CONV_STATE_READY;
		c->convert_ms = 2;
	}
	{
		Core core(false);
		REQUIRE(core.add(fa, 50) >= 0);
		REQUIRE(core.add(fb, 100) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "provider-a");

		conv_result r{};
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		CHECK_FALSE(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		// Device loss on A: FAILED(DEVICE_LOST), terminal for selection.
		conv_fake_find(&fa, 4)->fail_converts = true;
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).rebinds == 1u; }, 3000));
		const conv_stream_stats s = stats(core.c, cr.stream_id);
		CHECK(std::string(s.provider_id) == "provider-b");
		CHECK(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED));

		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		CHECK(r.discontinuity);
		CHECK((fb.first_frame_flags & XRT_CONV_FRAME_RESET) != 0u); // B starts with no temporal state
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		CHECK_FALSE(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(fb.resets_seen == 1u);

		// An app cut / seek: FRAME_RESET + discontinuity, no rebind.
		REQUIRE(conv_core_stream_reset(core.c, cr.stream_id) == XRT_SUCCESS);
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		CHECK(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(fb.resets_seen == 2u);
		CHECK(stats(core.c, cr.stream_id).rebinds == 1u);
	}
	conv_fake_fini(&fa);
	conv_fake_fini(&fb);
}

namespace {

//! begin_submit and hold the slot, as a producer copying its snapshot does.
conv_submit_slot
begin_only(conv_core *c, uint64_t sid)
{
	conv_submit_layout lay{};
	lay.image_count = 1;
	lay.width[0] = 64;
	lay.height[0] = 32;
	lay.format[0] = XRT_CONV_FMT_RGBA8_UNORM;
	lay.color_space[0] = XRT_CONV_CS_SRGB;
	lay.role[0] = XRT_CONV_IMG_COLOR;
	conv_submit_slot slot{};
	REQUIRE(conv_core_stream_begin_submit(c, sid, &lay, &slot) == XRT_SUCCESS);
	return slot;
}

} // namespace

// #2980: the Linux weave completes lifted rects on its own thread after the IPC
// reply, so the client's destroy / disconnect can land between begin_submit and
// commit. The stream must stay alive for that write.
TEST_CASE("stream: one destroyed mid-write is freed only after the commit or abort", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->state = XRT_CONV_STATE_READY;
	c->convert_ms = 2;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);

		for (const bool commit : {true, false}) {
			CAPTURE(commit);
			xrt_conv_wire_stream_created cr{};
			REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
			const conv_submit_slot slot = begin_only(core.c, cr.stream_id);
			const int live = g_live_images.load();
			REQUIRE(live > 0);

			// Client destroys the stream (or disconnects) mid-write.
			if (commit) {
				REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
			} else {
				conv_core_client_gone(core.c, 1);
			}
			sleep_ms(150); // the lane has had every chance to reap it
			CHECK(g_live_images.load() == live);

			// The producer's write still lands in live memory (ASan run).
			std::memset(slot.images[0].cpu_ptr, 0x40, (size_t)slot.images[0].byte_size);

			if (commit) {
				conv_frame_submit fr{};
				fr.source_time = (int64_t)now_ns();
				uint64_t fid = 0;
				CHECK(conv_core_stream_commit_submit(core.c, cr.stream_id, slot.slot, &fr, &fid) ==
				      XRT_ERROR_FEATURE_NOT_SUPPORTED);
			} else {
				conv_core_stream_abort_submit(core.c, cr.stream_id, slot.slot);
			}
			// The write is over: the stream goes.
			CHECK(wait_until([&] { return g_live_images.load() == 0; }, 2000));
		}
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("stream: a rebind waits for a write in progress", "[conv_lanes]")
{
	conv_fake_provider fa, fb;
	conv_fake_init(&fa, "provider-a");
	conv_fake_init(&fb, "provider-b");
	for (conv_fake_provider *f : {&fa, &fb}) {
		conv_fake_cap *c =
		    conv_fake_add_cap(f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->state = XRT_CONV_STATE_READY;
		c->convert_ms = 2;
	}
	{
		Core core(false);
		REQUIRE(core.add(fa, 50) >= 0);
		REQUIRE(core.add(fb, 100) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);

		// One slot held mid-write; a frame in the other fails terminally on A.
		const conv_submit_slot held = begin_only(core.c, cr.stream_id);
		conv_fake_find(&fa, 4)->fail_converts = true;
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until([&] { return core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED); },
		                   3000));
		sleep_ms(150);
		CHECK(stats(core.c, cr.stream_id).rebinds == 0u); // the write holds it

		conv_core_stream_abort_submit(core.c, cr.stream_id, held.slot);
		REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).rebinds == 1u; }, 3000));
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "provider-b");
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&fa);
	conv_fake_fini(&fb);
}

TEST_CASE("stream: a write waits for a rebind in progress (bounded)", "[conv_lanes]")
{
	// A's stream_destroy (the rebind's provider-side release, run with
	// streams_mtx dropped) is slow: 150 ms fits the begin_submit wait, 900 ms
	// does not (a provider wedged in it).
	for (const uint32_t destroy_ms : {150u, 900u}) {
		CAPTURE(destroy_ms);
		conv_fake_provider fa, fb;
		conv_fake_init(&fa, "provider-a");
		conv_fake_init(&fb, "provider-b");
		for (conv_fake_provider *f : {&fa, &fb}) {
			conv_fake_cap *c =
			    conv_fake_add_cap(f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
			c->state = XRT_CONV_STATE_READY;
			c->convert_ms = 2;
		}
		fa.stream_destroy_ms = destroy_ms;
		{
			Core core(false);
			REQUIRE(core.add(fa, 50) >= 0);
			REQUIRE(core.add(fb, 100) >= 0);
			auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
			xrt_conv_wire_stream_created cr{};
			REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
			conv_result r{};
			REQUIRE(submit(core.c, cr.stream_id)); // A's provider stream exists
			REQUIRE(wait_until(
			    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; },
			    2000));
			conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

			conv_fake_find(&fa, 4)->fail_converts = true;
			REQUIRE(submit(core.c, cr.stream_id));
			REQUIRE(wait_until(
			    [&] { return core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED); }, 3000));
			sleep_ms(50); // the lane is in do_rebind, inside A's stream_destroy
			REQUIRE(stats(core.c, cr.stream_id).rebinds == 0u);

			conv_submit_layout lay{};
			lay.image_count = 1;
			lay.width[0] = 64;
			lay.height[0] = 32;
			lay.format[0] = XRT_CONV_FMT_RGBA8_UNORM;
			lay.color_space[0] = XRT_CONV_CS_SRGB;
			lay.role[0] = XRT_CONV_IMG_COLOR;
			conv_submit_slot slot{};
			const uint64_t t0 = now_ns();
			const xrt_result_t xr = conv_core_stream_begin_submit(core.c, cr.stream_id, &lay, &slot);
			const double waited_ms = (double)(now_ns() - t0) / 1e6;
			CAPTURE(waited_ms);
			if (destroy_ms == 150u) {
				// Never refused: it waited for the rebind and then started.
				REQUIRE(xr == XRT_SUCCESS);
				CHECK(stats(core.c, cr.stream_id).rebinds == 1u);
				CHECK(waited_ms >= 20.0);
				conv_core_stream_abort_submit(core.c, cr.stream_id, slot.slot);
			} else {
				// Bounded: refused after the wait, not after the provider.
				CHECK(xr == XRT_ERROR_FEATURE_NOT_SUPPORTED);
				CHECK(waited_ms >= 200.0);
				CHECK(waited_ms < 700.0);
				REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).rebinds == 1u; }, 3000));
			}
			REQUIRE(submit(core.c, cr.stream_id)); // accepted once it is done
			REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
		}
		CHECK(g_live_images.load() == 0);
		conv_fake_fini(&fa);
		conv_fake_fini(&fb);
	}
}

/*
 *
 * Pipeline composition.
 *
 */

TEST_CASE("pipeline: compose golden (stages, outputs, provisional, view limits)", "[conv_lanes]")
{
	xrt_conv_capability depth{};
	depth.cap_id = 2;
	depth.task = XRT_CONV_TASK_DEPTH_VIDEO;
	depth.lanes = XRT_CONV_LANE_STREAM;
	depth.outputs = XRT_CONV_OUT_DEPTH;
	depth.input_formats = 1u << XRT_CONV_FMT_RGBA8_UNORM;
	depth.depth_kind = XRT_CONV_DEPTH_AFFINE_INVERSE;

	conv_pipeline_request req{};
	req.task = XRT_CONV_TASK_VIEWS_MONO;
	req.input_kind = XRT_CONV_INPUT_MONO;
	req.required_outputs = XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH;
	req.view_count = 3;
	req.source_format = XRT_CONV_FMT_RGBA8_UNORM;
	conv_pipeline p{};
	REQUIRE(conv_pipeline_compose(&req, &depth, true, true, &p) == XRT_SUCCESS);
	CHECK(p.composed);
	CHECK(p.stages == (CONV_STAGE_S0_SNAPSHOT | CONV_STAGE_S3_POLICY | CONV_STAGE_S4_PROVIDER |
	                   CONV_STAGE_S5_VIEWSYN | CONV_STAGE_S6_DEPTH | CONV_STAGE_S8_PUBLISH));
	CHECK(p.provider_outputs == XRT_CONV_OUT_DEPTH);
	CHECK(p.outputs == (XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH));
	CHECK(p.view_count == 3u);
	CHECK(p.depth_kind == XRT_CONV_DEPTH_AFFINE_INVERSE);

	// A weave-rect NV12 source with observers: S1, S2, S7 join.
	req.weave_rect_source = true;
	req.observers = true;
	req.source_format = XRT_CONV_FMT_NV12;
	REQUIRE(conv_pipeline_compose(&req, &depth, true, true, &p) == XRT_SUCCESS);
	CHECK((p.stages & (CONV_STAGE_S1_LETTERBOX | CONV_STAGE_S2_NORMALISE | CONV_STAGE_S7_OBSERVERS)) ==
	      (CONV_STAGE_S1_LETTERBOX | CONV_STAGE_S2_NORMALISE | CONV_STAGE_S7_OBSERVERS));

	// Composed views: 2..8 whatever the depth row says.
	req.view_count = 9;
	CHECK(conv_pipeline_compose(&req, &depth, true, true, &p) == XRT_ERROR_FEATURE_NOT_SUPPORTED);

	// A direct row lacking a required output: refused when READY, provisional otherwise.
	xrt_conv_capability views{};
	views.task = XRT_CONV_TASK_VIEWS_MONO;
	views.outputs = XRT_CONV_OUT_VIEWS;
	views.min_views = 2;
	views.max_views = 4;
	req = conv_pipeline_request{};
	req.task = XRT_CONV_TASK_VIEWS_MONO;
	req.required_outputs = XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH;
	req.view_count = 2;
	CHECK(conv_pipeline_compose(&req, &views, false, true, &p) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	REQUIRE(conv_pipeline_compose(&req, &views, false, false, &p) == XRT_SUCCESS);
	CHECK(p.provisional);
	CHECK((p.provider_outputs & XRT_CONV_OUT_DEPTH) != 0u);
	CHECK_FALSE(conv_pipeline_refine(&p, req.required_outputs, &views)); // READY still lacks it
	views.outputs |= XRT_CONV_OUT_DEPTH;
	REQUIRE(conv_pipeline_compose(&req, &views, false, false, &p) == XRT_SUCCESS);
	CHECK(conv_pipeline_refine(&p, req.required_outputs, &views));
	CHECK_FALSE(p.provisional);
	req.view_count = 5; // above this row's max_views (G2)
	CHECK(conv_pipeline_compose(&req, &views, false, true, &p) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
}

TEST_CASE("pipeline: a letterbox crop is the provider's screen, and the echoed rect", "[conv_lanes]")
{
	// A 3:2 picture pillarboxed in a 16:9 rect (0.344 x 0.1935 m), with an
	// uneven crop: columns 150..1770 of 1920, rows 0..1000 of 1080. The
	// provider converts only that area, so its screen and the rect the
	// viewpoints are resolved against must be that area, not the whole rect.
	conv_fake_provider f;
	conv_fake_init(&f, "depth-only");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 2, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_READY;
	c->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
	const float W = 0.344f, H = 0.1935f;
	const float active[4] = {150.0f / 1920.0f, 0.0f, 1770.0f / 1920.0f, 1000.0f / 1080.0f};
	const double aw = W * (1620.0 / 1920.0), ah = H * (1000.0 / 1080.0);
	const double cx = ((active[0] + active[2]) * 0.5 - 0.5) * W; // 0: centred horizontally
	const double cy = -((active[1] + active[3]) * 0.5 - 0.5) * H; // bottom cut: centre moves up
	{
		Core core(true);
		REQUIRE(core.add(f, 100) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);

		REQUIRE(submit(core.c, cr.stream_id, 64, 32, 0, false, 0.0f, active, W, H));
		conv_result r{};
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		// What the provider was told.
		CHECK(close_to(f.last_params.rect_width_m, aw, 1e-6));
		CHECK(close_to(f.last_params.rect_height_m, ah, 1e-6));
		{
			std::lock_guard<std::mutex> lk(core.vs.m);
			REQUIRE(core.vs.calls >= 1);
			CHECK(close_to(core.vs.last.rect_width_m, aw, 1e-6));
			CHECK(close_to(core.vs.last.rect_height_m, ah, 1e-6));
		}
		// The echo: the active area, and the crop itself unchanged.
		CHECK(close_to(r.rect_size[0], aw, 1e-6));
		CHECK(close_to(r.rect_size[1], ah, 1e-6));
		CHECK(close_to(r.rect_center[0], cx, 1e-6));
		CHECK(close_to(r.rect_center[1], cy, 1e-6));
		CHECK(cy > 0.0);
		CHECK(close_to(r.active[0], active[0], 1e-7));
		CHECK(close_to(r.active[3], active[3], 1e-7));
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		// No crop: the whole rect, as before.
		REQUIRE(submit(core.c, cr.stream_id, 64, 32, 0, false, 0.0f, nullptr, W, H));
		conv_result r2{};
		REQUIRE(wait_until(
		    [&] {
			    return conv_core_stream_acquire(core.c, cr.stream_id, true, &r2) == XRT_SUCCESS &&
			           r2.frame_id != r.frame_id;
		    },
		    2000));
		CHECK(close_to(f.last_params.rect_width_m, W, 1e-6));
		CHECK(close_to(r2.rect_size[0], W, 1e-6));
		CHECK(close_to(r2.rect_size[1], H, 1e-6));
		CHECK(close_to(r2.rect_center[1], 0.0, 1e-7));
		conv_core_stream_release(core.c, cr.stream_id, r2.ring_slot);
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	conv_fake_fini(&f);
}

TEST_CASE("pipeline: DEPTH provider + reference view synthesis serves VIEWS_MONO", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "depth-only");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 2, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_READY;
	c->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
	{
		Core core(true);
		REQUIRE(core.add(f, 100) >= 0);
		xrt_conv_wire_task_desc td{};
		REQUIRE(conv_core_get_task_desc(core.c, XRT_CONV_TASK_VIEWS_MONO, &td));
		CHECK((td.desc_flags & XRT_CONV_WIRE_DESC_COMPOSED) != 0u);
		CHECK(td.state == XRT_CONV_STATE_READY);
		CHECK(td.max_views == 8u);

		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 3);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		CHECK((cr.desc_flags & XRT_CONV_WIRE_DESC_COMPOSED) != 0u);
		CHECK(cr.view_count == 3u);
		CHECK(cr.outputs == (XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH));

		// Frame 1: the app asks for 0.25, but there is no range yet: AUTO.
		REQUIRE(submit(core.c, cr.stream_id, 64, 32, 0, true, 0.25f));
		conv_result r1{};
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r1) == XRT_SUCCESS; }, 2000));
		CHECK(f.last_params.convergence_mode == XRT_CONV_CONVERGENCE_AUTO);
		CHECK(r1.written == (XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH));
		CHECK(r1.views_info.view_count == 3u);
		CHECK(r1.depth_info.same_inference == 1u); // the views ARE this depth's
		CHECK((r1.depth_info.suggest_flags & 4u) != 0u);
		// S6 measured the ramp 1..2 m (p05 / p95 of the decoded values).
		CHECK(close_to(r1.depth_info.range_min, 1.0, 1e-5));
		CHECK(close_to(r1.depth_info.range_max, 2.0, 1e-5));
		const float p05 = r1.depth_info.range_p05, p95 = r1.depth_info.range_p95;
		CHECK(p05 > 1.0f);
		CHECK(p95 < 2.0f);
		{
			std::lock_guard<std::mutex> lk(core.vs.m);
			CHECK(core.vs.calls == 1);
			const conv_viewsyn_request &q = core.vs.last;
			CHECK(q.view_count == 3u);
			CHECK(q.layout == XRT_CONV_VIEWS_ROW);
			CHECK(close_to(q.range_near, p05, 1e-6)); // metric: smaller z = nearer
			CHECK(close_to(q.range_far, p95, 1e-6));
			// AUTO: the middle of the content in nearness.
			CHECK(close_to(q.convergence, 1.0 / (0.5 * (1.0 / p05 + 1.0 / p95)), 1e-4));
			// No range yet (frame 1): the affine rule, strength x default.
			CHECK(close_to(q.budget, CONV_POLICY_BUDGET_DEFAULT, 1e-6));
			// No eyes snapshot: the nominal pair, spread to 3 views at its spacing.
			CHECK(close_to(q.viewpoints_m[0][0], -CONV_POLICY_NOMINAL_IPD_M, 1e-6));
			CHECK(close_to(q.viewpoints_m[1][0], 0.0, 1e-6));
			CHECK(close_to(q.viewpoints_m[2][0], CONV_POLICY_NOMINAL_IPD_M, 1e-6));
			CHECK(close_to(q.viewpoints_m[1][2], U_LIFT_NOMINAL_Z_DEFAULT_M, 1e-6));
			CHECK(close_to(q.rect_width_m, 0.30, 1e-6));
		}
		// The views target holds the stage's pixels: view 2 is R = 2.
		const auto *px = static_cast<const uint8_t *>(r1.views.cpu_ptr);
		REQUIRE(px != nullptr);
		CHECK(r1.views.width == 3u * 64u);
		CHECK(px[(size_t)(2 * 64 + 5) * 4] == 2u);
		CHECK(px[1] == 0x55u);
		const xrt_conv_depth_info last = r1.depth_info;
		conv_core_stream_release(core.c, cr.stream_id, r1.ring_slot);

		// Frame 2: the plane reaches the provider in DECODED units, mapped
		// with frame 1's range, and the stage renders exactly that plane.
		REQUIRE(submit(core.c, cr.stream_id, 64, 32, 0, true, 0.25f));
		conv_result r2{};
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r2) == XRT_SUCCESS; }, 2000));
		conv_core_stream_release(core.c, cr.stream_id, r2.ring_slot);
		float expect = 0.0f;
		REQUIRE(conv_policy_convergence_to_decoded(0.25f, &last, &expect));
		CHECK(close_to(expect, 1.0 / (1.0 / p05 + 0.25 * (1.0 / p95 - 1.0 / p05)), 1e-5));
		CHECK(f.last_params.convergence_mode == XRT_CONV_CONVERGENCE_DECODED);
		CHECK(close_to(f.last_params.convergence, expect, 1e-6));
		{
			std::lock_guard<std::mutex> lk(core.vs.m);
			CHECK(close_to(core.vs.last.convergence, expect, 1e-6));
			// Metric with a range: from the content (nominal 0.5 m viewer, 0.3 m rect), capped.
			const double natural = 0.063 * (1.0 / p05 - 1.0 / p95) * 0.5 / 0.3;
			CHECK(close_to(core.vs.last.budget,
			               (std::min)(natural, (double)CONV_POLICY_BUDGET_DEFAULT *
			                                       CONV_POLICY_BUDGET_METRIC_MAX_FACTOR),
			               1e-5));
		}
		CHECK(close_to(r2.depth_info.convergence_value, expect, 1e-6));
	}
	conv_fake_fini(&f);
}


/*
 *
 * Policy stages.
 *
 */

TEST_CASE("policy: convergence DECODED mapping round-trips the app's [0,1]", "[conv_lanes]")
{
	struct Case
	{
		uint32_t kind;
		float a, b;          // p05, p95
		float near_v, far_v; // expected ends
	};
	const Case cases[] = {
	    {XRT_CONV_DEPTH_METRIC, 1.0f, 4.0f, 1.0f, 4.0f},
	    {XRT_CONV_DEPTH_METRIC_INVERSE, 0.25f, 1.0f, 1.0f, 0.25f},
	    {XRT_CONV_DEPTH_AFFINE_INVERSE, 0.1f, 0.9f, 0.9f, 0.1f},
	    {XRT_CONV_DEPTH_AFFINE_DISPARITY, -2.0f, 5.0f, 5.0f, -2.0f},
	    {XRT_CONV_DEPTH_AFFINE, 2.0f, 5.0f, 2.0f, 5.0f},
	    {XRT_CONV_DEPTH_STEREO_DISPARITY_PX, 3.0f, 12.0f, 12.0f, 3.0f},
	};
	for (const Case &c : cases) {
		CAPTURE(c.kind);
		xrt_conv_depth_info di{};
		di.kind = c.kind;
		di.range_p05 = c.a;
		di.range_p95 = c.b;
		float v = 0.0f;
		REQUIRE(conv_policy_convergence_to_decoded(0.0f, &di, &v));
		CHECK(close_to(v, c.near_v, 1e-6)); // 0 = the nearest content on the glass
		REQUIRE(conv_policy_convergence_to_decoded(1.0f, &di, &v));
		CHECK(close_to(v, c.far_v, 1e-6)); // 1 = the farthest
		for (float rel : {0.0f, 0.1f, 0.25f, 0.5f, 0.8f, 1.0f}) {
			REQUIRE(conv_policy_convergence_to_decoded(rel, &di, &v));
			float back = -1.0f;
			REQUIRE(conv_policy_convergence_from_decoded(v, &di, &back));
			CHECK(close_to(back, rel, 1e-5));
		}
	}
	// Linear in nearness: metric 1..4 m at 0.5 is 1 / ((1 + 0.25) / 2) = 1.6 m.
	xrt_conv_depth_info m{};
	m.kind = XRT_CONV_DEPTH_METRIC;
	m.range_p05 = 1.0f;
	m.range_p95 = 4.0f;
	float v = 0.0f;
	REQUIRE(conv_policy_convergence_to_decoded(0.5f, &m, &v));
	CHECK(close_to(v, 1.6, 1e-6));
	// min / max are the fallback when no percentile was computed; nothing = no mapping.
	xrt_conv_depth_info mm{};
	mm.kind = XRT_CONV_DEPTH_METRIC;
	mm.range_min = 1.0f;
	mm.range_max = 4.0f;
	REQUIRE(conv_policy_convergence_to_decoded(0.5f, &mm, &v));
	CHECK(close_to(v, 1.6, 1e-6));
	xrt_conv_depth_info none{};
	CHECK_FALSE(conv_policy_convergence_to_decoded(0.5f, &none, &v));

	// Source order: app, observer, validated hint, AUTO.
	xrt_conv_depth_info last = m;
	last.suggest_flags = 1u;
	last.suggested_convergence = 3.0f;
	xrt_conv_params p{};
	conv_policy_conv_out o{};
	conv_policy_conv_in in{};
	in.last = &last;
	in.app_set = true;
	in.app_rel01 = 0.5f;
	in.observer_valid = true;
	in.observer_rel01 = 0.0f;
	conv_policy_convergence(&in, &p, &o);
	CHECK(o.source == CONV_CONVERGENCE_SRC_APP);
	CHECK(p.convergence_mode == XRT_CONV_CONVERGENCE_DECODED);
	CHECK(close_to(p.convergence, 1.6, 1e-6));
	in.app_set = false;
	conv_policy_convergence(&in, &p, &o);
	CHECK(o.source == CONV_CONVERGENCE_SRC_OBSERVER);
	CHECK(close_to(p.convergence, 1.0, 1e-6));
	in.observer_valid = false;
	conv_policy_convergence(&in, &p, &o);
	CHECK(o.source == CONV_CONVERGENCE_SRC_AUTO); // hint ignored: not corpus-validated
	CHECK(p.convergence_mode == XRT_CONV_CONVERGENCE_AUTO);
	in.hint_allowed = true;
	conv_policy_convergence(&in, &p, &o);
	CHECK(o.source == CONV_CONVERGENCE_SRC_HINT);
	CHECK(close_to(p.convergence, 3.0, 1e-6));
	in.app_set = true;
	in.last = nullptr; // no range yet: a relative plane cannot be decoded
	conv_policy_convergence(&in, &p, &o);
	CHECK(p.convergence_mode == XRT_CONV_CONVERGENCE_AUTO);
}

TEST_CASE("policy: a provider that owns AUTO gets AUTO every frame; only the app's plane overrides it", "[conv_lanes]")
{
	CHECK(conv_policy_provider_owns_auto_convergence(XRT_CONV_CAP_AUTO_CONVERGENCE, false));
	CHECK_FALSE(conv_policy_provider_owns_auto_convergence(XRT_CONV_CAP_AUTO_CONVERGENCE, true)); // composed
	CHECK_FALSE(conv_policy_provider_owns_auto_convergence(XRT_CONV_CAP_SUGGESTS_CONVERGENCE, false));

	xrt_conv_depth_info last{};
	last.kind = XRT_CONV_DEPTH_METRIC;
	last.range_p05 = 1.0f;
	last.range_p95 = 4.0f;
	last.suggest_flags = 1u;
	last.suggested_convergence = 3.0f;
	conv_policy_conv_in in{};
	in.last = &last;
	in.observer_valid = true; // an observer that WOULD be valid, with a range...
	in.observer_rel01 = 0.4f;
	in.hint_allowed = true; // ...and a usable hint
	in.provider_owns_auto = true;
	for (int frame = 0; frame < 8; frame++) {
		CAPTURE(frame);
		xrt_conv_params p{};
		conv_policy_conv_out o{};
		in.observer_rel01 = 0.1f * (float)frame;
		conv_policy_convergence(&in, &p, &o);
		CHECK(o.source == CONV_CONVERGENCE_SRC_AUTO);
		CHECK(p.convergence_mode == XRT_CONV_CONVERGENCE_AUTO);
		CHECK(p.convergence == 0.0f);
	}
	in.app_set = true;
	in.app_rel01 = 0.5f;
	xrt_conv_params p{};
	conv_policy_conv_out o{};
	conv_policy_convergence(&in, &p, &o);
	CHECK(o.source == CONV_CONVERGENCE_SRC_APP);
	CHECK(p.convergence_mode == XRT_CONV_CONVERGENCE_DECODED);
	CHECK(close_to(p.convergence, 1.6, 1e-6));
}

TEST_CASE("policy: frames without a range never flip the convergence source (range carried)", "[conv_lanes]")
{
	// The live symptom: the depth readback is rate-limited, so most frames
	// reach S6 with no CPU samples and (for a provider that reports no range
	// of its own) a zero range. Mirrors conv_stream.c: each frame's depth
	// becomes the stream's last depth via conv_policy_depth_carry_range, and
	// the next frame's convergence is computed against it.
	auto frame_depth = [](bool has_range) {
		xrt_conv_depth_info d{};
		d.kind = XRT_CONV_DEPTH_AFFINE_INVERSE;
		d.value_scale = 1.0f;
		if (has_range) {
			d.range_min = 0.05f;
			d.range_max = 0.95f;
			d.range_p05 = 0.1f;
			d.range_p95 = 0.9f;
		}
		return d;
	};

	// Without the carry, the observer's plane blinks DECODED / AUTO per frame.
	{
		xrt_conv_depth_info last = frame_depth(true);
		uint32_t flips = 0, prev = CONV_CONVERGENCE_SRC_OBSERVER;
		for (int frame = 0; frame < 16; frame++) {
			conv_policy_conv_in in{};
			in.observer_valid = true;
			in.observer_rel01 = 0.48f;
			in.last = &last;
			xrt_conv_params p{};
			conv_policy_conv_out o{};
			conv_policy_convergence(&in, &p, &o);
			flips += o.source != prev ? 1u : 0u;
			prev = o.source;
			last = frame_depth(frame % 2 == 1); // raw overwrite (the old behaviour)
		}
		CHECK(flips > 4u); // the reproduced pumping
	}

	// With the carry: once a range was seen, the source never changes.
	xrt_conv_depth_info last{};
	bool has_last = false;
	uint32_t first_source = 0xFFFFFFFFu;
	float first_value = 0.0f;
	for (int frame = 0; frame < 32; frame++) {
		CAPTURE(frame);
		conv_policy_conv_in in{};
		in.observer_valid = true;
		in.observer_rel01 = 0.48f;
		in.last = has_last ? &last : nullptr;
		xrt_conv_params p{};
		conv_policy_conv_out o{};
		conv_policy_convergence(&in, &p, &o);
		if (has_last) {
			if (first_source == 0xFFFFFFFFu) {
				first_source = o.source;
				first_value = p.convergence;
			}
			CHECK(o.source == CONV_CONVERGENCE_SRC_OBSERVER);
			CHECK(o.source == first_source);
			CHECK(p.convergence_mode == XRT_CONV_CONVERGENCE_DECODED);
			CHECK(close_to(p.convergence, first_value, 1e-6)); // same range, same plane
		}
		// The provider's depth this frame: range only every third frame.
		xrt_conv_depth_info d = frame_depth(frame % 3 == 0);
		conv_policy_depth_carry_range(&d, has_last ? &last : nullptr);
		last = d;
		has_last = true;
	}

	// A fresh range replaces the carried one; another depth kind never inherits it.
	xrt_conv_depth_info prev = frame_depth(true);
	xrt_conv_depth_info fresh = frame_depth(true);
	fresh.range_p05 = 0.2f;
	CHECK(conv_policy_depth_carry_range(&fresh, &prev));
	CHECK(fresh.range_p05 == 0.2f);
	xrt_conv_depth_info other = frame_depth(false);
	other.kind = XRT_CONV_DEPTH_METRIC;
	CHECK_FALSE(conv_policy_depth_carry_range(&other, &prev));
	CHECK(other.range_p05 == 0.0f);
	xrt_conv_depth_info none = frame_depth(false);
	CHECK_FALSE(conv_policy_depth_carry_range(&none, nullptr));
}

TEST_CASE("policy: budget from the range for METRIC kinds only; affine is strength x default", "[conv_lanes]")
{
	auto metric = [](float zn, float zf) {
		xrt_conv_depth_info d{};
		d.kind = XRT_CONV_DEPTH_METRIC;
		d.range_p05 = zn;
		d.range_p95 = zf;
		return d;
	};
	conv_policy_budget_in in{};
	in.depth_kind = XRT_CONV_DEPTH_METRIC;
	in.strength = 1.0f;
	in.rear_cap_m = 0.05f;
	in.viewer_distance_m = 0.6f;
	in.display_width_m = 0.3f;
	in.ipd_m = 0.063f;
	conv_policy_budget_out o{};

	xrt_conv_depth_info a = metric(2.0f, 4.0f);
	in.last = &a;
	conv_policy_budget(&in, &o);
	CHECK(o.source == CONV_BUDGET_SRC_METRIC_RANGE);
	CHECK(close_to(o.budget, 0.063 * (0.5 - 0.25) * 0.6 / 0.3, 1e-6)); // 0.0315
	CHECK(close_to(o.rear_cap_m, 0.05, 1e-7));
	CHECK(close_to(o.strength, o.budget / CONV_POLICY_BUDGET_DEFAULT, 1e-6));
	xrt_conv_depth_info b = metric(2.0f, 3.0f);
	in.last = &b;
	conv_policy_budget(&in, &o);
	CHECK(close_to(o.budget, 0.063 * (0.5 - 1.0 / 3.0) * 2.0, 1e-6)); // a shallower scene, less disparity
	xrt_conv_depth_info deep = metric(0.5f, 50.0f);
	in.last = &deep;
	conv_policy_budget(&in, &o);
	CHECK(close_to(o.budget, CONV_POLICY_BUDGET_DEFAULT * CONV_POLICY_BUDGET_METRIC_MAX_FACTOR, 1e-6)); // capped
	in.strength = 0.5f;
	conv_policy_budget(&in, &o);
	CHECK(close_to(o.budget, CONV_POLICY_BUDGET_DEFAULT * CONV_POLICY_BUDGET_METRIC_MAX_FACTOR * 0.5, 1e-6));
	// METRIC ignores a strength hint even when validated.
	deep.suggest_flags = 2u;
	deep.suggested_strength = 0.25f;
	in.corpus_validated = true;
	conv_policy_budget(&in, &o);
	CHECK(o.source == CONV_BUDGET_SRC_METRIC_RANGE);

	// Affine kinds: the range says nothing absolute.
	for (uint32_t kind : {XRT_CONV_DEPTH_AFFINE, XRT_CONV_DEPTH_AFFINE_INVERSE, XRT_CONV_DEPTH_AFFINE_DISPARITY,
	                      XRT_CONV_DEPTH_STEREO_DISPARITY_PX, XRT_CONV_DEPTH_UNKNOWN}) {
		CAPTURE(kind);
		in.depth_kind = kind;
		in.strength = 0.8f;
		in.corpus_validated = false;
		xrt_conv_depth_info r1{}, r2{};
		r1.kind = r2.kind = kind;
		r1.range_p05 = 0.1f;
		r1.range_p95 = 0.2f;
		r2.range_p05 = 0.0f;
		r2.range_p95 = 50.0f;
		r2.suggest_flags = 2u;
		r2.suggested_strength = 0.5f;
		in.last = &r1;
		conv_policy_budget(&in, &o);
		CHECK(o.source == CONV_BUDGET_SRC_STRENGTH);
		CHECK(close_to(o.budget, CONV_POLICY_BUDGET_DEFAULT * 0.8, 1e-7));
		in.last = &r2;
		conv_policy_budget(&in, &o);
		CHECK(close_to(o.budget, CONV_POLICY_BUDGET_DEFAULT * 0.8, 1e-7)); // hint ignored: not validated
		in.corpus_validated = true;
		conv_policy_budget(&in, &o);
		CHECK(o.source == CONV_BUDGET_SRC_VALIDATED_HINT);
		CHECK(close_to(o.budget, CONV_POLICY_BUDGET_DEFAULT * 0.8 * 0.5, 1e-7));
		CHECK(close_to(o.rear_cap_m, 0.05, 1e-7));
	}
}

TEST_CASE("policy: metric strength reaches an OWN_METRIC_BUDGET provider once, not twice (leia-conversion#66)",
          "[conv_lanes]")
{
	// A 0.34 m wide display at 0.6 m. For METRIC depth the budget rule's
	// strength is natural / default: the scene's real range is already in it.
	// A provider that turns that range into relief itself and then multiplies
	// by params.strength applies the metric amount twice; it declares
	// XRT_CONV_CAP_OWN_METRIC_BUDGET and receives the app's strength as is.
	auto metric = [](float zn, float zf) {
		xrt_conv_depth_info d{};
		d.kind = XRT_CONV_DEPTH_METRIC;
		d.range_p05 = zn;
		d.range_p95 = zf;
		return d;
	};
	const xrt_conv_depth_info indoor = metric(0.8f, 3.0f);
	const xrt_conv_depth_info outdoor = metric(5.0f, 1e9f); // 5 m to (effectively) infinity
	const double k = CONV_POLICY_NOMINAL_IPD_M * 0.6 / 0.34;
	const double nat_in = k * (1.0 / 0.8 - 1.0 / 3.0);  // 0.1019: over the cap
	const double nat_out = k * (1.0 / 5.0 - 1.0 / 1e9); // 0.0222
	const double cap = CONV_POLICY_BUDGET_DEFAULT * CONV_POLICY_BUDGET_METRIC_MAX_FACTOR;
	const double expect_in = (nat_in > cap ? cap : nat_in) / CONV_POLICY_BUDGET_DEFAULT; // 2.0
	const double expect_out = nat_out / CONV_POLICY_BUDGET_DEFAULT;                      // 0.926
	REQUIRE(close_to(expect_in, 2.0, 1e-6));
	REQUIRE(close_to(expect_out, 0.92647, 1e-4));

	struct Case
	{
		const xrt_conv_depth_info *last;
		double budget_strength;
	};
	for (const Case &cs : {Case{&indoor, expect_in}, Case{&outdoor, expect_out}}) {
		for (const float app : {1.0f, 0.5f, 0.0f}) {
			CAPTURE(cs.budget_strength, app);
			const float app_eff = app > 0.0f ? app : 1.0f;
			conv_policy_budget_in in{};
			in.depth_kind = XRT_CONV_DEPTH_METRIC;
			in.last = cs.last;
			in.strength = app;
			in.rear_cap_m = -1.0f;
			in.viewer_distance_m = 0.6f;
			in.display_width_m = 0.34f;
			conv_policy_budget_out o{};
			conv_policy_budget(&in, &o);
			REQUIRE(o.source == CONV_BUDGET_SRC_METRIC_RANGE);

			// A plain non-legacy provider: the budget's strength, NOT the
			// app's (this is what the double scaling consumed).
			const float plain = conv_policy_provider_strength(&o, app, XRT_CONV_DEPTH_METRIC, false, 0u);
			CHECK(close_to(plain, cs.budget_strength * app_eff, 1e-5));
			CHECK_FALSE(close_to(plain, app_eff, 1e-3));
			// OWN_METRIC_BUDGET: the app's strength as is; the budget (for
			// logging and composed views) is unchanged.
			const float own = conv_policy_provider_strength(&o, app, XRT_CONV_DEPTH_METRIC, false,
			                                                XRT_CONV_CAP_OWN_METRIC_BUDGET);
			CHECK(own == app_eff);
			CHECK(close_to(o.budget, cs.budget_strength * app_eff * CONV_POLICY_BUDGET_DEFAULT, 1e-6));
			// METRIC_INVERSE counts as metric too.
			CHECK(conv_policy_provider_strength(&o, app, XRT_CONV_DEPTH_METRIC_INVERSE, false,
			                                    XRT_CONV_CAP_OWN_METRIC_BUDGET) == app_eff);
			// Legacy units: the app's strength, as before.
			CHECK(conv_policy_provider_strength(&o, app, XRT_CONV_DEPTH_METRIC, true, 0u) == app_eff);
		}
	}

	// Affine depth: the flag changes nothing (the budget's strength stays,
	// including a validated hint).
	conv_policy_budget_out a{};
	a.strength = 0.4f;
	CHECK(conv_policy_provider_strength(&a, 0.8f, XRT_CONV_DEPTH_AFFINE_INVERSE, false,
	                                    XRT_CONV_CAP_OWN_METRIC_BUDGET) == 0.4f);
	CHECK(conv_policy_provider_strength(&a, 0.8f, XRT_CONV_DEPTH_AFFINE_INVERSE, false, 0u) == 0.4f);
	// A non-finite app strength reads as 1.
	CHECK(conv_policy_provider_strength(&a, NAN, XRT_CONV_DEPTH_METRIC, false, XRT_CONV_CAP_OWN_METRIC_BUDGET) ==
	      1.0f);
}

TEST_CASE("policy: viewpoints — explicit rebased, tracked N eyes, nominal when stale", "[conv_lanes]")
{
	conv_policy_view_in in{};
	in.view_count = 2;
	u_lift_view_control_default(&in.vc);
	in.rect_valid = true;
	in.rect_center[0] = 0.1f;
	in.rect_w_m = 0.3f;
	in.rect_h_m = 0.2f;
	in.nominal_z_m = 0.6f;
	conv_policy_view_state vs{};
	xrt_conv_params p{};
	conv_policy_view_out o{};

	// Explicit: only rebased to the rect centre.
	in.explicit_count = 2;
	in.explicit_xyz[0][0] = 0.07f;
	in.explicit_xyz[0][2] = 0.5f;
	in.explicit_xyz[1][0] = 0.13f;
	in.explicit_xyz[1][2] = 0.5f;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(p.viewpoint_source == XRT_CONV_VIEWPOINTS_EXPLICIT);
	CHECK(p.viewpoint_count == 2u);
	CHECK(close_to(p.viewpoints_xyz[0][0], -0.03, 1e-6));
	CHECK(close_to(p.viewpoints_xyz[1][0], 0.03, 1e-6));
	CHECK(p.viewpoint_frame == XRT_CONV_VIEWPOINT_FRAME_RECT);
	CHECK(close_to(p.baseline_m, 0.06, 1e-6));

	// Stale eyes: the nominal viewer pair in front of the rect.
	in.explicit_count = 0;
	in.eyes = nullptr;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(o.nominal);
	CHECK(p.viewpoint_count == 2u);
	CHECK(close_to(p.viewpoints_xyz[1][0] - p.viewpoints_xyz[0][0], CONV_POLICY_NOMINAL_IPD_M, 1e-6));
	CHECK(close_to(p.viewpoints_xyz[0][2], 0.6, 1e-6));

	// Four tracked eyes for four views are used as they are (centre-rebased).
	conv_eyes e{};
	e.valid = e.is_tracking = true;
	e.count = 4;
	for (uint32_t i = 0; i < 4; i++) {
		e.xyz[i][0] = 0.1f + 0.03f * ((float)i - 1.5f);
		e.xyz[i][2] = 0.6f;
	}
	in.eyes = &e;
	in.view_count = 4;
	in.recenter_off = true;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK_FALSE(o.nominal);
	CHECK(p.viewpoint_count == 4u);
	CHECK(close_to(p.viewpoints_xyz[0][0], -0.045, 1e-5));
	CHECK(close_to(p.viewpoints_xyz[3][0], 0.045, 1e-5));

	// A depth stream gets no viewpoints.
	in.view_count = 0;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(p.viewpoint_count == 0u);

	// The eyes slot: a retired DP reads stale.
	conv_eyes_slot slot;
	REQUIRE(conv_eyes_slot_init(&slot) == 0);
	conv_eyes got{};
	CHECK_FALSE(conv_eyes_slot_read(&slot, 0, 0, &got));
	e.timestamp_ns = 100;
	conv_eyes_slot_publish(&slot, &e);
	CHECK(conv_eyes_slot_read(&slot, 150, 0, &got));
	CHECK_FALSE(conv_eyes_slot_read(&slot, 1000, 500, &got)); // too old
	conv_eyes_slot_retire(&slot);
	CHECK_FALSE(conv_eyes_slot_read(&slot, 150, 0, &got));
	conv_eyes_slot_fini(&slot);
}

TEST_CASE("policy: the recentering in effect and what decided it", "[conv_lanes]")
{
	conv_policy_view_in in{};
	in.view_count = 2;
	u_lift_view_control_default(&in.vc);
	in.vc.hold_s = 3.0f;
	conv_policy_view_state vs{};
	xrt_conv_params p{};
	conv_policy_view_out o{};

	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(o.recenter_source == CONV_RECENTER_SRC_CONTROL);
	CHECK(o.recenter_mode == U_LIFT_RECENTER_EASE_BACK);
	CHECK(o.recenter_hold_s == 3.0f);
	CHECK(o.recenter_tau_s == U_LIFT_RECENTER_TAU_DEFAULT_S);

	in.vc.recenter_mode = U_LIFT_RECENTER_OFF;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(o.recenter_source == CONV_RECENTER_SRC_CONTROL);
	CHECK(o.recenter_mode == U_LIFT_RECENTER_OFF);

	// The environment override beats the control.
	in.vc.recenter_mode = U_LIFT_RECENTER_EASE_BACK;
	in.recenter_off = true;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(o.recenter_source == CONV_RECENTER_SRC_ENV);
	CHECK(o.recenter_mode == U_LIFT_RECENTER_OFF);

	// Explicit viewpoints never run the filter, override or not.
	in.explicit_count = 2;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(o.recenter_source == CONV_RECENTER_SRC_EXPLICIT);
	CHECK(o.recenter_mode == U_LIFT_RECENTER_OFF);

	in.view_count = 0;
	conv_policy_viewpoints(&in, &vs, &p, &o);
	CHECK(o.recenter_source == CONV_RECENTER_SRC_NONE);
}

TEST_CASE("policy: observers only see same-inference depth", "[conv_lanes]")
{
	struct Obs
	{
		int seen = 0, resets = 0;
	} obs;
	static const conv_observer_ops ops = {
	    [](void *ctx) { static_cast<Obs *>(ctx)->resets++; },
	    [](void *ctx, const xrt_conv_depth_info *, const conv_depth_samples *, const float *, uint64_t) {
		    static_cast<Obs *>(ctx)->seen++;
	    },
	    nullptr,
	    nullptr,
	};
	conv_observer o{&ops, &obs};
	xrt_conv_depth_info di{};
	di.same_inference = 0;
	CHECK_FALSE(conv_policy_observe(&o, &di, nullptr, nullptr, 0));
	di.same_inference = 1;
	CHECK(conv_policy_observe(&o, &di, nullptr, nullptr, 0));
	conv_policy_observer_reset(&o);
	CHECK(obs.seen == 1);
	CHECK(obs.resets == 1);
}

TEST_CASE("core: conv_hint_interest prewarms the default tasks; nothing registered reads UNAVAILABLE", "[conv_lanes]")
{
	conv_core_config cfg{};
	cfg.alloc.alloc = cpu_alloc;
	cfg.alloc.free = cpu_free;
	cfg.prewarm_on = CONV_PREWARM_INTEREST;
	cfg.tick_ms = 10;
	conv_core *c = nullptr;
	REQUIRE(conv_core_create(&cfg, &c) == XRT_SUCCESS);
	CHECK(conv_core_v3_state(c, 0, false) == CONV_V3_STATE_UNAVAILABLE);

	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	v->warm_ms = 50;
	conv_fake_cap *m =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	m->warm_ms = 50;
	conv_provider_desc d{};
	d.id = f.id;
	d.probe_order = 100;
	d.enabled = true;
	d.iface = &f.iface;
	d.inst = conv_fake_inst(&f);
	REQUIRE(conv_core_add_provider(c, &d) >= 0);
	CHECK(conv_core_task_state(c, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_INSTALLED);
	CHECK(conv_core_v3_state(c, 0, false) == CONV_V3_STATE_ACTIVATING); // never UNAVAILABLE while cold

	xrt_conv_wire_generation g0{};
	conv_core_get_generation(c, &g0);
	conv_core_hint_interest(c, 7, 0);
	REQUIRE(wait_until([&] { return conv_core_task_state(c, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_READY; },
	                   2000));
	// Only the prewarm tasks (views-mono, depth-video) warm; depth-mono stays cold.
	CHECK(conv_core_task_state(c, XRT_CONV_TASK_DEPTH_MONO) == XRT_CONV_STATE_INSTALLED);
	xrt_conv_wire_generation g1{};
	conv_core_get_generation(c, &g1);
	CHECK(g1.status_gen > g0.status_gen);
	CHECK(conv_core_v3_state(c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);
	conv_core_destroy(&c);
	CHECK(f.destroyed);
	conv_fake_fini(&f);
}

TEST_CASE("core: the prewarmed provider fails, so the next candidate is prewarmed and v3 reads READY", "[conv_lanes]")
{
	// The DisplayXR Browser waits for READY before its first create. The hint
	// prewarmed the first candidate; it failed (NeurD without its models), so
	// selection fell through to the next one -- which nobody warmed: v3 read
	// ACTIVATING forever and no stream was ever created to rebind.
	conv_core_config cfg{};
	cfg.alloc.alloc = cpu_alloc;
	cfg.alloc.free = cpu_free;
	cfg.prewarm_on = CONV_PREWARM_INTEREST;
	cfg.tick_ms = 10;

	conv_fake_provider l, o;
	conv_fake_init(&l, "prov-module");
	conv_fake_init(&o, "prov-open");
	conv_fake_cap *lc =
	    conv_fake_add_cap(&l, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	lc->warm_ms = 5;
	lc->warm_end_state = XRT_CONV_STATE_FAILED; // fails, retryable 0
	conv_fake_cap *oc =
	    conv_fake_add_cap(&o, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	oc->warm_ms = 5;

	auto add = [](conv_core *c, conv_fake_provider &f, uint32_t order) {
		conv_provider_desc d{};
		d.id = f.id;
		d.probe_order = order;
		d.enabled = true;
		d.iface = &f.iface;
		d.inst = conv_fake_inst(&f);
		return conv_core_add_provider(c, &d);
	};
	auto state_of = [](conv_core *c, uint32_t provider) {
		static conv_registry reg; // big; tests run serially
		conv_core_copy_registry(c, &reg);
		const int32_t ri = conv_registry_find_row(&reg, provider, 4);
		return ri < 0 ? XRT_CONV_STATE_UNKNOWN : reg.rows[ri].rd.state;
	};
	auto warms = [](conv_fake_provider &f) {
		os_mutex_lock(&f.mtx);
		const uint64_t n = f.warms;
		os_mutex_unlock(&f.mtx);
		return n;
	};

	SECTION("the next candidate warms to READY")
	{
		conv_core *c = nullptr;
		REQUIRE(conv_core_create(&cfg, &c) == XRT_SUCCESS);
		REQUIRE(add(c, l, 50) == 0);
		REQUIRE(add(c, o, 200) == 1);
		CHECK(conv_core_v3_state(c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_ACTIVATING);

		conv_core_hint_interest(c, 7, 0);
		REQUIRE(wait_until([&] { return state_of(c, 1) == XRT_CONV_STATE_READY; }, 2000));
		CHECK(state_of(c, 0) == XRT_CONV_STATE_FAILED);
		CHECK(conv_core_task_state(c, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_READY);
		CHECK(conv_core_v3_state(c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);
		CHECK(warms(l) == 1u);
		CHECK(warms(o) == 1u);
		conv_core_destroy(&c);
	}
	SECTION("every candidate failing warms each once, never a loop")
	{
		oc->warm_end_state = XRT_CONV_STATE_FAILED;
		conv_core *c = nullptr;
		REQUIRE(conv_core_create(&cfg, &c) == XRT_SUCCESS);
		REQUIRE(add(c, l, 50) == 0);
		REQUIRE(add(c, o, 200) == 1);

		conv_core_hint_interest(c, 7, 0);
		REQUIRE(wait_until([&] { return state_of(c, 1) == XRT_CONV_STATE_FAILED; }, 2000));
		CHECK(state_of(c, 0) == XRT_CONV_STATE_FAILED);
		sleep_ms(200); // 20 ticks
		CHECK(warms(l) == 1u);
		CHECK(warms(o) == 1u);
		CHECK(conv_core_v3_state(c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_UNAVAILABLE);
		conv_core_destroy(&c);
	}
	SECTION("PrewarmOn first-create: nothing before the first create, the fallback after it")
	{
		// The first create (another task) prewarms views-mono; its first
		// candidate fails with no stream of that task to rebind.
		cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
		cfg.prewarm_task_mask = 1ull << XRT_CONV_TASK_VIEWS_MONO;
		conv_fake_provider d;
		conv_fake_init(&d, "prov-depth");
		conv_fake_cap *dc =
		    conv_fake_add_cap(&d, 4, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
		dc->warm_ms = 5;
		conv_core *c = nullptr;
		REQUIRE(conv_core_create(&cfg, &c) == XRT_SUCCESS);
		REQUIRE(add(c, l, 50) == 0);
		REQUIRE(add(c, o, 200) == 1);
		REQUIRE(add(c, d, 300) == 2);
		sleep_ms(100);
		CHECK(warms(l) == 0u);
		CHECK(warms(o) == 0u);

		auto sd = stream_desc(XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_OUT_DEPTH, 0);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(c, 1, &sd, nullptr, &cr) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return state_of(c, 1) == XRT_CONV_STATE_READY; }, 2000));
		CHECK(state_of(c, 0) == XRT_CONV_STATE_FAILED);
		CHECK(warms(l) == 1u);
		CHECK(warms(o) == 1u);
		CHECK(conv_core_v3_state(c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);
		REQUIRE(conv_core_stream_destroy(c, cr.stream_id) == XRT_SUCCESS);
		conv_core_destroy(&c);
		conv_fake_fini(&d);
	}
	conv_fake_fini(&l);
	conv_fake_fini(&o);
}


/*
 *
 * #2030: still-image dedupe and per-DP eyes.
 *
 */

namespace {

xrt_conv_wire_stream_desc
photo_desc(uint32_t task, uint32_t outputs, uint32_t views, uint32_t hint)
{
	xrt_conv_wire_stream_desc d = stream_desc(task, outputs, views);
	d.content_hint = hint;
	return d;
}

//! One frame whose pixels are all @p fill; optionally rebinding the eyes.
bool
submit_fill(conv_core *c, uint64_t sid, uint8_t fill, uint32_t flags = 0, uint64_t eyes_dp = 0, bool rebind = false)
{
	conv_submit_layout lay{};
	lay.image_count = 1;
	lay.width[0] = 64;
	lay.height[0] = 32;
	lay.format[0] = XRT_CONV_FMT_RGBA8_UNORM;
	lay.color_space[0] = XRT_CONV_CS_SRGB;
	lay.role[0] = XRT_CONV_IMG_COLOR;
	conv_submit_slot slot{};
	if (conv_core_stream_begin_submit(c, sid, &lay, &slot) != XRT_SUCCESS) {
		return false;
	}
	std::memset(slot.images[0].cpu_ptr, fill, (size_t)slot.images[0].byte_size);
	conv_frame_submit fr{};
	fr.source_time = (int64_t)now_ns();
	fr.frame_flags = flags;
	fr.rect_valid = true;
	fr.rect_w_m = 0.30f;
	fr.rect_h_m = 0.20f;
	fr.eyes_dp_set = rebind;
	fr.eyes_dp = eyes_dp;
	uint64_t fid = 0;
	return conv_core_stream_commit_submit(c, sid, slot.slot, &fr, &fid) == XRT_SUCCESS;
}

//! Every committed frame has been converted, deduped, dropped or failed.
bool
drained(conv_core *c, uint64_t sid)
{
	conv_stream_stats s{};
	if (conv_core_stream_get_stats(c, sid, &s) != XRT_SUCCESS) {
		return false;
	}
	return s.converted + s.deduped + s.dropped + s.failed >= s.submitted;
}

//! Submit @p n identical frames, one at a time (none superseded).
void
submit_n(conv_core *c, uint64_t sid, uint8_t fill, int n)
{
	for (int i = 0; i < n; i++) {
		REQUIRE(submit_fill(c, sid, fill));
		REQUIRE(wait_until([&] { return drained(c, sid); }, 2000));
	}
}

conv_eyes
eyes_pair(float ipd, float z, bool tracking = true)
{
	conv_eyes e{};
	e.valid = true;
	e.is_tracking = tracking;
	e.count = 2;
	e.xyz[0][0] = -ipd * 0.5f;
	e.xyz[1][0] = ipd * 0.5f;
	e.xyz[0][2] = e.xyz[1][2] = z;
	e.timestamp_ns = now_ns();
	return e;
}

} // namespace

TEST_CASE("stream: an unchanged PHOTO input is republished, not re-converted", "[conv_lanes][dedupe]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS, XRT_CONV_CAP_EXPLICIT_VIEWPOINTS);
	c->convert_ms = 1;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		auto d = photo_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2, XRT_CONV_CONTENT_PHOTO);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		const uint64_t sid = cr.stream_id;

		// First frame converts; the identical ones after it never reach the provider.
		submit_n(core.c, sid, 0x80, 1);
		REQUIRE(wait_until([&] { return stats(core.c, sid).converted >= 1; }, 3000));
		submit_n(core.c, sid, 0x80, 30);
		conv_stream_stats s = stats(core.c, sid);
		CHECK(s.converted == 1u);
		CHECK(s.deduped == 30u);
		uint64_t provider_converts = 0;
		{
			os_mutex_lock(&f.mtx);
			provider_converts = f.converts;
			os_mutex_unlock(&f.mtx);
		}
		CHECK(provider_converts == 1u);

		// The republished result carries the newest frame id.
		conv_result r{};
		REQUIRE(conv_core_stream_acquire(core.c, sid, false, &r) == XRT_SUCCESS);
		CHECK(r.frame_id == s.submitted);
		CHECK((r.written & XRT_CONV_OUT_VIEWS) != 0u);
		conv_core_stream_release(core.c, sid, r.ring_slot);

		// A changed picture converts; so does an app reset of the same one.
		submit_n(core.c, sid, 0x81, 1);
		CHECK(stats(core.c, sid).converted == 2u);
		REQUIRE(submit_fill(core.c, sid, 0x81, XRT_CONV_FRAME_RESET));
		REQUIRE(wait_until([&] { return drained(core.c, sid); }, 2000));
		CHECK(stats(core.c, sid).converted == 3u);
		submit_n(core.c, sid, 0x81, 5);
		CHECK(stats(core.c, sid).converted == 3u);

		// New eyes are a new S3 decision: the views must follow them.
		conv_eyes e = eyes_pair(0.064f, 0.6f);
		conv_core_eyes_publish(core.c, 0x1000, &e);
		submit_n(core.c, sid, 0x81, 1);
		CHECK(stats(core.c, sid).converted == 4u);
		REQUIRE(conv_core_stream_destroy(core.c, sid) == XRT_SUCCESS);

		// A VIDEO stream of the same unchanged picture converts every frame.
		auto dv = photo_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2, XRT_CONV_CONTENT_VIDEO);
		xrt_conv_wire_stream_created cv{};
		REQUIRE(conv_core_stream_create(core.c, 1, &dv, nullptr, &cv) == XRT_SUCCESS);
		submit_n(core.c, cv.stream_id, 0x80, 1);
		REQUIRE(wait_until([&] { return stats(core.c, cv.stream_id).converted >= 1; }, 3000));
		submit_n(core.c, cv.stream_id, 0x80, 10);
		s = stats(core.c, cv.stream_id);
		CHECK(s.deduped == 0u);
		CHECK(s.converted + s.dropped == 11u);
		CHECK(s.converted >= 10u);
		REQUIRE(conv_core_stream_destroy(core.c, cv.stream_id) == XRT_SUCCESS);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("stream: a producer content key decides for GPU inputs", "[conv_lanes][dedupe]")
{
	// The core cannot read a GPU input: without a key it always converts, with
	// one equal keys dedupe. Simulated by keying CPU frames whose pixels differ
	// (the key wins over the bytes).
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->convert_ms = 1;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		auto d = photo_desc(XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_OUT_DEPTH, 0, XRT_CONV_CONTENT_PHOTO);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		const uint64_t sid = cr.stream_id;
		auto keyed = [&](uint8_t fill, uint64_t key) {
			conv_submit_layout lay{};
			lay.image_count = 1;
			lay.width[0] = 64;
			lay.height[0] = 32;
			lay.format[0] = XRT_CONV_FMT_RGBA8_UNORM;
			lay.role[0] = XRT_CONV_IMG_COLOR;
			conv_submit_slot slot{};
			REQUIRE(conv_core_stream_begin_submit(core.c, sid, &lay, &slot) == XRT_SUCCESS);
			std::memset(slot.images[0].cpu_ptr, fill, (size_t)slot.images[0].byte_size);
			conv_frame_submit fr{};
			fr.content_key = key;
			uint64_t fid = 0;
			REQUIRE(conv_core_stream_commit_submit(core.c, sid, slot.slot, &fr, &fid) == XRT_SUCCESS);
			REQUIRE(wait_until([&] { return drained(core.c, sid); }, 2000));
		};
		// The first result feeds the next frame's policy (the last depth range):
		// settle on two frames, then count.
		keyed(1, 42);
		REQUIRE(wait_until([&] { return stats(core.c, sid).converted >= 1; }, 3000));
		keyed(1, 42);
		const uint64_t c1 = stats(core.c, sid).converted;
		const uint64_t d1 = stats(core.c, sid).deduped;
		keyed(2, 42);
		keyed(3, 42);
		CHECK(stats(core.c, sid).converted == c1);
		CHECK(stats(core.c, sid).deduped == d1 + 2u);
		keyed(3, 43);
		CHECK(stats(core.c, sid).converted == c1 + 1u);
		REQUIRE(conv_core_stream_destroy(core.c, sid) == XRT_SUCCESS);
	}
	conv_fake_fini(&f);
}

TEST_CASE("policy: per-DP eyes — a stream reads the DP that owns its rect", "[conv_lanes][eyes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS, XRT_CONV_CAP_EXPLICIT_VIEWPOINTS);
	c->convert_ms = 1;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		const uint64_t dp_a = 0xA000, dp_b = 0xB000;

		// The core's own read: keyed, ANY = the latest publish, retired = stale,
		// NONE = stale; unknown = ANY while one DP ever published, then stale.
		conv_eyes ea = eyes_pair(0.060f, 0.6f), eb = eyes_pair(0.080f, 0.7f), got{};
		CHECK_FALSE(conv_core_eyes_read(core.c, CONV_EYES_DP_ANY, now_ns(), &got));
		CHECK_FALSE(conv_core_eyes_read(core.c, 0xC000, now_ns(), &got)); // nothing published yet
		conv_core_eyes_publish(core.c, dp_a, &ea);
		// Single screen: a DP that has not published yet reads the panel's eyes.
		REQUIRE(conv_core_eyes_read(core.c, 0xC000, now_ns(), &got));
		CHECK(close_to(got.xyz[1][0] - got.xyz[0][0], 0.060, 1e-6));
		conv_core_eyes_publish(core.c, dp_a, &ea); // the same DP again: still single
		REQUIRE(conv_core_eyes_read(core.c, 0xC000, now_ns(), &got));
		conv_core_eyes_publish(core.c, dp_b, &eb);
		REQUIRE(conv_core_eyes_read(core.c, dp_a, now_ns(), &got));
		CHECK(close_to(got.xyz[1][0] - got.xyz[0][0], 0.060, 1e-6));
		REQUIRE(conv_core_eyes_read(core.c, dp_b, now_ns(), &got));
		CHECK(close_to(got.xyz[1][0] - got.xyz[0][0], 0.080, 1e-6));
		REQUIRE(conv_core_eyes_read(core.c, CONV_EYES_DP_ANY, now_ns(), &got));
		CHECK(close_to(got.xyz[1][0] - got.xyz[0][0], 0.080, 1e-6)); // B published last
		// Two DPs have published: an unknown key never borrows another screen's eyes.
		CHECK_FALSE(conv_core_eyes_read(core.c, 0xC000, now_ns(), &got));
		CHECK_FALSE(got.valid);
		CHECK_FALSE(conv_core_eyes_read(core.c, CONV_EYES_DP_NONE, now_ns(), &got));

		// Streams follow their binding into the provider's viewpoints.
		auto d = photo_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2, XRT_CONV_CONTENT_VIDEO);
		xrt_conv_wire_stream_created cr{};
		conv_stream_options o{};
		o.eyes_dp = dp_a;
		REQUIRE(conv_core_stream_create(core.c, 1, &d, &o, &cr) == XRT_SUCCESS);
		const uint64_t sid = cr.stream_id;
		auto baseline = [&] {
			os_mutex_lock(&f.mtx);
			const xrt_conv_params p = f.last_params;
			os_mutex_unlock(&f.mtx);
			return (double)p.viewpoints_xyz[1][0] - (double)p.viewpoints_xyz[0][0];
		};
		auto convert_once = [&](uint64_t key, bool rebind) {
			const uint64_t before = stats(core.c, sid).converted;
			REQUIRE(submit_fill(core.c, sid, 0x80, 0, key, rebind));
			REQUIRE(wait_until([&] { return stats(core.c, sid).converted > before; }, 3000));
		};
		convert_once(0, false);
		CHECK(close_to(baseline(), 0.060, 1e-5));

		// The rect moved to B's screen: the submit rebinds.
		convert_once(dp_b, true);
		CHECK(close_to(baseline(), 0.080, 1e-5));
		// A frame that does not name a DP keeps the binding.
		ea = eyes_pair(0.050f, 0.6f);
		conv_core_eyes_publish(core.c, dp_a, &ea); // A publishes last: ANY would read A
		convert_once(0, false);
		CHECK(close_to(baseline(), 0.080, 1e-5));

		// B goes away: its streams read stale (the nominal viewer), even though
		// A is still live (another screen's eyes are in another display space).
		conv_core_eyes_retire(core.c, dp_b);
		CHECK_FALSE(conv_core_eyes_read(core.c, dp_b, now_ns(), &got));
		convert_once(0, false);
		CHECK(close_to(baseline(), CONV_POLICY_NOMINAL_IPD_M, 1e-5));

		// Explicit rebinding through the API.
		REQUIRE(conv_core_stream_bind_eyes(core.c, sid, dp_a) == XRT_SUCCESS);
		convert_once(0, false);
		CHECK(close_to(baseline(), 0.050, 1e-5));
		REQUIRE(conv_core_stream_bind_eyes(core.c, sid, CONV_EYES_DP_NONE) == XRT_SUCCESS);
		convert_once(0, false);
		CHECK(close_to(baseline(), CONV_POLICY_NOMINAL_IPD_M, 1e-5));
		REQUIRE(conv_core_stream_destroy(core.c, sid) == XRT_SUCCESS);

		// More DPs than slots: the least recently published one is evicted.
		for (uint64_t k = 1; k <= CONV_CORE_MAX_DPS + 2; k++) {
			conv_eyes e = eyes_pair(0.001f * (float)k, 0.6f);
			conv_core_eyes_publish(core.c, 0x10000 * k, &e);
		}
		const uint64_t newest = 0x10000ull * (CONV_CORE_MAX_DPS + 2);
		REQUIRE(conv_core_eyes_read(core.c, newest, now_ns(), &got));
		CHECK(close_to(got.xyz[1][0] - got.xyz[0][0], 0.001 * (CONV_CORE_MAX_DPS + 2), 1e-6));
	}
	conv_fake_fini(&f);
}

#if defined(CONV_LANES_SIM_STATIC)
extern "C" xrt_result_t
xrtConversionPluginNegotiate(uint32_t runtime_api_version,
                             const struct xrt_conversion_plugin_host_iface *host,
                             struct xrt_conversion_plugin_iface **out_iface,
                             uint32_t *out_plugin_api_version);

namespace {
bool
sim_setting(const char *key, char *buf, uint32_t size)
{
	const char *v = nullptr;
	if (std::strcmp(key, "ENABLE") == 0) {
		v = "1";
	} else if (std::strcmp(key, "LATENCY_MS") == 0) {
		v = "0";
	}
	if (v == nullptr || size == 0) {
		return false;
	}
	std::snprintf(buf, size, "%s", v);
	return true;
}
} // namespace

TEST_CASE("stream: still-image dedupe with the sim provider (converted stops growing)", "[conv_lanes][dedupe][sim]")
{
	static xrt_conversion_plugin_host_iface host{};
	host.struct_size = sizeof(host);
	host.host_api_version = XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT;
	host.get_setting = sim_setting;
	xrt_conversion_plugin_iface *iface = nullptr;
	uint32_t ver = 0;
	REQUIRE(xrtConversionPluginNegotiate(XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT, &host, &iface, &ver) ==
	        XRT_SUCCESS);
	xrt_conversion_plugin_instance *inst = nullptr;
	REQUIRE(iface->probe(&inst) == XRT_SUCCESS);
	REQUIRE(inst != nullptr);

	Core core(false);
	conv_provider_desc pd{};
	pd.id = "sim-conversion";
	pd.probe_order = 250;
	pd.enabled = true;
	pd.iface = iface;
	pd.inst = inst;
	REQUIRE(conv_core_add_provider(core.c, &pd) >= 0);

	for (const uint32_t task : {(uint32_t)XRT_CONV_TASK_VIEWS_MONO, (uint32_t)XRT_CONV_TASK_DEPTH_MONO}) {
		CAPTURE(task);
		const bool views = task == XRT_CONV_TASK_VIEWS_MONO;
		auto d = photo_desc(task, views ? XRT_CONV_OUT_VIEWS : XRT_CONV_OUT_DEPTH, views ? 2u : 0u,
		                    XRT_CONV_CONTENT_PHOTO);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		const uint64_t sid = cr.stream_id;
		submit_n(core.c, sid, 0x40, 1);
		REQUIRE(wait_until([&] { return stats(core.c, sid).converted >= 1; }, 5000));
		submit_n(core.c, sid, 0x40, 2); // the first result feeds the next policy decision

		// Page rate for one second of an unchanged picture: no new conversions.
		const uint64_t c0 = stats(core.c, sid).converted;
		const uint64_t t0 = now_ns();
		int frames = 0;
		while (now_ns() - t0 < 1000 * MS) {
			submit_n(core.c, sid, 0x40, 1);
			frames++;
			sleep_ms(40); // ~24 Hz
		}
		const conv_stream_stats s = stats(core.c, sid);
		INFO("frames " << frames << " converted " << s.converted << " deduped " << s.deduped);
		CHECK(s.converted == c0);
		CHECK(s.deduped >= (uint64_t)frames);

		// The sim output is still there, under the newest frame id.
		conv_result r{};
		REQUIRE(conv_core_stream_acquire(core.c, sid, false, &r) == XRT_SUCCESS);
		CHECK(r.frame_id == s.submitted);
		CHECK((r.written & (views ? XRT_CONV_OUT_VIEWS : XRT_CONV_OUT_DEPTH)) != 0u);
		conv_core_stream_release(core.c, sid, r.ring_slot);

		// A changed picture converts.
		submit_n(core.c, sid, 0x41, 1);
		CHECK(stats(core.c, sid).converted == c0 + 1);
		REQUIRE(conv_core_stream_destroy(core.c, sid) == XRT_SUCCESS);
	}
}
#endif


/*
 *
 * #2030: CPU-memory provider results reach GPU-only consumers.
 *
 */

namespace {

std::atomic<int> g_mirror_uploads{0};

//! A "GPU" allocator for mirrors: CPU memory tagged as a shared texture.
bool
mirror_alloc(void *ud, const conv_image_request *req, xrt_conv_image *out)
{
	if (!cpu_alloc(ud, req, out)) {
		return false;
	}
	if ((req->usage & CONV_IMAGE_USAGE_MIRROR) != 0) {
		out->memory_kind = XRT_CONV_MEM_WIN32_NT_HANDLE; // what the D3D11 glue hands back
	}
	return true;
}

bool
mirror_upload(void *, const xrt_conv_image *src, const xrt_conv_image *dst)
{
	if (src->memory_kind != XRT_CONV_MEM_CPU || dst->memory_kind != XRT_CONV_MEM_WIN32_NT_HANDLE ||
	    src->byte_size != dst->byte_size) {
		return false;
	}
	std::memcpy(dst->cpu_ptr, src->cpu_ptr, (size_t)src->byte_size);
	g_mirror_uploads++;
	return true;
}

} // namespace

TEST_CASE("stream: a CPU provider's views and depth are published through a GPU mirror", "[conv_lanes][mirror]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, XRT_CONV_CAP_EXPLICIT_VIEWPOINTS);
	c->convert_ms = 1;
	for (const bool with_upload : {true, false}) {
		CAPTURE(with_upload);
		g_mirror_uploads = 0;
		conv_core_config cfg{};
		cfg.alloc.alloc = mirror_alloc;
		cfg.alloc.free = cpu_free;
		cfg.alloc.upload = with_upload ? mirror_upload : nullptr;
		cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
		cfg.prewarm_task_mask = 1ull << 63;
		cfg.rear_cap_m = -1.0f;
		cfg.tick_ms = 10;
		conv_core *core = nullptr;
		REQUIRE(conv_core_create(&cfg, &core) == XRT_SUCCESS);
		conv_provider_desc d{};
		d.id = f.id;
		d.probe_order = 100;
		d.enabled = true;
		d.iface = &f.iface;
		d.inst = conv_fake_inst(&f);
		REQUIRE(conv_core_add_provider(core, &d) >= 0);

		auto sd = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core, 1, &sd, nullptr, &cr) == XRT_SUCCESS);
		for (int i = 0; i < 3; i++) {
			REQUIRE(submit(core, cr.stream_id));
			REQUIRE(wait_until([&] { return drained(core, cr.stream_id); }, 3000));
		}
		conv_result r{};
		REQUIRE(conv_core_stream_acquire(core, cr.stream_id, false, &r) == XRT_SUCCESS);
		REQUIRE((r.written & XRT_CONV_OUT_VIEWS) != 0u);
		REQUIRE((r.written & XRT_CONV_OUT_DEPTH) != 0u);
		const uint32_t want_kind = with_upload ? XRT_CONV_MEM_WIN32_NT_HANDLE : XRT_CONV_MEM_CPU;
		CHECK(r.views.memory_kind == want_kind);
		CHECK(r.depth.memory_kind == want_kind);
		// The published bytes are this frame's (the fake fills views with the frame id).
		const auto *px = static_cast<const uint8_t *>(r.views.cpu_ptr);
		REQUIRE(px != nullptr);
		CHECK(px[0] == (uint8_t)(r.frame_id & 0xFF));
		CHECK(px[r.views.byte_size - 1] == (uint8_t)(r.frame_id & 0xFF));
		CHECK(g_mirror_uploads.load() == (with_upload ? 2 * (int)stats(core, cr.stream_id).converted : 0));
		conv_core_stream_release(core, cr.stream_id, r.ring_slot);
		REQUIRE(conv_core_stream_destroy(core, cr.stream_id) == XRT_SUCCESS);
		conv_core_destroy(&core);
		CHECK(g_live_images.load() == 0); // mirrors freed with their ring slots
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: row activity counts bound streams and queued jobs; each change moves status_gen (#2029)",
          "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	v->state = XRT_CONV_STATE_READY;
	conv_fake_cap *jc =
	    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
	jc->state = XRT_CONV_STATE_READY;
	jc->job_ms = 5000;
	f.cancel_poll_ms = 10;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		auto gen = [&] {
			xrt_conv_wire_generation g{};
			conv_core_get_generation(core.c, &g);
			return g.status_gen;
		};
		auto rows = [&](uint32_t cap, uint32_t *s, uint32_t *j) {
			conv_core_row_activity(core.c, "fake", cap, false, s, j);
		};
		uint32_t s = 9, j = 9;
		rows(4, &s, &j);
		CHECK(s == 0);
		CHECK(j == 0);
		conv_core_row_activity(core.c, "nobody", 4, false, &s, &j);
		CHECK(s == 0);

		// Stream create: counted, and the generation moved.
		uint64_t g0 = gen();
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{}, cr2{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		REQUIRE(conv_core_stream_create(core.c, 2, &d, nullptr, &cr2) == XRT_SUCCESS);
		CHECK(gen() > g0);
		rows(4, &s, &j);
		CHECK(s == 2);
		CHECK(j == 0);
		// The composed row over the same cap is a different row.
		conv_core_row_activity(core.c, "fake", 4, true, &s, &j);
		CHECK(s == 0);

		// Destroy: uncounted at once (asynchronous reap or not), generation moved.
		g0 = gen();
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
		CHECK(gen() > g0);
		rows(4, &s, &j);
		CHECK(s == 1);
		// The connection going away drops its streams the same way.
		g0 = gen();
		conv_core_client_gone(core.c, 2);
		CHECK(gen() > g0);
		rows(4, &s, &j);
		CHECK(s == 0);

		// Jobs: queued / running count; finishing (cancel) uncounts and moves the generation.
		uint8_t pixels[16 * 16 * 4] = {};
		conv_job_create_info ji{};
		ji.task = XRT_CONV_TASK_SPLATS_MONO;
		ji.image_count = 1;
		ji.images[0].memory_kind = XRT_CONV_MEM_CPU;
		ji.images[0].cpu_ptr = pixels;
		ji.images[0].width = ji.images[0].height = 16;
		ji.images[0].row_stride = 64;
		ji.images[0].format = XRT_CONV_FMT_RGBA8_UNORM;
		ji.params.struct_size = sizeof(ji.params);
		g0 = gen();
		uint64_t j1 = 0, j2 = 0;
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &j1) == XRT_SUCCESS);
		REQUIRE(conv_core_job_submit(core.c, 1, &ji, &j2) == XRT_SUCCESS);
		CHECK(gen() > g0);
		rows(6, &s, &j);
		CHECK(s == 0);
		CHECK(j == 2);
		g0 = gen();
		REQUIRE(conv_core_job_cancel(core.c, j2) == XRT_SUCCESS);
		CHECK(gen() > g0);
		rows(6, &s, &j);
		CHECK(j == 1);
		REQUIRE(conv_core_job_cancel(core.c, j1) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] {
			    uint32_t ss = 0, jj = 0;
			    rows(6, &ss, &jj);
			    return jj == 0;
		    },
		    2000));
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a live policy change (PreferredProvider, AllowResearchOnly) reaches the next selection (#2029)",
          "[conv_lanes]")
{
	conv_fake_provider a, b, r;
	conv_fake_init(&a, "prov-a");
	conv_fake_init(&b, "prov-b");
	conv_fake_init(&r, "prov-research");
	for (conv_fake_provider *f : {&a, &b}) {
		conv_fake_cap *c =
		    conv_fake_add_cap(f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->state = XRT_CONV_STATE_READY;
	}
	conv_fake_cap *rc =
	    conv_fake_add_cap(&r, 2, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	rc->cap.licence_class = XRT_CONV_LICENCE_RESEARCH_ONLY;
	rc->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		REQUIRE(core.add(a, 100) >= 0);
		REQUIRE(core.add(b, 200) >= 0);
		REQUIRE(core.add(r, 300) >= 0);
		auto bound_to = [&](const char *want) {
			auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
			xrt_conv_wire_stream_created cr{};
			REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
			const std::string got = stats(core.c, cr.stream_id).provider_id;
			REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
			CHECK(got == want);
		};
		bound_to("prov-a"); // ProbeOrder

		xrt_conv_wire_generation g0{}, g1{};
		conv_core_get_generation(core.c, &g0);
		const char *pref[XRT_CONV_TASK_RESERVED_FIRST] = {};
		pref[XRT_CONV_TASK_VIEWS_MONO] = "prov-b";
		CHECK(conv_core_set_policy(core.c, pref, false));
		conv_core_get_generation(core.c, &g1);
		CHECK(g1.conv_gen > g0.conv_gen);
		CHECK(g1.status_gen > g0.status_gen);
		bound_to("prov-b");                                     // no restart
		CHECK_FALSE(conv_core_set_policy(core.c, pref, false)); // same policy: no change, no bump

		// The preference cleared: back to ProbeOrder.
		CHECK(conv_core_set_policy(core.c, nullptr, false));
		bound_to("prov-a");

		// AllowResearchOnly gates a research-only row live.
		CHECK_FALSE(conv_core_task_has_candidate(core.c, XRT_CONV_TASK_DEPTH_VIDEO));
		CHECK(conv_core_set_policy(core.c, nullptr, true));
		CHECK(conv_core_task_has_candidate(core.c, XRT_CONV_TASK_DEPTH_VIDEO));
		CHECK(conv_core_set_policy(core.c, nullptr, false));
		CHECK_FALSE(conv_core_task_has_candidate(core.c, XRT_CONV_TASK_DEPTH_VIDEO));
	}
	conv_fake_fini(&a);
	conv_fake_fini(&b);
	conv_fake_fini(&r);
}



TEST_CASE("core: cold rows follow their provider to UNLICENSED, so selection falls through (leia-conversion#11)",
          "[conv_lanes]")
{
	// One provider, one module behind several tasks (the Leia conversion
	// provider's shape): a warm of DEPTH_MONO finds the licence refused and the
	// provider reports EVERY capability UNLICENSED. VIEWS_MONO was never warmed;
	// it must stop being selected, so the next provider serves it.
	conv_fake_provider l, o;
	conv_fake_init(&l, "prov-module");
	conv_fake_init(&o, "prov-open");
	conv_fake_add_cap(&l, 1, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	conv_fake_add_cap(&l, 3, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	conv_fake_cap *oc =
	    conv_fake_add_cap(&o, 3, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	oc->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		REQUIRE(core.add(l, 50) >= 0);
		REQUIRE(core.add(o, 200) >= 0);
		auto first_candidate = [&](uint32_t task) {
			xrt_conv_wire_candidate c[4]{};
			const uint32_t n = conv_core_enum_candidates(core.c, task, c, 4);
			std::string out;
			for (uint32_t i = 0; i < n && out.empty(); i++) {
				if (conv_state_is_selectable(c[i].state)) {
					out = c[i].provider_id;
				}
			}
			return out;
		};
		// Cold and installed: the module's provider is first.
		CHECK(first_candidate(XRT_CONV_TASK_VIEWS_MONO) == "prov-module");
		sleep_ms(100); // a few ticks: an INSTALLED answer never fails a cold row
		CHECK(first_candidate(XRT_CONV_TASK_VIEWS_MONO) == "prov-module");

		// The module refuses its licence. No warm of VIEWS_MONO happens.
		conv_fake_set_state(&l, 1, XRT_CONV_STATE_UNLICENSED, XRT_CONV_FAIL_LICENCE, false);
		conv_fake_set_state(&l, 3, XRT_CONV_STATE_UNLICENSED, XRT_CONV_FAIL_LICENCE, true);
		REQUIRE(wait_until([&] { return first_candidate(XRT_CONV_TASK_VIEWS_MONO) == "prov-open"; }, 2000));
		CHECK(first_candidate(XRT_CONV_TASK_DEPTH_MONO).empty());

		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "prov-open");
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	conv_fake_fini(&l);
	conv_fake_fini(&o);
}


TEST_CASE("core: a describe from a licence refusal does not pin the provider off (leia-conversion#11)", "[conv_lanes]")
{
	// The module could not start (a service it needs was down): every
	// capability reads UNLICENSED and the provider, with nothing to read its
	// licence from, describes licence class UNKNOWN. The service persists that
	// describe; a fresh core must not restore it, or the licence gate drops the
	// rows, nothing warms them and the provider is never described again.
	const char *path = "/providers/prov-module.so";
	conv_fake_provider l;
	conv_fake_init(&l, "prov-module");
	conv_fake_cap *c1 =
	    conv_fake_add_cap(&l, 1, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	conv_fake_cap *c3 =
	    conv_fake_add_cap(&l, 3, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c1->cap.licence_class = XRT_CONV_LICENCE_UNKNOWN;
	c3->cap.licence_class = XRT_CONV_LICENCE_UNKNOWN;
	conv_fake_set_state(&l, 1, XRT_CONV_STATE_UNLICENSED, XRT_CONV_FAIL_LICENCE, false);
	conv_fake_set_state(&l, 3, XRT_CONV_STATE_UNLICENSED, XRT_CONV_FAIL_LICENCE, false);
	auto mk_desc = [&](bool live) {
		conv_provider_desc d{};
		d.id = l.id;
		d.probe_order = 50;
		d.enabled = true;
		d.binary_path = path;
		d.binary_size = 4096;
		d.binary_mtime = 77;
		if (live) {
			d.iface = &l.iface;
			d.inst = conv_fake_inst(&l);
		}
		return d;
	};
	std::vector<uint8_t> cache;
	{
		Core core(false);
		auto d = mk_desc(true);
		REQUIRE(conv_core_add_provider(core.c, &d) >= 0);
		REQUIRE(conv_core_provider_described(core.c, "prov-module"));
		cache.resize(conv_core_save_describe_cache(core.c, nullptr, 0));
		REQUIRE(conv_core_save_describe_cache(core.c, cache.data(), cache.size()) == cache.size());
	}
	{
		// The restart: the provider is registered from the describe cache only
		// (a satellite before its host is spawned).
		Core core(false);
		auto d = mk_desc(false);
		REQUIRE(conv_core_add_provider(core.c, &d) >= 0);
		CHECK(conv_core_load_describe_cache(core.c, cache.data(), cache.size()) == 0);
		// Not described: the service spawns the host once to describe it, and
		// that describe reads the licence again.
		CHECK_FALSE(conv_core_provider_described(core.c, "prov-module"));
	}
	conv_fake_fini(&l);
}

/*
 *
 * Satellite hosts: crash → WARMING(restarting); streams survive (roadmap §3.5).
 *
 */

namespace {

/*!
 * A satellite-shaped host for the core's crash path, with no process: it
 * wraps an in-service host and can be told to "die" (the epoch bumps, every
 * command still in flight completes as XRT_ERROR_IPC_FAILURE, registrations
 * are dropped, LOST is raised), to come back (RESTORED) or to give up
 * (CRASH_LOOP), as conv_host_proxy does around a real host process.
 */
struct FakeSat
{
	conv_host base{};
	conv_host *inner = nullptr;
	conv_fake_provider *prov = nullptr;
	std::mutex m;
	uint32_t epoch = 0;
	bool down = false;
	bool broken = false; //!< its channel broke; the exit (the epoch bump) is not seen yet
	std::vector<uint32_t> inner_regs; //!< inner indices registered in this epoch
	uint32_t registers = 0;           //!< register_image calls (all epochs)

	struct Track
	{
		FakeSat *sat;
		void (*orig)(conv_host_cmd *);
		void *orig_user;
		uint32_t epoch;
	};

	static FakeSat *
	of(conv_host *h)
	{
		return reinterpret_cast<FakeSat *>(h);
	}

	static constexpr uint32_t IDX_BITS = 16;

	void
	die(int32_t code, bool provider_cold = true)
	{
		std::vector<uint32_t> regs;
		{
			std::lock_guard<std::mutex> lk(m);
			epoch++;
			down = true;
			broken = false;
			regs.swap(inner_regs);
		}
		for (uint32_t r : regs) {
			conv_host_unregister_image(inner, r);
		}
		if (provider_cold) {
			// A fresh process knows nothing: every capability is INSTALLED again.
			for (uint32_t i = 0; i < prov->cap_count; i++) {
				conv_fake_set_state(prov, prov->caps[i].cap.cap_id, XRT_CONV_STATE_INSTALLED, 0, false);
			}
		}
		conv_host_raise_event(&base, CONV_HOST_EV_LOST, code);
	}

	//! The host is on its way out: the channel breaks, so the call in flight
	//! fails (CONV_CMD_HOST_LOST) and new ones are refused, before die().
	void
	break_channel()
	{
		std::lock_guard<std::mutex> lk(m);
		broken = true;
	}

	void
	revive()
	{
		{
			std::lock_guard<std::mutex> lk(m);
			down = false;
		}
		conv_host_raise_event(&base, CONV_HOST_EV_RESTORED, 0);
	}

	void
	give_up()
	{
		{
			std::lock_guard<std::mutex> lk(m);
			epoch++;
			down = true;
		}
		conv_host_raise_event(&base, CONV_HOST_EV_CRASH_LOOP, 0);
	}

	//! The supervisor latched FAILED (#2279): a declined probe (exit 11), an
	//! ABI reject, ... -- no respawn until a configuration change.
	void
	fail_terminally(int32_t reason)
	{
		{
			std::lock_guard<std::mutex> lk(m);
			epoch++;
			down = true;
		}
		conv_host_raise_event(&base, CONV_HOST_EV_FAILED, reason);
	}

	//! The configuration change cleared the latch: the next demand spawns a
	//! host that comes up (no RESTORED: nothing was running).
	void
	unlatch()
	{
		std::lock_guard<std::mutex> lk(m);
		down = false;
	}

	bool
	is_down()
	{
		std::lock_guard<std::mutex> lk(m);
		return down;
	}
};

void
sat_track_done(conv_host_cmd *cmd)
{
	auto *t = static_cast<FakeSat::Track *>(cmd->user);
	FakeSat *s = t->sat;
	{
		std::lock_guard<std::mutex> lk(s->m);
		if (t->epoch != s->epoch) {
			cmd->result = XRT_ERROR_IPC_FAILURE; // the process it ran in is gone
		} else if (s->broken) {
			cmd->result = XRT_ERROR_IPC_FAILURE;
			cmd->blocked |= CONV_CMD_HOST_LOST;
		}
	}
	cmd->on_complete = t->orig;
	cmd->user = t->orig_user;
	delete t;
	cmd->on_complete(cmd);
}

xrt_result_t
sat_describe_cap(conv_host *h, uint32_t index, xrt_conv_capability *out, uint32_t *out_count)
{
	return conv_host_describe_cap(FakeSat::of(h)->inner, index, out, out_count);
}

uint64_t
sat_get_generation(conv_host *h)
{
	return conv_host_get_generation(FakeSat::of(h)->inner);
}

xrt_result_t
sat_get_state(conv_host *h, uint32_t cap_id, xrt_conv_state *out)
{
	FakeSat *s = FakeSat::of(h);
	if (s->is_down()) {
		return XRT_ERROR_IPC_FAILURE;
	}
	const xrt_result_t r = conv_host_get_state(s->inner, cap_id, out);
	std::lock_guard<std::mutex> lk(s->m);
	if (r == XRT_SUCCESS && s->broken) {
		// The proxy's cached answer: what the host last reported.
		out->state = XRT_CONV_STATE_INSTALLED;
		out->failure_reason = 0;
		out->retryable = 0;
	}
	return r;
}

xrt_result_t
sat_get_output_desc(conv_host *h, uint64_t stream, uint32_t w, uint32_t hgt, xrt_conv_output_desc *out)
{
	FakeSat *s = FakeSat::of(h);
	if (s->is_down()) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return conv_host_get_output_desc(s->inner, stream, w, hgt, out);
}

xrt_result_t
sat_submit(conv_host *h, conv_host_cmd *cmd)
{
	FakeSat *s = FakeSat::of(h);
	auto *t = new FakeSat::Track{s, cmd->on_complete, cmd->user, 0};
	{
		std::lock_guard<std::mutex> lk(s->m);
		if (s->down || s->broken) {
			cmd->blocked |= CONV_CMD_HOST_DOWN;
			delete t;
			return XRT_ERROR_IPC_FAILURE;
		}
		t->epoch = s->epoch;
	}
	cmd->on_complete = sat_track_done;
	cmd->user = t;
	const xrt_result_t r = conv_host_submit(s->inner, cmd);
	if (r != XRT_SUCCESS) {
		cmd->on_complete = t->orig;
		cmd->user = t->orig_user;
		delete t;
	}
	return r;
}

void
sat_refresh_caps(conv_host *h)
{
	conv_host_refresh_caps(FakeSat::of(h)->inner);
}

xrt_result_t
sat_register_image(conv_host *h, const xrt_conv_image *img, uint32_t *out_index)
{
	FakeSat *s = FakeSat::of(h);
	uint32_t ep = 0;
	{
		std::lock_guard<std::mutex> lk(s->m);
		if (s->down) {
			return XRT_ERROR_IPC_FAILURE;
		}
		ep = s->epoch;
		s->registers++;
	}
	uint32_t idx = 0;
	const xrt_result_t r = conv_host_register_image(s->inner, img, &idx);
	if (r != XRT_SUCCESS) {
		return r;
	}
	std::lock_guard<std::mutex> lk(s->m);
	s->inner_regs.push_back(idx);
	*out_index = (ep << FakeSat::IDX_BITS) | idx;
	return XRT_SUCCESS;
}

void
sat_unregister_image(conv_host *h, uint32_t index)
{
	FakeSat *s = FakeSat::of(h);
	const uint32_t idx = index & ((1u << FakeSat::IDX_BITS) - 1u);
	{
		std::lock_guard<std::mutex> lk(s->m);
		if ((index >> FakeSat::IDX_BITS) != s->epoch) {
			return; // a dead incarnation's index: nothing to drop
		}
		auto it = std::find(s->inner_regs.begin(), s->inner_regs.end(), idx);
		if (it == s->inner_regs.end()) {
			return;
		}
		s->inner_regs.erase(it);
	}
	conv_host_unregister_image(s->inner, idx);
}

bool
sat_lookup_image(conv_host *h, uint32_t index, xrt_conv_image *out)
{
	FakeSat *s = FakeSat::of(h);
	{
		std::lock_guard<std::mutex> lk(s->m);
		if ((index >> FakeSat::IDX_BITS) != s->epoch) {
			return false;
		}
	}
	return conv_host_lookup_image(s->inner, index & ((1u << FakeSat::IDX_BITS) - 1u), out);
}

void
sat_heartbeat(conv_host *h, conv_host_heartbeat *out)
{
	conv_host_get_heartbeat(FakeSat::of(h)->inner, out);
}

void
sat_abandon(conv_host *h)
{
	(void)h; // the watchdog kill is the proxy's; not exercised with the fake
}

uint32_t
sat_get_epoch(conv_host *h)
{
	FakeSat *s = FakeSat::of(h);
	std::lock_guard<std::mutex> lk(s->m);
	return s->epoch;
}

void
sat_destroy(conv_host **hp)
{
	FakeSat *s = FakeSat::of(*hp);
	*hp = nullptr;
	conv_host_destroy(&s->inner);
	delete s;
}

conv_host_ops
make_sat_ops()
{
	conv_host_ops o{};
	o.describe_cap = sat_describe_cap;
	o.get_generation = sat_get_generation;
	o.get_state = sat_get_state;
	o.get_output_desc = sat_get_output_desc;
	o.submit = sat_submit;
	o.refresh_caps = sat_refresh_caps;
	o.register_image = sat_register_image;
	o.unregister_image = sat_unregister_image;
	o.lookup_image = sat_lookup_image;
	o.heartbeat = sat_heartbeat;
	o.abandon = sat_abandon;
	o.get_epoch = sat_get_epoch;
	o.destroy = sat_destroy;
	return o;
}

const conv_host_ops k_sat_ops = make_sat_ops();

//! Register @p f behind a FakeSat (the core owns it); returns it for scripting.
FakeSat *
add_satellite(Core &core, conv_fake_provider &f, uint32_t probe_order)
{
	auto *s = new FakeSat();
	s->prov = &f;
	REQUIRE(conv_host_inproc_create(f.id, &f.iface, conv_fake_inst(&f), &s->inner) == XRT_SUCCESS);
	s->base.ops = &k_sat_ops;
	s->base.hosting = CONV_HOSTING_SATELLITE;
	std::strncpy(s->base.provider_id, f.id, sizeof(s->base.provider_id) - 1);
	conv_provider_desc d{};
	d.id = f.id;
	d.probe_order = probe_order;
	d.hosting = CONV_HOSTING_SATELLITE;
	d.enabled = true;
	d.host = &s->base;
	REQUIRE(conv_core_add_provider(core.c, &d) >= 0);
	return s;
}

xrt_conv_wire_stream_created
views_stream(Core &core)
{
	auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
	xrt_conv_wire_stream_created cr{};
	REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
	return cr;
}

bool
convert_one_frame(Core &core, uint64_t sid, conv_result *r)
{
	if (!submit(core.c, sid)) {
		return false;
	}
	return wait_until([&] { return conv_core_stream_acquire(core.c, sid, true, r) == XRT_SUCCESS; }, 3000);
}

uint32_t
views_state(Core &core)
{
	return conv_core_task_state(core.c, XRT_CONV_TASK_VIEWS_MONO);
}

//! The row's own state (task state drops terminal rows from selection).
uint32_t
row_state(Core &core, uint32_t provider, uint32_t cap_id)
{
	static conv_registry reg; // big; tests run serially
	conv_core_copy_registry(core.c, &reg);
	const int32_t ri = conv_registry_find_row(&reg, provider, cap_id);
	return ri < 0 ? XRT_CONV_STATE_ABSENT : reg.rows[ri].rd.state;
}

} // namespace

TEST_CASE("satellite: a host crash keeps the stream; WARMING(restarting), re-open + re-register", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->state = XRT_CONV_STATE_READY;
	c->convert_ms = 2;
	c->warm_ms = 50;
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, f, 100);
		CHECK(views_state(core) == XRT_CONV_STATE_READY);
		const auto cr = views_stream(core);

		conv_result r{};
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		CHECK_FALSE(r.discontinuity);
		const uint64_t first_frame = r.frame_id;
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(f.streams_created == 1u);
		const uint32_t regs_before = sat->registers;

		// The host process dies (a crash, not an orderly exit).
		sat->die(-1);
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_WARMING; }, 2000));
		CHECK_FALSE(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED));
		{
			conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			REQUIRE(reg.row_count == 1u);
			CHECK(reg.rows[0].rd.restarting);
			CHECK(reg.rows[0].rd.restart_attempt == 1u);
		}

		// The stream handle stays valid; producers keep submitting
		// (latest-wins); the output ring keeps the last good result.
		for (int i = 0; i < 3; i++) {
			REQUIRE(submit(core.c, cr.stream_id));
		}
		sleep_ms(50);
		REQUIRE(conv_core_stream_acquire(core.c, cr.stream_id, false, &r) == XRT_SUCCESS);
		CHECK(r.frame_id == first_frame);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(stats(core.c, cr.stream_id).row_state == XRT_CONV_STATE_WARMING);

		// After the backoff the host is back: re-warm, re-open, re-register.
		sat->revive();
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 3000));
		CHECK(r.discontinuity); // implicit reset: no temporal state survived
		CHECK(r.frame_id != first_frame);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(views_state(core) == XRT_CONV_STATE_READY);
		CHECK(f.streams_created == 2u);                             // re-opened ...
		CHECK((f.first_frame_flags & XRT_CONV_FRAME_RESET) != 0u); // ... with FRAME_RESET
		CHECK(sat->registers > regs_before);                       // images re-registered
		conv_stream_stats s = stats(core.c, cr.stream_id);
		CHECK(s.reopens == 1u);
		CHECK(s.rebinds == 0u); // a restart is not a rebind
		CHECK(std::string(s.provider_id) == "sat");

		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		CHECK_FALSE(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		// A crash in the middle of a warm is a casualty, not a warm failure.
		c->warm_ms = 300;
		sat->die(-1);
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_WARMING; }, 2000));
		sat->revive();
		sleep_ms(60);
		sat->die(-1); // dies under the re-warm
		sleep_ms(400);
		CHECK(views_state(core) == XRT_CONV_STATE_WARMING);
		CHECK_FALSE(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED));
		c->warm_ms = 20;
		sat->revive();
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 3000));
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		CHECK(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		s = stats(core.c, cr.stream_id);
		CHECK(s.reopens == 2u);
		CHECK(s.rebinds == 0u);

		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("satellite: a warm cut off by its host's orderly exit is re-warmed, never FAILED", "[conv_lanes]")
{
	// The host idles out (exit 0) as a warm reaches it. The channel breaks and
	// fails the warm before the exit is seen and the epoch moves. That read as
	// FAILED(load), not retryable: nothing warmed the row again.
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->warm_ms = 100;
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, f, 100);
		uint32_t prev = 0, now = 0;
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_VIEWS_MONO, &prev, &now) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return f.warms == 1u; }, 2000));
		sat->break_channel();
		sleep_ms(250); // the warm has failed; the exit is not seen yet
		CHECK(row_state(core, 0, 4) == XRT_CONV_STATE_WARMING);

		c->warm_ms = 5;
		SECTION("the refused re-warm is owed a respawn: RESTORED")
		{
			sat->die(0);
			sat->revive();
		}
		SECTION("no respawn is owed: the core's own re-warm is the demand")
		{
			sat->die(0);
			sat->unlatch();
		}
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_READY; }, 3000));
		CHECK_FALSE(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED));
	}
	conv_fake_fini(&f);
}

TEST_CASE("satellite: crash-loop cutoff -> FAILED(crash_loop) -> the rebind rule, or the stream stays",
          "[conv_lanes]")
{
	conv_fake_provider fa, fb;
	conv_fake_init(&fa, "sat-a");
	conv_fake_init(&fb, "inproc-b");
	for (conv_fake_provider *f : {&fa, &fb}) {
		conv_fake_cap *c =
		    conv_fake_add_cap(f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->state = XRT_CONV_STATE_READY;
		c->convert_ms = 2;
		c->warm_ms = 5;
	}
	SECTION("supervisor cutoff with another candidate: the stream rebinds")
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, fa, 50);
		REQUIRE(core.add(fb, 100) >= 0);
		const auto cr = views_stream(core);
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "sat-a");
		conv_result r{};
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		sat->give_up();
		REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).rebinds == 1u; }, 3000));
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "inproc-b");
		{
			conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			const int32_t ri = conv_registry_find_row(&reg, 0, 4);
			REQUIRE(ri >= 0);
			CHECK(reg.rows[ri].rd.state == XRT_CONV_STATE_FAILED);
			CHECK(reg.rows[ri].rd.reason == XRT_CONV_FAIL_CRASH_LOOP);
		}
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		CHECK(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	SECTION("the readiness machine's own cutoff, no other candidate: the stream stays alive in FAILED")
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, fa, 50);
		const auto cr = views_stream(core);
		conv_result r{};
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		const uint64_t last = r.frame_id;
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		for (uint32_t i = 0; i < CONV_CRASH_LOOP_COUNT; i++) {
			sat->die(-1);
			REQUIRE(wait_until(
			    [&] {
				    const uint32_t st = row_state(core, 0, 4);
				    return st == XRT_CONV_STATE_WARMING || st == XRT_CONV_STATE_FAILED;
			    },
			    2000));
			if (i + 1 < CONV_CRASH_LOOP_COUNT) {
				sat->revive();
				REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 2000));
			}
		}
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_FAILED; }, 2000));
		{
			conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			CHECK(reg.rows[0].rd.reason == XRT_CONV_FAIL_CRASH_LOOP);
		}
		conv_stream_stats s{};
		REQUIRE(conv_core_stream_get_stats(core.c, cr.stream_id, &s) == XRT_SUCCESS); // still a handle
		CHECK(s.rebinds == 0u);
		CHECK(s.row_state == XRT_CONV_STATE_FAILED);
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(conv_core_stream_acquire(core.c, cr.stream_id, false, &r) == XRT_SUCCESS);
		CHECK(r.frame_id == last); // the last good result stays
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	conv_fake_fini(&fa);
	conv_fake_fini(&fb);
}

TEST_CASE("satellite: an orderly (idle) exit is not a crash; describe goes through the host", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, f, 100);
		{
			// No iface in this process: the rows came from the host's describe.
			conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			REQUIRE(reg.provider_count == 1u);
			CHECK(reg.providers[0].iface == nullptr);
			CHECK(reg.providers[0].hosting == CONV_HOSTING_SATELLITE);
			CHECK(reg.providers[0].described);
			CHECK(reg.row_count == 1u);
		}
		CHECK(conv_core_task_state(core.c, XRT_CONV_TASK_DEPTH_MONO) == XRT_CONV_STATE_READY);
		sat->die(0); // CONV_HOST_EXIT_ORDERLY
		REQUIRE(wait_until(
		    [&] { return conv_core_task_state(core.c, XRT_CONV_TASK_DEPTH_MONO) == XRT_CONV_STATE_EVICTED; },
		    2000));
		conv_registry reg;
		conv_core_copy_registry(core.c, &reg);
		CHECK(reg.rows[0].rd.crash_count == 0u);
		CHECK_FALSE(reg.rows[0].rd.restarting);
	}
	conv_fake_fini(&f);
}

TEST_CASE("satellite: a v3 lift query re-warms an idle-evicted row, so ACTIVATING is not a dead end",
          "[conv_lanes]")
{
	// The DisplayXR Browser gates its first lift create on READY. After the
	// host's idle exit the row is EVICTED, which reads ACTIVATING, and an
	// orderly exit is respawned only by the next demand -- so before this fix
	// "Convert to 3D" spun forever once the browser had been idle 10 minutes.
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->warm_ms = 5;
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, f, 100);
		conv_core_warm_task(core.c, XRT_CONV_TASK_VIEWS_MONO);
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 2000));

		sat->die(0); // CONV_HOST_EXIT_ORDERLY (idle)
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_EVICTED; }, 2000));
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_ACTIVATING);

		sat->unlatch(); // the supervisor spawns on the next demand
		// SBS and NVIEW both map to VIEWS_MONO: one warm, not two.
		CHECK(conv_core_v3_rewarm_evicted(core.c, CONV_V3_MODE_SBS | CONV_V3_MODE_NVIEW, false) == 1u);
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 2000));
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);
		// READY (or WARMING) is not EVICTED: a repeated poll requests nothing.
		CHECK(conv_core_v3_rewarm_evicted(core.c, CONV_V3_MODE_SBS, false) == 0u);
	}
	conv_fake_fini(&f);
}

namespace {

//! A PHOTO view stream, as the browser's "Convert to 3D" on a still image makes.
uint64_t
photo_stream(conv_core *c, bool auto_convergence)
{
	auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
	d.content_hint = XRT_CONV_CONTENT_PHOTO;
	conv_stream_options opts{};
	opts.auto_convergence = auto_convergence;
	opts.eyes_dp = CONV_EYES_DP_ANY;
	xrt_conv_wire_stream_created cr{};
	REQUIRE(conv_core_stream_create(c, 1, &d, &opts, &cr) == XRT_SUCCESS);
	return cr.stream_id;
}

uint64_t
fake_count(conv_fake_provider &f, uint64_t conv_fake_provider::*field)
{
	os_mutex_lock(&f.mtx);
	const uint64_t n = f.*field;
	os_mutex_unlock(&f.mtx);
	return n;
}

//! A new result was acquired (and released).
bool
got_result(conv_core *c, uint64_t sid, uint32_t timeout_ms)
{
	conv_result r{};
	if (!wait_until([&] { return conv_core_stream_acquire(c, sid, true, &r) == XRT_SUCCESS; }, timeout_ms)) {
		return false;
	}
	CHECK((r.written & XRT_CONV_OUT_VIEWS) != 0u);
	conv_core_stream_release(c, sid, r.ring_slot);
	return true;
}

} // namespace

TEST_CASE("stream: a refused stream_create is retried, and a PHOTO's only frame is converted", "[conv_lanes][refused]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	f.refuse_creates = 3;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		const uint64_t sid = photo_stream(core.c, false);
		REQUIRE(submit(core.c, sid)); // the only frame this still image ever sends
		REQUIRE(got_result(core.c, sid, 5000));
		CHECK(fake_count(f, &conv_fake_provider::creates_refused) == 3u);
		CHECK(fake_count(f, &conv_fake_provider::streams_created) == 1u);
		CHECK(fake_count(f, &conv_fake_provider::converts) == 1u);
		CHECK(stats(core.c, sid).converted == 1u);

		// The still-image dedupe works as usual afterwards.
		REQUIRE(submit(core.c, sid));
		REQUIRE(got_result(core.c, sid, 3000));
		CHECK(stats(core.c, sid).deduped == 1u);
		CHECK(fake_count(f, &conv_fake_provider::converts) == 1u);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("stream: a client that keeps submitting to the same handle recovers without a pause or a new create",
          "[conv_lanes][refused]")
{
	// The browser creates its stream once and never learns of the refusal.
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	f.refuse_creates = 3;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		const uint64_t sid = photo_stream(core.c, false);
		const uint64_t end = now_ns() + 5000ull * MS;
		while (stats(core.c, sid).converted == 0u && now_ns() < end) {
			REQUIRE(submit(core.c, sid));
			sleep_ms(16);
		}
		CHECK(got_result(core.c, sid, 1000));
		CHECK(fake_count(f, &conv_fake_provider::creates_refused) == 3u);
		CHECK(fake_count(f, &conv_fake_provider::streams_created) == 1u);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("satellite: after an idle exit, a describe that loses the observer's depth late does not strand a PHOTO",
          "[conv_lanes][refused]")
{
	// The field failure. A cold provider declares views + depth; once loaded it
	// may have no depth, and its describe says so only a moment after READY. A
	// stream created while the row re-warmed asked for the observer's depth in
	// its one stream_create, was refused, and stayed flat for good.
	static const conv_observer_ops ops = {
	    [](void *) {},
	    [](void *, const xrt_conv_depth_info *, const conv_depth_samples *, const float *, uint64_t) {},
	    nullptr,
	    nullptr,
	};
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 0);
	c->warm_ms = 50;
	f.create_outputs_ok = XRT_CONV_OUT_VIEWS; // what the loaded module can do
	// Optional output: the stream converts even if the describe never moves.
	const bool describe_moves = GENERATE(true, false);
	CAPTURE(describe_moves);
	{
		Core core(false);
		conv_core_destroy(&core.c);
		conv_core_config cfg{};
		cfg.alloc.alloc = cpu_alloc;
		cfg.alloc.free = cpu_free;
		cfg.create_convergence_observer = [](void *, conv_observer *out) {
			out->ops = &ops;
			out->ctx = nullptr;
			return true;
		};
		cfg.prewarm_on = CONV_PREWARM_FIRST_CREATE;
		cfg.prewarm_task_mask = 1ull << 63;
		cfg.rear_cap_m = -1.0f;
		cfg.tick_ms = 10;
		REQUIRE(conv_core_create(&cfg, &core.c) == XRT_SUCCESS);

		FakeSat *sat = add_satellite(core, f, 100);
		conv_core_warm_task(core.c, XRT_CONV_TASK_VIEWS_MONO);
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 2000));
		sat->die(0); // CONV_HOST_EXIT_ORDERLY (idle)
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_EVICTED; }, 2000));
		sat->unlatch();
		REQUIRE(conv_core_v3_rewarm_evicted(core.c, CONV_V3_MODE_SBS, true) == 1u);

		const uint64_t sid = photo_stream(core.c, true);
		REQUIRE(submit(core.c, sid)); // one frame, while WARMING
		REQUIRE(wait_until([&] { return fake_count(f, &conv_fake_provider::creates_refused) >= 1u; }, 3000));
		CHECK(views_state(core) == XRT_CONV_STATE_READY);

		if (describe_moves) { // now the describe catches up
			os_mutex_lock(&f.mtx);
			c->cap.outputs = XRT_CONV_OUT_VIEWS;
			f.generation++;
			os_mutex_unlock(&f.mtx);
		}
		REQUIRE(got_result(core.c, sid, 4000));
		CHECK(fake_count(f, &conv_fake_provider::converts) == 1u);
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("stream: a provider that keeps refusing is asked on a backoff; resuming on the same stream recovers",
          "[conv_lanes][refused]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	f.refuse_creates = UINT32_MAX;
	{
		Core core(false);
		REQUIRE(core.add(f, 100) >= 0);
		const uint64_t sid = photo_stream(core.c, false);
		// A page resubmitting at frame rate for 1.6 s: attempts at about
		// 0, 0.1, 0.3, 0.7 and 1.5 s, never one per frame.
		const uint64_t end = now_ns() + 1600ull * MS;
		while (now_ns() < end) {
			REQUIRE(submit(core.c, sid));
			sleep_ms(5);
		}
		const uint64_t asked = fake_count(f, &conv_fake_provider::creates_refused);
		CHECK(asked >= 2u);
		CHECK(asked <= 6u);
		CHECK(stats(core.c, sid).converted == 0u);

		// The user leaves and converts again: the client kept its stream, so
		// the only sign is that submission resumes. It is asked at once, not
		// when the old series (next step 1.6 s or more) gets there.
		sleep_ms(1050);
		os_mutex_lock(&f.mtx);
		f.refuse_creates = 0;
		os_mutex_unlock(&f.mtx);
		REQUIRE(submit(core.c, sid));
		CHECK(got_result(core.c, sid, 400));
	}
	CHECK(g_live_images.load() == 0);
	conv_fake_fini(&f);
}

TEST_CASE("v3 lift query leaves a cold INSTALLED row to the prewarm policy", "[conv_lanes]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->warm_ms = 5;
	{
		Core core(false);
		add_satellite(core, f, 100);
		REQUIRE(views_state(core) == XRT_CONV_STATE_INSTALLED);
		CHECK(conv_core_v3_rewarm_evicted(core.c, 0, false) == 0u);
		CHECK(views_state(core) == XRT_CONV_STATE_INSTALLED);
	}
	conv_fake_fini(&f);
}

TEST_CASE("satellite: a host failed terminally drives its cold rows FAILED, so v3 reads UNAVAILABLE (#2279)",
          "[conv_lanes]")
{
	// The stock Linux install: sim-conversion is opt-in, its probe declines,
	// the host exits 11 and the supervisor latches FAILED(load). The rows from
	// the describe cache were INSTALLED -- non-terminal -- so before #2279 the
	// v3 lift state stayed ACTIVATING forever and the browser kept offering
	// "Convert to 3D".
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->warm_ms = 5; // cold: INSTALLED until something warms it
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, f, 100);
		CHECK(views_state(core) == XRT_CONV_STATE_INSTALLED);
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_ACTIVATING);

		sat->fail_terminally((int32_t)XRT_CONV_FAIL_LOAD);
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_FAILED; }, 2000));
		{
			conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			CHECK(reg.rows[0].rd.reason == XRT_CONV_FAIL_LOAD);
			CHECK_FALSE(reg.rows[0].rd.retryable);
			CHECK(conv_readiness_next_deadline(&reg.rows[0].rd) == 0u); // no backoff loop
			CHECK(reg.providers[0].host_failed_reason == XRT_CONV_FAIL_LOAD);
		}
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_UNAVAILABLE);
		CHECK(conv_core_v3_state(core.c, 0, false) == CONV_V3_STATE_UNAVAILABLE);
		xrt_conv_wire_task_desc d{};
		REQUIRE(conv_core_get_task_desc(core.c, XRT_CONV_TASK_VIEWS_MONO, &d));
		CHECK(d.state == XRT_CONV_STATE_FAILED); // the reason is app-visible
		CHECK(d.failure_reason == XRT_CONV_FAIL_LOAD);
		CHECK(core.saw_state(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_FAILED));

		// A configuration change (`conv set sim-conversion ENABLE 1`) clears
		// the latch: the row is back to waited-for, v3 ACTIVATING ...
		sat->unlatch();
		conv_core_provider_changed(core.c, "sat");
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) != XRT_CONV_STATE_FAILED; }, 2000));
		{
			conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			CHECK(reg.providers[0].host_failed_reason == 0u);
		}
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) != CONV_V3_STATE_UNAVAILABLE);
		// ... and the warm the next client asks for brings it to READY.
		CHECK(conv_core_warm_task(core.c, XRT_CONV_TASK_VIEWS_MONO) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 3000));
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);

		// Failing again re-latches, from READY too.
		sat->fail_terminally((int32_t)XRT_CONV_FAIL_VERSION);
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_FAILED; }, 2000));
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_UNAVAILABLE);
	}
	conv_fake_fini(&f);
}

TEST_CASE("satellite: a failed host leaves tasks another live provider backs alone (#2279)", "[conv_lanes]")
{
	conv_fake_provider fa, fb;
	conv_fake_init(&fa, "sat-a");
	conv_fake_init(&fb, "inproc-b");
	conv_fake_cap *ca =
	    conv_fake_add_cap(&fa, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	ca->warm_ms = 5;
	conv_fake_cap *cb =
	    conv_fake_add_cap(&fb, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	cb->state = XRT_CONV_STATE_READY;
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, fa, 50);
		REQUIRE(core.add(fb, 100) >= 0);
		sat->fail_terminally((int32_t)XRT_CONV_FAIL_LOAD);
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_FAILED; }, 2000));
		CHECK(row_state(core, 1, 4) == XRT_CONV_STATE_READY);
		CHECK(views_state(core) == XRT_CONV_STATE_READY);
		CHECK(conv_core_v3_state(core.c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);
	}
	conv_fake_fini(&fa);
	conv_fake_fini(&fb);
}

namespace {

//! The row's readiness record, copied out of the running core.
conv_readiness
row_rd(Core &core, uint32_t provider, uint32_t cap_id)
{
	static conv_registry reg; // big; tests run serially
	conv_core_copy_registry(core.c, &reg);
	const int32_t ri = conv_registry_find_row(&reg, provider, cap_id);
	REQUIRE(ri >= 0);
	return reg.rows[ri].rd;
}

uint64_t
row_deadline(Core &core, uint32_t provider, uint32_t cap_id)
{
	const conv_readiness rd = row_rd(core, provider, cap_id);
	return conv_readiness_next_deadline(&rd);
}

} // namespace

TEST_CASE("satellite: a FAILED row follows its host's close for update; the respawn re-warms it", "[conv_lanes]")
{
	// The NeurD install that left the service on open-conversion: Restart
	// Manager closed the host mid-warm, the cut-short warm replied first (a
	// non-retryable failure), then the exit 20 arrived. The row used to stay
	// FAILED with no timer, and selection fell through for good.
	conv_fake_provider f;
	conv_fake_init(&f, "sat");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->warm_ms = 5;
	c->warm_end_state = XRT_CONV_STATE_FAILED; // the warm reply of the closing host
	{
		Core core(false);
		FakeSat *sat = add_satellite(core, f, 100);
		conv_core_warm_task(core.c, XRT_CONV_TASK_VIEWS_MONO);
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_FAILED; }, 2000));
		{
			const conv_readiness rd = row_rd(core, 0, 4);
			REQUIRE_FALSE(rd.retryable);
			REQUIRE(conv_readiness_next_deadline(&rd) == 0u);
		}

		// The updated binary warms fine.
		os_mutex_lock(&f.mtx);
		c->warm_end_state = 0;
		os_mutex_unlock(&f.mtx);

		sat->die(20); // CONV_HOST_EXIT_UPDATE
		REQUIRE(wait_until([&] { return row_state(core, 0, 4) == XRT_CONV_STATE_WARMING; }, 2000));
		CHECK(row_rd(core, 0, 4).reason == CONV_REASON_UPDATING);
		CHECK(row_rd(core, 0, 4).crash_count == 0u);

		sat->revive(); // the installer released the maintenance mutex
		REQUIRE(wait_until([&] { return views_state(core) == XRT_CONV_STATE_READY; }, 2000));
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a FAILED row is retried once its provider reads retryable again", "[conv_lanes]")
{
	// The other half of the same incident: the respawned host probed while
	// NeurD was being installed and read it absent (retryable). A failure
	// recorded as not retryable must not outlive the provider saying so.
	conv_fake_provider f;
	conv_fake_init(&f, "prov-module");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->warm_ms = 5;
	c->warm_end_state = XRT_CONV_STATE_FAILED; // fails, retryable 0
	{
		Core core(false);
		REQUIRE(core.add(f, 50) >= 0);
		conv_core_warm_task(core.c, XRT_CONV_TASK_DEPTH_MONO);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_FAILED; }, 2000));

		// Not retryable, and the provider agrees: no timer, however long.
		sleep_ms(300);
		{
			const conv_readiness rd = row_rd(core, 0, 1);
			CHECK(rd.state == XRT_CONV_STATE_FAILED);
			CHECK_FALSE(rd.retryable);
			CHECK(conv_readiness_next_deadline(&rd) == 0u);
		}

		// The provider now reads its module absent, retryable (the Leia
		// provider's answer while NeurD is not found).
		os_mutex_lock(&f.mtx);
		c->state = XRT_CONV_STATE_ABSENT;
		c->failure_reason = XRT_CONV_FAIL_MODEL;
		c->retryable = 1;
		os_mutex_unlock(&f.mtx);

		REQUIRE(wait_until([&] { return row_deadline(core, 0, 1) != 0u; }, 2000));
		const conv_readiness rd = row_rd(core, 0, 1);
		CHECK(rd.state == XRT_CONV_STATE_FAILED); // still failed until the timer retries it
		CHECK(rd.retryable);
		CHECK(rd.backoff_ns == CONV_BACKOFF_FIRST_NS);
		const uint64_t due = conv_readiness_next_deadline(&rd);
		CHECK(due >= rd.failed_ns + CONV_BACKOFF_FIRST_NS);
		CHECK(due <= rd.failed_ns + CONV_BACKOFF_FIRST_NS + 5 * CONV_NS_PER_S);

		// Armed once: the poll keeps seeing the same answer and changes nothing.
		sleep_ms(300);
		CHECK(row_deadline(core, 0, 1) == due);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a retried row's warm is not failed again by the failure it is retrying", "[conv_lanes]")
{
	// A satellite's cached state moves only when its host reports: right
	// after a retry submits the warm, it still reads the FAILED being
	// retried. The poll took that for the warm's answer, failed the row again
	// and doubled its backoff, then ignored the warm's READY (the row was
	// FAILED): recovery waited for the next timer, up to 10 minutes.
	conv_fake_provider f;
	conv_fake_init(&f, "prov-module");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_FAILED;
	c->failure_reason = XRT_CONV_FAIL_LOAD;
	c->retryable = 1;
	c->warm_ms = 400; // 40 ticks reading the stale FAILED
	c->warm_recovers = true;
	{
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_FAILED; }, 2000));
		REQUIRE(row_deadline(core, 0, 1) != 0u);

		// The retry (`conv warm`: the timer's path without its 15 s).
		uint32_t prev = 0, now = 0;
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_DEPTH_VIDEO, &prev, &now) == XRT_SUCCESS);
		CHECK(now == XRT_CONV_STATE_WARMING);
		sleep_ms(200); // mid-warm: the provider still reads FAILED
		CHECK(row_state(core, 0, 1) == XRT_CONV_STATE_WARMING);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_READY; }, 3000));
		const conv_readiness rd = row_rd(core, 0, 1);
		CHECK(rd.backoff_ns == 0u);
		CHECK(rd.retry_due_ns == 0u);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a first warm queued behind a failed sibling fails over at once (#2834)", "[conv_lanes]")
{
	// The views-mono and depth-video warms are queued on one provider; the
	// first finds the module unusable and the provider reports every
	// capability FAILED. Depth-video's own warm has not run, and it retries
	// nothing: the row follows the provider within a tick, so selection moves
	// on, instead of waiting for that warm to run and fail (or the watchdog,
	// if the warm ahead of it hangs).
	conv_fake_provider f;
	conv_fake_init(&f, "prov-module");
	conv_fake_cap *views =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	conv_fake_cap *depth =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	views->warm_ms = 1500; // the warm ahead, still running when the provider gives up
	depth->warm_ms = 10;
	{
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		uint32_t prev = 0, now = 0;
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_VIEWS_MONO, &prev, &now) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return f.warms == 1u; }, 1000));
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_DEPTH_VIDEO, &prev, &now) == XRT_SUCCESS);
		CHECK(now == XRT_CONV_STATE_WARMING); // its warm queued behind views-mono's

		conv_fake_set_state(&f, 4, XRT_CONV_STATE_FAILED, XRT_CONV_FAIL_LOAD, false);
		conv_fake_set_state(&f, 1, XRT_CONV_STATE_FAILED, XRT_CONV_FAIL_LOAD, false);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_FAILED; }, 500));
		CHECK(f.warms == 1u); // depth-video's own warm has not started
		CHECK(row_state(core, 0, 4) == XRT_CONV_STATE_FAILED);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a retryable network failure prewarms the same provider's next capability", "[conv_lanes]")
{
	// The video model cannot be downloaded (retryable, its backoff armed), and
	// the same provider's photo model serves the task too. Selection falls
	// through to it; it must warm, or a client waiting for READY before its
	// first create waits forever.
	conv_core_config cfg{};
	cfg.alloc.alloc = cpu_alloc;
	cfg.alloc.free = cpu_free;
	cfg.prewarm_on = CONV_PREWARM_INTEREST;
	cfg.prewarm_task_mask = 1ull << XRT_CONV_TASK_VIEWS_MONO;
	cfg.tick_ms = 10;
	conv_fake_provider f;
	conv_fake_init(&f, "prov-open");
	conv_fake_cap *video =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	video->warm_ms = 5;
	video->warm_end_state = XRT_CONV_STATE_FAILED;
	video->warm_end_reason = XRT_CONV_FAIL_NETWORK;
	video->warm_end_retryable = 1;
	conv_fake_cap *photo =
	    conv_fake_add_cap(&f, 2, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	photo->warm_ms = 5;

	conv_core *c = nullptr;
	REQUIRE(conv_core_create(&cfg, &c) == XRT_SUCCESS);
	conv_provider_desc d{};
	d.id = f.id;
	d.probe_order = 200;
	d.enabled = true;
	d.iface = &f.iface;
	d.inst = conv_fake_inst(&f);
	REQUIRE(conv_core_add_provider(c, &d) == 0);
	auto row_of = [&](uint32_t cap) {
		static conv_registry reg; // big; tests run serially
		conv_core_copy_registry(c, &reg);
		const int32_t ri = conv_registry_find_row(&reg, 0, cap);
		REQUIRE(ri >= 0);
		return reg.rows[ri].rd;
	};

	conv_core_hint_interest(c, 7, 0);
	REQUIRE(wait_until([&] { return row_of(2).state == XRT_CONV_STATE_READY; }, 2000));
	const auto failed = row_of(1);
	CHECK(failed.state == XRT_CONV_STATE_FAILED);
	CHECK(failed.reason == XRT_CONV_FAIL_NETWORK);
	CHECK(failed.retry_due_ns != 0); // still on its backoff
	CHECK(conv_core_task_state(c, XRT_CONV_TASK_VIEWS_MONO) == XRT_CONV_STATE_READY);
	CHECK(conv_core_v3_state(c, CONV_V3_MODE_SBS, false) == CONV_V3_STATE_READY);
	sleep_ms(200); // 20 ticks
	CHECK(f.warms == 2u); // once each: no loop, no early retry
	conv_core_destroy(&c);
	conv_fake_fini(&f);
}

TEST_CASE("core: a retry that joins the row's queued first warm keeps its retry mark", "[conv_lanes]")
{
	// As above, then `conv warm` on the failed-over row while its first warm is
	// still queued. The retry joins that warm; the provider's old FAILED must
	// not fail the row again, or the warm's READY lands on a FAILED row and is
	// dropped.
	conv_fake_provider f;
	conv_fake_init(&f, "prov-module");
	conv_fake_cap *views =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	conv_fake_cap *depth =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	views->warm_ms = 1500;
	depth->warm_ms = 10;
	depth->warm_recovers = true;
	{
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		uint32_t prev = 0, now = 0;
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_VIEWS_MONO, &prev, &now) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return f.warms == 1u; }, 1000));
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_DEPTH_VIDEO, &prev, &now) == XRT_SUCCESS);
		conv_fake_set_state(&f, 1, XRT_CONV_STATE_FAILED, XRT_CONV_FAIL_LOAD, false);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_FAILED; }, 500));

		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_DEPTH_VIDEO, &prev, &now) == XRT_SUCCESS);
		CHECK(now == XRT_CONV_STATE_WARMING);
		sleep_ms(200); // 20 ticks, the provider still answering its old FAILED
		CHECK(f.warms == 1u); // its warm is still queued
		CHECK(row_state(core, 0, 1) == XRT_CONV_STATE_WARMING);
		CHECK(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_READY; }, 4000));
		CHECK(f.warms == 2u);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a platform-absent provider's cold rows are re-checked while it reads retryable", "[conv_lanes]")
{
	// NeurD reinstalled under a running service: the respawned host probed
	// mid-install (module not found: describe PLATFORM_ABSENT, every
	// capability ABSENT(MODEL) retryable), then a registry change brought the
	// FAILED rows back to INSTALLED, which drops their retry timer. Selection
	// drops an unusable provider, so nothing warmed them, and only a warm
	// re-checks the platform: the provider stayed off until a service restart.
	struct PlatformGuard
	{
		PlatformGuard(uint32_t st)
		{
			conv_fake_platform_state = st;
		}
		~PlatformGuard()
		{
			conv_fake_platform_state = 0;
		}
	};
	conv_fake_provider f;
	conv_fake_init(&f, "prov-module");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_ABSENT;
	c->failure_reason = XRT_CONV_FAIL_MODEL;
	c->retryable = 1;

	SECTION("platform absent, capability retryable: FAILED + the backoff timer")
	{
		PlatformGuard g(2); // PLATFORM_ABSENT
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		{
			static conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			REQUIRE(reg.providers[0].platform_unusable);
		}
		// The describe found the module absent: ABSENT, lifted by a re-describe.
		REQUIRE(row_state(core, 0, 1) == XRT_CONV_STATE_ABSENT);
		// The registry change (the reinstall's own write): INSTALLED, and the
		// re-describe through the same host still reads the platform absent.
		conv_core_provider_changed(core.c, "prov-module");
		REQUIRE(wait_until([&] { return row_deadline(core, 0, 1) != 0u; }, 2000));
		const conv_readiness rd = row_rd(core, 0, 1);
		CHECK(rd.state == XRT_CONV_STATE_FAILED);
		CHECK(rd.reason == XRT_CONV_FAIL_MODEL);
		CHECK(rd.retryable);
		CHECK(rd.backoff_ns == CONV_BACKOFF_FIRST_NS);
		// Armed once.
		const uint64_t due = row_deadline(core, 0, 1);
		sleep_ms(200);
		CHECK(row_deadline(core, 0, 1) == due);
	}
	SECTION("platform absent, capability not retryable: left alone")
	{
		c->retryable = 0;
		PlatformGuard g(2);
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		conv_core_provider_changed(core.c, "prov-module");
		sleep_ms(300);
		CHECK(row_state(core, 0, 1) == XRT_CONV_STATE_INSTALLED);
		CHECK(row_deadline(core, 0, 1) == 0u);
	}
	SECTION("platform fine: a cold ABSENT row is a model to fetch at warm, never failed")
	{
		PlatformGuard g(0);
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		conv_core_provider_changed(core.c, "prov-module");
		sleep_ms(300);
		CHECK(row_state(core, 0, 1) == XRT_CONV_STATE_INSTALLED);
		CHECK(row_deadline(core, 0, 1) == 0u);
	}
	conv_fake_fini(&f);
}

TEST_CASE("stream: a discontinuity latest-wins skipped rides on the next result acquired", "[conv_lanes]")
{
	// #2054: the result right after a reset may be superseded before the
	// consumer reads it; the flag must not be lost with it.
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *c = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	c->state = XRT_CONV_STATE_READY;
	c->convert_ms = 1;
	{
		Core core(false);
		REQUIRE(core.add(f, 50) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		conv_result r{};
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		// Reset, then two conversions publish before the consumer looks.
		REQUIRE(conv_core_stream_reset(core.c, cr.stream_id) == XRT_SUCCESS);
		const uint64_t before = stats(core.c, cr.stream_id).converted;
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).converted >= before + 1; }, 2000));
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).converted >= before + 2; }, 2000));
		REQUIRE(conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS);
		CHECK(r.discontinuity); // the newest result carries the skipped one's flag
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until(
		    [&] { return conv_core_stream_acquire(core.c, cr.stream_id, true, &r) == XRT_SUCCESS; }, 2000));
		CHECK_FALSE(r.discontinuity); // delivered once
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(f.resets_seen == 1u);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a running core follows a rebound and a removed registration (spec 3.8.1)", "[conv_lanes]")
{
	conv_fake_provider fa, fo;
	conv_fake_init(&fa, "acme-conversion");
	conv_fake_init(&fo, "open-conversion");
	for (conv_fake_provider *f : {&fa, &fo}) {
		conv_fake_cap *c =
		    conv_fake_add_cap(f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
		c->state = XRT_CONV_STATE_READY;
		c->convert_ms = 2;
	}
	{
		Core core(false);
		REQUIRE(core.add(fa, 50) >= 0);
		REQUIRE(core.add(fo, 200) >= 0);
		auto d = stream_desc(XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_OUT_VIEWS, 2);
		xrt_conv_wire_stream_created cr{};
		REQUIRE(conv_core_stream_create(core.c, 1, &d, nullptr, &cr) == XRT_SUCCESS);
		REQUIRE(std::string(stats(core.c, cr.stream_id).provider_id) == "acme-conversion");
		conv_result r{};
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);

		xrt_conv_wire_generation g0{}, g1{};
		conv_core_get_generation(core.c, &g0);

		// The registration is rebound to another binary: the table reports it,
		// readers wake, and the stream that was converting is not disturbed.
		conv_provider_desc nd{};
		nd.id = "acme-conversion";
		nd.probe_order = 50;
		nd.binary_path = "/opt/new/AcmeConversion/acme-conversion.so";
		nd.binary_size = 11;
		nd.binary_mtime = 22;
		CHECK(conv_core_rebind_provider(core.c, &nd));
		CHECK_FALSE(conv_core_rebind_provider(core.c, &nd)); // the same key again
		conv_core_provider_changed(core.c, "acme-conversion");
		conv_core_get_generation(core.c, &g1);
		CHECK(g1.conv_gen > g0.conv_gen);
		{
			static conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			const int32_t pi = conv_registry_find_provider(&reg, "acme-conversion");
			REQUIRE(pi >= 0);
			CHECK(std::string(reg.providers[pi].binary_path) ==
			      "/opt/new/AcmeConversion/acme-conversion.so");
			CHECK(reg.providers[pi].enabled);
		}
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		CHECK_FALSE(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(stats(core.c, cr.stream_id).rebinds == 0u);
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "acme-conversion");
		{
			nd.id = "nobody";
			CHECK_FALSE(conv_core_rebind_provider(core.c, &nd)); // an unknown id changes nothing
		}

		// The registration is removed: no rows, never selected; the live
		// stream moves once to the next provider, flagged discontinuity.
		conv_core_set_provider_enabled(core.c, "acme-conversion", false);
		conv_core_set_provider_registered(core.c, "acme-conversion", false);
		{
			static conv_registry reg;
			conv_core_copy_registry(core.c, &reg);
			const int32_t pi = conv_registry_find_provider(&reg, "acme-conversion");
			REQUIRE(pi >= 0); // the slot stays
			CHECK(reg.providers[pi].unregistered);
			CHECK(conv_registry_find_row(&reg, (uint32_t)pi, 4) < 0);
		}
		REQUIRE(submit(core.c, cr.stream_id));
		REQUIRE(wait_until([&] { return stats(core.c, cr.stream_id).rebinds == 1u; }, 3000));
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "open-conversion");
		REQUIRE(convert_one_frame(core, cr.stream_id, &r));
		CHECK(r.discontinuity);
		conv_core_stream_release(core.c, cr.stream_id, r.ring_slot);
		CHECK(views_state(core) == XRT_CONV_STATE_READY); // the task is still served

		// A new create never picks the removed provider, and a late change
		// notification for it does not bring its rows back.
		conv_core_provider_changed(core.c, "acme-conversion");
		sleep_ms(100);
		xrt_conv_wire_stream_created cr2{};
		REQUIRE(conv_core_stream_create(core.c, 2, &d, nullptr, &cr2) == XRT_SUCCESS);
		CHECK(std::string(stats(core.c, cr2.stream_id).provider_id) == "open-conversion");
		REQUIRE(conv_core_stream_destroy(core.c, cr2.stream_id) == XRT_SUCCESS);

		// Reinstalled: registered, enabled and described again; the next
		// create is its own (a live stream never moves back by itself).
		conv_core_set_provider_registered(core.c, "acme-conversion", true);
		conv_core_set_provider_enabled(core.c, "acme-conversion", true);
		conv_core_provider_changed(core.c, "acme-conversion");
		REQUIRE(wait_until(
		    [&] {
			    static conv_registry reg;
			    conv_core_copy_registry(core.c, &reg);
			    const int32_t pi = conv_registry_find_provider(&reg, "acme-conversion");
			    return pi >= 0 && conv_registry_find_row(&reg, (uint32_t)pi, 4) >= 0;
		    },
		    3000));
		xrt_conv_wire_stream_created cr3{};
		REQUIRE(conv_core_stream_create(core.c, 3, &d, nullptr, &cr3) == XRT_SUCCESS);
		CHECK(std::string(stats(core.c, cr3.stream_id).provider_id) == "acme-conversion");
		CHECK(std::string(stats(core.c, cr.stream_id).provider_id) == "open-conversion");
		REQUIRE(conv_core_stream_destroy(core.c, cr3.stream_id) == XRT_SUCCESS);
		REQUIRE(conv_core_stream_destroy(core.c, cr.stream_id) == XRT_SUCCESS);
	}
	conv_fake_fini(&fa);
	conv_fake_fini(&fo);
}

TEST_CASE("core: a composed VIEWS_MONO reports its failed depth row's reason, and an explicit warm retries it",
          "[conv_lanes][composed]")
{
	// The open converter's shape: depth only, VIEWS_MONO composed from it.
	// With the model store empty and the model host blocked, its depth row is
	// FAILED(NETWORK). Before the fix VIEWS_MONO read ABSENT with no reason
	// (the terminal-reason pick only looked at rows whose own task was
	// VIEWS_MONO), and xrRequestLiftTaskWarmDXR(VIEWS_MONO) retried nothing.
	conv_fake_provider f, m;
	conv_fake_init(&f, "depth-open");
	conv_fake_init(&m, "views-module");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_FAILED;
	c->failure_reason = XRT_CONV_FAIL_NETWORK;
	c->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
	conv_fake_add_cap(&m, 3, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	const bool with_disabled = GENERATE(false, true);
	CAPTURE(with_disabled);
	{
		Core core(true);
		int32_t pf = -1;
		if (with_disabled) {
			// A provider with its own VIEWS_MONO row, ranked FIRST (lower
			// ProbeOrder) but disabled by the user: its "disabled" must not
			// hide the failure a retry can fix.
			REQUIRE(core.add(m, 50) >= 0);
			conv_core_set_provider_enabled(core.c, "views-module", false);
			pf = core.add(f, 100);
		} else {
			pf = core.add(f, 100);
		}
		REQUIRE(pf >= 0);
		REQUIRE(wait_until([&] { return row_state(core, (uint32_t)pf, 1) == XRT_CONV_STATE_FAILED; }, 2000));

		xrt_conv_wire_task_desc d{};
		REQUIRE(conv_core_get_task_desc(core.c, XRT_CONV_TASK_VIEWS_MONO, &d));
		CHECK(d.state == XRT_CONV_STATE_FAILED);
		CHECK(d.failure_reason == XRT_CONV_FAIL_NETWORK);

		// The network is back: an explicit warm of VIEWS_MONO retries the depth row.
		conv_fake_set_state(&f, 1, XRT_CONV_STATE_INSTALLED, 0, false);
		uint32_t prev = 0, now = 0;
		CHECK(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_VIEWS_MONO, &prev, &now) == XRT_SUCCESS);
		CHECK(now != XRT_CONV_STATE_FAILED);
		REQUIRE(wait_until([&] { return row_state(core, (uint32_t)pf, 1) == XRT_CONV_STATE_READY; }, 3000));
		REQUIRE(conv_core_get_task_desc(core.c, XRT_CONV_TASK_VIEWS_MONO, &d));
		CHECK(d.state == XRT_CONV_STATE_READY);
		CHECK((d.desc_flags & XRT_CONV_WIRE_DESC_COMPOSED) != 0u);
	}
	conv_fake_fini(&f);
	conv_fake_fini(&m);
}

TEST_CASE("core: a retryable FAILED depth row speaks for a composed VIEWS_MONO, and an explicit warm retries that row",
          "[conv_lanes][composed]")
{
	// #3036 review: two depth providers, both FAILED. The one ranked first
	// (lower ProbeOrder) failed for good (VERSION, retryable 0); the other
	// failed on the network (retryable 1). The task must report the one a
	// retry can fix, or the app never asks for the warm; and the warm must
	// bring that row to READY, not re-warm the one that cannot recover.
	conv_fake_provider old_p, open_p;
	conv_fake_init(&old_p, "depth-old");
	conv_fake_init(&open_p, "depth-open");
	conv_fake_cap *co =
	    conv_fake_add_cap(&old_p, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	co->state = XRT_CONV_STATE_FAILED;
	co->failure_reason = XRT_CONV_FAIL_VERSION;
	co->retryable = 0;
	co->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
	conv_fake_cap *cn =
	    conv_fake_add_cap(&open_p, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	cn->state = XRT_CONV_STATE_FAILED;
	cn->failure_reason = XRT_CONV_FAIL_NETWORK;
	cn->retryable = 1;
	cn->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
	{
		Core core(true);
		const int32_t po = core.add(old_p, 50);
		const int32_t pn = core.add(open_p, 100);
		REQUIRE(po >= 0);
		REQUIRE(pn >= 0);
		REQUIRE(wait_until(
		    [&] {
			    return row_state(core, (uint32_t)po, 1) == XRT_CONV_STATE_FAILED &&
			           row_state(core, (uint32_t)pn, 1) == XRT_CONV_STATE_FAILED;
		    },
		    2000));

		xrt_conv_wire_task_desc d{};
		REQUIRE(conv_core_get_task_desc(core.c, XRT_CONV_TASK_VIEWS_MONO, &d));
		CHECK(d.state == XRT_CONV_STATE_FAILED);
		CHECK(d.failure_reason == XRT_CONV_FAIL_NETWORK);
		CHECK(d.retryable == 1u);

		// The network is back; the old provider is still the wrong version.
		conv_fake_set_state(&open_p, 1, XRT_CONV_STATE_INSTALLED, 0, false);
		uint32_t prev = 0, now = 0;
		CHECK(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_VIEWS_MONO, &prev, &now) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return row_state(core, (uint32_t)pn, 1) == XRT_CONV_STATE_READY; }, 3000));
		CHECK(row_state(core, (uint32_t)po, 1) == XRT_CONV_STATE_FAILED);
		REQUIRE(conv_core_get_task_desc(core.c, XRT_CONV_TASK_VIEWS_MONO, &d));
		CHECK(d.state == XRT_CONV_STATE_READY);
		CHECK((d.desc_flags & XRT_CONV_WIRE_DESC_COMPOSED) != 0u);
	}
	conv_fake_fini(&old_p);
	conv_fake_fini(&open_p);
}

TEST_CASE("core: an app's warm retries a retryable FAILED row now and only once", "[conv_lanes]")
{
	// The DisplayXR Browser with no model downloaded and the model host
	// blocked: the task reads FAILED(NETWORK), retryable. Once the network is
	// back the user presses Convert again and the browser calls
	// xrRequestLiftTaskWarmDXR. The app's warm used to warm only a selectable
	// row, so it did nothing and the task stayed FAILED until the backoff
	// timer (15 s to 10 min). Spec §4.3: `retryable` says a later warm may
	// succeed.
	conv_fake_provider f;
	conv_fake_init(&f, "prov-open");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_FAILED;
	c->failure_reason = XRT_CONV_FAIL_NETWORK;
	c->retryable = 1;
	c->warm_ms = 300;
	c->warm_recovers = true; // the network is back
	{
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		REQUIRE(wait_until([&] { return row_deadline(core, 0, 1) != 0u; }, 2000));
		REQUIRE(row_state(core, 0, 1) == XRT_CONV_STATE_FAILED);
		REQUIRE(row_rd(core, 0, 1).retryable);
		REQUIRE(f.warms == 0u);

		// (1) The app's warm retries it now, not at the timer.
		REQUIRE(conv_core_warm_task_app(core.c, XRT_CONV_TASK_DEPTH_VIDEO) == XRT_SUCCESS);
		CHECK(row_state(core, 0, 1) != XRT_CONV_STATE_FAILED);

		// (3) Pressed again while the retry runs: no second warm.
		REQUIRE(conv_core_warm_task_app(core.c, XRT_CONV_TASK_DEPTH_VIDEO) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return f.warms == 1u; }, 2000));
		REQUIRE(conv_core_warm_task_app(core.c, XRT_CONV_TASK_DEPTH_VIDEO) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_READY; }, 3000));
		sleep_ms(100);
		CHECK(f.warms == 1u);

		// READY: another app warm is a no-op.
		REQUIRE(conv_core_warm_task_app(core.c, XRT_CONV_TASK_DEPTH_VIDEO) == XRT_SUCCESS);
		sleep_ms(50);
		CHECK(f.warms == 1u);
		const conv_readiness rd = row_rd(core, 0, 1);
		CHECK(rd.backoff_ns == 0u);
		CHECK(rd.retry_due_ns == 0u);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: a composed task's app warm retries the retryable FAILED depth row", "[conv_lanes][composed]")
{
	// The open converter's shape: depth only, VIEWS_MONO composed from it.
	conv_fake_provider f;
	conv_fake_init(&f, "depth-open");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_FAILED;
	c->failure_reason = XRT_CONV_FAIL_NETWORK;
	c->retryable = 1;
	c->cap.depth_kind = XRT_CONV_DEPTH_METRIC;
	c->warm_ms = 20;
	c->warm_recovers = true;
	{
		Core core(true);
		REQUIRE(core.add(f, 100) == 0);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_FAILED; }, 2000));
		REQUIRE(conv_core_warm_task_app(core.c, XRT_CONV_TASK_VIEWS_MONO) == XRT_SUCCESS);
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == XRT_CONV_STATE_READY; }, 3000));
		CHECK(f.warms == 1u);
		CHECK(views_state(core) == XRT_CONV_STATE_READY);
	}
	conv_fake_fini(&f);
}

TEST_CASE("core: an app's warm leaves a non-retryable FAILED or ABSENT row that conv warm still retries",
          "[conv_lanes]")
{
	// (2) Only `retryable` invites an app's retry. (4) The explicit `conv warm`
	// keeps its wider rule: any FAILED or ABSENT row comes back.
	const bool absent = GENERATE(false, true);
	CAPTURE(absent);
	conv_fake_provider f;
	conv_fake_init(&f, "prov-old");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = absent ? XRT_CONV_STATE_ABSENT : XRT_CONV_STATE_FAILED;
	c->failure_reason = absent ? XRT_CONV_FAIL_MODEL : XRT_CONV_FAIL_VERSION;
	c->retryable = 0;
	c->warm_ms = 20;
	{
		Core core(false);
		REQUIRE(core.add(f, 50) == 0);
		const uint32_t terminal = absent ? XRT_CONV_STATE_ABSENT : XRT_CONV_STATE_FAILED;
		REQUIRE(wait_until([&] { return row_state(core, 0, 1) == terminal; }, 2000));

		CHECK(conv_core_warm_task_app(core.c, XRT_CONV_TASK_DEPTH_VIDEO) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		sleep_ms(100);
		CHECK(row_state(core, 0, 1) == terminal);
		CHECK(f.warms == 0u);

		uint32_t prev = 0, now = 0;
		REQUIRE(conv_core_warm_task_explicit(core.c, XRT_CONV_TASK_DEPTH_VIDEO, &prev, &now) == XRT_SUCCESS);
		CHECK(now != terminal);
		REQUIRE(wait_until([&] { return f.warms == 1u; }, 2000));
	}
	conv_fake_fini(&f);
}
