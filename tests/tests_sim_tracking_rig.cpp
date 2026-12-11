// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  sim_tracking `SOURCE=rig`: a test rig that knows where the viewer
 *         is sends it over loopback UDP. The datagram parser and the sample
 *         rule are pinned as pure functions; the provider is then driven
 *         through its ABI exactly as the runtime drives it (negotiate with a
 *         fake host, probe, describe, start, stop), fed real datagrams.
 */

#include "catch_amalgamated.hpp"

#include "sim_tracking_rig.h"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_tracking_plugin.h"
#include "os/os_time.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef XRT_OS_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/*
 * tools/tracking_rig/provider_host.py mirrors these structs in ctypes to load a
 * provider without the runtime. These asserts pin the header to the numbers the
 * mirror uses (64-bit); scripts/tests/test_tracking_rig.py reads this block and
 * checks the ctypes side against the same numbers, so a drift on either side fails.
 * PROVIDER_HOST_LAYOUT_BEGIN
 */
#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFull
static_assert(sizeof(xrt_tracking_camera_sample) == 192, "xrt_tracking_camera_sample");
static_assert(offsetof(xrt_tracking_camera_sample, camera_key) == 0, "xrt_tracking_camera_sample.camera_key");
static_assert(offsetof(xrt_tracking_camera_sample, left_dir) == 128, "xrt_tracking_camera_sample.left_dir");
static_assert(offsetof(xrt_tracking_camera_sample, left_distance_m) == 140,
              "xrt_tracking_camera_sample.left_distance_m");
static_assert(offsetof(xrt_tracking_camera_sample, right_dir) == 144, "xrt_tracking_camera_sample.right_dir");
static_assert(offsetof(xrt_tracking_camera_sample, right_distance_m) == 156,
              "xrt_tracking_camera_sample.right_distance_m");
static_assert(offsetof(xrt_tracking_camera_sample, reserved) == 160, "xrt_tracking_camera_sample.reserved");
static_assert(sizeof(xrt_tracking_viewer_sample) == 272, "xrt_tracking_viewer_sample");
static_assert(offsetof(xrt_tracking_viewer_sample, struct_size) == 0, "xrt_tracking_viewer_sample.struct_size");
static_assert(offsetof(xrt_tracking_viewer_sample, flags) == 4, "xrt_tracking_viewer_sample.flags");
static_assert(offsetof(xrt_tracking_viewer_sample, capture_ns) == 8, "xrt_tracking_viewer_sample.capture_ns");
static_assert(offsetof(xrt_tracking_viewer_sample, left_eye) == 16, "xrt_tracking_viewer_sample.left_eye");
static_assert(offsetof(xrt_tracking_viewer_sample, right_eye) == 28, "xrt_tracking_viewer_sample.right_eye");
static_assert(offsetof(xrt_tracking_viewer_sample, head_position) == 40, "xrt_tracking_viewer_sample.head_position");
static_assert(offsetof(xrt_tracking_viewer_sample, head_orientation) == 52,
              "xrt_tracking_viewer_sample.head_orientation");
static_assert(offsetof(xrt_tracking_viewer_sample, confidence) == 68, "xrt_tracking_viewer_sample.confidence");
static_assert(offsetof(xrt_tracking_viewer_sample, screen_hint) == 72, "xrt_tracking_viewer_sample.screen_hint");
static_assert(offsetof(xrt_tracking_viewer_sample, camera) == 76, "xrt_tracking_viewer_sample.camera");
static_assert(sizeof(xrt_tracking_sink) == 56, "xrt_tracking_sink");
static_assert(offsetof(xrt_tracking_sink, struct_size) == 0, "xrt_tracking_sink.struct_size");
static_assert(offsetof(xrt_tracking_sink, reserved_0) == 4, "xrt_tracking_sink.reserved_0");
static_assert(offsetof(xrt_tracking_sink, push) == 8, "xrt_tracking_sink.push");
static_assert(offsetof(xrt_tracking_sink, ctx) == 16, "xrt_tracking_sink.ctx");
static_assert(offsetof(xrt_tracking_sink, reserved) == 24, "xrt_tracking_sink.reserved");
static_assert(sizeof(xrt_tracking_host_display_geometry) == 24, "xrt_tracking_host_display_geometry");
static_assert(offsetof(xrt_tracking_host_display_geometry, struct_size) == 0,
              "xrt_tracking_host_display_geometry.struct_size");
