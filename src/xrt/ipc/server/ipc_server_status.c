// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The service's display status snapshot + generation counters
 *         (ADR-051 D3, display dashboard phase 2).
 *
 * The service owns ONE @ref xrt_status_snapshot and three counters (the
 * third, `conversion`, is ADR-053's: the conversion status source's generation
 * plus local bumps; see `ipc_server_set_conv_status_source`):
 *
 *  - `topology` — screens and plug-ins. Bumped by the world-event re-probe
 *    (`WM_DISPLAYCHANGE` / `WM_DEVICECHANGE` through the re-probe worker), and
 *    whenever the screen list or the plug-ins' load / platform state / vendor
 *    change counters read differently from the last status read.
 *  - `status` — everything else. Bumped on client connect / disconnect, and
 *    whenever the cheap live facts (client list + session flags, presenter,
 *    lease, window, segment-table generation, window-handle owner, each bound
 *    DP's backend state and `is_tracking`, the mode) read differently; plus a
 *    2 s floor that rebuilds the snapshot and bumps only if its content moved
 *    (integrity counters, plug-in hints, anything without its own event).
 *
 * Everything but the connect / disconnect / re-probe bumps is evaluated when a
 * DIAG consumer reads (`system_get_status_*`), on that consumer's IPC thread:
 * no consumer, no work (ADR-051 D5.2 "the service rebuilds nothing for
 * nobody"), and nothing on the 20 Hz main loop or the render thread. The
 * snapshot itself is rebuilt lazily — on the first piece fetched after a
 * counter moved — never per bump, never per frame. Nothing here logs.
 *
 * The rows only `targets/common` can fill (runtime, plug-ins, screens) come
 * from the status provider the service target registers
 * (`target_status_snapshot_build_service`); this file gathers the live facts
 * it merges.
 *
 * Locks: `lock` (this module; held across a read) -> `global_state.lock`
 * (briefly, for the slot table) and -> the service compositor's render mutex
 * (per client, inside `comp_d3d11_service_get_client_status`); on the
 * desktop-Linux service -> comp_multi's `list_and_timing_lock` and the
 * workspace registry's leaf lock, one after the other, never nested (inside
 * `multi_compositor_status_*`). The counters
 * have their own leaf `counter_lock` so the connect / disconnect / re-probe
 * paths can bump them while holding anything.
 *
 * @ingroup ipc_server
 */

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_display_status.h"
#include "xrt/xrt_input_selection.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_system.h"

#include "os/os_threading.h"
#include "os/os_time.h"
#include "util/u_rendering_modes.h"
#include "util/u_screen_modes.h"
#include "util/u_file_logging.h"
#include "util/u_git_tag.h"
#include "util/u_misc.h"
#include "util/u_pretty_print.h"
#include "util/u_status_snapshot.h"
#include "util/u_time.h"
#include "util/u_window_visibility.h"

#include "shared/ipc_protocol.h"
#include "server/ipc_server.h"

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
#include "d3d11_service/comp_d3d11_service.h"
#endif

// The service's own pid (os_process is not built on Android).
#ifdef XRT_OS_WINDOWS
#include <process.h>
#define STATUS_SELF_PID() ((int64_t)_getpid())
#else
#include <unistd.h>
#define STATUS_SELF_PID() ((int64_t)getpid())
#endif

// COMP_MULTI_SHARED_SURFACE (header-only, safe everywhere): the desktop-Linux
// service composites every client into the null + comp_multi shared surface.
#include "multi/comp_multi_interface.h"
#if defined(COMP_MULTI_SHARED_SURFACE) && defined(XRT_OS_LINUX_DESKTOP)
//! The desktop-Linux arm of the live rows (comp_multi status reads).
#define STATUS_HAVE_COMP_MULTI_ARM
#include "multi/comp_multi_private.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


//! The 2 s floor: a missed event costs at most this (ADR-051 D5.3).
#define STATUS_FLOOR_NS ((uint64_t)2 * U_TIME_1S_IN_NS)
//! Plug-in state / vendor change counters are sampled at most this often.
#define STATUS_CHANGE_KEY_PERIOD_NS ((uint64_t)U_TIME_1S_IN_NS)

//! One bound DP's not-tracking clock (TRACKER_DOWN needs "for more than 5 s").
struct status_nt_entry
{
	bool used;
	bool seen;
	uint32_t client_id;
	uint32_t kind;
	uint64_t screen_id;
	uint64_t since_ns;
};

struct ipc_server_status
{
	//! Held across a whole status read (gather, compare, build).
	struct os_mutex lock;

	//! Leaf lock for the two counters only.
	struct os_mutex counter_lock;
	uint64_t topology;
	uint64_t status;
	uint64_t conversion; //!< local bumps; the source's generation is added on read

	// Last read's keys (under @ref lock).
	bool have_keys;
	uint64_t live_key;
	uint64_t topology_key;
	uint64_t change_key;
	uint64_t change_key_ns;
	uint64_t floor_ns;

	// The cached snapshot and what it was built at.
	struct xrt_status_snapshot *snap;
	struct xrt_status_snapshot *scratch;
	bool built_valid;
	struct xrt_status_generation built;
	//! Raw segment tables, same order as `snap->clients`.
	struct xrt_segment_metrics metrics[XRT_STATUS_MAX_CLIENTS];

	// Scratch for one read (heap: tens of KB).
	struct xrt_status_live *live;
	struct xrt_segment_metrics live_metrics[XRT_STATUS_MAX_CLIENTS];
	struct ipc_service_health *health;
	struct xrt_screen_list *screens;
	struct xrt_dp_factory_registry *reg;

	struct status_nt_entry nt[XRT_STATUS_MAX_LIVE_DPS];

	//! When the status state came up (= the service's IPC server), Unix seconds.
	int64_t start_unix_s;

	/*
	 * The failure ring (leaf lock: taken under @ref lock by the gather, alone
	 * by the client threads that record).
	 */
	struct os_mutex fail_lock;
	struct xrt_status_failure ring[XRT_STATUS_MAX_RECENT_FAILURES];
	uint32_t ring_head;  //!< Next slot to write.
	uint32_t ring_count; //!< Valid rows.
	//! Each client's last failure, by client id (ids are never reused).
	struct
	{
		uint32_t id;
		struct xrt_status_failure f;
	} last[XRT_STATUS_MAX_CLIENTS];
};

static struct ipc_server_status_provider g_provider;
static struct ipc_server_conv_status_source g_conv_source;


/*
 *
 * Provider + lifecycle.
 *
 */

void
ipc_server_set_status_provider(const struct ipc_server_status_provider *provider)
{
	if (provider == NULL) {
		memset(&g_provider, 0, sizeof(g_provider));
	} else {
		g_provider = *provider;
	}
}

void
ipc_server_set_conv_status_source(const struct ipc_server_conv_status_source *source)
{
	if (source == NULL) {
		memset(&g_conv_source, 0, sizeof(g_conv_source));
	} else {
		g_conv_source = *source;
	}
}

void
ipc_server_status_init(struct ipc_server *s)
{
	struct ipc_server_status *st = U_TYPED_CALLOC(struct ipc_server_status);
	if (st == NULL) {
		return;
	}
	st->snap = U_TYPED_CALLOC(struct xrt_status_snapshot);
	st->scratch = U_TYPED_CALLOC(struct xrt_status_snapshot);
	st->live = U_TYPED_CALLOC(struct xrt_status_live);
	st->health = U_TYPED_CALLOC(struct ipc_service_health);
	st->screens = U_TYPED_CALLOC(struct xrt_screen_list);
	st->reg = U_TYPED_CALLOC(struct xrt_dp_factory_registry);
	if (st->snap == NULL || st->scratch == NULL || st->live == NULL || st->health == NULL || st->screens == NULL ||
	    st->reg == NULL || os_mutex_init(&st->lock) != 0) {
		goto fail;
	}
	if (os_mutex_init(&st->counter_lock) != 0) {
		os_mutex_destroy(&st->lock);
		goto fail;
	}
	if (os_mutex_init(&st->fail_lock) != 0) {
		os_mutex_destroy(&st->counter_lock);
		os_mutex_destroy(&st->lock);
		goto fail;
	}
	st->start_unix_s = os_realtime_get_ns() / (int64_t)U_TIME_1S_IN_NS;
	// Start at 1: a consumer may treat 0/0 as "no service counters" (headless).
	st->topology = 1;
	st->status = 1;
	st->conversion = 1;
	s->status = st;
	return;

fail:
	free(st->snap);
	free(st->scratch);
	free(st->live);
	free(st->health);
	free(st->screens);
	free(st->reg);
	free(st);
}

void
ipc_server_status_fini(struct ipc_server *s)
{
	struct ipc_server_status *st = s->status;
	if (st == NULL) {
		return;
	}
	s->status = NULL;
	os_mutex_destroy(&st->fail_lock);
	os_mutex_destroy(&st->counter_lock);
	os_mutex_destroy(&st->lock);
	free(st->snap);
	free(st->scratch);
	free(st->live);
	free(st->health);
	free(st->screens);
	free(st->reg);
	free(st);
}

void
ipc_server_status_bump(struct ipc_server *s, bool topology)
{
	struct ipc_server_status *st = s != NULL ? s->status : NULL;
	if (st == NULL) {
		return;
	}
	os_mutex_lock(&st->counter_lock);
	if (topology) {
		st->topology++;
	} else {
		st->status++;
	}
	os_mutex_unlock(&st->counter_lock);
}

void
ipc_server_status_bump_conversion(struct ipc_server *s)
{
	struct ipc_server_status *st = s != NULL ? s->status : NULL;
	if (st == NULL) {
		return;
	}
	os_mutex_lock(&st->counter_lock);
	st->conversion++;
	os_mutex_unlock(&st->counter_lock);
}

static struct xrt_status_generation
counters(struct ipc_server_status *st)
{
	struct xrt_status_generation g;
	os_mutex_lock(&st->counter_lock);
	g.topology = st->topology;
	g.status = st->status;
	g.conversion = st->conversion;
	os_mutex_unlock(&st->counter_lock);
	if (g_conv_source.generation != NULL) {
		g.conversion += g_conv_source.generation(g_conv_source.userdata);
	}
	return g;
}


/*
 *
 * Keys (FNV-1a over the fields that matter, never over padding).
 *
 */

#define FNV_INIT 1469598103934665603ull

static void
mix(uint64_t *h, const void *data, size_t len)
{
	const unsigned char *b = (const unsigned char *)data;
	for (size_t i = 0; i < len; i++) {
		*h = (*h ^ b[i]) * 1099511628211ull;
	}
}

static void
mix_u64(uint64_t *h, uint64_t v)
{
	mix(h, &v, sizeof(v));
}

static void
mix_str(uint64_t *h, const char *s)
{
	mix(h, s, strlen(s));
	mix_u64(h, 0);
}

//! The live facts the `status` counter follows event-by-event.
static uint64_t
live_key(const struct xrt_status_live *live)
{
	uint64_t h = FNV_INIT;
	mix_u64(&h, live->client_count);
	for (uint32_t i = 0; i < live->client_count; i++) {
		const struct xrt_status_client *c = &live->clients[i];
		mix_u64(&h, c->id);
		mix_u64(&h, c->client_class);
		mix_u64(&h, c->class_verified);
		mix_str(&h, c->name);
		mix_u64(&h, (uint64_t)c->flags.active | ((uint64_t)c->flags.visible << 1) |
		                ((uint64_t)c->flags.focused << 2) | ((uint64_t)c->flags.overlay << 3) |
		                ((uint64_t)c->flags.input_focused << 4));
		mix_u64(&h, (uint64_t)c->presenter);
		mix_u64(&h, (uint64_t)c->lease);
		mix_u64(&h, c->window.valid);
		mix_u64(&h, (uint64_t)(int64_t)c->window.left);
		mix_u64(&h, (uint64_t)(int64_t)c->window.top);
		mix_u64(&h, c->window.width);
		mix_u64(&h, c->window.height);
		mix_u64(&h, c->owner_screen);
		mix_u64(&h, c->segments.generation);
		mix_u64(&h, c->segments.count);
		for (uint32_t k = 0; k < c->segments.count && k < XRT_STATUS_MAX_SEGMENTS; k++) {
			mix_u64(&h, c->segments.items[k].screen);
			mix_u64(&h, c->segments.items[k].has_dp);
			mix_u64(&h, c->segments.items[k].woven);
			mix_u64(&h, (uint64_t)c->segments.items[k].eye_source);
		}
		mix_u64(&h, c->views.active);
	}
	mix_u64(&h, live->dp_count);
	for (uint32_t d = 0; d < live->dp_count; d++) {
		const struct xrt_status_live_dp *ld = &live->dps[d];
		mix_u64(&h, ld->screen_id);
		mix_u64(&h, ld->dp.client_id);
		mix_u64(&h, (uint64_t)ld->dp.kind);
		mix_u64(&h, (uint64_t)ld->dp.backend);
		mix_u64(&h, ld->answered);
		mix_u64(&h, ld->is_tracking); // the is_tracking edge
	}
	mix_u64(&h, live->mode.valid);
	mix_u64(&h, live->mode.index);
	mix_u64(&h, live->mode.is_3d);
	// ADR-066 C1: a live 3D-mode remap moves the status generation.
	for (const char *p = live->mode_3d.active; *p != '\0'; p++) {
		mix_u64(&h, (uint64_t)(unsigned char)*p);
	}
	mix_u64(&h, live->mode_3d.source);
	// ADR-047 Amendment 10: so does another screen's (its own table's slot 1).
	mix_u64(&h, u_screen_modes_generation());
	mix_u64(&h, live->workspace.enabled);
	mix_str(&h, live->workspace.controller);
	mix_u64(&h, live->workspace.screen_count);
	for (uint32_t w = 0; w < live->workspace.screen_count && w < XRT_STATUS_WORKSPACE_MAX_SCREENS; w++) {
		mix_u64(&h, live->workspace.screens[w].id);
		mix_u64(&h, live->workspace.screens[w].primary);
		mix_u64(&h, live->workspace.screens[w].woven);
	}
	return h;
}

//! The screen list the service's apps see, by value.
static uint64_t
screens_key(const struct xrt_screen_list *list)
{
	uint64_t h = FNV_INIT;
	mix_u64(&h, list->count);
	for (uint32_t i = 0; i < list->count && i < XRT_SCREEN_LIST_MAX; i++) {
		const struct xrt_screen *sc = &list->screens[i];
		mix_u64(&h, sc->id);
		mix_u64(&h, sc->flags);
		mix_u64(&h, sc->confidence);
		mix_u64(&h, (uint64_t)(int64_t)sc->desktop_left);
		mix_u64(&h, (uint64_t)(int64_t)sc->desktop_top);
		mix_u64(&h, sc->desktop_width);
		mix_u64(&h, sc->desktop_height);
		mix_u64(&h, sc->native_width);
		mix_u64(&h, sc->native_height);
		mix(&h, &sc->desktop_scale, sizeof(sc->desktop_scale));
		mix_u64(&h, sc->physical_width_mm);
		mix_u64(&h, sc->physical_height_mm);
		mix_str(&h, sc->plugin_id);
		mix_str(&h, sc->device_name);
		mix(&h, &sc->info.width_m, sizeof(sc->info.width_m));
		mix(&h, &sc->info.height_m, sizeof(sc->info.height_m));
		mix_u64(&h, sc->info.supported_eye_tracking_modes);
		mix_u64(&h, sc->info.source);
	}
	return h;
}


/*
 *
 * Gather the live facts.
 *
 */

//! Not-tracking clock of one bound DP; 0 while tracking / not answering.
static uint32_t
nt_update(struct ipc_server_status *st, const struct xrt_status_live_dp *ld, uint64_t now_ns)
{
	struct status_nt_entry *free_e = NULL;
	struct status_nt_entry *e = NULL;
	for (uint32_t i = 0; i < XRT_STATUS_MAX_LIVE_DPS; i++) {
		struct status_nt_entry *x = &st->nt[i];
		if (!x->used) {
			if (free_e == NULL) {
				free_e = x;
			}
			continue;
		}
		if (x->client_id == ld->dp.client_id && x->kind == (uint32_t)ld->dp.kind &&
		    x->screen_id == ld->screen_id) {
			e = x;
			break;
		}
	}
	const bool not_tracking = ld->answered && !ld->is_tracking;
	if (!not_tracking) {
		if (e != NULL) {
			e->used = false;
		}
		return 0;
	}
	if (e == NULL) {
		if (free_e == NULL) {
			return 0;
		}
		e = free_e;
		e->used = true;
		e->client_id = ld->dp.client_id;
		e->kind = (uint32_t)ld->dp.kind;
		e->screen_id = ld->screen_id;
		e->since_ns = now_ns;
	}
	e->seen = true;
	const uint64_t ms = (now_ns - e->since_ns) / U_TIME_1MS_IN_NS;
	return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

static void
push_dp_api(struct xrt_status_live *live,
            uint64_t screen_id,
            uint32_t client_id,
            enum xrt_status_dp_api api,
            enum xrt_status_dp_kind kind,
            uint32_t backend,
            bool answered,
            bool tracking)
{
	if (live->dp_count >= XRT_STATUS_MAX_LIVE_DPS) {
		return;
	}
	struct xrt_status_live_dp *ld = &live->dps[live->dp_count++];
	memset(ld, 0, sizeof(*ld));
	ld->screen_id = screen_id;
	ld->dp.client_id = client_id;
	ld->dp.api = api;
	ld->dp.kind = kind;
	ld->dp.backend = backend <= (uint32_t)XRT_STATUS_DP_BACKEND_STALE ? (enum xrt_status_dp_backend)backend
	                                                                  : XRT_STATUS_DP_BACKEND_OK;
	ld->answered = answered;
	ld->is_tracking = answered && tracking;
}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
//! The D3D11 service's DPs (every Windows call site).
static void
push_dp(struct xrt_status_live *live,
        uint64_t screen_id,
        uint32_t client_id,
        enum xrt_status_dp_kind kind,
        uint32_t backend,
        bool answered,
        bool tracking)
{
	push_dp_api(live, screen_id, client_id, XRT_STATUS_DP_API_D3D11, kind, backend, answered, tracking);
}
#endif

#if defined(STATUS_HAVE_COMP_MULTI_ARM)
//! The registry screen whose desktop rect contains (@p x, @p y); 0 = none.
static uint64_t
screen_at(const struct xrt_screen_list *list, int64_t x, int64_t y)
{
	for (uint32_t i = 0; i < list->count && i < XRT_SCREEN_LIST_MAX; i++) {
		const struct xrt_screen *sc = &list->screens[i];
		if (sc->desktop_width == 0 || sc->desktop_height == 0) {
			continue;
		}
		if (x >= sc->desktop_left && x < (int64_t)sc->desktop_left + sc->desktop_width &&
		    y >= sc->desktop_top && y < (int64_t)sc->desktop_top + sc->desktop_height) {
			return sc->id;
		}
	}
	return 0;
}
#endif

/*!
 * Everything only the service knows, into `st->live` (+ the raw segment tables
 * into `st->live_metrics`). Caller holds `st->lock`.
 */
/*
 *
 * Failure ring.
 *
 */

//! A client's last failure (zeroed when it has none). Takes the leaf lock.
static void
failure_lookup_client(struct ipc_server_status *st, uint32_t id, struct xrt_status_failure *out)
{
	memset(out, 0, sizeof(*out));
	if (id == 0) {
		return;
	}
	os_mutex_lock(&st->fail_lock);
	for (uint32_t i = 0; i < XRT_STATUS_MAX_CLIENTS; i++) {
		if (st->last[i].id == id) {
			*out = st->last[i].f;
			break;
		}
	}
	os_mutex_unlock(&st->fail_lock);
}

struct result_name_sink
{
	char buf[40];
	size_t used;
};

static void
result_name_append(void *ptr, const char *str, size_t length)
{
	struct result_name_sink *k = (struct result_name_sink *)ptr;
	const size_t room = sizeof(k->buf) - 1 - k->used;
	const size_t n = length < room ? length : room;
	memcpy(k->buf + k->used, str, n);
	k->used += n;
	k->buf[k->used] = '\0';
}

void
ipc_server_set_failure_detail(volatile struct ipc_client_state *ics, const char *fmt, ...)
{
	if (ics == NULL || fmt == NULL) {
		return;
	}
	char tmp[sizeof(ics->failure_detail)];
	va_list args;
	va_start(args, fmt);
	(void)vsnprintf(tmp, sizeof(tmp), fmt, args);
	va_end(args);
	memcpy((char *)ics->failure_detail, tmp, sizeof(tmp));
}

void
ipc_server_note_call_failure(volatile struct ipc_client_state *ics, const char *call, xrt_result_t xret)
{
	if (ics == NULL || xret == XRT_SUCCESS) {
		return;
	}
	char detail[sizeof(ics->failure_detail)];
	memcpy(detail, (const char *)ics->failure_detail, sizeof(detail));
	detail[sizeof(detail) - 1] = '\0';
	((char *)ics->failure_detail)[0] = '\0';

	struct ipc_server_status *st = ics->server != NULL ? ics->server->status : NULL;
	if (st == NULL) {
		return;
	}

	struct xrt_status_failure f;
	memset(&f, 0, sizeof(f));
	f.time_unix_ms = os_realtime_get_ns() / (int64_t)U_TIME_1MS_IN_NS;
	f.pid = (int64_t)ics->peer_pid;
	f.client_id = ics->client_state.id;
	f.result = (int32_t)xret;
	const char *exe = (const char *)ics->input_exe_basename;
	if (exe[0] == '\0') {
		exe = (const char *)ics->client_state.info.application_name;
	}
	(void)snprintf(f.exe, sizeof(f.exe), "%.*s", (int)sizeof(f.exe) - 1, exe);
	(void)snprintf(f.stage, sizeof(f.stage), "%s", call != NULL ? call : "?");
	struct result_name_sink sink;
	memset(&sink, 0, sizeof(sink));
	struct u_pp_delegate dg = {&sink, result_name_append};
	u_pp_xrt_result(dg, xret);
	(void)snprintf(f.code, sizeof(f.code), "%s", sink.buf[0] != '\0' ? sink.buf : "XRT_ERROR");
	if (detail[0] != '\0') {
		(void)snprintf(f.text, sizeof(f.text), "%s", detail);
	} else {
		(void)snprintf(f.text, sizeof(f.text), "%s failed (%s)", f.stage, f.code);
	}

	bool pushed = false;
	os_mutex_lock(&st->fail_lock);
	struct xrt_status_failure *newest =
	    st->ring_count > 0
	        ? &st->ring[(st->ring_head + XRT_STATUS_MAX_RECENT_FAILURES - 1) % XRT_STATUS_MAX_RECENT_FAILURES]
	        : NULL;
	if (newest != NULL && newest->client_id == f.client_id && newest->result == f.result &&
	    strcmp(newest->stage, f.stage) == 0) {
		// The same failure again (a call that fails every frame): one row, counted.
		newest->repeat++;
		newest->time_unix_ms = f.time_unix_ms;
		memcpy(newest->text, f.text, sizeof(newest->text));
		f.repeat = newest->repeat;
	} else {
		st->ring[st->ring_head] = f;
		st->ring_head = (st->ring_head + 1) % XRT_STATUS_MAX_RECENT_FAILURES;
		if (st->ring_count < XRT_STATUS_MAX_RECENT_FAILURES) {
			st->ring_count++;
		}
		pushed = true;
	}
	// The client's own last error: its slot, else a free one, else the oldest.
	uint32_t slot = XRT_STATUS_MAX_CLIENTS;
	uint32_t oldest = 0;
	for (uint32_t i = 0; i < XRT_STATUS_MAX_CLIENTS; i++) {
		if (st->last[i].id == f.client_id) {
			slot = i;
			break;
		}
		if (slot == XRT_STATUS_MAX_CLIENTS && st->last[i].id == 0) {
			slot = i;
		}
		if (st->last[i].f.time_unix_ms < st->last[oldest].f.time_unix_ms) {
			oldest = i;
		}
	}
	if (slot == XRT_STATUS_MAX_CLIENTS) {
		slot = oldest;
	}
	st->last[slot].id = f.client_id;
	st->last[slot].f = f;
	os_mutex_unlock(&st->fail_lock);

	// A new row is a status change (`status --watch` reprints); a repeat is not.
	if (pushed) {
		ipc_server_status_bump(ics->server, false);
	}
}

xrt_result_t
ipc_server_status_get_recent_failure(struct ipc_server *s, uint32_t index, struct xrt_status_failure *out_row)
{
	memset(out_row, 0, sizeof(*out_row));
	struct ipc_server_status *st = s != NULL ? s->status : NULL;
	if (st == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	xrt_result_t xret = XRT_ERROR_FEATURE_NOT_SUPPORTED; // past the end
	os_mutex_lock(&st->fail_lock);
	if (index < st->ring_count) {
		*out_row = st->ring[(st->ring_head + XRT_STATUS_MAX_RECENT_FAILURES - 1 - index) %
		                    XRT_STATUS_MAX_RECENT_FAILURES];
		xret = XRT_SUCCESS;
	}
	os_mutex_unlock(&st->fail_lock);
	return xret;
}

static void
gather_live(struct ipc_server *s, struct ipc_server_status *st, uint64_t now_ns)
{
	struct xrt_status_live *live = st->live;
	memset(live, 0, sizeof(*live));
	memset(st->live_metrics, 0, sizeof(st->live_metrics));

	struct ipc_service_health *h = st->health;
	ipc_server_get_health(s, h);

	// The compositor + overlay flag of each health slot, under the same lock
	// the slot table is written under. The pointers are only handed to
	// comp_d3d11_service_get_client_status, which re-validates them.
	struct xrt_compositor *xcs[IPC_MAX_CLIENTS] = {0};
	bool overlay[IPC_MAX_CLIENTS] = {false};
	os_mutex_lock(&s->global_state.lock);
	for (uint32_t k = 0; k < h->slot_count && k < IPC_MAX_CLIENTS; k++) {
		volatile struct ipc_client_state *ics = &s->threads[h->slots[k].slot].ics;
		if (ics->client_state.id == h->slots[k].id) {
			xcs[k] = (struct xrt_compositor *)ics->xc;
			overlay[k] = ics->client_state.session_overlay;
		}
	}
	os_mutex_unlock(&s->global_state.lock);

	// The head's rendering mode (one per service).
	uint32_t view_capacity = 0;
	struct xrt_device *head = s->xsysd != NULL ? s->xsysd->static_roles.head : NULL;
	if (head != NULL && head->hmd != NULL) {
		const uint32_t n = head->rendering_mode_count < XRT_MAX_RENDERING_MODES ? head->rendering_mode_count
		                                                                        : XRT_MAX_RENDERING_MODES;
		const uint32_t idx = head->hmd->active_rendering_mode_index;
		// The view capacity is the ENVELOPE's (ADR-066 C1.4), not the two slots'.
		const uint32_t env = u_device_rendering_modes_envelope_count(head);
		for (uint32_t i = 0; i < env; i++) {
			if (head->rendering_modes[i].view_count > view_capacity) {
				view_capacity = head->rendering_modes[i].view_count;
			}
		}
		if (idx < n) {
			const struct xrt_rendering_mode *rm = &head->rendering_modes[idx];
			live->mode.valid = true;
			live->mode.index = idx;
			(void)snprintf(live->mode.name, sizeof(live->mode.name), "%s", rm->mode_name);
			live->mode.views = rm->view_count;
			live->mode.is_3d = rm->hardware_display_3d;
		}
		// ADR-066 C1: the head's 3D mode (the entry slot 1 maps to + choices).
		u_device_rendering_modes_fill_status(head, &live->mode_3d);
	}

	live->workspace.enabled = s->workspace_mode;

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// ADR-052: which screens the workspace presents on.
	if (s->workspace_mode && s->xsysc != NULL && comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		comp_d3d11_service_workspace_get_status(s->xsysc, &live->workspace);
	}

	struct comp_d3d11_render_diag rd;
	memset(&rd, 0, sizeof(rd));
	if (s->xsysc != NULL && comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		comp_d3d11_service_get_render_diag(s->xsysc, &rd);
	}
	const uint32_t backend = h->dp_state_known ? h->dp_backend_state : 0u;
	bool any_primary = false;
#endif

#if defined(STATUS_HAVE_COMP_MULTI_ARM)
	// The desktop-Linux service: ONE service-owned shared surface on the panel,
	// woven by ONE shared DP; XR_DXR_weave present-owners weave their own
	// windows with their own DPs (comp_multi_weave_linux.c).
	struct multi_compositor_status_shared_dp sdp;
	memset(&sdp, 0, sizeof(sdp));
	const bool have_sdp = s->xsysc != NULL && multi_compositor_status_get_shared_dp(s->xsysc, &sdp);
	// The registry screen the shared surface covers (its panel's centre).
	const uint64_t panel_screen = have_sdp && sdp.panel_width > 0 && sdp.panel_height > 0
	                                  ? screen_at(st->screens, (int64_t)sdp.panel_left + sdp.panel_width / 2,
	                                              (int64_t)sdp.panel_top + sdp.panel_height / 2)
	                                  : 0;
#endif

	for (uint32_t k = 0; k < h->slot_count && live->client_count < XRT_STATUS_MAX_CLIENTS; k++) {
		const struct ipc_service_health_slot *sl = &h->slots[k];
		const uint32_t n = live->client_count++;
		struct xrt_status_client *c = &live->clients[n];
		memset(c, 0, sizeof(*c));
		c->id = sl->id;
		failure_lookup_client(st, sl->id, &c->last_error);
		c->pid = sl->pid;
		c->client_class = sl->client_class;
		c->class_verified = sl->class_verified;
		(void)snprintf(c->name, sizeof(c->name), "%s", sl->name);
		c->flags.active = sl->session_active;
		c->flags.visible = sl->session_visible;
		c->flags.focused = sl->session_focused;
		c->flags.overlay = overlay[k];
		c->flags.input_focused = sl->session_focused || sl->input_focus_shared;
		c->presenter = XRT_STATUS_PRESENTER_NONE;
		if (h->lease == IPC_SERVICE_LEASE_CONTROLLER) {
			c->lease = XRT_STATUS_LEASE_CONTROLLER;
		} else if (h->lease == IPC_SERVICE_LEASE_SLOT && h->lease_slot == (int32_t)sl->slot) {
			c->lease = XRT_STATUS_LEASE_SLOT;
		} else {
			c->lease = XRT_STATUS_LEASE_NONE;
		}
		if (sl->client_class == XRT_CLIENT_CLASS_CONTROLLER && sl->class_verified &&
		    live->workspace.controller[0] == '\0') {
			(void)snprintf(live->workspace.controller, sizeof(live->workspace.controller), "%s", sl->name);
		}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
		struct comp_d3d11_client_status cs;
		if (xcs[k] == NULL || s->xsysc == NULL ||
		    !comp_d3d11_service_get_client_status(s->xsysc, xcs[k], &cs)) {
			continue;
		}
		c->presenter = (enum xrt_status_presenter)cs.presenter;
		if (cs.window.valid) {
			c->window.valid = true;
			c->window.left = cs.window.window_screen_left;
			c->window.top = cs.window.window_screen_top;
			c->window.width = cs.window.window_pixel_width;
			c->window.height = cs.window.window_pixel_height;
		}
		c->owner_screen = cs.owner_screen;
		if (cs.vis_tracked) {
			c->visibility.tracked = true;
			c->visibility.hidden = cs.vis_hidden;
			c->visibility.hidden_everywhere = cs.vis_hidden_everywhere;
			(void)snprintf(c->visibility.reason, sizeof(c->visibility.reason), "%s",
			               u_wv_reason_str((enum u_wv_reason)cs.vis_reason));
			(void)snprintf(c->visibility.occluder, sizeof(c->visibility.occluder), "%s", cs.vis_occluder);
		}
		st->live_metrics[n] = cs.segments;
		const struct xrt_segment_metrics *m = &cs.segments;
		const uint32_t nseg = m->count < XRT_STATUS_MAX_SEGMENTS ? m->count : XRT_STATUS_MAX_SEGMENTS;
		c->segments.generation = m->generation;
		c->segments.split = nseg > 0;
		c->segments.count = nseg;
		uint64_t primary_screen = 0; // 0 = the runtime-default screen
		for (uint32_t i = 0; i < nseg; i++) {
			const struct xrt_segment_metric *sm = &m->seg[i];
			struct xrt_status_segment *it = &c->segments.items[i];
			it->screen = sm->screen_id;
			it->canvas.x = sm->window_rect.offset.w;
			it->canvas.y = sm->window_rect.offset.h;
			it->canvas.w = (uint32_t)sm->window_rect.extent.w;
			it->canvas.h = (uint32_t)sm->window_rect.extent.h;
			it->has_dp = sm->has_dp;
			it->woven = sm->woven;
			it->eye_source = sm->have_eyes ? XRT_STATUS_EYE_SOURCE_DP : XRT_STATUS_EYE_SOURCE_NONE;
			if (sm->is_primary) {
				primary_screen = sm->screen_id;
			} else if (sm->has_dp) {
				push_dp(live, sm->screen_id, c->id, XRT_STATUS_DP_KIND_SEGMENT,
				        XRT_STATUS_DP_BACKEND_OK, sm->have_eyes,
				        sm->have_eyes && sm->eyes.valid && sm->eyes.is_tracking);
			}
		}
		if (cs.eyes_answered) {
			push_dp(live, primary_screen, c->id, XRT_STATUS_DP_KIND_PRIMARY, backend, true, cs.is_tracking);
			any_primary = true;
		}

		// Views: what the head's modes size for, what the current mode
		// uses, and what the app is told (one view set per segment).
		c->views.capacity = view_capacity;
		c->views.active = live->mode.valid ? live->mode.views : 0u;
		c->views.reported = c->views.active * (nseg > 0 ? nseg : 1u);

		// Integrity (#1248): the last completed [RENDER] window belongs to
		// the active presenter — the client holding the lease slot.
		if (rd.valid && rd.pipe_valid && c->lease == XRT_STATUS_LEASE_SLOT) {
			c->integrity.paint = rd.capture_renders;
			c->integrity.present = rd.pipe_active_present;
			c->integrity.skip = rd.pipe_active_skip;
			(void)snprintf(c->integrity.weave_placement, sizeof(c->integrity.weave_placement), "%s",
			               rd.split_active ? "scanout" : "render");
		}
#elif defined(STATUS_HAVE_COMP_MULTI_ARM)
		struct multi_compositor_status_client mcs;
		if (xcs[k] == NULL || s->xsysc == NULL || !multi_compositor_status_get_client(s->xsysc, xcs[k], &mcs)) {
			continue;
		}
		// Presenter: a weave present-owner weaves and presents its own window
		// (SELF); a shared-surface client is presented by the service into its
		// own full-screen window (SERVICE_WINDOW, as the Windows service reports
		// a client it presents into a window it owns); nothing delivered = NONE.
		if (mcs.weave_owner) {
			c->presenter = XRT_STATUS_PRESENTER_SELF;
		} else if (mcs.in_composite) {
			c->presenter = XRT_STATUS_PRESENTER_SERVICE_WINDOW;
		}
		if (mcs.window.valid) {
			c->window.valid = true;
			c->window.left = mcs.window.window_screen_left;
			c->window.top = mcs.window.window_screen_top;
			c->window.width = mcs.window.window_pixel_width;
			c->window.height = mcs.window.window_pixel_height;
			// Owner screen: the registry screen holding the window's centre.
			c->owner_screen = screen_at(st->screens, (int64_t)c->window.left + c->window.width / 2,
			                            (int64_t)c->window.top + c->window.height / 2);
		}
		if (c->owner_screen == 0 && mcs.in_composite) {
			c->owner_screen = panel_screen;
		}
		// One segment = the whole window: comp_multi has no segment manager,
		// one DP weaves the window (the raw segment table stays empty).
		const bool presenting = c->presenter != XRT_STATUS_PRESENTER_NONE;
		if (presenting) {
			struct xrt_status_segment *it = &c->segments.items[0];
			c->segments.count = 1;
			c->segments.split = false;
			it->screen = c->owner_screen;
			it->canvas.x = 0;
			it->canvas.y = 0;
			it->canvas.w = c->window.width;
			it->canvas.h = c->window.height;
			it->has_dp = mcs.has_dp;
			it->woven = mcs.woven;
			it->eye_source = mcs.has_dp ? XRT_STATUS_EYE_SOURCE_DP : XRT_STATUS_EYE_SOURCE_NONE;
		}
		// A weave present-owner's own DP. Its eyes are not read from here: the
		// per-client weave DP is torn down before the client leaves the list,
		// so a cross-thread read could race its destroy (answered = false).
		if (mcs.weave_owner && mcs.has_dp) {
			push_dp_api(live, c->owner_screen != 0 ? c->owner_screen : panel_screen, c->id,
			            XRT_STATUS_DP_API_VK, XRT_STATUS_DP_KIND_PRIMARY, XRT_STATUS_DP_BACKEND_OK, false,
			            false);
		}

		c->views.capacity = view_capacity;
		c->views.active = live->mode.valid ? live->mode.views : 0u;
		if (mcs.shared_surface && mcs.view_count > 0 && c->views.active == 0) {
			c->views.active = mcs.view_count;
		}
		c->views.reported = presenting ? c->views.active : 0u;
		// Integrity (#1248): comp_multi keeps no paint / present / skip
		// counters, so the triple stays zero rather than invented.
#else
		(void)xcs;
		(void)view_capacity;
#endif
	}

#if defined(XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	// No client has a primary DP bound: report the service's own panel DP,
	// when one answers (idle service, workspace controller only, ...).
	if (!any_primary && s->xsysc != NULL && comp_d3d11_service_is_d3d11_service(s->xsysc)) {
		struct xrt_eye_positions eyes;
		memset(&eyes, 0, sizeof(eyes));
		if (comp_d3d11_service_get_predicted_eye_positions_full(s->xsysc, &eyes)) {
			push_dp(live, 0, 0, XRT_STATUS_DP_KIND_PRIMARY, backend, true, eyes.valid && eyes.is_tracking);
		}
	}
#endif

#if defined(STATUS_HAVE_COMP_MULTI_ARM)
	// The shared surface's DP: the service's own panel DP (client 0, as the
	// Windows service reports its panel DP when no client binds one).
	if (have_sdp && sdp.present) {
		push_dp_api(live, panel_screen, 0, XRT_STATUS_DP_API_VK, XRT_STATUS_DP_KIND_PRIMARY,
		            sdp.backend_known ? sdp.backend_state : XRT_DP_BACKEND_STATE_OK, sdp.eyes_answered,
		            sdp.is_tracking);
	}
#endif

	// Not-tracking clocks; forget DPs that went away.
	for (uint32_t i = 0; i < XRT_STATUS_MAX_LIVE_DPS; i++) {
		st->nt[i].seen = false;
	}
	for (uint32_t d = 0; d < live->dp_count; d++) {
		live->dps[d].not_tracking_ms = nt_update(st, &live->dps[d], now_ns);
	}
	for (uint32_t i = 0; i < XRT_STATUS_MAX_LIVE_DPS; i++) {
		if (st->nt[i].used && !st->nt[i].seen) {
			st->nt[i].used = false;
		}
	}
}


/*
 *
 * Build + compare.
 *
 */

//! The service process block: who answered, since when, and where it logs.
static void
fill_service(const struct ipc_server_status *st, struct xrt_status_service *out)
{
	memset(out, 0, sizeof(*out));
	out->pid = STATUS_SELF_PID();
	out->start_unix_s = st->start_unix_s;
	(void)snprintf(out->git_tag, sizeof(out->git_tag), "%s", u_git_tag);
	// Read each build: file logging may open its file after the status state came up.
	(void)snprintf(out->log_path, sizeof(out->log_path), "%s", u_file_logging_get_path());
}

static void
build_into(struct ipc_server *s, struct ipc_server_status *st, struct xrt_status_snapshot *out)
{
	st->live->generation = counters(st);
	if (g_provider.build != NULL) {
		g_provider.build(s->xinst, s->xsysc != NULL ? st->reg : NULL, st->live, out);
	} else {
		memset(out, 0, sizeof(*out));
		out->schema = XRT_STATUS_SCHEMA;
		out->source = XRT_STATUS_SOURCE_SERVICE;
		out->generation = st->live->generation;
	}
	fill_service(st, &out->service);
}

//! @p a and @p b say the same thing (generation and the running not-tracking clocks aside).
static bool
same_content(struct xrt_status_snapshot *a, struct xrt_status_snapshot *b)
{
	const struct xrt_status_generation ga = a->generation;
	const struct xrt_status_generation gb = b->generation;
	uint32_t nta[XRT_STATUS_MAX_SCREENS], ntb[XRT_STATUS_MAX_SCREENS];
	for (uint32_t i = 0; i < XRT_STATUS_MAX_SCREENS; i++) {
		nta[i] = a->screens[i].eye_tracking.not_tracking_ms;
		ntb[i] = b->screens[i].eye_tracking.not_tracking_ms;
		a->screens[i].eye_tracking.not_tracking_ms = 0;
		b->screens[i].eye_tracking.not_tracking_ms = 0;
	}
	memset(&a->generation, 0, sizeof(a->generation));
	memset(&b->generation, 0, sizeof(b->generation));
	const bool same = memcmp(a, b, sizeof(*a)) == 0;
	a->generation = ga;
	b->generation = gb;
	for (uint32_t i = 0; i < XRT_STATUS_MAX_SCREENS; i++) {
		a->screens[i].eye_tracking.not_tracking_ms = nta[i];
		b->screens[i].eye_tracking.not_tracking_ms = ntb[i];
	}
	return same;
}

static void
ensure_built(struct ipc_server *s, struct ipc_server_status *st)
{
	const struct xrt_status_generation now = counters(st);
	if (st->built_valid && u_status_generation_equal(&st->built, &now)) {
		return;
	}
	build_into(s, st, st->snap);
	memcpy(st->metrics, st->live_metrics, sizeof(st->metrics));
	st->built = st->snap->generation;
	st->built_valid = true;
}

/*!
 * One status read's bookkeeping: gather the live facts, bump the counters
 * whose inputs moved, run the 2 s floor. Caller holds `st->lock`.
 */
static void
tick(struct ipc_server *s, struct ipc_server_status *st)
{
	const uint64_t now_ns = os_monotonic_get_ns();

	// Topology inputs: the screen list (as apps see it) + the plug-ins' state.
	// Read first: the live gather maps windows onto these screens.
	memset(st->screens, 0, sizeof(*st->screens));
	if (s->xinst == NULL || xrt_instance_enumerate_displays(s->xinst, st->screens) != XRT_SUCCESS) {
		memset(st->screens, 0, sizeof(*st->screens));
	}

	gather_live(s, st, now_ns);
	// ADR-053: the conversion rows (HOOK #2003 — no source registered = 0 rows).
	if (g_conv_source.fill != NULL) {
		g_conv_source.fill(g_conv_source.userdata, st->live);
		if (st->live->conv_provider_count > XRT_STATUS_MAX_CONV_PROVIDERS) {
			st->live->conv_provider_count = XRT_STATUS_MAX_CONV_PROVIDERS;
		}
		if (st->live->conv_task_count > XRT_STATUS_MAX_CONV_TASKS) {
			st->live->conv_task_count = XRT_STATUS_MAX_CONV_TASKS;
		}
	}
	uint64_t lk = live_key(st->live);
	// ADR-034 Am.5: a per-client input holder moving (unplug, pin, request) is a
	// status change — the snapshot's `input_holders` rows. The arbiter's
	// selection generation is coalesced (one bump per changed resolution), so
	// this folds in once per tick, never per poll.
	mix_u64(&lk, xrt_input_selection_get_generation(s->xsysd != NULL ? s->xsysd->input_selection : NULL));
	if (s->xsysc != NULL) {
		// An unlocked copy, as the segments-enable path takes it: claim
		// serials and per-API factory bits are display-only here.
		*st->reg = s->xsysc->info.dp_registry;
	} else {
		memset(st->reg, 0, sizeof(*st->reg));
	}
	if (g_provider.change_key != NULL &&
	    (st->change_key_ns == 0 || now_ns - st->change_key_ns >= STATUS_CHANGE_KEY_PERIOD_NS)) {
		st->change_key = g_provider.change_key(s->xsysc != NULL ? st->reg : NULL);
		st->change_key_ns = now_ns;
	}
	uint64_t tk = screens_key(st->screens);
	mix_u64(&tk, st->change_key);

	if (!st->have_keys) {
		st->have_keys = true;
		st->live_key = lk;
		st->topology_key = tk;
		st->floor_ns = now_ns;
	} else {
		if (tk != st->topology_key) {
			st->topology_key = tk;
			ipc_server_status_bump(s, true);
		}
		if (lk != st->live_key) {
			st->live_key = lk;
			ipc_server_status_bump(s, false);
		}
	}

	// The 2 s floor: rebuild, and bump only if the content moved.
	if (now_ns - st->floor_ns >= STATUS_FLOOR_NS) {
		st->floor_ns = now_ns;
		ensure_built(s, st);
		build_into(s, st, st->scratch);
		if (!same_content(st->snap, st->scratch)) {
			ipc_server_status_bump(s, false);
			struct xrt_status_snapshot *t = st->snap;
			st->snap = st->scratch;
			st->scratch = t;
			st->snap->generation = counters(st);
			memcpy(st->metrics, st->live_metrics, sizeof(st->metrics));
			st->built = st->snap->generation;
			st->built_valid = true;
		}
	}
}


/*
 *
 * The three RPC bodies.
 *
 */

xrt_result_t
ipc_server_status_get_generation(struct ipc_server *s, struct xrt_status_generation *out)
{
	memset(out, 0, sizeof(*out));
	struct ipc_server_status *st = s->status;
	if (st == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&st->lock);
	tick(s, st);
	*out = counters(st);
	os_mutex_unlock(&st->lock);
	return XRT_SUCCESS;
}

xrt_result_t
ipc_server_status_get_snapshot_piece(struct ipc_server *s,
                                     uint32_t screen_index,
                                     struct xrt_status_head *out_head,
                                     struct xrt_status_screen *out_screen)
{
	memset(out_head, 0, sizeof(*out_head));
	memset(out_screen, 0, sizeof(*out_screen));
	struct ipc_server_status *st = s->status;
	if (st == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&st->lock);
	tick(s, st);
	ensure_built(s, st);
	u_status_snapshot_get_head(st->snap, out_head);
	if (screen_index < st->snap->screen_count && screen_index < XRT_STATUS_MAX_SCREENS) {
		*out_screen = st->snap->screens[screen_index];
	}
	os_mutex_unlock(&st->lock);
	return XRT_SUCCESS;
}

xrt_result_t
ipc_server_status_get_client(struct ipc_server *s,
                             uint32_t client_id,
                             struct xrt_status_client *out_client,
                             struct xrt_segment_metrics *out_metrics,
                             struct xrt_status_generation *out_generation)
{
	memset(out_client, 0, sizeof(*out_client));
	memset(out_metrics, 0, sizeof(*out_metrics));
	memset(out_generation, 0, sizeof(*out_generation));
	struct ipc_server_status *st = s->status;
	if (st == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	xrt_result_t xret = XRT_ERROR_IPC_FAILURE; // no such client in the snapshot
	os_mutex_lock(&st->lock);
	tick(s, st);
	ensure_built(s, st);
	*out_generation = st->snap->generation;
	for (uint32_t i = 0; i < st->snap->client_count && i < XRT_STATUS_MAX_CLIENTS; i++) {
		if (st->snap->clients[i].id == client_id) {
			*out_client = st->snap->clients[i];
			*out_metrics = st->metrics[i];
			xret = XRT_SUCCESS;
			break;
		}
	}
	os_mutex_unlock(&st->lock);
	return xret;
}

xrt_result_t
ipc_server_status_get_conv_provider(struct ipc_server *s,
                                    uint32_t index,
                                    struct xrt_status_conv_provider *out_row,
                                    struct xrt_status_generation *out_generation)
{
	memset(out_row, 0, sizeof(*out_row));
	memset(out_generation, 0, sizeof(*out_generation));
	struct ipc_server_status *st = s->status;
	if (st == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	xrt_result_t xret = XRT_ERROR_IPC_FAILURE; // no such row
	os_mutex_lock(&st->lock);
	tick(s, st);
	ensure_built(s, st);
	*out_generation = st->snap->generation;
	if (index < st->snap->conv_provider_count && index < XRT_STATUS_MAX_CONV_PROVIDERS) {
		*out_row = st->snap->conv_providers[index];
		xret = XRT_SUCCESS;
	}
	os_mutex_unlock(&st->lock);
	return xret;
}

xrt_result_t
ipc_server_status_get_conv_task(struct ipc_server *s,
                                uint32_t index,
                                struct xrt_status_conv_task *out_row,
                                struct xrt_status_generation *out_generation)
{
	memset(out_row, 0, sizeof(*out_row));
	memset(out_generation, 0, sizeof(*out_generation));
	struct ipc_server_status *st = s->status;
	if (st == NULL) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	xrt_result_t xret = XRT_ERROR_IPC_FAILURE; // no such row
	os_mutex_lock(&st->lock);
	tick(s, st);
	ensure_built(s, st);
	*out_generation = st->snap->generation;
	if (index < st->snap->conv_task_count && index < XRT_STATUS_MAX_CONV_TASKS) {
		*out_row = st->snap->conv_tasks[index];
		xret = XRT_SUCCESS;
	}
	os_mutex_unlock(&st->lock);
	return xret;
}
