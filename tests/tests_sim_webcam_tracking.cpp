// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The webcam eye tracker core (#1855; owned by sim_tracking, also
 *         compiled into sim_display for its deprecated WEBCAM_TRACKING
 *         alias) — everything but the face estimator and the real camera:
 *
 *  - geometry: hand-computed numbers for a known pinhole (90 deg over 640 px
 *    = f 320 px), the round trip through @ref sim_webcam_project for an
 *    off-axis head, mirroring, the mount offset, and rejection of unusable
 *    landmarks;
 *  - the one-euro filter: first sample passes, constant input is a fixed
 *    point, a step is approached monotonically, a larger beta follows faster,
 *    a stale timestamp changes nothing;
 *  - the smoothing of a measured pair: midpoint and separation apart, depth
 *    heavier than x and y, by capture time, reset by a new run;
 *  - the timeout + MANAGED blend: tracking up to 300 ms after the last face,
 *    then not; collapse to the nominal viewer; revival from it; the edge
 *    count the per-screen status publishes;
 *  - device + mode selection and the offset parser;
 *  - the WORKER end to end on the synthetic UVC backend with a fake
 *    estimator: frames flow at the camera rate, the known head comes back,
 *    "no face" never tracks, an unknown device never tracks, and destroy
 *    returns promptly. No real camera is ever opened;
 *  - the camera-space measurement (the calibration input) by hand;
 *  - the core through its host seam (@ref sim_webcam_settings): settings ->
 *    config, the WEBCAM_ESTIMATOR choice, the claimed camera, and a source
 *    built from settings tracking the known head on the synthetic camera;
 *  - the YuNet halves of the opt-in ONNX estimator that need no inference:
 *    frame -> tensor (reduction, luma pick, padding) and synthetic output
 *    tensors -> eye pixels in the source frame.
 */

#include "catch_amalgamated.hpp"

#include "sim_face_estimator.h"
#include "sim_face_yunet.h"
#include "sim_webcam_source.h"
#include "sim_webcam_tracker.h"
#include "sim_webcam_tracking.h"

#include "os/os_time.h"
#include "util/u_stereo_uvc.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

using Catch::Approx;

static const float kScreenH = 0.194f; // the sim default panel height
static const uint64_t kMs = 1000000ull;

static sim_face_landmarks
project_pair(const sim_webcam_config &cfg, uint32_t w, uint32_t h, const xrt_vec3 eyes[2])
{
	sim_face_landmarks lm{};
	lm.found = true;
	lm.confidence = 1.0f;
	for (int i = 0; i < 2; i++) {
		REQUIRE(sim_webcam_project(&cfg, kScreenH, w, h, &eyes[i], lm.eye_px[i]));
	}
	return lm;
}

TEST_CASE("webcam geometry: a known pinhole, by hand", "[sim_webcam]")
{
	sim_webcam_config cfg;
	sim_webcam_config_defaults(&cfg);
	cfg.hfov_deg = 90.0f; // f = 320 px over 640 px

	// Pupils 32 px apart, centred: Z = 320 * 0.063 / 32 = 0.63 m, straight out
	// from the camera, which sits at the top-centre of the panel.
	sim_face_landmarks lm{};
	lm.found = true;
	lm.eye_px[0][0] = 304.0f;
	lm.eye_px[0][1] = 240.0f;
	lm.eye_px[1][0] = 336.0f;
	lm.eye_px[1][1] = 240.0f;
	xrt_vec3 e[2];
	REQUIRE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e));
	CHECK(e[0].x == Approx(-0.0315f).margin(1e-6));
	CHECK(e[1].x == Approx(0.0315f).margin(1e-6));
	CHECK(e[0].y == Approx(kScreenH / 2).margin(1e-6));
	CHECK(e[0].z == Approx(0.63f).margin(1e-6));
	CHECK(e[1].z == Approx(0.63f).margin(1e-6));

	// The face 64 px to the image's RIGHT is the viewer's display LEFT (an
	// unmirrored webcam faces the viewer); 48 px down is lower on the panel.
	for (int i = 0; i < 2; i++) {
		lm.eye_px[i][0] += 64.0f;
		lm.eye_px[i][1] += 48.0f;
	}
	REQUIRE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e));
	const float mid_x = (e[0].x + e[1].x) / 2;
	CHECK(mid_x == Approx(-64.0f * 0.63f / 320.0f).margin(1e-6));
	CHECK(e[0].y == Approx(kScreenH / 2 - 48.0f * 0.63f / 320.0f).margin(1e-6));
	CHECK(e[0].x < e[1].x); // [0] is always the viewer's left

	// Mirrored source: the same pixels are the other side.
	cfg.mirrored = true;
	REQUIRE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e));
	CHECK((e[0].x + e[1].x) / 2 == Approx(64.0f * 0.63f / 320.0f).margin(1e-6));
	cfg.mirrored = false;

	// The mount offset moves the camera, and so every eye, by the same amount.
	cfg.cam_offset_m[0] = 0.010f;
	cfg.cam_offset_m[1] = 0.015f;
	cfg.cam_offset_m[2] = -0.005f;
	xrt_vec3 o[2];
	REQUIRE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, o));
	sim_webcam_config cfg0 = cfg;
	cfg0.cam_offset_m[0] = cfg0.cam_offset_m[1] = cfg0.cam_offset_m[2] = 0.0f;
	REQUIRE(sim_webcam_landmarks_to_eyes(&cfg0, kScreenH, 640, 480, &lm, e));
	CHECK(o[0].x - e[0].x == Approx(0.010f).margin(1e-6));
	CHECK(o[0].y - e[0].y == Approx(0.015f).margin(1e-6));
	CHECK(o[0].z - e[0].z == Approx(-0.005f).margin(1e-6));
}

