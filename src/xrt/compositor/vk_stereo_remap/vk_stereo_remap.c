// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Stereo rectification in a Vulkan compute pass (see the header).
 * @ingroup comp_vk_stereo_remap
 */

#include "vk_stereo_remap/vk_stereo_remap.h"

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_compiler.h"
#include "xrt/xrt_vulkan_includes.h"

#include "util/u_logging.h"
#include "util/u_misc.h"

#include "shaders/stereo_remap.comp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_WINDOWS
#include "xrt/xrt_windows.h"
#else
#include <time.h>
#endif

/*!
 * How long one frame may take before the GPU path is given up. Far above a
 * healthy pass even behind a busy weave, and short enough that the one frame
 * that pays it is a hiccup, not a stall.
 */
#define FRAME_TIMEOUT_NS (50ull * 1000 * 1000)

//! How long destroy waits for work that timed out before it leaves the objects alone.
#define TEARDOWN_TIMEOUT_NS (2000ull * 1000 * 1000)

#define LOCAL_SIZE 8u

//! The shader's push constants.
struct push
{
	uint32_t words, rows, plane_off, eye_w;
	uint32_t node_off, gw, gh, shift;
	uint32_t valid_off, valid_stride, all_valid;
};

struct buffer
{
	VkBuffer buffer;
	VkDeviceMemory memory;
	VkDeviceSize size;
	void *map;
	VkMemoryPropertyFlags flags;
};

enum
{
	BUF_SRC = 0,
	BUF_NODES,
	BUF_VALID,
	BUF_DST,
	BUF_COUNT,
};

// clang-format off
#define INSTANCE_FUNCS(X) \
	X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)

#define DEVICE_FUNCS(X) \
	X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkDestroyBuffer) \
	X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) \
	X(vkMapMemory) X(vkInvalidateMappedMemoryRanges) X(vkCreateShaderModule) \
	X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
	X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateComputePipelines) \
	X(vkDestroyPipeline) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
	X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateCommandPool) \
	X(vkDestroyCommandPool) X(vkResetCommandPool) X(vkAllocateCommandBuffers) \
	X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBindPipeline) \
	X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdPipelineBarrier) \
	X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) X(vkWaitForFences) X(vkQueueSubmit) \
	X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults) X(vkCmdResetQueryPool) \
	X(vkCmdWriteTimestamp)
// clang-format on

struct vk_stereo_remap
{
	VkInstance instance;
	VkPhysicalDevice physical;
	VkDevice device;
	VkQueue queue;
	VkPhysicalDeviceMemoryProperties memory_props;
	struct vk_stereo_remap_info info;

	VkDescriptorSetLayout set_layout;
	VkPipelineLayout pipeline_layout;
	VkPipeline pipeline[2]; //!< [0] luma, [1] CbCr
	VkDescriptorPool descriptor_pool;
	VkDescriptorSet set;
	VkCommandPool command_pool;
	VkCommandBuffer cmd; //!< recorded per maps, submitted once per frame
	VkFence fence;
	VkQueryPool queries; //!< NULL = no timestamps
	double timestamp_period;
	uint64_t timestamp_mask;

	struct buffer buf[BUF_COUNT];

	uint32_t width, height; //!< the frame size of the maps in force
	uint64_t maps_gen;      //!< 0 = no maps
	bool failed;
	bool in_flight; //!< a submit was not seen to finish

#define X(name) PFN_##name name;
	INSTANCE_FUNCS(X)
	DEVICE_FUNCS(X)
#undef X
};

static volatile int32_t g_fault; // tests only

void
vk_stereo_remap_test_set_fault(enum vk_stereo_remap_fault fault)
{
	g_fault = (int32_t)fault;
}

static bool
fault_is(enum vk_stereo_remap_fault fault)
{
	return g_fault == (int32_t)fault;
}

int64_t
vk_stereo_remap_thread_cpu_ns(void)
{
#ifdef XRT_OS_WINDOWS
	FILETIME created, exited, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
		return 0;
	}
	const uint64_t k = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
	const uint64_t u = ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
	return (int64_t)((k + u) * 100);
#else
	struct timespec ts;
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#endif
}


/*
 *
 * Instance and device.
 *
 */

