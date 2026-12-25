# Copyright 2018-2024, Collabora, Ltd.
# SPDX-License-Identifier: BSL-1.0

cmake_minimum_required(VERSION 3.22)
# The version is derived, never written here (#1790): the nearest vX.Y.Z tag
# reachable from HEAD -- exactly the tag on a release build, the last release
# on every commit after it (u_git_tag then says v2.51.1-3-g<sha>). One
# derivation for every platform and every build (CI, /release, local): see
# cmake/DisplayXRVersion.cmake for the scheme and the source-tarball fallbacks.
include("${CMAKE_CURRENT_LIST_DIR}/cmake/DisplayXRVersion.cmake")
dxr_runtime_version_resolve()
project(
	XRT
	VERSION ${DXR_RUNTIME_VERSION}
	LANGUAGES C CXX
	DESCRIPTION "DisplayXR Runtime (based on Monado/XRT)"
	)
message(
	STATUS
		"DisplayXR runtime version ${DXR_RUNTIME_VERSION} (${DXR_RUNTIME_VERSION_DESCRIBE}, from ${DXR_RUNTIME_VERSION_SOURCE})"
	)
# What the binaries in this tree were built as, for packaging scripts
# (package_deb_linux.sh, build_macos.sh) that must name their output after it.
dxr_runtime_version_lines(_dxr_version_lines)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/displayxr-version.txt" "${_dxr_version_lines}")

if(APPLE)
	enable_language(OBJC)
endif()

if(MSVC)
    STRING(REPLACE "/O2" "/Od" CMAKE_CXX_FLAGS_RELWITHDEBINFO ${CMAKE_CXX_FLAGS_RELWITHDEBINFO})
    SET(CMAKE_CXX_FLAGS_RELWITHDEBINFO ${CMAKE_CXX_FLAGS_RELWITHDEBINFO} CACHE STRING "compile flags" FORCE)

    set(CMAKE_VS_INCLUDE_INSTALL_TO_DEFAULT_BUILD 1)

    # Real symbols in Release: /Z7 embeds debug info in the objects (no
    # compiler-PDB write contention under Ninja parallelism); /DEBUG at link
    # emits the .pdb. /OPT:REF /OPT:ICF restore the dead-code stripping and
    # COMDAT folding that a bare /DEBUG would silently disable, so Release
    # codegen is unchanged — the only new artifact is the .pdb next to the
    # binary. PDBs are never packed by the installer (it Files *.dll and
    # named .exes only); select targets install theirs to _package/bin for
    # dev-deploy debugging.
    string(APPEND CMAKE_C_FLAGS_RELEASE " /Z7")
    string(APPEND CMAKE_CXX_FLAGS_RELEASE " /Z7")
    string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " /DEBUG /OPT:REF /OPT:ICF")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS_RELEASE " /DEBUG /OPT:REF /OPT:ICF")
endif()

# CMake 3.11 introduced CMP0072 - Prefer GLVND
if(POLICY CMP0072)
	cmake_policy(SET CMP0072 NEW)
endif()

# CMake 3.14 introduced CMP0083 - Control generation of Position Independent Executable (PIE)
if(POLICY CMP0083)
	cmake_policy(SET CMP0083 NEW)
endif()

set(_default_absolute ON)
if(WIN32)
	set(_default_absolute OFF)
endif()
option(
	XRT_OPENXR_INSTALL_ABSOLUTE_RUNTIME_PATH
	"Use the absolute path to the runtime in the installed manifest, rather than a bare filename."
	OFF
	)
option(
	XRT_OPENXR_INSTALL_MANIFEST_RELATIVE_RUNTIME_PATH
	"If XRT_OPENXR_INSTALL_ABSOLUTE_RUNTIME_PATH is off, use a relative path from the manifest to the runtime."
	ON
	)
if(NOT WIN32 AND NOT ANDROID)
	option(
		XRT_OPENXR_INSTALL_ACTIVE_RUNTIME
		"Make DisplayXR the system-wide default OpenXR runtime on install (requires superuser permissions)"
		OFF
		)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Generates a `compile_commands.json` to help IDE intergration
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

###
# Dependencies
###
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/sanitizers")
include(OptionWithDeps)
include(SPIR-V)
include(GNUInstallDirs)
# u_git_tag (runtimeName, `displayxr-cli info`, the IPC client<->service gate):
# the same describe the version number above came from.
set(GIT_DESC "${DXR_RUNTIME_VERSION_DESCRIBE}")
if(NOT ${CMAKE_VERSION} VERSION_LESS 3.9)
	include(CheckIPOSupported)
	check_ipo_supported(RESULT HAS_IPO)
endif()

# Android SDK doesn't look for 3.8 and 3.9, which is what new distros ship with.
set(Python_ADDITIONAL_VERSIONS 3.8 3.9)
if(NOT CMAKE_VERSION VERSION_LESS 3.12)
	find_package(Python3 REQUIRED Interpreter)
	set(PYTHON_EXECUTABLE Python3::Interpreter)
else()
	find_program(PYTHON_EXECUTABLE python3)
	if(PYTHON_EXECUTABLE MATCHES "WindowsApps")
		# If you receive this error, you will have to install Python 3 or try harder to tell CMake where it is.
		message(
			FATAL_ERROR
				"Found WindowsApps alias for Python. Make sure Python3 is installed, then choose 'Manage App Execution Aliases' in Start and disable the aliases for Python."
			)
	endif()
endif()

#
# For backwards compatibility with both version schemes,
# we find any Eigen3 package (in config mode) and check
# the version manually rather than using find_package
# version constraints.
#
find_package(Eigen3 REQUIRED NO_MODULE)
if(Eigen3_VERSION VERSION_LESS "3.3")
	message(FATAL_ERROR "Eigen3 version ${Eigen3_VERSION} is too old, need at least 3.3")
endif()

find_package(Vulkan MODULE)
find_package(JPEG MODULE)
find_package(SDL2 CONFIG)
find_package(ZLIB MODULE)
find_package(cJSON MODULE)

# displayxr_mcp — MCP server framework + stdio↔socket adapter. Lives in
# its own repo so the spec, transport, and tool registry version
# independently from the runtime, and so workspace controllers (incl.
# displayxr-shell) can pick up the same surface without re-vendoring.
include(FetchContent)
FetchContent_Declare(displayxr_mcp
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-mcp.git
    GIT_TAG v0.5.8)
# Build the stdio↔socket adapter alongside the lib so the Phase A test
# scripts under tests/mcp/ can find a binary at a known path during dev
# (build/_deps/displayxr_mcp-build/displayxr-mcp). Production
# installations get the adapter from the separate displayxr-mcp package
# instead, so suppress install rules here.
set(DISPLAYXR_MCP_BUILD_ADAPTER ON CACHE BOOL "" FORCE)
set(DISPLAYXR_MCP_INSTALL OFF CACHE BOOL "" FORCE)

