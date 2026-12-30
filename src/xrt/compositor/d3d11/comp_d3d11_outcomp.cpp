// Copyright 2024-2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  D3D11 output composite implementation (masked 2D-over-3D pass).
 * @author David Fattal
 * @ingroup comp_d3d11
 *
 * #918 Phase 2a. Extracted verbatim from comp_d3d11_renderer's masked composite
 * so the pass no longer reaches through the renderer (and, via the renderer's
 * hand-maintained prefix mirror, through the compositor) for its device. The
 * destination of this pass is the WEAVE TARGET, which Phase 1 already moved to
 * the scanout device under DXR_WEAVE_ON_SCANOUT — so the pass has to be able to
 * live on a device the renderer knows nothing about.
 *
 * Everything here is device-scoped and owned by the unit; the device/context
 * themselves are BORROWED (no AddRef/Release), like comp_d3d11_target's.
 */

#include "comp_d3d11_outcomp.h"
#include "d3d_shared/comp_masked_composite_shaders.h"
#include "d3d11_layer_shaders.h" // multi-screen M6: the rect blit reuses the renderer's shaders

#include "util/u_logging.h"
#include "util/u_misc.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

/*!
 * Masked 2D-over-3D composite constant buffer (unified-2d-3d-compositing #439,
 * Phase 0). Matches `cbuffer CompositeParams : register(b0)` in
 * d3d_shared/comp_masked_composite_shaders.h / shaders/masked_composite.hlsl.
 * 64 bytes; HLSL packs as four float4 rows with no straddle (dst_dims.xy |
 * canvas_origin.xy , canvas_size.xy | mask | mode , opaque_present | pad0 |
 * twod_uv_scale.xy , weave_uv_scale.xy | pad) — note the deliberate `pad0`,
 * which is what keeps `twod_uv_scale` from straddling a 16-byte boundary.
 */
struct CompositeParams
{
	float dst_dims[2];       // destination width,height in px
	float canvas_origin[2];  // 3D canvas sub-rect top-left (px)
	float canvas_size[2];    // 3D canvas sub-rect size (px)
	uint32_t use_rect_mask;  // 1 = Phase 0 analytic rect mask
	uint32_t composite_mode; // COMP_D3D11_COMPOSITE_MODE_*: 0 hard M-lerp, 1 #491 over, 2 zones
	uint32_t opaque_present; // #833/#116: 1 = flatten (DWM completes no blends)
	uint32_t pad0;
	/*!
	 * #918 Phase 2a: region / source extent, for the two inputs addressed BY
	 * PIXEL. 1.0 whenever the input is exactly region-sized, which is every
	 * input on the non-split path; the Local2D bridge plane is panel-sized and
	 * the weave scratch is grow-only, so both need the sub-rect scale.
	 *
	 * There is deliberately no MASK scale. An authored mask maps
	 * STRETCH-TO-REGION — the whole mask texture over the whole region — in the
	 * composite and in the DP publish alike, split and non-split alike. That is
	 * the pre-#918 behavior and the mapping the vendor DP applies, so the mask
	 * is sampled at plain uv and a mask whose dims differ from the region is
	 * never cropped.
	 */
	float twod_uv_scale[2];
	float weave_uv_scale[2];
	uint32_t pad1[2];
};
static_assert(sizeof(CompositeParams) == 64, "CompositeParams must match the HLSL cbuffer packing");

/*!
 * #918 Phase 2a — the uv scale for one PIXEL-ADDRESSED input SRV: how much of it
 * the composite region occupies. Reading the extent off the resource rather than
 * taking it as another parameter is deliberate — a caller that hands in a bigger
 * texture gets the right sub-rect automatically, instead of silently stretching
 * it across the pass. Once per composite call, so the QI cost is per frame, not
 * per pixel.
 *
 * ONLY for inputs whose content is a top-left sub-rect of an over-allocated
 * texture: the panel-sized Local2D bridge plane and the grow-only weave scratch.
 * The MASK is NOT such an input — it maps stretch-to-region and must never be
 * run through this.
 */
static void
outcomp_uv_scale(void *srv_ptr, uint32_t region_w, uint32_t region_h, float out_scale[2])
{
	out_scale[0] = 1.0f;
	out_scale[1] = 1.0f;
	auto *srv = static_cast<ID3D11ShaderResourceView *>(srv_ptr);
	if (srv == nullptr || region_w == 0 || region_h == 0) {
		return;
	}
	ID3D11Resource *res = nullptr;
	srv->GetResource(&res);
	if (res == nullptr) {
		return;
	}
	ID3D11Texture2D *tex = nullptr;
	if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) &&
	    tex != nullptr) {
		D3D11_TEXTURE2D_DESC td = {};
		tex->GetDesc(&td);
		/*
		 * #918 F2/D3: BIDIRECTIONAL. The earlier one-sided `if (Width >
		 * region_w)` silently stretched an input that was SMALLER than the
		 * region across the whole pass instead of addressing it by pixel —
		 * the exact failure the scale exists to prevent, just in the other
		 * direction. Both remaining callers are ≥ the region by construction
		 * (the Local2D plane is panel-sized and the region is clamped to the
		 * panel; the weave scratch is grow-only), so a scale > 1 should be
		 * unreachable — and if it ever happens the CLAMP sampler edge-repeats
		 * rather than sampling garbage.
		 */
		if (td.Width != 0) {
			out_scale[0] = (float)region_w / (float)td.Width;
		}
		if (td.Height != 0) {
			out_scale[1] = (float)region_h / (float)td.Height;
		}
		tex->Release();
	}
	res->Release();
}

/*!
 * The output composite unit.
 */
/*!
 * One alpha probe's private target and its ring of occlusion queries. Two of
 * them: the atlas probe and the 2D-plane probe judge different content on
 * different frames, so their verdicts must not share a ring.
 */
struct outcomp_probe
{
	ID3D11Texture2D *tex;
	ID3D11RenderTargetView *rtv;
	uint32_t w, h;
	ID3D11Query *q[4];
	bool pending[4];
	uint32_t head; //!< next slot to record into
	uint32_t tail; //!< oldest slot that may be pending
};

struct comp_d3d11_outcomp
{
	//! BORROWED device/context — the caller outlives this unit and owns the
	//! references (no AddRef/Release here), same contract as comp_d3d11_target.
	ID3D11Device *dev;
	ID3D11DeviceContext *ctx;

	//! Masked 2D-over-3D composite shaders (#439 Phase 0).
	ID3D11VertexShader *composite_vs;
	ID3D11PixelShader *composite_ps;
	//! Constant buffer for the composite pass (CompositeParams).
	ID3D11Buffer *composite_cb;

