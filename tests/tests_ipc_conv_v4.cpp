// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #2054 (ADR-053 P3): XR_DXR_lift spec 4 on the service side — the
 *         conv_* adapter (server/ipc_server_conv.h) driven with the CPU fake
 *         provider, plus the app-side translation (oxr_conv_map.h).
 *
 * Pinned here:
 *  - the create rules of roadmap §7.4 (FEATURE_UNSUPPORTED / VALIDATION_FAILURE
 *    / LIMIT_REACHED; this family carries VALIDATION_FAILURE as
 *    XRT_ERROR_INPUT_UNSUPPORTED);
 *  - task events: opt-in per connection (a v3-only connection never gets
 *    one), ordered (each previousState is the last delivered state) and
 *    deduplicated (a non-selected provider's transition is not news);
 *  - ProvidersChanged on a simulated install, UNAVAILABLE -> READY without a
 *    restart;
 *  - the depth-kind contract (task depthKinds, the v3 reading, XrLiftDepthInfoDXR).
 *
 * The four v3-observable shifts are tests_lift_v3_shifts.cpp.
 */

#include "ipc_conv_v4_fixture.hpp"

#include "oxr_conv_map.h"

#include <cmath>

// The service's output-flag vocabulary is the app's (one table, two sides).
static_assert(IPC_SERVER_CONV_OUTPUT_AUX_DEPTH == XR_LIFT_OUTPUT_AUX_DEPTH_BIT_DXR, "AUX_DEPTH");
static_assert(IPC_SERVER_CONV_OUTPUT_METRIC == XR_LIFT_OUTPUT_METRIC_BIT_DXR, "METRIC");
static_assert(IPC_SERVER_CONV_OUTPUT_INTRINSICS == XR_LIFT_OUTPUT_INTRINSICS_BIT_DXR, "INTRINSICS");
static_assert(IPC_SERVER_CONV_OUTPUT_TEMPORAL == XR_LIFT_OUTPUT_TEMPORAL_BIT_DXR, "TEMPORAL");
static_assert(IPC_SERVER_CONV_OUTPUT_EXPLICIT_VIEWPOINTS == XR_LIFT_OUTPUT_EXPLICIT_VIEWPOINTS_BIT_DXR, "EXPLICIT");
static_assert(IPC_SERVER_CONV_OUTPUT_CONVERGENCE_HINT == XR_LIFT_OUTPUT_CONVERGENCE_HINT_BIT_DXR, "CONV_HINT");
static_assert(IPC_SERVER_CONV_OUTPUT_CONFIDENCE == XR_LIFT_OUTPUT_CONFIDENCE_BIT_DXR, "CONFIDENCE");
static_assert(IPC_SERVER_CONV_OUTPUT_COMPOSED == XR_LIFT_OUTPUT_COMPOSED_BIT_DXR, "COMPOSED");
static_assert(IPC_SERVER_CONV_IMAGE_KIND_D3D11_NT == XR_LIFT_IMAGE_KIND_D3D11_NT_DXR, "D3D11_NT");
static_assert(IPC_SERVER_CONV_IMAGE_KIND_D3D11_DXGI == XR_LIFT_IMAGE_KIND_D3D11_DXGI_DXR, "D3D11_DXGI");



TEST_CASE("v4 create rules (roadmap 7.4)", "[ipc_conv_v4]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 0);
	v->cap.max_views = 6;
	v->cap.max_streams = 2;
	v->cap.depth_kind = XRT_CONV_DEPTH_AFFINE_DISPARITY; // not metric
	conv_fake_cap *s =
	    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
	(void)s;
	conv_fake_set_state(&f, 4, XRT_CONV_STATE_READY, 0, false);
	{
		Fixture fx;
		uint64_t id = 0;
		// No GPU glue yet: no route, a plain FEATURE_UNSUPPORTED.
		REQUIRE(fx.add(f) >= 0);
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		fx.install_glue();

		// VALIDATION_FAILURE.
		CHECK(fx.create_task(1, XRT_CONV_TASK_SPLATS_VIDEO, &id) == XRT_ERROR_INPUT_UNSUPPORTED); // reserved
		CHECK(fx.create_task(1, XRT_CONV_TASK_INPAINT, &id) == XRT_ERROR_INPUT_UNSUPPORTED);      // reserved
		CHECK(fx.create_task(1, 0, &id) == XRT_ERROR_INPUT_UNSUPPORTED);
		CHECK(fx.create_task(1, 40, &id) == XRT_ERROR_INPUT_UNSUPPORTED);
		CHECK(fx.create_task(1, XRT_CONV_TASK_DISPARITY_STEREO, &id) == XRT_ERROR_INPUT_UNSUPPORTED); // spec 5
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_FROM_DEPTH, &id) == XRT_ERROR_INPUT_UNSUPPORTED); // spec 5
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 7) ==
		      XRT_ERROR_INPUT_UNSUPPORTED); // > maxViews 6
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 9) == XRT_ERROR_INPUT_UNSUPPORTED);
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 1) == XRT_ERROR_INPUT_UNSUPPORTED);
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 0, 0, XRT_DP_LIFT_MODE_DEPTH) ==
		      XRT_ERROR_INPUT_UNSUPPORTED); // mode does not match the task
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 0, 0, 0, XRT_CONV_INPUT_STEREO_PAIR) ==
		      XRT_ERROR_INPUT_UNSUPPORTED); // input kind no candidate offers
		CHECK(
		    fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 0, 0, 0, XRT_CONV_INPUT_MONO, XRT_CONV_MEM_CPU) ==
		    XRT_ERROR_INPUT_UNSUPPORTED); // export kind no candidate offers

		// FEATURE_UNSUPPORTED: no candidate; a job-only task; an unmet
		// requiredOutputs bit on a READY provider.
		CHECK(fx.create_task(1, XRT_CONV_TASK_DEPTH_VIDEO, &id) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		CHECK(fx.create_task(1, XRT_CONV_TASK_SPLATS_MONO, &id) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 0, IPC_SERVER_CONV_OUTPUT_METRIC) ==
		      XRT_ERROR_FEATURE_NOT_SUPPORTED);
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 0, IPC_SERVER_CONV_OUTPUT_CONFIDENCE) ==
		      XRT_ERROR_FEATURE_NOT_SUPPORTED);

		// Accepted: SBS-shaped, 4 views with the matching legacy mode, aux depth required.
		uint64_t a = 0, b = 0, c = 0;
		REQUIRE(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &a, 0, IPC_SERVER_CONV_OUTPUT_AUX_DEPTH) ==
		        XRT_SUCCESS);
		CHECK((a & IPC_SERVER_CONV_STREAM_TAG) != 0u);
		CHECK(ipc_server_conv_owns_stream(fx.sc, a)); // the v3 per-stream calls serve it
		uint64_t core_id = 0;
		uint32_t mode = 0;
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, a, &core_id, &mode));
		CHECK(mode == XRT_DP_LIFT_MODE_SBS); // a weave rect may lift through it
		REQUIRE(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &b, 4, 0, XRT_DP_LIFT_MODE_NVIEW) == XRT_SUCCESS);
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, b, &core_id, &mode));
		CHECK(mode == XRT_DP_LIFT_MODE_NVIEW);

		// LIMIT_REACHED: the task's provider allows 2.
		CHECK(fx.create_task(2, XRT_CONV_TASK_VIEWS_MONO, &c) == XRT_ERROR_CLIENT_LIMIT_REACHED);
		CHECK(ipc_server_conv_lift_stream_destroy(fx.sc, 1, a) == XRT_SUCCESS);
		CHECK(fx.create_task(2, XRT_CONV_TASK_VIEWS_MONO, &c) == XRT_SUCCESS);
	}
	conv_fake_fini(&f);
}

