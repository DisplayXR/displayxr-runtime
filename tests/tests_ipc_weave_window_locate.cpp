// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067): the service's real locate handler frames the
 *         views for the window that is named, over a scripted engine.
 */

#include "catch_amalgamated.hpp"

#include "tests_ipc_weave_window_locate_fake.h"

#include <cmath>
#include <cstring>

namespace {

constexpr float kW = 800;

struct wl_window
window(uint64_t token, int32_t x)
{
	struct wl_window w = {};
	w.used = true;
	w.token = token;
	w.x = x;
	w.y = 300;
	w.w = (uint32_t)kW;
	w.h = 600;
	w.weaves = true;
	w.eye_count = 2;
	w.screen_id = 1;
	return w;
}

wl_views
locate(int client, uint32_t id, int32_t zone_x = 0, int32_t zone_w = 0, uint32_t render_views = 2)
{
	wl_views v;
	wl_locate(client, id, render_views, zone_x, zone_w, &v);
	return v;
}

//! The x of a panel pixel, metres from the panel's centre.
float
panel_x(float px)
{
	return (px - WL_PANEL_W * 0.5f) * WL_PITCH;
}

//! Does view @p i look from @p eye_x, @p z through the opening of @p width around @p centre?
bool
looks_through(const wl_views &v, int i, float eye_x, float z, float centre, float width)
{
	const float l = (centre - width / 2 - eye_x) / z;
	const float r = (centre + width / 2 - eye_x) / z;
	INFO("view " << i << ": " << v.left[i] << " .. " << v.right[i] << ", want " << l << " .. " << r);
	CHECK(v.xret == XRT_SUCCESS);
	CHECK(v.left[i] == Catch::Approx(l).margin(1e-4));
	CHECK(v.right[i] == Catch::Approx(r).margin(1e-4));
	return std::fabs(v.left[i] - l) < 1e-3f && std::fabs(v.right[i] - r) < 1e-3f;
}

//! Both views of a window at panel pixel @p x, from the tracked viewer.
bool
framed_at(const wl_views &v, float x)
{
	const float c = panel_x(x + kW / 2);
	return looks_through(v, 0, WL_EYE_L, WL_EYE_Z, c, kW * WL_PITCH) &&
	       looks_through(v, 1, WL_EYE_R, WL_EYE_Z, c, kW * WL_PITCH);
}

} // namespace

TEST_CASE("weave window locate: each window gets its own views", "[ipc][weave]")
{
	wl_reset();
	*wl_window(0, 1) = window(1, 0);
	*wl_window(0, 2) = window(2, 1500);

	const wl_views a = locate(0, 1);
	CHECK(framed_at(a, 0));
	CHECK(a.is_tracking);
	CHECK(a.rect_w_px == 800);
	CHECK(framed_at(locate(0, 2), 1500));

	SECTION("moving one leaves the other's views alone")
	{
		wl_window(0, 2)->x = 1000;
		CHECK(framed_at(locate(0, 2), 1000));
		const wl_views again = locate(0, 1);
		CHECK(std::memcmp(again.bytes, a.bytes, sizeof(a.bytes)) == 0);
	}
	SECTION("an element of a window")
	{
		const wl_views v = locate(0, 2, 100, 200);
		CHECK(looks_through(v, 0, WL_EYE_L, WL_EYE_Z, panel_x(1500 + 200), 200 * WL_PITCH));
		CHECK(looks_through(v, 1, WL_EYE_R, WL_EYE_Z, panel_x(1500 + 200), 200 * WL_PITCH));
	}
	SECTION("nobody sees the viewer: the nominal one, through this window")
	{
		wl_window(0, 2)->eye_count = 0;
		const wl_views v = locate(0, 2);
		CHECK(looks_through(v, 0, -0.0315f, WL_NOMINAL_Z, panel_x(1900), kW * WL_PITCH));
		CHECK_FALSE(v.is_tracking);
	}
	SECTION("not placed yet: the display, never the other window")
	{
		wl_window(0, 1)->w = 0;
		CHECK(looks_through(locate(0, 1), 0, WL_EYE_L, WL_EYE_Z, 0, WL_PANEL_W * WL_PITCH));
	}
	CHECK(wl_select_count() == 0);
}

