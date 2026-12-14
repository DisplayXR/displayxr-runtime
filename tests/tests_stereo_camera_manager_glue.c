// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  C side of tests_stereo_camera_manager: a minimal ipc_server +
 *         ipc_client_state around the REAL camera manager
 *         (ipc_server_stereo_camera.c, compiled into the test), its IPC
 *         handlers called directly, an in-memory consent store, and the UVC
 *         source on its fake backend. No pipe, no service process.
 */

#include "tests_stereo_camera_manager_glue.h"

#include <math.h>

#include "server/ipc_server.h"
#include "server/ipc_server_stereo_camera.h"
#include "ipc_server_generated.h"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_plugin.h"
#include "os/os_time.h"
#include "util/u_debug.h"
#include "util/u_camera_consent.h"
#include "util/u_app_share_fake.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>

#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#ifdef XRT_OS_MACOS
#include <CoreFoundation/CoreFoundation.h>
#endif
#include "util/u_handles.h"

/*
 * What ipc_server_stereo_camera.c needs from the rest of ipc_server (which
 * this test does not link: the handler file drags in every compositor).
 */

const char *
ipc_server_client_class_str(uint32_t client_class)
{
	(void)client_class;
	return "TEST";
}

// The CAMERA_CONSUMER quota the in-process consumers share with connections:
// no connections here, the real quota (4).
uint32_t
ipc_server_client_class_count(struct ipc_server *s, uint32_t client_class)
{
	(void)s;
	(void)client_class;
	return 0;
}

uint32_t
ipc_server_client_class_quota(const struct ipc_server *s, uint32_t client_class)
{
	(void)s;
	return client_class == XRT_CLIENT_CLASS_CAMERA_CONSUMER ? 4u : 0u;
}

#ifdef XRT_OS_MACOS
bool
ipc_server_macos_pid_app_visible(long pid)
{
	(void)pid;
	return true;
}
#endif


/*
 * In-memory consent: every executable has a stored Allow, the OS switch is on.
 */

static bool
store_get(void *ctx, const char *exe, enum u_camera_consent_stored *out)
{
	(void)ctx;
	(void)exe;
	*out = U_CAMERA_CONSENT_STORED_ALLOW;
	return true;
}

static bool
store_sharing(void *ctx)
{
	(void)ctx;
	return true;
}

static const struct u_camera_consent_store_ops k_store = {
    .get = store_get,
    .sharing_enabled = store_sharing,
};

static bool
env_os_allowed(void *ctx, const char *exe)
{
	(void)ctx;
	(void)exe;
	return true;
}

static bool
env_user_writable(void *ctx, const char *exe)
{
	(void)ctx;
	(void)exe;
	return false;
}

static const struct u_camera_consent_env_ops k_env = {
    .os_camera_allowed = env_os_allowed,
    .path_user_writable = env_user_writable,
};


struct scm_fixture
{
	struct ipc_server server;
	struct ipc_client_state ics;
	//! Spec v9 tests: a second connection (another consent subject).
	struct ipc_client_state ics2;
	bool gpu_platform; //!< scm_create_gpu installed the platform hooks
	struct ipc_server_stereo_camera *mgr;
	struct u_stereo_uvc_config cfg;
	// Read-only view of the last stream's ring.
	const uint8_t *map;
	uint64_t map_size;
	uint64_t slot_stride;
	//! ADR-061: the app metadata of the last acquired frame.
	struct xrt_app_share_frame_info last_app;
	//! Spec v8: the capture state of the last acquired frame.
	struct xrt_stereo_camera_capture_result last_result;
#ifdef XRT_OS_WINDOWS
	HANDLE section;
#else
	int section;
#endif
};

//! The GPU fixture alive now (scm_create_gpu .. scm_destroy), reaped if a failed case leaked it.
static struct scm_fixture *g_gf_live;

/*
 * A fake display plug-in whose camera list a test edits between rescans
 * (#1961): no calibration, GRAY8, frames never arrive (wait_frame times out).
 */

static struct
{
	uint32_t count;
	char identity[XRT_STEREO_CAMERA_MAX_CAMERAS][128];
	char name[XRT_STEREO_CAMERA_MAX_CAMERAS][128];
	uint64_t monitor[XRT_STEREO_CAMERA_MAX_CAMERAS];
	uint32_t orientation[XRT_STEREO_CAMERA_MAX_CAMERAS]; //!< plug-in enum; 0 = do not write the field
	uint32_t enumerate_calls;
} g_fake;

struct xrt_plugin_stereo_camera
{
	int dummy;
};

static uint32_t
fake_enumerate(struct xrt_plugin_instance *inst, uint32_t capacity, struct xrt_plugin_stereo_camera_info *out)
{
	(void)inst;
	g_fake.enumerate_calls++;
	for (uint32_t i = 0; i < g_fake.count && i < capacity && out != NULL; i++) {
		struct xrt_plugin_stereo_camera_info *o = &out[i];
		snprintf(o->display_name, sizeof(o->display_name), "%s", g_fake.name[i]);
		snprintf(o->device_identity, sizeof(o->device_identity), "%s", g_fake.identity[i]);
		o->platform_device_hint[0] = '\0';
		o->flags = XRT_PLUGIN_STEREO_CAMERA_USER_FACING;
		o->eye_width = 640;
		o->eye_height = 480;
		o->max_frame_rate = 0.0f;
		o->native_format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8;
		// Appended field: written only when the runtime's struct_size covers it.
		const size_t need = offsetof(struct xrt_plugin_stereo_camera_info, monitor_id) + sizeof(o->monitor_id);
		if (o->struct_size >= need) {
			o->monitor_id = g_fake.monitor[i];
		}
		// Spec v7, same gate; 0 = behave like a plug-in that predates the field.
		const size_t need_o =
		    offsetof(struct xrt_plugin_stereo_camera_info, frame_orientation) + sizeof(o->frame_orientation);
		if (o->struct_size >= need_o && g_fake.orientation[i] != 0) {
			o->frame_orientation = g_fake.orientation[i];
		}
	}
	return g_fake.count;
}