TEST_CASE("webcam geometry: the camera-space measurement", "[sim_webcam]")
{
	sim_webcam_config cfg;
	sim_webcam_config_defaults(&cfg);
	cfg.hfov_deg = 90.0f; // f = 320 px over 640 px

	// Centred pupils 32 px apart: both eyes 0.63 m out, 31.5 mm either side.
	sim_face_landmarks lm{};
	lm.found = true;
	lm.eye_px[0][0] = 336.0f; // image right first: the order must not matter
	lm.eye_px[0][1] = 240.0f;
	lm.eye_px[1][0] = 304.0f;
	lm.eye_px[1][1] = 240.0f;
	sim_webcam_camera_eyes c{};
	REQUIRE(sim_webcam_landmarks_to_camera(&cfg, 640, 480, &lm, &c));
	const float d = std::sqrt(0.0315f * 0.0315f + 0.63f * 0.63f);
	for (int e = 0; e < 2; e++) {
		CHECK(c.distance_m[e] == Approx(d).margin(1e-5));
		const float n =
		    std::sqrt(c.dir[e][0] * c.dir[e][0] + c.dir[e][1] * c.dir[e][1] + c.dir[e][2] * c.dir[e][2]);
		CHECK(n == Approx(1.0f).margin(1e-5));
		CHECK(c.dir[e][1] == Approx(0.0f).margin(1e-6));
		CHECK(c.dir[e][2] == Approx(0.63f / d).margin(1e-5));
	}
	CHECK(c.dir[0][0] == Approx(-0.0315f / d).margin(1e-5)); // [0] = viewer's left (-X)
	CHECK(c.dir[1][0] == Approx(0.0315f / d).margin(1e-5));

	// Camera space is the display frame moved to the camera (no tilt in this
	// model): camera position + distance * dir == the display-space eye.
	for (int i = 0; i < 2; i++) {
		lm.eye_px[i][0] += 40.0f;
		lm.eye_px[i][1] -= 30.0f;
	}
	cfg.cam_offset_m[0] = 0.01f;
	cfg.cam_offset_m[1] = 0.02f;
	xrt_vec3 eyes[2];
	REQUIRE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, eyes));
	REQUIRE(sim_webcam_landmarks_to_camera(&cfg, 640, 480, &lm, &c));
	const float cam[3] = {0.01f, kScreenH / 2 + 0.02f, 0.0f};
	for (int e = 0; e < 2; e++) {
		CHECK(cam[0] + c.distance_m[e] * c.dir[e][0] == Approx(eyes[e].x).margin(1e-5));
		CHECK(cam[1] + c.distance_m[e] * c.dir[e][1] == Approx(eyes[e].y).margin(1e-5));
		CHECK(cam[2] + c.distance_m[e] * c.dir[e][2] == Approx(eyes[e].z).margin(1e-5));
	}

	// Same usability rules as the display mapping.
	lm.found = false;
	CHECK_FALSE(sim_webcam_landmarks_to_camera(&cfg, 640, 480, &lm, &c));
}

TEST_CASE("webcam geometry: round trip for an off-axis head, any FOV", "[sim_webcam]")
{
	const float fovs[] = {50.0f, 70.0f, 95.0f};
	const uint32_t sizes[][2] = {{640, 480}, {1280, 720}};
	for (float fov : fovs) {
		for (auto &sz : sizes) {
			sim_webcam_config cfg;
			sim_webcam_config_defaults(&cfg);
			cfg.hfov_deg = fov;
			// A 63 mm pair, 12 cm right, 3 cm below centre, 55 cm out.
			const xrt_vec3 truth[2] = {{0.12f - 0.0315f, -0.03f, 0.55f}, {0.12f + 0.0315f, -0.03f, 0.55f}};
			sim_face_landmarks lm = project_pair(cfg, sz[0], sz[1], truth);
			xrt_vec3 e[2];
			REQUIRE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, sz[0], sz[1], &lm, e));
			for (int i = 0; i < 2; i++) {
				CHECK(e[i].x == Approx(truth[i].x).margin(1e-4));
				CHECK(e[i].y == Approx(truth[i].y).margin(1e-4));
				CHECK(e[i].z == Approx(truth[i].z).margin(1e-4));
			}
		}
	}
}

TEST_CASE("webcam geometry: unusable landmarks are no face", "[sim_webcam]")
{
	sim_webcam_config cfg;
	sim_webcam_config_defaults(&cfg);
	xrt_vec3 e[2];
	sim_face_landmarks lm{};
	CHECK_FALSE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e)); // not found
	lm.found = true;
	lm.eye_px[0][0] = lm.eye_px[1][0] = 320.0f; // coincident pupils
	lm.eye_px[0][1] = lm.eye_px[1][1] = 240.0f;
	CHECK_FALSE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e));
	lm.eye_px[1][0] = 322.0f; // 2 px apart: ~14 m away -> beyond 5 m
	CHECK_FALSE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e));
	lm.eye_px[0][0] = 10.0f; // 620 px apart: ~4.6 cm -> closer than 10 cm
	lm.eye_px[1][0] = 630.0f;
	CHECK_FALSE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 640, 480, &lm, e));
	CHECK_FALSE(sim_webcam_landmarks_to_eyes(&cfg, kScreenH, 0, 0, &lm, e)); // no image
}

