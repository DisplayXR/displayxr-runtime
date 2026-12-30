// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Simulation display processor: SBS, anaglyph, alpha-blend output.
 *
 * Implements side-by-side, anaglyph, and alpha-blend stereo output
 * modes for development and testing on regular 2D displays.
 *
 * SBS mode is a no-op (compositor viewport config handles layout).
 * Anaglyph and blend modes use fullscreen-triangle fragment shaders.
 *
 * @author David Fattal
 * @ingroup drv_sim_display
 */

#include "sim_display_interface.h"
#include "sim_display_modes.h"
#include "sim_display_settings.h"
#include "sim_display_zone_common.h"
#include "sim_display_scanout_common.h"

#include "xrt/xrt_display_processor.h"
#include "xrt/xrt_display_processor_vk.h" // the snap_window_rect slot (#1588 / #1609)
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_plugin.h" // xrt_screen_binding (multi-screen M2)

#include "vk/vk_helpers.h"
#include "util/u_debug.h"
#include "util/u_logging.h"
#include "util/u_time.h"
#include "os/os_time.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* Read through the host iface (N3c, sim_display_settings.h), cached per process. */
#define debug_get_float_option_sim_display_nominal_z_m() sim_display_setting_float("NOMINAL_Z_M", 0.60f)

/*!
 * Audit the weave target against the declared panel (#817).
 *
 * sim_display writes its own pixels with a fullscreen triangle, so it renders
 * correctly at ANY target size and at any position — none of its output modes
 * (SBS/anaglyph/blend/squeezed/quad/passthrough) is column-interlaced, so none
 * is sensitive to the woven texture's exact physical pixel size or to where the
 * target lands on the panel. A real lenticular weaver is sensitive to both: the
 * interlacing phase is a function of the target's absolute physical-pixel
 * origin, and any resample between the woven texture and scanout destroys the
 * pattern outright.
 *
 * That makes a green sim_display run silent on precisely the properties that
 * decide whether real weaving will work. This option makes sim_display *check*
 * them instead: it compares the weave target against the panel dimensions the
 * driver declared (SIM_DISPLAY_PIXEL_W/H) and reports the canvas rect the
 * compositor asked for, so a mis-sized or displaced target is visible with no
 * vendor hardware present. Off by default — purely diagnostic, never changes
 * what is rendered.
 */
#define debug_get_bool_option_sim_display_strict_panel() sim_display_setting_on("STRICT_PANEL")

/*!
 * #817 — stripe width, in panel pixels, for SIM_DISPLAY_OUTPUT=interlaced.
 *
 * 1 is the default because 1 is what a lenticular actually needs: at a
 * one-pixel period any resample between the woven texture and scanout
 * destroys the pattern, which is the whole point of the mode. A larger value
 * widens the stripes so a human can see the pattern (and the phase shift when
 * the window moves) at a glance, at the cost of some of that sensitivity.
 */
#define debug_get_num_option_sim_display_interlace_period() sim_display_setting_num("INTERLACE_PERIOD", 1)

/*!
 * Fake switchable lens (test double for the hardware 2D/3D channel).
 *
 * sim_display is mode-neutral by default: it has no lens, so its DP leaves the
 * request_display_mode / get_hardware_3d_state slots NULL and the runtime
 * treats a hardware request as "nothing to switch" (in-process compositors then
 * fall back to the device's OUTPUT_MODE property). That keeps it honest, but it
 * also makes a headless run blind to WHERE a hardware request lands — e.g.
 * whether the desktop-Linux weave engine's own DP receives a present-owner's
 * xrRequestDisplayModeDXR at all. With this option the DP fills both slots: it
 * records the requested state, logs one WARN per transition and reports it back,
 * like a vendor lens would. Off by default, so default behaviour is unchanged.
 */
#define debug_get_bool_option_sim_display_fake_lens() sim_display_setting_on("LENS")

/*!
 * #3194 — the fake lens follows its requests this many ms late (0 = at once),
 * like a vendor lens that switches some frames after it is asked. Such a DP
 * takes no area mask, so the desktop-Linux weave engine votes the screen's
 * "is anything 3D" to it as a display-mode request, and a read taken at the
 * submit that changed the mask still sees the old state: only a later read
 * (the engine's follow-up, without a submit) sees the switch.
 */
#define debug_get_num_option_sim_display_lens_delay_ms() sim_display_setting_num("LENS_DELAY_MS", 0)

// SPIR-V shader headers (generated at build time by spirv_shaders())
#include "sim_display/shaders/fullscreen.vert.h"
#include "sim_display/shaders/anaglyph.frag.h"
#include "sim_display/shaders/blend.frag.h"
#include "sim_display/shaders/sbs.frag.h"
#include "sim_display/shaders/squeezed_sbs.frag.h"
#include "sim_display/shaders/quad.frag.h"
#include "sim_display/shaders/passthrough.frag.h"
#include "sim_display/shaders/interlaced.frag.h"


/*!
 * Implementation struct for the simulation display processor.
 */
struct sim_display_processor
{
	/*!
	 * The VULKAN variant, so this test double can implement
	 * @ref xrt_display_processor_vk::snap_window_rect (#1609). `base_vk.base`
	 * is the plain base every other slot lives in, and it is the first member,
	 * so the `(struct sim_display_processor *)xdp` cast below still holds.
	 */
	struct xrt_display_processor_vk base_vk;
	struct vk_bundle *vk;
	VkRenderPass render_pass;
	//! One per output mode (SBS, anaglyph, blend, squeezed SBS, quad,
	//! passthrough, interlaced).
	VkPipeline pipelines[SIM_DP_PIPELINE_COUNT];
	//! #817: SIM_DISPLAY_INTERLACE_PERIOD, latched at creation.
	int32_t interlace_period_px;
	VkPipelineLayout pipeline_layout;
	VkDescriptorSetLayout desc_layout;
	VkDescriptorPool desc_pool;
	VkDescriptorSet desc_set;       //!< Persistent descriptor set (allocated once)
	VkSampler sampler;

	//! Nominal viewer parameters for faked eye positions.
	float ipd_m;
	//! Holds a reference on the webcam tracker (#1855); see sim_display_webcam_tracking_apply.
	bool webcam_ref;
	float nominal_x_m;
	float nominal_y_m;
	float nominal_z_m;

	//! When true, the app requested a transparent background
	//! (set_transparent_background) — clear the weave target to alpha=0 so
	//! alpha<1 regions stay see-through, and gate the anaglyph alpha on the
	//! views' overlap (#2121).
	bool transparent_bg;

	//! Lazy transparency test double: last state the runtime reported.
	bool transparency_active;
	bool transparency_active_known;

	//! #491 part 3 — the runtime's flattened 2D-under backdrop for the next
	//! process_atlas (set via set_background_2d). sim_display is a test double:
	//! it records the handoff (proving the runtime wiring) but does not capture
	//! a desktop, so it has no `backdrop over desktop` to weave under (the real
	//! visual proof is the Leia DP). Stored + logged so the slot is a non-NULL
	//! in-repo consumer exercisable headlessly. VK_NULL_HANDLE ⟹ no backdrop.
	VkImageView bg_view;
	uint32_t bg_w, bg_h;

	//! #224 / ADR-027 local-zone test double (Vulkan port of the D3D11
	//! triple). Shared env config + change-gated publish/clear logging.
	struct sim_zone_config zone_cfg;
	int32_t zone_last_x, zone_last_y;
	uint32_t zone_last_w, zone_last_h;
	uint32_t zone_last_mask_w, zone_last_mask_h;
	uint64_t zone_last_seq;
	bool zone_active; //!< A client mask is currently published (not cleared).

	//! #1484 / ADR-021 — the atlas encoding the runtime last declared for the
	//! next process_atlas (set via base slot 14 `set_atlas_encoding`).
	//! calloc-zeroed ⟹ XRT_ATLAS_ENCODING_ENCODED (Model A), which is also
	//! what an undeclaring runtime means, so the default is honest.
	enum xrt_atlas_encoding atlas_encoding;
	bool atlas_encoding_declared; //!< Distinguishes "declared ENCODED" from "never declared".

