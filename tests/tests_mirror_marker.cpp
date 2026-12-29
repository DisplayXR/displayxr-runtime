// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Marker set, detector (math/m_mirror_marker.h) and guided capture
 *        (math/m_mirror_guide.h) of the mirror pattern camera calibration.
 *
 * The pictures come from tools/tracking_rig/mirror_render.c, which follows
 * camera rays through a lens and a glass mirror onto the screen and shares no
 * formula with the code under test. Every value is made up.
 */

#include "catch_amalgamated.hpp"

#include "mirror_render.h"

#include "math/m_mirror_guide.h"
#include "math/m_mirror_marker.h"
#include "math/m_mirror_pose.h"
#include "util/u_mirror_observations.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

struct DetectorDelete
{
	void
	operator()(m_mirror_marker_detector *d) const
	{
		m_mirror_marker_detector_destroy(&d);
	}
};
using Detector = std::unique_ptr<m_mirror_marker_detector, DetectorDelete>;

struct Scene
{
	m_mirror_marker_layout layout{};
	mirror_render_scene s{};

	explicit Scene(int min_count = 15)
	{
		mirror_render_scene_init(&s);
		REQUIRE(m_mirror_marker_layout_make(0, 0, s.screen_px[0], s.screen_px[1], min_count, &layout));
		s.layout = &layout;
	}

	std::vector<uint8_t>
	render() const
	{
		std::vector<uint8_t> px((size_t)s.width * s.height);
		REQUIRE(mirror_render(&s, px.data()));
		return px;
	}
};

m_mirror_marker_frame
detect(const std::vector<uint8_t> &px, int w, int h)
{
	Detector d(m_mirror_marker_detector_create(w, h));
	REQUIRE(d);
	m_mirror_marker_frame f;
	REQUIRE(m_mirror_marker_detect(d.get(), px.data(), w, h, w, &f));
	return f;
}

struct Score
{
	int wrong = 0; //!< A marker that is not where its id is drawn
	double rms = 0, max = 0, outward = 0;
};

//! Every detected corner against the place where the renderer's own rays put it.
Score
score(const Scene &sc, const m_mirror_marker_frame &f)
{
	Score out;
	double sum = 0;
	int n = 0;
	for (int i = 0; i < f.count; i++) {
		const m_mirror_marker_detection &m = f.markers[i];
		if (m.id >= sc.layout.count) {
			out.wrong++;
			continue;
		}
		double q[4][2], c[2] = {0, 0};
		bool seen = true;
		for (int k = 0; k < 4; k++) {
			const int side = 6 * sc.layout.cell_px;
			const double x = sc.layout.origin[m.id][0] + (k == 1 || k == 2 ? side : 0);
			const double y = sc.layout.origin[m.id][1] + (k >= 2 ? side : 0);
			seen = mirror_render_locate(&sc.s, x, y, q[k]) && seen;
			c[0] += q[k][0] / 4;
			c[1] += q[k][1] / 4;
		}
		bool here = seen;
		for (int k = 0; k < 4 && seen; k++) {
			const double dx = m.corners_px[k][0] - q[k][0], dy = m.corners_px[k][1] - q[k][1];
			const double e = std::hypot(dx, dy), r = std::hypot(q[k][0] - c[0], q[k][1] - c[1]);
			here = here && e < m.cell_px;
			sum += e * e;
			out.max = std::max(out.max, e);
			out.outward += (dx * (q[k][0] - c[0]) + dy * (q[k][1] - c[1])) / r;
			n++;
		}
		out.wrong += here ? 0 : 1;
	}
	out.rms = n ? std::sqrt(sum / n) : 0;
	out.outward = n ? out.outward / n : 0;
	return out;
}

double
smallest_cell(const m_mirror_marker_frame &f)
{
	double c = 1e9;
	for (int i = 0; i < f.count; i++) {
		c = std::min(c, f.markers[i].cell_px);
	}
	return c;
}

//! The code of a marker as the drawing function gives it.
unsigned
code_of(int id)
{
	unsigned v = 0;
	for (int r = 1; r <= 4; r++) {
		for (int c = 1; c <= 4; c++) {
			v = v * 2 + (m_mirror_marker_cell(id, r, c) ? 1 : 0);
		}
	}
	return v;
}

//! All eight ways to see a code: turned, and turned in a mirror.
std::vector<unsigned>
ways(unsigned code)
{
	std::vector<unsigned> out;
	for (int way = 0; way < 8; way++) {
		unsigned v = 0;
		for (int r = 0; r < 4; r++) {
			for (int c = 0; c < 4; c++) {
				int y = r, x = way >= 4 ? 3 - c : c;
				for (int t = 0; t < way % 4; t++) {
					const int ny = 3 - x;
					x = y;
					y = ny;
				}
				v = v * 2 + ((code >> (15 - (y * 4 + x))) & 1);
			}
		}
		out.push_back(v);
	}
	return out;
}

int
bits_apart(unsigned a, unsigned b)
{
	int n = 0;
	for (unsigned v = a ^ b; v != 0; v &= v - 1) {
		n++;
	}
	return n;
}

} // namespace

