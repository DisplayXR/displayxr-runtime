// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067): weave window objects at the state tracker.
 *
 * Host-only: the real entry points over a fake service that records every
 * message (tests_oxr_weave_window_fake.c). Two things are pinned: the lifetime
 * and validation rules of XrWeaveWindowDXR, and that a session without window
 * objects sends exactly the messages it sent before v27.
 */

#include "catch_amalgamated.hpp"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_results.h"

#include "tests_oxr_weave_window_fake.h"

#include "oxr_api_funcs.h"

#include <string>
#include <thread>
#include <vector>

namespace {

using Trace = std::vector<std::string>;

Trace
take_trace()
{
	Trace out;
	for (size_t i = 0; i < wf_trace_count(); i++) {
		out.emplace_back(wf_trace_line(i));
	}
	wf_trace_clear();
	return out;
}

struct Session
{
	XrSession h;
	explicit Session(bool ipc = true, bool ext = true) : h(wf_session_create(ipc, ext)) {}
	~Session()
	{
		destroy();
	}
	void
	destroy()
	{
		if (h != XR_NULL_HANDLE) {
			wf_session_destroy(h);
			h = XR_NULL_HANDLE;
		}
	}
	Session(const Session &) = delete;
	Session &
	operator=(const Session &) = delete;
};

void *const OS_WINDOW = (void *)(uintptr_t)0xA0;

XrResult
create(XrSession s, XrWeaveWindowDXR *out, void *os_window = OS_WINDOW, const void *next = nullptr)
{
	XrWeaveWindowCreateInfoDXR info = {};
	info.type = XR_TYPE_WEAVE_WINDOW_CREATE_INFO_DXR;
	info.next = next;
	info.windowHandle = os_window;
	return oxr_xrCreateWeaveWindowDXR(s, &info, out);
}

XrWeaveWindowDXR
make(XrSession s)
{
	XrWeaveWindowDXR w = XR_NULL_HANDLE;
	REQUIRE(create(s, &w) == XR_SUCCESS);
	REQUIRE(w != XR_NULL_HANDLE);
	return w;
}

XrWeaveWindowSelectDXR
select(XrWeaveWindowDXR w, const void *next = nullptr)
{
	XrWeaveWindowSelectDXR s = {};
	s.type = XR_TYPE_WEAVE_WINDOW_SELECT_DXR;
	s.next = next;
	s.window = w;
	return s;
}

struct Submit
{
	XrRect2Di rect = {{0, 0}, {320, 200}};
	XrWeaveSubmitRectsDXR batch = {};
	XrWeaveWindowSelectDXR sel = {};
	XrWeaveSubmitInfoDXR info = {};
	XrWeaveOutputWindowStateDXR state = {};
	XrWeaveOutputDXR out = {};

	//! @p w NULL = no select; @p rects < 0 = no batch chain (the v2 layout).
	explicit Submit(XrWeaveWindowDXR w, int rects = 1, bool with_state = true)
	{
		info.type = XR_TYPE_WEAVE_SUBMIT_INFO_DXR;
		info.inputTexture = (void *)(uintptr_t)0x100;
		info.rect = rect;
		info.firstChunk = XR_TRUE;
		if (rects >= 0) {
			batch.type = XR_TYPE_WEAVE_SUBMIT_RECTS_DXR;
			batch.rectCount = (uint32_t)rects;
			batch.rects = &rect;
			info.next = &batch;
		}
		if (w != XR_NULL_HANDLE) {
			sel = select(w, info.next);
			info.next = &sel;
		}
		out.type = XR_TYPE_WEAVE_OUTPUT_DXR;
		if (with_state) {
			state.type = XR_TYPE_WEAVE_OUTPUT_WINDOW_STATE_DXR;
			state.state = (XrWeaveWindowStateDXR)99;
			state.geometryGeneration = 99;
			out.next = &state;
		}
	}
	XrResult
	operator()(XrSession s)
	{
		return oxr_xrWeaveSubmitDXR(s, &info, &out);
	}
};

XrResult
bind2(XrSession s, void *os_window, const void *next)
{
	XrWeaveBindWindowInfoDXR b = {};
	b.type = XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR;
	b.next = next;
	b.windowHandle = os_window;
	return oxr_xrWeaveBindWindow2DXR(s, &b);
}

XrWeaveWindowGeometryDXR
geometry()
{
	XrWeaveWindowGeometryDXR g = {};
	g.type = XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR;
	g.windowOriginOnScreen = {10, 20};
	g.clientSize = {640, 480};
	g.displayId = 3;
	return g;
}

const Trace NONE = {};

} // namespace


