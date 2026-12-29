// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Window segments: one window canvas split across the screens it
 *         covers, each piece woven by the display processor of its own screen
 *         (multi-screen M2, ADR-047 D2).
 * @ingroup comp_util
 *
 * A **segment** is `canvas ∩ screen`: the part of a window's canvas that lands
 * on one screen. Each segment gets its own display processor (created from
 * that screen's registry factory), its own present origin (the window's origin
 * relative to THAT screen) and its own canvas rect (the segment, in window
 * pixels). The compositor hands each DP its segment and composites the results
 * into the one surface it presents. Design note: `docs/architecture/comp-segments.md`.
 *
 * This file is the backend-agnostic half — pure integer geometry and policy,
 * no graphics-API types, so it is unit-tested headless
 * (`tests/tests_comp_segments.cpp`):
 *
 *   - @ref comp_segments_compute — the segment table for one window placement.
 *   - @ref comp_segments_screen_1to1 / @ref comp_segments_decide — the per-
 *     segment refuse-rather-than-resample policy (weave, or a flat 2D blit).
 *   - @ref comp_segments_lifecycle — hysteresis for creating and destroying a
 *     segment's DP, so a window dragged across a seam never thrashes DPs.
 *   - @ref comp_segments_owner — hysteresis for which screen's DP holds the
 *     window handle (it follows the majority segment, ADR-047 Amendment 2).
 *
 * The rect math is @ref u_multi_display_compute_slices (half-open, so a seam
 * belongs to exactly one screen).
 */

#pragma once

#include "xrt/xrt_compiler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Max screens the segment math considers (= XRT_SCREEN_LIST_MAX).
#define COMP_SEGMENTS_MAX_SCREENS 16

//! Max segments one window is split into (= U_MD_MAX_SLICES).
#define COMP_SEGMENTS_MAX 8

//! Size of @ref comp_segments_screen::plugin_id, incl. the NUL.
#define COMP_SEGMENTS_ID_MAX 64

//! Default hysteresis: metric updates a segment must exist before its DP is created.
#define COMP_SEGMENTS_DEFAULT_CREATE_AFTER 2

//! Default hysteresis: metric updates a segment must be gone before its DP is destroyed
//! (~0.5 s at 60 Hz).
#define COMP_SEGMENTS_DEFAULT_DESTROY_AFTER 30

/*!
 * A rectangle: origin + size. Signed origin (screens sit at negative desktop
 * coordinates; a window can hang off the left of a screen).
 */
struct comp_seg_rect
{
	int32_t x;
	int32_t y;
	uint32_t w;
	uint32_t h;
};

/*!
 * One screen as the segment math needs it — a projection of `xrt_screen`.
 */
struct comp_segments_screen
{
	//! Screen (registry monitor) id; never 0.
	uint64_t id;

	//! Desktop rect, in the space the window position is read in (X11: the root).
	struct comp_seg_rect desktop;

	//! The connector's device mode; 0 = unknown.
	uint32_t native_w;
	uint32_t native_h;

	//! The screen the session's primary display processor weaves (the system default).
	bool is_primary;

	//! The screen's winning plug-in can make a VK display processor for it.
	bool has_dp_factory;

	//! Discovery id of the screen's plug-in ("" = none).
	char plugin_id[COMP_SEGMENTS_ID_MAX];
};

/*!
 * What the session's own display processor was made for (display hotplug,
 * ADR-047 Amendment 8): one monitor, by one plug-in. Recorded from the first
 * screen table a session sees (the system-default screen and the plug-in that
 * won it then).
 *
 * After a display hotplug the screen table can change under a live session:
 * the system default can move to another monitor, or the monitor the session
 * DP serves can be re-claimed by another plug-in (sim-display -> a vendor
 * whose panel just came up). The session DP is never swapped (ADR-045 D3);
 * instead it keeps weaving exactly that monitor while that plug-in still owns
 * it, and every other screen — the re-claimed one included — is woven through
 * a segment DP from its own claimant, even when it is the only segment.
 */
struct comp_segments_session_dp
{
	bool valid;
	uint64_t monitor_id;
	char plugin_id[COMP_SEGMENTS_ID_MAX];
	//! The winning claim's vendor serial then ("" = none).
	char serial[COMP_SEGMENTS_ID_MAX];
	//! The monitor's desktop rect then.
	struct comp_seg_rect desktop;
	//! The OS's handle for the output then (macOS: CGDirectDisplayID; 0 = none).
	uint64_t platform_id;
};

/*!
 * One registry screen as @ref comp_segments_session_dp_screen compares it.
 */
struct comp_segments_session_candidate
{
	uint64_t monitor_id;
	const char *plugin_id;
	const char *serial;
	struct comp_seg_rect desktop;
	uint64_t platform_id;
	//! The claim is "present, not ready" (no DP may weave it; flat 2D).
	bool not_ready;
};

//! Why the session DP does not own a screen (@ref comp_segments_session_dp_screen).
enum comp_segments_session_miss
{
	COMP_SEG_SESSION_OWNS = 0,     //!< It does.
	COMP_SEG_SESSION_NOT_RECORDED, //!< No identity recorded (not valid).
	COMP_SEG_SESSION_GONE,         //!< Its monitor is not listed (unplugged).
	COMP_SEG_SESSION_RECLAIMED,    //!< Listed, another plug-in wins it.
	COMP_SEG_SESSION_REBOUND,      //!< Listed, same plug-in, but another serial / place / OS handle.
	COMP_SEG_SESSION_NOT_READY,    //!< Listed, but its plug-in cannot drive it yet (flat 2D).
};

/*!
 * Which listed screen is the session DP's: the one with @p sd's monitor id,
 * still won by @p sd's plug-in, with the SAME vendor serial, the SAME desktop
 * rect and the SAME OS output handle as when the session DP was made for it.
 * A panel replugged unchanged is handed back to the session DP (its
 * window-bound weaver is kept); one that came back as another panel, at
 * another place or under a renumbered OS handle is not — its screen is woven
 * by a freshly created segment DP instead, the policy for a weaver whose
 * binding may be stale (ADR-047 Amendment 8).
 *
 * @param[out] out_miss  (may be NULL) why it does not own one.
 * @return the index into @p cands, or -1.
 */
int
comp_segments_session_dp_screen(const struct comp_segments_session_dp *sd,
                                const struct comp_segments_session_candidate *cands,
                                uint32_t n,
                                enum comp_segments_session_miss *out_miss);

//! A short word for @p miss ("owns", "gone", "re-claimed", "re-bound", "not ready", "not recorded").
const char *
comp_segments_session_miss_str(enum comp_segments_session_miss miss);

/*!
 * Whether pixels a window draws on a screen reach it unresampled.
 */
enum comp_seg_1to1
{
	//! Nothing to compare (device mode or desktop size unknown). Never degrades.
	COMP_SEG_1TO1_UNKNOWN = 0,
	//! The screen's desktop rect IS its device mode: window px == device px.
	COMP_SEG_1TO1_YES = 1,
	//! The display server resamples this screen's window pixels.
	COMP_SEG_1TO1_NO = 2,
};

/*!
 * What a segment is rendered with this frame.
 */
enum comp_seg_render
{
	//! Its screen's display processor weaves it.
	COMP_SEG_RENDER_WEAVE = 0,
	//! A flat 2D blit of one view (no DP, or a DP that needs 1:1 on a resampled screen).
	COMP_SEG_RENDER_FLAT_2D = 1,
};

/*!
 * One segment.
 */
struct comp_segment
{
	//! Index into the screen array handed to @ref comp_segments_compute.
	uint32_t screen_index;
	//! That screen's id.
	uint64_t screen_id;
	//! The segment is on the primary screen (woven by the session's primary DP).
	bool is_primary;
	//! The screen's plug-in can make a DP for it.
	bool has_dp_factory;

	//! The segment in WINDOW pixels — the canvas handed to process_atlas.
	struct comp_seg_rect window_rect;

	//! The segment in its SCREEN's pixels — where it lands on that screen.
	struct comp_seg_rect screen_rect;

	//! The window's origin relative to the screen (`set_present_origin`; may be
	//! negative). The DP adds the canvas offset: phase = present origin +
	//! canvas offset = @ref screen_rect origin.
	int32_t present_origin_x;
	int32_t present_origin_y;

	//! @ref comp_seg_1to1 of the screen.
	enum comp_seg_1to1 screen_1to1;
};