static xrt_result_t
fake_get_calibration(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera_calibration *out)
{
	(void)inst;
	(void)index;
	(void)out;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

static xrt_result_t
fake_open(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera **out_cam)
{
	(void)inst;
	(void)index;
	*out_cam = (struct xrt_plugin_stereo_camera *)calloc(1, sizeof(struct xrt_plugin_stereo_camera));
	return *out_cam != NULL ? XRT_SUCCESS : XRT_ERROR_ALLOCATION;
}

static struct
{
	pthread_mutex_t lock;
	bool hold;
	bool in_wait;
	uint32_t waits_done, closes;
} g_fake_gate = {.lock = PTHREAD_MUTEX_INITIALIZER};

static uint32_t
fake_wait_frame(struct xrt_plugin_stereo_camera *cam, int64_t timeout_ns, struct xrt_plugin_stereo_camera_frame *out)
{
	(void)cam;
	(void)out;
	pthread_mutex_lock(&g_fake_gate.lock);
	g_fake_gate.in_wait = true;
	const int64_t give_up = (int64_t)os_monotonic_get_ns() + 5000ll * 1000 * 1000;
	while (g_fake_gate.hold && (int64_t)os_monotonic_get_ns() < give_up) {
		pthread_mutex_unlock(&g_fake_gate.lock);
		os_nanosleep(500 * 1000);
		pthread_mutex_lock(&g_fake_gate.lock);
	}
	const bool held = g_fake_gate.hold;
	pthread_mutex_unlock(&g_fake_gate.lock);
	if (!held) {
		os_nanosleep(timeout_ns < 10000000 ? timeout_ns : 10000000);
	}
	pthread_mutex_lock(&g_fake_gate.lock);
	g_fake_gate.in_wait = false;
	g_fake_gate.waits_done++;
	pthread_mutex_unlock(&g_fake_gate.lock);
	return XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT;
}

static void
fake_release_frame(struct xrt_plugin_stereo_camera *cam)
{
	(void)cam;
}

static void
fake_close(struct xrt_plugin_stereo_camera *cam)
{
	pthread_mutex_lock(&g_fake_gate.lock);
	g_fake_gate.closes++;
	pthread_mutex_unlock(&g_fake_gate.lock);
	free(cam);
}

void
scm_fake_plugin_hold_wait(bool hold)
{
	pthread_mutex_lock(&g_fake_gate.lock);
	g_fake_gate.hold = hold;
	pthread_mutex_unlock(&g_fake_gate.lock);
}

bool
scm_fake_plugin_in_wait(void)
{
	pthread_mutex_lock(&g_fake_gate.lock);
	const bool r = g_fake_gate.in_wait;
	pthread_mutex_unlock(&g_fake_gate.lock);
	return r;
}

uint32_t
scm_fake_plugin_waits_done(void)
{
	pthread_mutex_lock(&g_fake_gate.lock);
	const uint32_t r = g_fake_gate.waits_done;
	pthread_mutex_unlock(&g_fake_gate.lock);
	return r;
}

uint32_t
scm_fake_plugin_closes(void)
{
	pthread_mutex_lock(&g_fake_gate.lock);
	const uint32_t r = g_fake_gate.closes;
	pthread_mutex_unlock(&g_fake_gate.lock);
	return r;
}

static struct xrt_plugin_iface g_fake_iface;
static struct xrt_instance g_fake_xinst;

static bool
fake_get_active_plugin(struct xrt_instance *xinst,
                       const struct xrt_plugin_iface **out_iface,
                       struct xrt_plugin_instance **out_inst)
{
	(void)xinst;
	*out_iface = &g_fake_iface;
	*out_inst = NULL;
	return true;
}

void
scm_fake_plugin_set(const char *const *identities, const char *const *names, uint32_t count)
{
	g_fake.count = count > XRT_STEREO_CAMERA_MAX_CAMERAS ? XRT_STEREO_CAMERA_MAX_CAMERAS : count;
	for (uint32_t i = 0; i < g_fake.count; i++) {
		snprintf(g_fake.identity[i], sizeof(g_fake.identity[i]), "%s", identities[i]);
		snprintf(g_fake.name[i], sizeof(g_fake.name[i]), "%s", names[i]);
		g_fake.monitor[i] = 0;
		g_fake.orientation[i] = 0;
	}
}

void
scm_fake_plugin_set_orientations(const uint32_t *plugin_values, uint32_t count)
{
	for (uint32_t i = 0; i < XRT_STEREO_CAMERA_MAX_CAMERAS; i++) {
		g_fake.orientation[i] = i < count ? plugin_values[i] : 0;
	}
}

void
scm_fake_plugin_set_monitors(const uint64_t *monitor_ids, uint32_t count)
{
	for (uint32_t i = 0; i < XRT_STEREO_CAMERA_MAX_CAMERAS; i++) {
		g_fake.monitor[i] = i < count ? monitor_ids[i] : 0;
	}
}

uint32_t
scm_fake_plugin_enumerate_calls(void)
{
	return g_fake.enumerate_calls;
}

static enum u_camera_consent_prompt_answer
scm_share_prompt(void *ctx, const char *consumer_exe, long consumer_pid, const char *app_name, const char *app_exe,
                 uint32_t timeout_ms);

//! Spec v9: set by scm_create_gpu for the one create it makes (kill switch, fake ops).
static int32_t g_create_gpu_buffers = 0;
//! Frame motion switch for the next create (scm_set_frame_motion_switch): 0 = on, whatever the environment says.
static int32_t g_create_frame_motion = 0;
static const struct ipc_server_stereo_camera_gpu_ops *g_create_gpu_ops = NULL;

static struct scm_fixture *
create_with_apps(const struct u_stereo_uvc_config *cfg,
                 struct xrt_instance *xinst,
                 int32_t rescan_period_ms,
                 int32_t dev_override,
                 const struct scm_app_options *ao);

static struct scm_fixture *
create_with(const struct u_stereo_uvc_config *cfg,
            struct xrt_instance *xinst,
            int32_t rescan_period_ms,
            int32_t dev_override)
{
	// Existing tests: no app entries, whatever the environment says.
	const struct scm_app_options none = {.dev = -1, .fake = -1};
	return create_with_apps(cfg, xinst, rescan_period_ms, dev_override, &none);
}

static struct scm_fixture *
create_with_apps(const struct u_stereo_uvc_config *cfg,
                 struct xrt_instance *xinst,
                 int32_t rescan_period_ms,
                 int32_t dev_override,
                 const struct scm_app_options *ao)
{
	struct scm_fixture *f = (struct scm_fixture *)calloc(1, sizeof(*f));
	if (f == NULL) {
		return NULL;
	}
	if (cfg != NULL) {
		f->cfg = *cfg;
	}
	struct ipc_server_stereo_camera_options o;
	memset(&o, 0, sizeof(o));
	o.consent_store = &k_store;
	o.consent_env = &k_env;
	o.uvc_config = &f->cfg; // an empty config (count 0) = no UVC camera
	o.rescan_period_ms = rescan_period_ms;
	o.dev_override = dev_override;
	o.app_share_dev = ao->dev;
	o.app_share_fake = ao->fake;
	o.app_share_fake_link = ao->fake_link != 0 ? ao->fake_link : -1;
	o.app_linger_ms = ao->linger_ms;
	o.share_prompt_mode = ao->prompt_mode;
	o.share_resolution = 1; // 720p, whatever the user store says
	o.share_prompt = scm_share_prompt;
	// Spec v9: off for every fixture but scm_create_gpu's, whatever the environment says.
	o.gpu_buffers = g_create_gpu_buffers != 0 ? g_create_gpu_buffers : -1;
	o.gpu_ops = g_create_gpu_ops;
	o.frame_motion = g_create_frame_motion != 0 ? g_create_frame_motion : 1;
	f->mgr = ipc_server_stereo_camera_create_ex(xinst, &o);
	f->server.stereo_camera = f->mgr;
	ipc_server_stereo_camera_attach_server(f->mgr, &f->server);
	for (uint32_t i = 0; i < IPC_MAX_CLIENTS; i++) {
		f->server.threads[i].ics.server_thread_index = -1; // no connection
		f->server.threads[i].ics.server = &f->server;
	}
	if (ao->consumer_sees_apps) {
		f->ics.client_state.info.stereo_camera_client_flags |= XRT_STEREO_CAMERA_CLIENT_INTERNAL_APP_SHARE;
	}
	f->ics.server = &f->server;
	f->ics.client_state.client_class = XRT_CLIENT_CLASS_CAMERA_CONSUMER;
	f->ics2.server = &f->server;
	f->ics2.client_state.client_class = XRT_CLIENT_CLASS_CAMERA_CONSUMER;
	f->ics.stereo_camera_sent_fences[0] = f->ics.stereo_camera_sent_fences[1] = -1;
	f->ics2.stereo_camera_sent_fences[0] = f->ics2.stereo_camera_sent_fences[1] = -1;
#ifdef XRT_OS_WINDOWS
	f->ics.peer_pid = (long)GetCurrentProcessId();
	f->section = NULL;
#else
	f->ics.peer_pid = (long)getpid();
	f->section = -1;
#endif
	f->ics2.peer_pid = f->ics.peer_pid + 1;
	return f;
}

struct scm_fixture *
scm_create(const struct u_stereo_uvc_config *cfg)
{
	return create_with(cfg, NULL, 0, 0);
}

struct scm_fixture *
scm_create_fake_plugin(void)
{
	return scm_create_fake_plugin_ex(0);
}

struct scm_fixture *
scm_create_fake_plugin_ex(int32_t dev_override)
{
	memset(&g_fake_iface, 0, sizeof(g_fake_iface));
	g_fake_iface.struct_size = (uint32_t)sizeof(g_fake_iface);
	g_fake_iface.stereo_camera_enumerate = fake_enumerate;
	g_fake_iface.stereo_camera_get_calibration = fake_get_calibration;
	g_fake_iface.stereo_camera_open = fake_open;
	g_fake_iface.stereo_camera_wait_frame = fake_wait_frame;
	g_fake_iface.stereo_camera_release_frame = fake_release_frame;
	g_fake_iface.stereo_camera_close = fake_close;
	memset(&g_fake_xinst, 0, sizeof(g_fake_xinst));
	g_fake_xinst.get_active_plugin = fake_get_active_plugin;
	return create_with(NULL, &g_fake_xinst, -1, dev_override); // the test drives every rescan
}

static struct
{
	uint32_t count;
	char ids[XRT_PLUGIN_CLAIMED_CAMERAS_MAX][XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX];
} g_claims;

static uint32_t
fake_get_claimed_cameras(struct xrt_plugin_instance *inst,
                         uint32_t capacity,
                         char (*out_ids)[XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX])
{
	(void)inst;
	for (uint32_t i = 0; i < g_claims.count && i < capacity && out_ids != NULL; i++) {
		snprintf(out_ids[i], XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX, "%s", g_claims.ids[i]);
	}
	return g_claims.count;
}

void
scm_fake_claims_set(const char *const *ids, uint32_t count)
{
	g_claims.count = count > XRT_PLUGIN_CLAIMED_CAMERAS_MAX ? XRT_PLUGIN_CLAIMED_CAMERAS_MAX : count;
	for (uint32_t i = 0; i < g_claims.count; i++) {
		snprintf(g_claims.ids[i], sizeof(g_claims.ids[i]), "%s", ids[i]);
	}
}

struct scm_fixture *
scm_create_claiming_plugin(const struct u_stereo_uvc_config *cfg)
{
	memset(&g_fake_iface, 0, sizeof(g_fake_iface));
	g_fake_iface.struct_size = (uint32_t)sizeof(g_fake_iface);
	g_fake_iface.get_claimed_cameras = fake_get_claimed_cameras; // no camera slots at all
	memset(&g_fake_xinst, 0, sizeof(g_fake_xinst));
	g_fake_xinst.get_active_plugin = fake_get_active_plugin;
	return create_with(cfg, &g_fake_xinst, -1, 0);
}

bool
scm_rescan(struct scm_fixture *f)
{
	return ipc_server_stereo_camera_rescan(f->mgr);
}

bool
scm_poll_event(struct scm_fixture *f, struct xrt_stereo_camera_event *out)
{
	bool has = false;
	ipc_handle_stereo_camera_poll_event(&f->ics, &has, out);
	return has;
}

xrt_result_t
scm_set_sharing(struct scm_fixture *f, bool enabled)
{
	(void)f;
	return ipc_server_stereo_camera_set_sharing(enabled, "test") ? XRT_SUCCESS : XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

static void
unmap(struct scm_fixture *f)
{
	if (f->map != NULL) {
#ifdef XRT_OS_WINDOWS
		UnmapViewOfFile((LPCVOID)f->map);
#else
		munmap((void *)f->map, (size_t)f->map_size);
#endif
		f->map = NULL;
	}
#ifdef XRT_OS_WINDOWS
	if (f->section != NULL) {
		CloseHandle(f->section);
		f->section = NULL;
	}
#else
	if (f->section >= 0) {
		close(f->section);
		f->section = -1;
	}
#endif
}

void
scm_destroy(struct scm_fixture *f)
{
	if (f == NULL) {
		return;
	}
	unmap(f);
	ipc_server_client_stereo_camera_link_release(&f->ics);
	ipc_server_client_stereo_camera_release(&f->ics);
	ipc_server_client_stereo_camera_release(&f->ics2);
	ipc_server_stereo_camera_destroy(&f->mgr);
	if (f->gpu_platform) {
		ipc_server_stereo_camera_set_platform(NULL);
	}
	if (f == g_gf_live) {
		g_gf_live = NULL;
	}
	free(f);
}

uint32_t
scm_count(struct scm_fixture *f)
{
	uint32_t n = 0;
	ipc_handle_stereo_camera_count(&f->ics, &n);
	return n;
}

xrt_result_t
scm_properties(struct scm_fixture *f, uint32_t index, struct xrt_stereo_camera_properties *out)
{
	return ipc_handle_stereo_camera_get_properties(&f->ics, index, out);
}

xrt_result_t
scm_calibration(struct scm_fixture *f, uint64_t camera_id, uint32_t output, struct xrt_stereo_camera_calibration *out)
{
	return ipc_handle_stereo_camera_get_calibration(&f->ics, camera_id, output, 0, 0, out);
}

xrt_result_t
scm_stream_create(struct scm_fixture *f, const struct xrt_stereo_camera_stream_request *req, uint64_t *out_id)
{
	return ipc_handle_stereo_camera_stream_create(&f->ics, req, out_id);
}

xrt_result_t
scm_stream_start(struct scm_fixture *f, uint64_t id)
{
	return ipc_handle_stereo_camera_stream_start(&f->ics, id);
}

xrt_result_t
scm_stream_map(struct scm_fixture *f, uint64_t id, struct xrt_stereo_camera_stream_layout *out_layout)
{
	unmap(f);
	xrt_shmem_handle_t h = XRT_SHMEM_HANDLE_INVALID;
	uint32_t count = 0;
	xrt_result_t xret = ipc_handle_stereo_camera_stream_get_section(&f->ics, id, out_layout, 1, &h, &count);
	if (xret != XRT_SUCCESS || count != 1) {
		return xret != XRT_SUCCESS ? xret : XRT_ERROR_IPC_FAILURE;
	}
	// The handler hands out the manager's own read-only handle (the dispatch
	// would duplicate it into the peer): map a duplicate, read-only.
#ifdef XRT_OS_WINDOWS
	if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &f->section, 0, FALSE,
	                     DUPLICATE_SAME_ACCESS)) {
		return XRT_ERROR_IPC_FAILURE;
	}
	f->map = (const uint8_t *)MapViewOfFile(f->section, FILE_MAP_READ, 0, 0, (SIZE_T)out_layout->section_size);
#else
	f->section = dup(h);
	void *p = mmap(NULL, (size_t)out_layout->section_size, PROT_READ, MAP_SHARED, f->section, 0);
	f->map = p == MAP_FAILED ? NULL : (const uint8_t *)p;
#endif
	f->map_size = out_layout->section_size;
	f->slot_stride = out_layout->slot_stride;
	return f->map != NULL ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
}

xrt_result_t
scm_acquire(struct scm_fixture *f,
            uint64_t id,
            bool *out_ready,
            struct xrt_stereo_camera_frame_info *out_frame,
            const uint8_t **out_slot)
{
	xrt_result_t xret =
	    ipc_handle_stereo_camera_acquire(&f->ics, id, out_ready, out_frame, &f->last_app, &f->last_result);
	*out_slot = NULL;
	if (xret == XRT_SUCCESS && *out_ready && f->map != NULL) {
		*out_slot = f->map + (uint64_t)out_frame->slot * f->slot_stride;
	}
	return xret;
}

xrt_result_t
scm_stats(struct scm_fixture *f, uint64_t id, struct xrt_stereo_camera_stream_stats *out)
{
	return ipc_handle_stereo_camera_stream_stats(&f->ics, id, out);
}

xrt_result_t
scm_stream_destroy(struct scm_fixture *f, uint64_t id)
{
	unmap(f);
	return ipc_handle_stereo_camera_stream_destroy(&f->ics, id);
}

static bool g_scm_foreground = false;

static bool
scm_consumer_foreground(void *ctx)
{
	(void)ctx;
	return g_scm_foreground;
}

void
scm_set_front_rule(bool enabled)
{
	if (!enabled) {
		ipc_server_stereo_camera_set_platform(NULL);
		return;
	}
	struct ipc_server_stereo_camera_platform p;
	memset(&p, 0, sizeof(p));
	p.user_facing_requires_presenting = true;
	p.consumer_foreground = scm_consumer_foreground;
	g_scm_foreground = false;
	ipc_server_stereo_camera_set_platform(&p);
}

void
scm_set_live_weave(struct scm_fixture *f, bool live)
{
	// The front rule scans the server's connection table for the peer's uid:
	// one other connection of the same app that submits weaves.
	volatile struct ipc_client_state *o = &f->server.threads[0].ics;
	o->server_thread_index = 0;
	o->peer_uid = f->ics.peer_uid;
	o->last_weave_ns = live ? (int64_t)os_monotonic_get_ns() : 0;
}

void
scm_set_present_owner(struct scm_fixture *f, bool present_owner, bool foreground)
{
	volatile struct ipc_client_state *o = &f->server.threads[0].ics;
	o->server_thread_index = 0;
	o->peer_uid = f->ics.peer_uid;
	o->last_weave_ns = 0;
	o->client_state.client_class =
	    present_owner ? XRT_CLIENT_CLASS_PRESENT_OWNER : XRT_CLIENT_CLASS_CAMERA_CONSUMER;
	g_scm_foreground = foreground;
}


/*
 * ADR-061 app share.
 */

static int g_share_answer = U_CAMERA_CONSENT_PROMPT_ALLOW;
static int g_share_prompts = 0;

static enum u_camera_consent_prompt_answer
scm_share_prompt(void *ctx, const char *consumer_exe, long consumer_pid, const char *app_name, const char *app_exe,
                 uint32_t timeout_ms)
{
	(void)ctx;
	(void)consumer_exe;
	(void)consumer_pid;
	(void)app_name;
	(void)app_exe;
	(void)timeout_ms;
	g_share_prompts++;
	return (enum u_camera_consent_prompt_answer)g_share_answer;
}

void
scm_set_share_answer(int answer)
{
	g_share_answer = answer;
	g_share_prompts = 0;
}

int
scm_share_prompts(void)
{
	return g_share_prompts;
}

struct scm_fixture *
scm_create_apps(const struct scm_app_options *o)
{
	memset(&g_fake_iface, 0, sizeof(g_fake_iface));
	g_fake_iface.struct_size = (uint32_t)sizeof(g_fake_iface);
	g_fake_iface.stereo_camera_enumerate = fake_enumerate;
	g_fake_iface.stereo_camera_get_calibration = fake_get_calibration;
	g_fake_iface.stereo_camera_open = fake_open;
	g_fake_iface.stereo_camera_wait_frame = fake_wait_frame;
	g_fake_iface.stereo_camera_release_frame = fake_release_frame;
	g_fake_iface.stereo_camera_close = fake_close;
	memset(&g_fake_xinst, 0, sizeof(g_fake_xinst));
	g_fake_xinst.get_active_plugin = fake_get_active_plugin;
	g_share_prompts = 0;
	return create_with_apps(NULL, &g_fake_xinst, -1, -1, o);
}

void
scm_set_consumer_sees_apps(struct scm_fixture *f, bool on)
{
	if (on) {
		f->ics.client_state.info.stereo_camera_client_flags |= XRT_STEREO_CAMERA_CLIENT_INTERNAL_APP_SHARE;
	} else {
		f->ics.client_state.info.stereo_camera_client_flags &= ~XRT_STEREO_CAMERA_CLIENT_INTERNAL_APP_SHARE;
	}
}