TEST_CASE("weave window: create and destroy")
{
	wf_reset();
	Session s;
	XrWeaveWindowGeometryDXR g = geometry();
	XrWeaveWindowDXR a = XR_NULL_HANDLE;
	REQUIRE(create(s.h, &a, OS_WINDOW, &g) == XR_SUCCESS);
	CHECK(take_trace() == Trace{"window_create hwnd=0xa0 geometry=1 10,20 640x480 display=3 logical=0"});

	XrWeaveWindowDXR b = make(s.h);
	CHECK(a != b);
	CHECK(wf_live_windows() == 2);
	take_trace();

	CHECK(oxr_xrDestroyWeaveWindowDXR(a) == XR_SUCCESS);
	CHECK(take_trace() == Trace{"window_destroy 1"});
	CHECK(wf_live_windows() == 1);

	SECTION("a destroyed window is refused by every call, without a message")
	{
		CHECK(oxr_xrDestroyWeaveWindowDXR(a) == XR_ERROR_HANDLE_INVALID);
		XrRect2Di r = {{0, 0}, {10, 10}}, out = {};
		CHECK(oxr_xrWeaveWindowSnapRectDXR(a, &r, &r, &out) == XR_ERROR_HANDLE_INVALID);
		CHECK(oxr_xrWeaveWindowSetScreenFlatRegionsDXR(a, 0, nullptr) == XR_ERROR_HANDLE_INVALID);
		CHECK(Submit(a)(s.h) == XR_ERROR_HANDLE_INVALID);
		XrWeaveWindowSelectDXR sel = select(a);
		CHECK(bind2(s.h, nullptr, &sel) == XR_ERROR_HANDLE_INVALID);
		uint32_t id = 5;
		CHECK(wf_window_id_from_chain(s.h, &sel, &id) == XR_ERROR_HANDLE_INVALID);
		CHECK(id == 0);
		CHECK(take_trace() == NONE);
	}
	SECTION("its value is not given to a later window")
	{
		for (int i = 0; i < 20; i++) {
			XrWeaveWindowDXR c = make(s.h);
			CHECK(c != a);
			CHECK(oxr_xrDestroyWeaveWindowDXR(c) == XR_SUCCESS);
		}
	}
	SECTION("the other window goes on")
	{
		CHECK(Submit(b)(s.h) == XR_SUCCESS);
	}
}

TEST_CASE("weave window: NULL and garbage handles")
{
	wf_reset();
	Session s;
	make(s.h);
	CHECK(oxr_xrDestroyWeaveWindowDXR(XR_NULL_HANDLE) == XR_ERROR_HANDLE_INVALID);
	CHECK(oxr_xrDestroyWeaveWindowDXR((XrWeaveWindowDXR)(uintptr_t)0xDEADBEE0u) == XR_ERROR_HANDLE_INVALID);
	XrWeaveWindowSelectDXR sel = select(XR_NULL_HANDLE);
	CHECK(bind2(s.h, nullptr, &sel) == XR_ERROR_HANDLE_INVALID);
}

TEST_CASE("weave window: the session's end destroys its windows")
{
	wf_reset();
	Session s, other;
	XrWeaveWindowDXR a = make(s.h);
	make(s.h);
	XrWeaveWindowDXR keep = make(other.h);
	take_trace();

	s.destroy();
	Trace t = take_trace();
	REQUIRE(t.size() == 3);
	CHECK(t.back() == "session_gone"); // the windows went first, over a live session
	CHECK(wf_live_windows() == 1);
	CHECK(oxr_xrDestroyWeaveWindowDXR(a) == XR_ERROR_HANDLE_INVALID);
	CHECK(oxr_xrDestroyWeaveWindowDXR(keep) == XR_SUCCESS);
}