TEST_CASE("webcam smoothing: one-euro filter", "[sim_webcam]")
{
	const uint64_t dt = 33 * kMs;

	sim_one_euro f;
	sim_one_euro_reset(&f);
	CHECK(sim_one_euro_filter(&f, 1.0f, 0.0f, 1.0f, 0.5f, 1000 * kMs) == 0.5f); // first sample passes
	for (int i = 1; i <= 10; i++) {
		CHECK(sim_one_euro_filter(&f, 1.0f, 0.0f, 1.0f, 0.5f, 1000 * kMs + i * dt) == Approx(0.5f));
	}

	// A 10 cm step is approached monotonically, never overshot.
	float prev = 0.5f;
	for (int i = 11; i <= 60; i++) {
		const float y = sim_one_euro_filter(&f, 1.0f, 0.0f, 1.0f, 0.6f, 1000 * kMs + i * dt);
		CHECK(y >= prev);
		CHECK(y <= 0.6f + 1e-6f);
		prev = y;
	}
	CHECK(prev == Approx(0.6f).margin(0.002));

	// A stale or repeated timestamp returns the previous output unchanged.
	CHECK(sim_one_euro_filter(&f, 1.0f, 0.0f, 1.0f, 9.0f, 1000 * kMs) == prev);

	// Speed raises the cutoff: with beta the first step response is closer.
	sim_one_euro slow, fast;
	sim_one_euro_reset(&slow);
	sim_one_euro_reset(&fast);
	sim_one_euro_filter(&slow, 1.0f, 0.0f, 1.0f, 0.0f, 0);
	sim_one_euro_filter(&fast, 1.0f, 5.0f, 1.0f, 0.0f, 0);
	const float ys = sim_one_euro_filter(&slow, 1.0f, 0.0f, 1.0f, 0.1f, dt);
	const float yf = sim_one_euro_filter(&fast, 1.0f, 5.0f, 1.0f, 0.1f, dt);
	CHECK(yf > ys);
}

//! Uniform in [-1, 1], the same on every platform.
static float
jitter(uint32_t &state)
{
	state = state * 1664525u + 1013904223u;
	return (float)(state >> 8) / 8388608.0f - 1.0f;
}

TEST_CASE("webcam smoothing: midpoint and separation apart, depth heavier", "[sim_webcam]")
{
	sim_webcam_config cfg;
	sim_webcam_config_defaults(&cfg);
	CHECK(cfg.euro_depth_min_cutoff_hz < cfg.euro_min_cutoff_hz);

	auto mid = [](const xrt_vec3 e[2]) {
		return xrt_vec3{(e[0].x + e[1].x) / 2, (e[0].y + e[1].y) / 2, (e[0].z + e[1].z) / 2};
	};

	SECTION("the same step on every axis: x and y follow alike, z later, the separation not at all")
	{
		sim_webcam_track_state s;
		sim_webcam_track_reset(&s);
		const xrt_vec3 a[2] = {{-0.0315f, 0.f, 0.6f}, {0.0315f, 0.f, 0.6f}};
		const xrt_vec3 b[2] = {{-0.0315f + 0.03f, 0.03f, 0.63f}, {0.0315f + 0.03f, 0.03f, 0.63f}};
		uint64_t t = 1000 * kMs;
		sim_webcam_track_update(&s, &cfg, true, a, t);
		float px = 0.f, pz = 0.f;
		for (int i = 0; i < 30; i++) {
			t += 33 * kMs;
			sim_webcam_track_update(&s, &cfg, true, b, t);
			const xrt_vec3 m = mid(s.eyes);
			const float x = m.x, z = m.z - 0.6f;
			CHECK(m.y == Approx(x).margin(1e-6));
			CHECK(z < x);
			CHECK(x >= px); // monotonic, no overshoot
			CHECK(z >= pz);
			CHECK(x <= 0.03f + 1e-6f);
			CHECK(s.eyes[1].x - s.eyes[0].x == Approx(0.063f).margin(1e-6));
			CHECK(s.eyes[1].y - s.eyes[0].y == Approx(0.0f).margin(1e-6));
			CHECK(s.eyes[1].z - s.eyes[0].z == Approx(0.0f).margin(1e-6));
			px = x;
			pz = z;
		}
		CHECK(pz > 0.8f * 0.03f); // later, not lost
	}

	SECTION("a noisy pair at rest: depth and separation come out calmer than eye by eye")
	{
		sim_webcam_track_state s;
		sim_webcam_track_reset(&s);
		sim_one_euro eye[2][3];
		for (auto &e : eye) {
			for (auto &f : e) {
				sim_one_euro_reset(&f);
			}
		}
		uint32_t rng = 1;
		double z_new = 0, z_old = 0, s_new = 0, s_old = 0;
		uint64_t t = 1000 * kMs;
		for (int i = 0; i < 900; i++) {
			t += (uint64_t)(33 + (i % 3)) * kMs;
			const float dz = 0.02f * jitter(rng); // the pair's depth is ONE measurement
			xrt_vec3 e[2] = {{-0.0315f, 0.f, 0.6f + dz}, {0.0315f, 0.f, 0.6f + dz}};
			for (auto &v : e) {
				v.x += 0.002f * jitter(rng);
				v.y += 0.002f * jitter(rng);
			}
			sim_webcam_track_update(&s, &cfg, true, e, t);
			float o[2][3];
			for (int k = 0; k < 2; k++) {
				const float in[3] = {e[k].x, e[k].y, e[k].z};
				for (int c = 0; c < 3; c++) {
					o[k][c] = sim_one_euro_filter(&eye[k][c], 1.0f, 1.5f, 1.0f, in[c], t);
				}
			}
			if (i < 60) {
				continue;
			}
			z_new += std::pow(mid(s.eyes).z - 0.6f, 2);
			z_old += std::pow((o[0][2] + o[1][2]) / 2 - 0.6f, 2);
			for (int c = 0; c < 2; c++) {
				const float want = c == 0 ? 0.063f : 0.0f;
				const float now = c == 0 ? s.eyes[1].x - s.eyes[0].x : s.eyes[1].y - s.eyes[0].y;
				s_new += std::pow(now - want, 2);
				s_old += std::pow(o[1][c] - o[0][c] - want, 2);
			}
		}
		CHECK(std::sqrt(z_new) < 0.85 * std::sqrt(z_old));
		CHECK(std::sqrt(s_new) < 0.85 * std::sqrt(s_old));
	}

	SECTION("dt is the capture time: a dropped frame catches up")
	{
		// The same path sampled every 33 ms and with every other frame missing
		// ends up in nearly the same place; filtering per call would lag by half.
		auto run = [&](int stride) {
			sim_webcam_track_state s;
			sim_webcam_track_reset(&s);
			for (int i = 0; i <= 60; i += stride) {
				const float x = 0.1f * (float)i / 60.0f, z = 0.6f + x;
				const xrt_vec3 e[2] = {{x - 0.0315f, 0.f, z}, {x + 0.0315f, 0.f, z}};
				sim_webcam_track_update(&s, &cfg, true, e, 1000 * kMs + (uint64_t)i * 33 * kMs);
			}
			return mid(s.eyes);
		};
		const xrt_vec3 every = run(1), half = run(2);
		CHECK(half.x == Approx(every.x).margin(0.002));
		CHECK(half.z == Approx(every.z).margin(0.002));
	}

	SECTION("a new run starts from its own first measurement")
	{
		sim_webcam_track_state s;
		sim_webcam_track_reset(&s);
		const xrt_vec3 a[2] = {{-0.03f, 0.f, 0.6f}, {0.03f, 0.f, 0.6f}};
		const xrt_vec3 b[2] = {{0.1f, 0.05f, 0.9f}, {0.15f, 0.08f, 0.9f}};
		sim_webcam_track_update(&s, &cfg, true, a, 1000 * kMs);
		sim_webcam_track_update(&s, &cfg, true, b, 1000 * kMs + cfg.timeout_ns + 1);
		for (int i = 0; i < 2; i++) {
			CHECK(s.eyes[i].x == Approx(b[i].x).margin(1e-6));
			CHECK(s.eyes[i].y == Approx(b[i].y).margin(1e-6));
			CHECK(s.eyes[i].z == Approx(b[i].z).margin(1e-6));
		}
	}
}

