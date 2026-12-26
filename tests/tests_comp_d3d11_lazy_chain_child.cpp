// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3129: the lazy present chain's opaque chain lives in a child window
 *         that goes away with it.
 *
 * DWM keeps showing the last frame of a released HWND flip chain for as long as
 * its window lives, so an opaque chain on the app's own window leaves that frame
 * under every transparent pixel of the composed chain that replaces it. No test
 * can see DWM's output without a visible window; what is pinned here is the
 * window side of the fix, on the real target (WARP device, real swapchains, an
 * app window that is never shown):
 *
 * - the opaque chain is bound to a child, never to the app's window, in every
 *   round of switches, and the child is gone once the chain is retired;
 * - the child is there until then (make before break), covers the client area
 *   also after a resize, and is disabled (input stays with the app's window);
 * - none of it needs the app's window thread: that thread does not pump
 *   messages while the switches and the teardown run, as in an app whose window
 *   thread is itself waiting for the runtime.
 *
 * SKIPs without a D3D11 device or without DirectComposition.
 */

#include "catch_amalgamated.hpp"

#include "d3d11/comp_d3d11_target.h"
#include "util/comp_child_window_win.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kWaitMs = 5000;

//! The app's window, never shown, on a thread that pumps messages or does not.
struct AppWindow
{
	std::atomic<HWND> hwnd{nullptr};
	std::atomic<bool> ready{false};
	std::atomic<bool> blocked{false};
	std::atomic<bool> quit{false};
	std::thread thread;

	AppWindow(int w, int h)
	{
		thread = std::thread([this, w, h] {
			hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP,
			                       0, 0, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			ready = true;
			while (!quit) {
				MSG msg;
				while (!blocked && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
					DispatchMessageW(&msg);
				}
				Sleep(1);
			}
			DestroyWindow(hwnd);
		});
		while (!ready) {
			Sleep(1);
		}
	}

	~AppWindow()
	{
		blocked = false;
		quit = true;
		thread.join();
	}

	HWND
	child() const
	{
		return FindWindowExW(hwnd, nullptr, L"DisplayXRChildPresentWindow", nullptr);
	}
};

template <typename F>
bool
wait_for(F cond)
{
	for (int i = 0; i < kWaitMs; i++) {
		if (cond()) {
			return true;
		}
		Sleep(1);
	}
	return false;
}

bool
client_size_is(HWND hwnd, LONG w, LONG h)
{
	RECT rc = {};
	return GetClientRect(hwnd, &rc) && rc.right == w && rc.bottom == h;
}

struct Device
{
	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> ctx;
	ComPtr<IDXGIFactory4> factory;

	bool
	init()
	{
		if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		                             nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
			return false;
		}
		ComPtr<IDXGIDevice> dxgi;
		ComPtr<IDXGIAdapter> adapter;
		return SUCCEEDED(dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
		       SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory)));
	}

	struct comp_d3d11_target *
	target(HWND hwnd, uint32_t w, uint32_t h, bool transparent)
	{
		struct comp_d3d11_target *t = nullptr;
		(void)comp_d3d11_target_create(nullptr, hwnd, dev.Get(), ctx.Get(), factory.Get(), w, h, transparent,
		                               &t);
		return t;
	}
};

bool
present(struct comp_d3d11_target *t)
{
	uint32_t index = 0;
	return comp_d3d11_target_acquire(t, &index) == XRT_SUCCESS && comp_d3d11_target_present(t, 1) == XRT_SUCCESS;
}

//! As the hub does: ask once per frame, present on whatever chain is there.
enum comp_d3d11_target_chain_result
switch_chain(struct comp_d3d11_target *t, bool composed)
{
	enum comp_d3d11_target_chain_result r = COMP_D3D11_TARGET_CHAIN_BUSY;
	(void)wait_for([&] {
		r = comp_d3d11_target_set_composed(t, composed);
		if (r == COMP_D3D11_TARGET_CHAIN_BUSY) {
			(void)present(t);
		}
		return r != COMP_D3D11_TARGET_CHAIN_BUSY;
	});
	return r;
}

} // namespace

