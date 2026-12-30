// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Panel rect -> HMONITOR -> DXGI adapter, the one place that answers
 *         "which adapter scans out the 3D panel?".
 * @ingroup aux_d3d
 *
 * Single source of truth for the `scanout` keyword accepted by both
 * DXR_D3D_FORCE_GPU and DXR_VK_FORCE_GPU (#918 Phase 0, closes the #846 gap).
 * D3D consumes the adapter directly; Vulkan consumes the LUID and matches it
 * against `VkPhysicalDeviceIDProperties::deviceLUID`.
 */

#include "d3d_scanout_helpers.hpp"
#include "d3d_scanout_helpers.h"
#include "d3d_scanout_home.h"

#include "util/u_logging.h"

#include <dxgi1_6.h>
#include <wil/com.h>
#include <wil/result.h>

#include <string.h>
#include <wchar.h>

#include <vector>

namespace xrt::auxiliary::d3d {

namespace {

	//! The GDI device name (`\\.\DISPLAY1`) of the monitor the panel sits on.
	bool
	monitor_gdi_name(HMONITOR mon, MONITORINFOEXW *out_info)
	{
		MONITORINFOEXW mi{};
		mi.cbSize = sizeof(mi);
		if (!GetMonitorInfoW(mon, &mi)) {
			return false;
		}
		*out_info = mi;
		return true;
	}

	/*!
	 * Authoritative source: ask the OS display-config database which kernel
	 * adapter owns the active display path that drives this GDI device.
	 *
	 * `DISPLAYCONFIG_PATH_SOURCE_INFO::adapterId` is the same LUID space as
	 * `DXGI_ADAPTER_DESC::AdapterLuid`, so the answer maps straight onto a DXGI
	 * adapter (and onto `VkPhysicalDeviceIDProperties::deviceLUID`).
	 */
	bool
	scanout_luid_from_display_config(const wchar_t *gdi_device_name, LUID *out_luid)
	{
		UINT32 path_count = 0;
		UINT32 mode_count = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
			return false;
		}

		std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
		if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
		                       nullptr) != ERROR_SUCCESS) {
			return false;
		}
		paths.resize(path_count);

		for (const DISPLAYCONFIG_PATH_INFO &path : paths) {
			DISPLAYCONFIG_SOURCE_DEVICE_NAME sdn{};
			sdn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
			sdn.header.size = sizeof(sdn);
			sdn.header.adapterId = path.sourceInfo.adapterId;
			sdn.header.id = path.sourceInfo.id;
			if (DisplayConfigGetDeviceInfo(&sdn.header) != ERROR_SUCCESS) {
				continue;
			}
			if (wcscmp(sdn.viewGdiDeviceName, gdi_device_name) == 0) {
				*out_luid = path.sourceInfo.adapterId;
				return true;
			}
		}

		return false;
	}

	wil::com_ptr<IDXGIAdapter>
	adapter_by_luid(IDXGIFactory1 *factory, LUID luid, DXGI_ADAPTER_DESC1 *out_desc)
	{
		for (UINT i = 0;; i++) {
			wil::com_ptr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapters1(i, adapter.put())) || adapter == nullptr) {
				break;
			}
			DXGI_ADAPTER_DESC1 desc{};
			if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
				continue; // skip WARP / Basic Render Driver
			}
			if (desc.AdapterLuid.HighPart == luid.HighPart && desc.AdapterLuid.LowPart == luid.LowPart) {
				*out_desc = desc;
				return adapter.query<IDXGIAdapter>();
			}
		}
		return nullptr;
	}

	/*!
	 * Fallback for when the display-config database is unavailable: the adapter
	 * whose DXGI output claims this HMONITOR.
	 *
	 * Weaker than the display-config answer — on a hybrid (Optimus) box a
	 * render-only discrete adapter can also enumerate the internal panel's
	 * output, which is exactly the case the primary path exists to get right.
	 */
	wil::com_ptr<IDXGIAdapter>
	adapter_owning_monitor(IDXGIFactory1 *factory, HMONITOR mon, DXGI_ADAPTER_DESC1 *out_desc)
	{
		for (UINT i = 0;; i++) {
			wil::com_ptr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapters1(i, adapter.put())) || adapter == nullptr) {
				break;
			}
			DXGI_ADAPTER_DESC1 adesc{};
			if (FAILED(adapter->GetDesc1(&adesc)) || (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
				continue;
			}
			for (UINT j = 0;; j++) {
				wil::com_ptr<IDXGIOutput> output;
				if (FAILED(adapter->EnumOutputs(j, output.put())) || output == nullptr) {
					break;
				}
				DXGI_OUTPUT_DESC odesc{};
				if (FAILED(output->GetDesc(&odesc))) {
					continue;
				}
				// HMONITOR equality keeps the comparison inside this
				// process's GDI coordinate space.
				if (odesc.Monitor == mon) {
					*out_desc = adesc;
					return adapter.query<IDXGIAdapter>();
				}
			}
		}
		return nullptr;
	}

} // namespace