TEST_CASE("mirror_marker_set")
{
	REQUIRE(M_MIRROR_MARKER_COUNT >= 24);
	REQUIRE(M_MIRROR_MARKER_COUNT <= 40);

	// The helper is right: the eight ways of an uneven code are all different and hold the same bits.
	const std::vector<unsigned> w = ways(0x8421u ^ 0x0008u);
	for (unsigned v : w) {
		CHECK(bits_apart(v, 0) == bits_apart(w[0], 0));
	}
	CHECK(ways(0x8000u) == std::vector<unsigned>{0x8000, 0x1000, 0x0001, 0x0008, 0x1000, 0x8000, 0x0008, 0x0001});

	int least = 16;
	for (int a = 0; a < M_MIRROR_MARKER_COUNT; a++) {
		const std::vector<unsigned> own = ways(code_of(a));
		for (size_t i = 1; i < own.size(); i++) {
			INFO("marker " << a << " against its own orientation " << i);
			CHECK(bits_apart(own[0], own[i]) >= M_MIRROR_MARKER_MIN_DISTANCE);
			least = std::min(least, bits_apart(own[0], own[i]));
		}
		for (int b = a + 1; b < M_MIRROR_MARKER_COUNT; b++) {
			for (unsigned v : ways(code_of(b))) {
				INFO("markers " << a << " and " << b);
				CHECK(bits_apart(own[0], v) >= M_MIRROR_MARKER_MIN_DISTANCE);
				least = std::min(least, bits_apart(own[0], v));
			}
		}
		for (int i = 0; i < 6; i++) {
			CHECK(m_mirror_marker_cell(a, 0, i));
			CHECK(m_mirror_marker_cell(a, 5, i));
			CHECK(m_mirror_marker_cell(a, i, 0));
			CHECK(m_mirror_marker_cell(a, i, 5));
		}
	}
	CHECK(least >= 4);
	CHECK_FALSE(m_mirror_marker_cell(-1, 0, 0));
	CHECK_FALSE(m_mirror_marker_cell(M_MIRROR_MARKER_COUNT, 0, 0));
	CHECK_FALSE(m_mirror_marker_cell(0, 6, 0));
}

TEST_CASE("mirror_marker_layout")
{
	struct
	{
		int x, y, w, h, want;
	} const cases[] = {
	    {0, 0, 2560, 1600, 15}, {0, 74, 3024, 1590, 15}, {0, 0, 3840, 2160, 24},
	    {0, 0, 1600, 2560, 15}, {5, 7, 640, 400, 12},    {0, 0, 2560, 1600, 36},
	};
	for (const auto &c : cases) {
		m_mirror_marker_layout l;
		REQUIRE(m_mirror_marker_layout_make(c.x, c.y, c.w, c.h, c.want, &l));
		CHECK(l.count >= c.want);
		CHECK(l.count == l.rows * l.cols);
		CHECK(l.count <= M_MIRROR_MARKER_COUNT);
		const int q = l.cell_px, side = 6 * l.cell_px;
		for (int i = 0; i < l.count; i++) {
			INFO(c.w << "x" << c.h << " marker " << i);
			CHECK(l.origin[i][0] - q >= c.x);
			CHECK(l.origin[i][1] - q >= c.y);
			CHECK(l.origin[i][0] + side + q <= c.x + c.w);
			CHECK(l.origin[i][1] + side + q <= c.y + c.h);
			for (int j = 0; j < i; j++) {
				const int dx = std::abs(l.origin[i][0] - l.origin[j][0]);
				const int dy = std::abs(l.origin[i][1] - l.origin[j][1]);
				CHECK(std::max(dx, dy) >= side + 2 * q - 1);
			}
		}
	}
	m_mirror_marker_layout l;
	CHECK_FALSE(m_mirror_marker_layout_make(0, 0, 20, 20, 15, &l));
	CHECK_FALSE(m_mirror_marker_layout_make(0, 0, 2560, 1600, M_MIRROR_MARKER_COUNT + 1, &l));
	CHECK_FALSE(m_mirror_marker_layout_make(0, 0, -5, 100, 1, &l));
}

TEST_CASE("mirror_marker_corners")
{
	// Tilts, distances, a real lens, blur, noise: every marker in view, in the pattern's corner order.
	struct
	{
		const char *name;
		double ax, ay, d, blur, noise, rms, max;
	} const cases[] = {
	    {"near, tilted", -13, 5, 0.20, 0.7, 1.5, 0.08, 0.30},
	    {"middle, tilted the other way", -10, -9, 0.25, 1.0, 1.5, 0.08, 0.30},
	    {"soft picture", -10, 5, 0.25, 2.0, 1.5, 0.10, 0.35},
	    {"noisy", -10, 5, 0.25, 1.0, 6.0, 0.15, 0.60},
	    {"far", -8, 6, 0.36, 1.0, 1.5, 0.12, 0.40},
	    {"steep", -9, 17, 0.25, 1.0, 1.5, 0.12, 0.40},
	};
	for (const auto &c : cases) {
		Scene sc;
		sc.s.k[0] = 0.06;
		sc.s.k[1] = -0.12;
		sc.s.p[0] = 0.0006;
		mirror_render_rotation(1.3, -0.4, 0.8, sc.s.r);
		mirror_render_set_mirror(&sc.s, c.ax, c.ay, c.d);
		sc.s.blur_px = c.blur;
		sc.s.noise = c.noise;
		const m_mirror_marker_frame f = detect(sc.render(), sc.s.width, sc.s.height);
		const Score e = score(sc, f);
		std::printf("corners, %-30s %2d markers, cell %4.1f px: rms %.3f max %.3f px, outward %+.3f\n", c.name,
		            f.count, smallest_cell(f), e.rms, e.max, e.outward);
		INFO(c.name);
		CHECK(f.count >= 12);
		CHECK(e.wrong == 0);
		CHECK(f.direct_count == 0);
		CHECK(f.duplicate_count == 0);
		CHECK_FALSE(f.truncated);
		CHECK(e.rms < c.rms);
		CHECK(e.max < c.max);
		CHECK(std::fabs(e.outward) < 0.05);
		for (int i = 0; i < f.count; i++) {
			// Mirrored once: the winding the solver asks for.
			CHECK(m_mirror_pose_signed_area(f.markers[i].corners_px) < 0.0);
		}
	}
}