void
scm_app_connect(struct scm_fixture *f, uint32_t slot, uint32_t client_id, long pid, const char *name, uint32_t cls,
                bool opted_out)
{
	volatile struct ipc_client_state *o = &f->server.threads[slot].ics;
	o->server_thread_index = (int)slot;
	o->peer_pid = pid;
	o->client_state.id = client_id;
	o->client_state.client_class = cls;
	snprintf((char *)o->client_state.info.application_name, sizeof(o->client_state.info.application_name), "%s",
	         name);
	// Never dereferenced by the manager: it only asks "is there a session + compositor?".
	o->xs = (struct xrt_session *)(uintptr_t)0x1000;
	o->xc = (struct xrt_compositor *)(uintptr_t)0x2000;
	o->app_share_opt_out = opted_out;
}

void
scm_app_disconnect(struct scm_fixture *f, uint32_t slot)
{
	volatile struct ipc_client_state *o = &f->server.threads[slot].ics;
	o->xs = NULL;
	o->xc = NULL;
	o->server_thread_index = -1;
}

void
scm_app_session_ending(struct scm_fixture *f, uint32_t slot)
{
	ipc_server_stereo_camera_app_session_ending(&f->server.threads[slot].ics);
}

bool
scm_rescan_apps(struct scm_fixture *f)
{
	return ipc_server_stereo_camera_rescan_apps(f->mgr);
}

xrt_result_t
scm_app_source(struct scm_fixture *f, uint64_t camera_id, struct xrt_app_share_source_info *out)
{
	return ipc_handle_stereo_camera_get_app_source(&f->ics, camera_id, out);
}

struct xrt_app_share_frame_info
scm_last_app(struct scm_fixture *f)
{
	return f->last_app;
}

/*
 * The fake share tap: what the Windows service compositor will supply.
 */

static int g_tap_attached = 0;

static bool
tap_query(void *ctx, uint32_t client_id, struct xrt_app_share_source_info *io, int64_t *out_last_commit_ns)
{
	(void)ctx;
	(void)client_id;
	io->availability = XRT_APP_SHARE_AVAILABLE;
	io->content_eye_width = 1600;
	io->content_eye_height = 900;
	io->window_x = 10;
	io->window_y = 20;
	io->window_width = 1600;
	io->window_height = 900;
	io->view_count = 4;
	io->active_view_count = 2;
	*out_last_commit_ns = 0;
	return true;
}