	//! #817 — last geometry reported by the SIM_DISPLAY_STRICT_PANEL audit.
	//! Change-gated so a steady state logs once, never per frame.
	bool geom_reported;
	uint32_t geom_last_target_w, geom_last_target_h;
	int32_t geom_last_canvas_x, geom_last_canvas_y;
	uint32_t geom_last_canvas_w, geom_last_canvas_h;

	//! SIM_DISPLAY_FAKE_LENS — the fake lens state (true = 3D, the default).
	bool fake_lens_3d;
	//! LENS_DELAY_MS (#3194): the requested state, when it was requested,
	//! and how late the lens follows (0 = at once).
	bool fake_lens_target_3d;
	int64_t fake_lens_request_ns;
	int64_t fake_lens_delay_ns;

	/*!
	 * Multi-screen M2: per-instance screen. Set when the DP was created for a
	 * screen (`create_dp_vk_for_screen`); then the DP describes THAT screen
	 * (`get_display_dimensions` / `get_display_pixel_info`) instead of the
	 * process-wide panel, and it is a SEGMENT DP — it must not assume it is
	 * the first writer to the target, so a sub-rect canvas preserves the
	 * pixels outside it (@ref render_pass_preserve).
	 */
	bool screen_bound;
	//! Views of the last atlas this segment DP wove (tile_columns x
	//! tile_rows; 2 before the first). A segment DP's eye count follows THIS,
	//! not the process-wide sim view count, which only the sim head device
	//! sets — absent when another vendor's plug-in is active (mixed-vendor
	//! segments), where it stays 1 and every view came from one eye.
	uint32_t last_atlas_views;
	uint64_t screen_monitor_id;
	//! ADR-047 Amendment 10: the declared entry the runtime told this DP to
	//! draw (set_output_entry), as a kind; -1 = never told (the process-wide
	//! output, as before). Two sim screens can then show two 3D modes.
	int32_t entry_kind;
	float screen_w_m, screen_h_m;
	uint32_t screen_px_w, screen_px_h;
	int32_t screen_left, screen_top;

	//! Sub-rect render pass for a segment DP: initialLayout
	//! COLOR_ATTACHMENT_OPTIMAL (the compositor's contract before every
	//! process_atlas) and a clear confined to the render area, so the rest
	//! of the target — other segments — survives. Compatible with
	//! @ref render_pass, so the same pipelines and framebuffers serve both.
	VkRenderPass render_pass_preserve;

	//! set_present_origin (runtime#757 / ADR-033): the window's origin on
	//! this DP's screen. The interlaced output's phase input; every other
	//! mode is position-preserving and ignores it.
	bool have_present_origin;
	int32_t present_origin_x, present_origin_y;

	//! get_scanout_caps: last flags reported (log on change only).
	bool caps_reported;
	uint32_t caps_last_flags;
};

static inline struct sim_display_processor *
sim_display_processor(struct xrt_display_processor *xdp)
{
	return (struct sim_display_processor *)xdp;
}


/*
 *
 * Anaglyph/blend output: fullscreen triangle with fragment shader.
 *
 */

/*!
 * Push constant data for tile layout parameters.
 */
struct tile_push_constants
{
	float inv_tile_columns;
	float inv_tile_rows;
	float tile_columns;
	float tile_rows;
	//! #817: interlace phase (canvas_offset_x) and stripe width, in panel
	//! pixels. Only interlaced.frag declares these; the other fragment
	//! shaders declare just the first four floats, which is legal — a
	//! smaller push block reading the head of a larger range.
	float phase_px;
	float period_px;
	//! #2121: 1 for a transparent session, 0 otherwise. Only anaglyph.frag
	//! declares it: its output alpha is where both views cover (min) instead
	//! of either (max). An opaque session keeps max, so an opaque app that
	//! writes alpha 0 (Unreal, #425) is not turned black.
	float overlap_alpha;
	float pad1;
};

