// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which part of each woven window can be seen, on which screen, and the
 *         one 3D-area mask per screen that follows from it (ADR-067 R4, ADR-062
 *         D5, ADR-027 Decision 6): pure logic, no graphics API and no OS call.
 * @ingroup aux_util
 *
 * The platform hands in three things: the screens, the desktop's top-level
 * windows in stacking order (@ref u_wd_stack_entry), and for every woven
 * window where it is and what it last declared. @ref u_wd_step turns them into
 *
 *  - per window and screen, the part no other window covers, with the ADR-062
 *    timing (seen again at once; covered after the dwell, never while a window
 *    is being moved or sized);
 *  - per window, a verdict a submit reads BEFORE any GPU work: visible, hidden
 *    (nothing of it can be seen on a screen that weaves), or on no such screen;
 *  - per screen, one mask (@ref u_wsm_screen): the union of the visible 3D
 *    areas of every window there, with one content generation and one writer.
 *
 * Nothing here knows what a lens can do, and nothing reduces a mask to a
 * yes / no. Not thread-safe: the caller locks.
 *
 * What covers a window: every entry above it in the stack that the platform
 * marked as occluding, except windows it owns itself (its menus and popups:
 * the caller declares those as 2D areas, they are not counted a second time).
 * A window of the same application that is not owned by the target, such as a
 * second browser window, covers like any other.
 *
 * The region and dwell code follows draft #2683 (u_wv_region_*), kept under
 * its own names so that either can change without the other.
 *
 * Tested by tests_aux_weave_desktop.
 */

#pragma once

#include "util/u_weave_screen_mask.h"
#include "util/u_window_visibility.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Screens one desktop holds.
#define U_WD_MAX_SCREENS 8
//! Woven windows, over all sessions.
#define U_WD_MAX_WINDOWS U_WSM_MAX_ENTRIES
//! Top-level windows one snapshot of the stack holds; more = the snapshot is not trusted.
#define U_WD_MAX_STACK 512
//! Rects of one uncovered region; more = the whole part counts as visible.
#define U_WD_REGION_MAX_RECTS 32
//! Sticky 2D areas per window: its own latch and a sibling session's.
#define U_WD_MAX_STICKY 16

/*
 *
 * Regions.
 *
 */

/*!
 * Disjoint rects. @ref whole: the remainder fragmented past the cap and the
 * region holds the whole target instead, the side that keeps an area 3D.
 */
struct u_wd_region
{
	uint32_t count;
	bool whole;
	struct u_wv_rect rects[U_WD_REGION_MAX_RECTS];
};

/*!
 * The part of @p target that no rect of @p occluders covers.
 * @return false when it fragments past the cap: @p out is then @p target alone
 *         with `whole` set. An empty target gives an empty region.
 */
bool
u_wd_region_compute(const struct u_wv_rect *target,
                    const struct u_wv_rect *occluders,
                    size_t occluder_count,
                    struct u_wd_region *out);

//! Sum of the rects' areas, px.
uint64_t
u_wd_region_area(const struct u_wd_region *r);

//! Is every pixel of @p inner in @p outer? Too fragmented to tell: false.
bool
u_wd_region_contains(const struct u_wd_region *outer, const struct u_wd_region *inner);

//! Same rects in the same order, same `whole`.
bool
u_wd_region_equal(const struct u_wd_region *a, const struct u_wd_region *b);

//! Shift every rect.
void
u_wd_region_translate(struct u_wd_region *r, int32_t dx, int32_t dy);

/*!
 * Add a 2D rect to a list that holds at most @p cap (>= 1) rects.
 *
 * A declared 2D area is never dropped: text under a 3D lens is the error that
 * shows. When the list is full, the two rects (of the list and @p r) whose
 * bounding box adds the least area that neither of them covers become that
 * box. So a list over its limit errs toward 2D, by as little as it can, and
 * the 3D areas away from the merged rects stay 3D. Below the limit the list is
 * the rects as given, in order. An empty @p r is ignored.
 */
void
u_wd_flat_add(struct u_wsm_rect *list, uint32_t *count, uint32_t cap, const struct u_wsm_rect *r);

