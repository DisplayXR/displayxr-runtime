// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Pins the desktop-Linux placement fallback for a process with no X11
 *         display (the 2026-11-30 ds1-linux incident): Mutter DisplayConfig's
 *         GetCurrentState parsed, turned into the X11 placement space, joined
 *         to the DRM connectors and picked by the claim / connector-mode
 *         rules — all without a desktop.
 *
 * The fixture is the DS1 box as Mutter reported it live: laptop eDP-1
 * 2880x1800 at 166.67 % (logical 1728x1080 at 0,0, primary) and the DS1 on
 * HDMI-1 3840x2160 at 200 % (logical 1920x1080 at 1728,0), LOGICAL layout,
 * xwayland-native-scaling on. X11/RandR sees eDP-1 3456x2160 at (0,0) and
 * HDMI-1 3840x2160 at (3456,0); the fallback must reproduce exactly that.
 */

#include "catch_amalgamated.hpp"

#include "os/os_display_connector_linux.h"
#include "os/os_display_desktop.h"
#include "os/os_display_edid_linux.h"
#include "os/os_display_edid_parse.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef DXR_TEST_HAVE_DBUS
#include <dbus/dbus.h>
#endif

namespace {

//! The DS1's EDID base block (same bytes as tests_aux_display_edid_linux).
const uint8_t DS1_EDID[128] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x04, 0x72, 0x01, 0x00, 0x5e, 0xf0, 0x2e, 0x32, 0x16, 0x21, 0x01,
    0x03, 0x80, 0x22, 0x13, 0x78, 0x2a, 0xce, 0xb5, 0xa6, 0x54, 0x34, 0xb6, 0x25, 0x0e, 0x50, 0x54, 0xbd, 0xef, 0x00,
    0x71, 0x4f, 0x81, 0x40, 0x81, 0x80, 0x81, 0xc0, 0x95, 0x00, 0xb3, 0x00, 0xd1, 0xc0, 0x01, 0x01, 0x08, 0xe8, 0x00,
    0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58, 0x8a, 0x00, 0x58, 0xc1, 0x10, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfe,
    0x00, 0x46, 0x46, 0x52, 0x32, 0x41, 0x41, 0x41, 0x30, 0x30, 0x31, 0x0a, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00,
    0x44, 0x53, 0x31, 0x5f, 0x31, 0x35, 0x36, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x17,
    0x4c, 0x1e, 0x87, 0x3c, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0x71,
};

const double LAPTOP_SCALE = 1.6666666269302368; // Mutter's own double for 166.67 %

os_display_mutter_monitor
mutter_mon(const char *conn, uint32_t w, uint32_t h, int32_t lx, int32_t ly, double scale, bool primary)
{
	os_display_mutter_monitor m = {};
	std::snprintf(m.connector, sizeof(m.connector), "%s", conn);
	m.mode_w = w;
	m.mode_h = h;
	m.pref_w = w;
	m.pref_h = h;
	m.refresh_mhz = 60000;
	m.placed = true;
	m.logical_x = lx;
	m.logical_y = ly;
	m.scale = scale;
	m.primary = primary;
	return m;
}

//! The DS1 box, as GetCurrentState reported it on 2026-11-30.
os_display_mutter_state
ds1_box_state()
{
	os_display_mutter_state st = {};
	st.layout = OS_DISPLAY_MUTTER_LAYOUT_LOGICAL;
	st.monitors[0] = mutter_mon("eDP-1", 2880, 1800, 0, 0, LAPTOP_SCALE, true);
	st.monitors[1] = mutter_mon("HDMI-1", 3840, 2160, 1728, 0, 2.0, false);
	st.count = 2;
	return st;
}

