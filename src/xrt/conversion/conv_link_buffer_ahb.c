// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  CONV_LINK_BUFFER_AHB: AHardwareBuffer images on the conversion
 *         link (Android, API 26+). See conv_link_buffer.h.
 *
 * Usage of every buffer the link allocates: GPU_SAMPLED_IMAGE (the `:dxrN`
 * weave samples a result; the next slice imports inputs as VkImages) +
 * CPU_READ_OFTEN | CPU_WRITE_OFTEN (v1 copies on the CPU on both sides).
 * A CPU usage is not free on every gralloc (it may pick a linear or uncached
 * layout), which is one reason the GPU import is the next slice; the old
 * feat/lift-android branch kept SBS exports GPU-only for that reason.
 *
 * @ingroup aux_conversion
 */

#include "conv_link_buffer.h"

#include <android/hardware_buffer.h>

#include <stdlib.h>
#include <unistd.h>

struct conv_link_buffer
{
	AHardwareBuffer *ahb;
	uint32_t stride_bytes;
	uint32_t bpp;
};

static uint32_t
ahb_format_of(uint32_t conv_fmt)
{
	switch (conv_fmt) {
	case XRT_CONV_FMT_RGBA8_UNORM:
	case XRT_CONV_FMT_RGBA8_SRGB: return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
	// No BGRA8 AHardwareBuffer format: BGRA travels as RGBA bytes, swizzled by the reader.
	case XRT_CONV_FMT_BGRA8_UNORM:
	case XRT_CONV_FMT_BGRA8_SRGB: return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
	case XRT_CONV_FMT_RGBA16_FLOAT: return AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT;
	// Single-channel results ride a BLOB-free format of the same texel size.
	case XRT_CONV_FMT_R32_FLOAT: return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
	default: return 0;
	}
}

static const uint64_t k_usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;

static struct conv_link_buffer *
wrap(AHardwareBuffer *ahb, uint32_t bpp)
{
	AHardwareBuffer_Desc d;
	AHardwareBuffer_describe(ahb, &d);
	struct conv_link_buffer *b = (struct conv_link_buffer *)calloc(1, sizeof(*b));
	if (b == NULL) {
		AHardwareBuffer_release(ahb);
		return NULL;
	}
	b->ahb = ahb;
	b->bpp = bpp;
	b->stride_bytes = d.stride * bpp;
	return b;
}

static bool
ahb_alloc(struct conv_link_image *img, struct conv_link_buffer **out)
{
	*out = NULL;
	const uint32_t bpp = conv_link_format_bpp(img->format);
	const uint32_t fmt = ahb_format_of(img->format);
	if (bpp == 0 || fmt == 0 || img->width == 0 || img->height == 0 || img->width > 16384 || img->height > 16384) {
		return false;
	}
	AHardwareBuffer_Desc d = {0};
	d.width = img->width;
	d.height = img->height;
	d.layers = 1;
	d.format = fmt;
	d.usage = k_usage;
	AHardwareBuffer *ahb = NULL;
	if (AHardwareBuffer_allocate(&d, &ahb) != 0 || ahb == NULL) {
		return false;
	}
	*out = wrap(ahb, bpp);
	if (*out == NULL) {
		return false;
	}
	img->row_stride = (*out)->stride_bytes;
	img->byte_size = 0;
	return true;
}

static bool
ahb_send(struct conv_link_buffer *buf, int sock, int *out_fd)
{
	*out_fd = -1;
	return AHardwareBuffer_sendHandleToUnixSocket(buf->ahb, sock) == 0;
}

static bool
ahb_recv(int sock, int fd, struct conv_link_image *img, struct conv_link_buffer **out)
{
	*out = NULL;
	if (fd >= 0) {
		close(fd); // AHB never rides the frame's descriptors
	}
	AHardwareBuffer *ahb = NULL;
	if (AHardwareBuffer_recvHandleFromUnixSocket(sock, &ahb) != 0 || ahb == NULL) {
		return false;
	}
	const uint32_t bpp = conv_link_format_bpp(img->format);
	AHardwareBuffer_Desc d;
	AHardwareBuffer_describe(ahb, &d);
	if (bpp == 0 || d.width < img->width || d.height < img->height || d.format != ahb_format_of(img->format) ||
	    (d.usage & (AHARDWAREBUFFER_USAGE_CPU_READ_MASK | AHARDWAREBUFFER_USAGE_CPU_WRITE_MASK)) == 0) {
		AHardwareBuffer_release(ahb);
		return false;
	}
	*out = wrap(ahb, bpp);
	if (*out == NULL) {
		return false;
	}
	img->row_stride = (*out)->stride_bytes;
	img->byte_size = 0;
	return true;
}

static bool
ahb_lock(struct conv_link_buffer *buf, bool write, uint8_t **out_ptr, uint32_t *out_stride)
{
	void *p = NULL;
	const uint64_t usage = write ? AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN : AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
	if (AHardwareBuffer_lock(buf->ahb, usage, -1, NULL, &p) != 0 || p == NULL) {
		return false;
	}
	*out_ptr = (uint8_t *)p;
	*out_stride = buf->stride_bytes;
	return true;
}

static void
ahb_unlock(struct conv_link_buffer *buf)
{
	(void)AHardwareBuffer_unlock(buf->ahb, NULL);
}

static void
ahb_release(struct conv_link_buffer *buf)
{
	if (buf == NULL) {
		return;
	}
	AHardwareBuffer_release(buf->ahb);
	free(buf);
}

static const struct conv_link_buffer_ops g_ahb_ops = {
    .kind = CONV_LINK_BUFFER_AHB,
    .alloc = ahb_alloc,
    .send = ahb_send,
    .recv = ahb_recv,
    .lock = ahb_lock,
    .unlock = ahb_unlock,
    .release = ahb_release,
};

const struct conv_link_buffer_ops *
conv_link_buffer_ahb_ops(void)
{
	return &g_ahb_ops;
}