TEST_CASE("v4 create: requiredOutputs refuse only a READY provider; terminal states refuse", "[ipc_conv_v4]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	v->warm_ms = 5000; // stays WARMING for the whole test
	conv_fake_cap *d =
	    conv_fake_add_cap(&f, 2, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	d->state = XRT_CONV_STATE_FAILED;
	d->failure_reason = XRT_CONV_FAIL_MODEL;
	{
		Fixture fx;
		fx.install_glue();
		REQUIRE(fx.add(f) >= 0);
		uint64_t id = 0;
		// Not READY: the declared outputs may be provisional, so no refusal.
		CHECK(fx.task(1, XRT_CONV_TASK_VIEWS_MONO).state != XRT_CONV_STATE_READY);
		CHECK(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id, 0, IPC_SERVER_CONV_OUTPUT_AUX_DEPTH) ==
		      XRT_SUCCESS);
		// FAILED (any reason) is terminal for new creates. The first create
		// above prewarms the default tasks on the control thread; until that
		// warm returns with the provider's FAILED(model) the row reads WARMING
		// and a create is accepted as provisional, so wait for the row first
		// (the race showed on a loaded CI runner).
		REQUIRE(wait_until([&] { return fx.task(1, XRT_CONV_TASK_DEPTH_VIDEO).state == XRT_CONV_STATE_FAILED; },
		                   3000));
		CHECK(fx.create_task(1, XRT_CONV_TASK_DEPTH_VIDEO, &id) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		const xrt_conv_wire_task_desc dd = fx.task(1, XRT_CONV_TASK_DEPTH_VIDEO);
		CHECK(dd.state == XRT_CONV_STATE_FAILED);
		CHECK(dd.failure_reason == XRT_CONV_FAIL_MODEL);
	}
	conv_fake_fini(&f);
}

TEST_CASE("v4 events: opt-in per connection; a v3-only connection never gets one", "[ipc_conv_v4]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	v->warm_ms = 30;
	{
		Fixture fx;
		fx.install_glue();
		REQUIRE(fx.add(f) >= 0);
		// Connection 7 is v3-only (properties, hint): never latched.
		(void)fx.properties();
		ipc_server_conv_hint_interest(fx.sc, 7, 0);
		CHECK_FALSE(ipc_server_conv_v4_latched(fx.sc, 7));
		// Connection 8 makes a spec-4 call.
		const uint32_t base = fx.task(8, XRT_CONV_TASK_VIEWS_MONO).state;
		CHECK(ipc_server_conv_v4_latched(fx.sc, 8));
		CHECK(base == XRT_CONV_STATE_INSTALLED);

		REQUIRE(ipc_server_conv_v4_warm(fx.sc, 8, XRT_CONV_TASK_VIEWS_MONO) == XRT_SUCCESS);
		std::vector<xrt_conv_wire_event> got;
		REQUIRE(wait_until(
		    [&] {
			    auto e = fx.drain(8);
			    got.insert(got.end(), e.begin(), e.end());
			    return !got.empty() && got.back().state == XRT_CONV_STATE_READY;
		    },
		    3000));
		check_chain(got, XRT_CONV_TASK_VIEWS_MONO, base);
		// The v3 connection saw the same transitions and got nothing.
		CHECK(fx.drain(7).empty());
		CHECK_FALSE(ipc_server_conv_v4_latched(fx.sc, 7));
		// Teardown forgets the latch.
		ipc_server_conv_client_gone(fx.sc, 8);
		CHECK_FALSE(ipc_server_conv_v4_latched(fx.sc, 8));
	}
	conv_fake_fini(&f);
}

TEST_CASE("v4 events: ordered and deduplicated on the EFFECTIVE state", "[ipc_conv_v4]")
{
	conv_fake_provider sel, other;
	conv_fake_init(&sel, "selected");
	conv_fake_init(&other, "other");
	conv_fake_cap *a =
	    conv_fake_add_cap(&sel, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	a->warm_ms = 40;
	conv_fake_add_cap(&other, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	{
		Fixture fx;
		fx.install_glue();
		REQUIRE(fx.add(sel, 10) >= 0);    // lower probe order: selected
		REQUIRE(fx.add(other, 200) >= 0); // a fallback behind it
		const uint32_t base = fx.task(5, XRT_CONV_TASK_VIEWS_MONO).state;
		REQUIRE(ipc_server_conv_v4_warm(fx.sc, 5, XRT_CONV_TASK_VIEWS_MONO) == XRT_SUCCESS);
		std::vector<xrt_conv_wire_event> got;
		REQUIRE(wait_until(
		    [&] {
			    auto e = fx.drain(5);
			    got.insert(got.end(), e.begin(), e.end());
			    return fx.task(5, XRT_CONV_TASK_VIEWS_MONO).state == XRT_CONV_STATE_READY && !got.empty() &&
			           got.back().state == XRT_CONV_STATE_READY;
		    },
		    3000));
		check_chain(got, XRT_CONV_TASK_VIEWS_MONO, base);
		for (size_t i = 1; i < got.size(); i++) {
			const bool dup = got[i].kind == got[i - 1].kind && got[i].task == got[i - 1].task &&
			                 got[i].state == got[i - 1].state &&
			                 got[i].previous_state == got[i - 1].previous_state;
			CHECK_FALSE(dup);
		}

		// The non-selected provider changes state: its row moves, the task's
		// effective state does not, so the app hears nothing.
		conv_fake_set_state(&other, 4, XRT_CONV_STATE_FAILED, XRT_CONV_FAIL_LOAD, true);
		sleep_ms(300); // several control ticks: the provider-state poll picks it up
		for (const auto &e : fx.drain(5)) {
			CHECK_FALSE(e.kind == XRT_CONV_WIRE_EVENT_TASK_STATE_CHANGED);
		}
		CHECK(fx.task(5, XRT_CONV_TASK_VIEWS_MONO).state == XRT_CONV_STATE_READY);
	}
	conv_fake_fini(&sel);
	conv_fake_fini(&other);
}

TEST_CASE("v4 events: ProvidersChanged on an install, UNAVAILABLE -> READY without a restart", "[ipc_conv_v4]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v =
	    conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	v->state = XRT_CONV_STATE_ABSENT; // its model is not installed yet
	v->warm_ms = 30;
	{
		Fixture fx(CONV_PREWARM_INTEREST);
		fx.install_glue();
		REQUIRE(fx.add(f) >= 0);
		REQUIRE(conv_core_discovery_settled(fx.core));
		CHECK(fx.task(3, XRT_CONV_TASK_VIEWS_MONO).state == XRT_CONV_STATE_ABSENT);
		CHECK(fx.properties().state == XRT_DP_LIFT_STATE_UNAVAILABLE);
		uint64_t id = 0;
		CHECK(fx.create_task(3, XRT_CONV_TASK_VIEWS_MONO, &id) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
		CHECK(fx.drain(3).empty());

		// The installer lands the model; the registry watch says provider_changed.
		conv_fake_set_state(&f, 4, XRT_CONV_STATE_INSTALLED, 0, true);
		conv_core_provider_changed(fx.core, "fake");
		std::vector<xrt_conv_wire_event> got;
		REQUIRE(wait_until(
		    [&] {
			    auto e = fx.drain(3);
			    got.insert(got.end(), e.begin(), e.end());
			    for (const auto &x : got) {
				    if (x.kind == XRT_CONV_WIRE_EVENT_PROVIDERS_CHANGED) {
					    return true;
				    }
			    }
			    return false;
		    },
		    3000));
		// The app re-enumerates, warms, and gets READY: no restart anywhere.
		CHECK(fx.task(3, XRT_CONV_TASK_VIEWS_MONO).state != XRT_CONV_STATE_ABSENT);
		REQUIRE(ipc_server_conv_v4_warm(fx.sc, 3, XRT_CONV_TASK_VIEWS_MONO) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] {
			    auto e = fx.drain(3);
			    got.insert(got.end(), e.begin(), e.end());
			    return fx.task(3, XRT_CONV_TASK_VIEWS_MONO).state == XRT_CONV_STATE_READY;
		    },
		    3000));
		check_chain(got, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_STATE_ABSENT);
		bool saw_ready = false;
		REQUIRE(wait_until(
		    [&] {
			    auto e = fx.drain(3);
			    got.insert(got.end(), e.begin(), e.end());
			    for (const auto &x : got) {
				    saw_ready = saw_ready || (x.kind == XRT_CONV_WIRE_EVENT_TASK_STATE_CHANGED &&
				                              x.state == XRT_CONV_STATE_READY);
			    }
			    return saw_ready;
		    },
		    1000));
		CHECK(fx.properties().state == XRT_DP_LIFT_STATE_READY);
		CHECK(fx.create_task(3, XRT_CONV_TASK_VIEWS_MONO, &id) == XRT_SUCCESS);
	}
	conv_fake_fini(&f);
}

TEST_CASE("v4 stream: served by the v3 per-stream calls; reset marks a discontinuity", "[ipc_conv_v4]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
	                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, XRT_CONV_CAP_TEMPORAL);
	v->convert_ms = 1;
	conv_fake_set_state(&f, 4, XRT_CONV_STATE_READY, 0, false);
	{
		Fixture fx;
		fx.install_glue();
		REQUIRE(fx.add(f) >= 0);
		uint64_t id = 0;
		REQUIRE(fx.create_task(4, XRT_CONV_TASK_VIEWS_MONO, &id, 4, IPC_SERVER_CONV_OUTPUT_AUX_DEPTH) ==
		        XRT_SUCCESS);
		bool ready = false, disc = false;
		ipc_lift_result r3{};
		xrt_conv_wire_result r4{};
		REQUIRE(wait_until(
		    [&] {
			    fx.submit(4, id);
			    return ipc_server_conv_v4_acquire(fx.sc, 4, id, &ready, &disc, &r3, &r4) == XRT_SUCCESS &&
			           ready;
		    },
		    3000));
		CHECK(r3.view_count == 4u);
		CHECK(r4.views_info.view_count == 4u);
		CHECK((r4.written & XRT_CONV_OUT_DEPTH) != 0u);
		CHECK(r4.depth_info.kind == XRT_CONV_DEPTH_METRIC);
		CHECK(r4.frame_id == r3.frame_id);

		// Let the frames in flight land first: the acquire is latest-wins, so
		// the next result to read must be the one after the reset.
		REQUIRE(wait_until(
		    [&] {
			    ready = true;
			    while (ready) {
				    REQUIRE(ipc_server_conv_v4_acquire(fx.sc, 4, id, &ready, &disc, &r3, &r4) ==
				            XRT_SUCCESS);
			    }
			    sleep_ms(30);
			    REQUIRE(ipc_server_conv_v4_acquire(fx.sc, 4, id, &ready, &disc, &r3, &r4) == XRT_SUCCESS);
			    return !ready;
		    },
		    3000));
		REQUIRE(ipc_server_conv_v4_stream_reset(fx.sc, 4, id) == XRT_SUCCESS);
		CHECK(ipc_server_conv_v4_stream_reset(fx.sc, 5, id) ==
		      XRT_ERROR_OUTPUT_REQUEST_FAILURE); // not its stream
		REQUIRE(fx.submit(4, id) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] {
			    return ipc_server_conv_v4_acquire(fx.sc, 4, id, &ready, &disc, &r3, &r4) == XRT_SUCCESS &&
			           ready;
		    },
		    3000));
		CHECK(disc); // the first result after the reset says so
		REQUIRE(fx.submit(4, id) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] {
			    return ipc_server_conv_v4_acquire(fx.sc, 4, id, &ready, &disc, &r3, &r4) == XRT_SUCCESS &&
			           ready;
		    },
		    3000));
		CHECK_FALSE(disc); // per frame, not sticky
		os_mutex_lock(&f.mtx);
		CHECK(f.resets_seen >= 1u);
		os_mutex_unlock(&f.mtx);
	}
	conv_fake_fini(&f);
}