# xrt-pthreads must exist before FetchContent_MakeAvailable processes
# displayxr_mcp's CMakeLists.txt — its check at line 87 picks up the
# parent project's `xrt-pthreads` target via the first branch when
# present, otherwise falls back to vcpkg `PThreads4W`. Without this
# ordering, MinGW cross-compile fails configure (no vcpkg, no
# xrt-pthreads yet defined). See #208.
add_library(xrt-pthreads INTERFACE)
if(WIN32 AND NOT MINGW)
	find_package(pthreads_windows REQUIRED)
	target_link_libraries(xrt-pthreads INTERFACE PThreads4W::PThreads4W_CXXEXC)
else()
	set(CMAKE_THREAD_PREFER_PTHREAD ON)
	find_package(Threads)
	target_link_libraries(xrt-pthreads INTERFACE Threads::Threads)
	target_compile_definitions(xrt-pthreads INTERFACE _GNU_SOURCE)
endif()

# Linux links every static lib — including the FetchContent'd displayxr_mcp —
# into the runtime shared object (openxr_displayxr.so), which requires -fPIC
# across all of them. macOS is PIC by default and Windows DLLs don't need it, so
# scope this to Linux. Must be set BEFORE the FetchContent target is created so
# it inherits the property. See docs/roadmap/linux-support.md.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

FetchContent_MakeAvailable(displayxr_mcp)

if(NOT WIN32)
	find_package(EGL MODULE)
	find_package(Systemd MODULE)
	find_package(OpenGLES MODULE COMPONENTS V3)
	find_library(RT_LIBRARY rt)
endif()
if(NOT ANDROID AND NOT MSVC)
	find_package(PkgConfig MODULE)
endif()
if(ANDROID)
	find_library(ANDROID_LIBRARY android)
	find_library(ANDROID_LOG_LIBRARY log)
endif()
# D3D is disabled on MINGW as WIL is lacking official support.
if(WIN32 AND NOT MINGW)
	find_package(wil CONFIG)
	set(D3D11_LIBRARY d3d11)
	set(D3D12_LIBRARY d3d12)
	set(DXGI_LIBRARY dxgi)
	set(WINDOWSAPP_LIBRARY WindowsApp)
endif()

#https://github.com/arsenm/sanitizers-cmake
find_package(Sanitizers MODULE)

# xrt-pthreads is now defined above, just before
# FetchContent_MakeAvailable(displayxr_mcp), so its target check
# resolves on every platform including MinGW. See #208.

find_package(OpenGL)
set(OPENGL_WITHOUT_GLX_FOUND ${OPENGL_FOUND})
if(APPLE)
	set(XRT_HAVE_MACOS YES)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	set(XRT_HAVE_LINUX YES)
	# udev drives ONLY the legacy VR device prober (gated by XRT_HAVE_LIBUDEV,
	# DEPENDS UDEV_FOUND below). A 3D-display runtime discovers its display
	# processor through the plug-in loader, not udev, so a missing libudev must
	# NOT fail configure — degrade to the no-udev prober path instead. Was
	# `REQUIRED`; relaxed for the Linux bring-up. See docs/roadmap/linux-support.md.
	find_package(udev)
	if(PKGCONFIG_FOUND)
		pkg_check_modules(XCB xcb xcb-randr x11-xcb)
		# xcb-shape: optional — gives the adopt-own-window hosted child window an
		# empty input region so input falls through to the app (#2322). Without
		# it the mode still works but the child takes pointer events.
		pkg_check_modules(XCB_SHAPE xcb-shape)
		# Xlib + Xrandr: only needed for the direct-scanout present path
		# (VK_EXT_acquire_xlib_display steals a RandR output as a VkDisplayKHR,
		# bypassing Xorg/compositor — ST-5539). Optional; absence just leaves
		# the compositor on the XCB present path.
		pkg_check_modules(XLIB_XRANDR x11 xrandr)
		# Wayland client for the app-provided-surface present path (runtime#757
		# WS3b, XR_DXR_wayland_surface_binding). Optional — X11/XCB is the
		# primary desktop path.
		pkg_check_modules(WAYLAND wayland-client)
		# libdbus for the Wayland window-geometry provider (#817): consumes
		# the per-window global geometry the compositor publishes on the
		# session bus (GNOME Shell extension window-geometry@displayxr.org),
		# since Wayland never exposes a surface's absolute position to its
		# client. Optional — absence just keeps Wayland weaving display-scoped.
		pkg_check_modules(DBUS dbus-1)
	endif()
endif()

# This one is named differently because that's what CTest uses
option(BUILD_TESTING "Enable building of the test suite?" ON)

# cmake-format: off
option_with_deps(CMAKE_INTERPROCEDURAL_OPTIMIZATION "Enable inter-procedural (link-time) optimization" DEFAULT OFF DEPENDS HAS_IPO)
option(XRT_HAVE_TRACY "Enable Tracy support for tracing, make sure to set XRT_FEATURE_TRACING as well." OFF)

# Vendor source isolation (ADR-019, issue #256/#263) — the runtime DLL
# holds zero vendor identifiers in its link line. Vendor drv_*
# implementations (Leia SR etc.) ship from separate repos as plug-in
# DLLs loaded via registry-driven discovery at xrCreateInstance. See
# DisplayXR/displayxr-leia-plugin and the post-#263 onboarding guide at
# docs/guides/vendor-plugin-onboarding.md.

# Graphics deps to use (sorted in each group, groups thematic and ordered to handle internal deps: e.g. EGL and SDL2 need OpenGL/GLES)
option_with_deps(XRT_HAVE_OPENGL "Enable OpenGL Graphics API support" DEPENDS OPENGL_WITHOUT_GLX_FOUND)
# OpenGL GLX removed — lightweight runtime doesn't use X11 GLX
option_with_deps(XRT_HAVE_OPENGLES "Enable OpenGL-ES Graphics API support" DEPENDS OpenGLES_FOUND)

option_with_deps(XRT_HAVE_EGL "Enable OpenGL(-ES) on EGL Graphics API support" DEPENDS EGL_FOUND "XRT_HAVE_OPENGL OR XRT_HAVE_OPENGLES")
option_with_deps(XRT_HAVE_SDL2 "Enable use of SDL2" DEPENDS SDL2_FOUND XRT_HAVE_OPENGL)

option_with_deps(XRT_HAVE_DXGI "Use DXGI APIs for some Windows-specific functionality" DEPENDS DXGI_LIBRARY)
option_with_deps(XRT_HAVE_WIL "Use WIL for Windows-specific functionality" DEPENDS wil_FOUND)
option_with_deps(XRT_HAVE_WINRT "Use WinRT APIs for some Windows-specific functionality" DEPENDS WINDOWSAPP_LIBRARY)

option_with_deps(XRT_HAVE_VULKAN "Enable Vulkan Graphics API support (also needed for compositor)" DEPENDS VULKAN_FOUND)

