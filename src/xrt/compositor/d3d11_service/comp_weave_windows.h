// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067): the rules for several weave windows on one
 *         session, without any graphics or window-system code.
 * @ingroup comp_d3d11_service
 *
 * Four things, each used by comp_d3d11_service.cpp and host-tested in
 * `tests/tests_comp_weave_windows.cpp`:
 *
 *  - @ref comp_weave_window_table: which of a client's window slots are live,
 *    which one its calls act on now (the CURRENT window), and which one carries
 *    the session's lens calls (the LEAD window, the oldest live one);
 *  - @ref comp_weave_window_decide: what a submit for a window does. Woven, or
 *    flat and why, and whether its display processor has to be brought up;
 *  - @ref comp_weave_window_geometry_note: the generation a caller sees change
 *    when its window moved, resized or changed screen;
 *  - @ref comp_weave_windows_union: the session's 3D and 2D areas as one list
 *    for one mask. The lens has ONE writer per session; no window makes a lens
 *    call of its own.
 *
 * Slot 0 is the implicit window: the one window of a session that never created
 * a window object. Such a session never leaves slot 0, so nothing here changes
 * what it does.
 */

#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_results.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The implicit window's slot.
#define COMP_WEAVE_WINDOW_IMPLICIT 0
//! Slots per client: the implicit window and XRT_WEAVE_MAX_WINDOWS objects.
#define COMP_WEAVE_WINDOW_SLOTS (1 + XRT_WEAVE_MAX_WINDOWS)

/*
 *
 * The table.
 *
 */

/*!
 * A client's window slots. Written on the client's own IPC thread; a change of
 * @ref id or @ref lead is made under the engine's render lock, because the
 * render thread and other clients read those under it.
 */
struct comp_weave_window_table
{
	uint32_t id[COMP_WEAVE_WINDOW_SLOTS];   //!< window id per slot; 0 = free. Slot 0 is always 0.
	uint64_t born[COMP_WEAVE_WINDOW_SLOTS]; //!< creation order of the live slots
	uint32_t last_id;                       //!< the last id given out; ids are never reused
	uint64_t last_born;
	uint32_t live;    //!< live window objects
	uint32_t current; //!< slot the client's per-window calls act on
	uint32_t lead;    //!< slot that carries the session's lens calls
};

static inline void
comp_weave_window_table_init(struct comp_weave_window_table *t)
{
	memset(t, 0, sizeof(*t));
}

//! Does this client use window objects (now)? False = its implicit window.
static inline bool
comp_weave_window_table_uses_objects(const struct comp_weave_window_table *t)
{
	return t->live > 0;
}

//! Did this client use window objects and has none left (every window closed)?
static inline bool
comp_weave_window_table_all_closed(const struct comp_weave_window_table *t)
{
	return t->live == 0 && t->last_id != 0;
}

//! The slot of window @p id, or COMP_WEAVE_WINDOW_IMPLICIT (0) when there is none.
static inline uint32_t
comp_weave_window_table_find(const struct comp_weave_window_table *t, uint32_t id)
{
	if (id == 0) {
		return COMP_WEAVE_WINDOW_IMPLICIT;
	}
	for (uint32_t i = 1; i < COMP_WEAVE_WINDOW_SLOTS; i++) {
		if (t->id[i] == id) {
			return i;
		}
	}
	return COMP_WEAVE_WINDOW_IMPLICIT;
}

//! The oldest live window object carries the lens; without objects, the implicit window.
static inline void
comp_weave_window_table_pick_lead(struct comp_weave_window_table *t)
{
	uint32_t lead = COMP_WEAVE_WINDOW_IMPLICIT;
	for (uint32_t i = 1; i < COMP_WEAVE_WINDOW_SLOTS; i++) {
		if (t->id[i] != 0 && (lead == COMP_WEAVE_WINDOW_IMPLICIT || t->born[i] < t->born[lead])) {
			lead = i;
		}
	}
	t->lead = lead;
}

/*!
 * Take a free slot for a new window.
 *
 * @return XRT_SUCCESS with the slot and a non-zero id that this table never
 *         gives out again; XRT_ERROR_WEAVE_WINDOW_LIMIT at
 *         XRT_WEAVE_MAX_WINDOWS live windows, or when the ids are used up.
 */
static inline xrt_result_t
comp_weave_window_table_create(struct comp_weave_window_table *t, uint32_t *out_slot, uint32_t *out_id)
{
	*out_slot = COMP_WEAVE_WINDOW_IMPLICIT;
	*out_id = 0;
	if (t->live >= XRT_WEAVE_MAX_WINDOWS || t->last_id == UINT32_MAX) {
		return XRT_ERROR_WEAVE_WINDOW_LIMIT;
	}
	for (uint32_t i = 1; i < COMP_WEAVE_WINDOW_SLOTS; i++) {
		if (t->id[i] != 0) {
			continue;
		}
		t->id[i] = ++t->last_id;
		t->born[i] = ++t->last_born;
		t->live++;
		comp_weave_window_table_pick_lead(t);
		*out_slot = i;
		*out_id = t->id[i];
		return XRT_SUCCESS;
	}
	return XRT_ERROR_WEAVE_WINDOW_LIMIT;
}

//! Make window @p id the current one. False = no such window; nothing changes.
static inline bool
comp_weave_window_table_select(struct comp_weave_window_table *t, uint32_t id)
{
	uint32_t slot = comp_weave_window_table_find(t, id);
	if (slot == COMP_WEAVE_WINDOW_IMPLICIT) {
		return false;
	}
	t->current = slot;
	return true;
}

/*!
 * Free window @p id's slot. The client's current window falls back to the
 * implicit slot when it was this one, and the lead moves to the oldest window
 * left.
 *
 * @return the freed slot, or COMP_WEAVE_WINDOW_IMPLICIT (0) when there was no
 *         such window.
 */
static inline uint32_t
comp_weave_window_table_destroy(struct comp_weave_window_table *t, uint32_t id)
{
	uint32_t slot = comp_weave_window_table_find(t, id);
	if (slot == COMP_WEAVE_WINDOW_IMPLICIT) {
		return COMP_WEAVE_WINDOW_IMPLICIT;
	}
	t->id[slot] = 0;
	t->born[slot] = 0;
	t->live--;
	if (t->current == slot) {
		t->current = COMP_WEAVE_WINDOW_IMPLICIT;
	}
	comp_weave_window_table_pick_lead(t);
	return slot;
}

/*
 *
 * What a submit for a window does.
 *
 */

