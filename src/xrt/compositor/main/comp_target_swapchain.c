// Copyright 2019-2021, Collabora, Ltd.
// Copyright 2024-2025, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Target Vulkan swapchain code.
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_main
 */

#include "os/os_threading.h"

#include "util/u_misc.h"
#include "util/u_pacing.h"
#include "util/u_debug.h"
#include "util/u_pretty_print.h"

#include "vk/vk_surface_info.h"

#include "main/comp_compositor.h"
#include "main/comp_target_swapchain.h"

#ifdef XRT_OS_ANDROID
#include "android/android_globals.h"
#include "util/u_time.h"
#include <android/native_window.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <sys/system_properties.h>

//! Absolute difference, unsigned-safe (#1074 resize-vs-flap size test).
static inline uint32_t
absdiff_u32(uint32_t a, uint32_t b)
{
	return a > b ? a - b : b - a;
}
#endif

#include <assert.h>
#include <stdlib.h>

#ifdef XRT_OS_ANDROID
/*!
 * P0 transparency spike (#568): the OOP service has no env block we can set, so
 * a device sysprop is the dev override. `adb shell setprop debug.dxr.transparent 1`
 * makes the present surface alpha-capable so SurfaceFlinger composites the
 * weaved content over the live screen. Layer A will OR this with the real
 * per-session transparent_background flag.
 */
static bool
android_transparent_requested(void)
{
	// #558 per-app: transparency follows overlay mode (an overlay app is see-through;
	// a normal app is opaque) — set per-session by the runtime in android_globals.
	// debug.dxr.transparent stays as a dev force override.
	if (android_globals_get_overlay_mode()) {
		return true;
	}
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.transparent", value) > 0) {
		return value[0] == '1' || value[0] == 't' || value[0] == 'T' || value[0] == 'y' || value[0] == 'Y';
	}
	return false;
}
#endif


/*
 *
 * Vulkan functions.
 *
 */

/*
 * For all direct mode outputs 2 is what we want since we want to run
 * lockstep with the display. Most direct mode swapchains only supports
 * FIFO mode, and since there is no commonly available Vulkan API to
 * wait for a specific VBLANK event, even just the latest, we can set
 * the number of images to two and then acquire immediately after
 * present. Since the old images are being displayed and the new can't
 * be flipped this will block until the flip has gone through. Crude but
 * works well enough on both AMD(Mesa) and Nvidia(Blob).
 *
 * When not in direct mode and display to a composited window we
 * probably want 3, but most compositors on Linux sets the minImageCount
 * to 3 anyways so we get what we want.
 */
#ifdef XRT_OS_ANDROID
// Triple-buffer the Android OOP present chain (#663). On Android this swapchain is
// FIFO (vsync) and the only comp_target_swapchain consumer is the OOP per-session
// present target (comp_window_android): with just 2 images, missing one vblank
// blocks the render thread a full period on acquire (the ~2× vblank stall). A 3rd
// image lets the loop keep a frame in flight. select_image_count() still clamps to
// the surface's reported max, so this is safe where the surface only allows 2.
DEBUG_GET_ONCE_NUM_OPTION(preferred_at_least_image_count, "XRT_COMPOSITOR_PREFERRED_IMAGE_COUNT", 3)
#else
DEBUG_GET_ONCE_NUM_OPTION(preferred_at_least_image_count, "XRT_COMPOSITOR_PREFERRED_IMAGE_COUNT", 2)
#endif
DEBUG_GET_ONCE_BOOL_OPTION(use_present_wait, "XRT_COMPOSITOR_USE_PRESENT_WAIT", false)
/*
 * Android closed-loop pacing (#510). The fake compositor pacer is open-loop on
 * Android (no VK_EXT_display_control / VK_GOOGLE_display_timing), so its present
 * phase grid drifts out of alignment with the real display and the compositor
 * lands just-after vblank every frame → FIFO shows every 2nd vblank = 30 Hz
 * (measured via SurfaceFlinger --latency: steady 33.4 ms on a 60 Hz panel). A
 * surface recreate (minimize/maximize) re-aligns the phase, hence the workaround.
 *
 * When on (default), an AChoreographer thread feeds real vsync timestamps into
 * the pacer via the existing u_pc_update_vblank_from_display_control plumbing —
 * the same closed-loop mechanism direct mode uses — so the present phase tracks
 * the display and the compositor hits 60 Hz at cold start without a swipe. Set
 * debug.xrt.DXR_ANDROID_VSYNC_PACING=0 to fall back to the open-loop behavior.
 */
#ifdef XRT_OS_ANDROID
DEBUG_GET_ONCE_BOOL_OPTION(android_vsync_pacing, "DXR_ANDROID_VSYNC_PACING", true)
#endif

static inline struct vk_bundle *
get_vk(struct comp_target_swapchain *cts)
{
	return &cts->base.c->base.vk;
}

static void
destroy_old(struct comp_target_swapchain *cts, VkSwapchainKHR old)
{
	struct vk_bundle *vk = get_vk(cts);

	if (old != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, old, NULL);
	}
}

static void
destroy_image_views(struct comp_target_swapchain *cts)
{
	if (cts->base.images == NULL) {
		return;
	}

	struct vk_bundle *vk = get_vk(cts);

	for (uint32_t i = 0; i < cts->base.image_count; i++) {
		if (cts->base.images[i].view == VK_NULL_HANDLE) {
			continue;
		}

		vk->vkDestroyImageView(vk->device, cts->base.images[i].view, NULL);
		cts->base.images[i].view = VK_NULL_HANDLE;
	}

	free(cts->base.images);
	cts->base.images = NULL;
}

static void
create_image_views(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);
	uint32_t image_count = 0;
	VkImage *images = NULL;
	VkResult ret;

	// Destroy old images first.
	destroy_image_views(cts);

	ret = vk_enumerate_swapchain_images( //
	    vk,                              // vk_bundle
	    cts->swapchain.handle,           // swapchain
	    &image_count,                    // out_image_count
	    &images);                        // out_images
	VK_CHK_WITH_GOTO(ret, "vk_enumerate_swapchain_images", err);


	/*
	 * Create image views.
	 */

	cts->base.image_count = image_count;
	cts->base.images = U_TYPED_ARRAY_CALLOC(struct comp_target_image, cts->base.image_count);

	VkImageSubresourceRange subresource_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = 1,
	    .baseArrayLayer = 0,
	    .layerCount = 1,
	};

	for (uint32_t i = 0; i < cts->base.image_count; i++) {
		cts->base.images[i].handle = images[i];
		vk_create_view(                 //
		    vk,                         // vk_bundle
		    cts->base.images[i].handle, // image
		    VK_IMAGE_VIEW_TYPE_2D,      // type
		    cts->surface.format.format, // format
		    subresource_range,          // subresource_range
		    &cts->base.images[i].view); // out_view


		VK_NAME_IMAGE_VIEW(vk, cts->base.images[i].view, "comp_target_swapchain image view");
	}

	free(images);

	return;

err:
	cts->base.image_count = 0;
}

static VkExtent2D
select_extent(struct comp_target_swapchain *cts, VkSurfaceCapabilitiesKHR caps, VkExtent2D preferred)
{
	/*
	 * A sub-class wants us to use these extents over the ones the
	 * compositor preferred, this is probably due to the target only
	 * supporting this size so we better respect those wishes.
	 */
	if (cts->override.compositor_extent) {
		preferred.width = cts->override.extent.width;
		preferred.height = cts->override.extent.height;
	}

	// If width (and height) equals the special value 0xFFFFFFFF,
	// the size of the surface will be set by the swapchain
	if (caps.currentExtent.width == (uint32_t)-1) {
		assert(preferred.width > 0 && preferred.height > 0);

		VkExtent2D extent = {
		    .width = preferred.width,
		    .height = preferred.height,
		};
		return extent;
	}

	if (caps.currentExtent.width != preferred.width || //
	    caps.currentExtent.height != preferred.height) {
		COMP_DEBUG(cts->base.c, "Using swap chain extent dimensions %dx%d instead of requested %dx%d.",
		           caps.currentExtent.width,  //
		           caps.currentExtent.height, //
		           preferred.width,           //
		           preferred.height);         //
	}

	return caps.currentExtent;
}