static_assert(offsetof(xrt_tracking_host_display_geometry, display_width_m) == 4,
              "xrt_tracking_host_display_geometry.display_width_m");
static_assert(offsetof(xrt_tracking_host_display_geometry, display_height_m) == 8,
              "xrt_tracking_host_display_geometry.display_height_m");
static_assert(offsetof(xrt_tracking_host_display_geometry, nominal_viewer_x_m) == 12,
              "xrt_tracking_host_display_geometry.nominal_viewer_x_m");
static_assert(offsetof(xrt_tracking_host_display_geometry, nominal_viewer_y_m) == 16,
              "xrt_tracking_host_display_geometry.nominal_viewer_y_m");
static_assert(offsetof(xrt_tracking_host_display_geometry, nominal_viewer_z_m) == 20,
              "xrt_tracking_host_display_geometry.nominal_viewer_z_m");
static_assert(sizeof(xrt_tracking_plugin_host_iface) == 120, "xrt_tracking_plugin_host_iface");
static_assert(offsetof(xrt_tracking_plugin_host_iface, struct_size) == 0, "xrt_tracking_plugin_host_iface.struct_size");
static_assert(offsetof(xrt_tracking_plugin_host_iface, host_api_version) == 4,
              "xrt_tracking_plugin_host_iface.host_api_version");
static_assert(offsetof(xrt_tracking_plugin_host_iface, get_setting) == 8, "xrt_tracking_plugin_host_iface.get_setting");
static_assert(offsetof(xrt_tracking_plugin_host_iface, get_display_geometry) == 16,
              "xrt_tracking_plugin_host_iface.get_display_geometry");
static_assert(offsetof(xrt_tracking_plugin_host_iface, get_camera_pose) == 24,
              "xrt_tracking_plugin_host_iface.get_camera_pose");
static_assert(offsetof(xrt_tracking_plugin_host_iface, reserved) == 32, "xrt_tracking_plugin_host_iface.reserved");
static_assert(sizeof(xrt_tracking_provider_info) == 304, "xrt_tracking_provider_info");
static_assert(offsetof(xrt_tracking_provider_info, struct_size) == 0, "xrt_tracking_provider_info.struct_size");
static_assert(offsetof(xrt_tracking_provider_info, tracks) == 4, "xrt_tracking_provider_info.tracks");
static_assert(offsetof(xrt_tracking_provider_info, typical_latency_ns) == 8,
              "xrt_tracking_provider_info.typical_latency_ns");
static_assert(offsetof(xrt_tracking_provider_info, source) == 16, "xrt_tracking_provider_info.source");
static_assert(offsetof(xrt_tracking_provider_info, camera_key) == 144, "xrt_tracking_provider_info.camera_key");
static_assert(offsetof(xrt_tracking_provider_info, reserved) == 272, "xrt_tracking_provider_info.reserved");
static_assert(offsetof(xrt_tracking_plugin_iface, struct_size) == 0, "xrt_tracking_plugin_iface.struct_size");
static_assert(offsetof(xrt_tracking_plugin_iface, reserved_0) == 4, "xrt_tracking_plugin_iface.reserved_0");
static_assert(offsetof(xrt_tracking_plugin_iface, id) == 8, "xrt_tracking_plugin_iface.id");
static_assert(offsetof(xrt_tracking_plugin_iface, display_name) == 16, "xrt_tracking_plugin_iface.display_name");
static_assert(offsetof(xrt_tracking_plugin_iface, vendor) == 24, "xrt_tracking_plugin_iface.vendor");
static_assert(offsetof(xrt_tracking_plugin_iface, version) == 32, "xrt_tracking_plugin_iface.version");
static_assert(offsetof(xrt_tracking_plugin_iface, probe) == 40, "xrt_tracking_plugin_iface.probe");
static_assert(offsetof(xrt_tracking_plugin_iface, describe) == 48, "xrt_tracking_plugin_iface.describe");
static_assert(offsetof(xrt_tracking_plugin_iface, start) == 56, "xrt_tracking_plugin_iface.start");
static_assert(offsetof(xrt_tracking_plugin_iface, stop) == 64, "xrt_tracking_plugin_iface.stop");
static_assert(offsetof(xrt_tracking_plugin_iface, get_status) == 72, "xrt_tracking_plugin_iface.get_status");
static_assert(offsetof(xrt_tracking_plugin_iface, destroy) == 80, "xrt_tracking_plugin_iface.destroy");
#endif
// PROVIDER_HOST_LAYOUT_END

