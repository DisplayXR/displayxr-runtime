# Copyright 2019-2024, Collabora, Ltd.
# Copyright 2024-2025, NVIDIA CORPORATION.
# SPDX-License-Identifier: BSL-1.0

####
# Main util library
#
# Avoid linking with libraries that brings in DSOs as this
# library is used everywhere. Including libraries loaded in
# by applications like the OpenXR runtime library.
#

configure_file(
	"${CMAKE_CURRENT_SOURCE_DIR}/u_git_tag.c.in" "${CMAKE_CURRENT_BINARY_DIR}/u_git_tag.c"
	@ONLY
	)

add_library(
	aux_util STATIC
	u_camera_profile.c
	u_camera_profile.h
	u_exe_basename.c
	u_exe_basename.h
	u_autoexpgain.c
	u_autoexpgain.h
	u_bg_neutrality.c
	u_bg_neutrality.h
	u_bitwise.c
	u_conv_viewsyn.c
	u_conv_viewsyn.h
	u_cursor_depth.c
	u_cursor_depth.h
	u_stereo_comfort.c
	u_stereo_comfort.h
	u_lift_autoconv.c
	u_lift_autoconv.h
	u_stereo_auto.c
	u_stereo_auto.h
	u_lift_cursor.c
	u_lift_cursor.h
	u_lift_depth.c
	u_lift_depth.h
	u_lift_mailbox.c
	u_lift_mailbox.h
	u_lift_reproject.c
	u_lift_reproject.h
	u_lift_rig.c
	u_lift_rig.h
	u_lift_viewpoint.c
	u_lift_viewpoint.h
	u_snap_grid.c
	u_snap_grid.h
	u_bitwise.h
	u_builders.c
	u_builders.h
	u_capture_dims.c
	u_capture_dims.h
	u_app_share_fake.c
	u_app_share_fake.h
	u_share_link.c
	u_share_link.h
	u_camera_consent.c
	u_camera_consent.h
	u_camera_consent_android.c
	u_camera_consent_android.h
	u_camera_consent_store.c
	u_camera_calib.c
	u_camera_calib.h
	u_client_class.c
	u_credential.c
	u_credential.h
	u_client_class.h
	u_sha256.c
	u_sha256.h
	u_stereo_camera.c
	u_stereo_camera.h
	u_stereo_rectify.c
	u_stereo_rectify.h
	u_stereo_vrefine.c
	u_stereo_vrefine.h
	u_stereo_uvc.c
	u_stereo_uvc.h
	u_color_encoding.h
	u_debug.c
	u_debug.h
	u_deque.cpp
	u_deque.h
	u_device.c
	u_device.h
	u_distortion.c
	u_distortion.h
	u_distortion_mesh.c
	u_distortion_mesh.h
	u_documentation.h
	u_eye_history.c
	u_eye_history.h
	u_file.c
	u_file.cpp
	u_file.h
	u_format.c
	u_format.h
	u_frame.c
	u_frame.h
	u_generic_callbacks.hpp
	u_git_tag.h
	u_hand_tracking.c
	u_hand_tracking.h
	u_grip_surface.c
	u_grip_surface.h
	u_hand_simulation.c
	u_hand_simulation.h
	u_hud.c
	u_hud.h
	u_hud_font_ttf.h
	u_handles.c
	u_handles.h
	u_hashmap.cpp
	u_hashmap.h
	u_hashset.cpp
	u_hashset.h
	u_id_ringbuffer.cpp
	u_id_ringbuffer.h
	u_imu_sink_split.c
	u_imu_sink_force_monotonic.c
	u_json.c
	u_json.h
	u_json.hpp
	u_limited_unique_id.cpp
	u_limited_unique_id.h
	u_live_stats.cpp
	u_live_stats.h
	u_openxr_layers.c
	u_openxr_layers.h
	u_logging.c
	u_logging.h
	u_file_logging.c
	u_file_logging.h
	u_client_failure_log.c
	u_client_failure_log.h
	u_crash_guard.c
	u_crash_guard.h
	u_metrics.c
	u_metrics.h
	u_misc.c
	u_misc.h
	u_mirror_observations.c
	u_mirror_observations.h
	u_screen_home.c
	u_screen_home.h
	u_mcp_capability.c
	u_mcp_capability.h
	u_app_partition.c
	u_app_partition.h
	u_native_images_debug.h
	u_overlay_lease.c
	u_overlay_lease.h
	u_pacing.h
	u_pointer_sink.c
	u_pointer_sink.h
	u_pacing_app.c
	u_pacing_compositor.c
	u_pacing_compositor_fake.c
	u_pretty_print.c
	u_pretty_print.h
	u_openxr_runtime.c
	u_openxr_runtime.h
	u_prober.c
	u_prober.h
	u_rear_budget.c
	u_rear_budget.h
	u_rendering_modes.c
	u_rendering_modes.h
	u_resampler.c
	u_resampler.h
	u_sandbox.c
	u_sandbox.h
	u_screen_modes.c
	u_screen_modes.h
	u_sd_notify.c
	u_sd_notify.h
	u_session.c
	u_session.h
	u_setting.c
	u_setting.h
	u_shm_ring.c
	u_shm_ring.h
	u_viewer_pose_page.c
	u_viewer_pose_page.h
	u_space_overseer.c
	u_space_overseer.h
	u_status_snapshot.c
	u_status_snapshot.h
	u_string_list.cpp
	u_string_list.h
	u_string_list.hpp
	u_system.c
	u_system.h
	u_system_helpers.c
	u_system_helpers.h
	u_template_historybuf.hpp
	u_time.cpp
	u_time.h
	u_trace_marker.c
	u_trace_marker.h
	u_tracked_imu_3dof.c
	u_tracked_imu_3dof.h
	u_var.cpp
	u_var.h
	u_vector.cpp
	u_vector.h
	u_config_json.c
	u_config_json.h
	u_verify.h
	u_visibility_mask.c
	u_visibility_mask.h
	u_weave_screen_mask.c
	u_weave_screen_mask.h
	u_weave_window_gate.h
	u_wl_window_list.c
	u_wl_window_list.h
	u_window_visibility.c
	u_window_visibility.h
	u_window_visibility_report.c
	u_window_visibility_report.h
	u_weave_desktop.c
	u_weave_desktop.h
	u_win32_com_guard.cpp
	u_win32_com_guard.hpp
	u_worker.c
	u_worker.cpp
	u_worker.h
	u_worker.hpp
	"${CMAKE_CURRENT_BINARY_DIR}/u_git_tag.c"
	)