namespace {

	/*!
	 * The shared half of every resolver below: HMONITOR -> GDI device name ->
	 * the display path's adapter (QueryDisplayConfig), the output walk as the
	 * fallback. @p what names the monitor in the log lines ("the panel's
	 * monitor", "the window's monitor").
	 */
	wil::com_ptr<IDXGIAdapter>
	scanout_adapter_for_monitor(HMONITOR monitor, const char *what, u_logging_level log_level)
	{
		wil::com_ptr<IDXGIAdapter> ret;

		MONITORINFOEXW mi{};
		if (!monitor_gdi_name(monitor, &mi)) {
			U_LOG_IFL_I(log_level, "scanout: GetMonitorInfoW failed for %s.", what);
			return ret;
		}

		wil::com_ptr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void())) || factory == nullptr) {
			U_LOG_IFL_I(log_level, "scanout: DXGI factory unavailable.");
			return ret;
		}

		DXGI_ADAPTER_DESC1 desc{};

		LUID path_luid{};
		if (scanout_luid_from_display_config(mi.szDevice, &path_luid)) {
			ret = adapter_by_luid(factory.get(), path_luid, &desc);
			if (ret != nullptr) {
				U_LOG_IFL_I(log_level,
				            "scanout: display path '%ls' is driven by adapter '%ls' (LUID %08lx:%08lx).",
				            mi.szDevice, desc.Description, (unsigned long)desc.AdapterLuid.HighPart,
				            (unsigned long)desc.AdapterLuid.LowPart);
				return ret;
			}
			U_LOG_IFL_I(log_level,
			            "scanout: display path '%ls' names LUID %08lx:%08lx, which no DXGI hardware "
			            "adapter reports — falling back to the output walk.",
			            mi.szDevice, (unsigned long)path_luid.HighPart, (unsigned long)path_luid.LowPart);
		} else {
			U_LOG_IFL_I(log_level,
			            "scanout: no active display path for '%ls' — falling back to the output walk.",
			            mi.szDevice);
		}

		ret = adapter_owning_monitor(factory.get(), monitor, &desc);
		if (ret != nullptr) {
			U_LOG_IFL_I(log_level, "scanout: monitor '%ls' is enumerated as an output of adapter '%ls'.",
			            mi.szDevice, desc.Description);
			return ret;
		}

		U_LOG_IFL_I(log_level, "scanout: no hardware adapter claims %s.", what);
		return ret;
	}

	//! The head panel's monitor: its rect's centre, nearest monitor (see the
	//! DPI note on getScanoutAdapter). NULL when the panel has no size.
	HMONITOR
	head_panel_monitor(int32_t left, int32_t top, uint32_t width, uint32_t height)
	{
		if (width == 0 || height == 0) {
			return nullptr;
		}
		POINT centre{};
		centre.x = (LONG)left + (LONG)(width / 2);
		centre.y = (LONG)top + (LONG)(height / 2);
		return MonitorFromPoint(centre, MONITOR_DEFAULTTONEAREST);
	}

	/*!
	 * docs/reference/dpi-awareness.md: a DLL answers geometry in its HOST's
	 * DPI space. The tie test below compares two rects, so both are read
	 * under a per-thread per-monitor-v2 pin (one space, physical pixels) and
	 * the host's context is put back. Resolved dynamically (Windows 10 1607+);
	 * without it both rects are read in the host's space, still one space.
	 */
	typedef DPI_AWARENESS_CONTEXT(WINAPI *pfn_set_thread_dpi_ctx)(DPI_AWARENESS_CONTEXT);

	pfn_set_thread_dpi_ctx
	set_thread_dpi_ctx_fn(void)
	{
		static pfn_set_thread_dpi_ctx fn = nullptr;
		static bool resolved = false;
		if (!resolved) {
			HMODULE user32 = GetModuleHandleW(L"user32.dll");
			fn = user32 != nullptr
			         ? (pfn_set_thread_dpi_ctx)(void *)GetProcAddress(user32, "SetThreadDpiAwarenessContext")
			         : nullptr;
			resolved = true;
		}
		return fn;
	}

	bool
	monitor_rect(HMONITOR mon, struct d3d_scanout_rect *out)
	{
		MONITORINFO mi{};
		mi.cbSize = sizeof(mi);
		if (!GetMonitorInfoW(mon, &mi)) {
			return false;
		}
		*out = {(int32_t)mi.rcMonitor.left, (int32_t)mi.rcMonitor.top, (int32_t)mi.rcMonitor.right,
		        (int32_t)mi.rcMonitor.bottom};
		return true;
	}

} // namespace

