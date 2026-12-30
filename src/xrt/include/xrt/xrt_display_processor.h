// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Header for @ref xrt_display_processor interface.
 *
 * Abstracts vendor-specific atlas-to-display output processing
 * (interlacing for light field displays, SBS layout, anaglyph, etc.)
 * so the compositor remains vendor-agnostic.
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

/*
 * NOTE: the weave-scope query (`get_scanout_caps`) deliberately does NOT live
 * on this base vtable — it is appended to each per-API variant instead. This
 * struct is embedded BY VALUE in @ref xrt_display_processor_vk, so appending
 * here would move every slot that variant appends after it and misdispatch
 * calls into any already-built VK plug-in (the exact silent break ADR-020
 * exists to prevent). Vulkan callers use
 * @ref xrt_display_processor_vk_get_weave_scope.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h> // offsetof — used by the ABI tripwire at the end of this header

#ifdef __cplusplus
extern "C" {
#endif

// Forward declarations — avoid pulling in full Vulkan headers.
//
// These two are DISPATCHABLE handles, so they are `struct T *` in every build —
// unlike the non-dispatchable set below, which is pointer-sized on 64-bit and
// uint64_t on 32-bit. Declaring a dispatchable handle inside the XRT_64_BIT
// branch would be wrong on 32-bit. Identical to vulkan.h's own definitions, so
// a TU including both is fine.
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkQueue_T *VkQueue;

#ifdef XRT_64_BIT
typedef struct VkImage_T *VkImage_XDP;
typedef struct VkImageView_T *VkImageView;
typedef struct VkFramebuffer_T *VkFramebuffer;
typedef struct VkRenderPass_T *VkRenderPass;
typedef struct VkSemaphore_T *VkSemaphore_XDP; // == vulkan.h's VkSemaphore (xrt_display_processor_vk::set_weave_sync)
#else
typedef uint64_t VkImage_XDP;
typedef uint64_t VkImageView;
typedef uint64_t VkFramebuffer;
typedef uint64_t VkRenderPass;
typedef uint64_t VkSemaphore_XDP;
#endif

// Re-use Vulkan enum values without including vulkan.h.
typedef int32_t VkFormat_XDP;

// Forward declarations for types used by optional vtable methods.
struct xrt_eye_positions;
struct xrt_window_metrics;


/*
 * ── DP vendor-backend health states ────────────────────────────────────────
 *
 * Values reported through the per-API `get_backend_state` slot: the vendor
 * platform service/session a DP is connected to can restart or degrade
 * underneath a long-lived runtime process, and the runtime needs to hear about
 * it. Guarded so every DP header can define them independently of include order
 * (no MSVC C4005 redefinition).
 *
 * The slot itself lives on the per-API variants (d3d11 / d3d12 / gl / vk), NOT
 * on this base vtable: @ref xrt_display_processor_vk embeds this struct by
 * value, so growing it here would move every appended slot of that variant and
 * misdispatch calls into any already-built VK-variant plug-in — the silent
 * break ADR-020 exists to prevent. Vulkan callers use
 * @ref xrt_display_processor_vk_get_backend_state.
 */
#ifndef XRT_DP_BACKEND_STATE_OK
//! Backend connected and healthy.
#define XRT_DP_BACKEND_STATE_OK 0u
//! Backend down or reconnecting — the DP is handling it; surface only.
#define XRT_DP_BACKEND_STATE_DEGRADED 1u
//! Backend connection dead and unrecoverable in place — recreate the DP.
#define XRT_DP_BACKEND_STATE_STALE 2u
#endif

/*
 * ── Background preview (rear depth budget) ─────────────────────────────────
 *
 * A small CPU-side snapshot of what is on the panel BEHIND the app's canvas,
 * produced by the DP that already captures the desktop for compose-under-bg.
 * The runtime analyses it for horizontal-disparity cue energy and turns the
 * answer into the app-facing rear depth budget (XR_DXR_depth_budget). The DP
 * decides nothing perceptual - it only hands over pixels.
 *
 * The slot that returns this lives on the per-API variants (d3d11 / d3d12 /
 * gl / vk / metal), NOT on the base vtable below: @ref
 * xrt_display_processor_vk embeds that struct by value, so growing it would
 * move every appended slot of the VK variant and misdispatch calls into an
 * already-built plug-in - the silent break ADR-020 exists to prevent.
 */

//! @ref xrt_dp_background_preview::flags - the source KNOWS the preview no longer reflects the
//! screen (capture session lost, monitor changed). An unchanged desktop is NOT stale: capture
//! sources deliver only on change, so an old generation is still a valid description.
#define XRT_DP_BG_PREVIEW_STALE 0x1u

/*!
 * One background preview, borrowed from the DP for the duration of the call.
 *
 * @ref bgra points at DP-owned memory that stays valid only until the next
 * `process_atlas()` on the same DP (i.e. within one render-thread frame). The
 * runtime analyses it immediately and never retains the pointer.
 *
 * @ingroup xrt_iface
 */
struct xrt_dp_background_preview
{
	//! `sizeof(*this)` - set by the RUNTIME before the call (see @ref xrt_dp_background_preview_init).
	uint32_t struct_size;
	//! Monotonic; changes only when the underlying capture advanced.
	uint32_t generation;
	//! Preview dimensions, both <= 512. 0,0 = the DP has no preview.
	uint32_t width, height;
	//! Row pitch of @ref bgra in bytes; >= width * 4.
	uint32_t stride_bytes;
	//! BGRA8, top-down. Valid until the next process_atlas() on this DP.
	const uint8_t *bgra;
	/*!
	 * Region of the monitor the preview covers, in CANVAS-normalised
	 * coordinates: (0,0) = canvas top-left, (1,1) = canvas bottom-right.
	 * Normally 0,0,1,1 (the desktop region directly under the app canvas);
	 * a DP that includes a margin says so here.
	 *
	 * A DP made with the app's window measures against that window's client
	 * area, also while it weaves only a part of it (a window spanning
	 * screens): a preview cut at its screen's edge covers less than 0,0,1,1.
	 * A windowless DP measures against the canvas process_atlas() gave it.
	 */
	float canvas_u0, canvas_v0, canvas_u1, canvas_v1;
	//! XRT_DP_BG_PREVIEW_* bits.
	uint32_t flags;
	uint32_t reserved[7];
};