/*!
 * The segment table for one window placement. Ordered left to right by desktop
 * position (then top to bottom), which is the order M3's per-segment views use.
 */
struct comp_segment_table
{
	uint32_t count;
	struct comp_segment seg[COMP_SEGMENTS_MAX];
};

/*!
 * Is @p s 1:1 — its desktop rect equal to its device mode?
 */
enum comp_seg_1to1
comp_segments_screen_1to1(const struct comp_segments_screen *s);

/*!
 * Compute the segment table.
 *
 * @param window_desktop  The window's client area in desktop coordinates.
 * @param canvas          The canvas inside the window, window pixels; NULL or a
 *                        zero size = the whole window.
 * @param screens         The screens.
 * @param screen_count    Number of screens.
 * @param[out] out        The table (always written; count 0 when the window is
 *                        on no screen).
 * @return out->count.
 */
uint32_t
comp_segments_compute(const struct comp_seg_rect *window_desktop,
                      const struct comp_seg_rect *canvas,
                      const struct comp_segments_screen *screens,
                      uint32_t screen_count,
                      struct comp_segment_table *out);

/*!
 * True when @p t is anything other than "one segment, on the primary screen,
 * covering the whole canvas" — i.e. when the compositor must leave its
 * single-DP path. A window entirely on the primary screen (the common case)
 * returns false, which is what keeps that case byte-for-byte unchanged.
 *
 * @param canvas_w/h  The canvas size the table was computed for.
 */
bool
comp_segments_table_is_split(const struct comp_segment_table *t, uint32_t canvas_w, uint32_t canvas_h);

/*!
 * #2247: does the window cover screen @p screen_id — does @p t hold a
 * non-empty segment on it? A screen's lens wish follows this: a session in 3D
 * wishes 3D only on the screens its window covers, and 2D on a screen it has
 * wholly left (the screen shows the desktop there, not a woven window).
 *
 * An EMPTY table (the window on no screen at all, or no table yet) carries no
 * coverage information and answers true for every screen, so the wish is the
 * session's own — exactly what shipped before the rule. A window wholly on one
 * screen covers that screen alone.
 */
bool
comp_segments_screen_covered(const struct comp_segment_table *t, uint64_t screen_id);

/*!
 * #2247: the 2D/3D wish to send screen @p screen_id's DP — the session's
 * @p session_3d, but 2D on a screen the window does not cover
 * (@ref comp_segments_screen_covered).
 */
static inline bool
comp_segments_lens_wish(const struct comp_segment_table *t, uint64_t screen_id, bool session_3d)
{
	return session_3d && comp_segments_screen_covered(t, screen_id);
}

/*!
 * #2247: the dead band on a screen's lens wish. A lens switch is a physical
 * toggle, so a window dragged across a seam must not flap it: a screen counts
 * as uncovered (its wish goes 2D) only once the window has left it
 * continuously for @ref hold_ns — the window-handle hand-off's dwell,
 * @ref COMP_SEGMENTS_DEFAULT_HANDOFF_HOLD_NS (coverage is binary, so the
 * hand-off's majority margin does not apply) — and counts as covered again
 * the moment the window returns (a pending 2D is cancelled). The dwell is for
 * a LEAVE only: a screen's first update that carries coverage (a table with a
 * segment) takes the geometric truth at once, so a new manager (session
 * create, a screen-list rebuild, the hub's re-home to another adapter) never
 * reports a screen as covered that the window does not touch (#3118).
 * Indexed like the manager's screen list. Pure state: the caller owns the
 * clock and the DPs.
 */
struct comp_segments_cover_dwell
{
	uint64_t hold_ns;
	bool seen[COMP_SEGMENTS_MAX_SCREENS];         //!< a table with coverage has been evaluated
	bool pending[COMP_SEGMENTS_MAX_SCREENS];      //!< uncovered, dwell running
	uint64_t since_ns[COMP_SEGMENTS_MAX_SCREENS]; //!< when the dwell started
	bool uncovered[COMP_SEGMENTS_MAX_SCREENS];    //!< dwell elapsed (or first seen uncovered): the wish is 2D
};

//! Covered until a first look; @p hold_ns 0 = @ref COMP_SEGMENTS_DEFAULT_HANDOFF_HOLD_NS.
void
comp_segments_cover_dwell_init(struct comp_segments_cover_dwell *d, uint64_t hold_ns);

/*!
 * Advance one metric update with table @p t at @p now_ns, for @p screen_count
 * screens with ids @p screens[i].id (coverage from
 * @ref comp_segments_screen_covered). Returns a bit per screen index whose
 * @ref comp_segments_cover_dwell_covered answer changed on this update.
 */
uint32_t
comp_segments_cover_dwell_update(struct comp_segments_cover_dwell *d,
                                 const struct comp_segment_table *t,
                                 const struct comp_segments_screen *screens,
                                 uint32_t screen_count,
                                 uint64_t now_ns);

//! Screen @p i's lens counts as covered (true until its dwell has elapsed).
static inline bool
comp_segments_cover_dwell_covered(const struct comp_segments_cover_dwell *d, uint32_t i)
{
	return d == NULL || i >= COMP_SEGMENTS_MAX_SCREENS || !d->uncovered[i];
}

/*!
 * #2218 (#4): the part of a window-spanning zone mask that belongs to one
 * segment, in MASK pixels. A zones / Local2D frame's mask covers the whole
 * client window (@p win_w × @p win_h window px) at its own resolution
 * (@p mask_w × @p mask_h); the vendor's local-zone verdict is per PANEL (any
 * 3D pixel on that screen ⟹ that screen's lens goes 3D), so each segment DP
 * must see only the mask pixels that land on ITS screen. Scales
 * @p segment_window (window px, @ref comp_segment::window_rect) into mask
 * space, clamped to the mask and never empty when the segment is not.
 *
 * @return false when any dimension is zero (nothing to publish).
 */
bool
comp_segments_mask_crop_rect(const struct comp_seg_rect *segment_window,
                             uint32_t win_w,
                             uint32_t win_h,
                             uint32_t mask_w,
                             uint32_t mask_h,
                             struct comp_seg_rect *out_mask_rect);

/*!
 * #2218: would @p window_desktop take the split path at all — is it anything
 * other than wholly on the primary screen? Pure: computes a scratch table and
 * asks @ref comp_segments_table_is_split; no lifecycle, no DPs. The
 * compositors ask this BEFORE deciding zero-copy, so a stereo frame that
 * qualifies for zero-copy is still composed (and woven per screen) when its
 * window is not on the primary screen; before, zero-copy skipped segmentation
 * and the primary screen's DP wove the window wherever it was.
 */
bool
comp_segments_window_is_split(const struct comp_seg_rect *window_desktop,
                              const struct comp_seg_rect *canvas,
                              const struct comp_segments_screen *screens,
                              uint32_t screen_count);

/*!
 * The canvas a table was cut from, resolved: @p canvas when it has an extent,
 * else the whole window (0,0,@p window_w,@p window_h) — the "zero = the whole
 * window" convention @ref comp_segments_compute applies. What a published
 * table (xrt_segment_metrics::canvas) must carry: the per-segment view routing
 * maps each segment into the tile against it (@ref comp_segments_tile_rect),
 * and a zero canvas maps nothing, so the frame would go unrouted and the first
 * segment's views would stretch over the whole window.
 */
struct comp_seg_rect
comp_segments_resolve_canvas(const struct comp_seg_rect *canvas, uint32_t window_w, uint32_t window_h);

/*!
 * The refuse-rather-than-resample policy for one segment.
 *
 * - No DP for the segment → flat 2D.
 * - The screen is known NOT 1:1 and the DP does not tolerate a resample (a
 *   lenticular weave, sim_display INTERLACED) → flat 2D.
 * - Otherwise (1:1, unknown, or a DP whose output survives a resample such as
 *   anaglyph) → weave. Unknown never degrades.
 */
enum comp_seg_render
comp_segments_decide(bool have_dp, bool dp_tolerates_resample, enum comp_seg_1to1 screen_1to1);

/*!
 * What a display processor's output says about a resample, as far as the
 * caller knows it (the DP may not exist yet: segment DPs are created with
 * hysteresis).
 */
enum comp_seg_dp_resample
{
	//! No DP to ask yet (or none at all): no evidence either way.
	COMP_SEG_DP_RESAMPLE_UNKNOWN = 0,
	//! The DP needs 1:1 pixels (a lenticular weave, sim_display INTERLACED).
	COMP_SEG_DP_RESAMPLE_NEEDS_1TO1 = 1,
	//! The DP's output survives a resample (anaglyph, SBS, blend).
	COMP_SEG_DP_RESAMPLE_TOLERATES = 2,
};