static uint32_t
select_image_count(struct comp_target_swapchain *cts,
                   VkSurfaceCapabilitiesKHR caps,
                   uint32_t preferred_at_least_image_count)
{
	// Min is equals to or greater to what we prefer, pick min then.
	if (caps.minImageCount >= preferred_at_least_image_count) {
		return caps.minImageCount;
	}

	// Any max is good, so pick the one we want.
	if (caps.maxImageCount == 0) {
		return preferred_at_least_image_count;
	}

	// Clamp to max.
	if (caps.maxImageCount < preferred_at_least_image_count) {
		return caps.maxImageCount;
	}

	// More then min less the max, pick what we want.
	return preferred_at_least_image_count;
}

static bool
check_surface_present_mode(struct comp_target_swapchain *cts,
                           const struct vk_surface_info *info,
                           VkPresentModeKHR present_mode)
{
	for (uint32_t i = 0; i < info->present_mode_count; i++) {
		if (info->present_modes[i] == present_mode) {
			return true;
		}
	}

	struct u_pp_sink_stack_only sink;
	u_pp_delegate_t dg = u_pp_sink_stack_only_init(&sink);

	u_pp(dg, "Present mode %s not supported, available:", vk_present_mode_string(present_mode));
	for (uint32_t i = 0; i < info->present_mode_count; i++) {
		u_pp(dg, "\n\t%s", vk_present_mode_string(info->present_modes[i]));
	}

	COMP_ERROR(cts->base.c, "%s", sink.buffer);

	return false;
}

static bool
pick_first_matching_surface_format(const struct comp_target_create_images_info *create_info,
                                   VkSurfaceFormatKHR *surface_formats,
                                   uint32_t surface_format_count,
                                   VkSurfaceFormatKHR *out_surface_format)
{
	for (uint32_t i = 0; i < create_info->format_count; i++) {
		// Format to check against.
		VkFormat format = create_info->formats[i];

		for (uint32_t k = 0; k < surface_format_count; k++) {
			if (surface_formats[k].format == format) {
				// Perfect match.
				*out_surface_format = surface_formats[k];
				return true;
			}
		}
	}

	return false;
}

static bool
find_surface_format(struct comp_target_swapchain *cts,
                    const struct comp_target_create_images_info *create_info,
                    const struct vk_surface_info *info,
                    VkSurfaceFormatKHR *out_surface_format)
{
	VkSurfaceFormatKHR *colorspace_matches = NULL;
	uint32_t colorspace_match_count = 0;
	bool bret = false;


	/*
	 * Gather surface formats that match our color space,
	 * we will select from these in preference to others.
	 */
	colorspace_matches = U_TYPED_ARRAY_CALLOC(VkSurfaceFormatKHR, info->format_count);
	for (uint32_t i = 0; i < info->format_count; i++) {
		if (info->formats[i].colorSpace == cts->preferred.color_space) {
			colorspace_matches[colorspace_match_count++] = info->formats[i];
		}
	}

	/*
	 * We first try the list of surface formats with
	 * a matching color space, if any, to the one we want.
	 */
	bret = pick_first_matching_surface_format( //
	    create_info,                           //
	    colorspace_matches,                    //
	    colorspace_match_count,                //
	    out_surface_format);                   //

	// Always free these formats.
	free(colorspace_matches);

	// Check result.
	if (bret) {
		// Done now.
		goto done;
	}

	/*
	 * Try to find any surface format that at least has a matching
	 * Vulkan format to one of the formats the compositor can use.
	 */
	bret = pick_first_matching_surface_format( //
	    create_info,                           //
	    info->formats,                         //
	    info->format_count,                    //
	    out_surface_format);                   //
	if (!bret) {
		COMP_ERROR(cts->base.c, "Could not find any matching surface formats!");
		return false;
	}

	COMP_WARN(cts->base.c,
	          "Returning VkSurfaceFormat with known-wrong color space!\n"
	          "\tVkSurfaceFormat::format matched one we wanted.\n"
	          "\tBut color shift will probably be happening.");

done:
	COMP_DEBUG(cts->base.c,
	           "VkSurfaceFormatKHR"
	           "\n\tpicked: [format = %s, colorSpace = %s]"
	           "\n\tpreferred: [format = %s, colorSpace = %s]",
	           vk_format_string(out_surface_format->format),          //
	           vk_color_space_string(out_surface_format->colorSpace), //
	           vk_format_string(create_info->formats[0]),             //
	           vk_color_space_string(cts->preferred.color_space));    //

	return true;
}

static void
do_update_timings_google_display_timing(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	if (!vk->has_GOOGLE_display_timing) {
		return;
	}

	if (cts->swapchain.handle == VK_NULL_HANDLE) {
		return;
	}

	uint32_t count = 0;
	vk->vkGetPastPresentationTimingGOOGLE( //
	    vk->device,                        //
	    cts->swapchain.handle,             //
	    &count,                            //
	    NULL);                             //
	if (count <= 0) {
		return;
	}

	VkPastPresentationTimingGOOGLE *timings = U_TYPED_ARRAY_CALLOC(VkPastPresentationTimingGOOGLE, count);
	vk->vkGetPastPresentationTimingGOOGLE( //
	    vk->device,                        //
	    cts->swapchain.handle,             //
	    &count,                            //
	    timings);                          //
	int64_t now_ns = os_monotonic_get_ns();
	for (uint32_t i = 0; i < count; i++) {
		// #206 (per-session route): the weave->scanout residual of this past
		// present, when its weave start was stamped. The last measured sample,
		// unsmoothed; a stalled frame (>= 100 ms) is not a latency.
		cts->weave_scanout.margin_ns = (int64_t)timings[i].presentMargin;
		const uint32_t slot = timings[i].presentID % ARRAY_SIZE(cts->weave_scanout.ring);
		if (cts->weave_scanout.ring[slot].present_id == timings[i].presentID &&
		    cts->weave_scanout.ring[slot].start_ns != 0 &&
		    timings[i].actualPresentTime > cts->weave_scanout.ring[slot].start_ns) {
			const uint64_t r = timings[i].actualPresentTime - cts->weave_scanout.ring[slot].start_ns;
			// Under 100 ms: the first frame of a session takes ~170 ms to
			// reach the glass (pipelines, first weave) and would otherwise be
			// the horizon of the second.
			if (r < 100ULL * 1000 * 1000) {
				cts->weave_scanout.residual_ns = r;
				cts->weave_scanout.residual_at_ns = (uint64_t)now_ns;
				cts->weave_scanout.samples++;

				// The vsync grid: this present's scan-out anchors it, and
				// residual - presentMargin is what a present that just makes
				// its vsync takes from the weave start (the floor).
				const uint64_t seq = cts->weave_scanout.ring[slot].seq;
				if (seq >= cts->weave_scanout.anchor_seq) {
					cts->weave_scanout.anchor_ns = timings[i].actualPresentTime;
					cts->weave_scanout.anchor_seq = seq;
					cts->weave_scanout.anchor_at_ns = (uint64_t)now_ns;
				}
				const uint64_t period = cts->weave_scanout.period_ns;
				uint64_t margin = timings[i].presentMargin;
				if (period != 0 && margin > period) {
					margin %= period;
				}
				cts->weave_scanout.grid_margin_ns = (int64_t)margin;
				cts->weave_scanout.grid_margin_seq++;
				// A present that took half a period more than the floor waited
				// behind another one in the queue: it says the queue is backed
				// up, not what a weave needs, so it does not raise the floor
				// (comp_target_swapchain_accept_floor does, when a drained tick
				// shows it was the weave's own cost after all).
				if (r > margin) {
					const uint64_t f = r - margin;
					cts->weave_scanout.raw_floor_ns = f;
					if (cts->weave_scanout.floor_ns == 0) {
						cts->weave_scanout.floor_ns = f;
						cts->weave_scanout.backlog = false;
					} else if (period != 0 && f > cts->weave_scanout.floor_ns + period / 2) {
						cts->weave_scanout.backlog = true;
					} else if (f < cts->weave_scanout.floor_ns) {
						cts->weave_scanout.backlog = false;
						cts->weave_scanout.floor_ns -= (cts->weave_scanout.floor_ns - f) / 4;
					} else {
						cts->weave_scanout.backlog = false;
						cts->weave_scanout.floor_ns += (f - cts->weave_scanout.floor_ns) / 16;
					}
				}
				// Check the prediction made for this present.
				const uint64_t tgt = cts->weave_scanout.ring[slot].target_ns;
				if (tgt != 0 && period != 0) {
					const int64_t err = (int64_t)timings[i].actualPresentTime - (int64_t)tgt;
					if (err > (int64_t)(period / 2)) {
						cts->weave_scanout.check.late++;
					} else if (err < -(int64_t)(period / 2)) {
						cts->weave_scanout.check.early++;
					} else {
						cts->weave_scanout.check.exact++;
					}
				}
			}
			cts->weave_scanout.ring[slot].start_ns = 0;
		}
		u_pc_info(cts->upc,                       //
		          timings[i].presentID,           //
		          timings[i].desiredPresentTime,  //
		          timings[i].actualPresentTime,   //
		          timings[i].earliestPresentTime, //
		          timings[i].presentMargin,       //
		          now_ns);                        //
	}

	free(timings);
}

