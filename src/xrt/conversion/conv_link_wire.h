// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link wire: a client (a `:dxrN` satellite, an
 *         in-process session) <-> the process that owns the conversion core
 *         (on Android the runtime APK's `:conversion` service). ADR-053
 *         decision 5; roadmap conversion-providers.md §4.3, android-lift.md.
 *
 * Transport: one connected AF_UNIX **stream** socket per client. On Android
 * it is the binder bootstrap's socketpair (`IConversion.connect` hands the
 * client one end as a ParcelFileDescriptor); in the host tests it is a plain
 * socketpair(2). macOS has no AF_UNIX SOCK_SEQPACKET, so the wire is built
 * for a byte stream on every platform.
 *
 * Framing. Every message is one conv_link_frame followed by exactly
 * `payload_bytes` of one payload struct below, sent with ONE sendmsg(2) that
 * also carries the frame's descriptors as SCM_RIGHTS (`fd_count` of them, in
 * the order each message documents). The receiver reads the frame header
 * with one recvmsg(2) (which receives the descriptors), then the payload.
 *
 * Buffers. An image buffer is not a descriptor on every platform: an
 * AHardwareBuffer travels with AHardwareBuffer_sendHandleToUnixSocket. So a
 * frame with CONV_LINK_FRAME_HAS_BUFFER is followed, on the same socket, by
 * exactly one buffer transfer of the connection's buffer kind
 * (conv_link_buffer.h), after the frame's payload. Requests and replies are
 * strictly alternating per connection (the client holds a lock across a round
 * trip), so the order is never ambiguous.
 *
 * Rules (the conv_host_wire.h rules, minus the shm rings):
 *  1. Every payload starts with `uint32_t struct_size; uint32_t
 *     wire_version;`, uses fixed-width types and has no hidden padding.
 *  2. The receiver copies min(struct_size, sizeof) and zero-extends, so a
 *     field appended at a tail reads as 0 on an older peer.
 *  3. HELLO is the first request; a major mismatch closes the connection.
 *  4. The server validates every field it reads (sizes, counts, ids): the
 *     client is another app's process.
 *
 * Self-contained C11 / C++: xrt_conv_wire.h, xrt_conversion_plugin.h and the
 * C library only.
 *
 * @ingroup aux_conversion
 */

#pragma once

#include "xrt/xrt_conv_wire.h"
#include "xrt/xrt_conversion_plugin.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! "DXRL" little-endian.
#define CONV_LINK_MAGIC 0x4c525844u
//! Major in the high 16 bits; a minor bump only appends.
#define CONV_LINK_VERSION_1 0x00010000u
#define CONV_LINK_VERSION_CURRENT CONV_LINK_VERSION_1
#define CONV_LINK_VERSION_MAJOR(v) ((v) >> 16)

//! The largest payload either side accepts.
#define CONV_LINK_MAX_PAYLOAD 1024u
//! The most descriptors one frame carries.
#define CONV_LINK_MAX_FDS 4u

/*! @name Message types (requests; a reply is type | CONV_LINK_MSG_REPLY_BIT) @{ */
#define CONV_LINK_MSG_HELLO 1u          //!< conv_link_hello -> conv_link_hello
#define CONV_LINK_MSG_TASK_DESC 2u      //!< conv_link_task_req -> xrt_conv_wire_task_desc
#define CONV_LINK_MSG_WARM 3u           //!< conv_link_task_req -> conv_link_status
#define CONV_LINK_MSG_STREAM_CREATE 4u  //!< xrt_conv_wire_stream_desc -> conv_link_stream_created
#define CONV_LINK_MSG_STREAM_DESTROY 5u //!< conv_link_stream_req -> conv_link_status
#define CONV_LINK_MSG_SUBMIT 6u         //!< conv_link_submit (+ buffer, + sync fd) -> conv_link_submitted
#define CONV_LINK_MSG_ACQUIRE 7u        //!< conv_link_acquire -> conv_link_result (+ buffer on realloc)
#define CONV_LINK_MSG_REPLY_BIT 0x80000000u
/*! @} */

/*! @name conv_link_frame::flags @{ */
//! One buffer transfer follows this frame's payload.
#define CONV_LINK_FRAME_HAS_BUFFER (1u << 0)
/*! @} */

/*! @name Buffer kinds (the connection's, agreed at HELLO) @{ */
//! An AHardwareBuffer (AHardwareBuffer_sendHandleToUnixSocket). Android.
#define CONV_LINK_BUFFER_AHB 1u
//! An unlinked shared-memory fd (SCM_RIGHTS) of tightly described rows. Host tests, CPU fallback.
#define CONV_LINK_BUFFER_SHM 2u
/*! @} */

