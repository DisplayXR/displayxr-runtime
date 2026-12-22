// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Reader and writer for the mirror pattern calibration's observation file.
 * @ingroup aux_util
 */

#include "util/u_mirror_observations.h"

#include "math/m_mirror_marker.h"

#include <cjson/cJSON.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
refuse(char *why, size_t why_size, const char *fmt, ...)
{
	if (why != NULL && why_size > 0) {
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(why, why_size, fmt, ap);
		va_end(ap);
	}
	return false;
}

static const cJSON *
get(const cJSON *obj, const char *name)
{
	return cJSON_GetObjectItemCaseSensitive(obj, name);
}

static bool
is_int(const cJSON *v)
{
	return cJSON_IsNumber(v) && isfinite(v->valuedouble) && v->valuedouble == floor(v->valuedouble) &&
	       fabs(v->valuedouble) < 2.0e9;
}

static bool
is_num(const cJSON *v)
{
	return cJSON_IsNumber(v) && isfinite(v->valuedouble);
}

static bool
copy_str(const cJSON *v, char *out, size_t out_size)
{
	if (!cJSON_IsString(v) || v->valuestring == NULL || strlen(v->valuestring) >= out_size) {
		return false;
	}
	snprintf(out, out_size, "%s", v->valuestring);
	return true;
}

//! Index of @p s in the NULL-terminated @p list, or -1.
static int
one_of(const cJSON *v, const char *const *list)
{
	if (!cJSON_IsString(v) || v->valuestring == NULL) {
		return -1;
	}
	for (int i = 0; list[i] != NULL; i++) {
		if (strcmp(v->valuestring, list[i]) == 0) {
			return i;
		}
	}
	return -1;
}

static bool
corners(const cJSON *arr, double out[4][2])
{
	if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) != 4) {
		return false;
	}
	for (int k = 0; k < 4; k++) {
		const cJSON *p = cJSON_GetArrayItem(arr, k);
		if (!cJSON_IsArray(p) || cJSON_GetArraySize(p) != 2) {
			return false;
		}
		for (int a = 0; a < 2; a++) {
			const cJSON *c = cJSON_GetArrayItem(p, a);
			if (!is_num(c)) {
				return false;
			}
			out[k][a] = c->valuedouble;
		}
	}
	return true;
}

