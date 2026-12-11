// Copyright 2020-2023, Collabora, Ltd.
// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  net_input hub — loopback-TCP-fed motion controllers or rig.
 *
 * Socket plumbing derived from Monado's removed `remote` driver
 * (`r_hub.c`, restored from the pre-strip history for #823); the device
 * model is new: two `khr/simple_controller` motion controllers whose
 * poses arrive from an external feeder process over the versioned wire
 * protocol in `net_input_proto.h` and land in `m_relation_history`, so
 * `get_tracked_pose(at_time_ns)` interpolates/predicts at the requested
 * timestamp instead of returning "latest sample". Haptic output events
 * are written back to the feeder on the same socket.
 *
 * With the provider's `NAVIGATION` setting on, the hub instead creates ONE
 * `XRT_DEVICE_TYPE_NAVIGATION` device (the rig role, discovery spec §4b)
 * fed by NAV messages from an external pose source: N(t) goes through the
 * same `m_relation_history` + prediction path, and a change of the NAV
 * message's `recenter_counter` becomes the §4b.3 durable
 * NAVIGATION_RECENTER level, published under the same mutex as the pose of
 * the same message (one latched publication). Presence stays "a feeder is
 * connected"; a NAV stream that stops for @ref NET_INPUT_NAV_TIMEOUT_NS, or
 * a NAV message with a valid bit cleared, only clears the pose's VALID bits
 * so the rig holds (§4b.2 — validity is not presence).
 *
 * Threading: one hub thread (accept → handshake → read loop, guarded
 * throughout by 500 ms select()/poll() timeouts so `os_thread_helper` can stop
 * it). Button/battery state is mutex-copied into the devices'
 * `update_inputs`; `m_relation_history` is internally thread-safe.
 * Haptic sends take the same mutex (socket writes are small and rare) —
 * the mutex is what keeps client_fd valid, since the hub thread closes the
 * socket after run_connection returns. Every send is therefore
 * non-blocking and signal-free (#2606): a feeder that stops reading must
 * never park an app thread inside the mutex. A would-block haptic is
 * dropped and counted; a short write shuts the socket down so the feeder
 * reconnects with a clean stream.
 *
 * Clock mapping: a non-zero feeder timestamp is translated into the
 * provider's monotonic domain with a latency-floor offset estimate
 * (running minimum of receipt-minus-feeder deltas, with a slow decay to
 * track clock drift); a zero timestamp is stamped on receipt.
 *
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author David Fattal
 * @ingroup drv_net_input
 */

#include "xrt/xrt_config_os.h"

#if defined(XRT_OS_WINDOWS)
// winsock2.h must precede windows.h (which other headers pull in).
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET net_input_socket_t;
#define NET_INPUT_INVALID_SOCKET INVALID_SOCKET
#else
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include <errno.h>
#include <poll.h>
typedef int net_input_socket_t;
#define NET_INPUT_INVALID_SOCKET (-1)
#endif

#include "xrt/xrt_device.h"
#include "xrt/xrt_input_plugin.h"

#include "os/os_time.h"
#include "os/os_threading.h"

#include "math/m_relation_history.h"

#include "util/u_grip_surface.h"
#include "util/u_var.h"
#include "util/u_misc.h"
#include "util/u_device.h"
#include "util/u_logging.h"

#include "net_input_proto.h"
#include "net_input_interface.h"

#include <math.h>
#include <stdio.h>
#include <string.h>


/*
 *
 * Structs and defines.
 *
 */

/*!
 * How far past the newest sample get_tracked_pose() will extrapolate with
 * the last velocity (mirrors GAMEPAD_EXTRAPOLATE_MAX_NS): a stalled feeder
 * must not fling the controller along its last velocity.
 */
#define NET_INPUT_EXTRAPOLATE_MAX_NS (50LL * 1000 * 1000)

/*!
 * A newest sample older than this (against the provider's monotonic clock)
 * is reported VALID but no longer TRACKED: the feeder still claims the hand
 * is active but has stopped sending poses.
 */
#define NET_INPUT_STALE_NS (250LL * 1000 * 1000)

/*!
 * No NAV message for this long (against the provider's monotonic clock, from
 * the receipt of the newest one) and the navigation pose reports INVALID: the
 * rig holds where it is. Presence is NOT affected — the feeder is still
 * connected, and flipping presence would hand the rig to the fly camera and
 * back (a visible jump, §4b.2). Generous next to any real pose stream
 * (>= 30 Hz) so a scheduling hiccup never drops validity.
 */
#define NET_INPUT_NAV_TIMEOUT_NS (500LL * 1000 * 1000)

//! Quaternions shorter than this cannot be normalised; the sample is dropped.
#define NET_INPUT_MIN_QUAT_LEN 1e-6f

// Indices into base.inputs, matching net_input_inputs_array below.
#define NET_INPUT_SELECT 0
#define NET_INPUT_MENU 1
#define NET_INPUT_GRIP 2
#define NET_INPUT_AIM 3
//! #1633: `grip_surface` / `palm_ext`, derived from NET_INPUT_GRIP.
#define NET_INPUT_PALM 4

// Indices into the navigation device's base.inputs (net_input_nav_inputs_array).
#define NET_INPUT_NAV_POSE 0
#define NET_INPUT_NAV_RECENTER 1

struct net_input_hub;

struct net_input_device
{
	struct xrt_device base;

	struct net_input_hub *hub;

	//! NET_INPUT_HAND_LEFT / NET_INPUT_HAND_RIGHT.
	uint8_t hand;

	//! Pose buffer, fed by the hub thread. Internally thread-safe; pushes
	//! and clears happen under hub->mutex (its own mutex is a leaf) so they
	//! cannot race device destroy.
	struct m_relation_history *history;

	//! Guarded by hub->mutex.
	bool active;
	bool btn_select;
	bool btn_menu;
	uint8_t battery_pct;
};

/*!
 * The rig (navigation) device: N(t) from NAV messages. Everything but the
 * history is guarded by hub->mutex; the history follows the controllers'
 * rule (pushes and clears under hub->mutex, reads lock-free).
 */
struct net_input_nav_device
{
	struct xrt_device base;

	struct net_input_hub *hub;

	struct m_relation_history *history;

	//! A NAV message has been accepted on the current connection.
	bool have_msg;
	//! Provider-clock receipt time of the newest accepted NAV message.
	int64_t last_recv_ns;
	//! VALID bits the newest accepted NAV message declared
	//! (XRT_SPACE_RELATION_{POSITION,ORIENTATION}_VALID_BIT).
	enum xrt_space_relation_flags valid_flags;

	//! recenter_counter baseline of the current connection.
	bool have_counter;
	uint32_t last_counter;

	//! The durable NAVIGATION_RECENTER level: time of the most recent
	//! recenter (provider clock), 0 = never. Never cleared, strictly
	//! increasing.
	int64_t recenter_ns;
	uint64_t recenter_count;
};

struct net_input_hub
{
	struct os_thread_helper oth;

	//! Guards device button/battery state, the client socket, and the
	//! connected flag.
	struct os_mutex mutex;

	net_input_socket_t accept_fd;
	net_input_socket_t client_fd;
	bool connected;

	uint16_t port;

	//! Latency-floor clock-offset estimate (provider_ns - feeder_ns).
	int64_t clock_offset_ns;
	bool have_clock_offset;

	//! State messages rejected for non-finite floats or a degenerate
	//! quaternion (u_var diagnostic).
	uint64_t state_reject_count;

	//! Diagnostics (u_var).
	uint64_t state_msg_count;
	uint64_t haptic_msg_count;
	//! Haptics not delivered because the feeder's receive window was full.
	uint64_t haptic_drop_count;
	//! NAV messages received / rejected (non-finite floats, degenerate
	//! quaternion), whether or not a navigation device exists.
	uint64_t nav_msg_count;
	uint64_t nav_reject_count;

	struct net_input_device *devices[2];

	//! The navigation device (NAVIGATION = 1), else NULL.
	struct net_input_nav_device *nav;

	//! Live device count; the last xrt_device::destroy tears the hub down.
	int device_refcount;
};


/*
 *
 * Platform socket wrappers (from Monado's r_hub.c).
 *
 */

#if defined(XRT_OS_WINDOWS)

static inline void
socket_close(net_input_socket_t id)
{
	closesocket(id);
}

static inline ssize_t
socket_read(net_input_socket_t id, void *ptr, size_t size)
{
	return recv(id, (char *)ptr, (int)size, 0);
}

//! Non-blocking send: the accepted socket is in FIONBIO mode
//! (socket_configure_client); Winsock never raises SIGPIPE.
static inline ssize_t
socket_send_nb(net_input_socket_t id, const void *ptr, size_t size)
{
	return send(id, (const char *)ptr, (int)size, 0);
}

static inline bool
socket_last_error_would_block(void)
{
	int err = WSAGetLastError();
	return err == WSAEWOULDBLOCK || err == WSAEINTR;
}

static inline void
socket_shutdown_both(net_input_socket_t id)
{
	shutdown(id, SD_BOTH);
}

//! Put the accepted socket in non-blocking mode; reads stay select-gated.
static inline void
socket_configure_client(net_input_socket_t id)
{
	u_long mode = 1;
	if (ioctlsocket(id, FIONBIO, &mode) != 0) {
		U_LOG_W("net_input: ioctlsocket(FIONBIO) failed (%d).", WSAGetLastError());
	}
}

#else

#if defined(MSG_NOSIGNAL)
#define NET_INPUT_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
// macOS: no MSG_NOSIGNAL; SO_NOSIGPIPE is set on the accepted socket.
#define NET_INPUT_SEND_FLAGS (MSG_DONTWAIT)
#endif

static inline void
socket_close(net_input_socket_t id)
{
	close(id);
}

static inline ssize_t
socket_read(net_input_socket_t id, void *ptr, size_t size)
{
	return read(id, ptr, size);
}

//! Non-blocking, signal-free send (a dead feeder must not SIGPIPE the host).
static inline ssize_t
socket_send_nb(net_input_socket_t id, const void *ptr, size_t size)
{
	return send(id, ptr, size, NET_INPUT_SEND_FLAGS);
}

static inline bool
socket_last_error_would_block(void)
{
	return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static inline void
socket_shutdown_both(net_input_socket_t id)
{
	shutdown(id, SHUT_RDWR);
}

static inline void
socket_configure_client(net_input_socket_t id)
{
#if defined(SO_NOSIGPIPE)
	int on = 1;
	if (setsockopt(id, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) != 0) {
		U_LOG_W("net_input: setsockopt(SO_NOSIGPIPE) failed (%d).", errno);
	}
#else
	(void)id;
#endif
}

#endif


/*
 *
 * Hub thread.
 *
 */

/*!
 * Wait (≤500 ms slices) until @p sock is readable or the thread is asked
 * to stop. Returns true when readable.
 */
static bool
wait_readable_and_running(struct net_input_hub *hub, net_input_socket_t sock)
{
	if (sock == NET_INPUT_INVALID_SOCKET) {
		return false;
	}

	int ret = 0;
	while (os_thread_helper_is_running(&hub->oth) && ret == 0) {
#if defined(XRT_OS_WINDOWS)
		// Winsock fd_set is a socket array, not a bitmap: no FD_SETSIZE
		// bound on the socket value.
		struct timeval timeout = {.tv_sec = 0, .tv_usec = 500 * 1000};
		fd_set set;
		FD_ZERO(&set);
		FD_SET(sock, &set);
		ret = select((int)sock + 1, &set, NULL, NULL, &timeout);
#else
		// poll(), not select(): FD_SET on a descriptor >= FD_SETSIZE is
		// undefined behaviour, and a host process can easily own that many.
		struct pollfd pfd = {.fd = sock, .events = POLLIN, .revents = 0};
		ret = poll(&pfd, 1, 500);
		if (ret < 0 && errno == EINTR) {
			ret = 0;
		}
#endif
	}
	return ret > 0;
}

//! Blocking full-size read with stop-awareness; false on disconnect/stop.
static bool
read_exact(struct net_input_hub *hub, net_input_socket_t sock, void *out, size_t size)
{
	size_t current = 0;
	while (current < size) {
		if (!wait_readable_and_running(hub, sock)) {
			return false;
		}
		ssize_t ret = socket_read(sock, (uint8_t *)out + current, size - current);
		if (ret < 0 && socket_last_error_would_block()) {
			continue; // spurious wakeup on a non-blocking socket: wait again
		}
		if (ret <= 0) {
			return false;
		}
		current += (size_t)ret;
	}
	return true;
}

static bool
setup_accept_fd(struct net_input_hub *hub)
{
#if defined(XRT_OS_WINDOWS)
	WSADATA wsa_data;
	if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
		U_LOG_E("net_input: WSAStartup failed (%d).", WSAGetLastError());
		return false;
	}
#endif

	net_input_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd == NET_INPUT_INVALID_SOCKET) {
		U_LOG_E("net_input: socket() failed.");
		return false;
	}

	int flag = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&flag, sizeof(flag));

	// Loopback ONLY — the feed is a local-process seam, never a
	// network service (discovery spec §5).
	struct sockaddr_in addr = {0};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(hub->port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		U_LOG_E("net_input: bind(127.0.0.1:%u) failed — port in use?", hub->port);
		socket_close(fd);
		return false;
	}
	if (listen(fd, 1) != 0) {
		U_LOG_E("net_input: listen failed.");
		socket_close(fd);
		return false;
	}

	hub->accept_fd = fd;
	return true;
}

