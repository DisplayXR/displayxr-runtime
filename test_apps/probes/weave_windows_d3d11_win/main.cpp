// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Several woven windows from ONE process and ONE session (XR_DXR_weave v27
 *         window objects, ADR-067, #3059): a scripted, self-checking client.
 *
 * Each window has its own XrWeaveWindowDXR, submit, output and present. Its picture:
 * left view white, right view black, and in both views a coloured patch with the
 * window's number over a patch whose colour names the script's step. What a window
 * shows is read back, so another window's output or an old one is an error. A
 * window that was not woven shows one flat view (the left one).
 *
 * The script, the expectations and the log are in weave_windows_scenario.h; this file
 * is the Windows, D3D11 and OpenXR half. README.md has the scenarios and exit codes.
 */

#include "weave_windows_scenario.h"

#include "xr_session.h" // of weave_rpc_probe_d3d11_win: the same present-owner session
#include "logging.h"

#include <d3d11_4.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cmath>
#include <memory>

using Microsoft::WRL::ComPtr;

static_assert(ww::kMaxObjects == XR_WEAVE_MAX_WINDOWS_DXR, "the limit scenario counts on this");
static_assert((int)ww::State::Woven == XR_WEAVE_WINDOW_STATE_WOVEN_DXR, "state values");
static_assert((int)ww::State::Hidden == XR_WEAVE_WINDOW_STATE_FLAT_HIDDEN_DXR, "state values");
static_assert((int)ww::State::NoScreen == XR_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN_DXR, "state values");
static_assert((int)ww::State::NotReady == XR_WEAVE_WINDOW_STATE_FLAT_NOT_READY_DXR, "state values");
static_assert((int)ww::State::Budget == XR_WEAVE_WINDOW_STATE_FLAT_BUDGET_DXR, "state values");
static_assert((int)ww::State::Gone == XR_WEAVE_WINDOW_STATE_FLAT_GONE_DXR, "state values");
static_assert((int)ww::State::Empty == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR, "state values");

static bool g_quit = false;

static double
NowMs()
{
	static LARGE_INTEGER freq = {}, start = {};
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	if (freq.QuadPart == 0) {
		QueryPerformanceFrequency(&freq);
		start = t;
	}
	return (double)(t.QuadPart - start.QuadPart) * 1000.0 / (double)freq.QuadPart;
}

static LRESULT CALLBACK
WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CLOSE: g_quit = true; return 0; // the script closes windows itself
	case WM_KEYDOWN:
		if (wp == VK_ESCAPE) {
			g_quit = true;
		}
		return 0;
	case WM_ERASEBKGND: return 1;
	default: return DefWindowProcW(hwnd, msg, wp, lp);
	}
}

static void
PumpMessages()
{
	MSG msg;
	while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
}

//! The work area of monitor @p index (0 = primary, else 1.. as Windows lists them).
static bool
MonitorWorkArea(int index, ww::Rect *out)
{
	std::vector<HMONITOR> all;
	EnumDisplayMonitors(
	    nullptr, nullptr,
	    [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
		    ((std::vector<HMONITOR> *)p)->push_back(m);
		    return TRUE;
	    },
	    (LPARAM)&all);
	if (index > (int)all.size()) {
		return false;
	}
	HMONITOR mon = index == 0 ? MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY) : all[(size_t)index - 1];
	MONITORINFO mi = {sizeof(mi)};
	if (!GetMonitorInfoW(mon, &mi)) {
		return false;
	}
	*out = {mi.rcWork.left, mi.rcWork.top, mi.rcWork.right - mi.rcWork.left, mi.rcWork.bottom - mi.rcWork.top};
	return true;
}


/*
 *
 * The client.
 *
 */

struct Window
{
	HWND hwnd = nullptr;
	ComPtr<IDXGISwapChain1> chain;
	uint32_t w = 0, h = 0; //!< Client size; the last one while minimised.
	ww::Areas areas = ww::Areas::Normal;