//! A window object's display processor, as its bring-up left it.
enum comp_weave_window_dp_state
{
	COMP_WEAVE_WINDOW_DP_NONE = 0,     //!< none, and none being made
	COMP_WEAVE_WINDOW_DP_STARTING = 1, //!< being made, off the session's thread
	COMP_WEAVE_WINDOW_DP_READY = 2,
	COMP_WEAVE_WINDOW_DP_REFUSED = 3, //!< the factory refused this window
};

//! What the engine knows about a window when a submit for it arrives.
/*!
 * Is the display held in 2D by a choice that outranks a session's declared
 * areas (comp_weave_window_facts::display_2d)? Each input is one way the choice
 * arrives:
 *
 * @param requested_2d   a hardware-2D request stands for this client (applied
 *                       by the service for it; a session with window objects
 *                       cannot make one itself).
 * @param user_key_2d    the user's 2D/3D key last switched the display to 2D.
 * @param workspace_mode a workspace controller owns the display mode...
 * @param holds_override ...unless this client holds its foreground override.
 *
 * A display that is merely still in 2D (nobody has declared a 3D area yet) is
 * NOT held: the first woven window turns 3D on.
 */
static inline bool
comp_weave_display_held_2d(bool requested_2d, bool user_key_2d, bool workspace_mode, bool holds_override)
{
	return requested_2d || user_key_2d || (workspace_mode && !holds_override);
}

struct comp_weave_window_facts
{
	bool gone;      //!< the OS window was destroyed (or its handle is another process's now)
	bool empty;     //!< this submit declares no 3D area
	//! Nobody can see it: minimised, cloaked, not shown, or (ADR-067 R4) covered
	//! by other windows on every screen that weaves, after the cover dwell.
	bool hidden;
	bool no_screen; //!< on no screen that has a display processor
	//! The display is in 2D by somebody's choice that outranks the session's
	//! areas: the user switched it to 2D, or a workspace controller owns the mode.
	bool display_2d;
	enum comp_weave_window_dp_state dp;
	//! A bring-up that left no display processor ended a short while ago: wait before the next.
	bool dp_backoff;
	//! The last refusal is old enough to ask the factory again (@ref comp_weave_window_refused_wait_ns).
	bool dp_refused_retry;
};

/*!
 * How long to wait after the @p refusals -th refusal in a row before the
 * factory is asked again: 2 s, 4 s, 8 s, 16 s, then 30 s each time. A refusal
 * can be for good (no factory for this screen) or for now (the vendor's
 * service was not up, the screen was not ready); the engine cannot tell, and
 * does not ask what the display processor can do. So it asks again, rarely,
 * for as long as the window keeps submitting 3D areas, and meanwhile reports
 * FLAT_NO_SCREEN, which is true: no display processor weaves this window now.
 * The count starts again when a display processor is made, and when the
 * screens change.
 */
static inline int64_t
comp_weave_window_refused_wait_ns(uint32_t refusals)
{
	const int64_t s = 1000LL * 1000LL * 1000LL;
	if (refusals <= 1) {
		return 2 * s;
	}
	return refusals >= 5 ? 30 * s : (2 * s) << (refusals - 1);
}

struct comp_weave_window_verdict
{
	//! XRT_WEAVE_WINDOW_STATE_WOVEN = go on and weave; FLAT_* = weave nothing, the caller draws one view.
	enum xrt_weave_window_state_kind state;
	//! Start the window's display processor now, off the session's thread.
	bool start_dp;
	//! The window's declared areas are part of the session's mask.
	bool contributes;
};

/*!
 * Decide a window's submit. The order is the contract:
 *
 *  1. a destroyed OS window is FLAT_GONE whatever else is true;
 *  2. a submit without a 3D area is FLAT_EMPTY, also for a hidden window
 *     (comp_d3d11_service_weave_window_submit_empty reports EMPTY or GONE only);
 *  3. a window nobody can see is FLAT_HIDDEN and costs nothing: no display
 *     processor is made for it;
 *  4. a display held in 2D (the user's choice, or a workspace controller's
 *     mode) wins over the window's areas: the window is flat, nothing of it
 *     is in the mask, so the session's one lens writer withdraws when this is
 *     true of all its windows, and no display processor is started. The
 *     caller keeps submitting its areas, so 3D is back with the first submit
 *     after the hold ends. A window on no screen says NO_SCREEN first: that
 *     is the window's own, lasting reason;
 *  5. then the screen, then the display processor. One is started only by a
 *     submit that would otherwise be woven, so a window object that never
 *     submits a 3D area never has one. A bring-up that ended without one and
 *     without a refusal (the window was not bindable yet) is tried again, but
 *     not on every submit. A refused one is FLAT_NO_SCREEN and is asked for
 *     again after a growing wait (@ref comp_weave_window_refused_wait_ns).
 *
 * Only a woven window contributes to the mask.
 */
static inline struct comp_weave_window_verdict
comp_weave_window_decide(const struct comp_weave_window_facts *f)
{
	struct comp_weave_window_verdict v;
	v.state = XRT_WEAVE_WINDOW_STATE_WOVEN;
	v.start_dp = false;
	v.contributes = false;

	if (f->gone) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_GONE;
	} else if (f->empty) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY;
	} else if (f->hidden) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_HIDDEN;
	} else if (f->no_screen) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN;
	} else if (f->display_2d) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D;
	} else if (f->dp == COMP_WEAVE_WINDOW_DP_REFUSED) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN;
		v.start_dp = f->dp_refused_retry;
	} else if (f->dp == COMP_WEAVE_WINDOW_DP_NONE) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY;
		v.start_dp = !f->dp_backoff;
	} else if (f->dp == COMP_WEAVE_WINDOW_DP_STARTING) {
		v.state = XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY;
	} else {
		v.contributes = true;
	}
	return v;
}

/*
 *
 * Geometry generation.
 *
 */

struct comp_weave_window_geometry
{
	bool valid;
	int32_t x, y;        //!< client area origin, desktop px
	uint32_t w, h;       //!< client area size
	int32_t screen;      //!< the screen it is on, engine's numbering; -1 = none
	uint64_t generation; //!< 0 = never seen
};

/*!
 * Note where the window is now. The generation changes when, and only when, the
 * window moved, resized or changed screen (or is seen for the first time).
 *
 * @return the generation after the note.
 */
