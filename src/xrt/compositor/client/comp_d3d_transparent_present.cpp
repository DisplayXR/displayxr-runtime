// Copyright 2026, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Render-API-agnostic transparent DirectComposition present for IPC clients.
 * @ingroup comp_client
 */

#include "comp_d3d_transparent_present.h"
#include "comp_client_present_policy.h"

#include "d3d/d3d_d3d11_helpers.hpp"

#include "os/os_time.h" // os_monotonic_get_ns
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_metrics.h" // xrt_weave_present_feedback
#include "util/u_logging.h"

#include <d3d11_4.h> // ID3D11Fence / ID3D11DeviceContext4
#include <dxgi1_2.h> // CreateSwapChainForComposition
#include <dcomp.h>   // DirectComposition
#include <dwmapi.h>  // DwmGetCompositionTimingInfo (refresh period)

#include <wil/com.h>
#include <wil/result_macros.h>

#include <new>

using wil::com_ptr;

struct comp_d3d_transparent_presenter
{
	//! Device + context used for the fence wait and the shared→back-buffer copy. Either the
	//! caller's device (D3D11 client) or one we created (D3D12/GL/VK clients).
	com_ptr<ID3D11Device5> device;
	com_ptr<ID3D11DeviceContext4> context;
	//! Keeps our self-created device's base interfaces alive (NULL when the caller's device is reused).
	com_ptr<ID3D11Device> owned_device;
	com_ptr<ID3D11DeviceContext> owned_context;

	com_ptr<ID3D11Texture2D> output_texture; //!< imported shared service output
	com_ptr<ID3D11Fence> output_fence;       //!< imported service→client fence
	//! Highest fence value we have already put on screen. We follow the fence's OWN
	//! completed value rather than counting our commits — see the present function.
	uint64_t presented_value = 0;
	//! For the "no new weave landed" diagnostic. Armed at create so the very first
	//! second of silence is reported too — the case where the client never presents at
	//! ALL is exactly the one worth naming.
	int64_t last_present_ns = 0;

	com_ptr<IDXGISwapChain1> swapchain; //!< DComp composition swap chain
	com_ptr<IDCompositionDevice> dcomp_device;
	com_ptr<IDCompositionTarget> dcomp_target;
	com_ptr<IDCompositionVisual> dcomp_visual;

	uint32_t width = 0, height = 0; //!< of @ref output_texture and @ref swapchain
	bool first_present_logged = false;

	/*
	 * #3134: the window changed size. The service made a new ring; it is
	 * imported here and switched to when the first frame woven into it is
	 * finished. Until then the old picture stays, 1:1.
	 */
	HWND hwnd = nullptr;
	com_ptr<ID3D11Texture2D> pending_texture;
	uint32_t pending_width = 0, pending_height = 0;
	uint64_t pending_first_value = 0;
	uint64_t output_end_value = 0; //!< first value not in @ref output_texture, 0 = none
	int64_t follow_not_before_ns = 0;

	/*
	 * Present feedback: when each fence value this client presented reached the
	 * screen, for the service's forward scan-out horizon. Only this process can
	 * see it - the service has no swap chain on this route.
	 */
	struct
	{
		UINT present_count;
		uint64_t fence_value;
	} pf_ring[16] = {};
	uint32_t pf_head = 0;
	UINT pf_last_stat_count = 0; //!< last frame-statistics PresentCount reported
	int pf_enabled = -1;         //!< DXR_CLIENT_PRESENT_FEEDBACK (default on)
	bool pf_logged = false;
	struct xrt_weave_present_feedback pf_out = {}; //!< resolved, not yet sent
};

//! The composition swap chain, 1:1 with the service's output.
static HRESULT
create_swapchain(struct comp_d3d_transparent_presenter *p, uint32_t width, uint32_t height, IDXGISwapChain1 **out)
{
	com_ptr<IDXGIDevice> dxgi_dev;
	com_ptr<IDXGIAdapter> adapter;
	com_ptr<IDXGIFactory2> factory;
	RETURN_IF_FAILED(p->device->QueryInterface(IID_PPV_ARGS(dxgi_dev.put())));
	RETURN_IF_FAILED(dxgi_dev->GetAdapter(adapter.put()));
	RETURN_IF_FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put())));

	DXGI_SWAP_CHAIN_DESC1 sd = {};
	sd.Width = width;
	sd.Height = height;
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.SampleDesc.Count = 1;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.BufferCount = 2;
	sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
	return factory->CreateSwapChainForComposition(p->device.get(), &sd, nullptr, out);
}