	XrWeaveWindowDXR object = XR_NULL_HANDLE;
	XrWeaveWindowDXR destroyed = XR_NULL_HANDLE; //!< For the use-after-destroy check.
	bool implicit = false;                       //!< Fallback: the session's bound window.

	// Side-by-side input, window sized, the 3D area at its own place.
	ComPtr<ID3D11Texture2D> in_tex;
	ComPtr<ID3D11RenderTargetView> in_rtv;
	ComPtr<IDXGIKeyedMutex> in_mutex;
	HANDLE in_handle = nullptr;
	uint32_t in_w = 0, in_h = 0;
	int painted_epoch = -1;
	ww::Areas painted_areas = ww::Areas::Normal;

	// The woven output. Kept while the window is flat (the runtime hands the handles
	// out once per allocation, not again after a flat spell), but not shown then.
	ComPtr<ID3D11Texture2D> out_tex;
	ComPtr<ID3D11Fence> out_fence;
	uint32_t out_w = 0, out_h = 0;
};

class Client : public ww::Host
{
public:
	XrSessionManager xr;
	ww::Director *director = nullptr;
	std::string lost; //!< Why the run cannot go on; empty = it can.

	~Client() override
	{
		for (Window &w : win_) {
			CloseOs(w);
			if (w.in_handle != nullptr) {
				CloseHandle(w.in_handle);
			}
		}
	}

