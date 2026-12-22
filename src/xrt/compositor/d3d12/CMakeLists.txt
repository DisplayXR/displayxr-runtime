# Copyright 2025, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

#
# Native D3D12 compositor library
#

if(WIN32 AND XRT_HAVE_D3D12)
	add_library(
		comp_d3d12 STATIC
		../d3d_shared/comp_equirect2_shaders.h
		../d3d_shared/comp_masked_composite_shaders.h
		comp_d3d12_compositor.cpp
		comp_d3d12_compositor.h
		comp_d3d12_deposit.cpp
		comp_d3d12_deposit.h
		comp_d3d12_outcomp.cpp
		comp_d3d12_outcomp.h
		comp_d3d12_renderer.cpp
		comp_d3d12_renderer.h
		comp_d3d12_segments.cpp
		comp_d3d12_segments.h
		comp_d3d12_swapchain.cpp
		comp_d3d12_swapchain.h
		comp_d3d12_target.cpp
		comp_d3d12_target.h
		)

	target_link_libraries(
		comp_d3d12
		PUBLIC xrt-interfaces
		PRIVATE
			comp_util
			comp_win32_window
			aux_util
			aux_os
			aux_math
			# #918 D12-3: aux_d3d supplies the scanout-adapter resolver, and
			# comp_xbridge is the cross-adapter atlas transport. Same two
			# dependencies the D3D11 compositor takes, for the same reason —
			# the bridge is a standalone unit precisely so each compositor can
			# link it without dragging the other one in.
			aux_d3d
			comp_xbridge
			# XR_DXR_cursor_depth v5: the runtime-drawn cursor's default look
			comp_cursor_look
			comp_tex_present_report
			xrt-external-stb
			d3d12
			dxgi
			d3dcompiler
			dcomp
		)

	target_include_directories(comp_d3d12 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

	# #1264 heavy-d3d12 reroute: the same-adapter fill arm is comp_hub_d3d11 —
	# Vulkan-free, self-contained D3D11 code that consumes only the pure-D3D11
	# handoff struct. It lived in comp_vk_native until #2317 P1a, so the reroute
	# used to compile out of Vulkan-less builds; it now needs only D3D11, which
	# is what the hub itself needs.
	if(TARGET comp_hub_d3d11 AND XRT_HAVE_D3D11)
		target_link_libraries(comp_d3d12 PRIVATE comp_hub_d3d11)
		target_compile_definitions(comp_d3d12 PRIVATE COMP_D3D12_HAVE_D3D11_FILL_ARM)
	endif()

	# Qwerty include path for runtime-side 2D/3D toggle polling
	if(XRT_BUILD_DRIVER_QWERTY)
		target_link_libraries(comp_d3d12 PRIVATE drv_qwerty_includes)
		target_compile_definitions(comp_d3d12 PRIVATE XRT_BUILD_DRIVER_QWERTY)
	endif()
endif()

# ADR-060 texture target drag phase-snap of the app's reference window (#2725).
if(WIN32 AND TARGET comp_d3d12)
	target_link_libraries(comp_d3d12 PRIVATE comp_tt_drag_snap)
endif()