//! Map a feeder timestamp into the provider clock; see file docstring.
static int64_t
map_feeder_timestamp(struct net_input_hub *hub, int64_t feeder_ns, int64_t recv_ns)
{
	if (feeder_ns == 0) {
		return recv_ns;
	}

	int64_t inst = recv_ns - feeder_ns;
	if (!hub->have_clock_offset || inst < hub->clock_offset_ns) {
		hub->clock_offset_ns = inst; // latency floor
		hub->have_clock_offset = true;
	} else {
		// Slow decay toward the instantaneous estimate so genuine
		// clock drift doesn't pin us to a stale minimum.
		hub->clock_offset_ns += (inst - hub->clock_offset_ns) / 1024;
	}
	return feeder_ns + hub->clock_offset_ns;
}

static bool
floats_finite(const float *v, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (!isfinite(v[i])) {
			return false;
		}
	}
	return true;
}

static bool
state_msg_floats_finite(const struct net_input_state_msg *msg)
{
	return floats_finite(msg->position, ARRAY_SIZE(msg->position)) &&
	       floats_finite(msg->orientation, ARRAY_SIZE(msg->orientation)) &&
	       floats_finite(msg->linear_velocity, ARRAY_SIZE(msg->linear_velocity)) &&
	       floats_finite(msg->angular_velocity, ARRAY_SIZE(msg->angular_velocity));
}