static inline uint64_t
comp_weave_window_geometry_note(
    struct comp_weave_window_geometry *g, int32_t x, int32_t y, uint32_t w, uint32_t h, int32_t screen)
{
	if (!g->valid || g->x != x || g->y != y || g->w != w || g->h != h || g->screen != screen) {
		g->valid = true;
		g->x = x;
		g->y = y;
		g->w = w;
		g->h = h;
		g->screen = screen;
		g->generation++;
	}
	return g->generation;
}

/*
 *
 * One list of areas for the session's mask.
 *
 */

//! Per window: the most 3D rects of one submit that enter the union.
#define COMP_WEAVE_UNION_RECTS_PER_WINDOW 32
//! Per window: the most 2D rects (per-submit and sticky together) that enter the union.
#define COMP_WEAVE_UNION_FLAT_PER_WINDOW 32
#define COMP_WEAVE_UNION_MAX_RECTS (XRT_WEAVE_MAX_WINDOWS * COMP_WEAVE_UNION_RECTS_PER_WINDOW)
#define COMP_WEAVE_UNION_MAX_FLAT (XRT_WEAVE_MAX_WINDOWS * COMP_WEAVE_UNION_FLAT_PER_WINDOW)

//! One window's declared areas, as its last woven submit left them.
struct comp_weave_window_area
{
	bool contributes;                  //!< @ref comp_weave_window_verdict::contributes
	int32_t x, y;                      //!< client area origin, desktop px
	uint32_t w, h;                     //!< client area size
	const struct xrt_rect *rects;      //!< 3D areas, window px
	uint32_t rect_count;               //!< at most COMP_WEAVE_UNION_RECTS_PER_WINDOW are used
	const struct xrt_rect *flat;       //!< 2D areas of the submit, window px
	uint32_t flat_count;
	const struct xrt_rect *screen_flat; //!< sticky 2D areas, desktop px
	uint32_t screen_flat_count;
};

/*!
 * The session's areas in one space: the bounding box of the contributing
 * windows, @ref x / @ref y its desktop origin. mask = union(rects) - union(flat).
 */
struct comp_weave_union
{
	bool any; //!< false = no window declares a 3D area: withdraw the mask
	int32_t x, y;
	uint32_t w, h;
	struct xrt_rect rects[COMP_WEAVE_UNION_MAX_RECTS];
	uint32_t rect_count;
	struct xrt_rect flat[COMP_WEAVE_UNION_MAX_FLAT];
	uint32_t flat_count;
	uint64_t key; //!< changes whenever the mask could
};

//! Clip a desktop-px box to a window's client area. False = nothing left.
static inline bool
comp_weave_union_clip(const struct comp_weave_window_area *a, int64_t *l, int64_t *t, int64_t *r, int64_t *b)
{
	const int64_t wl = a->x, wt = a->y, wr = (int64_t)a->x + a->w, wb = (int64_t)a->y + a->h;
	*l = *l < wl ? wl : *l;
	*t = *t < wt ? wt : *t;
	*r = *r > wr ? wr : *r;
	*b = *b > wb ? wb : *b;
	return *r > *l && *b > *t;
}

static inline uint64_t
comp_weave_union_hash(uint64_t h, const void *data, size_t size)
{
	const uint8_t *p = (const uint8_t *)data;
	for (size_t i = 0; i < size; i++) {
		h = (h ^ p[i]) * 1099511628211ull; // FNV-1a
	}
	return h;
}

/*!
 * Put the contributing windows' areas into one list.
 *
 * A 3D rect is clipped to its window. A 2D rect, per-submit or sticky, is
 * clipped to the window it was declared for, so one window's 2D area never
 * removes 3D from a window beside it. Where two windows overlap, a 2D area of
 * either wins (which window is on top is not known here; that is the screen
 * arbiter's work, ADR-067 R4). A window with no 3D area left after clipping does
 * not widen the box.
 */
static inline void
comp_weave_windows_union(const struct comp_weave_window_area *areas, uint32_t count, struct comp_weave_union *out)
{
	out->any = false;
	out->x = out->y = 0;
	out->w = out->h = 0;
	out->rect_count = 0;
	out->flat_count = 0;
	out->key = 0;

	// Pass 1: the box of every window that has a 3D area left.
	int64_t bl = 0, bt = 0, br = 0, bb = 0;
	for (uint32_t i = 0; i < count; i++) {
		const struct comp_weave_window_area *a = &areas[i];
		if (!a->contributes || a->w == 0 || a->h == 0 || a->rects == NULL) {
			continue;
		}
		bool has_3d = false;
		for (uint32_t k = 0; k < a->rect_count && k < COMP_WEAVE_UNION_RECTS_PER_WINDOW && !has_3d; k++) {
			int64_t l = (int64_t)a->x + a->rects[k].offset.w, t = (int64_t)a->y + a->rects[k].offset.h;
			int64_t r = l + a->rects[k].extent.w, b = t + a->rects[k].extent.h;
			has_3d = comp_weave_union_clip(a, &l, &t, &r, &b);
		}
		if (!has_3d) {
			continue;
		}
		const int64_t wl = a->x, wt = a->y, wr = (int64_t)a->x + a->w, wb = (int64_t)a->y + a->h;
		if (!out->any) {
			bl = wl, bt = wt, br = wr, bb = wb;
			out->any = true;
		} else {
			bl = wl < bl ? wl : bl;
			bt = wt < bt ? wt : bt;
			br = wr > br ? wr : br;
			bb = wb > bb ? wb : bb;
		}
	}
	if (!out->any) {
		return;
	}
	out->x = (int32_t)bl;
	out->y = (int32_t)bt;
	out->w = (uint32_t)(br - bl);
	out->h = (uint32_t)(bb - bt);

	// Pass 2: every contributing window's rects, in the box's space.
	for (uint32_t i = 0; i < count; i++) {
		const struct comp_weave_window_area *a = &areas[i];
		if (!a->contributes || a->w == 0 || a->h == 0) {
			continue;
		}
		for (uint32_t k = 0; a->rects != NULL && k < a->rect_count && k < COMP_WEAVE_UNION_RECTS_PER_WINDOW; k++) {
			int64_t l = (int64_t)a->x + a->rects[k].offset.w, t = (int64_t)a->y + a->rects[k].offset.h;
			int64_t r = l + a->rects[k].extent.w, b = t + a->rects[k].extent.h;
			if (!comp_weave_union_clip(a, &l, &t, &r, &b) || out->rect_count >= COMP_WEAVE_UNION_MAX_RECTS) {
				continue;
			}
			struct xrt_rect *o = &out->rects[out->rect_count++];
			o->offset.w = (int32_t)(l - bl);
			o->offset.h = (int32_t)(t - bt);
			o->extent.w = (int32_t)(r - l);
			o->extent.h = (int32_t)(b - t);
		}
		uint32_t taken = 0;
		for (uint32_t pass = 0; pass < 2; pass++) {
			const struct xrt_rect *list = pass == 0 ? a->flat : a->screen_flat;
			const uint32_t n = pass == 0 ? a->flat_count : a->screen_flat_count;
			// Per-submit rects are in the window's space, sticky ones in the desktop's.
			const int64_t ox = pass == 0 ? a->x : 0, oy = pass == 0 ? a->y : 0;
			for (uint32_t k = 0; list != NULL && k < n && taken < COMP_WEAVE_UNION_FLAT_PER_WINDOW; k++) {
				int64_t l = ox + list[k].offset.w, t = oy + list[k].offset.h;
				int64_t r = l + list[k].extent.w, b = t + list[k].extent.h;
				if (!comp_weave_union_clip(a, &l, &t, &r, &b) ||
				    out->flat_count >= COMP_WEAVE_UNION_MAX_FLAT) {
					continue;
				}
				struct xrt_rect *o = &out->flat[out->flat_count++];
				o->offset.w = (int32_t)(l - bl);
				o->offset.h = (int32_t)(t - bt);
				o->extent.w = (int32_t)(r - l);
				o->extent.h = (int32_t)(b - t);
				taken++;
			}
		}
	}

	uint64_t h = 1469598103934665603ull;
	h = comp_weave_union_hash(h, &out->x, sizeof(out->x));
	h = comp_weave_union_hash(h, &out->y, sizeof(out->y));
	h = comp_weave_union_hash(h, &out->w, sizeof(out->w));
	h = comp_weave_union_hash(h, &out->h, sizeof(out->h));
	h = comp_weave_union_hash(h, &out->rect_count, sizeof(out->rect_count));
	h = comp_weave_union_hash(h, out->rects, sizeof(out->rects[0]) * out->rect_count);
	h = comp_weave_union_hash(h, &out->flat_count, sizeof(out->flat_count));
	h = comp_weave_union_hash(h, out->flat, sizeof(out->flat[0]) * out->flat_count);
	out->key = h != 0 ? h : 1;
}

