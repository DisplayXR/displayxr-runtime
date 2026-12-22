// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link's server (see conv_link_server.h). POSIX.
 * @ingroup aux_conversion
 */

#include "conv_link_server.h"

#include "conv_core.h"
#include "conv_stream.h"

#include "util/u_logging.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

//! Streams one connection may hold (the core has its own, lower, limits).
#define CLS_MAX_STREAMS 8u

struct cls_stream
{
	bool used;
	uint64_t id; //!< the core's stream id (the wire's id)
	struct conv_link_buffer *export_buf;
	struct conv_link_image export_img;
	uint64_t export_generation;
	uint64_t sent_generation; //!< the last generation this connection's client received
};

struct cls_conn
{
	struct conv_link_server *srv;
	pthread_t thread;
	bool started; //!< thread created (join it)
	bool done;    //!< thread finished; guarded by srv->mtx
	int sock;     //!< guarded by srv->mtx; -1 once closed
	uint64_t client_id;
	bool hello;
	struct cls_stream streams[CLS_MAX_STREAMS];
};

struct conv_link_server
{
	struct conv_link_server_config cfg;
	pthread_mutex_t mtx;
	bool stopping;
	uint64_t next_client;
	uint32_t conn_count; //!< slots allocated
	struct cls_conn **conns;
};


/*
 *
 * Streams of a connection.
 *
 */

static struct cls_stream *
find_stream(struct cls_conn *c, uint64_t id)
{
	if (id == 0) {
		return NULL;
	}
	for (uint32_t i = 0; i < CLS_MAX_STREAMS; i++) {
		if (c->streams[i].used && c->streams[i].id == id) {
			return &c->streams[i];
		}
	}
	return NULL;
}

static void
drop_stream(struct cls_conn *c, struct cls_stream *s, bool destroy_in_core)
{
	const struct conv_link_buffer_ops *ops = c->srv->cfg.buffers;
	if (destroy_in_core) {
		(void)conv_core_stream_destroy(c->srv->cfg.core, s->id);
	}
	if (s->export_buf != NULL) {
		ops->release(s->export_buf);
	}
	memset(s, 0, sizeof(*s));
}


/*
 *
 * Replies.
 *
 */

static bool
reply(struct cls_conn *c, const struct conv_link_frame *req, const void *payload, uint32_t bytes)
{
	return conv_link_send(c->sock, req->type | CONV_LINK_MSG_REPLY_BIT, req->request_id, 0, payload, bytes, NULL,
	                      0);
}

static bool
reply_status(struct cls_conn *c, const struct conv_link_frame *req, xrt_result_t xret, uint32_t prev, uint32_t state)
{
	struct conv_link_status st;
	memset(&st, 0, sizeof(st));
	st.struct_size = (uint32_t)sizeof(st);
	st.wire_version = CONV_LINK_VERSION_CURRENT;
	st.result = (int32_t)xret;
	st.prev = prev;
	st.state = state;
	return reply(c, req, &st, sizeof(st));
}


/*
 *
 * Handlers. Each returns false only when the connection must close.
 *
 */

static bool
on_hello(struct cls_conn *c, const struct conv_link_frame *req, const struct conv_link_hello *in)
{
	struct conv_link_hello out;
	memset(&out, 0, sizeof(out));
	out.struct_size = (uint32_t)sizeof(out);
	out.wire_version = CONV_LINK_VERSION_CURRENT;
	out.pid = (uint32_t)getpid();

	const bool ok =
	    CONV_LINK_VERSION_MAJOR(in->wire_version) == CONV_LINK_VERSION_MAJOR(CONV_LINK_VERSION_CURRENT) &&
	    in->buffer_kind == c->srv->cfg.buffers->kind;
	if (ok) {
		out.buffer_kind = c->srv->cfg.buffers->kind;
		out.client_id = c->client_id;
		struct xrt_conv_wire_generation gen;
		memset(&gen, 0, sizeof(gen));
		conv_core_get_generation(c->srv->cfg.core, &gen);
		out.generation = gen.conv_gen;
		c->hello = true;
		U_LOG_I("[conv-link] client %llu (pid %u) connected", (unsigned long long)c->client_id, in->pid);
	} else {
		U_LOG_W("[conv-link] refused a client (pid %u): wire 0x%x / buffer kind %u, want 0x%x / %u", in->pid,
		        in->wire_version, in->buffer_kind, CONV_LINK_VERSION_CURRENT, c->srv->cfg.buffers->kind);
	}
	(void)reply(c, req, &out, sizeof(out));
	return ok;
}

