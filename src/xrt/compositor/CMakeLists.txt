# Copyright 2019-2024, Collabora, Ltd.
# SPDX-License-Identifier: BSL-1.0

###
# Client library
#

add_library(comp_client STATIC)

target_link_libraries(
	comp_client
	PUBLIC xrt-interfaces
	PRIVATE aux_util
	)
target_include_directories(comp_client PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

if(XRT_HAVE_VULKAN)
	target_sources(
		comp_client PRIVATE client/comp_vk_client.c client/comp_vk_client.h
				    client/comp_vk_glue.c
		)
	target_link_libraries(comp_client PRIVATE aux_vk)
endif()

if(XRT_HAVE_OPENGL OR XRT_HAVE_OPENGLES)
	target_sources(
		comp_client
		PRIVATE client/comp_gl_client.c client/comp_gl_client.h
			client/comp_gl_memobj_swapchain.c client/comp_gl_memobj_swapchain.h
		)
	target_link_libraries(comp_client PRIVATE aux_ogl)
endif()

if(XRT_HAVE_OPENGL)
	target_sources(comp_client PRIVATE client/comp_gl_glue.c)
endif()

if(XRT_HAVE_OPENGLES)
	target_sources(comp_client PRIVATE client/comp_gles_glue.c)
endif()

if(XRT_HAVE_EGL)
	target_sources(
		comp_client
		PRIVATE client/comp_gl_eglimage_swapchain.c client/comp_gl_eglimage_swapchain.h
			client/comp_egl_client.c client/comp_egl_client.h
		)
endif()

if(XRT_HAVE_OPENGL_GLX AND XRT_HAVE_XLIB)
	target_sources(
		comp_client PRIVATE client/comp_gl_xlib_client.c client/comp_gl_xlib_client.h
				    client/comp_gl_xlib_glue.c
		)
	target_link_libraries(comp_client PRIVATE OpenGL::GLX)
endif()

if(XRT_HAVE_OPENGL AND WIN32)
	target_sources(
		comp_client PRIVATE client/comp_gl_win32_client.c client/comp_gl_win32_client.h
				    client/comp_gl_win32_glue.c
				    client/comp_gl_d3d11_swapchain.c client/comp_gl_d3d11_swapchain.h
		)
	target_link_libraries(comp_client PRIVATE d3d11 dxgi)
endif()

if(APPLE AND XRT_HAVE_OPENGL AND XRT_HAVE_METAL)
	target_sources(
		comp_client PRIVATE client/comp_gl_macos_client.h client/comp_gl_macos_client.m
				    client/comp_gl_macos_glue.m
		)
	target_link_libraries(comp_client PRIVATE "-framework OpenGL" "-framework IOSurface")
endif()

if(XRT_HAVE_D3D11 OR XRT_HAVE_D3D12)
	target_link_libraries(comp_client PRIVATE aux_d3d)
	target_sources(comp_client PRIVATE client/comp_d3d_common.cpp client/comp_d3d_common.hpp)
	# Render-API-agnostic transparent DirectComposition present for forced-IPC
	# transparent clients (ADR-029). The client must own the present because a
	# process cannot create a DComp target on another process's HWND; this helper
	# imports the service's shared output texture + fence and presents on the app's
	# window. Shared by the D3D11, D3D12, GL (win32) and Vulkan client compositors
	# (the present is pure D3D11 + DComp, so it is render-API-agnostic), which is
	# why it (and the d3d11/dxgi/dcomp libs it needs) lives in the shared D3D block.
	target_sources(
		comp_client PRIVATE client/comp_d3d_transparent_present.cpp
				    client/comp_d3d_transparent_present.h
		)
	target_link_libraries(comp_client PRIVATE d3d11 dxgi dcomp dwmapi)
endif()

if(XRT_HAVE_D3D11)
	target_sources(
		comp_client PRIVATE client/comp_d3d11_client.cpp client/comp_d3d11_client.h
				    client/comp_d3d11_glue.c
		)
endif()

if(XRT_HAVE_D3D12)
	target_sources(
		comp_client PRIVATE client/comp_d3d12_client.cpp client/comp_d3d12_client.h
				    client/comp_d3d12_glue.c
		)
endif()

##
# Render library
#

if(XRT_HAVE_VULKAN)
	set(SHADERS
	    shaders/blit.comp
	    shaders/clear.comp
	    shaders/distortion.comp
	    shaders/layer.comp
	    shaders/mesh.frag
	    shaders/mesh.vert
	    shaders/layer_cylinder.frag
	    shaders/layer_cylinder.vert
	    shaders/layer_equirect2.frag
	    shaders/layer_equirect2.vert
	    shaders/layer_projection.vert
	    shaders/layer_quad.vert
	    shaders/layer_shared.frag
		)

	spirv_shaders(
		SHADER_HEADERS
		SPIRV_VERSION
		1.0 # Currently targeting Vulkan 1.0
		SOURCES
		${SHADERS}
		)

	add_library(
		comp_render STATIC
		${SHADER_HEADERS}
		render/render_buffer.c
		render/render_compute.c
		render/render_distortion.c
		render/render_gfx.c
		render/render_interface.h
		render/render_resources.c
		render/render_shaders.c
		render/render_sub_alloc.c
		render/render_util.c
		)
	# The aux_vk library needs to be public to include Vulkan.
	target_link_libraries(
		comp_render
		PUBLIC xrt-interfaces aux_vk
		PRIVATE aux_util aux_os
		)
	# So it can be used without any other compositor libraries.
	target_include_directories(comp_render PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
	# Shaders - marked SYSTEM so we get no warnings
	target_include_directories(comp_render SYSTEM PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

	add_subdirectory(shaders)
endif()

##
# Util library
#

if(XRT_HAVE_VULKAN)
	add_library(
		comp_util STATIC
		util/comp_base.h
		util/comp_base.c
		util/comp_bg2d.c
		util/comp_bg2d.h
		util/comp_bg2d_capture.c
		util/comp_bg2d_capture.h
		util/comp_high_level_render.c
		util/comp_high_level_render.h
		util/comp_high_level_scratch.c
		util/comp_high_level_scratch.h
		util/comp_layer_accum.h
		util/comp_layer_accum.c
		util/comp_layer_view_camera.h
		util/comp_layer_view_camera.c
		util/comp_lazy_transparency.h
		util/comp_rear_budget.h
		util/comp_rear_budget.c
		util/comp_render.h
		util/comp_render_cs.c
		util/comp_render_gfx.c
		util/comp_render_helpers.h
		util/comp_scratch.c
		util/comp_scratch.h
		util/comp_segments.c
		util/comp_segments.h
		util/comp_semaphore.h
		util/comp_semaphore.c
		util/comp_swapchain.h
		util/comp_swapchain.c
		util/comp_swapchain_ring.h
		util/comp_sync.h
		util/comp_sync.c
		util/comp_target_service.h
		util/comp_vulkan.h
		util/comp_vulkan.c
		util/comp_weave_screens.c
		util/comp_weave_screens.h
		util/comp_workspace_screens.c
		util/comp_workspace_screens.h
		)
	target_link_libraries(
		comp_util
		PUBLIC xrt-interfaces
		# xrt-external-stb: comp_rear_budget encodes the DXR_REAR_BUDGET_DUMP
		# preview PNG (STB_IMAGE_WRITE_STATIC, so it cannot clash with the
		# per-compositor copies).
		# aux_math (PUBLIC displayxr::math_xrt) supplies dxr_view_math.h --
		# comp_layer_view_camera synthesises its FOV with the SHARED Kooima
		# core rather than hand-rolling a frustum (#1580).
		PRIVATE aux_util aux_os aux_vk aux_math comp_render xrt-external-stb
		)
	target_include_directories(comp_util PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
endif()

##
# Main library — REMOVED (issue #25: lightweight runtime no longer needs
# the Vulkan server compositor).  Shared interface headers (comp_target.h,
# comp_target_swapchain.h/c, comp_frame.h) remain in main/ for comp_multi
# and null compositor use.

###
# Shared macOS window utility (MoltenVK CAMetalLayer NSWindow + the per-session
# comp_target_swapchain it drives).
#
# Parallels comp_win32_window below: both comp_null (per-session present path,
# #48) and comp_multi (shared-surface visibility toggle via
# comp_window_macos_set_visible, #61) depend on this helper. A --service
# openxr_displayxr.dylib links comp_multi WITHOUT comp_null, so the helper can't
# live only inside comp_null or that link fails with an undefined
# comp_window_macos_set_visible. Build it once here so every consumer links it.
# Defined before add_subdirectory(null) so comp_null can link it.
if(APPLE)
	add_library(
		comp_macos_window STATIC
		main/comp_window_macos.m
		main/comp_window_macos.h
		main/comp_target_swapchain.c
		)
	target_link_libraries(
		comp_macos_window
		PUBLIC xrt-interfaces
		PRIVATE aux_util
			aux_os
			aux_vk
			"-framework Cocoa"
			"-framework QuartzCore"
			"-framework Metal"
		)
	target_include_directories(comp_macos_window PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
endif()

###
# XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): the runtime-drawn cursor's
# default look (the mirrored OS cursor, else the classic arrow), shared by the
# Metal, Vulkan and GL compositors so they cannot drift apart on it. Its own
# tiny library rather than part of comp_util: comp_gl does not link comp_util
# (which is Vulkan-gated), and none of this needs a graphics API.
#
add_library(comp_cursor_look STATIC util/comp_cursor_look.c util/comp_cursor_look.h)
target_link_libraries(comp_cursor_look PUBLIC xrt-interfaces PRIVATE aux_util)
target_include_directories(comp_cursor_look PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(APPLE)
	target_sources(comp_cursor_look PRIVATE util/comp_cursor_look_macos.m)
	target_link_libraries(comp_cursor_look PRIVATE "-framework AppKit")
elseif(WIN32)
	# The Windows OS-cursor mirror (GetCursorInfo / DrawIconEx into a DIB),
	# shared by the D3D11 and D3D12 compositors.
	target_sources(comp_cursor_look PRIVATE util/comp_cursor_look_win.c)
	target_link_libraries(comp_cursor_look PRIVATE user32 gdi32)
elseif(XRT_HAVE_LINUX AND NOT ANDROID)
	# The desktop-Linux cursor theme (#2102). libXcursor, GIO and libX11 are
	# dlopen()ed, so the .deb's dependency list does not grow.
	target_sources(comp_cursor_look PRIVATE util/comp_cursor_look_linux.c)
	target_link_libraries(comp_cursor_look PRIVATE ${CMAKE_DL_LIBS})
endif()

###
# XR_DXR_win32_window_binding v10: the present report of a client-presents
# texture session -> the display processor's weave->scanout horizon. Shared by
# the in-process D3D11 (own legs and the hub's client-presents arm), D3D12 and
# Vulkan compositors; its own tiny library for the same reason as
# comp_cursor_look (not every tier links comp_util, which is Vulkan-gated).
#
add_library(
	comp_tex_present_report STATIC util/comp_texture_present_report.h
				       util/comp_texture_present_report_session.c
				       util/comp_texture_present_report_session.h
	)
target_link_libraries(comp_tex_present_report PUBLIC xrt-interfaces PRIVATE aux_util aux_os)
target_include_directories(comp_tex_present_report PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

###
# ADR-060 texture target drag phase-snap (#2725): subclasses the app's
# reference window so user drags of it snap through the windowless display
# processor's snap_window_rect slot. Shared by the in-process D3D11, D3D12, GL
# and Vulkan compositors; its own tiny library for the same reason as
# comp_cursor_look (comp_gl does not link comp_util).
#
if(WIN32)
	add_library(
		comp_tt_drag_snap STATIC util/comp_texture_target_drag_snap_win32.c
					 util/comp_texture_target_drag_snap_win32.h
		)
	target_link_libraries(comp_tt_drag_snap PUBLIC xrt-interfaces PRIVATE aux_util user32 comctl32)
	target_include_directories(comp_tt_drag_snap PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
endif()

###
# Shared desktop-Linux service window (#710, #967): the runtime-owned X11
# surface (Xorg or XWayland) the service's comp_multi shared spatial surface
# presents to, plus the comp_target_swapchain it drives. The comp_macos_window
# twin: comp_null creates it through the target service, comp_multi toggles its
# visibility / cursor, and the IPC server installs its input sink, so it is one
# library every consumer links. Consumers see XRT_HAVE_COMP_LINUX_WINDOW.
# Defined before add_subdirectory(null) so comp_null can link it.
if(XRT_HAVE_LINUX
   AND NOT ANDROID
   AND XRT_HAVE_XCB
   AND XRT_HAVE_VULKAN
   )
	add_library(
		comp_linux_window STATIC main/comp_window_linux.c main/comp_window_linux.h
					 main/comp_target_swapchain.c
		)
	target_link_libraries(
		comp_linux_window
		PUBLIC xrt-interfaces
		PRIVATE aux_util aux_os aux_vk ${XCB_LIBRARIES}
		)
	target_include_directories(comp_linux_window PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
	target_include_directories(comp_linux_window PRIVATE ${XCB_INCLUDE_DIRS})
	target_compile_definitions(comp_linux_window INTERFACE XRT_HAVE_COMP_LINUX_WINDOW)

	# Native-Wayland backend (#710): an xdg_toplevel fullscreened on the panel's
	# wl_output with a 1:1 viewport mapping — the only 1:1 path on a
	# fractionally scaled GNOME desktop. Glue generated by wayland-scanner
	# (libwayland-bin, pulled in by libwayland-dev) from the vendored protocol
	# XML (src/external/wayland-protocols: Ubuntu 22.04's wayland-protocols
	# predates fractional-scale-v1). Links libwayland-client.so.0 only, already
	# on the .deb's STABLE_SONAMES list. No libxkbcommon: keys decode by evdev
	# position.
	if(XRT_HAVE_WAYLAND)
		find_program(DXR_WAYLAND_SCANNER NAMES wayland-scanner)
		if(DXR_WAYLAND_SCANNER)
			set(_cwlw_xml_dir "${PROJECT_SOURCE_DIR}/src/external/wayland-protocols")
			set(_cwlw_gen "${CMAKE_CURRENT_BINARY_DIR}/comp_linux_window_wayland")
			set(_cwlw_generated "")
			foreach(_stem "xdg-shell" "xdg-output-unstable-v1" "viewporter" "fractional-scale-v1"
				      "cursor-shape-v1" "tablet-v2"
				)
				set(_xml "${_cwlw_xml_dir}/${_stem}.xml")
				set(_hdr "${_cwlw_gen}/${_stem}-client-protocol.h")
				set(_src "${_cwlw_gen}/${_stem}-protocol.c")
				add_custom_command(
					OUTPUT "${_hdr}"
					COMMAND ${CMAKE_COMMAND} -E make_directory "${_cwlw_gen}"
					COMMAND "${DXR_WAYLAND_SCANNER}" client-header "${_xml}" "${_hdr}"
					DEPENDS "${_xml}"
					VERBATIM
					)
				add_custom_command(
					OUTPUT "${_src}"
					COMMAND ${CMAKE_COMMAND} -E make_directory "${_cwlw_gen}"
					COMMAND "${DXR_WAYLAND_SCANNER}" private-code "${_xml}" "${_src}"
					DEPENDS "${_xml}"
					VERBATIM
					)
				list(APPEND _cwlw_generated "${_hdr}" "${_src}")
			endforeach()
			target_sources(
				comp_linux_window PRIVATE main/comp_window_linux_wayland.c ${_cwlw_generated}
				)
			target_include_directories(
				comp_linux_window PRIVATE "${_cwlw_gen}" ${WAYLAND_INCLUDE_DIRS}
				)
			target_link_libraries(comp_linux_window PRIVATE ${WAYLAND_LIBRARIES})
			target_compile_definitions(comp_linux_window PUBLIC XRT_HAVE_COMP_LINUX_WINDOW_WAYLAND)
		else()
			message(WARNING "wayland-scanner not found (libwayland-bin): the Linux service window "
					"is X11/XWayland-only, which is resampled on a fractionally scaled desktop")
		endif()
	endif()
endif()

###
# Null compositor
#

if(XRT_MODULE_COMPOSITOR_NULL)
	add_subdirectory(null)
endif()

###
# Shared Win32 window utility (pure Win32, no D3D11 dependency)
#
if(WIN32)
	add_library(
		comp_win32_window STATIC
		d3d11/comp_d3d11_window.cpp
		d3d11/comp_d3d11_window.h
		# The D3D11 and D3D12 targets' WS_CHILD present window, for an app
		# window that already has a DXGI swapchain (E_ACCESSDENIED fallback).
		util/comp_child_window_win.cpp
		util/comp_child_window_win.h
		# The same two targets' #2635 present-hook re-entry probe (the live
		# half of util/comp_present_hook.h).
		util/comp_present_hook_win.cpp
		util/comp_present_hook_win.h
		)
	target_link_libraries(
		comp_win32_window
		PUBLIC xrt-interfaces
		PRIVATE aux_util aux_os
		)
	target_include_directories(comp_win32_window PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/d3d11)
	if(XRT_BUILD_DRIVER_QWERTY)
		target_link_libraries(comp_win32_window PRIVATE drv_qwerty drv_qwerty_includes)
		target_compile_definitions(comp_win32_window PRIVATE XRT_BUILD_DRIVER_QWERTY)
	endif()
endif()

###
# Multi client compositor library
#

add_library(
	comp_multi STATIC multi/comp_multi_compositor.c multi/comp_multi_interface.h
			  multi/comp_multi_private.h multi/comp_multi_system.c
			  multi/comp_multi_workspace.c multi/comp_multi_workspace.h
			  multi/comp_multi_content_blend.c multi/comp_multi_content_blend.h
	)
target_link_libraries(
	comp_multi
	PUBLIC xrt-interfaces
	PRIVATE aux_util aux_os aux_vk
	)
target_include_directories(comp_multi PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# comp_render provides render_shaders_load/fini used by window-space layer compositing
target_link_libraries(comp_multi PRIVATE comp_render)

# The compose-under backdrop producer (base-DP slot 16, #1073) lives in
# comp_util rather than here, because the IN-PROCESS vk_native compositor needs
# the identical producer and neither library links the other. comp_util is
# Vulkan-gated; so is the backdrop, which is a VkImageView.
if(XRT_HAVE_VULKAN)
	target_link_libraries(comp_multi PRIVATE comp_util)
endif()

# Qwerty include path for runtime-side 2D/3D toggle polling
if(XRT_BUILD_DRIVER_QWERTY)
	target_link_libraries(comp_multi PRIVATE drv_includes)
	target_compile_definitions(comp_multi PRIVATE XRT_BUILD_DRIVER_QWERTY)
endif()

# Link comp_multi to shared Win32 window for self-owned window creation
if(WIN32)
	target_link_libraries(comp_multi PRIVATE comp_win32_window)
endif()

# Link comp_multi to the shared macOS window helper for shared-surface
# visibility toggling (comp_window_macos_set_visible, #61). Without this a
# --service openxr_displayxr.dylib (which links comp_multi but not comp_null)
# fails to link with an undefined comp_window_macos_set_visible.
if(APPLE)
	target_link_libraries(comp_multi PRIVATE comp_macos_window)
	# XR_DXR_weave present-owner service (#759): IOSurface in/out.
	# Platform front end + the Vulkan (MoltenVK) backend, always; the native
	# Metal backend (a dp_factory_metal DP — the Leia macOS plug-in's only
	# family) when Metal is available. comp_multi_weave_macos_backend.h.
	target_sources(
		comp_multi PRIVATE multi/comp_multi_weave_macos.c multi/comp_multi_weave_macos_vk.c
				   multi/comp_multi_weave_macos_backend.h
		)
	# #2470: the engine's file-trigger capture (input / atlas / woven PNGs),
	# shared with desktop Linux (#2207).
	target_sources(
		comp_multi PRIVATE multi/comp_multi_weave_capture.c multi/comp_multi_weave_capture.h
		)
	target_link_libraries(comp_multi PRIVATE xrt-external-stb)
	# XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the weave-rect cursor -
	# the shared policy half, the Vulkan pass, and the default look.
	target_sources(
		comp_multi
		PRIVATE multi/comp_multi_weave_cursor.c multi/comp_multi_weave_cursor.h
			multi/comp_multi_weave_cursor_vk.c multi/comp_multi_weave_cursor_vk.h
		)
	target_link_libraries(comp_multi PRIVATE comp_cursor_look)
	target_link_libraries(
		comp_multi PRIVATE "-framework IOSurface" "-framework CoreFoundation"
				   "-framework CoreGraphics"
		)
	if(XRT_HAVE_METAL)
		target_sources(comp_multi PRIVATE multi/comp_multi_weave_macos_metal.m multi/comp_multi_weave_metal_lift.m)
		target_compile_definitions(comp_multi PRIVATE COMP_MULTI_WEAVE_HAVE_METAL)
		target_link_libraries(comp_multi PRIVATE "-framework Metal" "-framework Foundation")
	endif()
endif()

if(ANDROID)
	# XR_DXR_weave present-owner service (#1036): AHardwareBuffer in/out + the
	# same Vulkan weave engine as macOS. aux_vk already brings aux_android
	# (ahardwarebuffer_image_allocate, android_run_on_main_thread_blocking), so
	# no extra link is needed beyond the NDK's libandroid, which aux_android
	# already carries.
	target_sources(comp_multi PRIVATE multi/comp_multi_weave_android.c)
	# #2501: the engine's file-trigger capture (input / atlas / woven / overlay PNGs).
	target_sources(
		comp_multi PRIVATE multi/comp_multi_weave_capture.c multi/comp_multi_weave_capture.h
		)
	target_link_libraries(comp_multi PRIVATE xrt-external-stb)
endif()

# Desktop-Linux shared spatial surface (#710, #967): visibility + cursor toggles
# on the service-owned X11 surface (comp_window_linux).
if(TARGET comp_linux_window)
	target_link_libraries(comp_multi PRIVATE comp_linux_window)
endif()

# XR_DXR_lift §6 on the Vulkan weave engines (macOS, desktop Linux): the
# lifted-rect latch, the ops table the IPC layer installs (vk_conv_weave, not
# linked here) and the conversion core's per-DP eyes sink.
if(APPLE OR (XRT_HAVE_LINUX AND NOT ANDROID))
	target_sources(
		comp_multi PRIVATE multi/comp_multi_weave_lift.c multi/comp_multi_weave_lift.h
		)
endif()

if(XRT_FEATURE_COMP_MULTI_WEAVE_LINUX)
	# XR_DXR_weave present-owner service on desktop Linux (#1699, piece R2):
	# the same Vulkan weave engine as macOS / Android with fds in and out
	# (stage A: same-driver OPAQUE_FD; stage B: dma-buf + DRM modifier).
	# comp_multi already links aux_vk PRIVATE on every platform above, so the
	# engine needs no extra link here.
	target_sources(comp_multi PRIVATE multi/comp_multi_weave_linux.c)
	# #2207: the engine's file-trigger capture (input / atlas / woven PNGs).
	target_sources(
		comp_multi PRIVATE multi/comp_multi_weave_capture.c multi/comp_multi_weave_capture.h
		)
	target_link_libraries(comp_multi PRIVATE xrt-external-stb)
	# XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the weave-rect cursor -
	# the shared policy half, the Vulkan pass, the default look, and libdl
	# for the X11 pointer read (libX11 is dlopen()ed, never linked).
	target_sources(
		comp_multi
		PRIVATE multi/comp_multi_weave_cursor.c multi/comp_multi_weave_cursor.h
			multi/comp_multi_weave_cursor_vk.c multi/comp_multi_weave_cursor_vk.h
		)
	target_link_libraries(comp_multi PRIVATE comp_cursor_look ${CMAKE_DL_LIBS})
endif()

###
# Mock native compositor
add_library(comp_mock STATIC mock/mock_compositor.cpp mock/mock_compositor.h)
target_include_directories(comp_mock PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(
	comp_mock
	PUBLIC xrt-interfaces
	PRIVATE aux_util
	)

###
# Cross-adapter transport (#918) — API-agnostic, linked by every native
# compositor that can hit the split. Declared BEFORE its consumers so their
# target_link_libraries() sees a defined target. The directory is entered on
# every platform for the ADR-061 share tap's portable hook surface
# (comp_xbridge_share_tap); the transport itself stays Windows + D3D11 only.
#
add_subdirectory(xbridge)

###
# Native D3D11 compositor (bypasses Vulkan entirely)
#
if(WIN32 AND XRT_HAVE_D3D11)
	add_subdirectory(d3d11)
endif()

###
# The D3D11 hub (#2317): the Vulkan-free D3D11 fill arm that weaves + presents
# for the Vulkan split, the D3D12 reroute and (behind DXR_HUB=1) the D3D11 tier.
# Declared before d3d12 and vk_native so their `if(TARGET comp_hub_d3d11)` sees
# it. Built wherever a consumer exists; off Windows it is the stub TU the Vulkan
# compositor calls.
#
if((WIN32 AND XRT_HAVE_D3D11) OR ((WIN32 OR APPLE OR ANDROID OR (XRT_HAVE_LINUX AND XRT_HAVE_XCB)) AND XRT_HAVE_VULKAN))
	add_subdirectory(hub_d3d11)
endif()

###
# Native D3D12 compositor (bypasses Vulkan entirely)
#
if(WIN32 AND XRT_HAVE_D3D12)
	add_subdirectory(d3d12)
endif()

###
# Native Metal compositor (bypasses Vulkan entirely)
#
if(APPLE AND XRT_HAVE_METAL)
	add_subdirectory(metal)
endif()

###
# Native Vulkan compositor (direct submit, no multi-compositor)
#
if((WIN32 OR APPLE OR ANDROID OR (XRT_HAVE_LINUX AND XRT_HAVE_XCB)) AND XRT_HAVE_VULKAN)
	add_subdirectory(vk_native)
endif()

###
# ADR-053 P5: the conversion core's Vulkan glue (image allocation, the S5
# reference view synthesis, S6 readback) for the macOS and desktop-Linux
# services. Windows uses the D3D11 service's glue (d3d11_service).
#
if(XRT_HAVE_VULKAN AND (APPLE OR (XRT_HAVE_LINUX AND NOT ANDROID)))
	add_subdirectory(vk_conv)
endif()

###
# Stereo camera rectification in a Vulkan compute pass, on its own device. Linked
# by the Android service only (ipc_server); built wherever there is Vulkan, so
# the host tests run it.
#
if(XRT_HAVE_VULKAN)
	add_subdirectory(vk_stereo_remap)
endif()

###
# Native OpenGL compositor (bypasses Vulkan entirely)
#
# Win32 + macOS only: those are the only platforms that link it (st_oxr's
# XRT_HAVE_GL_NATIVE_COMPOSITOR arms). Linux is Vulkan-only — no GL window
# backend exists (#709) — and Android uses GLES (XRT_HAVE_OPENGL is never
# set there).
if((WIN32 OR APPLE) AND XRT_HAVE_OPENGL)
	add_subdirectory(gl)
endif()

###
# D3D11 Service compositor (for hybrid mode)
#
if(WIN32 AND XRT_FEATURE_HYBRID_MODE)
	add_subdirectory(d3d11_service)
endif()