/*!
 * Pre-set @p preview for a `get_background_preview` call: zero it and stamp
 * the caller's `struct_size`. Every call site uses this so the convention is
 * stated once (mirrors @ref xrt_dp_scanout_caps_init).
 *
 * @ingroup xrt_iface
 */
static inline void
xrt_dp_background_preview_init(struct xrt_dp_background_preview *preview)
{
	for (size_t i = 0; i < sizeof(*preview); i++) {
		((char *)preview)[i] = 0;
	}
	preview->struct_size = (uint32_t)sizeof(*preview);
}

/*!
 * @interface xrt_display_processor
 *
 * Generic display output processor that converts a tiled atlas texture
 * into the final display output format. Each vendor (Leia SR SDK, CNSDK,
 * simulation, etc.) provides its own implementation.
 *
 * The compositor calls process_atlas() after compositing all views
 * into an atlas texture, and the display processor produces the final output
 * (interlaced light field pattern, side-by-side, anaglyph, etc.).
 *
 * Lifecycle:
 * - Created by the vendor driver or builder
 * - Passed to the compositor at init time
 * - Compositor calls process_atlas() each frame
 * - Compositor calls xrt_display_processor_destroy() at shutdown
 *
 * Threads (every per-API variant of this interface, all platforms):
 * - The runtime makes ONE call at a time into one display processor instance.
 * - Successive calls into the same instance may come from DIFFERENT threads.
 *   An instance may be created on one thread, weave on a second, be given a
 *   display-mode request or a zone mask from a third between two weaves, and
 *   be destroyed on a fourth. (The D3D11 service creates an instance on the
 *   client's thread and releases it on its render thread; the desktop-Linux
 *   service engine creates a window object's instance on a bring-up thread,
 *   weaves on the client's connection thread, and brings an instance's zone
 *   mask up to date from the thread of whichever client changed the screen.)
 * - Calls into DIFFERENT instances may run at the same time, creation and
 *   destruction of one included while another weaves. State an implementation
 *   shares between its instances (a vendor SDK context, a lens, a tracker) is
 *   the implementation's to guard.
 * - An implementation whose backend has thread affinity (a context bound to
 *   its creating thread, a vendor SDK that must be driven from one thread)
 *   hands the work over internally. It must not rely on the caller's thread.
 * Slots that document a narrower rule ("on the frame thread, before the next
 * process_atlas") say WHEN a call is made, not WHICH OS thread makes it.
 *
 * @ingroup xrt_iface
 */
struct xrt_display_processor
{
	/*!
	 * `sizeof(struct xrt_display_processor)` as known at the *plug-in's*
	 * compile time. Set by the plug-in factory before handing the vtable
	 * back. The runtime treats any vtable slot whose bytes fall at or past
	 * this offset as absent (NULL / unsupported) — see @ref XRT_DP_HAS_SLOT
	 * and ADR-020 rule 1. Together with @ref reserved_0 this is an 8-byte
	 * header (mirroring @ref xrt_plugin_display_info) so @ref process_atlas
	 * lands at offset 8 on both 64-bit and 32-bit/Android targets.
	 */
	uint32_t struct_size;

	/*! Reserved for alignment / future flags. Must be 0. */
	uint32_t reserved_0;

	/*!
	 * @name Interface Methods
	 * @{
	 */

	/*!
	 * Process a tiled atlas texture into the final display output.
	 *
	 * Called by the compositor after layer compositing is complete.
	 * The implementation records Vulkan commands into @p cmd_buffer
	 * that transform the atlas texture into the target framebuffer
	 * in the display's native format.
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
	 * @param      cmd_buffer       Vulkan command buffer to record into.
	 * @param      atlas_image      Atlas VkImage handle (for copy/blit ops).
	 * @param      atlas_view       Atlas image view (tiled views).
	 * @param      view_width       Width of one view in the atlas in pixels.
	 * @param      view_height      Height of one view in the atlas in pixels.
	 * @param      tile_columns     Number of tile columns in the atlas layout.
	 * @param      tile_rows        Number of tile rows in the atlas layout.
	 * @param      view_format      Vulkan format of the atlas texture. (The atlas
	 *                              *encoding state* — ADR-021 — is conveyed
	 *                              out-of-band via @ref set_atlas_encoding, not
	 *                              this format, so older plug-ins that consume
	 *                              the real format keep working.)
	 * @param      target_fb        Target framebuffer to render into.
	 * @param      target_image     Target VkImage handle (for blit/copy ops).
	 * @param      target_width     Width of the target framebuffer in pixels.
	 * @param      target_height    Height of the target framebuffer in pixels.
	 * @param      target_format    Vulkan format of the target framebuffer.
	 * @param      canvas_offset_x  Canvas left edge in window client-area pixels (0 = no offset).
	 * @param      canvas_offset_y  Canvas top edge in window client-area pixels (0 = no offset).
	 * @param      canvas_width     Canvas width in pixels (0 = fills full window/target).
	 * @param      canvas_height    Canvas height in pixels (0 = fills full window/target).
	 */
	void (*process_atlas)(struct xrt_display_processor *xdp,
	                      VkCommandBuffer cmd_buffer,
	                      VkImage_XDP atlas_image,
	                      VkImageView atlas_view,
	                      uint32_t view_width,
	                      uint32_t view_height,
	                      uint32_t tile_columns,
	                      uint32_t tile_rows,
	                      VkFormat_XDP view_format,
	                      VkFramebuffer target_fb,
	                      VkImage_XDP target_image,
	                      uint32_t target_width,
	                      uint32_t target_height,
	                      VkFormat_XDP target_format,
	                      int32_t canvas_offset_x,
	                      int32_t canvas_offset_y,
	                      uint32_t canvas_width,
	                      uint32_t canvas_height);

