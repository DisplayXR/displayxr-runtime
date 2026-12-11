// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  net_input's NAV message and NAVIGATION setting (the rig role over the
 *         loopback wire, discovery spec §4b / §5.1).
 *
 * The provider is compiled straight into the unit (see tests/CMakeLists.txt) and
 * driven exactly the way the runtime drives it — `xrtInputPluginNegotiate` with
 * a host iface whose `get_setting` answers NAVIGATION / PORT, then `probe` and
 * `create_devices` — while the test plays the external feeder over a real
 * loopback socket. What is pinned:
 *
 *   1. NAVIGATION unset/0 creates the two controllers and NO navigation device
 *      (the pre-NAV provider, bit for bit), and a NAV message on that wire is
 *      parsed and ignored, not a protocol error.
 *   2. NAVIGATION = 1 creates ONE navigation device and no controllers; a NAV
 *      message is served from `get_tracked_pose(NAVIGATION_POSE)` with both
 *      VALID bits.
 *   3. Validity is not presence (§4b.2): a stream that goes quiet past the
 *      timeout, or a NAV with its valid bits cleared, clears the VALID bits
 *      while `get_presence` stays PRESENT; the next valid NAV restores them.
 *   4. A recenter_counter change is the durable NAVIGATION_RECENTER level
 *      (§4b.3): true, a strictly newer timestamp per change, never cleared, and
 *      the pose of the same message is the one served.
 *   5. A version-1 STATE message on a NAVIGATION = 1 wire is ignored without
 *      dropping the connection (a feeder may mix both).
 */

#include "catch_amalgamated.hpp"

#include "xrt/xrt_device.h"
#include "xrt/xrt_input_plugin.h"
#include "xrt/xrt_tracking.h"

#include "net_input_interface.h"
#include "net_input_proto.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>

extern "C" xrt_result_t
xrtInputPluginNegotiate(uint32_t runtime_api_version,
                        const struct xrt_input_plugin_host_iface *host,
                        struct xrt_input_plugin_iface **out_iface,
                        uint32_t *out_plugin_api_version);

namespace {

/*
 * The host's settings store, as the provider sees it through get_setting.
 */
std::map<std::string, std::string> g_settings;

bool
fake_get_setting(const char *id, const char *key, char *buf, uint32_t buf_size)
{
	if (std::strcmp(id, "net-input") != 0) {
		return false;
	}
	auto it = g_settings.find(key);
	if (it == g_settings.end() || buf_size == 0) {
		return false;
	}
	std::snprintf(buf, buf_size, "%s", it->second.c_str());
	return true;
}

/*
 * The provider, negotiated + created like the input-plugin loader does.
 */
struct provider
{
	struct xrt_input_plugin_host_iface host = {};
	struct xrt_input_plugin_iface *iface = nullptr;
	struct xrt_input_plugin_instance *inst = nullptr;
	struct xrt_device *devs[4] = {};
	uint32_t count = 0;

	provider(bool navigation, uint16_t port)
	{
		g_settings.clear();
		if (navigation) {
			g_settings["NAVIGATION"] = "1";
		}
		g_settings["PORT"] = std::to_string(port);

		host.struct_size = sizeof(host);
		host.get_setting = fake_get_setting;

		uint32_t ver = 0;
		REQUIRE(xrtInputPluginNegotiate(XRT_INPUT_PLUGIN_API_VERSION_CURRENT, &host, &iface, &ver) ==
		        XRT_SUCCESS);
		REQUIRE(iface != nullptr);
		REQUIRE(iface->probe(&inst) == XRT_SUCCESS);
		REQUIRE(iface->create_devices(inst, devs, 4, &count) == XRT_SUCCESS);
	}

	~provider()
	{
		for (uint32_t i = 0; i < count; i++) {
			xrt_device_destroy(&devs[i]);
		}
		iface->destroy(inst);
	}

	struct xrt_device *
	find(enum xrt_device_type type) const
	{
		for (uint32_t i = 0; i < count; i++) {
			if (devs[i]->device_type == type) {
				return devs[i];
			}
		}
		return nullptr;
	}

	enum xrt_input_provider_presence
	presence() const
	{
		return iface->get_presence(inst);
	}

	provider(const provider &) = delete;
	provider &
	operator=(const provider &) = delete;
};

/*
 * The test as the external feeder.
 */
#if defined(_WIN32)
using sock_t = SOCKET;
constexpr sock_t kBadSock = INVALID_SOCKET;
void
sock_close(sock_t s)
{
	closesocket(s);
}
#else
using sock_t = int;
constexpr sock_t kBadSock = -1;
void
sock_close(sock_t s)
{
	close(s);
}
#endif

struct feeder
{
	sock_t s = kBadSock;

