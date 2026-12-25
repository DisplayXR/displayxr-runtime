// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link's client (see conv_link_client.h). POSIX.
 * @ingroup aux_conversion
 */

#include "conv_link_client.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CLC_MAX_STREAMS 8u

struct clc_stream
{
	uint64_t id;
	uint64_t generation;
	struct conv_link_buffer *buf;
};

struct conv_link_client
{
	int sock;
	const struct conv_link_buffer_ops *ops;
	pthread_mutex_t mtx;
	uint32_t next_request;
	bool broken; //!< the stream went out of step; every call fails
	struct conv_link_hello hello;
	struct clc_stream streams[CLC_MAX_STREAMS];
};

static struct clc_stream *
stream_slot(struct conv_link_client *cl, uint64_t id, bool create)
{
	for (uint32_t i = 0; i < CLC_MAX_STREAMS; i++) {
		if (cl->streams[i].id == id && id != 0) {
			return &cl->streams[i];
		}
	}
	if (!create) {
		return NULL;
	}
	for (uint32_t i = 0; i < CLC_MAX_STREAMS; i++) {
		if (cl->streams[i].id == 0) {
			cl->streams[i].id = id;
			return &cl->streams[i];
		}
	}
	return NULL;
}

/*!
 * One round trip with no descriptors either way. Locked by the caller.
 * @p reply_frame (optional) gets the reply's frame.
 */
static bool
round_trip_locked(struct conv_link_client *cl,
                  uint32_t type,
                  const void *req,
                  uint32_t req_bytes,
                  const int *fds,
                  uint32_t nfds,
                  uint32_t flags,
                  struct conv_link_buffer *after_send,
                  void *rep,
                  uint32_t rep_bytes,
                  struct conv_link_frame *reply_frame,
                  int *reply_fds,
                  uint32_t *reply_nfds)
{
	if (cl->broken) {
		return false;
	}
	const uint32_t rid = ++cl->next_request != 0 ? cl->next_request : ++cl->next_request;
	if (!conv_link_send(cl->sock, type, rid, flags, req, req_bytes, fds, nfds)) {
		cl->broken = true;
		return false;
	}
	if (after_send != NULL) {
		int unused = -1;
		if (!cl->ops->send(after_send, cl->sock, &unused)) {
			cl->broken = true;
			return false;
		}
	}
	struct conv_link_frame fr;
	int got[CONV_LINK_MAX_FDS];
	uint32_t ngot = 0;
	if (!conv_link_recv(cl->sock, &fr, rep, rep_bytes, got, CONV_LINK_MAX_FDS, &ngot) ||
	    fr.type != (type | CONV_LINK_MSG_REPLY_BIT) || fr.request_id != rid) {
		for (uint32_t i = 0; i < ngot; i++) {
			close(got[i]);
		}
		cl->broken = true;
		return false;
	}
	if (reply_fds != NULL) {
		for (uint32_t i = 0; i < ngot; i++) {
			reply_fds[i] = got[i];
		}
		*reply_nfds = ngot;
	} else {
		for (uint32_t i = 0; i < ngot; i++) {
			close(got[i]);
		}
	}
	if (reply_frame != NULL) {
		*reply_frame = fr;
	}
	return true;
}

xrt_result_t
conv_link_client_connect(int sock, const struct conv_link_buffer_ops *buffers, struct conv_link_client **out)
{
	if (sock < 0 || buffers == NULL || out == NULL) {
		if (sock >= 0) {
			close(sock);
		}
		return XRT_ERROR_ALLOCATION;
	}
	conv_link_socket_prepare(sock);
	struct conv_link_client *cl = (struct conv_link_client *)calloc(1, sizeof(*cl));
	if (cl == NULL) {
		close(sock);
		return XRT_ERROR_ALLOCATION;
	}
	cl->sock = sock;
	cl->ops = buffers;
	pthread_mutex_init(&cl->mtx, NULL);

	struct conv_link_hello h;
	memset(&h, 0, sizeof(h));
	h.struct_size = (uint32_t)sizeof(h);
	h.wire_version = CONV_LINK_VERSION_CURRENT;
	h.buffer_kind = buffers->kind;
	h.pid = (uint32_t)getpid();
	const bool ok =
	    round_trip_locked(cl, CONV_LINK_MSG_HELLO, &h, sizeof(h), NULL, 0, 0, NULL, &cl->hello, sizeof(cl->hello),
	                      NULL, NULL, NULL) &&
	    cl->hello.buffer_kind == buffers->kind &&
	    CONV_LINK_VERSION_MAJOR(cl->hello.wire_version) == CONV_LINK_VERSION_MAJOR(CONV_LINK_VERSION_CURRENT);
	if (!ok) {
		conv_link_client_destroy(&cl);
		return XRT_ERROR_IPC_FAILURE;
	}
	*out = cl;
	return XRT_SUCCESS;
}

