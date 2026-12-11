// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  sim_tracking `SOURCE=rig`: parser, sample rule and the loopback UDP receiver.
 * @ingroup drv_sim_tracking
 */

#include "sim_tracking_rig.h"

#include "xrt/xrt_config_os.h"

#include "os/os_threading.h"
#include "os/os_time.h"
#include "util/u_logging.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET rig_socket_t;
#define RIG_BAD_SOCKET INVALID_SOCKET
#define rig_close closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
typedef int rig_socket_t;
#define RIG_BAD_SOCKET (-1)
#define rig_close close
#endif


/*
 *
 * Pure: parser and sample rule.
 *
 */

static const char *
skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
		p++;
	}
	return p;
}

//! Copy the next whitespace-delimited token into @p tok; returns the position after it, or NULL.
static const char *
next_token(const char *p, const char *end, char *tok, size_t cap)
{
	p = skip_ws(p, end);
	size_t n = 0;
	while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
		if (n + 1 >= cap) {
			return NULL;
		}
		tok[n++] = *p++;
	}
	if (n == 0) {
		return NULL;
	}
	tok[n] = '\0';
	return p;
}

bool
sim_tracking_rig_parse(const char *buf, size_t len, struct sim_tracking_rig_msg *out)
{
	if (buf == NULL || out == NULL) {
		return false;
	}
	const char *p = buf;
	const char *end = buf + len;
	char tok[64];
	struct sim_tracking_rig_msg m;
	memset(&m, 0, sizeof(m));

	if ((p = next_token(p, end, tok, sizeof(tok))) == NULL || strcmp(tok, SIM_TRACKING_RIG_MAGIC) != 0) {
		return false;
	}
	char *e = NULL;
	if ((p = next_token(p, end, tok, sizeof(tok))) == NULL || tok[0] == '-') {
		return false;
	}
	m.seq = strtoull(tok, &e, 10);
	if (*e != '\0') {
		return false;
	}
	if ((p = next_token(p, end, tok, sizeof(tok))) == NULL || (strcmp(tok, "0") != 0 && strcmp(tok, "1") != 0)) {
		return false;
	}
	m.tracking = tok[0] == '1';
	float v[6];
	for (int i = 0; i < 6; i++) {
		if ((p = next_token(p, end, tok, sizeof(tok))) == NULL) {
			return false;
		}
		const double d = strtod(tok, &e);
		if (*e != '\0' || !isfinite(d) || fabs(d) > SIM_TRACKING_RIG_MAX_COORD_M) {
			return false;
		}
		v[i] = (float)d;
	}
	memcpy(m.left, v, sizeof(m.left));
	memcpy(m.right, v + 3, sizeof(m.right));
	const char *q = next_token(p, end, tok, sizeof(tok));
	if (q != NULL) {
		const long long t = strtoll(tok, &e, 10);
		if (*e != '\0' || t <= 0) {
			return false;
		}
		m.has_t = true;
		m.t_ns = (int64_t)t;
		p = q;
	}
	if (skip_ws(p, end) != end) {
		return false; // trailing garbage
	}
	*out = m;
	return true;
}

bool
sim_tracking_rig_accept(struct sim_tracking_rig_state *st,
                        const struct sim_tracking_rig_msg *m,
                        int64_t recv_ns,
                        int64_t restart_after_ns)
{
	// A lower sequence is a late datagram, unless the rig restarted: it counts from 0 or 1 again,
	// or it went quiet for longer than the timeout first (a positioner may restart at any number).
	const bool restarted = m->seq <= 1 || recv_ns - st->recv_ns > restart_after_ns;
	if (st->have && m->seq < st->last.seq && !restarted) {
		st->reordered++;
		return false;
	}
	int64_t cap = recv_ns;
	if (m->has_t && m->t_ns <= recv_ns && recv_ns - m->t_ns <= 1000000000LL) {
		cap = m->t_ns;
	}
	st->last = *m;
	st->capture_ns = cap;
	st->recv_ns = recv_ns;
	st->have = true;
	st->received++;
	return true;
}