static bool
has_extension(const VkExtensionProperties *exts, uint32_t count, const char *name)
{
	for (uint32_t i = 0; i < count; i++) {
		if (strcmp(exts[i].extensionName, name) == 0) {
			return true;
		}
	}
	return false;
}

static bool
create_instance(struct vk_stereo_remap *r)
{
	PFN_vkCreateInstance create = (PFN_vkCreateInstance)vkGetInstanceProcAddr(NULL, "vkCreateInstance");
	PFN_vkEnumerateInstanceExtensionProperties enumerate =
	    (PFN_vkEnumerateInstanceExtensionProperties)vkGetInstanceProcAddr(NULL,
	                                                                      "vkEnumerateInstanceExtensionProperties");
	if (create == NULL || enumerate == NULL) {
		return false;
	}

	const char *names[2];
	uint32_t name_count = 0;
	VkInstanceCreateFlags flags = 0;
	uint32_t count = 0;
	if (enumerate(NULL, &count, NULL) == VK_SUCCESS && count > 0) {
		VkExtensionProperties *exts = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, count);
		if (exts != NULL && enumerate(NULL, &count, exts) >= VK_SUCCESS) {
			// VK_KHR_global_priority needs it on a 1.0 instance.
			if (has_extension(exts, count, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
				names[name_count++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
			}
#ifdef VK_KHR_portability_enumeration
			// MoltenVK is only listed to those who ask.
			if (has_extension(exts, count, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
				names[name_count++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
				flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
			}
#endif
		}
		free(exts);
	}

	const VkApplicationInfo app = {
	    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
	    .pApplicationName = "DisplayXR stereo remap",
	    .apiVersion = VK_API_VERSION_1_0,
	};
	const VkInstanceCreateInfo ci = {
	    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
	    .flags = flags,
	    .pApplicationInfo = &app,
	    .enabledExtensionCount = name_count,
	    .ppEnabledExtensionNames = names,
	};
	if (create(&ci, NULL, &r->instance) != VK_SUCCESS) {
		r->instance = VK_NULL_HANDLE;
		return false;
	}

	bool ok = true;
#define X(name)                                                                                                        \
	r->name = (PFN_##name)vkGetInstanceProcAddr(r->instance, #name);                                               \
	ok = ok && r->name != NULL;
	INSTANCE_FUNCS(X)
#undef X
	return ok;
}

/*!
 * A compute queue family of @p pd: one without graphics where there is one, so
 * the pass does not even share the hardware queue the weave runs on.
 */
static bool
pick_queue_family(struct vk_stereo_remap *r, VkPhysicalDevice pd, uint32_t *out_family, uint32_t *out_ts_bits)
{
	VkQueueFamilyProperties fams[16];
	uint32_t count = ARRAY_SIZE(fams);
	r->vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, fams);
	bool found = false;
	for (uint32_t i = 0; i < count; i++) {
		if (fams[i].queueCount == 0 || (fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0) {
			continue;
		}
		const bool only = (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0;
		if (!found || only) {
			*out_family = i;
			*out_ts_bits = fams[i].timestampValidBits;
			found = true;
		}
		if (only) {
			break;
		}
	}
	return found;
}

static VkResult
create_device(struct vk_stereo_remap *r, const char *priority_ext, bool portability)
{
	const VkDeviceQueueGlobalPriorityCreateInfoEXT global = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_EXT,
	    .globalPriority = VK_QUEUE_GLOBAL_PRIORITY_LOW_EXT,
	};
	const float priority = 0.0f;
	const VkDeviceQueueCreateInfo qci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
	    .pNext = priority_ext != NULL ? &global : NULL,
	    .queueFamilyIndex = r->info.queue_family,
	    .queueCount = 1,
	    .pQueuePriorities = &priority,
	};
	const char *names[2];
	uint32_t name_count = 0;
	if (priority_ext != NULL) {
		names[name_count++] = priority_ext;
	}
	if (portability) {
		names[name_count++] = "VK_KHR_portability_subset";
	}
	const VkDeviceCreateInfo ci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
	    .queueCreateInfoCount = 1,
	    .pQueueCreateInfos = &qci,
	    .enabledExtensionCount = name_count,
	    .ppEnabledExtensionNames = names,
	};
	VkResult ret = r->vkCreateDevice(r->physical, &ci, NULL, &r->device);
	if (ret != VK_SUCCESS) {
		r->device = VK_NULL_HANDLE;
	}
	return ret;
}

static bool
pick_and_create_device(struct vk_stereo_remap *r, bool allow_cpu_device)
{
	VkPhysicalDevice pds[8];
	uint32_t count = ARRAY_SIZE(pds);
	if (r->vkEnumeratePhysicalDevices(r->instance, &count, pds) < VK_SUCCESS || count == 0) {
		return false;
	}
	uint32_t ts_bits = 0;
	for (uint32_t i = 0; i < count && r->physical == VK_NULL_HANDLE; i++) {
		VkPhysicalDeviceProperties props;
		r->vkGetPhysicalDeviceProperties(pds[i], &props);
		if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !allow_cpu_device) {
			continue;
		}
		if (!pick_queue_family(r, pds[i], &r->info.queue_family, &ts_bits)) {
			continue;
		}
		r->physical = pds[i];
		r->timestamp_period = props.limits.timestampPeriod;
		snprintf(r->info.device_name, sizeof(r->info.device_name), "%s", props.deviceName);
	}
	if (r->physical == VK_NULL_HANDLE) {
		return false;
	}
	r->info.timestamps = ts_bits > 0 && r->timestamp_period > 0.0;
	r->timestamp_mask = ts_bits >= 64 ? UINT64_MAX : (1ull << ts_bits) - 1;
	r->vkGetPhysicalDeviceMemoryProperties(r->physical, &r->memory_props);

	const char *priority_ext = NULL;
	bool portability = false;
	uint32_t n = 0;
	if (r->vkEnumerateDeviceExtensionProperties(r->physical, NULL, &n, NULL) == VK_SUCCESS && n > 0) {
		VkExtensionProperties *exts = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, n);
		if (exts != NULL &&
		    r->vkEnumerateDeviceExtensionProperties(r->physical, NULL, &n, exts) >= VK_SUCCESS) {
			if (has_extension(exts, n, VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME)) {
				priority_ext = VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME;
			} else if (has_extension(exts, n, "VK_KHR_global_priority")) {
				priority_ext = "VK_KHR_global_priority"; // the same struct
			}
			portability = has_extension(exts, n, "VK_KHR_portability_subset");
		}
		free(exts);
	}
	r->info.priority = "default";
	if (priority_ext != NULL && create_device(r, priority_ext, portability) == VK_SUCCESS) {
		r->info.priority = "low";
	}
	if (r->device == VK_NULL_HANDLE && create_device(r, NULL, portability) != VK_SUCCESS) {
		return false;
	}

	bool ok = true;
#define X(name)                                                                                                        \
	r->name = (PFN_##name)r->vkGetDeviceProcAddr(r->device, #name);                                                \
	ok = ok && r->name != NULL;
	DEVICE_FUNCS(X)
#undef X
	if (ok) {
		r->vkGetDeviceQueue(r->device, r->info.queue_family, 0, &r->queue);
	}
	return ok;
}


/*
 *
 * Buffers.
 *
 */

//! A memory type of @p bits with all of @p want and none of @p avoid, or -1.
static int32_t
find_memory_type(const struct vk_stereo_remap *r,
                 uint32_t bits,
                 VkMemoryPropertyFlags want,
                 VkMemoryPropertyFlags avoid)
{
	for (uint32_t i = 0; i < r->memory_props.memoryTypeCount; i++) {
		const VkMemoryPropertyFlags f = r->memory_props.memoryTypes[i].propertyFlags;
		if ((bits & (1u << i)) != 0 && (f & want) == want && (f & avoid) == 0) {
			return (int32_t)i;
		}
	}
	return -1;
}

static void
buffer_destroy(struct vk_stereo_remap *r, struct buffer *b)
{
	if (b->buffer != VK_NULL_HANDLE) {
		r->vkDestroyBuffer(r->device, b->buffer, NULL);
	}
	if (b->memory != VK_NULL_HANDLE) {
		r->vkFreeMemory(r->device, b->memory, NULL); // unmaps
	}
	U_ZERO(b);
}

/*!
 * A mapped storage buffer of at least @p size bytes; an existing one that fits
 * exactly is kept. @p readback: the CPU reads it, so it must be host-cached.
 */
static bool
buffer_ensure(struct vk_stereo_remap *r, struct buffer *b, VkDeviceSize size, bool readback)
{
	if (b->buffer != VK_NULL_HANDLE && b->size == size) {
		return true;
	}
	buffer_destroy(r, b);
	const VkBufferCreateInfo ci = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .size = size,
	    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (r->vkCreateBuffer(r->device, &ci, NULL, &b->buffer) != VK_SUCCESS) {
		b->buffer = VK_NULL_HANDLE;
		return false;
	}
	VkMemoryRequirements req;
	r->vkGetBufferMemoryRequirements(r->device, b->buffer, &req);

	const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
	const VkMemoryPropertyFlags coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	const VkMemoryPropertyFlags dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
	const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
	int32_t type = -1;
	if (readback) {
		type = find_memory_type(r, req.memoryTypeBits, vis | cached | coh, 0);
		type = type >= 0 ? type : find_memory_type(r, req.memoryTypeBits, vis | cached, 0);
	} else {
		// Only written by the CPU: no cache to snoop, if there is the choice.
		type = find_memory_type(r, req.memoryTypeBits, dev | vis | coh, cached);
		type = type >= 0 ? type : find_memory_type(r, req.memoryTypeBits, dev | vis | coh, 0);
		type = type >= 0 ? type : find_memory_type(r, req.memoryTypeBits, vis | coh, 0);
	}
	if (type < 0) {
		buffer_destroy(r, b);
		return false;
	}
	const VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = req.size,
	    .memoryTypeIndex = (uint32_t)type,
	};
	if (r->vkAllocateMemory(r->device, &ai, NULL, &b->memory) != VK_SUCCESS) {
		b->memory = VK_NULL_HANDLE;
		buffer_destroy(r, b);
		return false;
	}
	if (r->vkBindBufferMemory(r->device, b->buffer, b->memory, 0) != VK_SUCCESS ||
	    r->vkMapMemory(r->device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->map) != VK_SUCCESS) {
		buffer_destroy(r, b);
		return false;
	}
	b->size = size;
	b->flags = r->memory_props.memoryTypes[type].propertyFlags;
	return true;
}


