# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
#
# Developer tool, macOS only: captures a mirror pattern calibration set with the
# built-in camera. Built with the tests so that CI compiles it. The two tests below
# run it on rendered pictures; macOS CI does not run ctest, so run them locally.
# No install() rule on purpose: it is not shipped.

add_executable(mirror_capture main.m ../mirror_render.c)
target_include_directories(mirror_capture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
set_source_files_properties(main.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
target_link_libraries(
	mirror_capture
	PRIVATE
		aux_math
		aux_util
		"-framework AppKit"
		"-framework AVFoundation"
		"-framework ColorSync"
		"-framework CoreGraphics"
		"-framework CoreMedia"
		"-framework CoreVideo"
		"-framework QuartzCore"
		"-Wl,-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
	)

# Neither opens a camera, a window or another program.
add_test(NAME mirror_capture_self_test COMMAND mirror_capture --self-test)
add_test(NAME mirror_capture_dry_run COMMAND mirror_capture --dry-run --no-window --out
                                             ${CMAKE_CURRENT_BINARY_DIR}/dry-run)
set_tests_properties(mirror_capture_dry_run PROPERTIES PASS_REGULAR_EXPRESSION "RESULT: good")