# struct vk_bundle (vk_helpers.h) gains an encode_queue field when the Vulkan
# headers define VK_KHR_video_encode_queue (1.3.274+). A desktop-Linux display
# plug-in that shares vk_bundle but is built against older headers (the 22.04
# packaged ones) disagrees on every field after it. Warn rather than fail: the
# 24.04/26.04 and Newest builds use newer headers on purpose.
if(XRT_HAVE_VULKAN AND XRT_HAVE_LINUX AND NOT ANDROID)
	include(CheckCSourceCompiles)
	set(CMAKE_REQUIRED_INCLUDES ${Vulkan_INCLUDE_DIR})
	check_c_source_compiles(
		"#include <vulkan/vulkan_core.h>
#ifdef VK_KHR_video_encode_queue
#error vk_bundle has encode_queue
#endif
int main(void) { return 0; }"
		XRT_VK_BUNDLE_WITHOUT_ENCODE_QUEUE
		)
	unset(CMAKE_REQUIRED_INCLUDES)
	if(NOT XRT_VK_BUNDLE_WITHOUT_ENCODE_QUEUE)
		message(
			WARNING
				"These Vulkan headers define VK_KHR_video_encode_queue, so struct vk_bundle "
				"carries encode_queue. A display plug-in built against older headers "
				"(Ubuntu 22.04's packaged ones) disagrees on the vk_bundle layout; build the "
				"plug-in against the same headers as the runtime."
			)
	endif()
endif()
option_with_deps(XRT_HAVE_METAL "Enable Metal Graphics API support" DEPENDS APPLE)
option_with_deps(XRT_HAVE_D3D11 "Enable Direct3D 11 Graphics API support" DEPENDS D3D11_LIBRARY XRT_HAVE_VULKAN XRT_HAVE_DXGI XRT_HAVE_WIL)
option_with_deps(XRT_HAVE_D3D12 "Enable Direct3D 12 Graphics API support" DEPENDS D3D12_LIBRARY XRT_HAVE_D3D11 XRT_HAVE_VULKAN XRT_HAVE_DXGI XRT_HAVE_WIL)
option_with_deps(XRT_HAVE_XCB "Enable xcb support" DEPENDS XCB_FOUND)
# Direct-scanout present path (Linux): Xlib+Xrandr to acquire a RandR output as a
# VkDisplayKHR (VK_EXT_acquire_xlib_display / VK_KHR_display). Optional — the
# compositor falls back to the XCB window path when absent. ST-5539.
option_with_deps(XRT_HAVE_XLIB_XRANDR "Enable Xlib/Xrandr direct-scanout present (Linux)" DEPENDS XLIB_XRANDR_FOUND XRT_HAVE_XCB)
option_with_deps(XRT_HAVE_WAYLAND "Enable Wayland app-surface present path (XR_DXR_wayland_surface_binding)" DEPENDS WAYLAND_FOUND XRT_HAVE_VULKAN)
# Wayland windowed weaving (#817): D-Bus client of the compositor-side
# window-geometry service. Without it Wayland apps weave display-scoped.
option_with_deps(XRT_HAVE_DBUS "Enable D-Bus (Wayland window-geometry provider)" DEPENDS DBUS_FOUND)

# System deps to use (sorted)
option_with_deps(XRT_HAVE_LIBUDEV "Enable libudev (used for device probing on Linux)" DEPENDS UDEV_FOUND)
option_with_deps(XRT_HAVE_SYSTEMD "Enable systemd support" DEPENDS Systemd_FOUND)

# Only use system cJSON if it includes https://github.com/DaveGamble/cJSON/pull/377
option_with_deps(XRT_HAVE_SYSTEM_CJSON "Enable cJSON from system, instead of bundled source" DEPENDS CJSON_FOUND "cJSON_VERSION VERSION_GREATER_EQUAL 1.7.13")

option(XRT_MODULE_IPC "Enable the build of the IPC layer" ON)
option(XRT_MODULE_COMPOSITOR "Enable the compositor at all" ON)
# Lightweight runtime: Vulkan server compositor disabled.
# Native compositors (D3D11/Metal) handle rendering directly.
set(XRT_MODULE_COMPOSITOR_MAIN OFF CACHE BOOL "Build main compositor (DISABLED — lightweight runtime)" FORCE)
option_with_deps(XRT_MODULE_COMPOSITOR_NULL "Build testing null compositor" DEPENDS XRT_MODULE_COMPOSITOR XRT_HAVE_VULKAN)
option(XRT_MODULE_CLI "Build displayxr-cli" ON)
option(XRT_MODULE_OPENXR_STATE_TRACKER "Build OpenXR State Tracker" ON)

# Feature configuration (sorted)
option_with_deps(XRT_FEATURE_AHARDWARE_BUFFER "Enable AHardwareBuffer for XrSwapchain images on Android (API-level 26+) platforms" DEPENDS ANDROID)
option_with_deps(XRT_FEATURE_COLOR_LOG "Enable logging in color on supported platforms" DEPENDS "XRT_HAVE_LINUX OR XRT_HAVE_MACOS")
option_with_deps(XRT_FEATURE_OPENXR "Build OpenXR runtime target" DEPENDS XRT_MODULE_OPENXR_STATE_TRACKER XRT_MODULE_COMPOSITOR_NULL)
set(XRT_FEATURE_OPENXR_DEBUG_UTILS OFF) # Has never been enabled
option_with_deps(XRT_FEATURE_RENDERDOC "Enable RenderDoc API" DEPENDS "RT_LIBRARY OR WIN32 OR ANDROID")
option_with_deps(XRT_FEATURE_SERVICE "Enable separate service module for OpenXR runtime" DEPENDS XRT_MODULE_IPC XRT_FEATURE_OPENXR)
option_with_deps(XRT_FEATURE_SERVICE_SYSTEMD "Enable systemd socket activation of the service" DEPENDS XRT_HAVE_SYSTEMD XRT_FEATURE_SERVICE)
option(XRT_FEATURE_SSE2 "Build using SSE2 instructions, if building for 32-bit x86" ON)
option_with_deps(XRT_FEATURE_TRACING "Enable debug tracing on supported platforms" DEFAULT OFF DEPENDS "XRT_HAVE_PERCETTO OR XRT_HAVE_TRACY")
option_with_deps(XRT_FEATURE_WINDOW_PEEK "Enable a window that displays the content of the HMD on screen" DEPENDS XRT_HAVE_SDL2)
option_with_deps(XRT_FEATURE_DEBUG_GUI "Enable debug window to be used" DEPENDS XRT_HAVE_SDL2)
# Hybrid mode: ONE runtime binary that carries both the in-process native
# compositor and the IPC client, and picks between them per process at
# xrt_instance_create (XRT_FORCE_MODE, workspace/present-owner capability,
# sandbox detection). Windows has shipped this since day one; ANDROID joins it
# in the flavor merge (#1031) so a single runtime APK serves in-process apps
# (Arch A) and IPC clients (Arch C satellites, weave present-owners, the
# browser) without two mutually-exclusive installs. Desktop LINUX joins it for
# the .deb (#1744): the packaged runtime keeps in-process native Vulkan for
# ordinary apps and routes XR_DXR_weave present-owners (the browser) and
# workspace controllers to displayxr-service, which the .deb socket-activates.
option_with_deps(XRT_FEATURE_HYBRID_MODE "Enable hybrid in-process/IPC mode (native compositor for normal apps, IPC for sandboxed/present-owner apps)" DEFAULT OFF DEPENDS "WIN32 OR APPLE OR ANDROID OR XRT_HAVE_LINUX" XRT_MODULE_IPC XRT_FEATURE_OPENXR "XRT_HAVE_D3D11 OR APPLE OR ANDROID OR XRT_HAVE_LINUX")

