// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion host's POSIX GPU lane (conv_host_vk.h).
 * @ingroup targets
 */

#include "conv_host_vk.h"

#include "conversion/conv_host_wire.h"

#include "util/u_logging.h"

#include <vulkan/vulkan.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct conv_host_vk
{
	VkInstance instance;
	VkPhysicalDevice physical;
	VkDevice device;
	VkPhysicalDeviceMemoryProperties mem_props;
	PFN_vkGetMemoryFdKHR get_memory_fd;
	char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
};

static bool
has_extension(VkPhysicalDevice pd, const char *name)
{
	uint32_t n = 0;
	if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) {
		return false;
	}
	VkExtensionProperties *ext = calloc(n, sizeof(*ext));
	if (ext == NULL) {
		return false;
	}
	bool found = false;
	if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, ext) == VK_SUCCESS) {
		for (uint32_t i = 0; i < n && !found; i++) {
			found = strcmp(ext[i].extensionName, name) == 0;
		}
	}
	free(ext);
	return found;
}

struct conv_host_vk *
conv_host_vk_create(uint64_t adapter_id, char *reason, size_t reason_size)
{
	if (adapter_id == 0) {
		(void)snprintf(reason, reason_size, "no adapter id");
		return NULL;
	}
	struct conv_host_vk *vk = calloc(1, sizeof(*vk));
	if (vk == NULL) {
		(void)snprintf(reason, reason_size, "out of memory");
		return NULL;
	}
	VkApplicationInfo app = {
	    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
	    .pApplicationName = "displayxr-conversion-host",
	    .apiVersion = VK_API_VERSION_1_1,
	};
	VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
	if (vkCreateInstance(&ici, NULL, &vk->instance) != VK_SUCCESS) {
		(void)snprintf(reason, reason_size, "vkCreateInstance failed");
		free(vk);
		return NULL;
	}
	uint32_t n = 0;
	(void)vkEnumeratePhysicalDevices(vk->instance, &n, NULL);
	VkPhysicalDevice *pds = n > 0 ? calloc(n, sizeof(*pds)) : NULL;
	if (pds != NULL && vkEnumeratePhysicalDevices(vk->instance, &n, pds) == VK_SUCCESS) {
		for (uint32_t i = 0; i < n && vk->physical == VK_NULL_HANDLE; i++) {
			VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
			VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
			                                  .pNext = &id};
			vkGetPhysicalDeviceProperties2(pds[i], &p2);
			if (conv_host_wire_adapter_id_from_uuid(id.deviceUUID) == adapter_id) {
				vk->physical = pds[i];
				(void)snprintf(vk->name, sizeof(vk->name), "%s", p2.properties.deviceName);
			}
		}
	}
	free(pds);
	if (vk->physical == VK_NULL_HANDLE) {
		(void)snprintf(reason, reason_size, "no Vulkan device with adapter id %016llx", (unsigned long long)adapter_id);
		conv_host_vk_destroy(&vk);
		return NULL;
	}
	if (!has_extension(vk->physical, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
		(void)snprintf(reason, reason_size, "'%s' has no %s", vk->name, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
		conv_host_vk_destroy(&vk);
		return NULL;
	}

	uint32_t qn = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(vk->physical, &qn, NULL);
	if (qn == 0) {
		(void)snprintf(reason, reason_size, "'%s' has no queue family", vk->name);
		conv_host_vk_destroy(&vk);
		return NULL;
	}
	const float prio = 0.0f;
	VkDeviceQueueCreateInfo qci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
	    .queueFamilyIndex = 0,
	    .queueCount = 1,
	    .pQueuePriorities = &prio,
	};
	const char *exts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
	VkDeviceCreateInfo dci = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
	    .queueCreateInfoCount = 1,
	    .pQueueCreateInfos = &qci,
	    .enabledExtensionCount = 1,
	    .ppEnabledExtensionNames = exts,
	};
	if (vkCreateDevice(vk->physical, &dci, NULL, &vk->device) != VK_SUCCESS) {
		vk->device = VK_NULL_HANDLE;
		(void)snprintf(reason, reason_size, "vkCreateDevice on '%s' failed", vk->name);
		conv_host_vk_destroy(&vk);
		return NULL;
	}
	vk->get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(vk->device, "vkGetMemoryFdKHR");
	if (vk->get_memory_fd == NULL) {
		(void)snprintf(reason, reason_size, "'%s' has no vkGetMemoryFdKHR", vk->name);
		conv_host_vk_destroy(&vk);
		return NULL;
	}
	vkGetPhysicalDeviceMemoryProperties(vk->physical, &vk->mem_props);
	return vk;
}

