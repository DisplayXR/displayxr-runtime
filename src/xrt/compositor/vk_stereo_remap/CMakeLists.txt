# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

#
# Stereo camera rectification in a Vulkan compute pass, on its own device. The
# Android service links it (off by default); platform neutral, so the host tests
# run it on whatever Vulkan device they find.
#

spirv_shaders(
	VK_STEREO_REMAP_SHADER_HEADERS
	SPIRV_VERSION
	1.0
	SOURCES
	shaders/stereo_remap.comp
	)

add_library(
	comp_vk_stereo_remap STATIC
	${VK_STEREO_REMAP_SHADER_HEADERS}
	vk_stereo_remap.c
	vk_stereo_remap.h
	)
target_include_directories(comp_vk_stereo_remap PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
# Generated SPIR-V headers land under the binary dir mirroring shaders/.
target_include_directories(comp_vk_stereo_remap PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# aux_vk: the Vulkan headers and loader.
target_link_libraries(comp_vk_stereo_remap PUBLIC xrt-interfaces aux_util PRIVATE aux_vk)
