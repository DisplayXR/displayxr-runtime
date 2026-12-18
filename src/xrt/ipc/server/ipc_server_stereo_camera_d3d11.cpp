// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera v10: a stream's D3D11 texture ring (Windows).
 * @ingroup ipc_server
 */

#include "server/ipc_server_stereo_camera_d3d11.h"

#include "xrt/xrt_stereo_camera.h"
#include "util/u_logging.h"

#include <d3d11_4.h>
#include <d3d10.h> // ID3D10Multithread
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <mutex>
#include <new>

//! One per adapter, kept for the service's life (several streams share it).
struct scam_d3d11_device
{
	uint64_t luid;
	ID3D11Device5 *device;
	ID3D11DeviceContext4 *context;
};

struct scam_d3d11_ring
{
	//! The adapter's shared device, referenced: a replaced cache slot does not move it.
	ID3D11Device5 *device;
	ID3D11DeviceContext4 *context;
	ID3D11Texture2D *tex[SCAM_D3D11_RING_SLOTS];
	ID3D11Fence *ready;
	ID3D11Fence *release;
	//! [0..2] textures, [3] ready, [4] release.
	HANDLE handles[SCAM_D3D11_RING_SLOTS + 2];
	uint64_t luid;
	DXGI_FORMAT format;
	uint64_t seq;
	//! Which device signalled @ref seq (true = the camera's): a switch waits for it first.
	bool seq_on_cam;
	uint64_t acquired[SCAM_D3D11_RING_SLOTS];

	//! Same-GPU path: the textures and ready fence opened on the camera's device.
	struct
	{
		ID3D11Device *dev; //!< referenced, so the pointer stays this device's
		bool ok;
		ID3D11DeviceContext4 *ctx;
		ID3D10Multithread *mt;
		ID3D11Fence *ready;
		ID3D11Texture2D *tex[SCAM_D3D11_RING_SLOTS];
		ID3D11RenderTargetView *rtv[SCAM_D3D11_RING_SLOTS][2];
		ID3D11VertexShader *vs;
		ID3D11PixelShader *ps[2];
	} cam;
};

template <typename T>
static void
release_com(T *&p)
{
	if (p != nullptr) {
		p->Release();
		p = nullptr;
	}
}

static void
cam_unbind(struct scam_d3d11_ring *r)
{
	for (uint32_t i = 0; i < SCAM_D3D11_RING_SLOTS; i++) {
		release_com(r->cam.rtv[i][0]);
		release_com(r->cam.rtv[i][1]);
		release_com(r->cam.tex[i]);
	}
	release_com(r->cam.ps[0]);
	release_com(r->cam.ps[1]);
	release_com(r->cam.vs);
	release_com(r->cam.ready);
	release_com(r->cam.mt);
	release_com(r->cam.ctx);
	release_com(r->cam.dev);
	r->cam.ok = false;
}

extern "C" void
scam_d3d11_ring_destroy(struct scam_d3d11_ring *r)
{
	if (r == nullptr) {
		return;
	}
	cam_unbind(r);
	for (HANDLE &h : r->handles) {
		if (h != nullptr) {
			CloseHandle(h);
		}
	}
	for (ID3D11Texture2D *&t : r->tex) {
		release_com(t);
	}
	release_com(r->ready);
	release_com(r->release);
	release_com(r->context);
	release_com(r->device);
	delete r;
}

static IDXGIAdapter1 *
find_adapter(uint64_t luid)
{
	IDXGIFactory4 *factory = nullptr;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
		return nullptr;
	}
	IDXGIAdapter1 *adapter = nullptr;
	if (luid != 0) {
		LUID l;
		l.LowPart = (DWORD)(luid & 0xFFFFFFFFu);
		l.HighPart = (LONG)(luid >> 32);
		factory->EnumAdapterByLuid(l, IID_PPV_ARGS(&adapter));
	} else {
		factory->EnumAdapters1(0, &adapter);
	}
	factory->Release();
	return adapter;
}

