// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The screen's 3D-area mask for several woven windows: see the header.
 * @ingroup aux_util
 */

#include "util/u_weave_screen_mask.h"

#include <stdlib.h>
#include <string.h>

bool
u_wsm_mask_dims(uint32_t screen_w, uint32_t screen_h, uint32_t div, uint32_t *out_w, uint32_t *out_h)
{
	if (screen_w == 0 || screen_h == 0 || div == 0) {
		return false;
	}
	*out_w = (screen_w + div - 1) / div;
	*out_h = (screen_h + div - 1) / div;
	return true;
}

/*!
 * The cells of @p r, clipped to the screen. @p outer: every cell it touches;
 * else only the cells it covers completely. false = none.
 */
static bool
rect_cells(const struct u_wsm_rect *r,
           uint32_t screen_w,
           uint32_t screen_h,
           uint32_t div,
           bool outer,
           uint32_t *x0,
           uint32_t *y0,
           uint32_t *x1,
           uint32_t *y1)
{
	if (r->w <= 0 || r->h <= 0) {
		return false;
	}
	// 64-bit: x + w of a hostile rect must not wrap.
	int64_t l = r->x, t = r->y;
	int64_t rr = (int64_t)r->x + r->w, b = (int64_t)r->y + r->h;
	l = l < 0 ? 0 : l;
	t = t < 0 ? 0 : t;
	rr = rr > (int64_t)screen_w ? (int64_t)screen_w : rr;
	b = b > (int64_t)screen_h ? (int64_t)screen_h : b;
	if (l >= rr || t >= b) {
		return false;
	}
	const int64_t d = div;
	int64_t cx0, cy0, cx1, cy1;
	if (outer) {
		cx0 = l / d;
		cy0 = t / d;
		cx1 = (rr + d - 1) / d;
		cy1 = (b + d - 1) / d;
	} else {
		cx0 = (l + d - 1) / d;
		cy0 = (t + d - 1) / d;
		// The last cell of a row / column may be cut by the screen edge: it is
		// covered completely when the rect reaches that edge.
		cx1 = rr == (int64_t)screen_w ? (rr + d - 1) / d : rr / d;
		cy1 = b == (int64_t)screen_h ? (b + d - 1) / d : b / d;
	}
	if (cx0 >= cx1 || cy0 >= cy1) {
		return false;
	}
	*x0 = (uint32_t)cx0;
	*y0 = (uint32_t)cy0;
	*x1 = (uint32_t)cx1;
	*y1 = (uint32_t)cy1;
	return true;
}

static void
fill_rects(uint8_t *buf,
           uint32_t mask_w,
           const struct u_wsm_rect *rects,
           uint32_t count,
           uint32_t screen_w,
           uint32_t screen_h,
           uint32_t div,
           bool outer,
           uint8_t value)
{
	for (uint32_t i = 0; i < count; i++) {
		uint32_t x0, y0, x1, y1;
		if (!rect_cells(&rects[i], screen_w, screen_h, div, outer, &x0, &y0, &x1, &y1)) {
			continue;
		}
		for (uint32_t y = y0; y < y1; y++) {
			memset(buf + (size_t)y * mask_w + x0, value, x1 - x0);
		}
	}
}

bool
u_wsm_raster_window(
    const struct u_wsm_window *win, uint32_t screen_w, uint32_t screen_h, uint32_t div, uint8_t *out, uint8_t *scratch)
{
	uint32_t mw = 0, mh = 0;
	if (win == NULL || out == NULL || scratch == NULL || !u_wsm_mask_dims(screen_w, screen_h, div, &mw, &mh)) {
		return false;
	}
	const size_t n = (size_t)mw * mh;
	memset(out, 0, n);
	const uint32_t areas = win->area_count < U_WSM_MAX_AREAS ? win->area_count : U_WSM_MAX_AREAS;
	const uint32_t flats = win->flat_count < U_WSM_MAX_FLAT ? win->flat_count : U_WSM_MAX_FLAT;
	const uint32_t vis = win->visible_count < U_WSM_MAX_VISIBLE ? win->visible_count : U_WSM_MAX_VISIBLE;
	if (areas == 0 || (win->visible_known && vis == 0)) {
		return false;
	}
	fill_rects(out, mw, win->areas, areas, screen_w, screen_h, div, true, 255);
	fill_rects(out, mw, win->flat, flats, screen_w, screen_h, div, false, 0);
	if (win->visible_known) {
		memset(scratch, 0, n);
		fill_rects(scratch, mw, win->visible, vis, screen_w, screen_h, div, true, 255);
		for (size_t i = 0; i < n; i++) {
			out[i] &= scratch[i];
		}
	}
	return memchr(out, 255, n) != NULL;
}