	//! Point sampler — the composite samples region-sized inputs 1:1, so any
	//! filtering would be a resampling error, not a smoothing choice.
	ID3D11SamplerState *sampler_point;

	//! Fixed-function state for the pass: no blend (the shader emits the
	//! finished pixel), no cull, no depth.
	ID3D11BlendState *blend_opaque;
	ID3D11RasterizerState *rasterizer_state;
	ID3D11DepthStencilState *depth_stencil_state;

	/*!
	 * SRV-capable scratch snapshot of the weave target's window region, for the
	 * authored-mask lerp (the mask path reads the weave; the target is
	 * RTV-only). Lazily allocated window-sized (#464) and then GROW-ONLY
	 * (#918 F10).
	 *
	 * Grow-only, because two callers ask for two sizes in the same frame under
	 * the output-device split: the deposit half runs at the LIVE window region
	 * and the consume half at the region stamped on the egress slot, which
	 * during a resize drag differ by a frame. Reallocating on every mismatch
	 * made them ping-pong — two full texture rebuilds per frame for the whole
	 * drag. An oversized scratch costs nothing instead: the composite takes the
	 * region explicitly and `weave_uv_scale` addresses the sub-rect, so the
	 * pixels are identical either way.
	 */
	ID3D11Texture2D *weave_scratch;
	ID3D11ShaderResourceView *weave_scratch_srv;
	//! Allocated extent of @ref weave_scratch (0 when unallocated).
	uint32_t weave_scratch_w, weave_scratch_h;
	//! Grow events, reported once at destroy — the number #918 F10 is about.
	uint64_t weave_scratch_reallocs;

	/*!
	 * Multi-screen M6: the scaled rect blit (@ref comp_d3d11_outcomp_blit_rect),
	 * the renderer's projection shaders + linear sampler re-made on this
	 * device. Created on first use; @ref blit_failed latches a failed create
	 * so it is not retried every frame.
	 */
	ID3D11VertexShader *blit_vs;
	ID3D11PixelShader *blit_ps;
	ID3D11Buffer *blit_cb;
	ID3D11SamplerState *sampler_linear;
	bool blit_failed;

	//! Lazy transparency probe (@ref comp_d3d11_outcomp_alpha_probe_record).
	//! Created on first use; @ref probe_failed latches a failed create.
	ID3D11VertexShader *probe_vs;
	ID3D11PixelShader *probe_ps;
	ID3D11Buffer *probe_cb;
	ID3D11SamplerState *probe_sampler;
	struct outcomp_probe probe;
	bool probe_failed;

	//! The 2D plane's twin (@ref comp_d3d11_outcomp_plane_probe_record), on
	//! the shared vertex shader and constant buffer. Same create rule.
	ID3D11PixelShader *plane_probe_ps;
	struct outcomp_probe plane_probe;
	bool plane_probe_failed;
};

#define SAFE_RELEASE(p)                                                                                                \
	do {                                                                                                           \
		if ((p) != nullptr) {                                                                                  \
			(p)->Release();                                                                                \
			(p) = nullptr;                                                                                 \
		}                                                                                                      \
	} while (0)

static void
outcomp_probe_release(struct outcomp_probe *pr)
{
	for (int i = 0; i < 4; i++) {
		SAFE_RELEASE(pr->q[i]);
	}
	SAFE_RELEASE(pr->rtv);
	SAFE_RELEASE(pr->tex);
}

/*!
 * Compile @p source once per process and hand out the bytecode (AddRef'd; the
 * caller releases it as before). D3DCompile costs ~15 ms per unit on the CPU,
 * and a unit is made per window object in the D3D11 service, under the render
 * lock: the running windows waited that long every time a window opened
 * (ADR-067). Bytecode does not depend on the device, so one compile serves every
 * unit; the sources are static strings, so the pointer is the key.
 */
static xrt_result_t
outcomp_compile_shader(const char *source, const char *entry, const char *target, ID3DBlob **out_blob)
{
	struct cached
	{
		const char *source;
		const char *entry;
		const char *target;
		ID3DBlob *blob; // kept for the life of the process
	};
	static std::mutex s_mutex;
	static std::vector<cached> s_cache;

	std::lock_guard<std::mutex> lock(s_mutex);
	for (const cached &e : s_cache) {
		if (e.source == source && strcmp(e.entry, entry) == 0 && strcmp(e.target, target) == 0) {
			e.blob->AddRef();
			*out_blob = e.blob;
			return XRT_SUCCESS;
		}
	}

	ID3DBlob *errors = nullptr;
	HRESULT hr =
	    D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, entry, target, 0, 0, out_blob, &errors);
	if (FAILED(hr)) {
		if (errors != nullptr) {
			U_LOG_E("Shader compile error: %s", (char *)errors->GetBufferPointer());
			errors->Release();
		}
		return XRT_ERROR_D3D;
	}
	if (errors != nullptr) {
		errors->Release();
	}
	(*out_blob)->AddRef();
	s_cache.push_back({source, entry, target, *out_blob});
	return XRT_SUCCESS;
}

// (Re)allocate an SRV-capable DEFAULT-usage scratch texture + SRV to the
// given dims/format (no-op when it already matches). Returns false on
// allocation failure (with *tex/*srv released and nulled).
//
// #918: takes the device explicitly — it moved here with weave_scratch, its
// only consumer, so the snapshot is always allocated on the composite's device.
static bool
d3d11_ensure_srv_scratch(ID3D11Device *device,
                         ID3D11Texture2D **tex,
                         ID3D11ShaderResourceView **srv,
                         uint32_t w,
                         uint32_t h,
                         DXGI_FORMAT fmt,
                         const char *what)
{
	bool need_alloc = *tex == nullptr;
	if (!need_alloc) {
		D3D11_TEXTURE2D_DESC cur;
		(*tex)->GetDesc(&cur);
		need_alloc = (cur.Width != w || cur.Height != h || cur.Format != fmt);
	}
	if (!need_alloc) {
		return true;
	}
	if (*srv != nullptr) {
		(*srv)->Release();
		*srv = nullptr;
	}
	if (*tex != nullptr) {
		(*tex)->Release();
		*tex = nullptr;
	}
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w;
	td.Height = h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = fmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	HRESULT hr = device->CreateTexture2D(&td, nullptr, tex);
	if (FAILED(hr) || *tex == nullptr) {
		U_LOG_W("%s: scratch alloc (%ux%u fmt=%u) failed: 0x%08x", what, w, h, fmt, hr);
		return false;
	}
	hr = device->CreateShaderResourceView(*tex, nullptr, srv);
	if (FAILED(hr) || *srv == nullptr) {
		U_LOG_W("%s: scratch SRV failed: 0x%08x", what, hr);
		(*tex)->Release();
		*tex = nullptr;
		return false;
	}
	return true;
}

