// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3118: the pure half of "which screen is the window's home?".
 * @ingroup aux_d3d
 *
 * No Windows types, so the tie rule is unit-testable without a desktop
 * (tests_comp_hub_follow). The Win32 half — MonitorFromWindow, the rects under
 * a per-monitor-v2 pin — is `windowHomeMonitor` in d3d_scanout_helpers.hpp.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! A rect as Win32 reports it: right/bottom exclusive.
struct d3d_scanout_rect
{
	int32_t left, top, right, bottom;
};

//! The area two rects share (0 when they do not overlap).
static inline int64_t
d3d_scanout_rect_overlap(const struct d3d_scanout_rect *a, const struct d3d_scanout_rect *b)
{
	const int32_t l = a->left > b->left ? a->left : b->left;
	const int32_t t = a->top > b->top ? a->top : b->top;
	const int32_t r = a->right < b->right ? a->right : b->right;
	const int32_t bt = a->bottom < b->bottom ? a->bottom : b->bottom;
	if (r <= l || bt <= t) {
		return 0;
	}
	return (int64_t)(r - l) * (int64_t)(bt - t);
}

/*!
 * ADR-047 Amendment 2's tie rule, between the monitor the OS names as holding
 * most of the window (@p majority, from MonitorFromWindow) and the head
 * panel's monitor: the majority monitor is the home only when it holds
 * STRICTLY more of the window than the head panel; an exact tie (or the OS
 * breaking a tie the other way) goes to the head panel.
 */
static inline bool
d3d_scanout_home_majority_wins(const struct d3d_scanout_rect *window,
                               const struct d3d_scanout_rect *majority,
                               const struct d3d_scanout_rect *head)
{
	return d3d_scanout_rect_overlap(window, majority) > d3d_scanout_rect_overlap(window, head);
}

#ifdef __cplusplus
}
#endif