/*!
 * The verdict of @ref comp_segments_surface_hold.
 */
enum comp_seg_surface_hold
{
	//! Weave: no runtime 2D hold for the surface.
	COMP_SEG_SURFACE_HOLD_NO = 0,
	//! Hold the session at flat 2D (#1595: refuse rather than resample).
	COMP_SEG_SURFACE_HOLD_YES = 1,
	//! No evidence: keep whatever the session does now (never degrade on ignorance).
	COMP_SEG_SURFACE_HOLD_KEEP = 2,
};

/*!
 * The in-process native-Wayland 1:1 hold (#1595), per display processor
 * rather than per session — the #1654 off-panel rule, per screen, as the
 * desktop-Linux service weave engine applies it to a present-owner
 * (comp_multi_weave_linux.c, "Per-screen display processors").
 *
 * @param on_primary            The window's own monitor is the primary screen
 *                              (the one the session's DP weaves).
 * @param per_screen            The window can be woven per screen: placed
 *                              against the screen list, segmentation enabled,
 *                              and a DP path the split can record.
 * @param surface_resampled     The buffer does not land 1:1 in the region the
 *                              display server paints it into (wrong buffer
 *                              size, or a surface spilling past its frame).
 * @param session_dp_tolerates  The session's DP survives a resample.
 * @param window_screen_dp      The DP of the window's own monitor, when that
 *                              is not the primary screen.
 *
 * - On the primary screen: hold exactly when the surface is resampled and the
 *   session's DP needs 1:1 — the shipped rule, unchanged.
 * - Off it, with no per-screen weave: hold (no DP of that screen can draw it;
 *   the shipped "not on the 3D panel" rule).
 * - Off it, woven per screen: the window's screen's DP decides. A 1:1 surface
 *   never holds (each segment is then judged by @ref comp_segments_decide on
 *   its own screen's scale); a resampled one holds only for a DP needing 1:1,
 *   and keeps the current state while that DP is not known yet.
 */
enum comp_seg_surface_hold
comp_segments_surface_hold(bool on_primary,
                           bool per_screen,
                           bool surface_resampled,
                           bool session_dp_tolerates,
                           enum comp_seg_dp_resample window_screen_dp);

//! Max rectangles @ref comp_segments_uncovered emits.
#define COMP_SEGMENTS_MAX_UNCOVERED 32

/*!
 * The parts of @p canvas (window px) that no segment covers — canvas on a
 * monitor no plug-in claimed, or off every screen. The compositor paints them
 * flat 2D, the same as a segment it cannot weave (#1654's off-panel rule).
 * Disjoint rectangles, row bands top to bottom, left to right within a band.
 *
 * @return the number written (excess dropped at @p cap).
 */
uint32_t
comp_segments_uncovered(const struct comp_segment_table *t,
                        const struct comp_seg_rect *canvas,
                        struct comp_seg_rect *out,
                        uint32_t cap);

/*!
 * A segment's rect in VIEW-TILE pixels: the atlas holds the canvas at view
 * resolution, so a segment (window px) maps into every tile at this rect.
 * Edges are rounded independently, so two segments sharing a seam share the
 * tile column too: no gap, no overlap. The ONE mapping both the per-segment
 * crop (M2) and the per-segment view routing (M3) use, so a segment's views
 * are always placed exactly where its crop reads them.
 *
 * Only the part of @p seg inside @p canvas is mapped, on every edge (#1575).
 * A canvas that is itself a cut of the window (an atlas clipped to the panel)
 * can start a pixel or two inside a segment the live window has moved since;
 * that segment still gets the tile rect of the part it shares with the canvas.
 *
 * @param seg     The segment, window px.
 * @param canvas  The canvas the atlas holds, window px.
 * @param tile_w/tile_h  One view tile, px.
 * @param[out] out The rect inside a tile.
 * @return false when no part of the segment is inside the canvas, or that
 *         part is thinner than a tile pixel.
 */
bool
comp_segments_tile_rect(const struct comp_seg_rect *seg,
                        const struct comp_seg_rect *canvas,
                        uint32_t tile_w,
                        uint32_t tile_h,
                        struct comp_seg_rect *out);

/*!
 * Intersect two rects (half-open). @return false (and @p out zeroed) when
 * they share no pixel.
 */
bool
comp_segments_rect_intersect(const struct comp_seg_rect *a, const struct comp_seg_rect *b, struct comp_seg_rect *out);

/*!
 * The inverse of @ref comp_segments_tile_rect: a rect in VIEW-TILE pixels
 * mapped back onto the canvas the atlas holds, in window px. Each edge is
 * rounded on its own, so the result is exactly where those tile pixels land
 * when the canvas is woven whole: a DP handed this rect as its canvas and the
 * tile rect as its tile puts every texel where it always was, at the same
 * scale (#1575).
 *
 * @return false when @p tile is empty or the inputs are degenerate.
 */
bool
comp_segments_canvas_from_tile(const struct comp_seg_rect *tile,
                               const struct comp_seg_rect *canvas,
                               uint32_t tile_w,
                               uint32_t tile_h,
                               struct comp_seg_rect *out);

/*!
 * #1575: what one frame of a window that overhangs the panel sends across the
 * output-device split's bridge.
 *
 * The bridge's rings are sized once, for the worst-case system atlas (the
 * panel's), but the renderer sizes its view tiles from the WINDOW. A window
 * larger than the panel therefore paints a content box the bridge cannot
 * carry, and every such frame was refused: a black panel, and before #2408 a
 * DEGRADED latch for the rest of the session.
 *
 * The pixels past the panel never reach it, so they need not be carried.
 * Every view tile is cut at its real offset, and the DP weaves that cut over
 * the same window pixels it always would. Nothing is scaled, so the weave
 * phase and the window-relative Kooima (both computed from the window) do not
 * change. This is the crop-before-the-DP rule the per-screen segments follow
 * (ADR-030).
 *
 * The cut is a FIXED size for a given tile size: the bridge's per-tile share,
 * `min(max_w / cols, view_w)` by `min(max_h / rows, view_h)`, placed over the
 * part of the canvas on the panel. A drag across the panel's edge moves the
 * cut and never resizes it, so the bridge box, the egress ring and the DP
 * input keep one size for the whole episode. The DP canvas is the cut mapped
 * back by @ref comp_segments_canvas_from_tile, so tile and canvas keep one
 * scale; its edges lie on the window's own edges or past the panel's, where
 * nothing reaches the panel.
 */
struct comp_segments_overhang_in
{
	//! The window's client area, desktop px.
	struct comp_seg_rect window;
	//! The part of the window the atlas maps onto, window px (usually 0,0 and the client size).
	struct comp_seg_rect canvas;
	//! The panel, desktop px.
	struct comp_seg_rect panel;
	//! The atlas's tile grid.
	uint32_t cols, rows;
	//! One tile as painted (its stride in the atlas).
	uint32_t view_w, view_h;
	//! The largest box the bridge carries.
	uint32_t max_w, max_h;
};

//! What @ref comp_segments_overhang_clip decided.
enum comp_segments_overhang_verdict
{
	//! A degenerate input. The caller keeps its own path.
	COMP_SEG_OVERHANG_NO_INPUT = 0,
	//! The whole content box fits the bridge: carried whole, no clip.
	COMP_SEG_OVERHANG_FITS,
	//! Too big, but the canvas lies wholly on the panel: the tiles are larger
	//! than the panel's own, which no clip to the panel can cure (not #1575).
	COMP_SEG_OVERHANG_ON_PANEL,
	//! Too big, and no part of the canvas is on the panel: nothing to carry.
	COMP_SEG_OVERHANG_OFF_PANEL,
	//! Carry @ref comp_segments_overhang::tile of every view and weave it
	//! over @ref comp_segments_overhang::canvas.
	COMP_SEG_OVERHANG_CLIPPED,
};

