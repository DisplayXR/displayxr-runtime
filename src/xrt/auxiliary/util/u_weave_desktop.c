// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Visible parts of woven windows and one mask per screen: see the header.
 * @ingroup aux_util
 */

#include "util/u_weave_desktop.h"

#include <stdlib.h>
#include <string.h>

//! Work list of the rect subtraction. Past it the answer is "too fragmented".
#define WD_MAX_PIECES 256

/*
 *
 * Regions.
 *
 */

static uint64_t
rect_area(const struct u_wv_rect *r)
{
	return u_wv_rect_empty(r) ? 0 : (uint64_t)(r->right - r->left) * (uint64_t)(r->bottom - r->top);
}

/*!
 * @p target minus every occluder, as disjoint pieces. False when the work list
 * or @p out_cap overflows.
 */
static bool
subtract(const struct u_wv_rect *target,
         const struct u_wv_rect *occluders,
         size_t occluder_count,
         struct u_wv_rect *out,
         size_t out_cap,
         size_t *out_count)
{
	struct u_wv_rect a[WD_MAX_PIECES];
	struct u_wv_rect b[WD_MAX_PIECES];
	struct u_wv_rect *cur = a, *next = b;
	size_t n = 1;
	cur[0] = *target;

	for (size_t i = 0; i < occluder_count && n > 0; i++) {
		const struct u_wv_rect *o = &occluders[i];
		if (u_wv_rect_empty(o)) {
			continue;
		}
		size_t m = 0;
		for (size_t p = 0; p < n; p++) {
			const struct u_wv_rect c = cur[p];
			const struct u_wv_rect x = u_wv_rect_intersect(&c, o);
			if (u_wv_rect_empty(&x)) {
				if (m >= WD_MAX_PIECES) {
					return false;
				}
				next[m++] = c;
				continue;
			}
			// Up to four pieces around the overlap: above, below, left, right.
			const struct u_wv_rect parts[4] = {
			    {c.left, c.top, c.right, x.top},
			    {c.left, x.bottom, c.right, c.bottom},
			    {c.left, x.top, x.left, x.bottom},
			    {x.right, x.top, c.right, x.bottom},
			};
			for (size_t k = 0; k < 4; k++) {
				if (u_wv_rect_empty(&parts[k])) {
					continue;
				}
				if (m >= WD_MAX_PIECES) {
					return false;
				}
				next[m++] = parts[k];
			}
		}
		struct u_wv_rect *t = cur;
		cur = next;
		next = t;
		n = m;
	}
	if (n > out_cap) {
		return false;
	}
	for (size_t p = 0; p < n; p++) {
		out[p] = cur[p];
	}
	*out_count = n;
	return true;
}

bool
u_wd_region_compute(const struct u_wv_rect *target,
                    const struct u_wv_rect *occluders,
                    size_t occluder_count,
                    struct u_wd_region *out)
{
	memset(out, 0, sizeof(*out));
	if (target == NULL || u_wv_rect_empty(target)) {
		return true;
	}
	size_t n = 0;
	if (!subtract(target, occluders, occluder_count, out->rects, U_WD_REGION_MAX_RECTS, &n)) {
		memset(out, 0, sizeof(*out));
		out->count = 1;
		out->whole = true;
		out->rects[0] = *target;
		return false;
	}
	out->count = (uint32_t)n;
	return true;
}

uint64_t
u_wd_region_area(const struct u_wd_region *r)
{
	uint64_t a = 0;
	for (uint32_t i = 0; r != NULL && i < r->count; i++) {
		a += rect_area(&r->rects[i]);
	}
	return a;
}

bool
u_wd_region_contains(const struct u_wd_region *outer, const struct u_wd_region *inner)
{
	if (inner == NULL || inner->count == 0) {
		return true;
	}
	if (outer == NULL || outer->count == 0) {
		return u_wd_region_area(inner) == 0;
	}
	for (uint32_t i = 0; i < inner->count; i++) {
		if (u_wv_rect_empty(&inner->rects[i])) {
			continue;
		}
		struct u_wv_rect left[U_WD_REGION_MAX_RECTS];
		size_t n = 0;
		if (!subtract(&inner->rects[i], outer->rects, outer->count, left, U_WD_REGION_MAX_RECTS, &n) ||
		    n != 0) {
			return false;
		}
	}
	return true;
}

