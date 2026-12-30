// Copyright 2026, DisplayXR contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The `[weave_mask]` diagnostic line: what a screen's published mask
 *         holds, as rects in screen pixels (ADR-067 R4).
 *
 * A test driver cannot read a display processor's mask texture. With
 * `DXR_WEAVE_MASK_LOG=1` the D3D11 service writes one line when the mask it
 * hands over changes:
 *
 *     [weave_mask] seq=7 screen=0,0,3840,2160 cell=15 3d=0,0,1920,1080@0x1a2b3c;1920,0,1920,540@0x4d5e6f
 * flat=1920,540,1920,540 writer=0x1a2b3c
 *
 * - `3d`: the cells that are 3D, as rects, each with the OS window whose
 *   client area it lies in (`@none`: in no woven window's, which would be a
 *   fault; `@more`: there are more than COMP_WEAVE_MASK_LOG_WINDOWS woven
 *   windows and these lie in the ones not named); `-` = none. A window that is woven but has no rect here has no 3D
 *   cell in the mask. Where two windows overlap, the cells go to the one
 *   listed first.
 * - `flat`: the cells that are not 3D inside the bounding box of the 3D ones
 *   (a declared 2D area, a covered part, the gap between two windows); `-` =
 *   none. Outside that box everything is 2D and is not listed.
 * - Rects are x,y,w,h in desktop pixels, cut from the mask's cells, so their
 *   edges are multiples of `cell` from the screen's corner. A window's 3D list
 *   holds at most COMP_WEAVE_MASK_LOG_RECTS_PER_WINDOW rects and the `flat`
 *   list COMP_WEAVE_MASK_LOG_RECTS; `+N@window` or `;+N` says N more were left
 *   out (`+many` when even the count is not known).
 * - `writer`: the OS window whose display processor holds the mask; `none` =
 *   no display processor holds it.
 *
 * The lists are read from the mask's bytes, the ones that are uploaded, not
 * from what the windows declared. Pure: no device, no OS call.
 * @ingroup comp_d3d11_service
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Rects in the `flat` list of a line.
#define COMP_WEAVE_MASK_LOG_RECTS 12
//! 3D rects per window in a line.
#define COMP_WEAVE_MASK_LOG_RECTS_PER_WINDOW 4
//! Windows a line names.
#define COMP_WEAVE_MASK_LOG_WINDOWS 12
//! Rects the reader follows at once; more than this and the count is not exact.
#define COMP_WEAVE_MASK_LOG_WORK 96
//! A line fits in this, and this fits in one log message.
#define COMP_WEAVE_MASK_LOG_LINE 2560
//! At most one line per this: four per second during a drag.
#define COMP_WEAVE_MASK_LOG_MIN_NS (250LL * 1000LL * 1000LL)

struct comp_weave_mask_log_rect
{
	int32_t x, y, w, h;
};

struct comp_weave_mask_log_rects
{
	struct comp_weave_mask_log_rect r[COMP_WEAVE_MASK_LOG_WORK]; //!< cells
	uint32_t count;
	uint32_t more; //!< rects that found no room; at least this many when !exact
	bool exact;
};

//! A woven window: its OS window and client area, desktop px.
struct comp_weave_mask_log_win
{
	uint64_t id;
	int32_t x, y;
	uint32_t w, h;
};

struct comp_weave_mask_log_in
{
	const uint8_t *mask;                        //!< mask_w x mask_h, row-major, non-zero = 3D; NULL = no mask
	uint32_t mask_w, mask_h;                    //!< cells
	uint32_t cell;                              //!< pixels per cell
	int32_t screen_x, screen_y;                 //!< the screen, desktop px
	uint32_t screen_w, screen_h;                //!< px
	uint64_t seq;                               //!< the mask's content generation
	uint64_t writer;                            //!< the OS window; 0 = none
	const struct comp_weave_mask_log_win *wins; //!< the woven windows
	uint32_t win_count;
	uint8_t *scratch; //!< mask_w x mask_h bytes of work space (not NULL when mask is not)
};

/*!
 * May a line be written now? @p last_ns: when the last one was (0 = never).
 * The caller writes a line when the state differs from the one it last wrote
 * and this says yes, and otherwise comes back at @p last_ns +
 * COMP_WEAVE_MASK_LOG_MIN_NS: so the last state is always written.
 */
static inline bool
comp_weave_mask_log_due(int64_t last_ns, int64_t now_ns)
{
	return last_ns == 0 || now_ns - last_ns >= COMP_WEAVE_MASK_LOG_MIN_NS;
}

/*!
 * The cells of [x0,x1) x [y0,y1) whose "is 3D" equals @p want, as rects: runs
 * of each row, joined downward while the run is the same. Cells, not pixels.
 */