	/*!
	 * Get predicted eye positions from vendor eye tracking SDK.
	 * Optional — NULL means not supported.
	 *
	 * The horizon is the VENDOR's: this answers "now + the vendor's default
	 * prediction" (ADR-054 §4.1). A caller that knows when its pixels will
	 * be seen asks for that instant instead through the target-time query —
	 * `get_eye_positions_at` on each per-API vtable (for Vulkan it lives on
	 * @ref xrt_display_processor_vk, because that variant embeds this base
	 * by value and a base append would move every variant slot; N6 Part 1,
	 * #2144). The runtime samples a fallback answer at its target itself
	 * (util/u_eye_history.h) when a DP has no target-time slot.
	 *
	 * @param      xdp           Pointer to self.
	 * @param[out] out_eye_pos   Predicted N-view eye positions.
	 * @return true if eye positions are valid.
	 */
	bool (*get_predicted_eye_positions)(struct xrt_display_processor *xdp,
	                                    struct xrt_eye_positions *out_eye_pos);

	/*!
	 * Get window metrics for adaptive FOV calculation.
	 * Optional — NULL means not supported.
	 *
	 * @param      xdp          Pointer to self.
	 * @param[out] out_metrics  Window and display geometry.
	 * @return true if metrics are valid.
	 */
	bool (*get_window_metrics)(struct xrt_display_processor *xdp,
	                           struct xrt_window_metrics *out_metrics);

	/*!
	 * Request a display mode switch (2D/3D).
	 * Optional — NULL means not supported.
	 *
	 * @param xdp        Pointer to self.
	 * @param enable_3d  true for 3D mode, false for 2D mode.
	 * @return true if the request was accepted.
	 */
	bool (*request_display_mode)(struct xrt_display_processor *xdp,
	                             bool enable_3d);

	/*!
	 * Query hardware 3D display state from vendor SDK.
	 * Optional — NULL means not supported.
	 *
	 * @param      xdp           Pointer to self.
	 * @param[out] out_is_3d     true if hardware is currently in 3D mode.
	 * @return true if query succeeded (vendor SDK available).
	 */
	bool (*get_hardware_3d_state)(struct xrt_display_processor *xdp,
	                              bool *out_is_3d);

	/*!
	 * Get the Vulkan render pass used by this display processor.
	 * Required by compositors that need to create VkFramebuffers
	 * for the display processor's render pass.
	 * Optional — NULL means not supported.
	 *
	 * @param xdp  Pointer to self.
	 * @return VkRenderPass handle, or VK_NULL_HANDLE if not available.
	 */
	VkRenderPass (*get_render_pass)(struct xrt_display_processor *xdp);

	/*!
	 * Get physical display dimensions in meters.
	 * Optional — NULL means not supported.
	 *
	 * @param      xdp           Pointer to self.
	 * @param[out] out_width_m   Physical width in meters.
	 * @param[out] out_height_m  Physical height in meters.
	 * @return true if dimensions are valid.
	 */
	bool (*get_display_dimensions)(struct xrt_display_processor *xdp,
	                               float *out_width_m,
	                               float *out_height_m);

	/*!
	 * Get native display pixel info (resolution and screen position).
	 * Optional — NULL means not supported.
	 *
	 * @param      xdp               Pointer to self.
	 * @param[out] out_pixel_width   Native panel width in pixels.
	 * @param[out] out_pixel_height  Native panel height in pixels.
	 * @param[out] out_screen_left   Display left edge in screen coordinates.
	 * @param[out] out_screen_top    Display top edge in screen coordinates.
	 * @return true if info is valid.
	 */
	bool (*get_display_pixel_info)(struct xrt_display_processor *xdp,
	                               uint32_t *out_pixel_width,
	                               uint32_t *out_pixel_height,
	                               int32_t *out_screen_left,
	                               int32_t *out_screen_top);

	/*!
	 * Whether this display processor passes per-pixel alpha through to its
	 * output stage. true for processors that sample atlas alpha and write it
	 * to the framebuffer (sim_display); false (or NULL) for processors that
	 * interlace into opaque RGB and need the chroma-key trick to recover
	 * transparency post-weave (Leia).
	 *
	 * Optional — NULL means false.
	 *
	 * @param xdp Pointer to self.
	 * @return true if alpha is preserved end-to-end through process_atlas.
	 */
	bool (*is_alpha_native)(struct xrt_display_processor *xdp);

	/*!
	 * Whether process_atlas records into its own VkCommandBuffer and submits
	 * it to the queue internally, rather than recording into the cmd_buffer
	 * passed by the compositor.
	 *
	 * When true, the compositor:
	 *   - Ends and submits its pre-DP cmd_buffer (window-space layer
	 *     composite, atlas crop) before calling process_atlas, so the GPU
	 *     order matches the source order.
	 *   - Passes VK_NULL_HANDLE for the cmd_buffer arg to process_atlas
	 *     (the DP is expected to ignore it).
	 *   - Skips its own post-process_atlas queue submit for the frame.
	 *
	 * Used by DPs that wrap a vendor SDK whose API records and submits
	 * internally (e.g. CNSDK's leia_interlacer_vulkan_do_post_process).
	 *
	 * Optional — NULL means false (compositor records-and-submits as usual).
	 *
	 * @param xdp Pointer to self.
	 * @return true if process_atlas submits its own cmd buffer.
	 */
	bool (*is_self_submitting)(struct xrt_display_processor *xdp);