bool
u_wd_region_equal(const struct u_wd_region *a, const struct u_wd_region *b)
{
	if (a->count != b->count || a->whole != b->whole) {
		return false;
	}
	for (uint32_t i = 0; i < a->count; i++) {
		const struct u_wv_rect *x = &a->rects[i], *y = &b->rects[i];
		if (x->left != y->left || x->top != y->top || x->right != y->right || x->bottom != y->bottom) {
			return false;
		}
	}
	return true;
}

void
u_wd_region_translate(struct u_wd_region *r, int32_t dx, int32_t dy)
{
	for (uint32_t i = 0; i < r->count; i++) {
		r->rects[i].left += dx;
		r->rects[i].right += dx;
		r->rects[i].top += dy;
		r->rects[i].bottom += dy;
	}
}

//! @p dst grows by what @p add has and it has not. Past the cap it becomes @p whole.
static void
region_merge(struct u_wd_region *dst, const struct u_wd_region *add, const struct u_wv_rect *whole)
{
	for (uint32_t i = 0; i < add->count; i++) {
		const struct u_wv_rect *r = &add->rects[i];
		if (u_wv_rect_empty(r)) {
			continue;
		}
		struct u_wv_rect left[U_WD_REGION_MAX_RECTS];
		size_t n = 0;
		if (subtract(r, dst->rects, dst->count, left, U_WD_REGION_MAX_RECTS, &n) && n == 0) {
			continue; // already in
		}
		if (dst->count >= U_WD_REGION_MAX_RECTS) {
			dst->count = 1;
			dst->whole = true;
			dst->rects[0] = whole != NULL ? *whole : *r;
			return;
		}
		dst->rects[dst->count++] = *r;
	}
	if (add->whole) {
		dst->whole = true;
	}
}

bool
u_wd_region_debounce_step(struct u_wd_region_debounce *d,
                          const struct u_wd_region *raw,
                          bool immediate,
                          bool hold,
                          uint64_t now_ns,
                          uint64_t dwell_ns,
                          const struct u_wv_rect *whole)
{
	if (!d->init || immediate || u_wd_region_contains(raw, &d->pub)) {
		// First, immediate, or nothing lost: the raw region, at once.
		const bool changed = !d->init || !u_wd_region_equal(&d->pub, raw);
		d->init = true;
		d->pub = *raw;
		d->pending_active = false;
		return changed;
	}
	// Pixels were lost: the dwell runs on this exact raw region, and restarts
	// while a window is moved or sized or when the raw region moves on.
	if (!d->pending_active || hold || !u_wd_region_equal(&d->pending, raw)) {
		d->pending = *raw;
		d->pending_active = true;
		d->since_ns = now_ns;
	}
	if (!hold && now_ns - d->since_ns >= dwell_ns) {
		const bool changed = !u_wd_region_equal(&d->pub, raw);
		d->pub = *raw;
		d->pending_active = false;
		return changed;
	}
	// Still dwelling: keep what was visible, and add what just appeared.
	if (u_wd_region_contains(&d->pub, raw)) {
		return false;
	}
	region_merge(&d->pub, raw, whole);
	return true;
}

/*
 *
 * The desktop.
 *
 */

struct u_weave_desktop *
u_wd_create(uint32_t max_cells)
{
	struct u_weave_desktop *wd = (struct u_weave_desktop *)calloc(1, sizeof(*wd));
	if (wd != NULL) {
		wd->max_cells = max_cells;
	}
	return wd;
}

uint32_t
u_wd_screen_div(uint32_t screen_w, uint32_t screen_h, uint32_t max_cells)
{
	const uint32_t longest = screen_w > screen_h ? screen_w : screen_h;
	if (max_cells == 0 || longest <= max_cells) {
		return 1;
	}
	return (longest + max_cells - 1) / max_cells;
}

void
u_wd_destroy(struct u_weave_desktop **wd_ptr)
{
	if (wd_ptr == NULL || *wd_ptr == NULL) {
		return;
	}
	struct u_weave_desktop *wd = *wd_ptr;
	for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
		u_wsm_screen_fini(&wd->screens[i].mask);
	}
	free(wd);
	*wd_ptr = NULL;
}

static struct u_wd_window *
window_find(struct u_weave_desktop *wd, uint64_t owner)
{
	for (uint32_t i = 0; wd != NULL && owner != 0 && i < U_WD_MAX_WINDOWS; i++) {
		if (wd->windows[i].used && wd->windows[i].owner == owner) {
			return &wd->windows[i];
		}
	}
	return NULL;
}

