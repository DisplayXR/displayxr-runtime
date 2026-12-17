// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The Vulkan stereo rectification (vk_stereo_remap) against the CPU
 *         path it stands in for (u_stereo_rectify's coarse grid, NEON where the
 *         build has it):
 *
 *  - byte-identical NV12 output: real calibrations at several sizes, grid steps
 *    8 / 16 / 32, tight and odd source pitches, black borders, a strong minify
 *    (the shader's per-tap fallback), two eyes that share no value;
 *  - the maps follow their generation: new maps take effect on the next frame,
 *    a frame asked for with another generation is refused;
 *  - maps and frames the pass cannot take are refused without breaking it;
 *  - creation failure, submit error, timeout with the work still in flight and a
 *    lost device: FAILED for good, safe teardown, a new object works.
 *
 * SKIPs when there is no Vulkan device. A software device is accepted.
 */

#include "catch_amalgamated.hpp"

#include "util/u_stereo_camera.h"
#include "util/u_stereo_rectify.h"
#include "vk_stereo_remap/vk_stereo_remap.h"

#include "stereo_rectify_fixtures.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

u_stereo_rectify_input
input_from(const stereo_rectify_fixture &f)
{
	u_stereo_rectify_input in;
	std::memset(&in, 0, sizeof(in));
	in.width = (uint32_t)f.width;
	in.height = (uint32_t)f.height;
	in.calib_width = (uint32_t)f.calib_width;
	in.calib_height = (uint32_t)f.calib_height;
	for (int e = 0; e < 2; e++) {
		in.eye[e].fx = f.K[e][0];
		in.eye[e].fy = f.K[e][4];
		in.eye[e].cx = f.K[e][2];
		in.eye[e].cy = f.K[e][5];
		in.eye[e].model = (uint32_t)f.model;
		for (int k = 0; k < 8; k++) {
			in.eye[e].d[k] = f.D[e][k];
		}
	}
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			in.R[i][j] = f.R[i * 3 + j];
		}
		in.T[i] = f.T[i];
	}
	return in;
}

//! Fixture @p f at @p w x @p h per eye (the same horizontal field of view, centred rows).
u_stereo_rectify_input
input_at(const stereo_rectify_fixture &f, uint32_t w, uint32_t h)
{
	u_stereo_rectify_input in = input_from(f);
	const uint32_t cw = (uint32_t)(f.calib_width != 0 ? f.calib_width : f.width);
	const uint32_t ch = (uint32_t)(f.calib_height != 0 ? f.calib_height : f.height);
	in.width = w;
	in.height = h;
	in.calib_width = in.calib_height = 0;
	for (int e = 0; e < 2; e++) {
		double k[4];
		u_stereo_camera_mode_intrinsics(f.K[e][0], f.K[e][4], f.K[e][2], f.K[e][5], cw, ch, w, h, k);
		in.eye[e].fx = k[0];
		in.eye[e].fy = k[1];
		in.eye[e].cx = k[2];
		in.eye[e].cy = k[3];
	}
	return in;
}

struct Maps
{
	u_stereo_rectify_lut lut[2];

	Maps(const u_stereo_rectify_input &in, uint32_t grid, double zoom = 1.0)
	{
		u_stereo_rectify_result r;
		REQUIRE(u_stereo_rectify_compute(&in, &r));
		r.f *= zoom;
		REQUIRE(u_stereo_rectify_lut_init_ex(&lut[0], &r, 1, grid, true));
		REQUIRE(u_stereo_rectify_lut_init_ex(&lut[1], &r, 2, grid, true));
	}
	Maps(const Maps &) = delete;
	Maps &
	operator=(const Maps &) = delete;
	~Maps()
	{
		u_stereo_rectify_lut_fini(&lut[0]);
		u_stereo_rectify_lut_fini(&lut[1]);
	}
};

struct Nv12
{
	uint32_t w = 0, h = 0, pitch[2] = {0, 0};
	std::vector<uint8_t> plane[2];

	Nv12(uint32_t w_, uint32_t h_, uint32_t pad_y, uint32_t pad_uv) : w(w_), h(h_), pitch{w_ + pad_y, w_ + pad_uv}
	{
		plane[0].resize((size_t)pitch[0] * h);
		plane[1].resize((size_t)pitch[1] * (h / 2));
	}

	//! White noise, the worst case for any position or rounding error.
	void
	fill_noise(uint32_t seed)
	{
		uint32_t s = seed;
		for (std::vector<uint8_t> &p : plane) {
			for (uint8_t &v : p) {
				s = s * 1664525u + 1013904223u;
				v = (uint8_t)(s >> 24);
			}
		}
	}