static void
sim_dp_process_atlas(struct xrt_display_processor *xdp,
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
	// TODO(#85): Pass canvas_offset_x/y to vendor weaver for interlacing
	// phase correction once Leia SR SDK supports sub-rect offset. For every
	// sim_display mode BUT interlaced the canvas rect does not affect what is
	// rendered (a fullscreen triangle is correct at any size or offset) — it
	// is otherwise consumed only by the SIM_DISPLAY_STRICT_PANEL audit, which
	// reports the geometry a real lenticular weaver would be sensitive to.
	// SIM_DISPLAY_OUTPUT=interlaced (#817) does consume canvas_offset_x: it is
	// the interlace phase, so a displaced target visibly flips which eye lands
	// on the even columns.

	(void)view_format; // colorspace handled by SRV/format selection, not this arg

	(void)atlas_image; // sim_display uses atlas_view via shader sampling
	(void)target_image; // sim_display uses target_fb via render pass
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (sdp->screen_bound && tile_columns * tile_rows > 0) {
		sdp->last_atlas_views = tile_columns * tile_rows;
	}

	// #817: report the weave geometry against the declared panel. Diagnostic
	// only — it never changes what is rendered.
	if (debug_get_bool_option_sim_display_strict_panel()) {
		const bool changed = !sdp->geom_reported ||                        //
		                     sdp->geom_last_target_w != target_width ||    //
		                     sdp->geom_last_target_h != target_height ||   //
		                     sdp->geom_last_canvas_x != canvas_offset_x || //
		                     sdp->geom_last_canvas_y != canvas_offset_y || //
		                     sdp->geom_last_canvas_w != canvas_width ||    //
		                     sdp->geom_last_canvas_h != canvas_height;

		if (changed) {
			float panel_w_m = 0.0f, panel_h_m = 0.0f;
			uint32_t panel_px_w = 0, panel_px_h = 0;
			if (sdp->screen_bound) {
				panel_w_m = sdp->screen_w_m;
				panel_h_m = sdp->screen_h_m;
				panel_px_w = sdp->screen_px_w;
				panel_px_h = sdp->screen_px_h;
			} else {
				sim_display_get_panel_metrics(&panel_w_m, &panel_h_m, &panel_px_w, &panel_px_h);
			}

			const bool fills_panel = panel_px_w == target_width && panel_px_h == target_height;
			const bool at_origin = canvas_offset_x == 0 && canvas_offset_y == 0;

			U_LOG_W("sim_display STRICT PANEL (#817): weave target %ux%u, panel %ux%u (%.3fx%.3f m) — %s",
			        target_width, target_height, panel_px_w, panel_px_h, (double)panel_w_m,
			        (double)panel_h_m,
			        fills_panel ? "target is EXACTLY panel-sized (a real weaver gets 1:1 pixels)"
			                    : "target is NOT panel-sized — windowed, or the desktop is SCALED; a "
			                      "real weaver would be resampled and lose the interlace pattern");
			// #817: only the interlaced output consumes the offset. Every
			// other mode renders the same pixels wherever the target sits,
			// so a phase error genuinely cannot show up in what it draws.
			const bool phase_visible = sim_display_resolved_output() == SIM_DISPLAY_OUTPUT_INTERLACED;
			U_LOG_W("sim_display STRICT PANEL (#817): canvas offset (%d,%d) size %ux%u%s; atlas view "
			        "%ux%u grid %ux%u. %s",
			        canvas_offset_x, canvas_offset_y, canvas_width, canvas_height,
			        at_origin ? " (panel origin)" : " (displaced — phase-critical for a real weaver)",
			        view_width, view_height, tile_columns, tile_rows,
			        phase_visible ? "SIM_DISPLAY_OUTPUT=interlaced USES the present origin (else the "
			                        "offset) as the interlace phase, so a phase error is visible in the "
			                        "output."
			                      : "This mode ignores the phase, so phase errors are INVISIBLE in "
			                        "what it draws — run SIM_DISPLAY_OUTPUT=interlaced to see them.");

			sdp->geom_reported = true;
			sdp->geom_last_target_w = target_width;
			sdp->geom_last_target_h = target_height;
			sdp->geom_last_canvas_x = canvas_offset_x;
			sdp->geom_last_canvas_y = canvas_offset_y;
			sdp->geom_last_canvas_w = canvas_width;
			sdp->geom_last_canvas_h = canvas_height;
		}
	}
	struct vk_bundle *vk = sdp->vk;

	// Read the current mode (2D <-> the device's 3D kind at run time, ADR-065).
	// Single-view input forces passthrough — 3D shaders need ≥2 views.
	enum sim_display_output_mode mode = sim_display_output_for_tiles(tile_columns * tile_rows);
	if (sdp->entry_kind >= 0) {
		// ADR-047 Amendment 10: this screen's own entry, whatever the
		// process-wide state says (another vendor may own the head device).
		mode = tile_columns * tile_rows <= 1 ? SIM_DISPLAY_OUTPUT_PASSTHROUGH
		                                     : (enum sim_display_output_mode)sdp->entry_kind;
	}
	VkPipeline active_pipeline = sdp->pipelines[mode];
	if (sim_zone_substitute_position_preserving(mode, sdp->zone_active, "VK")) {
		active_pipeline = sdp->pipelines[SIM_DISPLAY_OUTPUT_ANAGLYPH];
	}

	if (vk == NULL || active_pipeline == VK_NULL_HANDLE) {
		return;
	}

	// Update persistent descriptor set with atlas image view
	VkDescriptorImageInfo image_info = {
	    .sampler = sdp->sampler,
	    .imageView = atlas_view,
	    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	};

	VkWriteDescriptorSet write = {
	    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	    .dstSet = sdp->desc_set,
	    .dstBinding = 0,
	    .descriptorCount = 1,
	    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	    .pImageInfo = &image_info,
	};

	vk->vkUpdateDescriptorSets(vk->device, 1, &write, 0, NULL);

	/*
	 * The canvas: where in the target this DP writes (multi-screen M2 — a
	 * window split across screens hands each screen's DP its own segment,
	 * and the atlas it is handed holds exactly that segment's views). A zero
	 * size is the ABI's "fills the full target" sentinel. Clamped to the
	 * target: a canvas outside it is not a rect any weaver can honour.
	 */
	int32_t cx = canvas_offset_x, cy = canvas_offset_y;
	uint32_t cw = canvas_width, ch = canvas_height;
	if (cw == 0 || ch == 0) {
		cx = 0;
		cy = 0;
		cw = target_width;
		ch = target_height;
	}
	if (cx < 0) {
		cw = (uint32_t)((int64_t)cw + cx > 0 ? (int64_t)cw + cx : 0);
		cx = 0;
	}
	if (cy < 0) {
		ch = (uint32_t)((int64_t)ch + cy > 0 ? (int64_t)ch + cy : 0);
		cy = 0;
	}
	if ((uint32_t)cx >= target_width || (uint32_t)cy >= target_height || cw == 0 || ch == 0) {
		return; // nothing of the canvas is in the target
	}
	if ((uint32_t)cx + cw > target_width) {
		cw = target_width - (uint32_t)cx;
	}
	if ((uint32_t)cy + ch > target_height) {
		ch = target_height - (uint32_t)cy;
	}
	const bool full_target = cx == 0 && cy == 0 && cw == target_width && ch == target_height;

	// Begin render pass. Clear to alpha=0 when a transparent background was
	// requested so any region the weave doesn't fully overwrite stays
	// see-through instead of opaque black (issue #392).
	//
	// A full-target canvas is exactly the pre-M2 pass. A sub-rect canvas
	// always confines the draw (viewport + scissor) to the canvas; a SEGMENT
	// DP additionally confines the clear and the layout contract to it, so
	// the segments a sibling DP already wove survive.
	//
	// Confining the draw is deliberate for EVERY caller, bound or not: it is
	// the DP contract (process_atlas: the canvas is the region the DP
	// writes; comp_multi passes its zone-3D rect so "the DP confines the
	// weave to it"), and the split path needs it from the unbound primary.
	// It differs from pre-M2 only when the canvas is smaller than the
	// target — the window-shrink transient before the swapchain catches up,
	// the shared-texture path, a comp_multi zone canvas — where the old pass
	// stretched a canvas-sized atlas over the whole target.
	const bool preserve = !full_target && sdp->screen_bound && sdp->render_pass_preserve != VK_NULL_HANDLE;
	VkClearValue clear_value = {.color = {{0.0f, 0.0f, 0.0f, sdp->transparent_bg ? 0.0f : 1.0f}}};
	VkRenderPassBeginInfo rp_begin = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	    .renderPass = preserve ? sdp->render_pass_preserve : sdp->render_pass,
	    .framebuffer = target_fb,
	    .renderArea =
	        {
	            .offset = {preserve ? cx : 0, preserve ? cy : 0},
	            .extent = {preserve ? cw : target_width, preserve ? ch : target_height},
	        },
	    .clearValueCount = 1,
	    .pClearValues = &clear_value,
	};

	vk->vkCmdBeginRenderPass(cmd_buffer, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

	// Bind pipeline and descriptor set
	vk->vkCmdBindPipeline(cmd_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, active_pipeline);
	vk->vkCmdBindDescriptorSets(cmd_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, sdp->pipeline_layout, 0, 1,
	                             &sdp->desc_set, 0, NULL);

	// Push tile layout constants to fragment shader
	struct tile_push_constants pc = {
	    .inv_tile_columns = 1.0f / (float)tile_columns,
	    .inv_tile_rows = 1.0f / (float)tile_rows,
	    .tile_columns = (float)tile_columns,
	    .tile_rows = (float)tile_rows,
	    // #817: the interlace phase. The panel column of a fragment is
	    // gl_FragCoord.x (target px, so it already includes the canvas
	    // offset) + the target's origin on the panel. A SEGMENT DP (bound to
	    // a screen, multi-screen M2) knows that origin exactly from
	    // set_present_origin. The unbound DP — every pre-M2 caller — keeps
	    // the pre-M2 proxy (the canvas offset) byte-for-byte, whatever origin
	    // it was fed: it reports its panel at (0,0), so an origin relative to
	    // a panel elsewhere would put the phase on the wrong lattice.
	    .phase_px = (sdp->screen_bound && sdp->have_present_origin) ? (float)sdp->present_origin_x
	                                                                : (float)canvas_offset_x,
	    .period_px = (float)sdp->interlace_period_px,
	    .overlap_alpha = sdp->transparent_bg ? 1.0f : 0.0f,
	};
	vk->vkCmdPushConstants(cmd_buffer, sdp->pipeline_layout,
	                        VK_SHADER_STAGE_FRAGMENT_BIT, 0,
	                        sizeof(pc), &pc);

	// Set dynamic viewport and scissor — BOTH to the canvas (multi-screen
	// plan risk 7: a viewport alone lets a fullscreen triangle's clip
	// guard band bleed, a scissor alone squeezes nothing). A full-target
	// canvas is the pre-M2 state exactly.
	VkViewport viewport = {
	    .x = (float)cx,
	    .y = (float)cy,
	    .width = (float)cw,
	    .height = (float)ch,
	    .minDepth = 0.0f,
	    .maxDepth = 1.0f,
	};
	vk->vkCmdSetViewport(cmd_buffer, 0, 1, &viewport);

	VkRect2D scissor = {
	    .offset = {cx, cy},
	    .extent = {cw, ch},
	};
	vk->vkCmdSetScissor(cmd_buffer, 0, 1, &scissor);

	// Draw fullscreen triangle (3 vertices, no VBO)
	vk->vkCmdDraw(cmd_buffer, 3, 1, 0, 0);

	vk->vkCmdEndRenderPass(cmd_buffer);
}


/*
 *
 * Create Vulkan pipeline resources for anaglyph/blend modes.
 *
 */

static VkResult
create_shader_module(struct vk_bundle *vk, const uint32_t *code, size_t code_size, VkShaderModule *out_module)
{
	VkShaderModuleCreateInfo create_info = {
	    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	    .codeSize = code_size,
	    .pCode = code,
	};

	return vk->vkCreateShaderModule(vk->device, &create_info, NULL, out_module);
}