static bool
parse(const cJSON *root, struct u_mirror_observations *out, char *why, size_t n)
{
	if (!cJSON_IsObject(root)) {
		return refuse(why, n, "not a JSON object");
	}
	const cJSON *fmt = get(root, "format");
	if (!cJSON_IsString(fmt) || strcmp(fmt->valuestring, U_MIRROR_OBSERVATIONS_FORMAT) != 0) {
		return refuse(why, n, "format must be '%s'", U_MIRROR_OBSERVATIONS_FORMAT);
	}
	const cJSON *ver = get(root, "version");
	if (!is_int(ver) || ver->valuedouble != U_MIRROR_OBSERVATIONS_VERSION) {
		return refuse(why, n, "unknown version (this reader knows version %d)", U_MIRROR_OBSERVATIONS_VERSION);
	}
	if (!copy_str(get(root, "camera_key"), out->camera_key, sizeof(out->camera_key)) ||
	    !copy_str(get(root, "screen"), out->screen, sizeof(out->screen))) {
		return refuse(why, n, "camera_key and screen must be strings");
	}
	static const char *const setups[] = {"hand-mirror", "wall-mirror", NULL};
	if (one_of(get(root, "setup"), setups) < 0) {
		return refuse(why, n, "setup must be hand-mirror or wall-mirror");
	}
	(void)copy_str(get(root, "setup"), out->setup, sizeof(out->setup));
	out->synthetic = cJSON_IsTrue(get(root, "synthetic"));

	// display
	const cJSON *d = get(root, "display");
	if (!cJSON_IsObject(d)) {
		return refuse(why, n, "missing 'display'");
	}
	const cJSON *pw = get(d, "pixel_width"), *ph = get(d, "pixel_height");
	const cJSON *wm = get(d, "width_m"), *hm = get(d, "height_m");
	if (!is_int(pw) || !is_int(ph) || pw->valuedouble <= 0 || ph->valuedouble <= 0) {
		return refuse(why, n, "display.pixel_width and pixel_height must be positive integers");
	}
	if (!is_num(wm) || !is_num(hm) || wm->valuedouble <= 0 || hm->valuedouble <= 0) {
		return refuse(why, n, "display.width_m and height_m must be positive numbers");
	}
	static const char *const sources[] = {"reported", "ruler", NULL};
	if (one_of(get(d, "size_source"), sources) < 0) {
		return refuse(why, n, "display.size_source must be reported or ruler");
	}
	(void)copy_str(get(d, "size_source"), out->size_source, sizeof(out->size_source));
	out->pixel_width = (int)pw->valuedouble;
	out->pixel_height = (int)ph->valuedouble;
	out->width_m = wm->valuedouble;
	out->height_m = hm->valuedouble;

	// stream
	const cJSON *st = get(root, "stream");
	if (!cJSON_IsObject(st)) {
		return refuse(why, n, "missing 'stream'");
	}
	const cJSON *sw = get(st, "width"), *sh = get(st, "height");
	if (!is_int(sw) || !is_int(sh) || sw->valuedouble <= 0 || sh->valuedouble <= 0) {
		return refuse(why, n, "stream.width and height must be positive integers");
	}
	if (!copy_str(get(st, "mode"), out->mode, sizeof(out->mode))) {
		return refuse(why, n, "stream.mode must be a string");
	}
	const cJSON *crop = get(st, "crop");
	if (crop != NULL && !cJSON_IsNull(crop)) {
		if (!cJSON_IsArray(crop) || cJSON_GetArraySize(crop) != 4) {
			return refuse(why, n, "stream.crop must be null or [x, y, w, h] integers");
		}
		for (int k = 0; k < 4; k++) {
			const cJSON *c = cJSON_GetArrayItem(crop, k);
			if (!is_int(c)) {
				return refuse(why, n, "stream.crop must be null or [x, y, w, h] integers");
			}
			out->crop[k] = (int)c->valuedouble;
		}
		out->has_crop = true;
	}
	const cJSON *line = get(st, "line_ns");
	if (line != NULL && !cJSON_IsNull(line) && !is_num(line)) {
		return refuse(why, n, "stream.line_ns must be null or a number");
	}
	static const char *const focus[] = {"locked", "fixed", "auto", "unknown", NULL};
	static const char *const framing[] = {"off", "on", "unknown", NULL};
	static const char *const mirrors[] = {"glass", "acrylic", "unknown", NULL};
	const int fo = one_of(get(st, "focus"), focus);
	const int fr = one_of(get(st, "auto_framing"), framing);
	if (fo < 0) {
		return refuse(why, n, "stream.focus must be locked, fixed, auto or unknown");
	}
	if (fr < 0) {
		return refuse(why, n, "stream.auto_framing must be off, on or unknown");
	}
	out->stream_width = (int)sw->valuedouble;
	out->stream_height = (int)sh->valuedouble;

	// conditions
	const cJSON *co = get(root, "conditions");
	if (!cJSON_IsObject(co)) {
		return refuse(why, n, "missing 'conditions'");
	}
	const int mi = one_of(get(co, "mirror"), mirrors);
	if (mi < 0) {
		return refuse(why, n, "conditions.mirror must be glass, acrylic or unknown");
	}
	const cJSON *rc = get(co, "ruler_check");
	bool ruler_named = false;
	if (rc != NULL && !cJSON_IsNull(rc)) {
		const cJSON *meas = get(rc, "measured_mm");
		if (!cJSON_IsObject(rc) || !is_int(get(rc, "marker_id")) || !is_num(get(rc, "expected_mm"))) {
			return refuse(why, n,
			              "conditions.ruler_check must be null or {marker_id, expected_mm, measured_mm}");
		}
		if (meas != NULL && !cJSON_IsNull(meas) && !is_num(meas)) {
			return refuse(why, n, "conditions.ruler_check.measured_mm must be null or a number");
		}
		out->ruler_marker_id = (int)get(rc, "marker_id")->valuedouble;
		ruler_named = true;
		if (is_num(meas)) {
			out->has_ruler_measured = true;
			out->ruler_measured_mm = meas->valuedouble;
		}
	}

	struct m_mirror_pose_input *in = &out->input;
	in->image_width = out->stream_width;
	in->image_height = out->stream_height;
	in->display_width_m = out->width_m;
	in->display_height_m = out->height_m;
	in->mirror = (enum m_mirror_pose_mirror)mi;
	in->focus = (enum m_mirror_pose_focus)fo;
	in->framing = (enum m_mirror_pose_framing)fr;

	// pattern
	const cJSON *pat = get(root, "pattern");
	if (!cJSON_IsObject(pat)) {
		return refuse(why, n, "missing 'pattern'");
	}
	const cJSON *cells = get(pat, "cells");
	if (!is_int(cells) || cells->valuedouble < 3) {
		return refuse(why, n, "pattern.cells must be an integer >= 3");
	}
	const cJSON *markers = get(pat, "markers");
	if (!cJSON_IsArray(markers) || cJSON_GetArraySize(markers) < 1) {
		return refuse(why, n, "pattern.markers must be a list of markers");
	}
	if (cJSON_GetArraySize(markers) > M_MIRROR_POSE_MAX_MARKERS) {
		return refuse(why, n, "pattern has more than %d markers", M_MIRROR_POSE_MAX_MARKERS);
	}
	const cJSON *m;
	bool ruler_found = false;
	cJSON_ArrayForEach(m, markers)
	{
		const cJSON *id = get(m, "id");
		if (!cJSON_IsObject(m) || !is_int(id)) {
			return refuse(why, n, "pattern marker ids must be unique integers");
		}
		for (int k = 0; k < in->marker_count; k++) {
			if (in->pattern[k].id == (int)id->valuedouble) {
				return refuse(why, n, "pattern marker ids must be unique integers");
			}
		}
		double px[4][2];
		if (!corners(get(m, "corners_px"), px)) {
			return refuse(why, n, "pattern marker %d: corners_px must be four [x, y]",
			              (int)id->valuedouble);
		}
		// Display pixels, y down: top-left, top-right, bottom-right, bottom-left has a positive area.
		if (!(m_mirror_pose_signed_area((const double(*)[2])px) > 0.0)) {
			return refuse(why, n,
			              "pattern marker %d: corners must run TL, TR, BR, BL (clockwise on the screen)",
			              (int)id->valuedouble);
		}
		struct m_mirror_pose_marker *pm = &in->pattern[in->marker_count++];
		pm->id = (int)id->valuedouble;
		for (int k = 0; k < 4; k++) {
			pm->corners_m[k][0] = (px[k][0] - out->pixel_width / 2.0) * out->width_m / out->pixel_width;
			pm->corners_m[k][1] = (out->pixel_height / 2.0 - px[k][1]) * out->height_m / out->pixel_height;
		}
		if (!ruler_found && (!ruler_named || pm->id == out->ruler_marker_id)) {
			// The marker's top edge, as the display size in this file makes it.
			out->ruler_marker_id = pm->id;
			out->ruler_expected_mm = hypot(pm->corners_m[1][0] - pm->corners_m[0][0],
			                               pm->corners_m[1][1] - pm->corners_m[0][1]) *
			                         1000.0;
			ruler_found = true;
		}
	}
	if (!ruler_found) {
		return refuse(why, n, "conditions.ruler_check names marker %d, which the pattern does not have",
		              out->ruler_marker_id);
	}

	// views
	const cJSON *views = get(root, "views");
	if (!cJSON_IsArray(views)) {
		return refuse(why, n, "missing 'views'");
	}
	if (cJSON_GetArraySize(views) > M_MIRROR_POSE_MAX_VIEWS) {
		return refuse(why, n, "more than %d views", M_MIRROR_POSE_MAX_VIEWS);
	}
	const cJSON *v;
	cJSON_ArrayForEach(v, views)
	{
		const cJSON *idx = get(v, "index");
		if (!cJSON_IsObject(v) || !is_int(idx)) {
			return refuse(why, n, "view indices must be unique integers");
		}
		for (int k = 0; k < in->view_count; k++) {
			if (in->views[k].index == (int)idx->valuedouble) {
				return refuse(why, n, "view indices must be unique integers");
			}
		}
		struct m_mirror_pose_view *pv = &in->views[in->view_count++];
		pv->index = (int)idx->valuedouble;
		const cJSON *cap = get(v, "capture_ns");
		if (cap != NULL && !cJSON_IsNull(cap) && !cJSON_IsNumber(cap)) {
			return refuse(why, n, "view %d: capture_ns must be an integer or null", pv->index);
		}
		const cJSON *vm = get(v, "mode");
		if (!cJSON_IsString(vm) || strcmp(vm->valuestring, out->mode) != 0) {
			return refuse(why, n, "view %d: its mode differs from the stream's '%s'", pv->index, out->mode);
		}
		const cJSON *vms = get(v, "markers");
		if (!cJSON_IsArray(vms)) {
			return refuse(why, n, "view %d: missing 'markers'", pv->index);
		}
		const cJSON *mo;
		cJSON_ArrayForEach(mo, vms)
		{
			const cJSON *id = get(mo, "id");
			int at = -1;
			for (int k = 0; is_int(id) && k < in->marker_count; k++) {
				if (in->pattern[k].id == (int)id->valuedouble) {
					at = k;
				}
			}
			for (int k = 0; k < pv->marker_count; k++) {
				if (pv->markers[k].marker == at) {
					at = -1;
				}
			}
			if (at < 0) {
				return refuse(why, n, "view %d: unknown or repeated marker id", pv->index);
			}
			struct m_mirror_pose_marker_obs *o = &pv->markers[pv->marker_count];
			if (!corners(get(mo, "corners_px"), o->corners_px)) {
				return refuse(why, n, "view %d marker %d: corners_px must be four [u, v]", pv->index,
				              in->pattern[at].id);
			}
			o->marker = at;
			pv->marker_count++;
		}
	}
	return true;
}