	//! Left eye low values, right eye high ones: a tap across the seam shows.
	void
	split_eyes()
	{
		for (int p = 0; p < 2; p++) {
			for (size_t i = 0; i < plane[p].size(); i++) {
				const bool right = i % pitch[p] >= w / 2;
				plane[p][i] = (uint8_t)((plane[p][i] >> 2) | (right ? 0xC0 : 0x00));
			}
		}
	}

	vk_stereo_remap_frame
	view() const
	{
		vk_stereo_remap_frame f;
		f.width = w;
		f.height = h;
		for (int p = 0; p < 2; p++) {
			f.planes[p] = plane[p].data();
			f.pitches[p] = pitch[p];
		}
		return f;
	}
};

//! What the CPU path makes of @p in: both planes, tight.
std::vector<uint8_t>
cpu_remap(const Maps &m, const Nv12 &in)
{
	std::vector<uint8_t> out((size_t)in.w * in.h * 3 / 2);
	u_stereo_rectify_lut_apply(&m.lut[0], 1, in.plane[0].data(), in.pitch[0], out.data(), in.w);
	u_stereo_rectify_lut_apply(&m.lut[1], 2, in.plane[1].data(), in.pitch[1], out.data() + (size_t)in.w * in.h,
	                           in.w);
	return out;
}

struct Diff
{
	size_t count = 0;
	int max = 0;
};

Diff
diff(const std::vector<uint8_t> &cpu, const vk_stereo_remap_frame &gpu)
{
	Diff d;
	const uint8_t *c = cpu.data();
	for (int p = 0; p < 2; p++) {
		const uint32_t rows = p == 0 ? gpu.height : gpu.height / 2;
		for (uint32_t y = 0; y < rows; y++, c += gpu.width) {
			const uint8_t *g = gpu.planes[p] + (size_t)y * gpu.pitches[p];
			for (uint32_t x = 0; x < gpu.width; x++) {
				const int v = std::abs((int)c[x] - (int)g[x]);
				d.count += v != 0;
				d.max = v > d.max ? v : d.max;
			}
		}
	}
	return d;
}

struct Remap
{
	vk_stereo_remap *r = nullptr;

	Remap()
	{
		vk_stereo_remap_create_info ci = {};
		ci.allow_cpu_device = true;
		vk_stereo_remap_create(&ci, &r);
	}
	Remap(const Remap &) = delete;
	Remap &
	operator=(const Remap &) = delete;
	~Remap()
	{
		vk_stereo_remap_destroy(&r);
	}
};

struct FaultGuard
{
	explicit FaultGuard(vk_stereo_remap_fault f)
	{
		vk_stereo_remap_test_set_fault(f);
	}
	~FaultGuard()
	{
		vk_stereo_remap_test_set_fault(VK_STEREO_REMAP_FAULT_NONE);
	}
};

#define REQUIRE_VULKAN(rm)                                                                                             \
	if ((rm).r == nullptr) {                                                                                       \
		SKIP("no Vulkan device with a compute queue and host-cached memory");                                  \
	}

} // namespace

