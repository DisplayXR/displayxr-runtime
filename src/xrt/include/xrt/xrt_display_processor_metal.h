// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Header for @ref xrt_display_processor_metal interface.
 *
 * Metal variant of the display processor abstraction for vendor-specific
 * atlas-to-display output processing (interlacing, SBS, anaglyph, etc.).
 *
 * Unlike the D3D11 variant, this interface operates on Metal resources:
 * - Input is an atlas texture (id<MTLTexture>)
 * - Output goes to a provided render command encoder or texture
 * - Uses Metal command buffers rather than immediate-mode context
 *
 * @author David Fattal
 * @ingroup xrt_iface
 */

#pragma once

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_display_color.h"
#include "xrt/xrt_display_zones.h"
#include "xrt/xrt_display_scanout.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h> // offsetof — used by the ABI tripwire at the end of this header

#ifdef __cplusplus
extern "C" {
#endif

// Forward declarations for types used by optional vtable methods.
struct xrt_eye_positions;
struct xrt_window_metrics;
struct xrt_dp_background_preview;

/*!
 * @interface xrt_display_processor_metal
 *
 * Metal display output processor that converts an atlas
 * texture into the final display output format.
 *
 * The compositor calls process_atlas() after rendering the view
 * pair into an atlas texture. The display processor writes the final
 * output to the provided render target texture.
 *
 * @ingroup xrt_iface
 */
struct xrt_display_processor_metal
{
	/*!
	 * `sizeof(struct xrt_display_processor_metal)` at the plug-in's compile
	 * time. Set by the plug-in factory; the runtime treats any slot at/past
	 * this offset as absent (NULL). 8-byte header (with @ref reserved_0) so
	 * @ref process_atlas lands at offset 8 on 64- and 32-bit. See ADR-020.
	 */
	uint32_t struct_size;

	/*! Reserved for alignment / future flags. Must be 0. */
	uint32_t reserved_0;

	/*!
	 * Process an atlas texture into the final display output.
	 *
	 * **Atlas tile order (#1625).** View `i` occupies the tile at column
	 * `i % tile_columns`, row `i / tile_columns`, counting rows DOWNWARD from
	 * the TOP edge of the atlas **as displayed** — view 0 is the top-left tile,
	 * on every backend and every platform. X never needs this statement: no
	 * graphics API flips X.
	 *
	 * This API addresses texel row 0 at the **top**, so the rule is literal
	 * here: view `i`'s tile begins at texel row
	 * `(i / tile_columns) * view_height`, and tile row `r` occupies
	 * `v ∈ [r/tile_rows, (r+1)/tile_rows]`.
	 *
	 * OpenGL is the one API where "as displayed" needs translating — a GL
	 * framebuffer's origin is the BOTTOM-left, so there `v = 0` is the bottom
	 * and tile row `r` occupies `v ∈ [1 − (r+1)/tile_rows, 1 − r/tile_rows]`.
	 * A DP ported between the two must flip the row index, not just the
	 * sampler. Full contract: `docs/specs/runtime/multiview-tiling.md`.
	 *
	 * @param      xdp              Pointer to self.
	 * @param      command_buffer   Metal command buffer (id<MTLCommandBuffer>).
	 * @param      atlas_texture   Atlas texture (id<MTLTexture>).
	 * @param      view_width       Width of one eye view in pixels.
	 * @param      view_height      Height of one eye view in pixels.
	 * @param      tile_columns     Number of tile columns in the atlas layout.
	 * @param      tile_rows        Number of tile rows in the atlas layout.
	 * @param      format           MTLPixelFormat of the atlas texture (as uint32_t).
	 *                              Atlas *encoding state* (ADR-021) is conveyed via
	 *                              @ref set_atlas_encoding, not this format.
	 * @param      target_texture   Output render target (id<MTLTexture>).
	 * @param      target_width     Width of the output render target in pixels.
	 * @param      target_height    Height of the output render target in pixels.
	 * @param      canvas_offset_x  Canvas left edge in window client-area pixels (0 = no offset).
	 * @param      canvas_offset_y  Canvas top edge in window client-area pixels (0 = no offset).
	 * @param      canvas_width     Canvas width in pixels (0 = fills full window/target).
	 * @param      canvas_height    Canvas height in pixels (0 = fills full window/target).
	 */
	void (*process_atlas)(struct xrt_display_processor_metal *xdp,
	                       void *command_buffer,
	                       void *atlas_texture,
	                       uint32_t view_width,
	                       uint32_t view_height,
	                       uint32_t tile_columns,
	                       uint32_t tile_rows,
	                       uint32_t format,
	                       void *target_texture,
	                       uint32_t target_width,
	                       uint32_t target_height,
	                       int32_t canvas_offset_x,
	                       int32_t canvas_offset_y,
	                       uint32_t canvas_width,
	                       uint32_t canvas_height);

	/*!
	 * Get predicted eye positions from vendor eye tracking SDK.
	 * Optional — NULL means not supported.
	 */
	bool (*get_predicted_eye_positions)(struct xrt_display_processor_metal *xdp,
	                                    struct xrt_eye_positions *out_eye_pos);

	/*!
	 * Get window metrics for adaptive FOV calculation.
	 * Optional — NULL means not supported.
	 */
	bool (*get_window_metrics)(struct xrt_display_processor_metal *xdp,
	                           struct xrt_window_metrics *out_metrics);

	/*!
	 * Request a display mode switch (2D/3D).
	 * Optional — NULL means not supported.
	 */
	bool (*request_display_mode)(struct xrt_display_processor_metal *xdp,
	                             bool enable_3d);

	/*!
	 * Query hardware 3D display state from vendor SDK.
	 * Optional — NULL means not supported.
	 */
	bool (*get_hardware_3d_state)(struct xrt_display_processor_metal *xdp,
	                              bool *out_is_3d);

	/*!
	 * Get physical display dimensions in meters.
	 * Optional — NULL means not supported.
	 */
	bool (*get_display_dimensions)(struct xrt_display_processor_metal *xdp,
	                               float *out_width_m,
	                               float *out_height_m);

	/*!
	 * Get native display pixel info (resolution and screen position).
	 * Optional — NULL means not supported.
	 */
	bool (*get_display_pixel_info)(struct xrt_display_processor_metal *xdp,
	                               uint32_t *out_pixel_width,
	                               uint32_t *out_pixel_height,
	                               int32_t *out_screen_left,
	                               int32_t *out_screen_top);

	/*!
	 * Whether this display processor passes per-pixel alpha through to its
	 * output stage. true for sim_display-style processors; false (or NULL)
	 * for Leia-style weavers.
	 * Optional — NULL means false.
	 */
	bool (*is_alpha_native)(struct xrt_display_processor_metal *xdp);

	/*!
	 * Destroy this display processor and free all resources.
	 *
	 * @param xdp Pointer to self.
	 */
	void (*destroy)(struct xrt_display_processor_metal *xdp);

	/*!
	 * Declare which atlas encoding state(s) this DP accepts at handoff
	 * (ADR-021 §3, @ref xrt_dp_color_capability). Optional — absent slot or
	 * NULL ⟹ @ref XRT_DP_COLOR_ENCODED. Appended per ADR-020.
	 */
	enum xrt_dp_color_capability (*get_handoff_color_capability)(struct xrt_display_processor_metal *xdp);

	/*!
	 * Declare the atlas encoding for the next process_atlas (ADR-021 per-frame
	 * runtime intent; out-of-band so the format arg stays real). Optional —
	 * absent slot or NULL ⟹ DP assumes @ref XRT_ATLAS_ENCODING_ENCODED.
	 */
	void (*set_atlas_encoding)(struct xrt_display_processor_metal *xdp, enum xrt_atlas_encoding atlas_encoding);

	/*!
	 * Hand the DP this frame's flattened 2D-under backdrop (#491 part 3).
	 * Called once per frame, immediately before @ref process_atlas, when the
	 * frame carries Local2D layers before the projection (the "under" layers).
	 * The runtime flattens them into a single premultiplied-RGBA Metal texture
	 * in the client-window pixel space / canvas rect and passes it here. The DP
	 * composites it OVER its captured desktop background and uses the result as
	 * the under-3D background for the NEXT process_atlas. The texture must
	 * outlive that call and be sampleable.
	 *
	 * Pass NULL (or width/height 0) to clear — desktop-only background.
	 *
	 * **macOS live desktop (#2264).** A DP that is not alpha-native gets no
	 * desktop capture of its own on macOS (every capture API there needs the
	 * Screen Recording grant, which the runtime's displayxr-desktop-capture
	 * helper holds once for all apps). While a transparent session's content
	 * is actually transparent, the runtime puts the live desktop behind the
	 * window UNDER the flattened 2D-under layers, so this texture is then the
	 * complete background: desktop, then Local2D-under, opaque wherever the
	 * capture covers the window. The DP composites the atlas OVER it, weaves,
	 * and alpha-gates. NULL ⟹ content is opaque (or no capture yet): weave
	 * without compose-under.
	 *
	 * Optional — absent slot or NULL ⟹ no-op (part-1-only behavior). Appended
	 * per ADR-020 (append-only within a major).
	 *
	 * @param xdp              Pointer to self.
	 * @param background_texture id<MTLTexture> of the flattened backdrop (or NULL to clear).
	 * @param width            Backdrop width in pixels.
	 * @param height           Backdrop height in pixels.
	 */
	void (*set_background_2d)(struct xrt_display_processor_metal *xdp,
	                          void *background_texture,
	                          uint32_t width,
	                          uint32_t height);

	/*!
	 * Select the eye-tracking control mode (MANAGED=0 / MANUAL=1) — the policy
	 * counterpart to @ref request_display_mode. See the base
	 * @ref xrt_display_processor::set_eye_tracking_mode and
	 * docs/specs/vendor/eye-tracking-modes.md. Optional — absent slot or NULL
	 * means the DP doesn't react. Appended per ADR-020 (append-only).
	 *
	 * @param xdp   Pointer to self.
	 * @param mode  0 = MANAGED, 1 = MANUAL.
	 */
	void (*set_eye_tracking_mode)(struct xrt_display_processor_metal *xdp, uint32_t mode);

	/*!
	 * Query the DP's local 2D/3D-zone capability (#224 Phase 0, ADR-027
	 * Decision 5 — Metal port of the D3D11 slot). The caller pre-sets
	 * @ref xrt_dp_local_zone_caps::struct_size; the DP writes only fields
	 * within it.
	 *
	 * Optional — absent slot (older plug-in `struct_size`) or NULL ⟹ legacy
	 * DP: the runtime keeps the global request_display_mode path (tier-1
	 * fallback) and never calls the zone publish methods. Appended per
	 * ADR-020 (append-only within a major).
	 *
	 * @param      xdp       Pointer to self.
	 * @param[out] out_caps  Filled by the DP (struct_size pre-set by caller).
	 * @return true if @p out_caps was filled.
	 */
	bool (*get_local_zone_caps)(struct xrt_display_processor_metal *xdp,
	                            struct xrt_dp_local_zone_caps *out_caps);

	/*!
	 * Publish this client's screen-anchored 3D-zone mask (#224 Phase 0;
	 * wish semantics per ADR-027 Decision 5 — Metal port of the D3D11
	 * slot, mask handle following this header's @ref set_background_2d
	 * id<MTLTexture> convention).
	 *
	 * The runtime owns the mask texture (r8Unorm, client-window pixels)
	 * and passes it here with all producing GPU/CPU work committed and
	 * completed — the DP samples or copies it DURING this call (on its own
	 * command buffer if it needs GPU access) and must not hold the pointer
	 * past return. @p screen_x/y/w/h anchor the mask's pixel space on the
	 * panel in physical screen pixels (post-DPI client rect). @p seq is
	 * the mask CONTENT generation — monotonic, bumped only when the
	 * published content changes (xrSubmitLocal3DZoneDXR, a wish re-raster,
	 * an explicit-wish change); same-seq publishes differ only in the
	 * screen anchor, so a vendor evaluates content once per generation.
	 *
	 * Wish semantics (ADR-027): the published R8 mask is the WISH — per-
	 * pixel M ∈ [0,1], 1 = panel physically 3D, 0 = flat, intermediate =
	 * fractional 3D-ness at the DP's discretion (declared via
	 * @ref xrt_dp_local_zone_caps::wish_fractional). The existing
	 * downsample-and-arbitrate rule (any non-zero mask pixel overlapping a
	 * hardware cell ⟹ cell 3D, OR union across clients) is the DEFAULT
	 * (conformant) quantization of the wish. The runtime republishes every
	 * frame while a mask is active; vendors coalesce per max_update_hz.
	 *
	 * Optional — absent slot or NULL ⟹ not supported (see
	 * @ref get_local_zone_caps). Appended per ADR-020.
	 *
	 * @param xdp           Pointer to self.
	 * @param mask_texture  Mask texture (id<MTLTexture>, r8Unorm).
	 * @param mask_width    Mask width in client-window pixels.
	 * @param mask_height   Mask height in client-window pixels.
	 * @param screen_x      Client-area left edge in physical screen pixels.
	 * @param screen_y      Client-area top edge in physical screen pixels.
	 * @param screen_w      Client-area width in physical screen pixels.
	 * @param screen_h      Client-area height in physical screen pixels.
	 * @param seq           Mask content generation.
	 * @return true if the publish was accepted.
	 */
	bool (*publish_local_zone_mask)(struct xrt_display_processor_metal *xdp,
	                                void *mask_texture,
	                                uint32_t mask_width,
	                                uint32_t mask_height,
	                                int32_t screen_x,
	                                int32_t screen_y,
	                                uint32_t screen_w,
	                                uint32_t screen_h,
	                                uint64_t seq);

	/*!
	 * Withdraw this client's zone contribution (#224 Phase 0) — equivalent
	 * to (and cheaper than) publishing an all-zero mask. Called when the
	 * active mask is destroyed or the session ends.
	 *
	 * Optional — absent slot or NULL ⟹ not supported. Appended per ADR-020.
	 *
	 * @param xdp Pointer to self.
	 * @return true if the clear was accepted.
	 */
	bool (*clear_local_zone_mask)(struct xrt_display_processor_metal *xdp);

	/*!
	 * Declare how much of the panel this DP's output transform covers
	 * (@ref xrt_dp_weave_scope) — i.e. whether the runtime may present it in
	 * a window at all.
	 *
	 * A GPU weaver produces final pixels for the canvas it was handed and
	 * leaves the rest of the screen alone, so it is windowable by
	 * construction: it leaves this slot NULL and the runtime reads
	 * @ref XRT_DP_WEAVE_SCOPE_CANVAS. A DP driving a display that weaves in
	 * its own hardware is instead emitting a PACKED frame (the atlas repacked
	 * into the layout its chip expects, per the tile geometry the plug-in
	 * already declares in @ref xrt_rendering_mode) and must say whether that
	 * chip can be pointed at a rectangle (@ref XRT_DP_WEAVE_SCOPE_REGION —
	 * windowed output is fine) or transforms the whole scanout
	 * (@ref XRT_DP_WEAVE_SCOPE_SCANOUT — only a panel-scoped, fullscreen
	 * presentation can be correct).
	 *
	 * The caller pre-sets @ref xrt_dp_scanout_caps::struct_size; the DP writes
	 * only fields within it and MUST zero @ref xrt_dp_scanout_caps::reserved.
	 * Cheap — queried once at DP setup, never per frame.
	 *
	 * Optional — absent slot (older plug-in `struct_size`), NULL, or a false
	 * return all mean @ref XRT_DP_WEAVE_SCOPE_CANVAS, which is exactly the
	 * behaviour every existing plug-in already has. Appended per ADR-020
	 * (append-only within a major; no version bump).
	 *
	 * @param      xdp       Pointer to self.
	 * @param[out] out_caps  Filled by the DP (struct_size pre-set by caller).
	 * @return true if @p out_caps was filled.
	 */
	bool (*get_scanout_caps)(struct xrt_display_processor_metal *xdp, struct xrt_dp_scanout_caps *out_caps);

	/*!
	 * Hand the runtime a small CPU snapshot of the desktop BEHIND the app's
	 * canvas, for the rear depth budget (XR_DXR_depth_budget).
	 *
	 * A DP that already captures the desktop for compose-under-bg has these
	 * pixels; this slot exposes a downsampled (<= 512 px) BGRA8 copy of them.
	 * The DP decides NOTHING perceptual - the runtime analyses the preview for
	 * horizontal-disparity cue energy and owns the policy. Produce the preview
	 * on the capture's own throttle (<= 15 Hz), never per weave, and bump
	 * @ref xrt_dp_background_preview::generation only when it actually advanced.
	 *
	 * The caller pre-sets @ref xrt_dp_background_preview::struct_size; the DP
	 * writes only fields within it. The returned @ref
	 * xrt_dp_background_preview::bgra pointer is BORROWED - valid only until the
	 * next `process_atlas()` on this DP - and the runtime never retains it.
	 *
	 * Return false for "no source right now": capture disabled, client-present
	 * mode, cross-monitor drag, capture backend unavailable, NULL window. An
	 * absent slot (older plug-in `struct_size`) or NULL reads the same way, and
	 * the runtime's policy then degrades to today's behaviour (clip at the ZDP).
	 * Appended per ADR-020 (append-only within a major; no version bump).
	 *
	 * @param      xdp          Pointer to self.
	 * @param[out] out_preview  Filled by the DP (struct_size pre-set by caller).
	 * @return true if @p out_preview was filled with a usable preview.
	 */
	bool (*get_background_preview)(struct xrt_display_processor_metal *xdp,
	                               struct xrt_dp_background_preview *out_preview);

	/*!
	 * Multi-screen (ADR-047 D2 on macOS, the Metal twin of
	 * @ref xrt_display_processor_vk::set_present_origin and
	 * xrt_display_processor_d3d11::set_present_origin): where the window's
	 * content view sits on the DP's screen, so a WINDOWLESS DP (created
	 * through `xrt_plugin_iface::create_dp_metal_for_screen` with a NULL
	 * view) can phase its interlace to the panel.
	 *
	 * **Units — BACKING PIXELS of the DP's screen, relative to the top-left
	 * of that screen's `CGDisplayBounds`** (top-down, i.e. the panel's own
	 * pixel lattice: points × that screen's backing scale). This is exactly
	 * the origin the Leia SR Metal weaver consumes; the runtime computes it
	 * per frame from the window frame and the screen registry, so a
	 * per-screen DP takes it from this slot and must NOT recompute it from a
	 * window it was never given.
	 *
	 * Phase = this origin + the canvas offset handed to @ref process_atlas.
	 * The runtime guarantees `origin + canvas_offset` = the segment's
	 * top-left in that screen's backing px, even when the window's backing
	 * scale differs from the screen's (the canvas offset is in the
	 * drawable's px; the origin absorbs the difference). Either value may be
	 * negative for a window that starts off that screen. Called every frame
	 * the DP weaves (cheap; a drag moves it). It is sent only where the
	 * window's pixels reach the panel unresampled; elsewhere only a
	 * resample-tolerant DP weaves, and it has no phase.
	 *
	 * A DP that holds the real NSView derives its phase from the view itself
	 * and may ignore this call.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * DP has no windowed-phase support and weaves display-scoped. Appended
	 * after @ref get_background_preview per ADR-020 (append-only within a
	 * major, no version bump — gated by @ref XRT_DP_HAS_SLOT).
	 *
	 * @param xdp      Pointer to self.
	 * @param panel_x  Window content-view left edge, screen-relative backing px.
	 * @param panel_y  Window content-view top edge, screen-relative backing px.
	 */
	void (*set_present_origin)(struct xrt_display_processor_metal *xdp, int32_t panel_x, int32_t panel_y);

	/*!
	 * Snap a proposed window origin to the nearest interlace-phase-equivalent
	 * position (window-drag phase lock on macOS, ADR-050). The Metal twin of
	 * @ref xrt_display_processor_vk::snap_window_rect (and D3D11 slot 18):
	 * same signature, same semantics, so a plug-in can share one body (on
	 * Leia: `srWeaverSnapToPhase`).
	 *
	 * The runtime owns the window gesture on macOS (it moves / resizes the
	 * window itself, in the same Core Animation transaction as the frame
	 * woven for the new origin); it calls this once per drag step with the
	 * content origin at GESTURE START and the proposed content origin, and
	 * moves the window to the answer. Only the DISPLACEMENT matters (the DP
	 * canonicalises `target - origin`), so both points need only share one
	 * frame.
	 *
	 * **Units — BACKING (device) pixels, top-down**, the same lattice as
	 * @ref set_present_origin. Never points: a Retina scale factor does not
	 * cancel the way a translation does.
	 *
	 * A snap PRESERVES the phase the window had at @p origin_x / @p origin_y;
	 * it does not find a good one. A DP with no lens lattice (sim_display) or
	 * no tracked viewer yet (SR answers SR_DECLINED) returns false and the
	 * runtime uses the target unchanged — the move is still atomic, only
	 * unsnapped.
	 *
	 * Must be cheap, non-blocking and free of side effects: a pure query. It
	 * must not move a window, re-phase a live weaver, or touch the lens.
	 *
	 * Optional — absent slot (older plug-in `struct_size`) or NULL ⟹ no snap
	 * support. Appended after @ref set_present_origin per ADR-020
	 * (append-only within a major; no version bump — gated by
	 * @ref XRT_DP_HAS_SLOT).
	 *
	 * @param      xdp       Pointer to self.
	 * @param      origin_x  Gesture-start content left, backing px.
	 * @param      origin_y  Gesture-start content top, backing px.
	 * @param      target_x  Proposed content left, backing px, SAME frame as the origin.
	 * @param      target_y  Proposed content top, backing px, SAME frame as the origin.
	 * @param[out] out_x     Phase-snapped content left, in the caller's frame.
	 * @param[out] out_y     Phase-snapped content top, in the caller's frame.
	 * @return true if a snap was produced (out_x/out_y valid); false ⟹ the
	 *         caller uses target_x/target_y unchanged.
	 */
	bool (*snap_window_rect)(struct xrt_display_processor_metal *xdp,
	                         int32_t origin_x,
	                         int32_t origin_y,
	                         int32_t target_x,
	                         int32_t target_y,
	                         int32_t *out_x,
	                         int32_t *out_y);

	/*!
	 * Eye positions for a TARGET time (ADR-054 §4.1 / N6 Part 1, #2144).
	 *
	 * @p target_ns is when the pixels the caller is about to produce are
	 * expected to be SEEN — a display time on the `os_monotonic_get_ns()`
	 * clock: xrLocateViews passes the frame's displayTime, a compositor its
	 * weave / scan-out instant, a status query "now". The DP predicts (or
	 * samples) its tracker for THAT instant and fills @p out exactly as
	 * @ref get_predicted_eye_positions does; `out->timestamp_ns` is the time
	 * of the tracker sample the answer is based on — not the target — so the
	 * caller can tell how far it was predicted.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * runtime falls back to @ref get_predicted_eye_positions ("now + the
	 * vendor's default horizon") and uses that answer UNCHANGED — today's
	 * behaviour; implementing the slot opts in to display-time sampling.
	 * Appended after
	 * @ref snap_window_rect per ADR-020 (append-only within a major; no
	 * version bump — gated by @ref XRT_DP_HAS_SLOT), announced by
	 * XRT_DP_METAL_HAS_EYE_POSITIONS_AT.
	 *
	 * @param      xdp        Pointer to self.
	 * @param      target_ns  Monotonic time the eyes are wanted for.
	 * @param[out] out        Eye positions at @p target_ns.
	 * @return true if @p out is valid.
	 */
	bool (*get_eye_positions_at)(struct xrt_display_processor_metal *xdp,
	                             int64_t target_ns,
	                             struct xrt_eye_positions *out);

	/*!
	 * Which declared rendering-mode entry this DP draws (ADR-047 Amendment
	 * 10) — the Metal twin of xrt_display_processor_vk::set_output_entry.
	 * @p mode_index is an index of the list the owning plug-in answered
	 * through `xrt_plugin_iface::get_rendering_modes_for_monitor` for this
	 * DP's screen, in that list's own order (0 = the flat 2D entry). The
	 * runtime calls it on a segment DP made by a `create_dp_metal_for_screen`
	 * factory whenever that screen's entry for the app's current slot
	 * changes (the app moved between 2D and 3D, or the user picked another
	 * per-screen 3D mode), before the next `process_atlas`, which then hands
	 * the DP an atlas laid out as that entry's `tile_columns` x `tile_rows`.
	 * A DP with this slot set draws that entry whatever the process-wide
	 * state of its plug-in says, so two screens of one plug-in can show two
	 * different 3D modes at once.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * DP draws what it always drew for the atlas it is handed. Appended
	 * after @ref get_eye_positions_at per ADR-020 (append-only within a
	 * major; no version bump — gated by @ref XRT_DP_HAS_SLOT), announced by
	 * XRT_DP_METAL_HAS_OUTPUT_ENTRY.
	 *
	 * @param xdp         Pointer to self.
	 * @param mode_index  The entry to draw, in the plug-in's per-monitor numbering.
	 */
	void (*set_output_entry)(struct xrt_display_processor_metal *xdp, uint32_t mode_index);

	/*!
	 * #206 on macOS: the FORWARD-computed weave→scanout time of THIS weave —
	 * the Metal twin of xrt_display_processor_d3d11::set_predicted_scanout
	 * (full contract there). The in-process Metal compositor derives it from
	 * the drawables' measured present times (`-[MTLDrawable
	 * addPresentedHandler:]`), converted to the runtime's monotonic clock.
	 * It is a DURATION from "now" (the call), never an absolute time: the
	 * vendor's clock and the runtime's differ on macOS, so a DP that wants an
	 * instant must add it to its own clock's "now".
	 *
	 * Called at most once per weave, before
	 * @ref process_atlas, on the thread that calls @ref process_atlas.
	 * 0 = no trusted prediction this frame (no present feedback yet, or it
	 * went stale, or `DXR_WEAVE_PRESENT_FEEDBACK=0`) — the DP keeps its own
	 * default horizon.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * DP keeps its default. Appended after @ref set_output_entry per ADR-020
	 * (append-only within a major; no version bump — gated by
	 * @ref XRT_DP_HAS_SLOT), announced by XRT_DP_METAL_HAS_PREDICTED_SCANOUT.
	 *
	 * @param xdp                            Pointer to self.
	 * @param predicted_weave_to_scanout_ns  Forward horizon for this weave;
	 *                                       0 = unknown.
	 */
	void (*set_predicted_scanout)(struct xrt_display_processor_metal *xdp,
	                              uint64_t predicted_weave_to_scanout_ns);
};


/*!
 * Defined when this header carries the @ref xrt_display_processor_metal::get_scanout_caps
 * slot, so a plug-in that must also compile against an older runtime header can
 * `#ifdef`-guard its implementation — the coupled-ABI-addition pattern used by
 * the other appended slots.
 */
#define XRT_DP_METAL_HAS_SCANOUT_CAPS 1

/*
 * ── Plug-in ABI tripwire (ADR-020) ─────────────────────────────────────────
 *
 * Per-API DP vtable; part of the same versioned plug-in ABI as the base
 * @ref xrt_display_processor. As of ABI major v2 it carries the 8-byte
 * struct_size header, so appending a method at the END is compatible within a
 * major; any other layout change is breaking and must bump
 * XRT_PLUGIN_API_VERSION_CURRENT (xrt_plugin.h) + re-pin every plug-in.
 */
#ifndef XRT_DP_ABI_ASSERT
#if defined(__cplusplus)
#define XRT_DP_ABI_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define XRT_DP_ABI_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
#endif
#ifndef XRT_DP_ABI_MSG
#define XRT_DP_ABI_MSG                                                                                                  \
	"xrt_display_processor ABI changed — see ADR-020: bump XRT_PLUGIN_API_VERSION_CURRENT and re-pin every plug-in."
#endif
#ifndef XRT_DP_HAS_SLOT
#define XRT_DP_HAS_SLOT(xdp, field)                                                                                    \
	((xdp) != NULL && ((const char *)&(xdp)->field + sizeof((xdp)->field)) <=                                       \
	                      ((const char *)(xdp) + (xdp)->struct_size))
#endif

#define XRT_DP_METAL_BASE_OFF offsetof(struct xrt_display_processor_metal, process_atlas)
// clang-format off
XRT_DP_ABI_ASSERT(XRT_DP_METAL_BASE_OFF == 8, XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, process_atlas)               == XRT_DP_METAL_BASE_OFF + 0 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_predicted_eye_positions) == XRT_DP_METAL_BASE_OFF + 1 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_window_metrics)          == XRT_DP_METAL_BASE_OFF + 2 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, request_display_mode)        == XRT_DP_METAL_BASE_OFF + 3 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_hardware_3d_state)       == XRT_DP_METAL_BASE_OFF + 4 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_display_dimensions)      == XRT_DP_METAL_BASE_OFF + 5 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_display_pixel_info)      == XRT_DP_METAL_BASE_OFF + 6 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, is_alpha_native)             == XRT_DP_METAL_BASE_OFF + 7 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, destroy)                     == XRT_DP_METAL_BASE_OFF + 8 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_handoff_color_capability) == XRT_DP_METAL_BASE_OFF + 9 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, set_atlas_encoding)           == XRT_DP_METAL_BASE_OFF + 10 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, set_background_2d)            == XRT_DP_METAL_BASE_OFF + 11 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, set_eye_tracking_mode)        == XRT_DP_METAL_BASE_OFF + 12 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_local_zone_caps)          == XRT_DP_METAL_BASE_OFF + 13 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, publish_local_zone_mask)      == XRT_DP_METAL_BASE_OFF + 14 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, clear_local_zone_mask)        == XRT_DP_METAL_BASE_OFF + 15 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_scanout_caps)             == XRT_DP_METAL_BASE_OFF + 16 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_background_preview) == XRT_DP_METAL_BASE_OFF + 17 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, set_present_origin)     == XRT_DP_METAL_BASE_OFF + 18 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, snap_window_rect)       == XRT_DP_METAL_BASE_OFF + 19 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, get_eye_positions_at)   == XRT_DP_METAL_BASE_OFF + 20 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, set_output_entry)       == XRT_DP_METAL_BASE_OFF + 21 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_metal, set_predicted_scanout)  == XRT_DP_METAL_BASE_OFF + 22 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(sizeof(struct xrt_display_processor_metal)                                == XRT_DP_METAL_BASE_OFF + 23 * sizeof(void *), XRT_DP_ABI_MSG);