static std::mutex g_devices_mutex;
static struct scam_d3d11_device g_devices[4];
static uint32_t g_device_count;

static const char k_planes_hlsl[] = R"(
Texture2D<uint> y_in : register(t0);
Texture2D<uint2> uv_in : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position
{
	float2 t = float2((id << 1) & 2, id & 2);
	return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint ps_y(float4 p : SV_Position) : SV_Target { return y_in.Load(int3(p.xy, 0)); }
uint2 ps_uv(float4 p : SV_Position) : SV_Target { return uv_in.Load(int3(p.xy, 0)); }
)";

//! The same-GPU path's bytecode, compiled once per process ([0] vs, [1] ps_y, [2] ps_uv).
static ID3DBlob *g_blobs[3];

static void
compile_blobs_once(void)
{
	static std::once_flag once;
	std::call_once(once, [] {
		static const char *const entry[3] = {"vs", "ps_y", "ps_uv"};
		for (int i = 0; i < 3; i++) {
			D3DCompile(k_planes_hlsl, sizeof(k_planes_hlsl) - 1, nullptr, nullptr, nullptr, entry[i],
			           i == 0 ? "vs_5_0" : "ps_5_0", 0, 0, &g_blobs[i], nullptr);
		}
	});
}

extern "C" struct scam_d3d11_device *
scam_d3d11_device_get(uint64_t adapter_luid)
{
	compile_blobs_once();
	{
		std::lock_guard<std::mutex> lk(g_devices_mutex);
		for (uint32_t i = 0; i < g_device_count; i++) {
			struct scam_d3d11_device *d = &g_devices[i];
			if (d->luid == adapter_luid && d->device != nullptr) {
				if (SUCCEEDED(d->device->GetDeviceRemovedReason())) {
					return d;
				}
				// Lost: its rings keep their own references; this slot gets a new device.
				U_LOG_W("stereo camera d3d11: device on LUID 0x%016llx was removed, creating a new one",
				        (unsigned long long)adapter_luid);
				release_com(d->context);
				release_com(d->device);
			}
		}
	}

	// Created without the cache lock: ring_create takes it under the camera manager lock.

	IDXGIAdapter1 *adapter = find_adapter(adapter_luid);
	if (adapter == nullptr) {
		U_LOG_W("stereo camera d3d11: no adapter for LUID 0x%016llx", (unsigned long long)adapter_luid);
		return nullptr;
	}
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	ID3D11Device5 *dev5 = nullptr;
	ID3D11DeviceContext4 *ctx4 = nullptr;
	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &dev,
	                               nullptr, &ctx);
	adapter->Release();
	if (SUCCEEDED(hr)) {
		hr = dev->QueryInterface(IID_PPV_ARGS(&dev5));
	}
	if (SUCCEEDED(hr)) {
		hr = ctx->QueryInterface(IID_PPV_ARGS(&ctx4));
	}
	release_com(dev);
	release_com(ctx);
	if (FAILED(hr)) {
		release_com(dev5);
		release_com(ctx4);
		U_LOG_W("stereo camera d3d11: device on LUID 0x%016llx failed: 0x%08lx",
		        (unsigned long long)adapter_luid, hr);
		return nullptr;
	}
	std::lock_guard<std::mutex> lk(g_devices_mutex);
	struct scam_d3d11_device *d = nullptr;
	for (uint32_t i = 0; i < g_device_count && d == nullptr; i++) {
		d = g_devices[i].luid == adapter_luid ? &g_devices[i] : nullptr;
	}
	if (d != nullptr && d->device != nullptr && SUCCEEDED(d->device->GetDeviceRemovedReason())) {
		// Another start created one meanwhile: keep it.
		release_com(dev5);
		release_com(ctx4);
		return d;
	}
	if (d == nullptr && g_device_count < sizeof(g_devices) / sizeof(g_devices[0])) {
		d = &g_devices[g_device_count++];
	}
	if (d == nullptr) {
		release_com(dev5);
		release_com(ctx4);
		return nullptr;
	}
	release_com(d->context);
	release_com(d->device);
	d->luid = adapter_luid;
	d->device = dev5;
	d->context = ctx4;
	return d;
}