	/*!
	 * Notify the display processor that **this session's output window is
	 * not visible** — its surface was destroyed, or the session ended.
	 *
	 * ## The contract (#1039, ADR-036)
	 *
	 * `on_pause` means *"stop weaving and **release your lens
	 * preference**"*. It does **NOT** mean *"force the panel to 2D"*.
	 *
	 * The switchable-3D lens is **display-global** but the runtime drives
	 * it **per window**: with N concurrently woven windows on one panel,
	 * the lens must stay on while *any* of them is visible and wants 3D.
	 * A display processor therefore never commands the panel — it only
	 * casts a vote, and the vendor's arbiter (on Android, a binder
	 * bind-refcount over a multi-client backlight service; on LeiaSR, the
	 * per-client hint protocol) ORs the votes together. "Last one out
	 * turns the light off" then falls out for free, which is exactly the
	 * stuck-3D-after-close case (#563) — the last vote released drops the
	 * refcount to zero and the arbiter flattens the panel itself.
	 *
	 * Concretely, a DP that owns a vendor lens vote MUST, on `on_pause`:
	 *   - stop weaving / stop touching the output surface, and
	 *   - **release** its vote (unbind / refcount--), NOT write a global
	 *     "2D" mode through a legacy single-client path. If the vendor
	 *     stack only offers a global force-2D, say so in the plug-in's
	 *     docs and treat it as a vendor gap, not as the contract.
	 * Everything else is free-form power saving: drop face-tracking
	 * cameras, release GPU scratch, etc.
	 *
	 * The runtime guarantees this call is **edge-triggered and paired**:
	 * it fires once per visible→hidden transition of *this* session's
	 * window (Android: `MonadoView.surfaceDestroyed` →
	 * `Client.clearAppSurface` → `android_globals_clear_window` →
	 * `comp_multi_system::android_window_transition_locked`; plus
	 * `multi_compositor_end_session`), and is always followed by exactly
	 * one @ref on_resume or by @ref destroy. It is keyed on **surface
	 * visibility**, never on Activity `onPause` — in multi-window only
	 * one Activity is top-resumed while both windows are on screen and
	 * weaving.
	 *
	 * Known gap: a window that is fully *occluded* but whose surface still
	 * exists does not produce an `on_pause` — SurfaceFlinger does not
	 * throttle occluded layers, so the runtime has no signal. Such a
	 * window keeps weaving (and keeps its vote).
	 *
	 * Idempotent. Safe to call before the vendor SDK is fully
	 * initialized — the vendor wrapper should no-op in that case.
	 *
	 * Optional — NULL means the vendor doesn't need pause notifications.
	 *
	 * @param xdp Pointer to self.
	 */
	void (*on_pause)(struct xrt_display_processor *xdp);

	/*!
	 * Notify the display processor that this session's output window is
	 * visible again. Counterpart of @ref on_pause: **re-assert** the lens
	 * preference (re-bind / refcount++) and resume weaving.
	 *
	 * Fires once per hidden→visible transition of this session's window
	 * (surface re-published, or the session begun / the cached DP
	 * re-adopted, see #1046).
	 *
	 * Idempotent. Optional — NULL means no-op.
	 *
	 * @param xdp Pointer to self.
	 */
	void (*on_resume)(struct xrt_display_processor *xdp);

	/*!
	 * Destroy this display processor and free all resources.
	 *
	 * Implies @ref on_pause: any lens preference still held MUST be
	 * released here (#1039), whether or not `on_pause` ran first. This is
	 * the last chance — the process may exit immediately afterwards.
	 *
	 * @param xdp Pointer to self.
	 */
	void (*destroy)(struct xrt_display_processor *xdp);

	/*!
	 * Declare which atlas encoding state(s) this DP accepts at handoff
	 * (ADR-021 §3, @ref xrt_dp_color_capability).
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL ⟹
	 * @ref XRT_DP_COLOR_ENCODED, preserving Model-A passthrough. Appended at
	 * the end per ADR-020 (append-only within a major); see the ABI tripwire
	 * below.
	 *
	 * @param xdp Pointer to self.
	 * @return The DP's accepted handoff encoding capability.
	 */
	enum xrt_dp_color_capability (*get_handoff_color_capability)(struct xrt_display_processor *xdp);

	/*!
	 * Declare the encoding state of the atlas the runtime will send on the
	 * *next* @ref process_atlas call (ADR-021 per-frame runtime intent). The DP
	 * stores it and configures itself (e.g. enabling an output sRGB encode when
	 * the atlas is LINEAR). Conveyed out-of-band (not via the process_atlas
	 * format arg) so older plug-ins that consume the real format are unaffected.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL means the
	 * runtime can't declare and the DP assumes @ref XRT_ATLAS_ENCODING_ENCODED
	 * (Model-A passthrough). Appended per ADR-020 (append-only within a major).
	 *
	 * @param xdp            Pointer to self.
	 * @param atlas_encoding Encoding of the atlas for the next process_atlas.
	 */
	void (*set_atlas_encoding)(struct xrt_display_processor *xdp, enum xrt_atlas_encoding atlas_encoding);

	/*!
	 * Hand the DP the compositor's image view for the target image it is
	 * about to receive in the next @ref process_atlas call. Called once per
	 * frame, immediately before process_atlas, for self-submitting DPs that
	 * must build their own destination VkFramebuffer (the compositor passes
	 * VK_NULL_HANDLE for target_fb in that case). Reusing the compositor's
	 * existing, lifecycle-managed swapchain view lets the DP avoid creating
	 * its own VkImageView on swapchain images — which some Android (Adreno)
	 * drivers fault on — and keeps view lifetimes tied to swapchain
	 * (re)creation that only the compositor tracks.
	 *
	 * Optional — NULL means not supported (DP must source the view itself).
	 *
	 * @param xdp         Pointer to self.
	 * @param color_view  Compositor's VkImageView for the upcoming target image.
	 */
	void (*set_target_color_view)(struct xrt_display_processor *xdp,
	                              VkImageView color_view);

