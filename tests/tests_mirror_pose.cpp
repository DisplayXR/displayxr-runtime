// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Mirror pattern camera calibration solver (math/m_mirror_pose.h) and
 *        its observation file reader (util/u_mirror_observations.h).
 *
 * Two sources of data, on purpose:
 *
 *  - synthetic sets made here, by a projection written in this file (not the
 *    solver's own function), for exact recovery, the degenerate cases and one
 *    test per gate;
 *  - observation files from tools/tracking_rig/mirror_sim.py, a ray tracer
 *    whose model is richer than the solver's (thick glass, a Brown-Conrady
 *    lens, rolling shutter with tremor, detector misses, a wrong panel size).
 *    tests/fixtures/gen_mirror_pose_fixtures.py writes them.
 *
 * Every value is made up. Nothing here is a measurement of a real camera.
 */

#include "catch_amalgamated.hpp"

#include "math/m_mirror_pose.h"
#include "util/u_mirror_observations.h"

#include <cjson/cJSON.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#ifndef MIRROR_POSE_FIXTURE_DIR
#error "MIRROR_POSE_FIXTURE_DIR must point at tests/fixtures/mirror_pose"
#endif

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;

using Input = std::unique_ptr<m_mirror_pose_input>;
using Result = std::unique_ptr<m_mirror_pose_result>;

void
mul3(const double a[9], const double b[9], double o[9])
{
	double t[9];
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			t[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
		}
	}
	std::memcpy(o, t, sizeof(t));
}

void
rot_x(double deg, double r[9])
{
	const double c = cos(deg * kDeg), s = sin(deg * kDeg);
	const double m[9] = {1, 0, 0, 0, c, -s, 0, s, c};
	std::memcpy(r, m, sizeof(m));
}

void
rot_y(double deg, double r[9])
{
	const double c = cos(deg * kDeg), s = sin(deg * kDeg);
	const double m[9] = {c, 0, s, 0, 1, 0, -s, 0, c};
	std::memcpy(r, m, sizeof(m));
}

void
rot_z(double deg, double r[9])
{
	const double c = cos(deg * kDeg), s = sin(deg * kDeg);
	const double m[9] = {c, -s, 0, s, c, 0, 0, 0, 1};
	std::memcpy(r, m, sizeof(m));
}

//! A made-up camera on a made-up display.
struct Rig
{
	// Display and pattern.
	double width_m = 0.300, height_m = 0.190;
	int cols = 5, rows = 3;
	double marker_m = 0.040;
	// Camera pose: display point = t + R * camera point, R = Rz(roll) Ry(yaw) Rx(pitch).
	double t[3] = {0.004, 0.102, -0.003};
	double pitch = 2.0, yaw = -1.0, roll = 0.5;
	// Lens.
	int width = 1280, height = 960;
	double f = 900.0, cx = 640.0, cy = 480.0, k1 = 0.05, k2 = 0.0;

	void
	rotation(double r[9]) const
	{
		double rx[9], ry[9], rz[9], tmp[9];
		rot_x(pitch, rx);
		rot_y(yaw, ry);
		rot_z(roll, rz);
		mul3(ry, rx, tmp);
		mul3(rz, tmp, r);
	}
};

//! One mirror pose: tilts about the camera's X then Y axes, and the plane's distance.
struct Mirror
{
	double ax_deg, ay_deg, d;
	double f_scale = 1.0;   //!< this view's focal length / the rig's (a camera that refocused)
	double stretch_u = 1.0; //!< the picture stretched sideways about its centre (a view no plane explains)
	bool direct = false;    //!< un-mirror the picture: what a print-out would look like

	void
	normal(double n[3]) const
	{
		double rx[9], ry[9], m[9];
		rot_x(ax_deg, rx);
		rot_y(ay_deg, ry);
		mul3(ry, rx, m);
		n[0] = m[2];
		n[1] = m[5];
		n[2] = m[8];
	}
};

/*!
 * The observation model, written out here from the spec rather than taken
 * from the solver: p = R^T (X - T); p' = p - 2 (n.p - d) n; x = -p'x / p'z ...
 */
bool
project(const Rig &rig, const Mirror &mir, double x_m, double y_m, double uv[2])
{
	double r[9], n[3];
	rig.rotation(r);
	mir.normal(n);
	const double dx[3] = {x_m - rig.t[0], y_m - rig.t[1], -rig.t[2]};
	double p[3];
	for (int i = 0; i < 3; i++) {
		p[i] = r[0 + i] * dx[0] + r[3 + i] * dx[1] + r[6 + i] * dx[2];
	}
	const double k = n[0] * p[0] + n[1] * p[1] + n[2] * p[2] - mir.d;
	const double q[3] = {p[0] - 2 * k * n[0], p[1] - 2 * k * n[1], p[2] - 2 * k * n[2]};
	if (q[2] <= 0.01) {
		return false;
	}
	const double x = -q[0] / q[2], y = -q[1] / q[2];
	const double r2 = x * x + y * y;
	const double s = 1.0 + rig.k1 * r2 + rig.k2 * r2 * r2;
	const double f = rig.f * mir.f_scale;
	uv[0] = rig.cx + f * x * s * mir.stretch_u;
	uv[1] = rig.cy + f * y * s;
	if (mir.direct) {
		uv[0] = rig.width - uv[0];
	}
	return true;
}

struct Make
{
	double noise_px = 0.0;
	unsigned seed = 1;
	double keep_prob = 1.0;   //!< chance a visible marker is kept (partial views)
	double panel_scale = 1.0; //!< the panel size the solver is TOLD / the true one
};