target_link_libraries(
	aux_util
	PUBLIC
		xrt-external-nanopb
		xrt-external-bcdec
		aux-includes
		aux_generated_bindings_helpers
		aux_os
		aux_math
	PRIVATE
		xrt-external-stb
	)

# Only uses normal Windows libraries, doesn't add anything extra.
if(WIN32)
	target_sources(aux_util PRIVATE u_windows.c u_windows.h)
	# shell32 needed for SHGetFolderPathA in u_file_logging.c
	# advapi32 needed for ACL/security APIs (AppContainer write access) in u_file_logging.c
	# bcrypt: BCryptGenRandom seeds the stereo camera persistentId secret (u_camera_consent_store.c)
	# wintrust + crypt32: Authenticode signer check for user-writable consent-delegating
	# entries; ole32 (CoTaskMemFree) + uuid (FOLDERID_*): SHGetKnownFolderPath (u_camera_consent_store.c)
	target_link_libraries(aux_util PRIVATE shell32 advapi32 bcrypt wintrust crypt32 ole32 uuid)
	# dwmapi: cloaked state + extended frame bounds for the lens visibility policy (#2671)
	target_sources(aux_util PRIVATE u_window_visibility_win32.c)
	target_sources(aux_util PRIVATE u_weave_desktop_win32.c u_weave_desktop_win32.h)
	target_link_libraries(aux_util PRIVATE dwmapi)
endif()

# WIL is lacking official support on MINGW.
# If necessary, please refer to https://github.com/microsoft/wil/pull/467
if(WIN32 AND NOT MINGW)
	target_link_libraries(aux_util PRIVATE WIL::WIL)
endif()

# Only uses POSIX/Linux libraries, doesn't add anything extra.
if(XRT_HAVE_LINUX OR ANDROID)
	target_sources(aux_util PRIVATE u_linux.c u_linux.h)
endif()

# Make the displayxr_mcp framework available to every aux_util consumer
# (compositors use mcp_capture, oxr uses mcp_server / mcp_log_ring).
target_link_libraries(aux_util PUBLIC displayxr_mcp::mcp)

# XR_DXR_lift app rig (u_lift_rig.c, ADR-048 Addendum A) runs the shared
# displayxr-common rig core - the same functions xrLocateViews runs (aux_math
# FetchContents displayxr-common before this directory).
target_link_libraries(aux_util PRIVATE displayxr::math_core)

# CoreFoundation needed for CFRetain/CFRelease in u_handles.c (Metal handle ref counting).
if(APPLE)
	target_link_libraries(aux_util PRIVATE "-framework CoreFoundation")
	# The lens visibility policy's macOS tracker (#2671): NSWindow occlusion state.
	target_sources(
		aux_util PRIVATE u_window_visibility_posix.c u_window_visibility_posix.h
				 u_window_visibility_macos.m
		)
	target_link_libraries(aux_util PRIVATE "-framework AppKit")
	# Security: SecItemCopyMatching, the Keychain reader of u_credential.c (ADR-057).
	target_link_libraries(aux_util PRIVATE "-framework Security")