void
sim_tracking_rig_make_sample(const struct sim_tracking_rig_state *st,
                             int64_t now_ns,
                             int64_t timeout_ns,
                             const float nominal[3],
                             float ipd_m,
                             struct xrt_tracking_viewer_sample *out)
{
	memset(out, 0, sizeof(*out));
	out->struct_size = (uint32_t)sizeof(*out);
	out->head_orientation[3] = 1.0f;
	out->flags = XRT_TRACKING_SAMPLE_EYES_VALID | XRT_TRACKING_SAMPLE_HEAD_POSE_VALID;
	if (!st->have) {
		out->capture_ns = now_ns;
		for (int i = 0; i < 3; i++) {
			out->left_eye[i] = nominal[i];
			out->right_eye[i] = nominal[i];
		}
		out->left_eye[0] -= 0.5f * ipd_m;
		out->right_eye[0] += 0.5f * ipd_m;
	} else {
		const bool fresh = now_ns - st->capture_ns <= timeout_ns;
		out->capture_ns = fresh ? st->capture_ns : now_ns;
		memcpy(out->left_eye, st->last.left, sizeof(out->left_eye));
		memcpy(out->right_eye, st->last.right, sizeof(out->right_eye));
		if (fresh && st->last.tracking) {
			out->flags |= XRT_TRACKING_SAMPLE_TRACKING;
			out->confidence = 1.0f;
		}
	}
	for (int i = 0; i < 3; i++) {
		out->head_position[i] = 0.5f * (out->left_eye[i] + out->right_eye[i]);
	}
}


/*
 *
 * The receiver.
 *
 */

struct sim_tracking_rig
{
	struct os_thread_helper oth;
	struct os_mutex mutex; //!< guards state
	struct sim_tracking_rig_state state;
	rig_socket_t fd;
	uint16_t port;
	int64_t interval_ns;
	int64_t timeout_ns;
	float nominal[3];
	float ipd_m;
	const struct xrt_tracking_sink *sink;
	bool wsa;
};

static void
push_now(struct sim_tracking_rig *r)
{
	struct xrt_tracking_viewer_sample s;
	os_mutex_lock(&r->mutex);
	sim_tracking_rig_make_sample(&r->state, (int64_t)os_monotonic_get_ns(), r->timeout_ns, r->nominal, r->ipd_m,
	                             &s);
	os_mutex_unlock(&r->mutex);
	r->sink->push(r->sink, &s);
}

static void *
rig_run(void *ptr)
{
	struct sim_tracking_rig *r = (struct sim_tracking_rig *)ptr;
	os_thread_helper_name(&r->oth, "sim-tracking-rig");
	bool warned_bad = false;
	bool warned_order = false;
	int64_t last_push_ns = 0;
	const int64_t wait_us = r->interval_ns / 1000 > 0 ? r->interval_ns / 1000 : 1000;
	os_thread_helper_lock(&r->oth);
	while (os_thread_helper_is_running_locked(&r->oth)) {
		os_thread_helper_unlock(&r->oth);

		char buf[512];
		int got = 0;
		// select() bounds this wait (and so stop()'s join) to one push interval.
		fd_set rd;
		FD_ZERO(&rd);
		FD_SET(r->fd, &rd);
		struct timeval tv;
		tv.tv_sec = (long)(wait_us / 1000000);
		tv.tv_usec = (long)(wait_us % 1000000);
		if (select((int)r->fd + 1, &rd, NULL, NULL, &tv) > 0 && FD_ISSET(r->fd, &rd)) {
			got = (int)recv(r->fd, buf, (int)sizeof(buf), 0);
		}
		const int64_t now = (int64_t)os_monotonic_get_ns();
		if (got > 0) {
			struct sim_tracking_rig_msg m;
			bool taken = false;
			os_mutex_lock(&r->mutex);
			if (sim_tracking_rig_parse(buf, (size_t)got, &m)) {
				const uint64_t last_seq = r->state.last.seq;
				taken = sim_tracking_rig_accept(&r->state, &m, now, r->timeout_ns);
				if (!taken && !warned_order) {
					warned_order = true;
					U_LOG_W(
					    "sim-tracking rig: dropped datagram seq %llu, older than seq %llu "
					    "(a restarted rig must count from 0 or pause longer than "
					    "RIG_TIMEOUT_MS; further drops are counted, not logged).",
					    (unsigned long long)m.seq, (unsigned long long)last_seq);
				}
			} else {
				r->state.rejected++;
				if (!warned_bad) {
					warned_bad = true;
					U_LOG_W(
					    "sim-tracking rig: ignored a datagram that is not '" SIM_TRACKING_RIG_MAGIC
					    " <seq> <0|1> lx ly lz rx ry rz [t_ns]' (further ones are counted, not "
					    "logged).");
				}
			}
			os_mutex_unlock(&r->mutex);
			if (taken) {
				push_now(r);
				last_push_ns = now;
			}
		}
		if (now - last_push_ns >= r->interval_ns) {
			push_now(r);
			last_push_ns = now;
		}

		os_thread_helper_lock(&r->oth);
	}
	os_thread_helper_unlock(&r->oth);
	return NULL;
}