static xrt_result_t
tap_attach(void *ctx, uint32_t client_id, uint32_t eye_w, uint32_t eye_h, float fps, void **out_tap)
{
	(void)ctx;
	(void)client_id;
	*out_tap = u_app_share_fake_create(eye_w, eye_h, fps);
	if (*out_tap == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	g_tap_attached++;
	return XRT_SUCCESS;
}

static uint32_t
tap_wait(void *ctx,
         void *tap,
         int64_t timeout_ns,
         struct xrt_plugin_stereo_camera_frame *out,
         struct xrt_app_share_frame_info *info)
{
	(void)ctx;
	struct u_app_share_fake_frame ff;
	if (!u_app_share_fake_next((struct u_app_share_fake *)tap, timeout_ns, &ff)) {
		return XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT;
	}
	out->sequence = ff.sequence;
	out->time_ns = ff.time_ns;
	out->width = ff.width;
	out->height = ff.height;
	out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
	out->planes[0] = ff.planes[0];
	out->planes[1] = ff.planes[1];
	out->pitches[0] = ff.pitches[0];
	out->pitches[1] = ff.pitches[1];
	// A 16:9 source letterboxed nowhere, but report a sub-rect + mono to see it carried.
	info->content_x = 0;
	info->content_y = 8;
	info->content_width = ff.width / 2;
	info->content_height = ff.height - 16;
	info->mono = 1;
	info->content_generation = 3;
	info->zero_disparity_shift_frac = 0.0f;
	info->commit_time_ns = ff.time_ns;
	return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
}

static int g_tap_releases = 0;

static void
tap_release(void *ctx, void *tap)
{
	(void)ctx;
	(void)tap;
	// The contract: never called with the manager lock held. This takes it (a
	// non-recursive mutex): a violation hangs here instead of passing.
	(void)ipc_server_stereo_camera_is_session_locked();
	g_tap_releases++;
}

int
scm_tap_releases(void)
{
	return g_tap_releases;
}

void
scm_apps_changed(struct scm_fixture *f)
{
	ipc_server_stereo_camera_apps_changed(f->mgr);
}

static void
tap_detach(void *ctx, void *tap)
{
	(void)ctx;
	struct u_app_share_fake *f = (struct u_app_share_fake *)tap;
	u_app_share_fake_destroy(&f);
	g_tap_attached--;
}

void
scm_set_tap(bool enabled)
{
	if (!enabled) {
		ipc_server_stereo_camera_set_platform(NULL);
		return;
	}
	struct ipc_server_stereo_camera_platform p;
	memset(&p, 0, sizeof(p));
	p.share_tap_query = tap_query;
	p.share_tap_attach = tap_attach;
	p.share_tap_wait_frame = tap_wait;
	p.share_tap_release_frame = tap_release;
	p.share_tap_detach = tap_detach;
	ipc_server_stereo_camera_set_platform(&p);
}

int
scm_tap_attached(void)
{
	return g_tap_attached;
}

/*
 * ADR-061 arm 2: service links.
 */

void
scm_link_connect(struct scm_fixture *f, uint32_t slot, uint32_t client_id, long pid, uint32_t cls)
{
	volatile struct ipc_client_state *o = &f->server.threads[slot].ics;
	o->server_thread_index = (int)slot;
	o->peer_pid = pid;
	o->client_state.id = client_id;
	o->client_state.client_class = cls;
	o->xs = NULL; // sessionless: the session is in the app process
	o->xc = NULL;
	o->app_share_opt_out = false;
}

xrt_result_t
scm_link_register(struct scm_fixture *f, uint32_t slot, const struct xrt_share_link_registration *reg)
{
	return ipc_handle_service_link_register(&f->server.threads[slot].ics, reg);
}

xrt_result_t
scm_link_poll(struct scm_fixture *f, uint32_t slot, struct xrt_share_link_poll *out)
{
	return ipc_handle_service_link_share_poll(&f->server.threads[slot].ics, out);
}

//! A real, closable stand-in for a shared texture handle (the importer below only closes it).
static xrt_graphics_buffer_handle_t
dummy_buffer_handle(void)
{
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	return CreateEventW(NULL, FALSE, FALSE, NULL);
#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_METAL)
	const uint8_t b = 0;
	return (xrt_graphics_buffer_handle_t)CFDataCreate(NULL, &b, 1);
#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
	return open("/dev/null", O_RDONLY);
#else
	return XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
#endif
}

static xrt_graphics_sync_handle_t
dummy_sync_handle(void)
{
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	return CreateEventW(NULL, FALSE, FALSE, NULL);
#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	return open("/dev/null", O_RDONLY);
#else
	return XRT_GRAPHICS_SYNC_HANDLE_INVALID;
#endif
}

xrt_result_t
scm_link_publish_ring_n(struct scm_fixture *f,
                        uint32_t slot,
                        const struct xrt_share_link_ring_desc *desc,
                        uint32_t texture_count)
{
	xrt_graphics_buffer_handle_t tex[XRT_SHARE_LINK_RING_SLOTS + 1];
	uint32_t n = texture_count > XRT_SHARE_LINK_RING_SLOTS + 1 ? XRT_SHARE_LINK_RING_SLOTS + 1 : texture_count;
	for (uint32_t i = 0; i < n; i++) {
		tex[i] = dummy_buffer_handle();
	}
	// The handler owns the received handles (as the transport hands them over).
	return ipc_handle_service_link_share_publish_ring(&f->server.threads[slot].ics, desc, tex, n);
}

xrt_result_t
scm_link_publish_ring(struct scm_fixture *f, uint32_t slot, const struct xrt_share_link_ring_desc *desc)
{
	return scm_link_publish_ring_n(f, slot, desc, desc->slot_count);
}

xrt_result_t
scm_link_publish_fence(struct scm_fixture *f, uint32_t slot, uint32_t generation)
{
	xrt_graphics_sync_handle_t h = dummy_sync_handle();
	return ipc_handle_service_link_share_publish_fence(&f->server.threads[slot].ics, generation, &h, 1);
}

xrt_result_t
scm_link_frame_ready(struct scm_fixture *f,
                     uint32_t slot,
                     const struct xrt_share_link_frame *frame,
                     struct xrt_share_link_poll *out)
{
	return ipc_handle_service_link_share_frame_ready(&f->server.threads[slot].ics, frame, out);
}

void
scm_link_disconnect(struct scm_fixture *f, uint32_t slot)
{
	volatile struct ipc_client_state *o = &f->server.threads[slot].ics;
	ipc_server_client_stereo_camera_link_release(o);
	ipc_server_client_stereo_camera_release(o);
	o->server_thread_index = -1;
}

struct fake_import
{
	struct u_app_share_fake *gen;
	uint32_t eye_w, eye_h;
};

static int g_link_imports = 0;
static bool g_link_import_fails = false;
static uint32_t g_link_last_tex_count = 0;
static bool g_link_last_had_fence = false;
static int g_link_live = 0;
static uint32_t g_link_last_gen = 0;
static uint32_t g_link_last_slot_w = 0;
static uint8_t g_link_luid[XRT_LUID_SIZE];
static bool g_link_luid_known = false;

static bool
link_adapter_luid(void *ctx, uint8_t out[XRT_LUID_SIZE])
{
	(void)ctx;
	if (!g_link_luid_known) {
		return false;
	}
	memcpy(out, g_link_luid, XRT_LUID_SIZE);
	return true;
}

static xrt_result_t
link_import(void *ctx,
            const struct xrt_share_link_ring_desc *desc,
            const xrt_graphics_buffer_handle_t *textures,
            uint32_t texture_count,
            xrt_graphics_sync_handle_t fence,
            uint32_t eye_w,
            uint32_t eye_h,
            void **out_import)
{
	(void)ctx;
	// The contract: import owns every handle, on success and on failure.
	g_link_last_tex_count = texture_count;
	g_link_last_had_fence = xrt_graphics_sync_handle_is_valid(fence);
	for (uint32_t i = 0; i < texture_count; i++) {
		xrt_graphics_buffer_handle_t h = textures[i];
		u_graphics_buffer_unref(&h);
	}
	u_graphics_sync_unref(&fence);
	if (g_link_import_fails) {
		return XRT_ERROR_ALLOCATION;
	}
	struct fake_import *imp = (struct fake_import *)calloc(1, sizeof(*imp));
	if (imp == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	imp->gen = u_app_share_fake_create(eye_w, eye_h, 1000.0f);
	imp->eye_w = eye_w;
	imp->eye_h = eye_h;
	if (imp->gen == NULL) {
		free(imp);
		return XRT_ERROR_ALLOCATION;
	}
	g_link_imports++;
	g_link_live++;
	g_link_last_gen = desc->generation;
	g_link_last_slot_w = desc->slot_width;
	*out_import = imp;
	return XRT_SUCCESS;
}

static uint32_t
link_convert(void *ctx,
             void *import,
             const struct xrt_share_link_frame *frame,
             struct xrt_plugin_stereo_camera_frame *out,
             struct xrt_app_share_frame_info *info)
{
	(void)ctx;
	struct fake_import *imp = (struct fake_import *)import;
	struct u_app_share_fake_frame ff;
	if (!u_app_share_fake_next(imp->gen, 50ll * 1000 * 1000, &ff)) {
		return XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT;
	}
	out->sequence = ff.sequence;
	out->time_ns = frame->commit_ns;
	out->width = ff.width;
	out->height = ff.height;
	out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
	out->planes[0] = ff.planes[0];
	out->planes[1] = ff.planes[1];
	out->pitches[0] = ff.pitches[0];
	out->pitches[1] = ff.pitches[1];
	info->content_x = 0;
	info->content_y = 0;
	info->content_width = imp->eye_w;
	info->content_height = imp->eye_h;
	info->mono = frame->mono;
	info->content_generation = frame->content_generation;
	info->zero_disparity_shift_frac = frame->zero_disparity_shift_frac;
	info->commit_time_ns = frame->commit_ns;
	return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
}

static void
link_release_frame(void *ctx, void *import)
{
	(void)ctx;
	(void)import;
	// Never called with the manager lock held (this takes it).
	(void)ipc_server_stereo_camera_is_session_locked();
}

static void
link_unimport(void *ctx, void *import)
{
	(void)ctx;
	struct fake_import *imp = (struct fake_import *)import;
	u_app_share_fake_destroy(&imp->gen);
	free(imp);
	g_link_live--;
}

void
scm_set_link_import_fails(bool fails)
{
	g_link_import_fails = fails;
}

uint32_t
scm_link_last_import_texture_count(void)
{
	return g_link_last_tex_count;
}

bool
scm_link_last_import_had_fence(void)
{
	return g_link_last_had_fence;
}

void
scm_set_link_partial_hooks(void)
{
	// An import without an unimport: the manager must refuse the ring hooks whole.
	struct ipc_server_stereo_camera_platform p;
	memset(&p, 0, sizeof(p));
	p.share_link_import = link_import;
	p.share_link_convert = link_convert;
	ipc_server_stereo_camera_set_platform(&p);
}

void
scm_link_register_as(struct scm_fixture *f,
                     uint32_t slot,
                     uint32_t client_id,
                     const struct xrt_share_link_registration *reg,
                     xrt_result_t *out)
{
	f->server.threads[slot].ics.client_state.id = client_id;
	*out = ipc_handle_service_link_register(&f->server.threads[slot].ics, reg);
}

void
scm_set_link_importer(bool enabled, const uint8_t *service_luid)
{
	if (!enabled) {
		ipc_server_stereo_camera_set_platform(NULL);
		return;
	}
	g_link_imports = 0;
	g_link_live = 0;
	g_link_import_fails = false;
	g_link_last_tex_count = 0;
	g_link_last_had_fence = false;
	g_link_last_gen = 0;
	g_link_last_slot_w = 0;
	g_link_luid_known = service_luid != NULL;
	if (service_luid != NULL) {
		memcpy(g_link_luid, service_luid, XRT_LUID_SIZE);
	}
	struct ipc_server_stereo_camera_platform p;
	memset(&p, 0, sizeof(p));
	p.share_link_adapter_luid = link_adapter_luid;
	p.share_link_import = link_import;
	p.share_link_convert = link_convert;
	p.share_link_release_frame = link_release_frame;
	p.share_link_unimport = link_unimport;
	ipc_server_stereo_camera_set_platform(&p);
}

int
scm_link_imports(void)
{
	return g_link_imports;
}

int
scm_link_live_imports(void)
{
	return g_link_live;
}

uint32_t
scm_link_last_import_generation(void)
{
	return g_link_last_gen;
}

uint32_t
scm_link_last_import_slot_width(void)
{
	return g_link_last_slot_w;
}

uint32_t
scm_stop_all(void)
{
	return ipc_server_stereo_camera_stop_all("test");
}

bool
scm_status(uint32_t *out_share_streams, char *out_shares, size_t cap)
{
	struct ipc_server_stereo_camera_status st;
	if (!ipc_server_stereo_camera_get_status(&st)) {
		return false;
	}
	*out_share_streams = st.share_streams;
	snprintf(out_shares, cap, "%s", st.shares);
	return true;
}

bool
scm_refine_offthread(void)
{
	return debug_get_bool_option("DXR_STEREO_CAMERA_REFINE_OFFTHREAD", true);
}

bool
scm_rectify_counts(uint64_t *out_frame_rectifies, uint64_t *out_refine_measures, uint64_t *out_worker_remaps)
{
	struct ipc_server_stereo_camera_status st;
	if (!ipc_server_stereo_camera_get_status(&st)) {
		return false;
	}
	*out_frame_rectifies = st.frame_rectifies;
	*out_refine_measures = st.refine_measures;
	*out_worker_remaps = st.refine_worker_remaps;
	return true;
}


/*
 *
 * Spec v8 fake plug-in (see the header).
 *
 */

static struct
{
	pthread_mutex_t lock;
	struct scm_v8_state st;
	bool refuse_modes;
	uint32_t run_w, run_h; //!< the running mode
	uint8_t *frame;
	uint64_t seq;
	bool still_pending;
	uint32_t still_polls;
	uint8_t *still;
	struct xrt_plugin_stereo_camera_controls ctl;
	double yaw_deg; //!< extrinsic rotation about +y (scm_v8_set_yaw); not reset by create
	// Calibration generation (scm_v8_set_calibration): reset by create.
	bool service_rect;  //!< not NATIVELY_RECTIFIED: the service rectifies it
	bool gen_slot;      //!< the plug-in fills stereo_camera_get_calibration_generation
	double baseline_mm; //!< 0 = 50
	uint32_t calib_gen;
	uint32_t gen_reads;
	// Calibration source (scm_v8_set_calib_source): NOT reset by create.
	uint32_t calib_source;
	bool calib_source_legacy; //!< a plug-in built before the field: never writes it
	// Frame motion (scm_v8_set_motion / scm_v8_set_ramp): NOT reset by create.
	bool ramp;        //!< frames are a horizontal ramp per eye (value = 0.75 x), not the row code
	bool motion_slot; //!< the plug-in fills stereo_camera_get_frame_motion
	struct xrt_plugin_stereo_camera_frame_motion motion;
	uint32_t motion_calls;
} g_v8 = {.lock = PTHREAD_MUTEX_INITIALIZER, .calib_source = XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY};

#define V8_MODES 6
static const struct xrt_plugin_stereo_camera_mode k_v8_modes[V8_MODES] = {
    {sizeof(struct xrt_plugin_stereo_camera_mode), 320, 240, 30.0f,
     XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM | XRT_PLUGIN_STEREO_CAMERA_MODE_STILL},
    {sizeof(struct xrt_plugin_stereo_camera_mode), 160, 120, 30.0f, XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM},
    {sizeof(struct xrt_plugin_stereo_camera_mode), 640, 480, 15.0f,
     XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM | XRT_PLUGIN_STEREO_CAMERA_MODE_STILL},
    // Spec v8 §5.5: the default's horizontal field of view, a centred 16:9 cut: kept.
    // Its rate is not known until it runs (0).
    {sizeof(struct xrt_plugin_stereo_camera_mode), 640, 360, 0.0f, XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM},
    // Relative height 0.25: not a vertical crop / extension the rule allows: dropped.
    {sizeof(struct xrt_plugin_stereo_camera_mode), 640, 120, 30.0f, XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM},
    // A wide 16:9 mode no 4:3 mode covers: 1280x720 + any 4:3 stream has no common mode.
    {sizeof(struct xrt_plugin_stereo_camera_mode), 1280, 720, 30.0f, XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM},
};

static uint32_t
v8_enumerate(struct xrt_plugin_instance *inst, uint32_t capacity, struct xrt_plugin_stereo_camera_info *out)
{
	(void)inst;
	if (capacity >= 1 && out != NULL) {
		snprintf(out->display_name, sizeof(out->display_name), "v8 fake");
		snprintf(out->device_identity, sizeof(out->device_identity), "v8-0001");
		out->flags = XRT_PLUGIN_STEREO_CAMERA_NATIVELY_RECTIFIED | XRT_PLUGIN_STEREO_CAMERA_CALIBRATED |
		             XRT_PLUGIN_STEREO_CAMERA_MONOCHROME;
		pthread_mutex_lock(&g_v8.lock);
		if (g_v8.service_rect) {
			out->flags &= ~XRT_PLUGIN_STEREO_CAMERA_NATIVELY_RECTIFIED;
		}
		pthread_mutex_unlock(&g_v8.lock);
		out->eye_width = 320;
		out->eye_height = 240;
		out->max_frame_rate = 30.0f;
		out->native_format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8;
	}
	return 1;
}

static xrt_result_t
v8_get_calibration(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera_calibration *out)
{
	(void)inst;
	(void)index;
	out->image_width = 320;
	out->image_height = 240;
	for (int e = 0; e < 2; e++) {
		out->k[e][0] = 200.0;
		out->k[e][1] = 200.0;
		out->k[e][2] = 159.5;
		out->k[e][3] = 119.5;
	}
	out->distortion_model = XRT_PLUGIN_STEREO_CAMERA_DISTORTION_NONE;
	// OpenCV x_R = R x_L + T: R about +y by yaw (0 by default), T = (-50, 0, 0) mm.
	pthread_mutex_lock(&g_v8.lock);
	const double a = g_v8.yaw_deg * 3.14159265358979323846 / 180.0;
	const double b = g_v8.baseline_mm > 0.0 ? g_v8.baseline_mm : 50.0;
	const uint32_t source = g_v8.calib_source;
	const bool legacy = g_v8.calib_source_legacy;
	pthread_mutex_unlock(&g_v8.lock);
	if (!legacy) {
		out->source = source;
	}
	out->rotation_right_from_left[0][0] = cos(a);
	out->rotation_right_from_left[0][2] = sin(a);
	out->rotation_right_from_left[1][1] = 1.0;
	out->rotation_right_from_left[2][0] = -sin(a);
	out->rotation_right_from_left[2][2] = cos(a);
	out->translation_right_from_left_mm[0] = -b;
	return XRT_SUCCESS;
}

static uint32_t
v8_get_calibration_generation(struct xrt_plugin_instance *inst, uint32_t index)
{
	(void)inst;
	(void)index;
	pthread_mutex_lock(&g_v8.lock);
	const uint32_t g = g_v8.calib_gen;
	g_v8.gen_reads++;
	pthread_mutex_unlock(&g_v8.lock);
	return g;
}

static xrt_result_t
v8_open(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera **out_cam)
{
	(void)inst;
	(void)index;
	pthread_mutex_lock(&g_v8.lock);
	g_v8.run_w = 320; // a camera opens in mode 0
	g_v8.run_h = 240;
	pthread_mutex_unlock(&g_v8.lock);
	*out_cam = (struct xrt_plugin_stereo_camera *)calloc(1, sizeof(struct xrt_plugin_stereo_camera));
	return *out_cam != NULL ? XRT_SUCCESS : XRT_ERROR_ALLOCATION;
}

static uint32_t
v8_wait_frame(struct xrt_plugin_stereo_camera *cam, int64_t timeout_ns, struct xrt_plugin_stereo_camera_frame *out)
{
	(void)cam;
	(void)timeout_ns;
	os_nanosleep(5 * 1000 * 1000);
	pthread_mutex_lock(&g_v8.lock);
	const uint32_t w = g_v8.run_w, h = g_v8.run_h;
	uint8_t *buf = realloc(g_v8.frame, (size_t)2 * w * h);
	if (buf == NULL) {
		pthread_mutex_unlock(&g_v8.lock);
		return XRT_PLUGIN_STEREO_CAMERA_WAIT_ERROR;
	}
	g_v8.frame = buf;
	// Frame motion: a horizontal ramp, the same in both eyes (value = 0.75 x per
	// eye), so a horizontal shift of one eye's picture reads as a level step.
	for (uint32_t y = 0; g_v8.ramp && y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t v = (uint8_t)(0.75 * x + 0.5);
			buf[(size_t)y * 2 * w + x] = v;
			buf[(size_t)y * 2 * w + w + x] = v;
		}
	}
	// Rows encode where they are in the source frame (crop checks): left half
	// 20 + 100 y / (h - 1), right half 140 + 100 y / (h - 1).
	for (uint32_t y = 0; !g_v8.ramp && y < h; y++) {
		const uint8_t v = (uint8_t)(20.0 + 100.0 * y / (double)(h - 1) + 0.5);
		memset(buf + (size_t)y * 2 * w, v, w);
		memset(buf + (size_t)y * 2 * w + w, (uint8_t)(v + 120), w);
	}
	g_v8.seq++;
	memset(out, 0, sizeof(*out));
	out->sequence = g_v8.seq;
	out->time_ns = (int64_t)os_monotonic_get_ns();
	out->time_is_exposure = true;
	out->width = 2 * w;
	out->height = h;
	out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8;
	out->planes[0] = buf;
	out->pitches[0] = 2 * w;
	pthread_mutex_unlock(&g_v8.lock);
	return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
}

static uint32_t
v8_enumerate_modes(struct xrt_plugin_instance *inst,
                   uint32_t index,
                   uint32_t capacity,
                   struct xrt_plugin_stereo_camera_mode *out)
{
	(void)inst;
	(void)index;
	for (uint32_t i = 0; i < V8_MODES && i < capacity && out != NULL; i++) {
		out[i] = k_v8_modes[i];
	}
	return V8_MODES;
}

static xrt_result_t
v8_set_mode(struct xrt_plugin_stereo_camera *cam, uint32_t mode_index)
{
	(void)cam;
	pthread_mutex_lock(&g_v8.lock);
	g_v8.st.set_mode_calls++;
	xrt_result_t xret = XRT_SUCCESS;
	if (mode_index >= V8_MODES || (g_v8.refuse_modes && mode_index != 0)) {
		xret = XRT_ERROR_INPUT_UNSUPPORTED;
	} else {
		g_v8.st.last_mode_index = mode_index;
		g_v8.run_w = k_v8_modes[mode_index].eye_width;
		g_v8.run_h = k_v8_modes[mode_index].eye_height;
	}
	pthread_mutex_unlock(&g_v8.lock);
	return xret;
}

static xrt_result_t
v8_get_control_caps(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera_control_caps *out)
{
	(void)inst;
	(void)index;
	out->supported_controls = 0xF;
	out->supported_focus_modes = 0x1E;
	out->min_focus_distance_diopters = 5.0f;
	out->default_focus = XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_FIXED; // a pair: a fixed default distance
	out->default_focus_distance_diopters = 0.8f;
	out->focus_distance_calibration = XRT_PLUGIN_STEREO_CAMERA_FOCUS_APPROXIMATE;
	out->exposure_compensation_min_ev = -2.0f;
	out->exposure_compensation_max_ev = 2.0f;
	out->exposure_compensation_step_ev = 0.5f;
	return XRT_SUCCESS;
}

static xrt_result_t
v8_set_controls(struct xrt_plugin_stereo_camera *cam, const struct xrt_plugin_stereo_camera_controls *c)
{
	(void)cam;
	pthread_mutex_lock(&g_v8.lock);
	g_v8.st.controls_calls++;
	g_v8.st.last_controls = *c;
	g_v8.ctl = *c;
	pthread_mutex_unlock(&g_v8.lock);
	return XRT_SUCCESS;
}

static xrt_result_t
v8_get_capture_result(struct xrt_plugin_stereo_camera *cam, struct xrt_plugin_stereo_camera_capture_result *out)
{
	(void)cam;
	pthread_mutex_lock(&g_v8.lock);
	const bool manual = (g_v8.ctl.valid_controls & XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE) != 0;
	out->valid_fields =
	    XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_DISTANCE | XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_STATE;
	out->focus_distance_diopters = manual ? g_v8.ctl.focus_distance_diopters : 0.5f;
	out->focus_state = XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_LOCKED;
	pthread_mutex_unlock(&g_v8.lock);
	return XRT_SUCCESS;
}

static xrt_result_t
v8_request_still(struct xrt_plugin_stereo_camera *cam, const struct xrt_plugin_stereo_camera_still_request *req)
{
	(void)cam;
	pthread_mutex_lock(&g_v8.lock);
	g_v8.st.still_requests++;
	g_v8.st.last_still_w = req->eye_width;
	g_v8.st.last_still_h = req->eye_height;
	g_v8.still_pending = true;
	g_v8.still_polls = 0;
	pthread_mutex_unlock(&g_v8.lock);
	return XRT_SUCCESS;
}

static uint32_t
v8_poll_still(struct xrt_plugin_stereo_camera *cam,
              struct xrt_plugin_stereo_camera_still *out,
              struct xrt_plugin_stereo_camera_capture_result *out_result)
{
	(void)cam;
	pthread_mutex_lock(&g_v8.lock);
	if (!g_v8.still_pending) {
		pthread_mutex_unlock(&g_v8.lock);
		return XRT_PLUGIN_STEREO_CAMERA_STILL_FAILED;
	}
	if (g_v8.still_polls++ < 2) { // a little capture latency
		pthread_mutex_unlock(&g_v8.lock);
		return XRT_PLUGIN_STEREO_CAMERA_STILL_NONE;
	}
	const uint32_t w = g_v8.st.last_still_w, h = g_v8.st.last_still_h;
	free(g_v8.still);
	g_v8.still = (uint8_t *)malloc((size_t)2 * w * h);
	for (uint32_t y = 0; y < h && g_v8.still != NULL; y++) {
		memset(g_v8.still + (size_t)y * 2 * w, 60, w);
		memset(g_v8.still + (size_t)y * 2 * w + w, 180, w);
	}
	out->width = 2 * w;
	out->height = h;
	out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8;
	out->planes[0] = g_v8.still;
	out->pitches[0] = 2 * w;
	out->time_ns = (int64_t)os_monotonic_get_ns();
	out->time_is_exposure = 1;
	out_result->valid_fields = XRT_PLUGIN_STEREO_CAMERA_RESULT_SENSITIVITY;
	out_result->sensitivity_iso = 400;
	out->flags = XRT_PLUGIN_STEREO_CAMERA_STILL_LOSSY_SOURCE; // as a per-lens JPEG would be
	g_v8.still_pending = false;
	pthread_mutex_unlock(&g_v8.lock);
	return g_v8.still != NULL ? XRT_PLUGIN_STEREO_CAMERA_STILL_READY : XRT_PLUGIN_STEREO_CAMERA_STILL_FAILED;
}

static void
v8_release_still(struct xrt_plugin_stereo_camera *cam)
{
	(void)cam;
}

static xrt_result_t
v8_get_frame_motion(struct xrt_plugin_stereo_camera *cam, struct xrt_plugin_stereo_camera_frame_motion *out)
{
	(void)cam;
	if (out->struct_size < sizeof(*out)) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	pthread_mutex_lock(&g_v8.lock);
	struct xrt_plugin_stereo_camera_frame_motion mo = g_v8.motion;
	g_v8.motion_calls++;
	pthread_mutex_unlock(&g_v8.lock);
	mo.struct_size = out->struct_size;
	*out = mo;
	return XRT_SUCCESS;
}

struct scm_fixture *
scm_create_v8_plugin(void)
{
	pthread_mutex_lock(&g_v8.lock);
	memset(&g_v8.st, 0, sizeof(g_v8.st));
	memset(&g_v8.ctl, 0, sizeof(g_v8.ctl));
	g_v8.refuse_modes = false;
	g_v8.still_pending = false;
	g_v8.baseline_mm = 0.0;
	g_v8.calib_gen = 0;
	g_v8.gen_reads = 0;
	const bool gen_slot = g_v8.gen_slot;
	pthread_mutex_unlock(&g_v8.lock);
	memset(&g_fake_iface, 0, sizeof(g_fake_iface));
	g_fake_iface.struct_size = (uint32_t)sizeof(g_fake_iface);
	g_fake_iface.stereo_camera_enumerate = v8_enumerate;
	g_fake_iface.stereo_camera_get_calibration = v8_get_calibration;
	g_fake_iface.stereo_camera_open = v8_open;
	g_fake_iface.stereo_camera_wait_frame = v8_wait_frame;
	g_fake_iface.stereo_camera_release_frame = fake_release_frame;
	g_fake_iface.stereo_camera_close = fake_close;
	g_fake_iface.stereo_camera_enumerate_modes = v8_enumerate_modes;
	g_fake_iface.stereo_camera_set_mode = v8_set_mode;
	g_fake_iface.stereo_camera_get_control_caps = v8_get_control_caps;
	g_fake_iface.stereo_camera_set_controls = v8_set_controls;
	g_fake_iface.stereo_camera_get_capture_result = v8_get_capture_result;
	g_fake_iface.stereo_camera_request_still = v8_request_still;
	g_fake_iface.stereo_camera_poll_still = v8_poll_still;
	g_fake_iface.stereo_camera_release_still = v8_release_still;
	g_fake_iface.stereo_camera_get_calibration_generation = gen_slot ? v8_get_calibration_generation : NULL;
	pthread_mutex_lock(&g_v8.lock);
	g_fake_iface.stereo_camera_get_frame_motion = g_v8.motion_slot ? v8_get_frame_motion : NULL;
	g_v8.motion_calls = 0;
	pthread_mutex_unlock(&g_v8.lock);
	memset(&g_fake_xinst, 0, sizeof(g_fake_xinst));
	g_fake_xinst.get_active_plugin = fake_get_active_plugin;
	return create_with(NULL, &g_fake_xinst, -1, 0);
}

void
scm_v8_set_ramp(bool ramp)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.ramp = ramp;
	pthread_mutex_unlock(&g_v8.lock);
}

