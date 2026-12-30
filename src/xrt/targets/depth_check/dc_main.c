// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  displayxr-depth-check: command line, the picture and stereo paths, output.
 *
 * See dc.h for the conventions and README.md for the report's fields.
 */

#include "dc.h"

#include "conv_policy.h"
#include "util/u_conv_viewsyn.h"
#include "util/u_lift_autoconv.h"
#include "util/u_stereo_auto.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>


/*
 *
 * Geometry and amount.
 *
 */

void
dc_geom_default(struct dc_geom *g)
{
	g->width_m = 0.344; // a 15.6-inch 16:9 panel
	g->height_m = 0.0;  // 0 = from the picture's aspect, else 16:9
	g->viewer_m = (double)U_STEREO_COMFORT_DEFAULT_VIEWER_M;
	g->ipd_m = (double)U_STEREO_COMFORT_EYE_SEPARATION_M;
	g->user_scale = 1.0;
	g->zone = U_STEREO_COMFORT_ZONE_SHIBATA;
	g->zone_custom_diopters = 0.0f;
	g->flat_fraction = 0.05;
}

double
dc_disparity_m(const struct dc_geom *g, double z_front_m)
{
	if (z_front_m >= g->viewer_m) {
		return -INFINITY; // at or behind the eyes
	}
	return -g->ipd_m * z_front_m / (g->viewer_m - z_front_m);
}

double
dc_z_from_disparity_m(const struct dc_geom *g, double p)
{
	if (p >= g->ipd_m) {
		return -INFINITY; // beyond infinity
	}
	return -p * g->viewer_m / (g->ipd_m - p);
}

static double
diopters_of(const struct dc_geom *g, double z_front_m)
{
	if (z_front_m >= g->viewer_m || !isfinite(z_front_m)) {
		return INFINITY;
	}
	return fabs(1.0 / (g->viewer_m - z_front_m) - 1.0 / g->viewer_m);
}

static int
cmp_double(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

static void
amount_from_extremes(
    double z_front, double z_back, double z_front_max, double z_back_max, const struct dc_geom *g, struct dc_amount *o)
{
	// z_front >= 0 (most in front), z_back <= 0 (most behind).
	z_front = z_front > 0.0 ? z_front : 0.0;
	z_back = z_back < 0.0 ? z_back : 0.0;
	z_front_max = z_front_max > 0.0 ? z_front_max : 0.0;
	z_back_max = z_back_max < 0.0 ? z_back_max : 0.0;
	o->front_mm = -dc_disparity_m(g, z_front) * 1e3;
	o->behind_mm = dc_disparity_m(g, z_back) * 1e3;
	o->front_max_mm = -dc_disparity_m(g, z_front_max) * 1e3;
	o->behind_max_mm = dc_disparity_m(g, z_back_max) * 1e3;
	o->front_diopters = diopters_of(g, z_front);
	o->behind_diopters = diopters_of(g, z_back);
	o->front_depth_mm = z_front * 1e3;
	o->behind_depth_mm = -z_back * 1e3;
	o->total_mm = o->front_mm + o->behind_mm;
	o->valid = true;
}

void
dc_comfort_limits_m(const struct dc_geom *g, double *out_front_m, double *out_behind_m)
{
	struct u_stereo_comfort z;
	u_stereo_comfort_compute(g->zone, g->zone_custom_diopters, (float)g->viewer_m, (float)g->user_scale, &z);
	const double v = g->viewer_m, inv = 1.0 / v;
	*out_front_m = v - 1.0 / (inv + (double)z.front_diopters);
	// (Not named "far": the Windows headers define that word.)
	const double inv_behind = inv - (double)z.behind_diopters;
	*out_behind_m = (isinf(z.behind_diopters) || inv_behind <= 0.0) ? INFINITY : 1.0 / inv_behind - v;
}

double
dc_ceiling_k(const struct dc_geom *g, double front_extent_m, double behind_extent_m)
{
	double front, behind;
	dc_comfort_limits_m(g, &front, &behind);
	double k = 1.0;
	if (front_extent_m > 0.0 && front / front_extent_m < k) {
		k = front / front_extent_m;
	}
	if (behind_extent_m > 0.0 && behind / behind_extent_m < k) {
		k = behind / behind_extent_m;
	}
	return k;
}

void
dc_amount_from_z(double *z, size_t n, const struct dc_geom *g, struct dc_amount *out)
{
	memset(out, 0, sizeof(*out));
	if (n == 0) {
		return;
	}
	qsort(z, n, sizeof(double), cmp_double);
	const size_t i01 = (size_t)((double)(n - 1) * 0.01 + 0.5);
	const size_t i99 = (size_t)((double)(n - 1) * 0.99 + 0.5);
	amount_from_extremes(z[i99], z[i01], z[n - 1], z[0], g, out);
	const double z95 = z[(size_t)((double)(n - 1) * 0.95 + 0.5)], z05 = z[(size_t)((double)(n - 1) * 0.05 + 0.5)];
	out->front_extent_m = z95 > 0.0 ? z95 : 0.0;
	out->behind_extent_m = z05 < 0.0 ? -z05 : 0.0;
	size_t a = 0, b = n; // first index with z > 0
	while (a < b) {
		const size_t mid = (a + b) / 2;
		if (z[mid] <= 0.0) {
			a = mid + 1;
		} else {
			b = mid;
		}
	}
	out->share_front = (double)(n - a) / (double)n;
}

void
dc_amount_from_disparity(
    double near_m, double far_m, double share_front, const struct dc_geom *g, struct dc_amount *out)
{
	memset(out, 0, sizeof(*out));
	const double zf = dc_z_from_disparity_m(g, near_m), zb = dc_z_from_disparity_m(g, far_m);
	amount_from_extremes(zf, zb, zf, zb, g, out);
	out->front_extent_m = zf > 0.0 ? zf : 0.0;
	out->behind_extent_m = zb < 0.0 ? -zb : 0.0;
	out->share_front = share_front;
}

void
dc_judge(const struct dc_amount *a, const struct dc_geom *g, struct dc_verdict *v)
{
	memset(v, 0, sizeof(*v));
	if (!a->valid) {
		return;
	}
	struct u_stereo_comfort z;
	u_stereo_comfort_compute(g->zone, g->zone_custom_diopters, (float)g->viewer_m, (float)g->user_scale, &z);
	const double zf = (double)z.front_disparity_m * 1e3;
	const double zb = isinf(z.behind_disparity_m) ? INFINITY : (double)z.behind_disparity_m * 1e3;
	const double flat = g->flat_fraction * (zf + (isinf(zb) ? zf : zb));
	if (a->front_mm > zf * 1.001) {
		v->codes[v->count++] = "front-exceeds-zone";
	}
	if (a->behind_mm > zb * 1.001) {
		v->codes[v->count++] = "behind-exceeds-zone";
	}
	if (a->behind_max_mm >= g->ipd_m * 1e3) {
		v->codes[v->count++] = "diverges";
	}
	if (a->total_mm < flat) {
		if (g->metric_amount) {
			v->info = "low-depth-distant-scene";
		} else {
			v->codes[v->count++] = "flat";
		}
	} else {
		if (a->front_mm > a->behind_mm) {
			v->codes[v->count++] = "front-heavy";
		}
		if (a->share_front < 0.02) {
			v->codes[v->count++] = "nothing-in-front";
		}
	}
}


/*
 *
 * Output.
 *
 */

static void
json_string(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s != 0; s++) {
		if (*s == '"' || *s == '\\') {
			fputc('\\', f);
			fputc(*s, f);
		} else if ((unsigned char)*s < 0x20) {
			fprintf(f, "\\u%04x", (unsigned)*s);
		} else {
			fputc(*s, f);
		}
	}
	fputc('"', f);
}