/*
 *
 * Pipelines and the fixed objects.
 *
 */

static bool
create_pipelines(struct vk_stereo_remap *r)
{
	VkDescriptorSetLayoutBinding bindings[BUF_COUNT];
	for (uint32_t i = 0; i < BUF_COUNT; i++) {
		bindings[i] = (VkDescriptorSetLayoutBinding){
		    .binding = i,
		    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		    .descriptorCount = 1,
		    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
		};
	}
	const VkDescriptorSetLayoutCreateInfo slci = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
	    .bindingCount = BUF_COUNT,
	    .pBindings = bindings,
	};
	if (r->vkCreateDescriptorSetLayout(r->device, &slci, NULL, &r->set_layout) != VK_SUCCESS) {
		return false;
	}
	const VkPushConstantRange range = {
	    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	    .size = sizeof(struct push),
	};
	const VkPipelineLayoutCreateInfo plci = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
	    .setLayoutCount = 1,
	    .pSetLayouts = &r->set_layout,
	    .pushConstantRangeCount = 1,
	    .pPushConstantRanges = &range,
	};
	if (r->vkCreatePipelineLayout(r->device, &plci, NULL, &r->pipeline_layout) != VK_SUCCESS) {
		return false;
	}

	const VkShaderModuleCreateInfo smci = {
	    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	    .codeSize = sizeof(shaders_stereo_remap_comp),
	    .pCode = shaders_stereo_remap_comp,
	};
	VkShaderModule module = VK_NULL_HANDLE;
	if (r->vkCreateShaderModule(r->device, &smci, NULL, &module) != VK_SUCCESS) {
		return false;
	}
	const VkSpecializationMapEntry entry = {.constantID = 0, .offset = 0, .size = sizeof(uint32_t)};
	const uint32_t channels[2] = {1, 2};
	VkSpecializationInfo spec[2];
	VkComputePipelineCreateInfo cpci[2];
	for (uint32_t i = 0; i < 2; i++) {
		spec[i] = (VkSpecializationInfo){
		    .mapEntryCount = 1,
		    .pMapEntries = &entry,
		    .dataSize = sizeof(uint32_t),
		    .pData = &channels[i],
		};
		cpci[i] = (VkComputePipelineCreateInfo){
		    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		    .stage =
		        {
		            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
		            .module = module,
		            .pName = "main",
		            .pSpecializationInfo = &spec[i],
		        },
		    .layout = r->pipeline_layout,
		};
	}
	VkResult ret = r->vkCreateComputePipelines(r->device, VK_NULL_HANDLE, 2, cpci, NULL, r->pipeline);
	r->vkDestroyShaderModule(r->device, module, NULL);
	return ret == VK_SUCCESS;
}