void
scm_v8_set_motion(bool slot, const struct xrt_plugin_stereo_camera_frame_motion *motion)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.motion_slot = slot;
	memset(&g_v8.motion, 0, sizeof(g_v8.motion));
	if (motion != NULL) {
		g_v8.motion = *motion;
	}
	pthread_mutex_unlock(&g_v8.lock);
}

uint32_t
scm_v8_motion_calls(void)
{
	pthread_mutex_lock(&g_v8.lock);
	const uint32_t n = g_v8.motion_calls;
	pthread_mutex_unlock(&g_v8.lock);
	return n;
}

void
scm_set_frame_motion_switch(int32_t value)
{
	g_create_frame_motion = value;
}

bool
scm_frame_motion_counts(uint64_t *out_corrected, uint64_t *out_rejected)
{
	struct ipc_server_stereo_camera_status st;
	if (!ipc_server_stereo_camera_get_status(&st)) {
		return false;
	}
	*out_corrected = st.frame_motion_corrected;
	*out_rejected = st.frame_motion_rejected;
	return true;
}

void
scm_v8_set_calib_options(bool service_rectified, bool gen_slot)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.service_rect = service_rectified;
	g_v8.gen_slot = gen_slot;
	pthread_mutex_unlock(&g_v8.lock);
}

void
scm_v8_set_calibration(double baseline_mm, bool bump_generation)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.baseline_mm = baseline_mm;
	if (bump_generation) {
		g_v8.calib_gen++;
	}
	pthread_mutex_unlock(&g_v8.lock);
}

void
scm_v8_set_calib_source(uint32_t source, bool legacy)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.calib_source = source;
	g_v8.calib_source_legacy = legacy;
	pthread_mutex_unlock(&g_v8.lock);
}

uint32_t
scm_v8_calib_gen_reads(void)
{
	pthread_mutex_lock(&g_v8.lock);
	const uint32_t n = g_v8.gen_reads;
	pthread_mutex_unlock(&g_v8.lock);
	return n;
}

void
scm_v8_set_yaw(double deg)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.yaw_deg = deg;
	pthread_mutex_unlock(&g_v8.lock);
}

xrt_result_t
scm_refinement(struct scm_fixture *f, uint64_t camera_id, struct xrt_stereo_camera_refinement *out)
{
	return ipc_handle_stereo_camera_get_refinement(&f->ics, camera_id, out);
}

void
scm_v8_refuse_modes(bool refuse)
{
	pthread_mutex_lock(&g_v8.lock);
	g_v8.refuse_modes = refuse;
	pthread_mutex_unlock(&g_v8.lock);
}

void
scm_v8_get_state(struct scm_v8_state *out)
{
	pthread_mutex_lock(&g_v8.lock);
	*out = g_v8.st;
	pthread_mutex_unlock(&g_v8.lock);
}

xrt_result_t
scm_calibration_mode(struct scm_fixture *f,
                     uint64_t camera_id,
                     uint32_t output,
                     uint32_t eye_w,
                     uint32_t eye_h,
                     struct xrt_stereo_camera_calibration *out)
{
	return ipc_handle_stereo_camera_get_calibration(&f->ics, camera_id, output, eye_w, eye_h, out);
}

xrt_result_t
scm_modes(struct scm_fixture *f, uint64_t camera_id, struct xrt_stereo_camera_mode_list *out)
{
	return ipc_handle_stereo_camera_get_modes(&f->ics, camera_id, out);
}

xrt_result_t
scm_control_caps(struct scm_fixture *f, uint64_t camera_id, struct xrt_stereo_camera_control_caps *out)
{
	return ipc_handle_stereo_camera_get_control_caps(&f->ics, camera_id, out);
}

xrt_result_t
scm_set_controls(struct scm_fixture *f, uint64_t stream_id, const struct xrt_stereo_camera_controls *c)
{
	return ipc_handle_stereo_camera_set_controls(&f->ics, stream_id, c);
}

xrt_result_t
scm_release_controls(struct scm_fixture *f, uint64_t stream_id)
{
	return ipc_handle_stereo_camera_release_controls(&f->ics, stream_id);
}

struct xrt_stereo_camera_capture_result
scm_last_result(struct scm_fixture *f)
{
	return f->last_result;
}

xrt_result_t
scm_stream_stop(struct scm_fixture *f, uint64_t id)
{
	return ipc_handle_stereo_camera_stream_stop(&f->ics, id);
}

xrt_result_t
scm_request_still(struct scm_fixture *f,
                  uint64_t stream_id,
                  const struct xrt_stereo_camera_still_request *req,
                  uint64_t *out_request_id)
{
	return ipc_handle_stereo_camera_request_still(&f->ics, stream_id, req, out_request_id);
}