void
comp_target_swapchain_mark_weave_start(struct comp_target *ct, uint64_t weave_start_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	if (cts->current_frame_id <= 0) {
		return;
	}
	const uint32_t id = (uint32_t)cts->current_frame_id;
	const uint32_t slot = id % ARRAY_SIZE(cts->weave_scanout.ring);
	cts->weave_scanout.ring[slot].present_id = id;
	cts->weave_scanout.ring[slot].start_ns = weave_start_ns;
	cts->weave_scanout.ring[slot].seq = cts->weave_scanout.presents + 1;
	cts->weave_scanout.ring[slot].target_ns = 0;
}

uint64_t
comp_target_swapchain_predict_scanout_ns(struct comp_target *ct, uint64_t weave_start_ns, uint64_t max_age_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	comp_target_swapchain_mark_weave_start(ct, weave_start_ns);
	if (cts->current_frame_id <= 0) {
		return 0;
	}
	const uint64_t anchor = cts->weave_scanout.anchor_ns;
	const uint64_t period = cts->weave_scanout.period_ns;
	const uint64_t floor = cts->weave_scanout.floor_ns;
	if (anchor == 0 || period == 0 || floor == 0 || weave_start_ns - cts->weave_scanout.anchor_at_ns > max_age_ns) {
		cts->weave_scanout.last_target_ns = 0;
		return 0;
	}
	// The first vsync a weave starting now can make. Half a millisecond of
	// tolerance: a present that is a hair late for the floor still makes it
	// as often as not, and the check below says which way it went.
	const uint64_t earliest = weave_start_ns + floor;
	uint64_t k = 0;
	if (earliest > anchor + U_TIME_HALF_MS_IN_NS) {
		k = (earliest - anchor - U_TIME_HALF_MS_IN_NS + period - 1) / period;
	}
	// Behind a backed-up queue: one vsync per present queued since the
	// anchor's. Not otherwise: a present that is merely late becomes due
	// together with the next one, and the compositor then drops it.
	const uint64_t seq = cts->weave_scanout.presents + 1;
	const uint64_t queued = seq > cts->weave_scanout.anchor_seq ? seq - cts->weave_scanout.anchor_seq : 0;
	const bool behind = cts->weave_scanout.backlog && k < queued;
	if (behind) {
		k = queued;
	}
	cts->weave_scanout.backlog_run = cts->weave_scanout.backlog ? cts->weave_scanout.backlog_run + 1 : 0;
	const uint64_t target = anchor + k * period;
	const uint32_t slot = (uint32_t)cts->current_frame_id % ARRAY_SIZE(cts->weave_scanout.ring);
	cts->weave_scanout.ring[slot].target_ns = target;
	cts->weave_scanout.last_target_ns = target;
	return target;
}

bool
comp_target_swapchain_get_vsync_grid(struct comp_target *ct,
                                     uint64_t now_ns,
                                     uint64_t max_age_ns,
                                     uint64_t *out_anchor_ns,
                                     uint64_t *out_period_ns,
                                     int64_t *out_margin_ns,
                                     uint64_t *out_margin_seq)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	if (cts->weave_scanout.anchor_ns == 0 || cts->weave_scanout.period_ns == 0 ||
	    now_ns - cts->weave_scanout.anchor_at_ns > max_age_ns) {
		return false;
	}
	*out_anchor_ns = cts->weave_scanout.anchor_ns;
	*out_period_ns = cts->weave_scanout.period_ns;
	*out_margin_ns = cts->weave_scanout.grid_margin_ns;
	*out_margin_seq = cts->weave_scanout.grid_margin_seq;
	return true;
}

uint32_t
comp_target_swapchain_get_present_backlog(struct comp_target *ct,
                                          uint64_t *out_floor_ns,
                                          uint64_t *out_raw_floor_ns,
                                          uint64_t *out_period_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	*out_floor_ns = cts->weave_scanout.floor_ns;
	*out_raw_floor_ns = cts->weave_scanout.raw_floor_ns;
	*out_period_ns = cts->weave_scanout.period_ns;
	return cts->weave_scanout.backlog_run;
}

void
comp_target_swapchain_accept_floor(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	if (cts->weave_scanout.raw_floor_ns != 0) {
		cts->weave_scanout.floor_ns = cts->weave_scanout.raw_floor_ns;
	}
	cts->weave_scanout.backlog = false;
	cts->weave_scanout.backlog_run = 0;
}

void
comp_target_swapchain_get_scanout_check(struct comp_target *ct,
                                        uint64_t *out_exact,
                                        uint64_t *out_late,
                                        uint64_t *out_early)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	*out_exact = cts->weave_scanout.check.exact;
	*out_late = cts->weave_scanout.check.late;
	*out_early = cts->weave_scanout.check.early;
}

uint64_t
comp_target_swapchain_get_weave_to_scanout_ns(struct comp_target *ct, uint64_t now_ns, uint64_t max_age_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	if (cts->weave_scanout.residual_ns == 0 || now_ns - cts->weave_scanout.residual_at_ns > max_age_ns) {
		return 0;
	}
	return cts->weave_scanout.residual_ns;
}

int64_t
comp_target_swapchain_get_last_present_margin_ns(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	const int64_t m = cts->weave_scanout.margin_ns;
	cts->weave_scanout.margin_ns = -1;
	return m;
}

uint64_t
comp_target_swapchain_get_weave_to_scanout_samples(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	return cts->weave_scanout.samples;
}

static void
do_update_timings_vblank_thread(struct comp_target_swapchain *cts)
{
	if (!cts->vblank.has_started) {
		return;
	}

	int64_t last_vblank_ns;

	os_thread_helper_lock(&cts->vblank.event_thread);
	last_vblank_ns = cts->vblank.last_vblank_ns;
	cts->vblank.last_vblank_ns = 0;
	os_thread_helper_unlock(&cts->vblank.event_thread);

	if (last_vblank_ns) {
		u_pc_update_vblank_from_display_control(cts->upc, last_vblank_ns);
	}
}

#if defined(VK_EXT_display_surface_counter) && defined(VK_EXT_display_control)
static bool
check_surface_counter_caps(struct comp_target *ct, struct vk_bundle *vk, struct comp_target_swapchain *cts)
{
	if (!vk->has_EXT_display_surface_counter) {
		return true;
	}

	VkSurfaceCapabilities2EXT caps = {
	    .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES2_EXT,
	};

	VkResult ret = vk->vkGetPhysicalDeviceSurfaceCapabilities2EXT(vk->physical_device, cts->surface.handle, &caps);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkGetPhysicalDeviceSurfaceCapabilities2EXT: %s", vk_result_string(ret));
		return false;
	}

	cts->surface.surface_counter_flags = caps.supportedSurfaceCounters;
	COMP_DEBUG(ct->c, "Supported surface counter flags: %d", caps.supportedSurfaceCounters);

	return true;
}

static uint64_t
get_surface_counter_val(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);
	VkResult ret;

	if ((cts->surface.surface_counter_flags & VK_SURFACE_COUNTER_VBLANK_EXT) == 0) {
		return 0;
	}

	uint64_t counter_val = 0;
	ret = vk->vkGetSwapchainCounterEXT( //
	    vk->device,                     // device
	    cts->swapchain.handle,          // swapchain
	    VK_SURFACE_COUNTER_VBLANK_EXT,  // counter
	    &counter_val);                  // pCounterValue

	if (ret == VK_SUCCESS) {
		COMP_SPEW(cts->base.c, "vkGetSwapchainCounterEXT: %" PRIu64, counter_val);
	} else if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
		COMP_ERROR(cts->base.c, "vkGetSwapchainCounterEXT: Swapchain out of date!");
	} else {
		COMP_ERROR(cts->base.c, "vkGetSwapchainCounterEXT: %s", vk_result_string(ret));
	}

	return counter_val;
}