static void
out_close_group(struct dc_out *o)
{
	if (o->in_group) {
		fputs(o->json ? "}" : "\n", o->f);
		o->in_group = false;
	}
}

void
dc_out_begin(struct dc_out *o, const struct dc_geom *g)
{
	struct u_stereo_comfort z;
	u_stereo_comfort_compute(g->zone, g->zone_custom_diopters, (float)g->viewer_m, (float)g->user_scale, &z);
	const char *zn = z.zone == U_STEREO_COMFORT_ZONE_PERCIVAL
	                     ? "percival"
	                     : (z.zone == U_STEREO_COMFORT_ZONE_CUSTOM ? "custom" : "shibata");
	o->first_result = true;
	o->warned = 0;
	if (o->json) {
		fprintf(o->f,
		        "{\"tool\":\"displayxr-depth-check\",\"version\":%d,"
		        "\"screen\":{\"width_mm\":%.1f,\"height_mm\":%.1f,\"distance_m\":%.3f,\"ipd_mm\":%.1f},"
		        "\"zone\":{\"name\":\"%s\",\"user_scale\":%.2f,\"front_mm\":%.2f,\"front_diopters\":%.3f,",
		        DC_VERSION, g->width_m * 1e3, g->height_m * 1e3, g->viewer_m, g->ipd_m * 1e3, zn,
		        (double)z.user_scale, (double)z.front_disparity_m * 1e3, (double)z.front_diopters);
		if (isinf(z.behind_disparity_m)) {
			fputs("\"behind_mm\":null,\"behind_diopters\":null},\"results\":[", o->f);
		} else {
			fprintf(o->f, "\"behind_mm\":%.2f,\"behind_diopters\":%.3f},\"results\":[",
			        (double)z.behind_disparity_m * 1e3, (double)z.behind_diopters);
		}
	} else {
		fprintf(
		    o->f,
		    "screen %.0f x %.0f mm at %.2f m, eyes %.0f mm | zone %s x%.2f: front %.1f mm (%.2f D), behind ",
		    g->width_m * 1e3, g->height_m * 1e3, g->viewer_m, g->ipd_m * 1e3, zn, (double)z.user_scale,
		    (double)z.front_disparity_m * 1e3, (double)z.front_diopters);
		if (isinf(z.behind_disparity_m)) {
			fputs("unlimited\n", o->f);
		} else {
			fprintf(o->f, "%.1f mm (%.2f D)\n", (double)z.behind_disparity_m * 1e3,
			        (double)z.behind_diopters);
		}
	}
}

void
dc_out_end(struct dc_out *o)
{
	if (o->json) {
		fprintf(o->f, "],\"warned\":%u}\n", o->warned);
	}
}

