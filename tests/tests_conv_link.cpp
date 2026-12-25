// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion link (ADR-053 P5, Android `:conversion`): the wire's
 *         framing and descriptor passing, and the whole link -- client ->
 *         socket -> server -> conversion core -> the shipping sim provider ->
 *         back -- over a socketpair with the SHM buffer kind. On Android the
 *         same server runs in the runtime APK's `:conversion` process with
 *         AHardwareBuffers (docs/roadmap/android-lift.md).
 */

#include "catch_amalgamated.hpp"

#include "conversion/conv_core.h"
#include "conversion/conv_link_client.h"
#include "conversion/conv_link_server.h"
#include "conversion/conv_link_wire.h"
#include "conversion/conv_registry.h"
#include "conversion/conv_stream.h"

#include "xrt/xrt_conversion_plugin.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" xrt_result_t
xrtConversionPluginNegotiate(uint32_t runtime_api_version,
                             const struct xrt_conversion_plugin_host_iface *host,
                             struct xrt_conversion_plugin_iface **out_iface,
                             uint32_t *out_plugin_api_version);

namespace {

using clk = std::chrono::steady_clock;

template <typename F>
bool
wait_until(F f, int ms)
{
	const auto end = clk::now() + std::chrono::milliseconds(ms);
	while (clk::now() < end) {
		if (f()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return f();
}

void
make_pair(int *a, int *b)
{
	int sv[2];
	REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	*a = sv[0];
	*b = sv[1];
	conv_link_socket_prepare(*a);
	conv_link_socket_prepare(*b);
}

/*
 *
 * The core's CPU allocator (what `:conversion` installs in v1).
 *
 */

bool
cpu_alloc(void *, const conv_image_request *req, xrt_conv_image *out)
{
	uint32_t bpp = conv_link_format_bpp(req->format);
	bpp = bpp != 0 ? bpp : 4;
	const uint64_t size = (uint64_t)req->width * req->height * bpp * (req->array_layers ? req->array_layers : 1);
	void *p = std::calloc(1, (size_t)size);
	if (p == nullptr) {
		return false;
	}
	static std::atomic<uint64_t> key{1};
	std::memset(out, 0, sizeof(*out));
	out->memory_kind = XRT_CONV_MEM_CPU;
	out->cpu_ptr = p;
	out->byte_size = size;
	out->width = req->width;
	out->height = req->height;
	out->format = req->format;
	out->row_stride = req->width * bpp;
	out->import_key = key++;
	return true;
}

void
cpu_free(void *, xrt_conv_image *img)
{
	std::free(img->cpu_ptr);
	img->cpu_ptr = nullptr;
}

/*
 *
 * The sim provider, as `:conversion` loads it (ENABLE=1 is the
 * debug.xrt.DXR_CONV_SIM_CONVERSION_ENABLE property there).
 *
 */

std::map<std::string, std::string> g_settings;

bool
host_get_setting(const char *key, char *buf, uint32_t buf_size)
{
	auto it = g_settings.find(key);
	if (it == g_settings.end() || buf_size == 0) {
		return false;
	}
	std::snprintf(buf, buf_size, "%s", it->second.c_str());
	return true;
}

xrt_conversion_plugin_host_iface g_host;

struct Fixture
{
	conv_core *core = nullptr;
	conv_link_server *srv = nullptr;
	xrt_conversion_plugin_iface *iface = nullptr;
	xrt_conversion_plugin_instance *inst = nullptr;

	Fixture()
	{
		g_settings = {{"ENABLE", "1"}, {"LATENCY_MS", "0"}};
		std::memset(&g_host, 0, sizeof(g_host));
		g_host.struct_size = (uint32_t)sizeof(g_host);
		g_host.host_api_version = XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT;
		g_host.get_setting = host_get_setting;
		uint32_t abi = 0;
		REQUIRE(xrtConversionPluginNegotiate(XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT, &g_host, &iface,
		                                     &abi) == XRT_SUCCESS);
		REQUIRE(iface->probe(&inst) == XRT_SUCCESS);

		conv_core_config cfg{};
		cfg.alloc.alloc = cpu_alloc;
		cfg.alloc.free = cpu_free;
		cfg.rear_cap_m = -1.0f;
		cfg.tick_ms = 10;
		REQUIRE(conv_core_create(&cfg, &core) == XRT_SUCCESS);

		conv_provider_desc d{};
		d.id = "sim-conversion";
		d.probe_order = 250;
		d.enabled = true;
		d.iface = iface;
		d.inst = inst;
		REQUIRE(conv_core_add_provider(core, &d) >= 0);
		REQUIRE(wait_until([&] { return conv_core_discovery_settled(core); }, 3000));

		conv_link_server_config sc{};
		sc.core = core;
		sc.buffers = conv_link_buffer_shm_ops();
		sc.first_client_id = 1000;
		REQUIRE(conv_link_server_create(&sc, &srv) == XRT_SUCCESS);
	}
	~Fixture()
	{
		conv_link_server_destroy(&srv);
		conv_core_destroy(&core); // destroys the provider through its host
	}

	//! A connected client on a fresh socketpair served by the server.
	conv_link_client *
	connect()
	{
		int a = -1, b = -1;
		make_pair(&a, &b);
		REQUIRE(conv_link_server_serve(srv, b) == XRT_SUCCESS);
		conv_link_client *cl = nullptr;
		REQUIRE(conv_link_client_connect(a, conv_link_buffer_shm_ops(), &cl) == XRT_SUCCESS);
		return cl;
	}
};

//! An RGBA8 gradient in a fresh SHM buffer.
conv_link_buffer *
gradient(uint32_t w, uint32_t h, conv_link_image *img)
{
	std::memset(img, 0, sizeof(*img));
	img->width = w;
	img->height = h;
	img->format = XRT_CONV_FMT_RGBA8_UNORM;
	const conv_link_buffer_ops *ops = conv_link_buffer_shm_ops();
	conv_link_buffer *buf = nullptr;
	REQUIRE(ops->alloc(img, &buf));
	uint8_t *p = nullptr;
	uint32_t stride = 0;
	REQUIRE(ops->lock(buf, true, &p, &stride));
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint8_t *px = p + y * stride + x * 4;
			px[0] = (uint8_t)(x * 255 / (w - 1));
			px[1] = (uint8_t)(y * 255 / (h - 1));
			px[2] = 128;
			px[3] = 255;
		}
	}
	ops->unlock(buf);
	return buf;
}

} // namespace


