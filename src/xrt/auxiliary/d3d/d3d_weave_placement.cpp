// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The ONE canonical `weave placement:` line.
 * @ingroup aux_d3d
 */

#include "d3d_weave_placement.h"
#include "d3d_scanout_helpers.hpp"

#include "util/u_logging.h"

#include <dxgi1_6.h>
#include <wil/com.h>

#include <atomic>
#include <mutex>

#include <stdio.h>
#include <string.h>

namespace {

//! Unpack the Vulkan-style packed LUID back into the Win32 halves.
void
unpack_luid(uint64_t packed, unsigned long *out_high, unsigned long *out_low)
{
	LUID luid = {};
	memcpy(&luid, &packed, sizeof(luid));
	*out_high = (unsigned long)luid.HighPart;
	*out_low = (unsigned long)luid.LowPart;
}

/*!
 * The adapter's marketing name, by LUID.
 *
 * A LUID alone is unreadable in a bug report ("is 00000000:0001b3c2 the iGPU?"),
 * and every caller but D3D11 has only the LUID — D3D12 hands back
 * `GetAdapterLuid()`, Vulkan hands back `deviceLUID`. So the lookup happens here
 * once rather than three times, badly.
 */
bool
adapter_name_by_luid(uint64_t packed, wchar_t *out_name, size_t out_name_chars)
{
	if (packed == 0 || out_name == nullptr || out_name_chars == 0) {
		return false;
	}
	LUID want = {};
	memcpy(&want, &packed, sizeof(want));

	wil::com_ptr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void())) || !factory) {
		return false;
	}
	for (UINT i = 0;; i++) {
		wil::com_ptr<IDXGIAdapter1> adapter;
		if (factory->EnumAdapters1(i, adapter.put()) == DXGI_ERROR_NOT_FOUND || !adapter) {
			break;
		}
		DXGI_ADAPTER_DESC1 d = {};
		if (FAILED(adapter->GetDesc1(&d))) {
			continue;
		}
		if (d.AdapterLuid.LowPart == want.LowPart && d.AdapterLuid.HighPart == want.HighPart) {
			wcsncpy_s(out_name, out_name_chars, d.Description, _TRUNCATE);
			return true;
		}
	}
	return false;
}

} // namespace

namespace {

/*!
 * The line itself. @p subject is "panel scanout" for the session panel (every
 * byte as before ADR-047 Amendment 11) and "window-screen scanout" when the
 * rect is the screen the window is on.
 */
void
log_weave_placement(uint64_t render_packed_luid,
                    int32_t panel_screen_left,
                    int32_t panel_screen_top,
                    uint32_t panel_pixel_width,
                    uint32_t panel_pixel_height,
                    bool split_active,
                    const char *short_reason,
                    const char *subject)
{
	if (short_reason == nullptr || short_reason[0] == '\0') {
		short_reason = "unknown";
	}

	wchar_t rname[128] = L"<unknown>";
	const bool render_known = adapter_name_by_luid(render_packed_luid, rname, ARRAYSIZE(rname));
	unsigned long rhi = 0, rlo = 0;
	unpack_luid(render_packed_luid, &rhi, &rlo);

	DXGI_ADAPTER_DESC pdesc = {};
	bool scanout_ok = false;
	{
		wil::com_ptr<IDXGIAdapter> panel = xrt::auxiliary::d3d::getScanoutAdapter(
		    panel_screen_left, panel_screen_top, panel_pixel_width, panel_pixel_height, U_LOGGING_INFO);
		scanout_ok = panel != nullptr && SUCCEEDED(panel->GetDesc(&pdesc));
	}

	/*
	 * The render half of the line is one of two shapes, and only one: either the
	 * adapter is named with its LUID, or it says UNKNOWN. A LUID the caller could
	 * not resolve to a name is still printed — a LUID with no name is a real
	 * diagnostic (a remote / software adapter), an invented name is not.
	 */
	if (!scanout_ok) {
		// Say so — never guess. Without the scanout adapter there is no way to
		// know whether this session crosses adapters at all.
		if (render_packed_luid == 0) {
			U_LOG_W(
			    "weave placement: render=UNKNOWN, %s=UNRESOLVED — cannot tell whether the "
			    "weave crosses adapters (split=0 reason=scanout_unresolvable) (#918)",
			    subject);
		} else {
			U_LOG_W(
			    "weave placement: render='%ls' LUID=%08lx:%08lx, %s=UNRESOLVED — cannot "
			    "tell whether the weave crosses adapters (split=0 reason=scanout_unresolvable) (#918)",
			    rname, rhi, rlo, subject);
		}
		return;
	}

	const unsigned long phi = (unsigned long)pdesc.AdapterLuid.HighPart;
	const unsigned long plo = (unsigned long)pdesc.AdapterLuid.LowPart;

	if (render_packed_luid == 0) {
		// OpenGL: no adapter-identity API exists (ADR-037 §5), so the honest
		// answer is that we do not know which adapter rendered — only that the
		// split is not implemented for this path.
		U_LOG_W(
		    "weave placement: render=UNKNOWN, %s='%ls' LUID=%08lx:%08lx — weave on the RENDER "
		    "adapter; every present crosses adapters to reach scanout if they differ (split=0 reason=%s) "
		    "(#918)",
		    subject, pdesc.Description, phi, plo, short_reason);
		return;
	}

	(void)render_known;

	if (pdesc.AdapterLuid.HighPart == (LONG)rhi && pdesc.AdapterLuid.LowPart == (DWORD)rlo) {
		U_LOG_W(
		    "weave placement: render='%ls' LUID=%08lx:%08lx, %s='%ls' LUID=%08lx:%08lx — render "
		    "and scanout share one adapter; weave is local (split=0 reason=same_adapter) (#918)",
		    rname, rhi, rlo, subject, pdesc.Description, phi, plo);
	} else if (split_active) {
		U_LOG_W(
		    "weave placement: render='%ls' LUID=%08lx:%08lx, %s='%ls' LUID=%08lx:%08lx — "
		    "weave/present on the SCANOUT adapter (split=1) (#918)",
		    rname, rhi, rlo, subject, pdesc.Description, phi, plo);
	} else {
		// ADR-037 §3 rung 2, and the whole reason the reason string exists.
		U_LOG_W(
		    "weave placement: render='%ls' LUID=%08lx:%08lx, %s='%ls' LUID=%08lx:%08lx — weave "
		    "on the RENDER adapter; every present crosses adapters to reach scanout (split=0 reason=%s) "
		    "(#918)",
		    rname, rhi, rlo, subject, pdesc.Description, phi, plo, short_reason);
	}
}

} // namespace