/*
 *
 * A window's areas over the submits of one frame.
 *
 */

//! Per window: the most per-submit 2D rects kept (the wire's cap for one submit).
#define COMP_WEAVE_FRAME_FLAT 16

/*!
 * What a window declares, gathered over a frame.
 *
 * A caller with more 3D tiles than one submit carries splits the frame into
 * several submits for the window; only the first is marked as the frame's
 * first. Each submit's rects are a part of the frame, not the frame, so the
 * window's areas are the rects of all its submits since the frame began.
 *
 * Nothing says which submit is the frame's last. So what the window declares
 * is the frame before, as it ended, together with the frame so far. While a
 * page stands still that is the same list after every submit (no mask is
 * redrawn mid-frame); an area that appears is in at once; an area that goes
 * away is out when the frame after starts.
 */
struct comp_weave_window_frame
{
	struct xrt_rect cur[COMP_WEAVE_UNION_RECTS_PER_WINDOW]; //!< this frame so far
	uint32_t cur_count;
	struct xrt_rect prev[COMP_WEAVE_UNION_RECTS_PER_WINDOW]; //!< the frame before, complete
	uint32_t prev_count;
	struct xrt_rect cur_flat[COMP_WEAVE_FRAME_FLAT];
	uint32_t cur_flat_count;
	struct xrt_rect prev_flat[COMP_WEAVE_FRAME_FLAT];
	uint32_t prev_flat_count;
};

static inline struct xrt_rect
comp_weave_rect_box(const struct xrt_rect *a, const struct xrt_rect *b)
{
	const int64_t l = a->offset.w < b->offset.w ? a->offset.w : b->offset.w;
	const int64_t t = a->offset.h < b->offset.h ? a->offset.h : b->offset.h;
	const int64_t ar = (int64_t)a->offset.w + a->extent.w, br = (int64_t)b->offset.w + b->extent.w;
	const int64_t ab = (int64_t)a->offset.h + a->extent.h, bb = (int64_t)b->offset.h + b->extent.h;
	const int64_t r = ar > br ? ar : br, bo = ab > bb ? ab : bb;
	struct xrt_rect o;
	o.offset.w = (int32_t)l;
	o.offset.h = (int32_t)t;
	o.extent.w = (int32_t)(r - l);
	o.extent.h = (int32_t)(bo - t);
	return o;
}

/*!
 * Add @p r to a list of at most @p cap (>= 1) rects without losing any of its
 * pixels. A rect that lies in one already listed adds nothing. When the list
 * is full, the two rects (of the list and @p r) whose bounding box adds the
 * least area that neither covers become that box. For 3D areas the excess errs
 * toward 3D, for 2D areas toward 2D; the mask is 3D minus 2D, so a declared 2D
 * area still wins over a merged 3D one. An empty @p r is ignored.
 */
static inline void
comp_weave_rects_add(struct xrt_rect *list, uint32_t *count, uint32_t cap, const struct xrt_rect *r)
{
	if (cap == 0 || r->extent.w <= 0 || r->extent.h <= 0) {
		return;
	}
	for (uint32_t i = 0; i < *count; i++) {
		const struct xrt_rect *o = &list[i];
		if (r->offset.w >= o->offset.w && r->offset.h >= o->offset.h &&
		    (int64_t)r->offset.w + r->extent.w <= (int64_t)o->offset.w + o->extent.w &&
		    (int64_t)r->offset.h + r->extent.h <= (int64_t)o->offset.h + o->extent.h) {
			return;
		}
	}
	if (*count < cap) {
		list[(*count)++] = *r;
		return;
	}
	// Full: cap + 1 rects for cap places. Index cap stands for @p r.
	uint32_t bi = 0, bj = 1;
	int64_t best = INT64_MAX;
	for (uint32_t i = 0; i < cap; i++) {
		for (uint32_t j = i + 1; j <= cap; j++) {
			const struct xrt_rect *b = j < cap ? &list[j] : r;
			const struct xrt_rect u = comp_weave_rect_box(&list[i], b);
			const int64_t e = (int64_t)u.extent.w * u.extent.h -
			                  (int64_t)list[i].extent.w * list[i].extent.h -
			                  (int64_t)b->extent.w * b->extent.h;
			if (e < best) {
				best = e;
				bi = i;
				bj = j;
			}
		}
	}
	if (bj < cap) {
		list[bi] = comp_weave_rect_box(&list[bi], &list[bj]);
		list[bj] = *r;
	} else {
		list[bi] = comp_weave_rect_box(&list[bi], r);
	}
}