struct u_wd_screen *
u_wd_screen_find(struct u_weave_desktop *wd, uint64_t screen_id)
{
	for (uint32_t i = 0; wd != NULL && screen_id != 0 && i < U_WD_MAX_SCREENS; i++) {
		if (wd->screens[i].used && wd->screens[i].id == screen_id) {
			return &wd->screens[i];
		}
	}
	return NULL;
}

//! Window @p w has nothing on screen slot @p i any more.
static void
window_leave(struct u_weave_desktop *wd, struct u_wd_window *w, uint32_t i)
{
	u_wsm_screen_remove(&wd->screens[i].mask, w->owner);
	memset(&w->vis[i], 0, sizeof(w->vis[i]));
	memset(&w->cover[i], 0, sizeof(w->cover[i]));
	w->on_screen[i] = 0;
}

static bool
rects_same(const struct u_wv_rect *a, const struct u_wv_rect *b)
{
	return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom;
}

bool
u_wd_set_screens(struct u_weave_desktop *wd, const struct u_wd_screen_in *screens, uint32_t count)
{
	if (wd == NULL) {
		return false;
	}
	if (screens == NULL) {
		count = 0;
	}
	bool changed = false;
	// Gone.
	for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
		struct u_wd_screen *s = &wd->screens[i];
		if (!s->used) {
			continue;
		}
		bool still = false;
		for (uint32_t k = 0; k < count && !still; k++) {
			still = screens[k].id == s->id;
		}
		if (still) {
			continue;
		}
		for (uint32_t w = 0; w < U_WD_MAX_WINDOWS; w++) {
			if (wd->windows[w].used) {
				window_leave(wd, &wd->windows[w], i);
			}
		}
		u_wsm_screen_fini(&s->mask);
		memset(s, 0, sizeof(*s));
		changed = true;
	}
	// New or changed.
	for (uint32_t k = 0; k < count; k++) {
		const struct u_wd_screen_in *in = &screens[k];
		if (in->id == 0 || u_wv_rect_empty(&in->rect)) {
			continue;
		}
		struct u_wd_screen *s = u_wd_screen_find(wd, in->id);
		if (s == NULL) {
			for (uint32_t i = 0; i < U_WD_MAX_SCREENS && s == NULL; i++) {
				if (!wd->screens[i].used) {
					s = &wd->screens[i];
				}
			}
			if (s == NULL) {
				continue; // more screens than slots: a window there reads NO_SCREEN
			}
			memset(s, 0, sizeof(*s));
			s->used = true;
			s->id = in->id;
			changed = true;
		} else if (rects_same(&s->rect, &in->rect) && s->weaves == in->weaves) {
			continue;
		} else {
			changed = true;
		}
		s->rect = in->rect;
		s->weaves = in->weaves;
		const uint32_t sw = (uint32_t)(in->rect.right - in->rect.left);
		const uint32_t sh = (uint32_t)(in->rect.bottom - in->rect.top);
		(void)u_wsm_screen_set_size(&s->mask, sw, sh, u_wd_screen_div(sw, sh, wd->max_cells));
	}
	if (changed) {
		wd->generation++;
	}
	return changed;
}

bool
u_wd_window_add(struct u_weave_desktop *wd, uint64_t owner, uint64_t native)
{
	if (wd == NULL || owner == 0) {
		return false;
	}
	struct u_wd_window *w = window_find(wd, owner);
	for (uint32_t i = 0; i < U_WD_MAX_WINDOWS && w == NULL; i++) {
		if (!wd->windows[i].used) {
			w = &wd->windows[i];
			memset(w, 0, sizeof(*w));
			w->used = true;
			w->owner = owner;
		}
	}
	if (w == NULL) {
		return false;
	}
	w->native = native;
	return true;
}

void
u_wd_window_remove(struct u_weave_desktop *wd, uint64_t owner)
{
	struct u_wd_window *w = window_find(wd, owner);
	if (w == NULL) {
		return;
	}
	for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
		if (wd->screens[i].used) {
			window_leave(wd, w, i);
		}
	}
	w->used = false;
	wd->generation++;
}

static bool
declared_same(const struct u_wd_declared *a, const struct u_wd_declared *b)
{
	if (a->woven != b->woven || a->carry_screen != b->carry_screen || a->area_count != b->area_count ||
	    a->flat_count != b->flat_count || a->sticky_count != b->sticky_count) {
		return false;
	}
	return memcmp(a->areas, b->areas, sizeof(a->areas[0]) * a->area_count) == 0 &&
	       memcmp(a->flat, b->flat, sizeof(a->flat[0]) * a->flat_count) == 0 &&
	       memcmp(a->sticky, b->sticky, sizeof(a->sticky[0]) * a->sticky_count) == 0;
}