TEST_CASE("mirror_marker_tone_curve")
{
	// A camera without the usual curve: the measured growth of the bright parts keeps the corners put.
	Scene sc;
	mirror_render_set_mirror(&sc.s, -11, 6, 0.21);
	sc.s.blur_px = 1.5;
	sc.s.linear_output = true;
	const m_mirror_marker_frame f = detect(sc.render(), sc.s.width, sc.s.height);
	const Score e = score(sc, f);
	std::printf("no tone curve: rms %.3f outward %+.3f px\n", e.rms, e.outward);
	CHECK(f.count >= 12);
	CHECK(e.wrong == 0);
	CHECK(std::fabs(e.outward) < 0.06);
}

TEST_CASE("mirror_marker_small_cells")
{
	// The stated limit: 5 pixels per cell, with a lens blur of one and a half pixels.
	for (double d : {0.32, 0.40, 0.47, 0.54}) {
		Scene sc;
		mirror_render_set_mirror(&sc.s, -8, 4, d);
		sc.s.blur_px = 1.5;
		const m_mirror_marker_frame f = detect(sc.render(), sc.s.width, sc.s.height);
		const Score e = score(sc, f);
		const double cell = smallest_cell(f);
		std::printf("small cells: %.1f px, %d of %d markers, rms %.3f max %.3f px\n", cell, f.count,
		            sc.layout.count, e.rms, e.max);
		CHECK(cell >= 4.9);
		CHECK(f.count == sc.layout.count);
		CHECK(e.wrong == 0);
		CHECK(e.rms < 0.2);
	}
	// Far below it, markers go missing but none is misread.
	for (double d : {0.8, 1.1, 1.5}) {
		Scene sc;
		mirror_render_set_mirror(&sc.s, -4, 2, d);
		CHECK(score(sc, detect(sc.render(), sc.s.width, sc.s.height)).wrong == 0);
	}
}

TEST_CASE("mirror_marker_uneven_light")
{
	// Markers in a dim part, glow on the black, light falling to a third across the picture.
	Scene sc;
	mirror_render_set_mirror(&sc.s, -11, 3, 0.24);
	sc.s.marker_level = 0.18;
	sc.s.black_level = 0.02;
	sc.s.shade[0] = 0.45;
	sc.s.shade[1] = 0.25;
	const m_mirror_marker_frame f = detect(sc.render(), sc.s.width, sc.s.height);
	const Score e = score(sc, f);
	std::printf("uneven light: %d markers, rms %.3f max %.3f px\n", f.count, e.rms, e.max);
	CHECK(f.count == sc.layout.count);
	CHECK(e.wrong == 0);
	CHECK(e.rms < 0.12);
	double lo = 1e9, hi = 0;
	for (int i = 0; i < f.count; i++) {
		lo = std::min(lo, f.markers[i].bright);
		hi = std::max(hi, f.markers[i].bright);
		CHECK(f.markers[i].bright > f.markers[i].dark + 20);
	}
	CHECK(hi > lo + 15);
}

TEST_CASE("mirror_marker_partly_hidden")
{
	Scene sc;
	mirror_render_set_mirror(&sc.s, -11, 3, 0.24);
	const m_mirror_marker_frame all = detect(sc.render(), sc.s.width, sc.s.height);
	REQUIRE(all.count == sc.layout.count);
	// A finger over parts of the mirror, and a small mirror.
	const m_mirror_marker_detection &a = all.markers[4], &b = all.markers[9];
	sc.s.cover_count = 2;
	const double c0[4] = {a.corners_px[1][0] - 2, a.corners_px[1][1] - 60, a.corners_px[1][0] + 25,
	                      a.corners_px[1][1] + 25};
	const double c1[4] = {b.corners_px[1][0], b.corners_px[1][1] + 15, b.corners_px[1][0] + 30,
	                      b.corners_px[1][1] + 40};
	std::copy(c0, c0 + 4, sc.s.cover[0]);
	std::copy(c1, c1 + 4, sc.s.cover[1]);
	const m_mirror_marker_frame f = detect(sc.render(), sc.s.width, sc.s.height);
	const Score e = score(sc, f);
	CHECK(f.count < all.count);
	CHECK(f.count >= all.count - 4);
	CHECK(e.wrong == 0);
	CHECK(e.max < 0.4);

	// The rim of a small mirror cuts markers anywhere, also lengthwise through a border.
	sc.s.cover_count = 0;
	sc.s.half_m[1] = 0.035;
	double worst = 0;
	int seen = 0;
	for (int i = 0; i < 24; i++) {
		sc.s.half_m[0] = 0.045 + 0.0007 * i;
		sc.s.centre_m[1] = -0.02 - 0.0011 * i;
		const m_mirror_marker_frame g = detect(sc.render(), sc.s.width, sc.s.height);
		CHECK(g.count < all.count);
		Scene whole = sc; // where the corners are, whether the rim hides them or not
		whole.s.layout = &whole.layout;
		whole.s.half_m[0] = 0;
		const Score r = score(whole, g);
		CHECK(r.wrong == 0);
		CHECK(r.max < 0.8);
		worst = std::max(worst, r.max);
		seen += g.count;
	}
	std::printf("cut by the rim: %d markers in 24 pictures, worst corner %.2f px\n", seen, worst);
	CHECK(seen > 100);
}