TEST_CASE("depth-kind contract: task depthKinds, the v3 reading, XrLiftDepthInfoDXR", "[ipc_conv_v4]")
{
	// Every kind the ABI defines maps to exactly one app bit and one v3 reading.
	struct Row
	{
		uint32_t kind;
		XrLiftDepthSemanticsDXR units;
		XrLiftDepthEncodingDXR enc;
		bool metric;
	};
	const Row rows[] = {
	    {XRT_CONV_DEPTH_METRIC, XR_LIFT_DEPTH_SEMANTICS_METRIC_DXR, XR_LIFT_DEPTH_ENCODING_LINEAR_DXR, true},
	    {XRT_CONV_DEPTH_METRIC_INVERSE, XR_LIFT_DEPTH_SEMANTICS_METRIC_DXR, XR_LIFT_DEPTH_ENCODING_INVERSE_DXR,
	     true},
	    {XRT_CONV_DEPTH_AFFINE_INVERSE, XR_LIFT_DEPTH_SEMANTICS_RELATIVE_DXR, XR_LIFT_DEPTH_ENCODING_INVERSE_DXR,
	     false},
	    {XRT_CONV_DEPTH_AFFINE_DISPARITY, XR_LIFT_DEPTH_SEMANTICS_RELATIVE_DXR, XR_LIFT_DEPTH_ENCODING_INVERSE_DXR,
	     false},
	    {XRT_CONV_DEPTH_AFFINE, XR_LIFT_DEPTH_SEMANTICS_RELATIVE_DXR, XR_LIFT_DEPTH_ENCODING_LINEAR_DXR, false},
	};
	for (const Row &row : rows) {
		xrt_conv_wire_task_desc d{};
		d.task = XRT_CONV_TASK_VIEWS_MONO;
		d.outputs = XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH;
		d.depth_kind = row.kind;
		d.lanes = XRT_CONV_LANE_STREAM;
		XrLiftTaskPropertiesDXR p{XR_TYPE_LIFT_TASK_PROPERTIES_DXR};
		oxr_conv_task_properties_from_wire(&d, 0, 0, &p);
		CHECK(p.depthKinds == (1ull << row.kind));
		CHECK(((p.outputs & XR_LIFT_OUTPUT_METRIC_BIT_DXR) != 0) == row.metric);
		CHECK((p.outputs & XR_LIFT_OUTPUT_AUX_DEPTH_BIT_DXR) != 0); // auxDepthSupported stays true
		XrLiftDepthSemanticsDXR u{};
		XrLiftDepthEncodingDXR e{};
		REQUIRE(oxr_conv_depth_kind_to_v3(row.kind, &u, &e));
		CHECK(u == row.units);
		CHECK(e == row.enc);
	}
	// PIXEL_DISPARITY never reaches a v3 aux result.
	XrLiftDepthSemanticsDXR u{};
	XrLiftDepthEncodingDXR e{};
	CHECK_FALSE(oxr_conv_depth_kind_to_v3(XRT_CONV_DEPTH_STEREO_DISPARITY_PX, &u, &e));

	// Units are never invented: affine depth without intrinsics reads UNKNOWN,
	// with no focal length, whatever source the provider claimed.
	xrt_conv_wire_depth_info w{};
	w.kind = XRT_CONV_DEPTH_AFFINE_DISPARITY;
	w.intrinsics_source = XRT_CONV_INTRINSICS_ASSUMED;
	w.value_scale = 0.0f; // read as 1
	w.invalid_sample = std::nanf("");
	w.temporal = 1;
	XrLiftDepthInfoDXR o{XR_TYPE_LIFT_DEPTH_INFO_DXR};
	oxr_conv_depth_info_from_wire(&w, true, &o);
	CHECK(o.kind == XR_LIFT_DEPTH_KIND_AFFINE_DISPARITY_DXR);
	CHECK(o.rawScale == 1.0f);
	CHECK(o.invalidValueValid == XR_FALSE);
	CHECK(o.intrinsicsSource == XR_LIFT_INTRINSICS_SOURCE_UNKNOWN_DXR);
	CHECK(o.focalLengthPx.x == 0.0f);
	CHECK(o.nearZ == 0.0f);
	CHECK(o.farZ == 0.0f);
	CHECK(o.temporallyConsistent == XR_TRUE);
	CHECK(o.discontinuity == XR_TRUE);
	CHECK(o.type == XR_TYPE_LIFT_DEPTH_INFO_DXR);
	// Metric depth with real intrinsics keeps them and their source.
	w.kind = XRT_CONV_DEPTH_METRIC;
	w.intrinsics_source = XRT_CONV_INTRINSICS_ESTIMATED;
	w.fx = 500.0f;
	w.fy = 501.0f;
	w.cx = 320.0f;
	w.cy = 240.0f;
	w.invalid_sample = -1.0f;
	w.near_value = 0.5f;
	w.far_value = 20.0f;
	oxr_conv_depth_info_from_wire(&w, false, &o);
	CHECK(o.kind == XR_LIFT_DEPTH_KIND_METRIC_DEPTH_DXR);
	CHECK(o.intrinsicsSource == XR_LIFT_INTRINSICS_SOURCE_ESTIMATED_DXR);
	CHECK(o.focalLengthPx.y == 501.0f);
	CHECK(o.convention == XR_LIFT_COORDINATE_SYSTEM_OPENCV_RDF_DXR);
	CHECK(o.invalidValueValid == XR_TRUE);
	CHECK(o.invalidValue == -1.0f);
	CHECK(o.nearZ == 0.5f);
	CHECK(o.farZ == 20.0f);
	CHECK(o.discontinuity == XR_FALSE);
}