	/*!
	 * Hand the DP this frame's flattened 2D-under backdrop (#491 part 3).
	 * Called once per frame, immediately before @ref process_atlas, when the
	 * frame carries Local2D layers that sit *before* the projection in
	 * xrEndFrame list order (the "under" layers). The runtime flattens them
	 * into a single premultiplied-RGBA texture in the same client-window pixel
	 * space / canvas rect as process_atlas and passes its view here. The DP
	 * composites it OVER its captured desktop background (`backdrop over
	 * desktop`, honoring the backdrop's alpha so a semi-transparent backdrop
	 * reveals the desktop) and uses the result as the under-3D background for
	 * the NEXT process_atlas. The view is left in SHADER_READ_ONLY_OPTIMAL /
	 * SAMPLED and outlives the process_atlas call.
	 *
	 * Pass VK_NULL_HANDLE (or width/height 0) to clear — no backdrop this
	 * frame, so the DP falls back to its desktop-only background (today's
	 * behavior).
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL means the
	 * runtime keeps part-1-only behavior (overlay-only, no under-layer) so old
	 * plug-ins are unaffected. Appended per ADR-020 (append-only within a major).
	 *
	 * @param xdp            Pointer to self.
	 * @param background_view Flattened premultiplied backdrop view (or NULL to clear).
	 * @param width          Backdrop width in pixels.
	 * @param height         Backdrop height in pixels.
	 */
	void (*set_background_2d)(struct xrt_display_processor *xdp,
	                          VkImageView background_view,
	                          uint32_t width,
	                          uint32_t height);

	/*!
	 * Select the eye-tracking control mode this DP should enact
	 * (MANAGED vs MANUAL — see @ref docs/specs/vendor/eye-tracking-modes.md).
	 * This is the *policy* counterpart to @ref request_display_mode (an
	 * imperative 2D/3D hardware command): it tells the vendor whether to own
	 * the tracking-loss lifecycle on its side.
	 *
	 *   - mode 0 (MANAGED): the vendor SDK runs the grace period + collapse
	 *     animation + auto 2D⇄3D switch on tracking loss/recovery; the app is
	 *     passive and reads filtered positions + `isTracking`.
	 *   - mode 1 (MANUAL): the vendor stands down (no animation, no auto-switch,
	 *     reports `isTracking` immediately); the app drives 2D⇄3D itself via
	 *     @ref request_display_mode / xrRequestDisplayRenderingModeDXR.
	 *
	 * The runtime only ever passes a mode the DP's plug-in advertised in
	 * `xrt_plugin_display_info.supported_eye_tracking_modes`, and pushes the
	 * advertised default once at session start. The runtime carries no
	 * MANAGED/MANUAL assumption — a DP that supports only one mode (or none)
	 * simply leaves this slot NULL or ignores the unsupported value.
	 *
	 * Optional — an absent slot (older plug-in `struct_size`) or NULL means the
	 * DP doesn't react to mode selection. Appended at the end per ADR-020
	 * (append-only within a major; no version bump — gated by @ref XRT_DP_HAS_SLOT).
	 *
	 * @param xdp   Pointer to self.
	 * @param mode  0 = MANAGED, 1 = MANUAL.
	 */
	void (*set_eye_tracking_mode)(struct xrt_display_processor *xdp, uint32_t mode);