extern "C" void
d3d_log_weave_placement(uint64_t render_packed_luid,
                        int32_t panel_screen_left,
                        int32_t panel_screen_top,
                        uint32_t panel_pixel_width,
                        uint32_t panel_pixel_height,
                        bool split_active,
                        const char *short_reason)
{
	log_weave_placement(render_packed_luid, panel_screen_left, panel_screen_top, panel_pixel_width,
	                    panel_pixel_height, split_active, short_reason, "panel scanout");
}

extern "C" void
d3d_log_weave_placement_for_window(uint64_t render_packed_luid,
                                   int32_t screen_left,
                                   int32_t screen_top,
                                   uint32_t screen_pixel_width,
                                   uint32_t screen_pixel_height,
                                   bool window_screen,
                                   bool split_active,
                                   const char *short_reason)
{
	log_weave_placement(render_packed_luid, screen_left, screen_top, screen_pixel_width, screen_pixel_height,
	                    split_active, short_reason, window_screen ? "window-screen scanout" : "panel scanout");
}


/*
 *
 * ADR-047 Amendment 11: which screen is the window on, and which adapter scans
 * that screen out.
 *
 */

namespace {

struct placement_monitor
{
	HMONITOR monitor;
	RECT rect;
	uint64_t luid;
};

constexpr uint32_t PLACEMENT_MAX_MONITORS = 16;
constexpr uint64_t PLACEMENT_DWELL_NS = 500ull * 1000ull * 1000ull; // Amendment 2's hand-off dwell

struct placement_cache
{
	std::mutex mutex;
	bool valid = false;
	bool distinct = false;
	uint32_t count = 0;
	placement_monitor monitors[PLACEMENT_MAX_MONITORS] = {};
};

placement_cache g_placement;
std::atomic<uint32_t> g_placement_generation{1};

BOOL CALLBACK
placement_enum_cb(HMONITOR mon, HDC, LPRECT, LPARAM lp)
{
	auto *c = reinterpret_cast<placement_cache *>(lp);
	if (c->count >= PLACEMENT_MAX_MONITORS) {
		return FALSE;
	}
	MONITORINFO mi = {};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(mon, &mi)) {
		return TRUE;
	}
	placement_monitor &m = c->monitors[c->count++];
	m.monitor = mon;
	m.rect = mi.rcMonitor;
	m.luid = 0;
	return TRUE;
}