TEST_CASE("weave window locate: the 3D mode's views while the display is in 2D", "[ipc][weave]")
{
	wl_reset();
	*wl_window(0, 1) = window(1, 1500);
	wl_set_mode(0);
	const float c = panel_x(1900), w = kW * WL_PITCH;

	SECTION("the display processor still reports two eyes: they are used as they are")
	{
		CHECK(framed_at(locate(0, 1), 1500));
	}
	SECTION("it reports one centred eye: a pair around it")
	{
		wl_window(0, 1)->eye_count = 1;
		const wl_views v = locate(0, 1);
		CHECK(looks_through(v, 0, 0.10f - 0.0315f, WL_EYE_Z, c, w));
		CHECK(looks_through(v, 1, 0.10f + 0.0315f, WL_EYE_Z, c, w));
	}
	SECTION("it reports nothing")
	{
		wl_window(0, 1)->eye_count = 0;
		const wl_views v = locate(0, 1);
		CHECK(looks_through(v, 0, -0.0315f, WL_NOMINAL_Z, c, w));
		CHECK(looks_through(v, 1, 0.0315f, WL_NOMINAL_Z, c, w));
	}
	SECTION("on the second screen, one centred eye")
	{
		wl_window(0, 1)->eye_count = 1;
		wl_window(0, 1)->on_second = true;
		const wl_views v = locate(0, 1);
		const float c2 = (kW / 2 - WL_SECOND_W / 2) * WL_SECOND_PITCH;
		CHECK(looks_through(v, 0, -0.0315f, WL_SECOND_EYE_Z, c2, kW * WL_SECOND_PITCH));
		CHECK(looks_through(v, 1, 0.0315f, WL_SECOND_EYE_Z, c2, kW * WL_SECOND_PITCH));
	}
	SECTION("a display without a 3D mode: one centred view, as ever")
	{
		const wl_views v = locate(0, 1, 0, 0, 1);
		CHECK(looks_through(v, 0, 0.10f, WL_EYE_Z, c, w));
	}
}

TEST_CASE("weave window locate: refused rather than framed for something else", "[ipc][weave]")
{
	wl_reset();
	*wl_window(0, 1) = window(1, 0);
	CHECK(locate(0, 2).xret == XRT_ERROR_WEAVE_REFUSED); // no such window
	CHECK(locate(0, 0).xret == XRT_ERROR_WEAVE_REFUSED);
	CHECK(locate(1, 1).xret == XRT_ERROR_WEAVE_REFUSED); // another session's
	wl_set_display_size_known(false);
	wl_window(0, 1)->w = 0;
	CHECK(locate(0, 1).xret == XRT_ERROR_WEAVE_REFUSED); // no geometry at all
	wl_set_display_size_known(true);
	wl_window(0, 1)->w = 800;
	wl_set_present_owner(0, false);
	CHECK(locate(0, 1).xret == XRT_ERROR_NOT_AUTHORIZED);
}

TEST_CASE("weave window locate: one session locates, another weaves", "[ipc][weave]")
{
	wl_reset();
	// Client 0 weaves two windows of one size at one place; the second is on the
	// other screen. Client 1 has the same two windows, made in the other order.
	*wl_window(0, 1) = window(1, 1000);
	*wl_window(0, 2) = window(2, 1000);
	wl_window(0, 2)->on_second = true;
	wl_window(0, 2)->screen_id = WL_SECOND_ID;
	*wl_window(1, 1) = window(2, 1000);
	*wl_window(1, 2) = window(1, 1000);
	wl_window(1, 1)->weaves = wl_window(1, 2)->weaves = false;

	const float c2 = (kW / 2 - WL_SECOND_W / 2) * WL_SECOND_PITCH;
	CHECK(looks_through(locate(1, 1), 0, -WL_SECOND_EYE, WL_SECOND_EYE_Z, c2, kW * WL_SECOND_PITCH));
	CHECK(framed_at(locate(1, 2), 1000));

	// A window without a handle is nobody else's, whatever its rect.
	wl_window(1, 2)->token = 0;
	CHECK(framed_at(locate(1, 2), 1000));

	// One mode table per session: its oldest weaving window's, or for a session
	// that weaves nothing, that of its peer's same window.
	CHECK(wl_table_screen(0) == 1);
	wl_window(0, 1)->weaves = false;
	CHECK(wl_table_screen(0) == WL_SECOND_ID);
	wl_window(0, 1)->weaves = true;
	CHECK(wl_table_screen(1) == WL_SECOND_ID);
	wl_window(1, 1)->token = 9;
	CHECK(wl_table_screen(1) == 0);
}