	bool
	CreateDevice(LUID luid)
	{
		ComPtr<IDXGIFactory4> factory;
		ComPtr<IDXGIAdapter> adapter;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
		    FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) {
			LOG_ERROR("the runtime's adapter was not found");
			return false;
		}
		ComPtr<ID3D11Device> dev;
		ComPtr<ID3D11DeviceContext> ctx;
		const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
		HRESULT hr =
		    D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		                      &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
		if (FAILED(hr) || FAILED(dev.As(&device_)) || FAILED(ctx.As(&context_)) ||
		    FAILED(factory.As(&factory_))) {
			LOG_ERROR("no D3D11.4 device: 0x%08lx", hr);
			return false;
		}
		return true;
	}

	bool
	CreateXrSession()
	{
		if (!CreateSession(xr, device_.Get(), win_[0].hwnd)) {
			return false;
		}
		if (g_weaveSpecVersion >= 27) {
			xrGetInstanceProcAddr(xr.instance, "xrCreateWeaveWindowDXR", (PFN_xrVoidFunction *)&create_);
			xrGetInstanceProcAddr(xr.instance, "xrDestroyWeaveWindowDXR", (PFN_xrVoidFunction *)&destroy_);
			xrGetInstanceProcAddr(xr.instance, "xrWeaveWindowSetScreenFlatRegionsDXR",
			                      (PFN_xrVoidFunction *)&set_flat_);
		}
		return true;
	}


	/*
	 * ww::Host.
	 */

	bool
	OpenWindow(int i, ww::Rect r) override
	{
		Window &w = win_[i];
		if (w.hwnd != nullptr) {
			Place(i, r); // window 1 is open already: the session needed it
		} else {
			static const wchar_t *const cls = L"DXRWeaveWindows";
			static bool registered = false;
			if (!registered) {
				WNDCLASSEXW wc = {sizeof(wc)};
				wc.lpfnWndProc = WndProc;
				wc.hInstance = GetModuleHandleW(nullptr);
				wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
				wc.lpszClassName = cls;
				registered = RegisterClassExW(&wc) != 0;
			}
			wchar_t title[64];
			swprintf_s(title, L"Weave window %d", i + 1);
			// Topmost: nothing but its siblings may cover a window under test.
			w.hwnd = CreateWindowExW(WS_EX_TOPMOST, cls, title, WS_OVERLAPPEDWINDOW, r.x, r.y, r.w, r.h,
			                         nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			if (w.hwnd == nullptr) {
				LOG_ERROR("CreateWindowEx failed: %lu", GetLastError());
				return false;
			}
			ShowWindow(w.hwnd, SW_SHOWNOACTIVATE);
		}
		w.areas = ww::Areas::Normal;
		ReadClientSize(w);
		if (w.chain) {
			return true;
		}
		DXGI_SWAP_CHAIN_DESC1 sd = {};
		sd.Width = w.w;
		sd.Height = w.h;
		sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sd.SampleDesc.Count = 1;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = 2;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		HRESULT hr = factory_->CreateSwapChainForHwnd(device_.Get(), w.hwnd, &sd, nullptr, nullptr, &w.chain);
		if (FAILED(hr)) {
			LOG_ERROR("CreateSwapChainForHwnd failed: 0x%08lx", hr);
			return false;
		}
		return true;
	}

	void
	CloseWindow(int i) override
	{
		CloseOs(win_[i]);
		PumpMessages();
	}

	ww::Create
	CreateObject(int i) override
	{
		if (create_ == nullptr || destroy_ == nullptr || set_flat_ == nullptr) {
			LOG_INFO("this runtime has XR_DXR_weave v%u: no window objects", g_weaveSpecVersion);
			return ww::Create::Unsupported;
		}
		XrWeaveWindowCreateInfoDXR ci = {XR_TYPE_WEAVE_WINDOW_CREATE_INFO_DXR};
		ci.windowHandle = (void *)win_[i].hwnd;
		const XrResult r = create_(xr.session, &ci, &win_[i].object);
		LogXrResult("xrCreateWeaveWindowDXR", r);
		switch (r) {
		case XR_SUCCESS: return ww::Create::Ok;
		case XR_ERROR_FEATURE_UNSUPPORTED: win_[i].object = XR_NULL_HANDLE; return ww::Create::Unsupported;
		case XR_ERROR_LIMIT_REACHED: win_[i].object = XR_NULL_HANDLE; return ww::Create::Limit;
		default:
			win_[i].object = XR_NULL_HANDLE;
			NoteResult(r);
			return ww::Create::Error;
		}
	}

	void
	DestroyObject(int i) override
	{
		Window &w = win_[i];
		LogXrResult("xrDestroyWeaveWindowDXR", destroy_(w.object));
		w.destroyed = w.object;
		w.object = XR_NULL_HANDLE;
		DropOutput(w);
	}

	bool
	DestroyedObjectIsRefused(int i) override
	{
		Window &w = win_[i];
		XrWeaveWindowDXR live = w.object;
		w.object = w.destroyed;
		XrWeaveOutputDXR out = {XR_TYPE_WEAVE_OUTPUT_DXR};
		XrWeaveOutputWindowStateDXR st = {XR_TYPE_WEAVE_OUTPUT_WINDOW_STATE_DXR};
		const XrResult r = Submit(w, &out, &st);
		w.object = live;
		LogXrResult("xrWeaveSubmitDXR for a destroyed window", r);
		return r == XR_ERROR_HANDLE_INVALID;
	}

	bool
	BindImplicit(int i) override
	{
		const XrResult r = g_pfnWeaveBindWindow(xr.session, (void *)win_[i].hwnd);
		LogXrResult("xrWeaveBindWindowDXR", r);
		win_[i].implicit = XR_SUCCEEDED(r);
		return win_[i].implicit;
	}

	void
	Place(int i, ww::Rect r) override
	{
		SetWindowPos(win_[i].hwnd, nullptr, r.x, r.y, r.w, r.h, SWP_NOZORDER | SWP_NOACTIVATE);
	}
	void
	Raise(int i) override
	{
		SetWindowPos(win_[i].hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	void
	Minimise(int i) override
	{
		ShowWindow(win_[i].hwnd, SW_SHOWMINNOACTIVE);
	}
	void
	Restore(int i) override
	{
		ShowWindow(win_[i].hwnd, SW_SHOWNOACTIVATE);
	}
	void
	SetAreas(int i, ww::Areas areas) override
	{
		win_[i].areas = areas;
	}

	bool
	SetScreenFlat(int i, bool on) override
	{
		Window &w = win_[i];
		POINT o = {0, 0};
		ClientToScreen(w.hwnd, &o);
		XrRect2Di upper = {{o.x, o.y}, {(int32_t)w.w, (int32_t)w.h / 2}};
		const uint32_t n = on ? 1 : 0;
		XrResult r = XR_SUCCESS;
		if (w.object != XR_NULL_HANDLE) {
			r = set_flat_(w.object, n, on ? &upper : nullptr);
		} else if (w.implicit && g_pfnWeaveSetScreenFlat != nullptr) {
			r = g_pfnWeaveSetScreenFlat(xr.session, n, on ? &upper : nullptr);
		}
		LogXrResult("screen flat regions", r);
		return r == XR_SUCCESS;
	}

	void
	SetEpoch(int epoch) override
	{
		epoch_ = epoch;
	}


	/*
	 * One frame of every window.
	 */

	void
	Frame()
	{
		for (int i = 0; i < ww::kMaxWindows && lost.empty(); i++) {
			Window &w = win_[i];
			if (w.hwnd != nullptr || w.object != XR_NULL_HANDLE) {
				FrameWindow(i, w);
			}
		}
	}

private:
	static void
	CloseOs(Window &w)
	{
		w.chain.Reset();
		if (w.hwnd != nullptr) {
			DestroyWindow(w.hwnd);
			w.hwnd = nullptr;
		}
		w.implicit = false;
	}

	static void
	DropOutput(Window &w)
	{
		w.out_tex.Reset();
		w.out_fence.Reset();
		w.out_w = w.out_h = 0;
	}

	static void
	ReadClientSize(Window &w)
	{
		RECT rc = {};
		if (w.hwnd != nullptr && !IsIconic(w.hwnd) && GetClientRect(w.hwnd, &rc) && rc.right > 0 &&
		    rc.bottom > 0) {
			w.w = (uint32_t)rc.right;
			w.h = (uint32_t)rc.bottom;
		}
	}

	//! The window's one 3D area; the rest is page.
	static XrRect2Di
	Area(const Window &w)
	{
		return {{(int32_t)w.w / 10, (int32_t)w.h / 10}, {(int32_t)(w.w * 8 / 10) & ~1, (int32_t)w.h * 8 / 10}};
	}

	void
	NoteResult(XrResult r)
	{
		if (r == XR_ERROR_SESSION_LOST || r == XR_ERROR_INSTANCE_LOST) {
			lost = "the session is lost";
		}
	}

	//! Paint the picture of window @p i, as eye @p eye sees it, into @p dst of @p rtv.
	void
	Paint(ID3D11RenderTargetView *rtv, XrRect2Di dst, int eye, int i, ww::Areas areas)
	{
		auto fill = [&](double x, double y, double fw, double fh, ww::Color c) {
			const float rgba[4] = {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, 1.0f};
			const double dw = dst.extent.width, dh = dst.extent.height;
			const D3D11_RECT r = {dst.offset.x + (LONG)lround(x * dw), dst.offset.y + (LONG)lround(y * dh),
			                      dst.offset.x + (LONG)lround((x + fw) * dw),
			                      dst.offset.y + (LONG)lround((y + fh) * dh)};
			context_->ClearView(rtv, rgba, &r, 1);
		};
		const ww::Color white = {255, 255, 255}, black = {0, 0, 0};
		// A declared 2D area has the same picture in both views.
		fill(0, 0, 1, 1, eye == 0 || areas == ww::Areas::FlatAll ? white : black);
		if (areas == ww::Areas::FlatStrip) {
			fill(0, 0, 1, 0.2, ww::IdColor(i));
		}
		fill(0.375, 0.25, 0.25, 0.25, ww::IdColor(i));
		fill(0.375, 0.50, 0.25, 0.25, ww::EpochColor(epoch_));

		// The number, as seven segments: top, top left, top right, middle, bottom left, bottom right, bottom.
		static const uint8_t digits[10] = {0x77, 0x24, 0x5d, 0x6d, 0x2e, 0x6b, 0x7b, 0x25, 0x7f, 0x6f};
		static const double seg[7][4] = {{.46, .28, .08, .02},  {.46, .28, .015, .10}, {.525, .28, .015, .10},
		                                 {.46, .365, .08, .02}, {.46, .37, .015, .10}, {.525, .37, .015, .10},
		                                 {.46, .45, .08, .02}};
		for (int s = 0; s < 7; s++) {
			if (digits[(i + 1) % 10] & (1 << s)) {
				fill(seg[s][0], seg[s][1], seg[s][2], seg[s][3], black);
			}
		}
	}

	//! The input texture at the window's size, painted when anything about it changed.
	bool
	PrepareInput(int i, Window &w)
	{
		if (w.in_w != w.w || w.in_h != w.h) {
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = w.w;
			td.Height = w.h;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			ComPtr<ID3D11Texture2D> tex;
			ComPtr<ID3D11RenderTargetView> rtv;
			ComPtr<IDXGIKeyedMutex> mutex;
			ComPtr<IDXGIResource1> res;
			HANDLE handle = nullptr;
			if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex)) ||
			    FAILED(device_->CreateRenderTargetView(tex.Get(), nullptr, &rtv)) ||
			    FAILED(tex.As(&mutex)) || FAILED(tex.As(&res)) ||
			    FAILED(res->CreateSharedHandle(
			        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))) {
				lost = "the input texture could not be created";
				return false;
			}
			// The old handle is closed after the new one exists, so the two values differ.
			if (w.in_handle != nullptr) {
				CloseHandle(w.in_handle);
			}
			w.in_tex = tex;
			w.in_rtv = rtv;
			w.in_mutex = mutex;
			w.in_handle = handle;
			w.in_w = w.w;
			w.in_h = w.h;
			w.painted_epoch = -1;
		}
		if (w.painted_epoch == epoch_ && w.painted_areas == w.areas) {
			return true;
		}
		if (w.in_mutex->AcquireSync(0, 1000) != S_OK) {
			LOG_ERROR("window %d: the input is still held by the service", i + 1);
			return false;
		}
		const float clear[4] = {0, 0, 0, 0};
		context_->ClearRenderTargetView(w.in_rtv.Get(), clear);
		const XrRect2Di a = Area(w);
		const int32_t half = a.extent.width / 2;
		for (int eye = 0; eye < 2; eye++) {
			Paint(w.in_rtv.Get(), {{a.offset.x + eye * half, a.offset.y}, {half, a.extent.height}}, eye, i,
			      w.areas);
		}
		context_->Flush();
		w.in_mutex->ReleaseSync(0);
		w.painted_epoch = epoch_;
		w.painted_areas = w.areas;
		return true;
	}

	XrResult
	Submit(Window &w, XrWeaveOutputDXR *out, XrWeaveOutputWindowStateDXR *st)
	{
		const XrRect2Di area = Area(w);
		XrWeaveSubmitInfoDXR in = {XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		in.inputTexture = (void *)w.in_handle;
		in.inputIsDxgi = XR_FALSE;
		in.rect = area; // not read: the rects below are
		in.firstChunk = XR_TRUE;

		XrWeaveSubmitRectsDXR rects = {XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
		rects.rectCount = w.areas == ww::Areas::None ? 0 : 1;
		rects.rects = &area;
		in.next = &rects;

		XrRect2Di flat_rect = area;
		XrWeaveSubmitFlatRegionsDXR flat = {XR_TYPE_WEAVE_SUBMIT_FLAT_REGIONS_DXR};
		if (w.areas == ww::Areas::FlatStrip || w.areas == ww::Areas::FlatAll) {
			if (w.areas == ww::Areas::FlatStrip) {
				flat_rect.extent.height /= 5;
			}
			flat.rectCount = 1;
			flat.rects = &flat_rect;
			flat.next = in.next;
			in.next = &flat;
		}
		XrWeaveWindowSelectDXR select = {XR_TYPE_WEAVE_WINDOW_SELECT_DXR};
		if (w.object != XR_NULL_HANDLE) {
			select.window = w.object;
			select.next = in.next;
			in.next = &select;
			out->next = st;
		}
		return g_pfnWeaveSubmit(xr.session, &in, out);
	}

	//! Take the handles the runtime hands out, once per allocation.
	void
	TakeOutput(Window &w, const XrWeaveOutputDXR &out)
	{
		if (out.weavedTexture != nullptr) {
			DropOutput(w);
			if (SUCCEEDED(
			        device_->OpenSharedResource1((HANDLE)out.weavedTexture, IID_PPV_ARGS(&w.out_tex)))) {
				D3D11_TEXTURE2D_DESC td = {};
				w.out_tex->GetDesc(&td);
				w.out_w = td.Width;
				w.out_h = td.Height;
			} else {
				LOG_ERROR("the woven output could not be opened");
			}
			CloseHandle((HANDLE)out.weavedTexture);
		}
		if (out.fence != nullptr) {
			w.out_fence.Reset();
			if (FAILED(device_->OpenSharedFence((HANDLE)out.fence, IID_PPV_ARGS(&w.out_fence)))) {
				LOG_ERROR("the output fence could not be opened");
			}
			CloseHandle((HANDLE)out.fence);
		}
	}

	void
	FrameWindow(int i, Window &w)
	{
		const uint32_t old_w = w.w, old_h = w.h;
		ReadClientSize(w);
		if (w.chain && (old_w != w.w || old_h != w.h)) {
			w.chain->ResizeBuffers(0, w.w, w.h, DXGI_FORMAT_UNKNOWN, 0);
		}

		ww::State state = ww::State::NoObject;
		uint64_t generation = 0, fence_value = 0;
		double submit_ms = 0;
		bool shown = false;
		if (w.implicit && w.areas == ww::Areas::None) {
			state = ww::State::Skipped; // the implicit window cannot submit zero rects
		} else if (w.object != XR_NULL_HANDLE || w.implicit) {
			state = ww::State::Refused;
			if (PrepareInput(i, w)) {
				XrWeaveOutputDXR out = {XR_TYPE_WEAVE_OUTPUT_DXR};
				XrWeaveOutputWindowStateDXR st = {XR_TYPE_WEAVE_OUTPUT_WINDOW_STATE_DXR};
				const double t0 = NowMs();
				const XrResult r = Submit(w, &out, &st);
				submit_ms = NowMs() - t0;
				if (XR_SUCCEEDED(r)) {
					state = w.object != XR_NULL_HANDLE ? ww::StateFromXr((int32_t)st.state)
					                                   : ww::State::Woven;
					generation = st.geometryGeneration;
					fence_value = out.fenceValue;
					TakeOutput(w, out);
					// The size this submit was woven at, against the texture we hold and the
					// window.
					shown =
					    out.width == w.out_w && out.height == w.out_h &&
					    ww::ShowWoven(state, w.out_tex && w.out_fence, w.out_w, w.out_h, w.w, w.h);
				} else if (r != XR_ERROR_RUNTIME_FAILURE) {
					state = ww::State::Error;
					LogXrResult("xrWeaveSubmitDXR", r);
					NoteResult(r);
				}
			}
			if (!lost.empty()) {
				return;
			}
		}
		director->Submitted(i, state, shown, generation, submit_ms, NowMs());

		if (!w.chain || IsIconic(w.hwnd)) {
			return;
		}
		ComPtr<ID3D11Texture2D> back;
		ComPtr<ID3D11RenderTargetView> rtv;
		if (FAILED(w.chain->GetBuffer(0, IID_PPV_ARGS(&back))) ||
		    FAILED(device_->CreateRenderTargetView(back.Get(), nullptr, &rtv))) {
			lost = "no back buffer";
			return;
		}
		const XrRect2Di a = Area(w);
		const D3D11_BOX box = {(UINT)a.offset.x,
		                       (UINT)a.offset.y,
		                       0,
		                       (UINT)(a.offset.x + a.extent.width),
		                       (UINT)(a.offset.y + a.extent.height),
		                       1};
		const float page[4] = {0.93f, 0.94f, 0.96f, 1.0f};
		context_->ClearRenderTargetView(rtv.Get(), page);
		if (shown) {
			context_->Wait(w.out_fence.Get(), fence_value);
			context_->CopySubresourceRegion(back.Get(), 0, box.left, box.top, 0, w.out_tex.Get(), 0, &box);
		} else {
			Paint(rtv.Get(), a, 0, i, w.areas); // one view, flat
		}
		if (director->WantsPixels(i)) {
			director->Pixels(i, ReadPixels(back.Get(), box), shown);
		}
		const HRESULT hr = w.chain->Present(0, 0);
		if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
			lost = "the graphics device was removed";
		}
	}

	ww::PixelStats
	ReadPixels(ID3D11Texture2D *src, const D3D11_BOX &box)
	{
		ww::PixelStats stats;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = box.right - box.left;
		td.Height = box.bottom - box.top;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_STAGING;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Texture2D> staging;
		D3D11_MAPPED_SUBRESOURCE map = {};
		if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging))) {
			return stats;
		}
		context_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, src, 0, &box);
		if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
			return stats;
		}
		const UINT step = 1 + td.Width / 256;
		for (UINT y = 0; y < td.Height; y += step) {
			const uint8_t *row = (const uint8_t *)map.pData + (size_t)y * map.RowPitch;
			for (UINT x = 0; x < td.Width; x += step) {
				stats.Add(row[4 * x], row[4 * x + 1], row[4 * x + 2]);
			}
		}
		context_->Unmap(staging.Get(), 0);
		return stats;
	}

	ComPtr<ID3D11Device5> device_;
	ComPtr<ID3D11DeviceContext4> context_;
	ComPtr<IDXGIFactory2> factory_;
	PFN_xrCreateWeaveWindowDXR create_ = nullptr;
	PFN_xrDestroyWeaveWindowDXR destroy_ = nullptr;
	PFN_xrWeaveWindowSetScreenFlatRegionsDXR set_flat_ = nullptr;
	Window win_[ww::kMaxWindows];
	int epoch_ = 0;
};


