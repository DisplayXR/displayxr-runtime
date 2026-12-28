// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief #1488 acceptance: XR_EXT_view_configuration_views_change.
 *
 * TWO halves, because neither alone can cover the issue's six cases.
 *
 * 1. UNIT (the bulk). oxr_views_change.c is compiled straight into this binary
 *    (the tests_rig_composer pattern) and driven with an INJECTED now_ns. That
 *    is the whole reason the state machine was extracted into its own
 *    translation unit: the throttle is then testable with no sleeping, no wall
 *    clock, no compositor and no GPU, and the kill switches arrive as plain
 *    parameters rather than as process-wide DEBUG_GET_ONCE_* caches that can
 *    only be set once per process.
 *
 *    Why not drive the real fire site instead: oxr_session_frame_end() returns
 *    at its `xc == NULL` early-out on a headless session, so the update site is
 *    unreachable from a headless harness; and the runtime library's exports are
 *    whitelisted in libopenxr.def / libopenxr.version / exported_symbols.list,
 *    so there is no dlsym seam either.
 *
 * 2. INTEGRATION (registration + the pre-change gate). Loads the BUILT runtime
 *    library via xrNegotiateLoaderRuntimeInterface exactly like
 *    tests_oxr_view_space.cpp, and proves end-to-end that the extension is
 *    advertised at specVersion 1, that an instance can enable it, and that
 *    before any change has happened an EXT-enabled instance and a plain one
 *    enumerate identical views. SKIPs (never fails) when no display processor
 *    is registered on the box.
 *
 * Issue cases -> test cases:
 *   1 EXT not enabled  -> "case 1"     6 DXR_VIEWS_CHANGE_LIVE=0 -> "case 6"
 *   2 recommended moves -> "case 2"    3 count invariant         -> "case 3"
 *   4 throttle/coalesce -> "case 4"    5 no change, no doorbell  -> "case 5"
 *
 * PR B (Design 6) adds the "PR B:" cases at the end of the unit half: the
 * IPC/shell leg's pure dims derivation, oxr_views_change_size_from_window().
 */

#include "catch_amalgamated.hpp"

#include <cstring>
#include <string>
#include <vector>

// Guards itself; inside the block below it would wrap the D3D headers too.
#include "xrt/xrt_compositor.h" // struct xrt_system_compositor_info, for the #3152 cases

extern "C" {
#include "xrt/xrt_device.h" // struct xrt_rendering_mode, for the PR B cases
#include "oxr_views_change.h"
}

#if defined(DXR_RUNTIME_LIB_PATH)
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#define XR_USE_PLATFORM_WIN32
#else
#include <dlfcn.h>
#endif
#include <openxr/openxr_loader_negotiation.h>
#endif

namespace {

constexpr uint32_t kViewCount = 2;
constexpr uint64_t kSec = OXR_VIEWS_CHANGE_MIN_PERIOD_NS;
constexpr uint64_t kMs = 1000 * 1000ULL;

//! A frozen xrCreateInstance-time snapshot, the way oxr_system_fill_in() leaves it.
struct Frozen
{
	XrViewConfigurationView v[XRT_MAX_VIEWS];

	Frozen()
	{
		std::memset(v, 0, sizeof(v));
		for (uint32_t i = 0; i < XRT_MAX_VIEWS; i++) {
			v[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
			v[i].recommendedImageRectWidth = 800;
			v[i].recommendedImageRectHeight = 600;
			v[i].maxImageRectWidth = 4096;
			v[i].maxImageRectHeight = 4096;
			v[i].recommendedSwapchainSampleCount = 1;
			v[i].maxSwapchainSampleCount = 4;
		}
	}
};

//! RAII around the state machine so every case starts from a clean lock.
struct VC
{
	struct oxr_views_change vc;
	Frozen frozen;

	VC()
	{
		REQUIRE(oxr_views_change_init(&vc) >= 0);
		// Seed every slot, not just kViewCount, so a read at a LARGER
		// count than the update used has well-defined content to prove
		// select() copies the shadow verbatim rather than inventing.
		oxr_views_change_seed(&vc, frozen.v, XRT_MAX_VIEWS);
	}
	~VC()
	{
		oxr_views_change_fini(&vc);
	}

	struct oxr_views_change_stats stats = {};

	//! Feed dims at @p now_ns; returns "the caller should ring the doorbell".
	bool
	feed(uint32_t w, uint32_t h, uint64_t now_ns, bool ext_enabled = true)
	{
		return oxr_views_change_update(&vc, frozen.v, kViewCount, w, h, now_ns, ext_enabled, &stats);
	}

