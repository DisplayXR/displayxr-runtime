// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link wire's framing over an AF_UNIX stream socket
 *         (see conv_link_wire.h). POSIX only.
 * @ingroup aux_conversion
 */

#include "conv_link_wire.h"
#include "conv_link_buffer.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
// macOS has no MSG_NOSIGNAL; SIGPIPE is ignored per socket there (SO_NOSIGPIPE).
#define MSG_NOSIGNAL 0
#endif

uint32_t
conv_link_format_bpp(uint32_t conv_fmt)
{
	switch (conv_fmt) {
	case XRT_CONV_FMT_RGBA8_UNORM:
	case XRT_CONV_FMT_RGBA8_SRGB:
	case XRT_CONV_FMT_BGRA8_UNORM:
	case XRT_CONV_FMT_BGRA8_SRGB:
	case XRT_CONV_FMT_R32_FLOAT: return 4;
	case XRT_CONV_FMT_R16_FLOAT:
	case XRT_CONV_FMT_R16_UNORM: return 2;
	case XRT_CONV_FMT_R8_UNORM: return 1;
	case XRT_CONV_FMT_RGBA16_FLOAT: return 8;
	default: return 0;
	}
}

static void
close_fds(int *fds, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (fds[i] >= 0) {
			close(fds[i]);
			fds[i] = -1;
		}
	}
}

static bool
read_exact(int sock, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	while (len > 0) {
		ssize_t r = recv(sock, p, len, 0);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r <= 0) {
			return false;
		}
		p += r;
		len -= (size_t)r;
	}
	return true;
}

static bool
write_rest(int sock, const uint8_t *p, size_t len)
{
	while (len > 0) {
		ssize_t r = send(sock, p, len, MSG_NOSIGNAL);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r <= 0) {
			return false;
		}
		p += r;
		len -= (size_t)r;
	}
	return true;
}

bool
conv_link_send(int sock,
               uint32_t type,
               uint32_t request_id,
               uint32_t flags,
               const void *payload,
               uint32_t payload_bytes,
               const int *fds,
               uint32_t fd_count)
{
	if (sock < 0 || payload_bytes > CONV_LINK_MAX_PAYLOAD || fd_count > CONV_LINK_MAX_FDS ||
	    (payload_bytes > 0 && payload == NULL) || (fd_count > 0 && fds == NULL)) {
		return false;
	}

	uint8_t buf[sizeof(struct conv_link_frame) + CONV_LINK_MAX_PAYLOAD];
	struct conv_link_frame fr;
	memset(&fr, 0, sizeof(fr));
	fr.magic = CONV_LINK_MAGIC;
	fr.type = type;
	fr.request_id = request_id;
	fr.payload_bytes = payload_bytes;
	fr.fd_count = fd_count;
	fr.flags = flags;
	memcpy(buf, &fr, sizeof(fr));
	if (payload_bytes > 0) {
		memcpy(buf + sizeof(fr), payload, payload_bytes);
	}
	const size_t total = sizeof(fr) + payload_bytes;

	struct iovec iov;
	iov.iov_base = buf;
	iov.iov_len = total;

	union {
		struct cmsghdr align;
		char buf[CMSG_SPACE(sizeof(int) * CONV_LINK_MAX_FDS)];
	} ctrl;
	memset(&ctrl, 0, sizeof(ctrl));

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	if (fd_count > 0) {
		msg.msg_control = ctrl.buf;
		msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
		struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
		memcpy(CMSG_DATA(c), fds, sizeof(int) * fd_count);
	}

	ssize_t r;
	do {
		r = sendmsg(sock, &msg, MSG_NOSIGNAL);
	} while (r < 0 && errno == EINTR);
	if (r <= 0) {
		return false;
	}
	// The descriptors went with the first byte; a short write only leaves bytes.
	return (size_t)r == total || write_rest(sock, buf + r, total - (size_t)r);
}