# Desktop-Linux XR_DXR_weave engine on the comp_multi service path (#1699, piece
# R2): comp_multi_weave_linux.c, the counterpart of comp_multi_weave_macos.c /
# comp_multi_weave_android.c. The IPC server's weave fences key on it (via
# COMP_MULTI_HAVE_WEAVE in comp_multi_interface.h). Stage A (OPAQUE_FD in/out,
# synchronous) is built by default; stage B (dma-buf + modifiers + sync_file
# fences) lands behind the same option once the R4 wire and R5 aux_vk helpers
# exist. OFF compiles the Linux service back to "no weave engine".
option_with_deps(XRT_FEATURE_COMP_MULTI_WEAVE_LINUX "Build the desktop-Linux XR_DXR_weave engine on comp_multi (#1699)" DEFAULT ON DEPENDS "XRT_HAVE_LINUX AND NOT ANDROID" XRT_HAVE_VULKAN XRT_MODULE_COMPOSITOR)

if (XRT_FEATURE_SERVICE)
	# Disable the client debug gui by default for out-of-proc -
	# too many clients have problems with depending on SDL/GStreamer/etc and we rarely use it in this configuration
	option_with_deps(XRT_FEATURE_CLIENT_DEBUG_GUI "Allow clients to have their own instances of the debug gui" DEFAULT OFF DEPENDS XRT_FEATURE_DEBUG_GUI)
else()
	# Enable the client debug gui by default for in-proc -
	# In in-proc, the client debug gui is the same as the server debug gui, and we use it a lot in this configuration
	option_with_deps(XRT_FEATURE_CLIENT_DEBUG_GUI "Allow clients to have their own instances of the debug gui" DEFAULT ON DEPENDS XRT_FEATURE_DEBUG_GUI)

	# This is an advanced feature, for if you want the client module without the service.
	# Typically only used in derived runtimes or to build the client and service with different build options
	# (such as Android C++ standard library) that do not affect the IPC ABI.
	option_with_deps(XRT_FEATURE_CLIENT_WITHOUT_SERVICE "Enable building OpenXR runtime as IPC client without simultaneously building the service" DEFAULT OFF DEPENDS XRT_MODULE_IPC XRT_FEATURE_OPENXR "NOT XRT_FEATURE_SERVICE")
endif()

# Do not manually set XRT_FEATURE_IPC_CLIENT, it is always computed
if(XRT_FEATURE_SERVICE OR XRT_FEATURE_CLIENT_WITHOUT_SERVICE)
	set(XRT_FEATURE_IPC_CLIENT ON)
else()
	set(XRT_FEATURE_IPC_CLIENT OFF)
endif()

# systemd detailed config
option_with_deps(XRT_INSTALL_SYSTEMD_UNIT_FILES "Install user unit files for systemd socket activation on installation" DEPENDS XRT_HAVE_SYSTEMD)
option_with_deps(XRT_INSTALL_ABSOLUTE_SYSTEMD_UNIT_FILES "Use an absolute path to monado-system in installed user unit files for systemd socket activation" DEPENDS XRT_HAVE_SYSTEMD)

# Drivers to build
option_with_deps(XRT_BUILD_DRIVER_QWERTY "Enable Qwerty driver" DEPENDS "XRT_HAVE_SDL2 OR WIN32 OR APPLE OR XRT_HAVE_XCB")
set(XRT_IPC_MSG_SOCK_FILENAME displayxr_comp_ipc CACHE STRING "Service socket filename")
set(XRT_IPC_SERVICE_PID_FILENAME displayxr.pid CACHE STRING "Service pidfile filename")
set(XRT_OXR_RUNTIME_SUFFIX displayxr CACHE STRING "OpenXR client library suffix")

# RUNTIME_TARGET is the CMake target name of the runtime DLL. It is defined
# canonically in `src/xrt/targets/openxr/CMakeLists.txt` with `CACHE INTERNAL
# ... FORCE`, but that subdirectory is added AFTER `src/xrt/drivers/`, where
# the plug-in DLLs (drv_leia_plugin, drv_sim_display_plugin) reference
# `${RUNTIME_TARGET}` in `$<TARGET_LINKER_FILE:...>` generator expressions
# and `add_dependencies(...)`. On a fresh-cache configure, `${RUNTIME_TARGET}`
# is empty when drivers/ runs, and the generator expression `$<TARGET_LINKER_FILE:>`
# is rejected as malformed (caught by macOS CI, latent on Windows because
# the partial-cache second-pass populates it). Set it here so it's defined
# before any add_subdirectory(...) reads it. The targets/openxr/CMakeLists.txt
# `set(... CACHE INTERNAL "" FORCE)` overwrites with the same value later.
set(RUNTIME_TARGET openxr_${XRT_OXR_RUNTIME_SUFFIX} CACHE INTERNAL "Runtime target name")

# DisplayXR Windows installer options
if(WIN32)
	option(XRT_BUILD_INSTALLER "Build NSIS installer (Windows only)" OFF)
endif()

# Most users won't touch these.
mark_as_advanced(XRT_MODULE_COMPOSITOR_MAIN XRT_MODULE_COMPOSITOR_NULL XRT_FEATURE_OPENXR)

# Misc extension support.
option(XRT_FEATURE_OPENXR_ACTIVE_ACTION_SET_PRIORITY "Enable XR_EXT_active_action_set_priority" ON)
option(XRT_FEATURE_OPENXR_BODY_TRACKING_FB "Enable XR_FB_body_tracking" OFF)
option(XRT_FEATURE_OPENXR_DISPLAY_REFRESH_RATE "Enable XR_FB_display_refresh_rate" ON)
option(XRT_FEATURE_OPENXR_FACE_TRACKING2_FB "Enable XR_FB_face_tracking2" OFF)
option(XRT_FEATURE_OPENXR_FACIAL_TRACKING_HTC "Enable XR_HTC_facial_tracking" OFF)
option(XRT_FEATURE_OPENXR_FORCE_FEEDBACK_CURL "Enable XR_MNDX_force_feedback_curl" OFF)
option(XRT_FEATURE_OPENXR_HAND_TRACKING_EXT "Enable XR_EXT_hand_tracking" ON)
option_with_deps(XRT_FEATURE_OPENXR_HAND_TRACKING_DATA_SOURCE_EXT DEPENDS XRT_FEATURE_OPENXR_HAND_TRACKING_EXT)
option(XRT_FEATURE_OPENXR_HAPTIC_PCM "Enable XR_FB_haptic_pcm" OFF)
option(XRT_FEATURE_OPENXR_HEADLESS "Enable XR_MND_headless" ON)
option(XRT_FEATURE_OPENXR_OVERLAY "Enable XR_EXTX_overlay" ON)
option(XRT_FEATURE_OPENXR_PERFORMANCE_SETTINGS "Enable XR_EXT_performance_settings" OFF)
option(XRT_FEATURE_OPENXR_PLANE_DETECTION "Enable XR_EXT_plane_detection" OFF)
option(XRT_FEATURE_OPENXR_USER_PRESENCE "Enable XR_EXT_user_presence" OFF)
option(XRT_FEATURE_OPENXR_VISIBILITY_MASK "Enable XR_KHR_visibility_mask" ON)
option(XRT_FEATURE_OPENXR_VULKAN_SWAPCHAIN_FORMAT_LIST "Enable XR_KHR_vulkan_swapchain_format_list" ON)
option(XRT_FEATURE_OPENXR_XDEV_SPACE "Enable XR_MNDX_xdev_space" ON)
option_with_deps(XRT_FEATURE_OPENXR_BODY_TRACKING_FULL_BODY_META "Enable XR_META_body_tracking_full_body" DEPENDS XRT_FEATURE_OPENXR_BODY_TRACKING_FB)
option_with_deps(XRT_FEATURE_OPENXR_BODY_TRACKING_CALIBRATION_META "Enable XR_META_body_tracking_calibration" DEPENDS XRT_FEATURE_OPENXR_BODY_TRACKING_FULL_BODY_META)

