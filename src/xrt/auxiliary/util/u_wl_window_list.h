// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The desktop shell's window list, read for several windows of one
 *         app: which entry is which window, and what part of it can be seen
 *         (docs/specs/runtime/wayland-window-geometry.md §4.4, extension
 *         version 21; ADR-067 R8).
 * @ingroup aux_util
 *
 * A native Wayland client cannot name its window to another process, so a
 * present-owner with several windows puts a number of its own on each one (the
 * token surface) and gives the same number to the service as the integer value
 * of XrWeaveWindowCreateInfoDXR::windowHandle. The GNOME Shell extension
 * window-geometry@displayxr.org publishes that `token` per window, with the
 * global stacking index `z` and the rects of the window that are under no other
 * window, `visible`, windows of the same process included.
 *
 * Two parts:
 *  - the parser and the lookup, pure and host-tested
 *    (tests_aux_wl_window_list): u_wl_window_list_parse / _find;
 *  - the source: one private session-bus connection on one thread for the whole
 *    service, started by its first user (u_wl_window_list_source_*). Built only
 *    with D-Bus; without it the source never has a list.
 *
 * What a reader does when the list cannot answer (no extension, one older than
 * version 21, an entry without `visible`, no entry or several with the token):
 * the window counts as wholly visible. That is what happened before version 21,
 * and it errs on the side of a 3D area staying 3D.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Visible rects kept per window; the extension itself stops at 64.
#define U_WL_WINDOW_LIST_MAX_VISIBLE 64
//! Windows kept per snapshot (a desktop with more loses the topmost ones' data
//! last: entries are kept in the snapshot's own order, bottom to top).
#define U_WL_WINDOW_LIST_MAX_WINDOWS 128

//! A rect in DEVICE pixels relative to the top-left of the window's monitor.
struct u_wl_window_rect
{
	int32_t x, y;
	int32_t w, h;
};

//! One window of the snapshot.
struct u_wl_window_entry
{
	int32_t pid;
	uint32_t token; //!< 1..65535 as the app set it; 0 = the window carries none
	int32_t z;      //!< global stacking index, larger is above; -1 = not published
	//! The window's monitor in device pixels (0 = the entry names no monitor,
	//! or its scale is not usable: the rects below are then not convertible).
	uint32_t monitor_w, monitor_h;
	//! `visible` was published AND could be converted. false = not known.
	bool visible_known;
	uint32_t visible_count;
	struct u_wl_window_rect visible[U_WL_WINDOW_LIST_MAX_VISIBLE];
};

//! One parsed snapshot.
struct u_wl_window_list
{
	uint32_t count;
	struct u_wl_window_entry windows[U_WL_WINDOW_LIST_MAX_WINDOWS];
};

/*!
 * Parse a GetWindows / WindowsChanged payload.
 *
 * `visible` rects arrive in stage coordinates; they are converted to device
 * pixels relative to the entry's monitor with the factor every other consumer
 * uses (u_wl_stage_to_device_scale: `monitor.device_scale`, else the layout
 * mode, else `monitor.scale`), rounded OUTWARDS, so a pixel that can be seen is
 * never lost to rounding.
 *
 * @return false when the payload is not one this reader understands (not JSON,
 *         a schema newer than 1, no `windows` array); @p out is then empty.
 */
bool
u_wl_window_list_parse(const char *json, struct u_wl_window_list *out);

//! How a lookup ended.
enum u_wl_window_match
{
	U_WL_WINDOW_MATCH_NONE = 0,  //!< no entry of these processes carries the token
	U_WL_WINDOW_MATCH_ONE,       //!< exactly one: @p out_entry is it
	U_WL_WINDOW_MATCH_AMBIGUOUS, //!< several carry it: none is taken
};

/*!
 * Find the window of one of @p pids that carries @p token. A token is matched
 * only among the caller's own processes (another app could map a token surface
 * too), and a token two of its windows carry names neither.
 *
 * @param pids       the processes the app's windows may belong to (entries
 *                   <= 0 are skipped)
 * @param token      0 never matches
 */
enum u_wl_window_match
u_wl_window_list_find(const struct u_wl_window_list *list,
                      const int32_t *pids,
                      uint32_t pid_count,
                      uint64_t token,
                      const struct u_wl_window_entry **out_entry);

/*!
 * Is a window MISSING from the list: a list is there (@p have_list), no entry
 * of the caller's processes carries its token now, and one did before
 * (@p was_listed)? A missing window is hidden, not gone: an extension reload,
 * a screen lock and an unmap take an entry away and bring it back. A window
 * the shell never listed (an older publisher, a token not read yet) is not
 * missing, and neither is one two entries claim.
 */
static inline bool
u_wl_window_missing(bool have_list, enum u_wl_window_match match, bool was_listed)
{
	return have_list && was_listed && match == U_WL_WINDOW_MATCH_NONE;
}

/*
 *
 * The source (one per process).
 *
 */

/*!
 * Take a reference on the process's window-list source; the first one starts
 * its thread. Safe from any thread. A no-op without D-Bus, outside GNOME or
 * without a session bus: lookups then answer "not known".
 */
void
u_wl_window_list_source_acquire(void);

//! Drop a reference; the last one stops the thread.
void
u_wl_window_list_source_release(void);

/*!
 * Look a window up in the newest snapshot (a copy is made under the source's
 * lock; nothing blocks on the bus).
 *
 * @param[out] out_entry       the entry, valid for U_WL_WINDOW_MATCH_ONE
 * @param[out] out_generation  bumped for every snapshot taken; 0 = there is no
 *                             snapshot (no publisher)
 */
enum u_wl_window_match
u_wl_window_list_source_find(const int32_t *pids,
                             uint32_t pid_count,
                             uint64_t token,
                             struct u_wl_window_entry *out_entry,
                             uint64_t *out_generation);

#ifdef __cplusplus
}
#endif