TEST_CASE("mirror_marker_direct_view")
{
	// The camera turned round, looking straight at the screen: nothing may be reported.
	Scene sc;
	sc.s.no_mirror = true;
	mirror_render_rotation(0, 180, 0, sc.s.r);
	sc.s.t_m[0] = 0.02;
	sc.s.t_m[1] = 0.01;
	sc.s.t_m[2] = 0.45;
	std::vector<uint8_t> px = sc.render();
	const m_mirror_marker_frame f = detect(px, sc.s.width, sc.s.height);
	CHECK(f.count == 0);
	CHECK(f.direct_count >= 12);

	// The same picture flipped left to right is a mirror view, and flipped back it is not.
	for (int y = 0; y < sc.s.height; y++) {
		std::reverse(px.begin() + (ptrdiff_t)y * sc.s.width, px.begin() + (ptrdiff_t)(y + 1) * sc.s.width);
	}
	const m_mirror_marker_frame g = detect(px, sc.s.width, sc.s.height);
	CHECK(g.count == f.direct_count);
	CHECK(g.direct_count == 0);
	for (int i = 0; i < g.count; i++) {
		CHECK(m_mirror_pose_signed_area(g.markers[i].corners_px) < 0.0);
	}

	// Turned pictures: a quarter turn keeps "mirrored" and the corner order.
	const int w = sc.s.width, h = sc.s.height;
	std::vector<uint8_t> turned(px.size());
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			turned[(size_t)x * h + (h - 1 - y)] = px[(size_t)y * w + x];
		}
	}
	const m_mirror_marker_frame t = detect(turned, h, w);
	REQUIRE(t.count == g.count);
	for (int i = 0; i < t.count; i++) {
		REQUIRE(t.markers[i].id == g.markers[i].id);
		for (int k = 0; k < 4; k++) {
			CHECK(std::fabs(t.markers[i].corners_px[k][0] - (h - g.markers[i].corners_px[k][1])) < 0.05);
			CHECK(std::fabs(t.markers[i].corners_px[k][1] - g.markers[i].corners_px[k][0]) < 0.05);
		}
	}
}

TEST_CASE("mirror_marker_twice_in_the_picture")
{
	Scene sc;
	mirror_render_set_mirror(&sc.s, -11, 3, 0.24);
	const std::vector<uint8_t> px = sc.render();
	const int w = sc.s.width, h = sc.s.height;
	const int alone = detect(px, w, h).count;
	std::vector<uint8_t> two(px.size() * 2);
	std::copy(px.begin(), px.end(), two.begin());
	std::copy(px.begin(), px.end(), two.begin() + (ptrdiff_t)px.size());
	const m_mirror_marker_frame f = detect(two, w, 2 * h);
	CHECK(f.count == 0);
	CHECK(f.duplicate_count == alone);
}

TEST_CASE("mirror_marker_nothing_there")
{
	const int w = 640, h = 480;
	Detector d(m_mirror_marker_detector_create(w, h));
	REQUIRE(d);
	std::mt19937 rng(7);
	std::vector<uint8_t> px((size_t)w * h);
	m_mirror_marker_frame f;
	int found = 0, pictures = 0;
	auto look = [&](void) {
		REQUIRE(m_mirror_marker_detect(d.get(), px.data(), w, h, w, &f));
		found += f.count + f.direct_count + f.duplicate_count;
		pictures++;
	};
	for (int i = 0; i < 20; i++) { // noise, pixel by pixel and in blocks as large as marker cells
		const int block = i < 4 ? 1 : 2 + i;
		std::vector<uint8_t> v((size_t)(w / block + 1) * (h / block + 1));
		const bool two_levels = i % 2 == 0;
		for (uint8_t &c : v) {
			c = two_levels ? ((rng() & 1) ? 150 : 5) : (uint8_t)rng();
		}
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				px[(size_t)y * w + x] = v[(size_t)(y / block) * (w / block + 1) + x / block];
			}
		}
		look();
	}
	// Bright frames with random contents: a marker's shape, not its code. (Codes 1 in 200 would match.)
	for (int n = 0; n < 4; n++) {
		std::fill(px.begin(), px.end(), (uint8_t)5);
		for (int by = 0; by < 5; by++) {
			for (int bx = 0; bx < 7; bx++) {
				unsigned bits = rng() & 0xffff;
				for (int id = 0; id < M_MIRROR_MARKER_COUNT; id++) {
					for (unsigned v : ways(code_of(id))) {
						bits = bits == v ? 0 : bits;
					}
				}
				for (int y = 0; y < 60; y++) {
					for (int x = 0; x < 60; x++) {
						const int r = y / 10, c = x / 10;
						const bool edge = r == 0 || c == 0 || r == 5 || c == 5;
						const bool on = edge || ((bits >> ((r - 1) * 4 + c - 1)) & 1);
						px[(size_t)(by * 92 + 15 + y) * w + bx * 90 + 15 + x] = on ? 160 : 5;
					}
				}
			}
		}
		look();
		CHECK(f.candidate_count == 35);
	}
	// Flat, a chessboard, rings in rings, single-pixel stripes and dots (the most regions there can be).
	std::fill(px.begin(), px.end(), (uint8_t)128);
	look();
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			px[(size_t)y * w + x] = ((x / 24 + y / 24) & 1) ? 220 : 20;
		}
	}
	look();
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			px[(size_t)y * w + x] = (std::max(std::abs(x - 320), std::abs(y - 240)) / 6) & 1 ? 200 : 10;
		}
	}
	look();
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			px[(size_t)y * w + x] = (x & 1) ? 255 : 0;
		}
	}
	look();
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			px[(size_t)y * w + x] = (x % 4 == 0 && y % 4 == 0) ? 255 : 0;
		}
	}
	look();
	CHECK(pictures == 29);
	CHECK(found == 0);
}

