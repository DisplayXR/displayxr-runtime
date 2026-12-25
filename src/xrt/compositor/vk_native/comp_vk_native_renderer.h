// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan renderer for layer compositing.
 * @author David Fattal
 * @ingroup comp_vk_native
 */

#pragma once

#include "xrt/xrt_defines.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_results.h"

#include <stdint.h>
#include <stdbool.h>

// Forward declarations
struct comp_vk_native_renderer;
struct comp_vk_native_compositor;
struct comp_layer_accum;
struct comp_vk_deposit;
struct xrt_swapchain;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Per-frame effective CONTENT layout (#542): the atlas tile grid the renderer
 * paints and the DP receives, derived from the app's SUBMISSION — decoupled
 * from the hardware weave-state (which only drives the DP's mode_3d via
 * request_display_mode). Matched submissions reproduce the mode layout
 * exactly; a hardware/content divergence gets a views×1 strip instead of
 * being clamped away. Mirrors comp_d3d11_eff_layout / comp_d3d12_eff_layout.
 * Computed once per frame by the compositor (which owns the legacy flag).
 */
struct comp_vk_native_eff_layout
{
	uint32_t views;  //!< effective view count (post legacy clamp)
	uint32_t cols;   //!< atlas tile columns
	uint32_t rows;   //!< atlas tile rows
	uint32_t tile_w; //!< per-tile width in pixels
	uint32_t tile_h; //!< per-tile height in pixels

	/*!
	 * Multi-screen M3: per-segment views. 0 = one view set fills every tile
	 * (the only case before M3). Otherwise the projection layer carries one
	 * view set per window segment and each tile is a MOSAIC: local view j of
	 * segment k is placed at that segment's rect inside tile j, so cropping
	 * a segment's rect out of every tile (comp_vk_native_segments) yields
	 * exactly that segment's own views. Quads, equirects and zones are not
	 * routed.
	 */
	uint32_t route_count;
	struct
	{
		uint32_t first_view; //!< first layer view of the segment
		uint32_t view_count; //!< its views (== @ref views)
		int32_t x, y;        //!< the segment's rect inside a tile, tile px
		uint32_t w, h;
	} route[XRT_MAX_SEGMENTS];
};

/*!
 * Create a Vulkan renderer for layer compositing.
 *
 * @param c The Vulkan native compositor.
 * @param view_width Width of one view.
 * @param view_height Height of one view.
 * @param atlas_width Width of the atlas texture (worst-case across modes).
 * @param atlas_height Height of the atlas texture (worst-case across modes).
 * @param app_timeline_semaphores The app's VkDevice has VK_KHR_timeline_semaphore
 *        enabled. Only consulted by the VK-0 deposit (#1178), which cannot exist
 *        without it — see comp_vk_native_deposit.h.
 * @param deposit_required The #918 output-device split (VK-1) has already taken
 *        the HWND and cannot function without the deposit, so create it whether
 *        or not `DXR_VK_DEPOSIT` asked for one. That env var stays the gate for
 *        the standalone VK-0 probe; the split turning the deposit on is not an
 *        opt-in but a structural dependency.
 * @param out_renderer Pointer to receive the created renderer.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_renderer_create(struct comp_vk_native_compositor *c,
                                uint32_t view_width,
                                uint32_t view_height,
                                uint32_t atlas_width,
                                uint32_t atlas_height,
                                bool app_timeline_semaphores,
                                bool app_keyed_mutex,
                                bool deposit_required,
                                struct comp_vk_native_renderer **out_renderer);

/*!
 * Destroy the Vulkan renderer.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_destroy(struct comp_vk_native_renderer **renderer_ptr);

/*!
 * Render all accumulated layers to the tiled atlas texture.
 *
 * @param renderer The renderer.
 * @param layers The accumulated layers.
 * @param left_eye Left eye position (NULL for default).
 * @param right_eye Right eye position (NULL for default).
 * @param target_width Width of the render target (window).
 * @param target_height Height of the render target (window).
 * @param layout The frame's effective content layout (#542), computed by
 *        the compositor.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_renderer_draw(struct comp_vk_native_renderer *renderer,
                              struct comp_layer_accum *layers,
                              struct xrt_vec3 *left_eye,
                              struct xrt_vec3 *right_eye,
                              uint32_t target_width,
                              uint32_t target_height,
                              const struct comp_vk_native_eff_layout *layout);

/*!
 * Deferred compose wait — the D3D11 hub DIRECT route only.
 *
 * By default every compose submit (comp_vk_native_renderer_draw) is waited on
 * the host before draw returns (#837/#1917). On an in-order app queue that wait
 * also covers the app's own GPU work for the frame. When the compositor sets
 * @p defer for a frame, the submit is NOT waited: the hub orders its read on
 * the GPU (the deposit timeline), and the host-side guarantees the wait gave
 * are kept by other means:
 *  - the NEXT draw (and every renderer mutator) retires the previous deferred
 *    frame first — its compose fence AND the frame's tail fence (see
 *    comp_vk_native_renderer_fence_frame), so command buffer, descriptor pool,
 *    private compose target, sRGB scratch and every per-frame framebuffer are
 *    idle before they are reset or rewritten (depth-1, as before, one frame
 *    later);
 *  - xrWaitSwapchainImage / swapchain destroy wait the compose that reads that
 *    image (comp_vk_native_renderer_wait_image_read).
 * Set per frame, before comp_vk_native_renderer_draw. Default false.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_set_defer_wait(struct comp_vk_native_renderer *renderer, bool defer);

/*!
 * Fence everything submitted on the app queue so far for a deferred frame —
 * an empty submit carrying the renderer's tail fence, issued after the frame's
 * last Vulkan pass (window-space, PQ, planes). No-op when this frame's compose
 * was host-waited. Commit thread.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_fence_frame(struct comp_vk_native_renderer *renderer);

/*!
 * Host-wait the outstanding deferred frame, if any (compose + tail fences).
 * Commit thread, or under the compositor's lock; unbounded, like the per-frame
 * wait it replaces. Call before anything that assumes the previous frame's
 * Vulkan work retired (e.g. leaving the hub).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_finish_deferred(struct comp_vk_native_renderer *renderer);

/*!
 * App thread (xrWaitSwapchainImage; @p index UINT32_MAX = swapchain destroy):
 * wait, bounded, for the deferred compose that reads image @p index of @p xsc.
 * Returns at once when that compose retired or was never deferred.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_wait_image_read(struct comp_vk_native_renderer *renderer,
                                        struct xrt_swapchain *xsc,
                                        uint32_t index);

/*!
 * Get the atlas VkImageView (tile_columns * view_width x tile_rows * height).
 *
 * @param renderer The renderer.
 * @return VkImageView as uint64_t.
 *
 * @ingroup comp_vk_native
 */
uint64_t
comp_vk_native_renderer_get_atlas_view(struct comp_vk_native_renderer *renderer);

/*!
 * Get the atlas VkImage.
 *
 * @param renderer The renderer.
 * @return VkImage as uint64_t.
 *
 * @ingroup comp_vk_native
 */
uint64_t
comp_vk_native_renderer_get_atlas_image(struct comp_vk_native_renderer *renderer);

/*!
 * Get atlas texture dimensions (per-view).
 *
 * @param renderer The renderer.
 * @param out_view_width Width of one view.
 * @param out_view_height Height of views.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_get_view_dimensions(struct comp_vk_native_renderer *renderer,
                                             uint32_t *out_view_width,
                                             uint32_t *out_view_height);

/*!
 * Get the atlas texture dimensions (actual allocated size, may be larger
 * than content dimensions if atlas is worst-case sized).
 *
 * @param renderer The renderer.
 * @param out_width Atlas texture width.
 * @param out_height Atlas texture height.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_get_atlas_dimensions(struct comp_vk_native_renderer *renderer,
                                              uint32_t *out_width,
                                              uint32_t *out_height);

/*!
 * Get the atlas texture format.
 *
 * @param renderer The renderer.
 * @return VkFormat as int32_t.
 *
 * @ingroup comp_vk_native
 */
int32_t
comp_vk_native_renderer_get_format(struct comp_vk_native_renderer *renderer);

/*!
 * True once the renderer's compose submits have failed often enough in a row
 * that the Vulkan device is treated as lost (comp_vk_native_lost_latch.h).
 * Never goes back to false. Safe to read from any thread.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_renderer_is_device_lost(struct comp_vk_native_renderer *renderer);

/*!
 * The private linear-blend compose target (#1610), for a pass that must blend
 * in linear light after the projection pass has published the atlas (#1795:
 * window-space layers).
 *
 * The image is B8G8R8A8_UNORM + MUTABLE_FORMAT, sized to the allocated atlas,
 * usable as TRANSFER_SRC, TRANSFER_DST and COLOR_ATTACHMENT; @p out_view is
 * its `_SRGB` view, so a render pass on it blends in linear and encodes on
 * write, and a raw vkCmdCopyImage moves the encoded bytes to and from the
 * atlas. Its layout on return is unspecified: the caller transitions from
 * UNDEFINED and overwrites it.
 *
 * Returns false â€” keep the encoded-space path â€” under the legacy colour
 * hatch (the view would be UNORM) or when the target cannot be created.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_renderer_get_linear_compose_target(struct comp_vk_native_renderer *renderer,
                                                  uint64_t *out_image,
                                                  uint64_t *out_view,
                                                  uint32_t *out_width,
                                                  uint32_t *out_height);

/*!
 * #2340 — record, into @p cmd, an in-place re-encode of the composed atlas from
 * sRGB to SMPTE ST 2084 PQ (1.0 linear = 203 cd/m^2, primaries passed through),
 * for a display processor that accepted @ref XRT_ATLAS_ENCODING_PQ. The Vulkan
 * twin of the D3D11 compositor's comp_d3d11_renderer_encode_atlas_pq().
 *
 * Requires the A2B10G10R10 atlas (DXR_ATLAS_FORMAT=rgb10a2): any other format,
 * or a pass that cannot be built, records nothing and returns false. The atlas
 * is expected in SHADER_READ_ONLY_OPTIMAL and is left there.
 *
 * @param renderer The renderer.
 * @param cmd      VkCommandBuffer in the recording state.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_renderer_encode_atlas_pq(struct comp_vk_native_renderer *renderer, void *cmd);

/*!
 * Resize the renderer's atlas texture.
 *
 * @param renderer The renderer.
 * @param new_view_width New width per view.
 * @param new_view_height New height per view.
 * @param new_atlas_width New atlas width.
 * @param new_atlas_height New atlas height.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_renderer_resize(struct comp_vk_native_renderer *renderer,
                                uint32_t new_view_width,
                                uint32_t new_view_height,
                                uint32_t new_atlas_width,
                                uint32_t new_atlas_height);

/*!
 * Blit the atlas texture to a target image with stretching.
 * Used for mono/2D fallback.
 *
 * @param renderer The renderer.
 * @param cmd Command buffer to record into.
 * @param dst_image Destination VkImage.
 * @param dst_width Destination width.
 * @param dst_height Destination height.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_blit_to_target(struct comp_vk_native_renderer *renderer,
                                        void *cmd,
                                        uint64_t dst_image,
                                        uint32_t dst_width,
                                        uint32_t dst_height);

/*!
 * VK-0 (#1178): the deposit this renderer's atlas lives in, or NULL.
 *
 * Non-NULL only under `DXR_VK_DEPOSIT=1` on a device that can carry it. This is
 * the handle VK-1 takes the D3D11 texture + fence off — see
 * @ref comp_vk_deposit_get_handoff.
 *
 * @ingroup comp_vk_native
 */
struct comp_vk_deposit *
comp_vk_native_renderer_get_deposit(struct comp_vk_native_renderer *renderer);

/*!
 * Blit the atlas texture to a shared (non-swapchain) image.
 * Same as blit_to_target but transitions to GENERAL instead of PRESENT_SRC_KHR.
 *
 * @param renderer The renderer.
 * @param cmd Command buffer to record into.
 * @param dst_image Destination VkImage.
 * @param dst_width Destination width.
 * @param dst_height Destination height.
 *
 * @ingroup comp_vk_native
 */
/*!
 * ADR-060 (#2721): blit ONE view tile of the renderer's atlas (@p src_x,
 * @p src_y, @p src_w x @p src_h, atlas pixels) linearly scaled into the
 * top-left @p dst_w x @p dst_h of @p dst_image_u64 — the flat fill of a
 * texture target that left the 3D screen. Same layouts as
 * @ref comp_vk_native_renderer_blit_to_shared (the destination is left in
 * GENERAL).
 */
void
comp_vk_native_renderer_blit_view_to_shared(struct comp_vk_native_renderer *r,
                                            void *cmd_ptr,
                                            uint64_t dst_image_u64,
                                            int32_t src_x,
                                            int32_t src_y,
                                            uint32_t src_w,
                                            uint32_t src_h,
                                            uint32_t dst_w,
                                            uint32_t dst_h);

void
comp_vk_native_renderer_blit_to_shared(struct comp_vk_native_renderer *renderer,
                                        void *cmd,
                                        uint64_t dst_image,
                                        uint32_t dst_width,
                                        uint32_t dst_height);

/*!
 * Get the tile layout of the atlas texture.
 *
 * @param renderer The renderer.
 * @param out_tile_columns Number of tile columns.
 * @param out_tile_rows Number of tile rows.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_get_tile_layout(struct comp_vk_native_renderer *renderer,
                                         uint32_t *out_tile_columns,
                                         uint32_t *out_tile_rows);

/*!
 * Set the tile layout of the atlas texture.
 *
 * @param renderer The renderer.
 * @param tile_columns Number of tile columns.
 * @param tile_rows Number of tile rows.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_set_tile_layout(struct comp_vk_native_renderer *renderer,
                                         uint32_t tile_columns,
                                         uint32_t tile_rows);

/*!
 * Get the command pool for recording commands.
 *
 * @param renderer The renderer.
 * @return VkCommandPool as uint64_t.
 *
 * @ingroup comp_vk_native
 */
uint64_t
comp_vk_native_renderer_get_cmd_pool(struct comp_vk_native_renderer *renderer);

/*!
 * Set whether the atlas should be cleared transparent (alpha=0) instead of
 * opaque black. Used for the transparent-background present path (issue #392).
 *
 * @param renderer The renderer.
 * @param transparent_background True to clear the atlas to alpha=0.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_set_transparent(struct comp_vk_native_renderer *renderer,
                                         bool transparent_background);

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): one frame's runtime-drawn
 * cursor, resolved by the compositor - where the sprite's corners land in
 * each view's tile and which image to sample. Zero-initialised = no cursor.
 */
struct u_cursor_draw_request;

struct comp_vk_native_cursor_draw
{
	//! Draw at the next comp_vk_native_renderer_draw only.
	bool active;
	//! Views mapped below; view i is drawn into atlas tile i.
	uint32_t view_count;
	/*!
	 * Per view, the sprite's corners in TILE-NORMALISED coordinates (origin
	 * top-left, y down), in texture order (0,0), (0,1), (1,0), (1,1) - the
	 * u_cursor_draw_corners() output.
	 */
	float corners[XRT_MAX_VIEWS][4][2];
	/*!
	 * The draw's clip in each tile, tile-normalised (x, y, w, h; origin
	 * top-left): the whole tile, or a zone's sub-rect in a zones frame (#1949)
	 * so the cursor never spills out of its zone.
	 */
	float clip[4];
	//! The app's sprite swapchain (sampled at @ref image_index, array layer
	//! 0) or NULL for the renderer's default-look image.
	struct xrt_swapchain *xsc;
	uint32_t image_index;
	//! The source holds premultiplied alpha (the default look) rather than
	//! straight (the app's sprite, per the spec).
	bool premultiplied;
	/*!
	 * ADR-046 Amendment 2 B.7 crosstalk softening, resolved once per frame
	 * (u_cursor_draw_soften_sized): blur radius in panel px and opacity.
	 * (0, 1) = on the glass, drawn by the crisp pipeline, bit-identical.
	 */
	float blur_px;
	float alpha;
	//! The panel px that 0..1 of a tile spans (the canvas, or the window for
	//! a zone request) - what the blur pad is converted against.
	float tile_px_w, tile_px_h;
	//! #1952: the state tracker's request, for the renderer to report what
	//! it did (u_cursor_draw_report_drew / _refused). Only its report
	//! fields are used here.
	const struct u_cursor_draw_request *req;
	//! #1952: run every check, draw nothing (the request is report-only).
	bool report_only;
};

/*!
 * Hand the renderer the cursor to draw at its NEXT draw (consumed there).
 *
 * The draw forces the compose render pass for that frame (the blit fast path
 * cannot blend) and draws one alpha-blended quad per view tile AFTER every
 * layer the pass composes (projection, quad, cylinder, equirect2) and before the atlas
 * is published - blending in linear light through the pass's private `_SRGB`
 * target, sampling the sprite as its declared format, so the atlas stays
 * ENCODED and is never double-encoded. Nothing is built unless this is called.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_renderer_set_cursor(struct comp_vk_native_renderer *renderer,
                                   const struct comp_vk_native_cursor_draw *cursor);

/*!
 * Upload the default look's pixels (premultiplied, sRGB-ENCODED RGBA8, top
 * row first): staged now, copied into the renderer's own sprite image by the
 * next draw. Call only when the look's image changed.
 *
 * @return false if the image or its staging could not be created.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_renderer_set_cursor_default_image(struct comp_vk_native_renderer *renderer,
                                                 const uint8_t *rgba,
                                                 uint32_t width,
                                                 uint32_t height);

#ifdef __cplusplus
}
#endif
