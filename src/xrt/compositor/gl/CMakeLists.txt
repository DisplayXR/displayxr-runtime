# Copyright 2025, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

#
# Native OpenGL compositor library
#

add_library(
	comp_gl STATIC
	comp_gl_compositor.cpp
	comp_gl_compositor.h
	# comp_layer_accum has no Vulkan deps — compile directly to avoid pulling in comp_util
	${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_layer_accum.c
	${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_layer_accum.h
	# #1580: the shared per-view camera resolver (no Vulkan deps either)
	${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_layer_view_camera.c
	${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_layer_view_camera.h
	)

target_link_libraries(
	comp_gl
	PUBLIC xrt-interfaces
	PRIVATE
		aux_util
		aux_os
		aux_math
		aux_ogl
		xrt-external-stb
		# XR_DXR_cursor_depth v5: the runtime-drawn cursor's default look.
		comp_cursor_look
	)

target_include_directories(comp_gl PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

# HEADERS ONLY (#1581). The GL compositor calls no Vulkan and links no Vulkan
# symbols, but util/comp_render_helpers.h — the home of the shared layer
# helpers, including the N-view eye-visibility rule the quad pass needs —
# includes render/render_interface.h, which includes vk_helpers.h. This is how
# that header reaches the include path. Guarded because, unlike comp_metal,
# comp_gl is NOT itself gated on XRT_HAVE_VULKAN (see compositor/CMakeLists.txt);
# in every shipped configuration (Windows + macOS both require the Vulkan SDK)
# the guard is true.
if(XRT_HAVE_VULKAN)
	target_link_libraries(comp_gl PRIVATE aux_vk)
endif()

# comp_layer_accum lives in util/ — include path needed
target_include_directories(comp_gl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../util)

# aux_ogl headers (ogl_api.h, wgl_api.h) are in auxiliary/ogl/
target_include_directories(comp_gl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary)

# Silence macOS deprecation warnings for OpenGL
if(APPLE)
	target_compile_definitions(comp_gl PRIVATE GL_SILENCE_DEPRECATION)
	target_sources(comp_gl PRIVATE comp_gl_window_macos.h comp_gl_window_macos.m)
endif()

# Platform-specific linking
if(WIN32)
	# dxgi/dcomp/d3dcompiler: transparent-background present path
	# (CreateSwapChainForComposition + DirectComposition + inline blit shader).
	target_link_libraries(
		comp_gl PRIVATE opengl32 d3d11 dxgi dcomp d3dcompiler comp_win32_window
		)

	# #918 Phase 3: the canonical `weave placement:` line. aux_d3d is LINKED (the
	# formatter lives there); comp_xbridge is INCLUDED ONLY — this compositor has
	# no split, so all it takes from the gate is the reason tokens.
	# #1159 also takes the ADR-037 §2 render-adapter resolver from aux_d3d, so the
	# GL interop devices stop passing NULL to D3D11CreateDevice.
	target_link_libraries(comp_gl PRIVATE aux_d3d)
	target_include_directories(comp_gl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../xbridge)

	# Multi-screen M6 (ADR-047 D2): a window spanning monitors is woven per
	# segment, each by its own screen's DP. The backend-agnostic segment math
	# (comp_segments.c) has no Vulkan deps either, so it is compiled in
	# directly, like comp_layer_accum above, instead of pulling in comp_util.
	target_sources(
		comp_gl
		PRIVATE comp_gl_segments.cpp
			comp_gl_segments.h
			${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_segments.c
			${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_segments.h
			${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_segments_gl.h
			${CMAKE_CURRENT_SOURCE_DIR}/../util/comp_segments_route.h
		)

	# #2317 P3: the GL shim onto the D3D11 hub (default; DXR_HUB=0 kills). The GL atlas renders
	# into a D3D11 deposit (comp_gl_deposit) that the hub weaves and presents.
	# Linked only where the hub exists (WIN32 + D3D11); XRT_GL_HUB gates the code.
	if(TARGET comp_hub_d3d11 AND XRT_HAVE_D3D11)
		target_sources(comp_gl PRIVATE comp_gl_deposit.cpp comp_gl_deposit.h)
		target_link_libraries(comp_gl PRIVATE comp_hub_d3d11)
		target_compile_definitions(comp_gl PRIVATE XRT_GL_HUB)
	endif()
elseif(APPLE)
	target_link_libraries(comp_gl PRIVATE "-framework OpenGL" "-framework Cocoa" "-framework IOSurface")
endif()

# Qwerty include path for runtime-side 2D/3D toggle polling
if(XRT_BUILD_DRIVER_QWERTY)
	target_link_libraries(comp_gl PRIVATE drv_qwerty_includes)
	target_compile_definitions(comp_gl PRIVATE XRT_BUILD_DRIVER_QWERTY)
endif()

# ADR-060 texture target drag phase-snap of the app's reference window (#2725).
if(WIN32 AND TARGET comp_gl)
	target_link_libraries(comp_gl PRIVATE comp_tt_drag_snap)
endif()