using Catch::Approx;

extern "C" xrt_result_t
xrtTrackingPluginNegotiate(uint32_t runtime_api_version,
                           const struct xrt_tracking_plugin_host_iface *host,
                           struct xrt_tracking_plugin_iface **out_iface,
                           uint32_t *out_plugin_api_version);

namespace {

bool
parse(const std::string &s, sim_tracking_rig_msg *m)
{
	return sim_tracking_rig_parse(s.data(), s.size(), m);
}

std::map<std::string, std::string> g_settings;

bool
host_get_setting(const char *id, const char *key, char *buf, uint32_t cap)
{
	buf[0] = '\0';
	if (std::string(id) != "sim-tracking") {
		return false;
	}
	auto it = g_settings.find(key);
	if (it == g_settings.end()) {
		return false;
	}
	snprintf(buf, cap, "%s", it->second.c_str());
	return true;
}

xrt_result_t
host_geometry(xrt_tracking_host_display_geometry *g)
{
	g->display_width_m = 0.34f;
	g->display_height_m = 0.2f;
	g->nominal_viewer_x_m = 0.0f;
	g->nominal_viewer_y_m = 0.0f;
	g->nominal_viewer_z_m = 0.6f;
	return XRT_SUCCESS;
}

std::mutex g_lock;
std::vector<xrt_tracking_viewer_sample> g_samples;

void
sink_push(const xrt_tracking_sink *, const xrt_tracking_viewer_sample *s)
{
	std::lock_guard<std::mutex> g(g_lock);
	g_samples.push_back(*s);
}

bool
wait_until(const std::function<bool()> &pred, int ms)
{
	for (int waited = 0; waited < ms; waited += 5) {
		if (pred()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return pred();
}

xrt_tracking_viewer_sample
last_sample()
{
	std::lock_guard<std::mutex> g(g_lock);
	return g_samples.empty() ? xrt_tracking_viewer_sample{} : g_samples.back();
}

//! A tiny loopback UDP sender (what a rig script does in Python).
struct sender
{
#ifdef XRT_OS_WINDOWS
	SOCKET fd = INVALID_SOCKET;
#else
	int fd = -1;
#endif
	sockaddr_in to{};

	explicit sender(uint16_t port)
	{
#ifdef XRT_OS_WINDOWS
		WSADATA w;
		WSAStartup(MAKEWORD(2, 2), &w);
#endif
		fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		to.sin_family = AF_INET;
		to.sin_port = htons(port);
		to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	}
	~sender()
	{
#ifdef XRT_OS_WINDOWS
		closesocket(fd);
		WSACleanup();
#else
		close(fd);
#endif
	}
	void
	send(const std::string &s)
	{
		sendto(fd, s.data(), (int)s.size(), 0, (const sockaddr *)&to, sizeof(to));
	}
};

} // namespace

TEST_CASE("sim_tracking rig: datagram parser", "[sim_tracking_rig]")
{
	sim_tracking_rig_msg m{};

	SECTION("a full datagram, with and without the measurement time")
	{
		REQUIRE(parse("DXRRIG1 7 1 -0.0315 0.01 0.6 0.0315 0.01 0.6", &m));
		CHECK(m.seq == 7);
		CHECK(m.tracking);
		CHECK(m.left[0] == Approx(-0.0315f));
		CHECK(m.right[2] == Approx(0.6f));
		CHECK_FALSE(m.has_t);

		REQUIRE(parse("DXRRIG1 8 0 0 0 0.5 0.063 0 0.5 123456789\n", &m));
		CHECK_FALSE(m.tracking);
		CHECK(m.has_t);
		CHECK(m.t_ns == 123456789);
	}

	SECTION("garbage is refused and leaves the output untouched")
	{
		m = {};
		m.seq = 99;
		const char *bad[] = {
		    "",
		    "DXRRIG2 1 1 0 0 0 0 0 0",         // wrong version
		    "DXRRIG1 1 1 0 0 0 0 0",           // five coordinates
		    "DXRRIG1 1 2 0 0 0 0 0 0",         // tracking not 0/1
		    "DXRRIG1 -1 1 0 0 0 0 0 0",        // negative seq
		    "DXRRIG1 1 1 0 0 nan 0 0 0",       // not finite
		    "DXRRIG1 1 1 0 0 11 0 0 0",        // 11 m away: garbled
		    "DXRRIG1 1 1 0 0 0.6 0 0 0.6 5 x", // trailing garbage
		    "DXRRIG1 1 1 0 0 0.6 0 0 0.6 -5",  // negative time
		    "DXRRIG1 1 1 0 0 0.6 0 0 0.6abc",  // junk in a number
		};
		for (const char *b : bad) {
			INFO(b);
			CHECK_FALSE(parse(b, &m));
			CHECK(m.seq == 99);
		}
	}

	SECTION("a datagram need not be NUL-terminated")
	{
		const char buf[] = "DXRRIG1 1 1 0 0 0.6 0 0 0.6XXXX";
		CHECK(sim_tracking_rig_parse(buf, sizeof("DXRRIG1 1 1 0 0 0.6 0 0 0.6") - 1, &m));
	}
}

TEST_CASE("sim_tracking rig: sample rule", "[sim_tracking_rig]")
{
	const float nominal[3] = {0.0f, 0.0f, 0.6f};
	sim_tracking_rig_state st{};
	xrt_tracking_viewer_sample s{};

	SECTION("before the first datagram: nominal eyes, not tracking")
	{
		sim_tracking_rig_make_sample(&st, 1000, 250000000, nominal, 0.064f, &s);
		CHECK((s.flags & XRT_TRACKING_SAMPLE_EYES_VALID) != 0);
		CHECK((s.flags & XRT_TRACKING_SAMPLE_TRACKING) == 0);
		CHECK(s.left_eye[0] == Approx(-0.032f));
		CHECK(s.right_eye[0] == Approx(0.032f));
		CHECK(s.head_position[2] == Approx(0.6f));
	}

	SECTION("fresh pose tracks; a stale one keeps the eyes but reports loss")
	{
		sim_tracking_rig_msg m{};
		REQUIRE(parse("DXRRIG1 1 1 0.10 0.02 0.5 0.163 0.02 0.5", &m));
		const int64_t t0 = 5000000000LL;
		REQUIRE(sim_tracking_rig_accept(&st, &m, t0, 250000000));
		sim_tracking_rig_make_sample(&st, t0 + 100000000, 250000000, nominal, 0.064f, &s);
		CHECK((s.flags & XRT_TRACKING_SAMPLE_TRACKING) != 0);
		CHECK(s.capture_ns == t0);
		CHECK(s.left_eye[0] == Approx(0.10f));
		CHECK(s.head_position[0] == Approx(0.1315f));

		sim_tracking_rig_make_sample(&st, t0 + 300000000, 250000000, nominal, 0.064f, &s);
		CHECK((s.flags & XRT_TRACKING_SAMPLE_TRACKING) == 0);
		CHECK(s.left_eye[0] == Approx(0.10f)); // held, not snapped back to nominal
		CHECK(s.capture_ns == t0 + 300000000);
	}

	SECTION("the rig saying 'not tracking' is passed on")
	{
		sim_tracking_rig_msg m{};
		REQUIRE(parse("DXRRIG1 1 0 0 0 0.5 0.06 0 0.5", &m));
		REQUIRE(sim_tracking_rig_accept(&st, &m, 1000, 250000000));
		sim_tracking_rig_make_sample(&st, 2000, 250000000, nominal, 0.064f, &s);
		CHECK((s.flags & XRT_TRACKING_SAMPLE_TRACKING) == 0);
	}

	SECTION("the rig's measurement time is used when plausible, else arrival")
	{
		sim_tracking_rig_msg m{};
		const int64_t now = 10000000000LL;
		REQUIRE(parse("DXRRIG1 1 1 0 0 0.5 0.06 0 0.5 9990000000", &m));
		REQUIRE(sim_tracking_rig_accept(&st, &m, now, 250000000));
		CHECK(st.capture_ns == 9990000000LL);
		REQUIRE(parse("DXRRIG1 2 1 0 0 0.5 0.06 0 0.5 20000000000", &m)); // in the future
		REQUIRE(sim_tracking_rig_accept(&st, &m, now, 250000000));
		CHECK(st.capture_ns == now);
		REQUIRE(parse("DXRRIG1 3 1 0 0 0.5 0.06 0 0.5 1000", &m)); // a different clock (~10 s old)
		REQUIRE(sim_tracking_rig_accept(&st, &m, now, 250000000));
		CHECK(st.capture_ns == now);
	}

	SECTION("out-of-order datagrams are dropped; a restarted rig (seq 0/1) is taken")
	{
		sim_tracking_rig_msg m{};
		REQUIRE(parse("DXRRIG1 50 1 0.01 0 0.5 0.07 0 0.5", &m));
		REQUIRE(sim_tracking_rig_accept(&st, &m, 1000, 250000000));
		REQUIRE(parse("DXRRIG1 49 1 0.99 0 0.5 0.99 0 0.5", &m));
		CHECK_FALSE(sim_tracking_rig_accept(&st, &m, 2000, 250000000));
		CHECK(st.reordered == 1);
		CHECK(st.last.left[0] == Approx(0.01f));
		REQUIRE(parse("DXRRIG1 0 1 0.02 0 0.5 0.08 0 0.5", &m));
		CHECK(sim_tracking_rig_accept(&st, &m, 3000, 250000000));
		CHECK(st.last.left[0] == Approx(0.02f));
	}

	SECTION("a lower sequence after a pause longer than the timeout is a restart, not a late datagram")
	{
		sim_tracking_rig_msg m{};
		REQUIRE(parse("DXRRIG1 500 1 0.01 0 0.5 0.07 0 0.5", &m));
		REQUIRE(sim_tracking_rig_accept(&st, &m, 1000000000LL, 250000000));
		REQUIRE(parse("DXRRIG1 40 1 0.03 0 0.5 0.09 0 0.5", &m));
		CHECK_FALSE(sim_tracking_rig_accept(&st, &m, 1100000000LL, 250000000)); // 100 ms later: late
		CHECK(sim_tracking_rig_accept(&st, &m, 1400000000LL, 250000000));       // 400 ms quiet: restart
		CHECK(st.last.seq == 40);
		CHECK(st.last.left[0] == Approx(0.03f));
		CHECK(st.reordered == 1);
	}
}

TEST_CASE("sim_tracking SOURCE=rig: provider ABI end to end over loopback UDP", "[sim_tracking_rig]")
{
	xrt_tracking_plugin_host_iface host{};
	host.struct_size = sizeof(host);
	host.host_api_version = XRT_TRACKING_PLUGIN_API_VERSION_CURRENT;
	host.get_setting = host_get_setting;
	host.get_display_geometry = host_geometry;

	xrt_tracking_plugin_iface *iface = nullptr;
	uint32_t ver = 0;
	REQUIRE(xrtTrackingPluginNegotiate(XRT_TRACKING_PLUGIN_API_VERSION_CURRENT, &host, &iface, &ver) ==
	        XRT_SUCCESS);
	REQUIRE(iface != nullptr);

	const uint16_t port = 46790; // away from the default, so a real rig on this box is not disturbed
	g_settings.clear();
	g_settings["SOURCE"] = "rig";
	g_settings["RIG_PORT"] = std::to_string(port);
	g_settings["RIG_TIMEOUT_MS"] = "150";
	g_settings["RATE_HZ"] = "100";

	xrt_tracking_plugin_instance *inst = nullptr;
	REQUIRE(iface->probe(&inst) == XRT_SUCCESS);

	xrt_tracking_availability a{};
	a.struct_size = sizeof(a);
	REQUIRE(iface->get_availability(&a) == XRT_SUCCESS);
	CHECK(a.available == 1);
	CHECK((a.flags & XRT_TRACKING_AVAILABILITY_SERVE_BY_DEFAULT) == 0); // only ENABLE serves by default
	CHECK(std::string(a.detail).find("test rig") == 0);

	xrt_tracking_provider_info info{};
	info.struct_size = sizeof(info);
	REQUIRE(iface->describe(inst, &info) == XRT_SUCCESS);
	CHECK(std::string(info.source) == "test rig (udp 127.0.0.1:46790)");
	CHECK((info.tracks & XRT_TRACKING_TRACKS_EYE_PAIR) != 0);

	{
		std::lock_guard<std::mutex> g(g_lock);
		g_samples.clear();
	}
	xrt_tracking_sink sink{};
	sink.struct_size = sizeof(sink);
	sink.push = sink_push;
	REQUIRE(iface->start(inst, &sink) == XRT_SUCCESS);

	// The synchronous first sample: nominal, not tracking; no rig yet.
	REQUIRE(wait_until(
	    [] {
		    std::lock_guard<std::mutex> g(g_lock);
		    return !g_samples.empty();
	    },
	    500));
	CHECK((last_sample().flags & XRT_TRACKING_SAMPLE_TRACKING) == 0);
	CHECK(iface->get_status(inst) == XRT_TRACKING_PROVIDER_STATUS_NO_SOURCE);

	sender tx(port);
	tx.send("DXRRIG1 1 1 0.05 0.01 0.55 0.113 0.01 0.55 " + std::to_string((long long)os_monotonic_get_ns()));
	REQUIRE(wait_until(
	    [] {
		    xrt_tracking_viewer_sample s = last_sample();
		    return (s.flags & XRT_TRACKING_SAMPLE_TRACKING) != 0;
	    },
	    1000));
	xrt_tracking_viewer_sample s = last_sample();
	CHECK(s.left_eye[0] == Approx(0.05f));
	CHECK(s.right_eye[0] == Approx(0.113f));
	CHECK(s.left_eye[2] == Approx(0.55f));
	CHECK(iface->get_status(inst) == XRT_TRACKING_PROVIDER_STATUS_RUNNING);

	// A garbled datagram changes nothing.
	tx.send("hello");
	std::this_thread::sleep_for(std::chrono::milliseconds(30));
	CHECK(last_sample().left_eye[0] == Approx(0.05f));

	// The rig goes quiet: past the timeout the provider reports loss and holds the pose.
	REQUIRE(wait_until([] { return (last_sample().flags & XRT_TRACKING_SAMPLE_TRACKING) == 0; }, 1000));
	CHECK(last_sample().left_eye[0] == Approx(0.05f));
	CHECK(iface->get_status(inst) == XRT_TRACKING_PROVIDER_STATUS_NO_SOURCE);

	// It comes back.
	tx.send("DXRRIG1 2 1 -0.02 0 0.6 0.043 0 0.6");
	REQUIRE(wait_until([] { return (last_sample().flags & XRT_TRACKING_SAMPLE_TRACKING) != 0; }, 1000));
	CHECK(last_sample().left_eye[0] == Approx(-0.02f));

	iface->stop(inst);
	CHECK(iface->get_status(inst) == XRT_TRACKING_PROVIDER_STATUS_STOPPED);

	// Restartable: a second start() binds the port again.
	REQUIRE(iface->start(inst, &sink) == XRT_SUCCESS);
	iface->stop(inst);
}

TEST_CASE("sim_tracking SOURCE=rig: a port in use fails start() cleanly", "[sim_tracking_rig]")
{
	xrt_tracking_plugin_host_iface host{};
	host.struct_size = sizeof(host);
	host.host_api_version = XRT_TRACKING_PLUGIN_API_VERSION_CURRENT;
	host.get_setting = host_get_setting;
	host.get_display_geometry = host_geometry;
	xrt_tracking_plugin_iface *iface = nullptr;
	uint32_t ver = 0;
	REQUIRE(xrtTrackingPluginNegotiate(XRT_TRACKING_PLUGIN_API_VERSION_CURRENT, &host, &iface, &ver) ==
	        XRT_SUCCESS);

	const float nominal[3] = {0, 0, 0.6f};
	xrt_tracking_sink sink{};
	sink.struct_size = sizeof(sink);
	sink.push = sink_push;
	// Hold the port with a receiver of our own first.
	sim_tracking_rig *holder = sim_tracking_rig_start(46791, 10000000, 250000000, nominal, 0.063f, &sink);
	REQUIRE(holder != nullptr);

	g_settings.clear();
	g_settings["SOURCE"] = "rig";
	g_settings["RIG_PORT"] = "46791";
	xrt_tracking_plugin_instance *inst = nullptr;
	REQUIRE(iface->probe(&inst) == XRT_SUCCESS);
	CHECK(iface->start(inst, &sink) == XRT_ERROR_PROBER_NOT_SUPPORTED);
	CHECK(iface->get_status(inst) == XRT_TRACKING_PROVIDER_STATUS_STOPPED);

	sim_tracking_rig_stop(&holder);
	CHECK(holder == nullptr);
}