//! The clip @ref comp_segments_overhang_clip computed.
struct comp_segments_overhang
{
	//! How far the canvas reaches past each edge of the panel, window px.
	uint32_t over_left, over_right, over_top, over_bottom;
	//! The part of the canvas on the panel, window px: what must reach it.
	struct comp_seg_rect keep;
	//! @ref keep in tile px, rounded outward: what every tile must carry.
	struct comp_seg_rect need;
	//! What every tile carries, tile px: the bridge's per-tile share at its
	//! real offset, covering @ref need (a drag moves it, never resizes it).
	struct comp_seg_rect tile;
	//! Where the DP weaves @ref tile, window px (@ref comp_segments_canvas_from_tile).
	struct comp_seg_rect canvas;
	//! What crosses the bridge: cols x tile.w by rows x tile.h.
	uint32_t box_w, box_h;
};

/*!
 * Decide what one frame of @p in sends across the bridge (#1575).
 *
 * Only a content box larger than the bridge (@ref comp_segments_overhang_in::max_w
 * by max_h) is clipped; a box that fits is carried whole, exactly as before.
 * @ref comp_segments_overhang::canvas covers @ref comp_segments_overhang::keep
 * whenever the share is wide enough for it, which it is for tiles sized at the
 * panel's own scale up to one tile pixel of rounding on a window that covers
 * the whole panel. Tiles not at the panel's scale lose their far part.
 *
 * @param[out] out Filled for COMP_SEG_OVERHANG_CLIPPED, and its over_* fields
 *             for ON_PANEL and OFF_PANEL; zeroed otherwise.
 */
enum comp_segments_overhang_verdict
comp_segments_overhang_clip(const struct comp_segments_overhang_in *in, struct comp_segments_overhang *out);

/*!
 * #1575 — the proof an overhang episode's end line carries: that a DRAG
 * reallocated nothing.
 *
 * A drag keeps the window's size, so the cut keeps its size, and after its
 * first frame nothing may be rebuilt. A RESIZE changes the tiles, so the box,
 * and may rebuild the egress ring and the DP input. Both can happen in one
 * episode: on the G16 on 2026-10-28 Windows rescaled a window whose majority
 * crossed to the other display (5220x863 -> 2605x427 -> 5220x865 -> 5220x863),
 * and the person kept dragging it. One count could not tell the two apart, so
 * the drag read as a box change. Hence:
 *
 * - A change of the window's size or of its tile grid is a resize. It is
 *   counted, and the proof restarts there: the end line's counts cover the
 *   frames at the window's LAST size. The episode itself goes on (one WARN when
 *   it starts, one line when it ends): an interactive resize changes the size
 *   on nearly every frame.
 * - A box change at one window size and one tile grid is the drag bug (a cut
 *   that follows the window's position). It is still counted.
 * - The egress ring is sized by the frame's own submit, after its step, so its
 *   baseline is taken on the next frame (the first frame may size it once).
 * - The DP input is (re)created by the WEAVE, which takes a slot a frame or
 *   more after it was submitted. Its baseline waits until the DP input holds
 *   the box, or no output-device crop is needed (the egress ring is the box's
 *   own size), for at most @ref COMP_SEG_OVERHANG_PROOF_DP_WAIT frames. A
 *   baseline taken on the second submit counted the episode's own first box
 *   reaching the weave as a re-create whenever the ring was worst-case.
 */
#define COMP_SEG_OVERHANG_PROOF_DP_WAIT 8u

//! One clipped frame, as @ref comp_segments_overhang_proof_step reads it.
struct comp_segments_overhang_proof_in
{
	//! The client size the frame was cut for.
	uint32_t window_w, window_h;
	//! Its tile grid, as painted.
	uint32_t cols, rows, view_w, view_h;
	//! The box it carries across the bridge.
	uint32_t box_w, box_h;
	//! The bridge's egress rebuild count, read before this frame's submit.
	uint64_t egress_rebuilds;
	//! The DP input's create count, read together with @ref dp_settled.
	uint64_t dp_creates;
	//! The DP input already holds @ref box_w x @ref box_h, or the egress ring
	//! is that size (no output-device crop, so no DP input is made).
	bool dp_settled;
};

//! An episode's bookkeeping. Zero-init = no episode.
struct comp_segments_overhang_proof
{
	bool open;
	//! Frames in the episode, and in its stretch at the window's last size.
	uint64_t frames, frames_at_size;
	//! Resizes in the episode.
	uint64_t resizes;
	//! The size the current stretch is cut at, and the box it carries.
	uint32_t window_w, window_h, cols, rows, view_w, view_h;
	uint32_t box_w, box_h;
	//! Box changes at that size: a drag must make none.
	uint64_t box_changes;
	bool rebuild_base_set, dp_base_set;
	uint64_t rebuild_base, dp_base;
	//! Frames the DP baseline has waited for the DP input to hold the box.
	uint32_t dp_wait;
};

//! What @ref comp_segments_overhang_proof_step saw.
enum comp_segments_overhang_proof_event
{
	//! One more frame of the episode at its size.
	COMP_SEG_PROOF_FRAME = 0,
	//! The episode's first frame (the caller logs its WARN).
	COMP_SEG_PROOF_STARTED,
	//! The window or its tiles changed size: the proof restarts at this frame.
	COMP_SEG_PROOF_RESIZED,
};

/*!
 * Feed one clipped frame to the episode @p p, opening it if needed. Call it
 * before the frame's submit (the egress count in @p in must not include that
 * submit's rebuild yet).
 */
enum comp_segments_overhang_proof_event
comp_segments_overhang_proof_step(struct comp_segments_overhang_proof *p,
                                  const struct comp_segments_overhang_proof_in *in);

//! What an episode proved, for its end line.
struct comp_segments_overhang_proof_result
{
	uint64_t frames, frames_at_size, resizes;
	//! The box at the window's last size.
	uint32_t box_w, box_h;
	//! False when the last size held too few frames for a baseline; the counts are then 0.
	bool have_counts;
	uint64_t box_changes, egress_rebuilds, dp_creates;
};

/*!
 * Close the episode @p p (if one is open) against the counts now, and reset
 * it. @return false when no episode was open (@p out zeroed).
 */
bool
comp_segments_overhang_proof_end(struct comp_segments_overhang_proof *p,
                                 uint64_t egress_rebuilds,
                                 uint64_t dp_creates,
                                 struct comp_segments_overhang_proof_result *out);

/*
 * The partition the atlas content was painted with (#1883).
 */

//! Max segments a @ref comp_segments_content describes.
#define COMP_SEGMENTS_CONTENT_MAX 4

/*!
 * Where each segment's own views sit in an atlas, as the frame that PAINTED it
 * laid them out (multi-screen M3: a routed frame is a mosaic, segment k's
 * views at segment k's rect inside every tile).
 *
 * The routing comes from the table the frame was LOCATED against, which
 * during a drag is older than the table the weave cuts from the live window:
 * the seam column has moved since. Cropping the mosaic at the live seam hands
 * each DP a sliver of its neighbour's views (#1883). The content partition is
 * carried with the pixels instead (the renderer atlas, the #918 egress slot,
 * the service client's atlas) and the crop reads it.
 *
 * @ref count 0 = one view set fills every tile (an unrouted frame): the atlas
 * has no partition of its own and the live one is exact.
 */
struct comp_segments_content
{
	uint32_t count;
	//! The screen whose views sit at @ref rect.
	uint64_t screen_id[COMP_SEGMENTS_CONTENT_MAX];
	//! Each segment as the content was painted for it, window px.
	struct comp_seg_rect rect[COMP_SEGMENTS_CONTENT_MAX];
	//! The canvas @ref rect is relative to, window px (the painted window's).
	struct comp_seg_rect canvas;
};

/*!
 * The rect inside a view tile that holds segment @p seg's views — what the
 * per-segment crop (and the flat-2D fill) reads.
 *
 * With @p content routed (count > 0) and listing @p seg's screen, this is that
 * screen's rect as the content was PAINTED (@ref comp_segments_tile_rect of the
 * content rect against the content canvas), never the live one: each DP weaves
 * exactly its own views, and the DP stretches them over its live segment (its
 * canvas), which during a drag differs by the window's motion since the locate
 * — a sub-percent scale for a frame, where cropping at the live seam showed a
 * sliver of the neighbour's views. Unrouted content (NULL / count 0), or a
 * screen the content does not list (the frame a segment appears), maps the
 * live segment against the live canvas, as before.
 *
 * @param seg      The live segment (window px; only `screen_id` and `window_rect` are read).
 * @param canvas   The live canvas the atlas is mapped against when unrouted, window px.
 * @param tile_w/tile_h  One view tile of the atlas being woven, px.
 * @param content  The partition the atlas was painted with, or NULL.
 * @param[out] out The rect inside a tile.
 * @return false when the rect is outside the canvas or thinner than a tile pixel.
 */