TEST_CASE("depth decoding per kind: convergence and relief follow the normative table", "[ipc_conv_v4]")
{
	// XR_DXR_lift.h, XrLiftDepthInfoDXR: every value field is DECODED v; the
	// depth reading d is v or 1 / v, the inverse-depth coordinate q is 1 / v
	// or v, per kind. The relief is affine in q; spec 3's convergenceDepth is
	// d of the convergence value.
	struct Row
	{
		uint32_t kind;
		bool inverse;
	};
	const Row rows[] = {
	    {XRT_CONV_DEPTH_METRIC, false},        {XRT_CONV_DEPTH_METRIC_INVERSE, true},
	    {XRT_CONV_DEPTH_AFFINE_INVERSE, true}, {XRT_CONV_DEPTH_AFFINE_DISPARITY, true},
	    {XRT_CONV_DEPTH_AFFINE, false},
	};
	for (const Row &row : rows) {
		CAPTURE(row.kind);
		const float vc = 1.25f; // decoded value on the screen plane (inside the fake's 1..2 ramp)
		conv_fake_provider f;
		conv_fake_init(&f, "fake");
		conv_fake_cap *v = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
		                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 0);
		v->cap.depth_kind = row.kind;
		v->convert_ms = 1;
		v->convergence_value = vc;
		v->relief_scale = 0.08f;
		v->relief_offset = -0.03f;
		v->near_value = 0.5f; // depth readings, whatever the kind
		v->far_value = 20.0f;
		conv_fake_set_state(&f, 4, XRT_CONV_STATE_READY, 0, false);
		{
			Fixture fx;
			fx.install_glue();
			REQUIRE(fx.add(f) >= 0);

			// Spec 3: convergenceDepth is the depth reading.
			uint64_t id3 = 0;
			REQUIRE(ipc_server_conv_lift_stream_create(fx.sc, 1, XRT_DP_LIFT_MODE_SBS, 0, 1.0f,
			                                           XRT_DP_LIFT_AUX_DEPTH, 0, &id3) == XRT_SUCCESS);
			bool ready = false;
			ipc_lift_result r{};
			REQUIRE(wait_until(
			    [&] {
				    fx.submit(1, id3);
				    return ipc_server_conv_lift_acquire(fx.sc, 1, id3, &ready, &r) == XRT_SUCCESS &&
				           ready;
			    },
			    3000));
			REQUIRE(r.depth.valid == 1u);
			CHECK(r.depth.convergence_depth == Catch::Approx(row.inverse ? 1.0f / vc : vc));
			CHECK(r.depth.encoding ==
			      (row.inverse ? XRT_DP_LIFT_DEPTH_ENCODING_INVERSE : XRT_DP_LIFT_DEPTH_ENCODING_LINEAR));
			// near / far are depth readings on both sides: never inverted, near < far.
			CHECK(r.depth.near_depth == Catch::Approx(0.5f));
			CHECK(r.depth.far_depth == Catch::Approx(20.0f));

			// Spec 4: the decoded value as reported; the relief in q.
			uint64_t id4 = 0;
			REQUIRE(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id4, 2,
			                       IPC_SERVER_CONV_OUTPUT_AUX_DEPTH) == XRT_SUCCESS);
			bool disc = false;
			ipc_lift_result r3{};
			xrt_conv_wire_result r4{};
			REQUIRE(wait_until(
			    [&] {
				    fx.submit(1, id4);
				    return ipc_server_conv_v4_acquire(fx.sc, 1, id4, &ready, &disc, &r3, &r4) ==
				               XRT_SUCCESS &&
				           ready;
			    },
			    3000));
			XrLiftDepthInfoDXR di{XR_TYPE_LIFT_DEPTH_INFO_DXR};
			oxr_conv_depth_info_from_wire(&r4.depth_info, false, &di);
			CHECK((uint32_t)di.kind == row.kind);
			CHECK(di.convergenceValid == XR_TRUE);
			CHECK(di.convergenceValue == Catch::Approx(vc)); // decoded, never inverted
			CHECK(di.nearZ == Catch::Approx(0.5f));
			CHECK(di.farZ == Catch::Approx(20.0f));
			CHECK(di.nearZ < di.farZ); // finite far plane, the same order for every kind
			// The convergence plane's depth reading lies between them.
			float dc = 0.0f;
			REQUIRE(oxr_conv_depth_reading(row.kind, di.convergenceValue, &dc));
			CHECK(dc == Catch::Approx(r.depth.convergence_depth));
			XrLiftViewsInfoDXR vi{XR_TYPE_LIFT_VIEWS_INFO_DXR};
			oxr_conv_views_info_from_wire(&r4.views_info, r4.views_width, r4.views_height, &r4.depth_info,
			                              &vi);
			CHECK(vi.reliefValid == XR_TRUE);
			CHECK(vi.reliefScale == Catch::Approx(0.08f));
			CHECK(vi.reliefOffset == Catch::Approx(-0.03f));

			// A texel decoding to v: its depth reading, its q, its display z.
			const float sample_v = 1.6f;
			float d = 0.0f, q = 0.0f;
			REQUIRE(oxr_conv_depth_reading(row.kind, sample_v, &d));
			REQUIRE(oxr_conv_inverse_coord(row.kind, sample_v, &q));
			CHECK(d == Catch::Approx(row.inverse ? 1.0f / sample_v : sample_v));
			CHECK(q == Catch::Approx(1.0f / d));
			const float z = vi.reliefScale * q + vi.reliefOffset;
			CHECK(z == Catch::Approx(0.08f * (row.inverse ? sample_v : 1.0f / sample_v) - 0.03f));
			// The convergence plane's own q: nearer content (larger q) is in front of it.
			float qc = 0.0f;
			REQUIRE(oxr_conv_inverse_coord(row.kind, di.convergenceValue, &qc));
			CHECK((q > qc) == (row.inverse ? sample_v > vc : sample_v < vc));
			CHECK_FALSE(oxr_conv_inverse_coord(row.kind, 0.0f, &q)); // no data never decodes
		}
		conv_fake_fini(&f);
	}
}

