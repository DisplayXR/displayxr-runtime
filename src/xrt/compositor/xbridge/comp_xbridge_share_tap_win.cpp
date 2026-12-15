// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  ADR-061 arm 2: the Windows body of the in-process share tap, the
 *         NT-shared ring the fill arm copies its pre-weave views into (see the
 *         contract in comp_xbridge_share_tap.h).
 * @ingroup comp_xbridge
 */

#include "comp_xbridge_share_tap.h"

#include "xrt/xrt_stereo_camera.h"

#include "util/u_logging.h"
#include "util/u_share_link.h"
#include "util/comp_cursor_look.h"
#include "util/comp_texture_target_win32.h"
#include "d3d_shared/comp_cursor_shaders.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <shellscalingapi.h>

#include <wil/com.h>

#include <cmath>
#include <cstring>
#include <new>

//! Half a commit of slack on the schedule, so commit jitter does not cost a frame.
#define SHARE_TAP_SLACK_NS (8 * 1000 * 1000)

struct comp_xbridge_share_tap
{
	wil::com_ptr<ID3D11Device> device;
	wil::com_ptr<ID3D11DeviceContext> context;
	wil::com_ptr<ID3D11DeviceContext4> context4;
	wil::com_ptr<ID3D11Device5> device5;

	wil::com_ptr<ID3D11Texture2D> slot[XRT_SHARE_LINK_RING_SLOTS];
	wil::com_ptr<ID3D11Fence> fence;
	HANDLE slot_handle[XRT_SHARE_LINK_RING_SLOTS];
	HANDLE fence_handle;
	uint64_t fence_value;

	bool has_ring;
	uint32_t ring_generation;
	uint32_t ring_stream_generation;
	uint32_t ring_format;
	uint32_t content_w, content_h;
	bool ring_flip_y, ring_linear;
	uint32_t next_slot;

	uint32_t content_generation;
	bool last_mono;
	int64_t next_due_ns;

	bool warned_create;
	bool warned_format;
	uint64_t n_frames;

	// The OS pointer in the shared copy, built on the first frame that shows it.
	struct comp_cursor_look look;
	uint64_t look_generation;
	bool cursor_failed;
	wil::com_ptr<ID3D11VertexShader> cursor_vs;
	wil::com_ptr<ID3D11PixelShader> cursor_ps;
	wil::com_ptr<ID3D11Buffer> cursor_cb;
	wil::com_ptr<ID3D11SamplerState> cursor_sampler;
	wil::com_ptr<ID3D11BlendState> cursor_blend;
	wil::com_ptr<ID3D11RasterizerState> cursor_raster;
	wil::com_ptr<ID3D11Texture2D> cursor_tex;
	wil::com_ptr<ID3D11ShaderResourceView> cursor_srv, cursor_srv_srgb;
	wil::com_ptr<ID3D11RenderTargetView> slot_rtv[XRT_SHARE_LINK_RING_SLOTS];
};

//! The UNORM format of a family: slots hold the atlas's bytes untouched, the
//! service reads them raw and is told the encoding. 0 when it has none here.
static DXGI_FORMAT
ring_format_for(DXGI_FORMAT f)
{
	switch (f) {
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	default: return DXGI_FORMAT_UNKNOWN;
	}
}

static void
ring_release(struct comp_xbridge_share_tap *t)
{
	for (uint32_t i = 0; i < XRT_SHARE_LINK_RING_SLOTS; i++) {
		t->slot_rtv[i].reset();
		t->slot[i].reset();
		if (t->slot_handle[i] != nullptr) {
			CloseHandle(t->slot_handle[i]);
			t->slot_handle[i] = nullptr;
		}
	}
	t->fence.reset();
	if (t->fence_handle != nullptr) {
		CloseHandle(t->fence_handle);
		t->fence_handle = nullptr;
	}
	t->fence_value = 0;
	t->has_ring = false;
}