	explicit feeder(uint16_t port)
	{
		// The hub ran WSAStartup when it bound its listen socket.
		s = socket(AF_INET, SOCK_STREAM, 0);
		REQUIRE(s != kBadSock);
		struct sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		REQUIRE(connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0);

		struct net_input_hello theirs = {};
		recv_all(&theirs, sizeof(theirs));
		REQUIRE(theirs.magic == NET_INPUT_MAGIC);
		REQUIRE(theirs.version == NET_INPUT_PROTO_VERSION);
		struct net_input_hello ours = {NET_INPUT_MAGIC, NET_INPUT_PROTO_VERSION};
		send_all(&ours, sizeof(ours));
	}

	~feeder()
	{
		close_now();
	}

	void
	close_now()
	{
		if (s != kBadSock) {
			sock_close(s);
			s = kBadSock;
		}
	}

	void
	send_all(const void *data, size_t size)
	{
		const char *p = static_cast<const char *>(data);
		while (size > 0) {
			auto n = send(s, p, (int)size, 0);
			REQUIRE(n > 0);
			p += n;
			size -= (size_t)n;
		}
	}

	void
	recv_all(void *data, size_t size)
	{
		char *p = static_cast<char *>(data);
		while (size > 0) {
			auto n = recv(s, p, (int)size, 0);
			REQUIRE(n > 0);
			p += n;
			size -= (size_t)n;
		}
	}

	void
	nav(uint8_t valid, float x, float yaw_rad, uint32_t recenter_counter)
	{
		struct net_input_nav_msg m = {};
		m.type = NET_INPUT_MSG_NAV;
		m.valid = valid;
		m.timestamp_ns = 0; // stamp on receipt
		m.position[0] = x;
		m.orientation[1] = std::sin(0.5f * yaw_rad);
		m.orientation[3] = std::cos(0.5f * yaw_rad);
		m.recenter_counter = recenter_counter;
		send_all(&m, sizeof(m));
	}

	void
	state(uint8_t hand)
	{
		struct net_input_state_msg m = {};
		m.type = NET_INPUT_MSG_STATE;
		m.hand = hand;
		m.active = 1;
		m.battery_pct = 255;
		m.orientation[3] = 1.0f;
		send_all(&m, sizeof(m));
	}

