// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera v10: a stream's D3D11 texture ring (Windows).
 *
 * Three shared textures on the client's adapter, a ready fence the service
 * signals after each upload and a release fence the client signals after its
 * last read. The service never waits on the release fence: a slot whose last
 * acquired frame is not released yet is skipped. A ring is not thread-safe: the
 * caller serialises (the stereo camera manager lock). @ref scam_d3d11_device_get
 * is thread-safe and is the slow part: call it without that lock.
 * @ingroup ipc_server
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCAM_D3D11_RING_SLOTS 3

struct scam_d3d11_device;
struct scam_d3d11_ring;

/*!
 * The service's device on @p adapter_luid (0 = the default adapter), made on
 * first use and kept for the process's life; also compiles the same-GPU
 * path's shaders once. NULL on failure.
 */
struct scam_d3d11_device *
scam_d3d11_device_get(uint64_t adapter_luid);

//! @p format: enum xrt_stereo_camera_format. NULL on failure (or a NULL @p device).
struct scam_d3d11_ring *
scam_d3d11_ring_create(struct scam_d3d11_device *device, uint32_t format, uint32_t width, uint32_t height);

void
scam_d3d11_ring_destroy(struct scam_d3d11_ring *r);

/*!
 * Copy one frame (the stream's shared-memory layout: planes back to back at
 * @p row_pitch) into texture @p slot and signal the ready fence. Returns the
 * ready value, or 0 when @p slot is still read by the client (skip the frame).
 */
uint64_t
scam_d3d11_ring_upload(struct scam_d3d11_ring *r, uint32_t slot, const uint8_t *data, uint32_t row_pitch);

/*!
 * Same-GPU path: draw a remapped frame's planes (@p planes: R8_UINT Y and
 * R8G8_UINT UV textures on @p device, an ID3D11Device) into NV12 texture
 * @p slot on that device and signal the ready fence there, with no CPU copy.
 * @p out_value: the ready value. Returns 1 = drawn, 0 = @p slot is still read
 * by the client (skip the frame), -1 = this path is not available (another
 * adapter, no NV12 render target support): use @ref scam_d3d11_ring_upload.
 */
int
scam_d3d11_ring_draw_planes(
    struct scam_d3d11_ring *r, uint32_t slot, void *device, void *planes[2], uint64_t *out_value);

//! The ring's device was removed (a GPU reset): nothing it writes reaches the client.
bool
scam_d3d11_ring_lost(const struct scam_d3d11_ring *r);

//! The client acquired the frame of @p value from @p slot: not rewritten until released.
void
scam_d3d11_ring_acquired(struct scam_d3d11_ring *r, uint32_t slot, uint64_t value);

/*!
 * The adapter, DXGI format and the shared NT handles, owned by the ring:
 * [0..2] = textures, [3] = ready fence, [4] = release fence.
 */
void
scam_d3d11_ring_describe(const struct scam_d3d11_ring *r,
                         uint64_t *out_luid,
                         uint32_t *out_dxgi_format,
                         void *out_handles[SCAM_D3D11_RING_SLOTS + 2]);

#ifdef __cplusplus
}
#endif
