// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  displayxr-depth-check: shared test vectors.
 *
 * `vectors` writes small inputs with the answers of the reference code, as
 * JSON. A port of the picture rule, the object rule or the comfort zone (in
 * another language or another repository) reads the file, runs its own code on
 * the inputs and compares within the file's tolerances. `vectors --check`
 * recomputes a file with this build: the committed file fails that check as
 * soon as the reference changes, which is the moment the ports must follow.
 */

#include "dc.h"

#include <cjson/cJSON.h>
#include "util/u_lift_autoconv.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VEC_W 48u
#define VEC_H 27u
#define TOL_H 0.005
#define TOL_SHARE 0.02
#define TOL_MM 0.05

struct picture_case
{
	const char *name;
	const char *what;
	bool metric; //!< metres (linear) instead of nearness 0..1
	int id;
};

static const struct picture_case k_pictures[] = {
    {"portrait", "a subject in the centre, a far wall behind, a nearer table edge below", false, 0},
    {"landscape", "a ground plane rising to a far horizon and sky, a tree at mid distance", false, 1},
    {"bare-ramp", "the same ground and sky with nothing on it: no confident plane, the stream holds", false, 7},
    {"two-planes", "a near plane on the left third, a far plane elsewhere", false, 2},
    {"far-wall-small-detail", "a far wall with one small near detail", false, 3},
    {"low-subject", "a near subject in the bottom rows, mid-depth above", false, 4},
    {"flat", "one depth everywhere: no screen plane", false, 5},
    {"metric-room", "a room in metres: subject at 1.2 m, wall at 4 m, floor from 0.8 m", true, 6},
};

static const char *const k_shapes[] = {"sphere",   "cube", "slab", "ellipsoid:0.5,0.5,1.5", "ellipsoid:1.5,0.5,0.5",
                                       "box:1,1,3"};
static const double k_shape_yaws[] = {0.0, 45.0};
static const double k_distances[] = {0.4, 0.6, 1.0};

struct ceiling_case
{
	const char *name;
	double distance_m, user_scale, front_m, behind_m;
};

// Extents are what a converter measures in a shot, from the glass.
static const struct ceiling_case k_ceiling[] = {
    {"relative relief 8 cm, laptop: inside, unchanged", 0.6, 1.0, 0.032, 0.048},
    {"relative relief 8 cm, phone: front at the limit", 0.3, 1.0, 0.040, 0.040},
    {"relative relief 8 cm, phone, glass far back: front exceeds", 0.3, 1.0, 0.064, 0.016},
    {"metric room at the 30 cm cap: front binds", 0.6, 1.0, 0.200, 0.100},
    {"metric room, deep behind: behind binds", 0.6, 1.0, 0.050, 0.500},
    {"distant metric scene: little depth, never stretched up", 0.6, 1.0, 0.004, 0.008},
    {"nothing in front", 0.6, 1.0, 0.000, 0.300},
    {"user prefers half depth", 0.6, 0.5, 0.100, 0.100},
    {"wall display", 1.0, 1.0, 0.300, 0.600},
};
static const double k_points_mm[] = {-300.0, -50.0, 20.0, 150.0};

static double
jitter(uint32_t *s)
{
	*s = *s * 1664525u + 1013904223u;
	return ((double)(*s >> 8) / 16777216.0 - 0.5) * 0.02;
}