TEST_CASE("conv_link wire: framing, descriptors, zero-extension", "[conv_link]")
{
	int a = -1, b = -1;
	make_pair(&a, &b);

	SECTION("payload + two descriptors arrive in order; a short payload is zero-extended")
	{
		int p[2];
		REQUIRE(pipe(p) == 0);
		int fds[2] = {p[0], p[1]};
		const uint32_t small[2] = {8, CONV_LINK_VERSION_CURRENT};
		REQUIRE(conv_link_send(a, CONV_LINK_MSG_TASK_DESC, 7, 0, small, sizeof(small), fds, 2));
		close(p[0]);
		close(p[1]);

		conv_link_frame fr{};
		conv_link_task_req req;
		std::memset(&req, 0xab, sizeof(req));
		int got[CONV_LINK_MAX_FDS];
		uint32_t n = 0;
		REQUIRE(conv_link_recv(b, &fr, &req, sizeof(req), got, CONV_LINK_MAX_FDS, &n));
		CHECK(fr.type == CONV_LINK_MSG_TASK_DESC);
		CHECK(fr.request_id == 7);
		CHECK(fr.payload_bytes == sizeof(small));
		CHECK(req.struct_size == 8);
		CHECK(req.task == 0); // appended tail reads as 0 (rule 2)
		REQUIRE(n == 2);
		// The pair still works across the passed copies.
		REQUIRE(write(got[1], "x", 1) == 1);
		char c = 0;
		REQUIRE(read(got[0], &c, 1) == 1);
		CHECK(c == 'x');
		close(got[0]);
		close(got[1]);
	}

	SECTION("a bad magic is refused")
	{
		conv_link_frame bad{};
		bad.magic = 0x12345678u;
		REQUIRE(send(a, &bad, sizeof(bad), 0) == (ssize_t)sizeof(bad));
		conv_link_frame fr{};
		CHECK_FALSE(conv_link_recv(b, &fr, nullptr, 0, nullptr, 0, nullptr));
	}

	SECTION("EOF is a failed recv, not a frame")
	{
		close(a);
		a = -1;
		conv_link_frame fr{};
		CHECK_FALSE(conv_link_recv(b, &fr, nullptr, 0, nullptr, 0, nullptr));
	}

	SECTION("bpp of the carried formats")
	{
		CHECK(conv_link_format_bpp(XRT_CONV_FMT_RGBA8_UNORM) == 4);
		CHECK(conv_link_format_bpp(XRT_CONV_FMT_R32_FLOAT) == 4);
		CHECK(conv_link_format_bpp(XRT_CONV_FMT_R16_FLOAT) == 2);
		CHECK(conv_link_format_bpp(XRT_CONV_FMT_NV12) == 0);
	}

	if (a >= 0) {
		close(a);
	}
	close(b);
}