static bool
ring_create(struct comp_xbridge_share_tap *t,
            const struct xrt_share_link_poll *poll,
            const struct comp_xbridge_share_tap_frame *frame,
            DXGI_FORMAT format)
{
	ring_release(t);

	D3D11_TEXTURE2D_DESC d = {};
	d.Width = frame->content_width * 2;
	d.Height = frame->content_height;
	d.MipLevels = 1;
	d.ArraySize = 1;
	d.Format = format;
	d.SampleDesc.Count = 1;
	d.Usage = D3D11_USAGE_DEFAULT;
	d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	HRESULT hr = S_OK;
	for (uint32_t i = 0; i < XRT_SHARE_LINK_RING_SLOTS && SUCCEEDED(hr); i++) {
		hr = t->device->CreateTexture2D(&d, nullptr, t->slot[i].put());
		if (SUCCEEDED(hr)) {
			wil::com_ptr<IDXGIResource1> res;
			hr = t->slot[i]->QueryInterface(IID_PPV_ARGS(res.put()));
			if (SUCCEEDED(hr)) {
				hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
				                             nullptr, &t->slot_handle[i]);
			}
		}
	}
	if (SUCCEEDED(hr)) {
		hr = t->device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(t->fence.put()));
	}
	if (SUCCEEDED(hr)) {
		hr = t->fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &t->fence_handle);
	}
	if (FAILED(hr)) {
		if (!t->warned_create) {
			t->warned_create = true;
			U_LOG_W("ADR-061 in-process share tap: ring %ux%u format %d failed (0x%08lx)", d.Width, d.Height,
			        (int)format, (unsigned long)hr);
		}
		ring_release(t);
		return false;
	}

	struct xrt_share_link_ring_desc desc = {};
	desc.generation = ++t->ring_generation;
	desc.stream_generation = poll->stream_generation;
	desc.format = (uint32_t)format;
	desc.slot_width = d.Width;
	desc.slot_height = d.Height;
	desc.content_width = frame->content_width;
	desc.content_height = frame->content_height;
	desc.flip_y = frame->flip_y ? 1 : 0;
	desc.encoding_is_linear = frame->encoding_is_linear ? 1 : 0;
	desc.slot_count = XRT_SHARE_LINK_RING_SLOTS;

	xrt_graphics_buffer_handle_t handles[XRT_SHARE_LINK_RING_SLOTS];
	for (uint32_t i = 0; i < XRT_SHARE_LINK_RING_SLOTS; i++) {
		handles[i] = t->slot_handle[i];
	}
	xrt_result_t xret = u_share_link_publish_ring(&desc, handles, XRT_SHARE_LINK_RING_SLOTS, t->fence_handle);
	if (xret != XRT_SUCCESS) {
		U_LOG_W("ADR-061 in-process share tap: publishing ring %u failed (%d)", desc.generation, (int)xret);
		ring_release(t);
		return false;
	}

	t->has_ring = true;
	t->ring_stream_generation = poll->stream_generation;
	t->ring_format = (uint32_t)format;
	t->content_w = frame->content_width;
	t->content_h = frame->content_height;
	t->ring_flip_y = frame->flip_y;
	t->ring_linear = frame->encoding_is_linear;
	t->next_slot = 0;
	U_LOG_W("ADR-061 in-process share tap: ring %u: 3 x %ux%u format %d, stream generation %u, flip %d, linear %d",
	        desc.generation, d.Width, d.Height, (int)format, poll->stream_generation, (int)frame->flip_y,
	        (int)frame->encoding_is_linear);
	return true;
}