wil::com_ptr<IDXGIAdapter>
getScanoutAdapter(int32_t panel_screen_left,
                  int32_t panel_screen_top,
                  uint32_t panel_pixel_width,
                  uint32_t panel_pixel_height,
                  u_logging_level log_level)
{
	wil::com_ptr<IDXGIAdapter> ret;

	// A zero-sized panel means the display processor never reported real
	// dimensions — there is nothing to locate. (A 0,0 ORIGIN is fine: that's
	// the primary monitor.)
	if (panel_pixel_width == 0 || panel_pixel_height == 0) {
		U_LOG_IFL_I(log_level, "scanout: no panel dimensions reported — cannot resolve.");
		return ret;
	}

	// Centre point, not edges: see the DPI note on the header declaration.
	HMONITOR panel_monitor =
	    head_panel_monitor(panel_screen_left, panel_screen_top, panel_pixel_width, panel_pixel_height);
	if (panel_monitor == nullptr) {
		U_LOG_IFL_I(log_level, "scanout: MonitorFromPoint(%ld, %ld) found no monitor.",
		            (long)panel_screen_left + (long)(panel_pixel_width / 2),
		            (long)panel_screen_top + (long)(panel_pixel_height / 2));
		return ret;
	}

	return scanout_adapter_for_monitor(panel_monitor, "the panel's monitor", log_level);
}

wil::com_ptr<IDXGIAdapter>
getScanoutAdapterForMonitor(HMONITOR monitor, u_logging_level log_level)
{
	if (monitor == nullptr) {
		return nullptr;
	}
	return scanout_adapter_for_monitor(monitor, "the window's monitor", log_level);
}

HMONITOR
headPanelMonitor(int32_t panel_screen_left, int32_t panel_screen_top, uint32_t panel_pixel_width, uint32_t panel_pixel_height)
{
	return head_panel_monitor(panel_screen_left, panel_screen_top, panel_pixel_width, panel_pixel_height);
}