extern "C" xrt_result_t
comp_d3d11_outcomp_create(void *device, void *context, struct comp_d3d11_outcomp **out_outcomp)
{
	if (device == nullptr || context == nullptr || out_outcomp == nullptr) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	struct comp_d3d11_outcomp *oc = U_TYPED_CALLOC(struct comp_d3d11_outcomp);
	if (oc == nullptr) {
		return XRT_ERROR_ALLOCATION;
	}
	oc->dev = static_cast<ID3D11Device *>(device);
	oc->ctx = static_cast<ID3D11DeviceContext *>(context);

	ID3DBlob *blob = nullptr;

	// Masked 2D-over-3D composite vertex shader (#439 Phase 0).
	xrt_result_t xret = outcomp_compile_shader(masked_composite_vs_source, "VSMain", "vs_5_0", &blob);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Failed to compile composite vertex shader");
		comp_d3d11_outcomp_destroy(&oc);
		return xret;
	}
	HRESULT hr =
	    oc->dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &oc->composite_vs);
	blob->Release();
	if (FAILED(hr)) {
		U_LOG_E("Failed to create composite vertex shader: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	// Masked 2D-over-3D composite pixel shader (#439 Phase 0).
	xret = outcomp_compile_shader(masked_composite_ps_source, "PSMain", "ps_5_0", &blob);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Failed to compile composite pixel shader");
		comp_d3d11_outcomp_destroy(&oc);
		return xret;
	}
	hr = oc->dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &oc->composite_ps);
	blob->Release();
	if (FAILED(hr)) {
		U_LOG_E("Failed to create composite pixel shader: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	// Composite constant buffer (#439 Phase 0).
	D3D11_BUFFER_DESC compCbDesc = {};
	compCbDesc.ByteWidth = sizeof(CompositeParams);
	compCbDesc.Usage = D3D11_USAGE_DYNAMIC;
	compCbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	compCbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	hr = oc->dev->CreateBuffer(&compCbDesc, nullptr, &oc->composite_cb);
	if (FAILED(hr)) {
		U_LOG_E("Failed to create composite constant buffer: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	// Point sampler.
	D3D11_SAMPLER_DESC sampDesc = {};
	sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	hr = oc->dev->CreateSamplerState(&sampDesc, &oc->sampler_point);
	if (FAILED(hr)) {
		U_LOG_E("Failed to create point sampler: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	// Opaque blend state (BlendEnable FALSE; the rest of the desc is the
	// renderer's alpha desc with blending switched off, kept identical so the
	// write mask and alpha ops stay what they always were).
	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.RenderTarget[0].BlendEnable = FALSE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	hr = oc->dev->CreateBlendState(&blendDesc, &oc->blend_opaque);
	if (FAILED(hr)) {
		U_LOG_E("Failed to create opaque blend state: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	// Rasterizer state.
	D3D11_RASTERIZER_DESC rasterDesc = {};
	rasterDesc.FillMode = D3D11_FILL_SOLID;
	rasterDesc.CullMode = D3D11_CULL_NONE;
	rasterDesc.FrontCounterClockwise = FALSE;
	rasterDesc.DepthClipEnable = TRUE;
	hr = oc->dev->CreateRasterizerState(&rasterDesc, &oc->rasterizer_state);
	if (FAILED(hr)) {
		U_LOG_E("Failed to create rasterizer state: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	// Depth stencil state.
	D3D11_DEPTH_STENCIL_DESC dsDesc = {};
	dsDesc.DepthEnable = FALSE;
	dsDesc.StencilEnable = FALSE;
	hr = oc->dev->CreateDepthStencilState(&dsDesc, &oc->depth_stencil_state);
	if (FAILED(hr)) {
		U_LOG_E("Failed to create depth stencil state: 0x%08x", hr);
		comp_d3d11_outcomp_destroy(&oc);
		return XRT_ERROR_D3D;
	}

	*out_outcomp = oc;
	return XRT_SUCCESS;
}

extern "C" void
comp_d3d11_outcomp_destroy(struct comp_d3d11_outcomp **outcomp_ptr)
{
	if (outcomp_ptr == nullptr || *outcomp_ptr == nullptr) {
		return;
	}
	struct comp_d3d11_outcomp *oc = *outcomp_ptr;

	/*
	 * #918 F10: grow events for the whole session. A resize drag should cost a
	 * handful (one per new high-water mark), never two a frame.
	 *
	 * Behind DXR_XBRIDGE_DIAG with the rest of the #918 evidence, deliberately:
	 * this unit is on the NON-split path too, and the split-off WARN class set is
	 * diffed against the merge base as an acceptance check. A diagnostic for a
	 * split concern must not add a class to a session that has no split.
	 */
	if (oc->weave_scratch_reallocs > 0) {
		const char *diag = getenv("DXR_XBRIDGE_DIAG");
		if (diag != nullptr && *diag == '1') {
			U_LOG_W("D3D11 outcomp: weave scratch grew %llu time(s), final %ux%u (#918 F10)",
			        (unsigned long long)oc->weave_scratch_reallocs, oc->weave_scratch_w,
			        oc->weave_scratch_h);
		}
	}

	outcomp_probe_release(&oc->plane_probe);
	SAFE_RELEASE(oc->plane_probe_ps);
	outcomp_probe_release(&oc->probe);
	SAFE_RELEASE(oc->probe_sampler);
	SAFE_RELEASE(oc->probe_cb);
	SAFE_RELEASE(oc->probe_ps);
	SAFE_RELEASE(oc->probe_vs);
	SAFE_RELEASE(oc->sampler_linear);
	SAFE_RELEASE(oc->blit_cb);
	SAFE_RELEASE(oc->blit_ps);
	SAFE_RELEASE(oc->blit_vs);
	SAFE_RELEASE(oc->weave_scratch_srv);
	SAFE_RELEASE(oc->weave_scratch);
	SAFE_RELEASE(oc->depth_stencil_state);
	SAFE_RELEASE(oc->rasterizer_state);
	SAFE_RELEASE(oc->blend_opaque);
	SAFE_RELEASE(oc->sampler_point);
	SAFE_RELEASE(oc->composite_cb);
	SAFE_RELEASE(oc->composite_ps);
	SAFE_RELEASE(oc->composite_vs);
	// dev/ctx are borrowed — never released here.

	free(oc);
	*outcomp_ptr = nullptr;
}

extern "C" bool
comp_d3d11_outcomp_ensure_weave_scratch(struct comp_d3d11_outcomp *outcomp,
                                        uint32_t w,
                                        uint32_t h,
                                        uint32_t dxgi_format)
{
	if (outcomp == nullptr || w == 0 || h == 0) {
		return false;
	}
	/*
	 * #918 F10 — GROW-ONLY within a session. A scratch that already covers the
	 * request is kept: the composite takes the region explicitly and scales the
	 * weave uv into the sub-rect, so an oversized scratch produces identical
	 * pixels. What it buys is that the deposit and consume halves — which under
	 * the split legitimately ask for two different regions in one frame during a
	 * resize — can no longer ping-pong the allocation.
	 *
	 * A FORMAT change is not a grow: the snapshot has to match the target, so
	 * that one still reallocates (it happens on a target rebuild, not per frame).
	 */
	if (outcomp->weave_scratch != nullptr) {
		D3D11_TEXTURE2D_DESC cur;
		outcomp->weave_scratch->GetDesc(&cur);
		if (cur.Format == static_cast<DXGI_FORMAT>(dxgi_format) && cur.Width >= w && cur.Height >= h) {
			return true;
		}
		// Grow to the high-water mark in BOTH axes so a taller-then-wider
		// sequence costs two allocations, not an alternating series.
		if (cur.Format == static_cast<DXGI_FORMAT>(dxgi_format)) {
			w = (cur.Width > w) ? cur.Width : w;
			h = (cur.Height > h) ? cur.Height : h;
		}
	}
	if (!d3d11_ensure_srv_scratch(outcomp->dev, &outcomp->weave_scratch, &outcomp->weave_scratch_srv, w, h,
	                              static_cast<DXGI_FORMAT>(dxgi_format), "local2d weave")) {
		outcomp->weave_scratch_w = 0;
		outcomp->weave_scratch_h = 0;
		return false;
	}
	outcomp->weave_scratch_w = w;
	outcomp->weave_scratch_h = h;
	outcomp->weave_scratch_reallocs++;
	return true;
}

extern "C" void *
comp_d3d11_outcomp_snapshot_weave(struct comp_d3d11_outcomp *outcomp,
                                  void *dst_texture,
                                  uint32_t region_w,
                                  uint32_t region_h)
{
	if (outcomp == nullptr || outcomp->weave_scratch == nullptr || dst_texture == nullptr) {
		return nullptr;
	}

	/*
	 * Snapshot the window region of the weave (the DP wrote dst; RT≠SRV, so the
	 * lerp reads this copy — impl doc §3 step 2).
	 *
	 * #918 F6: clamp the box to min(src, dst). An oversized `CopySubresourceRegion`
	 * box is not an error the runtime sees — D3D11 DROPS the call silently — so an
	 * unclamped box hands the composite whatever the scratch happened to hold.
	 */
	D3D11_TEXTURE2D_DESC sd;
	static_cast<ID3D11Texture2D *>(dst_texture)->GetDesc(&sd);
	uint32_t w = region_w, h = region_h;
	if (w > sd.Width) {
		w = sd.Width;
	}
	if (h > sd.Height) {
		h = sd.Height;
	}
	if (w > outcomp->weave_scratch_w) {
		w = outcomp->weave_scratch_w;
	}
	if (h > outcomp->weave_scratch_h) {
		h = outcomp->weave_scratch_h;
	}
	if (w == 0 || h == 0) {
		return nullptr;
	}
	D3D11_BOX sbox = {0, 0, 0, w, h, 1};
	outcomp->ctx->CopySubresourceRegion(outcomp->weave_scratch, 0, 0, 0, 0,
	                                    static_cast<ID3D11Texture2D *>(dst_texture), 0, &sbox);
	return outcomp->weave_scratch_srv;
}

extern "C" xrt_result_t
comp_d3d11_outcomp_composite_2d_masked(struct comp_d3d11_outcomp *outcomp,
                                       void *dst_texture,
                                       void *twod_srv,
                                       void *mask_srv,
                                       void *weave_srv,
                                       uint32_t region_w,
                                       uint32_t region_h,
                                       int32_t cx,
                                       int32_t cy,
                                       uint32_t cw,
                                       uint32_t ch,
                                       uint32_t composite_mode,
                                       bool opaque_present)
{
	if (outcomp == nullptr || dst_texture == nullptr || twod_srv == nullptr) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	// The authored-mask path lerps against the weave, so it must be readable.
	if (mask_srv != nullptr && weave_srv == nullptr) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	ID3D11Texture2D *dst = static_cast<ID3D11Texture2D *>(dst_texture);

	// Temporary RTV on the weave target (which already holds the weave).
	ID3D11RenderTargetView *rtv = nullptr;
	HRESULT hr = outcomp->dev->CreateRenderTargetView(dst, nullptr, &rtv);
	if (FAILED(hr)) {
		U_LOG_E("composite_2d_masked: failed to create RTV: 0x%08x", hr);
		return XRT_ERROR_D3D;
	}

	// Bind weave target as RTV (no depth — the rect path discards inside the
	// canvas so those weaved pixels stay untouched; the mask path lerps
	// against the weave snapshot in t2).
	outcomp->ctx->OMSetRenderTargets(1, &rtv, nullptr);

	// #464: the composite region is window-sized at the top-left anchor of
	// the (worst-case-allocated) surface; pixels beyond it are never written.
	// The full-screen triangle's uv [0,1] spans the viewport, so region-sized
	// SRVs sample 1:1. Phase 0 passes region == dst dims (full surface).
	D3D11_VIEWPORT vp = {};
	vp.Width = static_cast<float>(region_w);
	vp.Height = static_cast<float>(region_h);
	vp.MaxDepth = 1.0f;
	outcomp->ctx->RSSetViewports(1, &vp);

	// Full-screen triangle (3 verts pulled from SV_VertexID), opaque output
	// + point sampling → byte-identical to the strip CopySubresourceRegion.
	outcomp->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	outcomp->ctx->IASetInputLayout(nullptr);
	outcomp->ctx->VSSetShader(outcomp->composite_vs, nullptr, 0);
	outcomp->ctx->PSSetShader(outcomp->composite_ps, nullptr, 0);
	outcomp->ctx->RSSetState(outcomp->rasterizer_state);
	outcomp->ctx->OMSetDepthStencilState(outcomp->depth_stencil_state, 0);
	outcomp->ctx->OMSetBlendState(outcomp->blend_opaque, nullptr, 0xFFFFFFFF);
	outcomp->ctx->PSSetSamplers(0, 1, &outcomp->sampler_point);

	// t0 = 2D layer, t1 = authored mask (Phase 1), t2 = weave snapshot
	// (Phase 1). t1/t2 stay NULL on the Phase 0 rect path — the shader never
	// samples them when use_rect_mask is set.
	ID3D11ShaderResourceView *srvs[3] = {
	    static_cast<ID3D11ShaderResourceView *>(twod_srv),
	    static_cast<ID3D11ShaderResourceView *>(mask_srv),
	    static_cast<ID3D11ShaderResourceView *>(weave_srv),
	};
	outcomp->ctx->PSSetShaderResources(0, 3, srvs);

	CompositeParams params = {};
	params.dst_dims[0] = static_cast<float>(region_w);
	params.dst_dims[1] = static_cast<float>(region_h);
	params.canvas_origin[0] = static_cast<float>(cx);
	params.canvas_origin[1] = static_cast<float>(cy);
	params.canvas_size[0] = static_cast<float>(cw);
	params.canvas_size[1] = static_cast<float>(ch);
	// Phase 0: hard rect mask derived from the canvas. Phase 1: sample the
	// authored mask and run the lerp.
	params.use_rect_mask = (mask_srv == nullptr) ? 1 : 0;
	params.composite_mode = composite_mode; // LERP / ALPHA_OVER (#491) / ZONES (ADR-027)
	// #833/#116 — the flatten needs the weave, so it stays off on the rect path.
	params.opaque_present = (mask_srv != nullptr && opaque_present) ? 1 : 0;
	/*
	 * #918 Phase 2a: the Local2D bridge plane is panel-sized and the weave
	 * scratch is grow-only (#918 F10), so both carry the region in a top-left
	 * sub-rect and their uv scales into it. The MASK deliberately gets no
	 * scale — it maps stretch-to-region, so it is sampled at plain uv whatever
	 * its dims are.
	 */
	outcomp_uv_scale(twod_srv, region_w, region_h, params.twod_uv_scale);
	outcomp_uv_scale(weave_srv, region_w, region_h, params.weave_uv_scale);

	D3D11_MAPPED_SUBRESOURCE mapped;
	hr = outcomp->ctx->Map(outcomp->composite_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
	if (FAILED(hr)) {
		// A stale CB could write the 2D layer over the canvas — bail and let
		// the caller fall back to the strip copy.
		U_LOG_E("composite_2d_masked: failed to map constant buffer: 0x%08x", hr);
		rtv->Release();
		return XRT_ERROR_D3D;
	}
	memcpy(mapped.pData, &params, sizeof(params));
	outcomp->ctx->Unmap(outcomp->composite_cb, 0);
	outcomp->ctx->PSSetConstantBuffers(0, 1, &outcomp->composite_cb);

	outcomp->ctx->Draw(3, 0);

	// Unbind SRVs + RTV to avoid read/write hazard warnings — the dst is the
	// DP's weave target and gets copied/sampled downstream (shared-texture
	// readback, capture) while still in flight.
	ID3D11ShaderResourceView *null_srvs[3] = {nullptr, nullptr, nullptr};
	outcomp->ctx->PSSetShaderResources(0, 3, null_srvs);
	ID3D11RenderTargetView *null_rtv = nullptr;
	outcomp->ctx->OMSetRenderTargets(1, &null_rtv, nullptr);

	rtv->Release();
	return XRT_SUCCESS;
}

/*!
 * Create the blit's shaders, constant buffer and linear sampler on first use.
 * The same HLSL and sampler desc as comp_d3d11_renderer's, so a flat-2D fill
 * on the output device matches the one the renderer draws off the split.
 */
static bool
outcomp_ensure_blit(struct comp_d3d11_outcomp *oc)
{
	if (oc->blit_vs != nullptr && oc->blit_ps != nullptr && oc->blit_cb != nullptr &&
	    oc->sampler_linear != nullptr) {
		return true;
	}
	if (oc->blit_failed) {
		return false;
	}
	oc->blit_failed = true; // cleared on success below

	ID3DBlob *blob = nullptr;
	if (outcomp_compile_shader(projection_vs_source, "VSMain", "vs_5_0", &blob) != XRT_SUCCESS) {
		U_LOG_E("D3D11 outcomp: blit vertex shader compile failed");
		return false;
	}
	HRESULT hr =
	    oc->dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &oc->blit_vs);
	blob->Release();
	if (FAILED(hr)) {
		U_LOG_E("D3D11 outcomp: blit vertex shader create failed: 0x%08x", hr);
		return false;
	}
	if (outcomp_compile_shader(projection_ps_source, "PSMain", "ps_5_0", &blob) != XRT_SUCCESS) {
		U_LOG_E("D3D11 outcomp: blit pixel shader compile failed");
		return false;
	}
	hr = oc->dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &oc->blit_ps);
	blob->Release();
	if (FAILED(hr)) {
		U_LOG_E("D3D11 outcomp: blit pixel shader create failed: 0x%08x", hr);
		return false;
	}

	D3D11_BUFFER_DESC cb = {};
	cb.ByteWidth = sizeof(LayerConstants);
	cb.Usage = D3D11_USAGE_DYNAMIC;
	cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	hr = oc->dev->CreateBuffer(&cb, nullptr, &oc->blit_cb);
	if (FAILED(hr)) {
		U_LOG_E("D3D11 outcomp: blit constant buffer create failed: 0x%08x", hr);
		return false;
	}

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	hr = oc->dev->CreateSamplerState(&sd, &oc->sampler_linear);
	if (FAILED(hr)) {
		U_LOG_E("D3D11 outcomp: linear sampler create failed: 0x%08x", hr);
		return false;
	}
	oc->blit_failed = false;
	return true;
}

extern "C" xrt_result_t
comp_d3d11_outcomp_blit_rect_flip(struct comp_d3d11_outcomp *outcomp,
                                  void *src_srv,
                                  int32_t src_x,
                                  int32_t src_y,
                                  uint32_t src_w,
                                  uint32_t src_h,
                                  bool flip_y,
                                  void *rtv,
                                  int32_t dst_x,
                                  int32_t dst_y,
                                  uint32_t dst_w,
                                  uint32_t dst_h)
{
	if (outcomp == nullptr || src_srv == nullptr || rtv == nullptr || src_w == 0 || src_h == 0 || dst_w == 0 ||
	    dst_h == 0) {
		return XRT_ERROR_D3D;
	}
	if (!outcomp_ensure_blit(outcomp)) {
		return XRT_ERROR_D3D;
	}
	ID3D11DeviceContext *ctx = outcomp->ctx;
	auto *srv = static_cast<ID3D11ShaderResourceView *>(src_srv);
	auto *target_rtv = static_cast<ID3D11RenderTargetView *>(rtv);

	// The source rect in normalised texture space needs the texture's size.
	ID3D11Resource *res = nullptr;
	srv->GetResource(&res);
	if (res == nullptr) {
		return XRT_ERROR_D3D;
	}
	D3D11_TEXTURE2D_DESC desc = {};
	static_cast<ID3D11Texture2D *>(res)->GetDesc(&desc);
	res->Release();
	if (desc.Width == 0 || desc.Height == 0) {
		return XRT_ERROR_D3D;
	}

	ctx->OMSetRenderTargets(1, &target_rtv, nullptr);
	D3D11_VIEWPORT vp = {};
	vp.TopLeftX = static_cast<float>(dst_x);
	vp.TopLeftY = static_cast<float>(dst_y);
	vp.Width = static_cast<float>(dst_w);
	vp.Height = static_cast<float>(dst_h);
	vp.MaxDepth = 1.0f;
	ctx->RSSetViewports(1, &vp);
	// Scissor is off in this rasterizer state; the viewport alone confines a
	// fullscreen strip to the destination rect.
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->IASetInputLayout(nullptr);
	ctx->VSSetShader(outcomp->blit_vs, nullptr, 0);
	ctx->PSSetShader(outcomp->blit_ps, nullptr, 0);
	ctx->RSSetState(outcomp->rasterizer_state);
	ctx->OMSetDepthStencilState(outcomp->depth_stencil_state, 0);
	ctx->OMSetBlendState(outcomp->blend_opaque, nullptr, 0xFFFFFFFF);
	ctx->PSSetSamplers(0, 1, &outcomp->sampler_linear);
	ctx->PSSetShaderResources(0, 1, &srv);

	LayerConstants constants = {};
	constants.mvp[0] = 1.0f;
	constants.mvp[5] = 1.0f;
	constants.mvp[10] = 1.0f;
	constants.mvp[15] = 1.0f;
	constants.post_transform[0] = static_cast<float>(src_x) / static_cast<float>(desc.Width);
	constants.post_transform[1] = static_cast<float>(src_y) / static_cast<float>(desc.Height);
	constants.post_transform[2] = static_cast<float>(src_w) / static_cast<float>(desc.Width);
	constants.post_transform[3] = static_cast<float>(src_h) / static_cast<float>(desc.Height);
	if (flip_y) {
		// The strip's v runs from the bottom edge of the source rect to its top.
		constants.post_transform[1] += constants.post_transform[3];
		constants.post_transform[3] = -constants.post_transform[3];
	}
	constants.color_scale[0] = 1.0f;
	constants.color_scale[1] = 1.0f;
	constants.color_scale[2] = 1.0f;
	constants.color_scale[3] = 1.0f;

	D3D11_MAPPED_SUBRESOURCE mapped;
	HRESULT hr = ctx->Map(outcomp->blit_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
	if (FAILED(hr)) {
		return XRT_ERROR_D3D;
	}
	memcpy(mapped.pData, &constants, sizeof(constants));
	ctx->Unmap(outcomp->blit_cb, 0);
	ctx->VSSetConstantBuffers(0, 1, &outcomp->blit_cb);
	ctx->PSSetConstantBuffers(0, 1, &outcomp->blit_cb);

	ctx->Draw(4, 0);

	ID3D11ShaderResourceView *null_srv = nullptr;
	ctx->PSSetShaderResources(0, 1, &null_srv);
	return XRT_SUCCESS;
}

extern "C" xrt_result_t
comp_d3d11_outcomp_blit_rect(struct comp_d3d11_outcomp *outcomp,
                             void *src_srv,
                             int32_t src_x,
                             int32_t src_y,
                             uint32_t src_w,
                             uint32_t src_h,
                             void *rtv,
                             int32_t dst_x,
                             int32_t dst_y,
                             uint32_t dst_w,
                             uint32_t dst_h)
{
	return comp_d3d11_outcomp_blit_rect_flip(outcomp, src_srv, src_x, src_y, src_w, src_h, /*flip_y=*/false, rtv,
	                                         dst_x, dst_y, dst_w, dst_h);
}

extern "C" bool
comp_d3d11_outcomp_prepare_blit(struct comp_d3d11_outcomp *outcomp)
{
	return outcomp != nullptr && outcomp_ensure_blit(outcomp);
}


/*
 * ---------------------------------------------------------------------------
 * Lazy transparency probe.
 * ---------------------------------------------------------------------------
 */
static const char *probe_shader_source = R"(
cbuffer ProbeParams : register(b0)
{
	float2 uv_scale; // probe uv (0..1) -> atlas uv of the block centre
	float2 texel;    // one atlas texel in uv
	float2 uv_max;   // centre of the content's last texel, in uv
	float2 pad;
};
Texture2D atlas : register(t0);
SamplerState lin : register(s0);

struct VSOut
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID)
{
	VSOut o;
	o.uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(o.uv.x * 2.0 - 1.0, 1.0 - o.uv.y * 2.0, 0.0, 1.0);
	return o;
}

// One probe pixel = one 4x4 texel block. Four bilinear taps on the corners
// between its 2x2 quads average every texel of the block exactly once, and the
// MIN of the four is below 1 as soon as any one texel is.
float4 PSMain(VSOut i) : SV_Target
{
	float2 c = i.uv * uv_scale;
	float a = 1.0;
	a = min(a, atlas.SampleLevel(lin, min(c + texel * float2(-1.0, -1.0), uv_max), 0).a);
	a = min(a, atlas.SampleLevel(lin, min(c + texel * float2(1.0, -1.0), uv_max), 0).a);
	a = min(a, atlas.SampleLevel(lin, min(c + texel * float2(-1.0, 1.0), uv_max), 0).a);
	a = min(a, atlas.SampleLevel(lin, min(c + texel * float2(1.0, 1.0), uv_max), 0).a);
	// 8-bit alpha 254/255 in one texel of a quad reads 0.99902.
	clip(0.9995 - a);
	return float4(1.0, 1.0, 1.0, 1.0);
}
)";

/*
 * The 2D plane's probe. What the window shows see-through after the masked
 * composite over an OPAQUE weave (masked_composite.hlsl, no flatten): LERP
 * outputs M * 1 + (1 - M) * a and ZONES a + (1 - a) * M, so in both modes
 * 1 - alpha = (1 - M) * (1 - a). The plane's own alpha is not enough: it is 0
 * wherever no 2D layer was drawn, also where the mask shows the weave.
 *
 * Per texel, not averaged: a 2D band that ends exactly where the mask turns to
 * the weave has a = 0 and M = 0 in neighbouring texels, and the product of two
 * averages would call that edge see-through. Each input is addressed as the
 * composite addresses it: the plane by pixel, the mask stretched to the region.
 */
static const char *plane_probe_ps_source = R"(
cbuffer PlaneProbeParams : register(b0)
{
	uint2 region;      // composite region, px
	float2 inv_region; // 1 / region
	float4 pad;
};
Texture2D twod : register(t0);
Texture2D mask : register(t1);
SamplerState pt : register(s0);

struct VSOut
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 PSMain(VSOut i) : SV_Target
{
	int2 base = int2(i.pos.xy) * 4;
	int2 last = int2(region) - 1;
	float t = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			int2 p = min(base + int2(x, y), last);
			float a = twod.Load(int3(p, 0)).a;
			[branch] if (a < 0.998)
			{
				float M = saturate(mask.SampleLevel(pt, (float2(p) + 0.5) * inv_region, 0).r);
				t = max(t, (1.0 - M) * (1.0 - a));
			}
		}
	}
	clip(t - 0.00196); // half an 8-bit step: less rounds to an alpha of 255
	return float4(1.0, 1.0, 1.0, 1.0);
}
)";

struct PlaneProbeParams
{
	uint32_t region[2];
	float inv_region[2];
	float pad[4];
};

struct ProbeParams
{
	float uv_scale[2];
	float texel[2];
	float uv_max[2];
	float pad[2];
};

static_assert(sizeof(PlaneProbeParams) == sizeof(ProbeParams), "the two probes share one constant buffer");

static HRESULT
outcomp_probe_create_queries(struct comp_d3d11_outcomp *oc, struct outcomp_probe *pr)
{
	HRESULT hr = S_OK;
	for (int i = 0; SUCCEEDED(hr) && i < 4; i++) {
		D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION, 0};
		hr = oc->dev->CreateQuery(&qd, &pr->q[i]);
	}
	return hr;
}

static bool
outcomp_probe_init(struct comp_d3d11_outcomp *oc)
{
	if (oc->probe_ps != nullptr) {
		return true;
	}
	if (oc->probe_failed) {
		return false;
	}
	oc->probe_failed = true; // cleared on full success
	ID3DBlob *vsb = nullptr;
	ID3DBlob *psb = nullptr;
	if (outcomp_compile_shader(probe_shader_source, "VSMain", "vs_5_0", &vsb) != XRT_SUCCESS ||
	    outcomp_compile_shader(probe_shader_source, "PSMain", "ps_5_0", &psb) != XRT_SUCCESS) {
		SAFE_RELEASE(vsb);
		SAFE_RELEASE(psb);
		return false;
	}
	HRESULT hr = oc->dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &oc->probe_vs);
	if (SUCCEEDED(hr)) {
		hr = oc->dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &oc->probe_ps);
	}
	SAFE_RELEASE(vsb);
	SAFE_RELEASE(psb);
	if (SUCCEEDED(hr)) {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = sizeof(ProbeParams);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		hr = oc->dev->CreateBuffer(&bd, nullptr, &oc->probe_cb);
	}
	if (SUCCEEDED(hr)) {
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		hr = oc->dev->CreateSamplerState(&sd, &oc->probe_sampler);
	}
	if (SUCCEEDED(hr)) {
		hr = outcomp_probe_create_queries(oc, &oc->probe);
	}
	if (FAILED(hr)) {
		U_LOG_E("D3D11 outcomp: alpha probe unavailable (0x%08x)", (unsigned)hr);
		SAFE_RELEASE(oc->probe_ps); // probe_ps is the "ready" marker
		return false;
	}
	oc->probe_failed = false;
	return true;
}

//! Make @p pr's private target cover @p content_w x @p content_h at one pixel per 4x4 block.
static bool
outcomp_probe_ensure_target(struct comp_d3d11_outcomp *oc,
                            struct outcomp_probe *pr,
                            uint32_t content_w,
                            uint32_t content_h)
{
	const uint32_t pw = (content_w + 3) / 4;
	const uint32_t ph = (content_h + 3) / 4;
	if (pr->tex != nullptr && pr->w == pw && pr->h == ph) {
		return true;
	}
	SAFE_RELEASE(pr->rtv);
	SAFE_RELEASE(pr->tex);
	D3D11_TEXTURE2D_DESC d = {};
	d.Width = pw;
	d.Height = ph;
	d.MipLevels = 1;
	d.ArraySize = 1;
	d.Format = DXGI_FORMAT_R8_UNORM;
	d.SampleDesc.Count = 1;
	d.Usage = D3D11_USAGE_DEFAULT;
	d.BindFlags = D3D11_BIND_RENDER_TARGET;
	if (FAILED(oc->dev->CreateTexture2D(&d, nullptr, &pr->tex)) ||
	    FAILED(oc->dev->CreateRenderTargetView(pr->tex, nullptr, &pr->rtv))) {
		SAFE_RELEASE(pr->rtv);
		SAFE_RELEASE(pr->tex);
		return false;
	}
	pr->w = pw;
	pr->h = ph;
	return true;
}

//! The probe draw: @p params into the shared constant buffer, @p ps over @p
//! srvs into @p pr's target, under its next query (the caller checked it is free).
static bool
outcomp_probe_draw(struct comp_d3d11_outcomp *oc,
                   struct outcomp_probe *pr,
                   ID3D11PixelShader *ps,
                   ID3D11SamplerState *sampler,
                   const void *params,
                   ID3D11ShaderResourceView *const *srvs,
                   uint32_t srv_count)
{
	ID3D11DeviceContext *ctx = oc->ctx;
	D3D11_MAPPED_SUBRESOURCE m = {};
	if (FAILED(ctx->Map(oc->probe_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		return false;
	}
	memcpy(m.pData, params, sizeof(ProbeParams));
	ctx->Unmap(oc->probe_cb, 0);

	D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)pr->w, (float)pr->h, 0.0f, 1.0f};
	ctx->OMSetRenderTargets(1, &pr->rtv, nullptr);
	ctx->RSSetViewports(1, &vp);
	ctx->OMSetBlendState(oc->blend_opaque, nullptr, 0xffffffffu);
	ctx->OMSetDepthStencilState(oc->depth_stencil_state, 0);
	ctx->RSSetState(oc->rasterizer_state);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->IASetInputLayout(nullptr);
	ctx->VSSetShader(oc->probe_vs, nullptr, 0);
	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 1, &oc->probe_cb);
	ctx->PSSetSamplers(0, 1, &sampler);
	ctx->PSSetShaderResources(0, srv_count, srvs);

	const uint32_t slot = pr->head % 4;
	ctx->Begin(pr->q[slot]);
	ctx->Draw(3, 0);
	ctx->End(pr->q[slot]);
	pr->pending[slot] = true;
	pr->head++;

	ID3D11ShaderResourceView *none_srv[2] = {nullptr, nullptr};
	ctx->PSSetShaderResources(0, srv_count, none_srv);
	ID3D11RenderTargetView *none_rtv = nullptr;
	ctx->OMSetRenderTargets(1, &none_rtv, nullptr);
	return true;
}

