// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave v27 (ADR-067) on the D3D11 service: several weave windows
 *         per client. Not implemented yet: every entry point refuses, so an app
 *         keeps to its one implicit window. Work package R3 replaces these
 *         bodies; the contract is in comp_d3d11_service.h.
 * @ingroup comp_d3d11_service
 */

#include "comp_d3d11_service.h"

#include "xrt/xrt_display_metrics.h"

xrt_result_t
comp_d3d11_service_weave_window_create(struct xrt_compositor *xc,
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
comp_d3d11_service_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	return XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

bool
comp_d3d11_service_weave_window_select(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	return false;
}

bool
comp_d3d11_service_weave_window_submit_empty(struct xrt_compositor *xc, uint32_t window_id)
{
	(void)xc;
	(void)window_id;
	return false;
}

bool
comp_d3d11_service_weave_window_get_state(struct xrt_compositor *xc,
                                          uint32_t window_id,
                                          struct xrt_weave_window_state *out_state)
{
	(void)xc;
	(void)window_id;
	(void)out_state;
	return false;
}