TEST_CASE("GAUSSIANS facade: blob formats map one to one; spec 3 never sees SPZ", "[ipc_conv_v4]")
{
	// An SPZ-only provider is not offered to spec 3 at all.
	{
		conv_fake_provider f;
		conv_fake_init(&f, "spz-only");
		conv_fake_cap *s =
		    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
		s->cap.splat_formats = 1u << XRT_CONV_BLOB_SPZ;
		conv_fake_set_state(&f, 6, XRT_CONV_STATE_READY, 0, false);
		{
			Fixture fx;
			fx.install_glue(/*cpu*/ true);
			REQUIRE(fx.add(f) >= 0);
			CHECK((fx.properties().modes & XRT_DP_LIFT_MODE_GAUSSIANS) == 0u);
			CHECK_FALSE(ipc_server_conv_routes_create(fx.sc, XRT_DP_LIFT_MODE_GAUSSIANS, XRT_CONV_CONTENT_PHOTO));
		}
		conv_fake_fini(&f);
	}
	// PLY stays PLY, SOG stays SOG; an undeclared SPZ blob is dropped, never
	// relabelled.
	const uint32_t formats[] = {XRT_CONV_BLOB_PLY_3DGS, XRT_CONV_BLOB_SOG, XRT_CONV_BLOB_SPZ};
	for (uint32_t fmt : formats) {
		CAPTURE(fmt);
		conv_fake_provider f;
		conv_fake_init(&f, "splats");
		conv_fake_cap *s =
		    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
		s->cap.splat_formats = 0; // undeclared: the blob says
		s->job_ms = 5;
		s->job_bytes = 1024;
		s->job_blob_format = fmt;
		conv_fake_set_state(&f, 6, XRT_CONV_STATE_READY, 0, false);
		{
			Fixture fx;
			fx.install_glue(/*cpu*/ true);
			REQUIRE(fx.add(f) >= 0);
			uint64_t id = 0;
			REQUIRE(ipc_server_conv_lift_stream_create(fx.sc, 1, XRT_DP_LIFT_MODE_GAUSSIANS,
			                                           XRT_CONV_CONTENT_PHOTO, 1.0f, 0, 0, &id) == XRT_SUCCESS);
			REQUIRE(fx.submit(1, id) == XRT_SUCCESS);
			bool ready = false;
			xrt_lift_blob_info info{};
			uint8_t *bytes = nullptr;
			const bool got = wait_until(
			    [&] {
				    return ipc_server_conv_lift_acquire_blob(fx.sc, 1, id, 1u << 20, &ready, &info, &bytes) ==
				               XRT_SUCCESS &&
				           ready;
			    },
			    fmt == XRT_CONV_BLOB_SPZ ? 600 : 3000);
			if (fmt == XRT_CONV_BLOB_SPZ) {
				CHECK_FALSE(got);
			} else {
				REQUIRE(got);
				CHECK(info.format == (fmt == XRT_CONV_BLOB_SOG ? XRT_DP_LIFT_BLOB_SOG : XRT_DP_LIFT_BLOB_PLY_3DGS));
			}
			std::free(bytes);
		}
		conv_fake_fini(&f);
	}
}