bool
comp_segments_source_rect(const struct comp_segment *seg,
                          const struct comp_seg_rect *canvas,
                          uint32_t tile_w,
                          uint32_t tile_h,
                          const struct comp_segments_content *content,
                          struct comp_seg_rect *out);

//! Depth of a @ref comp_segments_content_ring (> any egress ring).
#define COMP_SEGMENTS_CONTENT_RING 8

/*!
 * The content partition of the last few submitted frames, keyed by the frame
 * sequence a transport stamps on its slots (#918: the weave consumes an egress
 * slot a frame or two behind the frame being committed, so the partition has
 * to travel with that slot, not with the current frame).
 */
struct comp_segments_content_ring
{
	uint64_t seq[COMP_SEGMENTS_CONTENT_RING]; //!< 0 = empty
	struct comp_segments_content content[COMP_SEGMENTS_CONTENT_RING];
};

/*!
 * Record frame @p seq's partition (@p content NULL = unrouted). @p seq 0 is
 * ignored.
 */
void
comp_segments_content_ring_put(struct comp_segments_content_ring *r,
                               uint64_t seq,
                               const struct comp_segments_content *content);

/*!
 * The partition frame @p seq was painted with. False (and @p out zeroed =
 * unrouted) when it is no longer, or never was, recorded.
 */
bool
comp_segments_content_ring_get(const struct comp_segments_content_ring *r,
                               uint64_t seq,
                               struct comp_segments_content *out);

/*!
 * Equal geometry and screens (used to log a table change once).
 */
bool
comp_segments_table_equal(const struct comp_segment_table *a, const struct comp_segment_table *b);

/*!
 * One-line description of @p t for the change log. Always NUL-terminates.
 */
void
comp_segments_table_format(const struct comp_segment_table *t, char *buf, size_t size);


/*
 *
 * DP lifecycle with hysteresis.
 *
 */

/*!
 * What the lifecycle wants done with one screen's segment DP.
 */
enum comp_seg_action
{
	COMP_SEG_ACTION_NONE = 0,
	//! Create the DP now (the segment has existed long enough).
	COMP_SEG_ACTION_CREATE = 1,
	//! Destroy the DP now (the segment has been gone long enough).
	COMP_SEG_ACTION_DESTROY = 2,
};

//! @private Per-screen lifecycle slot.
struct comp_segments_slot
{
	uint64_t screen_id;
	uint32_t present_streak;
	uint32_t absent_streak;
	//! A DP exists for the screen.
	bool live;
	//! Creation failed while the segment existed; not retried until it is gone.
	bool failed;
	bool used;
};

/*!
 * Hysteresis for secondary segment DPs. The primary screen's DP is owned by
 * the session and is not tracked here.
 *
 * Per metric update, a screen with a non-empty non-primary segment counts up a
 * present streak and one without counts up an absent streak. The DP is
 * created once the present streak reaches `create_after` and destroyed once
 * the absent streak reaches `destroy_after` — so a window dragged back and
 * forth across a seam keeps its DPs instead of rebuilding them every frame.
 */
struct comp_segments_lifecycle
{
	uint32_t create_after;
	uint32_t destroy_after;
	struct comp_segments_slot slots[COMP_SEGMENTS_MAX_SCREENS];
};

/*!
 * Actions out of one @ref comp_segments_lifecycle_update.
 */
struct comp_segments_actions
{
	uint32_t count;
	struct
	{
		uint64_t screen_id;
		enum comp_seg_action action;
	} items[COMP_SEGMENTS_MAX_SCREENS];
};

/*!
 * Initialise. 0 for either threshold selects the default.
 */
void
comp_segments_lifecycle_init(struct comp_segments_lifecycle *lc, uint32_t create_after, uint32_t destroy_after);

/*!
 * Advance one metric update with the current table; fill @p out with the
 * creates/destroys due now. The caller performs each and reports a create's
 * outcome with @ref comp_segments_lifecycle_set_created (a destroy is assumed
 * done).
 */
void
comp_segments_lifecycle_update(struct comp_segments_lifecycle *lc,
                               const struct comp_segment_table *t,
                               struct comp_segments_actions *out);

/*!
 * Report the outcome of a CREATE action.
 */
void
comp_segments_lifecycle_set_created(struct comp_segments_lifecycle *lc, uint64_t screen_id, bool ok);

/*!
 * Carry a live DP over into a fresh lifecycle (display hotplug, ADR-047
 * Amendment 8): a new screen table that still lists @p screen_id, bound the
 * same way, keeps that screen's DP instead of rebuilding it. The slot is live
 * with a full present streak, so no CREATE is issued for it; it is destroyed by
 * the usual absent-streak rule once its segment is gone.
 *
 * @return false when out of slots (the caller then releases the DP).
 */
bool
comp_segments_lifecycle_adopt(struct comp_segments_lifecycle *lc, uint64_t screen_id);

struct xrt_screen_binding;

/*!
 * What a live segment DP was made for, as far as "may a new screen table keep
 * it?" is concerned (display hotplug, ADR-047 Amendment 8).
 */
struct comp_segments_dp_key
{
	uint64_t screen_id;
	const void *iface;      //!< The owning plug-in iface (`xrt_plugin_iface *`).
	const void *inst;       //!< The owning plug-in instance.
	uint32_t confidence;    //!< The screen's winning claim level (`xrt_screen::confidence`).
	const struct xrt_screen_binding *binding; //!< The binding the DP was created with.
};

/*!
 * May a segment DP made for @p was be kept for @p now? Yes when it is the same
 * screen, claimed by the same plug-in instance at the same claim level, bound
 * at the same desktop rect / mode / scale / serial / output name. A different
 * claim level (PRESENT_NOT_READY -> claimed: the backend became able to drive
 * the panel) or different bounds (the same panel re-bound at a new place) is a
 * real change: the DP is rebuilt.
 *
 * The binding's EDID physical size is deliberately NOT part of the key. On
 * macOS it is refined ~0.5-1 s after a plug-in (CoreGraphics' 598x341 mm
 * until IOKit publishes the EDID blob, then the EDID's own 600x340 mm) for the
 * same panel; rebuilding a vendor weaver (and re-acquiring its eye tracker)
 * for that is wrong.
 */
bool
comp_segments_dp_key_keeps(const struct comp_segments_dp_key *was, const struct comp_segments_dp_key *now);

/*!
 * Does a DP exist for @p screen_id?
 */
bool
comp_segments_lifecycle_is_live(const struct comp_segments_lifecycle *lc, uint64_t screen_id);

/*!
 * Every live slot as a DESTROY action, slots cleared (teardown).
 */
void
comp_segments_lifecycle_drain(struct comp_segments_lifecycle *lc, struct comp_segments_actions *out);



/*
 *
 * Window-handle ownership: the HWND follows the majority segment.
 *
 */

//! Default: how long a new majority must hold before the window handle moves (ns).
#define COMP_SEGMENTS_DEFAULT_HANDOFF_HOLD_NS (500ull * 1000ull * 1000ull)

//! Default: the margin a challenger's area must beat the owner's by, in percent
//! of the window's on-screen area (20 = a 60/40 split between two screens).
#define COMP_SEGMENTS_DEFAULT_HANDOFF_MARGIN_PCT 20u

/*!
 * The segment holding most of the window: the largest window-px area; an exact
 * tie goes to the primary screen, else to the earlier (leftmost) segment. The
 * same rule as `oxr_segment_views_majority`, so the screen a single view set
 * is framed from and the screen that owns the window handle agree.
 *
 * @return the index into @p t, or UINT32_MAX when @p t is empty.
 */
uint32_t
comp_segments_majority(const struct comp_segment_table *t);

/*
 * #3130: the rear depth budget's background preview (ADR-040), from the screen
 * that weaves the window.
 */

//! Which display processor answers for the desktop behind the window.
enum comp_segments_preview_src
{
	//! The session's own DP: it holds the window and weaves a part of it, or
	//! the window is mostly on the primary screen, or there is no segment table.
	COMP_SEGMENTS_PREVIEW_SESSION_DP = 0,
	//! A segment DP: the one holding the window, else the majority screen's.
	COMP_SEGMENTS_PREVIEW_SEGMENT_DP,
	//! That screen's segment is not woven (no DP, or flat 2D): no source.
	COMP_SEGMENTS_PREVIEW_NONE,
};