extern "C" struct comp_d3d_transparent_presenter *
comp_d3d_transparent_presenter_create(void *existing_d3d11_device,
                                      uint64_t hwnd_val,
                                      uint32_t width,
                                      uint32_t height,
                                      xrt_graphics_buffer_handle_t shared_tex,
                                      xrt_graphics_sync_handle_t shared_fence)
{
	// Consume the handles unconditionally: on every early-out below we still close them.
	HANDLE tex_h = (HANDLE)shared_tex;
	HANDLE fence_h = (HANDLE)shared_fence;

	auto fail = [&]() -> comp_d3d_transparent_presenter * {
		if (tex_h != NULL && tex_h != INVALID_HANDLE_VALUE) {
			CloseHandle(tex_h);
		}
		if (fence_h != NULL && fence_h != INVALID_HANDLE_VALUE) {
			CloseHandle(fence_h);
		}
		return nullptr;
	};

	if (hwnd_val == 0 || tex_h == NULL || tex_h == INVALID_HANDLE_VALUE) {
		return fail();
	}

	auto *p = new (std::nothrow) comp_d3d_transparent_presenter();
	if (p == nullptr) {
		return fail();
	}
	p->width = width;
	p->height = height;
	p->hwnd = (HWND)(uintptr_t)hwnd_val;

	HRESULT hr = S_OK;
	try {
		// 1. Resolve the D3D11 device used for the present.
		if (existing_d3d11_device != nullptr) {
			auto *base = reinterpret_cast<ID3D11Device *>(existing_d3d11_device);
			p->device = wil::com_query<ID3D11Device5>(base);
			com_ptr<ID3D11DeviceContext> ctx;
			base->GetImmediateContext(ctx.put());
			p->context = ctx.query<ID3D11DeviceContext4>();
		} else {
			auto dev = xrt::auxiliary::d3d::d3d11::createDevice();
			p->owned_device = dev.first;
			p->owned_context = dev.second;
			if (!p->owned_device || !p->owned_context) {
				delete p;
				return fail();
			}
			p->device = p->owned_device.query<ID3D11Device5>();
			p->context = p->owned_context.query<ID3D11DeviceContext4>();
		}
		if (!p->device || !p->context) {
			delete p;
			return fail();
		}

		// 2. Import the shared output texture + service→client fence.
		THROW_IF_FAILED(p->device->OpenSharedResource1(tex_h, IID_PPV_ARGS(p->output_texture.put())));
		CloseHandle(tex_h);
		tex_h = NULL;

		if (fence_h == NULL || fence_h == INVALID_HANDLE_VALUE) {
			// No fence ⇒ we cannot lockstep with the service; bail (stays opaque).
			delete p;
			return fail();
		}
		THROW_IF_FAILED(p->device->OpenSharedFence(fence_h, IID_PPV_ARGS(p->output_fence.put())));
		CloseHandle(fence_h);
		fence_h = NULL;

		// 3. Composition swap chain on the device's DXGI factory.
		com_ptr<IDXGIDevice> dxgi_dev;
		com_ptr<IDXGIAdapter> adapter;
		THROW_IF_FAILED(p->device->QueryInterface(IID_PPV_ARGS(dxgi_dev.put())));
		THROW_IF_FAILED(dxgi_dev->GetAdapter(adapter.put()));

		/*
		 * Name the adapter this composition swap chain lives on. DirectComposition
		 * hands the swap chain straight to dwm.exe, so if we are not on the adapter
		 * DWM composites this window's monitor with, the visual can go unseen with
		 * every call still returning S_OK — see the notes on the present function.
		 * One line, once per presenter: this is the first thing to check when a
		 * transparent client presents happily and shows nothing.
		 */
		{
			DXGI_ADAPTER_DESC ad = {};
			if (SUCCEEDED(adapter->GetDesc(&ad))) {
				U_LOG_W(
				    "[ADR-029] transparent present swap chain on adapter '%ls' "
				    "(LUID %08lx-%08lx)",
				    ad.Description, (unsigned long)ad.AdapterLuid.HighPart,
				    (unsigned long)ad.AdapterLuid.LowPart);
			}
		}

		THROW_IF_FAILED(create_swapchain(p, width, height, p->swapchain.put()));

		// 4. DComp device/target/visual on the app's HWND.
		THROW_IF_FAILED(DCompositionCreateDevice2(nullptr, IID_PPV_ARGS(p->dcomp_device.put())));
		THROW_IF_FAILED(
		    p->dcomp_device->CreateTargetForHwnd((HWND)(uintptr_t)hwnd_val, TRUE, p->dcomp_target.put()));
		THROW_IF_FAILED(p->dcomp_device->CreateVisual(p->dcomp_visual.put()));
		THROW_IF_FAILED(p->dcomp_visual->SetContent(p->swapchain.get()));
		THROW_IF_FAILED(p->dcomp_target->SetRoot(p->dcomp_visual.get()));
		THROW_IF_FAILED(p->dcomp_device->Commit());
	} catch (const wil::ResultException &e) {
		hr = e.GetErrorCode();
		U_LOG_E("transparent presenter setup failed: 0x%08lx — staying on opaque present", hr);
		delete p;
		return fail();
	} catch (...) {
		U_LOG_E("transparent presenter setup failed (exception) — staying on opaque present");
		delete p;
		return fail();
	}

	p->last_present_ns = (int64_t)os_monotonic_get_ns();
	U_LOG_W("transparent presenter ready (hwnd=0x%llx %ux%u) — DWM blends live desktop into the "
	        "DP alpha-gate holes",
	        (unsigned long long)hwnd_val, width, height);
	return p;
}