TEST_CASE("viewCount 0 follows the weave: resized behind the same handle", "[ipc_conv_v4]")
{
	conv_fake_provider f;
	conv_fake_init(&f, "fake");
	conv_fake_cap *v = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_VIEWS, 0);
	v->cap.max_views = 6;
	v->convert_ms = 1;
	conv_fake_set_state(&f, 4, XRT_CONV_STATE_READY, 0, false);
	{
		Fixture fx;
		fx.install_glue();
		REQUIRE(fx.add(f) >= 0);
		uint64_t follow = 0, fixed = 0;
		REQUIRE(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &follow, 0) == XRT_SUCCESS);
		REQUIRE(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &fixed, 2) == XRT_SUCCESS);
		uint64_t core_a = 0, core_b = 0;
		uint32_t mode = 0;
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, follow, &core_a, &mode));
		CHECK(mode == XRT_DP_LIFT_MODE_SBS); // a plain stream starts at 2

		auto views_of = [&](uint64_t id) {
			bool ready = false, disc = false;
			ipc_lift_result r3{};
			xrt_conv_wire_result r4{};
			uint32_t n = 0;
			REQUIRE(wait_until(
			    [&] {
				    fx.submit(1, id);
				    if (ipc_server_conv_v4_acquire(fx.sc, 1, id, &ready, &disc, &r3, &r4) == XRT_SUCCESS &&
				        ready) {
					    n = r3.view_count;
				    }
				    return ready;
			    },
			    3000));
			return n;
		};
		CHECK(views_of(follow) == 2u);

		// A 2 -> 4 mode switch: same handle, a resized stream behind it.
		ipc_server_conv_v4_match_weave(fx.sc, 1, follow, 4);
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, follow, &core_b, &mode));
		CHECK(mode == XRT_DP_LIFT_MODE_NVIEW);
		CHECK(core_b != core_a);
		CHECK(views_of(follow) == 4u);
		CHECK(ipc_server_conv_owns_stream(fx.sc, follow));

		// Out of the task's range, another connection, or a fixed stream: ignored.
		ipc_server_conv_v4_match_weave(fx.sc, 1, follow, 7);
		ipc_server_conv_v4_match_weave(fx.sc, 2, follow, 2);
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, follow, &core_a, &mode));
		CHECK(core_a == core_b);
		ipc_server_conv_v4_match_weave(fx.sc, 1, fixed, 4);
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, fixed, &core_a, &mode));
		CHECK(mode == XRT_DP_LIFT_MODE_SBS);
		CHECK(views_of(fixed) == 2u);

		// Back to 2 (a 4 -> 2 switch).
		ipc_server_conv_v4_match_weave(fx.sc, 1, follow, 2);
		REQUIRE(ipc_server_conv_resolve_stream(fx.sc, 1, follow, &core_a, &mode));
		CHECK(mode == XRT_DP_LIFT_MODE_SBS);
		CHECK(views_of(follow) == 2u);
	}
	conv_fake_fini(&f);
}

