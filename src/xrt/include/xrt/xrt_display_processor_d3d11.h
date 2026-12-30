// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Header for @ref xrt_display_processor_d3d11 interface.
 *
 * D3D11 variant of the display processor abstraction for vendor-specific
 * atlas-to-display output processing (interlacing, SBS, anaglyph, etc.).
 *
 * Unlike the Vulkan variant, this interface operates on D3D11 resources:
 * - Input is an atlas SRV (not separate left/right views)
 * - Output goes to the currently bound render target (no framebuffer param)
 * - No command buffer — D3D11 uses immediate-mode device context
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
#include "xrt/xrt_dp_lift.h"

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

/*
 * ── DP vendor-backend health states ────────────────────────────────────────
 *
 * Values reported through the per-API `get_backend_state` slot. Guarded so
 * every DP header can define them independently of include order (no MSVC
 * C4005 redefinition).
 */
#ifndef XRT_DP_BACKEND_STATE_OK
//! Backend connected and healthy.
#define XRT_DP_BACKEND_STATE_OK 0u
//! Backend down or reconnecting — the DP is handling it; surface only.
#define XRT_DP_BACKEND_STATE_DEGRADED 1u
//! Backend connection dead and unrecoverable in place — recreate the DP.
#define XRT_DP_BACKEND_STATE_STALE 2u
#endif

/*!
 * @interface xrt_display_processor_d3d11
 *
 * D3D11 display output processor that converts an atlas
 * texture into the final display output format.
 *
 * The compositor calls process_atlas() after rendering the view
 * pair into an atlas texture. The display processor writes the final
 * output (interlaced pattern, etc.) to the currently bound render target.
 *
 * @ingroup xrt_iface
 */
