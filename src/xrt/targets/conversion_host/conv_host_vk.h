// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion host's POSIX GPU lane: a minimal Vulkan device on the
 *         service's adapter that allocates the host's GPU outputs.
 *
 * The service passes its device as --adapter-luid, the Vulkan deviceUUID folded
 * by conv_host_wire_adapter_id_from_uuid; the host enumerates the physical
 * devices, folds each UUID the same way and opens the one that matches (never
 * another: OPAQUE_FD memory only imports on the device that exported it).
 *
 * Outputs are VkBuffers in conv_host_wire.h's POSIX lane memory: created with
 * exactly CONV_HOST_WIRE_VK_BUFFER_USAGE, in the first DEVICE_LOCAL memory type,
 * not dedicated, exported as OPAQUE_FD. The provider writes them through its own
 * API (CUDA external memory); the host never records a command on this device.
 *
 * @ingroup targets
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct conv_host_vk;

//! One exported output buffer.
struct conv_host_vk_buffer
{
	uint64_t buffer; //!< VkBuffer
	uint64_t memory; //!< VkDeviceMemory
	int fd;          //!< the export, owned here (closed by conv_host_vk_free); -1 = none
	uint64_t allocation_size;
};

/*!
 * Open the device whose folded deviceUUID is @p adapter_id. NULL (with
 * @p reason) when Vulkan, the device or OPAQUE_FD export is missing: the host
 * then serves the CPU lane only.
 */
struct conv_host_vk *
conv_host_vk_create(uint64_t adapter_id, char *reason, size_t reason_size);

void
conv_host_vk_destroy(struct conv_host_vk **vk_ptr);

const char *
conv_host_vk_device_name(const struct conv_host_vk *vk);

//! Allocate and export a buffer of at least @p size bytes. False on failure (*out untouched).
bool
conv_host_vk_alloc(struct conv_host_vk *vk, uint64_t size, struct conv_host_vk_buffer *out);

//! Free @p b (and close its fd); safe on a zeroed / already freed buffer.
void
conv_host_vk_free(struct conv_host_vk *vk, struct conv_host_vk_buffer *b);

#ifdef __cplusplus
}
#endif