void
conv_link_client_destroy(struct conv_link_client **cl_ptr)
{
	if (cl_ptr == NULL || *cl_ptr == NULL) {
		return;
	}
	struct conv_link_client *cl = *cl_ptr;
	*cl_ptr = NULL;
	close(cl->sock);
	for (uint32_t i = 0; i < CLC_MAX_STREAMS; i++) {
		if (cl->streams[i].buf != NULL) {
			cl->ops->release(cl->streams[i].buf);
		}
	}
	pthread_mutex_destroy(&cl->mtx);
	free(cl);
}

void
conv_link_client_hello_reply(struct conv_link_client *cl, struct conv_link_hello *out)
{
	pthread_mutex_lock(&cl->mtx);
	*out = cl->hello;
	pthread_mutex_unlock(&cl->mtx);
}

xrt_result_t
conv_link_client_task_desc(struct conv_link_client *cl, uint32_t task, struct xrt_conv_wire_task_desc *out)
{
	struct conv_link_task_req r;
	memset(&r, 0, sizeof(r));
	r.struct_size = (uint32_t)sizeof(r);
	r.wire_version = CONV_LINK_VERSION_CURRENT;
	r.task = task;
	pthread_mutex_lock(&cl->mtx);
	const bool ok = round_trip_locked(cl, CONV_LINK_MSG_TASK_DESC, &r, sizeof(r), NULL, 0, 0, NULL, out,
	                                  sizeof(*out), NULL, NULL, NULL);
	pthread_mutex_unlock(&cl->mtx);
	return ok ? XRT_SUCCESS : XRT_ERROR_IPC_FAILURE;
}

xrt_result_t
conv_link_client_warm(struct conv_link_client *cl, uint32_t task, uint32_t *out_prev, uint32_t *out_state)
{
	struct conv_link_task_req r;
	memset(&r, 0, sizeof(r));
	r.struct_size = (uint32_t)sizeof(r);
	r.wire_version = CONV_LINK_VERSION_CURRENT;
	r.task = task;
	struct conv_link_status st;
	pthread_mutex_lock(&cl->mtx);
	const bool ok = round_trip_locked(cl, CONV_LINK_MSG_WARM, &r, sizeof(r), NULL, 0, 0, NULL, &st, sizeof(st),
	                                  NULL, NULL, NULL);
	pthread_mutex_unlock(&cl->mtx);
	if (!ok) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (out_prev != NULL) {
		*out_prev = st.prev;
	}
	if (out_state != NULL) {
		*out_state = st.state;
	}
	return (xrt_result_t)st.result;
}

xrt_result_t
conv_link_client_stream_create(struct conv_link_client *cl,
                               const struct xrt_conv_wire_stream_desc *desc,
                               struct xrt_conv_wire_stream_created *out)
{
	struct conv_link_stream_created rep;
	pthread_mutex_lock(&cl->mtx);
	bool ok = round_trip_locked(cl, CONV_LINK_MSG_STREAM_CREATE, desc, (uint32_t)sizeof(*desc), NULL, 0, 0, NULL,
	                            &rep, sizeof(rep), NULL, NULL, NULL);
	if (ok && rep.result == XRT_SUCCESS && stream_slot(cl, rep.created.stream_id, true) == NULL) {
		ok = false; // more streams than this client tracks: the server has one we cannot use
	}
	pthread_mutex_unlock(&cl->mtx);
	if (!ok) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (rep.result == XRT_SUCCESS && out != NULL) {
		*out = rep.created;
	}
	return (xrt_result_t)rep.result;
}

xrt_result_t
conv_link_client_stream_destroy(struct conv_link_client *cl, uint64_t stream_id)
{
	struct conv_link_stream_req r;
	memset(&r, 0, sizeof(r));
	r.struct_size = (uint32_t)sizeof(r);
	r.wire_version = CONV_LINK_VERSION_CURRENT;
	r.stream_id = stream_id;
	struct conv_link_status st;
	pthread_mutex_lock(&cl->mtx);
	const bool ok = round_trip_locked(cl, CONV_LINK_MSG_STREAM_DESTROY, &r, sizeof(r), NULL, 0, 0, NULL, &st,
	                                  sizeof(st), NULL, NULL, NULL);
	struct clc_stream *s = stream_slot(cl, stream_id, false);
	if (s != NULL) {
		if (s->buf != NULL) {
			cl->ops->release(s->buf);
		}
		memset(s, 0, sizeof(*s));
	}
	pthread_mutex_unlock(&cl->mtx);
	return ok ? (xrt_result_t)st.result : XRT_ERROR_IPC_FAILURE;
}