	/*!
	 * Query the DP's local 2D/3D-zone capability (#224 Phase 0, ADR-027
	 * Decision 5 — Vulkan port of the D3D11 slot). The caller pre-sets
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
	bool (*get_local_zone_caps)(struct xrt_display_processor *xdp,
	                            struct xrt_dp_local_zone_caps *out_caps);

	/*!
	 * Publish this client's screen-anchored 3D-zone mask (#224 Phase 0;
	 * wish semantics per ADR-027 Decision 5 — Vulkan port of the D3D11
	 * slot, mask handle following this header's @ref set_background_2d
	 * VkImageView convention).
	 *
	 * The runtime owns the mask image (R8_UNORM, client-window pixels) and
	 * passes its view here; the view is in SHADER_READ_ONLY_OPTIMAL /
	 * SAMPLED for the duration of the call (all GPU writes producing it
	 * have been submitted and completed) — the DP samples or copies it
	 * DURING this call and must not hold the view past return.
	 * @p screen_x/y/w/h anchor the mask's pixel space on the panel in
	 * physical screen pixels (post-DPI client rect). @p seq is the mask
	 * CONTENT generation — monotonic, bumped only when the published
	 * content changes (xrSubmitLocal3DZoneDXR, a wish re-raster, an
	 * explicit-wish change); same-seq publishes differ only in the screen
	 * anchor, so a vendor evaluates content once per generation.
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
	 * A PER-SCREEN mask (several weave windows on one screen, XR_DXR_weave
	 * v27 / ADR-067 §6.3: the union of the visible 3D areas of every window
	 * on the screen, written by one instance per screen): the anchor is then
	 * the SCREEN's rect in that screen's physical pixels, in the coordinate
	 * space the caller uses for its window geometry, and the mask's pixel
	 * space covers the whole screen (mask_width/height are the screen size
	 * divided by the runtime's cell size, not a window size). On desktop
	 * Linux that is the screen's top-left in the window-placement space the
	 * present origin is derived from (@ref set_present_origin), with the
	 * screen's device-pixel size; the service engine publishes on a content
	 * change (a new @p seq), not every frame. While it writes the screen's
	 * mask it publishes every generation, an ALL-ZERO one too: an all-zero
	 * mask means "no 3D area on this screen" (every window declares nothing,
	 * or none of its 3D areas can be seen), also for a screen that starts
	 * with zero areas. What the panel then does is the display processor's
	 * decision alone. It calls @ref clear_local_zone_mask only on an instance
	 * that is no longer the screen's writer (after the new writer has the
	 * mask) and at teardown. An instance cannot tell the two kinds of mask
	 * apart by the call and does not need to: the mask says where on the
	 * panel 3D is wished, whoever owns the pixels there.
	 *
	 * The DP may record and submit work that reads @p mask_view on the
	 * runtime's queue (the bundle's main queue, under its queue lock) within
	 * this call; the runtime keeps the image alive until that queue has
	 * drained, but the DP must not use the view after the call returns
	 * outside work already submitted.
	 *
	 * Optional — absent slot or NULL ⟹ not supported (see
	 * @ref get_local_zone_caps). Appended per ADR-020.
	 *
	 * @param xdp          Pointer to self.
	 * @param mask_view    Mask view (VkImageView, R8_UNORM, SHADER_READ_ONLY_OPTIMAL).
	 * @param mask_width   Mask width in client-window pixels.
	 * @param mask_height  Mask height in client-window pixels.
	 * @param screen_x     Client-area left edge in physical screen pixels.
	 * @param screen_y     Client-area top edge in physical screen pixels.
	 * @param screen_w     Client-area width in physical screen pixels.
	 * @param screen_h     Client-area height in physical screen pixels.
	 * @param seq          Mask content generation.
	 * @return true if the publish was accepted.
	 */
	bool (*publish_local_zone_mask)(struct xrt_display_processor *xdp,
	                                VkImageView mask_view,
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
	 * active mask is destroyed or the session ends; the client's
	 * contribution disappears from the vendor's union on the next
	 * arbitration pass.
	 *
	 * NOT the same as an all-zero mask. An all-zero publish says "no 3D
	 * area here" and is a declaration the display processor acts on; a
	 * clear says "no declaration from me any more". The desktop-Linux weave
	 * engine (XR_DXR_weave v27, ADR-067 §6.3) publishes an all-zero mask
	 * when no 3D area is left on the screen, and clears only an instance
	 * that stopped writing the screen's mask, and at teardown.
	 *
	 * Optional — absent slot or NULL ⟹ not supported. Appended per ADR-020.
	 *
	 * @param xdp Pointer to self.
	 * @return true if the clear was accepted.
	 */
	bool (*clear_local_zone_mask)(struct xrt_display_processor *xdp);

	/*! @} */
};

/*
 * ── Plug-in ABI tripwire (ADR-020) ─────────────────────────────────────────
 *
 * `xrt_display_processor` is a vtable shared across the runtime ↔ vendor-plug-in
 * DLL boundary (ADR-019). As of ABI major v2 it carries a `struct_size` header
 * (see the struct above): the plug-in reports how many slots it built, and the
 * runtime treats any slot at/past that offset as absent (NULL) via
 * @ref XRT_DP_HAS_SLOT. That makes *appending* a new method at the END
 * backward- and forward-compatible WITHIN a major — no version bump needed.
 *
 * What is STILL breaking (and trips an assert below): reordering an existing
 * slot, removing one, changing a signature, or inserting anywhere but the end.
 * That is exactly what broke standalone-VK weaving — on_pause/on_resume were
 * inserted mid-struct (before destroy) without a version bump, so a runtime
 * vtable call landed on the wrong slot (a plug-in's destroy). See ADR-020.
 *
 * If you change anything that trips an assert below, you are making a BREAKING
 * ABI change. In the SAME change you MUST:
 *   1. Bump XRT_PLUGIN_API_VERSION_CURRENT in xrt_plugin.h (major),
 *   2. Update the slot indices / count here,
 *   3. Re-pin + rebuild every vendor plug-in (e.g. leia-plugin's
 *      DXR_RUNTIME_GIT_TAG and its CI runtime-checkout ref) and the bundle.
 * To add a method WITHOUT a major bump: append it at the very END (after the
 * last slot below), add its assert, bump the size assert, and gate its wrapper
 * on @ref XRT_DP_HAS_SLOT — old plug-ins (smaller struct_size) see it as absent.
 *
 * Offsets are anchored at XRT_DP_BASE_OFF (the offset of the first slot, after
 * the 8-byte struct_size header) plus (slot index) * sizeof(void *), so the
 * check holds on both 64-bit and 32-bit (Android) builds.
 */
// Guarded so the per-API xrt_display_processor_<api>.h headers can define the
// same helpers regardless of include order (no MSVC C4005 redefinition).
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

/*!
 * Offset of the first vtable slot (`process_atlas`), i.e. the size of the
 * struct_size header. Asserted == 8 below so it holds identically on 64-bit
 * (8 = one pointer slot) and 32-bit/Android (8 = two pointer slots).
 */
#define XRT_DP_BASE_OFF offsetof(struct xrt_display_processor, process_atlas)

// clang-format off
XRT_DP_ABI_ASSERT(XRT_DP_BASE_OFF == 8, XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, process_atlas)                == XRT_DP_BASE_OFF +  0 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_predicted_eye_positions)  == XRT_DP_BASE_OFF +  1 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_window_metrics)           == XRT_DP_BASE_OFF +  2 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, request_display_mode)         == XRT_DP_BASE_OFF +  3 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_hardware_3d_state)        == XRT_DP_BASE_OFF +  4 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_render_pass)              == XRT_DP_BASE_OFF +  5 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_display_dimensions)       == XRT_DP_BASE_OFF +  6 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_display_pixel_info)       == XRT_DP_BASE_OFF +  7 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, is_alpha_native)              == XRT_DP_BASE_OFF +  8 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, is_self_submitting)           == XRT_DP_BASE_OFF +  9 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, on_pause)                     == XRT_DP_BASE_OFF + 10 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, on_resume)                    == XRT_DP_BASE_OFF + 11 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, destroy)                      == XRT_DP_BASE_OFF + 12 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_handoff_color_capability) == XRT_DP_BASE_OFF + 13 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, set_atlas_encoding)            == XRT_DP_BASE_OFF + 14 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, set_target_color_view)        == XRT_DP_BASE_OFF + 15 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, set_background_2d)             == XRT_DP_BASE_OFF + 16 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, set_eye_tracking_mode)         == XRT_DP_BASE_OFF + 17 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, get_local_zone_caps)           == XRT_DP_BASE_OFF + 18 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, publish_local_zone_mask)       == XRT_DP_BASE_OFF + 19 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(offsetof(struct xrt_display_processor, clear_local_zone_mask)         == XRT_DP_BASE_OFF + 20 * sizeof(void *), XRT_DP_ABI_MSG);
XRT_DP_ABI_ASSERT(sizeof(struct xrt_display_processor)                                 == XRT_DP_BASE_OFF + 21 * sizeof(void *), XRT_DP_ABI_MSG);
// clang-format on

