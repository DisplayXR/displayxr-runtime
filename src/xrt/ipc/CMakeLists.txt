# Copyright 2020-2021, Collabora, Ltd.
# SPDX-License-Identifier: BSL-1.0

###
# Generator

foreach(
	fn
	ipc_protocol_generated.h
	ipc_client_generated.h
	ipc_client_generated.c
	ipc_server_generated.h
	ipc_server_generated.c
	)
	add_custom_command(
		OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${fn}"
		COMMAND
			${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.py
			${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.json
			"${CMAKE_CURRENT_BINARY_DIR}/${fn}"
		VERBATIM
		DEPENDS
			${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.py
			${CMAKE_CURRENT_SOURCE_DIR}/shared/ipcproto/common.py
			${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.json
		COMMENT "Generating ${fn} from protocol JSON description"
		)
endforeach()

set(IPC_COMMON_SOURCES
    ${CMAKE_CURRENT_BINARY_DIR}/ipc_protocol_generated.h
    shared/ipc_lift_caps.h
    shared/ipc_message_channel.h
    shared/ipc_shmem.c
    shared/ipc_shmem.h
    shared/ipc_utils.c
    shared/ipc_utils.h
	)

add_library(ipc_shared STATIC ${IPC_COMMON_SOURCES})
target_include_directories(
	ipc_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}
	)

if(WIN32)
	target_sources(ipc_shared PRIVATE shared/ipc_message_channel_windows.cpp)
else()
	target_sources(ipc_shared PRIVATE shared/ipc_message_channel_unix.c)
endif()

target_link_libraries(ipc_shared PRIVATE aux_util)

if(NOT WIN32)
	# XR_DXR_lift's CPU image kind over the graphics-buffer transport (POSIX).
	target_sources(ipc_shared PRIVATE shared/ipc_cpu_buffer.c shared/ipc_cpu_buffer.h)
endif()

if(APPLE)
	target_sources(ipc_shared PRIVATE shared/ipc_metal_utils.m)
	target_link_libraries(ipc_shared PRIVATE "-framework Metal" "-framework IOSurface" "-framework CoreFoundation")
endif()

if(RT_LIBRARY)
	target_link_libraries(ipc_shared PUBLIC ${RT_LIBRARY})
endif()

###
# Client

add_library(
	ipc_client STATIC
	${CMAKE_CURRENT_BINARY_DIR}/ipc_client_generated.c
	${CMAKE_CURRENT_BINARY_DIR}/ipc_client_generated.h
	client/ipc_client.h
	client/ipc_client_compositor.c
	client/ipc_client_connection.c
	client/ipc_client_lift.c
	client/ipc_client_lift.h
	client/ipc_client_service_link.c
	client/ipc_client_service_link.h
	client/ipc_client_stereo_camera.c
	client/ipc_client_stereo_camera.h
	client/ipc_client_device.c
	client/ipc_client_hmd.c
	client/ipc_client_instance.c
	client/ipc_client_session.c
	client/ipc_client_space_overseer.c
	client/ipc_client_system.c
	client/ipc_client_system_devices.c
	client/ipc_client_weave_window.c
	client/ipc_client_weave_window.h
	client/ipc_client_xdev.c
	client/ipc_client_xdev.h
	)
target_include_directories(
	ipc_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}
	)
if(WIN32)
	# Enable auto-launch of displayxr-service when service mode is enabled
	if(XRT_FEATURE_SERVICE AND NOT DEFINED XRT_SERVICE_EXECUTABLE)
		set(XRT_SERVICE_EXECUTABLE "displayxr-service")
	endif()
	if(XRT_SERVICE_EXECUTABLE)
		target_compile_definitions(
			ipc_client PUBLIC XRT_SERVICE_EXECUTABLE="${XRT_SERVICE_EXECUTABLE}.exe"
			)
	endif()

	target_link_libraries(ipc_client PRIVATE winmm)

	# Window-drag phase snap of a window-bound IPC session's own window: the
	# shared drag-snap subclass (compositor/util), answered by the service over
	# compositor_snap_window_rect.
	if(TARGET comp_tt_drag_snap)
		target_link_libraries(ipc_client PRIVATE comp_tt_drag_snap)
		target_compile_definitions(ipc_client PRIVATE IPC_CLIENT_HAVE_DRAG_SNAP)
	endif()
endif()
target_link_libraries(ipc_client PRIVATE aux_util ipc_shared)
# Phase 2.D: ipc_client_compositor.c translates wire workspace_input_event
# wire records into the public XrWorkspaceInputEventDXR struct. Pulling the
# vendor-API openxr headers here is acceptable — the public surface is part
# of the runtime ABI and the IPC bridge is already a thin translator.
target_link_libraries(ipc_client PRIVATE xrt-external-openxr)

if(ANDROID)
	# Need android_instance_base on the client side too.
	target_link_libraries(ipc_client PRIVATE aux_android)
endif()

###
# Server

# ADR-053 (#2005): the XR_DXR_lift v3 handlers' adapter onto the conversion
# core. Its own target (no generated headers, no compositor) so it is
# host-testable with a CPU fake provider (tests_ipc_lift_core).
add_library(ipc_server_conv STATIC server/ipc_server_conv.c server/ipc_server_conv.h)
target_include_directories(ipc_server_conv PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ipc_server_conv PUBLIC conv_runtime xrt-interfaces PRIVATE conv_store aux_util aux_os xrt-external-cjson)
if(NOT WIN32)
	# The POSIX CPU I/O glue (no D3D11 device): spec-4 CPU kinds.
	target_sources(ipc_server_conv PRIVATE server/ipc_server_conv_cpu.c server/ipc_server_conv_cpu.h)
	target_link_libraries(ipc_server_conv PRIVATE ipc_shared)
endif()

add_library(
	ipc_server STATIC
	${CMAKE_CURRENT_BINARY_DIR}/ipc_server_generated.c
	${CMAKE_CURRENT_BINARY_DIR}/ipc_server_generated.h
	server/ipc_server.h
	server/ipc_server_handler.c
	server/ipc_server_per_client_thread.c
	server/ipc_server_peer_creds.c
	server/ipc_server_peer_creds.h
	server/ipc_server_process.c
	server/ipc_server_status.c
	server/ipc_server_stereo_camera.c
	server/ipc_server_stereo_camera.h
	)
target_include_directories(
	ipc_server
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
	PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
	PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../compositor  # For d3d11_service headers
	)
target_link_libraries(ipc_server PRIVATE aux_util aux_util_process aux_util_debug_gui ipc_shared aux_math)
# ADR-053 (#2005): the v3 lift handlers route to the conversion core through it.
target_link_libraries(ipc_server PUBLIC ipc_server_conv)
# ADR-043 Amendment 4: the UVC side-by-side stereo camera source's capture backend.
target_link_libraries(ipc_server PRIVATE aux_os_uvc)

# DXR_STEREO_CAMERA_VK_REMAP (on by default): the stereo camera's rectification
# in a Vulkan compute pass. Android only for now.
if(ANDROID AND TARGET comp_vk_stereo_remap)
	target_link_libraries(ipc_server PRIVATE comp_vk_stereo_remap)
	target_compile_definitions(ipc_server PRIVATE XRT_HAVE_STEREO_CAMERA_VK_REMAP)
endif()

# Link the D3D11 service compositor — the IPC handlers call its
# vendor-agnostic helpers for predicted eye positions, per-client window
# metrics, and Kooima view-pose compute. The compositor's helpers dispatch
# through the display-processor iface at runtime, so the IPC layer has no
# static dependency on any specific vendor driver (issue #256 / ADR-019).
if(WIN32 AND XRT_FEATURE_HYBRID_MODE)
	target_link_libraries(ipc_server PRIVATE comp_d3d11_service)
	target_sources(ipc_server PRIVATE server/ipc_server_share_tap_d3d11.c)
	target_compile_definitions(ipc_server PRIVATE XRT_HAVE_D3D11_SERVICE_COMPOSITOR)
	# ADR-053 P1a (#2003): the compositor's GPU glue + the dp-lift backend,
	# attached to the conversion core once the device exists.
	target_sources(ipc_server PRIVATE server/ipc_server_conv_d3d11.c)
endif()

# XR_DXR_stereo_camera v10: D3D11_TEXTURE streams.
if(WIN32)
	target_sources(ipc_server PRIVATE server/ipc_server_stereo_camera_d3d11.cpp
	                                  server/ipc_server_stereo_camera_d3d11.h)
	target_link_libraries(ipc_server PRIVATE d3d11 dxgi d3dcompiler)
	target_compile_definitions(ipc_server PRIVATE XRT_HAVE_STEREO_CAMERA_D3D11)
endif()

# ADR-053 P5: the POSIX counterpart -- the conversion core's Vulkan glue
# (vk_conv: image allocation, S5 view synthesis, S6 readback) attached to the
# system compositor's Vulkan device on macOS and desktop Linux.
if(TARGET comp_vk_conv AND (APPLE OR (XRT_HAVE_LINUX AND NOT ANDROID)))
	target_link_libraries(ipc_server PRIVATE comp_vk_conv)
	target_compile_definitions(ipc_server PRIVATE XRT_HAVE_VK_CONV_SERVICE)
	target_sources(ipc_server PRIVATE server/ipc_server_conv_vk.c)
endif()

# Qwerty driver stereo state access for camera-centric controls
if(XRT_BUILD_DRIVER_QWERTY)
	target_include_directories(ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../drivers/qwerty)
	target_link_libraries(ipc_server PRIVATE drv_qwerty)
	target_compile_definitions(ipc_server PRIVATE XRT_BUILD_DRIVER_QWERTY)
endif()

# No libsystemd link (#1744): the Linux mainloop reads the socket-activation
# hand-off (LISTEN_PID/LISTEN_FDS, sd_listen_fds(3)'s whole protocol) itself.
# Linking it only on hosts that happen to have libsystemd-dev made the shipped
# service's DT_NEEDED depend on the build box, and the .deb's STABLE_SONAMES
# gate refuses libsystemd.so.0.

if(ANDROID)
	add_library(
		ipc_android STATIC
		android/ipc_client_android.cpp
		android/ipc_client_android.h
		android/org.freedesktop.monado.ipc.cpp
		android/org.freedesktop.monado.ipc.hpp
		android/org.freedesktop.monado.ipc.impl.hpp
		)
	target_link_libraries(
		ipc_android PUBLIC xrt-external-jni-wrap xrt-external-jnipp aux_android
		)
	target_sources(
		ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_android.c
		)
	# Android compiles the comp_multi shared surface since the workspace overlay
	# mode (#1006, ADR-036 D4), so the workspace handler arms — and their generic
	# per-target input queues, shared with macOS / desktop Linux — are linked here
	# too. Nothing feeds them pointer input on Android yet; the queues stay empty.
	target_sources(
		ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_input_queue.c
				   ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_input_queue.h
		)
	target_link_libraries(
		ipc_shared
		PUBLIC ${ANDROID_LIBRARY}
		PRIVATE aux_android ipc_android
		)
elseif(XRT_HAVE_LINUX)
	target_sources(
		ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_linux.c
		)
	# The desktop-Linux weave arms (#1699) include multi/comp_multi_private.h,
	# which pulls in the Vulkan headers; aux_vk exposes ${Vulkan_INCLUDE_DIR}
	# publicly — same reason as the macOS arm below. Harmless when the weave
	# engine is not built (XRT_FEATURE_COMP_MULTI_WEAVE_LINUX OFF): a static
	# library nobody references adds nothing to the link.
	if(XRT_HAVE_VULKAN)
		target_link_libraries(ipc_server PRIVATE aux_vk)
	endif()
	# Desktop-Linux shared spatial surface (#710, #967): the workspace handler
	# arms use the generic per-target input queues (shared with macOS), fed by
	# the service window's input capture (comp_window_linux -> sink installed
	# by ipc_server_linux_input.c).
	if(NOT ANDROID)
		target_sources(
			ipc_server
			PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_input_queue.c
				${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_input_queue.h
			)
	endif()
	if(TARGET comp_linux_window)
		target_sources(
			ipc_server
			PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_linux_input.c
				${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_linux_input.h
			)
		target_link_libraries(ipc_server PRIVATE comp_linux_window)
	endif()
elseif(APPLE)
	target_sources(
		ipc_server
		PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_macos.c
			# AppKit pump so the macOS service's main thread can service the
			# compositor's render-thread NSWindow creation (shell Tier 1, #48).
			${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_macos_appkit.m
			${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_macos_appkit.h
			# Key character -> Win32 VK code for the AppKit pump (#2782).
			${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_macos_keys.c
			${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_macos_keys.h
			# Generic input-event queue: AppKit pump captures NSEvents → IPC
			# handler drains → client app polls (keyboard/mouse forwarding, #48).
			${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_input_queue.c
			${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_input_queue.h
		)
	# Carbon: RegisterEventHotKey for the system-wide Control+Shift+Space workspace toggle
	# (the service has no window before a controller connects, so the toggle can't
	# be an NSEvent — it must be a global hotkey, #61).
	target_link_libraries(ipc_server PRIVATE "-framework CoreFoundation" "-framework Cocoa" "-framework Carbon")
	# The macOS handler's DP-sourced server-side Kooima (#48) includes
	# multi/comp_multi_private.h, which pulls in the Vulkan headers; aux_vk
	# exposes ${Vulkan_INCLUDE_DIR} publicly. (Android gets these via the NDK
	# sysroot; Windows uses the D3D11 service compositor instead.)
	if(XRT_HAVE_VULKAN)
		target_link_libraries(ipc_server PRIVATE aux_vk)
	endif()
elseif(WIN32)
	target_sources(
		ipc_server
		PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_windows.cpp
		)

	target_link_libraries(ipc_server PRIVATE winmm)
endif()