static bool
create_pipeline_resources(struct sim_display_processor *sdp, int32_t target_format)
{
	struct vk_bundle *vk = sdp->vk;
	VkResult ret;

	// 1. Create render pass (single color attachment)
	//    initialLayout = UNDEFINED: image may be in any layout (PRESENT_SRC after present, etc.)
	//    finalLayout = PRESENT_SRC_KHR: image goes directly to presentation after display processing
	//    Using LOAD_OP_CLEAR to ensure entire framebuffer is initialized (diagnostic: magenta background)
	VkAttachmentDescription color_attachment = {
	    .format = (VkFormat)target_format,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
	    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	};

	VkAttachmentReference color_ref = {
	    .attachment = 0,
	    .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};

	VkSubpassDescription subpass = {
	    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	    .colorAttachmentCount = 1,
	    .pColorAttachments = &color_ref,
	};

	VkRenderPassCreateInfo rp_info = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &color_attachment,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	};

	ret = vk->vkCreateRenderPass(vk->device, &rp_info, NULL, &sdp->render_pass);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create render pass: %d", ret);
		return false;
	}

	// Multi-screen M2: the segment variant. Starts from the layout the
	// compositor guarantees before every process_atlas instead of UNDEFINED
	// (which would let the driver discard what sibling segment DPs wrote);
	// the clear is confined to the render area. Same attachment format and
	// sample count => render-pass compatible with the one above.
	if (sdp->screen_bound) {
		VkAttachmentDescription keep = color_attachment;
		keep.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		VkRenderPassCreateInfo keep_info = rp_info;
		keep_info.pAttachments = &keep;
		ret = vk->vkCreateRenderPass(vk->device, &keep_info, NULL, &sdp->render_pass_preserve);
		if (ret != VK_SUCCESS) {
			U_LOG_E("sim_display: Failed to create the segment render pass: %d", ret);
			return false;
		}
	}

	// 2. Create descriptor set layout (1 combined image sampler for atlas)
	VkDescriptorSetLayoutBinding binding = {
	    .binding = 0,
	    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	    .descriptorCount = 1,
	    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
	};

	VkDescriptorSetLayoutCreateInfo desc_layout_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = 1,
	    .pBindings = &binding,
	};

	ret = vk->vkCreateDescriptorSetLayout(vk->device, &desc_layout_info, NULL, &sdp->desc_layout);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create descriptor set layout: %d", ret);
		return false;
	}

	// 3. Create pipeline layout (with push constants for tile params)
	VkPushConstantRange push_range = {
	    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
	    .offset = 0,
	    .size = sizeof(struct tile_push_constants),
	};

	VkPipelineLayoutCreateInfo pipe_layout_info = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
	    .setLayoutCount = 1,
	    .pSetLayouts = &sdp->desc_layout,
	    .pushConstantRangeCount = 1,
	    .pPushConstantRanges = &push_range,
	};

	ret = vk->vkCreatePipelineLayout(vk->device, &pipe_layout_info, NULL, &sdp->pipeline_layout);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create pipeline layout: %d", ret);
		return false;
	}

	// 4. Create vertex shader module (shared by all modes)
	VkShaderModule vert_module = VK_NULL_HANDLE;
	ret = create_shader_module(vk, sim_display_shaders_fullscreen_vert, sizeof(sim_display_shaders_fullscreen_vert),
	                           &vert_module);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create vertex shader module: %d", ret);
		return false;
	}

	// 5. Create one graphics pipeline per output mode (SBS, anaglyph, blend)
	//    so runtime switching is instant (no pipeline recreation).
	//    All shader modules are created upfront and all pipelines are created
	//    in a single batch call to avoid potential driver issues with module
	//    handle reuse between iterations (observed on MoltenVK/macOS).
	struct {
		const uint32_t *code;
		size_t size;
		const char *name;
	} frag_shaders[SIM_DP_PIPELINE_COUNT] = {
	    {sim_display_shaders_sbs_frag, sizeof(sim_display_shaders_sbs_frag), "SBS"},
	    {sim_display_shaders_anaglyph_frag, sizeof(sim_display_shaders_anaglyph_frag), "Anaglyph"},
	    {sim_display_shaders_blend_frag, sizeof(sim_display_shaders_blend_frag), "Blend"},
	    {sim_display_shaders_squeezed_sbs_frag, sizeof(sim_display_shaders_squeezed_sbs_frag), "Squeezed SBS"},
	    {sim_display_shaders_quad_frag, sizeof(sim_display_shaders_quad_frag), "Quad"},
	    {sim_display_shaders_passthrough_frag, sizeof(sim_display_shaders_passthrough_frag), "Passthrough"},
	    {sim_display_shaders_interlaced_frag, sizeof(sim_display_shaders_interlaced_frag), "Interlaced"},
		};

	// Create all fragment shader modules upfront (keep alive until all pipelines are created)
	VkShaderModule frag_modules[SIM_DP_PIPELINE_COUNT] = {VK_NULL_HANDLE};
	for (int i = 0; i < SIM_DP_PIPELINE_COUNT; i++) {
		ret = create_shader_module(vk, frag_shaders[i].code, frag_shaders[i].size, &frag_modules[i]);
		if (ret != VK_SUCCESS) {
			U_LOG_E("sim_display: Failed to create %s fragment shader: %d", frag_shaders[i].name, ret);
			for (int j = 0; j < i; j++)
				vk->vkDestroyShaderModule(vk->device, frag_modules[j], NULL);
			vk->vkDestroyShaderModule(vk->device, vert_module, NULL);
			return false;
		}
	}

	VkPipelineVertexInputStateCreateInfo vertex_input = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};

	VkPipelineInputAssemblyStateCreateInfo input_assembly = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
	    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};

	VkPipelineViewportStateCreateInfo viewport_state = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	    .viewportCount = 1,
	    .scissorCount = 1,
	};

	VkPipelineRasterizationStateCreateInfo rasterization = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
	    .polygonMode = VK_POLYGON_MODE_FILL,
	    .cullMode = VK_CULL_MODE_NONE,
	    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
	    .lineWidth = 1.0f,
	};

	VkPipelineMultisampleStateCreateInfo multisample = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};

	VkPipelineColorBlendAttachmentState blend_attachment = {
	    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
	                      VK_COLOR_COMPONENT_A_BIT,
	};

	VkPipelineColorBlendStateCreateInfo color_blend = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &blend_attachment,
	};

	VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynamic_state = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
	    .dynamicStateCount = 2,
	    .pDynamicStates = dynamic_states,
	};

	// Build all pipeline create infos with their own stage arrays
	VkPipelineShaderStageCreateInfo all_stages[SIM_DP_PIPELINE_COUNT][2];
	VkGraphicsPipelineCreateInfo pipeline_infos[SIM_DP_PIPELINE_COUNT];
	for (int i = 0; i < SIM_DP_PIPELINE_COUNT; i++) {
		all_stages[i][0] = (VkPipelineShaderStageCreateInfo){
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		    .stage = VK_SHADER_STAGE_VERTEX_BIT,
		    .module = vert_module,
		    .pName = "main",
		};
		all_stages[i][1] = (VkPipelineShaderStageCreateInfo){
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
		    .module = frag_modules[i],
		    .pName = "main",
		};
		pipeline_infos[i] = (VkGraphicsPipelineCreateInfo){
		    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		    .stageCount = 2,
		    .pStages = all_stages[i],
		    .pVertexInputState = &vertex_input,
		    .pInputAssemblyState = &input_assembly,
		    .pViewportState = &viewport_state,
		    .pRasterizationState = &rasterization,
		    .pMultisampleState = &multisample,
		    .pColorBlendState = &color_blend,
		    .pDynamicState = &dynamic_state,
		    .layout = sdp->pipeline_layout,
		    .renderPass = sdp->render_pass,
		    .subpass = 0,
		};
	}

	// Create all pipelines in a single batch call
	ret = vk->vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, SIM_DP_PIPELINE_COUNT, pipeline_infos, NULL,
	                                    sdp->pipelines);

	// Destroy all shader modules now that pipelines are created
	for (int i = 0; i < SIM_DP_PIPELINE_COUNT; i++)
		vk->vkDestroyShaderModule(vk->device, frag_modules[i], NULL);
	vk->vkDestroyShaderModule(vk->device, vert_module, NULL);

	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create pipelines: %d", ret);
		return false;
	}


	// 6. Create sampler (linear filtering, clamp to edge)
	VkSamplerCreateInfo sampler_info = {
	    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
	    .magFilter = VK_FILTER_LINEAR,
	    .minFilter = VK_FILTER_LINEAR,
	    .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
	    .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
	    .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
	    .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
	    .maxLod = 1.0f,
	};

	ret = vk->vkCreateSampler(vk->device, &sampler_info, NULL, &sdp->sampler);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create sampler: %d", ret);
		return false;
	}

	// 7. Create descriptor pool (persistent set, never freed individually)
	VkDescriptorPoolSize pool_size = {
	    .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	    .descriptorCount = 1, // One set with 1 atlas sampler
	};

	VkDescriptorPoolCreateInfo pool_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
	    .maxSets = 1,
	    .poolSizeCount = 1,
	    .pPoolSizes = &pool_size,
	};

	ret = vk->vkCreateDescriptorPool(vk->device, &pool_info, NULL, &sdp->desc_pool);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to create descriptor pool: %d", ret);
		return false;
	}

	// 8. Allocate persistent descriptor set (updated each frame, never freed)
	VkDescriptorSetAllocateInfo alloc_info = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
	    .descriptorPool = sdp->desc_pool,
	    .descriptorSetCount = 1,
	    .pSetLayouts = &sdp->desc_layout,
	};

	ret = vk->vkAllocateDescriptorSets(vk->device, &alloc_info, &sdp->desc_set);
	if (ret != VK_SUCCESS) {
		U_LOG_E("sim_display: Failed to allocate descriptor set: %d", ret);
		return false;
	}

	return true;
}