extern "C" struct scam_d3d11_ring *
scam_d3d11_ring_create(struct scam_d3d11_device *d, uint32_t format, uint32_t width, uint32_t height)
{
	DXGI_FORMAT f;
	switch (format) {
	case XRT_STEREO_CAMERA_FORMAT_GRAY8: f = DXGI_FORMAT_R8_UNORM; break;
	case XRT_STEREO_CAMERA_FORMAT_NV12: f = DXGI_FORMAT_NV12; break;
	case XRT_STEREO_CAMERA_FORMAT_BGRA8: f = DXGI_FORMAT_B8G8R8A8_UNORM; break;
	default: return nullptr;
	}

	if (d == nullptr) {
		return nullptr;
	}
	struct scam_d3d11_ring *r = new (std::nothrow) scam_d3d11_ring();
	if (r == nullptr) {
		return nullptr;
	}
	{
		// device_get may replace a removed device in this slot meanwhile.
		std::lock_guard<std::mutex> lk(g_devices_mutex);
		if (d->device == nullptr) {
			delete r;
			return nullptr;
		}
		r->device = d->device;
		r->device->AddRef();
		r->context = d->context;
		r->context->AddRef();
	}
	r->format = f;
	// The adapter the device is really on (LUID 0 asked for the default one).
	IDXGIDevice *dd = nullptr;
	IDXGIAdapter *ad = nullptr;
	DXGI_ADAPTER_DESC desc = {};
	HRESULT hr = r->device->QueryInterface(IID_PPV_ARGS(&dd));
	if (SUCCEEDED(hr)) {
		hr = dd->GetAdapter(&ad);
	}
	if (SUCCEEDED(hr)) {
		hr = ad->GetDesc(&desc);
	}
	release_com(ad);
	release_com(dd);
	r->luid = ((uint64_t)(uint32_t)desc.AdapterLuid.HighPart << 32) | desc.AdapterLuid.LowPart;

	D3D11_TEXTURE2D_DESC td = {};
	td.Width = width;
	td.Height = height;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = f;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	UINT fs = 0;
	if (SUCCEEDED(hr) && f == DXGI_FORMAT_NV12 && SUCCEEDED(r->device->CheckFormatSupport(f, &fs)) &&
	    (fs & D3D11_FORMAT_SUPPORT_RENDER_TARGET) != 0) {
		td.BindFlags |= D3D11_BIND_RENDER_TARGET; // the same-GPU path draws the planes
	}
	for (uint32_t i = 0; i < SCAM_D3D11_RING_SLOTS && SUCCEEDED(hr); i++) {
		hr = r->device->CreateTexture2D(&td, nullptr, &r->tex[i]);
		IDXGIResource1 *res = nullptr;
		if (SUCCEEDED(hr)) {
			hr = r->tex[i]->QueryInterface(IID_PPV_ARGS(&res));
		}
		if (SUCCEEDED(hr)) {
			hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
			                             nullptr, &r->handles[i]);
		}
		release_com(res);
	}
	if (SUCCEEDED(hr)) {
		hr = r->device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&r->ready));
	}
	if (SUCCEEDED(hr)) {
		hr = r->ready->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &r->handles[SCAM_D3D11_RING_SLOTS]);
	}
	if (SUCCEEDED(hr)) {
		hr = r->device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&r->release));
	}
	if (SUCCEEDED(hr)) {
		hr = r->release->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
		                                    &r->handles[SCAM_D3D11_RING_SLOTS + 1]);
	}
	if (FAILED(hr)) {
		U_LOG_W("stereo camera d3d11: texture ring %ux%u format %u failed: 0x%08lx", width, height, format, hr);
		scam_d3d11_ring_destroy(r);
		return nullptr;
	}
	return r;
}