/*!
 * True when the vtable @p xdp actually carries the slot @p field — i.e. the
 * plug-in that built it reported a `struct_size` large enough to include that
 * field's bytes. The runtime treats appended-but-unknown-to-this-plug-in slots
 * as absent (ADR-020 rule 1). Optional-method wrappers below gate on this in
 * addition to the per-pointer NULL check, so a runtime built against a newer
 * header never reads a slot an older plug-in never allocated.
 *
 * Evaluates @p xdp once would require a statement-expr; the macro instead
 * tolerates re-evaluation — callers always pass a plain local pointer.
 *
 * The body is type-generic (it only needs `field` and `struct_size` members),
 * so the per-API `xrt_display_processor_<api>.h` headers reuse the same macro;
 * the `#ifndef` guard lets whichever header is included first define it.
 */
#ifndef XRT_DP_HAS_SLOT
#define XRT_DP_HAS_SLOT(xdp, field)                                                                                    \
	((xdp) != NULL && ((const char *)&(xdp)->field + sizeof((xdp)->field)) <=                                       \
	                      ((const char *)(xdp) + (xdp)->struct_size))
#endif

/*!
 * @copydoc xrt_display_processor::process_atlas
 *
 * Helper for calling through the function pointer.
 *
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_process_atlas(struct xrt_display_processor *xdp,
                                    VkCommandBuffer cmd_buffer,
                                    VkImage_XDP atlas_image,
                                    VkImageView atlas_view,
                                    uint32_t view_width,
                                    uint32_t view_height,
                                    uint32_t tile_columns,
                                    uint32_t tile_rows,
                                    VkFormat_XDP view_format,
                                    VkFramebuffer target_fb,
                                    VkImage_XDP target_image,
                                    uint32_t target_width,
                                    uint32_t target_height,
                                    VkFormat_XDP target_format,
                                    int32_t canvas_offset_x,
                                    int32_t canvas_offset_y,
                                    uint32_t canvas_width,
                                    uint32_t canvas_height)
{
	// Mandatory slot (offset XRT_DP_BASE_OFF): every plug-in's struct_size
	// covers it, so no XRT_DP_HAS_SLOT gate — see ADR-020.
	xdp->process_atlas(xdp, cmd_buffer, atlas_image, atlas_view,
	                   view_width, view_height,
	                   tile_columns, tile_rows,
	                   view_format, target_fb,
	                   target_image,
	                   target_width, target_height,
	                   target_format,
	                   canvas_offset_x, canvas_offset_y,
	                   canvas_width, canvas_height);
}

/*!
 * @copydoc xrt_display_processor::get_predicted_eye_positions
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_get_predicted_eye_positions(struct xrt_display_processor *xdp,
                                                  struct xrt_eye_positions *out_eye_pos)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_predicted_eye_positions) || xdp->get_predicted_eye_positions == NULL) {
		return false;
	}
	return xdp->get_predicted_eye_positions(xdp, out_eye_pos);
}

/*!
 * @copydoc xrt_display_processor::get_window_metrics
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_get_window_metrics(struct xrt_display_processor *xdp,
                                         struct xrt_window_metrics *out_metrics)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_window_metrics) || xdp->get_window_metrics == NULL) {
		return false;
	}
	return xdp->get_window_metrics(xdp, out_metrics);
}

/*!
 * @copydoc xrt_display_processor::request_display_mode
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_request_display_mode(struct xrt_display_processor *xdp, bool enable_3d)
{
	if (!XRT_DP_HAS_SLOT(xdp, request_display_mode) || xdp->request_display_mode == NULL) {
		return false;
	}
	return xdp->request_display_mode(xdp, enable_3d);
}

/*!
 * @copydoc xrt_display_processor::get_hardware_3d_state
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_get_hardware_3d_state(struct xrt_display_processor *xdp,
                                            bool *out_is_3d)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_hardware_3d_state) || xdp->get_hardware_3d_state == NULL) {
		return false;
	}
	return xdp->get_hardware_3d_state(xdp, out_is_3d);
}

/*!
 * @copydoc xrt_display_processor::get_render_pass
 * Returns VK_NULL_HANDLE if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline VkRenderPass
xrt_display_processor_get_render_pass(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_render_pass) || xdp->get_render_pass == NULL) {
		return (VkRenderPass)0;
	}
	return xdp->get_render_pass(xdp);
}

/*!
 * @copydoc xrt_display_processor::get_display_dimensions
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_get_display_dimensions(struct xrt_display_processor *xdp,
                                             float *out_width_m,
                                             float *out_height_m)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_display_dimensions) || xdp->get_display_dimensions == NULL) {
		return false;
	}
	return xdp->get_display_dimensions(xdp, out_width_m, out_height_m);
}

/*!
 * @copydoc xrt_display_processor::get_display_pixel_info
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_get_display_pixel_info(struct xrt_display_processor *xdp,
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
 * @copydoc xrt_display_processor::is_alpha_native
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_is_alpha_native(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, is_alpha_native) || xdp->is_alpha_native == NULL) {
		return false;
	}
	return xdp->is_alpha_native(xdp);
}

/*!
 * @copydoc xrt_display_processor::is_self_submitting
 * Returns false if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_is_self_submitting(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, is_self_submitting) || xdp->is_self_submitting == NULL) {
		return false;
	}
	return xdp->is_self_submitting(xdp);
}

/*!
 * @copydoc xrt_display_processor::on_pause
 * No-op if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_on_pause(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, on_pause) || xdp->on_pause == NULL) {
		return;
	}
	xdp->on_pause(xdp);
}

/*!
 * @copydoc xrt_display_processor::on_resume
 * No-op if not supported (function pointer is NULL).
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_on_resume(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, on_resume) || xdp->on_resume == NULL) {
		return;
	}
	xdp->on_resume(xdp);
}

/*!
 * @copydoc xrt_display_processor::get_handoff_color_capability
 * Returns @ref XRT_DP_COLOR_ENCODED if not supported (slot absent or NULL) —
 * the ADR-021 back-compat default.
 * @public @memberof xrt_display_processor
 */