bool
u_wsm_raster(const struct u_wsm_window *const *wins,
             uint32_t count,
             uint32_t screen_w,
             uint32_t screen_h,
             uint32_t div,
             uint8_t *mask,
             uint8_t *tmp_a,
             uint8_t *tmp_b,
             bool *out_contributes)
{
	uint32_t mw = 0, mh = 0;
	if (mask == NULL || tmp_a == NULL || tmp_b == NULL || !u_wsm_mask_dims(screen_w, screen_h, div, &mw, &mh)) {
		return false;
	}
	const size_t n = (size_t)mw * mh;
	memset(mask, 0, n);
	bool any = false;
	for (uint32_t w = 0; w < count; w++) {
		const bool set = wins != NULL && wins[w] != NULL &&
		                 u_wsm_raster_window(wins[w], screen_w, screen_h, div, tmp_a, tmp_b);
		if (out_contributes != NULL) {
			out_contributes[w] = set;
		}
		if (!set) {
			continue;
		}
		any = true;
		for (size_t i = 0; i < n; i++) {
			mask[i] |= tmp_a[i];
		}
	}
	return any;
}

uint64_t
u_wsm_hash(const uint8_t *bytes, size_t count)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (size_t i = 0; bytes != NULL && i < count; i++) {
		h ^= bytes[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

static bool
rects_equal(const struct u_wsm_rect *a, const struct u_wsm_rect *b, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		if (a[i].x != b[i].x || a[i].y != b[i].y || a[i].w != b[i].w || a[i].h != b[i].h) {
			return false;
		}
	}
	return true;
}

bool
u_wsm_window_equal(const struct u_wsm_window *a, const struct u_wsm_window *b)
{
	if (a == NULL || b == NULL) {
		return a == b;
	}
	if (a->area_count != b->area_count || a->flat_count != b->flat_count || a->visible_known != b->visible_known ||
	    a->area_count > U_WSM_MAX_AREAS || a->flat_count > U_WSM_MAX_FLAT) {
		return false;
	}
	if (!rects_equal(a->areas, b->areas, a->area_count) || !rects_equal(a->flat, b->flat, a->flat_count)) {
		return false;
	}
	if (!a->visible_known) {
		return true;
	}
	return a->visible_count == b->visible_count && a->visible_count <= U_WSM_MAX_VISIBLE &&
	       rects_equal(a->visible, b->visible, a->visible_count);
}

/*
 *
 * One screen.
 *
 */

static void
screen_raster(struct u_wsm_screen *s)
{
	if (s->mask == NULL) {
		return;
	}
	const struct u_wsm_window *wins[U_WSM_MAX_ENTRIES];
	uint32_t slot[U_WSM_MAX_ENTRIES];
	bool contributes[U_WSM_MAX_ENTRIES];
	uint32_t count = 0;
	for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES; i++) {
		s->entries[i].contributes = false;
		if (s->entries[i].used) {
			wins[count] = &s->entries[i].win;
			slot[count] = i;
			count++;
		}
	}
	s->any = u_wsm_raster((const struct u_wsm_window *const *)wins, count, s->screen_w, s->screen_h, s->div,
	                      s->mask, s->tmp_a, s->tmp_b, contributes);
	for (uint32_t i = 0; i < count; i++) {
		s->entries[slot[i]].contributes = contributes[i];
	}
	const uint64_t hash = u_wsm_hash(s->mask, (size_t)s->mask_w * s->mask_h);
	if (hash != s->hash || s->seq == 0) {
		s->hash = hash;
		s->seq++;
	}
}