os_display_drm_connector
drm_conn(const char *name, const uint8_t *edid, size_t len, uint32_t mode_w, uint32_t mode_h)
{
	os_display_drm_connector c = {};
	std::snprintf(c.name, sizeof(c.name), "%s", name);
	c.enabled = true;
	if (edid != nullptr) {
		c.has_edid = os_display_edid_parse(edid, len, &c.edid);
	}
	c.mode_w[0] = mode_w;
	c.mode_h[0] = mode_h;
	c.mode_count = 1;
	return c;
}

} // namespace

TEST_CASE("mutter fallback: the DS1 box lands where X11 would put it")
{
	const os_display_mutter_state st = ds1_box_state();
	os_display_desktop_info mons[4];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 4) == 2);

	// eDP-1: logical 1728x1080 x G=2 (ceil of the largest scale, 2.0).
	CHECK(std::string(mons[0].device_name) == "eDP-1");
	CHECK(mons[0].left == 0);
	CHECK(mons[0].top == 0);
	CHECK(mons[0].width == 3456);
	CHECK(mons[0].height == 2160);
	CHECK(mons[0].is_primary);

	// HDMI-1: the panel at (3456, 0), 3840x2160 — the healthy log line's
	// "found the panel at (3456, 0) on 'HDMI-1'".
	CHECK(std::string(mons[1].device_name) == "HDMI-1");
	CHECK(mons[1].left == 3456);
	CHECK(mons[1].top == 0);
	CHECK(mons[1].width == 3840);
	CHECK(mons[1].height == 2160);
	CHECK_FALSE(mons[1].is_primary);
	CHECK(mons[1].native_width == 3840);
	CHECK(mons[1].native_height == 2160);
	CHECK(mons[1].preferred_width == 3840);
	CHECK(mons[1].scale == Catch::Approx(2.0));
	CHECK(mons[1].native_source == OS_DISPLAY_NATIVE_SOURCE_COMPOSITOR);
	CHECK(mons[1].native_refresh_mhz == 60000);

	for (int i = 0; i < 2; i++) {
		CHECK(mons[i].rect_source == OS_DISPLAY_RECT_SOURCE_COMPOSITOR);
		CHECK(mons[i].width_in_caller_dpi == mons[i].width);
		CHECK(mons[i].height_in_caller_dpi == mons[i].height);
	}
}

TEST_CASE("mutter fallback: the weave panel frame is G-invariant")
{
	// The service weave path converts the X11 origin back to device px with
	// root = desktop_w * scale / native_w (u_weave_present_origin.h), so the
	// panel's device origin is logical_x * scale whatever G the fallback
	// assumed. Pin that the fallback keeps desktop_w and left in one space.
	const os_display_mutter_state st = ds1_box_state();
	os_display_desktop_info mons[2];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 2) == 2);
	const double root = (double)mons[1].width * mons[1].scale / (double)mons[1].native_width;
	CHECK(root == Catch::Approx(2.0));
	CHECK((double)mons[1].left / root * mons[1].scale == Catch::Approx(1728.0 * 2.0));
}

TEST_CASE("mutter fallback: PHYSICAL layout is device px, G = 1")
{
	os_display_mutter_state st = {};
	st.layout = OS_DISPLAY_MUTTER_LAYOUT_PHYSICAL;
	st.monitors[0] = mutter_mon("eDP-1", 2880, 1800, 0, 0, 2.0, true);
	st.monitors[1] = mutter_mon("HDMI-1", 3840, 2160, 2880, 0, 2.0, false);
	st.count = 2;
	os_display_desktop_info mons[2];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 2) == 2);
	CHECK(mons[0].width == 2880);
	CHECK(mons[0].height == 1800);
	CHECK(mons[1].left == 2880);
	CHECK(mons[1].width == 3840);
	CHECK(mons[1].height == 2160);
}