//! Every frame. sizeof == 24.
struct conv_link_frame
{
	uint32_t magic;         //!< CONV_LINK_MAGIC
	uint32_t type;          //!< CONV_LINK_MSG_*
	uint32_t request_id;    //!< echoed in the reply; non-zero
	uint32_t payload_bytes; //!< <= CONV_LINK_MAX_PAYLOAD
	uint32_t fd_count;      //!< SCM_RIGHTS descriptors carried with this frame
	uint32_t flags;         //!< CONV_LINK_FRAME_*
};

//! HELLO both ways. sizeof == 32.
struct conv_link_hello
{
	uint32_t struct_size;
	uint32_t wire_version; //!< CONV_LINK_VERSION_CURRENT
	uint32_t buffer_kind;  //!< CONV_LINK_BUFFER_*; the server answers the kind it accepts (0 = none)
	uint32_t pid;          //!< informational (logs)
	uint64_t client_id;    //!< reply: the id the core knows this connection by
	uint64_t generation;   //!< reply: the core's capability generation (conv_gen; re-query on change)
};

//! A per-task request (TASK_DESC, WARM). sizeof == 16.
struct conv_link_task_req
{
	uint32_t struct_size;
	uint32_t wire_version;
	uint32_t task; //!< XRT_CONV_TASK_*
	uint32_t reserved_0;
};

//! A per-stream request (STREAM_DESTROY). sizeof == 16.
struct conv_link_stream_req
{
	uint32_t struct_size;
	uint32_t wire_version;
	uint64_t stream_id;
};

//! A bare outcome. sizeof == 24.
struct conv_link_status
{
	uint32_t struct_size;
	uint32_t wire_version;
	int32_t result; //!< xrt_result_t
	uint32_t state; //!< WARM: the task's XRT_CONV_STATE_* after the call
	uint32_t prev;  //!< WARM: before the call
	uint32_t reserved_0;
};

//! STREAM_CREATE reply. sizeof == 56.
struct conv_link_stream_created
{
	uint32_t struct_size;
	uint32_t wire_version;
	int32_t result; //!< xrt_result_t
	uint32_t reserved_0;
	struct xrt_conv_wire_stream_created created;
};

/*!
 * The geometry of an image buffer. For an AHardwareBuffer the server checks
 * it against AHardwareBuffer_describe; for SHM it IS the description.
 * sizeof == 24.
 */
struct conv_link_image
{
	uint32_t width, height;
	uint32_t format;     //!< XRT_CONV_FMT_* (RGBA8 / BGRA8 for colour, R32F / R16F / R8 for depth)
	uint32_t row_stride; //!< bytes; 0 = width * bpp
	uint64_t byte_size;  //!< SHM: the mapping's size; AHB: 0
};

/*!
 * SUBMIT: one RGBA8 colour image (CONV_LINK_FRAME_HAS_BUFFER). Descriptors,
 * in order: the SHM buffer's fd (SHM connections only), then the sync_fd when
 * `has_sync_fd` (a sync_file the server waits on before reading; without one
 * the buffer's writes are complete). An AHB buffer follows the payload.
 * sizeof == 88.
 */
struct conv_link_submit
{
	uint32_t struct_size;
	uint32_t wire_version;
	uint64_t stream_id;
	struct conv_link_image image;
	int64_t source_time;
	uint32_t frame_flags; //!< XRT_CONV_FRAME_*
	uint32_t has_sync_fd;
	float focal_px;      //!< <= 0 = unknown
	uint32_t rect_valid; //!< the rect below is the lifted rect (display space, metres)
	float rect_center[3];
	float rect_size[2];
	uint32_t reserved_0;
};

//! SUBMIT reply. sizeof == 24.
struct conv_link_submitted
{
	uint32_t struct_size;
	uint32_t wire_version;
	int32_t result; //!< xrt_result_t
	uint32_t reserved_0;
	uint64_t frame_id;
};

//! ACQUIRE. sizeof == 24.
struct conv_link_acquire
{
	uint32_t struct_size;
	uint32_t wire_version;
	uint64_t stream_id;
	uint32_t only_newer; //!< 1 = XRT_ERROR_NO_IMAGE_AVAILABLE unless newer than the last acquire
	uint32_t reserved_0;
};

/*!
 * ACQUIRE reply. The server copies the stream's primary output (the views for
 * a VIEWS task, the depth for a DEPTH task) into the stream's export buffer
 * and replies with its geometry. The buffer itself follows only when
 * `export_generation` changed (first result, a resize): the client keeps the
 * last one it received and reads it after the reply. The export buffer's
 * contents are complete when the reply is sent (CPU_COMPLETE in v1).
 * sizeof == 96.
 */