extern "C" xrt_result_t
comp_ipc_client_compositor_follow_transparent_output(struct xrt_compositor *xc,
                                                     uint32_t have_width,
                                                     uint32_t have_height,
                                                     bool *out_have_output,
                                                     uint32_t *out_width,
                                                     uint32_t *out_height,
                                                     uint64_t *out_first_fence_value,
                                                     xrt_graphics_buffer_handle_t *out_handle);

//! The window's client area in physical pixels, whatever the app's DPI awareness.
static void
window_client_size(HWND hwnd, uint32_t *out_w, uint32_t *out_h)
{
	*out_w = 0;
	*out_h = 0;
	const DPI_AWARENESS_CONTEXT prev = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	RECT r = {};
	if (GetClientRect(hwnd, &r) && r.right > r.left && r.bottom > r.top) {
		*out_w = (uint32_t)(r.right - r.left);
		*out_h = (uint32_t)(r.bottom - r.top);
	}
	if (prev != nullptr) {
		SetThreadDpiAwarenessContext(prev);
	}
}

extern "C" void
comp_d3d_transparent_presenter_follow_window(struct comp_d3d_transparent_presenter *p, struct xrt_compositor *xc)
{
	if (p == nullptr || xc == nullptr || !p->swapchain) {
		return;
	}
	uint32_t win_w = 0, win_h = 0;
	window_client_size(p->hwnd, &win_w, &win_h);
	const int64_t now_ns = (int64_t)os_monotonic_get_ns();
	// A replaced output that could not be opened: this client holds none the
	// service still weaves into (0x0), whatever size the window has now.
	const bool lost = p->output_end_value != 0 && !p->pending_texture;
	const uint32_t have_w = lost ? 0 : p->width;
	const uint32_t have_h = lost ? 0 : p->height;
	if (!comp_client_present_should_follow(win_w, win_h, have_w, have_h, p->pending_texture != nullptr, now_ns,
	                                       p->follow_not_before_ns)) {
		return;
	}
	p->follow_not_before_ns = now_ns + COMP_CLIENT_PRESENT_FOLLOW_BACKOFF_NS;

	bool have = false;
	uint32_t w = 0, h = 0;
	uint64_t first = 0;
	xrt_graphics_buffer_handle_t handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	const xrt_result_t xret =
	    comp_ipc_client_compositor_follow_transparent_output(xc, have_w, have_h, &have, &w, &h, &first, &handle);
	const HANDLE tex_h = (HANDLE)handle;
	if (tex_h == nullptr || tex_h == INVALID_HANDLE_VALUE) {
		return; // nothing new to import
	}
	HRESULT hr = E_FAIL;
	if (xret == XRT_SUCCESS && have) {
		if (p->output_end_value == 0) {
			p->output_end_value = first;
		}
		hr = p->device->OpenSharedResource1(tex_h, IID_PPV_ARGS(p->pending_texture.put()));
	}
	CloseHandle(tex_h);
	if (FAILED(hr)) {
		p->pending_texture.reset();
		U_LOG_E("[ADR-029] the service's new %ux%u output could not be opened (0x%08lx) - asking again", w, h,
		        (unsigned long)hr);
		return;
	}
	p->pending_width = w;
	p->pending_height = h;
	p->pending_first_value = first;
	p->follow_not_before_ns = now_ns + COMP_CLIENT_PRESENT_FOLLOW_INTERVAL_NS;
}

