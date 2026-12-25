// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  CONV_LINK_BUFFER_SHM: an unlinked shared-memory fd per image
 *         (desktop POSIX; the host tests' transport). See conv_link_buffer.h.
 * @ingroup aux_conversion
 */

#include "conv_link_buffer.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct conv_link_buffer
{
	int fd;
	void *ptr;
	uint64_t size;
	uint32_t stride;
};

//! An anonymous, already-unlinked shm object of @p size bytes.
static int
shm_anon(uint64_t size)
{
	static unsigned s_seq = 0;
	char name[64];
	for (int tries = 0; tries < 16; tries++) {
		(void)snprintf(name, sizeof(name), "/dxrl-%ld-%u", (long)getpid(),
		               __atomic_fetch_add(&s_seq, 1, __ATOMIC_RELAXED));
		int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd < 0) {
			if (errno == EEXIST) {
				continue;
			}
			return -1;
		}
		(void)shm_unlink(name);
		if (ftruncate(fd, (off_t)size) != 0) {
			close(fd);
			return -1;
		}
		return fd;
	}
	return -1;
}

static struct conv_link_buffer *
wrap(int fd, uint64_t size, uint32_t stride)
{
	void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return NULL;
	}
	struct conv_link_buffer *b = (struct conv_link_buffer *)calloc(1, sizeof(*b));
	if (b == NULL) {
		munmap(p, (size_t)size);
		close(fd);
		return NULL;
	}
	b->fd = fd;
	b->ptr = p;
	b->size = size;
	b->stride = stride;
	return b;
}

static bool
shm_alloc(struct conv_link_image *img, struct conv_link_buffer **out)
{
	const uint32_t bpp = conv_link_format_bpp(img->format);
	if (bpp == 0 || img->width == 0 || img->height == 0 || img->width > 16384 || img->height > 16384) {
		return false;
	}
	img->row_stride = img->width * bpp;
	img->byte_size = (uint64_t)img->row_stride * img->height;
	int fd = shm_anon(img->byte_size);
	if (fd < 0) {
		return false;
	}
	*out = wrap(fd, img->byte_size, img->row_stride);
	return *out != NULL;
}

static bool
shm_send(struct conv_link_buffer *buf, int sock, int *out_fd)
{
	(void)sock;
	*out_fd = buf->fd;
	return true;
}

static bool
shm_recv(int sock, int fd, struct conv_link_image *img, struct conv_link_buffer **out)
{
	(void)sock;
	*out = NULL;
	if (fd < 0) {
		return false;
	}
	const uint32_t bpp = conv_link_format_bpp(img->format);
	const uint32_t stride = img->row_stride != 0 ? img->row_stride : img->width * bpp;
	struct stat st;
	if (bpp == 0 || img->width == 0 || img->height == 0 || stride < img->width * bpp || fstat(fd, &st) != 0 ||
	    (uint64_t)st.st_size < (uint64_t)stride * img->height) {
		close(fd);
		return false;
	}
	img->row_stride = stride;
	img->byte_size = (uint64_t)st.st_size;
	*out = wrap(fd, (uint64_t)st.st_size, stride);
	return *out != NULL;
}

static bool
shm_lock(struct conv_link_buffer *buf, bool write, uint8_t **out_ptr, uint32_t *out_stride)
{
	(void)write;
	*out_ptr = (uint8_t *)buf->ptr;
	*out_stride = buf->stride;
	return true;
}

static void
shm_unlock(struct conv_link_buffer *buf)
{
	(void)buf;
}

static void
shm_release(struct conv_link_buffer *buf)
{
	if (buf == NULL) {
		return;
	}
	munmap(buf->ptr, (size_t)buf->size);
	close(buf->fd);
	free(buf);
}

static const struct conv_link_buffer_ops g_shm_ops = {
    .kind = CONV_LINK_BUFFER_SHM,
    .alloc = shm_alloc,
    .send = shm_send,
    .recv = shm_recv,
    .lock = shm_lock,
    .unlock = shm_unlock,
    .release = shm_release,
};

const struct conv_link_buffer_ops *
conv_link_buffer_shm_ops(void)
{
	return &g_shm_ops;
}