/*!
 * Defined when this header carries the set_present_origin slot (multi-screen
 * on macOS), so a plug-in built against an older runtime header can
 * #ifdef-guard its implementation — the coupled-ABI-addition pattern (see
 * XRT_DP_VK_HAS_PRESENT_ORIGIN / XRT_DP_D3D11_HAS_PRESENT_ORIGIN).
 */
#define XRT_DP_METAL_HAS_PRESENT_ORIGIN 1

/*!
 * Defined when this header carries the snap_window_rect slot (runtime-owned
 * window placement on macOS, ADR-050), so a plug-in built against an older
 * runtime header can #ifdef-guard its implementation.
 */
#define XRT_DP_METAL_HAS_SNAP_WINDOW_RECT 1

/*!
 * Defined when this header carries the get_background_preview slot, so a
 * plug-in built against an older runtime can #ifdef-guard its implementation
 * - the coupled-ABI-addition pattern used by every other appended slot.
 */
#define XRT_DP_METAL_HAS_BACKGROUND_PREVIEW 1

/*!
 * Defined when this header carries the get_eye_positions_at slot (ADR-054
 * §4.1 / N6 Part 1, #2144 — the target-time eye query), so a plug-in built
 * against an older runtime can #ifdef-guard its implementation. Purely
 * additive (ADR-020).
 */