TEST_CASE("stereo remap vk: byte-identical to the CPU path", "[stereo_remap_vk]")
{
	Remap rm;
	REQUIRE_VULKAN(rm);
	vk_stereo_remap_info info;
	vk_stereo_remap_get_info(rm.r, &info);
	std::printf("[remap vk] RAN on \"%s\", queue family %u, %s priority, memory up 0x%x / back 0x%x, gpu time %s\n",
	            info.device_name, info.queue_family, info.priority, info.upload_memory_flags,
	            info.readback_memory_flags, info.timestamps ? "yes" : "no");

	struct Case
	{
		const char *name;
		const stereo_rectify_fixture *fx;
		uint32_t w, h; //!< per eye
		double zoom;   //!< < 1: past the valid region (black borders) and minified
		double v_offset;
	};
	const Case cases[] = {
	    {"sim_distorted 1280x480", &k_fixture_sim_distorted, 640, 480, 1.0, 0.0},
	    {"sim_distorted 1280x480, corrected rows", &k_fixture_sim_distorted, 640, 480, 1.0, 0.006},
	    {"radtan8 2560x720", &k_fixture_radtan8_scaled, 1280, 720, 1.0, 0.0},
	    {"radtan8 2560x720, borders", &k_fixture_radtan8_scaled, 1280, 720, 0.8, 0.0},
	    {"radtan8 2560x720, strong minify", &k_fixture_radtan8_scaled, 1280, 720, 0.25, 0.0},
	    {"sr_like at its own size", &k_fixture_sr_like, 0, 0, 1.0, 0.0},
	    // Rows and columns that fill neither a grid cell nor a workgroup.
	    {"sim_distorted 1208x470", &k_fixture_sim_distorted, 604, 470, 0.9, 0.0},
	};
	uint64_t gen = 0;
	for (const Case &c : cases) {
		const uint32_t ew = c.w != 0 ? c.w : (uint32_t)c.fx->width;
		const uint32_t eh = c.h != 0 ? c.h : (uint32_t)c.fx->height;
		u_stereo_rectify_input in = ew == (uint32_t)c.fx->width && eh == (uint32_t)c.fx->height
		                                ? input_from(*c.fx)
		                                : input_at(*c.fx, ew, eh);
		in.v_offset = c.v_offset;
		for (uint32_t grid : {8u, 16u, 32u}) {
			Maps maps(in, grid, c.zoom);
			INFO(c.name << " grid " << grid);
			REQUIRE(maps.lut[0].grid == grid);
			REQUIRE(maps.lut[1].grid == grid);
			const bool all = maps.lut[0].valid == maps.lut[0].width * maps.lut[0].height;
			CHECK(all == (c.zoom == 1.0));
			REQUIRE(vk_stereo_remap_set_maps(rm.r, maps.lut, ++gen) == VK_STEREO_REMAP_OK);
			REQUIRE(vk_stereo_remap_maps_generation(rm.r) == gen);

			const uint32_t pads[][2] = {{0, 0}, {64, 64}, {13, 7}};
			for (const auto &pad : pads) {
				for (bool split : {false, true}) {
					Nv12 src(2 * ew, eh, pad[0], pad[1]);
					src.fill_noise((uint32_t)gen * 77 + pad[0]);
					if (split) {
						src.split_eyes();
					}
					const vk_stereo_remap_frame view = src.view();
					vk_stereo_remap_frame out = {};
					vk_stereo_remap_stats st = {};
					REQUIRE(vk_stereo_remap_run(rm.r, gen, &view, &out, &st) == VK_STEREO_REMAP_OK);
					REQUIRE(out.width == 2 * ew);
					REQUIRE(out.height == eh);
					const Diff d = diff(cpu_remap(maps, src), out);
					INFO("pitch +" << pad[0] << " / +" << pad[1] << ", split eyes " << split);
					CHECK(d.count == 0);
					CHECK(d.max == 0);
					CHECK(st.cpu_ns > 0);
					CHECK(st.cpu_submit_ns <= st.cpu_ns);
				}
			}
		}
	}
}

TEST_CASE("stereo remap vk: positions past every edge clamp inside their own eye", "[stereo_remap_vk]")
{
	Remap rm;
	REQUIRE_VULKAN(rm);
	Maps m(input_from(k_fixture_sim_distorted), 16);
	// Push the grid outwards and call every sample valid: no real map does, but
	// the CPU path defines the result (clamped), and it must not leave the eye.
	for (u_stereo_rectify_lut &lut : m.lut) {
		const int32_t push = (int32_t)(24 / lut.sub) << 16;
		for (uint32_t e = 0; e < 2; e++) {
			for (uint32_t gy = 0; gy < lut.gh; gy++) {
				for (uint32_t gx = 0; gx < lut.gw; gx++) {
					int32_t *n = lut.gxy + ((size_t)(e * lut.gh + gy) * lut.gw + gx) * 2;
					n[0] += gx < lut.gw / 2 ? -push : push;
					n[1] += gy < lut.gh / 2 ? -push : push;
				}
			}
		}
		std::memset(lut.valid_bits, 0xff, (size_t)((lut.width + 7) / 8) * lut.height);
		lut.valid = lut.width * lut.height;
		std::memset(lut.span, 0, sizeof(uint16_t) * 4 * lut.height); // no unclamped runs
	}
	REQUIRE(vk_stereo_remap_set_maps(rm.r, m.lut, 1) == VK_STEREO_REMAP_OK);
	Nv12 src(1280, 480, 0, 0);
	src.fill_noise(9);
	src.split_eyes();
	const vk_stereo_remap_frame view = src.view();
	vk_stereo_remap_frame out = {};
	REQUIRE(vk_stereo_remap_run(rm.r, 1, &view, &out, nullptr) == VK_STEREO_REMAP_OK);
	CHECK(diff(cpu_remap(m, src), out).count == 0);
}