# Interaction extension support.
#
# Default OFF for every extension / interaction profile no in-tree or planned
# provider can serve (#703): the `eyes` role is never assigned, nothing creates
# an XRT_DEVICE_EYE_GAZE_INTERACTION / HAND_INTERACTION device, and the vendor
# controller profiles below describe headset controllers a 3D display never
# sees. The qwerty floor + Ultraleap emulate simple / touch / index / vive /
# WMR, which are core (not extension) profiles and stay. XR_EXT_hand_tracking
# stays ON (Ultraleap serves it, gated at runtime by xrGetSystemProperties).
# A vendor can flip any of these back on at configure time.
#
# XR_EXT_hand_interaction is ON: the Ultraleap hands provider serves its
# analog pinch / grasp inputs (LeapC's own strengths) through an alternate
# `ext/hand_interaction_ext` binding profile. Advertised unconditionally; with
# no such provider the profile's paths simply never bind.
option(XRT_FEATURE_OPENXR_INTERACTION_EXT_EYE_GAZE "Enable XR_EXT_eye_gaze_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_EXT_HAND "Enable XR_EXT_hand_interaction" ON)
option(XRT_FEATURE_OPENXR_INTERACTION_EXT_PALM_POSE "Enable XR_EXT_palm_pose" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_ML2 "Enable XR_ML_ml2_controller_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_MNDX "Enable XR_MNDX_ball_on_a_stick_controller, XR_MNDX_hydra and XR_MNDX_system_buttons" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_MSFT_HAND "Enable XR_MSFT_hand_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_OPPO "Enable XR_OPPO_controller_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_WINMR "Enable XR_EXT_hp_mixed_reality_controller and XR_EXT_samsung_odyssey_controller" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_BYTEDANCE "Enable XR_BD_controller_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_VIVE_COSMOS "Enable XR_HTC_vive_cosmos_controller_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_VIVE_FOCUS3 "Enable XR_HTC_vive_focus3_controller_interaction" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_FB_PROXIMITY "Enable XR_FB_touch_controller_proximity" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_TOUCH_PRO "Enable XR_FB_touch_controller_pro" OFF)
option(XRT_FEATURE_OPENXR_INTERACTION_TOUCH_PLUS "Enable XR_META_touch_controller_plus" OFF)
# ON: a 6-DoF stylus is a device an input provider on a 3D display can serve
# (ADR-034 Amendment 8). Advertising the extension costs nothing when no
# provider device carries the profile; apps simply never see it bound.
option(XRT_FEATURE_OPENXR_INTERACTION_LOGITECH_MX_INK "Enable XR_LOGITECH_mx_ink_stylus_interaction" ON)

# Defaults for OpenXR layer support
# Off: DisplayXR is a flat lightfield display, not a reprojecting HMD, so a
# submitted depth layer is only ever validated, never used (no timewarp). It is
# also untestable by the CTS, which hardcodes 2 depth swapchains for stereo while
# DisplayXR enumerates its multi-view display as PRIMARY_STEREO with >2 views.
option(XRT_FEATURE_OPENXR_LAYER_DEPTH "Enable XR_KHR_composition_layer_depth" OFF)
option(XRT_FEATURE_OPENXR_LAYER_COLOR_SCALE_BIAS "Enable XR_KHR_composition_layer_color_scale_bias" OFF)
option(XRT_FEATURE_OPENXR_LAYER_CUBE "Enable XR_KHR_composition_layer_cube" OFF)
option(XRT_FEATURE_OPENXR_LAYER_CYLINDER "Enable XR_KHR_composition_layer_cylinder" ON)
option(XRT_FEATURE_OPENXR_LAYER_EQUIRECT2 "Enable XR_KHR_composition_layer_equirect2" ON)
option(XRT_FEATURE_OPENXR_LAYER_EQUIRECT1 "Enable XR_KHR_composition_layer_equirect" OFF)
option(XRT_FEATURE_OPENXR_LAYER_FB_ALPHA_BLEND "Enable XR_FB_composition_layer_alpha_blend" OFF)
option(XRT_FEATURE_OPENXR_LAYER_FB_IMAGE_LAYOUT "Enable XR_FB_composition_layer_image_layout" OFF)
option(XRT_FEATURE_OPENXR_LAYER_FB_SETTINGS "Enable XR_FB_composition_layer_settings" OFF)
option(XRT_FEATURE_OPENXR_LAYER_FB_DEPTH_TEST "Enable XR_FB_composition_layer_depth_test" OFF)
option(XRT_FEATURE_OPENXR_LAYER_FB_PASSTHROUGH "Enable XR_FB_passthrough" OFF)

# Defaults for OpenXR spaces
option(XRT_FEATURE_OPENXR_SPACE_LOCAL_FLOOR "Enable XR_EXT_local_floor" ON)
option(XRT_FEATURE_OPENXR_SPACE_UNBOUNDED "Enable XR_MSFT_unbounded_reference_space" ON)

# cmake-format: on

# You can set this from a superproject to add a driver
# All drivers must be listed in here to be included in the generated header!
list(
	APPEND
	AVAILABLE_DRIVERS
	"QWERTY"
	)

# Package name needs to be known by the native code itself.
# Can be overridden from outside/command line
# Flavor merge (#1031): ONE runtime APK, one applicationId. The historical
# `.in_process` / `.out_of_process` suffixes existed only because the two
# Gradle flavors could not be installed side by side (both claim the Khronos
# `org.khronos.openxr.runtime_broker` authority); with hybrid mode there is a
# single artifact and the suffix is meaningless. The `.out_of_process` id is
# retained as the merged id: it is what every installed demo, the slot broker
# and the satellite `:dxrN` process names already resolve, so keeping it means
# zero reinstall churn on device.
if(ANDROID AND NOT XRT_ANDROID_PACKAGE)
	set(XRT_ANDROID_PACKAGE "org.freedesktop.monado.openxr_runtime.out_of_process")
endif()

###
# Flags
###

if(XRT_HAVE_TRACY AND XRT_HAVE_PERCETTO)
	message(FATAL_ERROR "Max one tracing backend, XRT_HAVE_TRACY and XRT_HAVE_PERCETTO enabled")
endif()

if(XRT_HAVE_OPENGLES AND NOT XRT_HAVE_EGL)
	message(FATAL_ERROR "XRT_HAVE_OPENGLES requires XRT_HAVE_EGL but XRT_HAVE_EGL is disabled")
endif()

if(XRT_HAVE_SDL2)
	if(NOT TARGET SDL2::SDL2 AND DEFINED SDL2_LIBRARIES)
		add_library(SDL2::SDL2 INTERFACE IMPORTED)
		target_include_directories(SDL2::SDL2 SYSTEM INTERFACE "${SDL2_INCLUDE_DIRS}")
		target_link_libraries(SDL2::SDL2 INTERFACE "${SDL2_LIBRARIES}")
	endif()
endif()

# Vulkan flags for the shared Vulkan code.
#
# These MUST be set here (globally, flowing into xrt_config_vulkan.h) and never
# as per-target compile definitions: struct vk_bundle (vk_helpers.h) has
# members conditionally compiled under VK_USE_PLATFORM_*, so a target-local
# define gives that target a DIFFERENT struct layout than aux_vk, which fills
# the bundle — every member after the conditional one shifts by a pointer, and
# the first dispatch call through the skewed bundle lands in the wrong
# entry point (#757: vkCreateCommandPool slot invoking vkAllocateCommandBuffers
# with reinterpreted args → SIGSEGV in the ICD on every session-create).
if(XRT_HAVE_XCB)
	set(VK_USE_PLATFORM_XCB_KHR TRUE)
endif()
# Activates the aux-layer VkDisplayKHR helpers + acquire-xlib function pointers
# (dormant otherwise) and the direct-scanout window backend. Drives the
# #cmakedefine of both macros in xrt_config_vulkan.h.
if(XRT_HAVE_XLIB_XRANDR)
	set(VK_USE_PLATFORM_DISPLAY_KHR TRUE)
	set(VK_USE_PLATFORM_XLIB_XRANDR_EXT TRUE)
endif()
if(XRT_HAVE_WAYLAND)
	set(VK_USE_PLATFORM_WAYLAND_KHR TRUE)
endif()
if(ANDROID)
	set(VK_USE_PLATFORM_ANDROID_KHR TRUE)
endif()
if(WIN32)
	set(VK_USE_PLATFORM_WIN32_KHR TRUE)
endif()
if(APPLE)
	set(VK_USE_PLATFORM_METAL_EXT TRUE)
endif()

include(CompilerFlags.cmake)

# Default to PIC code
if(${CMAKE_VERSION} VERSION_GREATER_EQUAL "3.14.0")
	include(CheckPIESupported)
	check_pie_supported()
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Describe IPO setting
if(CMAKE_INTERPROCEDURAL_OPTIMIZATION)
	message(STATUS "Inter-procedural optimization enabled")
endif()

# Make sure we have pretty colours
option(DISABLE_COLORED_OUTPUT "Always produce ANSI-colored output (GNU/Clang only)." OFF)

if(NOT DISABLE_COLORED_OUTPUT)
	if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
		add_compile_options(-fdiagnostics-color=always)
	elseif(
		"${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang" OR "${CMAKE_CXX_COMPILER_ID}" STREQUAL
							       "AppleClang"
		)
		add_compile_options(-fcolor-diagnostics)
	endif()
endif()

###
# Descend into the source
###

# Visual Studio (multi-config) co-location: scatter-free build tree.
# The VS generator puts each target in its own <target>/<Config>/ dir, so
# displayxr-service.exe ends up WITHOUT DisplayXRClient.dll next to it and
# preload_runtime_core_dll() (target_plugin_loader.c) can't pin the runtime
# core → plug-in import of it fails → no display processor → the service
# exits with XRT_ERROR_DEVICE_CREATION_FAILED when run from the build tree
# (F5 in the solution). Co-locate every exe + DLL per-config so the build
# tree mirrors the installed _package/bin layout and runs as-is. Ninja +
# install are unaffected (this only triggers for the VS generator).
if(CMAKE_GENERATOR MATCHES "Visual Studio")
	foreach(_cfg Debug Release RelWithDebInfo MinSizeRel)
		string(TOUPPER "${_cfg}" _CFG)
		set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${_CFG} "${CMAKE_BINARY_DIR}/bin/${_cfg}")
		set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${_CFG} "${CMAKE_BINARY_DIR}/bin/${_cfg}")
	endforeach()
