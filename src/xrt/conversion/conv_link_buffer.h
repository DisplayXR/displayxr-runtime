// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Image buffers on the conversion link (conv_link_wire.h): how one is
 *         allocated, sent, received and read or written on the CPU.
 *
 * Two kinds, one interface:
 *  - CONV_LINK_BUFFER_AHB (Android): an AHardwareBuffer, sent with
 *    AHardwareBuffer_sendHandleToUnixSocket after the frame that announces
 *    it. Allocated `GPU_SAMPLED_IMAGE | CPU_READ_OFTEN | CPU_WRITE_OFTEN` in
 *    v1, so either side may lock it (conv_link_buffer_ahb.c).
 *  - CONV_LINK_BUFFER_SHM (desktop POSIX): an unlinked shared-memory fd
 *    (SCM_RIGHTS on the frame itself), whose geometry is the frame's
 *    conv_link_image. The host tests run the whole link on it; it is also the
 *    CPU fallback of the roadmap's transport table.
 *
 * The v1 server copies on the CPU between a buffer and the conversion core's
 * CPU slot images (the providers that exist for Android are on the CPU lane);
 * a GPU import (an AHardwareBuffer as a VkImage) is the next slice's.
 *
 * @ingroup aux_conversion
 */

#pragma once

#include "conv_link_wire.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! An opaque buffer of one kind (an AHardwareBuffer*, or an shm mapping).
struct conv_link_buffer;

struct conv_link_buffer_ops
{
	uint32_t kind; //!< CONV_LINK_BUFFER_*

	/*!
	 * Allocate a buffer for @p img (width, height, format; row_stride /
	 * byte_size are filled in). One reference, the caller's.
	 */
	bool (*alloc)(struct conv_link_image *img, struct conv_link_buffer **out);

	/*!
	 * Send @p buf. For SHM, @p out_fd gets the descriptor to put on the
	 * frame (still the buffer's; -1 for AHB) and nothing is written to
	 * @p sock; call it BEFORE conv_link_send. For AHB, @p out_fd is -1 and
	 * this writes the handle to @p sock; call it AFTER conv_link_send.
	 */
	bool (*send)(struct conv_link_buffer *buf, int sock, int *out_fd);

	/*!
	 * Receive a buffer described by @p img. SHM takes ownership of @p fd (the
	 * frame's descriptor); AHB ignores @p fd and reads the handle from
	 * @p sock. Validates the buffer against @p img (size, format) and fixes
	 * up img->row_stride from what the buffer reports. One reference, the
	 * caller's.
	 */
	bool (*recv)(int sock, int fd, struct conv_link_image *img, struct conv_link_buffer **out);

	/*!
	 * Map for the CPU. @p write: the caller will write. *out_stride gets the
	 * row stride in bytes. Pair with unlock.
	 */
	bool (*lock)(struct conv_link_buffer *buf, bool write, uint8_t **out_ptr, uint32_t *out_stride);
	void (*unlock)(struct conv_link_buffer *buf);

	//! Drop the caller's reference.
	void (*release)(struct conv_link_buffer *buf);
};

#if defined(__ANDROID__)
//! The AHardwareBuffer kind (Android, API 26+).
const struct conv_link_buffer_ops *
conv_link_buffer_ahb_ops(void);
#else
//! The shared-memory kind (desktop POSIX).
const struct conv_link_buffer_ops *
conv_link_buffer_shm_ops(void);
#endif

/*!
 * Copy rows between two CPU images of the same extent and format (strides
 * may differ). @p bpp from conv_link_format_bpp.
 */
void
conv_link_copy_rows(uint8_t *dst,
                    uint32_t dst_stride,
                    const uint8_t *src,
                    uint32_t src_stride,
                    uint32_t width,
                    uint32_t height,
                    uint32_t bpp);

#ifdef __cplusplus
}
#endif