/*!
 * Pick the DP to ask for the background preview: the one that HOLDS the window
 * handle, if it weaves a part of the window. Only that DP can capture, and its
 * capture is of the monitor the OS says holds most of the window, whichever
 * screen the DP itself weaves. That matters in the dead band of
 * @ref comp_segments_owner_update: a small majority on another screen does not
 * move the handle, and that screen's DP stays windowless, without a capture,
 * for as long as the window stays there.
 *
 * With no such DP (the window left the holder's screen and the hand-off is
 * still to come, or nobody holds it), the DP of the majority segment
 * (@ref comp_segments_majority). A holder that weaves nothing is never asked:
 * its capture is not polled and may be old.
 *
 * One window has one rear budget, so a window straddling two screens is judged
 * over its larger part only; what lies behind the smaller part is not looked at.
 *
 * @param      t      The window's segment table (NULL / empty = the session DP).
 * @param      woven  Per segment of @p t: is a segment DP weaving it? Not read
 *                    for the primary's segment.
 * @param      holds_window  Per segment of @p t: does its screen's DP hold the
 *                    window handle? NULL = none does.
 * @param[out] out_k  The picked segment's index, UINT32_MAX for an empty table.
 */
enum comp_segments_preview_src
comp_segments_preview_pick(const struct comp_segment_table *t,
                           const bool *woven,
                           const bool *holds_window,
                           uint32_t *out_k);

/*!
 * Rebase a preview's coverage onto the whole window. A DP states it relative to
 * its canvas (xrt_dp_background_preview::canvas_u0..canvas_v1). The DP holding
 * the window handle measures the window itself, so its answer already is
 * window-normalised and must NOT come through here; a windowless DP on a split
 * weave knows only the segment it was given as its canvas, @p seg.
 *
 * @param         seg          The segment in window px.
 * @param         window_w/h   The window's client size.
 * @param[in,out] uv           {u0, v0, u1, v1}; an empty range means the whole
 *                             canvas (a DP that predates the fields).
 */
void
comp_segments_preview_to_window(const struct comp_seg_rect *seg, uint32_t window_w, uint32_t window_h, float uv[4]);

/*!
 * One generation counter over previews from several DPs. Every DP counts its
 * own, so after a change of DP an equal number would read as "the capture did
 * not change" and keep the previous screen's verdict. As long as one DP answers
 * the numbers pass through unchanged. Zero-init is valid.
 */
struct comp_segments_preview_gen
{
	bool asked;         //!< @ref screen_id and @ref dp are set
	uint64_t screen_id; //!< the screen last asked (0 = the session DP's)
	const void *dp;     //!< the DP last asked, compared and never dereferenced
	bool rebase;        //!< another DP answers from here on
	bool have_out;
	uint32_t offset;
	uint32_t last_out;
};

//! About to ask @p dp of screen @p screen_id (also when it then has no preview).
void
comp_segments_preview_gen_ask(struct comp_segments_preview_gen *g, uint64_t screen_id, const void *dp);

//! DPs were replaced: an equal pointer is not the same DP any more.
void
comp_segments_preview_gen_replaced(struct comp_segments_preview_gen *g);

//! The generation to report for the asked DP's own @p generation.
uint32_t
comp_segments_preview_gen_map(struct comp_segments_preview_gen *g, uint32_t generation);

/*!
 * #3118: the runtime's timing for one weave, as the compositor measured and
 * predicted it on the ONE chain the whole window presents through (DXGI frame
 * statistics of that swapchain). Handed to the segment manager so every
 * segment DP gets it before its process_atlas, the way the single-DP path
 * gives the session DP its set_frame_timing + set_predicted_scanout.
 */
struct comp_segments_weave_timing
{
	//! The caller filled this in; false (zero-init) = no timing, as before.
	bool valid;
	//! Measured weave->scanout residual of the last frame (0 = unknown).
	uint64_t measured_weave_ns;
	//! The refresh period of the chain's vblank grid (0 = unknown).
	uint64_t display_period_ns;
	//! #206: forward weave->scanout horizon for THIS weave (0 = no trusted grid).
	uint64_t predicted_scanout_ns;
};

/*!
 * #3118: the segment whose screen the window's vblank grid belongs to, or
 * UINT32_MAX when no segment can be named.
 *
 * A window has one swapchain, so the compositor's vblank grid (and the
 * horizon predicted from it) is the grid of the one output DXGI reports the
 * swapchain's frame statistics against: the output holding the greatest part
 * of the window. Only the screens claimed by a plug-in are in @p t, so the
 * table's largest segment is that output only when it holds MORE THAN HALF of
 * the window — then no other monitor, claimed or not, can hold more. Below
 * that (a window split evenly, or with its larger part on an unclaimed
 * monitor or off every screen) the answer is "none": every segment DP is then
 * told 0 ("no trusted grid") rather than another screen's horizon.
 *
 * @param window_w/h  The window's client size (the area the table was cut from).
 */
uint32_t
comp_segments_grid_segment(const struct comp_segment_table *t, uint32_t window_w, uint32_t window_h);

/*!
 * #3118: the timing one segment's DP is handed.
 *
 * On the grid's screen (@p on_grid) it is @p in unchanged — the residual,
 * the period and the forward horizon are all measured on that screen's
 * vblanks; a missing period falls back to @p own_period_ns. On any other
 * screen the residual and the horizon are 0 (they were measured on another
 * screen's vblanks: the DP keeps its own heuristic) and the period is that
 * screen's own, @p own_period_ns (0 = unknown).
 *
 * @param own_period_ns  The segment screen's own refresh period, 0 = unknown.
 */
/*!
 * #3118: format, for the lifecycle log, what each segment's DP is told: the
 * session DP (the compositor feeds it), not woven, the forward horizon (the
 * grid's screen), or horizon 0 and why; and where its period comes from.
 *
 * @param grid_k            comp_segments_grid_segment's answer.
 * @param woven             Parallel to @p t: the segment is woven this frame.
 * @param own_period_known  Parallel to @p t, or NULL: the screen's own period is known.
 */
void
comp_segments_timing_format(const struct comp_segment_table *t,
                            uint32_t grid_k,
                            const bool *woven,
                            const bool *own_period_known,
                            char *buf,
                            size_t size);

static inline struct comp_segments_weave_timing
comp_segments_weave_timing_for(const struct comp_segments_weave_timing *in, bool on_grid, uint64_t own_period_ns)
{
	struct comp_segments_weave_timing out = {0};
	out.valid = in != NULL && in->valid;
	if (!out.valid) {
		return out;
	}
	if (on_grid) {
		out = *in;
		if (out.display_period_ns == 0) {
			out.display_period_ns = own_period_ns;
		}
		return out;
	}
	out.display_period_ns = own_period_ns;
	return out;
}

/*!
 * #2245 (ADR-047 Amendment 9): the refresh rate a window is paced at — that of
 * the screen holding most of it (@ref comp_segments_majority over
 * @ref comp_segments_compute, so the same screen a single view set is framed
 * from and the same tie rule).
 *
 * @p primary_hz is returned whenever the answer would be the primary screen's,
 * or is unknown: the window is on no screen, its majority screen is the
 * primary, or that screen's rate is not known (<= 0). The caller passes the
 * period it uses today, so a window on the primary screen keeps exactly that
 * value rather than a re-read of the same monitor.
 *
 * @param window_desktop  The window's client area in desktop coordinates.
 * @param screens         The screens (desktop rect + primary flag are read).
 * @param screen_hz       Parallel to @p screens: each one's current refresh rate, 0 = unknown.
 * @param screen_count    Number of screens.
 * @param primary_hz      The primary screen's period-defining rate (today's value).
 * @param[out] out_screen_index  Optional: the majority screen's index into
 *                        @p screens, UINT32_MAX when the window is on none.
 */
float
comp_segments_window_refresh_hz(const struct comp_seg_rect *window_desktop,
                                const struct comp_segments_screen *screens,
                                const float *screen_hz,
                                uint32_t screen_count,
                                float primary_hz,
                                uint32_t *out_screen_index);