//! One sample of a picture case, already rounded as it is written.
static float
picture_sample(int id, uint32_t x, uint32_t y, uint32_t *seed)
{
	const double u = ((double)x + 0.5) / VEC_W, v = ((double)y + 0.5) / VEC_H;
	const double n = jitter(seed);
	double q;
	switch (id) {
	case 0: {
		const double dx = (u - 0.5) / 0.22, dy = (v - 0.55) / 0.38;
		q = dx * dx + dy * dy < 1.0 ? 0.6 + 0.12 * (1.0 - dx * dx) : 0.15;
		if (v > 0.85) {
			q = 0.7 + (v - 0.85) / 0.15 * 0.3; // a table edge nearer than the subject
		}
		break;
	}
	case 1:
		q = v > 0.45 ? 0.05 + 0.95 * (v - 0.45) / 0.55 : 0.02;
		if (u > 0.3 && u < 0.6 && v > 0.3 && v < 0.7) {
			q = 0.4; // a tree at mid distance
		}
		break;
	case 7: q = v > 0.45 ? 0.05 + 0.95 * (v - 0.45) / 0.55 : 0.02; break;
	case 2: q = u < 0.33 ? 0.9 : 0.3; break;
	case 3: q = (u > 0.46 && u < 0.54 && v > 0.44 && v < 0.56) ? 0.95 : 0.05; break;
	case 4: q = v > 0.75 ? 0.9 : 0.45; break;
	case 5: return 0.5f;
	default: {
		const double dx = (u - 0.5) / 0.2, dy = (v - 0.5) / 0.4;
		double d = dx * dx + dy * dy < 1.0 ? 1.2 : 4.0;
		if (v > 0.8) {
			d = 0.8 + (1.0 - v) / 0.2 * 1.6;
		}
		return (float)(round((d + n) * 1000.0) / 1000.0);
	}
	}
	q = q + n;
	q = q < 0.0 ? 0.0 : (q > 1.0 ? 1.0 : q);
	return (float)(round(q * 10000.0) / 10000.0);
}

static void
picture_estimate(const float *samples, uint32_t w, uint32_t h, bool metric, struct u_lift_autoconv_estimate *e)
{
	memset(e, 0, sizeof(*e));
	struct u_lift_autoconv_grid *grid = (struct u_lift_autoconv_grid *)malloc(sizeof(*grid));
	if (grid == NULL) {
		return;
	}
	struct u_lift_autoconv_params p;
	u_lift_autoconv_params_default(&p);
	if (u_lift_autoconv_grid_from_samples(samples, w, h, w, !metric, 1.0f, 0.0f, U_LIFT_AUTOCONV_GRID_MAX_W,
	                                      grid)) {
		u_lift_autoconv_find_subject(grid, NULL, &p, e);
	}
	free(grid);
}

static bool
shape_eval(const char *shape, double yaw, struct dc_mesh_eval out[2])
{
	struct dc_geom g;
	dc_geom_default(&g);
	g.height_m = g.width_m * 9.0 / 16.0;
	struct dc_mesh_opts o;
	dc_mesh_opts_default(&o);
	o.yaw_deg = yaw;
	struct dc_mesh m;
	char err[128];
	if (!dc_mesh_shape(shape, &m, err, sizeof(err))) {
		return false;
	}
	struct dc_mesh_frame *f = dc_mesh_frame_create(&m, &g, &o);
	if (f != NULL) {
		dc_mesh_frame_eval(f, DC_MESH_RULE_THIRD, yaw, &out[0]);
		dc_mesh_frame_eval(f, DC_MESH_RULE_AREA_LIVE, yaw, &out[1]);
	}
	dc_mesh_frame_destroy(f);
	dc_mesh_free(&m);
	return f != NULL;
}

static const double k_parity_yaws[] = {0.0, 45.0, 90.0, 180.0, 270.0};
#define TOL_GLASS 1e-6

//! The sampled rule's glass on the parity mesh, as a depth from its origin.
static bool
parity_glass(double yaw, double *out)
{
	struct dc_geom g;
	dc_geom_default(&g);
	g.height_m = g.width_m * 9.0 / 16.0;
	struct dc_mesh_opts o;
	dc_mesh_opts_default(&o);
	struct dc_mesh m;
	char err[128];
	if (!dc_mesh_shape("parity", &m, err, sizeof(err))) {
		return false;
	}
	struct dc_mesh_frame *f = dc_mesh_frame_create(&m, &g, &o);
	if (f != NULL) {
		*out = dc_mesh_frame_glass_from_origin(f, yaw);
	}
	dc_mesh_frame_destroy(f);
	dc_mesh_free(&m);
	return f != NULL;
}

