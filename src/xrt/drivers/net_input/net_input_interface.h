// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Interface to the network-fed input provider.
 *
 * net_input is the second in-tree reference INPUT provider (ADR-034 /
 * #823): a loopback-TCP hub that lets an EXTERNAL process feed
 * timestamped motion-controller poses + button state into the runtime
 * and receive haptic events back — the integration seam for tracking
 * systems that cannot (or don't want to) ship a plug-in DLL themselves.
 * Wire protocol: `net_input_proto.h` + the discovery spec §5; reference
 * feeder: `scripts/net_input_feeder.py`.
 *
 * Derived from Monado's removed `remote` driver (r_hub/r_device),
 * modernized: versioned handshake, per-message framing, controllers
 * or the rig (never the head), poses pushed into `m_relation_history`
 * and predicted at the requested timestamp.
 *
 * @author David Fattal
 * @ingroup drv_net_input
 */

#pragma once

#include "xrt/xrt_input_plugin.h"
#include "xrt/xrt_results.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xrt_device;

/*!
 * Create the net_input hub (loopback listen socket + feed thread) and
 * its devices. The hub's lifetime is refcounted onto the devices — when
 * the runtime destroys the last one, the thread is stopped and the
 * sockets closed.
 *
 * - @p navigation false: the left+right motion controllers, fed by STATE
 *   messages (the behaviour before NAV existed, bit for bit).
 * - @p navigation true: ONE `XRT_DEVICE_TYPE_NAVIGATION` device, fed by
 *   NAV messages (the rig role, discovery spec §4b), and no controllers.
 *   A navigating provider's controllers must be display-plane-relative
 *   (`RIG_LOCAL`, §4b.4) while the STATE wire format is stage-anchored, so
 *   the two are not offered together; STATE messages are then parsed and
 *   ignored.
 *
 * @param port        TCP port to listen on (loopback only); 0 = default
 *                    @ref NET_INPUT_DEFAULT_PORT.
 * @param navigation  see above.
 * @param out_devices receives the devices, in that order.
 * @param max_count   capacity of @p out_devices (2 suffices for both).
 * @param out_count   number written.
 *
 * @ingroup drv_net_input
 */
xrt_result_t
net_input_create_devices(uint16_t port,
                         bool navigation,
                         struct xrt_device **out_devices,
                         uint32_t max_count,
                         uint32_t *out_count);

/*!
 * Is a feeder currently connected? For a wire-protocol provider the peer
 * IS the hardware, so this backs
 * @ref xrt_input_plugin_iface::get_presence: with nothing feeding poses
 * the runtime gives the hand roles back to the qwerty fallback instead of
 * leaving the user with two frozen controllers.
 *
 * Non-blocking single-word read of state the hub thread maintains.
 *
 * @ingroup drv_net_input
 */
enum xrt_input_provider_presence
net_input_get_presence(void);

#ifdef __cplusplus
}
#endif