//! The oldest finished verdict of @p pr, if any. Never blocks, never flushes.
static bool
outcomp_probe_read(struct comp_d3d11_outcomp *oc, struct outcomp_probe *pr, uint64_t *out_transparent_blocks)
{
	const uint32_t slot = pr->tail % 4;
	if (pr->tail == pr->head || !pr->pending[slot]) {
		return false;
	}
	UINT64 samples = 0;
	if (oc->ctx->GetData(pr->q[slot], &samples, sizeof(samples), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
		return false;
	}
	pr->pending[slot] = false;
	pr->tail++;
	*out_transparent_blocks = (uint64_t)samples;
	return true;
}

extern "C" bool
comp_d3d11_outcomp_alpha_probe_init(struct comp_d3d11_outcomp *oc)
{
	return oc != nullptr && outcomp_probe_init(oc);
}

extern "C" void
comp_d3d11_outcomp_alpha_probe_record(struct comp_d3d11_outcomp *oc, void *srv_ptr, uint32_t content_w, uint32_t content_h)
{
	auto *srv = static_cast<ID3D11ShaderResourceView *>(srv_ptr);
	if (oc == nullptr || srv == nullptr || content_w == 0 || content_h == 0 || !outcomp_probe_init(oc)) {
		return;
	}
	if (oc->probe.pending[oc->probe.head % 4]) {
		return; // four verdicts unread: skip this frame rather than reuse a live query
	}
	ID3D11Resource *res = nullptr;
	srv->GetResource(&res);
	ID3D11Texture2D *tex = nullptr;
	if (res != nullptr) {
		res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex));
		res->Release();
	}
	if (tex == nullptr) {
		return;
	}
	D3D11_TEXTURE2D_DESC td = {};
	tex->GetDesc(&td);
	tex->Release();
	if (td.Width == 0 || td.Height == 0) {
		return;
	}
	if (content_w > td.Width) {
		content_w = td.Width;
	}
	if (content_h > td.Height) {
		content_h = td.Height;
	}
	if (!outcomp_probe_ensure_target(oc, &oc->probe, content_w, content_h)) {
		return;
	}

	struct ProbeParams p = {};
	// Probe pixel centre (i + 0.5) / pw -> atlas texel 4 * i + 2: block centre.
	p.uv_scale[0] = (float)(oc->probe.w * 4) / (float)td.Width;
	p.uv_scale[1] = (float)(oc->probe.h * 4) / (float)td.Height;
	p.texel[0] = 1.0f / (float)td.Width;
	p.texel[1] = 1.0f / (float)td.Height;
	p.uv_max[0] = ((float)content_w - 0.5f) / (float)td.Width;
	p.uv_max[1] = ((float)content_h - 0.5f) / (float)td.Height;
	(void)outcomp_probe_draw(oc, &oc->probe, oc->probe_ps, oc->probe_sampler, &p, &srv, 1);
}