/*!
 * Note one woven submit of a window and say what the window declares now.
 *
 * @param fresh       the window declared nothing before this submit (it was
 *                    not woven): what an earlier frame left is forgotten.
 * @param frame_start this submit begins a frame.
 * @param out_rects   COMP_WEAVE_UNION_RECTS_PER_WINDOW rects.
 * @param out_flat    COMP_WEAVE_FRAME_FLAT rects.
 */
static inline void
comp_weave_window_frame_note(struct comp_weave_window_frame *f,
                             bool fresh,
                             bool frame_start,
                             const struct xrt_rect *rects,
                             uint32_t rect_count,
                             const struct xrt_rect *flat,
                             uint32_t flat_count,
                             struct xrt_rect *out_rects,
                             uint32_t *out_rect_count,
                             struct xrt_rect *out_flat,
                             uint32_t *out_flat_count)
{
	if (fresh) {
		f->cur_count = f->prev_count = 0;
		f->cur_flat_count = f->prev_flat_count = 0;
	} else if (frame_start) {
		for (uint32_t i = 0; i < f->cur_count; i++) {
			f->prev[i] = f->cur[i];
		}
		f->prev_count = f->cur_count;
		for (uint32_t i = 0; i < f->cur_flat_count; i++) {
			f->prev_flat[i] = f->cur_flat[i];
		}
		f->prev_flat_count = f->cur_flat_count;
		f->cur_count = 0;
		f->cur_flat_count = 0;
	}
	for (uint32_t i = 0; rects != NULL && i < rect_count; i++) {
		comp_weave_rects_add(f->cur, &f->cur_count, COMP_WEAVE_UNION_RECTS_PER_WINDOW, &rects[i]);
	}
	for (uint32_t i = 0; flat != NULL && i < flat_count; i++) {
		comp_weave_rects_add(f->cur_flat, &f->cur_flat_count, COMP_WEAVE_FRAME_FLAT, &flat[i]);
	}
	// The frame before first: on a page that stands still the list is then that
	// frame's, rect for rect, whatever part of this frame has arrived.
	*out_rect_count = 0;
	for (uint32_t i = 0; i < f->prev_count; i++) {
		comp_weave_rects_add(out_rects, out_rect_count, COMP_WEAVE_UNION_RECTS_PER_WINDOW, &f->prev[i]);
	}
	for (uint32_t i = 0; i < f->cur_count; i++) {
		comp_weave_rects_add(out_rects, out_rect_count, COMP_WEAVE_UNION_RECTS_PER_WINDOW, &f->cur[i]);
	}
	*out_flat_count = 0;
	for (uint32_t i = 0; i < f->prev_flat_count; i++) {
		comp_weave_rects_add(out_flat, out_flat_count, COMP_WEAVE_FRAME_FLAT, &f->prev_flat[i]);
	}
	for (uint32_t i = 0; i < f->cur_flat_count; i++) {
		comp_weave_rects_add(out_flat, out_flat_count, COMP_WEAVE_FRAME_FLAT, &f->cur_flat[i]);
	}
}

/*
 *
 * ADR-067: every woven window has a tracked viewer.
 *
 */

/*!
 * Without a setting: how long a window may go without a woven submit before
 * its display processor is told that nobody needs its viewer any more. The
 * service passes the idle time after which it gives a window's display
 * processor back instead, so the camera rests when that would.
 */
#define COMP_WEAVE_TRACKING_HOLD_NS (5000LL * 1000LL * 1000LL)
//! A woven window's display processor has its eyes read at least this often.
#define COMP_WEAVE_TRACKING_READ_NS (250LL * 1000LL * 1000LL)
//! Lines about the eye state of one window are at least this far apart.
#define COMP_WEAVE_TRACKING_LOG_MIN_NS (250LL * 1000LL * 1000LL)

//! Tell the display processor to keep following the viewer (set_keep_tracking true).
#define COMP_WEAVE_TRACKING_ASK 1u
//! Tell it that the request has ended (set_keep_tracking false).
#define COMP_WEAVE_TRACKING_RELEASE 2u
//! Read its eyes once now: a display processor may apply a request only at its next eye read.
#define COMP_WEAVE_TRACKING_READ 4u

//! Why a display processor is asked to follow the viewer: it weaves a window.
#define COMP_WEAVE_TRACKING_REASON_WOVEN 1u
//! ... or its views feed a 3D screen share (ADR-061).
#define COMP_WEAVE_TRACKING_REASON_SHARE 2u

#define COMP_WEAVE_TRACKING_KEY_VALID 0x100u
#define COMP_WEAVE_TRACKING_KEY_TRACKED 0x200u

/*!
 * What one display processor is asked about following the viewer, and why.
 *
 * A display processor that weaves a window weaves for a viewer, so it has to
 * know where that viewer is. A vendor may start or rest its tracking with its
 * own lens request, and under ADR-067 only one display processor per screen
 * makes one (the writer of the screen's mask). So the request is made
 * explicitly, for every woven window alike: it does not depend on which window
 * writes the mask, and a mask that moves to another window changes nothing
 * here. Nothing in this asks what the display processor or the panel can do.
 *
 * The display processor has one switch and there is more than one reason to
 * set it. What it is told is the OR of the reasons: a reason that ends takes
 * the request back only when no other stands. The request is also what keeps
 * a camera awake, so every reason has an end: a window that is hidden,
 * covered, flat, silent or gone stops being one.
 *
 * Zero-initialised = nothing requested. Guarded by the caller (render_mutex).
 */
struct comp_weave_window_tracking
{
	uint32_t reasons; //!< COMP_WEAVE_TRACKING_REASON_*; not 0 = the display processor was told true.
	int64_t woven_ns; //!< The last woven submit.
	int64_t read_ns;  //!< The last eye read of its display processor.
	bool log_any;     //!< A line was written.
	uint32_t log_key; //!< The reasons and COMP_WEAVE_TRACKING_KEY_* of the last line.
	int64_t log_ns;   //!< When it was written.
};

//! Is the display processor asked to follow the viewer now?
static inline bool
comp_weave_window_tracking_requested(const struct comp_weave_window_tracking *t)
{
	return t->reasons != 0;
}