/*
 *
 * Main.
 *
 */

static void
PrintUsage()
{
	printf(
	    "weave_windows_d3d11_win [options]\n"
	    "  --scenario=A,B,..   all (default) or any of:");
	for (const std::string &n : ww::ScenarioNames()) {
		printf(" %s", n.c_str());
	}
	printf(
	    "\n                      and: hold (keep the windows open, not part of all)\n"
	    "  --windows=1..8      windows in the tiled scenarios (default 3)\n"
	    "  --expect=MODE       windows (default), fallback or any\n"
	    "  --log=FILE          the log, one JSON object per line (default %%TEMP%%\\weave_windows.jsonl)\n"
	    "  --monitor=N         0 = primary (default), else 1.. as Windows lists them\n"
	    "  --seconds=S         length of the hold scenario (default 30)\n"
	    "  --settle-ms=MS      time a window has to reach its state (default 8000)\n"
	    "  --hold-ms=MS        time it has to stay there (default 1000)\n"
	    "  --strict-cover      a window covered by a sibling must be FLAT_HIDDEN\n"
	    "  --pixels=on|off     check what the windows show (default on)\n"
	    "Exit code: 0 passed, 1 an expectation failed, 2 no session or bad arguments,\n"
	    "           3 passed, but in the other mode than --expect asked for.\n");
}