bool
u_wd_window_declare(struct u_weave_desktop *wd,
                    uint64_t owner,
                    const struct u_wd_declared *decl,
                    const struct u_wv_rect *client)
{
	struct u_wd_window *w = window_find(wd, owner);
	if (w == NULL || decl == NULL) {
		return false;
	}
	struct u_wd_declared d = *decl;
	d.area_count = d.area_count < U_WSM_MAX_AREAS ? d.area_count : U_WSM_MAX_AREAS;
	d.flat_count = d.flat_count < U_WSM_MAX_FLAT ? d.flat_count : U_WSM_MAX_FLAT;
	d.sticky_count = d.sticky_count < U_WD_MAX_STICKY ? d.sticky_count : U_WD_MAX_STICKY;
	bool changed = !declared_same(&w->decl, &d);
	if (changed) {
		w->decl = d;
	}
	if (client != NULL && w->facts_valid && !rects_same(&w->facts.client, client)) {
		w->facts.client = *client;
		changed = true;
	}
	return changed;
}

void
u_wd_window_set_facts(struct u_weave_desktop *wd, uint64_t owner, const struct u_wd_window_facts *facts)
{
	struct u_wd_window *w = window_find(wd, owner);
	if (w == NULL || facts == NULL) {
		return;
	}
	w->facts = *facts;
	w->facts_valid = true;
}

//! @p r (any px space) moved by (@p dx, @p dy), as a mask rect.
static struct u_wsm_rect
to_wsm(const struct u_wv_rect *r, int64_t dx, int64_t dy)
{
	struct u_wsm_rect o;
	o.x = (int32_t)(r->left + dx);
	o.y = (int32_t)(r->top + dy);
	o.w = r->right - r->left;
	o.h = r->bottom - r->top;
	return o;
}

static struct u_wsm_rect
flat_box(const struct u_wsm_rect *a, const struct u_wsm_rect *b)
{
	const int64_t l = a->x < b->x ? a->x : b->x;
	const int64_t t = a->y < b->y ? a->y : b->y;
	const int64_t ar = (int64_t)a->x + a->w, br = (int64_t)b->x + b->w;
	const int64_t ab = (int64_t)a->y + a->h, bb = (int64_t)b->y + b->h;
	const int64_t r = ar > br ? ar : br;
	const int64_t bo = ab > bb ? ab : bb;
	struct u_wsm_rect o = {(int32_t)l, (int32_t)t, (int32_t)(r - l), (int32_t)(bo - t)};
	return o;
}

//! Pixels in the box of @p a and @p b that are in neither. Overlap makes it smaller, never wrong.
static int64_t
flat_extra(const struct u_wsm_rect *a, const struct u_wsm_rect *b)
{
	const struct u_wsm_rect u = flat_box(a, b);
	return (int64_t)u.w * u.h - (int64_t)a->w * a->h - (int64_t)b->w * b->h;
}

void
u_wd_flat_add(struct u_wsm_rect *list, uint32_t *count, uint32_t cap, const struct u_wsm_rect *r)
{
	if (list == NULL || count == NULL || r == NULL || cap == 0 || r->w <= 0 || r->h <= 0) {
		return;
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
			const int64_t e = flat_extra(&list[i], j < cap ? &list[j] : r);
			if (e < best) {
				best = e;
				bi = i;
				bj = j;
			}
		}
	}
	if (bj < cap) {
		list[bi] = flat_box(&list[bi], &list[bj]);
		list[bj] = *r;
	} else {
		list[bi] = flat_box(&list[bi], r);
	}
}

/*!
 * Judge window @p w. @p occ: what is above it and can hide it, desktop px.
 * @return the verdict.
 */