static bool
on_task_desc(struct cls_conn *c, const struct conv_link_frame *req, const struct conv_link_task_req *in)
{
	struct xrt_conv_wire_task_desc d;
	memset(&d, 0, sizeof(d));
	conv_core_get_task_desc(c->srv->cfg.core, in->task, &d);
	d.struct_size = (uint32_t)sizeof(d);
	d.family_version = XRT_CONV_WIRE_FAMILY_VERSION_CURRENT;
	return reply(c, req, &d, sizeof(d));
}

static bool
on_warm(struct cls_conn *c, const struct conv_link_frame *req, const struct conv_link_task_req *in)
{
	uint32_t prev = 0, state = 0;
	const xrt_result_t xret = conv_core_warm_task_explicit(c->srv->cfg.core, in->task, &prev, &state);
	return reply_status(c, req, xret, prev, state);
}

static bool
on_stream_create(struct cls_conn *c, const struct conv_link_frame *req, const struct xrt_conv_wire_stream_desc *in)
{
	struct conv_link_stream_created out;
	memset(&out, 0, sizeof(out));
	out.struct_size = (uint32_t)sizeof(out);
	out.wire_version = CONV_LINK_VERSION_CURRENT;

	struct cls_stream *slot = NULL;
	for (uint32_t i = 0; i < CLS_MAX_STREAMS && slot == NULL; i++) {
		if (!c->streams[i].used) {
			slot = &c->streams[i];
		}
	}
	if (slot == NULL) {
		out.result = (int32_t)XRT_ERROR_CLIENT_LIMIT_REACHED;
		return reply(c, req, &out, sizeof(out));
	}

	struct xrt_conv_wire_stream_desc sd = *in;
	sd.struct_size = (uint32_t)sizeof(sd);
	sd.family_version = XRT_CONV_WIRE_FAMILY_VERSION_CURRENT;
	sd.export_memory_kind = 0; // the link's buffer kind is the export
	if (sd.views_layout != XRT_CONV_VIEWS_ROW) {
		sd.views_layout = XRT_CONV_VIEWS_ROW; // v1 exports one RGBA8 image
	}

	struct conv_stream_options opts;
	memset(&opts, 0, sizeof(opts));
	opts.priority = 0;
	opts.source_format = XRT_CONV_FMT_RGBA8_UNORM;
	// No display in this process yet: the nominal viewer. The client's own
	// eyes reach the stream in a later slice (a per-frame eyes field).
	opts.eyes_dp = CONV_EYES_DP_NONE;

	xrt_result_t xret = conv_core_stream_create(c->srv->cfg.core, c->client_id, &sd, &opts, &out.created);
	out.result = (int32_t)xret;
	if (xret == XRT_SUCCESS) {
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		slot->id = out.created.stream_id;
	}
	return reply(c, req, &out, sizeof(out));
}

static bool
on_stream_destroy(struct cls_conn *c, const struct conv_link_frame *req, const struct conv_link_stream_req *in)
{
	struct cls_stream *s = find_stream(c, in->stream_id);
	if (s == NULL) {
		return reply_status(c, req, XRT_ERROR_OUTPUT_REQUEST_FAILURE, 0, 0);
	}
	drop_stream(c, s, true);
	return reply_status(c, req, XRT_SUCCESS, 0, 0);
}

