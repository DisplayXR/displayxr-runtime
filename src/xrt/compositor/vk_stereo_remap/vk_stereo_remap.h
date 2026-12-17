// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Stereo rectification of NV12 side-by-side frames in a Vulkan compute
 *         pass: the GPU twin of u_stereo_rectify's coarse-grid CPU path, with
 *         the same integer arithmetic (the output is bit-identical).
 *
 * The module owns its Vulkan instance, device and queue: it shares nothing with
 * a compositor, so it takes no compositor lock and queues nothing behind (or in
 * front of) a weave on the same VkQueue. The queue asks for LOW global
 * priority where the device offers the choice.
 *
 * One frame: the planes are copied into a mapped buffer, one submit runs the
 * two planes, the caller blocks on a fence for a bounded time, and the result
 * is read in place from host-cached memory.
 *
 * Failure is final: after a timeout, a submit error or a lost device the object
 * answers @ref VK_STEREO_REMAP_FAILED for good, and only
 * @ref vk_stereo_remap_destroy may follow. Nothing the GPU could still be using
 * is freed before it is done.
 *
 * Not thread safe: one thread at a time. No camera or IPC types in here.
 *
 * @ingroup comp_vk_stereo_remap
 */

#pragma once

#include "util/u_stereo_rectify.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vk_stereo_remap;

enum vk_stereo_remap_result
{
	VK_STEREO_REMAP_OK = 0,
	//! These maps or this frame cannot run here (nothing is broken): use the CPU.
	VK_STEREO_REMAP_UNSUPPORTED = 1,
	//! Vulkan failed or timed out: use the CPU from now on, and destroy the object.
	VK_STEREO_REMAP_FAILED = 2,
};

struct vk_stereo_remap_create_info
{
	//! Accept a software (CPU) Vulkan device. For tests: it can only be slower.
	bool allow_cpu_device;
};

//! What @ref vk_stereo_remap_create got, for one log line.
struct vk_stereo_remap_info
{
	char device_name[256];
	//! "low", or "default" when the device offers no (or refused a) global priority.
	const char *priority;
	uint32_t queue_family;
	//! VkMemoryPropertyFlags of the buffer the CPU writes / reads.
	uint32_t upload_memory_flags, readback_memory_flags;
	bool timestamps; //!< gpu_ns is measured
};

//! One NV12 side-by-side frame in CPU memory.
struct vk_stereo_remap_frame
{
	uint32_t width, height; //!< of the side-by-side luma plane
	const uint8_t *planes[2];
	uint32_t pitches[2];
};

struct vk_stereo_remap_stats
{
	int64_t cpu_ns;        //!< thread CPU time of the whole call; 0 = no such clock
	int64_t cpu_submit_ns; //!< of which the upload and the submit
	int64_t gpu_ns;        //!< GPU time between the pass's timestamps; 0 = unknown
};

/*!
 * Create the instance, the device and the pipelines. Slow (shader compile): not
 * under a lock anybody else needs. @p ci may be NULL.
 * @return false when there is no suitable Vulkan device (nothing is kept).
 */
bool
vk_stereo_remap_create(const struct vk_stereo_remap_create_info *ci, struct vk_stereo_remap **out);

void
vk_stereo_remap_get_info(const struct vk_stereo_remap *r, struct vk_stereo_remap_info *out);

/*!
 * Take over the maps of an NV12 pair ([0] luma, [1] chroma), copied here, as
 * generation @p gen (non-zero). Call it when the maps change, between two
 * frames. UNSUPPORTED = maps without a grid, or a width that does not pack into
 * whole words; the object then holds no maps until the next accepted ones.
 */
enum vk_stereo_remap_result
vk_stereo_remap_set_maps(struct vk_stereo_remap *r, const struct u_stereo_rectify_lut lut[2], uint64_t gen);

//! Generation of the maps in force, 0 = none.
uint64_t
vk_stereo_remap_maps_generation(const struct vk_stereo_remap *r);

/*!
 * Rectify @p in with the maps of generation @p gen, and wait for it. A
 * generation other than the one in force is UNSUPPORTED: never old maps.
 * On OK @p out points into this object's host-cached memory, valid until the
 * next run, set_maps or destroy. @p stats may be NULL.
 */
enum vk_stereo_remap_result
vk_stereo_remap_run(struct vk_stereo_remap *r,
                    uint64_t gen,
                    const struct vk_stereo_remap_frame *in,
                    struct vk_stereo_remap_frame *out,
                    struct vk_stereo_remap_stats *stats);

/*!
 * Free everything (NULL is fine). After a timeout this waits, bounded, for the
 * GPU to finish; if it does not, the Vulkan objects are left alone rather than
 * freed under it.
 */
void
vk_stereo_remap_destroy(struct vk_stereo_remap **r_ptr);

//! The calling thread's CPU time in ns, 0 where there is no such clock.
int64_t
vk_stereo_remap_thread_cpu_ns(void);

/*
 * Tests only: make the next calls fail the way a driver would.
 */
enum vk_stereo_remap_fault
{
	VK_STEREO_REMAP_FAULT_NONE = 0,
	VK_STEREO_REMAP_FAULT_CREATE = 1,
	VK_STEREO_REMAP_FAULT_SUBMIT = 2,
	//! Really submitted, then not waited for: teardown meets work in flight.
	VK_STEREO_REMAP_FAULT_TIMEOUT = 3,
	VK_STEREO_REMAP_FAULT_DEVICE_LOST = 4,
};

//! In force in the whole process until set back to NONE.
void
vk_stereo_remap_test_set_fault(enum vk_stereo_remap_fault fault);

#ifdef __cplusplus
}
#endif