/*!
 * ADR-062 D1 timing for a region. One that only grows is published at once; one
 * that loses pixels keeps them for the dwell, and while @p hold (a window is
 * being moved or sized) the dwell restarts. Pixels that appear during a dwell
 * are added at once. @p immediate publishes @p raw at once.
 */
struct u_wd_region_debounce
{
	bool init;
	struct u_wd_region pub;     //!< what readers see
	struct u_wd_region pending; //!< the smaller region waiting out the dwell
	bool pending_active;
	uint64_t since_ns;
};

//! Feed one raw region (@p whole: the target, for the cap). @return true when @c pub changed.
bool
u_wd_region_debounce_step(struct u_wd_region_debounce *d,
                          const struct u_wd_region *raw,
                          bool immediate,
                          bool hold,
                          uint64_t now_ns,
                          uint64_t dwell_ns,
                          const struct u_wv_rect *whole);

/*
 *
 * What the platform reports.
 *
 */

//! One top-level window of the desktop. A snapshot lists them topmost first.
struct u_wd_stack_entry
{
	uint64_t id;         //!< its handle
	uint64_t owner_root; //!< the top of its owner chain; its own @ref id when nobody owns it
	//! What it covers, desktop px (its frame without the shadow).
	struct u_wv_rect bounds;
	/*!
	 * It hides what is under it: shown, not minimised, not cloaked, not
	 * click-through, not a layered window that may be partly transparent, not
	 * a shell or overlay surface. The platform decides with
	 * @ref u_wv_classify_occluder; what is not known to be opaque does not
	 * occlude, so a doubt keeps an area 3D.
	 */
	bool occludes;
};

//! A screen. Rects are desktop px.
struct u_wd_screen_in
{
	uint64_t id; //!< never 0
	struct u_wv_rect rect;
	//! A display processor weaves this screen. False: a window there is flat.
	bool weaves;
};

//! Where a woven window is now.
struct u_wd_window_facts
{
	bool exists; //!< false: the OS window is gone
	bool shown;  //!< it and its top-level window are shown
	bool minimized;
	bool cloaked;            //!< on another virtual desktop and the like
	uint64_t root;           //!< its top-level window's handle: the stack entry to look for
	struct u_wv_rect client; //!< client area, desktop px
};

//! What a window's last woven submit declared.
struct u_wd_declared
{
	//! false: nothing of it is in any mask (not woven, or it declared no 3D area).
	bool woven;
	uint32_t area_count;
	struct u_wsm_rect areas[U_WSM_MAX_AREAS]; //!< 3D areas, window px
	uint32_t flat_count;
	struct u_wsm_rect flat[U_WSM_MAX_FLAT]; //!< the submit's 2D areas, window px
	uint32_t sticky_count;
	struct u_wv_rect sticky[U_WD_MAX_STICKY]; //!< latched 2D areas, desktop px
	/*!
	 * The screen whose display processor this window owns and can be handed
	 * that screen's mask through; 0 = none (not brought up yet, or gone).
	 */
	uint64_t carry_screen;
};

//! What a submit for the window reads before it does anything else.
enum u_wd_verdict
{
	U_WD_UNKNOWN = 0, //!< not judged yet: treated as visible
	U_WD_VISIBLE,     //!< some of it can be seen on a screen that weaves
	U_WD_HIDDEN,      //!< nothing of it can be seen there (minimised, cloaked, covered)
	U_WD_NO_SCREEN,   //!< no part of it is on a screen that weaves
};

/*
 *
 * The desktop.
 *
 */

struct u_wd_screen
{
	bool used;
	uint64_t id;
	struct u_wv_rect rect;
	bool weaves;
	struct u_wsm_screen mask; //!< screen px, relative to @ref rect's top-left
};

struct u_wd_window
{
	bool used;
	uint64_t owner; //!< never 0; smaller = older
	uint64_t native;
	bool facts_valid;
	struct u_wd_window_facts facts;
	struct u_wd_declared decl;
	//! Per screen slot: the uncovered part, WINDOW px, and "all but a sliver is covered".
	struct u_wd_region_debounce vis[U_WD_MAX_SCREENS];
	struct u_wv_debounce cover[U_WD_MAX_SCREENS];
	uint64_t on_screen[U_WD_MAX_SCREENS]; //!< the screen id those two belong to; 0 = none
	enum u_wd_verdict verdict;
};