extern "C" uint64_t
scam_d3d11_ring_upload(struct scam_d3d11_ring *r, uint32_t slot, const uint8_t *data, uint32_t row_pitch)
{
	if (slot >= SCAM_D3D11_RING_SLOTS || r->release->GetCompletedValue() < r->acquired[slot]) {
		return 0;
	}
	// NV12: the UV plane follows the Y plane at row_pitch * height, the layout
	// UpdateSubresource expects for a planar texture's subresource 0.
	ID3D11DeviceContext4 *ctx = r->context;
	if (r->seq_on_cam) {
		// The camera's device wrote and signalled last: wait before writing, so this write and its
		// value land after that one.
		ctx->Wait(r->ready, r->seq);
		r->seq_on_cam = false;
	}
	ctx->UpdateSubresource(r->tex[slot], 0, nullptr, data, row_pitch, 0);
	const uint64_t value = ++r->seq;
	ctx->Signal(r->ready, value);
	ctx->Flush();
	return value;
}

//! Open the ring on @p dev. false = not on this device's adapter, or no NV12 plane render targets.
static bool
cam_bind(struct scam_d3d11_ring *r, ID3D11Device *dev)
{
	r->cam.dev = dev;
	dev->AddRef();
	if (r->format != DXGI_FORMAT_NV12) {
		return false;
	}
	IDXGIDevice *dd = nullptr;
	IDXGIAdapter *ad = nullptr;
	DXGI_ADAPTER_DESC desc = {};
	bool same = SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dd))) && SUCCEEDED(dd->GetAdapter(&ad)) &&
	            SUCCEEDED(ad->GetDesc(&desc));
	release_com(ad);
	release_com(dd);
	same = same && (((uint64_t)(uint32_t)desc.AdapterLuid.HighPart << 32) | desc.AdapterLuid.LowPart) == r->luid;
	if (!same) {
		return false;
	}
	ID3D11Device5 *d5 = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&d5));
	if (SUCCEEDED(hr)) {
		d5->GetImmediateContext(&ctx);
		hr = ctx->QueryInterface(IID_PPV_ARGS(&r->cam.ctx));
		release_com(ctx);
	}
	if (SUCCEEDED(hr)) {
		hr = dev->QueryInterface(IID_PPV_ARGS(&r->cam.mt));
	}
	if (SUCCEEDED(hr)) {
		hr = d5->OpenSharedFence(r->handles[SCAM_D3D11_RING_SLOTS], IID_PPV_ARGS(&r->cam.ready));
	}
	static const DXGI_FORMAT plane_fmt[2] = {DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8G8_UINT};
	for (uint32_t i = 0; i < SCAM_D3D11_RING_SLOTS && SUCCEEDED(hr); i++) {
		hr = d5->OpenSharedResource1(r->handles[i], IID_PPV_ARGS(&r->cam.tex[i]));
		for (uint32_t p = 0; p < 2 && SUCCEEDED(hr); p++) {
			D3D11_RENDER_TARGET_VIEW_DESC1 rd = {};
			rd.Format = plane_fmt[p];
			rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			rd.Texture2D.PlaneSlice = p;
			ID3D11RenderTargetView1 *v = nullptr;
			hr = d5->CreateRenderTargetView1(r->cam.tex[i], &rd, &v);
			r->cam.rtv[i][p] = v;
		}
	}
	if (SUCCEEDED(hr) && (g_blobs[0] == nullptr || g_blobs[1] == nullptr || g_blobs[2] == nullptr)) {
		hr = E_FAIL; // the one-off compile failed
	}
	if (SUCCEEDED(hr)) {
		hr = dev->CreateVertexShader(g_blobs[0]->GetBufferPointer(), g_blobs[0]->GetBufferSize(), nullptr,
		                             &r->cam.vs);
	}
	for (int p = 0; p < 2 && SUCCEEDED(hr); p++) {
		hr = dev->CreatePixelShader(g_blobs[1 + p]->GetBufferPointer(), g_blobs[1 + p]->GetBufferSize(),
		                            nullptr, &r->cam.ps[p]);
	}
	release_com(d5);
	if (FAILED(hr)) {
		U_LOG_W("stereo camera d3d11: same-GPU path unavailable (0x%08lx), frames are uploaded from the CPU",
		        hr);
		return false;
	}
	return true;
}