TEST_CASE("webcam tracking: 300 ms timeout, MANAGED collapse + revival, edges", "[sim_webcam]")
{
	sim_webcam_config cfg;
	sim_webcam_config_defaults(&cfg);
	REQUIRE(cfg.timeout_ns == 300 * kMs);
	const xrt_vec3 nominal[2] = {{-0.03f, 0.1f, 0.65f}, {0.03f, 0.1f, 0.65f}};
	const xrt_vec3 head[2] = {{0.07f, 0.0f, 0.5f}, {0.133f, 0.0f, 0.5f}};

	sim_webcam_track_state s;
	sim_webcam_track_reset(&s);
	sim_webcam_eyes out;

	// Never a face: nominal, not tracking, no edges.
	sim_webcam_track_sample(&s, &cfg, nominal, 5000 * kMs, &out);
	CHECK_FALSE(out.is_tracking);
	CHECK(out.eyes[0].x == nominal[0].x);
	CHECK(out.edges == 0);

	// Faces every 33 ms from t0: tracking; revival eases in from nominal.
	const uint64_t t0 = 10000 * kMs;
	uint64_t t = t0;
	for (; t <= t0 + 600 * kMs; t += 33 * kMs) {
		sim_webcam_track_update(&s, &cfg, true, head, t);
	}
	const uint64_t last = t - 33 * kMs;
	sim_webcam_track_sample(&s, &cfg, nominal, t0, &out);
	CHECK(out.is_tracking);
	CHECK(out.weight == Approx(0.0f)); // first face: still at nominal
	CHECK(out.eyes[0].x == Approx(nominal[0].x));
	sim_webcam_track_sample(&s, &cfg, nominal, t0 + 150 * kMs, &out);
	CHECK(out.weight > 0.0f);
	CHECK(out.weight < 1.0f);
	sim_webcam_track_sample(&s, &cfg, nominal, last, &out);
	CHECK(out.is_tracking);
	CHECK(out.weight == Approx(1.0f));
	CHECK(out.eyes[0].x == Approx(head[0].x).margin(1e-5));
	CHECK(out.eyes[1].z == Approx(head[1].z).margin(1e-5));
	CHECK(out.edges == 1);

	// No face for 299 ms: still tracking. 301 ms: lost — but the eyes have
	// not jumped; they collapse to nominal over collapse_ns.
	sim_webcam_track_update(&s, &cfg, false, head, last + 100 * kMs); // no-face frames change nothing
	sim_webcam_track_sample(&s, &cfg, nominal, last + 299 * kMs, &out);
	CHECK(out.is_tracking);
	sim_webcam_track_sample(&s, &cfg, nominal, last + 301 * kMs, &out);
	CHECK_FALSE(out.is_tracking);
	CHECK(out.edges == 2);
	CHECK(out.weight == Approx(1.0f).margin(0.01));
	sim_webcam_track_sample(&s, &cfg, nominal, last + 300 * kMs + cfg.collapse_ns / 2, &out);
	CHECK(out.weight == Approx(0.5f).margin(0.01));
	sim_webcam_track_sample(&s, &cfg, nominal, last + 300 * kMs + cfg.collapse_ns, &out);
	CHECK(out.weight == 0.0f);
	CHECK(out.eyes[0].x == Approx(nominal[0].x));
	CHECK(out.eyes[1].y == Approx(nominal[1].y));

	// Re-acquired after the collapse: a new run (edge 3), revived from 0.
	const uint64_t t1 = last + 2000 * kMs;
	sim_webcam_track_update(&s, &cfg, true, head, t1);
	sim_webcam_track_sample(&s, &cfg, nominal, t1, &out);
	CHECK(out.is_tracking);
	CHECK(out.edges == 3);
	CHECK(out.weight == Approx(0.0f));
	sim_webcam_track_sample(&s, &cfg, nominal, t1 + cfg.revive_ns, &out);
	CHECK(out.weight == Approx(1.0f));

	// Re-acquired MID-collapse: the blend continues from where it was.
	const uint64_t lost = t1 + 300 * kMs;
	const uint64_t t2 = lost + cfg.collapse_ns / 2;
	sim_webcam_eyes before;
	sim_webcam_track_sample(&s, &cfg, nominal, t2, &before);
	sim_webcam_track_update(&s, &cfg, true, head, t2);
	sim_webcam_track_sample(&s, &cfg, nominal, t2, &out);
	CHECK(out.weight == Approx(before.weight).margin(1e-5));
	CHECK(out.edges == 5);
}

