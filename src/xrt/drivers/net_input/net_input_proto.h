// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  net_input wire protocol — the loopback feed format.
 *
 * Version 1 of the protocol an external tracking process speaks to the
 * `net_input` provider (ADR-034 / #823, derived from the transport idea
 * of Monado's removed `remote` driver, modernized: versioned handshake,
 * per-message framing, controllers and the rig only — the head never
 * comes from an input provider).
 *
 * Transport: TCP on 127.0.0.1 (loopback ONLY — the provider binds the
 * loopback address, never a routable interface), default port
 * @ref NET_INPUT_DEFAULT_PORT. One feeder connection at a time.
 *
 * Handshake: on connect, EACH side immediately sends a
 * @ref net_input_hello and validates the peer's (magic + version).
 * Mismatch → close.
 *
 * After the handshake the feeder streams @ref net_input_state_msg
 * (one per hand per update) and/or @ref net_input_nav_msg (the rig
 * pose, ADR-034 Amendment 4), and reads @ref net_input_haptic_msg
 * events off the same socket whenever the runtime applies haptic
 * feedback.
 *
 * NAV is an ADDITIVE message type inside version 1, not a version 2:
 * both sides send their hello at the same moment, so the provider cannot
 * tailor its version to the feeder's, and a v1 feeder that validates the
 * provider's hello (the reference feeder does) would reject a provider
 * that answered "2". Keeping v1 means every existing feeder keeps working
 * unchanged against a NAV-capable provider. The cost is on the other
 * pairing only: a provider that predates NAV treats type 3 as an unknown
 * message and drops the connection (WARN "unexpected message type 3"),
 * which a NAV feeder sees as the peer closing.
 *
 * All fields are little-endian (both ends are the same host in v1;
 * spelled out for the day that changes). Every struct's size is
 * static-asserted — the structs ARE the frame format, there is no
 * separate length prefix in v1; the leading `type` field routes and
 * future versions bump @ref NET_INPUT_PROTO_VERSION rather than
 * changing v1 layouts.
 *
 * Reference feeder: `scripts/net_input_feeder.py`.
 *
 * @author David Fattal
 * @ingroup drv_net_input
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*! "DXRI" in ASCII, little-endian. */
#define NET_INPUT_MAGIC 0x49525844u

#define NET_INPUT_PROTO_VERSION 1u

#define NET_INPUT_DEFAULT_PORT 9427

#define NET_INPUT_MSG_STATE 1u
#define NET_INPUT_MSG_HAPTIC 2u
#define NET_INPUT_MSG_NAV 3u

/*! Hand selector used by both message types. */
#define NET_INPUT_HAND_LEFT 0u
#define NET_INPUT_HAND_RIGHT 1u

/*! Button bits in @ref net_input_state_msg::buttons. */
#define NET_INPUT_BUTTON_SELECT_BIT (1u << 0)
#define NET_INPUT_BUTTON_MENU_BIT (1u << 1)

/*! Validity bits in @ref net_input_nav_msg::valid. */
#define NET_INPUT_NAV_POSITION_VALID_BIT (1u << 0)
#define NET_INPUT_NAV_ORIENTATION_VALID_BIT (1u << 1)

/*!
 * Exchanged by BOTH sides immediately after connect.
 */
struct net_input_hello
{
	uint32_t magic;   /*!< @ref NET_INPUT_MAGIC */
	uint32_t version; /*!< @ref NET_INPUT_PROTO_VERSION */
};

/*!
 * Feeder → provider: one hand's tracked state.
 */
struct net_input_state_msg
{
	uint32_t type;       /*!< @ref NET_INPUT_MSG_STATE */
	uint8_t hand;        /*!< NET_INPUT_HAND_* */
	uint8_t active;      /*!< 0 = untracked/asleep, 1 = tracked */
	uint8_t buttons;     /*!< NET_INPUT_BUTTON_*_BIT mask */
	uint8_t battery_pct; /*!< 0–100; 255 = unknown */

	/*! Feeder-side monotonic sample time in ns; 0 = "stamp on
	 *  receipt". Non-zero timestamps are mapped into the provider's
	 *  clock via a latency-floor offset estimate, then pushed into
	 *  m_relation_history for timestamp-correct prediction. */
	int64_t timestamp_ns;