static void
handle_state_msg(struct net_input_hub *hub, const struct net_input_state_msg *msg, int64_t recv_ns)
{
	if (msg->hand > NET_INPUT_HAND_RIGHT) {
		return;
	}

	// Validate before touching any state: a feeder bug must not put NaN
	// into the pose history (it would poison interpolation for every
	// later query) or an unnormalised quaternion into the app's poses.
	struct xrt_quat q = {msg->orientation[0], msg->orientation[1], msg->orientation[2], msg->orientation[3]};
	bool valid = state_msg_floats_finite(msg);
	if (valid && msg->active != 0) {
		float len = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
		if (!(len >= NET_INPUT_MIN_QUAT_LEN)) {
			valid = false;
		} else {
			q.x /= len;
			q.y /= len;
			q.z /= len;
			q.w /= len;
		}
	}

	// Lookup, state writes and the history push all under the mutex:
	// net_input_device_destroy() clears hub->devices[hand] under the same
	// mutex before it frees the device and its history, so a device seen
	// here stays alive until we unlock.
	os_mutex_lock(&hub->mutex);
	struct net_input_device *dev = hub->devices[msg->hand];
	if (dev == NULL) {
		os_mutex_unlock(&hub->mutex);
		return;
	}
	if (!valid) {
		hub->state_reject_count++;
		os_mutex_unlock(&hub->mutex);
		return;
	}

	dev->active = msg->active != 0;
	dev->btn_select = (msg->buttons & NET_INPUT_BUTTON_SELECT_BIT) != 0;
	dev->btn_menu = (msg->buttons & NET_INPUT_BUTTON_MENU_BIT) != 0;
	dev->battery_pct = msg->battery_pct;
	hub->state_msg_count++;
	int64_t ts = map_feeder_timestamp(hub, msg->timestamp_ns, recv_ns);

	if (msg->active == 0) {
		// Inactive: drop the old track so reactivation never interpolates
		// from (or extrapolates past) a stale pose.
		m_relation_history_clear(dev->history);
		os_mutex_unlock(&hub->mutex);
		return;
	}

	struct xrt_space_relation rel = {0};
	rel.pose.position.x = msg->position[0];
	rel.pose.position.y = msg->position[1];
	rel.pose.position.z = msg->position[2];
	rel.pose.orientation = q;
	rel.linear_velocity.x = msg->linear_velocity[0];
	rel.linear_velocity.y = msg->linear_velocity[1];
	rel.linear_velocity.z = msg->linear_velocity[2];
	rel.angular_velocity.x = msg->angular_velocity[0];
	rel.angular_velocity.y = msg->angular_velocity[1];
	rel.angular_velocity.z = msg->angular_velocity[2];
	rel.relation_flags = (enum xrt_space_relation_flags)(
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	    XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT | XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);

	m_relation_history_push(dev->history, &rel, ts);
	os_mutex_unlock(&hub->mutex);
}