static enum u_wd_verdict
window_step(struct u_weave_desktop *wd,
            struct u_wd_window *w,
            const struct u_wv_rect *occ,
            size_t occ_count,
            bool hold,
            uint64_t now_ns,
            uint64_t dwell_ns)
{
	const struct u_wd_window_facts *f = &w->facts;
	if (!f->exists) {
		// Gone: in no mask. Its submits say FLAT_GONE themselves.
		for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
			if (wd->screens[i].used) {
				window_leave(wd, w, i);
			}
		}
		return U_WD_UNKNOWN;
	}
	const bool off = !f->shown || f->minimized || f->cloaked; // hidden at once, everywhere
	const struct u_wv_rect client = f->client;
	const int64_t cw = (int64_t)client.right - client.left, ch = (int64_t)client.bottom - client.top;

	bool part_weaves = false, seen = false;
	for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
		struct u_wd_screen *s = &wd->screens[i];
		if (!s->used) {
			continue;
		}
		const struct u_wv_rect part = u_wv_rect_intersect(&client, &s->rect);
		if (u_wv_rect_empty(&part) || !s->weaves) {
			window_leave(wd, w, i);
			continue;
		}
		part_weaves = true;
		if (w->on_screen[i] != s->id) {
			memset(&w->vis[i], 0, sizeof(w->vis[i]));
			memset(&w->cover[i], 0, sizeof(w->cover[i]));
			w->on_screen[i] = s->id;
		}

		// The part nothing covers, and whether that is more than a sliver.
		struct u_wd_region raw;
		memset(&raw, 0, sizeof(raw));
		bool mostly = true;
		if (!off) {
			(void)u_wd_region_compute(&part, occ, occ_count, &raw);
			mostly = !raw.whole && u_wd_region_area(&raw) < u_wv_min_visible_area(rect_area(&part));
		}
		const bool hidden = u_wv_debounce_step(&w->cover[i], mostly, off, hold, now_ns, dwell_ns);
		// Kept in WINDOW px: a window that moves with nothing over it does not change.
		struct u_wv_rect part_win = part;
		part_win.left -= client.left;
		part_win.right -= client.left;
		part_win.top -= client.top;
		part_win.bottom -= client.top;
		u_wd_region_translate(&raw, -client.left, -client.top);
		(void)u_wd_region_debounce_step(&w->vis[i], &raw, off, hold, now_ns, dwell_ns, &part_win);
		if (!hidden) {
			seen = true;
		}
		if (hidden || !w->decl.woven || w->decl.area_count == 0) {
			u_wsm_screen_remove(&s->mask, w->owner);
			continue;
		}

		// Its areas on this screen: clipped to the window, in screen px.
		static const struct u_wsm_window zero;
		struct u_wsm_window win = zero;
		const int64_t dx = (int64_t)client.left - s->rect.left, dy = (int64_t)client.top - s->rect.top;
		for (uint32_t k = 0; k < w->decl.area_count; k++) {
			const struct u_wsm_rect *a = &w->decl.areas[k];
			int64_t l = a->x, t = a->y, r = (int64_t)a->x + a->w, b = (int64_t)a->y + a->h;
			l = l < 0 ? 0 : l;
			t = t < 0 ? 0 : t;
			r = r > cw ? cw : r;
			b = b > ch ? ch : b;
			if (r <= l || b <= t) {
				continue;
			}
			const struct u_wv_rect c = {(int32_t)l, (int32_t)t, (int32_t)r, (int32_t)b};
			win.areas[win.area_count++] = to_wsm(&c, dx, dy);
		}
		// 2D areas only ever take from this window's own 3D areas (the raster
		// works per window), so one window's 2D area never flattens a neighbour.
		// The submit's and the latched ones share one list: over its limit
		// they are merged, never dropped (u_wd_flat_add).
		for (uint32_t k = 0; k < w->decl.flat_count; k++) {
			const struct u_wsm_rect *a = &w->decl.flat[k];
			const struct u_wv_rect c = {a->x, a->y, a->x + a->w, a->y + a->h};
			const struct u_wsm_rect f = to_wsm(&c, dx, dy);
			u_wd_flat_add(win.flat, &win.flat_count, U_WSM_MAX_FLAT, &f);
		}
		for (uint32_t k = 0; k < w->decl.sticky_count; k++) {
			const struct u_wsm_rect f =
			    to_wsm(&w->decl.sticky[k], -(int64_t)s->rect.left, -(int64_t)s->rect.top);
			u_wd_flat_add(win.flat, &win.flat_count, U_WSM_MAX_FLAT, &f);
		}
		const struct u_wd_region *pub = &w->vis[i].pub;
		win.visible_known = !pub->whole;
		for (uint32_t k = 0; win.visible_known && k < pub->count && k < U_WSM_MAX_VISIBLE; k++) {
			win.visible[win.visible_count++] = to_wsm(&pub->rects[k], dx, dy);
		}
		(void)u_wsm_screen_set(&s->mask, w->owner, &win, w->decl.carry_screen == s->id, (int64_t)now_ns);
	}
	if (!part_weaves) {
		return U_WD_NO_SCREEN;
	}
	return seen ? U_WD_VISIBLE : U_WD_HIDDEN;
}