bool
dc_vectors_emit(FILE *f)
{
	fprintf(f,
	        "{\n\"format\": \"displayxr-depth-vectors\",\n\"version\": %d,\n"
	        "\"guide\": \"docs/guides/depth-and-convergence.md\",\n"
	        "\"reference\": \"u_lift_autoconv.c, u_stereo_comfort.c (src/xrt/auxiliary/util), dc_mesh.c "
	        "(src/xrt/targets/depth_check)\",\n"
	        "\"regenerate\": \"displayxr-depth-check vectors > tests/vectors/depth_vectors.json\",\n"
	        "\"tolerance\": {\"h\": %.3f, \"share\": %.2f, \"mm\": %.2f},\n",
	        DC_VERSION, TOL_H, TOL_SHARE, TOL_MM);

	// Picture rule (guide section 4).
	fputs("\"picture_rule\": [\n", f);
	const size_t np = sizeof(k_pictures) / sizeof(k_pictures[0]);
	float *s = (float *)malloc(VEC_W * VEC_H * sizeof(float));
	if (s == NULL) {
		return false;
	}
	for (size_t c = 0; c < np; c++) {
		const struct picture_case *pc = &k_pictures[c];
		uint32_t seed = 12345u + (uint32_t)pc->id;
		for (uint32_t y = 0; y < VEC_H; y++) {
			for (uint32_t x = 0; x < VEC_W; x++) {
				s[y * VEC_W + x] = picture_sample(pc->id, x, y, &seed);
			}
		}
		struct u_lift_autoconv_estimate e;
		picture_estimate(s, VEC_W, VEC_H, pc->metric, &e);
		fprintf(f, "{\"name\": \"%s\", \"what\": \"%s\", \"width\": %u, \"height\": %u, \"kind\": \"%s\",\n",
		        pc->name, pc->what, VEC_W, VEC_H, pc->metric ? "metric" : "inverse");
		if (e.valid) {
			fprintf(f,
			        " \"expect\": {\"valid\": true, \"glass_h\": %.4f, \"percentile_h\": %.4f, "
			        "\"cluster_h\": %.4f},\n",
			        (double)e.mode_h, (double)e.pct_h, (double)e.peak_h);
		} else {
			fputs(" \"expect\": {\"valid\": false},\n", f);
		}
		fputs(" \"samples\": [", f);
		for (uint32_t i = 0; i < VEC_W * VEC_H; i++) {
			fprintf(f, pc->metric ? "%s%.3f" : "%s%.4f", i == 0 ? "" : ",", (double)s[i]);
		}
		fprintf(f, "]}%s\n", c + 1 < np ? "," : "");
	}
	free(s);

	// Object rule (guide section 2), on shapes a port can build itself.
	fputs("],\n\"object_rule\": [\n", f);
	const size_t ns = sizeof(k_shapes) / sizeof(k_shapes[0]);
	const size_t ny = sizeof(k_shape_yaws) / sizeof(k_shape_yaws[0]);
	for (size_t c = 0; c < ns; c++) {
		for (size_t y = 0; y < ny; y++) {
			struct dc_mesh_eval ev[2];
			if (!shape_eval(k_shapes[c], k_shape_yaws[y], ev)) {
				return false;
			}
			fprintf(f,
			        "{\"shape\": \"%s\", \"yaw_deg\": %.0f, \"expect\": {"
			        "\"third_of_range\": {\"range_share_front\": %.3f, \"area_share_front\": %.3f}, "
			        "\"area_percentile\": {\"range_share_front\": %.3f, \"area_share_front\": %.3f}}}%s\n",
			        k_shapes[c], k_shape_yaws[y], ev[0].range_share, ev[0].area_share, ev[1].range_share,
			        ev[1].area_share, (c + 1 < ns || y + 1 < ny) ? "," : "");
		}
	}

	// The rule as renderers compute it: the first 2048 samples in draw order.
	// The mesh and these values are also pinned in displayxr-common and the web
	// SDK, so a port that passes here draws the same points in the same order.
	fputs(
	    "],\n\"sampled_object_rule\": {\n"
	    "\"mesh\": \"grid of 17 x 17 points P(i,j) = (i/16 - 0.5, j/16 - 0.5, ((7i + 3j) mod 11)/32), "
	    "index i*17 + j; for each cell a = i*17 + j, b = a + 1, c = a + 17, d = c + 1: triangles "
	    "(a, c, b) and (b, c, d), i outer and j inner; then the triangles (0,0,0) (0.0078125,0,0) "
	    "(0,0,-3) and (0.25,0.25,0.25) (0.25,0.25,0.25) (0.5,0.5,0.5), the last with no area\",\n"
	    "\"rule\": \"first 2048 area-weighted samples in draw order; depth toward the viewer from "
	    "the origin after turning the mesh by yaw about the vertical axis = -sin(yaw) x + cos(yaw) z; "
	    "glass = p95 - (p95 - p05) / 3\",\n"
	    "\"tolerance\": 1e-6,\n\"cases\": [\n",
	    f);
	const size_t npy = sizeof(k_parity_yaws) / sizeof(k_parity_yaws[0]);
	for (size_t y = 0; y < npy; y++) {
		double glass = 0.0;
		if (!parity_glass(k_parity_yaws[y], &glass)) {
			return false;
		}
		fprintf(f, "{\"yaw_deg\": %.0f, \"glass_depth\": %.9f}%s\n", k_parity_yaws[y], glass,
		        y + 1 < npy ? "," : "");
	}
	fputs("]},\n\"comfort_zone\": [\n", f);
	const size_t nd = sizeof(k_distances) / sizeof(k_distances[0]);
	for (size_t i = 0; i < nd; i++) {
		struct u_stereo_comfort z;
		u_stereo_comfort_compute(U_STEREO_COMFORT_ZONE_SHIBATA, 0.0f, (float)k_distances[i], 1.0f, &z);
		fprintf(f,
		        "{\"zone\": \"shibata\", \"distance_m\": %.1f, \"front_diopters\": %.4f, \"behind_diopters\": "
		        "%.4f, "
		        "\"front_mm\": %.2f, \"behind_mm\": %.2f}%s\n",
		        k_distances[i], (double)z.front_diopters, (double)z.behind_diopters,
		        (double)z.front_disparity_m * 1e3, (double)z.behind_disparity_m * 1e3, i + 1 < nd ? "," : "");
	}
	// The comfort ceiling for converted depth (guide section 5): the zone as
	// distances from the glass, and the factor that fits a measured extent.
	fputs(
	    "],\n\"comfort_ceiling\": {\n"
	    "\"rule\": \"front_limit_m = V - 1/(1/V + front_diopters), behind_limit_m = 1/(1/V - "
	    "behind_diopters) - V, the zone scaled by user_scale; k = min(1, front_limit_m/front_extent_m, "
	    "behind_limit_m/behind_extent_m), an extent of 0 is ignored; extents are the 5th and 95th "
	    "percentile of the content from the glass; scale depth by k about the glass; k is never above "
	    "1\",\n\"tolerance\": {\"m\": 0.0005, \"k\": 0.002},\n\"cases\": [\n",
	    f);
	const size_t nc = sizeof(k_ceiling) / sizeof(k_ceiling[0]);
	for (size_t i = 0; i < nc; i++) {
		const struct ceiling_case *cc = &k_ceiling[i];
		struct dc_geom cg;
		dc_geom_default(&cg);
		cg.viewer_m = cc->distance_m;
		cg.user_scale = cc->user_scale;
		double lf, lb;
		dc_comfort_limits_m(&cg, &lf, &lb);
		fprintf(f,
		        "{\"name\": \"%s\", \"distance_m\": %.1f, \"user_scale\": %.1f, \"front_extent_m\": %.3f, "
		        "\"behind_extent_m\": %.3f, \"expect\": {\"front_limit_m\": %.4f, \"behind_limit_m\": %.4f, "
		        "\"k\": %.4f}}%s\n",
		        cc->name, cc->distance_m, cc->user_scale, cc->front_m, cc->behind_m, lf, lb,
		        dc_ceiling_k(&cg, cc->front_m, cc->behind_m), i + 1 < nc ? "," : "");
	}
	fputs("]},\n\"disparity\": [\n", f);
	const size_t npt = sizeof(k_points_mm) / sizeof(k_points_mm[0]);
	struct dc_geom g;
	dc_geom_default(&g);
	for (size_t i = 0; i < nd; i++) {
		for (size_t k = 0; k < npt; k++) {
			g.viewer_m = k_distances[i];
			fprintf(f,
			        "{\"distance_m\": %.1f, \"ipd_mm\": %.0f, \"z_front_mm\": %.0f, \"disparity_mm\": "
			        "%.3f}%s\n",
			        k_distances[i], g.ipd_m * 1e3, k_points_mm[k],
			        dc_disparity_m(&g, k_points_mm[k] * 1e-3) * 1e3,
			        (i + 1 < nd || k + 1 < npt) ? "," : "");
		}
	}
	fputs("]\n}\n", f);
	return true;
}

