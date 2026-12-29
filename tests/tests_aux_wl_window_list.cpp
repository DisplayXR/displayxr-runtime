// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Pin the reader of the desktop shell's window list for several
 *         windows of one app (u_wl_window_list.h; wayland-window-geometry.md
 *         §4.4, extension version 21): token matching and the visible rects.
 */

#include "catch_amalgamated.hpp"

#include "util/u_wl_window_list.h"

#include <memory>

namespace {

// Two windows of process 4242 (tokens 7 and 8) and one of another process that
// also carries token 7, on a 2x monitor at stage (1920,0) under Mutter's
// logical layout (stage px x device_scale = device px).
const char *kSnapshot = R"({
  "version": 1, "extension_version": 21, "layout_mode": "logical",
  "windows": [
    {"pid": 4242, "token": 7, "tag": 3, "z": 4,
     "frame": [2020, 100, 800, 600], "buffer": [2020, 100, 800, 600],
     "monitor": {"x": 1920, "y": 0, "w": 1920, "h": 1080, "scale": 2, "device_scale": 2},
     "visible": [[2020, 100, 400, 600], [2420, 400, 400, 300]]},
    {"pid": 4242, "token": 8, "z": 6,
     "frame": [2420, 100, 400, 300], "buffer": [2420, 100, 400, 300],
     "monitor": {"x": 1920, "y": 0, "w": 1920, "h": 1080, "scale": 2, "device_scale": 2},
     "visible": []},
    {"pid": 99, "token": 7, "z": 5,
     "frame": [0, 0, 100, 100], "buffer": [0, 0, 100, 100],
     "monitor": {"x": 0, "y": 0, "w": 1920, "h": 1080, "scale": 1, "device_scale": 1},
     "visible": [[0, 0, 100, 100]]},
    {"pid": 4242, "z": 1,
     "frame": [1920, 0, 10, 10], "buffer": [1920, 0, 10, 10],
     "monitor": {"x": 1920, "y": 0, "w": 1920, "h": 1080, "scale": 2, "device_scale": 2}}
  ]})";

} // namespace

TEST_CASE("window list: entries carry token, z and visible rects in monitor device px")
{
	auto list = std::make_unique<struct u_wl_window_list>();
	REQUIRE(u_wl_window_list_parse(kSnapshot, list.get()));
	REQUIRE(list->count == 4);

	const struct u_wl_window_entry &a = list->windows[0];
	REQUIRE(a.pid == 4242);
	REQUIRE(a.token == 7);
	REQUIRE(a.z == 4);
	REQUIRE(a.monitor_w == 3840);
	REQUIRE(a.monitor_h == 2160);
	REQUIRE(a.visible_known);
	REQUIRE(a.visible_count == 2);
	// (2020 - 1920) * 2 = 200, 100 * 2 = 200, 400 * 2 = 800, 600 * 2 = 1200.
	REQUIRE(a.visible[0].x == 200);
	REQUIRE(a.visible[0].y == 200);
	REQUIRE(a.visible[0].w == 800);
	REQUIRE(a.visible[0].h == 1200);
	REQUIRE(a.visible[1].x == 1000);
	REQUIRE(a.visible[1].y == 800);

	// `visible: []` is KNOWN and empty: nothing of the window can be seen.
	const struct u_wl_window_entry &b = list->windows[1];
	REQUIRE(b.token == 8);
	REQUIRE(b.visible_known);
	REQUIRE(b.visible_count == 0);

	// No `visible` and no `token` (a window without a token surface).
	const struct u_wl_window_entry &d = list->windows[3];
	REQUIRE(d.token == 0);
	REQUIRE_FALSE(d.visible_known);
}

TEST_CASE("window list: a window is found by its process and its token")
{
	auto list = std::make_unique<struct u_wl_window_list>();
	REQUIRE(u_wl_window_list_parse(kSnapshot, list.get()));
	const struct u_wl_window_entry *e = nullptr;

	// The app's windows may belong to another of its processes than the one
	// that weaves: any of the candidates matches.
	const int32_t pids[3] = {5000, 4242, 0};
	REQUIRE(u_wl_window_list_find(list.get(), pids, 3, 7, &e) == U_WL_WINDOW_MATCH_ONE);
	REQUIRE(e == &list->windows[0]);
	REQUIRE(u_wl_window_list_find(list.get(), pids, 3, 8, &e) == U_WL_WINDOW_MATCH_ONE);
	REQUIRE(e == &list->windows[1]);

	// Another process's window with the same token is never ours.
	const int32_t other[1] = {99};
	REQUIRE(u_wl_window_list_find(list.get(), other, 1, 7, &e) == U_WL_WINDOW_MATCH_ONE);
	REQUIRE(e == &list->windows[2]);
	REQUIRE(u_wl_window_list_find(list.get(), other, 1, 8, &e) == U_WL_WINDOW_MATCH_NONE);
	REQUIRE(e == nullptr);

	// No token, a token out of range (an X11 XID), no such token, no process.
	REQUIRE(u_wl_window_list_find(list.get(), pids, 3, 0, &e) == U_WL_WINDOW_MATCH_NONE);
	REQUIRE(u_wl_window_list_find(list.get(), pids, 3, 0x2a00007, &e) == U_WL_WINDOW_MATCH_NONE);
	REQUIRE(u_wl_window_list_find(list.get(), pids, 3, 9, &e) == U_WL_WINDOW_MATCH_NONE);
	REQUIRE(u_wl_window_list_find(list.get(), pids, 0, 7, &e) == U_WL_WINDOW_MATCH_NONE);
	const int32_t zero[1] = {0};
	REQUIRE(u_wl_window_list_find(list.get(), zero, 1, 7, &e) == U_WL_WINDOW_MATCH_NONE);

	// Both processes are candidates: token 7 now names two windows, so neither.
	const int32_t both[2] = {4242, 99};
	REQUIRE(u_wl_window_list_find(list.get(), both, 2, 7, &e) == U_WL_WINDOW_MATCH_AMBIGUOUS);
	REQUIRE(e == nullptr);
}