bool
conv_link_recv(int sock,
               struct conv_link_frame *out_frame,
               void *payload,
               uint32_t payload_cap,
               int *fds,
               uint32_t max_fds,
               uint32_t *out_fd_count)
{
	if (out_fd_count != NULL) {
		*out_fd_count = 0;
	}
	if (sock < 0 || out_frame == NULL) {
		return false;
	}

	struct conv_link_frame fr;
	struct iovec iov;
	iov.iov_base = &fr;
	iov.iov_len = sizeof(fr);

	union {
		struct cmsghdr align;
		char buf[CMSG_SPACE(sizeof(int) * CONV_LINK_MAX_FDS)];
	} ctrl;
	memset(&ctrl, 0, sizeof(ctrl));

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = ctrl.buf;
	msg.msg_controllen = sizeof(ctrl.buf);

	ssize_t r;
	do {
		r = recvmsg(sock, &msg, 0);
	} while (r < 0 && errno == EINTR);
	if (r <= 0) {
		return false;
	}

	// Collect every descriptor that arrived, before anything can fail.
	int got[CONV_LINK_MAX_FDS];
	uint32_t ngot = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
			continue;
		}
		const size_t n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		const int *src = (const int *)(void *)CMSG_DATA(c);
		for (size_t i = 0; i < n; i++) {
			int fd = src[i];
			if (ngot < CONV_LINK_MAX_FDS) {
				got[ngot++] = fd;
			} else {
				close(fd);
			}
		}
	}

	bool ok = (msg.msg_flags & MSG_CTRUNC) == 0;
	if (ok && (size_t)r < sizeof(fr)) {
		ok = read_exact(sock, (uint8_t *)&fr + r, sizeof(fr) - (size_t)r);
	}
	ok = ok && fr.magic == CONV_LINK_MAGIC && fr.payload_bytes <= CONV_LINK_MAX_PAYLOAD && fr.fd_count == ngot;
	if (!ok) {
		close_fds(got, ngot);
		return false;
	}

	uint8_t tmp[CONV_LINK_MAX_PAYLOAD];
	if (fr.payload_bytes > 0 && !read_exact(sock, tmp, fr.payload_bytes)) {
		close_fds(got, ngot);
		return false;
	}
	if (payload != NULL && payload_cap > 0) {
		const uint32_t n = fr.payload_bytes < payload_cap ? fr.payload_bytes : payload_cap;
		memcpy(payload, tmp, n);
		memset((uint8_t *)payload + n, 0, payload_cap - n);
	}

	uint32_t kept = 0;
	for (uint32_t i = 0; i < ngot; i++) {
		if (fds != NULL && kept < max_fds) {
			fds[kept++] = got[i];
		} else {
			close(got[i]);
		}
	}
	if (out_fd_count != NULL) {
		*out_fd_count = kept;
	}
	*out_frame = fr;
	return true;
}

bool
conv_link_wait_sync_fd(int sync_fd, int timeout_ms)
{
	if (sync_fd < 0) {
		return true;
	}
	struct pollfd p;
	p.fd = sync_fd;
	p.events = POLLIN;
	p.revents = 0;
	int r;
	do {
		r = poll(&p, 1, timeout_ms);
	} while (r < 0 && errno == EINTR);
	return r > 0 && (p.revents & (POLLIN | POLLERR)) != 0 && (p.revents & POLLNVAL) == 0;
}

void
conv_link_socket_prepare(int sock)
{
#ifdef SO_NOSIGPIPE
	int one = 1;
	(void)setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
	(void)sock;
#endif
}

void
conv_link_copy_rows(uint8_t *dst,
                    uint32_t dst_stride,
                    const uint8_t *src,
                    uint32_t src_stride,
                    uint32_t width,
                    uint32_t height,
                    uint32_t bpp)
{
	const size_t row = (size_t)width * bpp;
	if (dst_stride == src_stride && dst_stride == row) {
		memcpy(dst, src, row * height);
		return;
	}
	for (uint32_t y = 0; y < height; y++) {
		memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, row);
	}
}
