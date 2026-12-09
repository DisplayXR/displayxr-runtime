# Copyright 2025, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

cmake_minimum_required(VERSION 3.21)
project(sr_common LANGUAGES C CXX)

# Idempotency guard. Each app pulls the shared scaffolding in with its own
# add_subdirectory(<...>/common ...), so when many apps are aggregated under one
# configure (the platform-aware aggregator in ../CMakeLists.txt) this file is
# entered once per app. The FetchContent population dedups on its own, but a
# second add_library(sr_common) would collide. Skip everything if the shims are
# already defined — the first entry wins and every later app reuses them. In the
# standalone per-app build the target never pre-exists, so this is a no-op there.
if(NOT TARGET sr_common)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Use static CRT to avoid requiring VC++ redistributable. Set BEFORE the
# FetchContent below so the fetched displayxr-common targets inherit it.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# The shared scaffolding (logging / input / window / xr_session_common / HUD /
# D3D11 reference renderer / window-space-layer UI / atlas-capture helper /
# stb) AND the off-axis Kooima math now live in displayxr-common, pinned by
# tag instead of vendored here (epic #396 W3 math, W4 scaffolding). The OpenXR
# target each app establishes before add_subdirectory(common) is reused —
# displayxr-common does not re-fetch OpenXR. The DisplayXR extension headers
# come from this repo's source-of-truth copy via
# DISPLAYXR_EXTENSIONS_INCLUDE_DIR.
include(FetchContent)
set(DISPLAYXR_COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
get_filename_component(_dxr_ext_includes
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/external/openxr_includes" ABSOLUTE)
set(DISPLAYXR_EXTENSIONS_INCLUDE_DIR "${_dxr_ext_includes}" CACHE PATH
    "DisplayXR OpenXR extension headers for displayxr::common")
FetchContent_Declare(
    displayxr_common
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-common.git
    # v2.19.0 = displayxr-common#56 ("display-referred clears for Vulkan, D3D12
    # and GL"): the D3D12 apps below clear through its common/d3d12_clear.h.
    # v2.21.0 moves this pin level with the Linux apps' own: it adds
    # displayxr::linux_window (displayxr-common#58) and its drag-lattice
    # follow-ups (#59, runtime#1697), both desktop-Linux only.
    # v2.22.0: an opaque window's Wayland surface is declared opaque, so the
    # compositor can scan a fullscreen weave out directly (displayxr-common#60,
    # #1698). Linux-only.
    # v2.23.0: the native-Wayland drag stays phase-snapped at ANY output scale
    # (150 %, 166.67 %, ...), not only 100/200 % (displayxr-common#61,
    # runtime#1709).
    # v2.24.0: the Wayland drag move is sent at once and the first lattice
    # table is built on the worker, from the new grid snap provider
    # (set_snap_grid_provider + DxrWeaveSnap::grid_callback, XR_DXR_weave
    # spec >= 11; displayxr-common#62/#63, runtime#1723).
    # v2.27.0: window-space / HUD swapchains prefer the _SRGB sibling of
    # R8G8B8A8 (dxr::ChooseWindowSpaceSwapchainFormat; ADR-044 §7,
    # displayxr-common#72) — a UNORM HUD of encoded bytes was encoded twice.
    # v2.29.0: dxr::CursorDepth (common/cursor_depth.h) — the app-side helper for the runtime-drawn
    # depth cursor (ADR-046 Amendment 2); v2.28.0 brought the shared Vulkan frame ring.
    # v2.30.0: dxr::ModeSwitch::step() (common/mode_switch.h), the one-call smooth
    # 2D<->3D sequencer every platform's apps use (displayxr-common#73).
    # v2.30.1: the Wayland geometry payload is read by structure, in any key order
    # (displayxr-common#76) — a KWin publisher's sorted keys crashed the old parser (#1928).
    # v2.31.2: u_wayland_geom.h gains u_wl_window_device_rect, the publisher's
    # buffer_device (displayxr-common#81, #1991); the aux guard needs the same bytes.
    # v2.32.0: DxrLinuxWindowDesc::start_hidden — the window is never mapped or made
    # fullscreen in a workspace session (displayxr-common#80, #2022); includes #78/#81.
    # v2.32.1: macOS — no depth cursor while the app is inactive; AppKit ignores
    #   +[NSCursor hide] there, which gave a double cursor (displayxr-common#83).
    # v2.36.0: DxrLinuxWindow drains XR_DXR_workspace_client_input, so the app gets
    #   mouse + keyboard under the Linux workspace (displayxr-common#93, runtime#2779).
    # v2.37.1: PollEvents handles XrEventDataRenderingModeTableChangedDXR and re-reads the
    #   table into the renderingMode* arrays (displayxr-common#94), so a live 3D-mode change
    #   (Dashboard picker, ADR-066 C1) reaches the apps' mono/stereo + tile decisions; without it
    #   an app that began on a 1-view entry kept rendering one eye into every tile (runtime#2852).
    #   Also the signed mouse-coordinate drag fix (displayxr-common#96).
    # v2.42.0: dxr::RigAdjustConvergence; camera-mode Alt+wheel now holds the camera-rig gain
    #   f = m2v*invd*N instead of fading depth at far convergence (displayxr-common#105,
    #   displayxr-unity#496). Also brings v2.38-v2.41: the shared content browser, gamepad actions
    #   on /user/gamepad, the 2D/3D keys moving to Ctrl+Shift+3/2/1, and the parallax ramp in
    #   ModeSwitch.
    GIT_TAG v2.42.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(displayxr_common)

# Thin compatibility shims: every app links sr_common (D3D11 stack) or
# sr_common_base (API-agnostic) — both now map onto displayxr::common, which
# carries the d3d11/d2d1/dwrite link closure and the /INCLUDE dGPU-hint
# INTERFACE option itself. Only leia_math.h (app-local reference math) and
# textures/ remain vendored in this directory.
add_library(sr_common_base INTERFACE)
target_link_libraries(sr_common_base INTERFACE displayxr::common)
target_include_directories(sr_common_base INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/external/openxr_includes
)

add_library(sr_common INTERFACE)
target_link_libraries(sr_common INTERFACE sr_common_base)

endif() # NOT TARGET sr_common