static inline void
comp_weave_mask_log_read(const uint8_t *mask,
                         uint32_t mask_w,
                         uint32_t x0,
                         uint32_t y0,
                         uint32_t x1,
                         uint32_t y1,
                         bool want,
                         struct comp_weave_mask_log_rects *out)
{
	out->count = 0;
	out->more = 0;
	out->exact = true;
	for (uint32_t y = y0; y < y1; y++) {
		const uint8_t *row = mask + (size_t)y * mask_w;
		uint32_t x = x0;
		while (x < x1) {
			if ((row[x] != 0) != want) {
				x++;
				continue;
			}
			uint32_t e = x;
			while (e < x1 && (row[e] != 0) == want) {
				e++;
			}
			bool joined = false;
			for (uint32_t k = 0; k < out->count; k++) {
				struct comp_weave_mask_log_rect *r = &out->r[k];
				if (r->x == (int32_t)x && r->w == (int32_t)(e - x) && r->y + r->h == (int32_t)y) {
					r->h++;
					joined = true;
					break;
				}
			}
			if (!joined) {
				if (out->count < COMP_WEAVE_MASK_LOG_WORK) {
					struct comp_weave_mask_log_rect n = {(int32_t)x, (int32_t)y, (int32_t)(e - x),
					                                     1};
					out->r[out->count++] = n;
				} else {
					out->more++; // its later rows count again: not exact
					out->exact = false;
				}
			}
			x = e;
		}
	}
}

//! Append to @p buf at @p *at; never past @p cap, always terminated.
static inline void
comp_weave_mask_log_put(
    char *buf, size_t cap, size_t *at, const char *fmt, long long a, long long b, long long c, long long d)
{
	if (*at >= cap) {
		return;
	}
	const int n = snprintf(buf + *at, cap - *at, fmt, a, b, c, d);
	if (n > 0) {
		*at += (size_t)n < cap - *at ? (size_t)n : cap - *at - 1;
	}
}

static inline void
comp_weave_mask_log_puts(char *buf, size_t cap, size_t *at, const char *str)
{
	if (*at >= cap) {
		return;
	}
	const int n = snprintf(buf + *at, cap - *at, "%s", str);
	if (n > 0) {
		*at += (size_t)n < cap - *at ? (size_t)n : cap - *at - 1;
	}
}

/*!
 * Append up to @p max of @p rs as pixel rects. @p tag: appended to each (may
 * be ""). @p any: is something in the list already (a `;` goes first).
 */
static inline void
comp_weave_mask_log_list(char *buf,
                         size_t cap,
                         size_t *at,
                         const struct comp_weave_mask_log_in *in,
                         const struct comp_weave_mask_log_rects *rs,
                         uint32_t max,
                         const char *tag,
                         bool *any)
{
	const int64_t right = (int64_t)in->screen_x + in->screen_w, bottom = (int64_t)in->screen_y + in->screen_h;
	for (uint32_t k = 0; k < rs->count && k < max; k++) {
		const struct comp_weave_mask_log_rect *r = &rs->r[k];
		const int64_t x = (int64_t)in->screen_x + (int64_t)r->x * in->cell;
		const int64_t y = (int64_t)in->screen_y + (int64_t)r->y * in->cell;
		int64_t xe = x + (int64_t)r->w * in->cell, ye = y + (int64_t)r->h * in->cell;
		xe = xe > right ? right : xe; // the last cell of a row or column can be cut by the screen's edge
		ye = ye > bottom ? bottom : ye;
		comp_weave_mask_log_put(buf, cap, at, *any ? ";%lld,%lld,%lld,%lld" : "%lld,%lld,%lld,%lld", x, y,
		                        xe - x, ye - y);
		comp_weave_mask_log_puts(buf, cap, at, tag);
		*any = true;
	}
	const uint32_t shown = rs->count < max ? rs->count : max;
	const uint32_t left = rs->count - shown + rs->more;
	if (!rs->exact) {
		comp_weave_mask_log_put(buf, cap, at, ";+many", 0, 0, 0, 0);
		comp_weave_mask_log_puts(buf, cap, at, tag);
	} else if (left > 0) {
		comp_weave_mask_log_put(buf, cap, at, ";+%lld", left, 0, 0, 0);
		comp_weave_mask_log_puts(buf, cap, at, tag);
	}
}

