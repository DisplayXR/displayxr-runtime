// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043 Amendment 4) END TO END through the
 *         service's REAL camera manager (ipc_server_stereo_camera.c, its IPC
 *         handlers called directly) with the UVC source on its fake backend —
 *         no Media Foundation, no device, no service process, so it runs on
 *         every CI host:
 *
 *  - enumerate: one camera, source UVC, no CALIBRATED, nominal baseline/HFOV
 *    reported only because the config gives them;
 *  - calibration: RAW refused (a nominal model is no device calibration),
 *    RECTIFIED = the nominal pinhole (pass-through, no zoom);
 *  - a RECTIFIED NV12 stream starts through the consent path (stored Allow),
 *    frames arrive in the read-only ring, the online refinement APPLIES a
 *    correction for the fake's 2.4 px vertical misalignment, the calibration
 *    generation moves, and the delivered frames' rows align (<= 0.3 px);
 *  - RAW streams are delivered RAW-flagged with the misalignment intact.
 *
 * And (#1961) re-enumeration over a fake display plug-in whose camera list the
 * test edits: unchanged cameras keep index + id + persistentId, a new one is
 * appended, a vanished one turns UNAVAILABLE in place (its streams end with
 * SOURCE_LOST, start is BUSY) and comes back with its id, every change queues
 * one CAMERAS_CHANGED to a connection that enumerated, and the client-path
 * rescan is throttled.
 */

#include "catch_amalgamated.hpp"

#include "tests_stereo_camera_manager_glue.h"

#include "server/ipc_server_stereo_camera.h" // the in-process consumer API

#include "os/os_time.h"
#include "util/u_app_share_fake.h"
#include "util/u_camera_consent.h"
#include "util/u_stereo_camera.h"
#include "xrt/xrt_instance.h"
#ifdef XRT_HAVE_STEREO_CAMERA_VK_REMAP
#include "vk_stereo_remap/vk_stereo_remap.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace {

double
median(std::vector<double> v)
{
	if (v.empty()) {
		return 0.0;
	}
	std::sort(v.begin(), v.end());
	return v[v.size() / 2];
}

//! Signed median dy (right - left) over a block grid of an NV12/GRAY8 SBS luma plane.
double
row_offset(const uint8_t *y, uint32_t pitch, uint32_t ew, uint32_t eh, size_t *out_blocks)
{
	std::vector<double> dy;
	for (uint32_t by = 40; by + 32 + 40 < eh; by += 48) {
		for (uint32_t bx = 56; bx + 32 + 8 < ew; bx += 48) {
			float fx = 0.0f, fy = 0.0f;
			if (u_stereo_camera_estimate_offset(y, pitch, ew, eh, bx, by, 32, 32, 48, 8, &fx, &fy)) {
				dy.push_back(fy);
			}
		}
	}
	*out_blocks = dy.size();
	return median(dy);
}

u_stereo_uvc_config
fake_config()
{
	u_stereo_uvc_config cfg;
	char err[256] = {0};
	const char *json = R"({"fake": {"disparity": 0.04, "dy": 0.005, "fps": 60},
	    "uvc": [{"match": "synthetic", "name": "Test SBS webcam", "mode": "1280x480@60",
	             "baseline_mm": 60, "hfov_deg": 70}]})";
	bool ok = u_stereo_uvc_config_parse(json, &cfg, err, sizeof(err));
	INFO(err);
	REQUIRE(ok);
	return cfg;
}

} // namespace

TEST_CASE("manager + UVC fake: enumerate and calibration", "[stereo_camera_manager]")
{
	u_stereo_uvc_config cfg = fake_config();
	scm_fixture *f = scm_create(&cfg);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.source == XRT_STEREO_CAMERA_SOURCE_UVC);
	CHECK(std::string(p.display_name) == "Test SBS webcam");
	CHECK((p.flags & XRT_PLUGIN_STEREO_CAMERA_CALIBRATED) == 0);
	CHECK((p.flags & XRT_PLUGIN_STEREO_CAMERA_NATIVELY_RECTIFIED) == 0);
	// Spec v7: not CALIBRATED, yet the service rectifies the nominal model, so a
	// RECTIFIED stream delivers rectified frames and the camera says so up front.
	CHECK((p.flags & XRT_PLUGIN_STEREO_CAMERA_RECTIFIABLE) != 0);
	// Spec v7: a desktop SBS webcam claims no frame orientation.
	CHECK(p.frame_orientation_deg == XRT_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN);
	CHECK(p.eye_width == 640);
	CHECK(p.eye_height == 480);
	CHECK(p.view_count == 2);
	CHECK(p.baseline_mm == Catch::Approx(60.0f));
	CHECK(p.horizontal_fov_deg == Catch::Approx(70.0f).margin(0.01));
	CHECK(std::string(p.platform_device_hint) == "dxr-fake-uvc");
	CHECK(std::string(p.persistent_id).rfind("dxrcam-", 0) == 0);

	xrt_stereo_camera_calibration c;
	CHECK(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	REQUIRE(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, &c) == XRT_SUCCESS);
	const double f_nom = 320.0 / std::tan(35.0 * 3.14159265358979323846 / 180.0);
	CHECK(c.eye[0].fx == Catch::Approx(f_nom).epsilon(1e-6)); // pass-through: no alpha = 0 zoom
	CHECK(c.eye[1].fy == Catch::Approx(f_nom).epsilon(1e-6));
	CHECK(c.eye[0].cx == Catch::Approx(319.5));
	CHECK(c.eye[0].cy == Catch::Approx(239.5));
	CHECK(c.eye[0].model == XRT_PLUGIN_STEREO_CAMERA_DISTORTION_NONE);
	CHECK(c.baseline_mm == Catch::Approx(60.0f));
	CHECK(c.position[0] == Catch::Approx(0.060f).margin(1e-5)); // right camera at +x, metres
	CHECK(c.orientation[3] == 1.0f);
	scm_destroy(f);
}

TEST_CASE("manager + UVC fake: RECTIFIED stream converges, RAW stays raw", "[stereo_camera_manager]")
{
	u_stereo_uvc_config cfg = fake_config();
	scm_fixture *f = scm_create(&cfg);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);

	SECTION("RECTIFIED")
	{
		xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED,
		                                        XRT_STEREO_CAMERA_FORMAT_NV12,
		                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
		uint64_t id = 0;
		REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
		REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
		xrt_stereo_camera_stream_layout lay;
		REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);
		CHECK(lay.width == 1280);
		CHECK(lay.height == 480);
		CHECK(lay.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);

		// Run until the refinement applied a correction AND a frame of the new
		// generation arrived (fast phase: a measurement every 250 ms), max 10 s.
		const int64_t t_end = os_monotonic_get_ns() + 10ll * 1000 * 1000 * 1000;
		uint32_t frames = 0, first_gen = UINT32_MAX, last_gen = 0;
		double first_dy = 0.0, last_dy = 99.0;
		size_t blocks = 0;
		xrt_stereo_camera_stream_stats st;
		std::memset(&st, 0, sizeof(st));
		while (os_monotonic_get_ns() < t_end) {
			bool ready = false;
			xrt_stereo_camera_frame_info fi;
			const uint8_t *slot = nullptr;
			REQUIRE(scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS);
			if (!ready) {
				os_nanosleep(5 * 1000 * 1000);
				continue;
			}
			REQUIRE(slot != nullptr);
			CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
			CHECK(fi.format == XRT_STEREO_CAMERA_FORMAT_NV12);
			frames++;
			if (first_gen == UINT32_MAX) {
				first_gen = fi.calibration_generation;
				first_dy = row_offset(slot + fi.plane_offset[0], fi.row_pitch[0], 640, 480, &blocks);
			}
			last_gen = fi.calibration_generation;
			REQUIRE(scm_stats(f, id, &st) == XRT_SUCCESS);
			if (st.refine_state == XRT_STEREO_CAMERA_REFINE_APPLIED && last_gen != first_gen) {
				last_dy = row_offset(slot + fi.plane_offset[0], fi.row_pitch[0], 640, 480, &blocks);
				if (std::fabs(last_dy) <= 0.3) {
					break;
				}
			}
		}
		std::printf(
		    "[manager uvc] %u frames; refine state %u, %u update(s), applied a %+.3f px b %+.3f/100px; "
		    "generation %u -> %u; delivered dy %+.3f -> %+.3f px (%zu blocks); source %.1f Hz\n",
		    frames, st.refine_state, st.refine_updates, st.refine_offset_px, st.refine_slope_per_100px,
		    first_gen, last_gen, first_dy, last_dy, blocks, st.source_frame_rate);
		CHECK(frames > 10);
		CHECK(first_dy == Catch::Approx(2.4).margin(0.35)); // pass-through: the device's own misalignment
		CHECK(st.refine_state == XRT_STEREO_CAMERA_REFINE_APPLIED);
		CHECK(last_gen != first_gen);
		CHECK(std::fabs(last_dy) <= 0.3);

		// The rectified calibration now describes the corrected maps.
		xrt_stereo_camera_calibration c;
		REQUIRE(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, &c) == XRT_SUCCESS);
		CHECK(c.eye[0].fx > 0.0f);
		CHECK(c.eye[0].fx == c.eye[1].fx);
		CHECK(c.baseline_mm == Catch::Approx(60.0f).margin(0.5));
		CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	}
	SECTION("RAW")
	{
		xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW,
		                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
		                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
		uint64_t id = 0;
		REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
		REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
		xrt_stereo_camera_stream_layout lay;
		REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);
		const int64_t t_end = os_monotonic_get_ns() + 5ll * 1000 * 1000 * 1000;
		bool got = false;
		while (!got && os_monotonic_get_ns() < t_end) {
			bool ready = false;
			xrt_stereo_camera_frame_info fi;
			const uint8_t *slot = nullptr;
			REQUIRE(scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS);
			if (!ready) {
				os_nanosleep(5 * 1000 * 1000);
				continue;
			}
			got = true;
			CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RAW);
			CHECK(fi.format == XRT_STEREO_CAMERA_FORMAT_GRAY8);
			size_t blocks = 0;
			double dy = row_offset(slot + fi.plane_offset[0], fi.row_pitch[0], 640, 480, &blocks);
			CHECK(blocks > 20);
			CHECK(dy == Catch::Approx(2.4).margin(0.35));
		}
		CHECK(got);
		xrt_stereo_camera_stream_stats st;
		REQUIRE(scm_stats(f, id, &st) == XRT_SUCCESS);
		CHECK(st.refine_state == XRT_STEREO_CAMERA_REFINE_NONE);
		CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	}
	scm_destroy(f);
}


namespace {

struct props_t
{
	uint64_t id;
	std::string pid;
	std::string name;
	uint32_t state;
};

props_t
props_at(scm_fixture *f, uint32_t index)
{
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, index, &p) == XRT_SUCCESS);
	return props_t{p.camera_id, p.persistent_id, p.display_name, p.state};
}

//! Drain every queued event; count those of @p kind.
uint32_t
drain(scm_fixture *f, uint32_t kind)
{
	uint32_t n = 0;
	xrt_stereo_camera_event ev;
	while (scm_poll_event(f, &ev)) {
		n += ev.kind == kind ? 1u : 0u;
	}
	return n;
}

} // namespace

TEST_CASE("tracker-camera denylist: a display plug-in's declared camera is never claimed",
          "[stereo_camera_manager][denylist]")
{
	// ADR-043 Amendment 5: the config names the device EXPLICITLY, yet the
	// active plug-in declares it as its tracker's camera -> refused.
	u_stereo_uvc_config cfg = fake_config();
	const char *claimed[] = {"dxr-fake-uvc"};
	scm_fake_claims_set(claimed, 1);
	scm_fixture *f = scm_create_claiming_plugin(&cfg);
	REQUIRE(f != nullptr);
	CHECK(scm_count(f) == 0);

	// The plug-in stops declaring it (another camera now): the webcam is ours.
	const char *other[] = {"04e8:20d7"};
	scm_fake_claims_set(other, 1);
	CHECK(scm_rescan(f));
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.source == XRT_STEREO_CAMERA_SOURCE_UVC);

	// Declared again: the camera goes away on the next rescan.
	scm_fake_claims_set(claimed, 1);
	CHECK(scm_rescan(f));
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	scm_destroy(f);
	scm_fake_claims_set(nullptr, 0);
}