/*
 * #856: panel geometry -> compositor computes window-scoped Kooima.
 *
 * Multi-screen M2: a DP created for a screen answers for THAT screen — its
 * EDID size, its native pixels and its desktop origin. An unbound DP (the
 * session's primary, from the plain factory) answers exactly as before, from
 * the process-wide panel at the desktop origin.
 */
static bool
sim_dp_get_display_dimensions(struct xrt_display_processor *xdp, float *out_width_m, float *out_height_m)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (out_width_m == NULL || out_height_m == NULL) {
		return false;
	}
	if (sdp->screen_bound) {
		*out_width_m = sdp->screen_w_m;
		*out_height_m = sdp->screen_h_m;
	} else {
		sim_display_get_panel_metrics(out_width_m, out_height_m, NULL, NULL);
	}
	return (*out_width_m > 0.0f && *out_height_m > 0.0f);
}

static bool
sim_dp_get_display_pixel_info(struct xrt_display_processor *xdp,
                              uint32_t *out_pixel_width,
                              uint32_t *out_pixel_height,
                              int32_t *out_screen_left,
                              int32_t *out_screen_top)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (out_pixel_width == NULL || out_pixel_height == NULL) {
		return false;
	}
	int32_t left = 0, top = 0; // unbound: sim models a single panel at the desktop origin
	if (sdp->screen_bound) {
		*out_pixel_width = sdp->screen_px_w;
		*out_pixel_height = sdp->screen_px_h;
		left = sdp->screen_left;
		top = sdp->screen_top;
	} else {
		sim_display_get_panel_metrics(NULL, NULL, out_pixel_width, out_pixel_height);
	}
	if (out_screen_left != NULL) {
		*out_screen_left = left;
	}
	if (out_screen_top != NULL) {
		*out_screen_top = top;
	}
	return (*out_pixel_width > 0 && *out_pixel_height > 0);
}

/*!
 * set_present_origin (runtime#757 / ADR-033): the window's client-area origin
 * on this DP's screen. Sticky. Only the interlaced output consumes it (as its
 * phase); every other mode draws the same pixels wherever the window is.
 */
/*!
 * ADR-047 Amendment 10: draw declared entry @p mode_index of the list
 * sim_display answers for this screen (get_rendering_modes_for_monitor, the
 * same list as the head device's). Entry 0 is the 2D entry (passthrough).
 */
static void
sim_dp_set_output_entry(struct xrt_display_processor_vk *xdp, uint32_t mode_index)
{
	struct sim_display_processor *sdp = sim_display_processor(&xdp->base);
	const uint32_t n = (uint32_t)(sizeof(sim_display_declared_order) / sizeof(sim_display_declared_order[0]));
	const int32_t kind =
	    (int32_t)(mode_index < n ? sim_display_declared_order[mode_index] : SIM_DISPLAY_OUTPUT_PASSTHROUGH);
	if (kind != sdp->entry_kind) {
		U_LOG_W("sim_display: DP %p (screen 0x%016llx) draws entry %u ('%s') (ADR-047 Amendment 10)",
		        (void *)sdp, (unsigned long long)sdp->screen_monitor_id, mode_index,
		        mode_index == 0 ? "2D"
		                        : sim_display_kind_desc_get((enum sim_display_output_mode)kind).mode_name);
	}
	sdp->entry_kind = kind;
}

static void
sim_dp_set_present_origin(struct xrt_display_processor_vk *xdp, int32_t panel_x, int32_t panel_y)
{
	struct sim_display_processor *sdp = (struct sim_display_processor *)xdp;
	sdp->have_present_origin = true;
	sdp->present_origin_x = panel_x;
	sdp->present_origin_y = panel_y;
}

/*!
 * get_scanout_caps: the weave scope (SIM_DISPLAY_WEAVE_SCOPE, canvas by
 * default) and, for multi-screen M2's per-segment 1:1 gate, whether the
 * output survives a display-server resample. Every sim output does except
 * INTERLACED, whose 1-pixel period is exactly what a resample destroys.
 * Read from the CURRENT output mode on every call (V / 0 / 1 can change
 * it), so the runtime re-queries when it re-evaluates a segment. Logs on
 * change only.
 */
static bool
sim_dp_get_scanout_caps(struct xrt_display_processor_vk *xdp, struct xrt_dp_scanout_caps *out_caps)
{
	struct sim_display_processor *sdp = (struct sim_display_processor *)xdp;
	if (out_caps == NULL || out_caps->struct_size < XRT_DP_SCANOUT_CAPS_SIZE_V1) {
		return false;
	}
	const enum xrt_dp_weave_scope scope = sim_scanout_scope_from_env();
	const bool interlaced = sim_display_resolved_output() == SIM_DISPLAY_OUTPUT_INTERLACED;
	uint32_t flags = interlaced ? 0u : XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE;
	// ADR-060 (#2721, the Vulkan twin of the D3D11/D3D12 DPs' answer): a
	// screen-bound instance — the one that confines itself to its canvas —
	// phases every mode from set_present_origin (INTERLACED included: its
	// phase is the present origin, never a window it reads), so it is exact
	// at any origin it is handed, window or not. The unbound DP draws the
	// whole target and stays window-bound.
	if (sdp->screen_bound) {
		flags |= XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN;
	}
	out_caps->weave_scope = (uint32_t)scope;
	out_caps->flags = flags;
	for (size_t i = 0; i < sizeof(out_caps->reserved) / sizeof(out_caps->reserved[0]); i++) {
		out_caps->reserved[i] = 0;
	}
	if (!sdp->caps_reported || sdp->caps_last_flags != flags) {
		sdp->caps_reported = true;
		sdp->caps_last_flags = flags;
		U_LOG_I("sim_display VK DP %p: weave scope '%s', %s", (void *)sdp, xrt_dp_weave_scope_name(scope),
		        interlaced ? "INTERLACED needs 1:1 pixels (a resample destroys the pattern)"
		                   : "output survives a display-server resample");
	}
	return true;
}

static bool
sim_dp_get_eye_positions_at(struct xrt_display_processor_vk *xdp, int64_t target_ns, struct xrt_eye_positions *out);

static bool
sim_dp_get_predicted_eye_positions(struct xrt_display_processor *xdp, struct xrt_eye_positions *out)
{
	return sim_dp_get_eye_positions_at((struct xrt_display_processor_vk *)xdp, (int64_t)os_monotonic_get_ns(), out);
}

//! N6 Part 1 (#2144): the same viewer, evaluated at the caller's target time.
static bool
sim_dp_get_eye_positions_at(struct xrt_display_processor_vk *xdp, int64_t target_ns, struct xrt_eye_positions *out)
{
	struct sim_display_processor *sdp = sim_display_processor(&xdp->base);
	// A segment DP (multi-screen) reports one eye per view of the atlas it
	// weaves; the session DP keeps the process-wide sim view count.
	uint32_t vc =
	    sdp->screen_bound ? (sdp->last_atlas_views > 0 ? sdp->last_atlas_views : 2) : sim_display_get_view_count();
	// Nominal (or fake-tracking sway) layout at the target, is_tracking at the
	// target, then the opt-in webcam override through its ring (#1855; a
	// screen-bound segment DP stays nominal).
	return sim_display_eyes_at(out, vc, sdp->nominal_x_m, sdp->nominal_y_m, sdp->nominal_z_m, sdp->ipd_m, target_ns,
	                           sdp->screen_bound ? NULL : &sdp->webcam_ref);
}