/*!
 * #3134: the first frame woven into the new ring is finished: make the swap
 * chain its size and present from it from now on. What was last presented stays
 * on screen until the next Present. False = nothing changed; try again.
 */
static bool
switch_to_pending(struct comp_d3d_transparent_presenter *p)
{
	HRESULT hr = p->swapchain->ResizeBuffers(0, p->pending_width, p->pending_height, DXGI_FORMAT_UNKNOWN, 0);
	if (FAILED(hr)) {
		// A chain that cannot be resized is replaced; the visual shows the old
		// one until the caller's Present and Commit.
		com_ptr<IDXGISwapChain1> fresh;
		const HRESULT chr = create_swapchain(p, p->pending_width, p->pending_height, fresh.put());
		if (FAILED(chr) || FAILED(p->dcomp_visual->SetContent(fresh.get()))) {
			const int64_t now_ns = (int64_t)os_monotonic_get_ns();
			if (now_ns - p->last_present_ns > 1000000000LL) {
				p->last_present_ns = now_ns;
				U_LOG_E("[ADR-029] swap chain %ux%u -> %ux%u failed (resize 0x%08lx, create 0x%08lx)",
				        p->width, p->height, p->pending_width, p->pending_height, (unsigned long)hr,
				        (unsigned long)chr);
			}
			return false;
		}
		p->swapchain = fresh;
		p->pf_last_stat_count = 0;
		for (auto &e : p->pf_ring) {
			e = {}; // a new chain counts its presents from 1
		}
	}
	U_LOG_W("[ADR-029] transparent present follows the window: %ux%u -> %ux%u, from fence=%llu (#3134)", p->width,
	        p->height, p->pending_width, p->pending_height, (unsigned long long)p->pending_first_value);
	p->output_texture = p->pending_texture;
	p->pending_texture.reset();
	p->pending_first_value = 0;
	p->output_end_value = 0;
	p->width = p->pending_width;
	p->height = p->pending_height;
	return true;
}

