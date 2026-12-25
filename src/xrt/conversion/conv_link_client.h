// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link's client: one connection to the process that
 *         owns the conversion core (conv_link_wire.h). The host tests drive
 *         the server with it; on Android the `:dxrN` satellites and in-process
 *         sessions will (the next slice: the XR_DXR_lift handlers over it).
 *
 * Thread-safe: one round trip at a time per connection (an internal lock).
 *
 * @ingroup aux_conversion
 */

#pragma once

#include "conv_link_buffer.h"

#include "xrt/xrt_results.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct conv_link_client;

/*!
 * HELLO over @p sock (connected; ownership taken, closed on failure and at
 * destroy) with buffer kind @p buffers.
 */
xrt_result_t
conv_link_client_connect(int sock, const struct conv_link_buffer_ops *buffers, struct conv_link_client **out);

void
conv_link_client_destroy(struct conv_link_client **cl_ptr);

//! The HELLO reply (client id, capability generation).
void
conv_link_client_hello_reply(struct conv_link_client *cl, struct conv_link_hello *out);

xrt_result_t
conv_link_client_task_desc(struct conv_link_client *cl, uint32_t task, struct xrt_conv_wire_task_desc *out);

xrt_result_t
conv_link_client_warm(struct conv_link_client *cl, uint32_t task, uint32_t *out_prev, uint32_t *out_state);

xrt_result_t
conv_link_client_stream_create(struct conv_link_client *cl,
                               const struct xrt_conv_wire_stream_desc *desc,
                               struct xrt_conv_wire_stream_created *out);

xrt_result_t
conv_link_client_stream_destroy(struct conv_link_client *cl, uint64_t stream_id);

/*!
 * Submit @p buf (described by @p sub->image; RGBA8). @p sync_fd: -1, or a
 * sync_file the server waits on before reading (the caller keeps it).
 */
xrt_result_t
conv_link_client_submit(struct conv_link_client *cl,
                        const struct conv_link_submit *sub,
                        struct conv_link_buffer *buf,
                        int sync_fd,
                        uint64_t *out_frame_id);

/*!
 * Acquire the latest result. On XRT_SUCCESS @p out describes it and
 * *out_buf is the stream's export buffer (borrowed: valid until the next
 * acquire on this stream or the stream's destroy); it holds the result now.
 * XRT_ERROR_NO_IMAGE_AVAILABLE: none (yet / newer).
 */
xrt_result_t
conv_link_client_acquire(struct conv_link_client *cl,
                         uint64_t stream_id,
                         bool only_newer,
                         struct conv_link_result *out,
                         struct conv_link_buffer **out_buf);

#ifdef __cplusplus
}
#endif