//! Caller holds the cache mutex. Quiet: nothing is logged, so a machine this
//! rule does not apply to keeps its log byte for byte.
void
placement_fill_locked(placement_cache &c)
{
	c.valid = true;
	c.distinct = false;
	c.count = 0;
	if (GetSystemMetrics(SM_CMONITORS) <= 1) {
		return; // one screen: nothing to follow, and nothing to enumerate
	}
	EnumDisplayMonitors(nullptr, nullptr, placement_enum_cb, reinterpret_cast<LPARAM>(&c));
	uint64_t first = 0;
	for (uint32_t i = 0; i < c.count; i++) {
		placement_monitor &m = c.monitors[i];
		const LONG w = m.rect.right - m.rect.left;
		const LONG h = m.rect.bottom - m.rect.top;
		if (w <= 0 || h <= 0) {
			continue;
		}
		wil::com_ptr<IDXGIAdapter> a = xrt::auxiliary::d3d::getScanoutAdapter(
		    (int32_t)m.rect.left, (int32_t)m.rect.top, (uint32_t)w, (uint32_t)h, U_LOGGING_WARN);
		DXGI_ADAPTER_DESC d = {};
		if (a == nullptr || FAILED(a->GetDesc(&d))) {
			continue;
		}
		memcpy(&m.luid, &d.AdapterLuid, sizeof(m.luid));
		if (m.luid == 0) {
			continue;
		}
		if (first == 0) {
			first = m.luid;
		} else if (m.luid != first) {
			c.distinct = true;
		}
	}
}

//! Caller holds the cache mutex.
const placement_monitor *
placement_find_locked(placement_cache &c, HMONITOR mon)
{
	if (!c.valid) {
		placement_fill_locked(c);
	}
	for (uint32_t i = 0; i < c.count; i++) {
		if (c.monitors[i].monitor == mon) {
			return &c.monitors[i];
		}
	}
	return nullptr;
}

void
placement_fill_screen(const placement_monitor &m, struct d3d_placement_screen *out)
{
	out->monitor = m.monitor;
	out->left = (int32_t)m.rect.left;
	out->top = (int32_t)m.rect.top;
	out->width = (uint32_t)(m.rect.right - m.rect.left);
	out->height = (uint32_t)(m.rect.bottom - m.rect.top);
	out->adapter_luid = m.luid;
}

//! The monitor a usable window is on; NULL for no window, a minimized one or
//! one that is on no monitor.
HMONITOR
placement_window_monitor(void *hwnd)
{
	HWND w = static_cast<HWND>(hwnd);
	if (w == nullptr || !IsWindow(w) || IsIconic(w)) {
		return nullptr;
	}
	return MonitorFromWindow(w, MONITOR_DEFAULTTONULL);
}

//! The monitor the session panel rect resolves to: the same centre-point rule
//! as getScanoutAdapter.
HMONITOR
placement_panel_monitor(int32_t left, int32_t top, uint32_t width, uint32_t height)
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
 * The screen a window is on, when that is NOT the session panel's screen and
 * its scanout adapter is known. Everything else (one adapter on the desktop, no
 * usable window, the panel's own screen, an unknown adapter) answers false.
 */
bool
placement_window_screen(void *hwnd,
                        int32_t panel_left,
                        int32_t panel_top,
                        uint32_t panel_width,
                        uint32_t panel_height,
                        struct d3d_placement_screen *out)
{
	const HMONITOR mon = placement_window_monitor(hwnd);
	if (mon == nullptr) {
		return false;
	}
	const HMONITOR panel = placement_panel_monitor(panel_left, panel_top, panel_width, panel_height);
	if (panel == nullptr || mon == panel) {
		return false;
	}
	std::lock_guard<std::mutex> lk(g_placement.mutex);
	const placement_monitor *m = placement_find_locked(g_placement, mon);
	if (!g_placement.distinct || m == nullptr || m->luid == 0) {
		return false;
	}
	placement_fill_screen(*m, out);
	return true;
}

} // namespace

extern "C" bool
d3d_placement_adapters_distinct(void)
{
	std::lock_guard<std::mutex> lk(g_placement.mutex);
	if (!g_placement.valid) {
		placement_fill_locked(g_placement);
	}
	return g_placement.distinct;
}

extern "C" void
d3d_placement_invalidate(void)
{
	{
		std::lock_guard<std::mutex> lk(g_placement.mutex);
		g_placement.valid = false;
	}
	g_placement_generation.fetch_add(1);
}