static void
rig_free(struct sim_tracking_rig *r)
{
	if (r->fd != RIG_BAD_SOCKET) {
		rig_close(r->fd);
	}
#ifdef XRT_OS_WINDOWS
	if (r->wsa) {
		WSACleanup();
	}
#endif
	os_mutex_destroy(&r->mutex);
	free(r);
}

struct sim_tracking_rig *
sim_tracking_rig_start(uint16_t port,
                       int64_t interval_ns,
                       int64_t timeout_ns,
                       const float nominal[3],
                       float ipd_m,
                       const struct xrt_tracking_sink *sink)
{
	struct sim_tracking_rig *r = calloc(1, sizeof(*r));
	if (r == NULL) {
		return NULL;
	}
	r->fd = RIG_BAD_SOCKET;
	r->port = port;
	r->interval_ns = interval_ns > 0 ? interval_ns : 16666667;
	r->timeout_ns = timeout_ns > 0 ? timeout_ns : 250000000;
	memcpy(r->nominal, nominal, sizeof(r->nominal));
	r->ipd_m = ipd_m;
	r->sink = sink;
	os_mutex_init(&r->mutex);

#ifdef XRT_OS_WINDOWS
	WSADATA wsa_data;
	if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
		U_LOG_W("sim-tracking rig: WSAStartup failed (%d).", WSAGetLastError());
		rig_free(r);
		return NULL;
	}
	r->wsa = true;
#endif
	r->fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (r->fd == RIG_BAD_SOCKET) {
		U_LOG_W("sim-tracking rig: socket() failed.");
		rig_free(r);
		return NULL;
	}
#ifdef XRT_OS_WINDOWS
	// No other process may bind the same port over us (Windows otherwise allows it with SO_REUSEADDR).
	BOOL excl = TRUE;
	setsockopt(r->fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof(excl));
#endif
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // loopback only: a rig is a local process
	if (bind(r->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		U_LOG_W("sim-tracking rig: cannot bind 127.0.0.1:%u (in use?) - set RIG_PORT to a free port.",
		        (unsigned)port);
		rig_free(r);
		return NULL;
	}
	// One sample synchronously, so the first locate after start() has data (not tracking yet).
	push_now(r);

	if (os_thread_helper_init(&r->oth) != 0) {
		rig_free(r);
		return NULL;
	}
	if (os_thread_helper_start(&r->oth, rig_run, r) != 0) {
		os_thread_helper_destroy(&r->oth);
		rig_free(r);
		return NULL;
	}
	return r;
}

void
sim_tracking_rig_stop(struct sim_tracking_rig **rig)
{
	if (rig == NULL || *rig == NULL) {
		return;
	}
	struct sim_tracking_rig *r = *rig;
	os_thread_helper_stop_and_wait(&r->oth);
	os_thread_helper_destroy(&r->oth);
	U_LOG_W("sim-tracking rig: stopped - %llu datagrams taken, %llu rejected, %llu out of order.",
	        (unsigned long long)r->state.received, (unsigned long long)r->state.rejected,
	        (unsigned long long)r->state.reordered);
	rig_free(r);
	*rig = NULL;
}

enum xrt_tracking_provider_status
sim_tracking_rig_status(struct sim_tracking_rig *r)
{
	if (r == NULL) {
		return XRT_TRACKING_PROVIDER_STATUS_STOPPED;
	}
	os_mutex_lock(&r->mutex);
	const bool fresh = r->state.have && (int64_t)os_monotonic_get_ns() - r->state.capture_ns <= r->timeout_ns;
	os_mutex_unlock(&r->mutex);
	return fresh ? XRT_TRACKING_PROVIDER_STATUS_RUNNING : XRT_TRACKING_PROVIDER_STATUS_NO_SOURCE;
}

void
sim_tracking_rig_get_state(struct sim_tracking_rig *r, struct sim_tracking_rig_state *out)
{
	memset(out, 0, sizeof(*out));
	if (r == NULL) {
		return;
	}
	os_mutex_lock(&r->mutex);
	*out = r->state;
	os_mutex_unlock(&r->mutex);
}