struct u_weave_desktop
{
	uint32_t max_cells; //!< longest side of a mask, cells; 0 = one cell per pixel
	struct u_wd_screen screens[U_WD_MAX_SCREENS];
	struct u_wd_window windows[U_WD_MAX_WINDOWS];
	//! Moves when a mask's content, a mask's carrier or a verdict changed.
	uint64_t generation;
	struct u_wv_rect occ_scratch[U_WD_MAX_STACK]; //!< u_wd_step's work list
};

/*!
 * @p max_cells: the longest side of a screen's mask, in cells (0 = one cell per
 * pixel). The same for every screen and every display processor: nobody is
 * asked what size it would like, so every reader of a screen sees one mask.
 * NULL when out of memory.
 */
struct u_weave_desktop *
u_wd_create(uint32_t max_cells);

//! Screen px per mask cell for a screen of this size: the smallest that fits @p max_cells.
uint32_t
u_wd_screen_div(uint32_t screen_w, uint32_t screen_h, uint32_t max_cells);

void
u_wd_destroy(struct u_weave_desktop **wd_ptr);

/*!
 * The screens as they are now. A screen that is new starts with an empty mask;
 * one that is gone loses its mask and its windows' state there; one whose rect
 * changed keeps its windows and is rastered again. Windows are judged again by
 * the next @ref u_wd_step.
 * @return true when anything changed.
 */
bool
u_wd_set_screens(struct u_weave_desktop *wd, const struct u_wd_screen_in *screens, uint32_t count);

//! A new woven window. False: the table is full (it is then in no mask and reads UNKNOWN).
bool
u_wd_window_add(struct u_weave_desktop *wd, uint64_t owner, uint64_t native);

//! The window is gone: its areas leave every mask now.
void
u_wd_window_remove(struct u_weave_desktop *wd, uint64_t owner);

/*!
 * What the window declares now. @p client (may be NULL): where its client area
 * is, read by the caller just now, so that the areas of a window being dragged
 * follow it without a new look at the stack.
 * @return true when something changed and a @ref u_wd_step is due.
 */
bool
u_wd_window_declare(struct u_weave_desktop *wd,
                    uint64_t owner,
                    const struct u_wd_declared *decl,
                    const struct u_wv_rect *client);

//! Where the window is, from the platform's look at the desktop.
void
u_wd_window_set_facts(struct u_weave_desktop *wd, uint64_t owner, const struct u_wd_window_facts *facts);

/*!
 * Judge every window against @p stack (topmost first) and bring every screen's
 * mask up to date. @p stack_known false: the stack could not be read (or did
 * not fit), every window then counts as uncovered. @p hold: a window is being
 * moved or sized.
 * @return true when @ref u_weave_desktop::generation moved.
 */
bool
u_wd_step(struct u_weave_desktop *wd,
          const struct u_wd_stack_entry *stack,
          size_t stack_count,
          bool stack_known,
          bool hold,
          uint64_t now_ns,
          uint64_t dwell_ns);

//! When the next pending dwell ends (absolute ns, the clock of @ref u_wd_step), or 0.
uint64_t
u_wd_deadline(const struct u_weave_desktop *wd, uint64_t dwell_ns);

//! The window's verdict; U_WD_UNKNOWN for a window the table does not hold.
enum u_wd_verdict
u_wd_window_verdict(const struct u_weave_desktop *wd, uint64_t owner);

//! Does the window have a cell in the mask of screen @p screen_id?
bool
u_wd_window_contributes(const struct u_weave_desktop *wd, uint64_t owner, uint64_t screen_id);

//! The screen with id @p screen_id, or NULL.
struct u_wd_screen *
u_wd_screen_find(struct u_weave_desktop *wd, uint64_t screen_id);

/*!
 * The one window that is handed screen @p screen_id's mask: the oldest window
 * with a part there whose own display processor weaves that screen. It keeps
 * the role while that holds. 0 = none.
 */
uint64_t
u_wd_screen_carrier(struct u_weave_desktop *wd, uint64_t screen_id);

#ifdef __cplusplus
}
#endif