TEST_CASE("weave window: limits")
{
	wf_reset();
	Session s;
	std::vector<XrWeaveWindowDXR> w;
	for (uint32_t i = 0; i < XR_WEAVE_MAX_WINDOWS_DXR; i++) {
		w.push_back(make(s.h));
	}
	take_trace();
	XrWeaveWindowDXR extra = XR_NULL_HANDLE;
	CHECK(create(s.h, &extra) == XR_ERROR_LIMIT_REACHED);
	CHECK(extra == XR_NULL_HANDLE);
	CHECK(take_trace() == NONE);

	// Per session, and a destroy makes room.
	Session other;
	make(other.h);
	CHECK(oxr_xrDestroyWeaveWindowDXR(w[3]) == XR_SUCCESS);
	make(s.h);

	// The service may have less room than the session.
	Session third;
	wf_set_create_xret(XRT_ERROR_WEAVE_WINDOW_LIMIT);
	CHECK(create(third.h, &extra) == XR_ERROR_LIMIT_REACHED);
}

TEST_CASE("weave window: another session's window")
{
	wf_reset();
	Session s, other;
	make(s.h);
	XrWeaveWindowDXR foreign = make(other.h);
	take_trace();
	CHECK(Submit(foreign)(s.h) == XR_ERROR_HANDLE_INVALID);
	XrWeaveWindowSelectDXR sel = select(foreign);
	CHECK(bind2(s.h, nullptr, &sel) == XR_ERROR_HANDLE_INVALID);
	uint32_t id = 5;
	CHECK(wf_window_id_from_chain(s.h, &sel, &id) == XR_ERROR_HANDLE_INVALID);
	CHECK(take_trace() == NONE);
	CHECK(wf_window_id_from_chain(other.h, &sel, &id) == XR_SUCCESS);
	CHECK(id == 2);
}

TEST_CASE("weave window: bad create arguments")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR w = XR_NULL_HANDLE;
	XrWeaveWindowGeometryDXR g = geometry();
	g.clientSize.width = 0;
	CHECK(create(s.h, &w, OS_WINDOW, &g) == XR_ERROR_VALIDATION_FAILURE);
	XrWeaveWindowLogicalOriginDXR l = {};
	l.type = XR_TYPE_WEAVE_WINDOW_LOGICAL_ORIGIN_DXR;
	l.scale = 1.0f;
	CHECK(create(s.h, &w, OS_WINDOW, &l) == XR_ERROR_VALIDATION_FAILURE); // needs the geometry
	CHECK(oxr_xrCreateWeaveWindowDXR(s.h, nullptr, &w) == XR_ERROR_VALIDATION_FAILURE);
	CHECK(take_trace() == NONE);

	Session no_ext(true, false);
	CHECK(create(no_ext.h, &w) == XR_ERROR_FUNCTION_UNSUPPORTED);
	Session inprocess(false);
	CHECK(create(inprocess.h, &w) == XR_ERROR_FEATURE_UNSUPPORTED);
	CHECK(take_trace() == NONE);
}