static inline enum xrt_dp_color_capability
xrt_display_processor_get_handoff_color_capability(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_handoff_color_capability) || xdp->get_handoff_color_capability == NULL) {
		return XRT_DP_COLOR_ENCODED;
	}
	return xdp->get_handoff_color_capability(xdp);
}

/*!
 * @copydoc xrt_display_processor::set_atlas_encoding
 * No-op if not supported (slot absent or NULL) — the DP then assumes ENCODED.
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_set_atlas_encoding(struct xrt_display_processor *xdp, enum xrt_atlas_encoding atlas_encoding)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_atlas_encoding) || xdp->set_atlas_encoding == NULL) {
		return;
	}
	xdp->set_atlas_encoding(xdp, atlas_encoding);
}

/*!
 * @copydoc xrt_display_processor::set_target_color_view
 *
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL.
 *
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_set_target_color_view(struct xrt_display_processor *xdp, VkImageView color_view)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_target_color_view) || xdp->set_target_color_view == NULL) {
		return;
	}
	xdp->set_target_color_view(xdp, color_view);
}

/*!
 * @copydoc xrt_display_processor::set_background_2d
 *
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL —
 * the runtime then keeps part-1-only behavior (no 2D-under backdrop).
 *
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_set_background_2d(struct xrt_display_processor *xdp,
                                        VkImageView background_view,
                                        uint32_t width,
                                        uint32_t height)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_background_2d) || xdp->set_background_2d == NULL) {
		return;
	}
	xdp->set_background_2d(xdp, background_view, width, height);
}

/*!
 * @copydoc xrt_display_processor::set_eye_tracking_mode
 *
 * No-op when the DP doesn't expose the slot (older plug-in) or leaves it NULL —
 * the DP then doesn't react to the app's MANAGED/MANUAL selection.
 *
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_set_eye_tracking_mode(struct xrt_display_processor *xdp, uint32_t mode)
{
	if (!XRT_DP_HAS_SLOT(xdp, set_eye_tracking_mode) || xdp->set_eye_tracking_mode == NULL) {
		return;
	}
	xdp->set_eye_tracking_mode(xdp, mode);
}

/*!
 * @copydoc xrt_display_processor::get_local_zone_caps
 * Returns false (legacy DP — caps untouched) if not supported (slot absent or
 * NULL). The caller must zero @p out_caps and pre-set out_caps->struct_size.
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_get_local_zone_caps(struct xrt_display_processor *xdp,
                                          struct xrt_dp_local_zone_caps *out_caps)
{
	if (!XRT_DP_HAS_SLOT(xdp, get_local_zone_caps) || xdp->get_local_zone_caps == NULL) {
		return false;
	}
	return xdp->get_local_zone_caps(xdp, out_caps);
}

/*!
 * @copydoc xrt_display_processor::publish_local_zone_mask
 * Returns false if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_publish_local_zone_mask(struct xrt_display_processor *xdp,
                                              VkImageView mask_view,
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
	return xdp->publish_local_zone_mask(xdp, mask_view, mask_width, mask_height, screen_x, screen_y, screen_w,
	                                    screen_h, seq);
}

/*!
 * @copydoc xrt_display_processor::clear_local_zone_mask
 * Returns false if not supported (slot absent or NULL).
 * @public @memberof xrt_display_processor
 */
static inline bool
xrt_display_processor_clear_local_zone_mask(struct xrt_display_processor *xdp)
{
	if (!XRT_DP_HAS_SLOT(xdp, clear_local_zone_mask) || xdp->clear_local_zone_mask == NULL) {
		return false;
	}
	return xdp->clear_local_zone_mask(xdp);
}

/*!
 * Factory function type for creating a Vulkan display processor.
 *
 * Called by the compositor to create a display processor for a session.
 * The factory is set by the target builder at init time and stored in
 * xrt_system_compositor_info. The implementation creates and owns all
 * vendor-specific resources internally.
 *
 * @param vk_bundle      Opaque pointer to the compositor's struct vk_bundle.
 * @param vk_cmd_pool    Vulkan command pool (VkCommandPool as void*) for recording.
 * @param window_handle  Native window handle (HWND on Windows, etc.), may be NULL.
 * @param target_format  Target framebuffer format (VkFormat as int32_t).
 * @param[out] out_xdp   Created display processor on success.
 * @return XRT_SUCCESS on success.
 */
typedef xrt_result_t (*xrt_dp_factory_vk_fn_t)(void *vk_bundle,
                                               void *vk_cmd_pool,
                                               void *window_handle,
                                               int32_t target_format,
                                               struct xrt_display_processor **out_xdp);

/*!
 * Destroy an xrt_display_processor — helper function.
 *
 * @param[in,out] xdp_ptr  A pointer to your display processor pointer.
 *
 * Will destroy the processor if *xdp_ptr is not NULL.
 * Will then set *xdp_ptr to NULL.
 *
 * @public @memberof xrt_display_processor
 */
static inline void
xrt_display_processor_destroy(struct xrt_display_processor **xdp_ptr)
{
	struct xrt_display_processor *xdp = *xdp_ptr;
	if (xdp == NULL) {
		return;
	}

	// Mandatory slot: covered by every plug-in's struct_size, so un-gated.
	xdp->destroy(xdp);
	*xdp_ptr = NULL;
}


#ifdef __cplusplus
}
#endif