TEST_CASE("mirror_marker_too_many_shapes")
{
	// More marker-like shapes than the detector will look at: it stops, and says so.
	const int w = 1920, h = 1080;
	std::vector<uint8_t> px((size_t)w * h, (uint8_t)5);
	for (int by = 0; by < 22; by++) {
		for (int bx = 0; bx < 40; bx++) {
			for (int y = 0; y < 30; y++) {
				for (int x = 0; x < 30; x++) {
					const bool edge = x < 5 || y < 5 || x >= 25 || y >= 25;
					px[(size_t)(by * 48 + 10 + y) * w + bx * 47 + 10 + x] = edge ? 160 : 5;
				}
			}
		}
	}
	const m_mirror_marker_frame f = detect(px, w, h);
	CHECK(f.truncated);
	CHECK(f.candidate_count == M_MIRROR_MARKER_MAX_CANDIDATES);
	CHECK(f.count == 0);
}

TEST_CASE("mirror_marker_arguments")
{
	CHECK(m_mirror_marker_detector_create(8, 480) == nullptr);
	CHECK(m_mirror_marker_detector_create(640, M_MIRROR_MARKER_MAX_SIDE + 1) == nullptr);
	m_mirror_marker_detector_destroy(nullptr);
	Detector d(m_mirror_marker_detector_create(64, 48));
	REQUIRE(d);
	std::vector<uint8_t> px(64 * 48 * 4, (uint8_t)0);
	m_mirror_marker_frame f;
	CHECK(m_mirror_marker_detect(d.get(), px.data(), 64, 48, 64, &f));
	CHECK(m_mirror_marker_detect(d.get(), px.data(), 60, 40, 128, &f));
	CHECK(m_mirror_marker_detect(d.get(), px.data(), 16, 16, 16, &f));
	CHECK_FALSE(m_mirror_marker_detect(d.get(), px.data(), 65, 48, 65, &f));
	CHECK_FALSE(m_mirror_marker_detect(d.get(), px.data(), 64, 49, 64, &f));
	CHECK_FALSE(m_mirror_marker_detect(d.get(), px.data(), 64, 48, 63, &f));
	CHECK_FALSE(m_mirror_marker_detect(d.get(), px.data(), 0, 0, 0, &f));
	CHECK_FALSE(m_mirror_marker_detect(d.get(), nullptr, 64, 48, 64, &f));
	CHECK_FALSE(m_mirror_marker_detect(nullptr, px.data(), 64, 48, 64, &f));
	CHECK_FALSE(m_mirror_marker_detect(d.get(), px.data(), 64, 48, 64, nullptr));
}

TEST_CASE("mirror_marker_padded_rows")
{
	// Camera buffers have padding after each row: it must not be read as picture.
	Scene sc;
	mirror_render_set_mirror(&sc.s, -11, 3, 0.24);
	const std::vector<uint8_t> px = sc.render();
	const int w = sc.s.width, h = sc.s.height, stride = w + 64;
	std::vector<uint8_t> wide((size_t)stride * h, (uint8_t)255);
	for (int y = 0; y < h; y++) {
		std::copy_n(px.begin() + (ptrdiff_t)y * w, w, wide.begin() + (ptrdiff_t)y * stride);
	}
	Detector d(m_mirror_marker_detector_create(1920, 1080));
	REQUIRE(d);
	m_mirror_marker_frame a, b;
	REQUIRE(m_mirror_marker_detect(d.get(), px.data(), w, h, w, &a));
	REQUIRE(m_mirror_marker_detect(d.get(), wide.data(), w, h, stride, &b));
	REQUIRE(a.count == b.count);
	CHECK(std::memcmp(a.markers, b.markers, sizeof(a.markers[0]) * (size_t)a.count) == 0);
}

/*
 * Guided capture.
 */

namespace {

struct Guided
{
	Scene sc;
	double screen_m[2];
	m_mirror_guide_config config{};
	std::unique_ptr<m_mirror_guide> g{new m_mirror_guide()};
	m_mirror_guide_status st{};
	int64_t now = 1000000000;