#define XRT_DP_METAL_HAS_EYE_POSITIONS_AT 1

/*!
 * Defined when this header carries the set_output_entry slot (ADR-047
 * Amendment 10, a screen's own rendering-mode entry), so a plug-in built
 * against an older runtime can #ifdef-guard its implementation. Purely
 * additive (ADR-020).
 */
#define XRT_DP_METAL_HAS_OUTPUT_ENTRY 1

/*!
 * Defined when this header carries the set_predicted_scanout slot (#206 on
 * macOS, the per-weave forward horizon from present feedback), so a plug-in
 * built against an older runtime can #ifdef-guard its implementation — same
 * coupled-ABI-addition pattern as XRT_DP_D3D11_HAS_PREDICTED_SCANOUT /
 * XRT_DP_VK_HAS_PREDICTED_SCANOUT. Purely additive (ADR-020).
 */
#define XRT_DP_METAL_HAS_PREDICTED_SCANOUT 1
// clang-format on

/*!
 * @copydoc xrt_display_processor_metal::process_atlas
 *
 * Helper for calling through the function pointer.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_process_atlas(struct xrt_display_processor_metal *xdp,
                                           void *command_buffer,
                                           void *atlas_texture,
                                           uint32_t view_width,
                                           uint32_t view_height,
                                           uint32_t tile_columns,
                                           uint32_t tile_rows,
                                           uint32_t format,
                                           void *target_texture,
                                           uint32_t target_width,
                                           uint32_t target_height,
                                           int32_t canvas_offset_x,
                                           int32_t canvas_offset_y,
                                           uint32_t canvas_width,
                                           uint32_t canvas_height)
{
	xdp->process_atlas(xdp, command_buffer, atlas_texture, view_width, view_height, tile_columns, tile_rows,
	                    format, target_texture, target_width, target_height, canvas_offset_x, canvas_offset_y,
	                    canvas_width, canvas_height);
}

/*!
 * @copydoc xrt_display_processor_metal::get_predicted_eye_positions
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_predicted_eye_positions(struct xrt_display_processor_metal *xdp,
                                                        struct xrt_eye_positions *out_eye_pos)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_predicted_eye_positions) || xdp->get_predicted_eye_positions == NULL) {
		return false;
	}
	return xdp->get_predicted_eye_positions(xdp, out_eye_pos);
}

/*!
 * @copydoc xrt_display_processor_metal::get_window_metrics
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_window_metrics(struct xrt_display_processor_metal *xdp,
                                               struct xrt_window_metrics *out_metrics)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_window_metrics) || xdp->get_window_metrics == NULL) {
		return false;
	}
	return xdp->get_window_metrics(xdp, out_metrics);
}

/*!
 * @copydoc xrt_display_processor_metal::request_display_mode
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_request_display_mode(struct xrt_display_processor_metal *xdp, bool enable_3d)
{
	if (!XRT_DP_HAS_SLOT(xdp, request_display_mode) || xdp->request_display_mode == NULL) {
		return false;
	}
	return xdp->request_display_mode(xdp, enable_3d);
}

/*!
 * @copydoc xrt_display_processor_metal::get_hardware_3d_state
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_hardware_3d_state(struct xrt_display_processor_metal *xdp,
                                                  bool *out_is_3d)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_hardware_3d_state) || xdp->get_hardware_3d_state == NULL) {
		return false;
	}
	return xdp->get_hardware_3d_state(xdp, out_is_3d);
}

/*!
 * @copydoc xrt_display_processor_metal::get_display_dimensions
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_display_dimensions(struct xrt_display_processor_metal *xdp,
                                                   float *out_width_m,
                                                   float *out_height_m)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_display_dimensions) || xdp->get_display_dimensions == NULL) {
		return false;
	}
	return xdp->get_display_dimensions(xdp, out_width_m, out_height_m);
}

/*!
 * @copydoc xrt_display_processor_metal::get_display_pixel_info
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_display_pixel_info(struct xrt_display_processor_metal *xdp,
                                                   uint32_t *out_pixel_width,
                                                   uint32_t *out_pixel_height,
                                                   int32_t *out_screen_left,
                                                   int32_t *out_screen_top)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_display_pixel_info) || xdp->get_display_pixel_info == NULL) {
		return false;
	}
	return xdp->get_display_pixel_info(xdp, out_pixel_width, out_pixel_height, out_screen_left, out_screen_top);
}

/*!
 * @copydoc xrt_display_processor_metal::is_alpha_native
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_is_alpha_native(struct xrt_display_processor_metal *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, is_alpha_native) || xdp->is_alpha_native == NULL) {
		return false;
	}
	return xdp->is_alpha_native(xdp);
}

/*!
 * @copydoc xrt_display_processor_metal::get_handoff_color_capability
 * Returns @ref XRT_DP_COLOR_ENCODED if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline enum xrt_dp_color_capability
xrt_display_processor_metal_get_handoff_color_capability(struct xrt_display_processor_metal *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_handoff_color_capability) || xdp->get_handoff_color_capability == NULL) {
		return XRT_DP_COLOR_ENCODED;
	}
	return xdp->get_handoff_color_capability(xdp);
}

/*!
 * @copydoc xrt_display_processor_metal::set_atlas_encoding
 * No-op if not supported (slot absent or NULL) — the DP then assumes ENCODED.
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_set_atlas_encoding(struct xrt_display_processor_metal *xdp,
                                               enum xrt_atlas_encoding atlas_encoding)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_atlas_encoding) || xdp->set_atlas_encoding == NULL) {
		return;
	}
	xdp->set_atlas_encoding(xdp, atlas_encoding);
}

/*!
 * @copydoc xrt_display_processor_metal::set_background_2d
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL.
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_set_background_2d(struct xrt_display_processor_metal *xdp,
                                              void *background_texture,
                                              uint32_t width,
                                              uint32_t height)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_background_2d) || xdp->set_background_2d == NULL) {
		return;
	}
	xdp->set_background_2d(xdp, background_texture, width, height);
}

/*!
 * @copydoc xrt_display_processor_metal::set_eye_tracking_mode
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL.
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_set_eye_tracking_mode(struct xrt_display_processor_metal *xdp, uint32_t mode)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_eye_tracking_mode) || xdp->set_eye_tracking_mode == NULL) {
		return;
	}
	xdp->set_eye_tracking_mode(xdp, mode);
}

/*!
 * @copydoc xrt_display_processor_metal::get_local_zone_caps
 * Returns false (legacy DP — caps untouched) if not supported (slot absent or
 * NULL). The caller must zero @p out_caps and pre-set out_caps->struct_size.
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_local_zone_caps(struct xrt_display_processor_metal *xdp,
                                                struct xrt_dp_local_zone_caps *out_caps)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_local_zone_caps) || xdp->get_local_zone_caps == NULL) {
		return false;
	}
	return xdp->get_local_zone_caps(xdp, out_caps);
}

/*!
 * @copydoc xrt_display_processor_metal::publish_local_zone_mask
 * Returns false if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_publish_local_zone_mask(struct xrt_display_processor_metal *xdp,
                                                    void *mask_texture,
                                                    uint32_t mask_width,
                                                    uint32_t mask_height,
                                                    int32_t screen_x,
                                                    int32_t screen_y,
                                                    uint32_t screen_w,
                                                    uint32_t screen_h,
                                                    uint64_t seq)
{
	if (!XRT_DP_HAS_SLOT(xdp, publish_local_zone_mask) || xdp->publish_local_zone_mask == NULL) {
		return false;
	}
	return xdp->publish_local_zone_mask(xdp, mask_texture, mask_width, mask_height, screen_x, screen_y, screen_w,
	                                    screen_h, seq);
}

/*!
 * @copydoc xrt_display_processor_metal::clear_local_zone_mask
 * Returns false if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_clear_local_zone_mask(struct xrt_display_processor_metal *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, clear_local_zone_mask) || xdp->clear_local_zone_mask == NULL) {
		return false;
	}
	return xdp->clear_local_zone_mask(xdp);
}

/*!
 * Factory function type for creating a Metal display processor.
 *
 * Called by the compositor to create a display processor for a session.
 * The factory is set by the target builder at init time and stored in
 * xrt_system_compositor_info.
 *
 * @param metal_device    Metal device (id<MTLDevice>).
 * @param command_queue   Metal command queue (id<MTLCommandQueue>).
 * @param window_handle   Native window handle (NSView*), may be NULL.
 * @param[out] out_xdp    Created display processor on success.
 * @return XRT_SUCCESS on success.
 */
