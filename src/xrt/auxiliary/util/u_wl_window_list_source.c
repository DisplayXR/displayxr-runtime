// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The desktop shell's window list: the process's one source, read from
 *         the GNOME Shell extension over the session bus (see
 *         u_wl_window_list.h).
 * @ingroup aux_util
 *
 * Its own private connection on its own thread, like the lens-visibility
 * tracker's (u_window_visibility_wayland.c) and for the same reason: nothing a
 * weave submit does may wait for the bus. The connection's fd wakes the thread
 * on every WindowsChanged; only the newest payload of a burst is parsed (a drag
 * sends one per redraw). A lookup copies one entry under a leaf mutex.
 */

#include "util/u_wl_window_list.h"

#include "xrt/xrt_config_have.h"

#include <pthread.h>
#include <string.h>

#ifdef XRT_HAVE_DBUS

#include "util/u_logging.h"
#include "os/os_time.h"

#include <dbus/dbus.h>

#include <poll.h>
#include <stdlib.h>
#include <unistd.h>

#define WLS_BUS_NAME "org.displayxr.WindowGeometry"
#define WLS_OBJ_PATH "/org/displayxr/WindowGeometry"
#define WLS_IFACE "org.displayxr.WindowGeometry1"
#define WLS_MATCH_RULE "type='signal',interface='" WLS_IFACE "',member='WindowsChanged'"
#define WLS_OWNER_MATCH_RULE                                                                                           \
	"type='signal',sender='" DBUS_SERVICE_DBUS "',interface='" DBUS_INTERFACE_DBUS                                 \
	"',member='NameOwnerChanged',arg0='" WLS_BUS_NAME "'"

//! Bound of a GetWindows call (source thread only).
#define WLS_CALL_TIMEOUT_MS 200
//! Earliest re-ask while there is no snapshot.
#define WLS_RETRY_NS (5ll * 1000ll * 1000ll * 1000ll)
//! Longest sleep of the thread (how fast a release is noticed).
#define WLS_POLL_MS 250

static struct
{
	pthread_mutex_t lock; //!< leaf: refs, the thread's life, the snapshot
	uint32_t refs;
	bool running;
	bool stop;
	pthread_t thread;
	//! The newest snapshot (heap: 128 windows x 64 rects), NULL = none.
	struct u_wl_window_list *list;
	uint64_t generation;
} g_wls = {.lock = PTHREAD_MUTEX_INITIALIZER};

//! Parse @p json outside the lock and swap it in. NULL = forget the snapshot.
static void
wls_apply(const char *json)
{
	struct u_wl_window_list *fresh = NULL;
	if (json != NULL) {
		fresh = (struct u_wl_window_list *)malloc(sizeof(*fresh));
		if (fresh != NULL && !u_wl_window_list_parse(json, fresh)) {
			free(fresh);
			return; // not a payload this reader understands: keep the last one
		}
		if (fresh == NULL) {
			return;
		}
	}
	pthread_mutex_lock(&g_wls.lock);
	struct u_wl_window_list *old = g_wls.list;
	g_wls.list = fresh;
	if (fresh != NULL) {
		g_wls.generation++;
	}
	pthread_mutex_unlock(&g_wls.lock);
	free(old);
}

static bool
wls_have_snapshot(void)
{
	pthread_mutex_lock(&g_wls.lock);
	const bool have = g_wls.list != NULL;
	pthread_mutex_unlock(&g_wls.lock);
	return have;
}

static void
wls_request_snapshot(DBusConnection *conn)
{
	DBusMessage *call = dbus_message_new_method_call(WLS_BUS_NAME, WLS_OBJ_PATH, WLS_IFACE, "GetWindows");
	if (call == NULL) {
		return;
	}
	DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, call, WLS_CALL_TIMEOUT_MS, NULL);
	dbus_message_unref(call);
	if (reply == NULL) {
		return;
	}
	const char *json = NULL;
	if (dbus_message_get_args(reply, NULL, DBUS_TYPE_STRING, &json, DBUS_TYPE_INVALID) && json != NULL) {
		wls_apply(json);
	}
	dbus_message_unref(reply);
}

//! Read what the socket has; parse the newest WindowsChanged of the batch.
static void
wls_pump(DBusConnection *conn)
{
	(void)dbus_connection_read_write(conn, 0);

	DBusMessage *newest = NULL;
	bool owner_appeared = false;
	DBusMessage *msg = NULL;
	while ((msg = dbus_connection_pop_message(conn)) != NULL) {
		if (dbus_message_is_signal(msg, WLS_IFACE, "WindowsChanged")) {
			if (newest != NULL) {
				dbus_message_unref(newest);
			}
			newest = msg;
			continue;
		}
		if (dbus_message_is_signal(msg, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
			const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
			if (dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old_owner,
			                          DBUS_TYPE_STRING, &new_owner, DBUS_TYPE_INVALID) &&
			    name != NULL && strcmp(name, WLS_BUS_NAME) == 0) {
				// Gone or replaced: what we had is no longer vouched for.
				if (newest != NULL) {
					dbus_message_unref(newest);
					newest = NULL;
				}
				wls_apply(NULL);
				owner_appeared = new_owner != NULL && new_owner[0] != '\0';
			}
		}
		dbus_message_unref(msg);
	}
	if (newest != NULL) {
		const char *json = NULL;
		if (dbus_message_get_args(newest, NULL, DBUS_TYPE_STRING, &json, DBUS_TYPE_INVALID) && json != NULL) {
			wls_apply(json);
		}
		dbus_message_unref(newest);
	}
	if (owner_appeared && !wls_have_snapshot()) {
		wls_request_snapshot(conn); // it only emits on the next change
	}
}

