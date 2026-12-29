# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

######
# displayxr-depth-check: what lands on the glass and how much depth there is
# around it, for a depth map, a stereo pair or a mesh. The checker for
# docs/guides/depth-and-convergence.md; see README.md here.
#
# It links the runtime's own placement code (aux_util: u_lift_autoconv,
# u_stereo_auto, u_stereo_comfort, u_conv_viewsyn; conv_runtime: conv_policy),
# so its answers are the runtime's. scripts/build_depth_check.sh builds the
# same sources without CMake: keep the two lists equal.

add_executable(
	displayxr-depth-check
	dc.h
	dc_io.c
	dc_main.c
	dc_mesh.c
	dc_vectors.c
	)
target_link_libraries(
	displayxr-depth-check PRIVATE aux_util conv_runtime xrt-external-cjson xrt-external-stb
	)
# conv_policy.h is included by name, as the conversion core's own sources do.
target_include_directories(
	displayxr-depth-check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../conversion
	)
if(NOT WIN32)
	target_link_libraries(displayxr-depth-check PRIVATE m)
endif()

# The test depth_check_vectors is registered in tests/CMakeLists.txt (CTest is
# included after this directory).