//! The guided sequence: square on, then eight tilt directions, at a near and a far distance.
std::vector<Mirror>
guided(double tilt_deg = 11.0, double near_m = 0.24, double far_m = 0.36)
{
	static const int dirs[9][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
	std::vector<Mirror> v;
	for (double d : {near_m, far_m}) {
		for (const auto &dir : dirs) {
			if (dir[0] == 0 && dir[1] == 0 && d == far_m) {
				continue;
			}
			const double k = (dir[0] != 0 && dir[1] != 0) ? 0.7071 : 1.0;
			// A little pitch on top, so the screen (below the camera) stays in the picture.
			v.push_back(Mirror{-5.0 + dir[0] * tilt_deg * k, dir[1] * tilt_deg * k, d});
		}
	}
	return v;
}

Input
make_input(const Rig &rig, const std::vector<Mirror> &mirrors, const Make &mk = Make())
{
	Input in(new m_mirror_pose_input());
	std::memset(in.get(), 0, sizeof(*in));
	in->image_width = rig.width;
	in->image_height = rig.height;
	in->display_width_m = rig.width_m * mk.panel_scale;
	in->display_height_m = rig.height_m * mk.panel_scale;
	in->mirror = M_MIRROR_POSE_MIRROR_GLASS;
	in->focus = M_MIRROR_POSE_FOCUS_LOCKED;
	in->framing = M_MIRROR_POSE_FRAMING_OFF;

	// Markers on a grid centred on the panel; corners top-left, top-right, bottom-right, bottom-left.
	std::vector<std::vector<std::pair<double, double>>> truth;
	const double px = rig.width_m / rig.cols, py = rig.height_m / rig.rows;
	for (int r = 0; r < rig.rows; r++) {
		for (int c = 0; c < rig.cols; c++) {
			const double x0 = -rig.width_m / 2 + (c + 0.5) * px - rig.marker_m / 2;
			const double y0 = rig.height_m / 2 - (r + 0.5) * py + rig.marker_m / 2;
			const double cs[4][2] = {{x0, y0},
			                         {x0 + rig.marker_m, y0},
			                         {x0 + rig.marker_m, y0 - rig.marker_m},
			                         {x0, y0 - rig.marker_m}};
			m_mirror_pose_marker &m = in->pattern[in->marker_count++];
			m.id = 100 + r * rig.cols + c;
			truth.emplace_back();
			for (int k = 0; k < 4; k++) {
				truth.back().emplace_back(cs[k][0], cs[k][1]);
				m.corners_m[k][0] = cs[k][0] * mk.panel_scale;
				m.corners_m[k][1] = cs[k][1] * mk.panel_scale;
			}
		}
	}

	std::mt19937 rng(mk.seed);
	std::normal_distribution<double> gauss(0.0, 1.0);
	std::uniform_real_distribution<double> uni(0.0, 1.0);
	for (const Mirror &mir : mirrors) {
		m_mirror_pose_view &v = in->views[in->view_count];
		v.index = in->view_count;
		in->view_count++;
		for (int mi = 0; mi < in->marker_count; mi++) {
			double uv[4][2];
			bool visible = true;
			for (int k = 0; k < 4 && visible; k++) {
				visible = project(rig, mir, truth[mi][k].first, truth[mi][k].second, uv[k]) &&
				          uv[k][0] >= 0 && uv[k][0] < rig.width && uv[k][1] >= 0 &&
				          uv[k][1] < rig.height;
			}
			const bool kept = uni(rng) < mk.keep_prob;
			if (!visible || !kept) {
				continue;
			}
			m_mirror_pose_marker_obs &o = v.markers[v.marker_count++];
			o.marker = mi;
			for (int k = 0; k < 4; k++) {
				o.corners_px[k][0] = uv[k][0] + mk.noise_px * gauss(rng);
				o.corners_px[k][1] = uv[k][1] + mk.noise_px * gauss(rng);
			}
		}
	}
	return in;
}

Result
solve(const m_mirror_pose_input &in, const m_mirror_pose_options *opt = nullptr)
{
	Result r(new m_mirror_pose_result());
	const bool ok = m_mirror_pose_solve(&in, opt, r.get());
	REQUIRE(ok == (r->status == M_MIRROR_POSE_OK));
	return r;
}

struct Error
{
	double t_mm[3];
	double angle_deg;
	double f_rel;
};

Error
error_of(const m_mirror_pose_result &r, const double true_r[9], const double true_t[3], double true_f)
{
	Error e;
	for (int k = 0; k < 3; k++) {
		e.t_mm[k] = (r.t_m[k] - true_t[k]) * 1000.0;
	}
	// Angle of R_est^T R_true.
	double tr = 0.0;
	for (int i = 0; i < 9; i++) {
		tr += r.r[i] * true_r[i];
	}
	e.angle_deg = acos(std::min(1.0, std::max(-1.0, (tr - 1.0) / 2.0))) / kDeg;
	e.f_rel = r.fx / true_f - 1.0;
	return e;
}

Error
error_of(const m_mirror_pose_result &r, const Rig &rig)
{
	double rr[9];
	rig.rotation(rr);
	return error_of(r, rr, rig.t, rig.f);
}

std::string
flags(uint32_t f)
{
	std::string s;
	for (int b = 0; b < M_MIRROR_POSE_GATE_COUNT; b++) {
		if (f & (1u << b)) {
			s += (s.empty() ? "" : ",") + std::string(m_mirror_pose_gate_str(1u << b));
		}
	}
	return s.empty() ? "none" : s;
}

std::string
describe(const m_mirror_pose_result &r)
{
	char buf[640];
	std::snprintf(buf, sizeof(buf),
	              "status %s (%s) reject [%s] warn [%s] used %d/%d T (%.3f %.3f %.3f) mm f %.3f k (%.4f %.4f) c "
	              "(%.2f %.2f) rms %.4f loo %.4f spread T (%.3f %.3f %.3f) mm f %.3f%% ang %.3f corr %.3f %.3f",
	              m_mirror_pose_status_str(r.status), r.reason, flags(r.reject_flags).c_str(),
	              flags(r.warn_flags).c_str(), r.used_count, r.view_count, r.t_m[0] * 1e3, r.t_m[1] * 1e3,
	              r.t_m[2] * 1e3, r.fx, r.k[0], r.k[1], r.cx, r.cy, r.rms_px, r.loo_rms_px, r.spread_t_m[0] * 1e3,
	              r.spread_t_m[1] * 1e3, r.spread_t_m[2] * 1e3, r.spread_focal_rel * 100.0,
	              std::max(r.spread_angle_deg[0], std::max(r.spread_angle_deg[1], r.spread_angle_deg[2])),
	              r.corr_f_tz, r.corr_f_distance);
	return buf;
}

std::string
read_fixture(const std::string &name)
{
	const std::string path = std::string(MIRROR_POSE_FIXTURE_DIR) + "/" + name;
	std::ifstream f(path, std::ios::binary);
	REQUIRE(f.good());
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

struct Truth
{
	double t[3];
	double r[9];
	double f, cx, cy;
	double display_w;
};

Truth
fixture_truth(const std::string &text)
{
	Truth t = {};
	cJSON *root = cJSON_Parse(text.c_str());
	REQUIRE(root != nullptr);
	const cJSON *tr = cJSON_GetObjectItemCaseSensitive(root, "truth");
	const cJSON *pose = cJSON_GetObjectItemCaseSensitive(tr, "camera_pose");
	const cJSON *tm = cJSON_GetObjectItemCaseSensitive(pose, "t_m");
	const cJSON *q = cJSON_GetObjectItemCaseSensitive(pose, "q");
	double qq[4];
	for (int k = 0; k < 3; k++) {
		t.t[k] = cJSON_GetArrayItem(tm, k)->valuedouble;
	}
	for (int k = 0; k < 4; k++) {
		qq[k] = cJSON_GetArrayItem(q, k)->valuedouble;
	}
	const double x = qq[0], y = qq[1], z = qq[2], w = qq[3];
	const double m[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
	                     2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
	                     2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)};
	std::memcpy(t.r, m, sizeof(m));
	const cJSON *in = cJSON_GetObjectItemCaseSensitive(tr, "intrinsics");
	t.f = 0.5 * (cJSON_GetObjectItemCaseSensitive(in, "fx")->valuedouble +
	             cJSON_GetObjectItemCaseSensitive(in, "fy")->valuedouble);
	t.cx = cJSON_GetObjectItemCaseSensitive(in, "cx")->valuedouble;
	t.cy = cJSON_GetObjectItemCaseSensitive(in, "cy")->valuedouble;
	t.display_w =
	    cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(tr, "display"), "width_m")->valuedouble;
	cJSON_Delete(root);
	return t;
}

std::unique_ptr<u_mirror_observations>
parse_fixture(const std::string &text)
{
	std::unique_ptr<u_mirror_observations> obs(new u_mirror_observations());
	char why[256] = {0};
	const bool ok = u_mirror_observations_parse(text.c_str(), obs.get(), why, sizeof(why));
	INFO(why);
	REQUIRE(ok);
	return obs;
}

//! Text with `"key":<old>` replaced once by `"key":<new>`.
std::string
replaced(std::string text, const std::string &from, const std::string &to)
{
	const size_t at = text.find(from);
	REQUIRE(at != std::string::npos);
	text.replace(at, from.size(), to);
	return text;
}

} // namespace


/*
 *
 * The model: signs first.
 *
 */

TEST_CASE("mirror pose: sign invariants of the observation model", "[mirror_pose]")
{
	// Camera on the top bezel, R = I, mirror square on.
	const double r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
	const double t[3] = {0.0, 0.100, 0.0};
	const double n[3] = {0, 0, 1};
	const double d = 0.25, f = 900, cx = 640, cy = 480;
	double uv[2], right[2], above[2];
	REQUIRE(m_mirror_pose_project(r, t, f, cx, cy, 0, 0, n, d, t[0], t[1], uv));
	// The camera sees itself on its own axis.
	CHECK(uv[0] == Catch::Approx(cx).margin(1e-9));
	CHECK(uv[1] == Catch::Approx(cy).margin(1e-9));
	// A display point RIGHT of the camera (+X) lands LEFT of cx in the raw picture ...
	REQUIRE(m_mirror_pose_project(r, t, f, cx, cy, 0, 0, n, d, t[0] + 0.05, t[1], right));
	CHECK(right[0] < cx - 50.0);
	CHECK(right[1] == Catch::Approx(cy).margin(1e-9));
	// ... and a point ABOVE the camera lands above cy (v runs down).
	REQUIRE(m_mirror_pose_project(r, t, f, cx, cy, 0, 0, n, d, t[0], t[1] + 0.05, above));
	CHECK(above[1] < cy - 50.0);
	CHECK(above[0] == Catch::Approx(cx).margin(1e-9));
	// By hand: the reflection of (0.05, 0, 0) in z = 0.25 is (0.05, 0, 0.5): x = -0.1.
	CHECK(right[0] == Catch::Approx(cx - 0.1 * f).margin(1e-9));

	// The provider's pixel -> direction points at the reflected point.
	double p[3], dir[3];
	m_mirror_pose_reflect(r, t, n, d, t[0] + 0.05, t[1] - 0.12, p);
	REQUIRE(m_mirror_pose_project(r, t, f, cx, cy, 0, 0, n, d, t[0] + 0.05, t[1] - 0.12, uv));
	m_mirror_pose_pixel_to_direction(f, cx, cy, uv[0], uv[1], dir);
	const double pn = sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
	CHECK((dir[0] * p[0] + dir[1] * p[1] + dir[2] * p[2]) / pn == Catch::Approx(1.0).margin(1e-12));
	CHECK(p[2] > 0.0);

	// A point behind the mirror plane's reach is not "seen".
	const double away[3] = {0, 0, -1};
	CHECK_FALSE(m_mirror_pose_project(r, t, f, cx, cy, 0, 0, away, d, 0.0, 0.0, uv));

	// Winding: a marker in the pattern's order is seen with a NEGATIVE signed area in a mirror, positive direct.
	const Rig rig;
	for (const Mirror &mir : guided()) {
		const double cs[4][2] = {{-0.02, 0.02}, {0.02, 0.02}, {0.02, -0.02}, {-0.02, -0.02}};
		double px[4][2], dpx[4][2];
		Mirror direct = mir;
		direct.direct = true;
		for (int k = 0; k < 4; k++) {
			REQUIRE(project(rig, mir, cs[k][0], cs[k][1], px[k]));
			REQUIRE(project(rig, direct, cs[k][0], cs[k][1], dpx[k]));
			// The file-local projection and the solver's are the same function of the same numbers.
			double rr[9], nn[3], sv[2];
			rig.rotation(rr);
			mir.normal(nn);
			REQUIRE(m_mirror_pose_project(rr, rig.t, rig.f, rig.cx, rig.cy, rig.k1, rig.k2, nn, mir.d,
			                              cs[k][0], cs[k][1], sv));
			CHECK(sv[0] == Catch::Approx(px[k][0]).margin(1e-9));
			CHECK(sv[1] == Catch::Approx(px[k][1]).margin(1e-9));
		}
		CHECK(m_mirror_pose_signed_area(px) < 0.0);
		CHECK(m_mirror_pose_signed_area(dpx) > 0.0);
	}
}