static bool
vblank_event_func(struct comp_target *ct, int64_t *out_timestamp_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	struct vk_bundle *vk = get_vk(cts);
	VkResult ret;


	VkDisplayEventInfoEXT event_info = {
	    .sType = VK_STRUCTURE_TYPE_DISPLAY_EVENT_INFO_EXT,
	    .displayEvent = VK_DISPLAY_EVENT_TYPE_FIRST_PIXEL_OUT_EXT,
	};

	VkFence vblank_event_fence = VK_NULL_HANDLE;
	ret = vk->vkRegisterDisplayEventEXT(vk->device, cts->display, &event_info, NULL, &vblank_event_fence);
	if (ret == VK_ERROR_OUT_OF_HOST_MEMORY) {
		COMP_ERROR(ct->c, "vkRegisterDisplayEventEXT: %s (started too early?)", vk_result_string(ret));
		return false;
	} else if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkRegisterDisplayEventEXT: %s", vk_result_string(ret));
		return false;
	}

	// Name for debugging.
	VK_NAME_FENCE(vk, vblank_event_fence, "Comp VBlank");

	// Not scoped to not effect timing.
	COMP_TRACE_IDENT(vblank);

	// Do the wait
	ret = vk->vkWaitForFences(vk->device, 1, &vblank_event_fence, true, time_s_to_ns(1));

	// As quickly as possible after the fence has fired.
	int64_t now_ns = os_monotonic_get_ns();

	bool valid = false;
	if (ret == VK_SUCCESS) {
		/*
		 * Causes a lot of multiple thread access validation warnings
		 * and is currently not used by the code so skip for now.
		 */
#if 0
		uint64_t counter_val = get_surface_counter_val(ct);

		static uint64_t last_ns = 0;
		uint64_t diff_ns = now_ns - last_ns;
		last_ns = now_ns;

		double now_ms_f = time_ns_to_ms_f(now_ns);
		double diff_ms_f = time_ns_to_ms_f(diff_ns);

		COMP_DEBUG(ct->c, "vblank event at os time %fms, diff: %fms, vblank: #%lu", now_ms_f, diff_ms_f,
		           counter_val);
#else
		(void)&get_surface_counter_val;
#endif

		*out_timestamp_ns = now_ns;
		valid = true;

	} else if (ret == VK_TIMEOUT) {
		COMP_WARN(ct->c, "vkWaitForFences: VK_TIMEOUT");
	} else {
		COMP_ERROR(ct->c, "vkWaitForFences: %s", vk_result_string(ret));
	}

	vk->vkDestroyFence(vk->device, vblank_event_fence, NULL);

	return valid;
}

static void *
run_vblank_event_thread(void *ptr)
{
	struct comp_target *ct = (struct comp_target *)ptr;
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	COMP_DEBUG(ct->c, "Surface thread starting");

	os_thread_helper_name(&cts->vblank.event_thread, "VBlank Events");
	U_TRACE_SET_THREAD_NAME("VBlank Events");

	os_thread_helper_lock(&cts->vblank.event_thread);

	while (os_thread_helper_is_running_locked(&cts->vblank.event_thread)) {

		if (!cts->vblank.should_wait) {
			// Wait to be woken up.
			os_thread_helper_wait_locked(&cts->vblank.event_thread);

			/*
			 * Loop back to the top to check if we should stop,
			 * also handles spurious wakeups by re-checking the
			 * condition in the if case. Essentially two loops.
			 */
			continue;
		}

		// We should wait for a vblank event.
		cts->vblank.should_wait = false;

		// Unlock while waiting.
		os_thread_helper_unlock(&cts->vblank.event_thread);

		int64_t when_ns = 0;
		bool valid = vblank_event_func(ct, &when_ns);

		// Just keep swimming.
		os_thread_helper_lock(&cts->vblank.event_thread);

		if (valid) {
			cts->vblank.last_vblank_ns = when_ns;
		}
	}

	os_thread_helper_unlock(&cts->vblank.event_thread);

	return NULL;
}

static bool
create_vblank_event_thread(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	if (cts->display == VK_NULL_HANDLE) {
		return true;
	}

	int thread_ret = os_thread_helper_start(&cts->vblank.event_thread, run_vblank_event_thread, ct);
	if (thread_ret != 0) {
		COMP_ERROR(ct->c, "Failed to start vblank (first pixel out) event thread");
		return false;
	}

	COMP_DEBUG(ct->c, "Started vblank (first pixel out) event thread.");

	// Set this here.
	cts->vblank.has_started = true;

	return true;
}
#endif

#ifdef XRT_OS_ANDROID
/*
 * Closed-loop pacing for Android: an AChoreographer callback delivers real vsync
 * timestamps (CLOCK_MONOTONIC ns, same clock as os_monotonic_get_ns), which we
 * stash in cts->vblank.last_vblank_ns. comp_target_swapchain_update_timings()
 * (called per-frame from the compositor thread) then feeds it to the pacer via
 * do_update_timings_vblank_thread → u_pc_update_vblank_from_display_control,
 * exactly like the VK_EXT_display_control path. See DXR_ANDROID_VSYNC_PACING.
 */
static void
android_vsync_frame_cb(int64_t frameTimeNanos, void *data)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)data;

	os_thread_helper_lock(&cts->vblank.event_thread);
	cts->vblank.last_vblank_ns = frameTimeNanos;
	bool running = os_thread_helper_is_running_locked(&cts->vblank.event_thread);
	os_thread_helper_unlock(&cts->vblank.event_thread);

	// Re-arm for the next vsync as long as the thread is alive.
	if (running) {
		AChoreographer_postFrameCallback64(AChoreographer_getInstance(), android_vsync_frame_cb, data);
	}
}

static void *
run_android_vsync_thread(void *ptr)
{
	struct comp_target *ct = (struct comp_target *)ptr;
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	os_thread_helper_name(&cts->vblank.event_thread, "Android VSync");
	U_TRACE_SET_THREAD_NAME("Android VSync");

	// AChoreographer is bound to the calling thread's looper.
	ALooper *looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
	AChoreographer *chor = looper != NULL ? AChoreographer_getInstance() : NULL;
	if (chor == NULL) {
		COMP_ERROR(ct->c, "Android VSync: no Choreographer; pacing stays open-loop");
		return NULL;
	}

	AChoreographer_postFrameCallback64(chor, android_vsync_frame_cb, cts);

	for (;;) {
		os_thread_helper_lock(&cts->vblank.event_thread);
		bool running = os_thread_helper_is_running_locked(&cts->vblank.event_thread);
		os_thread_helper_unlock(&cts->vblank.event_thread);
		if (!running) {
			break;
		}
		// Dispatches the frame callbacks; wakes at least every 100 ms to re-check running.
		ALooper_pollOnce(100, NULL, NULL, NULL);
	}

	return NULL;
}

static bool
create_android_vsync_thread(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	int thread_ret = os_thread_helper_start(&cts->vblank.event_thread, run_android_vsync_thread, ct);
	if (thread_ret != 0) {
		COMP_ERROR(ct->c, "Failed to start Android VSync thread");
		return false;
	}

	cts->vblank.has_started = true;
	return true;
}
#endif // XRT_OS_ANDROID

static void
target_fini_semaphores(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	if (cts->base.semaphores.present_complete != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, cts->base.semaphores.present_complete, NULL);
		cts->base.semaphores.present_complete = VK_NULL_HANDLE;
	}

	if (cts->base.semaphores.render_complete != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, cts->base.semaphores.render_complete, NULL);
		cts->base.semaphores.render_complete = VK_NULL_HANDLE;
	}
}

static void
target_init_semaphores(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);
	VkResult ret;

	target_fini_semaphores(cts);

	VkSemaphoreCreateInfo info = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
	};

	ret = vk->vkCreateSemaphore(vk->device, &info, NULL, &cts->base.semaphores.present_complete);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "vkCreateSemaphore: %s", vk_result_string(ret));
	}

	VK_NAME_SEMAPHORE(vk, cts->base.semaphores.present_complete,
	                  "comp_target_swapchain semaphore present complete");

	cts->base.semaphores.render_complete_is_timeline = false;
	ret = vk->vkCreateSemaphore(vk->device, &info, NULL, &cts->base.semaphores.render_complete);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "vkCreateSemaphore: %s", vk_result_string(ret));
	}

	VK_NAME_SEMAPHORE(vk, cts->base.semaphores.render_complete, "comp_target_swapchain semaphore render complete");
}


/*
 *
 * Member functions.
 *
 */