//! The cell range [*c0,*c1) that pixels [p, p + len) of the screen touch, within [0, cells).
static inline void
comp_weave_mask_log_cells(
    int64_t p, int64_t len, int64_t screen_p, uint32_t cell, uint32_t cells, uint32_t *c0, uint32_t *c1)
{
	int64_t a = p - screen_p, b = p + len - screen_p;
	a = a < 0 ? 0 : a;
	b = b < 0 ? 0 : b;
	int64_t ca = a / cell, cb = (b + cell - 1) / cell;
	ca = ca > cells ? cells : ca;
	cb = cb > cells ? cells : cb;
	*c0 = (uint32_t)ca;
	*c1 = (uint32_t)(cb > ca ? cb : ca);
}

/*!
 * Write the line into @p buf (terminated, never past @p cap).
 * @p work: scratch, so that nothing large is on the stack.
 */
static inline void
comp_weave_mask_log_format(char *buf,
                           size_t cap,
                           const struct comp_weave_mask_log_in *in,
                           struct comp_weave_mask_log_rects *work)
{
	size_t at = 0;
	if (cap == 0) {
		return;
	}
	buf[0] = '\0';
	comp_weave_mask_log_put(buf, cap, &at, "[weave_mask] seq=%lld screen=%lld,%lld,", (long long)in->seq,
	                        in->screen_x, in->screen_y, 0);
	comp_weave_mask_log_put(buf, cap, &at, "%lld,%lld cell=%lld 3d=", in->screen_w, in->screen_h, in->cell, 0);

	// The bounding box of the 3D cells.
	uint32_t bx0 = UINT32_MAX, by0 = UINT32_MAX, bx1 = 0, by1 = 0;
	const bool usable = in->mask != NULL && in->scratch != NULL && in->cell != 0;
	for (uint32_t y = 0; usable && y < in->mask_h; y++) {
		const uint8_t *row = in->mask + (size_t)y * in->mask_w;
		for (uint32_t x = 0; x < in->mask_w; x++) {
			if (row[x] != 0) {
				bx0 = x < bx0 ? x : bx0;
				bx1 = x + 1 > bx1 ? x + 1 : bx1;
				by0 = y < by0 ? y : by0;
				by1 = y + 1;
			}
		}
	}
	if (bx1 == 0) {
		comp_weave_mask_log_put(buf, cap, &at, "- flat=-", 0, 0, 0, 0);
	} else {
		// Window by window; what a window's cells gave is taken out, so the
		// rest shows what lies in no window.
		const size_t n = (size_t)in->mask_w * in->mask_h;
		for (size_t i = 0; i < n; i++) {
			in->scratch[i] = in->mask[i];
		}
		bool any = false;
		for (uint32_t k = 0; in->wins != NULL && k < in->win_count && k < COMP_WEAVE_MASK_LOG_WINDOWS; k++) {
			const struct comp_weave_mask_log_win *w = &in->wins[k];
			uint32_t x0, x1, y0, y1;
			comp_weave_mask_log_cells(w->x, w->w, in->screen_x, in->cell, in->mask_w, &x0, &x1);
			comp_weave_mask_log_cells(w->y, w->h, in->screen_y, in->cell, in->mask_h, &y0, &y1);
			comp_weave_mask_log_read(in->scratch, in->mask_w, x0, y0, x1, y1, true, work);
			char tag[32];
			snprintf(tag, sizeof(tag), "@0x%llx", (unsigned long long)w->id);
			comp_weave_mask_log_list(buf, cap, &at, in, work, COMP_WEAVE_MASK_LOG_RECTS_PER_WINDOW, tag,
			                         &any);
			for (uint32_t y = y0; y < y1; y++) {
				for (uint32_t x = x0; x < x1; x++) {
					in->scratch[(size_t)y * in->mask_w + x] = 0;
				}
			}
		}
		comp_weave_mask_log_read(in->scratch, in->mask_w, bx0, by0, bx1, by1, true, work);
		comp_weave_mask_log_list(buf, cap, &at, in, work, COMP_WEAVE_MASK_LOG_RECTS_PER_WINDOW,
		                         in->win_count > COMP_WEAVE_MASK_LOG_WINDOWS ? "@more" : "@none", &any);

		comp_weave_mask_log_put(buf, cap, &at, " flat=", 0, 0, 0, 0);
		comp_weave_mask_log_read(in->mask, in->mask_w, bx0, by0, bx1, by1, false, work);
		any = false;
		comp_weave_mask_log_list(buf, cap, &at, in, work, COMP_WEAVE_MASK_LOG_RECTS, "", &any);
		if (!any) {
			comp_weave_mask_log_put(buf, cap, &at, "-", 0, 0, 0, 0);
		}
	}
	if (in->writer != 0) {
		comp_weave_mask_log_put(buf, cap, &at, " writer=0x%llx", (long long)in->writer, 0, 0, 0);
	} else {
		comp_weave_mask_log_put(buf, cap, &at, " writer=none", 0, 0, 0, 0);
	}
}

#ifdef __cplusplus
}
#endif