struct xrt_display_processor_d3d11
{
	/*!
	 * `sizeof(struct xrt_display_processor_d3d11)` at the plug-in's compile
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
	 * The output render target must already be bound via OMSetRenderTargets.
	 * The implementation will set the viewport and perform the display-
	 * specific processing (interlacing, etc.).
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
	 * @param      d3d11_context    D3D11 device context (ID3D11DeviceContext*).
	 * @param      atlas_srv       Atlas texture SRV (ID3D11ShaderResourceView*).
	 * @param      view_width       Width of one eye view in pixels.
	 * @param      view_height      Height of one eye view in pixels.
	 * @param      tile_columns     Number of tile columns in the atlas layout.
	 * @param      tile_rows        Number of tile rows in the atlas layout.
	 * @param      format           DXGI format of the atlas texture (DXGI_FORMAT as
	 *                              uint32_t). Atlas *encoding state* (ADR-021) is
	 *                              conveyed via @ref set_atlas_encoding, not this.
	 * @param      target_width     Width of the output render target in pixels.
	 * @param      target_height    Height of the output render target in pixels.
	 * @param      canvas_offset_x  Canvas left edge in window client-area pixels (0 = no offset).
	 * @param      canvas_offset_y  Canvas top edge in window client-area pixels (0 = no offset).
	 * @param      canvas_width     Canvas width in pixels (0 = fills full window/target).
	 * @param      canvas_height    Canvas height in pixels (0 = fills full window/target).
	 */
	void (*process_atlas)(struct xrt_display_processor_d3d11 *xdp,
	                       void *d3d11_context,
	                       void *atlas_srv,
	                       uint32_t view_width,
	                       uint32_t view_height,
	                       uint32_t tile_columns,
	                       uint32_t tile_rows,
	                       uint32_t format,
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
	bool (*get_predicted_eye_positions)(struct xrt_display_processor_d3d11 *xdp,
	                                    struct xrt_eye_positions *out_eye_pos);

	/*!
	 * Get window metrics for adaptive FOV calculation.
	 * Optional — NULL means not supported.
	 */
	bool (*get_window_metrics)(struct xrt_display_processor_d3d11 *xdp,
	                           struct xrt_window_metrics *out_metrics);

	/*!
	 * Request a display mode switch (2D/3D).
	 * Optional — NULL means not supported.
	 */
	bool (*request_display_mode)(struct xrt_display_processor_d3d11 *xdp,
	                             bool enable_3d);

	/*!
	 * Query hardware 3D display state from vendor SDK.
	 * Optional — NULL means not supported.
	 *
	 * @param      xdp           Pointer to self.
	 * @param[out] out_is_3d     true if hardware is currently in 3D mode.
	 * @return true if query succeeded (vendor SDK available).
	 */
	bool (*get_hardware_3d_state)(struct xrt_display_processor_d3d11 *xdp,
	                              bool *out_is_3d);

	/*!
	 * Get physical display dimensions in meters.
	 * Optional — NULL means not supported.
	 */
	bool (*get_display_dimensions)(struct xrt_display_processor_d3d11 *xdp,
	                               float *out_width_m,
	                               float *out_height_m);

	/*!
	 * Get native display pixel info (resolution and screen position).
	 * Optional — NULL means not supported.
	 */
	bool (*get_display_pixel_info)(struct xrt_display_processor_d3d11 *xdp,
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
	bool (*is_alpha_native)(struct xrt_display_processor_d3d11 *xdp);

	/*!
	 * Destroy this display processor and free all resources.
	 *
	 * @param xdp Pointer to self.
	 */
	void (*destroy)(struct xrt_display_processor_d3d11 *xdp);

	/*!
	 * Declare which atlas encoding state(s) this DP accepts at handoff
	 * (ADR-021 §3, @ref xrt_dp_color_capability). Optional — absent slot or
	 * NULL ⟹ @ref XRT_DP_COLOR_ENCODED. Appended per ADR-020.
	 */
	enum xrt_dp_color_capability (*get_handoff_color_capability)(struct xrt_display_processor_d3d11 *xdp);

	/*!
	 * Declare the atlas encoding for the next process_atlas (ADR-021 per-frame
	 * runtime intent; conveyed out-of-band so the format arg stays real).
	 * Optional — absent slot or NULL ⟹ DP assumes @ref XRT_ATLAS_ENCODING_ENCODED.
	 */
	void (*set_atlas_encoding)(struct xrt_display_processor_d3d11 *xdp, enum xrt_atlas_encoding atlas_encoding);

	/*!
	 * Query the DP's local 2D/3D-zone capability (#224 Phase 0,
	 * docs/roadmap/local-3d-zones.md). The caller pre-sets
	 * @ref xrt_dp_local_zone_caps::struct_size; the DP writes only fields
	 * within it.
	 *
	 * Optional — absent slot (older plug-in `struct_size`) or NULL ⟹ legacy
	 * DP: the runtime keeps the global request_display_mode path and never
	 * calls the zone publish methods. Appended per ADR-020 (append-only
	 * within a major).
	 *
	 * @param      xdp       Pointer to self.
	 * @param[out] out_caps  Filled by the DP (struct_size pre-set by caller).
	 * @return true if @p out_caps was filled.
	 */
	bool (*get_local_zone_caps)(struct xrt_display_processor_d3d11 *xdp,
	                            struct xrt_dp_local_zone_caps *out_caps);

	/*!
	 * Publish this client's screen-anchored 3D-zone mask (#224 Phase 0;
	 * wish semantics per ADR-027 Decision 5).
	 *
	 * Stateless in-process contract: the runtime owns the mask texture (the
	 * staged XR_DXR_local_3d_zone snapshot or the XR_DXR_display_zones wish
	 * — R8_UNORM, client-window pixels) and passes an SRV on the session's
	 * own D3D11 device; the DP samples or copies it DURING this call (the
	 * immediate context serializes against the runtime's writes), and must
	 * not hold the SRV past return. @p screen_x/y/w/h anchor the mask's
	 * pixel space on the panel in physical screen pixels (post-DPI client
	 * rect). @p seq is the mask CONTENT generation — monotonic, bumped only
	 * when the published content changes (xrSubmitLocal3DZoneDXR, a wish
	 * re-raster, an explicit-wish change); publishes carrying the same seq
	 * differ only in the screen anchor, so a vendor evaluates content
	 * (downsample, any-nonzero check) once per generation, not per frame.
	 *
	 * Wish semantics (ADR-027): the published R8 mask is the WISH — per-
	 * pixel M ∈ [0,1], 1 = panel physically 3D, 0 = flat, intermediate =
	 * fractional 3D-ness consumed at the DP's discretion (declared via
	 * @ref xrt_dp_local_zone_caps::wish_fractional). The existing
	 * downsample-and-arbitrate rule — any non-zero mask pixel overlapping a
	 * hardware cell ⟹ that cell is 3D (OR union across all connected
	 * clients) — is the DEFAULT (conformant) quantization of the wish,
	 * which makes the 1×1 grid bit-compatible with today's global bool
	 * arbitration and every boolean Local3DZone mask a valid wish. A vendor
	 * admin force-2D override supersedes the union. The runtime republishes
	 * every frame while a mask is active (screen rect tracks the window);
	 * vendors coalesce per their max_update_hz.
	 *
	 * Optional — absent slot or NULL ⟹ not supported (see
	 * @ref get_local_zone_caps). Appended per ADR-020.
	 *
	 * @param xdp            Pointer to self.
	 * @param d3d11_context  D3D11 immediate context (ID3D11DeviceContext*).
	 * @param mask_srv       Mask SRV (ID3D11ShaderResourceView*, R8_UNORM).
	 * @param mask_width     Mask width in client-window pixels.
	 * @param mask_height    Mask height in client-window pixels.
	 * @param screen_x       Client-area left edge in physical screen pixels.
	 * @param screen_y       Client-area top edge in physical screen pixels.
	 * @param screen_w       Client-area width in physical screen pixels.
	 * @param screen_h       Client-area height in physical screen pixels.
	 * @param seq            Mask content generation (bumped per submit).
	 * @return true if the publish was accepted.
	 */
	bool (*publish_local_zone_mask)(struct xrt_display_processor_d3d11 *xdp,
	                                void *d3d11_context,
	                                void *mask_srv,
	                                uint32_t mask_width,
	                                uint32_t mask_height,
	                                int32_t screen_x,
	                                int32_t screen_y,
	                                uint32_t screen_w,
	                                uint32_t screen_h,
	                                uint64_t seq);

	/*!
	 * Withdraw this client's zone contribution (#224 Phase 0): this
	 * instance no longer speaks for the panel, so the panel goes back to its
	 * display mode as far as this instance is concerned. Called when the
	 * active mask is destroyed or the session ends; the client's contribution
	 * disappears from the vendor's union on the next arbitration pass.
	 *
	 * NOT the same as an all-zero mask: empty mask = no 3D area (a
	 * declaration the display processor acts on); clear = back to the
	 * display mode (no declaration from this instance any more).
	 *
	 * Optional — absent slot or NULL ⟹ not supported. Appended per ADR-020.
	 *
	 * @param xdp Pointer to self.
	 * @return true if the clear was accepted.
	 */
	bool (*clear_local_zone_mask)(struct xrt_display_processor_d3d11 *xdp);

	/*!
	 * Hand the DP this frame's flattened 2D-under backdrop (#491 part 3).
	 * Called once per frame, immediately before @ref process_atlas, when the
	 * frame carries Local2D layers before the projection (the "under" layers).
	 * The runtime flattens them into a single premultiplied-RGBA texture in the
	 * client-window pixel space / canvas rect and passes its SRV here. The DP
	 * composites it OVER its captured desktop background and uses the result as
	 * the under-3D background for the NEXT process_atlas. The SRV must outlive
	 * that call.
	 *
	 * Pass NULL (or width/height 0) to clear — desktop-only background.
	 *
	 * Optional — absent slot or NULL ⟹ no-op (part-1-only behavior). Appended
	 * per ADR-020 (append-only within a major).
	 *
	 * @param xdp             Pointer to self.
	 * @param background_srv  ID3D11ShaderResourceView* of the flattened backdrop (or NULL to clear).
	 * @param width           Backdrop width in pixels.
	 * @param height          Backdrop height in pixels.
	 */
	void (*set_background_2d)(struct xrt_display_processor_d3d11 *xdp,
	                          void *background_srv,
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
	void (*set_eye_tracking_mode)(struct xrt_display_processor_d3d11 *xdp, uint32_t mode);

	/*!
	 * Enable/disable transparent-background output for this client (#551).
	 * When enabled, the DP composites its weave OVER the captured desktop
	 * behind the app window (compose-under-background, from the atlas's
	 * premultiplied alpha) so transparent atlas regions show the desktop.
	 * This is the policy signal; the runtime separately guarantees the app
	 * window is excluded from the DP's desktop capture
	 * (SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE), set from the
	 * window-owning process so it works even when the DP runs out-of-process
	 * in the service for an IPC client).
	 *
	 * This is the sole transparency enable (#573 removed the legacy chroma-key
	 * path). Optional — absent slot or NULL ⟹ the DP doesn't support
	 * transparent output.
	 *
	 * @param xdp             Pointer to self.
	 * @param enabled         true to produce transparent output for see-through.
	 * @param client_presents true ⟹ the RUNTIME owns a transparent present that
	 *                        DWM-blends the live desktop into alpha=0 holes (the
	 *                        in-process transparent swap chain, or the #551
	 *                        client-side IPC present). The DP must then NOT do
	 *                        its own compose-under-bg (which would bake a stale
	 *                        captured desktop and add a frame of lag) — it only
	 *                        reconstructs alpha (the alpha-gate) so the present
	 *                        can blend the live desktop. false ⟹ the DP owns
	 *                        see-through itself (compose-under-bg / chroma-key)
	 *                        because the final present is opaque.
	 */
	void (*set_transparent_background)(struct xrt_display_processor_d3d11 *xdp, bool enabled, bool client_presents);

	/*!
	 * Tell the DP whether the on-screen presentation shows ONLY the canvas
	 * (the app self-presents its shared texture's canvas sub-region to its own
	 * window) vs the whole weave target (handle apps, where the runtime presents
	 * the full swapchain). A `_texture` app blits the shared texture and Presents
	 * itself, and for a zones frame the canvas IS the whole window — so the DP's
	 * compose-under-bg desktop-UV remap (which assumes the window shows the whole
	 * panel-sized target) must be skipped or the captured desktop is magnified
	 * (#68). Handle apps keep the remap. Set once at DP setup from the
	 * compositor's `has_shared_texture`.
	 *
	 * Optional — absent slot or NULL ⟹ the DP assumes the full target is
	 * presented (legacy behavior). Appended per ADR-020 (append-only).
	 *
	 * @param xdp      Pointer to self.
	 * @param enabled  true ⟹ the app self-presents a shared texture (canvas-only).
	 */
	void (*set_shared_texture_present)(struct xrt_display_processor_d3d11 *xdp, bool enabled);

	/*!
	 * Snap a proposed window rect to the nearest interlace-phase-aligned
	 * screen position (window-drag phase lock, #625 / XR_DXR_weave). A
	 * present-owner that moves its own window must keep the woven interlace
	 * locked to the panel phase as the window travels, or the lenticular
	 * subpixels shift under the lenses and the 3D collapses into crosstalk
	 * jitter. The vendor owns the snap math + lens parameters (ADR-019), so
	 * the runtime passes the drag-start origin top-left and the proposed
	 * target top-left (absolute screen pixels — the phase is absolute) and
	 * the DP returns the phase-snapped top-left. Only the top-left is
	 * snapped; the caller keeps the size unchanged.
	 *
	 * Optional — absent slot (older plug-in `struct_size`) or NULL ⟹ no
	 * snap support; the runtime then leaves the window at @p target_x/y.
	 * Appended per ADR-020 (append-only within a major).
	 *
	 * @param      xdp       Pointer to self.
	 * @param      origin_x  Drag-start window left, absolute screen px.
	 * @param      origin_y  Drag-start window top, absolute screen px.
	 * @param      target_x  Proposed window left, absolute screen px.
	 * @param      target_y  Proposed window top, absolute screen px.
	 * @param[out] out_x     Phase-snapped window left, absolute screen px.
	 * @param[out] out_y     Phase-snapped window top, absolute screen px.
	 * @return true if a snap was produced (out_x/out_y valid); false ⟹ the
	 *         caller uses target_x/target_y unchanged.
	 */
	bool (*snap_window_rect)(struct xrt_display_processor_d3d11 *xdp,
	                         int32_t origin_x,
	                         int32_t origin_y,
	                         int32_t target_x,
	                         int32_t target_y,
	                         int32_t *out_x,
	                         int32_t *out_y);
	/*!
	 * Per-frame presentation-timing feedback for the weave-latency control
	 * loop. The runtime reports the MEASURED weave→scanout residual of the
	 * most recently completed frame (DXGI frame statistics: SyncQPCTime of
	 * the last flipped present minus that frame's weave-record time) plus
	 * the display refresh period, so the DP can feed the vendor eye
	 * predictor an exact motion-to-photon horizon (setLatency) instead of a
	 * heuristic. Under late-weave pacing the residual sits at ~1 refresh;
	 * unpaced paths report their true (larger) value — the point of
	 * measuring rather than assuming. Called at most once per frame, before
	 * process_atlas.
	 *
	 * Optional — absent slot (older plug-in `struct_size`) or NULL ⇒ the DP
	 * keeps its own horizon heuristic. Appended per ADR-020.
	 *
	 * @param xdp                  Pointer to self.
	 * @param weave_to_scanout_ns  Measured residual of the last completed
	 *                             frame; 0 = unknown / not yet measured.
	 * @param frame_period_ns      Display refresh period; 0 = unknown.
	 */
	void (*set_frame_timing)(struct xrt_display_processor_d3d11 *xdp,
	                         uint64_t weave_to_scanout_ns,
	                         uint64_t frame_period_ns);

	/*!
	 * Re-bind the display processor to a different window WITHOUT
	 * recreating the weaver (#1008).
	 *
	 * The D3D11 weaver takes its interlace phase and target size from the
	 * window it was created against, so the runtime's only way to follow a
	 * presenter change was destroy + async recreate — ~200 ms of flat blit
	 * on every focus change, plus a graveyard entry per rebind (one DP per
	 * HWND at a time). This makes the common case free.
	 *
	 * @return true when the re-bind was performed; false when unsupported,
	 *         in which case the runtime falls back to destroy + recreate.
	 *
	 * The new HWND must be on the same display. May be called from the
	 * runtime's RENDER THREAD, so it must be bounded (no blocking waits),
	 * and it must NOT flip the hardware lens state — a re-bind is a
	 * presenter change, not a mode change.
	 *
	 * Optional — absent slot (older plug-in `struct_size`) or NULL means the
	 * runtime recreates as before. Appended per ADR-020.
	 *
	 * @param xdp            Pointer to self.
	 * @param window_handle  The new HWND to bind to.
	 */
	bool (*set_window)(struct xrt_display_processor_d3d11 *xdp, void *window_handle /* HWND */);

	/*!
	 * Report the health of the DP's vendor backend — the vendor platform
	 * service/session this DP is connected to — so the runtime can react
	 * when that backend restarts or degrades underneath a long-lived
	 * process (a service upgrade, a driver reset, a session teardown).
	 *
	 * States written to @p out_state:
	 * - @ref XRT_DP_BACKEND_STATE_OK — connected and healthy.
	 * - @ref XRT_DP_BACKEND_STATE_DEGRADED — backend down or reconnecting;
	 *   the DP is handling it and output may be temporarily untracked / 2D.
	 *   No action is needed beyond surfacing it.
	 * - @ref XRT_DP_BACKEND_STATE_STALE — the DP's backend connection is
	 *   dead and the DP cannot recover in place; destroying and recreating
	 *   the DP is the remedy.
	 *
	 * Must be cheap and non-blocking — the runtime polls it at ~1 Hz from
	 * the RENDER THREAD.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL, or a
	 * false return, means "unknown": the runtime treats that as OK.
	 * Appended per ADR-020.
	 *
	 * @param      xdp        Pointer to self.
	 * @param[out] out_state  One of the XRT_DP_BACKEND_STATE_* values.
	 * @return true when @p out_state was written.
	 */
	bool (*get_backend_state)(struct xrt_display_processor_d3d11 *xdp, uint32_t *out_state);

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
	bool (*get_scanout_caps)(struct xrt_display_processor_d3d11 *xdp, struct xrt_dp_scanout_caps *out_caps);

	/*!
	 * #206: the FORWARD-computed weave→scanout time of THIS weave, from the
	 * runtime's vsync-locked vblank grid (DXGI frame statistics). Unlike
	 * @ref set_frame_timing's retrospective residual — an estimate of a
	 * quantity that is not constant under variable weave cadence — this is
	 * the exact per-weave horizon the vendor eye predictor wants: the DP
	 * should feed it RAW (no smoothing, no deadband) to its predictor's
	 * latency input for the weave that immediately follows. Called at most
	 * once per weave, after @ref set_frame_timing and before
	 * @ref xrt_display_processor::process_atlas.
	 *
	 * 0 = no trusted grid this frame (statistics unavailable or stalled) —
	 * the DP falls back to its @ref set_frame_timing-based heuristic.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * DP keeps its heuristic. Appended after @ref get_scanout_caps per
	 * ADR-020 (append-only within a major; no version bump — gated by the
	 * variant's `base.struct_size`).
	 *
	 * @param xdp                            Pointer to self.
	 * @param predicted_weave_to_scanout_ns  Forward horizon for this weave;
	 *                                       0 = unknown.
	 */
	void (*set_predicted_scanout)(struct xrt_display_processor_d3d11 *xdp,
	                              uint64_t predicted_weave_to_scanout_ns);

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
	bool (*get_background_preview)(struct xrt_display_processor_d3d11 *xdp,
	                               struct xrt_dp_background_preview *out_preview);

	/*
	 * ── 2D→3D conversion ("lift", ADR-042, XR_DXR_lift) ─────────────────────
	 *
	 * Five optional slots, appended together per ADR-020 and announced by ONE
	 * define, XRT_DP_D3D11_HAS_LIFT. A plug-in with no conversion module leaves
	 * all five NULL (or an older plug-in's struct_size stops short of them);
	 * the runtime then reports XR_DXR_lift supportedModes = 0, state
	 * UNAVAILABLE.
	 *
	 * THREADING. The runtime calls every lift slot from ONE thread — its lift
	 * thread — on a display processor instance it created FOR lift, through
	 * the plug-in's lift-only factory (xrt_plugin_iface::create_dp_d3d11_lift;
	 * fallback: create_dp_d3d11 with a NULL window): a dedicated D3D11 device
	 * on the service's adapter, @p d3d11_context its immediate context. That
	 * instance is never asked to weave, so it must build no weaver and open no
	 * tracker session. The context has ID3D11Multithread protection enabled,
	 * so a module that flushes or signals it from its own worker is safe.
	 *
	 * SYNCHRONOUS. lift_convert / lift_convert_blob run one conversion and
	 * return its output. Asynchrony, latest-wins dropping, timestamps and the
	 * copy of the output into a runtime ring are RUNTIME code — the plug-in
	 * never queues or timestamps.
	 */

	/*!
	 * Report the module's capabilities and state (@ref xrt_dp_lift_caps). The
	 * caller pre-sets struct_size; write only fields within it. Called at DP
	 * creation and then ≤ 1 Hz while the state is not READY (to see
	 * ACTIVATING → READY). Return false = no module (same as a NULL slot).
	 */
	bool (*lift_get_caps)(struct xrt_display_processor_d3d11 *xdp, struct xrt_dp_lift_caps *out);

	/*!
	 * Create a conversion stream; return the plug-in's own id in @p out_id.
	 * False = refused (mode unsupported, too many streams): the runtime fails
	 * the app's stream.
	 */
	bool (*lift_stream_create)(struct xrt_display_processor_d3d11 *xdp,
	                           const struct xrt_dp_lift_stream_info *info,
	                           uint64_t *out_id);

	//! Destroy stream @p id and every resource it returned.
	void (*lift_stream_destroy)(struct xrt_display_processor_d3d11 *xdp, uint64_t id);

	/*!
	 * Convert one frame of stream @p id (texture modes: DEPTH, SBS, NVIEW).
	 *
	 * @param input_resource  ID3D11Resource* on the lift device, RGBA8, exactly
	 *                        @p w x @p h. Valid for the duration of the call.
	 * @param p               per-frame parameters (never NULL).
	 * @param viewpoints_xyz  @p viewpoint_floats / 3 eye positions (metres) to
	 *                        synthesize for, in the frame @p p->viewpoint_frame
	 *                        names: relative to the lifted RECT's centre from a
	 *                        runtime with XRT_DP_LIFT_HAS_VIEWPOINT_POLICY (the
	 *                        viewpoint policy already applied, ADR-048), else
	 *                        relative to the panel centre. The runtime ALWAYS
	 *                        passes them when it has them: the app's explicit
	 *                        viewpoints, else the panel DP's predicted tracked
	 *                        eyes (the pair; a module spreads N views around
	 *                        it). A plug-in must give these precedence over any
	 *                        tracker of its own — the lift DP has no tracker
	 *                        session. NULL / 0 only when no eyes are known yet.
	 * @param out_resource    ID3D11Resource* the DP owns, valid until the NEXT
	 *                        call on this stream (the runtime copies it out
	 *                        before then). SBS = 2 views side by side; NVIEW =
	 *                        view_count views side by side, view 0 leftmost;
	 *                        DEPTH = one channel.
	 * @param out_format      DXGI_FORMAT of @p out_resource.
	 * @return false = no output this frame (the runtime keeps the previous one).
	 */
	bool (*lift_convert)(struct xrt_display_processor_d3d11 *xdp,
	                     uint64_t id,
	                     void *d3d11_context,
	                     void *input_resource,
	                     uint32_t w,
	                     uint32_t h,
	                     const struct xrt_dp_lift_params *p,
	                     const float *viewpoints_xyz,
	                     uint32_t viewpoint_floats,
	                     void **out_resource,
	                     uint32_t *out_w,
	                     uint32_t *out_h,
	                     uint32_t *out_format);

	/*!
	 * Convert one photo of a GAUSSIANS stream @p id into a splat blob.
	 *
	 * Same threading and input contract as @ref lift_convert. Returns the blob
	 * as bytes the DP owns, valid until the NEXT call on this stream (the
	 * runtime copies them), in @p out_format (XRT_DP_LIFT_BLOB_*). Expected to
	 * take seconds; the runtime calls it off every latency-sensitive thread.
	 */
	bool (*lift_convert_blob)(struct xrt_display_processor_d3d11 *xdp,
	                          uint64_t id,
	                          void *d3d11_context,
	                          void *input_resource,
	                          uint32_t w,
	                          uint32_t h,
	                          const struct xrt_dp_lift_params *p,
	                          uint32_t *out_format,
	                          const void **out_bytes,
	                          size_t *out_size);

	/*!
	 * Hand the DP this frame's window-sized 2D OVERLAY layer, to composite
	 * OVER the woven 3D inside the weave of the very next @ref process_atlas
	 * (ADR-027 Amendment — 2D under the lens).
	 *
	 * The layer is flat 2D content that sits in front of (or around) the
	 * woven 3D: page text, labels, chrome. Composited after the weave as
	 * plain pixels, every eye samples a different panel column of it through
	 * the lens, so it aliases. A DP that owns the lens phase can filter it per
	 * subpixel first; that is why this layer goes to the DP and not to a
	 * runtime blit.
	 *
	 * Layer contract: target-sized (the same pixel space as process_atlas's
	 * target), PREMULTIPLIED alpha, RGBA8 / BGRA8 UNORM, alpha = where 2D
	 * covers the output. @p encoding declares its colour state; v1 producers
	 * send @ref XRT_ATLAS_ENCODING_ENCODED only, and the DP composites in
	 * that encoded space (premul "over" onto the encoded woven result, the
	 * same arithmetic as the runtime's fallback blit).
	 *
	 * Stateless, per frame: the runtime calls this before EVERY process_atlas
	 * on a path that has an overlay — with @p overlay_srv NULL when this frame
	 * has none (including a missed keyed-mutex acquire). The SRV is on the
	 * same device as process_atlas, valid until that process_atlas returns;
	 * the DP must not use it after.
	 *
	 * @return true  = the DP will composite the layer in the next weave; the
	 *                 runtime does nothing more with it.
	 *         false = not composited (unsupported now — e.g. the vendor
	 *                 runtime lacks the capability — or NULL passed); the
	 *                 runtime falls back to compositing it post-weave itself.
	 *
	 * Optional — absent slot or NULL ⟹ runtime fallback blit (today's
	 * behaviour). Appended per ADR-020 (append-only within a major).
	 *
	 * @param xdp            Pointer to self.
	 * @param d3d11_context  D3D11 immediate context (ID3D11DeviceContext*).
	 * @param overlay_srv    ID3D11ShaderResourceView* of the layer, or NULL.
	 * @param width          Layer width in pixels.
	 * @param height         Layer height in pixels.
	 * @param encoding       Colour state of the layer (v1: ENCODED).
	 * @param layer_unchanged The caller declared the layer's pixels identical to
	 *                       the previous call's (XR_DXR_weave v14): a DP that
	 *                       caches a lens prefilter of the layer may reuse it.
	 *                       Advisory — false is always correct, only slower.
	 */
	bool (*set_overlay_2d)(struct xrt_display_processor_d3d11 *xdp,
	                       void *d3d11_context,
	                       void *overlay_srv,
	                       uint32_t width,
	                       uint32_t height,
	                       enum xrt_atlas_encoding encoding,
	                       bool layer_unchanged);

	/*!
	 * Lens-filter strength for the 2D over-layer of the NEXT @ref process_atlas
	 * (XR_DXR_weave v15, ADR-027 Amendment). A DP that band-limits the layer
	 * for its lens trades aliasing against softness; @p strength picks the
	 * point: 0 = no lens filtering, 1 = the DP's full filter. NEGATIVE = the
	 * DP's own default (a vendor-tuned value; the caller did not set one).
	 *
	 * Stateless, per frame: called right before @ref set_overlay_2d whenever an
	 * overlay goes to the DP, so a DP that keeps the value sticky must take it
	 * from here every frame. Separate from set_overlay_2d because that slot
	 * shipped (v2.25.2) and its signature is frozen (ADR-020).
	 *
	 * Optional — absent slot or NULL ⟹ the DP's default is used. Appended per
	 * ADR-020 (append-only within a major).
	 *
	 * @param xdp       Pointer to self.
	 * @param strength  [0,1], or negative for the DP's default.
	 */
	void (*set_overlay_2d_filter_strength)(struct xrt_display_processor_d3d11 *xdp, float strength);

	/*!
	 * Multi-screen M6 (ADR-047 D2 on Windows, the D3D11 twin of
	 * @ref xrt_display_processor_vk::set_present_origin): where the window's
	 * client area sits on the DP's screen, so a WINDOWLESS DP (created
	 * through `create_dp_d3d11_for_screen` with a NULL window) can phase its
	 * interlace to the panel. Phase = this origin + the canvas offset handed
	 * to @ref process_atlas, in that screen's device pixels relative to its
	 * top-left; either may be negative for a window that starts off-screen.
	 * The compositor calls it every frame it weaves (cheap; a drag moves it).
	 *
	 * A DP that has the real HWND derives its phase from the window itself
	 * and may ignore this call.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * DP has no windowed-phase support and weaves display-scoped. Appended
	 * after @ref set_overlay_2d_filter_strength per ADR-020 (append-only
	 * within a major; no version bump — gated by @ref XRT_DP_HAS_SLOT).
	 *
	 * @param xdp      Pointer to self.
	 * @param panel_x  Window client-area left edge, screen-relative device px.
	 * @param panel_y  Window client-area top edge, screen-relative device px.
	 */
	void (*set_present_origin)(struct xrt_display_processor_d3d11 *xdp, int32_t panel_x, int32_t panel_y);

	/*!
	 * The auxiliary DEPTH map of the conversion @ref lift_convert just
	 * returned for stream @p id (ADR-048 Addendum A, XR_DXR_lift v3).
	 *
	 * Called by the runtime on its lift thread, immediately after a
	 * successful lift_convert of an SBS / NVIEW stream that was created with
	 * XRT_DP_LIFT_AUX_DEPTH in xrt_dp_lift_stream_info::aux_outputs — never
	 * for any other stream, never before the stream's first conversion.
	 * Same threading, device and context as lift_convert.
	 *
	 * The depth should come from the SAME inference that produced the views
	 * (report it in xrt_dp_lift_depth::same_inference). @p out->resource is
	 * DP-owned and must stay valid until the next lift_convert on @p id —
	 * the runtime copies it into its own export texture before then, so a
	 * module may keep one depth texture per stream and overwrite it.
	 *
	 * @p out arrives zeroed with struct_size pre-set (xrt_dp_lift_depth_init);
	 * write only fields within it.
	 *
	 * Optional — an absent slot (older plug-in struct_size) or NULL ⟹ no
	 * auxiliary depth (XrLiftDepthResultDXR::depthValid stays XR_FALSE).
	 * Report the capability through xrt_dp_lift_caps::aux_outputs. Appended
	 * after @ref set_present_origin per ADR-020 (append-only within a major,
	 * no ABI bump), announced by XRT_DP_D3D11_HAS_LIFT_DEPTH.
	 *
	 * @param xdp            Pointer to self.
	 * @param id             The plug-in's stream id (lift_stream_create).
	 * @param d3d11_context  The lift device's immediate context.
	 * @param[out] out       Depth map + metadata (struct_size pre-set).
	 * @return false = no depth for this conversion.
	 */
	bool (*lift_get_depth)(struct xrt_display_processor_d3d11 *xdp,
	                       uint64_t id,
	                       void *d3d11_context,
	                       struct xrt_dp_lift_depth *out);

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
	 * @ref lift_get_depth per ADR-020 (append-only within a major; no
	 * version bump — gated by @ref XRT_DP_HAS_SLOT), announced by
	 * XRT_DP_D3D11_HAS_EYE_POSITIONS_AT.
	 *
	 * @param      xdp        Pointer to self.
	 * @param      target_ns  Monotonic time the eyes are wanted for.
	 * @param[out] out        Eye positions at @p target_ns.
	 * @return true if @p out is valid.
	 */
	bool (*get_eye_positions_at)(struct xrt_display_processor_d3d11 *xdp,
	                             int64_t target_ns,
	                             struct xrt_eye_positions *out);

	/*!
	 * Will the DP weave an atlas in @p encoding if told so through
	 * @ref set_atlas_encoding? Asked before the runtime sends any encoding
	 * beyond the ENCODED/LINEAR pair that @ref get_color_capability
	 * negotiates — today @ref XRT_ATLAS_ENCODING_PQ (HDR10 atlases, #2273).
	 * A new capability value was deliberately NOT added for this: runtimes
	 * compare that capability with `== XRT_DP_COLOR_EITHER`, so a DP
	 * reporting an unknown value to an older runtime would lose its LINEAR
	 * path.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ only
	 * ENCODED/LINEAR are ever sent, exactly as before. Appended after
	 * @ref get_eye_positions_at per ADR-020, announced by
	 * XRT_DP_D3D11_HAS_ATLAS_ENCODING_QUERY.
	 *
	 * @param xdp      Pointer to self.
	 * @param encoding The encoding the runtime would send.
	 * @return true if the DP weaves @p encoding correctly.
	 */
	bool (*accepts_atlas_encoding)(struct xrt_display_processor_d3d11 *xdp, enum xrt_atlas_encoding encoding);

	/*!
	 * Which declared rendering-mode entry this DP draws (ADR-047 Amendment
	 * 10): @p mode_index is an index of the list the owning plug-in answered
	 * through `xrt_plugin_iface::get_rendering_modes_for_monitor` for this
	 * DP's screen, in that list's own order (0 = the flat 2D entry). The
	 * runtime calls it on a segment DP made by a `create_dp_d3d11_for_screen`
	 * factory whenever that screen's entry for the app's current slot
	 * changes (the app moved between 2D and 3D, or the user picked another
	 * per-screen 3D mode), before the next `process_atlas`, which then hands
	 * the DP an atlas laid out as that entry's `tile_columns` x `tile_rows`.
	 * A DP with this slot set draws that entry whatever the process-wide
	 * state of its plug-in says, so two screens of one plug-in can show two
	 * different 3D modes at once. The D3D11 twin of
	 * xrt_display_processor_vk::set_output_entry.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹
	 * the DP draws what it always drew for the atlas it is handed. Appended
	 * after @ref accepts_atlas_encoding per ADR-020 (append-only within a major; no version
	 * bump), announced by XRT_DP_D3D11_HAS_OUTPUT_ENTRY.
	 *
	 * @param xdp         Pointer to self.
	 * @param mode_index  The entry to draw, in the plug-in's per-monitor numbering.
	 */
	void (*set_output_entry)(struct xrt_display_processor_d3d11 *xdp, uint32_t mode_index);

	/*!
	 * Keep following the viewer, whatever this DP's own lens request is.
	 *
	 * The rule behind it: **a DP that is asked to weave is asked to weave for
	 * a viewer, and must know where that viewer is, even if it never makes a
	 * lens request and publishes no mask.** The runtime does not promise that
	 * the DP that weaves is the DP that switches the lens. With several woven
	 * windows on one screen (ADR-067) each window has its own DP, the
	 * screen's one mask goes through one of them, and the others are given no
	 * lens call at all. A DP that starts its tracking with its first lens
	 * request, or rests it when its own lens is no longer shown, would weave
	 * those windows for nobody.
	 *
	 * The runtime passes true while it needs this DP's viewer for a reason the
	 * DP cannot see from its lens calls, and false when the last such reason
	 * has ended. The reasons today: the DP weaves a window object (ADR-067),
	 * from that window's first woven frame until the window is hidden, covered,
	 * flat, silent for the idle time, closed, or its client gone; and a 3D
	 * screen share (ADR-061) sends this session's views to other screens,
	 * while the session's own window may be covered or in the background. One
	 * DP gets the OR of its reasons, on change only and never per frame.
	 *
	 * While true, the DP must report a tracked viewer as it would for a window
	 * whose lens it switched itself. After false, its own rules apply again:
	 * the request also keeps a camera awake, so the runtime takes it back
	 * whenever nothing needs the viewer, and a DP should let the camera rest
	 * then as it otherwise would.
	 *
	 * A DP whose tracking never depends on its own lens can leave the slot
	 * NULL. A false sent while no frames run (a window hidden or closed, the
	 * session demoted, a DP handed off, the session ending) is followed by one
	 * @ref get_predicted_eye_positions, so a DP that applies the request at
	 * its next eye read still applies it then; a true is followed by the eye
	 * read of the same frame.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * vendor's own tracking rules, as before. Appended after
	 * @ref set_output_entry per ADR-020, announced by
	 * XRT_DP_D3D11_HAS_KEEP_TRACKING.
	 *
	 * @param xdp   Pointer to self.
	 * @param keep  True while the runtime needs this DP's viewer followed.
	 */
	void (*set_keep_tracking)(struct xrt_display_processor_d3d11 *xdp, bool keep);

	/*!
	 * Lazy transparency: whether a transparency-CAPABLE session's content is
	 * actually transparent right now. The D3D11 twin of
	 * xrt_display_processor_vk::set_transparency_active.
	 *
	 * A session declares the capability once, at xrCreateSession, and most
	 * apps declare it always so a see-through toggle needs no new session.
	 * The runtime measures, per app frame, whether the atlas it hands
	 * process_atlas carries any alpha < 1 and debounces that
	 * (util/comp_lazy_transparency.h): `false` ⟹ the content is opaque and
	 * the DP may skip its transparency work (compose-under, alpha gate; it
	 * may also idle its desktop capture) and must then leave the woven target
	 * opaque; `true` ⟹ the content is transparent again. The verdict lags
	 * the pixels by one frame.
	 *
	 * Called only after @ref set_transparent_background enabled transparency,
	 * and only where the runtime owns the present.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹ the
	 * runtime never probes and transparency stays active for the session.
	 * Appended after @ref set_keep_tracking per ADR-020 (append-only within a
	 * major; no version bump), announced by XRT_DP_D3D11_HAS_TRANSPARENCY_ACTIVE.
	 */
	void (*set_transparency_active)(struct xrt_display_processor_d3d11 *xdp, bool active);
};


/*!
 * Defined when this header carries the @ref xrt_display_processor_d3d11::get_scanout_caps
 * slot, so a plug-in that must also compile against an older runtime header can
 * `#ifdef`-guard its implementation — the coupled-ABI-addition pattern used by
 * the other appended slots.
 */
#define XRT_DP_D3D11_HAS_SCANOUT_CAPS 1

/*
 * ── Plug-in ABI tripwire (ADR-020) ─────────────────────────────────────────
 *
 * The per-API DP vtable is part of the same versioned plug-in ABI as the base
 * @ref xrt_display_processor (the compositor calls it directly; the plug-in
 * factory fills it). As of ABI major v2 it carries the same 8-byte struct_size
 * header, so appending a method at the END is compatible within a major; any
 * other layout change is breaking and must bump XRT_PLUGIN_API_VERSION_CURRENT
 * (xrt_plugin.h) + re-pin every plug-in. The asserts pin each slot at
 * base-offset + index*sizeof(void *) so they hold on 64- and 32-bit.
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

#define XRT_DP_D3D11_BASE_OFF offsetof(struct xrt_display_processor_d3d11, process_atlas)
// clang-format off
XRT_DP_ABI_ASSERT(XRT_DP_D3D11_BASE_OFF == 8, XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, process_atlas)               == XRT_DP_D3D11_BASE_OFF + 0 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_predicted_eye_positions) == XRT_DP_D3D11_BASE_OFF + 1 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_window_metrics)          == XRT_DP_D3D11_BASE_OFF + 2 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, request_display_mode)        == XRT_DP_D3D11_BASE_OFF + 3 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_hardware_3d_state)       == XRT_DP_D3D11_BASE_OFF + 4 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_display_dimensions)      == XRT_DP_D3D11_BASE_OFF + 5 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_display_pixel_info)      == XRT_DP_D3D11_BASE_OFF + 6 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, is_alpha_native)             == XRT_DP_D3D11_BASE_OFF + 7 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, destroy)                     == XRT_DP_D3D11_BASE_OFF + 8 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_handoff_color_capability) == XRT_DP_D3D11_BASE_OFF + 9 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_atlas_encoding)           == XRT_DP_D3D11_BASE_OFF + 10 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_local_zone_caps)          == XRT_DP_D3D11_BASE_OFF + 11 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, publish_local_zone_mask)      == XRT_DP_D3D11_BASE_OFF + 12 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, clear_local_zone_mask)        == XRT_DP_D3D11_BASE_OFF + 13 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_background_2d)            == XRT_DP_D3D11_BASE_OFF + 14 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_eye_tracking_mode)        == XRT_DP_D3D11_BASE_OFF + 15 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_transparent_background)    == XRT_DP_D3D11_BASE_OFF + 16 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_shared_texture_present)    == XRT_DP_D3D11_BASE_OFF + 17 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, snap_window_rect)              == XRT_DP_D3D11_BASE_OFF + 18 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_frame_timing)            == XRT_DP_D3D11_BASE_OFF + 19 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_window)                  == XRT_DP_D3D11_BASE_OFF + 20 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_backend_state)           == XRT_DP_D3D11_BASE_OFF + 21 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_scanout_caps)            == XRT_DP_D3D11_BASE_OFF + 22 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_predicted_scanout)       == XRT_DP_D3D11_BASE_OFF + 23 * sizeof(void *), XRT_DP_ABI_MSG);

/*!
 * Defined when this header carries the set_predicted_scanout slot, so a plug-in
 * can compile its per-weave forward-horizon support only where the runtime
 * headers announce it — same coupled-ABI-addition pattern as
 * @ref XRT_DP_D3D11_HAS_FRAME_TIMING (#206).
 */
#define XRT_DP_D3D11_HAS_PREDICTED_SCANOUT 1
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_background_preview) == XRT_DP_D3D11_BASE_OFF + 24 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, lift_get_caps)          == XRT_DP_D3D11_BASE_OFF + 25 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, lift_stream_create)     == XRT_DP_D3D11_BASE_OFF + 26 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, lift_stream_destroy)    == XRT_DP_D3D11_BASE_OFF + 27 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, lift_convert)           == XRT_DP_D3D11_BASE_OFF + 28 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, lift_convert_blob)      == XRT_DP_D3D11_BASE_OFF + 29 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_overlay_2d)         == XRT_DP_D3D11_BASE_OFF + 30 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_overlay_2d_filter_strength) == XRT_DP_D3D11_BASE_OFF + 31 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_present_origin)     == XRT_DP_D3D11_BASE_OFF + 32 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, lift_get_depth)         == XRT_DP_D3D11_BASE_OFF + 33 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, get_eye_positions_at)   == XRT_DP_D3D11_BASE_OFF + 34 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, accepts_atlas_encoding) == XRT_DP_D3D11_BASE_OFF + 35 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_output_entry)       == XRT_DP_D3D11_BASE_OFF + 36 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_keep_tracking)      == XRT_DP_D3D11_BASE_OFF + 37 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor_d3d11, set_transparency_active) == XRT_DP_D3D11_BASE_OFF + 38 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(sizeof(struct xrt_display_processor_d3d11)                                == XRT_DP_D3D11_BASE_OFF + 39 * sizeof(void *), XRT_DP_ABI_MSG);