	feeder(const feeder &) = delete;
	feeder &
	operator=(const feeder &) = delete;
};

constexpr uint8_t kBothValid = NET_INPUT_NAV_POSITION_VALID_BIT | NET_INPUT_NAV_ORIENTATION_VALID_BIT;

constexpr enum xrt_space_relation_flags kValidBits =
    (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT);

//! Poll @p pred for up to 3 s (the hub thread runs asynchronously).
bool
eventually(const std::function<bool()> &pred)
{
	for (int i = 0; i < 300; i++) {
		if (pred()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return pred();
}

int64_t
now_ns()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

struct xrt_space_relation
nav_pose(struct xrt_device *nav)
{
	struct xrt_space_relation rel = XRT_SPACE_RELATION_ZERO;
	// The query time is irrelevant to the flags; os_monotonic and steady_clock
	// need not share an epoch, so ask for "the newest sample" with 0 handled by
	// the history as invalid -> latest.
	REQUIRE(xrt_device_get_tracked_pose(nav, XRT_INPUT_GENERIC_NAVIGATION_POSE, 0, &rel) == XRT_SUCCESS);
	return rel;
}

bool
both_valid(const struct xrt_space_relation &rel)
{
	return (rel.relation_flags & kValidBits) == kValidBits;
}

bool
none_valid(const struct xrt_space_relation &rel)
{
	return (rel.relation_flags & kValidBits) == 0;
}

struct xrt_input *
find_input(struct xrt_device *xdev, enum xrt_input_name name)
{
	for (size_t i = 0; i < xdev->input_count; i++) {
		if (xdev->inputs[i].name == name) {
			return &xdev->inputs[i];
		}
	}
	return nullptr;
}

struct recenter_level
{
	bool active;
	bool value;
	int64_t ts;
};

recenter_level
read_recenter(struct xrt_device *nav)
{
	REQUIRE(xrt_device_update_inputs(nav) == XRT_SUCCESS);
	struct xrt_input *in = find_input(nav, XRT_INPUT_GENERIC_NAVIGATION_RECENTER);
	REQUIRE(in != nullptr);
	return {in->active, in->value.boolean, in->timestamp};
}

// Distinct ports per case: a lingering TIME_WAIT on one never blocks the next.
constexpr uint16_t kPortBase = 39470;

} // namespace


TEST_CASE("NAVIGATION unset creates the controllers and no navigation device", "[net_input][nav]")
{
	provider p(false, kPortBase + 0);

	REQUIRE(p.count == 2);
	CHECK(p.find(XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER) != nullptr);
	CHECK(p.find(XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER) != nullptr);
	CHECK(p.find(XRT_DEVICE_TYPE_NAVIGATION) == nullptr);

	// The setting is declared, default off, so `input options net-input` lists it.
	const struct xrt_component_setting_desc *descs = nullptr;
	REQUIRE(p.iface->describe_settings != nullptr);
	uint32_t n = p.iface->describe_settings(&descs);
	bool found = false;
	for (uint32_t i = 0; i < n; i++) {
		if (std::strcmp(descs[i].key, "NAVIGATION") == 0) {
			found = true;
			CHECK(std::strcmp(descs[i].default_value, "0") == 0);
		}
	}
	CHECK(found);

	// A NAV message on a controllers-only wire is parsed and ignored: the
	// connection survives it (a STATE afterwards still lands).
	feeder f(kPortBase + 0);
	REQUIRE(eventually([&] { return p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT; }));
	f.nav(kBothValid, 0.25f, 0.5f, 0);
	f.state(NET_INPUT_HAND_LEFT);
	struct xrt_device *left = p.find(XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER);
	CHECK(eventually([&] {
		struct xrt_space_relation rel = XRT_SPACE_RELATION_ZERO;
		xrt_device_get_tracked_pose(left, XRT_INPUT_SIMPLE_GRIP_POSE, now_ns(), &rel);
		return (rel.relation_flags & XRT_SPACE_RELATION_ORIENTATION_VALID_BIT) != 0;
	}));
	CHECK(p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT);
}

TEST_CASE("NAVIGATION=1 serves NAV as the navigation pose", "[net_input][nav]")
{
	provider p(true, kPortBase + 1);

	REQUIRE(p.count == 1);
	struct xrt_device *nav = p.find(XRT_DEVICE_TYPE_NAVIGATION);
	REQUIRE(nav != nullptr);
	CHECK(p.find(XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER) == nullptr);
	CHECK(p.find(XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER) == nullptr);

	// Nothing connected: absent, and no pose.
	CHECK(p.presence() == XRT_INPUT_PROVIDER_PRESENCE_ABSENT);
	CHECK(none_valid(nav_pose(nav)));

	feeder f(kPortBase + 1);
	REQUIRE(eventually([&] { return p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT; }));
	// Connected but no NAV yet: present, pose not valid (nothing to say).
	CHECK(none_valid(nav_pose(nav)));

	const float yaw = 0.6f;
	f.nav(kBothValid, 0.3f, yaw, 0);
	REQUIRE(eventually([&] { return both_valid(nav_pose(nav)); }));

	struct xrt_space_relation rel = nav_pose(nav);
	CHECK(rel.pose.position.x == Catch::Approx(0.3f).margin(1e-5));
	CHECK(rel.pose.position.y == Catch::Approx(0.0f).margin(1e-5));
	CHECK(rel.pose.orientation.y == Catch::Approx(std::sin(0.5f * yaw)).margin(1e-5));
	CHECK(rel.pose.orientation.w == Catch::Approx(std::cos(0.5f * yaw)).margin(1e-5));

	// A version-1 STATE on this wire is ignored, not a protocol error.
	f.state(NET_INPUT_HAND_RIGHT);
	f.nav(kBothValid, 0.4f, yaw, 0);
	CHECK(eventually([&] { return nav_pose(nav).pose.position.x == Catch::Approx(0.4f).margin(1e-5); }));
	CHECK(p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT);

	// Feeder gone: presence follows the connection.
	f.close_now();
	CHECK(eventually([&] { return p.presence() == XRT_INPUT_PROVIDER_PRESENCE_ABSENT; }));
	CHECK(none_valid(nav_pose(nav)));
}

TEST_CASE("NAV validity is not presence: timeout and cleared bits hold the rig", "[net_input][nav]")
{
	provider p(true, kPortBase + 2);
	struct xrt_device *nav = p.find(XRT_DEVICE_TYPE_NAVIGATION);
	REQUIRE(nav != nullptr);

	feeder f(kPortBase + 2);
	REQUIRE(eventually([&] { return p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT; }));

	f.nav(kBothValid, 0.1f, 0.2f, 0);
	REQUIRE(eventually([&] { return both_valid(nav_pose(nav)); }));

	SECTION("a quiet stream times out")
	{
		// Still valid well inside the timeout...
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		CHECK(both_valid(nav_pose(nav)));

		// ...and invalid past it (500 ms), with presence untouched and the
		// last pose still the one held.
		std::this_thread::sleep_for(std::chrono::milliseconds(600));
		struct xrt_space_relation rel = nav_pose(nav);
		CHECK(none_valid(rel));
		CHECK(rel.pose.position.x == Catch::Approx(0.1f).margin(1e-5));
		CHECK(p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT);

		// The next NAV restores validity.
		f.nav(kBothValid, 0.15f, 0.2f, 0);
		CHECK(eventually([&] { return both_valid(nav_pose(nav)); }));
	}

	SECTION("the feeder clears its valid bits")
	{
		f.nav(0, 99.0f, 0.0f, 0); // the pose of an invalid message is never served
		REQUIRE(eventually([&] { return none_valid(nav_pose(nav)); }));
		struct xrt_space_relation rel = nav_pose(nav);
		CHECK(rel.pose.position.x == Catch::Approx(0.1f).margin(1e-5));
		CHECK(p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT);

		// Orientation-only is not navigation authority either.
		f.nav(NET_INPUT_NAV_ORIENTATION_VALID_BIT, 0.0f, 0.0f, 0);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		CHECK_FALSE(both_valid(nav_pose(nav)));

		f.nav(kBothValid, 0.12f, 0.2f, 0);
		CHECK(eventually([&] { return both_valid(nav_pose(nav)); }));
	}
}

TEST_CASE("NAV recenter_counter drives the durable NAVIGATION_RECENTER level", "[net_input][nav]")
{
	provider p(true, kPortBase + 3);
	struct xrt_device *nav = p.find(XRT_DEVICE_TYPE_NAVIGATION);
	REQUIRE(nav != nullptr);

	feeder f(kPortBase + 3);
	REQUIRE(eventually([&] { return p.presence() == XRT_INPUT_PROVIDER_PRESENCE_PRESENT; }));

	// The first NAV only sets the counter baseline: no recenter, whatever
	// its value.
	f.nav(kBothValid, 0.1f, 0.0f, 7);
	REQUIRE(eventually([&] { return both_valid(nav_pose(nav)); }));
	recenter_level r0 = read_recenter(nav);
	CHECK_FALSE(r0.value);

	// Same counter: still nothing.
	f.nav(kBothValid, 0.2f, 0.0f, 7);
	REQUIRE(eventually([&] { return nav_pose(nav).pose.position.x == Catch::Approx(0.2f).margin(1e-5); }));
	CHECK_FALSE(read_recenter(nav).value);

	// An increment is one recenter, and the pose of the same message is what
	// is served.
	f.nav(kBothValid, 0.5f, 0.0f, 8);
	REQUIRE(eventually([&] { return read_recenter(nav).value; }));
	recenter_level r1 = read_recenter(nav);
	CHECK(r1.active);
	CHECK(r1.ts > 0);
	struct xrt_space_relation rel = nav_pose(nav);
	CHECK(both_valid(rel));
	CHECK(rel.pose.position.x == Catch::Approx(0.5f).margin(1e-5));

	// Durable: more sweeps (xrSyncActions, the IPC server) never clear it.
	for (int i = 0; i < 5; i++) {
		recenter_level again = read_recenter(nav);
		CHECK(again.value);
		CHECK(again.ts == r1.ts);
	}

	// The next increment publishes a strictly newer timestamp.
	f.nav(kBothValid, 0.7f, 0.0f, 9);
	REQUIRE(eventually([&] { return read_recenter(nav).ts > r1.ts; }));
	recenter_level r2 = read_recenter(nav);
	CHECK(r2.value);
	CHECK(r2.ts > r1.ts);
	CHECK(nav_pose(nav).pose.position.x == Catch::Approx(0.7f).margin(1e-5));

	// Wrap-around is just another change.
	f.nav(kBothValid, 0.8f, 0.0f, 0xFFFFFFFFu);
	REQUIRE(eventually([&] { return read_recenter(nav).ts > r2.ts; }));
}