TEST_CASE("mirror pose: the simulator's truth lands on the simulator's corners", "[mirror_pose][fixture]")
{
	// Frames and signs against the independent ray tracer: with the file's truth (pose, focal length,
	// principal point, k1, k2) and each view's best plane, the solver's model must reproduce the corners.
	// The truth is used HERE, to check the model; the solver never sees it.
	const std::string text = read_fixture("ideal.json");
	const Truth truth = fixture_truth(text);
	auto obs = parse_fixture(text);
	Result r = solve(obs->input);
	INFO(describe(*r));
	REQUIRE(r->status == M_MIRROR_POSE_OK);
	double worst = 0.0;
	int n = 0;
	for (int j = 0; j < obs->input.view_count; j++) {
		const m_mirror_pose_view &v = obs->input.views[j];
		for (int i = 0; i < v.marker_count; i++) {
			for (int k = 0; k < 4; k++) {
				const double *X = obs->input.pattern[v.markers[i].marker].corners_m[k];
				double uv[2];
				// Truth pose and lens (k1 of the ideal rig), the solved plane of this view.
				REQUIRE(m_mirror_pose_project(truth.r, truth.t, truth.f, truth.cx, truth.cy, 0.071, 0.0,
				                              r->view_normal[j], r->view_distance_m[j], X[0], X[1],
				                              uv));
				worst = std::max(worst, hypot(uv[0] - v.markers[i].corners_px[k][0],
				                              uv[1] - v.markers[i].corners_px[k][1]));
				n++;
			}
		}
	}
	CHECK(n > 300);
	CHECK(worst < 0.01); // the file rounds corners to 1e-4 px
}


/*
 *
 * Recovery.
 *
 */

TEST_CASE("mirror pose: exact recovery on the solver's own model", "[mirror_pose]")
{
	const Rig rig;
	Input in = make_input(rig, guided());
	Result r = solve(*in);
	INFO(describe(*r));
	REQUIRE(r->status == M_MIRROR_POSE_OK);
	CHECK(r->reject_flags == 0u);
	const Error e = error_of(*r, rig);
	CHECK(fabs(e.t_mm[0]) < 0.005);
	CHECK(fabs(e.t_mm[1]) < 0.005);
	CHECK(fabs(e.t_mm[2]) < 0.02); // T_z included: it is observable here
	CHECK(e.angle_deg < 0.001);
	CHECK(fabs(e.f_rel) < 1e-5);
	CHECK(r->k[0] == Catch::Approx(rig.k1).margin(1e-5));
	CHECK(r->k[1] == 0.0);
	CHECK(r->freed_focal);
	CHECK(r->freed_k1);
	CHECK_FALSE(r->freed_k2);        // not a wide lens
	CHECK_FALSE(r->freed_principal); // nothing to gain: it stays at the image centre
	CHECK(r->cx == 640.0);
	CHECK(r->cy == 480.0);
	CHECK(r->fx == r->fy);
	CHECK(r->rms_px < 1e-4);
	CHECK(r->used_count == 17);
	CHECK(r->pitch_deg == Catch::Approx(rig.pitch).margin(1e-3));
	CHECK(r->yaw_deg == Catch::Approx(rig.yaw).margin(1e-3));
	CHECK(r->roll_deg == Catch::Approx(rig.roll).margin(1e-3));
	// The quaternion is the matrix.
	const double *q = r->q;
	CHECK(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3] == Catch::Approx(1.0).margin(1e-12));
	CHECK(1 - 2 * (q[1] * q[1] + q[2] * q[2]) == Catch::Approx(r->r[0]).margin(1e-9));
	CHECK(2 * (q[1] * q[2] + q[0] * q[3]) == Catch::Approx(r->r[7]).margin(1e-9));
	// The mirror planes are a by-product: the first view is tilted 3 deg about X at 0.24 m.
	double n0[3];
	guided()[0].normal(n0);
	CHECK(r->view_distance_m[0] == Catch::Approx(0.24).margin(1e-5));
	for (int k = 0; k < 3; k++) {
		CHECK(r->view_normal[0][k] == Catch::Approx(n0[k]).margin(1e-5));
	}
	// Same input, same answer (the subsets are drawn from a fixed seed).
	Result again = solve(*in);
	CHECK(std::memcmp(r.get(), again.get(), sizeof(*r)) == 0);
}

TEST_CASE("mirror pose: an external camera, far from identity", "[mirror_pose]")
{
	Rig rig;
	rig.t[0] = -0.060;
	rig.t[1] = 0.150;
	rig.t[2] = 0.035;
	rig.pitch = 14.0;
	rig.yaw = 9.0;
	rig.roll = -4.0;
	Input in = make_input(rig, guided());
	Result r = solve(*in);
	INFO(describe(*r));
	REQUIRE(r->solved);
	const Error e = error_of(*r, rig);
	CHECK(fabs(e.t_mm[0]) < 0.01);
	CHECK(fabs(e.t_mm[1]) < 0.01);
	CHECK(fabs(e.t_mm[2]) < 0.03);
	CHECK(e.angle_deg < 0.001);
	// Reported, never an input: this is not a bezel camera, and the solve is not bent toward one.
	CHECK_FALSE(r->looks_built_in);
	CHECK(r->rotation_from_identity_deg > 10.0);
}

TEST_CASE("mirror pose: the principal point is freed only when the data asks clearly", "[mirror_pose]")
{
	Rig rig;
	rig.cx = 640.0 + 14.0;
	rig.cy = 480.0 - 11.0;
	Input in = make_input(rig, guided());
	Result r = solve(*in);
	INFO(describe(*r));
	REQUIRE(r->status == M_MIRROR_POSE_OK);
	CHECK(r->freed_principal);
	CHECK(r->cx == Catch::Approx(rig.cx).margin(0.01));
	CHECK(r->cy == Catch::Approx(rig.cy).margin(0.01));
	const Error e = error_of(*r, rig);
	CHECK(fabs(e.t_mm[2]) < 0.05);
	CHECK(e.angle_deg < 0.002);

	// With noise and a principal point at the centre there is nothing clear to gain: it stays put.
	Make mk;
	mk.noise_px = 0.2;
	Input noisy = make_input(Rig(), guided(), mk);
	Result rn = solve(*noisy);
	INFO(describe(*rn));
	REQUIRE(rn->solved);
	CHECK_FALSE(rn->freed_principal);
	CHECK(rn->cx == 640.0);
	CHECK(rn->cy == 480.0);
	CHECK(rn->sigma_cx == 0.0);
}