TEST_CASE("conv_link: a stream through the sim provider and back", "[conv_link]")
{
	Fixture fx;
	conv_link_client *cl = fx.connect();

	conv_link_hello hello{};
	conv_link_client_hello_reply(cl, &hello);
	CHECK(hello.client_id == 1000);
	CHECK(hello.buffer_kind == CONV_LINK_BUFFER_SHM);

	xrt_conv_wire_task_desc td{};
	REQUIRE(conv_link_client_task_desc(cl, XRT_CONV_TASK_VIEWS_MONO, &td) == XRT_SUCCESS);
	CHECK(td.task == XRT_CONV_TASK_VIEWS_MONO);
	CHECK(td.state != XRT_CONV_STATE_UNKNOWN);
	CHECK(td.state != XRT_CONV_STATE_ABSENT);

	uint32_t prev = 0, state = 0;
	REQUIRE(conv_link_client_warm(cl, XRT_CONV_TASK_VIEWS_MONO, &prev, &state) == XRT_SUCCESS);
	REQUIRE(wait_until(
	    [&] {
		    xrt_conv_wire_task_desc d{};
		    return conv_link_client_task_desc(cl, XRT_CONV_TASK_VIEWS_MONO, &d) == XRT_SUCCESS &&
		           d.state == XRT_CONV_STATE_READY;
	    },
	    5000));

	xrt_conv_wire_stream_desc sd{};
	sd.struct_size = (uint32_t)sizeof(sd);
	sd.family_version = XRT_CONV_WIRE_FAMILY_VERSION_CURRENT;
	sd.task = XRT_CONV_TASK_VIEWS_MONO;
	sd.input_kind = XRT_CONV_INPUT_MONO;
	sd.outputs = XRT_CONV_OUT_VIEWS;
	sd.content_hint = XRT_CONV_CONTENT_VIDEO;
	sd.view_count = 2;
	sd.views_layout = XRT_CONV_VIEWS_ROW;
	xrt_conv_wire_stream_created created{};
	REQUIRE(conv_link_client_stream_create(cl, &sd, &created) == XRT_SUCCESS);
	REQUIRE(created.stream_id != 0);
	CHECK(created.view_count == 2);

	const uint32_t W = 64, H = 32;
	conv_link_image img{};
	conv_link_buffer *in = gradient(W, H, &img);

	conv_link_submit sub{};
	sub.stream_id = created.stream_id;
	sub.image = img;
	sub.source_time = 1;

	conv_link_result res{};
	conv_link_buffer *out = nullptr;
	REQUIRE(wait_until(
	    [&] {
		    uint64_t fid = 0;
		    sub.source_time++;
		    const xrt_result_t s = conv_link_client_submit(cl, &sub, in, -1, &fid);
		    if (s != XRT_SUCCESS) {
			    return false;
		    }
		    return conv_link_client_acquire(cl, created.stream_id, false, &res, &out) == XRT_SUCCESS;
	    },
	    5000));

	CHECK(res.written == XRT_CONV_OUT_VIEWS);
	CHECK(res.view_count == 2);
	CHECK(res.views_layout == XRT_CONV_VIEWS_ROW);
	CHECK(res.export_generation == 1);
	CHECK(res.image.height == H);
	CHECK(res.image.width == W * 2); // two views side by side
	CHECK(conv_link_format_bpp(res.image.format) == 4);
	REQUIRE(out != nullptr);

	// The result is in the buffer the client received: real pixels, not zeros.
	{
		const conv_link_buffer_ops *ops = conv_link_buffer_shm_ops();
		uint8_t *p = nullptr;
		uint32_t stride = 0;
		REQUIRE(ops->lock(out, false, &p, &stride));
		uint64_t sum = 0;
		for (uint32_t y = 0; y < res.image.height; y++) {
			for (uint32_t x = 0; x < res.image.width * 4; x++) {
				sum += p[y * stride + x];
			}
		}
		ops->unlock(out);
		CHECK(sum > 0);
	}

	SECTION("a newer-only acquire with nothing new says so; the same buffer is reused")
	{
		conv_link_buffer *first = out;
		// Drain: acquire once newer-than, then nothing newer.
		(void)conv_link_client_acquire(cl, created.stream_id, true, &res, &out);
		CHECK(conv_link_client_acquire(cl, created.stream_id, true, &res, &out) ==
		      XRT_ERROR_NO_IMAGE_AVAILABLE);

		uint64_t fid = 0;
		sub.source_time += 100;
		REQUIRE(conv_link_client_submit(cl, &sub, in, -1, &fid) == XRT_SUCCESS);
		REQUIRE(wait_until(
		    [&] { return conv_link_client_acquire(cl, created.stream_id, true, &res, &out) == XRT_SUCCESS; },
		    5000));
		CHECK(res.export_generation == 1); // same extent: no new buffer crossed
		CHECK(out == first);
	}

	SECTION("another connection cannot touch this stream")
	{
		conv_link_client *other = fx.connect();
		conv_link_hello h2{};
		conv_link_client_hello_reply(other, &h2);
		CHECK(h2.client_id == 1001);
		CHECK(conv_link_client_stream_destroy(other, created.stream_id) == XRT_ERROR_OUTPUT_REQUEST_FAILURE);
		CHECK(conv_link_client_acquire(other, created.stream_id, false, &res, &out) ==
		      XRT_ERROR_OUTPUT_REQUEST_FAILURE);
		conv_link_client_destroy(&other);
		// Ours still works.
		uint64_t fid = 0;
		sub.source_time += 100;
		CHECK(conv_link_client_submit(cl, &sub, in, -1, &fid) == XRT_SUCCESS);
	}

	SECTION("a sync_fd is waited for; one that never signals drops the frame")
	{
		int p[2];
		REQUIRE(pipe(p) == 0);
		uint64_t fid = 0;
		// Not readable yet: the server's 100 ms wait times out.
		CHECK(conv_link_client_submit(cl, &sub, in, p[0], &fid) == XRT_TIMEOUT);
		// Readable: accepted.
		REQUIRE(write(p[1], "s", 1) == 1);
		CHECK(conv_link_client_submit(cl, &sub, in, p[0], &fid) == XRT_SUCCESS);
		close(p[0]);
		close(p[1]);
	}

	SECTION("a disconnect drops the connection's streams from the core")
	{
		const uint64_t sid = created.stream_id;
		conv_link_client_destroy(&cl);
		REQUIRE(wait_until([&] { return conv_link_server_connection_count(fx.srv) == 0; }, 3000));
		conv_stream_stats st{};
		CHECK(wait_until([&] { return conv_core_stream_get_stats(fx.core, sid, &st) != XRT_SUCCESS; }, 3000));
	}

	conv_link_buffer_shm_ops()->release(in);
	if (cl != nullptr) {
		CHECK(conv_link_client_stream_destroy(cl, created.stream_id) == XRT_SUCCESS);
		conv_link_client_destroy(&cl);
	}
}