/*!
 * Defined when this header carries the five lift slots (lift_get_caps,
 * lift_stream_create, lift_stream_destroy, lift_convert, lift_convert_blob —
 * ADR-042, XR_DXR_lift), so a plug-in built against an older runtime can
 * #ifdef-guard its conversion module — the coupled-ABI-addition pattern used
 * by every other appended slot. Purely additive: no
 * XRT_PLUGIN_API_VERSION_CURRENT bump (ADR-020).
 */
#define XRT_DP_D3D11_HAS_LIFT 1

/*!
 * Defined when this header carries the lift_get_depth slot (ADR-048
 * Addendum A, XR_DXR_lift v3 auxiliary depth), so a plug-in built against an
 * older runtime can #ifdef-guard it. Purely additive: no
 * XRT_PLUGIN_API_VERSION_CURRENT bump (ADR-020).
 */
#define XRT_DP_D3D11_HAS_LIFT_DEPTH 1

/*!
 * Defined when this header carries the get_background_preview slot, so a
 * plug-in built against an older runtime can #ifdef-guard its implementation
 * - the coupled-ABI-addition pattern used by every other appended slot.
 */
#define XRT_DP_D3D11_HAS_BACKGROUND_PREVIEW 1

/*!
 * Defined when this header carries the set_frame_timing slot, so a plug-in
 * built against an older runtime can #ifdef-guard its implementation — the
 * coupled-ABI-addition pattern (see XRT_DP_VK_HAS_PRESENT_ORIGIN).
 */