void
dc_out_result(struct dc_out *o, const char *kind, const char *name)
{
	if (o->json) {
		fputs(o->first_result ? "{\"kind\":" : ",{\"kind\":", o->f);
		json_string(o->f, kind);
		fputs(",\"name\":", o->f);
		json_string(o->f, name);
	} else {
		fprintf(o->f, "%s %s\n", kind, name);
	}
	o->first_result = false;
	o->first_group = true;
	o->in_group = false;
}

void
dc_out_result_end(struct dc_out *o)
{
	out_close_group(o);
	if (o->json) {
		fputs("}", o->f);
	}
}

void
dc_out_group(struct dc_out *o, const char *name)
{
	out_close_group(o);
	if (o->json) {
		fputs(",", o->f);
		json_string(o->f, name);
		fputs(":{", o->f);
	} else {
		fprintf(o->f, "  %s:", name);
	}
	o->in_group = true;
	o->first_key = true;
}

static void
out_key(struct dc_out *o, const char *key)
{
	if (o->json) {
		if (!o->first_key) {
			fputs(",", o->f);
		}
		json_string(o->f, key);
		fputs(":", o->f);
	} else {
		fprintf(o->f, " %s=", key);
	}
	o->first_key = false;
}

void
dc_out_num(struct dc_out *o, const char *key, double v, int decimals)
{
	out_key(o, key);
	if (!isfinite(v)) {
		fputs(o->json ? "null" : (isnan(v) ? "n/a" : (v > 0 ? "inf" : "-inf")), o->f);
	} else {
		fprintf(o->f, "%.*f", decimals, v);
	}
}

void
dc_out_int(struct dc_out *o, const char *key, long v)
{
	out_key(o, key);
	fprintf(o->f, "%ld", v);
}

void
dc_out_str(struct dc_out *o, const char *key, const char *v)
{
	out_key(o, key);
	if (o->json) {
		json_string(o->f, v);
	} else {
		fputs(v, o->f);
	}
}

void
dc_out_amount(struct dc_out *o, const char *group, const struct dc_amount *a, const struct dc_geom *g)
{
	if (!a->valid) {
		return;
	}
	dc_out_group(o, group);
	dc_out_num(o, "front_mm", a->front_mm, 2);
	dc_out_num(o, "behind_mm", a->behind_mm, 2);
	dc_out_num(o, "total_mm", a->total_mm, 2);
	dc_out_num(o, "total_pct_width", a->total_mm / (g->width_m * 1e3) * 100.0, 2);
	dc_out_num(o, "front_diopters", a->front_diopters, 3);
	dc_out_num(o, "behind_diopters", a->behind_diopters, 3);
	dc_out_num(o, "front_depth_mm", a->front_depth_mm, 1);
	dc_out_num(o, "behind_depth_mm", a->behind_depth_mm, 1);
	dc_out_num(o, "front_max_mm", a->front_max_mm, 2);
	dc_out_num(o, "behind_max_mm", a->behind_max_mm, 2);
	dc_out_num(o, "share_front", a->share_front, 3);
	dc_out_num(o, "ceiling_k", dc_ceiling_k(g, a->front_extent_m, a->behind_extent_m), 3);

	struct dc_verdict v;
	dc_judge(a, g, &v);
	char codes[256] = "";
	for (uint32_t i = 0; i < v.count; i++) {
		if (i > 0) {
			strncat(codes, ",", sizeof(codes) - strlen(codes) - 1);
		}
		strncat(codes, v.codes[i], sizeof(codes) - strlen(codes) - 1);
	}
	char name[64];
	snprintf(name, sizeof(name), "%s_verdict", group);
	dc_out_group(o, name);
	dc_out_str(o, "result", v.count == 0 ? "pass" : "warn");
	if (v.count > 0) {
		dc_out_str(o, "codes", codes);
		o->warned++;
	}
	if (v.info != NULL) {
		dc_out_str(o, "info", v.info);
	}
}


/*
 *
 * Depth maps.
 *
 */

void
dc_depth_opts_default(struct dc_depth_opts *o)
{
	o->kind = XRT_CONV_DEPTH_UNKNOWN;
	o->scale = 1.0f;
	o->offset = 0.0f;
	o->amount = "runtime";
	o->strength = 1.0;
	o->glass_h = -1.0;
}

static bool
kind_is_inverse(uint32_t kind)
{
	return kind == XRT_CONV_DEPTH_METRIC_INVERSE || kind == XRT_CONV_DEPTH_AFFINE_INVERSE ||
	       kind == XRT_CONV_DEPTH_AFFINE_DISPARITY || kind == XRT_CONV_DEPTH_STEREO_DISPARITY_PX;
}

static const char *
kind_name(uint32_t kind)
{
	switch (kind) {
	case XRT_CONV_DEPTH_METRIC: return "metric";
	case XRT_CONV_DEPTH_METRIC_INVERSE: return "metric-inverse";
	case XRT_CONV_DEPTH_AFFINE_INVERSE: return "inverse";
	case XRT_CONV_DEPTH_AFFINE_DISPARITY: return "disparity";
	case XRT_CONV_DEPTH_AFFINE: return "depth";
	default: return "unknown";
	}
}

//! The reference's decode (u_lift_autoconv.c decode_inverse): sample -> inverse depth.
static bool
decode_nearness(float sample, bool inverse, float scale, float offset, double *out)
{
	if (!isfinite(sample)) {
		return false;
	}
	const float d = scale * sample + offset;
	if (!isfinite(d)) {
		return false;
	}
	if (inverse) {
		if (d < 0.0f) {
			return false;
		}
		*out = (double)d;
		return true;
	}
	if (!(d > 0.0f)) {
		return false;
	}
	*out = 1.0 / (double)d;
	return isfinite(*out);
}