TEST_CASE("mutter fallback: unit scale, rotation and disabled connectors")
{
	os_display_mutter_state st = {};
	st.layout = OS_DISPLAY_MUTTER_LAYOUT_LOGICAL;
	st.monitors[0] = mutter_mon("DP-1", 1920, 1080, 0, 0, 1.0, true);
	// Portrait: transform 1 (90 degrees) swaps the extent.
	st.monitors[1] = mutter_mon("DP-2", 1920, 1080, 1920, 0, 1.0, false);
	st.monitors[1].transform = 1;
	// Connected but disabled: no logical monitor, no current mode.
	st.monitors[2] = mutter_mon("HDMI-1", 0, 0, 0, 0, 0.0, false);
	st.monitors[2].placed = false;
	st.count = 3;
	os_display_desktop_info mons[4];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 4) == 2);
	CHECK(mons[0].width == 1920);
	CHECK(mons[1].left == 1920);
	CHECK(mons[1].width == 1080);
	CHECK(mons[1].height == 1920);
	CHECK(os_display_mutter_to_desktop(&st, mons, 1) == 1);
	CHECK(os_display_mutter_to_desktop(nullptr, mons, 4) == 0);
}

TEST_CASE("mutter fallback: joined to DRM, the DS1 keeps its EDID identity at (3456, 0)")
{
	const os_display_mutter_state st = ds1_box_state();
	os_display_desktop_info mons[2];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 2) == 2);

	os_display_drm_connector drm[2];
	drm[0] = drm_conn("card1-eDP-1", nullptr, 0, 2880, 1800);
	drm[1] = drm_conn("card1-HDMI-A-1", DS1_EDID, sizeof(DS1_EDID), 3840, 2160);

	os_display_edid_monitor out[4];
	REQUIRE(os_display_edid_linux_join(mons, nullptr, 2, drm, 2, out, 4) == 2);
	const os_display_edid_monitor &ds1 = out[1];
	CHECK(ds1.screen_left == 3456);
	CHECK(ds1.screen_top == 0);
	CHECK_FALSE(ds1.origin_unknown);
	CHECK(ds1.origin_from_compositor);
	CHECK(ds1.join == OS_EDID_JOIN_NAME);
	CHECK(std::string(ds1.connector) == "card1-HDMI-A-1");
	CHECK(ds1.serial_number == 0x322EF05Eu);
	CHECK(ds1.physical_width_mm > 0);

	// Without any placement source the same connectors are origin-unknown —
	// what the incident's service had.
	os_display_edid_monitor none[4];
	REQUIRE(os_display_edid_linux_join(nullptr, nullptr, 0, drm, 2, none, 4) == 2);
	CHECK(none[1].origin_unknown);
	CHECK_FALSE(none[1].origin_from_compositor);
}

TEST_CASE("mutter fallback: the claim and connector-mode rules find HDMI-1")
{
	const os_display_mutter_state st = ds1_box_state();
	os_display_desktop_info mons[2];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 2) == 2);

	// The plug-in reports (0, 0) without vouching for it.
	os_display_panel_hint hint = {};
	hint.pixel_width = 3840;
	hint.pixel_height = 2160;
	hint.width_m = 0.344f;
	hint.height_m = 0.193f;

	// Claim rule: the plug-in claims the HDMI-1 record.
	os_display_panel_claim claim = {};
	claim.left = mons[1].left;
	claim.top = mons[1].top;
	claim.width = mons[1].width;
	claim.height = mons[1].height;
	claim.verified = true;
	bool overrides = true;
	CHECK(os_display_desktop_select_claim(&claim, 1, &hint, &overrides) == 0);
	CHECK_FALSE(overrides);

	// Size rules: the connector running the panel's native mode.
	os_display_panel_match match = {};
	CHECK(os_display_desktop_select_by_size(mons, 2, &hint, &match) == 1);
	CHECK(match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE);
}

TEST_CASE("mutter fallback: source decision")
{
	CHECK(os_display_linux_pick_rect_source(2, 2) == OS_DISPLAY_RECT_SOURCE_WINDOW_SYSTEM);
	CHECK(os_display_linux_pick_rect_source(1, 0) == OS_DISPLAY_RECT_SOURCE_WINDOW_SYSTEM);
	CHECK(os_display_linux_pick_rect_source(0, 2) == OS_DISPLAY_RECT_SOURCE_COMPOSITOR);
	CHECK(os_display_linux_pick_rect_source(0, 0) == OS_DISPLAY_RECT_SOURCE_NONE);
}

