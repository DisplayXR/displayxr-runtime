// Copyright 2021, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  System compositor capable of supporting multiple clients: internal structs.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_multi
 *
 * @note These structs back the PRODUCTION system compositor on macOS, Linux and
 * Android: `compositor/null/null_compositor.c` is its sole entry point, and
 * `targets/common/target_instance.c` selects it whenever `XRT_D3D11_SERVICE_ONLY`
 * is unset. Windows ships `compositor/d3d11_service/` instead, so comp_multi is
 * a non-shipping fallback there. Design: `docs/architecture/comp-multi-one-pipeline.md`
 * (#967); platform shape: `docs/architecture/service-architecture.md` §7.
 */

#pragma once

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_weave_dmabuf.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_processor.h"
#include "xrt/xrt_device.h" // ADR-047 Amendment 10: struct xrt_rendering_mode (the head's slots)

#include "os/os_time.h"
#include "os/os_threading.h"
#include "util/u_time.h"

#include "util/u_hud.h"
#include "util/u_pacing.h"
#include "util/comp_bg2d.h"
#include "util/comp_target_service.h"
#include "util/u_weave_present_origin.h"
#include "multi/comp_multi_interface.h"

// Vulkan types needed for Y-flip SBS image and display processor support
// (comp_multi always links aux_vk, so Vulkan is always available)
#include "xrt/xrt_vulkan_includes.h"
#include "vk/vk_hud_blend.h"
#include "vk/vk_local2d_composite.h"
#include "multi/comp_multi_content_blend.h"
#if defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
#include "multi/comp_multi_weave_lift.h"
#include "multi/comp_multi_weave_capture.h"
#include "multi/comp_multi_weave_cursor.h"    // XR_DXR_cursor_depth v10: the weave-rect cursor
#include "multi/comp_multi_weave_cursor_vk.h" // ... and its Vulkan pass
#ifdef XRT_OS_LINUX_DESKTOP
#include "util/comp_weave_pf_publish.h" // XR_DXR_weave v21-v23 on the present-owner route
#include "xrt/xrt_display_metrics.h"
#endif
#elif defined(XRT_OS_ANDROID)
#include "multi/comp_multi_weave_capture.h"
#include "util/comp_weave_present_feedback.h"
#include "util/comp_weave_pf_trace.h"
#include "util/comp_weave_next_display.h"
#include "util/comp_weave_stage_stats.h"
#include "xrt/xrt_display_metrics.h"
#endif

#include "render/render_interface.h"

// Forward declarations for per-session rendering
struct comp_target;
struct xrt_eye_positions;
struct xrt_weave_atlas_layout;
struct xrt_display_processor_metal;
struct comp_multi_weave_macos_backend;
struct android_custom_surface;
struct xrt_window_metrics;
struct xrt_system_devices;
struct xrt_screen_list;
struct comp_vk_native_segments;

#ifdef XRT_OS_WINDOWS
struct comp_d3d11_window;
#endif

#ifdef __cplusplus
extern "C" {
#endif


/*!
 * Number of max active clients.
 *
 * Hard cap on @ref multi_system_compositor::clients. Exhaustion is NOT silent:
 * @ref multi_compositor_create fails with `XRT_ERROR_CLIENT_LIMIT_REACHED`
 * rather than handing back a compositor that never renders (#1004).
 *
 * @todo Move to `xrt_limits.h`, or make dynamic to remove the limit.
 * @ingroup comp_multi
 */
#define MULTI_MAX_CLIENTS 64

/*!
 * Number of max active layers per @ref multi_compositor.
 *
 * @todo Move to `xrt_limits.h` and share.
 * @ingroup comp_multi
 */
#define MULTI_MAX_LAYERS XRT_MAX_LAYERS


/*
 *
 * Native compositor.
 *
 */

/*!
 * Data for a single composition layer.
 *
 * Similar in function to @ref comp_layer
 *
 * @ingroup comp_multi
 */
struct multi_layer_entry
{
	/*!
	 * Device to get pose from.
	 */
	struct xrt_device *xdev;

	/*!
	 * Pointers to swapchains.
	 *
	 * How many are actually used depends on the value of @p data.type
	 */
	struct xrt_swapchain *xscs[2 * XRT_MAX_VIEWS];

	/*!
	 * All basic (trivially-serializable) data associated with a layer,
	 * aside from which swapchain(s) are used.
	 */
	struct xrt_layer_data data;
};

/*!
 * Render state for a single client, including all layers.
 *
 * @ingroup comp_multi
 */
struct multi_layer_slot
{
	struct xrt_layer_frame_data data;
	uint32_t layer_count;
	struct multi_layer_entry layers[MULTI_MAX_LAYERS];
	bool active;
	//! When the client's layer_commit for this frame arrived (os_monotonic).
	int64_t commit_ns;
	//! Times this frame was rendered to a per-session target (0 = not yet).
	uint32_t render_count;
};

/*!
 * A single compositor for feeding the layers from one session/app into
 * the multi-client-capable system compositor.
 *
 * An instance (usually an IPC server instance) might have several of
 * these at once, feeding layers to a single multi-client-capable system
 * compositor.
 *
 * @ingroup comp_multi
 * @implements xrt_compositor_native
 */
/*!
 * #1039: per-session window-visibility state, as pushed to that session's
 * display processor via @ref xrt_display_processor_on_pause / _on_resume.
 *
 * The DP contract (see `xrt_display_processor.h`) is a per-window *preference*,
 * not a display command: HIDDEN releases this session's lens vote, VISIBLE
 * re-asserts it, and the vendor arbiter ORs the votes across every window on
 * the panel. Tracking it per session (rather than reacting to a single
 * system-wide surface edge) makes the transitions idempotent and lets a DP that
 * came up *after* the surface was already lost converge to the right state.
 */
enum multi_dp_visibility
{
	MULTI_DP_VIS_UNKNOWN = 0, //!< Nothing pushed yet (zero-init).
	MULTI_DP_VIS_VISIBLE,     //!< on_resume pushed; lens preference asserted.
	MULTI_DP_VIS_HIDDEN,      //!< on_pause pushed; lens preference released.
};

#ifdef XRT_OS_LINUX_DESKTOP
//! Import-cache depth of the desktop-Linux weave engine (#1699 R2).
#define COMP_MULTI_WEAVE_LINUX_SLOTS 4

/*!
 * One cached import of a caller buffer (input or overlay) in the desktop-Linux
 * weave engine (comp_multi_weave_linux.c). Keyed by the caller's buffer id
 * when it sends one (stage B), else by the fd's underlying file.
 */
struct comp_multi_weave_linux_slot
{
	bool used;
	uint64_t buffer_id; //!< Caller-chosen identity (0 = none, key on dev/ino).
	uint64_t dev;       //!< fstat st_dev of the received fd.
	uint64_t ino;       //!< fstat st_ino of the received fd.
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	uint32_t w, h;
	VkFormat format;
	//! Stage B: the descriptor's DRM fourcc + modifier (0 / 0 for an OPAQUE_FD
	//! import). A change on the same key means the producer reallocated.
	uint32_t drm_fourcc;
	uint64_t drm_modifier;
	//! Queue family the producer releases the image to / acquires it from:
	//! VK_QUEUE_FAMILY_EXTERNAL for a same-driver OPAQUE_FD (stage A),
	//! VK_QUEUE_FAMILY_FOREIGN_EXT for a dma-buf (stage B).
	uint32_t ext_queue_family;
	bool first_use;     //!< Diagnostic: the first frame of a fresh import.
	uint64_t last_used; //!< LRU tick.
};
#endif

/*!
 * Rect slots of the per-eye un-squeeze staging in the Vulkan weave engines'
 * batch path (Android / desktop Linux / macOS): one per submitted rect, so it
 * equals IPC_WEAVE_SUBMIT_RECTS_MAX (the IPC server rejects more).
 */
#define COMP_MULTI_WEAVE_EYE_STAGE_SLOTS 32

/*!
 * One eye's staging image for the batch weave's 2x horizontal un-squeeze.
 *
 * vkCmdBlitImage with VK_FILTER_LINEAR clamps at the edge of the WHOLE source
 * image, not at srcOffsets, so stretching a half-rect straight out of the
 * window-sized input reads 25 % of the texel just outside it: the caller's
 * never-cleared ring on the outer edge, the other eye at the midline. The half-
 * rect is instead copied 1:1 into an image of EXACTLY its size and that whole
 * image is blitted, so the edge clamp is the rect's own outermost texel centres
 * (the Vulkan twin of the D3D11 blit shader's clamp). Cached per rect slot and
 * eye; reallocated only when that slot's size or format changes.
 */
struct comp_multi_weave_eye_stage
{
	VkImage image; //!< TRANSFER_DST (1:1 copy in) + TRANSFER_SRC (stretch out); no view.
	VkDeviceMemory memory;
	uint32_t w, h;
	VkFormat format; //!< The input's format, so the copy is a same-format box copy.
};

#ifdef XRT_OS_ANDROID
//! Most frames the Android weave engine records ahead of the GPU (see comp_multi_weave_android_frame).
#define COMP_MULTI_WEAVE_ANDROID_MAX_FRAMES 3

/*!
 * One in-flight frame of the Android weave engine (XR_DXR_weave on the service
 * path). Everything here is reused by the NEXT submit that lands on this slot,
 * so it is waited (@ref fence) before that submit records anything. Resources
 * shared by every slot (input / overlay / output / scratch images) are
 * serialised on the GPU by the v20 contract itself: the caller's acquire fence
 * for frame N+1 covers its read of frame N's woven output, which it can only
 * start once frame N's release fence has signalled.
 */
struct comp_multi_weave_android_frame
{
	VkCommandBuffer cmd;
	//! Post-weave half of the split submission (self-submitting DP
	//! ordering fix): lets the pre-weave batch be flushed BEFORE process_atlas.
	VkCommandBuffer cmd_post;
	VkFence fence;
	bool fence_pending; //!< submitted with @ref fence and not yet waited on the CPU

	//! @name XR_DXR_weave v20 sync_file chain (created on first use per slot)
	//! @{
	VkSemaphore sync_acquire_sem; //!< temporary SYNC_FD import target
	VkSemaphore sync_pre_sem;     //!< runtime pre-weave batch -> self-submitting DP
	VkSemaphore sync_dp_sem;      //!< self-submitting DP -> runtime post-weave batch
	VkSemaphore sync_release_sem; //!< exportable SYNC_FD, signalled by the final batch

	//! @}
};
#endif

struct multi_compositor
{
	struct xrt_compositor_native base;

	// Client info.
	struct xrt_session_info xsi;

	//! Where events for this compositor should go.
	struct xrt_session_event_sink *xses;

	//! Owning system compositor.
	struct multi_system_compositor *msc;

	//! System devices for qwerty input forwarding to self-owned window
	struct xrt_system_devices *xsysd;

	//! True when display is in 3D mode (weaver active). False = 2D passthrough.
	bool hardware_display_3d;


	/*!
	 * Active CONTENT rendering mode — the atlas recipe (ADR-028, #553).
	 * In-process this is synced from the head device each frame; out-of-process
	 * it arrives via compositor_request_rendering_mode over IPC (the server's
	 * head-device copy is otherwise stale). Orthogonal to hardware_display_3d.
	 * @{
	 */
	bool active_mode_valid;
	uint32_t active_mode_index;
	uint32_t mode_tile_columns;
	uint32_t mode_tile_rows;
	/*! @} */

	//! Used to implement wait frame, only used for in process.
	struct os_precise_sleeper frame_sleeper;

	//! Used when waiting for the scheduled frame to complete.
	struct os_precise_sleeper scheduled_sleeper;

	struct
	{
		bool visible;
		bool focused;

		int64_t z_order;

		bool session_active;
	} state;

	struct
	{
		//! Fence to wait for.
		struct xrt_compositor_fence *xcf;

		//! Timeline semaphore to wait for.
		struct xrt_compositor_semaphore *xcsem;

		//! Timeline semaphore value to wait for.
		uint64_t value;

		//! Frame id of frame being waited on.
		int64_t frame_id;

		//! The wait thread itself
		struct os_thread_helper oth;

		//! Have we gotten to the loop?
		bool alive;

		//! Is the thread waiting, if so the client should block.
		bool waiting;

		/*!
		 * Is the client thread blocked?
		 *
		 * Set to true by the client thread,
		 * cleared by the wait thread to release the client thread.
		 */
		bool blocked;
	} wait_thread;

	//! Lock for all of the slots.
	struct os_mutex slot_lock;

	/*!
	 * The next which the next frames to be picked up will be displayed.
	 */
	int64_t slot_next_frame_display;

	/*!
	 * Currently being transferred or waited on.
	 * Not protected by the slot lock as it is only touched by the client thread.
	 */
	struct multi_layer_slot progress;

	//! Scheduled frames for a future timepoint.
	struct multi_layer_slot scheduled;

	/*!
	 * Fully ready to be used.
	 * Not protected by the slot lock as it is only touched by the main render loop thread.
	 */
	struct multi_layer_slot delivered;

	/*!
	 * When the shared surface first had content from this client while a
	 * workspace controller was active but had not placed it yet (0 = not yet).
	 * Render-loop only. Bounds how long an unplaced client is held back.
	 */
	int64_t ws_unplaced_since_ns;

	struct u_pacing_app *upa;

	float current_refresh_rate_hz;

	/*!
	 * Per-session rendering resources for XR_DXR_win32_window_binding.
	 * When external_window_handle is set, this session renders to its own window.
	 */
	struct
	{
		//! External window handle (HWND on Windows), NULL for shared rendering
		void *external_window_handle;

		//! Readback callback for offscreen compositing (composited RGBA pixels)
		void (*readback_callback)(const uint8_t *, uint32_t, uint32_t, void *);
		void *readback_userdata;

		//! Shared GPU texture handle for zero-copy offscreen compositing
		//! (HANDLE on Win32, IOSurfaceRef on macOS). NULL if not used.
		void *shared_texture_handle;

		//! Android out-of-process: the app's surface arrives via the IPC
		//! injection path (passAppSurface → android_globals), not as an
		//! external_window_handle over IPC. When true, per-session rendering
		//! engages and the Android comp_target pulls the surface from
		//! android_globals. (#510)
		bool use_android_surface;

		//! macOS out-of-process (shell Tier 1, #48): macOS can't pass an
		//! NSView across process boundaries, so the service creates + owns
		//! the NSWindow. When true, per-session rendering engages and the
		//! macOS comp_target builds its own runtime-owned window.
		bool use_macos_surface;

		//! Per-session render target (VkSwapchain from external HWND)
		struct comp_target *target;

		//! Generic display output processor for this session.
		//! Wraps vendor-specific display processing (created via factory).
		struct xrt_display_processor *display_processor;

		//! #1039: the window-visibility state last pushed to
		//! @ref display_processor, as a @ref multi_dp_visibility. Zero
		//! (UNKNOWN) until the first push, so a DP created while the
		//! window is already hidden still gets its on_pause. Makes the
		//! on_pause/on_resume pair edge-triggered and idempotent per
		//! SESSION rather than per system-wide surface edge.
		int dp_visibility;

		//! #568 / #1073 — does this session want a see-through (transparent)
		//! background? Latched at DP creation from the formal
		//! XR_DXR_android_surface_binding flag (xsi), overlay mode, or the
		//! `debug.dxr.transparent` dev override; read per frame by the
		//! compose-under backdrop producer.
		bool dp_transparent;

		//! @name Generic per-session Vulkan rendering resources
		//! Used by any display processor path.
		//! @{

		//! Command pool for per-session rendering
		VkCommandPool cmd_pool;

		//! Pre-allocated command buffers (one per swapchain image)
		VkCommandBuffer *cmd_buffers;

		//! Per-frame completion fences (one per swapchain image)
		VkFence *fences;

		//! Size of cmd_buffers and fences arrays
		uint32_t buffer_count;

		//! Index of buffer with pending fence (-1 = none)
		int32_t fenced_buffer;

		//! #1007 per-client stall deadline: set when this client's GPU work
		//! did not land within @ref MULTI_FENCE_DEADLINE_NS. While set, the
		//! main loop only POLLS the pending fence (zero timeout) and skips
		//! this client's frame (stale-frame reuse, #922), so a hung device or
		//! DP never blocks the other clients. Cleared when the fence lands.
		bool gpu_stalled;

		//! #1007: when @ref gpu_stalled was set (monotonic ns), for the log.
		int64_t gpu_stalled_since_ns;

		//! #1006: earliest time the lazy per-session init may be retried
		//! after a failure (monotonic ns, 0 = now).
		int64_t init_retry_after_ns;

		//! #1006: consecutive lazy-init failures (drives the 1-2-4-8 s back-off).
		uint32_t init_fail_count;

		//! True if swapchain needs recreation (set on VK_SUBOPTIMAL_KHR)
		bool swapchain_needs_recreate;

		//! Render pass for display processor output (single color attachment, no depth)
		VkRenderPass render_pass;

		//! Framebuffers for display processor output (one per swapchain image)
		VkFramebuffer *framebuffers;

		//! @}

		//! @name Window-space layer compositing resources (vendor-neutral Vulkan)
		//! Used to composite overlay/HUD layers onto projection layers before
		//! display processing. Pure Vulkan — no vendor SDK dependencies.
		//! @{

		//! Per-eye composite images (one per eye, not side-by-side)
		VkImage composite_images[2];
		VkDeviceMemory composite_memories[2];
		VkImageView composite_eye_views[2];      //!< Per-eye image views for display processor input
		VkFramebuffer composite_framebuffers[2]; //!< Per-eye framebuffers for overlay rendering
		VkRenderPass composite_render_pass;      //!< LOAD_OP_LOAD for overlay compositing
		VkPipeline composite_pipeline;           //!< Alpha-blended quad pipeline
		VkPipelineLayout composite_pipe_layout;
		VkDescriptorSetLayout composite_desc_layout;
		VkDescriptorPool composite_desc_pool;
		VkDescriptorSet composite_desc_sets[XRT_MAX_LAYERS]; //!< One per possible window-space layer
		VkSampler composite_sampler;
		VkBuffer composite_ubo_buffer;           //!< Persistent UBO for window-space layer data
		VkDeviceMemory composite_ubo_memory;     //!< Memory backing composite_ubo_buffer
		void *composite_ubo_mapped;              //!< Persistently mapped UBO pointer
		uint32_t composite_width;                //!< Single eye width
		uint32_t composite_height;               //!< Eye height
		bool composite_initialized;              //!< True if composite resources are ready

		//! Pre-blit local copies of shared projection images (Intel CCS workaround).
		//! vkCmdBlitImage works for cross-device shared images on Intel; shader
		//! sampling does not. These compositor-owned copies are sampled instead.
		VkImage preblit_images[2];
		VkDeviceMemory preblit_memories[2];
		VkImageView preblit_views[2];

		//! Per-session shaders (loaded on demand, avoids invalid comp_compositor cast)
		struct render_shaders shaders;
		bool shaders_loaded;
		VkPipelineCache pipeline_cache;

		//! @}

		//! @name Display processor crop images (imageRect sub-region extraction)
		//! When the app renders to a sub-region of the swapchain (imageRect.extent
		//! < swapchain size), we must crop-blit into these intermediates before
		//! passing to the display processor, which samples UVs 0..1 on its input.
		//! @{
		VkImage dp_crop_images[2];          //!< Per-eye cropped images
		VkDeviceMemory dp_crop_memories[2];
		VkImageView dp_crop_views[2];       //!< Per-eye image views for display processor
		int dp_crop_width;
		int dp_crop_height;
		VkFormat dp_crop_format;
		bool dp_crop_initialized;
		//! @}

		//! @name Atlas flip image for GL textures (Y-flip + tiled view packing)
		//! Used by any display processor, not Leia-specific.
		//! Layout is tile_columns * per_eye_width x tile_rows * per_eye_height.
		//! @{
		VkImage flip_sbs_image;          //!< Atlas image (tile_cols*eye_w x tile_rows*eye_h)
		VkDeviceMemory flip_sbs_memory;
		VkImageView flip_sbs_view;       //!< Full-image view covering all tiles
		int flip_width;                  //!< Per-eye width
		int flip_height;
		VkFormat flip_format;
		bool flip_initialized;
		//! @}

		//! Runtime-supplied 2D backdrop (#1073, compose-under). The *producer*
		//! for base-DP slot 16 `set_background_2d`: an image handed to the vendor
		//! DP before every process_atlas so it can composite the app's mixed-alpha
		//! band over an opaque backdrop BEFORE the weave — which is the only place
		//! a per-subpixel weave and a one-alpha-per-pixel buffer can be
		//! reconciled. Off unless `debug.dxr.bg2d` / `DXR_BG2D` selects a source.
		//! See util/comp_bg2d.h.
		struct comp_bg2d_state bg2d;

#ifdef XRT_OS_WINDOWS
		//! Self-created window when no external HWND provided (Windows only)
		struct comp_d3d11_window *own_window;
#endif

		//! True if we created the window ourselves (must destroy on end_session)
		bool owns_window;

		//! @name HUD overlay (runtime-owned windows only)
		//! @{
		struct u_hud *hud;
		VkImage hud_image;
		VkDeviceMemory hud_memory;
		VkBuffer hud_staging_buffer;
		VkDeviceMemory hud_staging_memory;
		void *hud_staging_mapped;
		struct vk_hud_blend hud_blend; //!< Alpha-blended HUD overlay pipeline
		bool hud_gpu_initialized;
		uint64_t hud_last_frame_time_ns;
		float hud_smoothed_frame_time_ms;
		//! @}

		//! @name Workspace chrome overlay (#48)
		//! Alpha-blend pipeline + a controller-submitted chrome swapchain
		//! (title pill etc.) composited post-weave over this client's content,
		//! like the HUD. Looked up from comp_multi_workspace by this mc's
		//! compositor pointer; sibling of @ref hud_blend.
		//! @{
		struct vk_hud_blend chrome_blend;
		bool chrome_blend_initialized;
		//! @}

		//! Saved device output mode before 2D switch (-1 = none saved)
		int saved_output_mode;

		//! True if window-close exit request has been pushed (avoids duplicates)
		bool window_close_exit_sent;

		//! @name Tier-2 deferred window placement (macOS, #59)
		//! xrSetWorkspaceClientWindowPoseDXR stores the target pixel rect + a
		//! request timestamp here; the per-session render thread applies it
		//! (reposition + drawable resize + swapchain recreate) only once the size
		//! has settled (~150 ms with no newer pose). A layout glide fires set_pose
		//! every frame, and recreating the MoltenVK swapchain on each one churns
		//! the surface and destabilizes every session a few seconds later — so the
		//! glide is coalesced into a single recreate at its end.
		//! @{
		bool resize_pending;
		uint64_t resize_request_ns;
		int32_t resize_x, resize_y, resize_w, resize_h;
		//! @}

		//! @name Window screen rect (ADR-036 D6, #1033)
		//! This session's window on the panel, in physical screen pixels, as the
		//! client reported it (Android: a per-frame `getLocationOnScreen` sample
		//! forwarded over `IMonado.updateWindowRect`). Fed to the DP via
		//! `set_window_screen_rect` before every weave so the interlace phase is
		//! referenced to where the window actually is — a pure Android window MOVE
		//! raises no resize, so nothing else in the pipeline sees it. Also the
		//! input the per-window Kooima rebase will consume (#1034).
		//! `window_rect_generation` is 0 until the first rect arrives; the DP is
		//! left display-scoped (today's behaviour) until then.
		//! @{
		int32_t window_screen_x, window_screen_y;
		uint32_t window_screen_w, window_screen_h;
		int32_t window_screen_display_id;
		//! Panel extent in the SAME (current) rotation the rect is expressed in,
		//! as the client sampled it from `Display.getRealSize` (#1034). Needed by
		//! the per-window Kooima rebase to place the window centre against the
		//! panel centre; the runtime's own display info is the NATURAL-orientation
		//! panel and a sub-panel window fits inside both orderings, so the held
		//! orientation cannot be inferred from the rect alone. 0 = not reported.
		uint32_t window_screen_disp_w, window_screen_disp_h;
		uint64_t window_rect_generation;
		//! @}

		//! True if per-session resources are initialized
		bool initialized;
	} session_render;

#ifdef XRT_OS_MACOS
	/*!
	 * XR_DXR_weave present-owner state (#759) — the macOS analogue of the
	 * per-client weave block in d3d11_client_render_resources
	 * (comp_d3d11_service.cpp, #625). The caller owns its NSWindow and
	 * presents itself; we import its IOSurface, blit every submitted rect
	 * into a window-sized 2x1 SBS scratch atlas, run ONE DP process_atlas
	 * into an IOSurface-backed output, and wait completion before the IPC
	 * reply (synchronous contract — no cross-process fence on macOS).
	 * Implemented in comp_multi_weave_macos.c (front end) over one of two
	 * backends — comp_multi_weave_macos_vk.c (MoltenVK, the fields below) or
	 * comp_multi_weave_macos_metal.m (native Metal, opaque `metal` state).
	 */
	struct
	{
		bool mutex_initialized;
		struct os_mutex mutex; //!< Serializes submits + teardown for this client.

		bool engine_initialized;
		VkCommandPool cmd_pool;
		VkCommandBuffer cmd;
		VkFence fence;
		/*!
		 * The last final submit's fence has not been waited yet. Stage B
		 * leaves it pending (the caller waits the release sync_file instead)
		 * and the NEXT submit waits it — bounded — before it resets a command
		 * buffer or evicts a cache slot; a timed-out stage-A wait leaves it
		 * pending too. Never reset a fence while this is set.
		 */
		bool fence_pending;
		VkRenderPass render_pass; //!< Output fb's pass (DP-compatible, BGRA8).
		struct xrt_display_processor *dp; //!< vk backend's DP (Vulkan vtable only).

		//! @name Backend seam (comp_multi_weave_macos_backend.h)
		//! @{
		//! The backend owning the GPU objects, picked once at the first submit
		//! (DXR_WEAVE_MAC_BACKEND=auto|metal|vk). NULL until then.
		const struct comp_multi_weave_macos_backend *backend;
		bool backend_ready;  //!< ensure_engine succeeded at least once.
		//! Metal backend state (opaque; comp_multi_weave_macos_metal.m).
		void *metal;
		//! The Metal backend's DP. NEVER stored in `dp`: comp_multi_compositor.c
		//! calls the Vulkan vtable on `dp`.
		struct xrt_display_processor_metal *dp_metal;
		//! @}

		//! Hardware 2D as last confirmed by the backend's DP
		//! (comp_multi_weave_macos_request_display_mode).
		bool hw_2d_confirmed;

		uint64_t window_id;   //!< Present-owner window id from bind (future phase use).
		bool window_bound;    //!< A bind has happened (first-bind WARN; repeats are silent).
		uint32_t overlay_imports_logged; //!< Overlay imports logged at WARN (capped at 16).
		uint64_t fence_value; //!< Monotonic; completion is synchronous on macOS.

		//! @name Explicit window geometry (spec v7 XrWeaveWindowGeometryDXR)
		//! The placement authority's report (ADR-033). On macOS the origin is
		//! global CoreGraphics space in BACKING pixels (y down). The Metal
		//! backend feeds the DP its panel-relative present origin from it every
		//! submit; a weave-only session has no `session_render`, so this is
		//! also the ONLY window rect multi_compositor_get_window_metrics() can
		//! report (#1116).
		//! @{
		bool have_geometry;
		int32_t win_x, win_y;
		uint32_t win_w, win_h;
		int32_t win_display_id;
		bool metrics_logged; //!< One-shot log of the first metrics report.
		//! Geometry changed since the present origin was last resolved.
		bool geometry_dirty;
		//! Cached panel-relative present origin (resolved when geometry_dirty).
		bool have_present_origin;
		int32_t present_origin_x, present_origin_y;
		//! The panel the cached origin was resolved against + its backing-px
		//! origin and scale, re-checked every N submits so a display
		//! reconfiguration (arrangement / scale change) re-resolves it.
		uint32_t present_panel;
		int32_t present_panel_x, present_panel_y;
		uint32_t present_panel_w, present_panel_h; //!< Its backing-px size.
		double present_panel_scale;
		bool present_panel_fallback; //!< Resolved via the main-display fallback.
		uint32_t present_check_counter;
		bool present_ambiguity_logged; //!< One-shot "send displayId" hint.
		//! @}

		//! @name Cached input import (rebuilt when the IOSurfaceID changes)
		//! @{
		void *in_iosurface; //!< Retained IOSurfaceRef (adopted from the IPC receive).
		uint32_t in_iosurface_id;
		VkImage in_image;
		VkDeviceMemory in_memory;
		VkImageView in_view; //!< Full-image view (v6 zero-copy DP sample source).
		uint32_t in_w, in_h;
		bool in_first_use; //!< First barrier transitions from UNDEFINED.
		//! @}

		//! @name v6 N-view crop staging (#774)
		//! When the worst-case-sized input atlas is LARGER than the active
		//! mode's packed tiles, ONE box copy lands the top-left packed region
		//! (tiles are contiguous, so it is a single rectangle) into this image,
		//! which the DP then samples. Zero-copy (packed == input) skips it.
		//! @{
		VkImage crop_image;
		VkDeviceMemory crop_memory;
		VkImageView crop_view;
		uint32_t crop_w, crop_h;
		bool crop_first_use;
		//! @}

		//! @name Window-sized 2x1 SBS scratch atlas (2*out_w x out_h)
		//! @{
		VkImage sbs_image;
		VkDeviceMemory sbs_memory;
		VkImageView sbs_view;
		uint32_t sbs_w, sbs_h;
		bool sbs_first_use;
		//! @}

		//! @name Per-eye un-squeeze staging (batch path; see comp_multi_weave_eye_stage)
		//! @{
		struct comp_multi_weave_eye_stage eye_stage[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS][2];
		//! @}

		//! @name IOSurface-backed weaved output (exported to the caller)
		//! @{
		VkImage out_image;
		VkDeviceMemory out_memory;
		VkImageView out_view;
		VkFramebuffer out_fb;
		void *out_iosurface; //!< Retained exported IOSurfaceRef.
		uint32_t out_w, out_h;
		//! @}

		//! @name v4 DP-composited 2D overlay atlas (browser#18)
		//! A caller-supplied window-sized PREMULTIPLIED-alpha BGRA atlas composited
		//! OVER the woven output with a premul "over" blend (out = overlay +
		//! (1-overlay.a)*out) AFTER process_atlas. Imported like the SBS input
		//! (VK_EXT_metal_objects) and cached by IOSurfaceID. The premul-over pass
		//! reuses aux_vk's vk_local2d_composite flatten_premul pipeline.
		//! @{
		void *overlay_iosurface; //!< Retained IOSurfaceRef (adopted from the IPC receive).
		uint32_t overlay_iosurface_id;
		VkImage overlay_image;
		VkDeviceMemory overlay_memory;
		VkImageView overlay_view; //!< Sampled by the premul-over blend.
		uint32_t overlay_w, overlay_h;
		bool overlay_first_use; //!< First barrier transitions from UNDEFINED.
		struct vk_local2d_composite overlay_blend; //!< premul-over flatten pipeline.
		bool overlay_blend_initialized;
		//! @}

		//! XR_DXR_lift §6: lifted weave rects (vk backend; comp_multi_weave_lift.h).
		struct comp_multi_weave_lift lift;

		//! #2470: file-trigger capture (input / atlas / woven PNGs) —
		//! comp_multi_weave_capture.h. The front end reads the input and the
		//! woven IOSurfaces; the backend fills the atlas stage inside its
		//! record_and_wait and leaves no Vulkan object behind. Under @ref mutex.
		struct comp_multi_weave_capture capture;

		/*!
		 * @name XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the weave-rect cursor
		 * The front end stages the request and plans the draw
		 * (comp_multi_weave_cursor.h); the backend draws it into the atlas its
		 * DP consumes - the vk backend through @ref cursor_vk, the Metal
		 * backend through its own pass. Zeroed, and untouched, for a client
		 * that never chains a request. Under @ref mutex.
		 * @{
		 */
		struct comp_multi_weave_cursor cursor;
		struct comp_multi_weave_cursor_vk cursor_vk;
		//! @}

		/*!
		 * @name Per-screen display processors (#2218 item 6, ADR-047 D2)
		 * A bound window not wholly on the system-default screen is woven per
		 * screen: each screen's part by the DP of THAT screen (a windowless
		 * per-screen DP from its own registry claimant, per-screen preference
		 * included), the default screen's part by the backend's own DP. The
		 * manager is the in-process compositor's of the backend's API —
		 * comp_vk_native_segments (vk) or comp_metal_segments (metal) — built
		 * from the system's screen-list snapshot. A one-screen system never
		 * enables it: byte for byte the single-DP weave. Under @ref mutex.
		 * @{
		 */
		void *segs;                                   //!< the backend's manager (opaque here)
		uint64_t segs_generation;                     //!< msc weave_screens generation it was built from
		struct xrt_screen_list *segs_list;            //!< that list (heap; CGDisplayBounds points)
		struct xrt_system_compositor_info *segs_info; //!< and its registry (heap)
		struct xrt_screen_list *segs_proj;            //!< vk: last CG projection handed to the manager (heap)
		bool segs_split;                              //!< the last submit was woven per screen
		uint64_t segs_logged_key;                     //!< what the last WARN described (change-only)
		//! @}

		/*!
		 * @name The view size follows the window's screen (ADR-047 Amendment 10)
		 * The desktop-Linux block's twin: the head's two slots (set by the IPC
		 * server before each submit) and the effective table the last submit
		 * published for the IPC main loop. @ref pub_mutex is a leaf.
		 * @{
		 */
		struct xrt_rendering_mode head_modes[2];
		uint32_t head_mode_count;
		bool pub_mutex_initialized;
		struct os_mutex pub_mutex;
		bool pub_weaves;
		struct xrt_effective_mode_table pub_eff;
		//! @}
	} weave;
#endif

#ifdef XRT_OS_ANDROID
	/*!
	 * XR_DXR_weave present-owner state (#1036) — the Android sibling of the
	 * macOS block above, same engine shape with AHardwareBuffer in place of
	 * IOSurface. The caller owns its SurfaceView and presents itself; we
	 * import its AHB, blit every submitted rect into a window-sized 2x1 SBS
	 * scratch atlas (or sample its v6 N-view atlas directly), run ONE DP
	 * process_atlas into an AHB-backed output, and wait completion before the
	 * IPC reply (synchronous contract — no cross-process fence).
	 * Implemented in comp_multi_weave_android.c.
	 */
	struct
	{
		bool mutex_initialized;
		struct os_mutex mutex; //!< Serializes submits + teardown for this client.

		bool engine_initialized;
		//! Eye-tracking mode (XrEyeTrackingModeDXR) the client asked for, +1 (0 = never asked).
		//! A weave-only client has no session_render DP, so the request is held here
		//! and applied to @ref dp when it exists (and again at engine bring-up).
		uint32_t eye_tracking_mode_plus1;
		/*!
		 * Hardware 2D/3D as last CONFIRMED by @ref dp and reported to this
		 * client's session (comp_multi_weave_android_request_display_mode).
		 * Stored inverted so the zero-initialised struct means 3D, the state
		 * every session starts in. The standing WISH is mc->hardware_display_3d.
		 */
		bool hw_2d_confirmed;
		//! The client sent a hardware request before @ref dp existed: apply the
		//! standing wish at engine bring-up. A client that never asks keeps the
		//! DP's own default (3D), exactly as before.
		bool display_mode_requested;
		bool engine_failed; //!< One-shot: don't retry a hopeless bring-up every frame.
		VkCommandPool cmd_pool;
		/*!
		 * Per-frame recording state, used round-robin (@ref frame_next). A
		 * v20 submit returns before its weave completes, so the next submit
		 * records into the NEXT slot and only waits the fence of the submit
		 * @ref frame_count back — not the one just made. One slot (or any
		 * caller that completes synchronously) is the pre-ring behaviour.
		 */
		struct comp_multi_weave_android_frame frames[COMP_MULTI_WEAVE_ANDROID_MAX_FRAMES];
		uint32_t frame_count;     //!< Slots in use (1..MAX_FRAMES), set at engine bring-up.
		uint32_t frame_next;      //!< Slot the next submit records into.
		VkRenderPass render_pass; //!< Output fb's pass (DP-compatible, RGBA8).
		struct xrt_display_processor *dp;

		uint64_t window_id;   //!< Present-owner window id from bind (opaque on Android).
		bool window_bound;    //!< A bind has happened (first-bind WARN; repeats are silent).
		int rect_fed_logged;  //!< Last DP phase-slot verdict logged at WARN (0 none, 1 fed, 2 refused).
		uint32_t out_allocs_logged; //!< Outputs allocated (the first is a WARN, re-allocations INFO).
		uint64_t fence_value; //!< Monotonic; completion is synchronous.

		//! @name Explicit window geometry (spec v7 XrWeaveWindowGeometryDXR)
		//! Android has no HWND to read a client rect off, so the caller
		//! publishes it. Forwarded to the DP's per-window phase slot
		//! (`set_window_screen_rect`, #1033) before every weave.
		//! @{
		bool have_geometry;
		int32_t win_x, win_y;
		uint32_t win_w, win_h;
		int32_t win_display_id;
		bool geometry_dirty; //!< Log the change once, not per frame.
		bool metrics_logged; //!< One-shot log of the first metrics report (#1116).
		//! The panel's extent as the platform reports it now (0 = not known),
		//! for the orientation it is held in: the rect alone cannot tell (#3190).
		//! Client's IPC thread only, see comp_multi_weave_android_window_metrics.
		uint32_t panel_live_w, panel_live_h;
		uint64_t panel_live_ns; //!< When it was last asked for (0 = never).
		bool panel_live_stale;  //!< The rect changed since.
		//! @}

		//! Full panel extent in the CURRENT rotation (overlay extent + inset),
		//! recorded by weave_satellite_build_swapchain. 0 until the satellite
		//! swapchain first comes up. Feeds the OEM container-scale tell.
		uint32_t sat_panel_w, sat_panel_h;

		//! @name Cached input import (rebuilt when the AHardwareBuffer changes)
		//! @{
		void *in_ahb; //!< Acquired AHardwareBuffer * (adopted from the IPC receive).
		//! AHardwareBuffer_getId of @c in_ahb (0 = unknown) — the cache key (#1865).
		uint64_t in_ahb_id;
		uint32_t in_imports; //!< Input imports so far (throttles the import WARN).
		VkImage in_image;
		VkDeviceMemory in_memory;
		VkImageView in_view; //!< Full-image view (v6 zero-copy DP sample source).
		uint32_t in_w, in_h;
		bool in_first_use; //!< First barrier transitions from UNDEFINED.
		//! @}

		//! @name v6 N-view crop staging (#774) — see the macOS block.
		//! @{
		VkImage crop_image;
		VkDeviceMemory crop_memory;
		VkImageView crop_view;
		uint32_t crop_w, crop_h;
		bool crop_first_use;
		//! @}

		//! @name Window-sized 2x1 SBS scratch atlas (2*out_w x out_h)
		//! @{
		VkImage sbs_image;
		VkDeviceMemory sbs_memory;
		VkImageView sbs_view;
		uint32_t sbs_w, sbs_h;
		bool sbs_first_use;
		//! @}

		//! @name Per-eye un-squeeze staging (batch path; see comp_multi_weave_eye_stage)
		//! @{
		struct comp_multi_weave_eye_stage eye_stage[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS][2];
		//! @}

		//! @name AHardwareBuffer-backed weaved output (exported to the caller)
		//! @{
		VkImage out_image;
		VkDeviceMemory out_memory;
		VkImageView out_view;
		VkFramebuffer out_fb;
		void *out_ahb; //!< AHardwareBuffer * the runtime allocated + bound.
		uint32_t out_w, out_h;
		/*!
		 * #1387 defect 3: the layout `out_image` is ACTUALLY left in when a
		 * weave command buffer retires — the single authority every later
		 * consumer's `oldLayout` must come from.
		 *
		 * The weave records COLOR_ATTACHMENT_OPTIMAL for the render pass and
		 * then GENERAL for the caller's cross-process read, so it retires in
		 * GENERAL; the satellite present that runs after the fence used to
		 * hard-code COLOR_ATTACHMENT_OPTIMAL as its `oldLayout`, which is
		 * undefined per the Vulkan spec (a mismatched oldLayout that is not
		 * UNDEFINED means the contents become undefined) and worked only by
		 * accident of the driver. Zero-init = VK_IMAGE_LAYOUT_UNDEFINED, which
		 * is the correct state for a freshly imported image.
		 */
		VkImageLayout out_layout;
		//! @}

		//! @name v4 DP-composited 2D overlay atlas (browser#18)
		//! @{
		void *overlay_ahb;
		//! AHardwareBuffer_getId of @c overlay_ahb (0 = unknown) — the cache key (#1865).
		uint64_t overlay_ahb_id;
		uint32_t overlay_imports; //!< Overlay imports so far (throttles the import WARN).
		VkImage overlay_image;
		VkDeviceMemory overlay_memory;
		VkImageView overlay_view;
		uint32_t overlay_w, overlay_h;
		bool overlay_first_use;
		struct vk_local2d_composite overlay_blend;
		bool overlay_blend_initialized;
		/*!
		 * XR_DXR_weave v18: THIS submit chained an overlay. The import above is
		 * a cache (an AHardwareBuffer is re-sent every frame and matched by
		 * buffer id, #1865), so @c overlay_image outlives the submit that brought it; the
		 * overlay is composited only when the current submit carries one.
		 */
		bool overlay_this_submit;
		//! Submits refused because their chained overlay could not be imported.
		uint32_t overlay_refusals;
		//! @}

		/*!
		 * @name Rect-scoped batch weave (debug.dxr.weave_rect_scoped, default 1)
		 * The SBS scratch is cleared only where the previous frame wrote and this
		 * one does not (instead of all 2 x window every frame), and each eye is
		 * un-squeezed by ONE clamped-sampling draw straight out of the input (no
		 * per-rect staging copy, no staging image to reallocate — and so no
		 * vkQueueWaitIdle — when a rect changes size under scroll).
		 * @c sbs_dirty holds every scratch rect (both eyes) written since the last
		 * clear; @c sbs_dirty_full forces one whole-image clear (fresh scratch,
		 * the kill switch flipped, or more rects than the list holds).
		 * @{
		 */
		bool rect_scoped_checked; //!< Prop read once per client.
		bool rect_scoped;
		struct vk_local2d_composite unsqueeze; //!< Clamped-copy pipeline.
		bool unsqueeze_initialized;
		bool unsqueeze_failed; //!< Init failed once: stay on the copy+blit path.
		VkFramebuffer sbs_fb;  //!< sbs_view in unsqueeze.flatten_rp.
		VkRect2D sbs_dirty[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
		uint32_t sbs_dirty_count;
		bool sbs_dirty_full;
		//! @}

		/*!
		 * @name 2D under the lens (ADR-027 Amendment, XR_DXR_weave v14/v15)
		 * Android twin of the desktop-Linux fields: per-submit overlay hints set by
		 * comp_multi_weave_android_set_overlay_hints right before each submit
		 * (never sticky), forwarded to the DP with the overlay when its
		 * set_overlay_2d slot takes it. @c overlay_in_dp is the last verdict so the
		 * WARN fires on a change only.
		 * @{
		 */
		bool overlay_unchanged;
		float overlay_filter_strength;
		uint8_t overlay_in_dp; //!< 0 = no overlay seen yet, 1 = runtime blend, 2 = DP composites
		//! `debug.dxr.overlay_filter_strength` dev override, read once per client
		//! (a browser restart re-reads it). NaN = unset: pass the app's value.
		bool filter_strength_override_checked;
		float filter_strength_override;
		//! @}

		//! #2501: file-trigger capture (input / atlas / woven / overlay PNGs) —
		//! comp_multi_weave_capture.h. Guarded by the weave mutex. The tag is the
		//! client's package name, resolved from its uid by the IPC handler.
		struct comp_multi_weave_capture capture;
		bool capture_tag_resolved; //!< capture.tag holds the lookup for capture_tag_uid
		long capture_tag_uid;

		/*!
		 * @name Present feedback (XR_DXR_weave v21) — #206 on this route
		 * The caller presents the woven output, so only it learns when a frame
		 * reached the screen. It reports that back per fence value
		 * (comp_multi_weave_android_present_feedback); @c pf pairs each report
		 * with the weave start recorded for that submit and yields the
		 * weave->scanout horizon published to the DP before every process_atlas
		 * (0 = unknown while there is no fresh report). Nothing is published
		 * until the first report arrives, so a caller that never reports gets
		 * the pre-v21 frame. `debug.dxr.weave_present_feedback=0` ignores the
		 * reports. Guarded by the weave mutex.
		 * @{
		 */
		struct comp_weave_pf pf;
		struct comp_weave_pf_trace pf_trace; //!< `debug.dxr.weave_pf_trace=1` (default off)
		bool pf_seen;            //!< a report arrived on this session: publish from now on
		bool pf_logged_first;    //!< the one-time WARN for the first accepted report
		uint64_t pf_last_log_ns; //!< throttle of the periodic summary
		uint64_t pf_last_bad_ns; //!< last out-of-bounds horizon logged (not published)
		bool pf_bad;             //!< the residual is out of bounds now (WARN on the good->bad edge only)
		bool pf_grid_logged;     //!< the one-time WARN for the first grid-snapped horizon
		struct comp_weave_ndt pf_ndt; //!< v23: the caller's frame intervals
		//! v23: the display time published for the weave weave_pf_publish last
		//! ran (monotonic ns), valid 0 = nothing published
		struct xrt_weave_display_time pf_display;
		uint64_t pf_display_fence; //!< the fence value @ref pf_display belongs to, 0 = none
		bool sync_import_warned; //!< the acquire sync_file import failure WARN was logged
		//! @}

		/*!
		 * @name Stage timing (`debug.xrt.DXR_ANDROID_WEAVE_STAGE_TRACE`)
		 * Per-weave time of each stage of the submit (comp_weave_stage_stats.h)
		 * plus this client's IPC calls per weave, summarised as one WARN every
		 * 5 s ("weave stages (5 s)"). Default off. Guarded by the weave mutex.
		 * @{
		 */
		struct comp_weave_stage_stats stages;
		uint64_t stage_last_return_ns; //!< when the previous weave returned (0 = none yet)
		//! @}

		/*!
		 * @name sync_file weave (XR_DXR_weave v20)
		 * A caller that chains XrWeaveSubmitSyncDXR / XrWeaveOutputSyncDXR has
		 * its acquire sync_file waited on the GPU and gets a release sync_file
		 * back instead of the CPU vkWaitForFences. The request is set by
		 * comp_multi_weave_android_set_sync right before a submit and collected
		 * by comp_multi_weave_android_take_sync_result right after it; nothing is
		 * sticky. A self-submitting DP joins the chain through the VK DP slot
		 * set_weave_sync (pre_sem -> DP -> dp_sem); a recording DP needs nothing.
		 * `debug.dxr.weave_sync_fd=0` disables the GPU chain (acquire CPU-polled,
		 * release -1).
		 * @{
		 */
		bool sync_requested;    //!< set_sync was called for the next submit
		bool sync_have_acquire; //!< sync_acquire_fd is engine-owned and unconsumed
		int sync_acquire_fd;
		bool sync_want_release;
		bool sync_have_release; //!< sync_release_fd was produced by the last submit
		int sync_release_fd;
		bool sync_sems_tried;
		bool sync_sems_ok;
		bool sync_dirty;        //!< a semaphore may hold a stale signal/payload: recreate before reuse
		uint8_t sync_last_mode; //!< last logged decision (WARN on change only)
		//! @}

		//! @name Arch-C weave satellite (#1277 P0) — service-presented weave
		//! `debug.dxr.weave_satellite=1`: the woven output is blitted onto a
		//! SERVICE-owned full-panel overlay surface (the #558 machinery) and
		//! presented by the service; export_output then reports none, so the
		//! caller's over-plane draws nothing and its 2D shows under the
		//! overlay. The overlay is never container-scaled — the point: an OEM
		//! freeform mini-window scales an in-app weave after submission
		//! (browser#173/#186); here the weave lands after that transform.
		//! Every failure latches sat_failed and falls back bit-for-bit.
		//! @{
		//! Monotonic time of the last successful weave submit (#1278). Read
		//! by the visibility pass on the multi main loop without the weave
		//! mutex — an aligned 64-bit read on arm64 is atomic, and the 2 s
		//! idle threshold dwarfs any tearing/jitter concern.
		int64_t last_submit_ns;
		//! #1278: the idle release already fired for the current idle period.
		//! Cleared by the next successful submit (whose weave re-asserts the
		//! lens on its own, so no explicit resume is required for the vote).
		bool idle_released;

		bool sat_checked; //!< Prop read once per client.
		bool sat_enabled;
		bool sat_failed; //!< One-shot: bring-up failed, use the return path.
		//! #1387 defect 2: THIS client has painted the panel-global overlay and
		//! has not cleared it since. It is what the weave-idle stale-frame guard
		//! must key on — not `dp != NULL`, which is present-owner-only state and
		//! is NULL for an APP-class (demo) client that the satellite presents for
		//! (#1377). Set by a successful satellite present, cleared by the clear
		//! and by any swapchain release.
		bool sat_presented;
		struct android_custom_surface *sat_csurface;
		VkSurfaceKHR sat_surface;
		VkSwapchainKHR sat_swapchain;
		VkImage sat_images[8];
		bool sat_image_first[8];
		uint32_t sat_image_count;
		uint32_t sat_w, sat_h;
		VkSemaphore sat_acquire_sem;
		VkSemaphore sat_done_sem;
		VkFence sat_fence;
		VkCommandBuffer sat_cmd;
		//! The overlay surface's own on-screen origin. The MonadoView is laid
		//! out BELOW the status bar (CUTOUT_SHORT_EDGES), so its swapchain is
		//! panel-minus-insets (measured 2560x1540 on the 2560x1600 NP02J) and
		//! its local (0,0) is NOT the panel origin. Blitting window-rect
		//! coordinates without subtracting this displaced the weave by the
		//! inset — a subpixel-grid mismatch that showed as a low-frequency
		//! view-alternation beat (field report). Inferred as panel - extent,
		//! top/left-inset assumption documented at the computation.
		int32_t sat_off_x, sat_off_y;
		//! @}
	} weave;
#endif

#ifdef XRT_OS_LINUX_DESKTOP
	/*!
	 * XR_DXR_weave present-owner state (#1699 R2) — the desktop-Linux sibling
	 * of the Android block above (minus the Arch-C satellite), with fds in
	 * place of AHardwareBuffers. The caller owns its window and presents
	 * itself; we import its buffer fd (stage A: OPAQUE_FD from the same
	 * driver + device; stage B: a dma-buf with a DRM modifier), blit every
	 * submitted rect into a window-sized 2x1 SBS scratch atlas (or sample its
	 * v6 N-view atlas directly), run ONE DP process_atlas into an exportable
	 * output, and either wait completion before the IPC reply (stage A) or
	 * hand back a release sync_file and wait the frame at the start of the
	 * next submit (stage B). Implemented in comp_multi_weave_linux.c.
	 */
	struct multi_weave_linux
	{
		bool mutex_initialized;
		struct os_mutex mutex; //!< Serializes submits + teardown for this client.

		bool engine_initialized;
		bool engine_failed; //!< One-shot: don't retry a hopeless bring-up every frame.
		VkCommandPool cmd_pool;
		VkCommandBuffer cmd;
		//! Post-weave half of the split submission for a self-submitting DP
		//! (the Android ordering fix, DXR_LINUX_WEAVE_SPLIT).
		VkCommandBuffer cmd_post;
		VkFence fence;
		/*!
		 * The last final submit's fence has not been waited yet. Stage B
		 * leaves it pending (the caller waits the release sync_file instead)
		 * and the NEXT submit waits it — bounded — before it resets a command
		 * buffer or evicts a cache slot; a timed-out stage-A wait leaves it
		 * pending too. Never reset a fence while this is set.
		 */
		bool fence_pending;
		VkRenderPass render_pass; //!< Output fb's pass (DP-compatible, BGRA8).
		struct xrt_display_processor *dp;

		uint64_t window_id;   //!< Present-owner window id from bind (an XID; recorded only).
		uint32_t out_allocs_logged; //!< Outputs allocated (the first is a WARN, re-allocations INFO).
		bool window_bound;    //!< A bind has happened (first-bind WARN; repeats are silent).
		uint64_t fence_value; //!< Monotonic; completion is synchronous in stage A.

		//! @name Explicit window geometry (spec v7 XrWeaveWindowGeometryDXR)
		//! Device pixels, desktop-absolute. Fed to the DP as a panel-relative
		//! present origin (`set_present_origin`) before every weave; also the
		//! window-metrics source for a weave-only session (#1116).
		//! @{
		bool have_geometry;
		int32_t win_x, win_y;
		uint32_t win_w, win_h;
		int32_t win_display_id;
		bool geometry_dirty; //!< Log the change once, not per frame.
		bool metrics_logged; //!< One-shot log of the first metrics report (#1116).
		//! The panel frame (the system info's desktop description of the
		//! panel) the present origin was last logged against. A live
		//! display-scale / arrangement change re-resolves that info under the
		//! running engine (#2251); a differing frame re-logs the origin.
		struct u_weave_panel_frame panel_frame;
		bool have_panel_frame;
		//! v12 (browser-pvt#180): the caller's logical origin + scale, latched
		//! verbatim with the device geometry above by the same bind (a bind
		//! without one clears it).
		struct xrt_weave_logical_origin win_logical;
		//! v12: the origin the LAST successful weave was phase-locked to —
		//! snapshotted where the weave feeds the DP (weave_feed_dp_geometry),
		//! committed only when the weave succeeds. Serial source below.
		struct xrt_weave_woven_origin woven_origin;
		uint64_t woven_serial; //!< Bumped per successful weave; first output = 1.
		//! Off-panel state of the last submit (#1654 on the service path): the
		//! band count, | 0x100 when the window is entirely off the panel. The
		//! WARN fires on a change only.
		uint32_t last_offpanel_band_count;
		//! @}

		/*!
		 * Hardware 2D/3D as last CONFIRMED by mc->weave.dp and reported to
		 * this client's session (comp_multi_weave_linux_request_display_mode).
		 * Stored inverted so the zero-initialised struct means 3D, the state
		 * every session starts in. The standing WISH is mc->hardware_display_3d.
		 */
		bool hw_2d_confirmed;

		/*!
		 * Spec v13 (XrWeaveSubmitMonoIn2DDXR): the caller asked, on the submit
		 * being processed, for one flat view instead of the weave while
		 * hw_2d_confirmed. Set by comp_multi_weave_linux_set_mono_in_2d right
		 * before each submit (per submit, never sticky); @c mono_active is the
		 * state the last submit actually rendered, so the WARN fires on an edge
		 * only.
		 */
		bool mono_in_2d;
		bool mono_active;

		/*!
		 * @name 2D under the lens (ADR-027 Amendment, XR_DXR_weave v14/v15)
		 * Per-submit overlay hints, set by comp_multi_weave_linux_set_overlay_hints
		 * right before each submit (never sticky), forwarded to the DP with the
		 * overlay when its set_overlay_2d slot takes it. @c overlay_in_dp is the
		 * last verdict (DP composites vs runtime post-weave blend) so the WARN
		 * fires on a change only.
		 * @{
		 */
		bool overlay_unchanged;
		float overlay_filter_strength;
		uint8_t overlay_in_dp; //!< 0 = no overlay seen yet, 1 = runtime blend, 2 = DP composites
		//! @}

		//! @name Flat regions (spec v8, browser#88, on desktop Linux)
		//! The sticky screen-space latch (xrWeaveSetScreenFlatRegionsDXR),
		//! absolute screen device px; a SET, count 0 clears. Unioned with
		//! each submit's own flat rects and painted flat in the output.
		//! @{
		struct xrt_rect screen_flat_rects[8]; //!< IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX
		uint32_t screen_flat_rect_count;
		//! Flat rects painted by the last submit (0 = none); the WARN fires on
		//! a change of this count only.
		uint32_t last_flat_count;
		//! @}

		//! @name Input + overlay import caches (keyed by buffer id / fd inode)
		//! A received fd is a new number on every submit, so the key is the
		//! underlying file (`fstat` st_dev/st_ino) or, in stage B, the
		//! caller's `buffer_id`. N slots so a producer rotating a small pool
		//! does not re-import every frame.
		//! @{
		struct comp_multi_weave_linux_slot in_slots[COMP_MULTI_WEAVE_LINUX_SLOTS];
		struct comp_multi_weave_linux_slot ov_slots[COMP_MULTI_WEAVE_LINUX_SLOTS];

		/*!
		 * @name Per-screen display processors (#2218 item 6, ADR-047 D2)
		 * A bound window that is not wholly on the system-default screen is
		 * woven per screen: each screen's part by the DP of THAT screen
		 * (a windowless per-screen DP from its own registry claimant, per-
		 * screen preference included), the default screen's part by
		 * @ref dp. The manager (comp_vk_native_segments, shared with the
		 * in-process Vulkan compositor) is built from the system's screen
		 * list snapshot and rebuilt when it changes (hotplug, re-claim). A
		 * one-screen system never enables it: byte for byte the single-DP
		 * weave. Touched only under @ref mutex.
		 * @{
		 */
		struct comp_vk_native_segments *segs;
		uint64_t segs_generation;                     //!< msc weave_screens generation it was built from
		struct xrt_screen_list *segs_list;            //!< that list (heap)
		struct xrt_system_compositor_info *segs_info; //!< and its registry (heap)
		struct xrt_screen_list *segs_proj;            //!< last projection handed to the manager (heap)
		int segs_frame;                               //!< last enum comp_weave_frame (-1 = none yet)
		bool segs_split;                              //!< the last submit was woven per screen
		uint64_t segs_logged_key;                     //!< what the last WARN described (change-only)
		//! @}

		/*!
		 * @name The view size follows the window's screen (ADR-047 Amendment 10)
		 * The head device's two slots (set by the IPC server before each
		 * submit: the per-client mc has no xsysd out-of-process), and what
		 * the last submit published for the session's OTHER readers — the
		 * IPC main loop (the effective table into every client's shared
		 * memory) and a locating session's frame (the per-screen table with
		 * each screen's eyes). @ref pub_mutex is a leaf (taken with
		 * global_state.lock held, never the other way round).
		 * @{
		 */
		struct xrt_rendering_mode head_modes[2];
		uint32_t head_mode_count;
		bool pub_mutex_initialized;
		struct os_mutex pub_mutex;
		bool pub_weaves;                         //!< a placed window this engine weaves
		uint64_t pub_window_id;                  //!< the bound window's id (0 on Wayland)
		struct xrt_effective_mode_table pub_eff; //!< the table its window's apps are told
		struct xrt_segment_metrics pub_segs;     //!< the last per-screen table (count 0 = one DP)
		/*!
		 * ADR-067 (window objects only): what a locate of ANOTHER session
		 * needs of this window (comp_multi_weave_window_get_eyes). Was the
		 * last submit woven, and the viewer its display processor gave with
		 * that weave: the answer when this window's lock is busy (its client
		 * is inside a submit).
		 */
		bool pub_woven;
		struct xrt_eye_positions pub_eyes;
		//! @}
		uint64_t slot_clock;    //!< LRU tick, bumped per lookup.
		bool size_probe_warned; //!< One-shot: lseek could not size an opaque fd.
		uint32_t imports_logged; //!< Import WARNs emitted (capped; a re-importing producer would spam).
		//! @}

		//! @name v6 N-view crop staging (#774) — see the macOS block.
		//! @{
		VkImage crop_image;
		VkDeviceMemory crop_memory;
		VkImageView crop_view;
		uint32_t crop_w, crop_h;
		bool crop_first_use;
		//! @}

		//! @name Window-sized 2x1 SBS scratch atlas (2*out_w x out_h)
		//! @{
		VkImage sbs_image;
		VkDeviceMemory sbs_memory;
		VkImageView sbs_view;
		uint32_t sbs_w, sbs_h;
		bool sbs_first_use;
		//! @}

		//! @name Per-eye un-squeeze staging (batch path; see comp_multi_weave_eye_stage)
		//! @{
		struct comp_multi_weave_eye_stage eye_stage[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS][2];
		//! @}

		//! @name Exportable weaved output (handed to the caller)
		//! @{
		VkImage out_image;
		VkDeviceMemory out_memory;
		VkDeviceSize out_size; //!< Allocation size (what an OPAQUE_FD importer needs).
		VkImageView out_view;
		VkFramebuffer out_fb;
		/*!
		 * The ONE exported fd of the current output allocation (-1 = none).
		 * Exported once per (re)allocation — every vkGetMemoryFdKHR mints a
		 * new fd, and the IPC send dups without closing, so exporting per
		 * call would leak one fd per weave_get_output. Closed on release.
		 */
		int out_fd;
		/*!
		 * Stage B: the output is a DRM-modifier dma-buf (vk_create_exportable_dmabuf_image,
		 * released to VK_QUEUE_FAMILY_FOREIGN_EXT) rather than a stage-A OPAQUE_FD
		 * allocation (released to VK_QUEUE_FAMILY_EXTERNAL). One allocation serves
		 * one kind: the engine allocates the kind the client last asked for
		 * (out_kind_req) and reallocates on the next submit when a client asks for
		 * the other one.
		 */
		bool out_is_dmabuf;
		//! 0 = nobody asked yet (first submit's path decides), 1 = OPAQUE_FD, 2 = dma-buf.
		uint8_t out_kind_req;
		//! Cached descriptor of the dma-buf output (its fd field is unused: out_fd is the one fd).
		struct xrt_weave_dmabuf_output_desc out_dmabuf;
		uint32_t out_w, out_h;
		VkImageLayout out_layout; //!< Layout the last weave retired the output in (#1387 d3).
		//! @}

		//! @name v4 DP-composited 2D overlay atlas (browser#18)
		//! @{
		struct vk_local2d_composite overlay_blend;
		bool overlay_blend_initialized;
		//! @}

		//! @name Stage B (#1699 R2) — dma-buf + sync_file
		//! Built on R5's aux_vk helpers (vk_dmabuf.h); nothing new ever goes
		//! into struct vk_bundle (plug-in ABI, xrt_plugin.h). Both semaphores
		//! exist only when vk_dmabuf_sync_fd_supported(); otherwise the acquire
		//! fence is CPU-polled and completion stays synchronous.
		//! @{
		VkSemaphore acquire_sem; //!< Plain binary; a SYNC_FD is imported into it (temporary) per frame.
		//! Exportable SYNC_FD, signalled by the final submit. The per-frame
		//! release sync_file exported from it is NOT engine state: the IPC
		//! handler owns, sends and closes it after the reply (#1712).
		VkSemaphore release_sem;
		bool dmabuf_unsupported_warned; //!< One-shot: the device cannot import dma-bufs.
		bool modifier_refused_warned;   //!< One-shot: a non-LINEAR import failed (cross-device?).
		bool acquire_fallback_warned;   //!< One-shot: acquire fence CPU-polled / timed out.
		bool release_fallback_warned;   //!< One-shot: release export failed, back to synchronous.
		bool out_kind_warned;           //!< One-shot: output kind switched on a client request.
		                                //! @}
		//! Submits refused because their chained overlay could not be
		//! imported (weave_overlay_refused; throttles its log line).
		uint32_t overlay_refusals;

		/*!
		 * @name Stale overlay (resize race)
		 * A chained overlay whose real / declared size is not the window
		 * size of the submit it rides (the producer has not reallocated it
		 * after a resize yet) is IGNORED for that frame — not refused, not
		 * blended — see weave_overlay_gate. @c overlay_stale is the current
		 * state so the WARN fires once per transition; @c overlay_force_changed
		 * makes the next overlay offered to the DP carry layer_unchanged =
		 * false, since the DP's cached layer predates the ignored frames.
		 * @{
		 */
		bool overlay_stale;
		bool overlay_force_changed;
		uint32_t overlay_stale_frames; //!< Frames ignored in the current stale run.
		                               //! @}

		//! XR_DXR_lift §6: lifted weave rects (comp_multi_weave_lift.h).
		struct comp_multi_weave_lift lift;

		/*!
		 * @name Deferred lift completion (DXR_LINUX_WEAVE_LIFT_ASYNC, default on)
		 * After a SYNCHRONOUS weave (stage A, or stage B without SYNC_FD — every
		 * NVIDIA submit) comp_multi_weave_lift_complete runs on lift_oth after
		 * the IPC reply instead of before it: it hands the snapshot to its
		 * conversion stream with a submit + host wait of its own, which kept the
		 * present-owner waiting past its frame. Every submit, and teardown, joins
		 * it first (weave_lift_join), so _begin never sees a frame still in
		 * flight. lift_job and the stats are guarded by lift_oth's mutex.
		 * @{
		 */
		struct os_thread_helper lift_oth;
		bool lift_oth_initialized;
		bool lift_oth_failed; //!< the thread did not start: complete inline (latched)
		bool lift_job;        //!< a completion is queued or running on lift_oth
		int64_t lift_async_ns_sum, lift_async_ns_max, lift_join_ns_sum;
		uint32_t lift_async_n;
		//! @}

		//! #2207: file-trigger capture (input / atlas / woven PNGs) —
		//! comp_multi_weave_capture.h. Guarded by the weave mutex.
		struct comp_multi_weave_capture capture;

		/*!
		 * @name XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the weave-rect cursor
		 * comp_multi_weave_cursor.h plans it, @ref cursor_vk draws it into the
		 * SBS scratch / v6 crop before the weave. The caller's texture carrier
		 * arrives as an fd (a dma-buf with its descriptor, or a same-driver
		 * OPAQUE_FD): parked in cursor_tex_* by the IPC call, imported into
		 * @ref cursor_slot by the next submit that carries a request, copied
		 * into the pass's own sprite image by the draw that first needs it.
		 * Zeroed, and untouched, for a client that never chains a request.
		 * Guarded by the weave mutex.
		 * @{
		 */
		struct comp_multi_weave_cursor cursor;
		struct comp_multi_weave_cursor_vk cursor_vk;
		bool cursor_tex_pending;   //!< a carrier fd is parked
		int cursor_tex_fd;         //!< owned while pending
		bool cursor_tex_is_dmabuf; //!< else OPAQUE_FD
		struct xrt_weave_dmabuf_desc cursor_tex_desc;
		uint32_t cursor_tex_w, cursor_tex_h;
		struct comp_multi_weave_linux_slot cursor_slot; //!< the imported carrier
		                                                //! @}
		/*!
		 * @name XR_DXR_weave v27 window object (ADR-067)
		 * This state is one WINDOW's: the session's implicit window
		 * (multi_compositor::weave: every field below stays zero, and no
		 * code path of an implicit window acts on them) or one XrWeaveWindowDXR (a slot of
		 * multi_compositor::weave_windows). Guarded by @ref mutex.
		 * @{
		 */
		bool win_object;    //!< false = the implicit window
		uint32_t win_id;    //!< the wire id (never reused in the client's life)
		uint64_t win_order; //!< creation order across the service (the mask carrier rule)
		uint32_t win_state; //!< enum xrt_weave_window_state_kind of the last submit
		//! Bumped when the window moved, was resized or changed screen.
		uint64_t win_geometry_generation;
		//! How the last lookup found the window in the desktop shell's window
		//! list (0 = not asked yet); the WARN fires on a change only.
		uint8_t win_visibility_source;
		/*!
		 * The screen mask as THIS window's display processor was last given
		 * it (comp_multi_weave_linux.c, "The screen mask"). Only the carrier
		 * of a screen publishes; the image and staging buffer exist only for
		 * a window that has been one.
		 */
		VkImage mask_image;
		VkDeviceMemory mask_memory;
		VkImageView mask_view;
		VkBuffer mask_staging;
		VkDeviceMemory mask_staging_memory;
		void *mask_map;
		uint32_t mask_w, mask_h;
		VkCommandPool mask_pool; //!< its own: the mask may be written from a peer's thread
		VkCommandBuffer mask_cmd;
		VkFence mask_fence;
		bool mask_first_use;
		bool mask_published;         //!< this DP holds a published mask (an all-zero one too)
		uint64_t mask_published_seq; //!< its content generation (0 after a clear)
		bool mask_published_empty;   //!< the last publish was all zero: no 3D area on the screen
		bool mask_logged;            //!< first publish and every empty/non-empty edge are a WARN
		//! The per-instance vote of a display processor that has no mask slot:
		//! 0 = none sent, 1 = 2D, 2 = 3D.
		uint8_t mask_vote;
		//! @}
		/*!
		 * @name A window object's engine bring-up off the submit path
		 * (comp_multi_weave_linux.c, "Bring-up on a thread of its own").
		 * @{
		 */
		//! The first submit that could be woven has asked for the bring-up
		//! (a window that is never submitted gets no display processor).
		bool bringup_tried;
		//! A bring-up thread was started for this window (joined at teardown).
		bool bringup_started;
		//! It has not handed its result over yet: a submit is answered
		//! FLAT_NOT_READY. Under @ref mutex.
		bool bringup_busy;
		pthread_t bringup_thread;
		struct multi_compositor *bringup_mc;
		//! @}
		//! The desktop shell listed this window once (so "not listed any more"
		//! means it is gone, not that it was never found).
		bool win_was_listed;
		//! One-shot logs per state change (the last state a WARN was written for).
		uint8_t win_state_logged;
		/*!
		 * Whose display processor answered this window's last locate
		 * (comp_multi_weave_window_get_eyes): enum comp_weave_eye_from, and
		 * the creation order of the other session's window when it was one
		 * (0 = none). For staying with it, and for one log line per change.
		 * The client's own IPC thread only.
		 */
		uint8_t eye_from;
		uint64_t eye_by_order;

		/*!
		 * @name XR_DXR_weave v21-v23: present feedback on the desktop-Linux route
		 * The caller presents the woven output itself and reports when each
		 * fence value reached the screen (comp_multi_weave_linux_present_feedback);
		 * comp_weave_pf turns that into the weave->scanout horizon published to
		 * the DP before each process_atlas, and into the display times handed
		 * back with the submit (comp_multi_weave_linux_get_display_time).
		 * Zeroed, and untouched, for a caller that never reports. Guarded by
		 * the weave mutex. Per window, like the fence values the reports
		 * name: a window object has its own (ADR-067), and a report or a
		 * display time is for the client's current window.
		 * @{
		 */
		struct comp_weave_pf pf;
		bool pf_seen;                          //!< a report arrived on this session: publish from now on
		bool pf_logged_first;                  //!< the one-time WARN for the first accepted report
		bool pf_bad;                           //!< nothing in bounds now (WARN on the good->bad edge only)
		bool pf_grid_logged;                   //!< the one-time WARN for the first grid-snapped horizon
		bool pf_joins;                         //!< this submit joins the previous one's presented frame
		uint64_t pf_last_log_ns;               //!< throttle of the periodic summary
		uint64_t pf_start_ns;                  //!< this weave's start (monotonic ns), 0 = not reached
		uint64_t pf_stated_ns;                 //!< the scan-out published for it, 0 = none
		struct comp_weave_pf_statement pf_all; //!< what every predictor said for it
		struct comp_weave_ndt pf_ndt;          //!< v23: the caller's frame intervals
		//! v23: the display time published for the last weave, valid 0 = none
		struct xrt_weave_display_time pf_display;
		uint64_t pf_display_fence; //!< the fence value @ref pf_display belongs to, 0 = none
		                           //! @}
	} weave;

	/*!
	 * XR_DXR_weave v27 (ADR-067): the window every comp_multi_weave_* entry
	 * point of this client acts on. NULL = the implicit window (@ref weave),
	 * which is all a session without window objects ever has; else a slot of
	 * @ref weave_windows, set by comp_multi_weave_window_select. Written on the
	 * client's IPC thread only; read through @ref multi_weave_linux_cur.
	 */
	struct multi_weave_linux *weave_cur;
	//! The client's window objects (heap; NULL until its first create).
	struct multi_weave_linux_windows *weave_windows;
#endif
};

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * One XrWeaveWindowDXR of a desktop-Linux client: a whole weave engine state
 * of its own (display processor, output, fences, import caches, geometry,
 * capture, cursor, lift), exactly what the session's implicit window has.
 */
struct multi_weave_linux_window
{
	bool live;
	struct multi_weave_linux st;
};

//! A desktop-Linux client's window objects. The block lives until the client's
//! compositor is destroyed, so a slot's address stays valid for a reader on
//! another thread (a peer session, the status row).
struct multi_weave_linux_windows
{
	uint32_t next_id; //!< last id handed out (ids start at 1, never reused)
	//! The processes the client's OS windows may belong to: the client, the
	//! process that opened its connection, its parent (a multi-process
	//! present-owner maps its windows from another process than it weaves in).
	int32_t pids[3];
	uint32_t pid_count;
	bool mode_request_logged; //!< one-shot: a hardware mode request was ignored
	bool mixing_logged;       //!< one-shot: an implicit-window call was refused
	//! The hardware 2D/3D state this SESSION was last told (one event per
	//! session, never per window): 0 = nothing told yet (3D is the default
	//! every session starts from), 1 = 2D, 2 = 3D.
	uint8_t hw_event_state;
	//! The display processor's last answer to "is the panel 3D now"
	//! (weave_mask_report): when it was read, for which mask state, whether
	//! it could say, and what it said.
	int64_t hw_read_ns;
	bool hw_read_mask_3d;
	bool hw_read_valid;
	bool hw_read_3d;
	//! A read that differs from what the session was told, waiting for the
	//! next read to agree (u_weave_hw_confirm): 0 = none, 1 = 2D, 2 = 3D,
	//! and when it was first read.
	uint8_t hw_pending;
	int64_t hw_pending_ns;
	//! Until when the panel is still read without a submit after the mask's
	//! "any" changed (u_weave_hw_followup_due; 0 = not following).
	int64_t hw_follow_until_ns;
	//! The follow-up read (#3194): a one-shot thread that takes the confirming
	//! read when the client rests after one submit, and exits once nothing is
	//! due. hw_lock guards every hw_* field and hw_thread_running / _stop; it
	//! is taken last (after g_wmask.lock and a window's mutex) and nothing but
	//! the session's event queue is taken under it. hw_thread_started (= to be
	//! joined) is only touched on the client's thread.
	bool hw_sync_initialized;
	struct os_mutex hw_lock;
	struct os_cond hw_cond;
	bool hw_thread_running;
	bool hw_thread_started;
	bool hw_thread_stop;
	bool hw_create_failed_logged;
	pthread_t hw_thread;
	struct multi_weave_linux_window win[XRT_WEAVE_MAX_WINDOWS];
};

//! The weave state this client's calls act on (see multi_compositor::weave_cur).
static inline struct multi_weave_linux *
multi_weave_linux_cur(const struct multi_compositor *mc)
{
	return mc->weave_cur != NULL ? mc->weave_cur : (struct multi_weave_linux *)&mc->weave;
}
//! The window a weave entry point acts on: the client's current one.
#define MULTI_WEAVE(mc) (multi_weave_linux_cur(mc))
#elif defined(XRT_OS_MACOS) || defined(XRT_OS_ANDROID)
//! One window per client on these engines: the implicit one.
#define MULTI_WEAVE(mc) (&(mc)->weave)
#endif

/*!
 * Small helper go from @ref xrt_compositor to @ref multi_compositor.
 *
 * @ingroup comp_multi
 */
static inline struct multi_compositor *
multi_compositor(struct xrt_compositor *xc)
{
	return (struct multi_compositor *)xc;
}

/*!
 * Is @p xc really a @ref multi_compositor (identified by its destroy slot)?
 *
 * The state tracker reaches multi_compositor() as the in-process fallback of
 * its per-compositor dispatchers, keyed on "the system has an xmcc". That key
 * says nothing about the SESSION's compositor: a session presented by a native
 * compositor whose is_*_native flag was not set fell through and was cast —
 * the macOS VK-via-Metal SIGBUS. Check with this before casting.
 *
 * @ingroup comp_multi
 */
bool
multi_compositor_is(const struct xrt_compositor *xc);

/*!
 * Create a multi client wrapper compositor.
 *
 * @ingroup comp_multi
 */
xrt_result_t
multi_compositor_create(struct multi_system_compositor *msc,
                        const struct xrt_session_info *xsi,
                        struct xrt_session_event_sink *xses,
                        struct xrt_compositor_native **out_xcn);

/*!
 * Push a event to be delivered to the session that corresponds
 * to the given @ref multi_compositor.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
XRT_CHECK_RESULT xrt_result_t
multi_compositor_push_event(struct multi_compositor *mc, const union xrt_session_event *xse);

/*!
 * Deliver any scheduled frames at that is to be display at or after the given @p display_time_ns. Called by the render
 * thread and copies data from multi_compositor::scheduled to multi_compositor::delivered while holding the slot_lock.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_deliver_any_frames(struct multi_compositor *mc, int64_t display_time_ns);

/*!
 * Makes the current delivered frame as latched, called by the render thread.
 * The list_and_timing_lock is held when this function is called.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_latch_frame_locked(struct multi_compositor *mc, int64_t when_ns, int64_t system_frame_id);

/*!
 * Clears and retires the delivered frame, called by the render thread.
 * The list_and_timing_lock is held when this function is called.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_retire_delivered_locked(struct multi_compositor *mc, int64_t when_ns);


/*
 *
 * Multi-client-capable system compositor
 *
 */

/*!
 * State of the multi-client system compositor. Use to track the calling of native
 * compositor methods @ref xrt_comp_begin_session and @ref xrt_comp_end_session.
 *
 * It is driven by the number of active app sessions.
 *
 * @ingroup comp_multi
 */
enum multi_system_state
{
	/*!
	 * Invalid state, never used.
	 */
	MULTI_SYSTEM_STATE_INVALID,

	/*!
	 * One of the initial states, the multi-client system compositor will
	 * make sure that its @ref xrt_compositor_native submits one frame.
	 *
	 * The session hasn't been started yet.
	 */
	MULTI_SYSTEM_STATE_INIT_WARM_START,

	/*!
	 * One of the initial state and post stopping state.
	 *
	 * The multi-client system compositor has called @ref xrt_comp_end_session
	 * on its @ref xrt_compositor_native.
	 */
	MULTI_SYSTEM_STATE_STOPPED,

	/*!
	 * The main session is running.
	 *
	 * The multi-client system compositor has called @ref xrt_comp_begin_session
	 * on its @ref xrt_compositor_native.
	 */
	MULTI_SYSTEM_STATE_RUNNING,

	/*!
	 * There are no active sessions and the multi-client system compositor is
	 * instructing the native compositor to draw one or more clear frames.
	 *
	 * The multi-client system compositor has not yet called @ref xrt_comp_begin_session
	 * on its @ref xrt_compositor_native.
	 */
	MULTI_SYSTEM_STATE_STOPPING,
};

/*!
 * The multi-client module (aka multi compositor) is  system compositor that
 * multiplexes access to a single @ref xrt_compositor_native, merging layers
 * from one or more client apps/sessions. This object implements the
 * @ref xrt_system_compositor, and gives each session a @ref multi_compositor,
 * which implements @ref xrt_compositor_native.
 *
 * @ingroup comp_multi
 * @implements xrt_system_compositor
 */
struct multi_system_compositor
{
	//! Base interface.
	struct xrt_system_compositor base;

	//! Extra functions to handle multi client.
	struct xrt_multi_compositor_control xmcc;

	/*!
	 * Real native compositor, which this multi client module submits the
	 * combined layers of active @ref multi_compositor objects.
	 */
	struct xrt_compositor_native *xcn;

	/*!
	 * App pacer factory, when a new @ref multi_compositor is created a
	 * pacer is created from this factory.
	 */
	struct u_pacing_app_factory *upaf;

	//! Render loop thread.
	struct os_thread_helper oth;

	//! Set by the render thread as its last act (#1815): lets a macOS main-thread
	//! destroy wait while still servicing the render thread's dispatch_sync()s.
	volatile bool render_thread_done;

	struct
	{
		/*!
		 * The state of the multi-client system compositor.
		 * This is updated on the multi_system_compositor::oth
		 * thread, aka multi-client system compositor main thread.
		 * It is driven by the active_count field.
		 */
		enum multi_system_state state;

		//! Number of active sessions, protected by oth.
		uint64_t active_count;
	} sessions;

	/*!
	 * #61 (macOS): true while a workspace controller (the shell) is connected.
	 * A controller never xrBeginSession's, so it doesn't bump sessions.active_count
	 * — but the shared spatial surface must still render (empty backdrop + DXR
	 * splash + launcher band). Set by the workspace activate/deactivate handler via
	 * @ref comp_multi_system_set_workspace_active, which also wakes the render
	 * thread. Read under XRT_OS_MACOS in update_session_state_locked +
	 * render_shared_surface_locked. Protected by oth. Unused on other platforms.
	 */
	bool workspace_active;

	/*!
	 * This mutex protects the list of client compositor
	 * and the rendering timings on it. Lock order (#1005):
	 * render_lock -> list_and_timing_lock -> slot_lock — see the "Locking"
	 * section of comp_multi_interface.h.
	 */
	struct os_mutex list_and_timing_lock;

	/*!
	 * #1005: held by the main loop for the whole transfer + render + present
	 * of one frame, so GPU work, DP calls and present run WITHOUT
	 * list_and_timing_lock. Taken BEFORE list_and_timing_lock by everything
	 * that must not overlap a frame in flight: client destroy (unlist),
	 * end_session (session-render teardown), the DP detach, and the
	 * system-wide display-mode request. Never take it while holding
	 * list_and_timing_lock or a slot_lock.
	 */
	struct os_mutex render_lock;

	/*!
	 * #1005: the clients the current frame renders, snapshotted from
	 * @ref clients under list_and_timing_lock (with render_lock held, so no
	 * entry can be destroyed until the frame ends). Render-thread only.
	 */
	struct multi_compositor *render_set[MULTI_MAX_CLIENTS];

	/*!
	 * #1005: per render_set entry, "retire its delivered frame". The render
	 * pass only records this; the retire itself touches the client's pacer
	 * (u_pa), which list_and_timing_lock guards, so the main loop applies it
	 * after the render with that lock re-taken. Render-thread only.
	 */
	bool render_retire[MULTI_MAX_CLIENTS];

	struct
	{
		int64_t predicted_display_time_ns;
		int64_t predicted_display_period_ns;
		int64_t diff_ns;
	} last_timings;

	//! List of active clients.
	struct multi_compositor *clients[MULTI_MAX_CLIENTS];

	//! External window handle from first session with HWND (for windowed mode)
	void *external_window_handle;

	//! Service for creating per-session render targets (provided by comp_main)
	struct comp_target_service *target_service;

	/*!
	 * ADR-067 R3: the user's 2D/3D key (V, '0' / '1') last switched the display
	 * to 2D (1) or 3D (0). Not "the display is in 2D": it starts at 0, and a
	 * display that is merely in 2D holds nobody. Holds the window objects of a
	 * weave session flat (XR_WEAVE_WINDOW_STATE_FLAT_DISPLAY_2D) until the next
	 * key. Written by the render thread's key check, read by weave clients'
	 * submit threads: a plain int, last writer wins (as
	 * shared_hw_3d_controller_wish).
	 */
	int user_display_2d;

#ifdef XRT_OS_ANDROID
	/*!
	 * #563/#1039: last observed android_globals output-surface validity
	 * (-1 = unknown). Used ONLY to log the transition once; the actual
	 * pause/resume decision is per client and lives in
	 * `session_render.dp_visibility` (see @ref multi_dp_visibility), so a
	 * client whose per-session render came up after the edge still
	 * converges.
	 */
	int android_window_valid_state;
#endif

#ifdef COMP_MULTI_SHARED_SURFACE
	/*!
	 * @name Shared spatial surface (#59, the spatial-desktop re-architecture)
	 *
	 * The Windows D3D11 service composites every client app into ONE full-screen
	 * window as a 3D spatial window (`comp_d3d11_service.cpp::multi_compositor_render`).
	 * macOS originally rendered one NSWindow per client (`render_session_to_own_target`),
	 * which is not a spatial desktop (windows are independent OS windows that
	 * overlap). This is the macOS analogue of the D3D11 monolith: ONE service-owned
	 * full-screen window + ONE combined stereo atlas into which each client's content
	 * is blitted at its 3D pose (per-eye parallax), then ONE display-processor weave
	 * and ONE present. This is the only macOS service render path; the legacy
	 * per-NSWindow path (`render_session_to_own_target`) has been removed.
	 * @{
	 */
	bool shared_surface_initialized; //!< True once the shared window + resources exist.

	/*!
	 * #1006 Android overlay: the on_pause/on_resume state last pushed to
	 * @ref shared_dp, as a @ref multi_dp_visibility (UNKNOWN until the first
	 * push). Visible = overlay mode applied AND the controller's surface is
	 * live; anything else releases the shared DP's lens vote (ADR-036 D7).
	 * Render-thread only.
	 */
	int shared_dp_visibility;

	//! #1006 / R2: the shared DP is being held back because per-session DPs
	//! are still alive in this process (logged once per hold).
	bool shared_dp_deferred_logged;
	int64_t shared_init_retry_ns;    //!< After a failed target create: no retry before this (0 = none pending).
	//! D-5 (#967): the hardware 2D/3D state last applied to shared_dp
	//! (-1 = never), converged each frame from the lens owner's wish
	//! (mc->hardware_display_3d of the focused client, or of a lone client).
	int shared_hw_3d_applied;

	/*!
	 * #967 D-5: the workspace controller's hardware 2D/3D request (1 = 3D,
	 * 0 = 2D, -1 = none). When set it overrides the focused / lone client's
	 * wish in shared_converge_display_mode_locked. Written by the IPC thread,
	 * read by the render thread (a plain int, last writer wins).
	 */
	int shared_hw_3d_controller_wish;
	//! FRAME_TICK viewer (eye midpoint, display m) last read from shared_dp, and
	//! how many frames in a row the DP has had no eyes (drops valid after ~0.5 s).
	float shared_tick_viewer[3];
	bool shared_tick_viewer_valid;
	uint32_t shared_tick_viewer_fail_count;
	bool shared_window_visible;      //!< #61: full-screen window currently shown (orderFront) vs hidden (orderOut).
	struct comp_target *shared_target;             //!< The one full-screen NSWindow target.
	struct xrt_display_processor *shared_dp;       //!< The one DP that weaves the combined atlas.

	//! Per-image render rings for the one shared target (mirrors session_render).
	VkCommandPool shared_cmd_pool;
	VkCommandBuffer *shared_cmd_buffers;
	VkFence *shared_fences;
	uint32_t shared_buffer_count;
	int shared_fenced_buffer;

	//! #1007: shared-surface counterpart of session_render.gpu_stalled.
	bool shared_gpu_stalled;

	/*!
	 * #1006 Android workspace overlay: the mode the render thread has
	 * APPLIED — the value @ref multi_shared_surface_active reports where the
	 * per-session path is also compiled in. Written only by the render thread
	 * (overlay transition at the top of a frame); unused where the shared
	 * surface is the only path.
	 */
	bool shared_mode_active;
	int64_t shared_gpu_stalled_since_ns;
	VkRenderPass shared_render_pass;
	VkFramebuffer *shared_framebuffers;

	//! The ONE combined stereo atlas (tile_columns × per-eye-display, tile_rows=1)
	//! that every client composites into before the single DP weave.
	VkImage shared_atlas_image;
	VkDeviceMemory shared_atlas_memory;
	VkImageView shared_atlas_view;
	int shared_atlas_w, shared_atlas_h; //!< Full atlas dims (tiles * per-eye).
	int shared_eye_w, shared_eye_h;     //!< Per-eye tile dims (the display px).
	VkFormat shared_atlas_format;
	bool shared_atlas_initialized;
	bool shared_swapchain_needs_recreate;

	//! Chrome/overlay/cursor alpha-blend into the combined atlas (M3): one blend
	//! pipeline + an atlas-wide framebuffer, composited per-eye (depth-biased for
	//! chrome) BEFORE the weave so the decorations float above each window in 3D.
	struct vk_hud_blend shared_chrome_blend;
	bool shared_chrome_blend_initialized;
	VkFramebuffer shared_atlas_fb;        //!< Color attachment is the combined atlas.
	VkImageView shared_atlas_fb_view;     //!< The atlas view the fb was built for (recreate key).

	//! Rounded-corner + edge-feather content composite (Task 9): a dedicated
	//! SDF pipeline that replaces the hard vkCmdBlitImage content copy so window
	//! corners match the shell's rounded focus ring. Composites into the same
	//! shared_atlas_fb (render-pass compatible with shared_chrome_blend).
	struct comp_multi_content_blend shared_content_blend;
	bool shared_content_blend_initialized;

	//! #1795 (ADR-044 §7): format-honest decorations. The atlas holds ENCODED
	//! bytes (the DP and the content pass see its plain view), so the chrome /
	//! overlay / cursor pass renders through an `_SRGB` view of it instead:
	//! sources are sampled as their DECLARED format, blend in linear light and
	//! are encoded once on write. The atlas is created MUTABLE_FORMAT with that
	//! sibling in its view-format list, so the view is legal and no copy is
	//! needed. All UNDEFINED / VK_NULL_HANDLE under the legacy hatch.
	VkFormat shared_atlas_deco_format;      //!< `_SRGB` sibling the atlas is mutable for.
	VkImageView shared_atlas_deco_view;     //!< `_SRGB` view of the atlas (decoration target).
	VkFramebuffer shared_atlas_deco_fb;     //!< Framebuffer over shared_atlas_deco_view.
	VkImageView shared_atlas_deco_fb_view;  //!< The deco view the fb was built for (recreate key).
	struct vk_hud_blend shared_deco_blend;  //!< Flat decorations into the `_SRGB` view.
	bool shared_deco_blend_initialized;
	struct comp_multi_content_blend shared_deco_content_blend; //!< Quad / SBS decorations, `_SRGB` view.
	bool shared_deco_content_blend_initialized;
	bool shared_deco_honest_failed; //!< Sticky: setup failed once, legacy decorations from then on.
	bool shared_deco_logged;        //!< The one-time regime WARN has been emitted.
	//! @}
#endif // COMP_MULTI_SHARED_SURFACE

#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)
	/*!
	 * #2218 item 6: the screen list + DP registry the XR_DXR_weave
	 * present-owner engines segment against (one DP per screen a window
	 * covers). Handed in by the IPC server (comp_multi_system_set_screens) at
	 * start-up and after every display re-probe; each engine snapshots it
	 * when @ref generation moved (multi_system_weave_screens_snapshot).
	 * Leaf lock: taken alone, never while holding a compositor lock.
	 */
	struct
	{
		struct os_mutex mutex;
		bool mutex_initialized;
		struct xrt_screen_list *list;            //!< NULL until the first set
		struct xrt_system_compositor_info *info; //!< the registry it was resolved with
		uint64_t generation;                     //!< 0 = never set; bumps on a real change only
	} weave_screens;
#endif
};

/*!
 * Cast helper
 *
 * @ingroup comp_multi
 * @private @memberof multi_system_compositor
 */
/*!
 * Is the shared spatial surface the render path right now? (#1006, see
 * COMP_MULTI_PER_SESSION_TARGET in comp_multi_interface.h.)
 *
 * - macOS / desktop Linux: a compile-time `true` — the shared surface is their
 *   only service path, so nothing there changes.
 * - Android: `shared_mode_active`, the workspace-overlay mode the RENDER THREAD
 *   has applied (it follows `workspace_active` at the top of a frame). False
 *   unless a verified workspace controller activated the overlay, so the
 *   default stays today's per-session path.
 * - Elsewhere (Windows fallback): false.
 *
 * Read from IPC threads too: a plain bool, the render thread is its only
 * writer, and a reader racing a transition sees either side of it.
 *
 * @ingroup comp_multi
 */
static inline bool
multi_shared_surface_active(const struct multi_system_compositor *msc)
{
#if defined(COMP_MULTI_SHARED_SURFACE) && !defined(COMP_MULTI_PER_SESSION_TARGET)
	(void)msc;
	return true;
#elif defined(COMP_MULTI_SHARED_SURFACE)
	return msc != NULL && msc->shared_mode_active;
#else
	(void)msc;
	return false;
#endif
}

static inline struct multi_system_compositor *
multi_system_compositor(struct xrt_system_compositor *xsc)
{
	return (struct multi_system_compositor *)xsc;
}

/*!
 * The client compositor calls this function to update when its session is
 * started or stopped.
 *
 * @ingroup comp_multi
 * @private @memberof multi_system_compositor
 */
void
multi_system_compositor_update_session_status(struct multi_system_compositor *msc, bool active);

/*!
 * Initialize per-session render resources for a multi_compositor with external window.
 * Called lazily on first frame if session has external_window_handle set.
 *
 * @param mc The multi_compositor to initialize resources for
 * @return true on success, false on failure
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
bool
multi_compositor_init_session_render(struct multi_compositor *mc);

/*!
 * Route a hardware 2D/3D request to whichever client's session_render owns a
 * display processor (Android in-process: the app's own vk_native compositor has
 * no DP; the weaving one hangs off its multi_compositor client). Returns true if
 * at least one DP accepted the request.
 */
bool
multi_system_request_display_mode_any(struct xrt_system_compositor *xsysc, bool enable_3d);

/*!
 * True if any client's session_render holds a display processor now, i.e. some
 * session on this system compositor is actually woven. Status reporting only.
 */
bool
multi_system_any_display_processor(struct xrt_system_compositor *xsysc);

#ifdef COMP_MULTI_HAVE_WEAVE
/*
 * XR_DXR_weave v27 (ADR-067): several weave windows per client.
 *
 * Implemented by the desktop-Linux engine (comp_multi_weave_linux.c, work
 * package R8); comp_multi_weave_window.c refuses for the engines that do not
 * weave several windows yet (R9 macOS, R10 Android).
 *
 * Calling rules, the same for every engine:
 *
 *  - All of them run on the client's own IPC thread. A session uses window
 *    objects or its implicit window, never both (the state tracker enforces it;
 *    the wire is not trusted, so an engine still has to stay sane if a client
 *    mixes them).
 *  - _select makes @p window_id the client's CURRENT window. From then on every
 *    existing comp_multi_weave_* entry point of this client that is
 *    per window (geometry, submit and its per-submit setters, flat regions, lift
 *    rects, cursor, present feedback, output / fence / segment getters, snap)
 *    acts on that window. A client that never selects acts on its implicit
 *    window, as before v27. false = no such window.
 *  - A submit for a window that cannot be woven now returns false from the
 *    existing submit entry point, exactly like a transient refusal; _get_state
 *    tells the two apart.
 */

/*!
 * Create the client's window for @p hwnd (0 where the platform has no handle)
 * with the caller's @p geometry (never NULL; valid 0 = none given).
 *
 * @return XRT_SUCCESS with a non-zero @p out_window_id that is never reused in
 *         the client's life; XRT_ERROR_FEATURE_NOT_SUPPORTED when this engine
 *         weaves one window per client (the app falls back to it);
 *         XRT_ERROR_WEAVE_WINDOW_LIMIT at XRT_WEAVE_MAX_WINDOWS live windows or
 *         earlier; XRT_ERROR_WEAVE_REFUSED for anything else.
 */
xrt_result_t
comp_multi_weave_window_create(struct xrt_compositor *xc,
                               uint64_t hwnd,
                               const struct xrt_weave_window_geometry *geometry,
                               uint32_t *out_window_id);

/*!
 * Destroy a window. Its areas are out of the published mask when this returns.
 * Destroying the client's compositor destroys what is left without a call.
 */
xrt_result_t
comp_multi_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id);

//! Make @p window_id the client's current window.
bool
comp_multi_weave_window_select(struct xrt_compositor *xc, uint32_t window_id);

/*!
 * The window's submit of no 3D area: withdraw its areas from the mask. _get_state
 * then reports XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY (or FLAT_GONE).
 */
bool
comp_multi_weave_window_submit_empty(struct xrt_compositor *xc, uint32_t window_id);

/*!
 * The outcome of the window's LAST submit: WOVEN when it wove; FLAT_* when the
 * window itself could not be woven, so the caller is told to draw it flat;
 * XRT_WEAVE_WINDOW_STATE_NONE when the submit was refused for a reason that is not
 * the window's (the caller retries, as before v27).
 */
bool
comp_multi_weave_window_get_state(struct xrt_compositor *xc,
                                  uint32_t window_id,
                                  struct xrt_weave_window_state *out_state);

struct u_weave_window_published; // util/u_weave_peer.h

/*!
 * @name Per-window reads (ADR-067 section 6.4)
 *
 * They name the window, and none of them reads or changes the client's CURRENT
 * window: a locate for one window may come between another window's select and its
 * calls. A window this client does not have answers false (0 ids) - never another
 * window's data, and never the session's.
 * @{
 */

/*!
 * The client's live windows, oldest first (ids only grow, so ascending).
 *
 * Also called for OTHER clients, from any IPC thread and from the server's main
 * loop, with global_state.lock held: leaf locks only.
 *
 * @return how many ids were written, at most @p capacity.
 */
uint32_t
comp_multi_weave_window_enumerate(struct xrt_compositor *xc, uint32_t *out_ids, uint32_t capacity);

/*!
 * What the engine last published for the window (u_weave_peer.h). Same callers and
 * the same locking rule as _enumerate. key.window_id is the @p hwnd of the create.
 * true = the window exists, whether or not it ever wove.
 */
bool
comp_multi_weave_window_get_published(struct xrt_compositor *xc,
                                      uint32_t window_id,
                                      struct u_weave_window_published *out);

/*!
 * The window's client area as it is now, relative to the SESSION screen (the one
 * xrt_system_compositor_info describes), whichever screen the window is on: size
 * in px and metres, and the offset of its centre from that screen's centre. The
 * client's own IPC thread only. false = no such window, or not placed yet.
 */
bool
comp_multi_weave_window_get_metrics(struct xrt_compositor *xc, uint32_t window_id, struct xrt_window_metrics *out);

/*!
 * The viewer's eyes for the window's views at @p at_timestamp_ns, in the SESSION
 * screen's display space, from a display processor on that screen. Which one is
 * comp_weave_eye_cross_pick's answer (comp_multi_weave_eye_pick.h): a woven window
 * of this client (the window's own first); else, because the session that locates
 * need not be the one that weaves, another client's woven window object for the
 * same window handle, else another client's woven window object on the screen;
 * else, as before, any display processor this client has. false = there is none;
 * the views are then framed for the nominal viewer. The eyes for another screen
 * travel in the published segments, never here. The client's own IPC thread only.
 */
bool
comp_multi_weave_window_get_eyes(struct xrt_compositor *xc,
                                 uint32_t window_id,
                                 int64_t at_timestamp_ns,
                                 struct xrt_eye_positions *out);
/*! @} */

/*!
 * @name XR_DXR_weave on the comp_multi service path (macOS #759, Android #1036)
 * Present-owner weave entry points, called from ipc_server_handler.c exactly
 * where the Windows build calls comp_d3d11_service_weave_* (#625). One engine
 * shape, two backends: comp_multi_weave_macos.c (IOSurface) and
 * comp_multi_weave_android.c (AHardwareBuffer); desktop Linux's
 * comp_multi_weave_linux.c (#1699) joins them behind the same gate
 * (COMP_MULTI_HAVE_WEAVE, comp_multi_interface.h). The plain-handle entry points
 * below are synchronous on every platform — the submit returns after the weave
 * completed on the GPU, so export_fence reports none. Desktop Linux adds the
 * dma-buf variants further down, whose submit carries a sync_file acquire fence
 * in and returns a per-frame release sync_file (stage B; stubs until the R5
 * aux_vk helpers land).
 * @{
 */
bool
comp_multi_weave_bind_window(struct xrt_compositor *xc, uint64_t window_id);

/*!
 * Publish the present-owner's client-area rect on the panel (spec v7, #1036).
 * The weave phase is absolute-screen, so the DP needs the window's origin
 * (`set_window_screen_rect`, ADR-036 D6 / #1033). Cheap and idempotent — the
 * caller re-publishes on every move.
 */
bool
comp_multi_weave_set_window_geometry(struct xrt_compositor *xc,
                                     int32_t origin_x,
                                     int32_t origin_y,
                                     uint32_t client_w,
                                     uint32_t client_h,
                                     int32_t display_id);

#ifdef XRT_OS_ANDROID
/*!
 * Where an Android XR_DXR_weave present-owner's window sits on the panel, for
 * the per-window Kooima (ipc_try_get_oop_view_poses, #3190): the bound geometry,
 * the very rect the weave feeds the DP phase slot, against the panel in the
 * orientation it is held in now. The Android counterpart of
 * comp_multi_weave_macos_window_on_panel. Call it on the client's IPC thread.
 *
 * False, and the caller then frames as before, when no geometry was bound, the
 * window is on another display than the panel, or the panel's physical size is
 * not known.
 */
bool
comp_multi_weave_android_window_metrics(struct multi_compositor *mc, struct xrt_window_metrics *out);
#endif // XRT_OS_ANDROID

/*!
 * @p flat_rect_count / @p flat_rects (spec v8, browser#88) name the regions of
 * this submit that must be physically FLAT. macOS / Android: ACCEPTED AND
 * IGNORED — the per-region hardware wish is published through the D3D11
 * service's zone-wish channel, which has no counterpart there yet. Desktop
 * Linux: painted flat in the woven output (comp_multi_weave_linux.c). Same shape as v7's
 * Windows-only handle kinds — the parameter exists so the wire and the call
 * signature stay one thing across platforms.
 */
bool
comp_multi_weave_submit(struct xrt_compositor *xc,
                        xrt_graphics_buffer_handle_t in_handle,
                        int32_t rect_x,
                        int32_t rect_y,
                        uint32_t rect_w,
                        uint32_t rect_h,
                        uint32_t rect_count,
                        const struct xrt_rect *rects,
                        xrt_graphics_buffer_handle_t overlay_handle,
                        bool weave_frame_first,
                        const struct xrt_weave_atlas_layout *layout,
                        uint32_t flat_rect_count,
                        const struct xrt_rect *flat_rects,
                        uint32_t *out_width,
                        uint32_t *out_height,
                        uint64_t *out_fence_value,
                        struct xrt_eye_positions *out_eyes);

#ifdef XRT_OS_ANDROID
/*!
 * Clear the weave satellite overlay to transparent (#1277 P2 lifecycle).
 * Called on the #1278 weave-idle edge WITH mc->weave.mutex held: a client that
 * stops submitting (covered, backgrounded, tab hidden) otherwise leaves its
 * LAST woven frame frozen on the overlay, painted over whatever now owns the
 * screen (measured: a stopped browser's cube floating over a fullscreen
 * modelviewer). No-op when the satellite is not live.
 */
void
comp_multi_weave_android_satellite_clear(struct multi_compositor *mc);

/*!
 * Hold the client's eye-tracking mode (MANAGED/MANUAL) for a weave-only session
 * and apply it to the weave engine's DP (now, or at engine bring-up).
 */
void
comp_multi_weave_android_set_eye_tracking_mode(struct multi_compositor *mc, uint32_t mode);

/*!
 * Hardware 2D/3D request for an Android XR_DXR_weave present-owner (the twin of
 * comp_multi_weave_linux_request_display_mode): a weave-only session has no
 * session_render, so multi_compositor_request_display_mode routes here and the
 * request reaches the weave engine's own DP, inline on the IPC thread under
 * mc->weave.mutex. Before the engine exists the wish is recorded and applied at
 * engine bring-up. Emits XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE once
 * the DP accepted a change (a DP without the slot is mode-neutral and counts as
 * accepted).
 */
bool
comp_multi_weave_android_request_display_mode(struct multi_compositor *mc, bool enable_3d);

/*!
 * Has THIS client painted the satellite overlay and not cleared it since?
 *
 * #1387 defect 2: the stale-frame guard above must fire for every client the
 * satellite has presented for, and an APP-class (demo) session routed onto the
 * satellite by #1377 has no `mc->weave.dp` — that field is present-owner
 * (`XR_DXR_weave`) state. Call with mc->weave.mutex held.
 */
bool
comp_multi_weave_android_satellite_presented(struct multi_compositor *mc);

/*!
 * XR_DXR_weave v14/v15 overlay hints for the NEXT comp_multi_weave_submit only
 * (Android twin of comp_multi_weave_linux_set_overlay_hints). @p filter_strength
 * outside [0, 1] (incl. NaN) means "not set by the app": the DP's own default.
 */
void
comp_multi_weave_android_set_overlay_hints(struct xrt_compositor *xc, bool overlay_unchanged, float filter_strength);

/*!
 * #2501: tag the client's per-client capture trigger
 * (`displayxr_atlas_trigger.<package>`, comp_multi_weave_capture.h) with the
 * package name of @p peer_uid. Resolved once per uid (a JNI call), then cached;
 * an unknown uid polls only the service-process and global triggers.
 */
void
comp_multi_weave_android_set_capture_uid(struct xrt_compositor *xc, long peer_uid);

/*!
 * XR_DXR_weave v20 sync_file request for the NEXT comp_multi_weave_submit only.
 * Takes ownership of @p acquire_fence_fd (-1 = none) on every path — it is
 * imported into a semaphore, CPU-polled, or closed. @p want_release_fence asks
 * for a release sync_file instead of the synchronous completion; collect it
 * with @ref comp_multi_weave_android_take_sync_result after the submit.
 */
void
comp_multi_weave_android_set_sync(struct xrt_compositor *xc, int acquire_fence_fd, bool want_release_fence);

/*!
 * XR_DXR_weave v21 (XrWeaveSubmitPresentFeedbackDXR): when earlier woven
 * frames of this session were presented, keyed by the fence value their
 * submit returned. Each usable entry becomes one sample of the weave->scanout
 * residual (#206) that the next submits publish to the display processor's
 * set_predicted_scanout slot; unusable entries are counted and dropped.
 * Ignored with `debug.dxr.weave_present_feedback=0`.
 */
void
comp_multi_weave_android_present_feedback(struct xrt_compositor *xc, const struct xrt_weave_present_feedback *feedback);

/*!
 * XR_DXR_weave v23 (XrWeaveOutputDisplayTimeDXR): the display time published
 * to the display processor for this session's last submit (the queue-aware
 * target, else the grid's, else the median's) and the next submit's, in
 * monotonic ns. False (and @p out zeroed) when that weave published nothing:
 * no accepted report yet, none recently, or `debug.dxr.weave_present_feedback=0`.
 */
bool
comp_multi_weave_android_get_display_time(struct xrt_compositor *xc, struct xrt_weave_display_time *out);

/*!
 * Collect the release sync_file of the submit that followed
 * @ref comp_multi_weave_android_set_sync (caller-owned; -1 = the weave completed
 * synchronously, or the submit was refused) and drop whatever of the request
 * that submit never consumed. Always call it after a set_sync'd submit.
 */
int
comp_multi_weave_android_take_sync_result(struct xrt_compositor *xc);

/*!
 * Count one IPC call of @p kind from this session's client for the weave
 * route's stage-timing line (calls per weave). The submit itself is counted by
 * the engine; the handlers call this for the acquire fence (the present
 * feedback is counted where the engine receives it). No-op unless
 * `debug.xrt.DXR_ANDROID_WEAVE_STAGE_TRACE=1`.
 */
void
comp_multi_weave_android_note_ipc(struct xrt_compositor *xc, enum comp_weave_ipc kind);
#endif

bool
comp_multi_weave_export_output(struct xrt_compositor *xc,
                               xrt_graphics_buffer_handle_t *out_handle,
                               uint32_t *out_width,
                               uint32_t *out_height);

bool
comp_multi_weave_export_fence(struct xrt_compositor *xc, xrt_graphics_sync_handle_t *out_handle);

#ifdef XRT_OS_MACOS
/*!
 * Hardware 2D/3D request for a macOS XR_DXR_weave present-owner (the twin of
 * comp_multi_weave_linux_request_display_mode): a weave-only session has no
 * session_render, so multi_compositor_request_display_mode routes here and the
 * request reaches the weave engine's own DP (vk or Metal backend), inline on
 * the IPC thread under mc->weave.mutex. Before the engine exists the wish is
 * recorded and applied at engine bring-up. Emits
 * XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE once the DP accepted a change
 * (a DP without the slot is mode-neutral and counts as accepted).
 */
bool
comp_multi_weave_macos_request_display_mode(struct multi_compositor *mc, bool enable_3d);

/*!
 * Where a macOS XR_DXR_weave present-owner's window sits on its panel, for the
 * per-window Kooima (ipc_try_get_oop_view_poses): the bound geometry (global
 * CoreGraphics BACKING px, y down) re-based to the resolved panel's backing
 * origin — the same panel and origin the weave feeds the DP phase slot — plus
 * that panel's backing size. False when no geometry was bound.
 */
bool
comp_multi_weave_macos_window_on_panel(struct multi_compositor *mc,
                                       int32_t *out_x,
                                       int32_t *out_y,
                                       uint32_t *out_w,
                                       uint32_t *out_h,
                                       uint32_t *out_panel_w,
                                       uint32_t *out_panel_h);

/*!
 * #2470: the weave client's executable basename (the IPC server's OS-derived
 * per-connection key), the tag of its per-client capture trigger
 * `$TMPDIR/displayxr_atlas_trigger.<tag>` (comp_multi_weave_capture.h) — the
 * twin of comp_multi_weave_linux_set_capture_tag. The IPC handler sets it
 * before every submit; a NULL / empty tag polls only the service-process and
 * global triggers.
 */
void
comp_multi_weave_macos_set_capture_tag(struct xrt_compositor *xc, const char *tag);

/*!
 * ADR-047 Amendment 10: the head device's presented table (its two slots), set
 * by the IPC handler before every submit (the desktop-Linux twin:
 * comp_multi_weave_linux_set_head_modes).
 */
void
comp_multi_weave_macos_set_head_modes(struct xrt_compositor *xc,
                                      const struct xrt_rendering_mode *modes,
                                      uint32_t count);

#ifdef COMP_MULTI_WEAVE_HAVE_METAL
/*!
 * The Metal weave backend DP's predicted eyes, read inside an autorelease
 * pool (the caller runs on an IPC pthread with none). Plain-C entry for
 * multi_compositor_get_predicted_eye_positions.
 */
bool
comp_multi_weave_macos_metal_predicted_eyes(struct xrt_display_processor_metal *dp,
                                            struct xrt_eye_positions *out_eye_pos);
#endif
#endif

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * @name Desktop-Linux dma-buf transport (#1699, spec v10 / R4 wire, R2 engine)
 * The fd-plus-modifier variants of submit / export_output. The plain handle
 * variants above stay valid on Linux for an OPAQUE_FD producer (stage A); a
 * caller that chains a dma-buf descriptor takes these instead. Fences are
 * sync_file fds: the engine takes ownership of @p acquire_fence_fd (-1 = none)
 * and waits it on the GPU before reading the input; it returns a fresh
 * @p out_release_fence_fd every frame (-1 = the submit completed
 * synchronously) that the caller owns and must wait before sampling the
 * output.
 * @{
 */
bool
comp_multi_weave_submit_dmabuf(struct xrt_compositor *xc,
                               const struct xrt_weave_dmabuf_desc *in,
                               const struct xrt_weave_dmabuf_desc *overlay, // NULL when absent
                               int acquire_fence_fd,
                               int32_t rect_x,
                               int32_t rect_y,
                               uint32_t rect_w,
                               uint32_t rect_h,
                               uint32_t rect_count,
                               const struct xrt_rect *rects,
                               bool weave_frame_first,
                               const struct xrt_weave_atlas_layout *layout,
                               uint32_t flat_rect_count,
                               const struct xrt_rect *flat_rects,
                               int *out_release_fence_fd,
                               uint32_t *out_width,
                               uint32_t *out_height,
                               uint64_t *out_fence_value,
                               struct xrt_eye_positions *out_eyes,
                               struct xrt_weave_woven_origin *out_origin); // v12; NULL = not wanted

/*!
 * comp_multi_weave_set_window_geometry plus the caller's LOGICAL origin + scale
 * (spec v12, browser-pvt#180), latched as one unit under the engine lock.
 * @p logical NULL or !valid clears the logical latch — the logical origin of the
 * new geometry is unknown. Stored verbatim; the engine never converts between
 * device and logical pixels.
 */
bool
comp_multi_weave_set_window_geometry_logical(struct xrt_compositor *xc,
                                             int32_t origin_x,
                                             int32_t origin_y,
                                             uint32_t client_w,
                                             uint32_t client_h,
                                             int32_t display_id,
                                             const struct xrt_weave_logical_origin *logical);

bool
comp_multi_weave_export_output_dmabuf(struct xrt_compositor *xc, struct xrt_weave_dmabuf_output_desc *out);

/*!
 * Latch the present-owner's STICKY screen-space flat regions (spec v8,
 * xrWeaveSetScreenFlatRegionsDXR) — absolute screen device px, a SET (count 0
 * clears). Unioned with every later submit's own flat rects, clipped to the
 * bound window and painted flat in the woven output. Takes effect at the next
 * submit: the service produces output pixels only when asked to.
 */
bool
comp_multi_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                         uint32_t rect_count,
                                         const struct xrt_rect *screen_rects);

/*!
 * HARDWARE 2D/3D request (xrRequestDisplayModeDXR, #533) for a present-owner
 * on desktop Linux — routed here by multi_compositor_request_display_mode,
 * whose per-session-render branch a present-owner never reaches (it has no
 * window, so session_render is never initialised). Applies the request to the
 * weave engine's OWN display processor (mc->weave.dp — the only DP in the
 * service process, the one holding the vendor's lens), inline on the calling
 * (IPC) thread under mc->weave.mutex: a present-owner that asks for 2D has, by
 * definition, stopped submitting, so a frame-gated apply would never run (the
 * D3D11 service's #815 for the same browser#55 flow). Before the engine exists
 * the wish is recorded and applied at engine bring-up.
 *
 * Emits XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE (carrying the
 * REQUESTED state) to this client's session only once the DP ACCEPTED a change
 * (#961 semantics; a DP with no request_display_mode slot is mode-neutral and
 * counts as accepted); a request for the state already confirmed sends none.
 * Logs one WARN per transition with the DP call's duration and, as information
 * only, the DP's read-back (a vendor lens may switch asynchronously, so it can
 * lag the request).
 *
 * @return true if the request was applied (or recorded for bring-up).
 */
bool
comp_multi_weave_linux_request_display_mode(struct multi_compositor *mc, bool enable_3d);

/*!
 * Spec v13 (XrWeaveSubmitMonoIn2DDXR): what the NEXT submit asked for. The IPC
 * handler calls this with the submit's own flag immediately before handing the
 * submit to the engine, so the value is per submit (a submit without the chain
 * sets false). While it is set AND this session's hardware state is 2D (as last
 * confirmed by mc->weave.dp — hw_2d_confirmed), the frame skips the weave and
 * paints the whole output with one view of the submitted content (stereo: the
 * left view; N > 2: nearest the display axis, u_weave_flat_view_index), the
 * source the off-panel bands use. In 3D it has no effect.
 */
void
comp_multi_weave_linux_set_mono_in_2d(struct xrt_compositor *xc, bool mono_in_2d);

/*!
 * XR_DXR_weave v14/v15 overlay hints of the NEXT submit (same per-submit shape
 * as comp_multi_weave_linux_set_mono_in_2d): @p overlay_unchanged = the overlay
 * holds the previous accepted submit's pixels; @p filter_strength = the app's
 * lens-filter strength, [0,1], negative = the DP's default. Used only when the
 * DP composites the overlay inside the weave (set_overlay_2d, ADR-027
 * Amendment); the runtime's own post-weave blend ignores both.
 */
void
comp_multi_weave_linux_set_overlay_hints(struct xrt_compositor *xc, bool overlay_unchanged, float filter_strength);

/*!
 * #2207: the weave client's executable basename (the IPC server's OS-derived
 * per-connection key), the tag of its per-client capture trigger
 * `$TMPDIR/displayxr_atlas_trigger.<tag>` (comp_multi_weave_capture.h). The IPC
 * handler sets it before every submit; a NULL / empty tag polls only the
 * service-process and global triggers.
 */
void
comp_multi_weave_linux_set_capture_tag(struct xrt_compositor *xc, const char *tag);

/*!
 * XR_DXR_weave v27 (ADR-067): the processes this client's OS windows may belong
 * to, for finding its window objects in the desktop shell's window list (which
 * lists a window by its process and the token the app put on it). The IPC
 * handler sets it before a window create: the client itself, the process that
 * opened its connection and its parent, because a multi-process present-owner
 * maps its windows from another process than it weaves in. Entries <= 0 are
 * skipped; at most three are kept.
 */
void
comp_multi_weave_linux_set_window_pids(struct xrt_compositor *xc, const int32_t *pids, uint32_t count);

/*!
 * ADR-047 Amendment 10: the head device's presented table (its two slots),
 * set by the IPC handler before every submit — the engine needs it to tell a
 * window on the session screen apart (the head's table stands) and to fill a
 * straddle that covers the session screen.
 */
void
comp_multi_weave_linux_set_head_modes(struct xrt_compositor *xc,
                                      const struct xrt_rendering_mode *modes,
                                      uint32_t count);

/*!
 * XR_DXR_weave v21 on desktop Linux: the caller reports when earlier woven
 * frames of this session were presented (fence value -> first-pixel time on
 * CLOCK_MONOTONIC, os_monotonic_get_ns). From then on every weave publishes
 * the forward horizon to the DP's set_predicted_scanout slot (the Android
 * engine's route, with the Windows knobs: grid by default, DXR_WEAVE_PF_QUEUE=1
 * queue, DXR_WEAVE_PF_GRID=0 median, DXR_WEAVE_PRESENT_FEEDBACK=0 ignores the
 * reports). Unusable entries are counted and dropped. With window objects
 * (v27) the report is about the client's CURRENT window, whose fence values it
 * names: every window has its own predictor.
 */
void
comp_multi_weave_linux_present_feedback(struct xrt_compositor *xc, const struct xrt_weave_present_feedback *feedback);

/*!
 * XR_DXR_weave v23 (XrWeaveOutputDisplayTimeDXR) on desktop Linux: the display
 * time published to the DP for this session's last submit and the next
 * submit's, in monotonic ns. False (and @p out zeroed) when that weave
 * published nothing: no accepted report yet, none recently, or
 * DXR_WEAVE_PRESENT_FEEDBACK=0. Call right after a successful submit. With
 * window objects (v27) it is the CURRENT window's, so a window submit that
 * wove answers for its own window; one that did not weave is refused by the
 * engine before this is asked.
 */
bool
comp_multi_weave_linux_get_display_time(struct xrt_compositor *xc, struct xrt_weave_display_time *out);
/*! @} */
#endif // XRT_OS_LINUX_DESKTOP

#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)
struct u_weave_window_key;

/*!
 * ADR-047 Amendment 10 over IPC: what this session's weave engine published
 * at its last submit, read by the IPC server's main loop (with
 * global_state.lock held: leaf locks only). @p out_key is the bound window,
 * @p out_table the rendering-mode table that window's apps are told (invalid
 * while it is wholly on the session screen). @return true when this session
 * weaves a placed window (its table is authoritative for it).
 */
bool
comp_multi_weave_get_published_table(struct xrt_compositor *xc,
                                     struct u_weave_window_key *out_key,
                                     struct xrt_effective_mode_table *out_table);

/*!
 * The per-screen table of this session's last weave, each screen's eyes as of
 * that weave (count 0 = woven by one DP / no weave), and the bound window.
 * Leaf locks only. @return true when @p out has segments.
 */
bool
comp_multi_weave_get_published_segments(struct xrt_compositor *xc,
                                        struct u_weave_window_key *out_key,
                                        struct xrt_segment_metrics *out);

/*!
 * The window this session is bound to (its own bind / geometry calls),
 * whether or not it weaves. Leaf locks only.
 */
bool
comp_multi_weave_get_window_key(struct xrt_compositor *xc, struct u_weave_window_key *out_key);
#endif

bool
comp_multi_weave_snap_window_rect(struct xrt_compositor *xc,
                                  int32_t origin_x,
                                  int32_t origin_y,
                                  int32_t target_x,
                                  int32_t target_y,
                                  int32_t *out_snapped_x,
                                  int32_t *out_snapped_y);

#if defined(XRT_OS_MACOS) || defined(XRT_OS_LINUX_DESKTOP)
/*!
 * @name XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the weave-rect cursor
 * on the POSIX engines - the twins of comp_d3d11_service_weave_set_cursor_request
 * / _set_cursor_sprite_texture / _get_cursor_state. Staged for the NEXT weave
 * submit on the same connection; only a caller that chained
 * XrCursorDepthWeaveRequestDXR reaches any of them (ADR-046 section 0).
 * @{
 */
void
comp_multi_weave_set_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req);

//! What the last weave submit's cursor request drew.
void
comp_multi_weave_get_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state);

#ifdef XRT_OS_MACOS
/*!
 * The TEXTURE sprite carrier on macOS: an IOSurface (BGRA8 or RGBA8, one
 * plane, premultiplied, sRGB-encoded). @p surface is BORROWED: its pixels are
 * read here and it is not kept.
 */
void
comp_multi_weave_macos_set_cursor_sprite(struct xrt_compositor *xc,
                                         xrt_graphics_buffer_handle_t surface,
                                         const struct xrt_weave_cursor_sprite_texture *info);
#endif

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * The TEXTURE sprite carrier on desktop Linux: a dma-buf described by @p desc
 * (any modifier the service's device imports; ARGB8888 / ABGR8888 and their
 * X variants), or with @p desc NULL a same-driver Vulkan OPAQUE_FD export of a
 * info->width x info->height B8G8R8A8_UNORM image created with the stage-A
 * usage set. @p fd is OWNED from here on (closed once imported or replaced).
 */
void
comp_multi_weave_linux_set_cursor_sprite(struct xrt_compositor *xc,
                                         int fd,
                                         const struct xrt_weave_dmabuf_desc *desc,
                                         const struct xrt_weave_cursor_sprite_texture *info);
#endif
/*! @} */
#endif // XRT_OS_MACOS || XRT_OS_LINUX_DESKTOP

//! Teardown (multi_compositor_destroy). Safe to call when never used.
void
comp_multi_weave_fini(struct multi_compositor *mc);
/*! @} */
#endif // COMP_MULTI_HAVE_WEAVE

/*!
 * Check if a multi_compositor has per-session rendering enabled.
 *
 * @param mc The multi_compositor to check
 * @return true if session has its own render target
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
static inline bool
multi_compositor_has_session_render(struct multi_compositor *mc)
{
	return mc->session_render.external_window_handle != NULL || mc->session_render.readback_callback != NULL ||
	       mc->session_render.shared_texture_handle != NULL || mc->session_render.use_android_surface ||
	       mc->session_render.use_macos_surface;
}

#ifdef XRT_OS_ANDROID
/*!
 * #1039: converge this session's display processor onto @p visible, pushing
 * at most one on_pause / on_resume per transition.
 *
 * `visible` is "this session's output window is on screen", i.e. the service has
 * a live Android output surface AND this session is running. HIDDEN releases the
 * DP's lens preference (it must NOT force the panel to 2D — the vendor arbiter
 * does that when the LAST vote drops, which is the #563 case); VISIBLE
 * re-asserts it.
 *
 * SINGLE WRITER: call ONLY from the multi main loop's convergence pass
 * (`android_window_transition_locked`), with `list_and_timing_lock` held. The
 * vendor call is a binder round-trip; a second writer on an IPC handler thread
 * races the state update against it.
 *
 * @param mc      The client.
 * @param visible Whether this session's window is on screen.
 * @param reason  Short tag for the transition log line.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_set_window_visible_locked(struct multi_compositor *mc, bool visible, const char *reason);
#endif // XRT_OS_ANDROID

/*!
 * #1007 bounded waits. One wait slice — the same 100 ms the per-client wait
 * thread already uses (`wait_fence` / `wait_semaphore`).
 */
#define MULTI_FENCE_TIMEOUT_NS (100 * U_TIME_1MS_IN_NS)

/*!
 * #1007: total budget for one fence wait on the multi main loop, or on a client
 * teardown path. On expiry the caller SKIPS (keeps the fence pending, reuses the
 * last frame) instead of blocking every other client behind one dead device.
 */
#define MULTI_FENCE_DEADLINE_NS (500 * U_TIME_1MS_IN_NS)

/*!
 * #1007: the comp_multi swapchain acquire timeout (`comp_target::acquire_timeout_ns`).
 * A FIFO swapchain whose consumer stopped releasing buffers must not park the
 * main loop forever inside vkAcquireNextImageKHR.
 */
#define MULTI_ACQUIRE_TIMEOUT_NS (500 * U_TIME_1MS_IN_NS)

/*!
 * Wait for @p count fences (all of them), in @ref MULTI_FENCE_TIMEOUT_NS slices,
 * for at most @p budget_ns in total (0 = poll once). Logs one WARN per expired
 * slice, tagged with @p what.
 *
 * @return VK_SUCCESS when all fences are signalled, VK_TIMEOUT when the budget
 *         ran out (the fences are still pending — do NOT reset or reuse them),
 *         or the Vulkan error (e.g. VK_ERROR_DEVICE_LOST).
 *
 * @ingroup comp_multi
 */
VkResult
multi_wait_fences_bounded(
    struct vk_bundle *vk, uint32_t count, const VkFence *fences, int64_t budget_ns, const char *what);

/*!
 * Get predicted eye positions from the session's display processor.
 * Uses the display processor's eye tracking (e.g. SR SDK LookaroundFilter).
 *
 * @param mc The multi_compositor (must have per-session rendering initialized)
 * @param[out] out_eye_pos Pointer to receive the eye positions (in meters)
 * @return true if valid eye positions are available, false otherwise
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
bool
multi_compositor_get_predicted_eye_positions(struct multi_compositor *mc, struct xrt_eye_positions *out_eye_pos);

/*!
 * The eye positions for a TARGET time (ADR-054 §4.1 / N6 Part 1, #2144):
 * the DP's own target-time slot when it has one (same source order as
 * @ref multi_compositor_get_predicted_eye_positions), else that "latest"
 * answer.
 *
 * @param mc          The multi_compositor.
 * @param target_ns   When the pixels will be seen (monotonic ns).
 * @param[out] out_eye_pos The eye positions (in meters).
 * @return true if valid eye positions are available, false otherwise.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
bool
multi_compositor_get_eye_positions_at(struct multi_compositor *mc,
                                      int64_t target_ns,
                                      struct xrt_eye_positions *out_eye_pos);

/*!
 * Create a Vulkan display processor through the plug-in factory. On Android
 * the call is marshalled onto the service main thread (the vendor DP's async
 * init needs a pumped Looper, #510 M2) with a 2 s bound (#1007): on timeout the
 * factory is abandoned and XRT_TIMEOUT returned. Elsewhere it runs inline.
 * Shared by the per-session DP and the shared-surface DP.
 *
 * @ingroup comp_multi
 */
xrt_result_t
multi_dp_factory_create(xrt_dp_factory_vk_fn_t factory,
                        void *vk_bundle,
                        void *vk_cmd_pool,
                        void *window_handle,
                        int32_t target_format,
                        struct xrt_display_processor **out_xdp);

/*!
 * Get window metrics for adaptive FOV and eye position adjustment.
 *
 * Vendor-neutral: prefers SR SDK path when available (precise display
 * screen position from SR::Display), falls back to generic Win32 path
 * using MonitorFromWindow + xrt_system_compositor_info fields.
 *
 * @param mc The multi_compositor (must have per-session rendering initialized)
 * @param[out] out_metrics Pointer to receive the window metrics.
 * @return true if valid metrics are available, false otherwise.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
bool
multi_compositor_get_window_metrics(struct multi_compositor *mc, struct xrt_window_metrics *out_metrics);

/*!
 * Read this session's cached window rect on the panel (ADR-036 D6, #1033/#1034).
 *
 * Android only: the rect the client last published over `IMonado.updateWindowRect`,
 * in physical screen pixels of the CURRENT rotation (y down, window origin
 * inclusive of any caption), plus the panel extent in that same rotation. This is
 * the geometry channel the per-window Kooima rebase consumes
 * (`ipc_try_get_oop_view_poses`), the same value the DP gets via
 * `set_window_screen_rect`.
 *
 * @return false until the first rect arrives, or when the panel extent is unknown
 *         — the caller then keeps today's display-scoped behaviour.
 *
 * @ingroup comp_multi
 */
bool
multi_compositor_get_window_screen_rect(struct multi_compositor *mc,
                                        int32_t *out_x,
                                        int32_t *out_y,
                                        uint32_t *out_w,
                                        uint32_t *out_h,
                                        uint32_t *out_disp_w,
                                        uint32_t *out_disp_h);

/*!
 * Request display mode switch (2D/3D).
 *
 * Uses display processor vtable when available, falls back to
 * generic device property output mode switching.
 *
 * @param mc The multi_compositor (must have per-session rendering initialized)
 * @param enable_3d true to switch to 3D mode, false for 2D mode.
 * @return true on success.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
bool
multi_compositor_request_display_mode(struct multi_compositor *mc, bool enable_3d);

/*!
 * Record the active CONTENT rendering mode — the atlas recipe (ADR-028, #553).
 * Pure state, no DP side effects: the hardware 2D/3D state keeps its own
 * channel (@ref multi_compositor_request_display_mode). Called from the IPC
 * server handler with the grid already resolved against the server's head
 * device (the per-client mc has no xsysd out-of-process).
 *
 * @param mc           The multi_compositor.
 * @param mode_index   Active rendering mode index.
 * @param tile_columns The mode's atlas tile columns.
 * @param tile_rows    The mode's atlas tile rows.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_set_rendering_mode(struct multi_compositor *mc,
                                    uint32_t mode_index,
                                    uint32_t tile_columns,
                                    uint32_t tile_rows);

/*!
 * A client asked for a rendering mode over IPC
 * (xrRequestDisplayRenderingModeDXR in a service-mode session, which decides
 * nothing locally and waits for the service's answer). Records the mode as
 * @ref multi_compositor_set_rendering_mode does and, when it differs from the
 * client's previous one, moves the hardware 2D/3D state to the mode's and
 * tells the client with XRT_SESSION_EVENT_RENDERING_MODE_CHANGE. The first
 * request of a client (the xrBeginSession seed) is recorded only.
 *
 * Not for the render thread's per-frame sync from the head device: that one
 * calls @ref multi_compositor_set_rendering_mode.
 *
 * @param hardware_3d The mode's hardware_display_3d.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_client_request_rendering_mode(
    struct multi_compositor *mc, uint32_t mode_index, uint32_t tile_columns, uint32_t tile_rows, bool hardware_3d);

/*!
 * Select the eye-tracking control mode (MANAGED=0 / MANUAL=1) on the
 * out-of-process display processor — the policy counterpart to @ref
 * multi_compositor_request_display_mode. No-op if the DP doesn't react.
 *
 * @param mc   The multi_compositor (must have per-session rendering initialized)
 * @param mode 0 = MANAGED, 1 = MANUAL.
 *
 * @ingroup comp_multi
 * @private @memberof multi_compositor
 */
void
multi_compositor_set_eye_tracking_mode(struct multi_compositor *mc, uint32_t mode);

#if defined(COMP_MULTI_SHARED_SURFACE) && defined(XRT_OS_LINUX_DESKTOP)
/*!
 * @name Display status reads (ADR-051 D3) — desktop-Linux service
 *
 * Read-only views the IPC server's status snapshot gathers on a DIAG
 * consumer's thread. Locking: each takes ONLY
 * multi_system_compositor::list_and_timing_lock, copies plain fields out and
 * releases it — no render lock, no GPU wait, no vendor call under it. The
 * workspace placement (comp_multi_workspace_load_window_px_rect /
 * _is_window_hidden, pointer-keyed, their own leaf lock) is read after it is
 * released, never nested. The one vendor call
 * (@ref multi_compositor_status_get_shared_dp's eye / backend query) runs
 * after the lock is released, on `shared_dp`, which lives until the system
 * compositor is destroyed (the same lock-free trade
 * multi_compositor_get_predicted_eye_positions makes for it). A per-client
 * weave DP is never called from here: comp_multi_weave_fini() tears it down
 * before the client leaves `clients[]`.
 * @{
 */

//! One client of the desktop-Linux service, as the status snapshot sees it.
struct multi_compositor_status_client
{
	//! Composited into the shared spatial surface (a projection-layer client);
	//! false for an XR_DXR_weave present-owner (it presents its own window).
	bool shared_surface;
	//! In the shared surface's composite: a delivered projection layer, not minimized.
	bool in_composite;
	//! Views of the delivered projection layer (0 = nothing delivered).
	uint32_t view_count;
	//! XR_DXR_weave present-owner: bound a window or brought up a weave DP.
	bool weave_owner;
	//! A display processor weaves this client (the shared DP, or its weave DP).
	bool has_dp;
	//! ...and its content is woven 3D (not hardware-2D / mono).
	bool woven;
	//! The window rect, desktop-absolute device pixels (+ metres when the panel size is known).
	struct xrt_window_metrics window;
};

//! The shared surface's display processor (the one the service presents with).
struct multi_compositor_status_shared_dp
{
	bool present;           //!< shared_dp exists (created lazily with the surface).
	bool eyes_answered;     //!< get_predicted_eye_positions returned true.
	bool is_tracking;       //!< ...and reports a tracked viewer.
	bool backend_known;     //!< The DP exposes get_backend_state.
	uint32_t backend_state; //!< XRT_DP_BACKEND_STATE_* (valid iff @ref backend_known).
	bool hardware_3d;       //!< The lens state last applied to it is 3D.
	int32_t panel_left;     //!< The panel the surface covers, desktop-absolute px.
	int32_t panel_top;      //!< ...
	uint32_t panel_width;   //!< ...
	uint32_t panel_height;  //!< ...
};

/*!
 * Fill @p out for client compositor @p xc of system compositor @p xsysc.
 * @p xc is matched by pointer identity against `msc->clients[]` under
 * list_and_timing_lock and dereferenced only while found there.
 *
 * @return false when @p xsysc is not a comp_multi system or @p xc is not (or
 *         no longer) one of its clients.
 * @ingroup comp_multi
 */
bool
multi_compositor_status_get_client(struct xrt_system_compositor *xsysc,
                                   const struct xrt_compositor *xc,
                                   struct multi_compositor_status_client *out);

/*!
 * Fill @p out with the shared surface's DP state. False when @p xsysc is not
 * a comp_multi system; `out->present` is false while no shared DP exists.
 * @ingroup comp_multi
 */
bool
multi_compositor_status_get_shared_dp(struct xrt_system_compositor *xsysc,
                                      struct multi_compositor_status_shared_dp *out);

/*! @} */
#endif // COMP_MULTI_SHARED_SURFACE && XRT_OS_LINUX_DESKTOP

#if defined(XRT_OS_LINUX_DESKTOP) || defined(XRT_OS_MACOS)
/*!
 * #2218 item 6: copy the system's screen list + registry into @p out_list /
 * @p out_info when its generation differs from @p have_generation. Returns the
 * current generation (0 = never set: nothing copied); the copies are written
 * only when it differs from @p have_generation. Takes the weave_screens leaf
 * lock only.
 *
 * @ingroup comp_multi
 */
uint64_t
multi_system_weave_screens_snapshot(struct multi_system_compositor *msc,
                                    uint64_t have_generation,
                                    struct xrt_screen_list *out_list,
                                    struct xrt_system_compositor_info *out_info);
#endif


#ifdef __cplusplus
}
#endif