/*!
 * Reason @p reason starts (@p on) or ends. The display processor is told only
 * when the OR of all reasons changes.
 *
 * @return COMP_WEAVE_TRACKING_ASK when it is the first reason,
 *         COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ when it was
 *         the last, else 0.
 */
static inline uint32_t
comp_weave_window_tracking_reason(struct comp_weave_window_tracking *t, uint32_t reason, bool on, int64_t now_ns)
{
	const bool was = t->reasons != 0;
	t->reasons = on ? (t->reasons | reason) : (t->reasons & ~reason);
	const bool is = t->reasons != 0;
	if (is == was) {
		return 0;
	}
	if (is) {
		return COMP_WEAVE_TRACKING_ASK;
	}
	t->read_ns = now_ns;
	return COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ;
}

/*!
 * The window was woven by its display processor at @p now_ns.
 * @p caller_reads: this submit reads the display processor's eyes anyway,
 * after this call.
 *
 * @return COMP_WEAVE_TRACKING_ASK when this makes the request (never per
 *         frame, and not when another reason already made it), and
 *         COMP_WEAVE_TRACKING_READ when the caller has to read the eyes itself.
 */
static inline uint32_t
comp_weave_window_tracking_woven(struct comp_weave_window_tracking *t, int64_t now_ns, bool caller_reads)
{
	uint32_t acts = comp_weave_window_tracking_reason(t, COMP_WEAVE_TRACKING_REASON_WOVEN, true, now_ns);
	t->woven_ns = now_ns;
	if (caller_reads) {
		t->read_ns = now_ns;
	} else if ((acts & COMP_WEAVE_TRACKING_ASK) != 0 || now_ns - t->read_ns >= COMP_WEAVE_TRACKING_READ_NS) {
		acts |= COMP_WEAVE_TRACKING_READ;
		t->read_ns = now_ns;
	}
	return acts;
}

/*!
 * Time passes without a woven submit: the window is minimised, covered, held
 * in 2D, empty, or its caller is silent. After @p hold_ns of that it is no
 * reason any more (@p hold_ns <= 0: never by time, the setting that keeps the
 * camera on between 3D pages). @p for_good: the display processor or the
 * window goes away now (closed, released, its client gone), so every reason
 * ends at once, whatever it was.
 *
 * @return COMP_WEAVE_TRACKING_RELEASE | COMP_WEAVE_TRACKING_READ once, when
 *         the last reason ended here; 0 otherwise. The read is what lets a
 *         display processor that applies requests at an eye read apply this
 *         one: no frame of this window may follow, and the caller makes it
 *         before it destroys anything.
 */
static inline uint32_t
comp_weave_window_tracking_idle(struct comp_weave_window_tracking *t, int64_t now_ns, int64_t hold_ns, bool for_good)
{
	if (for_good) {
		return comp_weave_window_tracking_reason(t, t->reasons, false, now_ns);
	}
	if ((t->reasons & COMP_WEAVE_TRACKING_REASON_WOVEN) == 0 || hold_ns <= 0 || now_ns - t->woven_ns < hold_ns) {
		return 0;
	}
	return comp_weave_window_tracking_reason(t, COMP_WEAVE_TRACKING_REASON_WOVEN, false, now_ns);
}

//! When @ref comp_weave_window_tracking_idle is next worth calling; 0 = never.
static inline int64_t
comp_weave_window_tracking_next_ns(const struct comp_weave_window_tracking *t, int64_t hold_ns)
{
	return ((t->reasons & COMP_WEAVE_TRACKING_REASON_WOVEN) != 0 && hold_ns > 0) ? t->woven_ns + hold_ns : 0;
}

//! "woven", "share", "woven+share" or "none", for the log line.
static inline const char *
comp_weave_window_tracking_reason_str(uint32_t reasons)
{
	switch (reasons & (COMP_WEAVE_TRACKING_REASON_WOVEN | COMP_WEAVE_TRACKING_REASON_SHARE)) {
	case COMP_WEAVE_TRACKING_REASON_WOVEN: return "woven";
	case COMP_WEAVE_TRACKING_REASON_SHARE: return "share";
	case COMP_WEAVE_TRACKING_REASON_WOVEN | COMP_WEAVE_TRACKING_REASON_SHARE: return "woven+share";
	default: return "none";
	}
}

/*!
 * Is a line due for this display processor's state? On change only. A change
 * of the reasons is always written; a change of the eye state only when
 * @p verbose, and then at most once per COMP_WEAVE_TRACKING_LOG_MIN_NS (a
 * later call writes the state that stands then, so the last one is not lost
 * while the window is woven).
 */
static inline bool
comp_weave_window_tracking_log_due(struct comp_weave_window_tracking *t,
                                   bool valid,
                                   bool tracked,
                                   int64_t now_ns,
                                   bool verbose)
{
	uint32_t key = t->reasons & 0xffu;
	if (verbose) {
		key |= valid ? COMP_WEAVE_TRACKING_KEY_VALID : 0;
		key |= (valid && tracked) ? COMP_WEAVE_TRACKING_KEY_TRACKED : 0;
	}
	if (t->log_any && t->log_key == key) {
		return false;
	}
	const bool reasons_changed = !t->log_any || ((t->log_key ^ key) & 0xffu) != 0;
	if (!reasons_changed && now_ns - t->log_ns < COMP_WEAVE_TRACKING_LOG_MIN_NS) {
		return false;
	}
	t->log_any = true;
	t->log_key = key;
	t->log_ns = now_ns;
	return true;
}

/*
 *
 * ADR-067: whose display processor answers for the session's viewer.
 *
 */

//! What @ref comp_weave_eye_lead_pick needs to know of one window slot.
struct comp_weave_eye_lead_slot
{
	bool live;     //!< A window object lives in this slot.
	bool dp_ready; //!< Its display processor exists.
	bool woven;    //!< It is woven now: its display processor is asked to follow the viewer.
	uint64_t born; //!< Creation order.
};