static bool
create_frame_objects(struct vk_stereo_remap *r)
{
	const VkDescriptorPoolSize ps = {
	    .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
	    .descriptorCount = BUF_COUNT,
	};
	const VkDescriptorPoolCreateInfo dpci = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
	    .maxSets = 1,
	    .poolSizeCount = 1,
	    .pPoolSizes = &ps,
	};
	if (r->vkCreateDescriptorPool(r->device, &dpci, NULL, &r->descriptor_pool) != VK_SUCCESS) {
		return false;
	}
	const VkDescriptorSetAllocateInfo dsai = {
	    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
	    .descriptorPool = r->descriptor_pool,
	    .descriptorSetCount = 1,
	    .pSetLayouts = &r->set_layout,
	};
	const VkCommandPoolCreateInfo cpci = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .queueFamilyIndex = r->info.queue_family,
	};
	const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if (r->vkAllocateDescriptorSets(r->device, &dsai, &r->set) != VK_SUCCESS ||
	    r->vkCreateCommandPool(r->device, &cpci, NULL, &r->command_pool) != VK_SUCCESS ||
	    r->vkCreateFence(r->device, &fci, NULL, &r->fence) != VK_SUCCESS) {
		return false;
	}
	const VkCommandBufferAllocateInfo cbai = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = r->command_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	if (r->vkAllocateCommandBuffers(r->device, &cbai, &r->cmd) != VK_SUCCESS) {
		return false;
	}
	if (r->info.timestamps) {
		const VkQueryPoolCreateInfo qpci = {
		    .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
		    .queryType = VK_QUERY_TYPE_TIMESTAMP,
		    .queryCount = 2,
		};
		if (r->vkCreateQueryPool(r->device, &qpci, NULL, &r->queries) != VK_SUCCESS) {
			r->queries = VK_NULL_HANDLE;
			r->info.timestamps = false;
		}
	}
	return true;
}

