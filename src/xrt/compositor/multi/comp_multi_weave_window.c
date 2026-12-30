// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067) on the comp_multi weave engines: several
 *         weave windows per client, for the engines that do not weave
 *         several yet (macOS, Android): every entry point refuses, so an app
 *         keeps to its one implicit window. Desktop Linux implements them in
 *         comp_multi_weave_linux.c. The contract is in
 *         comp_multi_private.h.
 * @ingroup comp_multi
 */

#include "xrt/xrt_display_metrics.h"

#include "multi/comp_multi_private.h"

// Desktop Linux implements them in comp_multi_weave_linux.c (work package R8).
#if defined(COMP_MULTI_HAVE_WEAVE) && !(defined(XRT_OS_LINUX) && !defined(XRT_OS_ANDROID))

xrt_result_t
comp_multi_weave_window_create(struct xrt_compositor *xc,
                               uint64_t hwnd,
                               const struct xrt_weave_window_geometry *geometry,
                               uint32_t *out_window_id)
{
	(void)xc;
	(void)hwnd;
	(void)geometry;
	*out_window_id = 0;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

xrt_result_t
comp_multi_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

bool
comp_multi_weave_window_select(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	return false;
}

bool
comp_multi_weave_window_submit_empty(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	return false;
}

bool
comp_multi_weave_window_get_state(struct xrt_compositor *xc,
                                  uint32_t window_id,
                                  struct xrt_weave_window_state *out_state)
{
	(void)xc;
	(void)window_id;
	(void)out_state;
	return false;
}

uint32_t
comp_multi_weave_window_enumerate(struct xrt_compositor *xc, uint32_t *out_ids, uint32_t capacity)
{
	(void)xc;
	(void)out_ids;
	(void)capacity;
	return 0;
}

bool
comp_multi_weave_window_get_published(struct xrt_compositor *xc,
                                      uint32_t window_id,
                                      struct u_weave_window_published *out)
{
	(void)xc;
	(void)window_id;
	(void)out;
	return false;
}

bool
comp_multi_weave_window_get_metrics(struct xrt_compositor *xc, uint32_t window_id, struct xrt_window_metrics *out)
{
	(void)xc;
	(void)window_id;
	(void)out;
	return false;
}

bool
comp_multi_weave_window_get_eyes(struct xrt_compositor *xc,
                                 uint32_t window_id,
                                 int64_t at_timestamp_ns,
                                 struct xrt_eye_positions *out)
{
	(void)xc;
	(void)window_id;
	(void)at_timestamp_ns;
	(void)out;
	return false;
}

#endif // COMP_MULTI_HAVE_WEAVE