TEST_CASE("mutter fallback: session environment report")
{
	const char *d = std::getenv("DISPLAY");
	const char *w = std::getenv("WAYLAND_DISPLAY");
	const std::string saved_d = d != nullptr ? d : "";
	const std::string saved_w = w != nullptr ? w : "";

	os_display_session_env env = {};

	unsetenv("DISPLAY");
	unsetenv("WAYLAND_DISPLAY");
	os_display_session_env_read(&env);
	CHECK_FALSE(env.have_x11);
	CHECK_FALSE(env.have_wayland);
	CHECK(std::string(env.missing) == "DISPLAY WAYLAND_DISPLAY");

	setenv("WAYLAND_DISPLAY", "wayland-0", 1);
	os_display_session_env_read(&env);
	CHECK(env.have_wayland);
	CHECK(std::string(env.missing) == "DISPLAY");

	setenv("DISPLAY", ":0", 1);
	unsetenv("WAYLAND_DISPLAY");
	os_display_session_env_read(&env);
	CHECK(env.have_x11);
	CHECK(std::string(env.missing) == "WAYLAND_DISPLAY");

	setenv("WAYLAND_DISPLAY", "", 1); // set but empty counts as missing
	os_display_session_env_read(&env);
	CHECK_FALSE(env.have_wayland);

	setenv("WAYLAND_DISPLAY", "wayland-0", 1);
	os_display_session_env_read(&env);
	CHECK(std::string(env.missing).empty());

	if (d != nullptr) {
		setenv("DISPLAY", saved_d.c_str(), 1);
	} else {
		unsetenv("DISPLAY");
	}
	if (w != nullptr) {
		setenv("WAYLAND_DISPLAY", saved_w.c_str(), 1);
	} else {
		unsetenv("WAYLAND_DISPLAY");
	}
}

#ifdef DXR_TEST_HAVE_DBUS
namespace {

void
append_mode(DBusMessageIter *modes, const char *id, int32_t w, int32_t h, double refresh, double scale, bool current)
{
	DBusMessageIter mode, scales, props;
	dbus_message_iter_open_container(modes, DBUS_TYPE_STRUCT, nullptr, &mode);
	dbus_message_iter_append_basic(&mode, DBUS_TYPE_STRING, &id);
	dbus_message_iter_append_basic(&mode, DBUS_TYPE_INT32, &w);
	dbus_message_iter_append_basic(&mode, DBUS_TYPE_INT32, &h);
	dbus_message_iter_append_basic(&mode, DBUS_TYPE_DOUBLE, &refresh);
	dbus_message_iter_append_basic(&mode, DBUS_TYPE_DOUBLE, &scale);
	dbus_message_iter_open_container(&mode, DBUS_TYPE_ARRAY, "d", &scales);
	const double s1 = 1.0, s2 = 2.0;
	dbus_message_iter_append_basic(&scales, DBUS_TYPE_DOUBLE, &s1);
	dbus_message_iter_append_basic(&scales, DBUS_TYPE_DOUBLE, &s2);
	dbus_message_iter_close_container(&mode, &scales);
	dbus_message_iter_open_container(&mode, DBUS_TYPE_ARRAY, "{sv}", &props);
	if (current) {
		const char *keys[2] = {"is-current", "is-preferred"};
		for (const char *k : keys) {
			DBusMessageIter e, v;
			dbus_bool_t t = TRUE;
			dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, nullptr, &e);
			dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &k);
			dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "b", &v);
			dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &t);
			dbus_message_iter_close_container(&e, &v);
			dbus_message_iter_close_container(&props, &e);
		}
	}
	dbus_message_iter_close_container(&mode, &props);
	dbus_message_iter_close_container(modes, &mode);
}