bool
vk_stereo_remap_create(const struct vk_stereo_remap_create_info *ci, struct vk_stereo_remap **out)
{
	*out = NULL;
	if (fault_is(VK_STEREO_REMAP_FAULT_CREATE)) {
		return false;
	}
	struct vk_stereo_remap *r = U_TYPED_CALLOC(struct vk_stereo_remap);
	if (r == NULL) {
		return false;
	}
	bool ok = create_instance(r) && pick_and_create_device(r, ci != NULL && ci->allow_cpu_device) &&
	          create_pipelines(r) && create_frame_objects(r);
	// Probe the memory types now: no host-cached memory = no point in going on.
	ok = ok && buffer_ensure(r, &r->buf[BUF_SRC], 256, false) && buffer_ensure(r, &r->buf[BUF_DST], 256, true);
	if (!ok) {
		vk_stereo_remap_destroy(&r);
		return false;
	}
	r->info.upload_memory_flags = r->buf[BUF_SRC].flags;
	r->info.readback_memory_flags = r->buf[BUF_DST].flags;
	*out = r;
	return true;
}

void
vk_stereo_remap_get_info(const struct vk_stereo_remap *r, struct vk_stereo_remap_info *out)
{
	*out = r->info;
}

void
vk_stereo_remap_destroy(struct vk_stereo_remap **r_ptr)
{
	struct vk_stereo_remap *r = *r_ptr;
	if (r == NULL) {
		return;
	}
	*r_ptr = NULL;
	if (r->in_flight) {
		// Success, or a lost device: either way the GPU no longer runs it.
		if (r->vkWaitForFences(r->device, 1, &r->fence, VK_TRUE, TEARDOWN_TIMEOUT_NS) == VK_TIMEOUT) {
			U_LOG_W(
			    "stereo remap (Vulkan): the GPU still has not finished — its objects are left allocated");
			free(r);
			return;
		}
	}
	// Destroying a NULL handle is a no-op; only the function pointers may be missing.
	if (r->device != VK_NULL_HANDLE && r->queue != VK_NULL_HANDLE) {
		for (uint32_t i = 0; i < BUF_COUNT; i++) {
			buffer_destroy(r, &r->buf[i]);
		}
		r->vkDestroyQueryPool(r->device, r->queries, NULL);
		r->vkDestroyFence(r->device, r->fence, NULL);
		r->vkDestroyCommandPool(r->device, r->command_pool, NULL);
		r->vkDestroyDescriptorPool(r->device, r->descriptor_pool, NULL);
		r->vkDestroyPipeline(r->device, r->pipeline[0], NULL);
		r->vkDestroyPipeline(r->device, r->pipeline[1], NULL);
		r->vkDestroyPipelineLayout(r->device, r->pipeline_layout, NULL);
		r->vkDestroyDescriptorSetLayout(r->device, r->set_layout, NULL);
	}
	if (r->device != VK_NULL_HANDLE && r->vkDestroyDevice != NULL) {
		r->vkDestroyDevice(r->device, NULL);
	}
	if (r->instance != VK_NULL_HANDLE && r->vkDestroyInstance != NULL) {
		r->vkDestroyInstance(r->instance, NULL);
	}
	free(r);
}