static void *
wls_thread(void *ptr)
{
	(void)ptr;
#ifdef __linux__
	(void)pthread_setname_np(pthread_self(), "wl_window_list");
#endif
	DBusError err;
	dbus_error_init(&err);
	// Private: a shared connection must never be closed, and this one lives
	// and dies with this thread.
	DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (conn == NULL) {
		U_LOG_W("window list (ADR-067): no session bus (%s) — every window counts as wholly visible",
		        err.message != NULL ? err.message : "?");
		dbus_error_free(&err);
		return NULL;
	}
	dbus_connection_set_exit_on_disconnect(conn, FALSE);
	dbus_bus_add_match(conn, WLS_MATCH_RULE, &err);
	if (dbus_error_is_set(&err)) {
		dbus_error_free(&err);
	}
	dbus_bus_add_match(conn, WLS_OWNER_MATCH_RULE, &err);
	if (dbus_error_is_set(&err)) {
		dbus_error_free(&err);
	}
	dbus_connection_flush(conn);
	int fd = -1;
	if (!dbus_connection_get_unix_fd(conn, &fd)) {
		fd = -1;
	}

	wls_request_snapshot(conn);
	int64_t next_retry_ns = os_monotonic_get_ns() + WLS_RETRY_NS;
	bool said_have = false, said_none = false;
	for (;;) {
		pthread_mutex_lock(&g_wls.lock);
		const bool stop = g_wls.stop;
		pthread_mutex_unlock(&g_wls.lock);
		if (stop) {
			break;
		}
		if (fd >= 0) {
			struct pollfd pfd = {.fd = fd, .events = POLLIN};
			(void)poll(&pfd, 1, WLS_POLL_MS);
		} else {
			os_nanosleep((int64_t)WLS_POLL_MS * 1000ll * 1000ll);
		}
		wls_pump(conn);
		const bool have = wls_have_snapshot();
		if (!have && os_monotonic_get_ns() >= next_retry_ns) {
			next_retry_ns = os_monotonic_get_ns() + WLS_RETRY_NS;
			wls_request_snapshot(conn);
		}
		// One line per state, on change only.
		if (have && !said_have) {
			said_have = true;
			said_none = false;
			U_LOG_W("window list (ADR-067): reading the windows' visible parts from " WLS_BUS_NAME);
		} else if (!have && !said_none) {
			said_none = true;
			said_have = false;
			U_LOG_W("window list (ADR-067): no answer from " WLS_BUS_NAME
			        " (the window-geometry@displayxr.org GNOME Shell extension) — every window counts as "
			        "wholly visible until it appears");
		}
	}
	dbus_connection_close(conn);
	dbus_connection_unref(conn);
	wls_apply(NULL);
	return NULL;
}

void
u_wl_window_list_source_acquire(void)
{
	pthread_mutex_lock(&g_wls.lock);
	if (g_wls.refs++ == 0 && !g_wls.running) {
		g_wls.stop = false;
		if (pthread_create(&g_wls.thread, NULL, wls_thread, NULL) == 0) {
			g_wls.running = true;
		} else {
			U_LOG_W(
			    "window list (ADR-067): the reader thread did not start — every window counts as "
			    "wholly visible");
		}
	}
	pthread_mutex_unlock(&g_wls.lock);
}

void
u_wl_window_list_source_release(void)
{
	pthread_t thread;
	bool join = false;
	pthread_mutex_lock(&g_wls.lock);
	if (g_wls.refs > 0 && --g_wls.refs == 0 && g_wls.running) {
		g_wls.stop = true;
		g_wls.running = false;
		thread = g_wls.thread;
		join = true;
	}
	pthread_mutex_unlock(&g_wls.lock);
	if (join) {
		(void)pthread_join(thread, NULL);
	}
}

enum u_wl_window_match
u_wl_window_list_source_find(const int32_t *pids,
                             uint32_t pid_count,
                             uint64_t token,
                             struct u_wl_window_entry *out_entry,
                             uint64_t *out_generation)
{
	enum u_wl_window_match match = U_WL_WINDOW_MATCH_NONE;
	pthread_mutex_lock(&g_wls.lock);
	if (out_generation != NULL) {
		*out_generation = g_wls.list != NULL ? g_wls.generation : 0;
	}
	if (g_wls.list != NULL) {
		const struct u_wl_window_entry *e = NULL;
		match = u_wl_window_list_find(g_wls.list, pids, pid_count, token, &e);
		if (match == U_WL_WINDOW_MATCH_ONE && out_entry != NULL) {
			*out_entry = *e;
		}
	}
	pthread_mutex_unlock(&g_wls.lock);
	return match;
}

#else // !XRT_HAVE_DBUS

void
u_wl_window_list_source_acquire(void)
{}

void
u_wl_window_list_source_release(void)
{}

enum u_wl_window_match
u_wl_window_list_source_find(const int32_t *pids,
                             uint32_t pid_count,
                             uint64_t token,
                             struct u_wl_window_entry *out_entry,
                             uint64_t *out_generation)
{
	(void)pids;
	(void)pid_count;
	(void)token;
	(void)out_entry;
	if (out_generation != NULL) {
		*out_generation = 0;
	}
	return U_WL_WINDOW_MATCH_NONE;
}

#endif // XRT_HAVE_DBUS