//! The pointer pass, once per tap; a device that cannot build it never draws one.
static bool
cursor_pipeline_ensure(struct comp_xbridge_share_tap *t)
{
	if (t->cursor_ps) {
		return true;
	}
	if (t->cursor_failed || t->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
		t->cursor_failed = true;
		return false;
	}
	t->cursor_failed = true; // cleared on success
	wil::com_ptr<ID3DBlob> vsb, psb;
	if (FAILED(D3DCompile(cursor_quad_vs_source, strlen(cursor_quad_vs_source), nullptr, nullptr, nullptr, "main",
	                      "vs_5_0", 0, 0, vsb.put(), nullptr)) ||
	    FAILED(D3DCompile(cursor_quad_ps_source, strlen(cursor_quad_ps_source), nullptr, nullptr, nullptr, "main",
	                      "ps_5_0", 0, 0, psb.put(), nullptr)) ||
	    FAILED(t->device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr,
	                                         t->cursor_vs.put())) ||
	    FAILED(t->device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr,
	                                        t->cursor_ps.put()))) {
		U_LOG_W("ADR-061 in-process share tap: the pointer pass will not build; shares carry no OS pointer");
		t->cursor_ps.reset();
		return false;
	}
	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = sizeof(CursorQuadConstants);
	bd.Usage = D3D11_USAGE_DEFAULT;
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	// The default look is premultiplied (comp_cursor_look).
	D3D11_BLEND_DESC bld = {};
	bld.RenderTarget[0].BlendEnable = TRUE;
	bld.RenderTarget[0].SrcBlend = bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	bld.RenderTarget[0].DestBlend = bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	bld.RenderTarget[0].BlendOp = bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	D3D11_RASTERIZER_DESC rd = {};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = TRUE;
	rd.ScissorEnable = TRUE; // a zones frame clips the pointer to its zone
	if (FAILED(t->device->CreateBuffer(&bd, nullptr, t->cursor_cb.put())) ||
	    FAILED(t->device->CreateSamplerState(&sd, t->cursor_sampler.put())) ||
	    FAILED(t->device->CreateBlendState(&bld, t->cursor_blend.put())) ||
	    FAILED(t->device->CreateRasterizerState(&rd, t->cursor_raster.put()))) {
		t->cursor_ps.reset();
		return false;
	}
	t->cursor_failed = false;
	return true;
}

/*!
 * Where the shown OS pointer sits in @p hwnd's client area, and that monitor's
 * scale. Call under a per-monitor-v2 pin so every value is in physical pixels,
 * whatever the host's awareness (docs/reference/dpi-awareness.md).
 */
static bool
cursor_locate(struct comp_xbridge_share_tap *t, HWND hwnd, HCURSOR *cursor, POINT *pt, SIZE *client, float *scale)
{
	CURSORINFO ci = {};
	ci.cbSize = sizeof(ci);
	if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || ci.hCursor == nullptr ||
	    (void *)ci.hCursor == t->look.os_blank) {
		return false;
	}
	HWND under = WindowFromPoint(ci.ptScreenPos);
	if (under == nullptr || GetAncestor(under, GA_ROOT) != GetAncestor(hwnd, GA_ROOT)) {
		return false; // another window covers it
	}
	POINT org = {};
	if (!comp_texture_target_client_origin_win32(hwnd, &org, client)) {
		return false;
	}
	pt->x = ci.ptScreenPos.x - org.x;
	pt->y = ci.ptScreenPos.y - org.y;
	if (pt->x < 0 || pt->y < 0 || pt->x >= client->cx || pt->y >= client->cy) {
		return false;
	}
	// The pointer's monitor, not the window's DPI: an unaware window reports 96 at
	// any scale, and a window can span monitors.
	UINT dpi_x = 0, dpi_y = 0;
	const HMONITOR mon = MonitorFromPoint(ci.ptScreenPos, MONITOR_DEFAULTTONEAREST);
	*scale =
	    SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y)) && dpi_y != 0 ? dpi_y / 96.0f : 1.0f;
	*cursor = ci.hCursor;
	return true;
}

/*!
 * Draw the OS pointer into slot @p n at the screen plane, the same spot in both
 * halves, while Windows shows it over the frame window's client area, and in a
 * zones frame only over a 3D zone. A pointer the runtime draws itself
 * (XR_DXR_cursor_depth) is already in the atlas, and the app hides the OS one
 * meanwhile, so it is never drawn twice.
 */