TEST_CASE("webcam selection: device by index or name, mode near 640 wide", "[sim_webcam]")
{
	u_stereo_uvc_device d[3]{};
	std::strcpy(d[0].name, "Integrated Camera");
	std::strcpy(d[1].name, "Logitech BRIO");
	std::strcpy(d[2].name, "USB2.0 HD UVC WebCam");
	CHECK(sim_webcam_select_device(d, 3, nullptr) == 0);
	CHECK(sim_webcam_select_device(d, 3, "") == 0);
	CHECK(sim_webcam_select_device(d, 3, "2") == 2);
	CHECK(sim_webcam_select_device(d, 3, "3") == -1);
	CHECK(sim_webcam_select_device(d, 3, "brio") == 1);
	CHECK(sim_webcam_select_device(d, 3, "WEBCAM") == 2);
	CHECK(sim_webcam_select_device(d, 3, "nope") == -1);
	CHECK(sim_webcam_select_device(d, 0, nullptr) == -1);

	u_stereo_uvc_mode m[] = {{1920, 1080, 30}, {640, 480, 30}, {640, 480, 60}, {640, 360, 60}, {320, 240, 120}};
	u_stereo_uvc_mode out{};
	REQUIRE(sim_webcam_select_mode(m, 5, &out));
	CHECK(out.width == 640);
	CHECK(out.height == 360); // 60 fps ties; the smaller frame is cheaper
	CHECK(out.fps == Approx(60.0f));
	CHECK_FALSE(sim_webcam_select_mode(m, 0, &out));

	float off[3] = {9, 9, 9};
	CHECK(sim_webcam_parse_offset_mm(" 10, -5.5 ,2", off));
	CHECK(off[0] == Approx(0.010f));
	CHECK(off[1] == Approx(-0.0055f));
	CHECK(off[2] == Approx(0.002f));
	CHECK_FALSE(sim_webcam_parse_offset_mm("10,5", off));
	CHECK_FALSE(sim_webcam_parse_offset_mm("10,5,2,1", off));
	CHECK(off[0] == Approx(0.010f)); // untouched on failure
}


/*
 * The worker, end to end, on the synthetic UVC backend.
 */

struct fake_estimator
{
	sim_face_estimator base;
	sim_webcam_config cfg;
	xrt_vec3 head[2];
	std::atomic<bool> face;
	std::atomic<int> calls;
};

static bool
fake_estimate(sim_face_estimator *est, const u_stereo_uvc_raw_frame *frame, sim_face_landmarks *out)
{
	fake_estimator *f = reinterpret_cast<fake_estimator *>(est);
	f->calls++;
	if (!f->face) {
		out->found = false;
		return true;
	}
	out->found = true;
	for (int i = 0; i < 2; i++) {
		sim_webcam_project(&f->cfg, kScreenH, frame->width, frame->height, &f->head[i], out->eye_px[i]);
	}
	return true;
}

static void
fake_destroy(sim_face_estimator *)
{}

static bool
wait_until(const std::function<bool()> &pred, int ms)
{
	for (int waited = 0; waited < ms; waited += 10) {
		if (pred()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return pred();
}

TEST_CASE("webcam worker: synthetic camera + fake estimator, end to end", "[sim_webcam]")
{
	u_stereo_uvc_fake_params params{};
	params.pixel = U_STEREO_UVC_PIXEL_NV12;
	params.fps = 120.0f;
	u_stereo_uvc_backend backend;
	u_stereo_uvc_fake_backend_init(&backend, &params);

	sim_webcam_config cfg;
	sim_webcam_config_defaults(&cfg);
	fake_estimator est{};
	est.base.name = "fake";
	est.base.estimate = fake_estimate;
	est.base.destroy = fake_destroy;
	est.cfg = cfg;
	est.head[0] = {-0.05f - 0.0315f, 0.02f, 0.6f};
	est.head[1] = {-0.05f + 0.0315f, 0.02f, 0.6f};
	est.face = true;

	const xrt_vec3 nominal[2] = {{-0.03f, 0.1f, 0.65f}, {0.03f, 0.1f, 0.65f}};

	SECTION("a face is tracked to the known head")
	{
		sim_webcam_tracker *t = sim_webcam_tracker_create(&cfg, &backend, "synthetic", &est.base, kScreenH);
		REQUIRE(t != nullptr);
		REQUIRE(wait_until([&] { return sim_webcam_tracker_frame_count(t) >= 10; }, 3000));
		sim_webcam_eyes out;
		// Past the revival ramp, the reported eyes are the head.
		REQUIRE(wait_until(
		    [&] {
			    sim_webcam_tracker_sample(t, nominal, os_monotonic_get_ns(), &out);
			    return out.is_tracking && out.weight > 0.999f;
		    },
		    3000));
		for (int i = 0; i < 2; i++) {
			CHECK(out.eyes[i].x == Approx(est.head[i].x).margin(1e-3));
			CHECK(out.eyes[i].y == Approx(est.head[i].y).margin(1e-3));
			CHECK(out.eyes[i].z == Approx(est.head[i].z).margin(1e-3));
		}

		// The face leaves: within the timeout + a frame it is lost.
		est.face = false;
		REQUIRE(wait_until(
		    [&] {
			    sim_webcam_tracker_sample(t, nominal, os_monotonic_get_ns(), &out);
			    return !out.is_tracking;
		    },
		    2000));
		CHECK(out.edges == 2);

		const auto start = std::chrono::steady_clock::now();
		sim_webcam_tracker_destroy(&t);
		CHECK(t == nullptr);
		CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1000));
	}

	SECTION("no face: frames flow, never tracking, nominal eyes")
	{
		est.face = false;
		sim_webcam_tracker *t = sim_webcam_tracker_create(&cfg, &backend, nullptr, &est.base, kScreenH);
		REQUIRE(t != nullptr);
		REQUIRE(wait_until([&] { return sim_webcam_tracker_frame_count(t) >= 5; }, 3000));
		sim_webcam_eyes out;
		sim_webcam_tracker_sample(t, nominal, os_monotonic_get_ns(), &out);
		CHECK_FALSE(out.is_tracking);
		CHECK(out.eyes[0].x == nominal[0].x);
		sim_webcam_tracker_destroy(&t);
	}

	SECTION("an unknown device: never opened, never tracking, clean destroy")
	{
		sim_webcam_tracker *t =
		    sim_webcam_tracker_create(&cfg, &backend, "no such camera", &est.base, kScreenH);
		REQUIRE(t != nullptr);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		CHECK(sim_webcam_tracker_frame_count(t) == 0);
		CHECK(est.calls == 0);
		sim_webcam_eyes out;
		sim_webcam_tracker_sample(t, nominal, os_monotonic_get_ns(), &out);
		CHECK_FALSE(out.is_tracking);
		sim_webcam_tracker_destroy(&t);
	}

	SECTION("bad arguments are refused")
	{
		CHECK(sim_webcam_tracker_create(&cfg, &backend, nullptr, nullptr, kScreenH) == nullptr);
		u_stereo_uvc_backend empty{};
		CHECK(sim_webcam_tracker_create(&cfg, &empty, nullptr, &est.base, kScreenH) == nullptr);
	}
}