xrt_result_t
scm_acquire_still(struct scm_fixture *f,
                  uint64_t stream_id,
                  uint64_t request_id,
                  struct xrt_stereo_camera_still_info *out_info,
                  uint8_t *out_pixels,
                  size_t cap)
{
	xrt_shmem_handle_t h = XRT_SHMEM_HANDLE_INVALID;
	uint32_t count = 0;
	xrt_result_t xret =
	    ipc_handle_stereo_camera_acquire_still(&f->ics, stream_id, request_id, out_info, 1, &h, &count);
	if (xret != XRT_SUCCESS || count != 1) {
		return xret != XRT_SUCCESS ? xret : XRT_ERROR_IPC_FAILURE;
	}
	const size_t size = (size_t)out_info->section_size;
	const size_t n = size < cap ? size : cap;
	// The handler hands out the manager's read-only handle: map it read-only.
#ifdef XRT_OS_WINDOWS
	const uint8_t *p = (const uint8_t *)MapViewOfFile(h, FILE_MAP_READ, 0, 0, (SIZE_T)size);
	if (p == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	memcpy(out_pixels, p, n);
	UnmapViewOfFile((LPCVOID)p);
#else
	void *p = mmap(NULL, size, PROT_READ, MAP_SHARED, h, 0);
	if (p == MAP_FAILED) {
		return XRT_ERROR_IPC_FAILURE;
	}
	memcpy(out_pixels, p, n);
	munmap(p, size);
#endif
	return XRT_SUCCESS;
}

void
scm_set_session_locked(bool locked)
{
	ipc_server_stereo_camera_set_session_locked(locked, "test");
}

xrt_result_t
scm_release_still(struct scm_fixture *f, uint64_t stream_id, uint64_t request_id)
{
	return ipc_handle_stereo_camera_release_still(&f->ics, stream_id, request_id);
}


/*
 *
 * Spec v9 §5.10: the fake GPU-frame source and the fake manager ops.
 *
 */

#define GF_MODES 3
#define GF_POOL 24     //!< buffers per eye per set (more than any budget: never starved within it)
#define GF_OUT_MAX 64  //!< outstanding-token table
#define GF_SETS 256    //!< write log, by set id
#define GF_MARGIN_X 8u //!< the eye sits inside its buffer at this offset
#define GF_MARGIN_Y 4u
#define GF_FENCE_BASE 7000
#define GF_FENCE_MAX 8192

static const uint32_t k_gf_modes[GF_MODES][2] = {{320, 240}, {320, 180}, {640, 480}};

struct gf_buffer
{
	uint64_t id; //!< 0 = unused slot
	uint32_t w, h;
	uint8_t *y;
	bool out;    //!< part of a frame the runtime holds
	bool orphan; //!< its set was retired while it was out: freed at its release
	int32_t locks;     //!< CPU locks held now (spec v9 §5.10.5)
	bool free_pending; //!< released (orphan) while locked: freed at the last unlock
};

static struct
{
	pthread_mutex_t lock;
	struct scm_gpu_options o;
	struct scm_gpu_stats st;
	uint32_t mode;
	bool last_wait_gpu; //!< the last wait_frame returned a GPU_PAIR not taken yet
	uint64_t next_token;
	uint64_t next_buffer_id; //!< per set: ids restart with each set (unique within one, §9c)
	uint64_t late_set;       //!< late_frame: the retired set the next take reports
	uint64_t late_token;     //!< the late capture out now (0 = none)
	uint64_t late_wait;      //!< the wait count when it was taken
	uint64_t waits;
	struct
	{
		bool used;
		uint64_t token;
		uint64_t sequence; //!< the wait_frame sequence (= the client's frameIndex)
		struct gf_buffer *buf[2];
		int32_t fence_obj[2]; //!< its acquire fences' objects, -1 = none
	} out[GF_OUT_MAX];
	struct gf_buffer *pool[2][GF_POOL]; //!< the current set's buffers
	uint8_t *cpu_frame;
	uint64_t seq;
	uint64_t writes[GF_SETS];
	int64_t last_write_ns[GF_SETS];
	// Fake fences: fd -> object; object -> signalled.
	struct
	{
		bool open;
		uint32_t obj;
	} fd[GF_FENCE_MAX];
	bool signalled[GF_FENCE_MAX];
	int64_t signal_at_ns[GF_FENCE_MAX]; //!< > 0: the object signals by itself at this time
	uint32_t next_fd, next_obj;
	struct scm_fence_stats fs;
	int32_t buffer_refs;
	pthread_t cam_thread; //!< the thread that last called wait_frame (the camera thread)
	bool cam_thread_set;
	// stepped: frames the test has released and the source has not emitted yet, and
	// the frame count (seq) when the camera thread last came back to wait_frame.
	uint64_t step_credits;
	uint64_t entry_seq;
	int64_t step_t0_ns; //!< stepped: frame k is stamped step_t0_ns + k x frame_ms
} g_gf = {.lock = PTHREAD_MUTEX_INITIALIZER};

//! The gpu fake's default budget (enough for two grants under §5.10.3's revised arithmetic).
#define GF_DEFAULT_BUDGET 16u

// Smooth value noise (the UVC fake's scene, u_stereo_uvc.c): a texture the refinement can match.
static uint32_t
gf_hash(int32_t x, int32_t y)
{
	uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return h ^ (h >> 16);
}

static double
gf_tex(double u, double v)
{
	double fu = floor(u), fv = floor(v);
	int32_t iu = (int32_t)fu, iv = (int32_t)fv;
	double a = u - fu, b = v - fv;
	a = a * a * (3.0 - 2.0 * a);
	b = b * b * (3.0 - 2.0 * b);
	double v00 = (double)(gf_hash(iu, iv) & 0xff), v10 = (double)(gf_hash(iu + 1, iv) & 0xff);
	double v01 = (double)(gf_hash(iu, iv + 1) & 0xff), v11 = (double)(gf_hash(iu + 1, iv + 1) & 0xff);
	double t = v00 + (v10 - v00) * a, bt = v01 + (v11 - v01) * a;
	return 40.0 + (t + (bt - t) * b) * (175.0 / 255.0);
}

uint8_t
scm_gpu_pattern(uint32_t eye, uint32_t x, uint32_t y)
{
	return (uint8_t)((7u * x + 13u * y + 90u * eye) & 255u);
}

/*!
 * The scene both deliveries show, at mode (@p w x @p h): every mode is the
 * same 4:3 field of view at 320 / w scale, a 16:9 mode its centred rows — so
 * a 320x180 frame equals the centred rows of a 320x240 one, pixel for pixel.
 */
static uint8_t
gf_pattern(uint32_t eye, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	const uint32_t full_h = w * 3u / 4u;
	if (g_gf.o.textured) {
		// The scene in eye-normalised coordinates of the 4:3 field; the right
		// eye sees it shifted by a disparity and lowered by textured_dy.
		double u = ((double)x + 0.5) / w;
		double v = ((double)y + (full_h - h) / 2.0 + 0.5) / full_h;
		if (eye == 1) {
			u += 0.04;
			v -= g_gf.o.textured_dy;
		}
		return (uint8_t)(gf_tex(u * 48.0, v * 36.0) + 0.5);
	}
	return scm_gpu_pattern(eye, x * 320u / w, (y + (full_h - h) / 2u) * 320u / w);
}

static void
gf_published(uint32_t *out_w, uint32_t *out_h)
{
	*out_w = k_gf_modes[g_gf.mode][0];
	*out_h = k_gf_modes[g_gf.mode][1];
}

// --- fences (lock held) ---

static int
gf_fd_new_locked(uint32_t obj)
{
	if (g_gf.next_fd >= GF_FENCE_MAX) {
		return -1;
	}
	const uint32_t k = g_gf.next_fd++;
	g_gf.fd[k].open = true;
	g_gf.fd[k].obj = obj;
	g_gf.fs.created++;
	g_gf.fs.open++;
	return GF_FENCE_BASE + (int)k;
}

static bool
gf_fd_valid_locked(int fd)
{
	return fd >= GF_FENCE_BASE && fd < GF_FENCE_BASE + (int)g_gf.next_fd;
}

int
scm_gpu_fence_new(bool signalled)
{
	pthread_mutex_lock(&g_gf.lock);
	const uint32_t obj = g_gf.next_obj++;
	g_gf.signalled[obj % GF_FENCE_MAX] = signalled;
	const int fd = gf_fd_new_locked(obj % GF_FENCE_MAX);
	pthread_mutex_unlock(&g_gf.lock);
	return fd;
}

void
scm_gpu_fence_signal(int fd)
{
	pthread_mutex_lock(&g_gf.lock);
	if (gf_fd_valid_locked(fd)) {
		g_gf.signalled[g_gf.fd[fd - GF_FENCE_BASE].obj] = true;
	}
	pthread_mutex_unlock(&g_gf.lock);
}

void
scm_gpu_fence_stats(struct scm_fence_stats *out)
{
	pthread_mutex_lock(&g_gf.lock);
	*out = g_gf.fs;
	pthread_mutex_unlock(&g_gf.lock);
}

bool
scm_gpu_fence_is_open(int fd)
{
	pthread_mutex_lock(&g_gf.lock);
	const bool open = gf_fd_valid_locked(fd) && g_gf.fd[fd - GF_FENCE_BASE].open;
	pthread_mutex_unlock(&g_gf.lock);
	return open;
}

static int
gf_op_fence_dup(void *ctx, int fd)
{
	(void)ctx;
	pthread_mutex_lock(&g_gf.lock);
	int r = -1;
	if (gf_fd_valid_locked(fd) && g_gf.fd[fd - GF_FENCE_BASE].open) {
		r = gf_fd_new_locked(g_gf.fd[fd - GF_FENCE_BASE].obj);
	}
	pthread_mutex_unlock(&g_gf.lock);
	return r;
}

static void
gf_op_fence_close(void *ctx, int fd)
{
	(void)ctx;
	pthread_mutex_lock(&g_gf.lock);
	if (!gf_fd_valid_locked(fd)) {
		g_gf.fs.unknown_closed++;
	} else if (!g_gf.fd[fd - GF_FENCE_BASE].open) {
		g_gf.fs.double_closed++;
	} else {
		g_gf.fd[fd - GF_FENCE_BASE].open = false;
		g_gf.fs.closed++;
		g_gf.fs.open--;
	}
	pthread_mutex_unlock(&g_gf.lock);
}

static bool
gf_obj_signalled_locked(uint32_t obj)
{
	if (!g_gf.signalled[obj] && g_gf.signal_at_ns[obj] > 0 &&
	    (int64_t)os_monotonic_get_ns() >= g_gf.signal_at_ns[obj]) {
		g_gf.signalled[obj] = true;
	}
	return g_gf.signalled[obj];
}

static int
gf_op_fence_wait(void *ctx, int fd, int32_t timeout_ms)
{
	(void)ctx;
	const int64_t end = (int64_t)os_monotonic_get_ns() + (int64_t)timeout_ms * 1000 * 1000;
	for (;;) {
		pthread_mutex_lock(&g_gf.lock);
		int r = -1;
		if (gf_fd_valid_locked(fd) && g_gf.fd[fd - GF_FENCE_BASE].open) {
			r = gf_obj_signalled_locked(g_gf.fd[fd - GF_FENCE_BASE].obj) ? 1 : 0;
		}
		pthread_mutex_unlock(&g_gf.lock);
		if (r != 0 || (int64_t)os_monotonic_get_ns() >= end) {
			return r;
		}
		os_nanosleep(200 * 1000);
	}
}

static void
gf_op_buffer_acquire(void *ctx, void *buffer)
{
	(void)ctx;
	(void)buffer;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.buffer_refs++;
	pthread_mutex_unlock(&g_gf.lock);
}

static void
gf_op_buffer_release(void *ctx, void *buffer)
{
	(void)ctx;
	(void)buffer;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.buffer_refs--;
	pthread_mutex_unlock(&g_gf.lock);
}

//! §5.10.5: the fake's buffers lock to their Y samples; chroma reads a constant 128.
static const uint8_t k_gf_chroma = 128;

static int
gf_op_buffer_lock(void *ctx, void *buffer, struct ipc_server_stereo_camera_gpu_planes *out)
{
	(void)ctx;
	struct gf_buffer *b = (struct gf_buffer *)buffer;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.st.locks++;
	if (g_gf.o.lock_fails) {
		g_gf.st.lock_failures++;
		pthread_mutex_unlock(&g_gf.lock);
		return -1;
	}
	if (!b->out) {
		g_gf.st.lock_not_out++; // a buffer the source has back (it could be writing it)
	}
	for (uint32_t i = 0; i < GF_OUT_MAX; i++) {
		for (int e = 0; e < 2 && g_gf.out[i].used; e++) {
			if (g_gf.out[i].buf[e] == b && g_gf.out[i].fence_obj[e] >= 0 &&
			    !gf_obj_signalled_locked((uint32_t)g_gf.out[i].fence_obj[e])) {
				g_gf.st.locked_before_fence++; // the capture was not complete yet
			}
		}
	}
	if (g_gf.cam_thread_set && pthread_equal(pthread_self(), g_gf.cam_thread)) {
		g_gf.st.locks_on_camera_thread++;
	}
	b->locks++;
	g_gf.st.locked_now++;
	if (g_gf.st.locked_now > g_gf.st.max_locked) {
		g_gf.st.max_locked = g_gf.st.locked_now;
	}
	out->y = b->y;
	out->u = &k_gf_chroma;
	out->v = &k_gf_chroma;
	out->y_stride = b->w;
	out->uv_stride = 0;
	out->uv_pixel_stride = 0;
	out->width = b->w;
	out->height = b->h;
	pthread_mutex_unlock(&g_gf.lock);
	return 0;
}

static void
gf_op_buffer_unlock(void *ctx, void *buffer)
{
	(void)ctx;
	struct gf_buffer *b = (struct gf_buffer *)buffer;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.st.unlocks++;
	if (b->locks <= 0) {
		g_gf.st.unlock_not_locked++;
	} else {
		b->locks--;
		g_gf.st.locked_now--;
	}
	if (b->locks == 0 && b->free_pending) {
		free(b->y);
		free(b);
	}
	pthread_mutex_unlock(&g_gf.lock);
}

int32_t
scm_gpu_buffer_refs(void)
{
	pthread_mutex_lock(&g_gf.lock);
	const int32_t n = g_gf.buffer_refs;
	pthread_mutex_unlock(&g_gf.lock);
	return n;
}

static struct ipc_server_stereo_camera_gpu_ops g_gf_ops = {
    .platform_has_buffers = true,
    .buffer_acquire = gf_op_buffer_acquire,
    .buffer_release = gf_op_buffer_release,
    .fence_dup = gf_op_fence_dup,
    .fence_close = gf_op_fence_close,
    .fence_wait = gf_op_fence_wait,
    .buffer_lock = gf_op_buffer_lock,
    .buffer_unlock = gf_op_buffer_unlock,
};

// --- the source (lock held) ---

//! A new set: the old set's buffers that are not out are freed; out ones stay with their frame.
static void
gf_new_set_locked(void)
{
	g_gf.st.set++;
	g_gf.next_buffer_id = 0;
	for (int e = 0; e < 2; e++) {
		for (uint32_t i = 0; i < GF_POOL; i++) {
			struct gf_buffer *b = g_gf.pool[e][i];
			if (b != NULL && !b->out) {
				free(b->y);
				free(b);
			} else if (b != NULL) {
				b->orphan = true; // its frame still holds it
			}
			g_gf.pool[e][i] = NULL;
		}
	}
}

static uint32_t
gf_enumerate(struct xrt_plugin_instance *inst, uint32_t capacity, struct xrt_plugin_stereo_camera_info *out)
{
	(void)inst;
	if (capacity >= 1 && out != NULL) {
		snprintf(out->display_name, sizeof(out->display_name), "gpu fake");
		snprintf(out->device_identity, sizeof(out->device_identity), "gpu-0001");
		pthread_mutex_lock(&g_gf.lock);
		out->flags = g_gf.o.cam_flags_set
		                 ? g_gf.o.cam_flags
		                 : (XRT_PLUGIN_STEREO_CAMERA_NATIVELY_RECTIFIED | XRT_PLUGIN_STEREO_CAMERA_CALIBRATED);
		if (g_gf.o.front_rule) {
			out->flags |= XRT_PLUGIN_STEREO_CAMERA_USER_FACING;
		}
		pthread_mutex_unlock(&g_gf.lock);
		out->eye_width = 320;
		out->eye_height = 240;
		out->max_frame_rate = 200.0f;
		out->native_format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
	}
	return 1;
}

static uint32_t
gf_enumerate_modes(struct xrt_plugin_instance *inst,
                   uint32_t index,
                   uint32_t capacity,
                   struct xrt_plugin_stereo_camera_mode *out)
{
	(void)inst;
	(void)index;
	for (uint32_t i = 0; i < GF_MODES && i < capacity && out != NULL; i++) {
		out[i].struct_size = (uint32_t)sizeof(out[i]);
		out[i].eye_width = k_gf_modes[i][0];
		out[i].eye_height = k_gf_modes[i][1];
		out[i].max_frame_rate = 200.0f;
		out[i].flags = XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM;
	}
	return GF_MODES;
}

static xrt_result_t
gf_set_mode(struct xrt_plugin_stereo_camera *cam, uint32_t mode_index)
{
	(void)cam;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.st.set_mode_calls++;
	xrt_result_t xret = XRT_ERROR_INPUT_UNSUPPORTED;
	if (mode_index < GF_MODES) {
		if (mode_index != g_gf.mode && g_gf.st.delivery == 1) {
			gf_new_set_locked(); // §9c: new buffers at a mode switch
		}
		g_gf.mode = mode_index;
		gf_published(&g_gf.st.run_w, &g_gf.st.run_h);
		xret = XRT_SUCCESS;
	}
	pthread_mutex_unlock(&g_gf.lock);
	return xret;
}

static xrt_result_t
gf_open(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera **out_cam)
{
	(void)inst;
	(void)index;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.st.opens++;
	g_gf.st.delivery = 0;
	g_gf.mode = 0;
	gf_published(&g_gf.st.run_w, &g_gf.st.run_h);
	gf_new_set_locked(); // a reopen = new buffers
	g_gf.last_wait_gpu = false;
	pthread_mutex_unlock(&g_gf.lock);
	*out_cam = (struct xrt_plugin_stereo_camera *)calloc(1, sizeof(struct xrt_plugin_stereo_camera));
	return *out_cam != NULL ? XRT_SUCCESS : XRT_ERROR_ALLOCATION;
}

static void
gf_close(struct xrt_plugin_stereo_camera *cam)
{
	pthread_mutex_lock(&g_gf.lock);
	g_gf.st.closes++;
	if (g_gf.st.out > 0) {
		g_gf.st.close_with_out++; // §9c: every GPU frame is given back before close
	}
	pthread_mutex_unlock(&g_gf.lock);
	free(cam);
}

static uint32_t
gf_wait_frame(struct xrt_plugin_stereo_camera *cam, int64_t timeout_ns, struct xrt_plugin_stereo_camera_frame *out)
{
	(void)cam;
	pthread_mutex_lock(&g_gf.lock);
	const uint32_t ms = g_gf.o.frame_ms != 0 ? g_gf.o.frame_ms : 5u;
	if (g_gf.o.stepped) {
		// The camera thread is back: everything it did with the last frame is done.
		g_gf.entry_seq = g_gf.seq;
		// A frame only when the test released one; otherwise a short timeout, so the
		// thread keeps servicing (delivery changes, reclaims) between steps.
		const int64_t give_up =
		    (int64_t)os_monotonic_get_ns() + (timeout_ns < 10000000 ? timeout_ns : 10000000);
		while (g_gf.step_credits == 0) {
			pthread_mutex_unlock(&g_gf.lock);
			if ((int64_t)os_monotonic_get_ns() >= give_up) {
				return XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT;
			}
			os_nanosleep(500 * 1000);
			pthread_mutex_lock(&g_gf.lock);
		}
		g_gf.step_credits--;
	} else {
		pthread_mutex_unlock(&g_gf.lock);
		os_nanosleep((int64_t)ms * 1000 * 1000);
		pthread_mutex_lock(&g_gf.lock);
	}
	g_gf.waits++;
	g_gf.cam_thread = pthread_self();
	g_gf.cam_thread_set = true;
	uint32_t w = 0, h = 0;
	gf_published(&w, &h);
	memset(out, 0, sizeof(*out));
	g_gf.seq++;
	out->sequence = g_gf.seq;
	// stepped: stamps a whole frame period apart whatever the scheduling, so a
	// stream's rate decimation depends on the frame count only.
	out->time_ns =
	    g_gf.o.stepped ? g_gf.step_t0_ns + (int64_t)g_gf.seq * ms * 1000 * 1000 : (int64_t)os_monotonic_get_ns();
	out->time_is_exposure = true;
	out->width = 2 * w;
	out->height = h;
	g_gf.st.emitted++;
	if (g_gf.st.delivery == 1) {
		out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR;
		g_gf.last_wait_gpu = true;
		g_gf.st.gpu_emitted++;
		pthread_mutex_unlock(&g_gf.lock);
		return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
	}
	g_gf.last_wait_gpu = false;
	const size_t y_size = (size_t)2 * w * h;
	uint8_t *buf = (uint8_t *)realloc(g_gf.cpu_frame, y_size + y_size / 2);
	if (buf == NULL) {
		pthread_mutex_unlock(&g_gf.lock);
		return XRT_PLUGIN_STEREO_CAMERA_WAIT_ERROR;
	}
	g_gf.cpu_frame = buf;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < 2 * w; x++) {
			buf[(size_t)y * 2 * w + x] = gf_pattern(x >= w ? 1u : 0u, x % w, y, w, h);
		}
	}
	memset(buf + y_size, 128, y_size / 2);
	out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
	out->planes[0] = buf;
	out->planes[1] = buf + y_size;
	out->pitches[0] = 2 * w;
	out->pitches[1] = 2 * w;
	pthread_mutex_unlock(&g_gf.lock);
	return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
}