endif()

add_subdirectory(src)

if(BUILD_TESTING)
	include(CTest)
	add_subdirectory(tests)
	if(APPLE)
		# Developer tool, never installed (tools/tracking_rig/README.md).
		add_subdirectory(tools/tracking_rig/mirror_capture)
	endif()
endif()

# DisplayXR Windows installer
if(WIN32 AND XRT_BUILD_INSTALLER)
	add_subdirectory(installer)
endif()

# IDE convenience: optionally fold one test app into this build so it shows up
# as a launchable startup target (mainly for the Visual Studio solution from
# `build_windows.bat vs2022`). Empty by default — the Ninja runtime build and
# build_windows.bat build the test apps as separate projects. With this set,
# F5 launches the app, which loads this dev runtime + the vendor plug-in + SR
# SDK, so you can step across all three. The chosen app's CMakeLists must use
# CMAKE_CURRENT_SOURCE_DIR (not CMAKE_SOURCE_DIR) so it relocates when folded.
#
# WIP — folding the full test-app project drags in its standalone-only
# assumptions. Known gaps to close before turning this on by default:
#   1. test_apps/common FetchContents displayxr-common; in the folded scope the
#      `displayxr::common` target doesn't resolve (the runtime build also pins
#      displayxr-common) → "target was not found". Reconcile the two fetches /
#      reuse the runtime's displayxr::common.
#   2. The test app's OpenXR import is single-config; under the multi-config VS
#      generator it errors "IMPORTED_IMPLIB not set … MinSizeRel". Backfill
#      IMPORTED_IMPLIB_<CONFIG>/IMPORTED_LOCATION_<CONFIG> for every configuration
#      the build generates — the prebuilt OpenXR config package declares only
#      RelWithDebInfo, and one prebuilt loader DLL serves all configs.
#   3. openxr_loader.dll isn't copied next to the folded exe (only
#      build_windows.bat does that today) → add a POST_BUILD copy, and rely on
#      VS_DEBUGGER_ENVIRONMENT below for XR_RUNTIME_JSON (so F5, not a bare run).
set(XRT_VS_LAUNCH_APP "" CACHE STRING
	"test_apps/<name> to fold in as an IDE launch target (e.g. handle/cube_handle_d3d11_win); empty = none")
