// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The 2D plane's alpha probe against the composite it predicts.
 *
 * The lazy present chain asks "does the 2D composited over an opaque weave
 * leave the window see-through?" and comp_d3d11_outcomp_plane_probe_record
 * answers it without compositing. So the oracle is the composite itself: run
 * the real masked pass over an opaque weave, read the pixels back, and the
 * probe must say see-through exactly when one of them has alpha < 255.
 *
 * WARP, so no GPU; SKIPs if no D3D11 device exists at all.
 */

#include "d3d11/comp_d3d11_outcomp.h"

#include "catch_amalgamated.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// Not multiples of the probe's 4x4 block, and a plane larger than the region
// (it is panel-sized), so edges and the sub-rect are part of every case.
constexpr uint32_t kRegionW = 61, kRegionH = 35;
constexpr uint32_t kPlaneW = 96, kPlaneH = 64;

struct Fixture
{
	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> ctx;
	struct comp_d3d11_outcomp *oc = nullptr;

	~Fixture()
	{
		comp_d3d11_outcomp_destroy(&oc);
	}

	bool
	setup()
	{
		HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
		                               &dev, nullptr, &ctx);
		return SUCCEEDED(hr);
	}

	ComPtr<ID3D11Texture2D>
	texture(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t bpp, const void *pixels, UINT bind, D3D11_USAGE usage)
	{
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = w;
		d.Height = h;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Usage = usage;
		d.BindFlags = bind;
		d.CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ : 0;
		D3D11_SUBRESOURCE_DATA init = {pixels, w * bpp, 0};
		ComPtr<ID3D11Texture2D> t;
		REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, pixels != nullptr ? &init : nullptr, &t)));
		return t;
	}

	ComPtr<ID3D11ShaderResourceView>
	srv(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t bpp, const void *pixels)
	{
		ComPtr<ID3D11Texture2D> t =
		    texture(fmt, w, h, bpp, pixels, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT);
		ComPtr<ID3D11ShaderResourceView> v;
		REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(t.Get(), nullptr, &v)));
		return v;
	}

	//! Does the composite over an opaque weave hold a pixel with alpha < 255?
	bool
	composite_see_through(ID3D11ShaderResourceView *twod, ID3D11ShaderResourceView *mask, uint32_t mode)
	{
		std::vector<uint32_t> weave(kRegionW * kRegionH, 0xff808080u);
		ComPtr<ID3D11ShaderResourceView> weave_srv =
		    srv(DXGI_FORMAT_R8G8B8A8_UNORM, kRegionW, kRegionH, 4, weave.data());
		ComPtr<ID3D11Texture2D> dst = texture(DXGI_FORMAT_R8G8B8A8_UNORM, kRegionW, kRegionH, 4, nullptr,
		                                      D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT);
		REQUIRE(comp_d3d11_outcomp_composite_2d_masked(oc, dst.Get(), twod, mask, weave_srv.Get(), kRegionW,
		                                               kRegionH, 0, 0, kRegionW, kRegionH, mode,
		                                               false) == XRT_SUCCESS);
		ComPtr<ID3D11Texture2D> staging =
		    texture(DXGI_FORMAT_R8G8B8A8_UNORM, kRegionW, kRegionH, 4, nullptr, 0, D3D11_USAGE_STAGING);
		ctx->CopyResource(staging.Get(), dst.Get());
		D3D11_MAPPED_SUBRESOURCE m = {};
		REQUIRE(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)));
		bool see_through = false;
		for (uint32_t y = 0; y < kRegionH; y++) {
			const uint8_t *row = static_cast<const uint8_t *>(m.pData) + y * m.RowPitch;
			for (uint32_t x = 0; x < kRegionW; x++) {
				see_through = see_through || row[x * 4 + 3] < 255;
			}
		}
		ctx->Unmap(staging.Get(), 0);
		return see_through;
	}

	bool
	probe_see_through(ID3D11ShaderResourceView *twod, ID3D11ShaderResourceView *mask)
	{
		REQUIRE(comp_d3d11_outcomp_plane_probe_record(oc, twod, mask, kRegionW, kRegionH));
		ctx->Flush();
		uint64_t blocks = 0;
		bool got = false;
		for (int i = 0; i < 5000 && !got; i++) {
			got = comp_d3d11_outcomp_plane_probe_read(oc, &blocks);
			if (!got) {
				Sleep(1);
			}
		}
		REQUIRE(got);
		return blocks != 0;
	}
};

struct Case
{
	const char *name;
	std::function<uint8_t(uint32_t, uint32_t)> alpha; //!< the plane, by region pixel
	std::function<uint8_t(uint32_t, uint32_t)> mask;  //!< 255 = the weave
	bool see_through;
	uint32_t mask_w = kRegionW, mask_h = kRegionH;
};

} // namespace