TEST_CASE("mirror pose: k2 is for a wide lens whose markers reach the corners", "[mirror_pose]")
{
	Rig rig;
	rig.f = 620.0; // about 92 deg horizontal
	rig.k1 = -0.12;
	rig.k2 = 0.03;
	Input in = make_input(rig, guided(14.0, 0.13, 0.20));
	Result r = solve(*in);
	INFO(describe(*r));
	REQUIRE(r->status == M_MIRROR_POSE_OK);
	CHECK(r->hfov_deg > 80.0);
	CHECK(r->freed_k2);
	CHECK(r->k[0] == Catch::Approx(rig.k1).margin(1e-4));
	CHECK(r->k[1] == Catch::Approx(rig.k2).margin(1e-4));
	const Error e = error_of(*r, rig);
	CHECK(fabs(e.t_mm[2]) < 0.05);
	CHECK(fabs(e.f_rel) < 1e-4);

	// The same k2 on a narrower lens is left alone: k2 stays 0 and the residual says so.
	Rig narrow;
	narrow.k1 = -0.12;
	narrow.k2 = 0.6;
	Input in2 = make_input(narrow, guided());
	Result r2 = solve(*in2);
	INFO(describe(*r2));
	REQUIRE(r2->solved);
	CHECK(r2->hfov_deg < 80.0);
	CHECK_FALSE(r2->freed_k2);
	CHECK(r2->k[1] == 0.0);
	CHECK(r2->rms_px > 0.01);

	// --no-distortion: the fit redone without the radial terms.
	m_mirror_pose_options opt;
	m_mirror_pose_options_init(&opt);
	opt.no_distortion = true;
	Result r3 = solve(*in, &opt);
	REQUIRE(r3->solved);
	CHECK(r3->k[0] == 0.0);
	CHECK(r3->k[1] == 0.0);
	CHECK_FALSE(r3->freed_k1);
	CHECK_FALSE(r3->freed_k2);
	CHECK(r3->rms_px > r->rms_px + 0.05);
}

TEST_CASE("mirror pose: noise, partial views", "[mirror_pose]")
{
	const Rig rig;
	double worst_xy = 0.0, worst_z = 0.0, worst_ang = 0.0, worst_f = 0.0;
	int passed = 0;
	for (unsigned seed = 1; seed <= 8; seed++) {
		Make mk;
		mk.noise_px = 0.25;
		mk.seed = seed;
		mk.keep_prob = 0.7; // a third of the markers lost in every view
		Input in = make_input(rig, guided(), mk);
		Result r = solve(*in);
		INFO("seed " << seed << ": " << describe(*r));
		REQUIRE(r->solved);
		CHECK(r->reject_flags == 0u);
		passed += r->status == M_MIRROR_POSE_OK;
		const Error e = error_of(*r, rig);
		worst_xy = std::max(worst_xy, std::max(fabs(e.t_mm[0]), fabs(e.t_mm[1])));
		worst_z = std::max(worst_z, fabs(e.t_mm[2]));
		worst_ang = std::max(worst_ang, e.angle_deg);
		worst_f = std::max(worst_f, fabs(e.f_rel));
		// The residual is the noise: sqrt(2) * 0.25 per corner.
		CHECK(r->rms_px == Catch::Approx(0.25 * sqrt(2.0)).epsilon(0.15));
		// The formal sigma is reported and is NOT the gate; the spread is at least of its order.
		CHECK(r->sigma_t_m[2] > 0.0);
		CHECK(r->spread_t_m[2] > 0.3 * r->sigma_t_m[2]);
		// T_z is the weak one: its own line.
		CHECK(r->spread_t_m[2] > r->spread_t_m[0]);
		CHECK(r->spread_t_m[2] > r->spread_t_m[1]);
	}
	std::printf(
	    "[mirror_pose] 8 noisy partial sets (0.25 px): worst |dT_xy| %.2f mm, |dT_z| %.2f mm, angle %.3f "
	    "deg, f %.2f %%\n",
	    worst_xy, worst_z, worst_ang, worst_f * 100.0);
	CHECK(passed == 8);
	CHECK(worst_xy < 1.5);
	CHECK(worst_z < 6.0);
	CHECK(worst_ang < 0.3);
	CHECK(worst_f < 0.008);
}

TEST_CASE("mirror pose: a wrong panel size scales T and the planes, not the intrinsics", "[mirror_pose]")
{
	const Rig rig;
	Make told;
	told.panel_scale = 1.02; // the display reports 2 % too large
	Input in = make_input(rig, guided(), told);
	Result r = solve(*in);
	Result ref = solve(*make_input(rig, guided()));
	INFO(describe(*r));
	REQUIRE(r->status == M_MIRROR_POSE_OK);
	REQUIRE(ref->status == M_MIRROR_POSE_OK);
	for (int k = 0; k < 3; k++) {
		CHECK(r->t_m[k] == Catch::Approx(1.02 * rig.t[k]).margin(2e-5));
	}
	CHECK(r->view_distance_m[3] == Catch::Approx(1.02 * ref->view_distance_m[3]).margin(2e-5));
	CHECK(r->fx == Catch::Approx(rig.f).epsilon(1e-5));
	CHECK(r->k[0] == Catch::Approx(rig.k1).margin(1e-5));
	CHECK(error_of(*r, rig).angle_deg < 0.001);
	// Nothing in the data can tell: no gate fires. The ruler check is what catches it (reader test below).
	CHECK(r->reject_flags == 0u);
}


/*
 *
 * Refusals: input, conditions, degenerate sets.
 *
 */

TEST_CASE("mirror pose: invalid input", "[mirror_pose]")
{
	const Rig rig;
	Result r(new m_mirror_pose_result());
	CHECK_FALSE(m_mirror_pose_solve(nullptr, nullptr, r.get()));
	CHECK(r->status == M_MIRROR_POSE_ERROR_INVALID_INPUT);
	CHECK_FALSE(m_mirror_pose_solve(nullptr, nullptr, nullptr));

	Input in = make_input(rig, guided());
	in->views[2].markers[1].corners_px[3][0] = NAN;
	CHECK(solve(*in)->status == M_MIRROR_POSE_ERROR_INVALID_INPUT);

	in = make_input(rig, guided());
	in->views[2].markers[0].marker = in->marker_count;
	CHECK(solve(*in)->status == M_MIRROR_POSE_ERROR_INVALID_INPUT);

	in = make_input(rig, guided());
	in->image_width = 0;
	CHECK(solve(*in)->status == M_MIRROR_POSE_ERROR_INVALID_INPUT);

	in = make_input(rig, guided());
	in->view_count = M_MIRROR_POSE_MAX_VIEWS + 1;
	CHECK(solve(*in)->status == M_MIRROR_POSE_ERROR_INVALID_INPUT);

	// A pattern in another frame (y down, or corners in another order) is refused, not solved mirrored.
	in = make_input(rig, guided());
	for (int k = 0; k < 4; k++) {
		in->pattern[4].corners_m[k][1] = -in->pattern[4].corners_m[k][1];
	}
	Result bad = solve(*in);
	CHECK(bad->status == M_MIRROR_POSE_ERROR_INVALID_INPUT);
	CHECK(std::string(bad->reason).find("wound") != std::string::npos);

	CHECK(std::string(m_mirror_pose_status_str(M_MIRROR_POSE_REJECTED_QUALITY)) == "rejected_quality");
	CHECK(std::string(m_mirror_pose_gate_str(M_MIRROR_POSE_GATE_SPREAD_TZ)) == "spread_tz");
	CHECK(std::string(m_mirror_pose_gate_str(3u)) == "?");
	CHECK(std::string(m_mirror_pose_view_state_str(M_MIRROR_POSE_VIEW_REFUSED_DIRECT)) == "refused_direct");
	for (int b = 0; b < M_MIRROR_POSE_GATE_COUNT; b++) {
		CHECK(std::string(m_mirror_pose_gate_str(1u << b)) != "?");
	}
	CHECK(std::string(m_mirror_pose_gate_str(1u << M_MIRROR_POSE_GATE_COUNT)) == "?");
}

TEST_CASE("mirror pose: capture conditions", "[mirror_pose]")
{
	const Rig rig;
	Input in = make_input(rig, guided());

	in->mirror = M_MIRROR_POSE_MIRROR_ACRYLIC;
	Result r = solve(*in);
	CHECK(r->status == M_MIRROR_POSE_ERROR_CONDITIONS);
	CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_MIRROR);
	CHECK_FALSE(r->solved);
	in->mirror = M_MIRROR_POSE_MIRROR_GLASS;

	// Autofocus that was not locked: the two-distance set is refused.
	in->focus = M_MIRROR_POSE_FOCUS_AUTO;
	r = solve(*in);
	CHECK(r->status == M_MIRROR_POSE_ERROR_CONDITIONS);
	CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_FOCUS);
	in->focus = M_MIRROR_POSE_FOCUS_FIXED;

	in->framing = M_MIRROR_POSE_FRAMING_ON;
	r = solve(*in);
	CHECK(r->status == M_MIRROR_POSE_ERROR_CONDITIONS);
	CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_FRAMING);
	in->framing = M_MIRROR_POSE_FRAMING_OFF;

	// A fixed-focus camera is as good as a locked one.
	r = solve(*in);
	CHECK(r->status == M_MIRROR_POSE_OK);
	CHECK((r->warn_flags & (M_MIRROR_POSE_GATE_MIRROR | M_MIRROR_POSE_GATE_FOCUS | M_MIRROR_POSE_GATE_FRAMING)) ==
	      0u);

	// Unknown conditions are solved and flagged.
	in->mirror = M_MIRROR_POSE_MIRROR_UNKNOWN;
	in->focus = M_MIRROR_POSE_FOCUS_UNKNOWN;
	in->framing = M_MIRROR_POSE_FRAMING_UNKNOWN;
	r = solve(*in);
	CHECK(r->status == M_MIRROR_POSE_OK);
	const uint32_t all = M_MIRROR_POSE_GATE_MIRROR | M_MIRROR_POSE_GATE_FOCUS | M_MIRROR_POSE_GATE_FRAMING;
	CHECK((r->warn_flags & all) == all);
}