void
append_spec(DBusMessageIter *parent, const char *connector, const char *vendor, const char *product, const char *serial)
{
	DBusMessageIter spec;
	dbus_message_iter_open_container(parent, DBUS_TYPE_STRUCT, nullptr, &spec);
	dbus_message_iter_append_basic(&spec, DBUS_TYPE_STRING, &connector);
	dbus_message_iter_append_basic(&spec, DBUS_TYPE_STRING, &vendor);
	dbus_message_iter_append_basic(&spec, DBUS_TYPE_STRING, &product);
	dbus_message_iter_append_basic(&spec, DBUS_TYPE_STRING, &serial);
	dbus_message_iter_close_container(parent, &spec);
}

void
append_empty_dict(DBusMessageIter *parent)
{
	DBusMessageIter d;
	dbus_message_iter_open_container(parent, DBUS_TYPE_ARRAY, "{sv}", &d);
	dbus_message_iter_close_container(parent, &d);
}

void
append_monitor(DBusMessageIter *mons,
               const char *connector,
               const char *vendor,
               const char *product,
               const char *serial,
               int32_t w,
               int32_t h,
               double scale)
{
	DBusMessageIter mon, modes;
	dbus_message_iter_open_container(mons, DBUS_TYPE_STRUCT, nullptr, &mon);
	append_spec(&mon, connector, vendor, product, serial);
	dbus_message_iter_open_container(&mon, DBUS_TYPE_ARRAY, "(siiddada{sv})", &modes);
	char id[64];
	std::snprintf(id, sizeof(id), "%dx%d@60.000", w, h);
	append_mode(&modes, id, w, h, 60.0, scale, true);
	// A non-current mode, which must not be taken.
	append_mode(&modes, "1920x1080@60.000", 1920, 1080, 60.0, 1.0, false);
	dbus_message_iter_close_container(&mon, &modes);
	append_empty_dict(&mon);
	dbus_message_iter_close_container(mons, &mon);
}

void
append_logical(DBusMessageIter *lms,
               int32_t x,
               int32_t y,
               double scale,
               bool primary,
               const char *connector,
               const char *vendor,
               const char *product,
               const char *serial)
{
	DBusMessageIter lm, specs;
	const uint32_t transform = 0;
	const dbus_bool_t prim = primary ? TRUE : FALSE;
	dbus_message_iter_open_container(lms, DBUS_TYPE_STRUCT, nullptr, &lm);
	dbus_message_iter_append_basic(&lm, DBUS_TYPE_INT32, &x);
	dbus_message_iter_append_basic(&lm, DBUS_TYPE_INT32, &y);
	dbus_message_iter_append_basic(&lm, DBUS_TYPE_DOUBLE, &scale);
	dbus_message_iter_append_basic(&lm, DBUS_TYPE_UINT32, &transform);
	dbus_message_iter_append_basic(&lm, DBUS_TYPE_BOOLEAN, &prim);
	dbus_message_iter_open_container(&lm, DBUS_TYPE_ARRAY, "(ssss)", &specs);
	append_spec(&specs, connector, vendor, product, serial);
	dbus_message_iter_close_container(&lm, &specs);
	append_empty_dict(&lm);
	dbus_message_iter_close_container(lms, &lm);
}

