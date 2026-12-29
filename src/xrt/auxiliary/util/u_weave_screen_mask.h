// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The screen's 3D-area mask for several woven windows (ADR-067 §6.3,
 *         ADR-027 Decision 6): pure logic, no graphics API and no OS call.
 * @ingroup aux_util
 *
 * Every woven window of every present-owner on one screen declares its true 3D
 * areas and 2D areas. The runtime unites what can be seen of them into ONE mask
 * per screen and hands that mask to the display processor, which alone decides
 * what the panel does with it. Nothing here reduces the mask to a yes / no, and
 * nothing here knows what a lens can do.
 *
 *     mask = union over windows of ( visible(window) AND (3D areas - 2D areas) )
 *
 * All rects are in the screen's device pixels, relative to the screen's
 * top-left. The mask is a row-major R8 image of the screen divided by @c div
 * (1 = one byte per pixel); a cell is 255 when any part of it is a visible 3D
 * area, 0 otherwise (the conformant reading of a wish mask: any non-zero pixel
 * over a hardware cell makes that cell 3D, so rounding outwards never loses a
 * 3D area). With @c div 1 the mask is exact.
 *
 * Three parts:
 *  - the raster of one window and of a set (u_wsm_raster_*),
 *  - one screen's table of windows with its content generation and its ONE
 *    writer, the carrier (struct u_wsm_screen),
 *  - the rule that a session weaves its implicit window or window objects,
 *    never both (u_weave_session_kind_*).
 *
 * Tested by tests_aux_weave_screen_mask.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "xrt/xrt_display_metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

//! A window's 3D areas per submit (XR_WEAVE_SUBMIT_MAX_RECTS_DXR).
#define U_WSM_MAX_AREAS 32
//! Its 2D areas: the submit's flat rects (16) and the sticky latch (8).
#define U_WSM_MAX_FLAT 24
//! The visible rects the desktop shell reports per window (more = not known).
#define U_WSM_MAX_VISIBLE 64
//! Windows on one screen, over all present-owners.
#define U_WSM_MAX_ENTRIES 64

//! A rect in screen device pixels (x right, y down). Empty when w or h <= 0.
struct u_wsm_rect
{
	int32_t x, y;
	int32_t w, h;
};

/*!
 * What one window contributes: its declared areas, and what can be seen of it.
 */
struct u_wsm_window
{
	uint32_t area_count;
	struct u_wsm_rect areas[U_WSM_MAX_AREAS];
	uint32_t flat_count;
	struct u_wsm_rect flat[U_WSM_MAX_FLAT];
	/*!
	 * false = nobody can say what is covered (no desktop-shell source, an old
	 * one, a window it does not list): the window counts as wholly visible, so
	 * its areas are clipped by the screen only. true = @ref visible holds the
	 * parts that can be seen; none = nothing of it can.
	 */
	bool visible_known;
	uint32_t visible_count;
	struct u_wsm_rect visible[U_WSM_MAX_VISIBLE];
};

/*!
 * Mask size for a screen: the screen divided by @p div, rounded up.
 * @return false for an empty screen or a zero @p div.
 */
bool
u_wsm_mask_dims(uint32_t screen_w, uint32_t screen_h, uint32_t div, uint32_t *out_w, uint32_t *out_h);

/*!
 * Raster one window's contribution into @p out (mask_w x mask_h bytes, 255 /
 * 0), overwriting it. @p scratch is another mask_w x mask_h bytes.
 *
 * Rounding: a 3D area and a visible rect fill every cell they touch; a 2D area
 * clears only the cells it covers completely. So a cell that is partly 3D stays
 * 3D, and with @p div 1 nothing is rounded.
 *
 * @return true when at least one cell is set.
 */
bool
u_wsm_raster_window(
    const struct u_wsm_window *win, uint32_t screen_w, uint32_t screen_h, uint32_t div, uint8_t *out, uint8_t *scratch);

/*!
 * Raster the union of @p count windows into @p mask. @p tmp_a and @p tmp_b are
 * two more mask-sized buffers. @p out_contributes (may be NULL, else @p count
 * entries) says per window whether it set any cell.
 *
 * @return true when the mask is not all zero.
 */
bool
u_wsm_raster(const struct u_wsm_window *const *wins,
             uint32_t count,
             uint32_t screen_w,
             uint32_t screen_h,
             uint32_t div,
             uint8_t *mask,
             uint8_t *tmp_a,
             uint8_t *tmp_b,
             bool *out_contributes);

//! FNV-1a 64 of @p bytes: the mask's content hash (what a test compares).
uint64_t
u_wsm_hash(const uint8_t *bytes, size_t count);

//! Same declared areas and same visibility? (What "nothing changed" means.)
bool
u_wsm_window_equal(const struct u_wsm_window *a, const struct u_wsm_window *b);

/*
 *
 * One screen.
 *
 */

//! One window on the screen.
struct u_wsm_entry
{
	bool used;
	uint64_t owner;   //!< who (never 0): the window's creation order in the service
	bool can_carry;   //!< its display processor takes a mask
	bool contributes; //!< it set a cell of the current mask
	int64_t touch_ns; //!< when it last reported
	struct u_wsm_window win;
};