if(XRT_VS_LAUNCH_APP)
	if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_apps/${XRT_VS_LAUNCH_APP}/CMakeLists.txt")
		message(STATUS "Folding test app as IDE launch target: ${XRT_VS_LAUNCH_APP}")
		# The test apps install a workspace manifest via displayxr_install_manifest,
		# defined by displayxr-common (FetchContent'd by test_apps/common) in the
		# standalone build. In the folded build that helper isn't defined; the
		# manifest sidecar is only for shell/workspace discovery and isn't needed
		# for an IDE launch target, so provide a no-op fallback if it's missing.
		if(NOT COMMAND displayxr_install_manifest)
			function(displayxr_install_manifest)
			endfunction()
		endif()
		add_subdirectory(
			test_apps/${XRT_VS_LAUNCH_APP}
			test_apps_launch/${XRT_VS_LAUNCH_APP}
			)
		if(TARGET ${XRT_VS_LAUNCH_APP})
			# F5 uses the freshly-installed dev runtime manifest. Build the
			# INSTALL target first so this path exists. The manifest next to
			# the DLL, not the top-level one -- see
			# src/xrt/targets/openxr/CMakeLists.txt (#852).
			set(_dev_runtime_manifest
			    "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/DisplayXR_win64.json"
				)
			set_target_properties(
				${XRT_VS_LAUNCH_APP}
				PROPERTIES VS_DEBUGGER_ENVIRONMENT
					   "XR_RUNTIME_JSON=${_dev_runtime_manifest}"
				)
			# Make it the solution's default startup project.
			set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT ${XRT_VS_LAUNCH_APP})
		endif()
	else()
		message(
			WARNING
			"XRT_VS_LAUNCH_APP=${XRT_VS_LAUNCH_APP} not found under test_apps/ — skipping"
			)
	endif()
endif()

###
# Keep these lists sorted
###
# cmake-format: off
message(STATUS "#####----- Config -----#####")
message(STATUS "#    GIT_DESC:        ${GIT_DESC}")
message(STATUS "#")
message(STATUS "#    Metal:           ${XRT_HAVE_METAL}")
message(STATUS "#    D3D11:           ${XRT_HAVE_D3D11}")
message(STATUS "#    D3D12:           ${XRT_HAVE_D3D12}")
message(STATUS "#    EGL:             ${XRT_HAVE_EGL}")
message(STATUS "#    OPENGL:          ${XRT_HAVE_OPENGL}")
message(STATUS "#    OPENGLES:        ${XRT_HAVE_OPENGLES}")
message(STATUS "#    SDL2:            ${XRT_HAVE_SDL2}")
message(STATUS "#    SYSTEM_CJSON:    ${XRT_HAVE_SYSTEM_CJSON}")
message(STATUS "#    SYSTEMD:         ${XRT_HAVE_SYSTEMD}")
message(STATUS "#    TRACY:           ${XRT_HAVE_TRACY}")
message(STATUS "#    VULKAN:          ${XRT_HAVE_VULKAN}")
message(STATUS "#    XCB:             ${XRT_HAVE_XCB}")
message(STATUS "#    XLIB_XRANDR:     ${XRT_HAVE_XLIB_XRANDR}  (direct-scanout present)")
message(STATUS "#    WAYLAND:         ${XRT_HAVE_WAYLAND}  (app-surface present path)")
message(STATUS "#    DBUS:            ${XRT_HAVE_DBUS}  (Wayland window geometry, #817)")
message(STATUS "#")
# Both are optional dependencies, so a build host missing libwayland-dev or
# libdbus-1-dev drops them without an error. On desktop Linux that yields a
# runtime that cannot present to a native-Wayland app, or weaves it
# display-scoped. Say so where every CI log will show it; the release packaging
# scripts (package_deb_linux.sh, package_linux.sh) refuse such an artefact.
if(XRT_HAVE_LINUX AND NOT ANDROID AND XRT_HAVE_VULKAN)
	if(NOT XRT_HAVE_WAYLAND)
		message(WARNING "XRT_HAVE_WAYLAND is OFF (wayland-client not found?): this runtime has no "
		                "native-Wayland present path. Install libwayland-dev for a release build.")
	endif()
	if(NOT XRT_HAVE_DBUS)
		message(WARNING "XRT_HAVE_DBUS is OFF (dbus-1 not found?): native-Wayland windows weave "
		                "display-scoped. Install libdbus-1-dev for a release build.")
	endif()