bool
dc_depth_report(struct dc_out *o,
                const char *name,
                const struct dc_image *img,
                const struct dc_geom *g_in,
                const struct dc_depth_opts *opts,
                char *err,
                size_t err_len)
{
	struct dc_geom g = *g_in;
	if (!(g.height_m > 0.0)) {
		g.height_m = g.width_m * (double)img->h / (double)img->w;
	}
	const bool inverse = kind_is_inverse(opts->kind);
	const float scale = opts->scale != 0.0f ? opts->scale : 1.0f;
	const size_t count = (size_t)img->w * img->h;

	// 1. The reference estimate.
	struct u_lift_autoconv_grid *grid = (struct u_lift_autoconv_grid *)malloc(sizeof(*grid));
	double *z = (double *)malloc(count * sizeof(double));
	if (grid == NULL || z == NULL) {
		free(grid);
		free(z);
		snprintf(err, err_len, "%s: out of memory", name);
		return false;
	}
	struct u_lift_autoconv_params ap;
	u_lift_autoconv_params_default(&ap);
	struct u_lift_autoconv_estimate e;
	memset(&e, 0, sizeof(e));
	const bool grid_ok = u_lift_autoconv_grid_from_samples(img->v, img->w, img->h, img->w, inverse, scale,
	                                                       opts->offset, U_LIFT_AUTOCONV_GRID_MAX_W, grid);
	if (grid_ok) {
		u_lift_autoconv_find_subject(grid, NULL, &ap, &e);
	}
	free(grid);

	// 2. The frame's nearness range, as the reference takes it (min..max).
	double qmin = INFINITY, qmax = -INFINITY;
	size_t valid = 0;
	for (size_t i = 0; i < count; i++) {
		double q;
		if (decode_nearness(img->v[i], inverse, scale, opts->offset, &q)) {
			qmin = fmin(qmin, q);
			qmax = fmax(qmax, q);
			valid++;
		}
	}
	const double qrange = qmax - qmin;

	dc_out_result(o, "depth", name);
	dc_out_group(o, "input");
	dc_out_int(o, "width", (long)img->w);
	dc_out_int(o, "height", (long)img->h);
	dc_out_str(o, "kind", kind_name(opts->kind));
	dc_out_num(o, "valid_share", count > 0 ? (double)valid / (double)count : 0.0, 3);
	if (opts->kind == XRT_CONV_DEPTH_METRIC || opts->kind == XRT_CONV_DEPTH_METRIC_INVERSE) {
		dc_out_num(o, "nearest_m", qmax > 0.0 ? 1.0 / qmax : INFINITY, 3);
		dc_out_num(o, "farthest_m", qmin > 0.0 ? 1.0 / qmin : INFINITY, 3);
		dc_out_num(o, "range_diopters", qrange, 3);
	}

	dc_out_group(o, "rule");
	dc_out_str(o, "valid", e.valid ? "yes" : "no");
	dc_out_num(o, "glass_h", e.valid ? (double)e.mode_h : NAN, 4);
	dc_out_num(o, "percentile_h", e.valid ? (double)e.pct_h : NAN, 4);
	dc_out_num(o, "cluster_h", e.valid ? (double)e.peak_h : NAN, 4);
	dc_out_num(o, "convergence", e.valid ? (double)e.convergence : NAN, 4);
	dc_out_num(o, "confidence", e.valid ? (double)e.confidence : NAN, 3);

	double h = opts->glass_h >= 0.0 ? opts->glass_h : (e.valid ? (double)e.mode_h : NAN);
	const char *amount = opts->amount != NULL ? opts->amount : "runtime";
	if (valid == 0 || !(qrange > 0.0) || strcmp(amount, "none") == 0 ||
	    (!isfinite(h) && strncmp(amount, "relief:", 7) != 0)) {
		if (!e.valid && strcmp(amount, "none") != 0) {
			dc_out_group(o, "note");
			dc_out_str(o, "amount", "skipped: no depth range or no confident screen plane");
		}
		dc_out_result_end(o);
		free(z);
		return true;
	}

	// 3. The amount model: every valid sample's position in front of the glass.
	size_t n = 0;
	double thickness = 0.0, ra = 0.0, rb = 0.0, fixed_budget = 0.0;
	if (sscanf(amount, "thickness:%lf", &thickness) == 1 && thickness > 0.0) {
		for (size_t i = 0; i < count; i++) {
			double q;
			if (decode_nearness(img->v[i], inverse, scale, opts->offset, &q)) {
				z[n++] = ((q - qmin) / qrange - h) * thickness * opts->strength;
			}
		}
		dc_out_group(o, "glass");
		dc_out_str(o, "model", "thickness");
		dc_out_num(o, "thickness_mm", thickness * opts->strength * 1e3, 1);
		dc_out_num(o, "h", h, 4);
	} else if (sscanf(amount, "relief:%lf,%lf", &ra, &rb) == 2 && ra != 0.0) {
		for (size_t i = 0; i < count; i++) {
			double q;
			if (decode_nearness(img->v[i], inverse, scale, opts->offset, &q)) {
				z[n++] = ra * q + rb;
			}
		}
		h = (-rb / ra - qmin) / qrange;
		dc_out_group(o, "glass");
		dc_out_str(o, "model", "relief");
		dc_out_num(o, "relief_scale", ra, 5);
		dc_out_num(o, "relief_offset", rb, 5);
		dc_out_num(o, "h", h, 4);
		dc_out_num(o, "h_minus_rule", e.valid ? h - (double)e.mode_h : NAN, 4);
	} else if (strcmp(amount, "runtime") == 0 ||
	           (sscanf(amount, "budget:%lf", &fixed_budget) == 1 && fixed_budget > 0.0)) {
		// The runtime's own route: conv_policy (range, convergence, budget) into the
		// reference view synthesis.
		struct xrt_conv_depth_info di;
		memset(&di, 0, sizeof(di));
		di.kind = opts->kind;
		di.value_scale = scale;
		di.value_shift = opts->offset;
		di.invalid_sample = NAN;
		float near_v = 0.0f, far_v = 0.0f, decoded = 0.0f;
		if (!conv_policy_depth_stats(&di, img->v, img->w, img->h, img->w) ||
		    !conv_policy_depth_range(&di, &near_v, &far_v) ||
		    !conv_policy_convergence_to_decoded((float)(1.0 - h), &di, &decoded)) {
			snprintf(err, err_len, "%s: the conversion policy finds no depth range", name);
			dc_out_result_end(o);
			free(z);
			return false;
		}
		struct conv_policy_budget_in bi;
		memset(&bi, 0, sizeof(bi));
		bi.depth_kind = opts->kind;
		bi.last = &di;
		bi.strength = (float)opts->strength;
		bi.rear_cap_m = -1.0f;
		bi.viewer_distance_m = (float)g.viewer_m;
		bi.display_width_m = (float)g.width_m;
		bi.ipd_m = (float)g.ipd_m;
		struct conv_policy_budget_out bo;
		conv_policy_budget(&bi, &bo);
		if (fixed_budget > 0.0) {
			bo.budget = (float)(fixed_budget * opts->strength);
			bo.source = 0;
		}

		struct u_conv_viewsyn_params vp;
		u_conv_viewsyn_params_defaults(&vp);
		vp.view_count = 2;
		vp.viewpoints_m[0][0] = (float)(-0.5 * g.ipd_m);
		vp.viewpoints_m[1][0] = (float)(0.5 * g.ipd_m);
		vp.viewpoints_m[0][2] = vp.viewpoints_m[1][2] = (float)g.viewer_m;
		vp.rect_width_m = (float)g.width_m;
		vp.rect_height_m = (float)g.height_m;
		vp.depth = di;
		vp.range_near = near_v;
		vp.range_far = far_v;
		vp.convergence = decoded;
		vp.budget = bo.budget;
		vp.rear_cap_m = bo.rear_cap_m;
		struct u_conv_viewsyn_frame vf;
		if (!u_conv_viewsyn_resolve(&vp, &vf)) {
			snprintf(err, err_len, "%s: the view synthesis rejects this geometry", name);
			dc_out_result_end(o);
			free(z);
			return false;
		}
		size_t clamped = 0;
		for (size_t i = 0; i < count; i++) {
			double q;
			if (!decode_nearness(img->v[i], inverse, scale, opts->offset, &q)) {
				continue;
			}
			double u = u_conv_viewsyn_normalise(&vp.depth, vf.near_lo, vf.near_hi, (double)img->v[i]);
			if (u < 0.0 || u > 1.0) {
				clamped++;
				u = u < 0.0 ? 0.0 : 1.0;
			}
			double par = vf.views[0].q_scale * (u - vf.conv_n);
			if (par < 0.0) {
				par *= vf.rear_k;
			}
			z[n++] = par * vf.cam.z / (1.0 + par) * (double)vp.rect_height_m;
		}
		// Where the plane landed, in the rule's own normalisation (min..max nearness).
		const double n_glass = vf.near_lo + vf.conv_n * (vf.near_hi - vf.near_lo);
		const bool same_units = opts->kind != XRT_CONV_DEPTH_AFFINE && opts->kind != XRT_CONV_DEPTH_UNKNOWN;
		const double h_delivered = same_units ? (n_glass - qmin) / qrange : NAN;
		dc_out_group(o, "glass");
		dc_out_str(o, "model", fixed_budget > 0.0 ? "budget" : "runtime");
		dc_out_num(o, "budget_pct_width", (double)bo.budget * 100.0, 3);
		dc_out_str(o, "budget_source",
		           bo.source == CONV_BUDGET_SRC_METRIC_RANGE ? "metric-range"
		                                                     : (bo.source == 0 ? "fixed" : "default"));
		dc_out_num(o, "h", same_units ? h_delivered : h, 4);
		dc_out_num(o, "h_minus_rule", e.valid ? h_delivered - (double)e.mode_h : NAN, 4);
		dc_out_num(o, "clamped_share", n > 0 ? (double)clamped / (double)n : 0.0, 3);
		h = same_units ? h_delivered : h;
	} else {
		snprintf(err, err_len,
		         "unknown --amount '%s' (runtime, budget:<f>, thickness:<m>, relief:<a>,<b>, none)", amount);
		dc_out_result_end(o);
		free(z);
		return false;
	}
	if (opts->kind == XRT_CONV_DEPTH_METRIC || opts->kind == XRT_CONV_DEPTH_METRIC_INVERSE) {
		const double qg = qmin + h * qrange;
		dc_out_num(o, "depth_m", qg > 0.0 ? 1.0 / qg : INFINITY, 3);
	}

	struct dc_amount a;
	dc_amount_from_z(z, n, &g, &a);
	// A metric model keeps real proportions: near scenes get more depth than
	// distant ones, and nothing renormalises a picture to a fixed amount.
	struct dc_geom gj = g;
	gj.metric_amount = opts->kind == XRT_CONV_DEPTH_METRIC || opts->kind == XRT_CONV_DEPTH_METRIC_INVERSE;
	dc_out_amount(o, "amount", &a, &gj);
	dc_out_result_end(o);
	free(z);
	return true;
}