/*!
 * One screen's windows and their mask. Not thread-safe: the caller locks.
 *
 * @c seq is the mask's CONTENT generation: it changes exactly when the bytes
 * change (and when the screen's size does), never because a window reported the
 * same areas again.
 *
 * The carrier is the one window whose display processor is given the mask; the
 * others get no lens call at all. It is the oldest window (smallest @c owner)
 * that can carry and is still reporting; it keeps the role until it stops.
 */
struct u_wsm_screen
{
	uint32_t screen_w, screen_h, div;
	uint32_t mask_w, mask_h;
	uint8_t *mask;  //!< mask_w x mask_h, the union
	uint8_t *tmp_a; //!< scratch
	uint8_t *tmp_b; //!< scratch
	uint64_t seq;
	uint64_t hash;
	bool any;         //!< the mask has a set cell
	uint64_t carrier; //!< an entry's owner, 0 = none
	struct u_wsm_entry entries[U_WSM_MAX_ENTRIES];
};

/*!
 * Make @p s the table of a @p screen_w x @p screen_h screen. Called again with
 * another size it keeps its windows and re-rasters (the generation moves).
 * @return false when the buffers could not be allocated; the table is then
 *         empty and every other call on it is a no-op.
 */
bool
u_wsm_screen_set_size(struct u_wsm_screen *s, uint32_t screen_w, uint32_t screen_h, uint32_t div);

//! Free the buffers and forget every window.
void
u_wsm_screen_fini(struct u_wsm_screen *s);

/*!
 * Window @p owner reports its areas (a new window is added). The mask is
 * rastered again only when something changed.
 *
 * @return false when the table is full or has no size (the window then is not
 *         in the mask).
 */
bool
u_wsm_screen_set(
    struct u_wsm_screen *s, uint64_t owner, const struct u_wsm_window *win, bool can_carry, int64_t now_ns);

//! Window @p owner is gone: its areas leave the mask now.
void
u_wsm_screen_remove(struct u_wsm_screen *s, uint64_t owner);

/*!
 * Who carries the mask now. The current carrier stays while it can carry and
 * reported within @p stale_ns; else the oldest window that does. 0 = none (no
 * window on the screen has a display processor that takes a mask).
 */
uint64_t
u_wsm_screen_elect(struct u_wsm_screen *s, int64_t now_ns, int64_t stale_ns);

//! Does window @p owner have a cell in the current mask?
bool
u_wsm_screen_contributes(const struct u_wsm_screen *s, uint64_t owner);

/*
 *
 * Implicit window or window objects (XR_DXR_weave v27).
 *
 */

//! What a session weaves. The first call that succeeds decides, for its life.
enum u_weave_session_kind
{
	U_WEAVE_SESSION_KIND_NONE = 0, //!< nothing yet
	U_WEAVE_SESSION_KIND_IMPLICIT, //!< its one implicit window (every call before v27)
	U_WEAVE_SESSION_KIND_OBJECTS,  //!< window objects
};

/*!
 * May a session of kind @p now make a call of kind @p call (IMPLICIT: a bind,
 * a geometry or a submit that names no window; OBJECTS: a create)?
 */
static inline bool
u_weave_session_kind_allows(enum u_weave_session_kind now, enum u_weave_session_kind call)
{
	return call != U_WEAVE_SESSION_KIND_NONE && (now == U_WEAVE_SESSION_KIND_NONE || now == call);
}

/*!
 * Which window does a call that names none act on, in a session of kind
 * @p now? @p have_current: a window object is selected.
 *
 * @return true = go on (the implicit window, or the selected object); false =
 *         refuse: the session weaves window objects and none is selected, so
 *         the call could only mean the implicit window it must not have.
 */
static inline bool
u_weave_session_unnamed_call_allowed(enum u_weave_session_kind now, bool have_current)
{
	return now != U_WEAVE_SESSION_KIND_OBJECTS || have_current;
}

/*
 *
 * A window object's submit: woven, or which flat state (desktop-Linux engine).
 *
 */

/*!
 * Is the display held in 2D by the runtime's own policy (ADR-067 R3,
 * XR_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D_DXR)? Each input is one way the choice
 * arrives; never the display processor's read-back of the panel.
 *
 * @param user_key_2d     the user's 2D/3D key last switched the display to 2D.
 * @param controller_wish a workspace controller's hardware request: 1 = 3D,
 *                        0 = 2D, -1 = none (no controller, or it asked nothing).
 *
 * A display that is merely in 2D (nobody declared a 3D area yet, or a display
 * processor keeps its lens off for a reason of its own) is NOT held.
 */
static inline bool
u_weave_display_held_2d(bool user_key_2d, int controller_wish)
{
	return user_key_2d || controller_wish == 0;
}

/*!
 * Before a window object's submit: XRT_WEAVE_WINDOW_STATE_NONE = go on and
 * weave; else the flat state to report (the window's areas then leave the
 * screen's mask, except for NOT_READY, which was never in it). The more lasting
 * reason wins: on no screen, hidden, display held in 2D, not ready.
 */
static inline enum xrt_weave_window_state_kind
u_weave_window_gate(bool no_screen, bool hidden, bool display_2d, bool not_ready)
{
	if (no_screen) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN;
	}
	if (hidden) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN;
	}
	if (display_2d) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D;
	}
	if (not_ready) {
		return XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY;
	}
	return XRT_WEAVE_WINDOW_STATE_NONE;
}

#ifdef __cplusplus
}
#endif