	Guided()
	{
		screen_m[0] = sc.s.screen_m[0];
		screen_m[1] = sc.s.screen_m[1];
		m_mirror_guide_config_init(&config, &sc.layout, sc.s.screen_px, screen_m, sc.s.width, sc.s.height);
		config.focal_px = sc.s.fx;
		m_mirror_guide_init(g.get(), &config);
	}

	//! The markers of the scene as it is, exactly where the rays put them (no picture).
	m_mirror_marker_frame
	exact() const
	{
		m_mirror_marker_frame f{};
		for (int id = 0; id < sc.layout.count; id++) {
			m_mirror_marker_detection m{};
			m.id = id;
			m.sharpness = 0.4;
			m.cell_px = 12;
			m.bright = 130;
			m.dark = 10;
			bool seen = true;
			for (int k = 0; k < 4; k++) {
				const int side = 6 * sc.layout.cell_px;
				seen = seen && mirror_render_locate(
				                   &sc.s, sc.layout.origin[id][0] + (k == 1 || k == 2 ? side : 0),
				                   sc.layout.origin[id][1] + (k >= 2 ? side : 0), m.corners_px[k]);
			}
			if (seen) {
				f.markers[f.count++] = m;
			}
		}
		return f;
	}

	m_mirror_guide_state
	push(const m_mirror_marker_frame &f, int times = 1)
	{
		for (int i = 0; i < times; i++) {
			now += 33333333;
			m_mirror_guide_push(g.get(), &f, now, &st);
		}
		return st.state;
	}
	//! Hold the mirror there for two thirds of a second or longer; true when a view was taken.
	bool
	hold(double ax, double ay, double d)
	{
		mirror_render_set_mirror(&sc.s, ax, ay, d);
		const m_mirror_marker_frame f = exact();
		bool taken = false;
		for (int i = 0; i < 30; i++) {
			taken = push(f) == M_MIRROR_GUIDE_ACCEPTED || taken;
		}
		return taken;
	}
};

} // namespace

TEST_CASE("mirror_guide_measures_the_real_tilt")
{
	Guided t;
	struct
	{
		double ax, ay, d, x, y;
	} const cases[] = {{-12, 0, 0.22, 0, 1}, {-8, 10, 0.25, 1, 0.8}, {-8, -10, 0.25, -1, 0.8}, {5, 0, 0.2, 0, -1}};
	for (const auto &c : cases) {
		mirror_render_set_mirror(&t.sc.s, c.ax, c.ay, c.d);
		const m_mirror_marker_frame f = t.exact();
		double n[3], d;
		REQUIRE(m_mirror_guide_measure(&t.config, &f, n, &d));
		INFO("turn " << c.ax << ", " << c.ay);
		CHECK(std::fabs(n[0] - t.sc.s.n[0]) < 0.012);
		CHECK(std::fabs(n[1] - t.sc.s.n[1]) < 0.012);
		CHECK(std::fabs(d - t.sc.s.d_m) < 0.006); // the glass puts the plane a little behind its front
		t.push(f, 2);
		REQUIRE(t.st.measured);
		// +x: the right edge is nearer the screen; +y: the top edge.
		CHECK((c.x == 0 || t.st.toward[0] * c.x > 0));
		CHECK((c.y == 0 || t.st.toward[1] * c.y > 0));
	}
	m_mirror_marker_frame none{};
	double n[3], d;
	CHECK_FALSE(m_mirror_guide_measure(&t.config, &none, n, &d));
}

TEST_CASE("mirror_guide_refuses")
{
	Guided t;
	mirror_render_set_mirror(&t.sc.s, -6, 0, 0.22);
	const m_mirror_marker_frame good = t.exact();
	REQUIRE(good.count >= 8);

	CHECK(t.push(m_mirror_marker_frame{}) == M_MIRROR_GUIDE_NO_MARKERS);
	CHECK(t.push(good) == M_MIRROR_GUIDE_MOVING); // one picture says nothing about motion
	CHECK(t.push(good) == M_MIRROR_GUIDE_HOLD);

	m_mirror_marker_frame f = good;
	f.direct_count = 1;
	CHECK(t.push(f, 2) == M_MIRROR_GUIDE_DIRECT);
	f = good;
	f.duplicate_count = 1;
	CHECK(t.push(f, 2) == M_MIRROR_GUIDE_DUPLICATE);
	f = good;
	f.count = 5;
	CHECK(t.push(f, 2) == M_MIRROR_GUIDE_FEW_MARKERS);
	f = good;
	f.markers[2].bright = 253;
	CHECK(t.push(f, 2) == M_MIRROR_GUIDE_TOO_BRIGHT);
	f = good;
	f.markers[2].cell_px = 5.5;
	CHECK(t.push(f, 2) == M_MIRROR_GUIDE_TOO_FAR);
	f = good;
	f.markers[2].sharpness = 0.05;
	CHECK(t.push(f, 2) == M_MIRROR_GUIDE_BLURRED);

	// 2 pixels at 640 wide between two pictures: too much, half a pixel is not.
	for (double shift : {4.0, 1.0}) {
		t.push(good, 2);
		f = good;
		for (int i = 0; i < f.count; i++) {
			for (auto &c : f.markers[i].corners_px) {
				c[0] += shift;
			}
		}
		CHECK((t.push(f) == M_MIRROR_GUIDE_MOVING) == (shift > 2.0));
	}
	// Nothing above was held long enough to be taken.
	CHECK(t.st.accepted == 0);

	// Too far for the first view; a repeat; then something new.
	mirror_render_set_mirror(&t.sc.s, -6, 0, 0.34);
	CHECK(t.push(t.exact(), 3) == M_MIRROR_GUIDE_TOO_FAR);
	CHECK(t.hold(-3, 0, 0.22));
	CHECK(t.st.accepted == 1);
	CHECK_FALSE(t.hold(-3, 2, 0.22));
	CHECK(t.st.state == M_MIRROR_GUIDE_REPEAT);
	CHECK(t.hold(-12, 0, 0.22));
	CHECK(t.st.accepted == 2);
}