static bool
nav_msg_floats_finite(const struct net_input_nav_msg *msg)
{
	return floats_finite(msg->position, ARRAY_SIZE(msg->position)) &&
	       floats_finite(msg->orientation, ARRAY_SIZE(msg->orientation)) &&
	       floats_finite(msg->linear_velocity, ARRAY_SIZE(msg->linear_velocity)) &&
	       floats_finite(msg->angular_velocity, ARRAY_SIZE(msg->angular_velocity));
}

/*!
 * One NAV message: the pose, its validity and the recenter counter are
 * published together, under hub->mutex — the "one latched publication" of
 * discovery spec §4b.3. Without a navigation device (NAVIGATION = 0) the
 * message is counted and ignored, never an error: a feeder may always send
 * it.
 */
static void
handle_nav_msg(struct net_input_hub *hub, const struct net_input_nav_msg *msg, int64_t recv_ns)
{
	const bool pos_valid = (msg->valid & NET_INPUT_NAV_POSITION_VALID_BIT) != 0;
	const bool ori_valid = (msg->valid & NET_INPUT_NAV_ORIENTATION_VALID_BIT) != 0;

	// Same validation as STATE: never let NaN or an unnormalised quaternion
	// into the history. A message that declares the pose invalid carries no
	// pose to check — it only says "hold".
	struct xrt_quat q = {msg->orientation[0], msg->orientation[1], msg->orientation[2], msg->orientation[3]};
	bool ok = true;
	if (pos_valid && ori_valid) {
		ok = nav_msg_floats_finite(msg);
		float len = ok ? sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w) : 0.0f;
		if (!(len >= NET_INPUT_MIN_QUAT_LEN)) {
			ok = false;
		} else {
			q.x /= len;
			q.y /= len;
			q.z /= len;
			q.w /= len;
		}
	}

	bool recentered = false;
	uint64_t recenter_count = 0;

	os_mutex_lock(&hub->mutex);
	hub->nav_msg_count++;
	struct net_input_nav_device *nd = hub->nav;
	if (nd == NULL) {
		os_mutex_unlock(&hub->mutex);
		return;
	}
	if (!ok) {
		hub->nav_reject_count++;
		os_mutex_unlock(&hub->mutex);
		return;
	}

	int64_t ts = map_feeder_timestamp(hub, msg->timestamp_ns, recv_ns);

	nd->have_msg = true;
	nd->last_recv_ns = recv_ns;
	nd->valid_flags = (enum xrt_space_relation_flags)((pos_valid ? XRT_SPACE_RELATION_POSITION_VALID_BIT : 0) |
	                                                  (ori_valid ? XRT_SPACE_RELATION_ORIENTATION_VALID_BIT : 0));

	// Recenter: any change of the counter since the previous NAV message of
	// this connection. The level's timestamp is this message's sample time,
	// kept strictly increasing so the composer (which consumes
	// "timestamp > last consumed") can never miss one. The history is
	// cleared so no query interpolates across the reset; the post-reset
	// pose of THIS message is pushed below, inside the same lock.
	if (nd->have_counter && msg->recenter_counter != nd->last_counter) {
		int64_t r = ts > nd->recenter_ns ? ts : nd->recenter_ns + 1;
		nd->recenter_ns = r;
		nd->recenter_count++;
		recenter_count = nd->recenter_count;
		m_relation_history_clear(nd->history);
		recentered = true;
	}
	nd->have_counter = true;
	nd->last_counter = msg->recenter_counter;

	if (pos_valid && ori_valid) {
		struct xrt_space_relation rel = {0};
		rel.pose.position.x = msg->position[0];
		rel.pose.position.y = msg->position[1];
		rel.pose.position.z = msg->position[2];
		rel.pose.orientation = q;
		rel.linear_velocity.x = msg->linear_velocity[0];
		rel.linear_velocity.y = msg->linear_velocity[1];
		rel.linear_velocity.z = msg->linear_velocity[2];
		rel.angular_velocity.x = msg->angular_velocity[0];
		rel.angular_velocity.y = msg->angular_velocity[1];
		rel.angular_velocity.z = msg->angular_velocity[2];
		rel.relation_flags = (enum xrt_space_relation_flags)(
		    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT |
		    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
		    XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT | XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);
		m_relation_history_push(nd->history, &rel, ts);
	}
	os_mutex_unlock(&hub->mutex);

	if (recentered) {
		// A user action, not a per-frame event.
		U_LOG_I("net_input: navigation recenter #%llu from the feeder.", (unsigned long long)recenter_count);
	}
}

/*!
 * Process-wide mirror of "is a feeder attached", read by
 * @ref net_input_get_presence without a lock. For net_input the wire peer
 * IS the hardware: with nobody feeding poses there is nothing to drive
 * the hand roles with, so the runtime hands them back to qwerty. Single
 * naturally-aligned word, same rationale as the ultraleap mirror.
 */
static int g_net_input_presence = (int)XRT_INPUT_PROVIDER_PRESENCE_ABSENT;

