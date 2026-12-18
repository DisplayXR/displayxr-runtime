// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*
 * XR_DXR_stereo_camera v10 D3D11_TEXTURE transport probe (Windows, console).
 *
 * Streams RECTIFIED NV12 frames into three shared textures on a chosen adapter,
 * GPU-waits the ready fence, checks every 30th frame's luma on the CPU and
 * signals the release fence. Needs the service (camera streams are service-only)
 * with the transport on, which is off by default: `displayxr-cli perf set
 * DXR_STEREO_CAMERA_D3D11 1`, then a service start (it is read once).
 *
 *   camera_probe_d3d11_win [--adapter=N] [--camera=N] [--seconds=N] [--release-never]
 *
 * --release-never never signals the release fence: the service must stop
 * delivering after about two frames while acquire keeps returning at once.
 */

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <openxr/openxr.h>
#include <openxr/XR_DXR_stereo_camera.h>

using Microsoft::WRL::ComPtr;
using clk = std::chrono::steady_clock;

template <typename T>
static bool
get_fn(XrInstance inst, const char *name, T *out)
{
	return XR_SUCCEEDED(xrGetInstanceProcAddr(inst, name, reinterpret_cast<PFN_xrVoidFunction *>(out))) &&
	       *out != nullptr;
}

static uint64_t
luid64(LUID l)
{
	return ((uint64_t)(uint32_t)l.HighPart << 32) | l.LowPart;
}