extern "C" bool
d3d_placement_scanout_rect(bool enabled, void *hwnd, int32_t *left, int32_t *top, uint32_t *width, uint32_t *height)
{
	if (!enabled || left == nullptr || top == nullptr || width == nullptr || height == nullptr) {
		return false;
	}
	struct d3d_placement_screen scr = {};
	if (!placement_window_screen(hwnd, *left, *top, *width, *height, &scr)) {
		return false;
	}
	*left = scr.left;
	*top = scr.top;
	*width = scr.width;
	*height = scr.height;
	return true;
}

extern "C" void
d3d_placement_tracker_init(struct d3d_placement_tracker *t,
                           bool enabled,
                           void *hwnd,
                           int32_t panel_left,
                           int32_t panel_top,
                           uint32_t panel_width,
                           uint32_t panel_height)
{
	if (t == nullptr) {
		return;
	}
	memset(t, 0, sizeof(*t));
	t->enabled = enabled;
	if (!enabled) {
		return;
	}
	t->generation = g_placement_generation.load();
	t->armed = d3d_placement_adapters_distinct();
	if (!t->armed) {
		return;
	}
	// The screen the create-time decision was made for: the window's when
	// d3d_placement_scanout_rect answered it, else the session panel's.
	struct d3d_placement_screen scr = {};
	if (placement_window_screen(hwnd, panel_left, panel_top, panel_width, panel_height, &scr)) {
		t->stable_monitor = scr.monitor;
	} else {
		t->stable_monitor = placement_panel_monitor(panel_left, panel_top, panel_width, panel_height);
	}
}

extern "C" bool
d3d_placement_tracker_poll(struct d3d_placement_tracker *t,
                           void *hwnd,
                           uint64_t now_ns,
                           struct d3d_placement_screen *out)
{
	if (t == nullptr || out == nullptr || !t->enabled) {
		return false;
	}
	const uint32_t gen = g_placement_generation.load();
	if (gen != t->generation) {
		// The screen list changed (hot-plug, a dock): is there a second scanout
		// adapter now? Once per change, never per frame.
		t->generation = gen;
		t->armed = d3d_placement_adapters_distinct();
		t->cand_monitor = nullptr;
		if (t->armed) {
			// Monitor handles do not survive a topology change. The placement
			// in force is taken as right for where the window is now; only a
			// later move re-decides.
			t->stable_monitor = placement_window_monitor(hwnd);
		}
	}
	if (!t->armed) {
		return false;
	}
	const HMONITOR mon = placement_window_monitor(hwnd);
	if (mon == nullptr || mon == static_cast<HMONITOR>(t->stable_monitor)) {
		t->cand_monitor = nullptr;
		return false;
	}
	if (t->stable_monitor == nullptr) {
		t->stable_monitor = mon; // first usable rect after a topology change
		return false;
	}
	if (mon != static_cast<HMONITOR>(t->cand_monitor)) {
		t->cand_monitor = mon;
		t->cand_since_ns = now_ns;
		return false;
	}
	if (now_ns - t->cand_since_ns < PLACEMENT_DWELL_NS) {
		return false;
	}
	t->stable_monitor = mon;
	t->cand_monitor = nullptr;

	memset(out, 0, sizeof(*out));
	out->monitor = mon;
	std::lock_guard<std::mutex> lk(g_placement.mutex);
	const placement_monitor *m = placement_find_locked(g_placement, mon);
	if (m == nullptr) {
		// A monitor the cache has not seen: read the desktop again, once.
		placement_fill_locked(g_placement);
		m = placement_find_locked(g_placement, mon);
	}
	if (m != nullptr) {
		placement_fill_screen(*m, out);
	}
	return true;
}

extern "C" void
d3d_placement_describe(const struct d3d_placement_screen *screen, char *buf, size_t cap)
{
	if (buf == nullptr || cap == 0) {
		return;
	}
	buf[0] = '\0';
	if (screen == nullptr) {
		return;
	}
	wchar_t name[128] = L"<unknown>";
	(void)adapter_name_by_luid(screen->adapter_luid, name, ARRAYSIZE(name));
	unsigned long hi = 0, lo = 0;
	unpack_luid(screen->adapter_luid, &hi, &lo);
	snprintf(buf, cap, "the window is on the screen at (%d,%d) %ux%u, scanned out by '%ls' LUID=%08lx:%08lx",
	         (int)screen->left, (int)screen->top, (unsigned)screen->width, (unsigned)screen->height, name, hi, lo);
}