/*
 * A live lift stream (Convert to 3D) warms the photo -> splats capability in
 * the background, so the Explore that follows finds the model loaded (on the
 * win box: Explore 20 s cold -> ~2.8 s). DXR_CONV_PREWARM_SPLATS=0 turns it off.
 */
//! Portable: set (or, with NULL / "", clear) an environment variable.
static void
prewarm_set_env(const char *name, const char *value)
{
#ifdef _WIN32
	(void)_putenv_s(name, value != nullptr ? value : "");
#else
	if (value != nullptr && value[0] != ' ') {
		(void)setenv(name, value, 1);
	} else {
		(void)unsetenv(name);
	}
#endif
}

static uint32_t
fake_cap_state(conv_fake_provider &f, uint32_t cap_id)
{
	os_mutex_lock(&f.mtx);
	uint32_t s = 0;
	for (uint32_t i = 0; i < f.cap_count; i++) {
		if (f.caps[i].cap.cap_id == cap_id) {
			s = f.caps[i].state;
		}
	}
	os_mutex_unlock(&f.mtx);
	return s;
}

TEST_CASE("a live lift stream warms the splats capability", "[ipc_conv_v4]")
{
	for (const bool off : {false, true}) {
		CAPTURE(off);
		prewarm_set_env("DXR_CONV_PREWARM_SPLATS", off ? "0" : nullptr);
		conv_fake_provider f;
		conv_fake_init(&f, "fake");
		conv_fake_cap *v = conv_fake_add_cap(&f, 4, XRT_CONV_TASK_VIEWS_MONO, XRT_CONV_LANE_STREAM,
		                                     XRT_CONV_OUT_VIEWS | XRT_CONV_OUT_DEPTH, 0);
		v->cap.max_views = 2;
		conv_fake_cap *s =
		    conv_fake_add_cap(&f, 6, XRT_CONV_TASK_SPLATS_MONO, XRT_CONV_LANE_JOB, XRT_CONV_OUT_SPLAT_BLOB, 0);
		(void)s;
		conv_fake_set_state(&f, 4, XRT_CONV_STATE_READY, 0, false);
		conv_fake_set_state(&f, 6, XRT_CONV_STATE_INSTALLED, 0, false);
		{
			Fixture fx;
			REQUIRE(fx.add(f) >= 0);
			fx.install_glue();
			REQUIRE(fake_cap_state(f, 6) == XRT_CONV_STATE_INSTALLED);
			uint64_t id = 0;
			REQUIRE(fx.create_task(1, XRT_CONV_TASK_VIEWS_MONO, &id) == XRT_SUCCESS);
			if (!off) {
				CHECK(wait_until([&] { return fake_cap_state(f, 6) == XRT_CONV_STATE_READY; }, 5000));
			} else {
				os_nanosleep(300ll * 1000 * 1000);
				CHECK(fake_cap_state(f, 6) == XRT_CONV_STATE_INSTALLED);
			}
		}
		conv_fake_fini(&f);
	}
	prewarm_set_env("DXR_CONV_PREWARM_SPLATS", nullptr);
}