TEST_CASE("stereo remap vk: the maps follow their generation", "[stereo_remap_vk]")
{
	Remap rm;
	REQUIRE_VULKAN(rm);
	u_stereo_rectify_input in = input_from(k_fixture_sim_distorted);
	Maps a(in, 16);
	in.v_offset = 0.01; // what a refinement swap does
	Maps b(in, 16);
	Maps big(input_at(k_fixture_radtan8_scaled, 1280, 720), 16);

	Nv12 src(1280, 480, 0, 0);
	src.fill_noise(5);
	const vk_stereo_remap_frame view = src.view();
	const std::vector<uint8_t> want_a = cpu_remap(a, src), want_b = cpu_remap(b, src);
	REQUIRE((want_a != want_b));

	vk_stereo_remap_frame out = {};
	CHECK(vk_stereo_remap_maps_generation(rm.r) == 0);
	CHECK(vk_stereo_remap_run(rm.r, 1, &view, &out, nullptr) == VK_STEREO_REMAP_UNSUPPORTED); // no maps yet
	REQUIRE(vk_stereo_remap_set_maps(rm.r, a.lut, 1) == VK_STEREO_REMAP_OK);
	REQUIRE(vk_stereo_remap_run(rm.r, 1, &view, &out, nullptr) == VK_STEREO_REMAP_OK);
	CHECK(diff(want_a, out).count == 0);

	// The caller's maps moved on: never a frame with the old ones.
	CHECK(vk_stereo_remap_run(rm.r, 2, &view, &out, nullptr) == VK_STEREO_REMAP_UNSUPPORTED);
	REQUIRE(vk_stereo_remap_set_maps(rm.r, b.lut, 2) == VK_STEREO_REMAP_OK);
	REQUIRE(vk_stereo_remap_run(rm.r, 2, &view, &out, nullptr) == VK_STEREO_REMAP_OK);
	CHECK(diff(want_b, out).count == 0);

	// Another size and back.
	REQUIRE(vk_stereo_remap_set_maps(rm.r, big.lut, 3) == VK_STEREO_REMAP_OK);
	CHECK(vk_stereo_remap_run(rm.r, 3, &view, &out, nullptr) == VK_STEREO_REMAP_UNSUPPORTED);
	Nv12 src_big(2560, 720, 0, 0);
	src_big.fill_noise(6);
	const vk_stereo_remap_frame view_big = src_big.view();
	REQUIRE(vk_stereo_remap_run(rm.r, 3, &view_big, &out, nullptr) == VK_STEREO_REMAP_OK);
	CHECK(diff(cpu_remap(big, src_big), out).count == 0);
	REQUIRE(vk_stereo_remap_set_maps(rm.r, a.lut, 4) == VK_STEREO_REMAP_OK);
	REQUIRE(vk_stereo_remap_run(rm.r, 4, &view, &out, nullptr) == VK_STEREO_REMAP_OK);
	CHECK(diff(want_a, out).count == 0);
}

TEST_CASE("stereo remap vk: what it cannot take is refused, not broken", "[stereo_remap_vk]")
{
	Remap rm;
	REQUIRE_VULKAN(rm);
	const u_stereo_rectify_input in = input_from(k_fixture_sim_distorted);
	Maps good(in, 16), taps(in, 0);
	// 642 and 644 per eye: not whole words per eye in both planes.
	Maps odd(input_at(k_fixture_sim_distorted, 642, 480), 16);
	REQUIRE(vk_stereo_remap_set_maps(rm.r, good.lut, 1) == VK_STEREO_REMAP_OK);
	CHECK(vk_stereo_remap_set_maps(rm.r, taps.lut, 2) == VK_STEREO_REMAP_UNSUPPORTED);
	CHECK(vk_stereo_remap_maps_generation(rm.r) == 0); // the old maps are gone, not reused
	CHECK(vk_stereo_remap_set_maps(rm.r, odd.lut, 3) == VK_STEREO_REMAP_UNSUPPORTED);
	CHECK(vk_stereo_remap_set_maps(rm.r, good.lut, 0) == VK_STEREO_REMAP_UNSUPPORTED);
	REQUIRE(vk_stereo_remap_set_maps(rm.r, good.lut, 4) == VK_STEREO_REMAP_OK);

	Nv12 src(1280, 480, 0, 0);
	src.fill_noise(5);
	vk_stereo_remap_frame view = src.view(), out = {};
	view.planes[1] = nullptr;
	CHECK(vk_stereo_remap_run(rm.r, 4, &view, &out, nullptr) == VK_STEREO_REMAP_UNSUPPORTED);
	view = src.view();
	view.pitches[0] = 1279;
	CHECK(vk_stereo_remap_run(rm.r, 4, &view, &out, nullptr) == VK_STEREO_REMAP_UNSUPPORTED);
	view = src.view();
	REQUIRE(vk_stereo_remap_run(rm.r, 4, &view, &out, nullptr) == VK_STEREO_REMAP_OK);
	CHECK(diff(cpu_remap(good, src), out).count == 0);
}