//! SIM_DISPLAY_FAKE_LENS: record the request (one WARN per transition).
static bool
sim_dp_request_display_mode(struct xrt_display_processor *xdp, bool enable_3d)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (sdp->fake_lens_3d != enable_3d) {
		U_LOG_W("sim_display: fake lens %s -> %s (request_display_mode on DP %p)",
		        sdp->fake_lens_3d ? "3D" : "2D", enable_3d ? "3D" : "2D", (void *)xdp);
	}
	if (sdp->fake_lens_delay_ns > 0) {
		// The lens follows later (sim_dp_get_hardware_3d_state).
		sdp->fake_lens_target_3d = enable_3d;
		sdp->fake_lens_request_ns = (int64_t)os_monotonic_get_ns();
		return true;
	}
	sdp->fake_lens_3d = enable_3d;
	return true;
}

//! SIM_DISPLAY_FAKE_LENS: report the recorded state.
static bool
sim_dp_get_hardware_3d_state(struct xrt_display_processor *xdp, bool *out_is_3d)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (out_is_3d == NULL) {
		return false;
	}
	if (sdp->fake_lens_delay_ns > 0 && sdp->fake_lens_target_3d != sdp->fake_lens_3d &&
	    (int64_t)os_monotonic_get_ns() - sdp->fake_lens_request_ns >= sdp->fake_lens_delay_ns) {
		U_LOG_W("sim_display: fake lens switched %s -> %s, %" PRId64 " ms after the request (LENS_DELAY_MS)",
		        sdp->fake_lens_3d ? "3D" : "2D", sdp->fake_lens_target_3d ? "3D" : "2D",
		        sdp->fake_lens_delay_ns / U_TIME_1MS_IN_NS);
		sdp->fake_lens_3d = sdp->fake_lens_target_3d;
	}
	*out_is_3d = sdp->fake_lens_3d;
	return true;
}

static VkRenderPass
sim_dp_get_render_pass(struct xrt_display_processor *xdp)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	return sdp->render_pass;
}

static void
sim_dp_destroy(struct xrt_display_processor *xdp)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);

	if (sdp->vk != NULL) {
		struct vk_bundle *vk = sdp->vk;

		if (sdp->desc_pool != VK_NULL_HANDLE) {
			vk->vkDestroyDescriptorPool(vk->device, sdp->desc_pool, NULL);
		}
		if (sdp->sampler != VK_NULL_HANDLE) {
			vk->vkDestroySampler(vk->device, sdp->sampler, NULL);
		}
		for (int i = 0; i < SIM_DP_PIPELINE_COUNT; i++) {
			if (sdp->pipelines[i] != VK_NULL_HANDLE) {
				vk->vkDestroyPipeline(vk->device, sdp->pipelines[i], NULL);
			}
		}
		if (sdp->pipeline_layout != VK_NULL_HANDLE) {
			vk->vkDestroyPipelineLayout(vk->device, sdp->pipeline_layout, NULL);
		}
		if (sdp->desc_layout != VK_NULL_HANDLE) {
			vk->vkDestroyDescriptorSetLayout(vk->device, sdp->desc_layout, NULL);
		}
		if (sdp->render_pass != VK_NULL_HANDLE) {
			vk->vkDestroyRenderPass(vk->device, sdp->render_pass, NULL);
		}
		if (sdp->render_pass_preserve != VK_NULL_HANDLE) {
			vk->vkDestroyRenderPass(vk->device, sdp->render_pass_preserve, NULL);
		}
	}

	sim_display_webcam_tracking_release(&sdp->webcam_ref);
	free(sdp);
}


/*
 * sim_display passes per-pixel alpha through its output stage to the
 * framebuffer (anaglyph / SBS / blend shaders sample atlas alpha and write
 * it to the target). No chroma-key trick needed — declare alpha-native via
 * the vtable so callers can route transparency requests directly.
 */
static bool
sim_dp_is_alpha_native(struct xrt_display_processor *xdp)
{
	(void)xdp;
	return true;
}

/*
 * #1484 / ADR-021 — the in-repo, hardware-free proof that the VK compositor's
 * per-frame atlas-encoding declaration reaches a DP at all.
 *
 * Unlike the D3D11 twin this VK DP has NO conversion knob: its pipelines sample
 * the atlas and write the result through, so it cannot honour a LINEAR atlas by
 * encoding on output. It therefore records the declaration and logs it rather
 * than acting on it — which is exactly what makes it a usable test double for
 * the runtime half, while a real weaver (Leia Linux) consumes the same slot to
 * drive `srWeaverSetShaderSRGBConversion`.
 *
 * Logged on CHANGE only — process_atlas is a per-frame path and the runtime
 * asserts this before every one of them.
 */
static void
sim_dp_set_atlas_encoding(struct xrt_display_processor *xdp, enum xrt_atlas_encoding atlas_encoding)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (sdp->atlas_encoding_declared && sdp->atlas_encoding == atlas_encoding) {
		return;
	}
	U_LOG_W("SIM DP (VK) #1484: runtime declared atlas encoding %s (was %s)",
	        atlas_encoding == XRT_ATLAS_ENCODING_LINEAR ? "LINEAR" : "ENCODED",
	        !sdp->atlas_encoding_declared                      ? "undeclared"
	        : sdp->atlas_encoding == XRT_ATLAS_ENCODING_LINEAR ? "LINEAR"
	                                                           : "ENCODED");
	sdp->atlas_encoding = atlas_encoding;
	sdp->atlas_encoding_declared = true;
}

/*
 * ADR-021 §3 — the handoff encoding this DP actually accepts. ENCODED only: see
 * set_atlas_encoding above, this DP has no output-encode stage. Filling the
 * slot is documentation rather than behaviour (NULL already means ENCODED, and
 * no VK-side caller queries it today — only the D3D11 service does), but an
 * explicit ENCODED is what stops the next reader assuming the VK twin matches
 * the D3D11 one, which declares EITHER because it really does encode.
 */
static enum xrt_dp_color_capability
sim_dp_get_handoff_color_capability(struct xrt_display_processor *xdp)
{
	(void)xdp;
	return XRT_DP_COLOR_ENCODED;
}

// #491 part 3 — store the runtime's flattened 2D-under backdrop for the next
// process_atlas. sim_display is a test double (no captured desktop), so it
// records the handoff rather than compositing pixels; the one-shot WARN proves
// the runtime → DP set_background_2d wiring works without Leia hardware.
static void
sim_dp_set_background_2d(struct xrt_display_processor *xdp,
                         VkImageView background_view,
                         uint32_t width,
                         uint32_t height)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	sdp->bg_view = background_view;
	sdp->bg_w = width;
	sdp->bg_h = height;
	if (background_view != VK_NULL_HANDLE) {
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("sim_display #491 part3: received 2D-under backdrop %ux%u via set_background_2d "
			        "(test double — handoff recorded, not composited)",
			        width, height);
		}
	}
}


/*
 *
 * #224 / ADR-027 local 2D/3D zones — Vulkan port of the D3D11 test double.
 *
 * Change-gated log lines proving the runtime publishes the right wish at the
 * right screen anchor (CI-greppable), without faking panel behavior.
 * SIM_DISPLAY_ZONE_DUMP is LOG-ONLY on this variant: a CPU readback of the
 * published VkImageView would need a oneshot command buffer + staging buffer
 * the VK test double doesn't carry (it only records into the compositor's
 * cmd buffer) — the D3D11 and GL variants provide the real content dumps.
 *
 */

static bool
sim_dp_get_local_zone_caps(struct xrt_display_processor *xdp, struct xrt_dp_local_zone_caps *out_caps)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (out_caps == NULL || out_caps->struct_size < XRT_DP_LOCAL_ZONE_CAPS_SIZE_V1) {
		// V1 floor only — see the D3D11 variant for the append rationale.
		return false;
	}
	SIM_ZONE_FILL_CAPS(out_caps, &sdp->zone_cfg);
	return true;
}