TEST_CASE("webcam estimator: the default build ships none, so the camera stays shut", "[sim_webcam]")
{
	// The default build compiles the stub: the slot reports unavailable, and
	// both hosts then never advertise tracking or open a camera. Compiled
	// against the real stub. A build that adds an estimator flips these together.
	CHECK_FALSE(sim_face_estimator_default_available(nullptr));
	CHECK(sim_face_estimator_create_default(nullptr) == nullptr);
	CHECK(std::string(sim_face_estimator_default_name()) == "none");
}


/*
 * The core through its host seam: a map-backed sim_webcam_settings stands in
 * for either host (sim_tracking's get_setting, sim_display's shim).
 */

struct map_settings
{
	std::map<std::string, std::string> kv;
	std::atomic<int> reads{0};

	sim_webcam_settings
	iface()
	{
		return sim_webcam_settings{&map_settings::get, this};
	}

	static bool
	get(void *ctx, const char *key, char *buf, size_t cap)
	{
		map_settings *m = static_cast<map_settings *>(ctx);
		m->reads++;
		auto it = m->kv.find(key);
		if (it == m->kv.end()) {
			buf[0] = '\0';
			return false;
		}
		snprintf(buf, cap, "%s", it->second.c_str());
		return true;
	}
};

TEST_CASE("webcam core seam: settings -> config, estimator choice, claimed camera", "[sim_webcam]")
{
	map_settings m;
	sim_webcam_settings s = m.iface();

	SECTION("defaults when the host sets nothing")
	{
		sim_webcam_config cfg;
		sim_webcam_config_from_settings(&s, &cfg);
		CHECK(cfg.hfov_deg == Approx(SIM_WEBCAM_DEFAULT_HFOV_DEG));
		CHECK(cfg.ipd_m == Approx(SIM_WEBCAM_DEFAULT_IPD_M));
		CHECK_FALSE(cfg.mirrored);
		CHECK(m.reads > 0); // read through the seam, not around it
	}

	SECTION("every camera-model knob is read by the shared key name")
	{
		m.kv["WEBCAM_HFOV_DEG"] = "90";
		m.kv["WEBCAM_IPD_MM"] = "60";
		m.kv["WEBCAM_OFFSET_MM"] = "10,-5,2";
		m.kv["WEBCAM_MIRROR"] = "1";
		sim_webcam_config cfg;
		sim_webcam_config_from_settings(&s, &cfg);
		CHECK(cfg.hfov_deg == Approx(90.0f));
		CHECK(cfg.ipd_m == Approx(0.060f));
		CHECK(cfg.cam_offset_m[0] == Approx(0.010f));
		CHECK(cfg.cam_offset_m[1] == Approx(-0.005f));
		CHECK(cfg.cam_offset_m[2] == Approx(0.002f));
		CHECK(cfg.mirrored);
	}

	SECTION("out-of-range values keep the defaults")
	{
		m.kv["WEBCAM_HFOV_DEG"] = "500";
		m.kv["WEBCAM_IPD_MM"] = "5";
		m.kv["WEBCAM_MIRROR"] = "off";
		sim_webcam_config cfg;
		sim_webcam_config_from_settings(&s, &cfg);
		CHECK(cfg.hfov_deg == Approx(SIM_WEBCAM_DEFAULT_HFOV_DEG));
		CHECK(cfg.ipd_m == Approx(SIM_WEBCAM_DEFAULT_IPD_M));
		CHECK_FALSE(cfg.mirrored);
	}

	SECTION("WEBCAM_ESTIMATOR: the stub build has nothing usable whatever is asked")
	{
		CHECK_FALSE(sim_webcam_estimator_usable(&s)); // auto -> the stub -> no
		m.kv["WEBCAM_ESTIMATOR"] = "none";
		CHECK_FALSE(sim_webcam_estimator_usable(&s));
		m.kv["WEBCAM_ESTIMATOR"] = "yunet-onnx"; // not built in here
		CHECK_FALSE(sim_webcam_estimator_usable(&s));
	}

	SECTION("a source built from settings refuses to run without an estimator")
	{
		sim_webcam_source_params p{};
		p.settings = &s;
		p.screen_h_m = kScreenH;
		CHECK(sim_webcam_source_create(&p) == nullptr);
		p.settings = nullptr;
		CHECK(sim_webcam_source_create(&p) == nullptr);
	}

	SECTION("the claimed camera is WEBCAM_DEVICE's pick, by index or name")
	{
		u_stereo_uvc_fake_params params{};
		params.pixel = U_STEREO_UVC_PIXEL_NV12;
		params.fps = 30.0f;
		u_stereo_uvc_backend backend;
		u_stereo_uvc_fake_backend_init(&backend, &params);

		sim_webcam_camera_info info{};
		CHECK(sim_webcam_selected_camera(&s, &backend, &info) == 1); // unset = the first
		CHECK(std::string(info.id) == "dxr-fake-uvc");
		CHECK(std::string(info.key) == "dxr-fake-uvc"); // no VID:PID -> the OS id
		m.kv["WEBCAM_DEVICE"] = "0";
		CHECK(sim_webcam_selected_camera(&s, &backend, &info) == 1);
		m.kv["WEBCAM_DEVICE"] = "SYNTHETIC";
		CHECK(sim_webcam_selected_camera(&s, &backend, &info) == 1);
		m.kv["WEBCAM_DEVICE"] = "1";
		CHECK(sim_webcam_selected_camera(&s, &backend, &info) == 0);
		m.kv["WEBCAM_DEVICE"] = "no such camera";
		CHECK(sim_webcam_selected_camera(&s, &backend, nullptr) == 0);
	}
}