TEST_CASE("mirror pose: too few views, parallel views, tilt about one axis", "[mirror_pose]")
{
	const Rig rig;
	// Two views can never fix the pose.
	Result r = solve(*make_input(rig, {Mirror{-5, 0, 0.24}, Mirror{-16, 0, 0.24}}));
	CHECK(r->status == M_MIRROR_POSE_ERROR_TOO_FEW_VIEWS);
	CHECK_FALSE(r->solved);
	CHECK(solve(*make_input(rig, {}))->status == M_MIRROR_POSE_ERROR_TOO_FEW_VIEWS);

	// Ten views, all with the same normal, at ten distances: clean pixels, no pose.
	std::vector<Mirror> parallel;
	for (int i = 0; i < 10; i++) {
		parallel.push_back(Mirror{-5, 0, 0.22 + 0.02 * i});
	}
	Make mk;
	mk.noise_px = 0.1;
	r = solve(*make_input(rig, parallel, mk));
	INFO(describe(*r));
	CHECK(r->status == M_MIRROR_POSE_ERROR_DEGENERATE);
	CHECK_FALSE(r->solved);
	CHECK(std::string(r->reason).find("two different directions") != std::string::npos);

	// Tilted, but only up and down (about one axis): the normals are coplanar. Refused too.
	std::vector<Mirror> one_axis;
	for (int i = 0; i < 10; i++) {
		one_axis.push_back(Mirror{-16.0 + 2.2 * i, 0, i % 2 ? 0.24 : 0.36});
	}
	r = solve(*make_input(rig, one_axis, mk));
	INFO(describe(*r));
	CHECK(r->status == M_MIRROR_POSE_ERROR_DEGENERATE);

	// Three good views are the mathematical minimum: a pose comes out, and it can never pass, because
	// nothing can be left out to check it.
	m_mirror_pose_options opt;
	m_mirror_pose_options_init(&opt);
	opt.min_views = 3;
	opt.min_tilted_views = 2;
	opt.min_distance_ratio = 1.0;
	Rig pinhole = rig;
	pinhole.k1 = 0.0;
	r = solve(*make_input(pinhole, {Mirror{-16, 0, 0.24}, Mirror{-5, 11, 0.24}, Mirror{2.8, -7.8, 0.36}}), &opt);
	INFO(describe(*r));
	CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
	REQUIRE(r->solved);
	CHECK((r->reject_flags & M_MIRROR_POSE_GATE_LEAVE_ONE_OUT) != 0u);
	CHECK((r->reject_flags & M_MIRROR_POSE_GATE_SPREAD_TZ) != 0u);
	CHECK(std::isnan(r->loo_rms_px));
	const Error e = error_of(*r, pinhole);
	CHECK(fabs(e.t_mm[0]) < 0.01);
	CHECK(fabs(e.t_mm[1]) < 0.01);
	CHECK(fabs(e.t_mm[2]) < 0.05);
	CHECK(e.angle_deg < 0.002);
	CHECK(fabs(e.f_rel) < 1e-4); // from the planar constraints alone
	CHECK(r->focal_source == M_MIRROR_POSE_FOCAL_PLANAR);
	CHECK_FALSE(r->freed_focal);
}

TEST_CASE("mirror pose: a focal length that is only a guess never passes", "[mirror_pose]")
{
	// A very wide lens (outside what the planar start accepts) and three views: the focal length starts
	// from the field-of-view guess and, with nothing to leave out, is never refined.
	Rig rig;
	rig.f = 240.0;
	rig.k1 = 0.0;
	m_mirror_pose_options opt;
	m_mirror_pose_options_init(&opt);
	opt.min_views = 3;
	opt.min_tilted_views = 2;
	opt.min_distance_ratio = 1.0;
	opt.prior_hfov_deg = 139.0; // close to the truth: the pose is fine, the focal length is still unverified
	Result r = solve(*make_input(rig, {Mirror{-16, 0, 0.07}, Mirror{-5, 11, 0.07}, Mirror{2.8, -7.8, 0.10}}), &opt);
	INFO(describe(*r));
	REQUIRE(r->solved);
	CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
	CHECK(r->focal_source == M_MIRROR_POSE_FOCAL_PRIOR);
	CHECK_FALSE(r->freed_focal);
	CHECK((r->reject_flags & M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED) != 0u);
	CHECK(r->fx == Catch::Approx(640.0 / tan(69.5 * kDeg)).margin(1e-6));

	// The planar start, when it is all there is, is flagged, not refused (three ordinary views).
	Rig plain;
	plain.k1 = 0.0;
	r = solve(*make_input(plain, {Mirror{-16, 0, 0.24}, Mirror{-5, 11, 0.24}, Mirror{2.8, -7.8, 0.36}}), &opt);
	INFO(describe(*r));
	CHECK(r->focal_source == M_MIRROR_POSE_FOCAL_PLANAR);
	CHECK((r->reject_flags & M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED) == 0u);
	CHECK((r->warn_flags & M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED) != 0u);
}

TEST_CASE("mirror pose: per-view checks", "[mirror_pose]")
{
	const Rig rig;
	std::vector<Mirror> views = guided();

	SECTION("a direct (not mirrored) view is refused, the rest solves")
	{
		views[4].direct = true;
		Result r = solve(*make_input(rig, views));
		INFO(describe(*r));
		CHECK(r->view_state[4] == M_MIRROR_POSE_VIEW_REFUSED_DIRECT);
		CHECK(r->refused_count == 1);
		CHECK(r->used_count == 16);
		CHECK(r->status == M_MIRROR_POSE_OK);
		CHECK(fabs(error_of(*r, rig).t_mm[2]) < 0.02);
	}
	SECTION("one direct marker makes the view direct")
	{
		Input in = make_input(rig, views);
		std::swap(in->views[5].markers[2].corners_px[1][0], in->views[5].markers[2].corners_px[3][0]);
		std::swap(in->views[5].markers[2].corners_px[1][1], in->views[5].markers[2].corners_px[3][1]);
		Result r = solve(*in);
		CHECK(r->view_state[5] == M_MIRROR_POSE_VIEW_REFUSED_DIRECT);
		CHECK(r->status == M_MIRROR_POSE_OK);
	}
	SECTION("too few markers")
	{
		Input in = make_input(rig, views);
		REQUIRE(in->views[7].marker_count >= 6);
		in->views[7].marker_count = 5;
		Result r = solve(*in);
		CHECK(r->view_state[7] == M_MIRROR_POSE_VIEW_REFUSED_MARKERS);
		CHECK(r->view_state[6] == M_MIRROR_POSE_VIEW_USED);
		CHECK(r->refused_count == 1);
	}
	SECTION("too little of the picture covered")
	{
		// Keep one row of markers in a view: wide enough, not high enough.
		Input in = make_input(rig, views);
		m_mirror_pose_view &v = in->views[0];
		int kept = 0;
		for (int i = 0; i < v.marker_count; i++) {
			if (v.markers[i].marker < rig.cols) {
				v.markers[kept++] = v.markers[i];
			}
		}
		REQUIRE(kept >= 4);
		v.marker_count = kept;
		m_mirror_pose_options opt;
		m_mirror_pose_options_init(&opt);
		opt.min_markers = 4;
		Result r = solve(*in, &opt);
		INFO(describe(*r));
		CHECK(r->view_state[0] == M_MIRROR_POSE_VIEW_REFUSED_COVERAGE);
		CHECK(r->view_state[1] == M_MIRROR_POSE_VIEW_USED);
	}
	SECTION("a view that repeats an earlier one brings nothing new")
	{
		views.push_back(views[3]);
		views.back().ax_deg += 2.0; // 2 deg and the same distance: inside 5 deg / 15 %
		Make mk;
		mk.noise_px = 0.1;
		Result r = solve(*make_input(rig, views, mk));
		INFO(describe(*r));
		CHECK(r->view_state[views.size() - 1] == M_MIRROR_POSE_VIEW_REFUSED_REDUNDANT);
		CHECK(r->view_state[3] == M_MIRROR_POSE_VIEW_USED);
		CHECK(r->refused_count == 1);
		CHECK(r->used_count == 17);
		// Same normal at another distance IS new information.
		views.back().ax_deg -= 2.0;
		views.back().d = 0.30;
		r = solve(*make_input(rig, views, mk));
		CHECK(r->view_state[views.size() - 1] == M_MIRROR_POSE_VIEW_USED);
	}
}