	//! What xrEnumerateViewConfigurationViews would answer.
	const XrViewConfigurationView *
	read(bool ext_enabled, bool live_enabled, XrViewConfigurationView *scratch, uint32_t count = kViewCount)
	{
		return oxr_views_change_select(&vc, frozen.v, count, ext_enabled, live_enabled, scratch);
	}
};

//! The fields the extension forbids moving, plus the two it allows.
void
require_immutable_fields_match(const XrViewConfigurationView &got, const XrViewConfigurationView &frozen)
{
	REQUIRE(got.maxImageRectWidth == frozen.maxImageRectWidth);
	REQUIRE(got.maxImageRectHeight == frozen.maxImageRectHeight);
	REQUIRE(got.recommendedSwapchainSampleCount == frozen.recommendedSwapchainSampleCount);
	REQUIRE(got.maxSwapchainSampleCount == frozen.maxSwapchainSampleCount);
}

} // namespace


TEST_CASE("case 1: EXT not enabled - enumerate is frozen across a size change (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	// Baseline sample, then two real changes - fed with ext_enabled=true so
	// the shadow really does hold new values; the READ is what case 1 gates.
	t.feed(800, 600, 1 * kSec);
	t.feed(1280, 720, 2 * kSec);
	t.feed(1920, 1080, 4 * kSec);

	const XrViewConfigurationView *a = t.read(/*ext*/ false, /*live*/ true, scratch);
	REQUIRE(a == t.frozen.v); // the frozen array itself, not a copy of it

	// "Identical buffer contents ... for the lifetime of the instance": two
	// reads across the change are byte-equal to the snapshot.
	for (uint32_t i = 0; i < kViewCount; i++) {
		REQUIRE(a[i].recommendedImageRectWidth == 800);
		REQUIRE(a[i].recommendedImageRectHeight == 600);
		require_immutable_fields_match(a[i], t.frozen.v[i]);
	}
	const XrViewConfigurationView *b = t.read(false, true, scratch);
	REQUIRE(std::memcmp(a, b, sizeof(XrViewConfigurationView) * kViewCount) == 0);
}

TEST_CASE("case 2: EXT enabled - only recommendedImageRect* moves (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	t.feed(800, 600, 1 * kSec); // baseline, no change yet
	REQUIRE(t.read(true, true, scratch) == t.frozen.v);

	REQUIRE(t.feed(1280, 720, 3 * kSec)); // a real change -> doorbell

	const XrViewConfigurationView *got = t.read(true, true, scratch);
	REQUIRE(got == scratch);
	for (uint32_t i = 0; i < kViewCount; i++) {
		REQUIRE(got[i].recommendedImageRectWidth == 1280);
		REQUIRE(got[i].recommendedImageRectHeight == 720);
		// The whole point: max* and BOTH sample counts are untouched.
		require_immutable_fields_match(got[i], t.frozen.v[i]);
		REQUIRE(got[i].type == XR_TYPE_VIEW_CONFIGURATION_VIEW);
	}
}

TEST_CASE("case 3: the count is a parameter, never a baked-in view_count (#1488)", "[oxr][views_change]")
{
	VC t;
	t.feed(800, 600, 1 * kSec);
	REQUIRE(t.feed(1600, 900, 3 * kSec));

	// select() fills exactly `count` entries and touches nothing past them,
	// so the caller - which passes the count of the REQUESTED view
	// configuration type - is what decides the count, not this module.
	for (uint32_t count = 1; count <= 4; count++) {
		XrViewConfigurationView scratch[XRT_MAX_VIEWS];
		std::memset(scratch, 0xAB, sizeof(scratch));

		const XrViewConfigurationView *got = t.read(true, true, scratch, count);
		REQUIRE(got == scratch);
		for (uint32_t i = 0; i < count; i++) {
			// The update above ran with view_count == kViewCount, so
			// only those entries carry the new dims; the rest still
			// hold what oxr_views_change_seed() put there. Reading a
			// larger count must NOT invent values - it copies exactly
			// what the shadow holds.
			const bool fed = i < kViewCount;
			REQUIRE(got[i].recommendedImageRectWidth == (fed ? 1600u : 800u));
			REQUIRE(got[i].recommendedImageRectHeight == (fed ? 900u : 600u));
			require_immutable_fields_match(got[i], t.frozen.v[i]);
		}
		// Entry `count` was never written: the poison survives.
		if (count < XRT_MAX_VIEWS) {
			XrViewConfigurationView poison;
			std::memset(&poison, 0xAB, sizeof(poison));
			REQUIRE(std::memcmp(&scratch[count], &poison, sizeof(poison)) == 0);
		}
	}
}

TEST_CASE("case 4: 1 Hz throttle coalesces, and the last value wins (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	uint64_t now = 10 * kSec;
	t.feed(800, 600, now); // baseline

	// A drag-resize: 30 distinct sizes at 16 ms, i.e. ~0.5 s of burst, all
	// well inside one throttle window after the first doorbell.
	int doorbells = 0;
	uint32_t w = 800;
	for (int i = 0; i < 30; i++) {
		now += 16 * 1000 * 1000ULL;
		w += 4;
		if (t.feed(w, 600, now)) {
			doorbells++;
		}
	}
	// Exactly one: the first change re-arms immediately (last_push_ns == 0),
	// the other 29 are suppressed.
	REQUIRE(doorbells == 1);

	// ...but the ENUMERATE answer was never throttled - it already carries
	// the coalesced final value, which is what the app reads when it wakes.
	const XrViewConfigurationView *got = t.read(true, true, scratch);
	REQUIRE(got[0].recommendedImageRectWidth == w);

	// The deferred doorbell still fires, without any further change, on the
	// first frame end after the window closes: pending_push survived.
	REQUIRE(t.feed(w, 600, now + 10 * 1000 * 1000ULL) == false); // still inside 1 s
	REQUIRE(t.feed(w, 600, now + kSec) == true);                 // window closed -> deferred fire
	// 30 edges, 2 doorbells: 28 were folded into the deferred one. This is the
	// `suppressed=` field the soak line reports.
	REQUIRE(t.stats.edges == 30);
	REQUIRE(t.stats.emitted == 2);
	REQUIRE(t.stats.suppressed == 28);
	// And it does not fire twice for the same suppressed change.
	REQUIRE(t.feed(w, 600, now + 3 * kSec) == false);
}

TEST_CASE("case 5: a no-change frame produces no doorbell at all (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	// Even with the throttle wide open (each call a full second apart), a
	// frame whose dims equal the last ones must ring nothing. This is the
	// Design-7 / LOVR-hazard guarantee: a consumer that recreates swapchains
	// unconditionally on the event can never be triggered for nothing.
	for (int i = 1; i <= 10; i++) {
		REQUIRE(t.feed(800, 600, (uint64_t)i * 10 * kSec) == false);
	}
	// And no shadow was written, so the read stays on the frozen array.
	REQUIRE(t.read(true, true, scratch) == t.frozen.v);

	// The first sample after a real change also baselines without firing
	// twice: one change, one doorbell.
	REQUIRE(t.feed(1024, 768, 200 * kSec) == true);
	REQUIRE(t.feed(1024, 768, 300 * kSec) == false);
}

TEST_CASE("case 6: DXR_VIEWS_CHANGE_LIVE=0 restores case 1 with the EXT enabled (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	t.feed(800, 600, 1 * kSec);
	REQUIRE(t.feed(1280, 720, 3 * kSec));

	// Live values off: the frozen snapshot, byte for byte, even though the
	// shadow holds 1280x720.
	const XrViewConfigurationView *got = t.read(/*ext*/ true, /*live*/ false, scratch);
	REQUIRE(got == t.frozen.v);
	REQUIRE(got[0].recommendedImageRectWidth == 800);
	REQUIRE(got[0].recommendedImageRectHeight == 600);

	// The fire site ANDs the same switch into ext_enabled, so live=0 also
	// silences the doorbell - a doorbell whose enumerate answer cannot move
	// is exactly the hazard this work exists to prevent.
	VC t2;
	t2.feed(800, 600, 1 * kSec, /*ext_enabled*/ false);
	REQUIRE(t2.feed(1280, 720, 3 * kSec, /*ext_enabled*/ false) == false);
	REQUIRE(t2.read(true, true, scratch) == t2.frozen.v); // nothing was written either
}


TEST_CASE("case 7: the EVENT kill switch is the CALLER's, and never freezes live values (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	// DXR_VIEWS_CHANGE_EVENT must NOT be folded into ext_enabled. update()
	// reports the doorbell unconditionally; the fire site decides whether to
	// emit it. So with EVENT off (simulated by the caller simply ignoring the
	// return value) the shadow still moves and the next enumerate still
	// answers with the new size.
	REQUIRE(t.feed(1280, 720, 3 * kSec) == true); // caller decides what to do with this

	const XrViewConfigurationView *got = t.read(/*ext*/ true, /*live*/ true, scratch);
	REQUIRE(got == scratch);
	REQUIRE(got[0].recommendedImageRectWidth == 1280);
	REQUIRE(got[0].recommendedImageRectHeight == 720);

	// The doorbell was authorised and CONSUMED even though the caller did not
	// emit it: no backlog accumulates, so flipping EVENT back on cannot make
	// suppressed changes fire in a burst.
	REQUIRE(t.feed(1280, 720, 30 * kSec) == false);

	// The churn counters the soak line prints. emitted is 1-based and advances
	// once per authorised doorbell - that is what a run counts events/min from.
	REQUIRE(t.stats.edges == 1);
	REQUIRE(t.stats.emitted == 1);
	REQUIRE(t.stats.suppressed == 0);
	REQUIRE(t.feed(1600, 900, 60 * kSec) == true);
	REQUIRE(t.stats.edges == 2);
	REQUIRE(t.stats.emitted == 2);
	REQUIRE(t.stats.suppressed == 0);
	REQUIRE(t.stats.last_w == 1600);
	REQUIRE(t.stats.last_h == 900);

	// LIVE off IS legitimately folded into ext_enabled, and that one does
	// freeze both halves: no write, no doorbell.
	VC t2;
	REQUIRE(t2.feed(1280, 720, 3 * kSec, /*ext_enabled*/ false) == false);
	REQUIRE(t2.read(true, true, scratch) == t2.frozen.v);
}

TEST_CASE("case 8: the FIRST frame can already be a change (#1488)", "[oxr][views_change]")
{
	// The edge detector is seeded from the frozen snapshot, not from the
	// first sample. The reference value the app holds IS the snapshot, so a
	// first frame that already differs from it is a change the app must hear
	// about - otherwise enumerate stays stale until the NEXT change, which
	// may never come.
	SECTION("first frame equal to the snapshot rings nothing")
	{
		VC t;
		XrViewConfigurationView scratch[XRT_MAX_VIEWS];
		// The VC fixture seeds at the Frozen defaults, 800x600.
		REQUIRE(t.feed(800, 600, 5 * kSec) == false);
		REQUIRE(t.read(true, true, scratch) == t.frozen.v);
	}

	SECTION("first frame differing from the snapshot rings, and live moves")
	{
		VC t;
		XrViewConfigurationView scratch[XRT_MAX_VIEWS];
		REQUIRE(t.feed(900, 600, 5 * kSec) == true);

		const XrViewConfigurationView *got = t.read(true, true, scratch);
		REQUIRE(got == scratch);
		REQUIRE(got[0].recommendedImageRectWidth == 900);
		REQUIRE(got[0].recommendedImageRectHeight == 600);
		require_immutable_fields_match(got[0], t.frozen.v[0]);
	}
}


TEST_CASE("case 9: recommended* is clamped to max*, and the ceiling ends the edges (#1488)", "[oxr][views_change]")
{
	VC t;
	XrViewConfigurationView scratch[XRT_MAX_VIEWS];

	// The frozen fixture caps at 4096; narrow it so the clamp is reachable.
	for (uint32_t i = 0; i < XRT_MAX_VIEWS; i++) {
		t.frozen.v[i].maxImageRectWidth = 1920;
		t.frozen.v[i].maxImageRectHeight = 1080;
	}

	// The compositor getters return window/canvas x view_scale with NO
	// ceiling, so an oversized window (DPI virtualisation, a multi-monitor
	// span) can hand us dims above max. Publishing those would put
	// recommended > max, which the spec forbids.
	REQUIRE(t.feed(2500, 1400, 5 * kSec) == true);

	const XrViewConfigurationView *got = t.read(true, true, scratch);
	REQUIRE(got == scratch);
	for (uint32_t i = 0; i < kViewCount; i++) {
		REQUIRE(got[i].recommendedImageRectWidth == 1920);
		REQUIRE(got[i].recommendedImageRectHeight == 1080);
		REQUIRE(got[i].recommendedImageRectWidth <= got[i].maxImageRectWidth);
		REQUIRE(got[i].recommendedImageRectHeight <= got[i].maxImageRectHeight);
		// The ceiling itself is untouched, as always.
		REQUIRE(got[i].maxImageRectWidth == 1920);
		REQUIRE(got[i].maxImageRectHeight == 1080);
	}

	// Growing FURTHER past the ceiling is not a change: edge detection runs on
	// the clamped value, so a drag that keeps enlarging an already-oversized
	// window rings nothing and adds no edges.
	REQUIRE(t.feed(2600, 1400, 60 * kSec) == false);
	REQUIRE(t.feed(4000, 3000, 120 * kSec) == false);
	REQUIRE(t.stats.edges == 1);
	REQUIRE(t.stats.emitted == 1);

	// Coming back under the ceiling is a change again.
	REQUIRE(t.feed(1280, 720, 180 * kSec) == true);
	REQUIRE(t.read(true, true, scratch)[0].recommendedImageRectWidth == 1280);
}


/*
 *
 * PR B: the IPC/shell leg's dims derivation (#1488 Design 6).
 *
 * oxr_views_change_size_from_window() is the IPC stand-in for
 * comp_*_compositor_get_recommended_view_size(). It is pure - a rendering mode
 * plus a window rect in, a per-view size out - so it is tested here rather than
 * through a session, a service and a shell.
 *
 */

namespace {

//! A minimal rendering mode: only the fields the derivation reads.
static struct xrt_rendering_mode
mode_with_scale(float sx, float sy)
{
	struct xrt_rendering_mode m = {};
	m.view_count = 2;
	m.tile_columns = 2;
	m.tile_rows = 1;
	m.view_scale_x = sx;
	m.view_scale_y = sy;
	return m;
}

static struct xrt_window_metrics
window(uint32_t w, uint32_t h, bool valid = true)
{
	struct xrt_window_metrics wm = {};
	wm.window_pixel_width = w;
	wm.window_pixel_height = h;
	wm.display_pixel_width = w;
	wm.display_pixel_height = h;
	wm.valid = valid;
	return wm;
}

} // namespace

TEST_CASE("PR B: window x view_scale is what the native getter would answer (#1488)", "[oxr][views_change]")
{
	uint32_t w = 0, h = 0;

	// The shipped SBS shape: two tiles side by side, so each view is half
	// the canvas wide and full height. Same arithmetic the native
	// compositors' layer_commit performs via u_tiling_compute_canvas_view().
	struct xrt_rendering_mode sbs = mode_with_scale(0.5f, 1.0f);
	struct xrt_window_metrics wm = window(1000, 800);
	REQUIRE(oxr_views_change_size_from_window(&sbs, &wm, false, &w, &h) == true);
	REQUIRE(w == 500);
	REQUIRE(h == 800); // 800 * 1.0

	// A quad mode halves both axes.
	struct xrt_rendering_mode quad = mode_with_scale(0.5f, 0.5f);
	REQUIRE(oxr_views_change_size_from_window(&quad, &wm, false, &w, &h) == true);
	REQUIRE(w == 500);
	REQUIRE(h == 400);

	// The tile rect changes on every shell drag; the derivation follows it.
	struct xrt_window_metrics resized = window(640, 480);
	REQUIRE(oxr_views_change_size_from_window(&quad, &resized, false, &w, &h) == true);
	REQUIRE(w == 320);
	REQUIRE(h == 240);
}

TEST_CASE("PR B: a zero view_scale passes the canvas through (#1488)", "[oxr][views_change]")
{
	// u_tiling_compute_canvas_view()'s own guard: a mode that declares no
	// scale (a 2D/mono mode, or a driver that left the field at 0) means
	// "the view IS the canvas", not "the view is zero pixels".
	uint32_t w = 0, h = 0;
	struct xrt_rendering_mode mono = mode_with_scale(0.0f, 0.0f);
	struct xrt_window_metrics wm = window(1280, 720);
	REQUIRE(oxr_views_change_size_from_window(&mono, &wm, false, &w, &h) == true);
	REQUIRE(w == 1280);
	REQUIRE(h == 720);
}

TEST_CASE("PR B: a legacy app never derives dims at all (#1488 R4)", "[oxr][views_change]")
{
	// The native compositors skip their per-frame view-dim recompute for a
	// legacy app (layer_commit's `if (!c->legacy_app_tile_scaling && ...)`),
	// so their getter keeps answering the frozen compromise size and no edge
	// is ever detected. The IPC leg has no compositor-side guard, so it must
	// refuse here or R4 stops holding on this path alone.
	uint32_t w = 123, h = 456;
	struct xrt_rendering_mode sbs = mode_with_scale(0.5f, 1.0f);
	struct xrt_window_metrics wm = window(1000, 800);
	REQUIRE(oxr_views_change_size_from_window(&sbs, &wm, true, &w, &h) == false);
	REQUIRE(w == 123); // outputs untouched
	REQUIRE(h == 456);
}

/*
 *
 * #3152: the advertised size must fit the worst-case swapchain in the active
 * tile layout, whatever the window's size.
 *
 */

namespace {

static constexpr uint32_t kDispW = 7680;
static constexpr uint32_t kDispH = 4320;

//! A mode of @p cols x @p rows full-display tiles at 1/cols x 1/rows scale.
static struct xrt_rendering_mode
mode_with_layout(uint32_t cols, uint32_t rows)
{
	struct xrt_rendering_mode m = {};
	m.view_count = cols * rows;
	m.tile_columns = cols;
	m.tile_rows = rows;
	m.view_scale_x = 1.0f / (float)cols;
	m.view_scale_y = 1.0f / (float)rows;
	return m;
}

static struct xrt_system_compositor_info
swapchain_of(uint32_t w, uint32_t h)
{
	struct xrt_system_compositor_info info = {};
	info.atlas_width_pixels = w;
	info.atlas_height_pixels = h;
	return info;
}

//! The size a session with this window is told: derive, then cap.
static void
advertised(const struct xrt_rendering_mode &m, uint32_t win_w, uint32_t win_h, uint32_t *w, uint32_t *h)
{
	struct xrt_window_metrics wm = window(win_w, win_h);
	struct xrt_system_compositor_info info = swapchain_of(kDispW, kDispH);
	REQUIRE(oxr_views_change_size_from_window(&m, &wm, false, w, h) == true);
	(void)oxr_views_change_cap_to_swapchain(&m, 1, nullptr, &info, w, h);
}

} // namespace

TEST_CASE("#3152: a window larger than the display never advertises more than the swapchain holds",
          "[oxr][views_change]")
{
	const uint32_t layouts[][2] = {{1, 1}, {2, 1}, {1, 2}, {2, 2}, {4, 2}, {3, 3}};
	const uint32_t windows[][2] = {
	    {kDispW + 4, kDispH}, // wider
	    {kDispW, kDispH + 4}, // taller
	    {kDispW + 4, kDispH + 4}, {2 * kDispW, 3 * kDispH},
	    {kDispW + 4, 100}, // wider only: the height must follow the window
	    {100, kDispH + 4},
	};

	for (const auto &l : layouts) {
		struct xrt_rendering_mode m = mode_with_layout(l[0], l[1]);
		for (const auto &win : windows) {
			CAPTURE(l[0], l[1], win[0], win[1]);
			uint32_t w = 0, h = 0;
			advertised(m, win[0], win[1], &w, &h);
			CHECK(w * l[0] <= kDispW);
			CHECK(h * l[1] <= kDispH);
			// An axis past the display advertises the mode's full-display size.
			if (win[0] >= kDispW) {
				CHECK(w == kDispW / l[0]);
			}
			if (win[1] >= kDispH) {
				CHECK(h == kDispH / l[1]);
			}
		}
	}

	// The reported case: 7684 wide in a two-column layout was told 3842.
	uint32_t w = 0, h = 0;
	advertised(mode_with_layout(2, 1), 7684, 4320, &w, &h);
	CHECK(w == 3840);
	CHECK(h == 4320);
}

TEST_CASE("#3152: a window inside the display is advertised exactly as before", "[oxr][views_change]")
{
	const uint32_t layouts[][2] = {{1, 1}, {2, 1}, {1, 2}, {2, 2}, {4, 2}, {3, 3}};
	struct xrt_system_compositor_info info = swapchain_of(kDispW, kDispH);
	for (const auto &l : layouts) {
		struct xrt_rendering_mode m = mode_with_layout(l[0], l[1]);
		for (uint32_t win_w = 1; win_w <= kDispW; win_w += 61) {
			for (uint32_t win_h : {1u, 719u, 2161u, kDispH - 1, kDispH}) {
				struct xrt_window_metrics wm = window(win_w, win_h);
				uint32_t w = 0, h = 0;
				if (!oxr_views_change_size_from_window(&m, &wm, false, &w, &h)) {
					continue;
				}
				const uint32_t w0 = w, h0 = h;
				CAPTURE(l[0], l[1], win_w, win_h);
				REQUIRE_FALSE(oxr_views_change_cap_to_swapchain(&m, 1, nullptr, &info, &w, &h));
				REQUIRE(w == w0);
				REQUIRE(h == h0);
			}
		}
	}
}

TEST_CASE("#3152: the cap follows the effective layout, and stays out of legacy and unknown", "[oxr][views_change]")
{
	struct xrt_rendering_mode quilt = mode_with_layout(4, 2);
	struct xrt_system_compositor_info info = swapchain_of(kDispW, kDispH);

	// The window is on another screen whose 3D slot is 2x1: a 3840-wide view fits.
	struct xrt_effective_mode_table table = {};
	table.valid = true;
	table.slot[1].tile_columns = 2;
	table.slot[1].tile_rows = 1;
	uint32_t w = 3840, h = 4320;
	CHECK_FALSE(oxr_views_change_cap_to_swapchain(&quilt, 1, &table, &info, &w, &h));
	CHECK(w == 3840);
	w = 3842;
	CHECK(oxr_views_change_cap_to_swapchain(&quilt, 1, &table, &info, &w, &h));
	CHECK(w == 3840);

	// Outside the table's slots, or without a table: the head's own layout.
	w = 3840;
	CHECK(oxr_views_change_cap_to_swapchain(&quilt, 2, &table, &info, &w, &h));
	CHECK(w == 1920);
	CHECK(h == 2160);
	table.valid = false;
	w = 3840;
	CHECK(oxr_views_change_cap_to_swapchain(&quilt, 1, &table, &info, &w, &h));
	CHECK(w == 1920);

	// Unknown swapchain extent: no cap.
	info = swapchain_of(0, 0);
	w = 9999;
	h = 9999;
	CHECK_FALSE(oxr_views_change_cap_to_swapchain(&quilt, 1, nullptr, &info, &w, &h));
	CHECK(w == 9999);

	// A legacy app's fixed compromise size is left alone.
	info = swapchain_of(kDispW, kDispH);
	info.legacy_app_tile_scaling = true;
	CHECK_FALSE(oxr_views_change_cap_to_swapchain(&quilt, 1, nullptr, &info, &w, &h));
	CHECK(w == 9999);
	CHECK(h == 9999);
}

TEST_CASE("PR B: no usable window means no answer, which is the Linux case (#1488)", "[oxr][views_change]")
{
	uint32_t w = 7, h = 7;
	struct xrt_rendering_mode sbs = mode_with_scale(0.5f, 1.0f);

	// valid=false is exactly what a Linux service build reports: its
	// ipc_handle_compositor_get_window_metrics() has no per-client window
	// source and drops the request, so the IPC leg no-ops there.
	struct xrt_window_metrics invalid = window(1000, 800, false);
	REQUIRE(oxr_views_change_size_from_window(&sbs, &invalid, false, &w, &h) == false);

	// A slot that has not bound yet reports 0x0 (xrGetWorkspaceTileSizeDXR
	// has the same pre-bind hole) - also not an answer.
	struct xrt_window_metrics unbound = window(0, 0);
	REQUIRE(oxr_views_change_size_from_window(&sbs, &unbound, false, &w, &h) == false);

	REQUIRE(oxr_views_change_size_from_window(nullptr, &invalid, false, &w, &h) == false);
	REQUIRE(oxr_views_change_size_from_window(&sbs, nullptr, false, &w, &h) == false);

	REQUIRE(w == 7); // never written on any refusal
	REQUIRE(h == 7);
}

TEST_CASE("PR B: a cache hit COPIES the sample out (#1488)", "[oxr][views_change]")
{
	// THE REGRESSION THIS PINS. oxr_session_get_window_metrics_cached() exists
	// so the frame-end poll costs no IPC round trip, and the fire site hands it
	// a ZEROED struct. If a hit ever returned true without writing that struct,
	// the caller would see valid=false, oxr_views_change_size_from_window()
	// would refuse, and the IPC leg would produce no dims on any frame where
	// the cache was fresh -- i.e. on essentially every frame, since
	// xrLocateViews refreshes it. The doorbell would then fire only on the rare
	// stale-fallback frame. Silent, total, and invisible to a macOS build.
	struct xrt_window_metrics cached = window(1600, 900);
	cached.display_pixel_width = 3840;
	cached.display_pixel_height = 2160;

	struct xrt_window_metrics out = {}; // exactly what the fire site passes
	REQUIRE(oxr_views_change_cached_window_metrics(&cached, true, 1000, 1000 + 10 * kMs,
	                                               OXR_VIEWS_CHANGE_WM_MAX_AGE_NS, &out) == true);
	REQUIRE(out.valid == true); // the field the downstream helper gates on
	REQUIRE(out.window_pixel_width == 1600);
	REQUIRE(out.window_pixel_height == 900);
	REQUIRE(out.display_pixel_width == 3840);

	// And end to end: a hit must be able to drive the derivation, which is the
	// only reason the cache exists.
	uint32_t w = 0, h = 0;
	struct xrt_rendering_mode sbs = mode_with_scale(0.5f, 1.0f);
	REQUIRE(oxr_views_change_size_from_window(&sbs, &out, false, &w, &h) == true);
	REQUIRE(w == 800);
	REQUIRE(h == 900);
}

TEST_CASE("PR B: a stale or empty cache falls through untouched (#1488)", "[oxr][views_change]")
{
	struct xrt_window_metrics cached = window(1600, 900);
	struct xrt_window_metrics out = {};

	// Nothing remembered yet.
	REQUIRE(oxr_views_change_cached_window_metrics(&cached, false, 1000, 1000, OXR_VIEWS_CHANGE_WM_MAX_AGE_NS,
	                                               &out) == false);

	// Exactly at the ceiling is stale; one nanosecond under it is fresh.
	REQUIRE(oxr_views_change_cached_window_metrics(&cached, true, 1000, 1000 + OXR_VIEWS_CHANGE_WM_MAX_AGE_NS,
	                                               OXR_VIEWS_CHANGE_WM_MAX_AGE_NS, &out) == false);
	REQUIRE(oxr_views_change_cached_window_metrics(&cached, true, 1000, 1000 + OXR_VIEWS_CHANGE_WM_MAX_AGE_NS - 1,
	                                               OXR_VIEWS_CHANGE_WM_MAX_AGE_NS, &out) == true);

	// Every refusal leaves the caller's struct alone, so it can fall through to
	// the real query without having been half-written.
	struct xrt_window_metrics untouched = {};
	REQUIRE(oxr_views_change_cached_window_metrics(&cached, true, 1000, 1000 + 10 * OXR_VIEWS_CHANGE_WM_MAX_AGE_NS,
	                                               OXR_VIEWS_CHANGE_WM_MAX_AGE_NS, &untouched) == false);
	REQUIRE(untouched.valid == false);
	REQUIRE(untouched.window_pixel_width == 0);

	REQUIRE(oxr_views_change_cached_window_metrics(nullptr, true, 1000, 1000, OXR_VIEWS_CHANGE_WM_MAX_AGE_NS,
	                                               &untouched) == false);
}


/*
 *
 * Integration half: registration + the pre-change gate, through the public API.
 *
 */

#if defined(DXR_RUNTIME_LIB_PATH)
namespace {

struct Runtime
{
	PFN_xrGetInstanceProcAddr gipa = nullptr;
	XrInstance instance = XR_NULL_HANDLE;

