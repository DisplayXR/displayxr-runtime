// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan presentation target (Win32 surface + VkSwapchainKHR).
 * @author David Fattal
 * @ingroup comp_vk_native
 */

#pragma once

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_vulkan_includes.h"

#include <stdint.h>
#include <stdbool.h>

// Forward declarations
struct comp_vk_native_target;
struct comp_vk_native_compositor;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Create a Vulkan presentation target (Win32 surface + swapchain).
 *
 * @param c The Vulkan native compositor.
 * @param hwnd The window handle to present to.
 * @param width Preferred width.
 * @param height Preferred height.
 * @param transparent_background If true, request VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR
 *        on the swapchain (falls back to INHERIT, then OPAQUE if neither is supported).
 * @param out_target Pointer to receive the created target.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_create(struct comp_vk_native_compositor *c,
                              void *hwnd,
                              bool is_wayland,
                              uint32_t width,
                              uint32_t height,
                              bool transparent_background,
                              struct comp_vk_native_target **out_target);

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * Whether the compositor's (the app's) VkInstance can create an XCB surface.
 * False when VK_KHR_xcb_surface is not enabled on it — the target then falls
 * back to an Xlib surface over the same X11 window (#2322).
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_target_instance_has_xcb_surface(struct comp_vk_native_compositor *c);
#endif

/*!
 * Create a target from an already-built VkSurfaceKHR (direct-scanout path,
 * ST-5539). The window backend owns the surface — the target borrows it and
 * never destroys it. Skips per-platform surface creation; reuses the shared
 * semaphore + swapchain setup. Dimensions are the connector's fixed scanout
 * mode (no resize).
 *
 * @param c          The Vulkan native compositor.
 * @param surface    A valid display-plane VkSurfaceKHR owned by the caller.
 * @param width      Scanout width in pixels.
 * @param height     Scanout height in pixels.
 * @param out_target Pointer to receive the created target.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_create_from_surface(struct comp_vk_native_compositor *c,
                                          VkSurfaceKHR surface,
                                          uint32_t width,
                                          uint32_t height,
                                          struct comp_vk_native_target **out_target);

/*!
 * Destroy a Vulkan presentation target.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_target_destroy(struct comp_vk_native_target **target_ptr);

/*!
 * #902: the MEASURED panel refresh period in ns, or 0 when unavailable.
 *
 * Fed from VK_GOOGLE_display_timing where the driver offers it. Returns 0
 * unless the grid holds both a measured period and a fresh phase anchor — and
 * a 0 means "keep your existing behaviour", never "substitute a default". The
 * open-loop guess this replaces is exactly what a caller-side fallback would
 * reintroduce.
 *
 * Relevant because the panel is variable-refresh: measured on the NP02J
 * switching 59.86 <-> 119.71 Hz within a single session, with no swapchain
 * recreate, while the repaint loop paced a hardcoded 60.
 */
uint64_t
comp_vk_native_target_vblank_period_ns(struct comp_vk_native_target *target);

/*!
 * #206: the MEASURED weave->scanout residual in ns, 0 if unknown.
 *
 * The quantity a vendor eye predictor needs — how far past the weave its pose
 * should be valid. Measured by correlating our presentID with the driver's
 * reported actualPresentTime, so it includes queueing rather than assuming the
 * frame lands on the next vblank (measured 2.5-3.4 periods, not 1).
 */
uint64_t
comp_vk_native_target_weave_to_scanout_ns(struct comp_vk_native_target *target);

/*!
 * #206: the FORWARD weave->scanout horizon of the weave about to run — the
 * vsync it is predicted to hit (comp_weave_present_feedback.h grid predictor,
 * learned from this target's own present times: VK_EXT_present_timing when
 * live, else wp_presentation), minus now. Call once per weave, right before
 * the DP's set_predicted_scanout; the statement is recorded at the next
 * counted present and scored when its present time returns.
 *
 * 0 = no prediction yet (or DXR_WEAVE_PRESENT_FEEDBACK=0, or not desktop
 * Linux): the caller publishes the measured residual instead.
 */
uint64_t
comp_vk_native_target_forward_scanout_ns(struct comp_vk_native_target *target);

/*!
 * Acquire the next swapchain image for rendering.
 *
 * @param target The target.
 * @param out_index Index of the acquired image.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_acquire(struct comp_vk_native_target *target, uint32_t *out_index, VkQueue queue, bool is_repaint);

/*!
 * #2095 / ADR-055: @ref comp_vk_native_target_acquire for a caller that joins
 * the acquire to a GPU semaphore chain instead of a host wait.
 *
 * With @p acquire_sem == VK_NULL_HANDLE this is exactly
 * comp_vk_native_target_acquire: the target's own semaphore is signalled and
 * CONSUMED here by a dummy submit + vkQueueWaitIdle, so the image is usable
 * on return. With a caller-owned @p acquire_sem, vkAcquireNextImageKHR
 * signals THAT semaphore and nothing here waits it — the caller's first batch
 * that touches the image must wait it on the GPU, and the caller owns the
 * semaphore's reuse rule (binary: one signal, one wait, then a fence proves
 * the wait retired). @p out_acquire_sem_signalled (may be NULL) reports
 * whether the call actually enqueued a signal on @p acquire_sem: false when
 * a held, never-presented image was handed out instead (no acquire ran) or
 * on failure, so the caller never waits a semaphore nothing will signal.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_acquire_ex(struct comp_vk_native_target *target,
                                 uint32_t *out_index,
                                 VkQueue queue,
                                 bool is_repaint,
                                 VkSemaphore acquire_sem,
                                 bool *out_acquire_sem_signalled);

/*!
 * #2095: consume a pending signal on a caller-owned acquire semaphore that
 * nothing will wait on the GPU (the caller left its chain before the batch
 * that waited it was submitted), the way the host-wait acquire always
 * consumed the target's own: a dummy submit that waits it, then
 * vkQueueWaitIdle(@p queue). After it the semaphore is unsignalled with no
 * pending operations and the image is usable from the host's point of view.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_target_consume_acquire_signal(struct comp_vk_native_target *target, VkQueue queue, VkSemaphore sem);

/*!
 * Number of images in the current target image set (0 before the first
 * create). #2095: bounds the in-process weave-sync ring.
 *
 * @ingroup comp_vk_native
 */
uint32_t
comp_vk_native_target_get_image_count(struct comp_vk_native_target *target);

/*!
 * Present the rendered image.
 *
 * @param target  The target.
 * @param queue   Queue to present on.
 * @param counted Whether this frame should be MEASURED as well as presented.
 *                Pass false only for a #1394 recycle: a frame the display
 *                processor dropped is still presented, because that is the only
 *                way to hand its acquired swapchain image back, but it never
 *                became pixels — so it must not enter the frame witness, be
 *                tagged with a present id, occupy a residual_ring slot (which
 *                is what @ref comp_vk_native_target_weave_to_scanout_ns derives
 *                the #206 horizon from), or anchor the #902 vblank grid.
 *                Every ordinary present passes true.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_present(struct comp_vk_native_target *target, VkQueue queue, bool counted);

/*!
 * #2095 / ADR-055: @ref comp_vk_native_target_present with a GPU wait.
 *
 * @p wait_sem != VK_NULL_HANDLE makes vkQueuePresentKHR wait that semaphore
 * (the caller's final batch signals it after the COLOR→PRESENT transition),
 * which is what lets the caller present WITHOUT a host wait for its own GPU
 * work. VK_NULL_HANDLE is the pre-existing behaviour: no wait, the caller has
 * already drained. On the Windows DComp bridge the semaphore is ignored (that
 * path never reaches WSI); callers only chain on WSI presents.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_present_ex(struct comp_vk_native_target *target,
                                 VkQueue queue,
                                 bool counted,
                                 VkSemaphore wait_sem);

/*!
 * Weave-latency harness (DXR_WEAVE_LATENCY_CSV): timestamp the moment the
 * weave is recorded for the current frame. No-op when the harness is off.
 */
void
comp_vk_native_target_weave_mark(struct comp_vk_native_target *target, bool mode_3d);

/*!
 * #868: repaint counterpart of @ref comp_vk_native_target_weave_mark.
 *
 * Stamps only what the weave→scanout harness needs, staying out of the #867
 * frame-cost EMA, the wait_frame→weave lookahead and the residual handed to
 * the display processor. A repaint is not an app frame, and letting one into
 * those averages corrupts the eye-prediction horizon — measured on D3D11,
 * where it dropped the residual's agreement with reality from 93% to 2%.
 */
void
comp_vk_native_target_weave_mark_repaint(struct comp_vk_native_target *target, bool mode_3d);

/*!
 * Keep an ACQUIRED swapchain image that will not be presented, and hand it out
 * again on the next @ref comp_vk_native_target_acquire.
 *
 * Vulkan returns an acquired image to the presentation engine only through a
 * present. A frame that acquires and then decides not to present (a fill whose
 * fence-park lost the race to a fresher app frame, #1748) would otherwise leak
 * that image for the life of the swapchain; enough leaks and every later
 * acquire blocks forever — the app hangs in vkAcquireNextImageKHR with the
 * compositor lock held. Holding it instead costs nothing: the next frame
 * renders into it. Dropped automatically when the image set is recreated.
 */
void
comp_vk_native_target_hold_unpresented(struct comp_vk_native_target *target, uint32_t index);

/*!
 * Make @p index the image the next @ref comp_vk_native_target_present presents.
 * For a caller that released the compositor lock between its acquire and its
 * present (the fill fence-park), during which another frame may have acquired
 * and presented its own image.
 */
void
comp_vk_native_target_set_current_index(struct comp_vk_native_target *target, uint32_t index);

/*!
 * #868: pace a repaint to the panel. Runs WITHOUT the compositor lock.
 *
 * Waits on scanout only, never on a frame-latency/acquire token: those are
 * semaphores, and a non-presenting thread consuming one starves the app's own
 * frame loop (measured on D3D12: 31.9 -> 16.9 fps with essentially zero
 * repaints issued).
 */
void
comp_vk_native_target_repaint_pace(struct comp_vk_native_target *target);

/*!
 * Measured weave→scanout residual of the last completed frame in ns (0 =
 * unknown), from the present_wait pacing loop. Feeds the DP's
 * set_frame_timing control loop.
 */
uint64_t
comp_vk_native_target_get_measured_weave_ns(struct comp_vk_native_target *target);

/*!
 * Note that xrWaitFrame just returned, so the span to this frame's weave can
 * be measured (#867).
 */
void
comp_vk_native_target_mark_wait_frame(struct comp_vk_native_target *target);

/*!
 * #867: the predicted display time the compositor just returned from
 * xrWaitFrame (after its forward clamp), so the target can score it against
 * the time that frame really lights. Desktop Linux only; a no-op elsewhere.
 */
void
comp_vk_native_target_note_predicted_display(struct comp_vk_native_target *target, int64_t display_ns);

/*!
 * The compositor saw the surface change under the swapchain (a 1:1 / NOT_1TO1
 * transition, new surface geometry): desktop-Linux feedback pacing settles for
 * a second before judging slips again. Consumed on the next weave. A no-op
 * elsewhere.
 */
void
comp_vk_native_target_note_surface_change(struct comp_vk_native_target *target);

/*!
 * Seed the panel period used by the #867 lookahead estimate.
 */
void
comp_vk_native_target_set_display_period(struct comp_vk_native_target *target, uint64_t period_ns);

/*!
 * The present origin just changed (window drag) — clamp the paced bridge
 * queue shallow while motion is recent so the weave phase stays snapped to
 * the window position (#912 drag-shallow). No-op off Windows.
 */
void
comp_vk_native_target_note_origin_motion(struct comp_vk_native_target *target);

/*!
 * App-visible wait_frame->scanout lookahead in ns from measured frame cost +
 * measured weave->scanout residual (#867). 0 when unmeasured.
 */
uint64_t
comp_vk_native_target_get_predicted_lookahead_ns(struct comp_vk_native_target *target);

/*!
 * Get target dimensions.
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_target_get_dimensions(struct comp_vk_native_target *target,
                                      uint32_t *out_width,
                                      uint32_t *out_height);

/*!
 * Get the current swapchain image and image view for direct rendering.
 *
 * @param target The target.
 * @param out_image VkImage of the current swapchain image (as uint64_t).
 * @param out_view VkImageView of the current swapchain image (as uint64_t).
 *
 * @ingroup comp_vk_native
 */
void
comp_vk_native_target_get_current_image(struct comp_vk_native_target *target,
                                         uint64_t *out_image,
                                         uint64_t *out_view);

/*!
 * Get the target swapchain image format.
 *
 * @ingroup comp_vk_native
 */
VkFormat
comp_vk_native_target_get_format(struct comp_vk_native_target *target);

/*!
 * True when the current target images (and their views) can be SAMPLED: the
 * WSI swapchain was created with VK_IMAGE_USAGE_SAMPLED_BIT (only when
 * DXR_VK_ZONES_COPY_TO_DRAW is on and the surface supports it), or the
 * images are the DComp bridge's imported ring (always sampled). The Local2D
 * composite then snapshots the weave target with a draw instead of a copy.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_target_images_sampled(struct comp_vk_native_target *target);

/*!
 * True once the target's readback submits (Windows DComp bridge, CPU-readback
 * route) have failed often enough in a row that the Vulkan device is treated
 * as lost (comp_vk_native_lost_latch.h). Never goes back to false; always
 * false where that route does not exist. Safe to read from any thread.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_target_is_device_lost(struct comp_vk_native_target *target);

/*!
 * #2708 — true when the present carries per-pixel alpha to the window
 * system: a transparent compositeAlpha was granted, or the Windows DComp
 * bridge (either route) presents through its PREMULTIPLIED swapchain. False
 * when a transparent request fell back to an OPAQUE swapchain — the
 * compositor then composites as for an opaque present (the Local2D/zones
 * blend flattens instead of emitting alpha nobody blends). Only meaningful
 * on a transparent session; always true off Windows, where that fallback is
 * not acted on.
 *
 * @ingroup comp_vk_native
 */
bool
comp_vk_native_target_presents_alpha(struct comp_vk_native_target *target);

/*!
 * Get the target's image-set generation (#602). Bumped each time the target
 * image set is (re)created — the compositor forwards it to the display
 * processor so caches keyed by the target VkImage handle can be invalidated
 * across a swapchain/DComp-bridge rebuild (Vulkan recycles freed handles).
 *
 * @ingroup comp_vk_native
 */
uint32_t
comp_vk_native_target_get_generation(struct comp_vk_native_target *target);

/*!
 * Resize the target swapchain.
 *
 * @param target The target.
 * @param width New width.
 * @param height New height.
 *
 * @return XRT_SUCCESS on success, error code otherwise.
 *
 * @ingroup comp_vk_native
 */
xrt_result_t
comp_vk_native_target_resize(struct comp_vk_native_target *target,
                               uint32_t width,
                               uint32_t height);

/*!
 * Outcome of re-syncing the target against the current Android output surface.
 * @ingroup comp_vk_native
 */
enum comp_vk_native_target_surface_state
{
	//! Surface unchanged and live — safe to acquire/present.
	COMP_VK_NATIVE_TARGET_SURFACE_READY = 0,
	//! No live surface (backgrounded) — the swapchain + VkSurfaceKHR were torn
	//! down; the caller must skip acquire/present this frame.
	COMP_VK_NATIVE_TARGET_SURFACE_LOST,
	//! A new surface arrived (resume) — VkSurfaceKHR + swapchain were rebuilt;
	//! safe to acquire/present.
	COMP_VK_NATIVE_TARGET_SURFACE_RECREATED,
};

/*!
 * Android only: re-sync the target's VkSurfaceKHR + swapchain against the
 * ANativeWindow currently published by aux_android (which the SurfaceView
 * destroy/recreate callbacks drive). Called once per frame before acquire.
 *
 * On surface loss it idles the GPU and destroys the swapchain + VkSurfaceKHR so
 * the compositor never blocks acquiring/presenting on a dead window; on a new
 * surface it rebuilds both. A no-op (returns READY) on non-Android. #507
 *
 * @ingroup comp_vk_native
 */
enum comp_vk_native_target_surface_state
comp_vk_native_target_sync_surface(struct comp_vk_native_target *target);

#ifdef XRT_OS_ANDROID
struct vk_bundle;

/*!
 * #1905 (Android only): vkQueueSubmit, retried ONCE after 1 ms if it returns
 * VK_ERROR_INITIALIZATION_FAILED (-3). Any other result — and a second -3 — is
 * returned unchanged, so the caller's existing failure path still runs.
 *
 * MITIGATION, not the fix. On Adreno every submit in the process lands on one
 * GSL context; the app's own vkQueueSubmit (which the runtime cannot
 * serialise) racing a runtime submit on another queue corrupts the context
 * timestamp (`gsl_context_base_next_timestamp: next client ts N must be
 * greater than current ts N`), and the NEXT submit returns -3 even though
 * nothing about it is wrong. A failed submit leaves its command buffers,
 * semaphores and fence untouched (Vulkan spec, vkQueueSubmit), so the SAME
 * submit info is safe to resubmit. The structural fix is to serialise every
 * submit in the process (a queue-lock layer, or a second VkDevice for the
 * runtime) — tracked on #1905.
 *
 * Logs the first retry and every 100th after it (WARN, with @p site), never
 * per frame.
 */
VkResult
comp_vk_native_queue_submit_retry(
    struct vk_bundle *vk, VkQueue queue, const VkSubmitInfo *submit, VkFence fence, const char *site);
#endif

#ifdef __cplusplus
}
#endif