TEST_CASE("webcam YuNet: frame -> tensor", "[sim_webcam]")
{
	sim_yunet_plan plan{};
	REQUIRE(sim_yunet_make_plan(640, 480, SIM_YUNET_NET_WIDTH, &plan));
	CHECK(plan.net_w == 320);
	CHECK(plan.net_h == 240);
	CHECK(plan.pad_w == 320);
	CHECK(plan.pad_h == 256);
	CHECK(plan.src_per_net == Approx(2.0f));

	sim_yunet_plan small{};
	REQUIRE(sim_yunet_make_plan(200, 100, SIM_YUNET_NET_WIDTH, &small));
	CHECK(small.net_w == 200); // never upscaled
	CHECK(small.pad_w == 224);
	CHECK(small.pad_h == 128);
	CHECK_FALSE(sim_yunet_make_plan(0, 480, SIM_YUNET_NET_WIDTH, &small));

	const size_t plane = (size_t)plan.pad_w * plan.pad_h;
	REQUIRE(sim_yunet_tensor_floats(&plan) == 3 * plane);
	std::vector<float> t(sim_yunet_tensor_floats(&plan), -1.0f);

	SECTION("NV12: left half dark, right half bright, padding zero, channels equal")
	{
		std::vector<uint8_t> y(640 * 480), uv(640 * 240, 128);
		for (uint32_t r = 0; r < 480; r++) {
			for (uint32_t c = 0; c < 640; c++) {
				y[r * 640 + c] = c < 320 ? 0 : 200;
			}
		}
		u_stereo_uvc_raw_frame f{};
		f.pixel = U_STEREO_UVC_PIXEL_NV12;
		f.width = 640;
		f.height = 480;
		f.planes[0] = y.data();
		f.planes[1] = uv.data();
		f.pitches[0] = f.pitches[1] = 640;
		REQUIRE(sim_yunet_fill_tensor(&f, &plan, t.data()));
		CHECK(t[100 * plan.pad_w + 10] == Approx(0.0f));
		CHECK(t[100 * plan.pad_w + 300] == Approx(200.0f));
		CHECK(t[250 * plan.pad_w + 300] == 0.0f); // padding row
		for (size_t i = 0; i < plane; i += 997) {
			CHECK(t[plane + i] == t[i]);
			CHECK(t[2 * plane + i] == t[i]);
		}
	}

	SECTION("YUY2: luma only, chroma ignored")
	{
		std::vector<uint8_t> px(640 * 2 * 480);
		for (size_t i = 0; i < px.size(); i += 2) {
			px[i] = 50;      // Y
			px[i + 1] = 230; // U / V
		}
		u_stereo_uvc_raw_frame f{};
		f.pixel = U_STEREO_UVC_PIXEL_YUY2;
		f.width = 640;
		f.height = 480;
		f.planes[0] = px.data();
		f.pitches[0] = 640 * 2;
		REQUIRE(sim_yunet_fill_tensor(&f, &plan, t.data()));
		CHECK(t[0] == Approx(50.0f));
		CHECK(t[239 * plan.pad_w + 319] == Approx(50.0f));
	}

	SECTION("a frame that is not the planned size is refused")
	{
		std::vector<uint8_t> y(320 * 240);
		u_stereo_uvc_raw_frame f{};
		f.pixel = U_STEREO_UVC_PIXEL_NV12;
		f.width = 320;
		f.height = 240;
		f.planes[0] = y.data();
		f.pitches[0] = 320;
		CHECK_FALSE(sim_yunet_fill_tensor(&f, &plan, t.data()));
	}
}