//! One feeder session: handshake, then the state-message read loop.
static void
run_connection(struct net_input_hub *hub, net_input_socket_t client)
{
	// Handshake: both sides send immediately, then validate the peer's.
	struct net_input_hello ours = {.magic = NET_INPUT_MAGIC, .version = NET_INPUT_PROTO_VERSION};
	if (socket_send_nb(client, &ours, sizeof(ours)) != (ssize_t)sizeof(ours)) {
		U_LOG_W("net_input: hello write failed.");
		return;
	}
	struct net_input_hello theirs = {0};
	if (!read_exact(hub, client, &theirs, sizeof(theirs))) {
		return;
	}
	if (theirs.magic != NET_INPUT_MAGIC || theirs.version != NET_INPUT_PROTO_VERSION) {
		U_LOG_W("net_input: feeder handshake mismatch (magic=0x%08x version=%u) — dropping.", theirs.magic,
		        theirs.version);
		return;
	}

	os_mutex_lock(&hub->mutex);
	hub->client_fd = client;
	hub->connected = true;
	hub->have_clock_offset = false;
	os_mutex_unlock(&hub->mutex);
	g_net_input_presence = (int)XRT_INPUT_PROVIDER_PRESENCE_PRESENT;

	U_LOG_W("net_input: feeder connected (proto v%u).", theirs.version);

	// Read the leading type word first, then the rest of that type's frame:
	// v1 has no length prefix, so the type is what sizes the frame.
	for (;;) {
		uint32_t type = 0;
		if (!read_exact(hub, client, &type, sizeof(type))) {
			break;
		}
		if (type == NET_INPUT_MSG_STATE) {
			struct net_input_state_msg msg;
			msg.type = type;
			if (!read_exact(hub, client, (uint8_t *)&msg + sizeof(type), sizeof(msg) - sizeof(type))) {
				break;
			}
			handle_state_msg(hub, &msg, (int64_t)os_monotonic_get_ns());
		} else if (type == NET_INPUT_MSG_NAV) {
			struct net_input_nav_msg msg;
			msg.type = type;
			if (!read_exact(hub, client, (uint8_t *)&msg + sizeof(type), sizeof(msg) - sizeof(type))) {
				break;
			}
			handle_nav_msg(hub, &msg, (int64_t)os_monotonic_get_ns());
		} else {
			// Unknown type: without a length prefix the rest of the
			// stream cannot be re-framed.
			U_LOG_W("net_input: unexpected message type %u — dropping connection.", type);
			break;
		}
	}

	// Disconnected: mark devices inactive, clear the socket. The navigation
	// device drops its pose (presence goes ABSENT just below, which hands
	// the rig back to the floor) but keeps its durable recenter level.
	os_mutex_lock(&hub->mutex);
	hub->connected = false;
	hub->client_fd = NET_INPUT_INVALID_SOCKET;
	for (int i = 0; i < 2; i++) {
		if (hub->devices[i] != NULL) {
			hub->devices[i]->active = false;
			m_relation_history_clear(hub->devices[i]->history);
		}
	}
	if (hub->nav != NULL) {
		hub->nav->have_msg = false;
		hub->nav->have_counter = false;
		hub->nav->valid_flags = (enum xrt_space_relation_flags)0;
		m_relation_history_clear(hub->nav->history);
	}
	os_mutex_unlock(&hub->mutex);
	g_net_input_presence = (int)XRT_INPUT_PROVIDER_PRESENCE_ABSENT;

	U_LOG_W("net_input: feeder disconnected.");
}

static void *
hub_thread(void *ptr)
{
	struct net_input_hub *hub = (struct net_input_hub *)ptr;

	while (os_thread_helper_is_running(&hub->oth)) {
		if (!wait_readable_and_running(hub, hub->accept_fd)) {
			continue; // stop-flag re-checked by the while
		}

		struct sockaddr_in addr = {0};
		socklen_t addr_len = (socklen_t)sizeof(addr);
		net_input_socket_t client = accept(hub->accept_fd, (struct sockaddr *)&addr, &addr_len);
		if (client == NET_INPUT_INVALID_SOCKET) {
			continue;
		}

		socket_configure_client(client);
		run_connection(hub, client);
		socket_close(client);
	}

	return NULL;
}


/*
 *
 * Hub lifetime.
 *
 */

static void
hub_destroy(struct net_input_hub *hub)
{
	os_thread_helper_stop_and_wait(&hub->oth);

	if (hub->accept_fd != NET_INPUT_INVALID_SOCKET) {
		socket_close(hub->accept_fd);
		hub->accept_fd = NET_INPUT_INVALID_SOCKET;
	}
	if (hub->client_fd != NET_INPUT_INVALID_SOCKET) {
		socket_close(hub->client_fd);
		hub->client_fd = NET_INPUT_INVALID_SOCKET;
	}
#if defined(XRT_OS_WINDOWS)
	WSACleanup();
#endif

	u_var_remove_root(hub);
	os_thread_helper_destroy(&hub->oth);
	os_mutex_destroy(&hub->mutex);
	free(hub);
}


/*
 *
 * Device member functions.
 *
 */

static inline struct net_input_device *
net_input_device(struct xrt_device *xdev)
{
	return (struct net_input_device *)xdev;
}

static void
net_input_device_destroy(struct xrt_device *xdev)
{
	struct net_input_device *dev = net_input_device(xdev);
	struct net_input_hub *hub = dev->hub;

	os_mutex_lock(&hub->mutex);
	hub->devices[dev->hand] = NULL;
	int remaining = --hub->device_refcount;
	os_mutex_unlock(&hub->mutex);

	m_relation_history_destroy(&dev->history);
	u_device_free(&dev->base);

	if (remaining == 0) {
		hub_destroy(hub);
	}
}

static xrt_result_t
net_input_device_update_inputs(struct xrt_device *xdev)
{
	struct net_input_device *dev = net_input_device(xdev);
	int64_t now = (int64_t)os_monotonic_get_ns();

	os_mutex_lock(&dev->hub->mutex);
	bool active = dev->active;
	bool select = dev->btn_select;
	bool menu = dev->btn_menu;
	os_mutex_unlock(&dev->hub->mutex);

	for (uint32_t i = 0; i < xdev->input_count; i++) {
		xdev->inputs[i].active = active;
		xdev->inputs[i].timestamp = now;
	}
	if (!active) {
		for (uint32_t i = 0; i < xdev->input_count; i++) {
			U_ZERO(&xdev->inputs[i].value);
		}
		return XRT_SUCCESS;
	}
	xdev->inputs[NET_INPUT_SELECT].value.boolean = select;
	xdev->inputs[NET_INPUT_MENU].value.boolean = menu;

	return XRT_SUCCESS;
}

static xrt_result_t
net_input_device_get_tracked_pose(struct xrt_device *xdev,
                                  enum xrt_input_name name,
                                  int64_t at_timestamp_ns,
                                  struct xrt_space_relation *out_relation)
{
	struct net_input_device *dev = net_input_device(xdev);