TEST_CASE("weave window: a caller that never makes a window sends the pre-v27 messages")
{
	wf_reset();
	Session s;
	REQUIRE(oxr_xrWeaveBindWindowDXR(s.h, OS_WINDOW) == XR_SUCCESS);
	XrWeaveWindowGeometryDXR g = geometry();
	REQUIRE(bind2(s.h, OS_WINDOW, &g) == XR_SUCCESS);
	Submit first(XR_NULL_HANDLE, -1, false);
	REQUIRE(first(s.h) == XR_SUCCESS); // the v2 single-rect layout
	CHECK(first.out.weavedTexture == (void *)(uintptr_t)0x1000);
	CHECK(first.out.width == 640);
	Submit second(XR_NULL_HANDLE, 1, false);
	REQUIRE(second(s.h) == XR_SUCCESS);
	CHECK(second.out.weavedTexture == nullptr); // handed out once
	XrRect2Di r = {{0, 0}, {10, 10}}, snapped = {};
	REQUIRE(oxr_xrWeaveSnapWindowRectDXR(s.h, &r, &r, &snapped) == XR_SUCCESS);
	REQUIRE(oxr_xrWeaveSetScreenFlatRegionsDXR(s.h, 1, &r) == XR_SUCCESS);
	CHECK(take_trace() == Trace{
	                          "bind 0xa0",
	                          "bind 0xa0",
	                          "geometry 10,20 640x480 display=3 logical=0",
	                          "submit rects=0",
	                          "get_output",
	                          "get_fence",
	                          "submit rects=1",
	                          "snap_rect 0,0 -> 0,0",
	                          "screen_flat_regions 1",
	                      });
	CHECK_FALSE(wf_ignore_mode_request(s.h));

	// rectCount 0 stays an error for the implicit window.
	CHECK(Submit(XR_NULL_HANDLE, 0, false)(s.h) == XR_ERROR_VALIDATION_FAILURE);
	// A refusal stays the retry it was, and does not lose the session.
	wf_set_submit(XRT_ERROR_WEAVE_REFUSED, 0, 0);
	CHECK(Submit(XR_NULL_HANDLE, 1, false)(s.h) == XR_ERROR_RUNTIME_FAILURE);
	wf_set_submit(XRT_SUCCESS, 0, 0);
	CHECK(Submit(XR_NULL_HANDLE, 1, false)(s.h) == XR_SUCCESS);

	// Chained without a window, the state struct says woven.
	Submit with_state(XR_NULL_HANDLE);
	REQUIRE(with_state(s.h) == XR_SUCCESS);
	CHECK(with_state.state.state == XR_WEAVE_WINDOW_STATE_WOVEN_DXR);
	CHECK(with_state.state.geometryGeneration == 0);
}

TEST_CASE("weave window: a service without window objects leaves the session its one window")
{
	wf_reset();
	wf_set_create_xret(XRT_ERROR_FEATURE_NOT_SUPPORTED);
	Session s;
	XrWeaveWindowDXR w = XR_NULL_HANDLE;
	CHECK(create(s.h, &w) == XR_ERROR_FEATURE_UNSUPPORTED);
	CHECK(w == XR_NULL_HANDLE);
	CHECK(create(s.h, &w) == XR_ERROR_FEATURE_UNSUPPORTED); // and again: nothing is left behind
	take_trace();
	CHECK(oxr_xrWeaveBindWindowDXR(s.h, OS_WINDOW) == XR_SUCCESS);
	CHECK(Submit(XR_NULL_HANDLE, 1, false)(s.h) == XR_SUCCESS);
	CHECK(take_trace() == Trace{"bind 0xa0", "submit rects=1", "get_output", "get_fence"});
	CHECK_FALSE(wf_ignore_mode_request(s.h));
}

TEST_CASE("weave window: other create failures")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR w = XR_NULL_HANDLE;
	wf_set_create_xret(XRT_ERROR_WEAVE_REFUSED);
	CHECK(create(s.h, &w) == XR_ERROR_RUNTIME_FAILURE);
	wf_set_create_xret(XRT_SUCCESS);
	make(s.h); // not lost
	wf_set_create_xret(XRT_ERROR_IPC_FAILURE);
	CHECK(create(s.h, &w) == XR_ERROR_INSTANCE_LOST);
}