TEST_CASE("webcam YuNet: output tensors -> eye pixels", "[sim_webcam]")
{
	sim_yunet_plan plan{};
	REQUIRE(sim_yunet_make_plan(640, 480, SIM_YUNET_NET_WIDTH, &plan));

	// Strides 8, 16, 32 over a 320 x 256 tensor.
	const uint32_t strides[SIM_YUNET_STRIDES] = {8, 16, 32};
	std::vector<float> cls[SIM_YUNET_STRIDES], obj[SIM_YUNET_STRIDES], kps[SIM_YUNET_STRIDES];
	sim_yunet_head heads[SIM_YUNET_STRIDES];
	for (int h = 0; h < SIM_YUNET_STRIDES; h++) {
		const size_t rows = (size_t)(plan.pad_w / strides[h]) * (plan.pad_h / strides[h]);
		cls[h].assign(rows, 0.0f);
		obj[h].assign(rows, 0.0f);
		kps[h].assign(rows * 10, 0.0f);
		heads[h] = {cls[h].data(), obj[h].data(), kps[h].data(), rows};
	}

	sim_face_landmarks lm{};
	REQUIRE(sim_yunet_decode(&plan, heads, SIM_YUNET_SCORE_MIN, &lm));
	CHECK_FALSE(lm.found); // nothing scores

	// A weaker face at stride 8 and a stronger one at stride 16, col 5 row 3.
	const size_t weak = 7 * (plan.pad_w / 8) + 4;
	cls[0][weak] = 0.7f;
	obj[0][weak] = 0.7f;
	const size_t cell = 3 * (plan.pad_w / 16) + 5;
	cls[1][cell] = 0.9f;
	obj[1][cell] = 1.5f; // clamped to 1
	kps[1][cell * 10 + 0] = 0.25f;
	kps[1][cell * 10 + 1] = 0.5f;
	kps[1][cell * 10 + 2] = 1.75f;
	kps[1][cell * 10 + 3] = 0.5f;

	REQUIRE(sim_yunet_decode(&plan, heads, SIM_YUNET_SCORE_MIN, &lm));
	REQUIRE(lm.found);
	CHECK(lm.confidence == Approx(std::sqrt(0.9f)));
	// Network pixels ((k + col) * 16, (k + row) * 16), times 2 back to the frame.
	CHECK(lm.eye_px[0][0] == Approx((0.25f + 5) * 16 * 2));
	CHECK(lm.eye_px[0][1] == Approx((0.5f + 3) * 16 * 2));
	CHECK(lm.eye_px[1][0] == Approx((1.75f + 5) * 16 * 2));
	CHECK(lm.eye_px[1][1] == Approx((0.5f + 3) * 16 * 2));

	// Below the threshold is no face.
	cls[1][cell] = 0.2f;
	REQUIRE(sim_yunet_decode(&plan, heads, 0.8f, &lm));
	CHECK_FALSE(lm.found);

	// Outputs shaped for another input size are refused, not misread.
	heads[2].rows -= 1;
	CHECK_FALSE(sim_yunet_decode(&plan, heads, SIM_YUNET_SCORE_MIN, &lm));
	CHECK_FALSE(lm.found);
}

TEST_CASE("webcam core seam: a source from settings tracks the synthetic camera", "[sim_webcam]")
{
	u_stereo_uvc_fake_params params{};
	params.pixel = U_STEREO_UVC_PIXEL_NV12;
	params.fps = 120.0f;
	u_stereo_uvc_backend backend;
	u_stereo_uvc_fake_backend_init(&backend, &params);

	map_settings m;
	m.kv["WEBCAM_DEVICE"] = "synthetic";
	m.kv["WEBCAM_HFOV_DEG"] = "80";
	sim_webcam_settings s = m.iface();

	sim_webcam_config cfg;
	sim_webcam_config_from_settings(&s, &cfg);
	fake_estimator est{};
	est.base.name = "fake";
	est.base.estimate = fake_estimate;
	est.base.destroy = fake_destroy;
	est.cfg = cfg; // the estimator projects with the SAME model the settings produce
	est.head[0] = {0.04f - 0.0315f, -0.01f, 0.5f};
	est.head[1] = {0.04f + 0.0315f, -0.01f, 0.5f};
	est.face = true;

	sim_webcam_source_params p{};
	p.settings = &s;
	p.screen_h_m = kScreenH;
	p.backend = &backend;
	p.estimator = &est.base; // borrowed
	p.log_name = "test";
	sim_webcam_source *src = sim_webcam_source_create(&p);
	REQUIRE(src != nullptr);
	sim_webcam_tracker *t = sim_webcam_source_tracker(src);
	REQUIRE(t != nullptr);

	const xrt_vec3 nominal[2] = {{-0.03f, 0.1f, 0.65f}, {0.03f, 0.1f, 0.65f}};
	sim_webcam_eyes out;
	REQUIRE(wait_until(
	    [&] {
		    sim_webcam_tracker_sample(t, nominal, os_monotonic_get_ns(), &out);
		    return out.is_tracking && out.weight > 0.999f;
	    },
	    3000));
	CHECK(sim_webcam_tracker_state(t) == SIM_WEBCAM_TRACKER_RUNNING);
	for (int i = 0; i < 2; i++) {
		CHECK(out.eyes[i].x == Approx(est.head[i].x).margin(1e-3));
		CHECK(out.eyes[i].y == Approx(est.head[i].y).margin(1e-3));
		CHECK(out.eyes[i].z == Approx(est.head[i].z).margin(1e-3));
	}

	// The camera-space block: the synthetic camera's key, and camera + distance
	// * dir lands on the head (camera at the panel's top-centre, no offset).
	sim_webcam_camera_eyes cam{};
	uint64_t cam_ns = 0;
	char key[128];
	REQUIRE(sim_webcam_tracker_camera(t, os_monotonic_get_ns(), &cam, &cam_ns, key, sizeof(key)));
	CHECK(std::string(key) == "dxr-fake-uvc");
	CHECK(cam_ns > 0);
	for (int e = 0; e < 2; e++) {
		CHECK(0.0f + cam.distance_m[e] * cam.dir[e][0] == Approx(est.head[e].x).margin(1e-3));
		CHECK(kScreenH / 2 + cam.distance_m[e] * cam.dir[e][1] == Approx(est.head[e].y).margin(1e-3));
		CHECK(cam.distance_m[e] * cam.dir[e][2] == Approx(est.head[e].z).margin(1e-3));
	}

	// Face gone: no fresh camera measurement after the timeout.
	est.face = false;
	REQUIRE(wait_until(
	    [&] { return !sim_webcam_tracker_camera(t, os_monotonic_get_ns(), &cam, nullptr, nullptr, 0); }, 2000));

	sim_webcam_source_destroy(&src);
	CHECK(src == nullptr);
	CHECK(est.calls > 0); // the borrowed estimator was used, and not destroyed by the source
}
