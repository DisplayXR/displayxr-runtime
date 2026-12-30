// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion host's macOS GPU lane: global IOSurfaces by ID
 *         (conv_host_wire.h's IOSurface lane memory).
 *
 * Inputs are the service's surfaces, resolved from the ID REGISTER_IMAGE
 * carries; outputs are the host's own, created GLOBAL with the pixel format of
 * their XRT_CONV_FMT_* so the service (and the provider) can check what they
 * open. A surface reaches the provider as xrt_conv_image::handle = its
 * IOSurfaceRef (XRT_CONV_MEM_IOSURFACE's in-process meaning), owned here.
 *
 * @ingroup targets
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * A new global IOSurface of @p conv_fmt (XRT_CONV_FMT_*: the RGBA8 / BGRA8
 * family, R8, R16, R16F, R32F, RGBA16F), one plane, @p w x @p h. Returns the
 * IOSurfaceRef (owned by the caller: conv_host_iosurface_release) and its ID,
 * or NULL for an unknown format or a failed create.
 */
void *
conv_host_iosurface_create(uint32_t conv_fmt, uint32_t w, uint32_t h, uint32_t *out_id, uint64_t *out_bytes);

/*!
 * The global IOSurface @p id (owned by the caller), checked against what the
 * service described: @p w x @p h, one plane, the bytes per texel of
 * @p conv_fmt. NULL when it is not found or does not match.
 */
void *
conv_host_iosurface_lookup(uint64_t id, uint32_t conv_fmt, uint32_t w, uint32_t h);

//! Release a surface from create / lookup. NULL is a no-op.
void
conv_host_iosurface_release(void *surface);

#ifdef __cplusplus
}
#endif