static void
cursor_draw(struct comp_xbridge_share_tap *t, uint32_t n, const struct comp_xbridge_share_tap_frame *frame)
{
	const HWND hwnd = static_cast<HWND>(frame->hwnd);
	HCURSOR cursor = nullptr;
	POINT pt = {};
	SIZE client = {};
	float scale = 1.0f;
	const comp_texture_target_pfn_set_thread_dpi_ctx set_ctx = comp_texture_target_dpi_setter();
	const DPI_AWARENESS_CONTEXT prev =
	    set_ctx != nullptr ? set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) : nullptr;
	const bool shown = cursor_locate(t, hwnd, &cursor, &pt, &client, &scale);
	if (prev != nullptr) {
		set_ctx(prev);
	}
	if (!shown || !comp_cursor_look_update(&t->look, scale) || t->look.rgba == nullptr ||
	    (void *)cursor == t->look.os_blank || !cursor_pipeline_ensure(t)) {
		return;
	}
	struct xrt_normalized_rect clip = {0.0f, 0.0f, 1.0f, 1.0f};
	if (frame->zone_count > 0) {
		const float u = (float)pt.x / (float)client.cx, v = (float)pt.y / (float)client.cy;
		const struct xrt_normalized_rect *in = nullptr;
		for (uint32_t k = 0; k < frame->zone_count; k++) {
			const struct xrt_normalized_rect *z = &frame->zones[k];
			if (u >= z->x && u < z->x + z->w && v >= z->y && v < z->y + z->h) {
				in = z; // the last one is drawn over the others
			}
		}
		if (in == nullptr) {
			return; // over 2D, which the share does not carry
		}
		clip = *in;
	}
	if (!t->cursor_tex || t->look_generation != t->look.generation) {
		t->cursor_srv.reset();
		t->cursor_srv_srgb.reset();
		t->cursor_tex.reset();
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = t->look.w;
		td.Height = t->look.h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init = {t->look.rgba, t->look.w * 4, 0};
		D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
		vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		vd.Texture2D.MipLevels = 1;
		vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		D3D11_SHADER_RESOURCE_VIEW_DESC vds = vd;
		vds.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		if (FAILED(t->device->CreateTexture2D(&td, &init, t->cursor_tex.put())) ||
		    FAILED(t->device->CreateShaderResourceView(t->cursor_tex.get(), &vd, t->cursor_srv.put())) ||
		    FAILED(t->device->CreateShaderResourceView(t->cursor_tex.get(), &vds, t->cursor_srv_srgb.put()))) {
			t->cursor_tex.reset();
			return;
		}
		t->look_generation = t->look.generation;
	}
	if (!t->slot_rtv[n] &&
	    FAILED(t->device->CreateRenderTargetView(t->slot[n].get(), nullptr, t->slot_rtv[n].put()))) {
		return;
	}

	// Tile-normalised corners (comp_cursor_shaders.h): the tile is the client area.
	// Sized from the look's declared height, not its image: the fallback arrow is
	// rasterised larger than it shows.
	const float h_px = t->look.height_pt * scale;
	const float w = h_px * t->look.aspect / (float)client.cx, h = h_px / (float)client.cy;
	const float x0 = (float)pt.x / (float)client.cx - t->look.hot_u * w;
	const float y0 = (float)pt.y / (float)client.cy - t->look.hot_v * h;
	const float xy[4][2] = {{x0, y0}, {x0, y0 + h}, {x0 + w, y0}, {x0 + w, y0 + h}};
	const float uv[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
	CursorQuadConstants q = {};
	for (uint32_t k = 0; k < 4; k++) {
		q.corners[k][0] = xy[k][0];
		q.corners[k][1] = t->ring_flip_y ? 1.0f - xy[k][1] : xy[k][1];
		q.corners[k][2] = uv[k][0];
		q.corners[k][3] = uv[k][1];
	}

	ID3D11DeviceContext *ctx = t->context.get();

	// This is the caller's context, and on the non-hub D3D11 path the DP weaves
	// next into the render target bound on it. Save exactly what the Set calls
	// below change and put it back after the draw: keep the two lists in step.
	wil::com_ptr<ID3D11InputLayout> old_layout;
	D3D11_PRIMITIVE_TOPOLOGY old_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	wil::com_ptr<ID3D11VertexShader> old_vs;
	wil::com_ptr<ID3D11Buffer> old_vs_cb;
	wil::com_ptr<ID3D11HullShader> old_hs;
	wil::com_ptr<ID3D11DomainShader> old_ds;
	wil::com_ptr<ID3D11GeometryShader> old_gs;
	wil::com_ptr<ID3D11PixelShader> old_ps;
	wil::com_ptr<ID3D11ShaderResourceView> old_srv;
	wil::com_ptr<ID3D11SamplerState> old_smp;
	wil::com_ptr<ID3D11RasterizerState> old_raster;
	wil::com_ptr<ID3D11BlendState> old_blend;
	FLOAT old_blend_factor[4] = {};
	UINT old_sample_mask = 0xffffffff;
	wil::com_ptr<ID3D11DepthStencilState> old_depth;
	UINT old_stencil_ref = 0;
	ID3D11RenderTargetView *old_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	wil::com_ptr<ID3D11DepthStencilView> old_dsv;
	D3D11_VIEWPORT old_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT old_vp_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_RECT old_scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT old_scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	ctx->IAGetInputLayout(old_layout.put());
	ctx->IAGetPrimitiveTopology(&old_topology);
	ctx->VSGetShader(old_vs.put(), nullptr, nullptr);
	ctx->VSGetConstantBuffers(0, 1, old_vs_cb.put());
	ctx->HSGetShader(old_hs.put(), nullptr, nullptr);
	ctx->DSGetShader(old_ds.put(), nullptr, nullptr);
	ctx->GSGetShader(old_gs.put(), nullptr, nullptr);
	ctx->PSGetShader(old_ps.put(), nullptr, nullptr);
	ctx->PSGetShaderResources(0, 1, old_srv.put());
	ctx->PSGetSamplers(0, 1, old_smp.put());
	ctx->RSGetState(old_raster.put());
	ctx->RSGetViewports(&old_vp_count, old_vps);
	ctx->RSGetScissorRects(&old_scissor_count, old_scissors);
	ctx->OMGetBlendState(old_blend.put(), old_blend_factor, &old_sample_mask);
	ctx->OMGetDepthStencilState(old_depth.put(), &old_stencil_ref);
	ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs, old_dsv.put());

	ctx->UpdateSubresource(t->cursor_cb.get(), 0, nullptr, &q, 0, 0);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->VSSetShader(t->cursor_vs.get(), nullptr, 0);
	ID3D11Buffer *cb = t->cursor_cb.get();
	ctx->VSSetConstantBuffers(0, 1, &cb);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);
	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(t->cursor_ps.get(), nullptr, 0);
	// A linear ring decodes the sRGB-encoded look; an encoded one takes it as stored.
	ID3D11ShaderResourceView *srv = t->ring_linear ? t->cursor_srv_srgb.get() : t->cursor_srv.get();
	ctx->PSSetShaderResources(0, 1, &srv);
	ID3D11SamplerState *smp = t->cursor_sampler.get();
	ctx->PSSetSamplers(0, 1, &smp);
	ctx->RSSetState(t->cursor_raster.get());
	ctx->OMSetBlendState(t->cursor_blend.get(), nullptr, 0xffffffff);
	ctx->OMSetDepthStencilState(nullptr, 0);
	ID3D11RenderTargetView *rtv = t->slot_rtv[n].get();
	ctx->OMSetRenderTargets(1, &rtv, nullptr);
	const float cw = (float)t->content_w, ch = (float)t->content_h;
	const float clip_y = t->ring_flip_y ? 1.0f - (clip.y + clip.h) : clip.y;
	for (uint32_t e = 0; e < 2; e++) {
		const float x = (float)(e * t->content_w);
		D3D11_VIEWPORT vp = {x, 0.0f, cw, ch, 0.0f, 1.0f};
		ctx->RSSetViewports(1, &vp);
		const D3D11_RECT sr = {(LONG)floorf(x + clip.x * cw), (LONG)floorf(clip_y * ch),
		                       (LONG)ceilf(x + (clip.x + clip.w) * cw), (LONG)ceilf((clip_y + clip.h) * ch)};
		ctx->RSSetScissorRects(1, &sr);
		ctx->Draw(4, 0);
	}

	// Shader resources before render targets, so no SRV/RTV hazard on the way back.
	ID3D11ShaderResourceView *srv_back = old_srv.get();
	ctx->PSSetShaderResources(0, 1, &srv_back);
	ID3D11SamplerState *smp_back = old_smp.get();
	ctx->PSSetSamplers(0, 1, &smp_back);
	ctx->PSSetShader(old_ps.get(), nullptr, 0);
	ctx->GSSetShader(old_gs.get(), nullptr, 0);
	ctx->DSSetShader(old_ds.get(), nullptr, 0);
	ctx->HSSetShader(old_hs.get(), nullptr, 0);
	ID3D11Buffer *cb_back = old_vs_cb.get();
	ctx->VSSetConstantBuffers(0, 1, &cb_back);
	ctx->VSSetShader(old_vs.get(), nullptr, 0);
	ctx->IASetInputLayout(old_layout.get());
	ctx->IASetPrimitiveTopology(old_topology);
	ctx->RSSetState(old_raster.get());
	ctx->RSSetViewports(old_vp_count, old_vps);
	ctx->RSSetScissorRects(old_scissor_count, old_scissors);
	ctx->OMSetBlendState(old_blend.get(), old_blend_factor, old_sample_mask);
	ctx->OMSetDepthStencilState(old_depth.get(), old_stencil_ref);
	ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs, old_dsv.get());
	for (ID3D11RenderTargetView *v : old_rtvs) {
		if (v != nullptr) {
			v->Release();
		}
	}
}