/*
 *
 * Stereo pairs.
 *
 */

static float *
luma_of(const struct dc_image *img)
{
	float *l = (float *)malloc((size_t)img->w * img->h * sizeof(float));
	for (size_t i = 0; l != NULL && i < (size_t)img->w * img->h; i++) {
		l[i] = u_stereo_auto_luma(img->v[i * 3], img->v[i * 3 + 1], img->v[i * 3 + 2]);
	}
	return l;
}

static bool
stereo_report(struct dc_out *o,
              const char *name,
              const float *luma_l,
              const float *luma_r,
              uint32_t stride_l,
              uint32_t stride_r,
              uint32_t x0_l,
              uint32_t x0_r,
              uint32_t eye_w,
              uint32_t eye_h,
              const struct dc_geom *g_in)
{
	struct dc_geom g = *g_in;
	if (!(g.height_m > 0.0)) {
		g.height_m = g.width_m * (double)eye_h / (double)eye_w;
	}
	float *gl = (float *)malloc(U_STEREO_AUTO_CELLS * sizeof(float));
	float *gr = (float *)malloc(U_STEREO_AUTO_CELLS * sizeof(float));
	struct u_stereo_disparity_estimate *est = (struct u_stereo_disparity_estimate *)calloc(1, sizeof(*est));
	if (gl == NULL || gr == NULL || est == NULL) {
		free(gl);
		free(gr);
		free(est);
		return false;
	}
	u_stereo_auto_grid_from_luma(luma_l, stride_l, eye_h, x0_l, eye_w, gl);
	u_stereo_auto_grid_from_luma(luma_r, stride_r, eye_h, x0_r, eye_w, gr);
	struct u_stereo_flat_params fp;
	u_stereo_flat_params_default(&fp);
	struct u_stereo_flat_measurement fm;
	u_stereo_flat_measure(gl, gr, &fp, &fm);
	const bool ok = u_stereo_auto_estimate(gl, gr, fp.max_shift_frac, est);

	dc_out_result(o, "stereo", name);
	dc_out_group(o, "input");
	dc_out_int(o, "eye_width", (long)eye_w);
	dc_out_int(o, "eye_height", (long)eye_h);
	dc_out_str(o, "flat_picture", fm.flat ? "yes" : "no");
	dc_out_group(o, "rule");
	dc_out_str(o, "valid", ok && est->valid ? "yes" : "no");
	if (ok && est->valid) {
		// Fractions of the eye width, positive = behind the glass.
		dc_out_num(o, "screen_pct_width", (double)est->screen * 100.0, 3);
		dc_out_num(o, "near_pct_width", (double)est->near_d * 100.0, 3);
		dc_out_num(o, "far_pct_width", (double)est->far_d * 100.0, 3);
		dc_out_int(o, "blocks", (long)est->blocks);
		struct u_legacy_stereo_auto cfg = U_LEGACY_STEREO_AUTO_DEFAULT;
		cfg.auto_convergence = true;
		dc_out_num(o, "runtime_shift_pct_width", (double)u_stereo_auto_target_shift(est, &cfg) * 100.0, 3);

		uint32_t blocks = 0, front_as_is = 0, front_ruled = 0;
		for (uint32_t i = 0; i < U_STEREO_AUTO_BLOCKS; i++) {
			if (isfinite(est->block_d[i])) {
				blocks++;
				front_as_is += est->block_d[i] < 0.0f ? 1u : 0u;
				front_ruled += est->block_d[i] < est->screen ? 1u : 0u;
			}
		}
		const double inv = blocks > 0 ? 1.0 / (double)blocks : 0.0;
		struct dc_amount a;
		dc_amount_from_disparity((double)est->near_d * g.width_m, (double)est->far_d * g.width_m,
		                         (double)front_as_is * inv, &g, &a);
		dc_out_amount(o, "as_authored", &a, &g);
		dc_amount_from_disparity((double)(est->near_d - est->screen) * g.width_m,
		                         (double)(est->far_d - est->screen) * g.width_m, (double)front_ruled * inv, &g,
		                         &a);
		dc_out_amount(o, "with_rule", &a, &g);
	}
	dc_out_result_end(o);
	free(gl);
	free(gr);
	free(est);
	return true;
}