TEST_CASE("lazy chain child: every opaque chain has its own child, gone when the chain is retired")
{
	Device d;
	if (!d.init()) {
		SKIP("no D3D11 device");
	}
	AppWindow app(320, 200);
	REQUIRE(app.hwnd.load() != nullptr);
	struct comp_d3d11_target *t = d.target(app.hwnd, 320, 200, /*transparent=*/true);
	if (t == nullptr) {
		SKIP("no DirectComposition swapchain on this machine");
	}
	REQUIRE(comp_d3d11_target_is_composed(t));
	REQUIRE(app.child() == nullptr);
	REQUIRE(present(t));

	LONG w = 320, h = 200;
	for (int round = 0; round < 3; round++) {
		INFO("round " << round);
		app.blocked = true;
		REQUIRE(switch_chain(t, false) == COMP_D3D11_TARGET_CHAIN_SWITCHED);
		HWND child = app.child();
		REQUIRE(child != nullptr);
		CHECK(GetParent(child) == app.hwnd.load());
		CHECK_FALSE(IsWindowEnabled(child));
		CHECK((GetWindowLongW(child, GWL_STYLE) & WS_VISIBLE) != 0);
		CHECK(wait_for([&] { return client_size_is(child, w, h); }));
		REQUIRE(present(t));

		// The app's window changes size on the opaque chain.
		app.blocked = false;
		w += 40;
		h += 24;
		REQUIRE(SetWindowPos(app.hwnd, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
		REQUIRE(comp_d3d11_target_resize(t, (uint32_t)w, (uint32_t)h) == XRT_SUCCESS);
		CHECK(wait_for([&] { return client_size_is(child, w, h); }));
		REQUIRE(present(t));

		app.blocked = true;
		REQUIRE(switch_chain(t, true) == COMP_D3D11_TARGET_CHAIN_SWITCHED);
		// Make before break: the new chain has not presented yet.
		CHECK(IsWindow(child));
		CHECK(wait_for([&] {
			REQUIRE(present(t));
			return !IsWindow(child);
		}));
		CHECK(app.child() == nullptr);
	}

	// Teardown on the opaque chain, with the app's thread still not pumping.
	REQUIRE(switch_chain(t, false) == COMP_D3D11_TARGET_CHAIN_SWITCHED);
	REQUIRE(present(t));
	comp_d3d11_target_destroy(&t);
	CHECK(t == nullptr);
	CHECK(wait_for([&] { return app.child() == nullptr; }));
}

TEST_CASE("lazy chain child: a resize between the switch and the first present retires the child too")
{
	Device d;
	if (!d.init()) {
		SKIP("no D3D11 device");
	}
	AppWindow app(320, 200);
	struct comp_d3d11_target *t = d.target(app.hwnd, 320, 200, /*transparent=*/true);
	if (t == nullptr) {
		SKIP("no DirectComposition swapchain on this machine");
	}
	app.blocked = true;
	REQUIRE(switch_chain(t, false) == COMP_D3D11_TARGET_CHAIN_SWITCHED);
	REQUIRE(present(t));
	REQUIRE(wait_for([&] {
		REQUIRE(present(t));
		return comp_d3d11_target_set_composed(t, true) == COMP_D3D11_TARGET_CHAIN_SWITCHED;
	}));
	REQUIRE(comp_d3d11_target_resize(t, 340, 210) == XRT_SUCCESS);
	CHECK(wait_for([&] { return app.child() == nullptr; }));
	comp_d3d11_target_destroy(&t);
}

TEST_CASE("lazy chain child: a target created opaque is on the app's window and never switches")
{
	Device d;
	if (!d.init()) {
		SKIP("no D3D11 device");
	}
	AppWindow app(320, 200);
	struct comp_d3d11_target *t = d.target(app.hwnd, 320, 200, /*transparent=*/false);
	if (t == nullptr) {
		SKIP("no HWND swapchain on this machine");
	}
	CHECK_FALSE(comp_d3d11_target_is_composed(t));
	CHECK(app.child() == nullptr);
	CHECK(comp_d3d11_target_set_composed(t, true) == COMP_D3D11_TARGET_CHAIN_FAILED);
	CHECK_FALSE(comp_d3d11_target_is_composed(t));
	CHECK(present(t));
	comp_d3d11_target_destroy(&t);
}

TEST_CASE("child window: present-only takes the given size while the parent has no client area")
{
	AppWindow app(0, 0);
	app.blocked = true;
	struct comp_child_window_win *c = comp_child_window_win_create_present_only(app.hwnd, 320, 200);
	REQUIRE(c != nullptr);
	REQUIRE(wait_for([&] { return comp_child_window_win_poll(c) != COMP_CHILD_WINDOW_WIN_PENDING; }));
	REQUIRE(comp_child_window_win_poll(c) == COMP_CHILD_WINDOW_WIN_READY);
	HWND child = static_cast<HWND>(comp_child_window_win_hwnd(c));
	CHECK(client_size_is(child, 320, 200));
	comp_child_window_win_destroy(&c, "test");
	CHECK(c == nullptr);
	CHECK(wait_for([&] { return !IsWindow(child); }));
}

TEST_CASE("child window: present-only destroyed before it is ready leaves no window")
{
	AppWindow app(320, 200);
	app.blocked = true;
	for (int i = 0; i < 50; i++) {
		struct comp_child_window_win *c = comp_child_window_win_create_present_only(app.hwnd, 320, 200);
		REQUIRE(c != nullptr);
		comp_child_window_win_destroy(&c, "test");
	}
	// Long enough for a late creation to show up, then all of them must go.
	Sleep(200);
	CHECK(wait_for([&] { return app.child() == nullptr; }));
}

TEST_CASE("child window: a parent that does not exist is a failure, not a wait")
{
	struct comp_child_window_win *c =
	    comp_child_window_win_create_present_only(reinterpret_cast<HWND>((intptr_t)0x7ffffff0), 320, 200);
	REQUIRE(c != nullptr);
	CHECK(wait_for([&] { return comp_child_window_win_poll(c) == COMP_CHILD_WINDOW_WIN_FAILED; }));
	comp_child_window_win_destroy(&c, "test");
	CHECK(comp_child_window_win_poll(nullptr) == COMP_CHILD_WINDOW_WIN_FAILED);
}