int
main(int argc, char **argv)
{
	int adapter_idx = -1, cam_idx = 0, secs = 10;
	bool release_never = false;
	for (int i = 1; i < argc; i++) {
		if (strncmp(argv[i], "--adapter=", 10) == 0) {
			adapter_idx = atoi(argv[i] + 10);
		} else if (strncmp(argv[i], "--camera=", 9) == 0) {
			cam_idx = atoi(argv[i] + 9);
		} else if (strncmp(argv[i], "--seconds=", 10) == 0) {
			secs = atoi(argv[i] + 10);
		} else if (strcmp(argv[i], "--release-never") == 0) {
			release_never = true;
		} else {
			printf("usage: %s [--adapter=N] [--camera=N] [--seconds=N] [--release-never]\n", argv[0]);
			return 2;
		}
	}

	// Adapters: print all, default to the first NVIDIA one, else adapter 0.
	ComPtr<IDXGIFactory1> factory;
	CreateDXGIFactory1(IID_PPV_ARGS(&factory));
	ComPtr<IDXGIAdapter1> adapter;
	int nvidia = -1;
	std::vector<ComPtr<IDXGIAdapter1>> adapters;
	for (UINT i = 0;; i++) {
		ComPtr<IDXGIAdapter1> a;
		if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) {
			break;
		}
		DXGI_ADAPTER_DESC1 d;
		a->GetDesc1(&d);
		printf("adapter %u: %ls vendor 0x%04x LUID 0x%016llx\n", i, d.Description, d.VendorId,
		       (unsigned long long)luid64(d.AdapterLuid));
		if (nvidia < 0 && d.VendorId == 0x10DE) {
			nvidia = (int)i;
		}
		adapters.push_back(a);
	}
	if (adapter_idx < 0) {
		adapter_idx = nvidia >= 0 ? nvidia : 0;
	}
	if (adapter_idx >= (int)adapters.size()) {
		printf("FAIL no adapter %d\n", adapter_idx);
		return 1;
	}
	adapter = adapters[adapter_idx];
	DXGI_ADAPTER_DESC1 ad;
	adapter->GetDesc1(&ad);
	const uint64_t luid = luid64(ad.AdapterLuid);
	printf("using adapter %d: %ls LUID 0x%016llx\n", adapter_idx, ad.Description, (unsigned long long)luid);

	ComPtr<ID3D11Device> dev0;
	ComPtr<ID3D11DeviceContext> ctx0;
	const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
	if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
	                             &dev0, nullptr, &ctx0))) {
		printf("FAIL D3D11CreateDevice\n");
		return 1;
	}
	ComPtr<ID3D11Device5> dev;
	ComPtr<ID3D11DeviceContext4> ctx;
	if (FAILED(dev0.As(&dev)) || FAILED(ctx0.As(&ctx))) {
		printf("FAIL no ID3D11Device5 / ID3D11DeviceContext4 (needs D3D11.4)\n");
		return 1;
	}

	uint32_t ext_n = 0;
	xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_n, nullptr);
	std::vector<XrExtensionProperties> exts(ext_n, {XR_TYPE_EXTENSION_PROPERTIES});
	xrEnumerateInstanceExtensionProperties(nullptr, ext_n, &ext_n, exts.data());
	uint32_t cam_ver = 0;
	for (const auto &e : exts) {
		if (strcmp(e.extensionName, XR_DXR_STEREO_CAMERA_EXTENSION_NAME) == 0) {
			cam_ver = e.extensionVersion;
		}
	}
	printf("runtime %s version %u (need >= 10)\n", XR_DXR_STEREO_CAMERA_EXTENSION_NAME, cam_ver);
	if (cam_ver < 10) {
		printf("FAIL runtime has no D3D11_TEXTURE transport\n");
		return 1;
	}

	// CONSUMER_ONLY: a camera-only connection to the service, no session.
	XrStereoCameraClientInfoDXR client = {XR_TYPE_STEREO_CAMERA_CLIENT_INFO_DXR};
	client.flags = XR_STEREO_CAMERA_CLIENT_CONSUMER_ONLY_BIT_DXR;
	const char *ext_names[] = {XR_DXR_STEREO_CAMERA_EXTENSION_NAME};
	XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
	ci.next = &client;
	strcpy_s(ci.applicationInfo.applicationName, "camera_probe_d3d11_win");
	ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
	ci.enabledExtensionCount = 1;
	ci.enabledExtensionNames = ext_names;
	XrInstance inst = XR_NULL_HANDLE;
	XrResult r = xrCreateInstance(&ci, &inst);
	if (XR_FAILED(r)) {
		printf("FAIL xrCreateInstance %d\n", (int)r);
		return 1;
	}

	PFN_xrEnumerateStereoCamerasDXR enumerate;
	PFN_xrCreateStereoCameraStreamDXR create;
	PFN_xrDestroyStereoCameraStreamDXR destroy;
	PFN_xrStartStereoCameraStreamDXR start;
	PFN_xrStopStereoCameraStreamDXR stop;
	PFN_xrGetStereoCameraStreamInfoDXR info;
	PFN_xrAcquireStereoCameraFrameDXR acquire;
	PFN_xrGetStereoCameraStreamStatsDXR stats;
	if (!get_fn(inst, "xrEnumerateStereoCamerasDXR", &enumerate) ||
	    !get_fn(inst, "xrCreateStereoCameraStreamDXR", &create) ||
	    !get_fn(inst, "xrDestroyStereoCameraStreamDXR", &destroy) ||
	    !get_fn(inst, "xrStartStereoCameraStreamDXR", &start) ||
	    !get_fn(inst, "xrStopStereoCameraStreamDXR", &stop) ||
	    !get_fn(inst, "xrGetStereoCameraStreamInfoDXR", &info) ||
	    !get_fn(inst, "xrAcquireStereoCameraFrameDXR", &acquire) ||
	    !get_fn(inst, "xrGetStereoCameraStreamStatsDXR", &stats)) {
		printf("FAIL extension functions missing\n");
		xrDestroyInstance(inst);
		return 1;
	}

	XrSystemGetInfo sgi = {XR_TYPE_SYSTEM_GET_INFO};
	sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrSystemId sys = XR_NULL_SYSTEM_ID;
	xrGetSystem(inst, &sgi, &sys);

	uint32_t n = 0;
	enumerate(inst, sys, 0, &n, nullptr);
	std::vector<XrStereoCameraPropertiesDXR> cams(n, {XR_TYPE_STEREO_CAMERA_PROPERTIES_DXR});
	if (n > 0) {
		enumerate(inst, sys, n, &n, cams.data());
	}
	for (uint32_t i = 0; i < n; i++) {
		const auto &c = cams[i];
		printf("camera %u: \"%s\" id %llu state %d flags 0x%llx eye %dx%d transports 0x%llx (D3D11 %s)\n", i,
		       c.displayName, (unsigned long long)c.cameraId, (int)c.state, (unsigned long long)c.flags,
		       c.eyeExtent.width, c.eyeExtent.height, (unsigned long long)c.supportedTransports,
		       (c.supportedTransports & XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_BIT_DXR) ? "yes" : "no");
	}
	if (cam_idx >= (int)n) {
		printf("FAIL no camera %d (%u enumerated; an in-process instance sees none)\n", cam_idx, n);
		xrDestroyInstance(inst);
		return 1;
	}

	XrStereoCameraStreamD3D11InfoDXR d3d_info = {XR_TYPE_STEREO_CAMERA_STREAM_D3D11_INFO_DXR};
	d3d_info.adapterLuid = luid;
	XrStereoCameraStreamCreateInfoDXR sci = {XR_TYPE_STEREO_CAMERA_STREAM_CREATE_INFO_DXR};
	sci.next = &d3d_info;
	sci.cameraId = cams[cam_idx].cameraId;
	sci.output = XR_STEREO_CAMERA_OUTPUT_RECTIFIED_DXR;
	sci.format = XR_STEREO_CAMERA_FORMAT_NV12_DXR;
	sci.transport = XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_DXR;
	XrStereoCameraStreamDXR stream = XR_NULL_HANDLE;
	r = create(inst, &sci, &stream);
	if (XR_FAILED(r)) {
		printf("FAIL create stream %d\n", (int)r);
		xrDestroyInstance(inst);
		return 1;
	}
	r = start(stream);
	if (XR_FAILED(r)) {
		printf("FAIL start stream %d (consent refused = %d, busy = %d)\n", (int)r,
		       (int)XR_ERROR_STEREO_CAMERA_CONSENT_REFUSED_DXR, (int)XR_ERROR_STEREO_CAMERA_BUSY_DXR);
		destroy(stream);
		xrDestroyInstance(inst);
		return 1;
	}

	XrStereoCameraStreamD3D11TexturesDXR dt = {XR_TYPE_STEREO_CAMERA_STREAM_D3D11_TEXTURES_DXR};
	XrStereoCameraStreamTransportDXR tr = {XR_TYPE_STEREO_CAMERA_STREAM_TRANSPORT_DXR};
	tr.next = &dt;
	XrStereoCameraStreamInfoDXR si = {XR_TYPE_STEREO_CAMERA_STREAM_INFO_DXR};
	si.next = &tr;
	r = info(stream, &si);
	printf("stream info %d: %dx%d format %d transport %d; d3d11: fallbackReason %d dxgiFormat %u textureCount %u "
	       "adapterLuid 0x%016llx\n",
	       (int)r, si.extent.width, si.extent.height, (int)si.format, (int)si.transport, (int)dt.fallbackReason,
	       dt.dxgiFormat, dt.textureCount, (unsigned long long)dt.adapterLuid);

	// Every handle is ours to close; count them to report that none leaked.
	int handles_got = 0, handles_closed = 0;
	auto close_h = [&](uint64_t h) {
		if (h != 0) {
			handles_got++;
			handles_closed += CloseHandle((HANDLE)(uintptr_t)h) ? 1 : 0;
		}
	};

	ComPtr<ID3D11Texture2D> tex[XR_STEREO_CAMERA_RING_SLOTS_DXR];
	ComPtr<ID3D11Fence> ready_fence, release_fence;
	bool ok = XR_SUCCEEDED(r) && si.transport == XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_DXR &&
	          dt.textureCount > 0 && dt.textureCount <= XR_STEREO_CAMERA_RING_SLOTS_DXR;
	for (uint32_t i = 0; ok && i < dt.textureCount; i++) {
		HRESULT hr = dev->OpenSharedResource1((HANDLE)(uintptr_t)dt.textures[i], IID_PPV_ARGS(&tex[i]));
		if (FAILED(hr)) {
			printf("FAIL open texture %u: 0x%08lx\n", i, hr);
			ok = false;
		}
	}
	if (ok) {
		HRESULT hr1 = dev->OpenSharedFence((HANDLE)(uintptr_t)dt.readyFence, IID_PPV_ARGS(&ready_fence));
		HRESULT hr2 = dev->OpenSharedFence((HANDLE)(uintptr_t)dt.releaseFence, IID_PPV_ARGS(&release_fence));
		if (FAILED(hr1) || FAILED(hr2)) {
			printf("FAIL open fences: ready 0x%08lx release 0x%08lx\n", hr1, hr2);
			ok = false;
		}
	}
	for (uint32_t i = 0; i < XR_STEREO_CAMERA_RING_SLOTS_DXR; i++) {
		close_h(dt.textures[i]);
	}
	close_h(dt.readyFence);
	close_h(dt.releaseFence);
	close_h(tr.sectionHandle);
	const HANDLE wake = (HANDLE)(uintptr_t)tr.wakeHandle; // closed at the end

	ComPtr<ID3D11Texture2D> staging;
	D3D11_TEXTURE2D_DESC td = {};
	if (ok) {
		tex[0]->GetDesc(&td);
		printf("texture desc: %ux%u format %d misc 0x%x bind 0x%x\n", td.Width, td.Height, (int)td.Format,
		       td.MiscFlags, td.BindFlags);
		D3D11_TEXTURE2D_DESC sd = td;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		sd.MiscFlags = 0;
		ok = SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging));
	}

	uint64_t total = 0, not_ready = 0, errors = 0, bad_values = 0, bad_luma = 0, last_ready = 0;
	uint64_t sec_frames = 0, sec_not_ready = 0, sec_errors = 0;
	uint32_t sec_slots = 0;
	XrResult last_err = XR_SUCCESS;
	double max_acquire_ms = 0;
	bool ended = false;
	const auto t0 = clk::now();
	auto t_sec = t0;
	clk::time_point t_first{};
	while (ok && !ended && clk::now() - t0 < std::chrono::seconds(secs)) {
		if (wake != nullptr) {
			WaitForSingleObject(wake, 100);
		} else {
			Sleep(2);
		}
		XrStereoCameraFrameD3D11TextureDXR ft = {XR_TYPE_STEREO_CAMERA_FRAME_D3D11_TEXTURE_DXR};
		XrStereoCameraFrameDXR fr = {XR_TYPE_STEREO_CAMERA_FRAME_DXR};
		fr.next = &ft;
		const auto ta = clk::now();
		r = acquire(stream, &fr);
		const double ams = std::chrono::duration<double, std::milli>(clk::now() - ta).count();
		max_acquire_ms = ams > max_acquire_ms ? ams : max_acquire_ms;
		if (r == XR_STEREO_CAMERA_FRAME_NOT_READY_DXR) {
			not_ready++;
			sec_not_ready++;
		} else if (XR_FAILED(r)) {
			errors++;
			sec_errors++;
			last_err = r;
			ended = r == XR_ERROR_STEREO_CAMERA_STREAM_ENDED_DXR;
		} else if (fr.slot >= dt.textureCount || ft.readyValue <= last_ready) {
			bad_values++;
			printf("BAD frame %llu: slot %u readyValue %llu (previous %llu)\n", (unsigned long long)fr.frameIndex,
			       fr.slot, (unsigned long long)ft.readyValue, (unsigned long long)last_ready);
		} else {
			if (total == 0) {
				t_first = clk::now();
			}
			last_ready = ft.readyValue;
			total++;
			sec_frames++;
			sec_slots |= 1u << fr.slot;
			ctx->Wait(ready_fence.Get(), ft.readyValue);
			if (total % 30 == 1) {
				ctx->CopyResource(staging.Get(), tex[fr.slot].Get());
				D3D11_MAPPED_SUBRESOURCE m;
				if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
					uint64_t sum = 0;
					uint8_t lo = 255, hi = 0;
					for (UINT y = 0; y < td.Height; y++) {
						const uint8_t *row = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
						for (UINT x = 0; x < td.Width; x++) {
							sum += row[x];
							lo = row[x] < lo ? row[x] : lo;
							hi = row[x] > hi ? row[x] : hi;
						}
					}
					ctx->Unmap(staging.Get(), 0);
					const bool flat = hi == lo;
					bad_luma += flat ? 1 : 0;
					printf("frame %llu slot %u readyValue %llu: luma mean %.1f min %u max %u%s\n",
					       (unsigned long long)fr.frameIndex, fr.slot, (unsigned long long)ft.readyValue,
					       (double)sum / ((double)td.Width * td.Height), lo, hi,
					       flat ? (hi == 0 ? " ALL ZERO" : " CONSTANT") : "");
				}
			}
			if (!release_never) {
				ctx->Signal(release_fence.Get(), ft.readyValue);
			}
			ctx->Flush();
		}
		if (clk::now() - t_sec >= std::chrono::seconds(1)) {
			t_sec = clk::now();
			printf("[%2lld s] frames %llu slots used 0x%x not-ready %llu errors %llu (last %d) max acquire %.2f ms\n",
			       (long long)std::chrono::duration_cast<std::chrono::seconds>(t_sec - t0).count(),
			       (unsigned long long)sec_frames, sec_slots, (unsigned long long)sec_not_ready,
			       (unsigned long long)sec_errors, (int)last_err, max_acquire_ms);
			sec_frames = sec_not_ready = sec_errors = 0;
			sec_slots = 0;
		}
	}

	XrStereoCameraStreamStatsDXR st = {XR_TYPE_STEREO_CAMERA_STREAM_STATS_DXR};
	stats(stream, &st);
	const double dur = total > 0 ? std::chrono::duration<double>(clk::now() - t_first).count() : 0.0;
	printf("total frames %llu in %.1f s = %.2f fps; not-ready %llu errors %llu (last %d)%s; bad slot/value %llu; "
	       "flat luma %llu; max acquire %.2f ms\n",
	       (unsigned long long)total, dur, dur > 0 ? total / dur : 0.0, (unsigned long long)not_ready,
	       (unsigned long long)errors, (int)last_err, ended ? " STREAM ENDED" : "", (unsigned long long)bad_values,
	       (unsigned long long)bad_luma, max_acquire_ms);
	printf("service: source %.2f fps delivered %.2f fps published %llu skipped %llu acquired %llu\n",
	       st.sourceFrameRate, st.deliveredFrameRate, (unsigned long long)st.framesPublished,
	       (unsigned long long)st.framesSkipped, (unsigned long long)st.framesAcquired);

	ctx->Flush();
	for (auto &t : tex) {
		t.Reset();
	}
	ready_fence.Reset();
	release_fence.Reset();
	stop(stream);
	destroy(stream);
	close_h(tr.wakeHandle);
	printf("handles: %d received, %d closed%s\n", handles_got, handles_closed,
	       handles_got == handles_closed ? "" : " LEAK");
	xrDestroyInstance(inst);

	bool pass;
	if (!ok) {
		pass = false;
	} else if (release_never) {
		pass = total >= 1 && total <= 3 && max_acquire_ms < 50.0 && errors == 0;
		printf("release-never: %llu frames delivered (expect about 2), acquire never blocked: %s\n",
		       (unsigned long long)total, max_acquire_ms < 50.0 ? "yes" : "NO");
	} else {
		pass = total > 0 && errors == 0 && bad_values == 0 && bad_luma == 0;
	}
	pass = pass && handles_got == handles_closed;
	printf("%s\n", pass ? "PASS" : "FAIL");
	return pass ? 0 : 1;
}