	template <typename T>
	T
	fn(const char *name)
	{
		PFN_xrVoidFunction f = nullptr;
		if (XR_FAILED(gipa(instance, name, &f))) {
			return nullptr;
		}
		return reinterpret_cast<T>(f);
	}
	~Runtime()
	{
		if (instance != XR_NULL_HANDLE) {
			auto destroy = fn<PFN_xrDestroyInstance>("xrDestroyInstance");
			if (destroy != nullptr) {
				destroy(instance);
			}
		}
	}
};

bool
load_gipa(Runtime &rt)
{
	const char *path = DXR_RUNTIME_LIB_PATH;
	PFN_xrNegotiateLoaderRuntimeInterface negotiate = nullptr;
#if defined(_WIN32)
	HMODULE mod = LoadLibraryA(path);
	if (mod == nullptr) {
		return false;
	}
	negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
	    GetProcAddress(mod, "xrNegotiateLoaderRuntimeInterface"));
#else
	void *mod = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (mod == nullptr) {
		return false;
	}
	negotiate =
	    reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(dlsym(mod, "xrNegotiateLoaderRuntimeInterface"));
#endif
	if (negotiate == nullptr) {
		return false;
	}

	XrNegotiateLoaderInfo li = {};
	li.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
	li.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
	li.structSize = sizeof(li);
	li.minInterfaceVersion = 1;
	li.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
	li.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
	li.maxApiVersion = XR_MAKE_VERSION(1, 1, 999);