TEST_CASE("plane probe: says what the composite over an opaque weave shows")
{
	Fixture f;
	if (!f.setup()) {
		SKIP("no D3D11 device available");
	}
	REQUIRE(comp_d3d11_outcomp_create(f.dev.Get(), f.ctx.Get(), &f.oc) == XRT_SUCCESS);

	auto band = [](uint32_t x, uint32_t) { return x < 21; }; // the 2D band: x 0..20, an odd edge
	const std::vector<Case> cases = {
	    {"opaque plane, mask all 2D", [](auto, auto) { return 255; }, [](auto, auto) { return 0; }, false},
	    {"clear plane, mask all 2D", [](auto, auto) { return 0; }, [](auto, auto) { return 0; }, true},
	    {"clear plane, mask all weave", [](auto, auto) { return 0; }, [](auto, auto) { return 255; }, false},
	    {"opaque band that ends where the weave starts", [&](auto x, auto y) { return band(x, y) ? 255 : 0; },
	     [&](auto x, auto y) { return band(x, y) ? 0 : 255; }, false},
	    {"band one pixel short of the weave", [&](auto x, auto y) { return band(x + 1, y) ? 255 : 0; },
	     [&](auto x, auto y) { return band(x, y) ? 0 : 255; }, true},
	    {"translucent band", [&](auto x, auto y) { return band(x, y) ? 128 : 0; },
	     [&](auto x, auto y) { return band(x, y) ? 0 : 255; }, true},
	    {"translucent 2D over the weave only", [&](auto x, auto y) { return band(x, y) ? 255 : 128; },
	     [&](auto x, auto y) { return band(x, y) ? 0 : 255; }, false},
	    {"one pixel at alpha 254, last corner",
	     [](auto x, auto y) { return x == kRegionW - 1 && y == kRegionH - 1 ? 254 : 255; },
	     [](auto, auto) { return 0; }, true},
	    {"one clear pixel, inside a block", [](auto x, auto y) { return x == 30 && y == 17 ? 0 : 255; },
	     [](auto, auto) { return 0; }, true},
	    {"feathered mask edge over a clear plane", [](auto, auto) { return 0; },
	     [](auto x, auto) { return x < 8 ? (uint8_t)(x * 32) : 255; }, true},
	    {"a small authored mask stretched over the region", [](auto x, auto) { return x < 31 ? 255 : 0; },
	     [](auto x, auto) { return x < 4 ? 0 : 255; }, false, 8, 5},
	};
	for (const Case &c : cases) {
		// Outside the region the panel-sized plane is clear: never judged.
		std::vector<uint32_t> plane(kPlaneW * kPlaneH, 0);
		for (uint32_t y = 0; y < kRegionH; y++) {
			for (uint32_t x = 0; x < kRegionW; x++) {
				const uint32_t a = c.alpha(x, y);
				plane[y * kPlaneW + x] = a << 24 | a << 16 | a << 8 | a;
			}
		}
		std::vector<uint8_t> mask(c.mask_w * c.mask_h);
		for (uint32_t y = 0; y < c.mask_h; y++) {
			for (uint32_t x = 0; x < c.mask_w; x++) {
				mask[y * c.mask_w + x] = c.mask(x, y);
			}
		}
		auto twod = f.srv(DXGI_FORMAT_R8G8B8A8_UNORM, kPlaneW, kPlaneH, 4, plane.data());
		auto mask_srv = f.srv(DXGI_FORMAT_R8_UNORM, c.mask_w, c.mask_h, 1, mask.data());

		INFO(c.name);
		CHECK(f.composite_see_through(twod.Get(), mask_srv.Get(), COMP_D3D11_COMPOSITE_MODE_LERP) ==
		      c.see_through);
		CHECK(f.composite_see_through(twod.Get(), mask_srv.Get(), COMP_D3D11_COMPOSITE_MODE_ZONES) ==
		      c.see_through);
		// Why ALPHA_OVER is not probed: it never leaves an opaque weave see-through.
		CHECK_FALSE(f.composite_see_through(twod.Get(), mask_srv.Get(), COMP_D3D11_COMPOSITE_MODE_ALPHA_OVER));
		CHECK(f.probe_see_through(twod.Get(), mask_srv.Get()) == c.see_through);
	}
}

TEST_CASE("plane probe: its verdicts and the atlas probe's do not mix")
{
	Fixture f;
	if (!f.setup()) {
		SKIP("no D3D11 device available");
	}
	REQUIRE(comp_d3d11_outcomp_create(f.dev.Get(), f.ctx.Get(), &f.oc) == XRT_SUCCESS);

	std::vector<uint32_t> clear(kPlaneW * kPlaneH, 0u), opaque(kPlaneW * kPlaneH, 0xffffffffu);
	std::vector<uint8_t> mask(kRegionW * kRegionH, 0);
	auto clear_srv = f.srv(DXGI_FORMAT_R8G8B8A8_UNORM, kPlaneW, kPlaneH, 4, clear.data());
	auto opaque_srv = f.srv(DXGI_FORMAT_R8G8B8A8_UNORM, kPlaneW, kPlaneH, 4, opaque.data());
	auto mask_srv = f.srv(DXGI_FORMAT_R8_UNORM, kRegionW, kRegionH, 1, mask.data());

	REQUIRE(comp_d3d11_outcomp_alpha_probe_init(f.oc));
	comp_d3d11_outcomp_alpha_probe_record(f.oc, opaque_srv.Get(), kPlaneW, kPlaneH);
	CHECK(f.probe_see_through(clear_srv.Get(), mask_srv.Get()));
	uint64_t blocks = 1;
	bool got = false;
	for (int i = 0; i < 5000 && !got; i++) {
		got = comp_d3d11_outcomp_alpha_probe_read(f.oc, &blocks);
		if (!got) {
			Sleep(1);
		}
	}
	REQUIRE(got);
	CHECK(blocks == 0);
	CHECK_FALSE(comp_d3d11_outcomp_plane_probe_read(f.oc, &blocks)); // read once
}