static void
comp_target_swapchain_create_images(struct comp_target *ct, const struct comp_target_create_images_info *create_info)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);
	VkBool32 supported;
	VkResult ret;

	int64_t now_ns = os_monotonic_get_ns();
	// Some platforms really don't like the pacing_compositor code.
	bool use_display_timing_if_available = cts->timing_usage == COMP_TARGET_USE_DISPLAY_IF_AVAILABLE;
	if (cts->upc == NULL && use_display_timing_if_available && vk->has_GOOGLE_display_timing) {
		u_pc_display_timing_create(ct->c->frame_interval_ns, &U_PC_DISPLAY_TIMING_CONFIG_DEFAULT, &cts->upc);
	} else if (cts->upc == NULL) {
		u_pc_fake_create(ct->c->frame_interval_ns, now_ns, &cts->upc);
	}

	// if we have the present wait extension, mark it as supported now
	ct->wait_for_present_supported = vk->has_KHR_present_wait && debug_get_bool_option_use_present_wait();

	// Free old image views.
	destroy_image_views(cts);

	target_init_semaphores(cts);

	VkSwapchainKHR old_swapchain_handle = cts->swapchain.handle;

	cts->base.image_count = 0;
	cts->swapchain.handle = VK_NULL_HANDLE;
	cts->present_mode = create_info->present_mode;
	cts->preferred.color_space = create_info->color_space;


	/*
	 * Checking for support and selecting some properties.
	 */

	// Get information.
	struct vk_surface_info info = {0};
	ret = vk_surface_info_fill_in(vk, &info, cts->surface.handle);
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vk_surface_info_fill_in: %s", vk_result_string(ret));
		destroy_old(cts, old_swapchain_handle);
		return;
	}

	// Can we create swapchains from the surface on this device and queue.
	ret = vk->vkGetPhysicalDeviceSurfaceSupportKHR( //
	    vk->physical_device,                        // physicalDevice
	    vk->main_queue->family_index,               // queueFamilyIndex
	    cts->surface.handle,                        // surface
	    &supported);                                // pSupported
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkGetPhysicalDeviceSurfaceSupportKHR: %s", vk_result_string(ret));
		goto error_print_and_free;
	} else if (!supported) {
		COMP_ERROR(ct->c, "vkGetPhysicalDeviceSurfaceSupportKHR: Surface not supported!");
		goto error_print_and_free;
	}

	// Check that the present mode is supported.
	if (!check_surface_present_mode(cts, &info, cts->present_mode)) {
		goto error_print_and_free;
	}

	// Find the correct format.
	if (!find_surface_format(cts, create_info, &info, &cts->surface.format)) {
		goto error_print_and_free;
	}

	// Always print the first one.
	enum u_logging_level print_log_level = U_LOGGING_DEBUG;
	if (!cts->has_logged_info) {
		print_log_level = U_LOGGING_INFO;
		cts->has_logged_info = true;
	}

	// Print info about the surface.
	vk_print_surface_info(vk, &info, print_log_level);

	// Get the caps first.
	VkSurfaceCapabilitiesKHR surface_caps = info.caps;

	// Now we can free the info.
	vk_surface_info_destroy(&info);


	/*
	 * Non-failable selections.
	 */

	// Pick the surface pre-transform. Default: match the surface's current
	// transform so the WSI rotates our output for us.
	VkSurfaceTransformFlagBitsKHR pre_transform = surface_caps.currentTransform;
#ifdef XRT_OS_ANDROID
	// Match in-process vk_native (LOXR-730/733): on Android pre-rotation the
	// surface reports panel-native extent + currentTransform=ROTATE_90 when the
	// device is held rotated. Presenting with preTransform=ROTATE_90 makes the
	// WSI rotate our composited buffer, which out-of-process shows up as a
	// wrong-orientation image. Force IDENTITY so the buffer scans out 1:1 onto
	// the panel; orientation is handled upstream (Kooima aspect / DP weave).
	if (surface_caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
		pre_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	}
#endif

	// Get the extents of the swapchain.
	VkExtent2D extent = select_extent(cts, surface_caps, create_info->extent);

	if (pre_transform & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
	    pre_transform & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) {
		COMP_DEBUG(ct->c, "Swapping width and height, since we are going to pre rotate");
		uint32_t w2 = extent.width;
		uint32_t h2 = extent.height;
		extent.width = h2;
		extent.height = w2;
	}

	const uint32_t preferred_at_least_image_count = debug_get_num_option_preferred_at_least_image_count();

	// Get the image count.
	uint32_t image_count = select_image_count(cts, surface_caps, preferred_at_least_image_count);

	/*
	 * VUID-VkSwapchainCreateInfoKHR-compositeAlpha-01280
	 * compositeAlpha must be one of the bits present in the supportedCompositeAlpha member of the
	 * VkSurfaceCapabilitiesKHR structure returned by vkGetPhysicalDeviceSurfaceCapabilitiesKHR for the surface.
	 */
	VkCompositeAlphaFlagsKHR composite_alpha = 0;
	bool want_transparent = false;
#ifdef XRT_OS_ANDROID
	want_transparent = android_transparent_requested();
	// P0/#568: log every advertised bit so we know what the translucent
	// SurfaceView's VkSurfaceKHR actually exposes on this device. WARN so it
	// survives the service's default log level.
	COMP_WARN(ct->c,
	          "supportedCompositeAlpha: OPAQUE=%d PRE_MULTIPLIED=%d POST_MULTIPLIED=%d INHERIT=%d (transparent requested=%d)",
	          !!(surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR),
	          !!(surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR),
	          !!(surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR),
	          !!(surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR), want_transparent);
#endif
	if (want_transparent) {
		// Prefer an alpha-preserving mode. Android WSI typically advertises
		// INHERIT (alpha governed by the SurfaceView's pixel format) and only
		// rarely PRE_MULTIPLIED; never pick OPAQUE here (it discards alpha).
		if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) {
			composite_alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
		} else if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
			composite_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
		} else if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) {
			composite_alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
		} else {
			COMP_WARN(ct->c, "Transparency requested but no alpha-capable composite mode; falling back to OPAQUE");
			composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
		}
		COMP_WARN(ct->c, "Transparent present: selected compositeAlpha=0x%x", composite_alpha);
	} else if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
		composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	} else if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
		composite_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	} else {
		COMP_ERROR(ct->c, "Unsupported composite alpha");
		goto error_print_and_free;
	}

	/*
	 * Do the creation.
	 */

	// Create the swapchain now.
	VkSwapchainCreateInfoKHR swapchain_info = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
	    .surface = cts->surface.handle,
	    .minImageCount = image_count,
	    .imageFormat = cts->surface.format.format,
	    .imageColorSpace = cts->surface.format.colorSpace,
	    .imageExtent =
	        {
	            .width = extent.width,
	            .height = extent.height,
	        },
	    .imageArrayLayers = 1,
	    .imageUsage = create_info->image_usage,
	    .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .queueFamilyIndexCount = 0,
	    .preTransform = pre_transform,
	    .compositeAlpha = composite_alpha,
	    .presentMode = cts->present_mode,
	    .clipped = VK_TRUE,
	    .oldSwapchain = old_swapchain_handle,
	};

	// Print what we are creating.
	vk_print_swapchain_create_info(vk, &swapchain_info, print_log_level);

	// Everything decided and logged, do the creation.
	ret = vk->vkCreateSwapchainKHR(vk->device, &swapchain_info, NULL, &cts->swapchain.handle);

	// Always destroy the old.
	destroy_old(cts, old_swapchain_handle);

	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkCreateSwapchainKHR: %s", vk_result_string(ret));
		return;
	}

	VK_NAME_SWAPCHAIN(vk, cts->swapchain.handle, "comp_target_swapchain swapchain");

	// A new swapchain: its presents and their timing start over. The refresh
	// period is the one display timing reports for it (the measured panel
	// period, not the nominal one), else the compositor's frame interval.
	U_ZERO(&cts->weave_scanout);
	cts->weave_scanout.margin_ns = -1;
#ifdef VK_GOOGLE_display_timing
	if (vk->has_GOOGLE_display_timing && vk->vkGetRefreshCycleDurationGOOGLE != NULL) {
		VkRefreshCycleDurationGOOGLE rc = {0};
		if (vk->vkGetRefreshCycleDurationGOOGLE(vk->device, cts->swapchain.handle, &rc) == VK_SUCCESS) {
			cts->weave_scanout.period_ns = rc.refreshDuration;
		}
	}
