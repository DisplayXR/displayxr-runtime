// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  "Which adapter scans out the 3D panel?" resolver (C++ flavour).
 * @ingroup aux_d3d
 */

#pragma once

#include "util/u_logging.h"

#include <dxgi.h>
#include <wil/com.h>

#include <stdint.h>


namespace xrt::auxiliary::d3d {

/*!
 * @brief The DXGI adapter that owns the output the 3D panel is scanned out on.
 *
 * The panel is located by its rect's **centre point** through
 * `MonitorFromPoint(..., MONITOR_DEFAULTTONEAREST)`. Deliberately **not**
 * edge-exact rect matching: `display_pixel_width/height` are physical panel
 * pixels while `display_screen_left/top` are virtual-screen coordinates, which
 * the OS DPI-virtualizes for a non-DPI-aware process. The centre point plus
 * `DEFAULTTONEAREST` tolerates that scaling error; comparing edges would not.
 *
 * That monitor is then mapped to an adapter by asking the OS display-config
 * database (`QueryDisplayConfig`) which kernel adapter owns the active display
 * path driving the monitor's GDI device — `sourceInfo.adapterId` is the same
 * LUID space as `DXGI_ADAPTER_DESC::AdapterLuid`. Walking DXGI outputs and
 * matching `DXGI_OUTPUT_DESC::Monitor` is only the *fallback*: on a hybrid
 * (Optimus) box a render-only discrete adapter also enumerates the internal
 * panel's output, so the output walk can name a GPU that scans out nothing.
 *
 * @param panel_screen_left Panel left edge in OS virtual-screen coordinates.
 * @param panel_screen_top Panel top edge in OS virtual-screen coordinates.
 * @param panel_pixel_width Panel width in physical pixels (0 = unknown).
 * @param panel_pixel_height Panel height in physical pixels (0 = unknown).
 * @param log_level The level to compare against for internal log messages.
 *
 * @return the adapter, or nullptr when unresolvable (caller WARNs once and
 * falls back to normal selection).
 */
wil::com_ptr<IDXGIAdapter>
getScanoutAdapter(int32_t panel_screen_left,
                  int32_t panel_screen_top,
                  uint32_t panel_pixel_width,
                  uint32_t panel_pixel_height,
                  u_logging_level log_level = U_LOGGING_INFO);

/*!
 * #3118: the adapter that scans out @p monitor — the same display-config
 * lookup (and output-walk fallback) as @ref getScanoutAdapter, for a monitor
 * the caller already holds (the window's, from `MonitorFromWindow`), so no
 * coordinate is compared across DPI spaces (docs/reference/dpi-awareness.md).
 *
 * @return the adapter, or nullptr when unresolvable or @p monitor is NULL.
 */
wil::com_ptr<IDXGIAdapter>
getScanoutAdapterForMonitor(HMONITOR monitor, u_logging_level log_level = U_LOGGING_INFO);

/*!
 * #3118: the head panel's monitor, located exactly as @ref getScanoutAdapter
 * locates it (rect centre, nearest monitor). NULL when the panel has no size.
 */
HMONITOR
headPanelMonitor(int32_t panel_screen_left,
                 int32_t panel_screen_top,
                 uint32_t panel_pixel_width,
                 uint32_t panel_pixel_height);

/*!
 * #3118 (ADR-047 Amendment 2's majority rule): the monitor holding the
 * greatest part of @p hwnd — `MonitorFromWindow` — except that an exact tie
 * with @p head_monitor goes to the head panel (both areas read in one DPI
 * space, under a per-thread per-monitor-v2 pin).
 *
 * @return the window's home monitor (possibly @p head_monitor), or NULL when
 *         the window is on no monitor or is not a window.
 */
HMONITOR
windowHomeMonitor(HWND hwnd, HMONITOR head_monitor);

/*!
 * #3118: the adapter that scans out the screen holding most of @p hwnd, or —
 * when @p follow_window is false, there is no window, the window is on no
 * monitor, or that monitor's adapter cannot be resolved — the head panel's,
 * by exactly the @ref getScanoutAdapter call every session made before.
 * A window on the head panel's monitor takes that same call, so its log
 * lines are unchanged.
 *
 * @param[out] out_window_screen  Optional: true when the window's screen
 *             (not the head panel) decided.
 */
wil::com_ptr<IDXGIAdapter>
getScanoutAdapterForWindow(HWND hwnd,
                           int32_t panel_screen_left,
                           int32_t panel_screen_top,
                           uint32_t panel_pixel_width,
                           uint32_t panel_pixel_height,
                           bool follow_window,
                           u_logging_level log_level,
                           bool *out_window_screen);

//! The adapter's LUID packed HighPart<<32 | LowPart (0 when unknown).
uint64_t
adapterPackedLuid(IDXGIAdapter *adapter);

} // namespace xrt::auxiliary::d3d