bool
u_mirror_observations_parse(const char *json_text, struct u_mirror_observations *out, char *why, size_t why_size)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (json_text == NULL) {
		return refuse(why, why_size, "no text");
	}
	cJSON *root = cJSON_Parse(json_text);
	if (root == NULL) {
		return refuse(why, why_size, "not JSON");
	}
	const bool ok = parse(root, out, why, why_size);
	cJSON_Delete(root);
	return ok;
}

/*
 * Writing.
 */

//! Corners in pixels, to a ten-thousandth.
static cJSON *
corners_json(const double c[4][2])
{
	cJSON *a = cJSON_CreateArray();
	for (int k = 0; k < 4; k++) {
		cJSON *p = cJSON_CreateArray();
		cJSON_AddItemToArray(p, cJSON_CreateNumber(round(c[k][0] * 1e4) / 1e4));
		cJSON_AddItemToArray(p, cJSON_CreateNumber(round(c[k][1] * 1e4) / 1e4));
		cJSON_AddItemToArray(a, p);
	}
	return a;
}

static cJSON *
marker_json(int id, const double c[4][2])
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "id", id);
	cJSON_AddItemToObject(o, "corners_px", corners_json(c));
	return o;
}

char *
u_mirror_observations_format(const struct u_mirror_observations *obs,
                             const int64_t *capture_ns,
                             double line_ns,
                             const char *generator)
{
	static const char *const focus[] = {"locked", "fixed", "auto", "unknown"};
	static const char *const framing[] = {"off", "on", "unknown"};
	static const char *const mirrors[] = {"glass", "acrylic", "unknown"};
	const struct m_mirror_pose_input *in = obs != NULL ? &obs->input : NULL;
	if (in == NULL || (unsigned)in->focus > 3 || (unsigned)in->framing > 2 || (unsigned)in->mirror > 2 ||
	    in->marker_count < 1 || in->marker_count > M_MIRROR_POSE_MAX_MARKERS || in->view_count < 0 ||
	    in->view_count > M_MIRROR_POSE_MAX_VIEWS || !(obs->width_m > 0) || !(obs->height_m > 0)) {
		return NULL;
	}
	cJSON *root = cJSON_CreateObject();
	cJSON_AddStringToObject(root, "format", U_MIRROR_OBSERVATIONS_FORMAT);
	cJSON_AddNumberToObject(root, "version", U_MIRROR_OBSERVATIONS_VERSION);
	cJSON_AddBoolToObject(root, "synthetic", obs->synthetic);
	if (generator != NULL) {
		cJSON_AddStringToObject(root, "generator", generator);
	}
	cJSON_AddStringToObject(root, "camera_key", obs->camera_key);
	cJSON_AddStringToObject(root, "screen", obs->screen);
	cJSON_AddStringToObject(root, "setup", obs->setup);

	cJSON *d = cJSON_AddObjectToObject(root, "display");
	cJSON_AddNumberToObject(d, "pixel_width", obs->pixel_width);
	cJSON_AddNumberToObject(d, "pixel_height", obs->pixel_height);
	cJSON_AddNumberToObject(d, "width_m", obs->width_m);
	cJSON_AddNumberToObject(d, "height_m", obs->height_m);
	cJSON_AddStringToObject(d, "size_source", obs->size_source);

	cJSON *st = cJSON_AddObjectToObject(root, "stream");
	cJSON_AddNumberToObject(st, "width", obs->stream_width);
	cJSON_AddNumberToObject(st, "height", obs->stream_height);
	if (obs->has_crop) {
		cJSON_AddItemToObject(st, "crop", cJSON_CreateIntArray(obs->crop, 4));
	} else {
		cJSON_AddNullToObject(st, "crop");
	}
	cJSON_AddStringToObject(st, "mode", obs->mode);
	if (line_ns > 0) {
		cJSON_AddNumberToObject(st, "line_ns", line_ns);
	} else {
		cJSON_AddNullToObject(st, "line_ns");
	}
	cJSON_AddStringToObject(st, "focus", focus[in->focus]);
	cJSON_AddStringToObject(st, "auto_framing", framing[in->framing]);

	// Pattern, back from metres to display pixels.
	cJSON *pat = cJSON_CreateObject();
	cJSON_AddNumberToObject(pat, "cells", M_MIRROR_MARKER_CELLS);
	cJSON *markers = cJSON_AddArrayToObject(pat, "markers");
	double expected_mm = 0.0;
	for (int i = 0; i < in->marker_count; i++) {
		const struct m_mirror_pose_marker *m = &in->pattern[i];
		double px[4][2];
		for (int k = 0; k < 4; k++) {
			px[k][0] = m->corners_m[k][0] * obs->pixel_width / obs->width_m + obs->pixel_width / 2.0;
			px[k][1] = obs->pixel_height / 2.0 - m->corners_m[k][1] * obs->pixel_height / obs->height_m;
		}
		cJSON_AddItemToArray(markers, marker_json(m->id, (const double(*)[2])px));
		if (m->id == obs->ruler_marker_id) {
			expected_mm = 1000.0 * hypot(m->corners_m[1][0] - m->corners_m[0][0],
			                             m->corners_m[1][1] - m->corners_m[0][1]);
		}
	}

	cJSON *co = cJSON_AddObjectToObject(root, "conditions");
	cJSON_AddStringToObject(co, "mirror", mirrors[in->mirror]);
	cJSON *rc = cJSON_AddObjectToObject(co, "ruler_check");
	cJSON_AddNumberToObject(rc, "marker_id", obs->ruler_marker_id);
	cJSON_AddNumberToObject(rc, "expected_mm", round(expected_mm * 100.0) / 100.0);
	if (obs->has_ruler_measured) {
		cJSON_AddNumberToObject(rc, "measured_mm", obs->ruler_measured_mm);
	} else {
		cJSON_AddNullToObject(rc, "measured_mm");
	}
	cJSON_AddItemToObject(root, "pattern", pat);

	cJSON *views = cJSON_AddArrayToObject(root, "views");
	bool ok = true;
	for (int j = 0; j < in->view_count; j++) {
		const struct m_mirror_pose_view *v = &in->views[j];
		cJSON *o = cJSON_CreateObject();
		cJSON_AddItemToArray(views, o);
		cJSON_AddNumberToObject(o, "index", v->index);
		if (capture_ns != NULL) {
			cJSON_AddNumberToObject(o, "capture_ns", (double)capture_ns[j]);
		} else {
			cJSON_AddNullToObject(o, "capture_ns");
		}
		cJSON_AddStringToObject(o, "mode", obs->mode);
		cJSON *ms = cJSON_AddArrayToObject(o, "markers");
		for (int i = 0; i < v->marker_count && i < M_MIRROR_POSE_MAX_MARKERS; i++) {
			const int at = v->markers[i].marker;
			if (at < 0 || at >= in->marker_count) {
				ok = false;
				break;
			}
			cJSON_AddItemToArray(
			    ms, marker_json(in->pattern[at].id, (const double(*)[2])v->markers[i].corners_px));
		}
	}
	char *text = ok ? cJSON_PrintUnformatted(root) : NULL;
	cJSON_Delete(root);

	// Never hand out a file the reader would refuse.
	struct u_mirror_observations *back = text != NULL ? calloc(1, sizeof(*back)) : NULL;
	char why[128];
	if (back == NULL || !u_mirror_observations_parse(text, back, why, sizeof(why))) {
		cJSON_free(text);
		text = NULL;
	}
	free(back);
	if (text == NULL) {
		return NULL;
	}
	// The caller frees it with free(), whatever allocator cJSON uses.
	const size_t size = strlen(text) + 1;
	char *out = malloc(size);
	if (out != NULL) {
		memcpy(out, text, size);
	}
	cJSON_free(text);
	return out;
}