TEST_CASE("mirror_guide_takes_the_sharpest")
{
	Guided t;
	mirror_render_set_mirror(&t.sc.s, 0, 0, 0.22);
	m_mirror_marker_frame f = t.exact();
	REQUIRE(f.count >= 6);
	t.push(f, 2);
	const double x0 = f.markers[0].corners_px[0][0];
	bool taken = false;
	for (int i = 0; i < 20 && !taken; i++) {
		m_mirror_marker_frame p = f;
		for (int k = 0; k < p.count; k++) {
			p.markers[k].sharpness = i == 5 ? 0.45 : 0.3;
		}
		p.markers[0].corners_px[0][0] = x0 + 0.01 * i; // a mark to know the picture by
		taken = t.push(p) == M_MIRROR_GUIDE_ACCEPTED;
	}
	REQUIRE(taken);
	CHECK(std::fabs(t.g->views[0].view.markers[0].corners_px[0][0] - (x0 + 0.05)) < 1e-9);
}

TEST_CASE("mirror_guide_asks_until_the_set_is_good")
{
	Guided t;
	t.push(m_mirror_marker_frame{});
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_SQUARE);
	CHECK_FALSE(t.st.want_far);
	CHECK(t.hold(-1, 0, 0.21));
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_TOP);

	// Half the tilt: taken as a chance view, but the request stays, and the real tilt replaces it.
	CHECK(t.hold(-7.5, 0, 0.21));
	CHECK(t.st.accepted == 2);
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_TOP);
	CHECK(t.st.tilted_views == 0);
	CHECK(t.hold(-12.5, 0, 0.21));
	CHECK(t.st.accepted == 2);
	CHECK(t.st.tilted_views == 1);
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_LEFT);
	CHECK(t.hold(-1, -13, 0.21));
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_RIGHT);
	CHECK(t.st.two_directions);
	CHECK(t.hold(-1, 13, 0.21));
	CHECK(t.hold(-10, -10, 0.21));
	// A tilt nobody manages is passed over after a while, and asked again at the end.
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_TOP_RIGHT);
	t.push(m_mirror_marker_frame{}, 460);
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_TOP);
	CHECK(t.st.want_far);
	CHECK(t.st.want_distance_m > 0.30);
	CHECK(t.hold(-12.5, 0, 0.34));
	CHECK(t.hold(-1, -13, 0.34));
	CHECK(t.hold(-1, 13, 0.34));
	CHECK(t.hold(-10, -10, 0.34));
	CHECK(t.hold(-10, 10, 0.34));
	CHECK(t.hold(-1, 0, 0.34));
	CHECK(t.st.accepted == 11);
	CHECK_FALSE(t.st.done);
	t.push(m_mirror_marker_frame{}, 4 * 460); // the four small tilts
	CHECK(t.st.want == M_MIRROR_GUIDE_WANT_TOP_RIGHT);
	CHECK_FALSE(t.st.want_far);
	CHECK(t.hold(-10, 10, 0.21));
	CHECK(t.st.accepted == 12);
	CHECK(t.st.done);

	// The solver wanted more: the guide goes on asking.
	REQUIRE(m_mirror_guide_extend(t.g.get(), 2));
	t.push(m_mirror_marker_frame{});
	CHECK_FALSE(t.st.done);
	CHECK(t.st.target == 14);
	// A better focal length measures every view again.
	const double before = t.g->views[1].distance_m;
	m_mirror_guide_set_focal(t.g.get(), t.config.focal_px * 1.1);
	CHECK(t.g->views[1].distance_m > before * 1.05);
	m_mirror_guide_set_focal(t.g.get(), NAN);
	CHECK(t.g->config.focal_px > 0);

	for (int i = 0; i < M_MIRROR_GUIDE_WANT_COUNT; i++) {
		CHECK(std::strlen(m_mirror_guide_want_text((m_mirror_guide_want)i)) > 5);
	}
	for (int i = 0; i < M_MIRROR_GUIDE_STATE_COUNT; i++) {
		CHECK(std::strlen(m_mirror_guide_state_text((m_mirror_guide_state)i)) > 3);
	}
}

/*
 * The whole way: pictures -> markers -> guided views -> observation file -> camera pose.
 */