static void
gf_release_frame(struct xrt_plugin_stereo_camera *cam)
{
	(void)cam;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.last_wait_gpu = false;
	pthread_mutex_unlock(&g_gf.lock);
}

static xrt_result_t
gf_get_gpu_caps(struct xrt_plugin_instance *inst, uint32_t index, struct xrt_plugin_stereo_camera_gpu_caps *out)
{
	(void)inst;
	(void)index;
	pthread_mutex_lock(&g_gf.lock);
	out->flags = g_gf.o.gpu_flags_set ? g_gf.o.gpu_flags : XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS;
	if (g_gf.o.mappable) {
		out->flags |= XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE;
	}
	out->max_frames_out = g_gf.o.max_frames_out != 0 ? g_gf.o.max_frames_out : GF_DEFAULT_BUDGET;
	pthread_mutex_unlock(&g_gf.lock);
	return XRT_SUCCESS;
}

static xrt_result_t
gf_set_delivery(struct xrt_plugin_stereo_camera *cam, uint32_t delivery, uint32_t flags)
{
	(void)cam;
	pthread_mutex_lock(&g_gf.lock);
	g_gf.st.set_delivery_calls++;
	if (delivery == XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU && g_gf.o.refuse_delivery) {
		pthread_mutex_unlock(&g_gf.lock);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	if ((flags & XRT_PLUGIN_STEREO_CAMERA_DELIVERY_NEW_BUFFER_SET) != 0) {
		g_gf.st.new_set_calls++;
	}
	if (delivery != g_gf.st.delivery || (flags & XRT_PLUGIN_STEREO_CAMERA_DELIVERY_NEW_BUFFER_SET) != 0) {
		if (g_gf.o.late_frame && g_gf.st.delivery == 1u && delivery == XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU) {
			g_gf.late_set = g_gf.st.set;
		}
		gf_new_set_locked(); // any change of delivery retires the set (§9c)
	}
	g_gf.st.delivery = delivery == XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU ? 1u : 0u;
	pthread_mutex_unlock(&g_gf.lock);
	return XRT_SUCCESS;
}

//! A free buffer of the current set for an eye of @p w x @p h before the turn (lock held).
static struct gf_buffer *
gf_pick_locked(int eye, uint32_t w, uint32_t h)
{
	for (uint32_t i = 0; i < GF_POOL; i++) {
		struct gf_buffer *b = g_gf.pool[eye][i];
		if (b != NULL && !b->out && b->w == w + 2 * GF_MARGIN_X && b->h == h + 2 * GF_MARGIN_Y) {
			return b;
		}
	}
	for (uint32_t i = 0; i < GF_POOL; i++) {
		if (g_gf.pool[eye][i] == NULL) {
			struct gf_buffer *b = (struct gf_buffer *)calloc(1, sizeof(*b));
			g_gf.pool[eye][i] = b;
			b->id = ++g_gf.next_buffer_id;
			b->w = w + 2 * GF_MARGIN_X;
			b->h = h + 2 * GF_MARGIN_Y;
			b->y = (uint8_t *)calloc((size_t)b->w * b->h, 1);
			return b;
		}
	}
	return NULL;
}

static xrt_result_t
gf_take_gpu_frame(struct xrt_plugin_stereo_camera *cam, struct xrt_plugin_stereo_camera_gpu_frame *out)
{
	(void)cam;
	pthread_mutex_lock(&g_gf.lock);
	if (!g_gf.last_wait_gpu) {
		g_gf.st.take_without_wait++;
		pthread_mutex_unlock(&g_gf.lock);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	const uint32_t budget = g_gf.o.max_frames_out != 0 ? g_gf.o.max_frames_out : GF_DEFAULT_BUDGET;
	if (g_gf.st.out >= budget) {
		g_gf.st.out_over_budget++;
	}
	uint32_t few = 0, feh = 0;
	gf_published(&few, &feh);
	const uint32_t rot = g_gf.o.rotation;
	const bool turned = rot == 90 || rot == 270;
	const uint32_t w = turned ? feh : few, h = turned ? few : feh; // the eye before the turn
	int32_t slot = -1;
	for (int32_t i = 0; i < GF_OUT_MAX && slot < 0; i++) {
		if (!g_gf.out[i].used) {
			slot = i;
		}
	}
	struct gf_buffer *b[2] = {gf_pick_locked(0, w, h), gf_pick_locked(1, w, h)};
	int32_t fobj[2] = {-1, -1};
	if (slot < 0 || b[0] == NULL || b[1] == NULL) {
		g_gf.st.starved++;
		pthread_mutex_unlock(&g_gf.lock);
		return XRT_ERROR_ALLOCATION;
	}
	for (int e = 0; e < 2; e++) {
		if (b[e]->out) {
			g_gf.st.held_written++;
		}
		// Write the eye before the turn: pre-turn (u, v) lands at (x, y) after a
		// clockwise turn by rot, and takes the published pattern there.
		for (uint32_t v = 0; v < h; v++) {
			for (uint32_t u = 0; u < w; u++) {
				uint32_t x = u, y = v;
				switch (rot) {
				case 90: x = h - 1 - v, y = u; break;
				case 180: x = w - 1 - u, y = h - 1 - v; break;
				case 270: x = v, y = w - 1 - u; break;
				default: break;
				}
				b[e]->y[(size_t)(v + GF_MARGIN_Y) * b[e]->w + u + GF_MARGIN_X] =
				    gf_pattern((uint32_t)e, x, y, few, feh);
			}
		}
		b[e]->out = true;
		out->buffer[e] = b[e];
		out->buffer_id[e] = b[e]->id;
		out->eye_rect[e][0] = GF_MARGIN_X;
		out->eye_rect[e][1] = GF_MARGIN_Y;
		out->eye_rect[e][2] = w;
		out->eye_rect[e][3] = h;
		out->acquire_fence[e] = -1;
		fobj[e] = -1;
		if (g_gf.o.fences) {
			const uint32_t obj = g_gf.next_obj++ % GF_FENCE_MAX;
			// acquire_fence_ms: the capture completes that long after the take.
			g_gf.signalled[obj] = g_gf.o.acquire_fence_ms == 0;
			g_gf.signal_at_ns[obj] =
			    g_gf.o.acquire_fence_ms == 0
			        ? 0
			        : (int64_t)os_monotonic_get_ns() + (int64_t)g_gf.o.acquire_fence_ms * 1000 * 1000;
			out->acquire_fence[e] = gf_fd_new_locked(obj);
			fobj[e] = (int32_t)obj;
		}
	}
	const uint64_t set = g_gf.st.set;
	if (set < GF_SETS) {
		g_gf.writes[set]++;
		g_gf.last_write_ns[set] = (int64_t)os_monotonic_get_ns();
	}
	out->buffer_set = set;
	if (g_gf.late_set != 0) {
		out->buffer_set = g_gf.late_set; // a capture of the retired set, landing late
		g_gf.late_set = 0;
		g_gf.st.late_frames++;
		g_gf.st.late_sequence = g_gf.seq;
	}
	out->eye_rotation = rot;
	out->flags = g_gf.o.mappable ? XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE : 0u;
	out->ycbcr_model = 1; // BT.601
	out->ycbcr_range = 1; // full
	out->token = ++g_gf.next_token;
	g_gf.out[slot].used = true;
	g_gf.out[slot].token = out->token;
	g_gf.out[slot].sequence = g_gf.seq;
	if (out->buffer_set != set) {
		g_gf.late_token = out->token;
		g_gf.late_wait = g_gf.waits;
	}
	g_gf.out[slot].buf[0] = b[0];
	g_gf.out[slot].buf[1] = b[1];
	g_gf.out[slot].fence_obj[0] = fobj[0];
	g_gf.out[slot].fence_obj[1] = fobj[1];
	g_gf.st.takes++;
	g_gf.st.out++;
	if (g_gf.st.out > g_gf.st.max_out_seen) {
		g_gf.st.max_out_seen = g_gf.st.out;
	}
	g_gf.last_wait_gpu = false;
	pthread_mutex_unlock(&g_gf.lock);
	return XRT_SUCCESS;
}

static void
gf_release_gpu_frame(struct xrt_plugin_stereo_camera *cam, uint64_t token)
{
	(void)cam;
	pthread_mutex_lock(&g_gf.lock);
	bool found = false;
	for (uint32_t i = 0; i < GF_OUT_MAX && !found; i++) {
		if (g_gf.out[i].used && g_gf.out[i].token == token) {
			found = true;
			if (token == g_gf.late_token) {
				if (g_gf.waits != g_gf.late_wait) {
					g_gf.st.late_held_past_wait++;
				}
				g_gf.late_token = 0;
			}
			for (int e = 0; e < 2; e++) {
				struct gf_buffer *b = g_gf.out[i].buf[e];
				b->out = false;
				if (b->locks > 0) {
					g_gf.st.released_while_locked++;
				}
				if (b->orphan && b->locks > 0) {
					b->free_pending = true; // a buffer of a retired set goes with its last unlock
				} else if (b->orphan) {         // a buffer of a retired set goes with its last frame
					free(b->y);
					free(b);
				}
			}
			memset(&g_gf.out[i], 0, sizeof(g_gf.out[i]));
			g_gf.st.out--;
			g_gf.st.releases++;
		}
	}
	if (!found) {
		if (token != 0 && token <= g_gf.next_token) {
			g_gf.st.double_releases++;
		} else {
			g_gf.st.unknown_releases++;
		}
	}
	pthread_mutex_unlock(&g_gf.lock);
}

bool
scm_gpu_step(uint32_t n, int32_t timeout_ms)
{
	pthread_mutex_lock(&g_gf.lock);
	const uint64_t target = g_gf.seq + g_gf.step_credits + n;
	g_gf.step_credits += n;
	pthread_mutex_unlock(&g_gf.lock);
	const int64_t end = (int64_t)os_monotonic_get_ns() + (int64_t)timeout_ms * 1000 * 1000;
	for (;;) {
		pthread_mutex_lock(&g_gf.lock);
		const bool done = g_gf.entry_seq >= target;
		pthread_mutex_unlock(&g_gf.lock);
		if (done) {
			return true;
		}
		if ((int64_t)os_monotonic_get_ns() >= end) {
			return false;
		}
		os_nanosleep(500 * 1000);
	}
}

void
scm_gpu_get_stats(struct scm_gpu_stats *out)
{
	pthread_mutex_lock(&g_gf.lock);
	*out = g_gf.st;
	pthread_mutex_unlock(&g_gf.lock);
}

uint64_t
scm_gpu_set_writes(uint64_t set, int64_t *out_last_ns)
{
	pthread_mutex_lock(&g_gf.lock);
	const uint64_t n = set < GF_SETS ? g_gf.writes[set] : 0;
	if (out_last_ns != NULL) {
		*out_last_ns = set < GF_SETS ? g_gf.last_write_ns[set] : 0;
	}
	pthread_mutex_unlock(&g_gf.lock);
	return n;
}

bool
scm_gpu_buffer_y(const void *buffer, uint32_t *out_w, uint32_t *out_h, uint8_t *out, size_t cap)
{
	pthread_mutex_lock(&g_gf.lock);
	const struct gf_buffer *b = (const struct gf_buffer *)buffer;
	bool ok = false;
	for (int e = 0; e < 2 && !ok; e++) {
		for (uint32_t i = 0; i < GF_POOL && !ok; i++) {
			ok = g_gf.pool[e][i] == b;
		}
		for (uint32_t i = 0; i < GF_OUT_MAX && !ok; i++) {
			ok = g_gf.out[i].used && g_gf.out[i].buf[e] == b;
		}
	}
	if (ok && (size_t)b->w * b->h <= cap) {
		*out_w = b->w;
		*out_h = b->h;
		memcpy(out, b->y, (size_t)b->w * b->h);
	} else {
		ok = false;
	}
	pthread_mutex_unlock(&g_gf.lock);
	return ok;
}

static bool
gf_peer_subject(void *ctx, long pid, long uid, char *out, size_t cap)
{
	(void)ctx;
	(void)uid;
#ifdef XRT_OS_WINDOWS
	const long me = (long)GetCurrentProcessId();
#else
	const long me = (long)getpid();
#endif
	snprintf(out, cap, "%s", pid == me ? "app-a" : "app-b");
	return true;
}

struct scm_fixture *
scm_create_gpu(const struct scm_gpu_options *o)
{
	if (g_gf_live != NULL) {
		// A case that failed a REQUIRE never reached its scm_destroy: its manager's
		// camera thread still drives this one fake. Tear it down before the reset,
		// or it takes, holds and counts frames in every case that follows.
		fprintf(stderr, "scm_create_gpu: reaping a GPU fixture a failed case leaked\n");
		scm_destroy(g_gf_live);
	}
	pthread_mutex_lock(&g_gf.lock);
	for (uint32_t i = 0; i < GF_OUT_MAX; i++) {
		for (int e = 0; e < 2 && g_gf.out[i].used; e++) {
			if (g_gf.out[i].buf[e]->orphan) {
				free(g_gf.out[i].buf[e]->y);
				free(g_gf.out[i].buf[e]);
			}
		}
	}
	for (int e = 0; e < 2; e++) {
		for (uint32_t i = 0; i < GF_POOL; i++) {
			if (g_gf.pool[e][i] != NULL) {
				free(g_gf.pool[e][i]->y);
				free(g_gf.pool[e][i]);
			}
		}
	}
	free(g_gf.cpu_frame);
	{
		pthread_mutex_t keep = g_gf.lock;
		memset(&g_gf, 0, sizeof(g_gf));
		g_gf.lock = keep;
	}
	g_gf.o = *o;
	g_gf.step_t0_ns = (int64_t)os_monotonic_get_ns();
	pthread_mutex_unlock(&g_gf.lock);

	memset(&g_fake_iface, 0, sizeof(g_fake_iface));
	g_fake_iface.struct_size = (uint32_t)sizeof(g_fake_iface);
	g_fake_iface.stereo_camera_enumerate = gf_enumerate;
	g_fake_iface.stereo_camera_get_calibration = v8_get_calibration;
	g_fake_iface.stereo_camera_open = gf_open;
	g_fake_iface.stereo_camera_wait_frame = gf_wait_frame;
	g_fake_iface.stereo_camera_release_frame = gf_release_frame;
	g_fake_iface.stereo_camera_close = gf_close;
	g_fake_iface.stereo_camera_enumerate_modes = gf_enumerate_modes;
	g_fake_iface.stereo_camera_set_mode = gf_set_mode;
	g_fake_iface.stereo_camera_get_gpu_caps = gf_get_gpu_caps;
	g_fake_iface.stereo_camera_set_delivery = gf_set_delivery;
	g_fake_iface.stereo_camera_take_gpu_frame = gf_take_gpu_frame;
	g_fake_iface.stereo_camera_release_gpu_frame = gf_release_gpu_frame;
	if (o->no_slots) {
		// A plug-in built before the §9c slots: its struct ends before them.
		g_fake_iface.struct_size = (uint32_t)offsetof(struct xrt_plugin_iface, stereo_camera_get_gpu_caps);
	}
	memset(&g_fake_xinst, 0, sizeof(g_fake_xinst));
	g_fake_xinst.get_active_plugin = fake_get_active_plugin;

	struct ipc_server_stereo_camera_platform p;
	memset(&p, 0, sizeof(p));
	p.peer_subject = gf_peer_subject;
	if (o->front_rule) {
		p.user_facing_requires_presenting = true;
		p.consumer_foreground = scm_consumer_foreground;
		g_scm_foreground = false;
	}
	ipc_server_stereo_camera_set_platform(&p);

	g_gf_ops.platform_has_buffers = !o->no_platform;
	g_create_gpu_buffers = o->kill_switch < 0 ? -1 : 1;
	g_create_gpu_ops = &g_gf_ops;
	struct scm_fixture *f = create_with(NULL, &g_fake_xinst, -1, 0);
	g_create_gpu_buffers = 0;
	g_create_gpu_ops = NULL;
	if (f != NULL) {
		f->gpu_platform = true;
		g_gf_live = f;
	}
	return f;
}

static volatile struct ipc_client_state *
gf_ics(struct scm_fixture *f, int client)
{
	return client == 0 ? &f->ics : &f->ics2;
}

xrt_result_t
scm_c_stream_create(struct scm_fixture *f,
                    int client,
                    const struct xrt_stereo_camera_stream_request *req,
                    uint64_t *out_id)
{
	return ipc_handle_stereo_camera_stream_create(gf_ics(f, client), req, out_id);
}

xrt_result_t
scm_c_stream_start(struct scm_fixture *f, int client, uint64_t id)
{
	return ipc_handle_stereo_camera_stream_start(gf_ics(f, client), id);
}

xrt_result_t
scm_c_stream_stop(struct scm_fixture *f, int client, uint64_t id)
{
	return ipc_handle_stereo_camera_stream_stop(gf_ics(f, client), id);
}

xrt_result_t
scm_c_stream_destroy(struct scm_fixture *f, int client, uint64_t id)
{
	return ipc_handle_stereo_camera_stream_destroy(gf_ics(f, client), id);
}

void
scm_c_disconnect(struct scm_fixture *f, int client)
{
	ipc_server_client_stereo_camera_release(gf_ics(f, client));
}

xrt_result_t
scm_c_layout(struct scm_fixture *f,
             int client,
             uint64_t id,
             struct xrt_stereo_camera_stream_layout *out,
             uint32_t *out_section_count)
{
	xrt_shmem_handle_t h = XRT_SHMEM_HANDLE_INVALID;
	*out_section_count = 0;
	return ipc_handle_stereo_camera_stream_get_section(gf_ics(f, client), id, out, 1, &h, out_section_count);
}

xrt_result_t
scm_c_wake(struct scm_fixture *f, int client, uint64_t id, uint32_t *out_count)
{
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	*out_count = 0;
	return ipc_handle_stereo_camera_stream_get_wake(gf_ics(f, client), id, 1, &h, out_count);
}

uint32_t
scm_c_wake_drain(struct scm_fixture *f, int client, uint64_t id)
{
	xrt_graphics_sync_handle_t h = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	uint32_t n = 0;
	if (ipc_handle_stereo_camera_stream_get_wake(gf_ics(f, client), id, 1, &h, &n) != XRT_SUCCESS || n == 0) {
		return 0;
	}
#ifdef XRT_OS_WINDOWS
	if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0) {
		return 0;
	}
	ResetEvent(h);
	return 1;
#else
	uint32_t got = 0;
	char b[64];
	ssize_t r;
	while ((r = read(h, b, sizeof(b))) > 0) { // non-blocking: the manager made it so
		got += (uint32_t)r;
	}
	return got;
#endif
}

xrt_result_t
scm_c_ring_acquire(
    struct scm_fixture *f, int client, uint64_t id, bool *out_ready, struct xrt_stereo_camera_frame_info *out_frame)
{
	struct xrt_app_share_frame_info app;
	struct xrt_stereo_camera_capture_result res;
	return ipc_handle_stereo_camera_acquire(gf_ics(f, client), id, out_ready, out_frame, &app, &res);
}

xrt_result_t
scm_c_gpu_acquire(struct scm_fixture *f,
                  int client,
                  uint64_t id,
                  bool *out_ready,
                  struct xrt_stereo_camera_frame_info *out_frame,
                  struct xrt_stereo_camera_gpu_frame_info *out_gpu,
                  void *out_buffers[2],
                  uint32_t *out_buffer_count)
{
	struct xrt_stereo_camera_capture_result res;
	return ipc_server_stereo_camera_gpu_acquire(gf_ics(f, client), id, out_ready, out_frame, out_gpu, &res,
	                                            out_buffers, out_buffer_count);
}

xrt_result_t
scm_c_gpu_fences(struct scm_fixture *f,
                 int client,
                 uint64_t id,
                 uint64_t frame_index,
                 uint32_t *out_mask,
                 int out_fds[2],
                 uint32_t *out_count)
{
	return ipc_server_stereo_camera_gpu_fences(gf_ics(f, client), id, frame_index, out_mask, out_fds, out_count);
}

xrt_result_t
scm_c_gpu_release(struct scm_fixture *f, int client, uint64_t id, uint64_t frame_index, int fd)
{
	return ipc_server_stereo_camera_gpu_release(gf_ics(f, client), id, frame_index, fd);
}

bool
scm_c_poll_event(struct scm_fixture *f, int client, struct xrt_stereo_camera_event *out)
{
	bool has = false;
	ipc_handle_stereo_camera_poll_event(gf_ics(f, client), &has, out);
	return has;
}

xrt_result_t
scm_c_properties(struct scm_fixture *f, int client, uint32_t index, struct xrt_stereo_camera_properties *out)
{
	return ipc_handle_stereo_camera_get_properties(gf_ics(f, client), index, out);
}

bool
scm_gpu_frame_out(uint64_t frame_index)
{
	pthread_mutex_lock(&g_gf.lock);
	bool out = false;
	for (uint32_t i = 0; i < GF_OUT_MAX && !out; i++) {
		out = g_gf.out[i].used && g_gf.out[i].sequence == frame_index;
	}
	pthread_mutex_unlock(&g_gf.lock);
	return out;
}