uint64_t
u_wd_screen_carrier(struct u_weave_desktop *wd, uint64_t screen_id)
{
	struct u_wd_screen *s = u_wd_screen_find(wd, screen_id);
	// Windows leave the table when they go, so nothing in it is ever stale.
	return s != NULL ? u_wsm_screen_elect(&s->mask, 0, INT64_MAX) : 0;
}

bool
u_wd_step(struct u_weave_desktop *wd,
          const struct u_wd_stack_entry *stack,
          size_t stack_count,
          bool stack_known,
          bool hold,
          uint64_t now_ns,
          uint64_t dwell_ns)
{
	if (wd == NULL) {
		return false;
	}
	if (stack == NULL || !stack_known) {
		stack_count = 0;
	}
	uint64_t seq[U_WD_MAX_SCREENS], carrier[U_WD_MAX_SCREENS];
	for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
		seq[i] = wd->screens[i].mask.seq;
		carrier[i] = wd->screens[i].used ? u_wd_screen_carrier(wd, wd->screens[i].id) : 0;
	}

	bool changed = false;
	struct u_wv_rect *occ_storage = wd->occ_scratch;
	for (uint32_t wi = 0; wi < U_WD_MAX_WINDOWS; wi++) {
		struct u_wd_window *w = &wd->windows[wi];
		if (!w->used || !w->facts_valid) {
			continue;
		}
		// What is above it. Its own family (the windows it owns, or that share
		// its owner: menus, popups, dialogs) is the caller's to declare as 2D.
		size_t n = 0, at = stack_count;
		for (size_t k = 0; k < stack_count; k++) {
			if (stack[k].id == w->facts.root) {
				at = k;
				break;
			}
		}
		if (at < stack_count) {
			const uint64_t family = stack[at].owner_root;
			for (size_t k = 0; k < at && n < U_WD_MAX_STACK; k++) {
				if (!stack[k].occludes || stack[k].owner_root == family || stack[k].id == family) {
					continue;
				}
				const struct u_wv_rect x = u_wv_rect_intersect(&stack[k].bounds, &w->facts.client);
				if (!u_wv_rect_empty(&x)) {
					occ_storage[n++] = x;
				}
			}
		}
		const enum u_wd_verdict v = window_step(wd, w, occ_storage, n, hold, now_ns, dwell_ns);
		if (v != w->verdict) {
			w->verdict = v;
			changed = true;
		}
	}

	for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
		if (wd->screens[i].mask.seq != seq[i] ||
		    (wd->screens[i].used ? u_wd_screen_carrier(wd, wd->screens[i].id) : 0) != carrier[i]) {
			changed = true;
		}
	}
	if (changed) {
		wd->generation++;
	}
	return changed;
}

uint64_t
u_wd_deadline(const struct u_weave_desktop *wd, uint64_t dwell_ns)
{
	uint64_t best = 0;
	for (uint32_t wi = 0; wd != NULL && wi < U_WD_MAX_WINDOWS; wi++) {
		const struct u_wd_window *w = &wd->windows[wi];
		if (!w->used) {
			continue;
		}
		for (uint32_t i = 0; i < U_WD_MAX_SCREENS; i++) {
			if (w->on_screen[i] == 0) {
				continue;
			}
			const uint64_t a = u_wv_debounce_deadline(&w->cover[i], dwell_ns);
			const uint64_t b = w->vis[i].pending_active ? w->vis[i].since_ns + dwell_ns : 0;
			if (a != 0 && (best == 0 || a < best)) {
				best = a;
			}
			if (b != 0 && (best == 0 || b < best)) {
				best = b;
			}
		}
	}
	return best;
}

enum u_wd_verdict
u_wd_window_verdict(const struct u_weave_desktop *wd, uint64_t owner)
{
	for (uint32_t i = 0; wd != NULL && owner != 0 && i < U_WD_MAX_WINDOWS; i++) {
		if (wd->windows[i].used && wd->windows[i].owner == owner) {
			return wd->windows[i].verdict;
		}
	}
	return U_WD_UNKNOWN;
}

bool
u_wd_window_contributes(const struct u_weave_desktop *wd, uint64_t owner, uint64_t screen_id)
{
	for (uint32_t i = 0; wd != NULL && screen_id != 0 && i < U_WD_MAX_SCREENS; i++) {
		if (wd->screens[i].used && wd->screens[i].id == screen_id) {
			return u_wsm_screen_contributes(&wd->screens[i].mask, owner);
		}
	}
	return false;
}