#endif


	/*
	 * Set target info.
	 */

	cts->base.width = extent.width;
	cts->base.height = extent.height;
	cts->base.format = cts->surface.format.format;
	cts->base.final_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	cts->base.surface_transform = pre_transform;

#ifdef XRT_OS_ANDROID
	// One line per swapchain (re)build naming everything that can make one
	// satellite's output differ visually from another's — the #1032 PoC has two
	// satellite processes side by side, and "the left window is darker" needs a
	// format/colorspace/alpha comparison to answer. Not per-frame.
	// U_LOG_W, not COMP_WARN: the service compositor's per-instance log level
	// filters COMP_* out, and this must survive in a stock service log.
	U_LOG_W("SURFACE_FMT: format=%s(%d) colorspace=%s(%d) compositeAlpha=0x%x transparent=%d overlay=%d "
	        "extent=%ux%u images=%u",
	        vk_format_string(cts->surface.format.format), (int)cts->surface.format.format,
	        vk_color_space_string(cts->surface.format.colorSpace), (int)cts->surface.format.colorSpace,
	        composite_alpha, want_transparent ? 1 : 0, android_globals_get_overlay_mode() ? 1 : 0, extent.width,
	        extent.height, image_count);
#endif

	create_image_views(cts);

#ifdef VK_EXT_display_control
	if (!check_surface_counter_caps(ct, vk, cts)) {
		COMP_ERROR(ct->c, "Failed to query surface counter capabilities");
	}

	if (vk->has_EXT_display_control && cts->display != VK_NULL_HANDLE) {
		if (cts->vblank.has_started) {
			// Already running.
		} else if (create_vblank_event_thread(ct)) {
			COMP_INFO(ct->c, "Started vblank event thread!");
		} else {
			COMP_ERROR(ct->c, "Failed to register vblank event");
		}
	} else if (!cts->has_logged_vblank_info) {
		cts->has_logged_vblank_info = true;
		COMP_INFO(ct->c, "Not using vblank event thread!");
	}
#endif

#ifdef XRT_OS_ANDROID
	// Closed-loop pacing via AChoreographer (#510). Started once and kept across
	// swapchain recreations (the vsync source is the display, not the swapchain).
	if (debug_get_bool_option_android_vsync_pacing() && !cts->vblank.has_started) {
		if (create_android_vsync_thread(ct)) {
			COMP_INFO(ct->c, "Started Android VSync (Choreographer) pacing thread!");
		}
	}
#endif

	// Done now.
	return;

error_print_and_free:
	vk_print_surface_info(vk, &info, U_LOGGING_ERROR);
	destroy_old(cts, old_swapchain_handle);
	vk_surface_info_destroy(&info);
}

static bool
comp_target_swapchain_has_images(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	return cts->surface.handle != VK_NULL_HANDLE && cts->swapchain.handle != VK_NULL_HANDLE;
}

#ifdef XRT_OS_ANDROID
/*!
 * Tear down everything tied to the current Android output surface: image
 * views, swapchain, VkSurfaceKHR and our ref on the ANativeWindow. Order
 * mirrors the in-process comp_vk_native_target_sync_surface (#507): idle the
 * GPU first so nothing is in flight against the dying swapchain. Deliberately
 * NOT comp_target_swapchain_cleanup() — that also destroys the semaphores and
 * the pacer, which the per-session render path still needs.
 */
static void
android_surface_teardown(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	vk->vkDeviceWaitIdle(vk->device);

	destroy_image_views(cts);

	if (cts->swapchain.handle != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, cts->swapchain.handle, NULL);
		cts->swapchain.handle = VK_NULL_HANDLE;
	}

	if (cts->surface.handle != VK_NULL_HANDLE) {
		vk->vkDestroySurfaceKHR(vk->instance, cts->surface.handle, NULL);
		cts->surface.handle = VK_NULL_HANDLE;
	}

	if (cts->android_surface.window != NULL) {
		ANativeWindow_release((ANativeWindow *)cts->android_surface.window);
		cts->android_surface.window = NULL;
	}
}

/*!
 * Follow the android_globals versioned window state (#528): the client
 * forwards surfaceDestroyed / new-surface events over binder
 * (clearAppSurface / passAppSurface), and this per-acquire sync makes the
 * present target track them — instead of presenting into the abandoned
 * BufferQueue forever.
 *
 * Returns:
 * - VK_SUCCESS — surface healthy, proceed with the acquire.
 * - VK_ERROR_OUT_OF_DATE_KHR — a fresh VkSurfaceKHR was just built (or the
 *   swapchain is missing); the caller's existing recreate path must rebuild
 *   the swapchain images.
 * - VK_ERROR_SURFACE_LOST_KHR — no live output surface; skip the frame
 *   quietly and retry next frame.
 */
static VkResult
android_surface_sync(struct comp_target_swapchain *cts)
{
	struct _ANativeWindow *cur_window = NULL;
	uint64_t cur_gen = 0;
	bool cur_valid = false;
	android_globals_get_window_state(&cur_window, &cur_gen, &cur_valid);

	if (cur_gen == cts->android_surface.generation) {
		if (cts->android_surface.lost) {
			// Steady-state while backgrounded: stay torn down, presents paused.
			int64_t now_ns = os_monotonic_get_ns();
			if (now_ns - cts->android_surface.last_skip_log_ns >= U_TIME_1S_IN_NS) {
				cts->android_surface.last_skip_log_ns = now_ns;
				U_LOG_I("comp_window_android: no output surface — presents paused (#528)");
			}
			return VK_ERROR_SURFACE_LOST_KHR;
		}

		if (cts->surface.handle != VK_NULL_HANDLE && cts->swapchain.handle == VK_NULL_HANDLE) {
			// The swapchain rebuild we asked for didn't happen or failed.
			if (!cts->android_surface.recreate_requested) {
				// Ask once more.
				cts->android_surface.recreate_requested = true;
				return VK_ERROR_OUT_OF_DATE_KHR;
			}
			// Two consecutive failures on this surface: give up until the
			// next generation instead of spinning a hot recreate-fail loop.
			U_LOG_W("comp_window_android: swapchain rebuild failed twice — pausing presents "
			        "until a new surface arrives (#528)");
			android_surface_teardown(cts);
			cts->android_surface.lost = true;
			cts->android_surface.last_skip_log_ns = os_monotonic_get_ns();
			return VK_ERROR_SURFACE_LOST_KHR;
		}

		// Healthy.
		cts->android_surface.recreate_requested = false;
		return VK_SUCCESS;
	}

	// Generation changed: the surface was destroyed or replaced under us.
	android_surface_teardown(cts);
	cts->android_surface.generation = cur_gen;
	cts->android_surface.recreate_requested = false;
	// Drop any pending #510 extent debounce from the old surface.
	cts->pending_extent.since_ns = 0;

	if (!cur_valid || cur_window == NULL) {
		// Backgrounded: no live surface. Stay torn down until the client
		// passes the replacement (#528).
		cts->android_surface.lost = true;
		cts->android_surface.last_skip_log_ns = os_monotonic_get_ns();
		U_LOG_W("comp_window_android: output surface lost — target torn down, presents paused (#528)");
		return VK_ERROR_SURFACE_LOST_KHR;
	}

	// Resume: rebuild the VkSurfaceKHR from the new ANativeWindow. The caller's
	// OUT_OF_DATE handling rebuilds the swapchain images at the new extent.
	struct vk_bundle *vk = get_vk(cts);

	// #1040: take our OWN reference, atomically with the read, instead of
	// adopting the publisher's. `cur_window` above is only safe to compare —
	// a concurrent passAppSurface could replace (and free) it at any moment.
	uint64_t acq_gen = 0;
	bool acq_valid = false;
	struct _ANativeWindow *win = android_globals_acquire_window(&acq_gen, &acq_valid);
	if (win == NULL || !acq_valid) {
		if (win != NULL) {
			ANativeWindow_release((ANativeWindow *)win);
		}
		cts->android_surface.lost = true;
		cts->android_surface.last_skip_log_ns = os_monotonic_get_ns();
		return VK_ERROR_SURFACE_LOST_KHR;
	}
	cts->android_surface.generation = acq_gen;

	VkAndroidSurfaceCreateInfoKHR surface_info = {
	    .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
	    .flags = 0,
	    .window = (struct ANativeWindow *)win,
	};

	VkSurfaceKHR surface = VK_NULL_HANDLE;
	VkResult ret = vk->vkCreateAndroidSurfaceKHR(vk->instance, &surface_info, NULL, &surface);
	if (ret != VK_SUCCESS) {
		U_LOG_E("comp_window_android: vkCreateAndroidSurfaceKHR on resume failed: %s", vk_result_string(ret));
		ANativeWindow_release((ANativeWindow *)win);
		cts->android_surface.lost = true;
		cts->android_surface.last_skip_log_ns = os_monotonic_get_ns();
		return VK_ERROR_SURFACE_LOST_KHR;
	}

	cts->surface.handle = surface;
	cts->android_surface.window = win;
	cts->android_surface.lost = false;

	U_LOG_W("comp_window_android: surface recreated from new ANativeWindow %p, requesting swapchain "
	        "rebuild (#528)",
	        (void *)win);

	return VK_ERROR_OUT_OF_DATE_KHR;
}