//! The DS1 box's GetCurrentState reply, byte-for-byte in shape.
DBusMessage *
ds1_box_reply(uint32_t layout_mode)
{
	DBusMessage *msg = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
	DBusMessageIter top, mons, lms, props;
	dbus_message_iter_init_append(msg, &top);
	const uint32_t serial = 7;
	dbus_message_iter_append_basic(&top, DBUS_TYPE_UINT32, &serial);

	dbus_message_iter_open_container(&top, DBUS_TYPE_ARRAY, "((ssss)a(siiddada{sv})a{sv})", &mons);
	append_monitor(&mons, "eDP-1", "SDC", "ATNA40HQ10-0 ", "0x0000003f", 2880, 1800, LAPTOP_SCALE);
	append_monitor(&mons, "HDMI-1", "ACR", "DS1_156", "0x322ef05e", 3840, 2160, 2.0);
	dbus_message_iter_close_container(&top, &mons);

	dbus_message_iter_open_container(&top, DBUS_TYPE_ARRAY, "(iiduba(ssss)a{sv})", &lms);
	append_logical(&lms, 0, 0, LAPTOP_SCALE, true, "eDP-1", "SDC", "ATNA40HQ10-0 ", "0x0000003f");
	append_logical(&lms, 1728, 0, 2.0, false, "HDMI-1", "ACR", "DS1_156", "0x322ef05e");
	dbus_message_iter_close_container(&top, &lms);

	dbus_message_iter_open_container(&top, DBUS_TYPE_ARRAY, "{sv}", &props);
	{
		DBusMessageIter e, v;
		const char *k = "layout-mode";
		dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, nullptr, &e);
		dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &k);
		dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "u", &v);
		dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &layout_mode);
		dbus_message_iter_close_container(&e, &v);
		dbus_message_iter_close_container(&props, &e);
	}
	dbus_message_iter_close_container(&top, &props);
	return msg;
}

} // namespace

TEST_CASE("mutter fallback: parses a GetCurrentState reply")
{
	DBusMessage *msg = ds1_box_reply(1);
	REQUIRE(msg != nullptr);
	os_display_mutter_state st = {};
	REQUIRE(os_display_mutter_parse_reply(msg, &st));
	dbus_message_unref(msg);

	CHECK(st.layout == OS_DISPLAY_MUTTER_LAYOUT_LOGICAL);
	REQUIRE(st.count == 2);
	CHECK(std::string(st.monitors[0].connector) == "eDP-1");
	CHECK(st.monitors[0].mode_w == 2880);
	CHECK(st.monitors[0].mode_h == 1800);
	CHECK(st.monitors[0].pref_w == 2880);
	CHECK(st.monitors[0].refresh_mhz == 60000);
	CHECK(st.monitors[0].placed);
	CHECK(st.monitors[0].primary);
	CHECK(st.monitors[0].scale == Catch::Approx(LAPTOP_SCALE));

	CHECK(std::string(st.monitors[1].connector) == "HDMI-1");
	CHECK(st.monitors[1].mode_w == 3840);
	CHECK(st.monitors[1].mode_h == 2160);
	CHECK(st.monitors[1].placed);
	CHECK_FALSE(st.monitors[1].primary);
	CHECK(st.monitors[1].logical_x == 1728);
	CHECK(st.monitors[1].logical_y == 0);
	CHECK(st.monitors[1].scale == Catch::Approx(2.0));

	// Parsed straight through to the X11 placement space.
	os_display_desktop_info mons[2];
	REQUIRE(os_display_mutter_to_desktop(&st, mons, 2) == 2);
	CHECK(mons[1].left == 3456);
	CHECK(mons[1].width == 3840);

	// The PHYSICAL layout property is read too.
	DBusMessage *phys = ds1_box_reply(2);
	REQUIRE(os_display_mutter_parse_reply(phys, &st));
	dbus_message_unref(phys);
	CHECK(st.layout == OS_DISPLAY_MUTTER_LAYOUT_PHYSICAL);
}

TEST_CASE("mutter fallback: a reply of the wrong shape is refused")
{
	DBusMessage *msg = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
	DBusMessageIter top;
	dbus_message_iter_init_append(msg, &top);
	const uint32_t serial = 1;
	const char *s = "not a monitor list";
	dbus_message_iter_append_basic(&top, DBUS_TYPE_UINT32, &serial);
	dbus_message_iter_append_basic(&top, DBUS_TYPE_STRING, &s);
	os_display_mutter_state st = {};
	CHECK_FALSE(os_display_mutter_parse_reply(msg, &st));
	CHECK(st.count == 0);
	dbus_message_unref(msg);
}
#endif
