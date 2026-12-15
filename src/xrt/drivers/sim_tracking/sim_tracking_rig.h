// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  sim_tracking `SOURCE=rig`: a viewer whose eyes come from a test rig
 *         that knows where they are (a camera on a robot arm, a stage or a
 *         tripod), sent over loopback UDP.
 *
 * The rig is the "known position" source: it drives `xrLocateViews` on a
 * display that accepts an external viewer, and it is the ground truth the
 * tracking-accuracy score compares a display's own tracker against. Nothing
 * in it is vendor-specific.
 *
 * Wire format: one ASCII datagram per pose, to 127.0.0.1:`RIG_PORT`:
 *
 *     DXRRIG1 <seq> <tracking> <lx> <ly> <lz> <rx> <ry> <rz> [<t_ns>]
 *
 * `seq` is an unsigned counter, `tracking` 0 or 1, the six numbers are the
 * left and right "eyes" (for a stereo camera, its two lenses) in display
 * space, metres, and the optional `t_ns` is when the rig measured the pose,
 * on the host's monotonic clock (`os_monotonic_get_ns`: on Windows the raw
 * QueryPerformanceCounter times ns per tick, which `tools/tracking_rig/rig_feed.py`
 * reproduces; CLOCK_MONOTONIC on POSIX). A time that is not plausible on that
 * clock is ignored and the arrival time used. The parser and the sample rule are pure,
 * so they are pinned by unit tests without a socket.
 *
 * @ingroup drv_sim_tracking
 */

#pragma once

#include "xrt/xrt_tracking_plugin.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Datagram magic (protocol version 1).
#define SIM_TRACKING_RIG_MAGIC "DXRRIG1"

//! Default loopback port.
#define SIM_TRACKING_RIG_DEFAULT_PORT 6790

//! Largest accepted coordinate magnitude, metres (anything bigger is a garbled datagram).
#define SIM_TRACKING_RIG_MAX_COORD_M 10.0f

//! One parsed datagram.
struct sim_tracking_rig_msg
{
	uint64_t seq;
	bool tracking;
	float left[3];  //!< display space, metres
	float right[3]; //!< display space, metres
	bool has_t;     //!< the optional measurement time was present
	int64_t t_ns;   //!< host monotonic clock
};

/*!
 * Parse one datagram (not necessarily NUL-terminated). False, with @p out
 * untouched, on a wrong magic, a missing or non-finite number, a coordinate
 * beyond @ref SIM_TRACKING_RIG_MAX_COORD_M, a tracking value other than 0/1
 * or trailing garbage.
 */
bool
sim_tracking_rig_parse(const char *buf, size_t len, struct sim_tracking_rig_msg *out);

//! What the rig source knows: the last good datagram and when it counts from.
struct sim_tracking_rig_state
{
	bool have; //!< at least one datagram arrived
	struct sim_tracking_rig_msg last;
	int64_t capture_ns; //!< the sample time of @ref last (its t_ns, or its arrival)
	int64_t recv_ns;    //!< when @ref last arrived (host clock)
	uint64_t received;  //!< datagrams accepted
	uint64_t rejected;  //!< datagrams that did not parse
	uint64_t reordered; //!< datagrams dropped as older than @ref last (seq went back)
};

/*!
 * Fold a parsed datagram that arrived at @p recv_ns into @p st. The rig's
 * `t_ns` is used as the capture time when it is plausible (not in the future
 * and at most 1 s old), else the arrival time. A datagram whose `seq` is
 * lower than the last one's is counted as reordered and ignored, unless it is
 * a restart (seq 0..1 after a larger one). Returns whether it was taken.
 */
bool
sim_tracking_rig_accept(struct sim_tracking_rig_state *st,
                        const struct sim_tracking_rig_msg *m,
                        int64_t recv_ns,
                        int64_t restart_after_ns);

/*!
 * The sample to push at @p now_ns. Before the first datagram the eyes sit at
 * @p nominal ± ipd/2 and the sample is not tracking; after it, the eyes are
 * the last datagram's and the sample is tracking only while that datagram
 * says so AND it is younger than @p timeout_ns (a rig that stops sending
 * must not freeze the views on a stale pose).
 */
void
sim_tracking_rig_make_sample(const struct sim_tracking_rig_state *st,
                             int64_t now_ns,
                             int64_t timeout_ns,
                             const float nominal[3],
                             float ipd_m,
                             struct xrt_tracking_viewer_sample *out);


/*
 *
 * The receiver (loopback UDP + its own thread).
 *
 */

struct sim_tracking_rig;

/*!
 * Bind 127.0.0.1:@p port and start the thread: it pushes a sample into
 * @p sink for every datagram, and at least every @p interval_ns while none
 * arrive (so a rig going quiet is seen as tracking loss). NULL, after a WARN,
 * when the port cannot be bound.
 */
struct sim_tracking_rig *
sim_tracking_rig_start(uint16_t port,
                       int64_t interval_ns,
                       int64_t timeout_ns,
                       const float nominal[3],
                       float ipd_m,
                       const struct xrt_tracking_sink *sink);

//! Stop the thread (returns after its last push), close the socket and free; NULLs @p *rig.
void
sim_tracking_rig_stop(struct sim_tracking_rig **rig);

//! RUNNING while datagrams arrive within the timeout, NO_SOURCE before the first / after it lapses.
enum xrt_tracking_provider_status
sim_tracking_rig_status(struct sim_tracking_rig *rig);

//! Copy of the receiver's counters (for logs and tests).
void
sim_tracking_rig_get_state(struct sim_tracking_rig *rig, struct sim_tracking_rig_state *out);

#ifdef __cplusplus
}
#endif