/*
 *
 * The gates, one at a time.
 *
 */

TEST_CASE("mirror pose: set gates", "[mirror_pose]")
{
	const Rig rig;
	Make mk;
	mk.noise_px = 0.1;

	SECTION("seven views are one too few")
	{
		std::vector<Mirror> v = guided();
		v.resize(4);
		v.push_back(guided()[9]);
		v.push_back(guided()[11]);
		v.push_back(guided()[14]);
		Result r = solve(*make_input(rig, v, mk));
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_SET);
		CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_VIEWS);
		CHECK_FALSE(r->solved);
		CHECK(r->used_count == 7);
		// One more and the same kind of set passes.
		v.push_back(guided()[16]);
		r = solve(*make_input(rig, v, mk));
		INFO(describe(*r));
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_VIEWS) == 0u);
		CHECK(r->solved);
	}
	SECTION("people tilt a fifth of what they are asked: measured, not trusted")
	{
		// 17 views "tilted" by 4 deg: the virtual screen moves 8 deg, far below 20.
		Result r = solve(*make_input(rig, guided(4.0), mk));
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_SET);
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_TILT) != 0u);
		CHECK(r->tilted_views == 0);
		CHECK_FALSE(r->solved);
		// The tilt it measured is the real one (twice the mirror's angle to the screen), short of the 20 deg
		// line.
		double most = 0.0;
		for (int j = 0; j < r->view_count; j++) {
			most = std::max(most, r->view_tilt_deg[j]);
		}
		CHECK(most > 4.0);
		CHECK(most < 20.0);
	}
	SECTION("enough tilt, but up and down only")
	{
		// Strong tilts about X, weak ones about Y (enough to solve, not enough to count).
		std::vector<Mirror> v;
		const double near_ax[5] = {-16.0, -10.5, -5.0, 0.5, 6.0}, far_ax[5] = {-19.0, -12.0, -5.0, 2.0, 9.0};
		for (int i = 0; i < 5; i++) {
			v.push_back(Mirror{near_ax[i], (i % 3 - 1) * 2.0, 0.24});
			v.push_back(Mirror{far_ax[i], (1 - i % 3) * 2.0, 0.36});
		}
		Result r = solve(*make_input(rig, v, mk));
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_SET);
		CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_TILT);
		CHECK(r->tilted_views >= 3);
		CHECK_FALSE(r->tilt_two_directions);
		CHECK(std::string(r->reason).find("one axis") != std::string::npos);
	}
	SECTION("one distance only")
	{
		Result r = solve(*make_input(rig, guided(11.0, 0.28, 0.33), mk));
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_SET);
		CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_DISTANCES);
		CHECK(r->distance_ratio == Catch::Approx(0.33 / 0.28).margin(0.03));
		// One far view among near ones does not make "two distances".
		std::vector<Mirror> v = guided(11.0, 0.28, 0.33);
		v[16].d = 0.50;
		r = solve(*make_input(rig, v, mk));
		INFO(describe(*r));
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_DISTANCES) != 0u);
	}
}

TEST_CASE("mirror pose: result gates", "[mirror_pose]")
{
	const Rig rig;
	Make mk;
	mk.noise_px = 0.2;
	Input in = make_input(rig, guided(), mk);
	m_mirror_pose_options opt;
	m_mirror_pose_options_init(&opt);

	// The reference: this set passes every gate with the defaults.
	Result ref = solve(*in);
	INFO(describe(*ref));
	REQUIRE(ref->status == M_MIRROR_POSE_OK);
	REQUIRE(ref->reject_flags == 0u);

	SECTION("each threshold is wired to its own bit, reject and warn")
	{
		struct Case
		{
			m_mirror_pose_limit m_mirror_pose_options::*limit;
			uint32_t bit;
			double value;
		};
		const double ang =
		    std::max(ref->spread_angle_deg[0], std::max(ref->spread_angle_deg[1], ref->spread_angle_deg[2]));
		const Case cases[] = {
		    {&m_mirror_pose_options::rms_px, M_MIRROR_POSE_GATE_RMS, ref->rms_px / ref->pixel_scale},
		    {&m_mirror_pose_options::loo_ratio, M_MIRROR_POSE_GATE_LEAVE_ONE_OUT, ref->loo_ratio},
		    {&m_mirror_pose_options::spread_txy_m, M_MIRROR_POSE_GATE_SPREAD_TXY,
		     std::max(ref->spread_t_m[0], ref->spread_t_m[1])},
		    {&m_mirror_pose_options::spread_tz_m, M_MIRROR_POSE_GATE_SPREAD_TZ, ref->spread_t_m[2]},
		    {&m_mirror_pose_options::spread_focal_rel, M_MIRROR_POSE_GATE_SPREAD_FOCAL, ref->spread_focal_rel},
		    {&m_mirror_pose_options::spread_angle_deg, M_MIRROR_POSE_GATE_SPREAD_ANGLE, ang},
		    {&m_mirror_pose_options::correlation, M_MIRROR_POSE_GATE_CORR_F_TZ, fabs(ref->corr_f_tz)},
		};
		for (const Case &c : cases) {
			INFO("gate " << m_mirror_pose_gate_str(c.bit) << " value " << c.value);
			REQUIRE(c.value > 0.0);
			// Just below the measured value: rejects, and only this gate (correlation has two bits).
			m_mirror_pose_options o = opt;
			(o.*(c.limit)).reject = c.value * 0.98;
			(o.*(c.limit)).warn = c.value * 0.5;
			Result r = solve(*in, &o);
			INFO(describe(*r));
			CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
			CHECK((r->reject_flags & c.bit) != 0u);
			CHECK((r->reject_flags & ~(c.bit | M_MIRROR_POSE_GATE_CORR_F_DISTANCE)) == 0u);
			CHECK(r->solved); // the numbers stay, for the report
			CHECK(std::string(r->reason).find(m_mirror_pose_gate_str(c.bit)) != std::string::npos);
			// Just above: passes; with the warn line below the value: warns.
			(o.*(c.limit)).reject = c.value * 1.02;
			r = solve(*in, &o);
			INFO(describe(*r));
			CHECK((r->reject_flags & c.bit) == 0u);
			CHECK((r->warn_flags & c.bit) != 0u);
			(o.*(c.limit)).warn = c.value * 1.01;
			r = solve(*in, &o);
			CHECK((r->warn_flags & c.bit) == 0u);
		}
		// f against the mean mirror distance has its own bit.
		m_mirror_pose_options o = opt;
		o.correlation.reject = fabs(ref->corr_f_distance) * 0.98;
		REQUIRE(fabs(ref->corr_f_distance) > fabs(ref->corr_f_tz));
		o.correlation.reject = 0.5 * (fabs(ref->corr_f_distance) + fabs(ref->corr_f_tz));
		Result r = solve(*in, &o);
		CHECK(r->reject_flags == (uint32_t)M_MIRROR_POSE_GATE_CORR_F_DISTANCE);
	}
	SECTION("pixel thresholds scale with the picture")
	{
		// The same set seen at half the resolution: half the pixels, half the RMS, the same verdict.
		Rig half = rig;
		half.width /= 2;
		half.height /= 2;
		half.f /= 2;
		half.cx /= 2;
		half.cy /= 2;
		Make mh = mk;
		mh.noise_px = mk.noise_px / 2;
		Result r = solve(*make_input(half, guided(), mh));
		INFO(describe(*r));
		CHECK(r->pixel_scale == 1.0);
		CHECK(ref->pixel_scale == 2.0);
		CHECK(r->rms_px == Catch::Approx(ref->rms_px / 2).epsilon(0.02));
		CHECK(r->warn_flags == ref->warn_flags);
		CHECK(r->status == M_MIRROR_POSE_OK);
	}
	SECTION("a spread that too few half-sets support rejects")
	{
		// One or two half solves are no spread: "not measured" must not read as zero.
		for (int halves : {1, 2}) {
			m_mirror_pose_options o = opt;
			o.half_subsets = halves;
			Result r = solve(*in, &o);
			INFO("halves " << halves << ": " << describe(*r));
			CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
			CHECK((r->reject_flags & M_MIRROR_POSE_GATE_SPREAD_TZ) != 0u);
			CHECK((r->reject_flags & M_MIRROR_POSE_GATE_SPREAD_TXY) != 0u);
		}
		// Zero turns the half-sets off: the jackknife alone.
		m_mirror_pose_options o = opt;
		o.half_subsets = 0;
		CHECK(solve(*in, &o)->status == M_MIRROR_POSE_OK);
	}
	SECTION("a large residual rejects")
	{
		Make loud = mk;
		loud.noise_px = 1.6; // RMS about 2.2 px; the line is 0.6 px x 2 at this width
		Result r = solve(*make_input(rig, guided(), loud));
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_RMS) != 0u);
	}
}