TEST_CASE("window list: rects are rounded outwards at a fractional scale")
{
	// 150 % under the logical layout: stage px x 1.5.
	const char *json = R"({"version": 1, "layout_mode": "logical", "windows": [
	  {"pid": 1, "token": 1, "z": 0,
	   "monitor": {"x": 0, "y": 0, "w": 1280, "h": 720, "scale": 1.5, "device_scale": 1.5},
	   "visible": [[1, 1, 1, 1], [0, 0, 0, 5]]}]})";
	auto list = std::make_unique<struct u_wl_window_list>();
	REQUIRE(u_wl_window_list_parse(json, list.get()));
	REQUIRE(list->count == 1);
	const struct u_wl_window_entry &e = list->windows[0];
	REQUIRE(e.monitor_w == 1920);
	REQUIRE(e.monitor_h == 1080);
	REQUIRE(e.visible_known);
	// The empty rect says nothing and is dropped; 1.5..3.0 -> 1..3.
	REQUIRE(e.visible_count == 1);
	REQUIRE(e.visible[0].x == 1);
	REQUIRE(e.visible[0].y == 1);
	REQUIRE(e.visible[0].w == 2);
	REQUIRE(e.visible[0].h == 2);
}

TEST_CASE("window list: what cannot be read is not known, never guessed")
{
	auto list = std::make_unique<struct u_wl_window_list>();

	// A publisher before version 21: no token, no z, no visible.
	const char *old_json = R"({"version": 1, "windows": [
	  {"pid": 7, "frame": [0, 0, 10, 10], "buffer": [0, 0, 10, 10],
	   "monitor": {"x": 0, "y": 0, "w": 1920, "h": 1080, "scale": 1}}]})";
	REQUIRE(u_wl_window_list_parse(old_json, list.get()));
	REQUIRE(list->count == 1);
	REQUIRE(list->windows[0].token == 0);
	REQUIRE(list->windows[0].z == -1);
	REQUIRE_FALSE(list->windows[0].visible_known);
	const int32_t pid[1] = {7};
	const struct u_wl_window_entry *e = nullptr;
	REQUIRE(u_wl_window_list_find(list.get(), pid, 1, 1, &e) == U_WL_WINDOW_MATCH_NONE);

	// `visible` without a monitor cannot be converted; a malformed rect spoils
	// the list; a token out of range is no token.
	const char *bad = R"({"version": 1, "windows": [
	  {"pid": 1, "token": 3, "visible": [[0, 0, 5, 5]]},
	  {"pid": 2, "token": 70000,
	   "monitor": {"x": 0, "y": 0, "w": 100, "h": 100, "scale": 1, "device_scale": 1},
	   "visible": [[0, 0, 5, 5], [1, 2, 3]]},
	  {"token": 4}]})";
	REQUIRE(u_wl_window_list_parse(bad, list.get()));
	REQUIRE(list->count == 2); // the entry without a pid is skipped
	REQUIRE(list->windows[0].token == 3);
	REQUIRE_FALSE(list->windows[0].visible_known);
	REQUIRE(list->windows[1].token == 0);
	REQUIRE_FALSE(list->windows[1].visible_known);

	// Not a payload this reader understands.
	REQUIRE_FALSE(u_wl_window_list_parse("not json", list.get()));
	REQUIRE(list->count == 0);
	REQUIRE_FALSE(u_wl_window_list_parse(R"({"version": 2, "windows": []})", list.get()));
	REQUIRE_FALSE(u_wl_window_list_parse(R"({"version": 1})", list.get()));
	REQUIRE_FALSE(u_wl_window_list_parse(nullptr, list.get()));
}

TEST_CASE("window list: a window is gone only when it was listed and is not any more")
{
	// Closed: there is a list, it had the window, it has it no more.
	REQUIRE(u_wl_window_gone(true, U_WL_WINDOW_MATCH_NONE, true));
	// Never listed (an older publisher, a token not read yet): not gone.
	REQUIRE_FALSE(u_wl_window_gone(true, U_WL_WINDOW_MATCH_NONE, false));
	// No list at all (no publisher, X11): nothing is ever gone.
	REQUIRE_FALSE(u_wl_window_gone(false, U_WL_WINDOW_MATCH_NONE, true));
	// Listed, or two entries claim the token: not gone.
	REQUIRE_FALSE(u_wl_window_gone(true, U_WL_WINDOW_MATCH_ONE, true));
	REQUIRE_FALSE(u_wl_window_gone(true, U_WL_WINDOW_MATCH_AMBIGUOUS, true));
}