/*
 *
 * Maps.
 *
 */

//! Words per row of @p lut's validity bits, as the shader reads them.
static uint32_t
valid_words(const struct u_stereo_rectify_lut *lut)
{
	return (lut->width + 31) / 32;
}

static size_t
node_count(const struct u_stereo_rectify_lut *lut)
{
	return (size_t)2 * lut->gw * lut->gh;
}

static bool
maps_fit(const struct u_stereo_rectify_lut lut[2])
{
	for (uint32_t i = 0; i < 2; i++) {
		if (lut[i].grid < 4 || lut[i].gxy == NULL || lut[i].valid_bits == NULL || lut[i].height < 2) {
			return false;
		}
	}
	// A multiple of 8 luma samples = whole words per eye, in both planes.
	return lut[0].width % 8 == 0 && lut[0].width >= 16 && lut[0].sub == 1 && lut[1].sub == 2 &&
	       lut[1].width * 2 == lut[0].width && lut[1].height * 2 == lut[0].height;
}

//! Record the (one) command buffer for the maps in @p lut.
static bool
record(struct vk_stereo_remap *r, const struct u_stereo_rectify_lut lut[2])
{
	if (r->vkResetCommandPool(r->device, r->command_pool, 0) != VK_SUCCESS) {
		return false;
	}
	const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	if (r->vkBeginCommandBuffer(r->cmd, &bi) != VK_SUCCESS) {
		return false;
	}
	if (r->queries != VK_NULL_HANDLE) {
		r->vkCmdResetQueryPool(r->cmd, r->queries, 0, 2);
		r->vkCmdWriteTimestamp(r->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, r->queries, 0);
	}
	r->vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->pipeline_layout, 0, 1, &r->set, 0, NULL);
	for (uint32_t i = 0; i < 2; i++) {
		const struct push p = {
		    .words = lut[0].width / 4, // both planes: the same bytes per row
		    .rows = lut[i].height,
		    .plane_off = i == 0 ? 0 : lut[0].width / 4 * lut[0].height,
		    .eye_w = lut[i].width / 2,
		    .node_off = i == 0 ? 0 : (uint32_t)node_count(&lut[0]),
		    .gw = lut[i].gw,
		    .gh = lut[i].gh,
		    .shift = lut[i].grid_shift,
		    .valid_off = i == 0 ? 0 : valid_words(&lut[0]) * lut[0].height,
		    .valid_stride = valid_words(&lut[i]),
		    .all_valid = lut[i].valid == lut[i].width * lut[i].height ? 1u : 0u,
		};
		r->vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->pipeline[i]);
		r->vkCmdPushConstants(r->cmd, r->pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
		r->vkCmdDispatch(r->cmd, (p.words + LOCAL_SIZE - 1) / LOCAL_SIZE,
		                 (p.rows + LOCAL_SIZE - 1) / LOCAL_SIZE, 1);
	}
	const VkMemoryBarrier to_host = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
	};
	r->vkCmdPipelineBarrier(r->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
	                        &to_host, 0, NULL, 0, NULL);
	if (r->queries != VK_NULL_HANDLE) {
		r->vkCmdWriteTimestamp(r->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, r->queries, 1);
	}
	return r->vkEndCommandBuffer(r->cmd) == VK_SUCCESS;
}