void
conv_host_vk_destroy(struct conv_host_vk **vk_ptr)
{
	if (vk_ptr == NULL || *vk_ptr == NULL) {
		return;
	}
	struct conv_host_vk *vk = *vk_ptr;
	if (vk->device != VK_NULL_HANDLE) {
		vkDestroyDevice(vk->device, NULL);
	}
	if (vk->instance != VK_NULL_HANDLE) {
		vkDestroyInstance(vk->instance, NULL);
	}
	free(vk);
	*vk_ptr = NULL;
}

const char *
conv_host_vk_device_name(const struct conv_host_vk *vk)
{
	return vk != NULL ? vk->name : "";
}

bool
conv_host_vk_alloc(struct conv_host_vk *vk, uint64_t size, struct conv_host_vk_buffer *out)
{
	if (vk == NULL || out == NULL || size == 0) {
		return false;
	}
	// Exactly the create info the service imports with (conv_host_wire.h).
	VkExternalMemoryBufferCreateInfo ebi = {
	    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
	    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	VkBufferCreateInfo bci = {
	    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
	    .pNext = &ebi,
	    .size = size,
	    .usage = (VkBufferUsageFlags)CONV_HOST_WIRE_VK_BUFFER_USAGE,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	VkBuffer buf = VK_NULL_HANDLE;
	if (vkCreateBuffer(vk->device, &bci, NULL, &buf) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(vk->device, buf, &req);
	// The first DEVICE_LOCAL type the requirements allow (vk_get_memory_type's rule).
	uint32_t type = UINT32_MAX;
	for (uint32_t i = 0; i < vk->mem_props.memoryTypeCount && type == UINT32_MAX; i++) {
		if ((req.memoryTypeBits & (1u << i)) != 0 &&
		    (vk->mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
			type = i;
		}
	}
	if (type == UINT32_MAX) {
		vkDestroyBuffer(vk->device, buf, NULL);
		return false;
	}
	// The service imports byte_size = allocationSize: allocate exactly the
	// buffer size (padded to the requirement), which it re-derives the same way.
	const VkDeviceSize alloc_size = req.size > size ? req.size : size;
	VkExportMemoryAllocateInfo exp = {
	    .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
	    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	VkMemoryAllocateInfo ai = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .pNext = &exp,
	    .allocationSize = alloc_size,
	    .memoryTypeIndex = type,
	};
	VkDeviceMemory mem = VK_NULL_HANDLE;
	if (vkAllocateMemory(vk->device, &ai, NULL, &mem) != VK_SUCCESS) {
		vkDestroyBuffer(vk->device, buf, NULL);
		return false;
	}
	if (vkBindBufferMemory(vk->device, buf, mem, 0) != VK_SUCCESS) {
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyBuffer(vk->device, buf, NULL);
		return false;
	}
	VkMemoryGetFdInfoKHR gi = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
	    .memory = mem,
	    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
	};
	int fd = -1;
	if (vk->get_memory_fd(vk->device, &gi, &fd) != VK_SUCCESS || fd < 0) {
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyBuffer(vk->device, buf, NULL);
		return false;
	}
	out->buffer = (uint64_t)(uintptr_t)buf;
	out->memory = (uint64_t)(uintptr_t)mem;
	out->fd = fd;
	out->allocation_size = alloc_size;
	return true;
}

void
conv_host_vk_free(struct conv_host_vk *vk, struct conv_host_vk_buffer *b)
{
	if (b == NULL) {
		return;
	}
	if (b->fd >= 0) {
		close(b->fd);
	}
	if (vk != NULL && vk->device != VK_NULL_HANDLE) {
		if (b->buffer != 0) {
			vkDestroyBuffer(vk->device, (VkBuffer)(uintptr_t)b->buffer, NULL);
		}
		if (b->memory != 0) {
			vkFreeMemory(vk->device, (VkDeviceMemory)(uintptr_t)b->memory, NULL);
		}
	}
	memset(b, 0, sizeof(*b));
	b->fd = -1;
}
