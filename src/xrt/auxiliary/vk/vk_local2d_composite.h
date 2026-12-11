// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Masked 2D-over-3D composite (Vulkan) — #439 Phase 3.
 *
 * Vulkan analog of the D3D11 masked composite (`masked_composite_ps` /
 * `local2d_flatten_ps` in `comp_d3d11_renderer.cpp`). Runs POST-weave: the
 * display processor has already woven the 3D atlas into the target; this pass
 * overlays the frame's 2D content where the zone mask says "2D" by lerping
 * `final = M*weave + (1-M)*twod` per pixel (M=1 keep weave, M=0 show 2D).
 *
 * Three pipelines:
 *   - masked composite (blend OFF / opaque, LOAD_OP_LOAD so the rect-discard
 *     path keeps the loaded weave): lerps weave/twod through the mask, or on the
 *     Phase-0 rect path discards inside the canvas and writes 2D outside.
 *   - flatten premultiplied-over (One / OneMinusSrcAlpha): draws one Local2D
 *     layer into the runtime-owned `twod` scratch.
 *   - flatten straight-alpha-over (SrcAlpha / OneMinusSrcAlpha): same, for
 *     XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT.
 *
 * Plus a render pass for rasterizing the R8 zone mask (whole-clear + per-rect
 * vkCmdClearAttachments — the VK analog of D3D11's ClearView-with-rects).
 *
 * The caller owns all images, image views, framebuffers, and layout
 * transitions (this mirrors `vk_hud_blend_draw_no_layout`). Descriptor sets are
 * allocated from an internal pool that the caller resets once per frame via
 * vk_local2d_composite_begin_frame() — valid because the vk_native compositor
 * drains the GPU (vkQueueWaitIdle) at the end of every frame. A caller with
 * frames in flight rotates per-frame pools with
 * vk_local2d_composite_begin_frame_slot() instead.
 *
 * @author David Fattal
 * @ingroup aux_vk
 */

#pragma once

#include "vk/vk_helpers.h"

#ifdef __cplusplus
extern "C" {
#endif

//! Per-frame descriptor sets: 1 composite (3 samplers) + N flatten (1 each).
//! Bounded by XRT_MAX_LAYERS Local2D layers + a little headroom; the pool is
//! reset each frame so this is a per-frame, not lifetime, ceiling.
#define VK_LOCAL2D_MAX_SETS 65 // +1: the weave snapshot draw (DXR_VK_ZONES_COPY_TO_DRAW)
//! Descriptor pools a caller can rotate through with vk_local2d_composite_begin_frame_slot.
#define VK_LOCAL2D_FRAME_POOLS 3

/*!
 * Vulkan resources for the masked 2D-over-3D composite.
 * @ingroup aux_vk
 */
struct vk_local2d_composite
{
	VkSampler sampler_linear; //!< Flatten: sub-rect sampling.
	VkSampler sampler_point;  //!< Composite: 1:1 region sampling (byte-exact).

	VkShaderModule vert_mod;           //!< Fullscreen triangle.
	VkShaderModule composite_frag_mod; //!< masked_composite.frag.
	VkShaderModule flatten_frag_mod;   //!< local2d_flatten.frag.

	VkFormat target_fmt;  //!< Display/target image format (composite RT).
	VkFormat scratch_fmt; //!< twod scratch format (flatten RT, composite sample).
	VkFormat mask_fmt;    //!< R8 zone-mask format.

	VkRenderPass composite_rp; //!< target_fmt, LOAD_OP_LOAD.
	VkRenderPass flatten_rp;   //!< scratch_fmt, LOAD_OP_LOAD.
	VkRenderPass mask_rp;      //!< mask_fmt, LOAD_OP_CLEAR (whole-clear base).

	VkDescriptorSetLayout composite_dsl; //!< bindings 0=twod,1=mask,2=weave.
	VkPipelineLayout composite_layout;
	VkPipeline composite_pipe; //!< blend OFF, writes RGBA.

	VkDescriptorSetLayout flatten_dsl; //!< binding 0=src.
	VkPipelineLayout flatten_layout;
	VkPipeline flatten_premul_pipe;   //!< One / OneMinusSrcAlpha.
	VkPipeline flatten_unpremul_pipe; //!< SrcAlpha / OneMinusSrcAlpha.

	//! #1795 / ADR-044 §7 — OPTIONAL linear-light flatten (see
	//! vk_local2d_composite_init_srgb_flatten). VK_NULL_HANDLE until a caller
	//! opts in; the scratch_fmt flatten above is untouched either way.
	VkFormat flatten_srgb_fmt;
	VkRenderPass flatten_srgb_rp;          //!< flatten_srgb_fmt, LOAD_OP_LOAD.
	VkPipeline flatten_srgb_premul_pipe;   //!< One / OneMinusSrcAlpha.
	VkPipeline flatten_srgb_unpremul_pipe; //!< SrcAlpha / OneMinusSrcAlpha.

	//! OPTIONAL clamped copy (see vk_local2d_composite_init_clamped_copy).
	//! VK_NULL_HANDLE until a caller opts in. Blend OFF, flatten_rp-compatible.
	VkShaderModule clamped_copy_frag_mod;
	VkPipelineLayout clamped_copy_layout;
	VkPipeline clamped_copy_pipe;

	/*!
	 * OPTIONAL weave snapshot as a DRAW (see vk_local2d_composite_init_snapshot):
	 * a blend-off, point-sampled 1:1 copy of the weave target into the
	 * runtime's weave scratch, replacing a per-frame vkCmdCopyImage.
	 * VK_NULL_HANDLE until a caller opts in.
	 */
	VkFormat snapshot_fmt;
	VkRenderPass snapshot_rp; //!< snapshot_fmt, LOAD_OP_DONT_CARE.
	VkPipeline snapshot_pipe; //!< flatten shader, blend OFF.

	VkDescriptorPool desc_pool; //!< The current frame's pool; reset by begin_frame / begin_frame_slot.
	/*!
	 * One pool per frame slot. [0] is created by init and is what begin_frame
	 * resets; the others are created on first use by begin_frame_slot, for a
	 * caller that records the next frame while an earlier one is still on the
	 * GPU (a pool must not be reset while a pending command buffer uses its sets).
	 */
	VkDescriptorPool frame_pools[VK_LOCAL2D_FRAME_POOLS];

	bool initialized;
};

/*!
 * Create the composite pipelines + render passes.
 *
 * @param lc          Output struct (zero-initialized by caller).
 * @param vk          Vulkan bundle.
 * @param target_fmt  Display/target image format the composite writes.
 * @param scratch_fmt Format of the runtime-owned `twod` flatten scratch.
 * @return true on success.
 * @ingroup aux_vk
 */
bool
vk_local2d_composite_init(struct vk_local2d_composite *lc,
                          struct vk_bundle *vk,
                          VkFormat target_fmt,
                          VkFormat scratch_fmt);

/*!
 * #1795 / ADR-044 §7 — opt in to a second flatten render pass + pipeline pair
 * whose attachment format is the `_SRGB` sibling @p srgb_fmt of the scratch.
 *
 * Drawn through vk_local2d_composite_flatten_draw_srgb into an `_SRGB` view of
 * a MUTABLE scratch, the blend runs in linear light and the attachment encodes
 * once on write — the encode is a property of the render target, never shader
 * arithmetic. The scratch's UNORM view still reads ENCODED bytes, so every
 * downstream reader is unchanged. Callers that never call this keep exactly
 * the scratch_fmt flatten they had. Call after vk_local2d_composite_init.
 *
 * @return true when the `_SRGB` flatten is usable.
 * @ingroup aux_vk
 */
bool
vk_local2d_composite_init_srgb_flatten(struct vk_local2d_composite *lc, struct vk_bundle *vk, VkFormat srgb_fmt);

/*!
 * One draw of vk_local2d_composite_clamped_copy: the source sub-rect
 * [src_x, src_x + src_w) x [src_y, src_y + src_h) in TEXELS of a
 * @p src_w_px x @p src_h_px source, written (stretched as needed) into the
 * destination pixel rect. The sample point is clamped to the sub-rect's
 * outermost texel centres, so LINEAR filtering never reads a texel outside it.
 * @ingroup aux_vk
 */
struct vk_local2d_clamped_copy
{
	int32_t dst_x, dst_y;
	uint32_t dst_w, dst_h;
	int32_t src_x, src_y;
	uint32_t src_w, src_h;
};

/*!
 * Opt in to the clamped-copy pipeline (blend OFF, the flatten render pass's
 * scratch_fmt). Call after vk_local2d_composite_init. Callers that never call
 * this pay nothing.
 * @return true when vk_local2d_composite_clamped_copy is usable.
 * @ingroup aux_vk
 */
bool
vk_local2d_composite_init_clamped_copy(struct vk_local2d_composite *lc, struct vk_bundle *vk);

/*!
 * ONE render pass over @p fb (a scratch_fmt framebuffer, attachment in
 * COLOR_ATTACHMENT_OPTIMAL on entry and exit), its render area the bounding box
 * of every clear + copy rect (a tiler loads/stores only that), which first
 * clears @p clears to transparent black (vkCmdClearAttachments) and then draws
 * each copy of @p src_view (SHADER_READ_ONLY_OPTIMAL) in order — a later copy
 * overwrites an overlapping earlier one. Clears must not overlap copies (no
 * clear/draw ordering is relied on). Uses one descriptor set from the per-frame
 * pool (caller resets it with vk_local2d_composite_begin_frame).
 * @return false if nothing could be recorded (caller falls back).
 * @ingroup aux_vk
 */
bool
vk_local2d_composite_clamped_copy(struct vk_local2d_composite *lc,
                                  struct vk_bundle *vk,
                                  VkCommandBuffer cmd,
                                  VkFramebuffer fb,
                                  uint32_t fb_w,
                                  uint32_t fb_h,
                                  VkImageView src_view,
                                  uint32_t src_w_px,
                                  uint32_t src_h_px,
                                  const VkRect2D *clears,
                                  uint32_t clear_count,
                                  const struct vk_local2d_clamped_copy *copies,
                                  uint32_t copy_count);

/*!
 * Opt in to the weave snapshot DRAW: a render pass over @p fmt (the weave
 * scratch's format; LOAD_OP_DONT_CARE — only the drawn rects are ever read)
 * and a blend-OFF pipeline running the flatten shader. Use with
 * vk_local2d_composite_snapshot_draw in place of a vkCmdCopyImage of the weave
 * target. Callers that never call this are unchanged. Call after
 * vk_local2d_composite_init.
 * @return true when the snapshot draw is usable.
 * @ingroup aux_vk
 */
bool
vk_local2d_composite_init_snapshot(struct vk_local2d_composite *lc, struct vk_bundle *vk, VkFormat fmt);

/*!
 * Snapshot @p src_view (the weave target, @p src_w x @p src_h, in
 * SHADER_READ_ONLY_OPTIMAL) into the scratch behind @p scratch_fb (built over
 * `snapshot_rp`, region-sized, in COLOR_ATTACHMENT_OPTIMAL; left there) at 1:1
 * in region space — scratch pixel (x,y) = source texel (x,y), point-sampled,
 * blending off, so the bytes match a same-format vkCmdCopyImage. Only the
 * pixels inside @p rects are written; @p rects == NULL means the whole
 * region. One render pass, one draw per rect.
 *
 * The draw samples the source as its own format and writes the scratch as its
 * own, so a target and scratch of different channel order (RGBA target, BGRA
 * scratch) keep their channels — where a raw copy would swap R and B.
 * @ingroup aux_vk
 */
void
vk_local2d_composite_snapshot_draw(struct vk_local2d_composite *lc,
                                   struct vk_bundle *vk,
                                   VkCommandBuffer cmd,
                                   VkFramebuffer scratch_fb,
                                   uint32_t region_w,
                                   uint32_t region_h,
                                   VkImageView src_view,
                                   uint32_t src_w,
                                   uint32_t src_h,
                                   const VkRect2D *rects,
                                   uint32_t rect_count);

/*!
 * Reset the per-frame descriptor pool. Call once before the frame's flatten /
 * composite draws (the vk_native compositor drains the GPU each frame, so any
 * sets from the previous frame are no longer referenced).
 * @ingroup aux_vk
 */
void
vk_local2d_composite_begin_frame(struct vk_local2d_composite *lc, struct vk_bundle *vk);

/*!
 * begin_frame for a caller that keeps several frames in flight: select frame
 * slot @p slot's descriptor pool (created on first use) and reset it. The
 * caller must know that slot's previous frame has completed on the GPU — a
 * slot is typically tied to a command buffer + fence the caller waits before
 * reusing. Slot 0 is the pool vk_local2d_composite_begin_frame resets.
 *
 * @return false if @p slot is out of range or its pool could not be created
 *         (nothing was reset; draw calls then use the previous slot's pool).
 * @ingroup aux_vk
 */
bool
vk_local2d_composite_begin_frame_slot(struct vk_local2d_composite *lc, struct vk_bundle *vk, uint32_t slot);

/*!
 * Rasterize an R8 zone mask: LOAD_OP_CLEAR fills the whole attachment with
 * @p base_value, then per-rect vkCmdClearAttachments writes @p rect_value
 * inside each (clamped) rect. The VK analog of D3D11 ClearView-with-rects.
 *
 * The mask image must be in COLOR_ATTACHMENT_OPTIMAL on entry; left in
 * COLOR_ATTACHMENT_OPTIMAL on exit. @p mask_fb's attachment must be a view of
 * the mask image with the mask format.
 *
 * @ingroup aux_vk
 */
void
vk_local2d_composite_raster_mask(struct vk_local2d_composite *lc,
                                 struct vk_bundle *vk,
                                 VkCommandBuffer cmd,
                                 VkFramebuffer mask_fb,
                                 uint32_t w,
                                 uint32_t h,
                                 float base_value,
                                 const struct xrt_rect *rects,
                                 uint32_t rect_count,
                                 float rect_value);

/*!
 * Rasterize an R8 wish mask with an INWARD stepped ring feather
 * (XR_DXR_display_zones, ADR-027): LOAD_OP_CLEAR to 0, then for each feather
 * step (ascending value to 1.0 at the core) clear the INSET rect of EVERY
 * zone — M ramps 0->1 over the first steps*px pixels inside each zone edge.
 * Max-semantics without a shader; overlapping feathers can never dim a zone
 * core, and small zones clamp the inset so the center still reaches 1.
 * Feathering inward keeps the visual lerp fading zone content toward
 * TRANSPARENT at the edge (never toward the weave of empty atlas, which DPs
 * may report opaque black). Layout contract identical to
 * vk_local2d_composite_raster_mask.
 *
 * @ingroup aux_vk
 */
void
vk_local2d_composite_raster_mask_rings(struct vk_local2d_composite *lc,
                                       struct vk_bundle *vk,
                                       VkCommandBuffer cmd,
                                       VkFramebuffer mask_fb,
                                       uint32_t w,
                                       uint32_t h,
                                       const struct xrt_rect *rects,
                                       uint32_t rect_count,
                                       uint32_t feather_steps,
                                       uint32_t feather_step_px);

/*!
 * Rasterize the zones COMPOSITE mask with PER-ZONE opt-in feather
 * (XrDisplayZoneFeatherDXR, runtime#800): LOAD_OP_CLEAR to 0, then each zone
 * draws hard (one full-rect clear at 1.0, @p feather_px[i] <= 0 — the default)
 * or with its own inward 0->1 ramp over feather_px[i] window pixels (the rings
 * idiom, per zone so radii can differ). @p feather_px may be NULL = all hard.
 * Layout contract identical to vk_local2d_composite_raster_mask.
 *
 * @ingroup aux_vk
 */
void
vk_local2d_composite_raster_mask_zones(struct vk_local2d_composite *lc,
                                       struct vk_bundle *vk,
                                       VkCommandBuffer cmd,
                                       VkFramebuffer mask_fb,
                                       uint32_t w,
                                       uint32_t h,
                                       const struct xrt_rect *rects,
                                       const float *feather_px,
                                       uint32_t rect_count);

/*!
 * Flatten one Local2D layer into the `twod` scratch (caller clears the scratch
 * transparent once before the first layer, and manages its layout).
 *
 * Target (scratch) must be in COLOR_ATTACHMENT_OPTIMAL; @p scratch_fb's
 * attachment must use the scratch format. @p src_view must be in
 * SHADER_READ_ONLY_OPTIMAL.
 *
 * @param dst_x,dst_y,dst_w,dst_h  Clipped dest rect in scratch px (viewport).
 * @param src_x,src_y,src_w,src_h  Source rect (normalized); src_h < 0 = flip_y.
 * @param unpremultiplied          true → straight-alpha over; false → premul.
 * @ingroup aux_vk
 */
void
vk_local2d_composite_flatten_draw(struct vk_local2d_composite *lc,
                                  struct vk_bundle *vk,
                                  VkCommandBuffer cmd,
                                  VkFramebuffer scratch_fb,
                                  uint32_t fb_w,
                                  uint32_t fb_h,
                                  VkImageView src_view,
                                  int32_t dst_x,
                                  int32_t dst_y,
                                  uint32_t dst_w,
                                  uint32_t dst_h,
                                  float src_x,
                                  float src_y,
                                  float src_w,
                                  float src_h,
                                  bool unpremultiplied);

/*!
 * #1795 — vk_local2d_composite_flatten_draw into an `_SRGB` attachment: same
 * contract, but @p scratch_fb must be built over `flatten_srgb_rp` with an
 * `_SRGB` view, and @p src_view should be the layer's FORMAT-HONEST view (an
 * `_SRGB` source decodes on sample, a UNORM source is read as the linear values
 * it holds). No-op unless vk_local2d_composite_init_srgb_flatten succeeded.
 * @ingroup aux_vk
 */
void
vk_local2d_composite_flatten_draw_srgb(struct vk_local2d_composite *lc,
                                       struct vk_bundle *vk,
                                       VkCommandBuffer cmd,
                                       VkFramebuffer scratch_fb,
                                       uint32_t fb_w,
                                       uint32_t fb_h,
                                       VkImageView src_view,
                                       int32_t dst_x,
                                       int32_t dst_y,
                                       uint32_t dst_w,
                                       uint32_t dst_h,
                                       float src_x,
                                       float src_y,
                                       float src_w,
                                       float src_h,
                                       bool unpremultiplied);

/*!
 * Masked composite into the target. Samples @p twod_view / @p mask_view /
 * @p weave_view at 1:1 over the region and lerps M*weave + (1-M)*twod, or — when
 * @p mask_view is VK_NULL_HANDLE — runs the Phase-0 rect path (discard inside
 * the canvas, write twod outside).
 *
 * Target must be in COLOR_ATTACHMENT_OPTIMAL; @p target_fb's attachment must use
 * the target format. All sampled views must be in SHADER_READ_ONLY_OPTIMAL.
 *
 * @param region_w,region_h  Window region (uv [0,1] spans this).
 * @param cx,cy,cw,ch        Canvas rect (only used by the rect path).
 * @param composite_mode     VK_LOCAL2D_COMPOSITE_MODE_*: LERP = the hard M-lerp
 *                           (explicit authored mask — designer cutout/portal);
 *                           ALPHA_OVER = #491 premul over (implicit legacy
 *                           mask: final = twod + (1-twod.a)*weave); ZONES =
 *                           ADR-027 (final = twod + (1-twod.a)*(M*weave) — M
 *                           gates only the weave by zone geometry, the 2D
 *                           composites on top by its own alpha). Ignored on
 *                           the rect path.
 * @param opaque_present     #833/#116 opaque present (DXR_PRESENT_OPAQUE on a
 *                           transparent session): DWM completes no blends, so
 *                           the composite flattens instead of emitting alpha —
 *                           the DP's flattened gate baked the captured desktop
 *                           into the weave wherever the atlas was transparent,
 *                           so ZONES/ALPHA_OVER collapse to a premul-over of
 *                           the 2D onto the weave and LERP completes its 2D
 *                           side against the weave; α=1 everywhere. Ignored on
 *                           the rect path (no weave bound there).
 * @param scissors           #862 — optional cover of the pixels where the
 *                           composite is NOT the identity, in REGION space.
 *                           NULL means the whole region (previous behaviour);
 *                           non-NULL with count 0 skips the pass entirely. One
 *                           clipped draw is issued per rect. The render pass
 *                           loads with LOAD_OP_LOAD, so pixels no rect covers
 *                           keep the weave already in the target. Rects may
 *                           overlap — the shader output is a pure function of
 *                           its inputs and blending is off, so a redundant
 *                           draw is idempotent. Must lie inside the region.
 * @param scissor_count      Number of rects in @p scissors.
 * @ingroup aux_vk
 */
#define VK_LOCAL2D_COMPOSITE_MODE_LERP 0u
#define VK_LOCAL2D_COMPOSITE_MODE_ALPHA_OVER 1u
#define VK_LOCAL2D_COMPOSITE_MODE_ZONES 2u
void
vk_local2d_composite_draw(struct vk_local2d_composite *lc,
                          struct vk_bundle *vk,
                          VkCommandBuffer cmd,
                          VkFramebuffer target_fb,
                          uint32_t fb_w,
                          uint32_t fb_h,
                          VkImageView twod_view,
                          VkImageView mask_view,
                          VkImageView weave_view,
                          uint32_t region_w,
                          uint32_t region_h,
                          int32_t cx,
                          int32_t cy,
                          uint32_t cw,
                          uint32_t ch,
                          uint32_t composite_mode,
                          bool opaque_present,
                          const VkRect2D *scissors,
                          uint32_t scissor_count);

/*!
 * Destroy composite resources.
 * @ingroup aux_vk
 */
void
vk_local2d_composite_fini(struct vk_local2d_composite *lc, struct vk_bundle *vk);

#ifdef __cplusplus
}
#endif