#define XRT_DP_D3D11_HAS_FRAME_TIMING 1

/*!
 * Defined when this header carries the set_window slot (#1008), so a plug-in
 * built against an older runtime can #ifdef-guard its implementation.
 */
#define XRT_DP_D3D11_HAS_SET_WINDOW 1

/*!
 * Defined when this header carries the get_backend_state slot, so a plug-in
 * built against an older runtime can #ifdef-guard its implementation — the
 * coupled-ABI-addition pattern (see XRT_DP_VK_HAS_PRESENT_ORIGIN).
 */
#define XRT_DP_D3D11_HAS_BACKEND_STATE 1

/*!
 * Defined when this header carries the set_overlay_2d slot (ADR-027
 * Amendment — 2D under the lens), so a plug-in built against an older runtime
 * can #ifdef-guard its implementation. Purely additive: no
 * XRT_PLUGIN_API_VERSION_CURRENT bump (ADR-020).
 */
#define XRT_DP_D3D11_HAS_OVERLAY_2D 1

/*!
 * Defined when this header carries the set_overlay_2d_filter_strength slot
 * (XR_DXR_weave v15), so a plug-in built against an older runtime can
 * #ifdef-guard its implementation. Purely additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_OVERLAY_2D_FILTER_STRENGTH 1

/*!
 * Defined when this header carries the set_present_origin slot (multi-screen
 * M6), so a plug-in built against an older runtime can #ifdef-guard its
 * implementation. Purely additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_PRESENT_ORIGIN 1

/*!
 * Defined when this header carries the get_eye_positions_at slot (ADR-054
 * §4.1 / N6 Part 1, #2144 — the target-time eye query), so a plug-in built
 * against an older runtime can #ifdef-guard its implementation. Purely
 * additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_EYE_POSITIONS_AT 1

/*!
 * Defined when this header carries the accepts_atlas_encoding slot and
 * @ref XRT_ATLAS_ENCODING_PQ (#2273), so a plug-in built against an older
 * runtime can #ifdef-guard its implementation. Purely additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_ATLAS_ENCODING_QUERY 1

/*!
 * Defined when this header carries the set_output_entry slot (ADR-047
 * Amendment 10, a screen's own rendering-mode entry), so a plug-in built
 * against an older runtime can #ifdef-guard its implementation. Purely
 * additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_OUTPUT_ENTRY 1

/*!
 * Defined when this header carries the set_keep_tracking slot (ADR-061, a
 * shared session keeps its viewer tracked), so a plug-in built against an
 * older runtime can #ifdef-guard its implementation. Purely additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_KEEP_TRACKING 1

/*!
 * Defined when this header carries the set_transparency_active slot (lazy
 * transparency on D3D11), so a plug-in built against an older runtime can
 * #ifdef-guard its implementation. Purely additive (ADR-020).
 */