typedef xrt_result_t (*xrt_dp_factory_metal_fn_t)(void *metal_device,
                                                   void *command_queue,
                                                   void *window_handle,
                                                   struct xrt_display_processor_metal **out_xdp);

/*!
 * Destroy an xrt_display_processor_metal — helper function.
 *
 * @param[in,out] xdp_ptr  A pointer to your display processor pointer.
 *
 * Will destroy the processor if *xdp_ptr is not NULL.
 * Will then set *xdp_ptr to NULL.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_destroy(struct xrt_display_processor_metal **xdp_ptr)
{
	struct xrt_display_processor_metal *xdp = *xdp_ptr;
	if (xdp == NULL) {
		return;
	}

	xdp->destroy(xdp);
	*xdp_ptr = NULL;
}


/*!
 * @copydoc xrt_display_processor_metal::get_scanout_caps
 *
 * Returns false when the slot is absent (older plug-in `struct_size`), NULL, or
 * the DP declined — in every one of those cases the caller must read the scope
 * as @ref XRT_DP_WEAVE_SCOPE_CANVAS. Prefer
 * @ref xrt_display_processor_metal_get_weave_scope, which does that for you.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_scanout_caps(struct xrt_display_processor_metal *xdp,
                                             struct xrt_dp_scanout_caps *out_caps)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_scanout_caps) || xdp->get_scanout_caps == NULL) {
		return false;
	}
	return xdp->get_scanout_caps(xdp, out_caps);
}

/*!
 * The DP's @ref xrt_dp_weave_scope, with every "didn't answer" case resolved to
 * @ref XRT_DP_WEAVE_SCOPE_CANVAS. This is the accessor call sites should use.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline enum xrt_dp_weave_scope
xrt_display_processor_metal_get_weave_scope(struct xrt_display_processor_metal *xdp)
{
	struct xrt_dp_scanout_caps caps;
	xrt_dp_scanout_caps_init(&caps);
	if (!xrt_display_processor_metal_get_scanout_caps(xdp, &caps)) {
		return XRT_DP_WEAVE_SCOPE_CANVAS;
	}
	return xrt_dp_weave_scope_clamp(caps.weave_scope);
}

/*!
 * @copydoc xrt_display_processor_metal::get_background_preview
 *
 * Returns false when the slot is absent (older plug-in `struct_size`), NULL,
 * or the DP declined - in every one of those cases the caller has no
 * background source this frame, and the rear-depth policy must read that as
 * CLIPPED_NO_SOURCE, i.e. today's behaviour.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_background_preview(struct xrt_display_processor_metal *xdp,
                                                   struct xrt_dp_background_preview *out_preview)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_background_preview) || xdp->get_background_preview == NULL) {
		return false;
	}
	return xdp->get_background_preview(xdp, out_preview);
}

/*!
 * @copydoc xrt_display_processor_metal::set_present_origin
 *
 * Helper for calling through the function pointer; a no-op when the slot is
 * absent (older plug-in `struct_size`) or NULL.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_set_present_origin(struct xrt_display_processor_metal *xdp,
                                               int32_t panel_x,
                                               int32_t panel_y)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_present_origin) || xdp->set_present_origin == NULL) {
		return;
	}
	xdp->set_present_origin(xdp, panel_x, panel_y);
}

/*!
 * @copydoc xrt_display_processor_metal::snap_window_rect
 *
 * Helper for calling through the function pointer. Returns false (and writes
 * the target to the outputs) when the slot is absent (older plug-in
 * `struct_size`), NULL, or the DP declined.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_snap_window_rect(struct xrt_display_processor_metal *xdp,
                                             int32_t origin_x,
                                             int32_t origin_y,
                                             int32_t target_x,
                                             int32_t target_y,
                                             int32_t *out_x,
                                             int32_t *out_y)
{
	if (out_x == NULL || out_y == NULL) {
		return false;
	}
	*out_x = target_x;
	*out_y = target_y;
	if (!XRT_DP_HAS_SLOT(xdp, snap_window_rect) || xdp->snap_window_rect == NULL) {
		return false;
	}
	int32_t sx = target_x, sy = target_y;
	if (!xdp->snap_window_rect(xdp, origin_x, origin_y, target_x, target_y, &sx, &sy)) {
		return false;
	}
	*out_x = sx;
	*out_y = sy;
	return true;
}

/*!
 * Does this DP answer a target-time eye query itself (the
 * @ref xrt_display_processor_metal::get_eye_positions_at slot is present and
 * non-NULL)? When not, the trunk uses the DP's
 * get_predicted_eye_positions answer unchanged (no display-time sampling).
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_has_eye_positions_at(struct xrt_display_processor_metal *xdp)
{
	return xdp != NULL && XRT_DP_HAS_SLOT(xdp, get_eye_positions_at) && xdp->get_eye_positions_at != NULL;
}

/*!
 * @copydoc xrt_display_processor_metal::get_eye_positions_at
 *
 * Falls back to @ref xrt_display_processor_metal_get_predicted_eye_positions
 * when the slot is absent (older plug-in `struct_size`) or NULL — an older
 * plug-in keeps working and its answer means "now + the vendor's default
 * horizon". @ref xrt_display_processor_metal_has_eye_positions_at tells the
 * two apart.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_get_eye_positions_at(struct xrt_display_processor_metal *xdp,
                                                 int64_t target_ns,
                                                 struct xrt_eye_positions *out)
{
	if (!xrt_display_processor_metal_has_eye_positions_at(xdp)) {
		return xrt_display_processor_metal_get_predicted_eye_positions(xdp, out);
	}
	return xdp->get_eye_positions_at(xdp, target_ns, out);
}

/*!
 * @copydoc xrt_display_processor_metal::set_output_entry
 *
 * Returns false if not supported (absent slot or NULL): the DP then draws what
 * it always drew for the atlas it is handed.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_set_output_entry(struct xrt_display_processor_metal *xdp, uint32_t mode_index)
{
	if (xdp == NULL || !XRT_DP_HAS_SLOT(xdp, set_output_entry) || xdp->set_output_entry == NULL) {
		return false;
	}
	xdp->set_output_entry(xdp, mode_index);
	return true;
}

/*!
 * @copydoc xrt_display_processor_metal::set_predicted_scanout
 * No-op if not supported (slot absent or NULL) — the DP then keeps its own
 * default horizon.
 * @public @memberof xrt_display_processor_metal
 */
static inline void
xrt_display_processor_metal_set_predicted_scanout(struct xrt_display_processor_metal *xdp,
                                                  uint64_t predicted_weave_to_scanout_ns)
{
	if (xdp == NULL || !XRT_DP_HAS_SLOT(xdp, set_predicted_scanout) || xdp->set_predicted_scanout == NULL) {
		return;
	}
	xdp->set_predicted_scanout(xdp, predicted_weave_to_scanout_ns);
}

/*!
 * Does the DP's output survive a display-server resample
 * (@ref XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE)? Every "didn't answer" case —
 * absent slot, NULL, false return — is false (the conservative reading). The
 * Metal twin of xrt_display_processor_vk_tolerates_resample.
 *
 * @public @memberof xrt_display_processor_metal
 */
static inline bool
xrt_display_processor_metal_tolerates_resample(struct xrt_display_processor_metal *xdp)
{
	struct xrt_dp_scanout_caps caps;
	xrt_dp_scanout_caps_init(&caps);
	if (!xrt_display_processor_metal_get_scanout_caps(xdp, &caps)) {
		return false;
	}
	return (caps.flags & XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE) != 0;
}

#ifdef __cplusplus
}
#endif