/*!
 * Handle a spontaneous VK_ERROR_SURFACE_LOST_KHR from the driver (the surface
 * died before the client's clearAppSurface arrived over binder): tear down and
 * pause presents; the pending generation bump rebuilds us when it lands.
 */
static VkResult
android_surface_spontaneous_loss(struct comp_target_swapchain *cts, const char *where)
{
	U_LOG_W("comp_window_android: %s reported VK_ERROR_SURFACE_LOST_KHR — target torn down, presents "
	        "paused (#528)",
	        where);
	android_surface_teardown(cts);
	cts->android_surface.lost = true;
	cts->android_surface.last_skip_log_ns = os_monotonic_get_ns();
	return VK_ERROR_SURFACE_LOST_KHR;
}
#endif // XRT_OS_ANDROID

static VkResult
comp_target_swapchain_acquire_next_image(struct comp_target *ct, uint32_t *out_index)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);

#ifdef XRT_OS_ANDROID
	// Follow the client's surface lifecycle before touching the swapchain:
	// tears down on surfaceDestroyed, rebuilds the VkSurfaceKHR on the
	// replacement surface and asks the caller (OUT_OF_DATE) to rebuild the
	// swapchain (#528).
	{
		VkResult sres = android_surface_sync(cts);
		if (sres != VK_SUCCESS) {
			return sres;
		}
	}
#endif

	if (!comp_target_swapchain_has_images(ct)) {
		//! @todo what error to return here?
		return VK_ERROR_INITIALIZATION_FAILED;
	}

#ifdef XRT_OS_ANDROID
	// Live device rotation (#510, mirrors the in-process vk_native poll #507):
	// Adreno does NOT report VK_ERROR_OUT_OF_DATE_KHR when the device rotates,
	// and with preTransform forced to IDENTITY the swapchain extent must track
	// the live surface currentExtent or the present is stretched / wrong
	// orientation. Poll the surface caps each acquire and force a recreate (via
	// the caller's OUT_OF_DATE handling) when the extent flips. The recreate
	// updates cts->base.width/height, which flows to the client's oxr Kooima
	// over IPC (multi_compositor_get_window_metrics) so the FOV re-orients too.
	{
		VkSurfaceCapabilitiesKHR caps;
		VkResult cres = vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical_device,
		                                                              cts->surface.handle, &caps);
		if (cres == VK_ERROR_SURFACE_LOST_KHR) {
			// The surface died before the client's clearAppSurface arrived (#528).
			return android_surface_spontaneous_loss(cts, "surface-caps query");
		}
		bool valid_extent = cres == VK_SUCCESS && caps.currentExtent.width != (uint32_t)-1 &&
		                    caps.currentExtent.width != 0 && caps.currentExtent.height != 0;
		bool differs = valid_extent && (caps.currentExtent.width != cts->base.width ||
		                                caps.currentExtent.height != cts->base.height);
		if (!differs) {
			// Settled (or no caps) — drop any pending debounce.
			cts->pending_extent.since_ns = 0;
		} else {
			// What must be debounced is the TRANSIENT startup inset flap
			// (1600<->1540, tens of pixels), because churning the swapchain
			// stalls the Android BufferQueue / pacing (#510). Everything else
			// is a real geometry change and must be honoured at once.
			//
			// #1074: this used to classify "real" as *the extent aspect
			// crossed over*, on the assumption that only a device rotation
			// swaps width and height. In a freeform / split-screen window the
			// surface follows the WINDOW, so an aspect-crossing resize
			// (1000x1500 -> 1500x1000) swaps the extent on a display that
			// never rotated — and, worse, a same-aspect freeform resize was
			// then held at a stale extent for 2.5 s, weaving a scaled image
			// the whole time. Two independent questions were being answered
			// with one test:
			//   * did the DEVICE rotate?  -> the panel extent in the current
			//     rotation, published with the window rect (#1034). This is
			//     the only true rotation signal the compositor has.
			//   * is this a settled change or the startup flap? -> its SIZE.
			bool disp_landscape = false;
			bool rotated = false;
			if (android_globals_get_display_landscape(&disp_landscape)) {
				const int now_landscape = disp_landscape ? 1 : 0;
				rotated = cts->last_display_landscape >= 0 &&
				          cts->last_display_landscape != now_landscape;
				cts->last_display_landscape = now_landscape;
			} else {
				// No window-geometry publisher (older client): no rotation
				// signal exists, so keep the pre-#1074 aspect heuristic rather
				// than silently debouncing a rotation for 2.5 s.
				rotated = (cts->base.width >= cts->base.height) !=
				          (caps.currentExtent.width >= caps.currentExtent.height);
			}

			// The flap this debounce exists for is small; a deliberate resize
			// is not. Anything bigger goes straight through, so a freeform
			// resize is never served at a stale extent.
			const uint32_t settle_px = 128;
			bool big_change = absdiff_u32(caps.currentExtent.width, cts->base.width) > settle_px ||
			                  absdiff_u32(caps.currentExtent.height, cts->base.height) > settle_px;

			const int64_t settle_debounce_ns = 2500 * 1000 * 1000LL; // 2.5 s
			int64_t now_ns = os_monotonic_get_ns();
			bool persisted = false;
			if (!rotated && !big_change) {
				if (caps.currentExtent.width == cts->pending_extent.width &&
				    caps.currentExtent.height == cts->pending_extent.height &&
				    cts->pending_extent.since_ns != 0) {
					persisted = (now_ns - cts->pending_extent.since_ns) >= settle_debounce_ns;
				} else {
					// New pending value — start its timer.
					cts->pending_extent.width = caps.currentExtent.width;
					cts->pending_extent.height = caps.currentExtent.height;
					cts->pending_extent.since_ns = now_ns;
				}
			}

			if (rotated || big_change || persisted) {
				U_LOG_W("comp_window_android: surface extent %ux%u -> %ux%u (%s), recreating",
				        cts->base.width, cts->base.height, caps.currentExtent.width,
				        caps.currentExtent.height,
				        rotated ? "device rotation"
				                : (big_change ? "window resize" : "settled-flap"));
				cts->pending_extent.since_ns = 0;
				return VK_ERROR_OUT_OF_DATE_KHR;
			}
			// Small, not-yet-settled flap: keep the current swapchain (present is
			// at worst slightly scaled) and acquire normally.
		}
	}
#endif

	VkResult ret = vk->vkAcquireNextImageKHR( //
	    vk->device,                           // device
	    cts->swapchain.handle,                // swapchain
	    cts->base.acquire_timeout_ns != 0     // timeout (#1007: bounded on request)
	        ? cts->base.acquire_timeout_ns
	        : UINT64_MAX,
	    cts->base.semaphores.present_complete, // semaphore
	    VK_NULL_HANDLE,                        // fence
	    out_index);                            // pImageIndex

#ifdef XRT_OS_ANDROID
	if (ret == VK_ERROR_SURFACE_LOST_KHR) {
		// The surface died before the client's clearAppSurface arrived (#528).
		return android_surface_spontaneous_loss(cts, "acquire");
	}
#endif

	return ret;
}

static VkResult
comp_target_swapchain_present(struct comp_target *ct,
                              VkQueue queue,
                              uint32_t index,
                              uint64_t timeline_semaphore_value,
                              int64_t desired_present_time_ns,
                              int64_t present_slop_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);

	assert(cts->current_frame_id > 0);
	assert(cts->current_frame_id <= UINT32_MAX);

	VkPresentInfoKHR present_info = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
	    .pNext = NULL,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &cts->base.semaphores.render_complete,
	    .swapchainCount = 1,
	    .pSwapchains = &cts->swapchain.handle,
	    .pImageIndices = &index,
	};

	// macOS/MoltenVK: Skip present pNext extensions (GOOGLE_display_timing,
	// KHR_present_id) — they cause blank window with MoltenVK 1.4.0.