/*!
 * #2245 (ADR-047 Amendment 9, the phase-A adapter gate): may a window or a
 * segment be paced at its screen's own rate? Only when that screen is scanned
 * out by the SAME adapter the presenting chain (or the segment DP's device)
 * lives on. Until each screen has its own output adapter (phase B), a screen
 * scanned out by another adapter is reached through a cross-adapter copy and
 * a DWM composition, so pacing it faster than the primary is wasted work.
 *
 * @param screen_hz            The screen's current rate (0 = unknown).
 * @param screen_adapter_luid  The adapter scanning that screen out (packed LUID, 0 = unknown).
 * @param chain_adapter_luid   The adapter the chain / DP device lives on (packed LUID, 0 = unknown).
 * @param primary_hz           Today's (the primary's) rate.
 * @param[out] out_other_adapter  Optional: true when both adapters are known
 *                             and differ — the case the caller logs.
 * @return @p screen_hz when the adapters are known and equal and the rate is
 *         known; @p primary_hz otherwise (an unknown adapter is not proof of
 *         a local present).
 */
float
comp_segments_gated_refresh_hz(float screen_hz,
                               uint64_t screen_adapter_luid,
                               uint64_t chain_adapter_luid,
                               float primary_hz,
                               bool *out_other_adapter);

/*!
 * #3118 (ADR-047 Amendment 9 rules 1, 3 and 4, after a move): the frame
 * period of a window whose presenting chain can follow it to another screen.
 * One value in force, @ref hz, updated from each observation of the window's
 * majority screen:
 *   - on the head panel: the head panel's rate read at create (rule 3, never
 *     a re-read of the same monitor);
 *   - on another screen: that screen's own rate when it is scanned out by the
 *     adapter the chain lives on, else the head panel's rate (rule 4, through
 *     @ref comp_segments_gated_refresh_hz; an unknown rate or adapter counts
 *     as "another").
 * Pure: the caller reads the OS (rates, adapters) and acts on a change.
 */
struct comp_segments_period_follow
{
	//! The rate in force, Hz (0 = not seeded yet).
	float hz;
	//! The last answer was rule 4's fallback (the screen is on another adapter).
	bool other_adapter;
};

/*!
 * Seed the rate in force without reporting a change (the value the session
 * was created with). @p hz <= 0 leaves it unseeded.
 */
void
comp_segments_period_follow_seed(struct comp_segments_period_follow *f, float hz);

/*!
 * One observation. Returns true when the rate in force changed by at least
 * half a hertz (EnumDisplaySettings reads whole hertz; the caller logs, and
 * hands the new period to the DPs, the predictor and the tier). Nothing
 * changes, and false is returned, while the head panel's rate is unknown.
 *
 * @param on_head_panel    The window's majority screen is the head panel.
 * @param head_hz          The head panel's rate read at create (0 = unknown).
 * @param screen_hz        The majority screen's current rate (0 = unknown).
 * @param screen_luid      The adapter scanning that screen out (packed, 0 = unknown).
 * @param chain_luid       The adapter the presenting chain lives on (packed, 0 = unknown).
 * @param[out] out_old_hz  Optional: the rate in force before this call.
 */
bool
comp_segments_period_follow_update(struct comp_segments_period_follow *f,
                                   bool on_head_panel,
                                   float head_hz,
                                   float screen_hz,
                                   uint64_t screen_luid,
                                   uint64_t chain_luid,
                                   float *out_old_hz);

/*!
 * #2245: the refresh rate of the screen in @p screens whose desktop rect holds
 * the centre of @p screen_desktop — how a registry screen (a segment's) finds
 * its OS monitor's rate. 0 when none holds it or its rate is unknown.
 */
float
comp_segments_screen_refresh_hz(const struct comp_seg_rect *screen_desktop,
                                const struct comp_segments_screen *screens,
                                const float *screen_hz,
                                uint32_t screen_count);

/*!
 * Which screen's display processor holds the window's real handle (the
 * vendor's drag phase-snap and window-scoped behaviour follow it). Every other
 * segment's DP is windowless and is phased by `set_present_origin`.
 *
 * Starts on the primary screen. A hand-off to another screen is due only when
 *   - that screen holds the majority (@ref comp_segments_majority),
 *   - its area beats the current owner's by at least `margin_pct` percent of
 *     the window's on-screen area (an absent owner counts as 0), and
 *   - both have held continuously for `hold_ns`.
 * The margin is a dead band around the seam and the hold rides out a drag, so
 * a window dragged back and forth across a seam never flaps the handle (a
 * hand-off rebuilds two DPs). A target that could not take the handle is not
 * retried until the majority leaves it. A screen with no DP factory is never a
 * target (its segment is flat 2D).
 */
struct comp_segments_owner
{
	uint64_t hold_ns;
	uint32_t margin_pct;
	//! The screen whose DP holds the handle; 0 = none (a failed hand-off).
	uint64_t owner_id;
	//! The challenger being timed, 0 = none.
	uint64_t candidate_id;
	uint64_t candidate_since_ns;
	//! A target whose hand-off failed; skipped until it stops being the challenger.
	uint64_t failed_id;
};

/*!
 * Initialise with the primary screen as the owner. 0 for either threshold
 * selects the default.
 */
void
comp_segments_owner_init(struct comp_segments_owner *o, uint64_t primary_id, uint64_t hold_ns, uint32_t margin_pct);

/*!
 * Advance one metric update with the current table at @p now_ns.
 *
 * @return the screen id the handle should move to now, or 0 for no change. The
 *         caller performs the hand-off and reports it with
 *         @ref comp_segments_owner_set_result.
 */
uint64_t
comp_segments_owner_update(struct comp_segments_owner *o, const struct comp_segment_table *t, uint64_t now_ns);

/*!
 * Report a hand-off's outcome: @p owner_id is the screen whose DP holds the
 * handle afterwards (the target on success; the old owner after a rollback;
 * 0 when no DP holds it). @p ok false latches @p target_id as failed.
 */
void
comp_segments_owner_set_result(struct comp_segments_owner *o, uint64_t target_id, bool ok, uint64_t owner_id);

/*!
 * During a window-handle hand-off, does the OLD owner need a windowless
 * replacement DP before its DP (which holds the window) is destroyed? A weaver
 * is one-per-window and a live DP's window cannot be re-pointed, so the old
 * owner's DP must go; this says whether something must take its place:
 *   - the primary screen always keeps a DP (it is the session's own DP), and
 *   - another screen keeps one only while the window still covers it and its
 *     plug-in can make a per-screen DP (else its segment is flat 2D anyway).
 *
 * The rule the D3D11 manager's hwnd_handoff applies inline; the Vulkan manager
 * (comp_vk_native_segments) shares it from here.
 *
 * @param t                 The current segment table.
 * @param owner_id          The screen whose DP holds the window now (0 = none).
 * @param owner_is_primary  That screen is the primary (system-default) one.
 * @param owner_has_factory That screen's plug-in has the per-screen factory.
 */
bool
comp_segments_owner_needs_windowless_replacement(const struct comp_segment_table *t,
                                                 uint64_t owner_id,
                                                 bool owner_is_primary,
                                                 bool owner_has_factory);

/*!
 * The screen list a rebuild is about to take, as the hand-back needs it: the
 * screens it lists, the plug-in that wins each, and the one carrying
 * SYSTEM_DEFAULT (the session re-anchors that flag on the session DP's home
 * screen, or puts it on none when the home is gone or re-claimed —
 * u_screen_home). Fill it with @ref comp_segments_next_list_add.
 */
struct comp_segments_next_list
{
	uint64_t ids[COMP_SEGMENTS_MAX_SCREENS];
	char plugin_ids[COMP_SEGMENTS_MAX_SCREENS][COMP_SEGMENTS_ID_MAX];
	uint32_t count;
	uint64_t default_id; //!< 0 = no screen carries SYSTEM_DEFAULT
};

//! Append one screen of the next list (ignored past @ref COMP_SEGMENTS_MAX_SCREENS).
void
comp_segments_next_list_add(struct comp_segments_next_list *nl, uint64_t id, const char *plugin_id, bool is_default);

//! What the window handle does before a screen-list rebuild (@ref comp_segments_handback_decide).
enum comp_segments_handback
{
	//! The next list keeps the home screen, re-claims it, or lists its
	//! plug-in under another screen id (or there is no next list, a
	//! teardown): back to the home screen's DP, as before (a no-op when it
	//! holds the window already).
	COMP_SEGMENTS_HANDBACK_HOME = 0,
	//! Home unplugged: the screen holding the window is listed and its DP is
	//! ready. The window stays on that DP, which moves into the session's
	//! primary slot (nothing is re-made).
	COMP_SEGMENTS_HANDBACK_STAY,
	//! Home unplugged: the window moves to the listed screen with a ready DP
	//! that the window covers most, and that screen's new window-holding DP
	//! takes the primary slot.
	COMP_SEGMENTS_HANDBACK_MOVE,
	//! Home unplugged and no listed screen has a ready DP: the window stays
	//! on the DP that holds it (moved into the primary slot when it is a
	//! segment's), and no DP is made for the departed screen.
	COMP_SEGMENTS_HANDBACK_NO_READY,
};