#define XRT_DP_D3D11_HAS_TRANSPARENCY_ACTIVE 1

// clang-format on

/*!
 * @copydoc xrt_display_processor_d3d11::process_atlas
 *
 * Helper for calling through the function pointer.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_process_atlas(struct xrt_display_processor_d3d11 *xdp,
                                           void *d3d11_context,
                                           void *atlas_srv,
                                           uint32_t view_width,
                                           uint32_t view_height,
                                           uint32_t tile_columns,
                                           uint32_t tile_rows,
                                           uint32_t format,
                                           uint32_t target_width,
                                           uint32_t target_height,
                                           int32_t canvas_offset_x,
                                           int32_t canvas_offset_y,
                                           uint32_t canvas_width,
                                           uint32_t canvas_height)
{
	xdp->process_atlas(xdp, d3d11_context, atlas_srv, view_width, view_height, tile_columns, tile_rows,
	                    format, target_width, target_height, canvas_offset_x, canvas_offset_y, canvas_width,
	                    canvas_height);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_predicted_eye_positions
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_predicted_eye_positions(struct xrt_display_processor_d3d11 *xdp,
                                                        struct xrt_eye_positions *out_eye_pos)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_predicted_eye_positions) || xdp->get_predicted_eye_positions == NULL) {
		return false;
	}
	return xdp->get_predicted_eye_positions(xdp, out_eye_pos);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_window_metrics
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_window_metrics(struct xrt_display_processor_d3d11 *xdp,
                                               struct xrt_window_metrics *out_metrics)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_window_metrics) || xdp->get_window_metrics == NULL) {
		return false;
	}
	return xdp->get_window_metrics(xdp, out_metrics);
}

/*!
 * @copydoc xrt_display_processor_d3d11::request_display_mode
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_request_display_mode(struct xrt_display_processor_d3d11 *xdp, bool enable_3d)
{
	if (!XRT_DP_HAS_SLOT(xdp, request_display_mode) || xdp->request_display_mode == NULL) {
		return false;
	}
	return xdp->request_display_mode(xdp, enable_3d);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_hardware_3d_state
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_hardware_3d_state(struct xrt_display_processor_d3d11 *xdp,
                                                  bool *out_is_3d)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_hardware_3d_state) || xdp->get_hardware_3d_state == NULL) {
		return false;
	}
	return xdp->get_hardware_3d_state(xdp, out_is_3d);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_display_dimensions
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_display_dimensions(struct xrt_display_processor_d3d11 *xdp,
                                                   float *out_width_m,
                                                   float *out_height_m)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_display_dimensions) || xdp->get_display_dimensions == NULL) {
		return false;
	}
	return xdp->get_display_dimensions(xdp, out_width_m, out_height_m);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_display_pixel_info
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_display_pixel_info(struct xrt_display_processor_d3d11 *xdp,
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
 * @copydoc xrt_display_processor_d3d11::is_alpha_native
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_is_alpha_native(struct xrt_display_processor_d3d11 *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, is_alpha_native) || xdp->is_alpha_native == NULL) {
		return false;
	}
	return xdp->is_alpha_native(xdp);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_handoff_color_capability
 * Returns @ref XRT_DP_COLOR_ENCODED if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline enum xrt_dp_color_capability
xrt_display_processor_d3d11_get_handoff_color_capability(struct xrt_display_processor_d3d11 *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_handoff_color_capability) || xdp->get_handoff_color_capability == NULL) {
		return XRT_DP_COLOR_ENCODED;
	}
	return xdp->get_handoff_color_capability(xdp);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_atlas_encoding
 * No-op if not supported (slot absent or NULL) — the DP then assumes ENCODED.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_atlas_encoding(struct xrt_display_processor_d3d11 *xdp,
                                               enum xrt_atlas_encoding atlas_encoding)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_atlas_encoding) || xdp->set_atlas_encoding == NULL) {
		return;
	}
	xdp->set_atlas_encoding(xdp, atlas_encoding);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_local_zone_caps
 * Returns false (legacy DP — caps untouched) if not supported (slot absent or
 * NULL). The caller must pre-set out_caps->struct_size.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_local_zone_caps(struct xrt_display_processor_d3d11 *xdp,
                                                struct xrt_dp_local_zone_caps *out_caps)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_local_zone_caps) || xdp->get_local_zone_caps == NULL) {
		return false;
	}
	return xdp->get_local_zone_caps(xdp, out_caps);
}

/*!
 * @copydoc xrt_display_processor_d3d11::publish_local_zone_mask
 * Returns false if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_publish_local_zone_mask(struct xrt_display_processor_d3d11 *xdp,
                                                    void *d3d11_context,
                                                    void *mask_srv,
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
	return xdp->publish_local_zone_mask(xdp, d3d11_context, mask_srv, mask_width, mask_height, screen_x, screen_y,
	                                    screen_w, screen_h, seq);
}

/*!
 * @copydoc xrt_display_processor_d3d11::clear_local_zone_mask
 * Returns false if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_clear_local_zone_mask(struct xrt_display_processor_d3d11 *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, clear_local_zone_mask) || xdp->clear_local_zone_mask == NULL) {
		return false;
	}
	return xdp->clear_local_zone_mask(xdp);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_background_2d
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_background_2d(struct xrt_display_processor_d3d11 *xdp,
                                              void *background_srv,
                                              uint32_t width,
                                              uint32_t height)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_background_2d) || xdp->set_background_2d == NULL) {
		return;
	}
	xdp->set_background_2d(xdp, background_srv, width, height);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_eye_tracking_mode
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_eye_tracking_mode(struct xrt_display_processor_d3d11 *xdp, uint32_t mode)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_eye_tracking_mode) || xdp->set_eye_tracking_mode == NULL) {
		return;
	}
	xdp->set_eye_tracking_mode(xdp, mode);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_transparent_background
 * Returns false if not supported (slot absent or NULL) — the caller then
 * leaves the DP opaque.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_set_transparent_background(struct xrt_display_processor_d3d11 *xdp,
                                                       bool enabled,
                                                       bool client_presents)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_transparent_background) || xdp->set_transparent_background == NULL) {
		return false;
	}
	xdp->set_transparent_background(xdp, enabled, client_presents);
	return true;
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_shared_texture_present
 *
 * Helper for calling through the function pointer. Returns false if the slot is
 * absent (older plug-in) or NULL — the DP then keeps its full-target assumption.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_set_shared_texture_present(struct xrt_display_processor_d3d11 *xdp, bool enabled)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_shared_texture_present) || xdp->set_shared_texture_present == NULL) {
		return false;
	}
	xdp->set_shared_texture_present(xdp, enabled);
	return true;
}

/*!
 * @copydoc xrt_display_processor_d3d11::snap_window_rect
 *
 * Helper for calling through the function pointer. Returns false (and leaves
 * out_x/out_y untouched) if the slot is absent (older plug-in) or NULL — the
 * caller then keeps target_x/target_y unchanged.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_snap_window_rect(struct xrt_display_processor_d3d11 *xdp,
                                             int32_t origin_x,
                                             int32_t origin_y,
                                             int32_t target_x,
                                             int32_t target_y,
                                             int32_t *out_x,
                                             int32_t *out_y)
{
	if (!XRT_DP_HAS_SLOT(xdp, snap_window_rect) || xdp->snap_window_rect == NULL) {
		return false;
	}
	return xdp->snap_window_rect(xdp, origin_x, origin_y, target_x, target_y, out_x, out_y);
}

/*!
 * Factory function type for creating a D3D11 display processor.
 *
 * Called by the compositor to create a display processor for a session.
 * The factory is set by the target builder at init time and stored in
 * xrt_system_compositor_info.
 *
 * @param d3d11_device   D3D11 device (ID3D11Device*).
 * @param d3d11_context  D3D11 immediate context (ID3D11DeviceContext*).
 * @param window_handle  Native window handle (HWND), may be NULL.
 * @param[out] out_xdp   Created display processor on success.
 * @return XRT_SUCCESS on success.
 */