TEST_CASE("v4 conv_request_warm retries a task that reads FAILED and retryable", "[ipc_conv_v4]")
{
	// xrRequestLiftTaskWarmDXR's route (conv_request_warm). With the model
	// host blocked the task reads FAILED(NETWORK), retryable; once it is back,
	// the app's warm must retry now, not leave the task FAILED until the
	// runtime's own backoff timer.
	conv_fake_provider f;
	conv_fake_init(&f, "open");
	conv_fake_cap *c =
	    conv_fake_add_cap(&f, 1, XRT_CONV_TASK_DEPTH_VIDEO, XRT_CONV_LANE_STREAM, XRT_CONV_OUT_DEPTH, 0);
	c->state = XRT_CONV_STATE_FAILED;
	c->failure_reason = XRT_CONV_FAIL_NETWORK;
	c->retryable = 1;
	c->warm_ms = 20;
	c->warm_recovers = true;
	{
		Fixture fx;
		REQUIRE(fx.add(f) >= 0);
		REQUIRE(wait_until([&] { return fx.task(7, XRT_CONV_TASK_DEPTH_VIDEO).state == XRT_CONV_STATE_FAILED; },
		                   2000));
		CHECK(fx.task(7, XRT_CONV_TASK_DEPTH_VIDEO).retryable == 1u);
		REQUIRE(ipc_server_conv_v4_warm(fx.sc, 7, XRT_CONV_TASK_DEPTH_VIDEO) == XRT_SUCCESS);
		CHECK(wait_until([&] { return fx.task(7, XRT_CONV_TASK_DEPTH_VIDEO).state == XRT_CONV_STATE_READY; },
		                 3000));
		CHECK(f.warms == 1u);
	}
	conv_fake_fini(&f);
}
