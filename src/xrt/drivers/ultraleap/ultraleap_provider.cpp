// Copyright 2023, Joseph Albers.
// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Ultraleap (Leap Motion) input provider — LeapC → motion controllers.
 *
 * Adapted from Monado's removed `ultraleap_v5` driver (`ulv5_driver.cpp`,
 * restored from the pre-strip history for #825): the LeapC poll thread and
 * 26-joint processing survive; the device model changes from one
 * hand-tracker `xrt_device` to TWO `khr/simple_controller` motion
 * controllers on the ADR-034 input-provider channel:
 *
 * - palm pose → grip/aim, pushed into `m_relation_history` with
 *   Leap-clock→monotonic mapping (latency-floor offset, the net_input
 *   pattern), so `get_tracked_pose(at_time_ns)` predicts correctly;
 * - pinch → select click, grab → menu click (hysteresis so a wavering
 *   strength doesn't chatter);
 * - the same two LeapC strengths UNTHRESHOLDED, as the XR_EXT_hand_interaction
 *   analog inputs (`pinch_ext/value`, `grasp_ext/value`, + `ready_ext`),
 *   reachable through an alternate `ext/hand_interaction_ext` binding profile;
 * - the full `xrt_hand_joint_set` is filled per hand and served via
 *   `get_hand_tracking`; the Tier-2 (#825) runtime wiring is in place
 *   (`claim_hand_tracking_roles` in target_builder_input_provider.c and the
 *   arbiter's dynamic hand-tracking slots), so XR_EXT_hand_tracking is live
 *   whenever this provider holds a role.
 *
 * Coordinate mapping: DESKTOP tracking mode (device on the desk, facing
 * up), published DISPLAY-PLANE-relative on a `XRT_TRACKING_TYPE_RIG_LOCAL`
 * origin (input-provider-discovery.md §4b.4, the same mechanism sim_input
 * uses since #2191). Leap's desktop frame shares the display plane's axes
 * (+X right, +Y up, +Z toward the user), so rotations pass through and only
 * positions are mapped — by default RELATIVELY, in display heights
 * (`p = H·anchor_h + H·gain · leap_m`), because on a 3D display the Leap's
 * physical pose relative to the panel is usually not known; `MAPPING` =
 * `physical` gives 1:1 metres from a measured mount instead. The mapping
 * itself is the pure `ultraleap_map.c` (unit-tested without a device).
 *
 * @author Joseph Albers <joseph.albers@outlook.de>
 * @author David Fattal
 * @ingroup drv_ultraleap
 */

#include "xrt/xrt_device.h"

#include "os/os_time.h"
#include "os/os_threading.h"

#include "math/m_relation_history.h"

#include "util/u_var.h"
#include "util/u_misc.h"
#include "util/u_device.h"
#include "util/u_logging.h"

#include "ultraleap_interface.h"
#include "ultraleap_map.h"

#include "LeapC.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mutex>


/*
 *
 * Structs and defines.
 *
 */

// Indices into base.inputs, matching ul_inputs_array below.
#define UL_SELECT 0
#define UL_MENU 1
#define UL_GRIP 2
#define UL_AIM 3
#define UL_HAND_TRACKING 4
#define UL_PINCH_VALUE 5
#define UL_PINCH_READY 6
#define UL_GRASP_VALUE 7
#define UL_GRASP_READY 8

/*!
 * Live device slots on the ONE process-scoped hub (#1545).
 *
 * Before the hub outlived its devices, two slots were enough: a hub served
 * exactly one XrInstance's left+right pair. A shared hub can be feeding
 * several instances at once — the conformance `multithreading` case creates
 * and destroys instances from several threads concurrently — so the slots
 * hold every live device and the poll thread updates each one whose hand
 * matches. Over-subscribing is survivable (the extra devices simply report
 * untracked), so this is a generous bound, not a contract.
 */
#define UL_MAX_DEVICES 16

// Pinch/grab hysteresis (LeapC strengths are 0..1).
#define UL_PRESS_THRESHOLD 0.85f
#define UL_RELEASE_THRESHOLD 0.55f

//! A LeapC strength as an XRT_INPUT_TYPE_VEC1_ZERO_TO_ONE value (NaN → 0).
static inline float
ul_clamp01(float v)
{
	return v > 1.0f ? 1.0f : (v > 0.0f ? v : 0.0f);
}

/*!
 * #941 idle watchdog: close our LeapC connection when no XR consumer has
 * polled poses/joints for this long. Hyperion runs the full tracking model
 * (measured: one whole CPU core) for connected clients regardless of use,
 * and upstream ships no auto-idle — so the provider stops being a client
 * while nobody looks. Client-isolated by design: we close OUR connection
 * rather than calling LeapSetPause, which is service-global and would stomp
 * concurrent Leap apps (e.g. LeiaViewer).
 */
#define UL_IDLE_TIMEOUT_NS (5LL * 1000 * 1000 * 1000)

/*!
 * How long `ul_create_devices` waits for LeapC to say whether a device is
 * attached before returning UNKNOWN and letting the answer arrive
 * asynchronously. The runtime's role arbiter re-reads presence every
 * ~250 ms either way, so this only buys a definitive verdict for the very
 * first arbitration — worth it because that one decides whether the app's
 * opening `xrSyncActions` binds Leap or qwerty, and a flip right after
 * startup costs an `XrEventDataInteractionProfileChanged`.
 * `DXR_ULTRALEAP_SETTLE_MS=0` disables the wait.
 */
#define UL_SETTLE_DEFAULT_MS 300

/*!
 * How long the poll thread waits after opening a connection before
 * concluding "nothing answered — no hardware". Covers the case where the
 * Ultraleap tracking service is not running at all: `LeapOpenConnection`
 * is asynchronous and succeeds regardless, so silence is the only signal.
 */
#define UL_CONNECT_GRACE_NS (1500LL * 1000 * 1000)

/*!
 * How long a reconnect after a #941 idle disconnect may keep failing before
 * the frozen PRESENT is declared stale. Longer than @ref UL_CONNECT_GRACE_NS
 * because a tracking service that is starting on demand legitimately refuses
 * connections for a moment.
 */
#define UL_RECONNECT_GRACE_NS (3LL * 1000 * 1000 * 1000)

static const enum xrt_space_relation_flags ul_valid_flags = (enum xrt_space_relation_flags)(
    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT);

struct ul_hub;

struct ul_device
{
	struct xrt_device base;

	struct ul_hub *hub;

	//! 0 = left, 1 = right (LeapC eLeapHandType order).
	int hand;

	//! Thread-safe pose buffer, fed by the poll thread.
	struct m_relation_history *history;

	//! Guarded by hub->mutex.
	bool tracked;
	bool btn_select;
	bool btn_menu;
	//! LeapC's own pinch / grab strength, 0..1, unthresholded (the tracker's
	//! signal, not a fingertip-distance derivation).
	float pinch_strength;
	float grab_strength;
	struct xrt_hand_joint_set joint_set;
};

struct ul_hub
{
	struct os_thread_helper oth;

	//! Guards device button/joint state and the offset estimate.
	struct os_mutex mutex;

	LEAP_CONNECTION connection;

	//! Latency-floor clock-offset estimate (monotonic_ns − leap_us*1000).
	int64_t clock_offset_ns;
	bool have_clock_offset;

	/*!
	 * Display-plane mapping (ultraleap_map.h). `map_cfg` + `display_height_m`
	 * are the source of truth — refreshed from the settings and the host's
	 * display geometry at every create_devices, and u_var-tunable live
	 * (`map_physical` mirrors `map_cfg.mode` for the debug UI); `map` is
	 * re-resolved from them at the top of every tracking frame. Guarded by
	 * mutex (u_var writes are unlocked, as for every u_var tunable).
	 */
	struct ul_map_config map_cfg;
	bool map_physical;
	float display_height_m;
	struct ul_map map;

	//! Diagnostics (u_var).
	uint64_t frame_count;

	//! #941 idle watchdog. last_activity_ns is guarded by mutex (marked
	//! from app threads); the connection state is poll-thread-owned.
	int64_t last_activity_ns;
	int64_t idle_since_ns;
	bool leap_connected;
	uint64_t idle_disconnects;

	//! Is a Leap device attached? Guarded by mutex; written by the poll
	//! thread from LeapC Device/DeviceLost/ConnectionLost events, read by
	//! the runtime's role arbiter through ul_get_presence().
	enum xrt_input_provider_presence presence;

	//! Attached-device count behind `presence`. Guarded by mutex.
	int32_t attached_devices;

	//! When the current connection attempt started; poll-thread-owned.
	//! After UL_CONNECT_GRACE_NS of silence an UNKNOWN presence becomes
	//! ABSENT — a service that never answers means no hardware.
	int64_t connect_started_ns;

	/*!
	 * Deadline for re-confirming a PRESENT that survived a #941 idle
	 * disconnect, or 0 when there is nothing to re-confirm.
	 * Poll-thread-owned. See ul_poll_thread for why this exists.
	 */
	int64_t revalidate_deadline_ns;

	/*!
	 * When the current post-idle revival started trying to reconnect, or 0
	 * when not reviving. Poll-thread-owned. A reconnect that keeps failing
	 * past @ref UL_RECONNECT_GRACE_NS means the on-demand tracking service
	 * went away with the hardware.
	 */
	int64_t reconnect_started_ns;

	/*!
	 * The tracking service dropped the connection (ConnectionLost) —
	 * reconnect eagerly, NOT gated on input activity. With the roles on
	 * qwerty nothing polls this provider, so an activity-gated reconnect
	 * would never fire and a dead connection can never see the hardware
	 * come back. Poll-thread-owned.
	 */
	bool eager_reconnect;

	//! Every live device across every XrInstance sharing this hub.
	//! Guarded by mutex; a NULL slot is free.
	struct ul_device *devices[UL_MAX_DEVICES];

	//! Live device count. Reaching 0 no longer tears the hub down — see
	//! @ref g_ul_hub (#1545).
	int device_refcount;
};

/*!
 * Process-wide mirror of the live hub's `presence`, so `ul_get_presence()`
 * needs neither the hub pointer nor a lock. A single naturally-aligned
 * word written by the poll thread and read by the runtime's arbiter: a
 * stale read costs at most one arbitration round (~250 ms), and there is
 * no value it can tear into that is not one of the three valid states.
 * (Deliberately not `<stdatomic.h>` — see the MinGW portability rules in
 * CLAUDE.md.)
 */
static int g_ul_presence = (int)XRT_INPUT_PROVIDER_PRESENCE_UNKNOWN;

//! Record a presence transition. Hub state under the lock, mirror outside.
static void
ul_set_presence(struct ul_hub *hub, enum xrt_input_provider_presence presence)
{
	os_mutex_lock(&hub->mutex);
	bool changed = hub->presence != presence;
	hub->presence = presence;
	os_mutex_unlock(&hub->mutex);

	g_ul_presence = (int)presence;

	if (changed) {
		U_LOG_W("ultraleap: device presence -> %s.", presence == XRT_INPUT_PROVIDER_PRESENCE_PRESENT ? "PRESENT"
		                                             : presence == XRT_INPUT_PROVIDER_PRESENCE_ABSENT
		                                                 ? "ABSENT"
		                                                 : "UNKNOWN");
	}
}

//! #941: an XR consumer touched this provider — keep (or revive) the
//! LeapC connection. Called from update_inputs / get_tracked_pose /
//! get_hand_tracking, i.e. both the controller-emulation and the
//! hand-joint paths count as activity (begin/end_feature deliberately
//! does NOT gate this — controllers never begin the hand-tracking
//! feature and must keep tracking alive on their own).
static inline void
ul_mark_activity(struct ul_hub *hub)
{
	os_mutex_lock(&hub->mutex);
	hub->last_activity_ns = (int64_t)os_monotonic_get_ns();
	os_mutex_unlock(&hub->mutex);
}

static const char *
leap_result_to_string(eLeapRS result)
{
	switch (result) {
	case eLeapRS_Success: return "eLeapRS_Success";
	case eLeapRS_UnknownError: return "eLeapRS_UnknownError";
	case eLeapRS_InvalidArgument: return "eLeapRS_InvalidArgument";
	case eLeapRS_InsufficientResources: return "eLeapRS_InsufficientResources";
	case eLeapRS_InsufficientBuffer: return "eLeapRS_InsufficientBuffer";
	case eLeapRS_Timeout: return "eLeapRS_Timeout";
	case eLeapRS_NotConnected: return "eLeapRS_NotConnected";
	case eLeapRS_HandshakeIncomplete: return "eLeapRS_HandshakeIncomplete";
	case eLeapRS_BufferSizeOverflow: return "eLeapRS_BufferSizeOverflow";
	case eLeapRS_ProtocolError: return "eLeapRS_ProtocolError";
	case eLeapRS_InvalidClientID: return "eLeapRS_InvalidClientID";
	case eLeapRS_UnexpectedClosed: return "eLeapRS_UnexpectedClosed";
	case eLeapRS_UnknownImageFrameRequest: return "eLeapRS_UnknownImageFrameRequest";
	case eLeapRS_UnknownTrackingFrameID: return "eLeapRS_UnknownTrackingFrameID";
	case eLeapRS_RoutineIsNotSeer: return "eLeapRS_RoutineIsNotSeer";
	case eLeapRS_TimestampTooEarly: return "eLeapRS_TimestampTooEarly";
	case eLeapRS_ConcurrentPoll: return "eLeapRS_ConcurrentPoll";
	case eLeapRS_NotAvailable: return "eLeapRS_NotAvailable";
	case eLeapRS_NotStreaming: return "eLeapRS_NotStreaming";
	case eLeapRS_CannotOpenDevice: return "eLeapRS_CannotOpenDevice";
	default: return "unknown result type.";
	}
}


/*
 *
 * Coordinate mapping (desktop mount).
 *
 */

//! Leap desktop-frame mm → display-plane metres (hub->map, resolved per frame).
static inline struct xrt_vec3
ul_map_position(const struct ul_hub *hub, LEAP_VECTOR v)
{
	return ul_map_position_mm(&hub->map, v.x, v.y, v.z);
}

//! Leap orientation → display plane: the frames share axes, so it passes through.
static inline struct xrt_quat
ul_map_rotation(LEAP_QUATERNION q)
{
	return ul_map_orientation(q.x, q.y, q.z, q.w);
}

//! Re-resolve hub->map from the (possibly u_var-tweaked) config. Caller holds hub->mutex.
static void
ul_hub_resolve_map(struct ul_hub *hub)
{
	hub->map_cfg.mode = hub->map_physical ? UL_MAPPING_PHYSICAL : UL_MAPPING_RELATIVE;
	ul_map_resolve(&hub->map_cfg, hub->display_height_m, &hub->map);
}

//! Map a Leap-clock microsecond stamp into the monotonic domain.
static int64_t
ul_map_timestamp(struct ul_hub *hub, int64_t leap_us, int64_t recv_ns)
{
	if (leap_us == 0) {
		return recv_ns;
	}
	int64_t leap_ns = leap_us * 1000;
	int64_t inst = recv_ns - leap_ns;
	if (!hub->have_clock_offset || inst < hub->clock_offset_ns) {
		hub->clock_offset_ns = inst; // latency floor
		hub->have_clock_offset = true;
	} else {
		// Slow decay so genuine clock drift doesn't pin a stale minimum.
		hub->clock_offset_ns += (inst - hub->clock_offset_ns) / 1024;
	}
	return leap_ns + hub->clock_offset_ns;
}


/*
 *
 * Joint processing (from ulv5_driver.cpp, desktop-frame mapping).
 *
 */

static void
ul_process_joint(const struct ul_hub *hub,
                 LEAP_VECTOR joint_pos,
                 LEAP_QUATERNION joint_orientation,
                 float width,
                 struct xrt_hand_joint_value *joint)
{
	joint->radius = ul_map_radius_from_width_mm(&hub->map, width);
	struct xrt_space_relation *relation = &joint->relation;

	relation->pose.orientation = ul_map_rotation(joint_orientation);
	relation->pose.position = ul_map_position(hub, joint_pos);
	relation->relation_flags = ul_valid_flags;
}

static void
ul_process_hand(struct ul_hub *hub, const LEAP_HAND *hand, struct xrt_hand_joint_set *out_set)
{
// Access to individual joints of the set being built.
#define JS(y) &out_set->values.hand_joint_set_default[XRT_HAND_JOINT_##y]

	ul_process_joint(hub, hand->palm.position, hand->palm.orientation, hand->palm.width, JS(PALM));
	// wrist is the next_joint of the arm
	ul_process_joint(hub, hand->arm.next_joint, hand->arm.rotation, hand->arm.width, JS(WRIST));
	// Palm and wrist are flat: their radius is half their THICKNESS, not half
	// the width Leap reports (which made ~4 cm / ~3 cm spheres). ultraleap_map.h.
	out_set->values.hand_joint_set_default[XRT_HAND_JOINT_PALM].radius =
	    ul_map_palm_radius_from_width_mm(&hub->map, hand->palm.width);
	out_set->values.hand_joint_set_default[XRT_HAND_JOINT_WRIST].radius =
	    ul_map_wrist_radius_from_width_mm(&hub->map, hand->arm.width);
	// thumb
	ul_process_joint(hub, hand->thumb.proximal.prev_joint, hand->thumb.proximal.rotation,
	                 hand->thumb.proximal.width, JS(THUMB_METACARPAL));
	ul_process_joint(hub, hand->thumb.intermediate.prev_joint, hand->thumb.intermediate.rotation,
	                 hand->thumb.intermediate.width, JS(THUMB_PROXIMAL));
	ul_process_joint(hub, hand->thumb.distal.prev_joint, hand->thumb.distal.rotation, hand->thumb.distal.width,
	                 JS(THUMB_DISTAL));
	ul_process_joint(hub, hand->thumb.distal.next_joint, hand->thumb.distal.rotation, hand->thumb.distal.width,
	                 JS(THUMB_TIP));
	// index
	ul_process_joint(hub, hand->index.metacarpal.prev_joint, hand->index.metacarpal.rotation,
	                 hand->index.metacarpal.width, JS(INDEX_METACARPAL));
	ul_process_joint(hub, hand->index.proximal.prev_joint, hand->index.proximal.rotation,
	                 hand->index.proximal.width, JS(INDEX_PROXIMAL));
	ul_process_joint(hub, hand->index.intermediate.prev_joint, hand->index.intermediate.rotation,
	                 hand->index.intermediate.width, JS(INDEX_INTERMEDIATE));
	ul_process_joint(hub, hand->index.distal.prev_joint, hand->index.distal.rotation, hand->index.distal.width,
	                 JS(INDEX_DISTAL));
	ul_process_joint(hub, hand->index.distal.next_joint, hand->index.distal.rotation, hand->index.distal.width,
	                 JS(INDEX_TIP));
	// middle
	ul_process_joint(hub, hand->middle.metacarpal.prev_joint, hand->middle.metacarpal.rotation,
	                 hand->middle.metacarpal.width, JS(MIDDLE_METACARPAL));
	ul_process_joint(hub, hand->middle.proximal.prev_joint, hand->middle.proximal.rotation,
	                 hand->middle.proximal.width, JS(MIDDLE_PROXIMAL));
	ul_process_joint(hub, hand->middle.intermediate.prev_joint, hand->middle.intermediate.rotation,
	                 hand->middle.intermediate.width, JS(MIDDLE_INTERMEDIATE));
	ul_process_joint(hub, hand->middle.distal.prev_joint, hand->middle.distal.rotation, hand->middle.distal.width,
	                 JS(MIDDLE_DISTAL));
	ul_process_joint(hub, hand->middle.distal.next_joint, hand->middle.distal.rotation, hand->middle.distal.width,
	                 JS(MIDDLE_TIP));
	// ring
	ul_process_joint(hub, hand->ring.metacarpal.prev_joint, hand->ring.metacarpal.rotation,
	                 hand->ring.metacarpal.width, JS(RING_METACARPAL));
	ul_process_joint(hub, hand->ring.proximal.prev_joint, hand->ring.proximal.rotation, hand->ring.proximal.width,
	                 JS(RING_PROXIMAL));
	ul_process_joint(hub, hand->ring.intermediate.prev_joint, hand->ring.intermediate.rotation,
	                 hand->ring.intermediate.width, JS(RING_INTERMEDIATE));
	ul_process_joint(hub, hand->ring.distal.prev_joint, hand->ring.distal.rotation, hand->ring.distal.width,
	                 JS(RING_DISTAL));
	ul_process_joint(hub, hand->ring.distal.next_joint, hand->ring.distal.rotation, hand->ring.distal.width,
	                 JS(RING_TIP));
	// pinky
	ul_process_joint(hub, hand->pinky.metacarpal.prev_joint, hand->pinky.metacarpal.rotation,
	                 hand->pinky.metacarpal.width, JS(LITTLE_METACARPAL));
	ul_process_joint(hub, hand->pinky.proximal.prev_joint, hand->pinky.proximal.rotation,
	                 hand->pinky.proximal.width, JS(LITTLE_PROXIMAL));
	ul_process_joint(hub, hand->pinky.intermediate.prev_joint, hand->pinky.intermediate.rotation,
	                 hand->pinky.intermediate.width, JS(LITTLE_INTERMEDIATE));
	ul_process_joint(hub, hand->pinky.distal.prev_joint, hand->pinky.distal.rotation, hand->pinky.distal.width,
	                 JS(LITTLE_DISTAL));
	ul_process_joint(hub, hand->pinky.distal.next_joint, hand->pinky.distal.rotation, hand->pinky.distal.width,
	                 JS(LITTLE_TIP));
#undef JS

	// The joints above are display-plane poses, but the state tracker
	// composes hand_pose onto every joint: express them relative to this
	// frame's palm, which becomes hand_pose (the palm is applied once).
	ul_map_joints_to_hand_frame(out_set);
}


/*
 *
 * Poll thread.
 *
 */

static void
ul_handle_tracking_event(struct ul_hub *hub, const LEAP_TRACKING_EVENT *ev, int64_t recv_ns)
{
	bool seen[2] = {false, false};

	os_mutex_lock(&hub->mutex);
	int64_t ts = ul_map_timestamp(hub, (int64_t)ev->info.timestamp, recv_ns);
	hub->frame_count++;
	ul_hub_resolve_map(hub);
	os_mutex_unlock(&hub->mutex);

	for (uint32_t i = 0; i < ev->nHands; i++) {
		const LEAP_HAND *hand = &ev->pHands[i];
		int idx = hand->type == eLeapHandType_Left ? 0 : 1;
		if (seen[idx]) {
			continue;
		}
		seen[idx] = true;

		// The slot is both READ and USED under the hub lock. The hub
		// now outlives any one XrInstance's devices (#1545), so this
		// thread runs while devices come and go; ul_device_destroy
		// clears the slot under this same lock and only frees the
		// device afterwards, which makes a pointer fetched outside the
		// lock a use-after-free waiting to happen.
		os_mutex_lock(&hub->mutex);
		for (int s = 0; s < UL_MAX_DEVICES; s++) {
			struct ul_device *dev = hub->devices[s];
			if (dev == NULL || dev->hand != idx) {
				continue;
			}

			// Pose → relation history (palm = grip/aim anchor).
			struct xrt_space_relation rel = {};
			rel.pose.position = ul_map_position(hub, hand->palm.position);
			rel.pose.orientation = ul_map_rotation(hand->palm.orientation);
			// Leap's palm velocity, scaled by the same gain as the
			// positions so prediction moves the hand at scene scale.
			rel.linear_velocity = ul_map_velocity_mm_s(&hub->map, hand->palm.velocity.x,
			                                           hand->palm.velocity.y, hand->palm.velocity.z);
			rel.relation_flags = (enum xrt_space_relation_flags)(
			    ul_valid_flags | XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT);
			m_relation_history_push(dev->history, &rel, ts);

			dev->tracked = true;
			if (hand->pinch_strength > UL_PRESS_THRESHOLD) {
				dev->btn_select = true;
			} else if (hand->pinch_strength < UL_RELEASE_THRESHOLD) {
				dev->btn_select = false;
			}
			if (hand->grab_strength > UL_PRESS_THRESHOLD) {
				dev->btn_menu = true;
			} else if (hand->grab_strength < UL_RELEASE_THRESHOLD) {
				dev->btn_menu = false;
			}
			dev->pinch_strength = ul_clamp01(hand->pinch_strength);
			dev->grab_strength = ul_clamp01(hand->grab_strength);
			ul_process_hand(hub, hand, &dev->joint_set);
		}
		os_mutex_unlock(&hub->mutex);
	}

	// A hand that vanished from the frame goes untracked (inputs
	// deactivate; the pose history keeps predicting briefly, which is
	// the desired coast-out).
	os_mutex_lock(&hub->mutex);
	for (int s = 0; s < UL_MAX_DEVICES; s++) {
		struct ul_device *dev = hub->devices[s];
		if (dev == NULL || seen[dev->hand]) {
			continue;
		}
		dev->tracked = false;
		dev->btn_select = false;
		dev->btn_menu = false;
		dev->pinch_strength = 0.0f;
		dev->grab_strength = 0.0f;
	}
	os_mutex_unlock(&hub->mutex);
}

static bool
ul_open_connection(struct ul_hub *hub)
{
	if (LeapOpenConnection(hub->connection) != eLeapRS_Success) {
		return false;
	}
	LeapSetTrackingMode(hub->connection, eLeapTrackingMode_Desktop);
	hub->connect_started_ns = (int64_t)os_monotonic_get_ns();
	return true;
}

//! Deactivate both devices' inputs (used on idle disconnect, #941, and
//! whenever the hardware goes away).
static void
ul_set_all_untracked(struct ul_hub *hub)
{
	os_mutex_lock(&hub->mutex);
	for (int s = 0; s < UL_MAX_DEVICES; s++) {
		struct ul_device *dev = hub->devices[s];
		if (dev != NULL) {
			dev->tracked = false;
			dev->btn_select = false;
			dev->btn_menu = false;
			dev->pinch_strength = 0.0f;
			dev->grab_strength = 0.0f;
		}
	}
	os_mutex_unlock(&hub->mutex);
}

/*!
 * Fold a LeapC connection/device event into the presence state. LeapC
 * replays a `Device` event for every already-attached device when a
 * connection opens, so this covers both "was plugged in before we
 * started" and "plugged in while we were running".
 */
static void
ul_handle_presence_event(struct ul_hub *hub, const LEAP_CONNECTION_MESSAGE *msg)
{
	switch (msg->type) {
	case eLeapEventType_Device:
		os_mutex_lock(&hub->mutex);
		hub->attached_devices++;
		os_mutex_unlock(&hub->mutex);
		ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_PRESENT);
		break;

	case eLeapEventType_DeviceLost: {
		os_mutex_lock(&hub->mutex);
		if (hub->attached_devices > 0) {
			hub->attached_devices--;
		}
		int32_t remaining = hub->attached_devices;
		os_mutex_unlock(&hub->mutex);
		if (remaining == 0) {
			ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
			ul_set_all_untracked(hub);
		}
		break;
	}

	case eLeapEventType_ConnectionLost:
		os_mutex_lock(&hub->mutex);
		hub->attached_devices = 0;
		os_mutex_unlock(&hub->mutex);
		ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
		ul_set_all_untracked(hub);

		// A lost connection never comes back by polling it —
		// LeapPollConnection just returns Timeout forever, silently.
		// Recycle it and reconnect eagerly (see eager_reconnect).
		LeapCloseConnection(hub->connection);
		hub->leap_connected = false;
		hub->eager_reconnect = true;
		U_LOG_W("ultraleap: tracking service dropped the connection — reconnecting eagerly.");
		break;

	default: break;
	}
}

static void *
ul_poll_thread(void *ptr)
{
	struct ul_hub *hub = (struct ul_hub *)ptr;

	if (!ul_open_connection(hub)) {
		U_LOG_E("ultraleap: LeapOpenConnection failed — is the Ultraleap tracking service running?");
		ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
		return NULL;
	}
	hub->leap_connected = true;
	U_LOG_W("ultraleap: connection open (desktop tracking mode); hands appear when the device sees them.");

	while (os_thread_helper_is_running(&hub->oth)) {
		os_mutex_lock(&hub->mutex);
		int64_t last_activity = hub->last_activity_ns;
		enum xrt_input_provider_presence presence = hub->presence;
		os_mutex_unlock(&hub->mutex);
		int64_t now = (int64_t)os_monotonic_get_ns();

		if (!hub->leap_connected) {
			// Idle (#941): wait cheaply for an activity mark newer
			// than the disconnect, then revive the connection. A
			// connection the SERVICE dropped skips the activity
			// gate instead — nothing may be polling us while
			// qwerty holds the roles, and only an open connection
			// can ever see the hardware come back.
			if (!hub->eager_reconnect && last_activity <= hub->idle_since_ns) {
				os_nanosleep(100 * 1000 * 1000); // 100 ms
				continue;
			}
			if (hub->reconnect_started_ns == 0) {
				hub->reconnect_started_ns = now; // First try of this revival.
			}
			if (!ul_open_connection(hub)) {
				// Keep retrying — but a reconnect that keeps
				// failing is itself evidence: the tracking
				// service is on-demand, so it goes away with the
				// hardware. Do not sit on a frozen PRESENT while
				// that is true, or the hand roles never return
				// to qwerty. Timed from the first attempt, not
				// from the disconnect: a box that sat idle for
				// an hour still gets a fair window.
				if (presence == XRT_INPUT_PROVIDER_PRESENCE_PRESENT &&
				    now - hub->reconnect_started_ns > UL_RECONNECT_GRACE_NS) {
					U_LOG_W("ultraleap: reconnect failing for %d s — treating as unplugged.",
					        (int)(UL_RECONNECT_GRACE_NS / (1000 * 1000 * 1000)));
					ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
					ul_set_all_untracked(hub);
				} else if (!hub->eager_reconnect) {
					U_LOG_W("ultraleap: reconnect failed — retrying while input is being polled.");
				}
				// Eager retries are silent (already announced once)
				// and slower — the service may be gone for good.
				os_nanosleep(hub->eager_reconnect ? 1000LL * 1000 * 1000 : 500LL * 1000 * 1000);
				continue;
			}
			hub->leap_connected = true;
			hub->reconnect_started_ns = 0;
			const bool was_eager = hub->eager_reconnect;
			hub->eager_reconnect = false;

			// The frozen PRESENT is now a CLAIM, not a fact: the
			// device may have been unplugged while we were not
			// listening, and a connection that was closed cannot
			// have reported it. Drop the device count and give
			// LeapC the grace window to replay its Device events;
			// if none arrive the claim is stale and we say ABSENT
			// below. Presence itself stays PRESENT meanwhile, so a
			// device that IS still attached never flaps the hand
			// roles over to qwerty and back.
			os_mutex_lock(&hub->mutex);
			hub->attached_devices = 0;
			os_mutex_unlock(&hub->mutex);
			hub->revalidate_deadline_ns = now + UL_CONNECT_GRACE_NS;

			U_LOG_W("ultraleap: %s — Leap connection reopened.",
			        was_eager ? "tracking service back" : "input polled again (#941)");
		}

		// Revalidation verdict (see the reopen path above).
		if (hub->revalidate_deadline_ns != 0 && now > hub->revalidate_deadline_ns) {
			os_mutex_lock(&hub->mutex);
			int32_t attached = hub->attached_devices;
			os_mutex_unlock(&hub->mutex);

			hub->revalidate_deadline_ns = 0;
			if (attached == 0) {
				U_LOG_W("ultraleap: no device replayed after reopen — unplugged while idle.");
				ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
				ul_set_all_untracked(hub);
				presence = XRT_INPUT_PROVIDER_PRESENCE_ABSENT;
			}
		}

		// Nothing has answered since we opened the connection: no
		// tracking service, or a service with no device attached.
		// Either way there is no hardware here, so say so and let the
		// runtime hand the hand roles to qwerty.
		if (presence == XRT_INPUT_PROVIDER_PRESENCE_UNKNOWN &&
		    now - hub->connect_started_ns > UL_CONNECT_GRACE_NS) {
			ul_set_presence(hub, XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
			presence = XRT_INPUT_PROVIDER_PRESENCE_ABSENT;
		}

		// #941 idle watchdog: no XR consumer for a while → stop being
		// a tracking-service client until someone polls again.
		//
		// Only worth doing when a device is actually attached — that
		// is the case where Hyperion burns a core running the tracking
		// model for us. With no hardware there is nothing to save, and
		// staying connected is what lets us SEE a Leap get plugged in
		// (a closed connection can never report a Device event), so
		// presence would otherwise be pinned at ABSENT forever.
		if (presence == XRT_INPUT_PROVIDER_PRESENCE_PRESENT && now - last_activity > UL_IDLE_TIMEOUT_NS) {
			LeapCloseConnection(hub->connection);
			hub->leap_connected = false;
			hub->idle_since_ns = now;
			hub->reconnect_started_ns = 0;
			hub->idle_disconnects++;
			ul_set_all_untracked(hub);
			// Presence is deliberately FROZEN at PRESENT across an
			// idle disconnect: we closed the connection, the user
			// did not unplug the device. Anything that polls input
			// revives the connection (ul_mark_activity) and the
			// replayed Device events re-confirm it.
			U_LOG_W(
			    "ultraleap: no input consumer for %d s — Leap connection closed "
			    "(#941; reopens on demand).",
			    (int)(UL_IDLE_TIMEOUT_NS / (1000 * 1000 * 1000)));
			continue;
		}

		LEAP_CONNECTION_MESSAGE msg;
		eLeapRS result = LeapPollConnection(hub->connection, 500 /* ms */, &msg);
		if (result == eLeapRS_Timeout) {
			continue; // idle — re-check the stop flag
		}
		if (result != eLeapRS_Success) {
			U_LOG_W(
			    "ultraleap: LeapPollConnection returned %s — "
			    "TIP: use a full-bandwidth USB port, not a shared hub.",
			    leap_result_to_string(result));
			continue;
		}
		if (msg.type == eLeapEventType_Tracking) {
			ul_handle_tracking_event(hub, msg.tracking_event, (int64_t)os_monotonic_get_ns());
		} else {
			ul_handle_presence_event(hub, &msg);
		}
	}

	return NULL;
}


/*
 *
 * Hub lifetime.
 *
 */

/*!
 * THE hub — one per process (#1545).
 *
 * The LeapC connection and the ~10 threads LeapC spawns behind it are the
 * expensive, long-lived half of this provider; the two `xrt_device`s in
 * front of them are cheap and belong to one XrInstance's system devices.
 * The hub used to be refcounted onto the devices ALONE, so every
 * `xrCreateInstance` / `xrDestroyInstance` pair created and destroyed a
 * LeapC connection — 547 of them in the conformance run of #1545, each one
 * a fresh thread-pool spin-up racing everything else in the process. (The
 * fault landed in an NVIDIA GL ICD worker published mid-spin-up, not in
 * DisplayXR code; the churn is what kept handing it the chance.)
 *
 * So the hub now outlives the devices: created on the first
 * `create_devices`, retained across every later teardown, reused by the
 * next instance. Nothing is kept busy meanwhile — the #941 idle watchdog
 * already closes the LeapC connection once nothing polls it and reopens it
 * on the next device's first activity mark, so a resident hub with no
 * devices costs one sleeping poll thread and no tracking-service client.
 *
 * Deliberately NOT torn down at process exit. The only hooks available are
 * `atexit` / DLL detach, which on Windows run AFTER every other thread has
 * been terminated — joining the poll thread or calling into LeapC there is
 * how you acquire an exit hang, not how you avoid one. The provider DLL is
 * never unloaded either, for the same reason the DP loader leaks its
 * handles (`target_input_plugin_loader.h`).
 *
 * `DXR_ULTRALEAP_PERSIST_HUB=0` restores the pre-#1545 per-instance
 * teardown, for bisecting.
 */
static struct ul_hub *g_ul_hub = NULL;

/*!
 * Guards @ref g_ul_hub and the create/destroy transitions around it.
 *
 * A function-local static so its own initialisation is race-free without
 * `<stdatomic.h>` (banned here for portability — see CLAUDE.md) and
 * without assuming a single-threaded first call: the conformance
 * `multithreading` case creates instances from several threads at once.
 * Lock order is always `ul_hub_lock()` → `hub->mutex`; the poll thread
 * takes only the latter.
 */
static std::mutex &
ul_hub_lock(void)
{
	static std::mutex lock;
	return lock;
}

//! Does the hub outlive its devices? Read once. Caller holds ul_hub_lock().
static bool
ul_hub_persists(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *env = getenv("DXR_ULTRALEAP_PERSIST_HUB");
		cached = (env == NULL || env[0] != '0') ? 1 : 0;
		if (cached == 0) {
			U_LOG_W("ultraleap: DXR_ULTRALEAP_PERSIST_HUB=0 — hub torn down per XrInstance.");
		}
	}
	return cached != 0;
}

static void
ul_hub_destroy(struct ul_hub *hub)
{
	os_thread_helper_stop_and_wait(&hub->oth);

	// The poll thread is gone, so nothing maintains presence any more.
	g_ul_presence = (int)XRT_INPUT_PROVIDER_PRESENCE_UNKNOWN;

	if (hub->leap_connected) {
		LeapCloseConnection(hub->connection);
	}
	LeapDestroyConnection(hub->connection);

	u_var_remove_root(hub);
	os_thread_helper_destroy(&hub->oth);
	os_mutex_destroy(&hub->mutex);
	free(hub);
}

/*!
 * Build the hub: LeapC connection + poll thread + debug vars. Returns NULL
 * and sets @p out_err on failure. Caller holds ul_hub_lock().
 */
static struct ul_hub *
ul_hub_create(const struct ul_map_config *map_cfg, float display_height_m, xrt_result_t *out_err)
{
	*out_err = XRT_ERROR_ALLOCATION;

	struct ul_hub *hub = U_TYPED_CALLOC(struct ul_hub);
	if (hub == NULL) {
		return NULL;
	}
	hub->map_cfg = *map_cfg;
	hub->map_physical = map_cfg->mode == UL_MAPPING_PHYSICAL;
	hub->display_height_m = display_height_m;
	ul_hub_resolve_map(hub);
	hub->presence = XRT_INPUT_PROVIDER_PRESENCE_UNKNOWN;
	g_ul_presence = (int)XRT_INPUT_PROVIDER_PRESENCE_UNKNOWN;
	// #941: startup grace — the idle watchdog only fires once nothing has
	// polled for the timeout, so probes/tests see frames immediately.
	hub->last_activity_ns = (int64_t)os_monotonic_get_ns();

	if (os_mutex_init(&hub->mutex) != 0) {
		free(hub);
		return NULL;
	}
	if (os_thread_helper_init(&hub->oth) != 0) {
		os_mutex_destroy(&hub->mutex);
		free(hub);
		return NULL;
	}

	eLeapRS result = LeapCreateConnection(NULL, &hub->connection);
	if (result != eLeapRS_Success) {
		U_LOG_E("ultraleap: LeapCreateConnection failed (%s) — falling back.", leap_result_to_string(result));
		os_thread_helper_destroy(&hub->oth);
		os_mutex_destroy(&hub->mutex);
		free(hub);
		*out_err = XRT_ERROR_DEVICE_CREATION_FAILED;
		return NULL;
	}

	// Started before any device exists: every slot is NULL and the poll
	// thread skips them, which is exactly the state it has to survive
	// between instances anyway.
	if (os_thread_helper_start(&hub->oth, ul_poll_thread, hub) != 0) {
		LeapDestroyConnection(hub->connection);
		os_thread_helper_destroy(&hub->oth);
		os_mutex_destroy(&hub->mutex);
		free(hub);
		return NULL;
	}

	u_var_add_root(hub, "Ultraleap Input Hub", true);
	u_var_add_ro_u64(hub, &hub->frame_count, "tracking_frame_count");
	u_var_add_bool(hub, &hub->map_physical, "mapping_physical");
	u_var_add_vec3_f32(hub, &hub->map_cfg.anchor_h, "anchor_h (relative)");
	u_var_add_f32(hub, &hub->map_cfg.gain_h_per_m, "gain_h_per_m (relative)");
	u_var_add_vec3_f32(hub, &hub->map_cfg.mount_m, "mount_m (physical)");
	u_var_add_f32(hub, &hub->display_height_m, "display_height_m");
	u_var_add_bool(hub, &hub->leap_connected, "leap_connected");
	u_var_add_ro_u64(hub, &hub->idle_disconnects, "idle_disconnects");
	u_var_add_ro_i32(hub, &hub->attached_devices, "attached_devices");

	*out_err = XRT_SUCCESS;
	return hub;
}


/*
 *
 * Device member functions.
 *
 */

static inline struct ul_device *
ul_device(struct xrt_device *xdev)
{
	return (struct ul_device *)xdev;
}

static void
ul_device_destroy(struct xrt_device *xdev)
{
	struct ul_device *dev = ul_device(xdev);
	struct ul_hub *hub = dev->hub;

	// Lock order: process hub lock, then hub->mutex — ul_create_devices
	// takes them in the same order.
	std::lock_guard<std::mutex> guard(ul_hub_lock());

	os_mutex_lock(&hub->mutex);
	for (int s = 0; s < UL_MAX_DEVICES; s++) {
		if (hub->devices[s] == dev) {
			hub->devices[s] = NULL;
			break;
		}
	}
	int remaining = --hub->device_refcount;
	os_mutex_unlock(&hub->mutex);

	// Safe only because the slot was cleared under hub->mutex above: the
	// poll thread reads and uses a slot under that same lock.
	m_relation_history_destroy(&dev->history);
	u_device_free(&dev->base);

	if (remaining > 0) {
		return;
	}

	if (ul_hub_persists()) {
		// #1545: the hub stays for the process. The #941 watchdog
		// closes the LeapC connection shortly after this, so an idle
		// box is left with a sleeping poll thread and no
		// tracking-service client — and the NEXT xrCreateInstance
		// reuses this connection instead of spinning a new LeapC
		// thread pool up alongside whatever else the process is doing.
		// WARN once, then INFO: the first retain is the lifecycle
		// event worth seeing in a log, the next 500 are the steady
		// state (aux INFO is dropped from the hot path anyway).
		static bool announced = false;
		if (!announced) {
			announced = true;
			U_LOG_W(
			    "ultraleap: last device destroyed — hub retained for the process (#1545); "
			    "the next XrInstance reuses this LeapC connection.");
		} else {
			U_LOG_I("ultraleap: last device destroyed — hub retained (#1545).");
		}
		return;
	}

	if (g_ul_hub == hub) {
		g_ul_hub = NULL;
	}
	ul_hub_destroy(hub);
}

static xrt_result_t
ul_device_update_inputs(struct xrt_device *xdev)
{
	struct ul_device *dev = ul_device(xdev);
	int64_t now = (int64_t)os_monotonic_get_ns();

	ul_mark_activity(dev->hub); // #941

	os_mutex_lock(&dev->hub->mutex);
	bool tracked = dev->tracked;
	bool select = dev->btn_select;
	bool menu = dev->btn_menu;
	float pinch = dev->pinch_strength;
	float grasp = dev->grab_strength;
	os_mutex_unlock(&dev->hub->mutex);

	for (uint32_t i = 0; i < xdev->input_count; i++) {
		xdev->inputs[i].active = tracked;
		xdev->inputs[i].timestamp = now;
	}
	if (!tracked) {
		for (uint32_t i = 0; i < xdev->input_count; i++) {
			U_ZERO(&xdev->inputs[i].value);
		}
		return XRT_SUCCESS;
	}
	xdev->inputs[UL_SELECT].value.boolean = select;
	xdev->inputs[UL_MENU].value.boolean = menu;

	// XR_EXT_hand_interaction: the tracker's strengths as-is. `ready_ext`
	// is "the hand is observed", which is all LeapC states about it.
	xdev->inputs[UL_PINCH_VALUE].value.vec1.x = pinch;
	xdev->inputs[UL_PINCH_READY].value.boolean = true;
	xdev->inputs[UL_GRASP_VALUE].value.vec1.x = grasp;
	xdev->inputs[UL_GRASP_READY].value.boolean = true;

	return XRT_SUCCESS;
}

static xrt_result_t
ul_device_get_tracked_pose(struct xrt_device *xdev,
                           enum xrt_input_name name,
                           int64_t at_timestamp_ns,
                           struct xrt_space_relation *out_relation)
{
	struct ul_device *dev = ul_device(xdev);

	ul_mark_activity(dev->hub); // #941

	switch (name) {
	case XRT_INPUT_SIMPLE_GRIP_POSE:
	case XRT_INPUT_SIMPLE_AIM_POSE: break;
	default:
		// Plain message, not U_LOG_XDEV_UNSUPPORTED_INPUT — see the
		// matching comment in sim_input_device.c (plug-in link vs the
		// aux export surface).
		U_LOG_E("ultraleap: unsupported input name: 0x%08x", name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	struct xrt_space_relation rel = {};
	enum m_relation_history_result res = m_relation_history_get(dev->history, at_timestamp_ns, &rel);
	if (res == M_RELATION_HISTORY_RESULT_INVALID) {
		out_relation->pose = XRT_POSE_IDENTITY;
		out_relation->relation_flags = (enum xrt_space_relation_flags)0;
		return XRT_SUCCESS;
	}

	*out_relation = rel;
	return XRT_SUCCESS;
}

static xrt_result_t
ul_device_get_hand_tracking(struct xrt_device *xdev,
                            enum xrt_input_name name,
                            int64_t at_timestamp_ns,
                            struct xrt_hand_joint_set *out_value,
                            int64_t *out_timestamp_ns)
{
	struct ul_device *dev = ul_device(xdev);

	ul_mark_activity(dev->hub); // #941

	enum xrt_input_name expected =
	    dev->hand == 0 ? XRT_INPUT_HT_UNOBSTRUCTED_LEFT : XRT_INPUT_HT_UNOBSTRUCTED_RIGHT;
	if (name != expected) {
		U_LOG_E("ultraleap: unsupported hand-tracking input: 0x%08x", name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	os_mutex_lock(&dev->hub->mutex);
	*out_value = dev->joint_set;
	bool tracked = dev->tracked;
	os_mutex_unlock(&dev->hub->mutex);

	// The joints are hand-frame relations to the palm of the latest Leap
	// frame (ul_process_hand), and the set's hand_pose is that palm. The
	// root rides the same palm history as the grip instead, sampled at the
	// requested time (interpolated or predicted with the palm velocity), so
	// the hand moves as one rigid body without the palm being applied twice.
	// History and joint set are written together under the hub lock per frame,
	// so the history's latest sample is the joint set's palm. No history yet:
	// keep the frame palm (zero flags before the first frame -> inactive).
	struct xrt_space_relation rel = {};
	if (m_relation_history_get(dev->history, at_timestamp_ns, &rel) != M_RELATION_HISTORY_RESULT_INVALID) {
		out_value->hand_pose = rel;
	}
	out_value->is_active = tracked;
	*out_timestamp_ns = at_timestamp_ns;

	return XRT_SUCCESS;
}

static xrt_result_t
ul_device_set_output(struct xrt_device *xdev, enum xrt_output_name name, const struct xrt_output_value *value)
{
	// Hands have no haptics — accept and drop, so apps can bind the
	// haptic action unconditionally.
	(void)xdev;
	(void)name;
	(void)value;
	return XRT_SUCCESS;
}


/*
 *
 * khr/simple_controller (+ hand-tracking) data arrays.
 *
 */

// Order = the UL_* indices above.
static enum xrt_input_name ul_inputs_left[] = {
    XRT_INPUT_SIMPLE_SELECT_CLICK, XRT_INPUT_SIMPLE_MENU_CLICK,    XRT_INPUT_SIMPLE_GRIP_POSE,
    XRT_INPUT_SIMPLE_AIM_POSE,     XRT_INPUT_HT_UNOBSTRUCTED_LEFT, XRT_INPUT_HAND_PINCH_VALUE,
    XRT_INPUT_HAND_PINCH_READY,    XRT_INPUT_HAND_GRASP_VALUE,     XRT_INPUT_HAND_GRASP_READY,
};

static enum xrt_input_name ul_inputs_right[] = {
    XRT_INPUT_SIMPLE_SELECT_CLICK, XRT_INPUT_SIMPLE_MENU_CLICK,     XRT_INPUT_SIMPLE_GRIP_POSE,
    XRT_INPUT_SIMPLE_AIM_POSE,     XRT_INPUT_HT_UNOBSTRUCTED_RIGHT, XRT_INPUT_HAND_PINCH_VALUE,
    XRT_INPUT_HAND_PINCH_READY,    XRT_INPUT_HAND_GRASP_VALUE,      XRT_INPUT_HAND_GRASP_READY,
};

/*
 * Alternate profile: /interaction_profiles/ext/hand_interaction_ext
 * (XR_EXT_hand_interaction). The device stays a khr/simple_controller by name
 * (the arbiter's profile-stability rule and every existing app depend on it);
 * this remap is what an app gets when it suggests hand_interaction_ext and NOT
 * khr/simple_controller — the primary name wins when both are suggested
 * (oxr_find_profile_for_device). pinch_ext/pose, poke_ext/pose and
 * aim_activate_ext are not served.
 */
static struct xrt_binding_input_pair ul_hand_interaction_inputs[] = {
    {XRT_INPUT_HAND_GRIP_POSE, XRT_INPUT_SIMPLE_GRIP_POSE},   {XRT_INPUT_HAND_AIM_POSE, XRT_INPUT_SIMPLE_AIM_POSE},
    {XRT_INPUT_HAND_PINCH_VALUE, XRT_INPUT_HAND_PINCH_VALUE}, {XRT_INPUT_HAND_PINCH_READY, XRT_INPUT_HAND_PINCH_READY},
    {XRT_INPUT_HAND_GRASP_VALUE, XRT_INPUT_HAND_GRASP_VALUE}, {XRT_INPUT_HAND_GRASP_READY, XRT_INPUT_HAND_GRASP_READY},
};

static struct xrt_binding_profile ul_binding_profiles[] = {
    {
        XRT_DEVICE_EXT_HAND_INTERACTION,
        ul_hand_interaction_inputs,
        ARRAY_SIZE(ul_hand_interaction_inputs),
        NULL,
        0,
    },
};

static enum xrt_output_name ul_outputs_array[] = {
    XRT_OUTPUT_NAME_SIMPLE_VIBRATION,
};

static struct ul_device *
ul_create_device(struct ul_hub *hub, int hand)
{
	const enum u_device_alloc_flags flags = U_DEVICE_ALLOC_TRACKING_NONE;
	bool is_left = hand == 0;
	const enum xrt_input_name *inputs = is_left ? ul_inputs_left : ul_inputs_right;
	const uint32_t input_count = is_left ? ARRAY_SIZE(ul_inputs_left) : ARRAY_SIZE(ul_inputs_right);
	const uint32_t output_count = ARRAY_SIZE(ul_outputs_array);

	struct ul_device *dev = U_DEVICE_ALLOCATE(struct ul_device, flags, input_count, output_count);
	dev->base.update_inputs = ul_device_update_inputs;
	dev->base.get_tracked_pose = ul_device_get_tracked_pose;
	dev->base.get_hand_tracking = ul_device_get_hand_tracking;
	dev->base.get_view_poses = u_device_ni_get_view_poses;
	dev->base.set_output = ul_device_set_output;
	dev->base.destroy = ul_device_destroy;
	dev->base.supported.orientation_tracking = true;
	dev->base.supported.position_tracking = true;
	dev->base.supported.hand_tracking = true;
	dev->base.name = XRT_DEVICE_SIMPLE_CONTROLLER;
	dev->base.binding_profiles = ul_binding_profiles;
	dev->base.binding_profile_count = ARRAY_SIZE(ul_binding_profiles);
	dev->base.device_type = is_left ? XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER : XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER;

	// 6DOF — origin type must not stay TRACKING_TYPE_NONE, or the
	// legacy builder injects arm-model offsets into every pose (see the
	// matching comment in sim_input_device.c).
	//
	// RIG_LOCAL (§4b.4): display-plane relative. The builder anchors the
	// origin at the initial rig and the overseer composes the rig delta, so
	// `world = rig(t) ∘ L` — the hands sit in front of the panel in every
	// reference space with no stage height to guess (the old stage mount
	// offset {0, 1.45, -0.10} was an HMD/standing-VR assumption).
	dev->base.tracking_origin->type = XRT_TRACKING_TYPE_RIG_LOCAL;
	snprintf(dev->base.tracking_origin->name, XRT_TRACKING_NAME_LEN, "%s", "Ultraleap Rig-Local Volume");

	snprintf(dev->base.str, sizeof(dev->base.str), "Ultraleap %s Hand (controller emulation)",
	         is_left ? "Left" : "Right");
	snprintf(dev->base.serial, sizeof(dev->base.serial), "ULTRALEAP-%s", is_left ? "L" : "R");

	for (uint32_t i = 0; i < input_count; i++) {
		dev->base.inputs[i].active = false; // inactive until a hand appears
		dev->base.inputs[i].name = inputs[i];
	}
	for (uint32_t i = 0; i < output_count; i++) {
		dev->base.outputs[i].name = ul_outputs_array[i];
	}

	dev->hub = hub;
	dev->hand = hand;
	m_relation_history_create(&dev->history);

	return dev;
}


/*
 *
 * 'Exported' functions.
 *
 */

extern "C" xrt_result_t
ul_create_devices(const struct ul_map_config *map_cfg,
                  float display_height_m,
                  struct xrt_device **out_left,
                  struct xrt_device **out_right)
{
	// Held across the whole create, including the settle wait below: a
	// second thread asking for devices at the same moment must reuse the
	// hub this one is bringing up, not race a second LeapC connection
	// into existence (#1545).
	std::lock_guard<std::mutex> guard(ul_hub_lock());

	const bool reused = g_ul_hub != NULL;
	if (!reused) {
		xrt_result_t xret = XRT_SUCCESS;
		g_ul_hub = ul_hub_create(map_cfg, display_height_m, &xret);
		if (g_ul_hub == NULL) {
			return xret;
		}
	}
	struct ul_hub *hub = g_ul_hub;

	if (reused) {
		// Settings and display geometry are per system: a reused hub takes
		// this instance's (the last instance created wins while several
		// share the process — they share one Leap, too).
		os_mutex_lock(&hub->mutex);
		hub->map_cfg = *map_cfg;
		hub->map_physical = map_cfg->mode == UL_MAPPING_PHYSICAL;
		hub->display_height_m = display_height_m;
		ul_hub_resolve_map(hub);
		os_mutex_unlock(&hub->mutex);
	}
	{
		struct ul_map m;
		ul_map_resolve(map_cfg, display_height_m, &m);
		if (map_cfg->mode == UL_MAPPING_PHYSICAL) {
			U_LOG_W(
			    "ultraleap: mapping = physical, Leap origin at (%.3f, %.3f, %.3f) m from the display "
			    "centre "
			    "(display-plane frame, 1:1).",
			    (double)m.offset_m.x, (double)m.offset_m.y, (double)m.offset_m.z);
		} else {
			U_LOG_W(
			    "ultraleap: mapping = relative, display height %.3f m%s: anchor (%.2f, %.2f, %.2f) H = "
			    "(%.3f, %.3f, %.3f) m, gain %.2f H/m = %.3f m/m (display-plane frame).",
			    (double)(display_height_m > 0.0f ? display_height_m : UL_MAP_FALLBACK_DISPLAY_HEIGHT_M),
			    display_height_m > 0.0f ? "" : " (FALLBACK - no display geometry from the runtime)",
			    (double)map_cfg->anchor_h.x, (double)map_cfg->anchor_h.y, (double)map_cfg->anchor_h.z,
			    (double)m.offset_m.x, (double)m.offset_m.y, (double)m.offset_m.z,
			    (double)map_cfg->gain_h_per_m, (double)m.scale);
		}
	}

	struct ul_device *left = ul_create_device(hub, 0);
	struct ul_device *right = ul_create_device(hub, 1);
	if (left == NULL || right == NULL) {
		if (left != NULL) {
			m_relation_history_destroy(&left->history);
			u_device_free(&left->base);
		}
		if (right != NULL) {
			m_relation_history_destroy(&right->history);
			u_device_free(&right->base);
		}
		// The hub stays — it is the process's, not this instance's.
		return XRT_ERROR_ALLOCATION;
	}

	os_mutex_lock(&hub->mutex);
	int placed = 0;
	struct ul_device *pair[2] = {left, right};
	for (int s = 0; s < UL_MAX_DEVICES && placed < 2; s++) {
		if (hub->devices[s] == NULL) {
			hub->devices[s] = pair[placed++];
		}
	}
	hub->device_refcount += 2;
	// A revived hub must not be torn down by the #941 watchdog before its
	// new devices are ever polled, and this mark is also what makes the
	// poll thread reopen a connection it closed while no instance existed.
	hub->last_activity_ns = (int64_t)os_monotonic_get_ns();
	os_mutex_unlock(&hub->mutex);

	if (placed < 2) {
		// More concurrent instances than slots: the devices are valid
		// OpenXR devices, they just never receive tracking.
		U_LOG_W(
		    "ultraleap: only %d of this instance's 2 devices got a slot (%d live max) — the rest never track.",
		    placed, UL_MAX_DEVICES);
	}

	// Give the connection a bounded chance to say whether a device is
	// attached, so the runtime's FIRST role arbitration (which happens
	// immediately after this returns) usually gets a real answer instead
	// of UNKNOWN. Not required for correctness — presence is re-read
	// every ~250 ms — it just avoids a qwerty→Leap flip, and the
	// XrEventDataInteractionProfileChanged it implies, moments into the
	// first session.
	int settle_ms = UL_SETTLE_DEFAULT_MS;
	const char *settle_env = getenv("DXR_ULTRALEAP_SETTLE_MS");
	if (settle_env != NULL) {
		int v = atoi(settle_env);
		if (v >= 0 && v <= 5000) {
			settle_ms = v;
		}
	}
	for (int waited = 0; waited < settle_ms; waited += 20) {
		if (g_ul_presence != (int)XRT_INPUT_PROVIDER_PRESENCE_UNKNOWN) {
			break;
		}
		os_nanosleep(20 * 1000 * 1000);
	}
	U_LOG_W("ultraleap: devices created (%s hub); presence after settle = %s.", reused ? "reused" : "new",
	        g_ul_presence == (int)XRT_INPUT_PROVIDER_PRESENCE_PRESENT  ? "PRESENT"
	        : g_ul_presence == (int)XRT_INPUT_PROVIDER_PRESENCE_ABSENT ? "ABSENT"
	                                                                   : "UNKNOWN (still settling)");

	*out_left = &left->base;
	*out_right = &right->base;
	return XRT_SUCCESS;
}

extern "C" void
ul_shutdown(void)
{
	std::lock_guard<std::mutex> guard(ul_hub_lock());

	struct ul_hub *hub = g_ul_hub;
	if (hub == NULL) {
		return;
	}

	os_mutex_lock(&hub->mutex);
	int live = hub->device_refcount;
	os_mutex_unlock(&hub->mutex);
	if (live > 0) {
		// The devices belong to a system that has not been torn down;
		// destroying the hub under them would strand their poll-thread
		// feed and free memory they still point at.
		U_LOG_W("ultraleap: shutdown requested with %d device(s) still live — hub kept.", live);
		return;
	}

	g_ul_hub = NULL;
	ul_hub_destroy(hub);
	U_LOG_W("ultraleap: hub shut down (provider destroy).");
}

extern "C" enum xrt_input_provider_presence
ul_get_presence(void)
{
	return (enum xrt_input_provider_presence)g_ul_presence;
}