extern "C" xrt_result_t
xbridge_share_tap_begin(const struct comp_xbridge_share_tap_info *info, struct comp_xbridge_share_tap **out_tap)
{
	if (out_tap != nullptr) {
		*out_tap = nullptr;
	}
	uint8_t luid[XRT_LUID_SIZE] = {};
	bool luid_valid = false;
	if (info != nullptr && info->luid_valid) {
		std::memcpy(luid, info->luid, XRT_LUID_SIZE);
		luid_valid = true;
	}
	ID3D11Device *device = info != nullptr ? static_cast<ID3D11Device *>(info->device) : nullptr;
	ID3D11DeviceContext *context = info != nullptr ? static_cast<ID3D11DeviceContext *>(info->context) : nullptr;

	if (device != nullptr && !luid_valid) {
		wil::com_ptr<IDXGIDevice> dxgi;
		wil::com_ptr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC ad = {};
		if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgi.put()))) && SUCCEEDED(dxgi->GetAdapter(adapter.put())) &&
		    SUCCEEDED(adapter->GetDesc(&ad))) {
			std::memcpy(luid, &ad.AdapterLuid, XRT_LUID_SIZE);
			luid_valid = true;
		}
	}

	uint32_t reason = info != nullptr ? info->unavailable_reason : (uint32_t)XRT_APP_SHARE_UNAVAILABLE_NO_TAP;
	wil::com_ptr<ID3D11Device5> device5;
	wil::com_ptr<ID3D11DeviceContext4> context4;
	if (reason == 0 && (device == nullptr || context == nullptr ||
	                    FAILED(device->QueryInterface(IID_PPV_ARGS(device5.put()))) ||
	                    FAILED(context->QueryInterface(IID_PPV_ARGS(context4.put()))))) {
		reason = XRT_APP_SHARE_UNAVAILABLE_NO_TAP; // no shared fences on this device
	}
	if (reason != 0) {
		u_share_link_set_tap(false, reason, luid, luid_valid);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	auto *t = new (std::nothrow) comp_xbridge_share_tap();
	if (t == nullptr) {
		u_share_link_set_tap(false, XRT_APP_SHARE_UNAVAILABLE_NO_TAP, luid, luid_valid);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	t->device = device;
	t->context = context;
	t->context4 = std::move(context4);
	t->device5 = std::move(device5);
	u_share_link_set_tap(true, 0, luid, luid_valid);
	U_LOG_W("ADR-061 in-process share tap: offered");
	if (out_tap != nullptr) {
		*out_tap = t;
	}
	return XRT_SUCCESS;
}

extern "C" xrt_result_t
xbridge_share_tap_commit(struct comp_xbridge_share_tap *t, const struct comp_xbridge_share_tap_frame *frame)
{
	if (t == nullptr) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	struct xrt_share_link_poll poll = {};
	if (!u_share_link_poll(&poll) || poll.state != XRT_SHARE_LINK_STATE_SHARE_REQUESTED) {
		if (t->has_ring) {
			ring_release(t); // no wait: the service holds its own references
		}
		return XRT_SUCCESS;
	}

	const int64_t now = frame->commit_ns;
	if (now < t->next_due_ns - SHARE_TAP_SLACK_NS) {
		return XRT_SUCCESS;
	}
	if (frame->atlas == nullptr || frame->content_width == 0 || frame->content_height == 0 || frame->tile_columns == 0 ||
	    frame->tile_rows == 0 || frame->view_count == 0) {
		return XRT_SUCCESS;
	}

	ID3D11Texture2D *atlas = static_cast<ID3D11Texture2D *>(frame->atlas);
	D3D11_TEXTURE2D_DESC ad = {};
	atlas->GetDesc(&ad);
	const DXGI_FORMAT format = ring_format_for(ad.Format);
	if (format == DXGI_FORMAT_UNKNOWN) {
		if (!t->warned_format) {
			t->warned_format = true;
			U_LOG_W("ADR-061 in-process share tap: atlas format %d cannot be shared", (int)ad.Format);
		}
		return XRT_SUCCESS;
	}

	if (!t->has_ring || t->ring_stream_generation != poll.stream_generation || t->ring_format != (uint32_t)format ||
	    t->content_w != frame->content_width || t->content_h != frame->content_height ||
	    t->ring_flip_y != frame->flip_y || t->ring_linear != frame->encoding_is_linear) {
		if (!ring_create(t, &poll, frame, format)) {
			return XRT_ERROR_ALLOCATION;
		}
		// Compile as the share starts, not mid-share on the first pointer frame.
		if (frame->hwnd != nullptr) {
			cursor_pipeline_ensure(t);
		}
	}

	const bool mono = frame->active_view_count == 1 || frame->view_count == 1;
	uint32_t vl = 0, vr = 0;
	if (!mono) {
		if (frame->view_count > 2) {
			vl = frame->view_count / 2 - 1;
			vr = frame->view_count / 2;
		} else {
			vr = 1;
		}
	}

	const uint32_t sx = frame->tile_stride_x != 0 ? frame->tile_stride_x : frame->atlas_width / frame->tile_columns;
	const uint32_t sy = frame->tile_stride_y != 0 ? frame->tile_stride_y : frame->atlas_height / frame->tile_rows;
	const uint32_t views[2] = {vl, vr};
	D3D11_BOX box[2];
	for (uint32_t e = 0; e < 2; e++) {
		const uint32_t col = views[e] % frame->tile_columns;
		const uint32_t row = views[e] / frame->tile_columns;
		box[e].left = col * sx;
		box[e].top = row * sy;
		box[e].front = 0;
		box[e].right = box[e].left + frame->content_width;
		box[e].bottom = box[e].top + frame->content_height;
		box[e].back = 1;
		if (box[e].right > ad.Width || box[e].bottom > ad.Height) {
			return XRT_SUCCESS; // a layout the atlas does not hold this frame
		}
	}

	// The producer's write has to land first. GPU-side, this thread does not block.
	if (frame->wait_fence != nullptr && frame->wait_fence_value != 0) {
		t->context4->Wait(static_cast<ID3D11Fence *>(frame->wait_fence), frame->wait_fence_value);
	}
	IDXGIKeyedMutex *km = static_cast<IDXGIKeyedMutex *>(frame->keyed_mutex);
	if (km != nullptr && km->AcquireSync(0, 0) != S_OK) {
		return XRT_SUCCESS; // the weave side holds it: skip, the next frame is due at once
	}

	ID3D11Texture2D *dst = t->slot[t->next_slot].get();
	t->context->CopySubresourceRegion(dst, 0, 0, 0, 0, atlas, 0, &box[0]);
	t->context->CopySubresourceRegion(dst, 0, frame->content_width, 0, 0, atlas, 0, &box[1]);
	if (km != nullptr) {
		km->ReleaseSync(0);
	}
	if (frame->hwnd != nullptr) {
		cursor_draw(t, t->next_slot, frame);
	}

	t->fence_value++;
	t->context4->Signal(t->fence.get(), t->fence_value);
	t->context->Flush(); // what lets the service's queue ever see the signal

	if (mono != t->last_mono) {
		t->last_mono = mono;
		t->content_generation++;
	}
	struct xrt_share_link_frame out = {};
	out.generation = t->ring_generation;
	out.slot = t->next_slot;
	out.fence_value = t->fence_value;
	out.commit_ns = frame->commit_ns;
	out.zero_disparity_shift_frac = frame->zero_disparity_shift_frac;
	out.mono = mono ? 1 : 0;
	out.content_generation = t->content_generation;

	struct xrt_share_link_poll reply = {};
	xrt_result_t xret = u_share_link_frame_ready(&out, &reply);
	if (xret != XRT_SUCCESS) {
		ring_release(t); // the link went: the next SHARE_REQUESTED makes a new ring
		return xret;
	}

	t->next_slot = (t->next_slot + 1) % XRT_SHARE_LINK_RING_SLOTS;
	const int64_t period = poll.fps > 0.0f ? (int64_t)(1e9f / poll.fps) : 0;
	// Fell behind (the app stalled): restart the schedule, no catching up.
	t->next_due_ns = t->next_due_ns + period < now ? now + period : t->next_due_ns + period;
	if (t->n_frames++ == 0) {
		U_LOG_W("ADR-061 in-process share tap: first frame: atlas %ux%u format %d, grid %ux%u, views %u (pair %u,%u), "
		        "content %ux%u, stride %ux%u",
		        ad.Width, ad.Height, (int)ad.Format, frame->tile_columns, frame->tile_rows, frame->view_count, vl, vr,
		        frame->content_width, frame->content_height, sx, sy);
	}
	return XRT_SUCCESS;
}

extern "C" bool
xbridge_share_tap_active(const struct comp_xbridge_share_tap *t)
{
	return t != nullptr && t->has_ring;
}

extern "C" void
xbridge_share_tap_end(struct comp_xbridge_share_tap **tap_ptr)
{
	if (tap_ptr == nullptr || *tap_ptr == nullptr) {
		return;
	}
	struct comp_xbridge_share_tap *t = *tap_ptr;
	*tap_ptr = nullptr;
	U_LOG_W("ADR-061 in-process share tap: ended after %llu frames", (unsigned long long)t->n_frames);
	ring_release(t);
	comp_cursor_look_fini(&t->look);
	u_share_link_set_tap(false, XRT_APP_SHARE_UNAVAILABLE_NO_TAP, nullptr, false);
	delete t;
}
