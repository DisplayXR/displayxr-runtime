# Copyright 2019-2020, Collabora, Ltd.
# SPDX-License-Identifier: BSL-1.0

######
# This is where we collect all of the pieces from the different parts of
# the source tree and build a complete driver or integration part.

add_subdirectory(common)

if(XRT_FEATURE_OPENXR)
	add_subdirectory(openxr)
endif()

if(XRT_MODULE_CLI)
	add_subdirectory(cli)
endif()

# displayxr-depth-check: the checker for docs/guides/depth-and-convergence.md
# (pure C over the runtime's own placement code; a developer tool, not installed).
if(NOT ANDROID AND TARGET conv_runtime)
	add_subdirectory(depth_check)
endif()

# VK_LAYER_DXR_queue_lock (#902): per-queue submit serialization for the #868
# late-weave repaint on single-graphics-queue GPUs (Intel iGPUs, AMD). On
# Android (#1905) it builds as libVkLayer_DXR_queue_lock.so — same per-queue
# lock, which serializes the app's own submits with the runtime's (measured
# sufficient on Adreno; `debug.dxr.ql_scope device` is an A/B option) — and is
# packaged into the runtime APK's lib/arm64-v8a/ — see vk_layer/CMakeLists.txt.
if(XRT_HAVE_VULKAN)
	add_subdirectory(vk_layer)
endif()

if(XRT_FEATURE_SERVICE AND XRT_FEATURE_OPENXR)
	if(ANDROID)
		add_subdirectory(service-lib)
	else()
		add_subdirectory(service)
	endif()
endif()

# #2264: the macOS live-desktop producer for transparent sessions on a
# weaving DP (holds the one Screen Recording grant; launchd on demand).
if(APPLE AND NOT IOS)
	add_subdirectory(desktop_capture_macos)
endif()

# ADR-053 D5 (#2033): the conversion-provider satellite host. Desktop only
# (Android hosts providers in the runtime APK's :conversion process).
if(XRT_FEATURE_SERVICE AND NOT ANDROID)
	add_subdirectory(conversion_host)
endif()

# ADR-054 N8 / tracking-provider-discovery §4a: the viewer-tracking provider's
# own host process, spawned and supervised by the service. Desktop only.
if(XRT_FEATURE_SERVICE AND NOT ANDROID)
	add_subdirectory(tracking_host)
endif()

# ADR-053 P5: the runtime APK's `:conversion` process (conversion core +
# providers + the conversion link server). Android only.
if(ANDROID AND TARGET conv_link)
	add_subdirectory(conversion-lib)
endif()

# Android diagnostics dashboard JNI bridge (#558) — reuses the CLI's
# query core, so it needs targets/cli configured.
if(ANDROID AND XRT_MODULE_CLI)
	add_subdirectory(diag-lib)
endif()

# dxr-get, the catalog's install engine (ADR-064): Windows, and Linux since
# step 5. On Linux it needs libcurl's headers (libcurl4-openssl-dev); a build
# host without them builds everything else and says so, and the packaging
# scripts refuse to package without dxr-get. macOS has no engine yet.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
	find_package(CURL QUIET)
	if(CURL_FOUND)
		add_subdirectory(get)
	else()
		message(STATUS "dxr-get: libcurl development files not found (libcurl4-openssl-dev); not built")
	endif()
endif()

# DisplayXR Windows components
if(WIN32)
	add_subdirectory(get)

	# (The standalone DisplayXRSwitcher was retired in #378 — its
	# ActiveRuntime-switching function moved into `displayxr-cli runtime
	# activate` and the DXR Dashboard, src/dashboard/.)

	# DisplayXR Shell (workspace controller) source has moved to
	# DisplayXR/displayxr-shell-pvt and ships from there. The runtime
	# discovers any installed workspace controller via the registry
	# contract; see docs/specs/runtime/workspace-controller-registration.md.

	# Strip any bundled vulkan-1.dll from the install bin dir. The runtime +
	# service /DELAYLOAD vulkan-1.dll, so vcpkg's applocal-deps install copies
	# it next to the exes even though the runtime target's own dependency
	# install filters it out (targets/openxr/CMakeLists.txt). A bundled loader
	# next to the exe shadows the system C:\Windows\System32\vulkan-1.dll →
	# two competing Vulkan loaders → NVIDIA ICD null-deref (issue #105). The
	# NSIS installer already excludes it; this guaranteed-last cleanup closes
	# the same gap for the _package/ dev tree (it runs after every target
	# subdir above, so it removes whatever applocal re-staged). Idempotent.
	install(CODE "
		set(_vk \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/vulkan-1.dll\")
		if(EXISTS \"\${_vk}\")
			message(STATUS \"Removing bundled vulkan-1.dll (runtime uses the system loader): \${_vk}\")
			file(REMOVE \"\${_vk}\")
		endif()
	")
endif()