bool
u_wsm_screen_set_size(struct u_wsm_screen *s, uint32_t screen_w, uint32_t screen_h, uint32_t div)
{
	if (s == NULL) {
		return false;
	}
	if (s->mask != NULL && s->screen_w == screen_w && s->screen_h == screen_h && s->div == div) {
		return true;
	}
	uint32_t mw = 0, mh = 0;
	free(s->mask);
	free(s->tmp_a);
	free(s->tmp_b);
	s->mask = s->tmp_a = s->tmp_b = NULL;
	s->mask_w = s->mask_h = 0;
	s->any = false;
	if (!u_wsm_mask_dims(screen_w, screen_h, div, &mw, &mh)) {
		return false;
	}
	const size_t n = (size_t)mw * mh;
	s->mask = (uint8_t *)calloc(n, 1);
	s->tmp_a = (uint8_t *)malloc(n);
	s->tmp_b = (uint8_t *)malloc(n);
	if (s->mask == NULL || s->tmp_a == NULL || s->tmp_b == NULL) {
		free(s->mask);
		free(s->tmp_a);
		free(s->tmp_b);
		s->mask = s->tmp_a = s->tmp_b = NULL;
		return false;
	}
	s->screen_w = screen_w;
	s->screen_h = screen_h;
	s->div = div;
	s->mask_w = mw;
	s->mask_h = mh;
	// Another size is another mask, whatever its hash: the generation moves.
	s->hash = 0;
	const uint64_t before = s->seq;
	screen_raster(s);
	if (s->seq == before) {
		s->seq++;
	}
	return true;
}

void
u_wsm_screen_fini(struct u_wsm_screen *s)
{
	if (s == NULL) {
		return;
	}
	free(s->mask);
	free(s->tmp_a);
	free(s->tmp_b);
	memset(s, 0, sizeof(*s));
}

static struct u_wsm_entry *
screen_find(struct u_wsm_screen *s, uint64_t owner)
{
	for (uint32_t i = 0; owner != 0 && i < U_WSM_MAX_ENTRIES; i++) {
		if (s->entries[i].used && s->entries[i].owner == owner) {
			return &s->entries[i];
		}
	}
	return NULL;
}

bool
u_wsm_screen_set(struct u_wsm_screen *s, uint64_t owner, const struct u_wsm_window *win, bool can_carry, int64_t now_ns)
{
	if (s == NULL || s->mask == NULL || owner == 0 || win == NULL) {
		return false;
	}
	struct u_wsm_entry *e = screen_find(s, owner);
	bool changed = false;
	if (e == NULL) {
		for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES && e == NULL; i++) {
			if (!s->entries[i].used) {
				e = &s->entries[i];
			}
		}
		if (e == NULL) {
			return false;
		}
		memset(e, 0, sizeof(*e));
		e->used = true;
		e->owner = owner;
		changed = true;
	} else {
		changed = !u_wsm_window_equal(&e->win, win);
	}
	e->can_carry = can_carry;
	e->touch_ns = now_ns;
	if (changed) {
		e->win = *win;
		screen_raster(s);
	}
	return true;
}

void
u_wsm_screen_remove(struct u_wsm_screen *s, uint64_t owner)
{
	if (s == NULL) {
		return;
	}
	struct u_wsm_entry *e = screen_find(s, owner);
	if (e == NULL) {
		return;
	}
	e->used = false;
	if (s->carrier == owner) {
		s->carrier = 0;
	}
	screen_raster(s);
}

uint64_t
u_wsm_screen_elect(struct u_wsm_screen *s, int64_t now_ns, int64_t stale_ns)
{
	if (s == NULL) {
		return 0;
	}
	const struct u_wsm_entry *cur = screen_find(s, s->carrier);
	if (cur != NULL && cur->can_carry && now_ns - cur->touch_ns <= stale_ns) {
		return s->carrier;
	}
	uint64_t best = 0;
	for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES; i++) {
		const struct u_wsm_entry *e = &s->entries[i];
		if (!e->used || !e->can_carry || now_ns - e->touch_ns > stale_ns) {
			continue;
		}
		if (best == 0 || e->owner < best) {
			best = e->owner;
		}
	}
	s->carrier = best;
	return best;
}

bool
u_wsm_screen_contributes(const struct u_wsm_screen *s, uint64_t owner)
{
	for (uint32_t i = 0; s != NULL && owner != 0 && i < U_WSM_MAX_ENTRIES; i++) {
		if (s->entries[i].used && s->entries[i].owner == owner) {
			return s->entries[i].contributes;
		}
	}
	return false;
}