TEST_CASE("weave window: the two kinds do not mix")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR w = XR_NULL_HANDLE;
	XrRect2Di r = {{0, 0}, {10, 10}}, out = {};

	SECTION("implicit first")
	{
		SECTION("bind")
		{
			REQUIRE(oxr_xrWeaveBindWindowDXR(s.h, OS_WINDOW) == XR_SUCCESS);
		}
		SECTION("bind2")
		{
			REQUIRE(bind2(s.h, OS_WINDOW, nullptr) == XR_SUCCESS);
		}
		SECTION("submit")
		{
			REQUIRE(Submit(XR_NULL_HANDLE, 1, false)(s.h) == XR_SUCCESS);
		}
		SECTION("flat regions")
		{
			REQUIRE(oxr_xrWeaveSetScreenFlatRegionsDXR(s.h, 0, nullptr) == XR_SUCCESS);
		}
		take_trace();
		CHECK(create(s.h, &w) == XR_ERROR_VALIDATION_FAILURE);
		Session other;
		CHECK(Submit(make(other.h))(s.h) == XR_ERROR_VALIDATION_FAILURE);
	}
	SECTION("a snap does not decide")
	{
		REQUIRE(oxr_xrWeaveSnapWindowRectDXR(s.h, &r, &r, &out) == XR_SUCCESS);
		CHECK(create(s.h, &w) == XR_SUCCESS);
	}
	SECTION("windows first")
	{
		w = make(s.h);
		bool gone = GENERATE(false, true);
		if (gone) { // still a session with windows after the last one went
			REQUIRE(oxr_xrDestroyWeaveWindowDXR(w) == XR_SUCCESS);
		}
		take_trace();
		CHECK(oxr_xrWeaveBindWindowDXR(s.h, OS_WINDOW) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(bind2(s.h, OS_WINDOW, nullptr) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(Submit(XR_NULL_HANDLE)(s.h) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(oxr_xrWeaveSnapWindowRectDXR(s.h, &r, &r, &out) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(oxr_xrWeaveSetScreenFlatRegionsDXR(s.h, 0, nullptr) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(take_trace() == NONE);
		CHECK(wf_ignore_mode_request(s.h));
	}
	SECTION("the implicit window won while the service was making one")
	{
		wf_on_next_create([](void *p) { oxr_xrWeaveBindWindowDXR((XrSession)p, OS_WINDOW); }, (void *)s.h);
		CHECK(create(s.h, &w) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(wf_live_windows() == 0);
		CHECK(Submit(XR_NULL_HANDLE, 1, false)(s.h) == XR_SUCCESS);
	}
}

TEST_CASE("weave window: submits and exports are per window")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR a = make(s.h), b = make(s.h);
	take_trace();

	Submit a1(a), b1(b), a2(a);
	REQUIRE(a1(s.h) == XR_SUCCESS);
	REQUIRE(b1(s.h) == XR_SUCCESS);
	REQUIRE(a2(s.h) == XR_SUCCESS);
	// The submit names its window itself, so the calls after it need no select.
	CHECK(take_trace() == Trace{
	                          "window_submit 1 rects=1",
	                          "get_output",
	                          "get_fence",
	                          "window_submit 2 rects=1",
	                          "get_output",
	                          "get_fence",
	                          "window_submit 1 rects=1",
	                      });
	CHECK(a1.out.weavedTexture == (void *)(uintptr_t)0x1001);
	CHECK(b1.out.weavedTexture == (void *)(uintptr_t)0x1002);
	CHECK(a2.out.weavedTexture == nullptr);
	CHECK(a2.state.state == XR_WEAVE_WINDOW_STATE_WOVEN_DXR);
	CHECK(a2.state.geometryGeneration == 1);

	// One window's new size is exported again; the other's handles stand.
	wf_set_output_size(800, 600);
	Submit a3(a);
	REQUIRE(a3(s.h) == XR_SUCCESS);
	CHECK(a3.out.weavedTexture == (void *)(uintptr_t)0x1001);
	wf_set_output_size(640, 480);
	Submit b2(b);
	REQUIRE(b2(s.h) == XR_SUCCESS);
	CHECK(b2.out.weavedTexture == nullptr);

	// The single-rect layout does not exist for a window.
	CHECK(Submit(a, -1)(s.h) == XR_ERROR_VALIDATION_FAILURE);
	CHECK(Submit(a, XR_WEAVE_SUBMIT_MAX_RECTS_DXR + 1)(s.h) == XR_ERROR_VALIDATION_FAILURE);
}

TEST_CASE("weave window: a window that is not woven")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR a = make(s.h);
	uint32_t st =
	    GENERATE((uint32_t)XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN, (uint32_t)XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN,
	             (uint32_t)XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY, (uint32_t)XRT_WEAVE_WINDOW_STATE_FLAT_BUDGET,
	             (uint32_t)XRT_WEAVE_WINDOW_STATE_FLAT_GONE);
	wf_set_submit(XRT_SUCCESS, st, 4);
	take_trace();

	Submit told(a);
	CHECK(told(s.h) == XR_SUCCESS);
	CHECK((uint32_t)told.state.state == st);
	CHECK(told.state.geometryGeneration == 4);
	CHECK(told.out.weavedTexture == nullptr);
	CHECK(told.out.width == 0);
	CHECK(take_trace() == Trace{"window_submit 1 rects=1"}); // nothing to export

	Submit untold(a, 1, false);
	CHECK(untold(s.h) == XR_ERROR_RUNTIME_FAILURE);

	// Woven again: the output is handed out then.
	wf_set_submit(XRT_SUCCESS, XRT_WEAVE_WINDOW_STATE_WOVEN, 5);
	Submit back(a);
	CHECK(back(s.h) == XR_SUCCESS);
	CHECK(back.out.weavedTexture != nullptr);

	// A refusal that is not the window's is the retry it always was.
	wf_set_submit(XRT_ERROR_WEAVE_REFUSED, 0, 0);
	CHECK(Submit(a)(s.h) == XR_ERROR_RUNTIME_FAILURE);
	wf_set_submit(XRT_SUCCESS, XRT_WEAVE_WINDOW_STATE_WOVEN, 5);
	CHECK(Submit(a)(s.h) == XR_SUCCESS);
	wf_set_submit(XRT_ERROR_IPC_FAILURE, 0, 0);
	CHECK(Submit(a)(s.h) == XR_ERROR_INSTANCE_LOST);
}

TEST_CASE("weave window: no 3D area")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR a = make(s.h);
	take_trace();
	Submit e(a, 0);
	CHECK(e(s.h) == XR_SUCCESS);
	CHECK(e.state.state == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR);
	CHECK(e.out.weavedTexture == nullptr);
	Submit quiet(a, 0, false);
	CHECK(quiet(s.h) == XR_SUCCESS); // it did what was asked: no state struct needed
	CHECK(take_trace() == Trace{"window_submit_empty 1", "window_submit_empty 1"});
}

TEST_CASE("weave window: geometry, snap and flat regions of one window")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR a = make(s.h), b = make(s.h);
	XrWeaveWindowGeometryDXR g = geometry();
	XrWeaveWindowSelectDXR sel_a = select(a, &g);
	XrRect2Di r = {{5, 6}, {10, 10}}, out = {};
	take_trace();

	REQUIRE(bind2(s.h, nullptr, &sel_a) == XR_SUCCESS);
	REQUIRE(bind2(s.h, OS_WINDOW, &sel_a) == XR_SUCCESS); // its own OS window: fine
	REQUIRE(oxr_xrWeaveWindowSnapRectDXR(b, &r, &r, &out) == XR_SUCCESS);
	CHECK(out.offset.x == 6);
	CHECK(out.extent.width == 10);
	REQUIRE(oxr_xrWeaveWindowSetScreenFlatRegionsDXR(b, 1, &r) == XR_SUCCESS);
	REQUIRE(oxr_xrWeaveWindowSetScreenFlatRegionsDXR(b, 0, nullptr) == XR_SUCCESS);
	// Selected only when the window changes; never a bind.
	CHECK(take_trace() == Trace{
	                          "window_select 1",
	                          "geometry 10,20 640x480 display=3 logical=0",
	                          "geometry 10,20 640x480 display=3 logical=0",
	                          "window_select 2",
	                          "snap_rect 5,6 -> 5,6",
	                          "screen_flat_regions 1",
	                          "screen_flat_regions 0 (none)",
	                      });

	// A window is never re-bound to another OS window.
	CHECK(bind2(s.h, (void *)(uintptr_t)0xB0, &sel_a) == XR_ERROR_VALIDATION_FAILURE);
	CHECK(oxr_xrWeaveWindowSetScreenFlatRegionsDXR(b, XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR + 1, &r) ==
	      XR_ERROR_VALIDATION_FAILURE);
	CHECK(oxr_xrWeaveWindowSetScreenFlatRegionsDXR(b, 1, nullptr) == XR_ERROR_VALIDATION_FAILURE);
	CHECK(oxr_xrWeaveWindowSnapRectDXR(b, nullptr, &r, &out) == XR_ERROR_VALIDATION_FAILURE);
	CHECK(take_trace() == NONE);

	// The destroyed window was the selected one: the next is selected afresh.
	REQUIRE(oxr_xrDestroyWeaveWindowDXR(b) == XR_SUCCESS);
	REQUIRE(oxr_xrWeaveWindowSnapRectDXR(a, &r, &r, &out) == XR_SUCCESS);
	CHECK(take_trace() == Trace{"window_destroy 2", "window_select 1", "snap_rect 5,6 -> 5,6"});
}

TEST_CASE("weave window: views are located for the window that is named")
{
	wf_reset();
	Session s;
	uint32_t framed = 0;

	SECTION("a session without windows: the message used before v27")
	{
		REQUIRE(wf_locate(s.h, nullptr, &framed) == XR_SUCCESS);
		CHECK(framed == 100);
		CHECK(take_trace() == Trace{"session_locate rig=1 t=7 views=2 render=2"});
		// ... and it may still become either kind.
		make(s.h);
	}

	SECTION("two windows, whatever the submits select")
	{
		XrWeaveWindowDXR a = make(s.h), b = make(s.h);
		REQUIRE(Submit(b)(s.h) == XR_SUCCESS);
		take_trace();
		XrWeaveWindowSelectDXR sa = select(a), sb = select(b);
		REQUIRE(wf_locate(s.h, &sa, &framed) == XR_SUCCESS);
		CHECK(framed == 101);
		REQUIRE(wf_locate(s.h, &sb, &framed) == XR_SUCCESS);
		CHECK(framed == 102);
		// One message each: no select, so the submit state stays window b's.
		CHECK(take_trace() == Trace{"window_locate 1 rig=1 t=7 views=2 render=2",
		                            "window_locate 2 rig=1 t=7 views=2 render=2"});
		REQUIRE(wf_locate(s.h, &sa, &framed) == XR_SUCCESS);
		take_trace();
		XrWeaveWindowGeometryDXR g = geometry();
		XrWeaveWindowSelectDXR sg = select(b, &g);
		REQUIRE(bind2(s.h, nullptr, &sg) == XR_SUCCESS);
		for (const std::string &line : take_trace()) {
			CHECK(line.find("window_select") == std::string::npos); // b still is current
		}
		// Without a select: the session's views, as before.
		REQUIRE(wf_locate(s.h, nullptr, &framed) == XR_SUCCESS);
		CHECK(framed == 100);
	}

	SECTION("the display is in 2D: a window still gets the 3D mode's views")
	{
		XrWeaveWindowDXR a = make(s.h);
		take_trace();
		XrWeaveWindowSelectDXR sa = select(a);
		wf_set_modes(s.h, 2);
		REQUIRE(wf_locate(s.h, &sa, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"window_locate 1 rig=1 t=7 views=2 render=2"});
		// Without a select nothing changes: the active mode's.
		REQUIRE(wf_locate(s.h, nullptr, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"session_locate rig=1 t=7 views=2 render=1"});
		// A flat screen under the session's oldest window says nothing about this one.
		wf_set_table_3d_views(s.h, 1);
		REQUIRE(wf_locate(s.h, &sa, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"window_locate 1 rig=1 t=7 views=2 render=2"});
		wf_set_table_3d_views(s.h, 4);
		REQUIRE(wf_locate(s.h, &sa, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"window_locate 1 rig=1 t=7 views=2 render=4"});
	}

	SECTION("a display without a 3D mode: the active mode's, as ever")
	{
		XrWeaveWindowDXR a = make(s.h);
		take_trace();
		XrWeaveWindowSelectDXR sa = select(a);
		wf_set_modes(s.h, 0);
		REQUIRE(wf_locate(s.h, &sa, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"window_locate 1 rig=1 t=7 views=2 render=1"});
	}

	SECTION("a window this session does not have: refused, nothing asked")
	{
		XrWeaveWindowDXR a = make(s.h);
		Session other;
		XrWeaveWindowDXR foreign = make(other.h);
		REQUIRE(oxr_xrDestroyWeaveWindowDXR(a) == XR_SUCCESS);
		take_trace();
		XrWeaveWindowSelectDXR gone = select(a), theirs = select(foreign), null = select(XR_NULL_HANDLE);
		CHECK(wf_locate(s.h, &gone, &framed) == XR_ERROR_HANDLE_INVALID);
		CHECK(wf_locate(s.h, &theirs, &framed) == XR_ERROR_HANDLE_INVALID);
		CHECK(wf_locate(s.h, &null, &framed) == XR_ERROR_HANDLE_INVALID);
		CHECK(take_trace() == NONE);
	}

	SECTION("a service that weaves one window: the select has no window to name")
	{
		wf_set_create_xret(XRT_ERROR_FEATURE_NOT_SUPPORTED);
		XrWeaveWindowDXR w = XR_NULL_HANDLE;
		REQUIRE(create(s.h, &w) == XR_ERROR_FEATURE_UNSUPPORTED);
		take_trace();
		XrWeaveWindowSelectDXR sel = select(w);
		CHECK(wf_locate(s.h, &sel, &framed) == XR_ERROR_VALIDATION_FAILURE);
		CHECK(take_trace() == NONE);
		REQUIRE(wf_locate(s.h, nullptr, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"session_locate rig=1 t=7 views=2 render=2"});
	}

	SECTION("the service refuses: an error, never the session's views")
	{
		XrWeaveWindowDXR a = make(s.h);
		take_trace();
		XrWeaveWindowSelectDXR sel = select(a);
		wf_set_locate_xret(XRT_ERROR_WEAVE_REFUSED);
		CHECK(wf_locate(s.h, &sel, &framed) == XR_ERROR_RUNTIME_FAILURE);
		CHECK_FALSE(wf_session_lost(s.h));
		CHECK(take_trace() == Trace{"window_locate 1 rig=1 t=7 views=2 render=2"});
	}

	SECTION("an instance that did not enable the extension skips the struct")
	{
		Session plain(true, false);
		XrWeaveWindowSelectDXR sel = select(XR_NULL_HANDLE);
		REQUIRE(wf_locate(plain.h, &sel, &framed) == XR_SUCCESS);
		CHECK(take_trace() == Trace{"session_locate rig=1 t=7 views=2 render=2"});
	}
}

TEST_CASE("weave window: two threads, two windows")
{
	wf_reset();
	Session s;
	XrWeaveWindowDXR a = make(s.h), b = make(s.h);
	take_trace();
	auto work = [&](XrWeaveWindowDXR w) {
		for (int i = 0; i < 20; i++) {
			XrRect2Di r = {{0, 0}, {1, 1}}, out = {};
			oxr_xrWeaveWindowSnapRectDXR(w, &r, &r, &out);
			oxr_xrWeaveWindowSetScreenFlatRegionsDXR(w, 0, nullptr);
		}
	};
	std::thread t1(work, a), t2(work, b);
	t1.join();
	t2.join();
	size_t calls = 0;
	for (const std::string &l : take_trace()) {
		CHECK(l != "NESTED SCOPE");
		calls += l.rfind("window_select", 0) == 0 ? 0 : 1;
	}
	CHECK(calls == 80);
}