/*
 *
 * Command line.
 *
 */

static void
usage(FILE *f)
{
	fputs(
	    "displayxr-depth-check: what lands on the glass, and how much depth there is around it.\n"
	    "The checker for docs/guides/depth-and-convergence.md.\n\n"
	    "  displayxr-depth-check depth  <map>...  --kind <kind> [--amount <model>]\n"
	    "  displayxr-depth-check stereo <left> <right> | stereo --sbs <picture>...\n"
	    "  displayxr-depth-check mesh   <file.glb|file.obj|shape:<spec>>... [--turn <steps>]\n"
	    "  displayxr-depth-check vectors [--check <file>]\n\n"
	    "Screen (all modes):\n"
	    "  --width-mm <w>     width of the picture or tile on the glass (344)\n"
	    "  --height-mm <h>    its height (from the picture; 16:9 for a mesh)\n"
	    "  --distance-m <v>   viewing distance (0.6)\n"
	    "  --ipd-mm <e>       eye separation (63)\n"
	    "  --zone <z>         shibata (default), percival, or diopters\n"
	    "  --user-scale <s>   the user's depth preference, 0..1 (1)\n"
	    "  --json             JSON instead of text\n"
	    "  --strict           exit 2 when any result has a warning\n\n"
	    "depth:  maps are .pfm, .npy (float) or 8 / 16-bit images (scaled to 0..1)\n"
	    "  --kind <k>         metric (metres), metric-inverse (1/m), inverse or disparity\n"
	    "                     (larger = nearer, unknown scale and shift), depth (larger = farther)\n"
	    "  --scale <s> --offset <o>   value = s * sample + o\n"
	    "  --amount <m>       runtime (default: the runtime's own policy and view synthesis),\n"
	    "                     budget:<fraction of width>, thickness:<metres> (a relief of this\n"
	    "                     thickness around the rule's plane), relief:<a>,<b> (z in front of\n"
	    "                     the glass = a / depth + b, metres), none\n"
	    "  --strength <s>     the app's or user's strength (1)\n"
	    "  --glass-h <h>      put this normalised nearness on the glass instead of the rule's\n\n"
	    "mesh:   y up, +z toward the viewer; .glb (static, uncompressed) or .obj\n"
	    "  --turn <steps>     also sweep the object through 360 degrees\n"
	    "  --yaw <deg>        its turn at load (0)\n"
	    "  --margin <m>       fit margin (0.8)\n"
	    "  --mm-per-unit <s>  this scale instead of the fit to the tile\n",
	    f);
}