extern "C" void
comp_d3d_transparent_presenter_present(struct comp_d3d_transparent_presenter *p)
{
	if (p == nullptr || !p->swapchain || !p->output_fence || !p->context) {
		return;
	}

	/*
	 * Follow the fence, do not COUNT.
	 *
	 * This used to assume strict lockstep — "the service signals once per commit, so
	 * bump a local counter and GPU-wait it". The service does NOT signal once per
	 * commit: `pipeline_client_texture_weave` legitimately skips (this client is not
	 * the panel owner, the device was removed, the RTV/atlas is not up yet), and each
	 * skip left the local counter permanently AHEAD of the fence. The GPU then sat on
	 * a `Wait` for a value that would never be signalled, `Present` blocked behind it,
	 * and the app's frame thread wedged — with a window that had never been presented,
	 * i.e. fully transparent, forever. One skipped commit at startup was enough; every
	 * forced-IPC transparent client froze on its first frame.
	 *
	 * `GetCompletedValue()` is the fence's own truth and it is monotonic, so:
	 *   - a value <= completed is GPU-complete ⇒ the weave for it has finished and the
	 *     shared texture can be copied with NO wait at all (strictly safer than before);
	 *   - a value > completed may never arrive ⇒ never wait for one.
	 * If nothing new landed we simply keep the frame DComp is already showing. So a
	 * client that loses the panel freezes its picture instead of freezing its thread.
	 */
	const uint64_t completed = p->output_fence->GetCompletedValue();
	const enum comp_client_present_source source =
	    comp_client_present_pick(completed, p->presented_value, p->output_end_value, p->pending_first_value);
	if (source == COMP_CLIENT_PRESENT_NOTHING_NEW) {
		// Nothing new weaved for us. Say so, at most once a second, because the visible
		// symptom (a window that stops updating) is otherwise unattributable.
		int64_t now_ns = (int64_t)os_monotonic_get_ns();
		if (now_ns - p->last_present_ns > 1000000000LL) {
			p->last_present_ns = now_ns;
			U_LOG_W(
			    "[ADR-029] no new weave landed (fence completed=%llu, already shown=%llu) — the "
			    "window keeps whatever it last presented",
			    (unsigned long long)completed, (unsigned long long)p->presented_value);
		}
		return;
	}
	if (source == COMP_CLIENT_PRESENT_PENDING && !switch_to_pending(p)) {
		return; // this value is not in the ring we hold: keep the last picture
	}
	p->presented_value = completed;
	p->last_present_ns = (int64_t)os_monotonic_get_ns();

	/*
	 * #1208: copy the slice this fence value names, NOT the whole resource.
	 *
	 * The service weaves value v+1 into slice (v+1) % RING and only THEN does this
	 * call happen (the weave runs inside the layer-commit RPC we just returned
	 * from). `completed` here is at most v, so the slice we read is never the one
	 * being written. That is the entire synchronisation scheme - no keyed mutex,
	 * no ack, nothing that can deadlock. With the old single-slice texture the
	 * service was overwriting these exact pixels mid-copy, every frame.
	 *
	 * MipLevels == 1, so the subresource index IS the array slice.
	 */
	const UINT slice = (UINT)(completed % COMP_TRANSPARENT_OUTPUT_RING);
	com_ptr<ID3D11Texture2D> back;
	if (SUCCEEDED(p->swapchain->GetBuffer(0, IID_PPV_ARGS(back.put()))) && back) {
		p->context->CopySubresourceRegion(back.get(), 0, 0, 0, 0, p->output_texture.get(), slice, nullptr);
	}
	HRESULT phr = p->swapchain->Present(1, 0);
	if (!p->first_present_logged) {
		p->first_present_logged = true;
		U_LOG_W("[ADR-029] first transparent present landed (fence=%llu slice=%u/%u hr=0x%08lx)",
		        (unsigned long long)completed, (unsigned)slice, (unsigned)COMP_TRANSPARENT_OUTPUT_RING,
		        phr);
	}
	// Publish the new frame to dwm.exe (cheap delta-state IPC, no GPU work).
	if (p->dcomp_device) {
		p->dcomp_device->Commit();
	}

	if (p->pf_enabled < 0) {
		const char *e = getenv("DXR_CLIENT_PRESENT_FEEDBACK");
		p->pf_enabled = (e != nullptr && e[0] == '0') ? 0 : 1;
	}
	if (p->pf_enabled == 0 || FAILED(phr)) {
		return;
	}
	// Which present carried this fence value.
	UINT pc = 0;
	if (SUCCEEDED(p->swapchain->GetLastPresentCount(&pc))) {
		p->pf_ring[p->pf_head % 16].present_count = pc;
		p->pf_ring[p->pf_head % 16].fence_value = completed;
		p->pf_head++;
	}
	/*
	 * The newest present the system has put on screen: its vblank is the sync
	 * sample walked back to the refresh that present was shown at. Times are
	 * QueryPerformanceCounter in nanoseconds, the clock os_monotonic_get_ns
	 * uses, so the service can subtract its own weave start.
	 */
	DXGI_FRAME_STATISTICS st = {};
	if (FAILED(p->swapchain->GetFrameStatistics(&st)) || st.PresentCount == 0 || st.SyncQPCTime.QuadPart == 0 ||
	    st.PresentCount == p->pf_last_stat_count) {
		return;
	}
	p->pf_last_stat_count = st.PresentCount;
	uint64_t fence = 0;
	for (uint32_t i = 0; i < 16; i++) {
		if (p->pf_ring[i].fence_value != 0 && p->pf_ring[i].present_count == st.PresentCount) {
			fence = p->pf_ring[i].fence_value;
			break;
		}
	}
	DWM_TIMING_INFO ti = {};
	ti.cbSize = sizeof(ti);
	LARGE_INTEGER freq = {};
	QueryPerformanceFrequency(&freq);
	if (fence == 0 || FAILED(DwmGetCompositionTimingInfo(nullptr, &ti)) || ti.qpcRefreshPeriod == 0 ||
	    freq.QuadPart == 0) {
		return;
	}
	const int64_t behind = (int64_t)(st.SyncRefreshCount - st.PresentRefreshCount); // refreshes, wraps as int
	if (behind < 0 || behind > 32) {
		return; // a stale or disjoint sample
	}
	const int64_t flip_qpc = st.SyncQPCTime.QuadPart - behind * (int64_t)ti.qpcRefreshPeriod;
	const int64_t flip_ns =
	    (flip_qpc / freq.QuadPart) * 1000000000LL + ((flip_qpc % freq.QuadPart) * 1000000000LL) / freq.QuadPart;
	// Statistics can lag far behind on a new chain: the first sample after
	// creation once described a flip 271 ms old, which the service then paired
	// with a weave it did not belong to. A present read back right after the
	// next Present is at most a few refreshes old; anything older is skipped.
	const int64_t period_ns = (int64_t)((double)ti.qpcRefreshPeriod * 1e9 / (double)freq.QuadPart);
	const int64_t age_ns = (int64_t)os_monotonic_get_ns() - flip_ns;
	if (period_ns <= 0 || age_ns > 6 * period_ns) {
		return;
	}
	if (p->pf_out.entry_count < XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES) {
		const uint32_t n = p->pf_out.entry_count++;
		p->pf_out.entries[n].fence_value = fence;
		p->pf_out.entries[n].actual_present_time_ns = flip_ns;
	}
	if (!p->pf_logged) {
		p->pf_logged = true;
		U_LOG_W("[ADR-029] present feedback: fence %llu shown at the vblank %.2f ms ago (present %u, sync refresh "
		        "%u, shown at refresh %u) - reported to the service for its scan-out horizon "
		        "(DXR_CLIENT_PRESENT_FEEDBACK=0 turns it off)",
		        (unsigned long long)fence, (double)((int64_t)os_monotonic_get_ns() - flip_ns) / 1e6,
		        (unsigned)st.PresentCount, (unsigned)st.SyncRefreshCount, (unsigned)st.PresentRefreshCount);
	}
}

extern "C" xrt_result_t
comp_ipc_client_compositor_weave_present_feedback(struct xrt_compositor *xc,
                                                  const struct xrt_weave_present_feedback *feedback);

extern "C" void
comp_d3d_transparent_presenter_send_feedback(struct comp_d3d_transparent_presenter *p, struct xrt_compositor *xc)
{
	if (p == nullptr || xc == nullptr || p->pf_out.entry_count == 0) {
		return;
	}
	(void)comp_ipc_client_compositor_weave_present_feedback(xc, &p->pf_out);
	p->pf_out.entry_count = 0;
}

extern "C" void
comp_d3d_transparent_presenter_destroy(struct comp_d3d_transparent_presenter **p_ptr)
{
	if (p_ptr == nullptr || *p_ptr == nullptr) {
		return;
	}
	delete *p_ptr;
	*p_ptr = nullptr;
}
