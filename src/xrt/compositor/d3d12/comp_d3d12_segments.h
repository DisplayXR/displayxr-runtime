// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-screen segment display processors for the in-process D3D12
 *         compositor (multi-screen M6, ADR-047 D2 on Windows).
 * @ingroup comp_d3d12
 *
 * The D3D12 twin of d3d11/comp_d3d11_segments.h (itself the twin of
 * vk_native/comp_vk_native_segments.h). A window whose canvas covers several
 * monitors is woven per segment: each segment (canvas ∩ screen, see
 * util/comp_segments.h) gets the display processor of ITS screen, a
 * pre-cropped plain 2D atlas holding exactly that segment's views,
 * `canvas = segment rect`, and its own present origin; the results land in the
 * one DXGI back buffer, all recorded onto the compositor's one weave command
 * list. A segment with no DP for its screen (a plug-in without
 * `create_dp_d3d12_for_screen`), or whose DP needs 1:1 pixels on a resampled
 * screen, gets a flat 2D blit of one view instead.
 *
 * The session's primary DP (`comp_d3d12_compositor::display_processor`, the
 * one holding the real HWND and so the vendor's drag phase-snap) keeps weaving
 * the primary screen's segment and keeps owning everything view-related. A
 * window entirely on the primary screen never enters this module's record
 * path: that case stays byte-for-byte the single-DP path.
 *
 * GPU lifetime: every weave of the in-process D3D12 compositor ends in a full
 * wait on its queue, so by the time the next weave runs this module's update
 * nothing it recorded is still in flight — retired DPs, crop textures and the
 * descriptors are released or rewritten there without a deferred-release list.
 *
 * Design note: docs/architecture/comp-segments.md (§ Windows / D3D12).
 */
#pragma once

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_display_processor_d3d12.h"
#include "xrt/xrt_screen.h"
#include "util/comp_segments.h"