static bool
parse_kind(const char *s, uint32_t *out)
{
	if (strcmp(s, "metric") == 0) {
		*out = XRT_CONV_DEPTH_METRIC;
	} else if (strcmp(s, "metric-inverse") == 0) {
		*out = XRT_CONV_DEPTH_METRIC_INVERSE;
	} else if (strcmp(s, "inverse") == 0) {
		*out = XRT_CONV_DEPTH_AFFINE_INVERSE;
	} else if (strcmp(s, "disparity") == 0) {
		*out = XRT_CONV_DEPTH_AFFINE_DISPARITY;
	} else if (strcmp(s, "depth") == 0) {
		*out = XRT_CONV_DEPTH_AFFINE;
	} else {
		return false;
	}
	return true;
}

int
main(int argc, char **argv)
{
	if (argc < 2 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 64 : 0;
	}
	const char *mode = argv[1];
	struct dc_geom g;
	dc_geom_default(&g);
	struct dc_depth_opts dopts;
	dc_depth_opts_default(&dopts);
	struct dc_mesh_opts mopts;
	dc_mesh_opts_default(&mopts);
	struct dc_out out;
	memset(&out, 0, sizeof(out));
	out.f = stdout;
	bool strict = false, sbs = false, kind_set = false;
	const char *check = NULL;
	const char *files[256];
	int nfiles = 0;

	for (int i = 2; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEED_VALUE()                                                                                                   \
	if (v == NULL) {                                                                                               \
		fprintf(stderr, "error: %s needs a value\n", a);                                                       \
		return 64;                                                                                             \
	}                                                                                                              \
	i++
		if (strcmp(a, "--json") == 0) {
			out.json = true;
		} else if (strcmp(a, "--strict") == 0) {
			strict = true;
		} else if (strcmp(a, "--sbs") == 0) {
			sbs = true;
		} else if (strcmp(a, "--width-mm") == 0) {
			NEED_VALUE();
			g.width_m = atof(v) * 1e-3;
		} else if (strcmp(a, "--height-mm") == 0) {
			NEED_VALUE();
			g.height_m = atof(v) * 1e-3;
		} else if (strcmp(a, "--distance-m") == 0) {
			NEED_VALUE();
			g.viewer_m = atof(v);
		} else if (strcmp(a, "--ipd-mm") == 0) {
			NEED_VALUE();
			g.ipd_m = atof(v) * 1e-3;
		} else if (strcmp(a, "--user-scale") == 0) {
			NEED_VALUE();
			g.user_scale = atof(v);
		} else if (strcmp(a, "--zone") == 0) {
			NEED_VALUE();
			if (!u_stereo_comfort_parse_zone(v, &g.zone, &g.zone_custom_diopters)) {
				fprintf(stderr, "error: --zone is shibata, percival or a number of diopters\n");
				return 64;
			}
		} else if (strcmp(a, "--kind") == 0) {
			NEED_VALUE();
			if (!parse_kind(v, &dopts.kind)) {
				fprintf(stderr,
				        "error: --kind is metric, metric-inverse, inverse, disparity or depth\n");
				return 64;
			}
			kind_set = true;
		} else if (strcmp(a, "--scale") == 0) {
			NEED_VALUE();
			dopts.scale = (float)atof(v);
		} else if (strcmp(a, "--offset") == 0) {
			NEED_VALUE();
			dopts.offset = (float)atof(v);
		} else if (strcmp(a, "--amount") == 0) {
			NEED_VALUE();
			dopts.amount = v;
		} else if (strcmp(a, "--strength") == 0) {
			NEED_VALUE();
			dopts.strength = atof(v);
		} else if (strcmp(a, "--glass-h") == 0) {
			NEED_VALUE();
			dopts.glass_h = atof(v);
		} else if (strcmp(a, "--turn") == 0) {
			NEED_VALUE();
			mopts.turn = (uint32_t)atoi(v);
		} else if (strcmp(a, "--yaw") == 0) {
			NEED_VALUE();
			mopts.yaw_deg = atof(v);
		} else if (strcmp(a, "--margin") == 0) {
			NEED_VALUE();
			mopts.margin = atof(v);
		} else if (strcmp(a, "--mm-per-unit") == 0) {
			NEED_VALUE();
			mopts.mm_per_unit = atof(v);
		} else if (strcmp(a, "--check") == 0) {
			NEED_VALUE();
			check = v;
		} else if (a[0] == '-' && a[1] == '-') {
			fprintf(stderr, "error: unknown option %s\n", a);
			return 64;
		} else if (nfiles < 256) {
			files[nfiles++] = a;
		}
#undef NEED_VALUE
	}
	if (!(g.width_m > 0.0) || !(g.viewer_m > 0.0) || !(g.ipd_m > 0.0)) {
		fprintf(stderr, "error: the screen width, the distance and the eye separation must be positive\n");
		return 64;
	}

	if (strcmp(mode, "vectors") == 0) {
		if (check != NULL) {
			const int failed = dc_vectors_check(check);
			fprintf(stderr, "%s: %s\n", check,
			        failed == 0 ? "all vectors match the reference" : "MISMATCH");
			return failed == 0 ? 0 : 1;
		}
		return dc_vectors_emit(stdout) ? 0 : 1;
	}

	char err[512] = "";
	int rc = 0;
	if (strcmp(mode, "depth") == 0) {
		if (nfiles == 0 || !kind_set) {
			fprintf(stderr,
			        "error: depth needs at least one map and --kind (a wrong kind gives a wrong answer)\n");
			return 64;
		}
		dc_out_begin(&out, &g);
		for (int i = 0; i < nfiles; i++) {
			struct dc_image img;
			if (!dc_load_depth(files[i], &img, err, sizeof(err)) ||
			    !dc_depth_report(&out, files[i], &img, &g, &dopts, err, sizeof(err))) {
				fprintf(stderr, "error: %s\n", err);
				rc = 1;
			}
			free(img.v);
		}
		dc_out_end(&out);
	} else if (strcmp(mode, "stereo") == 0) {
		if (nfiles == 0 || (!sbs && nfiles != 2)) {
			fprintf(stderr, "error: stereo needs <left> <right>, or --sbs with side-by-side pictures\n");
			return 64;
		}
		dc_out_begin(&out, &g);
		for (int i = 0; i < nfiles; i += sbs ? 1 : 2) {
			struct dc_image l, r;
			memset(&r, 0, sizeof(r));
			if (!dc_load_color(files[i], &l, err, sizeof(err)) ||
			    (!sbs && !dc_load_color(files[i + 1], &r, err, sizeof(err)))) {
				fprintf(stderr, "error: %s\n", err);
				free(l.v);
				rc = 1;
				continue;
			}
			float *ll = luma_of(&l);
			float *lr = sbs ? NULL : luma_of(&r);
			if (ll == NULL || (!sbs && lr == NULL)) {
				rc = 1;
			} else if (sbs) {
				stereo_report(&out, files[i], ll, ll, l.w, l.w, 0, l.w / 2, l.w / 2, l.h, &g);
			} else if (l.w != r.w || l.h != r.h) {
				fprintf(stderr, "error: %s and %s differ in size\n", files[i], files[i + 1]);
				rc = 1;
			} else {
				stereo_report(&out, files[i], ll, lr, l.w, r.w, 0, 0, l.w, l.h, &g);
			}
			free(ll);
			free(lr);
			free(l.v);
			free(r.v);
		}
		dc_out_end(&out);
	} else if (strcmp(mode, "mesh") == 0) {
		if (nfiles == 0) {
			fprintf(stderr, "error: mesh needs a .glb, an .obj or shape:<spec>\n");
			return 64;
		}
		if (!(g.height_m > 0.0)) {
			g.height_m = g.width_m * 9.0 / 16.0;
		}
		dc_out_begin(&out, &g);
		for (int i = 0; i < nfiles; i++) {
			struct dc_mesh m;
			const bool ok = strncmp(files[i], "shape:", 6) == 0
			                    ? dc_mesh_shape(files[i] + 6, &m, err, sizeof(err))
			                    : dc_mesh_load(files[i], &m, err, sizeof(err));
			if (!ok || !dc_mesh_report(&out, files[i], &m, &g, &mopts)) {
				fprintf(stderr, "error: %s: %s\n", files[i], ok ? "no surface with area" : err);
				rc = 1;
			}
			dc_mesh_free(&m);
		}
		dc_out_end(&out);
	} else {
		usage(stderr);
		return 64;
	}
	if (rc == 0 && strict && out.warned > 0) {
		rc = 2;
	}
	return rc;
}