endif()
# u_credential.c loads libsecret at run time (dlopen) on desktop Linux.
if(XRT_HAVE_LINUX AND NOT ANDROID)
	target_link_libraries(aux_util PRIVATE ${CMAKE_DL_LIBS})
	# The lens visibility policy's X11 tracker (#2671); libxcb is dlopen'd.
	target_sources(
		aux_util PRIVATE u_window_visibility_posix.c u_window_visibility_posix.h
				 u_window_visibility_x11.c u_window_visibility_linux.c
		)
	# Its native-Wayland source (#2689): the GNOME Shell extension's window
	# snapshot over the session bus. The runtime already links libdbus-1 (the
	# #817 geometry provider); without it Wayland windows stay untracked.
	if(XRT_HAVE_DBUS)
		target_sources(aux_util PRIVATE u_window_visibility_wayland.c)
		target_include_directories(aux_util SYSTEM PRIVATE ${DBUS_INCLUDE_DIRS})
		target_link_libraries(aux_util PRIVATE ${DBUS_LIBRARIES})
	endif()
	# The desktop shell's window list for several windows of one app (ADR-067
	# R8): the process's one session-bus source (a stub without D-Bus). Its
	# parser + lookup (u_wl_window_list.c) are pure and built everywhere.
	target_sources(aux_util PRIVATE u_wl_window_list_source.c)
endif()

# Is basically used everywhere, unavoidable.
if(XRT_HAVE_SYSTEM_CJSON)
	target_link_libraries(aux_util PUBLIC cJSON::cJSON)
	target_compile_definitions(aux_util PRIVATE XRT_HAVE_SYSTEM_CJSON)
else()
	target_link_libraries(aux_util PUBLIC xrt-external-cjson)
endif()

# Is basically used everywhere, only used in debugging.
if(XRT_FEATURE_TRACING AND XRT_HAVE_PERCETTO)
	target_link_libraries(aux_util PUBLIC percetto::percetto)
endif()

# Is basically used everywhere, only used in debugging.
if(XRT_FEATURE_TRACING AND XRT_HAVE_TRACY)
	target_link_libraries(aux_util PUBLIC xrt-external-tracy)
endif()

# Is basically used everywhere, so link with here.
if(ANDROID)
	target_link_libraries(aux_util PUBLIC ${ANDROID_LOG_LIBRARY})
	# The stereo-camera rectifier is optimised even in a Debug APK. The Android
	# debug variant compiles at -O0 (no -O flag), and there the LUT remap of one
	# 2x1280x720 NV12 pair costs 25-28 ms on the NP02J, over the 16.7 ms a 60 fps
	# pair allows, so the service published the camera at 32-47 Hz and every
	# measurement made on a Debug tablet build saw a camera slower than a release
	# build has. Host benchmark of this file: 13.2 ms at -O0, 4.2 ms at -O2 (~3x).
	# Only this file: the rest of a Debug build stays debuggable. A Release APK
	# already builds it at -O3 and is untouched. A Release tablet build is the
	# better baseline for any timing work; this only stops the camera being the
	# one thing a Debug build gets badly wrong.
	set_source_files_properties(u_stereo_rectify.c PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()

####
# Debug UI library
#

add_library(aux_util_debug_gui STATIC u_debug_gui.c u_debug_gui.h) # Always built, for stubs.
target_link_libraries(
	aux_util_debug_gui
	INTERFACE xrt-interfaces
	PRIVATE aux-includes
	)

if(XRT_FEATURE_DEBUG_GUI)
	target_link_libraries(aux_util_debug_gui PRIVATE aux_util)

	if(XRT_HAVE_OPENGL)
		target_link_libraries(aux_util_debug_gui PUBLIC aux_ogl)
	endif()

	if(XRT_HAVE_SDL2)
		target_link_libraries(
			aux_util_debug_gui PRIVATE st_gui_base xrt-external-imgui-sdl2
			)

		if(XRT_BUILD_DRIVER_QWERTY)
			target_link_libraries(
				aux_util_debug_gui PRIVATE drv_qwerty drv_qwerty_includes
				)
		endif()
	endif()
endif()

####
# Sink library
#

add_library(
	aux_util_sink STATIC
	u_sink.h
	u_sink_combiner.c
	u_sink_force_genlock.c
	u_sink_converter.c
	u_sink_deinterleaver.c
	u_sink_queue.c
	u_sink_simple_queue.c
	u_sink_quirk.c
	u_sink_split.c
	u_sink_stereo_sbs_split.c
	)
target_link_libraries(
	aux_util_sink
	PUBLIC
		aux-includes
		xrt-pthreads
		aux_os
		aux_math
		aux_util
	)

if(XRT_HAVE_JPEG)
	target_link_libraries(aux_util_sink PRIVATE ${JPEG_LIBRARIES})
	target_include_directories(aux_util_sink PRIVATE ${JPEG_INCLUDE_DIRS})
endif()

####
# Process library
#

add_library(aux_util_process STATIC u_process.c u_process.h)
target_link_libraries(aux_util_process PUBLIC aux-includes aux_util)

if(XRT_HAVE_LIBBSD)
	target_include_directories(aux_util_process SYSTEM PRIVATE ${LIBBSD_INCLUDE_DIRS})
	target_link_libraries(aux_util_process PUBLIC ${LIBBSD_LIBRARIES})
endif()
