// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A scripted weave engine under the service's real IPC handler.
 *
 * ipc_server_handler.c is compiled into the test with the engine calls below
 * renamed to wl_* (tests/CMakeLists.txt), so the engine's own code is never what
 * answers, on any platform and whatever it implements.
 */

#include "tests_ipc_weave_window_locate_fake.h"

#include "server/ipc_server.h"
#include "ipc_server_generated.h"
#include "util/u_weave_peer.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_instance.h"

#ifdef XRT_HAVE_D3D11_SERVICE_COMPOSITOR
#include "d3d11_service/comp_d3d11_service.h"
#define ENGINE(NAME) comp_d3d11_service_weave_window_##NAME
#else
#include "multi/comp_multi_private.h"
#define ENGINE(NAME) comp_multi_weave_window_##NAME
#endif

#include <math.h>
#include <string.h>

#define CLIENTS 2
#define WINDOWS 4

static struct wl_window s_windows[CLIENTS][WINDOWS];
static int s_selects;

static struct ipc_server s_server;
static struct xrt_system_devices s_devices;
static struct xrt_device s_head;
static struct xrt_hmd_parts s_hmd;
static struct xrt_system_compositor s_sysc;
#ifdef XRT_HAVE_D3D11_SERVICE_COMPOSITOR
static struct xrt_compositor s_clients[CLIENTS];
#define CLIENT_XC(I) (&s_clients[I])
#else
static struct multi_compositor s_clients[CLIENTS];
#define CLIENT_XC(I) (&s_clients[I].base.base)
#endif


/*
 *
 * The engine.
 *
 */

static struct wl_window *
find(struct xrt_compositor *xc, uint32_t id)
{
	for (int i = 0; i < CLIENTS; i++) {
		if (CLIENT_XC(i) == xc && id >= 1 && id <= WINDOWS && s_windows[i][id - 1].used) {
			return &s_windows[i][id - 1];
		}
	}
	return NULL;
}

bool
ENGINE(select)(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	s_selects++;
	return true;
}

uint32_t
ENGINE(enumerate)(struct xrt_compositor *xc, uint32_t *out_ids, uint32_t capacity)
{
	uint32_t n = 0;
	for (uint32_t id = 1; id <= WINDOWS && n < capacity; id++) {
		if (find(xc, id) != NULL) {
			out_ids[n++] = id;
		}
	}
	return n;
}

