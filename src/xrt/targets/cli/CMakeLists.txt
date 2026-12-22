# Copyright 2019-2021, Collabora, Ltd.
# SPDX-License-Identifier: BSL-1.0

######
# Create the displayxr-cli diagnostics / headless self-test tool.

# Shared query core (cli_query_fill/run + serializers) as its own static lib
# so the Android diag bridge (targets/diag-lib, #558) can reuse it without
# pulling in the CLI executable's sources.
add_library(cli_query STATIC cli_query.c cli_query.h)
target_link_libraries(
	cli_query
	PUBLIC xrt-interfaces
	PRIVATE aux_util aux_os target_lists xrt-external-cjson displayxr::conversion_core
	)
target_include_directories(cli_query PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Display dashboard phase 8: `info --json` carries workspace_controllers[]
# (service.json + the controller registry; absent on Android, which has no
# workspace-controller registry).
if(TARGET target_workspace_config)
	target_link_libraries(cli_query PRIVATE target_workspace_config)
	target_compile_definitions(cli_query PRIVATE CLI_HAVE_WORKSPACE_CONFIG)
endif()

# Headless zone-caps probe (#224 / ADR-027 P4): cli_query.c creates a D3D11
# WARP device on Windows to exercise the plug-in's create_dp_d3d11 +
# get_local_zone_caps without a GPU/display.
if(WIN32)
	target_link_libraries(cli_query PRIVATE d3d11)

	# #918 GPU-topology section: DXGI adapter enumeration (dxgi + dxguid for
	# IID_IDXGIFactory1 in C) plus aux_d3d's panel-rect -> scanout-adapter
	# resolver. Same guarded link targets/common uses for the same resolver.
	target_link_libraries(cli_query PRIVATE dxgi dxguid)
	if(TARGET aux_d3d)
		target_link_libraries(cli_query PRIVATE aux_d3d)
	endif()
endif()

# `displayxr-cli catalog` (ADR-064 step 4): the front end over dxr-get, as its
# own static lib so the unit test (tests_cli_catalog) drives it with a fake
# engine, and so the MinGW compile check covers its Windows half
# (scripts/build-mingw-check.sh cli_catalog) without the rest of the CLI.
add_library(cli_catalog STATIC cli_catalog.c cli_catalog_os.c cli_catalog.h ../get/get_terms_text.c)
target_link_libraries(cli_catalog PUBLIC xrt-interfaces PRIVATE aux_util xrt-external-cjson)
target_include_directories(cli_catalog PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# get_signers.h: the first-party signer names; get_log_channel.h: the name of the log pipe.
# Both shared with dxr-get (headers only; nothing is linked).
target_include_directories(cli_catalog PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../get)
if(WIN32)
	# shell32: ShellExecuteExW ("runas"), CommandLineToArgvW; ole32: CoInitializeEx around it;
	# wintrust + crypt32: the engine's Authenticode signature, checked before an elevated start;
	# bcrypt: the random token that names the log pipe.
	target_link_libraries(cli_catalog PRIVATE shell32 ole32 advapi32 wintrust crypt32 bcrypt)
endif()

# `displayxr-cli report`: redaction, the size budget and the zip writer (pure,
# cli_report.c) plus the machine facts (cli_report_os.c), as their own static
# lib so tests_cli_report covers them and the MinGW check compiles the Windows
# half (scripts/build-mingw-check.sh cli_report).
add_library(cli_report STATIC cli_report.c cli_report_os.c cli_report.h)
target_link_libraries(cli_report PUBLIC xrt-interfaces PRIVATE xrt-external-cjson)
target_include_directories(cli_report PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
	# shell32: SHGetFolderPathW; advapi32: the registry and the token.
	target_link_libraries(cli_report PRIVATE shell32 advapi32)
endif()

add_executable(
	cli
	cli_cmd_info.c
	cli_cmd_report.c
	cli_cmd_selftest.c
	cli_cmd_dp.c
	cli_cmd_perf.c
	cli_cmd_input.c
	cli_cmd_tracking.c
	cli_cmd_tracking_calibrate.c
	cli_cmd_tracking_calibrate_mirror.c
	cli_cmd_runtime.c
	cli_cmd_displays.c
	cli_cmd_status.c
	cli_cmd_probe.c
	cli_cmd_test.c
	cli_cmd_clients.c
	cli_cmd_workspace.c
	cli_cmd_lift.cpp
	cli_cmd_camera.c
	cli_cmd_camera_calibration.c
	cli_cmd_conv.cpp
	cli_cmd_conv_run.cpp
	cli_conv_models_build.cpp
	cli_conv_models_build.h
	cli_cmd_catalog.c
	cli_component_options.c
	cli_component_options.h
	cli_lift_service.c
	cli_common.h
	cli_main.c
	)
add_sanitizers(cli)

if(WIN32)
	# Embedded Explorer icon (shared across DisplayXR executables).
	target_sources(cli PRIVATE ../common/app_icon.rc)

	# #1201 — embed the shared per-monitor-v2 DPI manifest (merged with the
	# default UAC manifest). Without it this process is handed VIRTUALISED
	# coordinates, so on a scaled panel `info`/`displays` report the logical
	# resolution (2560x1440 on a 4K panel at 150%) and `selftest` asserts it.
	# cli_main.c also calls u_win_make_process_dpi_aware() as the backstop for
	# toolchains that cannot embed a manifest.
	if(MSVC)
		target_link_options(
			cli PRIVATE "/MANIFEST:EMBED"
			"/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/../common/dpi_aware.manifest"
			)
	endif()
endif()

set_target_properties(cli PROPERTIES OUTPUT_NAME displayxr-cli PREFIX "")

target_link_libraries(
	cli
	PRIVATE
		xrt-interfaces
		aux_os
		# ADR-043 Amendment 4: `camera uvc-devices` lists capture devices + the UVC config.
		aux_os_uvc
		aux_util
		aux_math
		cli_query
		cli_catalog
		cli_report
		target_instance_no_comp
		target_lists
		drv_includes
		xrt-external-cjson
		# Display dashboard phase 8: `workspace list|set|reset|launch`.
		target_workspace_config
		# ADR-053 (#2006): `conv list|status` runs the conversion core's
		# selection headless (conv_select.h names, policy resolution).
		displayxr::conversion_core
		# ADR-053 P4 (#2108): `conv models` and the snapshot's model-store rows.
		displayxr::conversion_store
	)

# ADR-056: `displayxr-cli desktop ...` -- the desktop-control store + audit log
# (u_desktop_policy only; the CLI never creates a desktop backend).
if(TARGET aux_desktop)
	target_sources(cli PRIVATE cli_cmd_desktop.c)
	target_link_libraries(cli PRIVATE aux_desktop)
	target_compile_definitions(cli PRIVATE CLI_HAVE_DESKTOP)
endif()

# #960: `displayxr-cli clients` connects to the live service over IPC (DIAG class).
# Same gating as targets/diag-lib.
if(XRT_FEATURE_SERVICE AND XRT_MODULE_IPC)
	target_link_libraries(cli PRIVATE ipc_client)
	target_compile_definitions(cli PRIVATE CLI_HAVE_IPC)
	# The CLI's one non-launching connect (#1966): every command reaches the service through it.
	target_sources(cli PRIVATE cli_ipc.c cli_ipc.h)
endif()

# ADR-042: `displayxr-cli lift probe` loads / writes images (stb, header-only,
# compiled static into cli_cmd_lift.cpp) and drives D3D11 shared textures.
# ADR-043: `displayxr-cli camera probe --out` writes PNGs with the same stb
# (compiled static into cli_cmd_camera.c).
target_include_directories(cli PRIVATE ${PROJECT_SOURCE_DIR}/src/external/stb)
if(WIN32)
	# shell32: CommandLineToArgvW (camera allow|deny|trust <exe> reads the path as UTF-16)
	target_link_libraries(cli PRIVATE d3d11 dxgi shell32 user32)
endif()

install(TARGETS cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