#ifndef XRT_OS_MACOS
#ifdef VK_GOOGLE_display_timing
	VkPresentTimeGOOGLE times = {
	    .presentID = (uint32_t)cts->current_frame_id,
	    .desiredPresentTime = desired_present_time_ns - present_slop_ns,
	};

	VkPresentTimesInfoGOOGLE timings = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE,
	    .swapchainCount = 1,
	    .pTimes = &times,
	};

	if (vk->has_GOOGLE_display_timing) {
		vk_append_to_pnext_chain((VkBaseInStructure *)&present_info, (VkBaseInStructure *)&timings);
	}
#endif

#ifdef VK_KHR_present_id
	uint64_t present_id = (uint64_t)cts->current_frame_id;

	VkPresentIdKHR vk_present_id = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
	    .swapchainCount = 1,
	    .pPresentIds = &present_id,
	};

	if (vk->features.present_wait) {
		vk_append_to_pnext_chain((VkBaseInStructure *)&present_info, (VkBaseInStructure *)&vk_present_id);
	}
#endif
#endif // !XRT_OS_MACOS


	// Need to take the queue lock for present.
	vk_queue_lock(vk->main_queue);
	VkResult ret = vk->vkQueuePresentKHR(queue, &present_info);
	vk_queue_unlock(vk->main_queue);
	if (ret == VK_SUCCESS || ret == VK_SUBOPTIMAL_KHR) {
		cts->weave_scanout.presents++; // queued: it takes a vsync of its own
	}

#ifdef VK_EXT_display_control
	if (cts->vblank.has_started) {
		os_thread_helper_lock(&cts->vblank.event_thread);
		if (!cts->vblank.should_wait) {
			cts->vblank.should_wait = true;
			os_thread_helper_signal_locked(&cts->vblank.event_thread);
		}
		os_thread_helper_unlock(&cts->vblank.event_thread);
	}
#endif

	return ret;
}

static VkResult
comp_target_swapchain_wait_for_present(struct comp_target *ct, time_duration_ns timeout_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);

#ifdef VK_KHR_present_wait
	if (!vk->features.present_wait) {
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	}

	// @note current frame ID is incremented by 1 to match the ID given to Vulkan, see comp_target_swapchain_present
	return vk->vkWaitForPresentKHR(vk->device, cts->swapchain.handle, (uint64_t)cts->current_frame_id, timeout_ns);
#else
	return VK_ERROR_EXTENSION_NOT_PRESENT;
#endif
}

static bool
comp_target_swapchain_check_ready(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	return cts->surface.handle != VK_NULL_HANDLE;
}


/*
 *
 * Timing member functions.
 *
 */

static void
comp_target_swapchain_calc_frame_pacing(struct comp_target *ct,
                                        int64_t *out_frame_id,
                                        int64_t *out_wake_up_time_ns,
                                        int64_t *out_desired_present_time_ns,
                                        int64_t *out_present_slop_ns,
                                        int64_t *out_predicted_display_time_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	int64_t frame_id = -1;
	int64_t wake_up_time_ns = 0;
	int64_t desired_present_time_ns = 0;
	int64_t present_slop_ns = 0;
	int64_t predicted_display_time_ns = 0;
	int64_t predicted_display_period_ns = 0;
	int64_t min_display_period_ns = 0;
	int64_t now_ns = os_monotonic_get_ns();

	u_pc_predict(cts->upc,                     //
	             now_ns,                       //
	             &frame_id,                    //
	             &wake_up_time_ns,             //
	             &desired_present_time_ns,     //
	             &present_slop_ns,             //
	             &predicted_display_time_ns,   //
	             &predicted_display_period_ns, //
	             &min_display_period_ns);      //

	cts->current_frame_id = frame_id;

	*out_frame_id = frame_id;
	*out_wake_up_time_ns = wake_up_time_ns;
	*out_desired_present_time_ns = desired_present_time_ns;
	*out_predicted_display_time_ns = predicted_display_time_ns;
	*out_present_slop_ns = present_slop_ns;
}

static void
comp_target_swapchain_mark_timing_point(struct comp_target *ct,
                                        enum comp_target_timing_point point,
                                        int64_t frame_id,
                                        int64_t when_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	assert(frame_id == cts->current_frame_id);

	switch (point) {
	case COMP_TARGET_TIMING_POINT_WAKE_UP:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_WAKE_UP, cts->current_frame_id, when_ns);
		break;
	case COMP_TARGET_TIMING_POINT_BEGIN:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_BEGIN, cts->current_frame_id, when_ns);
		break;
	case COMP_TARGET_TIMING_POINT_SUBMIT_BEGIN:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_SUBMIT_BEGIN, cts->current_frame_id, when_ns);
		break;
	case COMP_TARGET_TIMING_POINT_SUBMIT_END:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_SUBMIT_END, cts->current_frame_id, when_ns);
		break;
	default: assert(false);
	}
}

static VkResult
comp_target_swapchain_update_timings(struct comp_target *ct)
{
	COMP_TRACE_MARKER();

	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	do_update_timings_google_display_timing(cts);
	do_update_timings_vblank_thread(cts);

	return VK_SUCCESS;
}

static void
comp_target_swapchain_info_gpu(
    struct comp_target *ct, int64_t frame_id, int64_t gpu_start_ns, int64_t gpu_end_ns, int64_t when_ns)
{
	COMP_TRACE_MARKER();

	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	u_pc_info_gpu(cts->upc, frame_id, gpu_start_ns, gpu_end_ns, when_ns);
}


/*
 *
 * 'Exported' functions.
 *
 */

void
comp_target_swapchain_override_extents(struct comp_target_swapchain *cts, VkExtent2D extent)
{
	VkExtent2D old = cts->override.extent;

	COMP_INFO(                                                                  //
	    cts->base.c,                                                            //
	    "Target '%s' overrides compositor extents with (%ux%u) was (%ux%u %s)", //
	    cts->base.name,                                                         //
	    extent.width,                                                           //
	    extent.height,                                                          //
	    old.width,                                                              //
	    old.height,                                                             //
	    cts->override.compositor_extent ? "true" : "false");                    //

	cts->override.compositor_extent = true;
	cts->override.extent = extent;
}

void
comp_target_swapchain_cleanup(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	// Thread if it has been started must be stopped first.
	if (cts->vblank.has_started) {
		// Destroy also stops the thread.
		os_thread_helper_destroy(&cts->vblank.event_thread);
		cts->vblank.has_started = false;
	}

	destroy_image_views(cts);

	if (cts->swapchain.handle != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR( //
		    vk->device,            // device
		    cts->swapchain.handle, // swapchain
		    NULL);                 //
		cts->swapchain.handle = VK_NULL_HANDLE;
	}

	if (cts->surface.handle != VK_NULL_HANDLE) {
		vk->vkDestroySurfaceKHR( //
		    vk->instance,        // instance
		    cts->surface.handle, // surface
		    NULL);               //
		cts->surface.handle = VK_NULL_HANDLE;
	}

#ifdef XRT_OS_ANDROID
	// Release our ref on the ANativeWindow the surface was built from (#528).
	if (cts->android_surface.window != NULL) {
		ANativeWindow_release((ANativeWindow *)cts->android_surface.window);
		cts->android_surface.window = NULL;
	}
#endif

	target_fini_semaphores(cts);

	u_pc_destroy(&cts->upc);
}

void
comp_target_swapchain_init_and_set_fnptrs(struct comp_target_swapchain *cts,
                                          enum comp_target_display_timing_usage timing_usage)
{
	cts->timing_usage = timing_usage;
#ifdef XRT_OS_ANDROID
	cts->last_display_landscape = -1; // unknown until a rect is published (#1074)
#endif
	cts->base.check_ready = comp_target_swapchain_check_ready;
	cts->base.create_images = comp_target_swapchain_create_images;
	cts->base.has_images = comp_target_swapchain_has_images;
	cts->base.acquire = comp_target_swapchain_acquire_next_image;
	cts->base.present = comp_target_swapchain_present;
	cts->base.wait_for_present = comp_target_swapchain_wait_for_present;
	cts->base.calc_frame_pacing = comp_target_swapchain_calc_frame_pacing;
	cts->base.mark_timing_point = comp_target_swapchain_mark_timing_point;
	cts->base.update_timings = comp_target_swapchain_update_timings;
	cts->base.info_gpu = comp_target_swapchain_info_gpu;

	os_thread_helper_init(&cts->vblank.event_thread);
}
