# Copyright 2019-2021, Collabora, Ltd.
#
# SPDX-License-Identifier: BSL-1.0

set(ENABLED_HEADSET_DRIVERS)
set(ENABLED_DRIVERS)

add_library(drv_includes INTERFACE)
target_include_directories(drv_includes INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

if(XRT_BUILD_DRIVER_QWERTY)
	set(QWERTY_SOURCES
		qwerty/qwerty_device.c
		qwerty/qwerty_device.h
		qwerty/qwerty_interface.h
		qwerty/qwerty_prober.c
	)

	# SDL backend (cross-platform debug GUI input) — only when SDL2 is available
	if(XRT_HAVE_SDL2)
		list(APPEND QWERTY_SOURCES qwerty/qwerty_sdl.c)
	endif()

	# On Windows, add Win32 input handler for D3D11 compositor direct input
	if(WIN32)
		list(APPEND QWERTY_SOURCES qwerty/qwerty_win32.c)
	endif()

	# On macOS, add NSEvent input handler for Vulkan compositor window
	if(APPLE)
		list(APPEND QWERTY_SOURCES qwerty/qwerty_macos.m)
	endif()

	# On desktop Linux, add the X11 input handler for the vk_native compositor's
	# self-created XCB window (#1727). Needs only <X11/keysym.h> (a header), which
	# comes with the x11-xcb dependency that XRT_HAVE_XCB already requires.
	if(XRT_HAVE_XCB AND NOT ANDROID)
		list(APPEND QWERTY_SOURCES qwerty/qwerty_xcb.c)
	endif()

	add_library(drv_qwerty STATIC ${QWERTY_SOURCES})
	# aux_math (PUBLIC displayxr::math_xrt) provides the canonical rig converters
	# (dxr_view_rig_*) + dxr_view_math.h, used by the qwerty V-toggle to switch
	# camera<->display with no disturbance.
	target_link_libraries(drv_qwerty PRIVATE xrt-interfaces aux_util aux_math)
	if(XRT_HAVE_SDL2)
		target_link_libraries(drv_qwerty PRIVATE SDL2::SDL2)
	endif()
	if(APPLE)
		target_link_libraries(drv_qwerty PRIVATE "-framework Cocoa" "-framework Carbon")
	endif()
	list(APPEND ENABLED_DRIVERS qwerty)

	add_library(drv_qwerty_includes INTERFACE)
	target_include_directories(drv_qwerty_includes INTERFACE qwerty)
endif()

# Vendor drv_* sources (Leia SR, etc.) ship from separate plug-in repos
# per ADR-019 / issues #256 & #263. The runtime DLL holds zero vendor
# identifiers in its link line; vendor plug-ins are loaded at
# xrCreateInstance time via registry-driven discovery (Windows) or
# JSON-manifest discovery (POSIX) — see docs/specs/runtime/plugin-discovery.md
# and docs/guides/vendor-plugin-onboarding.md.
#
# Reference plug-in implementations:
#   DisplayXR/displayxr-leia-plugin — Leia SR display-processor plug-in
#   drivers/sim_display/sim_display_plugin.c (below) — vendor-neutral fallback

# Header-only interface for sim_display (used by st_oxr for mode switching)
add_library(drv_sim_display_includes INTERFACE)
target_include_directories(drv_sim_display_includes INTERFACE sim_display)

# #1855: the face estimator behind the webcam eye tracker (sim_tracking
# SOURCE=webcam, and sim_display's deprecated WEBCAM_TRACKING alias). "stub" (the
# default, and what every release ships) builds none: the tracker then logs a WARN
# and never opens a camera. "onnx" is a developer opt-in that fetches ONNX
# Runtime + the YuNet face model (both pinned by SHA256) and drops the runtime
# library and the model next to the plug-ins; see sim_tracking/sim_webcam_onnx.cmake.
set(XRT_SIM_WEBCAM_ESTIMATOR "stub" CACHE STRING
	"webcam eye tracker face estimator (#1855): stub | onnx")
set_property(CACHE XRT_SIM_WEBCAM_ESTIMATOR PROPERTY STRINGS stub onnx)
if(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "onnx")
	include(${CMAKE_CURRENT_SOURCE_DIR}/sim_tracking/sim_webcam_onnx.cmake)
elseif(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "stub")
	set(SIM_WEBCAM_ESTIMATOR_SOURCE sim_tracking/sim_face_estimator_none.c)
else()
	message(FATAL_ERROR "XRT_SIM_WEBCAM_ESTIMATOR must be stub or onnx, not '${XRT_SIM_WEBCAM_ESTIMATOR}'")
endif()

# The webcam tracker core (#1855), owned by sim_tracking and compiled into both
# hosts: sim_tracking (SOURCE=webcam) and sim_display (the one-release
# WEBCAM_TRACKING alias). Its only host dependency is the sim_webcam_settings
# callback, so there is one copy of the code.
set(SIM_WEBCAM_CORE_SOURCES
	sim_tracking/sim_face_estimator.h
	${SIM_WEBCAM_ESTIMATOR_SOURCE}
	sim_tracking/sim_face_yunet.c
	sim_tracking/sim_face_yunet.h
	sim_tracking/sim_webcam_settings.h
	sim_tracking/sim_webcam_source.c
	sim_tracking/sim_webcam_source.h
	sim_tracking/sim_webcam_tracker.c
	sim_tracking/sim_webcam_tracker.h
	sim_tracking/sim_webcam_tracking.c
	sim_tracking/sim_webcam_tracking.h
	)

# Simulation 3D display driver (always available as fallback, FORCE_SIM_DISPLAY=1 overrides vendor drivers)
set(SIM_DISPLAY_SOURCES
	sim_display/sim_display_device.c
	sim_display/sim_display_eyes.c
	sim_display/sim_display_eyes.h
	sim_display/sim_display_interface.h
	sim_display/sim_display_settings.c
	sim_display/sim_display_settings.h
	sim_display/sim_display_monitor_geometry.c
	sim_display/sim_display_monitor_geometry.h
	sim_display/sim_display_zone_common.h
	sim_display/sim_display_stereo_camera.c
	sim_display/sim_display_stereo_camera.h
	sim_display/sim_display_stereo_camera_pattern.c
	sim_display/sim_display_stereo_camera_pattern.h
	# #1855: the deprecated WEBCAM_TRACKING alias — sim_display's glue over the
	# core sim_tracking owns.
	sim_display/sim_display_webcam.c
	${SIM_WEBCAM_CORE_SOURCES}
	)

# Vulkan display processor (anaglyph/blend shaders)
if(XRT_HAVE_VULKAN)
	spirv_shaders(
		SIM_DISPLAY_SHADER_HEADERS
		SPIRV_VERSION
		1.0
		SOURCES
		sim_display/shaders/fullscreen.vert
		sim_display/shaders/anaglyph.frag
		sim_display/shaders/blend.frag
		sim_display/shaders/sbs.frag
		sim_display/shaders/squeezed_sbs.frag
		sim_display/shaders/quad.frag
		sim_display/shaders/passthrough.frag
		sim_display/shaders/interlaced.frag
		)
	list(APPEND SIM_DISPLAY_SOURCES
		${SIM_DISPLAY_SHADER_HEADERS}
		sim_display/sim_display_processor.c)
endif()

# D3D11 display processor (HLSL shaders compiled at runtime)
if(WIN32)
	list(APPEND SIM_DISPLAY_SOURCES
		sim_display/sim_display_processor_d3d11.cpp
		# ADR-042: env-gated FAKE lift module (SIM_DISPLAY_FAKE_LIFT=1),
		# DEPRECATED by DisplayXR-SimConversion (ADR-053): a thin wrapper over
		# the synthesis shared with that provider (sim_conversion/ below).
		sim_display/sim_display_lift_d3d11.cpp
		sim_conversion/sim_conv_fake_ply.c
		sim_conversion/sim_conv_synth.c
		sim_conversion/sim_conv_synth.cpp)
endif()

# D3D12 display processor (HLSL shaders compiled at runtime into PSOs)
if(WIN32 AND XRT_HAVE_D3D12)
	list(APPEND SIM_DISPLAY_SOURCES
		sim_display/sim_display_processor_d3d12.cpp)
endif()

# GL display processor (GLSL shaders compiled at runtime). Desktop-GL only —
# Android has no desktop GL native compositor (it uses the VK DP), and the
# processor's GLAD/ogl_api.h calls don't exist under GLES. Excluding it keeps
# the Android sim_display plug-in (libdxrp200_sim_display.so) VK-only.
# Also gated on XRT_HAVE_OPENGL: on Windows/macOS desktop GL is always found, so
# this is unchanged there; on a headless Linux box without GL dev libs (and with
# no GL native compositor — Phase 1 is Vulkan) it drops the unbuildable GL DP
# rather than failing on the missing glad/gl.h. See docs/roadmap/linux-support.md.
if(NOT ANDROID AND XRT_HAVE_OPENGL)
	list(APPEND SIM_DISPLAY_SOURCES
		sim_display/sim_display_processor_gl.c)
endif()

# macOS visible frame helper (NSScreen query)
if(APPLE)
	list(APPEND SIM_DISPLAY_SOURCES
		sim_display/sim_display_macos.m
		sim_display/sim_display_processor_metal.m)
endif()

add_library(drv_sim_display STATIC ${SIM_DISPLAY_SOURCES})
# aux_ogl is only needed by the desktop-GL display processor (gated on
# NOT ANDROID AND XRT_HAVE_OPENGL above) — keep this link in lockstep so a
# headless Linux build without GL doesn't drag in GL/GLES aux.
target_link_libraries(drv_sim_display PRIVATE xrt-interfaces aux_util aux_os aux_os_uvc PUBLIC drv_includes)
if(NOT ANDROID AND XRT_HAVE_OPENGL)
	target_link_libraries(drv_sim_display PRIVATE aux_ogl)
endif()
if(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "onnx")
	sim_webcam_onnx_configure(drv_sim_display)
endif()

# aux_ogl headers (ogl_api.h) are in auxiliary/ogl/
target_include_directories(drv_sim_display PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	${CMAKE_CURRENT_SOURCE_DIR}/sim_conversion ${CMAKE_CURRENT_SOURCE_DIR}/sim_tracking)

if(XRT_HAVE_VULKAN)
	target_link_libraries(drv_sim_display PRIVATE aux_vk)
	target_include_directories(drv_sim_display PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
endif()

if(WIN32)
	target_link_libraries(drv_sim_display PRIVATE d3d11 d3dcompiler opengl32)
	if(XRT_HAVE_D3D12)
		target_link_libraries(drv_sim_display PRIVATE d3d12)
	endif()
endif()

if(APPLE)
	target_link_libraries(drv_sim_display PRIVATE "-framework CoreGraphics" "-framework AppKit" "-framework Metal" "-framework OpenGL")
	target_compile_definitions(drv_sim_display PRIVATE GL_SILENCE_DEPRECATION)
endif()

list(APPEND ENABLED_DRIVERS drv_sim_display)

####
# DisplayXR-SimDisplay plug-in DLL.
#
# Same sources as the static drv_sim_display target above, but rebuilt
# with XRT_USING_RUNTIME_DLL so that XRT_API_FUNC declarations in the
# aux headers (see ADR-019) expand to __declspec(dllimport). All aux
# symbols enumerated in libopenxr.def therefore resolve to
# DisplayXRClient.dll at runtime — a single copy of u_log /
# g_log_sink_func / gTracker / etc. per process. Non-exported aux
# helpers (math, containers, instance-based factories) are still
# statically linked from aux_util / aux_os / aux_ogl; the linker pulls
# in only the .obj files satisfying unresolved symbols, so the
# exported TUs (u_logging.o, u_var.o, …) are NOT duplicated into the
# plug-in DLL.
#
# v1 ships this alongside the runtime — discovery + load wiring lands
# in the next sequencing step.
#
# Gated on the runtime DLL being built: the plug-in links against
# $<TARGET_LINKER_FILE:${RUNTIME_TARGET}> and add_dependencies()es it, so it
# cannot be configured when the runtime is not built — e.g. the MinGW-w64
# compile-check, which sets XRT_FEATURE_OPENXR=OFF and so never creates the
# openxr_displayxr target. Skipping the plug-in there avoids a generate-time
# "target openxr_displayxr does not exist" error; real Windows/macOS builds
# always have the runtime target so the plug-in builds as before.
#
# We gate on XRT_FEATURE_OPENXR (the option that controls whether the runtime
# target gets created — see src/xrt/targets/CMakeLists.txt) rather than
# if(TARGET ${RUNTIME_TARGET}): RUNTIME_TARGET is only the target *name*
# string (set in the root CMakeLists), and the target itself is created later
# in targets/openxr/, which add_subdirectory()s AFTER drivers/. So at this
# point in configure the target does not exist yet and if(TARGET ...) is
# always false — which silently dropped the plug-in from every build, not
# just the MinGW one (the $<TARGET_LINKER_FILE> generator expression still
# resolves because it's evaluated at generate time, when the target exists).
if(XRT_FEATURE_OPENXR)
add_library(drv_sim_display_plugin SHARED ${SIM_DISPLAY_SOURCES} sim_display/sim_display_plugin.c)
if(ANDROID OR XRT_HAVE_LINUX)
	# Self-contained plug-in model: a .so that STATIC-links aux and does NOT
	# link the runtime .so. The ADR-019 Option-C aux-export boundary (the else
	# branch) exists to keep a single file log sink / u_var registry per process
	# on Windows via a runtime-DLL import lib — but on ELF the plugin_exports
	# version script below hides every symbol except xrtPluginNegotiate, so the
	# statically-linked aux copies can't interpose the runtime's: same net
	# effect, no import lib needed. (Android: logcat is process-global anyway.)
	# Hence NO XRT_USING_RUNTIME_DLL (xrt_api.h §: static-linkers MUST NOT define
	# it — it would turn XRT_API_FUNC into dllimport and is a no-op on ELF) and
	# NO link against the runtime .so. aux_ogl is omitted (Android is VK-only;
	# headless Linux has no GL DP — gated on XRT_HAVE_OPENGL above). aux_vk is
	# added below under XRT_HAVE_VULKAN. The runtime + plug-in .so's co-locate
	# (APK lib dir on Android; the plug-in search dir on Linux) and the loader
	# preloads siblings by path (#333). See docs/roadmap/linux-support.md.
	target_link_libraries(drv_sim_display_plugin PRIVATE
		xrt-interfaces aux_util aux_os aux_os_uvc drv_includes)
	if(NOT ANDROID AND XRT_HAVE_OPENGL)
		# Non-Android desktop GL build: the GL DP is compiled in, so it needs
		# aux_ogl. (Headless Linux without GL skips this, matching the static lib.)
		target_link_libraries(drv_sim_display_plugin PRIVATE aux_ogl)
	endif()
else()
	target_compile_definitions(drv_sim_display_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_sim_display_plugin
		PRIVATE
			# DisplayXRClient.lib — import library for the runtime DLL's
			# aux export surface. Generator expression to skip pulling in
			# the runtime target's PUBLIC INTERFACE_LINK_LIBRARIES (which
			# would drag in st_oxr, every compositor, etc.).
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			# Non-exported aux helpers. The linker only pulls in .obj
			# files that satisfy unresolved symbols, so this does not
			# duplicate exported TUs into the plug-in DLL.
			xrt-interfaces
			aux_util
			aux_os
			aux_os_uvc
			aux_ogl
			drv_includes
		)
	add_dependencies(drv_sim_display_plugin ${RUNTIME_TARGET})
	if(MSVC)
		# #1855: the webcam tracker's capture backend (aux_os_uvc, Media
		# Foundation) is reached only under WEBCAM_TRACKING=1 (deprecated alias).
		# Delay-load it so every process that loads this plug-in does not map
		# MF at load — and so the plug-in still loads on Windows "N" editions,
		# which ship without Media Foundation.
		target_link_options(drv_sim_display_plugin PRIVATE
			"/DELAYLOAD:mf.dll" "/DELAYLOAD:mfplat.dll" "/DELAYLOAD:mfreadwrite.dll")
		target_link_libraries(drv_sim_display_plugin PRIVATE delayimp)
	endif()
endif()
target_include_directories(drv_sim_display_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/sim_display
	${CMAKE_CURRENT_SOURCE_DIR}/sim_conversion
	${CMAKE_CURRENT_SOURCE_DIR}/sim_tracking
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)

if(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "onnx")
	# #1855 opt-in estimator: the plug-in loads ONNX Runtime and the model from
	# its OWN directory at run time (never linked), so both travel with it --
	# into the build output here, and into the plug-in dir by the install rules
	# below. Default builds take none of this.
	sim_webcam_onnx_configure(drv_sim_display_plugin)
	add_custom_command(
		TARGET drv_sim_display_plugin
		POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SIM_ORT_LIB_FILE}" "${SIM_WEBCAM_MODEL_FILE}"
			"$<TARGET_FILE_DIR:drv_sim_display_plugin>/"
		COMMENT "sim webcam (#1855): copying ${SIM_ORT_LIB_NAME} + ${SIM_WEBCAM_MODEL_NAME} next to the sim_display plug-in"
		VERBATIM
		)
endif()

if(XRT_HAVE_VULKAN)
	target_link_libraries(drv_sim_display_plugin PRIVATE aux_vk)
	target_include_directories(drv_sim_display_plugin PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
endif()

if(WIN32)
	target_link_libraries(drv_sim_display_plugin PRIVATE d3d11 d3dcompiler opengl32)
	if(XRT_HAVE_D3D12)
		target_link_libraries(drv_sim_display_plugin PRIVATE d3d12)
	endif()
endif()

if(APPLE)
	target_link_libraries(drv_sim_display_plugin PRIVATE "-framework CoreGraphics" "-framework AppKit" "-framework Metal" "-framework OpenGL")
	target_compile_definitions(drv_sim_display_plugin PRIVATE GL_SILENCE_DEPRECATION)
endif()

# Honor the ADR-019 invariant that every plug-in DLL exports exactly
# one symbol: xrtPluginNegotiate. The XRT_PLUGIN_EXPORT decoration in
# sim_display_plugin.c does the heavy lifting on Windows (dllexport).
# On Linux / macOS the visibility=hidden defaults only hide the
# plug-in's own TUs; static archives pulled in from aux_util / aux_os
# / aux_math carry their original (default-visible) symbols into the
# plug-in dylib unless we explicitly filter at the link step.
if(ANDROID)
	# Android discovery is convention-driven: the loader greps the runtime
	# APK's lib dir for libdxrp<NNN>_<id>.so where NNN is the probe order
	# (target_plugin_loader.c §3.2). sim_display is the neutral fallback at
	# 200. Keep the default SHARED `lib` prefix + `.so` suffix so the file
	# lands as libdxrp200_sim_display.so.
	set_target_properties(drv_sim_display_plugin PROPERTIES
		OUTPUT_NAME "dxrp200_sim_display"
		C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
		)
else()
	set_target_properties(drv_sim_display_plugin PROPERTIES
		OUTPUT_NAME "DisplayXR-SimDisplay"
		PREFIX ""
		C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
		)
endif()

# Single-symbol export filter for the plug-in dylib. Mirrors the
# runtime's exported_symbols.list-driven Mach-O filter and Linux's
# version-script approach. xrtPluginNegotiate is the only ABI symbol
# the discovery loader resolves via dlsym.
if(APPLE)
	target_link_options(drv_sim_display_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtPluginNegotiate")
elseif(NOT WIN32)
	# Android included: the plug-in static-links aux, so without this filter its
	# ~1700 default-visible aux symbols (u_log, u_var's Tracker, …) get exported
	# and INTERPOSE the runtime .so's copies when the loader dlopens the plug-in —
	# corrupting the runtime's logging/state mid-xrCreateInstance (observed: the
	# runtime goes silent and the instance never comes up). The version script
	# keeps only xrtPluginNegotiate global; lld honors it on Android. Issue #496.
	target_link_options(drv_sim_display_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/plugin_exports.version")
endif()

# Install the plug-in DLL next to the runtime DLL. The plan defines
# $INSTDIR\plugins\ as the home, but the runtime DLL's transitive
# dependencies (cjson.dll, pthread, …) live in $INSTDIR\bin\; the
# loader-side LoadLibraryExW(LOAD_WITH_ALTERED_SEARCH_PATH) + an
# AddDllDirectory("…/bin") call lands with the discovery wiring.
if(WIN32)
	install(
		TARGETS drv_sim_display_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
elseif(NOT ANDROID)
	install(
		TARGETS drv_sim_display_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
if(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "onnx" AND NOT ANDROID)
	if(WIN32)
		set(_sim_webcam_plugin_dir ${CMAKE_INSTALL_BINDIR}/plugins)
	else()
		set(_sim_webcam_plugin_dir ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins)
	endif()
	install(FILES "${SIM_ORT_LIB_FILE}" "${SIM_WEBCAM_MODEL_FILE}"
		DESTINATION ${_sim_webcam_plugin_dir} COMPONENT Runtime)
endif()
endif() # XRT_FEATURE_OPENXR — DisplayXR-SimDisplay plug-in block

####
# DisplayXR-TouchInput input-provider plug-in (ADR-034 / #132).
#
# The first ANDROID input provider: touch gestures -> a NAVIGATION device
# (orbit / pinch / pan / double-tap recenter) + an emulated
# khr/simple_controller (aim ray under the finger, select = tap or hold). The
# events come from the host's pointer queue (xrt_input_plugin_host_iface::
# poll_pointer_events), which the runtime's own surfaces push into, so the
# plug-in has no platform code of its own and builds EVERYWHERE: Android is
# the shipping target (libdxri100_touch_input.so, discovered by the
# `libdxri<NNN>_` prefix exactly like libdxrp for DPs), desktop builds get
# DisplayXR-TouchInput for development — its probe() declines there unless
# ENABLE=1, because nothing feeds the queue on a desktop yet. Build model as
# sim-input below: self-contained static aux + version script on ELF (Android
# included), XRT_USING_RUNTIME_DLL + runtime import lib on Windows/macOS.
if(XRT_FEATURE_OPENXR)
add_library(drv_touch_input_plugin SHARED
	touch_input/touch_gesture.c
	touch_input/touch_gesture.h
	touch_input/touch_input_controller.c
	touch_input/touch_input_interface.h
	touch_input/touch_input_nav.c
	touch_input/touch_input_plugin.c
	touch_input/touch_input_provider.h
	touch_input/touch_input_settings.c
	touch_input/touch_input_settings.h
	)
if(ANDROID OR XRT_HAVE_LINUX)
	target_link_libraries(drv_touch_input_plugin PRIVATE xrt-interfaces aux_util aux_os drv_includes)
else()
	target_compile_definitions(drv_touch_input_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_touch_input_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			drv_includes
		)
	add_dependencies(drv_touch_input_plugin ${RUNTIME_TARGET})
endif()
target_include_directories(drv_touch_input_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/touch_input
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)
if(ANDROID)
	# Convention-driven discovery: the input loader scans the runtime APK's
	# lib dir for libdxri<NNN>_<id>.so, NNN = ProbeOrder. 100: a vendor's
	# tracking provider (50) outranks touch; sim-input (200) would not.
	set_target_properties(drv_touch_input_plugin PROPERTIES
		OUTPUT_NAME "dxri100_touch_input"
		LINKER_LANGUAGE CXX
		C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
		)
else()
	set_target_properties(drv_touch_input_plugin PROPERTIES
		OUTPUT_NAME "DisplayXR-TouchInput"
		PREFIX ""
		LINKER_LANGUAGE CXX
		C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
		)
endif()
# Single-symbol export filter: xrtInputPluginNegotiate only (Android included —
# the statically-linked aux copies must not interpose the runtime's, #496).
if(APPLE)
	target_link_options(drv_touch_input_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtInputPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_touch_input_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/input_plugin_exports.version")
endif()
if(WIN32)
	install(
		TARGETS drv_touch_input_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
elseif(NOT ANDROID)
	install(
		TARGETS drv_touch_input_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
endif() # XRT_FEATURE_OPENXR — DisplayXR-TouchInput block

####
# DisplayXR-SimInput input-provider plug-in DLL (ADR-034 / #823).
#
# The in-tree reference INPUT provider — deterministic synthetic motion
# controllers for the hardware-free CI gate. Same build model as the
# sim-display plug-in above (XRT_USING_RUNTIME_DLL + runtime import lib on
# Windows/macOS; self-contained static-aux + version script on ELF), but a
# much smaller dependency set: no DP factories, no graphics APIs. The only
# Android input provider is the touch provider above; the simulated
# controllers stay desktop-only.
if(XRT_FEATURE_OPENXR AND NOT ANDROID)
add_library(drv_sim_input_plugin SHARED
	sim_input/sim_input_device.c
	sim_input/sim_input_hand_script.c
	sim_input/sim_input_hand_script.h
	sim_input/sim_input_nav.c
	sim_input/sim_input_interface.h
	sim_input/sim_input_plugin.c
	sim_input/sim_input_settings.c
	sim_input/sim_input_settings.h
	sim_input/sim_input_shared_camera.c
	sim_input/sim_input_shared_camera.h
	)
if(XRT_HAVE_LINUX)
	# ELF self-contained model: static aux, single-symbol version script —
	# see the sim-display plug-in block for the full rationale (#496).
	# aux_math: u_hand_simulation (#825 Tier 2) pulls the math helpers.
	target_link_libraries(drv_sim_input_plugin PRIVATE
		xrt-interfaces aux_util aux_os aux_math drv_includes)
else()
	target_compile_definitions(drv_sim_input_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_sim_input_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			aux_math
			drv_includes
		)
	add_dependencies(drv_sim_input_plugin ${RUNTIME_TARGET})
endif()
target_include_directories(drv_sim_input_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/sim_input
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)

# LINKER_LANGUAGE CXX: the sources are C but aux_math (pulled by
# u_hand_simulation, #825 Tier 2) is C++ — same rule as net_input below.
set_target_properties(drv_sim_input_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-SimInput"
	PREFIX ""
	LINKER_LANGUAGE CXX
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)

# Single-symbol export filter: xrtInputPluginNegotiate only.
if(APPLE)
	target_link_options(drv_sim_input_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtInputPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_sim_input_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/input_plugin_exports.version")
endif()

# Install next to the sim-display plug-in.
if(WIN32)
	install(
		TARGETS drv_sim_input_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
else()
	install(
		TARGETS drv_sim_input_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()

####
# DisplayXR-SimStylus input-provider plug-in (ADR-034 Amendment 8). The in-tree
# reference 6-DoF STYLUS: one scripted pen on the MX Ink profile, declared
# DOMINANT_HAND_CONTROLLER, publishing on a RIG_LOCAL_PHYSICAL origin. Same
# build model as sim-input; no aux_math (the script keeps its own small
# quaternion helper). probe() declines unless setting
# ENABLE=1, so staging/registering it is inert. sim_stylus_script.c and
# sim_stylus_mouse.c are pure and also compiled straight into
# tests_sim_stylus_script / tests_sim_stylus_mouse; sim_stylus_mouse_os.c is
# the MODE=mouse desktop sampler (Win32 user32/gdi32, stubs elsewhere).
if(XRT_FEATURE_OPENXR AND NOT ANDROID)
add_library(drv_sim_stylus_plugin SHARED
	sim_stylus/sim_stylus_device.c
	sim_stylus/sim_stylus_interface.h
	sim_stylus/sim_stylus_mouse.c
	sim_stylus/sim_stylus_mouse.h
	sim_stylus/sim_stylus_mouse_os.c
	sim_stylus/sim_stylus_plugin.c
	sim_stylus/sim_stylus_script.c
	sim_stylus/sim_stylus_script.h
	sim_stylus/sim_stylus_settings.c
	sim_stylus/sim_stylus_settings.h
	)
if(XRT_HAVE_LINUX)
	target_link_libraries(drv_sim_stylus_plugin PRIVATE xrt-interfaces aux_util aux_os drv_includes m)
else()
	target_compile_definitions(drv_sim_stylus_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_sim_stylus_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			drv_includes
		)
	add_dependencies(drv_sim_stylus_plugin ${RUNTIME_TARGET})
	if(WIN32)
		target_link_libraries(drv_sim_stylus_plugin PRIVATE user32 gdi32)
	endif()
	if(APPLE)
		set_property(TARGET drv_sim_stylus_plugin APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:${RUNTIME_TARGET}>")
	endif()
endif()
target_include_directories(drv_sim_stylus_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/sim_stylus
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)
# LINKER_LANGUAGE CXX: the sources are C but the static aux_util they pull
# (u_var.cpp on the ELF static-link path) is C++ — same rule as sim-input.
set_target_properties(drv_sim_stylus_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-SimStylus"
	PREFIX ""
	LINKER_LANGUAGE CXX
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)
if(APPLE)
	target_link_options(drv_sim_stylus_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtInputPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_sim_stylus_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/input_plugin_exports.version")
endif()
if(WIN32)
	install(
		TARGETS drv_sim_stylus_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
else()
	install(
		TARGETS drv_sim_stylus_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
endif() # XRT_FEATURE_OPENXR AND NOT ANDROID - DisplayXR-SimStylus block

####
# DisplayXR-SimTracking viewer-tracking provider plug-in (ADR-054 §4.1, N6
# Part 2). The in-tree reference for the fourth class: a scripted viewer with
# no camera (SCRIPT=sweep|offset), opt-in through its ENABLE setting. Same
# build model as sim-input: XRT_USING_RUNTIME_DLL + the runtime import lib on
# Windows/macOS, static aux + a single-symbol version script on ELF.
# sim_tracking_script.c is pure and also compiled straight into the unit tests.
if(XRT_FEATURE_OPENXR AND NOT ANDROID)
add_library(drv_sim_tracking_plugin SHARED
	sim_tracking/sim_tracking_plugin.c
	sim_tracking/sim_tracking_rig.c
	sim_tracking/sim_tracking_rig.h
	sim_tracking/sim_tracking_script.c
	sim_tracking/sim_tracking_script.h
	# SOURCE=webcam (#1855 moved here): the provider wrapper + the shared core.
	sim_tracking/sim_tracking_webcam.c
	sim_tracking/sim_tracking_webcam.h
	${SIM_WEBCAM_CORE_SOURCES}
	)
if(XRT_HAVE_LINUX)
	target_link_libraries(drv_sim_tracking_plugin PRIVATE xrt-interfaces aux_util aux_os aux_os_uvc drv_includes m)
else()
	target_compile_definitions(drv_sim_tracking_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_sim_tracking_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			aux_os_uvc
			drv_includes
		)
	add_dependencies(drv_sim_tracking_plugin ${RUNTIME_TARGET})
	if(APPLE)
		# A process that has not loaded the runtime (displayxr-cli, the tracking
		# tests) must still resolve @rpath/openxr_displayxr.dylib in the build tree.
		set_property(TARGET drv_sim_tracking_plugin APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:${RUNTIME_TARGET}>")
	endif()
	if(MSVC)
		# SOURCE=webcam's capture backend (aux_os_uvc, Media Foundation): delay-
		# loaded, as in sim_display, so loading the provider never maps MF and
		# it still loads on Windows "N" editions.
		target_link_options(drv_sim_tracking_plugin PRIVATE
			"/DELAYLOAD:mf.dll" "/DELAYLOAD:mfplat.dll" "/DELAYLOAD:mfreadwrite.dll")
		target_link_libraries(drv_sim_tracking_plugin PRIVATE delayimp)
	endif()
	if(WIN32)
		target_link_libraries(drv_sim_tracking_plugin PRIVATE ws2_32) # SOURCE=rig's loopback UDP
	endif()
endif()
if(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "onnx")
	# The opt-in estimator loads ONNX Runtime + the model from the plug-in's OWN
	# directory; the install rules above already put them in the shared plug-in dir.
	sim_webcam_onnx_configure(drv_sim_tracking_plugin)
	add_custom_command(
		TARGET drv_sim_tracking_plugin
		POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SIM_ORT_LIB_FILE}" "${SIM_WEBCAM_MODEL_FILE}"
			"$<TARGET_FILE_DIR:drv_sim_tracking_plugin>/"
		COMMENT "sim webcam (#1855): copying ${SIM_ORT_LIB_NAME} + ${SIM_WEBCAM_MODEL_NAME} next to the sim_tracking plug-in"
		VERBATIM
		)
endif()
target_include_directories(drv_sim_tracking_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/sim_tracking
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)
set_target_properties(drv_sim_tracking_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-SimTracking"
	PREFIX ""
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)
if(APPLE)
	target_link_options(drv_sim_tracking_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtTrackingPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_sim_tracking_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/tracking_plugin_exports.version")
endif()
if(WIN32)
	install(
		TARGETS drv_sim_tracking_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
else()
	install(
		TARGETS drv_sim_tracking_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
endif() # XRT_FEATURE_OPENXR AND NOT ANDROID — DisplayXR-SimTracking block

# Keep the dev plug-in staging dir fresh on every build (desktop Linux).
#
# Linux plug-in discovery is JSON-manifest driven, and scripts/build_linux.sh
# points XRT_PLUGIN_SEARCH_PATH at ${CMAKE_BINARY_DIR}/_plugins, into which it
# copies the built .so's once per script run. That copy is the ONLY thing that
# refreshes the staging dir, so editing plug-in code and rebuilding with a bare
# `cmake --build` leaves the runtime silently loading the PREVIOUS plug-in — the
# tree looks rebuilt, the behaviour is stale, and nothing says so. (Same class
# of trap as a partial push-runtime-pf.sh copy on Windows.)
#
# Staging from the targets themselves closes that: the copy is now a
# consequence of building the plug-in rather than of running the script.
# copy_if_different keeps it a no-op when nothing changed. The manifests stay
# the script's job — they carry absolute paths and never go stale.
if(XRT_HAVE_LINUX AND NOT ANDROID)
	foreach(_dxr_staged_plugin drv_sim_display_plugin drv_sim_input_plugin drv_touch_input_plugin drv_sim_tracking_plugin drv_sim_stylus_plugin)
		add_custom_command(
			TARGET ${_dxr_staged_plugin}
			POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/_plugins"
			COMMAND ${CMAKE_COMMAND} -E copy_if_different
				"$<TARGET_FILE:${_dxr_staged_plugin}>" "${CMAKE_BINARY_DIR}/_plugins/"
			COMMENT "Staging $<TARGET_FILE_NAME:${_dxr_staged_plugin}> into _plugins/"
			VERBATIM
			)
	endforeach()
	if(XRT_SIM_WEBCAM_ESTIMATOR STREQUAL "onnx")
		# #1855: the opt-in estimator's library + model sit beside the staged plug-in.
		add_custom_command(
			TARGET drv_sim_display_plugin
			POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SIM_ORT_LIB_FILE}" "${SIM_WEBCAM_MODEL_FILE}"
				"${CMAKE_BINARY_DIR}/_plugins/"
			VERBATIM
			)
	endif()
endif()

# The sim-conversion provider below also builds for Android, so it sits
# outside the desktop-only input-provider blocks: close them here and reopen
# them after it.
endif() # XRT_FEATURE_OPENXR AND NOT ANDROID — input-provider plug-in blocks (part 1)

####
# DisplayXR-SimConversion conversion-provider plug-in (ADR-053; discovery
# spec §6.1). The hardware-free reference provider: every task of the v1
# vocabulary, CPU compute (D3D11 NT-handle import on Windows only to exercise
# that transport), scriptable readiness through host->get_setting. FALLBACK at
# ProbeOrder 250; probe() declines unless setting ENABLE=1, so staging its
# manifest is harmless. Same build model as sim-input: XRT_USING_RUNTIME_DLL +
# runtime import lib on Windows/macOS, self-contained static aux + a
# single-symbol version script on ELF. Android: libdxrc250_sim_conversion.so in
# the runtime APK, loaded only by the `:conversion` process (ADR-053 P5,
# docs/roadmap/android-lift.md); ENABLE comes from the
# debug.xrt.DXR_CONV_SIM_CONVERSION_ENABLE property there, so shipping it is
# inert until a tester sets it.
#
# sim_conversion_static: the same sources as an OBJECT library WITHOUT
# XRT_USING_RUNTIME_DLL, so tests link the provider's own entry point
# statically (no dlopen, no registry) — tests/tests_sim_conversion.cpp.
set(SIM_CONVERSION_SOURCES
	sim_conversion/sim_conv_plugin.c
	sim_conversion/sim_conv_synth.c
	sim_conversion/sim_conv_synth.h
	sim_conversion/sim_conv_fake_ply.c
	sim_conversion/sim_conv_fake_ply.h
	)
if(WIN32)
	list(APPEND SIM_CONVERSION_SOURCES
		sim_conversion/sim_conv_d3d11_io.cpp
		sim_conversion/sim_conv_d3d11_io.h)
endif()

add_library(sim_conversion_static OBJECT ${SIM_CONVERSION_SOURCES})
target_link_libraries(sim_conversion_static PUBLIC xrt-interfaces aux_util aux_os)
target_include_directories(sim_conversion_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/sim_conversion)
if(WIN32)
	target_link_libraries(sim_conversion_static PUBLIC d3d11 dxgi)
endif()

if(XRT_FEATURE_OPENXR)
add_library(drv_sim_conversion_plugin SHARED ${SIM_CONVERSION_SOURCES})
if(XRT_HAVE_LINUX OR ANDROID)
	target_link_libraries(drv_sim_conversion_plugin PRIVATE xrt-interfaces aux_util aux_os)
else()
	target_compile_definitions(drv_sim_conversion_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_sim_conversion_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
		)
	add_dependencies(drv_sim_conversion_plugin ${RUNTIME_TARGET})
endif()
target_include_directories(drv_sim_conversion_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sim_conversion)
if(WIN32)
	target_link_libraries(drv_sim_conversion_plugin PRIVATE d3d11 dxgi)
endif()
# LINKER_LANGUAGE CXX: the D3D11 import path and parts of aux are C++.
if(ANDROID)
	# Convention-driven discovery: the conversion loader scans the runtime
	# APK's lib dir for libdxrc<NNN>_<id>.so, NNN = ProbeOrder (250: FALLBACK).
	set_target_properties(drv_sim_conversion_plugin PROPERTIES
		OUTPUT_NAME "dxrc250_sim_conversion"
		LINKER_LANGUAGE CXX
		C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
		)
else()
	set_target_properties(drv_sim_conversion_plugin PROPERTIES
		OUTPUT_NAME "DisplayXR-SimConversion"
		PREFIX ""
		LINKER_LANGUAGE CXX
		C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
		)
endif()

# Single-symbol export filter: xrtConversionPluginNegotiate only.
if(APPLE)
	target_link_options(drv_sim_conversion_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtConversionPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_sim_conversion_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/conversion_plugin_exports.version")
endif()

if(WIN32)
	install(
		TARGETS drv_sim_conversion_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
elseif(NOT ANDROID)
	install(
		TARGETS drv_sim_conversion_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()

# The model pack and dev staging below are desktop-only: Android has no model
# store yet (conversion-provider-discovery.md §5), and the sim's default
# outputs need no pack.
if(NOT ANDROID)
# ADR-053 P4 (#2108): the fake model pack the sim's DOWNLOAD_MS knob fetches
# through the host's model store ("sim/fake": one 1 KiB blob served from a
# relative file:// base next to the DLL). Generated, so its sha256 is computed
# here rather than typed (tests_conv_store writes the same bytes). Register it
# with the provider's `Packs` = sim-conversion.models.json.
set(_simconv_pack_dir "${CMAKE_CURRENT_BINARY_DIR}/sim_conversion_pack")
string(REPEAT "0123456789abcdef" 64 _simconv_blob)
file(WRITE "${_simconv_pack_dir}/fake.bin" "${_simconv_blob}")
file(SHA256 "${_simconv_pack_dir}/fake.bin" _simconv_sha)
file(MAKE_DIRECTORY "${_simconv_pack_dir}/sim-conversion-blobs")
file(WRITE "${_simconv_pack_dir}/sim-conversion-blobs/${_simconv_sha}.bin" "${_simconv_blob}")
file(WRITE "${_simconv_pack_dir}/sim-conversion.models.json"
"{
  \"schema\": 2,
  \"pack\": \"sim\",
  \"provider\": \"sim-conversion\",
  \"generated\": \"build\",
  \"blobBaseUrl\": \"sim-conversion-blobs\",
  \"models\": [{
    \"name\": \"fake\", \"version\": \"1.0.0\", \"task\": \"views-mono\", \"prefetch\": true,
    \"license\": { \"spdx\": \"BSL-1.0\", \"commercial\": true },
    \"variants\": [{ \"id\": \"cpu\", \"backend\": \"cpu\",
      \"files\": [{ \"role\": \"model\", \"format\": \"bin\", \"sha256\": \"${_simconv_sha}\", \"size\": 1024 }] }]
  }],
  \"defaults\": { \"views-mono\": { \"low\": \"fake\", \"medium\": \"fake\", \"high\": \"fake\" } }
}
")
add_custom_command(
	TARGET drv_sim_conversion_plugin
	POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_simconv_pack_dir}/sim-conversion.models.json"
		"$<TARGET_FILE_DIR:drv_sim_conversion_plugin>/"
	COMMAND ${CMAKE_COMMAND} -E copy_directory "${_simconv_pack_dir}/sim-conversion-blobs"
		"$<TARGET_FILE_DIR:drv_sim_conversion_plugin>/sim-conversion-blobs"
	VERBATIM
	)
if(WIN32)
	set(_simconv_pack_dest "${CMAKE_INSTALL_BINDIR}/plugins")
else()
	set(_simconv_pack_dest "${CMAKE_INSTALL_LIBDIR}/displayxr/plugins")
endif()
install(FILES "${_simconv_pack_dir}/sim-conversion.models.json" DESTINATION ${_simconv_pack_dest} COMPONENT Runtime)
install(DIRECTORY "${_simconv_pack_dir}/sim-conversion-blobs" DESTINATION ${_simconv_pack_dest} COMPONENT Runtime)

if(XRT_HAVE_LINUX)
	# Dev staging, as for the other plug-ins (see the _plugins block below).
	add_custom_command(
		TARGET drv_sim_conversion_plugin
		POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/_plugins"
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"$<TARGET_FILE:drv_sim_conversion_plugin>" "${CMAKE_BINARY_DIR}/_plugins/"
		COMMENT "Staging $<TARGET_FILE_NAME:drv_sim_conversion_plugin> into _plugins/"
		VERBATIM
		)
endif()
endif() # NOT ANDROID — model pack + dev staging
endif() # XRT_FEATURE_OPENXR — DisplayXR-SimConversion block

# Back inside the desktop-only input-provider blocks (opened above sim-input).
if(XRT_FEATURE_OPENXR AND NOT ANDROID)

####
# DisplayXR-RemoteConversion conversion-provider plug-in (ADR-057 S2): the
# generic remote provider. SPLATS_MONO / SPLATS_STEREO on the job lane,
# forwarded to HTTPS endpoints implementing endpoint contract v1. No new
# build or package dependency: WinHTTP on Windows; libcurl loaded at run time
# on macOS / desktop Linux (absent = the provider reports ABSENT). Off by
# default (setting ENABLE) and consent-gated; opt-in registration, like
# net-input: no installer registers it. remote_conversion_static: the same
# sources without XRT_USING_RUNTIME_DLL, for tests/tests_remote_conversion.cpp.
if(NOT ANDROID)
set(REMOTE_CONVERSION_SOURCES
	remote_conversion/remote_conv_plugin.c
	remote_conversion/remote_conv_http.c
	remote_conversion/remote_conv_http.h
	)
add_library(remote_conversion_static OBJECT ${REMOTE_CONVERSION_SOURCES})
target_link_libraries(remote_conversion_static PUBLIC xrt-interfaces aux_util aux_os xrt-external-cjson xrt-external-stb)
target_include_directories(remote_conversion_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/remote_conversion)
if(WIN32)
	target_link_libraries(remote_conversion_static PUBLIC winhttp)
elseif(NOT APPLE)
	target_link_libraries(remote_conversion_static PUBLIC ${CMAKE_DL_LIBS})
endif()

if(XRT_FEATURE_OPENXR)
add_library(drv_remote_conversion_plugin SHARED ${REMOTE_CONVERSION_SOURCES})
if(XRT_HAVE_LINUX)
	target_link_libraries(drv_remote_conversion_plugin PRIVATE xrt-interfaces aux_util aux_os xrt-external-cjson
		xrt-external-stb ${CMAKE_DL_LIBS})
else()
	target_compile_definitions(drv_remote_conversion_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_remote_conversion_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			xrt-external-cjson
			xrt-external-stb
		)
	add_dependencies(drv_remote_conversion_plugin ${RUNTIME_TARGET})
endif()
if(WIN32)
	target_link_libraries(drv_remote_conversion_plugin PRIVATE winhttp)
endif()
target_include_directories(drv_remote_conversion_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/remote_conversion)
set_target_properties(drv_remote_conversion_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-RemoteConversion"
	PREFIX ""
	LINKER_LANGUAGE CXX
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)
if(APPLE)
	target_link_options(drv_remote_conversion_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtConversionPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_remote_conversion_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/conversion_plugin_exports.version")
endif()
if(WIN32)
	install(
		TARGETS drv_remote_conversion_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
else()
	install(
		TARGETS drv_remote_conversion_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
if(XRT_HAVE_LINUX)
	add_custom_command(
		TARGET drv_remote_conversion_plugin
		POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/_plugins"
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"$<TARGET_FILE:drv_remote_conversion_plugin>" "${CMAKE_BINARY_DIR}/_plugins/"
		COMMENT "Staging $<TARGET_FILE_NAME:drv_remote_conversion_plugin> into _plugins/"
		VERBATIM
		)
endif()
endif() # XRT_FEATURE_OPENXR
endif() # NOT ANDROID — DisplayXR-RemoteConversion block

####
# DisplayXR-NetInput input-provider plug-in DLL (ADR-034 / #823 Phase 2).
#
# Loopback-TCP-fed motion controllers — the integration seam for external
# tracking processes (wire protocol: net_input/net_input_proto.h; feeder:
# scripts/net_input_feeder.py). Same build model as sim-input above.
# Opt-in: never registered by default.
add_library(drv_net_input_plugin SHARED
	net_input/net_input_hub.c
	net_input/net_input_interface.h
	net_input/net_input_plugin.c
	net_input/net_input_proto.h
	)
if(XRT_HAVE_LINUX)
	target_link_libraries(drv_net_input_plugin PRIVATE
		xrt-interfaces aux_util aux_os aux_math drv_includes)
else()
	target_compile_definitions(drv_net_input_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_net_input_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			aux_math
			drv_includes
		)
	add_dependencies(drv_net_input_plugin ${RUNTIME_TARGET})
endif()
if(WIN32)
	target_link_libraries(drv_net_input_plugin PRIVATE ws2_32)
endif()
target_include_directories(drv_net_input_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/net_input
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)

# LINKER_LANGUAGE CXX: the sources are C but m_relation_history (aux_math)
# is C++, so the static-link paths need the C++ runtime at link time.
set_target_properties(drv_net_input_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-NetInput"
	PREFIX ""
	LINKER_LANGUAGE CXX
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)

if(APPLE)
	target_link_options(drv_net_input_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtInputPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_net_input_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/input_plugin_exports.version")
endif()

if(WIN32)
	install(
		TARGETS drv_net_input_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
else()
	install(
		TARGETS drv_net_input_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
####
# DisplayXR-Gamepad input-provider plug-in DLL (ADR-034 / ADR-054, existing
# input-provider class).
#
# The one controller every desk has, turned into the three things a flat 3D
# display needs with no tracked head or hands: the `/user/gamepad` role
# (`microsoft/xbox_controller`), the RIG role (left stick = move, right stick
# = look, ADR-034 Amendment 4), and an optional emulated khr/simple_controller
# pair so HANDLE apps — denied the qwerty pair because their own window owns
# the keyboard — get xrSyncActions controllers at all. Platform readers:
# XInput + HID for Sony pads (Windows), GameController.framework (macOS); desktop Linux is a stub
# that declines at probe (evdev follow-up). Presence-gated: registered by
# the installer, inert without a pad. Same build model as sim-input above.
#
# drv_gamepad_sources / drv_gamepad_static: the sources also compile as a
# plain OBJECT library outside the OpenXR gate, which is what
# scripts/build-mingw-check.sh builds to compile-check the XInput backend
# from a Mac / Linux box (the plug-in proper needs the runtime import lib).
set(DRV_GAMEPAD_SOURCES
	gamepad/gamepad_backend.h
	gamepad/gamepad_backend_stub.c
	gamepad/gamepad_backend_xinput.c
	gamepad/gamepad_device.c
	gamepad/gamepad_emu.c
	gamepad/gamepad_hub.c
	gamepad/gamepad_interface.h
	gamepad/gamepad_map.c
	gamepad/gamepad_map.h
	gamepad/gamepad_nav.c
	gamepad/gamepad_plugin.c
	gamepad/gamepad_settings.c
	gamepad/gamepad_settings.h
	)
if(WIN32)
	# Windows = XInput + HID (Sony pads): gamepad_backend_win.c dispatches per
	# device between the two readers (#2472).
	list(APPEND DRV_GAMEPAD_SOURCES
		gamepad/gamepad_backend_win.c
		gamepad/gamepad_backend_win.h
		gamepad/gamepad_backend_hid_win.c
		gamepad/gamepad_hid_report.c
		gamepad/gamepad_hid_report.h
		)
endif()
if(APPLE)
	list(APPEND DRV_GAMEPAD_SOURCES gamepad/gamepad_backend_gc.m)
endif()

add_library(drv_gamepad_plugin SHARED ${DRV_GAMEPAD_SOURCES})
if(XRT_HAVE_LINUX)
	target_link_libraries(drv_gamepad_plugin PRIVATE
		xrt-interfaces aux_util aux_os drv_includes)
else()
	target_compile_definitions(drv_gamepad_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_gamepad_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			drv_includes
		)
	add_dependencies(drv_gamepad_plugin ${RUNTIME_TARGET})
endif()
if(WIN32)
	# xinput9_1_0: the Windows-7-and-later XInput import every SDK carries;
	# hid + setupapi: the HID reader (enumeration, attributes, caps). Only the
	# plug-in DLL imports them — the runtime DLL, service and CLI do not.
	target_link_libraries(drv_gamepad_plugin PRIVATE xinput9_1_0 hid setupapi)
elseif(APPLE)
	target_link_libraries(drv_gamepad_plugin PRIVATE "-framework GameController" "-framework Foundation")
endif()
target_include_directories(drv_gamepad_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/gamepad
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	)

# LINKER_LANGUAGE CXX: same rule as net_input (static-link paths pull C++ aux).
set_target_properties(drv_gamepad_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-Gamepad"
	PREFIX ""
	LINKER_LANGUAGE CXX
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)

if(APPLE)
	target_link_options(drv_gamepad_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtInputPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_gamepad_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/input_plugin_exports.version")
endif()

if(WIN32)
	install(
		TARGETS drv_gamepad_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
else()
	install(
		TARGETS drv_gamepad_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
if(XRT_HAVE_LINUX)
	add_custom_command(
		TARGET drv_gamepad_plugin
		POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/_plugins"
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"$<TARGET_FILE:drv_gamepad_plugin>" "${CMAKE_BINARY_DIR}/_plugins/"
		COMMENT "Staging $<TARGET_FILE_NAME:drv_gamepad_plugin> into _plugins/"
		VERBATIM
		)
endif()

####
# DisplayXR-Ultraleap input-provider plug-in DLL (#825 Tier 1).
#
# Hand-as-motion-controller provider on the ADR-034 channel: LeapC palm
# poses → grip/aim, pinch → select, grab → menu; the 26-joint sets are
# also filled for the Tier-2 XR_EXT_hand_tracking wiring. SDK-GATED:
# builds only where the Ultraleap Gemini SDK (LeapC) is found — point
# LEAPSDK_DIR at an install if it isn't in a default location. CI does
# not carry the SDK, so treat a local Leap-SDK build as part of touching
# this target (Monado gated its ultraleap drivers the same way).
find_path(LEAPC_INCLUDE_DIR LeapC.h
	HINTS ENV LEAPSDK_DIR
	PATH_SUFFIXES include LeapSDK/include
	PATHS "C:/Program Files/Ultraleap/LeapSDK" /usr/include /usr/local/include /opt/ultraleap-hand-tracking/LeapSDK
	)
find_library(LEAPC_LIBRARY NAMES LeapC
	HINTS ENV LEAPSDK_DIR
	PATH_SUFFIXES lib lib/x64 LeapSDK/lib LeapSDK/lib/x64
	PATHS "C:/Program Files/Ultraleap/LeapSDK" /usr/lib /usr/local/lib /opt/ultraleap-hand-tracking/LeapSDK
	)
if(LEAPC_INCLUDE_DIR AND LEAPC_LIBRARY)
add_library(drv_ultraleap_plugin SHARED
	ultraleap/ultraleap_interface.h
	ultraleap/ultraleap_map.c
	ultraleap/ultraleap_map.h
	ultraleap/ultraleap_plugin.c
	ultraleap/ultraleap_provider.cpp
	)
if(XRT_HAVE_LINUX)
	target_link_libraries(drv_ultraleap_plugin PRIVATE
		xrt-interfaces aux_util aux_os aux_math drv_includes)
else()
	target_compile_definitions(drv_ultraleap_plugin PRIVATE XRT_USING_RUNTIME_DLL)
	target_link_libraries(
		drv_ultraleap_plugin
		PRIVATE
			$<TARGET_LINKER_FILE:${RUNTIME_TARGET}>
			xrt-interfaces
			aux_util
			aux_os
			aux_math
			drv_includes
		)
	add_dependencies(drv_ultraleap_plugin ${RUNTIME_TARGET})
endif()
target_include_directories(drv_ultraleap_plugin PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/ultraleap
	${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
	${LEAPC_INCLUDE_DIR}
	)
target_link_libraries(drv_ultraleap_plugin PRIVATE ${LEAPC_LIBRARY})

set_target_properties(drv_ultraleap_plugin PROPERTIES
	OUTPUT_NAME "DisplayXR-Ultraleap"
	PREFIX ""
	LINKER_LANGUAGE CXX
	C_VISIBILITY_PRESET hidden
	CXX_VISIBILITY_PRESET hidden
	VISIBILITY_INLINES_HIDDEN ON
	)

if(APPLE)
	target_link_options(drv_ultraleap_plugin PRIVATE
		"LINKER:-exported_symbol,_xrtInputPluginNegotiate")
elseif(NOT WIN32)
	target_link_options(drv_ultraleap_plugin PRIVATE
		"LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/input_plugin_exports.version")
endif()

if(WIN32)
	install(
		TARGETS drv_ultraleap_plugin
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		LIBRARY DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins COMPONENT Runtime
		)
	# #933: stage the SDK's LeapC.dll NEXT TO the plug-in. The LeiaSR
	# Platform ships its own LeapC.dll in `LeiaSR\Platform\bin`, which is
	# on the system PATH — without an app-local copy, a by-name LeapC
	# import resolves to SR's DLL, and any SR-vs-Gemini version skew
	# silently breaks the provider. The input-plugin loader uses
	# LOAD_WITH_ALTERED_SEARCH_PATH with an absolute path, so the
	# plug-in's own directory wins the dependency search when the DLL is
	# staged there. (Installed LeiaViewer uses the same app-local pattern.)
	get_filename_component(LEAPC_LIBRARY_DIR "${LEAPC_LIBRARY}" DIRECTORY)
	find_file(LEAPC_RUNTIME_DLL LeapC.dll HINTS "${LEAPC_LIBRARY_DIR}" NO_DEFAULT_PATH)
	if(LEAPC_RUNTIME_DLL)
		add_custom_command(
			TARGET drv_ultraleap_plugin
			POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LEAPC_RUNTIME_DLL}"
				"$<TARGET_FILE_DIR:drv_ultraleap_plugin>/LeapC.dll"
			COMMENT "Staging LeapC.dll app-local next to DisplayXR-Ultraleap (#933)"
			)
		install(
			FILES "${LEAPC_RUNTIME_DLL}"
			DESTINATION ${CMAKE_INSTALL_BINDIR}/plugins
			COMPONENT Runtime
			)
	else()
		message(
			WARNING
				"drv_ultraleap_plugin: LeapC.dll not found next to ${LEAPC_LIBRARY} — "
				"the provider will resolve LeapC from the system PATH, where the LeiaSR "
				"Platform's own copy shadows the SDK's (#933)."
			)
	endif()
else()
	install(
		TARGETS drv_ultraleap_plugin
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/displayxr/plugins COMPONENT Runtime
		)
endif()
message(STATUS "Ultraleap input provider: ENABLED (LeapC at ${LEAPC_LIBRARY})")
else()
	message(STATUS "Ultraleap input provider: skipped (LeapC SDK not found — set LEAPSDK_DIR to enable)")
endif() # LeapC SDK found

endif() # XRT_FEATURE_OPENXR AND NOT ANDROID — input-provider plug-in blocks

# The gamepad provider's sources as a plain OBJECT library, outside the
# OpenXR gate: the compile-only target scripts/build-mingw-check.sh builds
# (`drv_gamepad_static`) to catch Win32 / XInput typos from a non-Windows box.
# Nothing links it in a normal build.
if(NOT ANDROID)
	set(DRV_GAMEPAD_STATIC_SOURCES
		gamepad/gamepad_backend_stub.c
		gamepad/gamepad_backend_xinput.c
		gamepad/gamepad_device.c
		gamepad/gamepad_emu.c
		gamepad/gamepad_hub.c
		gamepad/gamepad_map.c
		gamepad/gamepad_nav.c
		gamepad/gamepad_plugin.c
		gamepad/gamepad_settings.c
		)
	if(APPLE)
		list(APPEND DRV_GAMEPAD_STATIC_SOURCES gamepad/gamepad_backend_gc.m)
	endif()
	add_library(drv_gamepad_static OBJECT EXCLUDE_FROM_ALL ${DRV_GAMEPAD_STATIC_SOURCES})
	target_link_libraries(drv_gamepad_static PUBLIC xrt-interfaces aux_util aux_os drv_includes)
	target_include_directories(drv_gamepad_static PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}/gamepad
		${CMAKE_CURRENT_SOURCE_DIR}/../../auxiliary
		)
endif()

set(ENABLED_DRIVERS ${ENABLED_HEADSET_DRIVERS} ${ENABLED_DRIVERS})
if(ENABLED_DRIVERS)
	list(SORT ENABLED_DRIVERS)
	string(REPLACE ";" " " ENABLED_DRIVERS "${ENABLED_DRIVERS}")
	message(STATUS "Enabled drivers: ${ENABLED_DRIVERS}")
else()
	message(STATUS "No headset drivers enabled (display-only mode)")
endif()