extern "C" int
scam_d3d11_ring_draw_planes(
    struct scam_d3d11_ring *r, uint32_t slot, void *device, void *planes[2], uint64_t *out_value)
{
	ID3D11Device *dev = (ID3D11Device *)device;
	if (dev != r->cam.dev) {
		cam_unbind(r);
		r->cam.ok = cam_bind(r, dev);
	}
	if (!r->cam.ok || slot >= SCAM_D3D11_RING_SLOTS) {
		return -1;
	}
	if (r->release->GetCompletedValue() < r->acquired[slot]) {
		return 0;
	}
	ID3D11ShaderResourceView *srv[2] = {};
	HRESULT hr = S_OK;
	for (int p = 0; p < 2 && SUCCEEDED(hr); p++) {
		hr = dev->CreateShaderResourceView((ID3D11Texture2D *)planes[p], nullptr, &srv[p]);
	}
	if (FAILED(hr)) {
		release_com(srv[0]);
		release_com(srv[1]);
		return -1;
	}
	D3D11_TEXTURE2D_DESC td;
	r->cam.tex[slot]->GetDesc(&td);
	ID3D11DeviceContext4 *ctx = r->cam.ctx;
	// The capture backend's decoder threads share this immediate context.
	r->cam.mt->Enter();
	if (!r->seq_on_cam && r->seq > 0) {
		ctx->Wait(r->cam.ready, r->seq); // the service's upload wrote and signalled last
	}
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(r->cam.vs, nullptr, 0);
	ctx->RSSetState(nullptr);
	ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(nullptr, 0);
	ctx->PSSetShaderResources(0, 2, srv);
	for (uint32_t p = 0; p < 2; p++) {
		D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)(td.Width >> p), (float)(td.Height >> p), 0.0f, 1.0f};
		ctx->RSSetViewports(1, &vp);
		ctx->OMSetRenderTargets(1, &r->cam.rtv[slot][p], nullptr);
		ctx->PSSetShader(r->cam.ps[p], nullptr, 0);
		ctx->Draw(3, 0);
	}
	ID3D11ShaderResourceView *no_srv[2] = {};
	ctx->PSSetShaderResources(0, 2, no_srv);
	ctx->OMSetRenderTargets(0, nullptr, nullptr);
	r->seq_on_cam = true;
	*out_value = ++r->seq;
	ctx->Signal(r->cam.ready, *out_value);
	ctx->Flush();
	r->cam.mt->Leave();
	release_com(srv[0]);
	release_com(srv[1]);
	return 1;
}

extern "C" bool
scam_d3d11_ring_lost(const struct scam_d3d11_ring *r)
{
	return FAILED(r->device->GetDeviceRemovedReason());
}

extern "C" void
scam_d3d11_ring_acquired(struct scam_d3d11_ring *r, uint32_t slot, uint64_t value)
{
	if (slot < SCAM_D3D11_RING_SLOTS) {
		r->acquired[slot] = value;
	}
}

extern "C" void
scam_d3d11_ring_describe(const struct scam_d3d11_ring *r,
                         uint64_t *out_luid,
                         uint32_t *out_dxgi_format,
                         void *out_handles[SCAM_D3D11_RING_SLOTS + 2])
{
	*out_luid = r->luid;
	*out_dxgi_format = (uint32_t)r->format;
	for (uint32_t i = 0; i < SCAM_D3D11_RING_SLOTS + 2; i++) {
		out_handles[i] = r->handles[i];
	}
}