	float position[3];         /*!< meters, base-space */
	float orientation[4];      /*!< quaternion x,y,z,w */
	float linear_velocity[3];  /*!< m/s; zeros are fine */
	float angular_velocity[3]; /*!< rad/s, base-space; zeros are fine */

	uint32_t reserved; /*!< must be 0 */
};

/*!
 * Provider → feeder: a haptic event the runtime applied
 * (`xrApplyHapticFeedback` → `xrt_device::set_output`).
 */
struct net_input_haptic_msg
{
	uint32_t type; /*!< @ref NET_INPUT_MSG_HAPTIC */
	uint8_t hand;  /*!< NET_INPUT_HAND_* */
	uint8_t reserved[3];

	float amplitude; /*!< 0.0–1.0 */
	float frequency; /*!< Hz; 0 = unspecified */
	int64_t duration_ns;
};

/*!
 * Feeder → provider: the rig (navigation) pose, N(t) of the discovery
 * spec §4b.3. Only used when the provider's `NAVIGATION` setting is 1;
 * otherwise it is parsed and ignored, so a feeder may always send it.
 *
 * Frame: the provider's navigation frame F — right-handed, +Y up,
 * −Z forward, metres, gravity-aligned. F's origin is the feeder's to
 * choose and the runtime never interprets it (it aligns the rig to F
 * at the first valid pose, and again at every recenter). The pose is
 * ABSOLUTE in F, never a delta, and never an eye or viewer pose.
 *
 * A rotation-only source (an IMU with no position) sends position
 * (0,0,0) WITH the position-valid bit set: the rig then stays at F's
 * origin and only turns. Clearing either valid bit (or stopping the
 * stream for longer than the provider's timeout) means "hold the rig";
 * the provider keeps the rig role while the feeder stays connected.
 */
struct net_input_nav_msg
{
	uint32_t type;        /*!< @ref NET_INPUT_MSG_NAV */
	uint8_t valid;        /*!< NET_INPUT_NAV_*_VALID_BIT mask */
	uint8_t reserved0[3]; /*!< must be 0 */

	/*! Feeder-side monotonic sample time in ns; 0 = "stamp on
	 *  receipt". Same clock mapping as @ref net_input_state_msg. */
	int64_t timestamp_ns;

	float position[3];         /*!< metres, in F */
	float orientation[4];      /*!< quaternion x,y,z,w, in F */
	float linear_velocity[3];  /*!< m/s in F; zeros are fine */
	float angular_velocity[3]; /*!< rad/s in F; zeros are fine */

	/*! Increment to request a recenter (the §4b.3 durable
	 *  NAVIGATION_RECENTER level). Any change from the previous NAV
	 *  message of the same connection is one recenter; the pose in that
	 *  same message is the post-reset pose. The first NAV message of a
	 *  connection only sets the baseline. Wraps freely. */
	uint32_t recenter_counter;
};

/* The structs ARE the frame format — pin their layouts. */
#ifdef __cplusplus
static_assert(sizeof(struct net_input_hello) == 8, "wire layout");
static_assert(sizeof(struct net_input_state_msg) == 72, "wire layout");
static_assert(sizeof(struct net_input_haptic_msg) == 24, "wire layout");
static_assert(sizeof(struct net_input_nav_msg) == 72, "wire layout");
static_assert(offsetof(struct net_input_nav_msg, timestamp_ns) == 8, "wire layout");
static_assert(offsetof(struct net_input_nav_msg, recenter_counter) == 68, "wire layout");
#else
_Static_assert(sizeof(struct net_input_hello) == 8, "wire layout");
_Static_assert(sizeof(struct net_input_state_msg) == 72, "wire layout");
_Static_assert(sizeof(struct net_input_haptic_msg) == 24, "wire layout");
_Static_assert(sizeof(struct net_input_nav_msg) == 72, "wire layout");
_Static_assert(offsetof(struct net_input_nav_msg, timestamp_ns) == 8, "wire layout");
_Static_assert(offsetof(struct net_input_nav_msg, recenter_counter) == 68, "wire layout");
#endif

#ifdef __cplusplus
}
#endif