#ifdef __cplusplus
extern "C" {
#endif

struct xrt_rendering_mode;

struct comp_d3d12_segments;
struct comp_d3d12_renderer;

/*!
 * Create the segment manager. Only the small SRV descriptor heap is allocated
 * up front; nothing else until a segment needs it.
 *
 * @param d3d12_device  The device segment DPs and crop textures are created on
 *                      (ID3D12Device*, borrowed).
 * @param d3d12_queue   The queue handed to new segment DPs
 *                      (ID3D12CommandQueue*, borrowed).
 */
struct comp_d3d12_segments *
comp_d3d12_segments_create(void *d3d12_device, void *d3d12_queue);

/*!
 * Tear down every segment DP, crop texture and the descriptor heap. The caller
 * guarantees no weave is in flight (the repaint thread is stopped and the GPU
 * is idle).
 */
void
comp_d3d12_segments_destroy(struct comp_d3d12_segments **segs_ptr);

/*!
 * Hand over the system's screens and DP registry. Segmentation is enabled only
 * when at least two screens are listed, the registry knows the system-default
 * screen, and @p pinned_display_id is 0 (`XrSessionDisplayBindingDXR` pins a
 * session to one display, which turns segmentation off).
 */
void
comp_d3d12_segments_set_screens(struct comp_d3d12_segments *segs,
                                const struct xrt_screen_list *list,
                                const struct xrt_system_compositor_info *info,
                                uint64_t pinned_display_id);

//! Is segmentation possible at all for this session?
bool
comp_d3d12_segments_enabled(const struct comp_d3d12_segments *segs);

//! #2218: would this window take the split path (not wholly on the primary screen)? Pure; see the D3D11 twin.
bool
comp_d3d12_segments_would_split(const struct comp_d3d12_segments *segs,
                                const struct comp_seg_rect *window_desktop,
                                const struct comp_seg_rect *canvas);

/*!
 * One metric update: recompute the segment table for the window, run the DP
 * lifecycle (create/destroy secondary DPs with hysteresis), log a table change
 * once at INFO. Call once per weave, before deciding which path records.
 *
 * @param window_desktop  The window's client area in desktop device px.
 * @param canvas          The canvas in window px (NULL / empty = whole window).
 * @param mode_index      The head's active rendering-mode index; a change
 *                        re-reads each segment DP's resample tolerance.
 * @return true when this frame must take the split path
 *         (@ref comp_d3d12_segments_record); false = the single-DP path.
 */
bool
comp_d3d12_segments_update(struct comp_d3d12_segments *segs,
                           const struct comp_seg_rect *window_desktop,
                           const struct comp_seg_rect *canvas,
                           uint32_t mode_index);

//! Everything the split path needs about this frame.
struct comp_d3d12_segments_frame
{
	//! The open weave list (ID3D12GraphicsCommandList*).
	void *cmd_list;
	//! The DP's input this frame: the atlas cropped to content
	//! (ID3D12Resource*, plain 2D, in COMMON on entry and on return).
	void *src_resource;
	uint32_t view_width;
	uint32_t view_height;
	uint32_t tile_columns;
	uint32_t tile_rows;
	//! The format declared to the DPs (DXGI_FORMAT of the atlas).
	uint32_t src_format;
	//! The back buffer (ID3D12Resource*, in RENDER_TARGET), its RTV
	//! (D3D12_CPU_DESCRIPTOR_HANDLE::ptr) and its size.
	void *target_resource;
	uint64_t target_rtv;
	uint32_t target_width;
	uint32_t target_height;
	//! The canvas the atlas holds, window px (whole-canvas view dims above).
	struct comp_seg_rect canvas;
	/*!
	 * #1883: the partition @ref src_resource's pixels were PAINTED with — a
	 * routed (M3) frame's per-segment mosaic, recorded with the frame. Each
	 * segment's views are cropped from where they were painted and woven over
	 * the live segment, never cut at the live seam. NULL / count 0 = one view
	 * set (unrouted): the live partition is exact.
	 */
	const struct comp_segments_content *content;
	//! Clear alpha for the target outside every segment; also re-declared to
	//! segment DPs when it changes.
	bool transparent_background;
	//! The session's primary DP (weaves the primary screen's segment). The
	//! caller has already fed it this frame's background and timing.
	struct xrt_display_processor_d3d12 *primary_dp;
	//! For the flat-2D fill (comp_d3d12_renderer_blit_rect).
	struct comp_d3d12_renderer *renderer;
	/*!
	 * ADR-047 Amendment 10: crop and draw each NON-primary segment as ITS
	 * screen's entry for @ref active_slot (comp_segments_view_size_segment_grid,
	 * the screen's table from the per-screen registry), and tell its DP the
	 * entry (set_output_entry) on change. False (zero-init) keeps every
	 * segment in the session's grid, as before.
	 */
	bool screen_entries;
	//! The app's run-time slot this frame (0 = 2D, 1 = the 3D mode); read
	//! with @ref screen_entries.
	uint32_t active_slot;
	/*!
	 * #3118: this weave's timing on the window's chain (the values the
	 * caller handed the session DP, the horizon read once). Every
	 * non-primary segment DP gets set_frame_timing + set_predicted_scanout
	 * from it (comp_segments_weave_timing_for): the forward horizon only on
	 * the screen the chain's vblank grid belongs to
	 * (comp_segments_grid_segment), 0 elsewhere. No per-screen refresh is
	 * known on this tier, so a screen off the grid gets period 0 (unknown).
	 * Zero-init = no timing, as before.
	 */
	struct comp_segments_weave_timing weave_timing;
};

/*!
 * Record the split frame onto @ref comp_d3d12_segments_frame::cmd_list: clear
 * the target, crop each segment's views out of the atlas, run each segment's
 * DP over its canvas (primary first, then left to right), and blit flat 2D
 * into the segments that cannot be woven. Leaves the back buffer bound as the
 * render target, viewport + scissor = the whole target.
 *
 * @return true if at least one DP wove.
 */
bool
comp_d3d12_segments_record(struct comp_d3d12_segments *segs, const struct comp_d3d12_segments_frame *f);

/*!
 * The session-wide hardware 2D/3D mode. Each segment DP's lens wish follows
 * it on the screens the window covers and is 2D on a screen the window has
 * wholly left for the hand-off's 0.5 s dwell
 * (#2247, comp_segments_cover_dwell): sent to each live DP on a
 * change and to every newly created one. The primary DP gets its wish from
 * the compositor's own request path, gated by @ref comp_d3d12_segments_primary_covered.
 * Weave thread, after the update.
 */
void
comp_d3d12_segments_set_display_mode(struct comp_d3d12_segments *segs, bool enable_3d);

/*!
 * #2671: the session's window-visibility tracker, borrowed (NULL = every part
 * visible). @ref comp_d3d12_segments_set_display_mode then also holds a screen's
 * DP at 2D while the window's part on that screen is hidden
 * (u_window_visibility_screen_hidden), and restores the session's mode when
 * it is seen again. Weave thread, before each set_display_mode.
 */
struct u_window_visibility;
void
comp_d3d12_segments_set_visibility(struct comp_d3d12_segments *segs, const struct u_window_visibility *vis);


/*!
 * #2247: does the window cover the PRIMARY screen, per the last update's
 * table and the hand-off's 0.5 s dead band (comp_segments_cover_dwell:
 * uncovered only after that long off it, covered again at once)? True when segmentation is off or the table is empty (no coverage
 * information), so a window wholly on the primary keeps the shipped
 * behaviour. Weave thread.
 */
bool
comp_d3d12_segments_primary_covered(const struct comp_d3d12_segments *segs);

/*!
 * The predicted eyes of screen @p screen_id's segment DP, in that screen's
 * display space. Thread-safe against the weave creating or destroying segment
 * DPs. False when the screen has no segment DP (the primary's eyes come from
 * the session's own DP).
 */
bool
comp_d3d12_segments_get_eyes(struct comp_d3d12_segments *segs, uint64_t screen_id, struct xrt_eye_positions *out);

/*!
 * Multi-screen M3: the last update's segment table as per-segment view
 * metrics (geometry, each screen's physical size + nominal viewer, whether it
 * is woven). Eyes are NOT filled — they are predicted per query
 * (@ref comp_d3d12_segments_get_eyes).
 *
 * @return false when the last update did not split the window, or split it
 *         into more than XRT_MAX_SEGMENTS segments (one view set then).
 */
bool
comp_d3d12_segments_get_metrics(const struct comp_d3d12_segments *segs,
                                const struct comp_seg_rect *window_desktop,
                                const struct comp_seg_rect *canvas,
                                bool primary_has_dp,
                                struct xrt_segment_metrics *out);

/*!
 * ADR-047 Amendment 10: advance the view-size state with the window's current
 * placement (its own segment table, so it runs also on frames that do not
 * split — zero-copy on the session screen — and the size follows the window
 * back) and recompute the effective table the app is told: invalid while the
 * window is on the session screen (the head device's table stands), else the
 * covered screens' tables after a 0.5 s dwell (majority with Amendment 2's
 * 20 % dead band). One WARN per change, the same wording on every
 * compositor (comp_segments_view_size_log_change). Weave thread.
 *
 * @param head_modes, head_count  The head device's presented table.
 * @param max_views    The most views one view set of the session carries (0 = no limit).
 * @param cap_w, cap_h The instance's worst-case atlas (0 = no clamp).
 * @return true when the effective table changed.
 */
bool
comp_d3d12_segments_update_view_size(struct comp_d3d12_segments *segs,
                                     const struct comp_seg_rect *window_desktop,
                                     const struct comp_seg_rect *canvas,
                                     const struct xrt_rendering_mode *head_modes,
                                     uint32_t head_count,
                                     uint32_t max_views,
                                     uint32_t cap_w,
                                     uint32_t cap_h);

/*!
 * ADR-047 Amendment 10: the effective table (see
 * @ref comp_d3d12_segments_update_view_size). Any thread. Returns its validity.
 */
bool
comp_d3d12_segments_get_effective_table(struct comp_d3d12_segments *segs, struct xrt_effective_mode_table *out);

/*!
 * #2218 (#4): publish the session's local zone mask to every segment DP that
 * is not the session's own (the primary, which the compositor publishes to
 * itself). The vendor's local-zone verdict is per PANEL, so each segment DP
 * receives the mask CROPPED to its segment (@ref comp_segments_mask_crop_rect),
 * tagged with a generation that changes with the mask generation and the crop
 * rect. A segment DP without local-zone support, or a screen the window has
 * left, is cleared instead. The D3D12 twin of
 * comp_d3d11_segments_publish_zone_mask.
 *
 * Call AFTER the weave's fence wait (the same contract as the primary's
 * publish): @p mask_resource (ID3D12Resource*, R8_UNORM, spanning the window,
 * on the manager's device) is GPU-complete and in PIXEL_SHADER_RESOURCE, and
 * is left there. The crop runs on a private list and waits (bounded) here.
 *
 * @param mask_w/mask_h  Mask dimensions (mask px; may differ from the window).
 * @param win_w/win_h    The client window in window px (the mask's extent).
 * @param seq            The mask content generation (zone_publish_seq).
 */
void
comp_d3d12_segments_publish_zone_mask(struct comp_d3d12_segments *segs,
                                      void *mask_resource,
                                      uint32_t mask_w,
                                      uint32_t mask_h,
                                      uint32_t win_w,
                                      uint32_t win_h,
                                      uint64_t seq);

/*!
 * #2218 (#4): withdraw the zone mask from every segment DP that has one
 * published. Idempotent; a manager with nothing published is a no-op.
 */
void
comp_d3d12_segments_clear_zone_mask(struct comp_d3d12_segments *segs);

#ifdef __cplusplus
}
#endif