TEST_CASE("conv_link: a client of another major version is refused", "[conv_link]")
{
	Fixture fx;
	int a = -1, b = -1;
	make_pair(&a, &b);
	REQUIRE(conv_link_server_serve(fx.srv, b) == XRT_SUCCESS);

	conv_link_hello h{};
	h.struct_size = (uint32_t)sizeof(h);
	h.wire_version = 0x00020000u;
	h.buffer_kind = CONV_LINK_BUFFER_SHM;
	REQUIRE(conv_link_send(a, CONV_LINK_MSG_HELLO, 1, 0, &h, sizeof(h), nullptr, 0));
	conv_link_frame fr{};
	conv_link_hello rep{};
	REQUIRE(conv_link_recv(a, &fr, &rep, sizeof(rep), nullptr, 0, nullptr));
	CHECK(fr.type == (CONV_LINK_MSG_HELLO | CONV_LINK_MSG_REPLY_BIT));
	CHECK(rep.buffer_kind == 0);
	CHECK(rep.client_id == 0);
	// ... and the server hangs up.
	CHECK_FALSE(conv_link_recv(a, &fr, &rep, sizeof(rep), nullptr, 0, nullptr));
	close(a);

	SECTION("a request before HELLO closes the connection")
	{
		int c = -1, d = -1;
		make_pair(&c, &d);
		REQUIRE(conv_link_server_serve(fx.srv, d) == XRT_SUCCESS);
		conv_link_task_req t{};
		t.struct_size = (uint32_t)sizeof(t);
		REQUIRE(conv_link_send(c, CONV_LINK_MSG_TASK_DESC, 1, 0, &t, sizeof(t), nullptr, 0));
		CHECK_FALSE(conv_link_recv(c, &fr, nullptr, 0, nullptr, 0, nullptr));
		close(c);
	}
}
