// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The pure arithmetic of the Metal compositor's present feedback
 *         (#206 on macOS): CoreAnimation host time to the runtime's monotonic
 *         clock, and the refresh rate a screen reports.
 * @ingroup comp_metal
 *
 * Header-only, no Metal, no AppKit, no platform guard, so it is unit-tested on
 * every platform (tests_comp_metal_present_timing).
 *
 * **Two clocks.** `-[MTLDrawable presentedTime]` is a CFTimeInterval in the
 * host time base: mach_absolute_time in seconds, the clock CACurrentMediaTime()
 * reads. os_monotonic_get_ns() on macOS is clock_gettime(CLOCK_MONOTONIC),
 * which keeps counting while the machine sleeps; mach_absolute_time does not.
 * So the two have different epochs and drift apart across every sleep, and a
 * present time is converted by sampling BOTH clocks at the moment it is read
 * (in the presented handler, a few ms after the present at most) and carrying
 * only the short distance between the present and that moment across:
 *
 *   present_mono = mono_now - (host_now - presented)
 *
 * Over that distance the two clocks run at the same rate; no epoch, offset or
 * sleep correction is ever stored.
 *
 * The prediction itself is not here: it is the platform-neutral
 * util/comp_weave_present_feedback.h, the same code the Windows service and
 * the Android weave engine use.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Refresh rate used when the screen reports none (headless, mirrored, a
//! display whose mode has no fixed rate).
#define COMP_METAL_DEFAULT_REFRESH_HZ 60.0

//! Plausible refresh rates; a value outside is a bad read, not a rate. Same
//! range as the vblank grid (comp_vblank_grid.h, 24..500 Hz).
#define COMP_METAL_MIN_REFRESH_HZ 23.5
#define COMP_METAL_MAX_REFRESH_HZ 500.0

//! A present more than this before the moment it is read is not a present
//! time this frame produced (a stale or bogus value); it is dropped.
#define COMP_METAL_MAX_PRESENT_AGE_S 1.0

/*!
 * The present time @p presented_s (host time base, seconds) on the runtime's
 * monotonic clock, from one simultaneous sample of both clocks: @p host_now_s
 * (CACurrentMediaTime) and @p mono_now_ns (os_monotonic_get_ns), taken when
 * the present time is read.
 *
 * @return 0 when there is nothing to convert: @p presented_s is 0 or negative
 *         (Metal reports 0 for a drawable that was never shown), not finite,
 *         more than @ref COMP_METAL_MAX_PRESENT_AGE_S before @p host_now_s, or
 *         the result would not be a positive time. A present slightly AFTER
 *         the sample (the handler raced the read) converts the same way.
 */
static inline uint64_t
comp_metal_host_to_monotonic_ns(double presented_s, double host_now_s, uint64_t mono_now_ns)
{
	// `!(x > 0)` also rejects NaN.
	if (!(presented_s > 0.0) || !(host_now_s > 0.0) || mono_now_ns == 0) {
		return 0;
	}
	const double age_s = host_now_s - presented_s;
	if (!(age_s <= COMP_METAL_MAX_PRESENT_AGE_S) || !(age_s >= -COMP_METAL_MAX_PRESENT_AGE_S)) {
		return 0;
	}
	// Round to the nearest ns; |age| <= 1 s, so this fits easily.
	const int64_t age_ns = (int64_t)(age_s * 1e9 + (age_s >= 0.0 ? 0.5 : -0.5));
	if (age_ns >= 0 && (uint64_t)age_ns >= mono_now_ns) {
		return 0;
	}
	return age_ns >= 0 ? mono_now_ns - (uint64_t)age_ns : mono_now_ns + (uint64_t)(-age_ns);
}

//! Is @p hz a usable refresh rate?
static inline bool
comp_metal_refresh_plausible(double hz)
{
	return hz >= COMP_METAL_MIN_REFRESH_HZ && hz <= COMP_METAL_MAX_REFRESH_HZ;
}

/*!
 * The refresh rate to use for a screen, from what it reports:
 * @p mode_hz = CGDisplayModeGetRefreshRate of its current mode (0 on many
 * built-in and variable-rate panels), else @p max_fps =
 * NSScreen.maximumFramesPerSecond (0 when unknown), else
 * @ref COMP_METAL_DEFAULT_REFRESH_HZ. The mode's rate comes first because it is
 * the rate the panel runs at now (59.94 rather than 60, say); the maximum is
 * only the ceiling of a variable-rate panel.
 */
static inline double
comp_metal_pick_refresh_hz(double mode_hz, double max_fps)
{
	if (comp_metal_refresh_plausible(mode_hz)) {
		return mode_hz;
	}
	if (comp_metal_refresh_plausible(max_fps)) {
		return max_fps;
	}
	return COMP_METAL_DEFAULT_REFRESH_HZ;
}

#ifdef __cplusplus
}
#endif