/*!
 * ADR-047 Amendment 8, home gone (#2305): where the window handle goes before
 * a manager rebuilds on @p next. Pure.
 *
 * The old rule always handed the window back to the home screen's DP. When the
 * home panel is unplugged, that is a fresh DP for a panel that is not there:
 * on Windows hardware it never became ready, wove nothing and reported no
 * geometry, so the laptop showed one eye of a whole-panel frustum. Now:
 *   - @p next is NULL, or the home is not unplugged: HOME. "Unplugged" is the
 *     session's own keep condition (u_screen_home: gone and its plug-in
 *     unlisted): the home's id is not in @p next AND no screen of @p next is
 *     won by the home's plug-in. A home re-claimed by another plug-in, or its
 *     panel listed under a new (position-derived) id, is still there: the
 *     window goes back to the home's DP as before;
 *   - else the window's holder (@p owner_index, not the home) is listed and
 *     @p ready: STAY;
 *   - else the listed, @p ready screen (not the home) with the largest share of
 *     the window in @p last (ties and no share: the lowest index): MOVE;
 *   - else NO_READY.
 *
 * @param screens        The manager's screens (indexed like @p ready); the
 *                       home's comp_segments_screen::plugin_id is its plug-in.
 * @param screen_count   How many.
 * @param primary_index  The home screen's index (the session DP's screen);
 *                       out of range = no segmentation, HOME.
 * @param owner_index    The screen whose DP holds the window, -1 = none.
 * @param ready          Per screen: it has a live DP that reports its screen's
 *                       geometry (the window metrics need it). Ignored for the
 *                       home.
 * @param last           The last segment table (the window's share per
 *                       screen); NULL = no share known.
 * @param next           The list the rebuild takes; NULL = none (a teardown).
 * @param[out] out_target The screen the window ends on: the holder for STAY,
 *                       the new screen for MOVE, the holder for NO_READY (it
 *                       may be the home itself; -1 when no DP holds the
 *                       window); -1 for HOME.
 */
enum comp_segments_handback
comp_segments_handback_decide(const struct comp_segments_screen *screens,
                              uint32_t screen_count,
                              uint32_t primary_index,
                              int owner_index,
                              const bool *ready,
                              const struct comp_segment_table *last,
                              const struct comp_segments_next_list *next,
                              int *out_target);

//! A short word for @p h ("home", "stay", "move", "no ready screen").
const char *
comp_segments_handback_str(enum comp_segments_handback h);

/*!
 * ADR-047 Amendment 8 (#2305): what sits in the session's primary slot while
 * the home screen is unplugged. Compositor-owned and kept across manager
 * rebuilds (a rebuild makes a new manager); the segment managers write it.
 */
struct comp_segments_away
{
	//! The screen whose DP holds the slot instead of the home's; 0 = the home's own DP.
	uint64_t screen_id;
	//! That DP's plug-in.
	char plugin_id[COMP_SEGMENTS_ID_MAX];
	//! The departed home screen (for the logs) and its plug-in: a screen
	//! that plug-in wins again is the panel back.
	uint64_t home_id;
	char home_plugin_id[COMP_SEGMENTS_ID_MAX];
	//! 1 while @ref screen_id is set: the slot holds another screen's DP. The
	//! one field read off the compositor's thread (the session's locate, #2305),
	//! so it is a 32-bit flag written with the record, not the 64-bit id.
	xrt_atomic_s32_t slot_other;
};

//! What @ref comp_segments_away_decide picks.
enum comp_segments_away_pick
{
	//! Nothing stands in: the slot keeps its DP and nothing is segmented.
	COMP_SEGMENTS_AWAY_NONE = 0,
	//! The home's plug-in wins a screen again under another id: the panel is back.
	COMP_SEGMENTS_AWAY_PANEL_BACK,
	//! The slot's own screen left too: a listed screen takes its place.
	COMP_SEGMENTS_AWAY_HOLDER_GONE,
};

/*!
 * ADR-047 Amendment 8, home gone (#2305): a screen list without the home's
 * default arrives while the session's primary slot holds another screen's DP.
 * Which listed screen stands in for the home, as the manager's primary? Pure.
 *
 * The hand-back took the window off the home because it was unplugged: its
 * id not listed AND its plug-in winning no screen. Its plug-in winning a
 * screen again is the panel back — a serial-less panel's id is
 * position-derived, so a panel alone at (0, 0) comes back under another id
 * than the one it left with:
 *   - @p next carries a default (the home itself is back), nothing is away, or
 *     @p next is NULL: NONE;
 *   - the home's plug-in wins exactly one listed screen that @p can_make a DP:
 *     PANEL_BACK, that screen (it may be the slot's own screen already). Two
 *     or more: not decided here, as if it won none;
 *   - else the slot's screen is listed: NONE (it keeps the slot, as before);
 *   - else the slot's DP is a departed screen's: HOLDER_GONE, the OS primary
 *     screen if it @p can_make a DP (the OS moves a departed monitor's
 *     windows there), else the first listed one that can;
 *   - else NONE.
 *
 * @param away       The compositor's record; NULL = none.
 * @param next       The list the manager is being built from.
 * @param can_make   Parallel to @p next: the screen is placed on the desktop
 *                   and its plug-in can make a per-screen DP for this API.
 * @param os_primary Parallel to @p next: the OS's primary monitor.
 * @param[out] out_index The pick's index into @p next, -1 for NONE.
 */
enum comp_segments_away_pick
comp_segments_away_decide(const struct comp_segments_away *away,
                          const struct comp_segments_next_list *next,
                          const bool *can_make,
                          const bool *os_primary,
                          int *out_index);

/*!
 * Record that screen @p screen_id's DP (plug-in @p plugin_id) holds the slot
 * now. The home is kept from the first record (a stand-in that leaves in
 * turn does not become "the home"); @p home_id / @p home_plugin_id fill it
 * only when nothing was away yet.
 */
void
comp_segments_away_set(struct comp_segments_away *away,
                       uint64_t screen_id,
                       const char *plugin_id,
                       uint64_t home_id,
                       const char *home_plugin_id);

//! The home's own DP is back in the slot: clear the record.
void
comp_segments_away_clear(struct comp_segments_away *away);

/*!
 * Whether the session's primary slot holds another screen's DP: the window was
 * handed to a ready screen at the bound, or a stand-in serves the home (ADR-047
 * Amendment 8, #2305). Safe to call from any thread; NULL reads as false.
 */
bool
comp_segments_away_slot_other(const struct comp_segments_away *away);


/*
 *
 * Deferred release.
 *
 */

//! Capacity of a @ref comp_segments_retire list.
#define COMP_SEGMENTS_RETIRE_MAX 64

/*!
 * Objects a segment no longer needs, held until no submitted work can still
 * reference them. The in-process Vulkan compositor's repaint ("fill") parks on
 * its fence with the compositor lock RELEASED (#1264 S1), so the app thread can
 * run a metric update — and want to destroy a segment DP or an input image —
 * while that fill's command buffer is still executing on the GPU. Releases go
 * here instead and are handed back only when the caller says it is safe.
 *
 * Items are opaque 64-bit handles with a caller-defined kind.
 */
struct comp_segments_retire
{
	uint32_t count;
	uint32_t kinds[COMP_SEGMENTS_RETIRE_MAX];
	uint64_t items[COMP_SEGMENTS_RETIRE_MAX];
};

/*!
 * Queue @p item. False when the list is full (the caller must then either
 * release now, if that is safe, or keep the object).
 */
bool
comp_segments_retire_push(struct comp_segments_retire *r, uint32_t kind, uint64_t item);

/*!
 * Hand back everything queued, oldest first, and empty the list — but only when
 * @p safe; otherwise nothing moves and 0 is returned. At most @p cap items are
 * returned per call (the rest stay queued).
 */
uint32_t
comp_segments_retire_take(struct comp_segments_retire *r,
                          bool safe,
                          uint32_t *out_kinds,
                          uint64_t *out_items,
                          uint32_t cap);

#ifdef __cplusplus
}
#endif