TEST_CASE("stereo remap vk: a failed creation leaves nothing", "[stereo_remap_vk]")
{
	FaultGuard g(VK_STEREO_REMAP_FAULT_CREATE);
	vk_stereo_remap *r = (vk_stereo_remap *)&g;
	CHECK_FALSE(vk_stereo_remap_create(nullptr, &r));
	CHECK(r == nullptr);
	vk_stereo_remap_destroy(&r);
}

TEST_CASE("stereo remap vk: submit error, timeout and device loss end it for good", "[stereo_remap_vk]")
{
	const u_stereo_rectify_input in = input_from(k_fixture_sim_distorted);
	Maps maps(in, 16);
	Nv12 src(1280, 480, 0, 0);
	src.fill_noise(5);
	const vk_stereo_remap_frame view = src.view();
	for (vk_stereo_remap_fault fault :
	     {VK_STEREO_REMAP_FAULT_SUBMIT, VK_STEREO_REMAP_FAULT_TIMEOUT, VK_STEREO_REMAP_FAULT_DEVICE_LOST}) {
		INFO("fault " << (int)fault);
		Remap rm;
		REQUIRE_VULKAN(rm);
		vk_stereo_remap_frame out = {};
		REQUIRE(vk_stereo_remap_set_maps(rm.r, maps.lut, 1) == VK_STEREO_REMAP_OK);
		REQUIRE(vk_stereo_remap_run(rm.r, 1, &view, &out, nullptr) == VK_STEREO_REMAP_OK);
		out = {};
		{
			FaultGuard g(fault);
			CHECK(vk_stereo_remap_run(rm.r, 1, &view, &out, nullptr) == VK_STEREO_REMAP_FAILED);
		}
		CHECK(out.planes[0] == nullptr);
		// The fault is gone, the object stays failed.
		CHECK(vk_stereo_remap_run(rm.r, 1, &view, &out, nullptr) == VK_STEREO_REMAP_FAILED);
		CHECK(vk_stereo_remap_set_maps(rm.r, maps.lut, 2) == VK_STEREO_REMAP_FAILED);
	} // ~Remap: the timeout's submit may still be running
}

TEST_CASE("stereo remap vk: cost per 2560x720 NV12 frame", "[.perf][stereo_remap_vk]")
{
	Remap rm;
	REQUIRE_VULKAN(rm);
	Maps maps(input_at(k_fixture_radtan8_scaled, 1280, 720), 16);
	REQUIRE(vk_stereo_remap_set_maps(rm.r, maps.lut, 1) == VK_STEREO_REMAP_OK);
	Nv12 src(2560, 720, 0, 0);
	src.fill_noise(5);
	const vk_stereo_remap_frame view = src.view();
	vk_stereo_remap_frame out = {};
	const int N = 200;
	int64_t cpu = 0, sub = 0, gpu = 0;
	auto t0 = std::chrono::steady_clock::now();
	for (int i = 0; i < N; i++) {
		vk_stereo_remap_stats st = {};
		REQUIRE(vk_stereo_remap_run(rm.r, 1, &view, &out, &st) == VK_STEREO_REMAP_OK);
		cpu += st.cpu_ns;
		sub += st.cpu_submit_ns;
		gpu += st.gpu_ns;
	}
	const double wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	t0 = std::chrono::steady_clock::now();
	for (int i = 0; i < N; i++) {
		(void)cpu_remap(maps, src);
	}
	const double cpu_path =
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	std::printf("[perf] vk: wall %.3f ms, cpu %.3f ms (upload + submit %.3f), gpu %.3f ms | %s: %.3f ms\n",
	            wall / N, cpu * 1e-6 / N, sub * 1e-6 / N, gpu * 1e-6 / N, u_stereo_rectify_lut_path(&maps.lut[0]),
	            cpu_path / N);
}