bool
ENGINE(get_published)(struct xrt_compositor *xc, uint32_t window_id, struct u_weave_window_published *out)
{
	const struct wl_window *w = find(xc, window_id);
	if (w == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->key.valid = true;
	out->key.window_id = w->token;
	out->key.x = w->x;
	out->key.y = w->y;
	out->key.w = w->w;
	out->key.h = w->h;
	out->weaves = w->weaves;
	out->table.valid = w->weaves;
	out->table.majority_screen_id = w->screen_id;
	if (w->on_second) {
		struct xrt_segment_metric *g = &out->segments.seg[0];
		out->segments.count = 1;
		out->segments.window_pixel_width = w->w;
		out->segments.window_pixel_height = w->h;
		out->segments.window_screen_left = w->x;
		out->segments.window_screen_top = w->y;
		g->screen_id = WL_SECOND_ID;
		g->window_rect.extent.w = (int)w->w;
		g->window_rect.extent.h = (int)w->h;
		g->screen_desktop_width = WL_SECOND_W;
		g->screen_desktop_height = 1080;
		g->screen_desktop_left = w->x; // the window is at that screen's left edge
		g->screen_width_m = WL_SECOND_W * WL_SECOND_PITCH;
		g->screen_height_m = 1080 * WL_SECOND_PITCH;
		g->nominal_viewer_z_m = WL_SECOND_EYE_Z;
		g->have_eyes = true;
		g->eyes.valid = true;
		g->eyes.count = w->eye_count;
		g->eyes.eyes[0].x = w->eye_count == 1 ? 0.0f : -WL_SECOND_EYE;
		g->eyes.eyes[0].z = WL_SECOND_EYE_Z;
		g->eyes.eyes[1].x = WL_SECOND_EYE;
		g->eyes.eyes[1].z = WL_SECOND_EYE_Z;
	}
	return true;
}

bool
ENGINE(get_metrics)(struct xrt_compositor *xc, uint32_t window_id, struct xrt_window_metrics *out)
{
	const struct wl_window *w = find(xc, window_id);
	if (w == NULL || w->w == 0) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->valid = true;
	out->display_width_m = WL_PANEL_W * WL_PITCH;
	out->display_height_m = WL_PANEL_H * WL_PITCH;
	out->display_pixel_width = WL_PANEL_W;
	out->display_pixel_height = WL_PANEL_H;
	out->window_pixel_width = w->w;
	out->window_pixel_height = w->h;
	out->window_screen_left = w->x;
	out->window_screen_top = w->y;
	out->window_width_m = (float)w->w * WL_PITCH;
	out->window_height_m = (float)w->h * WL_PITCH;
	out->window_center_offset_x_m = ((float)w->x + (float)w->w * 0.5f - WL_PANEL_W * 0.5f) * WL_PITCH;
	out->window_center_offset_y_m = -((float)w->y + (float)w->h * 0.5f - WL_PANEL_H * 0.5f) * WL_PITCH;
	return true;
}

bool
ENGINE(get_eyes)(struct xrt_compositor *xc, uint32_t window_id, int64_t at_timestamp_ns, struct xrt_eye_positions *out)
{
	(void)at_timestamp_ns;
	const struct wl_window *w = find(xc, window_id);
	if (w == NULL || w->eye_count == 0) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->valid = true;
	out->is_tracking = true;
	out->count = w->eye_count;
	out->eyes[0].x = w->eye_count == 1 ? 0.5f * (WL_EYE_L + WL_EYE_R) : WL_EYE_L;
	out->eyes[1].x = WL_EYE_R;
	for (int i = 0; i < 2; i++) {
		out->eyes[i].y = 0.02f;
		out->eyes[i].z = WL_EYE_Z;
	}
	return true;
}

#ifdef XRT_HAVE_D3D11_SERVICE_COMPOSITOR
/*
 * What else a window's locate asks the D3D11 service. There is no device here.
 */

bool
comp_d3d11_service_is_d3d11_service(struct xrt_system_compositor *xsysc)
{
	return xsysc == &s_sysc;
}

bool
comp_d3d11_service_weave_idle_released(struct xrt_system_compositor *xsysc)
{
	(void)xsysc;
	return false;
}

bool
comp_d3d11_service_owns_window(struct xrt_system_compositor *xsysc, struct xrt_compositor *xc)
{
	(void)xsysc;
	(void)xc;
	return false;
}

bool
comp_d3d11_service_get_workspace_view_rig(struct xrt_system_compositor *xsysc, struct xrt_view_rig *out_rig)
{
	(void)xsysc;
	(void)out_rig;
	return false;
}

bool
comp_d3d11_service_get_display_dimensions(struct xrt_system_compositor *xsysc, float *out_width_m, float *out_height_m)
{
	*out_width_m = xsysc->info.display_width_m;
	*out_height_m = xsysc->info.display_height_m;
	return *out_width_m > 0.0f;
}
#endif


/*
 *
 * The service around it.
 *
 */

static xrt_result_t
head_tracked_pose(struct xrt_device *xdev,
                  enum xrt_input_name name,
                  int64_t at_timestamp_ns,
                  struct xrt_space_relation *out_relation)
{
	(void)xdev;
	(void)name;
	(void)at_timestamp_ns;
	memset(out_relation, 0, sizeof(*out_relation));
	out_relation->pose.orientation.w = 1.0f;
	return XRT_SUCCESS;
}

//! ipc_server's start-up code wants one; nothing starts here.
xrt_result_t
xrt_instance_create(struct xrt_instance_info *ii, struct xrt_instance **out_xinst)
{
	(void)ii;
	(void)out_xinst;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

//! Succeeds, so a locate that falls back to the device's own views is seen as wrong views.
static xrt_result_t
head_view_poses(struct xrt_device *xdev,
                const struct xrt_vec3 *default_eye_relation,
                int64_t at_timestamp_ns,
                uint32_t view_count,
                struct xrt_space_relation *out_head_relation,
                struct xrt_fov *out_fovs,
                struct xrt_pose *out_poses)
{
	(void)default_eye_relation;
	(void)out_fovs;
	(void)out_poses;
	(void)view_count;
	return head_tracked_pose(xdev, XRT_INPUT_GENERIC_HEAD_POSE, at_timestamp_ns, out_head_relation);
}

void
wl_reset(void)
{
	static bool once = false;
	if (!once) {
		once = true;
		os_mutex_init(&s_server.global_state.lock);
	}
	memset(s_windows, 0, sizeof(s_windows));
	s_selects = 0;

	s_hmd.view_count = 2;
	s_head.hmd = &s_hmd;
	s_head.get_view_poses = head_view_poses;
	s_head.get_tracked_pose = head_tracked_pose;
	s_head.rendering_mode_count = 2;
	s_head.rendering_modes[0].view_count = 1;
	s_head.rendering_modes[1].view_count = 2;
	s_head.rendering_modes[1].hardware_display_3d = true;
	wl_set_mode(1);
	s_devices.static_roles.head = &s_head;
	s_server.xsysd = &s_devices;

	s_sysc.info.display_pixel_width = WL_PANEL_W;
	s_sysc.info.display_pixel_height = WL_PANEL_H;
	s_sysc.info.nominal_viewer_z_m = WL_NOMINAL_Z;
	wl_set_display_size_known(true);
	s_server.xsysc = &s_sysc;

	for (int i = 0; i < CLIENTS; i++) {
		volatile struct ipc_client_state *ics = &s_server.threads[i].ics;
		ics->server = &s_server;
		ics->xc = CLIENT_XC(i);
#ifdef XRT_OS_LINUX_DESKTOP
		// Two processes of one running app: the second was started by the first.
		strcpy((char *)ics->client_state.info.application_name, "app");
		ics->peer_lineage[0] = 100 + i;
		ics->peer_lineage[1] = 99 + i;
#endif
		wl_set_present_owner(i, true);
	}
}

struct wl_window *
wl_window(int client, uint32_t id)
{
	return &s_windows[client][id - 1];
}

void
wl_set_present_owner(int client, bool yes)
{
	s_server.threads[client].ics.client_state.client_class =
	    yes ? XRT_CLIENT_CLASS_PRESENT_OWNER : XRT_CLIENT_CLASS_APP;
}

void
wl_set_display_size_known(bool known)
{
	s_sysc.info.display_width_m = known ? WL_PANEL_W * WL_PITCH : 0.0f;
	s_sysc.info.display_height_m = known ? WL_PANEL_H * WL_PITCH : 0.0f;
}

void
wl_set_mode(uint32_t index)
{
	s_hmd.active_rendering_mode_index = index;
}

void
wl_locate(int client, uint32_t id, uint32_t render_view_count, int32_t zone_x, int32_t zone_w, struct wl_views *out)
{
	struct ipc_view_rig_info rig;
	memset(&rig, 0, sizeof(rig));
	rig.render_view_count = render_view_count;
	if (zone_w != 0) {
		rig.zone_valid = 1;
		rig.zone_x_px = zone_x;
		rig.zone_w_px = zone_w;
		rig.zone_h_px = 100;
	}
	static struct ipc_info_locate_views_rig reply;
	memset(&reply, 0, sizeof(reply));
	memset(out, 0, sizeof(*out));
	out->xret = ipc_handle_weave_window_locate_views(&s_server.threads[client].ics, id, &rig, 1000, 2, &reply);
	for (int i = 0; i < 2; i++) {
		out->left[i] = tanf(reply.fovs[i].angle_left);
		out->right[i] = tanf(reply.fovs[i].angle_right);
	}
	out->raw_eye_count = reply.raw.eye_count;
	out->is_tracking = reply.raw.is_tracking != 0;
	out->rect_w_px = reply.raw.rect_w_px;
	_Static_assert(sizeof(reply) <= sizeof(out->bytes), "wl_views::bytes too small");
	memcpy(out->bytes, &reply, sizeof(reply));
}

uint64_t
wl_table_screen(int client)
{
	struct xrt_effective_mode_table t;
	memset(&t, 0, sizeof(t));
	ipc_server_client_effective_table(&s_server, &s_server.threads[client].ics, &t);
	return t.valid ? t.majority_screen_id : 0;
}

int
wl_select_count(void)
{
	return s_selects;
}