typedef xrt_result_t (*xrt_dp_factory_d3d11_fn_t)(void *d3d11_device,
                                                   void *d3d11_context,
                                                   void *window_handle,
                                                   struct xrt_display_processor_d3d11 **out_xdp);

/*!
 * Destroy an xrt_display_processor_d3d11 — helper function.
 *
 * @param[in,out] xdp_ptr  A pointer to your display processor pointer.
 *
 * Will destroy the processor if *xdp_ptr is not NULL.
 * Will then set *xdp_ptr to NULL.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_destroy(struct xrt_display_processor_d3d11 **xdp_ptr)
{
	struct xrt_display_processor_d3d11 *xdp = *xdp_ptr;
	if (xdp == NULL) {
		return;
	}

	xdp->destroy(xdp);
	*xdp_ptr = NULL;
}



/*!
 * @copydoc xrt_display_processor_d3d11::set_frame_timing
 * No-op if not supported (slot absent or NULL) — the DP then keeps its own
 * horizon heuristic.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_frame_timing(struct xrt_display_processor_d3d11 *xdp,
                                           uint64_t weave_to_scanout_ns,
                                           uint64_t frame_period_ns)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_frame_timing) || xdp->set_frame_timing == NULL) {
		return;
	}
	xdp->set_frame_timing(xdp, weave_to_scanout_ns, frame_period_ns);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_predicted_scanout
 * No-op if not supported (slot absent or NULL) — the DP then keeps its
 * retrospective horizon heuristic.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_predicted_scanout(struct xrt_display_processor_d3d11 *xdp,
                                                  uint64_t predicted_weave_to_scanout_ns)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_predicted_scanout) || xdp->set_predicted_scanout == NULL) {
		return;
	}
	xdp->set_predicted_scanout(xdp, predicted_weave_to_scanout_ns);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_window
 * Returns false if not supported (slot absent or NULL) — the caller then
 * falls back to destroying and recreating the DP against the new window.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_set_window(struct xrt_display_processor_d3d11 *xdp, void *window_handle)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_window) || xdp->set_window == NULL) {
		return false;
	}
	return xdp->set_window(xdp, window_handle);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_backend_state
 * Returns false if not supported (slot absent or NULL) — the caller then
 * treats the backend state as unknown, i.e. @ref XRT_DP_BACKEND_STATE_OK.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_backend_state(struct xrt_display_processor_d3d11 *xdp, uint32_t *out_state)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_backend_state) || xdp->get_backend_state == NULL) {
		return false;
	}
	return xdp->get_backend_state(xdp, out_state);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_scanout_caps
 *
 * Returns false when the slot is absent (older plug-in `struct_size`), NULL, or
 * the DP declined — in every one of those cases the caller must read the scope
 * as @ref XRT_DP_WEAVE_SCOPE_CANVAS. Prefer
 * @ref xrt_display_processor_d3d11_get_weave_scope, which does that for you.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_scanout_caps(struct xrt_display_processor_d3d11 *xdp,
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
 * @public @memberof xrt_display_processor_d3d11
 */