	XrNegotiateRuntimeRequest req = {};
	req.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
	req.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
	req.structSize = sizeof(req);

	if (XR_FAILED(negotiate(&li, &req)) || req.getInstanceProcAddr == nullptr) {
		return false;
	}
	rt.gipa = req.getInstanceProcAddr;
	return true;
}

} // namespace

TEST_CASE("integration: the extension is advertised and enabling it changes nothing yet (#1488)",
          "[oxr][views_change][integration]")
{
	Runtime probe;
	if (!load_gipa(probe)) {
		SKIP("runtime library not loadable: " DXR_RUNTIME_LIB_PATH);
		return;
	}

	// (a) advertised at specVersion 1.
	auto enumExt = probe.fn<PFN_xrEnumerateInstanceExtensionProperties>("xrEnumerateInstanceExtensionProperties");
	REQUIRE(enumExt != nullptr);
	uint32_t n = 0;
	REQUIRE(XR_SUCCEEDED(enumExt(nullptr, 0, &n, nullptr)));
	std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
	REQUIRE(XR_SUCCEEDED(enumExt(nullptr, n, &n, props.data())));

	const XrExtensionProperties *found = nullptr;
	for (const auto &p : props) {
		if (std::strcmp(p.extensionName, XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME) == 0) {
			found = &p;
		}
	}
	REQUIRE(found != nullptr);
	REQUIRE(found->extensionVersion == XR_EXT_view_configuration_views_change_SPEC_VERSION);

	// (b) an instance can enable it, and before any change has happened it
	//     enumerates exactly what a plain instance does.
	auto bring_up = [&](Runtime &rt, bool with_ext) -> bool {
		if (!load_gipa(rt)) {
			return false;
		}
		std::vector<const char *> exts;
		if (with_ext) {
			exts.push_back(XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME);
		}
		XrInstanceCreateInfo ici = {XR_TYPE_INSTANCE_CREATE_INFO};
		std::snprintf(ici.applicationInfo.applicationName, sizeof(ici.applicationInfo.applicationName),
		              "tests_oxr_view_config_views_change");
		ici.applicationInfo.applicationVersion = 1;
		std::snprintf(ici.applicationInfo.engineName, sizeof(ici.applicationInfo.engineName), "catch2");
		ici.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
		ici.enabledExtensionCount = (uint32_t)exts.size();
		ici.enabledExtensionNames = exts.empty() ? nullptr : exts.data();
		auto createInstance = rt.fn<PFN_xrCreateInstance>("xrCreateInstance");
		return XR_SUCCEEDED(createInstance(&ici, &rt.instance));
	};

	auto enumerate = [&](Runtime &rt, std::vector<XrViewConfigurationView> &out) -> bool {
		XrSystemGetInfo sgi = {XR_TYPE_SYSTEM_GET_INFO};
		sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
		XrSystemId sys = XR_NULL_SYSTEM_ID;
		auto getSystem = rt.fn<PFN_xrGetSystem>("xrGetSystem");
		if (XR_FAILED(getSystem(rt.instance, &sgi, &sys))) {
			return false;
		}
		auto enumViews = rt.fn<PFN_xrEnumerateViewConfigurationViews>("xrEnumerateViewConfigurationViews");
		uint32_t c = 0;
		if (XR_FAILED(enumViews(rt.instance, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &c, nullptr))) {
			return false;
		}
		out.assign(c, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
		return XR_SUCCEEDED(
		    enumViews(rt.instance, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, c, &c, out.data()));
	};

	Runtime plain;
	if (!bring_up(plain, false)) {
		// No display processor registered - the environment, not the code.
		SKIP(
		    "xrCreateInstance failed - no display processor registered? "
		    "Register the sim-display plug-in to run this case.");
		return;
	}
	Runtime with_ext;
	REQUIRE(bring_up(with_ext, true)); // enabling the EXT must succeed

	std::vector<XrViewConfigurationView> a, b;
	REQUIRE(enumerate(plain, a));
	REQUIRE(enumerate(with_ext, b));

	REQUIRE(a.size() == b.size()); // the view COUNT never moves
	REQUIRE(!a.empty());
	for (size_t i = 0; i < a.size(); i++) {
		// No change has happened, so views_change.valid is false and the
		// EXT-enabled instance must still answer from the snapshot.
		REQUIRE(a[i].recommendedImageRectWidth == b[i].recommendedImageRectWidth);
		REQUIRE(a[i].recommendedImageRectHeight == b[i].recommendedImageRectHeight);
		REQUIRE(a[i].maxImageRectWidth == b[i].maxImageRectWidth);
		REQUIRE(a[i].maxImageRectHeight == b[i].maxImageRectHeight);
		REQUIRE(a[i].recommendedSwapchainSampleCount == b[i].recommendedSwapchainSampleCount);
		REQUIRE(a[i].maxSwapchainSampleCount == b[i].maxSwapchainSampleCount);
	}
}
#endif // DXR_RUNTIME_LIB_PATH