/*!
 * The window whose display processor answers when the session as a whole asks
 * for its viewer (a locate without a window select, and with it the session's
 * tracked state and its tracking lost / found events): the oldest window that
 * is woven now and has a display processor. A window that is hidden, covered
 * or flat has had its tracking request taken back, so its display processor
 * may say "nobody" while another window of the session is woven for a tracked
 * viewer; the session must not report that as a lost viewer.
 *
 * It stays with @p current for as long as that window is woven, so windows
 * that are covered or minimised in turn do not move it back and forth: it
 * moves only when its own window stops being woven. When no window is woven
 * the answer is @p fallback, the rule from before (the window that stands for
 * the session elsewhere), which is also all there is without window objects.
 *
 * This is not the writer of a screen's mask (one per screen, over all
 * sessions, and it has to exist for a lens request to be made at all) and not
 * the window that makes the session's lens calls and holds its panel lease
 * (the oldest with a display processor, woven or not, so that a lease does
 * not move when a window is covered). They answer different questions and may
 * be three different windows.
 *
 * @param slots    One entry per slot; slot 0 (the implicit window) is never picked.
 * @param current  The slot picked last time; 0 = none.
 * @param fallback The slot to answer when no window is woven.
 */
static inline uint32_t
comp_weave_eye_lead_pick(const struct comp_weave_eye_lead_slot *slots,
                         uint32_t slot_count,
                         uint32_t current,
                         uint32_t fallback)
{
	if (current != 0 && current < slot_count && slots[current].live && slots[current].dp_ready &&
	    slots[current].woven) {
		return current;
	}
	uint32_t pick = 0;
	for (uint32_t i = 1; i < slot_count; i++) {
		if (!slots[i].live || !slots[i].dp_ready || !slots[i].woven) {
			continue;
		}
		if (pick == 0 || slots[i].born < slots[pick].born) {
			pick = i;
		}
	}
	return pick != 0 ? pick : fallback;
}

/*!
 * A locate for one window: is it answered by that window's own display
 * processor? Yes while the window is woven. A window that is not (new, hidden,
 * covered, flat) has no tracking request standing, so the session's eye lead
 * answers for it when that one is woven: the viewer of a screen is one viewer,
 * and a caller that locates for its windows in turn must not see "lost" and
 * "found" alternate. With no woven lead the window's own answers, as before.
 */
static inline bool
comp_weave_eye_window_uses_own(bool own_dp_ready,
                               bool own_woven,
                               bool lead_is_other,
                               bool lead_dp_ready,
                               bool lead_woven)
{
	if (!own_dp_ready) {
		return false;
	}
	if (own_woven) {
		return true;
	}
	return !(lead_is_other && lead_dp_ready && lead_woven);
}

//! What @ref comp_weave_eye_cross_pick needs to know of one window object, of any session.
struct comp_weave_eye_cand
{
	bool live;           //!< The window object lives, and so does its session.
	bool dp_ready;       //!< Its display processor exists.
	bool woven;          //!< It is woven now: its display processor is asked to follow the viewer.
	bool own;            //!< It is a window of the session that asks.
	bool same_window;    //!< It is for the OS window the locate is for. Never set for a session-wide ask.
	bool session_screen; //!< It is on the screen the asking session's views are framed for.
	uint64_t born;       //!< Creation order. Equal values go by position in the list.
};

//! Where the viewer of a locate comes from (@ref comp_weave_eye_cross_pick).
enum comp_weave_eye_from
{
	//! Nobody weaves (and, with an empty list, there are no window objects at
	//! all): the rule from before applies, down to the nominal viewer.
	COMP_WEAVE_EYE_FROM_NOBODY = 0,
	//! A window of the asking session is woven: its own table decides, as before
	//! (@ref comp_weave_eye_lead_pick, @ref comp_weave_eye_window_uses_own).
	COMP_WEAVE_EYE_FROM_OWN,
	//! Another session weaves the same OS window.
	COMP_WEAVE_EYE_FROM_SAME_WINDOW,
	//! Another session weaves another window on the session screen.
	COMP_WEAVE_EYE_FROM_SCREEN,
};

struct comp_weave_eye_cross
{
	enum comp_weave_eye_from from;
	int32_t index; //!< Into the list, for SAME_WINDOW and SCREEN; else -1.
};

static inline bool
comp_weave_eye_cand_answers(const struct comp_weave_eye_cand *c)
{
	return c->live && c->dp_ready && c->woven;
}

//! Of two candidates that qualify: the one that answered last time, else the older.
static inline int32_t
comp_weave_eye_cross_better(const struct comp_weave_eye_cand *cands, int32_t best, int32_t i, int32_t current)
{
	if (best < 0 || i == current) {
		return i;
	}
	if (best == current) {
		return best;
	}
	return cands[i].born < cands[best].born ? i : best;
}

/*!
 * The session that locates views need not be the one that weaves: a browser has
 * one session that submits its windows and another that only locates for the
 * same OS windows. The second never has a display processor, so its own table
 * can only say "nobody", and its pages would be framed for the nominal viewer
 * for good while the first session's display processors follow a viewer.
 *
 * So, over the window objects of every session, in this order:
 *  1. A woven window of the asking session: its own table decides, as before.
 *  2. A woven window object of another session for the same OS window.
 *  3. A woven window object of another session on the session screen: a screen
 *     has one viewer.
 *  4. Nobody: the rule from before.
 * "Woven" is always: live, with a display processor, and woven now. A window
 * that is idle or destroyed, or whose session is gone, is not in 1 to 3.
 *
 * Within 2 and within 3 the answer stays with @p current while that one still
 * qualifies there, and else goes to the oldest, as in @ref
 * comp_weave_eye_lead_pick: two weaving sessions do not take turns.
 *
 * @param current Index of the candidate that answered last time; -1 = none.
 */
static inline struct comp_weave_eye_cross
comp_weave_eye_cross_pick(const struct comp_weave_eye_cand *cands, uint32_t count, int32_t current)
{
	struct comp_weave_eye_cross r = {COMP_WEAVE_EYE_FROM_NOBODY, -1};
	int32_t same = -1;
	int32_t screen = -1;
	for (uint32_t i = 0; i < count; i++) {
		const struct comp_weave_eye_cand *c = &cands[i];
		if (!comp_weave_eye_cand_answers(c)) {
			continue;
		}
		if (c->own) {
			r.from = COMP_WEAVE_EYE_FROM_OWN;
			return r;
		}
		if (c->same_window) {
			same = comp_weave_eye_cross_better(cands, same, (int32_t)i, current);
		} else if (c->session_screen) {
			screen = comp_weave_eye_cross_better(cands, screen, (int32_t)i, current);
		}
	}
	if (same >= 0) {
		r.from = COMP_WEAVE_EYE_FROM_SAME_WINDOW;
		r.index = same;
	} else if (screen >= 0) {
		r.from = COMP_WEAVE_EYE_FROM_SCREEN;
		r.index = screen;
	}
	return r;
}