xrt_result_t
conv_link_client_submit(struct conv_link_client *cl,
                        const struct conv_link_submit *sub,
                        struct conv_link_buffer *buf,
                        int sync_fd,
                        uint64_t *out_frame_id)
{
	if (sub == NULL || buf == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	struct conv_link_submit s = *sub;
	s.struct_size = (uint32_t)sizeof(s);
	s.wire_version = CONV_LINK_VERSION_CURRENT;
	s.has_sync_fd = sync_fd >= 0 ? 1u : 0u;

	const bool shm = cl->ops->kind == CONV_LINK_BUFFER_SHM;
	int fds[2];
	uint32_t nfds = 0;
	struct conv_link_submitted rep;

	pthread_mutex_lock(&cl->mtx);
	if (shm) {
		int fd = -1;
		if (!cl->ops->send(buf, cl->sock, &fd)) {
			pthread_mutex_unlock(&cl->mtx);
			return XRT_ERROR_ALLOCATION;
		}
		fds[nfds++] = fd;
	}
	if (sync_fd >= 0) {
		fds[nfds++] = sync_fd;
	}
	const bool ok =
	    round_trip_locked(cl, CONV_LINK_MSG_SUBMIT, &s, sizeof(s), fds, nfds, CONV_LINK_FRAME_HAS_BUFFER,
	                      shm ? NULL : buf, &rep, sizeof(rep), NULL, NULL, NULL);
	pthread_mutex_unlock(&cl->mtx);
	if (!ok) {
		return XRT_ERROR_IPC_FAILURE;
	}
	if (rep.result == XRT_SUCCESS && out_frame_id != NULL) {
		*out_frame_id = rep.frame_id;
	}
	return (xrt_result_t)rep.result;
}

xrt_result_t
conv_link_client_acquire(struct conv_link_client *cl,
                         uint64_t stream_id,
                         bool only_newer,
                         struct conv_link_result *out,
                         struct conv_link_buffer **out_buf)
{
	struct conv_link_acquire a;
	memset(&a, 0, sizeof(a));
	a.struct_size = (uint32_t)sizeof(a);
	a.wire_version = CONV_LINK_VERSION_CURRENT;
	a.stream_id = stream_id;
	a.only_newer = only_newer ? 1u : 0u;

	struct conv_link_result rep;
	struct conv_link_frame fr;
	int fds[CONV_LINK_MAX_FDS];
	uint32_t nfds = 0;
	xrt_result_t xret = XRT_ERROR_IPC_FAILURE;

	pthread_mutex_lock(&cl->mtx);
	struct clc_stream *s = stream_slot(cl, stream_id, false);
	if (s == NULL) {
		pthread_mutex_unlock(&cl->mtx);
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	if (!round_trip_locked(cl, CONV_LINK_MSG_ACQUIRE, &a, sizeof(a), NULL, 0, 0, NULL, &rep, sizeof(rep), &fr, fds,
	                       &nfds)) {
		pthread_mutex_unlock(&cl->mtx);
		return XRT_ERROR_IPC_FAILURE;
	}
	xret = (xrt_result_t)rep.result;
	if ((fr.flags & CONV_LINK_FRAME_HAS_BUFFER) != 0) {
		// A new export buffer follows (SHM: it is the frame's descriptor).
		struct conv_link_image img = rep.image;
		struct conv_link_buffer *nb = NULL;
		const int fd = nfds > 0 ? fds[0] : -1;
		for (uint32_t i = 1; i < nfds; i++) {
			close(fds[i]);
		}
		if (!cl->ops->recv(cl->sock, fd, &img, &nb)) {
			cl->broken = true;
			pthread_mutex_unlock(&cl->mtx);
			return XRT_ERROR_IPC_FAILURE;
		}
		if (s->buf != NULL) {
			cl->ops->release(s->buf);
		}
		s->buf = nb;
		s->generation = rep.export_generation;
	} else {
		for (uint32_t i = 0; i < nfds; i++) {
			close(fds[i]);
		}
	}
	if (xret == XRT_SUCCESS && (s->buf == NULL || s->generation != rep.export_generation)) {
		xret = XRT_ERROR_IPC_FAILURE; // a result in a buffer we never received
	}
	if (xret == XRT_SUCCESS) {
		if (out != NULL) {
			*out = rep;
		}
		if (out_buf != NULL) {
			*out_buf = s->buf;
		}
	}
	pthread_mutex_unlock(&cl->mtx);
	return xret;
}
