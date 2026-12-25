// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link's server: serves conv_link_wire.h connections
 *         against the conversion core of this process. On Android this is the
 *         `:conversion` service (ADR-053 decision 5); the host tests run it
 *         over a socketpair with the SHM buffer kind.
 *
 * One thread per connection. Each connection is one core client
 * (conv_core_client_gone when it closes), may only name its own streams, and
 * owns one export buffer per stream (re-sent only when it is replaced).
 *
 * v1 is CPU-first, like the desktop POSIX route (roadmap §4.2): the core's
 * images are CPU images (the core's allocator decides), the server copies a
 * submitted buffer into the slot image and a published result into the
 * export buffer. A GPU slot image (an imported AHardwareBuffer) is the next
 * slice's.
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

struct conv_core;
struct conv_link_server;

struct conv_link_server_config
{
	struct conv_core *core;                     //!< required; outlives the server
	const struct conv_link_buffer_ops *buffers; //!< required: the buffer kind every connection uses
	uint32_t max_connections;                   //!< 0 = 16
	int sync_wait_ms;                           //!< a submit's sync_fd wait; 0 = 100
	//! The first client id handed out (ids increase from it); 0 = 1. The core
	//! tracks streams per client id, so a process with another client kind
	//! keeps the ranges apart.
	uint64_t first_client_id;
};

xrt_result_t
conv_link_server_create(const struct conv_link_server_config *cfg, struct conv_link_server **out);

/*!
 * Serve one connected socket on a new thread. Takes ownership of @p sock (it
 * is closed when the connection ends, also on failure).
 * @return XRT_ERROR_CLIENT_LIMIT_REACHED at max_connections.
 */
xrt_result_t
conv_link_server_serve(struct conv_link_server *srv, int sock);

//! Connections alive now.
uint32_t
conv_link_server_connection_count(struct conv_link_server *srv);

/*!
 * Shut every connection down (its streams are dropped from the core) and
 * join their threads. The core is not destroyed.
 */
void
conv_link_server_destroy(struct conv_link_server **srv_ptr);

#ifdef __cplusplus
}
#endif