/*!
 * The implicit window of a present-owner session (one without window objects)
 * as a candidate for @ref comp_weave_eye_cross_pick, so that the one rule also
 * covers a service without window objects.
 *
 * Outside a workspace an eye query without a window went to the panel display
 * processor, or to the asking client's own. Neither weaves the present-owner's
 * window, so a vendor may rest its tracking, and it then answers one point for
 * both eyes: a page stayed flat for 71 s while the display processor that wove
 * it followed the viewer. Under a workspace controller the implicit window is
 * no candidate here: the foreground override rule decides there (#3100).
 *
 * The implicit window has no "woven" state of its own. Its own display
 * processor exists while its session weaves and is destroyed when the session
 * stops (weave-idle release), so having one counts as woven.
 *
 * Another session's implicit window answers only an asker that is a
 * present-owner itself, or a caller without a session. An ordinary client is
 * woven by the panel display processor, which the usual resolution asks; were
 * it handed a browser's weave display processor instead, then with nobody
 * followed anywhere comp_eye_dp_use_own would prefer that one, which may rest
 * and answer one point for both eyes although the panel one weaves this client.
 *
 * @param present_owner   The session is a weave present-owner.
 * @param uses_objects    It has window objects: they stand for it, not this window.
 * @param workspace_mode  A workspace controller runs.
 * @param has_own_dp      The implicit window has a display processor of its
 *                        own (not the shared panel one), and it can be read now.
 * @param own             The session is the one that asks.
 * @param same_window     It is bound to the OS window the locate is for.
 * @param asker_present_owner  The asker is a weave present-owner, or a caller
 *                        without a session. Not looked at for the asker's own window.
 */
static inline struct comp_weave_eye_cand
comp_weave_eye_cand_implicit(bool present_owner,
                             bool uses_objects,
                             bool workspace_mode,
                             bool has_own_dp,
                             bool own,
                             bool same_window,
                             bool asker_present_owner)
{
	struct comp_weave_eye_cand c = {false, false, false, false, false, false, 0};
	c.live = present_owner && !uses_objects && !workspace_mode && (own || asker_present_owner);
	c.dp_ready = c.live && has_own_dp;
	c.woven = c.dp_ready;
	c.own = own;
	c.same_window = same_window;
	c.session_screen = true; // the implicit window's display processor is made for the primary screen
	// born stays 0: among equals, the implicit window of the lowest client slot.
	return c;
}

/*
 *
 * ADR-067: why a window object is not created.
 *
 */

//! Why the service does not create a window object. The order is the order asked.
enum comp_weave_create_refusal
{
	COMP_WEAVE_CREATE_OK = 0,
	//! Window objects are switched off in this service. Lasts for the service's life.
	COMP_WEAVE_CREATE_SWITCHED_OFF,
	//! This service's pipeline has no window objects. Lasts for the service's life.
	COMP_WEAVE_CREATE_NO_PIPELINE,
	//! The handle is not a window (any more). Lasts for that handle.
	COMP_WEAVE_CREATE_NOT_A_WINDOW,
	//! The session has bound its implicit window: one kind per session. Lasts
	//! until the session unbinds it.
	COMP_WEAVE_CREATE_IMPLICIT_BOUND,
	//! The session already has an object for this OS window. Lasts until that one is destroyed.
	COMP_WEAVE_CREATE_DUPLICATE,
	//! The session has its full number of window objects. Lasts until one is destroyed.
	COMP_WEAVE_CREATE_LIMIT,
	COMP_WEAVE_CREATE_REASONS,
};

/*!
 * May a session create a window object now? Everything asked is the session's
 * own: nothing another session holds (an object for the same OS window, its
 * count of objects, a session of the same process that is going away or has
 * just gone) can refuse it, and nothing is bound for a session before it asks.
 */
static inline enum comp_weave_create_refusal
comp_weave_window_create_refusal(bool switched_on,
                                 bool pipeline,
                                 bool is_window,
                                 bool implicit_bound,
                                 bool duplicate,
                                 uint32_t live)
{
	if (!switched_on) {
		return COMP_WEAVE_CREATE_SWITCHED_OFF;
	}
	if (!pipeline) {
		return COMP_WEAVE_CREATE_NO_PIPELINE;
	}
	if (!is_window) {
		return COMP_WEAVE_CREATE_NOT_A_WINDOW;
	}
	if (implicit_bound) {
		return COMP_WEAVE_CREATE_IMPLICIT_BOUND;
	}
	if (duplicate) {
		return COMP_WEAVE_CREATE_DUPLICATE;
	}
	if (live >= XRT_WEAVE_MAX_WINDOWS) {
		return COMP_WEAVE_CREATE_LIMIT;
	}
	return COMP_WEAVE_CREATE_OK;
}

//! The reason and how long it lasts, for the log line.
static inline const char *
comp_weave_create_refusal_str(enum comp_weave_create_refusal r)
{
	switch (r) {
	case COMP_WEAVE_CREATE_OK: return "none";
	case COMP_WEAVE_CREATE_SWITCHED_OFF: return "window objects are switched off in this service";
	case COMP_WEAVE_CREATE_NO_PIPELINE: return "this service's pipeline has no window objects";
	case COMP_WEAVE_CREATE_NOT_A_WINDOW: return "the handle is not a live window";
	case COMP_WEAVE_CREATE_IMPLICIT_BOUND:
		return "the session has bound its implicit window (one kind per session; lasts until it unbinds it)";
	case COMP_WEAVE_CREATE_DUPLICATE:
		return "the session already has an object for this window (lasts until that one is destroyed)";
	case COMP_WEAVE_CREATE_LIMIT:
		return "the session has its full number of window objects (lasts until one is destroyed)";
	default: return "unknown";
	}
}

/*!
 * Is a line due for refusal @p r of a session? Once per session and reason,
 * so a caller that tries again does not fill the log. A create that succeeds
 * starts over (@p r = COMP_WEAVE_CREATE_OK): a later refusal is news again.
 */
static inline bool
comp_weave_create_refusal_log_due(uint32_t *seen, enum comp_weave_create_refusal r)
{
	if (r == COMP_WEAVE_CREATE_OK) {
		*seen = 0;
		return false;
	}
	const uint32_t bit = 1u << ((uint32_t)r < 31u ? (uint32_t)r : 31u);
	if ((*seen & bit) != 0) {
		return false;
	}
	*seen |= bit;
	return true;
}

#ifdef __cplusplus
}
#endif