HMONITOR
windowHomeMonitor(HWND hwnd, HMONITOR head_monitor)
{
	if (hwnd == nullptr || !IsWindow(hwnd)) {
		return nullptr;
	}
	// The monitor with the largest intersection with the window (the OS's own
	// majority rule); an HMONITOR, not a coordinate, so no DPI space enters.
	HMONITOR win_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
	if (win_mon == nullptr || win_mon == head_monitor || head_monitor == nullptr) {
		return win_mon;
	}

	// ADR-047 Amendment 2's tie rule: an exact tie with the head panel goes to
	// the head panel. MonitorFromWindow does not say how it breaks a tie, so
	// the two areas are compared here, both read in one DPI space.
	pfn_set_thread_dpi_ctx set_ctx = set_thread_dpi_ctx_fn();
	DPI_AWARENESS_CONTEXT prev = nullptr;
	if (set_ctx != nullptr) {
		prev = set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	}
	RECT wr{};
	struct d3d_scanout_rect win = {}, maj = {}, head = {};
	const bool have = GetWindowRect(hwnd, &wr) && monitor_rect(win_mon, &maj) && monitor_rect(head_monitor, &head);
	if (set_ctx != nullptr && prev != nullptr) {
		set_ctx(prev);
	}
	if (!have) {
		return win_mon;
	}
	win = {(int32_t)wr.left, (int32_t)wr.top, (int32_t)wr.right, (int32_t)wr.bottom};
	return d3d_scanout_home_majority_wins(&win, &maj, &head) ? win_mon : head_monitor;
}

wil::com_ptr<IDXGIAdapter>
getScanoutAdapterForWindow(HWND hwnd,
                           int32_t panel_screen_left,
                           int32_t panel_screen_top,
                           uint32_t panel_pixel_width,
                           uint32_t panel_pixel_height,
                           bool follow_window,
                           u_logging_level log_level,
                           bool *out_window_screen)
{
	if (out_window_screen != nullptr) {
		*out_window_screen = false;
	}
	if (follow_window && hwnd != nullptr) {
		HMONITOR head = head_panel_monitor(panel_screen_left, panel_screen_top, panel_pixel_width,
		                                   panel_pixel_height);
		HMONITOR home = windowHomeMonitor(hwnd, head);
		if (home != nullptr && home != head) {
			wil::com_ptr<IDXGIAdapter> a = getScanoutAdapterForMonitor(home, log_level);
			if (a != nullptr) {
				if (out_window_screen != nullptr) {
					*out_window_screen = true;
				}
				return a;
			}
		}
	}
	// The head panel, by exactly the call every session made before #3118.
	return getScanoutAdapter(panel_screen_left, panel_screen_top, panel_pixel_width, panel_pixel_height,
	                         log_level);
}

uint64_t
adapterPackedLuid(IDXGIAdapter *adapter)
{
	DXGI_ADAPTER_DESC desc{};
	if (adapter == nullptr || FAILED(adapter->GetDesc(&desc))) {
		return 0;
	}
	return ((uint64_t)(uint32_t)desc.AdapterLuid.HighPart << 32) | (uint64_t)(uint32_t)desc.AdapterLuid.LowPart;
}

} // namespace xrt::auxiliary::d3d


extern "C" bool
d3d_scanout_adapter_luid(int32_t panel_screen_left,
                         int32_t panel_screen_top,
                         uint32_t panel_pixel_width,
                         uint32_t panel_pixel_height,
                         uint64_t *out_packed_luid)
{
	if (out_packed_luid == nullptr) {
		return false;
	}

	wil::com_ptr<IDXGIAdapter> adapter = xrt::auxiliary::d3d::getScanoutAdapter(
	    panel_screen_left, panel_screen_top, panel_pixel_width, panel_pixel_height, U_LOGGING_INFO);
	if (adapter == nullptr) {
		return false;
	}

	DXGI_ADAPTER_DESC desc{};
	if (FAILED(adapter->GetDesc(&desc))) {
		return false;
	}

	// Pack exactly as Vulkan hands back VkPhysicalDeviceIDProperties::deviceLUID:
	// the raw bytes of the Windows LUID.
	uint64_t packed = 0;
	static_assert(sizeof(desc.AdapterLuid) == sizeof(packed), "LUID size mismatch");
	memcpy(&packed, &desc.AdapterLuid, sizeof(packed));
	*out_packed_luid = packed;

	return true;
}