	switch (name) {
	case XRT_INPUT_SIMPLE_GRIP_POSE:
	case XRT_INPUT_SIMPLE_AIM_POSE:
	case XRT_INPUT_GENERIC_PALM_POSE: break;
	default:
		// Plain message, not U_LOG_XDEV_UNSUPPORTED_INPUT — see the
		// matching comment in sim_input_device.c (plug-in link vs the
		// aux export surface).
		U_LOG_E("net_input: unsupported input name: 0x%08x", name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	os_mutex_lock(&dev->hub->mutex);
	bool active = dev->active;
	os_mutex_unlock(&dev->hub->mutex);

	// Inactive hand, or no samples yet (feeder never connected / history
	// cleared): nothing to report.
	int64_t newest_ns = 0;
	struct xrt_space_relation newest = {0};
	if (!active || !m_relation_history_get_latest(dev->history, &newest_ns, &newest)) {
		U_ZERO(out_relation);
		out_relation->pose = (struct xrt_pose)XRT_POSE_IDENTITY;
		out_relation->relation_flags = 0;
		return XRT_SUCCESS;
	}

	// Bounded forward extrapolation (mirrors GAMEPAD_EXTRAPOLATE_MAX_NS).
	int64_t at_ns = at_timestamp_ns;
	if (at_ns - newest_ns > NET_INPUT_EXTRAPOLATE_MAX_NS) {
		at_ns = newest_ns + NET_INPUT_EXTRAPOLATE_MAX_NS;
	}

	struct xrt_space_relation rel = {0};
	enum m_relation_history_result res = m_relation_history_get(dev->history, at_ns, &rel);
	if (res == M_RELATION_HISTORY_RESULT_INVALID) {
		U_ZERO(out_relation);
		out_relation->pose = (struct xrt_pose)XRT_POSE_IDENTITY;
		out_relation->relation_flags = 0;
		return XRT_SUCCESS;
	}

	// The feeder says "active" but has stopped sending: keep the last pose
	// VALID (the controller does not vanish) but stop claiming TRACKED.
	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	if (now_ns - newest_ns > NET_INPUT_STALE_NS) {
		rel.relation_flags =
		    (enum xrt_space_relation_flags)(rel.relation_flags & ~(XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
		                                                           XRT_SPACE_RELATION_POSITION_TRACKED_BIT));
	}

	*out_relation = rel;

	// #1633: the palm pose is the grip pose plus a fixed hand-specific
	// offset — one shared helper, never a per-driver constant.
	if (name == XRT_INPUT_GENERIC_PALM_POSE) {
		u_grip_surface_from_grip(dev->hand == NET_INPUT_HAND_LEFT, out_relation, out_relation);
	}

	return XRT_SUCCESS;
}

static xrt_result_t
net_input_device_set_output(struct xrt_device *xdev, enum xrt_output_name name, const struct xrt_output_value *value)
{
	struct net_input_device *dev = net_input_device(xdev);
	struct net_input_hub *hub = dev->hub;

	if (name != XRT_OUTPUT_NAME_SIMPLE_VIBRATION) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	struct net_input_haptic_msg msg = {0};
	msg.type = NET_INPUT_MSG_HAPTIC;
	msg.hand = dev->hand;
	msg.amplitude = value->vibration.amplitude;
	msg.frequency = value->vibration.frequency;
	msg.duration_ns = value->vibration.duration_ns;

	os_mutex_lock(&hub->mutex);
	// Kept under the mutex (it keeps client_fd valid); the send cannot
	// block, so the critical section stays bounded.
	if (hub->connected && hub->client_fd != NET_INPUT_INVALID_SOCKET) {
		ssize_t ret = socket_send_nb(hub->client_fd, &msg, sizeof(msg));
		if (ret == (ssize_t)sizeof(msg)) {
			hub->haptic_msg_count++;
		} else if (ret < 0 && socket_last_error_would_block()) {
			// Feeder not draining: drop this haptic (counted, no WARN —
			// this can fire once per app haptic call).
			hub->haptic_drop_count++;
		} else {
			// Short write or hard error: the stream is now misframed.
			// Shut it down so the hub thread's read fails, it closes the
			// socket, and the feeder reconnects with a clean stream.
			hub->haptic_drop_count++;
			socket_shutdown_both(hub->client_fd);
		}
	}
	os_mutex_unlock(&hub->mutex);

	return XRT_SUCCESS;
}


/*
 *
 * Navigation device member functions.
 *
 */

static inline struct net_input_nav_device *
net_input_nav_device(struct xrt_device *xdev)
{
	return (struct net_input_nav_device *)xdev;
}

static void
net_input_nav_destroy(struct xrt_device *xdev)
{
	struct net_input_nav_device *nd = net_input_nav_device(xdev);
	struct net_input_hub *hub = nd->hub;

	os_mutex_lock(&hub->mutex);
	hub->nav = NULL;
	int remaining = --hub->device_refcount;
	os_mutex_unlock(&hub->mutex);

	m_relation_history_destroy(&nd->history);
	u_device_free(&nd->base);

	if (remaining == 0) {
		hub_destroy(hub);
	}
}

static xrt_result_t
net_input_nav_update_inputs(struct xrt_device *xdev)
{
	struct net_input_nav_device *nd = net_input_nav_device(xdev);
	int64_t now = (int64_t)os_monotonic_get_ns();

	os_mutex_lock(&nd->hub->mutex);
	bool connected = nd->hub->connected;
	int64_t recenter_ns = nd->recenter_ns;
	os_mutex_unlock(&nd->hub->mutex);

	xdev->inputs[NET_INPUT_NAV_POSE].active = connected;
	xdev->inputs[NET_INPUT_NAV_POSE].timestamp = now;

	// DURABLE level-with-timestamp (§4b.3): `true` from the first recenter
	// on, timestamp = the most recent one, never cleared — so however many
	// other update_inputs sweeps (xrSyncActions, the IPC server) land
	// before the composer polls, it still sees the recenter. Kept active
	// across a disconnect: the level is a fact about the past.
	struct xrt_input *rc = &xdev->inputs[NET_INPUT_NAV_RECENTER];
	if (recenter_ns == 0) {
		rc->active = false;
		rc->value.boolean = false;
		rc->timestamp = now;
	} else {
		rc->active = true;
		rc->value.boolean = true;
		rc->timestamp = recenter_ns;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
net_input_nav_get_tracked_pose(struct xrt_device *xdev,
                               enum xrt_input_name name,
                               int64_t at_timestamp_ns,
                               struct xrt_space_relation *out_relation)
{
	struct net_input_nav_device *nd = net_input_nav_device(xdev);

	if (name != XRT_INPUT_GENERIC_NAVIGATION_POSE) {
		U_LOG_E("net_input: unsupported navigation input name: 0x%08x", name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	os_mutex_lock(&nd->hub->mutex);
	bool connected = nd->hub->connected;
	bool have_msg = nd->have_msg;
	int64_t last_recv_ns = nd->last_recv_ns;
	enum xrt_space_relation_flags declared = nd->valid_flags;
	os_mutex_unlock(&nd->hub->mutex);

	int64_t newest_ns = 0;
	struct xrt_space_relation newest = {0};
	if (!m_relation_history_get_latest(nd->history, &newest_ns, &newest)) {
		// No valid pose on this connection yet: nothing to hold.
		U_ZERO(out_relation);
		out_relation->pose = (struct xrt_pose)XRT_POSE_IDENTITY;
		out_relation->relation_flags = 0;
		return XRT_SUCCESS;
	}

	// Bounded forward extrapolation, as for the controllers.
	int64_t at_ns = at_timestamp_ns;
	if (at_ns - newest_ns > NET_INPUT_EXTRAPOLATE_MAX_NS) {
		at_ns = newest_ns + NET_INPUT_EXTRAPOLATE_MAX_NS;
	}
	struct xrt_space_relation rel = {0};
	if (m_relation_history_get(nd->history, at_ns, &rel) == M_RELATION_HISTORY_RESULT_INVALID) {
		rel = newest;
	}

	// Validity (§4b.2 / §4b.3): the newest message's declared VALID bits,
	// all cleared once the stream has gone quiet. The pose stays the last
	// one — on cleared bits the composer holds the rig; presence (the
	// connection) is untouched, so the role stays here.
	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	bool fresh = connected && have_msg && (now_ns - last_recv_ns) <= NET_INPUT_NAV_TIMEOUT_NS;
	uint32_t keep = 0;
	if (fresh && (declared & XRT_SPACE_RELATION_POSITION_VALID_BIT) != 0) {
		keep |= XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
		        XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT;
	}
	if (fresh && (declared & XRT_SPACE_RELATION_ORIENTATION_VALID_BIT) != 0) {
		keep |= XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
		        XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT;
	}
	rel.relation_flags = (enum xrt_space_relation_flags)(rel.relation_flags & keep);

	*out_relation = rel;
	return XRT_SUCCESS;
}

static enum xrt_input_name net_input_nav_inputs_array[] = {
    XRT_INPUT_GENERIC_NAVIGATION_POSE,
    XRT_INPUT_GENERIC_NAVIGATION_RECENTER,
};

static struct net_input_nav_device *
create_nav_device(struct net_input_hub *hub)
{
	const enum u_device_alloc_flags flags = U_DEVICE_ALLOC_TRACKING_NONE;
	const uint32_t input_count = ARRAY_SIZE(net_input_nav_inputs_array);

	struct net_input_nav_device *nd = U_DEVICE_ALLOCATE(struct net_input_nav_device, flags, input_count, 0);
	if (nd == NULL) {
		return NULL;
	}
	nd->base.update_inputs = net_input_nav_update_inputs;
	nd->base.get_tracked_pose = net_input_nav_get_tracked_pose;
	nd->base.get_hand_tracking = u_device_ni_get_hand_tracking;
	nd->base.get_view_poses = u_device_ni_get_view_poses;
	nd->base.destroy = net_input_nav_destroy;
	nd->base.supported.orientation_tracking = true;
	nd->base.supported.position_tracking = true;

	// XRT_DEVICE_INVALID: a navigation device binds no interaction profile;
	// it is read by the rig composer, never by the action system (same as
	// sim_input / gamepad).
	nd->base.name = XRT_DEVICE_INVALID;
	nd->base.device_type = XRT_DEVICE_TYPE_NAVIGATION;

	// TYPE_OTHER, not RIG_LOCAL: N lives in the feeder's private frame F,
	// which the runtime aligns against rather than anchors.
	nd->base.tracking_origin->type = XRT_TRACKING_TYPE_OTHER;
	snprintf(nd->base.tracking_origin->name, XRT_TRACKING_NAME_LEN, "%s", "Network Navigation Frame");

	snprintf(nd->base.str, sizeof(nd->base.str), "%s", "Network navigation");
	snprintf(nd->base.serial, sizeof(nd->base.serial), "%s", "NET-INPUT-NAV");

	for (uint32_t i = 0; i < input_count; i++) {
		nd->base.inputs[i].active = false; // inactive until the feeder speaks
		nd->base.inputs[i].name = net_input_nav_inputs_array[i];
	}

	nd->hub = hub;
	m_relation_history_create(&nd->history);

	return nd;
}


/*
 *
 * khr/simple_controller data arrays.
 *
 */

static enum xrt_input_name net_input_inputs_array[] = {
    XRT_INPUT_SIMPLE_SELECT_CLICK, XRT_INPUT_SIMPLE_MENU_CLICK, XRT_INPUT_SIMPLE_GRIP_POSE, XRT_INPUT_SIMPLE_AIM_POSE,
    XRT_INPUT_GENERIC_PALM_POSE, // NET_INPUT_PALM — `grip_surface` / `palm_ext` (#1633).
};

static enum xrt_output_name net_input_outputs_array[] = {
    XRT_OUTPUT_NAME_SIMPLE_VIBRATION,
};

static struct net_input_device *
create_device(struct net_input_hub *hub, uint8_t hand)
{
	const enum u_device_alloc_flags flags = U_DEVICE_ALLOC_TRACKING_NONE;
	const uint32_t input_count = ARRAY_SIZE(net_input_inputs_array);
	const uint32_t output_count = ARRAY_SIZE(net_input_outputs_array);
	bool is_left = hand == NET_INPUT_HAND_LEFT;

	struct net_input_device *dev = U_DEVICE_ALLOCATE(struct net_input_device, flags, input_count, output_count);
	dev->base.update_inputs = net_input_device_update_inputs;
	dev->base.get_tracked_pose = net_input_device_get_tracked_pose;
	dev->base.get_hand_tracking = u_device_ni_get_hand_tracking;
	dev->base.get_view_poses = u_device_ni_get_view_poses;
	dev->base.set_output = net_input_device_set_output;
	dev->base.destroy = net_input_device_destroy;
	dev->base.supported.orientation_tracking = true;
	dev->base.supported.position_tracking = true;
	dev->base.supported.hand_tracking = false;
	dev->base.name = XRT_DEVICE_SIMPLE_CONTROLLER;
	dev->base.device_type = is_left ? XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER : XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER;

	// 6DOF feed — origin type must not stay TRACKING_TYPE_NONE, or the
	// legacy builder injects per-hand arm-model offsets into every pose
	// (see the matching comment in sim_input_device.c).
	dev->base.tracking_origin->type = XRT_TRACKING_TYPE_OTHER;
	snprintf(dev->base.tracking_origin->name, XRT_TRACKING_NAME_LEN, "%s", "Network Input Feed");

	snprintf(dev->base.str, sizeof(dev->base.str), "Network %s Motion Controller", is_left ? "Left" : "Right");
	snprintf(dev->base.serial, sizeof(dev->base.serial), "NET-INPUT-%s", is_left ? "L" : "R");

	for (uint32_t i = 0; i < input_count; i++) {
		dev->base.inputs[i].active = false; // inactive until the feeder speaks
		dev->base.inputs[i].name = net_input_inputs_array[i];
	}
	for (uint32_t i = 0; i < output_count; i++) {
		dev->base.outputs[i].name = net_input_outputs_array[i];
	}

	dev->hub = hub;
	dev->hand = hand;
	dev->battery_pct = 255;
	m_relation_history_create(&dev->history);

	return dev;
}


/*
 *
 * 'Exported' functions.
 *
 */

xrt_result_t
net_input_create_devices(uint16_t port,
                         bool navigation,
                         struct xrt_device **out_devices,
                         uint32_t max_count,
                         uint32_t *out_count)
{
	*out_count = 0;
	const uint32_t needed = navigation ? 1 : 2;
	if (out_devices == NULL || max_count < needed) {
		return XRT_ERROR_ALLOCATION;
	}

	struct net_input_hub *hub = U_TYPED_CALLOC(struct net_input_hub);
	if (hub == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	hub->port = port != 0 ? port : (uint16_t)NET_INPUT_DEFAULT_PORT;
	hub->accept_fd = NET_INPUT_INVALID_SOCKET;
	hub->client_fd = NET_INPUT_INVALID_SOCKET;

	if (os_mutex_init(&hub->mutex) != 0) {
		free(hub);
		return XRT_ERROR_ALLOCATION;
	}
	if (os_thread_helper_init(&hub->oth) != 0) {
		os_mutex_destroy(&hub->mutex);
		free(hub);
		return XRT_ERROR_ALLOCATION;
	}

	if (!setup_accept_fd(hub)) {
		// Port taken (a second runtime instance?) or no socket API —
		// decline; the builder falls back to qwerty.
		os_thread_helper_destroy(&hub->oth);
		os_mutex_destroy(&hub->mutex);
		free(hub);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	struct xrt_device *created[2] = {NULL, NULL};
	if (navigation) {
		struct net_input_nav_device *nd = create_nav_device(hub);
		if (nd == NULL) {
			socket_close(hub->accept_fd);
			os_thread_helper_destroy(&hub->oth);
			os_mutex_destroy(&hub->mutex);
			free(hub);
			return XRT_ERROR_ALLOCATION;
		}
		hub->nav = nd;
		hub->device_refcount = 1;
		created[0] = &nd->base;
	} else {
		struct net_input_device *left = create_device(hub, NET_INPUT_HAND_LEFT);
		struct net_input_device *right = create_device(hub, NET_INPUT_HAND_RIGHT);
		hub->devices[NET_INPUT_HAND_LEFT] = left;
		hub->devices[NET_INPUT_HAND_RIGHT] = right;
		hub->device_refcount = 2;
		created[0] = &left->base;
		created[1] = &right->base;
	}

	if (os_thread_helper_start(&hub->oth, hub_thread, hub) != 0) {
		// Each destroy drops one ref; the last one destroys the hub.
		for (uint32_t i = 0; i < needed; i++) {
			created[i]->destroy(created[i]);
		}
		return XRT_ERROR_ALLOCATION;
	}

	u_var_add_root(hub, "Network Input Hub", true);
	u_var_add_ro_u64(hub, &hub->state_reject_count, "state_reject_count");
	u_var_add_ro_u64(hub, &hub->state_msg_count, "state_msg_count");
	u_var_add_ro_u64(hub, &hub->haptic_msg_count, "haptic_msg_count");
	u_var_add_ro_u64(hub, &hub->haptic_drop_count, "haptic_drop_count");
	u_var_add_ro_u64(hub, &hub->nav_msg_count, "nav_msg_count");
	u_var_add_ro_u64(hub, &hub->nav_reject_count, "nav_reject_count");
	u_var_add_bool(hub, &hub->connected, "connected");

	U_LOG_W("net_input: listening on 127.0.0.1:%u (proto v%u, %s) — feed with scripts/net_input_feeder.py.",
	        hub->port, NET_INPUT_PROTO_VERSION,
	        navigation ? "NAVIGATION: a rig device fed by NAV messages, no controllers"
	                   : "left/right controllers fed by STATE messages");

	for (uint32_t i = 0; i < needed; i++) {
		out_devices[i] = created[i];
	}
	*out_count = needed;
	return XRT_SUCCESS;
}

enum xrt_input_provider_presence
net_input_get_presence(void)
{
	return (enum xrt_input_provider_presence)g_net_input_presence;
}