struct conv_link_result
{
	uint32_t struct_size;
	uint32_t wire_version;
	int32_t result;   //!< xrt_result_t; XRT_ERROR_NO_IMAGE_AVAILABLE = none yet
	uint32_t written; //!< XRT_CONV_OUT_* the result holds
	uint64_t frame_id;
	int64_t source_time;
	uint64_t latency_ns;
	uint64_t export_generation; //!< changes when the export buffer is replaced
	struct conv_link_image image;
	uint32_t view_count;
	uint32_t views_layout;
	uint32_t discontinuity;
	uint32_t provisional;
	float baseline_m;
	uint32_t reserved_0;
};

/*!
 * Bytes per texel of the single-plane formats the link carries; 0 for a
 * format it does not (NV12, unknown).
 */
uint32_t
conv_link_format_bpp(uint32_t conv_fmt);

/*!
 * Send one frame (header + payload + @p fds as SCM_RIGHTS) with one sendmsg.
 * The descriptors stay the caller's. Retries EINTR; false on any error.
 */
bool
conv_link_send(int sock,
               uint32_t type,
               uint32_t request_id,
               uint32_t flags,
               const void *payload,
               uint32_t payload_bytes,
               const int *fds,
               uint32_t fd_count);

/*!
 * Receive one frame. @p payload gets min(frame.payload_bytes, @p payload_cap)
 * bytes, the rest zero-filled up to @p payload_cap (rule 2); a larger payload
 * is read and dropped. The received descriptors land in @p fds (the caller
 * owns them; extra ones beyond @p max_fds are closed) and their count in
 * @p out_fd_count. False on EOF, error, a bad magic or an oversized payload
 * (descriptors received so far are closed).
 */
bool
conv_link_recv(int sock,
               struct conv_link_frame *out_frame,
               void *payload,
               uint32_t payload_cap,
               int *fds,
               uint32_t max_fds,
               uint32_t *out_fd_count);

/*!
 * Per-socket setup both ends run once: no SIGPIPE on a closed peer (macOS has
 * no MSG_NOSIGNAL, so SO_NOSIGPIPE there).
 */
void
conv_link_socket_prepare(int sock);

/*!
 * Wait (poll) until @p sync_fd signals or @p timeout_ms passes. A sync_file
 * is readable once signalled. True when signalled; -1 / invalid = true.
 */
bool
conv_link_wait_sync_fd(int sync_fd, int timeout_ms);

#ifdef __cplusplus
}

static_assert(sizeof(struct conv_link_frame) == 24, "conv_link_frame");
static_assert(sizeof(struct conv_link_hello) == 32, "conv_link_hello");
static_assert(sizeof(struct conv_link_task_req) == 16, "conv_link_task_req");
static_assert(sizeof(struct conv_link_stream_req) == 16, "conv_link_stream_req");
static_assert(sizeof(struct conv_link_status) == 24, "conv_link_status");
static_assert(sizeof(struct conv_link_stream_created) == 56, "conv_link_stream_created");
static_assert(sizeof(struct conv_link_image) == 24, "conv_link_image");
static_assert(sizeof(struct conv_link_submit) == 88, "conv_link_submit");
static_assert(sizeof(struct conv_link_submitted) == 24, "conv_link_submitted");
static_assert(sizeof(struct conv_link_acquire) == 24, "conv_link_acquire");
static_assert(sizeof(struct conv_link_result) == 96, "conv_link_result");
#else
_Static_assert(sizeof(struct conv_link_frame) == 24, "conv_link_frame");
_Static_assert(sizeof(struct conv_link_hello) == 32, "conv_link_hello");
_Static_assert(sizeof(struct conv_link_task_req) == 16, "conv_link_task_req");
_Static_assert(sizeof(struct conv_link_stream_req) == 16, "conv_link_stream_req");
_Static_assert(sizeof(struct conv_link_status) == 24, "conv_link_status");
_Static_assert(sizeof(struct conv_link_stream_created) == 56, "conv_link_stream_created");
_Static_assert(sizeof(struct conv_link_image) == 24, "conv_link_image");
_Static_assert(sizeof(struct conv_link_submit) == 88, "conv_link_submit");
_Static_assert(sizeof(struct conv_link_submitted) == 24, "conv_link_submitted");
_Static_assert(sizeof(struct conv_link_acquire) == 24, "conv_link_acquire");
_Static_assert(sizeof(struct conv_link_result) == 96, "conv_link_result");
#endif