static bool
sim_dp_publish_local_zone_mask(struct xrt_display_processor *xdp,
                               VkImageView mask_view,
                               uint32_t mask_width,
                               uint32_t mask_height,
                               int32_t screen_x,
                               int32_t screen_y,
                               uint32_t screen_w,
                               uint32_t screen_h,
                               uint64_t seq)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (mask_view == (VkImageView)0 || mask_width == 0 || mask_height == 0) {
		return false;
	}

	// Change-gated geometry log (seq ticks every frame — not a change).
	bool geo_changed = !sdp->zone_active || screen_x != sdp->zone_last_x || screen_y != sdp->zone_last_y ||
	                   screen_w != sdp->zone_last_w || screen_h != sdp->zone_last_h ||
	                   mask_width != sdp->zone_last_mask_w || mask_height != sdp->zone_last_mask_h;
	if (geo_changed) {
		U_LOG_W("SIM ZONE PUBLISH (VK): mask=%ux%u screen=(%d,%d %ux%u) grid=%ux%u seq=%llu", mask_width,
		        mask_height, screen_x, screen_y, screen_w, screen_h, sdp->zone_cfg.grid_w, sdp->zone_cfg.grid_h,
		        (unsigned long long)seq);
		if (sdp->zone_cfg.dump) {
			static bool dump_noted = false;
			if (!dump_noted) {
				dump_noted = true;
				U_LOG_W("SIM ZONE DUMP (VK): log-only on this variant (no oneshot readback path) — "
				        "use the D3D11 or GL variant for content dumps");
			}
		}
	}
	sdp->zone_active = true;
	sdp->zone_last_x = screen_x;
	sdp->zone_last_y = screen_y;
	sdp->zone_last_w = screen_w;
	sdp->zone_last_h = screen_h;
	sdp->zone_last_mask_w = mask_width;
	sdp->zone_last_mask_h = mask_height;
	sdp->zone_last_seq = seq;
	return true;
}

/*!
 * #1588 / #1609 — the test double's phase lattice.
 *
 * A real vendor weaver snaps a window origin onto the lens lattice and never
 * publishes what that lattice is; sim_display has one it CAN state:
 * SIM_DISPLAY_INTERLACE_PERIOD, the stripe width its interlaced output draws
 * with. Phase is preserved when the displacement from @p origin_x is a whole
 * number of stripes, so that is what this snaps to — horizontally only, as a
 * vertical lenticular's phase does not depend on y.
 *
 * With the default period of 1 every position is phase-correct and this is the
 * identity, which is exactly what a test double should be until asked
 * otherwise. Set SIM_DISPLAY_INTERLACE_PERIOD=8 to exercise the runtime's
 * reachable-lattice search and the Wayland post-drop move without hardware.
 */
static bool
sim_dp_snap_window_rect(struct xrt_display_processor_vk *xdp,
                        int32_t origin_x,
                        int32_t origin_y,
                        int32_t target_x,
                        int32_t target_y,
                        int32_t *out_x,
                        int32_t *out_y)
{
	struct sim_display_processor *sdp = (struct sim_display_processor *)xdp;
	if (out_x == NULL || out_y == NULL) {
		return false;
	}
	const int32_t period = sdp->interlace_period_px > 0 ? sdp->interlace_period_px : 1;
	const int32_t dx = target_x - origin_x;
	// Round to the nearest whole number of stripes, halves away from zero.
	const int32_t n = dx >= 0 ? (dx + period / 2) / period : -((-dx + period / 2) / period);
	*out_x = origin_x + n * period;
	*out_y = target_y;
	return true;
}

/*!
 * Lazy transparency test double (xrt_display_processor_vk::set_transparency_active).
 *
 * sim_display has no desktop capture or alpha-gate to idle, so this only
 * reports the runtime's transitions — which is what makes the runtime half of
 * lazy transparency (the per-frame alpha probe and its debounce) observable
 * without vendor hardware: run a transparency-capable app, flip its content
 * between opaque and transparent, and watch these lines.
 */
static void
sim_dp_set_transparency_active(struct xrt_display_processor_vk *xdp, bool active)
{
	struct sim_display_processor *sdp = (struct sim_display_processor *)xdp;
	if (sdp->transparency_active_known && sdp->transparency_active == active) {
		return;
	}
	sdp->transparency_active_known = true;
	sdp->transparency_active = active;
	U_LOG_W("SIM TRANSPARENCY %s (lazy transparency test double: a vendor DP would %s its desktop capture)",
	        active ? "ACTIVE" : "IDLE", active ? "start" : "stop");
}

/*!
 * xrt_display_processor_vk::set_transparent_background (#2121). sim_display
 * composes nothing under the weave (the platform compositor shows the desktop
 * through its alpha), so @p client_presents changes nothing here; the flag
 * clears the target to alpha 0 and switches the anaglyph to the overlap alpha.
 */
static void
sim_dp_set_transparent_background(struct xrt_display_processor_vk *xdp, bool enabled, bool client_presents)
{
	(void)client_presents;
	struct sim_display_processor *sdp = (struct sim_display_processor *)xdp;
	if (sdp->transparent_bg == enabled) {
		return;
	}
	sdp->transparent_bg = enabled;
	U_LOG_W("SIM TRANSPARENT BACKGROUND %s (anaglyph alpha = %s of the views)", enabled ? "ON" : "OFF",
	        enabled ? "overlap" : "union");
}

static bool
sim_dp_clear_local_zone_mask(struct xrt_display_processor *xdp)
{
	struct sim_display_processor *sdp = sim_display_processor(xdp);
	if (sdp->zone_active) {
		U_LOG_W("SIM ZONE CLEAR (VK): client contribution withdrawn (last seq=%llu)",
		        (unsigned long long)sdp->zone_last_seq);
	}
	sdp->zone_active = false;
	return true;
}


/*
 *
 * Exported creation function.
 *
 */

/*!
 * Seed the per-instance screen from a binding (multi-screen M2). Physical size
 * from the EDID mm, else the process-wide panel's (the SIM_DISPLAY_* env /
 * default); pixels from the device mode, else the desktop size; origin = the
 * screen's desktop origin.
 */
static void
sim_dp_bind_screen(struct sim_display_processor *sdp, const struct xrt_screen_binding *b)
{
	if (b == NULL || b->struct_size < offsetof(struct xrt_screen_binding, desktop_scale)) {
		return;
	}
	float def_w_m = 0.0f, def_h_m = 0.0f;
	uint32_t def_px_w = 0, def_px_h = 0;
	sim_display_get_panel_metrics(&def_w_m, &def_h_m, &def_px_w, &def_px_h);

	sdp->screen_bound = true;
	sdp->last_atlas_views = 2;
	sdp->screen_monitor_id = b->monitor_id;
	sdp->screen_left = b->desktop_left;
	sdp->screen_top = b->desktop_top;
	sdp->screen_px_w = b->native_pixel_width != 0 ? b->native_pixel_width : b->desktop_width;
	sdp->screen_px_h = b->native_pixel_height != 0 ? b->native_pixel_height : b->desktop_height;
	if (sdp->screen_px_w == 0 || sdp->screen_px_h == 0) {
		sdp->screen_px_w = def_px_w;
		sdp->screen_px_h = def_px_h;
	}
	if (b->physical_width_mm != 0 && b->physical_height_mm != 0) {
		sdp->screen_w_m = (float)b->physical_width_mm / 1000.0f;
		sdp->screen_h_m = (float)b->physical_height_mm / 1000.0f;
	} else {
		sdp->screen_w_m = def_w_m;
		sdp->screen_h_m = def_h_m;
	}
}

