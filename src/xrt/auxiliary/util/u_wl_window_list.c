// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The desktop shell's window list for several windows of one app: the
 *         parser and the lookup (pure; see the header).
 * @ingroup aux_util
 */

#include "util/u_wl_window_list.h"
#include "util/u_wayland_layout.h"
#include "util/u_json.h"

#include <math.h>
#include <string.h>

/*!
 * One `visible` rect, stage -> device px relative to the monitor, rounded
 * outwards. false = not four numbers, or empty.
 */
static bool
convert_rect(const cJSON *r, double mon_x, double mon_y, double scale, struct u_wl_window_rect *out)
{
	if (!cJSON_IsArray(r) || cJSON_GetArraySize(r) != 4) {
		return false;
	}
	double v[4];
	for (int i = 0; i < 4; i++) {
		const cJSON *item = cJSON_GetArrayItem(r, i);
		if (!cJSON_IsNumber(item)) {
			return false;
		}
		v[i] = item->valuedouble;
	}
	if (!(v[2] > 0.0) || !(v[3] > 0.0)) {
		return false;
	}
	const double x0 = floor((v[0] - mon_x) * scale);
	const double y0 = floor((v[1] - mon_y) * scale);
	const double x1 = ceil((v[0] + v[2] - mon_x) * scale);
	const double y1 = ceil((v[1] + v[3] - mon_y) * scale);
	// Bounded so the casts below are defined whatever the payload says.
	const double lim = 1e9;
	if (!(x0 > -lim && y0 > -lim && x1 < lim && y1 < lim) || x1 <= x0 || y1 <= y0) {
		return false;
	}
	out->x = (int32_t)x0;
	out->y = (int32_t)y0;
	out->w = (int32_t)(x1 - x0);
	out->h = (int32_t)(y1 - y0);
	return true;
}

bool
u_wl_window_list_parse(const char *json, struct u_wl_window_list *out)
{
	if (out == NULL) {
		return false;
	}
	out->count = 0;
	if (json == NULL) {
		return false;
	}
	cJSON *root = cJSON_Parse(json);
	if (root == NULL) {
		return false;
	}
	// Additive within version 1; a newer schema changed a meaning and is not read.
	int version = 0;
	if (!u_json_get_int(u_json_get(root, "version"), &version)) {
		version = 1;
	}
	const cJSON *windows = u_json_get(root, "windows");
	if (version > 1 || !cJSON_IsArray(windows)) {
		cJSON_Delete(root);
		return false;
	}
	char layout[16] = {0};
	enum u_wl_layout_mode mode = U_WL_LAYOUT_MODE_UNKNOWN;
	if (u_json_get_string_into_array(u_json_get(root, "layout_mode"), layout, sizeof(layout))) {
		mode = u_wl_layout_mode_from_string(layout);
	}

	const cJSON *win = NULL;
	cJSON_ArrayForEach(win, windows)
	{
		if (out->count >= U_WL_WINDOW_LIST_MAX_WINDOWS) {
			break;
		}
		int pid = 0;
		if (!u_json_get_int(u_json_get(win, "pid"), &pid) || pid <= 0) {
			continue;
		}
		struct u_wl_window_entry *e = &out->windows[out->count];
		memset(e, 0, sizeof(*e));
		e->pid = (int32_t)pid;
		e->z = -1;

		int token = 0;
		if (u_json_get_int(u_json_get(win, "token"), &token) && token >= 1 && token <= 65535) {
			e->token = (uint32_t)token;
		}
		int z = 0;
		if (u_json_get_int(u_json_get(win, "z"), &z) && z >= 0) {
			e->z = (int32_t)z;
		}

		// The monitor makes the stage rects convertible.
		double mon_x = 0.0, mon_y = 0.0, factor = 0.0;
		const cJSON *monitor = u_json_get(win, "monitor");
		if (cJSON_IsObject(monitor)) {
			int mx = 0, my = 0, mw = 0, mh = 0;
			float scale = 0.0f, device_scale = 0.0f;
			(void)u_json_get_float(u_json_get(monitor, "scale"), &scale);
			(void)u_json_get_float(u_json_get(monitor, "device_scale"), &device_scale);
			if (u_json_get_int(u_json_get(monitor, "x"), &mx) &&
			    u_json_get_int(u_json_get(monitor, "y"), &my) &&
			    u_json_get_int(u_json_get(monitor, "w"), &mw) &&
			    u_json_get_int(u_json_get(monitor, "h"), &mh) && mw > 0 && mh > 0) {
				factor =
				    u_wl_stage_to_device_scale(scale > 0.0f ? (double)scale : 0.0,
				                               device_scale > 0.0f ? (double)device_scale : 0.0, mode);
				if (factor > 0.0) {
					mon_x = mx;
					mon_y = my;
					e->monitor_w = (uint32_t)floor((double)mw * factor + 0.5);
					e->monitor_h = (uint32_t)floor((double)mh * factor + 0.5);
				}
			}
		}

		// `visible`: absent = not known. More rects than we keep = not known
		// either (never "the first 64"), and so is one that cannot be read.
		const cJSON *visible = u_json_get(win, "visible");
		if (cJSON_IsArray(visible) && factor > 0.0 &&
		    cJSON_GetArraySize(visible) <= U_WL_WINDOW_LIST_MAX_VISIBLE) {
			bool ok = true;
			uint32_t n = 0;
			const cJSON *r = NULL;
			cJSON_ArrayForEach(r, visible)
			{
				if (!convert_rect(r, mon_x, mon_y, factor, &e->visible[n])) {
					// An empty rect says nothing; a malformed one spoils the list.
					if (!cJSON_IsArray(r) || cJSON_GetArraySize(r) != 4) {
						ok = false;
						break;
					}
					continue;
				}
				n++;
			}
			if (ok) {
				e->visible_known = true;
				e->visible_count = n;
			}
		}
		out->count++;
	}
	cJSON_Delete(root);
	return true;
}

enum u_wl_window_match
u_wl_window_list_find(const struct u_wl_window_list *list,
                      const int32_t *pids,
                      uint32_t pid_count,
                      uint64_t token,
                      const struct u_wl_window_entry **out_entry)
{
	if (out_entry != NULL) {
		*out_entry = NULL;
	}
	if (list == NULL || pids == NULL || token == 0 || token > 65535) {
		return U_WL_WINDOW_MATCH_NONE;
	}
	const struct u_wl_window_entry *found = NULL;
	for (uint32_t i = 0; i < list->count && i < U_WL_WINDOW_LIST_MAX_WINDOWS; i++) {
		const struct u_wl_window_entry *e = &list->windows[i];
		if (e->token != (uint32_t)token) {
			continue;
		}
		bool ours = false;
		for (uint32_t p = 0; p < pid_count && !ours; p++) {
			ours = pids[p] > 0 && pids[p] == e->pid;
		}
		if (!ours) {
			continue;
		}
		if (found != NULL) {
			return U_WL_WINDOW_MATCH_AMBIGUOUS;
		}
		found = e;
	}
	if (found == NULL) {
		return U_WL_WINDOW_MATCH_NONE;
	}
	if (out_entry != NULL) {
		*out_entry = found;
	}
	return U_WL_WINDOW_MATCH_ONE;
}