TEST_CASE("mirror pose: the subset spread covers the T_z error on weak sets", "[mirror_pose]")
{
	// Weak sets: barely enough tilt, half the markers lost, noise. The residual stays the noise, whatever
	// the solution is worth; the subset spread has to cover the real error.
	const Rig rig;
	int beyond_formal = 0, beyond_spread = 0, n = 0;
	for (unsigned seed = 1; seed <= 12; seed++) {
		Make mk;
		mk.noise_px = 0.45;
		mk.seed = seed;
		mk.keep_prob = 0.55;
		m_mirror_pose_options opt;
		m_mirror_pose_options_init(&opt);
		opt.min_markers = 4;
		Result r = solve(*make_input(rig, guided(10.2, 0.25, 0.36), mk), &opt);
		INFO("seed " << seed << ": " << describe(*r));
		if (!r->solved) {
			continue;
		}
		n++;
		const double tz = fabs(error_of(*r, rig).t_mm[2]) * 1e-3;
		CHECK(r->rms_px == Catch::Approx(0.45 * sqrt(2.0)).epsilon(0.2));
		beyond_formal += tz > 3.0 * r->sigma_t_m[2];
		beyond_spread += tz > 3.0 * r->spread_t_m[2];
		CHECK(r->spread_t_m[2] >= r->sigma_t_m[2] * 0.5);
	}
	std::printf("[mirror_pose] weak sets: %d solved, |dT_z| beyond 3 formal sigma in %d, beyond 3 x spread in %d\n",
	            n, beyond_formal, beyond_spread);
	CHECK(n >= 10);
	CHECK(beyond_spread <= 1);
}

TEST_CASE("mirror pose: views the fit cannot explain", "[mirror_pose]")
{
	const Rig rig;
	Make mk;
	mk.noise_px = 0.15;
	std::vector<Mirror> views = guided();

	SECTION("one bad view is dropped, flagged, and the result holds")
	{
		// A camera that refocused for one far view: its picture is 4 % larger.
		views[12].f_scale = 1.04;
		Result r = solve(*make_input(rig, views, mk));
		INFO(describe(*r));
		CHECK(r->view_state[12] == M_MIRROR_POSE_VIEW_OUTLIER);
		CHECK(r->outlier_count == 1);
		CHECK(r->used_count == 16);
		CHECK(r->status == M_MIRROR_POSE_OK);
		CHECK((r->warn_flags & M_MIRROR_POSE_GATE_OUTLIERS) != 0u);
		const Error e = error_of(*r, rig);
		CHECK(fabs(e.t_mm[2]) < 4.0);
		CHECK(fabs(e.f_rel) < 0.006);
	}
	SECTION("more than a quarter dropped rejects the set")
	{
		for (int j : {2, 6, 9, 12, 15}) {
			views[j].stretch_u = 1.02 + 0.002 * j;
		}
		Result r = solve(*make_input(rig, views, mk));
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
		CHECK(r->outlier_count >= 4);
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_OUTLIERS) != 0u);
	}
}

TEST_CASE("mirror pose: a camera that refocuses between near and far", "[mirror_pose]")
{
	// Every far view 3 % longer in focal length (autofocus). The file says "locked", so only the data
	// can tell: it must not pass as a clean result.
	const Rig rig;
	std::vector<Mirror> views = guided();
	for (Mirror &m : views) {
		if (m.d > 0.3) {
			m.f_scale = 1.03;
		}
	}
	Make mk;
	mk.noise_px = 0.15;
	Result r = solve(*make_input(rig, views, mk));
	INFO(describe(*r));
	CHECK(r->status == M_MIRROR_POSE_REJECTED_QUALITY);
	CHECK((r->reject_flags & M_MIRROR_POSE_GATE_FOCUS) != 0u);
	CHECK(r->focal_far_near_rel == Catch::Approx(0.03).margin(0.006));
	// What the gate protects: the common-f fit put the refocus into T_z.
	CHECK(fabs(error_of(*r, rig).t_mm[2]) > 3.0);

	// The same set without the refocus: the check reads zero and stays quiet.
	Result clean = solve(*make_input(rig, guided(), mk));
	INFO(describe(*clean));
	CHECK(clean->status == M_MIRROR_POSE_OK);
	CHECK(fabs(clean->focal_far_near_rel) < 0.004);
	CHECK(((clean->reject_flags | clean->warn_flags) & M_MIRROR_POSE_GATE_FOCUS) == 0u);

	// One distance only: there is nothing to compare, and the check says so.
	m_mirror_pose_options opt;
	m_mirror_pose_options_init(&opt);
	opt.min_distance_ratio = 1.0;
	Result one = solve(*make_input(rig, guided(11.0, 0.30, 0.30), mk), &opt);
	INFO(describe(*one));
	CHECK(one->solved);
	CHECK(std::isnan(one->focal_far_near_rel));
}


/*
 *
 * The simulator's files and the reader.
 *
 */

TEST_CASE("mirror pose: simulator file, the solver's own model", "[mirror_pose][fixture]")
{
	const std::string text = read_fixture("ideal.json");
	const Truth truth = fixture_truth(text);
	auto obs = parse_fixture(text);
	CHECK(std::string(obs->camera_key) == "sim:mirror-webcam");
	CHECK(std::string(obs->screen) == "SIM-0000-MIRROR");
	CHECK(std::string(obs->mode) == "1280x720");
	CHECK(obs->synthetic);
	CHECK_FALSE(obs->has_crop);
	CHECK(obs->input.view_count == 12);
	CHECK(obs->input.marker_count == 15);
	// "One square should measure ...": 360 px of 2560 on a 0.3016 m panel.
	CHECK(obs->ruler_expected_mm == Catch::Approx(360.0 / 2560.0 * 301.6).margin(1e-6));
	CHECK(obs->ruler_marker_id == 0);

	Result r = solve(obs->input);
	INFO(describe(*r));
	REQUIRE(r->status == M_MIRROR_POSE_OK);
	const Error e = error_of(*r, truth.r, truth.t, truth.f);
	CHECK(fabs(e.t_mm[0]) < 0.01);
	CHECK(fabs(e.t_mm[1]) < 0.01);
	CHECK(fabs(e.t_mm[2]) < 0.05);
	CHECK(e.angle_deg < 0.002);
	CHECK(fabs(e.f_rel) < 5e-5);
	CHECK(r->k[0] == Catch::Approx(0.071).margin(2e-4));
	CHECK(r->rms_px < 1e-3);
	CHECK(r->looks_built_in); // reported only

	// The solver never reads the truth: the same file without it gives the same bytes.
	const size_t at = text.find(",\"truth\":");
	REQUIRE(at != std::string::npos);
	auto blind = parse_fixture(text.substr(0, at) + "}");
	Result rb = solve(blind->input);
	CHECK(std::memcmp(r.get(), rb.get(), sizeof(*r)) == 0);
}