static xrt_result_t
sim_display_processor_create_impl(enum sim_display_output_mode mode,
                                  struct vk_bundle *vk,
                                  int32_t target_format,
                                  const struct xrt_screen_binding *binding,
                                  struct xrt_display_processor **out_xdp)
{
	if (out_xdp == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	struct sim_display_processor *sdp = calloc(1, sizeof(*sdp));
	if (sdp == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	sim_dp_bind_screen(sdp, binding);

	// ADR-020 rule 1: advertise the vtable size so the runtime knows which
	// slots this plug-in actually built (calloc already zeroed reserved_0).
	// ADR-020: advertise the VK variant's size — this DP fills base slots plus
	// the vk snap_window_rect, set_transparent_background and
	// set_transparency_active below; every other vk
	// slot stays NULL (calloc),
	// and the runtime's wrappers check both the size and the pointer.
	sdp->base_vk.base.struct_size = (uint32_t)sizeof(struct xrt_display_processor_vk);
	sdp->base_vk.snap_window_rect = sim_dp_snap_window_rect; // #1588 / #1609
	sdp->base_vk.set_transparent_background = sim_dp_set_transparent_background; // #2121
	sdp->base_vk.set_transparency_active = sim_dp_set_transparency_active; // lazy transparency
	sdp->base_vk.set_present_origin = sim_dp_set_present_origin;           // ADR-033 / multi-screen M2
	sdp->base_vk.get_scanout_caps = sim_dp_get_scanout_caps;               // multi-screen M2 1:1 gate
	sdp->base_vk.get_eye_positions_at = sim_dp_get_eye_positions_at;       // N6 Part 1 (#2144)
	sdp->base_vk.set_output_entry = sim_dp_set_output_entry;               // ADR-047 Amendment 10
	sdp->entry_kind = -1;
	sdp->base_vk.base.destroy = sim_dp_destroy;
	sdp->base_vk.base.get_render_pass = sim_dp_get_render_pass;
	sdp->base_vk.base.get_predicted_eye_positions = sim_dp_get_predicted_eye_positions;
	sdp->base_vk.base.get_display_dimensions = sim_dp_get_display_dimensions; // #856
	sdp->base_vk.base.get_display_pixel_info = sim_dp_get_display_pixel_info; // #856
	sdp->base_vk.base.is_alpha_native = sim_dp_is_alpha_native;
	sdp->base_vk.base.set_background_2d = sim_dp_set_background_2d;                       // #491 part 3
	sdp->base_vk.base.get_handoff_color_capability = sim_dp_get_handoff_color_capability; // #1484 / ADR-021
	sdp->base_vk.base.set_atlas_encoding = sim_dp_set_atlas_encoding;                     // #1484 / ADR-021
	sdp->base_vk.base.get_local_zone_caps = sim_dp_get_local_zone_caps;                   // #224 / ADR-027
	sdp->base_vk.base.publish_local_zone_mask = sim_dp_publish_local_zone_mask;           // #224 / ADR-027
	sdp->base_vk.base.clear_local_zone_mask = sim_dp_clear_local_zone_mask;               // #224 / ADR-027

	// Fake switchable lens: off by default (the slots stay NULL = mode-neutral).
	sdp->fake_lens_3d = true;
	if (debug_get_bool_option_sim_display_fake_lens()) {
		sdp->base_vk.base.request_display_mode = sim_dp_request_display_mode;
		sdp->base_vk.base.get_hardware_3d_state = sim_dp_get_hardware_3d_state;
		U_LOG_W("sim_display: SIM_DISPLAY_FAKE_LENS — this DP (%p) reports a switchable lens", (void *)sdp);
		long delay_ms = debug_get_num_option_sim_display_lens_delay_ms();
		delay_ms = delay_ms < 0 ? 0 : (delay_ms > 5000 ? 5000 : delay_ms);
		if (delay_ms > 0) {
			sdp->fake_lens_delay_ns = (int64_t)delay_ms * U_TIME_1MS_IN_NS;
			sdp->fake_lens_target_3d = true;
			// A lens that takes no area mask: the runtime votes to it instead.
			sdp->base_vk.base.get_local_zone_caps = NULL;
			sdp->base_vk.base.publish_local_zone_mask = NULL;
			sdp->base_vk.base.clear_local_zone_mask = NULL;
			U_LOG_W(
			    "sim_display: the fake lens follows its requests %ld ms late and takes no area mask "
			    "(LENS_DELAY_MS)",
			    delay_ms);
		}
	}

	// #224 / ADR-027 zone test double config (shared parser).
	sim_zone_config_from_env(&sdp->zone_cfg, "VK");

	// Nominal viewer parameters (same defaults as sim_display_hmd_create)
	sdp->ipd_m = 0.06f;
	sdp->nominal_x_m = 0.0f;
	sdp->nominal_y_m = 0.1f;
	sdp->nominal_z_m = debug_get_float_option_sim_display_nominal_z_m();

	// #817: interlace stripe width; clamped to >= 1 so a bad value can never
	// divide by zero in the shader.
	sdp->interlace_period_px = (int32_t)debug_get_num_option_sim_display_interlace_period();
	if (sdp->interlace_period_px < 1) {
		sdp->interlace_period_px = 1;
	}

	if (vk == NULL) {
		U_LOG_E("sim_display: Vulkan bundle required for display processor");
		free(sdp);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	sdp->vk = vk;
	sdp->base_vk.base.process_atlas = sim_dp_process_atlas;

	if (!create_pipeline_resources(sdp, target_format)) {
		U_LOG_E("sim_display: Failed to create pipeline resources");
		sim_dp_destroy(&sdp->base_vk.base);
		return XRT_ERROR_VULKAN;
	}

	// Set the initial output mode (atomic global read by process_atlas each
	// frame). The output mode is SESSION state — one atlas, one rendering
	// mode, switched by V / 0 / 1 — so a segment DP follows it rather
	// than carrying its own (multi-screen M2).
	sim_display_set_output_mode(mode);

	U_LOG_W("Created sim display processor (all %d pipelines), initial mode: %s", SIM_DP_PIPELINE_COUNT,
	        mode == SIM_DISPLAY_OUTPUT_SBS           ? "SBS" :
	        mode == SIM_DISPLAY_OUTPUT_ANAGLYPH       ? "Anaglyph" :
	        mode == SIM_DISPLAY_OUTPUT_SQUEEZED_SBS   ? "Squeezed SBS" :
	        mode == SIM_DISPLAY_OUTPUT_QUAD            ? "Quad" :
	        mode == SIM_DISPLAY_OUTPUT_INTERLACED      ? "Interlaced" :
	        mode == SIM_DISPLAY_OUTPUT_PASSTHROUGH     ? "Passthrough" : "Blend");

	if (sdp->screen_bound) {
		U_LOG_W("sim_display: segment DP %p for screen 0x%016llx — %ux%u px, %.3f x %.3f m, desktop origin (%d, %d)",
		        (void *)sdp, (unsigned long long)sdp->screen_monitor_id, sdp->screen_px_w, sdp->screen_px_h,
		        (double)sdp->screen_w_m, (double)sdp->screen_h_m, sdp->screen_left, sdp->screen_top);
	}

	*out_xdp = &sdp->base_vk.base;
	return XRT_SUCCESS;
}

xrt_result_t
sim_display_processor_create(enum sim_display_output_mode mode,
                             struct vk_bundle *vk,
                             int32_t target_format,
                             struct xrt_display_processor **out_xdp)
{
	return sim_display_processor_create_impl(mode, vk, target_format, NULL, out_xdp);
}


/*
 *
 * Factory function — matches xrt_dp_factory_vk_fn_t signature.
 *
 */

xrt_result_t
sim_display_dp_factory_vk(void *vk_bundle_ptr,
                          void *vk_cmd_pool,
                          void *window_handle,
                          int32_t target_format,
                          struct xrt_display_processor **out_xdp)
{
	(void)vk_cmd_pool;
	(void)window_handle;

	struct vk_bundle *vk = (struct vk_bundle *)vk_bundle_ptr;
	enum sim_display_output_mode mode = sim_display_get_output_mode();

	return sim_display_processor_create(mode, vk, target_format, out_xdp);
}

xrt_result_t
sim_display_dp_factory_vk_for_screen(struct xrt_plugin_instance *inst,
                                     void *vk_bundle_ptr,
                                     void *vk_cmd_pool,
                                     void *window_handle,
                                     int32_t target_format,
                                     const struct xrt_screen_binding *binding,
                                     struct xrt_display_processor **out_xdp)
{
	(void)inst;
	(void)vk_cmd_pool;
	(void)window_handle;
	if (binding == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	struct vk_bundle *vk = (struct vk_bundle *)vk_bundle_ptr;
	// The CURRENT session mode: creating a segment DP must not reset what the
	// user switched to (create() republishes the mode it is given).
	return sim_display_processor_create_impl(sim_display_get_output_mode(), vk, target_format, binding, out_xdp);
}
