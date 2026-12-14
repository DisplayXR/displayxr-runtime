// Copyright 2019-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Re-assemble a collection of composition layers submitted for a frame.
 *
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @ingroup comp_util
 */

#include "comp_layer_accum.h"
#include "util/u_misc.h"
#include "util/u_logging.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_limits.h"
#include <math.h>

// Shared implementation of accumulating a layer with only a single swapchain image.
static xrt_result_t
push_single_swapchain_layer(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	uint32_t layer_id = cla->layer_count;

	struct comp_layer *layer = &cla->layers[layer_id];
	U_ZERO_ARRAY(layer->sc_array);
	layer->sc_array[0] = xsc;
	layer->data = *data;

	cla->layer_count++;

	return XRT_SUCCESS;
}

struct xrt_swapchain *
comp_layer_get_swapchain(const struct comp_layer *cl, uint32_t swapchain_index)
{

	return cl->sc_array[swapchain_index];
}

struct xrt_swapchain *
comp_layer_get_depth_swapchain(const struct comp_layer *cl, uint32_t swapchain_index)
{

	assert(cl->data.type == XRT_LAYER_PROJECTION_DEPTH);
	return cl->sc_array[XRT_MAX_VIEWS + swapchain_index];
}

xrt_result_t
comp_layer_accum_begin(struct comp_layer_accum *cla, const struct xrt_layer_frame_data *data)
{
	cla->data = *data;
	cla->layer_count = 0;

	return XRT_SUCCESS;
}

xrt_result_t
comp_layer_accum_projection(struct comp_layer_accum *cla,
                            struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                            const struct xrt_layer_data *data)
{

	uint32_t layer_id = cla->layer_count;

	struct comp_layer *layer = &cla->layers[layer_id];
	assert(ARRAY_SIZE(layer->sc_array) >= data->view_count);
	U_ZERO_ARRAY(layer->sc_array);
	for (uint32_t i = 0; i < data->view_count; ++i) {
		layer->sc_array[i] = xsc[i];
	}
	layer->data = *data;

	cla->layer_count++;

	return XRT_SUCCESS;
}

xrt_result_t
comp_layer_accum_projection_depth(struct comp_layer_accum *cla,
                                  struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                  struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                  const struct xrt_layer_data *data)
{

	uint32_t layer_id = cla->layer_count;

	struct comp_layer *layer = &cla->layers[layer_id];
	U_ZERO_ARRAY(layer->sc_array);
	for (uint32_t i = 0; i < data->view_count; ++i) {
		layer->sc_array[i] = xsc[i];
		// Depth goes in the upper half at a FIXED offset, where
		// comp_layer_get_depth_swapchain() and the inline getter in
		// comp_layer_accum.h read it. Storing at [i + view_count] made every
		// getter return NULL whenever view_count < XRT_MAX_VIEWS (ADR-046 3a
		// is the first DisplayXR reader and found it).
		layer->sc_array[XRT_MAX_VIEWS + i] = d_xsc[i];
	}
	layer->data = *data;

	cla->layer_count++;

	return XRT_SUCCESS;
}

xrt_result_t
comp_layer_accum_quad(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_cube(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_cylinder(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_equirect1(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_equirect2(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_window_space(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_local_2d(struct comp_layer_accum *cla, struct xrt_swapchain *xsc, const struct xrt_layer_data *data)
{
	return push_single_swapchain_layer(cla, xsc, data);
}

xrt_result_t
comp_layer_accum_zone_3d(struct comp_layer_accum *cla,
                         struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                         const struct xrt_layer_data *data)
{
	// Multi-swapchain accumulate, identical to projection.
	return comp_layer_accum_projection(cla, xsc, data);
}

uint32_t
comp_layer_accum_zone_tile_rects(const struct comp_layer_accum *cla,
                                 uint32_t target_width,
                                 uint32_t target_height,
                                 struct xrt_normalized_rect *out,
                                 uint32_t max)
{
	if (target_width == 0 || target_height == 0) {
		return 0;
	}
	uint32_t count = 0;
	for (uint32_t i = 0; i < cla->layer_count && count < max; i++) {
		if (cla->layers[i].data.type != XRT_LAYER_ZONE_3D) {
			continue;
		}
		const struct xrt_rect *r = &cla->layers[i].data.zone_3d.rect;
		const float x0 = fmaxf((float)r->offset.w / (float)target_width, 0.0f);
		const float y0 = fmaxf((float)r->offset.h / (float)target_height, 0.0f);
		const float x1 = fminf((float)(r->offset.w + r->extent.w) / (float)target_width, 1.0f);
		const float y1 = fminf((float)(r->offset.h + r->extent.h) / (float)target_height, 1.0f);
		if (x1 > x0 && y1 > y0) {
			out[count++] = (struct xrt_normalized_rect){x0, y0, x1 - x0, y1 - y0};
		}
	}
	return count;
}