TEST_CASE("mirror pose: simulator files, the richer model", "[mirror_pose][fixture]")
{
	// Thick glass, a Brown-Conrady lens with fx != fy, an off-centre principal point and tangential terms,
	// rolling shutter with tremor, detector misses. The solver's model is poorer on purpose; what it must do
	// is land near the truth and say honestly how sure it is. T_z is the weak value: its own, wider line.
	SECTION("default rig")
	{
		const std::string text = read_fixture("default_seed1.json");
		const Truth truth = fixture_truth(text);
		Result r = solve(parse_fixture(text)->input);
		INFO(describe(*r));
		REQUIRE(r->status == M_MIRROR_POSE_OK);
		const Error e = error_of(*r, truth.r, truth.t, truth.f);
		std::printf("[mirror_pose] default_seed1: dT (%.2f, %.2f, %.2f) mm, angle %.3f deg, f %+.2f %%\n",
		            e.t_mm[0], e.t_mm[1], e.t_mm[2], e.angle_deg, e.f_rel * 100.0);
		CHECK(fabs(e.t_mm[0]) < 2.5);
		CHECK(fabs(e.t_mm[1]) < 2.5);
		CHECK(fabs(e.t_mm[2]) < 8.0);
		CHECK(e.angle_deg < 0.4);
		CHECK(fabs(e.f_rel) < 0.01);
		CHECK(r->freed_focal);
		CHECK(r->freed_k1);
		// The off-centre principal point (3 px) is not a clear gain: it stays at the centre.
		CHECK_FALSE(r->freed_principal);
		CHECK(r->used_count == 12);
		CHECK(r->spread_t_m[2] > 2.0 * r->sigma_t_m[2]); // the formal sigma is optimistic here
	}
	SECTION("more noise, 5 mm glass, a panel reported 1.5 % too large")
	{
		const std::string text = read_fixture("noisy_glass_panel.json");
		const Truth truth = fixture_truth(text);
		auto obs = parse_fixture(text);
		CHECK(obs->width_m / truth.display_w == Catch::Approx(1.015).margin(2e-4));
		Result r = solve(obs->input);
		INFO(describe(*r));
		REQUIRE(r->status == M_MIRROR_POSE_OK);
		// The pose comes out in the REPORTED panel's metres: 1.5 % long.
		const double scaled_t[3] = {truth.t[0] * 1.015, truth.t[1] * 1.015, truth.t[2] * 1.015};
		const Error e = error_of(*r, truth.r, scaled_t, truth.f);
		std::printf(
		    "[mirror_pose] noisy_glass_panel: dT (%.2f, %.2f, %.2f) mm against the scaled truth, angle "
		    "%.3f deg, f %+.2f %%\n",
		    e.t_mm[0], e.t_mm[1], e.t_mm[2], e.angle_deg, e.f_rel * 100.0);
		CHECK(fabs(e.t_mm[0]) < 2.5);
		CHECK(fabs(e.t_mm[1]) < 2.5);
		CHECK(fabs(e.t_mm[2]) < 10.0);
		CHECK(e.angle_deg < 0.5);
		CHECK(fabs(e.f_rel) < 0.012); // the intrinsics do not follow the panel error
		// Against the unscaled truth T_y is off by the panel error: about 1.5 mm at this camera height.
		CHECK(r->t_m[1] - truth.t[1] > 0.0005);
		CHECK(r->refused_count == 1);
	}
	SECTION("a set with too little tilt is refused before any intrinsics are fitted")
	{
		Result r = solve(parse_fixture(read_fixture("low_tilt.json"))->input);
		INFO(describe(*r));
		CHECK(r->status == M_MIRROR_POSE_REJECTED_SET);
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_TILT) != 0u);
		CHECK((r->reject_flags & M_MIRROR_POSE_GATE_VIEWS) != 0u);
		CHECK(r->tilted_views == 0);
		CHECK(r->refused_count >= 10); // most views repeat each other
		CHECK_FALSE(r->solved);
		CHECK(std::string(r->reason).find("tilt the mirror more") != std::string::npos);
	}
}

TEST_CASE("mirror observations: what the reader refuses", "[mirror_pose][fixture]")
{
	const std::string text = read_fixture("ideal.json");
	std::unique_ptr<u_mirror_observations> obs(new u_mirror_observations());
	char why[256];
	auto refused = [&](const std::string &t, const char *expect) {
		why[0] = '\0';
		const bool ok = u_mirror_observations_parse(t.c_str(), obs.get(), why, sizeof(why));
		INFO("expected '" << expect << "', got '" << why << "'");
		CHECK_FALSE(ok);
		CHECK(std::string(why).find(expect) != std::string::npos);
	};
	REQUIRE(u_mirror_observations_parse(text.c_str(), obs.get(), why, sizeof(why)));

	refused("", "not JSON");
	refused("[1, 2]", "not a JSON object");
	CHECK_FALSE(u_mirror_observations_parse(nullptr, obs.get(), why, sizeof(why)));
	CHECK_FALSE(u_mirror_observations_parse(text.c_str(), nullptr, why, sizeof(why)));
	refused(replaced(text, "\"format\":\"displayxr-mirror-observations\"", "\"format\":\"something-else\""),
	        "format");
	refused(replaced(text, "\"version\":1", "\"version\":2"), "version");
	refused(replaced(text, "\"setup\":\"hand-mirror\"", "\"setup\":\"tripod\""), "setup");
	refused(replaced(text, "\"width_m\":0.3016", "\"width_m\":0"), "width_m");
	refused(replaced(text, "\"size_source\":\"reported\"", "\"size_source\":\"guess\""), "size_source");
	refused(replaced(text, "\"focus\":\"locked\"", "\"focus\":\"soft\""), "focus");
	refused(replaced(text, "\"mirror\":\"glass\"", "\"mirror\":\"steel\""), "mirror");
	refused(replaced(text, "\"crop\":null", "\"crop\":[0,0,1280]"), "crop");
	// A pattern marker wound the other way (two corners swapped).
	refused(replaced(text, "[[140.0,140.0],[500.0,140.0],[500.0,500.0],[140.0,500.0]]",
	                 "[[140.0,140.0],[140.0,500.0],[500.0,500.0],[500.0,140.0]]"),
	        "clockwise");
	// A repeated pattern id.
	refused(replaced(text, "{\"id\":1,\"corners_px\":[[620.0", "{\"id\":0,\"corners_px\":[[620.0"), "unique");
	// A view in another stream mode (the first "mode" after "views").
	const size_t views_at = text.find("\"views\":[");
	REQUIRE(views_at != std::string::npos);
	const std::string head = text.substr(0, views_at), tail = text.substr(views_at);
	refused(head + replaced(tail, "\"mode\":\"1280x720\"", "\"mode\":\"640x360\""), "mode");
	// A view naming a marker the pattern does not have.
	refused(head + replaced(tail, "\"markers\":[{\"id\":", "\"markers\":[{\"id\":9"), "unknown or repeated");
	// A corner that is not a number.
	refused(head + replaced(tail, "\"corners_px\":[[", "\"corners_px\":[[null,1],["), "corners_px");

	// Accepted variants: the conditions reach the solver, the crop is kept, unknown keys are ignored.
	auto parsed = parse_fixture(replaced(replaced(replaced(text, "\"mirror\":\"glass\"", "\"mirror\":\"acrylic\""),
	                                              "\"crop\":null", "\"crop\":[8,4,1280,720]"),
	                                     "\"version\":1", "\"version\":1,\"some_future_key\":{\"a\":[1,2,3]}"));
	CHECK(parsed->input.mirror == M_MIRROR_POSE_MIRROR_ACRYLIC);
	CHECK(parsed->has_crop);
	CHECK(parsed->crop[0] == 8);
	CHECK(parsed->crop[3] == 720);
	CHECK(solve(parsed->input)->status == M_MIRROR_POSE_ERROR_CONDITIONS);
	parsed = parse_fixture(replaced(text, "\"focus\":\"locked\"", "\"focus\":\"auto\""));
	CHECK(parsed->input.focus == M_MIRROR_POSE_FOCUS_AUTO);
	parsed = parse_fixture(replaced(text, "\"auto_framing\":\"off\"", "\"auto_framing\":\"on\""));
	CHECK(parsed->input.framing == M_MIRROR_POSE_FRAMING_ON);

	// The ruler check names its marker; the expected size is computed from the file's own panel size.
	parsed = parse_fixture(replaced(text, "\"ruler_check\":null",
	                                "\"ruler_check\":{\"marker_id\":7,\"expected_mm\":1.0,\"measured_mm\":41.9}"));
	CHECK(parsed->ruler_marker_id == 7);
	CHECK(parsed->has_ruler_measured);
	CHECK(parsed->ruler_measured_mm == Catch::Approx(41.9));
	CHECK(parsed->ruler_expected_mm == Catch::Approx(360.0 / 2560.0 * 301.6).margin(1e-6));
	refused(replaced(text, "\"ruler_check\":null",
	                 "\"ruler_check\":{\"marker_id\":99,\"expected_mm\":1.0,\"measured_mm\":null}"),
	        "marker 99");

	// The frames of the spec: display pixel (0, 0) is the top-left corner; metres are centred, +Y up.
	parsed = parse_fixture(text);
	const m_mirror_pose_marker &m0 = parsed->input.pattern[0];
	CHECK(m0.corners_m[0][0] == Catch::Approx((140.0 - 1280.0) * 0.3016 / 2560.0).margin(1e-9));
	CHECK(m0.corners_m[0][1] == Catch::Approx((800.0 - 140.0) * 0.1885 / 1600.0).margin(1e-9));
	CHECK(m0.corners_m[2][1] < m0.corners_m[0][1]); // bottom-right is lower
	CHECK(m0.corners_m[1][0] > m0.corners_m[0][0]); // top-right is to the right
}