endif()
message(STATUS "#    MODULE_COMPOSITOR:           ${XRT_MODULE_COMPOSITOR}")
message(STATUS "#    MODULE_COMPOSITOR_MAIN:      ${XRT_MODULE_COMPOSITOR_MAIN}")
message(STATUS "#    MODULE_COMPOSITOR_NULL:      ${XRT_MODULE_COMPOSITOR_NULL}")
message(STATUS "#    MODULE_IPC:                  ${XRT_MODULE_IPC}")
message(STATUS "#    MODULE_CLI:                  ${XRT_MODULE_CLI}")
message(STATUS "#    MODULE_OPENXR_STATE_TRACKER: ${XRT_MODULE_OPENXR_STATE_TRACKER}")
message(STATUS "#")
message(STATUS "#    FEATURE_AHARDWARE_BUFFER:                      ${XRT_FEATURE_AHARDWARE_BUFFER}")
message(STATUS "#    FEATURE_CLIENT_DEBUG_GUI:                      ${XRT_FEATURE_CLIENT_DEBUG_GUI}")
message(STATUS "#    FEATURE_COLOR_LOG:                             ${XRT_FEATURE_COLOR_LOG}")
message(STATUS "#    FEATURE_DEBUG_GUI:                             ${XRT_FEATURE_DEBUG_GUI}")
message(STATUS "#    FEATURE_OPENXR:                                ${XRT_FEATURE_OPENXR}")
message(STATUS "#    FEATURE_OPENXR_ACTIVE_ACTION_SET_PRIORITY:     ${XRT_FEATURE_OPENXR_ACTIVE_ACTION_SET_PRIORITY}")
message(STATUS "#    FEATURE_OPENXR_BODY_TRACKING_FB:               ${XRT_FEATURE_OPENXR_BODY_TRACKING_FB}")
message(STATUS "#    FEATURE_OPENXR_BODY_TRACKING_CALIBRATION_META: ${XRT_FEATURE_OPENXR_BODY_TRACKING_CALIBRATION_META}")
message(STATUS "#    FEATURE_OPENXR_BODY_TRACKING_FULL_BODY_META:   ${XRT_FEATURE_OPENXR_BODY_TRACKING_FULL_BODY_META}")
message(STATUS "#    FEATURE_OPENXR_FACE_TRACKING2_FB:              ${XRT_FEATURE_OPENXR_FACE_TRACKING2_FB}")
message(STATUS "#    FEATURE_OPENXR_DEBUG_UTILS:                    ${XRT_FEATURE_OPENXR_DEBUG_UTILS}")
message(STATUS "#    FEATURE_OPENXR_DISPLAY_REFRESH_RATE:           ${XRT_FEATURE_OPENXR_DISPLAY_REFRESH_RATE}")
message(STATUS "#    FEATURE_OPENXR_FACIAL_TRACKING_HTC:            ${XRT_FEATURE_OPENXR_FACIAL_TRACKING_HTC}")
message(STATUS "#    FEATURE_OPENXR_FORCE_FEEDBACK_CURL:            ${XRT_FEATURE_OPENXR_FORCE_FEEDBACK_CURL}")
message(STATUS "#    FEATURE_OPENXR_HAND_TRACKING_EXT:              ${XRT_FEATURE_OPENXR_HAND_TRACKING_EXT}")
message(STATUS "#    FEATURE_OPENXR_HAND_TRACKING_DATA_SOURCE_EXT:  ${XRT_FEATURE_OPENXR_HAND_TRACKING_DATA_SOURCE_EXT}")
message(STATUS "#    FEATURE_OPENXR_HAPTIC_PCM:                     ${XRT_FEATURE_OPENXR_HAPTIC_PCM}")
message(STATUS "#    FEATURE_OPENXR_HEADLESS:                       ${XRT_FEATURE_OPENXR_HEADLESS}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_EXT_EYE_GAZE:       ${XRT_FEATURE_OPENXR_INTERACTION_EXT_EYE_GAZE}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_EXT_HAND:           ${XRT_FEATURE_OPENXR_INTERACTION_EXT_HAND}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_EXT_PALM_POSE:      ${XRT_FEATURE_OPENXR_INTERACTION_EXT_PALM_POSE}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_LOGITECH_MX_INK:    ${XRT_FEATURE_OPENXR_INTERACTION_LOGITECH_MX_INK}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_ML2:                ${XRT_FEATURE_OPENXR_INTERACTION_ML2}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_MNDX:               ${XRT_FEATURE_OPENXR_INTERACTION_MNDX}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_MSFT_HAND:          ${XRT_FEATURE_OPENXR_INTERACTION_MSFT_HAND}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_OPPO:               ${XRT_FEATURE_OPENXR_INTERACTION_OPPO}")
message(STATUS "#    FEATURE_OPENXR_INTERACTION_WINMR:              ${XRT_FEATURE_OPENXR_INTERACTION_WINMR}")
message(STATUS "#    FEATURE_OPENXR_LAYER_COLOR_SCALE_BIAS:         ${XRT_FEATURE_OPENXR_LAYER_COLOR_SCALE_BIAS}")
message(STATUS "#    FEATURE_OPENXR_LAYER_CUBE:                     ${XRT_FEATURE_OPENXR_LAYER_CUBE}")
message(STATUS "#    FEATURE_OPENXR_LAYER_CYLINDER:                 ${XRT_FEATURE_OPENXR_LAYER_CYLINDER}")
message(STATUS "#    FEATURE_OPENXR_LAYER_DEPTH:                    ${XRT_FEATURE_OPENXR_LAYER_DEPTH}")
message(STATUS "#    FEATURE_OPENXR_LAYER_EQUIRECT1:                ${XRT_FEATURE_OPENXR_LAYER_EQUIRECT1}")
message(STATUS "#    FEATURE_OPENXR_LAYER_EQUIRECT2:                ${XRT_FEATURE_OPENXR_LAYER_EQUIRECT2}")
message(STATUS "#    FEATURE_OPENXR_LAYER_FB_ALPHA_BLEND:           ${XRT_FEATURE_OPENXR_LAYER_FB_ALPHA_BLEND}")
message(STATUS "#    FEATURE_OPENXR_LAYER_FB_DEPTH_TEST:            ${XRT_FEATURE_OPENXR_LAYER_FB_DEPTH_TEST}")
message(STATUS "#    FEATURE_OPENXR_LAYER_FB_IMAGE_LAYOUT           ${XRT_FEATURE_OPENXR_LAYER_FB_IMAGE_LAYOUT}")
message(STATUS "#    FEATURE_OPENXR_LAYER_FB_SETTINGS:              ${XRT_FEATURE_OPENXR_LAYER_FB_SETTINGS}")
message(STATUS "#    FEATURE_OPENXR_LAYER_FB_PASSTHROUGH:           ${XRT_FEATURE_OPENXR_LAYER_FB_PASSTHROUGH}")
message(STATUS "#    FEATURE_OPENXR_OVERLAY:                        ${XRT_FEATURE_OPENXR_OVERLAY}")
message(STATUS "#    FEATURE_OPENXR_PERFORMANCE_SETTINGS:           ${XRT_FEATURE_OPENXR_PERFORMANCE_SETTINGS}")
message(STATUS "#    FEATURE_OPENXR_PLANE_DETECTION:                ${XRT_FEATURE_OPENXR_PLANE_DETECTION}")
message(STATUS "#    FEATURE_OPENXR_USER_PRESENCE:                  ${XRT_FEATURE_OPENXR_USER_PRESENCE}")
message(STATUS "#    FEATURE_OPENXR_SPACE_LOCAL_FLOOR:              ${XRT_FEATURE_OPENXR_SPACE_LOCAL_FLOOR}")
message(STATUS "#    FEATURE_OPENXR_SPACE_UNBOUNDED:                ${XRT_FEATURE_OPENXR_SPACE_UNBOUNDED}")
message(STATUS "#    FEATURE_OPENXR_VISIBILITY_MASK:                ${XRT_FEATURE_OPENXR_VISIBILITY_MASK}")
message(STATUS "#    FEATURE_OPENXR_VULKAN_SWAPCHAIN_FORMAT_LIST:   ${XRT_FEATURE_OPENXR_VULKAN_SWAPCHAIN_FORMAT_LIST}")
message(STATUS "#    FEATURE_OPENXR_XDEV_SPACE:                     ${XRT_FEATURE_OPENXR_XDEV_SPACE}")
message(STATUS "#    FEATURE_RENDERDOC:                             ${XRT_FEATURE_RENDERDOC}")
message(STATUS "#    FEATURE_SERVICE:                               ${XRT_FEATURE_SERVICE}")
message(STATUS "#    FEATURE_SERVICE_SYSTEMD:                       ${XRT_FEATURE_SERVICE_SYSTEMD}")
message(STATUS "#    FEATURE_HYBRID_MODE:                           ${XRT_FEATURE_HYBRID_MODE}")
message(STATUS "#    FEATURE_COMP_MULTI_WEAVE_LINUX:                ${XRT_FEATURE_COMP_MULTI_WEAVE_LINUX}")
message(STATUS "#    FEATURE_SSE2:                                  ${XRT_FEATURE_SSE2}")
message(STATUS "#    FEATURE_TRACING:                               ${XRT_FEATURE_TRACING}")
message(STATUS "#    FEATURE_WINDOW_PEEK:                           ${XRT_FEATURE_WINDOW_PEEK}")
message(STATUS "#")
message(STATUS "#    DRIVER_QWERTY:               ${XRT_BUILD_DRIVER_QWERTY}")
message(STATUS "#####----- Config -----#####")
# cmake-format: on

if(XRT_FEATURE_SERVICE AND NOT XRT_FEATURE_OPENXR)
	message(FATAL_ERROR "XRT_FEATURE_SERVICE requires XRT_FEATURE_OPENXR to be enabled")
endif()
if(XRT_FEATURE_SERVICE AND NOT XRT_MODULE_IPC)
	message(FATAL_ERROR "XRT_FEATURE_SERVICE requires XRT_MODULE_IPC to be enabled")
endif()
if(XRT_FEATURE_OPENXR_DEBUG_UTILS)
	message(FATAL_ERROR "XRT_FEATURE_OPENXR_DEBUG_UTILS is not fully implemented")
endif()