TEST_CASE("re-enumeration: stable ids, appended, vanished in place, event", "[stereo_camera_manager][rescan]")
{
	const char *ids_a[] = {"test:A"};
	const char *names_a[] = {"Camera - Laptop"};
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_fixture *f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1); // also subscribes this connection
	const props_t a0 = props_at(f, 0);
	CHECK(a0.name == "Camera - Laptop");
	CHECK(a0.state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 0);

	// Unchanged: no change, no event.
	CHECK_FALSE(scm_rescan(f));
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 0);

	// A second screen's camera appears: appended, A untouched, ONE event.
	const char *ids_ab[] = {"test:A", "test:B"};
	const char *names_ab[] = {"Camera - Laptop", "Camera - DS1"};
	scm_fake_plugin_set(ids_ab, names_ab, 2);
	CHECK(scm_rescan(f));
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	REQUIRE(scm_count(f) == 2);
	const props_t a1 = props_at(f, 0);
	const props_t b1 = props_at(f, 1);
	CHECK(a1.id == a0.id);
	CHECK(a1.pid == a0.pid);
	CHECK(b1.id != a0.id);
	CHECK(b1.pid != a0.pid);
	CHECK(b1.name == "Camera - DS1");

	// A disappears and B moves to the plug-in's index 0: nothing renumbers,
	// A is UNAVAILABLE in place.
	const char *ids_b[] = {"test:B"};
	const char *names_b[] = {"Camera - DS1"};
	scm_fake_plugin_set(ids_b, names_b, 1);
	CHECK(scm_rescan(f));
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	REQUIRE(scm_count(f) == 2);
	const props_t a2 = props_at(f, 0);
	const props_t b2 = props_at(f, 1);
	CHECK(a2.id == a0.id);
	CHECK(a2.state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	CHECK(b2.id == b1.id);
	CHECK(b2.pid == b1.pid);
	CHECK(b2.state == XRT_STEREO_CAMERA_STATE_AVAILABLE);

	// A comes back (now at the plug-in's index 1): same slot, same id.
	const char *ids_ba[] = {"test:B", "test:A"};
	const char *names_ba[] = {"Camera - DS1", "Camera - Laptop (renamed)"};
	scm_fake_plugin_set(ids_ba, names_ba, 2);
	CHECK(scm_rescan(f));
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	REQUIRE(scm_count(f) == 2);
	const props_t a3 = props_at(f, 0);
	CHECK(a3.id == a0.id);
	CHECK(a3.pid == a0.pid);
	CHECK(a3.state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	CHECK(a3.name == "Camera - Laptop (renamed)"); // labels follow the source
	CHECK(props_at(f, 1).id == b1.id);

	// The sharing toggle changes the enumerated set too.
	REQUIRE(scm_set_sharing(f, false) == XRT_SUCCESS);
	CHECK(scm_count(f) == 0);
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	REQUIRE(scm_set_sharing(f, true) == XRT_SUCCESS);
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	CHECK(scm_count(f) == 2);
	scm_destroy(f);
}

TEST_CASE("re-enumeration: a vanished camera ends its streams", "[stereo_camera_manager][rescan]")
{
	const char *ids_a[] = {"test:A"};
	const char *names_a[] = {"Camera A"};
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_fixture *f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	const props_t a = props_at(f, 0);
	xrt_stereo_camera_stream_request req = {a.id, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	(void)drain(f, 0); // whatever the start queued

	scm_fake_plugin_set(nullptr, nullptr, 0);
	CHECK(scm_rescan(f));
	xrt_stereo_camera_event ended = {};
	uint32_t n_ended = 0, n_changed = 0;
	xrt_stereo_camera_event ev;
	while (scm_poll_event(f, &ev)) {
		if (ev.kind == XRT_STEREO_CAMERA_EVENT_STREAM_ENDED) {
			n_ended++;
			ended = ev;
		} else if (ev.kind == XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) {
			n_changed++;
		}
	}
	CHECK(n_ended == 1);
	CHECK(ended.stream_id == sid);
	CHECK(ended.value == XRT_STEREO_CAMERA_END_SOURCE_LOST);
	CHECK(n_changed == 1);
	bool ready = true;
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	CHECK(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);

	// Still enumerated (UNAVAILABLE); a new stream on it is BUSY until it is back.
	REQUIRE(scm_count(f) == 1);
	CHECK(props_at(f, 0).state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);
	scm_fake_plugin_set(ids_a, names_a, 1);
	CHECK(scm_rescan(f));
	CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
	scm_destroy(f);
}

TEST_CASE("re-enumeration: a camera that vanishes during a source wait stays UNAVAILABLE",
          "[stereo_camera_manager][rescan]")
{
	// The camera thread waits on the source with the manager lock released. A
	// rescan that finds the camera gone in that window marks it UNAVAILABLE; what
	// the wait then returns (a timeout here) must not move it back to WAITING, nor
	// the linger close to AVAILABLE: its source no longer lists it.
	auto poll_until = [](const std::function<bool()> &pred, int timeout_ms) {
		const int64_t end = (int64_t)os_monotonic_get_ns() + (int64_t)timeout_ms * 1000 * 1000;
		while (!pred()) {
			if ((int64_t)os_monotonic_get_ns() >= end) {
				return false;
			}
			os_nanosleep(1000 * 1000);
		}
		return true;
	};
	const char *ids_a[] = {"test:A"};
	const char *names_a[] = {"Camera A"};
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_fake_plugin_hold_wait(true);
	scm_fixture *f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	const props_t a = props_at(f, 0);
	xrt_stereo_camera_stream_request req = {a.id, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	// The source is open and the camera thread is inside its wait.
	const uint32_t closes0 = scm_fake_plugin_closes();
	REQUIRE(poll_until([] { return scm_fake_plugin_in_wait(); }, 5000));
	scm_fake_plugin_set(nullptr, nullptr, 0);
	CHECK(scm_rescan(f));
	CHECK(props_at(f, 0).state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	// The wait returns; the thread goes round and waits again (its source lingers).
	const uint32_t w0 = scm_fake_plugin_waits_done();
	scm_fake_plugin_hold_wait(false);
	REQUIRE(poll_until([&] { return scm_fake_plugin_waits_done() >= w0 + 2; }, 5000));
	CHECK(props_at(f, 0).state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	// No started stream: the source closes after its linger, and the camera is still gone.
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
	REQUIRE(poll_until([&] { return scm_fake_plugin_closes() > closes0; }, 10000));
	CHECK(props_at(f, 0).state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);
	// Listed again: available, and it starts.
	scm_fake_plugin_set(ids_a, names_a, 1);
	CHECK(scm_rescan(f));
	CHECK(props_at(f, 0).state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
	scm_destroy(f);
}

TEST_CASE("A2 front-camera rule: no live weave is BUSY, with or without the developer override",
          "[stereo_camera_manager][android]")
{
	// The fake plug-in's cameras are USER_FACING. Decision 2026-10-31: the
	// developer override (DXR_STEREO_CAMERA_DEV_ALLOW) admits a debug-signed
	// browser but no longer lifts this rule.
	const char *ids_a[] = {"test:front"};
	const char *names_a[] = {"Front 3D camera"};
	for (int32_t dev : {1, -1}) {
		DYNAMIC_SECTION("dev override " << (dev > 0 ? "on" : "off"))
		{
			scm_fake_plugin_set(ids_a, names_a, 1);
			scm_set_front_rule(true);
			scm_fixture *f = scm_create_fake_plugin_ex(dev);
			REQUIRE(f != nullptr);
			REQUIRE(scm_count(f) == 1);
			const props_t a = props_at(f, 0);
			xrt_stereo_camera_stream_request req = {a.id, XRT_STEREO_CAMERA_OUTPUT_RAW,
			                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
			                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
			uint64_t sid = 0;
			REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
			// No connection of this app weaves: the front camera is BUSY.
			scm_set_live_weave(f, false);
			CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);
			// The same app presents woven 3D (a submit within the last second): it starts.
			scm_set_live_weave(f, true);
			CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
			CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
			scm_destroy(f);
			scm_set_front_rule(false);
		}
	}
	// Without the platform rule (desktop) a user-facing camera has no such gate.
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_fixture *f = scm_create_fake_plugin_ex(-1);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_stream_request req = {props_at(f, 0).id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
	scm_destroy(f);
}

TEST_CASE("A2 front-camera rule: a weave that starts just after the request lets the start through",
          "[stereo_camera_manager][android]")
{
	// A browser asks for the front camera while its page is still loading (or
	// right as it returns from the background), ~100 ms before its first weave
	// submit. The start waits a short grace for that weave instead of refusing.
	const char *ids_a[] = {"test:front"};
	const char *names_a[] = {"Front 3D camera"};
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_set_front_rule(true);
	scm_fixture *f = scm_create_fake_plugin_ex(-1);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_stream_request req = {props_at(f, 0).id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	scm_set_live_weave(f, false);
	std::thread weaver([f] {
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		scm_set_live_weave(f, true);
	});
	CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
	weaver.join();
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
	scm_destroy(f);
	scm_set_front_rule(false);
}

TEST_CASE("A2 front-camera rule: a weave present-owner on top starts before its first weave",
          "[stereo_camera_manager][android]")
{
	// A call page's only 3D content is the camera preview, so the browser
	// cannot submit a weave before it has frames. Its present-owner connection
	// counts while the app is on top; not on top, it stays BUSY.
	const char *ids_a[] = {"test:front"};
	const char *names_a[] = {"Front 3D camera"};
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_set_front_rule(true);
	scm_fixture *f = scm_create_fake_plugin_ex(-1);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_stream_request req = {props_at(f, 0).id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	scm_set_present_owner(f, true, false);
	CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);
	scm_set_present_owner(f, false, true);
	CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);
	scm_set_present_owner(f, true, true);
	CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
	CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
	scm_destroy(f);
	scm_set_front_rule(false);
}

TEST_CASE("re-enumeration: each camera reports its screen, and a move is a change", "[stereo_camera_manager][rescan]")
{
	const char *ids_ab[] = {"test:A", "test:B"};
	const char *names_ab[] = {"Camera - Laptop", "Camera - DS1"};
	scm_fake_plugin_set(ids_ab, names_ab, 2);
	const uint64_t mon_ab[] = {0x1111000000000001ull, 0x2222000000000002ull};
	scm_fake_plugin_set_monitors(mon_ab, 2);
	scm_fixture *f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 2);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.display_id == mon_ab[0]);
	REQUIRE(scm_properties(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.display_id == mon_ab[1]);
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 0);

	// Unchanged screens: no change.
	CHECK_FALSE(scm_rescan(f));

	// B's screen is re-keyed (display moved port): same camera, new screen, ONE event.
	const uint64_t mon_ab2[] = {mon_ab[0], 0x3333000000000003ull};
	scm_fake_plugin_set_monitors(mon_ab2, 2);
	CHECK(scm_rescan(f));
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	REQUIRE(scm_properties(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.display_id == mon_ab2[1]);
	CHECK(std::string(p.display_name) == "Camera - DS1");

	// A plug-in that does not know the screen reports 0.
	scm_fake_plugin_set(ids_ab, names_ab, 2);
	CHECK(scm_rescan(f));
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.display_id == 0);
	scm_destroy(f);
}

TEST_CASE("spec v7: properties carry the frame orientation, unknown when the plug-in is silent",
          "[stereo_camera_manager][orientation]")
{
	const char *ids_ab[] = {"test:front", "test:rear"};
	const char *names_ab[] = {"3D Camera", "3D Camera, rear"};
	scm_fake_plugin_set(ids_ab, names_ab, 2);

	// A plug-in that does not write the field (or predates it): UNKNOWN, never 0,
	// so a consumer keeps its own fallback.
	scm_fixture *f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 2);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == XRT_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN);
	REQUIRE(scm_properties(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == XRT_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN);
	scm_destroy(f);

	// A portrait-natural tablet: unturned frames, front sensor 270, rear 90.
	const uint32_t tablet[] = {XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_270,
	                           XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_90};
	scm_fake_plugin_set(ids_ab, names_ab, 2);
	scm_fake_plugin_set_orientations(tablet, 2);
	f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 2); // enumerated: this instance now hears CAMERAS_CHANGED
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == 270);
	REQUIRE(scm_properties(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == 90);
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 0);
	CHECK_FALSE(scm_rescan(f));

	// The plug-in learns / changes it (a pair it now turns upright itself): 0 is
	// a real value, and the change is reported like a label change.
	const uint32_t turned[] = {XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_0,
	                           XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_90};
	scm_fake_plugin_set_orientations(turned, 2);
	CHECK(scm_rescan(f));
	CHECK(drain(f, XRT_STEREO_CAMERA_EVENT_CAMERAS_CHANGED) == 1);
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == 0);

	// A value outside the enum is a plug-in bug: unknown, never a turn.
	const uint32_t bogus[] = {7u, XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_180};
	scm_fake_plugin_set_orientations(bogus, 2);
	CHECK(scm_rescan(f));
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == XRT_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN);
	REQUIRE(scm_properties(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.frame_orientation_deg == 180);
	scm_destroy(f);
}

TEST_CASE("re-enumeration: the enumerate path is throttled", "[stereo_camera_manager][rescan]")
{
	const char *ids_a[] = {"test:A"};
	const char *names_a[] = {"Camera A"};
	scm_fake_plugin_set(ids_a, names_a, 1);
	scm_fixture *f = scm_create_fake_plugin();
	REQUIRE(f != nullptr);
	const uint32_t calls = scm_fake_plugin_enumerate_calls();
	// Within a second of the create-time enumeration, enumerate does not re-query.
	for (int i = 0; i < 5; i++) {
		CHECK(scm_count(f) == 1);
	}
	CHECK(scm_fake_plugin_enumerate_calls() == calls);
	// After the window it does, and sees the new camera.
	const char *ids_ab[] = {"test:A", "test:B"};
	const char *names_ab[] = {"Camera A", "Camera B"};
	scm_fake_plugin_set(ids_ab, names_ab, 2);
	os_nanosleep(1100ll * 1000 * 1000);
	CHECK(scm_count(f) == 2);
	CHECK(scm_fake_plugin_enumerate_calls() == calls + 1);
	scm_destroy(f);
}

TEST_CASE(
    "manager + UVC fake: a source that cannot start ends the stream with SOURCE_BUSY, start is BUSY, and "
    "it recovers (#2221)",
    "[stereo_camera_manager][busy]")
{
	// Three shapes of "the device is not really ours": open fails; open succeeds and the
	// first read errors (Media Foundation on a device another process holds); open
	// succeeds and nothing ever arrives (the UVC first-frame deadline, 5 s).
	struct fault_t
	{
		uint32_t fault;
		const char *name;
		double max_wait_s;
	};
	const fault_t faults[] = {
	    {U_STEREO_UVC_FAKE_FAULT_READ_ERROR, "read-error", 4.0},
	    {U_STEREO_UVC_FAKE_FAULT_OPEN_FAILS, "open-fails", 4.0},
	    {U_STEREO_UVC_FAKE_FAULT_NEVER_DELIVERS, "never-delivers", 9.0},
	};
	for (const fault_t &fl : faults) {
		DYNAMIC_SECTION("fault " << fl.name)
		{
			u_stereo_uvc_fake_set_fault(fl.fault);
			u_stereo_uvc_config cfg = fake_config();
			scm_fixture *f = scm_create(&cfg);
			REQUIRE(f != nullptr);
			REQUIRE(scm_count(f) == 1);
			const props_t a = props_at(f, 0);
			xrt_stereo_camera_stream_request req = {a.id, XRT_STEREO_CAMERA_OUTPUT_RAW,
			                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
			                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
			uint64_t sid = 0;
			REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
			(void)drain(f, 0);
			const xrt_result_t first = scm_stream_start(f, sid);
			if (first == XRT_SUCCESS) {
				// Started before anything tried the device: the camera thread opens, fails,
				// and must END the stream — never leave it started at 0 fps.
				bool ended = false;
				uint32_t reason = 0;
				const int64_t deadline = os_monotonic_get_ns() + (int64_t)(fl.max_wait_s * 1e9);
				while (!ended && os_monotonic_get_ns() < deadline) {
					xrt_stereo_camera_event ev;
					while (scm_poll_event(f, &ev)) {
						if (ev.kind == XRT_STEREO_CAMERA_EVENT_STREAM_ENDED &&
						    ev.stream_id == sid) {
							ended = true;
							reason = ev.value;
						}
					}
					if (!ended) {
						os_nanosleep(20 * 1000 * 1000);
					}
				}
				CHECK(ended);
				CHECK(reason == XRT_STEREO_CAMERA_END_SOURCE_BUSY);
				bool ready = true;
				xrt_stereo_camera_frame_info fi;
				const uint8_t *slot = nullptr;
				CHECK(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
			} else {
				// The manager already tried the device (rate measurement at create): refused outright.
				CHECK(first == XRT_ERROR_STEREO_CAMERA_BUSY);
			}
			CHECK(props_at(f, 0).state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
			CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);

			// While the retry is pending a new start is BUSY — distinct from "started, 0 fps".
			REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
			CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);

			// The device is freed: the background retry succeeds and a start flows again.
			u_stereo_uvc_fake_set_fault(U_STEREO_UVC_FAKE_FAULT_NONE);
			xrt_result_t sr = XRT_ERROR_STEREO_CAMERA_BUSY;
			const int64_t deadline2 = os_monotonic_get_ns() + 6000ll * 1000 * 1000;
			while (sr == XRT_ERROR_STEREO_CAMERA_BUSY && os_monotonic_get_ns() < deadline2) {
				os_nanosleep(100 * 1000 * 1000);
				sr = scm_stream_start(f, sid);
			}
			CHECK(sr == XRT_SUCCESS);
			bool got = false;
			const int64_t deadline3 = os_monotonic_get_ns() + 6000ll * 1000 * 1000;
			while (!got && os_monotonic_get_ns() < deadline3) {
				bool ready = false;
				xrt_stereo_camera_frame_info fi;
				const uint8_t *slot = nullptr;
				if (scm_acquire(f, sid, &ready, &fi, &slot) == XRT_SUCCESS && ready) {
					got = true;
				} else {
					os_nanosleep(20 * 1000 * 1000);
				}
			}
			CHECK(got);
			CHECK(scm_stream_destroy(f, sid) == XRT_SUCCESS);
			scm_destroy(f);
			u_stereo_uvc_fake_set_fault(U_STEREO_UVC_FAKE_FAULT_UNSET);
		}
	}
}


/*
 *
 * In-process consumers (the input host iface's shared-camera slot): a
 * CAMERA_CONSUMER stream with no connection, on the same ring / layout /
 * wake as the IPC form, counted in the status and the quota.
 *
 */

namespace {

ipc_server_stereo_camera_internal_request
internal_request(const char *id = "sim-input", bool trusted = true)
{
	ipc_server_stereo_camera_internal_request rq{};
	rq.provider_id = id;
	rq.display_name = "DisplayXR Sim Input";
	rq.component_trusted = trusted;
	rq.camera_id = 0; // the active display's camera (here: the only one)
	rq.output = XRT_STEREO_CAMERA_OUTPUT_RECTIFIED;
	rq.max_frame_rate = 0.0f;
	return rq;
}

//! Acquire until a frame arrives or @p budget_ms passes.
xrt_result_t
acquire_one(ipc_server_stereo_camera_internal *h,
            ipc_server_stereo_camera_internal_frame *fr,
            uint32_t *state,
            int budget_ms = 3000)
{
	xrt_result_t r = XRT_TIMEOUT;
	for (int waited = 0; waited < budget_ms && r == XRT_TIMEOUT; waited += 100) {
		r = ipc_server_stereo_camera_internal_acquire(h, 100, fr, state);
	}
	return r;
}

} // namespace

TEST_CASE("manager + UVC fake: an in-process consumer gets the IPC stream's layout and frames",
          "[stereo_camera_manager][internal]")
{
	u_stereo_uvc_config cfg = fake_config();
	scm_fixture *f = scm_create(&cfg);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);

	ipc_server_stereo_camera_internal_request rq = internal_request();
	ipc_server_stereo_camera_internal_info info;
	ipc_server_stereo_camera_internal *h = nullptr;
	REQUIRE(ipc_server_stereo_camera_internal_open(&rq, &info, &h) == XRT_SUCCESS);
	REQUIRE(h != nullptr);
	CHECK(ipc_server_stereo_camera_internal_consumer_count() == 1);

	// The same values a CAMERA_CONSUMER connection gets from get_properties /
	// get_calibration / get_section.
	CHECK(info.props.source == XRT_STEREO_CAMERA_SOURCE_UVC);
	CHECK(info.props.eye_width == 640);
	CHECK(info.calib.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
	CHECK(info.calib.baseline_mm == Catch::Approx(60.0f));
	CHECK(info.layout.width == 1280);
	CHECK(info.layout.height == 480);
	CHECK(info.layout.format == XRT_STEREO_CAMERA_FORMAT_GRAY8);
	CHECK(info.layout.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
	CHECK(info.layout.transport == XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY);
	CHECK(info.layout.slot_count == U_STEREO_CAMERA_RING_SLOTS);
	CHECK(info.layout.slot_stride >= 1280ull * 480ull);
	CHECK(info.layout.slot_stride % 4096 == 0);
	CHECK(info.layout.section_size == info.layout.slot_stride * U_STEREO_CAMERA_RING_SLOTS);
	REQUIRE(info.map != nullptr);

	// The tray counts it and names it by the provider's display name.
	ipc_server_stereo_camera_status st;
	REQUIRE(ipc_server_stereo_camera_get_status(&st));
	CHECK(st.started_streams == 1);
	CHECK(st.component_streams == 1);
	CHECK(std::string(st.consumers).find("DisplayXR Sim Input") != std::string::npos);

	ipc_server_stereo_camera_internal_frame fr;
	uint32_t state = 0;
	REQUIRE(acquire_one(h, &fr, &state) == XRT_SUCCESS);
	CHECK(state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	CHECK(fr.info.width == 1280);
	CHECK(fr.info.height == 480);
	CHECK(fr.info.format == XRT_STEREO_CAMERA_FORMAT_GRAY8);
	CHECK(fr.info.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
	CHECK(fr.info.frame_index > 0);
	CHECK(fr.info.row_pitch[0] >= 1280);
	CHECK(fr.info.slot < U_STEREO_CAMERA_RING_SLOTS);
	// Planes at slot * slot_stride + plane_offset — exactly the IPC consumer's arithmetic.
	CHECK(fr.plane[0] == info.map + fr.info.slot * info.layout.slot_stride + fr.info.plane_offset[0]);
	CHECK(fr.plane[1] == nullptr);
	ipc_server_stereo_camera_internal_release(h, fr.info.frame_index);
	// A second frame is a newer one.
	ipc_server_stereo_camera_internal_frame fr2;
	REQUIRE(acquire_one(h, &fr2, &state) == XRT_SUCCESS);
	CHECK(fr2.info.frame_index > fr.info.frame_index);

	SECTION("session lock: no frames, state SUSPENDED; unlock resumes")
	{
		ipc_server_stereo_camera_set_session_locked(true, "test");
		xrt_result_t r = XRT_SUCCESS;
		for (int i = 0; i < 10 && r == XRT_SUCCESS; i++) { // drain anything published before the lock
			r = ipc_server_stereo_camera_internal_acquire(h, 200, &fr, &state);
		}
		CHECK(r == XRT_TIMEOUT);
		CHECK(state == XRT_STEREO_CAMERA_STATE_SUSPENDED);
		ipc_server_stereo_camera_set_session_locked(false, "test");
		CHECK(acquire_one(h, &fr, &state) == XRT_SUCCESS);
	}
	SECTION("sharing off ends the stream; a new open is DISABLED")
	{
		REQUIRE(ipc_server_stereo_camera_set_sharing(false, "test"));
		CHECK(ipc_server_stereo_camera_internal_acquire(h, 100, &fr, &state) ==
		      XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
		ipc_server_stereo_camera_internal *h2 = nullptr;
		CHECK(ipc_server_stereo_camera_internal_open(&rq, &info, &h2) == XRT_ERROR_STEREO_CAMERA_DISABLED);
		CHECK(h2 == nullptr);
		CHECK(ipc_server_stereo_camera_internal_consumer_count() == 1); // the ended one is still open
		REQUIRE(ipc_server_stereo_camera_set_sharing(true, "test"));
	}
	SECTION("the CAMERA_CONSUMER quota (4) holds, RAW is refused")
	{
		ipc_server_stereo_camera_internal *more[3] = {};
		for (auto &m : more) {
			ipc_server_stereo_camera_internal_info i2;
			REQUIRE(ipc_server_stereo_camera_internal_open(&rq, &i2, &m) == XRT_SUCCESS);
		}
		ipc_server_stereo_camera_internal_info i5;
		ipc_server_stereo_camera_internal *fifth = nullptr;
		CHECK(ipc_server_stereo_camera_internal_open(&rq, &i5, &fifth) == XRT_ERROR_CLIENT_LIMIT_REACHED);
		for (auto &m : more) {
			ipc_server_stereo_camera_internal_close(m);
		}
		ipc_server_stereo_camera_internal_request raw = internal_request();
		raw.output = XRT_STEREO_CAMERA_OUTPUT_RAW;
		CHECK(ipc_server_stereo_camera_internal_open(&raw, &i5, &fifth) == XRT_ERROR_NOT_AUTHORIZED);
		CHECK(ipc_server_stereo_camera_internal_consumer_count() == 1);
	}

	ipc_server_stereo_camera_internal_close(h);
	CHECK(ipc_server_stereo_camera_internal_consumer_count() == 0);
	REQUIRE(ipc_server_stereo_camera_get_status(&st));
	CHECK(st.started_streams == 0);
	scm_destroy(f);
}

TEST_CASE("manager: an in-process consumer outlives the manager safely", "[stereo_camera_manager][internal]")
{
	u_stereo_uvc_config cfg = fake_config();
	scm_fixture *f = scm_create(&cfg);
	REQUIRE(f != nullptr);
	ipc_server_stereo_camera_internal_request rq = internal_request();
	ipc_server_stereo_camera_internal_info info;
	ipc_server_stereo_camera_internal *h = nullptr;
	REQUIRE(ipc_server_stereo_camera_internal_open(&rq, &info, &h) == XRT_SUCCESS);

	// Service shutdown destroys the manager before the input providers' devices.
	scm_destroy(f);
	CHECK(ipc_server_stereo_camera_internal_consumer_count() == 0);
	ipc_server_stereo_camera_internal_frame fr;
	uint32_t state = 0;
	CHECK(ipc_server_stereo_camera_internal_acquire(h, 50, &fr, &state) == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
	CHECK(state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	ipc_server_stereo_camera_internal_release(h, 1);
	ipc_server_stereo_camera_internal_close(h); // frees the handle, touches no manager

	// And with no manager at all an open is "unavailable", not a crash.
	ipc_server_stereo_camera_internal *h2 = nullptr;
	CHECK(ipc_server_stereo_camera_internal_open(&rq, &info, &h2) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
}


/*
 *
 * ADR-061: the app-share source kind — app entries in their own table after
 * every camera, the visibility gate, rescan exclusions, the exited-app linger,
 * UNAVAILABLE reasons, the share consent at start, and frames + metadata from
 * the service's synthetic source and from a (fake) platform share tap.
 *
 */

namespace {

constexpr long kAppPid = 4000001; // never a real process: its exe resolves to nothing ("pid-4000001")

xrt_stereo_camera_stream_request
share_req(uint64_t id)
{
	return {id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, XRT_STEREO_CAMERA_FORMAT_NV12,
	        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
}

//! All properties the consumer sees, in enumeration order.
std::vector<xrt_stereo_camera_properties>
listing(scm_fixture *f)
{
	std::vector<xrt_stereo_camera_properties> v;
	uint32_t n = scm_count(f);
	for (uint32_t i = 0; i < n; i++) {
		xrt_stereo_camera_properties p;
		if (scm_properties(f, i, &p) == XRT_SUCCESS) {
			v.push_back(p);
		}
	}
	return v;
}

bool
is_app(const xrt_stereo_camera_properties &p)
{
	return (p.flags & XRT_STEREO_CAMERA_APP_CONTENT) != 0;
}

//! Signed SAD block disparity (right x - left x) of one row band of an NV12/GRAY8 SBS luma plane.
int
band_disparity(const uint8_t *y, uint32_t pitch, uint32_t ew, uint32_t y0, uint32_t h, int range)
{
	int best = 0;
	uint64_t best_sad = UINT64_MAX;
	for (int d = -range; d <= range; d++) {
		uint64_t sad = 0;
		for (uint32_t r = y0; r < y0 + h; r++) {
			for (uint32_t x = (uint32_t)range + 8; x + (uint32_t)range + 8 < ew; x++) {
				int a = y[(size_t)r * pitch + x];
				int b = y[(size_t)r * pitch + ew + (uint32_t)((int)x + d)];
				sad += (uint64_t)(a > b ? a - b : b - a);
			}
		}
		if (sad < best_sad) {
			best_sad = sad;
			best = d;
		}
	}
	return best;
}

} // namespace

TEST_CASE("app share: own table after every camera, visible only with the extension", "[stereo_camera_manager][app_share]")
{
	const char *ids[] = {"cam-a", "cam-b"};
	const char *names[] = {"Front", "Rear"};
	scm_fake_plugin_set(ids, names, 2);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_app_connect(f, 1, 11, kAppPid, "Model Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);

	// A plain camera consumer never sees an app.
	CHECK(scm_count(f) == 2);

	scm_set_consumer_sees_apps(f, true);
	auto v = listing(f);
	REQUIRE(v.size() == 3);
	CHECK(!is_app(v[0]));
	CHECK(!is_app(v[1]));
	CHECK(std::string(v[0].display_name) == "Front"); // cameras keep their indices
	const auto &a = v[2];
	CHECK(is_app(a));
	CHECK(a.source == XRT_STEREO_CAMERA_SOURCE_APP);
	CHECK(std::string(a.display_name) == "Model Viewer");
	CHECK((a.flags & XRT_PLUGIN_STEREO_CAMERA_NATIVELY_RECTIFIED) != 0);
	CHECK((a.flags & XRT_PLUGIN_STEREO_CAMERA_RECTIFIABLE) != 0);
	CHECK((a.flags & (XRT_PLUGIN_STEREO_CAMERA_CALIBRATED | XRT_PLUGIN_STEREO_CAMERA_USER_FACING)) == 0);
	CHECK(a.baseline_mm == 0.0f);
	CHECK(a.horizontal_fov_deg == 0.0f);
	CHECK(a.eye_width == 1280);
	CHECK(a.eye_height == 720);
	CHECK(a.max_frame_rate == 30.0f);
	CHECK(a.view_count == 2);
	CHECK(a.supported_formats == XRT_STEREO_CAMERA_BIT(XRT_STEREO_CAMERA_FORMAT_NV12));
	CHECK(a.camera_id != v[0].camera_id);
	CHECK(a.camera_id != v[1].camera_id);
	CHECK(std::string(a.persistent_id).rfind("dxrcam-", 0) == 0);

	// No tap on this platform (no hooks): listed UNAVAILABLE with that reason, start is BUSY.
	CHECK(a.state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, a.camera_id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_UNAVAILABLE_NO_TAP);
	CHECK(ai.pid == (uint64_t)kAppPid);
	CHECK(std::string(ai.application_name) == "Model Viewer");
	CHECK(ai.source == XRT_STEREO_CAMERA_SOURCE_APP);
	CHECK(scm_app_source(f, v[0].camera_id, &ai) == XRT_ERROR_INPUT_UNSUPPORTED); // a camera is not an app
	scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_ALLOW);
	uint64_t sid = 0;
	auto req = share_req(a.camera_id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_BUSY);
	CHECK(scm_share_prompts() == 0); // never prompted for something that cannot be shared

	// Spec §9: RAW / another format / calibration are unsupported on an app entry.
	auto raw = share_req(a.camera_id);
	raw.output = XRT_STEREO_CAMERA_OUTPUT_RAW;
	uint64_t bad = 0;
	CHECK(scm_stream_create(f, &raw, &bad) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	auto gray = share_req(a.camera_id);
	gray.format = XRT_STEREO_CAMERA_FORMAT_GRAY8;
	CHECK(scm_stream_create(f, &gray, &bad) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	xrt_stereo_camera_calibration c;
	CHECK(scm_calibration(f, a.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, &c) == XRT_ERROR_FEATURE_NOT_SUPPORTED);

	// A consumer that does not see apps cannot address one by id either.
	scm_set_consumer_sees_apps(f, false);
	CHECK(scm_stream_create(f, &req, &bad) == XRT_ERROR_INPUT_UNSUPPORTED);
	scm_destroy(f);
	scm_fake_plugin_set(nullptr, nullptr, 0);
}

TEST_CASE("app share: rescan exclusions", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_app_connect(f, 1, 1, kAppPid + 1, "Shared App", XRT_CLIENT_CLASS_APP, false);
	scm_app_connect(f, 2, 2, kAppPid + 2, "Shell", XRT_CLIENT_CLASS_CONTROLLER, false);
	scm_app_connect(f, 3, 3, kAppPid + 3, "Diag", XRT_CLIENT_CLASS_DIAG, false);
	scm_app_connect(f, 4, 4, kAppPid + 4, "Capture", XRT_CLIENT_CLASS_CAMERA_CONSUMER, false);
	scm_app_connect(f, 5, 5, kAppPid + 5, "Browser", XRT_CLIENT_CLASS_PRESENT_OWNER, false);
	scm_app_connect(f, 6, 6, kAppPid + 6, "Private", XRT_CLIENT_CLASS_APP, true); // opted out
	scm_app_connect(f, 7, 7, kAppPid + 7, "Headless", XRT_CLIENT_CLASS_APP, false);
	scm_app_disconnect(f, 7);                                                     // no session / compositor
	scm_app_connect(f, 8, 8, 0, "No pid", XRT_CLIENT_CLASS_APP, false); // no OS-derived pid: skipped
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	CHECK(std::string(v[0].display_name) == "Shared App");
	scm_destroy(f);
}

TEST_CASE("app share: an exited app lingers UNAVAILABLE, then leaves; its id comes back", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_tap(true);
	scm_app_options o = {};
	o.dev = 1; // no prompt
	o.fake = -1;
	o.linger_ms = 300;
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_app_connect(f, 1, 21, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	const uint64_t id = v[0].camera_id;
	CHECK(v[0].state == XRT_STEREO_CAMERA_STATE_AVAILABLE); // a tap says it can be shared
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_AVAILABLE);
	CHECK(ai.view_count == 4);
	CHECK(ai.active_view_count == 2);
	CHECK(ai.content_eye_width == 1600);
	CHECK(ai.window_width == 1600);

	uint64_t sid = 0;
	auto req = share_req(id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_event ev;
	while (scm_poll_event(f, &ev)) {
	}

	// The session ends: SOURCE_LOST at once, the tap detached before this returns.
	const int64_t t0 = os_monotonic_get_ns();
	while (scm_tap_attached() == 0 && os_monotonic_get_ns() - t0 < 2000ll * 1000 * 1000) {
		os_nanosleep(5 * 1000 * 1000);
	}
	CHECK(scm_tap_attached() == 1);
	scm_app_session_ending(f, 1);
	CHECK(scm_tap_attached() == 0);
	bool lost = false;
	while (scm_poll_event(f, &ev)) {
		lost |= ev.kind == XRT_STEREO_CAMERA_EVENT_STREAM_ENDED && ev.stream_id == sid &&
		        ev.value == XRT_STEREO_CAMERA_END_SOURCE_LOST;
	}
	CHECK(lost);
	bool ready = false;
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	CHECK(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
	scm_app_disconnect(f, 1);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(v.size() == 1); // still listed while it lingers
	CHECK(v[0].camera_id == id);
	CHECK(v[0].state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	REQUIRE(scm_app_source(f, id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_UNAVAILABLE_EXITED);
	uint64_t sid2 = 0;
	REQUIRE(scm_stream_create(f, &req, &sid2) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid2) == XRT_ERROR_STEREO_CAMERA_BUSY);
	scm_stream_destroy(f, sid2);
	scm_stream_destroy(f, sid);

	os_nanosleep(350ll * 1000 * 1000);
	CHECK(scm_rescan_apps(f));
	CHECK(listing(f).empty()); // the linger is over

	// The same executable + instance gets its id back within the service run.
	scm_app_connect(f, 2, 22, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(v.size() == 1);
	CHECK(v[0].camera_id == id);
	scm_destroy(f);
	scm_set_tap(false);
}

TEST_CASE("app share: the gate — extension flag vs DXR_APP_SHARE_DEV, and the share prompt", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_tap(true);
	SECTION("DEV: listed to a plain consumer, started without a prompt")
	{
		scm_app_options o = {};
		o.dev = 1;
		o.fake = -1;
		scm_fixture *f = scm_create_apps(&o);
		REQUIRE(f != nullptr);
		scm_app_connect(f, 1, 31, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
		scm_rescan_apps(f);
		auto v = listing(f); // no XR_DXR_app_share
		REQUIRE(v.size() == 1);
		scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_DENY);
		uint64_t sid = 0;
		auto req = share_req(v[0].camera_id);
		REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
		CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
		CHECK(scm_share_prompts() == 0);
		uint32_t shares = 0;
		char names[256] = {0};
		REQUIRE(scm_status(&shares, names, sizeof(names)));
		CHECK(shares == 1);
		CHECK(std::string(names) == "Viewer"); // the tray reads "Sharing Viewer"
		CHECK(scm_stop_all() == 1);            // "Stop camera sharing" stops shares too
		REQUIRE(scm_status(&shares, names, sizeof(names)));
		CHECK(shares == 0);
		scm_destroy(f);
	}
	SECTION("extension: the prompt runs per start; Deny refuses; per-app-run remembers")
	{
		scm_app_options o = {};
		o.dev = -1;
		o.fake = -1;
		o.consumer_sees_apps = true;
		o.prompt_mode = 1; // always
		scm_fixture *f = scm_create_apps(&o);
		REQUIRE(f != nullptr);
		scm_app_connect(f, 1, 41, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
		scm_rescan_apps(f);
		auto v = listing(f);
		REQUIRE(v.size() == 1);
		auto req = share_req(v[0].camera_id);
		uint64_t sid = 0;
		REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
		scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_DENY);
		CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_CONSENT_REFUSED);
		scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_ALLOW);
		CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
		scm_stream_destroy(f, sid);
		REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
		CHECK(scm_stream_start(f, sid) == XRT_SUCCESS);
		CHECK(scm_share_prompts() == 2); // always: asked again
		scm_destroy(f);
	}
	SECTION("sharing off: zero entries, DISABLED")
	{
		scm_app_options o = {};
		o.dev = 1;
		o.fake = -1;
		scm_fixture *f = scm_create_apps(&o);
		REQUIRE(f != nullptr);
		scm_app_connect(f, 1, 51, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
		scm_rescan_apps(f);
		auto v = listing(f);
		REQUIRE(v.size() == 1);
		uint64_t sid = 0;
		auto req = share_req(v[0].camera_id);
		REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
		REQUIRE(scm_set_sharing(f, false) == XRT_SUCCESS);
		CHECK(scm_count(f) == 0);
		CHECK(scm_stream_start(f, sid) == XRT_ERROR_STEREO_CAMERA_DISABLED);
		REQUIRE(scm_set_sharing(f, true) == XRT_SUCCESS);
		scm_destroy(f);
	}
	scm_set_tap(false);
}

TEST_CASE("app share: the synthetic source — frames, metadata, display-referred disparity", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_app_options o = {};
	o.dev = 1;
	o.fake = 1;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	CHECK(is_app(v[0]));
	CHECK(v[0].state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, v[0].camera_id, &ai) == XRT_SUCCESS);
	CHECK(std::string(ai.executable_name) == "displayxr-app-share-fake");
	CHECK(ai.availability == XRT_APP_SHARE_AVAILABLE);

	uint64_t sid = 0;
	auto req = share_req(v[0].camera_id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, sid, &lay) == XRT_SUCCESS);
	CHECK(lay.width == 2560);
	CHECK(lay.height == 720);
	CHECK(lay.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);

	uint32_t frames = 0;
	uint64_t last_index = 0;
	xrt_stereo_camera_frame_info fi = {};
	const uint8_t *slot = nullptr;
	const int64_t t_end = os_monotonic_get_ns() + 5ll * 1000 * 1000 * 1000;
	while (frames < 10 && os_monotonic_get_ns() < t_end) {
		bool ready = false;
		REQUIRE(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_SUCCESS);
		if (!ready) {
			os_nanosleep(5 * 1000 * 1000);
			continue;
		}
		CHECK(fi.frame_index > last_index);
		last_index = fi.frame_index;
		frames++;
	}
	REQUIRE(frames == 10);
	REQUIRE(slot != nullptr);
	CHECK(fi.format == XRT_STEREO_CAMERA_FORMAT_NV12);
	CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
	const xrt_app_share_frame_info app = scm_last_app(f);
	CHECK(app.valid == 1);
	CHECK(app.content_x == 0);
	CHECK(app.content_width == 1280);
	CHECK(app.content_height == 720);
	CHECK(app.mono == 0);
	CHECK(app.content_generation == 1);
	CHECK(app.zero_disparity_shift_frac == 0.0f);
	CHECK(app.commit_time_ns > 0);

	// The zero-disparity band reads 0; the ramp is right-minus-left positive below it, negative above.
	const uint8_t *y = slot + fi.plane_offset[0];
	uint32_t b0 = 0, b1 = 0;
	u_app_share_fake_band(720, &b0, &b1);
	CHECK(band_disparity(y, fi.row_pitch[0], 1280, b0 + 4, 16, 40) == 0);
	const int d_bottom = band_disparity(y, fi.row_pitch[0], 1280, 680, 8, 40);
	const int d_top = band_disparity(y, fi.row_pitch[0], 1280, 32, 8, 40);
	CHECK(d_bottom == Catch::Approx(u_app_share_fake_disparity_px(1280, 720, 684)).margin(1.0));
	CHECK(d_top == Catch::Approx(u_app_share_fake_disparity_px(1280, 720, 36)).margin(1.0));
	CHECK(d_bottom > 10);
	CHECK(d_top < -10);
	std::printf("[manager app share] fake: %u frames, band d = 0, top d = %d px, bottom d = %d px\n", frames, d_top,
	            d_bottom);
	scm_stream_destroy(f, sid);
	scm_destroy(f);
}

TEST_CASE("app share: frames + metadata through a platform share tap", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_tap(true);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	o.prompt_mode = 2; // per-app-run
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_app_connect(f, 1, 61, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_ALLOW);
	uint64_t sid = 0;
	auto req = share_req(v[0].camera_id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, sid, &lay) == XRT_SUCCESS);
	bool ready = false;
	xrt_stereo_camera_frame_info fi = {};
	const uint8_t *slot = nullptr;
	const int64_t t_end = os_monotonic_get_ns() + 5ll * 1000 * 1000 * 1000;
	while (!ready && os_monotonic_get_ns() < t_end) {
		REQUIRE(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_SUCCESS);
		if (!ready) {
			os_nanosleep(5 * 1000 * 1000);
		}
	}
	REQUIRE(ready);
	const xrt_app_share_frame_info app = scm_last_app(f);
	CHECK(app.valid == 1);
	CHECK(app.content_y == 8);
	CHECK(app.content_height == 704);
	CHECK(app.mono == 1);
	CHECK(app.content_generation == 3);
	// per-app-run: a second start of the same app by the same consumer is not prompted.
	scm_stream_destroy(f, sid);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	CHECK(scm_share_prompts() == 1);
	scm_stream_destroy(f, sid);
	scm_destroy(f);
	CHECK(scm_tap_attached() == 0); // every attach was detached
	scm_set_tap(false);
}

TEST_CASE("app share: a relaunch INSIDE the linger keeps one row per cameraId", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_tap(true);
	scm_app_options o = {};
	o.dev = 1;
	o.fake = -1;
	o.linger_ms = 10000; // the relaunch happens well inside it
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_app_connect(f, 1, 71, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	const uint64_t id = v[0].camera_id;

	// Exit, and the same executable comes straight back (a new session / process).
	scm_app_session_ending(f, 1);
	scm_app_disconnect(f, 1);
	scm_rescan_apps(f);
	REQUIRE(listing(f).size() == 1); // lingering
	scm_app_connect(f, 2, 72, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(v.size() == 1); // never two rows with one cameraId
	CHECK(v[0].camera_id == id);
	CHECK(v[0].state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_AVAILABLE); // the live one, not the dead one
	uint64_t sid = 0;
	auto req = share_req(id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid) == XRT_SUCCESS); // not BUSY on a live app
	scm_stream_destroy(f, sid);
	scm_destroy(f);
	scm_set_tap(false);
}

TEST_CASE("app share: a per-app-run grant dies with the app", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_tap(true);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	o.prompt_mode = 2; // per-app-run
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_ALLOW);
	scm_app_connect(f, 1, 81, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	auto req = share_req(v[0].camera_id);
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	scm_stream_destroy(f, sid);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	scm_stream_destroy(f, sid);
	CHECK(scm_share_prompts() == 1); // the grant covered the second start

	// The app exits and comes back with the SAME pid (pid reuse) and the same id:
	// the old grant must not silently re-share it.
	scm_app_session_ending(f, 1);
	scm_app_disconnect(f, 1);
	scm_rescan_apps(f);
	scm_app_connect(f, 2, 82, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(v.size() == 1);
	CHECK(v[0].camera_id == req.camera_id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	CHECK(scm_share_prompts() == 2);
	scm_stream_destroy(f, sid);
	scm_destroy(f);
	scm_set_tap(false);
}

TEST_CASE("app share: the tap's release hook runs without the manager lock", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_tap(true);
	scm_app_options o = {};
	o.dev = 1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_app_connect(f, 1, 91, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	auto req = share_req(v[0].camera_id);
	uint64_t sid = 0;
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	const int before = scm_tap_releases();
	const int64_t t_end = os_monotonic_get_ns() + 3ll * 1000 * 1000 * 1000;
	while (scm_tap_releases() < before + 3 && os_monotonic_get_ns() < t_end) {
		os_nanosleep(10 * 1000 * 1000);
	}
	CHECK(scm_tap_releases() >= before + 3); // the published path
	// The in-flight frame of an app that went (the other release site).
	scm_app_session_ending(f, 1);
	scm_stream_destroy(f, sid);
	scm_destroy(f);
	scm_set_tap(false);
}

TEST_CASE("app share: enumerate-driven rescans are throttled, apps_changed is not", "[stereo_camera_manager][app_share]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	CHECK(scm_count(f) == 0); // this enumerate rescanned (first time)
	scm_app_connect(f, 1, 101, kAppPid, "Viewer", XRT_CLIENT_CLASS_APP, false);
	CHECK(scm_count(f) == 0); // within a second: no rescan on enumerate
	scm_apps_changed(f);      // a session began: the next enumerate rescans
	CHECK(scm_count(f) == 1);
	scm_destroy(f);
}


/*
 *
 * ADR-061 arm 2: in-process apps over their service links (SOURCE_APP_LINK).
 *
 */

namespace {

constexpr long kLinkPid = 4000101; // never a real process ("pid-4000101")

xrt_share_link_registration
link_reg(const char *name, bool running = true, bool tap = true)
{
	xrt_share_link_registration r = {};
	r.caps = XRT_SHARE_LINK_CAP_SHARE;
	std::snprintf(r.app_name, sizeof(r.app_name), "%s", name);
	r.tier = XRT_SHARE_LINK_TIER_D3D11;
	r.tap_available = tap ? 1u : 0u;
	r.session_running = running ? 1u : 0u;
	return r;
}

//! The app entries the consumer sees, keyed by display name.
const xrt_stereo_camera_properties *
find_named(const std::vector<xrt_stereo_camera_properties> &v, const char *name)
{
	for (const auto &p : v) {
		if (std::string(p.display_name) == name) {
			return &p;
		}
	}
	return nullptr;
}

//! Poll the link until the service asks for @p state (the camera thread opens asynchronously).
bool
link_wait_state(scm_fixture *f, uint32_t slot, uint32_t state, xrt_share_link_poll *out, int64_t ms = 4000)
{
	const int64_t t_end = os_monotonic_get_ns() + ms * 1000 * 1000;
	while (os_monotonic_get_ns() < t_end) {
		REQUIRE(scm_link_poll(f, slot, out) == XRT_SUCCESS);
		if (out->state == state) {
			return true;
		}
		os_nanosleep(5 * 1000 * 1000);
	}
	return false;
}

xrt_share_link_ring_desc
link_ring(uint32_t generation, uint32_t stream_generation, uint32_t content_w, uint32_t content_h)
{
	xrt_share_link_ring_desc d = {};
	d.generation = generation;
	d.stream_generation = stream_generation;
	d.format = 28; // DXGI_FORMAT_R8G8B8A8_UNORM, as the Windows tap would publish
	d.slot_width = 2 * content_w;
	d.slot_height = content_h;
	d.content_width = content_w;
	d.content_height = content_h;
	d.slot_count = XRT_SHARE_LINK_RING_SLOTS;
	return d;
}

/*!
 * Post frame_ready for ring @p generation until @p want frames were acquired
 * (as the app's compositor would, once per frame), or the time runs out.
 */
uint32_t
link_pump(scm_fixture *f, uint32_t slot, uint64_t sid, uint32_t generation, uint32_t content_gen, uint32_t want)
{
	uint32_t got = 0, n = 0;
	const int64_t t_end = os_monotonic_get_ns() + 5ll * 1000 * 1000 * 1000;
	while (got < want && os_monotonic_get_ns() < t_end) {
		xrt_share_link_frame fr = {};
		fr.generation = generation;
		fr.slot = n++ % XRT_SHARE_LINK_RING_SLOTS;
		fr.fence_value = n;
		fr.commit_ns = os_monotonic_get_ns();
		fr.content_generation = content_gen;
		xrt_share_link_poll p = {};
		REQUIRE(scm_link_frame_ready(f, slot, &fr, &p) == XRT_SUCCESS);
		os_nanosleep(4 * 1000 * 1000);
		bool ready = false;
		xrt_stereo_camera_frame_info fi = {};
		const uint8_t *s = nullptr;
		REQUIRE(scm_acquire(f, sid, &ready, &fi, &s) == XRT_SUCCESS);
		got += ready ? 1u : 0u;
	}
	return got;
}

} // namespace

TEST_CASE("app share link: registration, reasons, churn", "[stereo_camera_manager][app_share_link]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	const uint8_t svc_luid[XRT_LUID_SIZE] = {1, 2, 3, 4, 5, 6, 7, 8};
	scm_set_link_importer(true, svc_luid);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	o.linger_ms = 300;
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);

	// A: tappable, on the service's adapter -> AVAILABLE.
	scm_link_connect(f, 1, 101, kLinkPid + 1, XRT_CLIENT_CLASS_APP);
	auto a = link_reg("Link A");
	std::memcpy(a.luid, svc_luid, XRT_LUID_SIZE);
	a.luid_valid = 1;
	REQUIRE(scm_link_register(f, 1, &a) == XRT_SUCCESS);
	// B: OpenGL -> UNAVAILABLE (unsupported API), whatever the tap says.
	scm_link_connect(f, 2, 102, kLinkPid + 2, XRT_CLIENT_CLASS_APP);
	auto b = link_reg("Link B");
	b.tier = XRT_SHARE_LINK_TIER_GL;
	REQUIRE(scm_link_register(f, 2, &b) == XRT_SUCCESS);
	// C: opted out -> never listed.
	scm_link_connect(f, 3, 103, kLinkPid + 3, XRT_CLIENT_CLASS_APP);
	auto c = link_reg("Link C");
	c.opt_out = 1;
	REQUIRE(scm_link_register(f, 3, &c) == XRT_SUCCESS);
	// D: session not running -> not listed.
	scm_link_connect(f, 4, 104, kLinkPid + 4, XRT_CLIENT_CLASS_APP);
	auto d = link_reg("Link D", false);
	REQUIRE(scm_link_register(f, 4, &d) == XRT_SUCCESS);
	// E: another adapter -> UNAVAILABLE (other adapter).
	scm_link_connect(f, 5, 105, kLinkPid + 5, XRT_CLIENT_CLASS_APP);
	auto e = link_reg("Link E");
	const uint8_t other[XRT_LUID_SIZE] = {9, 9, 9, 9, 9, 9, 9, 9};
	std::memcpy(e.luid, other, XRT_LUID_SIZE);
	e.luid_valid = 1;
	REQUIRE(scm_link_register(f, 5, &e) == XRT_SUCCESS);
	// F: no tap (macOS / Linux / a Windows session before its tap) -> UNAVAILABLE (no tap).
	scm_link_connect(f, 6, 106, kLinkPid + 6, XRT_CLIENT_CLASS_APP);
	auto ff = link_reg("Link F", true, false);
	REQUIRE(scm_link_register(f, 6, &ff) == XRT_SUCCESS);
	// G: the fill arm declined a texture-class session -> that reason, verbatim.
	scm_link_connect(f, 7, 107, kLinkPid + 7, XRT_CLIENT_CLASS_APP);
	auto g = link_reg("Link G", true, false);
	g.tap_unavailable_reason = XRT_APP_SHARE_UNAVAILABLE_SHARED_TEXTURE;
	REQUIRE(scm_link_register(f, 7, &g) == XRT_SUCCESS);
	// A browser's connection may not register a share link at all.
	scm_link_connect(f, 8, 108, kLinkPid + 8, XRT_CLIENT_CLASS_PRESENT_OWNER);
	auto h = link_reg("Link H");
	CHECK(scm_link_register(f, 8, &h) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	// A lift-only link registers nothing that is listed.
	scm_link_connect(f, 9, 109, kLinkPid + 9, XRT_CLIENT_CLASS_APP);
	auto l = link_reg("Link L");
	l.caps = XRT_SHARE_LINK_CAP_LIFT;
	REQUIRE(scm_link_register(f, 9, &l) == XRT_SUCCESS);

	scm_rescan_apps(f);
	auto v = listing(f);
	CHECK(v.size() == 5); // A B E F G
	struct expect
	{
		const char *name;
		uint32_t availability;
		uint32_t state;
	} want[] = {
	    {"Link A", XRT_APP_SHARE_AVAILABLE, XRT_STEREO_CAMERA_STATE_AVAILABLE},
	    {"Link B", XRT_APP_SHARE_UNAVAILABLE_UNSUPPORTED_API, XRT_STEREO_CAMERA_STATE_UNAVAILABLE},
	    {"Link E", XRT_APP_SHARE_UNAVAILABLE_OTHER_ADAPTER, XRT_STEREO_CAMERA_STATE_UNAVAILABLE},
	    {"Link F", XRT_APP_SHARE_UNAVAILABLE_NO_TAP, XRT_STEREO_CAMERA_STATE_UNAVAILABLE},
	    {"Link G", XRT_APP_SHARE_UNAVAILABLE_SHARED_TEXTURE, XRT_STEREO_CAMERA_STATE_UNAVAILABLE},
	};
	for (const auto &w : want) {
		INFO(w.name);
		const auto *p = find_named(v, w.name);
		REQUIRE(p != nullptr);
		CHECK(is_app(*p));
		CHECK(p->state == w.state);
		xrt_app_share_source_info ai;
		REQUIRE(scm_app_source(f, p->camera_id, &ai) == XRT_SUCCESS);
		CHECK(ai.availability == w.availability);
		CHECK(ai.source == XRT_STEREO_CAMERA_SOURCE_APP_LINK);
	}
	CHECK(find_named(v, "Link C") == nullptr);
	CHECK(find_named(v, "Link D") == nullptr);
	CHECK(find_named(v, "Link L") == nullptr);

	// Churn: re-registering the same connection never duplicates; a session
	// end lingers UNAVAILABLE; the same exe + instance gets its id back.
	const uint64_t id_a = find_named(v, "Link A")->camera_id;
	REQUIRE(scm_link_register(f, 1, &a) == XRT_SUCCESS);
	scm_rescan_apps(f);
	CHECK(listing(f).size() == 5);
	auto a_end = a;
	a_end.session_running = 0;
	REQUIRE(scm_link_register(f, 1, &a_end) == XRT_SUCCESS);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(find_named(v, "Link A") != nullptr);
	CHECK(find_named(v, "Link A")->state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	REQUIRE(scm_link_register(f, 1, &a) == XRT_SUCCESS);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(find_named(v, "Link A") != nullptr);
	CHECK(find_named(v, "Link A")->camera_id == id_a);
	CHECK(find_named(v, "Link A")->state == XRT_STEREO_CAMERA_STATE_AVAILABLE);

	// The opt-out arriving later delists at once (no linger).
	auto b_out = b;
	b_out.opt_out = 1;
	REQUIRE(scm_link_register(f, 2, &b_out) == XRT_SUCCESS);
	scm_rescan_apps(f);
	CHECK(find_named(listing(f), "Link B") == nullptr);

	// Disconnects: lingered, then gone.
	for (uint32_t s = 1; s <= 9; s++) {
		scm_link_disconnect(f, s);
	}
	scm_rescan_apps(f);
	os_nanosleep(350ll * 1000 * 1000);
	scm_rescan_apps(f);
	CHECK(listing(f).empty());

	// No importer in this service (macOS / Linux): a tappable link is "no tap".
	scm_set_link_importer(false, nullptr);
	scm_link_connect(f, 1, 111, kLinkPid + 11, XRT_CLIENT_CLASS_APP);
	auto m = link_reg("Link M");
	REQUIRE(scm_link_register(f, 1, &m) == XRT_SUCCESS);
	scm_rescan_apps(f);
	v = listing(f);
	REQUIRE(v.size() == 1);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, v[0].camera_id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_UNAVAILABLE_NO_TAP);
	scm_link_disconnect(f, 1);
	scm_destroy(f);
}

TEST_CASE("app share link: start -> SHARE_REQUESTED -> ring -> frames; resize; stop -> SHARE_STOPPED",
          "[stereo_camera_manager][app_share_link]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_link_importer(true, nullptr);
	scm_app_options o = {};
	o.dev = -1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	o.prompt_mode = 1; // always
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_link_connect(f, 1, 201, kLinkPid + 21, XRT_CLIENT_CLASS_APP);
	// lift + share on ONE connection: a link that also lifts is the same app entry.
	auto r = link_reg("Shared Viewer");
	r.caps = XRT_SHARE_LINK_CAP_LIFT | XRT_SHARE_LINK_CAP_SHARE;
	REQUIRE(scm_link_register(f, 1, &r) == XRT_SUCCESS);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	const uint64_t id = v[0].camera_id;
	xrt_share_link_poll p = {};
	REQUIRE(scm_link_poll(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.state == XRT_SHARE_LINK_STATE_NONE); // nobody shares it yet

	// The consent arm is the camera's share prompt: a Deny never reaches the app.
	scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_DENY);
	uint64_t sid = 0;
	auto req = share_req(id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, sid) != XRT_SUCCESS);
	REQUIRE(scm_link_poll(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.state == XRT_SHARE_LINK_STATE_NONE);
	scm_stream_destroy(f, sid);

	scm_set_share_answer(U_CAMERA_CONSENT_PROMPT_ALLOW);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, sid, &lay) == XRT_SUCCESS);
	REQUIRE(link_wait_state(f, 1, XRT_SHARE_LINK_STATE_SHARE_REQUESTED, &p));
	CHECK(p.eye_w == 1280);
	CHECK(p.eye_h == 720);
	CHECK(p.fps > 0.0f);
	const uint32_t sg = p.stream_generation;
	CHECK(sg >= 1);

	// A ring for an older stream generation is dropped, never imported.
	auto stale = link_ring(7, sg - 1, 1600, 900);
	REQUIRE(scm_link_publish_ring(f, 1, &stale) == XRT_SUCCESS);
	auto ring1 = link_ring(1, sg, 1600, 900);
	REQUIRE(scm_link_publish_ring(f, 1, &ring1) == XRT_SUCCESS);
	CHECK(link_pump(f, 1, sid, 1, 1, 5) == 5);
	CHECK(scm_link_imports() == 1);
	CHECK(scm_link_last_import_generation() == 1);
	CHECK(scm_link_last_import_slot_width() == 3200);
	xrt_app_share_frame_info app = scm_last_app(f);
	CHECK(app.valid == 1);
	CHECK(app.content_width == 1280);
	CHECK(app.content_generation == 1);

	// Resize: the app re-creates its ring (generation 2); frames of ring 1 are
	// dropped, ring 2 is imported and the old one released.
	auto ring2 = link_ring(2, sg, 1920, 1080);
	REQUIRE(scm_link_publish_ring(f, 1, &ring2) == XRT_SUCCESS);
	CHECK(link_pump(f, 1, sid, 2, 2, 3) == 3);
	CHECK(scm_link_imports() == 2);
	CHECK(scm_link_live_imports() == 1);
	CHECK(scm_link_last_import_generation() == 2);
	app = scm_last_app(f);
	CHECK(app.content_generation == 2);

	// Stop: once the source closes (after the camera linger) the link hears
	// SHARE_STOPPED exactly once, then NONE; the import is released.
	scm_stream_destroy(f, sid);
	REQUIRE(link_wait_state(f, 1, XRT_SHARE_LINK_STATE_SHARE_STOPPED, &p, 6000));
	REQUIRE(scm_link_poll(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.state == XRT_SHARE_LINK_STATE_NONE);
	CHECK(scm_link_live_imports() == 0);

	// A new start bumps the stream generation.
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	REQUIRE(link_wait_state(f, 1, XRT_SHARE_LINK_STATE_SHARE_REQUESTED, &p));
	CHECK(p.stream_generation > sg);
	scm_stream_destroy(f, sid);
	scm_link_disconnect(f, 1);
	scm_destroy(f);
	CHECK(scm_link_live_imports() == 0);
	scm_set_link_importer(false, nullptr);
}

TEST_CASE("app share link: the app exits mid-stream -> SOURCE_LOST", "[stereo_camera_manager][app_share_link]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_set_link_importer(true, nullptr);
	scm_app_options o = {};
	o.dev = 1; // no prompt
	o.fake = -1;
	o.linger_ms = 300;
	o.consumer_sees_apps = true;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	scm_link_connect(f, 1, 301, kLinkPid + 31, XRT_CLIENT_CLASS_APP);
	auto r = link_reg("Leaving App");
	REQUIRE(scm_link_register(f, 1, &r) == XRT_SUCCESS);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	const uint64_t id = v[0].camera_id;
	uint64_t sid = 0;
	auto req = share_req(id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, sid, &lay) == XRT_SUCCESS);
	xrt_share_link_poll p = {};
	REQUIRE(link_wait_state(f, 1, XRT_SHARE_LINK_STATE_SHARE_REQUESTED, &p));
	auto ring = link_ring(1, p.stream_generation, 1280, 720);
	REQUIRE(scm_link_publish_ring(f, 1, &ring) == XRT_SUCCESS);
	REQUIRE(link_pump(f, 1, sid, 1, 1, 3) == 3);
	xrt_stereo_camera_event ev;
	while (scm_poll_event(f, &ev)) {
	}

	// The app process exits: its link connection closes.
	scm_link_disconnect(f, 1);
	bool lost = false;
	while (scm_poll_event(f, &ev)) {
		lost |= ev.kind == XRT_STEREO_CAMERA_EVENT_STREAM_ENDED && ev.stream_id == sid &&
		        ev.value == XRT_STEREO_CAMERA_END_SOURCE_LOST;
	}
	CHECK(lost);
	bool ready = false;
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	CHECK(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
	v = listing(f);
	REQUIRE(v.size() == 1); // lingers UNAVAILABLE
	CHECK(v[0].state == XRT_STEREO_CAMERA_STATE_UNAVAILABLE);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_UNAVAILABLE_EXITED);
	scm_stream_destroy(f, sid);
	const int64_t t_end = os_monotonic_get_ns() + 3ll * 1000 * 1000 * 1000;
	while (scm_link_live_imports() != 0 && os_monotonic_get_ns() < t_end) {
		os_nanosleep(5 * 1000 * 1000);
	}
	CHECK(scm_link_live_imports() == 0); // the camera thread closed the source
	scm_destroy(f);
	scm_set_link_importer(false, nullptr);
}

TEST_CASE("app share link: the DXR_APP_SHARE_FAKE=link registrant end to end",
          "[stereo_camera_manager][app_share_link]")
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_app_options o = {};
	o.dev = 1;
	o.fake = -1;
	o.fake_link = 1;
	scm_fixture *f = scm_create_apps(&o);
	REQUIRE(f != nullptr);
	// The registrant registers from its own thread; the rescan lists it.
	std::vector<xrt_stereo_camera_properties> v;
	const int64_t t_list = os_monotonic_get_ns() + 3ll * 1000 * 1000 * 1000;
	while (v.empty() && os_monotonic_get_ns() < t_list) {
		scm_rescan_apps(f);
		v = listing(f);
		if (v.empty()) {
			os_nanosleep(10 * 1000 * 1000);
		}
	}
	REQUIRE(v.size() == 1);
	CHECK(is_app(v[0]));
	CHECK(v[0].state == XRT_STEREO_CAMERA_STATE_AVAILABLE);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, v[0].camera_id, &ai) == XRT_SUCCESS);
	CHECK(ai.source == XRT_STEREO_CAMERA_SOURCE_APP_LINK);
	CHECK(ai.availability == XRT_APP_SHARE_AVAILABLE);
	CHECK(std::string(ai.executable_name) == "displayxr-app-share-fake-link");

	uint64_t sid = 0;
	auto req = share_req(v[0].camera_id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, sid, &lay) == XRT_SUCCESS);
	CHECK(lay.width == 2560);
	CHECK(lay.height == 720);
	uint32_t frames = 0;
	uint64_t last_index = 0;
	xrt_stereo_camera_frame_info fi = {};
	const uint8_t *slot = nullptr;
	const int64_t t_end = os_monotonic_get_ns() + 8ll * 1000 * 1000 * 1000;
	while (frames < 10 && os_monotonic_get_ns() < t_end) {
		bool ready = false;
		REQUIRE(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_SUCCESS);
		if (!ready) {
			os_nanosleep(5 * 1000 * 1000);
			continue;
		}
		CHECK(fi.frame_index > last_index);
		last_index = fi.frame_index;
		frames++;
	}
	REQUIRE(frames == 10);
	const xrt_app_share_frame_info app = scm_last_app(f);
	CHECK(app.valid == 1);
	CHECK(app.content_width == 1280);
	CHECK(app.content_height == 720);
	CHECK(app.commit_time_ns > 0);
	// The CPU ring carried the synthetic pattern through unchanged: its zero-disparity band reads 0.
	const uint8_t *y = slot + fi.plane_offset[0];
	uint32_t b0 = 0, b1 = 0;
	u_app_share_fake_band(720, &b0, &b1);
	CHECK(band_disparity(y, fi.row_pitch[0], 1280, b0 + 4, 16, 40) == 0);
	const int d_bottom = band_disparity(y, fi.row_pitch[0], 1280, 680, 8, 40);
	CHECK(d_bottom == Catch::Approx(u_app_share_fake_disparity_px(1280, 720, 684)).margin(1.0));
	std::printf("[manager app share link] fake link: %u frames, bottom d = %d px\n", frames, d_bottom);
	scm_stream_destroy(f, sid);
	scm_destroy(f);
}

namespace {

//! One started share of a fresh link in slot 1; returns the stream id and the stream generation.
uint64_t
link_started(scm_fixture *f, uint32_t client_id, const char *name, uint32_t *out_sg)
{
	scm_link_connect(f, 1, client_id, kLinkPid + client_id, XRT_CLIENT_CLASS_APP);
	auto r = link_reg(name);
	REQUIRE(scm_link_register(f, 1, &r) == XRT_SUCCESS);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	uint64_t sid = 0;
	auto req = share_req(v[0].camera_id);
	REQUIRE(scm_stream_create(f, &req, &sid) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, sid) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, sid, &lay) == XRT_SUCCESS);
	xrt_share_link_poll p = {};
	REQUIRE(link_wait_state(f, 1, XRT_SHARE_LINK_STATE_SHARE_REQUESTED, &p));
	*out_sg = p.stream_generation;
	xrt_stereo_camera_event ev;
	while (scm_poll_event(f, &ev)) {
	}
	return sid;
}

//! The share ended SOURCE_LOST and the app heard SHARE_STOPPED.
void
check_share_failed(scm_fixture *f, uint64_t sid)
{
	xrt_share_link_poll p = {};
	CHECK(link_wait_state(f, 1, XRT_SHARE_LINK_STATE_SHARE_STOPPED, &p, 6000));
	bool lost = false;
	xrt_stereo_camera_event ev;
	while (scm_poll_event(f, &ev)) {
		lost |= ev.kind == XRT_STEREO_CAMERA_EVENT_STREAM_ENDED && ev.stream_id == sid &&
		        ev.value == XRT_STEREO_CAMERA_END_SOURCE_LOST;
	}
	CHECK(lost);
	bool ready = false;
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	CHECK(scm_acquire(f, sid, &ready, &fi, &slot) == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
}

scm_fixture *
link_fixture()
{
	scm_fake_plugin_set(nullptr, nullptr, 0);
	scm_app_options o = {};
	o.dev = 1;
	o.fake = -1;
	o.consumer_sees_apps = true;
	return scm_create_apps(&o);
}

} // namespace

TEST_CASE("app share link: a ring needs one texture per slot; a declared fence is awaited",
          "[stereo_camera_manager][app_share_link]")
{
	scm_set_link_importer(true, nullptr);
	scm_fixture *f = link_fixture();
	REQUIRE(f != nullptr);
	uint32_t sg = 0;
	const uint64_t sid = link_started(f, 401, "Fenced App", &sg);

	// No textures for a 3-slot ring from a real app: refused, nothing imported.
	auto bare = link_ring(1, sg, 1280, 720);
	CHECK(scm_link_publish_ring_n(f, 1, &bare, 0) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	CHECK(scm_link_publish_ring_n(f, 1, &bare, 2) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	os_nanosleep(150ll * 1000 * 1000);
	CHECK(scm_link_imports() == 0);

	// A ring that declares its fence is imported only with it, and the importer gets it.
	auto fenced = link_ring(2, sg, 1280, 720);
	fenced.has_fence = 1;
	REQUIRE(scm_link_publish_ring(f, 1, &fenced) == XRT_SUCCESS);
	os_nanosleep(200ll * 1000 * 1000);
	CHECK(scm_link_imports() == 0); // still waiting for the fence
	REQUIRE(scm_link_publish_fence(f, 1, 2) == XRT_SUCCESS);
	CHECK(link_pump(f, 1, sid, 2, 1, 3) == 3);
	CHECK(scm_link_imports() == 1);
	CHECK(scm_link_last_import_texture_count() == XRT_SHARE_LINK_RING_SLOTS);
	CHECK(scm_link_last_import_had_fence());

	// A declared fence that never comes: the share ends loudly, not an endless wait.
	auto orphan = link_ring(3, sg, 1280, 720);
	orphan.has_fence = 1;
	REQUIRE(scm_link_publish_ring(f, 1, &orphan) == XRT_SUCCESS);
	check_share_failed(f, sid);
	CHECK(scm_link_imports() == 1);
	scm_stream_destroy(f, sid);
	scm_link_disconnect(f, 1);
	scm_destroy(f);
	CHECK(scm_link_live_imports() == 0);
	scm_set_link_importer(false, nullptr);
}

TEST_CASE("app share link: a failed import ends the share SOURCE_LOST and tells the app",
          "[stereo_camera_manager][app_share_link]")
{
	scm_set_link_importer(true, nullptr);
	scm_set_link_import_fails(true);
	scm_fixture *f = link_fixture();
	REQUIRE(f != nullptr);
	uint32_t sg = 0;
	const uint64_t sid = link_started(f, 402, "Broken Ring", &sg);
	auto ring = link_ring(1, sg, 1280, 720);
	REQUIRE(scm_link_publish_ring(f, 1, &ring) == XRT_SUCCESS);
	check_share_failed(f, sid);
	CHECK(scm_link_imports() == 0);
	CHECK(scm_link_last_import_texture_count() == XRT_SHARE_LINK_RING_SLOTS); // handed over, and closed
	scm_stream_destroy(f, sid);
	scm_link_disconnect(f, 1);
	scm_destroy(f);
	scm_set_link_importer(false, nullptr);
}

TEST_CASE("app share link: logical refusals are never a dead pipe", "[stereo_camera_manager][app_share_link]")
{
	scm_set_link_importer(true, nullptr);
	scm_fixture *f = link_fixture();
	REQUIRE(f != nullptr);
	// A connection that never registered a share link (a lift-only link).
	scm_link_connect(f, 1, 501, kLinkPid + 501, XRT_CLIENT_CLASS_APP);
	xrt_share_link_frame fr = {};
	xrt_share_link_poll p = {};
	CHECK(scm_link_frame_ready(f, 1, &fr, &p) == XRT_ERROR_OUTPUT_REQUEST_FAILURE);
	CHECK(p.state == XRT_SHARE_LINK_STATE_NONE);
	auto ring = link_ring(1, 1, 64, 64);
	CHECK(scm_link_publish_ring(f, 1, &ring) == XRT_ERROR_OUTPUT_REQUEST_FAILURE);
	CHECK(scm_link_publish_fence(f, 1, 1) == XRT_ERROR_OUTPUT_REQUEST_FAILURE);
	REQUIRE(scm_link_poll(f, 1, &p) == XRT_SUCCESS);
	CHECK(p.state == XRT_SHARE_LINK_STATE_NONE);

	// The link table full: a refusal with its own code.
	auto r = link_reg("Many");
	xrt_result_t xret = XRT_SUCCESS;
	uint32_t ok = 0;
	for (uint32_t id = 600; id < 600 + 64 && xret == XRT_SUCCESS; id++) {
		scm_link_register_as(f, 1, id, &r, &xret);
		ok += xret == XRT_SUCCESS ? 1u : 0u;
	}
	CHECK(xret == XRT_ERROR_CLIENT_LIMIT_REACHED);
	CHECK(ok >= 32);
	scm_destroy(f); // frees every registered link
	scm_set_link_importer(false, nullptr);
}

TEST_CASE("app share link: an incomplete ring hook table is refused whole", "[stereo_camera_manager][app_share_link]")
{
	scm_set_link_partial_hooks();
	scm_fixture *f = link_fixture();
	REQUIRE(f != nullptr);
	scm_link_connect(f, 1, 701, kLinkPid + 701, XRT_CLIENT_CLASS_APP);
	auto r = link_reg("Half Hooks");
	REQUIRE(scm_link_register(f, 1, &r) == XRT_SUCCESS);
	scm_rescan_apps(f);
	auto v = listing(f);
	REQUIRE(v.size() == 1);
	xrt_app_share_source_info ai;
	REQUIRE(scm_app_source(f, v[0].camera_id, &ai) == XRT_SUCCESS);
	CHECK(ai.availability == XRT_APP_SHARE_UNAVAILABLE_NO_TAP); // never imported, never leaked
	scm_link_disconnect(f, 1);
	scm_destroy(f);
	scm_set_link_importer(false, nullptr);
}


/*
 *
 * Spec v8: modes, controls, stills — through the real manager over a fake
 * plug-in (tests_stereo_camera_manager_glue.h, scm_create_v8_plugin).
 *
 */

namespace {

xrt_stereo_camera_stream_request
v8_req(uint64_t camera_id, uint32_t eye_w, uint32_t eye_h)
{
	xrt_stereo_camera_stream_request r{};
	r.camera_id = camera_id;
	r.output = XRT_STEREO_CAMERA_OUTPUT_RECTIFIED;
	r.format = XRT_STEREO_CAMERA_FORMAT_GRAY8;
	r.transport = XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY;
	r.max_frame_rate = 0.0f;
	r.eye_width = eye_w;
	r.eye_height = eye_h;
	return r;
}

//! Create + start + map a stream; returns its id (0 on failure).
uint64_t
v8_start(scm_fixture *f, uint64_t camera_id, uint32_t eye_w, uint32_t eye_h, xrt_stereo_camera_stream_layout *lay)
{
	xrt_stereo_camera_stream_request r = v8_req(camera_id, eye_w, eye_h);
	uint64_t id = 0;
	if (scm_stream_create(f, &r, &id) != XRT_SUCCESS || scm_stream_start(f, id) != XRT_SUCCESS ||
	    scm_stream_map(f, id, lay) != XRT_SUCCESS) {
		return 0;
	}
	return id;
}

//! Wait (<= 3 s) for a frame on the LAST mapped stream; true with its info + slot.
bool
v8_frame(scm_fixture *f, uint64_t id, xrt_stereo_camera_frame_info *fi, const uint8_t **slot)
{
	for (int i = 0; i < 300; i++) {
		bool ready = false;
		if (scm_acquire(f, id, &ready, fi, slot) == XRT_SUCCESS && ready && *slot != nullptr) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return false;
}

//! Wait (<= 3 s) for an event of @p kind.
bool
v8_event(scm_fixture *f, uint32_t kind, xrt_stereo_camera_event *out)
{
	for (int i = 0; i < 300; i++) {
		while (scm_poll_event(f, out)) {
			if (out->kind == kind) {
				return true;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return false;
}

} // namespace

TEST_CASE("spec v8: modes are listed, one horizontal field of view, default first", "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	CHECK(p.eye_width == 320);
	xrt_stereo_camera_mode_list ml;
	REQUIRE(scm_modes(f, p.camera_id, &ml) == XRT_SUCCESS);
	// 640x360 (a centred 16:9 cut) and 1280x720 are kept; 640x120 (relative height 0.25) is dropped.
	REQUIRE(ml.count == 5);
	CHECK(ml.modes[0].eye_width == 320);
	CHECK(ml.modes[0].eye_height == 240);
	CHECK(ml.modes[0].flags ==
	      (XRT_STEREO_CAMERA_MODE_DEFAULT | XRT_STEREO_CAMERA_MODE_STREAM | XRT_STEREO_CAMERA_MODE_STILL));
	CHECK(ml.modes[1].eye_width == 160);
	CHECK(ml.modes[1].flags == XRT_STEREO_CAMERA_MODE_STREAM);
	CHECK(ml.modes[2].eye_width == 640);
	CHECK(ml.modes[2].flags == (XRT_STEREO_CAMERA_MODE_STREAM | XRT_STEREO_CAMERA_MODE_STILL));
	CHECK(ml.modes[3].eye_width == 640);
	CHECK(ml.modes[3].eye_height == 360);
	CHECK(ml.modes[3].max_frame_rate == 0.0f); // not known until it runs
	CHECK(ml.modes[4].eye_width == 1280);
	CHECK(ml.modes[4].eye_height == 720);
	CHECK(scm_modes(f, 999, &ml) == XRT_ERROR_INPUT_UNSUPPORTED);

	// A mode that is not listed is refused at create.
	xrt_stereo_camera_stream_request bad = v8_req(p.camera_id, 640, 120);
	uint64_t id = 0;
	CHECK(scm_stream_create(f, &bad, &id) == XRT_ERROR_INPUT_UNSUPPORTED);

	// Calibration of a mode: the device calibration rescaled, pixel-centre aware.
	xrt_stereo_camera_calibration c;
	REQUIRE(scm_calibration_mode(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, 640, 480, &c) == XRT_SUCCESS);
	CHECK(c.eye[0].width == 640);
	CHECK(c.eye[0].fx == Catch::Approx(400.0f));
	CHECK(c.eye[0].cx == Catch::Approx(319.5f));
	CHECK(c.eye[1].cy == Catch::Approx(239.5f));
	CHECK(c.baseline_mm == Catch::Approx(50.0f));
	REQUIRE(scm_calibration_mode(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, 160, 120, &c) == XRT_SUCCESS);
	CHECK(c.eye[0].fx == Catch::Approx(100.0f));
	CHECK(c.eye[0].cx == Catch::Approx(79.5f));
	CHECK(c.eye[0].model == XRT_PLUGIN_STEREO_CAMERA_DISTORTION_NONE);
	// Another vertical extent: scale by the width, keep the principal point about the centre.
	REQUIRE(scm_calibration_mode(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, 640, 360, &c) == XRT_SUCCESS);
	CHECK(c.eye[0].height == 360);
	CHECK(c.eye[0].fx == Catch::Approx(400.0f));
	CHECK(c.eye[0].fy == Catch::Approx(400.0f));
	CHECK(c.eye[0].cx == Catch::Approx(319.5f));
	CHECK(c.eye[0].cy == Catch::Approx(179.5f)); // (119.5 + 0.5 - 120) * 2 + 180 - 0.5
	CHECK(scm_calibration_mode(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, 640, 120, &c) ==
	      XRT_ERROR_INPUT_UNSUPPORTED);
	// v7: no mode = the calibration's own size.
	REQUIRE(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_SUCCESS);
	CHECK(c.eye[0].width == 320);
	CHECK(c.eye[0].fx == Catch::Approx(200.0f));

	// The fixed default focus distance is exposed with the capabilities.
	xrt_stereo_camera_control_caps caps;
	REQUIRE(scm_control_caps(f, p.camera_id, &caps) == XRT_SUCCESS);
	CHECK(caps.default_focus_distance_diopters == Catch::Approx(0.8f));

	// Once the 0-rate mode has run, its MEASURED rate is listed.
	xrt_stereo_camera_stream_layout lay;
	uint64_t s = v8_start(f, p.camera_id, 640, 360, &lay);
	REQUIRE(s != 0);
	bool measured = false;
	for (int i = 0; i < 300 && !measured; i++) {
		REQUIRE(scm_modes(f, p.camera_id, &ml) == XRT_SUCCESS);
		measured = ml.modes[3].max_frame_rate > 0.0f;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(measured);
	scm_destroy(f);
}

TEST_CASE("spec v8: the source runs the largest started mode; smaller streams are downscaled",
          "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);

	// Alone, a half-size stream makes the source run the half-size mode.
	xrt_stereo_camera_stream_layout lay;
	uint64_t small = v8_start(f, p.camera_id, 160, 120, &lay);
	REQUIRE(small != 0);
	CHECK(lay.width == 320);
	CHECK(lay.height == 120);
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	REQUIRE(v8_frame(f, small, &fi, &slot));
	CHECK(fi.width == 320);
	scm_v8_state st;
	scm_v8_get_state(&st);
	CHECK(st.last_mode_index == 1);

	// A double-size stream joins: the source switches to it, the default-size
	// stream below is served downscaled, each half from its own half.
	xrt_stereo_camera_stream_layout big_lay;
	uint64_t big = v8_start(f, p.camera_id, 640, 480, &big_lay);
	REQUIRE(big != 0);
	CHECK(big_lay.width == 1280);
	REQUIRE(v8_frame(f, big, &fi, &slot));
	CHECK(fi.width == 1280);
	CHECK(fi.height == 480);
	scm_v8_get_state(&st);
	CHECK(st.last_mode_index == 2);

	xrt_stereo_camera_stream_layout def_lay;
	uint64_t def = v8_start(f, p.camera_id, 0, 0, &def_lay); // no mode = the default, as in v7
	REQUIRE(def != 0);
	CHECK(def_lay.width == 640);
	REQUIRE(v8_frame(f, def, &fi, &slot));
	CHECK(fi.width == 640);
	CHECK(fi.height == 240);
	scm_v8_get_state(&st);
	CHECK(st.last_mode_index == 2); // still the largest
	const uint32_t pitch = fi.row_pitch[0];
	for (uint32_t y : {0u, 120u, 239u}) {
		const uint8_t *row = slot + (size_t)y * pitch;
		// Output row y averages source rows 2y, 2y + 1 of the 480-row source.
		const double want = 20.0 + 100.0 * (2.0 * y + 0.5) / 479.0;
		CHECK(std::abs(row[0] - want) <= 1.0);
		CHECK(row[319] == row[0]); // no bleed across the seam
		CHECK(std::abs(row[320] - (want + 120.0)) <= 1.0);
		CHECK(row[639] == row[320]);
	}

	// The big stream stops: the source goes back down to the largest left (the default).
	REQUIRE(scm_stream_stop(f, big) == XRT_SUCCESS);
	bool down = false;
	for (int i = 0; i < 300 && !down; i++) {
		scm_v8_get_state(&st);
		down = st.last_mode_index == 0;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(down);
	scm_destroy(f);
}

TEST_CASE("spec v8: a refused mode switch ends only the streams it cannot serve", "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	scm_v8_refuse_modes(true);
	xrt_stereo_camera_stream_layout lay;
	uint64_t def = v8_start(f, p.camera_id, 320, 240, &lay);
	REQUIRE(def != 0);
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	REQUIRE(v8_frame(f, def, &fi, &slot));
	drain(f, 0);
	uint64_t big = v8_start(f, p.camera_id, 640, 480, &lay);
	REQUIRE(big != 0);
	xrt_stereo_camera_event ev;
	REQUIRE(v8_event(f, XRT_STEREO_CAMERA_EVENT_STREAM_ENDED, &ev));
	CHECK(ev.stream_id == big);
	CHECK(ev.value == XRT_STEREO_CAMERA_END_SOURCE_BUSY);
	// The default stream keeps streaming (re-map it: the big stream's map replaced it).
	REQUIRE(scm_stream_map(f, def, &lay) == XRT_SUCCESS);
	REQUIRE(v8_frame(f, def, &fi, &slot));
	CHECK(fi.width == 640);
	scm_v8_refuse_modes(false);
	scm_destroy(f);
}

TEST_CASE("spec v8: controls — one holder per camera, ranges, started streams only, capture state",
          "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	xrt_stereo_camera_control_caps caps;
	REQUIRE(scm_control_caps(f, p.camera_id, &caps) == XRT_SUCCESS);
	CHECK(caps.supported_controls == 0xFu);
	CHECK(caps.min_focus_distance_diopters == Catch::Approx(5.0f));
	CHECK(caps.exposure_compensation_step_ev == Catch::Approx(0.5f));

	xrt_stereo_camera_stream_request r = v8_req(p.camera_id, 0, 0);
	uint64_t a = 0;
	REQUIRE(scm_stream_create(f, &r, &a) == XRT_SUCCESS);
	xrt_stereo_camera_controls c{};
	c.valid_controls =
	    XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_MODE | XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE;
	c.focus_mode = XRT_PLUGIN_STEREO_CAMERA_FOCUS_MANUAL;
	c.focus_distance_diopters = 2.0f;
	CHECK(scm_set_controls(f, a, &c) == XRT_ERROR_CALL_ORDER_INVALID); // not started
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_start(f, a) == XRT_SUCCESS);
	REQUIRE(scm_stream_map(f, a, &lay) == XRT_SUCCESS);

	xrt_stereo_camera_controls bad = c;
	bad.focus_distance_diopters = 6.0f; // nearer than the lens can focus
	CHECK(scm_set_controls(f, a, &bad) == XRT_ERROR_INPUT_UNSUPPORTED);
	bad = c;
	bad.valid_controls = 0x10; // not a control
	CHECK(scm_set_controls(f, a, &bad) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	REQUIRE(scm_set_controls(f, a, &c) == XRT_SUCCESS);

	// The source gets the WHOLE state, and the frames carry it back.
	bool seen = false;
	for (int i = 0; i < 300 && !seen; i++) {
		xrt_stereo_camera_frame_info fi;
		const uint8_t *slot = nullptr;
		bool ready = false;
		if (scm_acquire(f, a, &ready, &fi, &slot) == XRT_SUCCESS && ready) {
			xrt_stereo_camera_capture_result res = scm_last_result(f);
			seen = (res.valid_fields & XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_DISTANCE) != 0 &&
			       std::fabs(res.focus_distance_diopters - 2.0f) < 1e-4f;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(seen);
	scm_v8_state st;
	scm_v8_get_state(&st);
	CHECK(st.last_controls.valid_controls == c.valid_controls);
	CHECK(st.last_controls.focus_mode == XRT_PLUGIN_STEREO_CAMERA_FOCUS_MANUAL);

	// EV is rounded to the step; a second stream cannot take the controls.
	xrt_stereo_camera_controls ev{};
	ev.valid_controls = XRT_PLUGIN_STEREO_CAMERA_CONTROL_EXPOSURE_COMPENSATION;
	ev.exposure_compensation_ev = 0.7f;
	REQUIRE(scm_set_controls(f, a, &ev) == XRT_SUCCESS);
	uint64_t b = 0;
	REQUIRE(scm_stream_create(f, &r, &b) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, b) == XRT_SUCCESS);
	CHECK(scm_set_controls(f, b, &ev) == XRT_ERROR_STEREO_CAMERA_CONTROL_HELD);

	// AUTO_ONCE is edge-triggered; the metering point passes through (natively rectified).
	xrt_stereo_camera_controls once{};
	once.valid_controls =
	    XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_MODE | XRT_PLUGIN_STEREO_CAMERA_CONTROL_METERING_POINT;
	once.focus_mode = XRT_PLUGIN_STEREO_CAMERA_FOCUS_AUTO_ONCE;
	once.metering_x = 0.25f;
	once.metering_y = 0.75f;
	REQUIRE(scm_set_controls(f, a, &once) == XRT_SUCCESS);
	bool applied = false;
	for (int i = 0; i < 300 && !applied; i++) {
		scm_v8_get_state(&st);
		applied = st.last_controls.focus_mode == XRT_PLUGIN_STEREO_CAMERA_FOCUS_AUTO_ONCE;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(applied);
	CHECK(st.last_controls.focus_trigger == 1);
	CHECK(st.last_controls.metering_x == Catch::Approx(0.25f));
	CHECK(st.last_controls.exposure_compensation_ev == Catch::Approx(0.5f)); // 0.7 on a 0.5 step
	CHECK((st.last_controls.valid_controls & XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE) != 0); // merged

	// The holder stops: the source goes back to its defaults and the other stream may take them.
	REQUIRE(scm_stream_stop(f, a) == XRT_SUCCESS);
	bool released = false;
	for (int i = 0; i < 300 && !released; i++) {
		scm_v8_get_state(&st);
		released = st.last_controls.valid_controls == 0;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(released);
	CHECK(scm_set_controls(f, b, &ev) == XRT_SUCCESS);
	CHECK(scm_release_controls(f, b) == XRT_SUCCESS);
	scm_destroy(f);
}

TEST_CASE("spec v8: a still is delivered once, in its own section, with its calibration", "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);

	xrt_stereo_camera_stream_request r = v8_req(p.camera_id, 160, 120);
	uint64_t s = 0;
	REQUIRE(scm_stream_create(f, &r, &s) == XRT_SUCCESS);
	xrt_stereo_camera_still_request q{};
	q.output = XRT_STEREO_CAMERA_OUTPUT_RECTIFIED;
	q.format = XRT_STEREO_CAMERA_FORMAT_GRAY8;
	uint64_t rid = 0;
	CHECK(scm_request_still(f, s, &q, &rid) == XRT_ERROR_CALL_ORDER_INVALID); // not started
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_start(f, s) == XRT_SUCCESS);
	REQUIRE(scm_stream_map(f, s, &lay) == XRT_SUCCESS);

	q.eye_width = 160; // a STREAM-only size is not a still size
	q.eye_height = 120;
	CHECK(scm_request_still(f, s, &q, &rid) == XRT_ERROR_INPUT_UNSUPPORTED);
	q.eye_width = 0; // the largest still size: 640 x 480
	q.eye_height = 0;
	REQUIRE(scm_request_still(f, s, &q, &rid) == XRT_SUCCESS);
	CHECK(rid != 0);
	uint64_t again = 0;
	CHECK(scm_request_still(f, s, &q, &again) == XRT_ERROR_CLIENT_LIMIT_REACHED); // one at a time
	xrt_stereo_camera_still_info info;
	std::vector<uint8_t> px((size_t)1280 * 480);
	// Before it is ready, acquire is a call-order error (unless it raced ahead).
	xrt_result_t early = scm_acquire_still(f, s, rid, &info, px.data(), px.size());
	CHECK((early == XRT_ERROR_CALL_ORDER_INVALID || early == XRT_SUCCESS));

	xrt_stereo_camera_event ev;
	REQUIRE(v8_event(f, XRT_STEREO_CAMERA_EVENT_STILL_READY, &ev));
	CHECK(ev.stream_id == s);
	CHECK(ev.request_id == rid);
	scm_v8_state st;
	scm_v8_get_state(&st);
	CHECK(st.last_still_w == 640);
	CHECK(st.last_still_h == 480);

	REQUIRE(scm_acquire_still(f, s, rid, &info, px.data(), px.size()) == XRT_SUCCESS);
	CHECK(info.request_id == rid);
	CHECK(info.width == 1280);
	CHECK(info.height == 480);
	CHECK(info.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED); // natively rectified
	CHECK(info.format == XRT_STEREO_CAMERA_FORMAT_GRAY8);
	CHECK((info.result.valid_fields & XRT_PLUGIN_STEREO_CAMERA_RESULT_SENSITIVITY) != 0);
	CHECK(info.result.sensitivity_iso == 400);
	CHECK((info.flags & XRT_PLUGIN_STEREO_CAMERA_STILL_LOSSY_SOURCE) != 0); // lossy source, passed through
	CHECK(info.calibration.eye[0].width == 640);
	CHECK(info.calibration.eye[0].fx == Catch::Approx(400.0f));
	CHECK(info.calibration.source == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY); // the fake's default
	const uint8_t *row = px.data() + info.plane_offset[0] + (size_t)240 * info.row_pitch[0];
	CHECK(row[0] == 60);
	CHECK(row[639] == 60);
	CHECK(row[640] == 180);
	CHECK(row[1279] == 180);
	CHECK(scm_request_still(f, s, &q, &again) == XRT_ERROR_CLIENT_LIMIT_REACHED); // not released yet

	REQUIRE(scm_release_still(f, s, rid) == XRT_SUCCESS);
	CHECK(scm_acquire_still(f, s, rid, &info, px.data(), px.size()) == XRT_ERROR_INPUT_UNSUPPORTED);
	CHECK(scm_release_still(f, s, rid) == XRT_SUCCESS); // idempotent
	REQUIRE(scm_request_still(f, s, &q, &again) == XRT_SUCCESS);
	CHECK(again > rid);

	// The stream stops before the still lands: it fails STREAM_ENDED (or was already ready).
	REQUIRE(scm_stream_stop(f, s) == XRT_SUCCESS);
	xrt_stereo_camera_event e2;
	bool done = false;
	for (int i = 0; i < 300 && !done; i++) {
		while (scm_poll_event(f, &e2)) {
			if (e2.request_id == again && (e2.kind == XRT_STEREO_CAMERA_EVENT_STILL_FAILED ||
			                               e2.kind == XRT_STEREO_CAMERA_EVENT_STILL_READY)) {
				done = true;
				if (e2.kind == XRT_STEREO_CAMERA_EVENT_STILL_FAILED) {
					CHECK(e2.result == XRT_ERROR_STEREO_CAMERA_STREAM_ENDED);
				}
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(done);
	scm_destroy(f);
}

TEST_CASE("spec v8: a 16:9 stream is served from a 4:3 source by its centred rows; no common mode = BUSY",
          "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);

	// A 4:3 default stream and a 16:9 640x360 stream: the smallest mode serving both
	// is 640x480 (640 wide, 4:3 tall), and the 16:9 one gets its centred rows 60..419.
	xrt_stereo_camera_stream_layout lay;
	uint64_t def = v8_start(f, p.camera_id, 0, 0, &lay);
	REQUIRE(def != 0);
	uint64_t wide = v8_start(f, p.camera_id, 640, 360, &lay);
	REQUIRE(wide != 0);
	CHECK(lay.width == 1280);
	CHECK(lay.height == 360);
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	bool running = false;
	for (int i = 0; i < 300 && !running; i++) {
		scm_v8_state st;
		scm_v8_get_state(&st);
		running = st.last_mode_index == 2; // 640x480 (640x360 could not serve the 4:3 stream)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(running);
	std::this_thread::sleep_for(std::chrono::milliseconds(50)); // past any frame of the old mode
	REQUIRE(v8_frame(f, wide, &fi, &slot));
	REQUIRE(v8_frame(f, wide, &fi, &slot));
	CHECK(fi.width == 1280);
	CHECK(fi.height == 360);
	for (uint32_t y : {0u, 180u, 359u}) {
		const uint8_t *row = slot + (size_t)y * fi.row_pitch[0];
		const int want = (int)(20.0 + 100.0 * (y + 60) / 479.0 + 0.5); // source row y + 60, never stretched
		CHECK(row[0] == want);
		CHECK(row[639] == want);
		CHECK(row[640] == want + 120);
	}
	// Its numbers: the default's, scaled by the width, principal point about the centre.
	xrt_stereo_camera_calibration c;
	REQUIRE(scm_calibration_mode(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, 640, 360, &c) == XRT_SUCCESS);
	CHECK(c.eye[0].cy == Catch::Approx(179.5f));

	// 1280x720 (16:9) cannot share a source with the 4:3 stream: no listed mode is
	// 1280 wide AND 4:3 tall -> BUSY at start; the others keep streaming.
	xrt_stereo_camera_stream_request big = v8_req(p.camera_id, 1280, 720);
	uint64_t b = 0;
	REQUIRE(scm_stream_create(f, &big, &b) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, b) == XRT_ERROR_STEREO_CAMERA_BUSY);
	// Alone it is fine.
	REQUIRE(scm_stream_stop(f, def) == XRT_SUCCESS);
	REQUIRE(scm_stream_stop(f, wide) == XRT_SUCCESS);
	CHECK(scm_stream_start(f, b) == XRT_SUCCESS);
	scm_destroy(f);
}

TEST_CASE("spec v8: the controls hold is lost when the holder's frames are withheld", "[stereo_camera_manager][v8]")
{
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	uint64_t a = v8_start(f, p.camera_id, 0, 0, &lay);
	REQUIRE(a != 0);
	xrt_stereo_camera_frame_info fi;
	const uint8_t *slot = nullptr;
	REQUIRE(v8_frame(f, a, &fi, &slot));
	xrt_stereo_camera_controls c{};
	c.valid_controls =
	    XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_MODE | XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE;
	c.focus_mode = XRT_PLUGIN_STEREO_CAMERA_FOCUS_MANUAL;
	c.focus_distance_diopters = 3.0f;
	REQUIRE(scm_set_controls(f, a, &c) == XRT_SUCCESS);
	scm_v8_state st;
	bool applied = false;
	for (int i = 0; i < 300 && !applied; i++) {
		scm_v8_get_state(&st);
		applied = st.last_controls.valid_controls == c.valid_controls;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(applied);
	drain(f, 0);

	// The session locks: frames withheld -> the hold is gone, the source back to its
	// defaults, the client told SUSPENDED; setting controls meanwhile is refused.
	scm_set_session_locked(true);
	bool released = false;
	for (int i = 0; i < 300 && !released; i++) {
		scm_v8_get_state(&st);
		released = st.last_controls.valid_controls == 0;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(released);
	xrt_stereo_camera_event ev;
	bool suspended = false;
	while (scm_poll_event(f, &ev)) {
		suspended |=
		    ev.kind == XRT_STEREO_CAMERA_EVENT_CAMERA_STATE && ev.value == XRT_STEREO_CAMERA_STATE_SUSPENDED;
	}
	CHECK(suspended);
	CHECK(scm_set_controls(f, a, &c) == XRT_ERROR_NOT_AUTHORIZED);

	// Unlocked: the stream has no controls until it sets them again.
	scm_set_session_locked(false);
	bool available = false;
	while (scm_poll_event(f, &ev)) {
		available |=
		    ev.kind == XRT_STEREO_CAMERA_EVENT_CAMERA_STATE && ev.value == XRT_STEREO_CAMERA_STATE_AVAILABLE;
	}
	CHECK(available);
	scm_v8_get_state(&st);
	CHECK(st.last_controls.valid_controls == 0);
	CHECK(scm_set_controls(f, a, &c) == XRT_SUCCESS); // re-applied on resume
	scm_destroy(f);
}


namespace {

//! Rotation matrix of a unit quaternion x y z w.
void
quat_to_mat(const float q[4], double m[3][3])
{
	const double x = q[0], y = q[1], z = q[2], w = q[3];
	m[0][0] = 1 - 2 * (y * y + z * z);
	m[0][1] = 2 * (x * y - z * w);
	m[0][2] = 2 * (x * z + y * w);
	m[1][0] = 2 * (x * y + z * w);
	m[1][1] = 1 - 2 * (x * x + z * z);
	m[1][2] = 2 * (y * z - x * w);
	m[2][0] = 2 * (x * z - y * w);
	m[2][1] = 2 * (y * z + x * w);
	m[2][2] = 1 - 2 * (x * x + y * y);
}

} // namespace

TEST_CASE("spec v8: rightFromLeft is the right camera's pose in the left frame", "[stereo_camera_manager][v8]")
{
	// The plug-in gives OpenCV x_R = R x_L + T: R = 5 deg about +y, T = (-50, 0, 0) mm
	// (the right lens 50 mm to the right of the left one, as on the tablet).
	const double yaw = 5.0, a = yaw * 3.14159265358979323846 / 180.0;
	const double R[3][3] = {{std::cos(a), 0, std::sin(a)}, {0, 1, 0}, {-std::sin(a), 0, std::cos(a)}};
	const double T[3] = {-0.050, 0.0, 0.0}; // metres
	scm_v8_set_yaw(yaw);
	scm_fixture *f = scm_create_v8_plugin();
	scm_v8_set_yaw(0.0);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	xrt_stereo_camera_calibration c;
	REQUIRE(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_SUCCESS);

	// The right camera's centre in the left frame: C = -R^T T = 50 mm (cos a, 0, sin a): +x.
	CHECK(c.position[0] == Catch::Approx(0.050 * std::cos(a)).margin(1e-6));
	CHECK(c.position[1] == Catch::Approx(0.0).margin(1e-6));
	CHECK(c.position[2] == Catch::Approx(0.050 * std::sin(a)).margin(1e-6));
	// orientation = R^T: a -5 deg turn about +y.
	CHECK(c.orientation[0] == Catch::Approx(0.0).margin(1e-6));
	CHECK(c.orientation[1] == Catch::Approx(-std::sin(a / 2)).margin(1e-6));
	CHECK(c.orientation[2] == Catch::Approx(0.0).margin(1e-6));
	CHECK(c.orientation[3] == Catch::Approx(std::cos(a / 2)).margin(1e-6));

	// The two equations of the header agree with OpenCV for an arbitrary point:
	// x_R = R_q^T (x_L - C) == R x_L + T, and x_L = R_q x_R + C.
	double Rq[3][3];
	quat_to_mat(c.orientation, Rq);
	const double xl[3] = {0.3, -0.2, 1.7};
	for (int i = 0; i < 3; i++) {
		double cv = T[i], pose = 0.0;
		for (int j = 0; j < 3; j++) {
			cv += R[i][j] * xl[j];
			pose += Rq[j][i] * (xl[j] - c.position[j]);
		}
		CHECK(pose == Catch::Approx(cv).margin(1e-6));
	}

	// (A service-rectified pair's RECTIFIED numbers — identity, C = (+baseline, 0, 0) —
	// are pinned by "manager + UVC fake: enumerate and calibration"; this fake is
	// natively rectified, so its RECTIFIED query passes the plug-in's pose through.)
	scm_destroy(f);
}

TEST_CASE("spec v8: the vertical refinement runs for a RAW-only consumer and is exposed", "[stereo_camera_manager][v8]")
{
	// The UVC fake's right eye sits ~2.4 px low; only a RAW stream is started.
	u_stereo_uvc_config cfg = fake_config();
	scm_fixture *f = scm_create(&cfg);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);

	xrt_stereo_camera_refinement r;
	REQUIRE(scm_refinement(f, p.camera_id, &r) == XRT_SUCCESS);
	CHECK((r.flags & XRT_STEREO_CAMERA_REFINEMENT_VALID) == 0); // nothing measured yet
	CHECK(r.offset == 0.0f);
	CHECK(r.rect_rotation[0][3] == 1.0f);
	CHECK(r.rect_rotation[1][3] == 1.0f);

	xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id = 0;
	REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);

	const int64_t t_end = os_monotonic_get_ns() + 10ll * 1000 * 1000 * 1000;
	uint32_t first_gen = UINT32_MAX, last_gen = 0;
	double last_dy = 0.0;
	bool valid = false;
	while (os_monotonic_get_ns() < t_end) {
		bool ready = false;
		xrt_stereo_camera_frame_info fi;
		const uint8_t *slot = nullptr;
		REQUIRE(scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS);
		if (!ready) {
			os_nanosleep(5 * 1000 * 1000);
			continue;
		}
		CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RAW);
		if (first_gen == UINT32_MAX) {
			first_gen = fi.calibration_generation;
		}
		last_gen = fi.calibration_generation;
		size_t blocks = 0;
		last_dy = row_offset(slot + fi.plane_offset[0], fi.row_pitch[0], 640, 480, &blocks);
		REQUIRE(scm_refinement(f, p.camera_id, &r) == XRT_SUCCESS);
		if ((r.flags & XRT_STEREO_CAMERA_REFINEMENT_VALID) != 0 && r.updates >= 1 && last_gen != first_gen) {
			valid = true;
			break;
		}
	}
	std::printf(
	    "[manager v8 refinement] valid %d: D = %+.6f %+.6f y (= %+.3f px at f %.2f, %ux%u), residual %+.3f px, "
	    "%u matches, %u windows, %u updates; generation %u -> %u; RAW frame dy %+.3f px\n",
	    (int)valid, r.offset, r.slope, r.offset * r.focal_px, r.focal_px, r.eye_width, r.eye_height, r.residual_px,
	    r.matches, r.windows, r.updates, first_gen, last_gen, last_dy);
	REQUIRE(valid);
	// The correction a RAW consumer applies: right minus left, normalised; ~2.4 px at the measured f.
	CHECK(r.offset * r.focal_px == Catch::Approx(2.4).margin(0.35));
	CHECK(std::fabs(r.slope) < 0.01);
	CHECK(r.eye_width == 640);
	CHECK(r.eye_height == 480);
	CHECK(r.focal_px > 0.0f);
	CHECK(r.matches >= 50);
	CHECK(r.windows >= 1);
	// A nominal parallel pair: the rectifying rotations are identity.
	for (int e = 0; e < 2; e++) {
		CHECK(r.rect_rotation[e][3] == Catch::Approx(1.0).margin(1e-6));
	}
	// The RAW frames themselves are untouched: still the device's own misalignment.
	CHECK(last_dy == Catch::Approx(2.4).margin(0.35));

	// From the first correction on the pair has real maps, and (by default) the
	// samples of a RAW-only camera are rectified by the refinement WORKER from a
	// copy of the frame's luma. Its remap must be the corrected rectification:
	// the next fitted windows measure a residual near zero, not the 2.4 px the
	// frames still carry.
	uint64_t rect0 = 0, meas0 = 0, remap0 = 0;
	REQUIRE(scm_rectify_counts(&rect0, &meas0, &remap0));
	const uint32_t windows0 = r.windows;
	const int64_t t_end2 = os_monotonic_get_ns() + 10ll * 1000 * 1000 * 1000;
	bool settled = false;
	while (os_monotonic_get_ns() < t_end2 && !settled) {
		bool ready = false;
		xrt_stereo_camera_frame_info fi;
		const uint8_t *slot = nullptr;
		REQUIRE(scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS);
		if (!ready) {
			os_nanosleep(5 * 1000 * 1000);
			continue;
		}
		REQUIRE(scm_refinement(f, p.camera_id, &r) == XRT_SUCCESS);
		settled = r.windows >= windows0 + 2 && std::fabs(r.residual_px) < 0.3f;
	}
	uint64_t rect1 = 0, meas1 = 0, remap1 = 0;
	REQUIRE(scm_rectify_counts(&rect1, &meas1, &remap1));
	std::printf(
	    "[manager v8 refinement] after the correction: residual %+.3f px over %u windows; camera-thread "
	    "rectifies %llu -> %llu, worker measures %llu -> %llu, worker remaps %llu -> %llu\n",
	    r.residual_px, r.windows, (unsigned long long)rect0, (unsigned long long)rect1, (unsigned long long)meas0,
	    (unsigned long long)meas1, (unsigned long long)remap0, (unsigned long long)remap1);
	CHECK(settled);
	CHECK(r.offset * r.focal_px == Catch::Approx(2.4).margin(0.35)); // the correction held
	if (scm_refine_offthread()) {
		CHECK(remap1 > remap0); // the worker rectified its own samples
		CHECK(rect1 == rect0);  // and the camera thread rectified nothing for them
	} else {
		CHECK(remap1 == remap0); // kill switch: the camera thread's remap, as before
		CHECK(rect1 > rect0);
	}
	CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	scm_destroy(f);
}

/*
 * A plug-in calibration that changes while the service runs
 * (XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_GENERATION).
 */

//! Acquire frames on @p id until @p done returns true or @p ms pass; false = timed out.
template <typename F>
static bool
calib_gen_pump(scm_fixture *f, uint64_t id, int64_t ms, F done)
{
	const int64_t t_end = os_monotonic_get_ns() + ms * 1000 * 1000;
	while (os_monotonic_get_ns() < t_end) {
		bool ready = false;
		xrt_stereo_camera_frame_info fi;
		const uint8_t *slot = nullptr;
		if (scm_acquire(f, id, &ready, &fi, &slot) != XRT_SUCCESS) {
			return false;
		}
		if (!ready) {
			os_nanosleep(5 * 1000 * 1000);
			continue;
		}
		if (done(fi)) {
			return true;
		}
	}
	return false;
}

TEST_CASE("calibration generation: a plug-in calibration change is re-read, rectified and signalled",
          "[stereo_camera_manager][v8][calib_generation]")
{
	scm_v8_set_calib_options(true, true); // service-rectified, generation slot filled
	scm_fixture *f = scm_create_v8_plugin();
	scm_v8_set_calib_options(false, false);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p0;
	REQUIRE(scm_properties(f, 0, &p0) == XRT_SUCCESS);
	xrt_stereo_camera_calibration c;
	REQUIRE(scm_calibration(f, p0.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_SUCCESS);
	CHECK(c.position[0] == Catch::Approx(0.050).margin(1e-6));
	REQUIRE(scm_calibration(f, p0.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, &c) == XRT_SUCCESS);
	CHECK(c.position[0] == Catch::Approx(0.050).margin(1e-4));

	xrt_stereo_camera_stream_request req = {p0.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id = 0;
	REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);

	uint32_t gen0 = 0;
	REQUIRE(calib_gen_pump(f, id, 3000, [&](const xrt_stereo_camera_frame_info &fi) {
		gen0 = fi.calibration_generation;
		return fi.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED;
	}));
	// No change: the generation is asked (cheaply) but nothing is re-read.
	const uint32_t reads0 = scm_v8_calib_gen_reads();
	CHECK_FALSE(calib_gen_pump(
	    f, id, 600, [&](const xrt_stereo_camera_frame_info &fi) { return fi.calibration_generation != gen0; }));
	CHECK(scm_v8_calib_gen_reads() > reads0);
	CHECK(scm_v8_calib_gen_reads() - reads0 <= 4); // at most every 250 ms, never per frame (5 ms)

	// The source switches to a 60 mm calibration and moves its generation.
	scm_v8_set_calibration(60.0, true);
	bool seen = false;
	REQUIRE(calib_gen_pump(f, id, 3000, [&](const xrt_stereo_camera_frame_info &fi) {
		if (fi.calibration_generation == gen0) {
			return false;
		}
		xrt_stereo_camera_calibration raw;
		if (scm_calibration(f, p0.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &raw) != XRT_SUCCESS) {
			return false;
		}
		seen = std::fabs(raw.position[0] - 0.060) < 1e-6;
		CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
		return seen;
	}));
	CHECK(seen);
	REQUIRE(scm_calibration(f, p0.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, &c) == XRT_SUCCESS);
	CHECK(c.position[0] == Catch::Approx(0.060).margin(1e-4)); // the rebuilt rectifier
	// Same camera: id, persistentId and the stream are untouched.
	xrt_stereo_camera_properties p1;
	REQUIRE(scm_properties(f, 0, &p1) == XRT_SUCCESS);
	CHECK(p1.camera_id == p0.camera_id);
	CHECK(std::string(p1.persistent_id) == std::string(p0.persistent_id));
	CHECK(scm_count(f) == 1);
	CHECK(calib_gen_pump(f, id, 1000, [](const xrt_stereo_camera_frame_info &) { return true; }));

	CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	scm_destroy(f);
}

TEST_CASE("calibration generation: without the slot the registered calibration stays",
          "[stereo_camera_manager][v8][calib_generation]")
{
	scm_v8_set_calib_options(true, false); // service-rectified, NO generation slot
	scm_fixture *f = scm_create_v8_plugin();
	scm_v8_set_calib_options(false, false);
	REQUIRE(f != nullptr);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id = 0;
	REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);
	REQUIRE(calib_gen_pump(f, id, 3000, [](const xrt_stereo_camera_frame_info &) { return true; }));
	scm_v8_set_calibration(60.0, true);
	calib_gen_pump(f, id, 800, [](const xrt_stereo_camera_frame_info &) { return false; });
	xrt_stereo_camera_calibration c;
	REQUIRE(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_SUCCESS);
	CHECK(c.position[0] == Catch::Approx(0.050).margin(1e-6));
	CHECK(scm_v8_calib_gen_reads() == 0);
	CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	scm_destroy(f);
}

/*
 * Where a calibration comes from (XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_SOURCE).
 */

//! RAW and RECTIFIED calibration sources of @p camera_id (UINT32_MAX = the query failed).
static void
calib_sources(scm_fixture *f, uint64_t camera_id, uint32_t *raw, uint32_t *rect)
{
	xrt_stereo_camera_calibration c;
	*raw = scm_calibration(f, camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_SUCCESS ? c.source : UINT32_MAX;
	*rect = scm_calibration(f, camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, &c) == XRT_SUCCESS ? c.source
	                                                                                             : UINT32_MAX;
}

TEST_CASE("calibration source: reported for RAW and RECTIFIED, re-read with the numbers on a generation change",
          "[stereo_camera_manager][v8][calib_generation][calib_source]")
{
	scm_v8_set_calib_options(true, true); // service-rectified, generation slot filled
	scm_v8_set_calib_source(XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY, false);
	scm_fixture *f = scm_create_v8_plugin();
	scm_v8_set_calib_options(false, false);
	REQUIRE(f != nullptr);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	uint32_t raw = 0, rect = 0;
	calib_sources(f, p.camera_id, &raw, &rect);
	CHECK(raw == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY);
	CHECK(rect == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY); // the rectified numbers derive from it
	// A mode-sized query carries it too.
	xrt_stereo_camera_calibration cm;
	REQUIRE(scm_calibration_mode(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, 160, 120, &cm) == XRT_SUCCESS);
	CHECK(cm.source == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY);

	xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id = 0;
	REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);
	uint32_t gen0 = 0;
	REQUIRE(calib_gen_pump(f, id, 3000, [&](const xrt_stereo_camera_frame_info &fi) {
		gen0 = fi.calibration_generation;
		return true;
	}));

	// A source change WITHOUT a generation move is not seen (the generation is the signal).
	scm_v8_set_calib_source(XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_MEASURED, false);
	calib_gen_pump(f, id, 400, [](const xrt_stereo_camera_frame_info &) { return false; });
	calib_sources(f, p.camera_id, &raw, &rect);
	CHECK(raw == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY);

	// The served record replaces the factory block: new numbers, new source, generation moved.
	scm_v8_set_calibration(60.0, true);
	REQUIRE(calib_gen_pump(
	    f, id, 3000, [&](const xrt_stereo_camera_frame_info &fi) { return fi.calibration_generation != gen0; }));
	calib_sources(f, p.camera_id, &raw, &rect);
	CHECK(raw == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_MEASURED);
	CHECK(rect == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_MEASURED);
	xrt_stereo_camera_calibration c;
	REQUIRE(scm_calibration(f, p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW, &c) == XRT_SUCCESS);
	CHECK(c.position[0] == Catch::Approx(0.060).margin(1e-6)); // fetched together with the numbers

	// A source the runtime does not know reads UNKNOWN (also after a change).
	scm_v8_set_calib_source(7, false);
	uint32_t gen1 = 0;
	REQUIRE(calib_gen_pump(f, id, 3000, [&](const xrt_stereo_camera_frame_info &fi) {
		gen1 = fi.calibration_generation;
		return true;
	}));
	scm_v8_set_calibration(60.0, true);
	REQUIRE(calib_gen_pump(
	    f, id, 3000, [&](const xrt_stereo_camera_frame_info &fi) { return fi.calibration_generation != gen1; }));
	calib_sources(f, p.camera_id, &raw, &rect);
	CHECK(raw == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_UNKNOWN);
	CHECK(rect == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_UNKNOWN);

	CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	scm_destroy(f);
	scm_v8_set_calib_source(XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY, false);
}

TEST_CASE("calibration source: a plug-in built before the field reads UNKNOWN",
          "[stereo_camera_manager][v8][calib_source]")
{
	scm_v8_set_calib_options(true, false);
	scm_v8_set_calib_source(XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_MEASURED, true); // never written
	scm_fixture *f = scm_create_v8_plugin();
	scm_v8_set_calib_options(false, false);
	scm_v8_set_calib_source(XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY, false);
	REQUIRE(f != nullptr);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	uint32_t raw = 0, rect = 0;
	calib_sources(f, p.camera_id, &raw, &rect);
	CHECK(raw == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_UNKNOWN);
	CHECK(rect == XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_UNKNOWN);
	scm_destroy(f);
}

TEST_CASE("refinement samples of a RAW-only camera never rectify on the camera thread",
          "[stereo_camera_manager][v8][refine_offthread]")
{
	// A calibrated pair the SERVICE rectifies (real maps from the first frame), one RAW stream.
	scm_v8_set_calib_options(true, false);
	scm_fixture *f = scm_create_v8_plugin();
	scm_v8_set_calib_options(false, false);
	REQUIRE(f != nullptr);
	REQUIRE(scm_count(f) == 1);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	uint64_t rect0 = 0, meas0 = 0, remap0 = 0;
	REQUIRE(scm_rectify_counts(&rect0, &meas0, &remap0));

	xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                        XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id = 0;
	REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);

	// The estimator is due at once and every 250 ms while it settles: >= 3 samples in 1.2 s.
	uint32_t frames = 0;
	uint64_t rect1 = 0, meas1 = 0, remap1 = 0;
	calib_gen_pump(f, id, 4000, [&](const xrt_stereo_camera_frame_info &fi) {
		CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RAW);
		frames++;
		return scm_rectify_counts(&rect1, &meas1, &remap1) && meas1 >= meas0 + 3;
	});
	REQUIRE(scm_rectify_counts(&rect1, &meas1, &remap1));
	std::printf(
	    "[manager refine offthread] %u RAW frames; camera-thread rectifies %llu, worker measures %llu, "
	    "worker remaps %llu (off-thread %d)\n",
	    frames, (unsigned long long)(rect1 - rect0), (unsigned long long)(meas1 - meas0),
	    (unsigned long long)(remap1 - remap0), (int)scm_refine_offthread());
	CHECK(frames > 0);
	CHECK(meas1 >= meas0 + 3);
	if (scm_refine_offthread()) {
		CHECK(rect1 == rect0);                   // not one frame rectified on the frame path
		CHECK(remap1 - remap0 == meas1 - meas0); // every sample was the worker's
	} else {
		CHECK(rect1 - rect0 >= meas1 - meas0); // kill switch: one whole-frame remap per sample
		CHECK(remap1 == remap0);
	}

	// A RECTIFIED stream on the same camera: its frames are rectified on the camera
	// thread as ever, and a sample then reuses that image (no second remap).
	xrt_stereo_camera_stream_request req2 = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED,
	                                         XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                         XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id2 = 0;
	REQUIRE(scm_stream_create(f, &req2, &id2) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id2) == XRT_SUCCESS);
	uint64_t rect2 = 0, meas2 = 0, remap2 = 0;
	calib_gen_pump(f, id, 3000, [&](const xrt_stereo_camera_frame_info &) {
		return scm_rectify_counts(&rect2, &meas2, &remap2) && rect2 >= rect1 + 20 && meas2 >= meas1 + 2;
	});
	REQUIRE(scm_rectify_counts(&rect2, &meas2, &remap2));
	CHECK(rect2 >= rect1 + 20);
	CHECK(meas2 >= meas1 + 2);
	CHECK(remap2 <= remap1 + 1); // at most the one sample that was in flight when the stream started

	CHECK(scm_stream_destroy(f, id2) == XRT_SUCCESS);
	CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	scm_destroy(f);
}


/*
 *
 * Spec v9 §5.10: GPU-buffer frame delivery, against the fake GPU-frame source
 * (scm_create_gpu: opaque buffers, fake fences, fake manager ops). Check
 * numbers are §5.10.9's.
 *
 */

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kAhb = XRT_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER;
constexpr uint32_t kShm = XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY;

xrt_stereo_camera_stream_request
greq(uint64_t cam,
     uint32_t transport,
     uint32_t output = XRT_STEREO_CAMERA_OUTPUT_RAW,
     float rate = 0.0f,
     uint32_t w = 0,
     uint32_t h = 0)
{
	xrt_stereo_camera_stream_request r{};
	r.camera_id = cam;
	r.output = output;
	r.format = XRT_STEREO_CAMERA_FORMAT_NV12;
	r.transport = transport;
	r.max_frame_rate = rate;
	r.eye_width = w;
	r.eye_height = h;
	return r;
}

uint64_t
gcam(scm_fixture *f)
{
	xrt_stereo_camera_properties p{};
	REQUIRE(scm_c_properties(f, 0, 0, &p) == XRT_SUCCESS);
	return p.camera_id;
}

//! Create + start on @p client; returns the stream id (0 on failure).
uint64_t
gstart(scm_fixture *f, int client, const xrt_stereo_camera_stream_request &r)
{
	uint64_t id = 0;
	if (scm_c_stream_create(f, client, &r, &id) != XRT_SUCCESS) {
		return 0;
	}
	return scm_c_stream_start(f, client, id) == XRT_SUCCESS ? id : 0;
}

uint32_t
fallback_of(
    scm_fixture *f, int client, uint64_t id, uint32_t *out_transport = nullptr, uint32_t *out_sections = nullptr)
{
	xrt_stereo_camera_stream_layout lay{};
	uint32_t n = 0;
	REQUIRE(scm_c_layout(f, client, id, &lay, &n) == XRT_SUCCESS);
	if (out_transport != nullptr) {
		*out_transport = lay.transport;
	}
	if (out_sections != nullptr) {
		*out_sections = n;
	}
	return XRT_STEREO_CAMERA_HWBUF_INFO_FALLBACK(lay.hwbuf_info);
}

struct GpuFrame
{
	xrt_stereo_camera_frame_info fi{};
	xrt_stereo_camera_gpu_frame_info g{};
	void *buf[2] = {nullptr, nullptr};
	uint32_t sent = 0;
};

//! Acquire the next GPU frame of @p id (polls up to 2 s). Returns the last result.
xrt_result_t
gacquire(scm_fixture *f, int client, uint64_t id, GpuFrame *out, int timeout_ms = 2000)
{
	const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
	xrt_result_t xret = XRT_SUCCESS;
	do {
		bool ready = false;
		*out = GpuFrame{};
		xret = scm_c_gpu_acquire(f, client, id, &ready, &out->fi, &out->g, out->buf, &out->sent);
		if (xret != XRT_SUCCESS || ready) {
			return xret == XRT_SUCCESS && !ready ? XRT_TIMEOUT : xret;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	} while (Clock::now() < end);
	return XRT_TIMEOUT;
}

bool
ring_frame(scm_fixture *f, int client, uint64_t id, xrt_stereo_camera_frame_info *fi, int timeout_ms = 2000)
{
	const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
	do {
		bool ready = false;
		if (scm_c_ring_acquire(f, client, id, &ready, fi) == XRT_SUCCESS && ready) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	} while (Clock::now() < end);
	return false;
}

template <typename P>
bool
wait_until(P pred, int timeout_ms = 2000)
{
	const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
	while (!pred()) {
		if (Clock::now() >= end) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return true;
}

scm_gpu_stats
gstats()
{
	scm_gpu_stats s{};
	scm_gpu_get_stats(&s);
	return s;
}

//! The ended reasons queued for @p client's stream @p id.
std::vector<uint32_t>
ended_reasons(scm_fixture *f, int client, uint64_t id, std::vector<uint32_t> *out_states = nullptr)
{
	std::vector<uint32_t> r;
	xrt_stereo_camera_event ev{};
	while (scm_c_poll_event(f, client, &ev)) {
		if (ev.kind == XRT_STEREO_CAMERA_EVENT_STREAM_ENDED && ev.stream_id == id) {
			r.push_back(ev.value);
		}
		if (ev.kind == XRT_STEREO_CAMERA_EVENT_CAMERA_STATE && out_states != nullptr) {
			out_states->push_back(ev.value);
		}
	}
	return r;
}

//! Eye @p e of a GPU frame: its eyeRect of the buffer, turned clockwise by eyeRotation.
std::vector<uint8_t>
gpu_eye(const GpuFrame &gf, int e, uint32_t *out_w, uint32_t *out_h)
{
	std::vector<uint8_t> buf(1024 * 1024);
	uint32_t bw = 0, bh = 0;
	REQUIRE(scm_gpu_buffer_y(gf.buf[e], &bw, &bh, buf.data(), buf.size()));
	const int32_t *r = gf.g.eye_rect[e];
	const uint32_t rw = (uint32_t)r[2], rh = (uint32_t)r[3];
	REQUIRE((uint32_t)r[0] + rw <= bw);
	REQUIRE((uint32_t)r[1] + rh <= bh);
	const uint32_t rot = gf.g.eye_rotation;
	const bool turned = rot == 90 || rot == 270;
	const uint32_t ow = turned ? rh : rw, oh = turned ? rw : rh;
	std::vector<uint8_t> out((size_t)ow * oh);
	auto in = [&](uint32_t u, uint32_t v) { return buf[(size_t)(r[1] + v) * bw + r[0] + u]; };
	for (uint32_t y = 0; y < oh; y++) {
		for (uint32_t x = 0; x < ow; x++) {
			uint8_t px = 0;
			switch (rot) {
			case 90: px = in(y, rh - 1 - x); break;
			case 180: px = in(rw - 1 - x, rh - 1 - y); break;
			case 270: px = in(rw - 1 - y, x); break;
			default: px = in(x, y); break;
			}
			out[(size_t)y * ow + x] = px;
		}
	}
	*out_w = ow;
	*out_h = oh;
	return out;
}

//! Eye @p e of the ring frame client 0 last acquired (scm_stream_map + scm_acquire).
std::vector<uint8_t>
ring_eye(const uint8_t *slot, const xrt_stereo_camera_frame_info &fi, int e)
{
	const uint32_t ew = fi.width / 2;
	std::vector<uint8_t> out((size_t)ew * fi.height);
	for (uint32_t y = 0; y < fi.height; y++) {
		memcpy(&out[(size_t)y * ew], slot + fi.plane_offset[0] + (size_t)y * fi.row_pitch[0] + (size_t)e * ew,
		       ew);
	}
	return out;
}

} // namespace

TEST_CASE("spec v9 #2: discovery — the transport bit only with switch, slots, platform, caps",
          "[stereo_camera_manager][v9]")
{
	struct Case
	{
		const char *what;
		scm_gpu_options o;
		bool offered;
	};
	std::vector<Case> cases;
	cases.push_back({"all present", {}, true});
	{
		scm_gpu_options o{};
		o.kill_switch = -1;
		cases.push_back({"kill switch off", o, false});
	}
	{
		scm_gpu_options o{};
		o.no_slots = true;
		cases.push_back({"plug-in without the §9c slots", o, false});
	}
	{
		scm_gpu_options o{};
		o.no_platform = true;
		cases.push_back({"platform without hardware buffers", o, false});
	}
	{
		scm_gpu_options o{};
		o.cam_flags_set = true;
		o.cam_flags = XRT_PLUGIN_STEREO_CAMERA_MONOCHROME | XRT_PLUGIN_STEREO_CAMERA_CALIBRATED;
		cases.push_back({"monochrome camera", o, false});
	}
	{
		scm_gpu_options o{};
		o.max_frames_out = 5; // one grant needs 2 held + 2 pending releases + 1 pending + 1 camera thread
		cases.push_back({"budget below one grant", o, false});
	}
	{
		scm_gpu_options o{};
		o.gpu_flags_set = true;
		o.gpu_flags = 0;
		cases.push_back({"caps without GPU_PAIRS", o, false});
	}
	for (const Case &c : cases) {
		INFO(c.what);
		scm_fixture *f = scm_create_gpu(&c.o);
		REQUIRE(f != nullptr);
		xrt_stereo_camera_properties p{};
		REQUIRE(scm_c_properties(f, 0, 0, &p) == XRT_SUCCESS);
		const bool bit = (p.supported_transports & XRT_STEREO_CAMERA_BIT(kAhb)) != 0;
		CHECK(bit == c.offered);
		if (c.offered) {
			CHECK(XRT_STEREO_CAMERA_HWBUF_CAPS_OUTPUTS(p.hwbuf_caps) ==
			      XRT_STEREO_CAMERA_BIT(XRT_STEREO_CAMERA_OUTPUT_RAW));
			CHECK(XRT_STEREO_CAMERA_HWBUF_CAPS_MAX_HELD(p.hwbuf_caps) == 2);
		} else {
			CHECK(p.hwbuf_caps == 0); // the capability struct stays untouched
		}
		scm_destroy(f);
	}
	// The pure rule (tracking-shared needs KEEPS_TRACKING).
	const uint32_t trk = XRT_PLUGIN_STEREO_CAMERA_SHARED_WITH_EYE_TRACKING;
	CHECK_FALSE(
	    ipc_server_stereo_camera_gpu_eligible(true, true, true, trk, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS, 8, 2));
	CHECK(ipc_server_stereo_camera_gpu_eligible(
	    true, true, true, trk, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS | XRT_PLUGIN_STEREO_CAMERA_GPU_KEEPS_TRACKING, 8,
	    2));
	// §5.10.3 (revised): maxHeld 2 + pending-release allowance 2 + 1 pending + 1 camera thread = 6 ...
	CHECK(ipc_server_stereo_camera_gpu_eligible(true, true, true, 0, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS, 6, 2));
	CHECK_FALSE(
	    ipc_server_stereo_camera_gpu_eligible(true, true, true, 0, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS, 5, 2));
	// ... + 1 for the refinement's read when the buffers are CPU-mappable (§5.10.5).
	const uint32_t map = XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS | XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE;
	CHECK(ipc_server_stereo_camera_gpu_eligible(true, true, true, 0, map, 7, 2));
	CHECK_FALSE(ipc_server_stereo_camera_gpu_eligible(true, true, true, 0, map, 6, 2));
	CHECK_FALSE(
	    ipc_server_stereo_camera_gpu_eligible(false, true, true, 0, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS, 8, 2));
	CHECK_FALSE(
	    ipc_server_stereo_camera_gpu_eligible(true, false, true, 0, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS, 8, 2));
	CHECK_FALSE(
	    ipc_server_stereo_camera_gpu_eligible(true, true, false, 0, XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS, 8, 2));
}

TEST_CASE("spec v9 #1: a shared-memory stream on a GPU-capable camera is v8, byte for byte",
          "[stereo_camera_manager][v9]")
{
	std::vector<uint8_t> frames[2];
	for (int run = 0; run < 2; run++) {
		scm_gpu_options o{};
		o.kill_switch = run == 0 ? 1 : -1; // GPU-capable, then not
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		uint64_t id = 0;
		const xrt_stereo_camera_stream_request r = greq(gcam(f), kShm);
		REQUIRE(scm_stream_create(f, &r, &id) == XRT_SUCCESS);
		REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
		xrt_stereo_camera_stream_layout lay{};
		REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);
		CHECK(lay.transport == kShm);
		CHECK(lay.hwbuf_info == 0); // no v9 field written for a stream that did not ask
		xrt_stereo_camera_frame_info fi{};
		const uint8_t *slot = nullptr;
		bool ready = false;
		REQUIRE(wait_until([&] { return scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS && ready; }));
		CHECK(fi.slot != UINT32_MAX);
		const size_t n = (size_t)fi.row_pitch[0] * fi.height * 3 / 2;
		frames[run].assign(slot, slot + n);
		CHECK(gstats().delivery == 0); // never asked for GPU delivery
		CHECK(gstats().set_delivery_calls == 0);
		scm_destroy(f);
	}
	const bool identical = frames[0] == frames[1]; // (a bool: Catch2 would print 100 KB)
	CHECK(identical);
}

TEST_CASE("spec v9 #3: every fallback reason at start, the stream then on the ring", "[stereo_camera_manager][v9]")
{
	struct Case
	{
		const char *what;
		scm_gpu_options o;
		uint32_t output;
		uint32_t want;
		int setup; //!< 0 none, 1 a SHM stream first, 2 a GPU stream of client 1 first, 3 a GPU stream of client
		           //!< 0 first
	};
	scm_gpu_options off{};
	off.kill_switch = -1;
	scm_gpu_options noslots{};
	noslots.no_slots = true;
	scm_gpu_options tight{};
	tight.max_frames_out = 6; // exactly one grant (§5.10.3: 2 + 2 + 1 + 1)
	scm_gpu_options short2{};
	short2.max_frames_out = 10; // one short of two grants (6 + 5): the pending releases count
	const Case cases[] = {
	    {"DISABLED", off, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_HWBUF_FALLBACK_DISABLED, 0},
	    {"SOURCE", noslots, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_HWBUF_FALLBACK_SOURCE, 0},
	    {"OUTPUT", {}, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED, XRT_STEREO_CAMERA_HWBUF_FALLBACK_OUTPUT, 0},
	    {"CPU_CONSUMER", {}, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_HWBUF_FALLBACK_CPU_CONSUMER, 1},
	    {"OTHER_CLIENT", {}, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_HWBUF_FALLBACK_OTHER_CLIENT, 2},
	    {"BUDGET", tight, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_HWBUF_FALLBACK_BUDGET, 3},
	    {"BUDGET (second grant)", short2, XRT_STEREO_CAMERA_OUTPUT_RAW, XRT_STEREO_CAMERA_HWBUF_FALLBACK_BUDGET, 3},
	};
	for (const Case &c : cases) {
		INFO(c.what);
		scm_fixture *f = scm_create_gpu(&c.o);
		REQUIRE(f != nullptr);
		const uint64_t cam = gcam(f);
		uint64_t first = 0;
		if (c.setup == 1) {
			first = gstart(f, 1, greq(cam, kShm));
		} else if (c.setup == 2) {
			first = gstart(f, 1, greq(cam, kAhb));
		} else if (c.setup == 3) {
			first = gstart(f, 0, greq(cam, kAhb));
		}
		if (c.setup != 0) {
			REQUIRE(first != 0);
		}
		const uint64_t id = gstart(f, 0, greq(cam, kAhb, c.output)); // never fails because of the transport
		REQUIRE(id != 0);
		uint32_t transport = 0, sections = 0;
		CHECK(fallback_of(f, 0, id, &transport, &sections) == c.want);
		CHECK(transport == kShm);
		CHECK(sections == 1);
		xrt_stereo_camera_stream_layout lay{};
		uint32_t n = 0;
		REQUIRE(scm_c_layout(f, 0, id, &lay, &n) == XRT_SUCCESS);
		CHECK(XRT_STEREO_CAMERA_HWBUF_INFO_MAX_HELD(lay.hwbuf_info) == 0);
		xrt_stereo_camera_frame_info fi{};
		CHECK(ring_frame(f, 0, id, &fi));
		// The hardware-buffer acquire on it reports "not granted", holds nothing.
		GpuFrame gf;
		bool ready = true;
		CHECK(scm_c_gpu_acquire(f, 0, id, &ready, &gf.fi, &gf.g, gf.buf, &gf.sent) == XRT_SUCCESS);
		CHECK(gf.g.granted == 0);
		CHECK_FALSE(ready);
		scm_destroy(f);
	}
}

TEST_CASE("spec v9 #3/#5/#4: a granted stream — wake only, LIMIT_REACHED, releases, no ring acquire",
          "[stereo_camera_manager][v9]")
{
	scm_gpu_options o{};
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t id = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(id != 0);
	uint32_t transport = 0, sections = 9;
	CHECK(fallback_of(f, 0, id, &transport, &sections) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
	CHECK(transport == kAhb);
	CHECK(sections == 0); // no section ...
	uint32_t wakes = 0;
	CHECK(scm_c_wake(f, 0, id, &wakes) == XRT_SUCCESS);
	CHECK(wakes == 1); // ... the wake handle only
	xrt_stereo_camera_stream_layout lay{};
	uint32_t n = 0;
	REQUIRE(scm_c_layout(f, 0, id, &lay, &n) == XRT_SUCCESS);
	CHECK(XRT_STEREO_CAMERA_HWBUF_INFO_MAX_HELD(lay.hwbuf_info) == 2);
	CHECK(lay.slot_count == 0);

	GpuFrame a, b;
	REQUIRE(gacquire(f, 0, id, &a) == XRT_SUCCESS);
	CHECK(a.g.granted == 1);
	CHECK(a.fi.slot == UINT32_MAX);
	CHECK(a.fi.row_pitch[0] == 0);
	CHECK(a.fi.format == XRT_STEREO_CAMERA_FORMAT_NV12);
	CHECK(a.fi.width == 640);
	CHECK(a.fi.height == 240);
	CHECK(a.g.buffer_set_id != 0);
	CHECK(a.g.ycbcr_model == 1);
	CHECK(a.g.ycbcr_range == 1);

	// #4: the ring acquire on a granted stream is refused and holds nothing.
	bool ready = true;
	xrt_stereo_camera_frame_info fi{};
	CHECK(scm_c_ring_acquire(f, 0, id, &ready, &fi) == XRT_ERROR_INPUT_UNSUPPORTED);
	CHECK_FALSE(ready);

	REQUIRE(gacquire(f, 0, id, &b) == XRT_SUCCESS);
	CHECK(b.fi.frame_index > a.fi.frame_index);
	// #5: maxHeldFrames held -> LIMIT_REACHED.
	GpuFrame c;
	CHECK(gacquire(f, 0, id, &c, 100) == XRT_ERROR_CLIENT_LIMIT_REACHED);
	// Out of order, then double: success no-ops.
	CHECK(scm_c_gpu_release(f, 0, id, b.fi.frame_index, -1) == XRT_SUCCESS);
	CHECK(scm_c_gpu_release(f, 0, id, b.fi.frame_index, -1) == XRT_SUCCESS);
	// An index this stream never held: an error.
	CHECK(scm_c_gpu_release(f, 0, id, 0x7fffffffull, -1) == XRT_ERROR_INPUT_UNSUPPORTED);
	REQUIRE(gacquire(f, 0, id, &c) == XRT_SUCCESS); // room again
	CHECK(gacquire(f, 0, id, &b, 100) == XRT_ERROR_CLIENT_LIMIT_REACHED);
	// §5.10.3 (revised 2026-12-04): a frame released behind an unsignalled fence is
	// NOT held — the next acquire succeeds; the fence still keeps the frame out.
	const int pend = scm_gpu_fence_new(false);
	REQUIRE(scm_c_gpu_release(f, 0, id, c.fi.frame_index, pend) == XRT_SUCCESS);
	REQUIRE(gacquire(f, 0, id, &b) == XRT_SUCCESS);
	CHECK(scm_gpu_frame_out(c.fi.frame_index));
	scm_gpu_fence_signal(pend);
	REQUIRE(wait_until([&] { return !scm_gpu_fence_is_open(pend); })); // the reclaim thread took it back
	CHECK(wait_until([&] { return !scm_gpu_frame_out(c.fi.frame_index); }));
	REQUIRE(scm_c_gpu_release(f, 0, id, b.fi.frame_index, -1) == XRT_SUCCESS);
	REQUIRE(gacquire(f, 0, id, &c) == XRT_SUCCESS);
	// Stop reclaims; releases of the reclaimed frames succeed.
	REQUIRE(scm_c_stream_stop(f, 0, id) == XRT_SUCCESS);
	CHECK(scm_c_gpu_release(f, 0, id, a.fi.frame_index, -1) == XRT_SUCCESS);
	CHECK(scm_c_gpu_release(f, 0, id, c.fi.frame_index, -1) == XRT_SUCCESS);
	CHECK(wait_until([] { return gstats().out == 0; }));

	// A shared-memory stream: FEATURE_NOT_SUPPORTED.
	const uint64_t shm = gstart(f, 0, greq(cam, kShm));
	REQUIRE(shm != 0);
	CHECK(scm_c_gpu_release(f, 0, shm, 1, -1) == XRT_ERROR_FEATURE_NOT_SUPPORTED);
	scm_destroy(f);
	const scm_gpu_stats st = gstats();
	CHECK(st.double_releases == 0);
	CHECK(st.unknown_releases == 0);
	CHECK(st.close_with_out == 0);
	CHECK(scm_gpu_buffer_refs() == 0);
}

TEST_CASE("spec v9 #6: the budget holds against an adversarial client, at the source's rate",
          "[stereo_camera_manager][v9]")
{
	// The test steps the source. "At the source's rate" is then exact: the camera
	// thread must come back to the source after every frame by itself; if it ever
	// waited on this client (a release, a fence the client signals later in the
	// loop), the step below would not complete.
	scm_gpu_options o{};
	o.max_frames_out = 11; // two grants exactly: (2 + 2 + 1) x 2 + 1 (§5.10.3)
	o.fences = true;
	o.stepped = true;
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t hog = gstart(f, 0, greq(cam, kAhb));   // holds its maximum, never releases
	const uint64_t chaos = gstart(f, 0, greq(cam, kAhb)); // releases at random, some fences late
	REQUIRE(hog != 0);
	REQUIRE(chaos != 0);
	CHECK(fallback_of(f, 0, chaos) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
	REQUIRE(wait_until([] { return gstats().delivery == 1; }));
	GpuFrame h;
	REQUIRE(scm_gpu_step(1, 5000));
	REQUIRE(gacquire(f, 0, hog, &h, 0) == XRT_SUCCESS);
	REQUIRE(scm_gpu_step(1, 5000));
	REQUIRE(gacquire(f, 0, hog, &h, 0) == XRT_SUCCESS);
	uint32_t rng = 12345;
	auto rnd = [&] { return rng = rng * 1103515245u + 12345u, (rng >> 16) & 0x7fff; };
	std::vector<uint64_t> held;
	std::vector<int> late;
	const scm_gpu_stats before = gstats();
	constexpr int kFrames = 120;
	for (int i = 0; i < kFrames; i++) {
		REQUIRE(scm_gpu_step(1, 5000)); // the camera is back at the source by itself
		GpuFrame g;
		bool ready = false;
		const xrt_result_t x = scm_c_gpu_acquire(f, 0, chaos, &ready, &g.fi, &g.g, g.buf, &g.sent);
		if (x == XRT_SUCCESS && ready) {
			held.push_back(g.fi.frame_index);
			uint32_t mask = 0, cnt = 0;
			int fds[2] = {-1, -1};
			CHECK(scm_c_gpu_fences(f, 0, chaos, g.fi.frame_index, &mask, fds, &cnt) == XRT_SUCCESS);
			CHECK(mask == 3u);
		}
		if (!held.empty() && rnd() % 3 == 0) {
			const size_t k = rnd() % held.size();
			int fd = -1;
			if (rnd() % 2 == 0) {
				fd = scm_gpu_fence_new(false);
				late.push_back(fd);
			}
			CHECK(scm_c_gpu_release(f, 0, chaos, held[k], fd) == XRT_SUCCESS);
			held.erase(held.begin() + (long)k);
		}
		while (late.size() > 1) { // fences signal a little later, never > 1 s
			scm_gpu_fence_signal(late.front());
			late.erase(late.begin());
		}
		const scm_gpu_stats s = gstats();
		CHECK(s.out <= 11u);
	}
	const scm_gpu_stats after = gstats();
	CHECK(after.max_out_seen <= 11u);
	CHECK(after.out_over_budget == 0);
	CHECK(after.starved == 0);
	// The source kept its rate: every frame the test released was emitted.
	CHECK(after.emitted - before.emitted == (uint64_t)kFrames);
	for (int fd : late) {
		scm_gpu_fence_signal(fd);
	}
	// The client dies: every frame comes back.
	scm_c_disconnect(f, 0);
	CHECK(wait_until([] { return gstats().out == 0; }));
	scm_destroy(f);
	scm_fence_stats fs{};
	scm_gpu_fence_stats(&fs);
	CHECK(fs.open == 0);
	CHECK(fs.double_closed == 0);
	CHECK(fs.unknown_closed == 0);
	CHECK(scm_gpu_buffer_refs() == 0);
}

TEST_CASE("spec v9 #7/#8: reclaim + rule 2 on stop, destroy, end, withhold and disconnect",
          "[stereo_camera_manager][v9]")
{
	enum Ev
	{
		STOP,
		DESTROY,
		STOP_ALL,
		LOCK,
		SHARING_OFF,
		FOREGROUND,
		DISCONNECT
	};
	const char *names[] = {"stop",         "destroy",     "consent stop (stop all)",
	                       "session lock", "sharing off", "foreground (front rule)",
	                       "disconnect"};
	for (int ev = STOP; ev <= DISCONNECT; ev++) {
		INFO(names[ev]);
		scm_gpu_options o{};
		o.front_rule = ev == FOREGROUND;
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		// The app keeps weaving until the event (a weave is "live" for 1 s only).
		std::atomic<bool> weaving{ev == FOREGROUND};
		std::thread weaver([&] {
			while (weaving) {
				scm_set_live_weave(f, true);
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
		});
		const uint64_t cam = gcam(f);
		const uint64_t id = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(id != 0);
		GpuFrame a, b;
		REQUIRE(gacquire(f, 0, id, &a) == XRT_SUCCESS);
		REQUIRE(gacquire(f, 0, id, &b) == XRT_SUCCESS);
		const uint64_t set = a.g.buffer_set_id;
		// One held, one released behind a fence not signalled yet.
		const int fence = scm_gpu_fence_new(false);
		REQUIRE(scm_c_gpu_release(f, 0, id, b.fi.frame_index, fence) == XRT_SUCCESS);
		const scm_gpu_stats s0 = gstats();
		const int64_t instant = (int64_t)os_monotonic_get_ns();
		switch (ev) {
		case STOP: REQUIRE(scm_c_stream_stop(f, 0, id) == XRT_SUCCESS); break;
		case DESTROY: REQUIRE(scm_c_stream_destroy(f, 0, id) == XRT_SUCCESS); break;
		case STOP_ALL: CHECK(scm_stop_all() >= 1u); break;
		case LOCK: scm_set_session_locked(true); break;
		case SHARING_OFF: REQUIRE(scm_set_sharing(f, false) == XRT_SUCCESS); break;
		case FOREGROUND:
			weaving = false;
			weaver.join();
			scm_set_live_weave(f, false);
			break;
		case DISCONNECT: scm_c_disconnect(f, 0); break;
		}
		if (weaver.joinable()) {
			weaving = false;
			weaver.join();
		}
		const bool withhold = ev == LOCK || ev == FOREGROUND;
		if (withhold) {
			// #7: the held frame goes back at once; the fenced one only after its fence.
			// "At once": well inside the 1 s release-fence timeout, which would also end the stream.
			CHECK(wait_until([] { return gstats().out == 1; }, 600));
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
			CHECK(gstats().out == 1);
			CHECK(scm_gpu_frame_out(b.fi.frame_index));
			CHECK_FALSE(scm_gpu_frame_out(a.fi.frame_index));
		} else {
			// The source closes (its only stream is gone): every frame goes back
			// BEFORE the close (§9c), the fenced one included (FLAG: §5.10.4's
			// "stays out until the fence signals" yields to "release before close").
			CHECK(wait_until([&] { return gstats().closes > s0.closes; }, 200)); // no linger
			CHECK(gstats().out == 0);
		}
		CHECK(scm_gpu_fence_is_open(fence)); // never closed before it signals, never given to the source
		scm_gpu_fence_signal(fence);
		CHECK(wait_until([] { return gstats().out == 0; }));
		CHECK(wait_until([&] { return !scm_gpu_fence_is_open(fence); }));
		// #8: no frame of the exposed set is written after the instant (one in flight
		// at most; the foreground rule is evaluated through its 250 ms cache).
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		int64_t last = 0;
		const uint64_t w1 = scm_gpu_set_writes(set, &last);
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		CHECK(scm_gpu_set_writes(set, nullptr) == w1);
		const int64_t slack = (ev == FOREGROUND ? 270 : 20) * 1000ll * 1000ll;
		CHECK(last <= instant + slack);
		const scm_gpu_stats s1 = gstats();
		if (withhold) {
			// The source stays open for the withheld stream: the set is retired (CPU delivery).
			CHECK(s1.delivery == 0);
			CHECK(s1.set_delivery_calls > s0.set_delivery_calls);
			CHECK(s1.closes == s0.closes);
		}
		// Releases after the reclaim: success no-ops (not on a destroyed stream / connection).
		if (ev != DESTROY && ev != DISCONNECT) {
			CHECK(scm_c_gpu_release(f, 0, id, a.fi.frame_index, -1) == XRT_SUCCESS);
		}
		if (ev == LOCK) {
			scm_set_session_locked(false);
		}
		if (ev == SHARING_OFF) {
			scm_set_sharing(f, true);
		}
		scm_destroy(f);
		const scm_gpu_stats st = gstats();
		CHECK(st.close_with_out == 0);
		CHECK(st.double_releases == 0);
		CHECK(st.held_written == 0);
		CHECK(scm_gpu_buffer_refs() == 0);
	}
}

TEST_CASE("spec v9 #9: release fences — owned once, an unsignalled one ends the stream after 1 s",
          "[stereo_camera_manager][v9]")
{
	scm_gpu_options o{};
	o.fences = true;
	o.late_frame = true; // the retire below sees one late capture of the old set
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t id = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(id != 0);
	GpuFrame a, b;
	REQUIRE(gacquire(f, 0, id, &a) == XRT_SUCCESS);
	uint32_t mask = 0, cnt = 0;
	int fds[2] = {-1, -1};
	REQUIRE(scm_c_gpu_fences(f, 0, id, a.fi.frame_index, &mask, fds, &cnt) == XRT_SUCCESS);
	CHECK(cnt == 2);
	CHECK(mask == 3u);
	// Error paths consume the fd too.
	int e1 = scm_gpu_fence_new(true);
	CHECK(scm_c_gpu_release(f, 0, id, 0x7fffffffull, e1) == XRT_ERROR_INPUT_UNSUPPORTED);
	CHECK_FALSE(scm_gpu_fence_is_open(e1));
	int e2 = scm_gpu_fence_new(true);
	CHECK(scm_c_gpu_release(f, 0, 0xdeadull, a.fi.frame_index, e2) == XRT_ERROR_INPUT_UNSUPPORTED);
	CHECK_FALSE(scm_gpu_fence_is_open(e2));
	// A signalled fence: back at once (via the reclaim thread).
	int ok = scm_gpu_fence_new(true);
	CHECK(scm_c_gpu_release(f, 0, id, a.fi.frame_index, ok) == XRT_SUCCESS);
	CHECK(wait_until([&] { return !scm_gpu_fence_is_open(ok); }));
	// Double release with a fence: no-op, fd closed.
	int d = scm_gpu_fence_new(false);
	CHECK(scm_c_gpu_release(f, 0, id, a.fi.frame_index, d) == XRT_SUCCESS);
	CHECK_FALSE(scm_gpu_fence_is_open(d));

	// A fence that never signals: TRANSPORT_LOST after ~1 s, set retired, rate kept.
	// A second stream of the client keeps the source open (and keeps getting frames).
	const uint64_t keep = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(keep != 0);
	REQUIRE(gacquire(f, 0, id, &b) == XRT_SUCCESS);
	(void)ended_reasons(f, 0, id);
	const int stall = scm_gpu_fence_new(false);
	const scm_gpu_stats s0 = gstats();
	// The service's 1 s starts inside the release call, so after t0.
	const int64_t t0 = (int64_t)os_monotonic_get_ns();
	REQUIRE(scm_c_gpu_release(f, 0, id, b.fi.frame_index, stall) == XRT_SUCCESS);
	// Poll until the stream ends. No wall-clock window is assumed: an end seen at a
	// time t proves the end came before t, and frames counted before a poll that
	// still saw the stream alive were emitted while the fence was stalling it.
	std::vector<uint32_t> ended;
	int64_t ended_seen_ns = 0;
	uint64_t emitted_while_stalled = 0;
	CHECK(wait_until(
	    [&] {
		    const uint64_t e = gstats().emitted;
		    std::vector<uint32_t> r = ended_reasons(f, 0, id);
		    if (r.empty()) {
			    emitted_while_stalled = e - s0.emitted;
			    return false;
		    }
		    ended_seen_ns = (int64_t)os_monotonic_get_ns();
		    ended.insert(ended.end(), r.begin(), r.end());
		    return true;
	    },
	    5000));
	REQUIRE(ended.size() == 1);
	CHECK(ended[0] == XRT_STEREO_CAMERA_END_TRANSPORT_LOST);
	CHECK(ended_seen_ns - t0 >= 1000ll * 1000 * 1000); // not before 1 s
	// The camera keeps going while the fence stalls: the source is waited and its
	// frames go on (the other stream takes them), never parked on a client's fence.
	CHECK(emitted_while_stalled >= 3u);
	CHECK(wait_until([&] { return gstats().new_set_calls > s0.new_set_calls; })); // the set is retired
	CHECK(scm_gpu_frame_out(b.fi.frame_index)); // the stalled frame stays out until its fence signals
	CHECK(scm_gpu_fence_is_open(stall));
	bool moved = false; // the other stream goes on, in the new set
	std::vector<uint64_t> kept;
	for (int i = 0; i < 100 && !moved; i++) {
		GpuFrame k;
		REQUIRE(gacquire(f, 0, keep, &k) == XRT_SUCCESS);
		kept.push_back(k.fi.frame_index);
		moved = k.g.buffer_set_id != b.g.buffer_set_id;
		REQUIRE(scm_c_gpu_release(f, 0, keep, k.fi.frame_index, -1) == XRT_SUCCESS);
	}
	CHECK(moved);
	// §5.10.7 rule 2: the late capture of the retired set went straight back, unpublished.
	CHECK(gstats().late_frames == 1u);
	CHECK(gstats().late_held_past_wait == 0u); // not left pending for a stream ...
	const uint64_t late_seq = gstats().late_sequence;
	CHECK(std::find(kept.begin(), kept.end(), late_seq) == kept.end()); // ... nor acquired by one
	scm_gpu_fence_signal(stall);
	CHECK(wait_until([&] { return !scm_gpu_frame_out(b.fi.frame_index); }));
	scm_destroy(f);
	scm_fence_stats fs{};
	scm_gpu_fence_stats(&fs);
	CHECK(fs.open == 0); // every acquire fence and dup closed (the parked ones at disconnect)
	CHECK(fs.double_closed == 0);
	CHECK(fs.unknown_closed == 0);
}

TEST_CASE("spec v9 #10: one subject shares a set, refcounted; a second subject falls back OTHER_CLIENT",
          "[stereo_camera_manager][v9]")
{
	// The test steps the source: a frame it releases reaches both streams in one
	// publish, and no other frame can land between the two acquires. (Free-running,
	// a frame published between them left s1 one frame behind s2 for good.)
	scm_gpu_options o{};
	o.stepped = true;
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t s1 = gstart(f, 0, greq(cam, kAhb));
	const uint64_t s2 = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(s1 != 0);
	REQUIRE(s2 != 0);
	CHECK(fallback_of(f, 0, s2) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
	REQUIRE(wait_until([] { return gstats().delivery == 1; }));
	// The same frame in both: one take, two holders.
	const scm_gpu_stats t0 = gstats();
	REQUIRE(scm_gpu_step(1, 5000));
	GpuFrame a, b;
	REQUIRE(gacquire(f, 0, s1, &a, 0) == XRT_SUCCESS);
	REQUIRE(gacquire(f, 0, s2, &b, 0) == XRT_SUCCESS);
	CHECK(a.fi.frame_index == b.fi.frame_index);
	CHECK(a.g.buffer_set_id == b.g.buffer_set_id);
	CHECK(gstats().takes - t0.takes == 1u); // one take ...
	CHECK(gstats().out == 1u);              // ... out once, for both holders
	// Per-stream holding: each holds its own two.
	REQUIRE(scm_gpu_step(1, 5000));
	GpuFrame a2, b2;
	REQUIRE(gacquire(f, 0, s1, &a2, 0) == XRT_SUCCESS);
	REQUIRE(gacquire(f, 0, s2, &b2, 0) == XRT_SUCCESS);
	REQUIRE(scm_gpu_step(1, 5000));
	CHECK(gacquire(f, 0, s1, &a2, 0) == XRT_ERROR_CLIENT_LIMIT_REACHED);
	REQUIRE(scm_c_gpu_release(f, 0, s1, a.fi.frame_index, -1) == XRT_SUCCESS);
	REQUIRE(scm_gpu_step(1, 5000));             // a full camera-thread cycle after the release
	CHECK(scm_gpu_frame_out(a.fi.frame_index)); // still held by s2
	REQUIRE(scm_c_gpu_release(f, 0, s2, b.fi.frame_index, -1) == XRT_SUCCESS);
	CHECK(wait_until([&] { return !scm_gpu_frame_out(a.fi.frame_index); })); // the last holder returns it
	// A second subject: OTHER_CLIENT (stage 1: it is then a CPU consumer, see FLAGS).
	const uint64_t other = gstart(f, 1, greq(cam, kAhb));
	REQUIRE(other != 0);
	CHECK(fallback_of(f, 1, other) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_OTHER_CLIENT);
	scm_destroy(f);
	CHECK(gstats().close_with_out == 0);
}

TEST_CASE("spec v9 #11: CPU consumers and GPU-only buffers (stage 1)", "[stereo_camera_manager][v9]")
{
	scm_gpu_options o{};
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t g = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(g != 0);
	GpuFrame a;
	REQUIRE(gacquire(f, 0, g, &a) == XRT_SUCCESS);
	CHECK(gstats().delivery == 1);
	(void)ended_reasons(f, 0, g);
	// A shared-memory stream arrives: the GPU stream ends TRANSPORT_LOST, CPU delivery, ring frames.
	const uint64_t c = gstart(f, 1, greq(cam, kShm));
	REQUIRE(c != 0);
	const std::vector<uint32_t> r = ended_reasons(f, 0, g);
	REQUIRE(r.size() == 1);
	CHECK(r[0] == XRT_STEREO_CAMERA_END_TRANSPORT_LOST);
	xrt_stereo_camera_frame_info fi{};
	CHECK(ring_frame(f, 1, c, &fi));
	CHECK(wait_until([] { return gstats().delivery == 0; }));
	CHECK(wait_until([] { return gstats().out == 0; })); // the ended stream's frame reclaimed
	// A GPU request next to the running CPU stream: CPU_CONSUMER.
	const uint64_t g2 = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(g2 != 0);
	CHECK(fallback_of(f, 0, g2) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_CPU_CONSUMER);
	scm_destroy(f);
}

TEST_CASE("spec v9 #12: crop + turn of the buffers reproduces the ring frame, every turn and a 16:9 cut",
          "[stereo_camera_manager][v9]")
{
	for (uint32_t rot : {0u, 90u, 180u, 270u}) {
		for (int wide = 0; wide < 2; wide++) {
			INFO("rotation " << rot << (wide ? ", a 320x180 stream from the 320x240 source" : ""));
			scm_gpu_options o{};
			o.rotation = rot;
			scm_fixture *f = scm_create_gpu(&o);
			REQUIRE(f != nullptr);
			const uint64_t cam = gcam(f);
			const uint32_t sw = 320, sh = wide ? 180 : 240;
			// The ring frame (a 4:3 companion keeps the source at 320x240).
			uint64_t comp = 0;
			if (wide) {
				comp = gstart(f, 0, greq(cam, kShm));
				REQUIRE(comp != 0);
			}
			uint64_t shm = 0;
			const xrt_stereo_camera_stream_request rs =
			    greq(cam, kShm, XRT_STEREO_CAMERA_OUTPUT_RAW, 0, wide ? sw : 0, wide ? sh : 0);
			REQUIRE(scm_stream_create(f, &rs, &shm) == XRT_SUCCESS);
			REQUIRE(scm_stream_start(f, shm) == XRT_SUCCESS);
			xrt_stereo_camera_stream_layout lay{};
			REQUIRE(scm_stream_map(f, shm, &lay) == XRT_SUCCESS);
			xrt_stereo_camera_frame_info fi{};
			const uint8_t *slot = nullptr;
			bool ready = false;
			REQUIRE(wait_until(
			    [&] { return scm_acquire(f, shm, &ready, &fi, &slot) == XRT_SUCCESS && ready; }));
			REQUIRE(fi.width == 2 * sw);
			REQUIRE(fi.height == sh);
			std::vector<uint8_t> ring[2] = {ring_eye(slot, fi, 0), ring_eye(slot, fi, 1)};
			REQUIRE(scm_stream_destroy(f, shm) == XRT_SUCCESS);
			if (comp != 0) {
				REQUIRE(scm_c_stream_destroy(f, 0, comp) == XRT_SUCCESS);
			}
			// The same stream on hardware buffers.
			uint64_t g4 = 0;
			if (wide) {
				g4 = gstart(f, 0, greq(cam, kAhb));
				REQUIRE(g4 != 0);
			}
			const uint64_t g = gstart(
			    f, 0, greq(cam, kAhb, XRT_STEREO_CAMERA_OUTPUT_RAW, 0, wide ? sw : 0, wide ? sh : 0));
			REQUIRE(g != 0);
			REQUIRE(fallback_of(f, 0, g) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
			GpuFrame gf;
			REQUIRE(gacquire(f, 0, g, &gf) == XRT_SUCCESS);
			CHECK(gstats().run_h == 240);
			CHECK(gf.fi.width == 2 * sw);
			CHECK(gf.fi.height == sh);
			CHECK(gf.g.eye_rotation == rot);
			for (int e = 0; e < 2; e++) {
				uint32_t ew = 0, eh = 0;
				const std::vector<uint8_t> eye = gpu_eye(gf, e, &ew, &eh);
				CHECK(ew == sw);
				CHECK(eh == sh);
				const bool same_pixels = eye == ring[e];
				CHECK(same_pixels);
			}
			// The calibration query agrees with the extent.
			xrt_stereo_camera_calibration c{};
			REQUIRE(scm_calibration_mode(f, cam, XRT_STEREO_CAMERA_OUTPUT_RAW, sw, sh, &c) == XRT_SUCCESS);
			CHECK(c.eye[0].width == sw);
			CHECK(c.eye[0].height == sh);
			scm_destroy(f);
		}
	}
}

TEST_CASE("spec v9 #13: each buffer crosses once per stream per set; a new set moves bufferSetId",
          "[stereo_camera_manager][v9]")
{
	scm_gpu_options o{};
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t id = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(id != 0);
	std::vector<std::pair<uint64_t, uint32_t>> sent;
	GpuFrame keep;
	for (int i = 0; i < 40; i++) {
		GpuFrame g;
		REQUIRE(gacquire(f, 0, id, &g) == XRT_SUCCESS);
		uint32_t n = 0;
		for (int e = 0; e < 2; e++) {
			const auto key = std::make_pair(g.g.buffer_set_id, g.g.buffer_index[e]);
			const bool seen = std::find(sent.begin(), sent.end(), key) != sent.end();
			if ((g.g.sent_mask & (1u << e)) != 0) {
				CHECK_FALSE(seen); // never twice
				sent.push_back(key);
				n++;
			} else {
				CHECK(seen); // a buffer it already has
			}
		}
		CHECK(g.sent == n);
		if (i == 39) {
			keep = g; // held across the set change
		} else {
			REQUIRE(scm_c_gpu_release(f, 0, id, g.fi.frame_index, -1) == XRT_SUCCESS);
		}
	}
	CHECK(sent.size() < 40u); // buffers are reused, not resent
	// A mode switch (a 640x480 stream joins): new buffers, a new bufferSetId.
	const uint64_t big = gstart(f, 0, greq(cam, kAhb, XRT_STEREO_CAMERA_OUTPUT_RAW, 0, 640, 480));
	REQUIRE(big != 0);
	GpuFrame n;
	bool moved = false;
	for (int i = 0; i < 100 && !moved; i++) {
		REQUIRE(gacquire(f, 0, id, &n) == XRT_SUCCESS);
		moved = n.g.buffer_set_id != keep.g.buffer_set_id;
		if (moved) {
			CHECK(n.g.sent_mask == 3u); // the new set's buffers cross again
		}
		REQUIRE(scm_c_gpu_release(f, 0, id, n.fi.frame_index, -1) == XRT_SUCCESS);
	}
	CHECK(moved);
	// The old-set frame is still releasable and goes back.
	CHECK(scm_c_gpu_release(f, 0, id, keep.fi.frame_index, -1) == XRT_SUCCESS);
	scm_destroy(f);
	CHECK(gstats().close_with_out == 0);
	CHECK(scm_gpu_buffer_refs() == 0);
}

TEST_CASE("spec v9 #20: a CPU stream is never ended by the GPU path", "[stereo_camera_manager][v9]")
{
	for (uint32_t output : {(uint32_t)XRT_STEREO_CAMERA_OUTPUT_RAW, (uint32_t)XRT_STEREO_CAMERA_OUTPUT_RECTIFIED}) {
		INFO("output " << output);
		scm_gpu_options o{};
		o.fences = true;
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		const uint64_t cam = gcam(f);
		// The GPU client (0) is granted and running first.
		const uint64_t g = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(g != 0);
		GpuFrame a;
		REQUIRE(gacquire(f, 0, g, &a) == XRT_SUCCESS);
		// The CPU stream (client 1) and its sampler.
		const uint64_t c = gstart(f, 1, greq(cam, kShm, output));
		REQUIRE(c != 0);
		std::atomic<bool> stop{false};
		std::atomic<int64_t> max_gap{0};
		std::atomic<bool> monotonic{true};
		std::atomic<int> frames{0};
		std::thread sampler([&] {
			uint64_t last = 0;
			int64_t last_ns = 0;
			while (!stop) {
				bool ready = false;
				xrt_stereo_camera_frame_info fi{};
				if (scm_c_ring_acquire(f, 1, c, &ready, &fi) == XRT_SUCCESS && ready) {
					const int64_t now = (int64_t)os_monotonic_get_ns();
					if (last != 0 && fi.frame_index <= last) {
						monotonic = false;
					}
					if (last_ns != 0 && now - last_ns > max_gap) {
						max_gap = now - last_ns;
					}
					last = fi.frame_index;
					last_ns = now;
					frames++;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
		REQUIRE(wait_until([&] { return frames > 0; }));
		// GPU-path events: TRANSPORT_LOST (already), a CPU_CONSUMER fallback start, an
		// OTHER_CLIENT-free re-request, a fence released late, the GPU client's death.
		const uint64_t g2 = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(g2 != 0);
		CHECK(fallback_of(f, 0, g2) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_CPU_CONSUMER);
		int late = scm_gpu_fence_new(false);
		CHECK(scm_c_gpu_release(f, 0, g, a.fi.frame_index, late) == XRT_SUCCESS);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		scm_gpu_fence_signal(late);
		REQUIRE(scm_c_stream_stop(f, 0, g2) == XRT_SUCCESS);
		scm_c_disconnect(f, 0);
		// The CPU stream keeps delivering after all of that. Wait for frames rather than
		// a fixed time: Windows' sleep granularity (~15 ms) makes the sampler slow.
		const int before = frames.load();
		CHECK(wait_until([&] { return frames.load() > before + 20; }, 5000));
		stop = true;
		sampler.join();
		CHECK(monotonic);
		CHECK(max_gap <= 500 * 1000 * 1000);
		std::vector<uint32_t> states;
		CHECK(ended_reasons(f, 1, c, &states).empty());
		CHECK(std::find(states.begin(), states.end(), (uint32_t)XRT_STEREO_CAMERA_STATE_SUSPENDED) ==
		      states.end());
		scm_destroy(f);
	}
}

TEST_CASE("spec v9 #21/#22: joining a running GPU source, and each stream's own rate", "[stereo_camera_manager][v9]")
{
	// The test steps the source (5 ms stamps, 200 fps): every count below is of
	// frames the test released, never of what a wall-clock window happened to hold.
	scm_gpu_options o{};
	o.stepped = true;
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t fast = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(fast != 0);
	REQUIRE(wait_until([] { return gstats().delivery == 1; }));
	REQUIRE(scm_gpu_step(1, 5000));
	GpuFrame a;
	REQUIRE(gacquire(f, 0, fast, &a, 0) == XRT_SUCCESS);
	REQUIRE(scm_c_gpu_release(f, 0, fast, a.fi.frame_index, -1) == XRT_SUCCESS);
	const scm_gpu_stats s0 = gstats();
	// #21: a second GPU stream of the same client at 20 fps: no reconfigure, no new set.
	const uint64_t slow = gstart(f, 0, greq(cam, kAhb, XRT_STEREO_CAMERA_OUTPUT_RAW, 20.0f));
	REQUIRE(slow != 0);
	CHECK(fallback_of(f, 0, slow) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
	constexpr int kFrames = 100; // 0.5 s of the source's own time
	int nfast = 0, nslow = 0;
	uint32_t max_out = 0;
	for (int i = 0; i < kFrames; i++) {
		REQUIRE(scm_gpu_step(1, 5000));
		GpuFrame g;
		bool ready = false;
		if (scm_c_gpu_acquire(f, 0, fast, &ready, &g.fi, &g.g, g.buf, &g.sent) == XRT_SUCCESS && ready) {
			nfast++;
			CHECK(g.g.buffer_set_id == a.g.buffer_set_id);
			scm_c_gpu_release(f, 0, fast, g.fi.frame_index, -1);
		}
		ready = false;
		if (scm_c_gpu_acquire(f, 0, slow, &ready, &g.fi, &g.g, g.buf, &g.sent) == XRT_SUCCESS && ready) {
			nslow++;
			scm_c_gpu_release(f, 0, slow, g.fi.frame_index, -1);
		}
		max_out = std::max(max_out, gstats().out);
	}
	const scm_gpu_stats s1 = gstats();
	CHECK(s1.set_mode_calls == s0.set_mode_calls);
	CHECK(s1.new_set_calls == s0.new_set_calls);
	CHECK(s1.set == s0.set);
	CHECK(s1.gpu_emitted - s0.gpu_emitted == (uint64_t)kFrames);
	// The unlimited stream follows the source: every frame.
	CHECK(nfast == kFrames);
	// 20 fps of a 200 fps source: one frame in ten (+ the first), wherever the phase falls.
	CHECK(nslow >= kFrames / 10 - 1);
	CHECK(nslow <= kFrames / 10 + 2);
	CHECK(max_out <= 3u);
	REQUIRE(scm_c_stream_stop(f, 0, fast) == XRT_SUCCESS);

	// #22: alone at 20 fps, frames above the rate are never taken (they go straight back).
	GpuFrame h1, h2;
	REQUIRE(scm_gpu_step(12, 5000)); // past one 20 fps period: a frame is pending
	REQUIRE(gacquire(f, 0, slow, &h1, 0) == XRT_SUCCESS);
	REQUIRE(scm_gpu_step(12, 5000));
	REQUIRE(gacquire(f, 0, slow, &h2, 0) == XRT_SUCCESS); // holding its maximum
	const scm_gpu_stats s2 = gstats();
	REQUIRE(scm_gpu_step((uint32_t)kFrames, 10000)); // the source runs on: every frame waited
	const scm_gpu_stats s3 = gstats();
	const uint64_t emitted = s3.gpu_emitted - s2.gpu_emitted;
	const uint64_t taken = s3.takes - s2.takes;
	CHECK(emitted == (uint64_t)kFrames);
	CHECK(taken >= (uint64_t)(kFrames / 10 - 1)); // the latest at the rate stays pending ...
	CHECK(taken <= (uint64_t)(kFrames / 10 + 1)); // ... the rest never offered
	CHECK(s3.out <= 3u);                          // two held + one pending, never more
	scm_destroy(f);
	CHECK(gstats().close_with_out == 0);
}

TEST_CASE("spec v9 #5 (revised): the pending-release allowance — NOT_READY past it, the wake when a fence signals",
          "[stereo_camera_manager][v9]")
{
	// The test steps the source: no frame arrives unless it releases one, so a wake
	// below can only be the fence's (it used to be a 300 ms frame period, which a
	// stalled runner thread could outlast).
	scm_gpu_options o{};
	o.stepped = true;
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t id = gstart(f, 0, greq(gcam(f), kAhb));
	REQUIRE(id != 0);
	REQUIRE(wait_until([] { return gstats().delivery == 1; }));
	GpuFrame a, b, c, d;
	REQUIRE(scm_gpu_step(1, 5000));
	REQUIRE(gacquire(f, 0, id, &a, 0) == XRT_SUCCESS);
	REQUIRE(scm_gpu_step(1, 5000));
	REQUIRE(gacquire(f, 0, id, &b, 0) == XRT_SUCCESS);
	REQUIRE(scm_gpu_step(1, 5000));
	CHECK(gacquire(f, 0, id, &c, 0) == XRT_ERROR_CLIENT_LIMIT_REACHED); // 2 held
	// Two releases behind unsignalled fences: nothing held, the allowance used.
	const int fa = scm_gpu_fence_new(false), fb = scm_gpu_fence_new(false);
	REQUIRE(scm_c_gpu_release(f, 0, id, a.fi.frame_index, fa) == XRT_SUCCESS);
	REQUIRE(scm_c_gpu_release(f, 0, id, b.fi.frame_index, fb) == XRT_SUCCESS);
	// A frame published (its wake), and none after it until the test steps again.
	(void)scm_c_wake_drain(f, 0, id);
	REQUIRE(scm_gpu_step(1, 5000));
	CHECK(scm_c_wake_drain(f, 0, id) > 0);
	// NOT_READY (success, no frame), not LIMIT_REACHED, while a frame is pending.
	bool ready = true;
	CHECK(scm_c_gpu_acquire(f, 0, id, &ready, &c.fi, &c.g, c.buf, &c.sent) == XRT_SUCCESS);
	CHECK_FALSE(ready);
	CHECK(c.fi.frame_index == 0);
	CHECK(scm_c_wake_drain(f, 0, id) == 0);
	// One fence signals: the reclaim thread wakes the stream (the frame is still pending).
	scm_gpu_fence_signal(fa);
	REQUIRE(wait_until([&] { return !scm_gpu_fence_is_open(fa); }));
	CHECK(wait_until([&] { return scm_c_wake_drain(f, 0, id) > 0; }));
	ready = false;
	REQUIRE(scm_c_gpu_acquire(f, 0, id, &ready, &d.fi, &d.g, d.buf, &d.sent) == XRT_SUCCESS);
	CHECK(ready); // the frame that waited, now acquired
	CHECK(d.fi.frame_index > b.fi.frame_index);
	CHECK(scm_gpu_frame_out(b.fi.frame_index)); // fb still holds b out
	scm_gpu_fence_signal(fb);
	CHECK(wait_until([&] { return !scm_gpu_frame_out(b.fi.frame_index); }));
	REQUIRE(scm_c_gpu_release(f, 0, id, d.fi.frame_index, -1) == XRT_SUCCESS);
	scm_destroy(f);
	CHECK(gstats().close_with_out == 0);
	scm_fence_stats fs{};
	scm_gpu_fence_stats(&fs);
	CHECK(fs.open == 0);
}

namespace {

//! A source buffer with Y and planar or interleaved 4:2:0 chroma, each sample a function of its position.
struct PlanesBuf
{
	uint32_t w, h;
	std::vector<uint8_t> y, u, v, uv;
	ipc_server_stereo_camera_gpu_planes p{};
	PlanesBuf(uint32_t bw, uint32_t bh, bool interleaved) : w(bw), h(bh)
	{
		y.resize((size_t)w * h);
		for (uint32_t r = 0; r < h; r++) {
			for (uint32_t c = 0; c < w; c++) {
				y[(size_t)r * w + c] = (uint8_t)(c * 3 + r * 11);
			}
		}
		const uint32_t cw = w / 2, ch = h / 2;
		auto U = [](uint32_t c, uint32_t r) { return (uint8_t)(17 * c + 5 * r + 1); };
		auto V = [](uint32_t c, uint32_t r) { return (uint8_t)(7 * c + 19 * r + 2); };
		p.y = y.data();
		p.y_stride = w;
		p.width = w;
		p.height = h;
		if (interleaved) {
			uv.resize((size_t)cw * 2 * ch + 1);
			for (uint32_t r = 0; r < ch; r++) {
				for (uint32_t c = 0; c < cw; c++) {
					uv[(size_t)r * cw * 2 + 2 * c] = U(c, r);
					uv[(size_t)r * cw * 2 + 2 * c + 1] = V(c, r);
				}
			}
			p.u = uv.data();
			p.v = uv.data() + 1;
			p.uv_stride = cw * 2;
			p.uv_pixel_stride = 2;
		} else {
			u.resize((size_t)cw * ch);
			v.resize((size_t)cw * ch);
			for (uint32_t r = 0; r < ch; r++) {
				for (uint32_t c = 0; c < cw; c++) {
					u[(size_t)r * cw + c] = U(c, r);
					v[(size_t)r * cw + c] = V(c, r);
				}
			}
			p.u = u.data();
			p.v = v.data();
			p.uv_stride = cw;
			p.uv_pixel_stride = 1;
		}
	}
	uint8_t
	cu(uint32_t c, uint32_t r) const
	{
		return p.u[(size_t)r * p.uv_stride + (size_t)c * p.uv_pixel_stride];
	}
	uint8_t
	cv(uint32_t c, uint32_t r) const
	{
		return p.v[(size_t)r * p.uv_stride + (size_t)c * p.uv_pixel_stride];
	}
};

} // namespace

TEST_CASE("spec v9 §5.10.5: a mapped eye packs as CPU delivery would — every turn, crop, chroma layout",
          "[stereo_camera_manager][v9]")
{
	const uint32_t rect[4] = {6, 4, 12, 8}; // even origin, inside a 24x16 buffer
	for (int il = 0; il < 2; il++) {
		const PlanesBuf b(24, 16, il != 0);
		for (uint32_t rot : {0u, 90u, 180u, 270u}) {
			INFO("rotation " << rot << (il ? ", interleaved chroma" : ", planar chroma"));
			const bool turned = rot == 90 || rot == 270;
			const uint32_t rw = rect[2], rh = rect[3];
			const uint32_t pw = turned ? rh : rw, ph = turned ? rw : rh;
			// The expected published eye by the FORWARD turn (the GPU fake's own
			// mapping): pre-turn (u, v) lands at (x, y), and its 2x2 chroma block
			// lands on the published 2x2 block.
			std::vector<uint8_t> ey((size_t)pw * ph), euv((size_t)pw * (ph / 2));
			for (uint32_t v = 0; v < rh; v++) {
				for (uint32_t u = 0; u < rw; u++) {
					uint32_t x = u, y = v;
					switch (rot) {
					case 90: x = rh - 1 - v, y = u; break;
					case 180: x = rw - 1 - u, y = rh - 1 - v; break;
					case 270: x = v, y = rw - 1 - u; break;
					default: break;
					}
					const uint32_t su = rect[0] + u, sv = rect[1] + v;
					ey[(size_t)y * pw + x] = b.y[(size_t)sv * b.w + su];
					euv[(size_t)(y / 2) * pw + (x & ~1u)] = b.cu(su / 2, sv / 2);
					euv[(size_t)(y / 2) * pw + (x & ~1u) + 1] = b.cv(su / 2, sv / 2);
				}
			}
			// Whole eye, into a wider destination (a side-by-side row).
			const uint32_t stride = pw * 2 + 6;
			std::vector<uint8_t> dy((size_t)stride * ph, 0xEE), duv((size_t)stride * (ph / 2), 0xEE);
			ipc_server_stereo_camera_gpu_copy_eye(&b.p, rect, rot, 0, ph, dy.data(), stride, duv.data(),
			                                      stride);
			bool y_ok = true, uv_ok = true, untouched = true;
			for (uint32_t y = 0; y < ph; y++) {
				for (uint32_t x = 0; x < stride; x++) {
					const uint8_t got = dy[(size_t)y * stride + x];
					if (x < pw) {
						y_ok = y_ok && got == ey[(size_t)y * pw + x];
					} else {
						untouched = untouched && got == 0xEE;
					}
				}
			}
			for (uint32_t y = 0; y < ph / 2; y++) {
				for (uint32_t x = 0; x < stride; x++) {
					const uint8_t got = duv[(size_t)y * stride + x];
					if (x < pw) {
						uv_ok = uv_ok && got == euv[(size_t)y * pw + x];
					} else {
						untouched = untouched && got == 0xEE;
					}
				}
			}
			CHECK(y_ok);
			CHECK(uv_ok);
			CHECK(untouched);
			// A centred crop (rows 2..ph-2): the same rows of the whole eye, luma only.
			const uint32_t y0 = 2, rows = ph - 4;
			std::vector<uint8_t> cy((size_t)pw * rows);
			ipc_server_stereo_camera_gpu_copy_eye(&b.p, rect, rot, y0, rows, cy.data(), pw, nullptr, 0);
			const bool crop_ok = std::equal(cy.begin(), cy.end(), ey.begin() + (long)((size_t)y0 * pw));
			CHECK(crop_ok);
		}
	}
}

TEST_CASE("spec v9 #11 (CPU-mappable): a shared-memory consumer is served from the GPU frames, nothing ends",
          "[stereo_camera_manager][v9]")
{
	for (uint32_t rot : {0u, 90u}) {
		INFO("rotation " << rot);
		scm_gpu_options o{};
		o.mappable = true;
		o.rotation = rot;
		o.fences = true;
		o.acquire_fence_ms = 3; // each capture completes a little after the take
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		const uint64_t cam = gcam(f);
		const uint64_t g = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(g != 0);
		GpuFrame a;
		REQUIRE(gacquire(f, 0, g, &a) == XRT_SUCCESS);
		REQUIRE(scm_c_gpu_release(f, 0, g, a.fi.frame_index, -1) == XRT_SUCCESS);
		CHECK(gstats().delivery == 1);
		(void)ended_reasons(f, 0, g);
		const uint32_t sets0 = gstats().set_delivery_calls;
		// A shared-memory stream arrives (the fixture's own connection: its ring is mapped).
		uint64_t shm = 0;
		const xrt_stereo_camera_stream_request rs = greq(cam, kShm);
		REQUIRE(scm_stream_create(f, &rs, &shm) == XRT_SUCCESS);
		REQUIRE(scm_stream_start(f, shm) == XRT_SUCCESS);
		xrt_stereo_camera_stream_layout lay{};
		REQUIRE(scm_stream_map(f, shm, &lay) == XRT_SUCCESS);
		xrt_stereo_camera_frame_info fi{};
		const uint8_t *slot = nullptr;
		bool ready = false;
		REQUIRE(wait_until([&] { return scm_acquire(f, shm, &ready, &fi, &slot) == XRT_SUCCESS && ready; }));
		// The ring frame is the published pattern, chroma neutral — as CPU delivery packs it.
		REQUIRE(fi.width == 640);
		REQUIRE(fi.height == 240);
		bool y_ok = true, uv_ok = true;
		for (int e = 0; e < 2; e++) {
			const std::vector<uint8_t> eye = ring_eye(slot, fi, e);
			for (uint32_t y = 0; y < 240; y++) {
				for (uint32_t x = 0; x < 320; x++) {
					y_ok = y_ok && eye[(size_t)y * 320 + x] == scm_gpu_pattern((uint32_t)e, x, y);
				}
			}
		}
		for (uint32_t y = 0; y < 120; y++) {
			for (uint32_t x = 0; x < 640; x++) {
				uv_ok = uv_ok && slot[fi.plane_offset[1] + (size_t)y * fi.row_pitch[1] + x] == 128;
			}
		}
		CHECK(y_ok);
		CHECK(uv_ok);
		// The GPU stream goes on: never ended, same delivery, same set, frames still come.
		CHECK(ended_reasons(f, 0, g).empty());
		CHECK(gstats().delivery == 1);
		CHECK(gstats().set_delivery_calls == sets0);
		GpuFrame b;
		REQUIRE(gacquire(f, 0, g, &b) == XRT_SUCCESS);
		CHECK(b.g.buffer_set_id == a.g.buffer_set_id);
		REQUIRE(scm_c_gpu_release(f, 0, g, b.fi.frame_index, -1) == XRT_SUCCESS);
		// Served frames go back: well past the fake's budget (16), both streams still get
		// frames and what the source has out stays small (a served frame kept out would
		// pin the budget and starve both).
		for (int i = 0; i < 40; i++) {
			INFO("frame " << i);
			GpuFrame c;
			REQUIRE(gacquire(f, 0, g, &c) == XRT_SUCCESS);
			REQUIRE(scm_c_gpu_release(f, 0, g, c.fi.frame_index, -1) == XRT_SUCCESS);
		}
		{
			const uint64_t seen = fi.frame_index;
			REQUIRE(wait_until([&] {
				return scm_acquire(f, shm, &ready, &fi, &slot) == XRT_SUCCESS && ready &&
				       fi.frame_index > seen;
			}));
			CHECK(gstats().out <= 6u);
		}
		// A GPU request next to the running CPU stream is granted (not CPU_CONSUMER).
		const uint64_t g2 = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(g2 != 0);
		CHECK(fallback_of(f, 0, g2) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
		// Another client's GPU request: OTHER_CLIENT — it runs on shared memory and ends nothing.
		const uint64_t other = gstart(f, 1, greq(cam, kAhb));
		REQUIRE(other != 0);
		CHECK(fallback_of(f, 1, other) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_OTHER_CLIENT);
		xrt_stereo_camera_frame_info ofi{};
		CHECK(ring_frame(f, 1, other, &ofi));
		CHECK(ended_reasons(f, 0, g).empty());
		CHECK(ended_reasons(f, 0, g2).empty());
		const scm_gpu_stats st = gstats();
		CHECK(st.locks > 0);
		CHECK(st.lock_not_out == 0);
		CHECK(st.locked_before_fence == 0);
		CHECK(st.unlock_not_locked == 0);
		CHECK(st.released_while_locked == 0);
		CHECK(st.out_over_budget == 0);
		scm_destroy(f);
		CHECK(gstats().locked_now == 0);
		CHECK(gstats().close_with_out == 0);
		CHECK(scm_gpu_buffer_refs() == 0);
		scm_fence_stats fs{};
		scm_gpu_fence_stats(&fs);
		CHECK(fs.open == 0);
	}
}

TEST_CASE("spec v9 #11 (CPU-mappable, the lock fails): GPU-only from then on, the CPU consumer keeps the source",
          "[stereo_camera_manager][v9]")
{
	scm_gpu_options o{};
	o.mappable = true;
	o.lock_fails = true;
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	const uint64_t g = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(g != 0);
	GpuFrame a;
	REQUIRE(gacquire(f, 0, g, &a) == XRT_SUCCESS);
	(void)ended_reasons(f, 0, g);
	const uint64_t c = gstart(f, 1, greq(cam, kShm));
	REQUIRE(c != 0);
	xrt_stereo_camera_frame_info fi{};
	CHECK(ring_frame(f, 1, c, &fi)); // served, from CPU delivery
	std::vector<uint32_t> ended;
	CHECK(wait_until([&] {
		std::vector<uint32_t> r = ended_reasons(f, 0, g);
		ended.insert(ended.end(), r.begin(), r.end());
		return !ended.empty();
	}));
	REQUIRE(ended.size() == 1);
	CHECK(ended[0] == XRT_STEREO_CAMERA_END_TRANSPORT_LOST);
	CHECK(wait_until([] { return gstats().delivery == 0; }));
	CHECK(gstats().lock_failures > 0);
	// Now GPU-only: a new GPU request next to the CPU stream falls back CPU_CONSUMER.
	const uint64_t g2 = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(g2 != 0);
	CHECK(fallback_of(f, 0, g2) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_CPU_CONSUMER);
	scm_destroy(f);
	CHECK(gstats().locked_now == 0);
}

namespace {

//! Poll the camera's refinement until @p pred holds (or @p ms pass), consuming @p id's GPU frames.
template <typename P>
bool
refinement_until(scm_fixture *f, uint64_t cam, uint64_t id, xrt_stereo_camera_refinement *r, P pred, int ms)
{
	const auto end = Clock::now() + std::chrono::milliseconds(ms);
	do {
		if (id != 0) {
			GpuFrame g;
			bool ready = false;
			if (scm_c_gpu_acquire(f, 0, id, &ready, &g.fi, &g.g, g.buf, &g.sent) == XRT_SUCCESS && ready) {
				scm_c_gpu_release(f, 0, id, g.fi.frame_index, -1);
			}
		}
		*r = xrt_stereo_camera_refinement{};
		if (scm_refinement(f, cam, r) == XRT_SUCCESS && pred(*r)) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	} while (Clock::now() < end);
	return false;
}

} // namespace

TEST_CASE("spec v9 #24: the refinement in GPU delivery — fitted from mapped frames off the camera thread, or PAUSED",
          "[stereo_camera_manager][v9]")
{
	const uint32_t not_native = XRT_PLUGIN_STEREO_CAMERA_CALIBRATED; // the service rectifies (and refines) it
	const auto valid = [](const xrt_stereo_camera_refinement &r) {
		return (r.flags & XRT_STEREO_CAMERA_REFINEMENT_VALID) != 0;
	};
	SECTION("CPU-mappable: VALID from the GPU frames, each read returned, never on the camera thread")
	{
		scm_gpu_options o{};
		o.cam_flags_set = true;
		o.cam_flags = not_native;
		o.mappable = true;
		o.fences = true;
		o.acquire_fence_ms = 3;
		o.textured = true;
		o.textured_dy = 0.01;
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		const uint64_t cam = gcam(f);
		const uint64_t id = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(id != 0);
		REQUIRE(fallback_of(f, 0, id) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
		xrt_stereo_camera_refinement r{};
		CHECK(refinement_until(f, cam, id, &r, valid, 15000));
		CHECK((r.flags & XRT_STEREO_CAMERA_REFINEMENT_PAUSED) == 0);
		CHECK(r.windows >= 1);
		CHECK(gstats().delivery == 1); // all of it in GPU delivery
		const scm_gpu_stats st = gstats();
		CHECK(st.locks > 0);
		CHECK(st.locks_on_camera_thread == 0);
		CHECK(st.lock_not_out == 0);
		CHECK(st.locked_before_fence == 0);
		CHECK(st.released_while_locked == 0);
		CHECK(st.max_locked <= 2u);
		CHECK(st.out_over_budget == 0);
		// Every read gave its frame back: what is out now is the pending frame, at
		// most one read in progress and the camera thread's.
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		CHECK(gstats().out <= 3u);
		scm_destroy(f);
		CHECK(gstats().locked_now == 0);
		CHECK(gstats().unlocks == gstats().locks);
		CHECK(scm_gpu_buffer_refs() == 0);
		scm_fence_stats fs{};
		scm_gpu_fence_stats(&fs);
		CHECK(fs.open == 0);
		CHECK(fs.double_closed == 0);
	}
	SECTION("GPU-only: PAUSED, the last fit kept, nothing moves; it resumes with CPU delivery")
	{
		scm_gpu_options o{};
		o.cam_flags_set = true;
		o.cam_flags = not_native;
		o.textured = true;
		o.textured_dy = 0.01;
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		const uint64_t cam = gcam(f);
		// A fit first, in CPU delivery (a shared-memory RAW stream).
		const uint64_t c = gstart(f, 0, greq(cam, kShm));
		REQUIRE(c != 0);
		xrt_stereo_camera_refinement r{};
		REQUIRE(refinement_until(f, cam, 0, &r, valid, 15000));
		CHECK((r.flags & XRT_STEREO_CAMERA_REFINEMENT_PAUSED) == 0);
		REQUIRE(scm_c_stream_stop(f, 0, c) == XRT_SUCCESS);
		// GPU delivery on GPU-only buffers.
		const uint64_t id = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(id != 0);
		REQUIRE(fallback_of(f, 0, id) == XRT_STEREO_CAMERA_HWBUF_FALLBACK_NONE);
		REQUIRE(wait_until([] { return gstats().delivery == 1; }));
		const auto paused = [](const xrt_stereo_camera_refinement &k) {
			return (k.flags & XRT_STEREO_CAMERA_REFINEMENT_PAUSED) != 0;
		};
		REQUIRE(refinement_until(f, cam, id, &r, paused, 2000));
		CHECK((r.flags & XRT_STEREO_CAMERA_REFINEMENT_VALID) != 0); // the last fit, in force
		const xrt_stereo_camera_refinement before = r;
		(void)refinement_until(
		    f, cam, id, &r, [](const xrt_stereo_camera_refinement &) { return false; }, 600);
		CHECK(r.windows == before.windows);
		CHECK(r.updates == before.updates);
		CHECK(r.offset == before.offset);
		CHECK(gstats().locks == 0); // nothing was read
		REQUIRE(scm_c_stream_stop(f, 0, id) == XRT_SUCCESS);
		// Back in CPU delivery: no longer paused.
		const uint64_t c2 = gstart(f, 0, greq(cam, kShm));
		REQUIRE(c2 != 0);
		CHECK(refinement_until(
		    f, cam, 0, &r,
		    [](const xrt_stereo_camera_refinement &k) {
			    return (k.flags & XRT_STEREO_CAMERA_REFINEMENT_PAUSED) == 0;
		    },
		    2000));
		scm_destroy(f);
	}
	SECTION("CPU-mappable but the lock fails: PAUSED, the GPU stream goes on")
	{
		scm_gpu_options o{};
		o.cam_flags_set = true;
		o.cam_flags = not_native;
		o.mappable = true;
		o.lock_fails = true;
		o.textured = true;
		scm_fixture *f = scm_create_gpu(&o);
		REQUIRE(f != nullptr);
		const uint64_t cam = gcam(f);
		const uint64_t id = gstart(f, 0, greq(cam, kAhb));
		REQUIRE(id != 0);
		xrt_stereo_camera_refinement r{};
		CHECK(refinement_until(
		    f, cam, id, &r,
		    [](const xrt_stereo_camera_refinement &k) {
			    return (k.flags & XRT_STEREO_CAMERA_REFINEMENT_PAUSED) != 0;
		    },
		    3000));
		CHECK((r.flags & XRT_STEREO_CAMERA_REFINEMENT_VALID) == 0); // nothing was ever fitted
		CHECK(gstats().lock_failures > 0);
		CHECK(ended_reasons(f, 0, id).empty());
		GpuFrame g;
		CHECK(gacquire(f, 0, id, &g) == XRT_SUCCESS);
		scm_destroy(f);
		CHECK(scm_gpu_buffer_refs() == 0);
	}
}

TEST_CASE("spec v9: the GPU-delivery-off summary counts the streams already destroyed, per period",
          "[stereo_camera_manager][v9]")
{
	auto totals = [] {
		ipc_server_stereo_camera_status st{};
		REQUIRE(ipc_server_stereo_camera_get_status(&st));
		return st.gpu;
	};
	scm_gpu_options o{};
	scm_fixture *f = scm_create_gpu(&o);
	REQUIRE(f != nullptr);
	const uint64_t cam = gcam(f);
	CHECK(totals().periods == 0);

	// Period 1: 5 frames acquired and released, one acquire refused at maxHeld (2),
	// one frame still held when the stream is destroyed (reclaimed).
	const uint64_t id = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(id != 0);
	GpuFrame a, b, c;
	for (int i = 0; i < 4; i++) {
		REQUIRE(gacquire(f, 0, id, &a) == XRT_SUCCESS);
		REQUIRE(scm_c_gpu_release(f, 0, id, a.fi.frame_index, -1) == XRT_SUCCESS);
	}
	REQUIRE(gacquire(f, 0, id, &a) == XRT_SUCCESS);
	REQUIRE(gacquire(f, 0, id, &b) == XRT_SUCCESS);
	CHECK(gacquire(f, 0, id, &c, 100) == XRT_ERROR_CLIENT_LIMIT_REACHED);
	REQUIRE(scm_c_gpu_release(f, 0, id, b.fi.frame_index, -1) == XRT_SUCCESS);
	CHECK(gstats().delivery == 1);
	const scm_gpu_stats s0 = gstats();
	// The stream goes first; the source closes after it (no linger) and the camera
	// leaves GPU delivery with no stream in use — the summary must still count it.
	REQUIRE(scm_c_stream_destroy(f, 0, id) == XRT_SUCCESS);
	REQUIRE(wait_until([&] { return gstats().closes > s0.closes; }));
	CHECK(gstats().out == 0);
	ipc_server_stereo_camera_gpu_totals t = totals();
	CHECK(t.periods == 1);
	CHECK(t.acquired == 6);
	CHECK(t.limit_refused == 1);
	CHECK(t.reclaimed == 1);
	CHECK(t.fence_timeouts == 0);
	CHECK(t.taken >= 6);
	CHECK(t.given_back == t.taken);

	// Period 2 starts from zero: only what this period's stream does.
	const uint64_t id2 = gstart(f, 0, greq(cam, kAhb));
	REQUIRE(id2 != 0);
	REQUIRE(gacquire(f, 0, id2, &a) == XRT_SUCCESS);
	REQUIRE(scm_c_gpu_release(f, 0, id2, a.fi.frame_index, -1) == XRT_SUCCESS);
	t = totals();
	CHECK(t.periods == 2);
	CHECK(t.acquired == 1);
	CHECK(t.limit_refused == 0);
	CHECK(t.reclaimed == 0);
	const scm_gpu_stats s1 = gstats();
	REQUIRE(scm_c_stream_destroy(f, 0, id2) == XRT_SUCCESS);
	REQUIRE(wait_until([&] { return gstats().closes > s1.closes; }));
	t = totals();
	CHECK(t.periods == 2);
	CHECK(t.acquired == 1);
	CHECK(t.given_back == t.taken);
	scm_destroy(f);
	CHECK(scm_gpu_buffer_refs() == 0);
}

#ifdef XRT_HAVE_STEREO_CAMERA_VK_REMAP
namespace {

void
set_vk_option(const char *value)
{
#ifdef _WIN32
	_putenv_s("DXR_STEREO_CAMERA_VK_REMAP", value);
#else
	setenv("DXR_STEREO_CAMERA_VK_REMAP", value, 1);
#endif
}

struct vk_run
{
	std::vector<uint8_t> first, last;  //!< delivered NV12 frames
	std::vector<uint8_t> recalibrated; //!< the last one after a calibration change, if asked for
	uint32_t odd_frames = 0;           //!< before that change: frames unlike the first
	uint64_t frames = 0, cpu_frames = 0, failures = 0;
	uint32_t devices = 0;        //!< while streaming
	uint32_t devices_closed = 0; //!< once the source is closed again
};

/*!
 * A service-rectified NV12 camera (a yawed pair, so the maps are no identity)
 * with the switch at @p option ("0" / "1") and @p fault from its third frame
 * on (CREATE: from the start). The source delivers one fixed picture.
 */
vk_run
run_vk_camera(const char *option, vk_stereo_remap_fault fault, bool wait_close, bool recalibrate = false)
{
	vk_run r;
	set_vk_option(option);
	if (fault == VK_STEREO_REMAP_FAULT_CREATE) {
		vk_stereo_remap_test_set_fault(fault);
	}
	scm_v8_set_calib_options(true, recalibrate);
	scm_v8_set_yaw(3.0);
	scm_v8_set_nv12_noise(true);
	scm_fixture *f = scm_create_v8_plugin();
	REQUIRE(f != nullptr);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED,
	                                        XRT_STEREO_CAMERA_FORMAT_NV12,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t id = 0;
	REQUIRE(scm_stream_create(f, &req, &id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, id) == XRT_SUCCESS);
	xrt_stereo_camera_stream_layout lay;
	REQUIRE(scm_stream_map(f, id, &lay) == XRT_SUCCESS);
	const int64_t t_end = os_monotonic_get_ns() + 10ll * 1000 * 1000 * 1000;
	const uint32_t want = recalibrate ? 24 : 12;
	uint32_t got = 0, gen0 = 0;
	while (got < want && os_monotonic_get_ns() < t_end) {
		bool ready = false;
		xrt_stereo_camera_frame_info fi;
		const uint8_t *slot = nullptr;
		REQUIRE(scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS);
		if (!ready) {
			os_nanosleep(2 * 1000 * 1000);
			continue;
		}
		CHECK(fi.output == XRT_STEREO_CAMERA_OUTPUT_RECTIFIED);
		if (got >= 12 && fi.calibration_generation == gen0) {
			continue; // not built yet
		}
		gen0 = got < 12 ? fi.calibration_generation : gen0;
		std::vector<uint8_t> &dst = got == 0 ? r.first : got < 12 ? r.last : r.recalibrated;
		dst.clear();
		for (int pl = 0; pl < 2; pl++) {
			for (uint32_t y = 0; y < 240u >> pl; y++) {
				const uint8_t *row = slot + fi.plane_offset[pl] + (size_t)y * fi.row_pitch[pl];
				dst.insert(dst.end(), row, row + 640);
			}
		}
		r.odd_frames += got < 12 && got > 0 && r.last != r.first;
		if (++got == 3) {
			vk_stereo_remap_test_set_fault(fault);
		}
		if (got == 12 && recalibrate) {
			scm_v8_set_yaw(5.0);
			scm_v8_set_calibration(50.0, true);
		}
	}
	CHECK(got == want);
	CHECK(r.odd_frames == 0);
	REQUIRE(scm_vk_remap_counts(&r.frames, &r.cpu_frames, &r.failures, &r.devices));
	CHECK(scm_stream_destroy(f, id) == XRT_SUCCESS);
	if (wait_close) {
		// The source lingers 2 s after its last stream, then everything goes.
		uint64_t a = 0, b = 0, c = 0;
		r.devices_closed = r.devices;
		const int64_t t_close = os_monotonic_get_ns() + 6ll * 1000 * 1000 * 1000;
		while (r.devices_closed != 0 && os_monotonic_get_ns() < t_close) {
			os_nanosleep(50 * 1000 * 1000);
			REQUIRE(scm_vk_remap_counts(&a, &b, &c, &r.devices_closed));
		}
	}
	vk_stereo_remap_test_set_fault(VK_STEREO_REMAP_FAULT_NONE);
	scm_destroy(f);
	scm_v8_set_calib_options(false, false);
	scm_v8_set_yaw(0.0);
	scm_v8_set_nv12_noise(false);
	set_vk_option("0");
	return r;
}

} // namespace

TEST_CASE("manager: the Vulkan rectify delivers the CPU's pixels, and falls back to it",
          "[stereo_camera_manager][vk_remap]")
{
	if (!u_stereo_rectify_have_neon() && std::getenv("DXR_STEREO_RECTIFY_GRID") == nullptr) {
		SKIP("this build's maps are per-pixel taps: the Vulkan path needs a grid");
	}
	// Switch off: the old path, nothing of Vulkan is touched.
	const vk_run off = run_vk_camera("0", VK_STEREO_REMAP_FAULT_NONE, false);
	CHECK(off.frames == 0);
	CHECK(off.failures == 0);
	CHECK(off.devices == 0);
	CHECK(off.cpu_frames >= 12);
	REQUIRE(off.first.size() == 640u * 240u * 3u / 2u);
	REQUIRE((off.first == off.last)); // one fixed picture: frames can be compared across runs

	// Creation fails: the CPU from the first frame on.
	const vk_run none = run_vk_camera("1", VK_STEREO_REMAP_FAULT_CREATE, false);
	CHECK(none.frames == 0);
	CHECK(none.failures == 1); // tried once, not per frame
	CHECK(none.devices == 0);
	CHECK((none.first == off.first));
	CHECK((none.last == off.first));

	vk_stereo_remap *probe = nullptr;
	if (!vk_stereo_remap_create(nullptr, &probe)) {
		const vk_run no_device = run_vk_camera("1", VK_STEREO_REMAP_FAULT_NONE, false);
		CHECK(no_device.frames == 0);
		CHECK((no_device.last == off.first));
		SKIP("no Vulkan device: only the fall back was tested");
	}
	vk_stereo_remap_destroy(&probe);

	const vk_run on = run_vk_camera("1", VK_STEREO_REMAP_FAULT_NONE, true);
	std::printf("[manager vk remap] %llu frames rectified by Vulkan, %llu by the CPU\n",
	            (unsigned long long)on.frames, (unsigned long long)on.cpu_frames);
	CHECK(on.frames >= 12);
	CHECK(on.cpu_frames == 0);
	CHECK(on.failures == 0);
	CHECK(on.devices == 1);
	CHECK(on.devices_closed == 0);
	CHECK((on.first == off.first));
	CHECK((on.last == off.first));

	// The calibration changes under it: the new maps' pixels, still from Vulkan.
	const vk_run recal_off = run_vk_camera("0", VK_STEREO_REMAP_FAULT_NONE, false, true);
	const vk_run recal_on = run_vk_camera("1", VK_STEREO_REMAP_FAULT_NONE, false, true);
	CHECK(recal_off.frames == 0);
	CHECK(recal_on.frames >= 24);
	CHECK(recal_on.cpu_frames == 0);
	CHECK(recal_on.failures == 0);
	REQUIRE((recal_off.recalibrated != recal_off.first));
	CHECK((recal_on.first == recal_off.first));
	CHECK((recal_on.recalibrated == recal_off.recalibrated));

	// It breaks mid-stream: the failing frame and all later ones come from the CPU.
	for (vk_stereo_remap_fault fault :
	     {VK_STEREO_REMAP_FAULT_SUBMIT, VK_STEREO_REMAP_FAULT_TIMEOUT, VK_STEREO_REMAP_FAULT_DEVICE_LOST}) {
		INFO("fault " << (int)fault);
		const vk_run broken = run_vk_camera("1", fault, fault == VK_STEREO_REMAP_FAULT_TIMEOUT);
		CHECK(broken.frames >= 1);
		CHECK(broken.cpu_frames >= 1);
		CHECK(broken.failures == 1);
		CHECK((broken.first == off.first));
		CHECK((broken.last == off.first));
		CHECK(broken.devices_closed == 0);
	}
}
#endif // XRT_HAVE_STEREO_CAMERA_VK_REMAP

TEST_CASE("manager + UVC fake: the source's remap stands in for the CPU remap, never for RAW",
          "[stereo_camera_manager][gpu_remap]")
{
	// #3043: once the refinement replaces the pass-through with real maps, a
	// UVC source that can remap (the fake does it on the CPU, as the Media
	// Foundation backend does on the GPU) gets them and its frames are used as
	// the rectified image. A RAW stream needs the source's own frames: the
	// remap stops while one is started and resumes after.
	if (u_stereo_rectify_have_neon() && std::getenv("DXR_STEREO_RECTIFY_GRID") == nullptr) {
		SKIP("this build's maps are grids (no per-pixel taps): the CPU rectifies");
	}
	u_stereo_uvc_config cfg = fake_config();
	scm_fixture *f = scm_create(&cfg);
	REQUIRE(f != nullptr);
	xrt_stereo_camera_properties p;
	REQUIRE(scm_properties(f, 0, &p) == XRT_SUCCESS);
	xrt_stereo_camera_stream_request req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RECTIFIED,
	                                        XRT_STEREO_CAMERA_FORMAT_NV12,
	                                        XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t rect_id = 0;
	REQUIRE(scm_stream_create(f, &req, &rect_id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, rect_id) == XRT_SUCCESS);

	// The newest frame of stream @p id within @p ms; its luma dy (right - left).
	// The fixture maps one stream at a time: this one first.
	auto newest_dy = [&](uint64_t id, int ms, double *out_dy) {
		xrt_stereo_camera_stream_layout l;
		REQUIRE(scm_stream_map(f, id, &l) == XRT_SUCCESS);
		const int64_t t_end = os_monotonic_get_ns() + (int64_t)ms * 1000 * 1000;
		bool any = false;
		while (os_monotonic_get_ns() < t_end) {
			bool ready = false;
			xrt_stereo_camera_frame_info fi;
			const uint8_t *slot = nullptr;
			REQUIRE(scm_acquire(f, id, &ready, &fi, &slot) == XRT_SUCCESS);
			if (!ready) {
				os_nanosleep(5 * 1000 * 1000);
				continue;
			}
			size_t blocks = 0;
			*out_dy = row_offset(slot + fi.plane_offset[0], fi.row_pitch[0], 640, 480, &blocks);
			any = blocks > 20;
		}
		return any;
	};

	// 1. The correction lands and the source takes the remap over.
	const uint32_t base = u_stereo_uvc_fake_remapped_frames();
	xrt_stereo_camera_stream_stats st;
	std::memset(&st, 0, sizeof(st));
	wait_until(
	    [&] {
		    return scm_stats(f, rect_id, &st) == XRT_SUCCESS &&
		           st.refine_state == XRT_STEREO_CAMERA_REFINE_APPLIED &&
		           u_stereo_uvc_fake_remapped_frames() >= base + 10;
	    },
	    10000);
	const uint32_t remapped = u_stereo_uvc_fake_remapped_frames() - base;
	double dy = 99.0;
	REQUIRE(newest_dy(rect_id, 300, &dy));
	std::printf("[manager uvc remap] refine state %u, %u frame(s) remapped by the source, delivered dy %+.3f px\n",
	            st.refine_state, remapped, dy);
	CHECK(st.refine_state == XRT_STEREO_CAMERA_REFINE_APPLIED);
	CHECK(remapped >= 10);
	CHECK(std::fabs(dy) <= 0.3);

	// 2. A RAW stream: the source delivers its own frames again; both streams right.
	xrt_stereo_camera_stream_request raw_req = {p.camera_id, XRT_STEREO_CAMERA_OUTPUT_RAW,
	                                            XRT_STEREO_CAMERA_FORMAT_GRAY8,
	                                            XRT_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY, 0.0f};
	uint64_t raw_id = 0;
	REQUIRE(scm_stream_create(f, &raw_req, &raw_id) == XRT_SUCCESS);
	REQUIRE(scm_stream_start(f, raw_id) == XRT_SUCCESS);
	double raw_dy = 0.0;
	REQUIRE(newest_dy(raw_id, 300, &raw_dy));
	const uint32_t c1 = u_stereo_uvc_fake_remapped_frames();
	REQUIRE(newest_dy(raw_id, 300, &raw_dy));
	CHECK(u_stereo_uvc_fake_remapped_frames() == c1);
	CHECK(raw_dy == Catch::Approx(2.4).margin(0.35)); // the device's own misalignment
	REQUIRE(newest_dy(rect_id, 300, &dy));
	CHECK(std::fabs(dy) <= 0.3); // the CPU rectifies meanwhile

	// 3. RAW gone: the source remaps again.
	REQUIRE(scm_stream_destroy(f, raw_id) == XRT_SUCCESS);
	REQUIRE(newest_dy(rect_id, 300, &dy));
	const uint32_t c2 = u_stereo_uvc_fake_remapped_frames();
	REQUIRE(newest_dy(rect_id, 300, &dy));
	CHECK(u_stereo_uvc_fake_remapped_frames() > c2);
	CHECK(std::fabs(dy) <= 0.3);

	CHECK(scm_stream_destroy(f, rect_id) == XRT_SUCCESS);
	scm_destroy(f);
}