enum vk_stereo_remap_result
vk_stereo_remap_set_maps(struct vk_stereo_remap *r, const struct u_stereo_rectify_lut lut[2], uint64_t gen)
{
	if (r->failed) {
		return VK_STEREO_REMAP_FAILED;
	}
	r->maps_gen = 0;
	if (gen == 0 || !maps_fit(lut)) {
		return VK_STEREO_REMAP_UNSUPPORTED;
	}
	// Every run waited for its frame, so the GPU reads none of this now.
	const uint32_t W = lut[0].width, H = lut[0].height;
	const VkDeviceSize frame = (VkDeviceSize)W * H + (VkDeviceSize)W * (H / 2);
	const size_t n0 = node_count(&lut[0]), n1 = node_count(&lut[1]);
	const size_t v0 = (size_t)valid_words(&lut[0]) * H, v1 = (size_t)valid_words(&lut[1]) * (H / 2);
	if (!buffer_ensure(r, &r->buf[BUF_SRC], frame, false) ||
	    !buffer_ensure(r, &r->buf[BUF_NODES], (n0 + n1) * 2 * sizeof(int32_t), false) ||
	    !buffer_ensure(r, &r->buf[BUF_VALID], (v0 + v1) * sizeof(uint32_t), false) ||
	    !buffer_ensure(r, &r->buf[BUF_DST], frame, true)) {
		r->failed = true;
		return VK_STEREO_REMAP_FAILED;
	}

	int32_t *nodes = (int32_t *)r->buf[BUF_NODES].map;
	memcpy(nodes, lut[0].gxy, n0 * 2 * sizeof(int32_t));
	memcpy(nodes + 2 * n0, lut[1].gxy, n1 * 2 * sizeof(int32_t));
	// The validity bits, one byte-packed row (LSB first) into each word-aligned one.
	uint8_t *vb = (uint8_t *)r->buf[BUF_VALID].map;
	memset(vb, 0, (v0 + v1) * sizeof(uint32_t));
	for (uint32_t i = 0; i < 2; i++) {
		const size_t from = (lut[i].width + 7) / 8, to = valid_words(&lut[i]) * sizeof(uint32_t);
		for (uint32_t y = 0; y < lut[i].height; y++, vb += to) {
			memcpy(vb, lut[i].valid_bits + y * from, from);
		}
	}

	VkDescriptorBufferInfo infos[BUF_COUNT];
	VkWriteDescriptorSet writes[BUF_COUNT];
	for (uint32_t i = 0; i < BUF_COUNT; i++) {
		infos[i] = (VkDescriptorBufferInfo){.buffer = r->buf[i].buffer, .range = VK_WHOLE_SIZE};
		writes[i] = (VkWriteDescriptorSet){
		    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		    .dstSet = r->set,
		    .dstBinding = i,
		    .descriptorCount = 1,
		    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		    .pBufferInfo = &infos[i],
		};
	}
	r->vkUpdateDescriptorSets(r->device, BUF_COUNT, writes, 0, NULL);
	if (!record(r, lut)) {
		r->failed = true;
		return VK_STEREO_REMAP_FAILED;
	}
	r->width = W;
	r->height = H;
	r->maps_gen = gen;
	return VK_STEREO_REMAP_OK;
}

uint64_t
vk_stereo_remap_maps_generation(const struct vk_stereo_remap *r)
{
	return r->maps_gen;
}


/*
 *
 * One frame.
 *
 */

static void
upload_plane(uint8_t *dst, uint32_t row_bytes, uint32_t rows, const uint8_t *src, uint32_t pitch)
{
	if (pitch == row_bytes) {
		memcpy(dst, src, (size_t)row_bytes * rows);
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy(dst + (size_t)y * row_bytes, src + (size_t)y * pitch, row_bytes);
	}
}

