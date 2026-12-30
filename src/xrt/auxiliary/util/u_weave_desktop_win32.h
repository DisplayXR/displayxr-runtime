// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The Windows desktop behind @ref u_weave_desktop: one thread that
 *         watches the top-level windows and keeps the per-screen masks and the
 *         per-window verdicts of every woven window up to date (ADR-067 R4).
 * @ingroup aux_util
 *
 * One tracker serves every woven window of every session. Its thread reads the
 * window stack when the desktop says something changed (WinEvent hooks, which
 * are installed only while a window is registered) and on a slow safety poll,
 * never per frame. A submit reads a verdict, or hands in what it declared, under
 * a short lock; neither looks at the desktop.
 *
 * What does not cover a window (it stays 3D under it): a window that is not
 * shown, minimised or cloaked; a click-through window; a layered window that is
 * not known to be opaque (a colour key, an alpha below 255, or per-pixel alpha,
 * which cannot be asked for); the shell's and the capture overlays' surfaces;
 * an auto-hide taskbar; and the windows the woven window owns itself. A layered
 * window with alpha 255 and no colour key covers like any other.
 *
 * Locking: the tracker's lock is a leaf. @ref u_wdw_change_fn is called on the
 * tracker's thread with the lock NOT held, so it may take the caller's locks.
 */

#pragma once

#include "util/u_weave_desktop.h"

#ifdef __cplusplus
extern "C" {
#endif

struct u_weave_desktop_win32;

//! A mask, a mask's writer or a verdict changed. Tracker thread, nothing held.
typedef void (*u_wdw_change_fn)(void *userdata);

//! One screen's mask, as @ref u_wdw_screen_read hands it out.
struct u_wdw_screen_info
{
	struct u_wv_rect rect; //!< the screen, desktop px
	uint32_t mask_w, mask_h;
	uint32_t div;     //!< pixels per cell
	uint64_t seq;     //!< content generation; never 0 once a mask exists
	bool any;         //!< false = every cell is 2D
	uint64_t carrier; //!< the owner that is handed this mask; 0 = none
};

/*!
 * @param max_cells see @ref u_wd_create.
 * @return NULL when the tracker cannot be made (no memory, no thread).
 */
struct u_weave_desktop_win32 *
u_wdw_create(uint32_t max_cells, u_wdw_change_fn on_change, void *userdata);

//! Stops the thread. No callback runs after this returns.
void
u_wdw_destroy(struct u_weave_desktop_win32 **wdw_ptr);

//! @ref u_wd_set_screens. @return true when the list changed (judged again at once).
bool
u_wdw_set_screens(struct u_weave_desktop_win32 *wdw, const struct u_wd_screen_in *screens, uint32_t count);

//! A new woven window; @p hwnd its window handle. @p owner: never 0, smaller = older.
bool
u_wdw_window_add(struct u_weave_desktop_win32 *wdw, uint64_t owner, void *hwnd);

//! The window object is gone. Its areas are out of every mask when this returns.
void
u_wdw_window_remove(struct u_weave_desktop_win32 *wdw, uint64_t owner);

/*!
 * What the window declares now (@ref u_wd_window_declare).
 *
 * @param now true: the masks are brought up to date before this returns, from
 *            the stack as it was last read (for the rare edges: a window that
 *            stops being woven, a display processor that goes away). false:
 *            the tracker's thread does it and reports through the callback.
 * @return true when something changed.
 */
bool
u_wdw_window_declare(struct u_weave_desktop_win32 *wdw, uint64_t owner, const struct u_wd_declared *decl, bool now);

//! The window's client area is here now (desktop px), read by the caller. Wakes the thread when it moved.
void
u_wdw_window_at(struct u_weave_desktop_win32 *wdw, uint64_t owner, int32_t x, int32_t y, uint32_t w, uint32_t h);

enum u_wd_verdict
u_wdw_window_verdict(struct u_weave_desktop_win32 *wdw, uint64_t owner);

//! @ref u_wd_window_contributes.
bool
u_wdw_window_contributes(struct u_weave_desktop_win32 *wdw, uint64_t owner, uint64_t screen_id);

/*!
 * Read screen @p screen_id. @p buf (may be NULL) receives the mask, one byte
 * per cell, 255 = 3D, when it holds @p cap >= mask_w * mask_h bytes and
 * @p have_seq is not the mask's current generation.
 *
 * @return false when the screen is not known.
 */
bool
u_wdw_screen_read(struct u_weave_desktop_win32 *wdw,
                  uint64_t screen_id,
                  uint64_t have_seq,
                  uint8_t *buf,
                  size_t cap,
                  struct u_wdw_screen_info *out);

/*!
 * Call the change callback once more, no earlier than @p at_ns (monotonic),
 * whether anything changed or not. For a caller that put something off (a
 * rate-limited log line) and must come back to it. One time is kept: the
 * earliest asked for. Any thread.
 */
void
u_wdw_call_back_at(struct u_weave_desktop_win32 *wdw, uint64_t at_ns);

#ifdef __cplusplus
}
#endif
