// Copyright 2019-2020, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Target Vulkan swapchain code header.
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_main
 */

#pragma once

#include "vk/vk_helpers.h"

#include "main/comp_target.h"


#ifdef __cplusplus
extern "C" {
#endif


/*
 *
 * Structs.
 *
 */

struct u_pacing_compositor;

/*!
 * Wraps and manage VkSwapchainKHR and VkSurfaceKHR, used by @ref comp code.
 *
 * @ingroup comp_main
 */
struct comp_target_swapchain
{
	//! Base target.
	struct comp_target base;

	//! Compositor frame pacing helper
	struct u_pacing_compositor *upc;

	//! If we should use display timing.
	enum comp_target_display_timing_usage timing_usage;

	//! Also works as a frame index.
	int64_t current_frame_id;

	struct
	{
		/*!
		 * Should we ignore the compositor's preferred extents. Some
		 * targets, like the direct mode ones, requires a particular
		 * set of dimensions.
		 */
		bool compositor_extent;

		/*!
		 * The extents that a sub-class wants us to use,
		 * see @p ignore_compositor_extent above.
		 */
		VkExtent2D extent;
	} override;

#ifdef XRT_OS_ANDROID
	/*!
	 * Android live-rotation extent-change debounce (#510). The startup
	 * inset-settle flaps the surface extent (e.g. 2560x1600 -> 1540 -> 1600)
	 * over ~1.5 s; recreating the swapchain on every flap stalls the Android
	 * BufferQueue (acquire blocks) / frame pacing. A real orientation change
	 * (landscape<->portrait) flips which dimension is larger and is honored
	 * immediately; a same-orientation resize (inset) is only honored after it
	 * persists past @ref same_orient_debounce_ns. See
	 * comp_target_swapchain_acquire_next_image.
	 */
	struct
	{
		uint32_t width;
		uint32_t height;
		int64_t since_ns;
	} pending_extent;

	/*!
	 * #1074: last DISPLAY orientation seen (1 landscape / 0 portrait / -1
	 * unknown), taken from the panel extent that rides along with the window
	 * rect (#1034). A device rotation swaps it; a window resize never does,
	 * which is exactly the distinction the extent alone cannot make.
	 */
	int last_display_landscape;

	/*!
	 * Surface lifecycle tracking for the out-of-process present target
	 * (#528, mirrors the in-process comp_vk_native_target sync #507). The
	 * client forwards surfaceDestroyed/new-surface events over binder into
	 * android_globals' versioned window state; the per-acquire sync
	 * (comp_target_swapchain_acquire_next_image) follows the generation:
	 * tears the VkSwapchainKHR + VkSurfaceKHR down on loss, rebuilds from
	 * the new ANativeWindow on resume.
	 */
	struct
	{
		//! Published ANativeWindow the surface was built from; we own one ref.
		struct _ANativeWindow *window;
		//! android_globals generation the current surface matches.
		uint64_t generation;
		//! True while torn down (no live output surface); presents paused.
		bool lost;
		//! An OUT_OF_DATE was already returned for a missing swapchain.
		bool recreate_requested;
		//! Throttle for the while-lost skip log.
		int64_t last_skip_log_ns;
	} android_surface;
#endif

	/*!
	 * #206 on the out-of-process per-session route: the weave start stamped for
	 * each presentID, and the last weave->scanout residual measured from it
	 * (VK_GOOGLE_display_timing's actualPresentTime - that stamp). See
	 * comp_target_swapchain_mark_weave_start().
	 */
	struct
	{
		struct
		{
			uint32_t present_id;
			uint64_t start_ns;
			uint64_t seq;       //!< this present's ordinal (presents queued before it + 1)
			uint64_t target_ns; //!< the scan-out predicted for it, 0 = none
		} ring[16];
		uint64_t residual_ns;    //!< last measured, 0 = none
		uint64_t residual_at_ns; //!< when it was measured (os_monotonic)
		uint64_t samples;        //!< measurements so far
		int64_t margin_ns;       //!< presentMargin of the last past present, -1 = none

		/*
		 * The panel's vsync grid, from display timing: the newest past
		 * present's actualPresentTime (and its ordinal), the refresh period,
		 * and the floor = weave start -> scan-out of a present that made its
		 * vsync with no time to spare (residual - presentMargin, smoothed).
		 * See comp_target_swapchain_predict_scanout_ns().
		 */
		uint64_t presents;        //!< presents queued on this swapchain so far
		uint64_t anchor_ns;       //!< actualPresentTime of the newest past present, 0 = none
		uint64_t anchor_seq;      //!< its ordinal
		uint64_t anchor_at_ns;    //!< when it was read (os_monotonic)
		uint64_t period_ns;       //!< refresh period, 0 = unknown
		uint64_t floor_ns;        //!< smoothed residual - presentMargin, 0 = none
		int64_t grid_margin_ns;   //!< presentMargin of the newest past present
		uint64_t grid_margin_seq; //!< counts margin samples
		uint64_t last_target_ns;  //!< the last predicted scan-out
		uint64_t raw_floor_ns;    //!< the newest residual - presentMargin, unsmoothed
		bool backlog;             //!< the newest past present waited a period or more in the queue
		uint32_t backlog_run;     //!< consecutive predictions made behind such a queue
		//! Predictions checked against the actualPresentTime that came back.
		struct
		{
			uint64_t exact, late, early;
		} check;
	} weave_scanout;

	struct
	{
		VkSwapchainKHR handle;
	} swapchain;

	struct
	{
		VkSurfaceKHR handle;
		VkSurfaceFormatKHR format;
#ifdef VK_EXT_display_surface_counter
		VkSurfaceCounterFlagsEXT surface_counter_flags;
#endif
	} surface;

	struct
	{
		VkFormat color_format;
		VkColorSpaceKHR color_space;
	} preferred;

	//! Present mode that the system must support.
	VkPresentModeKHR present_mode;

	//! The current display used for direct mode, VK_NULL_HANDLE else.
	VkDisplayKHR display;

	struct
	{
		//! Must only be accessed from main compositor thread.
		bool has_started;

		//! Protected by event_thread lock.
		bool should_wait;

		//! Protected by event_thread lock.
		uint64_t last_vblank_ns;

		//! Thread waiting on vblank_event_fence (first pixel out).
		struct os_thread_helper event_thread;
	} vblank;

	/*!
	 * We print swapchain info as INFO the first time we create a
	 * VkSWapchain, this keeps track if we have done it.
	 */
	bool has_logged_info;

	bool has_logged_vblank_info;
};


/*
 *
 * Functions.
 *
 */

/*!
 * @brief Pre Vulkan initialisation, sets function pointers.
 *
 * Call from the creation function for your "subclass", after allocating.
 *
 * Initializes these function pointers, all other methods of @ref comp_target are the responsibility of the caller (the
 * "subclass"):
 *
 * - comp_target::check_ready
 * - comp_target::create_images
 * - comp_target::has_images
 * - comp_target::acquire
 * - comp_target::present
 * - comp_target::calc_frame_pacing
 * - comp_target::mark_timing_point
 * - comp_target::update_timings
 *
 * Also sets comp_target_swapchain::timing_usage to the provided value.
 *
 * @protected @memberof comp_target_swapchain
 *
 * @ingroup comp_main
 */
void
comp_target_swapchain_init_and_set_fnptrs(struct comp_target_swapchain *cts,
                                          enum comp_target_display_timing_usage timing_usage);

/*!
 * Set that any size from the compositor should be ignored and that given size
 * must be used for the @p VkSwapchain the helper code creates.
 *
 * @protected @memberof comp_target_swapchain
 *
 * @ingroup comp_main
 */
void
comp_target_swapchain_override_extents(struct comp_target_swapchain *cts, VkExtent2D extent);

/*!
 * Free all managed resources on the given @ref comp_target_swapchain,
 * does not free the struct itself.
 *
 * @protected @memberof comp_target_swapchain
 *
 * @ingroup comp_main
 */
void
comp_target_swapchain_cleanup(struct comp_target_swapchain *cts);


/*!
 * #206 (per-session route): stamp the start of the weave of the frame that
 * will be presented next (the current frame id is the presentID). Call right
 * before the display processor weaves, after the image was acquired.
 *
 * @ingroup comp_main
 */
void
comp_target_swapchain_mark_weave_start(struct comp_target *ct, uint64_t weave_start_ns);

/*!
 * #206 (per-session route): the last MEASURED weave->scanout residual in ns
 * (actualPresentTime of a past present minus the weave start stamped for it),
 * or 0 when there is none younger than @p max_age_ns: no display timing on this
 * device, nothing presented yet, or presents stopped. Unsmoothed, like the
 * in-process route's (comp_vk_native_target_weave_to_scanout_ns).
 *
 * @ingroup comp_main
 */
uint64_t
comp_target_swapchain_get_weave_to_scanout_ns(struct comp_target *ct, uint64_t now_ns, uint64_t max_age_ns);

/*!
 * #206 (per-session route): number of residuals measured so far.
 *
 * @ingroup comp_main
 */
uint64_t
comp_target_swapchain_get_weave_to_scanout_samples(struct comp_target *ct);

/*!
 * The presentMargin display timing reported for the newest past present (how
 * much later that present could have been queued and still made its vblank),
 * or -1 when none arrived since the last call.
 *
 * @ingroup comp_main
 */
int64_t
comp_target_swapchain_get_last_present_margin_ns(struct comp_target *ct);

/*!
 * The scan-out (actualPresentTime) the present of the current frame will get,
 * for a weave that starts at @p weave_start_ns, as an absolute os_monotonic
 * time ON THE PANEL'S VSYNC GRID; 0 = unknown (no display timing yet, or none
 * in the last @p max_age_ns). Also stamps the weave start like
 * comp_target_swapchain_mark_weave_start().
 *
 * The grid is the newest past present's actualPresentTime plus whole refresh
 * periods. The vsync this present gets is the first one a weave starting now
 * can make: the first grid point at or after weave start + floor, floor being
 * what a present that just made its vsync took (measured residual -
 * presentMargin). While the present queue is backed up (the newest past
 * present itself reached the glass a period or more after it could have), it
 * is instead one period per present queued since that one, when later: each
 * waits its turn.
 *
 * So targets are a whole number of periods apart. Two weaves get the SAME
 * vsync only when the first was late for its own and both became due
 * together: the compositor then shows the newer and drops the older (measured
 * on Android 13: the frame after a late one arrives a period earlier than a
 * strict FIFO would have it). Every prediction is checked against the
 * actualPresentTime that comes back (comp_target_swapchain_get_scanout_check()).
 *
 * @ingroup comp_main
 */
uint64_t
comp_target_swapchain_predict_scanout_ns(struct comp_target *ct, uint64_t weave_start_ns, uint64_t max_age_ns);

/*!
 * The panel's vsync grid as display timing reports it: the newest past
 * present's actualPresentTime, the refresh period, and the newest
 * presentMargin with a counter that moves when a new one arrived. False while
 * there is none younger than @p max_age_ns.
 *
 * @ingroup comp_main
 */
bool
comp_target_swapchain_get_vsync_grid(struct comp_target *ct,
                                     uint64_t now_ns,
                                     uint64_t max_age_ns,
                                     uint64_t *out_anchor_ns,
                                     uint64_t *out_period_ns,
                                     int64_t *out_margin_ns,
                                     uint64_t *out_margin_seq);

/*!
 * Is the present queue backed up? The number of consecutive weaves predicted
 * behind a queue that display timing showed to be a period or more deep (it
 * stays that deep for good when the loop runs at the panel's rate).
 * @p out_floor_ns: the smoothed weave start -> scan-out time of a present that
 * just makes its vsync, 0 = none; @p out_period_ns: the refresh period. A
 * caller drains the queue by not presenting for one tick.
 *
 * @ingroup comp_main
 */
uint32_t
comp_target_swapchain_get_present_backlog(struct comp_target *ct,
                                          uint64_t *out_floor_ns,
                                          uint64_t *out_raw_floor_ns,
                                          uint64_t *out_period_ns);

/*!
 * A drained tick did not shorten the weave -> scan-out time: what looked like
 * a queued frame is the weave's own cost. Take the newest measurement as the
 * floor.
 *
 * @ingroup comp_main
 */
void
comp_target_swapchain_accept_floor(struct comp_target *ct);

/*!
 * Predicted scan-outs checked so far against their actualPresentTime: within
 * a quarter period (exact), a period or more later than predicted (late),
 * earlier (early). Counters since the swapchain was created.
 *
 * @ingroup comp_main
 */
void
comp_target_swapchain_get_scanout_check(struct comp_target *ct,
                                        uint64_t *out_exact,
                                        uint64_t *out_late,
                                        uint64_t *out_early);


#ifdef __cplusplus
}
#endif