static double
num(const cJSON *o, const char *key)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	return cJSON_IsNumber(v) ? v->valuedouble : NAN;
}

static int
expect_near(const char *where, const char *key, double got, double want, double tol)
{
	if (isfinite(got) && isfinite(want) && fabs(got - want) <= tol) {
		return 0;
	}
	fprintf(stderr, "MISMATCH %s %s: file %.4f, reference %.4f (tolerance %.4f)\n", where, key, want, got, tol);
	return 1;
}

int
dc_vectors_check(const char *path)
{
	size_t n = 0;
	uint8_t *d = dc_read_file(path, &n);
	if (d == NULL) {
		fprintf(stderr, "%s: cannot read\n", path);
		return 1;
	}
	cJSON *root = cJSON_ParseWithLength((const char *)d, n);
	free(d);
	if (root == NULL) {
		fprintf(stderr, "%s: not JSON\n", path);
		return 1;
	}
	const cJSON *tol = cJSON_GetObjectItemCaseSensitive(root, "tolerance");
	const double tol_h = num(tol, "h"), tol_share = num(tol, "share"), tol_mm = num(tol, "mm");
	int failed = 0, checked = 0;
	if (!(tol_h > 0.0) || !(tol_share > 0.0) || !(tol_mm > 0.0)) {
		fprintf(stderr, "%s: no tolerance block\n", path);
		failed++;
	}

	const cJSON *c;
	cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(root, "picture_rule"))
	{
		const cJSON *jn = cJSON_GetObjectItemCaseSensitive(c, "name");
		const char *name = cJSON_IsString(jn) ? jn->valuestring : "?";
		const cJSON *jk = cJSON_GetObjectItemCaseSensitive(c, "kind");
		const bool metric = cJSON_IsString(jk) && strcmp(jk->valuestring, "metric") == 0;
		const uint32_t w = (uint32_t)num(c, "width"), h = (uint32_t)num(c, "height");
		const cJSON *js = cJSON_GetObjectItemCaseSensitive(c, "samples");
		const cJSON *ex = cJSON_GetObjectItemCaseSensitive(c, "expect");
		if (w == 0 || h == 0 || !cJSON_IsArray(js) || (uint32_t)cJSON_GetArraySize(js) != w * h) {
			fprintf(stderr, "MISMATCH %s: bad sample array\n", name);
			failed++;
			continue;
		}
		float *s = (float *)malloc((size_t)w * h * sizeof(float));
		uint32_t i = 0;
		const cJSON *v;
		cJSON_ArrayForEach(v, js)
		{
			s[i++] = (float)v->valuedouble;
		}
		struct u_lift_autoconv_estimate e;
		picture_estimate(s, w, h, metric, &e);
		free(s);
		const bool want_valid = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ex, "valid"));
		if (want_valid != e.valid) {
			fprintf(stderr, "MISMATCH %s valid: file %d, reference %d\n", name, want_valid, e.valid);
			failed++;
		} else if (e.valid) {
			failed += expect_near(name, "glass_h", (double)e.mode_h, num(ex, "glass_h"), tol_h);
			failed += expect_near(name, "percentile_h", (double)e.pct_h, num(ex, "percentile_h"), tol_h);
			failed += expect_near(name, "cluster_h", (double)e.peak_h, num(ex, "cluster_h"), tol_h);
		}
		checked++;
	}

	cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(root, "object_rule"))
	{
		const cJSON *jsh = cJSON_GetObjectItemCaseSensitive(c, "shape");
		const char *shape = cJSON_IsString(jsh) ? jsh->valuestring : "?";
		struct dc_mesh_eval ev[2];
		if (!shape_eval(shape, num(c, "yaw_deg"), ev)) {
			fprintf(stderr, "MISMATCH %s: unknown shape\n", shape);
			failed++;
			continue;
		}
		const cJSON *ex = cJSON_GetObjectItemCaseSensitive(c, "expect");
		const char *const keys[2] = {"third_of_range", "area_percentile"};
		for (int r = 0; r < 2; r++) {
			const cJSON *jr = cJSON_GetObjectItemCaseSensitive(ex, keys[r]);
			failed += expect_near(shape, "range_share_front", ev[r].range_share,
			                      num(jr, "range_share_front"), tol_share);
			failed += expect_near(shape, "area_share_front", ev[r].area_share, num(jr, "area_share_front"),
			                      tol_share);
		}
		checked++;
	}

	cJSON_ArrayForEach(
	    c, cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "sampled_object_rule"), "cases"))
	{
		double glass = 0.0;
		if (!parity_glass(num(c, "yaw_deg"), &glass)) {
			failed++;
			continue;
		}
		failed += expect_near("sampled_object_rule", "glass_depth", glass, num(c, "glass_depth"), TOL_GLASS);
		checked++;
	}

	cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(root, "comfort_zone"))
	{
		struct u_stereo_comfort z;
		u_stereo_comfort_compute(U_STEREO_COMFORT_ZONE_SHIBATA, 0.0f, (float)num(c, "distance_m"), 1.0f, &z);
		failed += expect_near("comfort_zone", "front_mm", (double)z.front_disparity_m * 1e3, num(c, "front_mm"),
		                      tol_mm);
		failed += expect_near("comfort_zone", "behind_mm", (double)z.behind_disparity_m * 1e3,
		                      num(c, "behind_mm"), tol_mm);
		checked++;
	}

	cJSON_ArrayForEach(
	    c, cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "comfort_ceiling"), "cases"))
	{
		struct dc_geom cg;
		dc_geom_default(&cg);
		cg.viewer_m = num(c, "distance_m");
		cg.user_scale = num(c, "user_scale");
		double lf, lb;
		dc_comfort_limits_m(&cg, &lf, &lb);
		const cJSON *ex = cJSON_GetObjectItemCaseSensitive(c, "expect");
		failed += expect_near("comfort_ceiling", "front_limit_m", lf, num(ex, "front_limit_m"), 0.0005);
		failed += expect_near("comfort_ceiling", "behind_limit_m", lb, num(ex, "behind_limit_m"), 0.0005);
		failed += expect_near("comfort_ceiling", "k",
		                      dc_ceiling_k(&cg, num(c, "front_extent_m"), num(c, "behind_extent_m")),
		                      num(ex, "k"), 0.002);
		checked++;
	}

	cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(root, "disparity"))
	{
		struct dc_geom g;
		dc_geom_default(&g);
		g.viewer_m = num(c, "distance_m");
		g.ipd_m = num(c, "ipd_mm") * 1e-3;
		failed +=
		    expect_near("disparity", "disparity_mm", dc_disparity_m(&g, num(c, "z_front_mm") * 1e-3) * 1e3,
		                num(c, "disparity_mm"), tol_mm);
		checked++;
	}
	cJSON_Delete(root);
	if (checked < 10) {
		fprintf(stderr, "%s: only %d vectors found\n", path, checked);
		failed++;
	}
	return failed;
}
