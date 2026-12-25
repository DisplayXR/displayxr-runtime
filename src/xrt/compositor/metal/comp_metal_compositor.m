// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native Metal compositor implementation.
 *
 * Mirrors the D3D11 native compositor but uses Metal instead:
 * - Creates Metal textures as swapchain images
 * - Renders layers into atlas texture using Metal shaders
 * - Presents to CAMetalLayer via drawable
 * - Optionally processes through display processor (LeiaSR weaver)
 *
 * @author David Fattal
 * @ingroup comp_metal
 */

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CABase.h> // CACurrentMediaTime (present feedback)
#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>

#include "comp_metal_compositor.h"
#include "comp_metal_segments.h" // multi-screen on macOS
#include "comp_metal_placement.h" // runtime-owned window placement (ADR-050)
#include "comp_metal_desktop_bg.h" // live desktop behind a transparent window (#2264)
#include "comp_metal_alpha_probe.h" // lazy transparency (#2264)
#include "comp_metal_bg_preview.h" // rear depth budget source (#2264)
#include "comp_metal_present_timing.h" // #206 on macOS: host time -> monotonic, refresh rate
#include "util/comp_rear_budget.h" // XR_DXR_depth_budget runner
#include "util/comp_weave_present_feedback.h" // #206: present times -> weave->scanout horizon

#include "util/comp_cursor_look.h"
#include "util/comp_layer_accum.h"
// #1581 quad layers: the shared per-view camera (#1580) and the N-view
// LEFT/RIGHT eye-visibility rule.
#include "util/comp_layer_view_camera.h"
#include "util/comp_render_helpers.h"
// #1513 - the shared acquire/wait/release bookkeeping and the static-image
// count rule, identical to the vk_native and OpenGL compositors.
#include "util/comp_swapchain_ring.h"

#include "xrt/xrt_handles.h"
#include "xrt/xrt_config_build.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_display_processor_metal.h"
#include "xrt/xrt_system.h"

#include "util/u_rendering_modes.h"
#include "util/u_logging.h"
#include "util/u_window_visibility.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "os/os_time.h"
#include "util/u_eye_history.h" // N6 Part 1 (#2144): eyes sampled at a target time
#include "os/os_threading.h"

#include "math/m_api.h"
#include "util/u_hud.h"
#include "util/u_tiling.h"
#include "util/u_canvas.h"
#include "util/u_capture_intent.h"
#include "util/u_color_encoding.h"
#include "util/u_image_capture.h"
#include <displayxr_mcp/mcp_capture.h>

// STB_IMAGE_WRITE_STATIC scopes all stbi_write_* to this TU so linking
// alongside other compositors that also implement stb doesn't produce
// duplicate symbols. STB_IMAGE_WRITE_IMPLEMENTATION still forces the
// single-header definitions to emit here.
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty_interface.h"
#endif

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 *
 * Metal swapchain image structure
 *
 */

//! Sized off the shared ring so the texture array and the bookkeeping cannot
//! disagree about how many images a swapchain can hold (#1513).
#define METAL_SWAPCHAIN_MAX_IMAGES COMP_SWAPCHAIN_MAX_IMAGES

struct comp_metal_swapchain
{
	struct xrt_swapchain_native base;

	id<MTLTexture> images[METAL_SWAPCHAIN_MAX_IMAGES];

	//! IOSurface backing each swapchain image (for cross-API sharing).
	IOSurfaceRef iosurfaces[METAL_SWAPCHAIN_MAX_IMAGES];

	uint32_t image_count;
	struct xrt_swapchain_create_info info;

	//! Per-image acquire/wait/release state. See util/comp_swapchain_ring.h.
	struct comp_swapchain_ring ring;
};

/*
 *
 * Zone-mask state (XR_DXR_local_3d_zone, #439 Phase 3)
 *
 */

/*!
 * Compositor-side state for one authored 2D/3D zone mask.
 *
 * Tier 1/2 author into the CPU-canonical @p author_bytes; submit uploads
 * the bytes into @p tex (replaceRegion — Shared storage, sticky
 * last-submit-wins). There is no Tier-3 authoring render target on Metal.
 */
struct comp_metal_zone_mask
{
	id<MTLTexture> tex;    //!< R8Unorm, the staged (submitted) mask content
	uint8_t *author_bytes; //!< CPU authoring buffer, w*h, M in [0,255]
	uint32_t w;            //!< Mask width in client-window pixels
	uint32_t h;            //!< Mask height in client-window pixels
	bool submitted;        //!< True once submitted at least once
};

/*!
 * #206 on macOS: the weave->scanout horizon from measured present times.
 *
 * Each weave is recorded (sequence number -> weave start) in @ref pf before
 * its drawable is presented; the drawable's presented handler reports when it
 * reached the screen, and util/comp_weave_present_feedback.h (the predictor
 * the Windows service and the Android engine use) turns those reports into the
 * horizon handed to the DP's set_predicted_scanout slot for the next weave.
 *
 * Heap-allocated and reference-counted because a presented handler can run
 * after the compositor is gone (Metal calls it on its own thread whenever the
 * frame lands, or with presentedTime 0 when it never does): the compositor
 * holds one reference, every registered handler one more, and the last
 * release frees it. @ref lock guards @ref pf (handler thread vs. the commit
 * thread); the other fields belong to the commit thread.
 */
struct metal_present_feedback
{
	atomic_int refs;
	struct os_mutex lock;
	struct comp_weave_pf pf; //!< under lock

	// Commit thread only.
	uint64_t seq;              //!< last weave recorded (the "fence value"), 0 = none
	uint64_t last_horizon_ns;  //!< last horizon handed to the DP, 0 = none
	uint64_t last_log_ns;      //!< last once-a-second summary
	uint64_t weaves_since_log; //!< weaves recorded since that summary
	uint64_t handed_since_log; //!< ...of which a horizon was handed over
	int mode;                  //!< 0 median, 1 grid (default), 2 queue — as the Windows service
	bool first_logged;         //!< "horizon engaged" lifecycle line written
	bool bad_logged;           //!< "every horizon out of bounds" written for this episode
};

/*!
 * The screen the window is on, as the commit thread may read it. AppKit
 * (NSView.window, NSWindow.screen, NSScreen.deviceDescription) is main-thread
 * only, so a block queued on the main queue at most once a second fills these
 * atomics; the commit thread only calls the thread-safe CGDisplay* functions on
 * the cached display ID. Reference-counted like @ref metal_present_feedback: a
 * queued block holds its own reference and may run after the compositor is
 * gone (it then touches only this box and the view / window it retained).
 */
struct metal_screen_cache
{
	atomic_int refs;
	_Atomic uint32_t display_id; //!< CGDirectDisplayID of the window's screen, 0 = unknown
	_Atomic uint32_t max_fps;    //!< NSScreen.maximumFramesPerSecond, 0 = unknown
	atomic_bool in_flight;       //!< a refresh block is queued on main
};

/*
 *
 * Metal compositor structure
 *
 */

struct comp_metal_compositor
{
	//! Base type - must be first!
	struct xrt_compositor_native base;

	//! The device we are rendering for.
	struct xrt_device *xdev;

	//! Metal device (obtained from command queue).
	id<MTLDevice> device;

	//! Metal command queue (from app's graphics binding).
	id<MTLCommandQueue> command_queue;

	//! CAMetalLayer for presentation.
	CAMetalLayer *metal_layer;

	//! Times metal_sync_layer_scale found the layer at the wrong scale.
	uint32_t layer_scale_fixes;

	//! Render pipeline for atlas layer compositing.
	id<MTLRenderPipelineState> projection_pipeline;

	//! Blended variants of the PROJECTION shaders: the same pass with
	//! premultiplied / straight "over" blending instead of blending off.
	//! Used by XR_DXR_display_zones (ADR-027 — overlapping zones composite in
	//! layer-list order instead of overwriting) and, since #1621, by any
	//! projection layer that is NOT the tile's base blit and carries
	//! SOURCE_ALPHA_BIT. Mirrors D3D11's blend_premul / blend_alpha pair.
	id<MTLRenderPipelineState> proj_premult_pipeline;
	id<MTLRenderPipelineState> proj_straight_pipeline;

	//! #1581 XrCompositionLayerQuad, one pipeline per @ref
	//! comp_layer_blend_mode: premultiplied (SOURCE_ALPHA_BIT alone),
	//! straight (SOURCE_ALPHA_BIT + UNPREMULTIPLIED_ALPHA_BIT), and blending
	//! OFF for REPLACE / OPAQUE_COVER (no source-alpha bit — the alpha-of-one
	//! comes from the shader, see comp_layer_blend_fold_opaque_cover).
	id<MTLRenderPipelineState> quad_straight_pipeline;
	id<MTLRenderPipelineState> quad_premult_pipeline;
	id<MTLRenderPipelineState> quad_opaque_pipeline;

	//! Render pipeline for fullscreen blit (atlas→target passthrough).
	id<MTLRenderPipelineState> blit_pipeline;

	/*!
	 * ADR-044 / #1589 / #1610 — the format-honest compose target.
	 *
	 * The atlas stays `BGRA8Unorm` holding ENCODED bytes (what the DP, the
	 * captures and the crop copy read). It is created with
	 * `MTLTextureUsagePixelFormatView`, and @ref atlas_srgb_view is its
	 * `BGRA8Unorm_sRGB` view: a frame that owes an encode or a blend renders
	 * THROUGH that view, so the hardware decodes on read-for-blend, blends
	 * in linear light and encodes on write. The view aliases the atlas's
	 * own storage, so the "raw copy to the atlas" other backends need is
	 * the identity here — the DP reads the very bytes the encode wrote,
	 * through the UNORM atlas, with no conversion in between.
	 *
	 * Each atlas pipeline has a twin whose colour attachment is
	 * `BGRA8Unorm_sRGB` (a pipeline's attachment format must match the
	 * texture it renders into). nil under DXR_COLOR_LEGACY_UNORM_ENCODED.
	 */
	id<MTLTexture> atlas_srgb_view;
	struct
	{
		id<MTLRenderPipelineState> projection;
		id<MTLRenderPipelineState> proj_premult;
		id<MTLRenderPipelineState> proj_straight;
		id<MTLRenderPipelineState> quad_straight;
		id<MTLRenderPipelineState> quad_premult;
		id<MTLRenderPipelineState> quad_opaque;
		id<MTLRenderPipelineState> local2d_premult;
		id<MTLRenderPipelineState> local2d_unpremult;
	} srgb_pipes;

	//! One-shot "the compose target engaged" WARN (#1610 evidence line).
	bool compose_target_logged;

	//! Last atlas encoding declared to the primary DP (-1 = never).
	int dp_atlas_encoding_latched;

	//! Sampler state for texture sampling.
	id<MTLSamplerState> sampler_linear;

	//! Depth stencil state.
	id<MTLDepthStencilState> depth_stencil_state;

	//! Depth disabled (always pass, no write) — zone draws, like D3D11's
	//! zone branch, must not depth-reject a later overlapping zone.
	id<MTLDepthStencilState> depth_stencil_state_disabled;

	//! Atlas texture (tile_columns * view_width × tile_rows * view_height).
	id<MTLTexture> atlas_texture;

	//! Depth texture matching atlas texture.
	id<MTLTexture> depth_texture;

	//! Accumulated layers for the current frame.
	struct comp_layer_accum layer_accum;

	//! Per-eye view width.
	uint32_t view_width;

	//! Per-eye view height.
	uint32_t view_height;

	//! Number of tile columns in the atlas (default 2 for stereo).
	uint32_t tile_columns;

	//! Number of tile rows in the atlas (default 1 for stereo).
	uint32_t tile_rows;

	//! Atlas texture width (worst-case, fixed at init).
	uint32_t atlas_width;

	//! Atlas texture height (worst-case, fixed at init).
	uint32_t atlas_height;

	//! Retina backing scale factor.
	float backing_scale;

	//! Window (either from app or self-created).
	NSWindow *window;

	//! View containing the CAMetalLayer.
	NSView *view;

	//! True if we created the window ourselves.
	bool owns_window;

	//! True if running in offscreen mode (hidden window, no visible UI).
	bool offscreen;

	/*!
	 * #2671: the window is hidden (minimized, on another Space, its app
	 * hidden, or fully covered), latched by @ref visibility's transition
	 * callback (its thread, plain write). The DP is then asked for 2D
	 * whatever @ref hardware_display_3d says; the frame is still woven.
	 */
	bool window_hidden;
	//! #2671: low-rate visibility tracker for the window (NULL = always visible).
	struct u_window_visibility *visibility;

	//! True if XR_DXR_cocoa_window_binding requested transparent background.
	//! Drives atlas clear color (alpha=0 vs alpha=1) so per-pixel alpha from
	//! projection layers reaches the CAMetalLayer + desktop composite.
	bool transparent_background;

	//! True if swapchain content comes from GL (needs Y-flip on sample).
	bool source_is_gl;

	//! App-provided IOSurface for shared texture output (retained, may be NULL).
	IOSurfaceRef shared_iosurface;

	//! Metal texture wrapping the shared IOSurface (render target).
	id<MTLTexture> shared_texture;

	//! Generic Metal display processor.
	struct xrt_display_processor_metal *display_processor;
	/*!
	 * N6 Part 1 (#2144): every eye answer this compositor gets from its DP
	 * (the post-process_atlas cache, the HUD, xrLocateViews) is pushed here.
	 * It is read (at the target, clamped — never
	 * extrapolated) only when the DP's own target-time slot fails; a DP
	 * without the slot keeps its "latest" answer unchanged.
	 */
	struct u_eye_history eye_hist;

	//! Intermediate texture at content dims for DP input (crop from atlas).
	id<MTLTexture> dp_input_texture;
	uint32_t dp_input_width;   //!< Current dp_input_texture width (0 = not allocated)
	uint32_t dp_input_height;  //!< Current dp_input_texture height

	//! True when display is in 3D mode (weaver active). False = 2D passthrough.
	bool hardware_display_3d;

	//! True if app is legacy (no XR_DXR_display_info) — gates 0/1 key mode selection.
	bool legacy_app_tile_scaling;

	//! #1499 / ADR-065: the most views this session can fill, for the V / 0 / 1 key
	//! paths (comp_*_compositor_set_mode_fill_views); 0 = no limit.
	uint32_t mode_fill_views;

	//! System devices (for qwerty driver keyboard input).
	struct xrt_system_devices *xsysd;

	//! Current frame ID.
	int64_t frame_id;

	//! Display refresh rate in Hz: the rate of the screen the window is on,
	//! re-read once a second (metal_update_refresh_rate); 60 until read.
	//! Written and read under @ref mutex.
	float display_refresh_rate;
	//! Last time the refresh rate was read (commit thread).
	uint64_t refresh_checked_ns;
	//! The window's screen, read on the main thread (metal_update_refresh_rate).
	struct metal_screen_cache *screen_cache;

	//! #206 on macOS: present feedback -> the DP's predicted scanout. NULL when
	//! switched off (DXR_WEAVE_PRESENT_FEEDBACK=0) or not applicable
	//! (headless / shared IOSurface: nothing is presented).
	struct metal_present_feedback *present_fb;

	//! Time of the last predicted display time.
	uint64_t last_display_time_ns;

	//! HUD overlay (shared u_hud system).
	struct u_hud *hud;

	//! HUD texture for GPU upload.
	id<MTLTexture> hud_texture;

	//! Render pipeline for HUD blit with alpha blending.
	id<MTLRenderPipelineState> hud_blit_pipeline;

	//! Last frame timestamp for FPS/frame time.
	uint64_t last_frame_ns;

	//! Smoothed frame time in ms.
	float smoothed_frame_time_ms;

	//! System compositor info (for display dimensions, nominal viewer).
	const struct xrt_system_compositor_info *sys_info;

	//! #1581 — the DP's last valid predicted eye positions, cached AFTER
	//! process_atlas (which updates the weaver's eye tracker) the way the GL
	//! compositor does. The per-view camera helper needs an eye position
	//! during layer composition, which runs before the next process_atlas.
	struct xrt_eye_positions cached_eye_pos;
	bool have_cached_eye_pos;

	/*
	 * XR_DXR_local_3d_zone consumer state (#439 Phase 3).
	 */

	//! The active (submitted) explicit zone mask, or NULL. Owned by the
	//! oxr handle via the zone_mask_* entry points; this is a borrow.
	struct comp_metal_zone_mask *zone_mask_active;

	//! Runtime-owned implicit mask rasterized from the frame's Local2D
	//! layer rects (M=0 inside, M=1 elsewhere) when no explicit mask.
	id<MTLTexture> implicit_mask_tex;
	uint8_t *implicit_mask_bytes;       //!< CPU raster buffer (w*h)
	uint32_t implicit_mask_w;           //!< Current implicit mask width
	uint32_t implicit_mask_h;           //!< Current implicit mask height
	struct xrt_rect implicit_rects[XRT_MAX_LAYERS]; //!< Rect cache for change detection
	uint32_t implicit_rect_count;       //!< Number of cached rects (0 = none rasterized)

	//! Window-sized 2D scratch the Local2D layers flatten into (the `twod`
	//! input of the masked composite) + the weave snapshot it lerps against.
	id<MTLTexture> local2d_scratch;
	id<MTLTexture> weave_scratch;
	//! `BGRA8Unorm_sRGB` view of @ref local2d_scratch — the Local2D flatten
	//! renders through it (linear blend, encode on write); every reader
	//! samples the UNORM scratch and so still sees ENCODED bytes (#1795).
	id<MTLTexture> local2d_scratch_srgb;
	uint32_t composite_w;               //!< Current scratch width (0 = not allocated)
	uint32_t composite_h;               //!< Current scratch height

	//! #491 part 3 — the flattened 2D-UNDER backdrop (Local2D layers before the
	//! projection in list order), handed to the DP via set_background_2d so it
	//! composites `backdrop over captured-desktop` under the 3D weave.
	id<MTLTexture> backdrop_scratch;
	id<MTLTexture> backdrop_scratch_srgb; //!< its `_sRGB` view (#1795, as local2d_scratch_srgb)
	uint32_t backdrop_w;                //!< Current backdrop scratch width (0 = none)
	uint32_t backdrop_h;

	//! #2264 — the live desktop behind the window, for a transparent session
	//! on a DP that cannot present alpha (it weaves the app OVER this, then
	//! alpha-gates). NULL unless eligible (@ref metal_desktop_bg_init).
	struct comp_metal_desktop_bg *desktop_bg;
	//! Lazy transparency: is the content actually transparent right now?
	//! Read off the atlas; capture runs only while it is.
	struct comp_metal_alpha_probe *alpha_probe;
	bool transparency_active;
	uint32_t opaque_streak;
	//! CGDirectDisplayID under the window's content (0 = unknown), per frame.
	uint32_t desktop_display;
	//! This frame's backdrop holds the live desktop (set by the flatten).
	bool desktop_in_backdrop;

	//! XR_DXR_depth_budget: the shared runner, fed from @ref bg_preview — a
	//! downsample of the desktop crop above, since on macOS the runtime, not
	//! the DP, owns the capture. NULL preview = no desktop source (the runner
	//! then reports CLIPPED_NO_SOURCE, as before).
	struct comp_rear_budget rear_budget;
	struct comp_metal_bg_preview *bg_preview;

	//! Pipelines for the Local2D flatten (premultiplied over / unpremultiplied
	//! source) and the masked composite pass.
	id<MTLRenderPipelineState> local2d_premult_pipeline;
	id<MTLRenderPipelineState> local2d_unpremult_pipeline;
	id<MTLRenderPipelineState> masked_composite_pipeline;

	//! Point sampler for the 1:1 composite reads.
	id<MTLSamplerState> sampler_nearest;

	//! True when the last committed frame carried Local2D layers (the
	//! implicit mask is per-frame; this makes its canvas-supersede effect
	//! visible to out-of-frame readers like get_window_metrics).
	bool local_2d_last_frame;

	//! XR_DXR_display_zones (ADR-027): true when the current frame's
	//! accumulator carries XRT_LAYER_ZONE_3D layers (a "zones frame"). In a
	//! zones frame the canvas output rect, the sticky submitted mask, and
	//! the implicit-mask-from-Local2D rule are all inert; the effective
	//! canvas is the full client window (zones frames count as mask_active
	//! for metal_effective_canvas); the wish drives the DP publish ONLY —
	//! the post-weave composite gates the weave by the BINARY zone raster
	//! (or the #803 opt-in feather raster), never by an explicit wish
	//! (#801: the wish is hardware-only).
	bool zones_frame;

	//! Explicit per-frame wish (XrDisplayZonesFrameEndInfoDXR.wishMask) set
	//! via comp_metal_compositor_zones_set_frame_wish before commit; NULL =
	//! auto-derive from the zone rects. Not owned — zone_mask_destroy
	//! clears any dangling reference.
	struct comp_metal_zone_mask *frame_wish;

	//! Tier-1 fallback edge state: request_display_mode(true) fired once
	//! on the zones rising edge; never forces 2D on the falling edge.
	//! P4: only taken for legacy DPs (caps.supported == 0) — a zone-capable
	//! DP gets the per-frame wish publish instead.
	bool zones_mode_requested;

	//! #224 / ADR-027 hardware-DP zone leg (P4): cached get_local_zone_caps
	//! result. 0 = not queried yet, 1 = supported, 2 = legacy DP.
	int zone_dp_state;
	//! DP zone caps when zone_dp_state == 1.
	struct xrt_dp_local_zone_caps zone_dp_caps;
	//! Published-content generation: bumped on zone_mask_submit, on an
	//! auto-wish re-raster (metal_update_zone_wish_mask's dirty path), and
	//! on an explicit-frame-wish source change — NOT per frame.
	uint64_t zone_publish_seq;
	//! True while this client's mask is published to the DP — drives the
	//! clear-on-deactivate edge.
	bool zone_published;
	//! This frame's resolved wish texture + dims, set by
	//! metal_composite_local_2d in zones frames (the explicit frame wish's
	//! CPU-uploaded texture or the auto raster) and reset at the top of
	//! layer_commit. Borrowed, not retained. The publish runs after the
	//! frame's [cmd_buf commit]; the wish textures are CPU-uploaded
	//! (replaceRegion, Shared storage), so their content is valid at the
	//! call regardless of GPU progress.
	id<MTLTexture> zone_publish_tex;
	uint32_t zone_publish_w, zone_publish_h;
	//! Seq-bump cache: last explicit wish pointer actually published (the
	//! auto raster's dirty-cache lives in wish_rects above).
	struct comp_metal_zone_mask *zone_frame_wish_last;

	//! XR_DXR_display_zones AUTO wish raster (union of the frame's zone
	//! rects, BINARY — #800/#801: the wish is hardware-only and hard-edged
	//! by default), CPU-rasterized like the implicit mask but kept separate
	//! so the two dirty-caches can never cross-hit. The same texture is the
	//! MODE_ZONES composite's weave gate and the published wish when no
	//! explicit wish is staged.
	id<MTLTexture> wish_mask_tex;
	uint8_t *wish_mask_bytes;                   //!< CPU raster buffer (w*h)
	uint32_t wish_mask_w;                       //!< Current wish mask width (0 = none)
	uint32_t wish_mask_h;
	struct xrt_rect wish_rects[XRT_MAX_LAYERS]; //!< Rect cache for change detection
	uint32_t wish_rect_count;

	//! Zones COMPOSITE mask with per-zone opt-in feather
	//! (XrDisplayZoneFeatherDXR, #800/#803). Allocated only when a frame's
	//! zones request feather — the published wish must stay binary
	//! (wish_mask above), so a feathered composite needs its own raster.
	//! All-hard frames sample the binary wish raster for the composite.
	id<MTLTexture> feather_mask_tex;
	uint8_t *feather_mask_bytes;                   //!< CPU raster buffer (w*h)
	uint32_t feather_mask_w;                       //!< 0 = none
	uint32_t feather_mask_h;
	struct xrt_rect feather_rects[XRT_MAX_LAYERS]; //!< dirty-check cache
	float feather_radii[XRT_MAX_LAYERS];           //!< dirty-check cache
	uint32_t feather_rect_count;

	//! Thread safety.
	struct os_mutex mutex;

	//! MCP capture request box (polled at top of layer_commit).
	struct mcp_capture_request mcp_capture;

	//! Per-frame capture intent. See u_capture_intent.h.
	struct u_capture_intent capture_intent;

	/*!
	 * XR_DXR_cursor_depth v2, depth-layer source (ADR-046 Phase 3a).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero/nil for a session that never
	 * chained XrCursorDepthSourceDXR. layer_commit tests `req.requested` and
	 * `in_flight` and does nothing else; the readback buffers are allocated
	 * on the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_depth_patch_request req;
		//! Shared readback buffers (2 views x 64 x 64 floats) and the command
		//! buffer that fills each; polled for completion, never waited on.
		id<MTLBuffer> buf[3];
		id<MTLCommandBuffer> cb[3];
		struct
		{
			uint64_t tag;
			bool nearest_is_max;
			bool has[U_CURSOR_DEPTH_PATCH_VIEWS];
			int32_t x[U_CURSOR_DEPTH_PATCH_VIEWS], y[U_CURSOR_DEPTH_PATCH_VIEWS];
			int32_t w[U_CURSOR_DEPTH_PATCH_VIEWS], h[U_CURSOR_DEPTH_PATCH_VIEWS];
			struct xrt_rect sub[U_CURSOR_DEPTH_PATCH_VIEWS];
		} meta[3];
		uint32_t next_slot;
		uint32_t in_flight;
		bool announced;
		//! Newest finished read; guarded by `mutex` (locate may be on another thread).
		struct u_cursor_depth_patch_result result;
	} cursor_depth;

	/*!
	 * XR_DXR_cursor_depth v7, measured disparity (ADR-046 Amendment 3).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero/nil for a session that never
	 * chained the measured-disparity source. layer_commit tests
	 * `req.requested` and `in_flight` and does nothing else; the staging
	 * buffers are allocated on the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_measure_request req;
		//! Shared staging buffers (both views' copies) and the command buffer
		//! that fills each; polled for completion, never waited on.
		id<MTLBuffer> buf[3];
		id<MTLCommandBuffer> cb[3];
		struct
		{
			struct u_cursor_measure_request req;
			struct u_cursor_measure_plan plan;
			enum u_cursor_measure_format format;
			uint32_t pitch;      //!< bytes per row of each view's copy
			uint32_t view_bytes; //!< offset of view B's copy
		} meta[3];
		uint32_t next_slot;
		uint32_t in_flight;
		bool announced;
		bool warned_format;
		//! The last measured patch (a paused video is not matched again).
		struct u_cursor_measure_cache cache;
		//! Newest finished measurement; guarded by `mutex`.
		struct u_cursor_measure_result result;
		//! Cost diagnostics, logged at INFO every 120 measurements.
		uint32_t stat_n, stat_reused;
		uint64_t stat_cpu_ns, stat_cpu_max_ns;
		double stat_gpu_s, stat_gpu_max_s;
	} cursor_measure;

	/*!
	 * XR_DXR_cursor_depth v5, the runtime draws the cursor (ADR-046
	 * Amendment 2 B).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero/nil for a session that never
	 * chained XrCursorDepthDrawInfoDXR. layer_commit tests `req.requested`
	 * and does nothing else; the shader library, pipelines and the default
	 * sprite are built on the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_draw_request req;
		//! Built lazily: [premultiplied?][_sRGB target?].
		id<MTLRenderPipelineState> pipe[2][2];
		//! The same with the crosstalk-softening fragment (ADR-046 B.7).
		id<MTLRenderPipelineState> pipe_soft[2][2];
		bool pipes_failed;
		//! The default look's sprite (premultiplied, _sRGB, PixelFormatView),
		//! uploaded from @ref look whenever its generation moves.
		id<MTLTexture> default_tex;
		uint64_t default_gen;
		//! The shared default look (mirrored OS cursor, else the arrow).
		struct comp_cursor_look look;
		//! One-shot WARN: a routed frame and its request disagree.
		bool warned_routed;
		bool announced;
		bool warned_zones;
	} cursor_draw;

	/*
	 * Multi-screen on macOS (ADR-047 D2): a window whose content view spans
	 * displays is woven per segment, each by its own display's DP
	 * (comp_metal_segments). A window on the primary display only keeps the
	 * single-DP path exactly.
	 */
	struct comp_metal_segments *segments;     //!< NULL until the first weave after set_screens
	struct xrt_screen_list *seg_screens;      //!< heap copy, NULL = not handed over
	struct xrt_system_compositor_info *seg_sys_info; //!< heap copy (the DP registry)
	bool seg_rebuild;                         //!< a new list arrived: rebuild on the next weave
	uint64_t seg_pinned_display_id;
	//! What the session's own DP was made for, from the first list (display
	//! hotplug, ADR-047 Amendment 8): it weaves that screen only while that
	//! plug-in still owns it.
	struct comp_segments_session_dp seg_session;
	//! The session DP owned its screen after the last re-table (a regain re-sends the mode).
	bool seg_session_owned;

	//! M3: the table the last weave took (count 0 = one view set) and the
	//! routing the last xrLocateViews handed out. Guarded by seg_pub_mutex
	//! (the app thread's locate reads them; the commit writes them).
	struct os_mutex seg_pub_mutex;
	struct xrt_segment_metrics seg_pub;
	struct xrt_segment_view_routing seg_route;
	//! Change-only logging of the routed layout.
	uint32_t seg_route_logged_count;
	uint32_t seg_route_logged_key[XRT_MAX_SEGMENTS * 6 + 2];

	/*
	 * Runtime-owned window placement on macOS (ADR-050): drag + resize are
	 * the runtime's, phase-snapped by the DP and applied in the same CA
	 * transaction as the frame woven for them. NULL = not eligible / opted
	 * out (AppKit owns the window as before).
	 */
	struct comp_metal_placement *placement;
	//! This commit's placement decision (valid while @ref placement_frame_valid).
	struct comp_metal_placement_frame placement_frame;
	bool placement_frame_valid;
};

//! Multi-screen M3: one segment's views placed in every tile (the mosaic).
struct metal_seg_route
{
	uint32_t first_view;
	uint32_t view_count;
	int32_t x, y; //!< the segment's rect inside a tile, tile px
	uint32_t w, h;
};

/*
 *
 * Helper functions
 *
 */

static inline struct comp_metal_compositor *
metal_comp(struct xrt_compositor *xc)
{
	return (struct comp_metal_compositor *)xc;
}

static inline struct comp_metal_swapchain *
metal_swapchain(struct xrt_swapchain *xsc)
{
	return (struct comp_metal_swapchain *)xsc;
}

/*!
 * Multi-screen M3: turn the routing the last xrLocateViews handed out into
 * per-segment tile rects on this frame's atlas layout. The Metal twin of
 * d3d11_route_effective_layout: on any inconsistency (a segment's views past
 * what the layer submitted, a degenerate rect) the routing is dropped for the
 * frame (returns 0) and the tiles are painted unrouted.
 */
static uint32_t
metal_route_layer(struct comp_metal_compositor *c,
                  const struct xrt_segment_view_routing *r,
                  uint32_t layer_view_count,
                  uint32_t tiles,
                  uint32_t tile_w,
                  uint32_t tile_h,
                  struct metal_seg_route out[XRT_MAX_SEGMENTS])
{
	if (r->count == 0 || r->count > XRT_MAX_SEGMENTS || tiles == 0 || tile_w == 0 || tile_h == 0) {
		return 0;
	}
	const struct comp_seg_rect canvas = {
	    r->canvas.offset.w,
	    r->canvas.offset.h,
	    (uint32_t)(r->canvas.extent.w > 0 ? r->canvas.extent.w : 0),
	    (uint32_t)(r->canvas.extent.h > 0 ? r->canvas.extent.h : 0),
	};
	for (uint32_t k = 0; k < r->count; k++) {
		// Across a 2D<->3D toggle the mode (tile count) can change between
		// the locate and this commit: route the views the tiles can hold.
		const uint32_t n = r->view_count[k] < tiles ? r->view_count[k] : tiles;
		if (n == 0 || r->first_view[k] + n > layer_view_count || r->first_view[k] + n > XRT_MAX_VIEWS) {
			return 0;
		}
		const struct comp_seg_rect seg = {
		    r->rect[k].offset.w,
		    r->rect[k].offset.h,
		    (uint32_t)(r->rect[k].extent.w > 0 ? r->rect[k].extent.w : 0),
		    (uint32_t)(r->rect[k].extent.h > 0 ? r->rect[k].extent.h : 0),
		};
		struct comp_seg_rect tr;
		if (!comp_segments_tile_rect(&seg, &canvas, tile_w, tile_h, &tr)) {
			return 0;
		}
		out[k].first_view = r->first_view[k];
		out[k].view_count = n;
		out[k].x = tr.x;
		out[k].y = tr.y;
		out[k].w = tr.w;
		out[k].h = tr.h;
	}

	// One INFO line per routing change (a move, a resize, a mode switch).
	uint32_t key[XRT_MAX_SEGMENTS * 6 + 2] = {0};
	key[0] = tile_w;
	key[1] = tile_h;
	for (uint32_t k = 0; k < r->count; k++) {
		key[2 + k * 6 + 0] = out[k].first_view;
		key[2 + k * 6 + 1] = out[k].view_count;
		key[2 + k * 6 + 2] = (uint32_t)out[k].x;
		key[2 + k * 6 + 3] = (uint32_t)out[k].y;
		key[2 + k * 6 + 4] = out[k].w;
		key[2 + k * 6 + 5] = out[k].h;
	}
	if (r->count != c->seg_route_logged_count || memcmp(key, c->seg_route_logged_key, sizeof(key)) != 0) {
		c->seg_route_logged_count = r->count;
		memcpy(c->seg_route_logged_key, key, sizeof(key));
		U_LOG_I("segments: per-segment views routed — %u segment(s), tile %ux%u; [0] views %u..+%u at %d,%d "
		        "%ux%u; [1] views %u..+%u at %d,%d %ux%u",
		        r->count, tile_w, tile_h, out[0].first_view, out[0].view_count, out[0].x, out[0].y, out[0].w,
		        out[0].h, r->count > 1 ? out[1].first_view : 0, r->count > 1 ? out[1].view_count : 0,
		        r->count > 1 ? out[1].x : 0, r->count > 1 ? out[1].y : 0, r->count > 1 ? out[1].w : 0,
		        r->count > 1 ? out[1].h : 0);
	}
	return r->count;
}

/*!
 * Multi-screen: the content view's frame in top-down global POINTS (origin =
 * the main display's top-left — the CGDisplayBounds space the screen registry
 * is in) and the drawable size. False when there is no on-screen view.
 */
static bool
metal_seg_window(struct comp_metal_compositor *c, id<MTLTexture> target, struct comp_metal_seg_window *out)
{
	NSView *view = c->view;
	NSWindow *win = view != nil ? view.window : nil;
	NSArray<NSScreen *> *screens = [NSScreen screens];
	if (win == nil || target == nil || screens.count == 0) {
		return false;
	}
	if (c->placement_frame_valid) {
		// Runtime-owned placement (ADR-050): the rect this present is woven
		// for — already applied on the main-thread path, about to be applied
		// (in the same transaction) on the deferred one.
		const struct comp_metal_placement_frame *pf = &c->placement_frame;
		out->frame_pt.x = (int32_t)floor(pf->content_x + 0.5);
		out->frame_pt.y = (int32_t)floor(pf->content_y + 0.5);
		out->frame_pt.w = (uint32_t)floor(pf->content_w + 0.5);
		out->frame_pt.h = (uint32_t)floor(pf->content_h + 0.5);
		out->drawable_w = (uint32_t)target.width;
		out->drawable_h = (uint32_t)target.height;
		return out->frame_pt.w > 0 && out->frame_pt.h > 0;
	}
	NSRect in_win = [view convertRect:view.bounds toView:nil];
	NSRect in_screen = [win convertRectToScreen:in_win];
	// AppKit global space is bottom-up from the main display's bottom edge;
	// flip against the main display (screens[0]) height.
	const CGFloat main_h = screens[0].frame.size.height;
	const CGFloat top = main_h - (in_screen.origin.y + in_screen.size.height);
	out->frame_pt.x = (int32_t)floor(in_screen.origin.x + 0.5);
	out->frame_pt.y = (int32_t)floor(top + 0.5);
	out->frame_pt.w = (uint32_t)floor(in_screen.size.width + 0.5);
	out->frame_pt.h = (uint32_t)floor(in_screen.size.height + 0.5);
	out->drawable_w = (uint32_t)target.width;
	out->drawable_h = (uint32_t)target.height;
	return out->frame_pt.w > 0 && out->frame_pt.h > 0;
}

//! #439: any active mask — explicit submitted, or implicit from the last
//! committed frame's Local2D layers — supersedes the canvas output rect.
//! XR_DXR_display_zones: a zones frame supersedes it the same way (the
//! output rect is inert; each zone rect is its own canvas).
static inline bool
metal_mask_is_active(struct comp_metal_compositor *c)
{
	return (c->zone_mask_active != NULL && c->zone_mask_active->submitted) || c->local_2d_last_frame ||
	       c->zones_frame;
}

/*
 *
 * Metal shader source (embedded MSL)
 *
 */

static NSString *const metal_shader_source = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "\n"
    "struct VertexOut {\n"
    "    float4 position [[position]];\n"
    "    float2 texCoord;\n"
    "};\n"
    "\n"
    "// Fullscreen triangle - no vertex buffer needed\n"
    "vertex VertexOut blit_vertex(uint vid [[vertex_id]]) {\n"
    "    VertexOut out;\n"
    "    // Generate fullscreen triangle covering clip space\n"
    "    out.texCoord = float2((vid << 1) & 2, vid & 2);\n"
    "    out.position = float4(out.texCoord * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return out;\n"
    "}\n"
    "\n"
    "fragment float4 blit_fragment(VertexOut in [[stage_in]],\n"
    "                              texture2d<float> tex [[texture(0)]],\n"
    "                              sampler smp [[sampler(0)]]) {\n"
    "    return tex.sample(smp, in.texCoord);\n"
    "}\n"
    "\n"
    "struct ProjectionConstants {\n"
    "    float4 viewport;  // x, y, width, height (output, in normalized coords)\n"
    "    float4 src_rect;  // x, y, width, height (input UV sub-region)\n"
    "    float4 color_scale;\n"
    "    float4 color_bias;\n"
    "    float  swizzle_rb; // 1.0 to swap R and B channels (GL BGRA IOSurface)\n"
    "    float  _pad[3];\n"
    "};\n"
    "\n"
    "vertex VertexOut projection_vertex(uint vid [[vertex_id]],\n"
    "                                   constant ProjectionConstants &pc [[buffer(0)]]) {\n"
    "    VertexOut out;\n"
    "    float2 uv = float2((vid << 1) & 2, vid & 2);\n"
    "    // Map to viewport region\n"
    "    float2 pos = pc.viewport.xy + uv * pc.viewport.zw;\n"
    "    out.position = float4(pos * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    // Map UV to source sub-region\n"
    "    out.texCoord = pc.src_rect.xy + uv * pc.src_rect.zw;\n"
    "    return out;\n"
    "}\n"
    "\n"
    "fragment float4 projection_fragment(VertexOut in [[stage_in]],\n"
    "                                    texture2d<float> tex [[texture(0)]],\n"
    "                                    sampler smp [[sampler(0)]],\n"
    "                                    constant ProjectionConstants &pc [[buffer(0)]]) {\n"
    "    float4 color = tex.sample(smp, in.texCoord);\n"
    "    if (pc.swizzle_rb > 0.5) color = float4(color.b, color.g, color.r, color.a);\n"
    "    return color * pc.color_scale + pc.color_bias;\n"
    "}\n"
    "\n"
    "// #1581 -- XrCompositionLayerQuad. MSL port of the D3D11 quad shader pair\n"
    "// (comp_d3d11_renderer.cpp quad_vs_source / quad_ps_source). A world-placed\n"
    "// 1x1 quad centred on the origin, scaled by the layer size in the model\n"
    "// matrix, drawn as a 4-vertex triangle strip generated from the vertex id.\n"
    "//\n"
    "// TWO Y negations, and BOTH are load-bearing. The MVP's projection is built\n"
    "// by math_matrix_4x4_projection_vulkan_infinite_reverse, which is VULKAN\n"
    "// convention: its a22 = 2/(tan_down - tan_up) is negative precisely because\n"
    "// Vulkan's NDC +y is the BOTTOM of the framebuffer. Metal's NDC +y is the\n"
    "// TOP (see blit_vertex: texCoord (0,0), the source's top-left, is emitted at\n"
    "// NDC (-1,+1)), so that projection maps the fov's UP edge to ndc_y = -1,\n"
    "// i.e. the bottom of the tile.\n"
    "//\n"
    "//   - `pos.y = -pos.y` (quad-local, before the model matrix) is the same\n"
    "//     flip shaders/layer_quad.vert has: it pairs the texture's TOP row with\n"
    "//     the quad's TOP edge in OpenXR's +Y-up quad space.\n"
    "//   - `position.y = -position.y` (clip space, after the MVP) converts the\n"
    "//     Vulkan-convention clip Y to Metal's.\n"
    "//\n"
    "// Neither alone is correct: the local flip by itself leaves the quad's\n"
    "// PLACEMENT mirrored about the view axis (invisible under the old hardcoded\n"
    "// symmetric +-45 deg camera with a quad near y=0; a gross displacement under\n"
    "// the real, strongly asymmetric Kooima fov), and the clip flip by itself\n"
    "// renders the texture upside down.\n"
    "//\n"
    "// WHY THE *VULKAN* HELPER HERE WHILE D3D11 USES THE Y-UP SIBLING, AND WHY\n"
    "// THAT IS NOT AN OVERSIGHT TO 'UNIFY' AWAY. #1580 added\n"
    "// math_matrix_4x4_projection_d3d_infinite_reverse (Y-up clip, a22 > 0); the\n"
    "// two helpers share one body and differ ONLY by a negation of row 1, so\n"
    "// `vulkan helper + clip.y = -clip.y` and `d3d helper + no clip flip` are the\n"
    "// same transform. A/B MEASURED, not reasoned: built both ways and captured\n"
    "// /tmp/dxr_atlas.png under SIM_DISPLAY_OUTPUT=quad -- all three quads'\n"
    "// bounding boxes are IDENTICAL to the pixel in all four views, and quads B\n"
    "// and C are bit-identical in their opaque regions. Either route is correct;\n"
    "// this one is kept because it is the one the #1581 measurements below were\n"
    "// taken against. What is NOT safe is changing one half: swapping in the d3d\n"
    "// helper while KEEPING `clip.y = -clip.y` (or dropping the flip while\n"
    "// keeping the vulkan helper) mirrors every quad about the tile's horizontal\n"
    "// centre line -- silently, because a quad near the view axis barely moves.\n"
    "// Change both together or neither.\n"
    "//\n"
    "// Measured on sim_display, 2-view Anaglyph, 1512x823 tiles: quad A is\n"
    "// 294 px wide against a predicted 293.6 (0.1%), centred at (811.5, 289.0)\n"
    "// against a predicted (811.8, 289.7); with only the local flip the centre\n"
    "// landed at the tile's mirror position instead. The absolute pixel numbers\n"
    "// track the frame's located fov, so they move with the viewer pose -- the\n"
    "// invariant is measured == predicted, not any particular constant.\n"
    "constant float2 quad_corners[4] = {\n"
    "    float2(0.0, 0.0),\n"
    "    float2(0.0, 1.0),\n"
    "    float2(1.0, 0.0),\n"
    "    float2(1.0, 1.0),\n"
    "};\n"
    "\n"
    "struct QuadConstants {\n"
    "    float4x4 mvp;\n"
    "    float4 post_transform; // xy = uv offset, zw = uv scale\n"
    "    float4 color_scale;\n"
    "    float4 color_bias;\n"
    "};\n"
    "\n"
    "vertex VertexOut quad_vertex(uint vid [[vertex_id]],\n"
    "                             constant QuadConstants &qc [[buffer(0)]]) {\n"
    "    VertexOut out;\n"
    "    float2 in_uv = quad_corners[vid % 4];\n"
    "    float2 pos = in_uv - 0.5;\n"
    "    pos.y = -pos.y;                       // texture top <-> quad top (+Y up)\n"
    "    float4 clip = qc.mvp * float4(pos, 0.0, 1.0);\n"
    "    clip.y = -clip.y;                     // Vulkan-convention clip Y -> Metal\n"
    "    out.position = clip;\n"
    "    out.texCoord = in_uv * qc.post_transform.zw + qc.post_transform.xy;\n"
    "    return out;\n"
    "}\n"
    "\n"
    "fragment float4 quad_fragment(VertexOut in [[stage_in]],\n"
    "                              texture2d<float> tex [[texture(0)]],\n"
    "                              sampler smp [[sampler(0)]],\n"
    "                              constant QuadConstants &qc [[buffer(0)]]) {\n"
    "    float4 color = tex.sample(smp, in.texCoord);\n"
    "    return color * qc.color_scale + qc.color_bias;\n"
    "}\n"
    "\n"
    "// #439 Phase 3 — masked 2D/3D composite (MSL port of the D3D11\n"
    "// masked_composite.hlsl sampled-mask path), by composite_mode:\n"
    "// 0 (LERP): hard M-lerp — M=1 keeps the weave, M=0 shows the flattened\n"
    "//   2D layer; BOTH rgb and alpha are lerped so each layer's own\n"
    "//   transparency survives to the compose-under-bg pass (spec 4.2\n"
    "//   output-alpha rule). Explicit authored masks.\n"
    "// 1 (ALPHA_OVER, #491): premultiplied 'over' of the 2D atop the weave\n"
    "//   (twod + (1-twod.a)*weave) — translucent 2D reveals the 3D scene,\n"
    "//   not the desktop. The IMPLICIT Local2D mask (mask unused).\n"
    "// 2 (ZONES, ADR-027/#801): twod + (1-twod.a)*(M*weave) — M gates only\n"
    "//   the WEAVE by zone geometry (binary zone raster, or the #803 opt-in\n"
    "//   feather ramp); the 2D composites on top by its own alpha. Zone\n"
    "//   interior with no 2D -> weave; overlay in a zone -> glass over the\n"
    "//   weave; a 2D band -> the 2D with its own alpha (alpha 0 where\n"
    "//   uncovered, so a transparent present still reaches the desktop).\n"
    "fragment float4 masked_composite_fragment(VertexOut in [[stage_in]],\n"
    "                                          texture2d<float> twod_tex [[texture(0)]],\n"
    "                                          texture2d<float> mask_tex [[texture(1)]],\n"
    "                                          texture2d<float> weave_tex [[texture(2)]],\n"
    "                                          constant uint &composite_mode [[buffer(0)]],\n"
    "                                          sampler smp [[sampler(0)]]) {\n"
    "    float4 twod = twod_tex.sample(smp, in.texCoord);\n"
    "    float4 weave = weave_tex.sample(smp, in.texCoord);\n"
    "    if (composite_mode == 1u) {\n"
    "        return twod + (1.0 - twod.a) * weave;\n"
    "    }\n"
    "    float M = saturate(mask_tex.sample(smp, in.texCoord).r);\n"
    "    if (composite_mode == 2u) {\n"
    "        return twod + (1.0 - twod.a) * (M * weave);\n"
    "    }\n"
    "    return M * weave + (1.0 - M) * twod;\n"
    "}\n";

/*
 *
 * Format conversion
 *
 */

// Map an sRGB Metal pixel format to its plain UNORM sibling (identity
// otherwise). The NON-decoding read of an `_SRGB` swapchain: the app's encoded
// bytes come through unchanged. Only right where the write is a passthrough
// too (the fast path, the legacy hatch, the zero-copy handoff) — see
// metal_layer_source_view().
static MTLPixelFormat
metal_srgb_to_unorm(MTLPixelFormat format)
{
	switch (format) {
	case MTLPixelFormatRGBA8Unorm_sRGB: return MTLPixelFormatRGBA8Unorm;
	case MTLPixelFormatBGRA8Unorm_sRGB: return MTLPixelFormatBGRA8Unorm;
	default: return format;
	}
}

//! Does @p format hold ENCODED colour (ADR-044 §1: the format says what its
//! bytes mean)? Every other colour format this compositor allocates —
//! RGBA8/BGRA8 UNORM, RGB10A2Unorm, RGBA16Float — holds LINEAR values.
static bool
metal_format_is_srgb(MTLPixelFormat format)
{
	return format == MTLPixelFormatRGBA8Unorm_sRGB || format == MTLPixelFormatBGRA8Unorm_sRGB;
}

/*!
 * THE one place a layer source's colour space is chosen (#1589) — the Metal
 * twin of D3D12's layer_source_format() and GL's gl_bind_layer_source(). Every
 * draw that samples an app swapchain gets its texture here, so no site can
 * quietly keep the non-decoding read while its target encodes on write (which
 * is one half of every failing GradientFormatsLinearVsNonLinear pair).
 *
 *  - @p honest (the draw renders through an `_sRGB` target): sample the source
 *    AS DECLARED — an `_SRGB` swapchain decodes to linear, a UNORM / float one
 *    is read as the linear values OpenXR says it holds.
 *  - otherwise (the write is a passthrough): the non-decoding view, so the
 *    app's bytes reach the atlas unchanged — the pre-#1589 behaviour, kept for
 *    the fast path and the legacy hatch.
 *
 * Also pins an array swapchain to @p array_index (imageArrayIndex, the Metal
 * analog of the D3D12 #656 fix). Returns a +1 reference (this file is MRR);
 * the caller releases it once the draw is encoded — the command buffer holds
 * its own reference to every texture it binds.
 */
static id<MTLTexture>
metal_layer_source_view(id<MTLTexture> tex, uint32_t array_index, bool honest)
{
	const MTLPixelFormat fmt = honest ? tex.pixelFormat : metal_srgb_to_unorm(tex.pixelFormat);
	id<MTLTexture> v = nil;
	if (tex.textureType == MTLTextureType2DArray) {
		v = [tex newTextureViewWithPixelFormat:fmt
		                           textureType:MTLTextureType2D
		                                levels:NSMakeRange(0, tex.mipmapLevelCount)
		                                slices:NSMakeRange(array_index, 1)];
	} else if (fmt != tex.pixelFormat) {
		v = [tex newTextureViewWithPixelFormat:fmt];
	}
	return v != nil ? v : [tex retain];
}

/*!
 * A display-referred clear colour for a target that may encode on write.
 * Clear values are taken in the ATTACHMENT's space: on the `_sRGB` compose
 * view they are linear, so the RGB is decoded on the CPU first (the way
 * vk_native and the displayxr-common clear helpers do). Alpha is never
 * converted. Never shader arithmetic — this is a constant.
 */
static MTLClearColor
metal_display_referred_clear(double r, double g, double b, double a, bool target_encodes)
{
	if (target_encodes) {
		r = u_color_srgb_decode((float)r);
		g = u_color_srgb_decode((float)g);
		b = u_color_srgb_decode((float)b);
	}
	return MTLClearColorMake(r, g, b, a);
}

static MTLPixelFormat
xrt_format_to_metal(int64_t format)
{
	// Handle both Vulkan format values and Metal format values.
	// The enum ranges don't overlap for the formats we support.
	switch (format) {
	// Vulkan format → Metal format
	case 37:  return MTLPixelFormatRGBA8Unorm;       // VK_FORMAT_R8G8B8A8_UNORM
	case 43:  return MTLPixelFormatRGBA8Unorm_sRGB;  // VK_FORMAT_R8G8B8A8_SRGB
	case 44:  return MTLPixelFormatBGRA8Unorm;        // VK_FORMAT_B8G8R8A8_UNORM
	case 50:  return MTLPixelFormatBGRA8Unorm_sRGB;   // VK_FORMAT_B8G8R8A8_SRGB
	case 64:  return MTLPixelFormatRGB10A2Unorm;      // VK_FORMAT_A2B10G10R10_UNORM_PACK32
	case 97:  return MTLPixelFormatRGBA16Float;       // VK_FORMAT_R16G16B16A16_SFLOAT
	case 126: return MTLPixelFormatDepth32Float;      // VK_FORMAT_D32_SFLOAT
	// Metal format pass-through (already correct)
	case 70:  return MTLPixelFormatRGBA8Unorm;
	case 71:  return MTLPixelFormatRGBA8Unorm_sRGB;
	case 80:  return MTLPixelFormatBGRA8Unorm;
	case 81:  return MTLPixelFormatBGRA8Unorm_sRGB;
	case 90:  return MTLPixelFormatRGB10A2Unorm;
	case 115: return MTLPixelFormatRGBA16Float;
	case 252: return MTLPixelFormatDepth32Float;
	default:  return MTLPixelFormatRGBA8Unorm;
	}
}

static uint32_t
metal_format_bytes_per_pixel(MTLPixelFormat format)
{
	switch (format) {
	case MTLPixelFormatRGBA8Unorm:
	case MTLPixelFormatRGBA8Unorm_sRGB:
	case MTLPixelFormatBGRA8Unorm:
	case MTLPixelFormatBGRA8Unorm_sRGB:
	case MTLPixelFormatRGB10A2Unorm:
		return 4;
	case MTLPixelFormatRGBA16Float:
		return 8;
	default:
		return 4;
	}
}

/*
 *
 * Shader compilation
 *
 */

static uint32_t
metal_format_to_iosurface_fourcc(MTLPixelFormat format)
{
	switch (format) {
	case MTLPixelFormatBGRA8Unorm:
	case MTLPixelFormatBGRA8Unorm_sRGB:
		return 'BGRA';
	case MTLPixelFormatRGBA8Unorm:
	case MTLPixelFormatRGBA8Unorm_sRGB:
		return 'RGBA';
	default:
		return 'BGRA';
	}
}

static MTLPixelFormat
iosurface_fourcc_to_metal_format(uint32_t fourcc)
{
	switch (fourcc) {
	case 'BGRA': return MTLPixelFormatBGRA8Unorm;
	case 'RGBA': return MTLPixelFormatRGBA8Unorm;
	default:     return MTLPixelFormatBGRA8Unorm;
	}
}

/*!
 * The `BGRA8Unorm_sRGB`-attachment twin of the pipeline @p desc describes
 * (ADR-044): identical shaders and blend state, so the only difference is that
 * the fixed-function blender reads the target decoded, blends in linear light
 * and writes encoded. @p desc is left as it was. nil under the legacy hatch
 * (nothing ever composes then) or on failure, which the per-frame decision
 * treats as "no compose target" — the frame then takes the passthrough path.
 */
static id<MTLRenderPipelineState>
metal_srgb_twin(struct comp_metal_compositor *c, MTLRenderPipelineDescriptor *desc, const char *what)
{
	if (u_color_legacy_unorm_encoded()) {
		return nil;
	}
	const MTLPixelFormat prev = desc.colorAttachments[0].pixelFormat;
	desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
	NSError *err = nil;
	id<MTLRenderPipelineState> p = [c->device newRenderPipelineStateWithDescriptor:desc error:&err];
	desc.colorAttachments[0].pixelFormat = prev;
	if (p == nil) {
		U_LOG_E("Color (#1610) [metal]: failed to create the _sRGB-target %s pipeline: %s — frames that owe "
		        "an encode will pass through instead",
		        what, err != nil ? err.localizedDescription.UTF8String : "?");
	}
	return p;
}

//! Every `_sRGB`-target twin exists, so a frame may compose in linear light.
static bool
metal_srgb_pipes_ready(const struct comp_metal_compositor *c)
{
	return c->srgb_pipes.projection != nil && c->srgb_pipes.proj_premult != nil &&
	       c->srgb_pipes.proj_straight != nil && c->srgb_pipes.quad_straight != nil &&
	       c->srgb_pipes.quad_premult != nil && c->srgb_pipes.quad_opaque != nil;
}

static bool
compile_shaders(struct comp_metal_compositor *c)
{
	if (c->device == nil) {
		U_LOG_E("Metal device is nil — cannot compile shaders");
		return false;
	}

	U_LOG_I("Compiling Metal shaders on device: %s",
	        c->device.name.UTF8String);

	// This file is compiled WITHOUT ARC (see CMakeLists.txt).
	// All objects created with new/alloc must be explicitly released.

	NSError *error = nil;
	id<MTLLibrary> library = [c->device newLibraryWithSource:metal_shader_source
	                                                 options:nil
	                                                   error:&error];
	if (library == nil) {
		U_LOG_E("Failed to compile Metal shaders: %s",
		        error.localizedDescription.UTF8String);
		return false;
	}

	id<MTLFunction> blit_vs = [library newFunctionWithName:@"blit_vertex"];
	id<MTLFunction> blit_fs = [library newFunctionWithName:@"blit_fragment"];
	id<MTLFunction> proj_vs = [library newFunctionWithName:@"projection_vertex"];
	id<MTLFunction> proj_fs = [library newFunctionWithName:@"projection_fragment"];

	// Blit pipeline
	MTLRenderPipelineDescriptor *blit_desc = [[MTLRenderPipelineDescriptor alloc] init];
	blit_desc.vertexFunction = blit_vs;
	blit_desc.fragmentFunction = blit_fs;
	blit_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

	c->blit_pipeline = [c->device newRenderPipelineStateWithDescriptor:blit_desc error:&error];
	[blit_desc release];
	if (c->blit_pipeline == nil) {
		U_LOG_E("Failed to create blit pipeline: %s",
		        error.localizedDescription.UTF8String);
		goto cleanup;
	}

	// HUD blit pipeline (same shaders, alpha blending enabled)
	{
		MTLRenderPipelineDescriptor *hud_desc = [[MTLRenderPipelineDescriptor alloc] init];
		hud_desc.vertexFunction = blit_vs;
		hud_desc.fragmentFunction = blit_fs;
		hud_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		hud_desc.colorAttachments[0].blendingEnabled = YES;
		hud_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		hud_desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		hud_desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
		hud_desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

		c->hud_blit_pipeline = [c->device newRenderPipelineStateWithDescriptor:hud_desc error:&error];
		[hud_desc release];
		if (c->hud_blit_pipeline == nil) {
			U_LOG_E("Failed to create HUD blit pipeline: %s",
			        error.localizedDescription.UTF8String);
			goto cleanup;
		}
	}

	// Projection pipeline (renders into atlas texture)
	//
	// Blending DISABLED — projection layer pixels are written straight to the
	// atlas (including the source alpha channel). Mirrors D3D11 `blend_opaque`
	// in comp_d3d11_renderer.cpp. Source-alpha blending here destroys Unity's
	// alpha=0 in transparent regions (atlas dst.a=0 + src.a=0 with
	// out.a = src.a*1 + dst.a*(1-src.a) collapses to 0/0, RGB to the dark
	// atlas clear) so transparent-background mode never reaches the
	// CAMetalLayer with alpha < 1. Disabling blending lets Unity's swapchain
	// alpha pass through end-to-end (Phase 1 transparent overlay, #85).
	{
		MTLRenderPipelineDescriptor *proj_desc = [[MTLRenderPipelineDescriptor alloc] init];
		proj_desc.vertexFunction = proj_vs;
		proj_desc.fragmentFunction = proj_fs;
		proj_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		proj_desc.colorAttachments[0].blendingEnabled = NO;
		proj_desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

		c->projection_pipeline = [c->device newRenderPipelineStateWithDescriptor:proj_desc error:&error];
		c->srgb_pipes.projection = metal_srgb_twin(c, proj_desc, "projection");
		[proj_desc release];
		if (c->projection_pipeline == nil) {
			U_LOG_E("Failed to create projection pipeline: %s",
			        error.localizedDescription.UTF8String);
			goto cleanup;
		}
	}

	// Blended projection pipelines: the same projection shaders + depth
	// attachment, but with "over" blending so a draw composites onto what is
	// already in the tile instead of overwriting it (the no-blend rationale
	// above protects the full-canvas BASE blit's alpha passthrough; these are
	// for everything that is not that base).
	//
	// Two consumers: XR_DXR_display_zones (ADR-027 — overlapping zones
	// composite in layer-list order; a zone is a placed sub-rect whose content
	// alpha is the compositing contract, rule 4) and, since #1621, a
	// non-first projection layer carrying SOURCE_ALPHA_BIT.
	// COMP_LAYER_BLEND_PREMULTIPLIED and COMP_LAYER_BLEND_STRAIGHT differ only
	// in the source RGB factor. Alpha factors are One/OneMinusSrcAlpha in both
	// so the source's own transparency survives into the atlas (the
	// unzoned/zoned alpha drives the desktop show-through downstream).
	{
		MTLRenderPipelineDescriptor *pb_desc = [[MTLRenderPipelineDescriptor alloc] init];
		pb_desc.vertexFunction = proj_vs;
		pb_desc.fragmentFunction = proj_fs;
		pb_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		pb_desc.colorAttachments[0].blendingEnabled = YES;
		pb_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
		pb_desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		pb_desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
		pb_desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		pb_desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

		c->proj_premult_pipeline = [c->device newRenderPipelineStateWithDescriptor:pb_desc error:&error];
		c->srgb_pipes.proj_premult = metal_srgb_twin(c, pb_desc, "projection premultiplied");
		if (c->proj_premult_pipeline == nil) {
			U_LOG_E("Failed to create projection premultiplied pipeline: %s",
			        error.localizedDescription.UTF8String);
			[pb_desc release];
			goto cleanup;
		}

		pb_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		c->proj_straight_pipeline = [c->device newRenderPipelineStateWithDescriptor:pb_desc error:&error];
		c->srgb_pipes.proj_straight = metal_srgb_twin(c, pb_desc, "projection straight-alpha");
		[pb_desc release];
		if (c->proj_straight_pipeline == nil) {
			U_LOG_E("Failed to create projection straight-alpha pipeline: %s",
			        error.localizedDescription.UTF8String);
			goto cleanup;
		}
	}

	// Quad-layer pipelines (#1581, XrCompositionLayerQuad) — the world-placed
	// quad shaders into the atlas, composited over whatever projection content
	// is already in the tile. Cloned from the projection blend descriptors
	// above; the only differences are the shader pair and the blend state.
	//
	// ONE PIPELINE PER comp_layer_blend_mode, and the mode comes from the
	// SHARED helper (#1621) — never from a local reading of the flags. The
	// blending-OFF variant serves COMP_LAYER_BLEND_OPAQUE_COVER (a quad with
	// no source-alpha bit covers what is under it in alpha too); its
	// alpha-of-one is emitted by the SHADER via
	// comp_layer_blend_fold_opaque_cover, because no fixed-function blend
	// factor can synthesise a constant one. Depth is disabled at draw time
	// (depth_stencil_state_disabled): a quad must neither depth-reject
	// against the projection tile nor occlude a later quad.
	{
		id<MTLFunction> quad_vs = [library newFunctionWithName:@"quad_vertex"];
		id<MTLFunction> quad_fs = [library newFunctionWithName:@"quad_fragment"];
		if (quad_vs == nil || quad_fs == nil) {
			U_LOG_E("Failed to find quad_vertex/quad_fragment");
			[quad_fs release];
			[quad_vs release];
			goto cleanup;
		}

		MTLRenderPipelineDescriptor *quad_desc = [[MTLRenderPipelineDescriptor alloc] init];
		quad_desc.vertexFunction = quad_vs;
		quad_desc.fragmentFunction = quad_fs;
		quad_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		quad_desc.colorAttachments[0].blendingEnabled = YES;
		quad_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		quad_desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		quad_desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
		quad_desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		quad_desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

		c->quad_straight_pipeline = [c->device newRenderPipelineStateWithDescriptor:quad_desc error:&error];
		c->srgb_pipes.quad_straight = metal_srgb_twin(c, quad_desc, "quad straight-alpha");
		if (c->quad_straight_pipeline == nil) {
			U_LOG_E("Failed to create quad straight-alpha pipeline: %s",
			        error.localizedDescription.UTF8String);
			[quad_desc release];
			[quad_fs release];
			[quad_vs release];
			goto cleanup;
		}

		quad_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
		c->quad_premult_pipeline = [c->device newRenderPipelineStateWithDescriptor:quad_desc error:&error];
		c->srgb_pipes.quad_premult = metal_srgb_twin(c, quad_desc, "quad premultiplied");
		if (c->quad_premult_pipeline == nil) {
			U_LOG_E("Failed to create quad premultiplied pipeline: %s",
			        error.localizedDescription.UTF8String);
			[quad_desc release];
			[quad_fs release];
			[quad_vs release];
			goto cleanup;
		}

		// REPLACE / OPAQUE_COVER: blending off, exactly as the projection
		// base blit. The two differ only in the alpha the shader emits.
		quad_desc.colorAttachments[0].blendingEnabled = NO;
		c->quad_opaque_pipeline = [c->device newRenderPipelineStateWithDescriptor:quad_desc error:&error];
		c->srgb_pipes.quad_opaque = metal_srgb_twin(c, quad_desc, "quad opaque");
		[quad_desc release];
		[quad_fs release];
		[quad_vs release];
		if (c->quad_opaque_pipeline == nil) {
			U_LOG_E("Failed to create quad opaque pipeline: %s",
			        error.localizedDescription.UTF8String);
			goto cleanup;
		}
	}

	// Local-2D flatten pipelines (#439 Phase 3) — projection shaders with
	// alpha blending into the window-sized 2D scratch (no depth attachment).
	// Premultiplied "over" by default; the unpremultiplied variant only
	// changes the source RGB factor (XR_COMPOSITION_LAYER_UNPREMULTIPLIED_
	// ALPHA_BIT). Alpha factors are One/OneMinusSrcAlpha in both so the
	// flattened layer's own transparency survives (spec §4.2).
	{
		MTLRenderPipelineDescriptor *l2d_desc = [[MTLRenderPipelineDescriptor alloc] init];
		l2d_desc.vertexFunction = proj_vs;
		l2d_desc.fragmentFunction = proj_fs;
		l2d_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		l2d_desc.colorAttachments[0].blendingEnabled = YES;
		l2d_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
		l2d_desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		l2d_desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
		l2d_desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

		c->local2d_premult_pipeline = [c->device newRenderPipelineStateWithDescriptor:l2d_desc error:&error];
		c->srgb_pipes.local2d_premult = metal_srgb_twin(c, l2d_desc, "Local2D premultiplied");
		if (c->local2d_premult_pipeline == nil) {
			U_LOG_E("Failed to create local-2D premult pipeline: %s",
			        error.localizedDescription.UTF8String);
			[l2d_desc release];
			goto cleanup;
		}

		l2d_desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		c->local2d_unpremult_pipeline = [c->device newRenderPipelineStateWithDescriptor:l2d_desc error:&error];
		c->srgb_pipes.local2d_unpremult = metal_srgb_twin(c, l2d_desc, "Local2D unpremultiplied");
		[l2d_desc release];
		if (c->local2d_unpremult_pipeline == nil) {
			U_LOG_E("Failed to create local-2D unpremult pipeline: %s",
			        error.localizedDescription.UTF8String);
			goto cleanup;
		}
	}

	// Masked composite pipeline (#439 Phase 3) — fullscreen mask-lerp of
	// {2D scratch, mask, weave snapshot} into the output. No blending: the
	// shader computes the final value (incl. alpha) directly.
	{
		id<MTLFunction> mc_fs = [library newFunctionWithName:@"masked_composite_fragment"];
		if (mc_fs == nil) {
			U_LOG_E("Failed to find masked_composite_fragment");
			goto cleanup;
		}
		MTLRenderPipelineDescriptor *mc_desc = [[MTLRenderPipelineDescriptor alloc] init];
		mc_desc.vertexFunction = blit_vs;
		mc_desc.fragmentFunction = mc_fs;
		mc_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

		c->masked_composite_pipeline = [c->device newRenderPipelineStateWithDescriptor:mc_desc error:&error];
		[mc_desc release];
		[mc_fs release];
		if (c->masked_composite_pipeline == nil) {
			U_LOG_E("Failed to create masked composite pipeline: %s",
			        error.localizedDescription.UTF8String);
			goto cleanup;
		}
	}

	// Sampler
	{
		MTLSamplerDescriptor *sampler_desc = [[MTLSamplerDescriptor alloc] init];
		sampler_desc.minFilter = MTLSamplerMinMagFilterLinear;
		sampler_desc.magFilter = MTLSamplerMinMagFilterLinear;
		sampler_desc.sAddressMode = MTLSamplerAddressModeClampToEdge;
		sampler_desc.tAddressMode = MTLSamplerAddressModeClampToEdge;
		c->sampler_linear = [c->device newSamplerStateWithDescriptor:sampler_desc];
		[sampler_desc release];
	}

	// Point sampler — 1:1 composite reads (#439 Phase 3, mirrors the D3D11
	// composite's point sampler).
	{
		MTLSamplerDescriptor *sampler_desc = [[MTLSamplerDescriptor alloc] init];
		sampler_desc.minFilter = MTLSamplerMinMagFilterNearest;
		sampler_desc.magFilter = MTLSamplerMinMagFilterNearest;
		sampler_desc.sAddressMode = MTLSamplerAddressModeClampToEdge;
		sampler_desc.tAddressMode = MTLSamplerAddressModeClampToEdge;
		c->sampler_nearest = [c->device newSamplerStateWithDescriptor:sampler_desc];
		[sampler_desc release];
	}

	// Depth stencil state
	{
		MTLDepthStencilDescriptor *ds_desc = [[MTLDepthStencilDescriptor alloc] init];
		ds_desc.depthCompareFunction = MTLCompareFunctionLessEqual;
		ds_desc.depthWriteEnabled = YES;
		c->depth_stencil_state = [c->device newDepthStencilStateWithDescriptor:ds_desc];
		[ds_desc release];
	}
	{
		MTLDepthStencilDescriptor *ds_desc = [[MTLDepthStencilDescriptor alloc] init];
		ds_desc.depthCompareFunction = MTLCompareFunctionAlways;
		ds_desc.depthWriteEnabled = NO;
		c->depth_stencil_state_disabled = [c->device newDepthStencilStateWithDescriptor:ds_desc];
		[ds_desc release];
	}

	// Release temporary objects (MRR — all new/alloc must be balanced)
	[proj_fs release];
	[proj_vs release];
	[blit_fs release];
	[blit_vs release];
	[library release];

	return true;

cleanup:
	[proj_fs release];
	[proj_vs release];
	[blit_fs release];
	[blit_vs release];
	[library release];
	return false;
}

/*
 *
 * Stereo texture management
 *
 */

static bool
create_atlas_texture(struct comp_metal_compositor *c,
                       uint32_t atlas_width,
                       uint32_t atlas_height,
                       uint32_t view_width,
                       uint32_t view_height)
{
	// Atlas texture at worst-case size (fixed, never resized)
	MTLTextureDescriptor *desc = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                width:atlas_width
	                               height:atlas_height
	                            mipmapped:NO];
	// PixelFormatView: the format-honest compose renders through a
	// BGRA8Unorm_sRGB view of this same storage (ADR-044, see
	// atlas_srgb_view). The atlas itself stays UNORM and ENCODED.
	desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
	desc.storageMode = MTLStorageModePrivate;

	c->atlas_texture = [c->device newTextureWithDescriptor:desc];
	if (c->atlas_texture == nil) {
		U_LOG_E("Failed to create atlas texture");
		return false;
	}
	if (!u_color_legacy_unorm_encoded()) {
		c->atlas_srgb_view = [c->atlas_texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
		if (c->atlas_srgb_view == nil) {
			U_LOG_E("Color (#1610) [metal]: failed to create the atlas's _sRGB view — frames that owe an "
			        "encode will pass through instead");
		}
	}

	// Depth texture
	MTLTextureDescriptor *depth_desc = [MTLTextureDescriptor
	    texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
	                                width:atlas_width
	                               height:atlas_height
	                            mipmapped:NO];
	depth_desc.usage = MTLTextureUsageRenderTarget;
	depth_desc.storageMode = MTLStorageModePrivate;

	c->depth_texture = [c->device newTextureWithDescriptor:depth_desc];
	if (c->depth_texture == nil) {
		U_LOG_E("Failed to create depth texture");
		return false;
	}

	c->atlas_width = atlas_width;
	c->atlas_height = atlas_height;
	c->view_width = view_width;
	c->view_height = view_height;

	U_LOG_I("Created atlas texture: %ux%u (per-view: %ux%u, tiles: %ux%u)",
	        atlas_width, atlas_height, view_width, view_height,
	        c->tile_columns, c->tile_rows);

	return true;
}

/*!
 * ADR-047 Amendment 10: the atlas (and its depth) cover the INSTANCE's worst
 * case — every claimed screen's full list (xrt_system_compositor_info::
 * atlas_*_pixels, computed by the target layer) — not only the head
 * display's modes it was sized from at create: a window moved to a larger or
 * denser screen lays out that screen's table. Grows once, when the screen
 * list (and with it the instance's worst case) first reaches the compositor;
 * never shrinks. Commit thread, before the atlas is used this frame.
 */
static void
metal_atlas_fit_instance_worst_case(struct comp_metal_compositor *c)
{
	if (c->seg_sys_info == NULL || c->atlas_texture == nil) {
		return;
	}
	const uint32_t want_w = c->seg_sys_info->atlas_width_pixels;
	const uint32_t want_h = c->seg_sys_info->atlas_height_pixels;
	if (want_w <= c->atlas_width && want_h <= c->atlas_height) {
		return;
	}
	const uint32_t w = want_w > c->atlas_width ? want_w : c->atlas_width;
	const uint32_t h = want_h > c->atlas_height ? want_h : c->atlas_height;
	const uint32_t old_w = c->atlas_width, old_h = c->atlas_height;
	// Frames in flight retain the textures they encoded (retained-reference
	// command buffers), so releasing ours here is safe.
	id<MTLTexture> old_atlas = c->atlas_texture;
	id<MTLTexture> old_srgb = c->atlas_srgb_view;
	id<MTLTexture> old_depth = c->depth_texture;
	c->atlas_texture = nil;
	c->atlas_srgb_view = nil;
	c->depth_texture = nil;
	if (!create_atlas_texture(c, w, h, c->view_width, c->view_height)) {
		// Keep the old allocation rather than none.
		[c->atlas_texture release];
		[c->atlas_srgb_view release];
		[c->depth_texture release];
		c->atlas_texture = old_atlas;
		c->atlas_srgb_view = old_srgb;
		c->depth_texture = old_depth;
		c->atlas_width = old_w;
		c->atlas_height = old_h;
		U_LOG_E("view size: could not grow the atlas to the instance's worst case %ux%u - kept %ux%u "
		        "(ADR-047 Amendment 10)",
		        w, h, old_w, old_h);
		return;
	}
	[old_srgb release]; // a view: released before the atlas it aliases
	[old_atlas release];
	[old_depth release];
	U_LOG_W("view size: the atlas grew from %ux%u to the instance's worst case %ux%u (every claimed screen, "
	        "ADR-047 Amendment 10)",
	        old_w, old_h, w, h);
}

/*
 *
 * Window management
 *
 */

@interface CompMetalView : NSView
@end

@implementation CompMetalView
- (CALayer *)makeBackingLayer
{
	CAMetalLayer *layer = [CAMetalLayer layer];
	return layer;
}

- (BOOL)wantsUpdateLayer
{
	return YES;
}
@end

/*!
 * Ensure we have an NSApplication instance running. When loaded as a shared
 * library in a non-Cocoa host app, NSApp may not exist yet.
 */
static void
ensure_ns_app(void)
{
	if (NSApp == nil) {
		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
	}
}

static void
create_window_on_main_thread(struct comp_metal_compositor *c, uint32_t width, uint32_t height,
                             bool transparent_background, bool *out_success)
{
	ensure_ns_app();
	NSRect frame = NSMakeRect(100, 100, width, height);
	NSWindowStyleMask style = NSWindowStyleMaskTitled |
	                          NSWindowStyleMaskClosable |
	                          NSWindowStyleMaskResizable |
	                          NSWindowStyleMaskMiniaturizable;

	c->window = [[NSWindow alloc] initWithContentRect:frame
	                                        styleMask:style
	                                          backing:NSBackingStoreBuffered
	                                            defer:NO];

	if (c->window == nil) {
		U_LOG_E("Failed to create NSWindow");
		*out_success = false;
		return;
	}

	[c->window setTitle:@"DisplayXR — Metal Native Compositor"];
	// #2624: this file is MRR. A user click on the title-bar close button
	// must not free the window (and with it the content view) while c->window
	// / c->view / c->metal_layer are still read every frame and destroy still
	// closes it: NO makes the alloc above the one reference, released in
	// metal_compositor_destroy (as comp_window_macos.m does since #48).
	[c->window setReleasedWhenClosed:NO];

	CompMetalView *metalView = [[CompMetalView alloc] initWithFrame:frame];
	metalView.wantsLayer = YES;
	[c->window setContentView:metalView];
	// The window owns the view now; c->view / c->metal_layer are borrows that
	// stay valid while the window lives (it is never freed before destroy).
	[metalView release];

	c->view = metalView;
	c->metal_layer = (CAMetalLayer *)metalView.layer;

	c->metal_layer.device = c->device;
	c->metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
	c->metal_layer.framebufferOnly = YES;

	if (transparent_background) {
		// macOS native transparency: NSWindow non-opaque + clear background +
		// CAMetalLayer non-opaque lets the desktop show through any pixels
		// the compositor writes with alpha < 1. sim_display preserves alpha
		// natively to the drawable; no chroma-key trick.
		[c->window setOpaque:NO];
		[c->window setBackgroundColor:[NSColor clearColor]];
		c->metal_layer.opaque = NO;
		U_LOG_W("Transparent background enabled: NSWindow + CAMetalLayer set isOpaque=NO");
	}

	CGFloat scale = c->window.backingScaleFactor;
	c->metal_layer.contentsScale = scale;
	c->metal_layer.drawableSize = CGSizeMake(width * scale, height * scale);

	if (!c->offscreen) {
		[c->window makeKeyAndOrderFront:nil];

		// Bring the app to the front.
		[NSApp activateIgnoringOtherApps:YES];

		// Pump the event loop once so the window actually appears.
		// Without this, makeKeyAndOrderFront is deferred until the
		// next event loop iteration, which may never happen because the
		// compositor renders on a background thread.
		NSEvent *event;
		while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
		                                   untilDate:nil
		                                      inMode:NSDefaultRunLoopMode
		                                     dequeue:YES]) != nil) {
			[NSApp sendEvent:event];
		}

		// Showing the window lets AppKit constrain its frame to the
		// screen's visibleFrame (a window asked at the panel's full height
		// comes back shorter by the menu bar + title bar). Re-read the
		// content rect now: a drawable sized from the REQUESTED rect would
		// be woven at one size and scaled into another, which breaks the
		// lens phase. (layer_commit also re-syncs drawableSize from the
		// view every frame; this keeps the layer honest from the start.)
		const NSRect shown = [c->window contentRectForFrameRect:c->window.frame];
		const CGFloat shown_scale = c->window.backingScaleFactor;
		const CGSize want =
		    CGSizeMake(round(shown.size.width * shown_scale), round(shown.size.height * shown_scale));
		const CGSize had = c->metal_layer.drawableSize;
		if (want.width != had.width || want.height != had.height) {
			U_LOG_W("Hosted window constrained by the screen: content %ux%u pt asked, %.0fx%.0f pt "
			        "shown — drawable %.0fx%.0f -> %.0fx%.0f px",
			        width, height, shown.size.width, shown.size.height, had.width, had.height, want.width,
			        want.height);
			c->metal_layer.contentsScale = shown_scale;
			c->metal_layer.drawableSize = want;
		}
	} else {
		U_LOG_I("Offscreen mode — window created but hidden");
	}

	c->owns_window = true;

	(void)0; // HUD is created later in comp_metal_compositor_create

	*out_success = true;
}

static bool
create_window(struct comp_metal_compositor *c, uint32_t width, uint32_t height,
              bool transparent_background)
{
	__block bool success = false;

	if ([NSThread isMainThread]) {
		// Already on main thread — call directly to avoid deadlock
		create_window_on_main_thread(c, width, height, transparent_background, &success);
	} else {
		dispatch_sync(dispatch_get_main_queue(), ^{
			create_window_on_main_thread(c, width, height, transparent_background, &success);
		});
	}

	return success;
}

/*!
 * Keep the presenting CAMetalLayer 1:1 with the window's backing store.
 *
 * WindowServer composites a layer whose contentsScale differs from its
 * window's backingScaleFactor by RESAMPLING the drawable (e.g. contentsScale 1
 * on a 2x display with a bounds x 2 drawable: the drawable is scaled 0.5x and
 * back). That is invisible on ordinary content and fatal to a lenticular
 * weave, which is computed per physical subpixel: the resampled weave shows
 * as red/teal bands. An app's own layer (makeBackingLayer) easily leaves
 * contentsScale at 1, and AppKit only manages it for layers it creates, so
 * the compositor owns it for every layer it presents into: contentsScale =
 * the window's backingScaleFactor (set on the main thread), nearest
 * magnification/minification as a guard, and drawableSize = bounds x
 * contentsScale (layer_commit). One WARN names the app's value the first
 * time it is wrong, so app authors learn; later corrections (backing / screen
 * changes) are counted and logged at INFO.
 *
 * Callable from any thread; the read is cheap, the fix is dispatched.
 */
//! A contentsScale fix is queued on the main thread (process-wide: the block
//! must not reference a compositor that may be destroyed before it runs).
static _Atomic bool g_layer_scale_fix_pending = false;

static void
metal_sync_layer_scale(struct comp_metal_compositor *c, NSView *view, const char *when)
{
	CAMetalLayer *layer = c->metal_layer;
	if (layer == nil || view == nil) {
		return;
	}
	NSWindow *win = view.window;
	const CGFloat want = win != nil && win.backingScaleFactor > 0 ? win.backingScaleFactor : 0.0;
	if (want <= 0.0) {
		return;
	}
	const CGFloat have = layer.contentsScale;
	const bool filters_ok = [layer.magnificationFilter isEqualToString:kCAFilterNearest] &&
	                        [layer.minificationFilter isEqualToString:kCAFilterNearest];
	if (have == want && filters_ok) {
		return;
	}
	if (atomic_exchange(&g_layer_scale_fix_pending, true)) {
		return; // a fix is already queued; judge again once it has landed
	}
	if (have != want) {
		c->layer_scale_fixes++;
		if (c->layer_scale_fixes == 1) {
			U_LOG_W("CAMetalLayer contentsScale %.2f != the window's backingScaleFactor %.2f (%s) — WindowServer "
			        "would RESAMPLE every drawable (a lenticular weave turns into colour bands); setting it to "
			        "%.2f. App authors: set layer.contentsScale = window.backingScaleFactor on a layer you "
			        "create (makeBackingLayer) and on backing changes",
			        have, want, when, want);
		} else {
			U_LOG_I("CAMetalLayer contentsScale %.2f -> %.2f (%s; correction #%u)", have, want, when,
			        c->layer_scale_fixes);
		}
	}
	[layer retain];
	void (^fix)(void) = ^{
		layer.contentsScale = want;
		layer.magnificationFilter = kCAFilterNearest;
		layer.minificationFilter = kCAFilterNearest;
		atomic_store(&g_layer_scale_fix_pending, false);
		[layer release];
	};
	if ([NSThread isMainThread]) {
		fix();
	} else {
		dispatch_async(dispatch_get_main_queue(), fix);
	}
}

static bool
setup_external_window(struct comp_metal_compositor *c, NSView *external_view,
                      bool transparent_background)
{
	c->view = external_view;
	c->owns_window = false;

	if ([external_view.layer isKindOfClass:[CAMetalLayer class]]) {
		c->metal_layer = (CAMetalLayer *)external_view.layer;
	} else {
		// View doesn't have a CAMetalLayer (e.g. NSOpenGLView for GL apps).
		// Add a CAMetalLayer as a sublayer on top so both GL context and
		// Metal presentation can coexist.
		void (^setup_layer)(void) = ^{
			external_view.wantsLayer = YES;
			CAMetalLayer *layer = [CAMetalLayer layer];
			layer.device = c->device;
			layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
			layer.frame = external_view.bounds;
			layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
			[external_view.layer addSublayer:layer];
			c->metal_layer = layer;
		};
		if ([NSThread isMainThread]) {
			setup_layer();
		} else {
			dispatch_sync(dispatch_get_main_queue(), setup_layer);
		}
	}

	if (c->metal_layer == nil) {
		U_LOG_E("Failed to get CAMetalLayer from external view");
		return false;
	}

	c->metal_layer.device = c->device;
	c->metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
	c->metal_layer.framebufferOnly = NO; // Need shader read for blit

	if (transparent_background) {
		// External NSWindow is owned by the app — they're responsible for
		// setOpaque:NO + clear background. We only configure the layer the
		// compositor presents into.
		c->metal_layer.opaque = NO;
		U_LOG_W("Transparent background enabled: external CAMetalLayer set isOpaque=NO");
	}

	// Ensure Retina backing scale is applied so drawables are at physical
	// resolution (and the layer is never resampled — metal_sync_layer_scale).
	CGFloat scale = 1.0;
	if (external_view.window != nil) {
		metal_sync_layer_scale(c, external_view, "adopting the app's layer");
		scale = external_view.window.backingScaleFactor;
	} else {
		scale = [NSScreen mainScreen].backingScaleFactor;
	}
	c->metal_layer.contentsScale = scale;

	// Set initial drawableSize from the view's backing dimensions
	// so the first frame renders at the correct resolution.
	NSRect backing = [external_view convertRectToBacking:external_view.bounds];
	c->metal_layer.drawableSize = CGSizeMake(backing.size.width, backing.size.height);

	return true;
}

/*
 *
 * Swapchain functions
 *
 */

static void
metal_swapchain_destroy(struct xrt_swapchain *xsc)
{
	struct comp_metal_swapchain *msc = metal_swapchain(xsc);

	// #2621: this file is MRR — `= nil` releases nothing. Each image is +1
	// from newTextureWithDescriptor: in create_swapchain; nil (never created,
	// an early create failure) is a no-op release.
	for (uint32_t i = 0; i < msc->image_count; i++) {
		[msc->images[i] release];
		msc->images[i] = nil;
		// The native handle carries the second IOSurface reference (the
		// CFRetain in create_swapchain). A Vulkan client's import consumes it
		// (vk_create_image_from_native -> u_graphics_buffer_unref, which
		// CFReleases and NULLs this very slot); native Metal and GL-over-Metal
		// clients never do, so it is still ours here.
		if (msc->base.images[i].handle != NULL) {
			CFRelease((CFTypeRef)msc->base.images[i].handle);
			msc->base.images[i].handle = NULL;
		}
		if (msc->iosurfaces[i] != NULL) {
			CFRelease(msc->iosurfaces[i]);
			msc->iosurfaces[i] = NULL;
		}
	}

	free(msc);
}

static xrt_result_t
metal_swapchain_acquire_image(struct xrt_swapchain *xsc, uint32_t *out_index)
{
	struct comp_metal_swapchain *msc = metal_swapchain(xsc);

	// OpenXR permits up to image_count concurrently acquired images, so the
	// ring must be able to hand out every image before any is released. The
	// old (last_released_index + 1) % image_count handed the same index out
	// twice and the state tracker rejected it as a non-ready image (#1513).
	uint32_t index = 0;
	xrt_result_t xret = comp_swapchain_ring_acquire(&msc->ring, &index);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("No free Metal swapchain image: all %u are already acquired", msc->image_count);
		return xret;
	}

	*out_index = index;
	return XRT_SUCCESS;
}

static xrt_result_t
metal_swapchain_wait_image(struct xrt_swapchain *xsc, int64_t timeout_ns, uint32_t index)
{
	struct comp_metal_swapchain *msc = metal_swapchain(xsc);
	(void)timeout_ns;

	// The app owns these textures; there is no runtime-side GPU work to wait
	// on (the compositor samples them at layer_commit, after release). The
	// state tracker enforces the FIFO acquire->wait->release order, so this
	// only has to move the named image on and reject one that is not acquired.
	xrt_result_t xret = comp_swapchain_ring_wait(&msc->ring, index);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Wait on non-acquired Metal swapchain image index %u (image_count=%u)", index,
		        msc->image_count);
		return xret;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
metal_swapchain_release_image(struct xrt_swapchain *xsc, uint32_t index)
{
	struct comp_metal_swapchain *msc = metal_swapchain(xsc);

	xrt_result_t xret = comp_swapchain_ring_release(&msc->ring, index);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Release of non-waited Metal swapchain image index %u (image_count=%u)", index,
		        msc->image_count);
		return xret;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
metal_swapchain_barrier_image(struct xrt_swapchain *xsc, enum xrt_barrier_direction direction, uint32_t index)
{
	(void)xsc;
	(void)direction;
	(void)index;
	return XRT_SUCCESS;
}

static xrt_result_t
metal_swapchain_inc_image_use(struct xrt_swapchain *xsc, uint32_t index)
{
	(void)xsc;
	(void)index;
	return XRT_SUCCESS;
}

static xrt_result_t
metal_swapchain_dec_image_use(struct xrt_swapchain *xsc, uint32_t index)
{
	(void)xsc;
	(void)index;
	return XRT_SUCCESS;
}

/*
 *
 * xrt_compositor member functions
 *
 */

static xrt_result_t
metal_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                                  const struct xrt_swapchain_create_info *info,
                                                  struct xrt_swapchain_create_properties *xsccp)
{
	// Must agree with what metal_compositor_create_swapchain actually
	// allocates: one image for a static swapchain, triple buffering
	// otherwise (#1513).
	xsccp->image_count = comp_swapchain_image_count(info->create, 3);
	xsccp->extra_bits = (enum xrt_swapchain_usage_bits)0;
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_create_swapchain(struct xrt_compositor *xc,
                                   const struct xrt_swapchain_create_info *info,
                                   struct xrt_swapchain **out_xsc)
{
	struct comp_metal_compositor *c = metal_comp(xc);

	struct comp_metal_swapchain *msc = U_TYPED_CALLOC(struct comp_metal_swapchain);
	if (msc == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	msc->info = *info;
	// One image for a static swapchain, triple buffering otherwise (#1513).
	// Same helper metal_compositor_get_swapchain_create_properties uses, so
	// the advertised count and the allocated one cannot drift.
	msc->image_count = comp_swapchain_image_count(info->create, 3);
	comp_swapchain_ring_init(&msc->ring, msc->image_count);

	MTLPixelFormat format = xrt_format_to_metal(info->format);
	uint32_t bpp = metal_format_bytes_per_pixel(format);

	// Layered (arraySize>1) swapchains cannot be backed by a single-plane
	// IOSurface — a MTLTextureType2DArray needs `array_size` slices and an
	// IOSurface is a single 2D plane. Under single-pass-instanced the app
	// renders both eyes into slices 0/1 of one array texture and submits two
	// projection views with imageArrayIndex 0/1; the compositor samples the
	// slice (see the compose pass). Cross-API (Vulkan/MoltenVK) import of a
	// layered swapchain is not a supported path, so array swapchains skip the
	// IOSurface and allocate a plain array texture — the Metal native app gets
	// the id<MTLTexture> directly via comp_metal_swapchain_get_texture().
	const bool layered = info->array_size > 1;
	// Depth swapchains (XR_KHR_composition_layer_depth): a depth format can
	// neither be IOSurface-backed nor use shared storage on macOS, so it takes
	// the GPU-private, no-IOSurface path the layered branch below uses. The
	// compositor only ever reads one through a blit (ADR-046 3a cursor patch).
	const bool is_depth = format == MTLPixelFormatDepth32Float;

	for (uint32_t i = 0; i < msc->image_count; i++) {
		MTLTextureDescriptor *desc = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:format
		                                width:info->width
		                               height:info->height
		                            mipmapped:(info->mip_count > 1) ? YES : NO];
		// PixelFormatView lets the compositor sample an sRGB swapchain through a
		// UNORM view (sRGB passthrough — see the compose pass) without the GPU
		// auto-decoding sRGB->linear. The app's own render target keeps the sRGB
		// format, so its encoding (if any) is unchanged.
		desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
		             MTLTextureUsagePixelFormatView;
		desc.storageMode = MTLStorageModeShared;

		if (is_depth) {
			desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			desc.storageMode = MTLStorageModePrivate;
			if (layered) {
				desc.textureType = MTLTextureType2DArray;
				desc.arrayLength = info->array_size;
			}
			msc->iosurfaces[i] = NULL;
			msc->images[i] = [c->device newTextureWithDescriptor:desc];
			if (msc->images[i] == nil) {
				U_LOG_E("Failed to create depth swapchain image %u", i);
				metal_swapchain_destroy(&msc->base.base);
				return XRT_ERROR_ALLOCATION;
			}
			msc->base.images[i].handle = (xrt_graphics_buffer_handle_t)0;
			continue;
		}

		if (layered) {
			desc.textureType = MTLTextureType2DArray;
			desc.arrayLength = info->array_size;
			// Layered swapchains have no IOSurface backing (below) and no CPU
			// access path — keep them GPU-private. Shared-storage render
			// targets also break Unity's Metal RenderSurface machinery when a
			// client wraps slice views as XR render targets (the editor SEGVs
			// creating the surface's main texture — displayxr-unity#204).
			desc.storageMode = MTLStorageModePrivate;
			msc->iosurfaces[i] = NULL;
			msc->images[i] = [c->device newTextureWithDescriptor:desc];
			if (msc->images[i] == nil) {
				U_LOG_E("Failed to create layered swapchain image %u", i);
				metal_swapchain_destroy(&msc->base.base);
				return XRT_ERROR_ALLOCATION;
			}
			// No IOSurface native handle for layered swapchains.
			msc->base.images[i].handle = (xrt_graphics_buffer_handle_t)0;
			continue;
		}

		// Create IOSurface backing for cross-API sharing (Vulkan import)
		NSDictionary *props = @{
			(id)kIOSurfaceWidth: @(info->width),
			(id)kIOSurfaceHeight: @(info->height),
			(id)kIOSurfaceBytesPerElement: @(bpp),
			(id)kIOSurfacePixelFormat: @(metal_format_to_iosurface_fourcc(format)),
		};
		IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
		if (surface == NULL) {
			U_LOG_E("Failed to create IOSurface for swapchain image %u", i);
			metal_swapchain_destroy(&msc->base.base);
			return XRT_ERROR_ALLOCATION;
		}
		msc->iosurfaces[i] = surface;

		// Create MTLTexture from IOSurface (shared storage required)
		msc->images[i] = [c->device newTextureWithDescriptor:desc
		                                           iosurface:surface
		                                               plane:0];
		if (msc->images[i] == nil) {
			U_LOG_E("Failed to create swapchain image %u from IOSurface", i);
			metal_swapchain_destroy(&msc->base.base);
			return XRT_ERROR_ALLOCATION;
		}

		// Store IOSurfaceRef as native handle (for Vulkan import via MoltenVK)
		CFRetain(surface);
		msc->base.images[i].handle = (xrt_graphics_buffer_handle_t)surface;
	}

	// Set up vtable
	msc->base.base.destroy = metal_swapchain_destroy;
	msc->base.base.acquire_image = metal_swapchain_acquire_image;
	msc->base.base.wait_image = metal_swapchain_wait_image;
	msc->base.base.release_image = metal_swapchain_release_image;
	msc->base.base.barrier_image = metal_swapchain_barrier_image;
	msc->base.base.inc_image_use = metal_swapchain_inc_image_use;
	msc->base.base.dec_image_use = metal_swapchain_dec_image_use;
	msc->base.base.image_count = msc->image_count;
	msc->base.base.reference.count = 1;

	*out_xsc = &msc->base.base;

	U_LOG_I("Created Metal swapchain: %ux%u format=%d images=%u",
	        info->width, info->height, (int)info->format, msc->image_count);

	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_import_swapchain(struct xrt_compositor *xc,
                                   const struct xrt_swapchain_create_info *info,
                                   struct xrt_image_native *native_images,
                                   uint32_t image_count,
                                   struct xrt_swapchain **out_xsc)
{
	return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
}

static xrt_result_t
metal_compositor_import_fence(struct xrt_compositor *xc,
                               xrt_graphics_sync_handle_t handle,
                               struct xrt_compositor_fence **out_xcf)
{
	return XRT_ERROR_FENCE_CREATE_FAILED;
}

static xrt_result_t
metal_compositor_create_semaphore(struct xrt_compositor *xc,
                                   xrt_graphics_sync_handle_t *out_handle,
                                   struct xrt_compositor_semaphore **out_xcsem)
{
	return XRT_ERROR_FENCE_CREATE_FAILED;
}

static xrt_result_t
metal_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	U_LOG_I("Metal compositor session begin - window=%p, owns_window=%d",
	        (__bridge void *)c->window, c->owns_window);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_end_session(struct xrt_compositor *xc)
{
	U_LOG_I("Metal compositor session end");
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_predict_frame(struct xrt_compositor *xc,
                                int64_t *out_frame_id,
                                int64_t *out_wake_time_ns,
                                int64_t *out_predicted_gpu_time_ns,
                                int64_t *out_predicted_display_time_ns,
                                int64_t *out_predicted_display_period_ns)
{
	struct comp_metal_compositor *c = metal_comp(xc);

	os_mutex_lock(&c->mutex);

	c->frame_id++;
	*out_frame_id = c->frame_id;

	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	int64_t period_ns = (int64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate);

	// SCOPE NOTE (#206 on macOS): the app's predicted display time is still a
	// fixed two-period guess (now with the screen's real period). The present
	// feedback (metal_pf_*) only sets the DP's weave->scanout horizon; it does
	// NOT feed this value, so xrLocateViews at the app's display time is not
	// measured-accurate. Deliberately out of scope; see PR #3074.
	*out_predicted_display_time_ns = now_ns + period_ns * 2;
	*out_predicted_display_period_ns = period_ns;
	*out_wake_time_ns = now_ns;
	*out_predicted_gpu_time_ns = period_ns;

	c->last_display_time_ns = (uint64_t)*out_predicted_display_time_ns;

	os_mutex_unlock(&c->mutex);

	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_wait_frame(struct xrt_compositor *xc,
                             int64_t *out_frame_id,
                             int64_t *out_predicted_display_time_ns,
                             int64_t *out_predicted_display_period_ns)
{
	struct comp_metal_compositor *c = metal_comp(xc);

	os_mutex_lock(&c->mutex);

	// Under the lock: the commit thread re-reads the screen's rate.
	int64_t period_ns = (int64_t)(U_TIME_1S_IN_NS / c->display_refresh_rate);

	c->frame_id++;
	*out_frame_id = c->frame_id;

	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	// Same fixed two-period guess as predict_frame; see the scope note there.
	*out_predicted_display_time_ns = now_ns + period_ns * 2;
	*out_predicted_display_period_ns = period_ns;

	c->last_display_time_ns = (uint64_t)*out_predicted_display_time_ns;

	os_mutex_unlock(&c->mutex);

	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_mark_frame(struct xrt_compositor *xc,
                             int64_t frame_id,
                             enum xrt_compositor_frame_point point,
                             int64_t when_ns)
{
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	return XRT_SUCCESS;
}

/*
 *
 * Layer accumulation
 *
 */

static xrt_result_t
metal_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_begin(&c->layer_accum, data);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_layer_projection(struct xrt_compositor *xc,
                                   struct xrt_device *xdev,
                                   struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                   const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_projection(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_layer_projection_depth(struct xrt_compositor *xc,
                                         struct xrt_device *xdev,
                                         struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                         struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                         const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_projection_depth(&c->layer_accum, xsc, d_xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_layer_quad(struct xrt_compositor *xc,
                             struct xrt_device *xdev,
                             struct xrt_swapchain *xsc,
                             const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_quad(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * KHR cube / cylinder / equirect(1,2) layers (#1547, same gap as the GL lane
 * in #1544).
 *
 * The instance advertises the KHR layer extensions instance-wide — this build
 * ships XR_KHR_composition_layer_cylinder and _equirect2 (their
 * XRT_FEATURE_OPENXR_LAYER_* options default ON; the cube and equirect1 ones
 * default OFF but are plain CMake switches). A NULL slot here is therefore not
 * "unsupported" — it is a call through a null function pointer inside
 * xrEndFrame. A NULL slot must fail the layer, not the process; all four are
 * wired so no build configuration can put the crash back.
 *
 * Accumulate-only, exactly like gl/d3d11/d3d12/vk_native. The Metal render
 * path filters on PROJECTION/PROJECTION_DEPTH/ZONE_3D/LOCAL_2D/WINDOW_SPACE,
 * so these shapes are accumulated and never drawn. Conformance needs
 * xrEndFrame to succeed. Once-latched U_LOG_I per type.
 */
static xrt_result_t
metal_compositor_layer_cube(struct xrt_compositor *xc,
                            struct xrt_device *xdev,
                            struct xrt_swapchain *xsc,
                            const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("Metal compositor: cube layers are accepted but not drawn (#1547)");
		noted = true;
	}
	comp_layer_accum_cube(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_layer_cylinder(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc,
                                const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("Metal compositor: cylinder layers are accepted but not drawn (#1547)");
		noted = true;
	}
	comp_layer_accum_cylinder(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_layer_equirect1(struct xrt_compositor *xc,
                                 struct xrt_device *xdev,
                                 struct xrt_swapchain *xsc,
                                 const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("Metal compositor: equirect1 layers are accepted but not drawn (#1547)");
		noted = true;
	}
	comp_layer_accum_equirect1(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
metal_compositor_layer_equirect2(struct xrt_compositor *xc,
                                 struct xrt_device *xdev,
                                 struct xrt_swapchain *xsc,
                                 const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("Metal compositor: equirect2 layers are accepted but not drawn (#1547)");
		noted = true;
	}
	comp_layer_accum_equirect2(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * Window-space layer (XR_DXR_win32_window_binding). Positioned in fractional
 * window coordinates with per-eye horizontal disparity shift. Mirrors
 * d3d11_compositor_layer_window_space — here we just accumulate; rendering
 * happens later in the per-tile pass (search for `XRT_LAYER_WINDOW_SPACE`
 * in this file).
 */
static xrt_result_t
metal_compositor_layer_window_space(struct xrt_compositor *xc,
                                     struct xrt_device *xdev,
                                     struct xrt_swapchain *xsc,
                                     const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_window_space(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * Local-2D layer (XR_DXR_local_3d_zone v3, #439 Phase 3). Post-weave 2D
 * content at a client-window pixel rect, mask-gated. Here we just
 * accumulate; the Metal consumer (flatten + masked composite) runs in
 * layer_commit — search for `XRT_LAYER_LOCAL_2D` in this file.
 */
static xrt_result_t
metal_compositor_layer_local_2d(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc,
                                const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_local_2d(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * 3D display zone layer (XR_DXR_display_zones, ADR-027) — multi-swapchain
 * accumulate like projection; consumed by the zones-frame branch of
 * layer_commit (zone rect scaled into the window-spanning atlas tile).
 */
static xrt_result_t
metal_compositor_layer_zone_3d(struct xrt_compositor *xc,
                               struct xrt_device *xdev,
                               struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                               const struct xrt_layer_data *data)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_layer_accum_zone_3d(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * Update the HUD overlay text (throttled, main-thread safe).
 */
static void
metal_compositor_render_hud(struct comp_metal_compositor *c, float dt,
                            id<MTLCommandBuffer> cmd_buf, id<MTLTexture> output_texture)
{
	if (c->hud == NULL || !u_hud_is_visible() || output_texture == nil) {
		return;
	}

	// Smooth frame time (every frame for accuracy)
	float dt_ms = dt * 1000.0f;
	if (dt_ms > 0.0f) {
		c->smoothed_frame_time_ms = c->smoothed_frame_time_ms * 0.9f + dt_ms * 0.1f;
	}
	float fps = (c->smoothed_frame_time_ms > 0.0f) ? (1000.0f / c->smoothed_frame_time_ms) : 0.0f;

	// Display dimensions from sys_info
	float disp_w_mm = 0, disp_h_mm = 0;
	float nom_x = 0, nom_y = 0, nom_z = 600.0f;
	if (c->sys_info != NULL) {
		disp_w_mm = c->sys_info->display_width_m * 1000.0f;
		disp_h_mm = c->sys_info->display_height_m * 1000.0f;
		nom_y = c->sys_info->nominal_viewer_y_m * 1000.0f;
		nom_z = c->sys_info->nominal_viewer_z_m * 1000.0f;
	}

	// Eye positions from display processor (fallback to nominal stereo)
	struct xrt_eye_positions eye_pos = {0};
	bool have_eyes = false;
	if (c->display_processor != NULL) {
		have_eyes = xrt_display_processor_metal_get_predicted_eye_positions(
		    c->display_processor, &eye_pos) && eye_pos.valid;
	}
	if (!have_eyes) {
		eye_pos.count = 2;
		eye_pos.eyes[0] = (struct xrt_eye_position){-0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
		eye_pos.eyes[1] = (struct xrt_eye_position){ 0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
	}

	// Window dimensions (from actual window backing, not drawable)
	uint32_t win_w = (uint32_t)output_texture.width;
	uint32_t win_h = (uint32_t)output_texture.height;
	if (c->window != nil) {
		NSRect backing = [c->window.contentView convertRectToBacking:c->window.contentView.bounds];
		win_w = (uint32_t)backing.size.width;
		win_h = (uint32_t)backing.size.height;
	}

	// Fill HUD data
	struct u_hud_data data = {0};
	data.device_name = (c->xdev != NULL) ? c->xdev->str : "Unknown";
	data.fps = fps;
	data.frame_time_ms = c->smoothed_frame_time_ms;
	data.mode_3d = c->hardware_display_3d;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count) {
			data.rendering_mode_name = c->xdev->rendering_modes[idx].mode_name;
		}
	}
	data.render_width = c->view_width;
	data.render_height = c->view_height;
	if (c->xdev != NULL && c->xdev->rendering_mode_count > 0) {
		u_tiling_compute_system_atlas(c->xdev->rendering_modes, u_device_rendering_modes_envelope_count(c->xdev),
		                              &data.swapchain_width, &data.swapchain_height);
	}
	data.window_width = win_w;
	data.window_height = win_h;
	data.display_width_mm = disp_w_mm;
	data.display_height_mm = disp_h_mm;
	data.nominal_x = nom_x;
	data.nominal_y = nom_y;
	data.nominal_z = nom_z;
	data.eye_count = eye_pos.count;
	for (uint32_t e = 0; e < eye_pos.count && e < 8; e++) {
		data.eyes[e].x = eye_pos.eyes[e].x * 1000.0f;
		data.eyes[e].y = eye_pos.eyes[e].y * 1000.0f;
		data.eyes[e].z = eye_pos.eyes[e].z * 1000.0f;
	}
	data.eye_tracking_active = eye_pos.is_tracking;

#ifdef XRT_BUILD_DRIVER_QWERTY
	if (c->xsysd != NULL) {
		struct xrt_pose qwerty_pose;
		if (qwerty_get_hmd_pose(c->xsysd->xdevs, c->xsysd->xdev_count, &qwerty_pose)) {
			data.vdisp_x = qwerty_pose.position.x;
			data.vdisp_y = qwerty_pose.position.y;
			data.vdisp_z = qwerty_pose.position.z;
			struct xrt_vec3 fwd_in = {0, 0, -1};
			struct xrt_vec3 fwd_out;
			math_quat_rotate_vec3(&qwerty_pose.orientation, &fwd_in, &fwd_out);
			data.forward_x = fwd_out.x;
			data.forward_y = fwd_out.y;
			data.forward_z = fwd_out.z;
		}

		struct qwerty_view_state ss;
		if (qwerty_get_view_state(c->xsysd->xdevs, c->xsysd->xdev_count, &ss)) {
			data.camera_mode = ss.camera_mode;
			data.ipd_factor = ss.ipd_factor;
			data.parallax_factor = ss.parallax_factor;
			data.inv_convergence_distance = ss.inv_convergence_distance;
			data.half_tan_vfov = ss.half_tan_vfov;
			data.m2v = ss.m2v;
			data.virtual_display_height = ss.virtual_display_height;
			data.perspective_factor = ss.perspective_factor;
			data.nominal_viewer_z = ss.nominal_viewer_z;
			data.screen_height_m = ss.screen_height_m;
		}
	}
#endif

	bool dirty = u_hud_update(c->hud, &data);

	// Lazy-create Metal texture
	if (c->hud_texture == nil) {
		uint32_t hud_w = u_hud_get_width(c->hud);
		uint32_t hud_h = u_hud_get_height(c->hud);
		MTLTextureDescriptor *desc = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
		                                width:hud_w
		                               height:hud_h
		                            mipmapped:NO];
		desc.usage = MTLTextureUsageShaderRead;
		desc.storageMode = MTLStorageModeShared;
		c->hud_texture = [c->device newTextureWithDescriptor:desc];
		dirty = true;
	}

	// Upload pixels if changed
	if (dirty && c->hud_texture != nil) {
		uint32_t hud_w = u_hud_get_width(c->hud);
		uint32_t hud_h = u_hud_get_height(c->hud);
		MTLRegion region = MTLRegionMake2D(0, 0, hud_w, hud_h);
		[c->hud_texture replaceRegion:region
		                  mipmapLevel:0
		                    withBytes:u_hud_get_pixels(c->hud)
		                  bytesPerRow:hud_w * 4];
	}

	// Blit HUD to bottom-left of output with alpha blending.
	// Scale down if HUD would exceed 50% of output width.
	uint32_t hud_w = u_hud_get_width(c->hud);
	uint32_t hud_h = u_hud_get_height(c->hud);
	uint32_t out_w = (uint32_t)output_texture.width;
	uint32_t out_h = (uint32_t)output_texture.height;
	uint32_t margin = 10;
	float scale = 1.0f;
	float max_frac = 0.5f;
	if (hud_w > (uint32_t)(out_w * max_frac)) {
		scale = (out_w * max_frac) / (float)hud_w;
	}
	uint32_t draw_w = (uint32_t)(hud_w * scale);
	uint32_t draw_h = (uint32_t)(hud_h * scale);

	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	pass.colorAttachments[0].texture = output_texture;
	pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;

	id<MTLRenderCommandEncoder> encoder = [cmd_buf renderCommandEncoderWithDescriptor:pass];
	[encoder setRenderPipelineState:c->hud_blit_pipeline];
	[encoder setFragmentTexture:c->hud_texture atIndex:0];
	[encoder setFragmentSamplerState:c->sampler_linear atIndex:0];

	MTLViewport vp;
	vp.originX = margin;
	vp.originY = (out_h > draw_h + margin) ? (out_h - draw_h - margin) : 0;
	vp.width = draw_w;
	vp.height = draw_h;
	vp.znear = 0;
	vp.zfar = 1;
	[encoder setViewport:vp];

	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[encoder endEncoding];
}

// Blit the content region of c->atlas_texture (tile_columns × view_width
// by tile_rows × view_height — what the app actually wrote, matching what
// the compositor crops and hands to the DP) into a shared MTLBuffer, swap
// BGRA→RGBA, and write @p path as PNG. Caller must have already committed
// @p render_cmd_buf — we waitUntilCompleted on it for sync.
static bool
metal_compositor_capture_atlas_to_png(struct comp_metal_compositor *c,
                                      id<MTLCommandBuffer> render_cmd_buf,
                                      const char *path)
{
	if (c->atlas_texture == nil || c->tile_columns == 0 || c->tile_rows == 0 ||
	    c->view_width == 0 || c->view_height == 0) {
		return false;
	}

	bool ok = false;
	@autoreleasepool {
		uint32_t content_w = c->tile_columns * c->view_width;
		uint32_t content_h = c->tile_rows * c->view_height;
		// Clamp to the allocated atlas in case a mode switch produces
		// a content region larger than the worst-case pre-allocation.
		if (content_w > (uint32_t)c->atlas_texture.width) {
			content_w = (uint32_t)c->atlas_texture.width;
		}
		if (content_h > (uint32_t)c->atlas_texture.height) {
			content_h = (uint32_t)c->atlas_texture.height;
		}

		size_t row_pitch = (size_t)content_w * 4;
		size_t buf_bytes = row_pitch * content_h;
		id<MTLBuffer> staging = [c->device newBufferWithLength:buf_bytes
		                                               options:MTLResourceStorageModeShared];
		if (staging == nil) {
			return false;
		}

		// Render cmd_buf was already committed; wait for it so the
		// atlas contents are visible before we blit them out.
		[render_cmd_buf waitUntilCompleted];

		id<MTLCommandBuffer> blit_cb = [c->command_queue commandBuffer];
		id<MTLBlitCommandEncoder> blit = [blit_cb blitCommandEncoder];
		[blit copyFromTexture:c->atlas_texture
		          sourceSlice:0
		          sourceLevel:0
		         sourceOrigin:MTLOriginMake(0, 0, 0)
		           sourceSize:MTLSizeMake(content_w, content_h, 1)
		             toBuffer:staging
		    destinationOffset:0
		destinationBytesPerRow:row_pitch
		destinationBytesPerImage:buf_bytes];
		[blit endEncoding];
		[blit_cb commit];
		[blit_cb waitUntilCompleted];

		// Atlas format is BGRA8Unorm — swap into RGBA for stbi_write_png.
		uint8_t *bgra = (uint8_t *)staging.contents;
		uint8_t *rgba = malloc(buf_bytes);
		// Force opaque: swapchain alpha is undefined for display output, and
		// left as-is the PNG renders transparent/black (issue #425).
		//
		// DXR_ATLAS_CAPTURE_RAW_ALPHA=1 keeps the atlas's true alpha, which
		// the OpenXR §10.6.2 opaque-cover check has to read back (0 = the
		// fix is missing, 255 = present). Stamping 255 unconditionally made
		// that acceptance leg unable to fail. Default is unchanged.
		const bool raw_alpha = u_image_capture_raw_alpha();
		if (rgba != NULL) {
			for (size_t i = 0; i < buf_bytes; i += 4) {
				rgba[i + 0] = bgra[i + 2];
				rgba[i + 1] = bgra[i + 1];
				rgba[i + 2] = bgra[i + 0];
				rgba[i + 3] = raw_alpha ? bgra[i + 3] : 255;
			}
			ok = stbi_write_png(path, (int)content_w, (int)content_h, 4, rgba, (int)row_pitch) != 0;
			free(rgba);
		}
		// #2624: +1 from newBufferWithLength: (MRR file). The blit that wrote
		// it has completed (waitUntilCompleted above) and `bgra` is not read
		// past this point.
		[staging release];
	}
	return ok;
}

// Run the capture readback if the per-frame intent matches @p mode_filter.
// Caller passes the in-flight render cmd_buf; capture waits on it before
// the blit-out so the atlas contents are visible.
static void
metal_compositor_dispatch_capture(struct comp_metal_compositor *c,
                                   id<MTLCommandBuffer> render_cmd_buf,
                                   uint32_t mode_filter)
{
	if (!u_capture_intent_should_capture(&c->capture_intent, mode_filter)) {
		return;
	}
	bool ok = metal_compositor_capture_atlas_to_png(c, render_cmd_buf,
	                                                 c->capture_intent.path);
	if (ok) {
		U_LOG_I("Atlas captured (mode=%u) to %s",
		        c->capture_intent.mode, c->capture_intent.path);
	} else {
		U_LOG_W("Atlas capture failed (mode=%u path=%s)",
		        c->capture_intent.mode, c->capture_intent.path);
	}
	u_capture_intent_complete(&c->capture_intent, &c->mcp_capture, ok);
}

/*
 *
 * Local 2D/3D zone consumer (#439 Phase 3)
 *
 */

/*!
 * Best available client-window backing dimensions. Order: the bound NSView's
 * backing size (handle + texture apps pass a real view), the active mask dims,
 * the output texture itself (handle apps: drawable == window).
 */
static bool
metal_window_backing_dims(struct comp_metal_compositor *c,
                          id<MTLTexture> output_texture,
                          uint32_t *out_w,
                          uint32_t *out_h)
{
	if (c->view != nil) {
		NSRect backing = [c->view convertRectToBacking:c->view.bounds];
		if (backing.size.width > 0 && backing.size.height > 0) {
			*out_w = (uint32_t)backing.size.width;
			*out_h = (uint32_t)backing.size.height;
			return true;
		}
	}
	if (c->zone_mask_active != NULL && c->zone_mask_active->w > 0 && c->zone_mask_active->h > 0) {
		*out_w = c->zone_mask_active->w;
		*out_h = c->zone_mask_active->h;
		return true;
	}
	if (output_texture != nil) {
		*out_w = (uint32_t)output_texture.width;
		*out_h = (uint32_t)output_texture.height;
		return true;
	}
	return false;
}

/*!
 * #439 Phase 2 rule, uniform across explicit and implicit masks: while a
 * mask is active the effective canvas is the client-window rect (top-left
 * anchored), regardless of any xrSetSharedTextureOutputRectDXR call.
 * Mirrors d3d11_effective_canvas.
 */
/*!
 * Debug-only weave test pattern, DXR_DEBUG_ATLAS_PATTERN=lr_white_black.
 *
 * Returns a texture the size of the cropped DP input (cols x rows tiles of
 * view_w x view_h) with tile 0 (the left view) pure white and every other tile
 * pure black, opaque — handed to the DP in place of the app's atlas, so a
 * weave can be judged on a known input inside the app's own process / route /
 * window. Built once per size (CPU pattern, one buffer-to-texture blit),
 * cached; nil when the knob is off (the default, zero cost). One WARN.
 */
static id<MTLTexture>
metal_debug_atlas_pattern(struct comp_metal_compositor *c,
                          id<MTLCommandBuffer> cmd_buf,
                          uint32_t cols,
                          uint32_t rows,
                          uint32_t view_w,
                          uint32_t view_h)
{
	static int enabled = -1;
	if (enabled < 0) {
		const char *e = getenv("DXR_DEBUG_ATLAS_PATTERN");
		enabled = (e != NULL && strcmp(e, "lr_white_black") == 0) ? 1 : 0;
		if (enabled) {
			U_LOG_W("DXR_DEBUG_ATLAS_PATTERN=lr_white_black: the DP weaves a TEST PATTERN (left view white, "
			        "right view black), not the app's content — debug only");
		}
	}
	if (!enabled || cols == 0 || rows == 0 || view_w == 0 || view_h == 0) {
		return nil;
	}
	static id<MTLTexture> tex = nil;
	static id<MTLDevice> tex_device = nil;
	static uint32_t tex_cols = 0, tex_rows = 0, tex_vw = 0, tex_vh = 0;
	const uint32_t w = cols * view_w;
	const uint32_t h = rows * view_h;
	if (tex != nil && tex_device == c->device && tex_cols == cols && tex_rows == rows && tex_vw == view_w &&
	    tex_vh == view_h) {
		return tex;
	}
	[tex release];
	tex = nil;

	const size_t row_bytes = (size_t)w * 4;
	id<MTLBuffer> buf = [c->device newBufferWithLength:row_bytes * h options:MTLResourceStorageModeShared];
	if (buf == nil) {
		return nil;
	}
	uint8_t *px = (uint8_t *)buf.contents;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			const bool white = (x / view_w) == 0 && (y / view_h) == 0; // tile 0
			uint8_t *p = px + (size_t)y * row_bytes + (size_t)x * 4;   // BGRA8
			p[0] = p[1] = p[2] = white ? 255 : 0;
			p[3] = 255;
		}
	}
	MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                                width:w
	                                                                               height:h
	                                                                            mipmapped:NO];
	desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	desc.storageMode = MTLStorageModePrivate;
	tex = [c->device newTextureWithDescriptor:desc];
	if (tex == nil) {
		[buf release];
		return nil;
	}
	id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
	[blit copyFromBuffer:buf
	           sourceOffset:0
	      sourceBytesPerRow:row_bytes
	    sourceBytesPerImage:row_bytes * h
	             sourceSize:MTLSizeMake(w, h, 1)
	              toTexture:tex
	       destinationSlice:0
	       destinationLevel:0
	      destinationOrigin:MTLOriginMake(0, 0, 0)];
	[blit endEncoding];
	[buf release]; // the command buffer retains it until the copy completes
	tex_device = c->device;
	tex_cols = cols;
	tex_rows = rows;
	tex_vw = view_w;
	tex_vh = view_h;
	U_LOG_W("DXR_DEBUG_ATLAS_PATTERN: pattern %ux%u (%ux%u tiles of %ux%u; tile 0 white, rest black)", w, h, cols,
	        rows, view_w, view_h);
	return tex;
}

static struct u_canvas_rect
metal_effective_canvas(struct comp_metal_compositor *c,
                       id<MTLTexture> output_texture,
                       bool mask_active)
{
	if (!mask_active) {
		return (struct u_canvas_rect){0};
	}

	struct u_canvas_rect r = {0};
	uint32_t w = 0;
	uint32_t h = 0;
	if (metal_window_backing_dims(c, output_texture, &w, &h)) {
		r.valid = true;
		r.x = 0;
		r.y = 0;
		r.w = w;
		r.h = h;
	}
	return r;
}

/*!
 * Rasterize the implicit Tier-2-style mask from the frame's Local2D layer
 * rects: M=1 everywhere, M=0 inside the union of the rects (Q3). CPU fill +
 * replaceRegion; re-rasterized only when the rect set or dims change.
 * Returns the mask texture or nil on failure.
 */
static id<MTLTexture>
metal_update_implicit_mask(struct comp_metal_compositor *c,
                           const struct xrt_rect *rects,
                           uint32_t rect_count,
                           uint32_t w,
                           uint32_t h)
{
	if (w == 0 || h == 0 || rect_count == 0) {
		return nil;
	}

	bool dirty = (c->implicit_mask_tex == nil) || c->implicit_mask_w != w || c->implicit_mask_h != h ||
	             c->implicit_rect_count != rect_count;
	for (uint32_t i = 0; !dirty && i < rect_count; i++) {
		if (memcmp(&c->implicit_rects[i], &rects[i], sizeof(rects[i])) != 0) {
			dirty = true;
		}
	}
	if (!dirty) {
		return c->implicit_mask_tex;
	}

	if (c->implicit_mask_tex == nil || c->implicit_mask_w != w || c->implicit_mask_h != h) {
		[c->implicit_mask_tex release];
		c->implicit_mask_tex = nil;
		free(c->implicit_mask_bytes);
		c->implicit_mask_bytes = NULL;

		MTLTextureDescriptor *desc =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
		                                                       width:w
		                                                      height:h
		                                                   mipmapped:NO];
		desc.usage = MTLTextureUsageShaderRead;
		desc.storageMode = MTLStorageModeShared;
		c->implicit_mask_tex = [c->device newTextureWithDescriptor:desc];
		c->implicit_mask_bytes = (uint8_t *)malloc((size_t)w * h);
		if (c->implicit_mask_tex == nil || c->implicit_mask_bytes == NULL) {
			U_LOG_E("Failed to allocate implicit zone mask (%ux%u)", w, h);
			[c->implicit_mask_tex release];
			c->implicit_mask_tex = nil;
			free(c->implicit_mask_bytes);
			c->implicit_mask_bytes = NULL;
			return nil;
		}
		c->implicit_mask_w = w;
		c->implicit_mask_h = h;
	}

	memset(c->implicit_mask_bytes, 0xFF, (size_t)w * h);
	for (uint32_t i = 0; i < rect_count; i++) {
		int32_t x0 = rects[i].offset.w;
		int32_t y0 = rects[i].offset.h;
		int32_t x1 = x0 + rects[i].extent.w;
		int32_t y1 = y0 + rects[i].extent.h;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > (int32_t)w) x1 = (int32_t)w;
		if (y1 > (int32_t)h) y1 = (int32_t)h;
		for (int32_t y = y0; y < y1; y++) {
			memset(c->implicit_mask_bytes + (size_t)y * w + x0, 0x00, (size_t)(x1 > x0 ? x1 - x0 : 0));
		}
	}

	[c->implicit_mask_tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
	                        mipmapLevel:0
	                          withBytes:c->implicit_mask_bytes
	                        bytesPerRow:w];

	memcpy(c->implicit_rects, rects, sizeof(rects[0]) * rect_count);
	c->implicit_rect_count = rect_count;

	U_LOG_I("Implicit zone mask rasterized: %ux%u, %u layer rect(s)", w, h, rect_count);
	return c->implicit_mask_tex;
}

/*!
 * XR_DXR_display_zones (ADR-027) — (re)rasterize the AUTO wish: union of the
 * frame's zone rects, BINARY (#800/#801 — the wish is HARDWARE-only and
 * hard-edged by default; the old implicit 16px distance feather leaked
 * cosmetic fractional M into the published wish and vignetted the composite
 * at window edges). M=255 inside every zone rect, 0 outside. CPU fill +
 * replaceRegion like the implicit mask. The same texture is the MODE_ZONES
 * composite's weave gate and the published wish when no explicit wish is
 * staged; cosmetic feather (XrDisplayZoneFeatherDXR, #803) rasters into its
 * own texture and never enters this one.
 * Re-rasterized only when the rect set or dims change. Returns the wish
 * texture or nil on failure.
 */
static id<MTLTexture>
metal_update_zone_wish_mask(struct comp_metal_compositor *c,
                            const struct xrt_rect *rects,
                            uint32_t rect_count,
                            uint32_t w,
                            uint32_t h)
{
	if (w == 0 || h == 0 || rect_count == 0) {
		return nil;
	}

	bool dirty = (c->wish_mask_tex == nil) || c->wish_mask_w != w || c->wish_mask_h != h ||
	             c->wish_rect_count != rect_count;
	for (uint32_t i = 0; !dirty && i < rect_count; i++) {
		if (memcmp(&c->wish_rects[i], &rects[i], sizeof(rects[i])) != 0) {
			dirty = true;
		}
	}
	if (!dirty) {
		return c->wish_mask_tex;
	}

	if (c->wish_mask_tex == nil || c->wish_mask_w != w || c->wish_mask_h != h) {
		[c->wish_mask_tex release];
		c->wish_mask_tex = nil;
		free(c->wish_mask_bytes);
		c->wish_mask_bytes = NULL;

		MTLTextureDescriptor *desc =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
		                                                       width:w
		                                                      height:h
		                                                   mipmapped:NO];
		desc.usage = MTLTextureUsageShaderRead;
		desc.storageMode = MTLStorageModeShared;
		c->wish_mask_tex = [c->device newTextureWithDescriptor:desc];
		c->wish_mask_bytes = (uint8_t *)malloc((size_t)w * h);
		if (c->wish_mask_tex == nil || c->wish_mask_bytes == NULL) {
			U_LOG_E("Failed to allocate zone wish mask (%ux%u)", w, h);
			[c->wish_mask_tex release];
			c->wish_mask_tex = nil;
			free(c->wish_mask_bytes);
			c->wish_mask_bytes = NULL;
			return nil;
		}
		c->wish_mask_w = w;
		c->wish_mask_h = h;
	}

	// M=0 everywhere (no 3D wish), then M=255 across every zone rect —
	// binary, no rings/ramps (#800/#801).
	memset(c->wish_mask_bytes, 0x00, (size_t)w * h);
	for (uint32_t i = 0; i < rect_count; i++) {
		int32_t rx0 = rects[i].offset.w;
		int32_t ry0 = rects[i].offset.h;
		int32_t rx1 = rx0 + rects[i].extent.w;
		int32_t ry1 = ry0 + rects[i].extent.h;
		if (rx1 <= rx0 || ry1 <= ry0) {
			continue;
		}
		int32_t ex0 = rx0 < 0 ? 0 : rx0;
		int32_t ey0 = ry0 < 0 ? 0 : ry0;
		int32_t ex1 = rx1 > (int32_t)w ? (int32_t)w : rx1;
		int32_t ey1 = ry1 > (int32_t)h ? (int32_t)h : ry1;
		for (int32_t y = ey0; y < ey1; y++) {
			if (ex1 > ex0) {
				memset(c->wish_mask_bytes + (size_t)y * w + ex0, 0xFF, (size_t)(ex1 - ex0));
			}
		}
	}

	[c->wish_mask_tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
	                    mipmapLevel:0
	                      withBytes:c->wish_mask_bytes
	                    bytesPerRow:w];

	memcpy(c->wish_rects, rects, sizeof(rects[0]) * rect_count);
	c->wish_rect_count = rect_count;
	c->zone_publish_seq++; // #224 P4: new wish content generation for the DP publish

	U_LOG_W("Metal zone wish mask (auto): %ux%u, %u zone rect(s), binary", w, h, rect_count);
	return c->wish_mask_tex;
}

/*!
 * XR_DXR_display_zones (#800/#803) — (re)rasterize the zones COMPOSITE mask
 * with PER-ZONE opt-in feather (XrDisplayZoneFeatherDXR) into its own CPU
 * buffer + texture. M=0 outside every zone; each zone draws hard (M=255,
 * feather_px[i] <= 0 — the default) or with its own TRUE per-pixel inward
 * distance ramp clamp(dist_inside/radius) (the Metal CPU idiom — smoother
 * than the GPU legs' stepped rings, same footprint), folded in with max()
 * across overlapping zones. Only called when a frame's zones request
 * feather — all-hard frames sample the binary wish raster instead, and the
 * published wish stays binary regardless (cosmetics never enter the wish).
 * No zone_publish_seq bump: composite-only, never published. Dirty-checked
 * on the rect set + radii + dims. Returns the feather texture or nil on
 * failure (caller falls back to the binary mask — hard edges, never a lost
 * frame).
 */
static id<MTLTexture>
metal_update_zone_feather_mask(struct comp_metal_compositor *c,
                               const struct xrt_rect *rects,
                               const float *feather_px,
                               uint32_t rect_count,
                               uint32_t w,
                               uint32_t h)
{
	if (w == 0 || h == 0 || rect_count == 0) {
		return nil;
	}

	bool dirty = (c->feather_mask_tex == nil) || c->feather_mask_w != w || c->feather_mask_h != h ||
	             c->feather_rect_count != rect_count;
	for (uint32_t i = 0; !dirty && i < rect_count; i++) {
		if (memcmp(&c->feather_rects[i], &rects[i], sizeof(rects[i])) != 0 ||
		    c->feather_radii[i] != feather_px[i]) {
			dirty = true;
		}
	}
	if (!dirty) {
		return c->feather_mask_tex;
	}

	if (c->feather_mask_tex == nil || c->feather_mask_w != w || c->feather_mask_h != h) {
		[c->feather_mask_tex release];
		c->feather_mask_tex = nil;
		free(c->feather_mask_bytes);
		c->feather_mask_bytes = NULL;

		MTLTextureDescriptor *desc =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
		                                                       width:w
		                                                      height:h
		                                                   mipmapped:NO];
		desc.usage = MTLTextureUsageShaderRead;
		desc.storageMode = MTLStorageModeShared;
		c->feather_mask_tex = [c->device newTextureWithDescriptor:desc];
		c->feather_mask_bytes = (uint8_t *)malloc((size_t)w * h);
		if (c->feather_mask_tex == nil || c->feather_mask_bytes == NULL) {
			U_LOG_E("Failed to allocate zone feather mask (%ux%u)", w, h);
			[c->feather_mask_tex release];
			c->feather_mask_tex = nil;
			free(c->feather_mask_bytes);
			c->feather_mask_bytes = NULL;
			return nil;
		}
		c->feather_mask_w = w;
		c->feather_mask_h = h;
	}

	memset(c->feather_mask_bytes, 0x00, (size_t)w * h);
	for (uint32_t i = 0; i < rect_count; i++) {
		const float radius = feather_px[i];
		const bool feathered = radius > 0.0f;
		int32_t rx0 = rects[i].offset.w;
		int32_t ry0 = rects[i].offset.h;
		int32_t rx1 = rx0 + rects[i].extent.w;
		int32_t ry1 = ry0 + rects[i].extent.h;
		if (rx1 <= rx0 || ry1 <= ry0) {
			continue;
		}
		int32_t ex0 = rx0 < 0 ? 0 : rx0;
		int32_t ey0 = ry0 < 0 ? 0 : ry0;
		int32_t ex1 = rx1 > (int32_t)w ? (int32_t)w : rx1;
		int32_t ey1 = ry1 > (int32_t)h ? (int32_t)h : ry1;
		for (int32_t y = ey0; y < ey1; y++) {
			uint8_t *row = c->feather_mask_bytes + (size_t)y * w;
			if (!feathered) {
				if (ex1 > ex0) {
					// Hard zone: solid 255 — max() with a full row fill.
					memset(row + ex0, 0xFF, (size_t)(ex1 - ex0));
				}
				continue;
			}
			// Distance from this row to the nearest horizontal edge,
			// measured INSIDE the rect (>= 1 on the innermost row).
			int32_t dy_in = (y - ry0 + 1) < (ry1 - y) ? (y - ry0 + 1) : (ry1 - y);
			for (int32_t x = ex0; x < ex1; x++) {
				int32_t dx_in = (x - rx0 + 1) < (rx1 - x) ? (x - rx0 + 1) : (rx1 - x);
				int32_t d_in = dx_in < dy_in ? dx_in : dy_in;
				float fv = (float)d_in / radius;
				if (fv > 1.0f) {
					fv = 1.0f;
				}
				uint8_t v = (uint8_t)(fv * 255.0f + 0.5f);
				if (v > row[x]) {
					row[x] = v; // max across overlapping zones
				}
			}
		}
	}

	[c->feather_mask_tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
	                       mipmapLevel:0
	                         withBytes:c->feather_mask_bytes
	                       bytesPerRow:w];

	memcpy(c->feather_rects, rects, sizeof(rects[0]) * rect_count);
	memcpy(c->feather_radii, feather_px, sizeof(feather_px[0]) * rect_count);
	c->feather_rect_count = rect_count;

	U_LOG_W("Metal zone feather mask: %ux%u, %u zone rect(s) (composite-only, wish stays binary)", w, h,
	        rect_count);
	return c->feather_mask_tex;
}

/*!
 * #1795 — does the Local2D flatten blend in linear light, each layer sampled as
 * its declared format? Yes unless the shared escape hatch is on (or the
 * `_sRGB`-target flatten pipelines failed to build). The flatten target is
 * the scratch's `_sRGB` view; every reader of the scratch samples it UNORM and
 * so still sees ENCODED bytes.
 */
static bool
metal_local2d_honest(const struct comp_metal_compositor *c)
{
	return !u_color_legacy_unorm_encoded() && c->srgb_pipes.local2d_premult != nil &&
	       c->srgb_pipes.local2d_unpremult != nil;
}

/*!
 * Ensure the window-sized 2D scratch + weave snapshot textures exist at w×h.
 */
static bool
metal_ensure_composite_scratch(struct comp_metal_compositor *c, uint32_t w, uint32_t h)
{
	if (c->composite_w == w && c->composite_h == h && c->local2d_scratch != nil && c->weave_scratch != nil) {
		return true;
	}

	[c->local2d_scratch_srgb release];
	c->local2d_scratch_srgb = nil;
	[c->local2d_scratch release];
	c->local2d_scratch = nil;
	[c->weave_scratch release];
	c->weave_scratch = nil;
	c->composite_w = 0;
	c->composite_h = 0;

	MTLTextureDescriptor *desc =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                       width:w
	                                                      height:h
	                                                   mipmapped:NO];
	desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
	c->local2d_scratch = [c->device newTextureWithDescriptor:desc];
	if (c->local2d_scratch != nil && metal_local2d_honest(c)) {
		c->local2d_scratch_srgb = [c->local2d_scratch newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
	}

	desc.usage = MTLTextureUsageShaderRead;
	c->weave_scratch = [c->device newTextureWithDescriptor:desc];

	if (c->local2d_scratch == nil || c->weave_scratch == nil) {
		U_LOG_E("Failed to allocate composite scratch textures (%ux%u)", w, h);
		[c->local2d_scratch release];
		c->local2d_scratch = nil;
		[c->weave_scratch release];
		c->weave_scratch = nil;
		return false;
	}
	c->composite_w = w;
	c->composite_h = h;
	U_LOG_I("Composite scratch allocated: %ux%u", w, h);
	return true;
}

// #491 part 3 — (re)allocate the 2D-under backdrop scratch (BGRA8, render-target
// + shader-read, premultiplied) at w×h. No-op when already matching.
static bool
metal_ensure_backdrop_scratch(struct comp_metal_compositor *c, uint32_t w, uint32_t h)
{
	if (c->backdrop_w == w && c->backdrop_h == h && c->backdrop_scratch != nil) {
		return true;
	}
	[c->backdrop_scratch_srgb release];
	c->backdrop_scratch_srgb = nil;
	[c->backdrop_scratch release];
	c->backdrop_scratch = nil;
	c->backdrop_w = 0;
	c->backdrop_h = 0;

	MTLTextureDescriptor *desc =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                       width:w
	                                                      height:h
	                                                   mipmapped:NO];
	desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
	c->backdrop_scratch = [c->device newTextureWithDescriptor:desc];
	if (c->backdrop_scratch == nil) {
		U_LOG_E("Failed to allocate backdrop scratch texture (%ux%u)", w, h);
		return false;
	}
	if (metal_local2d_honest(c)) {
		c->backdrop_scratch_srgb = [c->backdrop_scratch newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
	}
	c->backdrop_w = w;
	c->backdrop_h = h;
	return true;
}

// #439 Phase 3 / #491 part 3 — draw one Local2D layer into the currently-bound
// flatten render encoder (premultiplied / unpremultiplied "over"). Dest rect
// clips to the w×h window scratch; clipped fractions carry into the source
// UVs. Shared by the over-flatten (masked composite) and the under-flatten
// (backdrop). @p honest (#1795): the encoder renders through the scratch's
// `_sRGB` view, so the layer is sampled as its declared format and blended in
// linear light; otherwise the legacy passthrough (non-decoding read into the
// UNORM scratch).
static void
metal_flatten_one_local2d_layer(struct comp_metal_compositor *c,
                                id<MTLRenderCommandEncoder> enc,
                                struct comp_layer *layer,
                                uint32_t w,
                                uint32_t h,
                                bool honest)
{
	struct xrt_swapchain *sc = layer->sc_array[0];
	if (sc == NULL) {
		return;
	}
	struct comp_metal_swapchain *msc = metal_swapchain(sc);
	uint32_t img_idx = layer->data.local_2d.sub.image_index;
	if (img_idx >= msc->image_count || msc->images[img_idx] == nil) {
		return;
	}

	// Clip the dest rect to the window scratch; carry the clipped fractions
	// into the source UVs.
	const struct xrt_rect *dr = &layer->data.local_2d.rect;
	int32_t dx = dr->offset.w;
	int32_t dy = dr->offset.h;
	int32_t dw = dr->extent.w;
	int32_t dh = dr->extent.h;
	if (dw <= 0 || dh <= 0) {
		return;
	}
	int32_t x0 = dx < 0 ? 0 : dx;
	int32_t y0 = dy < 0 ? 0 : dy;
	int32_t x1 = (dx + dw) > (int32_t)w ? (int32_t)w : (dx + dw);
	int32_t y1 = (dy + dh) > (int32_t)h ? (int32_t)h : (dy + dh);
	if (x1 <= x0 || y1 <= y0) {
		return;
	}
	float fx0 = (float)(x0 - dx) / (float)dw;
	float fy0 = (float)(y0 - dy) / (float)dh;
	float fx1 = (float)(x1 - dx) / (float)dw;
	float fy1 = (float)(y1 - dy) / (float)dh;

	struct xrt_normalized_rect nr = layer->data.local_2d.sub.norm_rect;
	if (nr.w <= 0.0f || nr.h <= 0.0f) {
		nr.x = 0.0f;
		nr.y = 0.0f;
		nr.w = 1.0f;
		nr.h = 1.0f;
	}

	id<MTLTexture> src_view =
	    metal_layer_source_view(msc->images[img_idx], layer->data.local_2d.sub.array_index, honest);

	MTLViewport vp;
	vp.originX = x0;
	vp.originY = y0;
	vp.width = x1 - x0;
	vp.height = y1 - y0;
	vp.znear = 0.0;
	vp.zfar = 1.0;
	[enc setViewport:vp];

	bool unpremult = (layer->data.flags & XRT_LAYER_COMPOSITION_UNPREMULTIPLIED_ALPHA_BIT) != 0;
	if (honest) {
		[enc setRenderPipelineState:unpremult ? c->srgb_pipes.local2d_unpremult : c->srgb_pipes.local2d_premult];
	} else {
		[enc setRenderPipelineState:unpremult ? c->local2d_unpremult_pipeline : c->local2d_premult_pipeline];
	}
	[enc setFragmentTexture:src_view atIndex:0];
	[enc setFragmentSamplerState:c->sampler_linear atIndex:0];

	struct {
		float viewport[4];
		float src_rect[4];
		float color_scale[4];
		float color_bias[4];
		float swizzle_rb;
		float _pad[3];
	} constants;

	constants.viewport[0] = 0.0f;
	constants.viewport[1] = 0.0f;
	constants.viewport[2] = 1.0f;
	constants.viewport[3] = 1.0f;

	constants.src_rect[0] = nr.x + nr.w * fx0;
	constants.src_rect[2] = nr.w * (fx1 - fx0);
	if (layer->data.flip_y) {
		constants.src_rect[1] = nr.y + nr.h * (1.0f - fy0);
		constants.src_rect[3] = -(nr.h * (fy1 - fy0));
	} else {
		constants.src_rect[1] = nr.y + nr.h * fy0;
		constants.src_rect[3] = nr.h * (fy1 - fy0);
	}

	constants.color_scale[0] = 1.0f;
	constants.color_scale[1] = 1.0f;
	constants.color_scale[2] = 1.0f;
	constants.color_scale[3] = 1.0f;
	constants.color_bias[0] = 0.0f;
	constants.color_bias[1] = 0.0f;
	constants.color_bias[2] = 0.0f;
	constants.color_bias[3] = 0.0f;
	constants.swizzle_rb = 0.0f;
	constants._pad[0] = constants._pad[1] = constants._pad[2] = 0.0f;

	[enc setVertexBytes:&constants length:sizeof(constants) atIndex:0];
	[enc setFragmentBytes:&constants length:sizeof(constants) atIndex:0];
	[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

	[src_view release];
}

/*
 *
 * #2264 — live desktop background for a transparent session on a DP that
 * cannot present alpha. The capture itself lives in the out-of-process
 * displayxr-desktop-capture helper (the one holder of the Screen Recording
 * grant); this side decides when it is wanted and crops the panel frame to
 * the window. See comp_metal_desktop_bg.h.
 *
 */

//! Frames of fully opaque content before transparency counts as idle again
//! (the Linux lazy-transparency hysteresis).
#define METAL_TRANSPARENCY_IDLE_FRAMES 60

static void
metal_desktop_bg_init(struct comp_metal_compositor *c)
{
	// DXR_MACOS_DESKTOP_BG: unset = auto (a transparent session on a DP that
	// is not alpha-native and takes a background), 0 = never, 1 = force (any
	// DP — for exercising the capture with sim_display, which needs none).
	const char *e = getenv("DXR_MACOS_DESKTOP_BG");
	const bool forced_on = e != NULL && e[0] == '1';
	const bool forced_off = e != NULL && e[0] == '0';
	if (!c->transparent_background || c->offscreen || c->shared_iosurface != NULL || forced_off) {
		return;
	}
	struct xrt_display_processor_metal *dp = c->display_processor;
	const bool takes_bg = dp != NULL && XRT_DP_HAS_SLOT(dp, set_background_2d) && dp->set_background_2d != NULL;
	const bool alpha_native = dp != NULL && xrt_display_processor_metal_is_alpha_native(dp);
	if (!forced_on && (dp == NULL || alpha_native || !takes_bg)) {
		U_LOG_I("desktop background: not needed (%s)",
		        dp == NULL ? "no DP" : alpha_native ? "DP presents alpha natively" : "DP takes no background");
		return;
	}
	c->desktop_bg = comp_metal_desktop_bg_create((__bridge void *)c->device);
	c->alpha_probe = comp_metal_alpha_probe_create((__bridge void *)c->device);
	c->bg_preview = comp_metal_bg_preview_create((__bridge void *)c->device);
	U_LOG_W("desktop background: eligible (%s) — the live desktop behind the window is captured only while the "
	        "content is transparent",
	        forced_on ? "forced by DXR_MACOS_DESKTOP_BG=1" : "DP weaves without alpha");
}

//! The window's content rect in top-down global points (the CGDisplayBounds space).
static bool
metal_content_rect_points(struct comp_metal_compositor *c, CGRect *out)
{
	if (c->placement_frame_valid) {
		*out = CGRectMake(c->placement_frame.content_x, c->placement_frame.content_y,
		                  c->placement_frame.content_w, c->placement_frame.content_h);
		return out->size.width > 0 && out->size.height > 0;
	}
	if (c->window == nil || c->view == nil) {
		return false;
	}
	// AppKit-owned placement: read the frame (read-only, as the render path
	// already does for backingScaleFactor) and flip to top-down.
	NSRect r = [c->window convertRectToScreen:[c->view convertRect:c->view.bounds toView:nil]];
	CGFloat main_h = CGDisplayBounds(CGMainDisplayID()).size.height;
	*out = CGRectMake(r.origin.x, main_h - (r.origin.y + r.size.height), r.size.width, r.size.height);
	return r.size.width > 0 && r.size.height > 0;
}

/*!
 * Per frame, before the backdrop flatten: read the previous probe, update the
 * lazy-transparency state, probe this frame's atlas, and tell the capture
 * client whether (and for which display) the desktop is wanted.
 */
static void
metal_desktop_bg_probe(
    struct comp_metal_compositor *c, id<MTLCommandBuffer> cmd_buf, id<MTLTexture> atlas, uint32_t w, uint32_t h)
{
	if (c->desktop_bg == NULL) {
		return;
	}
	if (c->alpha_probe == NULL) {
		c->transparency_active = true; // no probe: assume transparent (always-on)
	} else {
		uint32_t n = 0;
		if (comp_metal_alpha_probe_read(c->alpha_probe, &n)) {
			if (n > 0) {
				if (!c->transparency_active) {
					U_LOG_W("desktop background: content turned transparent — capture wanted");
				}
				c->transparency_active = true;
				c->opaque_streak = 0;
			} else if (c->transparency_active && ++c->opaque_streak >= METAL_TRANSPARENCY_IDLE_FRAMES) {
				U_LOG_W("desktop background: content opaque for %u frames — capture released",
				        METAL_TRANSPARENCY_IDLE_FRAMES);
				c->transparency_active = false;
				c->opaque_streak = 0;
			}
		}
		comp_metal_alpha_probe_record(c->alpha_probe, (__bridge void *)cmd_buf, (__bridge void *)atlas,
		                              MIN(w, (uint32_t)atlas.width), MIN(h, (uint32_t)atlas.height));
	}

	c->desktop_display = 0;
	CGRect r;
	if (metal_content_rect_points(c, &r)) {
		CGDirectDisplayID id = 0;
		uint32_t n = 0;
		CGPoint mid = CGPointMake(CGRectGetMidX(r), CGRectGetMidY(r));
		if (CGGetDisplaysWithPoint(mid, 1, &id, &n) == kCGErrorSuccess && n > 0) {
			c->desktop_display = id;
		}
	}
	comp_metal_desktop_bg_want(c->desktop_bg, c->transparency_active && c->desktop_display != 0,
	                           c->desktop_display);
}

/*!
 * The desktop under the window, as a copy region from the panel frame into a
 * @p dst_w x @p dst_h backdrop (device pixels). False when there is none yet.
 * @p out_full: the region covers the whole backdrop (no clear needed).
 */
static bool
metal_desktop_bg_crop(struct comp_metal_compositor *c,
                      id<MTLCommandBuffer> cmd_buf,
                      uint32_t dst_w,
                      uint32_t dst_h,
                      id<MTLTexture> *out_tex,
                      MTLOrigin *out_src,
                      MTLOrigin *out_dst,
                      MTLSize *out_size,
                      bool *out_full)
{
	if (c->desktop_bg == NULL || !c->transparency_active || c->desktop_display == 0) {
		return false;
	}
	CGRect r;
	if (!metal_content_rect_points(c, &r)) {
		return false;
	}
	uint32_t fw = 0, fh = 0;
	id<MTLTexture> frame = (__bridge id<MTLTexture>)comp_metal_desktop_bg_acquire(
	    c->desktop_bg, (__bridge void *)cmd_buf, c->desktop_display, &fw, &fh);
	if (frame == nil || fw == 0 || fh == 0) {
		return false;
	}
	CGRect b = CGDisplayBounds(c->desktop_display);
	static bool geo_logged = false;
	if (!geo_logged) {
		geo_logged = true;
		U_LOG_W("desktop background: crop window %.0f,%.0f %.0fx%.0f pt from display %u bounds %.0f,%.0f %.0fx%.0f "
		        "(frame %ux%u px) into %ux%u",
		        r.origin.x, r.origin.y, r.size.width, r.size.height, c->desktop_display, b.origin.x, b.origin.y,
		        b.size.width, b.size.height, fw, fh, dst_w, dst_h);
	}
	if (b.size.width <= 0 || b.size.height <= 0) {
		return false;
	}
	// Panel frame px per point; equals the window's backing scale on the panel.
	const double sx = fw / b.size.width;
	const double sy = fh / b.size.height;
	const int64_t ox = llround((r.origin.x - b.origin.x) * sx);
	const int64_t oy = llround((r.origin.y - b.origin.y) * sy);
	const int64_t x0 = MAX(ox, 0), y0 = MAX(oy, 0);
	const int64_t x1 = MIN(ox + (int64_t)dst_w, (int64_t)fw), y1 = MIN(oy + (int64_t)dst_h, (int64_t)fh);
	if (x1 <= x0 || y1 <= y0) {
		return false;
	}
	*out_tex = frame;
	*out_src = MTLOriginMake((NSUInteger)x0, (NSUInteger)y0, 0);
	*out_dst = MTLOriginMake((NSUInteger)(x0 - ox), (NSUInteger)(y0 - oy), 0);
	*out_size = MTLSizeMake((NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0), 1);
	*out_full = out_dst->x == 0 && out_dst->y == 0 && out_size->width == dst_w && out_size->height == dst_h;
	return true;
}

/*!
 * XR_DXR_depth_budget on macOS: one tick per APP frame (this compositor has no
 * repaint path), after the flatten. Same shape as vk_rear_budget_tick, except
 * that the preview comes from the runtime's own desktop capture instead of a
 * DP slot — the Leia Metal DP captures nothing; the runtime does (#2264).
 *
 * No desktop in this frame's backdrop (content opaque, capture not up yet,
 * window off every display) = no preview, which the runner reads as "no
 * source" rather than as a neutral background.
 */
static void
metal_rear_budget_tick(struct comp_metal_compositor *c)
{
	if (!comp_rear_budget_is_running(&c->rear_budget)) {
		return;
	}
	const uint64_t now_ns = os_monotonic_get_ns();
	struct xrt_dp_background_preview pv;
	xrt_dp_background_preview_init(&pv);
	const bool polled = comp_rear_budget_should_poll(&c->rear_budget, now_ns);
	const bool got = polled && c->desktop_in_backdrop && comp_metal_bg_preview_get(c->bg_preview, &pv);
	comp_rear_budget_tick(&c->rear_budget, got ? &pv : NULL, polled, c->transparent_background, now_ns);
}

// #491 part 3 — flatten this frame's 2D-UNDER Local2D layers (before the
// projection in list order) into backdrop_scratch PRE-weave and return it (+
// region dims) so the caller hands it to the DP via set_background_2d (the DP
// composites `backdrop over captured-desktop` under the 3D). Returns nil (out
// dims 0) when there are no under-layers. The flatten is encoded on @p cmd_buf
// before the DP's process_atlas.
static id<MTLTexture>
metal_flatten_backdrop_2d(struct comp_metal_compositor *c,
                          id<MTLCommandBuffer> cmd_buf,
                          uint32_t dst_w,
                          uint32_t dst_h,
                          uint32_t *out_w,
                          uint32_t *out_h)
{
	*out_w = 0;
	*out_h = 0;
	c->desktop_in_backdrop = false;
	if (dst_w == 0 || dst_h == 0) {
		return nil;
	}

	// #2264: the live desktop behind the window goes UNDER everything else.
	id<MTLTexture> desk = nil;
	MTLOrigin desk_src, desk_dst;
	MTLSize desk_size;
	bool desk_full = false;
	const bool have_desk =
	    metal_desktop_bg_crop(c, cmd_buf, dst_w, dst_h, &desk, &desk_src, &desk_dst, &desk_size, &desk_full);
	if (!c->local_2d_last_frame && !have_desk) {
		return nil;
	}

	// Under = Local2D layers BEFORE the projection. No projection ⟹ no backdrop.
	int32_t proj_idx = -1;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			proj_idx = (int32_t)i;
			break;
		}
	}
	if (proj_idx < 0 && !have_desk) {
		return nil;
	}
	bool have_under = false;
	for (int32_t i = 0; c->local_2d_last_frame && i < proj_idx; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			have_under = true;
			break;
		}
	}
	if (!have_under && !have_desk) {
		return nil;
	}

	uint32_t w = dst_w;
	uint32_t h = dst_h;
	if (!metal_ensure_backdrop_scratch(c, w, h)) {
		return nil;
	}

	// #1795: through the `_sRGB` view when honest (the clear is (0,0,0,0),
	// a fixed point of the transfer function, so it needs no decode).
	const bool honest = c->backdrop_scratch_srgb != nil && metal_local2d_honest(c);
	if (have_desk) {
		// Both are BGRA8Unorm holding sRGB-ENCODED bytes, so a straight copy
		// keeps the encoding the Local2D pass below and the DP expect.
		if (!desk_full) {
			MTLRenderPassDescriptor *clr = [MTLRenderPassDescriptor renderPassDescriptor];
			clr.colorAttachments[0].texture = c->backdrop_scratch;
			clr.colorAttachments[0].loadAction = MTLLoadActionClear;
			clr.colorAttachments[0].storeAction = MTLStoreActionStore;
			clr.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
			[[cmd_buf renderCommandEncoderWithDescriptor:clr] endEncoding];
		}
		id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
		[blit copyFromTexture:desk
		          sourceSlice:0
		          sourceLevel:0
		         sourceOrigin:desk_src
		           sourceSize:desk_size
		            toTexture:c->backdrop_scratch
		     destinationSlice:0
		     destinationLevel:0
		    destinationOrigin:desk_dst];
		[blit endEncoding];
		c->desktop_in_backdrop = true;
		// Depth-budget source: the desktop alone, before any Local2D layer is
		// drawn over it — what a DP preview is on the other platforms.
		if (comp_rear_budget_is_running(&c->rear_budget)) {
			comp_metal_bg_preview_record(c->bg_preview, (__bridge void *)cmd_buf,
			                             (__bridge void *)c->backdrop_scratch, w, h);
		}
	}

	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	pass.colorAttachments[0].texture = honest ? c->backdrop_scratch_srgb : c->backdrop_scratch;
	pass.colorAttachments[0].loadAction = have_desk ? MTLLoadActionLoad : MTLLoadActionClear;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);

	id<MTLRenderCommandEncoder> enc = [cmd_buf renderCommandEncoderWithDescriptor:pass];
	for (int32_t i = 0; i < proj_idx; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		metal_flatten_one_local2d_layer(c, enc, layer, w, h, honest);
	}
	[enc endEncoding];

	static bool logged = false;
	if (!logged && have_under) {
		logged = true;
		U_LOG_W("Metal #491 part3: flattened 2D-under backdrop %ux%u (handed to DP set_background_2d)", w, h);
	}
	static bool desk_logged = false;
	if (!desk_logged && have_desk) {
		desk_logged = true;
		U_LOG_W("desktop background: first live-desktop backdrop %ux%u (crop %lux%lu from panel frame, handed to "
		        "DP set_background_2d)",
		        w, h, (unsigned long)desk_size.width, (unsigned long)desk_size.height);
	}

	*out_w = w;
	*out_h = h;
	return c->backdrop_scratch;
}

/*!
 * `touch /tmp/dxr_backdrop_trigger`: the next frame's DP background (desktop +
 * 2D-under, what set_background_2d receives) is written to
 * /tmp/dxr_backdrop.png — the #2264 counterpart of /tmp/dxr_atlas_trigger,
 * written from the command buffer's completion so the frame never stalls.
 */
static void
metal_backdrop_dump_if_triggered(
    struct comp_metal_compositor *c, id<MTLCommandBuffer> cmd_buf, id<MTLTexture> tex, uint32_t w, uint32_t h)
{
	const char *trigger = "/tmp/dxr_backdrop_trigger";
	struct stat st;
	if (tex == nil || w == 0 || h == 0 || stat(trigger, &st) != 0) {
		return;
	}
	unlink(trigger);
	const size_t pitch = (size_t)w * 4;
	const size_t bytes = pitch * h;
	id<MTLBuffer> stg = [c->device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
	if (stg == nil) {
		return;
	}
	id<MTLBlitCommandEncoder> bl = [cmd_buf blitCommandEncoder];
	[bl copyFromTexture:tex
	                 sourceSlice:0
	                 sourceLevel:0
	                sourceOrigin:MTLOriginMake(0, 0, 0)
	                  sourceSize:MTLSizeMake(w, h, 1)
	                    toBuffer:stg
	           destinationOffset:0
	      destinationBytesPerRow:pitch
	    destinationBytesPerImage:bytes];
	[bl endEncoding];
	[cmd_buf addCompletedHandler:^(id<MTLCommandBuffer> done) {
	  (void)done;
	  const uint8_t *src = (const uint8_t *)stg.contents;
	  uint8_t *out = malloc(bytes);
	  if (out != NULL) {
		  for (size_t i = 0; i < bytes; i += 4) {
			  out[i + 0] = src[i + 2];
			  out[i + 1] = src[i + 1];
			  out[i + 2] = src[i + 0];
			  out[i + 3] = src[i + 3];
		  }
		  stbi_write_png("/tmp/dxr_backdrop.png", (int)w, (int)h, 4, out, (int)pitch);
		  free(out);
		  U_LOG_W("desktop background: wrote /tmp/dxr_backdrop.png (%ux%u)", w, h);
	  }
	  [stg release];
	}];
}

/*!
 * The Metal Local-2D consumer (#439 Phase 3, impl doc §4 steps 2/4/5):
 * resolve the frame's mask (explicit staged, else implicit from layer
 * rects), flatten the accumulated Local2D layers into the 2D scratch
 * (premultiplied over, list order), snapshot the weave, then mask-lerp
 * {2D, mask, weave} into the output's window rect.
 *
 * Returns true when the masked composite ran.
 */
static bool
metal_composite_local_2d(struct comp_metal_compositor *c,
                         id<MTLCommandBuffer> cmd_buf,
                         id<MTLTexture> output_texture,
                         const struct u_canvas_rect *eff,
                         bool have_local_2d)
{
	if (!eff->valid || eff->w == 0 || eff->h == 0 || output_texture == nil) {
		return false;
	}
	if (output_texture.pixelFormat != MTLPixelFormatBGRA8Unorm) {
		static bool warned_fmt = false;
		if (!warned_fmt) {
			warned_fmt = true;
			U_LOG_W("Masked composite skipped: output format %lu != BGRA8Unorm (one-time warning)",
			        (unsigned long)output_texture.pixelFormat);
		}
		return false;
	}
	if (output_texture.framebufferOnly) {
		// Runtime-owned-window drawables are framebufferOnly=YES — the
		// weave-snapshot blit can't read them. Handle/texture sessions
		// (external view / shared IOSurface) are the Phase-3 targets and
		// are readable; hosted is a follow-up.
		static bool warned_fbo = false;
		if (!warned_fbo) {
			warned_fbo = true;
			U_LOG_W("Masked composite skipped: output drawable is framebufferOnly (one-time warning)");
		}
		return false;
	}

	uint32_t w = eff->w;
	uint32_t h = eff->h;
	if (w > (uint32_t)output_texture.width) w = (uint32_t)output_texture.width;
	if (h > (uint32_t)output_texture.height) h = (uint32_t)output_texture.height;

	// #491 part 3 — split Local2D by list order vs the projection: layers BEFORE
	// the projection are the 2D-under backdrop (handed to the DP pre-weave) and
	// are excluded from the overlay mask + flatten here.
	int32_t proj_idx = -1;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			proj_idx = (int32_t)i;
			break;
		}
	}

	// XR_DXR_display_zones: a zones frame ALWAYS runs the composite (the
	// MODE_ZONES pass gates the weave by the binary zone raster — pixels
	// outside every zone go to the 2D flatten / transparent even with zero
	// Local2D layers); the sticky mask + implicit-mask rules are inert.
	const bool zones_frame = c->zones_frame;

	// Step 2 — resolve the frame's mask. Zones frame (#801): ALWAYS the
	// BINARY zone raster — per ADR-027 the wish is HARDWARE-only and
	// composition follows zone geometry + alpha, so an explicit frame wish
	// never gates blending; it stages (referenced-at-frame-end: re-upload
	// the CURRENT authored bytes, mirroring zone_mask_submit's
	// replaceRegion body, so no xrSubmitLocal3DZoneDXR is required) and
	// routes to the DP publish only. #803: when any zone requests feather,
	// the composite samples a separately-rastered per-zone feather mask
	// instead; the published wish stays binary regardless (cosmetics never
	// enter the wish).
	id<MTLTexture> mask_tex = nil;
	if (zones_frame) {
		struct xrt_rect zone_rects[XRT_MAX_LAYERS];
		float zone_feathers[XRT_MAX_LAYERS];
		bool any_feather = false;
		uint32_t zone_rect_count = 0;
		for (uint32_t i = 0; i < c->layer_accum.layer_count && zone_rect_count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				continue;
			}
			zone_feathers[zone_rect_count] = c->layer_accum.layers[i].data.zone_3d.feather_px;
			if (zone_feathers[zone_rect_count] > 0.0f) {
				any_feather = true;
			}
			zone_rects[zone_rect_count++] = c->layer_accum.layers[i].data.zone_3d.rect;
		}
		mask_tex = metal_update_zone_wish_mask(c, zone_rects, zone_rect_count, w, h);

		if (c->frame_wish != NULL && c->frame_wish->tex != nil && c->frame_wish->author_bytes != NULL) {
			struct comp_metal_zone_mask *fw = c->frame_wish;
			[fw->tex replaceRegion:MTLRegionMake2D(0, 0, fw->w, fw->h)
			           mipmapLevel:0
			             withBytes:fw->author_bytes
			           bytesPerRow:fw->w];
			// P4 publish source + seq: the explicit wish — PUBLISH-ONLY
			// (#801), never the composite mask. Bump the generation on a
			// source change (pointer flip; Metal masks carry no author
			// generation, so a same-pointer re-author keeps its seq —
			// vendors treat same-seq as anchor-only updates).
			c->zone_publish_tex = fw->tex;
			c->zone_publish_w = fw->w;
			c->zone_publish_h = fw->h;
			if (c->zone_frame_wish_last != fw) {
				c->zone_frame_wish_last = fw;
				c->zone_publish_seq++;
			}
		} else if (mask_tex != nil) {
			// P4 publish source + seq: the auto raster (its dirty
			// re-raster path bumps the generation itself); a source
			// flip explicit -> auto is new content even when the rect
			// set is unchanged.
			if (c->zone_frame_wish_last != NULL) {
				c->zone_frame_wish_last = NULL;
				c->zone_publish_seq++;
			}
			c->zone_publish_tex = mask_tex;
			c->zone_publish_w = w;
			c->zone_publish_h = h;
		}

		// #803 — feather is a composite-only cosmetic; raster failure
		// falls back to the binary mask (hard edges, never a lost frame).
		if (any_feather) {
			id<MTLTexture> ftex =
			    metal_update_zone_feather_mask(c, zone_rects, zone_feathers, zone_rect_count, w, h);
			if (ftex != nil) {
				mask_tex = ftex;
			}
		}
	} else if (c->zone_mask_active != NULL && c->zone_mask_active->submitted) {
		mask_tex = c->zone_mask_active->tex;
	} else if (have_local_2d) {
		struct xrt_rect rects[XRT_MAX_LAYERS];
		uint32_t rect_count = 0;
		for (uint32_t i = 0; i < c->layer_accum.layer_count && rect_count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_LOCAL_2D) {
				continue;
			}
			if (proj_idx >= 0 && (int32_t)i < proj_idx) {
				continue; // under-layer (backdrop) — not part of the overlay mask
			}
			rects[rect_count++] = c->layer_accum.layers[i].data.local_2d.rect;
		}
		mask_tex = metal_update_implicit_mask(c, rects, rect_count, w, h);
	}
	if (mask_tex == nil) {
		return false;
	}

	if (!metal_ensure_composite_scratch(c, w, h)) {
		return false;
	}

	// Step 4 — fill the 2D scratch. #1795: through its `_sRGB` view when
	// honest; the (0,0,0,0) clear is a fixed point, so it needs no decode.
	{
		const bool honest = c->local2d_scratch_srgb != nil && metal_local2d_honest(c);
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = honest ? c->local2d_scratch_srgb : c->local2d_scratch;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);

		id<MTLRenderCommandEncoder> enc = [cmd_buf renderCommandEncoderWithDescriptor:pass];

		// Flatten the OVER Local2D layers in layer-list (accumulation) order.
		// #491 part 3: under-layers (before the projection) are the DP backdrop
		// and are skipped here. XR_DXR_display_zones: zones frames have no
		// under/over split (2D-under reserved in v1) — every Local2D layer
		// flattens as 2D-over.
		for (uint32_t i = 0; have_local_2d && i < c->layer_accum.layer_count; i++) {
			struct comp_layer *layer = &c->layer_accum.layers[i];
			if (layer->data.type != XRT_LAYER_LOCAL_2D) {
				continue;
			}
			if (!zones_frame && proj_idx >= 0 && (int32_t)i < proj_idx) {
				continue; // under-layer (backdrop) — handled pre-weave
			}
			metal_flatten_one_local2d_layer(c, enc, layer, w, h, honest);
		}

		[enc endEncoding];
	}

	// With no Local2D layers this frame the 2D scratch stays transparent —
	// where M=0 with no 2D coverage, final.a → 0 and the desktop shows
	// through (Q2).

	// Snapshot the weave (the DP just wrote output_texture).
	{
		id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
		[blit copyFromTexture:output_texture
		          sourceSlice:0
		          sourceLevel:0
		         sourceOrigin:MTLOriginMake(0, 0, 0)
		           sourceSize:MTLSizeMake(w, h, 1)
		            toTexture:c->weave_scratch
		     destinationSlice:0
		     destinationLevel:0
		    destinationOrigin:MTLOriginMake(0, 0, 0)];
		[blit endEncoding];
	}

	// Step 5 — masked composite into the output's window rect. Pixels
	// beyond the window (worst-case shared surface band) stay untouched.
	{
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = output_texture;
		pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;

		id<MTLRenderCommandEncoder> enc = [cmd_buf renderCommandEncoderWithDescriptor:pass];

		MTLViewport vp;
		vp.originX = 0;
		vp.originY = 0;
		vp.width = w;
		vp.height = h;
		vp.znear = 0.0;
		vp.zfar = 1.0;
		[enc setViewport:vp];

		// #491: the implicit (auto) Local2D mask composites the 2D over the
		// weave by its own premultiplied alpha (translucent 2D reveals the 3D
		// scene). The explicit authored mask keeps the hard M-lerp.
		// XR_DXR_display_zones: MODE_ZONES (twod + (1−a)·(M·weave)) — the
		// binary zone raster (or the #803 feather ramp) gates only the
		// WEAVE; Local2D content composites on top by its own alpha
		// (ADR-027/#801: the wish is hardware-only; composition follows
		// zone geometry + alpha). Formerly the hard M-lerp, which
		// multiplied overlays away inside zones and dimmed the feathered
		// edge.
		const bool have_explicit =
		    !zones_frame && (c->zone_mask_active != NULL && c->zone_mask_active->submitted);
		uint composite_mode; // 0 = hard M-lerp, 1 = #491 premul over, 2 = zones
		if (zones_frame) {
			composite_mode = 2u;
		} else if (have_explicit) {
			composite_mode = 0u;
		} else {
			composite_mode = 1u;
		}

		[enc setRenderPipelineState:c->masked_composite_pipeline];
		[enc setFragmentTexture:c->local2d_scratch atIndex:0];
		[enc setFragmentTexture:mask_tex atIndex:1];
		[enc setFragmentTexture:c->weave_scratch atIndex:2];
		[enc setFragmentBytes:&composite_mode length:sizeof(composite_mode) atIndex:0];
		[enc setFragmentSamplerState:c->sampler_nearest atIndex:0];
		[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

		[enc endEncoding];

		// One-shot lifecycle log (NOT per-frame): proves the masked
		// composite ran + which mask source and mode resolved. WARN so it
		// survives the hot-path INFO filter.
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("Metal Local2D composite: %ux%u region, %s mask (mode=%u)", w, h,
			        zones_frame ? "zone" : (have_explicit ? "explicit" : "implicit"), composite_mode);
		}
	}

	return true;
}

// #224 / ADR-027 hardware-DP zone leg (P4) — one-time DP zone-capability
// probe, cached on the compositor. Returns true when the DP consumes
// published zone masks; caps are then in c->zone_dp_caps.
static bool
metal_zone_dp_supported(struct comp_metal_compositor *c)
{
	if (c->display_processor == NULL) {
		return false;
	}
	if (c->zone_dp_state == 0) { // 0 = unqueried, 1 = supported, 2 = legacy
		struct xrt_dp_local_zone_caps caps = {0};
		caps.struct_size = sizeof(caps);
		bool ok = xrt_display_processor_metal_get_local_zone_caps(c->display_processor, &caps);
		c->zone_dp_state = (ok && caps.supported != 0) ? 1 : 2;
		if (c->zone_dp_state == 1) {
			c->zone_dp_caps = caps;
			U_LOG_W("Metal zone DP: local zones supported, grid %ux%u max_mask %ux%u max_hz %u "
			        "wish_fractional=%u granularity=%u",
			        caps.zone_grid_width, caps.zone_grid_height, caps.max_mask_width,
			        caps.max_mask_height, caps.max_update_hz, caps.wish_fractional,
			        caps.switch_granularity);
		}
	}
	return c->zone_dp_state == 1;
}

// Keep the DP's view of this client's zone mask in sync with the
// compositor's — the Metal clone of d3d11_sync_zone_mask_to_dp (CODE-ONLY:
// needs a Mac eyeball). Called once per layer_commit after [cmd_buf commit];
// every publishable mask texture on this leg is CPU-uploaded (replaceRegion,
// Shared storage), so its content is valid at the call regardless of GPU
// progress. Zones frame: the WISH this frame's composite resolved; legacy
// frame: the sticky submitted mask. No resolvable source drives the
// clear-on-deactivate edge, once.
static void
metal_sync_zone_mask_to_dp(struct comp_metal_compositor *c)
{
	if (!metal_zone_dp_supported(c)) {
		return; // legacy DP — tier-1 global fallback path unchanged.
	}

	id<MTLTexture> tex = nil;
	uint32_t mask_w = 0;
	uint32_t mask_h = 0;
	if (c->zones_frame) {
		tex = c->zone_publish_tex;
		mask_w = c->zone_publish_w;
		mask_h = c->zone_publish_h;
	} else {
		struct comp_metal_zone_mask *mask = c->zone_mask_active;
		if (mask != NULL && mask->submitted && mask->tex != nil) {
			tex = mask->tex;
			mask_w = mask->w;
			mask_h = mask->h;
		}
	}

	if (tex == nil) {
		if (c->zone_published) {
			xrt_display_processor_metal_clear_local_zone_mask(c->display_processor);
			c->zone_published = false;
		}
		return;
	}

	// Screen-anchor the mask: content-view origin in physical (backing)
	// screen pixels, top-left convention. Cocoa screen coords are
	// bottom-left, so flip Y against the primary screen height.
	// @todo Mac eyeball — code-only, mirrors the backing-scale idiom used
	// for drawable sizing above; verify the anchor on a real panel.
	if (c->window == nil || c->window.contentView == nil) {
		return; // nothing to anchor to — skip the publish.
	}
	NSView *cv = c->window.contentView;
	NSRect content_win = [cv convertRect:cv.bounds toView:nil];
	NSRect content_scr = [c->window convertRectToScreen:content_win];
	CGFloat scale = c->window.backingScaleFactor > 0 ? c->window.backingScaleFactor : 1.0;
	CGFloat screen_h_pts = [[NSScreen mainScreen] frame].size.height;
	int32_t sx = (int32_t)llround(content_scr.origin.x * scale);
	int32_t sy = (int32_t)llround((screen_h_pts - (content_scr.origin.y + content_scr.size.height)) * scale);
	uint32_t sw = (uint32_t)llround(content_scr.size.width * scale);
	uint32_t sh = (uint32_t)llround(content_scr.size.height * scale);
	if (sw == 0 || sh == 0) {
		return;
	}

	bool ok = xrt_display_processor_metal_publish_local_zone_mask(c->display_processor, (__bridge void *)tex,
	                                                              mask_w, mask_h, sx, sy, sw, sh,
	                                                              c->zone_publish_seq);
	if (ok) {
		c->zone_published = true;
	}
}

/*!
 * The PROJECTION-shader pipeline that implements one shared blend mode (#1621).
 *
 * REPLACE and OPAQUE_COVER share the blending-OFF projection pipeline and
 * differ only in the ALPHA THE FRAGMENT SHADER EMITS:
 *
 *  - REPLACE is the tile's base blit and writes the source RGBA verbatim.
 *    Forcing dst.a to 1 there would break the compose-under contract a
 *    transparent-background app's first blit depends on (#225).
 *  - OPAQUE_COVER is a LATER unflagged layer, whose alpha the spec treats as
 *    one; comp_layer_blend_fold_opaque_cover() makes the shader emit it (no
 *    fixed-function blend factor can synthesise a constant one — see the enum
 *    in comp_layer_view_camera.h).
 *
 * So every caller that can produce OPAQUE_COVER must fold the mode into its
 * per-draw constants as well as bind the pipeline returned here.
 */
static id<MTLRenderPipelineState>
metal_proj_pipeline_for(struct comp_metal_compositor *c, enum comp_layer_blend_mode mode, bool srgb_target)
{
	switch (mode) {
	case COMP_LAYER_BLEND_PREMULTIPLIED: return srgb_target ? c->srgb_pipes.proj_premult : c->proj_premult_pipeline;
	case COMP_LAYER_BLEND_STRAIGHT: return srgb_target ? c->srgb_pipes.proj_straight : c->proj_straight_pipeline;
	case COMP_LAYER_BLEND_REPLACE:
	case COMP_LAYER_BLEND_OPAQUE_COVER:
	default: return srgb_target ? c->srgb_pipes.projection : c->projection_pipeline;
	}
}

//! The QUAD-shader pipeline for one shared blend mode; same OPAQUE_COVER
//! caveat as @ref metal_proj_pipeline_for. @p srgb_target picks the twin whose
//! attachment is the atlas's `_sRGB` view (ADR-044).
static id<MTLRenderPipelineState>
metal_quad_pipeline_for(struct comp_metal_compositor *c, enum comp_layer_blend_mode mode, bool srgb_target)
{
	switch (mode) {
	case COMP_LAYER_BLEND_PREMULTIPLIED: return srgb_target ? c->srgb_pipes.quad_premult : c->quad_premult_pipeline;
	case COMP_LAYER_BLEND_STRAIGHT: return srgb_target ? c->srgb_pipes.quad_straight : c->quad_straight_pipeline;
	case COMP_LAYER_BLEND_REPLACE:
	case COMP_LAYER_BLEND_OPAQUE_COVER:
	default: return srgb_target ? c->srgb_pipes.quad_opaque : c->quad_opaque_pipeline;
	}
}

/*!
 * #1484 / ADR-044 §4 — state the atlas encoding to the primary DP, on change
 * only (the plug-in may log every switch; this is a per-frame path). Every
 * in-process Metal frame hands the DP ENCODED bytes — the compose target
 * encodes on write, the passthrough paths carry the app's encoded bytes — so
 * this declares the slot's own default, explicitly, the way vk_native does.
 */
static void
metal_dp_assert_atlas_encoding(struct comp_metal_compositor *c, enum xrt_atlas_encoding enc)
{
	if (c->display_processor == NULL || c->dp_atlas_encoding_latched == (int)enc) {
		return;
	}
	xrt_display_processor_metal_set_atlas_encoding(c->display_processor, enc);
	U_LOG_W("Color (#1484) [metal]: atlas encoding declared to the DP: %s",
	        enc == XRT_ATLAS_ENCODING_LINEAR ? "LINEAR" : "ENCODED");
	c->dp_atlas_encoding_latched = (int)enc;
}

/*
 *
 * XR_DXR_cursor_depth v2 - depth-layer source (ADR-046 Phase 3a)
 *
 * A requested frame copies a cursor-sized patch (<= 64x64) of the two
 * outermost views' submitted depth into a small shared buffer on its own
 * command buffer. A later commit sees that command buffer completed (a status
 * poll, never a wait), reduces the patch to its nearest texel on the CPU and
 * publishes it. Nothing here runs unless the state tracker handed a request.
 *
 */

#define METAL_CURSOR_DEPTH_SLOT_BYTES                                                                                  \
	((NSUInteger)U_CURSOR_DEPTH_PATCH_VIEWS * U_CURSOR_DEPTH_PATCH_MAX_DIM * U_CURSOR_DEPTH_PATCH_MAX_DIM *          \
	 sizeof(float))

//! Harvest every finished read; publish the newest. Never blocks on the GPU.
static void
metal_cursor_depth_harvest(struct comp_metal_compositor *c)
{
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_depth.cb); s++) {
		id<MTLCommandBuffer> cb = c->cursor_depth.cb[s];
		if (cb == nil) {
			continue;
		}
		const MTLCommandBufferStatus st = cb.status;
		if (st != MTLCommandBufferStatusCompleted && st != MTLCommandBufferStatusError) {
			continue; // still in flight: look again next commit
		}
		[cb release];
		c->cursor_depth.cb[s] = nil;
		c->cursor_depth.in_flight--;
		if (st != MTLCommandBufferStatusCompleted) {
			continue;
		}

		struct u_cursor_depth_patch_result res = {0};
		res.tag = c->cursor_depth.meta[s].tag;
		const float *base = (const float *)c->cursor_depth.buf[s].contents;
		for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
			if (!c->cursor_depth.meta[s].has[i]) {
				continue;
			}
			const int32_t w = c->cursor_depth.meta[s].w[i];
			const int32_t h = c->cursor_depth.meta[s].h[i];
			const float *texels = base + (size_t)i * U_CURSOR_DEPTH_PATCH_MAX_DIM * U_CURSOR_DEPTH_PATCH_MAX_DIM;
			int32_t px, py;
			float raw;
			if (!u_cursor_depth_reduce_patch(texels, w, h, w, c->cursor_depth.meta[s].nearest_is_max, &px, &py,
			                                 &raw)) {
				continue;
			}
			const struct xrt_rect *sub = &c->cursor_depth.meta[s].sub[i];
			res.view[i].valid = true;
			res.view[i].su = ((float)(c->cursor_depth.meta[s].x[i] + px) + 0.5f - (float)sub->offset.w) /
			                 (float)sub->extent.w;
			res.view[i].sv = ((float)(c->cursor_depth.meta[s].y[i] + py) + 0.5f - (float)sub->offset.h) /
			                 (float)sub->extent.h;
			if (c->source_is_gl) {
				res.view[i].sv = 1.0f - res.view[i].sv; // GL content is bottom-up
			}
			res.view[i].raw_depth = raw;
			res.valid = true;
		}

		os_mutex_lock(&c->mutex);
		if (res.tag > c->cursor_depth.result.tag) {
			c->cursor_depth.result = res;
		}
		os_mutex_unlock(&c->mutex);
	}
}

//! Encode this frame's patch copies, if a slot is free. Never waits for one.
static void
metal_cursor_depth_sample(struct comp_metal_compositor *c, const struct u_cursor_depth_patch_request *req)
{
	struct comp_layer *layer = NULL;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_PROJECTION_DEPTH) {
			layer = &c->layer_accum.layers[i];
			break;
		}
	}
	if (layer == NULL) {
		return;
	}

	const uint32_t s = c->cursor_depth.next_slot;
	if (c->cursor_depth.cb[s] != nil) {
		return; // the GPU is three reads behind: skip a frame rather than stall
	}
	c->cursor_depth.next_slot = (s + 1) % ARRAY_SIZE(c->cursor_depth.cb);

	if (c->cursor_depth.buf[s] == nil) {
		// First real request: the only allocation this feature ever makes.
		c->cursor_depth.buf[s] = [c->device newBufferWithLength:METAL_CURSOR_DEPTH_SLOT_BYTES
		                                                options:MTLResourceStorageModeShared];
		if (c->cursor_depth.buf[s] == nil) {
			return;
		}
	}

	// Created only once there is a copy to encode: an uncommitted command
	// buffer would hold one of the queue's (app-owned, 64-deep) slots forever.
	id<MTLCommandBuffer> cb = nil;
	id<MTLBlitCommandEncoder> blit = nil;

	c->cursor_depth.meta[s].tag = req->tag;
	c->cursor_depth.meta[s].nearest_is_max = req->nearest_is_max;
	bool any = false;
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		c->cursor_depth.meta[s].has[i] = false;
		const uint32_t vi = req->view_index[i];
		if (vi >= layer->data.view_count) {
			continue;
		}
		struct xrt_swapchain *d_xsc = comp_layer_get_depth_swapchain(layer, vi);
		if (d_xsc == NULL) {
			continue;
		}
		const struct xrt_sub_image *sub = &layer->data.depth.d[vi].sub;
		struct comp_metal_swapchain *msc = metal_swapchain(d_xsc);
		if (sub->image_index >= msc->image_count || msc->images[sub->image_index] == nil) {
			continue;
		}
		id<MTLTexture> tex = msc->images[sub->image_index];
		if (tex.pixelFormat != MTLPixelFormatDepth32Float) {
			continue; // the only depth format this compositor advertises
		}
		int32_t x, y, w, h;
		// GL content is stored bottom-up: find the patch in storage rows
		// (the harvest flips the found texel back to top-down).
		struct u_cursor_depth_patch_request stored = *req;
		if (c->source_is_gl) {
			stored.v = 1.0f - stored.v;
		}
		if (!u_cursor_depth_patch_rect(&stored, sub->rect.offset.w, sub->rect.offset.h, sub->rect.extent.w,
		                               sub->rect.extent.h, &x, &y, &w, &h)) {
			continue;
		}
		if (x < 0 || y < 0 || (NSUInteger)(x + w) > tex.width || (NSUInteger)(y + h) > tex.height) {
			continue;
		}
		if (blit == nil) {
			cb = [c->command_queue commandBuffer];
			blit = cb != nil ? [cb blitCommandEncoder] : nil;
			if (blit == nil) {
				return;
			}
		}
		[blit copyFromTexture:tex
		                 sourceSlice:(tex.textureType == MTLTextureType2DArray) ? sub->array_index : 0
		                 sourceLevel:0
		                sourceOrigin:MTLOriginMake((NSUInteger)x, (NSUInteger)y, 0)
		                  sourceSize:MTLSizeMake((NSUInteger)w, (NSUInteger)h, 1)
		                    toBuffer:c->cursor_depth.buf[s]
		           destinationOffset:(NSUInteger)i * U_CURSOR_DEPTH_PATCH_MAX_DIM *
		                             U_CURSOR_DEPTH_PATCH_MAX_DIM * sizeof(float)
		      destinationBytesPerRow:(NSUInteger)w * sizeof(float)
		    destinationBytesPerImage:(NSUInteger)w * (NSUInteger)h * sizeof(float)];
		c->cursor_depth.meta[s].has[i] = true;
		c->cursor_depth.meta[s].x[i] = x;
		c->cursor_depth.meta[s].y[i] = y;
		c->cursor_depth.meta[s].w[i] = w;
		c->cursor_depth.meta[s].h[i] = h;
		c->cursor_depth.meta[s].sub[i] = sub->rect;
		any = true;
	}
	if (!any) {
		return; // nothing encoded, no command buffer was created
	}
	[blit endEncoding];
	[cb commit];
	c->cursor_depth.cb[s] = [cb retain];
	c->cursor_depth.in_flight++;

	if (!c->cursor_depth.announced) {
		c->cursor_depth.announced = true;
		U_LOG_W("cursor_depth: Metal compositor reading a %ux%u-max depth patch per view for the cursor "
		        "(ADR-046 3a, first request)",
		        (unsigned)U_CURSOR_DEPTH_PATCH_MAX_DIM, (unsigned)U_CURSOR_DEPTH_PATCH_MAX_DIM);
	}
}

void
comp_metal_compositor_set_cursor_depth_request(struct xrt_compositor *xc,
                                               const struct u_cursor_depth_patch_request *req)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->cursor_depth.req = *req;
}

bool
comp_metal_compositor_get_cursor_depth_result(struct xrt_compositor *xc, struct u_cursor_depth_patch_result *out)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	os_mutex_lock(&c->mutex);
	*out = c->cursor_depth.result;
	os_mutex_unlock(&c->mutex);
	return out->valid;
}


/*
 *
 * XR_DXR_cursor_depth v7 - measured disparity (ADR-046 Amendment 3).
 *
 * At a requested commit the two outermost views' footprint patches are
 * blitted out of the app's projection swapchain into a shared buffer, on
 * their own command buffer, encoded on the app's queue after its rendering.
 * A later commit sees that command buffer completed (a status poll, never a
 * wait), runs the shared CPU matcher over the copy and publishes the answer.
 *
 */

static enum u_cursor_measure_format
metal_cursor_measure_format(MTLPixelFormat f)
{
	switch (f) {
	case MTLPixelFormatRGBA8Unorm:
	case MTLPixelFormatRGBA8Unorm_sRGB: return U_CURSOR_MEASURE_FORMAT_RGBA8;
	case MTLPixelFormatBGRA8Unorm:
	case MTLPixelFormatBGRA8Unorm_sRGB: return U_CURSOR_MEASURE_FORMAT_BGRA8;
	case MTLPixelFormatRGBA16Float: return U_CURSOR_MEASURE_FORMAT_RGBA16F;
	case MTLPixelFormatRGB10A2Unorm: return U_CURSOR_MEASURE_FORMAT_RGB10A2;
	default: return U_CURSOR_MEASURE_FORMAT_UNKNOWN;
	}
}

//! Harvest every finished copy, match it, publish the newest. Never blocks on the GPU.
static void
metal_cursor_measure_harvest(struct comp_metal_compositor *c)
{
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_measure.cb); s++) {
		id<MTLCommandBuffer> cb = c->cursor_measure.cb[s];
		if (cb == nil) {
			continue;
		}
		const MTLCommandBufferStatus st = cb.status;
		if (st != MTLCommandBufferStatusCompleted && st != MTLCommandBufferStatusError) {
			continue; // still in flight: look again next commit
		}
		const double gpu_s = cb.GPUEndTime - cb.GPUStartTime;
		[cb release];
		c->cursor_measure.cb[s] = nil;
		c->cursor_measure.in_flight--;
		if (st != MTLCommandBufferStatusCompleted) {
			continue;
		}

		const uint8_t *base = (const uint8_t *)c->cursor_measure.buf[s].contents;
		const struct u_cursor_measure_patch pa = {base, c->cursor_measure.meta[s].pitch,
		                                          c->cursor_measure.meta[s].format};
		const struct u_cursor_measure_patch pb = {base + c->cursor_measure.meta[s].view_bytes,
		                                          c->cursor_measure.meta[s].pitch, c->cursor_measure.meta[s].format};
		struct u_cursor_measure_result res;
		const uint64_t t0 = os_monotonic_get_ns();
		if (!u_cursor_measure_run(&c->cursor_measure.meta[s].req, &c->cursor_measure.meta[s].plan, &pa, &pb,
		                          &c->cursor_measure.cache, &res)) {
			continue;
		}
		const uint64_t cpu_ns = os_monotonic_get_ns() - t0;

		os_mutex_lock(&c->mutex);
		if (res.tag > c->cursor_measure.result.tag) {
			c->cursor_measure.result = res;
		}
		os_mutex_unlock(&c->mutex);

		// Cost evidence (ADR-046 Amendment 3), throttled: never per frame.
		c->cursor_measure.stat_n++;
		c->cursor_measure.stat_reused += res.reused ? 1 : 0;
		c->cursor_measure.stat_cpu_ns += cpu_ns;
		c->cursor_measure.stat_cpu_max_ns =
		    cpu_ns > c->cursor_measure.stat_cpu_max_ns ? cpu_ns : c->cursor_measure.stat_cpu_max_ns;
		if (gpu_s > 0.0 && gpu_s < 1.0) {
			c->cursor_measure.stat_gpu_s += gpu_s;
			c->cursor_measure.stat_gpu_max_s =
			    gpu_s > c->cursor_measure.stat_gpu_max_s ? gpu_s : c->cursor_measure.stat_gpu_max_s;
		}
		if (c->cursor_measure.stat_n >= 120) {
			const double n = (double)c->cursor_measure.stat_n;
			U_LOG_I(
			    "cursor_measure: %u measured (%u reused) - CPU match avg %.3f ms max %.3f ms, GPU copy cb avg "
			    "%.3f ms max %.3f ms; last: %s %.2f px (sub_w %.0f, %ux%u work px x%d, matched %u, L-R "
			    "rejected %u, ncc %.3f)",
			    c->cursor_measure.stat_n, c->cursor_measure.stat_reused,
			    (double)c->cursor_measure.stat_cpu_ns / n * 1e-6,
			    (double)c->cursor_measure.stat_cpu_max_ns * 1e-6, c->cursor_measure.stat_gpu_s / n * 1e3,
			    c->cursor_measure.stat_gpu_max_s * 1e3, res.confident ? "confident" : "no content",
			    res.disparity_px, res.sub_w, c->cursor_measure.meta[s].plan.work_w,
			    c->cursor_measure.meta[s].plan.work_h, c->cursor_measure.meta[s].plan.factor, res.matched,
			    res.lr_rejected, res.ncc);
			c->cursor_measure.stat_n = c->cursor_measure.stat_reused = 0;
			c->cursor_measure.stat_cpu_ns = c->cursor_measure.stat_cpu_max_ns = 0;
			c->cursor_measure.stat_gpu_s = c->cursor_measure.stat_gpu_max_s = 0.0;
		}
	}
}

//! Encode this frame's two patch copies, if a slot is free. Never waits for one.
static void
metal_cursor_measure_sample(struct comp_metal_compositor *c, const struct u_cursor_measure_request *req)
{
	struct comp_layer *layer = NULL;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			layer = &c->layer_accum.layers[i];
			break;
		}
	}
	if (layer == NULL) {
		return;
	}
	id<MTLTexture> tex[U_CURSOR_DEPTH_PATCH_VIEWS];
	const struct xrt_sub_image *sub[U_CURSOR_DEPTH_PATCH_VIEWS];
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		const uint32_t vi = req->view_index[i];
		if (vi >= layer->data.view_count || layer->sc_array[vi] == NULL) {
			return;
		}
		struct comp_metal_swapchain *msc = metal_swapchain(layer->sc_array[vi]);
		sub[i] = &layer->data.proj.v[vi].sub;
		if (sub[i]->image_index >= msc->image_count || msc->images[sub[i]->image_index] == nil) {
			return;
		}
		tex[i] = msc->images[sub[i]->image_index];
	}
	// The two views must be measured in the same pixel grid.
	if (sub[0]->rect.extent.w != sub[1]->rect.extent.w || sub[0]->rect.extent.h != sub[1]->rect.extent.h ||
	    tex[0].pixelFormat != tex[1].pixelFormat) {
		return;
	}
	const enum u_cursor_measure_format fmt = metal_cursor_measure_format(tex[0].pixelFormat);
	if (fmt == U_CURSOR_MEASURE_FORMAT_UNKNOWN) {
		if (!c->cursor_measure.warned_format) {
			c->cursor_measure.warned_format = true;
			U_LOG_W("cursor_measure: Metal swapchain format %lu is not read by the matcher - no content "
			        "(one-time warning)",
			        (unsigned long)tex[0].pixelFormat);
		}
		return;
	}
	struct u_cursor_measure_plan plan;
	if (!u_cursor_measure_make_plan(req, sub[0]->rect.extent.w, sub[0]->rect.extent.h, c->source_is_gl, &plan)) {
		return;
	}
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		const int32_t x = sub[i]->rect.offset.w + plan.x;
		const int32_t y = sub[i]->rect.offset.h + plan.y;
		if (x < 0 || y < 0 || (NSUInteger)(x + plan.w) > tex[i].width || (NSUInteger)(y + plan.h) > tex[i].height) {
			return;
		}
	}

	const uint32_t s = c->cursor_measure.next_slot;
	if (c->cursor_measure.cb[s] != nil) {
		return; // the GPU is three copies behind: skip a frame rather than stall
	}
	const uint32_t pitch = (uint32_t)plan.w * u_cursor_measure_format_bytes(fmt);
	const uint32_t view_bytes = pitch * (uint32_t)plan.h;
	const NSUInteger need = (NSUInteger)view_bytes * U_CURSOR_DEPTH_PATCH_VIEWS;
	if (c->cursor_measure.buf[s] == nil || c->cursor_measure.buf[s].length < need) {
		// First real request (or a larger patch): the only allocation this
		// feature makes.
		[c->cursor_measure.buf[s] release];
		c->cursor_measure.buf[s] = [c->device newBufferWithLength:need options:MTLResourceStorageModeShared];
		if (c->cursor_measure.buf[s] == nil) {
			return;
		}
	}
	id<MTLCommandBuffer> cb = [c->command_queue commandBuffer];
	id<MTLBlitCommandEncoder> blit = cb != nil ? [cb blitCommandEncoder] : nil;
	if (blit == nil) {
		return; // never seen in practice; the command buffer is not committed
	}
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		[blit copyFromTexture:tex[i]
		                 sourceSlice:(tex[i].textureType == MTLTextureType2DArray) ? sub[i]->array_index : 0
		                 sourceLevel:0
		                sourceOrigin:MTLOriginMake((NSUInteger)(sub[i]->rect.offset.w + plan.x),
		                                           (NSUInteger)(sub[i]->rect.offset.h + plan.y), 0)
		                  sourceSize:MTLSizeMake((NSUInteger)plan.w, (NSUInteger)plan.h, 1)
		                    toBuffer:c->cursor_measure.buf[s]
		           destinationOffset:(NSUInteger)i * view_bytes
		      destinationBytesPerRow:pitch
		    destinationBytesPerImage:view_bytes];
	}
	[blit endEncoding];
	[cb commit];
	c->cursor_measure.cb[s] = [cb retain];
	c->cursor_measure.in_flight++;
	c->cursor_measure.next_slot = (s + 1) % ARRAY_SIZE(c->cursor_measure.cb);
	c->cursor_measure.meta[s].req = *req;
	c->cursor_measure.meta[s].plan = plan;
	c->cursor_measure.meta[s].format = fmt;
	c->cursor_measure.meta[s].pitch = pitch;
	c->cursor_measure.meta[s].view_bytes = view_bytes;

	if (!c->cursor_measure.announced) {
		c->cursor_measure.announced = true;
		U_LOG_W("cursor_measure: Metal compositor copying a %dx%d px patch per view (%u bytes) for the "
		        "measured-disparity cursor (ADR-046 Amendment 3, first request)",
		        plan.w, plan.h, view_bytes);
	}
}

void
comp_metal_compositor_set_cursor_measure_request(struct xrt_compositor *xc, const struct u_cursor_measure_request *req)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->cursor_measure.req = *req;
}

bool
comp_metal_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	os_mutex_lock(&c->mutex);
	*out = c->cursor_measure.result;
	os_mutex_unlock(&c->mutex);
	return out->valid;
}

/*
 * XR_DXR_depth_budget - thin wrappers over the shared runner, so oxr keeps
 * calling one symbol per backend and knows nothing about comp_rear_budget.
 */
void
comp_metal_compositor_set_rear_budget_requested(struct xrt_compositor *xc, bool requested)
{
	if (xc == NULL) {
		return;
	}
	struct comp_metal_compositor *c = metal_comp(xc);
	comp_rear_budget_set_requested(&c->rear_budget, requested);
	comp_rear_budget_arm(&c->rear_budget, c->transparent_background);
}

void
comp_metal_compositor_set_content_bounds(
    struct xrt_compositor *xc, float u0, float v0, float u1, float v1, uint64_t now_ns)
{
	if (xc == NULL) {
		return;
	}
	comp_rear_budget_set_content_bounds(&metal_comp(xc)->rear_budget, u0, v0, u1, v1, now_ns);
}

void
comp_metal_compositor_set_content_mask(struct xrt_compositor *xc,
                                       const uint8_t *cells,
                                       uint32_t w,
                                       uint32_t h,
                                       uint32_t stride,
                                       float margin_normalized,
                                       uint64_t now_ns)
{
	if (xc == NULL) {
		return;
	}
	comp_rear_budget_set_content_mask(&metal_comp(xc)->rear_budget, cells, w, h, stride, margin_normalized,
	                                  now_ns);
}

bool
comp_metal_compositor_get_rear_budget(struct xrt_compositor *xc, struct u_rear_budget_out *out)
{
	if (xc == NULL || out == NULL) {
		return false;
	}
	return comp_rear_budget_get(&metal_comp(xc)->rear_budget, out);
}


/*
 *
 * XR_DXR_cursor_depth v5 - the runtime draws the cursor (ADR-046 Amendment 2 B)
 *
 * After the app's layers are composited into the atlas and before the display
 * processor, one sprite per view: a textured, alpha-blended quad, depth test
 * off, at the corners the state tracker's per-view map gives (projected with
 * the projection layer's own submitted poses and fovs). Everything here is
 * built on the first real request; a session that never asks pays one bool
 * test per commit.
 *
 */

// Its own tiny library, compiled on the first request only (not in
// metal_shader_source, which every session compiles).
static NSString *const metal_cursor_shader_source = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct CursorOut {\n"
    "    float4 position [[position]];\n"
    "    float2 uv;\n"
    "};\n"
    "// corners[k]: xy = tile-normalised position (origin top-left, y down),\n"
    "// zw = texture uv. A 4-vertex triangle strip.\n"
    "struct CursorConstants {\n"
    "    float4 corners[4];\n"
    "};\n"
    "vertex CursorOut cursor_vertex(uint vid [[vertex_id]],\n"
    "                               constant CursorConstants &cc [[buffer(0)]]) {\n"
    "    float4 c = cc.corners[vid % 4];\n"
    "    CursorOut out;\n"
    "    out.position = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);\n"
    "    out.uv = c.zw;\n"
    "    return out;\n"
    "}\n"
    "fragment float4 cursor_fragment(CursorOut in [[stage_in]],\n"
    "                                texture2d<float> tex [[texture(0)]],\n"
    "                                sampler smp [[sampler(0)]]) {\n"
    "    return tex.sample(smp, in.uv);\n"
    "}\n"
    "// ADR-046 Amendment 2 B.7: the lifted cursor, softened against crosstalk.\n"
    "// p.xy = blur radius in sprite uv, p.z = opacity, p.w = 1 for a STRAIGHT-\n"
    "// alpha sprite. The quad is padded by the radius; a tap outside 0..1 is\n"
    "// transparent. 13 taps: centre, 4 at r/2, 8 at r (Gaussian, sigma 0.6 r),\n"
    "// accumulated premultiplied so a straight sprite's clear texels add no\n"
    "// colour.\n"
    "struct CursorSoften {\n"
    "    float4 p;\n"
    "};\n"
    "static float4 cursor_tap(texture2d<float> tex, sampler smp, float2 uv, bool straight) {\n"
    "    float4 s = tex.sample(smp, uv);\n"
    "    if (straight) { s.rgb *= s.a; }\n"
    "    return (uv.x >= 0.0 && uv.y >= 0.0 && uv.x <= 1.0 && uv.y <= 1.0) ? s : float4(0.0);\n"
    "}\n"
    "fragment float4 cursor_fragment_soft(CursorOut in [[stage_in]],\n"
    "                                     texture2d<float> tex [[texture(0)]],\n"
    "                                     sampler smp [[sampler(0)]],\n"
    "                                     constant CursorSoften &cs [[buffer(0)]]) {\n"
    "    const bool straight = cs.p.w > 0.5;\n"
    "    const float2 r = cs.p.xy;\n"
    "    float4 acc = cursor_tap(tex, smp, in.uv, straight);\n"
    "    float wsum = 1.0;\n"
    "    if (r.x > 0.0 || r.y > 0.0) {\n"
    "        const float wi = 0.7066;\n"
    "        const float wo = 0.2494;\n"
    "        const float2 inner[4] = {float2(0.5, 0.0), float2(-0.5, 0.0), float2(0.0, 0.5), float2(0.0, -0.5)};\n"
    "        for (int k = 0; k < 4; k++) {\n"
    "            acc += wi * cursor_tap(tex, smp, in.uv + inner[k] * r, straight);\n"
    "        }\n"
    "        for (int k = 0; k < 8; k++) {\n"
    "            const float a = 0.3927 + 0.7854 * float(k);\n"
    "            acc += wo * cursor_tap(tex, smp, in.uv + float2(cos(a), sin(a)) * r, straight);\n"
    "        }\n"
    "        wsum += 4.0 * wi + 8.0 * wo;\n"
    "    }\n"
    "    acc /= wsum;\n"
    "    if (straight) {\n"
    "        const float3 rgb = acc.a > 1e-5 ? acc.rgb / acc.a : float3(0.0);\n"
    "        return float4(rgb, acc.a * cs.p.z);\n"
    "    }\n"
    "    return acc * cs.p.z;\n"
    "}\n";

//! Straight vs premultiplied blending, into the UNORM atlas or its _sRGB view.
static bool
metal_cursor_ensure_pipelines(struct comp_metal_compositor *c)
{
	if (c->cursor_draw.pipe[0][0] != nil && c->cursor_draw.pipe_soft[0][0] != nil) {
		return true;
	}
	if (c->cursor_draw.pipes_failed) {
		return false;
	}
	c->cursor_draw.pipes_failed = true; // cleared on success; never retried per frame

	NSError *error = nil;
	id<MTLLibrary> lib = [c->device newLibraryWithSource:metal_cursor_shader_source options:nil error:&error];
	if (lib == nil) {
		U_LOG_E("cursor_draw: shader compile failed: %s",
		        error != nil ? error.localizedDescription.UTF8String : "?");
		return false;
	}
	id<MTLFunction> vs = [lib newFunctionWithName:@"cursor_vertex"];
	id<MTLFunction> fs = [lib newFunctionWithName:@"cursor_fragment"];
	id<MTLFunction> fs_soft = [lib newFunctionWithName:@"cursor_fragment_soft"];
	MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
	desc.vertexFunction = vs;
	desc.fragmentFunction = fs;
	desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
	desc.colorAttachments[0].blendingEnabled = YES;
	desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
	desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	bool ok = vs != nil && fs != nil && fs_soft != nil;
	for (uint32_t soft = 0; ok && soft < 2; soft++) {
		desc.fragmentFunction = soft ? fs_soft : fs;
		for (uint32_t premul = 0; ok && premul < 2; premul++) {
			desc.colorAttachments[0].sourceRGBBlendFactor =
			    premul ? MTLBlendFactorOne : MTLBlendFactorSourceAlpha;
			for (uint32_t srgb = 0; ok && srgb < 2; srgb++) {
				desc.colorAttachments[0].pixelFormat =
				    srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm;
				id<MTLRenderPipelineState> *slot =
				    soft ? &c->cursor_draw.pipe_soft[premul][srgb] : &c->cursor_draw.pipe[premul][srgb];
				[*slot release];
				*slot = [c->device newRenderPipelineStateWithDescriptor:desc error:&error];
				if (*slot == nil) {
					U_LOG_E("cursor_draw: pipeline creation failed: %s",
					        error != nil ? error.localizedDescription.UTF8String : "?");
					ok = false;
				}
			}
		}
	}
	[desc release];
	[fs_soft release];
	[fs release];
	[vs release];
	[lib release];
	if (ok) {
		c->cursor_draw.pipes_failed = false;
	}
	return ok;
}

//! Upload premultiplied, sRGB-encoded RGBA8 as the default-look sprite.
static bool
metal_cursor_set_default_tex(struct comp_metal_compositor *c, const uint8_t *rgba, uint32_t w, uint32_t h)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB
	                                                                              width:w
	                                                                             height:h
	                                                                          mipmapped:NO];
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
	id<MTLTexture> tex = [c->device newTextureWithDescriptor:td];
	if (tex == nil) {
		return false;
	}
	[tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:(NSUInteger)w * 4];
	[c->cursor_draw.default_tex release];
	c->cursor_draw.default_tex = tex;
	return true;
}

/*!
 * The default look (Amendment 2 A.6), shared with the Vulkan and GL
 * compositors (comp_cursor_look): the mirrored OS cursor when the commit runs
 * on the main thread, else the last snapshot, else the classic arrow. The
 * texture is re-uploaded only when the look's image changes.
 */
static bool
metal_cursor_update_default(struct comp_metal_compositor *c, float backing_scale)
{
	if (!comp_cursor_look_update(&c->cursor_draw.look, backing_scale)) {
		return c->cursor_draw.default_tex != nil;
	}
	if (c->cursor_draw.default_tex == nil || c->cursor_draw.default_gen != c->cursor_draw.look.generation) {
		if (!metal_cursor_set_default_tex(c, c->cursor_draw.look.rgba, c->cursor_draw.look.w,
		                                  c->cursor_draw.look.h)) {
			return c->cursor_draw.default_tex != nil;
		}
		c->cursor_draw.default_gen = c->cursor_draw.look.generation;
	}
	return true;
}

/*!
 * Draw the requested cursor into every tile of the open atlas encoder.
 */
static void
metal_cursor_draw(struct comp_metal_compositor *c,
                  id<MTLRenderCommandEncoder> encoder,
                  const struct u_cursor_draw_request *req,
                  uint32_t atlas_cols,
                  uint32_t atlas_rows,
                  uint32_t atlas_view_w,
                  uint32_t atlas_view_h,
                  bool compose_linear,
                  uint32_t canvas_px_w,
                  uint32_t canvas_px_h,
                  uint32_t zones_target_w,
                  uint32_t zones_target_h,
                  bool routed)
{
	// Multi-screen M3: a routed frame's tiles are per-segment mosaics, and its
	// request carries the view set of the segment under the pointer. A frame
	// and a request that disagree about that draw nothing.
	// #1952: every way out that draws nothing reports why (the state
	// tracker then reports willDraw = false at the next locate).
	if (req->segment_valid != routed) {
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_MULTI_SCREEN);
		if (!c->cursor_draw.warned_routed) {
			c->cursor_draw.warned_routed = true;
			U_LOG_W("cursor_draw: %s - cursor not drawn (one-time warning)",
			        routed ? "multi-screen routed frame without a segment request"
			               : "segment request on a frame that is not routed");
		}
		return;
	}
	// #1949: a zone request's views are zone-normalised - re-express them in
	// the tile the way the zone's own layer is placed, and clip to the zone.
	// A segment request's are segment-normalised - re-express them at the
	// segment's rect of the tile, exactly where its layer views are placed
	// (comp_segments_tile_rect, as metal_route_layer), and clip to it.
	struct u_cursor_draw_request zreq = *req;
	float clip[4];
	if (req->segment_valid) {
		const struct comp_seg_rect seg = {
		    req->segment_rect.offset.w,
		    req->segment_rect.offset.h,
		    (uint32_t)(req->segment_rect.extent.w > 0 ? req->segment_rect.extent.w : 0),
		    (uint32_t)(req->segment_rect.extent.h > 0 ? req->segment_rect.extent.h : 0),
		};
		const struct comp_seg_rect canvas = {
		    req->segment_canvas.offset.w,
		    req->segment_canvas.offset.h,
		    (uint32_t)(req->segment_canvas.extent.w > 0 ? req->segment_canvas.extent.w : 0),
		    (uint32_t)(req->segment_canvas.extent.h > 0 ? req->segment_canvas.extent.h : 0),
		};
		struct comp_seg_rect tr;
		if (atlas_view_w == 0 || atlas_view_h == 0 ||
		    !comp_segments_tile_rect(&seg, &canvas, atlas_view_w, atlas_view_h, &tr) ||
		    !u_cursor_draw_into_subrect(&zreq, (float)tr.x / (float)atlas_view_w,
		                                (float)tr.y / (float)atlas_view_h, (float)tr.w / (float)atlas_view_w,
		                                (float)tr.h / (float)atlas_view_h, clip)) {
			u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_MULTI_SCREEN);
			return;
		}
	} else if (!u_cursor_draw_into_zone(&zreq, zones_target_w, zones_target_h, clip)) {
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_ZONE_UNPLACEABLE);
		return;
	}
	req = &zreq;
	// The panel px that 0..1 of the (now tile-normalised) views span: the
	// window for a zone request, the segment for a segment request, else the
	// canvas (ADR-046 B.7 ghost offset).
	const float tile_px_w = (float)(req->zone_valid      ? zones_target_w
	                                : req->segment_valid ? (uint32_t)req->segment_rect.extent.w
	                                                     : canvas_px_w);
	const float tile_px_h = (float)(req->zone_valid      ? zones_target_h
	                                : req->segment_valid ? (uint32_t)req->segment_rect.extent.h
	                                                     : canvas_px_h);
	canvas_px_h = u_cursor_draw_canvas_px_h(req, canvas_px_h);

	if (!metal_cursor_ensure_pipelines(c)) {
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_NO_PIPELINE);
		return;
	}
	// Panel pixel pitch (metres per backing pixel) and the OS point.
	if (c->sys_info == NULL || c->sys_info->display_pixel_height == 0 || !(c->sys_info->display_height_m > 0.0f) ||
	    canvas_px_h == 0) {
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_NO_DISPLAY_INFO);
		return;
	}
	const float m_per_px = c->sys_info->display_height_m / (float)c->sys_info->display_pixel_height;
	float backing_scale = 1.0f;
	if (c->metal_layer != nil && c->metal_layer.contentsScale > 0.0) {
		backing_scale = (float)c->metal_layer.contentsScale;
	}
	const float m_per_pt = m_per_px * backing_scale;
	const float canvas_h_m = (float)canvas_px_h * m_per_px;

	id<MTLTexture> src = nil;
	float aspect, hot_u, hot_v, size_m;
	bool premul;
	bool flip_v = false;
	if (req->image != NULL) {
		struct comp_metal_swapchain *msc = metal_swapchain(req->image);
		if (req->image_index >= msc->image_count || msc->images[req->image_index] == nil ||
		    msc->info.height == 0) {
			u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_SPRITE_UNUSABLE);
			return;
		}
		// Sampled as declared on the _sRGB path, non-decoding on the
		// passthrough path - the same rule as every other layer source.
		src = metal_layer_source_view(msc->images[req->image_index], 0, compose_linear);
		aspect = (float)msc->info.width / (float)msc->info.height;
		hot_u = req->hot_u;
		hot_v = req->hot_v;
		size_m = req->size_m > 0.0f ? req->size_m : U_CURSOR_DRAW_DEFAULT_POINTS * m_per_pt;
		premul = false; // spec: the app's sprite is STRAIGHT alpha
		flip_v = c->source_is_gl;
	} else {
		if (!metal_cursor_update_default(c, backing_scale)) {
			u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_DEFAULT_LOOK);
			return;
		}
		src = metal_layer_source_view(c->cursor_draw.default_tex, 0, compose_linear);
		aspect = c->cursor_draw.look.aspect;
		hot_u = c->cursor_draw.look.hot_u;
		hot_v = c->cursor_draw.look.hot_v;
		size_m = req->size_m > 0.0f ? req->size_m : c->cursor_draw.look.height_pt * m_per_pt;
		premul = true; // CGBitmapContext output
	}
	const float height = size_m / canvas_h_m; // sprite height, in units
	if (src == nil) {
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_SPRITE_UNUSABLE);
		return;
	}

	// ADR-046 B.7: soften with lift against crosstalk - blur and opacity
	// both exactly off on the glass (ghost 0, d 0), so an on-glass frame
	// takes the crisp pipeline, bit-identical to the unsoftened draw.
	// The blur cap follows the DRAWN sprite: its height in panel px.
	const struct u_cursor_soften soften =
	    u_cursor_draw_soften_sized(req->disparity, u_cursor_draw_ghost_px(req, tile_px_w, tile_px_h),
	                               height * tile_px_h, comp_cursor_soften_params());
	const bool soft = soften.blur_px > 0.0f || soften.alpha < 1.0f;
	if (soft) {
		[encoder setRenderPipelineState:c->cursor_draw.pipe_soft[premul ? 1 : 0][compose_linear ? 1 : 0]];
	} else {
		[encoder setRenderPipelineState:c->cursor_draw.pipe[premul ? 1 : 0][compose_linear ? 1 : 0]];
	}
	[encoder setDepthStencilState:c->depth_stencil_state_disabled];
	[encoder setFragmentTexture:src atIndex:0];
	[encoder setFragmentSamplerState:c->sampler_linear atIndex:0];

	const uint32_t tiles = atlas_cols * atlas_rows;
	const uint32_t n = req->view_count < tiles ? req->view_count : tiles;
	if (!c->cursor_draw.announced && !req->report_only) {
		c->cursor_draw.announced = true;
		// The views actually drawn (= atlas tiles in use), not the locate's
		// view count: a 2-view app on a 4-view-capable display draws 2.
		U_LOG_W("cursor_draw: Metal compositor drawing the cursor (%s, %.1f mm tall, %u view(s); ADR-046 "
		        "Amendment 2 B, one-time notice)",
		        req->image != NULL ? "app sprite" : "default look", size_m * 1000.0f, n);
	}
	const uint32_t att_w = (uint32_t)c->atlas_texture.width;
	const uint32_t att_h = (uint32_t)c->atlas_texture.height;
	uint32_t drawn = 0;
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t ox = (i % atlas_cols) * atlas_view_w;
		const uint32_t oy = (i / atlas_cols) * atlas_view_h;
		if (ox >= att_w || oy >= att_h) {
			continue;
		}
		MTLViewport vp = {(double)ox, (double)oy, (double)atlas_view_w, (double)atlas_view_h, 0.0, 1.0};
		[encoder setViewport:vp];
		// The scissor is mandatory: a cursor at a tile edge must not spill
		// into the neighbour view (the DP would weave it into the wrong eye),
		// nor - in a zones frame - out of its zone (#1949).
		const uint32_t tw = (ox + atlas_view_w > att_w) ? (att_w - ox) : atlas_view_w;
		const uint32_t th = (oy + atlas_view_h > att_h) ? (att_h - oy) : atlas_view_h;
		const uint32_t cx0 = (uint32_t)lroundf(clip[0] * (float)atlas_view_w);
		const uint32_t cy0 = (uint32_t)lroundf(clip[1] * (float)atlas_view_h);
		uint32_t cx1 = (uint32_t)lroundf((clip[0] + clip[2]) * (float)atlas_view_w);
		uint32_t cy1 = (uint32_t)lroundf((clip[1] + clip[3]) * (float)atlas_view_h);
		cx1 = cx1 < tw ? cx1 : tw;
		cy1 = cy1 < th ? cy1 : th;
		if (cx1 <= cx0 || cy1 <= cy0) {
			continue;
		}
		drawn++;
		if (req->report_only) {
			continue; // #1952: the app shows its OS cursor this frame
		}
		MTLScissorRect sr = {ox + cx0, oy + cy0, cx1 - cx0, cy1 - cy0};
		[encoder setScissorRect:sr];

		float xy[4][2];
		u_cursor_draw_corners(&req->view[i], height, aspect, hot_u, hot_v, xy);
		// Padded by the blur radius (a no-op at radius 0), hotspot unmoved.
		struct u_cursor_soften_quad sq;
		u_cursor_draw_soften_quad(xy, tile_px_w, tile_px_h, soft ? soften.blur_px : 0.0f, &sq);
		struct
		{
			float corners[4][4];
		} cc;
		for (int k = 0; k < 4; k++) {
			cc.corners[k][0] = sq.corners[k][0];
			cc.corners[k][1] = sq.corners[k][1];
			cc.corners[k][2] = sq.uv[k][0];
			cc.corners[k][3] = flip_v ? 1.0f - sq.uv[k][1] : sq.uv[k][1];
		}
		[encoder setVertexBytes:&cc length:sizeof(cc) atIndex:0];
		if (soft) {
			const float p[4] = {sq.radius_uv[0], sq.radius_uv[1], soften.alpha, premul ? 0.0f : 1.0f};
			[encoder setFragmentBytes:p length:sizeof(p) atIndex:0];
		}
		[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	}
	[src release];
	if (drawn > 0) {
		u_cursor_draw_report_drew(req);
	} else {
		u_cursor_draw_report_refused(req, U_CURSOR_DRAW_REFUSAL_NO_TILES);
	}

	// Hand the encoder back with a full-attachment scissor.
	MTLScissorRect full = {0, 0, att_w, att_h};
	[encoder setScissorRect:full];
}

void
comp_metal_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->cursor_draw.req = *req;
}

#ifdef XRT_BUILD_DRIVER_QWERTY
/*!
 * One path for the runtime's mode keys (ADR-065): V (@p toggle) and '0' / '1'
 * (@p selected). A digit does exactly what V does for the same target: the
 * #1499 fill check, the active-index write (which the state tracker turns into
 * XrEventDataRenderingModeChangedDXR), OUTPUT_MODE for a driver that
 * implements it, and the hardware 2D/3D request a driver that does NOT
 * implement OUTPUT_MODE needs to switch at all. Before, a digit only set
 * OUTPUT_MODE, so on such a driver '0' / '1' did nothing.
 */
static void
metal_apply_mode_key(struct comp_metal_compositor *c, bool toggle, int selected, bool qwerty_force_2d)
{
	struct xrt_device *head = c->xsysd->static_roles.head;
	const bool have_table = head != NULL && head->hmd != NULL;
	const struct u_rendering_mode_key_decision d = u_rendering_modes_decide_key(
	    have_table ? head->rendering_modes : NULL, have_table ? head->rendering_mode_count : 0,
	    have_table ? head->hmd->active_rendering_mode_index : 0, toggle, (int32_t)selected, qwerty_force_2d,
	    c->mode_fill_views);
	switch (d.action) {
	case U_RENDERING_MODE_KEY_APPLY:
		head->hmd->active_rendering_mode_index = d.target;
		xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)d.target);
		comp_metal_compositor_request_display_mode(&c->base.base, d.want_3d);
		break;
	case U_RENDERING_MODE_KEY_REFUSED:
		u_rendering_modes_log_key_refused(&head->rendering_modes[d.target], c->mode_fill_views);
		break;
	case U_RENDERING_MODE_KEY_HARDWARE_ONLY: comp_metal_compositor_request_display_mode(&c->base.base, d.want_3d); break;
	case U_RENDERING_MODE_KEY_NOTHING:
	default: break;
	}
}
#endif

/*
 *
 * #206 on macOS: the screen's refresh rate and present feedback.
 *
 */

//! Same bound as the Windows service and the Android engine.
#define METAL_PF_HORIZON_MAX_NS (200ULL * U_TIME_1MS_IN_NS)
//! Period of the debug summary line.
#define METAL_PF_LOG_PERIOD_NS ((uint64_t)U_TIME_1S_IN_NS)

static void
metal_screen_cache_release(struct metal_screen_cache *sc)
{
	if (sc != NULL && atomic_fetch_sub(&sc->refs, 1) == 1) {
		free(sc);
	}
}

/*!
 * The refresh rate of the screen the window is on, re-read at most once a
 * second (no AppKit notification reaches the commit thread cheaply, so a mode
 * change or a move to another screen is picked up within a second or two).
 *
 * Threading: the screen is looked up ON THE MAIN THREAD by a block queued here
 * (at most one in flight), which stores the CGDirectDisplayID and
 * maximumFramesPerSecond in @ref metal_screen_cache atomics. This thread reads
 * only those and the thread-safe CGDisplayCopyDisplayMode. The first second
 * therefore uses the previous value (60 at start); if the app never runs the
 * main queue, it stays at 60. Without a window on a screen (headless, hosted)
 * the last value stays too.
 */
static void
metal_update_refresh_rate(struct comp_metal_compositor *c, uint64_t now_ns)
{
	if (c->refresh_checked_ns != 0 && now_ns - c->refresh_checked_ns < (uint64_t)U_TIME_1S_IN_NS) {
		return;
	}
	c->refresh_checked_ns = now_ns;
	struct metal_screen_cache *sc = c->screen_cache;
	if (sc == NULL) {
		return;
	}

	// Ask the main thread for the screen (for the NEXT check). The block
	// retains the view and window it captures (block copy), and the box.
	NSView *view = c->view;
	NSWindow *window = c->window;
	if ((view != nil || window != nil) && !atomic_exchange(&sc->in_flight, true)) {
		atomic_fetch_add(&sc->refs, 1);
		dispatch_async(dispatch_get_main_queue(), ^{
			NSWindow *win = view != nil ? view.window : window;
			NSScreen *screen = win != nil ? win.screen : nil;
			if (screen != nil) {
				NSNumber *num = screen.deviceDescription[@"NSScreenNumber"];
				atomic_store(&sc->display_id, num != nil ? (uint32_t)num.unsignedIntValue : 0u);
				uint32_t fps = 0;
				if (@available(macOS 12.0, *)) {
					const NSInteger m = screen.maximumFramesPerSecond;
					fps = m > 0 ? (uint32_t)m : 0u;
				}
				atomic_store(&sc->max_fps, fps);
			}
			atomic_store(&sc->in_flight, false);
			metal_screen_cache_release(sc);
		});
	}

	const CGDirectDisplayID did = (CGDirectDisplayID)atomic_load(&sc->display_id);
	if (did == 0) {
		return; // not looked up yet, or no screen: keep the last value
	}
	double mode_hz = 0.0;
	CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
	if (mode != NULL) {
		mode_hz = CGDisplayModeGetRefreshRate(mode); // 0 on many built-in panels
		CGDisplayModeRelease(mode);
	}
	const double max_fps = (double)atomic_load(&sc->max_fps);
	const float hz = (float)comp_metal_pick_refresh_hz(mode_hz, max_fps);

	os_mutex_lock(&c->mutex);
	const float old_hz = c->display_refresh_rate;
	c->display_refresh_rate = hz;
	os_mutex_unlock(&c->mutex);

	if (fabsf(hz - old_hz) > 0.01f) {
		U_LOG_I("Metal compositor: display refresh %.3f Hz (display %u: mode %.3f Hz, max %.0f fps; was %.3f Hz)",
		        hz, did, mode_hz, max_fps, old_hz);
	}
}

static void
metal_pf_release(struct metal_present_feedback *fb)
{
	if (fb != NULL && atomic_fetch_sub(&fb->refs, 1) == 1) {
		os_mutex_destroy(&fb->lock);
		free(fb);
	}
}

/*!
 * NULL when DXR_WEAVE_PRESENT_FEEDBACK=0 (the Windows switch): no presented
 * handler is registered and the DP is never handed a horizon, which is the
 * behaviour before #206 reached macOS.
 */
static struct metal_present_feedback *
metal_pf_create(void)
{
	const char *e = getenv("DXR_WEAVE_PRESENT_FEEDBACK");
	if (e != NULL && e[0] == '0') {
		U_LOG_W("#206: Metal weave present feedback OFF (DXR_WEAVE_PRESENT_FEEDBACK=0) - the DP keeps its own "
		        "default horizon");
		return NULL;
	}
	struct metal_present_feedback *fb = U_TYPED_CALLOC(struct metal_present_feedback);
	if (fb == NULL) {
		return NULL;
	}
	if (os_mutex_init(&fb->lock) != 0) {
		free(fb);
		return NULL;
	}
	atomic_init(&fb->refs, 1);
	comp_weave_pf_reset(&fb->pf);
	// Same selection as the Windows service: grid unless DXR_WEAVE_PF_QUEUE=1
	// (queue) or DXR_WEAVE_PF_GRID=0 (median). All three are scored either way.
	const char *q = getenv("DXR_WEAVE_PF_QUEUE");
	const char *g = getenv("DXR_WEAVE_PF_GRID");
	fb->mode = (q != NULL && q[0] == '1') ? 2 : ((g != NULL && g[0] == '0') ? 0 : 1);
	U_LOG_W("#206: Metal weave present feedback ON - drawables' present times drive the DP's predicted scanout, "
	        "%s predictor (DXR_WEAVE_PRESENT_FEEDBACK=0 switches it off)",
	        fb->mode == 2 ? "queue" : (fb->mode == 1 ? "grid" : "median"));
	return fb;
}

//! The once-a-second debug line (commit thread, @p fb->lock NOT held).
static void
metal_pf_log_summary(struct comp_metal_compositor *c, struct metal_present_feedback *fb, uint64_t now_ns)
{
	os_mutex_lock(&fb->lock);
	const struct comp_weave_pf_stats st = comp_weave_pf_take_stats(&fb->pf, now_ns);
	const struct comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(&fb->pf);
	(void)comp_weave_pf_take_scores(&fb->pf); // keep the score window bounded
	os_mutex_unlock(&fb->lock);

	os_mutex_lock(&c->mutex);
	const float hz = c->display_refresh_rate;
	os_mutex_unlock(&c->mutex);

	// g.err_* are stated minus actual; the line reports presented minus predicted.
	U_LOG_D("#206: Metal present feedback over 1 s - weaves %" PRIu64 " (horizon handed %" PRIu64
	        "), reports %" PRIu64 " (rejected %" PRIu64 "); presented minus predicted: median %+.2f ms, "
	        "|err| p50 %.2f p95 %.2f max %.2f ms (exact %" PRIu64 " late %" PRIu64 " early %" PRIu64
	        "); weave->present median %.2f ms (min %.2f, max %.2f); horizon handed %.2f ms; "
	        "period %.3f ms measured, %.3f Hz screen",
	        fb->weaves_since_log, fb->handed_since_log, st.accepted, st.rejected, -g.err_median_ms,
	        g.abs_err_p50_ms, g.abs_err_p95_ms, g.abs_err_max_ms, g.exact, g.late, g.early, st.median_ns / 1e6,
	        st.min_ns / 1e6, st.max_ns / 1e6, fb->last_horizon_ns / 1e6, g.period_ns / 1e6, hz);
	fb->weaves_since_log = 0;
	fb->handed_since_log = 0;
}

/*!
 * Horizon for the weave about to run (0 = unknown: the DP keeps its default),
 * and record the weave under a new sequence number for the presented handler
 * (@ref metal_pf_watch_present) to report against. Call right before
 * set_predicted_scanout + process_atlas, the instant the DP's eye prediction
 * is anchored at, as the Windows service does.
 */
static uint64_t
metal_pf_begin_weave(struct comp_metal_compositor *c, uint64_t *out_seq)
{
	struct metal_present_feedback *fb = c->present_fb;
	const uint64_t start_ns = (uint64_t)os_monotonic_get_ns();

	os_mutex_lock(&fb->lock);
	const struct comp_weave_pf_statement all =
	    comp_weave_pf_state_all(&fb->pf, start_ns, start_ns, false, METAL_PF_HORIZON_MAX_NS);
	// state_all fills each slot with its own predictor, else the earlier ones'.
	const uint32_t slot =
	    fb->mode == 2 ? COMP_WEAVE_PF_QUEUE : (fb->mode == 1 ? COMP_WEAVE_PF_GRID : COMP_WEAVE_PF_MEDIAN_ONLY);
	const uint64_t stated = all.scanout_ns[slot];
	uint64_t horizon_ns = 0;
	enum comp_weave_pf_source source = COMP_WEAVE_PF_SOURCE_NONE;
	if (stated > start_ns) {
		horizon_ns = stated - start_ns;
		if (fb->mode == 2 && all.queue_used) {
			source = COMP_WEAVE_PF_SOURCE_QUEUE;
		} else if (fb->mode >= 1 && all.grid_used) {
			source = COMP_WEAVE_PF_SOURCE_GRID;
		} else {
			source = COMP_WEAVE_PF_SOURCE_MEDIAN;
		}
	}
	comp_weave_pf_note_publish(&fb->pf, source);
	fb->seq++;
	comp_weave_pf_record_weave(&fb->pf, fb->seq, start_ns, horizon_ns != 0 ? start_ns + horizon_ns : 0, &all,
	                           false);
	const uint64_t median_ns = comp_weave_pf_predict(&fb->pf, start_ns);
	const uint64_t period_ns = fb->pf.grid.period_ns;
	const uint64_t deadline_ns = fb->pf.deadline_ns;
	os_mutex_unlock(&fb->lock);

	// Lifecycle lines only (CLAUDE.md: never per frame).
	if (horizon_ns != 0) {
		fb->bad_logged = false;
		if (!fb->first_logged) {
			fb->first_logged = true;
			U_LOG_W("#206: Metal weave present feedback engaged - first horizon %.2f ms (period %.3f ms, "
			        "deadline offset %.2f ms) handed to the DP",
			        horizon_ns / 1e6, period_ns / 1e6, deadline_ns / 1e6);
		}
	} else if (median_ns > METAL_PF_HORIZON_MAX_NS && !fb->bad_logged) {
		fb->bad_logged = true;
		U_LOG_W("#206: Metal weave present feedback - every predicted horizon is outside [0, 200] ms; NOT "
		        "handed over, the DP keeps its own default");
	}

	fb->last_horizon_ns = horizon_ns;
	fb->weaves_since_log++;
	fb->handed_since_log += horizon_ns != 0 ? 1 : 0;
	if (start_ns - fb->last_log_ns >= METAL_PF_LOG_PERIOD_NS) {
		fb->last_log_ns = start_ns;
		metal_pf_log_summary(c, fb, start_ns);
	}

	*out_seq = fb->seq;
	return horizon_ns;
}

/*!
 * Report when @p drawable reached the screen, as weave @p seq. Must be called
 * before the drawable is presented. The handler runs on a Metal thread,
 * possibly after the compositor is destroyed: it holds its own reference.
 */
static void
metal_pf_watch_present(struct metal_present_feedback *fb, id<CAMetalDrawable> drawable, uint64_t seq)
{
	atomic_fetch_add(&fb->refs, 1);
	[drawable addPresentedHandler:^(id<MTLDrawable> d) {
		// 0 = never shown (dropped / replaced before scan-out): nothing to report.
		const CFTimeInterval presented_s = d.presentedTime;
		if (presented_s > 0.0) {
			// Both clocks sampled together, now; only the short distance back
			// to the present is carried across (comp_metal_present_timing.h).
			const uint64_t mono_now_ns = (uint64_t)os_monotonic_get_ns();
			const double host_now_s = CACurrentMediaTime();
			const uint64_t present_ns = comp_metal_host_to_monotonic_ns(presented_s, host_now_s, mono_now_ns);
			if (present_ns != 0) {
				os_mutex_lock(&fb->lock);
				(void)comp_weave_pf_report(&fb->pf, seq, (int64_t)present_ns, mono_now_ns);
				os_mutex_unlock(&fb->lock);
			}
		}
		metal_pf_release(fb);
	}];
}

/*
 * #2622: the frame body. Called only from metal_compositor_layer_commit(),
 * inside its @autoreleasepool — every autoreleased object this creates (the
 * drawable, command buffers, render pass descriptors, encoders) is drained
 * at the end of the frame. Anything it keeps past the frame in a struct
 * field is +1 (new / alloc / retain), never an autoreleased object.
 */
static xrt_result_t
metal_compositor_layer_commit_frame(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	struct comp_metal_compositor *c = metal_comp(xc);

	// Capture-intent poll — see u_capture_intent.h. Consumed at the
	// projection-done boundary (PROJECTION_ONLY, once cmd-buf split
	// lands) or end of frame (POST_COMPOSE).
	u_capture_intent_poll(&c->capture_intent, &c->mcp_capture);

	// XR_DXR_cursor_depth v2 (ADR-046 3a). ZERO COST UNLESS REQUESTED: two
	// field tests, both false for every session that never chained
	// XrCursorDepthSourceDXR - no copy, no buffer, no command buffer. The
	// request covers this commit only and is consumed here.
	if (c->cursor_depth.req.requested || c->cursor_depth.in_flight > 0) {
		metal_cursor_depth_harvest(c);
		if (u_cursor_depth_patch_should_sample(&c->cursor_depth.req)) {
			metal_cursor_depth_sample(c, &c->cursor_depth.req);
		}
		c->cursor_depth.req.requested = false;
	}

	// XR_DXR_cursor_depth v7 (ADR-046 Amendment 3). ZERO COST UNLESS
	// REQUESTED: two field tests, both false for every session that never
	// chained the measured-disparity source - no copy, no buffer, no command
	// buffer. The copy is encoded here, before this commit's own work, on the
	// app's queue: after the app's rendering into the views, and before the
	// compositor draws anything (the cursor sprite never reaches the copy).
	if (c->cursor_measure.req.requested || c->cursor_measure.in_flight > 0) {
		metal_cursor_measure_harvest(c);
		if (u_cursor_measure_should_sample(&c->cursor_measure.req)) {
			metal_cursor_measure_sample(c, &c->cursor_measure.req);
		}
		c->cursor_measure.req.requested = false;
	}

	// XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B). ZERO COST UNLESS
	// REQUESTED: one field test, false for every session that never chained
	// XrCursorDepthDrawInfoDXR. The request covers this commit only.
	struct u_cursor_draw_request cursor_req;
	bool cursor_pending = false;
	if (c->cursor_draw.req.requested) {
		cursor_req = c->cursor_draw.req;
		c->cursor_draw.req.requested = false;
		// #1952: a refusal is reported (the request's report starts out as
		// "never reached the cursor pass", so an early-out frame refused too).
		if (!u_cursor_draw_should_draw(&cursor_req)) {
			u_cursor_draw_report_refused(&cursor_req, U_CURSOR_DRAW_REFUSAL_INVALID_REQUEST);
		} else if (!comp_cursor_draw_debug_refuse(&cursor_req)) {
			cursor_pending = true;
		}
	}

	// Frame timing for HUD
	uint64_t now_ns = os_monotonic_get_ns();
	float dt = (c->last_frame_ns > 0) ? (float)(now_ns - c->last_frame_ns) / 1e9f : 0.016f;
	c->last_frame_ns = now_ns;

	// The predicted display period follows the window's screen (at most one
	// read a second).
	metal_update_refresh_rate(c, now_ns);

	// Runtime-owned placement (ADR-050): decide where this present goes and,
	// on the main thread, open the CA transaction and apply the pending move
	// / resize BEFORE the drawable is taken, so the frame is woven for the
	// window's new origin and size and lands with it.
	c->placement_frame_valid = false;
	if (c->placement != NULL && c->shared_texture == nil && c->metal_layer != nil) {
		c->placement_frame_valid =
		    comp_metal_placement_begin_present(c->placement, (__bridge void *)c->metal_layer, &c->placement_frame);
	}

	// Update CAMetalLayer drawable size on window resize
	if (c->metal_layer != nil && c->view != nil) {
		// contentsScale == backingScaleFactor, re-checked every frame (a
		// screen / backing change, or an app resetting its own layer).
		metal_sync_layer_scale(c, c->view, "frame");
		NSRect backing = [c->view convertRectToBacking:c->view.bounds];
		CGSize newSize = CGSizeMake(backing.size.width, backing.size.height);
		if (c->placement_frame_valid) {
			// The placement's content rect is the authority (the view itself
			// is resized only on the main thread, possibly after this).
			newSize = CGSizeMake(round(c->placement_frame.content_w * c->placement_frame.scale),
			                     round(c->placement_frame.content_h * c->placement_frame.scale));
		}
		if (c->metal_layer.drawableSize.width != newSize.width ||
		    c->metal_layer.drawableSize.height != newSize.height) {
			c->metal_layer.drawableSize = newSize;
		}
	}

	// Get output texture — either from shared IOSurface or CAMetalLayer drawable
	id<MTLTexture> output_texture = nil;
	id<CAMetalDrawable> drawable = nil;
	uint64_t pf_seq = 0; //!< #206: this weave's present-feedback sequence number, 0 = not recorded

	if (c->shared_texture != nil) {
		output_texture = c->shared_texture;
	} else {
		drawable = [c->metal_layer nextDrawable];
		if (drawable == nil) {
			// One-shot diagnostic (displayxr-unity#204 bring-up): a permanently
			// nil drawable means presents never reach the WindowServer.
			static int s_nil_logged = 0;
			if (!s_nil_logged) {
				s_nil_logged = 1;
				U_LOG_W("layer_commit: nextDrawable nil (layer=%p device=%p size=%.0fx%.0f window=%p onscreen=%d)",
				        (void *)c->metal_layer, (void *)c->metal_layer.device,
				        c->metal_layer.drawableSize.width, c->metal_layer.drawableSize.height,
				        (void *)c->view.window, c->view.window != nil ? (int)[c->view.window isVisible] : -1);
			}
			if (c->placement_frame_valid) {
				// Close the transaction (the move, if any, still lands).
				comp_metal_placement_end_present(c->placement, NULL, NULL, &c->placement_frame);
				c->placement_frame_valid = false;
			}
			return XRT_SUCCESS; // Non-fatal, skip this frame
		}
		static int s_first_drawable_logged = 0;
		if (!s_first_drawable_logged) {
			s_first_drawable_logged = 1;
			U_LOG_W("layer_commit: first drawable OK (size=%.0fx%.0f)",
			        c->metal_layer.drawableSize.width, c->metal_layer.drawableSize.height);
		}
		output_texture = drawable.texture;
	}

	id<MTLCommandBuffer> cmd_buf = [c->command_queue commandBuffer];
	if (cmd_buf == nil) {
		U_LOG_E("Failed to create command buffer");
		if (c->placement_frame_valid) {
			comp_metal_placement_end_present(c->placement, NULL, NULL, &c->placement_frame);
			c->placement_frame_valid = false;
		}
		return XRT_SUCCESS;
	}

	// Runtime mode keys (ADR-065): V toggles 2D <-> 3D, '0' / '1' select mode
	// 0 / 1. One path for both (u_rendering_modes_decide_key).
#ifdef XRT_BUILD_DRIVER_QWERTY
	if (c->xsysd != NULL) {
		bool force_2d = false;
		if (qwerty_check_display_mode_toggle(c->xsysd->xdevs, c->xsysd->xdev_count, &force_2d)) {
			metal_apply_mode_key(c, true, -1, force_2d);
		}

		// Legacy apps (no XR_DXR_display_info) only support the V toggle
		// between mode 0 (2D) and mode 1 (3D) — skip direct mode selection.
		if (!c->legacy_app_tile_scaling) {
			int render_mode = -1;
			if (qwerty_check_rendering_mode_change(c->xsysd->xdevs, c->xsysd->xdev_count, &render_mode)) {
				metal_apply_mode_key(c, false, render_mode, false);
			}
		}
	}
#endif

	// #439 Phase 3 — frame mask state. An explicit submitted mask, or any
	// Local2D layer this frame (which implies a Tier-2-style mask from its
	// rect, Q3), supersedes the canvas output rect: the weave spans the
	// client window and the mask is the sole 2D/3D selector (Phase-2 rule,
	// uniform — no third state).
	// XR_DXR_display_zones: the zones-frame flag is resolved in the same
	// scan (one coherent per-frame decision); zones frames count as
	// mask_active so metal_effective_canvas returns the full client window
	// (the output rect is inert).
	bool have_local_2d = false;
	bool zones_frame = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			have_local_2d = true;
		} else if (c->layer_accum.layers[i].data.type == XRT_LAYER_ZONE_3D) {
			zones_frame = true;
		}
	}
	const bool mask_active =
	    (c->zone_mask_active != NULL && c->zone_mask_active->submitted) || have_local_2d || zones_frame;
	c->local_2d_last_frame = have_local_2d;
	c->zones_frame = zones_frame;

	// XR_DXR_display_zones hardware leg (P4). Zone-capable DP: the per-frame
	// wish publish at the end of this commit drives the per-region switch —
	// skip the global fallback. Legacy DP (no zone slots): tier-1 fallback —
	// "any zone active => request 3D" once on the rising edge, no forced 2D
	// on the falling edge.
	if (zones_frame && !c->zones_mode_requested && !metal_zone_dp_supported(c)) {
		c->zones_mode_requested = true;
		comp_metal_compositor_request_display_mode(&c->base.base, true);
	} else if (!zones_frame) {
		c->zones_mode_requested = false;
	}

	// Reset this frame's resolved wish texture — metal_composite_local_2d
	// sets it in zones frames; a stale texture from an earlier frame must
	// never publish. (zone_publish_w/h persist harmlessly; the borrow is
	// gated on the texture.)
	c->zone_publish_tex = nil;

	struct u_canvas_rect eff_canvas = metal_effective_canvas(c, output_texture, mask_active);

	/*
	 * THE active mode for this frame: read ONCE, after the key paths above
	 * (which may move it), and used by the sync below and the zero-copy
	 * recipe, so a write from the app's xrRequestDisplayRenderingModeDXR
	 * thread between the two cannot give the frame two different modes.
	 */
	const struct xrt_rendering_mode *frame_mode = NULL;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count) {
			frame_mode = &c->xdev->rendering_modes[idx];
		}
	}
	/*
	 * ADR-047 Amendment 10: the view size follows the window's screen. When
	 * the window is on (or across) other screens, the atlas is laid out and
	 * sized from the table its app was told (the effective table) - the
	 * session's tiles and view scale are the head screen's only while the
	 * window is on it. The lens state stays the app's (its slot's): only the
	 * geometry is overlaid.
	 */
	struct xrt_rendering_mode frame_mode_eff;
	if (frame_mode != NULL && c->segments != NULL && !c->legacy_app_tile_scaling) {
		const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		struct xrt_effective_mode_table eff;
		if (comp_metal_segments_get_effective_table(c->segments, &eff) &&
		    comp_segments_view_size_overlay_mode(frame_mode, &eff, idx, &frame_mode_eff)) {
			frame_mode = &frame_mode_eff;
		}
	}
	// The instance's worst case (every claimed screen, ADR-047 Amendment 10)
	// may exceed the head display's, which sized the atlas at create.
	metal_atlas_fit_instance_worst_case(c);

	// Sync hardware_display_3d, tile layout, and per-view dimensions
	// from the frame's active mode.
	// Legacy apps: view dims are fixed at compromise scale, only update tile layout.
	if (frame_mode != NULL) {
		{
			const struct xrt_rendering_mode *mode = frame_mode;
			c->hardware_display_3d = mode->hardware_display_3d;
			if (mode->tile_columns > 0) {
				c->tile_columns = mode->tile_columns;
				c->tile_rows = mode->tile_rows;
			}
			if (!c->legacy_app_tile_scaling && mode->view_width_pixels > 0) {
				c->view_width = mode->view_width_pixels;
				c->view_height = mode->view_height_pixels;
				if (eff_canvas.valid) {
					// Effective canvas: the app's output rect, or the
					// full client window while a mask is active (#439).
					u_tiling_compute_canvas_view(mode, eff_canvas.w, eff_canvas.h,
					                             &c->view_width, &c->view_height);
				} else if (!c->owns_window && output_texture != nil) {
					// Handle app: window may differ from display size,
					// derive view dims from actual drawable backing size.
					u_tiling_compute_canvas_view(mode,
					                             (uint32_t)output_texture.width,
					                             (uint32_t)output_texture.height,
					                             &c->view_width, &c->view_height);
				}
			}
		}
	}

	// HUD is rendered after weave, before present (see below)

	// Multi-screen M3: the routing the app's last xrLocateViews handed out
	// (per-segment view sets). Only a whole-window drawable frame is ever
	// segmented, so only such a frame is routed; a routed frame is a mosaic
	// the compositor must paint, so it never zero-copies.
	struct xrt_segment_view_routing seg_route_in;
	memset(&seg_route_in, 0, sizeof(seg_route_in));
	if (c->seg_screens != NULL && c->shared_texture == nil && !eff_canvas.valid && !mask_active) {
		os_mutex_lock(&c->seg_pub_mutex);
		seg_route_in = c->seg_route;
		os_mutex_unlock(&c->seg_pub_mutex);
		if (seg_route_in.count > XRT_MAX_SEGMENTS) {
			seg_route_in.count = 0;
		}
	}

	/*
	 * ADR-044 / #1589 / #1610 — does this frame owe an encode or a blend?
	 *
	 * The swapchain FORMAT says what its bytes mean: `_SRGB` holds encoded
	 * colour, UNORM / float hold linear values. A frame whose tile is
	 * painted by exactly one full-tile projection layer out of `_SRGB`
	 * swapchains owes neither, and takes the passthrough path verbatim (the
	 * atlas is byte-identical to the pre-#1589 runtime). Every other frame
	 * renders through the atlas's `_sRGB` view: sources sampled as declared,
	 * blended in linear light, encoded once on write. The decision is the
	 * SHARED predicate's; this scan only gathers its inputs.
	 *
	 * Local2D layers do not count: they never paint the atlas (they flatten
	 * post-weave, honestly on their own — metal_local2d_honest()).
	 */
	const bool color_legacy = u_color_legacy_unorm_encoded();
	uint32_t color_layers = 0;
	bool color_base_is_projection = false;
	bool color_all_srgb = true;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const struct comp_layer *l = &c->layer_accum.layers[i];
		const enum xrt_layer_type t = l->data.type;
		const bool is_proj = t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH;
		const bool per_view = is_proj || t == XRT_LAYER_ZONE_3D;
		if (!per_view && t != XRT_LAYER_QUAD && t != XRT_LAYER_WINDOW_SPACE) {
			continue;
		}
		color_layers++;
		color_base_is_projection = is_proj;
		const uint32_t n = per_view ? l->data.view_count : 1;
		for (uint32_t v = 0; v < n && v < XRT_MAX_VIEWS; v++) {
			struct xrt_swapchain *sc = l->sc_array[v];
			if (sc == NULL) {
				continue;
			}
			struct comp_metal_swapchain *msc = metal_swapchain(sc);
			if (msc->image_count == 0 || msc->images[0] == nil ||
			    !metal_format_is_srgb(msc->images[0].pixelFormat)) {
				color_all_srgb = false;
			}
		}
	}
	const bool color_fast =
	    u_color_compose_fast_path(color_legacy, color_layers, color_base_is_projection, color_all_srgb);
	// A missing view / twin pipeline (allocation failure) degrades to the
	// passthrough path rather than drawing through a mismatched pipeline.
	const bool compose_linear = !color_fast && c->atlas_srgb_view != nil && metal_srgb_pipes_ready(c);
	if (compose_linear && !c->compose_target_logged) {
		c->compose_target_logged = true;
		U_LOG_W("Color (#1610) [metal]: compose target engaged — BGRA8Unorm_sRGB view of the BGRA8Unorm "
		        "atlas (%u layer(s), all sources _SRGB: %s); the atlas stays ENCODED",
		        color_layers, color_all_srgb ? "yes" : "no");
	}

	// Zero-copy check: can we pass the app's swapchain directly to the DP?
	bool zero_copy = false;
	id<MTLTexture> zc_texture = nil;

	// A frame carrying a runtime-drawn cursor composes into the atlas: the
	// cursor is drawn there, never into the app's own image.
	if (c->layer_accum.layer_count == 1 && seg_route_in.count == 0 && !cursor_pending) {
		struct comp_layer *layer = &c->layer_accum.layers[0];
		if (layer->data.type == XRT_LAYER_PROJECTION ||
		    layer->data.type == XRT_LAYER_PROJECTION_DEPTH) {
			const struct xrt_rendering_mode *mode = frame_mode;
			if (mode != NULL && mode->view_count <= XRT_MAX_VIEWS) {
				uint32_t vc = mode->view_count;
				// All views must reference the same swapchain.
				//
				// ADR-041: the submission must COVER the mode. Every loop
				// below reads proj.v[0..vc), so a layer carrying FEWER views
				// than the mode has tiles (PRIMARY_STEREO in a quad mode)
				// would read slots the app never wrote. `>=`, not `==`: the
				// aliased inactive tail is legal and simply unread, and
				// u_tiling_can_zero_copy() stays the sole eligibility gate.
				bool same_sc = (vc > 0 && layer->data.view_count >= vc && layer->sc_array[0] != NULL);
				for (uint32_t v = 1; v < vc && same_sc; v++) {
					if (layer->sc_array[v] != layer->sc_array[0])
						same_sc = false;
				}
				if (same_sc) {
					uint32_t img_idx = layer->data.proj.v[0].sub.image_index;
					bool same_idx = true;
					for (uint32_t v = 1; v < vc; v++) {
						if (layer->data.proj.v[v].sub.image_index != img_idx) {
							same_idx = false;
							break;
						}
					}
					bool all_array_zero = same_idx;
					for (uint32_t v = 0; v < vc && all_array_zero; v++) {
						if (layer->data.proj.v[v].sub.array_index != 0)
							all_array_zero = false;
					}
					if (all_array_zero) {
						struct comp_metal_swapchain *msc = metal_swapchain(layer->sc_array[0]);
						int32_t rxs[XRT_MAX_VIEWS], rys[XRT_MAX_VIEWS];
						uint32_t rws[XRT_MAX_VIEWS], rhs[XRT_MAX_VIEWS];
						for (uint32_t v = 0; v < vc; v++) {
							rxs[v] = layer->data.proj.v[v].sub.rect.offset.w;
							rys[v] = layer->data.proj.v[v].sub.rect.offset.h;
							rws[v] = layer->data.proj.v[v].sub.rect.extent.w;
							rhs[v] = layer->data.proj.v[v].sub.rect.extent.h;
						}
						// #1628: Metal addresses texel row 0 at the TOP, and a
						// Metal app's MTLViewport.originY counts down, so the
						// submitted offset.y is already top-origin.
						if (u_tiling_can_zero_copy(vc, rxs, rys, rws, rhs,
						                           msc->info.width, msc->info.height, mode,
						                           U_TILING_ORIGIN_TOP_LEFT)) {
							/*
							 * #1589: zero-copy hands the DP bytes it is
							 * told are ENCODED, and owns no pass in which
							 * to encode. Only an `_SRGB` swapchain's bytes
							 * are — a UNORM / float one holds LINEAR values
							 * (ADR-021 §6), so it takes the atlas path,
							 * where the compose target does the encode. A
							 * colour precondition on
							 * u_tiling_can_zero_copy()'s RESULT, never a
							 * second tiling rule (ADR-030).
							 */
							const bool color_needs_encode =
							    !metal_format_is_srgb(msc->images[img_idx].pixelFormat) &&
							    !color_legacy;
							if (color_needs_encode) {
								static bool zc_color_warned = false;
								if (!zc_color_warned) {
									zc_color_warned = true;
									U_LOG_W("[ZC] refused: reason=color_needs_encode — a "
									        "UNORM/float swapchain is scene-linear and "
									        "owes the sRGB encode, which only the compose "
									        "path can apply (#1589)");
								}
							} else {
								zero_copy = true;
								zc_texture = msc->images[img_idx];
							}
						}
					}
				}
			}
		}
	}

	// CONTENT layout from the ACTIVE MODE (#542, ADR-028): decouple the atlas
	// tile count/size from the panel HARDWARE weave-state. The atlas geometry
	// is the active mode's (the submission clamps down to it below),
	// independent of c->hardware_display_3d — that flag drives only the DP
	// weave via request_display_mode. Defaults are the mode-derived values, so
	// zones frames and the no-projection-layer case stay byte-identical; the
	// main projection layer applies the mode clamp below.
	uint32_t atlas_view_w = c->view_width;
	uint32_t atlas_view_h = c->view_height;
	uint32_t atlas_cols = c->tile_columns;
	uint32_t atlas_rows = c->tile_rows;

	// Step 1: Render layers into atlas texture (skip if zero-copy).
	// ADR-044: a frame that owes an encode or a blend renders through the
	// atlas's `_sRGB` view (encode on write, linear blending); the fast
	// path writes the UNORM atlas directly, as before.
	id<MTLTexture> atlas_target = compose_linear ? c->atlas_srgb_view : c->atlas_texture;
	if (!zero_copy && c->atlas_texture != nil && c->layer_accum.layer_count > 0) {
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = atlas_target;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		// Clear to (0,0,0,0) when the app requested transparent background so
		// projection-layer alpha=0 regions propagate through sim_display
		// alpha-native to the CAMetalLayer (isOpaque=NO) → desktop composite.
		// Otherwise clear to opaque black.
		// XR_DXR_display_zones (ADR-027): a zones frame composes N placed
		// zone layers into the window-spanning atlas — the unzoned area
		// must weave to nothing (transparent) so the MODE_ZONES composite
		// (and any #803 feather ramp) blends toward the desktop.
		// Display-referred, decoded on the CPU when the target encodes.
		pass.colorAttachments[0].clearColor =
		    metal_display_referred_clear(0.0, 0.0, 0.0, (c->transparent_background || zones_frame) ? 0.0 : 1.0,
		                                 compose_linear);
		pass.depthAttachment.texture = c->depth_texture;
		pass.depthAttachment.loadAction = MTLLoadActionClear;
		pass.depthAttachment.storeAction = MTLStoreActionDontCare;
		pass.depthAttachment.clearDepth = 1.0;

		id<MTLRenderCommandEncoder> encoder = [cmd_buf renderCommandEncoderWithDescriptor:pass];

		// XR_DXR_display_zones: zone rects are client-window px and the
		// tile spans the full window in zones frames, so the zone scale
		// target is the effective canvas (= the window; mask_active
		// includes zones frames), falling back to the output dims.
		uint32_t zones_target_w = 0;
		uint32_t zones_target_h = 0;
		if (zones_frame) {
			if (eff_canvas.valid && eff_canvas.w > 0 && eff_canvas.h > 0) {
				zones_target_w = eff_canvas.w;
				zones_target_h = eff_canvas.h;
			} else if (output_texture != nil) {
				zones_target_w = (uint32_t)output_texture.width;
				zones_target_h = (uint32_t)output_texture.height;
			}
		}

		// Painter's-order state, ONE per tile (#1598/#1621). The FIRST
		// layer into a tile is a REPLACE whatever its flags say — the
		// #225 compose-under contract — and only later layers blend per
		// their own flags. Zero-initialised per frame; the shared gate is
		// comp_layer_tile_blend_mode().
		struct comp_layer_tile_state tiles[XRT_MAX_VIEWS] = {0};

		// Render each projection / zone layer (XR_DXR_display_zones: zone
		// layers blit through the same pass at a sub-tile viewport).
		for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
			struct comp_layer *layer = &c->layer_accum.layers[i];

			const bool is_zone = layer->data.type == XRT_LAYER_ZONE_3D;
			if (layer->data.type != XRT_LAYER_PROJECTION &&
			    layer->data.type != XRT_LAYER_PROJECTION_DEPTH && !is_zone) {
				continue;
			}

			// Verify app renders at the expected resolution (not stretched).
			// Zone layers are excluded — a zone renders at its own rect
			// size by design, not the view dims.
			if (!is_zone) {
				static int rect_check_log = 0;
				for (uint32_t v = 0; v < layer->data.view_count && v < XRT_MAX_VIEWS; v++) {
					const struct xrt_rect *r = &layer->data.proj.v[v].sub.rect;
					uint32_t expected_w = c->view_width;
					uint32_t expected_h = c->view_height;
					if (r->extent.w != (int32_t)expected_w || r->extent.h != (int32_t)expected_h) {
						if (rect_check_log < 5) {
							U_LOG_W("VIEW SIZE MISMATCH: view[%u] app_rect=%ux%u "
							        "expected=%ux%u (tiles=%ux%u legacy=%d) — "
							        "app renders wrong resolution, will be stretched!",
							        v, r->extent.w, r->extent.h,
							        expected_w, expected_h,
							        c->tile_columns, c->tile_rows,
							        c->legacy_app_tile_scaling);
							rect_check_log++;
						}
					} else if (rect_check_log < 3) {
						U_LOG_I("VIEW SIZE OK: view[%u] app_rect=%ux%u matches expected=%ux%u",
						        v, r->extent.w, r->extent.h, expected_w, expected_h);
						rect_check_log++;
					}
				}
			}

			// CONTENT recipe is the ACTIVE MODE's (#542, ADR-028 §Decision 3):
			// the submission clamps DOWN to the mode, never the reverse. An
			// always-stereo app submits the xrLocateViews max view count even in
			// a mono mode (the documented compat guarantee), so without this
			// clamp a 2D mode would render a 2×1 strip instead of mono (the
			// left-shift bug class ADR-028 documents). The clamp also subsumes
			// the old legacy-app special case (a 2D mode ⇒ mono). The atlas is
			// independent of c->hardware_display_3d — that flag drives only the
			// DP weave via request_display_mode. Mirrors
			// comp_d3d11_renderer_compute_effective_layout.
			uint32_t view_count = layer->data.view_count;
			if (view_count == 0) view_count = 1;
			if (view_count > XRT_MAX_VIEWS) view_count = XRT_MAX_VIEWS;

			// Zone layers keep the mode-derived defaults (their rect is scaled
			// into the mode tile box below), so leave them alone. The mode grid
			// (c->tile_columns/rows) and per-view dims (c->view_width/height)
			// are synced from the active rendering mode every frame above.
			if (!is_zone) {
				uint32_t mode_cols = c->tile_columns > 0 ? c->tile_columns : 1;
				uint32_t mode_rows = c->tile_rows > 0 ? c->tile_rows : 1;
				uint32_t mode_tiles = mode_cols * mode_rows;
				if (view_count > mode_tiles) {
					view_count = mode_tiles;
				}
				if (view_count == 1) {
					// Mono: one tile spanning the full content region.
					atlas_cols = 1;
					atlas_rows = 1;
					atlas_view_w = mode_cols * c->view_width;
					atlas_view_h = mode_rows * c->view_height;
				} else {
					// The mode grid; an under-submitting app paints the
					// first view_count tiles.
					atlas_cols = mode_cols;
					atlas_rows = mode_rows;
					atlas_view_w = c->view_width;
					atlas_view_h = c->view_height;
				}
			}

			// Multi-screen M3: per-segment views. Each segment's local view
			// j lands in tile j at that segment's rect inside the tile (the
			// mosaic), so cropping a segment out of every tile yields its
			// own views. Any inconsistency drops the routing for the frame.
			struct metal_seg_route routes[XRT_MAX_SEGMENTS];
			uint32_t route_count = 0;
			if (!is_zone && seg_route_in.count > 0 && view_count > 1) {
				route_count = metal_route_layer(c, &seg_route_in, layer->data.view_count,
				                                atlas_cols * atlas_rows, atlas_view_w, atlas_view_h, routes);
			}
			bool route_mode_set[XRT_MAX_VIEWS] = {false};
			enum comp_layer_blend_mode route_mode[XRT_MAX_VIEWS];
			uint32_t draw_count = view_count;
			if (route_count > 0) {
				draw_count = 0;
				for (uint32_t k = 0; k < route_count; k++) {
					draw_count += routes[k].view_count;
				}
			}
			for (uint32_t draw = 0; draw < draw_count; draw++) {
				// Unrouted: draw = eye = tile. Routed: walk segment k's
				// views; `eye` is the layer view, `tile_i` its tile.
				uint32_t eye = draw;
				uint32_t tile_i = draw;
				const struct metal_seg_route *rt = NULL;
				if (route_count > 0) {
					uint32_t d = draw;
					for (uint32_t k = 0; k < route_count; k++) {
						if (d < routes[k].view_count) {
							rt = &routes[k];
							break;
						}
						d -= routes[k].view_count;
					}
					if (rt == NULL) {
						continue;
					}
					tile_i = d;
					eye = rt->first_view + d;
				}
				if (eye >= XRT_MAX_VIEWS) {
					continue;
				}
				// How this draw composites (#1621), resolved BEFORE the
				// draw can bail out so "which layer is the tile's base"
				// is a pure function of the layer LIST, not of a
				// transient swapchain hiccup (D3D11 parity).
				//
				// A zone paints a SUB-RECT, so it is never a base cover
				// and keeps its own ADR-027 alpha-over rule verbatim —
				// it marks the tile (a projection layer after it blends
				// over it) but bypasses the first-layer gate.
				enum comp_layer_blend_mode mode;
				if (tile_i < XRT_MAX_VIEWS && is_zone) {
					comp_layer_tile_mark_composited(&tiles[tile_i]);
					mode = (layer->data.flags &
					        XRT_LAYER_COMPOSITION_UNPREMULTIPLIED_ALPHA_BIT) != 0
					           ? COMP_LAYER_BLEND_STRAIGHT
					           : COMP_LAYER_BLEND_PREMULTIPLIED;
				} else if (rt != NULL && tile_i < XRT_MAX_VIEWS) {
					// The segments are disjoint: each is the layer's first
					// write into its part of the tile, so the blend mode is
					// decided once per tile and shared by its segments.
					if (!route_mode_set[tile_i]) {
						route_mode_set[tile_i] = true;
						route_mode[tile_i] = comp_layer_tile_blend_mode(&tiles[tile_i], layer->data.flags);
					}
					mode = route_mode[tile_i];
				} else {
					mode = comp_layer_tile_blend_mode(
					    tile_i < XRT_MAX_VIEWS ? &tiles[tile_i] : NULL, layer->data.flags);
				}

				struct xrt_swapchain *sc = layer->sc_array[eye];
				if (sc == NULL) {
					continue;
				}

				struct comp_metal_swapchain *msc = metal_swapchain(sc);
				uint32_t img_idx = layer->data.proj.v[eye].sub.image_index;
				if (img_idx >= msc->image_count) {
					continue;
				}

				if (msc->images[img_idx] == nil) {
					continue;
				}

				// Use sub-image norm_rect to sample correct region of source texture
				struct xrt_normalized_rect nr = layer->data.proj.v[eye].sub.norm_rect;
				if (nr.w <= 0.0f || nr.h <= 0.0f) {
					nr.x = 0.0f;
					nr.y = 0.0f;
					nr.w = 1.0f;
					nr.h = 1.0f;
				}

				// Set viewport for this eye — tile-place by the mode-derived
				// grid (#542, ADR-028). No branch on the hardware flag: the DP
				// weaves (hardware-3D) or shows the tiles flat (hardware-2D)
				// per its own mode_3d from request_display_mode.
				MTLViewport vp;
				{
					uint32_t tile_x = tile_i % atlas_cols;
					uint32_t tile_y = tile_i / atlas_cols;
					vp.originX = tile_x * atlas_view_w;
					vp.originY = tile_y * atlas_view_h;
					vp.width = atlas_view_w;
					vp.height = atlas_view_h;
					if (rt != NULL) {
						// M3 mosaic: the segment's rect inside the tile.
						vp.originX += rt->x;
						vp.originY += rt->y;
						vp.width = rt->w;
						vp.height = rt->h;
					}
				}
				if (is_zone) {
					// XR_DXR_display_zones: scale the zone rect
					// (client-window px, top-left — same orientation
					// as Metal textures) into the tile box; in zones
					// frames the tile spans the full window, so
					// scale = tile/window. Zones draw through the
					// alpha-over pipeline variants below, so
					// overlapping zones composite in layer-list order
					// (D3D11 parity; the zones-frame atlas clear is
					// transparent, so a lone zone lands bit-identical
					// to the old no-blend write).
					if (zones_target_w == 0 || zones_target_h == 0) {
						continue;
					}
					const struct xrt_rect *zr = &layer->data.zone_3d.rect;
					const double zsx = vp.width / (double)zones_target_w;
					const double zsy = vp.height / (double)zones_target_h;
					vp.originX += (double)zr->offset.w * zsx;
					vp.originY += (double)zr->offset.h * zsy;
					vp.width = (double)zr->extent.w * zsx;
					vp.height = (double)zr->extent.h * zsy;
					if (vp.width <= 0.0 || vp.height <= 0.0) {
						continue;
					}
				}
				vp.znear = 0.0;
				vp.zfar = 1.0;
				[encoder setViewport:vp];

				// Set pipeline and textures. The blend state comes from
				// the shared mode resolved above; depth stays disabled
				// for zone draws — a later overlapping zone must neither
				// be depth-rejected nor overwrite (D3D11 parity).
				[encoder setRenderPipelineState:metal_proj_pipeline_for(c, mode, compose_linear)];
				[encoder setDepthStencilState:(is_zone ? c->depth_stencil_state_disabled
				                                       : c->depth_stencil_state)];
				// The slice (imageArrayIndex — single-pass-instanced submits
				// one array texture, slices 0/1) and the colour space in one
				// view: as declared into the `_sRGB` target, non-decoding on
				// the passthrough path (metal_layer_source_view).
				id<MTLTexture> src_tex = metal_layer_source_view(
				    msc->images[img_idx], layer->data.proj.v[eye].sub.array_index, compose_linear);
				[encoder setFragmentTexture:src_tex atIndex:0];
				[encoder setFragmentSamplerState:c->sampler_linear atIndex:0];

				// Projection constants
				struct {
					float viewport[4];
					float src_rect[4];
					float color_scale[4];
					float color_bias[4];
					float swizzle_rb;
					float _pad[3];
				} constants;

				constants.viewport[0] = 0.0f;
				constants.viewport[1] = 0.0f;
				constants.viewport[2] = 1.0f;
				constants.viewport[3] = 1.0f;

				constants.src_rect[0] = nr.x;
				if (c->source_is_gl) {
					// GL renders bottom-up, IOSurface/Metal is top-down.
					// Flip Y: start at bottom of source rect, sample upward.
					constants.src_rect[1] = nr.y + nr.h;
					constants.src_rect[3] = -nr.h;
				} else {
					constants.src_rect[1] = nr.y;
					constants.src_rect[3] = nr.h;
				}
				constants.src_rect[2] = nr.w;

				constants.color_scale[0] = 1.0f;
				constants.color_scale[1] = 1.0f;
				constants.color_scale[2] = 1.0f;
				constants.color_scale[3] = 1.0f;
				constants.color_bias[0] = 0.0f;
				constants.color_bias[1] = 0.0f;
				constants.color_bias[2] = 0.0f;
				constants.color_bias[3] = 0.0f;

				// A LATER unflagged projection layer covers what is under
				// it in alpha too (OpenXR 10.6.2). The shader is where
				// that one comes from; the base blit (REPLACE) keeps the
				// app's alpha verbatim for #225.
				comp_layer_blend_fold_opaque_cover(mode, constants.color_scale,
				                                   constants.color_bias);

				constants.swizzle_rb = c->source_is_gl ? 1.0f : 0.0f;
				constants._pad[0] = constants._pad[1] = constants._pad[2] = 0.0f;

				[encoder setVertexBytes:&constants length:sizeof(constants) atIndex:0];
				[encoder setFragmentBytes:&constants length:sizeof(constants) atIndex:0];

				// Draw fullscreen triangle
				[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				[src_tex release];
			}
		}

		// Projection-only capture point — atlas now contains projection
		// content for every tile; window-space layers haven't been drawn
		// yet. Capture requires the projection commands to actually be on
		// GPU (not just recorded), so we end the projection encoder, commit
		// the cmd_buf, run the capture (which waits + blits + encodes PNG),
		// then start a fresh cmd_buf + render encoder with LoadAction=Load
		// so the window-space pass paints on top of the preserved atlas.
		// Skipped when no PROJECTION_ONLY intent is pending.
		if (c->capture_intent.pending && c->capture_intent.mode == MCP_CAPTURE_MODE_PROJECTION_ONLY) {
			[encoder endEncoding];
			[cmd_buf commit];

			metal_compositor_dispatch_capture(c, cmd_buf, MCP_CAPTURE_MODE_PROJECTION_ONLY);

			cmd_buf = [c->command_queue commandBuffer];

			MTLRenderPassDescriptor *ws_pass = [MTLRenderPassDescriptor renderPassDescriptor];
			ws_pass.colorAttachments[0].texture = atlas_target;
			ws_pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
			ws_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
			ws_pass.depthAttachment.texture = c->depth_texture;
			ws_pass.depthAttachment.loadAction = MTLLoadActionLoad;
			ws_pass.depthAttachment.storeAction = MTLStoreActionDontCare;
			encoder = [cmd_buf renderCommandEncoderWithDescriptor:ws_pass];
		}

		// Quad layers (XrCompositionLayerQuad — #1581, epic #1523).
		//
		// The Metal compositor ACCEPTED quads (comp_layer_accum_quad) but
		// never drew them, so every Khronos CTS interactive composition
		// prompt, label and reference image was invisible on this backend.
		//
		// Placement is deliberately HERE: after the PROJECTION_ONLY capture
		// above (so the MCP projection-only capture stays projection-only)
		// and in the same encoder as the window-space pass below (whose
		// render pass loads the atlas), so the /tmp/dxr_atlas_trigger dump —
		// taken after both passes — shows the quads.
		//
		// The camera is the #1580 one: for each view, the frustum the app's
		// own projection content for THAT view was rendered with. Selected
		// ONCE PER VIEW PER FRAME and hoisted out of the layer loop — a
		// hardcoded camera is exactly the defect #1580 documents (quad and
		// projection content for the same world position landing on
		// different display pixels).
		{
			uint32_t quad_view_count = atlas_cols * atlas_rows;
			if (quad_view_count == 0) {
				quad_view_count = 1;
			}
			if (quad_view_count > XRT_MAX_VIEWS) {
				quad_view_count = XRT_MAX_VIEWS;
			}

			bool any_quad = false;
			for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
				if (c->layer_accum.layers[i].data.type == XRT_LAYER_QUAD) {
					any_quad = true;
					break;
				}
			}
			for (uint32_t view = 0; any_quad && view < quad_view_count; view++) {
				// (1) Camera for this view — once, before any layer.
				struct xrt_vec3 eye = {0.0f, 0.0f, 0.0f};
				const struct xrt_vec3 *eye_ptr = NULL;
				if (c->have_cached_eye_pos && view < c->cached_eye_pos.count) {
					eye.x = c->cached_eye_pos.eyes[view].x;
					eye.y = c->cached_eye_pos.eyes[view].y;
					eye.z = c->cached_eye_pos.eyes[view].z;
					eye_ptr = &eye;
				}
				// Canvas metres are passed as 0 (unknown) on purpose: every
				// frame that carries a quad also carries a projection layer
				// (this is true of the whole CTS composition set), so leg (a)
				// of the helper always fires and the display3d synthesis is
				// never needed. Wiring the canvas is a follow-up, not a gap.
				// The return value is a DIAGNOSTIC, not "skip": `cam` is fully
				// populated on EVERY branch, including the legacy placeholder
				// (branch (c)), which returns false and logs once inside the
				// helper. Dropping the quad on false would make a fallback
				// frame silently quad-less.
				struct comp_layer_view_camera cam;
				(void)comp_layer_view_camera_select(&c->layer_accum, view, eye_ptr, 0.0f, 0.0f, &cam);

				struct xrt_matrix_4x4 view_mat, proj_mat;
				math_matrix_4x4_view_from_pose(&cam.pose, &view_mat);
				math_matrix_4x4_projection_vulkan_infinite_reverse(&cam.fov, 0.1f, &proj_mat);

				// (2) Tile box — viewport AND scissor. The scissor is
				// mandatory, not belt-and-braces: unlike the fullscreen-
				// triangle passes around it, a projected quad's geometry can
				// extend past the viewport rect, and Metal viewports do not
				// clip. The spill would land in the NEIGHBOUR view's tile and
				// the DP would weave it as ghosting in the wrong eye.
				const uint32_t tile_x = view % atlas_cols;
				const uint32_t tile_y = view / atlas_cols;
				const uint32_t ox = tile_x * atlas_view_w;
				const uint32_t oy = tile_y * atlas_view_h;

				MTLViewport vp;
				vp.originX = (double)ox;
				vp.originY = (double)oy;
				vp.width = (double)atlas_view_w;
				vp.height = (double)atlas_view_h;
				vp.znear = 0.0;
				vp.zfar = 1.0;
				[encoder setViewport:vp];

				const uint32_t att_w = (uint32_t)c->atlas_texture.width;
				const uint32_t att_h = (uint32_t)c->atlas_texture.height;
				if (ox >= att_w || oy >= att_h) {
					continue;
				}
				MTLScissorRect sr;
				sr.x = ox;
				sr.y = oy;
				sr.width = (ox + atlas_view_w > att_w) ? (att_w - ox) : atlas_view_w;
				sr.height = (oy + atlas_view_h > att_h) ? (att_h - oy) : atlas_view_h;
				if (sr.width == 0 || sr.height == 0) {
					continue;
				}
				[encoder setScissorRect:sr];

				// (3) The quads, in layer-list order.
				for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
					struct comp_layer *layer = &c->layer_accum.layers[i];
					const struct xrt_layer_data *data = &layer->data;
					if (data->type != XRT_LAYER_QUAD) {
						continue;
					}
					if (!is_layer_view_visible_n(data, view, quad_view_count)) {
						continue;
					}
					const struct xrt_layer_quad_data *q = &data->quad;

					struct xrt_swapchain *qsc = layer->sc_array[0];
					if (qsc == NULL) {
						continue;
					}
					struct comp_metal_swapchain *qmsc = metal_swapchain(qsc);
					uint32_t img_idx = q->sub.image_index;
					if (img_idx >= qmsc->image_count) {
						continue;
					}
					if (qmsc->images[img_idx] == nil) {
						continue;
					}
					// A quad always shares a frame with other layers, so it
					// is never on the fast path: sampled as declared and
					// blended in linear light into the `_sRGB` target (the
					// legacy hatch keeps the old non-decoding read). Array
					// slice handled the same way as the projection pass.
					id<MTLTexture> src_tex =
					    metal_layer_source_view(qmsc->images[img_idx], q->sub.array_index, compose_linear);

					// MVP exactly as the D3D11 renderer's render_quad_layer:
					// model = pose * scale(size.x, size.y, 1), view from the
					// camera pose, Vulkan infinite-reverse projection from the
					// camera fov at near = 0.1.
					struct xrt_matrix_4x4 model, mv, mvp;
					struct xrt_vec3 scale = {q->size.x, q->size.y, 1.0f};
					math_matrix_4x4_model(&q->pose, &scale, &model);
					math_matrix_4x4_multiply(&view_mat, &model, &mv);
					math_matrix_4x4_multiply(&proj_mat, &mv, &mvp);

					struct {
						float mvp[16];
						float post_transform[4];
						float color_scale[4];
						float color_bias[4];
					} qc;

					memcpy(qc.mvp, mvp.v, sizeof(qc.mvp));

					struct xrt_normalized_rect nr = q->sub.norm_rect;
					if (nr.w == 0.0f || nr.h == 0.0f) {
						nr.x = 0.0f;
						nr.y = 0.0f;
						nr.w = 1.0f;
						nr.h = 1.0f;
					}
					qc.post_transform[0] = nr.x;
					qc.post_transform[1] = nr.y;
					qc.post_transform[2] = nr.w;
					qc.post_transform[3] = nr.h;
					if (data->flip_y) {
						qc.post_transform[1] += qc.post_transform[3];
						qc.post_transform[3] = -qc.post_transform[3];
					}

					if (data->flags & XRT_LAYER_COMPOSITION_COLOR_BIAS_SCALE) {
						qc.color_scale[0] = data->color_scale.r;
						qc.color_scale[1] = data->color_scale.g;
						qc.color_scale[2] = data->color_scale.b;
						qc.color_scale[3] = data->color_scale.a;
						qc.color_bias[0] = data->color_bias.r;
						qc.color_bias[1] = data->color_bias.g;
						qc.color_bias[2] = data->color_bias.b;
						qc.color_bias[3] = data->color_bias.a;
					} else {
						qc.color_scale[0] = qc.color_scale[1] = qc.color_scale[2] =
						    qc.color_scale[3] = 1.0f;
						qc.color_bias[0] = qc.color_bias[1] = qc.color_bias[2] =
						    qc.color_bias[3] = 0.0f;
					}

					// #1621: the SHARED three-way rule, not the inverted
					// two-way test that used to live here (SOURCE_ALPHA_BIT
					// read as "straight"). The spec's straight-alpha switch
					// is XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT, so
					// SOURCE_ALPHA_BIT *alone* is PREMULTIPLIED and no
					// source-alpha bit at all is an OPAQUE_COVER. The old
					// mapping came from the design brief this port was
					// written from, not from the port — and it made Metal
					// and GL disagree with D3D11 on the same layer.
					//
					// A quad is never the tile's base cover, so it takes its
					// own flags: the first-layer REPLACE gate (#1598)
					// belongs to the full-tile projection blit alone.
					//
					// Resolved BEFORE the constants are written because an
					// unflagged quad is an OPAQUE_COVER, whose alpha-of-one
					// is emitted by the shader (fixed-function blending
					// cannot make a constant one) — the fold is half of that
					// mode, the pipeline below is the other.
					const enum comp_layer_blend_mode mode = comp_layer_blend_mode(data->flags);
					comp_layer_blend_fold_opaque_cover(mode, qc.color_scale, qc.color_bias);

					[encoder setRenderPipelineState:metal_quad_pipeline_for(c, mode, compose_linear)];
					[encoder setDepthStencilState:c->depth_stencil_state_disabled];
					[encoder setFragmentTexture:src_tex atIndex:0];
					[encoder setFragmentSamplerState:c->sampler_linear atIndex:0];
					[encoder setVertexBytes:&qc length:sizeof(qc) atIndex:0];
					[encoder setFragmentBytes:&qc length:sizeof(qc) atIndex:0];
					[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip
					            vertexStart:0
					            vertexCount:4];
					[src_tex release];
				}
			}

			// Hand the encoder back with a full-attachment scissor — the
			// window-space pass below sets its own viewport but NOT its own
			// scissor, and a stale per-tile scissor would clip it.
			if (any_quad && c->atlas_texture != nil) {
				MTLScissorRect full;
				full.x = 0;
				full.y = 0;
				full.width = (NSUInteger)c->atlas_texture.width;
				full.height = (NSUInteger)c->atlas_texture.height;
				[encoder setScissorRect:full];
			}
		}

		// Window-space layers (XR_DXR_win32_window_binding) — drawn into
		// each per-eye tile of the atlas with horizontal disparity shift,
		// so the display processor weaves them in stereo just like projection
		// content. Mirrors d3d11_compositor_layer_window_space + the renderer
		// window-space pass.
		// HUD tiles align with the projection tiles: same mode-derived grid
		// (#542, ADR-028), independent of the hardware weave-state.
		uint32_t mode_views_ws = atlas_cols;
		for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
			struct comp_layer *layer = &c->layer_accum.layers[i];
			if (layer->data.type != XRT_LAYER_WINDOW_SPACE) {
				continue;
			}
			const struct xrt_layer_window_space_data *ws = &layer->data.window_space;
			struct xrt_swapchain *sc = layer->sc_array[0];
			if (sc == NULL) {
				continue;
			}
			struct comp_metal_swapchain *msc = metal_swapchain(sc);
			uint32_t img_idx = ws->sub.image_index;
			if (img_idx >= msc->image_count) {
				continue;
			}
			if (msc->images[img_idx] == nil) {
				continue;
			}
			// Like a quad, a window-space layer is never on the fast path:
			// sampled as its DECLARED format and blended in linear light into
			// the `_sRGB` target (ADR-044 §7: the vk_native #1795 behaviour).
			// An `_SRGB` HUD of encoded bytes reads back its bytes; a UNORM
			// one is linear and is encoded once.
			id<MTLTexture> src_tex = metal_layer_source_view(msc->images[img_idx], ws->sub.array_index, compose_linear);

			// #1788: window-space layers BLEND over the projection content,
			// same rule as D3D11/D3D12, vk_native and GL (#1786/#1787):
			// SOURCE_ALPHA_BIT clear means premultiplied bytes (colour src
			// ONE), set means straight (colour src SOURCE_ALPHA); colour dst
			// and the alpha "over" (ONE / ONE_MINUS_SOURCE_ALPHA) are shared,
			// so atlas alpha survives for transparent sessions (#225/#1784).
			// The blended projection pipelines carry exactly those factors.
			// Deliberately NOT comp_layer_blend_mode() (#1599): see the
			// comment in comp_d3d11_renderer.cpp's window-space draw. And
			// never projection_pipeline — its REPLACE is for the base blit.
			bool ws_premultiplied =
			    (layer->data.flags & XRT_LAYER_COMPOSITION_BLEND_TEXTURE_SOURCE_ALPHA_BIT) == 0;
			id<MTLRenderPipelineState> ws_pipeline =
			    metal_proj_pipeline_for(c,
			                            ws_premultiplied ? COMP_LAYER_BLEND_PREMULTIPLIED : COMP_LAYER_BLEND_STRAIGHT,
			                            compose_linear);

			// Source UV sub-rect (default to full texture if not specified)
			struct xrt_normalized_rect nr = ws->sub.norm_rect;
			if (nr.w <= 0.0f || nr.h <= 0.0f) {
				nr.x = 0.0f; nr.y = 0.0f; nr.w = 1.0f; nr.h = 1.0f;
			}

			for (uint32_t eye = 0; eye < mode_views_ws; eye++) {
				uint32_t tile_x = eye % atlas_cols;
				uint32_t tile_y = eye / atlas_cols;

				// Per-view disparity, graded across the view sweep (#413):
				// first view = -half, last = +half. Degenerates to the
				// classic -/+ pair for 2-view modes; one view = no shift.
				float half_disp = ws->disparity / 2.0f;
				float eye_shift = 0.0f;
				if (mode_views_ws > 1) {
					float t = (float)eye / (float)(mode_views_ws - 1);
					eye_shift = -half_disp + ws->disparity * t;
				}

				// Per-eye sub-rect within the atlas, in atlas pixels. The
				// projection_pipeline shader expects viewport=(0,0,1,1) and
				// emits a fullscreen triangle in NDC; the MTLViewport
				// clamps that to the sub-rect we want filled. This way we
				// reuse the existing shader without per-quad geometry.
				float tile_origin_x = (float)(tile_x * atlas_view_w);
				float tile_origin_y = (float)(tile_y * atlas_view_h);
				float tile_w = (float)atlas_view_w;
				float tile_h = (float)atlas_view_h;

				MTLViewport vp;
				vp.originX = tile_origin_x + (ws->x + eye_shift) * tile_w;
				vp.originY = tile_origin_y + ws->y * tile_h;
				vp.width = ws->width * tile_w;
				vp.height = ws->height * tile_h;
				vp.znear = 0.0;
				vp.zfar = 1.0;
				if (vp.width <= 0.0 || vp.height <= 0.0) {
					continue;
				}
				[encoder setViewport:vp];

				[encoder setRenderPipelineState:ws_pipeline];
				[encoder setDepthStencilState:c->depth_stencil_state];
				[encoder setFragmentTexture:src_tex atIndex:0];
				[encoder setFragmentSamplerState:c->sampler_linear atIndex:0];

				struct {
					float viewport[4];
					float src_rect[4];
					float color_scale[4];
					float color_bias[4];
					float swizzle_rb;
					float _pad[3];
				} constants;

				// Fullscreen-triangle settings — MTLViewport already does
				// the sub-rect clamp.
				constants.viewport[0] = 0.0f;
				constants.viewport[1] = 0.0f;
				constants.viewport[2] = 1.0f;
				constants.viewport[3] = 1.0f;

				constants.src_rect[0] = nr.x;
				constants.src_rect[1] = nr.y;
				constants.src_rect[2] = nr.w;
				constants.src_rect[3] = nr.h;
				if (layer->data.flip_y) {
					constants.src_rect[1] = nr.y + nr.h;
					constants.src_rect[3] = -nr.h;
				}

				constants.color_scale[0] = 1.0f;
				constants.color_scale[1] = 1.0f;
				constants.color_scale[2] = 1.0f;
				constants.color_scale[3] = 1.0f;
				constants.color_bias[0] = 0.0f;
				constants.color_bias[1] = 0.0f;
				constants.color_bias[2] = 0.0f;
				constants.color_bias[3] = 0.0f;
				constants.swizzle_rb = 0.0f;
				constants._pad[0] = constants._pad[1] = constants._pad[2] = 0.0f;

				[encoder setVertexBytes:&constants length:sizeof(constants) atIndex:0];
				[encoder setFragmentBytes:&constants length:sizeof(constants) atIndex:0];
				[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
			}
			[src_tex release];
		}

		// XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): the runtime-drawn
		// cursor, LAST - over the projection, quad and window-space layers,
		// never occluded - and before the display processor. Inside this
		// encoder, so the /tmp/dxr_atlas_trigger dump below shows it.
		if (cursor_pending) {
			// A zones frame draws only a zone request (the state tracker
			// sends nothing else there) and vice versa; belt and braces.
			if (zones_frame != cursor_req.zone_valid) {
				u_cursor_draw_report_refused(&cursor_req, U_CURSOR_DRAW_REFUSAL_ZONE_MISMATCH);
				if (!c->cursor_draw.warned_zones) {
					c->cursor_draw.warned_zones = true;
					U_LOG_W("cursor_draw: zones frame / zone request mismatch - cursor not drawn "
					        "(one-time warning)");
				}
			} else {
				uint32_t canvas_px_w = 0, canvas_px_h = 0;
				if (eff_canvas.valid && eff_canvas.w > 0 && eff_canvas.h > 0) {
					canvas_px_w = eff_canvas.w;
					canvas_px_h = eff_canvas.h;
				} else if (output_texture != nil) {
					canvas_px_w = (uint32_t)output_texture.width;
					canvas_px_h = (uint32_t)output_texture.height;
				}
				metal_cursor_draw(c, encoder, &cursor_req, atlas_cols, atlas_rows, atlas_view_w, atlas_view_h,
				                  compose_linear, canvas_px_w, canvas_px_h, zones_target_w, zones_target_h,
				                  seg_route_in.count > 0);
			}
		}

		[encoder endEncoding];
	}

	// File-triggered atlas dump for autonomous screenshot verification.
	// `touch /tmp/dxr_atlas_trigger` and the next frame writes the
	// composited content region (post WS-layer pass, pre display
	// processor) to /tmp/dxr_atlas.png. Mirrors the Windows D3D11-
	// service screenshot trigger pattern; lets Claude Code inspect
	// composited output without TCC permissions for screencapture.
	{
		const char *trigger = "/tmp/dxr_atlas_trigger";
		struct stat st;
		if (c->atlas_texture != nil && atlas_cols > 0 && atlas_rows > 0 &&
		    atlas_view_w > 0 && atlas_view_h > 0 && stat(trigger, &st) == 0) {
			unlink(trigger);
			// Mode-derived content region (#542, ADR-028): the active mode's.
			uint32_t cw = atlas_cols * atlas_view_w;
			uint32_t ch = atlas_rows * atlas_view_h;
			if (cw > (uint32_t)c->atlas_texture.width)  cw = (uint32_t)c->atlas_texture.width;
			if (ch > (uint32_t)c->atlas_texture.height) ch = (uint32_t)c->atlas_texture.height;
			size_t pitch = (size_t)cw * 4;
			size_t bytes = pitch * ch;
			id<MTLBuffer> stg = [c->device newBufferWithLength:bytes
			                                           options:MTLResourceStorageModeShared];
			if (stg != nil) {
				[cmd_buf commit];
				[cmd_buf waitUntilCompleted];
				id<MTLCommandBuffer> bcb = [c->command_queue commandBuffer];
				id<MTLBlitCommandEncoder> bl = [bcb blitCommandEncoder];
				[bl copyFromTexture:c->atlas_texture
				        sourceSlice:0 sourceLevel:0
				       sourceOrigin:MTLOriginMake(0, 0, 0)
				         sourceSize:MTLSizeMake(cw, ch, 1)
				           toBuffer:stg destinationOffset:0
				 destinationBytesPerRow:pitch
				destinationBytesPerImage:bytes];
				[bl endEncoding];
				[bcb commit];
				[bcb waitUntilCompleted];
				uint8_t *src = (uint8_t *)stg.contents;
				uint8_t *out = malloc(bytes);
				if (out != NULL) {
					for (size_t i = 0; i < bytes; i += 4) {
						out[i+0] = src[i+2]; out[i+1] = src[i+1];
						out[i+2] = src[i+0]; out[i+3] = src[i+3];
					}
					stbi_write_png("/tmp/dxr_atlas.png", (int)cw, (int)ch, 4, out, (int)pitch);
					free(out);
				}
				// #2624: +1 from newBufferWithLength: (MRR file); the blit
				// completed above and `src` is not read past this point.
				[stg release];
				cmd_buf = [c->command_queue commandBuffer];
			}
		}
	}

	// Step 2: Process atlas through display processor, or simple blit fallback.
	// Zero-copy hands the DP the app's own image. The DP is told the atlas is
	// ENCODED and samples whatever it is handed, so an `_SRGB` image must
	// reach it through its non-decoding view: decoding on that read would
	// land linear values under an ENCODED stamp (ADR-044 §4).
	id<MTLTexture> zc_raw_view = (zero_copy && zc_texture != nil) ? metal_layer_source_view(zc_texture, 0, false) : nil;
	id<MTLTexture> atlas_src = zero_copy ? zc_raw_view : c->atlas_texture;
	if (c->display_processor != NULL && atlas_src != nil) {
		// Crop atlas to content dims before passing to DP.
		// The DP expects texture dimensions to match content exactly.
		// Content is the active-mode layout (#542, ADR-028), orthogonal to the
		// hardware state — the DP weaves/flattens these tiles per its own
		// mode_3d (it picks weave vs blit from the tile grid: >1 ⇒ weave).
		uint32_t content_w = atlas_cols * atlas_view_w;
		uint32_t content_h = atlas_rows * atlas_view_h;

		// Verify content region fits within atlas
		if (content_w > c->atlas_width || content_h > c->atlas_height) {
			static int crop_err_log = 0;
			if (crop_err_log < 3) {
				U_LOG_W("CROP-BLIT OVERFLOW: content=%ux%u > atlas=%ux%u "
				        "(vw=%u vh=%u tiles=%ux%u legacy=%d)",
				        content_w, content_h,
				        c->atlas_width, c->atlas_height,
				        atlas_view_w, atlas_view_h,
				        atlas_cols, atlas_rows,
				        c->legacy_app_tile_scaling);
				crop_err_log++;
			}
		}
		id<MTLTexture> dp_src = atlas_src;

		if (content_w != c->atlas_width || content_h != c->atlas_height) {
			// Lazily (re)create intermediate texture at content dims
			if (c->dp_input_width != content_w || c->dp_input_height != content_h) {
				[c->dp_input_texture release];
				MTLTextureDescriptor *desc = [MTLTextureDescriptor
				    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
				    width:content_w height:content_h mipmapped:NO];
				desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
				c->dp_input_texture = [c->device newTextureWithDescriptor:desc];
				c->dp_input_width = content_w;
				c->dp_input_height = content_h;
				U_LOG_I("Metal crop: created DP input texture %ux%u (atlas %ux%u)",
				        content_w, content_h, c->atlas_width, c->atlas_height);
			}

			// Blit content region from atlas into intermediate texture
			id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
			// Clamp to the atlas: a window larger than the display the atlas
			// was sized for (a runtime-owned resize past the screen, a window
			// spanning displays) must not read past it — the Metal debug layer
			// asserts on that and the overflow is undefined otherwise.
			[blit copyFromTexture:atlas_src
			          sourceSlice:0
			          sourceLevel:0
			         sourceOrigin:MTLOriginMake(0, 0, 0)
			           sourceSize:MTLSizeMake(MIN(content_w, (uint32_t)atlas_src.width),
			                                  MIN(content_h, (uint32_t)atlas_src.height), 1)
			            toTexture:c->dp_input_texture
			     destinationSlice:0
			     destinationLevel:0
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
			[blit endEncoding];
			dp_src = c->dp_input_texture;
		}

		// Debug only (DXR_DEBUG_ATLAS_PATTERN=lr_white_black): the DP weaves a
		// fixed pattern instead of the app's content — tile 0 (left view) pure
		// white, every other tile pure black, opaque.
		{
			id<MTLTexture> pattern = metal_debug_atlas_pattern(c, cmd_buf, atlas_cols, atlas_rows,
			                                                  atlas_view_w, atlas_view_h);
			if (pattern != nil) {
				dp_src = pattern;
			}
		}

		// DP target: full output_texture dims. The canvas sub-rect is
		// communicated via canvas_offset_x/y + canvas_width/height so the DP
		// writes into the sub-rect within the shared IOSurface, matching
		// where the app reads from (ADR-010).
		uint32_t dp_target_w = (uint32_t)output_texture.width;
		uint32_t dp_target_h = (uint32_t)output_texture.height;

		// #491 part 3 — flatten the 2D-under layers PRE-weave and hand them to
		// the DP (it composites `backdrop over captured-desktop` under the 3D).
		// nil ⟹ no under-layers (DP clears its backdrop). Encoded on cmd_buf
		// before process_atlas. (Code-only on Windows — macOS CI gates the
		// compile; visual needs a Mac+Leia eyeball.)
		{
			metal_desktop_bg_probe(c, cmd_buf, dp_src, atlas_cols * atlas_view_w, atlas_rows * atlas_view_h);
			uint32_t bd_w = 0, bd_h = 0;
			id<MTLTexture> bd_tex =
			    metal_flatten_backdrop_2d(c, cmd_buf, dp_target_w, dp_target_h, &bd_w, &bd_h);
			metal_backdrop_dump_if_triggered(c, cmd_buf, bd_tex, bd_w, bd_h);
			metal_rear_budget_tick(c);
			xrt_display_processor_metal_set_background_2d(c->display_processor,
			                                              (__bridge void *)bd_tex, bd_w, bd_h);
		}

		/*
		 * Multi-screen (ADR-047 D2 on macOS): does this window span displays?
		 * Only for a whole-window drawable frame (a zones / Local2D / mask
		 * frame, an output rect or the shared-IOSurface path keeps the
		 * single-DP path). A window on the primary display only also stays
		 * single-DP, exactly as before.
		 */
		bool seg_split = false;
		struct comp_metal_seg_window seg_win;
		memset(&seg_win, 0, sizeof(seg_win));
		if (c->seg_screens != NULL && c->shared_texture == nil && drawable != nil && !eff_canvas.valid &&
		    !mask_active && metal_seg_window(c, output_texture, &seg_win)) {
			if (c->seg_rebuild || c->segments == NULL) {
				// The app thread reads c->segments for eyes (M3): change it under the lock.
				// A new list (a display hotplug) re-tables the live manager in place,
				// so a segment DP whose screen is still listed the same way survives.
				os_mutex_lock(&c->seg_pub_mutex);
				const bool fresh = c->segments == NULL;
				if (fresh) {
					c->segments = comp_metal_segments_create((__bridge void *)c->device,
					                                         (__bridge void *)c->command_queue);
				}
				if (c->segments != NULL && (fresh || c->seg_rebuild)) {
					comp_metal_segments_set_screens(c->segments, c->seg_screens, c->seg_sys_info,
					                                c->seg_pinned_display_id, &c->seg_session);
					// Display hotplug: the session DP got its panel back unchanged
					// (same serial, place and OS handle) — its window-bound weaver is
					// kept, so tell it the session's 2D/3D mode again (the lens of a
					// replugged panel comes up in its default state).
					const bool owns = comp_metal_segments_session_owns(c->segments);
					if (!fresh && owns && !c->seg_session_owned && c->display_processor != NULL) {
						U_LOG_W("segments: the session DP owns its screen again (same panel replugged) — "
						        "kept its weaver, re-sent the display mode (3D=%d)",
						        (int)c->hardware_display_3d);
						(void)xrt_display_processor_metal_request_display_mode(
						    c->display_processor, c->hardware_display_3d && !c->window_hidden);
					}
					c->seg_session_owned = owns;
				}
				c->seg_rebuild = false;
				os_mutex_unlock(&c->seg_pub_mutex);
			}
			if (comp_metal_segments_enabled(c->segments)) {
				const uint32_t mode_index = (c->xdev != NULL && c->xdev->hmd != NULL)
				                                ? c->xdev->hmd->active_rendering_mode_index
				                                : 0;
				seg_split = comp_metal_segments_update(c->segments, &seg_win, mode_index);
				// Every segment DP follows the session's 2D/3D mode, like the primary.
				comp_metal_segments_set_display_mode(c->segments, c->hardware_display_3d);
				// ADR-047 Amendment 10: the view size follows the window's
				// screen. Runs on every weave with a placed window - also the
				// ones that do not split (zero-copy on the session screen) - so
				// the size follows the window back. Evaluated against the
				// drawable in backing px (comp_metal_segments_geom.h). Legacy
				// apps never see the table (their size is the compromise).
				if (!c->legacy_app_tile_scaling && c->xdev != NULL) {
					const uint32_t cap_w = c->seg_sys_info != NULL ? c->seg_sys_info->atlas_width_pixels : 0;
					const uint32_t cap_h = c->seg_sys_info != NULL ? c->seg_sys_info->atlas_height_pixels : 0;
					(void)comp_metal_segments_update_view_size(c->segments, c->xdev->rendering_modes,
					                                           c->xdev->rendering_mode_count,
					                                           c->mode_fill_views, cap_w, cap_h);
				}
			}
		}

		/*
		 * M3: publish the table this weave took, for the next xrLocateViews
		 * to frame per-segment views from (count 0 = one view set).
		 */
		if (c->seg_screens != NULL) {
			struct xrt_segment_metrics m;
			memset(&m, 0, sizeof(m));
			if (seg_split) {
				(void)comp_metal_segments_get_metrics(c->segments, c->display_processor != NULL, &m);
			}
			// ADR-047 Amendment 10: the table the window's app is told
			// (invalid on the session screen: the head's table stands).
			if (!c->legacy_app_tile_scaling) {
				(void)comp_metal_segments_get_effective_table(c->segments, &m.table);
			}
			os_mutex_lock(&c->seg_pub_mutex);
			m.generation = c->seg_pub.generation;
			struct xrt_segment_metrics prev = c->seg_pub;
			prev.generation = m.generation;
			if (memcmp(&prev, &m, sizeof(m)) != 0) {
				m.generation++;
			}
			c->seg_pub = m;
			os_mutex_unlock(&c->seg_pub_mutex);
		}

		// #206 on macOS: the weave->scanout horizon the drawables' measured
		// present times predict for this weave, handed to the session DP
		// before it weaves (0 = unknown: its own default). Only a frame that
		// reaches a drawable is recorded: that is what the report measures.
		// The DP of another screen's segment gets no horizon (its panel's
		// vsync is not the one this drawable is presented against).
		if (c->present_fb != NULL && drawable != nil) {
			const uint64_t horizon_ns = metal_pf_begin_weave(c, &pf_seq);
			xrt_display_processor_metal_set_predicted_scanout(c->display_processor, horizon_ns);
		}

		if (seg_split) {
			struct comp_metal_segments_frame sf;
			memset(&sf, 0, sizeof(sf));
			sf.command_buffer = (__bridge void *)cmd_buf;
			sf.src_texture = (__bridge void *)dp_src;
			sf.view_width = atlas_view_w;
			sf.view_height = atlas_view_h;
			sf.tile_columns = atlas_cols;
			sf.tile_rows = atlas_rows;
			sf.target_texture = (__bridge void *)output_texture;
			sf.target_width = dp_target_w;
			sf.target_height = dp_target_h;
			sf.transparent_background = c->transparent_background;
			sf.primary_dp = c->display_processor;
			sf.primary_present_origin = c->placement_frame_valid;
			sf.active_slot = (c->xdev != NULL && c->xdev->hmd != NULL)
			                     ? c->xdev->hmd->active_rendering_mode_index
			                     : 0;
			comp_metal_segments_record(c->segments, &sf);
		} else {
		// Runtime-owned placement (ADR-050): the DP is told the APPLIED
		// origin of the window this frame lands in. A DP that polls its own
		// view position must let this call win.
		if (c->placement_frame_valid) {
			xrt_display_processor_metal_set_present_origin(c->display_processor,
			                                               c->placement_frame.present_origin_x,
			                                               c->placement_frame.present_origin_y);
		}
		metal_dp_assert_atlas_encoding(c, XRT_ATLAS_ENCODING_ENCODED);
		// Effective canvas (#439): while a mask is active this is the
		// full client-window rect — the DP weaves every pixel the mask
		// can select (Phase-2 rule).
		xrt_display_processor_metal_process_atlas(
		    c->display_processor,
		    (__bridge void *)cmd_buf,
		    (__bridge void *)dp_src,
		    atlas_view_w,
		    atlas_view_h,
		    atlas_cols,
		    atlas_rows,
		    (uint32_t)MTLPixelFormatBGRA8Unorm,
		    (__bridge void *)output_texture,
		    dp_target_w,
		    dp_target_h,
		    eff_canvas.valid ? eff_canvas.x : 0,
		    eff_canvas.valid ? eff_canvas.y : 0,
		    eff_canvas.valid ? eff_canvas.w : 0,
		    eff_canvas.valid ? eff_canvas.h : 0);
		}
	} else {
		// No display processor: simple blit passthrough.
		MTLRenderPassDescriptor *blit_pass = [MTLRenderPassDescriptor renderPassDescriptor];
		blit_pass.colorAttachments[0].texture = output_texture;
		blit_pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		blit_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		blit_pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

		id<MTLRenderCommandEncoder> blit_encoder = [cmd_buf renderCommandEncoderWithDescriptor:blit_pass];

		if (atlas_src != nil) {
			[blit_encoder setRenderPipelineState:c->blit_pipeline];
			[blit_encoder setFragmentTexture:atlas_src atIndex:0];
			[blit_encoder setFragmentSamplerState:c->sampler_linear atIndex:0];
			[blit_encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		}

		[blit_encoder endEncoding];
	}

	// #1581 — cache the DP's predicted eye positions AFTER process_atlas
	// (which is what updates the weaver's eye tracker), the way the GL
	// compositor does. The per-view camera helper needs an eye position while
	// composing layers, which happens before the NEXT process_atlas, so it can
	// only ever see last frame's. No per-frame logging (CLAUDE.md).
	if (c->display_processor != NULL) {
		struct xrt_eye_positions fresh_eyes = {0};
		if (xrt_display_processor_metal_get_predicted_eye_positions(c->display_processor, &fresh_eyes) &&
		    fresh_eyes.valid) {
			c->cached_eye_pos = fresh_eyes;
			c->have_cached_eye_pos = true;
			// N6 Part 1 (#2144): the per-frame answer feeds the ring, keyed
			// by the time it was asked.
			u_eye_history_push(&c->eye_hist, &fresh_eyes, (int64_t)os_monotonic_get_ns());
		}
	}

	// #439 Phase 3 — masked 2D/3D composite. When a mask is active
	// (explicit submitted mask, or implicit from this frame's Local2D
	// layer rects) the post-weave output is mask-lerped against the
	// flattened Local2D layers. Layers/mask are the 2D authority.
	if (mask_active) {
		metal_composite_local_2d(c, cmd_buf, output_texture, &eff_canvas, have_local_2d);
	}

	// HUD overlay (post-weave, before present)
	if (c->owns_window) {
		metal_compositor_render_hud(c, dt, cmd_buf, output_texture);
	}

	// Mirror the IOSurface output into the external window's CAMetalLayer
	// drawable so the native window actually shows content (otherwise it's
	// just whatever the AppKit background draws — i.e. solid grey).
	// Only relevant when both a shared IOSurface AND an external view are
	// present (the editor preview / Unity standalone path).
	if (c->shared_texture != nil && c->metal_layer != nil && !c->owns_window) {
		id<CAMetalDrawable> mirror = [c->metal_layer nextDrawable];
		if (mirror != nil) {
			id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
			NSUInteger w = MIN(output_texture.width, mirror.texture.width);
			NSUInteger h = MIN(output_texture.height, mirror.texture.height);
			[blit copyFromTexture:output_texture
			          sourceSlice:0
			          sourceLevel:0
			         sourceOrigin:MTLOriginMake(0, 0, 0)
			           sourceSize:MTLSizeMake(w, h, 1)
			            toTexture:mirror.texture
			     destinationSlice:0
			     destinationLevel:0
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
			[blit endEncoding];
			[cmd_buf presentDrawable:mirror];
		}
	}

	// #206: report when this frame reaches the screen (before it is presented).
	if (pf_seq != 0 && drawable != nil) {
		metal_pf_watch_present(c->present_fb, drawable, pf_seq);
	}

	// Present and commit
	if (c->placement_frame_valid) {
		// presentsWithTransaction: commit, wait until scheduled, present
		// explicitly, close the transaction that moved the window (or hand
		// both to the main thread) — comp_metal_placement_end_present.
		[cmd_buf commit];
		comp_metal_placement_end_present(c->placement, (__bridge void *)cmd_buf, (__bridge void *)drawable,
		                                 &c->placement_frame);
		c->placement_frame_valid = false;
	} else {
		if (drawable != nil) {
			[cmd_buf presentDrawable:drawable];
		}
		[cmd_buf commit];
	}

	// For shared texture mode, wait for GPU completion so the IOSurface
	// is fully written before the app reads it.
	if (c->shared_texture != nil) {
		[cmd_buf waitUntilCompleted];
	}

	// #224 / ADR-027 P4: sideband-sync this client's zone state with the DP
	// — in zones frames this publishes the WISH the composite resolved
	// (CPU-uploaded textures, content valid independent of GPU progress);
	// in legacy frames the sticky submitted mask; the clear edge otherwise.
	metal_sync_zone_mask_to_dp(c);

	// Post-compose capture (#210). Skipped if the intent was projection-
	// only (consumed earlier once the cmd-buf split lands) or empty.
	metal_compositor_dispatch_capture(c, cmd_buf, MCP_CAPTURE_MODE_POST_COMPOSE);

	// Reset layer accumulator
	c->layer_accum.layer_count = 0;

	[zc_raw_view release];

	return XRT_SUCCESS;
}

/*
 * #2622: this file is MRR, and layer_commit runs on the app's frame thread,
 * which typically has no autorelease pool of its own (a plain pthread / a
 * render thread never drains one). Without a pool here every autoreleased
 * per-frame Metal object — the CAMetalDrawable from nextDrawable, the
 * command buffer, render pass descriptors, encoders — is either logged as
 * "autoreleased with no pool in place" and leaked, or parked in an
 * outer pool that is never popped. One pool per frame drains them all.
 */
static xrt_result_t
metal_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	@autoreleasepool {
		return metal_compositor_layer_commit_frame(xc, sync_handle);
	}
}

static void
metal_compositor_destroy(struct xrt_compositor *xc)
{
	struct comp_metal_compositor *c = metal_comp(xc);

	U_LOG_I("Destroying Metal compositor");

	// #2671: join the visibility tracker before anything its callback touches
	// (the DP). It takes no lock, so the join cannot wait on one.
	u_window_visibility_destroy(&c->visibility);

	// Uninstall the MCP capture hook before we drop any GPU resources —
	// the MCP thread can no longer request a readback against us after
	// this returns.
	mcp_capture_uninstall();
	mcp_capture_fini(&c->mcp_capture);

	// Wrap teardown in @autoreleasepool so autoreleased Metal objects
	// (drawables, command buffers, textures) are drained immediately
	// while backing resources still exist — prevents crash when the
	// run loop's pool drains after the compositor is already freed.
	@autoreleasepool {

	// 0. Give the window's drag / resize back to AppKit (ADR-050).
	comp_metal_placement_destroy(&c->placement);

	// 1. GPU drain — wait for all in-flight command buffers to finish
	//    before releasing any resources they may reference.
	if (c->command_queue != nil) {
		id<MTLCommandBuffer> fence = [c->command_queue commandBuffer];
		[fence commit];
		[fence waitUntilCompleted];
	}

	// 2. Nil metal_layer early — prevents AppKit callbacks from
	//    acquiring new drawables during teardown.
	c->metal_layer = nil;

	// 3. Release DP crop texture
	[c->dp_input_texture release];
	c->dp_input_texture = nil;

	// 3b. Multi-screen: segment DPs + crop textures, before the primary DP.
	comp_metal_segments_destroy(&c->segments);
	free(c->seg_screens);
	c->seg_screens = NULL;
	free(c->seg_sys_info);
	c->seg_sys_info = NULL;

	// 3c. Live desktop background (#2264): drop the capture first.
	comp_metal_desktop_bg_destroy(&c->desktop_bg);
	comp_metal_alpha_probe_destroy(&c->alpha_probe);
	comp_metal_bg_preview_destroy(&c->bg_preview);
	comp_rear_budget_fini(&c->rear_budget);

	// 4. Destroy display processor — first withdrawing this client's zone
	// contribution from the vendor's union (#224 P4 clear-on-teardown edge).
	if (c->display_processor != NULL) {
		if (c->zone_published) {
			xrt_display_processor_metal_clear_local_zone_mask(c->display_processor);
			c->zone_published = false;
		}
		xrt_display_processor_metal_destroy(&c->display_processor);
	}

	// 4. Release shared texture resources (MRR — explicit release)
	[c->shared_texture release];
	c->shared_texture = nil;
	if (c->shared_iosurface != NULL) {
		CFRelease(c->shared_iosurface);
		c->shared_iosurface = NULL;
	}

	// 4b. Release #439 zone-mask consumer resources. The active explicit
	// mask itself is owned by its oxr handle (destroyed via
	// zone_mask_destroy before the session compositor goes away) — only
	// drop the borrow here.
	c->zone_mask_active = NULL;
	// XR_DXR_display_zones: drop the frame-wish borrow + auto-wish raster
	// (+ the P4 publish-source borrow).
	c->frame_wish = NULL;
	c->zone_frame_wish_last = NULL;
	c->zone_publish_tex = nil;
	c->zones_frame = false;
	[c->wish_mask_tex release];
	c->wish_mask_tex = nil;
	free(c->wish_mask_bytes);
	c->wish_mask_bytes = NULL;
	// #800/#803 — per-zone opt-in feather composite mask.
	[c->feather_mask_tex release];
	c->feather_mask_tex = nil;
	free(c->feather_mask_bytes);
	c->feather_mask_bytes = NULL;
	c->feather_mask_w = 0;
	c->feather_mask_h = 0;
	c->feather_rect_count = 0;
	[c->implicit_mask_tex release];
	c->implicit_mask_tex = nil;
	free(c->implicit_mask_bytes);
	c->implicit_mask_bytes = NULL;
	[c->local2d_scratch_srgb release];
	c->local2d_scratch_srgb = nil;
	[c->local2d_scratch release];
	c->local2d_scratch = nil;
	[c->weave_scratch release];
	c->weave_scratch = nil;
	[c->backdrop_scratch_srgb release];
	c->backdrop_scratch_srgb = nil;
	[c->backdrop_scratch release]; // #491 part 3
	c->backdrop_scratch = nil;
	[c->local2d_premult_pipeline release];
	c->local2d_premult_pipeline = nil;
	[c->local2d_unpremult_pipeline release];
	c->local2d_unpremult_pipeline = nil;
	[c->masked_composite_pipeline release];
	c->masked_composite_pipeline = nil;
	[c->sampler_nearest release];
	c->sampler_nearest = nil;

	// 5. Release HUD resources
	u_hud_destroy(&c->hud);
	[c->hud_texture release];
	c->hud_texture = nil;
	[c->hud_blit_pipeline release];
	c->hud_blit_pipeline = nil;

	// 6. Release Metal resources (MRR — explicit release)
	[c->atlas_srgb_view release]; // a view: released before the atlas it aliases
	c->atlas_srgb_view = nil;
	[c->atlas_texture release];
	c->atlas_texture = nil;
	// XR_DXR_cursor_depth 3a readback slots (nil unless ever requested); the
	// GPU drain above has already retired their command buffers.
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_depth.buf); s++) {
		[c->cursor_depth.cb[s] release];
		c->cursor_depth.cb[s] = nil;
		[c->cursor_depth.buf[s] release];
		c->cursor_depth.buf[s] = nil;
	}
	// XR_DXR_cursor_depth v7 staging slots (nil unless ever requested).
	for (uint32_t s = 0; s < ARRAY_SIZE(c->cursor_measure.buf); s++) {
		[c->cursor_measure.cb[s] release];
		c->cursor_measure.cb[s] = nil;
		[c->cursor_measure.buf[s] release];
		c->cursor_measure.buf[s] = nil;
	}
	// XR_DXR_cursor_depth v5 draw resources (nil unless ever requested).
	for (uint32_t p = 0; p < 2; p++) {
		for (uint32_t s = 0; s < 2; s++) {
			[c->cursor_draw.pipe[p][s] release];
			c->cursor_draw.pipe[p][s] = nil;
			[c->cursor_draw.pipe_soft[p][s] release];
			c->cursor_draw.pipe_soft[p][s] = nil;
		}
	}
	[c->cursor_draw.default_tex release];
	c->cursor_draw.default_tex = nil;
	comp_cursor_look_fini(&c->cursor_draw.look);
	[c->depth_texture release];
	c->depth_texture = nil;
	[c->projection_pipeline release];
	c->projection_pipeline = nil;
	[c->proj_premult_pipeline release];
	c->proj_premult_pipeline = nil;
	[c->proj_straight_pipeline release];
	c->proj_straight_pipeline = nil;
	[c->quad_straight_pipeline release];
	c->quad_straight_pipeline = nil;
	[c->quad_premult_pipeline release];
	c->quad_premult_pipeline = nil;
	[c->quad_opaque_pipeline release];
	c->quad_opaque_pipeline = nil;
	// ADR-044 _sRGB-target twins (all nil under the legacy hatch).
	[c->srgb_pipes.projection release];
	[c->srgb_pipes.proj_premult release];
	[c->srgb_pipes.proj_straight release];
	[c->srgb_pipes.quad_straight release];
	[c->srgb_pipes.quad_premult release];
	[c->srgb_pipes.quad_opaque release];
	[c->srgb_pipes.local2d_premult release];
	[c->srgb_pipes.local2d_unpremult release];
	memset(&c->srgb_pipes, 0, sizeof(c->srgb_pipes));
	[c->blit_pipeline release];
	c->blit_pipeline = nil;
	[c->sampler_linear release];
	c->sampler_linear = nil;
	[c->depth_stencil_state release];
	c->depth_stencil_state = nil;
	[c->depth_stencil_state_disabled release];
	c->depth_stencil_state_disabled = nil;

	// 6. Close window synchronously inside @autoreleasepool so the
	//    NSWindow dealloc (and its frame view cascade) happens NOW,
	//    while all backing resources are still valid.
	if (c->owns_window && c->window != nil) {
		if (c->view != nil) {
			// Autoreleased placeholder (MRR, #2624): the window retains it
			// and the enclosing @autoreleasepool drops the alloc's +1.
			[c->window setContentView:[[[NSView alloc] init] autorelease]];
		}
		c->view = nil;

		// Close must happen on the main thread. Use dispatch_sync
		// (not async) so dealloc occurs inside this @autoreleasepool.
		NSWindow *window = c->window;
		c->window = nil;
		void (^closeBlock)(void) = ^{
			[window orderOut:nil];
			[window close];
			// releasedWhenClosed is NO (#2624): balance the alloc.
			[window release];
		};
		if ([NSThread isMainThread]) {
			closeBlock();
		} else {
			dispatch_sync(dispatch_get_main_queue(), closeBlock);
		}
	} else {
		// Not our window — just detach views.
		c->view = nil;
	}

	// 8. Release remaining objects (MRR — explicit release required)
	[c->command_queue release];
	c->command_queue = nil;
	[c->device release];
	c->device = nil;

	} // @autoreleasepool — all autoreleased ObjC objects drained here

	os_mutex_destroy(&c->seg_pub_mutex);
	os_mutex_destroy(&c->mutex);
	u_eye_history_destroy(&c->eye_hist); // N6 Part 1 (#2144)
	// #206: drop the compositor's reference; a presented handler still in
	// flight holds its own and frees the box when it runs.
	metal_pf_release(c->present_fb);
	c->present_fb = NULL;
	// A refresh block still queued on main holds its own reference.
	metal_screen_cache_release(c->screen_cache);
	c->screen_cache = NULL;

	free(c);
}

/*
 *
 * Supported formats
 *
 */

static const int64_t metal_supported_formats[] = {
    (int64_t)MTLPixelFormatRGBA8Unorm,
    (int64_t)MTLPixelFormatRGBA8Unorm_sRGB,
    (int64_t)MTLPixelFormatBGRA8Unorm,
    (int64_t)MTLPixelFormatBGRA8Unorm_sRGB,
    (int64_t)MTLPixelFormatRGBA16Float,
    (int64_t)MTLPixelFormatRGB10A2Unorm,
    (int64_t)MTLPixelFormatDepth32Float,
};

#define METAL_NUM_SUPPORTED_FORMATS (sizeof(metal_supported_formats) / sizeof(metal_supported_formats[0]))

/*
 *
 * Public API
 *
 */

void *
comp_metal_swapchain_get_texture(struct xrt_swapchain *xsc, uint32_t index)
{
	struct comp_metal_swapchain *msc = metal_swapchain(xsc);
	if (index >= msc->image_count) {
		return NULL;
	}
	return (__bridge void *)msc->images[index];
}

/*
 *
 * XR_DXR_local_3d_zone — zone-mask entry points (#439 Phase 3)
 *
 * Tier 1/2 author into the CPU-canonical buffer; submit uploads to the
 * R8Unorm texture (sticky, last-submit-wins). All entry points take the
 * compositor mutex (cheap).
 *
 */

xrt_result_t
comp_metal_compositor_zone_mask_create(struct xrt_compositor *xc, uint32_t w, uint32_t h, void **out_mask)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	if (out_mask == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	os_mutex_lock(&c->mutex);

	// 0 lets the compositor choose: the client-window backing size.
	if (w == 0 || h == 0) {
		uint32_t win_w = 0;
		uint32_t win_h = 0;
		if (!metal_window_backing_dims(c, c->shared_texture, &win_w, &win_h)) {
			os_mutex_unlock(&c->mutex);
			U_LOG_E("zone_mask_create: no window dims available for auto-size");
			return XRT_ERROR_ALLOCATION;
		}
		w = win_w;
		h = win_h;
	}

	struct comp_metal_zone_mask *mask = U_TYPED_CALLOC(struct comp_metal_zone_mask);
	if (mask == NULL) {
		os_mutex_unlock(&c->mutex);
		return XRT_ERROR_ALLOCATION;
	}

	MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
	                                                                                width:w
	                                                                               height:h
	                                                                            mipmapped:NO];
	desc.usage = MTLTextureUsageShaderRead;
	desc.storageMode = MTLStorageModeShared;
	mask->tex = [c->device newTextureWithDescriptor:desc];
	mask->author_bytes = (uint8_t *)malloc((size_t)w * h);
	if (mask->tex == nil || mask->author_bytes == NULL) {
		U_LOG_E("zone_mask_create: allocation failed (%ux%u)", w, h);
		[mask->tex release];
		free(mask->author_bytes);
		free(mask);
		os_mutex_unlock(&c->mutex);
		return XRT_ERROR_ALLOCATION;
	}
	mask->w = w;
	mask->h = h;
	// Default to all-3D — submit-without-author == whole-window 3D.
	memset(mask->author_bytes, 0xFF, (size_t)w * h);

	os_mutex_unlock(&c->mutex);

	U_LOG_W("Zone mask created: %ux%u (Metal, Tier 1/2)", w, h);
	*out_mask = mask;
	return XRT_SUCCESS;
}

xrt_result_t
comp_metal_compositor_zone_mask_set_whole(struct xrt_compositor *xc, void *mask_ptr, bool enable_3d)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	struct comp_metal_zone_mask *mask = (struct comp_metal_zone_mask *)mask_ptr;
	if (mask == NULL || mask->author_bytes == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	os_mutex_lock(&c->mutex);
	memset(mask->author_bytes, enable_3d ? 0xFF : 0x00, (size_t)mask->w * mask->h);
	os_mutex_unlock(&c->mutex);
	return XRT_SUCCESS;
}

xrt_result_t
comp_metal_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                          void *mask_ptr,
                                          uint32_t count,
                                          const struct xrt_rect *rects)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	struct comp_metal_zone_mask *mask = (struct comp_metal_zone_mask *)mask_ptr;
	if (mask == NULL || mask->author_bytes == NULL || (count > 0 && rects == NULL)) {
		return XRT_ERROR_ALLOCATION;
	}

	os_mutex_lock(&c->mutex);

	// M=0 everywhere, then M=1 inside each rect (client-window px, clamped).
	memset(mask->author_bytes, 0x00, (size_t)mask->w * mask->h);
	for (uint32_t i = 0; i < count; i++) {
		int32_t x0 = rects[i].offset.w;
		int32_t y0 = rects[i].offset.h;
		int32_t x1 = x0 + rects[i].extent.w;
		int32_t y1 = y0 + rects[i].extent.h;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > (int32_t)mask->w) x1 = (int32_t)mask->w;
		if (y1 > (int32_t)mask->h) y1 = (int32_t)mask->h;
		if (x1 <= x0 || y1 <= y0) {
			continue;
		}
		for (int32_t y = y0; y < y1; y++) {
			memset(mask->author_bytes + (size_t)y * mask->w + x0, 0xFF, (size_t)(x1 - x0));
		}
	}

	os_mutex_unlock(&c->mutex);
	return XRT_SUCCESS;
}

xrt_result_t
comp_metal_compositor_zone_mask_acquire_rt(
    struct xrt_compositor *xc, void *mask_ptr, void **out_rt, uint32_t *out_w, uint32_t *out_h)
{
	// No Metal Tier-3 binding type in XR_DXR_local_3d_zone v3 — oxr maps
	// this to XR_ERROR_FEATURE_UNSUPPORTED.
	(void)xc;
	(void)mask_ptr;
	(void)out_rt;
	(void)out_w;
	(void)out_h;
	return XRT_ERROR_NOT_IMPLEMENTED;
}

xrt_result_t
comp_metal_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask_ptr)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	struct comp_metal_zone_mask *mask = (struct comp_metal_zone_mask *)mask_ptr;
	if (mask == NULL || mask->tex == nil || mask->author_bytes == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	os_mutex_lock(&c->mutex);
	[mask->tex replaceRegion:MTLRegionMake2D(0, 0, mask->w, mask->h)
	             mipmapLevel:0
	               withBytes:mask->author_bytes
	             bytesPerRow:mask->w];
	mask->submitted = true;
	c->zone_mask_active = mask;
	c->zone_publish_seq++; // #224 P4: new content generation for the DP publish
	os_mutex_unlock(&c->mutex);

	U_LOG_I("Zone mask submitted: %ux%u (Metal)", mask->w, mask->h);
	return XRT_SUCCESS;
}

void
comp_metal_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask_ptr)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	struct comp_metal_zone_mask *mask = (struct comp_metal_zone_mask *)mask_ptr;
	if (mask == NULL) {
		return;
	}

	os_mutex_lock(&c->mutex);
	if (c->zone_mask_active == mask) {
		// Reverts to the rect-derived behavior on the next frame.
		c->zone_mask_active = NULL;
	}
	// XR_DXR_display_zones: never leave a dangling frame-wish reference.
	if (c->frame_wish == mask) {
		c->frame_wish = NULL;
	}
	// #224 P4: drop the seq-dedup cache (pointer may be reused by a future
	// alloc) and any per-frame publish source borrowed from this mask.
	if (c->zone_frame_wish_last == mask) {
		c->zone_frame_wish_last = NULL;
	}
	if (c->zone_publish_tex == mask->tex) {
		c->zone_publish_tex = nil;
	}
	os_mutex_unlock(&c->mutex);

	[mask->tex release];
	free(mask->author_bytes);
	free(mask);
}

void
comp_metal_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask)
{
	struct comp_metal_compositor *c = metal_comp(xc);

	// Per-frame reference (XR_DXR_display_zones): oxr sets this on every
	// zones frame before layer_commit, NULL meaning auto-derive. Consumed
	// by the commit's composite; harmlessly stale on zero-zone frames (the
	// zones branch never reads it there).
	os_mutex_lock(&c->mutex);
	c->frame_wish = (struct comp_metal_zone_mask *)mask;
	os_mutex_unlock(&c->mutex);
}

bool
comp_metal_compositor_zone_get_hw_caps(struct xrt_compositor *xc, uint32_t *out_grid_w, uint32_t *out_grid_h)
{
	// sim_display has no switchable-lens zone grid — compositor consumer only.
	(void)xc;
	if (out_grid_w != NULL) {
		*out_grid_w = 0;
	}
	if (out_grid_h != NULL) {
		*out_grid_h = 0;
	}
	return false;
}

bool
comp_metal_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	if (out_w == NULL || out_h == NULL || c->view_width == 0 || c->view_height == 0) {
		return false;
	}
	*out_w = c->view_width;
	*out_h = c->view_height;
	return true;
}

static void
metal_visibility_changed(void *userdata, bool hidden);

xrt_result_t
comp_metal_compositor_create(struct xrt_device *xdev,
                             void *window_handle,
                             void *command_queue_ptr,
                             void *dp_factory_metal,
                             bool offscreen,
                             void *shared_iosurface,
                             bool transparent_background,
                             struct xrt_compositor_native **out_xc)
{
	U_LOG_W("comp_metal_compositor_create: window_handle=%p, offscreen=%d, shared_iosurface=%p, dp_factory=%p, transparent_background=%d",
	        window_handle, offscreen, shared_iosurface, dp_factory_metal, (int)transparent_background);

	struct comp_metal_compositor *c = U_TYPED_CALLOC(struct comp_metal_compositor);
	if (c == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	u_eye_history_init(&c->eye_hist); // N6 Part 1 (#2144)

	int ret = os_mutex_init(&c->mutex);
	if (ret != 0) {
		free(c);
		return XRT_ERROR_ALLOCATION;
	}

	c->xdev = xdev;
	// Set up Metal device and command queue.
	// This file is compiled WITHOUT ARC (see CMakeLists.txt), so ObjC
	// object lifetimes must be managed explicitly with retain/release.
	if (command_queue_ptr != NULL) {
		// Use app-provided command queue (Metal native apps)
		c->command_queue = (__bridge id<MTLCommandQueue>)command_queue_ptr;
		[c->command_queue retain];
		c->device = c->command_queue.device;
		[c->device retain];
	} else {
		// Create own Metal device + queue (Vulkan apps routed through Metal for presentation)
		c->device = MTLCreateSystemDefaultDevice();
		if (c->device == nil) {
			U_LOG_E("Failed to create Metal device");
			os_mutex_destroy(&c->mutex);
			free(c);
			return XRT_ERROR_VULKAN;
		}
		c->command_queue = [c->device newCommandQueue];
		if (c->command_queue == nil) {
			U_LOG_E("Failed to create Metal command queue");
			[c->device release];
			os_mutex_destroy(&c->mutex);
			free(c);
			return XRT_ERROR_VULKAN;
		}
		U_LOG_I("Created internal Metal device + command queue for Vulkan presentation");
	}
	c->display_refresh_rate = 60.0f; // until the window's screen is read (metal_update_refresh_rate)
	c->offscreen = offscreen;
	c->transparent_background = transparent_background;

	// Get display dimensions from device.
	// screens[0] holds the logical (point) size — used for NSWindow creation.
	// The atlas texture must be at Retina (physical pixel) resolution so
	// the app's retina-resolution swapchain isn't downscaled then re-upscaled.
	uint32_t display_width = 0;
	uint32_t display_height = 0;
	if (xdev != NULL && xdev->hmd != NULL &&
	    xdev->hmd->screens[0].w_pixels > 0) {
		display_width = xdev->hmd->screens[0].w_pixels;
		display_height = xdev->hmd->screens[0].h_pixels;
	}
	if (display_width == 0) display_width = 1920;
	if (display_height == 0) display_height = 1080;

	// Scale to Retina physical pixels
	CGFloat backing_scale = [NSScreen mainScreen].backingScaleFactor;
	c->backing_scale = (float)backing_scale;
	uint32_t pixel_width = (uint32_t)(display_width * backing_scale);
	uint32_t pixel_height = (uint32_t)(display_height * backing_scale);

	// Window / headless setup
	U_LOG_W("Window/headless decision: window_handle=%p, shared_iosurface=%p, offscreen=%d",
	        window_handle, shared_iosurface, offscreen);
	NSView *external_view = (__bridge NSView *)window_handle;
	if (external_view != nil) {
		if (!setup_external_window(c, external_view, transparent_background)) {
			os_mutex_destroy(&c->mutex);
			free(c);
			return XRT_ERROR_VULKAN;
		}
	} else if (shared_iosurface == NULL) {
		// Only create a window when there's no shared IOSurface.
		// With IOSurface, we render headless — no window needed.
		if (!create_window(c, display_width, display_height, transparent_background)) {
			os_mutex_destroy(&c->mutex);
			free(c);
			return XRT_ERROR_VULKAN;
		}
	} else {
		// Headless mode: shared IOSurface without a window.
		// No NSWindow, no NSView, no CAMetalLayer — output goes
		// directly to the IOSurface-backed MTLTexture.
		c->window = nil;
		c->view = nil;
		c->metal_layer = nil;
		c->owns_window = false;
		U_LOG_I("Headless mode — no window (IOSurface shared texture)");
	}

	// Set up shared IOSurface texture if provided
	if (shared_iosurface != NULL) {
		IOSurfaceRef surface = (IOSurfaceRef)shared_iosurface;
		CFRetain(surface);
		c->shared_iosurface = surface;

		size_t iosW = IOSurfaceGetWidth(surface);
		size_t iosH = IOSurfaceGetHeight(surface);

		uint32_t iosFourCC = IOSurfaceGetPixelFormat(surface);
		MTLPixelFormat iosFormat = iosurface_fourcc_to_metal_format(iosFourCC);

		MTLTextureDescriptor *ioDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:iosFormat
		                                                                                  width:iosW
		                                                                                 height:iosH
		                                                                              mipmapped:NO];
		ioDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		ioDesc.storageMode = MTLStorageModeShared;
		c->shared_texture = [c->device newTextureWithDescriptor:ioDesc
		                                             iosurface:surface
		                                                 plane:0];
		if (c->shared_texture == nil) {
			U_LOG_E("Failed to create MTLTexture from IOSurface (%zux%zu)", iosW, iosH);
			CFRelease(c->shared_iosurface);
			c->shared_iosurface = NULL;
		} else {
			U_LOG_W("Created shared IOSurface texture: %zux%zu", iosW, iosH);
		}
	}

	// Initialize tile layout and per-view dimensions from active rendering mode
	uint32_t init_view_w = pixel_width / 2;  // fallback: half display
	uint32_t init_view_h = pixel_height;
	c->tile_columns = 2;
	c->tile_rows = 1;
	if (xdev != NULL && xdev->hmd != NULL) {
		uint32_t idx = xdev->hmd->active_rendering_mode_index;
		if (idx < xdev->rendering_mode_count) {
			const struct xrt_rendering_mode *mode = &xdev->rendering_modes[idx];
			if (mode->tile_columns > 0) {
				c->tile_columns = mode->tile_columns;
				c->tile_rows = mode->tile_rows;
			}
			if (mode->view_width_pixels > 0) {
				init_view_w = mode->view_width_pixels;
				init_view_h = mode->view_height_pixels;
			}
		}
	}

	// Worst-case atlas = max across all rendering modes.
	// With near-square tiling, a 1x2 layout can be taller than the display.
	uint32_t atlas_w = pixel_width;
	uint32_t atlas_h = pixel_height;
	if (xdev != NULL && xdev->rendering_mode_count > 0) {
		for (uint32_t mi = 0; mi < u_device_rendering_modes_envelope_count(xdev); mi++) {
			const struct xrt_rendering_mode *m = &xdev->rendering_modes[mi];
			// Device-published DISPLAY-scoped table — the worst-case input to
			// u_tiling_compute_system_atlas below. Per-frame view/atlas dims
			// are CANVAS-scoped (the app's window when it owns one), so these
			// legitimately differ from what layer_commit reports; the tag is
			// here because that difference reads as a bug in a log otherwise.
			U_LOG_W("MODE[%u] '%s' (display-scoped worst case): tiles=%ux%u scale=%.2fx%.2f "
			        "view=%ux%u atlas=%ux%u",
			        mi, m->mode_name, m->tile_columns, m->tile_rows,
			        m->view_scale_x, m->view_scale_y,
			        m->view_width_pixels, m->view_height_pixels,
			        m->atlas_width_pixels, m->atlas_height_pixels);
		}
		u_tiling_compute_system_atlas(xdev->rendering_modes,
		                              u_device_rendering_modes_envelope_count(xdev),
		                              &atlas_w, &atlas_h);
		U_LOG_W("System atlas worst-case: %ux%u (fallback was %ux%u)",
		        atlas_w, atlas_h, pixel_width, pixel_height);
	}

	// ADR-044: state the colour regime once (the evidence line a capture is
	// judged against), and that no atlas encoding has been declared yet.
	u_color_log_state_once("metal");
	c->dp_atlas_encoding_latched = -1;

	// Compile shaders
	if (!compile_shaders(c)) {
		os_mutex_destroy(&c->mutex);
		free(c);
		return XRT_ERROR_VULKAN;
	}

	// Create atlas texture at worst-case Retina resolution
	if (!create_atlas_texture(c, atlas_w, atlas_h, init_view_w, init_view_h)) {
		os_mutex_destroy(&c->mutex);
		free(c);
		return XRT_ERROR_VULKAN;
	}

	// Create display processor if factory provided
	if (dp_factory_metal != NULL) {
		xrt_dp_factory_metal_fn_t factory = (xrt_dp_factory_metal_fn_t)dp_factory_metal;
		xrt_result_t xret = factory(
		    (__bridge void *)c->device,
		    (__bridge void *)c->command_queue,
		    window_handle,
		    &c->display_processor);
		if (xret != XRT_SUCCESS) {
			U_LOG_W("Display processor creation failed, continuing without it");
		}
	}
	comp_rear_budget_init(&c->rear_budget, "metal");
	metal_desktop_bg_init(c);
	c->hardware_display_3d = true; // Start in 3D mode (session begin will confirm)

	// Multi-screen: the published segment table + routing (M3).
	os_mutex_init(&c->seg_pub_mutex);

	// Create HUD overlay for runtime-owned windows
	if (c->owns_window) {
		u_hud_create(&c->hud, pixel_width);
	}

	// Set up xrt_compositor_native vtable
	struct xrt_compositor *xc = &c->base.base;

	xc->get_swapchain_create_properties = metal_compositor_get_swapchain_create_properties;
	xc->create_swapchain = metal_compositor_create_swapchain;
	xc->import_swapchain = metal_compositor_import_swapchain;
	xc->import_fence = metal_compositor_import_fence;
	xc->create_semaphore = metal_compositor_create_semaphore;
	xc->begin_session = metal_compositor_begin_session;
	xc->end_session = metal_compositor_end_session;
	xc->predict_frame = metal_compositor_predict_frame;
	xc->wait_frame = metal_compositor_wait_frame;
	xc->mark_frame = metal_compositor_mark_frame;
	xc->begin_frame = metal_compositor_begin_frame;
	xc->discard_frame = metal_compositor_discard_frame;
	xc->layer_begin = metal_compositor_layer_begin;
	xc->layer_projection = metal_compositor_layer_projection;
	xc->layer_projection_depth = metal_compositor_layer_projection_depth;
	xc->layer_quad = metal_compositor_layer_quad;
	// #1547: the Metal lane advertises the KHR layer extensions instance-wide;
	// a NULL slot must fail the layer, not the process (#1544).
	xc->layer_cube = metal_compositor_layer_cube;
	xc->layer_cylinder = metal_compositor_layer_cylinder;
	xc->layer_equirect1 = metal_compositor_layer_equirect1;
	xc->layer_equirect2 = metal_compositor_layer_equirect2;
	xc->layer_window_space = metal_compositor_layer_window_space;
	xc->layer_local_2d = metal_compositor_layer_local_2d;
	xc->layer_zone_3d = metal_compositor_layer_zone_3d;
	xc->layer_commit = metal_compositor_layer_commit;
	xc->destroy = metal_compositor_destroy;

	// Compositor info
	struct xrt_compositor_info *info = &c->base.base.info;
	info->format_count = METAL_NUM_SUPPORTED_FORMATS;
	for (uint32_t i = 0; i < info->format_count; i++) {
		info->formats[i] = metal_supported_formats[i];
	}

	// Native compositor manages its own visibility/focus
	info->initial_visible = true;
	info->initial_focused = true;

	// #2671: the window's visibility drives the lens wish. Last, so the DP
	// exists before the first transition. Not for an offscreen (hidden) window
	// or a headless IOSurface session: nothing there is the window the panel
	// shows.
	if (c->view != nil && !c->offscreen) {
		c->visibility =
		    u_window_visibility_create((__bridge void *)c->view, NULL, "metal", metal_visibility_changed, c);
	}

	// Install MCP capture_frame hook + arm the trigger-file path (#210).
	// Last, once nothing below can fail (#2623): the hook is a process
	// global, and an earlier failure return frees c without uninstalling it.
	mcp_capture_init(&c->mcp_capture);
	mcp_capture_install(&c->mcp_capture);

	// #206 on macOS: present feedback for the DP's predicted scanout. Only
	// where frames are presented to a drawable (not a headless IOSurface
	// session); after the last failure return, which frees c without it.
	if (c->shared_texture == nil && c->metal_layer != nil) {
		c->present_fb = metal_pf_create(); // NULL = off (DXR_WEAVE_PRESENT_FEEDBACK=0)
	}
	// The window's screen for the refresh rate (main-thread lookups, refcounted).
	c->screen_cache = U_TYPED_CALLOC(struct metal_screen_cache);
	if (c->screen_cache != NULL) {
		atomic_init(&c->screen_cache->refs, 1);
	}

	*out_xc = &c->base;

	U_LOG_W("Metal compositor created: device=%s, atlas=%ux%u (tiles %ux%u)",
	        c->device.name.UTF8String,
	        c->tile_columns * c->view_width, c->tile_rows * c->view_height,
	        c->tile_columns, c->tile_rows);

	return XRT_SUCCESS;
}

bool
comp_metal_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                                  struct xrt_eye_positions *out_eye_pos)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	if (c->display_processor == NULL) {
		return false;
	}

	const bool ok = xrt_display_processor_metal_get_predicted_eye_positions(c->display_processor, out_eye_pos);
	if (ok && out_eye_pos->valid) {
		// N6 Part 1 (#2144): keyed by the time it was asked.
		u_eye_history_push(&c->eye_hist, out_eye_pos, (int64_t)os_monotonic_get_ns());
	}
	return ok;
}

bool
comp_metal_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                           int64_t target_ns,
                                           struct xrt_eye_positions *out_eye_pos)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	// N6 Part 1 (#2144): a DP WITHOUT the target-time slot keeps today's
	// behaviour exactly — its own get_predicted_eye_positions answer,
	// unchanged (it is already vendor-predicted; sampling it again at the
	// target would double the horizon). Only a DP that HAS the slot gets
	// display-time sampling; if that slot fails, the ring is read at the
	// target CLAMPED to its newest sample (never extrapolated).
	const bool has = xrt_display_processor_metal_has_eye_positions_at(c->display_processor);
	if (has && xrt_display_processor_metal_get_eye_positions_at(c->display_processor, target_ns, out_eye_pos) &&
	    out_eye_pos->valid) {
		return true;
	}
	if (has && u_eye_history_get_clamped(&c->eye_hist, target_ns, out_eye_pos) != U_EYE_HISTORY_RESULT_EMPTY) {
		return out_eye_pos->valid;
	}
	return comp_metal_compositor_get_predicted_eye_positions(xc, out_eye_pos) && out_eye_pos->valid;
}

bool
comp_metal_compositor_get_display_dimensions(struct xrt_compositor *xc,
                                             float *out_width_m,
                                             float *out_height_m)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	if (c->display_processor == NULL) {
		return false;
	}
	return xrt_display_processor_metal_get_display_dimensions(c->display_processor, out_width_m, out_height_m);
}

static bool
get_window_metrics_impl(struct comp_metal_compositor *c, struct xrt_window_metrics *out_metrics)
{
	memset(out_metrics, 0, sizeof(*out_metrics));

	// Compute window metrics compositor-side whenever we have a backing
	// NSView — our own window (hosted) OR the app's external view (handle /
	// texture). The metrics view is c->view in both cases (create_window
	// sets c->view = the content view; setup_external_window sets it to the
	// app's view). Before #396-W7 the apps did their own Kooima, so the
	// external-view path never needed this; the dogfood (runtime owns view
	// generation) exposed that the Metal sim/Leia DP doesn't implement
	// get_window_metrics, so the external-view session fell through to the
	// DP delegate (which returns false) and the runtime ran display-scoped —
	// stretching the scene to the display aspect (vertical squish on a
	// window whose aspect differs from the display). Mirrors the d3d12 fix
	// (d34bf0a57) and the d3d11/gl/vk_native compositor-side construction.
	NSView *metrics_view = c->view;
	if (metrics_view != nil && c->sys_info != NULL) {
		float disp_w_m = c->sys_info->display_width_m;
		float disp_h_m = c->sys_info->display_height_m;
		uint32_t disp_px_w = c->sys_info->display_pixel_width;
		uint32_t disp_px_h = c->sys_info->display_pixel_height;
		if (disp_px_w == 0 || disp_px_h == 0 || disp_w_m <= 0 || disp_h_m <= 0) {
			return false;
		}

		NSRect backing = [metrics_view convertRectToBacking:metrics_view.bounds];
		uint32_t win_px_w = (uint32_t)backing.size.width;
		uint32_t win_px_h = (uint32_t)backing.size.height;
		if (win_px_w == 0 || win_px_h == 0) {
			return false;
		}

		float pixel_size_x = disp_w_m / (float)disp_px_w;
		float pixel_size_y = disp_h_m / (float)disp_px_h;

		// Window centre offset within the display. Use the real on-screen
		// position when the view's window + screen are available (so
		// window-relative 3D tracks the window); fall back to centred (the
		// runtime-owned window is centred anyway).
		float win_center_px_x = (float)win_px_w / 2.0f;
		float win_center_px_y = (float)win_px_h / 2.0f;
		float disp_center_px_x = (float)disp_px_w / 2.0f;
		float disp_center_px_y = (float)disp_px_h / 2.0f;
		int32_t win_screen_left = 0;
		int32_t win_screen_top = 0;
		float offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
		float offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

		NSWindow *ns_win = metrics_view.window;
		NSScreen *screen = ns_win.screen ?: [NSScreen mainScreen];
		if (ns_win != nil && screen != nil) {
			// View bounds → screen points (AppKit bottom-up) → top-down
			// backing px relative to the screen origin.
			NSRect view_in_win = [metrics_view convertRect:metrics_view.bounds toView:nil];
			NSRect view_in_screen = [ns_win convertRectToScreen:view_in_win];
			NSRect screen_frame = [screen frame];
			CGFloat bs = [screen backingScaleFactor];
			float win_left_px = (float)((view_in_screen.origin.x - screen_frame.origin.x) * bs);
			// Flip Y to top-down: distance from the screen top to the view top.
			float view_top_pts = (screen_frame.origin.y + screen_frame.size.height) -
			                     (view_in_screen.origin.y + view_in_screen.size.height);
			float win_top_px = (float)(view_top_pts * bs);

			win_screen_left = (int32_t)win_left_px;
			win_screen_top = (int32_t)win_top_px;
			float wc_x = win_left_px + win_center_px_x;
			float wc_y = win_top_px + win_center_px_y;
			offset_x_m = (wc_x - disp_center_px_x) * pixel_size_x;
			offset_y_m = -((wc_y - disp_center_px_y) * pixel_size_y);
		}

		out_metrics->display_width_m = disp_w_m;
		out_metrics->display_height_m = disp_h_m;
		out_metrics->display_pixel_width = disp_px_w;
		out_metrics->display_pixel_height = disp_px_h;
		out_metrics->display_screen_left = 0;
		out_metrics->display_screen_top = 0;

		out_metrics->window_pixel_width = win_px_w;
		out_metrics->window_pixel_height = win_px_h;
		out_metrics->window_screen_left = win_screen_left;
		out_metrics->window_screen_top = win_screen_top;

		out_metrics->window_width_m = (float)win_px_w * pixel_size_x;
		out_metrics->window_height_m = (float)win_px_h * pixel_size_y;

		out_metrics->window_center_offset_x_m = offset_x_m;
		out_metrics->window_center_offset_y_m = offset_y_m;

		out_metrics->valid = true;
		return true;
	}

	// Fallback: delegate to display processor (ext/shared path)
	if (c->display_processor != NULL) {
		bool ok = xrt_display_processor_metal_get_window_metrics(c->display_processor, out_metrics);
		return ok;
	}

	return false;
}

bool
comp_metal_compositor_get_window_metrics(struct xrt_compositor *xc,
                                         struct xrt_window_metrics *out_metrics)
{
	// #2624: called every frame from xrLocateViews (locate_resolve_canvas) on
	// the APP's thread, which usually has no autorelease pool: view.window,
	// .screen and friends were autoreleased there and never drained (the
	// window and its layer were pinned for the life of the process).
	@autoreleasepool {
		return get_window_metrics_impl(metal_comp(xc), out_metrics);
	}
}

bool
comp_metal_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->hardware_display_3d = enable_3d;
	U_LOG_W("Metal compositor: hardware_display_3d = %s", enable_3d ? "true" : "false");
	if (c->display_processor == NULL) {
		return false;
	}
	// Delegate to display processor (may be a no-op for sim_display).
	// #2671: 2D while the window is hidden; the visibility callback restores
	// the session's choice (hardware_display_3d) when it can be seen again.
	xrt_display_processor_metal_request_display_mode(c->display_processor, enable_3d && !c->window_hidden);
	return true;
}

/*!
 * #2671: the window's visibility changed (the tracker's thread, transitions
 * only). Takes no lock, like the app-thread request entry point above, so it
 * never waits on a frame. Hidden: the lens wish is 2D; visible: the session's
 * own choice comes back, never a forced 3D.
 */
static void
metal_visibility_changed(void *userdata, bool hidden)
{
	struct comp_metal_compositor *c = (struct comp_metal_compositor *)userdata;
	c->window_hidden = hidden;
	if (c->display_processor != NULL) {
		xrt_display_processor_metal_request_display_mode(c->display_processor,
		                                                 c->hardware_display_3d && !hidden);
	}
}

/*!
 * Snap provider for the runtime-owned placement (ADR-050): the DP of the
 * screen holding the content origin — the primary (session) DP, or a
 * segment's per-screen DP when the origin sits on another 3D screen. Runs on
 * the commit thread (begin_present), the same thread that creates and
 * destroys segment DPs, so no lock is needed.
 */
static bool
metal_placement_snap(void *userdata,
                     double probe_x,
                     double probe_y,
                     int32_t origin_x,
                     int32_t origin_y,
                     int32_t target_x,
                     int32_t target_y,
                     int32_t *out_x,
                     int32_t *out_y)
{
	struct comp_metal_compositor *c = (struct comp_metal_compositor *)userdata;
	struct xrt_display_processor_metal *dp = c->display_processor;
	if (c->segments != NULL && comp_metal_segments_enabled(c->segments)) {
		dp = comp_metal_segments_snap_dp_at(c->segments, c->display_processor, probe_x, probe_y);
	}
	if (dp == NULL) {
		return false;
	}
	return xrt_display_processor_metal_snap_window_rect(dp, origin_x, origin_y, target_x, target_y, out_x, out_y);
}

void
comp_metal_compositor_setup_window_placement(struct xrt_compositor *xc, bool app_owned)
{
	if (xc == NULL) {
		return;
	}
	struct comp_metal_compositor *c = metal_comp(xc);
	if (c->placement != NULL) {
		return;
	}
	const char *why = NULL;
	if (!comp_metal_placement_eligible((__bridge void *)c->view, c->offscreen, c->shared_iosurface != NULL,
	                                   app_owned, &why)) {
		U_LOG_W("macOS window placement: AppKit-owned (%s)", why != NULL ? why : "not eligible");
		return;
	}
	c->placement = comp_metal_placement_create((__bridge void *)c->view, metal_placement_snap, c);
}

bool
comp_metal_compositor_snap_window_rect(struct xrt_compositor *xc,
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
	if (xc == NULL) {
		return false;
	}
	struct comp_metal_compositor *c = metal_comp(xc);
	// Pure query against the session's own DP (the app-owned-placement
	// route, xrWeaveSnapWindowRectDXR). Not the segment DPs: those are
	// created and destroyed on the commit thread and this runs on the app's.
	return xrt_display_processor_metal_snap_window_rect(c->display_processor, origin_x, origin_y, target_x,
	                                                    target_y, out_x, out_y);
}

void
comp_metal_compositor_set_screens(struct xrt_compositor *xc,
                                  const struct xrt_screen_list *list,
                                  const struct xrt_system_compositor_info *info,
                                  uint64_t pinned_display_id)
{
	if (xc == NULL || list == NULL || info == NULL) {
		return;
	}
	struct comp_metal_compositor *c = metal_comp(xc);
	struct xrt_screen_list *copy = U_TYPED_CALLOC(struct xrt_screen_list);
	struct xrt_system_compositor_info *info_copy = U_TYPED_CALLOC(struct xrt_system_compositor_info);
	if (copy == NULL || info_copy == NULL) {
		free(copy);
		free(info_copy);
		return;
	}
	*copy = *list;
	*info_copy = *info;

	// The first list says what the session's own DP was made for: the
	// system-default screen and the plug-in that won it (ADR-047 Amendment 8).
	struct comp_segments_session_dp session = c->seg_session;
	if (!session.valid) {
		for (uint32_t i = 0; i < list->count && i < XRT_SCREEN_LIST_MAX && !session.valid; i++) {
			if ((list->screens[i].flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) == 0) {
				continue;
			}
			for (uint32_t e = 0; e < info->dp_registry.entry_count && e < XRT_DP_REGISTRY_MAX_ENTRIES; e++) {
				const struct xrt_dp_registry_entry *re = &info->dp_registry.entries[e];
				if (re->monitor_id == list->screens[i].id) {
					session.valid = true;
					session.monitor_id = re->monitor_id;
					snprintf(session.plugin_id, sizeof(session.plugin_id), "%s", re->plugin_id);
					snprintf(session.serial, sizeof(session.serial), "%s", re->serial);
					session.desktop = (struct comp_seg_rect){re->screen_left, re->screen_top,
					                                         re->pixel_width, re->pixel_height};
					session.platform_id = re->platform_id;
					U_LOG_I("segments: the session DP serves screen 0x%016llx ('%s', plug-in '%s')",
					        (unsigned long long)re->monitor_id, list->screens[i].device_name, re->plugin_id);
					break;
				}
			}
		}
	}

	// The weave (layer_commit, app thread) rebuilds the manager on its next
	// frame, never here. The commit and this setter both run on the app's
	// thread in practice; the seg_pub lock covers the locate-side readers.
	os_mutex_lock(&c->seg_pub_mutex);
	c->seg_rebuild = true;
	free(c->seg_screens);
	c->seg_screens = copy;
	free(c->seg_sys_info);
	c->seg_sys_info = info_copy;
	c->seg_pinned_display_id = pinned_display_id;
	if (!c->seg_session.valid && session.valid) {
		c->seg_session_owned = true;
	}
	c->seg_session = session;
	// ...and nothing may frame views from the old table meanwhile.
	memset(&c->seg_pub, 0, sizeof(c->seg_pub));
	os_mutex_unlock(&c->seg_pub_mutex);
}

bool
comp_metal_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (xc == NULL) {
		return false;
	}
	struct comp_metal_compositor *c = metal_comp(xc);
	os_mutex_lock(&c->seg_pub_mutex);
	*out = c->seg_pub;
	// The eyes are predicted NOW, per segment: the primary from the session's
	// own DP, every other display from its segment DP (guarded against the
	// weave destroying it: the manager is swapped under this same lock).
	for (uint32_t k = 0; k < out->count && k < XRT_MAX_SEGMENTS; k++) {
		struct xrt_segment_metric *s = &out->seg[k];
		if (s->is_primary) {
			s->have_eyes = c->display_processor != NULL &&
			               xrt_display_processor_metal_get_predicted_eye_positions(c->display_processor,
			                                                                      &s->eyes) &&
			               s->eyes.valid;
		} else {
			s->have_eyes = comp_metal_segments_get_eyes(c->segments, s->screen_id, &s->eyes);
		}
	}
	os_mutex_unlock(&c->seg_pub_mutex);
	// ADR-047 Amendment 10: a valid effective table is an answer too - the
	// window wholly back on the session screen keeps the covered screens'
	// table for the dwell, and the app must be told the table the atlas is
	// laid out from.
	return out->count > 0 || out->table.valid;
}

void
comp_metal_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing)
{
	if (xc == NULL || routing == NULL) {
		return;
	}
	struct comp_metal_compositor *c = metal_comp(xc);
	os_mutex_lock(&c->seg_pub_mutex);
	c->seg_route = *routing;
	os_mutex_unlock(&c->seg_pub_mutex);
}

void
comp_metal_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	if (c->display_processor == NULL) {
		return;
	}
	// Delegate to display processor (a no-op for sim_display, which has no tracking)
	xrt_display_processor_metal_set_eye_tracking_mode(c->display_processor, mode);
}

bool
comp_metal_compositor_window_hidden(struct xrt_compositor *xc)
{
	return xc != NULL && u_window_visibility_hidden(metal_comp(xc)->visibility);
}

const struct u_window_visibility *
comp_metal_compositor_window_visibility(struct xrt_compositor *xc)
{
	return xc != NULL ? metal_comp(xc)->visibility : NULL;
}

void
comp_metal_compositor_set_system_devices(struct xrt_compositor *xc,
                                         struct xrt_system_devices *xsysd)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->xsysd = xsysd;
}

void
comp_metal_compositor_set_sys_info(struct xrt_compositor *xc,
                                    const struct xrt_system_compositor_info *info)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->sys_info = info;
	c->legacy_app_tile_scaling = info->legacy_app_tile_scaling;

	// Legacy apps: fix view dims at the actual recommended size the app was told to render at.
	if (info->legacy_app_tile_scaling &&
	    info->legacy_view_width_pixels > 0 && info->legacy_view_height_pixels > 0) {
		c->view_width = info->legacy_view_width_pixels;
		c->view_height = info->legacy_view_height_pixels;
	}
}

void
comp_metal_compositor_set_source_gl(struct xrt_compositor *xc)
{
	struct comp_metal_compositor *c = metal_comp(xc);
	c->source_is_gl = true;
}

void *
comp_metal_get_system_default_device(void)
{
	return (__bridge void *)MTLCreateSystemDefaultDevice();
}

void
comp_metal_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views)
{
	if (xc == NULL) {
		return;
	}
	metal_comp(xc)->mode_fill_views = max_views;
}