extern "C" bool
comp_d3d11_outcomp_alpha_probe_read(struct comp_d3d11_outcomp *oc, uint64_t *out_transparent_blocks)
{
	if (oc == nullptr || out_transparent_blocks == nullptr || oc->probe_ps == nullptr) {
		return false;
	}
	return outcomp_probe_read(oc, &oc->probe, out_transparent_blocks);
}

static bool
outcomp_plane_probe_init(struct comp_d3d11_outcomp *oc)
{
	if (oc->plane_probe_ps != nullptr) {
		return true;
	}
	// The vertex shader and the constant buffer are the atlas probe's.
	if (oc->plane_probe_failed || !outcomp_probe_init(oc)) {
		return false;
	}
	oc->plane_probe_failed = true; // cleared on full success
	HRESULT hr = outcomp_probe_create_queries(oc, &oc->plane_probe);
	ID3DBlob *psb = nullptr;
	if (SUCCEEDED(hr) && outcomp_compile_shader(plane_probe_ps_source, "PSMain", "ps_5_0", &psb) != XRT_SUCCESS) {
		hr = E_FAIL;
	}
	if (SUCCEEDED(hr)) {
		hr = oc->dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr,
		                                &oc->plane_probe_ps);
	}
	SAFE_RELEASE(psb);
	if (FAILED(hr)) {
		U_LOG_E("D3D11 outcomp: 2D-plane alpha probe unavailable (0x%08x)", (unsigned)hr);
		SAFE_RELEASE(oc->plane_probe_ps); // the "ready" marker
		return false;
	}
	oc->plane_probe_failed = false;
	return true;
}