static xrt_result_t
submit_copy(struct cls_conn *c,
            struct cls_stream *s,
            const struct conv_link_submit *in,
            struct conv_link_buffer *buf,
            uint64_t *out_frame_id)
{
	struct conv_core *core = c->srv->cfg.core;
	const struct conv_link_buffer_ops *ops = c->srv->cfg.buffers;

	struct conv_submit_layout lay;
	memset(&lay, 0, sizeof(lay));
	lay.image_count = 1;
	lay.width[0] = in->image.width;
	lay.height[0] = in->image.height;
	lay.format[0] = XRT_CONV_FMT_RGBA8_UNORM;
	lay.color_space[0] = XRT_CONV_CS_SRGB;
	lay.role[0] = XRT_CONV_IMG_COLOR;
	struct conv_submit_slot slot;
	memset(&slot, 0, sizeof(slot));
	xrt_result_t xret = conv_core_stream_begin_submit(core, s->id, &lay, &slot);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	const struct xrt_conv_image *dst = &slot.images[0];
	if (dst->memory_kind != XRT_CONV_MEM_CPU || dst->cpu_ptr == NULL || dst->width < in->image.width ||
	    dst->height < in->image.height) {
		// A GPU slot image (a GPU allocator in this process) is the next slice's import.
		conv_core_stream_abort_submit(core, s->id, slot.slot);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	uint8_t *src = NULL;
	uint32_t src_stride = 0;
	if (!ops->lock(buf, false, &src, &src_stride)) {
		conv_core_stream_abort_submit(core, s->id, slot.slot);
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	const uint32_t dst_stride = dst->row_stride != 0 ? dst->row_stride : dst->width * 4u;
	conv_link_copy_rows((uint8_t *)dst->cpu_ptr, dst_stride, src, src_stride, in->image.width, in->image.height, 4);
	ops->unlock(buf);

	struct conv_frame_submit fr;
	memset(&fr, 0, sizeof(fr));
	fr.source_time = in->source_time;
	fr.frame_flags = in->frame_flags;
	fr.focal_px = in->focal_px;
	fr.strength = 1.0f;
	if (in->rect_valid != 0 && in->rect_size[0] > 0.0f && in->rect_size[1] > 0.0f) {
		fr.rect_valid = true;
		memcpy(fr.rect_center, in->rect_center, sizeof(fr.rect_center));
		fr.rect_w_m = in->rect_size[0];
		fr.rect_h_m = in->rect_size[1];
	}
	return conv_core_stream_commit_submit(core, s->id, slot.slot, &fr, out_frame_id);
}

static bool
on_submit(
    struct cls_conn *c, const struct conv_link_frame *req, const struct conv_link_submit *in, int *fds, uint32_t nfds)
{
	const struct conv_link_buffer_ops *ops = c->srv->cfg.buffers;
	const bool shm = ops->kind == CONV_LINK_BUFFER_SHM;
	const uint32_t want_fds = (shm ? 1u : 0u) + (in->has_sync_fd != 0 ? 1u : 0u);
	if ((req->flags & CONV_LINK_FRAME_HAS_BUFFER) == 0 || nfds != want_fds) {
		U_LOG_W("[conv-link] client %llu: malformed submit (flags 0x%x, %u fds, want %u)",
		        (unsigned long long)c->client_id, req->flags, nfds, want_fds);
		for (uint32_t i = 0; i < nfds; i++) {
			close(fds[i]);
		}
		return false; // the stream is out of step: close
	}
	int buf_fd = shm ? fds[0] : -1;
	int sync_fd = in->has_sync_fd != 0 ? fds[shm ? 1 : 0] : -1;

	// The buffer always comes off the socket, valid request or not, to stay in step.
	struct conv_link_image img = in->image;
	struct conv_link_buffer *buf = NULL;
	const bool got = ops->recv(c->sock, buf_fd, &img, &buf);
	if (!got && !shm) {
		if (sync_fd >= 0) {
			close(sync_fd);
		}
		return false; // an AHB transfer that failed leaves the stream out of step
	}

	struct conv_link_submitted out;
	memset(&out, 0, sizeof(out));
	out.struct_size = (uint32_t)sizeof(out);
	out.wire_version = CONV_LINK_VERSION_CURRENT;

	xrt_result_t xret = XRT_SUCCESS;
	struct cls_stream *s = find_stream(c, in->stream_id);
	if (!got) {
		xret = XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	} else if (s == NULL) {
		xret = XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	} else if (in->image.format != XRT_CONV_FMT_RGBA8_UNORM && in->image.format != XRT_CONV_FMT_RGBA8_SRGB) {
		xret = XRT_ERROR_FEATURE_NOT_SUPPORTED;
	} else if (!conv_link_wait_sync_fd(sync_fd, c->srv->cfg.sync_wait_ms)) {
		xret = XRT_TIMEOUT; // the producer's GPU is late: drop this frame (latest-wins)
	} else {
		xret = submit_copy(c, s, in, buf, &out.frame_id);
	}
	if (sync_fd >= 0) {
		close(sync_fd);
	}
	if (buf != NULL) {
		ops->release(buf);
	}
	out.result = (int32_t)xret;
	return reply(c, req, &out, sizeof(out));
}

//! The result's image the stream exports: views for a VIEWS task, else depth.
static const struct xrt_conv_image *
primary_of(const struct conv_result *r, uint32_t *out_written)
{
	if ((r->written & XRT_CONV_OUT_VIEWS) != 0 && r->views.memory_kind != 0) {
		*out_written = XRT_CONV_OUT_VIEWS;
		return &r->views;
	}
	if ((r->written & XRT_CONV_OUT_DEPTH) != 0 && r->depth.memory_kind != 0) {
		*out_written = XRT_CONV_OUT_DEPTH;
		return &r->depth;
	}
	return NULL;
}

static xrt_result_t
export_result(struct cls_conn *c, struct cls_stream *s, const struct conv_result *r, struct conv_link_result *out)
{
	const struct conv_link_buffer_ops *ops = c->srv->cfg.buffers;
	uint32_t written = 0;
	const struct xrt_conv_image *src = primary_of(r, &written);
	if (src == NULL) {
		return XRT_ERROR_NO_IMAGE_AVAILABLE;
	}
	const uint32_t bpp = conv_link_format_bpp(src->format);
	if (src->memory_kind != XRT_CONV_MEM_CPU || src->cpu_ptr == NULL || bpp == 0) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED; // a GPU result: the next slice's export
	}

	if (s->export_buf == NULL || s->export_img.width != src->width || s->export_img.height != src->height ||
	    s->export_img.format != src->format) {
		struct conv_link_image img;
		memset(&img, 0, sizeof(img));
		img.width = src->width;
		img.height = src->height;
		img.format = src->format;
		struct conv_link_buffer *nb = NULL;
		if (!ops->alloc(&img, &nb)) {
			return XRT_ERROR_ALLOCATION;
		}
		if (s->export_buf != NULL) {
			ops->release(s->export_buf);
		}
		s->export_buf = nb;
		s->export_img = img;
		s->export_generation++;
	}

	uint8_t *dst = NULL;
	uint32_t dst_stride = 0;
	if (!ops->lock(s->export_buf, true, &dst, &dst_stride)) {
		return XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	}
	const uint32_t src_stride = src->row_stride != 0 ? src->row_stride : src->width * bpp;
	conv_link_copy_rows(dst, dst_stride, (const uint8_t *)src->cpu_ptr, src_stride, src->width, src->height, bpp);
	ops->unlock(s->export_buf);

	out->written = written;
	out->frame_id = r->frame_id;
	out->source_time = r->source_time;
	out->latency_ns = r->latency_ns;
	out->export_generation = s->export_generation;
	out->image = s->export_img;
	out->view_count = r->views_info.view_count;
	out->views_layout = r->views_info.layout;
	out->discontinuity = r->discontinuity ? 1u : 0u;
	out->provisional = r->provisional ? 1u : 0u;
	out->baseline_m = r->views_info.baseline_m;
	return XRT_SUCCESS;
}

static bool
on_acquire(struct cls_conn *c, const struct conv_link_frame *req, const struct conv_link_acquire *in)
{
	struct conv_core *core = c->srv->cfg.core;
	const struct conv_link_buffer_ops *ops = c->srv->cfg.buffers;

	struct conv_link_result out;
	memset(&out, 0, sizeof(out));
	out.struct_size = (uint32_t)sizeof(out);
	out.wire_version = CONV_LINK_VERSION_CURRENT;

	struct cls_stream *s = find_stream(c, in->stream_id);
	xrt_result_t xret = XRT_ERROR_OUTPUT_REQUEST_FAILURE;
	if (s != NULL) {
		struct conv_result r;
		memset(&r, 0, sizeof(r));
		xret = conv_core_stream_acquire(core, s->id, in->only_newer != 0, &r);
		if (xret == XRT_SUCCESS) {
			xret = export_result(c, s, &r, &out);
			conv_core_stream_release(core, s->id, r.ring_slot);
		}
	}
	out.result = (int32_t)xret;

	const bool send_buf = xret == XRT_SUCCESS && s->export_generation != s->sent_generation;
	if (!send_buf) {
		return reply(c, req, &out, sizeof(out));
	}
	int fd = -1;
	if (ops->kind == CONV_LINK_BUFFER_SHM && !ops->send(s->export_buf, c->sock, &fd)) {
		return false;
	}
	if (!conv_link_send(c->sock, req->type | CONV_LINK_MSG_REPLY_BIT, req->request_id, CONV_LINK_FRAME_HAS_BUFFER,
	                    &out, sizeof(out), fd >= 0 ? &fd : NULL, fd >= 0 ? 1u : 0u)) {
		return false;
	}
	if (ops->kind != CONV_LINK_BUFFER_SHM && !ops->send(s->export_buf, c->sock, &fd)) {
		return false;
	}
	s->sent_generation = s->export_generation;
	return true;
}


/*
 *
 * Connection thread.
 *
 */

static bool
dispatch(struct cls_conn *c, const struct conv_link_frame *fr, const uint8_t *payload, int *fds, uint32_t nfds)
{
	if (!c->hello && fr->type != CONV_LINK_MSG_HELLO) {
		for (uint32_t i = 0; i < nfds; i++) {
			close(fds[i]);
		}
		return false;
	}
	switch (fr->type) {
	case CONV_LINK_MSG_HELLO: return on_hello(c, fr, (const struct conv_link_hello *)(const void *)payload);
	case CONV_LINK_MSG_TASK_DESC:
		return on_task_desc(c, fr, (const struct conv_link_task_req *)(const void *)payload);
	case CONV_LINK_MSG_WARM: return on_warm(c, fr, (const struct conv_link_task_req *)(const void *)payload);
	case CONV_LINK_MSG_STREAM_CREATE:
		return on_stream_create(c, fr, (const struct xrt_conv_wire_stream_desc *)(const void *)payload);
	case CONV_LINK_MSG_STREAM_DESTROY:
		return on_stream_destroy(c, fr, (const struct conv_link_stream_req *)(const void *)payload);
	case CONV_LINK_MSG_SUBMIT:
		return on_submit(c, fr, (const struct conv_link_submit *)(const void *)payload, fds, nfds);
	case CONV_LINK_MSG_ACQUIRE: return on_acquire(c, fr, (const struct conv_link_acquire *)(const void *)payload);
	default: return false;
	}
}

static void *
conn_main(void *ptr)
{
	struct cls_conn *c = (struct cls_conn *)ptr;
	struct conv_link_server *srv = c->srv;

	// Big enough for every request payload (the largest is the stream desc / submit).
	_Alignas(8) uint8_t payload[CONV_LINK_MAX_PAYLOAD];
	for (;;) {
		struct conv_link_frame fr;
		int fds[CONV_LINK_MAX_FDS];
		uint32_t nfds = 0;
		if (!conv_link_recv(c->sock, &fr, payload, sizeof(payload), fds, CONV_LINK_MAX_FDS, &nfds)) {
			break;
		}
		const bool ok = (fr.type & CONV_LINK_MSG_REPLY_BIT) == 0 && fr.request_id != 0 &&
		                (nfds == 0 || fr.type == CONV_LINK_MSG_SUBMIT) && dispatch(c, &fr, payload, fds, nfds);
		if (!ok) {
			// A frame that reached dispatch() had its descriptors consumed
			// there (on_submit owns them; nothing else accepts any). One
			// that did not is closed here.
			const bool dispatched = (fr.type & CONV_LINK_MSG_REPLY_BIT) == 0 && fr.request_id != 0 &&
			                        (nfds == 0 || fr.type == CONV_LINK_MSG_SUBMIT);
			if (!dispatched) {
				for (uint32_t i = 0; i < nfds; i++) {
					close(fds[i]);
				}
			}
			break;
		}
	}

	for (uint32_t i = 0; i < CLS_MAX_STREAMS; i++) {
		if (c->streams[i].used) {
			drop_stream(c, &c->streams[i], false);
		}
	}
	conv_core_client_gone(srv->cfg.core, c->client_id);
	U_LOG_I("[conv-link] client %llu disconnected", (unsigned long long)c->client_id);

	pthread_mutex_lock(&srv->mtx);
	close(c->sock);
	c->sock = -1;
	c->done = true;
	pthread_mutex_unlock(&srv->mtx);
	return NULL;
}


/*
 *
 * Exported.
 *
 */

xrt_result_t
conv_link_server_create(const struct conv_link_server_config *cfg, struct conv_link_server **out)
{
	if (cfg == NULL || cfg->core == NULL || cfg->buffers == NULL || out == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	struct conv_link_server *srv = (struct conv_link_server *)calloc(1, sizeof(*srv));
	if (srv == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	srv->cfg = *cfg;
	if (srv->cfg.max_connections == 0) {
		srv->cfg.max_connections = 16;
	}
	if (srv->cfg.sync_wait_ms <= 0) {
		srv->cfg.sync_wait_ms = 100;
	}
	srv->next_client = srv->cfg.first_client_id != 0 ? srv->cfg.first_client_id : 1;
	srv->conns = (struct cls_conn **)calloc(srv->cfg.max_connections, sizeof(*srv->conns));
	if (srv->conns == NULL) {
		free(srv);
		return XRT_ERROR_ALLOCATION;
	}
	pthread_mutex_init(&srv->mtx, NULL);
	*out = srv;
	return XRT_SUCCESS;
}

//! Join and free finished connections. Called with srv->mtx held.
static void
reap_locked(struct conv_link_server *srv)
{
	for (uint32_t i = 0; i < srv->cfg.max_connections; i++) {
		struct cls_conn *c = srv->conns[i];
		if (c != NULL && c->done) {
			pthread_join(c->thread, NULL);
			free(c);
			srv->conns[i] = NULL;
		}
	}
}

xrt_result_t
conv_link_server_serve(struct conv_link_server *srv, int sock)
{
	if (srv == NULL || sock < 0) {
		if (sock >= 0) {
			close(sock);
		}
		return XRT_ERROR_ALLOCATION;
	}
	conv_link_socket_prepare(sock);

	pthread_mutex_lock(&srv->mtx);
	reap_locked(srv);
	int free_slot = -1;
	for (uint32_t i = 0; i < srv->cfg.max_connections && free_slot < 0; i++) {
		if (srv->conns[i] == NULL) {
			free_slot = (int)i;
		}
	}
	if (srv->stopping || free_slot < 0) {
		pthread_mutex_unlock(&srv->mtx);
		close(sock);
		return XRT_ERROR_CLIENT_LIMIT_REACHED;
	}
	struct cls_conn *c = (struct cls_conn *)calloc(1, sizeof(*c));
	if (c == NULL) {
		pthread_mutex_unlock(&srv->mtx);
		close(sock);
		return XRT_ERROR_ALLOCATION;
	}
	c->srv = srv;
	c->sock = sock;
	c->client_id = srv->next_client++;
	if (pthread_create(&c->thread, NULL, conn_main, c) != 0) {
		pthread_mutex_unlock(&srv->mtx);
		close(sock);
		free(c);
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}
	c->started = true;
	srv->conns[free_slot] = c;
	pthread_mutex_unlock(&srv->mtx);
	return XRT_SUCCESS;
}

uint32_t
conv_link_server_connection_count(struct conv_link_server *srv)
{
	uint32_t n = 0;
	pthread_mutex_lock(&srv->mtx);
	for (uint32_t i = 0; i < srv->cfg.max_connections; i++) {
		if (srv->conns[i] != NULL && !srv->conns[i]->done) {
			n++;
		}
	}
	pthread_mutex_unlock(&srv->mtx);
	return n;
}

void
conv_link_server_destroy(struct conv_link_server **srv_ptr)
{
	if (srv_ptr == NULL || *srv_ptr == NULL) {
		return;
	}
	struct conv_link_server *srv = *srv_ptr;
	*srv_ptr = NULL;

	pthread_mutex_lock(&srv->mtx);
	srv->stopping = true;
	for (uint32_t i = 0; i < srv->cfg.max_connections; i++) {
		struct cls_conn *c = srv->conns[i];
		if (c != NULL && c->sock >= 0) {
			(void)shutdown(c->sock, SHUT_RDWR); // unblocks its recv; the thread closes it
		}
	}
	pthread_mutex_unlock(&srv->mtx);

	for (uint32_t i = 0; i < srv->cfg.max_connections; i++) {
		struct cls_conn *c = srv->conns[i];
		if (c != NULL) {
			pthread_join(c->thread, NULL);
			free(c);
			srv->conns[i] = NULL;
		}
	}
	pthread_mutex_destroy(&srv->mtx);
	free(srv->conns);
	free(srv);
}