static inline enum xrt_dp_weave_scope
xrt_display_processor_d3d11_get_weave_scope(struct xrt_display_processor_d3d11 *xdp)
{
	struct xrt_dp_scanout_caps caps;
	xrt_dp_scanout_caps_init(&caps);
	if (!xrt_display_processor_d3d11_get_scanout_caps(xdp, &caps)) {
		return XRT_DP_WEAVE_SCOPE_CANVAS;
	}
	return xrt_dp_weave_scope_clamp(caps.weave_scope);
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_background_preview
 *
 * Returns false when the slot is absent (older plug-in `struct_size`), NULL,
 * or the DP declined - in every one of those cases the caller has no
 * background source this frame, and the rear-depth policy must read that as
 * CLIPPED_NO_SOURCE, i.e. today's behaviour.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_background_preview(struct xrt_display_processor_d3d11 *xdp,
                                                   struct xrt_dp_background_preview *out_preview)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_background_preview) || xdp->get_background_preview == NULL) {
		return false;
	}
	return xdp->get_background_preview(xdp, out_preview);
}

/*!
 * @copydoc xrt_display_processor_d3d11::lift_get_caps
 *
 * Returns false when the slot is absent (older plug-in `struct_size`), NULL, or
 * the DP has no module — every one of those reads as "no lift": modes 0,
 * state UNAVAILABLE. @p out is initialised here either way.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_lift_get_caps(struct xrt_display_processor_d3d11 *xdp, struct xrt_dp_lift_caps *out)
{
	xrt_dp_lift_caps_init(out);
	if (!XRT_DP_HAS_SLOT(xdp, lift_get_caps) || xdp->lift_get_caps == NULL) {
		return false;
	}
	if (!xdp->lift_get_caps(xdp, out)) {
		xrt_dp_lift_caps_init(out);
		return false;
	}
	out->backend[sizeof(out->backend) - 1] = '\0';
	return true;
}

/*!
 * True when @p xdp carries the whole texture-mode lift contract (caps + stream
 * create/destroy + convert). A DP must provide all four or none.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_has_lift(struct xrt_display_processor_d3d11 *xdp)
{
	return XRT_DP_HAS_SLOT(xdp, lift_convert) && xdp->lift_get_caps != NULL && xdp->lift_stream_create != NULL &&
	       xdp->lift_stream_destroy != NULL && xdp->lift_convert != NULL;
}

/*!
 * @copydoc xrt_display_processor_d3d11::lift_get_depth
 *
 * Helper: pre-sets @p out (xrt_dp_lift_depth_init) and returns false — no
 * depth — when the slot is absent (older plug-in struct_size) or NULL, when
 * the DP declines, or when it returned no resource.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_lift_get_depth(struct xrt_display_processor_d3d11 *xdp,
                                           uint64_t id,
                                           void *d3d11_context,
                                           struct xrt_dp_lift_depth *out)
{
	xrt_dp_lift_depth_init(out);
	if (!XRT_DP_HAS_SLOT(xdp, lift_get_depth) || xdp->lift_get_depth == NULL) {
		return false;
	}
	if (!xdp->lift_get_depth(xdp, id, d3d11_context, out) || out->resource == NULL || out->width == 0 ||
	    out->height == 0) {
		xrt_dp_lift_depth_init(out);
		return false;
	}
	return true;
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_overlay_2d
 *
 * Helper for calling through the function pointer: false (⟹ the caller
 * blits the layer itself) when the slot is absent or NULL.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_set_overlay_2d(struct xrt_display_processor_d3d11 *xdp,
                                           void *d3d11_context,
                                           void *overlay_srv,
                                           uint32_t width,
                                           uint32_t height,
                                           enum xrt_atlas_encoding encoding,
                                           bool layer_unchanged)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_overlay_2d) || xdp->set_overlay_2d == NULL) {
		return false;
	}
	return xdp->set_overlay_2d(xdp, d3d11_context, overlay_srv, width, height, encoding, layer_unchanged);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_overlay_2d_filter_strength
 *
 * Helper for calling through the function pointer; a no-op (the DP's default
 * applies) when the slot is absent or NULL.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_overlay_2d_filter_strength(struct xrt_display_processor_d3d11 *xdp, float strength)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_overlay_2d_filter_strength) || xdp->set_overlay_2d_filter_strength == NULL) {
		return;
	}
	xdp->set_overlay_2d_filter_strength(xdp, strength);
}

//! True when @p xdp also carries lift_convert_blob (GAUSSIANS).
static inline bool
xrt_display_processor_d3d11_has_lift_blob(struct xrt_display_processor_d3d11 *xdp)
{
	return XRT_DP_HAS_SLOT(xdp, lift_convert_blob) && xdp->lift_convert_blob != NULL;
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_present_origin
 *
 * Helper for calling through the function pointer; a no-op when the slot is
 * absent (older plug-in `struct_size`) or NULL.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_present_origin(struct xrt_display_processor_d3d11 *xdp,
                                               int32_t panel_x,
                                               int32_t panel_y)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_present_origin) || xdp->set_present_origin == NULL) {
		return;
	}
	xdp->set_present_origin(xdp, panel_x, panel_y);
}

/*!
 * Does this DP answer a target-time eye query itself (the
 * @ref xrt_display_processor_d3d11::get_eye_positions_at slot is present and
 * non-NULL)? When not, the trunk uses the DP's
 * get_predicted_eye_positions answer unchanged (no display-time sampling).
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_has_eye_positions_at(struct xrt_display_processor_d3d11 *xdp)
{
	return xdp != NULL && XRT_DP_HAS_SLOT(xdp, get_eye_positions_at) && xdp->get_eye_positions_at != NULL;
}

/*!
 * @copydoc xrt_display_processor_d3d11::get_eye_positions_at
 *
 * Falls back to @ref xrt_display_processor_d3d11_get_predicted_eye_positions
 * when the slot is absent (older plug-in `struct_size`) or NULL — an older
 * plug-in keeps working and its answer means "now + the vendor's default
 * horizon". @ref xrt_display_processor_d3d11_has_eye_positions_at tells the
 * two apart.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_get_eye_positions_at(struct xrt_display_processor_d3d11 *xdp,
                                                 int64_t target_ns,
                                                 struct xrt_eye_positions *out)
{
	if (!xrt_display_processor_d3d11_has_eye_positions_at(xdp)) {
		return xrt_display_processor_d3d11_get_predicted_eye_positions(xdp, out);
	}
	return xdp->get_eye_positions_at(xdp, target_ns, out);
}

/*!
 * Does the DP's output survive a display-server resample
 * (@ref XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE)? Every "didn't answer" case —
 * absent slot, NULL, false return — is false: the conservative reading, under
 * which the runtime's 1:1 gates behave exactly as they did before the flag.
 * The D3D11 twin of @ref xrt_display_processor_vk_tolerates_resample.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_tolerates_resample(struct xrt_display_processor_d3d11 *xdp)
{
	struct xrt_dp_scanout_caps caps;
	xrt_dp_scanout_caps_init(&caps);
	if (!xrt_display_processor_d3d11_get_scanout_caps(xdp, &caps)) {
		return false;
	}
	return (caps.flags & XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE) != 0;
}

/*!
 * May this instance weave a window it does not hold
 * (@ref XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN)? Every "didn't answer"
 * case — NULL DP, absent slot, NULL, false return — is false, so a plug-in
 * built before the bit keeps its window-bound path.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_phases_from_present_origin(struct xrt_display_processor_d3d11 *xdp)
{
	if (xdp == NULL) {
		return false;
	}
	struct xrt_dp_scanout_caps caps;
	xrt_dp_scanout_caps_init(&caps);
	if (!xrt_display_processor_d3d11_get_scanout_caps(xdp, &caps)) {
		return false;
	}
	return (caps.flags & XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN) != 0;
}

/*!
 * @copydoc xrt_display_processor_d3d11::accepts_atlas_encoding
 *
 * Every "didn't answer" case — NULL DP, absent slot, NULL — is false.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_accepts_atlas_encoding(struct xrt_display_processor_d3d11 *xdp,
                                                   enum xrt_atlas_encoding encoding)
{
	if (xdp == NULL || !XRT_DP_HAS_SLOT(xdp, accepts_atlas_encoding) || xdp->accepts_atlas_encoding == NULL) {
		return false;
	}
	return xdp->accepts_atlas_encoding(xdp, encoding);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_output_entry
 *
 * Returns false if not supported (NULL DP, absent slot or NULL): the DP then
 * draws what it always drew for the atlas it is handed.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_set_output_entry(struct xrt_display_processor_d3d11 *xdp, uint32_t mode_index)
{
	if (xdp == NULL || !XRT_DP_HAS_SLOT(xdp, set_output_entry) || xdp->set_output_entry == NULL) {
		return false;
	}
	xdp->set_output_entry(xdp, mode_index);
	return true;
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_keep_tracking
 * No-op when the slot is absent or NULL.
 * @public @memberof xrt_display_processor_d3d11
 */
static inline void
xrt_display_processor_d3d11_set_keep_tracking(struct xrt_display_processor_d3d11 *xdp, bool keep)
{
	if (xdp == NULL || !XRT_DP_HAS_SLOT(xdp, set_keep_tracking) || xdp->set_keep_tracking == NULL) {
		return;
	}
	xdp->set_keep_tracking(xdp, keep);
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_transparency_active
 *
 * Returns false when the slot is absent (older plug-in `struct_size`) or NULL;
 * the caller then leaves transparency active for the session.
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_supports_transparency_active(struct xrt_display_processor_d3d11 *xdp)
{
	return xdp != NULL && XRT_DP_HAS_SLOT(xdp, set_transparency_active) && xdp->set_transparency_active != NULL;
}

/*!
 * @copydoc xrt_display_processor_d3d11::set_transparency_active
 *
 * @public @memberof xrt_display_processor_d3d11
 */
static inline bool
xrt_display_processor_d3d11_set_transparency_active(struct xrt_display_processor_d3d11 *xdp, bool active)
{
	if (!xrt_display_processor_d3d11_supports_transparency_active(xdp)) {
		return false;
	}
	xdp->set_transparency_active(xdp, active);
	return true;
}

#ifdef __cplusplus
}
#endif