static VkResult
submit_and_wait(struct vk_stereo_remap *r, int64_t *out_submitted_cpu_ns)
{
	const VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &r->cmd,
	};
	VkResult ret = r->vkResetFences(r->device, 1, &r->fence);
	if (ret == VK_SUCCESS) {
		ret = fault_is(VK_STEREO_REMAP_FAULT_SUBMIT) ? VK_ERROR_OUT_OF_DEVICE_MEMORY
		                                             : r->vkQueueSubmit(r->queue, 1, &si, r->fence);
	}
	*out_submitted_cpu_ns = vk_stereo_remap_thread_cpu_ns();
	if (ret != VK_SUCCESS) {
		return ret;
	}
	r->in_flight = true;
	if (fault_is(VK_STEREO_REMAP_FAULT_TIMEOUT)) {
		return VK_TIMEOUT;
	}
	if (fault_is(VK_STEREO_REMAP_FAULT_DEVICE_LOST)) {
		return VK_ERROR_DEVICE_LOST;
	}
	ret = r->vkWaitForFences(r->device, 1, &r->fence, VK_TRUE, FRAME_TIMEOUT_NS);
	r->in_flight = ret != VK_SUCCESS;
	return ret;
}

enum vk_stereo_remap_result
vk_stereo_remap_run(struct vk_stereo_remap *r,
                    uint64_t gen,
                    const struct vk_stereo_remap_frame *in,
                    struct vk_stereo_remap_frame *out,
                    struct vk_stereo_remap_stats *stats)
{
	if (r->failed) {
		return VK_STEREO_REMAP_FAILED;
	}
	const uint32_t W = r->width, H = r->height;
	if (gen == 0 || gen != r->maps_gen || in->width != W || in->height != H || in->planes[0] == NULL ||
	    in->planes[1] == NULL || in->pitches[0] < W || in->pitches[1] < W) {
		return VK_STEREO_REMAP_UNSUPPORTED;
	}

	const int64_t c0 = vk_stereo_remap_thread_cpu_ns();
	uint8_t *src = (uint8_t *)r->buf[BUF_SRC].map;
	upload_plane(src, W, H, in->planes[0], in->pitches[0]);
	upload_plane(src + (size_t)W * H, W, H / 2, in->planes[1], in->pitches[1]);

	int64_t c1 = 0;
	VkResult ret = submit_and_wait(r, &c1);
	const struct buffer *dst = &r->buf[BUF_DST];
	if (ret == VK_SUCCESS && (dst->flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
		const VkMappedMemoryRange range = {
		    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
		    .memory = dst->memory,
		    .size = VK_WHOLE_SIZE,
		};
		ret = r->vkInvalidateMappedMemoryRanges(r->device, 1, &range);
	}
	if (ret != VK_SUCCESS) {
		r->failed = true; // so this is logged once
		r->maps_gen = 0;
		U_LOG_W("stereo remap (Vulkan): %s (VkResult %d) — given up, the CPU takes over",
		        ret == VK_TIMEOUT             ? "the GPU did not finish a frame in time"
		        : ret == VK_ERROR_DEVICE_LOST ? "device lost"
		                                      : "a frame failed",
		        (int)ret);
		return VK_STEREO_REMAP_FAILED;
	}

	if (stats != NULL) {
		U_ZERO(stats);
		stats->cpu_submit_ns = c1 - c0;
		uint64_t ts[2] = {0, 0};
		if (r->queries != VK_NULL_HANDLE &&
		    r->vkGetQueryPoolResults(r->device, r->queries, 0, 2, sizeof(ts), ts, sizeof(ts[0]),
		                             VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
			const uint64_t ticks =
			    ((ts[1] & r->timestamp_mask) - (ts[0] & r->timestamp_mask)) & r->timestamp_mask;
			stats->gpu_ns = (int64_t)((double)ticks * r->timestamp_period);
		}
		stats->cpu_ns = vk_stereo_remap_thread_cpu_ns() - c0;
	}
	const uint8_t *mapped = (const uint8_t *)dst->map;
	*out = (struct vk_stereo_remap_frame){
	    .width = W,
	    .height = H,
	    .planes = {mapped, mapped + (size_t)W * H},
	    .pitches = {W, W},
	};
	return VK_STEREO_REMAP_OK;
}