extern "C" bool
comp_d3d11_outcomp_plane_probe_record(
    struct comp_d3d11_outcomp *oc, void *twod_srv, void *mask_srv, uint32_t region_w, uint32_t region_h)
{
	if (oc == nullptr || twod_srv == nullptr || mask_srv == nullptr || region_w == 0 || region_h == 0 ||
	    !outcomp_plane_probe_init(oc)) {
		return false;
	}
	if (oc->plane_probe.pending[oc->plane_probe.head % 4] ||
	    !outcomp_probe_ensure_target(oc, &oc->plane_probe, region_w, region_h)) {
		return false;
	}
	struct PlaneProbeParams p = {};
	p.region[0] = region_w;
	p.region[1] = region_h;
	p.inv_region[0] = 1.0f / (float)region_w;
	p.inv_region[1] = 1.0f / (float)region_h;
	ID3D11ShaderResourceView *srvs[2] = {
	    static_cast<ID3D11ShaderResourceView *>(twod_srv),
	    static_cast<ID3D11ShaderResourceView *>(mask_srv),
	};
	return outcomp_probe_draw(oc, &oc->plane_probe, oc->plane_probe_ps, oc->sampler_point, &p, srvs, 2);
}

extern "C" bool
comp_d3d11_outcomp_plane_probe_read(struct comp_d3d11_outcomp *oc, uint64_t *out_transparent_blocks)
{
	if (oc == nullptr || out_transparent_blocks == nullptr || oc->plane_probe_ps == nullptr) {
		return false;
	}
	return outcomp_probe_read(oc, &oc->plane_probe, out_transparent_blocks);
}