int
main(int argc, char **argv)
{
	ww::Options opt;
	const std::string bad = ww::ParseOptions(std::vector<std::string>(argv + 1, argv + argc), opt);
	if (!bad.empty() || opt.help) {
		if (!bad.empty()) {
			fprintf(stderr, "%s\n", bad.c_str());
		}
		PrintUsage();
		return bad.empty() ? 0 : 2;
	}
	if (opt.log_path.empty()) {
		char tmp[MAX_PATH] = {};
		GetTempPathA(MAX_PATH, tmp);
		opt.log_path = std::string(tmp) + "weave_windows.jsonl";
	}
	FILE *file = nullptr;
	if (fopen_s(&file, opt.log_path.c_str(), "w") != 0 || file == nullptr) {
		fprintf(stderr, "cannot write %s\n", opt.log_path.c_str());
		return 2;
	}
	auto emit = [file](const std::string &line) {
		fprintf(file, "%s\n", line.c_str());
		fflush(file); // a crash must not take the log with it
		printf("%s\n", line.c_str());
	};
	auto setup_failed = [&](const char *what) {
		emit(ww::Json("setup_failed").Str("why", what).Int("exit_code", 2).Line());
		fclose(file);
		ShutdownLogging();
		return 2;
	};

	InitializeLogging("weave_windows_d3d11_win");
	if (!MonitorWorkArea(opt.monitor, &opt.config.work)) {
		return setup_failed("no such monitor");
	}
	// The weave service is out of process. Set before the loader loads the runtime,
	// whose C runtime copies the environment then.
	if (GetEnvironmentVariableA("XRT_FORCE_MODE", nullptr, 0) == 0) {
		SetEnvironmentVariableA("XRT_FORCE_MODE", "ipc");
	}

	Client client;
	LUID luid = {};
	if (!InitializeOpenXR(client.xr) || !GetD3D11GraphicsRequirements(client.xr, &luid)) {
		return setup_failed("no runtime with XR_DXR_weave, or its service is not running");
	}
	emit(ww::Json("start")
	         .Int("runtime_weave_spec", g_weaveSpecVersion)
	         .Int("client_weave_spec", XR_DXR_weave_SPEC_VERSION)
	         .Str("system", client.xr.systemName)
	         .Int("windows", opt.config.windows)
	         .Str("work_area", std::to_string(opt.config.work.x) + "," + std::to_string(opt.config.work.y) + " " +
	                               std::to_string(opt.config.work.w) + "x" + std::to_string(opt.config.work.h))
	         .Str("app_log", GetLogFilePath())
	         .Line());

	ww::Director director(client, opt.config, emit);
	client.director = &director;
	for (const std::string &s : opt.scenarios) {
		director.AddScenario(s);
	}

	if (!client.CreateDevice(luid) || !client.OpenWindow(0, ww::TileRect(opt.config, 0, opt.config.windows))) {
		return setup_failed("no device or window");
	}
	if (!client.CreateXrSession()) {
		CleanupOpenXR(client.xr);
		return setup_failed("the session was refused");
	}
	for (int i = 0; i < 2000 && !client.xr.sessionRunning && !g_quit; i++) {
		PumpMessages();
		PollEvents(client.xr);
		Sleep(2);
	}
	if (!client.xr.sessionRunning) {
		CleanupOpenXR(client.xr);
		return setup_failed("the session never ran");
	}

	while (!director.Done()) {
		PumpMessages();
		PollEvents(client.xr);
		if (g_quit) {
			director.Abort("stopped by the user");
		} else if (client.xr.exitRequested || !client.lost.empty()) {
			director.Abort(client.lost.empty() ? "the runtime ended the session" : client.lost);
		} else {
			director.Tick(NowMs());
			client.Frame();
			if (FAILED(DwmFlush())) { // one compositor frame for all windows
				Sleep(8);
			}
		}
	}

	const int code = director.Finish(opt.expect);
	printf("%s (exit code %d), log: %s\n", code == 0 ? "PASS" : (code == 3 ? "OTHER MODE" : "FAIL"), code,
	       opt.log_path.c_str());
	CleanupOpenXR(client.xr);
	fclose(file);
	ShutdownLogging();
	return code;
}