TEST_CASE("mirror_marker_end_to_end")
{
	Guided t;
	mirror_render_scene &s = t.sc.s;
	s.k[0] = 0.05;
	s.k[1] = -0.10;
	s.cx = 642.0;
	s.cy = 358.5;
	s.t_m[0] = 0.0021;
	s.t_m[1] = 0.1012;
	s.t_m[2] = -0.0015;
	const double pitch = 1.4, yaw = -0.6, roll = 0.4;
	mirror_render_rotation(pitch, yaw, roll, s.r);
	s.line_s = 20e-3 / s.height;
	// The guide only knows a guess of the lens and of the camera's place.
	t.config.focal_px = 1.08 * s.fx;
	m_mirror_guide_init(t.g.get(), &t.config);

	Detector d(m_mirror_marker_detector_create(s.width, s.height));
	REQUIRE(d);
	mirror_render_person person;
	mirror_render_person_init(&person);
	const double dt = 1.0 / 8.0;
	int pictures = 0;
	while (!t.st.done && pictures < 420) {
		mirror_render_person_step(&person, pictures ? &t.st : nullptr, dt, &s);
		s.seed = (uint32_t)++pictures;
		const std::vector<uint8_t> px = t.sc.render();
		m_mirror_marker_frame f;
		REQUIRE(m_mirror_marker_detect(d.get(), px.data(), s.width, s.height, s.width, &f));
		t.now += (int64_t)(dt * 1e9);
		m_mirror_guide_push(t.g.get(), &f, t.now, &t.st);
	}
	REQUIRE(t.st.done);

	std::unique_ptr<u_mirror_observations> obs(new u_mirror_observations());
	std::snprintf(obs->camera_key, sizeof(obs->camera_key), "render:camera");
	std::snprintf(obs->screen, sizeof(obs->screen), "RENDER-0");
	std::snprintf(obs->setup, sizeof(obs->setup), "hand-mirror");
	std::snprintf(obs->size_source, sizeof(obs->size_source), "reported");
	std::snprintf(obs->mode, sizeof(obs->mode), "%dx%d", s.width, s.height);
	obs->synthetic = true;
	obs->pixel_width = s.screen_px[0];
	obs->pixel_height = s.screen_px[1];
	obs->width_m = t.screen_m[0];
	obs->height_m = t.screen_m[1];
	obs->stream_width = s.width;
	obs->stream_height = s.height;
	obs->input.marker_count = t.config.marker_count;
	std::copy_n(t.config.pattern, t.config.marker_count, obs->input.pattern);
	m_mirror_guide_fill_views(t.g.get(), &obs->input);
	std::vector<int64_t> when;
	for (int i = 0; i < t.g->view_count; i++) {
		when.push_back(t.g->views[i].capture_ns);
	}
	char *text = u_mirror_observations_format(obs.get(), when.data(), 27777.0, "tests_mirror_marker");
	REQUIRE(text != nullptr);

	std::unique_ptr<u_mirror_observations> back(new u_mirror_observations());
	char why[200] = "";
	const bool parsed = u_mirror_observations_parse(text, back.get(), why, sizeof(why));
	std::free(text);
	INFO(why);
	REQUIRE(parsed);
	REQUIRE(back->input.view_count == t.g->view_count);
	CHECK(back->synthetic);
	CHECK(back->input.pattern[3].id == 3);
	CHECK(std::fabs(back->input.pattern[3].corners_m[2][1] - obs->input.pattern[3].corners_m[2][1]) < 1e-7);
	CHECK(std::fabs(back->input.views[2].markers[1].corners_px[3][0] -
	                obs->input.views[2].markers[1].corners_px[3][0]) < 1e-4);
	const double square_mm = 6.0 * t.sc.layout.cell_px * t.screen_m[0] / s.screen_px[0] * 1000.0;
	CHECK(std::fabs(back->ruler_expected_mm - square_mm) < 0.01);

	std::unique_ptr<m_mirror_pose_result> r(new m_mirror_pose_result());
	const bool ok = m_mirror_pose_solve(&back->input, nullptr, r.get());
	std::printf(
	    "end to end: %d pictures, %d views; T error %.2f %.2f %.2f mm, angles %.3f %.3f %.3f deg, "
	    "f %+.2f %%, rms %.3f px\n",
	    pictures, r->used_count, (r->t_m[0] - s.t_m[0]) * 1e3, (r->t_m[1] - s.t_m[1]) * 1e3,
	    (r->t_m[2] - s.t_m[2]) * 1e3, r->pitch_deg - pitch, r->yaw_deg - yaw, r->roll_deg - roll,
	    (r->fx / s.fx - 1) * 100, r->rms_px);
	INFO(r->reason);
	REQUIRE(ok);
	CHECK(r->used_count >= 10);
	CHECK(std::fabs(r->t_m[0] - s.t_m[0]) < 0.0025);
	CHECK(std::fabs(r->t_m[1] - s.t_m[1]) < 0.0025);
	CHECK(std::fabs(r->t_m[2] - s.t_m[2]) < 0.008); // the weak one: its own gate is 12 mm
	CHECK(std::fabs(r->pitch_deg - pitch) < 0.4);
	CHECK(std::fabs(r->yaw_deg - yaw) < 0.4);
	CHECK(std::fabs(r->roll_deg - roll) < 0.2);
	CHECK(std::fabs(r->fx / s.fx - 1) < 0.015);

	// What the writer must not write.
	obs->input.views[0].markers[0].marker = 99;
	CHECK(u_mirror_observations_format(obs.get(), nullptr, 0, nullptr) == nullptr);
	CHECK(u_mirror_observations_format(nullptr, nullptr, 0, nullptr) == nullptr);
}
