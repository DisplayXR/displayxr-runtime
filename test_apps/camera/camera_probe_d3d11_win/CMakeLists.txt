# Copyright 2026, DisplayXR
# SPDX-License-Identifier: BSL-1.0

cmake_minimum_required(VERSION 3.21)
project(camera_probe_d3d11_win LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(OpenXR QUIET CONFIG)
if(NOT TARGET OpenXR::openxr_loader)
    find_library(OPENXR_LOADER_LIB NAMES openxr_loader openxr_loader-1_0
        PATHS "${OpenXR_ROOT}/x64/lib" "${OpenXR_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)
    add_library(OpenXR::openxr_loader UNKNOWN IMPORTED)
    set_target_properties(OpenXR::openxr_loader PROPERTIES IMPORTED_LOCATION "${OPENXR_LOADER_LIB}")
endif()

add_executable(camera_probe_d3d11_win main.cpp)
# The repo's headers, not the SDK's: XR_DXR_stereo_camera.h lives only here.
target_include_directories(camera_probe_d3d11_win BEFORE PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../src/external/openxr_includes")
target_link_libraries(camera_probe_d3d11_win PRIVATE OpenXR::openxr_loader d3d11 dxgi)
