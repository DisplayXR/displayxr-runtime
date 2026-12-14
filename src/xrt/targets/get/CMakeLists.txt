# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

# dxr-get (#2702 / #2704 / #2705): fetch, verify and install DisplayXR
# components from the signed component catalog. Deliberately standalone --
# it links nothing from the runtime, so a component installer (the DisplayXR
# Browser's first) can embed this one exe and run it on a box with no runtime.
# Spec: docs/specs/runtime/dxr-get.md.

set(_dxr_get_ext ${CMAKE_CURRENT_SOURCE_DIR}/../../../external)
set(_dxr_get_common
    get_main.c
    get_core.c
    get_update.c
    get_update_run.c
    get_verify.c
    get_sig.c
    get_terms_text.c
    get_vendor_setup.c
    get_vendor_run.c
    ${_dxr_get_ext}/monocypher/monocypher.c
    ${_dxr_get_ext}/monocypher/monocypher-ed25519.c
    ${_dxr_get_ext}/cjson/cjson/cJSON.c
    # Compiled in as a source file (no dependencies): SHA-256 for key ids and,
    # on POSIX, for downloads. dxr-get still links nothing from the runtime.
    ${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary/util/u_sha256.c
    )

if(WIN32)
	add_executable(
		dxr-get ${_dxr_get_common} get_os_win.c get_http_win.c get_verify_win.c get_detect_win.c get_probe_win.c
		get_terms_store.c get_vendor_setup_win.c get_update_win.c
		)
	target_compile_definitions(
		dxr-get PRIVATE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE DXR_GET_PLATFORM="windows-x64"
		)
	target_link_libraries(dxr-get PRIVATE winhttp wintrust crypt32 bcrypt setupapi shell32 ole32 advapi32 wtsapi32)
	if(MSVC)
		# Static CRT: it is copied into other installers and run on boxes that
		# may not have the VC++ redistributable yet.
		set_property(TARGET dxr-get PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
		target_link_options(
			dxr-get PRIVATE "/MANIFEST:EMBED"
			"/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/../common/dpi_aware.manifest"
			)
	endif()
else()
	# ADR-064 step 5: the Linux engine. libcurl (libcurl.so.4: the same package
	# name, libcurl4, on Ubuntu 22.04, and Provided by libcurl4t64 on 24.04 and
	# 26.04; scripts/package_deb_linux.sh STABLE_SONAMES). macOS has no engine
	# yet: get/CMakeLists.txt is not added there (targets/CMakeLists.txt).
	find_package(CURL REQUIRED) # found by targets/CMakeLists.txt before this file is added
	add_executable(
		dxr-get ${_dxr_get_common} get_os_posix.c get_store_posix.c get_http_curl.c get_verify_posix.c
		        get_detect_posix.c
		)
	target_compile_definitions(dxr-get PRIVATE _GNU_SOURCE DXR_GET_PLATFORM="linux-x86_64")
	target_link_libraries(dxr-get PRIVATE CURL::libcurl)
endif()
target_include_directories(
	dxr-get PRIVATE ${_dxr_get_ext}/monocypher ${_dxr_get_ext}/cjson ${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)

# TEST ONLY. 64 hex digits of an Ed25519 public key that REPLACES the catalog
# root keys in dxr-get, so a local fixture catalog signed with a throwaway key
# (scripts/make_test_catalog.py) can be verified on a test machine without
# signing test content with the production key. Compile time only: there is no
# run-time override. Such a binary prints a banner on every run, reads local
# catalog files only (and, on Linux, file:/// asset URLs), is not installed
# into the package, and makes the `installer` target fail. CI asserts no
# shipped dxr-get carries it (Windows and Linux).
# Recipe: docs/specs/runtime/dxr-get.md, "Validating on a test machine".
set(DXR_GET_TEST_ROOT_KEY
    ""
    CACHE STRING "TEST ONLY: Ed25519 public key (64 hex) replacing dxr-get's catalog root keys. Never for a build that ships."
    )
if(DXR_GET_TEST_ROOT_KEY)
	string(LENGTH "${DXR_GET_TEST_ROOT_KEY}" _dxr_get_key_len)
	if(NOT DXR_GET_TEST_ROOT_KEY MATCHES "^[0-9a-fA-F]+$" OR NOT _dxr_get_key_len EQUAL 64)
		message(FATAL_ERROR "DXR_GET_TEST_ROOT_KEY must be 64 hex digits (an Ed25519 public key)")
	endif()
	message(WARNING "dxr-get: TEST ROOT KEY build. It is not installed, and must never be distributed. "
	                "Clear it with -UDXR_GET_TEST_ROOT_KEY."
		)
	target_compile_definitions(dxr-get PRIVATE DXR_GET_TEST_ROOT_KEY_HEX="${DXR_GET_TEST_ROOT_KEY}")
else()
	install(TARGETS dxr-get RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
